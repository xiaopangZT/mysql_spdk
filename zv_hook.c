/*
 * 用同名函数覆盖系统的 open/read/write/lseek/close (配合 LD_PRELOAD 使用)。
 * ZVFS 的路径和 fd 转给 zvfs_*, 其余原样交给 libc。
 * SPDK/DPDK 内部也会走到这里, 因此非 ZVFS 的分支不能做任何多余的事。
 */

// fortify 会把 open/read 定义成内联函数, 与这里的定义冲突
#undef _FORTIFY_SOURCE

#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <unistd.h>

#include "zv_fs.h"

static int (*real_open)(const char *, int, ...);
static int (*real_open64)(const char *, int, ...);
static ssize_t (*real_read)(int, void *, size_t);
static ssize_t (*real_write)(int, const void *, size_t);
static off_t (*real_lseek)(int, off_t, int);
static off64_t (*real_lseek64)(int, off64_t, int);
static int (*real_close)(int);

// 其他库的构造函数可能早于本库的构造函数调用这些接口, 所以用到时再解析
#define RESOLVE(name) \
    do { \
        if (real_##name == NULL) { \
            *(void **)(&real_##name) = dlsym(RTLD_NEXT, #name); \
        } \
    } while (0)

// 只有带这两类标志时, 调用者才会传第三个参数 mode
#define GET_MODE(flags, mode) \
    do { \
        if (((flags) & O_CREAT) || ((flags) & O_TMPFILE) == O_TMPFILE) { \
            va_list ap; \
            va_start(ap, flags); \
            mode = va_arg(ap, mode_t); \
            va_end(ap); \
        } \
    } while (0)

int open(const char *path, int flags, ...) {
    mode_t mode = 0;
    GET_MODE(flags, mode);

    if (zvfs_is_path(path)) {
        return zvfs_open(path, flags, mode);
    }
    RESOLVE(open);
    return real_open(path, flags, mode);
}

// 以 _FILE_OFFSET_BITS=64 编译的程序调用的是 *64 版本
int open64(const char *path, int flags, ...) {
    mode_t mode = 0;
    GET_MODE(flags, mode);

    if (zvfs_is_path(path)) {
        return zvfs_open(path, flags, mode);
    }
    RESOLVE(open64);
    return real_open64(path, flags, mode);
}

ssize_t read(int fd, void *buf, size_t count) {
    if (zvfs_is_fd(fd)) {
        return zvfs_read(fd, buf, count);
    }
    RESOLVE(read);
    return real_read(fd, buf, count);
}

ssize_t write(int fd, const void *buf, size_t count) {
    if (zvfs_is_fd(fd)) {
        return zvfs_write(fd, buf, count);
    }
    RESOLVE(write);
    return real_write(fd, buf, count);
}

off_t lseek(int fd, off_t offset, int whence) {
    if (zvfs_is_fd(fd)) {
        return zvfs_lseek(fd, offset, whence);
    }
    RESOLVE(lseek);
    return real_lseek(fd, offset, whence);
}

off64_t lseek64(int fd, off64_t offset, int whence) {
    if (zvfs_is_fd(fd)) {
        return zvfs_lseek(fd, offset, whence);
    }
    RESOLVE(lseek64);
    return real_lseek64(fd, offset, whence);
}

int close(int fd) {
    if (zvfs_is_fd(fd)) {
        return zvfs_close(fd);
    }
    RESOLVE(close);
    return real_close(fd);
}
