#include "vfs.h"
#include "lookup.h"
#include "dac.h"
#include "posix_locks.h"
#include "inotify.h"
#include "../errno.h"
#include "../lib/string.h"
#include "../mm/heap.h"
#include <stddef.h>
#ifdef NAS_ENABLE_M179_FS_IRQ
/* The IRQ-backed runtime mount is worker-owned until the complete VFS
 * metadata broker exists. Deny foreign Task/worker entry before touching
 * any lwext4 inode or block cache suspended across an IRQ wait. */
extern bool nas_lwext4_async_worker_current(void);
static bool worker_mount_denied(const struct nas_vfs_mount *mount) {
    return mount && mount->worker_io && !nas_lwext4_async_worker_current();
}
#else
static bool worker_mount_denied(const struct nas_vfs_mount *mount) {
    (void)mount;
    return false;
}
#endif
/* The MM owns resident user leaves and their independent physical refs.
 * A successful truncate must revoke stale shared leaves from every MM,
 * including processes retaining an unlinked mapped inode. */
extern void nas_vm_invalidate_file(const struct nas_fs_node *,uint64_t new_size);
extern void nas_vm_rearm_file(const struct nas_fs_node *);
#define NAS_VFS_MOUNT_CHUNK_SIZE 16U
#define NAS_VFS_MOUNT_MAX 256U
static void inotify_emit_inode_and_parents(const struct nas_fs_node *node,
                                            uint32_t event);
/* A lease holds size + Linux record locks for the lifetime of one inode
 * incarnation. Growing by address-stable chunks avoids the unrelated 256
 * inode hard limit; a raw realloc would invalidate record-lock pointers
 * borrowed by syscall operations. The kernel heap owns these chunks.
 * Chunks are retained for reuse, bounded by the high-watermark of live
 * File/cwd/mount references, not by total file creation churn. */
#define NAS_VFS_LEASE_CHUNK_SIZE 32U
/* A bounded, refcounted inode-size identity table. Owned File and cwd
 * mount pins acquire an inode lease; dup/fork share the owning File.
 * No File/Task syscall kind is embedded in VFS, and no stale pathname is
 * reopened after rename. VFS is single-CPU, matching mount ref policy. */
struct mount_slot;
struct inode_attachment_hold {
    struct inode_attachment_hold *next;
    const struct mount_slot *slot;
    uint64_t generation;
    uint32_t pins,writers;
};
struct inode_backing_identity {
    const struct mount_slot *slot;
    uint64_t generation;
};
static struct mount_slot *node_attachment_slot(const struct nas_fs_node *node);
static struct inode_backing_identity node_backing(const struct nas_fs_node *node);
static bool backing_equal(struct inode_backing_identity a,
                          struct inode_backing_identity b) {
    return a.slot && a.slot==b.slot && a.generation==b.generation;
}
struct inode_size_lease {
    struct inode_backing_identity backing;
    struct inode_attachment_hold anchor;

    uint64_t ino;
    const void *backend_inode; /* only pointer identity, never VFS-owned */
    uint64_t size;
    uint32_t refs;
    struct nas_posix_locks posix_locks; /* process owner PID, not OFD slot */
};
struct inode_lease_chunk {
    struct inode_lease_chunk *next;
    struct inode_size_lease slots[NAS_VFS_LEASE_CHUNK_SIZE];
};
static struct inode_lease_chunk *lease_chunks;
/* In this single-CPU VFS a free slot is a lease with no owner. Expanding
 * does not move existing lock/size objects, and the same slot is reused
 * when the last File reference disappears. */
static struct inode_size_lease *free_inode_lease_slot(void) {
    for(struct inode_lease_chunk *chunk=lease_chunks;chunk;chunk=chunk->next)
        for(unsigned i=0;i<NAS_VFS_LEASE_CHUNK_SIZE;i++)
            if(!chunk->slots[i].refs)return &chunk->slots[i];
    struct inode_lease_chunk *chunk=nas_heap_calloc(1,sizeof(*chunk));
    if(!chunk)return NULL;
    chunk->next=lease_chunks;
    lease_chunks=chunk;
    return &chunk->slots[0];
}
/* Shared validation is defined after mount registry/default initialization,
 * but already used by stat/inode operations above that definition. */
static int vfs_node_status(const struct nas_fs_node *node);
static int vfs_node_checked(const struct nas_fs_node *node,struct nas_fs_node *provider);
static bool slot_super_read_only(const struct mount_slot *slot);
/* flock is keyed by two distinct owners: (backing,inode incarnation)
 * for conflict detection, and the shared File object pointer for lifetime.
 * No FD number, task and backend-specific inode struct appears here. */
#define NAS_VFS_FLOCK_LIMIT 128U
struct vfs_flock_entry {
    struct inode_backing_identity backing;
    uint64_t ino;
    const void *backend_inode;
    const void *file_owner;
    bool exclusive;
};
static struct vfs_flock_entry vfs_flocks[NAS_VFS_FLOCK_LIMIT];
bool nas_vfs_inode_is_pinned(const void *backend_inode) {
    if(!backend_inode)return false;
    for(struct inode_lease_chunk *chunk=lease_chunks;chunk;chunk=chunk->next)
        for(unsigned i=0;i<NAS_VFS_LEASE_CHUNK_SIZE;i++) {
            const struct inode_size_lease *entry=&chunk->slots[i];
            if(entry->refs && entry->backend_inode==backend_inode)
                return true;
        }
    return false;
}
static struct inode_size_lease *inode_lease(const struct nas_fs_node *node) {
    if(!lease_chunks)return NULL;
    struct inode_backing_identity key=node_backing(node);
    if(!key.slot)return NULL;
    for(struct inode_lease_chunk *chunk=lease_chunks;chunk;chunk=chunk->next)
        for(unsigned i=0;i<NAS_VFS_LEASE_CHUNK_SIZE;i++) {
            struct inode_size_lease *entry=&chunk->slots[i];
            if(entry->refs && backing_equal(entry->backing,key) &&
               entry->ino==node->ino)return entry;
        }
    return NULL;
}
/* An inode lease is scoped to its backing instance and inode incarnation. A stale
 * reused inode number cannot steal a newer File's size or owner reference. */
static bool lease_conflicts(const struct inode_size_lease *lease,
                            const struct nas_fs_node *node) {
    return lease && lease->backend_inode!=node->inode;
}
bool nas_vfs_node_has_lease(const struct nas_fs_node *node) {
    if(vfs_node_status(node))return false;
    const struct inode_size_lease *lease=inode_lease(node);
    return lease && !lease_conflicts(lease,node);
}
struct nas_posix_locks *nas_vfs_posix_locks(const struct nas_fs_node *node) {
    if(vfs_node_status(node))return NULL;
    struct inode_size_lease *lease=inode_lease(node);
    return lease && !lease_conflicts(lease,node) ?
           &lease->posix_locks : NULL;
}
void nas_vfs_release_posix_locks(const struct nas_fs_node *node,uint64_t pid) {
    struct nas_posix_locks *locks=nas_vfs_posix_locks(node);
    if(locks && pid)nas_locks_release(locks,pid);
}
static bool flock_matches_node(const struct vfs_flock_entry *entry,
                               const struct inode_size_lease *lease) {
    return entry->file_owner && backing_equal(entry->backing,lease->backing) &&
           entry->ino==lease->ino && entry->backend_inode==lease->backend_inode;
}
int nas_vfs_flock(const struct nas_fs_node *node,const void *owner,
                  unsigned operation) {
    if(!node || !owner || !node->mount ||
       !node->filesystem || node->is_dir)return -EBADF;
    int status=vfs_node_status(node);
    if(status)return status;
    struct inode_size_lease *lease=inode_lease(node);
    if(!lease || lease_conflicts(lease,node))return -ESTALE;
    unsigned kind=operation&~4U; /* LOCK_NB */
    if((operation&~(1U|2U|4U|8U)) ||
       (kind!=1U && kind!=2U && kind!=8U))return -EINVAL;
    struct vfs_flock_entry *mine=NULL,*empty=NULL;
    for(unsigned i=0;i<NAS_VFS_FLOCK_LIMIT;i++) {
        struct vfs_flock_entry *entry=&vfs_flocks[i];
        if(!entry->file_owner) {
            if(!empty)empty=entry;
            continue;
        }
        if(entry->file_owner==owner) {
            mine=entry;
            continue;
        }
        if(kind!=8U && flock_matches_node(entry,lease) &&
           (kind==2U || entry->exclusive))return -EWOULDBLOCK;
    }
    if(mine)*mine=(struct vfs_flock_entry){0};
    if(kind==8U)return 0;
    struct vfs_flock_entry *target=mine?mine:empty;
    if(!target)return -ENOLCK;
    *target=(struct vfs_flock_entry){
        .backing=lease->backing,.ino=node->ino,.backend_inode=node->inode,
        .file_owner=owner,.exclusive=kind==2U
    };
    return 0;
}
void nas_vfs_release_flock(const void *owner) {
    if(!owner)return;
    for(unsigned i=0;i<NAS_VFS_FLOCK_LIMIT;i++)
        if(vfs_flocks[i].file_owner==owner)
            vfs_flocks[i]=(struct vfs_flock_entry){0};
}
int nas_vfs_lock_snapshot(unsigned ordinal,struct nas_vfs_lock_snapshot *out) {
    if(!out)return -EINVAL;
    unsigned found=0;
    for(struct inode_lease_chunk *chunk=lease_chunks;chunk;chunk=chunk->next)
        for(unsigned i=0;i<NAS_VFS_LEASE_CHUNK_SIZE;i++) {
            const struct inode_size_lease *lease=&chunk->slots[i];
            if(!lease->refs)continue;
            for(unsigned k=0;k<lease->posix_locks.count;k++) {
                const struct nas_posix_lock *lock=&lease->posix_locks.entries[k];
                if(found++!=ordinal)continue;
                *out=(struct nas_vfs_lock_snapshot){
                    .ino=lease->ino,.pid=lock->pid,
                    .start=lock->start,.end=lock->end,
                    .exclusive=lock->type==NAS_LOCK_WRITE
                };
                return 0;
            }
        }
    for(unsigned i=0;i<NAS_VFS_FLOCK_LIMIT;i++) {
        const struct vfs_flock_entry *lock=&vfs_flocks[i];
        if(!lock->file_owner)continue;
        if(found++!=ordinal)continue;
        *out=(struct nas_vfs_lock_snapshot){
            .ino=lock->ino,.file_owner=lock->file_owner,
            .start=0,.end=UINT64_MAX,.flock=true,
            .exclusive=lock->exclusive
        };
        return 0;
    }
    return -ENOENT;
}
uint64_t nas_vfs_node_size(const struct nas_fs_node *node) {
    if(!node)return 0;
    struct inode_size_lease *lease=inode_lease(node);
    return lease && !lease_conflicts(lease,node) ? lease->size : node->size;
}
int nas_vfs_getattr(const struct nas_fs_node *node,struct nas_fs_node *out) {
    if(!out)return -EINVAL;
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    struct inode_size_lease *lease=inode_lease(node);
    if(lease_conflicts(lease,node))return -ESTALE;
    struct nas_fs_node attributes=provider;
    if(node->filesystem->getattr) {
        int rc=node->filesystem->getattr(&provider,&attributes);
        if(rc)return rc;
        if(attributes.filesystem!=provider.filesystem || attributes.mount!=provider.mount ||
           attributes.inode!=provider.inode || attributes.ino!=provider.ino ||
           attributes.rdev!=provider.rdev ||
           attributes.mount_id!=provider.mount_id ||
           attributes.is_dir!=provider.is_dir)return -ESTALE;
    }
    /* Provider metadata does not change the caller's visible attachment. */
    attributes.mount=node->mount;
    attributes.mount_id=node->mount_id;
    if(lease)attributes.size=lease->size;
    *out=attributes;
    return 0;
}
static void publish_inode_size(const struct nas_fs_node *node,uint64_t size) {
    struct inode_size_lease *lease=inode_lease(node);
    if(lease && !lease_conflicts(lease,node))lease->size=size;
}
/* A mount is an owned attachment to its *covered parent inode*, not
 * merely a path prefix. The parent mount retains one child reference until
 * detach, independent of the File/cwd inode leases. This is the first
 * counted mount-tree seam (Linux vfsmount, NaOS mnt_parent/mountpoint). */
struct mount_slot {
    /* VFS owns a stable superblock and mountpoint snapshot for the entire
     * attachment lifetime. Its registration pointer is only an unmount
     * token. Slots are never relocated or compacted. */
    bool used;
    /* Live backend identity, but visible solely in the receipt's view. */
    bool private_attachment,private_disconnected;
    const struct nas_vfs_mount *registration;
    struct nas_vfs_mount superblock;
    char path[256];
    char source_label[64];
    char covered_name[256];
    uint32_t open_refs,child_refs,private_writers;
    /* A view holds a backend incarnation without manufacturing an inode
     * lease. For now normal unmount is conservatively busy while retained. */
    uint32_t view_refs;
    uint64_t device_id;
    /* Registered backing identity is separate from namespace attachment.
     * NULL means the slot itself owns the provider (all published mounts
     * today). A future alias must retain this exact live owner/generation
     * for its entire lifetime; it cannot point at another alias. */
    struct inode_backing_identity backing;
    /* Lazily resolved immutable root inode for Linux statx. Resolve once,
     * not by an ext4 directory read for every userspace statx call. The
     * mount slot is zeroed on every detach/reuse and remains address-stable. */
    uint64_t statx_root_ino;
    bool statx_root_cached;
    /* Genuine owning attachment anchors: these Paths own parent Dentry,
     * covered Dentry and all corresponding ancestor/mount references.
     * No second legacy inode pin exists beside the Dentry owner. A
     * missing bootstrap covered name has only a parent Path, not a fake
     * inode. The mount slot itself is stable until unregistration. */
    struct nas_vfs_path parent_path,covered_path,alias_source;
};
/* The ONLY parent/covered identity authority is the Dentry owned by
 * each mount's Path. These helpers are implemented after the concrete
 * Dentry definition; no tuple copy can drift from the Path object. */
static const struct nas_fs_node *mount_parent_inode(
    const struct mount_slot *slot);
static const struct nas_fs_node *mount_covered_inode(
    const struct mount_slot *slot);
static const struct nas_fs_node *dentry_node(const struct nas_vfs_dentry *d);
static int alias_provider_path(const struct nas_vfs_path *source,
                    char *relative,size_t capacity,
                    const struct nas_vfs_dentry **anchor);

static bool mount_project_edge(const struct mount_slot *slot,
                               const struct nas_vfs_dentry **parent,
                               const char **name);
static uint64_t next_device_id=8;
/* Immutable-address attachment storage: 16 static boot slots and 16-slot
 * heap chunks. A published superblock never moves, even as capacity grows.
 * Reuse changes the monotonically increasing device incarnation. */
struct mount_slot_chunk {
    struct mount_slot_chunk *next;
    struct mount_slot slots[NAS_VFS_MOUNT_CHUNK_SIZE];
};
static struct mount_slot bootstrap_mounts[NAS_VFS_MOUNT_CHUNK_SIZE];
static struct mount_slot_chunk *mount_chunks;
static unsigned mount_slots=NAS_VFS_MOUNT_CHUNK_SIZE;
static struct mount_slot *mount_slot_at(unsigned index) {
    if(index<NAS_VFS_MOUNT_CHUNK_SIZE)return &bootstrap_mounts[index];
    index-=NAS_VFS_MOUNT_CHUNK_SIZE;
    for(struct mount_slot_chunk *chunk=mount_chunks;chunk;chunk=chunk->next) {
        if(index<NAS_VFS_MOUNT_CHUNK_SIZE)return &chunk->slots[index];
        index-=NAS_VFS_MOUNT_CHUNK_SIZE;
    }
    return NULL;
}
/* An owned view is a membership projection of the live registry, not a
 * second mount tree. Slots remain address stable; explicit IDs protect
 * against reporting a recycled slot as part of the original view. */
struct mount_view_member {
    struct mount_slot *slot;
    uint64_t incarnation;
};
struct nas_vfs_mount_view {
    uint32_t refs;
    unsigned count,capacity;
    struct mount_view_member members[];
};
/* Namespace-visible traversal is separate from provider-slot liveness.
 * NULL view is the original live default; rootless boot remains valid. */
static const struct mount_slot *next_visible_attachment(
    const struct nas_vfs_mount_view *view,unsigned *cursor) {
    if(view) {
        while(*cursor<view->count) {
            const struct mount_view_member *member=&view->members[(*cursor)++];
            if(member->slot->used && !member->slot->private_disconnected &&
               member->slot->device_id==member->incarnation)
                return member->slot;
        }
        return NULL;
    }
    while(*cursor<mount_slots) {
        const struct mount_slot *slot=mount_slot_at((*cursor)++);
        if(slot->used && !slot->private_attachment)return slot;
    }
    return NULL;
}
static bool private_write_target(const struct nas_vfs_mount_view *view,
                                  const struct nas_fs_node *node) {
    if(!view)return false;
    /* Disconnected mounts are not topology, but owned Paths in their
     * private filesystem remain legal I/O and create anchors. */
    for(unsigned i=0;i<view->count;i++) {
        const struct mount_view_member *m=&view->members[i];
        const struct mount_slot *slot=m->slot;
        if(!slot->used || slot->device_id!=m->incarnation ||
           !slot->private_attachment || slot_super_read_only(slot) ||
           slot->superblock.attachment_read_only)continue;
        if(!node || (&slot->superblock==node->mount &&
                     slot->device_id==node->mount_id))return true;
    }
    return false;
}
/* Heap allocation is only needed after all static slots have owners.
 * Keep allocated chunks for reuse so stale borrowed pointers can be
 * recognized without ever dereferencing freed mount metadata. */
static int grow_mount_slots(void) {
    if(mount_slots>=NAS_VFS_MOUNT_MAX)return -ENOSPC;
    struct mount_slot_chunk *chunk=nas_heap_calloc(1,sizeof(*chunk));
    if(!chunk)return -ENOMEM;
    if(!mount_chunks)mount_chunks=chunk;
    else {
        struct mount_slot_chunk *tail=mount_chunks;
        while(tail->next)tail=tail->next;
        tail->next=chunk;
    }
    mount_slots+=NAS_VFS_MOUNT_CHUNK_SIZE;
    return 0;
}
static bool defaults_ready;
static bool external_boot_root_pending;
void nas_vfs_register_default_mounts(void);
int nas_vfs_register_pseudo_mounts(void);
static void ensure_defaults(void) {
    if (defaults_ready || external_boot_root_pending) return;
    defaults_ready = true;
    nas_vfs_register_default_mounts();
}
int nas_vfs_prepare_external_boot_root(void) {
    if(defaults_ready || external_boot_root_pending)
        return -EBUSY;
    for(unsigned i=0;i<mount_slots;i++)
        if(mount_slot_at(i)->used)return -EBUSY;
    external_boot_root_pending=true;
    return 0;
}
/* Every inode data/control operation validates the SAME live mount and
 * incarnation that File/open, stat and the refcounted lease table own.
 * A borrowed snapshot from a detached mount must never call into a
 * destroyed device adapter. A recycled ino with a different backend
 * identity must not reach any provider before the final old File closes. */
/* Resolve only stable slot identity; do not dereference a stale mount or
 * run a provider callback when acquiring/releasing a counted write owner. */
static struct mount_slot *node_attachment_slot(const struct nas_fs_node *node) {
    if(!node || !node->mount || !node->mount_id)return NULL;
    for(unsigned i=0;i<mount_slots;i++) {
        struct mount_slot *slot=mount_slot_at(i);
        if(slot->used && &slot->superblock==node->mount &&
           slot->device_id==node->mount_id)return slot;
    }
    return NULL;
}
static struct inode_backing_identity slot_backing(const struct mount_slot *slot) {
    if(!slot->backing.slot)
        return (struct inode_backing_identity){slot,slot->device_id};
    const struct mount_slot *owner=slot->backing.slot;
    if(!owner->used || owner->backing.slot ||
       owner->device_id!=slot->backing.generation ||
       owner->superblock.type!=slot->superblock.type ||
       owner->superblock.worker_io!=slot->superblock.worker_io ||
       owner->superblock.private_data!=slot->superblock.private_data)
        return (struct inode_backing_identity){0};
    return slot->backing;
}
/* Backing policy is live; attachment policy is an independent overlay.
 * Do not copy the old provider RO bit into an alias and then trust it. */
