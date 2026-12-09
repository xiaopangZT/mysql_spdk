/*
 * 只用标准 POSIX 接口测试 ZVFS, 需要用 LD_PRELOAD 加载 libzvfs.so。
 * 文件只存在于本进程, 所以所有用例在一次运行里完成。
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_failed;
#if 1
static int g_total;

#define CHECK(cond) \
    do { \
        g_total++; \
        if (!(cond)) { \
            g_failed++; \
            printf("  FAIL %s:%d: %s (errno=%d %s)\n", __FILE__, __LINE__, #cond, \
                   errno, strerror(errno)); \
        } \
    } while (0)

// 期望调用失败并设置指定的 errno
#define CHECK_ERR(call, err) \
    do { \
        errno = 0; \
        CHECK((call) == -1 && errno == (err)); \
    } while (0)

static void fill(uint8_t *buf, size_t len, unsigned seed) {
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)(i * 31 + i / 509 + seed);
    }
}

static int all_zero(const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != 0) {
            return 0;
        }
    }
    return 1;
}

static void test_basic(void) {
    printf("[basic] write, close, reopen, read\n");
    const char msg[] = "hello zvfs";
    char out[64] = {0};

    int fd = open("/zvfs/basic", O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0);
    CHECK(write(fd, msg, sizeof(msg)) == (ssize_t)sizeof(msg));
    CHECK_ERR(read(fd, out, sizeof(out)), EBADF);
    CHECK(close(fd) == 0);

    fd = open("/zvfs/basic", O_RDONLY);
    CHECK(fd >= 0);
    CHECK(read(fd, out, sizeof(out)) == (ssize_t)sizeof(msg));
    CHECK(memcmp(out, msg, sizeof(msg)) == 0);
    CHECK(read(fd, out, sizeof(out)) == 0);
    CHECK_ERR(write(fd, msg, 1), EBADF);
    CHECK(close(fd) == 0);
    CHECK_ERR(close(fd), EBADF);
    CHECK_ERR(read(fd, out, 1), EBADF);
}

// 大小超过多个 cluster, 且不按扇区对齐
static void test_large_unaligned(void) {
    printf("[large] unaligned multi-cluster read/write\n");
    size_t len = 3 * 1024 * 1024 + 123;
    uint8_t *w = malloc(len), *r = malloc(len);
    fill(w, len, 7);

    int fd = open("/zvfs/large", O_CREAT | O_RDWR, 0644);
    CHECK(fd >= 0);
    CHECK(write(fd, w, len) == (ssize_t)len);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    CHECK(read(fd, r, len) == (ssize_t)len);
    CHECK(memcmp(w, r, len) == 0);

    // 覆盖中间一段, 前后的数据必须保持不变
    size_t off = 1024 * 1024 - 7, n = 200 * 1024 + 11;
    fill(w + off, n, 99);
    CHECK(lseek(fd, off, SEEK_SET) == (off_t)off);
    CHECK(write(fd, w + off, n) == (ssize_t)n);
    CHECK(lseek(fd, 0, SEEK_CUR) == (off_t)(off + n));
    CHECK(lseek(fd, 0, SEEK_SET) == 0);

    // 用零碎的长度分多次读回
    size_t done = 0;
    while (done < len) {
        ssize_t got = read(fd, r + done, 4093);
        if (got <= 0) {
            break;
        }
        done += got;
    }
    CHECK(done == len);
    CHECK(memcmp(w, r, len) == 0);
    CHECK(close(fd) == 0);

    free(w);
    free(r);
}

static void test_flags_and_seek(void) {
    printf("[flags] O_EXCL, O_APPEND, O_TRUNC, lseek, holes\n");
    char out[32] = {0};

    CHECK_ERR(open("/zvfs/missing", O_RDONLY), ENOENT);
    CHECK_ERR(open("/zvfs/", O_RDONLY), EISDIR);

    int fd = open("/zvfs/flags", O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0);
    CHECK_ERR(open("/zvfs/flags", O_CREAT | O_EXCL | O_WRONLY, 0644), EEXIST);
    CHECK(write(fd, "abc", 3) == 3);
    CHECK(close(fd) == 0);

    fd = open("/zvfs/flags", O_RDWR | O_APPEND);
    CHECK(fd >= 0);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    CHECK(write(fd, "def", 3) == 3);
    CHECK(lseek(fd, -6, SEEK_END) == 0);
    CHECK(read(fd, out, sizeof(out)) == 6);
    CHECK(memcmp(out, "abcdef", 6) == 0);
    CHECK_ERR(lseek(fd, -1, SEEK_SET), EINVAL);
    CHECK_ERR(lseek(fd, 0, 12345), EINVAL);
    CHECK(close(fd) == 0);

    // 先写满非零数据再截断, 之后的空洞不能露出旧内容
    size_t len = 2 * 1024 * 1024;
    uint8_t *buf = malloc(len);
    memset(buf, 0xAA, len);
    fd = open("/zvfs/flags", O_RDWR);
    CHECK(write(fd, buf, len) == (ssize_t)len);
    CHECK(close(fd) == 0);

    fd = open("/zvfs/flags", O_RDWR | O_TRUNC);
    CHECK(fd >= 0);
    CHECK(lseek(fd, 0, SEEK_END) == 0);
    CHECK(lseek(fd, len - 1, SEEK_SET) == (off_t)(len - 1));
    CHECK(read(fd, out, 1) == 0);
    CHECK(write(fd, "z", 1) == 1);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    CHECK(read(fd, buf, len) == (ssize_t)len);
    CHECK(all_zero(buf, len - 1) && buf[len - 1] == 'z');

    // 超出设备容量
    CHECK(lseek(fd, 1L << 32, SEEK_SET) == (1L << 32));
    CHECK_ERR(write(fd, "x", 1), ENOSPC);
    CHECK(lseek(fd, 0, SEEK_END) == (off_t)len);
    CHECK(close(fd) == 0);
    free(buf);
}

// 每个线程反复读写自己的文件
static void *thread_main(void *arg) {
    long id = (long)arg;
    char path[32];
    uint8_t w[3000], r[3000];
    long errors = 0;

    snprintf(path, sizeof(path), "/zvfs/thread%ld", id);
    int fd = open(path, O_CREAT | O_RDWR, 0644);
    if (fd < 0) {
        return (void *)1L;
    }
    for (int i = 0; i < 50; i++) {
        fill(w, sizeof(w), id * 100 + i);
        if (lseek(fd, i * 777, SEEK_SET) < 0 ||
            write(fd, w, sizeof(w)) != (ssize_t)sizeof(w) ||
            lseek(fd, i * 777, SEEK_SET) < 0 ||
            read(fd, r, sizeof(r)) != (ssize_t)sizeof(r) ||
            memcmp(w, r, sizeof(w)) != 0) {
            errors++;
        }
    }
    if (close(fd) != 0) {
        errors++;
    }
    return (void *)errors;
}

static void test_threads(void) {
    printf("[threads] 4 threads, one file each\n");
    pthread_t tid[4];

    for (long i = 0; i < 4; i++) {
        CHECK(pthread_create(&tid[i], NULL, thread_main, (void *)i) == 0);
    }
    for (int i = 0; i < 4; i++) {
        void *errors = NULL;
        CHECK(pthread_join(tid[i], &errors) == 0);
        CHECK(errors == NULL);
    }
}

// 非 /zvfs/ 路径必须仍然走系统调用
static void test_passthrough(void) {
    printf("[passthrough] normal file\n");
    const char *path = "zv_test.tmp";
    char out[16] = {0};

    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(fd >= 0 && fd < 1024);
    CHECK(write(fd, "plain", 5) == 5);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    CHECK(read(fd, out, sizeof(out)) == 5);
    CHECK(memcmp(out, "plain", 5) == 0);
    CHECK(close(fd) == 0);
    CHECK(access(path, F_OK) == 0);
    unlink(path);
}
#endif

int main(void) {
    // 没有加载 hook 时 /zvfs/ 只是一个不存在的目录, 直接提示后退出
    int fd = open("/zvfs/probe", O_CREAT | O_WRONLY, 0644);
    if (fd < 0) {
        printf("cannot open /zvfs/probe: %s\n"
               "run with LD_PRELOAD=./libzvfs.so and ZVFS_CONFIG=./zv_fs.json\n",
               strerror(errno));
        return 1;
    }
    close(fd);

    test_basic();
    test_large_unaligned();
    test_flags_and_seek();
    test_threads();
    test_passthrough();

    printf("%d checks, %d failed\n", g_total, g_failed);
    return g_failed ? 1 : 0;
}
