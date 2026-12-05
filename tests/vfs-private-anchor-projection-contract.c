/* Exercise actual VFS namei, getdents, mount snapshots and receipt cleanup.
 * Fault injection publishes backend moves beneath the immutable guard;
 * that guard remains fully enabled outside this fixture. */
#define main inherited_view_namei_contract
#include "vfs-mount-view-namei-contract.c"
#undef main

static const char *ancestor_name="original",*cover_name="covered",*other_name="other";
static uint64_t cover_parent=13,other_parent=13;
static bool fail_rename,fail_unlink,cover_removed,other_removed;
static uint64_t replacement_inode;
static unsigned unlink_attempts;
static unsigned rename_attempts;
static int projection_rename(const struct nas_fs_node *from,const char *old_name,
                             const struct nas_fs_node *to,const char *new_name,
                             uint64_t flags) {
    const bool primary=from->ino==cover_parent && !strcmp(old_name,cover_name);
    const bool secondary=from->ino==other_parent && !strcmp(old_name,other_name);
    assert((primary || secondary) && (to->ino==13 || to->ino==16));
    ++rename_attempts;
    if(fail_rename)return -EIO;
    if(flags==2ULL) {
        assert(primary && to->ino==other_parent && !strcmp(new_name,other_name));
        other_name=old_name;
        other_parent=from->ino;
    } else {
        assert(!flags);
        if(primary && to->ino==other_parent && !strcmp(new_name,other_name))
            other_removed=true;
    }
    if(primary) {
        cover_parent=to->ino;
        cover_name=new_name;
    } else {
        other_parent=to->ino;
        other_name=new_name;
    }
    return 0;
}
static int projection_unlink(const struct nas_fs_node *parent,const char *name,
                             uint64_t flags) {
    assert(flags==0x200 && parent->ino==cover_parent &&
           !cover_removed && !strcmp(name,cover_name));
    ++unlink_attempts;
    if(fail_unlink)return -EIO;
    cover_removed=true;
    return 0;
}
void nas_inotify_erase_node(const struct nas_fs_node *node) {assert(node);}
uint32_t nas_inotify_rename_cookie(void) {return 1;}
static int projection_lookup(const struct nas_fs_node *parent,const char *name,
                             struct nas_fs_node *out) {
    if(parent->ino==1 && (!strcmp(name,ancestor_name) || !strcmp(name,"alias")))
        *out=(struct nas_fs_node){.ino=13,.mode=0040755,.is_dir=true};
    else if(parent->ino==1 && !strcmp(name,"destination"))
        *out=(struct nas_fs_node){.ino=16,.mode=0040755,.is_dir=true};
    else if(parent->ino==cover_parent && !strcmp(name,cover_name) &&
            (!cover_removed || replacement_inode))
        *out=(struct nas_fs_node){.ino=cover_removed?replacement_inode:14,
                                 .mode=0040755,.is_dir=true};
    else if(parent->ino==other_parent && !other_removed && !strcmp(name,other_name))
        *out=(struct nas_fs_node){.ino=15,.mode=0040755,.is_dir=true};
    else return -ENOENT;
    return 0;
}
static int projection_readdir(const struct nas_fs_node *node,uint64_t cursor,
                              struct nas_vfs_dirent *out,unsigned count) {
    const char *names[5]={".",".."};
    uint64_t inos[5]={node->ino,1};
    unsigned n=2;
    if(node->ino==1) {
        names[n]=ancestor_name;inos[n++]=13;
        names[n]="destination";inos[n++]=16;
    }
    if(node->ino==cover_parent && (!cover_removed || replacement_inode)) {
        names[n]=cover_name;inos[n++]=cover_removed?replacement_inode:14;
    }
    if(node->ino==other_parent && !other_removed) {names[n]=other_name;inos[n++]=15;}
    unsigned done=0;
    while(cursor<n && done<count) {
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
    struct nas_vfs_type immutable={
        .name="projection-underlay",.root=root,.lookup_child=projection_lookup,
        .read_dir=projection_readdir,.rename=projection_rename,
        .unlink=projection_unlink,.unlink_open_dir_safe=true,
        .rename_replace_open_safe=true,.read_only=true};
    const struct nas_vfs_mount base={.type=&immutable,.mountpoint="/"};
    const struct nas_vfs_mount private={
        .type=&type,.mountpoint="/original/covered",.read_only=true};
    const struct nas_vfs_mount peer_private={
        .type=&type,.mountpoint="/renamed/new-cover",.read_only=true};
    struct nas_vfs_type other_type=type;
    other_type.read_only=true;
    const struct nas_vfs_mount other_private={
        .type=&other_type,.mountpoint="/renamed/other",.read_only=true};
    const struct nas_vfs_mount nested_private={
        .type=&type,.mountpoint="/destination/cross/child",.read_only=true};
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
    assert(nas_vfs_path_read_dir(&home,0,entries,4)==4 && entries[2].ino==1);
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/renamed/covered",true,&found)==0 &&
           found.dentry==cover.dentry);
    assert(nas_vfs_path_put(&found)==0);

    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/alias/covered",true,&found)==0 &&
           found.mount_id==cover.mount_id && found.dentry!=cover.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/alias",true,&found)==0);
    assert(nas_vfs_path_read_dir(&found,0,entries,4)==4 && entries[2].ino==14);
    struct nas_fs_node alias_node,child_node;
    assert(nas_vfs_path_node(&found,&alias_node)==0);
    assert(nas_vfs_mount_view_lookup_step(view,&alias_node,"/alias/covered",
                                          "covered",&child_node)==0 &&
           child_node.mount_id==cover.mount_id);
    assert(nas_vfs_path_put(&found)==0);

    /* Rename the exact covered edge in the same parent. Held root
     * Paths remain canonical, not a separate stale Dentry incarnation. */
    struct nas_vfs_path global_home={0},descendant={0};
    assert(nas_fs_lookup_path_in_view(NULL,NULL,NULL,"/renamed",true,&global_home)==0 &&
           global_home.dentry==home.dentry);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/covered/child",true,
                                      &descendant)==0);
    unsigned parent_refs=home.dentry->refs;
    /* Runtime fixtures temporarily enable provider mutation only AFTER
     * real registration has checked intrinsic RO. No product bypass. */
    immutable.read_only=false;
    fail_rename=true;
    assert(nas_vfs_rename_child_with_intent(&global_home,"covered",&global_home,
                                           "new-cover",0,false)==-EIO);
    assert(rename_attempts==1 && home.dentry->refs==parent_refs);
    expect_entry(view,id,owner.mount_id,"/renamed/covered");
    assert(nas_vfs_path_string(&mounted,rendered)==0 &&
           !strcmp(rendered,"/renamed/covered"));
    fail_rename=false;
    assert(nas_vfs_rename_child_with_intent(&global_home,"covered",&global_home,
                                           "new-cover",0,false)==0);
    immutable.read_only=true;
    assert(rename_attempts==2);
    assert(home.dentry->refs==parent_refs);
    expect_entry(view,id,owner.mount_id,"/renamed/new-cover");
    assert(nas_vfs_path_string(&mounted,rendered)==0 &&
           !strcmp(rendered,"/renamed/new-cover"));
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/covered",true,&found)==-ENOENT);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/new-cover",true,&found)==0 &&
           found.dentry==mounted.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_path_string(&descendant,rendered)==0 &&
           !strcmp(rendered,"/renamed/new-cover/child"));
    assert(nas_vfs_path_put(&descendant)==0);
    assert(nas_vfs_path_parent(&mounted,&owner,&found)==0 &&
           found.dentry==home.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_path_read_dir(&home,0,entries,4)==4 && entries[2].ino==1);

    struct nas_vfs_path other={0},other_root={0},peer_cover={0},peer_root={0};
    uint64_t other_id=0,peer_id=0;
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/other",true,&other)==0);
    assert(nas_vfs_mount_view_register_private(view,&other,&other_private,&other_id)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/other",true,&other_root)==0 &&
           other_root.mount_id==other_id);
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/renamed/new-cover",true,&peer_cover)==0 &&
           peer_cover.dentry==cover.dentry);
    assert(nas_vfs_mount_view_register_private(peer,&peer_cover,&peer_private,&peer_id)==0);
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/renamed/new-cover",true,&peer_root)==0 &&
           peer_root.mount_id==peer_id);

    /* Simulated backend same-parent exchange: both private sides follow
     * their covered Dentries, including two views of one covered edge. */
    parent_refs=home.dentry->refs;
    immutable.read_only=false;
    assert(nas_vfs_rename_child_with_intent(&global_home,"new-cover",&global_home,
                                           "other",2,false)==0);
    immutable.read_only=true;
    assert(rename_attempts==3);
    assert(nas_vfs_path_put(&global_home)==0);
    --parent_refs;
    assert(home.dentry->refs==parent_refs);
    expect_entry(view,id,owner.mount_id,"/renamed/other");
    expect_entry(view,other_id,owner.mount_id,"/renamed/new-cover");
    expect_entry(peer,peer_id,owner.mount_id,"/renamed/other");
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/new-cover",true,&found)==0 &&
           found.dentry==other_root.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_fs_lookup_path_in_view(peer,NULL,NULL,"/renamed/other",true,&found)==0 &&
           found.dentry==peer_root.dentry);
    assert(nas_vfs_path_put(&found)==0);
    struct nas_vfs_path destination={0},global_dest={0};
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/destination",true,&destination)==0);
    assert(nas_fs_lookup_path_in_view(NULL,NULL,NULL,"/destination",true,&global_dest)==0 &&
           destination.dentry==global_dest.dentry);
    assert(nas_fs_lookup_path_in_view(NULL,NULL,NULL,"/renamed",true,&global_home)==0);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/renamed/other/child",true,&descendant)==0);
    uint32_t dest_refs=destination.dentry->refs;
    parent_refs=home.dentry->refs;
    unsigned attempts=rename_attempts;
    immutable.read_only=false;
    /* The same-view mountpoint is not mutable, even though the peer/default
     * view can move its shared cover, as distinct from its mounted root. */
    assert(mounted_child(&home,"other"));
    assert(nas_vfs_rename_child_with_intent(&home,"other",&destination,
                                           "cross",0,false)==-EBUSY);
    /* Exhaust the destination refcount after one attachment's reservation
     * and part of the second's. The provider must not be called at all. */
    destination.dentry->refs=UINT32_MAX-4U;
    assert(nas_vfs_rename_child_with_intent(&global_home,"other",&global_dest,
                                           "cross",0,false)==-EMFILE);
    assert(rename_attempts==attempts && destination.dentry->refs==UINT32_MAX-4U &&
           home.dentry->refs==parent_refs);
    destination.dentry->refs=dest_refs;
    fail_rename=true;
    assert(nas_vfs_rename_child_with_intent(&global_home,"other",&global_dest,
                                           "cross",0,false)==-EIO);
    assert(rename_attempts==++attempts && destination.dentry->refs==dest_refs &&
           home.dentry->refs==parent_refs);
    expect_entry(view,id,owner.mount_id,"/renamed/other");
    expect_entry(peer,peer_id,owner.mount_id,"/renamed/other");
    fail_rename=false;
    assert(nas_vfs_rename_child_with_intent(&global_home,"other",&global_dest,
                                           "cross",0,false)==0);
    assert(rename_attempts==++attempts && destination.dentry->refs==dest_refs+5U &&
           home.dentry->refs==parent_refs-5U);
    expect_entry(view,id,owner.mount_id,"/destination/cross");
    expect_entry(peer,peer_id,owner.mount_id,"/destination/cross");
    assert(nas_vfs_path_string(&descendant,rendered)==0 &&
           !strcmp(rendered,"/destination/cross/child"));
    assert(nas_vfs_path_parent(&mounted,&owner,&found)==0 &&
           found.dentry==destination.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_path_read_dir(&destination,0,entries,4)==3 && entries[2].ino==1);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/destination/cross",true,&found)==0 &&
           found.dentry==mounted.dentry);
    assert(nas_vfs_path_put(&found)==0);

    assert(nas_vfs_rename_child_with_intent(&global_dest,"cross",&global_home,
                                           "new-cover",2,false)==0);
    assert(rename_attempts==++attempts && destination.dentry->refs==dest_refs+3U &&
           home.dentry->refs==parent_refs-3U);
    expect_entry(view,id,owner.mount_id,"/renamed/new-cover");
    expect_entry(view,other_id,owner.mount_id,"/destination/cross");
    expect_entry(peer,peer_id,owner.mount_id,"/renamed/new-cover");
    assert(nas_vfs_path_string(&other_root,rendered)==0 &&
           !strcmp(rendered,"/destination/cross"));
    assert(nas_vfs_path_string(&descendant,rendered)==0 &&
           !strcmp(rendered,"/renamed/new-cover/child"));
    /* A same-view mutation must see the mount, not its shared cover. */
    assert(nas_vfs_unlink_child(&destination,"cross",0x200)==-EBUSY);
    struct nas_vfs_path nested_cover={0};
    uint64_t nested_id=0;
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/destination/cross/child",true,
                                      &nested_cover)==0);
    assert(nas_vfs_mount_view_register_private(view,&nested_cover,&nested_private,
                                                &nested_id)==0);
    unsigned before_nested=rename_attempts;
    assert(nas_vfs_rename_child_with_intent(&global_home,"new-cover",&global_dest,
                                           "cross",0,false)==-EBUSY);
    assert(rename_attempts==before_nested);
    expect_entry(view,nested_id,other_id,"/destination/cross/child");
    assert(nas_vfs_mount_view_unregister_private(view,&nested_private,nested_id)==0);
    assert(nas_vfs_path_put(&nested_cover)==0);
    fail_rename=true;
    assert(nas_vfs_rename_child_with_intent(&global_home,"new-cover",&global_dest,
                                           "cross",0,false)==-EIO);
    expect_entry(view,other_id,owner.mount_id,"/destination/cross");
    assert(nas_vfs_path_string(&other_root,rendered)==0);
    fail_rename=false;
    /* A covered source follows the rename, while the exact foreign victim
     * is hidden but remains a valid root for its already-open paths. */
    assert(nas_vfs_rename_child_with_intent(&global_home,"new-cover",&global_dest,
                                           "cross",0,false)==0);
    expect_entry(view,other_id,owner.mount_id,NULL);
    expect_entry(view,id,owner.mount_id,"/destination/cross");
    expect_entry(peer,peer_id,owner.mount_id,"/destination/cross");
    assert(nas_vfs_path_string(&other_root,rendered)==-ENOENT);
    assert(nas_vfs_path_parent(&other_root,&home,&found)==-EXDEV);
    assert(nas_vfs_path_parent(&other_root,&owner,&found)==0 &&
           found.dentry==other_root.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_fs_lookup_path_in_view(view,&other_root,&owner,"../child",true,&found)==0 &&
           found.mount_id==other_id);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&other_private,other_id)==-EBUSY);
    assert(nas_vfs_path_put(&other_root)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&other_private,other_id)==0);
    assert(nas_vfs_path_put(&other)==0);

    fail_unlink=true;
    assert(nas_vfs_unlink_child(&global_dest,"cross",0x200)==-EIO);
    expect_entry(view,id,owner.mount_id,"/destination/cross");
    fail_unlink=false;
    assert(nas_vfs_unlink_child(&global_dest,"cross",0x200)==0);
    assert(unlink_attempts==2);
    expect_entry(view,id,owner.mount_id,NULL);
    expect_entry(peer,peer_id,owner.mount_id,NULL);
    assert(nas_vfs_path_string(&descendant,rendered)==-ENOENT);
    assert(nas_fs_lookup_path_in_view(view,&descendant,&owner,"../../../regular",true,
                                      &found)==0 && found.mount_id==id);
    struct nas_fs_node retained;
    assert(nas_vfs_path_node(&found,&retained)==0);
    uint8_t byte=0;
    assert(nas_vfs_read_at(&retained,0,&byte,1)==1 && byte==0x5a);
    assert(nas_vfs_node_pin(&retained)==0);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_path_read_dir(&destination,0,entries,4)==2);
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/destination/cross",true,&found)==-ENOENT);
    replacement_inode=24;
    assert(nas_fs_lookup_path_in_view(view,NULL,NULL,"/destination/cross",true,&found)==0 &&
           found.mount_id==cover.mount_id && found.dentry!=cover.dentry);
    assert(nas_vfs_path_put(&found)==0);
    assert(nas_vfs_path_read_dir(&destination,0,entries,4)==3 && entries[2].ino==24);

    assert(nas_vfs_path_put(&descendant)==0);
    assert(nas_vfs_path_put(&global_dest)==0);
    assert(nas_vfs_path_put(&global_home)==0);
    assert(nas_vfs_path_put(&destination)==0);
    immutable.read_only=true;
    assert(nas_vfs_mount_view_unregister_private(peer,&peer_private,peer_id)==-EBUSY);
    assert(nas_vfs_path_put(&peer_root)==0);
    assert(nas_vfs_mount_view_unregister_private(peer,&peer_private,peer_id)==0);
    assert(nas_vfs_path_put(&peer_cover)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&private,id)==-EBUSY);
    assert(nas_vfs_path_put(&mounted)==0);
    assert(nas_vfs_mount_view_unregister_private(view,&private,id)==-EBUSY);
    assert(nas_vfs_node_unpin(&retained)==0);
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
