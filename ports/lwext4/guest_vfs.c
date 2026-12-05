/* Real upstream ext4 inode -> NaSeed VFS, independent of physical drivers.
 * Ext4 inode numbers (not pathname lookups) identify open files for reads. */
#include "guest_vfs.h"
#ifdef NAS_ENABLE_M180_FS_USER_IRQ
#include "../../kernel/fs/broker.h"
#endif
#include "../../kernel/fs/lookup.h"
#include "../../kernel/errno.h"
#include "../../kernel/lib/string.h"
#include "../../kernel/time/clock.h"
#include "../../kernel/arch/arch.h"
#include "../../kernel/mm/frame.h"
#include "../../kernel/mm/heap.h"
#include <ext4.h>
#include <ext4_dir.h>
#include <ext4_fs.h>
#include <ext4_inode.h>
#include <ext4_types.h>
#include <stddef.h>
#include <stdint.h>
#define EXT4_ORPHAN_DIRECTORY ".naseed-orphans"
static const char orphan_digits[]="0123456789abcdef";
/* The M191 physical-root exit gate must distinguish a live inode lease,
 * VFS attachment pin, upstream journal error and physical final flush.
 * Diagnostics never change ownership or downgrade a failed unmount. */
static int ext_unmount_issue(const char *stage,int rc) {
#if defined(NAS_ENABLE_M191_ALPINE_ROOT) || defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    if(rc) {
        extern void nas_print(const char *);
        extern void nas_dec(uint64_t);
        nas_print("[M191 EXT4 UNMOUNT ERROR] ");nas_print(stage);
        nas_print(" errno=");nas_dec((uint64_t)(rc<0?-rc:rc));
        nas_print("\n");
    }
#else
    (void)stage;
#endif
    return rc;
}
/* Directory offsets are disposable accelerator hints only. A failed VFS
 * mutation may have partly changed vendor state, so invalidate BEFORE it. */
static void ext_namespace_changed(struct nas_lwext4_mount *ctx) {
    if(!ctx)return;
    if(++ctx->namespace_epoch==0) {
        ctx->directory_hint=(struct nas_lwext4_dir_hint){0};
        ctx->namespace_epoch=1;
    }
}
static bool ext_reserved_root(const struct nas_lwext4_mount *ctx,
                              uint64_t parent,const char *name) {
    return ctx && parent==ctx->root_ino &&
           !strcmp(name,EXT4_ORPHAN_DIRECTORY);
}
static void ext_orphan_name(char name[19],uint32_t ino,uint32_t serial,
                            bool is_dir) {
    name[0]=is_dir?'d':'o';name[9]='-';name[18]=0;
    for(unsigned i=0;i<8;i++) {
        name[1+i]=orphan_digits[(ino>>(28-4*i))&15U];
        name[10+i]=orphan_digits[(serial>>(28-4*i))&15U];
    }
}
static bool ext_orphan_record(const uint8_t *name,unsigned n) {
    if(n!=18 || (name[0]!='o' && name[0]!='d') ||
       name[9]!='-')return false;
    for(unsigned i=1;i<18;i++) {
        if(i==9)continue;
        if(!((name[i]>='0' && name[i]<='9') ||
             (name[i]>='a' && name[i]<='f')))return false;
    }
    return true;
}
static int ext_orphan_path(const struct nas_lwext4_mount *ctx,
                           uint32_t ino,uint32_t serial,bool is_dir,
                           char path[256]) {
    char name[19];
    ext_orphan_name(name,ino,serial,is_dir);
    return nas_vfs_join_child(ctx->orphan_dir,name,path);
}
/* The original ext4 inode has 128-byte legacy timestamps and optional
 * Linux extra fields (nanoseconds). Never touch an extra field on a short
 * inode. The VFS supplies UTIME_NOW/OMIT as resolved ns + set booleans. */
static bool ext_has_time_extra(const struct nas_lwext4_mount *ctx,
                               struct ext4_inode *inode,size_t field) {
    size_t bytes=ext4_get16(ctx->upstream_super,inode_size);
    size_t extra=ext4_inode_get_extra_isize(ctx->upstream_super,inode);
    return bytes>=field+4 && extra>=field+4-EXT4_GOOD_OLD_INODE_SIZE;
}
static uint32_t ext_time_nsec(const struct nas_lwext4_mount *ctx,
                              struct ext4_inode *inode,size_t field) {
    if(!ext_has_time_extra(ctx,inode,field))return 0;
    uint32_t stored=0;
    memcpy(&stored,(const uint8_t *)inode+field,sizeof(stored));
    return to_le32(stored)>>2;
}
static int ext_set_time(const struct nas_lwext4_mount *ctx,
                        struct ext4_inode *raw,char which,uint64_t ns) {
    uint64_t seconds=ns/NAS_NSEC_PER_SEC;
    if(seconds>UINT32_MAX)return -EOVERFLOW;
    uint32_t s=(uint32_t)seconds;
    uint32_t extra=(uint32_t)(ns%NAS_NSEC_PER_SEC)<<2;
    switch(which) {
    case 'a':
        ext4_inode_set_access_time(raw,s);
        if(ext_has_time_extra(ctx,raw,offsetof(struct ext4_inode,atime_extra)))
            raw->atime_extra=to_le32(extra);
        return 0;
    case 'm':
        ext4_inode_set_modif_time(raw,s);
        if(ext_has_time_extra(ctx,raw,offsetof(struct ext4_inode,mtime_extra)))
            raw->mtime_extra=to_le32(extra);
        return 0;
    case 'c':
        ext4_inode_set_change_inode_time(raw,s);
        if(ext_has_time_extra(ctx,raw,offsetof(struct ext4_inode,ctime_extra)))
            raw->ctime_extra=to_le32(extra);
        return 0;
    }
    return -EINVAL;
}
static uint64_t ext_now_ns(void) {
    uint64_t now=0;
    return nas_time_realtime_ns(&now)?now:nas_arch_monotonic_ns();
}
static int ext_touch_ctime(const struct nas_lwext4_mount *ctx,
                           struct ext4_inode *raw,uint64_t now) {
    uint64_t previous=(uint64_t)ext4_inode_get_change_inode_time(raw)*
                      NAS_NSEC_PER_SEC +
        ext_time_nsec(ctx,raw,offsetof(struct ext4_inode,ctime_extra));
    return ext_set_time(ctx,raw,'c',now>previous?now:previous+(previous<UINT64_MAX));
}
static int ext_metadata_ref(const struct nas_fs_node *node,
                            struct nas_lwext4_mount **mounted,
                            struct ext4_inode_ref *ref) {
    if(!node || !node->mount || !node->mount->private_data ||
       !node->ino || node->ino>UINT32_MAX)return -ESTALE;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted || !ctx->device.ext.fs || !ctx->upstream_super)
        return -ENODEV;
    if(node->mount->read_only || ctx->device.ext.fs->read_only)return -EROFS;
    int rc=ext4_fs_get_inode_ref(ctx->device.ext.fs,(uint32_t)node->ino,ref);
    if(rc)return -rc;
    *mounted=ctx;
    return 0;
}
/* The vendor's ext4_inode_get/set_{u,g}id access only i_uid/i_gid (16 bits).
 * Linux and Hurd ext4 store the other 16 bits in OS-dependent inode tail
 * fields. Keep complete POSIX ownership in the existing VFS adapter, not a
 * second pathname API or a fork of the pinned vendor source. Filesystems
 * with an unknown creator OS cannot represent a high UID/GID safely. */
static bool ext_owner_high_supported(const struct nas_lwext4_mount *ctx) {
    uint32_t os=ext4_get32(ctx->upstream_super,creator_os);
    return os==EXT4_SUPERBLOCK_OS_LINUX || os==EXT4_SUPERBLOCK_OS_HURD;
}
static uint32_t ext_owner_id(const struct nas_lwext4_mount *ctx,
                             const struct ext4_inode *raw,bool group) {
    uint32_t low=to_le16(group?raw->gid:raw->uid);
    if(!ext_owner_high_supported(ctx))return low;
    uint32_t os=ext4_get32(ctx->upstream_super,creator_os);
    uint16_t high=os==EXT4_SUPERBLOCK_OS_HURD ?
        (group?raw->osd2.hurd2.gid_high:raw->osd2.hurd2.uid_high) :
        (group?raw->osd2.linux2.gid_high:raw->osd2.linux2.uid_high);
    return low|((uint32_t)to_le16(high)<<16);
}
static void ext_set_owner_id(const struct nas_lwext4_mount *ctx,
                             struct ext4_inode *raw,uint32_t value,bool group) {
    if(group)raw->gid=to_le16((uint16_t)value);
    else raw->uid=to_le16((uint16_t)value);
    uint16_t high=to_le16((uint16_t)(value>>16));
    switch(ext4_get32(ctx->upstream_super,creator_os)) {
    case EXT4_SUPERBLOCK_OS_HURD:
        if(group)raw->osd2.hurd2.gid_high=high;
        else raw->osd2.hurd2.uid_high=high;
        break;
    case EXT4_SUPERBLOCK_OS_LINUX:
        if(group)raw->osd2.linux2.gid_high=high;
        else raw->osd2.linux2.uid_high=high;
        break;
    }
}
/* A directory entry already supplies the true inode number. Read metadata
 * through the SAME original ext4_fs_get_inode_ref API used by getattr;
 * do not reconstruct a pathname and ask upstream to walk it again. This
 * also keeps all inode identity independent of rename/hardlink aliases. */
static int ext_snapshot_inode(struct nas_lwext4_mount *ctx,uint32_t ino,
                              struct nas_fs_node *out) {
    if(!ctx || !ctx->mounted || !ctx->device.ext.fs || !ctx->upstream_super ||
       !ino || !out)return -ENODEV;
    struct ext4_inode_ref ref={0};
    int rc=ext4_fs_get_inode_ref(ctx->device.ext.fs,ino,&ref);
    if(rc)return -rc;
    struct ext4_inode *raw=ref.inode;
    uint32_t mode=ext4_inode_get_mode(ctx->upstream_super,raw);
    *out=(struct nas_fs_node){
        .inode=(const void *)(uintptr_t)ino,
        .ino=ino,.nlink=ext4_inode_get_links_cnt(raw),
        .uid=ext_owner_id(ctx,raw,false),.gid=ext_owner_id(ctx,raw,true),
        .atime_sec=ext4_inode_get_access_time(raw),
        .mtime_sec=ext4_inode_get_modif_time(raw),
        .ctime_sec=ext4_inode_get_change_inode_time(raw),
        .atime_nsec=ext_time_nsec(ctx,raw,offsetof(struct ext4_inode,atime_extra)),
        .mtime_nsec=ext_time_nsec(ctx,raw,offsetof(struct ext4_inode,mtime_extra)),
        .ctime_nsec=ext_time_nsec(ctx,raw,offsetof(struct ext4_inode,ctime_extra)),
        .mode=mode,.size=ext4_inode_get_size(ctx->upstream_super,raw),
        .is_dir=(mode&0170000U)==0040000U,
        .is_symlink=(mode&0170000U)==0120000U
    };
    rc=ext4_fs_put_inode_ref(&ref);
    return rc ? -rc : 0;
}
/* Linux statfs/fstatfs are superblock queries, not inode/path operations.
 * Query the real, live upstream mount instead of returning EOPNOTSUPP for
 * every persistent inode (apk requires fstatfs for its cache and database).
 * In particular, f_bavail excludes ext4's reserved blocks even though
 * f_bfree includes them; values must reflect allocations after mount. */
