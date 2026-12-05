/* Real VFS, RAM block device and vendor ext4. Only selected vendor
 * rename return boundaries are fault injected; namespace/data uses ext4. */
#define main unused_namei_fixture_main
#include "vfs-mount-view-namei-contract.c"
#undef main
#include "../ports/lwext4/guest_vfs.h"
#include <ext4.h>
#include <string.h>
void nas_inotify_erase_node(const struct nas_fs_node *node) {assert(node);}
uint32_t nas_inotify_rename_cookie(void) {abort();}

uint64_t nas_hhdm_offset(void) {abort();}
uint64_t nas_frame_alloc(void) {abort();}
bool nas_frame_get(uint64_t pa) {(void)pa;abort();}
bool nas_frame_put(uint64_t pa) {(void)pa;abort();}
uint64_t nas_arch_monotonic_ns(void) {return 5000000000ULL;}
bool nas_time_realtime_ns(uint64_t *now) {*now=5000000000ULL;return true;}

static enum { OFF, SOURCE_FAIL, DOUBLE_FAIL, SOURCE_MOVED } fault;
static unsigned faults,undo_calls;
int __real_ext4_dir_mv(const char *,const char *);
int __real_ext4_frename(const char *,const char *);

static int fault_move(int (*real)(const char *,const char *),
                      const char *from,const char *to) {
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
    assert(!nas_vfs_path_put(&rootpath));
    assert(!nas_lwext4_ramdisk_unmount(&ctx));
    assert(dentry_live==NULL);
    for(struct inode_lease_chunk *chunk=lease_chunks;chunk;chunk=chunk->next)
        for(unsigned i=0;i<sizeof(chunk->slots)/sizeof(chunk->slots[0]);i++)
            assert(!chunk->slots[i].refs);
    free(image);
    puts("[LWEXT4 RENAME RECONCILE PASS] clean rollback, double failure, and error after actual move");
}
