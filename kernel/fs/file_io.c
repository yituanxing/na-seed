/* Common descriptor data-plane and kernel-buffer MAP_PRIVATE reads. */
#include <stdint.h>
#include <stdbool.h>
#include <limine.h>
#include "../errno.h"
#include "../task.h"
#ifdef NAS_EXPERIMENT_READY_STREAM_LATENCY
#include "../task/wait.h"
#endif
#include "../fd.h"
#include "../bootfs.h"
#include "../tmpfs.h"
#include "../lib/string.h"
#include "../mm/usercopy.h"
#include "../mm/heap.h"
#include "../drivers/tty.h"
#include "../drivers/display/display.h"
#ifdef NAS_ENABLE_VIRTIO_GPU
#include "drm_chrdev.h"
#endif
#include "../arch/arch.h"
#include "../arch/mmu.h"
#include "../arch/linux_fcntl_abi.h"
#include "../syscall/ops.h"
#include "io.h"
#include "file_ops.h"
#include "syscall.h"
#include "vfs.h"
#include "packet_socket.h"
#define TASK (*nas_current_task)
/* Linux MAX_RW_COUNT: apply one transfer ceiling consistently to scalar
 * and vector read/write, pread/pwrite, independent of filesystem kind. */
#define NAS_MAX_RW_COUNT 0x7ffff000ULL
/* A signalfd's pending queue belongs to the reader's Task; all other
 * providers remain open-description owned. Scheduler probes are explicitly
 * passed the blocked Task, never made against another current Task. */
uint16_t nas_fs_poll_description_task(unsigned slot,uint16_t events,
                                     const struct nas_task *task) {
    if(!nas_file_slot_live(slot))
        return 0;
    const struct nas_file_ops *ops=nas_open_files[slot].ops;
    if(ops && ops->poll_description_task)
        return ops->poll_description_task(slot,events,task);
    return ops && ops->poll_description ?
           ops->poll_description(slot,events) : 0;
}
uint16_t nas_fs_poll_description(unsigned slot,uint16_t events) {
    return nas_fs_poll_description_task(slot,events,nas_current_task);
}

/* Same open-file-description source for read(), exec and file mmap.
 * Do not expose kernel pointer paths or share mutable file offsets. */
int nas_fs_mmap_device_pin(uint64_t fd,bool writable,uint64_t offset,
                           struct nas_vm_device **out) {
    if(!out)return -EINVAL;
    *out=NULL;
    if(fd>=NAS_FD_LIMIT || TASK.fds->entries[fd].kind==FD_CLOSED)
        return -EBADF;
    unsigned slot=TASK.fds->entries[fd].slot;
    if(!nas_file_slot_live(slot))
        return -EBADF;
    if(TASK.fds->entries[fd].kind==FD_SOCKET &&
       nas_packet_socket_is_slot(slot)) {
        const struct nas_open_file *opened=&nas_open_files[slot];
        if((opened->status_flags&3ULL)!=2ULL)return -EACCES;
        int rc=nas_packet_socket_mmap_pin(slot,out);
        return rc ? rc : 1;
    }
#ifdef NAS_ENABLE_VIRTIO_GPU
    if(TASK.fds->entries[fd].kind==FD_DRM) {
        const struct nas_open_file *opened=&nas_open_files[slot];
        if(opened->status_flags&NAS_LINUX_O_PATH)return -EBADF;
        const unsigned access=(unsigned)(opened->status_flags&3ULL);
        if(access==1U || access==3U || (writable && access!=2U))
            return -EACCES;
        int rc=nas_drm_chrdev_mmap_pin(slot,offset,out);
        return rc ? rc : 1;
    }
#else
    (void)offset;
#endif
    if(TASK.fds->entries[fd].kind!=FD_FRAMEBUFFER)return 0;
    const struct nas_open_file *opened=&nas_open_files[slot];
    if(opened->status_flags&NAS_LINUX_O_PATH)return -EBADF;
    const unsigned access=(unsigned)(opened->status_flags&3ULL);
    if(access==1U || access==3U || (writable && access!=2U))
        return -EACCES;
    int rc=nas_display_mmap_pin(out);
    return rc ? rc : 1;
}
int nas_fs_mmap_immutable_readonly(uint64_t fd) {
    if(fd>=NAS_FD_LIMIT || TASK.fds->entries[fd].kind==FD_CLOSED)
        return -EBADF;
    unsigned slot=TASK.fds->entries[fd].slot;
    if(!nas_file_slot_live(slot))
        return -EBADF;
    const struct nas_open_file *opened=&nas_open_files[slot];
    if(opened->status_flags & NAS_LINUX_O_PATH)return -EBADF;
    if((opened->status_flags & 3ULL)==1ULL)return -EACCES;
    if(opened->vnode_pinned) {
        const struct nas_fs_node *node=&opened->vnode;
        if(node->is_dir || !node->filesystem || !node->filesystem->read_at)
            return -ENODEV;
        /* A read-only procfs generator is NOT immutable; neither is a
         * read-only mount of a potentially writable filesystem. */
        return node->filesystem->read_only &&
               node->filesystem->immutable_file_data ? 1 : 0;
    }
    /* Legacy direct Limine modules are permanently resident boot data. */
    if(TASK.fds->entries[fd].kind==FD_BOOTFS && opened->boot_file &&
       opened->boot_file->address)
        return 1;
    return 0;
}
/* One mapped File identity, separately owned from its creating descriptor.
 * The VFS inode/mount lease survives FD close, rename and final unlink;
 * VMA splits/fork share the counted object rather than taking unrelated
 * pathname snapshots. No per-provider inode fields escape this adapter. */