static int ext_statfs(const struct nas_fs_node *node,
                      struct nas_vfs_statfs *out) {
    if(!node || !node->mount || !node->mount->private_data || !out)
        return -EINVAL;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted || !ctx->upstream_super || !ctx->upstream_mount)
        return -ENODEV;
    struct ext4_mount_stats stats={0};
    int rc=ext4_mount_point_stats(ctx->upstream_prefix,&stats);
    if(rc)return -rc;
    if(!stats.block_size || stats.free_blocks_count>stats.blocks_count ||
       stats.free_inodes_count>stats.inodes_count)return -EIO;
    uint64_t reserved=ext4_get32(ctx->upstream_super,reserved_blocks_count_lo);
    reserved|=(uint64_t)ext4_get32(ctx->upstream_super,reserved_blocks_count_hi)<<32;
    *out=(struct nas_vfs_statfs){
        .magic=0xef53U, /* Linux EXT4_SUPER_MAGIC */
        .block_size=stats.block_size,
        .blocks=stats.blocks_count,
        .free_blocks=stats.free_blocks_count,
        .available_blocks=stats.free_blocks_count>reserved ?
                          stats.free_blocks_count-reserved : 0,
        .files=stats.inodes_count,
        .free_files=stats.free_inodes_count,
        .fragment_size=stats.block_size,
        .name_max=255
    };
    return 0;
}
static int ext_lookup_root(const struct nas_vfs_mount *vfs,
                           struct nas_fs_node *out) {
    if(!vfs || !vfs->private_data || !out)return -EINVAL;
    struct nas_lwext4_mount *ctx=vfs->private_data;
    return ext_snapshot_inode(ctx,ctx->root_ino,out);
}
/* ext4 lookup is now directly beneath a directory inode. Upstream ext4
 * owns directory iteration and inode loading; the VFS never passes a
 * reconstructed absolute pathname to this callback. */
static int ext_directory_path(const struct nas_fs_node *node,char absolute[256]);
static int ext_lookup_child(const struct nas_fs_node *parent,const char *name,
                            struct nas_fs_node *out) {
    if(!parent || !parent->is_dir || !parent->mount || !name || !name[0] ||
       !out || !parent->ino || parent->ino>UINT32_MAX)return -ENOTDIR;
    struct nas_lwext4_mount *ctx=parent->mount->private_data;
    if(!ctx || !ctx->mounted || !ctx->upstream_mount ||
       !ctx->device.ext.fs || !ctx->upstream_super)return -ENODEV;
    if(ext_reserved_root(ctx,parent->ino,name))return -ENOENT;
    size_t len=strlen(name);
    if(len>255)return -ENAMETOOLONG;
    /* The nullable ext4_dir_entry_next() API collapses I/O failures into
     * end of directory. In namei this could authorize creating a name that
     * already exists. Use the read-only iterator under the normal VFS
     * operation serialization and preserve both iteration and cleanup errors. */
    struct ext4_inode_ref ref={0};
    int rc=ext4_fs_get_inode_ref(ctx->device.ext.fs,(uint32_t)parent->ino,&ref);
    if(rc)return -rc;
    uint32_t number=0;
    if((ext4_inode_get_mode(ctx->upstream_super,ref.inode)&0170000U)!=0040000U)
        rc=ENOTDIR;
    else {
        struct ext4_dir_iter it={0};
        rc=ext4_dir_iterator_init(&it,&ref,0);
        while(!rc && it.curr) {
            if(!ext4_dir_en_get_entry_len(it.curr)) {
                rc=EIO;
                break;
            }
            uint32_t ino=ext4_dir_en_get_inode(it.curr);
            if(ino && ext4_dir_en_get_name_len(ctx->upstream_super,it.curr)==len &&
               !memcmp(it.curr->name,name,len)) {
                number=ino;
                break;
            }
            rc=ext4_dir_iterator_next(&it);
        }
        int fini=ext4_dir_iterator_fini(&it);
        if(!rc)rc=fini;
    }
    int put=ext4_fs_put_inode_ref(&ref);
    if(!rc)rc=put;
    if(rc)return -rc;
    if(!number)return -ENOENT;
    return ext_snapshot_inode(ctx,number,out);
}
static int ext_readlink_node(const struct nas_fs_node *node,char target[256]) {
    if(!node || !node->mount || !node->mount->private_data ||
       !target)return -EINVAL;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted || !ctx->upstream_mount)return -ENODEV;
    if(!node->ino || node->ino>UINT32_MAX)return -ESTALE;
    if((node->mode&0170000U)!=0120000U)return -EINVAL;
    /* Original lwext4 ext4_fread accepts a known inode and handles both
     * inline (<60 byte) and block-backed symlink storage. ext4_readlink
     * instead reopens a GLOBAL pathname and would fail after rename, or
     * worse follow a recycled name. Do not modify the vendor library. */
    if(node->size>=256)return -ENAMETOOLONG;
    ext4_file f={.mp=ctx->upstream_mount,.inode=(uint32_t)node->ino,
                 .fsize=node->size,.fpos=0,.flags=O_RDONLY};
    size_t length=0;
    int e=ext4_fread(&f,target,255,&length);
    if(e)return -e;
    if(length>=256)return -ENAMETOOLONG;
    target[length]=0;
    return (int)length;
}
static int64_t ext_read_inode(const struct nas_fs_node *node,
                              uint64_t offset,uint8_t *dst,uint64_t length) {
    if(!node || !node->mount || !node->mount->private_data)return -EINVAL;
    if(node->is_dir)return -EISDIR;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted || !ctx->upstream_mount)return -ENODEV;
    if(!length)return 0;
    if(!dst || offset>INT64_MAX)return -EINVAL;
    /* Read against live mount+inode size, NOT the pathname lookup snapshot:
     * a second independently opened File may have grown or truncated it. */
    uint64_t size=nas_vfs_node_size(node);
    if(offset>=size)return 0;
    if(length>size-offset)length=size-offset;
    if(length>SIZE_MAX)length=SIZE_MAX;
    /* ext4_fread uses the live inode ID and upstream mount. The temporary
     * handle is positional: no shared File offset and NO reopening a path
     * after rename. This is safe while the VFS File pins its mount. */
    ext4_file file={
        .mp=ctx->upstream_mount,
        .inode=(uint32_t)(uintptr_t)node->inode,
        .fsize=size,.fpos=offset,.flags=O_RDONLY
    };
    size_t obtained=0;
    int e=ext4_fread(&file,dst,(size_t)length,&obtained);
    return e ? -e : (int64_t)obtained;
}
/* A read-only MAP_SHARED file has an inode-owned physical page cache.
 * Independent processes share the SAME frame; ordinary write(2) mutates
 * those cached bytes after the upstream filesystem commits the write.
 * Deliberately do not offer writable shared mappings until this provider
 * has a dirty/writeback implementation: a private snapshot would violate
 * Linux MAP_SHARED semantics. Single-CPU ownership matches VFS leases. */
#define EXT_SHARED_PAGE_BYTES 4096ULL
struct nas_lwext4_shared_page {
    struct nas_lwext4_shared_page *next;
    uint64_t index,pa;
    uint32_t ino;
};
static struct nas_lwext4_shared_page *ext_shared_find(
    struct nas_lwext4_mount *ctx,uint32_t ino,uint64_t index) {
    for(struct nas_lwext4_shared_page *page=ctx->shared_pages;
        page;page=page->next)
        if(page->ino==ino && page->index==index)return page;
    return NULL;
}
static int ext_acquire_readonly_shared_page(
    const struct nas_fs_node *node,uint64_t offset,uint64_t *owned) {
    if(!owned)return -EINVAL;
    *owned=0;
    if(!node || !node->mount || !node->mount->private_data ||
       !node->ino || node->ino>UINT32_MAX || node->is_dir ||
       (offset&(EXT_SHARED_PAGE_BYTES-1)))return -EINVAL;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted)return -ENODEV;
    if(offset>=nas_vfs_node_size(node))return -EFAULT;
    uint32_t ino=(uint32_t)node->ino;
    uint64_t index=offset/EXT_SHARED_PAGE_BYTES;
    struct nas_lwext4_shared_page *cached=ext_shared_find(ctx,ino,index);
    if(cached) {
        if(!nas_frame_get(cached->pa))return -EIO;
        *owned=cached->pa;
        return 0;
    }
    struct nas_lwext4_shared_page *entry=nas_heap_alloc(sizeof(*entry));
    if(!entry)return -ENOMEM;
    uint64_t pa=nas_frame_alloc();
    if(!pa) { (void)nas_heap_free(entry);return -ENOMEM; }
    uint8_t *bytes=(uint8_t *)(uintptr_t)(nas_hhdm_offset()+pa);
    memset(bytes,0,EXT_SHARED_PAGE_BYTES);
    int64_t got=ext_read_inode(node,offset,bytes,EXT_SHARED_PAGE_BYTES);
    if(got<=0 || got>EXT_SHARED_PAGE_BYTES) {
        (void)nas_frame_put(pa);
        (void)nas_heap_free(entry);
        return got<0?(int)got:-EIO;
    }
    if(!nas_frame_get(pa)) {
        (void)nas_frame_put(pa);
        (void)nas_heap_free(entry);
        return -EIO;
    }
    *entry=(struct nas_lwext4_shared_page){
        .next=ctx->shared_pages,.index=index,.pa=pa,.ino=ino
    };
    ctx->shared_pages=entry;
    *owned=pa;
    return 0;
}
static int ext_readonly_shared_resident(
    const struct nas_fs_node *node,uint64_t offset) {
    if(!node || !node->mount || !node->mount->private_data ||
       !node->ino || node->ino>UINT32_MAX || node->is_dir ||
       (offset&(EXT_SHARED_PAGE_BYTES-1)))return -EINVAL;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted)return -ENODEV;
    return ext_shared_find(ctx,(uint32_t)node->ino,
                           offset/EXT_SHARED_PAGE_BYTES)!=NULL;
}
/* A write through a normal File must be immediately visible to every
 * existing readonly-shared PTE of that inode, including aliases and fork. */
static void ext_shared_mirror_write(struct nas_lwext4_mount *ctx,uint32_t ino,
                                    uint64_t offset,const uint8_t *src,
                                    uint64_t length) {
    uint64_t end=offset+length;
    for(struct nas_lwext4_shared_page *p=ctx->shared_pages;p;p=p->next) {
        if(p->ino!=ino)continue;
        uint64_t begin=p->index*EXT_SHARED_PAGE_BYTES;
        if(begin>=end || begin+EXT_SHARED_PAGE_BYTES<=offset)continue;
        uint64_t first=begin>offset?begin:offset;
        uint64_t last=begin+EXT_SHARED_PAGE_BYTES<end ?
                      begin+EXT_SHARED_PAGE_BYTES:end;
        memcpy((uint8_t *)(uintptr_t)(nas_hhdm_offset()+p->pa)+first-begin,
               src+first-offset,(size_t)(last-first));
    }
}
/* Shrink revokes cached pages past new EOF and zeros the partial tail.
 * Generic VFS simultaneously invalidates resident user PTEs on truncate;
 * each leaf retains its own frame reference until MM has dropped it. */
