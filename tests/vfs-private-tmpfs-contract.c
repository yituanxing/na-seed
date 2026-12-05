/* Real VFS + real runtime tmpfs root/quota/inodes. Host substitutes only
 * boot discovery, the immutable underlay fixture and physical pages. */
#define main inherited_namei_contract
#include "vfs-mount-view-namei-contract.c"
#undef main
#define nas_vfs_register_default_mounts unused_default_mounts
#define nas_vfs_register_pseudo_mounts unused_pseudo_mounts
#include "../kernel/fs/vfs_providers.c"
#undef nas_vfs_register_default_mounts
#undef nas_vfs_register_pseudo_mounts
#include "../kernel/fs/file_io.c"
#include "../kernel/task/exec_setid.h"

static _Alignas(4096) uint8_t pages[16][4096];
static unsigned refs[16];
uint64_t nas_hhdm_offset(void) {return (uintptr_t)pages-4096;}
uint64_t nas_free_frames(void) {
    unsigned free_pages=0;
    for(unsigned i=0;i<16;i++)if(!refs[i])free_pages++;
    return free_pages;
}
uint64_t nas_managed_frames(void) {return 16;}
uint64_t nas_frame_alloc(void) {
    for(unsigned i=0;i<16;i++)if(!refs[i]) {
        refs[i]=1;
        return (i+1)*4096U;
    }
    return 0;
}
uint32_t nas_frame_refs(uint64_t p) {
    assert(p && p%4096U==0 && p<=16*4096U);return refs[p/4096U-1];
}
bool nas_frame_put(uint64_t p) {
    if(!nas_frame_refs(p))return false;
    --refs[p/4096U-1];return true;
}
bool nas_frame_get(uint64_t p) {
    if(!nas_frame_refs(p))return false;
    ++refs[p/4096U-1];return true;
}
bool nas_time_realtime_ns(uint64_t *now) {*now=1;return true;}
uint64_t nas_arch_monotonic_ns(void) {return 1;}

static bool cover_deleted;
static int volatile_cover_lookup(const struct nas_fs_node *parent,const char *leaf,
                                 struct nas_fs_node *out) {
    if(cover_deleted && parent->ino==1 && !strcmp(leaf,"child"))return -ENOENT;
    return child_lookup(parent,leaf,out);
}
static int volatile_cover_unlink(const struct nas_fs_node *parent,const char *leaf,
                                 uint64_t flags) {
    assert(parent->ino==1 && !strcmp(leaf,"child") && flags==0x200 && !cover_deleted);
    cover_deleted=true;
    return 0;
}
void nas_inotify_erase_node(const struct nas_fs_node *node) {assert(node);}
uint32_t nas_inotify_rename_cookie(void) {return 1;}
static void detached_mapping_contract(void) {
    struct nas_vfs_type immutable=type;
    immutable.read_only=true;
    immutable.lookup_child=volatile_cover_lookup;
    immutable.unlink=volatile_cover_unlink;
    immutable.unlink_open_dir_safe=true;
    const struct nas_vfs_mount underlay={.type=&immutable,.mountpoint="/"};
    assert(nas_vfs_register_mount(&underlay)==0);
    struct nas_vfs_mount_view *view=NULL;
    struct nas_vfs_path cover={0},held={0},found={0},global={0};
    assert(nas_vfs_mount_view_capture(&view)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&cover)==0);
    uint64_t id=0;
    assert(nas_vfs_mount_private_tmpfs(view,&cover,0700,false,4,7,&id)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&held)==0);
    struct nas_open_file *file=&nas_open_files[2];
    const struct nas_vfs_open_options rw={
        .follow_final=true,.create=true,.access=2,.create_mode=0644
    };
    assert(nas_vfs_open_path_in_view(view,&held,NULL,"data",&rw,
                                     &file->vnode,&file->vpath)==0);
    const uint8_t stamp=0x41;
    assert(nas_vfs_write_at(&file->vnode,0,&stamp,1)==1);
    struct nas_fd_table fds={0};
    struct nas_task task={.fds=&fds};
    fds.entries[3]=(struct nas_fd_entry){.kind=FD_ARCHIVE,.slot=2};
    file->refcount=1;
    file->vnode_pinned=true;
    file->status_flags=2;
    nas_current_task=&task;
    struct nas_mapped_file *mapping=NULL;
    assert(nas_fs_mmap_pin(3,true,&mapping)==0);
    nas_current_task=NULL;
    uint64_t page=0;
    assert(nas_fs_mmap_page(mapping,0,&page)==0 && nas_frame_refs(page)==2);

    /* Test-only change in provider mutability AFTER the real attach gate. */
    immutable.read_only=false;
    assert(nas_vfs_path_root(&global)==0);
    assert(nas_vfs_unlink_child(&global,"child",0x200)==0);
    assert(cover_deleted && !has_attachment(view,id));
    assert(nas_vfs_path_parent(&held,NULL,&found)==0 && found.dentry==held.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&found)==-ENOENT);
    assert(nas_vfs_open_path_in_view(view,&held,NULL,"new",&rw,
                                     &nas_open_files[3].vnode,
                                     &nas_open_files[3].vpath)==0);
    nas_open_files[3].vnode_pinned=true;
    assert(nas_vfs_path_put(&nas_open_files[3].vpath)==0 &&
           nas_vfs_node_unpin(&nas_open_files[3].vnode)==0);
    nas_open_files[3]=(struct nas_open_file){0};
    assert(nas_fs_mmap_dirty(mapping)==0);
    pages[page/4096U-1][0]=0x63;
    uint8_t value=0;
    assert(nas_vfs_read_at(&file->vnode,0,&value,1)==1 && value==0x63);
    assert(nas_vfs_path_put(&file->vpath)==0 && nas_vfs_node_unpin(&file->vnode)==0);
    *file=(struct nas_open_file){0};
    assert(nas_vfs_path_put(&held)==0 && nas_vfs_path_put(&cover)==0);
    assert(nas_vfs_path_put(&global)==0);
    nas_vfs_mount_view_put(view); /* exact receipt owns remaining view lease */
    assert(nas_vfs_umount_private_tmpfs(id)==-EBUSY); /* only actual mmap pin */
    assert(nas_frame_put(page));
    nas_fs_mmap_put(mapping);
    assert(nas_vfs_umount_private_tmpfs(id)==0 && !nas_frame_refs(page));
    assert(nas_vfs_unregister_mount(&underlay)==0);
    assert(!dentry_live);
}

static int special_lookup(const struct nas_fs_node *parent,const char *leaf,
                          struct nas_fs_node *out) {
    if(!strcmp(leaf,"character")) {
        *out=(struct nas_fs_node){.ino=101,.mode=0020666,.rdev=(1U<<8)|3};
        return 0;
    }
    if(!strcmp(leaf,"block")) {
        *out=(struct nas_fs_node){.ino=102,.mode=0060666,.rdev=8U<<8};
        return 0;
    }
    if(!strcmp(leaf,"socket")) {
        *out=(struct nas_fs_node){.ino=103,.mode=0140666};
        return 0;
    }
    return child_lookup(parent,leaf,out);
}
static void nodev_contract(void) {
    struct nas_vfs_type provider=type;
    provider.read_only=true;
    provider.lookup_child=special_lookup;
    struct nas_vfs_mount base={.type=&provider,.mountpoint="/"};
    struct nas_vfs_mount restricted_mount={.type=&provider,.mountpoint="/child",
        .read_only=true,.private_restrictions=NAS_VFS_MOUNT_NODEV};
    struct nas_vfs_mount unrestricted_mount=restricted_mount;
    unrestricted_mount.private_restrictions=0;
    assert(nas_vfs_register_mount(&restricted_mount)==-EINVAL);
    assert(nas_vfs_register_mount(&base)==0);
    for(unsigned i=0;i<2;i++) {
        struct nas_vfs_mount_view *view=NULL;
        struct nas_vfs_path cover={0},path={0};
        struct nas_fs_node node={0};
        uint64_t id=0;
        const struct nas_vfs_mount *mount=i ? &restricted_mount : &unrestricted_mount;
        assert(nas_vfs_mount_view_capture(&view)==0);
        assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&cover)==0);
        assert(nas_vfs_mount_view_register_private(view,&cover,mount,&id)==0 && id);
        const struct nas_vfs_open_options rd={.follow_final=true};
        const struct nas_vfs_open_options opath={.follow_final=true,.path_only=true};
        const char *devs[]={"/child/character","/child/block"};
        for(unsigned j=0;j<2;j++) {
            /* Without NODEV the preexisting scoped special-device support
             * limit remains EOPNOTSUPP. NODEV itself denies before dispatch. */
            assert(nas_vfs_open_path_in_view(view,NULL,NULL,devs[j],&rd,&node,&path)
                   ==(i ? -EACCES : -EOPNOTSUPP));
            assert(nas_vfs_open_path_in_view(view,NULL,NULL,devs[j],&opath,&node,&path)==0);
            assert(node.rdev && node.mount_id==id);
            assert(nas_vfs_path_put(&path)==0 && nas_vfs_node_unpin(&node)==0);
        }
        /* NODEV must not change FIFO/socket semantics or the global view. */
        assert(nas_vfs_open_path_in_view(view,NULL,NULL,"/child/fifo",&rd,&node,&path)==-EOPNOTSUPP);
        assert(nas_vfs_open_path_in_view(view,NULL,NULL,"/child/socket",&rd,&node,&path)==-EOPNOTSUPP);
        assert(nas_vfs_open_path_at(NULL,NULL,"/child/character",&rd,&node,&path)==0);
        assert(node.mount_id!=id && node.mount->private_restrictions==0);
        assert(nas_vfs_path_put(&path)==0 && nas_vfs_node_unpin(&node)==0);
        assert(nas_vfs_path_put(&cover)==0);
        assert(nas_vfs_mount_view_unregister_private(view,mount,id)==0);
        nas_vfs_mount_view_put(view);
    }
    assert(nas_vfs_unregister_mount(&base)==0);
}
static void expect_mount_ro(struct nas_vfs_mount_view *view,uint64_t id,
                            bool attachment_ro,bool backend_ro) {
    struct nas_vfs_mount_snapshot snapshot={0};
    for(unsigned i=0;nas_vfs_mount_view_snapshot(view,i,&snapshot)==0;i++) {
        if(snapshot.mount_id!=id)continue;
        assert(snapshot.read_only==attachment_ro && snapshot.super_read_only==backend_ro);
        return;
    }
    assert(!"missing mount");
}