struct nas_mapped_file {
    uint32_t refs;
    bool write_allowed,private_writer;
    struct nas_fs_node node;
};
static int mmap_pin_node(const struct nas_fs_node *node,bool write_allowed,
                         struct nas_mapped_file **out) {
    struct nas_mapped_file *mapped=nas_heap_alloc(sizeof(*mapped));
    if(!mapped)return -ENOMEM;
    int rc=nas_vfs_node_pin(node);
    if(rc) {
        (void)nas_heap_free(mapped);
        return rc;
    }
    bool private_writer=false;
    /* PROT_READ MAP_SHARED from a writable File may later mprotect WRITE.
     * Retain its write eligibility even across descriptor close/fork/split.
     * A private snapshot is never a backing attachment writer. */
    if(write_allowed)rc=nas_vfs_private_writer_get(node,&private_writer);
    if(rc) {
        if(nas_vfs_node_unpin(node))__builtin_trap();
        (void)nas_heap_free(mapped);
        return rc;
    }
    *mapped=(struct nas_mapped_file){.refs=1,
                .write_allowed=write_allowed,.private_writer=private_writer,.node=*node};
    *out=mapped;
    return 0;
}
static int mmap_pin_file(uint64_t fd,bool shared,bool writable,
                         struct nas_mapped_file **out) {
    if(!out)return -EINVAL;
    *out=NULL;
    if(fd>=NAS_FD_LIMIT || TASK.fds->entries[fd].kind==FD_CLOSED)
        return -EBADF;
    unsigned slot=TASK.fds->entries[fd].slot;
    if(!nas_file_slot_live(slot))
        return -EBADF;
    const struct nas_open_file *opened=&nas_open_files[slot];
    if(opened->status_flags & NAS_LINUX_O_PATH)return -EBADF;
    const unsigned access=(unsigned)(opened->status_flags&3ULL);
    /* Linux requires a readable descriptor for every file mmap, and an
     * O_RDWR descriptor for writable MAP_SHARED, even if the original
     * PROT_READ mapping requests write permission only via mprotect later. */
    if(access==1U || access==3U)return -EACCES;
    if(writable && access!=2U)return -EACCES;
    if(!opened->vnode_pinned)return -ENODEV;
    const struct nas_fs_node *node=&opened->vnode;
    if(node->is_dir || (node->mode&0170000U)!=0100000U ||
       !node->filesystem || !node->filesystem->read_at)
        return -ENODEV;
    /* Without a coherent page cache a mutable filesystem (e.g. ext4)
     * cannot implement MAP_SHARED; a private snapshot is NOT equivalent.
     * Linux mmap(2) reports ENODEV for unsupported filesystem mappings,
     * allowing original callers such as libdeflate-gzip to fall back to
     * read().  ENOSYS incorrectly claims that mmap itself is absent. */
    if(shared && !node->filesystem->acquire_shared_page)return -ENODEV;
    /* Read-only shared files may have a coherent read cache without a
     * writable dirty/writeback path. Reject unsupported writable MAP_SHARED
     * at mmap time, rather than SIGBUS on the first userspace store. */
    if(shared && writable && !node->filesystem->touch_shared)return -ENODEV;
    if(writable && !nas_vfs_can_write(node))return -EACCES;
    return mmap_pin_node(node,shared && access==2U &&
                         node->filesystem->touch_shared,out);
}
int nas_fs_mmap_pin(uint64_t fd,bool writable,struct nas_mapped_file **out) {
    return mmap_pin_file(fd,true,writable,out);
}
/* Private mappings pin the original inode and need only read_at, not a
 * coherent shared-page provider. */
int nas_fs_mmap_pin_private(uint64_t fd,struct nas_mapped_file **out) {
    return mmap_pin_file(fd,false,false,out);
}
int64_t nas_fs_mmap_read_private(struct nas_mapped_file *file,
                                    uint64_t offset,uint8_t *dst,uint64_t len) {
    if(!file || !file->refs || !file->node.filesystem ||
       !file->node.filesystem->read_at ||
       (!dst && len))return -EINVAL;
    return nas_vfs_read_at(&file->node,offset,dst,len);
}
bool nas_fs_mmap_get(struct nas_mapped_file *file) {
    if(!file || !file->refs || file->refs==UINT32_MAX)return false;
    ++file->refs;
    return true;
}
void nas_fs_mmap_put(struct nas_mapped_file *file) {
    if(!file || !file->refs)__builtin_trap();
    if(--file->refs)return;
    if(file->private_writer && nas_vfs_private_writer_put(&file->node))__builtin_trap();
    if(nas_vfs_node_unpin(&file->node))__builtin_trap();
    if(!nas_heap_free(file))__builtin_trap();
}
bool nas_fs_mmap_writable(const struct nas_mapped_file *file) {
    return file && file->refs && file->write_allowed &&
           file->node.filesystem && file->node.filesystem->touch_shared &&
           nas_vfs_can_write(&file->node);
}
int nas_fs_mmap_page(struct nas_mapped_file *file,uint64_t offset,
                     uint64_t *pa_owned) {
    if(!pa_owned)return -EINVAL;
    *pa_owned=0;
    if(!file || !file->refs)return -EINVAL;
    return nas_vfs_acquire_shared_page(&file->node,offset,pa_owned);
}
int nas_fs_mmap_page_resident(struct nas_mapped_file *file,uint64_t offset) {
    if(!file || !file->refs)return -EINVAL;
    return nas_vfs_shared_page_resident(&file->node,offset);
}
int nas_fs_mmap_dirty(struct nas_mapped_file *file) {
    if(!file || !file->refs)return -EINVAL;
    if(!nas_fs_mmap_writable(file))return -EACCES;
    return nas_vfs_touch_shared(&file->node);
}
int nas_fs_mmap_sync(struct nas_mapped_file *file,bool rearm) {
    if(!file || !file->refs)return -EINVAL;
    return rearm ? nas_vfs_sync_user(&file->node) :
                   nas_vfs_sync(&file->node);
}
bool nas_fs_mmap_matches(struct nas_mapped_file *file,
                         const struct nas_fs_node *node) {
    if(!file || !file->refs || !node)return false;
    const struct nas_fs_node *mine=&file->node;
    return nas_vfs_nodes_same_backing_inode(mine,node);
}
int64_t nas_fs_mmap_read(uint64_t fd, uint64_t offset,
                        uint8_t *buffer, uint64_t length) {
    if (fd >= NAS_FD_LIMIT || TASK.fds->entries[fd].kind == FD_CLOSED)
        return -EBADF;
    unsigned slot = TASK.fds->entries[fd].slot;
    if (!nas_file_slot_live(slot))
        return -EBADF;
    if(nas_open_files[slot].status_flags & NAS_LINUX_O_PATH)return -EBADF;
    if ((nas_open_files[slot].status_flags & 3ULL) == 1ULL)
        return -EACCES;
    const struct nas_open_file *opened=&nas_open_files[slot];
    if(opened->vnode_pinned) {
        const struct nas_fs_node *node=&opened->vnode;
        if(node->is_dir || !node->filesystem || !node->filesystem->read_at)
            return -ENODEV;
        if(!buffer && length)return -EFAULT;
        return nas_vfs_read_at(node,offset,buffer,length);
    }
    /* Legacy non-VFS Limine module FD only; migrated mounted providers
     * never branch by backend in the kernel-buffer data path. */
    if(TASK.fds->entries[fd].kind!=FD_BOOTFS)return -ENODEV;
    const struct limine_file *file=opened->boot_file;
    if(!file || !file->address)return -EBADF;
    if(offset>=file->size)return 0;
    if(length>file->size-offset)length=file->size-offset;
    if(!buffer && length)return -EFAULT;
    if(length)memcpy(buffer,(const uint8_t *)file->address+offset,(size_t)length);
    return (int64_t)length;
}