static void ext_shared_shrink(struct nas_lwext4_mount *ctx,uint32_t ino,
                              uint64_t length) {
    struct nas_lwext4_shared_page **cursor=&ctx->shared_pages;
    while(*cursor) {
        struct nas_lwext4_shared_page *page=*cursor;
        uint64_t start=page->index*EXT_SHARED_PAGE_BYTES;
        if(page->ino==ino && start>=length) {
            *cursor=page->next;
            if(!nas_frame_put(page->pa))__builtin_trap();
            (void)nas_heap_free(page);
            continue;
        }
        if(page->ino==ino && start<length &&
           length-start<EXT_SHARED_PAGE_BYTES) {
            memset((uint8_t *)(uintptr_t)(nas_hhdm_offset()+page->pa)+
                   length-start,0,(size_t)(EXT_SHARED_PAGE_BYTES-(length-start)));
        }
        cursor=&page->next;
    }
}
static void ext_shared_drop_inode(struct nas_lwext4_mount *ctx,uint32_t ino) {
    struct nas_lwext4_shared_page **cursor=&ctx->shared_pages;
    while(*cursor) {
        struct nas_lwext4_shared_page *page=*cursor;
        if(page->ino==ino) {
            *cursor=page->next;
            if(!nas_frame_put(page->pa))__builtin_trap();
            (void)nas_heap_free(page);
        } else cursor=&page->next;
    }
}
/* Upstream lwext4 leaves timestamps zero on create/write. Initialize new
 * inodes and update real modifications in this adapter so original gzip,
 * tar and stat see an actual kernel clock, not a permanent 1970 timestamp.
 * Keep operations keyed by the stable inode even after a directory rename. */
static int ext_record_write_time(struct nas_lwext4_mount *ctx,uint32_t ino,
                                  bool newly_created) {
    uint64_t now=ext_now_ns();
    if(now/NAS_NSEC_PER_SEC>UINT32_MAX)return -EOVERFLOW;
    struct nas_fs_node node={.mount=&ctx->mount,.ino=ino};
    struct ext4_inode_ref ref={0};
    struct nas_lwext4_mount *actual=NULL;
    int rc=ext_metadata_ref(&node,&actual,&ref);
    if(rc)return rc;
    if(newly_created)rc=ext_set_time(ctx,ref.inode,'a',now);
    /* The firmware clock may have coarser resolution than a rapid GNU Make
     * edit loop. Guarantee successive writes move mtime forward just as
     * the existing tmpfs timestamp provider does. */
    uint64_t previous=(uint64_t)ext4_inode_get_modif_time(ref.inode)*
                      NAS_NSEC_PER_SEC +
        ext_time_nsec(ctx,ref.inode,offsetof(struct ext4_inode,mtime_extra));
    uint64_t modified=now>previous?now:previous+(previous<UINT64_MAX);
    if(!rc)rc=ext_set_time(ctx,ref.inode,'m',modified);
    if(!rc)rc=ext_touch_ctime(ctx,ref.inode,now);
    if(!rc)ref.dirty=true;
    int put=ext4_fs_put_inode_ref(&ref);
    return rc?rc:(put?-put:0);
}
/* A directory is an inode too: changing one of its dentries changes its
 * mtime AND ctime, even if no file data was written. Use the existing live
 * inode metadata writer, never a pathname-based mode/time setter. The
 * upstream namespace operation has already committed when this is called:
 * returning an error now would falsely tell a caller that create/unlink or
 * rename failed and could encourage a destructive retry. This is best-effort
 * post-commit metadata until upstream exposes an atomic namespace/mtime
 * transaction; sync/fsync still independently checks flush durability. */
static void ext_note_directory_change(const struct nas_fs_node *directory) {
    if(!directory || !directory->mount || !directory->mount->private_data ||
       !directory->ino || directory->ino>UINT32_MAX)return;
    (void)ext_record_write_time(directory->mount->private_data,
                                (uint32_t)directory->ino,false);
}
static void ext_note_renamed_directories(const struct nas_fs_node *old_parent,
                                         const struct nas_fs_node *new_parent) {
    ext_note_directory_change(old_parent);
    if(old_parent->ino!=new_parent->ino)
        ext_note_directory_change(new_parent);
}
/* Linking and renaming a live inode alter its identity metadata (ctime),
 * not its file-data mtime. The reference stays stable through all aliases. */
static void ext_note_inode_change(struct nas_lwext4_mount *ctx,uint32_t ino) {
    if(!ctx || !ino)return;
    struct nas_fs_node node={.mount=&ctx->mount,.ino=ino};
    struct ext4_inode_ref ref={0};
    struct nas_lwext4_mount *actual=NULL;
    if(ext_metadata_ref(&node,&actual,&ref))return;
    if(!ext_touch_ctime(ctx,ref.inode,ext_now_ns()))ref.dirty=true;
    (void)ext4_fs_put_inode_ref(&ref);
}
/* Inode-relative write: no pathname reopen after rename. The VFS enforces
 * per-mount write policy. Guest boot remains read-only by default. */
static int ext_resize_inode(const struct nas_fs_node *node,uint64_t length);
static int64_t ext_write_inode(const struct nas_fs_node *node,uint64_t offset,
                               const uint8_t *src,uint64_t length) {
    if(!node || !node->mount || !node->mount->private_data)return -EINVAL;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted || !ctx->upstream_mount)return -ENODEV;
    if(node->is_dir)return -EISDIR;
    if(!src && length)return -EFAULT;
    if(length>SIZE_MAX || offset>INT64_MAX || length>INT64_MAX-offset)
        return -EFBIG;
    if(!length)return 0;
    /* Genuine GNU as/ld seek past a newly-created ELF's header and fill it
     * later. Pinned upstream lwext4 does NOT implement sparse writes: for
     * a zero-length inode its ext4_fs_init_inode_dblk_idx returns block 0.
     * A direct nonaligned fwrite(offset>EOF) consequently writes object
     * bytes to PHYSICAL LBA 0, destroying the ext4 superblock. Reuse this
     * provider's existing zero-filling truncate-growth path to allocate
     * the hole first; never patch upstream lwext4 or special-case ELF. */
    uint64_t current_size=nas_vfs_node_size(node);
    if(offset>current_size) {
        int rc=ext_resize_inode(node,offset);
        if(rc)return rc;
    }
    ext4_file file={
        .mp=ctx->upstream_mount,.inode=(uint32_t)(uintptr_t)node->inode,
        .fsize=nas_vfs_node_size(node),.fpos=offset,.flags=O_WRONLY
    };
    size_t written=0;
    int rc=ext4_fwrite(&file,src,(size_t)length,&written);
    if(rc)return -rc;
    if(written) {
        ext_shared_mirror_write(ctx,(uint32_t)node->ino,offset,src,(uint64_t)written);
        rc=ext_record_write_time(ctx,(uint32_t)node->ino,false);
        if(rc)return rc;
    }
    return (int64_t)written;
}
static int ext_resize_inode(const struct nas_fs_node *node,uint64_t length) {
    if(!node || !node->mount || !node->mount->private_data)return -EINVAL;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted || !ctx->upstream_mount)return -ENODEV;
    uint64_t old_size=nas_vfs_node_size(node);
    ext4_file f={.mp=ctx->upstream_mount,
                 .inode=(uint32_t)(uintptr_t)node->inode,
                 .fsize=old_size,.flags=O_RDWR};
    /* Upstream ext4_ftruncate is shrink-only: it returns EOK without
     * extending i_size. Linux ftruncate(grow) MUST expose zero-filled
     * bytes and the requested new length. Materialize zeros through the
     * same inode-relative upstream write API until sparse allocation is
     * provided by the filesystem; never lie to VFS about persisted size. */
    if(length<=old_size) {
        int rc=ext4_ftruncate(&f,length);
        if(rc)return -rc;
        if(length<old_size)ext_shared_shrink(ctx,(uint32_t)node->ino,length);
        return length==old_size ? 0 :
            ext_record_write_time(ctx,(uint32_t)node->ino,false);
    }
    static const uint8_t zeros[1024]={0};
    uint64_t offset=old_size;
    while(offset<length) {
        uint64_t take=length-offset;
        if(take>sizeof(zeros))take=sizeof(zeros);
        ext4_file writer={.mp=ctx->upstream_mount,
            .inode=(uint32_t)(uintptr_t)node->inode,
            .fsize=offset,.fpos=offset,.flags=O_WRONLY};
        size_t written=0;
        int rc=ext4_fwrite(&writer,zeros,(size_t)take,&written);
        if(rc)return -rc;
        if(!written)return -EIO;
        offset+=(uint64_t)written;
    }
    return ext_record_write_time(ctx,(uint32_t)node->ino,false);
}
/* Linux fsync durability ordering:
 *  1. write back dirty ext4 metadata/data through the BlockDevice bridge;
 *  2. issue the owning DRIVER's cache flush, not just an lwext4 buffer flush.
 * A transport that has no flush contract cannot claim a durable fsync.
 * Common VFS/ABI never enumerates RAM/PCI/ISA drivers. */
static int ext_sync_mount(struct nas_lwext4_mount *ctx) {
    if(!ctx || !ctx->mounted || !ctx->device.storage)return -ENODEV;
    int rc=ext4_sync(ctx->upstream_prefix);
    if(rc)return -rc;
    return nas_block_flush(ctx->device.storage);
}
static int ext_sync_inode(const struct nas_fs_node *node) {
    if(!node || !node->mount || !node->mount->private_data)return -EINVAL;
    return ext_sync_mount(node->mount->private_data);
}
/* Linux mount(MS_REMOUNT) must update the *real* ext4 superblock and VFS
 * read-only policy together, without detaching the live root (which would
 * invalidate pinned open files and cwd paths). Prior to RO, flush both
 * upstream ext4 cache and the physical BlockDevice write cache. */
static int ext_remount_mode(const struct nas_vfs_mount *mounted,bool read_only) {
    if(!mounted || !mounted->private_data)return -EINVAL;
    struct nas_lwext4_mount *ctx=mounted->private_data;
    if(!ctx->mounted || !ctx->device.ext.fs || !ctx->device.storage)
        return -ENODEV;
    if(!read_only && !ctx->remount_rw_permitted)return -EROFS;
    if(ctx->device.ext.fs->read_only==read_only &&
       mounted->read_only==read_only)return 0;
    if(read_only && !ctx->device.ext.fs->read_only) {
        int rc=ext_sync_mount(ctx);
        if(rc)return rc;
    }
    /* Vendor lwext4 honors this live fs.read_only flag in all mutation
     * operations. Keep the original mount descriptor in sync for the
     * adapter's durable shutdown path; generic VFS publishes its own
     * stable superblock only after this callback succeeds. */
    ctx->device.ext.fs->read_only=read_only;
    ctx->mount.read_only=read_only;
    return 0;
}
/* The VFS's (mount, inode) is already resolved and can outlive a name.
 * Alter the SAME upstream ext4 inode used by stat/read/write, including an
 * open inode after rename, instead of reopening an obsolete pathname via
 * ext4_owner_set(). Checksum/metadata writeback remains liblwext4-owned. */
