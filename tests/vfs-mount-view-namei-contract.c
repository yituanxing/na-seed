/* Exercise the real path walker, mount crossing, provider enumeration and
 * counted captured-view ownership with a small rootless provider fixture. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../kernel/fs/vfs.c"
#include "../kernel/fs/lookup.c"
#include "../kernel/fs/namespace_syscall.c"

static unsigned allocated,freed,erased;
static bool fail_alloc;
static bool permit_resize_invalidate;
static struct nas_vfs_dentry covered_parent;
struct nas_task *nas_current_task;
static struct nas_vfs_path magic_target;
static int magic_error;
struct nas_open_file nas_open_files[NAS_OPEN_FILE_LIMIT];
int nas_user_read_cstr(uint64_t addr,char *dst,uint64_t cap) {
    if(!addr)return -EFAULT;
    const char *user=(const char *)(uintptr_t)addr;
    if(strlen(user)>=cap)return -ENAMETOOLONG;
    memcpy(dst,user,strlen(user)+1);
    return 0;
}
void nas_print(const char *msg) { (void)msg; abort(); }
void nas_arch_halt(void) { abort(); }
static int root(const struct nas_vfs_mount *mount,struct nas_fs_node *out) {
    assert(mount && out);
    *out=(struct nas_fs_node){.ino=1,.is_dir=true,.mode=0040755};
    return 0;
}
static int child_lookup(const struct nas_fs_node *node,const char *leaf,
                        struct nas_fs_node *out) {
    assert(node && leaf && out);
    uint64_t dir=0;
    if(node->ino==1 && !strcmp(leaf,"proc"))dir=31;
    if(node->ino==31 && !strcmp(leaf,"self"))dir=32;
    if(node->ino==32 && !strcmp(leaf,"fd"))dir=33;
    if(dir) {
        *out=(struct nas_fs_node){.ino=dir,.is_dir=true,.mode=0040755};
        return 0;
    }
    if(node->ino==33 && !strcmp(leaf,"7")) {
        *out=(struct nas_fs_node){.ino=22,.is_symlink=true,.mode=0120777};
        return 0;
    }
    if(!strcmp(leaf,"jump") || !strcmp(leaf,"magic")) {
        *out=(struct nas_fs_node){.ino=!strcmp(leaf,"jump")?21:22,
            .is_symlink=true,.mode=0120777};
        return 0;
    }
    if(!strcmp(leaf,"regular")) {
        *out=(struct nas_fs_node){.ino=23,.mode=0100644,.size=1};
        return 0;
    }
    if(!strcmp(leaf,"fifo")) {
        *out=(struct nas_fs_node){.ino=24,.mode=0010644};
        return 0;
    }
    if(strcmp(leaf,"child"))return -ENOENT;
    *out=(struct nas_fs_node){.ino=12,.is_dir=true,.mode=0040755};
    return 0;
}
static int children(const struct nas_fs_node *node,uint64_t cursor,
                    struct nas_vfs_dirent *entries,unsigned maximum) {
    assert(node && entries);
    static const char *const names[]={".","..","child"};
    unsigned out=0;
    while(cursor<3 && out<maximum) {
        entries[out]=(struct nas_vfs_dirent){.ino=cursor==2?12:1,.dtype=4,
            .name_len=(uint8_t)strlen(names[cursor])};
        memcpy(entries[out].name,names[cursor],strlen(names[cursor])+1);
        ++out;++cursor;
    }
    return (int)out;
}
static int read_jump(const struct nas_fs_node *node,char target[256]) {
    assert(node->ino==21);
    memcpy(target,"/later",7);
    return 6;
}
static int follow_jump(const struct nas_fs_node *node,struct nas_vfs_path *out) {
    if(node->ino!=22)return -EOPNOTSUPP;
    if(magic_error)return magic_error;
    return nas_vfs_path_get(&magic_target,out);
}
static int64_t read_regular(const struct nas_fs_node *node,uint64_t offset,
                             uint8_t *dst,uint64_t length) {
    assert(node && node->ino==23);
    if(offset || !length)return 0;
    *dst=0x5a;
    return 1;
}
static const struct nas_vfs_type type={.name="fixture",.linux_fstype="testfs",
    .root=root,.lookup_child=child_lookup,.read_dir=children,.read_at=read_regular,
    .readlink=read_jump,.follow_magic=follow_jump};
static const struct nas_vfs_mount alpha={.type=&type,.mountpoint="/a"};
static const struct nas_vfs_mount bravo={.type=&type,.mountpoint="/b"};
static const struct nas_vfs_mount child={.type=&type,.mountpoint="/a/child"};
static const struct nas_vfs_mount later={.type=&type,.mountpoint="/later"};
static const struct nas_vfs_mount rootfs={.type=&type,.mountpoint="/"};
static const struct nas_vfs_mount visible_leaf={
    .type=&type,.mountpoint="/child"
};
static const struct nas_vfs_mount nested_leaf={
    .type=&type,.mountpoint="/child/child"
};

void nas_vfs_register_default_mounts(void) {assert(0);}
int nas_vfs_register_pseudo_mounts(void) {assert(0);return -EIO;}
void *nas_heap_alloc(size_t length) {
    if(fail_alloc)return NULL;
    void *ptr=malloc(length);
    if(ptr)++allocated;
    return ptr;
}
void *nas_heap_calloc(size_t count,size_t size) {
    if(fail_alloc)return NULL;
    void *ptr=calloc(count,size);
    if(ptr)++allocated;
    return ptr;
}
bool nas_heap_free(void *ptr) {assert(ptr);free(ptr);++freed;return true;}
void nas_inotify_erase_mount(const void *mnt,uint64_t id) {
    assert(mnt && id);
    ++erased;
}
void nas_inotify_emit_node(const struct nas_fs_node *node,uint32_t mask) {
    assert(node && mask);
}
#ifndef NAS_VFS_FIXTURE_CUSTOM_CHILD_INOTIFY
void nas_inotify_emit_child(const struct nas_fs_node *parent,const char *name,
                             uint32_t mask,uint32_t cookie,bool is_directory) {
    (void)cookie;
    (void)is_directory;
    assert(parent && name && mask);
}
#endif
void nas_vm_invalidate_file(const struct nas_fs_node *node,uint64_t new_size) {
    (void)node;
    (void)new_size;
    assert(permit_resize_invalidate); /* inherited views never truncate */
}
static struct mount_slot *fixture(unsigned index,uint64_t id,
                                 const struct nas_vfs_mount *registration) {
    struct mount_slot *slot=mount_slot_at(index);
    assert(!slot->used);
    *slot=(struct mount_slot){.used=true,.registration=registration,
                             .superblock=*registration,.device_id=id};
    memcpy(slot->path,registration->mountpoint,strlen(registration->mountpoint)+1);
    memcpy(slot->source_label,"fixture-source",15);
    return slot;
}