static bool slot_super_read_only(const struct mount_slot *slot) {
    if(!slot)return true;
    const struct inode_backing_identity key=slot_backing(slot);
    return !key.slot || key.slot->superblock.read_only ||
           key.slot->superblock.type->read_only;
}
static struct inode_backing_identity node_backing(const struct nas_fs_node *node) {
    const struct mount_slot *slot=node_attachment_slot(node);
    return slot && node->filesystem==slot->superblock.type ?
        slot_backing(slot) : (struct inode_backing_identity){0};
}
static struct nas_fs_node node_on_backing(const struct nas_fs_node *node,
                                          struct inode_backing_identity key) {
    struct nas_fs_node backing=*node;
    backing.mount=&key.slot->superblock;
    backing.mount_id=key.generation;
    return backing;
}
bool nas_vfs_nodes_same_backing_inode(const struct nas_fs_node *a,
                                     const struct nas_fs_node *b) {
    return a && b && a->ino==b->ino && a->inode==b->inode &&
           backing_equal(node_backing(a),node_backing(b));
}
static struct inode_attachment_hold *attachment_hold(
    struct inode_size_lease *lease,const struct mount_slot *slot) {
    for(struct inode_attachment_hold *h=&lease->anchor;h;h=h->next)
        if(h->pins && h->slot==slot && h->generation==slot->device_id)return h;
    return NULL;
}
static struct inode_attachment_hold *reserve_attachment_hold(
    struct inode_size_lease *lease,const struct mount_slot *slot) {
    struct inode_attachment_hold *hold=attachment_hold(lease,slot);
    if(hold)return hold;
    if(!lease->anchor.pins) {
        hold=&lease->anchor;
    } else {
        hold=nas_heap_calloc(1,sizeof(*hold));
        if(!hold)return NULL;
        hold->next=lease->anchor.next;
        lease->anchor.next=hold;
    }
    hold->slot=slot;
    hold->generation=slot->device_id;
    return hold;
}
static void release_attachment_hold(struct inode_size_lease *lease,
                                    struct inode_attachment_hold *hold) {
    if(hold==&lease->anchor) {
        hold->slot=NULL;
        hold->generation=0;
        return;
    }
    struct inode_attachment_hold **link=&lease->anchor.next;
    while(*link!=hold)link=&(*link)->next;
    *link=hold->next;
    if(!nas_heap_free(hold))__builtin_trap();
}
int nas_vfs_private_writer_get(const struct nas_fs_node *node,bool *held) {
    if(!held)return -EINVAL;
    *held=false;
    struct mount_slot *slot=node_attachment_slot(node);
    if(!slot || !slot->open_refs)return -ESTALE;
    if(!slot->private_attachment)return 0;
    struct inode_size_lease *lease=inode_lease(node);
    if(!lease || lease_conflicts(lease,node))return -ESTALE;
    struct inode_attachment_hold *hold=attachment_hold(lease,slot);
    if(!hold || hold->writers>=hold->pins)return -ESTALE;
    if(slot->superblock.attachment_read_only || slot_super_read_only(slot))return -EROFS;
    if(slot->private_writers==UINT32_MAX)return -EMFILE;
    ++slot->private_writers;
    ++hold->writers;
    *held=true;
    return 0;
}
int nas_vfs_private_writer_put(const struct nas_fs_node *node) {
    struct mount_slot *slot=node_attachment_slot(node);
    if(!slot || !slot->private_attachment || !slot->open_refs ||
       !slot->private_writers)return -ESTALE;
    struct inode_size_lease *lease=inode_lease(node);
    if(!lease || lease_conflicts(lease,node))return -ESTALE;
    struct inode_attachment_hold *hold=attachment_hold(lease,slot);
    if(!hold || !hold->writers)return -ESTALE;
    --hold->writers;
    --slot->private_writers;
    return 0;
}
static int vfs_node_checked(const struct nas_fs_node *node,struct nas_fs_node *provider) {
    if(!node || !node->filesystem || !node->mount)return -EINVAL;
    ensure_defaults();
    /* Never dereference node->mount before finding its registered, live
     * attachment. An old borrowed snapshot may retain a freed descriptor
     * address after umount. */
    for(unsigned i=0;i<mount_slots;i++)
        if(mount_slot_at(i)->used &&
           &mount_slot_at(i)->superblock==node->mount) {
            if(node->mount_id!=mount_slot_at(i)->device_id)return -ESTALE;
            if(worker_mount_denied(node->mount))return -EBUSY;
            if(node->filesystem!=node->mount->type)return -EINVAL;
            const struct inode_backing_identity key=slot_backing(mount_slot_at(i));
            if(!key.slot || lease_conflicts(inode_lease(node),node))return -ESTALE;
            struct nas_fs_node backing=node_on_backing(node,key);
            int rc=node->filesystem->validate_inode ?
                   node->filesystem->validate_inode(&backing) : 0;
            if(!rc && provider)*provider=backing;
            return rc;
        }
    return -ENODEV;
}
/* Alias roots are the actual pinned source directory, not a call on
 * a copied superblock which would manufacture a different inode. */
static int attachment_root(const struct mount_slot *slot,struct nas_fs_node *out) {
    const struct nas_vfs_mount *mnt=&slot->superblock;
    if(slot->alias_source.dentry) {
        const struct nas_fs_node *anchor=dentry_node(slot->alias_source.dentry);
        if(!anchor || !backing_equal(node_backing(anchor),slot_backing(slot)))
            return -ESTALE;
        *out=*anchor;
    } else {
        int rc=mnt->type->root(mnt,out);
        if(rc)return rc;
    }
    out->filesystem=mnt->type;
    out->mount=mnt;
    out->mount_id=slot->device_id;
    return 0;
}
static int vfs_node_status(const struct nas_fs_node *node) {
    return vfs_node_checked(node,NULL);
}
/* Mountpoint lexical validation applies only to registration. Path routing
 * belongs to component namei and the owned Dentry/Mount graph. */
static bool mutable_alias_mount_busy(const struct nas_vfs_dentry *parent,
                                     const struct nas_vfs_dentry *target);
static bool canonical_mountpoint(const char *path) {
    if(!path || path[0]!='/')return false;
    size_t n=strlen(path);
    if(n==1)return true;
    if(n<2 || n>=256 || path[n-1]=='/')return false;
    size_t start=1;
    for(size_t i=1;i<=n;i++) {
        if(i<n && path[i]!='/')continue;
        size_t length=i-start;
        if(!length || (length==1 && path[start]=='.') ||
           (length==2 && path[start]=='.' && path[start+1]=='.'))
            return false;
        start=i+1;
    }
    return true;
}
static bool mount_matches(const char *prefix, const char *path) {
    size_t n = strlen(prefix);
    if (n==1 && prefix[0]=='/') return path[0]=='/';
    return !strncmp(prefix,path,n) && (path[n]=='/' || path[n]==0);
}
int nas_vfs_register_mount(const struct nas_vfs_mount *mount) {
    /* A selected external / must be attached first: registering bootfs /
     * and then replacing it would strand /dev and /proc parent Dentries. */
    bool initial_root=mount && external_boot_root_pending &&
                      mount->mountpoint && !strcmp(mount->mountpoint,"/");
    if(external_boot_root_pending && !initial_root)return -EBUSY;
    if(!initial_root)ensure_defaults();
    if (!mount || mount->private_restrictions || mount->attachment_read_only || !mount->type || !mount->type->root ||
        !mount->type->lookup_child || !mount->type->name ||
        !canonical_mountpoint(mount->mountpoint))
        return -EINVAL;
    unsigned slot=mount_slots;
    for(unsigned i=0;i<mount_slots;i++) {
        if(mount_slot_at(i)->used) {
            /* One registration token owns at most one live mount, even if
             * its caller later mutates the borrowed source descriptor. */
            if(mount_slot_at(i)->registration==mount ||
               (!mount_slot_at(i)->private_attachment &&
                !strcmp(mount_slot_at(i)->path,mount->mountpoint)))return -EEXIST;
        } else if(slot==mount_slots)slot=i;
    }
    if(slot==mount_slots && mount_slots>=NAS_VFS_MOUNT_MAX)return -ENOSPC;
    /* Bind the attachment to the real parent inode. String prefix mount
     * selection alone is insufficient: a symlink alias or moved parent
     * could otherwise silently redirect a mounted subtree. */
    struct nas_fs_node parent={0},covered={0};
    bool has_parent=false,has_covered=false;
    unsigned parent_slot=mount_slots;
    /* Validate both the parent and the covered mountpoint inode before
     * adding the new mount. The prefix selector must not mask a regular
     * file at the mount target, nor invent intermediate directories.
     * A missing / itself is the ONLY direct-ELF bootstrap exception. */
    if(strcmp(mount->mountpoint,"/")) {
        char parent_path[256],resolved[256];
        size_t len=strlen(mount->mountpoint);
        memcpy(parent_path,mount->mountpoint,len+1);
        while(len>1 && parent_path[len-1]!='/')len--;
        if(len>1)len--;
        parent_path[len]=0;
        int parent_rc=nas_fs_lookup_node(parent_path,true,&parent,resolved);
        if(parent_rc==-ENOENT) {
            /* A root-less bootstrap is opt-in, not an implicit behavior
             * of ordinary mounts. Never synthesize intermediate parents. */
            if(!mount->allow_missing_mountpoint ||
               strcmp(parent_path,"/"))return -ENOENT;
            struct nas_fs_node root;
            int root_rc=nas_vfs_lookup("/",&root);
            if(root_rc!=-ENOENT)return root_rc?root_rc:-ENOENT;
        } else {
            if(parent_rc)return parent_rc;
            if(!parent.is_dir)return -ENOTDIR;
            /* The mountpoint is already a canonical path. Linux resolves
             * mounting through a symlink before attachment; until a fully
             * owned dentry API exists, refuse an ambiguous alias instead
             * of creating a mount at the wrong name. */
            if(strcmp(parent_path,resolved))return -EINVAL;
            for(unsigned i=0;i<mount_slots;i++)
                if(mount_slot_at(i)->used &&
                   &mount_slot_at(i)->superblock==parent.mount) {
                    parent_slot=i;break;
                }
            if(parent_slot==mount_slots)return -ENODEV;
            if(mount_slot_at(parent_slot)->child_refs==UINT32_MAX)
                return -EMFILE;
            has_parent=true;
        }
        int covered_rc=nas_fs_lookup_node(mount->mountpoint,true,
                                           &covered,resolved);
        if(!covered_rc) {
            if(!covered.is_dir)return -ENOTDIR;
            /* The target itself can be a symlink, not just its parent.
             * Reject a spelling that resolves elsewhere until a counted
             * dentry attachment can represent Linux's actual mountpoint. */
            if(strcmp(resolved,mount->mountpoint))return -EINVAL;
            has_covered=true;
        }
        if(covered_rc && covered_rc!=-ENOENT)return covered_rc;
        /* Missing final targets are legal ONLY for explicitly designated
         * early-boot virtual attachments, never silently for mount(2). */
        if(covered_rc==-ENOENT && !mount->allow_missing_mountpoint)
            return -ENOENT;
    }
    if(next_device_id==UINT64_MAX)return -ENOSPC;
    /* Allocate the slot BEFORE acquiring owned parent/covered dentries.
     * A rejected allocation cannot leak an inode pin or partial mount. */
    if(slot==mount_slots) {
        int grow_rc=grow_mount_slots();
        if(grow_rc)return grow_rc;
    }
    struct mount_slot attached={0};
    if(has_parent) {
        /* Bind the exact existing parent directory to the same canonical
         * name that was checked above, BEFORE publishing this attachment.
         * A counted Path owns its inode, mount and parent Dentry chain. */
        char parent_path[256];
        size_t n=strlen(mount->mountpoint);
        while(n>1 && mount->mountpoint[n-1]!='/')--n;
        if(n>1)--n;
        memcpy(parent_path,mount->mountpoint,n);
        parent_path[n]=0;
        int rc=nas_vfs_path_bind(&parent,parent_path,
                                 &attached.parent_path);
        if(rc)return rc;
        if(has_covered) {
            rc=nas_vfs_path_bind(&covered,mount->mountpoint,
                                 &attached.covered_path);
            if(rc) {
                (void)nas_vfs_path_put(&attached.parent_path);
                return rc;
            }
        }
        if(mutable_alias_mount_busy(attached.parent_path.dentry,
                                    attached.covered_path.dentry)) {
            if(attached.covered_path.dentry)
                (void)nas_vfs_path_put(&attached.covered_path);
            (void)nas_vfs_path_put(&attached.parent_path);
            return -EBUSY;
        }
        const char *last=strrchr(mount->mountpoint,'/');
        if(!last || !last[1]) {
            if(attached.covered_path.dentry)
                (void)nas_vfs_path_put(&attached.covered_path);
            (void)nas_vfs_path_put(&attached.parent_path);
            return -EINVAL;
        }
        memcpy(attached.covered_name,last+1,strlen(last+1)+1);
    }
    /* All backing references acquired: publish at final immutable address.
     * No File, cwd or nested mount ever borrows a caller-owned descriptor. */
    attached.device_id=next_device_id++;
    attached.registration=mount;
    attached.superblock=*mount;
    const char *source=mount->source_label ? mount->source_label :
                       mount->type->name;
    if(strlen(source)>=sizeof(attached.source_label)) {
        if(attached.covered_path.dentry)
            (void)nas_vfs_path_put(&attached.covered_path);
        if(attached.parent_path.dentry)
            (void)nas_vfs_path_put(&attached.parent_path);
        return -ENAMETOOLONG;
    }
    memcpy(attached.source_label,source,strlen(source)+1);
    memcpy(attached.path,mount->mountpoint,strlen(mount->mountpoint)+1);
    (*mount_slot_at(slot))=attached;
    mount_slot_at(slot)->superblock.mountpoint=mount_slot_at(slot)->path;
    mount_slot_at(slot)->superblock.source_label=mount_slot_at(slot)->source_label;
    mount_slot_at(slot)->used=true;
    if(has_parent)++mount_slot_at(parent_slot)->child_refs;
    if(initial_root) {
        external_boot_root_pending=false;
        defaults_ready=true;
        int rc=nas_vfs_register_pseudo_mounts();
        if(rc) {
            /* No caller can observe a half-populated boot namespace. The
             * pseudo provider undoes its completed attachments before
             * reporting failure; remove this freshly published root too. */
            if(nas_vfs_unregister_mount(mount))return -EIO;
            defaults_ready=false;
            external_boot_root_pending=true;
            return rc;
        }
    }
    return 0;
}
/* The anonymous inode belongs to a genuine, already-mounted filesystem,
 * not to a fake mount or a transient /tmp pathname. Select its exact live
 * mount incarnation before allocation; the ordinary mount+inode lease is
 * the ONLY lifetime owner after this function returns. The optional
 * provider rollback hook covers the gap between inode allocation and pin.
 *
 * Single-CPU VFS: like O_CREAT the allocation/pin transaction cannot race
 * with umount, but that invariant will need locking before preemptive SMP. */
int nas_vfs_create_anonymous(const struct nas_vfs_type *type,uint64_t mode,
                             struct nas_fs_node *owned) {
    if(!owned || !type)return -EINVAL;
    *owned=(struct nas_fs_node){0};
    if(!type->create_anonymous || !type->abort_anonymous ||
       !type->last_inode_unpin)return -EOPNOTSUPP;
    ensure_defaults();
    bool found_mount=false;
    for(unsigned i=0;i<mount_slots;i++) {
        const struct mount_slot *slot=mount_slot_at(i);
        if(!slot->used || slot->private_attachment ||
           slot->superblock.type!=type)continue;
        found_mount=true;
        if(slot->superblock.read_only || type->read_only)continue;
        if(slot->open_refs==UINT32_MAX)return -EMFILE;
        /* Reserve heap capacity for a new inode lease BEFORE publishing an
         * orphan. A pin failure still executes the explicit abort path. */
        if(!free_inode_lease_slot())return -ENOMEM;
        struct nas_fs_node node={0};
        int rc=type->create_anonymous(&slot->superblock,mode,&node);
        if(rc)return rc;
        /* Provider cannot pass a named inode or another inode type off as
         * memfd backing; no path or Dentry should ever be constructed. */
        if(!node.inode || !node.ino || node.nlink || node.is_dir ||
           (node.mode&0170000U)!=0100000U) {
            type->abort_anonymous(&node);
            return -EIO;
        }
        node.mount=&slot->superblock;
        node.mount_id=slot->device_id;
        node.filesystem=type;
        if(nas_dac_nonroot()) {
            if(!type->chown)rc=-EOPNOTSUPP;
            else rc=type->chown(&node,
                 nas_current_task->credentials.fsuid,
                 nas_current_task->credentials.fsgid);
            if(rc) {
                type->abort_anonymous(&node);
                return rc;
            }
            node.uid=nas_current_task->credentials.fsuid;
            node.gid=nas_current_task->credentials.fsgid;
        }
        rc=nas_vfs_node_pin(&node);
        if(rc) {
            type->abort_anonymous(&node);
            return rc;
        }
        *owned=node;
        return 0;
    }
    return found_mount ? -EROFS:-ENODEV;
}
int nas_vfs_statx_mount_identity(uint64_t attachment,uint64_t ino,
                                 uint64_t *mount_id,bool *is_mount_root) {
    if(!attachment || !ino || !mount_id || !is_mount_root)return -EINVAL;
    *mount_id=0;
    *is_mount_root=false;
    ensure_defaults();
    /* The input is the owned mount incarnation, not a stat device number.
     * Re-attaching a filesystem never reuses a published mount ID. */
    for(unsigned i=0;i<mount_slots;i++) {
        struct mount_slot *slot=mount_slot_at(i);
        if(!slot->used || slot->device_id!=attachment)continue;
        if(worker_mount_denied(&slot->superblock))return -EBUSY;
        if(!slot->statx_root_cached) {
            struct nas_fs_node root={0};
            int rc=attachment_root(slot,&root);
            if(rc)return rc;
            if(!root.is_dir || !root.ino)return -EIO;
            slot->statx_root_ino=root.ino;
            slot->statx_root_cached=true;
        }
        *mount_id=slot->device_id;
        *is_mount_root=(slot->statx_root_ino==ino);
        return 0;
    }
    return -ENOENT; /* Boot CPIO/device synthetic metadata is not a mount. */
}
static void mount_view_drop_members(struct nas_vfs_mount_view *view) {
    while(view->count) {
        struct mount_view_member member=view->members[--view->count];
        /* Detach is blocked while leased, so reuse is an invariant error. */
        if(!member.slot->used || member.slot->device_id!=member.incarnation ||
           !member.slot->view_refs)__builtin_trap();
        --member.slot->view_refs;
    }
}
int nas_vfs_mount_view_capture(struct nas_vfs_mount_view **out) {
    if(!out)return -EINVAL;
    *out=NULL;
    ensure_defaults();
    /* Registry and heap obey the single-CPU, process-context VFS rule.
     * Bound allocation by slot capacity; retain only actual members. */
    unsigned capacity=mount_slots+NAS_VFS_MOUNT_CHUNK_SIZE;
    if(capacity>NAS_VFS_MOUNT_MAX)capacity=NAS_VFS_MOUNT_MAX;
    struct nas_vfs_mount_view *view=nas_heap_alloc(
        sizeof(*view)+(size_t)capacity*sizeof(*view->members));
    if(!view)return -ENOMEM;
    view->refs=1;
    view->count=0;
    view->capacity=capacity;
    int rc=0;
    for(unsigned i=0;i<mount_slots;i++) {
        struct mount_slot *slot=mount_slot_at(i);
        if(!slot->used || slot->private_attachment)continue;
        if(!slot->device_id) {rc=-ESTALE;break;}
        if(slot->view_refs==UINT32_MAX) {rc=-EMFILE;break;}
        ++slot->view_refs;
        view->members[view->count++]=(struct mount_view_member){
            .slot=slot,.incarnation=slot->device_id
        };
    }
    /* Validate real parent membership, not path prefixes. Every rootless
     * top-level attachment has no parent, so there can be many such entries. */
    for(unsigned i=0;!rc && i<view->count;i++) {
        const struct mount_slot *slot=view->members[i].slot;
        const struct nas_fs_node *parent=mount_parent_inode(slot);
        if(!parent)continue;
        unsigned j=0;
        for(;j<view->count;j++)
            if(i!=j && view->members[j].incarnation==parent->mount_id &&
               &view->members[j].slot->superblock==parent->mount)
                break;
        if(j==view->count)rc=-ESTALE;
    }
    if(rc) {
        mount_view_drop_members(view);
        if(!nas_heap_free(view))__builtin_trap();
        return rc;
    }
    *out=view;
    return 0;
}
int nas_vfs_mount_view_get(struct nas_vfs_mount_view *view) {
    if(!view || !view->refs)return -EINVAL;
    if(view->refs==UINT32_MAX)return -EMFILE;
    ++view->refs;
    return 0;
}
void nas_vfs_mount_view_put(struct nas_vfs_mount_view *view) {
    if(!view)return;
    if(!view->refs)__builtin_trap();
    if(--view->refs)return;
    mount_view_drop_members(view);
    if(!nas_heap_free(view))__builtin_trap();
}
int nas_vfs_mount_view_snapshot(const struct nas_vfs_mount_view *view,
                              unsigned ordinal,
                           struct nas_vfs_mount_snapshot *out) {
    if(!out)return -EINVAL;
    *out=(struct nas_vfs_mount_snapshot){0};
    ensure_defaults();
    unsigned cursor=0;
    const struct mount_slot *slot;
    while((slot=next_visible_attachment(view,&cursor))) {
        const struct nas_vfs_dentry *edge_parent;
        if(!mount_project_edge(slot,&edge_parent,NULL))continue;
        if(ordinal--)continue;
        const struct nas_vfs_mount *mnt=&slot->superblock;
        const char *fstype=mnt->type->linux_fstype ?
                            mnt->type->linux_fstype : mnt->type->name;
        size_t type_length=strlen(fstype);
        if(type_length>=sizeof(out->fstype))return -ENAMETOOLONG;
        memcpy(out->source,slot->source_label,
               strlen(slot->source_label)+1);
        memcpy(out->fstype,fstype,type_length+1);
        if(slot->private_attachment) {
            int rc=nas_vfs_path_string_buf(&slot->covered_path,out->target,
                                           sizeof(out->target));
            if(rc)return rc;
        } else memcpy(out->target,slot->path,strlen(slot->path)+1);
        if(slot->alias_source.dentry) {
            int rc=alias_provider_path(&slot->alias_source,out->root,
                                           sizeof(out->root),NULL);
            if(rc)return rc;
        } else memcpy(out->root,"/",2);
        const struct nas_fs_node *parent=dentry_node(edge_parent);
        const struct inode_backing_identity key=slot_backing(slot);
        if(!key.slot)return -ESTALE;
        out->mount_id=slot->device_id;
        out->device=key.generation;
        out->parent_id=parent ? parent->mount_id : slot->device_id;
        out->super_read_only=slot_super_read_only(slot);
        out->read_only=out->super_read_only || mnt->attachment_read_only;
        out->private_restrictions=mnt->private_restrictions;
        out->permanent=mnt->permanent;
        return 0;
    }
    return -ENOENT;
}
int nas_vfs_mount_snapshot(unsigned ordinal,
                           struct nas_vfs_mount_snapshot *out) {
    return nas_vfs_mount_view_snapshot(NULL,ordinal,out);
}
/* User-space remount(2) changes ONE existing superblock in place. No
 * mount slot replacement, registration-token reuse or dentry invalidation.
 * The provider commits actual backing-store RO/RW mode first; only then
 * does VFS publish the same mode to all inode/open-file owners. */