static int ext_chown_inode(const struct nas_fs_node *node,
                           uint32_t uid,uint32_t gid) {
    uint64_t now=ext_now_ns();
    if(now/NAS_NSEC_PER_SEC>UINT32_MAX)return -EOVERFLOW;
    struct ext4_inode_ref ref={0};
    struct nas_lwext4_mount *ctx=NULL;
    int rc=ext_metadata_ref(node,&ctx,&ref);
    if(rc)return rc;
    /* Fail before any inode mutation rather than claiming a truncated chown
     * succeeded on an ext4 image with an unknown creator OS. */
    if(!ext_owner_high_supported(ctx) &&
       ((uid!=UINT32_MAX && uid>UINT16_MAX) ||
        (gid!=UINT32_MAX && gid>UINT16_MAX))) {
        (void)ext4_fs_put_inode_ref(&ref);
        return -EOVERFLOW;
    }
    uint32_t old_uid=ext_owner_id(ctx,ref.inode,false);
    uint32_t old_gid=ext_owner_id(ctx,ref.inode,true);
    if(uid!=UINT32_MAX)ext_set_owner_id(ctx,ref.inode,uid,false);
    if(gid!=UINT32_MAX)ext_set_owner_id(ctx,ref.inode,gid,true);
    if((uid!=UINT32_MAX && uid!=old_uid) ||
       (gid!=UINT32_MAX && gid!=old_gid)) {
        uint32_t mode=ext4_inode_get_mode(ctx->upstream_super,ref.inode);
        ext4_inode_set_mode(ctx->upstream_super,ref.inode,mode&~06000U);
    }
    rc=ext_touch_ctime(ctx,ref.inode,now);
    if(!rc)ref.dirty=true;
    int put=ext4_fs_put_inode_ref(&ref);
    return rc?rc:(put?-put:0);
}
static int ext_chmod_inode(const struct nas_fs_node *node,uint64_t mode) {
    uint64_t now=ext_now_ns();
    if(now/NAS_NSEC_PER_SEC>UINT32_MAX)return -EOVERFLOW;
    struct ext4_inode_ref ref={0};
    struct nas_lwext4_mount *ctx=NULL;
    int rc=ext_metadata_ref(node,&ctx,&ref);
    if(rc)return rc;
    uint32_t current=ext4_inode_get_mode(ctx->upstream_super,ref.inode);
    ext4_inode_set_mode(ctx->upstream_super,ref.inode,
                        (current&0170000U)|((uint32_t)mode&07777U));
    rc=ext_touch_ctime(ctx,ref.inode,now);
    if(!rc)ref.dirty=true;
    int put=ext4_fs_put_inode_ref(&ref);
    return rc?rc:(put?-put:0);
}
static int ext_utimens_inode(const struct nas_fs_node *node,
                             uint64_t access,uint64_t modified,
                             bool set_access,bool set_modified) {
    if((set_access && access/NAS_NSEC_PER_SEC>UINT32_MAX) ||
       (set_modified && modified/NAS_NSEC_PER_SEC>UINT32_MAX))
        return -EOVERFLOW;
    uint64_t now=ext_now_ns();
    if((set_access || set_modified) && now/NAS_NSEC_PER_SEC>UINT32_MAX)
        return -EOVERFLOW;
    struct ext4_inode_ref ref={0};
    struct nas_lwext4_mount *ctx=NULL;
    int rc=ext_metadata_ref(node,&ctx,&ref);
    if(rc)return rc;
    if(set_access)rc=ext_set_time(ctx,ref.inode,'a',access);
    if(!rc && set_modified)rc=ext_set_time(ctx,ref.inode,'m',modified);
    if(!rc && (set_access || set_modified))
        rc=ext_touch_ctime(ctx,ref.inode,now);
    if(!rc && (set_access || set_modified))ref.dirty=true;
    int put=ext4_fs_put_inode_ref(&ref);
    return rc?rc:(put?-put:0);
}
/* Upstream lwext4 namespace APIs are path-oriented. Keep that limitation
 * strictly inside this port: generate the path from the LIVE parent inode,
 * not a global namei string supplied by the kernel or a stale File hint. */
static int ext_child_path(const struct nas_fs_node *parent,const char *name,
                           char path[256]) {
    if(!parent || !parent->mount || !parent->is_dir || !name ||
       !name[0] || strchr(name,'/'))return -EINVAL;
    const struct nas_lwext4_mount *ctx=parent->mount->private_data;
    if(ext_reserved_root(ctx,parent->ino,name))return -EPERM;
    int rc=ext_directory_path(parent,path);
    if(rc)return rc;
    char child[256];
    rc=nas_vfs_join_child(path,name,child);
    if(rc)return rc;
    memcpy(path,child,strlen(child)+1);
    return 0;
}
static int ext_create_path(const struct nas_fs_node *parent,const char *name,uint64_t mode) {
    char path[256];int rc=ext_child_path(parent,name,path);
    if(rc)return rc;
    /* Vendor fopen has no exclusive-create mode. Never use its truncating
     * create unless the backing directory positively reports no such leaf. */
    struct nas_fs_node existing={0};
    rc=ext_lookup_child(parent,name,&existing);
    if(!rc)return -EEXIST;
    if(rc!=-ENOENT)return rc;
    ext_namespace_changed(parent->mount->private_data);
    ext4_file f={0};
    rc=ext4_fopen(&f,path,"w");
    if(rc)return -rc;
    uint32_t ino=f.inode;
    int close_rc=ext4_fclose(&f);
    if(close_rc)return -close_rc;
    struct nas_fs_node new_node={.mount=parent->mount,.ino=ino};
    rc=ext_chmod_inode(&new_node,mode);
    if(!rc)rc=ext_record_write_time(parent->mount->private_data,ino,true);
    ext_note_directory_change(parent);
    return rc;
}
static int ext_mkdir_path(const struct nas_fs_node *parent,const char *name,uint64_t mode) {
    char path[256];int rc=ext_child_path(parent,name,path);
    if(rc)return rc;
    ext_namespace_changed(parent->mount->private_data);
    rc=ext4_dir_mk(path);
    if(rc)return -rc;
    uint32_t ino=0;
    struct ext4_inode raw;
    rc=ext4_raw_inode_fill(path,&ino,&raw);
    if(rc)return -rc;
    struct nas_fs_node new_node={.mount=parent->mount,.ino=ino};
    rc=ext_chmod_inode(&new_node,mode);
    if(!rc)rc=ext_record_write_time(parent->mount->private_data,ino,true);
    ext_note_directory_change(parent);
    return rc;
}
/* Publish real special inodes from upstream lwext4. A Void runsv
 * supervisor creates named FIFOs on the external root for control/status;
 * the common VFS already implements FIFO identity and FD pipe semantics. */
static int ext_mknod_path(const struct nas_fs_node *parent,const char *name,
                          uint64_t mode,struct nas_fs_node *out) {
    if(!parent || !parent->is_dir || !out)return -EINVAL;
    const uint32_t kind=(uint32_t)(mode&0170000U);
    if(kind!=0010000U && kind!=0140000U)return -EOPNOTSUPP;
    char path[256];
    int rc=ext_child_path(parent,name,path);
    if(rc)return rc;
    struct nas_lwext4_mount *ctx=parent->mount->private_data;
    if(!ctx || !ctx->mounted)return -ENODEV;
    if(parent->mount->read_only || ctx->device.ext.fs->read_only)
        return -EROFS;
    /* Upstream ext4_mknod uses O_CREAT, not O_EXCL. Respect VFS
     * atomic inode publication and reject a preexisting disk leaf. */
    struct nas_fs_node existing={0};
    rc=ext_lookup_child(parent,name,&existing);
    if(!rc)return -EEXIST;
    if(rc!=-ENOENT)return rc;
    ext_namespace_changed(ctx);
    rc=ext4_mknod(path,kind==0010000U?EXT4_DE_FIFO:EXT4_DE_SOCK,0);
    if(rc)return -rc;
    rc=ext_lookup_child(parent,name,out);
    if(!rc) {
        struct nas_fs_node inode={.mount=parent->mount,.ino=out->ino};
        rc=ext_chmod_inode(&inode,mode);
        if(!rc)rc=ext_record_write_time(ctx,(uint32_t)out->ino,true);
    }
    if(rc) {
        /* No VFS dentry has been published: undo the on-disk creation. */
        if(ext4_fremove(path))return -EIO;
        return rc;
    }
    ext_note_directory_change(parent);
    return 0;
}

/* The upstream liblwext4 namespace API is NOT a POSIX replacement
 * transaction: it refuses an occupied target, and removes last-linked
 * inodes immediately. Retain a private typed dentry for every live inode
 * that loses its final visible name. Everything stays in this adapter. */
static int ext_dir_empty(const char *path) {
    ext4_dir dir={0};
    int rc=ext4_dir_open(&dir,path);
    if(rc)return -rc;
    bool nonempty=false;
    const ext4_direntry *e;
    while((e=ext4_dir_entry_next(&dir))) {
        if(!e->inode)continue;
        if(e->name_length==1 && e->name[0]=='.')continue;
        if(e->name_length==2 && e->name[0]=='.' && e->name[1]=='.')
            continue;
        nonempty=true;break;
    }
    rc=ext4_dir_close(&dir);
    if(rc)return -rc;
    return nonempty?-ENOTEMPTY:0;
}
/* Never use upstream ext4_dir_rm without the empty-directory preflight:
 * that operation may recursively remove an entire directory tree. */
static int ext_remove_staged(const char *path,bool is_dir) {
    if(!is_dir)return -ext4_fremove(path);
    int rc=ext_dir_empty(path);
    return rc?rc:-ext4_dir_rm(path);
}
static int ext_move_staged(const char *from,const char *to,bool is_dir) {
    return is_dir ? -ext4_dir_mv(from,to) : -ext4_frename(from,to);
}
/* Read the live upstream namespace, not a VFS Dentry or a cached
 * readdir cursor. Only exact identity (or a confirmed miss) is unchanged. */
static bool ext_name_is(const char *path,uint32_t expected) {
    struct ext4_inode raw;
    uint32_t actual=0;
    int rc=ext4_raw_inode_fill(path,&actual,&raw);
    return expected ? !rc && actual==expected : rc==ENOENT;
}
static int ext_stage_orphan(struct nas_lwext4_mount *ctx,
                            const char *from,uint32_t ino,bool is_dir,
                            bool reconcile_unlink) {
    if(!ctx || !ctx->mounted || !ctx->orphan_dir[0])return -EIO;
    unsigned slot=NAS_LWEXT4_ORPHAN_LIMIT;
    for(unsigned i=0;i<NAS_LWEXT4_ORPHAN_LIMIT;i++)
        if(!ctx->orphans[i].used){slot=i;break;}
    if(slot==NAS_LWEXT4_ORPHAN_LIMIT || ctx->orphan_serial==UINT32_MAX)
        return -ENOSPC;
    uint32_t serial=ctx->orphan_serial+1;
    char dest[256];
    int rc=ext_orphan_path(ctx,ino,serial,is_dir,dest);
    if(rc)return rc;
    struct ext4_inode raw;
    uint32_t existing=0;
    rc=ext4_raw_inode_fill(dest,&existing,&raw);
    if(!rc)return -EEXIST;
    if(rc!=ENOENT)return -rc;
    rc=ext_move_staged(from,dest,is_dir);
    /* If failed unlink nevertheless moved this exact inode to the now
     * verified hidden name, retain its normal final-unpin cleanup record.
     * Do not mark the inode orphaned when its original link still exists
     * or either path is unreadable. The syscall still reports the error. */
    if(rc && !(reconcile_unlink && ext_name_is(from,0) &&
               ext_name_is(dest,ino)))return rc;
    ctx->orphan_serial=serial;
    ctx->orphans[slot]=(struct nas_lwext4_orphan){
        .ino=ino,.serial=serial,.used=true,.is_dir=is_dir
    };
    return rc;
}
#ifdef NAS_ENABLE_M180_FS_USER_IRQ
extern bool nas_lwext4_async_worker_current(void);
/* The *last* generic VFS inode lease may disappear during close/exit in
 * a user Task. This cleanup can issue ext4 metadata writes and physically
 * park on an IRQ: never execute it from that Task's kernel C frame. */
