#ifndef NASEED_FS_PATH_REQUEST_H
#define NASEED_FS_PATH_REQUEST_H
#include <stdint.h>
#include <stdbool.h>
#include "vfs.h"

/* A Linux PATH_MAX pathname and its independently owned lookup anchors.
 * Common short names stay inline; longer names use heap storage owned by
 * nas_fs_path_end(), not a 4-KiB allocation on the kernel syscall stack.
 * A relative lookup starts from the original cwd/open File, never its old
 * spelling. Absolute lookups ignore dirfd, as Linux requires. */
struct nas_fs_path_request {
    char *pathname;
    char inline_path[256];
    struct nas_vfs_path start;
    struct nas_vfs_path root;
};
struct nas_fs_node;
int nas_fs_user_path_begin(uint64_t dirfd,uint64_t user_pointer,
                           struct nas_fs_path_request *request);
/* With allow_empty, the copied empty string has no namei anchors. Its
 * caller must select the live fd/cwd inode instead of resolving a path. */
int nas_fs_user_path_begin_empty(uint64_t dirfd,uint64_t user_pointer,
                                 bool allow_empty,
                                 struct nas_fs_path_request *request);
int nas_fs_kernel_path_begin(uint64_t dirfd,const char *kernel_path,
                             struct nas_fs_path_request *request);
struct nas_task;
/* Internal read-only namei for an explicit requesting Task. The Task
 * must be the current Task (namei reads active credentials); result owns
 * a Path on success; output must not alias an existing owned Path.
 * Absolute paths ignore dirfd; relative paths require an already owned cwd
 * or dirfd in this exact view. Foreign anchors return EXDEV, not re-opened
 * spellings. Neither form falls back to boot-device descriptions. */
int nas_fs_task_lookup_path(const struct nas_task *task,uint64_t dirfd,
                             const char *kernel_path,bool follow_final,
                             struct nas_vfs_path *found);
int nas_fs_user_task_lookup_path(const struct nas_task *task,uint64_t dirfd,
                                  uint64_t user_pointer,bool follow_final,
                                  struct nas_vfs_path *found);
void nas_fs_path_end(struct nas_fs_path_request *request);
/* Acquires one positive Dentry ref and one request (root/start) reference;
 * callers must release both after using the borrowed inode snapshot. */
int nas_fs_user_lookup_begin(uint64_t dirfd,uint64_t user_pointer,
                             bool follow_final,
                             struct nas_fs_path_request *request,
                             struct nas_vfs_path *found,
                             struct nas_fs_node *node);
#endif