int nas_vfs_remount_root(const char *linux_fstype,bool read_only) {
    if(linux_fstype && !*linux_fstype)return -EINVAL;
    ensure_defaults();
    for(unsigned i=0;i<mount_slots;i++) {
        struct mount_slot *slot=mount_slot_at(i);
        if(!slot->used || strcmp(slot->path,"/"))continue;
        struct nas_vfs_mount *mounted=&slot->superblock;
        const char *name=mounted->type->linux_fstype ?
                         mounted->type->linux_fstype : mounted->type->name;
        if(linux_fstype && strcmp(name,linux_fstype))return -EINVAL;
        if(!mounted->type->remount)return -EOPNOTSUPP;
        if(!read_only && mounted->type->read_only)return -EROFS;
        if(mounted->read_only==read_only)return 0;
        int rc=mounted->type->remount(mounted,read_only);
        if(!rc)mounted->read_only=read_only;
        return rc;
    }
    return -ENOENT;
}
/* Root selection is the ONLY direct mount-table lookup. Everything else
 * is resolved by the ONE component-aware namei engine in lookup.c. This
 * replaces the second longest-prefix walk, which duplicated filesystem
 * lookup, skipped symlink and '..' semantics, and bypassed mount crossings.
 *
 * A CPIO-less direct-ELF bootstrap genuinely has no '/' inode. Namei
 * treats that ENOENT as permission to cross a separately attached /mnt
 * on its first component; we must NOT manufacture a synthetic root here.
 * A borrowed root inode needs no pin: open/path owners acquire one. */
int nas_vfs_lookup(const char *absolute,struct nas_fs_node *out) {
    if(!absolute || !out || absolute[0]!='/')return -EINVAL;
    if(strlen(absolute)>=256)return -ENAMETOOLONG;
    ensure_defaults();
    if(strcmp(absolute,"/")) {
        char canonical[256];
        /* Direct callers historically inspect the final symlink itself.
         * Intermediate symlinks, dot/dotdot and mounts now use namei. */
        return nas_fs_lookup_node(absolute,false,out,canonical);
    }
    return nas_vfs_mount_view_lookup_root(NULL,out);
}
int nas_vfs_mount_view_lookup_root(const struct nas_vfs_mount_view *view,
                                  struct nas_fs_node *out) {
    if(!out)return -EINVAL;
    ensure_defaults();
    unsigned cursor=0;
    const struct mount_slot *slot;
    while((slot=next_visible_attachment(view,&cursor))) {
        if(strcmp(slot->path,"/"))continue;
        const struct nas_vfs_mount *mnt=&slot->superblock;
        if(worker_mount_denied(mnt))return -EBUSY;
        int rc=attachment_root(slot,out);
        if(!rc) {
            out->filesystem=mnt->type;
            out->mount=mnt;
            out->mount_id=slot->device_id;
        }
        return rc;
    }
    return -ENOENT;
}
/* Overlay fallback is NOT mount selection. The parent inode already tells
 * us the exact mounted upper layer. If it misses a name, the VFS traverses
 * its OWN pinned covered Dentry in the lower layer, relative to this one
 * attachment. No global longest-prefix retry, no other mount registry
 * search, no providers interpreting a VFS absolute pathname.
 *
 * This keeps the historical CPIO /tmp overlay while letting ordinary
 * disk, RAM, proc and independent third-party providers use one namei.
 * The covered parent remains pinned for the upper mount's lifetime. */
static int lookup_covered_underlay(const struct nas_fs_node *upper_parent,
                                   const char *absolute,
                                   struct nas_fs_node *out) {
    const struct mount_slot *slot=NULL;
    for(unsigned i=0;i<mount_slots;i++) {
        if(mount_slot_at(i)->used &&
           &mount_slot_at(i)->superblock==upper_parent->mount) {
            slot=mount_slot_at(i);break;
        }
    }
    if(!slot || !slot->superblock.fallback_on_miss)return -ENOENT;
    const struct nas_fs_node *covered=mount_covered_inode(slot);
    if(!covered)return -ENOENT;
    /* The canonical name, not the user's raw spelling, is the sole
     * transitional projection needed by the legacy CPIO overlay. A
     * missing/moved attachment cannot accidentally fall through to an
     * unrelated pathname in the underlying root. */
    if(!mount_matches(slot->path,absolute))return -ENOENT;
    const char *tail=absolute+strlen(slot->path);
    while(*tail=='/')++tail;
    if(!*tail)return -ENOENT;
    int rc=vfs_node_status(covered);
    if(rc)return rc;
    struct nas_fs_node current=*covered;
    while(*tail) {
        if(!current.is_dir)return -ENOTDIR;
        char name[256];unsigned n=0;
        while(tail[n] && tail[n]!='/') {
            if(n>=255)return -ENAMETOOLONG;
            name[n]=tail[n];++n;
        }
        name[n]=0;
        if(!n || (n==1 && name[0]=='.') ||
           (n==2 && name[0]=='.' && name[1]=='.'))
            return -EINVAL;
        struct nas_fs_node next={0};
        rc=vfs_node_status(&current);
        if(rc)return rc;
        rc=current.filesystem->lookup_child(&current,name,&next);
        if(rc)return rc;
        next.mount=current.mount;
        next.mount_id=current.mount_id;
        next.filesystem=current.filesystem;
        current=next;
        tail+=n;
        while(*tail=='/')++tail;
    }
    *out=current;
    return 0;
}

static int lookup_step_core(const struct nas_vfs_mount_view *view,
                            const struct nas_fs_node *parent,
                            const struct nas_vfs_dentry *parent_dentry,
                            const char *absolute,const char *name,
                            struct nas_fs_node *out) {
    if(!name || !name[0] || !out || (absolute && absolute[0]!='/') ||
       strchr(name,'/') ||
       (name[0]=='.' && (!name[1] ||
                         (name[1]=='.' && !name[2]))))
        return -EINVAL;
    ensure_defaults();
    /* Even a borrowed parent from a stale directory FD cannot cross an
     * attachment or route new lookups into a no-longer-mounted backend. */
    if(parent) {
        int status=vfs_node_status(parent);
        if(status)return status;
        if(!parent->is_dir)return -ENOTDIR;
        status=nas_dac_mode(parent,NAS_DAC_SEARCH);
        if(status)return status;
    } else if(nas_dac_nonroot())return -EACCES;
    /* Cross a mount only at the EXACT component-aligned mountpoint.
     * An open parent need not belong to the target mount. */
    unsigned cursor=0;
    const struct mount_slot *slot;
    while((slot=next_visible_attachment(view,&cursor))) {
        const struct nas_vfs_mount *mnt=&slot->superblock;
        const struct nas_vfs_dentry *edge_parent;
        const char *edge_name;
        if(!mount_project_edge(slot,&edge_parent,&edge_name))continue;
        /* The legacy node-only entry point cannot prove a private edge. */
        if(slot->private_attachment && parent_dentry!=edge_parent)continue;
        const struct nas_fs_node *anchor=dentry_node(edge_parent);
        if(anchor) {
            /* Match the EXACT owner of the mounted parent Dentry; no
             * parallel ino/pointer/mount tuple may become stale. */
            if(strcmp(name,edge_name) ||
               !parent || parent->mount!=anchor->mount ||
               parent->mount_id!=anchor->mount_id ||
               parent->ino!=anchor->ino ||
               parent->inode!=anchor->inode)
                continue;
        } else if(parent || strcmp(mnt->mountpoint,absolute))continue;
        if(worker_mount_denied(mnt))return -EBUSY;
        *out=(struct nas_fs_node){0};
        int rc=attachment_root(slot,out);
        if(!rc) {
            out->filesystem=mnt->type;
            out->mount=mnt;
            out->mount_id=slot->device_id;
        }
        return rc;
    }
    if(!parent || !parent->mount || !parent->filesystem)
        return -ENOENT;
    if(!parent->is_dir)return -ENOTDIR;
    int dac=nas_dac_mode(parent,NAS_DAC_SEARCH);
    if(dac)return dac;
    if(worker_mount_denied(parent->mount))return -EBUSY;
    *out=(struct nas_fs_node){0};
    const struct mount_slot *attachment=node_attachment_slot(parent);
    const struct nas_fs_node provider=attachment && attachment->alias_source.dentry ?
        node_on_backing(parent,slot_backing(attachment)) : *parent;
    int rc=parent->filesystem->lookup_child(&provider,name,out);
    if(!rc) {
        out->mount=parent->mount;
        out->filesystem=parent->filesystem;
        out->mount_id=parent->mount_id;
        return 0;
    }
    if(rc==-ENOENT && absolute && parent->mount->fallback_on_miss)
        return lookup_covered_underlay(parent,absolute,out);
    return rc;
}
int nas_vfs_lookup_step(const struct nas_fs_node *parent,const char *absolute,
                         const char *name,struct nas_fs_node *out) {
    return nas_vfs_mount_view_lookup_step(NULL,parent,absolute,name,out);
}
int nas_vfs_mount_view_lookup_step(const struct nas_vfs_mount_view *view,
                                  const struct nas_fs_node *parent,
                                  const char *absolute,const char *name,
                                  struct nas_fs_node *out) {
    if(!absolute)return -EINVAL; /* historical absolute-path API */
    return lookup_step_core(view,parent,NULL,absolute,name,out);
}
int nas_vfs_readlink(const struct nas_fs_node *node,char target[256]) {
    /* Dynamic procfd entries have S_IFLNK metadata but deliberately do not
     * opt into generic namei-follow: opening a procfd requires FD semantics,
     * not blindly reopening printable targets such as pipe:[N]. */
    if (!node || !node->filesystem ||
        (node->mode&0170000U)!=0120000U ||
        !node->filesystem->readlink)return -EINVAL;
    if(!target)return -EINVAL;
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    return node->filesystem->readlink(&provider,target);
}
int64_t nas_vfs_read_at(const struct nas_fs_node *node,uint64_t offset,
                        uint8_t *dst,uint64_t length) {
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(node->is_dir)return -EISDIR;
    if(!dst && length)return -EINVAL;
    if(!node->filesystem->read_at)return -EOPNOTSUPP;
    int64_t got=node->filesystem->read_at(&provider,offset,dst,length);
    if(got>0)inotify_emit_inode_and_parents(node,NAS_IN_ACCESS);
    return got>=0 && (uint64_t)got>length ? -EIO : got;
}
/* A real positive Dentry graph, not a string wrapper. Every Dentry owns
 * exactly one backend inode+mount lease and one parent Dentry reference;
 * a File/FS context owns the leaf. Cache entries only survive while they
 * have live owners. This is deliberately NOT a global unbounded negative
 * dentry cache, nor a second filesystem implementation. */
struct nas_vfs_dentry {
    struct nas_vfs_dentry *next,*parent,*hash_next;
    struct nas_fs_node node;
    unsigned refs;
    bool detached,private_disconnected_root,namespace_edge_invalidated;
    char name[256]; /* '/' root or '/mnt' for direct-ELF rootless bootstrap */
};
static struct nas_vfs_dentry *dentry_live;
/* A positive Dentry has two independent lifetimes: the name lookup index
 * contains only ACTIVE names, but File/FS/Mount refs can retain a detached
 * Dentry until the final put. A separate intrusive list owns inspection
 * and eventual destruction; neither list allocates on lookup.
 *
 * Names are keyed by parent Dentry AND mount incarnation. In particular,
 * the covered directory and a mounted root may have the same parent/name
 * while still denoting distinct inode objects in different mounts.
 * Single-CPU policy applies to all three ISAs until the future SMP phase. */
#define NAS_VFS_DENTRY_BUCKETS 257U
static struct nas_vfs_dentry *dentry_buckets[NAS_VFS_DENTRY_BUCKETS];
static unsigned dentry_bucket(const struct nas_vfs_dentry *parent,
                              const char *name,uint64_t mount_id) {
    uint32_t hash=2166136261U;
    uintptr_t address=(uintptr_t)parent;
    for(unsigned i=0;i<sizeof(address);i++) {
        hash=(hash^(uint8_t)address)*16777619U;
        address>>=8;
    }
    for(unsigned i=0;i<8;i++) {
        hash=(hash^(uint8_t)mount_id)*16777619U;
        mount_id>>=8;
    }
    for(const unsigned char *p=(const unsigned char *)name;*p;p++)
        hash=(hash^*p)*16777619U;
    return hash%NAS_VFS_DENTRY_BUCKETS;
}
static void dentry_index_insert(struct nas_vfs_dentry *d) {
    unsigned bucket=dentry_bucket(d->parent,d->name,d->node.mount_id);
    d->hash_next=dentry_buckets[bucket];
    dentry_buckets[bucket]=d;
}
/* Detaching does NOT put a Path or inode: existing open owners must keep
 * working after unlink, rename-overwrite and same-name inode reuse. */
static bool dentry_index_remove(struct nas_vfs_dentry *d) {
    unsigned bucket=dentry_bucket(d->parent,d->name,d->node.mount_id);
    struct nas_vfs_dentry **scan=&dentry_buckets[bucket];
    while(*scan && *scan!=d)scan=&(*scan)->hash_next;
    if(!*scan)return false;
    *scan=d->hash_next;
    d->hash_next=NULL;
    return true;
}
static void dentry_detach(struct nas_vfs_dentry *d) {
    if(!d || d->detached)return;
    (void)dentry_index_remove(d);
    d->detached=true;
}
static void dentry_invalidate_namespace(struct nas_vfs_dentry *d) {
    if(!d)return;
    dentry_detach(d);
    d->namespace_edge_invalidated=true;
}
static const struct nas_fs_node *dentry_node(const struct nas_vfs_dentry *d) {
    return d ? &d->node : NULL;
}
/* Project an attached mount from its covered Dentry, not its registration
 * spelling. Ancestor moves preserve the root's immediate edge and can be
 * rendered through the owned chain. Cover moves rekey the mounted root
 * and its receipt together. Disconnected edges are not namespace-visible;
 * unregistration still uses its separately counted anchors. */
static bool mount_project_edge(const struct mount_slot *slot,
                               const struct nas_vfs_dentry **parent,
                               const char **name) {
    const struct nas_vfs_dentry *d=slot->parent_path.dentry;
    const char *leaf=slot->covered_name;
    if(slot->private_attachment) {
        const struct nas_vfs_dentry *cover=slot->covered_path.dentry;
        if(!cover || !cover->parent || cover->parent!=d ||
           strcmp(cover->name,leaf))return false;
        for(const struct nas_vfs_dentry *p=cover;p;p=p->parent)
            if(p->detached)return false;
        d=cover->parent;
        leaf=cover->name;
    }
    if(parent)*parent=d;
    if(name)*name=leaf;
    return true;
}
static const struct nas_fs_node *mount_parent_inode(
    const struct mount_slot *slot) {
    if(!slot || !slot->parent_path.dentry)return NULL;
    return &slot->parent_path.dentry->node;
}
static const struct nas_fs_node *mount_covered_inode(
    const struct mount_slot *slot) {
    if(!slot || !slot->covered_path.dentry)return NULL;
    return &slot->covered_path.dentry->node;
}
/* Watchers receive inode events and their parent directories receive child
 * names. Enumerate VFS's already-owned positive Dentries; no additional
 * path walk, inode pin or syscall-layer event hooks are necessary. Hardlinks
 * legitimately produce one child event per currently resolved alias. */
static void inotify_emit_inode_and_parents(const struct nas_fs_node *node,
                                            uint32_t event) {
    nas_inotify_emit_node(node,event);
    for(struct nas_vfs_dentry *d=dentry_live;d;d=d->next)
        if(!d->detached && d->parent && !d->parent->detached &&
           nas_fs_node_same_identity(&d->node,node))
            nas_inotify_emit_child(&d->parent->node,d->name,
                                   event,0,node->is_dir);
}
void nas_vfs_notify_file_close(const struct nas_fs_node *node,bool writable) {
    if(node)inotify_emit_inode_and_parents(node,
                    writable?NAS_IN_CLOSE_WRITE:NAS_IN_CLOSE_NOWRITE);
}
static int dentry_ref(struct nas_vfs_dentry *entry) {
    if(!entry || !entry->refs || entry->refs==UINT32_MAX)
        return -EMFILE;
    ++entry->refs;
    return 0;
}
static int dentry_put(struct nas_vfs_dentry *entry) {
    if(!entry || !entry->refs)return -EINVAL;
    int first_error=0;
    /* Releasing one deep Path may drop its entire ancestor chain. A
     * recursive destructor consumes a C frame per path component and
     * could overflow NaSeed's bounded kernel stack. Walk iteratively. */
    while(entry) {
        if(!entry->refs)return first_error ? first_error : -EINVAL;
        if(--entry->refs)break;
        struct nas_vfs_dentry **slot=&dentry_live;
        while(*slot && *slot!=entry)slot=&(*slot)->next;
        if(!*slot)return -EIO;
        *slot=entry->next;
        if(!entry->detached && !entry->private_disconnected_root &&
           !dentry_index_remove(entry) && !first_error)
            first_error=-EIO;
        struct nas_vfs_dentry *parent=entry->parent;
        int rc=nas_vfs_node_unpin(&entry->node);
        if(rc && !first_error)first_error=rc;
        if(!nas_heap_free(entry) && !first_error)first_error=-EIO;
        /* Keep releasing parent owners even if a provider reported an
         * error: otherwise a failed final inode callback leaks mounts. */
        entry=parent;
    }
    return first_error;
}
static struct nas_vfs_dentry *dentry_find(struct nas_vfs_dentry *parent,
                                         const char *name,
                                         const struct nas_fs_node *node) {
    unsigned bucket=dentry_bucket(parent,name,node->mount_id);
    struct nas_vfs_dentry *d=dentry_buckets[bucket];
    while(d) {
        /* dentry_detach unlinks this entry from its hash chain. Retain
         * the successor first so same-name inode reuse never skips a
         * colliding entry (or returns an already detached inode). */
        struct nas_vfs_dentry *next=d->hash_next;
        if(d->parent==parent && !strcmp(d->name,name) &&
           d->node.mount_id==node->mount_id &&
           d->node.mount==node->mount) {
            if(nas_fs_node_same_identity(&d->node,node))return d;
            dentry_detach(d);
        }
        d=next;
    }
    return NULL;
}
static int dentry_acquire_ready(struct nas_vfs_dentry *parent,const char *name,
                                const struct nas_fs_node *inode,
                                struct nas_vfs_dentry *reserved,
                                struct nas_vfs_dentry **result) {
    struct nas_vfs_dentry *found=dentry_find(parent,name,inode);
    if(found) {
        int rc=dentry_ref(found);
        if(!rc)*result=found;
        return rc;
    }
    struct nas_vfs_dentry *d=reserved ? reserved :
                             nas_heap_calloc(1,sizeof(*d));
    if(!d)return -ENOMEM;
    int rc=nas_vfs_node_pin(inode);
    if(rc) {
        if(!reserved)(void)nas_heap_free(d);
        return rc;
    }
    if(parent && (rc=dentry_ref(parent))) {
        (void)nas_vfs_node_unpin(inode);
        if(!reserved)(void)nas_heap_free(d);
        return rc;
    }
    size_t length=strlen(name);
    if(length>=sizeof(d->name)) {
        if(parent)(void)dentry_put(parent);
        (void)nas_vfs_node_unpin(inode);
        if(!reserved)(void)nas_heap_free(d);
        return -ENAMETOOLONG;
    }
    memcpy(d->name,name,length+1);
    d->node=*inode;
    d->refs=1;
    d->parent=parent;
    d->next=dentry_live;
    dentry_live=d;
    dentry_index_insert(d);
    *result=d;
    return 0;
}
static int dentry_acquire(struct nas_vfs_dentry *parent,const char *name,
                          const struct nas_fs_node *inode,
                          struct nas_vfs_dentry **result) {
    return dentry_acquire_ready(parent,name,inode,NULL,result);
}
int nas_vfs_path_bind(const struct nas_fs_node *inode,
                      const char *canonical,struct nas_vfs_path *out) {
    if(!inode || !canonical || !out || canonical[0]!='/')
        return -EINVAL;
    *out=(struct nas_vfs_path){0};
    size_t length=strlen(canonical);
    if(length>=256)return -ENAMETOOLONG;
    struct nas_vfs_dentry *current=NULL;
    char component_path[256];
    /* Resolve the root first. If an early direct ELF has no CPIO root,
     * an explicit bootstrap mount such as '/mnt' is a root Dentry with
     * an absolute mountpoint name, never a fabricated '/' inode. */
    struct nas_fs_node root;
    char resolved[256];
    int rc=nas_fs_lookup_node("/",true,&root,resolved);
    if(!rc) {
        rc=dentry_acquire(NULL,"/",&root,&current);
        if(rc)return rc;
    } else if(rc!=-ENOENT)return rc;
    if(length==1) {
        if(!current)return -ENOENT;
        if(!nas_fs_node_same_identity(&current->node,inode)) {
            (void)dentry_put(current);return -ESTALE;
        }
    } else {
        size_t pos=1,used=1;
        component_path[0]='/';component_path[1]=0;
        while(pos<length) {
            size_t start=pos;
            while(pos<length && canonical[pos]!='/')++pos;
            size_t n=pos-start;
            if(!n || (n==1 && canonical[start]=='.') ||
               (n==2 && canonical[start]=='.' && canonical[start+1]=='.')) {
                rc=-EINVAL;break;
            }
            if(used>1)component_path[used++]='/';
            memcpy(component_path+used,canonical+start,n);
            used+=n;component_path[used]=0;
            /* The caller supplies a namei-verified canonical path. Do
             * not restart root-to-leaf namei for EVERY prefix (quadratic
             * provider probes on deep source trees). Bind its Dentry
             * graph one component at a time through the SAME VFS mount
             * crossing operation used by namei itself. A symlink here
             * would mean the spelling is not canonical, so reject it. */
            char basename[256];
            memcpy(basename,canonical+start,n);
            basename[n]=0;
            struct nas_fs_node next_node;
            rc=nas_vfs_lookup_step(current?&current->node:NULL,
                                   component_path,basename,&next_node);
            if(rc)break;
            if(next_node.is_symlink) {rc=-ESTALE;break;}
            struct nas_vfs_dentry *next=NULL;
            const char *name=current ? basename : component_path;
            rc=dentry_acquire(current,name,&next_node,&next);
            if(rc)break;
            if(current && dentry_put(current)) {
                (void)dentry_put(next);return -EIO;
            }
            current=next;
            if(pos<length)++pos;
        }
        if(rc) {
            if(current)(void)dentry_put(current);
            return rc;
        }
        if(!current || !nas_fs_node_same_identity(&current->node,inode)) {
            if(current)(void)dentry_put(current);
            return -ESTALE;
        }
    }
    out->mount=current->node.mount;
    out->mount_id=current->node.mount_id;
    out->dentry=current;
    return 0;
}
/* Transfer one already-owned dentry reference into a Path. If the view
 * reference cannot be retained, unwind the dentry and leave out untouched. */
