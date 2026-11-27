#define _XOPEN_SOURCE 700

#include "newfs.h"
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#define OPTION(t, p) { t, offsetof(struct custom_options, p), 1 }

/* 各磁盘区域以逻辑块为单位，排列顺序与 fs.layout 一致。 */
enum {
    IO_SIZE = 512,
    BLOCK_SIZE = 1024,
    DISK_BLOCKS = 4096,
    INODE_MAP = 1,
    DATA_MAP = 2,
    INODE_START = 3,
    INODE_BLOCKS = 128,
    DATA_START = INODE_START + INODE_BLOCKS,
    DATA_COUNT = DISK_BLOCKS - DATA_START,
    INODES_PER_BLOCK = BLOCK_SIZE / sizeof(struct newfs_inode),
    INODE_COUNT = INODE_BLOCKS * INODES_PER_BLOCK,
    ENTRIES_PER_BLOCK = BLOCK_SIZE / sizeof(struct newfs_dentry),
    MAX_ENTRIES = NEWFS_DIRECT * ENTRIES_PER_BLOCK,
};

_Static_assert(sizeof(struct newfs_super) == 44, "super size");
_Static_assert(sizeof(struct newfs_inode) == 128, "inode size");
_Static_assert(sizeof(struct newfs_dentry) == 132, "dentry size");
_Static_assert(INODE_COUNT <= BLOCK_SIZE * 8 && DATA_COUNT <= BLOCK_SIZE * 8, "bitmap size");

/* 用于 FUSE 文件系统解析参数。 */
static const struct fuse_opt option_spec[] = {
    OPTION("--device=%s", device),
    FUSE_OPT_END
};
static struct custom_options newfs_options;  /* 全局选项，默认使用用户家目录的镜像。 */
static const struct newfs_super super = {
    .magic = NEWFS_MAGIC, .version = 1, .block_size = BLOCK_SIZE,
    .block_count = DISK_BLOCKS, .inode_map = INODE_MAP, .data_map = DATA_MAP,
    .inode_start = INODE_START, .inode_count = INODE_COUNT,
    .data_start = DATA_START, .data_count = DATA_COUNT, .root_ino = 0,
};
static int driver_fd = -1;
/* 挂载时加载已用块，回调修改内存中的副本，卸载时统一写回。 */
static unsigned char inode_map[BLOCK_SIZE];
static unsigned char data_map[BLOCK_SIZE];
static struct newfs_inode inode_table[INODE_COUNT];
static char data_table[DATA_COUNT][BLOCK_SIZE];

static void disk_error(const char *operation)
{
    fprintf(stderr, "newfs: %s failed\n", operation);
    exit(EXIT_FAILURE);
}

/* 回调串行执行，读写一个逻辑块时只定位一次，再传输两个 I/O 块。 */
static void block_io(uint32_t block, void *buffer, int write)
{
    char *bytes = buffer;
    off_t off = (off_t)block * BLOCK_SIZE;
    if (block >= DISK_BLOCKS || ddriver_seek(driver_fd, off, SEEK_SET) != off)
        disk_error("seek");
    for (int i = 0; i < BLOCK_SIZE; i += IO_SIZE) {
        int ret = write ? ddriver_write(driver_fd, bytes + i, IO_SIZE)
                        : ddriver_read(driver_fd, bytes + i, IO_SIZE);
        if (ret != IO_SIZE)
            disk_error(write ? "write" : "read");
    }
}

static int bit_test(const unsigned char *map, uint32_t index)
{
    return (map[index / 8] >> (index % 8)) & 1;
}

static void bit_set(unsigned char *map, uint32_t index)
{
    map[index / 8] |= 1u << (index % 8);
}

/* 返回第一个空闲编号。返回 count 表示位图已满。 */
static uint32_t free_bit(const unsigned char *map, uint32_t count)
{
    uint32_t index = 0;
    while (index < count && bit_test(map, index))
        ++index;
    return index;
}