static uint64_t io_slot_write(unsigned slot, uint64_t address, uint64_t length) {
    if(!nas_file_slot_live(slot))
        return (uint64_t)-EBADF;
    /* O_PATH is never a writable description, irrespective of O_ACCMODE.
     * A combined mask would accidentally accept it as a write permission. */
    if((nas_open_files[slot].status_flags & NAS_LINUX_O_PATH) ||
       (nas_open_files[slot].status_flags & 3ULL)==0ULL)
        return (uint64_t)-EBADF;
    /* The VFS access_ok check precedes provider dispatch, even for a
     * non-copying sink, zero-length write or provider-rejected request.
     * This checks the address RANGE, not whether its pages are mapped. */
    if(address>=USER_LIMIT || length>USER_LIMIT-address)
        return (uint64_t)-EFAULT;
    /* Linux bounds one regular write to MAX_RW_COUNT (INT_MAX rounded down
     * to the page size), not a kernel-private 1-MiB limit. GNU binutils
     * legitimately calls writev() with a single multi-megabyte iovec.
     * The file/device ops still copy in bounded chunks and may short-write. */
    if(length>NAS_MAX_RW_COUNT)length=NAS_MAX_RW_COUNT;
    const struct nas_file_ops *ops=nas_open_files[slot].ops;
    if(!ops || !ops->write)return (uint64_t)-EBADF;
    /* A zero-length datagram is an actual queued message on Linux, unlike
     * an empty regular-file/stream write. The provider explicitly opts in;
     * its own queue admission and File-owned blocking/retry policy apply.
     * No userspace bytes are dereferenced for a zero-length record. */
    if(!length && ops->write_empty_record) {
        uint64_t result=ops->write(slot,NULL,0);
        return (int64_t)result<0 ? result : result==0 ? 0 : (uint64_t)-EIO;
    }
    /* The provider authorizes the ORIGINAL logical request before any
     * usercopy/chunking. For pipes, <= PIPE_BUF must fit as one unit. */
    uint64_t budget=ops->write_plan ? ops->write_plan(slot,length) : length;
    if((int64_t)budget<0)return budget;
    if(budget>length)return (uint64_t)-EIO;
    if(!budget)return 0;
    if(ops->write_ignores_source) {
        /* /dev/null and /dev/zero are sinks: no userspace byte is read.
         * Absent pages within a valid user range do not imply EFAULT. */
        uint64_t discarded=ops->write(slot,0,budget);
        if((int64_t)discarded<0)return discarded;
        if(discarded>budget)return (uint64_t)-EIO;
        return discarded;
    }
    /* Only the provider-authorized byte count is DEREFERENCED; an eventfd
     * rejected write never copies or consumes the user's source bytes. */
    if(ops->atomic_write_limit && length<=ops->atomic_write_limit &&
       !nas_user_prepare_read(address,budget))
        return (uint64_t)-EFAULT;
    uint8_t buffer[1024];
    uint64_t done=0;
    while(done<budget) {
        uint64_t n=budget-done;
        uint64_t room=4096ULL-((address+done)&4095ULL);
        if(n>sizeof(buffer))n=sizeof(buffer);
        /* Tiny indivisible providers (eventfd: eight bytes) must receive
         * one complete kernel buffer even across a user page boundary. */
        if(n>room && budget>8)n=room;
        if(!nas_user_read_bytes(address+done,buffer,n))
            return done ? done : (uint64_t)-EFAULT;
        uint64_t written=ops->write(slot,buffer,n);
        if((int64_t)written<0)return done ? done : written;
        if(written>n)return done ? done : (uint64_t)-EIO;
        done+=written;
        if(written<n)break;
    }
    return done;
}
static uint64_t io_slot_read_mode(unsigned slot, uint64_t address,
                                  uint64_t length,bool peek) {
    if(!nas_file_slot_live(slot))
        return (uint64_t)-EBADF;
    if((nas_open_files[slot].status_flags&NAS_LINUX_O_PATH) ||
       (nas_open_files[slot].status_flags&3ULL)==1)
        return (uint64_t)-EBADF;
    /* Even an EOF read must reject an out-of-range pointer. A merely
     * unmapped pointer is allowed when the provider returns zero bytes. */
    if(address>=USER_LIMIT || length>USER_LIMIT-address)
        return (uint64_t)-EFAULT;
    if(length>NAS_MAX_RW_COUNT)length=NAS_MAX_RW_COUNT;
    const struct nas_file_ops *ops=nas_open_files[slot].ops;
    if(!ops || !ops->read || (peek && !ops->peek))
        return (uint64_t)-EBADF;
    uint64_t budget=ops->read_plan ? ops->read_plan(slot,length) : length;
    if((int64_t)budget<0)return budget;
    if(budget>length)return (uint64_t)-EIO;
    if(!budget) {
        /* A planned zero-byte EOF can be an input token (PTY canonical
         * terminal). It still needs a zero-length provider commit. */
        if(length && !peek && ops->read_finalize_zero) {
            uint8_t dummy=0;
            uint64_t rc=ops->read(slot,&dummy,0);
            if((int64_t)rc<0)return rc;
            if(rc)return (uint64_t)-EIO;
        }
        return 0;
    }
    uint8_t buffer[1024];
    uint64_t done=0;
    while(done<budget) {
        uint64_t n=budget-done;
        uint64_t room=4096ULL-((address+done)&4095ULL);
        if(n>sizeof(buffer))n=sizeof(buffer);
        if(ops->read_record_bytes) {
            /* Linux evdev returns whole input_event records even when the
             * destination straddles two COW/lazy user pages. Usercopy can
             * validate and copy across pages; a device must not receive
             * an artificial 1..23-byte read at a page boundary. */
            uint64_t unit=ops->read_record_bytes;
            if(unit>sizeof(buffer))return done ? done:(uint64_t)-EIO;
            n-=n%unit;
        } else if(n>room && budget>8 && !ops->read_variable_records)n=room;
        /* In particular, a consuming Pipe/PTY/TTY/Eventfd provider must
         * not discard data or advance its cursor before this succeeds. */
        if(!ops->read_commit_before_copyout &&
           !nas_user_prepare_write(address+done,n))
            return done ? done : (uint64_t)-EFAULT;
        uint64_t got=peek ? ops->peek(slot,buffer,n,done) :
                            ops->read(slot,buffer,n);
        if((int64_t)got<0)return done ? done : got;
        if(got>n)return done ? done : (uint64_t)-EIO;
        if(!got)break;
        if(!nas_user_write_bytes(address+done,buffer,got))
            return done ? done : (uint64_t)-EFAULT;
        done+=got;
        if(got<n)break;
    }
    return done;
}
static uint64_t io_slot_read(unsigned slot,uint64_t address,uint64_t length) {
    return io_slot_read_mode(slot,address,length,false);
}
uint64_t nas_fs_fd_write(uint64_t fd, uint64_t address, uint64_t length) {
    if(fd>=NAS_FD_LIMIT || TASK.fds->entries[fd].kind==FD_CLOSED)
        return (uint64_t)-EBADF;
    return io_slot_write(TASK.fds->entries[fd].slot,address,length);
}
uint64_t nas_fs_fd_read(uint64_t fd, uint64_t address, uint64_t length) {
    if(fd>=NAS_FD_LIMIT || TASK.fds->entries[fd].kind==FD_CLOSED)
        return (uint64_t)-EBADF;
    return io_slot_read(TASK.fds->entries[fd].slot,address,length);
}
/* Connected native socket MSG_PEEK shares FileOps admission, usercopy and
 * wake policy with read(), but never advances the provider RX cursor. */
