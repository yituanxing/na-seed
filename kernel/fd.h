#ifndef NASEED_FD_H
#define NASEED_FD_H
#include <stdbool.h>
#include <stdint.h>
#include "fs/lookup.h"

/* Per-task descriptor entry and global shared open-description lifetime.
 * Descriptor table fields stay in nas_task; offset/status and reference
 * identity are shared by fork and dup, not copied per descriptor.
 * A return value of NAS_OPEN_FILE_LIMIT means no final description was released.
 */
struct nas_task;
struct nas_file_ops;
struct nas_chrdev_node;
/* System-wide open descriptions, independent of per-process FD count.
 * Concurrent original Alpine GTK/Wayland/VTE applications need more than
 * the old 128 shared descriptions. Keep the process-local 64-FD ABI and
 * every existing File refcount/final-close contract unchanged.
 *
 * Real Void/Xfce exhausted 256 Files across 41 live FD tables and
 * 378 task descriptors, with only one File lacking a user FD owner.
 * The later official Void Xfce + Thunar GUI exhausted 512/512 shared
 * Files with 62 live descriptor tables, 708 task FDs and ZERO unlinked
 * descriptions: capacity pressure, not evidence of lost kernel owners.
 * All slot owners (FD tables, epoll, SCM_RIGHTS, DRM/VirGL) already use
 * 16-bit identities; leave the 64 per-process FD ABI unchanged. */
#define NAS_OPEN_FILE_LIMIT 2048
#define NAS_FD_LIMIT 64
_Static_assert(NAS_OPEN_FILE_LIMIT <= UINT16_MAX + 1U,
               "OpenFile slot needs a wider index before raising limit");
_Static_assert(NAS_FD_LIMIT <= 64U,
               "pending FD reservation mask must cover each process FD");
#define NAS_FILE_ORIGIN_LIMIT 256U
/* Shared FD kind identities until the file-object refactor. */
enum { FD_CLOSED = 0, FD_UART = 1, FD_NULL = 2, FD_ZERO = 3,
       FD_BOOTFS = 4, FD_ARCHIVE = 5, FD_DIR = 6,
       FD_PIPE_R = 7, FD_PIPE_W = 8,
       FD_TTY = 11, FD_EPOLL = 12, FD_EVENTFD = 13,
       FD_SOCKET = 14, FD_PTY_MASTER = 15, FD_PTY_SLAVE = 16,
       FD_RANDOM = 17, FD_SIGNALFD = 18, FD_PIDFD = 19,
       FD_FRAMEBUFFER = 20, FD_EVDEV = 21, FD_INOTIFY = 22,
       FD_VT = 23, FD_TIMERFD = 24, FD_FIFO_RDWR = 25,
       FD_USB_SERIAL = 26, FD_DRM = 27, FD_GPU_DMABUF = 28 };
/* Descriptor-local entry. The open-file description is a separate
 * refcounted object: dup/fork share its offset, not the CLOEXEC bit. */
struct nas_fd_entry {
    uint16_t slot;
    uint8_t kind;
    uint8_t cloexec;
};
_Static_assert(sizeof(struct nas_fd_entry) == 4, "FD entry must be 4 bytes");
struct nas_fd_table {
    struct nas_fd_entry entries[NAS_FD_LIMIT];
};
struct nas_files {
    unsigned refs;
    /* Unpublished FD numbers reserved by blocking open-like syscalls.
     * CLONE_FILES siblings see one shared mask; fork copies no reservations.
     * A reservation holds an independent nas_files ref until commit/cancel. */
    uint64_t pending_fd_mask;
    struct nas_fd_table table;
};
struct nas_files *nas_files_new(void);
struct nas_files *nas_files_copy(const struct nas_files *);
struct nas_files *nas_files_get(struct nas_files *);
void nas_files_put(struct nas_files *);
void nas_fd_system_init(void);
void nas_fd_report_exhaustion(const char *operation);
/* Ownership-preserving placement API, shared by boot, regular files,
 * pipes, socket, eventfd and epoll.
 * reserve is read-only: it checks capacity without exposing partial FDs.
 * attach_owned transfers a previously accounted open-description ref
 * (AF_UNIX accept/SCM_RIGHTS), without incrementing it again. */
unsigned nas_fd_first_unused(const struct nas_task *task, unsigned minimum);
/* A pending FD is not open (reads/close return EBADF) but is unavailable to
 * every allocation/dup path until its owner commits or cancels. The returned
 * files_hold is a reference to the exact original CLONE_FILES table, even
 * when the issuing Task dies while a kernel worker is still operating.
 * Begin takes the lowest available FD; success requires exactly one commit
 * or cancel. Commit/cancel each release that one independent files ref. */
bool nas_fd_available(const struct nas_task *task, unsigned fd);
int nas_fd_pending_begin(struct nas_task *task, unsigned *fd,
                         struct nas_files **files_hold);
bool nas_fd_pending_valid(const struct nas_files *files_hold, unsigned fd);
bool nas_fd_pending_commit(struct nas_files *files_hold, unsigned fd);
bool nas_fd_pending_cancel(struct nas_files *files_hold, unsigned fd);
int nas_fd_reserve(const struct nas_task *task, unsigned minimum, unsigned count,
                   unsigned fds[2], unsigned slots[2], const char *operation);
