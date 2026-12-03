/* Character-device names are a VFS filesystem, with device ownership left
 * entirely in the chrdev class registry. No Linux pathname dispatch here. */
#include "devfs.h"
#include "lookup.h"
#include "../drivers/core/chrdev.h"
#include "../block/device.h"
#include "../drivers/pty.h"
#include "../errno.h"
#include "../lib/string.h"
#include <stddef.h>

enum { DEV_ROOT_INO=1, DEV_INPUT_INO=2, DEV_PTS_INO=3,
       DEV_DRI_INO=4, DEV_CHAR_INO=5, DEV_SHM_INO=6, DEV_DIR_COUNT=6 };
static const char directory_tags[DEV_DIR_COUNT];

/* Writable devtmpfs symlinks are actual VFS inodes, independently owned by
 * the filesystem. The hardware device nodes still come from the chrdev/
 * block registries. A monotonically increasing inode guards recycled slots;
 * an unlinked inode is not recycled until its last VFS pin is gone. */
#define DEV_LINK_LIMIT 64U
#define DEV_LINK_INO_BASE (UINT64_C(1)<<54)
struct devfs_link {
    bool used,linked;
    uint32_t refs,uid,gid;
    unsigned parent;
    uint64_t ino;
    char name[256],target[256];
};
static struct devfs_link links[DEV_LINK_LIMIT];
static uint64_t next_link_ino=DEV_LINK_INO_BASE;
static struct devfs_link *link_inode(const struct nas_fs_node *node) {
    if(!node || (node->mode&0170000U)!=0120000U)return NULL;
    for(unsigned i=0;i<DEV_LINK_LIMIT;i++)
        if(node->inode==&links[i] && links[i].used &&
           node->ino==links[i].ino)return &links[i];
    return NULL;
}
static void link_fill(const struct devfs_link *link,
                      struct nas_fs_node *out) {
    *out=(struct nas_fs_node){
        .inode=link,.ino=link->ino,.mode=0120777U,.size=strlen(link->target),
        .uid=link->uid,.gid=link->gid,.nlink=link->linked?1U:0U,
        .is_symlink=true
    };
}

static bool is_dir(const struct nas_fs_node *node,unsigned index) {
    return node && node->inode==&directory_tags[index] && node->is_dir &&
           node->ino==index+1U;
}
static void dir_inode(unsigned index,struct nas_fs_node *out) {
    *out=(struct nas_fs_node){
        .inode=&directory_tags[index],.ino=index+1U,
        .mode=0040755U,.nlink=2,.is_dir=true
    };
}
static void device_inode(const struct nas_chrdev_node *node,
                         struct nas_fs_node *out) {
    *out=(struct nas_fs_node){
        .inode=node,.ino=node->devfs_ino,.rdev=node->info.rdev,
        .mode=(uint32_t)node->info.mode,.size=node->info.size,
        .uid=node->info.uid,.gid=node->info.gid,
        .nlink=1,.is_dir=false
    };
}
/* Block-class entries share /dev with character nodes but retain distinct
 * S_IFBLK identities and real kernel-assigned dev_t values. */
#define DEV_BLOCK_INO_BASE (UINT64_C(1)<<52)
static void block_inode(const struct nas_block_device *dev,
                        struct nas_fs_node *out) {
    *out=(struct nas_fs_node){
        .inode=dev,.ino=DEV_BLOCK_INO_BASE+dev->incarnation,
        .rdev=dev->rdev,.mode=0060600U,.nlink=1
    };
}
static bool block_inode_known(const struct nas_fs_node *node) {
    if(!node || (node->mode&0170000U)!=0060000U ||
       node->ino<DEV_BLOCK_INO_BASE)return false;
    for(unsigned i=0;;i++) {
        struct nas_block_device *dev=nas_block_at(i);
        if(!dev)break;
        if(node->inode==dev && node->rdev==dev->rdev &&
           node->ino==DEV_BLOCK_INO_BASE+dev->incarnation)return true;
    }
    return false;
}
static unsigned dir_number(const struct nas_fs_node *node) {
    for(unsigned i=0;i<DEV_DIR_COUNT;i++)if(is_dir(node,i))return i;
    return DEV_DIR_COUNT;
}
/* Return a node's SINGLE direct-child component, or NULL if it belongs to
 * a different directory. Any future class can publish /dev/name without
 * teaching this filesystem about its FD kind or rdev. */