uint64_t nas_fs_fd_peek(uint64_t fd,uint64_t address,uint64_t length) {
    if(fd>=NAS_FD_LIMIT || TASK.fds->entries[fd].kind==FD_CLOSED)
        return (uint64_t)-EBADF;
    return io_slot_read_mode(TASK.fds->entries[fd].slot,address,length,true);
}
/* Linux positioned I/O uses regular VFS read_at/write_at or an explicitly
 * provided seekable-character-device FileOp. Pipes, sockets and nonseekable
 * devices still fail with ESPIPE. Neither path changes the dup/fork-shared
 * open-file position; device callbacks receive only kernel-owned buffers. */
static uint64_t positioned_io(uint64_t fd,uint64_t address,uint64_t count,
                              uint64_t offset,bool writing) {
    const struct nas_fd_entry *entry=nas_task_fd_entry(nas_current_task,fd);
    if(!entry)return (uint64_t)-EBADF;
    unsigned slot=entry->slot;
    struct nas_open_file *opened=&nas_open_files[slot];
    if((opened->status_flags&NAS_LINUX_O_PATH) ||
       (opened->status_flags&3ULL)==(writing ? 0ULL : 1ULL))
        return (uint64_t)-EBADF;
    const bool regular_vfs=opened->vnode_pinned &&
        (opened->vnode.mode&0170000U)!=0020000U;
    if(regular_vfs) {
        if(opened->vnode.is_dir)return (uint64_t)-EISDIR;
        if(!opened->vnode.filesystem ||
           (writing ? !opened->vnode.filesystem->write_at :
                      !opened->vnode.filesystem->read_at))return (uint64_t)-ESPIPE;
    } else if((!opened->ops ||
               (writing ? !opened->ops->write_at : !opened->ops->read_at)) &&
              (writing || entry->kind!=FD_BOOTFS))return (uint64_t)-ESPIPE;
    if(offset>INT64_MAX)return (uint64_t)-EINVAL;
    if(count>NAS_MAX_RW_COUNT)count=NAS_MAX_RW_COUNT;
    if(count>INT64_MAX-offset)return (uint64_t)-EINVAL;
    if(count && (address>=USER_LIMIT || count>USER_LIMIT-address))
        return (uint64_t)-EFAULT;
    if(writing && regular_vfs) {
        if(!nas_vfs_can_write(&opened->vnode))return (uint64_t)-EROFS;
        /* Linux pwrite on O_APPEND uses the live inode size, never f_pos. */
        if(opened->status_flags&0x400ULL)offset=nas_vfs_node_size(&opened->vnode);
        if(offset>INT64_MAX || count>INT64_MAX-offset)return (uint64_t)-EFBIG;
    }
    uint8_t buffer[1024];
    uint64_t done=0;
    while(done<count) {
        uint64_t n=count-done;
        if(n>sizeof(buffer))n=sizeof(buffer);
        int64_t transferred;
        if(writing) {
            if(!nas_user_read_bytes(address+done,buffer,n))
                return done ? done : (uint64_t)-EFAULT;
            transferred=regular_vfs ?
                nas_vfs_write_at(&opened->vnode,offset+done,buffer,n) :
                (int64_t)opened->ops->write_at(slot,offset+done,buffer,n);
        } else {
            transferred=(!regular_vfs && opened->ops && opened->ops->read_at) ?
                (int64_t)opened->ops->read_at(slot,offset+done,buffer,n) :
                nas_fs_mmap_read(fd,offset+done,buffer,n);
        }
        if(transferred<0)return done ? done : (uint64_t)transferred;
        if((uint64_t)transferred>n)return done ? done : (uint64_t)-EIO;
        if(!transferred)break;
        if(!writing && !nas_user_write_bytes(address+done,buffer,(uint64_t)transferred))
            return done ? done : (uint64_t)-EFAULT;
        done+=(uint64_t)transferred;
        if(writing && regular_vfs && offset+done>opened->vnode.size)
            opened->vnode.size=offset+done;
        if((uint64_t)transferred<n)break;
    }
    return done;
}
uint64_t nas_fs_fd_pread(uint64_t fd,uint64_t address,uint64_t count,
                         uint64_t offset) {
    return positioned_io(fd,address,count,offset,false);
}
uint64_t nas_fs_fd_pwrite(uint64_t fd,uint64_t address,uint64_t count,
                          uint64_t offset) {
    return positioned_io(fd,address,count,offset,true);
}
/* LP64 Linux iovec data plane. Every iovec is imported once into heap-owned
 * kernel memory BEFORE any provider can consume data or change File offsets.
 * 1024 entries occupy 16 KiB, so never place the array on a kernel stack. */