/* Reserve a File slot only when its provider-specific lifecycle permits
 * reuse. Native network closes may still own their old worker ID after
 * the userspace FD is gone; this is a non-consuming admission predicate. */
int nas_fd_reserve_filtered(const struct nas_task *task,unsigned minimum,
                            unsigned count,unsigned fds[2],unsigned slots[2],
                            const char *operation,
                            bool (*slot_reusable)(unsigned slot));
bool nas_fd_install_new(struct nas_task *task, unsigned fd, unsigned slot,
                        uint8_t kind, uint64_t status_flags, bool cloexec);
bool nas_fd_attach_owned(struct nas_task *task, unsigned fd, unsigned slot,
                         uint8_t kind, bool cloexec);
unsigned nas_fd_close(struct nas_task *task, unsigned fd);
uint64_t nas_fd_clone(struct nas_task *task, uint64_t src, uint64_t dst,
                      bool cloexec); /* caller must close dst beforehand */
uint64_t nas_fd_duplicate(struct nas_task *task, uint64_t src,
                          uint64_t minimum, bool cloexec);
bool nas_task_hold_files(const struct nas_task *task);
/* One kernel-owned File reference, independent of a process FD table.
 * Pending syscalls and SCM_RIGHTS must keep the original description alive
 * across close/dup2 until their own final release. */
bool nas_fd_hold_description(unsigned slot);

/* Asynchronous providers (notably Netconn accept) must own an OpenFile slot
 * while a native worker is pending. A read-only nas_fd_reserve probe is NOT
 * a lease: another Task may allocate that slot before completion. The lease
 * holds exactly one kernel-owned description reference without publishing a
 * process FD; commit transfers it atomically, cancel releases it. Neither
 * operation introduces a separate socket/FD namespace. */
struct nas_fd_slot_lease { unsigned slot; uint64_t token; };
int nas_fd_slot_lease_begin(struct nas_fd_slot_lease *out,
                            const char *operation);
bool nas_fd_slot_lease_valid(struct nas_fd_slot_lease lease);
int nas_fd_slot_lease_commit(struct nas_fd_slot_lease lease,
                             struct nas_task *task,unsigned fd,uint8_t kind,
                             uint64_t status_flags,bool cloexec,
                             const struct nas_file_ops *provider_ops);
bool nas_fd_slot_lease_cancel(struct nas_fd_slot_lease lease);

/* Open-file descriptions are shared across fork/dup. FD_CLOEXEC and the
 * per-task mapping of FD number -> description remain task-local. This is a
 * fixed-capacity object table for now, not a heap allocator or full VFS. */
struct limine_file;
struct bootfs_entry;
/* Scalar provider state belongs to its shared File, not parallel slot tables.
 * These providers are mutually exclusive, and File installation/finalization
 * initialize and clear this storage as part of the ordinary lifetime. */
struct nas_timerfd_state {
    uint64_t deadline_ns,interval_ns,expirations,realtime_generation;
    uint32_t clockid;
    bool armed,cancel_on_set;
};
struct ep_state;
struct in_instance;
union nas_file_private {
    struct ep_state *epoll;
    struct in_instance *inotify;
    void *provider; /* Opaque File-owned heap state; validated by FileOps. */
    struct { uint64_t counter; bool semaphore; } eventfd;
    struct nas_timerfd_state timerfd;
    uint64_t pidfd_target;
    uint64_t signalfd_mask;
};
struct nas_open_file {
    union nas_file_private private;
    uint16_t refcount;
    /* Nonzero only while this OpenFile is a kernel-owned pending lease.
     * The token cannot be confused with the protocol stack's own handle. */
    uint64_t lease_token;
    uint64_t status_flags;
    uint64_t position;
    const struct nas_file_ops *ops;
    /* A class-published device node is pinned once for this shared File.
     * dup/fork/SCM_RIGHTS transfer File references, never extra node pins. */
    struct nas_chrdev_node *chrdev_node;
    /* Provider inode + mount pin owned by shared file description; pipes
     * and sockets leave these empty. fork/dup do not copy the inode view. */
    struct nas_fs_node vnode;
    bool vnode_pinned;
    /* Immutable bootstrap-device identity. Unlike origin_path, this is
     * authoritative for fstat after relative openat/dup/fork/rename. */
    struct {
        uint64_t dev, ino, rdev, mode, size;
        bool valid;
    } boot_identity;
    /* Owned positive Dentry and mount Path for directory openat/fchdir.
     * The existing vnode pin remains the independent File/inode owner;
     * dup/fork share this Dentry via their shared open description. */
    struct nas_vfs_path vpath;
    const struct limine_file *boot_file;
    /* Legacy procfs shadow PID/TGID/FD fields and bootfs entry pointer
     * were removed: all mounted File identities live in vnode+mount.
     * Keep only the non-VFS Limine module's opaque boot_file pointer. */
    /* Diagnostic-only open-time hint for procfs fd symlinks. The VFS Dentry is
     * authoritative. This heap string is optional on allocation failure,
     * shared across dup/fork and freed exactly once at File final close. */
    char *origin_path;
};
extern struct nas_open_file nas_open_files[NAS_OPEN_FILE_LIMIT];
static inline bool nas_file_slot_live(unsigned slot) {
    return slot<NAS_OPEN_FILE_LIMIT && nas_open_files[slot].refcount;
}
#endif
