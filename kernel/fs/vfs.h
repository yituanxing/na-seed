#ifndef NASEED_VFS_H
#define NASEED_VFS_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
/* Registered VFS providers; kernel-owned buffers only, never Linux user ABI.
 * nas_fs_node is a borrowed inode snapshot, not an owning open file. */
struct nas_fs_node;
struct nas_vfs_mount;
struct nas_posix_locks;
/* Live positive Dentry identity: refcounted parent/name/inode, with its
 * backend mount pinned for its exact incarnation. One nas_vfs_path owns
 * one Dentry reference and, if scoped, one mount-view reference; get/put
 * duplicate/release both explicitly.
 * The mount field is a typed identity, not a string prefix. */
struct nas_vfs_dentry;
struct nas_vfs_mount_view;
/* Linux PATH_MAX: shared syscall path copy and namei expansion limit.
 * Individual components retain NAME_MAX=255; legacy diagnostic path
 * projections may still use shorter fixed buffers without owning namei. */
#define NAS_VFS_WALK_PATH_LIMIT 4096U
struct nas_vfs_path {
    const struct nas_vfs_mount *mount;
    uint64_t mount_id;
    struct nas_vfs_dentry *dentry;
    struct nas_vfs_mount_view *view; /* owned, NULL for live default */
    bool file_write_lease; /* owned by the original writable open, not Path copies */
};
int nas_vfs_path_bind(const struct nas_fs_node *inode,
                      const char *canonical,struct nas_vfs_path *out);
int nas_vfs_path_get(const struct nas_vfs_path *source,
                     struct nas_vfs_path *out);
int nas_vfs_path_put(struct nas_vfs_path *path);
int nas_vfs_path_string(const struct nas_vfs_path *path,
                        char absolute[256]);
/* A display-only projection with explicit caller capacity. It traverses
 * the owned Dentry ancestry (never another namei), accepts PATH_MAX-1
 * bytes and leaves the destination untouched when it cannot fit. The
 * 256-byte entrypoint above remains a checked compatibility wrapper. */
int nas_vfs_path_string_buf(const struct nas_vfs_path *path,
                            char *absolute,size_t capacity);
/* Emit the native inotify close event once for a final shared OpenFile,
 * without letting the syscall layer traverse a stale pathname. */
void nas_vfs_notify_file_close(const struct nas_fs_node *node,bool writable);
/* Path-first namei owns a Dentry reference at each returned destination.
 * Borrowed start/root remain caller-owned throughout lookup.  Rootless
 * direct-ELF boot still reports ENOENT for '/' without inventing an inode. */
int nas_vfs_path_root(struct nas_vfs_path *out);
/* Explicit read-only routing for held snapshots; not ambient task namei. */
int nas_vfs_path_root_in_view(struct nas_vfs_mount_view *view,
                             struct nas_vfs_path *out);
int nas_vfs_path_lookup_child_in_view(struct nas_vfs_mount_view *view,
                                    const struct nas_vfs_path *parent,
                                    const char *name,struct nas_vfs_path *out);
int nas_vfs_path_node(const struct nas_vfs_path *path,struct nas_fs_node *out);
int nas_vfs_path_parent(const struct nas_vfs_path *current,
                        const struct nas_vfs_path *root_clamp,
                        struct nas_vfs_path *out);
int nas_vfs_path_lookup_child(const struct nas_vfs_path *parent,
                              const char *name,struct nas_vfs_path *out);
/* Check an owned Path against a root clamp by Dentry ancestry, not strings. */
bool nas_vfs_path_beneath(const struct nas_vfs_path *path,
                         const struct nas_vfs_path *root);
/* Backend-owned directory metadata in kernel memory, independent of
 * Linux userspace dirent64 layout or any concrete filesystem structures. */
struct nas_vfs_dirent {
    uint64_t ino;
    uint8_t dtype;
    uint8_t name_len;
    char name[256];
};
/* Filesystem-owned capacity and identity, deliberately independent of
 * native Linux statfs/statvfs wire layouts and ISA packing. Unknown inode
 * capacity is zero; never report the host's filesystem statistics. */