static int path_take_dentry(struct nas_vfs_dentry *d,
                             struct nas_vfs_mount_view *view,
                             struct nas_vfs_path *out) {
    if(view) {
        int rc=nas_vfs_mount_view_get(view);
        if(rc) {(void)dentry_put(d);return rc;}
    }
    *out=(struct nas_vfs_path){.mount=d->node.mount,.mount_id=d->node.mount_id,
                               .dentry=d,.view=view};
    return 0;
}
int nas_vfs_path_get(const struct nas_vfs_path *source,
                     struct nas_vfs_path *out) {
    if(!source || !out || source==out || !source->dentry)return -EINVAL;
    if(source->mount!=source->dentry->node.mount ||
       source->mount_id!=source->dentry->node.mount_id)return -ESTALE;
    int rc=dentry_ref(source->dentry);
    return rc ? rc : path_take_dentry(source->dentry,source->view,out);
}
int nas_vfs_path_put(struct nas_vfs_path *path) {
    if(!path || !path->dentry)return -EINVAL;
    struct nas_vfs_dentry *d=path->dentry;
    struct nas_vfs_mount_view *view=path->view;
    if(path->file_write_lease && nas_vfs_private_writer_put(&d->node))__builtin_trap();
    *path=(struct nas_vfs_path){0};
    int rc=dentry_put(d);
    nas_vfs_mount_view_put(view);
    return rc;
}
int nas_vfs_path_string_buf(const struct nas_vfs_path *path,
                            char *absolute,size_t capacity) {
    if(!path || !path->dentry || !absolute || !capacity)return -EINVAL;
    if(path->mount!=path->dentry->node.mount ||
       path->mount_id!=path->dentry->node.mount_id)return -ESTALE;
    /* Preflight the entire ancestry before writing even one byte. Reverse
     * arrays used to impose an unrelated 256-component limit and consumed
     * 2 KiB of a task's 16 KiB kernel stack. Walking twice needs neither
     * a second pathname lookup nor memory proportional to depth. */
    size_t required=0;
    for(struct nas_vfs_dentry *d=path->dentry;d;d=d->parent) {
        if(d->detached || d->private_disconnected_root)return -ENOENT;
        size_t length=strlen(d->name);
        if(!length)return -ESTALE;
        if(!d->parent && d->name[0]!='/')return -ESTALE;
        size_t separator=d->parent &&
            (d->parent->parent || strcmp(d->parent->name,"/")) ? 1U : 0U;
        if(length+separator>=NAS_VFS_WALK_PATH_LIMIT-required)
            return -ENAMETOOLONG;
        required+=length+separator;
    }
    if(required>=capacity)return -ENAMETOOLONG;
    size_t at=required;
    absolute[at]=0;
    for(struct nas_vfs_dentry *d=path->dentry;d;d=d->parent) {
        size_t length=strlen(d->name);
        at-=length;
        memcpy(absolute+at,d->name,length);
        if(d->parent &&
           (d->parent->parent || strcmp(d->parent->name,"/"))) {
            absolute[--at]='/';
        }
    }
    return at ? -ESTALE : 0;
}
int nas_vfs_path_string(const struct nas_vfs_path *path,
                        char absolute[256]) {
    return nas_vfs_path_string_buf(path,absolute,256);
}
int nas_vfs_path_node(const struct nas_vfs_path *path,
                      struct nas_fs_node *out) {
    if(!path || !path->dentry || !out)return -EINVAL;
    if(path->mount!=path->dentry->node.mount ||
       path->mount_id!=path->dentry->node.mount_id)return -ESTALE;
    int rc=vfs_node_status(&path->dentry->node);
    if(rc)return rc;
    *out=path->dentry->node;
    return 0;
}
int nas_vfs_path_root(struct nas_vfs_path *out) {
    return nas_vfs_path_root_in_view(NULL,out);
}
int nas_vfs_path_root_in_view(struct nas_vfs_mount_view *view,
                             struct nas_vfs_path *out) {
    if(!out)return -EINVAL;
    *out=(struct nas_vfs_path){0};
    struct nas_fs_node node={0};
    int rc=nas_vfs_mount_view_lookup_root(view,&node);
    if(rc)return rc; /* Do not manufacture '/' for a rootless ELF boot. */
    struct nas_vfs_dentry *d=NULL;
    rc=dentry_acquire(NULL,"/",&node,&d);
    if(rc)return rc;
    return path_take_dentry(d,view,out);
}
bool nas_vfs_path_beneath(const struct nas_vfs_path *path,
                         const struct nas_vfs_path *root) {
    if(!path || !path->dentry || !root || !root->dentry ||
       path->view!=root->view)return false;
    /* Real parent-identity graph, including cross-mount Dentries.
     * Comparing printable paths would let renamed or bind-mounted links
     * bypass a process root during procfd magic traversal. */
    for(const struct nas_vfs_dentry *d=path->dentry;d;d=d->parent)
        if(d==root->dentry)return true;
    return false;
}
int nas_vfs_path_parent(const struct nas_vfs_path *current,
                        const struct nas_vfs_path *root_clamp,
                        struct nas_vfs_path *out) {
    if(!current || !current->dentry || !out || out==current ||
       out==root_clamp)return -EINVAL;
    *out=(struct nas_vfs_path){0};
    struct nas_fs_node node;
    int rc=nas_vfs_path_node(current,&node);
    if(rc)return rc;
    if(!node.is_dir)return -ENOTDIR;
    /* An edge invalidated by a foreign or failed mutation has no published
     * parent. It keeps its inode lease, not its historical namespace. */
    for(const struct nas_vfs_dentry *d=current->dentry;d;d=d->parent)
        if(d->namespace_edge_invalidated)return -ENOENT;
    if(root_clamp && root_clamp->dentry) {
        /* A jailed root is a structural limit, not a printable prefix. */
        if(!nas_vfs_path_beneath(current,root_clamp)) {
            /* A real namespace root may coexist with owned Paths in its
             * disconnected tree. No logical parent can escape that tree.
             * An explicit subtree/jail clamp still denies outside Paths. */
            if(current->view!=root_clamp->view || root_clamp->dentry->parent ||
               strcmp(root_clamp->dentry->name,"/"))return -EXDEV;
            const struct nas_vfs_dentry *top=current->dentry;
            while(top->parent)top=top->parent;
            if(!top->private_disconnected_root)return -EXDEV;
        }
        if(current->dentry==root_clamp->dentry)
            return nas_vfs_path_get(current,out);
    }
    struct nas_vfs_dentry *parent=current->dentry->parent;
    if(!parent) {
        /* '/' is its own parent; CPIO-less '/mnt' has no root to ascend. */
        if(current->dentry->private_disconnected_root ||
           !strcmp(current->dentry->name,"/"))
            return nas_vfs_path_get(current,out);
        return -ENOENT;
    }
    rc=dentry_ref(parent);
    if(rc)return rc;
    return path_take_dentry(parent,current->view,out);
}
/* The historical CPIO upper/lower overlay is the only caller that needs a
 * spelling beneath an upper mount.  Replay the owned Dentry chain against
 * the covered inode instead of converting the whole path to 256 bytes.
 * These heap scratch pointers live only during the rare fallback miss. */
static int lookup_covered_from_path(const struct nas_vfs_path *parent,
                                   const char *name,struct nas_fs_node *out) {
    const struct mount_slot *slot=NULL;
    for(unsigned i=0;i<mount_slots;i++)
        if(mount_slot_at(i)->used &&
           &mount_slot_at(i)->superblock==parent->mount) {
            slot=mount_slot_at(i);break;
        }
    if(!slot || !slot->superblock.fallback_on_miss)return -ENOENT;
    const struct nas_fs_node *covered=mount_covered_inode(slot);
    if(!covered)return -ENOENT;
    if(parent->view) {
        unsigned cursor=0;
        const struct mount_slot *visible;
        while((visible=next_visible_attachment(parent->view,&cursor)) &&
              (covered->mount!=&visible->superblock ||
               covered->mount_id!=visible->device_id)) {}
        if(!visible)return -ENOENT;
    }
    unsigned depth=0;
    for(struct nas_vfs_dentry *d=parent->dentry;
        d && d->parent && d->parent->node.mount==parent->mount;
        d=d->parent) {
        if(depth>=NAS_VFS_WALK_PATH_LIMIT)return -ENAMETOOLONG;
        ++depth;
    }
    struct nas_vfs_dentry **chain=NULL;
    if(depth) {
        chain=nas_heap_alloc((size_t)depth*sizeof(*chain));
        if(!chain)return -ENOMEM;
        struct nas_vfs_dentry *d=parent->dentry;
        for(unsigned i=0;i<depth;i++,d=d->parent)chain[i]=d;
    }
    struct nas_fs_node current=*covered;
    int rc=0;
    for(unsigned i=depth;i>0;i--) {
        if(!current.is_dir) {rc=-ENOTDIR;break;}
        rc=vfs_node_status(&current);
        if(rc)break;
        struct nas_fs_node child={0};
        rc=current.filesystem->lookup_child(&current,chain[i-1]->name,&child);
        if(rc)break;
        child.mount=current.mount;
        child.mount_id=current.mount_id;
        child.filesystem=current.filesystem;
        current=child;
    }
    if(!rc) {
        if(!current.is_dir)rc=-ENOTDIR;
        else rc=vfs_node_status(&current);
    }
    if(!rc) {
        *out=(struct nas_fs_node){0};
        rc=current.filesystem->lookup_child(&current,name,out);
        if(!rc) {
            out->mount=current.mount;
            out->mount_id=current.mount_id;
            out->filesystem=current.filesystem;
        }
    }
    if(chain)(void)nas_heap_free(chain);
    return rc;
}
int nas_vfs_path_lookup_child(const struct nas_vfs_path *parent,
                              const char *name,struct nas_vfs_path *out) {
    return nas_vfs_path_lookup_child_in_view(parent?parent->view:NULL,
                                             parent,name,out);
}
int nas_vfs_path_lookup_child_in_view(struct nas_vfs_mount_view *view,
                                    const struct nas_vfs_path *parent,
                                    const char *name,struct nas_vfs_path *out) {
    if(!name || !name[0] || !out || strchr(name,'/') ||
       !strcmp(name,".") || !strcmp(name,"..") || out==parent)
        return -EINVAL;
    *out=(struct nas_vfs_path){0};
    size_t length=strlen(name);
    if(length>=256)return -ENAMETOOLONG;
    if(parent && parent->view!=view)return -EXDEV;
    struct nas_fs_node next={0};
    struct nas_vfs_dentry *parent_dentry=NULL;
    int rc;
    if(parent) {
        /* A directory FD may continue to identify an unlinked inode, but
         * new namespace walks or creates must not resurrect its subtree. */
        for(struct nas_vfs_dentry *d=parent->dentry;d;d=d->parent)
            if(d->detached)return -ENOENT;
        struct nas_fs_node parent_node;
        rc=nas_vfs_path_node(parent,&parent_node);
        if(rc)return rc;
        if(!parent_node.is_dir)return -ENOTDIR;
        rc=nas_dac_mode(&parent_node,NAS_DAC_SEARCH);
        if(rc)return rc;
        parent_dentry=parent->dentry;
        /* Path-first namei has no fake absolute input. Mount crossings are
         * selected by parent identity (the actual Dentry for private
         * mounts). Legacy overlay misses replay the covered chain below. */
        rc=lookup_step_core(view,&parent_node,parent_dentry,NULL,name,&next);
        if(rc==-ENOENT && parent_node.mount->fallback_on_miss)
            rc=lookup_covered_from_path(parent,name,&next);
    } else {
        if(nas_dac_nonroot())return -EACCES;
        /* The only legal NULL-parent walk is a direct-ELF rootless first
         * component, such as '/mnt' with no CPIO '/' inode. */
        char absolute[256];
        absolute[0]='/';
        memcpy(absolute+1,name,length+1);
        rc=nas_vfs_mount_view_lookup_step(view,NULL,absolute,name,&next);
    }
    if(rc)return rc;
    struct nas_vfs_dentry *entry=NULL;
    rc=dentry_acquire(parent_dentry,parent_dentry?name:
                      /* Rootless bootstrap Dentry has an absolute anchor. */
                      next.mount->mountpoint,&next,&entry);
    if(rc)return rc;
    return path_take_dentry(entry,view,out);
}
static struct nas_vfs_dentry *private_cover_root(const struct mount_slot *slot,
                                                const struct nas_vfs_dentry *cover) {
    unsigned bucket=dentry_bucket(cover->parent,cover->name,slot->device_id);
    for(struct nas_vfs_dentry *d=dentry_buckets[bucket];d;d=d->hash_next)
        if(d->parent==cover->parent && !strcmp(d->name,cover->name) &&
           d->node.mount==&slot->superblock && d->node.mount_id==slot->device_id)
            return d;
    return NULL;
}
int nas_vfs_private_mount_remount_ro(struct nas_vfs_mount_view *view,
                                    const struct nas_vfs_path *root,bool read_only) {
    if(!view || !root || !root->dentry)return -EINVAL;
    if(root->view!=view)return -EXDEV;
    struct nas_fs_node node;
    int rc=nas_vfs_path_node(root,&node);
    if(rc)return rc;
    if(!node.is_dir)return -ENOTDIR;
    struct mount_slot *slot=node_attachment_slot(&node);
    if(!slot || !slot->private_attachment || slot->superblock.worker_io)
        return -EINVAL;
    if(slot->private_disconnected || !mount_project_edge(slot,NULL,NULL))
        return -ENOENT;
    bool member=false;
    for(unsigned i=0;i<view->count;i++)
        if(view->members[i].slot==slot &&
           view->members[i].incarnation==node.mount_id)member=true;
    if(!member)return -EXDEV;
    if(private_cover_root(slot,slot->covered_path.dentry)!=root->dentry)
        return -EINVAL;
    if(!read_only && (slot->alias_source.dentry || slot_super_read_only(slot)))return -EROFS;
    if(read_only && slot->private_writers)return -EBUSY;
    /* Private mounts exclude worker providers. Like private registration,
     * this is one native nonpreemptible VFS publication without callbacks. */
    slot->superblock.attachment_read_only=read_only;
    return 0;
}
/* Foreign delete/overwrite is supported only for private leaf mounts.
 * A child attachment needs a subtree-detach transaction, not merely a
 * hidden parent, so detect it before the provider's irreversible call. */
static bool private_cover_detachable(const struct nas_vfs_dentry *cover) {
    for(unsigned i=0;i<mount_slots;i++) {
        const struct mount_slot *s=mount_slot_at(i);
        if(s->used && s->private_attachment && !s->private_disconnected &&
           s->covered_path.dentry==cover &&
           (s->child_refs || !mount_project_edge(s,NULL,NULL)))return false;
    }
    return true;
}
static void private_cover_disconnect(struct nas_vfs_dentry *cover) {
    if(!cover)return;
    for(unsigned i=0;i<mount_slots;i++) {
        struct mount_slot *s=mount_slot_at(i);
        if(!s->used || !s->private_attachment || s->private_disconnected ||
           s->covered_path.dentry!=cover)continue;
        if(s->child_refs)__builtin_trap();
        struct nas_vfs_dentry *root=private_cover_root(s,cover);
        /* Keep the receipt's exact membership and backend anchors. They
         * will release the provider only once Files/Paths/VMAs have drained.
         * The materialized root becomes a distinct anonymous tree, not an
         * unlinked directory: its existing children remain traversable. */
        s->private_disconnected=true;
        if(root) {
            struct nas_vfs_dentry *old=root->parent;
            if(!dentry_index_remove(root))__builtin_trap();
            root->parent=NULL;
            root->private_disconnected_root=true;
            /* The receipt still owns old, so this cannot finalize it. */
            (void)dentry_put(old);
        }
    }
}
static void private_cover_rename_same_parent(struct nas_vfs_dentry *cover,
                                              const char *name) {
    if(!cover->node.is_dir || !strcmp(cover->name,name))return;
    for(unsigned i=0;i<mount_slots;i++) {
        struct mount_slot *slot=mount_slot_at(i);
        if(!slot->used || !slot->private_attachment ||
           slot->covered_path.dentry!=cover ||
           !mount_project_edge(slot,NULL,NULL))continue;
        struct nas_vfs_dentry *root=private_cover_root(slot,cover);
        if(root) {
            (void)dentry_index_remove(root);
            memcpy(root->name,name,strlen(name)+1);
            dentry_index_insert(root);
        }
        memcpy(slot->covered_name,name,strlen(name)+1);
    }
}

/* A private attachment's parent and its materialized root are two owners.
 * Gather exactly the moving covers (both directions of EXCHANGE) before
 * the provider is called. The live-root pin also makes the publication
 * independent of the lifetime of any external root Path. */
struct cover_move {
    struct mount_slot *slot;
    struct nas_vfs_dentry *root,*parent;
    const char *name;
};
struct cover_moves {
    struct cover_move *items;
    unsigned count;
};
static void cover_moves_discard(struct cover_moves *moves) {
    for(unsigned i=0;i<moves->count;i++) {
        struct cover_move *move=&moves->items[i];
        if(move->root) {
            (void)dentry_put(move->root);
            (void)dentry_put(move->parent);
        }
        (void)dentry_put(move->parent);
    }
    if(moves->items)(void)nas_heap_free(moves->items);
}
static int cover_moves_prepare(struct cover_moves *moves,
                               struct nas_vfs_dentry *a,struct nas_vfs_dentry *b,
                               struct nas_vfs_dentry *old_parent,
                               struct nas_vfs_dentry *new_parent,
                               const char *old_name,const char *new_name) {
    for(unsigned i=0;i<mount_slots;i++) {
        struct mount_slot *slot=mount_slot_at(i);
        if(!slot->used || !slot->private_attachment)continue;
        struct nas_vfs_dentry *cover=slot->covered_path.dentry;
        if(cover!=a && (!b || cover!=b))continue;
        if(!mount_project_edge(slot,NULL,NULL))return -EBUSY;
        struct nas_vfs_dentry *parent=cover==a?new_parent:old_parent;
        const char *name=cover==a?new_name:old_name;
        /* Provider rename already requires one exact superblock. Do not
         * migrate the mount's structural child_ref to another provider. */
        if(slot->parent_path.mount!=parent->node.mount ||
           slot->parent_path.mount_id!=parent->node.mount_id)return -EXDEV;
        if(!moves->items) {
            moves->items=nas_heap_calloc(mount_slots,sizeof(*moves->items));
            if(!moves->items)return -ENOMEM;
        }
        struct nas_vfs_dentry *root=private_cover_root(slot,cover);
        int rc=dentry_ref(parent);
        if(rc)return rc;
        if(root) {
            rc=dentry_ref(parent);
            if(rc) {
                (void)dentry_put(parent);
                return rc;
            }
            rc=dentry_ref(root);
            if(rc) {
                (void)dentry_put(parent);
                (void)dentry_put(parent);
                return rc;
            }
        }
        moves->items[moves->count++]=(struct cover_move){slot,root,parent,name};
    }
    return 0;
}
static void cover_moves_publish(struct cover_moves *moves) {
    for(unsigned i=0;i<moves->count;i++) {
        struct cover_move *move=&moves->items[i];
        struct mount_slot *slot=move->slot;
        struct nas_vfs_dentry *old=slot->parent_path.dentry;
        slot->parent_path.dentry=move->parent;
        memcpy(slot->covered_name,move->name,strlen(move->name)+1);
        if(move->root) {
            (void)dentry_index_remove(move->root);
            move->root->parent=move->parent;
            memcpy(move->root->name,move->name,strlen(move->name)+1);
            dentry_index_insert(move->root);
            (void)dentry_put(old);
            (void)dentry_put(move->root);
        }
        (void)dentry_put(old);
    }
    if(moves->items)(void)nas_heap_free(moves->items);
}

/* A namespace mutation changes the exact edges resolved before calling
 * the provider, not every Dentry sharing their printed names. An unrelated
 * mount view can have a different incarnation under the same parent/name.
 * Both selected edges are owned Paths; publishing needs no allocation or
 * relookup after the irreversible backend operation. */
static void dentry_notice_rename(const struct nas_vfs_path *source,
                                 const struct nas_vfs_path *victim,
                                 const struct nas_vfs_path *new_parent,
                                 const char *new_name) {
    struct nas_vfs_dentry *moved=source->dentry;
    private_cover_disconnect(victim->dentry);
    dentry_detach(victim->dentry);
    if(moved->parent==new_parent->dentry)
        private_cover_rename_same_parent(moved,new_name);
    /* Parent owner (when changing parents) was reserved before rename. */
    (void)dentry_index_remove(moved);
    if(moved->parent!=new_parent->dentry) {
        struct nas_vfs_dentry *previous=moved->parent;
        moved->parent=new_parent->dentry;
        if(previous)(void)dentry_put(previous);
    }
    memcpy(moved->name,new_name,strlen(new_name)+1);
    dentry_index_insert(moved);
}
/* renameat2(RENAME_EXCHANGE) trades two existing Dentry edges. Both Paths
 * remain pinned through the backend transaction, preserving open handles,
 * cwd identity and descendants without detaching or allocating anything. */
