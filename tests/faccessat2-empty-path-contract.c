/* Exercise the real kernel access and anchored-path implementations with
 * a borrowed File/inode and a deliberately different live pathname. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../kernel/fs/metadata_syscall.c"
#include "../kernel/fs/namespace_syscall.c"

static struct nas_fd_table files;
static struct nas_fs_context fs;
static struct nas_task task={.fds=&files,.fs=&fs};
struct nas_task *nas_current_task=&task;
struct nas_open_file nas_open_files[NAS_OPEN_FILE_LIMIT];
static struct nas_fs_node live_metadata;
static unsigned lookups;
static bool storage_writable;
static struct nas_vfs_dentry *const fake_dentry=(struct nas_vfs_dentry *)1;

void nas_print(const char *msg) {(void)msg;}
void nas_arch_halt(void) {abort();}
void *nas_heap_alloc(size_t n) {return malloc(n);}
bool nas_heap_free(void *p) {free(p);return true;}
int nas_user_read_cstr(uint64_t address,char *out,size_t n) {
    if(!address)return -EFAULT;
    const char *source=(const char *)(uintptr_t)address;
    size_t length=strlen(source);
    if(length>=n)return -ENAMETOOLONG;
    memcpy(out,source,length+1);
    return 0;
}
int nas_vfs_path_root(struct nas_vfs_path *out) {
    *out=(struct nas_vfs_path){.dentry=fake_dentry};
    return 0;
}
int nas_vfs_path_root_in_view(struct nas_vfs_mount_view *view,
                              struct nas_vfs_path *out) {
    /* This isolated descriptor fixture has no captured mount view. Any
     * scoped lookup in it is a regression, not a synthetic success. */
    assert(!view);
    return nas_vfs_path_root(out);
}
int nas_vfs_path_get(const struct nas_vfs_path *in,struct nas_vfs_path *out) {
    *out=*in;
    return 0;
}
int nas_vfs_path_put(struct nas_vfs_path *path) {
    assert(path->dentry==fake_dentry);
    *path=(struct nas_vfs_path){0};
    return 0;
}
int nas_fs_lookup_path_at(const struct nas_vfs_path *start,
                           const struct nas_vfs_path *root,
                           const char *name,bool follow,struct nas_vfs_path *out) {
    (void)start;(void)root;(void)name;(void)follow;(void)out;
    lookups++;
    return -ENOENT;
}
int nas_vfs_path_node(const struct nas_vfs_path *path,struct nas_fs_node *out) {
    (void)path;(void)out;abort();
}
int nas_fs_bootstrap_if_absent(const struct nas_fs_path_request *req,
                               const char *name,struct nas_fs_bootstrap_info *out) {
    (void)req;(void)name;(void)out;
    return -ENOENT;
}
int nas_fs_lookup_node(const char *name,bool follow,
                       struct nas_fs_node *node,char resolved[256]) {
    (void)name;(void)follow;(void)node;(void)resolved;abort();
}
int nas_vfs_getattr(const struct nas_fs_node *node,struct nas_fs_node *out) {
    assert(node->ino==11 || node->ino==12);
    *out=live_metadata;
    return 0;
}
bool nas_vfs_can_write(const struct nas_fs_node *node) {
    (void)node;return storage_writable;
}
static int call(int fd,const char *path,unsigned mode,unsigned flags) {
    return (int64_t)sys_access_path((uint32_t)fd,(uintptr_t)path,mode,flags);
}
int main(void) {
    const unsigned empty=0x1000, effective=0x200;
    files.entries[5]=(struct nas_fd_entry){.kind=FD_ARCHIVE,.slot=9};
    nas_open_files[9].vnode.ino=11;
    nas_open_files[9].vnode_pinned=true;
    nas_open_files[9].status_flags=NAS_LINUX_O_PATH;
    live_metadata=(struct nas_fs_node){.mode=0100100,.uid=1000,.gid=33,.nlink=0};
    assert(call(5,"",1,empty)==0);
    assert(call(5,"",4,empty)==0); /* root read bypass, no File I/O */
    assert(call(5,"",2,empty)==-EROFS);
    storage_writable=true;
    assert(call(5,"",2,empty)==0);
    assert(call(5,"",8,empty)==-EINVAL);
    assert(call(5,"",1,empty|0x4000)==-EINVAL);
    assert(call(5,NULL,1,empty)==-EFAULT);
    assert(call(5,"",1,0)==-ENOENT);
    assert(call(8,"",1,empty)==-EBADF && call(-1,"",1,empty)==-EBADF);
    live_metadata.mode=0100644;
    assert(call(5,"",1,empty)==-EACCES);
    task.credentials.ruid=2000;
    task.credentials.euid=1000;
    live_metadata.mode=0100100;
    assert(call(5,"",1,empty)==-EACCES);
    assert(call(5,"",1,empty|effective)==0);
    live_metadata.mode=0100010;
    task.credentials.groups[0]=33;
    task.credentials.group_count=1;
    assert(call(5,"",1,empty)==0);
    assert(call(5,"",0,empty)==0);
    assert(call(5,"",1,empty|effective)==-EACCES); /* owner class wins */
    fs.cwd_pinned=true;
    fs.cwd_node.ino=12;
    live_metadata.mode=0040000;
    task.credentials.ruid=0;
    assert(call(-100,"",1,empty)==0);
    assert(lookups==0); /* no replacement/unlinked pathname resolution */
    assert(call(5,"relative",1,empty)==-ENOTDIR);
    assert(call(5,"/replacement",1,empty)==-ENOENT);
    assert(lookups==1);
    puts("FACCESSAT2_PINNED_EMPTY_PATH_CONTRACT_PASS");
}