static bool has_attachment(const struct nas_vfs_mount_view *view,uint64_t id) {
    struct nas_vfs_mount_snapshot entry;
    for(unsigned i=0;!nas_vfs_mount_view_snapshot(view,i,&entry);i++)
        if(entry.mount_id==id)return true;
    return false;
}
static void test_scoped_visibility(void) {
    /* The original fixture supplied the bootstrap slots; these are new
     * registrations through the real attachment transaction and anchors. */
    unsigned retained=allocated-freed;
    next_device_id=16;
    assert(nas_vfs_register_mount(&visible_leaf)==0);
    assert(nas_vfs_register_mount(&nested_leaf)==0);
    struct nas_vfs_mount_view *edit=NULL,*peer=NULL;
    assert(nas_vfs_mount_view_capture(&edit)==0);
    assert(nas_vfs_mount_view_capture(&peer)==0);
    struct nas_vfs_path mounted={0}, nested={0}, root={0};
    assert(nas_fs_lookup_path_in_view(edit,NULL,NULL,"/",true,&root)==0);
    assert(nas_vfs_mount_view_hide_leaf(edit,&root)==-EBUSY);
    assert(nas_fs_lookup_path_in_view(edit,NULL,NULL,"/child",true,&mounted)==0);
    assert(nas_fs_lookup_path_in_view(edit,NULL,NULL,"/child/child",true,&nested)==0);
    assert(nas_vfs_mount_view_hide_leaf(edit,&mounted)==-EBUSY);
    uint64_t nested_id=nested.mount_id;
    assert(nas_vfs_mount_view_hide_leaf(edit,&nested)==0);
    assert(nas_vfs_path_put(&nested)==0);
    assert(!has_attachment(edit,nested_id) && has_attachment(peer,nested_id) &&
           has_attachment(NULL,nested_id));

    struct nas_vfs_path peer_root={0},live={0},underlay={0},ascended={0};
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/child",true,&peer_root)==0);
    assert(nas_vfs_mount_view_hide_leaf(edit,&peer_root)==-EXDEV);
    assert(nas_vfs_mount_view_hide_leaf(NULL,&mounted)==-EINVAL);
    uint64_t mounted_id=mounted.mount_id;
    const struct nas_vfs_open_options rd={.follow_final=true};
    struct nas_open_file file={0};
    assert(nas_vfs_open_path_in_view(edit,&mounted,NULL,"regular",&rd,
                                     &file.vnode,&file.vpath)==0);
    assert(nas_vfs_mount_view_hide_leaf(edit,&file.vpath)==-EINVAL);
    assert(has_attachment(edit,mounted_id) && has_attachment(peer,mounted_id) &&
           has_attachment(NULL,mounted_id));
    assert(nas_vfs_mount_view_hide_leaf(edit,&mounted)==0);
    assert(nas_vfs_mount_view_hide_leaf(edit,&mounted)==-ENOENT);
    assert(!has_attachment(edit,mounted_id) && has_attachment(peer,mounted_id) &&
           has_attachment(NULL,mounted_id));
    assert(nas_fs_lookup_path_in_view(edit,NULL,NULL,"/child",true,&underlay)==0);
    assert(underlay.mount_id==root.mount_id && underlay.dentry->node.ino==12);
    assert(nas_fs_lookup_path_at(NULL,NULL,"/child",true,&live)==0);
    assert(live.mount_id==mounted_id && live.dentry==peer_root.dentry);
    struct nas_vfs_dirent entries[4]={0};
    assert(nas_vfs_path_read_dir(&root,0,entries,4)==3 && entries[2].ino==12);
    struct nas_vfs_path peer_parent={0};
    assert(nas_vfs_path_parent(&peer_root,NULL,&peer_parent)==0);
    assert(nas_vfs_path_read_dir(&peer_parent,0,entries,4)==3 && entries[2].ino==1);
    assert(nas_vfs_path_parent(&mounted,NULL,&ascended)==0 &&
           ascended.dentry==root.dentry && ascended.view==edit);
    uint8_t byte=0;
    assert(nas_vfs_read_at(&file.vnode,0,&byte,1)==1 && byte==0x5a);
    assert(nas_vfs_path_put(&live)==0 && nas_vfs_path_put(&underlay)==0);
    assert(nas_vfs_path_put(&peer_root)==0 && nas_vfs_path_put(&peer_parent)==0);
    nas_vfs_mount_view_put(peer);
    assert(nas_vfs_path_put(&root)==0 && nas_vfs_path_put(&ascended)==0 &&
           nas_vfs_path_put(&mounted)==0);
    nas_vfs_mount_view_put(edit);
    assert(nas_vfs_unregister_mount(&nested_leaf)==0);
    assert(nas_vfs_unregister_mount(&visible_leaf)==-EBUSY);
    const struct nas_fs_node old=file.vnode;
    assert(nas_vfs_path_put(&file.vpath)==0 && nas_vfs_node_unpin(&file.vnode)==0);
    assert(nas_vfs_unregister_mount(&visible_leaf)==0);
    assert(nas_vfs_read_at(&old,0,&byte,1)==-ENODEV);
    assert(nas_vfs_register_mount(&visible_leaf)==0);
    assert(nas_vfs_read_at(&old,0,&byte,1)==-ESTALE);
    assert(nas_vfs_unregister_mount(&visible_leaf)==0);
    assert(nas_fs_lookup_path_at(NULL,NULL,"/child",true,&live)==0);
    assert(live.dentry->node.ino==12 && nas_vfs_path_put(&live)==0);
    assert(allocated-freed==retained);
}