#define NAS_IOV_MAX 1024ULL
struct nas_io_cursor { uint64_t index,offset; };
struct nas_io_request {
    struct nas_io_vector *vectors;
    uint64_t count,total;
    unsigned slot;
    const struct nas_file_ops *ops;
};
struct nas_pending_io {
    struct nas_io_request request;
    uint64_t op,scalar_address,scalar_length;
    bool nonblocking;
};
#if defined(NAS_DIAG_VOID_XFWM_WAIT) || defined(NAS_DIAG_ALPINE_XFWM_WAIT)
unsigned nas_fs_diag_io_slot(const struct nas_pending_io *pending) {
    return pending ? pending->request.slot : NAS_OPEN_FILE_LIMIT;
}
#endif
/* Capture the process-local descriptor mapping once. A pending syscall
 * subsequently holds the shared File by slot, regardless of dup2/close. */
static int io_resolve_fd(uint64_t fd,unsigned *slot) {
    const struct nas_fd_entry *entry=nas_task_fd_entry(nas_current_task,fd);
    if(!entry)return -EBADF;
    *slot=entry->slot;
    return 0;
}
static void io_request_release(struct nas_io_request *req) {
    if(req->vectors)(void)nas_heap_free(req->vectors);
    req->vectors=0;
}
static int io_request_import_slot(unsigned slot,uint64_t user_iov,uint64_t count,
                                  bool writing,bool require_scalar_ops,
                                  struct nas_io_request *req) {
    *req=(struct nas_io_request){0};
    /* Linux looks up and checks the File before importing user iovecs,
     * including an empty iovec array. This also prevents zero-byte writev
     * from silently succeeding on an O_RDONLY/open(O_PATH) descriptor. */
    if(!nas_file_slot_live(slot))
        return -EBADF;
    uint64_t flags=nas_open_files[slot].status_flags;
    if((flags&NAS_LINUX_O_PATH) ||
       (writing ? (flags&3ULL)==0 : (flags&3ULL)==1))
        return -EBADF;
    const struct nas_file_ops *ops=nas_open_files[slot].ops;
    if(!ops || (require_scalar_ops &&
       (writing ? !ops->write : !ops->read)))return -EBADF;
    if(count>NAS_IOV_MAX)return -EINVAL;
    if(count && (user_iov>=USER_LIMIT ||
                 count>(USER_LIMIT-user_iov)/16ULL))return -EFAULT;
    struct nas_io_vector *vectors=0;
    if(count) {
        vectors=nas_heap_alloc((size_t)count*sizeof(*vectors));
        if(!vectors)return -ENOMEM;
    }
    /* Linux validates each signed iov_len while copying the complete
     * metadata array, before it checks any individual data range. */
    for(uint64_t i=0;i<count;i++) {
        uint64_t address,length;
        if(!nas_user_read_u64(user_iov+i*16,&address) ||
           !nas_user_read_u64(user_iov+i*16+8,&length)) {
            (void)nas_heap_free(vectors);
            return -EFAULT;
        }
        if(length>INT64_MAX) {
            (void)nas_heap_free(vectors);
            return -EINVAL;
        }
        vectors[i]=(struct nas_io_vector){address,length};
    }
    uint64_t total=0;
    for(uint64_t i=0;i<count;i++) {
        uint64_t address=vectors[i].address;
        uint64_t length=vectors[i].length;
        /* Linux's single-iovec ITER_UBUF fast path caps length BEFORE
         * access_ok; multi-iovec import checks each ORIGINAL data range,
         * including segments beyond the eventual MAX_RW_COUNT ceiling. */
        uint64_t checked=length;
        if(count==1 && checked>NAS_MAX_RW_COUNT)checked=NAS_MAX_RW_COUNT;
        if(address>=USER_LIMIT || checked>USER_LIMIT-address) {
            (void)nas_heap_free(vectors);
            return -EFAULT;
        }
        if(count==1)vectors[i].length=checked;
        uint64_t remaining=NAS_MAX_RW_COUNT-total;
        total+=length<remaining ? length:remaining;
    }
    *req=(struct nas_io_request){vectors,count,total,slot,ops};
    return 0;
}
static int io_request_import(uint64_t fd,uint64_t user_iov,uint64_t count,
                             bool writing,struct nas_io_request *req) {
    unsigned slot;
    int rc=io_resolve_fd(fd,&slot);
    return rc ? rc : io_request_import_slot(slot,user_iov,count,writing,true,req);
}
/* Advance a cursor across empty iovecs and return its next user slice.
 * Callers hold a private cursor while preflighting to avoid changing the
 * committed transfer cursor before an operation is accepted. */
static bool io_next_slice(const struct nas_io_request *req,
                          struct nas_io_cursor *cursor,uint64_t maximum,
                          uint64_t *address,uint64_t *length) {
    while(cursor->index<req->count &&
          cursor->offset==req->vectors[cursor->index].length) {
        cursor->index++;
        cursor->offset=0;
    }
    if(cursor->index>=req->count)return false;
    const struct nas_io_vector *v=&req->vectors[cursor->index];
    uint64_t take=v->length-cursor->offset;
    if(take>maximum)take=maximum;
    *address=v->address+cursor->offset;
    *length=take;
    cursor->offset+=take;
    return true;
}
static bool io_prepare_vector(const struct nas_io_request *req,
                              struct nas_io_cursor cursor,uint64_t length,
                              bool writing) {
    while(length) {
        uint64_t address,take;
        if(!io_next_slice(req,&cursor,length,&address,&take))return false;
        if(writing ? !nas_user_prepare_read(address,take) :
                     !nas_user_prepare_write(address,take))return false;
        length-=take;
    }
    return true;
}
/* read_iter must retain Linux's partial copy-out semantics. If a later
 * destination iovec (or page) is unmapped, previously writable slices may
 * still be returned as a successful short read; never reject all admitted
 * bytes just because a later destination cannot be faulted in. In contrast,
 * eventfd's read_commit_before_copyout explicitly consumes before copyout. */
