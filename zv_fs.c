#include "spdk/bdev.h"
#include "spdk/blob.h"
#include "spdk/blob_bdev.h"
#include "spdk/env.h"
#include "spdk/event.h"
#include "spdk/log.h"
#include "spdk/thread.h"

#include <semaphore.h>
#include <signal.h>

#include "zv_fs.h"

#define FILENAME_LEN 128
#define ZVFS_MAX_FILES 128
#define ZVFS_MAX_FDS 1024
// ZVFS 的 fd 从这个值开始, 远大于内核会分配的 fd
#define ZVFS_FD_BASE 0x40000000
// DMA 中转缓冲区大小, 必须是 io unit 的整数倍
#define ZVFS_DMA_BUF_SIZE (128 * 1024)
// 单次读写上限, 与 Linux 内核一致
#define ZVFS_MAX_RW 0x7ffff000UL
// ZVFS_NO_HUGE=1 时向系统申请的内存 (MB)
#define ZVFS_NO_HUGE_MEM_MB 1024

typedef struct zvfs_filesystem_s {
    struct spdk_blob_store *bs;
    struct spdk_io_channel *channel;
    uint64_t io_unit_size;
    uint64_t cluster_size;
    uint8_t *dma_buf;
} zvfs_filesystem_t;

typedef struct zvfs_file_s {
    char filename[FILENAME_LEN];
    spdk_blob_id blob_id;
    struct spdk_blob *blb;  // NULL 表示该槽位空闲
    uint64_t size;          // 文件字节数
    uint64_t clusters;      // blob 已分配的 cluster 数
} zvfs_file_t;

// 一次 open 对应一个句柄
typedef struct zvfs_handle_s {
    zvfs_file_t *file;      // NULL 表示该槽位空闲
    uint64_t offset;
    int flags;
} zvfs_handle_t;

// 一次同步调用对应一个请求
typedef struct zvfs_req_s {
    zvfs_filesystem_t *fs;
    sem_t sem;
    int rc;

    spdk_blob_id blob_id;
    struct spdk_blob *blb;
    uint64_t clusters;

    // 读写参数
    void *buf;          // 必须是 spdk_malloc 分配的 DMA 内存
    uint64_t offset;    // 单位: io unit
    uint64_t length;    // 单位: io unit
} zvfs_req_t;

enum zvfs_state {
    ZVFS_UNINIT,
    ZVFS_READY,
    ZVFS_FAILED,
    ZVFS_STOPPED,
};

// g_lock 保护下面所有全局状态, 所有对外接口串行执行
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static enum zvfs_state g_state = ZVFS_UNINIT;
static zvfs_filesystem_t g_fs;
static zvfs_file_t g_files[ZVFS_MAX_FILES];
static zvfs_handle_t g_handles[ZVFS_MAX_FDS];

static pthread_t g_app_pthread;
static sem_t g_app_ready;       // SPDK 启动成功或失败时 post
static bool g_app_started;
static pid_t g_pid;             // 初始化时的进程号, 用于识别 fork 出的子进程

/* ---------------- 同步调用框架 ---------------- */

static void zvfs_sem_wait(sem_t *sem) {
    // 信号会打断 sem_wait, 需要重试
    while (sem_wait(sem) == -1 && errno == EINTR) {}
}

// 唤醒等待者; 调用后 req 可能立即失效, 不能再访问
static void zvfs_req_done(zvfs_req_t *req, int rc) {
    req->rc = rc;
    sem_post(&req->sem);
}

// 只返回错误码的操作共用这个完成回调
static void zvfs_op_done(void *cb_arg, int bserrno) {
    zvfs_req_done((zvfs_req_t *)cb_arg, bserrno);
}

// 把 fn 投递到 SPDK 线程执行, 阻塞直到 zvfs_req_done 被调用
static int zvfs_sync_call(zvfs_req_t *req, spdk_msg_fn fn, const char *what) {
    sem_init(&req->sem, 0, 0);
    spdk_thread_send_msg(spdk_thread_get_app_thread(), fn, req);
    zvfs_sem_wait(&req->sem);
    sem_destroy(&req->sem);

    if (req->rc != 0) {
        SPDK_ERRLOG("%s failed: %d\n", what, req->rc);
    }
    return req->rc;
}

