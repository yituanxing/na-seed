#ifndef NASEED_FS_NAMESPACE_SYSCALL_H
#define NASEED_FS_NAMESPACE_SYSCALL_H
#include "syscall.h"
/* Shared namespace and pathname ABI. Return handled=false outside this module's syscall set. */
struct nas_fs_result nas_fs_namespace_syscall(enum nas_syscall_op op,
                                           const uint64_t *args);
struct nas_vfs_mount_view;
struct nas_vfs_path;
/* Internal scoped-target adapter. Success transfers the exact, owned Path;
 * absence, mismatch, detached/shadowed identity, or wrong view fails closed.
 * The legacy global mount(2) decoder does not use this future private route. */
int nas_fs_mount_target_in_view(uint64_t user_pointer,
                    struct nas_vfs_mount_view *view,
                    struct nas_vfs_path *target);
#endif