static const char *child_name(const struct nas_chrdev_node *node,
                              unsigned directory) {
    const char *prefix=directory==DEV_ROOT_INO-1U?"/dev/":
        directory==DEV_INPUT_INO-1U?"/dev/input/":
        directory==DEV_PTS_INO-1U?"/dev/pts/":
        directory==DEV_DRI_INO-1U?"/dev/dri/":"/dev/char/";
    size_t length=strlen(prefix);
    if(strncmp(node->path,prefix,length))return NULL;
    const char *name=node->path+length;
    if(!*name || strchr(name,'/'))return NULL;
    return name;
}
static int root(const struct nas_vfs_mount *mount,
                struct nas_fs_node *out) {
    (void)mount;
    if(!out)return -EINVAL;
    dir_inode(0,out);
    return 0;
}
static int lookup_child(const struct nas_fs_node *parent,const char *name,
                        struct nas_fs_node *out) {
    if(!parent || !out || !name || !*name || strchr(name,'/'))return -EINVAL;
    unsigned dir=dir_number(parent);
    if(dir==DEV_DIR_COUNT)return -ENOTDIR;
    if(dir==0U && !strcmp(name,"input")) {dir_inode(1,out);return 0;}
    if(dir==0U && !strcmp(name,"pts")) {dir_inode(2,out);return 0;}
    if(dir==0U && !strcmp(name,"dri")) {dir_inode(DEV_DRI_INO-1U,out);return 0;}
    if(dir==0U && !strcmp(name,"char")) {dir_inode(DEV_CHAR_INO-1U,out);return 0;}
    /* Linux devtmpfs contains the established /dev/shm mountpoint so the
     * distro can attach a REAL tmpfs superblock rather than failing mkdir
     * on an immutable class registry. It is a directory, not fake memory. */
    if(dir==0U && !strcmp(name,"shm")) {dir_inode(DEV_SHM_INO-1U,out);return 0;}
    for(unsigned i=0;;i++) {
        struct nas_chrdev_node *node=nas_chrdev_node_at(i);
        if(!node)break;
        const char *entry=child_name(node,dir);
        if(entry && !strcmp(entry,name)) {
            device_inode(node,out);
            return 0;
        }
    }
    for(unsigned i=0;i<DEV_LINK_LIMIT;i++) {
        const struct devfs_link *ln=&links[i];
        if(ln->used && ln->linked && ln->parent==dir &&
           !strcmp(ln->name,name)) {link_fill(ln,out);return 0;}
    }
    if(dir==0U)for(unsigned i=0;;i++) {
        const struct nas_block_device *dev=nas_block_at(i);
        if(!dev)break;
        if(!strcmp(dev->name,name)) {block_inode(dev,out);return 0;}
    }
    return -ENOENT;
}
static int validate_inode(const struct nas_fs_node *node) {
    if(!node)return -EINVAL;
    if(dir_number(node)!=DEV_DIR_COUNT)return 0;
    if((node->mode&0170000U)==0120000U)
        return link_inode(node)?0:-ESTALE;
    if((node->mode&0170000U)==0060000U)
        return block_inode_known(node)?0:-ESTALE;
    const struct nas_chrdev_node *device=node->inode;
    if(!device || !device->registered || device->devfs_ino!=node->ino ||
       device->info.rdev!=node->rdev)return -ESTALE;
    /* An already-open inode survives the physical device disappearing.
     * Class presence is enforced when taking a fresh OpenFile pin. */
    return 0;
}
static int first_inode_pin(const struct nas_fs_node *node) {
    if(dir_number(node)!=DEV_DIR_COUNT)return 0;
    if((node->mode&0170000U)==0120000U) {
        struct devfs_link *ln=link_inode(node);
        if(!ln)return -ESTALE;
        if(ln->refs==UINT32_MAX)return -EMFILE;
        ln->refs++;
        return 0;
    }
    if((node->mode&0170000U)==0060000U) {
        if(!block_inode_known(node))return -ESTALE;
        struct nas_block_device *dev=(struct nas_block_device *)node->inode;
        struct nas_block_device *pinned=nas_block_get(dev->name);
        if(pinned!=dev) {
            if(pinned)nas_block_put(pinned);
            return -ENODEV;
        }
        return 0;
    }
    return nas_chrdev_node_pin((struct nas_chrdev_node *)(uintptr_t)node->inode);
}
static void last_inode_unpin(const struct nas_fs_node *node) {
    struct devfs_link *ln=link_inode(node);
    if(ln) {
        if(ln->refs)ln->refs--;
        if(!ln->refs && !ln->linked)ln->used=false;
        return;
    }
    if(dir_number(node)==DEV_DIR_COUNT && (node->mode&0170000U)==0060000U)
        nas_block_put((struct nas_block_device *)(uintptr_t)node->inode);
    else if(dir_number(node)==DEV_DIR_COUNT)
        nas_chrdev_node_put((struct nas_chrdev_node *)(uintptr_t)node->inode);
}
static int getattr(const struct nas_fs_node *node,struct nas_fs_node *out) {
    int rc=validate_inode(node);
    if(rc)return rc;
    *out=*node;
    if(dir_number(node)!=DEV_DIR_COUNT)return 0;
    if((node->mode&0170000U)==0060000U)return 0;
    struct devfs_link *ln=link_inode(node);
    if(ln) {
        /* getattr must refresh metadata only. Reinitializing the whole
         * inode via link_fill() would clear the VFS-owned mount,
         * mount_id and filesystem identity and trigger ESTALE on lstat. */
        out->mode=0120777U;
        out->size=strlen(ln->target);
        out->uid=ln->uid;
        out->gid=ln->gid;
        out->nlink=ln->linked?1U:0U;
        return 0;
    }
    const struct nas_chrdev_node *device=node->inode;
    /* Preserve mount/incarnation, but read mutable metadata from owner. */
    out->mode=(uint32_t)device->info.mode;
    out->size=device->info.size;
    out->uid=device->info.uid;
    out->gid=device->info.gid;
    return 0;
}
/* Device inodes have an owned, registered metadata backing separate from
 * the immutable rdev and class driver. Permit normal privileged chmod/
 * chown with observable stat changes; do not claim success for directories
 * or block nodes that lack mutable devfs metadata. */
