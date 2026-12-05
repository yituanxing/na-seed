/* Drive real VFS namespace mutations with two provider incarnations in
 * the positive Dentry index. The second edge stands in for a peer view's
 * mount root; writable private-underlay topology remains disabled. */
#define main inherited_namei_contract
#include "vfs-mount-view-namei-contract.c"
#undef main

static struct {
    const char *name;
    unsigned ino;
} leaves[]={{"src",101},{"dst",102},{"ephemeral",103},{"erase",104},{"fresh",0}};
static bool fail_rename,fail_unlink;
static unsigned permit_target_pin;
static unsigned count_source(void) {
    return sizeof(leaves)/sizeof(leaves[0]);
}
static unsigned name_index(const char *name) {
    for(unsigned i=0;i<count_source();i++)
        if(!strcmp(leaves[i].name,name))return i;
    return count_source();
}
static int mutation_lookup(const struct nas_fs_node *node,const char *leaf,
                           struct nas_fs_node *out) {
    (void)node;
    const unsigned i=name_index(leaf);
    if(i==count_source() || !leaves[i].ino)return -ENOENT;
    *out=(struct nas_fs_node){.ino=leaves[i].ino,.mode=0100644,.nlink=1};
    return 0;
}
static int mutation_rename(const struct nas_fs_node *from,const char *old,
                           const struct nas_fs_node *to,const char *new_name,
                           uint64_t flags) {
    const unsigned i=name_index(old),j=name_index(new_name);
    assert(from && to && from->mount==to->mount && !flags);
    assert(i<count_source() && j<count_source() && leaves[i].ino);
    if(leaves[j].ino) {
        struct nas_fs_node target;
        assert(!mutation_lookup(to,new_name,&target));
        target.filesystem=to->filesystem;
        target.mount=to->mount;
        target.mount_id=to->mount_id;
        assert((inode_lease(&target)!=NULL)==(leaves[j].ino==permit_target_pin));
    }
    if(fail_rename)return -EIO;
    leaves[j].ino=leaves[i].ino;
    leaves[i].ino=0;
    return 0;
}
static int mutation_unlink(const struct nas_fs_node *node,const char *leaf,
                           uint64_t flags) {
    const unsigned i=name_index(leaf);
    assert(node && i<count_source() && leaves[i].ino && !flags);
    if(fail_unlink)return -EIO;
    leaves[i].ino=0;
    return 0;
}
void nas_inotify_erase_node(const struct nas_fs_node *node) {assert(node);}
uint32_t nas_inotify_rename_cookie(void) {return 9;}

static void expect_path(const struct nas_vfs_path *path,const char *name) {
    char buffer[256];
    assert(!nas_vfs_path_string(path,buffer) && !strcmp(buffer,name));
}
static void peer_edge(const struct nas_vfs_path *parent,const char *name,
                      const struct nas_fs_node *peer_inode,
                      struct nas_vfs_path *out) {
    struct nas_vfs_dentry *edge=NULL;
    assert(!dentry_acquire(parent->dentry,name,peer_inode,&edge));
    assert(!path_take_dentry(edge,NULL,out));
}
int main(void) {
    defaults_ready=true;
    struct nas_vfs_type fs=type;
    fs.lookup_child=mutation_lookup;
    fs.rename=mutation_rename;
    fs.unlink=mutation_unlink;
    /* No rename_replace_open_safe promise: a sole transient target pin
     * must still be released before the provider replaces that inode. */
    struct nas_vfs_mount underlay={.type=&fs,.mountpoint="/"};
    const struct nas_vfs_mount peer={.type=&type,.mountpoint="/peer"};
    assert(!nas_vfs_register_mount(&underlay));
    struct nas_vfs_path parent={0},src={0},dst={0},erase={0};
    assert(!nas_vfs_path_root(&parent));
    assert(!nas_vfs_path_lookup_child(&parent,"src",&src));
    assert(!nas_vfs_path_lookup_child(&parent,"dst",&dst));
    assert(!nas_vfs_path_lookup_child(&parent,"erase",&erase));

    struct mount_slot *slot=NULL;
    for(unsigned i=0;i<mount_slots;i++)
        if(!mount_slot_at(i)->used) {slot=fixture(i,808,&peer);break;}
    assert(slot);
    struct nas_fs_node peer_inode={.mount=&slot->superblock,
        .mount_id=808,.filesystem=&type,.ino=1,.mode=0040755,.is_dir=true};
    struct nas_vfs_path copy_src={0},copy_dst={0},copy_erase={0};
    /* Insert peer edges after open underlay ones, the order that made the
     * old first-match-by-name walk move the wrong source. */
    peer_edge(&parent,"src",&peer_inode,&copy_src);
    peer_edge(&parent,"dst",&peer_inode,&copy_dst);
    peer_edge(&parent,"erase",&peer_inode,&copy_erase);

    permit_target_pin=102; /* existing Path already holds its inode */
    struct nas_fs_node open_victim={0};
    assert(!nas_vfs_path_node(&dst,&open_victim));
    assert(!nas_vfs_node_pin(&open_victim)); /* an independent File lease */
    assert(nas_vfs_rename_child_with_intent(&parent,"src",&parent,"dst",0,false)
           ==-EBUSY);
    assert(!nas_vfs_node_unpin(&open_victim));
    fail_rename=true;
    assert(nas_vfs_rename_child_with_intent(&parent,"src",&parent,"dst",0,false)==-EIO);
    expect_path(&src,"/src");
    expect_path(&dst,"/dst");
    fail_rename=false;
    assert(!nas_vfs_rename_child_with_intent(&parent,"src",&parent,"dst",0,false));
    expect_path(&src,"/dst");
    char obsolete[256];
    assert(nas_vfs_path_string(&dst,obsolete)==-ENOENT);
    expect_path(&copy_src,"/src");
    expect_path(&copy_dst,"/dst");
    struct nas_vfs_path renamed={0};
    assert(!nas_vfs_path_lookup_child(&parent,"dst",&renamed));
    assert(renamed.dentry==src.dentry);
    assert(!nas_vfs_path_put(&renamed));

    permit_target_pin=0;
    assert(!nas_vfs_rename_child_with_intent(&parent,"dst",&parent,"ephemeral",0,false));
    expect_path(&src,"/ephemeral");
    fail_unlink=true;
    assert(nas_vfs_unlink_child(&parent,"erase",0)==-EIO);
    expect_path(&erase,"/erase");
    fail_unlink=false;
    assert(!nas_vfs_unlink_child(&parent,"erase",0));
    assert(nas_vfs_path_string(&erase,obsolete)==-ENOENT);
    expect_path(&copy_erase,"/erase");
    assert(nas_vfs_path_lookup_child(&parent,"erase",&renamed)==-ENOENT);

    assert(!nas_vfs_path_put(&copy_src) && !nas_vfs_path_put(&copy_dst) &&
           !nas_vfs_path_put(&copy_erase) && !nas_vfs_path_put(&src) &&
           !nas_vfs_path_put(&dst) && !nas_vfs_path_put(&erase) &&
           !nas_vfs_path_put(&parent));
    assert(!nas_vfs_unregister_mount(&underlay));
    assert(!nas_vfs_unregister_mount(&peer));
    assert(!dentry_live);
    puts("VFS_DENTRY_MUTATION_CONTRACT_PASS");
}
