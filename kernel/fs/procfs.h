#ifndef NASEED_FS_PROCFS_H
#define NASEED_FS_PROCFS_H
#include <stdint.h>
#include <stdbool.h>
/* Kernel Task/VM statistics in a volatile namespace, with only the
 * standard privileged hostname sysctl writable. */
enum nas_proc_kind {
    NAS_PROC_NONE=0, NAS_PROC_ROOT, NAS_PROC_PID_DIR,
    NAS_PROC_MEMINFO, NAS_PROC_UPTIME, NAS_PROC_VERSION, NAS_PROC_CPUINFO,
    NAS_PROC_PID_STAT, NAS_PROC_PID_STATUS, NAS_PROC_PID_COMM,
    NAS_PROC_PID_CMDLINE, NAS_PROC_STAT, NAS_PROC_LOADAVG,
    NAS_PROC_VMSTAT, NAS_PROC_PID_STATM,
    NAS_PROC_TASK_DIR, NAS_PROC_TID_DIR,
    NAS_PROC_FD_DIR, NAS_PROC_FDINFO_DIR,
    NAS_PROC_FD_LINK, NAS_PROC_FDINFO_FILE,
    NAS_PROC_PID_MAPS,
    NAS_PROC_MOUNTS, NAS_PROC_FILESYSTEMS,
    NAS_PROC_PID_CWD_LINK,
    NAS_PROC_SYS_DIR, NAS_PROC_SYS_KERNEL_DIR, NAS_PROC_SYS_HOSTNAME,
    NAS_PROC_LOCKS, NAS_PROC_SLABINFO,
    NAS_PROC_SYSVIPC_DIR, NAS_PROC_SYSVIPC_SHM,
    NAS_PROC_SYSVIPC_SEM, NAS_PROC_SYSVIPC_MSG,
    NAS_PROC_NET_DIR, NAS_PROC_NET_RESOLV, NAS_PROC_NET_DEV,
    NAS_PROC_NET_STAT_DIR, NAS_PROC_NET_STAT_RT_CACHE,
    NAS_PROC_NET_STAT_NASEED_LINK,
    /* Append only: numeric procfs inode identifiers must not shift. */
    NAS_PROC_CMDLINE, NAS_PROC_DEVICES, NAS_PROC_PARTITIONS,
    NAS_PROC_NET_UNIX, NAS_PROC_PID_CGROUP, NAS_PROC_PID_MOUNTINFO
};
/* pid identifies the actual TID for task/<tid>; tgid records the
 * parent process directory. The same node is owned by the shared FD.
 * Neither a second task registry nor a per-app synthetic /proc overlay. */
struct nas_proc_node {uint8_t kind;uint64_t pid,tgid;uint16_t fd;};
bool nas_proc_lookup(const char *path,struct nas_proc_node *out);
/* Component lookup from stable procfs directory inode identity. */
bool nas_proc_find_child(uint64_t dir_ino,const char *name,struct nas_proc_node *out);
bool nas_proc_directory_from_ino(uint64_t dir_ino,struct nas_proc_node *out);
/* Stable procfd inode identity -> original PID and descriptor number.
 * Never reinterpret inherited /proc/self symlinks via caller pathname. */
bool nas_proc_fd_link_from_ino(uint64_t ino,struct nas_proc_node *out);
/* One stable inverse of nas_proc_ino for directories, regular files and
 * procfd links, regardless of current task or original pathname. */
bool nas_proc_node_from_ino(uint64_t ino,struct nas_proc_node *out);
bool nas_proc_is_dir(struct nas_proc_node node);
uint32_t nas_proc_mode(struct nas_proc_node node);
bool nas_proc_dir_path(struct nas_proc_node node,char path[256]);
uint64_t nas_proc_ino(struct nas_proc_node node);
/* Dynamic fd symlink target for readlink/readlinkat. No copied FD table. */
int64_t nas_proc_readlink(struct nas_proc_node node,char *target,unsigned cap);
bool nas_proc_child(struct nas_proc_node directory,unsigned index,
                    char name[32],struct nas_proc_node *node);
int64_t nas_proc_read(struct nas_proc_node node,uint64_t offset,
                      uint8_t *output,unsigned size);
int64_t nas_proc_write(struct nas_proc_node node,uint64_t offset,
                       const uint8_t *source,uint64_t length);
#endif
