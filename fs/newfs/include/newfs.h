#ifndef _NEWFS_H_
#define _NEWFS_H_

#define FUSE_USE_VERSION 26
#include <fuse.h>
#include "ddriver.h"
#include "types.h"

#define NEWFS_MAGIC UINT32_C(0x4e465335)  /* 超级块中的格式标记 */
#define NEWFS_DEFAULT_PERM 0777          /* 首次挂载时根目录的权限 */

/* newfs.c 中实现的 FUSE 回调。 */
void newfs_destroy(void *);
int newfs_mkdir(const char *, mode_t);
int newfs_getattr(const char *, struct stat *);
int newfs_readdir(const char *, void *, fuse_fill_dir_t, off_t, struct fuse_file_info *);
int newfs_mknod(const char *, mode_t, dev_t);
int newfs_utimens(const char *, const struct timespec [2]);

#endif
