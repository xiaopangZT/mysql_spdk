#ifndef ZV_FS_H
#define ZV_FS_H

#include <stdbool.h>
#include <sys/types.h>

// 只有以该前缀开头的路径由 ZVFS 处理
#define ZVFS_PATH_PREFIX "/zvfs/"

/*
 * 语义与同名的 POSIX 函数一致: 出错返回 -1 并设置 errno。
 * 第一次 zvfs_open 时初始化 SPDK, 配置文件由环境变量 ZVFS_CONFIG 指定。
 */
int zvfs_open(const char *path, int flags, ...);
ssize_t zvfs_read(int fd, void *buf, size_t count);
ssize_t zvfs_write(int fd, const void *buf, size_t count);
off_t zvfs_lseek(int fd, off_t offset, int whence);
int zvfs_close(int fd);

// 判断路径或 fd 是否归 ZVFS 管理
bool zvfs_is_path(const char *path);
bool zvfs_is_fd(int fd);

#endif
