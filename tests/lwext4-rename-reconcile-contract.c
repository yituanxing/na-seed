/* Real VFS, RAM block device and vendor ext4. Only selected vendor
 * namespace and iterator return boundaries are fault injected; data uses ext4. */
#define main unused_namei_fixture_main
#define NAS_VFS_FIXTURE_CUSTOM_CHILD_INOTIFY
#include "vfs-mount-view-namei-contract.c"
#undef main
#undef NAS_VFS_FIXTURE_CUSTOM_CHILD_INOTIFY
#include "../ports/lwext4/guest_vfs.h"
#include <ext4.h>
#include <ext4_dir.h>
#include <string.h>
static unsigned delete_events;
void nas_inotify_emit_child(const struct nas_fs_node *parent,const char *name,
                            uint32_t mask,uint32_t cookie,bool directory) {
    (void)cookie;
    (void)directory;
    assert(parent && name && mask);
    if(mask==NAS_IN_DELETE)++delete_events;
}
void nas_inotify_erase_node(const struct nas_fs_node *node) {assert(node);}
uint32_t nas_inotify_rename_cookie(void) {abort();}

uint64_t nas_hhdm_offset(void) {abort();}
uint64_t nas_frame_alloc(void) {abort();}
bool nas_frame_get(uint64_t pa) {(void)pa;abort();}
bool nas_frame_put(uint64_t pa) {(void)pa;abort();}
uint64_t nas_arch_monotonic_ns(void) {return 5000000000ULL;}
bool nas_time_realtime_ns(uint64_t *now) {*now=5000000000ULL;return true;}

static enum { OFF, SOURCE_FAIL, DOUBLE_FAIL, SOURCE_MOVED,
              ORPHAN_REFUSED, ORPHAN_MOVED, REMOVE_DONE } fault;
static unsigned faults,undo_calls;
static enum { LOOKUP_OK, LOOKUP_INIT_ERROR, LOOKUP_ADVANCE_ERROR,
              LOOKUP_CLEANUP_ERROR } lookup_fault;
static unsigned lookup_faults;
int __real_ext4_dir_iterator_init(struct ext4_dir_iter *,struct ext4_inode_ref *,
                                  uint64_t);
int __real_ext4_dir_iterator_next(struct ext4_dir_iter *);
int __real_ext4_dir_iterator_fini(struct ext4_dir_iter *);
static int lookup_fail(void) {
    lookup_fault=LOOKUP_OK;
    ++lookup_faults;
    return EIO;
}
int __wrap_ext4_dir_iterator_init(struct ext4_dir_iter *it,
                                  struct ext4_inode_ref *inode,uint64_t off) {
    int rc=__real_ext4_dir_iterator_init(it,inode,off);
    return !rc && lookup_fault==LOOKUP_INIT_ERROR ? lookup_fail() : rc;
}
int __wrap_ext4_dir_iterator_next(struct ext4_dir_iter *it) {
    int rc=__real_ext4_dir_iterator_next(it);
    return !rc && lookup_fault==LOOKUP_ADVANCE_ERROR ? lookup_fail() : rc;
}
int __wrap_ext4_dir_iterator_fini(struct ext4_dir_iter *it) {
    int rc=__real_ext4_dir_iterator_fini(it);
    return !rc && lookup_fault==LOOKUP_CLEANUP_ERROR ? lookup_fail() : rc;
}
int __real_ext4_dir_mv(const char *,const char *);
int __real_ext4_frename(const char *,const char *);
int __real_ext4_fremove(const char *);
int __real_ext4_dir_rm(const char *);