static uint64_t io_accessible_prefix(const struct nas_io_request *req,
                                     struct nas_io_cursor cursor,
                                     uint64_t requested,bool writing) {
    uint64_t ready=0;
    while(ready<requested) {
        uint64_t addr,n;
        if(!io_next_slice(req,&cursor,requested-ready,&addr,&n))break;
        /* A later bad source/destination page must not discard an earlier
         * valid iovec prefix. Keep the original page-granular semantics. */
        uint64_t offset=0;
        while(offset<n) {
            uint64_t take=n-offset;
            uint64_t room=4096ULL-((addr+offset)&4095ULL);
            if(take>room)take=room;
            if(writing ? !nas_user_prepare_read(addr+offset,take) :
                         !nas_user_prepare_write(addr+offset,take))
                return ready;
            ready+=take;
            offset+=take;
        }
    }
    return ready;
}
static uint64_t io_writable_prefix(const struct nas_io_request *req,
                                   struct nas_io_cursor cursor,
                                   uint64_t requested) {
    return io_accessible_prefix(req,cursor,requested,false);
}
static bool io_gather_vector(const struct nas_io_request *req,
                             struct nas_io_cursor *cursor,uint8_t *dst,
                             uint64_t length) {
    uint64_t done=0;
    while(done<length) {
        uint64_t address,take;
        if(!io_next_slice(req,cursor,length-done,&address,&take) ||
           !nas_user_read_bytes(address,dst+done,take))return false;
        done+=take;
    }
    return true;
}
static bool io_scatter_vector(const struct nas_io_request *req,
                              struct nas_io_cursor *cursor,const uint8_t *src,
                              uint64_t length,uint64_t *copied) {
    *copied=0;
    while(*copied<length) {
        uint64_t address,take;
        if(!io_next_slice(req,cursor,length-*copied,&address,&take) ||
           !nas_user_write_bytes(address,src+*copied,take))return false;
        *copied+=take;
    }
    return true;
}
/* M180 uses the original iovec validator, cursor and usercopy rules.
 * Metadata belongs to the blocked Task; ext4 receives only a kernel-owned
 * transfer buffer on the dedicated parkable Worker stack. */
/* A datagram owns its protocol read/write callback and must not be
 * rejected solely because scalar FileOps are intentionally absent. */
static int io_vectors_import(unsigned slot,uint64_t user_iov,uint64_t count,
                             bool writing,bool require_scalar,
                             struct nas_fs_io_vectors *out) {
    if(!out)return -EINVAL;
    *out=(struct nas_fs_io_vectors){0};
    struct nas_io_request req={0};
    int rc=io_request_import_slot(slot,user_iov,count,writing,
                                   require_scalar,&req);
    if(rc)return rc;
    *out=(struct nas_fs_io_vectors){req.vectors,req.count,req.total};
    return 0;
}
int nas_fs_io_vectors_import(unsigned slot,uint64_t user_iov,uint64_t count,
                             bool writing,struct nas_fs_io_vectors *out) {
    return io_vectors_import(slot,user_iov,count,writing,true,out);
}
int nas_fs_io_vectors_import_datagram(unsigned slot,uint64_t user_iov,
                                      uint64_t count,bool writing,
                                      struct nas_fs_io_vectors *out) {
    return io_vectors_import(slot,user_iov,count,writing,false,out);
}
static struct nas_io_request io_view(const struct nas_fs_io_vectors *vectors) {
    return (struct nas_io_request){.vectors=vectors->entries,
        .count=vectors->count,.total=vectors->total};
}
uint64_t nas_fs_io_vectors_accessible_prefix(
    const struct nas_fs_io_vectors *vectors,uint64_t requested,bool writing) {
    if(!vectors || requested>vectors->total)return 0;
    struct nas_io_request req=io_view(vectors);
    return io_accessible_prefix(&req,(struct nas_io_cursor){0},
                                requested,writing);
}
bool nas_fs_io_vectors_copyin(const struct nas_fs_io_vectors *vectors,
                               uint8_t *buffer,uint64_t length) {
    if(!vectors || length>vectors->total || (length && !buffer))return false;
    struct nas_io_request req=io_view(vectors);
    struct nas_io_cursor cursor={0};
    return io_gather_vector(&req,&cursor,buffer,length);
}
bool nas_fs_io_vectors_copyout(const struct nas_fs_io_vectors *vectors,
                               const uint8_t *buffer,uint64_t length,
                               uint64_t *copied) {
    if(!copied)return false;
    *copied=0;
    if(!vectors || length>vectors->total || (length && !buffer))return false;
    struct nas_io_request req=io_view(vectors);
    struct nas_io_cursor cursor={0};
    return io_scatter_vector(&req,&cursor,buffer,length,copied);
}
void nas_fs_io_vectors_release(struct nas_fs_io_vectors *vectors) {
    if(!vectors)return;
    if(vectors->entries)(void)nas_heap_free(vectors->entries);
    *vectors=(struct nas_fs_io_vectors){0};
}
static uint64_t io_aggregate_read(const struct nas_io_request *req) {
    uint64_t requested=req->total;
    if(requested>NAS_MAX_RW_COUNT)requested=NAS_MAX_RW_COUNT;
    uint64_t budget=req->ops->read_plan ?
        req->ops->read_plan(req->slot,requested):requested;
    if((int64_t)budget<0)return budget;
    if(budget>requested)return (uint64_t)-EIO;
    if(!budget) {
        if(requested && req->ops->read_finalize_zero) {
            uint8_t dummy=0;
            uint64_t rc=req->ops->read(req->slot,&dummy,0);
            if((int64_t)rc<0)return rc;
            if(rc)return (uint64_t)-EIO;
        }
        return 0;
    }
    struct nas_io_cursor cursor={0};
    uint8_t buffer[1024];
    uint64_t done=0;
    while(done<budget) {
        uint64_t n=budget-done;
        if(n>sizeof(buffer))n=sizeof(buffer);
        const uint64_t unit=req->ops->read_record_bytes;
        if(unit) {
            if(unit>sizeof(buffer))return done ? done:(uint64_t)-EIO;
            n-=n%unit;
        }
        /* Preflight only the WRITEABLE PREFIX. Linux readv can complete a
         * valid first iovec even when a later one faults. Never consume data
         * beyond that prefix. Eventfd explicitly opts out and consumes the
         * counter before copy_to_iter, even if its copyout then faults. */
        if(!req->ops->read_commit_before_copyout) {
            n=io_writable_prefix(req,cursor,n);
            if(unit)n-=n%unit;
            if(!n)return done ? done : (uint64_t)-EFAULT;
        }
        uint64_t got=req->ops->read(req->slot,buffer,n);
        if((int64_t)got<0)return done ? done : got;
        if(got>n)return done ? done : (uint64_t)-EIO;
        if(!got)break;
        uint64_t copied=0;
        if(!io_scatter_vector(req,&cursor,buffer,got,&copied)) {
            /* eventfd has already decremented its counter; Linux reports
             * EFAULT, not a successful partial eight-byte read. */
            if(req->ops->read_commit_before_copyout)return (uint64_t)-EFAULT;
            return done+copied ? done+copied : (uint64_t)-EFAULT;
        }
        done+=got;
        if(got<n)break;
    }
    return done;
}
static uint64_t io_aggregate_write(const struct nas_io_request *req) {
    uint64_t requested=req->total;
    if(requested>NAS_MAX_RW_COUNT)requested=NAS_MAX_RW_COUNT;
    uint64_t budget=req->ops->write_plan ?
        req->ops->write_plan(req->slot,requested):requested;
    if((int64_t)budget<0)return budget;
    if(budget>requested)return (uint64_t)-EIO;
    if(!budget)return 0;
    if(req->ops->write_ignores_source) {
        uint64_t discarded=req->ops->write(req->slot,0,budget);
        if((int64_t)discarded<0)return discarded;
        return discarded<=budget ? discarded:(uint64_t)-EIO;
    }
    /* A PIPE_BUF-sized writev is ONE transaction regardless of how many
     * iovecs it contains. Resolve every source page before any commit. */
    if(req->ops->atomic_write_limit &&
       requested<=req->ops->atomic_write_limit &&
       !io_prepare_vector(req,(struct nas_io_cursor){0},budget,true))
        return (uint64_t)-EFAULT;
    struct nas_io_cursor cursor={0};
    uint8_t buffer[1024];
    uint64_t done=0;
    while(done<budget) {
        uint64_t n=budget-done;
        if(n>sizeof(buffer))n=sizeof(buffer);
        if(!io_gather_vector(req,&cursor,buffer,n))
            return done ? done:(uint64_t)-EFAULT;
        uint64_t wrote=req->ops->write(req->slot,buffer,n);
        if((int64_t)wrote<0)return done ? done:wrote;
        if(wrote>n)return done ? done:(uint64_t)-EIO;
        done+=wrote;
        if(wrote<n)break;
    }
    return done;
}
/* Legacy scalar callback fallback. The metadata has ALREADY been imported
 * and verified, avoiding the old bug where a later invalid iovec caused
 * partial pipe writes/consumption before Linux's import_iovec EFAULT. */