static int metadata_device(const struct nas_fs_node *node,
                           struct nas_chrdev_node **out) {
    int rc=validate_inode(node);
    if(rc)return rc;
    if(dir_number(node)!=DEV_DIR_COUNT ||
       (node->mode&0170000U)!=0020000U)return -EOPNOTSUPP;
    struct nas_chrdev_node *d=(struct nas_chrdev_node *)(uintptr_t)node->inode;
    if(d->present && !d->present(d->info.unit))return -ENODEV;
    *out=d;
    return 0;
}
static int device_chmod(const struct nas_fs_node *node,uint64_t mode) {
    struct nas_chrdev_node *d=NULL;
    int rc=metadata_device(node,&d);
    if(rc)return rc;
    d->info.mode=(d->info.mode&~07777ULL)|(mode&07777ULL);
    return 0;
}
static int device_chown(const struct nas_fs_node *node,uint32_t uid,
                        uint32_t gid) {
    /* Actual symlinks are owner-bearing devtmpfs inodes. VFS assigns
     * fsuid/fsgid before creating the positive cached Dentry; rejecting
     * that assignment would leave a stale namespace under M253 DAC. */
    struct devfs_link *ln=link_inode(node);
    if(ln) {
        if(uid!=UINT32_MAX)ln->uid=uid;
        if(gid!=UINT32_MAX)ln->gid=gid;
        return 0;
    }
    struct nas_chrdev_node *d=NULL;
    int rc=metadata_device(node,&d);
    if(rc)return rc;
    if(uid!=UINT32_MAX)d->info.uid=uid;
    if(gid!=UINT32_MAX)d->info.gid=gid;
    return 0;
}
static int dirent(struct nas_vfs_dirent *out,const char *name,
                  uint64_t ino,unsigned dtype) {
    size_t length=strlen(name);
    if(!length || length>255U)return -ENAMETOOLONG;
    *out=(struct nas_vfs_dirent){
        .ino=ino,.dtype=(uint8_t)dtype,.name_len=(uint8_t)length
    };
    memcpy(out->name,name,length+1U);
    return 1;
}
static int entry_at(unsigned directory,uint64_t cursor,
                    struct nas_vfs_dirent *out) {
    if(cursor==0U)return dirent(out,".",directory+1U,4U);
    if(cursor==1U)return dirent(out,"..",DEV_ROOT_INO,4U);
    cursor-=2U;
    if(directory==0U) {
        if(cursor==0U)return dirent(out,"input",DEV_INPUT_INO,4U);
        if(cursor==1U)return dirent(out,"pts",DEV_PTS_INO,4U);
        if(cursor==2U)return dirent(out,"dri",DEV_DRI_INO,4U);
        if(cursor==3U)return dirent(out,"char",DEV_CHAR_INO,4U);
        if(cursor==4U)return dirent(out,"shm",DEV_SHM_INO,4U);
        cursor-=5U;
    }
    for(unsigned i=0;;i++) {
        struct nas_chrdev_node *node=nas_chrdev_node_at(i);
        if(!node)break;
        const char *name=child_name(node,directory);
        if(!name)continue;
        if(cursor--)continue;
        return dirent(out,name,node->devfs_ino,2U);
    }
    if(directory==0U)for(unsigned i=0;;i++) {
        const struct nas_block_device *block=nas_block_at(i);
        if(!block)break;
        if(cursor--)continue;
        return dirent(out,block->name,
                      DEV_BLOCK_INO_BASE+block->incarnation,6U);
    }
    for(unsigned i=0;i<DEV_LINK_LIMIT;i++) {
        const struct devfs_link *ln=&links[i];
        if(!ln->used || !ln->linked || ln->parent!=directory)continue;
        if(cursor--)continue;
        return dirent(out,ln->name,ln->ino,10U);
    }
    return 0;
}
static int read_dir(const struct nas_fs_node *node,uint64_t cursor,
                    struct nas_vfs_dirent *entries,unsigned maximum) {
    if(!node || !entries || !maximum)return -EINVAL;
    unsigned directory=dir_number(node);
    if(directory==DEV_DIR_COUNT)return -ENOTDIR;
    unsigned count=0;
    for(;count<maximum;count++,cursor++) {
        int rc=entry_at(directory,cursor,&entries[count]);
        if(rc<0)return rc;
        if(!rc)break;
    }
    return (int)count;
}