static int read_inode(uint32_t ino, struct newfs_inode *inode)
{
    if (ino >= INODE_COUNT || !bit_test(inode_map, ino))
        return -EIO;
    *inode = inode_table[ino];
    if ((!S_ISDIR(inode->mode) && !S_ISREG(inode->mode)) ||
        inode->entries > MAX_ENTRIES || inode->parent >= INODE_COUNT ||
        !bit_test(inode_map, inode->parent) ||
        (S_ISREG(inode->mode) && (inode->entries || inode->nlink != 1)) ||
        (S_ISDIR(inode->mode) && (inode->nlink < 2 || inode->nlink > inode->entries + 2)))
        return -EIO;
    return 0;
}

/* 按位图传输已用的数据块，以及至少包含一个已用 inode 的 inode 块。 */
static void sync_volume(int write)
{
    for (uint32_t i = 0; i < INODE_BLOCKS; ++i) {
        uint32_t first = i * INODES_PER_BLOCK;
        for (uint32_t j = first; j < first + INODES_PER_BLOCK; ++j) {
            if (bit_test(inode_map, j)) {
                block_io(INODE_START + i, &inode_table[first], write);
                break;
            }
        }
    }
    for (uint32_t i = 0; i < DATA_COUNT; ++i)
        if (bit_test(data_map, i))
            block_io(DATA_START + i, data_table[i], write);
}

static const char *read_entries(const struct newfs_inode *inode, uint32_t slot)
{
    uint32_t data = inode->blocks[slot];
    if (data >= DATA_COUNT || !bit_test(data_map, data))
        return NULL;
    return data_table[data];
}

static int get_entry(const char *block, uint32_t index, struct newfs_dentry *entry)
{
    memcpy(entry, block + index * sizeof(*entry), sizeof(*entry));
    if (!entry->name[0] || !memchr(entry->name, 0, sizeof(entry->name)) ||
        entry->ino == super.root_ino || entry->ino >= INODE_COUNT ||
        !bit_test(inode_map, entry->ino))
        return -EIO;
    return 0;
}

static int find_child(const struct newfs_inode *dir, const char *name, size_t len,
                      uint32_t *ino)
{
    if (!S_ISDIR(dir->mode))
        return -ENOTDIR;
    if (!len || len >= MAX_NAME_LEN)
        return len ? -ENAMETOOLONG : -EINVAL;

    const char *block = NULL;
    for (uint32_t index = 0; index < dir->entries; ++index) {
        /* 商表示目录中的块位置，余数表示块内的目录项位置。 */
        uint32_t within = index % ENTRIES_PER_BLOCK;
        if (within == 0 && !(block = read_entries(dir, index / ENTRIES_PER_BLOCK)))
            return -EIO;
        struct newfs_dentry entry;
        int ret;
        if ((ret = get_entry(block, within, &entry)) < 0)
            return ret;
        if (strlen(entry.name) == len && !memcmp(entry.name, name, len)) {
            *ino = entry.ino;
            return 0;
        }
    }
    return -ENOENT;
}

/* 从根 inode 逐级查找。length 可以只覆盖待创建路径的父目录。 */
static int resolve(const char *path, size_t length, uint32_t *ino, struct newfs_inode *inode)
{
    if (!length || path[0] != '/')
        return -EINVAL;
    *ino = super.root_ino;
    int ret = read_inode(*ino, inode);
    size_t start = 1;
    while (ret == 0 && start < length) {
        while (start < length && path[start] == '/')
            ++start;
        if (start == length)
            break;
        size_t end = start;
        while (end < length && path[end] != '/')
            ++end;
        size_t len = end - start;
        const char *part = path + start;
        if (!S_ISDIR(inode->mode))
            return -ENOTDIR;
        /* 通过当前 inode 和 parent 处理 . 和 ..，磁盘上无需存这两项。 */
        if (len == 2 && !memcmp(part, "..", 2))
            *ino = inode->parent;
        else if (len != 1 || part[0] != '.')
            ret = find_child(inode, part, len, ino);
        if (ret == 0)
            ret = read_inode(*ino, inode);
        start = end;
    }
    return ret;
}