struct nas_vfs_statfs {
    uint64_t magic, block_size, blocks, free_blocks, available_blocks;
    uint64_t files, free_files, fragment_size, name_max;
    bool effective_read_only; /* populated by VFS, never a provider hint */
};
enum nas_vfs_rename_invalidated {
    NAS_VFS_RENAME_INVALIDATE_SOURCE = 1U,
    NAS_VFS_RENAME_INVALIDATE_TARGET = 2U
};
struct nas_vfs_type {
    const char *name;
    /* User-visible Linux filesystem type; keeps provider implementation
     * names (e.g. lwext4) separate from /proc/mounts ABI (ext4). */
    const char *linux_fstype;
    /* Explicit immutable directory tree; cached copied namespace edges
     * cannot be invalidated behind the VFS while a root alias exists. */
    bool immutable_directory_tree;
    /* For synchronous mounts only: visible mutations are fully mediated
     * by VFS, failed operations leave visible edges unchanged, and the
     * provider retains overwritten/unlinked pinned inodes. Allows a
     * closed RO alias; not a capability for a blocking worker mount. */
    bool coherent_readonly_alias_source;
    /* Human-readable source label for stable exec acceptance diagnostics;
     * does not participate in dispatch or inode ownership. */
    const char *exec_source_label;
    /* VFS owns pathname walking and mount dispatch. Filesystems implement
     * root inode acquisition plus one-name lookup beneath a parent inode.
     * No callback receives an absolute VFS pathname for lookup. */
    int (*root)(const struct nas_vfs_mount *,struct nas_fs_node *);
    int (*lookup_child)(const struct nas_fs_node *parent,const char *name,
                        struct nas_fs_node *out);
    /* Symlink contents are inode data, not an old pathname (Linux
     * i_op->get_link, NaOS vfs_inode operation). A renamed symlink keeps
     * the same content across open handles and mount aliases. */
    int (*readlink)(const struct nas_fs_node *,char target[256]);
    /* Linux procfd is a MAGIC symlink: follow its live File-owned VFS Path,
     * never reopen the diagnostic readlink text (which may name pipe:[N]
     * or a renamed/unlinked inode). Normal symlinks leave this NULL. The
     * callback transfers one independent owned Path into out on success. */
    int (*follow_magic)(const struct nas_fs_node *,struct nas_vfs_path *);
    /* Symmetric lifetime hooks for a provider's FIRST generic VFS inode
     * lease and LAST release. devfs uses these to pin published class-node
     * storage through cached positive dentries, independent of OpenFiles. */
    int (*first_inode_pin)(const struct nas_fs_node *);
    /* Called precisely when the LAST generic mount+inode lease is dropped.
     * A backend may now reclaim an unlinked orphan inode; never called
     * on a borrowed namei snapshot or one of several dup/fork owners. */
    void (*last_inode_unpin)(const struct nas_fs_node *);
    /* Live metadata from the pinned inode, never reopening its old path.
     * Refresh fields only: inode, ino, filesystem, mount remain immutable. */
    int (*getattr)(const struct nas_fs_node *,struct nas_fs_node *out);
    /* Backend capacity is a superblock property, even when queried by an
     * open, unlinked inode. The VFS verifies mount incarnation first. */
    int (*statfs)(const struct nas_fs_node *,struct nas_vfs_statfs *out);
    /* Kernel-buffer inode xattrs; provider owns both allocation and inode
     * lifetime. The VFS validates mount incarnation and write policy. */
    int (*setxattr)(const struct nas_fs_node *,const char *,
                    const uint8_t *,uint64_t,unsigned);
    int64_t (*getxattr)(const struct nas_fs_node *,const char *,
                        uint8_t *,uint64_t);
    int64_t (*listxattr)(const struct nas_fs_node *,uint8_t *,uint64_t);
    int (*removexattr)(const struct nas_fs_node *,const char *);
    /* One real allocated logical extent per call. Physical disk position
     * is deliberately unknown for RAM providers; no user ABI in drivers. */
    int (*fiemap_next)(const struct nas_fs_node *,uint64_t,uint64_t,
                       uint64_t *,uint64_t *,bool *);
    /* Optional cheap inode-incarnation validation on EVERY VFS operation.
     * An unpinned borrowed node must not read a recycled tmpfs slab slot
     * even if no active inode lease exists to detect that reuse. */
    int (*validate_inode)(const struct nas_fs_node *);
    int64_t (*read_at)(const struct nas_fs_node *, uint64_t offset,
                       uint8_t *kernel_dst, uint64_t length);
    /* Only some inode providers publish byte-accurate file sizes: dynamic
     * generators such as procfs intentionally report st_size==0 while
     * still producing content. If true, the live node size is a reliable
     * EOF bound for preflight of the requested user read destination. */
    bool read_size_is_eof;
    /* Logical cursor counts entries, including . and .., from zero.
     * Returns count, 0 at EOF, or negative errno. Batch size is bounded. */
    /* Directory enumeration is inode-owned: never reopen an old FD
     * pathname, including /proc/self after fork or directory rename.
     * Provider cookies are logical entry indices including "."/"..".
     * VFS adds mounted entries itself; backends never get Linux dirent ABI. */
    int (*read_dir)(const struct nas_fs_node *,uint64_t cursor,
                    struct nas_vfs_dirent *entries,unsigned maximum);
    int (*chmod)(const struct nas_fs_node *, uint64_t mode);
    /* Root-owned credential policy belongs above the provider. A backend
     * mutates the stable inode's uid/gid; UINT32_MAX means keep that field. */
    int (*chown)(const struct nas_fs_node *,uint32_t uid,uint32_t gid);
    int (*utimens)(const struct nas_fs_node *, uint64_t atime,
                   uint64_t mtime, bool set_atime, bool set_mtime);
    /* Namespace mutation ABI: providers receive owning PARENT inode(s)
     * and single child name(s), never a global VFS absolute pathname.
     * Backend-specific path reconstruction, if required by upstream APIs,
     * happens behind the port. VFS enforces mount identity and safety. */
    int (*create)(const struct nas_fs_node *parent,const char *name,uint64_t mode);
    /* Optional inode creation without a namespace name. The new inode is
     * unlinked (nlink=0) and BORROWED until the VFS pins it. Allocation
     * failure must publish nothing; pin failure invokes abort_anonymous.
     * After a successful pin, only last_inode_unpin may reclaim it. */
    int (*create_anonymous)(const struct nas_vfs_mount *,uint64_t mode,
                            struct nas_fs_node *out);
    void (*abort_anonymous)(const struct nas_fs_node *);
    /* A filesystem may publish a special inode only after its final type
     * and mode are initialized. Return its borrowed inode identity in out,
     * so VFS can attach the already-reserved positive Dentry without a
     * post-create pathname lookup. Unsupported types return EOPNOTSUPP. */
    int (*mknod)(const struct nas_fs_node *parent,const char *name,
                 uint64_t mode,struct nas_fs_node *out);
    int64_t (*write_at)(const struct nas_fs_node *,uint64_t offset,
                        const uint8_t *kernel_source,uint64_t length);
    /* Optional shared-file address-space capability. Acquires one owned
     * reference to the provider's REAL backing 4-KiB physical frame,
     * including sparse zero pages, rather than copying a private snapshot.
     * The caller transfers this reference to a user PTE or drops it on
     * failure. Unsupported providers must leave this NULL. */
    int (*acquire_shared_page)(const struct nas_fs_node *,uint64_t offset,
                               uint64_t *pa_owned);
    /* No side effects: existing inode cache page? Negative errno only for
     * stale/unsupported backing, never a request to allocate storage. */
    int (*shared_page_resident)(const struct nas_fs_node *,uint64_t offset);
    /* A direct writable user PTE bypasses write_at. The MM dirty/write
     * fault calls this provider hook once per observed write transition
     * to keep live metadata timestamps truthful without a fake page cache. */
    int (*touch_shared)(const struct nas_fs_node *);
    int (*resize)(const struct nas_fs_node *,uint64_t size);
    /* Real storage reservation (Linux fallocate), separate from sparse
     * ftruncate size changes. Supported mode bits are provider-declared. */
    int (*preallocate)(const struct nas_fs_node *,uint64_t offset,
                       uint64_t length,unsigned mode);
    int (*sync)(const struct nas_fs_node *);
    /* Real superblock mode transition; provider must flush before RO and
     * reject an unsafe RO->RW transition instead of simulating success. */
    int (*remount)(const struct nas_vfs_mount *,bool read_only);
    int (*mkdir)(const struct nas_fs_node *parent,const char *name,uint64_t mode);
    int (*unlink)(const struct nas_fs_node *parent,const char *name,uint64_t flags);
    /* On a failed provider operation, report the old edge as invalidated
     * only when its identity cannot be verified. Keep errno and inode pins. */
    int (*unlink_checked)(const struct nas_fs_node *parent,const char *name,
                          uint64_t flags,bool *edge_invalidated);
    int (*rename)(const struct nas_fs_node *old_parent,const char *old_name,
                  const struct nas_fs_node *new_parent,const char *new_name,
                  uint64_t flags);
    /* Optional, in lieu of rename. On negative errno, set a bit if an
     * old name no longer has its pre-call inode or cannot be verified.
     * VFS retires those exact namespace edges without dropping inode
     * leases or publishing a successful VFS rename. */
    int (*rename_checked)(const struct nas_fs_node *old_parent,const char *old_name,
                          const struct nas_fs_node *new_parent,const char *new_name,
                          uint64_t flags,unsigned *invalidated);
    int (*link)(const struct nas_fs_node *old_parent,const char *old_name,
                const struct nas_fs_node *new_parent,const char *new_name);
    int (*symlink)(const struct nas_fs_node *parent,const char *name,
                   const char *target);
    /* Backends may opt in only if unlinking the final name does not
     * invalidate an open, pinned inode (tmpfs has this lifetime today). */
    bool unlink_open_safe;
    /* Safe final-link unlink for REGULAR FILES, not open directories. */
    bool unlink_open_file_safe;
    /* Safe rmdir of an EMPTY last-linked inode with open directory Files. */
    bool unlink_open_dir_safe;
    /* Replacement renames must preserve an open destination inode.
     * Default false: the provider must explicitly guarantee this. */
    bool rename_replace_open_safe;
    bool read_only;
    /* Stronger than a read-only mount: regular file bytes are immutable
     * for the entire lifetime of the kernel (e.g. in-memory boot CPIO).
     * A RO MAP_SHARED snapshot is sound only for such providers; procfs
     * and a read-only view of a writable volume must not opt in. */
    bool immutable_file_data;
};
/* Attachment restrictions are internal until the real namespace syscall
 * transaction supports all requested policies. Values match MS_NOSUID and
 * MS_NODEV, not filesystem-wide superblock flags. */