static int devlink_readlink(const struct nas_fs_node *node,char target[256]) {
    struct devfs_link *ln=link_inode(node);
    if(!ln)return -EINVAL;
    size_t n=strlen(ln->target);
    memcpy(target,ln->target,n+1U);
    return (int)n;
}
static int devlink_symlink(const struct nas_fs_node *parent,
                           const char *name,const char *target) {
    unsigned dir=dir_number(parent);
    if(dir==DEV_DIR_COUNT)return -ENOTDIR;
    if(!name || !target || !name[0] || strchr(name,'/') ||
       strlen(name)>255U || strlen(target)>255U)return -EINVAL;
    struct nas_fs_node existing={0};
    if(!lookup_child(parent,name,&existing))return -EEXIST;
    for(unsigned i=0;i<DEV_LINK_LIMIT;i++) {
        struct devfs_link *ln=&links[i];
        if(ln->used)continue;
        memset(ln,0,sizeof(*ln));
        ln->used=ln->linked=true;
        ln->parent=dir;
        ln->ino=++next_link_ino;
        memcpy(ln->name,name,strlen(name)+1U);
        memcpy(ln->target,target,strlen(target)+1U);
        return 0;
    }
    return -ENOSPC;
}
static int devlink_unlink(const struct nas_fs_node *parent,
                          const char *name,uint64_t flags) {
    unsigned dir=dir_number(parent);
    if(dir==DEV_DIR_COUNT)return -ENOTDIR;
    if(flags)return -ENOTDIR;
    if(!name)return -EINVAL;
    for(unsigned i=0;i<DEV_LINK_LIMIT;i++) {
        struct devfs_link *ln=&links[i];
        if(!ln->used || !ln->linked || ln->parent!=dir ||
           strcmp(ln->name,name))continue;
        ln->linked=false;
        if(!ln->refs)ln->used=false;
        return 0;
    }
    /* Live kernel-owned device nodes cannot be unregistered by unlink(2). */
    return -EPERM;
}
/* Atomic namespace rename for actual devtmpfs symlink inodes.
 * A temporary udev link becomes /dev/char/<major>:<minor> without losing
 * stable inode identity or invalidating existing VFS pins. Kernel-created
 * device nodes cannot be renamed from userspace.
 *
 * Linux RENAME_NOREPLACE (1) is honored. Unsupported exchange/whiteout
 * modes are not silently accepted; replacement keeps an open destination
 * inode alive until the final VFS pin drops. */
