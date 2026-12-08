#include "spdk/bdev.h"
#include "spdk/blob.h"
#include "spdk/blob_bdev.h"
#include "spdk/env.h"
#include "spdk/event.h"
#include "spdk/log.h"
#include "spdk/stdinc.h"
#include "spdk/thread.h"

#include <semaphore.h>

/*
 * 两线程模型:
 *   SPDK 线程 (reactor): 执行所有 blobstore 操作并轮询完成事件, 不允许阻塞
 *   工作线程 (pthread):  顺序调用同步接口, 阻塞等待 SPDK 线程完成
 *
 * 每个操作由三部分组成:
 *   zvfs_xxx_done  SPDK 线程上的完成回调
 *   zvfs_do_xxx    SPDK 线程上提交请求
 *   zvfs_xxx       工作线程调用的同步接口 (不能在 SPDK 线程上调用)
 */

typedef struct zvfs_context_s {
    struct spdk_blob_store *bs;
    spdk_blob_id blob_id;
    struct spdk_blob *blb;
    struct spdk_io_channel *channel;
    uint64_t io_unit_size;

    pthread_t worker;
    bool worker_started;
} zvfs_context_t;

// 一次同步调用对应一个请求
typedef struct zvfs_req_s {
    zvfs_context_t *ctx;
    sem_t sem;
    int rc;

    // 读写参数
    void *buf;          // 必须是 spdk_malloc 分配的 DMA 内存
    uint64_t offset;    // 单位: io unit
    uint64_t length;    // 单位: io unit
} zvfs_req_t;

// 收到退出请求时 post
static sem_t g_exit_sem;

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

/* ---------------- blobstore init ---------------- */

void zvfs_bdev_event_call(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *event_ctx) {}

