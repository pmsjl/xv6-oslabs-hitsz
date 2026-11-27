#define _XOPEN_SOURCE 700
#define FUSE_USE_VERSION 26
#include <errno.h>
#include <fuse.h>
#include <stdlib.h>
#include <string.h>
#include "../include/ddriver.h"

#define DEMO_DEFAULT_PERM 0777
/* 课程镜像的根目录数据从逻辑块 500 开始。 */
#define DEMO_ROOT_BLOCK 500

/* demo 的内存超级块，记录设备参数。 */
struct demo_super {
    int driver_fd;  /* 模拟磁盘的文件描述符 */
    int sz_io;      /* 驱动单次读写的字节数 */
    int sz_disk;    /* 磁盘总容量，单位为字节 */
    int sz_blks;    /* 逻辑块大小，单位为字节 */
};

/* 磁盘上的目录项只保存一个文件名。 */
struct demo_dentry {
    char fname[128];
};

static struct demo_super super;
static struct demo_dentry root_entry;

/* 打开镜像并读取根目录项，供 FUSE 回调使用。 */
static int demo_mount(void)
{
    super.driver_fd = ddriver_open(NULL);
    if (super.driver_fd < 0)
        return super.driver_fd;
    if (ddriver_ioctl(super.driver_fd, IOC_REQ_DEVICE_IO_SZ, &super.sz_io) != 0 ||
        ddriver_ioctl(super.driver_fd, IOC_REQ_DEVICE_SIZE, &super.sz_disk) != 0 ||
        super.sz_io != 512 || super.sz_disk / (2 * super.sz_io) <= DEMO_ROOT_BLOCK)
        return -EIO;
    /* 一个逻辑块由两个 I/O 块组成，定位一次后连续读取。 */
    super.sz_blks = 2 * super.sz_io;

    const off_t off = (off_t)DEMO_ROOT_BLOCK * super.sz_blks;
    char block[1024];
    if (ddriver_seek(super.driver_fd, off, SEEK_SET) != off)
        return -EIO;
    for (int i = 0; i < super.sz_blks; i += super.sz_io)
        if (ddriver_read(super.driver_fd, block + i, super.sz_io) != super.sz_io)
            return -EIO;

    /* 目录项位于块首。确认名称有终止符后，再检查名称本身。 */
    memcpy(&root_entry, block, sizeof(root_entry));
    if (!root_entry.fname[0] || !memchr(root_entry.fname, 0, sizeof(root_entry.fname)) ||
        strchr(root_entry.fname, '/') || !strcmp(root_entry.fname, ".") ||
        !strcmp(root_entry.fname, ".."))
        return -EINVAL;
    return 0;
}

/* 卸载和提前退出共用这段设备关闭逻辑。 */
static void demo_umount(void *p)
{
    (void)p;
    if (super.driver_fd >= 0) {
        if (ddriver_close(super.driver_fd) < 0) {
            fputs("demo: close failed\n", stderr);
            exit(EXIT_FAILURE);
        }
        super.driver_fd = -1;
    }
}

/* 返回根目录或镜像中登记的普通文件的属性。 */
static int demo_getattr(const char *path, struct stat *stbuf)
{
    memset(stbuf, 0, sizeof(*stbuf));
    if (!strcmp(path, "/")) {
        stbuf->st_mode = S_IFDIR | DEMO_DEFAULT_PERM;
        stbuf->st_nlink = 2;
    } else if (path[0] == '/' && !strcmp(path + 1, root_entry.fname)) {
        stbuf->st_mode = S_IFREG | 0444;
        stbuf->st_nlink = 1;
    } else {
        return -ENOENT;
    }
    return 0;
}

/* 列举根目录。给 filler 传入 0，让 FUSE 一次收集全部目录项。 */
static int demo_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                        off_t offset, struct fuse_file_info *fi)
{
    (void)offset;
    (void)fi;
    if (strcmp(path, "/"))
        return -ENOTDIR;
    if (!filler(buf, ".", NULL, 0) && !filler(buf, "..", NULL, 0))
        filler(buf, root_entry.fname, NULL, 0);
    return 0;
}

static struct fuse_operations ops = {
    .destroy = demo_umount,
    .getattr = demo_getattr,
    .readdir = demo_readdir,
};

int main(int argc, char *argv[])
{
    /* 先准备好镜像，读盘失败时可以直接返回退出状态。 */
    const int ret = demo_mount();
    if (ret < 0) {
        fprintf(stderr, "demo: %s\n", strerror(-ret));
        demo_umount(NULL);
        return EXIT_FAILURE;
    }
    const int result = fuse_main(argc, argv, &ops, NULL);
    demo_umount(NULL);
    return result;
}