static int devlink_rename(const struct nas_fs_node *old_parent,
                          const char *old_name,
                          const struct nas_fs_node *new_parent,
                          const char *new_name,uint64_t flags) {
    const unsigned olddir=dir_number(old_parent);
    const unsigned newdir=dir_number(new_parent);
    if(olddir==DEV_DIR_COUNT || newdir==DEV_DIR_COUNT)
        return -ENOTDIR;
    if(flags&~1ULL)return -EINVAL;
    if(!old_name || !new_name || !*old_name || !*new_name ||
       strchr(old_name,'/') || strchr(new_name,'/') ||
       strlen(old_name)>255U || strlen(new_name)>255U)
        return -EINVAL;
    struct devfs_link *moving=NULL,*replaced=NULL;
    for(unsigned i=0;i<DEV_LINK_LIMIT;i++) {
        struct devfs_link *ln=&links[i];
        if(!ln->used || !ln->linked)continue;
        if(ln->parent==olddir && !strcmp(ln->name,old_name))
            moving=ln;
        if(ln->parent==newdir && !strcmp(ln->name,new_name))
            replaced=ln;
    }
    if(!moving)return -EPERM; /* Device class owners keep their names. */
    if(moving==replaced)return 0; /* Same inode, no namespace change. */
    if(!replaced) {
        struct nas_fs_node existing={0};
        int rc=lookup_child(new_parent,new_name,&existing);
        if(!rc)return -EPERM; /* Cannot overwrite a driver or directory. */
        if(rc!=-ENOENT)return rc;
    } else {
        if(flags&1ULL)return -EEXIST;
        replaced->linked=false;
        if(!replaced->refs)replaced->used=false;
    }
    moving->parent=newdir;
    memcpy(moving->name,new_name,strlen(new_name)+1U);
    return 0;
}
static int statfs(const struct nas_fs_node *node,struct nas_vfs_statfs *out) {
    (void)node;
    if(!out)return -EINVAL;
    *out=(struct nas_vfs_statfs){
        .magic=0x1373U,.block_size=4096U,.fragment_size=4096U,
        .name_max=255U
    };
    return 0;
}
const struct nas_vfs_type nas_devfs_type={
    .name="devfs",.exec_source_label="devfs",
    .root=root,.lookup_child=lookup_child,.read_dir=read_dir,
    .getattr=getattr,.validate_inode=validate_inode,
    .first_inode_pin=first_inode_pin,.last_inode_unpin=last_inode_unpin,
    .chmod=device_chmod,.chown=device_chown,
    .statfs=statfs,.read_only=false
};

/* The external distro /dev is backed by the same live chrdev/block class
 * registry as NaSeed's boot /dev, not a copy of static device files.
 * The devtmpfs mount identity exposes that real kernel-populated namespace
 * to stock OpenRC and udev. Linux devtmpfs reports TMPFS_MAGIC; no blocks
 * or fake capacity are advertised since the backing devices are class-owned.
 * Symlink/mknod policy is still limited by real devfs provider operations. */
static int devtmpfs_statfs(const struct nas_fs_node *node,
                           struct nas_vfs_statfs *out) {
    int rc=statfs(node,out);
    if(!rc)out->magic=0x01021994ULL;
    return rc;
}
const struct nas_vfs_type nas_devtmpfs_type={
    .name="devtmpfs",.exec_source_label="devtmpfs",
    .root=root,.lookup_child=lookup_child,.read_dir=read_dir,
    .getattr=getattr,.validate_inode=validate_inode,
    .first_inode_pin=first_inode_pin,.last_inode_unpin=last_inode_unpin,
    .chmod=device_chmod,.chown=device_chown,
    .readlink=devlink_readlink,.symlink=devlink_symlink,
    .rename=devlink_rename,.rename_replace_open_safe=true,
    .unlink=devlink_unlink,.unlink_open_safe=true,
    .statfs=devtmpfs_statfs,.read_only=false
};