static int fault_move(int (*real)(const char *,const char *),
                      const char *from,const char *to) {
    if((fault==ORPHAN_REFUSED || fault==ORPHAN_MOVED) &&
       strstr(to,"/.naseed-orphans/") &&
       !strcmp(strrchr(from,'/'),"/unlink-me")) {
        if(fault==ORPHAN_MOVED)assert(!real(from,to));
        ++faults;
        return EIO;
    }
    if(fault==OFF || strcmp(strrchr(to,'/'),"/dst"))
        return real(from,to);
    if(strstr(from,"/.naseed-orphans/")) {
        ++undo_calls;
        if(fault!=DOUBLE_FAIL)return real(from,to);
    } else {
        assert(!strcmp(strrchr(from,'/'),"/src"));
        if(fault==SOURCE_MOVED)assert(!real(from,to));
    }
    ++faults;
    return EIO;
}
int __wrap_ext4_dir_mv(const char *from,const char *to) {
    return fault_move(__real_ext4_dir_mv,from,to);
}
int __wrap_ext4_frename(const char *from,const char *to) {
    return fault_move(__real_ext4_frename,from,to);
}
static int fault_remove(int (*real)(const char *),const char *path) {
    if(fault!=REMOVE_DONE || strcmp(strrchr(path,'/'),"/unlink-me"))
        return real(path);
    assert(!real(path));
    ++faults;
    return EIO;
}
int __wrap_ext4_fremove(const char *path) {
    return fault_remove(__real_ext4_fremove,path);
}
int __wrap_ext4_dir_rm(const char *path) {
    return fault_remove(__real_ext4_dir_rm,path);
}
static struct nas_vfs_path open_edge(const struct nas_vfs_path *parent,
                                    const char *name) {
    struct nas_vfs_path p={0};
    assert(!nas_vfs_path_lookup_child(parent,name,&p));
    return p;
}
static uint64_t ino(struct nas_vfs_path *p) {
    struct nas_fs_node n={0};
    assert(!nas_vfs_path_node(p,&n));
    return n.ino;
}
static void byte_at(struct nas_vfs_path *p,bool write,uint8_t expected) {
    struct nas_fs_node n={0};
    assert(!nas_vfs_path_node(p,&n));
    if(write)assert(nas_vfs_write_at(&n,0,&expected,1)==1);
    else {
        uint8_t got=0;
        assert(nas_vfs_read_at(&n,0,&got,1)==1 && got==expected);
    }
}
static unsigned orphan_count(const struct nas_lwext4_mount *ctx) {
    unsigned count=0;
    for(unsigned i=0;i<NAS_LWEXT4_ORPHAN_LIMIT;i++)count+=ctx->orphans[i].used;
    return count;
}

