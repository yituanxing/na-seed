/* Exercise actual VFS namei, getdents, mount snapshots and receipt cleanup.
 * Fault injection publishes backend moves beneath the immutable guard;
 * that guard remains fully enabled outside this fixture. */
#define main inherited_view_namei_contract
#include "vfs-mount-view-namei-contract.c"
#undef main

static const char *ancestor_name="original",*cover_name="covered";
static int projection_lookup(const struct nas_fs_node *parent,const char *name,
                             struct nas_fs_node *out) {
    if(parent->ino==1 && (!strcmp(name,ancestor_name) || !strcmp(name,"alias")))
        *out=(struct nas_fs_node){.ino=13,.mode=0040755,.is_dir=true};
    else if(parent->ino==13 && !strcmp(name,cover_name))
        *out=(struct nas_fs_node){.ino=14,.mode=0040755,.is_dir=true};
    else return -ENOENT;
    return 0;
}
static int projection_readdir(const struct nas_fs_node *node,uint64_t cursor,
                              struct nas_vfs_dirent *out,unsigned count) {
    const char *names[]={".","..",node->ino==13 ? cover_name : ancestor_name};
    const uint64_t inos[]={node->ino,1,node->ino==13 ? 14U : 13U};
    unsigned done=0;
    while(cursor<3 && done<count) {
        out[done]=(struct nas_vfs_dirent){.ino=inos[cursor],.dtype=4,
             .name_len=(uint8_t)strlen(names[cursor])};
        memcpy(out[done].name,names[cursor],out[done].name_len+1U);
        ++done;++cursor;
    }
    return (int)done;
}
static void expect_entry(const struct nas_vfs_mount_view *view,
                         uint64_t id,uint64_t owner,const char *target) {
    struct nas_vfs_mount_snapshot s;
    unsigned i=0;
    for(;!nas_vfs_mount_view_snapshot(view,i,&s);i++) {
        if(s.mount_id==id) {
            assert(target && owner==s.parent_id && !strcmp(s.target,target));
            return;
        }
    }
    assert(!target);
}
int main(void) {
    defaults_ready=true;
    const struct nas_vfs_type immutable={
        .name="projection-underlay",.root=root,.lookup_child=projection_lookup,
        .read_dir=projection_readdir,.read_only=true};
    const struct nas_vfs_mount base={.type=&immutable,.mountpoint="/"};
    const struct nas_vfs_mount private={
        .type=&type,.mountpoint="/original/covered",.read_only=true};
    struct nas_vfs_mount_view *view=NULL,*peer=NULL;
    assert(nas_vfs_register_mount(&base)==0);
    assert(nas_vfs_mount_view_capture(&view)==0);
    assert(nas_vfs_mount_view_capture(&peer)==0);
    struct nas_vfs_path owner={0},home={0},cover={0},mounted={0},found={0};
    assert(nas_vfs_path_root_in_view(view,&owner)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/original",true,&home)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/original/covered",true,&cover)==0);
    uint64_t id=0;
    assert(nas_vfs_mount_view_register_private(view,&cover,&private,&id)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/original/covered",true,&mounted)==0 &&
           mounted.mount_id==id);
    expect_entry(view,id,owner.mount_id,"/original/covered");
    expect_entry(peer,id,owner.mount_id,NULL);
    struct nas_vfs_dirent entries[4]={0};
    /* Preserve the actual immediate root edge by moving only an ancestor. */
    ancestor_name="renamed";
    dentry_notice_rename(&home,&(struct nas_vfs_path){0},&owner,ancestor_name);
    expect_entry(view,id,owner.mount_id,"/renamed/covered");
    char rendered[256];
    assert(nas_vfs_path_string(&mounted,rendered)==0 && !strcmp(rendered,"/renamed/covered"));
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/original/covered",true,&found)==-ENOENT);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/covered",true,&found)==0 &&
           found.dentry==mounted.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_path_read_dir(&home,0,entries,4)==3 && entries[2].ino==1);
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/renamed/covered",true,&found)==0 &&
           found.dentry==cover.dentry);
    assert(nas_vfs_path_put(&found)==0);

    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/alias/covered",true,&found)==0 &&
           found.mount_id==cover.mount_id && found.dentry!=cover.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/alias",true,&found)==0);
    assert(nas_vfs_path_read_dir(&found,0,entries,4)==3 && entries[2].ino==14);
    struct nas_fs_node alias_node,child_node;
    assert(nas_vfs_path_node(&found,&alias_node)==0);
    assert(nas_vfs_mount_view_lookup_step(view,&alias_node,"/alias/covered",
                                          "covered",&child_node)==0 &&
           child_node.mount_id==cover.mount_id);
    assert(nas_vfs_path_put(&found)==0);

    /* A direct move needs mounted-root rekeying. In its absence, never
     * intercept the former spelling or present an inconsistent mount. */
    cover_name="new-cover";
    dentry_notice_rename(&cover,&(struct nas_vfs_path){0},&home,cover_name);
    expect_entry(view,id,owner.mount_id,NULL);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/covered",true,&found)==-ENOENT);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/new-cover",true,&found)==0 &&
           found.dentry==cover.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_path_read_dir(&home,0,entries,4)==3 && entries[2].ino==14);

    /* Same-spelled replacement must not reattach a detached old Dentry. */
    cover_name="covered";
    dentry_notice_rename(&cover,&(struct nas_vfs_path){0},&home,cover_name);
    dentry_detach(cover.dentry);
    expect_entry(view,id,owner.mount_id,NULL);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/covered",true,&found)==0 &&
           found.mount_id==cover.mount_id && found.dentry!=cover.dentry);
    assert(nas_vfs_path_put(&found)==0);

    /* Receipt membership stays valid, including its busy check. */
    assert(nas_vfs_mount_view_unregister_private(view,&private,id)==-EBUSY);
    assert(nas_vfs_path_put(&mounted)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&private,id)==0);
    assert(nas_vfs_path_put(&cover)==0);
    assert(nas_vfs_path_put(&home)==0);
    assert(nas_vfs_path_put(&owner)==0);
    nas_vfs_mount_view_put(peer);
    nas_vfs_mount_view_put(view);
    assert(nas_vfs_unregister_mount(&base)==0);
    assert(!dentry_live);
    puts("VFS_PRIVATE_ANCHOR_PROJECTION_CONTRACT_PASS");
}