static void dentry_notice_exchange(const struct nas_vfs_path *source,
                                   const struct nas_vfs_path *target,
                                   const struct nas_vfs_path *old_parent,
                                   const struct nas_vfs_path *new_parent) {
    struct nas_vfs_dentry *a=source->dentry,*b=target->dentry;
    if(!a || !b || a==b)return;
    if(old_parent->dentry==new_parent->dentry) {
        private_cover_rename_same_parent(a,b->name);
        private_cover_rename_same_parent(b,a->name);
    }
    (void)dentry_index_remove(a);
    (void)dentry_index_remove(b);
    char saved_name[256];
    memcpy(saved_name,a->name,strlen(a->name)+1);
    memcpy(a->name,b->name,strlen(b->name)+1);
    memcpy(b->name,saved_name,strlen(saved_name)+1);
    if(old_parent->dentry!=new_parent->dentry) {
        /* Each destination parent ref was reserved before mutation;
         * transfer both old owners only after publishing the new keys. */
        a->parent=new_parent->dentry;
        b->parent=old_parent->dentry;
    }
    dentry_index_insert(a);
    dentry_index_insert(b);
    if(old_parent->dentry!=new_parent->dentry) {
        (void)dentry_put(old_parent->dentry);
        (void)dentry_put(new_parent->dentry);
    }
}
static bool dentry_contains(const struct nas_vfs_dentry *ancestor,
                            const struct nas_vfs_dentry *descendant) {
    for(const struct nas_vfs_dentry *d=descendant;d;d=d->parent)
        if(d==ancestor)return true;
    return false;
}
/* Do not change the current nonrecursive source proof by covering its
 * exact ancestry or adding a mounted descendant. Target may be NULL
 * for the historical explicitly permitted missing bootstrap leaf. */
static bool mutable_alias_mount_busy(const struct nas_vfs_dentry *parent,
                                     const struct nas_vfs_dentry *target) {
    for(unsigned i=0;i<mount_slots;i++) {
        const struct mount_slot *s=mount_slot_at(i);
        if(!s->used || !s->alias_source.dentry || s->superblock.type->read_only)
            continue;
        const struct nas_vfs_dentry *source=s->alias_source.dentry;
        if(dentry_contains(source,parent) || (target && dentry_contains(target,source)))
            return true;
    }
    return false;
}
/* Child namei already asks the provider for each edge before consulting
 * the positive Dentry index. A pinned alias Path, however, can otherwise
 * continue walking its OLD ancestry after the canonical edge changes.
 * A closed read-only projection may retire those mirrored edges after
 * a successful canonical mutation; never destroy existing inode owners.
 * Moving an alias's source root or a mirrored mount cover instead needs
 * its own topology transaction, so reject it before calling the provider. */
static bool alias_mirrors_edge(const struct nas_vfs_dentry *d,
                               const struct nas_vfs_path *parent,
                               const char *name) {
    if(d->detached || !d->parent || d->parent==parent->dentry ||
       d->node.mount!=d->parent->node.mount ||
       d->node.mount_id!=d->parent->node.mount_id || strcmp(d->name,name))
        return false;
    const struct mount_slot *slot=node_attachment_slot(&d->node);
    return slot && slot->alias_source.dentry &&
           nas_vfs_nodes_same_backing_inode(&d->parent->node,&parent->dentry->node);
}
static int alias_mutation_prepare(const struct nas_vfs_path *parent,
                                  const char *name,
                                  const struct nas_vfs_dentry *changed,
                                  bool *mirrors) {
    *mirrors=false;
    const struct inode_backing_identity owner=node_backing(&parent->dentry->node);
    for(unsigned i=0;i<mount_slots;i++) {
        const struct mount_slot *s=mount_slot_at(i);
        if(!s->used || !s->alias_source.dentry || !backing_equal(s->backing,owner))
            continue;
        /* Current projections never sit on a worker provider. Do not
         * allow a future blocking mutation to carry an unchecked cover
         * proof across a scheduling point. */
        if(parent->mount->worker_io)return -EOPNOTSUPP;
        if(changed && dentry_contains(changed,s->alias_source.dentry))
            return -EBUSY;
        *mirrors=true;
    }
    if(!*mirrors)return 0;
    for(struct nas_vfs_dentry *d=dentry_live;d;d=d->next) {
        if(!alias_mirrors_edge(d,parent,name))continue;
        for(unsigned i=0;i<mount_slots;i++) {
            const struct mount_slot *s=mount_slot_at(i);
            if(s->used &&
                (dentry_contains(d,s->parent_path.dentry) ||
                 dentry_contains(d,s->covered_path.dentry) ||
                 dentry_contains(d,s->alias_source.dentry)))return -EBUSY;
        }
    }
    return 0;
}
static void alias_mutation_publish(const struct nas_vfs_path *parent,const char *name) {
    for(struct nas_vfs_dentry *d=dentry_live;d;d=d->next)
        if(alias_mirrors_edge(d,parent,name))
            dentry_invalidate_namespace(d);
}
/* Mountpoints and ancestor directories containing mounted children must
 * never be mutated behind an active attachment.  The test is against the
 * same owned parent Dentry as mount registration, never an old spelling. */
static bool mounted_private_child(const struct nas_vfs_path *parent,
                                  const char *name) {
    if(!parent || !parent->view || !parent->dentry || !name)return false;
    unsigned cursor=0;
    const struct mount_slot *slot;
    while((slot=next_visible_attachment(parent->view,&cursor))) {
        const struct nas_vfs_dentry *edge_parent;
        const char *edge_name;
        if(slot->private_attachment &&
           mount_project_edge(slot,&edge_parent,&edge_name) &&
           edge_parent==parent->dentry && !strcmp(edge_name,name))return true;
    }
    return false;
}
/* Keep the original scoped mutation gate for inaccessible directories;
 * only an authorized task should distinguish a local private mount edge. */
static bool local_private_mutation_busy(const struct nas_vfs_path *parent,
                                        const char *name) {
    if(!mounted_private_child(parent,name))return false;
    struct nas_fs_node owner;
    return !nas_vfs_path_node(parent,&owner) &&
           !nas_dac_mode(&owner,NAS_DAC_WRITE|NAS_DAC_SEARCH);
}
static bool mounted_child(const struct nas_vfs_path *parent,
                          const char *name) {
    for(unsigned i=0;i<mount_slots;i++) {
        const struct mount_slot *slot=mount_slot_at(i);
        if(slot->used && !slot->private_attachment &&
           slot->parent_path.dentry==parent->dentry &&
           !strcmp(slot->covered_name,name))return true;
    }
    return mounted_private_child(parent,name);
}
static bool ancestor_of_mounted_child(const struct nas_vfs_path *path) {
    for(unsigned i=0;i<mount_slots;i++) {
        const struct mount_slot *slot=mount_slot_at(i);
        if(slot->used && !slot->private_attachment && slot->parent_path.dentry &&
           dentry_contains(path->dentry,slot->parent_path.dentry))
            return true;
    }
    return false;
}
/* A provider with a partial-failure contract cannot leave a mounted
 * private tree attached to an edge that it may have to invalidate.
 * Successful ordinary mutations still use their cover transactions. */
static bool checked_mutation_has_private_cover(const struct nas_vfs_dentry *edge) {
    for(unsigned i=0;i<mount_slots;i++) {
        const struct mount_slot *s=mount_slot_at(i);
        if(s->used && s->private_attachment && !s->private_disconnected &&
           (dentry_contains(edge,s->covered_path.dentry) ||
            dentry_contains(edge,s->parent_path.dentry)))return true;
    }
    return false;
}
static int child_parent_node_access(const struct nas_vfs_path *parent,
                                    const char *name,struct nas_fs_node *node,
                                    bool mutate,bool scoped_private) {
    if(!parent || !name || !name[0] || strchr(name,'/') ||
       !strcmp(name,".") || !strcmp(name,".."))return -EINVAL;
    if(strlen(name)>=256)return -ENAMETOOLONG;
    /* An unlinked cwd or directory FD retains its inode for fstat/read,
     * but no mutation may create unreachable descendants through it. */
    for(struct nas_vfs_dentry *d=parent->dentry;d;d=d->parent)
        if(d->detached)return -ENOENT;
    if(parent->view && !scoped_private)return -EOPNOTSUPP;
    int rc=nas_vfs_path_node(parent,node);
    if(rc)return rc;
    if(!node->is_dir)return -ENOTDIR;
    /* No writes through an explicit view to inherited providers. Only
     * operations opting into the private regular/dir contract come here. */
    if(parent->view && !private_write_target(parent->view,node))return -EROFS;
    return nas_dac_mode(node,mutate ? (NAS_DAC_WRITE|NAS_DAC_SEARCH) :
                                      NAS_DAC_SEARCH);
}
static int child_parent_node(const struct nas_vfs_path *parent,
                             const char *name,struct nas_fs_node *node) {
    return child_parent_node_access(parent,name,node,true,false);
}
/* Nonroot files must not stay root-owned in ext4/tmpfs. Inode metadata
 * publication follows successful persistent owner assignment only. */
static int assign_new_child_owner(const struct nas_fs_node *parent,
                                  const char *name,bool is_dir) {
    if(!nas_dac_nonroot())return 0;
    if(!parent->filesystem->chown || !parent->filesystem->lookup_child)
        return -EOPNOTSUPP;
    struct nas_fs_node inode={0},parent_attr={0};
    int rc=nas_vfs_getattr(parent,&parent_attr);
    if(rc)return rc;
    rc=parent->filesystem->lookup_child(parent,name,&inode);
    if(rc)return rc;
    inode.mount=parent->mount;
    inode.mount_id=parent->mount_id;
    inode.filesystem=parent->filesystem;
    uint32_t gid=(parent_attr.mode&02000U) ? parent_attr.gid :
                 nas_current_task->credentials.fsgid;
    rc=parent->filesystem->chown(&inode,
        nas_current_task->credentials.fsuid,gid);
    if(rc)return rc;
    if(is_dir && (parent_attr.mode&02000U)) {
        if(!parent->filesystem->chmod)return -EOPNOTSUPP;
        rc=parent->filesystem->chmod(&inode,inode.mode|02000U);
    }
    return rc;
}
static int child_exists(const struct nas_vfs_path *parent,
                        const char *name,struct nas_vfs_path *found) {
    int rc=nas_vfs_path_lookup_child(parent,name,found);
    return rc;
}
/* One admission for all new children: the already-resolved parent Dentry
 * is the authority. Never fall back to an absolute path or create under a
 * detached parent, even if a backend would otherwise accept the name. */
static int child_creation_begin(const struct nas_vfs_path *parent,
                                const char *name,struct nas_fs_node *owner,
                                bool scoped_private) {
    int rc=child_parent_node_access(parent,name,owner,true,scoped_private);
    if(rc)return rc;
    struct nas_vfs_path existing={0};
    rc=child_exists(parent,name,&existing);
    if(!rc) {(void)nas_vfs_path_put(&existing);return -EEXIST;}
    if(rc!=-ENOENT)return rc;
    return nas_vfs_can_write(owner) ? 0 : -EROFS;
}
enum child_creation_kind { CHILD_REGULAR, CHILD_DIRECTORY, CHILD_SYMLINK };
/* The three simple provider mutations share one owner-assignment/rollback
 * transaction. mknod is intentionally separate: socket/FIFO publication
 * reserves and pins a positive Dentry BEFORE a provider-side mutation. */
static int create_simple_child(const struct nas_vfs_path *parent,
                               const char *name,uint64_t mode,
                               const char *target,enum child_creation_kind kind) {
    struct nas_fs_node owner;
    int rc=child_creation_begin(parent,name,&owner,kind!=CHILD_SYMLINK);
    if(rc)return rc;
    if(kind==CHILD_REGULAR)
        rc=owner.filesystem->create ?
           owner.filesystem->create(&owner,name,mode) : -EOPNOTSUPP;
    else if(kind==CHILD_DIRECTORY)
        rc=owner.filesystem->mkdir ?
           owner.filesystem->mkdir(&owner,name,mode) : -EOPNOTSUPP;
    else
        rc=owner.filesystem->symlink ?
           owner.filesystem->symlink(&owner,name,target) : -EOPNOTSUPP;
    if(!rc) {
        rc=assign_new_child_owner(&owner,name,kind==CHILD_DIRECTORY);
        if(rc && (!owner.filesystem->unlink ||
                  owner.filesystem->unlink(&owner,name,
                      kind==CHILD_DIRECTORY ? 0x200ULL:0)))rc=-EIO;
    }
    if(!rc)nas_inotify_emit_child(&owner,name,NAS_IN_CREATE,0,
                                  kind==CHILD_DIRECTORY);
    return rc;
}
int nas_vfs_create_child(const struct nas_vfs_path *parent,
                         const char *leaf,uint64_t mode) {
    return create_simple_child(parent,leaf,mode,NULL,CHILD_REGULAR);
}
int nas_vfs_mknod_child(const struct nas_vfs_path *parent,
                        const char *leaf,uint64_t mode,
                        struct nas_vfs_path *created) {
    if(!created || created==parent)return -EINVAL;
    *created=(struct nas_vfs_path){0};
    /* Only sockets and FIFOs have implemented special inode contracts;
     * never silently create regular files for unsupported device types. */
    const uint64_t special_type=mode&0170000ULL;
    if(special_type!=0140000ULL && special_type!=0010000ULL)
        return -EOPNOTSUPP;
    struct nas_fs_node owner;
    int rc=child_creation_begin(parent,leaf,&owner,false);
    if(rc)return rc;
    if(!owner.filesystem->mknod)return -EOPNOTSUPP;
    /* Reserve every allocation and the parent reference before the backend
     * changes its namespace. There must be no fresh allocation after a
     * successfully published socket inode. */
    if(parent->dentry->refs==UINT32_MAX)return -EMFILE;
    if(!free_inode_lease_slot())return -ENOMEM;
    struct nas_vfs_dentry *reserved=nas_heap_calloc(1,sizeof(*reserved));
    if(!reserved)return -ENOMEM;
    struct nas_fs_node inode={0};
    rc=owner.filesystem->mknod(&owner,leaf,mode,&inode);
    if(rc) {
        (void)nas_heap_free(reserved);
        return rc;
    }
    inode.mount=owner.mount;
    inode.mount_id=owner.mount_id;
    inode.filesystem=owner.filesystem;
    if(!inode.inode || !inode.ino || inode.is_dir || inode.is_symlink ||
       (inode.mode&0170000ULL)!=special_type)
        rc=-EIO;
    if(!rc && nas_dac_nonroot()) {
        struct nas_fs_node p={0};
        rc=nas_vfs_getattr(&owner,&p);
        if(!rc && !owner.filesystem->chown)rc=-EOPNOTSUPP;
        if(!rc) {
            uint32_t gid=(p.mode&02000U) ? p.gid :
                         nas_current_task->credentials.fsgid;
            rc=owner.filesystem->chown(&inode,
                nas_current_task->credentials.fsuid,gid);
            if(!rc) {
                inode.uid=nas_current_task->credentials.fsuid;
                inode.gid=gid;
            }
        }
    }
    if(!rc) {
        struct nas_vfs_dentry *entry=NULL;
        rc=dentry_acquire_ready(parent->dentry,leaf,&inode,reserved,&entry);
        if(!rc) {
            *created=(struct nas_vfs_path){.mount=inode.mount,.mount_id=inode.mount_id,.dentry=entry};
            if(entry!=reserved)(void)nas_heap_free(reserved);
            nas_inotify_emit_child(&owner,leaf,NAS_IN_CREATE,0,false);
            return 0;
        }
    }
    /* Failure after backend publication must not strand an unreachable,
     * unowned inode. No VFS Dentry was published, so roll back that leaf
     * through the very same parent provider, never an absolute path. */
    if(!owner.filesystem->unlink ||
       owner.filesystem->unlink(&owner,leaf,0))rc=-EIO;
    (void)nas_heap_free(reserved);
    return rc;
}
int nas_vfs_mkdir_child(const struct nas_vfs_path *parent,
                        const char *leaf,uint64_t mode) {
    return create_simple_child(parent,leaf,mode,NULL,CHILD_DIRECTORY);
}
int nas_vfs_unlink_child(const struct nas_vfs_path *parent,
                         const char *leaf,uint64_t flags) {
    if(flags&~0x200ULL)return -EINVAL;
    if(local_private_mutation_busy(parent,leaf))return -EBUSY;
    struct nas_fs_node owner;
    int rc=child_parent_node(parent,leaf,&owner);
    if(rc)return rc;
    if(mounted_child(parent,leaf))return -EBUSY;
    struct nas_vfs_path victim={0};
    rc=child_exists(parent,leaf,&victim);
    if(rc)return rc;
    if(ancestor_of_mounted_child(&victim) || !private_cover_detachable(victim.dentry)) {
        (void)nas_vfs_path_put(&victim);
        return -EBUSY;
    }
    struct nas_fs_node target;
    rc=nas_vfs_path_node(&victim,&target);
    if(rc) {(void)nas_vfs_path_put(&victim);return rc;}
    rc=nas_dac_sticky(&owner,&target);
    if(rc) {(void)nas_vfs_path_put(&victim);return rc;}
    if(!nas_vfs_can_write(&owner))rc=-EROFS;
    else if(!owner.filesystem->unlink_open_safe && target.mount==owner.mount &&
            target.ino && inode_lease(&target) &&
            inode_lease(&target)->refs>1 &&
            (((flags&0x200ULL) && !owner.filesystem->unlink_open_dir_safe) ||
             (!(flags&0x200ULL) && target.nlink<=1 &&
              !owner.filesystem->unlink_open_file_safe)))rc=-EBUSY;
    else if(!owner.filesystem->unlink && !owner.filesystem->unlink_checked)
        rc=-EOPNOTSUPP;
    else if(owner.filesystem->unlink_checked &&
            checked_mutation_has_private_cover(victim.dentry))rc=-EBUSY;
    else {
        bool alias_mirrors,edge_invalidated=false;
        rc=alias_mutation_prepare(parent,leaf,victim.dentry,&alias_mirrors);
        if(!rc) {
            if(owner.filesystem->unlink_checked)
                rc=owner.filesystem->unlink_checked(&owner,leaf,flags,&edge_invalidated);
            else
                rc=owner.filesystem->unlink(&owner,leaf,flags);
        }
        if(!rc) {
            if(alias_mirrors)alias_mutation_publish(parent,leaf);
            private_cover_disconnect(victim.dentry);
            dentry_detach(victim.dentry);
            nas_inotify_emit_child(&owner,leaf,NAS_IN_DELETE,0,target.is_dir);
            if(target.is_dir || target.nlink<=1)nas_inotify_erase_node(&target);
        } else if(edge_invalidated) {
            /* No success notification or inode release. Retire this old
             * namespace edge and exact mirrored edges, not their Files. */
            if(alias_mirrors)alias_mutation_publish(parent,leaf);
            dentry_invalidate_namespace(victim.dentry);
        }
    }
    int released=nas_vfs_path_put(&victim);
    return released ? released : rc;
}
int nas_vfs_rename_child_with_intent(const struct nas_vfs_path *old_parent,
                                     const char *old_name,
                                     const struct nas_vfs_path *new_parent,
                                     const char *new_name,uint64_t flags,
                                     bool new_trailing_slash) {
    if((flags&~3ULL) || flags==3ULL)return -EINVAL;
    if(local_private_mutation_busy(old_parent,old_name) ||
       local_private_mutation_busy(new_parent,new_name))return -EBUSY;
    struct nas_fs_node before,after;
    int rc=child_parent_node(old_parent,old_name,&before);
    if(rc)return rc;
    rc=child_parent_node(new_parent,new_name,&after);
    if(rc)return rc;
    if(mounted_child(old_parent,old_name) ||
       mounted_child(new_parent,new_name))return -EBUSY;
    if(before.mount!=after.mount || before.mount_id!=after.mount_id)return -EXDEV;
    struct nas_vfs_path source={0},target={0};
    struct nas_fs_node overwritten={0};
    bool erased_overwritten=false;
    rc=child_exists(old_parent,old_name,&source);
    if(rc)return rc;
    struct nas_fs_node source_node;
    rc=nas_vfs_path_node(&source,&source_node);
    if(rc)goto finish;
    rc=nas_dac_sticky(&before,&source_node);
    if(rc)goto finish;
    /* `rename(regular, existing_dir/)` is ENOTDIR, not the provider's
     * EISDIR. The source-kind decision belongs to VFS, while namei owns
     * validation of the final target component and mount crossing. */
    if(new_trailing_slash && !source_node.is_dir) {
        rc=-ENOTDIR;goto finish;
    }
    if(ancestor_of_mounted_child(&source)) {rc=-EBUSY;goto finish;}
    if(source_node.is_dir && dentry_contains(source.dentry,new_parent->dentry)) {
        rc=-EINVAL;goto finish;
    }
    if(!nas_vfs_can_write(&before)) {rc=-EROFS;goto finish;}
    if(!before.filesystem->rename && !before.filesystem->rename_checked) {
        rc=-EOPNOTSUPP;goto finish;
    }
    if(old_parent->dentry==new_parent->dentry &&
       !strcmp(old_name,new_name) && flags<=1U) {
        rc=flags==1U ? -EEXIST : 0;
        goto finish;
    }
    if(before.filesystem->rename_checked &&
       checked_mutation_has_private_cover(source.dentry)) {rc=-EBUSY;goto finish;}
    bool old_mirrors=false,new_mirrors=false;
    rc=alias_mutation_prepare(old_parent,old_name,source.dentry,&old_mirrors);
    if(rc)goto finish;
    rc=child_exists(new_parent,new_name,&target);
    if(!rc) {
        struct nas_fs_node victim;
        rc=nas_vfs_path_node(&target,&victim);
        if(!rc)rc=nas_dac_sticky(&after,&victim);
        if(!rc && ancestor_of_mounted_child(&target))rc=-EBUSY;
        if(!rc && flags==2ULL && victim.is_dir &&
           dentry_contains(target.dentry,old_parent->dentry))rc=-EINVAL;
        if(!rc && nas_fs_node_same_identity(&source_node,&victim) && flags<=2ULL) {
            /* POSIX rename of two hard links to the SAME inode is a
             * namespace no-op, including an EXCHANGE of identical inodes.
             * Do not rekey one Dentry when both names already exist. */
            rc=flags==1ULL ? -EEXIST : 0;
            int dropped=nas_vfs_path_put(&target);
            target=(struct nas_vfs_path){0};
            if(dropped && !rc)rc=dropped;
            goto finish;
        }
        if(!rc && before.filesystem->rename_checked &&
           checked_mutation_has_private_cover(target.dentry))rc=-EBUSY;
        if(!rc && flags!=2ULL && !private_cover_detachable(target.dentry))
            rc=-EBUSY;
        if(!rc)rc=alias_mutation_prepare(new_parent,new_name,target.dentry,&new_mirrors);
        if(!rc && flags!=2ULL && (victim.is_dir || victim.nlink<=1)) {
            overwritten=victim;
            erased_overwritten=true;
        }
        if(!rc && flags!=2ULL && !after.filesystem->rename_replace_open_safe &&
           victim.mount==after.mount && victim.ino &&
           inode_lease(&victim) && inode_lease(&victim)->refs>1)
            rc=-EBUSY;
        /* If only this Path owns the target Dentry, dropping it before
         * rename preserves the provider's existing last-pin behavior.
         * Otherwise another owner already keeps its single inode lease
         * live; hold our Path through commit to detach that exact edge.
         * Exchange needs both names even when neither has other owners. */
        if(flags!=2ULL && target.dentry->refs==1) {
            int dropped=nas_vfs_path_put(&target);
            target=(struct nas_vfs_path){0};
            if(dropped && !rc)rc=dropped;
        }
        if(rc)goto finish;
    } else if(rc!=-ENOENT)goto finish;
    else if(flags==2ULL)goto finish; /* exchange requires both names */
    else {
        rc=alias_mutation_prepare(new_parent,new_name,NULL,&new_mirrors);
        if(rc)goto finish;
    }
    /* Reserve the new parent owner BEFORE the provider's irreversible
     * rename. A refcount overflow must not detach the renamed File after
     * filesystem mutation has already succeeded. */
    bool reserved=false,exchange_refs=false;
    if(flags==2ULL && old_parent->dentry!=new_parent->dentry) {
        rc=dentry_ref(new_parent->dentry);
        if(rc)goto finish;
        rc=dentry_ref(old_parent->dentry);
        if(rc) {
            (void)dentry_put(new_parent->dentry);
            goto finish;
        }
        exchange_refs=true;
    } else if(flags!=2ULL && source.dentry->parent!=new_parent->dentry) {
        rc=dentry_ref(new_parent->dentry);
        if(rc)goto finish;
        reserved=true;
    }
    struct cover_moves moves={0};
    if(old_parent->dentry!=new_parent->dentry)
        rc=cover_moves_prepare(&moves,source.dentry,flags==2ULL?target.dentry:NULL,
                               old_parent->dentry,new_parent->dentry,
                               old_name,new_name);
    else rc=0;
    unsigned invalidated=0;
    if(!rc) {
        if(before.filesystem->rename_checked)
            rc=before.filesystem->rename_checked(&before,old_name,&after,
                                                 new_name,flags,&invalidated);
        else
            rc=before.filesystem->rename(&before,old_name,&after,new_name,flags);
    }
    if(!rc) {
        if(old_mirrors)alias_mutation_publish(old_parent,old_name);
        if(new_mirrors)alias_mutation_publish(new_parent,new_name);
        if(flags==2ULL)
            dentry_notice_exchange(&source,&target,old_parent,new_parent);
        else dentry_notice_rename(&source,&target,new_parent,new_name);
        cover_moves_publish(&moves);
        uint32_t cookie=nas_inotify_rename_cookie();
        nas_inotify_emit_child(&before,old_name,NAS_IN_MOVED_FROM,cookie,
                              source_node.is_dir);
        nas_inotify_emit_child(&after,new_name,NAS_IN_MOVED_TO,cookie,
                              source_node.is_dir);
        nas_inotify_emit_node(&source_node,NAS_IN_MOVE_SELF);
        if(erased_overwritten)nas_inotify_erase_node(&overwritten);
        if(flags==2ULL) {
            struct nas_fs_node exchanged={0};
            if(!nas_vfs_path_node(&target,&exchanged)) {
                cookie=nas_inotify_rename_cookie();
                nas_inotify_emit_child(&after,new_name,NAS_IN_MOVED_FROM,
                                      cookie,exchanged.is_dir);
                nas_inotify_emit_child(&before,old_name,NAS_IN_MOVED_TO,
                                      cookie,exchanged.is_dir);
                nas_inotify_emit_node(&exchanged,NAS_IN_MOVE_SELF);
            }
        }
    } else {
        /* There was no successful rename to publish. Retire only the
         * pre-call edges invalidated by the provider's error outcome. */
        if(invalidated&NAS_VFS_RENAME_INVALIDATE_SOURCE) {
            if(old_mirrors)alias_mutation_publish(old_parent,old_name);
            dentry_invalidate_namespace(source.dentry);
        }
        if(invalidated&NAS_VFS_RENAME_INVALIDATE_TARGET) {
            if(new_mirrors)alias_mutation_publish(new_parent,new_name);
            dentry_invalidate_namespace(target.dentry);
        }
        cover_moves_discard(&moves);
        if(exchange_refs) {
            (void)dentry_put(old_parent->dentry);
            (void)dentry_put(new_parent->dentry);
        } else if(reserved)(void)dentry_put(new_parent->dentry);
    }
finish:
    {
        if(target.dentry) {
            int dropped=nas_vfs_path_put(&target);
            if(dropped && !rc)rc=dropped;
        }
        int dropped=nas_vfs_path_put(&source);
        return dropped ? dropped : rc;
    }
}
int nas_vfs_link_child(const struct nas_vfs_path *old_parent,
                       const char *old_name,
                       const struct nas_vfs_path *new_parent,
                       const char *new_name) {
    struct nas_fs_node before,after;
    int rc=child_parent_node_access(old_parent,old_name,&before,false,false);
    if(rc)return rc;
    rc=child_parent_node(new_parent,new_name,&after);
    if(rc)return rc;
    struct nas_vfs_path source={0};
    rc=child_exists(old_parent,old_name,&source);
    if(rc)return rc;
    struct nas_fs_node node;
    rc=nas_vfs_path_node(&source,&node);
    if(!rc)rc=nas_dac_owner(&node); /* conservative protected_hardlinks */
    /* Linux rejects hardlinks to directories before the cross-mount
     * restriction; an already-mounted directory remains EPERM. */
    if(!rc && node.is_dir)rc=-EPERM;
    if(!rc && before.mount!=after.mount)rc=-EXDEV;
    if(!rc && node.mount!=after.mount)rc=-EXDEV;
    if(!rc && !nas_vfs_can_write(&after))rc=-EROFS;
    if(!rc) {
        struct nas_vfs_path target={0};
        int exists=child_exists(new_parent,new_name,&target);
        if(!exists) {
            (void)nas_vfs_path_put(&target);
            rc=-EEXIST;
        } else if(exists!=-ENOENT)rc=exists;
    }
    if(!rc)rc=after.filesystem->link ?
             after.filesystem->link(&before,old_name,&after,new_name) :
             -EOPNOTSUPP;
    if(!rc)nas_inotify_emit_child(&after,new_name,NAS_IN_CREATE,0,false);
    int released=nas_vfs_path_put(&source);
    return released ? released : rc;
}
int nas_vfs_link_path_child(const struct nas_vfs_path *source,
                            const struct nas_vfs_path *new_parent,
                            const char *new_name) {
    if(!source || !source->dentry || source->dentry->detached ||
       !source->dentry->parent)return -ENOENT;
    if(source->view)return -EOPNOTSUPP;
    struct nas_vfs_path parent={.mount=source->dentry->parent->node.mount,
                                .mount_id=source->dentry->parent->node.mount_id,
                                .dentry=source->dentry->parent};
    return nas_vfs_link_child(&parent,source->dentry->name,
                              new_parent,new_name);
}
int nas_vfs_symlink_child(const char *target,
                          const struct nas_vfs_path *parent,const char *name) {
    if(!target)return -EINVAL;
    return create_simple_child(parent,name,0,target,CHILD_SYMLINK);
}
static bool valid_vfs_dirent(const struct nas_vfs_dirent *entry) {
    unsigned length=entry->name_len;
    if(!entry->ino || !length || length>255 || entry->name[length])
        return false;
    for(unsigned i=0;i<length;i++)
        if(!entry->name[i] || entry->name[i]=='/')return false;
    return true;
}
/* An attachment is owned by the VFS parent inode and child basename.
 * The parent filesystem cannot know about mountpoints created above it.
 * This identity match is the same as lookup_step's mount crossing: the
 * absolute string spelling of an old directory is NOT the mount owner. */