/* Exercise the backing/attachment lease seam without publishing a bind or
 * projecting fake directory aliases. These two borrowed representations
 * deliberately use VFS's actual lease/writer operations on isolated
 * fixture slots; the existing fixture below covers real independent tmpfs. */
static unsigned shared_first,shared_last;
static uint64_t last_provider_id;
static int backing_first(const struct nas_fs_node *node) {
    assert(!nas_vfs_node_has_lease(node));
    ++shared_first;
    return 0;
}
static void backing_last(const struct nas_fs_node *node) {
    assert(!nas_vfs_node_has_lease(node));
    ++shared_last;
    last_provider_id=node->mount_id;
}
struct backing_data_fixture {uint64_t id;uint8_t data;unsigned writes;};
static struct backing_data_fixture *checked_provider(const struct nas_fs_node *node) {
    struct backing_data_fixture *ctx=node->mount->private_data;
    assert(ctx && node->mount_id==ctx->id);
    return ctx;
}
static int backing_validate(const struct nas_fs_node *node) {
    (void)checked_provider(node);return 0;
}
static int backing_getattr(const struct nas_fs_node *node,struct nas_fs_node *out) {
    (void)checked_provider(node);
    *out=*node;out->uid=34;return 0;
}
static int64_t backing_read(const struct nas_fs_node *node,uint64_t off,
                            uint8_t *dst,uint64_t len) {
    struct backing_data_fixture *ctx=checked_provider(node);
    if(off || !len)return 0;
    *dst=ctx->data;return 1;
}
static int64_t backing_write(const struct nas_fs_node *node,uint64_t off,
                             const uint8_t *src,uint64_t len) {
    struct backing_data_fixture *ctx=checked_provider(node);
    if(off || !len)return 0;
    ctx->data=*src;++ctx->writes;return 1;
}
static void backing_identity_contract(void) {
    struct nas_vfs_type local=type;
    local.first_inode_pin=backing_first;
    local.last_inode_unpin=backing_last;
    local.validate_inode=backing_validate;local.getattr=backing_getattr;
    local.read_at=backing_read;local.write_at=backing_write;
    unsigned at=mount_slots;
    for(unsigned i=0;i+2<mount_slots;i++) {
        if(!mount_slot_at(i)->used && !mount_slot_at(i+1)->used &&
           !mount_slot_at(i+2)->used) {at=i;break;}
    }
    assert(at<mount_slots);
    struct mount_slot *first=mount_slot_at(at),*peer=mount_slot_at(at+1),
                      *separate=mount_slot_at(at+2);
    struct backing_data_fixture shared_context={41,0x31,0},foreign_context={43,0x43,0};
    const int token=0,other_token=0,owner_a=0,owner_b=0,owner_c=0;
    *first=(struct mount_slot){.used=true,.private_attachment=true,.device_id=41,
        .superblock={.type=&local,.private_data=(void *)&shared_context}};
    *peer=*first;peer->device_id=42;
    peer->backing=(struct inode_backing_identity){first,first->device_id};
    *separate=*first;separate->device_id=43;
    separate->superblock.private_data=(void *)&foreign_context;
    struct nas_fs_node a={.filesystem=&local,.mount=&first->superblock,.mount_id=41,
        .ino=55,.inode=&token,.size=4,.mode=0100644};
    struct nas_fs_node b=a,c=a,unrelated=a;
    b.mount=&peer->superblock;b.mount_id=42;
    c.mount=&separate->superblock;c.mount_id=43;c.size=20;
    unrelated=b;unrelated.ino=56;unrelated.inode=&other_token;
    assert(nas_vfs_nodes_same_backing_inode(&a,&b));
    assert(!nas_vfs_nodes_same_backing_inode(&a,&c));
    assert(!nas_fs_node_same_identity(&a,&b));
    assert(nas_vfs_node_pin(&a)==0 && nas_vfs_node_pin(&c)==0 &&
           nas_vfs_node_pin(&unrelated)==0 && shared_first==3);
    bool held=true;
    assert(nas_vfs_node_unpin(&b)==-EINVAL);
    assert(nas_vfs_private_writer_get(&b,&held)==-ESTALE && !held);
    assert(nas_vfs_private_writer_get(&a,&held)==0 && held);
    assert(nas_vfs_private_writer_put(&b)==-ESTALE && first->private_writers==1);
    assert(nas_vfs_posix_locks(&a)!=nas_vfs_posix_locks(&c));
    assert(nas_vfs_flock(&a,&owner_a,2)==0);
    assert(nas_vfs_flock(&c,&owner_c,2)==0);
    fail_alloc=true; /* Can't attach another exact pin on OOM. */
    assert(nas_vfs_node_pin(&b)==-ENOMEM && peer->open_refs==1);
    fail_alloc=false;
    assert(nas_vfs_node_pin(&b)==0 && shared_first==3);
    struct nas_fs_node attrs={0};
    assert(nas_vfs_getattr(&b,&attrs)==0 && attrs.mount==b.mount &&
           attrs.mount_id==b.mount_id && attrs.uid==34);
    uint8_t got=0,byte=0x7e;
    assert(nas_vfs_read_at(&b,0,&got,1)==1 && got==0x31);
    assert(nas_vfs_write_at(&b,0,&byte,1)==1 && shared_context.writes==1);
    assert(nas_vfs_read_at(&a,0,&got,1)==1 && got==byte);
    assert(nas_vfs_read_at(&c,0,&got,1)==1 && got==0x43);
    peer->superblock.attachment_read_only=true;
    assert(nas_vfs_write_at(&b,0,&byte,1)==-EROFS && shared_context.writes==1);
    assert(nas_vfs_private_writer_get(&b,&held)==-EROFS && !held);
    assert(nas_vfs_read_at(&b,0,&got,1)==1 && got==byte);
    assert(nas_vfs_write_at(&a,0,&byte,1)==1 && shared_context.writes==2);
    peer->superblock.attachment_read_only=false;
    first->superblock.read_only=true;
    assert(!nas_vfs_can_write(&b) && nas_vfs_can_write(&c));
    assert(nas_vfs_write_at(&b,0,&byte,1)==-EROFS && shared_context.writes==2);
    assert(nas_vfs_private_writer_get(&b,&held)==-EROFS && !held);
    first->superblock.read_only=false;
    assert(nas_vfs_can_write(&b));
    struct nas_mapped_file *aliased_mapping=NULL;
    assert(mmap_pin_node(&b,false,&aliased_mapping)==0);
    assert(nas_fs_mmap_matches(aliased_mapping,&a));
    assert(!nas_fs_mmap_matches(aliased_mapping,&c));
    assert(nas_vfs_posix_locks(&a)==nas_vfs_posix_locks(&b));
    assert(nas_vfs_flock(&b,&owner_b,2)==-EWOULDBLOCK);
    publish_inode_size(&a,12);
    assert(nas_vfs_node_size(&b)==12 && nas_vfs_node_size(&c)==20);
    assert(nas_vfs_private_writer_put(&a)==0);
    assert(nas_vfs_node_unpin(&a)==0 && shared_last==0);
    assert(unregister_mount_slot(at)==-EBUSY); /* alias owns provider, not a child */
    assert(nas_vfs_private_writer_get(&a,&held)==-ESTALE && !held);
    assert(nas_vfs_private_writer_get(&b,&held)==0 && held);
    assert(nas_vfs_private_writer_put(&a)==-ESTALE);
    assert(nas_vfs_private_writer_put(&unrelated)==-ESTALE);
    assert(nas_vfs_private_writer_put(&b)==0);
    assert(nas_vfs_node_unpin(&b)==0 && shared_last==0);
    nas_fs_mmap_put(aliased_mapping);
    assert(shared_last==1 && last_provider_id==41);
    assert(nas_vfs_node_unpin(&c)==0 && shared_last==2);
    assert(nas_vfs_node_unpin(&unrelated)==0 && shared_last==3);
    ++first->device_id;
    assert(!nas_vfs_nodes_same_backing_inode(&a,&b));
    assert(nas_vfs_node_pin(&b)==-ESTALE);
    *first=(struct mount_slot){0};
    *peer=(struct mount_slot){0};
    *separate=(struct mount_slot){0};
}
static void attachment_writer_contract(void) {
    struct nas_vfs_type immutable=type;
    immutable.read_only=true;
    const struct nas_vfs_mount underlay={.type=&immutable,.mountpoint="/"};
    assert(nas_vfs_register_mount(&underlay)==0);
    struct nas_vfs_mount_view *a=NULL,*b=NULL;
    struct nas_vfs_path cover_a={0},cover_b={0},root_a={0},root_b={0};
    assert(nas_vfs_mount_view_capture(&a)==0 && nas_vfs_mount_view_capture(&b)==0);
    assert(nas_fs_lookup_path_in_view(a,NULL,NULL,"/child",true,&cover_a)==0);
    assert(nas_fs_lookup_path_in_view(b,NULL,NULL,"/child",true,&cover_b)==0);
    uint64_t id_a=0,id_b=0;
    assert(nas_vfs_mount_private_tmpfs(a,&cover_a,0700,false,4,7,&id_a)==0);
    assert(nas_vfs_mount_private_tmpfs(b,&cover_b,0700,false,4,7,&id_b)==0);
    assert(nas_fs_lookup_path_in_view(a,NULL,NULL,"/child",true,&root_a)==0);
    assert(nas_fs_lookup_path_in_view(b,NULL,NULL,"/child",true,&root_b)==0);
    assert(nas_vfs_private_mount_remount_ro(b,&root_a,true)==-EXDEV);
    assert(nas_vfs_private_mount_remount_ro(a,&cover_a,true)==-EINVAL);

    const struct nas_vfs_open_options rw={.follow_final=true,.create=true,
                                         .access=2,.create_mode=0666};
    const struct nas_vfs_open_options read_only={.follow_final=true};
    struct nas_open_file *opened=&nas_open_files[2];
    struct nas_fs_node other={0},node={0};struct nas_vfs_path other_path={0},path={0},copy={0};
    assert(nas_vfs_open_path_in_view(a,&root_a,NULL,"data",&rw,&opened->vnode,&opened->vpath)==0);
    assert(nas_vfs_open_path_in_view(b,&root_b,NULL,"data",&rw,&other,&other_path)==0);
    assert(nas_vfs_path_get(&opened->vpath,&copy)==0);
    assert(!copy.file_write_lease);
    assert(nas_vfs_private_mount_remount_ro(a,&root_a,true)==-EBUSY);
    expect_mount_ro(a,id_a,false,false);
    assert(nas_vfs_write_at(&opened->vnode,0,(const uint8_t *)"a",1)==1);

    /* Exercise actual VFS data-backed mappings. Model transfer of the
     * internal owned Path into a File; this scoped open has no public ABI. */
    struct nas_fd_table fds={0};
    struct nas_task task={.fds=&fds};
    fds.entries[3]=(struct nas_fd_entry){.kind=FD_ARCHIVE,.slot=2};
    opened->refcount=1;opened->vnode_pinned=true;opened->status_flags=2;
    nas_current_task=&task;
    struct nas_mapped_file *mapped=NULL,*writable=NULL,*cow=NULL;
    assert(nas_fs_mmap_pin(3,false,&mapped)==0); /* MAYWRITE via mprotect */
    assert(nas_fs_mmap_pin(3,true,&writable)==0);
    assert(nas_fs_mmap_pin_private(3,&cow)==0);
    assert(nas_fs_mmap_get(mapped)); /* fork/split share owner */
    nas_current_task=NULL;
    assert(nas_vfs_path_put(&opened->vpath)==0 && nas_vfs_node_unpin(&opened->vnode)==0);
    *opened=(struct nas_open_file){0};
    assert(nas_vfs_private_mount_remount_ro(a,&root_a,true)==-EBUSY);
    assert(nas_fs_mmap_dirty(mapped)==0);
    assert(nas_fs_mmap_dirty(writable)==0);
    nas_fs_mmap_put(writable);
    nas_fs_mmap_put(mapped);
    assert(nas_vfs_private_mount_remount_ro(a,&root_a,true)==-EBUSY);
    nas_fs_mmap_put(mapped);

    assert(nas_vfs_private_mount_remount_ro(a,&root_a,true)==0);
    expect_mount_ro(a,id_a,true,false);
    expect_mount_ro(b,id_b,false,false);
    assert(nas_vfs_mkdir_child(&root_a,"new",0700)==-EROFS);
    assert(nas_vfs_open_path_in_view(a,&root_a,NULL,"new",&rw,&node,&path)==-EROFS);
    assert(nas_vfs_open_path_in_view(a,&root_a,NULL,"data",&rw,&node,&path)==-EROFS);
    assert(nas_vfs_open_path_in_view(a,&root_a,NULL,"data",&read_only,&node,&path)==0);
    uint8_t stamp=0;
    assert(nas_vfs_write_at(&node,0,(const uint8_t *)"x",1)==-EROFS);
    assert(nas_vfs_read_at(&node,0,&stamp,1)==1 && stamp=='a');
    assert(nas_fs_mmap_read_private(cow,0,&stamp,1)==1 && stamp=='a');
    assert(nas_vfs_write_at(&other,0,(const uint8_t *)"b",1)==1);
    assert(nas_vfs_mkdir_child(&root_b,"new",0700)==0);
    assert(nas_vfs_private_mount_remount_ro(a,&root_a,false)==0);
    expect_mount_ro(a,id_a,false,false);
    assert(nas_vfs_create_child(&root_a,"new",0600)==0);

    nas_fs_mmap_put(cow);
    assert(nas_vfs_path_put(&copy)==0);
    assert(nas_vfs_path_put(&path)==0 && nas_vfs_node_unpin(&node)==0);
    assert(nas_vfs_path_put(&other_path)==0 && nas_vfs_node_unpin(&other)==0);
    assert(nas_vfs_path_put(&root_a)==0 && nas_vfs_path_put(&root_b)==0);
    assert(nas_vfs_path_put(&cover_a)==0 && nas_vfs_path_put(&cover_b)==0);
    nas_vfs_mount_view_put(a);nas_vfs_mount_view_put(b);
    assert(nas_vfs_umount_private_tmpfs(id_a)==0 && nas_vfs_umount_private_tmpfs(id_b)==0);
    assert(nas_vfs_unregister_mount(&underlay)==0);
}