/* ---------------- blobstore init / unload ---------------- */

static void zvfs_bdev_event_call(enum spdk_bdev_event_type type, struct spdk_bdev *bdev,
                                 void *event_ctx) {}

static void zvfs_bs_init_done(void *cb_arg, struct spdk_blob_store *bs, int bserrno) {
    zvfs_req_t *req = (zvfs_req_t *)cb_arg;
    if (bserrno == 0) {
        req->fs->bs = bs;
        req->fs->io_unit_size = spdk_bs_get_io_unit_size(bs);
        req->fs->cluster_size = spdk_bs_get_cluster_size(bs);
    }
    zvfs_req_done(req, bserrno);
}

static void zvfs_do_bs_init(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    struct spdk_bs_dev *bs_dev = NULL;

    int rc = spdk_bdev_create_bs_dev_ext("Malloc0", zvfs_bdev_event_call, NULL, &bs_dev);
    if (rc != 0) {
        zvfs_req_done(req, rc);
        return;
    }
    spdk_bs_init(bs_dev, NULL, zvfs_bs_init_done, req);
}

static int zvfs_bs_init(zvfs_filesystem_t *fs) {
    zvfs_req_t req = { .fs = fs };
    return zvfs_sync_call(&req, zvfs_do_bs_init, "bs init");
}

static void zvfs_do_bs_unload(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_bs_unload(req->fs->bs, zvfs_op_done, req);
}

static int zvfs_bs_unload(zvfs_filesystem_t *fs) {
    zvfs_req_t req = { .fs = fs };
    int rc = zvfs_sync_call(&req, zvfs_do_bs_unload, "bs unload");
    if (rc == 0) {
        fs->bs = NULL;
    }
    return rc;
}

/* ---------------- io channel ---------------- */

static void zvfs_do_alloc_channel(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    req->fs->channel = spdk_bs_alloc_io_channel(req->fs->bs);
    zvfs_req_done(req, req->fs->channel ? 0 : -ENOMEM);
}

static int zvfs_alloc_channel(zvfs_filesystem_t *fs) {
    zvfs_req_t req = { .fs = fs };
    return zvfs_sync_call(&req, zvfs_do_alloc_channel, "alloc io channel");
}

static void zvfs_do_free_channel(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_bs_free_io_channel(req->fs->channel);
    req->fs->channel = NULL;
    zvfs_req_done(req, 0);
}

static int zvfs_free_channel(zvfs_filesystem_t *fs) {
    zvfs_req_t req = { .fs = fs };
    return zvfs_sync_call(&req, zvfs_do_free_channel, "free io channel");
}

/* ---------------- blob create / open / close ---------------- */

static void zvfs_create_blob_done(void *cb_arg, spdk_blob_id blobid, int bserrno) {
    zvfs_req_t *req = (zvfs_req_t *)cb_arg;
    if (bserrno == 0) {
        req->blob_id = blobid;
    }
    zvfs_req_done(req, bserrno);
}

static void zvfs_do_create_blob(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_bs_create_blob(req->fs->bs, zvfs_create_blob_done, req);
}

static void zvfs_open_blob_done(void *cb_arg, struct spdk_blob *blb, int bserrno) {
    zvfs_req_t *req = (zvfs_req_t *)cb_arg;
    if (bserrno == 0) {
        req->blb = blb;
    }
    zvfs_req_done(req, bserrno);
}

static void zvfs_do_open_blob(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_bs_open_blob(req->fs->bs, req->blob_id, zvfs_open_blob_done, req);
}

static void zvfs_do_delete_blob(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_bs_delete_blob(req->fs->bs, req->blob_id, zvfs_op_done, req);
}

// 新建一个空 blob 并打开, 结果写入 file
static int zvfs_blob_create(zvfs_filesystem_t *fs, zvfs_file_t *file) {
    zvfs_req_t req = { .fs = fs };
    int rc = zvfs_sync_call(&req, zvfs_do_create_blob, "create blob");
    if (rc != 0) {
        return rc;
    }
    rc = zvfs_sync_call(&req, zvfs_do_open_blob, "open blob");
    if (rc != 0) {
        zvfs_sync_call(&req, zvfs_do_delete_blob, "delete blob");
        return rc;
    }
    file->blob_id = req.blob_id;
    file->blb = req.blb;
    return 0;
}