static bool mounted_child_of(const struct mount_slot *slot,
                             const struct nas_fs_node *parent,
                             const struct nas_vfs_dentry *parent_dentry,
                             const char **name) {
    const struct nas_vfs_dentry *edge_parent;
    if(!mount_project_edge(slot,&edge_parent,name) ||
       (slot->private_attachment && parent_dentry!=edge_parent))
        return false;
    const struct nas_fs_node *owner=dentry_node(edge_parent);
    return slot->used && owner && parent &&
           owner->mount==parent->mount &&
           owner->mount_id==parent->mount_id &&
           owner->ino==parent->ino &&
           owner->inode==parent->inode;
}
static int mounted_directory_entry(const struct mount_slot *slot,
                                   const char *name,
                                   struct nas_vfs_dirent *entry) {
    /* The root inode number comes from the real mounted provider. Never
     * invent st_ino using a mount index or expose a kernel address. */
    struct nas_fs_node root={0};
    int rc=attachment_root(slot,&root);
    if(rc)return rc;
    if(!root.is_dir || !root.ino)return -EIO;
    unsigned length=(unsigned)strlen(name);
    if(!length || length>255)return -EIO;
    entry->ino=root.ino;entry->dtype=4;
    entry->name_len=(uint8_t)length;
    memcpy(entry->name,name,length+1);
    return 0;
}
/* VFS-owned mount dentries are visible through the SAME readdir path for
 * all providers. Synthetic boot mountpoints are inserted after "."/"..",
 * shifting underlying provider cookies by the number of VFS-only entries.
 * Real covered mountpoints retain their provider cookie/name, but report
 * the mounted ROOT inode, not the obscured underlay's inode number.
 * There is no filesystem-specific getdents syscall or vendor change. */
static int read_dir_in_view(const struct nas_vfs_mount_view *view,
                     const struct nas_vfs_dentry *dentry,
                     const struct nas_fs_node *node,
                     uint64_t cursor,struct nas_vfs_dirent *entries,
                     unsigned maximum) {
    if(!node || !node->filesystem || !node->mount ||
       !entries || !maximum)
        return -EINVAL;
    if(!node->is_dir)return -ENOTDIR;
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(!node->filesystem->read_dir)return -EOPNOTSUPP;
    unsigned virtual_count=0;
    unsigned view_cursor=0;
    const struct mount_slot *slot;
    while((slot=next_visible_attachment(view,&view_cursor)))
        if(mounted_child_of(slot,node,dentry,NULL) && !slot->covered_path.dentry)
            ++virtual_count;
    unsigned written=0;
    if(virtual_count && cursor<2) {
        unsigned first=(unsigned)(2-cursor);
        if(first>maximum)first=maximum;
        int got=node->filesystem->read_dir(&provider,cursor,entries,first);
        /* The common provider contract starts with "." and "..";
         * refusing a malformed backend is safer than inventing cookies. */
        if(got!=(int)first)return got<0?got:-EIO;
        for(unsigned i=0;i<first;i++) {
            const struct nas_vfs_dirent *e=&entries[i];
            const char *dot=(cursor+i)==0?".":"..";
            if(!valid_vfs_dirent(e) || strcmp(e->name,dot))
                return -EIO;
        }
        written=(unsigned)got;
        cursor+=(unsigned)got;
    }
    if(virtual_count && written<maximum && cursor<2+virtual_count) {
        unsigned ordinal=0;
        view_cursor=0;
        while(written<maximum && (slot=next_visible_attachment(view,&view_cursor))) {
            const char *name;
            if(!mounted_child_of(slot,node,dentry,&name) || slot->covered_path.dentry)
                continue;
            if(cursor>2+ordinal) {++ordinal;continue;}
            if(cursor!=2+ordinal)return -EIO;
            int rc=mounted_directory_entry(slot,name,&entries[written]);
            if(rc)return written?(int)written:rc;
            ++written;++cursor;++ordinal;
        }
    }
    if(written<maximum) {
        /* Provider logical cookies begin at zero. VFS synthetic entries
         * shift only child enumeration, never the provider's dot records. */
        uint64_t backend_cursor=cursor>=2+virtual_count ?
                                cursor-virtual_count : cursor;
        int got=node->filesystem->read_dir(&provider,backend_cursor,
                                            entries+written,maximum-written);
        if(got<0)return written?(int)written:got;
        if((unsigned)got>maximum-written)return -EIO;
        for(int j=0;j<got;j++) {
            struct nas_vfs_dirent *entry=&entries[written+(unsigned)j];
            /* Validate the UNTRUSTED provider entry before strcmp() or
             * replacing its fields with the mounted child metadata.
             * A malformed unterminated name must not be dereferenced
             * beyond the buffer or hidden by a covered mountpoint. */
            if(!valid_vfs_dirent(entry))return -EIO;
            /* A real covered mountpoint is one directory entry, but its
             * inode must be the visible mount root (Linux dcache rule). */
            view_cursor=0;
            while((slot=next_visible_attachment(view,&view_cursor))) {
                const char *name;
                if(!mounted_child_of(slot,node,dentry,&name) ||
                   !slot->covered_path.dentry || strcmp(entry->name,name))continue;
                int rc=mounted_directory_entry(slot,name,entry);
                if(rc)return rc;
                break;
            }
        }
        written+=(unsigned)got;
    }
    const struct mount_slot *owner=node_attachment_slot(node);
    const struct nas_fs_node *logical_parent=owner && !owner->private_disconnected &&
        owner->alias_source.dentry &&
        dentry && owner->parent_path.dentry &&
        nas_vfs_nodes_same_backing_inode(node,dentry_node(owner->alias_source.dentry)) ?
        dentry_node(owner->parent_path.dentry) : NULL;
    for(unsigned i=0;i<written;i++) {
        if(!valid_vfs_dirent(&entries[i]))return -EIO;
        if(logical_parent && !strcmp(entries[i].name,".."))
            entries[i].ino=logical_parent->ino;
    }
    return (int)written;
}
int nas_vfs_read_dir(const struct nas_fs_node *node,
                     uint64_t cursor,struct nas_vfs_dirent *entries,
                     unsigned maximum) {
    return read_dir_in_view(NULL,NULL,node,cursor,entries,maximum);
}
int nas_vfs_path_read_dir(const struct nas_vfs_path *path,
                          uint64_t cursor,struct nas_vfs_dirent *entries,
                          unsigned maximum) {
    struct nas_fs_node node;
    int rc=nas_vfs_path_node(path,&node);
    if(rc)return rc;
    for(const struct nas_vfs_dentry *d=path->dentry;d;d=d->parent)
        if(d->namespace_edge_invalidated)return -ENOENT;
    return read_dir_in_view(path->view,path->dentry,&node,cursor,entries,maximum);
}
/* Authorization for an already validated inode. Keep attachment and
 * provider policy at one gate so metadata and data writes cannot diverge. */
static bool vfs_node_read_only(const struct nas_fs_node *node) {
    const struct mount_slot *slot=node_attachment_slot(node);
    return slot_super_read_only(slot) || slot->superblock.attachment_read_only;
}
bool nas_vfs_can_write(const struct nas_fs_node *node) {
    return !vfs_node_status(node) && !vfs_node_read_only(node);
}
/* A namespace operation always resolves the actual mounted PARENT first.
 * A new pathname has no inode to look up, so selecting by its own lookup
 * would accidentally fall through to an unrelated underlying mount. */
/* One open transaction for ordinary paths AND rootless bootstrap callers.
 * The caller supplies owned cwd/dirfd anchors when available. No second
 * pathname-based O_CREAT/truncate path exists: negative-final creation,
 * inode pinning and Dentry publication use the same Path-first owner. */