struct ext_orphan_release_request {
    struct nas_lwext4_mount *mount;
    uint32_t ino, serial;
    bool is_dir;
};
static int64_t ext_orphan_release_worker(void *opaque) {
    const struct ext_orphan_release_request *request=opaque;
    if(!request || !request->mount || !nas_lwext4_async_worker_current())
        return -EINVAL;
    struct nas_lwext4_mount *ctx=request->mount;
    if(!ctx->mounted)return -ENODEV;
    for(unsigned i=0;i<NAS_LWEXT4_ORPHAN_LIMIT;i++) {
        struct nas_lwext4_orphan *o=&ctx->orphans[i];
        if(!o->used || o->ino!=request->ino ||
           o->serial!=request->serial || o->is_dir!=request->is_dir)
            continue;
        /* The original File dropped its last owner before this was
         * queued; rechecking the record prevents deleting a reused inode
         * or a different incarnation after intervening namespace changes. */
        ext_namespace_changed(ctx);
        char path[256];
        int rc=ext_orphan_path(ctx,o->ino,o->serial,o->is_dir,path);
        if(!rc)rc=ext_remove_staged(path,o->is_dir);
        if(!rc)o->used=false;
        /* A failure leaves its private durable name for unmount/reboot
         * cleanup, and is never represented as a successful unlink. */
        return rc;
    }
    return 0; /* already reclaimed by an earlier owned completion */
}
#endif
static void ext_last_inode_unpin(const struct nas_fs_node *node) {
    if(!node || !node->mount || !node->mount->private_data)return;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted || node->ino>UINT32_MAX)return;
    ext_shared_drop_inode(ctx,(uint32_t)node->ino);
    for(unsigned i=0;i<NAS_LWEXT4_ORPHAN_LIMIT;i++) {
        struct nas_lwext4_orphan *orphan=&ctx->orphans[i];
        if(!orphan->used || orphan->ino!=(uint32_t)node->ino)continue;
#ifdef NAS_ENABLE_M180_FS_USER_IRQ
        if(ctx->worker_io_mount && !nas_lwext4_async_worker_current()) {
            struct nas_fs_broker_request *request=
                nas_fs_broker_request_new(sizeof(struct ext_orphan_release_request),
                                          ext_orphan_release_worker,NULL);
            if(request) {
                struct ext_orphan_release_request *payload=
                    nas_fs_broker_request_payload(request);
                *payload=(struct ext_orphan_release_request){
                    .mount=ctx,.ino=orphan->ino,.serial=orphan->serial,
                    .is_dir=orphan->is_dir
                };
                /* This is a kernel-only fire-and-forget request. The
                 * worker reference must survive the immediate detach AND
                 * actually run: an ordinary canceled syscall is skipped. */
                if(!nas_fs_broker_request_make_independent(request)) {
                    nas_fs_broker_request_detach(request);
                    return; /* the durable orphan remains for final unmount */
                }
                int queued=nas_fs_broker_request_submit(request);
                nas_fs_broker_request_detach(request);
                if(!queued)return;
            }
            /* Out of memory/shutdown: leave the durable private orphan
             * registered. The same worker's final unmount reaps it after
             * all inode leases are gone; never issue foreign ext4 I/O. */
            return;
        }
#endif
        /* Last close can remove a private directory entry without calling
         * a public VFS namespace mutation. It still invalidates cookies. */
        ext_namespace_changed(ctx);
        char path[256];
        if(!ext_orphan_path(ctx,orphan->ino,orphan->serial,
                            orphan->is_dir,path) &&
           !ext_remove_staged(path,orphan->is_dir))
            orphan->used=false;
        /* Failed deletion is durably named; next mount reaps it. */
        return;
    }
}
static int ext_live_getattr(const struct nas_fs_node *node,
                             struct nas_fs_node *out) {
    if(!node || !node->mount || !node->mount->private_data || !out)
        return -EINVAL;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted || !ctx->upstream_mount || !ctx->upstream_super ||
       !ctx->device.ext.fs)return -ENODEV;
    if(!node->ino || node->ino>UINT32_MAX)return -ESTALE;
    /* The mounted blockdev publishes the ACTUAL upstream ext4_fs through
     * its public ABI. Read the inode through that filesystem and its live
     * cache, without following any name that may have been renamed, linked,
     * replaced, or staged under the private orphan directory. Accessing the
     * vendor-private ext4_mountpoint layout would be incorrect here. */
    struct ext4_inode_ref ref={0};
    int rc=ext4_fs_get_inode_ref(ctx->device.ext.fs,(uint32_t)node->ino,&ref);
    if(rc)return -rc;
    struct ext4_inode *raw=ref.inode;
    uint32_t mode=ext4_inode_get_mode(ctx->upstream_super,raw);
    out->mode=mode;
    out->nlink=ext4_inode_get_links_cnt(raw);
    out->uid=ext_owner_id(ctx,raw,false);
    out->gid=ext_owner_id(ctx,raw,true);
    out->atime_sec=ext4_inode_get_access_time(raw);
    out->mtime_sec=ext4_inode_get_modif_time(raw);
    out->ctime_sec=ext4_inode_get_change_inode_time(raw);
    out->atime_nsec=ext_time_nsec(ctx,raw,offsetof(struct ext4_inode,atime_extra));
    out->mtime_nsec=ext_time_nsec(ctx,raw,offsetof(struct ext4_inode,mtime_extra));
    out->ctime_nsec=ext_time_nsec(ctx,raw,offsetof(struct ext4_inode,ctime_extra));
    out->size=ext4_inode_get_size(ctx->upstream_super,raw);
    out->is_dir=(mode&0170000U)==0040000U;
    out->is_symlink=(mode&0170000U)==0120000U;
    rc=ext4_fs_put_inode_ref(&ref);
    if(rc)return -rc;
    if(out->is_dir!=node->is_dir || out->is_symlink!=node->is_symlink)
        return -ESTALE;
    /* The on-disk hidden recovery name keeps i_links_count nonzero while
     * an unlinked inode is pinned. POSIX fstat must report logical zero. */
    for(unsigned i=0;i<NAS_LWEXT4_ORPHAN_LIMIT;i++)
        if(ctx->orphans[i].used && ctx->orphans[i].ino==node->ino) {
            out->nlink=0;
            break;
        }
    return 0;
}
static int ext_unlink_error(const char *path,uint32_t ino,int rc,
                            bool *edge_invalidated) {
    if(rc && !ext_name_is(path,ino))*edge_invalidated=true;
    return *edge_invalidated ? -EIO : rc;
}
static int ext_unlink_path_checked(const struct nas_fs_node *parent,const char *name,
                                   uint64_t flags,bool *edge_invalidated) {
    *edge_invalidated=false;
    char path[256];
    int rc=ext_child_path(parent,name,path);
    if(rc)return rc;
    if(flags&~0x200ULL)return -EINVAL; /* AT_REMOVEDIR */
    ext_namespace_changed(parent->mount->private_data);
    if(!(flags&0x200ULL)) {
        struct nas_lwext4_mount *ctx=parent->mount->private_data;
        if(!ctx || !ctx->mounted)return -ENODEV;
        struct ext4_inode raw;
        uint32_t ino=0;
        rc=ext4_raw_inode_fill(path,&ino,&raw);
        if(rc)return -rc;
        if(!ino)return -EIO;
        uint32_t type=ext4_inode_get_mode(ctx->upstream_super,&raw)&0170000U;
        if(type==0040000U)return -EISDIR;
        struct nas_fs_node target={.mount=parent->mount,
            .filesystem=parent->filesystem,.mount_id=parent->mount_id,
            .inode=(const void *)(uintptr_t)ino,.ino=ino};
        if(ext4_inode_get_links_cnt(&raw)==1 && nas_vfs_node_has_lease(&target))
            rc=ext_stage_orphan(ctx,path,ino,false,true);
        else rc=-ext4_fremove(path);
        if(!rc) {
            ext_note_directory_change(parent);
            /* The last inode may already have been reclaimed by upstream.
             * Only a still-linked inode can receive a ctime update. */
            if(ext4_inode_get_links_cnt(&raw)>1 ||
               nas_vfs_node_has_lease(&target))ext_note_inode_change(ctx,ino);
        }
        return ext_unlink_error(path,ino,rc,edge_invalidated);
    }
    /* Rmdir of a nonempty directory is forbidden even if an owner pins
     * it. An EMPTY opened directory retains a hidden private link until
     * the final VFS unpin, never a recursive ext4_dir_rm. */
    rc=ext_dir_empty(path);
    if(rc)return rc;
    struct nas_lwext4_mount *ctx=parent->mount->private_data;
    if(!ctx || !ctx->mounted)return -ENODEV;
    uint32_t number=0;
    struct ext4_inode raw;
    rc=ext4_raw_inode_fill(path,&number,&raw);
    if(rc)return -rc;
    if(!number)return -EIO;
    if((ext4_inode_get_mode(ctx->upstream_super,&raw)&0170000U)!=0040000U)
        return -ENOTDIR;
    struct nas_fs_node target={.mount=parent->mount,
        .filesystem=parent->filesystem,.mount_id=parent->mount_id,
        .inode=(const void *)(uintptr_t)number,.ino=number};
    rc=nas_vfs_node_has_lease(&target) ?
       ext_stage_orphan(ctx,path,number,true,true) : -ext4_dir_rm(path);
    if(!rc)ext_note_directory_change(parent);
    return ext_unlink_error(path,number,rc,edge_invalidated);
}
static int ext_unlink_path(const struct nas_fs_node *parent,const char *name,
                           uint64_t flags) {
    /* Backend-only creation rollback has no previously published Dentry. */
    bool edge_invalidated;
    return ext_unlink_path_checked(parent,name,flags,&edge_invalidated);
}
/* Upstream ext4_frename is NO-REPLACE: ext4_create_hardlink returns
 * EEXIST for an existing destination. Replacement is adapted here, not
 * worked around in user BusyBox or by changing the vendor. This VFS is
 * currently single-CPU; a staged victim can be rolled back if source
 * rename fails, and a pinned LAST-link victim remains a live orphan. */
