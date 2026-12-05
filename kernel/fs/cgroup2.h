#ifndef NASEED_CGROUP2_H
#define NASEED_CGROUP2_H
#include <stddef.h>

struct nas_task;

/* Single initial cgroup hierarchy, independent of its VFS attachment. */
int nas_vfs_mount_cgroup2(void);
int nas_vfs_umount_cgroup2(void);
int nas_cgroup2_task_path(const struct nas_task *, char *, size_t);

#endif