static void zvfs_do_close_blob(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_blob_close(req->blb, zvfs_op_done, req);
}

static int zvfs_blob_close(zvfs_filesystem_t *fs, zvfs_file_t *file) {
    zvfs_req_t req = { .fs = fs, .blb = file->blb };
    int rc = zvfs_sync_call(&req, zvfs_do_close_blob, "close blob");
    file->blb = NULL;
    return rc;
}

/* ---------------- resize / sync md ---------------- */

static void zvfs_do_resize_blob(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_blob_resize(req->blb, req->clusters, zvfs_op_done, req);
}

static void zvfs_do_sync_md(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_blob_sync_md(req->blb, zvfs_op_done, req);
}

static int zvfs_blob_resize(zvfs_filesystem_t *fs, zvfs_file_t *file, uint64_t clusters) {
    zvfs_req_t req = { .fs = fs, .blb = file->blb, .clusters = clusters };
    int rc = zvfs_sync_call(&req, zvfs_do_resize_blob, "resize blob");
    if (rc != 0) {
        return rc;
    }
    file->clusters = clusters;
    return zvfs_sync_call(&req, zvfs_do_sync_md, "sync md");
}

/* ---------------- blob read / write ---------------- */

static void zvfs_do_write(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_blob_io_write(req->blb, req->fs->channel, req->buf, req->offset, req->length,
                       zvfs_op_done, req);
}

static int zvfs_blob_write(zvfs_filesystem_t *fs, zvfs_file_t *file, void *buf,
                           uint64_t offset, uint64_t length) {
    zvfs_req_t req = { .fs = fs, .blb = file->blb, .buf = buf, .offset = offset, .length = length };
    return zvfs_sync_call(&req, zvfs_do_write, "blob write");
}

static void zvfs_do_read(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_blob_io_read(req->blb, req->fs->channel, req->buf, req->offset, req->length,
                      zvfs_op_done, req);
}

static int zvfs_blob_read(zvfs_filesystem_t *fs, zvfs_file_t *file, void *buf,
                          uint64_t offset, uint64_t length) {
    zvfs_req_t req = { .fs = fs, .blb = file->blb, .buf = buf, .offset = offset, .length = length };
    return zvfs_sync_call(&req, zvfs_do_read, "blob read");
}

/* ---------------- 字节粒度读写 ---------------- */

// 从字节偏移 pos 读 count 字节, 调用者保证范围在 blob 已分配空间内
static int zvfs_pread_bytes(zvfs_file_t *file, uint8_t *dst, size_t count, uint64_t pos) {
    uint64_t unit = g_fs.io_unit_size;

    while (count > 0) {
        uint64_t head = pos % unit;
        size_t n = spdk_min(count, ZVFS_DMA_BUF_SIZE - head);
        uint64_t units = (head + n + unit - 1) / unit;

        int rc = zvfs_blob_read(&g_fs, file, g_fs.dma_buf, pos / unit, units);
        if (rc != 0) {
            return rc;
        }
        memcpy(dst, g_fs.dma_buf + head, n);

        dst += n;
        pos += n;
        count -= n;
    }
    return 0;
}

// 向字节偏移 pos 写 count 字节; src 为 NULL 时写零
static int zvfs_pwrite_bytes(zvfs_file_t *file, const uint8_t *src, uint64_t count, uint64_t pos) {
    uint64_t unit = g_fs.io_unit_size;
    int rc;

    while (count > 0) {
        uint64_t head = pos % unit;
        uint64_t n = spdk_min(count, ZVFS_DMA_BUF_SIZE - head);
        uint64_t units = (head + n + unit - 1) / unit;

        // 首尾不是整个 io unit 时, 先读出原内容再修改
        if (head != 0 || (head + n) % unit != 0) {
            rc = zvfs_blob_read(&g_fs, file, g_fs.dma_buf, pos / unit, units);
            if (rc != 0) {
                return rc;
            }
        }
        if (src) {
            memcpy(g_fs.dma_buf + head, src, n);
            src += n;
        } else {
            memset(g_fs.dma_buf + head, 0, n);
        }
        rc = zvfs_blob_write(&g_fs, file, g_fs.dma_buf, pos / unit, units);
        if (rc != 0) {
            return rc;
        }

        pos += n;
        count -= n;
    }
    return 0;
}