static int ext_rename_error(const char *from,uint32_t source,const char *to,
                            uint32_t victim,int error,unsigned *invalidated) {
    if(!ext_name_is(from,source))*invalidated|=NAS_VFS_RENAME_INVALIDATE_SOURCE;
    if(!ext_name_is(to,victim))*invalidated|=NAS_VFS_RENAME_INVALIDATE_TARGET;
    return *invalidated ? -EIO : error;
}
static int ext_rename_path(const struct nas_fs_node *old_parent,const char *old_name,
                            const struct nas_fs_node *new_parent,const char *new_name,
                            uint64_t flags,unsigned *invalidated) {
    *invalidated=0;
    if(flags&~1ULL)return -EINVAL; /* Linux RENAME_NOREPLACE only */
    if(!old_parent || !new_parent || old_parent->mount!=new_parent->mount)
        return -EXDEV;
    char from[256],to[256];
    int rc=ext_child_path(old_parent,old_name,from);
    if(rc)return rc;
    rc=ext_child_path(new_parent,new_name,to);
    if(rc)return rc;
    if(!strcmp(from,to))return 0;
    struct nas_lwext4_mount *ctx=old_parent->mount->private_data;
    if(!ctx || !ctx->mounted || !ctx->upstream_super)return -ENODEV;
    ext_namespace_changed(ctx);
    struct ext4_inode source_raw,victim_raw;
    uint32_t source=0,victim=0;
    rc=ext4_raw_inode_fill(from,&source,&source_raw);
    if(rc)return -rc;
    if(!source)return -EIO;
    uint32_t source_type=ext4_inode_get_mode(ctx->upstream_super,
                                             &source_raw)&0170000U;
    rc=ext4_raw_inode_fill(to,&victim,&victim_raw);
    if(rc==ENOENT) {
        rc=ext_move_staged(from,to,source_type==0040000U);
        if(!rc) {
            ext_note_renamed_directories(old_parent,new_parent);
            ext_note_inode_change(ctx,source);
        }
        return rc ? ext_rename_error(from,source,to,0,rc,invalidated) : 0;
    }
    if(rc)return -rc;
    if(!victim)return -EIO;
    if(flags&1ULL)return -EEXIST;
    if(source==victim)return 0; /* POSIX identical hardlink inode */
    uint32_t victim_type=ext4_inode_get_mode(ctx->upstream_super,
                                             &victim_raw)&0170000U;
    if(source_type==0040000U && victim_type!=0040000U)return -ENOTDIR;
    if(source_type!=0040000U && victim_type==0040000U)return -EISDIR;
    const bool is_dir=source_type==0040000U;
    if(is_dir) {
        /* Linux rename may replace an EMPTY directory, including when an
         * open directory File still owns the victim inode. Upstream
         * ext4_dir_rm is recursive; it is safe only after this check. */
        rc=ext_dir_empty(to);
        if(rc)return rc;
    }
    bool defer=is_dir ||
               ext4_inode_get_links_cnt(&victim_raw)==1;
    if(defer) {
        struct nas_fs_node node={.mount=new_parent->mount,
            .filesystem=new_parent->filesystem,.mount_id=new_parent->mount_id,
            .ino=victim,.inode=(const void *)(uintptr_t)victim};
        defer=nas_vfs_node_has_lease(&node);
    }
    rc=ext_stage_orphan(ctx,to,victim,is_dir,false);
    if(rc)return ext_rename_error(from,source,to,victim,rc,invalidated);
    uint32_t serial=ctx->orphan_serial;
    char hidden[256];
    rc=ext_orphan_path(ctx,victim,serial,is_dir,hidden);
    if(rc)return ext_rename_error(from,source,to,victim,rc,invalidated);
    rc=ext_move_staged(from,to,is_dir);
    if(rc) {
        /* A negative upstream errno does not prove that the source
         * move had no side effects. Never roll back over a live or
         * unreadable destination. Verify the resulting public edges
         * independently and keep the hidden victim until last unpin. */
        if(ext_name_is(to,0) && ext_name_is(hidden,victim))
            (void)ext_move_staged(hidden,to,is_dir);
        if(ext_name_is(to,victim) && ext_name_is(hidden,0)) {
            for(unsigned i=0;i<NAS_LWEXT4_ORPHAN_LIMIT;i++)
                if(ctx->orphans[i].used && ctx->orphans[i].ino==victim &&
                   ctx->orphans[i].serial==serial)
                    ctx->orphans[i].used=false;
        }
        return ext_rename_error(from,source,to,victim,rc,invalidated);
    }
    if(!defer) {
        rc=ext_remove_staged(hidden,is_dir);
        if(!rc) {
            for(unsigned i=0;i<NAS_LWEXT4_ORPHAN_LIMIT;i++)
                if(ctx->orphans[i].used && ctx->orphans[i].ino==victim &&
                   ctx->orphans[i].serial==serial)
                    ctx->orphans[i].used=false;
        }
        /* If reclaim failed, rename is already committed: retain the
         * private orphan for next mount-time recovery, not a false errno. */
    }
    ext_note_renamed_directories(old_parent,new_parent);
    ext_note_inode_change(ctx,source);
    if(defer)ext_note_inode_change(ctx,victim);
    return 0;
}
static int ext_link_path(const struct nas_fs_node *old_parent,const char *old_name,
                         const struct nas_fs_node *new_parent,const char *new_name) {
    if(!old_parent || !new_parent || old_parent->mount!=new_parent->mount)
        return -EXDEV;
    char from[256],to[256];
    int rc=ext_child_path(old_parent,old_name,from);
    if(rc)return rc;
    rc=ext_child_path(new_parent,new_name,to);
    if(rc)return rc;
    struct nas_fs_node source={0};
    rc=ext_lookup_child(old_parent,old_name,&source);
    if(rc)return rc;
    struct nas_lwext4_mount *ctx=old_parent->mount->private_data;
    ext_namespace_changed(ctx);
    rc=-ext4_flink(from,to);
    if(!rc) {
        ext_note_directory_change(new_parent);
        ext_note_inode_change(ctx,(uint32_t)source.ino);
    }
    return rc;
}
static int ext_symlink_path(const struct nas_fs_node *parent,const char *name,
                            const char *target) {
    char path[256];int rc=ext_child_path(parent,name,path);
    if(rc)return rc;
    struct nas_lwext4_mount *ctx=parent->mount->private_data;
    ext_namespace_changed(ctx);
    rc=-ext4_fsymlink(target,path);
    if(!rc) {
        struct nas_fs_node link={0};
        if(!ext_lookup_child(parent,name,&link))
            (void)ext_record_write_time(ctx,(uint32_t)link.ino,true);
        ext_note_directory_change(parent);
    }
    return rc;
}
/* Discover the current *name* of a pinned ext4 directory by following
 * upstream on-disk '..' inode references, then looking up that child's
 * live name inside its parent. Only the filesystem owns this knowledge.
 * The VFS validates the resulting (mount, inode) before any pathname
 * operation; this adapter never manufactures inode identities or opens
 * an old path. Bounded by the common 256-byte pathname limit. */
static ext4_dir ext_handle(const struct nas_lwext4_mount *ctx,uint32_t ino) {
    ext4_dir dir={0};
    dir.f.mp=ctx->upstream_mount;
    dir.f.inode=ino;
    dir.f.flags=O_RDONLY;
    return dir;
}
static int ext_parent_directory(struct nas_lwext4_mount *ctx,
                                uint32_t child,uint32_t *parent) {
    ext4_dir dir=ext_handle(ctx,child);
    const ext4_direntry *ent;
    uint32_t found=0;
    while((ent=ext4_dir_entry_next(&dir))) {
        if(ent->inode && ent->name_length==2 &&
           ent->name[0]=='.' && ent->name[1]=='.') {
            found=ent->inode;
            break;
        }
    }
    int rc=ext4_dir_close(&dir);
    if(rc)return -rc;
    if(!found)return -ESTALE;
    *parent=found;
    return 0;
}
static int ext_name_in_directory(struct nas_lwext4_mount *ctx,
                                 uint32_t parent,uint32_t child,
                                 char name[256],unsigned *length) {
    ext4_dir dir=ext_handle(ctx,parent);
    const ext4_direntry *ent;
    unsigned used=0;
    while((ent=ext4_dir_entry_next(&dir))) {
        if(ent->inode!=child || !ent->name_length ||
           (ent->name_length==1 && ent->name[0]=='.') ||
           (ent->name_length==2 && ent->name[0]=='.' &&
            ent->name[1]=='.'))
            continue;
        used=ent->name_length;
        memcpy(name,ent->name,used);
        name[used]=0;
        break;
    }
    int rc=ext4_dir_close(&dir);
    if(rc)return -rc;
    if(!used)return -ESTALE;
    *length=used;
    return 0;
}
static int ext_directory_path(const struct nas_fs_node *node,
                              char absolute[256]) {
    if(!node || !node->is_dir || !node->mount || !absolute)
        return -EINVAL;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx || !ctx->mounted || !ctx->upstream_mount ||
       !node->ino || node->ino>UINT32_MAX)return -ENODEV;
    uint32_t root=0;
    struct ext4_inode raw;
    int rc=ext4_raw_inode_fill(ctx->upstream_prefix,&root,&raw);
    if(rc)return -rc;
    if(!root)return -EIO;
    uint32_t current=(uint32_t)node->ino;
    char reverse[256];
    reverse[255]=0;
    unsigned cursor=255;
    /* Maximum number of components is at most 127 in a 255-byte
     * absolute path, including one-character components. */
    for(unsigned depth=0;depth<128 && current!=root;depth++) {
        uint32_t parent;
        rc=ext_parent_directory(ctx,current,&parent);
        if(rc)return rc;
        if(parent==current)return -ELOOP;
        char name[256];
        unsigned length=0;
        rc=ext_name_in_directory(ctx,parent,current,name,&length);
        if(rc)return rc;
        if(length+1>cursor)return -ENAMETOOLONG;
        cursor-=length;
        memcpy(reverse+cursor,name,length);
        reverse[--cursor]='/';
        current=parent;
    }
    if(current!=root)return -ELOOP;
    /* All ext4 pathname APIs are resolved by upstream lwext4,
     * whose mount registry uses upstream_prefix, NOT the public VFS path.
     * They happened to be equal for /mnt; a genuine VFS / must never
     * escape its private /naseed-root/ upstream namespace. Inode-based
     * reads above are already independent of either spelling. */
    size_t base=strlen(ctx->upstream_prefix);
    if(!base || ctx->upstream_prefix[base-1]!='/')return -EINVAL;
    size_t relative=255U-cursor;
    if(!relative) {
        /* nas_vfs_join_child expects a canonical parent without a trailing
         * slash, even though the upstream lwext4 mount registry does. */
        if(base==1)return -EINVAL;
        memcpy(absolute,ctx->upstream_prefix,base-1);
        absolute[base-1]=0;
        return 0;
    }
    base--; /* relative starts with '/', so avoid an extra separator */
    if(base+relative>=256)return -ENAMETOOLONG;
    memcpy(absolute,ctx->upstream_prefix,base);
    memcpy(absolute+base,reverse+cursor,relative+1);
    return 0;
}
/* POSIX open directory descriptors follow an inode across rename.
 * The pinned upstream ext4_dir_entry_next() itself only requires
 * dir.f.mp, dir.f.inode and dir.next_off; constructing that established
 * upstream handle from the live VFS inode avoids reopening a stale path.
 * The VFS's logical cursor remains owned by the shared open File.
 * The directory scanner currently traverses from offset zero per batch;
 * persistent byte-offset iterators are a separate optimization. */