/* The scalar-only FileOps fallback has a single checked transfer cursor.
 * Zero-length writev segments are intentionally still submitted before
 * progress (eventfd/pipe legacy behavior); empty readv segments are skipped. */
static uint64_t io_segmented(const struct nas_io_request *req,bool writing) {
    uint64_t done=0;
    for(uint64_t i=0;i<req->count && done<NAS_MAX_RW_COUNT;i++) {
        uint64_t bytes=req->vectors[i].length;
        if(!bytes) {
            if(writing && !done && req->total) {
                uint64_t rc=io_slot_write(req->slot,req->vectors[i].address,0);
                if((int64_t)rc<0)return rc;
            }
            continue;
        }
        if(bytes>NAS_MAX_RW_COUNT-done)bytes=NAS_MAX_RW_COUNT-done;
        uint64_t transferred=writing ?
            io_slot_write(req->slot,req->vectors[i].address,bytes) :
            io_slot_read(req->slot,req->vectors[i].address,bytes);
        if((int64_t)transferred<0)return done ? done : transferred;
        done+=transferred;
        if(transferred!=bytes || bytes!=req->vectors[i].length)break;
    }
    return done;
}
static uint64_t io_vector_execute(const struct nas_io_request *req,bool writing) {
    if(!req->total)return 0;
    if(writing)
        return req->ops->aggregate_writev ? io_aggregate_write(req) :
                                           io_segmented(req,true);
    return req->ops->aggregate_readv ? io_aggregate_read(req) :
                                      io_segmented(req,false);
}
/* The issuing syscall may park after -EAGAIN. Return the already-imported
 * logical request size as a kernel-owned wait hint: the scheduler must NEVER
 * dereference a different task's iovec pointer just to check TTY readiness. */
/* Metadata import and its owner are identical for readv/writev; only
 * the access mode and scalar/aggregate provider dispatch differ. */
static uint64_t io_vector_syscall(uint64_t fd,uint64_t iov,uint64_t count,
                                  bool writing,uint64_t *requested_out) {
    if(requested_out)*requested_out=0;
    struct nas_io_request req;
    int rc=io_request_import(fd,iov,count,writing,&req);
    if(rc)return (uint64_t)(int64_t)rc;
    if(requested_out)*requested_out=req.total;
    uint64_t result=io_vector_execute(&req,writing);
    io_request_release(&req);
    return result;
}
uint64_t nas_fs_fd_readv_with_size(uint64_t fd,uint64_t iov,uint64_t count,
                                  uint64_t *requested_out) {
    return io_vector_syscall(fd,iov,count,false,requested_out);
}
uint64_t nas_fs_fd_readv(uint64_t fd,uint64_t iov,uint64_t count) {
    return io_vector_syscall(fd,iov,count,false,NULL);
}
uint64_t nas_fs_fd_writev(uint64_t fd,uint64_t iov,uint64_t count) {
    return io_vector_syscall(fd,iov,count,true,NULL);
}
/* A File is a shared open-description, not a mutable fd number. This
 * single executor is used by both the first attempt and wake completion. */