#define NAS_VFS_MOUNT_NOSUID 2U
#define NAS_VFS_MOUNT_NODEV 4U
#define NAS_VFS_MOUNT_PRIVATE_RESTRICTIONS (NAS_VFS_MOUNT_NOSUID|NAS_VFS_MOUNT_NODEV)
struct nas_vfs_mount {
    /* Registration source path is BORROWED only during attach. VFS stores
     * a separate, stable superblock+mountpoint snapshot until detach. */
    const char *mountpoint;
    const struct nas_vfs_type *type;
    /* Legacy /tmp overlay can still expose CPIO descendants; real disk
     * mounts must never use this compatibility fallback. */
    bool fallback_on_miss;
    /* Internal early-boot VFS mounts may explicitly provide a virtual
     * mountpoint without a covered directory. Ordinary mounts require an
     * existing directory, as Linux mount(2) does. VFS exposes virtual
     * mountpoint names via its shared readdir overlay; the provider need
     * not and must not synthesize entries for them. */
    bool allow_missing_mountpoint;
    bool permanent; /* bootstrap filesystem mounts cannot be detached */
    bool read_only; /* legacy/provider-wide restriction */
    bool attachment_read_only; /* VFS-owned private remount state; never a provider option */
    uint32_t private_restrictions; /* exact private attachment only */
    /* A block callback on this mount may suspend a kernel worker until IRQ
     * completion. User Task control-plane entry must then reject concurrent
     * access while that worker is inside the filesystem provider. */
    bool worker_io;
    void *private_data; /* filesystem device context, owned by adapter */
    /* Optional display-only source, copied by VFS during registration. */
    const char *source_label;
};
struct nas_vfs_mount_snapshot {
    char source[64];
    char fstype[32];
    char root[256]; /* provider-relative attached root, never the visible pathname */
    char target[256];
    /* IDs describe the actual live attachment and its owned parent,
     * not an ordinal or textual mountpoint prefix. */
    uint64_t mount_id,parent_id,device;
    bool read_only,permanent,super_read_only;
    uint32_t private_restrictions;
};
/* ordinal is the nth LIVE attachment; success=0, end=-ENOENT.
 * All strings are copied and remain caller-owned after this returns. */