static void test_mount_target_identity(void) {
    const uint64_t pointer=(uintptr_t)"/proc/self/fd/7";
    unsigned retained=allocated-freed;
    assert(!nas_vfs_register_mount(&visible_leaf));
    struct nas_vfs_mount_view *view=NULL,*peer=NULL;
    assert(!nas_vfs_mount_view_capture(&view));
    assert(!nas_vfs_mount_view_capture(&peer));
    static struct nas_task task;
    task.mount_view=view;
    nas_current_task=&task;
    struct nas_vfs_path exact={0};
    assert(!nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&magic_target));
    unsigned refs=view->refs;
    assert(!nas_fs_mount_target_in_view(pointer,view,&exact));
    assert(exact.dentry==magic_target.dentry && exact.view==view && view->refs==refs+1);
    assert(!nas_vfs_path_put(&exact) && view->refs==refs);
    assert(nas_fs_mount_target_in_view(pointer,peer,&exact)==-EXDEV && !exact.dentry);
    task.credentials.euid=1;
    assert(nas_fs_mount_target_in_view(pointer,view,&exact)==-EPERM && !exact.dentry);
    task.credentials.euid=0;
    assert(nas_fs_mount_target_in_view(0,view,&exact)==-EFAULT && !exact.dentry);
    magic_error=-EACCES;
    assert(nas_fs_mount_target_in_view(pointer,view,&exact)==-EACCES && !exact.dentry);
    magic_error=0;
    assert(!nas_vfs_mount_view_hide_leaf(view,&magic_target));
    /* Hidden attachment still pins a valid Dentry. Its now-visible,
     * same-spelled underlay must NOT become the mount target. */
    assert(nas_fs_mount_target_in_view(pointer,view,&exact)==-ESTALE && !exact.dentry);
    assert(view->refs==refs && !nas_vfs_path_put(&magic_target));
    assert(!nas_fs_lookup_path_in_view(peer,NULL,NULL,"/child",true,&magic_target));
    assert(nas_fs_mount_target_in_view(pointer,view,&exact)==-EXDEV && !exact.dentry);
    assert(!nas_vfs_path_put(&magic_target));
    assert(!nas_fs_lookup_path_in_view(view,NULL,NULL,"/jump",false,&magic_target));
    assert(nas_fs_mount_target_in_view(pointer,view,&exact)==-ENOTDIR && !exact.dentry);
    assert(!nas_vfs_path_put(&magic_target));
    assert(!nas_fs_lookup_path_in_view(view,NULL,NULL,"/child",true,&magic_target));
    dentry_detach(magic_target.dentry);
    assert(nas_fs_mount_target_in_view(pointer,view,&exact)==-ENOENT && !exact.dentry);
    assert(!nas_vfs_path_put(&magic_target));
    assert(view->refs==1 && peer->refs==1);
    nas_current_task=NULL;
    task.mount_view=NULL;
    nas_vfs_mount_view_put(view);
    nas_vfs_mount_view_put(peer);
    assert(!nas_vfs_unregister_mount(&visible_leaf));
    assert(allocated-freed==retained);
}