/* 初始化空白镜像，或按超级块和位图恢复已有文件系统。 */
static int load_volume(void)
{
    driver_fd = ddriver_open((char *)newfs_options.device);
    if (driver_fd < 0)
        return driver_fd;
    /* 镜像交给一个进程独占，锁随设备关闭而释放。 */
    if (flock(driver_fd, LOCK_EX | LOCK_NB) < 0)
        return -errno;

    int io_size, disk_size;
    if (ddriver_ioctl(driver_fd, IOC_REQ_DEVICE_IO_SZ, &io_size) != 0 ||
        ddriver_ioctl(driver_fd, IOC_REQ_DEVICE_SIZE, &disk_size) != 0 ||
        io_size != IO_SIZE || disk_size != DISK_BLOCKS * BLOCK_SIZE)
        return -EIO;

    char block[BLOCK_SIZE];
    const char blank[BLOCK_SIZE] = {0};
    block_io(0, block, 0);
    if (!memcmp(block, blank, sizeof(block))) {
        struct newfs_inode root = {
            .mode = S_IFDIR | NEWFS_DEFAULT_PERM, .parent = super.root_ino,
            .nlink = 2, .atime = time(NULL), .mtime = time(NULL),
        };
        inode_table[super.root_ino] = root;
        bit_set(inode_map, super.root_ino);
    } else {
        struct newfs_inode root;
        if (memcmp(block, &super, sizeof(super)))
            return -EINVAL;
        block_io(INODE_MAP, inode_map, 0);
        block_io(DATA_MAP, data_map, 0);
        sync_volume(0);
        if (read_inode(super.root_ino, &root) < 0 || !S_ISDIR(root.mode) ||
            root.parent != super.root_ino)
            return -EIO;
    }
    return 0;
}

/**
 * 挂载文件系统，打开镜像并恢复根目录、位图和 inode。
 * conn_info 保存 FUSE 连接信息。
 */
static void *newfs_init(struct fuse_conn_info *conn_info)
{
    (void)conn_info;
    int ret = load_volume();
    if (ret < 0) {
        fprintf(stderr, "newfs: %s\n", strerror(-ret));
        if (driver_fd >= 0)
            ddriver_close(driver_fd);
        exit(EXIT_FAILURE);
    }
    return NULL;
}

/**
 * 卸载文件系统，写回 inode、目录数据、位图和超级块，再关闭镜像。
 * p 是 FUSE 传入的私有数据。
 */
void newfs_destroy(void *p)
{
    (void)p;
    if (driver_fd >= 0) {
        char block[BLOCK_SIZE] = {0};
        sync_volume(1);
        block_io(INODE_MAP, inode_map, 1);
        block_io(DATA_MAP, data_map, 1);
        memcpy(block, &super, sizeof(super));
        block_io(0, block, 1);
        if (fsync(driver_fd) < 0)
            disk_error("fsync");
        if (ddriver_close(driver_fd) < 0)
            disk_error("close");
        driver_fd = -1;
    }
}