#ifdef NAS_ENABLE_M180_FS_USER_IRQ
#include "../kernel/fs/broker.h"
static bool any_worker,mount_worker;
static bool provider_is_worker,provider_cover_missing,provider_cover_replaced;
static bool inspect_pending,interleaved,provider_rename_fails;
static const char *provider_cover_name="tmp";
static unsigned provider_lookups,provider_final_releases;
static struct nas_vfs_path *mount_request_owned;
bool nas_kthread_in_worker(void) {return any_worker;}
bool nas_kthread_park(struct nas_wait_queue *queue) {(void)queue;assert(0);return false;}
bool nas_lwext4_async_worker_current(void) {return mount_worker;}
static int mutable_root(const struct nas_vfs_mount *mnt,struct nas_fs_node *out) {
    assert(!provider_is_worker || mount_worker);
    return root(mnt,out);
}
static int mutable_lookup(const struct nas_fs_node *parent,const char *leaf,
                          struct nas_fs_node *out) {
    assert(!provider_is_worker || mount_worker);
    ++provider_lookups;
    if(parent->ino!=1 || (strcmp(leaf,"tmp") && strcmp(leaf,"moved")))return -ENOENT;
    if(inspect_pending && !interleaved) {
        /* An external Task may run while this provider's exact namei waits
         * for an IRQ. A competing attach must not reuse the reserved
         * registration even if it will later be denied by worker policy. */
        assert(any_worker && mount_worker && mount_request_owned);
        struct runtime_tmpfs *pending=&runtime_tmpfs[0];
        assert(pending->pending && !pending->used && pending->root &&
               pending->mount.private_data==pending->root &&
               pending->quota.max_inodes==8 && pending->quota.used_inodes==1);
        struct nas_tmp_file *orig_root=pending->root;
        interleaved=true;
        any_worker=mount_worker=false;
        uint64_t bad=70;
        assert(nas_vfs_mount_private_tmpfs(mount_request_owned->view,
            mount_request_owned,0700,false,2,3,&bad)==-EBUSY && !bad);
        assert(pending->pending && !pending->used && pending->root==orig_root &&
               pending->quota.max_inodes==8 && pending->quota.used_inodes==1);
        assert(!runtime_tmpfs[1].pending && !runtime_tmpfs[1].used &&
               !runtime_tmpfs[1].root && !runtime_tmpfs[1].quota.used_inodes);
        any_worker=mount_worker=true;
    }
    if(strcmp(leaf,provider_cover_name))return -ENOENT;
    if(provider_cover_missing && !provider_cover_replaced)return -ENOENT;
    *out=(struct nas_fs_node){.ino=provider_cover_replaced ? 43 : 42,
                              .is_dir=true,.mode=0040755};
    return 0;
}
static int mutable_rmdir(const struct nas_fs_node *parent,const char *leaf,
                         uint64_t flags) {
    assert((!provider_is_worker || mount_worker) && parent->ino==1 &&
           !strcmp(leaf,provider_cover_name) && flags==0x200 && !provider_cover_missing);
    provider_cover_missing=true;
    return 0;
}
static int mutable_rename(const struct nas_fs_node *a,const char *old_name,
                          const struct nas_fs_node *b,const char *new_name,
                          uint64_t flags) {
    assert((!provider_is_worker || mount_worker) && a->ino==1 && b->ino==1 &&
           !strcmp(old_name,provider_cover_name) && !flags && !provider_cover_missing);
    if(provider_rename_fails)return -EIO;
    assert(!strcmp(new_name,"tmp") || !strcmp(new_name,"moved"));
    provider_cover_name=!strcmp(new_name,"tmp")?"tmp":"moved";
    return 0;
}
static void mutable_last_pin(const struct nas_fs_node *node) {
    assert(!provider_is_worker || mount_worker);
    if(node->ino==42)++provider_final_releases;
}
struct private_mount_work {
    struct nas_vfs_path target;
    uint64_t receipt;
};
static int64_t mutable_attachment_work(void *opaque) {
    struct private_mount_work *work=opaque;
    assert(any_worker && mount_worker && work->target.view && work->target.dentry);
    assert(!nas_current_task);
    mount_request_owned=&work->target;
    inspect_pending=true;
    int rc=nas_vfs_mount_private_tmpfs_with_flags(work->target.view,&work->target,
        01777,false,4,8,NAS_VFS_MOUNT_NOSUID|NAS_VFS_MOUNT_NODEV,&work->receipt);
    inspect_pending=false;
    mount_request_owned=NULL;
    assert(nas_vfs_path_put(&work->target)==0);
    return rc;
}
static void mutable_worker_underlay_contract(bool use_worker) {
    struct nas_vfs_type mutable={
        .name="mutable-dirs",.root=mutable_root,.lookup_child=mutable_lookup,
        .unlink=mutable_rmdir,.rename=mutable_rename,
        .last_inode_unpin=mutable_last_pin,
        .unlink_open_dir_safe=true,.rename_replace_open_safe=true};
    struct nas_vfs_mount base={.type=&mutable,.mountpoint="/",.worker_io=use_worker};
    provider_is_worker=use_worker;
    provider_cover_missing=provider_cover_replaced=false;
    provider_cover_name="tmp";
    unsigned releases_before=provider_final_releases;
    struct nas_vfs_mount_view *view=NULL,*peer=NULL;
    struct nas_vfs_path cover={0},peer_cover={0},found={0},root_path={0},held={0};
    any_worker=mount_worker=use_worker;
    assert(nas_vfs_register_mount(&base)==0);
    assert(nas_vfs_mount_view_capture(&view)==0);
    assert(nas_vfs_mount_view_capture(&peer)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/tmp",false,&cover)==0);
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/tmp",false,&peer_cover)==0);
    assert(cover.dentry==peer_cover.dentry && cover.view!=peer_cover.view);
    uint64_t id=0,bad=1;
    assert(nas_vfs_mount_private_tmpfs(view,&peer_cover,0700,false,2,3,&bad)==-EXDEV &&
           !bad);
    mutable.rename_replace_open_safe=false;
    assert(nas_vfs_mount_private_tmpfs(view,&cover,0700,false,2,3,&bad)==-EOPNOTSUPP &&
           !bad);
    mutable.rename_replace_open_safe=true;
    if(use_worker) {
        unsigned before=provider_lookups;
        mount_worker=false; /* an unrelated kernel worker is not the owner */
        assert(nas_vfs_mount_private_tmpfs(view,&cover,0700,false,2,3,&bad)==-EBUSY &&
               !bad && provider_lookups==before);
        any_worker=false;
        struct nas_fs_broker_request *req=nas_fs_broker_request_new(
            sizeof(struct private_mount_work),mutable_attachment_work,NULL);
        assert(req);
        struct private_mount_work *work=nas_fs_broker_request_payload(req);
        assert(nas_vfs_path_get(&cover,&work->target)==0);
        assert(nas_vfs_path_put(&cover)==0);
        assert(nas_fs_broker_request_submit(req)==0 && !nas_fs_broker_request_ready(req));
        nas_fs_broker_request_shutdown(); /* drain the real queue, then exit */
        any_worker=mount_worker=true;
        nas_fs_broker_serve();
        assert(nas_fs_broker_request_ready(req) && nas_fs_broker_request_result(req)==0 &&
               interleaved && !work->target.dentry);
        assert(nas_fs_broker_request_claim(req));
        id=work->receipt;
        nas_fs_broker_request_detach(req);
        struct nas_fs_broker_stats stats={0};
        nas_fs_broker_get_stats(&stats);
        assert(stats.submitted==1 && stats.started==1 && stats.completed==1 &&
               nas_fs_broker_shutdown_complete());
    } else {
        assert(nas_vfs_mount_private_tmpfs_with_flags(view,&cover,01777,false,4,8,
              NAS_VFS_MOUNT_NOSUID|NAS_VFS_MOUNT_NODEV,&id)==0);
        assert(nas_vfs_path_put(&cover)==0);
    }
    assert(id && has_attachment(view,id) && !has_attachment(peer,id));
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/tmp",true,&held)==0 &&
           held.mount_id==id);
    struct nas_fs_node node;
    assert(nas_vfs_path_node(&held,&node)==0 && node.mode==0041777 &&
           node.mount->private_restrictions==(NAS_VFS_MOUNT_NOSUID|NAS_VFS_MOUNT_NODEV));
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/tmp",true,&found)==0 &&
           found.dentry==peer_cover.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_path_root_in_view(view,&root_path)==0);
    assert(nas_vfs_unlink_child(&root_path,"tmp",0x200)==-EBUSY);
    assert(nas_vfs_rename_child_with_intent(&root_path,"tmp",&root_path,"moved",0,false)
           ==-EBUSY);
    assert(nas_vfs_path_put(&root_path)==0 && !provider_cover_missing);
    assert(nas_vfs_path_root(&root_path)==0);
    provider_rename_fails=true;
    assert(nas_vfs_rename_child_with_intent(&root_path,"tmp",&root_path,"moved",0,false)
           ==-EIO);
    provider_rename_fails=false;
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/tmp",true,&found)==0 &&
           found.dentry==held.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_rename_child_with_intent(&root_path,"tmp",&root_path,"moved",0,false)
           ==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/tmp",true,&found)==-ENOENT);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/moved",true,&found)==0 &&
           found.dentry==held.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/moved",true,&found)==0 &&
           found.dentry==peer_cover.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_rename_child_with_intent(&root_path,"moved",&root_path,"tmp",0,false)
           ==0);
    assert(nas_vfs_unlink_child(&root_path,"tmp",0x200)==0);
    assert(nas_vfs_path_put(&root_path)==0 && provider_cover_missing &&
           !has_attachment(view,id));
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/tmp",true,&found)==-ENOENT);
    assert(nas_vfs_mount_private_tmpfs(peer,&peer_cover,0700,false,2,3,&bad)==-ENOENT &&
           !bad);
    provider_cover_replaced=true;
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/tmp",true,&found)==0 &&
           nas_vfs_path_node(&found,&node)==0 && node.ino==43 &&
           found.dentry!=peer_cover.dentry && found.mount_id!=id);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_path_parent(&held,NULL,&found)==0 && found.dentry==held.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_umount_private_tmpfs(id)==-EBUSY); /* anchored private root */
    assert(nas_vfs_path_put(&held)==0 && nas_vfs_path_put(&peer_cover)==0);
    assert(provider_final_releases==releases_before); /* receipt still owns cover */
    if(use_worker) {
        mount_worker=false;
        assert(nas_vfs_umount_private_tmpfs(id)==-EBUSY &&
               provider_final_releases==releases_before); /* wrong worker */
        mount_worker=true;
    }
    assert(nas_vfs_umount_private_tmpfs(id)==0 &&
           provider_final_releases==releases_before+1);
    nas_vfs_mount_view_put(view);
    nas_vfs_mount_view_put(peer);
    assert(nas_vfs_unregister_mount(&base)==0 && !dentry_live);
    any_worker=mount_worker=false;
}
#endif