static int ext_read_directory(const struct nas_fs_node *node,
                              uint64_t cursor,
                              struct nas_vfs_dirent *out,unsigned maximum) {
    if(!node || !node->mount || !node->mount->private_data ||
       !out || !maximum)return -EINVAL;
    if(!node->is_dir)return -ENOTDIR;
    struct nas_lwext4_mount *ctx=node->mount->private_data;
    if(!ctx->mounted || !ctx->upstream_mount)return -ENODEV;
    if(!node->ino || node->ino>UINT32_MAX)return -EIO;
    /* This is an actual liblwext4 directory handle, not an invented
     * directory reader: upstream ext4_dir_entry_next() resolves its
     * extents by the provided inode number, not by a filename. */
    ext4_dir dir={0};
    dir.f.mp=ctx->upstream_mount;
    dir.f.inode=(uint32_t)node->ino;
    dir.f.flags=O_RDONLY;
    /* Preserve the public logical cursor ABI. The vendor's byte offset is
     * a disposable mount-local hint for sequential batches, not VFS state. */
    const struct nas_lwext4_dir_hint previous=ctx->directory_hint;
    uint64_t scanned=0;
    if(previous.epoch && previous.epoch==ctx->namespace_epoch &&
       previous.ino==node->ino && previous.cursor<=cursor) {
        dir.next_off=previous.next_off;
        scanned=previous.cursor;
    }
    int error=0;
    unsigned copied=0;
    const ext4_direntry *entry;
    while((entry=ext4_dir_entry_next(&dir))) {
        if(!entry->inode)continue;
        if(node->ino==ctx->root_ino &&
           entry->name_length==sizeof(EXT4_ORPHAN_DIRECTORY)-1 &&
           !memcmp(entry->name,EXT4_ORPHAN_DIRECTORY,
                   sizeof(EXT4_ORPHAN_DIRECTORY)-1))continue;
        if(scanned++<cursor)continue;
        struct nas_vfs_dirent *dst=&out[copied];
        if(!entry->name_length) {
            error=EIO;break;
        }
        dst->ino=entry->inode;
        dst->name_len=entry->name_length;
        memcpy(dst->name,entry->name,entry->name_length);
        dst->name[entry->name_length]=0;
        switch(entry->inode_type) {
            case EXT4_DE_REG_FILE: dst->dtype=8;break;
            case EXT4_DE_DIR: dst->dtype=4;break;
            case EXT4_DE_CHRDEV: dst->dtype=2;break;
            case EXT4_DE_BLKDEV: dst->dtype=6;break;
            case EXT4_DE_FIFO: dst->dtype=1;break;
            case EXT4_DE_SOCK: dst->dtype=12;break;
            case EXT4_DE_SYMLINK: dst->dtype=10;break;
            default: dst->dtype=0;break;
        }
        if(++copied==maximum)break;
    }
    int close_error=ext4_dir_close(&dir);
    if(error)return -error;
    if(close_error)return -close_error;
    ctx->directory_hint=(struct nas_lwext4_dir_hint){
        .epoch=ctx->namespace_epoch,.ino=(uint32_t)node->ino,
        .cursor=scanned,.next_off=dir.next_off
    };
    return (int)copied;
}
static const struct nas_vfs_type ext_type={
    .name="lwext4",.linux_fstype="ext4",
    .exec_source_label="lwext4",
    .root=ext_lookup_root,.lookup_child=ext_lookup_child,
    .readlink=ext_readlink_node,
    .last_inode_unpin=ext_last_inode_unpin,
    .getattr=ext_live_getattr,.statfs=ext_statfs,
    .read_at=ext_read_inode,
    .read_size_is_eof=true,
    .write_at=ext_write_inode,
    .acquire_shared_page=ext_acquire_readonly_shared_page,
    .shared_page_resident=ext_readonly_shared_resident,
    .resize=ext_resize_inode,.sync=ext_sync_inode,
    .remount=ext_remount_mode,
    .read_dir=ext_read_directory,
    .chmod=ext_chmod_inode,.chown=ext_chown_inode,.utimens=ext_utimens_inode,
    .create=ext_create_path,.mkdir=ext_mkdir_path,
    .mknod=ext_mknod_path,
    .unlink=ext_unlink_path,.unlink_checked=ext_unlink_path_checked,
    .rename_checked=ext_rename_path,
    .link=ext_link_path,.symlink=ext_symlink_path,
    .unlink_open_file_safe=true,
    .unlink_open_dir_safe=true,
    .rename_replace_open_safe=true,
    /* Capability is mount-specific; default guest mount remains RO. */
    .read_only=false
};
/* After unclean shutdown the private directory holds old open files.
 * Only delete recognizably named regular orphan records. Always restart
 * iteration after mutation; corrupt or foreign entries fail closed. */
static int ext_orphan_prepare(struct nas_lwext4_mount *ctx) {
    /* The private orphan store is an upstream lwext4 pathname. Its owner
     * is the filesystem mounted at upstream_prefix, even when that same
     * disk is published to the guest VFS at '/'. */
    char upstream_root[256];
    size_t base=strlen(ctx->upstream_prefix);
    if(base<2 || base>=sizeof(upstream_root) ||
       ctx->upstream_prefix[base-1]!='/')return -EINVAL;
    memcpy(upstream_root,ctx->upstream_prefix,base);
    upstream_root[base-1]=0;
    int rc=nas_vfs_join_child(upstream_root,EXT4_ORPHAN_DIRECTORY,
                              ctx->orphan_dir);
    if(rc)return rc;
    char sample[256];
    rc=ext_orphan_path(ctx,UINT32_MAX,UINT32_MAX,false,sample);
    if(rc)return rc;
    rc=ext4_dir_mk(ctx->orphan_dir);
    if(rc)return -rc;
    for(unsigned round=0;round<65536;round++) {
        ext4_dir dir={0};
        rc=ext4_dir_open(&dir,ctx->orphan_dir);
        if(rc)return -rc;
        bool found=false,invalid=false;
        char name[19]={0};
        const ext4_direntry *item;
        while((item=ext4_dir_entry_next(&dir))) {
            if(!item->inode)continue;
            if(item->name_length==1 && item->name[0]=='.')continue;
            if(item->name_length==2 && item->name[0]=='.' &&
               item->name[1]=='.')continue;
            if(!ext_orphan_record(item->name,item->name_length) ||
               ((item->name[0]=='d') !=
                (item->inode_type==EXT4_DE_DIR))) {
                invalid=true;break;
            }
            /* The private filename must encode the inode actually
             * referenced by ext4's directory entry, not just resemble
             * an arbitrary orphan name inside a possibly preexisting
             * on-disk directory. Reject foreign/corrupt names. */
            uint32_t named_ino=0;
            for(unsigned i=1;i<=8;i++) {
                uint8_t digit=item->name[i];
                named_ino=(named_ino<<4)|
                    (digit<='9' ? (uint32_t)(digit-'0') :
                                  (uint32_t)(digit-'a'+10));
            }
            if(named_ino!=item->inode) {invalid=true;break;}
            memcpy(name,item->name,18);name[18]=0;
            found=true;break;
        }
        int close_rc=ext4_dir_close(&dir);
        if(close_rc)return -close_rc;
        if(invalid)return -EIO;
        if(!found)return 0;
        char path[256];
        rc=nas_vfs_join_child(ctx->orphan_dir,name,path);
        if(rc)return rc;
        rc=ext_remove_staged(path,name[0]=='d');
        if(rc)return rc;
    }
    return -EOVERFLOW;
}
static bool copy_name(char *out,size_t capacity,const char *src) {
    if(!src || !src[0])return false;
    size_t length=strlen(src);
    if(length>=capacity)return false;
    memcpy(out,src,length+1);
    return true;
}
/* Unwind in ownership order: the upstream mount can still issue BlockDevice
 * requests, and the block bridge pins a RAM source. A failed stage remains
 * visible and retryable; in particular, never detach RAM while the bridge
 * still owns a pin. Upstream ext4_umount may return an error AFTER it closed
 * the block device, so ph_refctr disambiguates a completed unmount and
 * prevents a dangerous second ext4_umount on an already-finalized mount. */