int nas_vfs_open_path_at(const struct nas_vfs_path *start,
                         const struct nas_vfs_path *root_clamp,
                         const char *path,
                         const struct nas_vfs_open_options *options,
                         struct nas_fs_node *owned,
                         struct nas_vfs_path *owned_path) {
    return nas_vfs_open_path_in_view(NULL,start,root_clamp,path,options,
                                     owned,owned_path);
}
int nas_vfs_open_path_in_view(struct nas_vfs_mount_view *view,
                              const struct nas_vfs_path *start,
                              const struct nas_vfs_path *root_clamp,
                              const char *path,
                              const struct nas_vfs_open_options *options,
                              struct nas_fs_node *owned,
                              struct nas_vfs_path *owned_path) {
    if(!path || !options || !owned || (view && !owned_path) ||
       (owned_path && (owned_path==start || owned_path==root_clamp)))
        return -EINVAL;
    *owned=(struct nas_fs_node){0};
    if(owned_path)*owned_path=(struct nas_vfs_path){0};
    if(options->access>2)return -EINVAL;
    bool write_intent=options->access || options->create || options->truncate;
    /* A capture alone is never writable. If there is a private writable
     * instance, check the final inode or negative-final parent below. */
    if(view && write_intent && !private_write_target(view,NULL))return -EROFS;
    bool follow=options->follow_final &&
                !(options->create && options->exclusive);
    struct nas_vfs_path target_path={0};
    int rc=nas_fs_lookup_path_in_view(view,start,root_clamp,path,follow,
                                      &target_path);
    bool created=false;
    if(rc==-ENOENT && options->create) {
        if(options->directory_only)return -ENOTDIR;
        if(options->truncate && !options->path_only && !options->access)
            return -EINVAL;
        if(!free_inode_lease_slot())return -ENOMEM;
        struct nas_vfs_path parent={0};
        char leaf[256];
        rc=nas_fs_resolve_create_parent_in_view(view,start,root_clamp,path,
                                                 &parent,leaf);
        if(rc)return rc;
        struct nas_fs_node owner;
        rc=child_parent_node_access(&parent,leaf,&owner,true,true);
        if(!rc && !nas_vfs_can_write(&owner))rc=-EROFS;
        if(!rc && !owner.filesystem->create)rc=-EOPNOTSUPP;
        if(!rc && parent.dentry->refs==UINT32_MAX)rc=-EMFILE;
        /* Reserve the exact positive Dentry allocation BEFORE publishing
         * O_CREAT. The common heap cannot fail this acquire after create. */
        struct nas_vfs_dentry *reserved=NULL;
        struct nas_vfs_mount_view *reserved_view=NULL;
        if(!rc) {
            reserved=nas_heap_calloc(1,sizeof(*reserved));
            if(!reserved)rc=-ENOMEM;
        }
        if(!rc && view) {
            rc=nas_vfs_mount_view_get(view);
            if(!rc)reserved_view=view;
        }
        if(!rc)rc=nas_vfs_create_child(&parent,leaf,options->create_mode);
        if(!rc) {
            struct nas_fs_node new_node={0};
            rc=owner.filesystem->lookup_child(&owner,leaf,&new_node);
            if(!rc) {
                new_node.mount=owner.mount;
                new_node.mount_id=owner.mount_id;
                new_node.filesystem=owner.filesystem;
                struct nas_vfs_dentry *entry=NULL;
                rc=dentry_acquire_ready(parent.dentry,leaf,&new_node,
                                         reserved,&entry);
                if(!rc) {
                    target_path=(struct nas_vfs_path){.mount=new_node.mount,
                                .mount_id=new_node.mount_id,.dentry=entry,
                                .view=reserved_view};
                    reserved_view=NULL;
                    if(entry!=reserved)(void)nas_heap_free(reserved);
                    reserved=NULL;
                    created=true;
                }
            }
            if(rc) {
                /* Best-effort rollback of a just-published zero-length
                 * file if its backend cannot supply an owned identity. */
                if(!owner.filesystem->unlink ||
                   owner.filesystem->unlink(&owner,leaf,0))rc=-EIO;
            }
        }
        if(reserved)(void)nas_heap_free(reserved);
        nas_vfs_mount_view_put(reserved_view);
        int parent_drop=nas_vfs_path_put(&parent);
        if(parent_drop && !rc)rc=parent_drop;
        if(rc) {
            if(target_path.dentry)(void)nas_vfs_path_put(&target_path);
            return rc;
        }
    } else if(rc)return rc;
    if(!created && options->create && options->exclusive)rc=-EEXIST;
    struct nas_fs_node node={0};
    if(!rc)rc=nas_vfs_path_node(&target_path,&node);
    /* The exact validated attachment controls device activation; do not
     * consult the parent, a textual path, or a global device registry. */
    const uint32_t file_kind=node.mode&0170000U;
    if(!rc && !options->path_only && (file_kind==0020000U || file_kind==0060000U) &&
       (node.mount->private_restrictions&NAS_VFS_MOUNT_NODEV))rc=-EACCES;
    if(!rc && view && write_intent && !private_write_target(view,&node))rc=-EROFS;
    if(!rc && options->directory_only && !node.is_dir)rc=-ENOTDIR;
    if(!rc && view && !options->path_only && !node.is_dir &&
       !node.is_symlink && (node.mode&0170000U)!=0100000U)rc=-EOPNOTSUPP;
    if(!rc && node.is_symlink && !follow && !options->path_only)rc=-ELOOP;
    if(!rc && (node.mode&0170000U)==0140000U && !options->path_only)
        rc=-ENXIO;
    if(!rc && node.is_dir && (options->access || options->truncate))
        rc=-EISDIR;
    /* A read-only /dev namespace may still expose a writable character
     * device. Neither opening it O_RDWR nor O_TRUNC mutates devfs inode
     * bytes; the underlying FileOps owns its data plane. */
    bool character=(node.mode&0170000U)==0020000U;
    bool fifo=(node.mode&0170000U)==0010000U;
    if(!rc && !options->path_only && !node.is_dir && !character && !fifo &&
       (options->access || options->truncate) &&
       !nas_vfs_can_write(&node))rc=-EROFS;
    if(!rc && options->truncate && !options->access && !options->path_only)
        rc=-EINVAL;
    /* POSIX open(O_CREAT) grants the freshly created file description even
     * when requested mode (after umask) is 0000. DAC applies to reopening
     * existing inodes, not to the just-created inode in this transaction. */
    if(!rc && !created && !options->path_only) {
        unsigned need=options->access==0 ? NAS_DAC_READ :
                      options->access==1 ? NAS_DAC_WRITE :
                                           NAS_DAC_READ|NAS_DAC_WRITE;
        rc=nas_dac_mode(&node,need);
    }
    if(!rc)rc=nas_vfs_node_pin(&node);
    const bool pinned=!rc;
    if(!rc && view && !options->path_only && options->access)
        rc=nas_vfs_private_writer_get(&node,&target_path.file_write_lease);
    if(!rc && options->truncate && !options->path_only &&
       !character && !fifo) {
        rc=nas_vfs_resize(&node,0);
        if(!rc)node.size=0;
    }
    if(rc) {
        if(target_path.dentry)(void)nas_vfs_path_put(&target_path);
        if(pinned)(void)nas_vfs_node_unpin(&node);
        return rc;
    }
    inotify_emit_inode_and_parents(&node,NAS_IN_OPEN);
    *owned=node;
    if(owned_path)*owned_path=target_path;
    else (void)nas_vfs_path_put(&target_path);
    return 0;
}
int nas_vfs_create(const char *path,uint64_t mode) {
    if(!path || path[0]!='/')return -EINVAL;
    if(nas_fs_root_only(path))return -EEXIST;
    /* Absolute compatibility callers use the same owned parent and child
     * transaction as createat/openat. Never re-resolve a canonical spelling
     * after namei, especially through a symlink to a renamed directory. */
    struct nas_vfs_path parent={0};
    char leaf[256];
    int rc=nas_fs_lookup_parent_at(NULL,NULL,path,&parent,leaf);
    if(rc)return rc;
    rc=nas_vfs_create_child(&parent,leaf,mode);
    int dropped=nas_vfs_path_put(&parent);
    return dropped ? dropped : rc;
}
int64_t nas_vfs_write_at(const struct nas_fs_node *node,uint64_t offset,
                         const uint8_t *src,uint64_t length) {
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(vfs_node_read_only(node))return -EROFS;
    if(node->is_dir)return -EISDIR;
    if(!src && length)return -EFAULT;
    if(offset>INT64_MAX || length>INT64_MAX-offset)return -EFBIG;
    if(!node->filesystem->write_at)return -EOPNOTSUPP;
    int64_t written=node->filesystem->write_at(&provider,offset,src,length);
    if(written>0 && (uint64_t)written>length)return -EIO;
    if(written>0 && offset+(uint64_t)written>nas_vfs_node_size(node))
        publish_inode_size(node,offset+(uint64_t)written);
    if(written>0)inotify_emit_inode_and_parents(node,NAS_IN_MODIFY);
    return written;
}
int nas_vfs_acquire_shared_page(const struct nas_fs_node *node,
                                uint64_t offset,uint64_t *pa_owned) {
    if(!pa_owned)return -EINVAL;
    *pa_owned=0;
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(node->is_dir)return -EISDIR;
    if(offset&4095ULL)return -EINVAL;
    if(offset>=nas_vfs_node_size(node))return -EFAULT;
    if(!node->filesystem->acquire_shared_page)return -ENOSYS;
    return node->filesystem->acquire_shared_page(&provider,offset,pa_owned);
}
int nas_vfs_shared_page_resident(const struct nas_fs_node *node,uint64_t offset) {
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(node->is_dir)return -EISDIR;
    if(offset&4095ULL)return -EINVAL;
    if(offset>=nas_vfs_node_size(node))return 0;
    if(!node->filesystem->shared_page_resident)return -ENOSYS;
    return node->filesystem->shared_page_resident(&provider,offset);
}
int nas_vfs_touch_shared(const struct nas_fs_node *node) {
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(vfs_node_read_only(node))return -EROFS;
    if(node->is_dir)return -EISDIR;
    if(!node->filesystem->touch_shared)return -EOPNOTSUPP;
    int rc=node->filesystem->touch_shared(&provider);
    if(!rc)inotify_emit_inode_and_parents(node,NAS_IN_MODIFY);
    return rc;
}
int nas_vfs_resize(const struct nas_fs_node *node,uint64_t length) {
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(node->is_dir)return -EISDIR;
    if(length>INT64_MAX)return -EFBIG;
    if(vfs_node_read_only(node))return -EROFS;
    if(!node->filesystem->resize)return -EOPNOTSUPP;
    /* Only a real shrink revokes PTEs. Extending a file or ftruncate to
     * the existing size must not discard a resident private COW copy;
     * the filesystem provider zeroes any newly visible backing bytes. */
    uint64_t original_size=nas_vfs_node_size(node);
    int rc=node->filesystem->resize(&provider,length);
    if(!rc) {
        publish_inode_size(node,length);
        if(length<original_size)nas_vm_invalidate_file(node,length);
        inotify_emit_inode_and_parents(node,NAS_IN_MODIFY);
    }
    return rc;
}
/* Reservation is not ftruncate: sparse size growth cannot promise that
 * later writes have storage. Providers reserve real pages or disk blocks;
 * VFS owns permission and shared inode-size publication. */
int nas_vfs_preallocate(const struct nas_fs_node *node,uint64_t offset,
                        uint64_t length,unsigned mode) {
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(node->is_dir)return -EISDIR;
    if(vfs_node_read_only(node))return -EROFS;
    if(!length || offset>INT64_MAX || length>INT64_MAX-offset)
        return -EINVAL;
    if(!node->filesystem->preallocate)return -EOPNOTSUPP;
    /* The provider updates its live inode size before returning. Snapshot
     * the VFS lease first, otherwise a later getattr may expose the new
     * backend size while other open descriptors retain stale leased EOF. */
    uint64_t old_size=nas_vfs_node_size(node);
    int rc=node->filesystem->preallocate(&provider,offset,length,mode);
    if(!rc && !(mode&1U)) {
        uint64_t end=offset+length;
        if(end>old_size) {
            /* This is a growth-only operation: the provider has already
             * zeroed newly visible bytes; existing private COW leaves
             * are not invalidated on an EOF extension. */
            publish_inode_size(node,end);
        }
    }
    return rc;
}
int nas_vfs_sync(const struct nas_fs_node *node) {
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(!node->filesystem->sync)return node->filesystem->read_only ? 0 : -EOPNOTSUPP;
    return node->filesystem->sync(&provider);
}
int nas_vfs_sync_user(const struct nas_fs_node *node) {
    int rc=nas_vfs_sync(node);
    /* Only an explicitly successful user fsync/msync establishes a new
     * dirty epoch. A pre-commit MAP_FIXED/munmap flush must NOT tighten old
     * PTE permissions if its later metadata/frame transaction rolls back. */
    if(!rc)nas_vm_rearm_file(node);
    return rc;
}
int nas_vfs_statfs(const struct nas_fs_node *node,struct nas_vfs_statfs *out) {
    if(!out)return -EINVAL;
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(!node->filesystem->statfs)return -EOPNOTSUPP;
    *out=(struct nas_vfs_statfs){0};
    int rc=node->filesystem->statfs(&provider,out);
    if(!rc)out->effective_read_only=vfs_node_read_only(node);
    return rc;
}
int nas_vfs_sync_all(void) {
    ensure_defaults();
    int first_error=0;
    for(unsigned i=0;i<mount_slots;i++) {
        if(!mount_slot_at(i)->used || mount_slot_at(i)->private_attachment)continue;
        const struct nas_vfs_mount *mounted=&mount_slot_at(i)->superblock;
        if(mounted->read_only || mounted->type->read_only)continue;
        struct nas_fs_node root={0};
        int rc=mounted->type->root(mounted,&root);
        if(rc) {
            if(!first_error)first_error=rc;
            continue;
        }
        root.mount=mounted;
        root.filesystem=mounted->type;
        root.mount_id=mount_slot_at(i)->device_id;
        rc=nas_vfs_sync(&root);
        if(rc && !first_error)first_error=rc;
    }
    return first_error;
}
int nas_vfs_mkdir(const char *path,uint64_t mode) {
    if(!path || path[0]!='/')return -EINVAL;
    if(nas_fs_root_only(path))return -EEXIST;
    /* mkdir's final-slash and dot semantics differ from ordinary mutation:
     * existing regular files, symlinks and read-only mountpoints are EEXIST. */
    struct nas_vfs_path parent={0};
    char leaf[256];
    int rc=nas_fs_lookup_parent_mkdir_at(NULL,NULL,path,&parent,leaf);
    if(rc)return rc;
    rc=nas_vfs_mkdir_child(&parent,leaf,mode);
    int dropped=nas_vfs_path_put(&parent);
    return dropped ? dropped : rc;
}
int nas_vfs_unlink(const char *path,uint64_t flags) {
    if(flags&~0x200ULL)return -EINVAL; /* Linux AT_REMOVEDIR only */
    if(!path || path[0]!='/')return -EINVAL;
    if(nas_fs_root_only(path))return flags&0x200ULL ? -EBUSY : -EISDIR;
    /* mountpoint, pinned inode and detached-directory checks are centralized
     * in unlink_child and operate on the same parent Dentry as openat. */
    struct nas_vfs_path parent={0};
    char leaf[256];
    int rc=nas_fs_lookup_parent_at(NULL,NULL,path,&parent,leaf);
    if(rc)return rc;
    rc=nas_vfs_unlink_child(&parent,leaf,flags);
    int dropped=nas_vfs_path_put(&parent);
    return dropped ? dropped : rc;
}
int nas_vfs_rename(const char *oldpath,const char *newpath,uint64_t flags) {
    if(!oldpath || oldpath[0]!='/' || !newpath || newpath[0]!='/')
        return -EINVAL;
    struct nas_vfs_path from={0},to={0};
    char old_leaf[256],new_leaf[256];
    int rc=nas_fs_lookup_parent_at(NULL,NULL,oldpath,&from,old_leaf);
    if(rc)return rc;
    /* A trailing slash on the rename destination has special Linux rules;
     * carry the caller's intent instead of erasing it on canonicalization. */
    rc=nas_fs_lookup_parent_at_policy(NULL,NULL,newpath,
                                      NAS_FS_TRAILING_RENAME_DEST,
                                      &to,new_leaf);
    if(!rc) {
        size_t n=strlen(newpath);
        bool trailing=n>1 && newpath[n-1]=='/';
        rc=nas_vfs_rename_child_with_intent(&from,old_leaf,&to,new_leaf,
                                             flags,trailing);
    }
    int dropped_to=to.dentry ? nas_vfs_path_put(&to) : 0;
    int dropped_from=nas_vfs_path_put(&from);
    return dropped_to ? dropped_to : dropped_from ? dropped_from : rc;
}
int nas_vfs_chmod(const struct nas_fs_node *node,uint64_t mode) {
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    status=nas_dac_owner(node);
    if(status)return status;
    if(nas_dac_nonroot() && (mode&06000U))return -EPERM;
    if(vfs_node_read_only(node)) {
        /* Original Void install -d reports EROFS for .ICE-unix while
         * a later independent tmpfs chmod succeeds. Identify the actual
         * provider/mount reached by this failing chmod; never hard-code
         * X11 paths or pretend a read-only mount is writable. */
        static unsigned ro_chmod_reports;
        if(ro_chmod_reports++<12) {
            extern void nas_print(const char *);
            nas_print("[VFS CHMOD RO] fs=");
            nas_print(node->filesystem->name ? node->filesystem->name : "?");
            nas_print(" mount=");
            nas_print(node->mount && node->mount->mountpoint ?
                      node->mount->mountpoint : "?");
            nas_print("\n");
        }
        return -EROFS;
    }
    if(!node->filesystem->chmod)return -EOPNOTSUPP;
    int rc=node->filesystem->chmod(&provider,mode);
    if(!rc)inotify_emit_inode_and_parents(node,NAS_IN_ATTRIB);
    return rc;
}
int nas_vfs_setxattr(const struct nas_fs_node *node,const char *name,
                     const uint8_t *value,uint64_t size,unsigned flags) {
    struct nas_fs_node provider;
    int rc=vfs_node_checked(node,&provider);
    if(rc)return rc;
    if(vfs_node_read_only(node))return -EROFS;
    if(nas_dac_nonroot())return -EPERM; /* xattr namespace rules pending */
    if(!node->filesystem->setxattr)return -EOPNOTSUPP;
    rc=node->filesystem->setxattr(&provider,name,value,size,flags);
    if(!rc)inotify_emit_inode_and_parents(node,NAS_IN_ATTRIB);
    return rc;
}
int64_t nas_vfs_getxattr(const struct nas_fs_node *node,const char *name,
                         uint8_t *value,uint64_t capacity) {
    struct nas_fs_node provider;
    int rc=vfs_node_checked(node,&provider);
    if(rc)return rc;
    /* Lack of a filesystem xattr provider is ENOTSUP for every identity.
     * In particular, report capability absence before the conservative
     * nonroot policy: GNU ls must not mistake unsupported ext4 xattrs for
     * a genuine permission denial on a user-owned directory. */
    if(!node->filesystem->getxattr)return -EOPNOTSUPP;
    if(nas_dac_nonroot())return -EACCES; /* xattr read policy pending */
    return node->filesystem->getxattr(&provider,name,value,capacity);
}
int64_t nas_vfs_listxattr(const struct nas_fs_node *node,
                          uint8_t *names,uint64_t capacity) {
    struct nas_fs_node provider;
    int rc=vfs_node_checked(node,&provider);
    if(rc)return rc;
    if(!node->filesystem->listxattr)return -EOPNOTSUPP;
    if(nas_dac_nonroot())return -EACCES;
    return node->filesystem->listxattr(&provider,names,capacity);
}
int nas_vfs_removexattr(const struct nas_fs_node *node,const char *name) {
    struct nas_fs_node provider;
    int rc=vfs_node_checked(node,&provider);
    if(rc)return rc;
    if(vfs_node_read_only(node))return -EROFS;
    if(nas_dac_nonroot())return -EPERM;
    if(!node->filesystem->removexattr)return -EOPNOTSUPP;
    rc=node->filesystem->removexattr(&provider,name);
    if(!rc)inotify_emit_inode_and_parents(node,NAS_IN_ATTRIB);
    return rc;
}
int nas_vfs_fiemap_next(const struct nas_fs_node *node,uint64_t start,
                        uint64_t end,uint64_t *logical,uint64_t *length,
                        bool *last) {
    struct nas_fs_node provider;
    int rc=vfs_node_checked(node,&provider);
    if(rc)return rc;
    if(!node->filesystem->fiemap_next)return -EOPNOTSUPP;
    return node->filesystem->fiemap_next(&provider,start,end,logical,length,last);
}
int nas_vfs_chown(const struct nas_fs_node *node,uint32_t uid,uint32_t gid) {
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    if(nas_dac_nonroot())return -EPERM; /* chgrp rules pending */
    if(vfs_node_read_only(node))
        return -EROFS;
    if(!node->filesystem->chown)return -EOPNOTSUPP;
    int rc=node->filesystem->chown(&provider,uid,gid);
    if(!rc)inotify_emit_inode_and_parents(node,NAS_IN_ATTRIB);
    return rc;
}
int nas_vfs_utimens(const struct nas_fs_node *node,uint64_t atime,
                    uint64_t mtime,bool set_atime,bool set_mtime) {
    struct nas_fs_node provider;
    int status=vfs_node_checked(node,&provider);
    if(status)return status;
    status=nas_dac_owner(node);
    if(status)return status;
    if(vfs_node_read_only(node))return -EROFS;
    if(!node->filesystem->utimens)return -EOPNOTSUPP;
    int rc=node->filesystem->utimens(&provider,atime,mtime,set_atime,set_mtime);
    if(!rc)inotify_emit_inode_and_parents(node,NAS_IN_ATTRIB);
    return rc;
}

/* Return the exact registration token for an already resolved mount root.
 * The caller borrows it for the current non-sleeping VFS detach. Never
 * recover the provider from a mutable spelling or raw slot address. */
int nas_vfs_mount_root_registration(const struct nas_fs_node *node,
                                     const struct nas_vfs_mount **out) {
    if(!out)return -EINVAL;
    *out=NULL;
    int rc=vfs_node_status(node);
    if(rc)return rc;
    uint64_t id=0;
    bool is_root=false;
    rc=nas_vfs_statx_mount_identity(node->mount_id,node->ino,&id,&is_root);
    if(rc)return rc;
    if(!is_root)return -EINVAL;
    for(unsigned i=0;i<mount_slots;i++) {
        const struct mount_slot *slot=mount_slot_at(i);
        if(slot->used && slot->device_id==id &&
           &slot->superblock==node->mount) {
            *out=slot->registration;
            return 0;
        }
    }
    return -ESTALE;
}

int nas_vfs_mount_view_hide_leaf(struct nas_vfs_mount_view *view,
                                 const struct nas_vfs_path *root) {
    if(!view || !root || !root->dentry)return -EINVAL;
    if(root->view!=view)return -EXDEV;
    struct nas_fs_node node;
    int rc=nas_vfs_path_node(root,&node);
    if(rc)return rc;
    unsigned at=0;
    for(;at<view->count;at++) {
        const struct mount_view_member *m=&view->members[at];
        if(&m->slot->superblock==node.mount && m->incarnation==node.mount_id)
            break;
    }
    if(at==view->count)return -ENOENT;
    struct mount_slot *slot=view->members[at].slot;
    /* A scope's bootstrap roots and permanent infrastructure are not
     * hideable. Dropping a parent would leave a disconnected member. */
    if(slot->private_attachment || slot->superblock.permanent ||
       !mount_parent_inode(slot))
        return -EBUSY;
    uint64_t id=0;
    bool is_root=false;
    rc=nas_vfs_statx_mount_identity(node.mount_id,node.ino,&id,&is_root);
    if(rc)return rc;
    if(!is_root || id!=slot->device_id)return -EINVAL;
    for(unsigned i=0;i<view->count;i++) {
        const struct nas_fs_node *parent=mount_parent_inode(view->members[i].slot);
        if(parent && parent->mount==node.mount && parent->mount_id==id)
            return -EBUSY;
        const struct mount_slot *member=view->members[i].slot;
        if(member->alias_source.dentry && !member->superblock.type->read_only &&
           dentry_contains(root->dentry,member->alias_source.dentry))
            return -EBUSY;
    }
    /* Commit under the same single-CPU, process-context VFS invariant as
     * capture. Change exactly one membership lease, not global attachment
     * or propagation state. An already-owned Path/File still pins its old
     * inode. Future namei/getdents/mountinfo use the updated membership. */
    if(!slot->view_refs)__builtin_trap();
    --view->count;
    for(unsigned i=at;i<view->count;i++)view->members[i]=view->members[i+1];
    view->members[view->count]=(struct mount_view_member){0};
    --slot->view_refs;
    return 0;
}

/* Check the same projected edges as scoped namei. This is topology-only
 * and may be replayed after the worker's potentially blocking lookup. */
static int private_attach_check_view(const struct nas_vfs_mount_view *view,
                                     const struct nas_vfs_dentry *target) {
    const struct nas_vfs_dentry *parent=target->parent;
    if(mutable_alias_mount_busy(parent,target))return -EBUSY;
    bool parent_visible=false;
    unsigned cursor=0;
    const struct mount_slot *visible;
    while((visible=next_visible_attachment(view,&cursor))) {
        if(&visible->superblock==parent->node.mount &&
           visible->device_id==parent->node.mount_id)parent_visible=true;
        const struct nas_vfs_dentry *edge_parent;
        const char *edge_name;
        if(!mount_project_edge(visible,&edge_parent,&edge_name))continue;
        if(edge_parent==parent && !strcmp(edge_name,target->name))
            return -EEXIST;
        /* Do not strand ordinary or private child mounts behind the new
         * overlay. Stacking/reparenting is not part of this contract. */
        if(edge_parent && dentry_contains(target,edge_parent))return -EBUSY;
    }
    return parent_visible ? 0 : -ENOENT;
}
static bool private_underlay_needs_worker(const struct nas_vfs_mount *mount) {
    /* Immutable providers keep their original behavior. Mutable providers
     * using asynchronous I/O must serialize both attach and receipt detach
     * on the same exact provider worker, not an arbitrary kernel thread. */
    return mount && !mount->type->read_only && mount->worker_io;
}
static bool private_underlay_worker_available(const struct nas_vfs_mount *mount) {
    if(!private_underlay_needs_worker(mount))return true;
#ifdef NAS_ENABLE_M180_FS_USER_IRQ
    return !worker_mount_denied(mount);
#else
    return false;
#endif
}
/* Internal provider registration only. A private attachment keeps backend
 * identity in the same stable registry, but participates exclusively in
 * its receipt's view membership. Its Dentry anchors do NOT own that view. */