/* Real mounted VFS topology over a deliberately immutable provider. */
static int immutable_root(const struct nas_vfs_mount *mount,struct nas_fs_node *out) {
    assert(mount && mount->private_data);
    *out=(struct nas_fs_node){.ino=70,.inode=mount->private_data,
        .mode=0040755,.is_dir=true};
    return 0;
}
static const struct nas_vfs_mount *verified_source;
static int immutable_lookup(const struct nas_fs_node *node,const char *name,
                            struct nas_fs_node *out) {
    assert(node->mount==verified_source);
    uint64_t dir=0;
    if(node->ino==70 && !strcmp(name,"outer"))dir=72;
    if(node->ino==70 && !strcmp(name,"other"))dir=73;
    if(node->ino==72 && !strcmp(name,"sub tree"))dir=74;
    if(node->ino==74 && !strcmp(name,"nested"))dir=75;
    if(dir) {
        *out=(struct nas_fs_node){.ino=dir,.inode=node->inode,
                                 .mode=0040755,.is_dir=true};
        return 0;
    }
    if((node->ino!=70 && node->ino!=74) || strcmp(name,"data"))return -ENOENT;
    *out=(struct nas_fs_node){.ino=71,.inode=node->inode,.size=1,.mode=0100644};
    return 0;
}
static int64_t immutable_read(const struct nas_fs_node *node,uint64_t offset,
                             uint8_t *dst,uint64_t length) {
    assert(node->mount==verified_source && node->ino==71);
    if(offset || !length)return 0;
    *dst=*(const uint8_t *)node->mount->private_data;
    return 1;
}
static int immutable_entries(const struct nas_fs_node *node,uint64_t cursor,
                             struct nas_vfs_dirent *out,unsigned maximum) {
    assert(node->mount==verified_source && (node->ino==70 || node->ino==74));
    unsigned n=0;
    static const char *const names[]={".","..","data","nested"};
    unsigned count=node->ino==74?4:3;
    while(cursor<count && n<maximum) {
        size_t len=strlen(names[cursor]);
        uint64_t ino=cursor==0?node->ino:cursor==1?(node->ino==74?72:70):
                     cursor==2?71:75;
        out[n]=(struct nas_vfs_dirent){.ino=ino,
            .dtype=cursor==2?8:4,.name_len=(uint8_t)len};
        memcpy(out[n++].name,names[cursor++],len+1);
    }
    return (int)n;
}
static void immutable_root_alias_contract(void) {
    struct nas_vfs_type under_type=type;
    under_type.read_only=true;
    struct nas_vfs_type source_type={.name="immutable fixture",.read_only=true,
        .immutable_directory_tree=true,.root=immutable_root,.lookup_child=immutable_lookup,
        .read_at=immutable_read,.read_dir=immutable_entries};
    static const uint8_t data=0x67;
    const struct nas_vfs_mount under={.type=&under_type,.mountpoint="/"};
    const struct nas_vfs_mount source_mount={.type=&source_type,.mountpoint="/proc",
        .private_data=(void *)&data};
    const struct nas_vfs_mount receipt={0};
    assert(nas_vfs_register_mount(&under)==0);
    assert(nas_vfs_register_mount(&source_mount)==0);
    struct nas_vfs_mount_view *view=NULL,*peer=NULL;
    assert(nas_vfs_mount_view_capture(&view)==0);
    assert(nas_vfs_mount_view_capture(&peer)==0);
    struct nas_vfs_path src={0},dst={0},alias={0},actual={0},peer_target={0},
        exposed={0},from_src={0},temporary={0};
    struct nas_fs_node source_node={0},alias_node={0},data_node={0},src_file={0};
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc",true,&src)==0);
    assert(nas_vfs_path_node(&src,&source_node)==0);
    verified_source=source_node.mount;
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&dst)==0);
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/child",true,&peer_target)==0);
    uint64_t id=0;
    assert(nas_vfs_mount_view_alias_immutable_root(view,&src,&peer_target,&receipt,&id)==-EXDEV);
    source_type.immutable_directory_tree=false;
    assert(nas_vfs_mount_view_alias_immutable_root(view,&src,&dst,&receipt,&id)==-EOPNOTSUPP);
    source_type.immutable_directory_tree=true;
    assert(nas_vfs_mount_view_alias_immutable_root(view,&src,&dst,&receipt,&id)==0 && id);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&alias)==0);
    assert(nas_vfs_path_node(&alias,&alias_node)==0 && alias_node.ino==source_node.ino &&
           alias_node.mount_id==id && id!=source_node.mount_id);
    assert(nas_vfs_node_device(&alias_node)==nas_vfs_node_device(&source_node));
    uint64_t mount_id=0;
    bool is_root=false;
    assert(nas_vfs_statx_mount_identity(alias_node.mount_id,alias_node.ino,
                                      &mount_id,&is_root)==0 && mount_id==id && is_root);
    bool seen=false;
    for(unsigned i=0;;i++) {
        struct nas_vfs_mount_snapshot info;
        if(nas_vfs_mount_view_snapshot(view,i,&info))break;
        if(info.mount_id!=id)continue;
        assert(!seen && info.read_only && info.super_read_only &&
               !strcmp(info.target,"/child") && !strcmp(info.root,"/") &&
               info.device==nas_vfs_node_device(&source_node));
        seen=true;
    }
    assert(seen);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child/..",true,&exposed)==0);
    assert(nas_vfs_path_node(&exposed,&src_file)==0 && src_file.ino==1);
    struct nas_vfs_dirent entries[4]={0};
    assert(nas_vfs_path_read_dir(&alias,0,entries,4)==3 &&
           !strcmp(entries[1].name,"..") && entries[1].ino==1 &&
           !strcmp(entries[2].name,"data"));
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child/data",true,&actual)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/data",true,&from_src)==0);
    assert(nas_vfs_path_node(&actual,&data_node)==0 && data_node.mount_id==id);
    assert(nas_vfs_statx_mount_identity(data_node.mount_id,data_node.ino,
                                      &mount_id,&is_root)==0 && mount_id==id && !is_root);
    assert(nas_vfs_path_node(&from_src,&src_file)==0 &&
           nas_vfs_nodes_same_backing_inode(&data_node,&src_file));
    uint8_t byte=0;
    assert(nas_vfs_read_at(&data_node,0,&byte,1)==1 && byte==data);
    assert(nas_vfs_write_at(&data_node,0,&byte,1)==-EROFS);
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/child",true,&temporary)==0 &&
           temporary.mount_id==peer_target.mount_id);
    assert(nas_vfs_path_put(&temporary)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&receipt,id)==-EBUSY);
    assert(nas_vfs_path_put(&actual)==0 && nas_vfs_path_put(&alias)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&receipt,id)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&temporary)==0 &&
           temporary.dentry==dst.dentry);
    assert(nas_vfs_path_put(&temporary)==0);
    struct nas_vfs_path subtree={0},other={0},descendant={0};
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/outer/sub tree",true,&subtree)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/other",true,&other)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/outer/sub tree/nested",true,
                                      &descendant)==0);
    assert(nas_vfs_mount_view_alias_immutable_root(view,&subtree,&other,&receipt,&id)
           ==-EOPNOTSUPP && !id);
    assert(nas_vfs_mount_view_alias_immutable_subtree(view,&subtree,&src,&receipt,&id)
           ==-EINVAL && !id);
    assert(nas_vfs_mount_view_alias_immutable_subtree(view,&subtree,&descendant,&receipt,&id)
           ==-EINVAL && !id);
    const struct nas_vfs_mount inner={.mountpoint="/proc/outer/sub tree/nested",
        .type=&source_type,.private_data=(void *)&data,.read_only=true};
    uint64_t inner_id=0;
    assert(nas_vfs_mount_view_register_private(view,&descendant,&inner,&inner_id)==0);
    assert(nas_vfs_mount_view_alias_immutable_subtree(view,&subtree,&other,&receipt,&id)
           ==-EBUSY && !id);
    assert(nas_vfs_mount_view_unregister_private(view,&inner,inner_id)==0);
    assert(nas_vfs_mount_view_alias_immutable_subtree(view,&subtree,&other,&receipt,&id)==0 && id);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/other",true,&alias)==0);
    assert(nas_vfs_path_node(&alias,&alias_node)==0 && alias_node.ino==74 &&
           alias_node.mount_id==id && id!=source_node.mount_id &&
           nas_vfs_node_device(&alias_node)==nas_vfs_node_device(&source_node));
    assert(nas_vfs_statx_mount_identity(alias_node.mount_id,alias_node.ino,
                                      &mount_id,&is_root)==0 && mount_id==id && is_root);
    seen=false;
    for(unsigned i=0;;i++) {
        struct nas_vfs_mount_snapshot info;
        if(nas_vfs_mount_view_snapshot(view,i,&info))break;
        if(info.mount_id!=id)continue;
        assert(!seen && info.read_only && !strcmp(info.target,"/proc/other") &&
               !strcmp(info.root,"/outer/sub tree") &&
               info.device==nas_vfs_node_device(&source_node));
        seen=true;
    }
    assert(seen);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/other/..",true,&temporary)==0 &&
           temporary.dentry==src.dentry);
    assert(nas_vfs_path_put(&temporary)==0);
    assert(nas_vfs_path_read_dir(&alias,0,entries,4)==4 &&
           !strcmp(entries[0].name,".") && entries[0].ino==74 &&
           !strcmp(entries[1].name,"..") && entries[1].ino==70 &&
           !strcmp(entries[2].name,"data") && !strcmp(entries[3].name,"nested"));
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/other/data",true,&actual)==0);
    assert(nas_vfs_path_node(&actual,&data_node)==0 && data_node.mount_id==id);
    assert(nas_vfs_read_at(&data_node,0,&byte,1)==1 && byte==data);
    assert(nas_vfs_write_at(&data_node,0,&byte,1)==-EROFS);
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/proc/other/data",true,&temporary)==-ENOENT);
    assert(nas_vfs_mount_view_unregister_private(view,&receipt,id)==-EBUSY);
    assert(nas_vfs_path_put(&actual)==0 && nas_vfs_path_put(&alias)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&receipt,id)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/other",true,&temporary)==0 &&
           temporary.dentry==other.dentry);
    assert(nas_vfs_path_put(&temporary)==0 && nas_vfs_path_put(&descendant)==0 &&
           nas_vfs_path_put(&other)==0 && nas_vfs_path_put(&subtree)==0);
    puts("VFS_IMMUTABLE_SUBTREE_ALIAS_CONTRACT_PASS");
    assert(nas_vfs_path_put(&from_src)==0 && nas_vfs_path_put(&exposed)==0 &&
           nas_vfs_path_put(&src)==0 && nas_vfs_path_put(&dst)==0 &&
           nas_vfs_path_put(&peer_target)==0);
    nas_vfs_mount_view_put(view);
    nas_vfs_mount_view_put(peer);
    assert(nas_vfs_unregister_mount(&source_mount)==0 && nas_vfs_unregister_mount(&under)==0);
    puts("VFS_IMMUTABLE_ROOT_ALIAS_CONTRACT_PASS");
}
/* Exercise canonical mutation coherency over a real alias projection.
 * Only this fixture changes a provider's promise after registration:
 * production still refuses registering mutable providers. */