int nas_lwext4_cleanup_failed_mount(struct nas_lwext4_mount *ctx) {
    if(!ctx)return -EINVAL;
    if(ctx->mounted)return -EBUSY;
    if(ctx->cleanup_stage==NAS_LWEXT4_CLEANUP_NONE) {
        if(ctx->device.registered)
            ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_DEVICE;
        else if(ctx->owns_ramdisk)
            ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_RAMDISK;
        else return 0;
    }
    if(ctx->cleanup_stage==NAS_LWEXT4_CLEANUP_UPSTREAM) {
        if(ctx->device.interface.ph_refctr) {
            int e=ext4_umount(ctx->upstream_prefix);
            if(e) {
                ctx->cleanup_error=-e;
                if(!ctx->device.interface.ph_refctr)
                    ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_DEVICE;
                return -e;
            }
        }
        ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_DEVICE;
    }
    if(ctx->cleanup_stage==NAS_LWEXT4_CLEANUP_DEVICE) {
        if(ctx->device.registered) {
            int rc=nas_lwext4_device_detach(&ctx->device,ctx->device_name);
            if(rc) {ctx->cleanup_error=rc;return rc;}
        }
        ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_RAMDISK;
    }
    if(ctx->cleanup_stage==NAS_LWEXT4_CLEANUP_RAMDISK && ctx->owns_ramdisk) {
        int rc=nas_ramdisk_detach(&ctx->ramdisk);
        if(rc) {ctx->cleanup_error=rc;return rc;}
        ctx->owns_ramdisk=false;
    }
    ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_NONE;
    ctx->cleanup_error=0;
    ctx->upstream_mount=NULL;
    ctx->upstream_super=NULL;
    return 0;
}
/* Generic FS mount consumes a previously registered BlockDevice (e.g.
 * VirtIO-Blk, NVMe or RAM). It never owns, probes or dereferences any
 * driver's storage. The device remains pinned until final unmount. */
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
extern void nas_print(const char *);
extern void nas_dec(uint64_t);
static void m191_ext4_fail(const char *phase,int code) {
    nas_print("[M191 ROOT FAIL] ");nas_print(phase);
    nas_print(" code=");nas_dec((uint64_t)(code<0?-code:code));
    nas_print("\n");
}
#endif
int nas_lwext4_device_mount(struct nas_lwext4_mount *ctx,
                            const char *block_name,const char *dev_name,
                            const char *mount_point,bool writable) {
    if(!ctx || ctx->mounted)return -EINVAL;
    if(ctx->cleanup_stage!=NAS_LWEXT4_CLEANUP_NONE) {
        int pending=nas_lwext4_cleanup_failed_mount(ctx);
        if(pending)return pending;
    }
    if(ctx->device.registered)return -EBUSY;
    ctx->directory_hint=(struct nas_lwext4_dir_hint){0};
    ctx->namespace_epoch=1;
    struct nas_block_device *block=nas_block_get(block_name);
    if(!block)return -ENODEV;
    bool forbidden=writable && block->read_only;
    bool no_flush=writable && (!block->ops || !block->ops->flush);
    nas_block_put(block);
    if(forbidden)return -EROFS;
    /* Fail closed rather than mounting a writable, apparently 'durable'
     * filesystem over a transport that cannot confirm a cache flush. */
    if(no_flush)return -EOPNOTSUPP;
    if(!copy_name(ctx->block_name,sizeof(ctx->block_name),block_name) ||
       !copy_name(ctx->device_name,sizeof(ctx->device_name),dev_name) ||
       !copy_name(ctx->mount_point,sizeof(ctx->mount_point),mount_point))
        return -ENAMETOOLONG;
    size_t length=strlen(ctx->mount_point);
    if(ctx->mount_point[0]!='/' || !length ||
       (length>1 && ctx->mount_point[length-1]=='/') ||
       length+2>sizeof(ctx->upstream_prefix))
        return -EINVAL;
    /* The upstream lwext4 mount registry and the VFS namespace are
     * different owners. A VFS root mount still needs a private upstream
     * prefix: never publish the raw lwext4 root as a second VFS root. */
    if(length==1) {
        static const char root_prefix[]="/naseed-root/";
        memcpy(ctx->upstream_prefix,root_prefix,sizeof(root_prefix));
    } else {
        memcpy(ctx->upstream_prefix,ctx->mount_point,length);
        ctx->upstream_prefix[length]='/';
        ctx->upstream_prefix[length+1]=0;
    }
    int rc=nas_lwext4_device_attach(&ctx->device,ctx->block_name,ctx->device_name);
    if(rc) {
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
        m191_ext4_fail("block-attach",rc);
#endif
        return rc;
    }
    rc=ext4_mount(ctx->device_name,ctx->upstream_prefix,!writable);
    if(rc) {
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
        m191_ext4_fail("ext4_mount",rc);
#endif
        rc=-rc;goto FailDevice;
    }
    rc=ext4_get_sblock(ctx->upstream_prefix,&ctx->upstream_super);
    if(rc) {
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
        m191_ext4_fail("ext4_get_sblock",rc);
#endif
        rc=-rc;goto FailMount;
    }
    ext4_dir dir={0};
    rc=ext4_dir_open(&dir,ctx->upstream_prefix);
    if(rc) {
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
        m191_ext4_fail("ext4_dir_open",rc);
#endif
        rc=-rc;goto FailMount;
    }
    ctx->upstream_mount=dir.f.mp;
    rc=ext4_dir_close(&dir);
    if(rc) {
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
        m191_ext4_fail("ext4_dir_close",rc);
#endif
        rc=-rc;goto FailMount;
    }
    if(!ctx->upstream_mount) {rc=-EIO;goto FailMount;}
    struct ext4_inode root_raw;
    rc=ext4_raw_inode_fill(ctx->upstream_prefix,&ctx->root_ino,
                           &root_raw);
    if(rc){
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
        m191_ext4_fail("ext4_raw_inode",rc);
#endif
        rc=-rc;goto FailMount;
    }
    if(!ctx->root_ino){rc=-EIO;goto FailMount;}
    if(writable) {
        rc=ext_orphan_prepare(ctx);
        if(rc) {
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
            m191_ext4_fail("ext4_orphan_prepare",rc);
#endif
            goto FailMount;
        }
        rc=ext4_sync(ctx->upstream_prefix);
        if(rc){
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
            m191_ext4_fail("ext4_sync",rc);
#endif
            rc=-rc;goto FailMount;
        }
        rc=nas_block_flush(ctx->device.storage);
        if(rc) {
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
            m191_ext4_fail("block-flush",rc);
#endif
            goto FailMount;
        }
    }
    ctx->remount_rw_permitted=writable && !ctx->device.ext.fs->read_only;
    ctx->mount=(struct nas_vfs_mount){
        .mountpoint=ctx->mount_point,
        .type=&ext_type,
        .allow_missing_mountpoint=true, /* internal early-boot /mnt */
        .read_only=!writable,
        .worker_io=ctx->worker_io_mount,
        .private_data=ctx
    };
    ctx->mounted=true; /* lookup may run during VFS mount registration */
    rc=nas_vfs_register_mount(&ctx->mount);
    if(!rc) {
        ctx->cleanup_origin_error=0;
        ctx->cleanup_error=0;
        return 0;
    }
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
    m191_ext4_fail("vfs-root-register",rc);
#endif
    ctx->mounted=false;
FailMount:
    ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_UPSTREAM;
FailDevice:
    if(ctx->cleanup_stage==NAS_LWEXT4_CLEANUP_NONE)
        ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_DEVICE;
    ctx->cleanup_origin_error=rc;
    (void)nas_lwext4_cleanup_failed_mount(ctx);
    return rc;
}
/* RAM-backed boot-module path is an adapter, not the only mount path.
 * The root mount/unmount logic above/below does not know a driver kind. */
int nas_lwext4_ramdisk_mount_mode(struct nas_lwext4_mount *ctx,
                             const char *block_name,const char *dev_name,
                             const char *mount_point,void *image,
                             uint64_t image_bytes,bool writable) {
    if(!ctx || !image || ctx->mounted)
        return -EINVAL;
    /* Do not attach a NEW RAM source while a previous failed mount still
     * has cleanup ownership: the pending stage would mistake this new RAM
     * disk for the old one. Complete the old lifecycle before replacement. */
    if(ctx->cleanup_stage!=NAS_LWEXT4_CLEANUP_NONE) {
        int pending=nas_lwext4_cleanup_failed_mount(ctx);
        if(pending)return pending;
    }
    if(ctx->ramdisk.block.registered || ctx->device.registered ||
       ctx->owns_ramdisk)return -EBUSY;
    int rc=nas_ramdisk_attach(&ctx->ramdisk,block_name,image,image_bytes,512,writable);
    if(rc) {ctx->cleanup_origin_error=rc;return rc;}
    ctx->owns_ramdisk=true; /* Bridge detach MUST precede this RAM owner. */
    rc=nas_lwext4_device_mount(ctx,block_name,dev_name,mount_point,writable);
    if(rc) {
        ctx->cleanup_origin_error=rc;
        /* The generic mount already attempted bridge/upstream teardown.
         * Never retry a failed upstream umount twice in one mount call;
         * retry remains the explicit caller's decision. The adapter only
         * owns first cleanup if failure preceded bridge registration. */
        if(ctx->cleanup_stage==NAS_LWEXT4_CLEANUP_NONE && ctx->owns_ramdisk) {
            ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_RAMDISK;
            (void)nas_lwext4_cleanup_failed_mount(ctx);
        }
        return rc;
    }
    return 0;
}
int nas_lwext4_ramdisk_mount(struct nas_lwext4_mount *ctx,
                             const char *block_name,const char *dev_name,
                             const char *mount_point,void *image,
                             uint64_t image_bytes) {
    return nas_lwext4_ramdisk_mount_mode(ctx,block_name,dev_name,
                                        mount_point,image,image_bytes,false);
}
int nas_lwext4_unmount(struct nas_lwext4_mount *ctx) {
    if(!ctx || !ctx->mounted)return -EINVAL;
    if(ctx->shared_pages)return ext_unmount_issue("shared cache still pinned",-EBUSY);
    /* Do not discard a private inode still owned by a File; retry failed
     * final-close reclamation here before the physical filesystem detach. */
    for(unsigned i=0;i<NAS_LWEXT4_ORPHAN_LIMIT;i++) {
        struct nas_lwext4_orphan *o=&ctx->orphans[i];
        if(!o->used)continue;
        struct nas_fs_node mounted_root;
        char resolved[256];
        int rc=nas_fs_lookup_node(ctx->mount_point,true,
                                   &mounted_root,resolved);
        if(rc)return ext_unmount_issue("orphan root lookup",rc);
        struct nas_fs_node target={.mount=mounted_root.mount,
            .filesystem=mounted_root.filesystem,
            .mount_id=mounted_root.mount_id,.inode=(void *)(uintptr_t)o->ino,
            .ino=o->ino};
        if(nas_vfs_node_has_lease(&target))
            return ext_unmount_issue("orphan inode lease",-EBUSY);
        char path[256];
        rc=ext_orphan_path(ctx,o->ino,o->serial,o->is_dir,path);
        if(rc)return ext_unmount_issue("orphan path",rc);
        struct ext4_inode raw;uint32_t live=0;
        rc=ext4_raw_inode_fill(path,&live,&raw);
        if(rc!=ENOENT && rc)return ext_unmount_issue("orphan inode read",-rc);
        if(!rc && live!=o->ino)
            return ext_unmount_issue("orphan inode generation",-ESTALE);
        if(!rc && (rc=ext_remove_staged(path,o->is_dir)))
            return ext_unmount_issue("orphan inode removal",rc);
        o->used=false;
    }
    /* A failed physical flush must leave mount and inode ownership
     * untouched. Never unregister the VFS mount before checking durability. */
    /* A read-only block adapter is not required to implement FLUSH, and
     * there can be no dirty filesystem data to commit. In particular the
     * H7 QEMU NVMe backend exposes only READ and cannot advertise durable
     * writeback. Still unmount upstream and release the BlockDevice lease
     * before its DMA queues are allowed to quiesce. */
    int rc=ctx->mount.read_only ? 0 : ext_sync_mount(ctx);
    if(rc)return ext_unmount_issue("ext4 sync",rc);
    rc=nas_vfs_unregister_mount(&ctx->mount);
    if(rc)return ext_unmount_issue("VFS root mount detach",rc);
    int e=ext4_umount(ctx->upstream_prefix);
    if(e) {
        /* ext4_umount can return a close/flush error after it has
         * already finished the upstream mount. The refcount is dropped
         * before close(): never resurrect a finalized VFS namespace. */
        if(!ctx->device.interface.ph_refctr) {
            ctx->mounted=false;
            ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_DEVICE;
            ctx->cleanup_origin_error=-e;
            (void)nas_lwext4_cleanup_failed_mount(ctx);
            return ext_unmount_issue("upstream ext4 umount/close",-e);
        }
        /* Upstream still owns the device. Preserve the active mount for
         * a later unmount attempt, unless namespace re-registration fails;
         * in that case explicitly transfer ownership to retryable cleanup. */
        int restore=nas_vfs_register_mount(&ctx->mount);
        if(restore) {
            ctx->mounted=false;
            ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_UPSTREAM;
            ctx->cleanup_origin_error=-e;
            ctx->cleanup_error=restore;
        }
        return ext_unmount_issue("upstream ext4 umount",-e);
    }
    /* Upstream ext4_umount updates on-disk superblock/counters AFTER the
     * preceding data-cache flush. Flush its final metadata writes through
     * the actual storage controller before releasing BlockDevice ownership. */
    int final_sync=ctx->mount.read_only ? 0 :
                   nas_block_flush(ctx->device.storage);
    /* ext4_umount has already finalized its superblock. On a final hardware
     * flush error the VFS namespace is gone: returning here would leak a
     * permanently pinned BlockDevice with mounted=false and no retry path.
     * Finish all adapter/owned-RAM cleanup and propagate the durability
     * error, never claim fsync success or remount a finalized superblock. */
    ctx->mounted=false;
    ctx->cleanup_stage=NAS_LWEXT4_CLEANUP_DEVICE;
    ctx->cleanup_origin_error=final_sync;
    rc=nas_lwext4_cleanup_failed_mount(ctx);
    if(!final_sync && rc)ctx->cleanup_origin_error=rc;
    return ext_unmount_issue(final_sync ? "physical final flush" :
                             "block device cleanup",final_sync ? final_sync : rc);
}
int nas_lwext4_ramdisk_unmount(struct nas_lwext4_mount *ctx) {
    return nas_lwext4_unmount(ctx);
}
