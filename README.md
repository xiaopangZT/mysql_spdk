# ZVFS：基于 SPDK Blobstore 的用户态文件接口原型

ZVFS 在 SPDK Blobstore 之上封装了一层 POSIX 风格的文件接口，编译成 `libzvfs.so`。
程序用 `LD_PRELOAD` 加载它之后，对 `/zvfs/` 开头路径的 `open/read/write/lseek/close`
由 ZVFS 在用户态处理，不需要修改程序代码；其他路径照常走内核。

> **这是学习和验证用的原型，不能用来保存需要保留的数据。**
> 当前后端是内存盘，进程退出后所有文件都会消失。

## 工作原理

```
应用程序  open / read / write / lseek / close
   │
zv_hook.c   按路径前缀和 fd 分流 ──── 其他文件 ──→ libc → 内核
   │ /zvfs/
zv_fs.c     文件表、fd 表、字节粒度读写
   │        把请求投递到 SPDK 线程，用信号量等待完成
SPDK Blobstore（每个文件对应一个 blob）
   │
bdev: Malloc0（内存盘）
```

- **分流**：`open` 看路径是否以 `/zvfs/` 开头；其余调用看 fd，ZVFS 的 fd 从 `0x40000000` 开始。
- **启动**：第一次打开 ZVFS 文件时，另起一个线程运行 SPDK；进程正常退出时自动清理。
- **读写**：数据经过一块 128 KiB 的 DMA 中转缓冲区；首尾不对齐时先读出、修改，再写回。
- **空间**：文件按 cluster 为单位在写入时扩展。

`/zvfs/` 只是用于分流的字符串前缀，磁盘上没有这个目录，`ls`、`cat` 或其他进程都看不到其中的文件。

## 文件说明

| 文件 | 内容 |
|---|---|
| `zv_fs.c` / `zv_fs.h` | 文件接口的实现与声明 |
| `zv_hook.c` | 拦截系统调用并分流 |
| `zv_test.c` | 测试程序，只使用标准 POSIX 接口，不链接 SPDK |
| `zv_fs.json` | SPDK 配置，创建 256 MiB 的内存盘 `Malloc0` |
| `zvfs.map` | 限定 so 导出的符号，不暴露 SPDK 内部符号 |
| `Makefile` | 编译 `libzvfs.so` 和 `zv_test` |

## 编译

本目录需要放在 SPDK 源码树的 `examples/mysql/` 下，Makefile 按这个相对位置查找 SPDK。
开发时使用的版本是 SPDK `v27.01-pre`，系统为 Ubuntu 24.04（WSL2）。

先编译 SPDK（在 SPDK 根目录，使用默认的静态库配置）：

```bash
git submodule update --init
sudo scripts/pkgdep.sh
./configure
make -j$(nproc)
```

再编译本项目：

```bash
cd examples/mysql
make
```

## 运行测试

以下命令在 `examples/mysql/` 目录下执行。

**大页模式**（需要 root）：

```bash
# 如果还没有分配大页：分配 1024 个 2 MiB 页，共 2 GiB
echo 1024 | sudo tee /proc/sys/vm/nr_hugepages

sudo LD_PRELOAD=$PWD/libzvfs.so ZVFS_CONFIG=$PWD/zv_fs.json ./zv_test
```

**普通内存模式**（不需要 root，会申请 1 GiB 内存）：

```bash
ZVFS_NO_HUGE=1 LD_PRELOAD=$PWD/libzvfs.so ZVFS_CONFIG=$PWD/zv_fs.json ./zv_test
```

成功时最后一行是：

```
72 checks, 0 failed
```

输出中的下面两类日志是**预期的**，来自故意写超出容量、检查是否返回 `ENOSPC` 的用例
（`-28` 即 `-ENOSPC`）：

```
blobstore.c: ... bs_resize_unfreeze_cpl: *ERROR*: Unfreeze failed, ctx->rc=-28
zv_fs.c: ... zvfs_sync_call: *ERROR*: resize blob failed: -28
```

## 在自己的程序中使用

代码照常使用 POSIX 接口，只需让路径以 `/zvfs/` 开头：

```c
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    const char *msg = "hello world\n";
    char buf[64] = {0};

    int fd = open("/zvfs/test.txt", O_CREAT | O_RDWR, 0644);
    if (fd < 0) {
        perror("open");
        return 1;
    }
    if (write(fd, msg, strlen(msg)) < 0 || lseek(fd, 0, SEEK_SET) < 0 ||
        read(fd, buf, sizeof(buf) - 1) < 0) {
        perror("io");
        close(fd);
        return 1;
    }
    printf("%s", buf);
    close(fd);
    return 0;
}
```

```bash
gcc -U_FORTIFY_SOURCE -o demo demo.c
ZVFS_NO_HUGE=1 LD_PRELOAD=$PWD/libzvfs.so ZVFS_CONFIG=$PWD/zv_fs.json ./demo
```

编译时加 `-U_FORTIFY_SOURCE`，是因为开启 fortify 后编译器可能改为调用 `__open_2`、
`__read_chk` 等函数，这些目前没有拦截。

## 配置

| 项目 | 作用 |
|---|---|
| `ZVFS_CONFIG` | 必填，SPDK JSON 配置文件路径。配置中必须有名为 `Malloc0` 的 bdev |
| `ZVFS_NO_HUGE=1` | 可选，不使用大页 |
| `zv_fs.json` 中的 `num_blocks` | 内存盘容量（块大小 512 字节） |
| `zv_fs.h` 中的 `ZVFS_PATH_PREFIX` | 路径前缀，修改后需重新编译 |

## 支持范围

已实现：

| 接口 | 说明 |
|---|---|
| `open` / `open64` | 支持读写模式、`O_CREAT`、`O_EXCL`、`O_TRUNC`、`O_APPEND`；`mode` 权限位被忽略 |
| `read` / `write` | 任意长度和偏移 |
| `lseek` / `lseek64` | `SEEK_SET`、`SEEK_CUR`、`SEEK_END`；越过末尾写入时，空洞补零并占用空间 |
| `close` | 只释放 fd，文件保留到进程退出 |

出错时返回 -1 并设置 `errno`。SPDK 初始化失败时 `open` 返回 `EIO`，原因打印在日志里；
个别 DPDK 层面的错误（例如启动参数错误）会直接结束整个进程。

## 已知限制

- **不持久化**：数据在内存中，文件名和大小也只记录在内存里。
- **单进程**：进程之间不共享文件，不支持 `fork` 出的子进程。
- **接口不全**：没有 `pread/pwrite`、`fsync`、`stat`、`unlink`、`rename`、`dup`、`mmap`、
  异步 IO 和目录操作；`fopen`、`openat` 也拦截不到。
- **容量上限**：最多 128 个文件、1024 个同时打开的 fd，文件名不超过 127 字节，没有目录层级。
- **并发**：所有操作共用一把锁，串行执行。
- **空间不足**：整次写入返回 `ENOSPC`，不做部分写入。
- **性能**：尚未做过任何性能测试。

## 关于用于 MySQL

目录名 `mysql` 表示设想中的应用场景，**目前还不能用于 MySQL**。至少需要：

1. 使用真实 NVMe 盘，已有数据时加载而不是重新初始化，并持久化文件元数据。
2. 补齐数据库需要的接口，尤其是 `fsync`、`pread/pwrite` 和异步 IO。
3. 去掉全局锁，支持多个 IO 同时进行。
4. 通过崩溃和断电恢复测试。
5. 与内核文件系统做性能对比，确认确实有收益。
