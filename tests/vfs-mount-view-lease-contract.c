/* Exercises real VFS membership, pin lifetime, and unregistration over the
 * same address-stable mount slots used by the providers. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../kernel/fs/vfs.c"

static unsigned allocated,freed,erased;
static bool fail_alloc;
static struct nas_vfs_dentry covered_parent;
struct nas_task *nas_current_task;
static int root(const struct nas_vfs_mount *mount,struct nas_fs_node *out) {
    assert(mount && out);
    *out=(struct nas_fs_node){.ino=1,.is_dir=true,.mode=0040755};
    return 0;
}
static int child_lookup(const struct nas_fs_node *node,const char *leaf,
                        struct nas_fs_node *out) {
    assert(node && leaf && out);
    if(strcmp(leaf,"child"))return -ENOENT;
    *out=(struct nas_fs_node){.ino=12,.is_dir=true,.mode=0040755};
    return 0;
}
static const struct nas_vfs_type type={.name="fixture",.linux_fstype="testfs",
    .root=root,.lookup_child=child_lookup};
static const struct nas_vfs_mount alpha={.type=&type,.mountpoint="/a"};
static const struct nas_vfs_mount bravo={.type=&type,.mountpoint="/b"};
static const struct nas_vfs_mount child={.type=&type,.mountpoint="/a/child"};
static const struct nas_vfs_mount later={.type=&type,.mountpoint="/later"};
static const struct nas_vfs_mount reuse={.type=&type,.mountpoint="/a"};

void nas_vfs_register_default_mounts(void) {assert(0);}
void *nas_heap_alloc(size_t length) {
    if(fail_alloc)return NULL;
    void *ptr=malloc(length);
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
static void check(const struct nas_vfs_mount_view *v,unsigned i,
                  uint64_t id,uint64_t parent,const char *target,bool ro) {
    struct nas_vfs_mount_snapshot line;
    assert(nas_vfs_mount_view_snapshot(v,i,&line)==0);
    assert(line.device==id && line.mount_id==id && line.parent_id==parent);
    assert(!strcmp(line.target,target) && !strcmp(line.fstype,"testfs"));
    assert(!strcmp(line.source,"fixture-source"));
    assert(line.read_only==ro && line.super_read_only==ro);
}
int main(void) {
    defaults_ready=true;
    struct mount_slot *a=fixture(0,8,&alpha),*b=fixture(3,9,&bravo);
    struct mount_slot *c=fixture(5,10,&child);
    covered_parent.node=(struct nas_fs_node){.mount=&a->superblock,.mount_id=8,
        .filesystem=&type,.ino=1,.is_dir=true};
    memcpy(c->covered_name,"child",6);
    c->parent_path.dentry=&covered_parent;
    a->child_refs=1;
    struct nas_vfs_mount_view *one=NULL,*two=NULL;
    struct nas_vfs_mount_snapshot line;
    assert(nas_vfs_mount_view_capture(NULL)==-EINVAL);
    fail_alloc=true;
    assert(nas_vfs_mount_view_capture(&one)==-ENOMEM && !one);
    assert(a->view_refs==0 && b->view_refs==0 && c->view_refs==0);
    fail_alloc=false;
    c->view_refs=UINT32_MAX;
    assert(nas_vfs_mount_view_capture(&one)==-EMFILE && !one);
    assert(a->view_refs==0 && b->view_refs==0 && c->view_refs==UINT32_MAX);
    c->view_refs=0;
    covered_parent.node.mount_id=0xdead;
    assert(nas_vfs_mount_view_capture(&one)==-ESTALE && !one);
    assert(a->view_refs==0 && b->view_refs==0 && c->view_refs==0);
    covered_parent.node.mount_id=8;

    assert(nas_vfs_mount_view_capture(&one)==0 && one);
    assert(a->view_refs==1 && b->view_refs==1 && c->view_refs==1);
    assert(nas_vfs_mount_view_get(one)==0 && b->view_refs==1);
    assert(nas_vfs_mount_view_get(NULL)==-EINVAL);
    check(one,0,8,8,"/a",false);
    check(one,1,9,9,"/b",false);
    check(one,2,10,8,"/a/child",false);
    assert(nas_vfs_mount_view_snapshot(one,3,&line)==-ENOENT);
    assert(nas_vfs_mount_view_snapshot(one,1,NULL)==-EINVAL);
    assert(nas_vfs_unregister_mount(&bravo)==-EBUSY && !erased);

    struct mount_slot *d=fixture(2,11,&later);
    assert(nas_vfs_mount_view_capture(&two)==0 && two);
    assert(a->view_refs==2 && b->view_refs==2 && c->view_refs==2 && d->view_refs==1);
    check(two,1,11,11,"/later",false);
    check(NULL,1,11,11,"/later",false);
    check(one,1,9,9,"/b",false);
    struct nas_fs_node found;
    assert(nas_vfs_mount_view_lookup_root(one,&found)==-ENOENT);
    assert(nas_vfs_mount_view_lookup_root(two,&found)==-ENOENT);
    assert(nas_vfs_mount_view_lookup_step(one,NULL,"/later","later",&found)==-ENOENT);
    assert(nas_vfs_mount_view_lookup_step(two,NULL,"/later","later",&found)==0);
    assert(found.mount_id==11 && found.mount==&d->superblock);
    assert(nas_vfs_mount_view_lookup_step(one,NULL,"/a","a",&found)==0);
    struct nas_fs_node parent=found;
    assert(nas_vfs_mount_view_lookup_step(one,&parent,"/a/child","child",&found)==0);
    assert(found.mount_id==10 && found.ino==1);
    parent.ino=99; /* same mount, different parent: do not cross the mount */
    assert(nas_vfs_mount_view_lookup_step(one,&parent,"/a/child","child",&found)==0);
    assert(found.mount_id==8 && found.ino==12);
    b->superblock.read_only=true;
    check(one,1,9,9,"/b",true);
    check(two,2,9,9,"/b",true);
    assert(nas_vfs_mount_snapshot(1,&line)==0 && line.mount_id==11);

    nas_vfs_mount_view_put(one); /* drops only the shared handle owner */
    assert(b->view_refs==2 && d->view_refs==1);
    nas_vfs_mount_view_put(two); /* later registration no longer pinned */
    assert(b->view_refs==1 && d->view_refs==0);
    assert(nas_vfs_unregister_mount(&bravo)==-EBUSY && !erased);
    assert(nas_vfs_unregister_mount(&later)==0 && erased==1);
    nas_vfs_mount_view_put(one);
    assert(nas_vfs_unregister_mount(&bravo)==0 && erased==2);
    assert(!b->used);
    fixture(3,12,&reuse);
    check(NULL,1,12,12,"/a",false);
    assert(allocated==freed && allocated==4);
    puts("VFS_MOUNT_VIEW_LEASE_CONTRACT_PASS");
}