static const char *mutable_dir_name;
static uint64_t mutable_data_ino;
static bool alias_provider_fail;
static unsigned alias_provider_renames,alias_provider_unlinks;
static int alias_mutable_lookup(const struct nas_fs_node *node,const char *name,
                                 struct nas_fs_node *out) {
    assert(node->mount==verified_source);
    if(node->ino!=74)return immutable_lookup(node,name,out);
    if(!strcmp(name,mutable_dir_name)) {
        *out=(struct nas_fs_node){.ino=75,.inode=node->inode,.mode=0040755,
                                  .is_dir=true};
        return 0;
    }
    if(strcmp(name,"data") || !mutable_data_ino)return -ENOENT;
    *out=(struct nas_fs_node){.ino=mutable_data_ino,.inode=node->inode,
                              .mode=0100644,.nlink=1,.size=1};
    return 0;
}
static int64_t alias_mutable_read(const struct nas_fs_node *node,uint64_t offset,
                                  uint8_t *dst,uint64_t length) {
    assert(node->mount==verified_source && (node->ino==71 || node->ino==76));
    if(offset || !length)return 0;
    *dst=(uint8_t)node->ino;
    return 1;
}
static int alias_mutable_rename(const struct nas_fs_node *from,const char *before,
                                 const struct nas_fs_node *to,const char *after,
                                 uint64_t flags) {
    assert(from->mount==verified_source && to->mount==verified_source &&
           from->ino==74 && to->ino==74 && !flags &&
           !strcmp(before,"nested") && !strcmp(after,"moved"));
    ++alias_provider_renames;
    if(alias_provider_fail)return -EIO;
    mutable_dir_name="moved";
    return 0;
}
static int alias_mutable_unlink(const struct nas_fs_node *parent,const char *name,
                                 uint64_t flags) {
    assert(parent->mount==verified_source && parent->ino==74 &&
           !strcmp(name,"data") && !flags);
    ++alias_provider_unlinks;
    if(alias_provider_fail)return -EIO;
    mutable_data_ino=0;
    return 0;
}
static int alias_mutable_create(const struct nas_fs_node *parent,const char *name,
                                 uint64_t mode) {
    assert(parent->mount==verified_source && parent->ino==74 &&
           !strcmp(name,"data") && mode==0644 && !mutable_data_ino);
    mutable_data_ino=76;
    return 0;
}
static void mutable_alias_edge_contract(void) {
    struct nas_vfs_type under_type=type;
    under_type.read_only=true;
    struct nas_vfs_type provider={
        .name="alias mutation fixture",.read_only=true,.immutable_directory_tree=true,
        .root=immutable_root,.lookup_child=alias_mutable_lookup,
        .read_at=alias_mutable_read,.rename=alias_mutable_rename,
        .unlink=alias_mutable_unlink,.unlink_open_file_safe=true,
        .create=alias_mutable_create
    };
    static const uint8_t token=1;
    const struct nas_vfs_mount under={.type=&under_type,.mountpoint="/"};
    const struct nas_vfs_mount source_mount={.type=&provider,.mountpoint="/proc",
                                            .private_data=(void *)&token};
    const struct nas_vfs_mount receipt={0};
    struct nas_vfs_mount_view *view=NULL;
    struct nas_vfs_path src={0},target={0},host={0},anchor_parent={0},alias={0},
                        old_dir={0},old_file={0},next={0};
    struct nas_fs_node old_inode={0},new_inode={0};
    char rendered[256];
    uint8_t byte=0;
    uint64_t id=0;
    mutable_dir_name="nested";
    mutable_data_ino=71;
    assert(nas_vfs_register_mount(&under)==0);
    assert(nas_vfs_register_mount(&source_mount)==0);
    assert(nas_vfs_mount_view_capture(&view)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/outer/sub tree",true,&src)==0);
    verified_source=src.mount;
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&target)==0);
    assert(nas_vfs_mount_view_alias_immutable_subtree(view,&src,&target,&receipt,&id)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&alias)==0);
    assert(nas_vfs_path_lookup_child(&alias,"nested",&old_dir)==0);
    assert(nas_vfs_path_lookup_child(&alias,"data",&old_file)==0);
    assert(nas_vfs_path_node(&old_file,&old_inode)==0 && old_inode.ino==71);
    assert(nas_vfs_node_pin(&old_inode)==0); /* independent File-style owner */
    assert(nas_fs_lookup_path_in_view(NULL,NULL,NULL,"/proc/outer/sub tree",true,&host)==0);
    assert(nas_fs_lookup_path_in_view(NULL,NULL,NULL,"/proc/outer",true,&anchor_parent)==0);
    provider.immutable_directory_tree=false;
    provider.read_only=false;
    assert(nas_vfs_rename_child_with_intent(&anchor_parent,"sub tree",
           &anchor_parent,"unreachable",0,false)==-EBUSY);
    assert(alias_provider_renames==0);
    alias_provider_fail=true;
    assert(nas_vfs_rename_child_with_intent(&host,"nested",&host,"moved",0,false)==-EIO);
    assert(nas_vfs_path_parent(&old_dir,&alias,&next)==0 &&
           next.dentry==alias.dentry && nas_vfs_path_put(&next)==0);
    assert(nas_vfs_unlink_child(&host,"data",0)==-EIO);
    assert(nas_vfs_path_string(&old_file,rendered)==0 && !strcmp(rendered,"/child/data"));
    alias_provider_fail=false;
    assert(nas_vfs_rename_child_with_intent(&host,"nested",&host,"moved",0,false)==0);
    assert(nas_vfs_path_parent(&old_dir,&alias,&next)==-ENOENT);
    assert(nas_vfs_path_read_dir(&old_dir,0,NULL,0)==-ENOENT);
    assert(nas_vfs_path_lookup_child(&alias,"nested",&next)==-ENOENT);
    assert(nas_vfs_path_lookup_child(&alias,"moved",&next)==0 &&
           next.dentry!=old_dir.dentry && nas_vfs_path_put(&next)==0);
    assert(nas_vfs_unlink_child(&host,"data",0)==0);
    assert(nas_vfs_path_string(&old_file,rendered)==-ENOENT);
    assert(nas_vfs_path_lookup_child(&alias,"data",&next)==-ENOENT);
    assert(nas_vfs_create_child(&host,"data",0644)==0);
    assert(nas_vfs_path_lookup_child(&alias,"data",&next)==0 &&
           next.dentry!=old_file.dentry);
    assert(nas_vfs_path_node(&next,&new_inode)==0 && new_inode.ino==76 &&
           new_inode.mount_id==old_inode.mount_id);
    assert(nas_vfs_read_at(&new_inode,0,&byte,1)==1 && byte==76);
    assert(nas_vfs_read_at(&old_inode,0,&byte,1)==1 && byte==71);
    assert(nas_vfs_node_unpin(&old_inode)==0);
    assert(nas_vfs_path_put(&next)==0 && nas_vfs_path_put(&old_dir)==0 &&
           nas_vfs_path_put(&old_file)==0 && nas_vfs_path_put(&alias)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&receipt,id)==0);
    assert(nas_vfs_path_put(&target)==0 && nas_vfs_path_put(&src)==0 &&
           nas_vfs_path_put(&host)==0 && nas_vfs_path_put(&anchor_parent)==0);
    nas_vfs_mount_view_put(view);
    assert(nas_vfs_unregister_mount(&source_mount)==0);
    assert(nas_vfs_unregister_mount(&under)==0);
    assert(alias_provider_renames==2 && alias_provider_unlinks==2 && !dentry_live);
    puts("VFS_MUTABLE_ALIAS_EDGE_CONTRACT_PASS");
}
/* The source is a production runtime tmpfs, writable from the
 * canonical namespace for the whole test. No policy bit is toggled. */
