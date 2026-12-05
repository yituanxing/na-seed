/* Real VFS attachments and metadata encode path. Associate two already
 * registered fixture slots with one backing; no bind API is enabled. */
#define main inherited_namei_contract
#include "vfs-mount-view-namei-contract.c"
#undef main
static uint64_t shared_backing_device;
#include "../kernel/fs/metadata_syscall.c"
bool nas_user_write_bytes(uint64_t addr,const uint8_t *src,uint64_t size) {
    memcpy((void *)(uintptr_t)addr,src,(size_t)size);
    return true;
}
bool nas_user_read_bytes(uint64_t addr,uint8_t *dst,uint64_t size) {
    if(!addr)return false;
    memcpy(dst,(const void *)(uintptr_t)addr,(size_t)size);
    return true;
}
int nas_fs_bootstrap_describe(const char *path,struct nas_fs_bootstrap_info *out) {
    (void)path;(void)out;assert(0);return -ENOENT;
}
int nas_fs_bootstrap_if_absent(const struct nas_fs_path_request *r,const char *path,
                                 struct nas_fs_bootstrap_info *out) {
    (void)r;(void)path;(void)out;assert(0);return -ENOENT;
}
uint64_t nas_fs_bootstrap_module_ino(const struct limine_file *f) {
    (void)f;assert(0);return 0;
}
unsigned nas_pty_number(unsigned slot) {(void)slot;assert(0);return 0;}
static int split_root(const struct nas_vfs_mount *mnt,struct nas_fs_node *out) {
    int rc=root(mnt,out);
    if(!rc && strcmp(mnt->mountpoint,"/"))out->ino=12;
    return rc;
}
static int backing_statfs(const struct nas_fs_node *node,struct nas_vfs_statfs *info) {
    assert(node->mount_id==shared_backing_device && !strcmp(node->mount->mountpoint,"/"));
    info->magic=0x01021994;
    info->blocks=73;
    return 0;
}
static void expect_fstatfs(unsigned fd,bool ro) {
    struct nas_linux_statfs fs={0};
    assert(sys_fstatfs_boot(fd,(uintptr_t)&fs)==0);
    assert(fs.type==0x01021994 && fs.blocks==73 &&
           fs.fsid[0]==(int32_t)shared_backing_device && !fs.fsid[1]);
    assert(!!(fs.flags&1)==ro);
}
static void expect_statx(const struct nas_fs_node *node,uint64_t expected_id,
                         bool expected_root) {
    struct nas_stat_attachment resolved={0};
    struct nas_linux_stat st;
    struct nas_linux_statx sx={0};
    assert(fill_mounted_stat(node,&st,&resolved)==0);
    assert(st.dev==shared_backing_device && st.ino==12);
    assert(write_linux_statx(&st,&resolved,(uintptr_t)&sx)==0);
    assert(sx.ino==12 && sx.dev_minor==shared_backing_device);
    assert((sx.mask&0x1000U) && sx.mnt_id==expected_id);
    assert((sx.attributes_mask&0x2000ULL) &&
           !!(sx.attributes&0x2000ULL)==expected_root);
}
static void expect_syscall(uint64_t fd,const char *name,uint64_t flags,
                            uint64_t expected_id,bool expected_root) {
    struct nas_linux_statx sx={0};
    assert(sys_statx_boot(fd,(uintptr_t)name,flags,0x7ffU|0x1000U,
                         (uintptr_t)&sx)==0);
    assert(sx.ino==12 && sx.dev_minor==shared_backing_device);
    assert((sx.mask&0x1000U) && sx.mnt_id==expected_id);
    assert((sx.attributes_mask&0x2000U) &&
           !!(sx.attributes&0x2000U)==expected_root);
}
int main(void) {
    defaults_ready=true;
    struct nas_vfs_type provider=type;
    provider.root=split_root;
    provider.statfs=backing_statfs;
    const struct nas_vfs_mount base={.type=&provider,.mountpoint="/"};
    const struct nas_vfs_mount alias_fixture={
        .type=&provider,.mountpoint="/child"};
    struct nas_vfs_path source={0},alias={0};
    struct nas_fs_node source_inode,alias_inode;
    assert(nas_vfs_register_mount(&base)==0);
    assert(nas_fs_lookup_path_at(NULL,NULL,"/child",true,&source)==0);
    assert(nas_vfs_path_node(&source,&source_inode)==0 && source_inode.ino==12);
    shared_backing_device=source.mount_id;
    assert(nas_vfs_register_mount(&alias_fixture)==0);
    struct mount_slot *owner=node_attachment_slot(&source_inode),*attachment=NULL;
    for(unsigned i=0;i<mount_slots;i++)
        if(mount_slot_at(i)->registration==&alias_fixture)attachment=mount_slot_at(i);
    assert(owner && attachment && attachment!=owner && !attachment->open_refs);
    attachment->backing=(struct inode_backing_identity){owner,owner->device_id};
    assert(nas_fs_lookup_path_at(NULL,NULL,"/child",true,&alias)==0);
    assert(nas_vfs_path_node(&alias,&alias_inode)==0 && alias_inode.ino==12);
    assert(source.mount_id!=alias.mount_id);
    /* Device-based statx would wrongly select the source on BOTH calls
     * and would miss the mount-root attribute on the alias. */
    expect_statx(&source_inode,source.mount_id,false);
    expect_statx(&alias_inode,alias.mount_id,true);
    struct nas_fs_context fs={.cwd_node=source_inode,.cwd_pinned=true};
    struct nas_fd_table fds={0};
    struct nas_task task={.fs=&fs,.fds=&fds};
    assert(nas_vfs_path_get(&source,&fs.cwd_path)==0);
    assert(nas_vfs_node_pin(&source_inode)==0 &&
           nas_vfs_node_pin(&alias_inode)==0);
    fds.entries[3]=(struct nas_fd_entry){.kind=FD_ARCHIVE,.slot=0};
    fds.entries[4]=(struct nas_fd_entry){.kind=FD_ARCHIVE,.slot=1};
    fds.entries[5]=(struct nas_fd_entry){.kind=FD_PIPE_R,.slot=2};
    nas_open_files[0].vnode=source_inode;nas_open_files[0].vnode_pinned=true;
    nas_open_files[1].vnode=alias_inode;nas_open_files[1].vnode_pinned=true;
    nas_current_task=&task;
    expect_fstatfs(3,false);
    expect_fstatfs(4,false);
    attachment->superblock.attachment_read_only=true;
    expect_fstatfs(3,false);
    expect_fstatfs(4,true);
    struct nas_vfs_mount_snapshot snapshot={0};
    bool found=false;
    for(unsigned i=0;nas_vfs_mount_snapshot(i,&snapshot)==0;i++)
        if(snapshot.mount_id==alias.mount_id) {
            assert(snapshot.device==source.mount_id &&
                   snapshot.read_only && !snapshot.super_read_only);
            found=true;
        }
    assert(found);
    owner->superblock.read_only=true;
    expect_fstatfs(3,true);
    expect_fstatfs(4,true);
    attachment->superblock.attachment_read_only=false;
    expect_fstatfs(4,true);
    owner->superblock.read_only=false;
    expect_fstatfs(4,false);
    expect_syscall(3,"",0x1000U,source.mount_id,false);
    expect_syscall(4,"",0x1000U,alias.mount_id,true);
    expect_syscall((uint64_t)-100,"",0x1000U,source.mount_id,false);
    expect_syscall((uint64_t)-100,"/child",0,alias.mount_id,true);
    /* Synthetic boot identities have no mounted evidence, even if a
     * future type can produce the same numeric device+inode values. */
    struct nas_stat_attachment none={0};
    struct nas_linux_stat st={.dev=shared_backing_device,.ino=12};
    struct nas_linux_statx sx={0};
    assert(write_linux_statx(&st,&none,(uintptr_t)&sx)==0 &&
           !(sx.mask&0x1000U) && !(sx.attributes_mask&0x2000ULL));
    assert(sys_statx_boot(5,(uintptr_t)"",0x1000U,0x17ffU,(uintptr_t)&sx)==0 &&
           !(sx.mask&0x1000U) && !(sx.attributes_mask&0x2000ULL));
    nas_current_task=NULL;
    assert(nas_vfs_node_unpin(&source_inode)==0 &&
           nas_vfs_node_unpin(&alias_inode)==0);
    assert(nas_vfs_path_put(&fs.cwd_path)==0);
    assert(nas_vfs_path_put(&alias)==0 && nas_vfs_path_put(&source)==0);
    assert(nas_vfs_unregister_mount(&alias_fixture)==0 &&
           nas_vfs_unregister_mount(&base)==0);
    puts("STATX_EXACT_MOUNT_ATTACHMENT_CONTRACT_PASS");
    return 0;
}