/* mkdir 和 mknod 共用创建流程，检查通过后再登记新条目。 */
static int create_entry(const char *path, mode_t mode)
{
    const char *slash = strrchr(path, '/');
    if (!slash)
        return -EINVAL;
    const char *name = slash + 1;
    size_t len = strlen(name);
    if (!len || !strcmp(name, ".") || !strcmp(name, ".."))
        return -EEXIST;
    if (len >= MAX_NAME_LEN)
        return -ENAMETOOLONG;

    uint32_t parent_ino, ino;
    struct newfs_inode parent;
    size_t parent_len = slash == path ? 1 : (size_t)(slash - path);
    int ret = resolve(path, parent_len, &parent_ino, &parent);
    if (ret < 0)
        return ret;
    ret = find_child(&parent, name, len, &ino);
    if (ret != -ENOENT)
        return ret == 0 ? -EEXIST : ret;
    ino = free_bit(inode_map, INODE_COUNT);
    if (ino == INODE_COUNT || parent.entries == MAX_ENTRIES)
        return -ENOSPC;

    /* 新目录项写入父目录的数据块，只有需要新块时才分配。 */
    uint32_t slot = parent.entries / ENTRIES_PER_BLOCK;
    uint32_t within = parent.entries % ENTRIES_PER_BLOCK;
    if (within == 0) {
        uint32_t data = free_bit(data_map, DATA_COUNT);
        if (data == DATA_COUNT)
            return -ENOSPC;
        parent.blocks[slot] = data;
        memset(data_table[data], 0, BLOCK_SIZE);
    } else if (!read_entries(&parent, slot))
        return -EIO;

    time_t now = time(NULL);
    struct newfs_inode inode = {
        .mode = mode, .parent = parent_ino, .nlink = S_ISDIR(mode) ? 2 : 1,
        .atime = now, .mtime = now,
    };
    struct newfs_dentry entry = {.ino = ino};
    memcpy(entry.name, name, len + 1);
    memcpy(data_table[parent.blocks[slot]] + within * sizeof(entry), &entry, sizeof(entry));
    inode_table[ino] = inode;
    bit_set(inode_map, ino);
    if (within == 0)
        bit_set(data_map, parent.blocks[slot]);
    ++parent.entries;
    parent.mtime = now;
    if (S_ISDIR(mode))
        ++parent.nlink;
    inode_table[parent_ino] = parent;
    return 0;
}

/**
 * 创建目录。
 * path 是相对于挂载点的路径，mode 保存创建权限。
 * 成功返回 0，失败返回负数错误码。
 */
int newfs_mkdir(const char *path, mode_t mode)
{
    return create_entry(path, S_IFDIR | (mode & 0777));
}

/**
 * 创建普通文件。
 * path 是相对于挂载点的路径，mode 保存文件类型和权限。
 * dev 用于设备文件，本实验创建普通文件时忽略。
 * 成功返回 0，失败返回负数错误码。
 */
int newfs_mknod(const char *path, mode_t mode, dev_t dev)
{
    (void)dev;
    if (!S_ISREG(mode))
        return -EOPNOTSUPP;
    return create_entry(path, S_IFREG | (mode & 0777));
}

/**
 * 获取文件或目录的属性。
 * path 是相对于挂载点的路径，st 接收文件属性。
 * 成功返回 0，失败返回负数错误码。
 */
int newfs_getattr(const char *path, struct stat *st)
{
    uint32_t ino;
    struct newfs_inode inode;
    int ret = resolve(path, strlen(path), &ino, &inode);
    if (ret < 0)
        return ret;
    const struct fuse_context *context = fuse_get_context();
    memset(st, 0, sizeof(*st));
    st->st_ino = (ino_t)ino + 1;
    st->st_mode = inode.mode;
    st->st_nlink = inode.nlink;
    st->st_uid = context->uid;
    st->st_gid = context->gid;
    st->st_blksize = BLOCK_SIZE;
    st->st_atime = inode.atime;
    st->st_mtime = inode.mtime;
    if (S_ISDIR(inode.mode)) {
        uint32_t blocks = (inode.entries + ENTRIES_PER_BLOCK - 1) / ENTRIES_PER_BLOCK;
        /* st_blocks 以 512 B 为单位，st_size 以字节为单位。 */
        st->st_blocks = blocks * (BLOCK_SIZE / 512);
        st->st_size = blocks * BLOCK_SIZE;
    }
    return 0;
}