/* ---------------- SPDK 启动与退出 ---------------- */

static void zvfs_app_entry(void *arg) {
    g_app_started = true;
    sem_post(&g_app_ready);
}

// spdk_app_start 会一直阻塞到 spdk_app_stop, 所以单独占用一个线程
static void *zvfs_app_main(void *arg) {
    struct spdk_app_opts opts = {};
    spdk_app_opts_init(&opts, sizeof(opts));
    opts.name = "zvfs";
    opts.json_config_file = (const char *)arg;
    // 作为库嵌入其他进程: 不接管信号, 不开 RPC, 不占 CPU 锁文件
    opts.disable_signal_handlers = true;
    opts.rpc_addr = NULL;
    opts.disable_cpumask_locks = true;
    // 级别更高时, 在终端上运行 spdk_app_start 会先停顿 10 秒
    opts.print_level = SPDK_LOG_WARN;

    const char *no_huge = getenv("ZVFS_NO_HUGE");
    if (no_huge && strcmp(no_huge, "1") == 0) {
        opts.no_huge = true;
        opts.mem_size = ZVFS_NO_HUGE_MEM_MB;
    }

    int rc = spdk_app_start(&opts, zvfs_app_entry, NULL);
    if (g_app_started) {
        spdk_app_fini();
    } else {
        SPDK_ERRLOG("spdk_app_start failed: %d\n", rc);
        sem_post(&g_app_ready);
    }
    return NULL;
}

// 按与初始化相反的顺序释放已经建立的资源, 然后停止 SPDK 线程
static void zvfs_teardown(void) {
    // 有打开的 blob 时 spdk_bs_unload 会返回 -EBUSY, 必须先关闭
    for (int i = 0; i < ZVFS_MAX_FILES; i++) {
        if (g_files[i].blb) {
            zvfs_blob_close(&g_fs, &g_files[i]);
        }
    }
    if (g_fs.channel) {
        zvfs_free_channel(&g_fs);
    }
    if (g_fs.bs) {
        zvfs_bs_unload(&g_fs);
    }
    spdk_free(g_fs.dma_buf);
    g_fs.dma_buf = NULL;

    spdk_app_stop(0);
    pthread_join(g_app_pthread, NULL);
}

static void zvfs_exit(void) {
    // 子进程里没有 SPDK 线程, 清理会永远等待
    if (getpid() != g_pid) {
        return;
    }
    pthread_mutex_lock(&g_lock);
    if (g_state == ZVFS_READY) {
        zvfs_teardown();
        g_state = ZVFS_STOPPED;
    }
    pthread_mutex_unlock(&g_lock);
}

static int zvfs_start(void) {
    const char *config = getenv("ZVFS_CONFIG");
    if (config == NULL) {
        SPDK_ERRLOG("environment variable ZVFS_CONFIG is not set\n");
        return -EINVAL;
    }

    sem_init(&g_app_ready, 0, 0);

    // 让宿主程序的异步信号仍由它自己的线程处理 (新线程继承信号掩码)
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGQUIT);
    sigaddset(&block, SIGUSR1);
    sigaddset(&block, SIGUSR2);
    sigaddset(&block, SIGALRM);
    sigaddset(&block, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    int rc = pthread_create(&g_app_pthread, NULL, zvfs_app_main, (void *)config);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc != 0) {
        return -rc;
    }

    zvfs_sem_wait(&g_app_ready);
    if (!g_app_started) {
        pthread_join(g_app_pthread, NULL);
        return -EIO;
    }

    if ((rc = zvfs_bs_init(&g_fs)) != 0) goto err;
    if ((rc = zvfs_alloc_channel(&g_fs)) != 0) goto err;

    g_fs.dma_buf = spdk_zmalloc(ZVFS_DMA_BUF_SIZE, 0x1000, NULL, SPDK_ENV_LCORE_ID_ANY,
                                SPDK_MALLOC_DMA);
    if (g_fs.dma_buf == NULL) {
        rc = -ENOMEM;
        goto err;
    }

    // 在 SPDK/DPDK 之后注册, 退出时会先于它们的清理函数执行
    atexit(zvfs_exit);
    return 0;