static uint64_t io_pending_execute(const struct nas_pending_io *pending) {
    if(pending->op==NAS_SC_read)
        return io_slot_read(pending->request.slot,pending->scalar_address,
                            pending->scalar_length);
    if(pending->op==NAS_SC_recvfrom)
        return io_slot_read_mode(pending->request.slot,pending->scalar_address,
                                 pending->scalar_length,true);
    if(pending->op==NAS_SC_write)
        return io_slot_write(pending->request.slot,pending->scalar_address,
                             pending->scalar_length);
    return io_vector_execute(&pending->request,pending->op==NAS_SC_writev);
}
static bool io_read_op(uint64_t op) {
    return op==NAS_SC_read || op==NAS_SC_readv || op==NAS_SC_recvfrom;
}
#ifdef NAS_EXPERIMENT_READY_STREAM_LATENCY
bool nas_fs_io_stream_rx_ready(const struct nas_pending_io *pending) {
    return pending && io_read_op(pending->op) &&
           nas_wait_stream_slot_has_rx(pending->request.slot);
}
#endif
/* Only import metadata once. The stack request owns its File reference
 * during the initial operation; a blocked return transfers BOTH resources
 * to a heap request belonging exclusively to Task.wait. */
void nas_fs_io_start(uint64_t op,uint64_t fd,uint64_t address,uint64_t length,
                     struct nas_io_attempt *attempt) {
    *attempt=(struct nas_io_attempt){.result=(uint64_t)-EBADF};
    if(op!=NAS_SC_read && op!=NAS_SC_readv &&
       op!=NAS_SC_write && op!=NAS_SC_writev &&
       op!=NAS_SC_recvfrom) {
        attempt->result=(uint64_t)-EINVAL;
        return;
    }
    unsigned slot;
    int rc=io_resolve_fd(fd,&slot);
    if(rc)return;
    const struct nas_file_ops *ops=nas_open_files[slot].ops;
    if(op==NAS_SC_recvfrom && (!ops || !ops->peek)) {
        attempt->result=(uint64_t)-EOPNOTSUPP;
        return;
    }
    attempt->pipe_like=ops && ops->sends_sigpipe;
    if(!nas_fd_hold_description(slot))return;
    struct nas_pending_io current={0};
    current.op=op;
    current.nonblocking=!!(nas_open_files[slot].status_flags&0x800ULL);
    current.scalar_address=address;
    current.scalar_length=length;
    current.request.slot=slot;
    current.request.ops=ops;
    if(op==NAS_SC_readv || op==NAS_SC_writev) {
        rc=io_request_import_slot(slot,address,length,op==NAS_SC_writev,true,
                                  &current.request);
        if(rc) {
            attempt->result=(uint64_t)(int64_t)rc;
            nas_fs_drop_kernel_description(slot);
            return;
        }
        attempt->tty_requested_bytes=current.request.total;
    } else attempt->tty_requested_bytes=
        length>NAS_MAX_RW_COUNT ? NAS_MAX_RW_COUNT:length;
    attempt->result=io_pending_execute(&current);
    if(nas_fs_io_should_block(&current,attempt->result,true)) {
        struct nas_pending_io *owned=nas_heap_alloc(sizeof(*owned));
        if(!owned)attempt->result=(uint64_t)-ENOMEM;
        else {
            *owned=current;
            attempt->pending=owned;
            return;
        }
    }
    io_request_release(&current.request);
    nas_fs_drop_kernel_description(slot);
}
uint64_t nas_fs_io_resume(struct nas_pending_io *pending) {
    return pending ? io_pending_execute(pending):(uint64_t)-EINVAL;
}
bool nas_fs_io_pipe_like(const struct nas_pending_io *pending) {
    return pending && pending->request.ops &&
           pending->request.ops->sends_sigpipe;
}
bool nas_fs_io_tty_read(const struct nas_pending_io *pending) {
    return pending && io_read_op(pending->op) &&
        pending->request.ops &&
        (pending->request.ops->io_wait_flags&NAS_IO_WAIT_TTY);
}
void nas_fs_io_read_wait_start(const struct nas_pending_io *pending,
                               struct nas_task *task) {
    if(!pending || !task || !io_read_op(pending->op) ||
       !pending->request.ops)return;
    if(pending->request.ops->read_wait_start) {
        pending->request.ops->read_wait_start(pending->request.slot,task,
                                               task->wait.tty_requested_bytes);
    } else if(nas_fs_io_tty_read(pending)) {
        nas_tty_blocking_read_start(task);
    }
}
bool nas_fs_io_should_block(const struct nas_pending_io *pending,
                            uint64_t result,bool first_attempt) {
    if(!pending || pending->nonblocking || !pending->request.ops)return false;
    uint8_t policy=pending->request.ops->io_wait_flags;
    if(nas_fs_io_tty_read(pending))
        return (int64_t)result==-EAGAIN && nas_tty_read_waitable();
    return nas_io_wait_policy(policy,pending->nonblocking,
                              (int64_t)result,first_attempt);
}
bool nas_fs_io_ready(const struct nas_pending_io *pending,
                     const struct nas_task *task) {
    if(!pending)return true;
    if(io_read_op(pending->op) && pending->request.ops &&
       pending->request.ops->read_wait_ready)
        return pending->request.ops->read_wait_ready(pending->request.slot,
            (struct nas_task *)task,task->wait.tty_requested_bytes);
    if(nas_fs_io_tty_read(pending))
        return nas_tty_read_ready((struct nas_task *)task,
                                  task->wait.tty_requested_bytes);
    unsigned slot=pending->request.slot;
    uint16_t events=io_read_op(pending->op)?0x0001U:0x0004U;
    return (nas_fs_poll_description_task(slot,events,task)&
            (events==0x0001U ? 0x0019U:0x001cU))!=0;
}
void nas_fs_io_dispose(struct nas_pending_io *pending) {
    if(!pending)return;
    unsigned slot=pending->request.slot;
    io_request_release(&pending->request);
    (void)nas_heap_free(pending);
    nas_fs_drop_kernel_description(slot);
}