static void zvfs_bs_init_done(void *cb_arg, struct spdk_blob_store *bs, int bserrno) {
    zvfs_req_t *req = (zvfs_req_t *)cb_arg;
    if (bserrno == 0) {
        req->ctx->bs = bs;
        req->ctx->io_unit_size = spdk_bs_get_io_unit_size(bs);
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

static int zvfs_bs_init(zvfs_context_t *ctx) {
    zvfs_req_t req = { .ctx = ctx };
    return zvfs_sync_call(&req, zvfs_do_bs_init, "bs init");
}

/* ---------------- create / open blob ---------------- */

static void zvfs_create_blob_done(void *cb_arg, spdk_blob_id blobid, int bserrno) {
    zvfs_req_t *req = (zvfs_req_t *)cb_arg;
    if (bserrno == 0) {
        req->ctx->blob_id = blobid;
    }
    zvfs_req_done(req, bserrno);
}

static void zvfs_do_create_blob(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_bs_create_blob(req->ctx->bs, zvfs_create_blob_done, req);
}

static int zvfs_create_blob(zvfs_context_t *ctx) {
    zvfs_req_t req = { .ctx = ctx };
    return zvfs_sync_call(&req, zvfs_do_create_blob, "create blob");
}

static void zvfs_open_blob_done(void *cb_arg, struct spdk_blob *blb, int bserrno) {
    zvfs_req_t *req = (zvfs_req_t *)cb_arg;
    if (bserrno == 0) {
        req->ctx->blb = blb;
    }
    zvfs_req_done(req, bserrno);
}

static void zvfs_do_open_blob(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_bs_open_blob(req->ctx->bs, req->ctx->blob_id, zvfs_open_blob_done, req);
}

static int zvfs_open_blob(zvfs_context_t *ctx) {
    zvfs_req_t req = { .ctx = ctx };
    return zvfs_sync_call(&req, zvfs_do_open_blob, "open blob");
}

/* ---------------- resize / sync md ---------------- */

// 把 blob 扩展到占用全部空闲 cluster
static void zvfs_do_resize_blob(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    uint64_t freed = spdk_bs_free_cluster_count(req->ctx->bs);
    spdk_blob_resize(req->ctx->blb, freed, zvfs_op_done, req);
}

static int zvfs_resize_blob(zvfs_context_t *ctx) {
    zvfs_req_t req = { .ctx = ctx };
    return zvfs_sync_call(&req, zvfs_do_resize_blob, "resize blob");
}

static void zvfs_do_sync_md(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_blob_sync_md(req->ctx->blb, zvfs_op_done, req);
}

static int zvfs_sync_md(zvfs_context_t *ctx) {
    zvfs_req_t req = { .ctx = ctx };
    return zvfs_sync_call(&req, zvfs_do_sync_md, "sync md");
}

/* ---------------- io channel ---------------- */

static void zvfs_do_alloc_channel(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    req->ctx->channel = spdk_bs_alloc_io_channel(req->ctx->bs);
    zvfs_req_done(req, req->ctx->channel ? 0 : -ENOMEM);
}

static int zvfs_alloc_channel(zvfs_context_t *ctx) {
    zvfs_req_t req = { .ctx = ctx };
    return zvfs_sync_call(&req, zvfs_do_alloc_channel, "alloc io channel");
}

static void zvfs_do_free_channel(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_bs_free_io_channel(req->ctx->channel);
    req->ctx->channel = NULL;
    zvfs_req_done(req, 0);
}

static int zvfs_free_channel(zvfs_context_t *ctx) {
    zvfs_req_t req = { .ctx = ctx };
    return zvfs_sync_call(&req, zvfs_do_free_channel, "free io channel");
}

/* ---------------- read / write ---------------- */

static void zvfs_do_write(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_blob_io_write(req->ctx->blb, req->ctx->channel, req->buf, req->offset, req->length,
                       zvfs_op_done, req);
}

static int zvfs_write(zvfs_context_t *ctx, void *buf, uint64_t offset, uint64_t length) {
    zvfs_req_t req = { .ctx = ctx, .buf = buf, .offset = offset, .length = length };
    return zvfs_sync_call(&req, zvfs_do_write, "blob write");
}

static void zvfs_do_read(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_blob_io_read(req->ctx->blb, req->ctx->channel, req->buf, req->offset, req->length,
                      zvfs_op_done, req);
}

static int zvfs_read(zvfs_context_t *ctx, void *buf, uint64_t offset, uint64_t length) {
    zvfs_req_t req = { .ctx = ctx, .buf = buf, .offset = offset, .length = length };
    return zvfs_sync_call(&req, zvfs_do_read, "blob read");
}

/* ---------------- close / unload ---------------- */

static void zvfs_do_close_blob(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_blob_close(req->ctx->blb, zvfs_op_done, req);
}

static int zvfs_close_blob(zvfs_context_t *ctx) {
    zvfs_req_t req = { .ctx = ctx };
    int rc = zvfs_sync_call(&req, zvfs_do_close_blob, "close blob");
    ctx->blb = NULL;
    return rc;
}

static void zvfs_do_bs_unload(void *arg) {
    zvfs_req_t *req = (zvfs_req_t *)arg;
    spdk_bs_unload(req->ctx->bs, zvfs_op_done, req);
}

static int zvfs_bs_unload(zvfs_context_t *ctx) {
    zvfs_req_t req = { .ctx = ctx };
    int rc = zvfs_sync_call(&req, zvfs_do_bs_unload, "bs unload");
    if (rc == 0) {
        ctx->bs = NULL;
    }
    return rc;
}

// 按与初始化相反的顺序释放已经建立的资源, 返回第一个错误
static int zvfs_cleanup(zvfs_context_t *ctx) {
    int rc = 0, ret;

    // 有打开的 blob 时 spdk_bs_unload 会返回 -EBUSY, 必须先关闭
    if (ctx->blb && (ret = zvfs_close_blob(ctx)) != 0 && rc == 0) {
        rc = ret;
    }
    if (ctx->channel && (ret = zvfs_free_channel(ctx)) != 0 && rc == 0) {
        rc = ret;
    }
    if (ctx->bs && (ret = zvfs_bs_unload(ctx)) != 0 && rc == 0) {
        rc = ret;
    }
    return rc;
}

/* ---------------- 工作线程 ---------------- */

static void *zvfs_worker(void *arg) {
    zvfs_context_t *ctx = (zvfs_context_t *)arg;
    uint8_t *w_buf = NULL;
    uint8_t *r_buf = NULL;
    int rc, ret;

    if ((rc = zvfs_bs_init(ctx)) != 0) goto out;
    if ((rc = zvfs_create_blob(ctx)) != 0) goto out;
    if ((rc = zvfs_open_blob(ctx)) != 0) goto out;
    if ((rc = zvfs_resize_blob(ctx)) != 0) goto out;
    if ((rc = zvfs_sync_md(ctx)) != 0) goto out;
    if ((rc = zvfs_alloc_channel(ctx)) != 0) goto out;

    w_buf = spdk_zmalloc(ctx->io_unit_size, 0x1000, NULL, SPDK_ENV_LCORE_ID_ANY, SPDK_MALLOC_DMA);
    r_buf = spdk_zmalloc(ctx->io_unit_size, 0x1000, NULL, SPDK_ENV_LCORE_ID_ANY, SPDK_MALLOC_DMA);
    if (w_buf == NULL || r_buf == NULL) {
        SPDK_ERRLOG("dma buffer malloc failed\n");
        rc = -ENOMEM;
        goto out;
    }
    memset(w_buf, 'B', ctx->io_unit_size - 1);

    if ((rc = zvfs_write(ctx, w_buf, 0, 1)) != 0) goto out;
    if ((rc = zvfs_read(ctx, r_buf, 0, 1)) != 0) goto out;
    SPDK_NOTICELOG("size:%ld, buffer:%s\r\n", ctx->io_unit_size, r_buf);

    // 长时间运行, 等待 Ctrl+C
    SPDK_NOTICELOG("running, press Ctrl+C to exit\n");
    zvfs_sem_wait(&g_exit_sem);

out:
    ret = zvfs_cleanup(ctx);
    if (rc == 0) {
        rc = ret;
    }
    spdk_free(w_buf);
    spdk_free(r_buf);
    spdk_app_stop(rc);
    return NULL;
}

/* ---------------- 启动与退出 ---------------- */

// Ctrl+C (SIGINT) 或 SIGTERM 时由 SPDK 在 app 线程上调用, 只通知, 不在这里清理
static void zvfs_shutdown(void) {
    SPDK_NOTICELOG("shutting down\n");
    sem_post(&g_exit_sem);
}

static void *zvfs_create_worker(void *arg) {
    zvfs_context_t *ctx = (zvfs_context_t *)arg;
    ctx->worker_started = pthread_create(&ctx->worker, NULL, zvfs_worker, ctx) == 0;
    return NULL;
}

static void zvfs_entry(void *arg) {
    zvfs_context_t *ctx = (zvfs_context_t *)arg;

    // 新线程默认继承 reactor 的 CPU 绑定, 会和忙轮询的 reactor 抢核, 这里解除绑定后再创建
    spdk_call_unaffinitized(zvfs_create_worker, ctx);
    if (!ctx->worker_started) {
        SPDK_ERRLOG("create worker thread failed\n");
        spdk_app_stop(-1);
    }
}

int main(int argc, char *argv[]) {
    printf("hello world\r\n");

    struct spdk_app_opts opts = {};
    spdk_app_opts_init(&opts, sizeof(struct spdk_app_opts));
    opts.name = "zv-fs";
    opts.json_config_file = argv[1];
    opts.shutdown_cb = zvfs_shutdown;

    zvfs_context_t *ctx = calloc(1, sizeof(zvfs_context_t));
    if (ctx == NULL)
        return -1;
    sem_init(&g_exit_sem, 0, 0);

    int ret = spdk_app_start(&opts, zvfs_entry, ctx);
    if (ret) {
        SPDK_NOTICELOG("ERROR\r\n");
    } else {
        SPDK_NOTICELOG("SUCCESS\r\n");
    }

    // 工作线程以 spdk_app_stop 结束, 此时 join 不会阻塞 reactor
    if (ctx->worker_started) {
        pthread_join(ctx->worker, NULL);
    }
    spdk_app_fini();
    sem_destroy(&g_exit_sem);
    free(ctx);

    return ret ? 1 : 0;
}