static void unlink_contract(struct nas_lwext4_mount *ctx,
                            const struct nas_vfs_path *rootpath) {
    struct nas_vfs_path lookup={0};
    struct nas_vfs_dirent entry;
    struct nas_fs_node info={0},node={0};
    char spelling[256];
    unsigned events=delete_events, prior_orphans=orphan_count(ctx), hits=faults;
    assert(!nas_vfs_create_child(rootpath,"unlink-me",0644));
    struct nas_vfs_path old=open_edge(rootpath,"unlink-me");
    byte_at(&old,true,0x67);
    fault=ORPHAN_REFUSED;
    assert(nas_vfs_unlink_child(rootpath,"unlink-me",0)==-EIO);
    fault=OFF;
    lookup=open_edge(rootpath,"unlink-me");
    assert(lookup.dentry==old.dentry && orphan_count(ctx)==prior_orphans);
    assert(!nas_vfs_path_put(&lookup));
    assert(!nas_vfs_path_string(&old,spelling));
    fault=ORPHAN_MOVED;
    assert(nas_vfs_unlink_child(rootpath,"unlink-me",0)==-EIO);
    fault=OFF;
    assert(nas_vfs_path_lookup_child(rootpath,"unlink-me",&lookup)==-ENOENT);
    assert(nas_vfs_path_string(&old,spelling)==-ENOENT);
    byte_at(&old,false,0x67);
    assert(orphan_count(ctx)==prior_orphans+1);
    assert(!nas_vfs_path_node(&old,&node) && !nas_vfs_getattr(&node,&info) && !info.nlink);
    assert(!nas_vfs_create_child(rootpath,"unlink-me",0644));
    lookup=open_edge(rootpath,"unlink-me");
    assert(lookup.dentry!=old.dentry && ino(&lookup)!=ino(&old));
    assert(!nas_vfs_path_put(&lookup));
    assert(!nas_vfs_path_put(&old));
    assert(orphan_count(ctx)==prior_orphans);
    assert(delete_events==events);
    assert(!nas_vfs_unlink_child(rootpath,"unlink-me",0) && delete_events==++events);

    assert(!nas_vfs_mkdir_child(rootpath,"unlink-me",0755));
    old=open_edge(rootpath,"unlink-me");
    fault=ORPHAN_MOVED;
    assert(nas_vfs_unlink_child(rootpath,"unlink-me",0x200)==-EIO);
    fault=OFF;
    assert(nas_vfs_path_lookup_child(rootpath,"unlink-me",&lookup)==-ENOENT);
    assert(nas_vfs_path_parent(&old,NULL,&lookup)==-ENOENT);
    assert(nas_vfs_path_read_dir(&old,0,&entry,1)==-ENOENT);
    assert(ino(&old) && orphan_count(ctx)==prior_orphans+1);
    assert(!nas_vfs_path_put(&old) && orphan_count(ctx)==prior_orphans);
    assert(delete_events==events);

    /* Use the actual non-staged fremove path, not a pretend victim. */
    assert(!nas_vfs_create_child(rootpath,"unlink-me",0644));
    old=open_edge(rootpath,"unlink-me");
    byte_at(&old,true,0x51);
    assert(!nas_vfs_link_path_child(&old,rootpath,"remaining-link"));
    fault=REMOVE_DONE;
    assert(nas_vfs_unlink_child(rootpath,"unlink-me",0)==-EIO);
    fault=OFF;
    assert(nas_vfs_path_lookup_child(rootpath,"unlink-me",&lookup)==-ENOENT);
    assert(nas_vfs_path_string(&old,spelling)==-ENOENT);
    lookup=open_edge(rootpath,"remaining-link");
    assert(ino(&lookup)==ino(&old));
    byte_at(&old,false,0x51);
    byte_at(&lookup,false,0x51);
    assert(!nas_vfs_path_put(&lookup) && !nas_vfs_path_put(&old));
    assert(delete_events==events);
    assert(!nas_vfs_unlink_child(rootpath,"remaining-link",0) && delete_events==++events);

    /* Validate the provider's unpinned direct dir_rm branch: VFS lookup
     * of the target would pin it and instead exercise the staging path. */
    assert(!nas_vfs_mkdir_child(rootpath,"unlink-me",0755));
    assert(!nas_vfs_path_node(rootpath,&node));
    assert(node.filesystem->unlink_checked);
    fault=REMOVE_DONE;
    bool invalidated=false;
    assert(node.filesystem->unlink_checked(&node,"unlink-me",0x200,&invalidated)==-EIO);
    fault=OFF;
    assert(invalidated && nas_vfs_path_lookup_child(rootpath,"unlink-me",&lookup)==-ENOENT);
    assert(delete_events==events && faults==hits+5 && orphan_count(ctx)==prior_orphans);
    puts("[LWEXT4 UNLINK RECONCILE PASS] unchanged error, staged file/rmdir, direct file/rmdir");
}
static void lookup_contract(const struct nas_vfs_path *rootpath) {
    struct nas_fs_node root={0},found={0};
    assert(!nas_vfs_path_node(rootpath,&root));
    assert(!nas_vfs_create_child(rootpath,"keep-bytes",0644));
    struct nas_vfs_path old=open_edge(rootpath,"keep-bytes");
    byte_at(&old,true,0x5d);
    for(int fail=LOOKUP_INIT_ERROR;fail<=LOOKUP_CLEANUP_ERROR;++fail) {
        lookup_fault=fail;
        assert(root.filesystem->lookup_child(&root,"keep-bytes",&found)==-EIO);
        assert(lookup_fault==LOOKUP_OK);
        lookup_fault=fail;
        assert(root.filesystem->create(&root,"keep-bytes",0600)==-EIO);
        assert(lookup_fault==LOOKUP_OK);
        byte_at(&old,false,0x5d);
    }
    assert(lookup_faults==6);
    assert(root.filesystem->create(&root,"keep-bytes",0600)==-EEXIST);
    assert(!root.filesystem->lookup_child(&root,"keep-bytes",&found));
    assert(found.ino==ino(&old));
    byte_at(&old,false,0x5d);
    assert(root.filesystem->lookup_child(&root,"definitely-missing",&found)==-ENOENT);
    assert(!nas_vfs_path_put(&old));
    assert(!nas_vfs_unlink_child(rootpath,"keep-bytes",0));
    puts("[LWEXT4 LOOKUP IO PASS] init, advance, release, non-truncating create");
}
static void task_view_contract(const struct nas_vfs_path *rootpath) {
    const uint64_t cwd=(uint64_t)-100;
    struct nas_fs_context fs={0};
    struct nas_fd_table fds={0};
    struct nas_task task={.fs=&fs,.fds=&fds};
    struct nas_vfs_mount_view *view=NULL;
    struct nas_vfs_path parent_dir={0}, real_file={0}, got={0}, child_root={0};
    assert(!nas_vfs_mkdir_child(rootpath,"child",0755));
    parent_dir=open_edge(rootpath,"child");
    assert(!nas_vfs_create_child(&parent_dir,"regular",0644));
    real_file=open_edge(&parent_dir,"regular");
    byte_at(&real_file,true,0x69);
    uint64_t file_ino=ino(&real_file);

    assert(!nas_vfs_mount_view_capture(&view));
    task.mount_view=view;
    assert(nas_fs_task_lookup_path(&task,cwd,"/",true,&got)==-EXDEV);
    assert(!got.dentry);
    struct nas_task *previous=nas_current_task;
    nas_current_task=&task;
    /* Global config changes after capture must not leak into this request.
     * The live /child provider is deliberately given the same leaf name. */
    assert(!nas_vfs_register_mount(&visible_leaf));
    assert(!nas_fs_lookup_path_at(NULL,NULL,"/child/regular",true,&got));
    assert(!got.view && got.mount_id!=real_file.mount_id);
    byte_at(&got,false,0x5a);
    assert(!nas_vfs_path_put(&got));
    assert(!nas_fs_task_lookup_path(&task,42,"/child/regular",true,&got));
    assert(got.view==view && got.mount_id==real_file.mount_id && ino(&got)==file_ino);
    byte_at(&got,false,0x69);
    assert(!nas_vfs_path_put(&got));
    assert(!nas_fs_task_lookup_path(&task,cwd,"/../..",true,&child_root));
    assert(child_root.view==view && child_root.mount_id==rootpath->mount_id &&
           child_root.dentry==rootpath->dentry);
    assert(!nas_vfs_path_put(&child_root));
    assert(!nas_fs_task_lookup_path(&task,cwd,"child",true,&got));
    assert(!nas_vfs_path_get(&got,&fs.cwd_path));
    assert(!nas_vfs_path_put(&got));
    assert(fs.cwd_path.dentry==parent_dir.dentry && fs.cwd_path.view==view);
    assert(nas_fs_task_lookup_path(&task,cwd,"/",true,&fs.cwd_path)==-EINVAL);
    assert(fs.cwd_path.dentry==parent_dir.dentry && fs.cwd_path.view==view);
    assert(!nas_fs_task_lookup_path(&task,cwd,"../child/regular",true,&got));
    assert(got.dentry==real_file.dentry && got.view==view);
    assert(!nas_vfs_path_put(&got));

    fds.entries[7]=(struct nas_fd_entry){.kind=FD_DIR,.slot=9};
    assert(!nas_vfs_path_node(&parent_dir,&nas_open_files[9].vnode));
    nas_open_files[9].vnode_pinned=true;
    assert(!nas_vfs_path_get(&parent_dir,&nas_open_files[9].vpath));
    unsigned refs=view->refs;
    assert(nas_fs_task_lookup_path(&task,7,"regular",true,&got)==-EXDEV);
    assert(!got.dentry && view->refs==refs);
    assert(!nas_vfs_path_put(&nas_open_files[9].vpath));
    assert(!nas_vfs_path_get(&fs.cwd_path,&nas_open_files[9].vpath));
    assert(!nas_fs_task_lookup_path(&task,7,"regular",true,&got));
    assert(got.dentry==real_file.dentry && got.view==view);
    assert(!nas_vfs_path_put(&got) && !nas_vfs_path_put(&nas_open_files[9].vpath));
    nas_open_files[9]=(struct nas_open_file){0};
    assert(!nas_vfs_path_put(&fs.cwd_path));
    assert(!nas_vfs_path_get(&parent_dir,&fs.cwd_path));
    refs=view->refs;
    assert(nas_fs_task_lookup_path(&task,cwd,"regular",true,&got)==-EXDEV);
    assert(!got.dentry && view->refs==refs);
    assert(!nas_fs_task_lookup_path(&task,cwd,"/child/regular",true,&got));
    assert(got.dentry==real_file.dentry && got.view==view);
    assert(!nas_vfs_path_put(&got) && view->refs==refs);
    assert(!nas_vfs_path_put(&fs.cwd_path));
    fs.cwd_pinned=true;
    assert(nas_fs_task_lookup_path(&task,cwd,"regular",true,&got)==-ESTALE);
    assert(!got.dentry && view->refs==refs);
    assert(nas_fs_task_lookup_path(&task,4,"regular",true,&got)==-EBADF);
    assert(!got.dentry && view->refs==refs);
    char long_path[300];
    memset(long_path,'/',sizeof(long_path)-1);
    long_path[sizeof(long_path)-1]=0;
    fail_alloc=true;
    assert(nas_fs_task_lookup_path(&task,cwd,long_path,true,&got)==-ENOMEM);
    fail_alloc=false;
    assert(!got.dentry && view->refs==refs);

    /* The result, not a leaked request or cwd, pins the captured root. */
    assert(!nas_fs_task_lookup_path(&task,cwd,"/child/regular",true,&got));
    assert(view->refs==refs+1);
    task.mount_view=NULL;
    nas_current_task=previous;
    nas_vfs_mount_view_put(view);
    byte_at(&got,false,0x69);
    assert(!nas_vfs_path_put(&got));
    assert(!nas_vfs_unregister_mount(&visible_leaf));
    assert(!nas_vfs_path_put(&real_file));
    assert(!nas_vfs_unlink_child(&parent_dir,"regular",0));
    assert(!nas_vfs_path_put(&parent_dir));
    assert(!nas_vfs_unlink_child(rootpath,"child",0x200));
    puts("[LWEXT4 TASK VIEW LOOKUP PASS] exact root, cwd and dirfd; foreign anchors fail closed");
}

