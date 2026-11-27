#ifndef _TYPES_H_
#define _TYPES_H_

#include <stdint.h>

#define MAX_NAME_LEN 128  /* 名称字段的容量，包括终止符 */
#define NEWFS_DIRECT 24   /* 一个目录 inode 可直接索引的数据块数 */

struct custom_options {
    const char *device;
};

/* 磁盘超级块。各区域的起点使用磁盘逻辑块编号。 */
struct newfs_super {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint32_t block_count;
    uint32_t inode_map;
    uint32_t data_map;
    uint32_t inode_start;
    uint32_t inode_count;
    uint32_t data_start;
    uint32_t data_count;
    uint32_t root_ino;
};

/* 磁盘 inode。子项名称保存在目录数据块中。 */
struct newfs_inode {
    uint32_t mode;
    uint32_t entries;  /* 磁盘上的子目录项数量 */
    uint32_t parent;   /* 父目录的 inode 编号 */
    uint32_t nlink;
    int64_t atime;
    int64_t mtime;
    uint32_t blocks[NEWFS_DIRECT];  /* 数据区内的编号，也是数据块位图下标 */
};

/* 父目录的数据块保存这种记录，用名称关联子 inode。 */
struct newfs_dentry {
    char name[MAX_NAME_LEN];
    uint32_t ino;
};

#endif