/* One actual devpts mount, whose root is the EXISTING dynamic PTY directory.
 * The process-facing /dev/pts/N inode is exactly the same class-owned PTY
 * slave as devtmpfs: pty.c alone owns queues, sessions, termios and lifetime.
 * /dev/pts/ptmx resolves to the existing class-backed PTMX master.
 * One namespace cannot truthfully support newinstance or multiple mounts. */
static struct nas_chrdev_node *devpts_ptmx_node(void) {
    for(unsigned i=0;;i++) {
        struct nas_chrdev_node *n=nas_chrdev_node_at(i);
        if(!n)return NULL;
        if(!strcmp(n->path,"/dev/ptmx"))return n;
    }
}
static int devpts_root(const struct nas_vfs_mount *mount,
                       struct nas_fs_node *out) {
    (void)mount;
    if(!out)return -EINVAL;
    dir_inode(DEV_PTS_INO-1U,out);
    return 0;
}
static int devpts_child(const struct nas_fs_node *parent,const char *name,
                        struct nas_fs_node *out) {
    if(!parent || !name || !out)return -EINVAL;
    if(dir_number(parent)!=DEV_PTS_INO-1U)return -ENOTDIR;
    if(!strcmp(name,"ptmx")) {
        struct nas_chrdev_node *n=devpts_ptmx_node();
        if(!n)return -ENODEV;
        device_inode(n,out);
        return 0;
    }
    return lookup_child(parent,name,out);
}
static int devpts_readdir(const struct nas_fs_node *node,uint64_t cursor,
                          struct nas_vfs_dirent *out,unsigned maximum) {
    if(!node || !out || !maximum)return -EINVAL;
    if(dir_number(node)!=DEV_PTS_INO-1U)return -ENOTDIR;
    unsigned count=0;
    for(;count<maximum;count++,cursor++) {
        int rc;
        if(cursor==2U) {
            struct nas_chrdev_node *n=devpts_ptmx_node();
            if(!n)break;
            rc=dirent(&out[count],"ptmx",n->devfs_ino,2U);
        } else {
            rc=entry_at(DEV_PTS_INO-1U,cursor<=1U?cursor:cursor-1U,
                        &out[count]);
        }
        if(rc<=0)return rc<0?rc:(int)count;
    }
    return (int)count;
}
static int devpts_statfs(const struct nas_fs_node *node,
                         struct nas_vfs_statfs *out) {
    int rc=statfs(node,out);
    if(!rc)out->magic=0x1cd1U; /* DEVPTS_SUPER_MAGIC */
    return rc;
}
const struct nas_vfs_type nas_devpts_type={
    .name="devpts",.linux_fstype="devpts",.exec_source_label="devpts",
    .root=devpts_root,.lookup_child=devpts_child,
    .read_dir=devpts_readdir,.getattr=getattr,.validate_inode=validate_inode,
    .first_inode_pin=first_inode_pin,.last_inode_unpin=last_inode_unpin,
    .chmod=device_chmod,.chown=device_chown,.statfs=devpts_statfs,
    .read_only=false
};
static struct nas_vfs_mount devpts_mount={
    .mountpoint="/dev/pts",.type=&nas_devpts_type,.source_label="devpts"
};
static bool devpts_mounted;
int nas_vfs_mount_devpts(uint32_t gid,uint32_t mode,uint32_t ptmxmode) {
    if(devpts_mounted)return -EBUSY;
    if((mode&~0777U)||(ptmxmode&~0777U))return -EINVAL;
    int rc=nas_vfs_register_mount(&devpts_mount);
    if(rc)return rc;
    nas_pty_devpts_configure(true,gid,mode,ptmxmode);
    devpts_mounted=true;
    return 0;
}
int nas_vfs_umount_devpts(void) {
    if(!devpts_mounted)return -EINVAL;
    int rc=nas_vfs_unregister_mount(&devpts_mount);
    if(rc)return rc;
    nas_pty_devpts_configure(false,0U,0U,0U);
    devpts_mounted=false;
    return 0;
}