err:
    zvfs_teardown();
    return rc;
}

// 调用者持有 g_lock; 初始化只尝试一次
static int zvfs_ensure_ready(void) {
    if (g_state == ZVFS_UNINIT) {
        g_pid = getpid();
        g_state = zvfs_start() == 0 ? ZVFS_READY : ZVFS_FAILED;
    }
    return g_state == ZVFS_READY && getpid() == g_pid ? 0 : -EIO;
}

/* ---------------- POSIX 风格接口 ---------------- */

bool zvfs_is_path(const char *path) {
    return path && strncmp(path, ZVFS_PATH_PREFIX, strlen(ZVFS_PATH_PREFIX)) == 0;
}

bool zvfs_is_fd(int fd) {
    return fd >= ZVFS_FD_BASE && fd < ZVFS_FD_BASE + ZVFS_MAX_FDS;
}

// 解锁并按 POSIX 约定返回: 负的 ret 是 -errno
static ssize_t zvfs_unlock_return(ssize_t ret) {
    pthread_mutex_unlock(&g_lock);
    if (ret < 0) {
        errno = (int)-ret;
        return -1;
    }
    return ret;
}

// 调用者持有 g_lock
static zvfs_handle_t *zvfs_get_handle(int fd) {
    if (!zvfs_is_fd(fd) || g_state != ZVFS_READY || getpid() != g_pid) {
        return NULL;
    }
    zvfs_handle_t *h = &g_handles[fd - ZVFS_FD_BASE];
    return h->file ? h : NULL;
}

static zvfs_file_t *zvfs_find_file(const char *name) {
    for (int i = 0; i < ZVFS_MAX_FILES; i++) {
        if (g_files[i].blb && strcmp(g_files[i].filename, name) == 0) {
            return &g_files[i];
        }
    }
    return NULL;
}

static int zvfs_new_file(const char *name, zvfs_file_t **out) {
    for (int i = 0; i < ZVFS_MAX_FILES; i++) {
        zvfs_file_t *file = &g_files[i];
        if (file->blb) {
            continue;
        }
        int rc = zvfs_blob_create(&g_fs, file);
        if (rc != 0) {
            return rc;
        }
        strcpy(file->filename, name);   // 长度已由调用者检查
        file->size = 0;
        file->clusters = 0;
        *out = file;
        return 0;
    }
    return -ENOSPC;
}

// 成功返回 fd, 失败返回 -errno
static int zvfs_open_locked(const char *name, int flags) {
    int idx = 0;
    while (idx < ZVFS_MAX_FDS && g_handles[idx].file) {
        idx++;
    }
    if (idx == ZVFS_MAX_FDS) {
        return -EMFILE;
    }

    zvfs_file_t *file = zvfs_find_file(name);
    if (file == NULL) {
        if (!(flags & O_CREAT)) {
            return -ENOENT;
        }
        int rc = zvfs_new_file(name, &file);
        if (rc != 0) {
            return rc;
        }
    } else if ((flags & O_CREAT) && (flags & O_EXCL)) {
        return -EEXIST;
    } else if ((flags & O_TRUNC) && (flags & O_ACCMODE) != O_RDONLY) {
        int rc = zvfs_blob_resize(&g_fs, file, 0);
        if (rc != 0) {
            return rc;
        }
        file->size = 0;
    }

    g_handles[idx] = (zvfs_handle_t) { .file = file, .offset = 0, .flags = flags };
    return ZVFS_FD_BASE + idx;
}

int zvfs_open(const char *path, int flags, ...) {
    if (!zvfs_is_path(path)) {
        errno = EINVAL;
        return -1;
    }
    // 文件名是前缀之后的部分, 没有目录层级; 权限位 mode 忽略
    const char *name = path + strlen(ZVFS_PATH_PREFIX);
    if (*name == '\0') {
        errno = EISDIR;
        return -1;
    }
    if (strlen(name) >= FILENAME_LEN) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if ((flags & O_DIRECTORY) || (flags & O_PATH)) {
        errno = EINVAL;
        return -1;
    }

    pthread_mutex_lock(&g_lock);
    int rc = zvfs_ensure_ready();
    if (rc == 0) {
        rc = zvfs_open_locked(name, flags);
    }
    return (int)zvfs_unlock_return(rc);
}