int nas_vfs_mount_snapshot(unsigned ordinal,
                           struct nas_vfs_mount_snapshot *out);
/* Capture current membership with one lease per real backend incarnation.
 * The kernel owns the handle; get/put share one set of leases. NULL selects
 * the live default. Captured membership excludes later
 * registrations, but metadata (including provider RO) remains live. This
 * is not a mount namespace: no syscall uses this handle for isolation. */
int nas_vfs_mount_view_capture(struct nas_vfs_mount_view **out);
int nas_vfs_mount_view_get(struct nas_vfs_mount_view *view);
void nas_vfs_mount_view_put(struct nas_vfs_mount_view *view);
/* Internal namespace mutation prerequisite, not umount(2) or a user ABI.
 * Hide one nonpermanent structural leaf selected by an owned mount-root
 * Path in this exact view. All owners of this view see the edit; independent
 * views and the default registry do not. Existing Path/File owners retain
 * their inode leases. No provider, read-only flag, or propagation is changed. */
int nas_vfs_mount_view_hide_leaf(struct nas_vfs_mount_view *view,
                                 const struct nas_vfs_path *root);
/* Paired internal provider registration. A private attachment is anchored
 * to a currently visible exact directory over an admitted underlay and
 * retains the view until exact-id unregister. No Linux ABI is exposed. */