int main(void) {
    defaults_ready=true;
    struct mount_slot *a=fixture(0,8,&alpha),*b=fixture(3,9,&bravo);
    struct nas_vfs_mount_view *one=NULL,*two=NULL;
    assert(nas_vfs_mount_view_capture(&one)==0);
    assert(one->refs==1 && a->view_refs==1 && b->view_refs==1);
    struct nas_vfs_path p={0}, q={0}, forked={0}, other={0};

    assert(nas_fs_lookup_path_in_view(one,NULL,NULL,"/",true,&p)==-ENOENT);
    assert(nas_fs_lookup_path_in_view(one,NULL,NULL,"/a",true,&p)==0);
    assert(p.view==one && p.mount_id==8 && one->refs==2);
    assert(nas_vfs_path_get(&p,&forked)==0 && one->refs==3);
    assert(nas_vfs_path_get(&p,&p)==-EINVAL && one->refs==3);
    ++p.mount_id;
    assert(nas_vfs_path_get(&p,&other)==-ESTALE && !other.dentry);
    --p.mount_id;
    one->refs=UINT32_MAX;
    unsigned prior_refs=p.dentry->refs;
    assert(nas_vfs_path_get(&p,&other)==-EMFILE && !other.dentry);
    assert(p.dentry->refs==prior_refs);
    one->refs=3;

    struct mount_slot *c=fixture(5,10,&child);
    covered_parent.node=p.dentry->node;
    c->parent_path.dentry=&covered_parent;
    c->covered_path.dentry=&covered_parent; /* provider has 'child' */
    memcpy(c->covered_name,"child",6);
    a->child_refs=1;
    fixture(2,11,&later);
    assert(nas_vfs_mount_view_capture(&two)==0);
    assert(nas_fs_lookup_path_in_view(one,NULL,NULL,"/later",true,&q)==-ENOENT);
    assert(nas_fs_lookup_path_in_view(two,NULL,NULL,"/later",true,&q)==0);
    assert(q.mount_id==11 && q.view==two);
    assert(nas_vfs_path_get(&q,&magic_target)==0);
    assert(nas_fs_lookup_path_in_view(one,NULL,NULL,"/a/jump",true,&other)==-ENOENT);
    assert(nas_fs_lookup_path_in_view(one,NULL,NULL,"/a/magic",true,&other)==-EXDEV);
    assert(nas_fs_lookup_path_in_view(two,NULL,NULL,"/a/jump",true,&other)==0);
    assert(other.mount_id==11 && other.view==two);
    assert(nas_vfs_path_put(&other)==0);
    assert(nas_fs_lookup_path_in_view(two,NULL,NULL,"/a/magic",true,&other)==0);
    assert(other.mount_id==11 && other.view==two);
    assert(nas_vfs_path_put(&other)==0 && nas_vfs_path_put(&magic_target)==0);
    assert(nas_fs_lookup_path_in_view(one,&q,NULL,"child",true,&other)==-EXDEV);
    assert(nas_fs_lookup_path_in_view(NULL,NULL,&p,"/",true,&other)==-EXDEV);
    assert(nas_vfs_path_put(&q)==0);

    struct nas_vfs_dirent rows[4]={0};
    assert(nas_vfs_path_read_dir(&p,0,rows,4)==3 && rows[2].ino==12);
    assert(nas_fs_lookup_path_in_view(two,NULL,NULL,"/a",true,&q)==0);
    assert(nas_vfs_path_read_dir(&q,0,rows,4)==3 && rows[2].ino==1);
    assert(nas_fs_lookup_path_in_view(two,&q,NULL,"child",true,&other)==0);
    assert(other.mount_id==10 && other.view==two);
    /* A shared Dentry is not proof that two Paths are in one view. */
    assert(q.dentry==p.dentry  && !nas_vfs_path_beneath(&q,&p));
    struct nas_vfs_path ascent={0};
    assert(nas_vfs_path_parent(&other,&p,&ascent)==-EXDEV && !ascent.dentry);
    assert(nas_vfs_path_parent(&other,&q,&ascent)==0 &&
           ascent.view==two && ascent.dentry==q.dentry);
    assert(nas_vfs_path_put(&other)==0);
    assert(nas_vfs_path_put(&ascent)==0);
    assert(nas_vfs_path_put(&q)==0);
    nas_vfs_mount_view_put(two);

    fixture(7,13,&rootfs);
    assert(nas_fs_lookup_path_in_view(one,NULL,NULL,"/",true,&q)==-ENOENT);
    assert(nas_fs_lookup_path_at(NULL,NULL,"/",true,&q)==0 && !q.view);
    assert(q.mount_id==13 && nas_vfs_path_put(&q)==0);

    /* Actual read-only open transfers independent inode and Path owners.
     * A File can pin the whole selected topology even after all other
     * anchors and the external view owner disappear. */
    const struct nas_vfs_open_options rd={.follow_final=true};
    struct nas_open_file dir={0}, regular={0};
    unsigned file_prior=a->open_refs;
    unsigned view_prior=one->refs;
    assert(nas_vfs_open_path_in_view(one,NULL,NULL,"/a",&rd,&dir.vnode,NULL)
           ==-EINVAL);
    struct nas_vfs_open_options denied=rd;
    denied.create=true;
    assert(nas_vfs_open_path_in_view(one,&p,NULL,"missing",&denied,
                                     &dir.vnode,&dir.vpath)==-EROFS);
    denied=rd; denied.truncate=true;
    assert(nas_vfs_open_path_in_view(one,&p,NULL,"regular",&denied,
                                     &dir.vnode,&dir.vpath)==-EROFS);
    denied=rd; denied.access=1;
    assert(nas_vfs_open_path_in_view(one,&p,NULL,"regular",&denied,
                                     &dir.vnode,&dir.vpath)==-EROFS);
    assert(nas_vfs_open_path_in_view(one,&p,NULL,"fifo",&rd,
                                     &dir.vnode,&dir.vpath)==-EOPNOTSUPP);
    assert(!dir.vnode.mount && !dir.vpath.dentry && a->open_refs==file_prior &&
           one->refs==view_prior);
    assert(nas_vfs_open_path_in_view(one,NULL,NULL,"/a",&rd,
                                     &dir.vnode,&dir.vpath)==0);
    assert(dir.vnode.is_dir && dir.vnode.mount_id==8 && dir.vpath.view==one &&
           a->open_refs==file_prior+1 && one->refs==view_prior+1);
    assert(nas_vfs_open_path_in_view(one,&dir.vpath,NULL,"regular",&rd,
                                     &regular.vnode,&regular.vpath)==0);
    assert(regular.vnode.ino==23 && regular.vpath.view==one);
    uint8_t byte=0;
    assert(nas_vfs_read_at(&regular.vnode,0,&byte,1)==1 && byte==0x5a);
    assert(nas_vfs_path_put(&regular.vpath)==0 &&
           nas_vfs_node_unpin(&regular.vnode)==0);

    nas_vfs_mount_view_put(one); /* retained by already-open File too */
    assert(nas_vfs_unregister_mount(&bravo)==-EBUSY && !erased);
    assert(nas_fs_lookup_path_in_view(p.view,&p,NULL,"child",true,&q)==0);
    assert(q.mount_id==8 && q.view==p.view);
    assert(nas_vfs_path_put(&q)==0);
    assert(nas_vfs_path_put(&p)==0);
    assert(nas_vfs_unregister_mount(&bravo)==-EBUSY);
    assert(nas_vfs_path_put(&forked)==0);
    assert(nas_vfs_unregister_mount(&bravo)==-EBUSY && !erased);
    assert(nas_vfs_path_read_dir(&dir.vpath,0,rows,4)==3 && rows[2].ino==12);
    assert(nas_fs_lookup_path_at(&dir.vpath,NULL,"child",true,&q)==-EXDEV);
    struct nas_vfs_path cwd={0};
    assert(nas_vfs_path_get(&dir.vpath,&cwd)==0);
    assert(nas_vfs_path_put(&dir.vpath)==0 &&
           nas_vfs_node_unpin(&dir.vnode)==0);
    assert(nas_vfs_unregister_mount(&bravo)==-EBUSY && !erased);
    assert(nas_fs_lookup_path_in_view(cwd.view,&cwd,NULL,"child",true,&q)==0);
    assert(q.mount_id==8 && q.view==cwd.view);
    assert(nas_vfs_path_put(&q)==0 && nas_vfs_path_put(&cwd)==0);
    assert(nas_vfs_unregister_mount(&bravo)==0 && erased==1);
    test_scoped_visibility();
    test_mount_target_identity();
    puts("VFS_MOUNT_VIEW_NAMEI_CONTRACT_PASS");
    return 0;
}