static void live_mutable_readonly_alias_contract(void) {
    struct nas_vfs_type base_type=type;
    base_type.read_only=true;
    const struct nas_vfs_mount base={.type=&base_type,.mountpoint="/"};
    const struct nas_vfs_mount receipt={0};
    const struct nas_vfs_mount nested_mount={.type=&base_type,
                                              .mountpoint="/proc/closed/nested"};
    uint64_t id=0,spare=0;
    struct nas_vfs_mount_view *view=NULL,*other=NULL;
    struct nas_vfs_path original={0},root={0},canonical={0},
                        alias={0},old_data={0},old_dir={0},fresh={0},
                        cover={0},scope_root={0},scope_source={0},
                        unrelated={0},peer={0},outside_cover={0},nested_cover={0};
    struct nas_fs_node node={0},source_node={0},alias_node={0},held={0};
    const uint8_t before=0x62,after=0x79;
    uint8_t readback=0;
    assert(nas_vfs_register_mount(&base)==0);
    assert(nas_vfs_mount_tmpfs("/proc","tmpfs",0755,false,6,20,false)==0);
    assert(nas_fs_lookup_path_in_view(NULL,NULL,NULL,"/proc",true,&root)==0);
    assert(nas_vfs_mkdir_child(&root,"closed",0755)==0);
    assert(nas_vfs_mkdir_child(&root,"outside",0755)==0);
    assert(nas_vfs_path_lookup_child(&root,"closed",&canonical)==0);
    assert(nas_vfs_mkdir_child(&canonical,"nested",0755)==0);
    assert(nas_vfs_create_child(&canonical,"data",0644)==0);
    assert(nas_vfs_path_lookup_child(&canonical,"data",&original)==0);
    assert(nas_vfs_path_node(&original,&source_node)==0 &&
           nas_vfs_write_at(&source_node,0,&before,1)==1);
    assert(nas_vfs_mount_view_capture(&view)==0 &&
           nas_vfs_mount_view_capture(&other)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc",true,&scope_root)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/closed",true,&scope_source)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&cover)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/proc/closed/nested",true,
                                      &nested_cover)==0);
    assert(nas_fs_lookup_path_in_view(other,NULL,NULL,"/child",true,&peer)==0);
    assert(nas_vfs_mount_view_alias_mutable_readonly_subtree(view,&scope_source,
           &peer,&receipt,&id)==-EXDEV && !id);
    assert(nas_vfs_mount_view_alias_mutable_readonly_subtree(view,&scope_source,
           &nested_cover,&receipt,&id)==-EOPNOTSUPP && !id);
    assert(nas_vfs_mount_view_alias_mutable_readonly_subtree(view,&scope_source,
           &cover,&receipt,&id)==0 && id);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&alias)==0 &&
           alias.mount_id==id);
    assert(nas_vfs_path_node(&alias,&alias_node)==0 &&
           nas_vfs_node_device(&alias_node)==nas_vfs_node_device(&source_node));
    struct nas_vfs_statfs fs={0};
    assert(nas_vfs_statfs(&alias_node,&fs)==0 && fs.effective_read_only);
    assert(nas_vfs_statfs(&source_node,&fs)==0 && !fs.effective_read_only);
    bool seen=false;
    for(unsigned i=0;;i++) {
        struct nas_vfs_mount_snapshot snap;
        if(nas_vfs_mount_view_snapshot(view,i,&snap))break;
        if(snap.mount_id!=id)continue;
        assert(!seen && snap.read_only && !snap.super_read_only &&
               !strcmp(snap.root,"/closed") && !strcmp(snap.target,"/child"));
        seen=true;
    }
    assert(seen);
    assert(nas_vfs_private_mount_remount_ro(view,&alias,false)==-EROFS);
    assert(nas_vfs_path_lookup_child(&alias,"data",&old_data)==0);
    assert(nas_vfs_path_node(&old_data,&held)==0 &&
           nas_vfs_nodes_same_backing_inode(&source_node,&held));
    assert(nas_vfs_read_at(&held,0,&readback,1)==1 && readback==before);
    assert(nas_vfs_write_at(&held,0,&after,1)==-EROFS);
    assert(nas_vfs_write_at(&source_node,0,&after,1)==1);
    assert(nas_vfs_read_at(&held,0,&readback,1)==1 && readback==after);
    assert(nas_vfs_path_lookup_child(&alias,"nested",&old_dir)==0);
    assert(nas_vfs_mount_view_hide_leaf(view,&scope_root)==-EBUSY);
    assert(nas_vfs_register_mount(&nested_mount)==-EBUSY);
    assert(nas_vfs_mount_private_tmpfs(view,&nested_cover,0755,false,1,3,&spare)
           ==-EBUSY && !spare);
    assert(nas_vfs_rename_child_with_intent(&root,"closed",&root,"blocked",0,false)==-EBUSY);
    assert(nas_vfs_rename_child_with_intent(&root,"outside",&root,"unrelated",0,false)==0);
    assert(nas_vfs_path_lookup_child(&root,"unrelated",&unrelated)==0);
    const struct nas_vfs_mount unrelated_mount={.type=&base_type,
                                                 .mountpoint="/proc/unrelated"};
    assert(nas_vfs_register_mount(&unrelated_mount)==0);
    assert(nas_vfs_unregister_mount(&unrelated_mount)==0);
    assert(nas_vfs_rename_child_with_intent(&canonical,"nested",&canonical,"moved",0,false)==0);
    assert(nas_vfs_path_parent(&old_dir,&alias,&fresh)==-ENOENT);
    assert(nas_vfs_path_lookup_child(&alias,"moved",&fresh)==0 &&
           fresh.dentry!=old_dir.dentry && nas_vfs_path_put(&fresh)==0);
    assert(nas_vfs_unlink_child(&canonical,"data",0)==0);
    assert(nas_vfs_path_lookup_child(&alias,"data",&fresh)==-ENOENT);
    assert(nas_vfs_create_child(&canonical,"data",0644)==0);
    assert(nas_vfs_path_lookup_child(&alias,"data",&fresh)==0 && fresh.dentry!=old_data.dentry);
    assert(nas_vfs_path_node(&fresh,&node)==0 &&
           !nas_vfs_nodes_same_backing_inode(&node,&held));
    assert(nas_vfs_read_at(&held,0,&readback,1)==1 && readback==after);
    assert(nas_fs_lookup_path_in_view(other,NULL,NULL,"/child",true,&outside_cover)==0 &&
           outside_cover.dentry==peer.dentry && nas_vfs_path_put(&outside_cover)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&receipt,id)==-EBUSY);
    assert(nas_vfs_path_put(&fresh)==0 && nas_vfs_path_put(&old_dir)==0 &&
           nas_vfs_path_put(&old_data)==0 && nas_vfs_path_put(&alias)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&receipt,id)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&fresh)==0 &&
           fresh.dentry==cover.dentry && nas_vfs_path_put(&fresh)==0);
    assert(nas_vfs_path_put(&nested_cover)==0 && nas_vfs_path_put(&unrelated)==0 &&
           nas_vfs_path_put(&peer)==0 && nas_vfs_path_put(&scope_source)==0 &&
           nas_vfs_path_put(&scope_root)==0 && nas_vfs_path_put(&cover)==0 &&
           nas_vfs_path_put(&original)==0 && nas_vfs_path_put(&canonical)==0 &&
           nas_vfs_path_put(&root)==0);
    nas_vfs_mount_view_put(view);
    nas_vfs_mount_view_put(other);
    assert(nas_vfs_umount_tmpfs("/proc")==0 && nas_vfs_unregister_mount(&base)==0 && !dentry_live);
    puts("VFS_LIVE_MUTABLE_READONLY_ALIAS_CONTRACT_PASS");
}
int main(void) {
    defaults_ready=true;
    attachment_writer_contract();
    backing_identity_contract();
    puts("VFS_BACKING_ATTACHMENT_HOLD_CONTRACT_PASS");
    nodev_contract();
    struct nas_vfs_type immutable=type;
    immutable.read_only=true;
    const struct nas_vfs_mount underlay={.type=&immutable,.mountpoint="/"};
    assert(nas_vfs_register_mount(&underlay)==0);

    struct nas_vfs_mount_view *a=NULL,*b=NULL,*c=NULL;
    struct nas_vfs_path blocked={0};
    uint64_t reject=9;
    assert(nas_vfs_register_mount(&nested_leaf)==0);
    assert(nas_vfs_mount_view_capture(&a)==0);
    assert(nas_fs_lookup_path_in_view(a,NULL,NULL,"/child",true,&blocked)==0);
    assert(nas_vfs_mount_private_tmpfs(a,&blocked,0700,false,1,2,&reject)==-EBUSY &&
           !reject);
    assert(nas_vfs_path_put(&blocked)==0);
    nas_vfs_mount_view_put(a);
    assert(nas_vfs_unregister_mount(&nested_leaf)==0);
    assert(nas_vfs_mount_view_capture(&a)==0);
    assert(nas_vfs_mount_view_capture(&b)==0);
    struct nas_vfs_path da={0},db={0},la={0},lb={0},lc={0},shared={0};
    assert(nas_fs_lookup_path_in_view(a,NULL,NULL,"/child",true,&da)==0);
    assert(nas_fs_lookup_path_in_view(b,NULL,NULL,"/child",true,&db)==0);
    uint64_t one=0,two=0;
    assert(nas_vfs_mount_private_tmpfs(a,&db,0700,false,4,7,&reject)==-EXDEV && !reject);
    assert(nas_vfs_mount_private_tmpfs_with_flags(a,&da,0700,false,4,7,8,&one)==-EINVAL && !one);
    assert(nas_vfs_mount_private_tmpfs_with_flags(a,&da,0700,false,4,7,
               NAS_VFS_MOUNT_NOSUID|NAS_VFS_MOUNT_NODEV,&one)==0 && one);
    assert(nas_vfs_mount_private_tmpfs(a,&da,0700,false,4,7,&reject)==-EEXIST && !reject);
    assert(nas_vfs_mount_private_tmpfs(b,&db,0755,true,3,5,&two)==0 && two!=one);
    assert(nas_fs_lookup_path_in_view(a,NULL,NULL,"/child",true,&la)==0);
    assert(nas_fs_lookup_path_in_view(b,NULL,NULL,"/child",true,&lb)==0);
    assert(la.mount_id==one && lb.mount_id==two);
    assert(!has_attachment(NULL,one) && !has_attachment(NULL,two));
    assert(has_attachment(a,one) && !has_attachment(a,two));
    assert(has_attachment(b,two) && !has_attachment(b,one));
    assert(nas_vfs_mount_view_capture(&c)==0);
    assert(nas_fs_lookup_path_in_view(c,NULL,NULL,"/child",true,&lc)==0);
    assert(nas_fs_lookup_path_at(NULL,NULL,"/child",true,&shared)==0);
    assert(lc.dentry==shared.dentry && shared.dentry==da.dentry);

    struct nas_fs_node na={0},nb={0};
    struct nas_vfs_statfs sa,sb;
    assert(nas_vfs_path_node(&la,&na)==0 && nas_vfs_path_node(&lb,&nb)==0);
    assert(na.inode!=nb.inode && nas_vfs_can_write(&na) && !nas_vfs_can_write(&nb));
    struct nas_vfs_path listing={0};
    struct nas_vfs_dirent entries[4]={0};
    assert(nas_vfs_path_root_in_view(a,&listing)==0);
    assert(nas_vfs_path_read_dir(&listing,0,entries,4)==3 &&
           entries[2].ino==na.ino);
    assert(nas_vfs_path_put(&listing)==0);
    assert(nas_vfs_path_root(&listing)==0);
    assert(nas_vfs_path_read_dir(&listing,0,entries,4)==3 && entries[2].ino==12);
    assert(nas_vfs_path_put(&listing)==0);
    assert(nas_vfs_path_read_dir(&la,0,entries,4)==2); /* real empty tmpfs */
    assert(nas_vfs_statfs(&na,&sa)==0 && nas_vfs_statfs(&nb,&sb)==0);
    assert(sa.blocks==4 && sb.blocks==3 && sa.files==7 && sb.files==5);
    assert(nas_vfs_mount_view_hide_leaf(a,&la)==-EBUSY);
    const struct nas_vfs_mount *token=NULL;
    assert(nas_vfs_mount_root_registration(&na,&token)==0);
    assert(nas_vfs_unregister_mount(token)==-ENOENT);
    assert(nas_vfs_umount_tmpfs("/child")==-EINVAL);
    assert(nas_vfs_shutdown_runtime_tmpfs()==0);
    struct nas_fs_node transient;
    /* memfd selection never falls back to an unrelated private mount. */
    assert(nas_vfs_create_anonymous_tmpfs(0600,&transient)==-ENODEV);

    const struct nas_vfs_open_options rw={
        .follow_final=true,.create=true,.access=2,.create_mode=0644
    };
    struct nas_open_file *file=&nas_open_files[2];
    assert(nas_vfs_open_path_in_view(a,NULL,NULL,"/no-global",&rw,
                                      &file->vnode,&file->vpath)==-EROFS);
    assert(nas_vfs_open_path_in_view(a,NULL,NULL,"/regular",&rw,
                                      &file->vnode,&file->vpath)==-EROFS);
    assert(nas_vfs_open_path_in_view(b,&lb,NULL,"no-write",&rw,
                                      &file->vnode,&file->vpath)==-EROFS);
    assert(nas_vfs_mkdir_child(&la,"nested",0700)==0);
    assert(nas_vfs_mkdir_child(&da,"no-shared-write",0700)==-EROFS);
    assert(nas_vfs_open_path_in_view(a,NULL,NULL,"/child/nested/data",&rw,
                                      &file->vnode,&file->vpath)==0);
    assert(file->vpath.view==a && file->vnode.mount_id==one);
    assert(nas_vfs_chown(&file->vnode,0,42)==0);
    assert(nas_vfs_chmod(&file->vnode,06755)==0);
    struct nas_fs_node metadata={0};
    assert(nas_vfs_getattr(&file->vnode,&metadata)==0 && (metadata.mode&07777U)==06755U);
    assert(metadata.uid==0 && metadata.gid==42);
    assert(nas_exec_effective_setid_mode(metadata.mount,metadata.mode)==0100755U);
#ifdef NAS_ENABLE_M253_NONROOT_DAC
    struct nas_credentials creds={.euid=1000,.egid=1001,.cap_initialized=true};
    assert(!nas_exec_stage_identity(&creds,metadata.mount,metadata.mode,
                                    metadata.uid,metadata.gid,false));
    assert(creds.euid==1000 && creds.suid==1000 && creds.fsuid==1000 &&
           creds.egid==1001 && creds.sgid==1001 && creds.fsgid==1001 &&
           !nas_cap_effective(&creds));
    /* Compare the genuine shared staging code without NOSUID. A separate
     * provider DAC gate still restricts which set-ID files can invoke it. */
    assert(nas_exec_stage_identity(&creds,nb.mount,metadata.mode,
                                   metadata.uid,metadata.gid,false));
    assert(creds.euid==0 && creds.suid==0 && creds.egid==42 &&
           nas_cap_effective(&creds)==NAS_CAP_SUPPORTED);
#endif

    const uint8_t value=0x76;
    uint8_t got=0;
    assert(nas_vfs_write_at(&file->vnode,0,&value,1)==1);
    assert(nas_vfs_read_at(&file->vnode,0,&got,1)==1 && got==value);
    struct nas_vfs_path should_miss={0};
    assert(nas_fs_lookup_path_in_view(b,NULL,NULL,"/child/nested",true,&should_miss)
           ==-ENOENT);
    assert(nas_fs_lookup_path_in_view(c,NULL,NULL,"/child/nested",true,&should_miss)
           ==-ENOENT);
    assert(nas_fs_lookup_path_at(NULL,NULL,"/child/nested",true,&should_miss)==-ENOENT);
    struct nas_vfs_open_options trunc=rw;
    trunc.create=false;
    trunc.truncate=true;
    struct nas_open_file reopened={0};
    permit_resize_invalidate=true;
    assert(nas_vfs_open_path_in_view(a,NULL,NULL,"/child/nested/data",&trunc,
                                  &reopened.vnode,&reopened.vpath)==0);
    permit_resize_invalidate=false;
    assert(nas_vfs_read_at(&file->vnode,0,&got,1)==0);
    assert(nas_vfs_path_put(&reopened.vpath)==0 &&
           nas_vfs_node_unpin(&reopened.vnode)==0);
    assert(nas_vfs_write_at(&file->vnode,0,&value,1)==1);
    assert(nas_vfs_statfs(&na,&sa)==0 && sa.free_files==4 && sa.free_blocks==3);
    struct nas_fd_table fds={0};
    struct nas_task task={.fds=&fds};
    fds.entries[3]=(struct nas_fd_entry){.kind=FD_ARCHIVE,.slot=2};
    file->refcount=1;
    file->vnode_pinned=true;
    file->status_flags=2;
    nas_current_task=&task;
    struct nas_mapped_file *mapping=NULL;
    assert(nas_fs_mmap_pin(3,true,&mapping)==0);
    nas_current_task=NULL;
    assert(nas_fs_mmap_writable(mapping));
    uint64_t mapped_page=0;
    assert(nas_fs_mmap_page(mapping,0,&mapped_page)==0 && nas_frame_refs(mapped_page)==2);
    assert(nas_fs_mmap_dirty(mapping)==0);
    pages[mapped_page/4096U-1][0]=0x3c;
    assert(nas_vfs_read_at(&file->vnode,0,&got,1)==1 && got==0x3c);
    assert(nas_vfs_path_put(&file->vpath)==0 && nas_vfs_node_unpin(&file->vnode)==0);
    *file=(struct nas_open_file){0};
    struct nas_vfs_path nested_cwd={0};
    assert(nas_fs_lookup_path_in_view(a,&la,NULL,"nested",true,&nested_cwd)==0);
    assert(nas_vfs_node_pin(&na)==0); /* independent inode / File owner */
    assert(nas_vfs_umount_private_tmpfs(one)==-EBUSY);
    assert(nas_vfs_path_put(&la)==0 && nas_vfs_path_put(&da)==0);
    nas_vfs_mount_view_put(a); /* registration independently retains it */
    assert(nas_vfs_umount_private_tmpfs(one)==-EBUSY);
    assert(nas_vfs_node_unpin(&na)==0);
    assert(nas_vfs_path_put(&nested_cwd)==0);
    assert(nas_vfs_umount_private_tmpfs(one)==-EBUSY); /* MAP_SHARED only */
    assert(nas_frame_put(mapped_page)); /* retire resident user's PTE */
    nas_fs_mmap_put(mapping);
    /* Inject the real destroy routine's invalid-root failure AFTER VFS
     * cleanup. Retrying must not touch an already-released view. */
    struct nas_tmp_file *owned_root=runtime_tmpfs[0].root;
    owned_root->is_mount_root=false;
    assert(nas_vfs_umount_private_tmpfs(one)==-EINVAL);
    assert(runtime_tmpfs[0].used && !runtime_tmpfs[0].view &&
           runtime_tmpfs[0].private_receipt==one);
    assert(nas_vfs_shutdown_runtime_tmpfs()==0);
    assert(nas_vfs_statfs(&na,&sa)==-ENODEV);
    owned_root->is_mount_root=true;
    assert(nas_vfs_umount_private_tmpfs(one)==0);
    assert(!nas_frame_refs(mapped_page)); /* populated tmpfs page reclaimed */
    assert(nas_vfs_umount_private_tmpfs(one)==-ENOENT);
    assert(nas_vfs_statfs(&na,&sa)==-ENODEV);
    assert(nas_vfs_statfs(&nb,&sb)==0 && sb.blocks==3);
    uint64_t fresh=0;
    struct nas_vfs_path fresh_root={0};
    assert(nas_vfs_mount_private_tmpfs(c,&lc,0700,false,4,7,&fresh)==0 &&
           fresh!=one && fresh!=two);
    assert(nas_fs_lookup_path_in_view(c,NULL,NULL,"/child",true,&fresh_root)==0);
    assert(fresh_root.mount==na.mount); /* same registry slot, new generation */
    assert(nas_vfs_statfs(&na,&sa)==-ESTALE);
    assert(nas_fs_lookup_path_in_view(c,&fresh_root,NULL,"nested",true,&should_miss)==-ENOENT);
    assert(nas_vfs_path_put(&fresh_root)==0);
    assert(nas_vfs_umount_private_tmpfs(fresh)==0);
    assert(nas_vfs_path_put(&lb)==0 && nas_vfs_path_put(&db)==0);
    nas_vfs_mount_view_put(b);
    assert(nas_vfs_umount_private_tmpfs(two)==0);
    assert(nas_vfs_path_put(&lc)==0 && nas_vfs_path_put(&shared)==0);
    nas_vfs_mount_view_put(c);
    assert(nas_vfs_unregister_mount(&underlay)==0);
    assert(!runtime_tmpfs[0].used && !runtime_tmpfs[1].used &&
           runtime_tmpfs[0].quota.used_inodes==0 &&
           runtime_tmpfs[1].quota.used_inodes==0);
    detached_mapping_contract();
    immutable_root_alias_contract();
    mutable_alias_edge_contract();
    live_mutable_readonly_alias_contract();
#ifdef NAS_ENABLE_M180_FS_USER_IRQ
    mutable_worker_underlay_contract(false);
    mutable_worker_underlay_contract(true);
    puts("VFS_PRIVATE_MUTABLE_WORKER_UNDERLAY_CONTRACT_PASS");
#endif
    puts("VFS_PRIVATE_TMPFS_CONTRACT_PASS");
    return 0;
}
