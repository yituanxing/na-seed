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

static _Alignas(4096) uint8_t pages[16][4096];
static unsigned page_used;
void nas_arch_halt(void) {abort();}
uint64_t nas_hhdm_offset(void) {return (uintptr_t)pages-4096;}
uint64_t nas_free_frames(void) {return 16-page_used;}
uint64_t nas_managed_frames(void) {return 16;}
uint64_t nas_frame_alloc(void) {
    assert(page_used<16);
    return (++page_used)*4096U;
}
bool nas_frame_put(uint64_t p) {assert(p && p<=page_used*4096U);return true;}
bool nas_frame_get(uint64_t p) {assert(p && p<=page_used*4096U);return true;}
uint32_t nas_frame_refs(uint64_t p) {return p && p<=page_used*4096U ? 1 : 0;}
bool nas_time_realtime_ns(uint64_t *now) {*now=1;return true;}
uint64_t nas_arch_monotonic_ns(void) {return 1;}

int main(void) {
    defaults_ready=true;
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
    assert(nas_vfs_mount_private_tmpfs(a,&blocked,0700,1,2,&reject)==-EBUSY &&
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
    assert(nas_vfs_mount_private_tmpfs(a,&db,0700,1,2,&reject)==-EXDEV && !reject);
    assert(nas_vfs_mount_private_tmpfs(a,&da,0700,1,2,&one)==0 && one);
    assert(nas_vfs_mount_private_tmpfs(a,&da,0700,1,2,&reject)==-EEXIST && !reject);
    assert(nas_vfs_mount_private_tmpfs(b,&db,0755,3,5,&two)==0 && two!=one);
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
    assert(na.inode!=nb.inode && !nas_vfs_can_write(&na));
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
    assert(sa.blocks==1 && sb.blocks==3 && sa.files==2 && sb.files==5);
    assert(nas_vfs_mount_view_hide_leaf(a,&la)==-EBUSY);
    const struct nas_vfs_mount *token=NULL;
    assert(nas_vfs_mount_root_registration(&na,&token)==0);
    assert(nas_vfs_unregister_mount(token)==-ENOENT);
    assert(nas_vfs_umount_tmpfs("/child")==-EINVAL);
    assert(nas_vfs_shutdown_runtime_tmpfs()==0);
    struct nas_fs_node transient;
    /* memfd selection never falls back to an unrelated private mount. */
    assert(nas_vfs_create_anonymous_tmpfs(0600,&transient)==-ENODEV);

    assert(nas_vfs_node_pin(&na)==0); /* independent inode / File owner */
    assert(nas_vfs_umount_private_tmpfs(one)==-EBUSY);
    assert(nas_vfs_path_put(&la)==0 && nas_vfs_path_put(&da)==0);
    nas_vfs_mount_view_put(a); /* registration independently retains it */
    assert(nas_vfs_umount_private_tmpfs(one)==-EBUSY);
    assert(nas_vfs_node_unpin(&na)==0);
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
    assert(nas_vfs_umount_private_tmpfs(one)==-ENOENT);
    assert(nas_vfs_statfs(&na,&sa)==-ENODEV);
    assert(nas_vfs_statfs(&nb,&sb)==0 && sb.blocks==3);
    assert(nas_vfs_path_put(&lb)==0 && nas_vfs_path_put(&db)==0);
    nas_vfs_mount_view_put(b);
    assert(nas_vfs_umount_private_tmpfs(two)==0);
    assert(nas_vfs_path_put(&lc)==0 && nas_vfs_path_put(&shared)==0);
    nas_vfs_mount_view_put(c);
    assert(nas_vfs_unregister_mount(&underlay)==0);
    assert(!runtime_tmpfs[0].used && !runtime_tmpfs[1].used &&
           runtime_tmpfs[0].quota.used_inodes==0 &&
           runtime_tmpfs[1].quota.used_inodes==0);
    puts("VFS_PRIVATE_TMPFS_CONTRACT_PASS");
    return 0;
}