/* Give a private view a real pinned ext4 underlay without making ext4
 * eligible as a mutable alias source or enabling a guest mount syscall. */
static void ext4_private_cover_contract(const struct nas_vfs_path *rootpath) {
    struct nas_vfs_path top={0},underlay={0},target={0},result={0};
    struct nas_vfs_mount_view *view=NULL,*peer=NULL;
    const struct nas_vfs_mount private_fs={
        .mountpoint="/tree/cover",.type=&type,.read_only=true
    };
    assert(!nas_vfs_mkdir_child(rootpath,"tree",0755));
    top=open_edge(rootpath,"tree");
    assert(!nas_vfs_mkdir_child(&top,"cover",0755));
    underlay=open_edge(&top,"cover");
    assert(!nas_vfs_mount_view_capture(&view) && !nas_vfs_mount_view_capture(&peer));
    assert(!nas_fs_lookup_path_in_view(view,NULL,NULL,"/tree/cover",true,&target));
    assert(target.dentry==underlay.dentry);
    uint64_t mount_id=0;
    assert(!nas_vfs_mount_view_register_private(view,&target,&private_fs,&mount_id));
    assert(mount_id && mount_id!=underlay.mount_id);
    assert(!nas_fs_lookup_path_in_view(peer,NULL,NULL,"/tree/cover",true,&result));
    assert(result.dentry==underlay.dentry && !nas_vfs_path_put(&result));
    assert(!nas_fs_lookup_path_in_view(view,NULL,NULL,"/tree/cover",true,&result));
    assert(result.mount_id==mount_id && result.dentry!=underlay.dentry);
    unsigned deletes=delete_events;
    assert(nas_vfs_unlink_child(&top,"cover",0x200)==-EBUSY);
    assert(nas_vfs_rename_child_with_intent(&top,"cover",&top,"new",0,false)==-EBUSY);
    assert(nas_vfs_rename_child_with_intent(rootpath,"tree",rootpath,"moved",0,false)==-EBUSY);
    /* Replacing the cover is also blocked, not just moving it directly. */
    assert(!nas_vfs_mkdir_child(&top,"other",0755));
    assert(nas_vfs_rename_child_with_intent(&top,"other",&top,"cover",0,false)==-EBUSY);
    assert(delete_events==deletes);
    struct nas_fs_node parent={0},actual={0};
    assert(!nas_vfs_path_node(&top,&parent));
    assert(!parent.filesystem->lookup_child(&parent,"cover",&actual));
    assert(actual.ino==ino(&underlay));
    assert(!nas_vfs_unlink_child(&top,"other",0x200));
    assert(nas_vfs_mount_view_unregister_private(view,&private_fs,mount_id)==-EBUSY);
    assert(!nas_vfs_path_put(&result));
    assert(!nas_vfs_mount_view_unregister_private(view,&private_fs,mount_id));
    assert(!nas_fs_lookup_path_in_view(view,NULL,NULL,"/tree/cover",true,&result));
    assert(result.dentry==underlay.dentry && !nas_vfs_path_put(&result));
    assert(!nas_vfs_path_put(&target) && !nas_vfs_path_put(&underlay));
    assert(view->refs==1 && peer->refs==1);
    nas_vfs_mount_view_put(peer);
    nas_vfs_mount_view_put(view);
    assert(!nas_vfs_unlink_child(&top,"cover",0x200));
    assert(!nas_vfs_path_put(&top));
    assert(!nas_vfs_unlink_child(rootpath,"tree",0x200));
    puts("[LWEXT4 PRIVATE CHECKED COVER PASS] separate attachment, active guards, real teardown");
}