int nas_vfs_mount_view_register_private(struct nas_vfs_mount_view *view,
                const struct nas_vfs_path *target,
                const struct nas_vfs_mount *registration,uint64_t *id);
/* Internal nonrecursive alias of a captured immutable provider root.
 * The receipt token must remain available for the paired private detach.
 * No syscall may reach this narrowly scoped primitive. */
int nas_vfs_mount_view_alias_immutable_root(struct nas_vfs_mount_view *view,
                const struct nas_vfs_path *source,const struct nas_vfs_path *target,
                const struct nas_vfs_mount *receipt,uint64_t *id);
/* Same closed immutable leaf contract; selects an exact provider subtree. */
int nas_vfs_mount_view_alias_immutable_subtree(struct nas_vfs_mount_view *view,
                const struct nas_vfs_path *source,const struct nas_vfs_path *target,
                const struct nas_vfs_mount *receipt,uint64_t *id);
/* Closed RO projection of a mutable synchronous source onto an exact
 * disjoint immutable underlay. No worker, propagation or user mount ABI. */
int nas_vfs_mount_view_alias_mutable_readonly_subtree(struct nas_vfs_mount_view *view,
                const struct nas_vfs_path *source,const struct nas_vfs_path *target,
                const struct nas_vfs_mount *receipt,uint64_t *id);
int nas_vfs_mount_view_unregister_private(struct nas_vfs_mount_view *view,
                 const struct nas_vfs_mount *registration,uint64_t id);
int nas_vfs_mount_view_snapshot(const struct nas_vfs_mount_view *view,
                              unsigned ordinal,
                              struct nas_vfs_mount_snapshot *out);
/* Kernel-only routing over captured membership; caller owns the optional
 * view throughout lookup. The returned inode remains a borrowed snapshot.
 * Reads of an existing parent and fallback still use its actual provider. */
int nas_vfs_mount_view_lookup_root(const struct nas_vfs_mount_view *view,
                                  struct nas_fs_node *out);
int nas_vfs_mount_view_lookup_step(const struct nas_vfs_mount_view *view,
                                  const struct nas_fs_node *parent,
                                  const char *absolute,const char *name,
                                  struct nas_fs_node *out);
/* Translate a real mounted inode's VFS attachment incarnation to Linux statx
 * mount identity and STATX_ATTR_MOUNT_ROOT. No guessed path prefixes or
 * matching bare inode numbers across separate superblocks. -ENOENT means
 * unmounted bootstrap metadata has no mount relationship to advertise. */
int nas_vfs_statx_mount_identity(uint64_t attachment,uint64_t ino,
                                 uint64_t *mount_id,bool *is_mount_root);
/* Remount the existing root attachment through its real provider. This
 * changes the live superblock, not a second mount or an alias. */
