/* Exercise the real path walker, mount crossing, provider enumeration and
 * counted captured-view ownership with a small rootless provider fixture. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../kernel/fs/vfs.c"
#include "../kernel/fs/lookup.c"

static unsigned allocated,freed,erased;
static bool fail_alloc;
static struct nas_vfs_dentry covered_parent;
struct nas_task *nas_current_task;
static struct nas_vfs_path magic_target;
static int root(const struct nas_vfs_mount *mount,struct nas_fs_node *out) {
    assert(mount && out);
    *out=(struct nas_fs_node){.ino=1,.is_dir=true,.mode=0040755};
    return 0;
}
static int child_lookup(const struct nas_fs_node *node,const char *leaf,
                        struct nas_fs_node *out) {
    assert(node && leaf && out);
    if(!strcmp(leaf,"jump") || !strcmp(leaf,"magic")) {
        *out=(struct nas_fs_node){.ino=!strcmp(leaf,"jump")?21:22,
            .is_symlink=true,.mode=0120777};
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
    return nas_vfs_path_get(&magic_target,out);
}
static const struct nas_vfs_type type={.name="fixture",.linux_fstype="testfs",
    .root=root,.lookup_child=child_lookup,.read_dir=children,
    .readlink=read_jump,.follow_magic=follow_jump};
static const struct nas_vfs_mount alpha={.type=&type,.mountpoint="/a"};
static const struct nas_vfs_mount bravo={.type=&type,.mountpoint="/b"};
static const struct nas_vfs_mount child={.type=&type,.mountpoint="/a/child"};
static const struct nas_vfs_mount later={.type=&type,.mountpoint="/later"};
static const struct nas_vfs_mount rootfs={.type=&type,.mountpoint="/"};

void nas_vfs_register_default_mounts(void) {assert(0);}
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

    nas_vfs_mount_view_put(one); /* both Paths still own it */
    assert(nas_vfs_unregister_mount(&bravo)==-EBUSY && !erased);
    assert(nas_fs_lookup_path_in_view(p.view,&p,NULL,"child",true,&q)==0);
    assert(q.mount_id==8 && q.view==p.view);
    assert(nas_vfs_path_put(&q)==0);
    assert(nas_vfs_path_put(&p)==0);
    assert(nas_vfs_unregister_mount(&bravo)==-EBUSY);
    assert(nas_vfs_path_put(&forked)==0);
    assert(nas_vfs_unregister_mount(&bravo)==0 && erased==1);
    puts("VFS_MOUNT_VIEW_NAMEI_CONTRACT_PASS");
    return 0;
}