/**
 * 遍历目录项，填充至 buf，并交给 FUSE 输出。
 * path 是相对于挂载点的目录路径，fi 保存打开目录时的信息。
 * filler 把名称复制到 buf，stbuf 可以为 NULL，off 指定下次续读位置。
 * offset 是本次开始列举的位置，成功返回 0，失败返回负数错误码。
 */
int newfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t offset,
                  struct fuse_file_info *fi)
{
    (void)fi;
    uint32_t ino;
    struct newfs_inode inode;
    int ret = resolve(path, strlen(path), &ino, &inode);
    if (ret < 0)
        return ret;
    if (!S_ISDIR(inode.mode))
        return -ENOTDIR;
    if (offset < 0)
        return -EINVAL;
    /* . 和 .. 占用前两个位置，普通目录项从位置 2 开始。 */
    if (offset == 0 && filler(buf, ".", NULL, 1))
        return 0;
    if (offset <= 1 && filler(buf, "..", NULL, 2))
        return 0;
    if (offset >= (off_t)inode.entries + 2)
        return 0;

    const char *block = NULL;
    const uint32_t start = offset > 2 ? (uint32_t)(offset - 2) : 0;
    for (uint32_t index = start; index < inode.entries; ++index) {
        uint32_t within = index % ENTRIES_PER_BLOCK;
        if ((index == start || within == 0) &&
            !(block = read_entries(&inode, index / ENTRIES_PER_BLOCK)))
            return -EIO;
        struct newfs_dentry entry;
        if ((ret = get_entry(block, within, &entry)) < 0)
            return ret;
        if (filler(buf, entry.name, NULL, (off_t)index + 3))
            break;
    }
    return 0;
}

/**
 * 修改文件访问时间和修改时间，供 touch 使用。
 * path 是相对于挂载点的路径，tv 保存两种时间。
 * inode 以秒为单位保存时间，成功返回 0，失败返回负数错误码。
 */
int newfs_utimens(const char *path, const struct timespec tv[2])
{
    uint32_t ino;
    struct newfs_inode inode;
    int ret = resolve(path, strlen(path), &ino, &inode);
    if (ret < 0)
        return ret;
    time_t now = time(NULL);
    if (!tv || tv[0].tv_nsec != UTIME_OMIT)
        inode.atime = !tv || tv[0].tv_nsec == UTIME_NOW ? now : tv[0].tv_sec;
    if (!tv || tv[1].tv_nsec != UTIME_OMIT)
        inode.mtime = !tv || tv[1].tv_nsec == UTIME_NOW ? now : tv[1].tv_sec;
    inode_table[ino] = inode;
    return 0;
}

/* FUSE 操作定义。 */
static struct fuse_operations operations = {
    .init = newfs_init,        /* 挂载文件系统 */
    .destroy = newfs_destroy,  /* 卸载文件系统 */
    .mkdir = newfs_mkdir,      /* 创建目录 */
    .getattr = newfs_getattr,  /* 获取文件属性 */
    .readdir = newfs_readdir,  /* 列举目录项 */
    .mknod = newfs_mknod,      /* 创建空文件 */
    .utimens = newfs_utimens,  /* 修改时间 */
    .flag_utime_omit_ok = 1,
};

/* FUSE 入口。 */
int main(int argc, char **argv)
{
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
    if (fuse_opt_parse(&args, &newfs_options, option_spec, NULL) < 0) {
        fuse_opt_free_args(&args);
        free((void *)newfs_options.device);
        return EXIT_FAILURE;
    }

    /* 各回调共同修改位图和内存数组，使用单线程依次处理请求。 */
    if (fuse_opt_add_arg(&args, "-s") < 0) {
        fuse_opt_free_args(&args);
        free((void *)newfs_options.device);
        return EXIT_FAILURE;
    }

    int ret = fuse_main(args.argc, args.argv, &operations, NULL);
    fuse_opt_free_args(&args);
    free((void *)newfs_options.device);
    return ret;
}