int nas_vfs_remount_root(const char *linux_fstype,bool read_only);
/* An owned File or FS cwd context pins a mount once per owner.
 * Dup/CLONE_FS share their owner; normal fork copies the pin. */
/* Only a leaf component, never a lexical normalization or mount walk. */
int nas_vfs_join_child(const char *parent,const char *name,char out[256]);
int nas_vfs_mount_root_registration(const struct nas_fs_node *node,
                                     const struct nas_vfs_mount **out);
int nas_vfs_unregister_mount(const struct nas_vfs_mount *mount);
/* Runtime independent tmpfs superblocks. The VFS owns the mount tree;
 * the provider owns and reclaims the unaliased root inode. */
int nas_vfs_mount_tmpfs(const char *target,const char *source,
                        uint32_t mode,bool read_only,uint64_t max_pages,
                        uint64_t max_inodes,bool strict_atime);
/* The caller owns the returned nonzero receipt and must pair it with
 * detach. A busy detach preserves the receipt and all provider ownership.
 * A worker_io mutable underlay requires its owning filesystem worker for
 * both operations. The owned target (and its view) must survive revalidation
 * on that worker; passing a path string or a raw Task pointer is not enough. */
int nas_vfs_mount_private_tmpfs(struct nas_vfs_mount_view *view,
                 const struct nas_vfs_path *target,uint32_t mode,bool read_only,
                 uint64_t max_pages,uint64_t max_inodes,uint64_t *receipt);
int nas_vfs_mount_private_tmpfs_with_flags(struct nas_vfs_mount_view *view,
                 const struct nas_vfs_path *target,uint32_t mode,bool read_only,
                 uint64_t max_pages,uint64_t max_inodes,uint32_t restrictions,
                 uint64_t *receipt);
int nas_vfs_umount_private_tmpfs(uint64_t receipt);
int nas_vfs_umount_tmpfs(const char *target);
/* After every userspace Task has exited, unmount runtime tmpfs attachments
 * deepest-first before detaching bootstrap pseudo mounts and the ext4 root.
 * Runtime mount ownership remains with the same ordinary tmpfs provider. */
int nas_vfs_shutdown_runtime_tmpfs(void);
/* Early boot may select a real block-backed root BEFORE default pseudo
 * mounts acquire parent Dentries. This is a one-shot boot policy, never a
 * runtime root replacement or a second pathname resolution mechanism. */
int nas_vfs_prepare_external_boot_root(void);
/* Only after the final PID1 File/cwd release, detach boot-only pseudo
 * mounts so a physical root can cleanly journal-umount and FLUSH. */
int nas_vfs_shutdown_external_root_pseudos(void);
/* No provider calls: compares registered storage and exact backend inode
 * incarnation, deliberately ignoring namespace attachment identity. */
bool nas_vfs_nodes_same_backing_inode(const struct nas_fs_node *a,
                                     const struct nas_fs_node *b);
int nas_vfs_node_pin(const struct nas_fs_node *node);
int nas_vfs_node_unpin(const struct nas_fs_node *node);
/* Advisory locks are common inode/File services (Linux file_lock_context),
 * not private to tmpfs or encoded by filesystem-specific FD kinds.
 * F_GETLK/F_SETLK process ownership lives on the pinned VFS inode lease.
 * flock belongs to the shared open-file description: pass its opaque
 * stable owner pointer.
 * No Linux user ABI or filesystem-specific struct crosses this boundary. */
struct nas_posix_locks *nas_vfs_posix_locks(const struct nas_fs_node *node);
void nas_vfs_release_posix_locks(const struct nas_fs_node *node,uint64_t pid);
int nas_vfs_flock(const struct nas_fs_node *node,const void *file_owner,
                  unsigned operation);
void nas_vfs_release_flock(const void *file_owner);
/* Read-only live /proc/locks view over the SAME inode/OFD lock owners.
 * The opaque OFD owner is resolved to a process by procfs, not by VFS. */
struct nas_vfs_lock_snapshot {
    uint64_t ino,pid,start,end;
    const void *file_owner;
    bool exclusive,flock;
};
int nas_vfs_lock_snapshot(unsigned ordinal,struct nas_vfs_lock_snapshot *out);
/* Opaque, already allocated inode identity: protects orphan reclamation
 * of cwd and independently pinned VFS Files, not merely legacy FD slots. */
