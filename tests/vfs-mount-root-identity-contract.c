/* Exercise the actual VFS root-token resolver on two live mount incarnations. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/fs/vfs.c"

static unsigned root_load[2];
static unsigned backing[2];
static int fixture_root(const struct nas_vfs_mount *mnt,struct nas_fs_node *out) {
    const unsigned index=mnt==&bootstrap_mounts[1].superblock;
    assert(mnt==&bootstrap_mounts[index].superblock);
    ++root_load[index];
    *out=(struct nas_fs_node){.is_dir=true,.ino=1,.inode=&backing[index]};
    return 0;
}
void nas_vfs_register_default_mounts(void) {
    /* Marked ready before the fixture publishes its explicit two slots. */
    assert(0 && "unexpected default mount registration");
}
static const struct nas_vfs_type fixture_fs={
    .name="fixture",.root=fixture_root,
};
static const struct nas_vfs_mount tokens[2]={
    {.type=&fixture_fs,.mountpoint="/same"},
    {.type=&fixture_fs,.mountpoint="/same"},
};
static struct nas_fs_node live_root(unsigned index,uint64_t id) {
    struct mount_slot *slot=&bootstrap_mounts[index];
    *slot=(struct mount_slot){.used=true,.registration=&tokens[index],
        .superblock=tokens[index],.device_id=id};
    return (struct nas_fs_node){.is_dir=true,.ino=1,.mount=&slot->superblock,
        .mount_id=id,.filesystem=&fixture_fs,.inode=&backing[index]};
}
int main(void) {
    defaults_ready=true;
    struct nas_fs_node a=live_root(0,8),b=live_root(1,9);
    const struct nas_vfs_mount *token=NULL;
    assert(nas_vfs_mount_root_registration(&a,&token)==0 && token==&tokens[0]);
    assert(nas_vfs_mount_root_registration(&b,&token)==0 && token==&tokens[1]);
    assert(nas_vfs_mount_root_registration(&a,&token)==0 && token==&tokens[0]);
    assert(root_load[0]==1 && root_load[1]==1);
    assert(nas_vfs_can_write(&a) && nas_vfs_can_write(&b));
    bootstrap_mounts[1].superblock.read_only=true;
    assert(nas_vfs_can_write(&a) && !nas_vfs_can_write(&b));

    struct nas_fs_node child=b;
    child.ino=2;
    assert(nas_vfs_mount_root_registration(&child,&token)==-EINVAL && !token);
    assert(nas_vfs_mount_root_registration(&b,NULL)==-EINVAL);
    bootstrap_mounts[0]=(struct mount_slot){0};
    assert(nas_vfs_mount_root_registration(&a,&token)==-ENODEV && !token);
    struct nas_fs_node replacement=live_root(0,10);
    assert(a.mount==replacement.mount);
    assert(nas_vfs_mount_root_registration(&a,&token)==-ESTALE && !token);
    assert(nas_vfs_mount_root_registration(&replacement,&token)==0 && token==&tokens[0]);
    assert(root_load[0]==2 && root_load[1]==1);
    puts("VFS_MOUNT_ROOT_IDENTITY_CONTRACT_PASS");
}