int main(int argc,char **argv) {
    assert(argc==2);
    FILE *file=fopen(argv[1],"rb");
    assert(file && !fseek(file,0,SEEK_END));
    long bytes=ftell(file);
    assert(bytes>0 && !fseek(file,0,SEEK_SET));
    void *image=malloc((size_t)bytes);
    assert(image && fread(image,1,(size_t)bytes,file)==(size_t)bytes);
    assert(!fclose(file));
    defaults_ready=true;
    struct nas_lwext4_mount ctx={0};
    int rc=nas_lwext4_ramdisk_mount_mode(&ctx,"native-ext4","native-ext4",
                                      "/",image,bytes,true);
    if(rc)fprintf(stderr,"mount rc=%d\n",rc);
    assert(!rc);
    struct nas_vfs_path rootpath={0};
    assert(!nas_vfs_path_root(&rootpath));
    assert(!nas_vfs_mkdir_child(&rootpath,"src",0755));
    assert(!nas_vfs_mkdir_child(&rootpath,"dst",0755));
    struct nas_vfs_path source=open_edge(&rootpath,"src");
    struct nas_vfs_path victim=open_edge(&rootpath,"dst");
    uint64_t source_ino=ino(&source),victim_ino=ino(&victim);
    struct nas_vfs_path lookup={0};
    struct nas_vfs_dirent entry;
    char spelling[256];
    fault=SOURCE_FAIL;
    assert(nas_vfs_rename_child_with_intent(&rootpath,"src",&rootpath,"dst",0,false)==-EIO);
    fault=OFF;
    assert(faults==1 && undo_calls==1);
    lookup=open_edge(&rootpath,"dst");
    assert(lookup.dentry==victim.dentry && ino(&lookup)==victim_ino);
    assert(!nas_vfs_path_put(&lookup));
    assert(!nas_vfs_path_parent(&victim,NULL,&lookup));
    assert(!nas_vfs_path_put(&lookup));
    assert(nas_vfs_path_read_dir(&victim,0,&entry,1)==1);
    fault=DOUBLE_FAIL;
    assert(nas_vfs_rename_child_with_intent(&rootpath,"src",&rootpath,"dst",0,false)==-EIO);
    fault=OFF;
    assert(faults==3 && undo_calls==2);
    assert(nas_vfs_path_lookup_child(&rootpath,"dst",&lookup)==-ENOENT);
    assert(nas_vfs_path_parent(&victim,NULL,&lookup)==-ENOENT);
    assert(nas_vfs_path_read_dir(&victim,0,&entry,1)==-ENOENT);
    assert(nas_vfs_path_string(&victim,spelling)==-ENOENT);
    assert(ino(&victim)==victim_ino);
    lookup=open_edge(&rootpath,"src");
    assert(lookup.dentry==source.dentry && ino(&lookup)==source_ino);
    assert(!nas_vfs_path_put(&lookup));
    assert(!nas_vfs_mkdir_child(&rootpath,"dst",0755));
    lookup=open_edge(&rootpath,"dst");
    assert(lookup.dentry!=victim.dentry && ino(&lookup)!=victim_ino);
    assert(!nas_vfs_path_put(&lookup));
    assert(!nas_vfs_path_put(&victim));
    assert(!nas_vfs_path_put(&source));
    assert(!nas_vfs_unlink_child(&rootpath,"src",0x200));
    assert(!nas_vfs_unlink_child(&rootpath,"dst",0x200));

    assert(!nas_vfs_create_child(&rootpath,"src",0644));
    assert(!nas_vfs_create_child(&rootpath,"dst",0644));
    source=open_edge(&rootpath,"src");
    victim=open_edge(&rootpath,"dst");
    byte_at(&source,true,0x31);
    byte_at(&victim,true,0x7a);
    fault=SOURCE_MOVED;
    assert(nas_vfs_rename_child_with_intent(&rootpath,"src",&rootpath,"dst",0,false)==-EIO);
    fault=OFF;
    assert(faults==4 && undo_calls==2);
    assert(nas_vfs_path_lookup_child(&rootpath,"src",&lookup)==-ENOENT);
    lookup=open_edge(&rootpath,"dst");
    assert(lookup.dentry!=source.dentry && lookup.dentry!=victim.dentry);
    assert(ino(&lookup)==ino(&source) && ino(&lookup)!=ino(&victim));
    assert(nas_vfs_path_string(&source,spelling)==-ENOENT);
    assert(nas_vfs_path_string(&victim,spelling)==-ENOENT);
    byte_at(&lookup,false,0x31);
    byte_at(&source,false,0x31);
    byte_at(&victim,false,0x7a);
    assert(!nas_vfs_path_put(&lookup));
    assert(!nas_vfs_path_put(&victim));
    assert(!nas_vfs_path_put(&source));
    unlink_contract(&ctx,&rootpath);
    lookup_contract(&rootpath);
    task_view_contract(&rootpath);
    ext4_private_cover_contract(&rootpath);
    assert(!nas_vfs_path_put(&rootpath));
    assert(!nas_lwext4_ramdisk_unmount(&ctx));
    assert(dentry_live==NULL);
    for(struct inode_lease_chunk *chunk=lease_chunks;chunk;chunk=chunk->next)
        for(unsigned i=0;i<sizeof(chunk->slots)/sizeof(chunk->slots[0]);i++)
            assert(!chunk->slots[i].refs);
    free(image);
    puts("[LWEXT4 RENAME RECONCILE PASS] clean rollback, double failure, and error after actual move");
}