bool nas_vfs_inode_is_pinned(const void *backend_inode);
/* Exact (mount incarnation, inode number, backend identity) ownership. */
bool nas_vfs_node_has_lease(const struct nas_fs_node *node);
uint64_t nas_vfs_node_device(const struct nas_fs_node *node);
/* Live size shared by independently opened Files for the same mount+inode.
 * Unlike borrowed pathname snapshots this survives rename and dup/fork. */
uint64_t nas_vfs_node_size(const struct nas_fs_node *node);
int nas_vfs_getattr(const struct nas_fs_node *node,struct nas_fs_node *out);
int nas_vfs_statfs(const struct nas_fs_node *node,struct nas_vfs_statfs *out);
int nas_vfs_setxattr(const struct nas_fs_node *node,const char *name,
                     const uint8_t *value,uint64_t size,unsigned flags);
int64_t nas_vfs_getxattr(const struct nas_fs_node *node,const char *name,
                         uint8_t *value,uint64_t capacity);
int64_t nas_vfs_listxattr(const struct nas_fs_node *node,
                          uint8_t *names,uint64_t capacity);
int nas_vfs_removexattr(const struct nas_fs_node *node,const char *name);
int nas_vfs_fiemap_next(const struct nas_fs_node *node,uint64_t start,
                        uint64_t end,uint64_t *logical,uint64_t *length,
                        bool *last);
int nas_vfs_register_mount(const struct nas_vfs_mount *mount);
/* Anonymous inodes use the same mount-incarnation lease and FileOps as
 * named inodes, but no Dentry, path lookup, or transient namespace entry.
 * The returned inode is pinned until the owning File releases it. */
int nas_vfs_create_anonymous(const struct nas_vfs_type *type,uint64_t mode,
                             struct nas_fs_node *owned);
/* Builtin tmpfs provider chooses an existing live writable tmpfs mount;
 * this does not construct a private hidden shmem superblock. */
int nas_vfs_create_anonymous_tmpfs(uint64_t mode,struct nas_fs_node *owned);
/* One canonical path component. VFS uses the pinned parent Mount/Dentry
 * for crossings and the one CPIO covered-underlay fallback; providers see
 * only (parent inode, basename). The absolute spelling is a bounded
 * bootstrap/overlay compatibility input and is NEVER passed to them. */
int nas_vfs_lookup(const char *absolute, struct nas_fs_node *node);
int nas_vfs_lookup_step(const struct nas_fs_node *parent,const char *absolute,
                         const char *name,struct nas_fs_node *out);
int nas_vfs_readlink(const struct nas_fs_node *node,char target[256]);
int64_t nas_vfs_read_at(const struct nas_fs_node *node, uint64_t offset,
                         uint8_t *dst, uint64_t count);
int nas_vfs_read_dir(const struct nas_fs_node *node,
                     uint64_t cursor,struct nas_vfs_dirent *entries,
                     unsigned maximum);
int nas_vfs_path_read_dir(const struct nas_vfs_path *path,
                          uint64_t cursor,struct nas_vfs_dirent *entries,
                          unsigned maximum);
int nas_vfs_chmod(const struct nas_fs_node *node, uint64_t mode);
int nas_vfs_chown(const struct nas_fs_node *node,uint32_t uid,uint32_t gid);
int nas_vfs_utimens(const struct nas_fs_node *node, uint64_t atime,
                    uint64_t mtime, bool set_atime, bool set_mtime);
bool nas_vfs_can_write(const struct nas_fs_node *node);
/* Internal private mount transition: exact visible mounted root in this view.
 * Existing provider-wide/initial read-only policy is never modified. */
int nas_vfs_private_mount_remount_ro(struct nas_vfs_mount_view *view,
                                    const struct nas_vfs_path *root,bool read_only);
/* A capable shared mapping has its own attachment writer independently of
 * its originating File. The caller already owns an inode pin. No-op on
 * legacy global mounts (held=false); true ownership requires one release. */
int nas_vfs_private_writer_get(const struct nas_fs_node *node,bool *held);
int nas_vfs_private_writer_put(const struct nas_fs_node *node);
/* VFS owns the open inode transaction and policy, independent of Linux
 * native O_* bit positions or backend type. A successful call returns one
 * mount+inode reference that MUST be released on final File close. */