ssize_t zvfs_read(int fd, void *buf, size_t count) {
    pthread_mutex_lock(&g_lock);

    zvfs_handle_t *h = zvfs_get_handle(fd);
    if (h == NULL || (h->flags & O_ACCMODE) == O_WRONLY) {
        return zvfs_unlock_return(-EBADF);
    }
    if (buf == NULL && count > 0) {
        return zvfs_unlock_return(-EFAULT);
    }
    if (h->offset >= h->file->size) {
        return zvfs_unlock_return(0);
    }

    count = spdk_min(count, ZVFS_MAX_RW);
    count = spdk_min(count, h->file->size - h->offset);
    if (zvfs_pread_bytes(h->file, buf, count, h->offset) != 0) {
        return zvfs_unlock_return(-EIO);
    }
    h->offset += count;
    return zvfs_unlock_return((ssize_t)count);
}

// 成功返回写入字节数, 失败返回 -errno
static ssize_t zvfs_write_locked(zvfs_handle_t *h, const void *buf, size_t count) {
    zvfs_file_t *file = h->file;
    uint64_t pos = (h->flags & O_APPEND) ? file->size : h->offset;

    if (count == 0) {
        return 0;
    }
    count = spdk_min(count, ZVFS_MAX_RW);
    if (pos > (uint64_t)INT64_MAX - count) {
        return -EFBIG;
    }

    uint64_t end = pos + count;
    uint64_t clusters = (end - 1) / g_fs.cluster_size + 1;
    if (clusters > file->clusters) {
        int rc = zvfs_blob_resize(&g_fs, file, clusters);
        if (rc != 0) {
            return rc == -ENOSPC ? -ENOSPC : -EIO;
        }
    }

    // lseek 越过末尾后写入, 中间的空洞要读出零; 新分配的 cluster 不保证是零
    if (pos > file->size && zvfs_pwrite_bytes(file, NULL, pos - file->size, file->size) != 0) {
        return -EIO;
    }
    if (zvfs_pwrite_bytes(file, buf, count, pos) != 0) {
        return -EIO;
    }

    file->size = spdk_max(file->size, end);
    h->offset = end;
    return (ssize_t)count;
}

ssize_t zvfs_write(int fd, const void *buf, size_t count) {
    pthread_mutex_lock(&g_lock);

    zvfs_handle_t *h = zvfs_get_handle(fd);
    if (h == NULL || (h->flags & O_ACCMODE) == O_RDONLY) {
        return zvfs_unlock_return(-EBADF);
    }
    if (buf == NULL && count > 0) {
        return zvfs_unlock_return(-EFAULT);
    }
    return zvfs_unlock_return(zvfs_write_locked(h, buf, count));
}

off_t zvfs_lseek(int fd, off_t offset, int whence) {
    pthread_mutex_lock(&g_lock);

    zvfs_handle_t *h = zvfs_get_handle(fd);
    if (h == NULL) {
        return zvfs_unlock_return(-EBADF);
    }

    int64_t base;
    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = (int64_t)h->offset;
        break;
    case SEEK_END:
        base = (int64_t)h->file->size;
        break;
    default:
        return zvfs_unlock_return(-EINVAL);
    }

    if (offset > 0 && base > INT64_MAX - offset) {
        return zvfs_unlock_return(-EOVERFLOW);
    }
    if (base + offset < 0) {
        return zvfs_unlock_return(-EINVAL);
    }
    h->offset = (uint64_t)(base + offset);
    return zvfs_unlock_return((ssize_t)h->offset);
}

// 只释放句柄; 文件和它的 blob 保留到进程退出
int zvfs_close(int fd) {
    pthread_mutex_lock(&g_lock);

    zvfs_handle_t *h = zvfs_get_handle(fd);
    if (h == NULL) {
        return (int)zvfs_unlock_return(-EBADF);
    }
    h->file = NULL;
    return (int)zvfs_unlock_return(0);
}
