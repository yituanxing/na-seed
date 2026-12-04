/* Test the real runtime tmpfs detach path over a VFS lookup fixture.
 * Test mount registration tokens refer to independent provider ownership. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/fs/vfs_providers.c"

static unsigned chosen, unregistered, destroyed;
static bool descendant, busy;
static struct nas_tmp_file roots[3];
int nas_fs_lookup_node(const char *name,bool follow,
                       struct nas_fs_node *out,char canonical[256]) {
    assert(follow);
    if(strcmp(name,"/alias") && strcmp(name,"/same"))
        return -ENOENT;
    *out=(struct nas_fs_node){.is_dir=true,.ino=descendant?2:1};
    memcpy(canonical,"/same",6);
    return 0;
}
int nas_vfs_mount_root_registration(const struct nas_fs_node *node,
                                     const struct nas_vfs_mount **out) {
    if(node->ino!=1)return -EINVAL;
    *out=&runtime_tmpfs[chosen].mount;
    return 0;
}
int nas_vfs_unregister_mount(const struct nas_vfs_mount *token) {
    if(busy)return -EBUSY;
    for(unsigned i=0;i<3;i++)if(token==&runtime_tmpfs[i].mount) {
        ++unregistered;
        return 0;
    }
    return -EINVAL;
}
int tmp_destroy_mount_root(struct nas_tmp_file *root) {
    assert(root==&roots[0] || root==&roots[1] || root==&roots[2]);
    ++destroyed;
    return 0;
}
int main(void) {
    for(unsigned i=0;i<2;i++) {
        runtime_tmpfs[i].used=true;
        runtime_tmpfs[i].root=&roots[i];
        memcpy(runtime_tmpfs[i].target,"/same",6);
    }
    chosen=1;
    assert(nas_vfs_umount_tmpfs("/missing")==-ENOENT);
    descendant=true;
    assert(nas_vfs_umount_tmpfs("/same")==-EINVAL);
    descendant=false;
    busy=true;
    assert(nas_vfs_umount_tmpfs("/alias")==-EBUSY);
    assert(runtime_tmpfs[0].used && runtime_tmpfs[1].used);
    assert(!unregistered && !destroyed);
    busy=false;
    assert(nas_vfs_umount_tmpfs("/alias")==0);
    assert(runtime_tmpfs[0].used && !runtime_tmpfs[1].used);
    assert(unregistered==1 && destroyed==1);
    assert(nas_vfs_umount_tmpfs("/same")==-EINVAL);
    runtime_tmpfs[2].used=true;
    runtime_tmpfs[2].root=&roots[2];
    memcpy(runtime_tmpfs[2].target,"/same/sub",10);
    assert(nas_vfs_shutdown_runtime_tmpfs()==0);
    assert(unregistered==3 && destroyed==3);
    assert(!runtime_tmpfs[0].used && !runtime_tmpfs[2].used);
    puts("TMPFS_EXACT_DETACH_IDENTITY_CONTRACT_PASS");
}