struct nas_vfs_open_options {
    bool follow_final,create,exclusive,truncate,path_only,directory_only;
    unsigned access; /* 0=O_RDONLY, 1=O_WRONLY, 2=O_RDWR */
    uint64_t create_mode;
};
/* Acquire the File inode and optional positive Dentry Path in ONE VFS
 * transaction. This is also the only open for rootless/bootstrap callers:
 * passing NULL anchors selects the mounted VFS root when one exists. */
int nas_vfs_open_path_at(const struct nas_vfs_path *start,
                         const struct nas_vfs_path *root_clamp,
                         const char *path,
                         const struct nas_vfs_open_options *options,
                         struct nas_fs_node *owned,
                         struct nas_vfs_path *owned_path);
/* Kernel-only open for a captured view: the File must keep BOTH
 * returned owners (inode pin and Path/view), and release both on final close.
 * Inherited mounts are read-only through this interface. Scoped regular
 * creation, writes and truncation require a private writable attachment. */
int nas_vfs_open_path_in_view(struct nas_vfs_mount_view *view,
                              const struct nas_vfs_path *start,
                              const struct nas_vfs_path *root_clamp,
                              const char *path,
                              const struct nas_vfs_open_options *options,
                              struct nas_fs_node *owned,
                              struct nas_vfs_path *owned_path);
int nas_vfs_create_child(const struct nas_vfs_path *parent,
                         const char *leaf,uint64_t mode);
/* Atomic special-inode publication under an owned parent Path. Initially
 * S_IFSOCK is the only supported kind. A successful call returns ONE owned
 * Path, including the inode lease; the caller must release it exactly once
 * with nas_vfs_path_put (no separate nas_vfs_node_unpin is needed). */
int nas_vfs_mknod_child(const struct nas_vfs_path *parent,
                        const char *leaf,uint64_t mode,
                        struct nas_vfs_path *created);
int nas_vfs_mkdir_child(const struct nas_vfs_path *parent,
                        const char *leaf,uint64_t mode);
int nas_vfs_unlink_child(const struct nas_vfs_path *parent,
                         const char *leaf,uint64_t flags);
int nas_vfs_rename_child_with_intent(const struct nas_vfs_path *old_parent,
                                     const char *old_name,
                                     const struct nas_vfs_path *new_parent,
                                     const char *new_name,uint64_t flags,
                                     bool new_trailing_slash);
int nas_vfs_link_child(const struct nas_vfs_path *old_parent,
                       const char *old_name,
                       const struct nas_vfs_path *new_parent,
                       const char *new_name);
int nas_vfs_link_path_child(const struct nas_vfs_path *source,
                            const struct nas_vfs_path *new_parent,
                            const char *new_name);
int nas_vfs_symlink_child(const char *target,
                          const struct nas_vfs_path *parent,const char *name);
int nas_vfs_create(const char *absolute,uint64_t mode);
int64_t nas_vfs_write_at(const struct nas_fs_node *node,uint64_t offset,
                         const uint8_t *source,uint64_t count);
int nas_vfs_acquire_shared_page(const struct nas_fs_node *node,
                                uint64_t offset,uint64_t *pa_owned);
int nas_vfs_shared_page_resident(const struct nas_fs_node *node,uint64_t offset);
int nas_vfs_touch_shared(const struct nas_fs_node *node);
int nas_vfs_resize(const struct nas_fs_node *node,uint64_t length);
int nas_vfs_preallocate(const struct nas_fs_node *node,uint64_t offset,
                        uint64_t length,unsigned mode);
int nas_vfs_sync(const struct nas_fs_node *node);
/* Public user sync additionally re-arms first-write dirty tracking; internal
 * transaction flush must use nas_vfs_sync to preserve rollback PTE state. */
int nas_vfs_sync_user(const struct nas_fs_node *node);
/* Flush ALL writable mounts through their provider durability contract.
 * Drivers remain below BlockDevice; no syscall-specific filesystem list. */
int nas_vfs_sync_all(void);
int nas_vfs_mkdir(const char *absolute,uint64_t mode);
int nas_vfs_unlink(const char *absolute,uint64_t flags);
int nas_vfs_rename(const char *old_absolute,const char *new_absolute,uint64_t flags);
#endif