static int register_private(struct nas_vfs_mount_view *view,
                const struct nas_vfs_path *target,
                const struct nas_vfs_mount *registration,
                const struct nas_vfs_mount *receipt,
                const struct nas_vfs_path *alias,uint64_t *id) {
    if(!id)return -EINVAL;
    *id=0;
    if(!view || !target || !target->dentry || !registration ||
       !registration->type || !registration->type->root ||
       !registration->type->lookup_child || !registration->type->name ||
       registration->permanent || registration->attachment_read_only ||
       (registration->private_restrictions&~NAS_VFS_MOUNT_PRIVATE_RESTRICTIONS) ||
       registration->fallback_on_miss || registration->allow_missing_mountpoint ||
       registration->worker_io)return -EINVAL;
    if(!registration->read_only &&
       (registration->type->read_only || !registration->type->create ||
        !registration->type->write_at || !registration->type->resize))
        return -EOPNOTSUPP;
    if(target->view!=view)return -EXDEV;
    struct nas_fs_node covered;
    int rc=nas_vfs_path_node(target,&covered);
    if(rc)return rc;
    if(!covered.is_dir)return -ENOTDIR;
    struct nas_vfs_dentry *parent=target->dentry->parent;
    if(!parent)return -EBUSY;
    if(covered.mount!=parent->node.mount ||
       covered.mount_id!=parent->node.mount_id)return -EOPNOTSUPP;
    if(mutable_alias_mount_busy(parent,target->dentry))return -EBUSY;
    /* For mutable providers, an exact cover may be moved or disconnected
     * by another view. Admit only real provider operations that preserve
     * each pinned directory through rewrite/removal. An ordinary RO
     * remount is not proof that a mutable provider can never change. */
    const bool movable=!covered.filesystem->read_only;
    if(movable &&
       ((!covered.filesystem->unlink && !covered.filesystem->unlink_checked) ||
        (!covered.filesystem->rename && !covered.filesystem->rename_checked) ||
        !covered.filesystem->unlink_open_dir_safe ||
        !covered.filesystem->rename_replace_open_safe))
        return -EOPNOTSUPP;
    /* Checked mutations may invalidate an edge even on error. Their normal
     * mutation preflight rejects covers and their ancestors before any
     * provider call; private registration doesn't relax that protection. */
    if(!private_underlay_worker_available(covered.mount))return -EBUSY;
    char path[256];
    rc=nas_vfs_path_string(target,path); /* checks all anchored ancestors */
    if(rc)return rc;
    if(!canonical_mountpoint(registration->mountpoint) ||
       strcmp(path,registration->mountpoint))return -EINVAL;
    rc=private_attach_check_view(view,target->dentry);
    if(rc)return rc;
    /* A held directory in a covered ancestor is a valid File anchor,
     * but not a currently reachable namespace mount target. The lookup
     * confirms the exact owned Path; it never chooses the attachment
     * target by spelling. Worker providers may park during this step. */
    struct nas_vfs_path present={0};
    rc=nas_fs_lookup_path_in_view(view,NULL,NULL,path,true,&present);
    if(rc)return rc;
    bool same=present.dentry==target->dentry;
    rc=nas_vfs_path_put(&present);
    if(rc)return rc;
    if(!same)return -ESTALE;
    /* Everything from this recheck to publication is memory-only. Check
     * ancestry, spelling and view membership again after the last provider
     * lookup and use the current owned parent for refcount publication. */
    char now[256];
    rc=nas_vfs_path_string(target,now);
    if(rc)return rc;
    if(strcmp(path,now))return -ESTALE;
    parent=target->dentry->parent;
    if(!parent || covered.mount!=parent->node.mount ||
       covered.mount_id!=parent->node.mount_id)return -ESTALE;
    rc=private_attach_check_view(view,target->dentry);
    if(rc)return rc;
    const char *source=registration->source_label ?
                       registration->source_label : registration->type->name;
    if(strlen(source)>=sizeof(((struct mount_slot *)0)->source_label))
        return -ENAMETOOLONG;
    if(view->count==view->capacity || next_device_id==UINT64_MAX)return -ENOSPC;
    unsigned at=mount_slots;
    struct mount_slot *parent_slot=NULL;
    for(unsigned i=0;i<mount_slots;i++) {
        struct mount_slot *s=mount_slot_at(i);
        if(!s->used && at==mount_slots)at=i;
        if(!s->used)continue;
        if(s->registration==receipt)return -EEXIST;
        if(&s->superblock==parent->node.mount &&
           s->device_id==parent->node.mount_id)parent_slot=s;
    }
    if(!parent_slot)return -ESTALE;
    if(parent_slot->alias_source.dentry ||
       (movable && parent_slot->private_attachment))return -EOPNOTSUPP;
    if(parent_slot->child_refs==UINT32_MAX)return -EMFILE;
    if(at==mount_slots) {
        rc=grow_mount_slots();
        if(rc)return rc;
    }
    rc=nas_vfs_mount_view_get(view); /* private registration owns this lease */
    if(rc)return rc;
    rc=dentry_ref(parent);
    if(rc) {
        nas_vfs_mount_view_put(view);
        return rc;
    }
    rc=dentry_ref(target->dentry);
    if(rc) {
        (void)dentry_put(parent);
        nas_vfs_mount_view_put(view);
        return rc;
    }
    struct inode_backing_identity backing={0};
    if(alias) {
        backing=node_backing(dentry_node(alias->dentry));
        rc=backing.slot ? dentry_ref(alias->dentry) : -ESTALE;
        if(rc) {
            (void)dentry_put(target->dentry);
            (void)dentry_put(parent);
            nas_vfs_mount_view_put(view);
            return rc;
        }
    }
    struct mount_slot *slot=mount_slot_at(at);
    *slot=(struct mount_slot){
        .private_attachment=true,.registration=receipt,.backing=backing,
        .superblock=*registration,.device_id=next_device_id++,.view_refs=1,
        .parent_path={.dentry=parent,.mount=parent->node.mount,
                      .mount_id=parent->node.mount_id},
        .covered_path={.dentry=target->dentry,.mount=covered.mount,
                       .mount_id=covered.mount_id}
    };
    if(alias) {
        slot->alias_source=(struct nas_vfs_path){
            .dentry=alias->dentry,.mount=alias->mount,.mount_id=alias->mount_id
        };
        /* Canonical RO is live and distinct from this permanent alias
         * restriction. An otherwise writable backing stays writable. */
        slot->superblock.attachment_read_only=true;
    }
    memcpy(slot->path,path,strlen(path)+1);
    memcpy(slot->covered_name,target->dentry->name,strlen(target->dentry->name)+1);
    memcpy(slot->source_label,source,strlen(source)+1);
    slot->superblock.mountpoint=slot->path;
    slot->superblock.source_label=slot->source_label;
    ++parent_slot->child_refs;
    slot->used=true;
    view->members[view->count++]=(struct mount_view_member){
        .slot=slot,.incarnation=slot->device_id
    };
    *id=slot->device_id;
    return 0;
}

int nas_vfs_mount_view_register_private(struct nas_vfs_mount_view *view,
                const struct nas_vfs_path *target,
                const struct nas_vfs_mount *registration,uint64_t *id) {
    return register_private(view,target,registration,registration,NULL,id);
}
/* Derive '/' inside an exact provider instance, never from the
 * visible mount spelling. All ancestors remain pinned through source. */
static int alias_provider_path(const struct nas_vfs_path *source,
                    char *relative,size_t capacity,
                    const struct nas_vfs_dentry **anchor) {
    if(!source || !source->dentry || !relative || capacity<2)return -EINVAL;
    const struct nas_vfs_dentry *top=source->dentry;
    if(top->node.mount!=source->mount ||
       top->node.mount_id!=source->mount_id)return -ESTALE;
    size_t at=0;
    for(;;) {
        if(top->detached || top->private_disconnected_root)return -ENOENT;
        if(!top->parent || top->parent->node.mount!=source->mount ||
           top->parent->node.mount_id!=source->mount_id)break;
        size_t len=strlen(top->name);
        if(!len || strchr(top->name,'/'))return -ESTALE;
        if(len+1>=capacity-at)return -ENAMETOOLONG;
        at+=1+len;
        top=top->parent;
    }
    if(anchor)*anchor=top;
    if(!at) { memcpy(relative,"/",2);return 0; }
    relative[at]=0;
    for(const struct nas_vfs_dentry *d=source->dentry;d!=top;d=d->parent) {
        size_t len=strlen(d->name);
        at-=len;
        memcpy(relative+at,d->name,len);
        relative[--at]='/';
    }
    return 0;
}
enum alias_source_kind { ALIAS_IMMUTABLE_ROOT,ALIAS_IMMUTABLE_SUBTREE,ALIAS_MUTABLE_SUBTREE };
static int alias_readonly(struct nas_vfs_mount_view *view,
                const struct nas_vfs_path *source,const struct nas_vfs_path *target,
                const struct nas_vfs_mount *receipt,uint64_t *id,
                enum alias_source_kind kind) {
    if(!id)return -EINVAL;
    *id=0;
    if(!view || !source || !target || !source->dentry || !target->dentry ||
       !receipt)return -EINVAL;
    if(source->view!=view || target->view!=view)return -EXDEV;
    struct nas_fs_node src,dst;
    int rc=nas_vfs_path_node(source,&src);
    if(rc)return rc;
    rc=nas_vfs_path_node(target,&dst);
    if(rc)return rc;
    if(!src.is_dir || !dst.is_dir)return -ENOTDIR;
    /* Only guarded canonical operations on an explicitly synchronous
     * capability source may alter projected edges. The cover still needs
     * an intrinsically immutable provider; no shared writable underlay
     * or a mount-on-itself isolation transaction is accepted here. */
    if(!dst.filesystem->read_only)return -EOPNOTSUPP;
    if(kind==ALIAS_MUTABLE_SUBTREE) {
        const struct nas_vfs_type *type=src.filesystem;
        if(type->read_only || !type->coherent_readonly_alias_source ||
           !type->unlink || !type->rename || type->follow_magic ||
           !type->rename_replace_open_safe ||
           (!type->unlink_open_safe &&
            (!type->unlink_open_dir_safe || !type->unlink_open_file_safe)))
            return -EOPNOTSUPP;
    } else if(!src.filesystem->read_only || !src.filesystem->immutable_directory_tree)
        return -EOPNOTSUPP;
    /* Neither exact source namei nor target-underlay proof may park and
     * allow another task to change this view before publication. */
    for(const struct nas_vfs_dentry *d=source->dentry;d;d=d->parent)
        if(d->node.mount->worker_io)return -EOPNOTSUPP;
    for(const struct nas_vfs_dentry *d=target->dentry;d;d=d->parent)
        if(d->node.mount->worker_io)return -EOPNOTSUPP;
    struct mount_slot *owner=node_attachment_slot(&src);
    if(!owner || owner->private_attachment || owner->backing.slot ||
       src.mount->fallback_on_miss)return -EOPNOTSUPP;
    struct nas_fs_node root={0};
    rc=attachment_root(owner,&root);
    if(rc)return rc;
    const struct nas_vfs_dentry *anchor=NULL;
    char relative[sizeof(((struct nas_vfs_mount_snapshot *)0)->root)];
    rc=alias_provider_path(source,relative,sizeof(relative),&anchor);
    if(rc)return rc;
    if(!root.is_dir || !anchor->node.is_dir || anchor->node.ino!=root.ino ||
       anchor->node.inode!=root.inode || (kind==ALIAS_IMMUTABLE_ROOT && source->dentry!=anchor))
        return -EOPNOTSUPP;
    if(dentry_contains(source->dentry,target->dentry) ||
       dentry_contains(target->dentry,source->dentry))return -EINVAL;
    char source_name[256],target_name[256];
    rc=nas_vfs_path_string(source,source_name);
    if(rc)return rc;
    rc=nas_vfs_path_string(target,target_name);
    if(rc)return rc;
    struct nas_vfs_path present={0};
    rc=nas_fs_lookup_path_in_view(view,NULL,NULL,source_name,true,&present);
    if(rc)return rc;
    const bool same=present.dentry==source->dentry;
    rc=nas_vfs_path_put(&present);
    if(rc || !same)return rc?rc:-ESTALE;
    unsigned cursor=0;
    const struct mount_slot *member;
    while((member=next_visible_attachment(view,&cursor))) {
        const struct nas_vfs_dentry *parent;
        if(member!=owner && mount_project_edge(member,&parent,NULL) &&
           parent && dentry_contains(source->dentry,parent))return -EBUSY;
    }
    struct nas_vfs_mount registration=owner->superblock;
    registration.mountpoint=target_name;
    registration.permanent=false;
    registration.read_only=true;
    registration.allow_missing_mountpoint=false;
    return register_private(view,target,&registration,receipt,source,id);
}
int nas_vfs_mount_view_alias_immutable_root(struct nas_vfs_mount_view *view,
                const struct nas_vfs_path *source,const struct nas_vfs_path *target,
                const struct nas_vfs_mount *receipt,uint64_t *id) {
    return alias_readonly(view,source,target,receipt,id,ALIAS_IMMUTABLE_ROOT);
}
int nas_vfs_mount_view_alias_immutable_subtree(struct nas_vfs_mount_view *view,
                const struct nas_vfs_path *source,const struct nas_vfs_path *target,
                const struct nas_vfs_mount *receipt,uint64_t *id) {
    return alias_readonly(view,source,target,receipt,id,ALIAS_IMMUTABLE_SUBTREE);
}
int nas_vfs_mount_view_alias_mutable_readonly_subtree(struct nas_vfs_mount_view *view,
                const struct nas_vfs_path *source,const struct nas_vfs_path *target,
                const struct nas_vfs_mount *receipt,uint64_t *id) {
    return alias_readonly(view,source,target,receipt,id,ALIAS_MUTABLE_SUBTREE);
}


/* Unmount by registration token, never by a mutable descriptor's path.
 * A stable internal slot is reclaimed only when all owned File references
 * and children are gone; other slots never move. */
static int unregister_mount_slot(unsigned at) {
    const struct mount_slot *owner_slot=mount_slot_at(at);
    /* Future shared attachments retain their exact provider independently
     * of dentry, local File and mount-child refs. No storage may disappear
     * just because the source name no longer has open files. */
    for(unsigned i=0;i<mount_slots;i++) {
        const struct mount_slot *other=mount_slot_at(i);
        if(other->used && other->backing.slot==owner_slot &&
           other->backing.generation==owner_slot->device_id)return -EBUSY;
    }
    if(mount_slot_at(at)->superblock.permanent || mount_slot_at(at)->open_refs ||
       mount_slot_at(at)->child_refs || mount_slot_at(at)->view_refs ||
       mount_slot_at(at)->private_writers) {
#ifdef NAS_ENABLE_M191_ALPINE_ROOT
        /* The final Alpine PID1 shutdown must never hide a live File/cwd
         * mount pin behind one generic lwext4 error. These are counted VFS
         * references, not an inferred error from a guest-side timeout. */
        extern void nas_print(const char *);
        extern void nas_dec(uint64_t);
        nas_print("[M191 MOUNT BUSY] ");nas_print(mount_slot_at(at)->path);
        nas_print(" open_refs=");nas_dec(mount_slot_at(at)->open_refs);
        nas_print(" child_refs=");nas_dec(mount_slot_at(at)->child_refs);
        nas_print(" view_refs=");nas_dec(mount_slot_at(at)->view_refs);
        nas_print(" permanent=");nas_dec(mount_slot_at(at)->superblock.permanent);
        nas_print("\n");
#endif
        return -EBUSY;
    }
    /* The counted attachment graph already owns child_refs. Every nested
     * child has a pinned parent Path; scanning string prefixes would
     * incorrectly define topology from spelling instead of ownership.
     * Rootless bootstrap children are attached to their live parent
     * mount, or are independently rooted with no structural parent. */
    unsigned parent_at=mount_slots;
    const struct nas_fs_node *owner=mount_parent_inode(mount_slot_at(at));
    const struct nas_fs_node *covered=mount_covered_inode(mount_slot_at(at));
    if(owner) {
        for(unsigned i=0;i<mount_slots;i++)
            if(mount_slot_at(i)->used &&
               &mount_slot_at(i)->superblock==owner->mount) {
                parent_at=i;break;
            }
        if(parent_at==mount_slots ||
           !mount_slot_at(parent_at)->child_refs ||
           !inode_lease(owner) ||
           (covered && !inode_lease(covered)))return -EIO;
    }
    /* Drop covered before parent: a covered Dentry can own its parent.
     * Both are real Path owners; do not release an extra inode pin. */
    nas_inotify_erase_mount(&mount_slot_at(at)->superblock,
                           mount_slot_at(at)->device_id);
    if(mount_slot_at(at)->covered_path.dentry &&
       nas_vfs_path_put(&mount_slot_at(at)->covered_path))return -EIO;
    if(mount_slot_at(at)->parent_path.dentry &&
       nas_vfs_path_put(&mount_slot_at(at)->parent_path))return -EIO;
    if(mount_slot_at(at)->alias_source.dentry &&
       nas_vfs_path_put(&mount_slot_at(at)->alias_source))return -EIO;
    if(parent_at!=mount_slots)--mount_slot_at(parent_at)->child_refs;
    (*mount_slot_at(at))=(struct mount_slot){0};
    return 0;
}
int nas_vfs_unregister_mount(const struct nas_vfs_mount *registration) {
    if(!registration)return -EINVAL;
    ensure_defaults();
    for(unsigned i=0;i<mount_slots;i++) {
        const struct mount_slot *s=mount_slot_at(i);
        if(s->used && !s->private_attachment && s->registration==registration)
            return unregister_mount_slot(i);
    }
    return -ENOENT;
}
int nas_vfs_mount_view_unregister_private(struct nas_vfs_mount_view *view,
                 const struct nas_vfs_mount *registration,uint64_t id) {
    if(!view || !registration || !id)return -EINVAL;
    unsigned member=0;
    for(;member<view->count;member++) {
        const struct mount_view_member *m=&view->members[member];
        struct mount_slot *slot=m->slot;
        if(!slot->private_attachment || slot->registration!=registration ||
           m->incarnation!=id || slot->device_id!=id)continue;
        if(slot->open_refs || slot->child_refs || slot->private_writers)return -EBUSY;
        /* Even a disconnected receipt still owns real underlay anchors;
         * dropping the last pin may perform durable provider orphan I/O. */
        const struct nas_fs_node *cover=mount_covered_inode(slot);
        if(!cover)return -ESTALE;
        if(!private_underlay_worker_available(cover->mount))return -EBUSY;
        if(slot->view_refs!=1)return -ESTALE;
        unsigned at=0;
        for(;at<mount_slots && mount_slot_at(at)!=slot;at++) {}
        if(at==mount_slots)return -ESTALE;
        /* Do not release/destroy the provider until the exact slot's
         * real inode and child references are absent. The receipt holds
         * the view through the transaction. */
        slot->view_refs=0;
        int rc=unregister_mount_slot(at);
        if(rc) {
            slot->view_refs=1;
            return rc;
        }
        --view->count;
        for(unsigned i=member;i<view->count;i++)view->members[i]=view->members[i+1];
        view->members[view->count]=(struct mount_view_member){0};
        nas_vfs_mount_view_put(view);
        return 0;
    }
    return -ENOENT;
}
int nas_vfs_node_pin(const struct nas_fs_node *node) {
    if(!node || !node->filesystem || !node->mount ||
       (!node->ino && !node->inode))return -EINVAL;
    int status=vfs_node_status(node);
    if(status)return status;
    struct mount_slot *slot=node_attachment_slot(node);
    const struct inode_backing_identity backing=node_backing(node);
    if(!slot || !backing.slot)return -ESTALE;
    if(slot->open_refs==UINT32_MAX)return -EMFILE;
    struct inode_size_lease *lease=inode_lease(node);
    if(lease) {
        if(lease_conflicts(lease,node))return -ESTALE;
        if(lease->refs==UINT32_MAX)return -EMFILE;
    } else {
        lease=free_inode_lease_slot();
        if(!lease)return -ENOMEM;
        if(node->filesystem->first_inode_pin) {
            const struct nas_fs_node provider=node_on_backing(node,backing);
            int acquired=node->filesystem->first_inode_pin(&provider);
            if(acquired)return acquired;
        }
        *lease=(struct inode_size_lease){
            .backing=backing,.ino=node->ino,
            .backend_inode=node->inode,.size=node->size
        };
    }
    struct inode_attachment_hold *hold=reserve_attachment_hold(lease,slot);
    if(!hold)return -ENOMEM;
    ++hold->pins;
    ++lease->refs;
    ++slot->open_refs;
    return 0;
}
int nas_vfs_node_unpin(const struct nas_fs_node *node) {
    if(!node || !node->mount || !node->filesystem)return -EINVAL;
    ensure_defaults();
    struct mount_slot *slot=node_attachment_slot(node);
    if(!slot) {
        for(unsigned i=0;i<mount_slots;i++)
            if(mount_slot_at(i)->used && &mount_slot_at(i)->superblock==node->mount)
                return -ESTALE;
        return -ENODEV;
    }
    if(node->filesystem!=slot->superblock.type || !slot->open_refs)return -EINVAL;
    struct inode_size_lease *lease=inode_lease(node);
    if(!lease || !lease->refs)return -EINVAL;
    if(lease_conflicts(lease,node))return -ESTALE;
    struct inode_attachment_hold *hold=attachment_hold(lease,slot);
    if(!hold || hold->pins<=hold->writers)return -EINVAL;
    --slot->open_refs;
    if(!--hold->pins)release_attachment_hold(lease,hold);
    if(!--lease->refs) {
        for(unsigned n=0;n<NAS_VFS_FLOCK_LIMIT;n++)
            if(flock_matches_node(&vfs_flocks[n],lease))
                vfs_flocks[n]=(struct vfs_flock_entry){0};
        /* Publish last backing release before provider orphan cleanup. */
        const struct nas_fs_node provider=node_on_backing(node,lease->backing);
        *lease=(struct inode_size_lease){0};
        if(node->filesystem->last_inode_unpin)
            node->filesystem->last_inode_unpin(&provider);
    }
    return 0;
}

/* Stable storage device number. Aliases report the backing generation;
 * callers needing a namespace attachment must use their Path mount ID. */
uint64_t nas_vfs_node_device(const struct nas_fs_node *node) {
    if(!node || !node->mount)return 0;
    ensure_defaults();
    return node_backing(node).generation;
}
