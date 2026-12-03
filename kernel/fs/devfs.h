#ifndef NASEED_DEVFS_H
#define NASEED_DEVFS_H
#include "vfs.h"

/* Read-only device namespace, not a device registry. The individual class
 * owners publish and withdraw endpoints through nas_chrdev_node_register(). */
extern const struct nas_vfs_type nas_devfs_type;
/* External-root dynamic device namespace, backed by the SAME genuine
 * registered character/block device owners, with Linux devtmpfs identity. */
extern const struct nas_vfs_type nas_devtmpfs_type;
/* Mounted devpts uses the same live PTY owners as /dev/ptmx and class nodes. */
extern const struct nas_vfs_type nas_devpts_type;
int nas_vfs_mount_devpts(uint32_t gid,uint32_t mode,uint32_t ptmxmode);
int nas_vfs_umount_devpts(void);

#endif
