#include "fd.h"
#include "task.h"
#include "errno.h"
#include "fs/file_ops.h"
#include "panic.h"
#include "lib/string.h"

/* One global open-description table shared across all task FD tables.
 * Backends are released by the syscall adapter only on final close;
 * the generic description layer has no dependency on /tmp or pipes.
 */
struct nas_open_file nas_open_files[NAS_OPEN_FILE_LIMIT];
/* A single monotonic identity, never reset on a warm test reinit. Its only
 * owner is the global File table; it is not a parallel FD allocation map. */
static uint64_t next_lease_token;
/* Fixed pool implements the allocator only; identity is not a Task slot. */
static struct nas_files files_pool[NAS_TASK_LIMIT * 2U];
struct nas_files *nas_files_new(void) {
    for(unsigned i=0;i<NAS_TASK_LIMIT*2U;i++) {
        struct nas_files *f=&files_pool[i];
        if(f->refs)continue;
        memset(f,0,sizeof(*f));
        f->refs=1;
        return f;
    }
    return 0;
}
struct nas_files *nas_files_copy(const struct nas_files *source) {
    if(!source || !source->refs) nas_fail("files copy without owner");
    struct nas_files *f=nas_files_new();
    if(!f)return 0;
    /* A fork inherits published Files, not another Task's unpublished open.
     * nas_files_new() zeroed pending_fd_mask independently of the table. */
    f->table=source->table; /* fork holds descriptions after successful VM copy */
    return f;
}
struct nas_files *nas_files_get(struct nas_files *f) {
    if(!f || !f->refs || f->refs==UINT32_MAX)
        nas_fail("files invalid get");
    ++f->refs;
    return f;
}
void nas_files_put(struct nas_files *f) {
    if(!f || !f->refs) nas_fail("files invalid put");
    if(f->refs==1 && f->pending_fd_mask)
        nas_fail("files last put with a live pending FD");
    if(!--f->refs)memset(f,0,sizeof(*f));
}

extern void nas_print(const char *);
extern void nas_dec(uint64_t);

/* Diagnostics are emitted only on a genuine global capacity failure.
 * Separate this from per-process EMFILE and the independent pipe pool. */
void nas_fd_report_exhaustion(const char *operation) {
    unsigned occupied=0;
    for (unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++)
        if (nas_open_files[i].refcount) occupied++;
    nas_print("[FD CAP] operation="); nas_print(operation);
    nas_print(" open="); nas_dec(occupied);
    nas_print(" capacity="); nas_dec(NAS_OPEN_FILE_LIMIT);
    nas_print("\n");

    /* The first real ENFILE in original Xfce must distinguish workload
     * pressure from leaked kernel-owned File references. Task-local FDs
     * name shared OpenFiles; count each distinct CLONE_FILES table ONCE.
     * Never change ownership, free a File or print an unbounded trace. */
    static bool reported;
    if(reported)return;
    reported=true;
    unsigned table_refs[NAS_OPEN_FILE_LIMIT]={0};
    unsigned kinds[32]={0};
    unsigned tables=0,fd_count=0;
    for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
        const struct nas_task *task=nas_task_at(i);
        if(!task || task->state==NAS_TASK_FREE || !task->files ||
           task->fds!=&task->files->table)continue;
        bool visited=false;
        for(unsigned j=0;j<i;j++) {
            const struct nas_task *earlier=nas_task_at(j);
            if(earlier && earlier->state!=NAS_TASK_FREE &&
               earlier->files==task->files) {visited=true;break;}
        }
        if(visited)continue;
        tables++;
        for(unsigned fd=0;fd<NAS_FD_LIMIT;fd++) {
            const struct nas_fd_entry *entry=&task->fds->entries[fd];
            if(entry->kind==FD_CLOSED)continue;
            fd_count++;
            table_refs[entry->slot]++;
            if(entry->kind<32U)
                kinds[entry->kind]++;
        }
    }
    unsigned without_fd=0,example_count=0;
    for(unsigned slot=0;slot<NAS_OPEN_FILE_LIMIT;slot++) {
        if(!nas_open_files[slot].refcount || table_refs[slot])continue;
        without_fd++;
        if(example_count++>=12U)continue;
        nas_print("[FD CAP UNLINKED] slot=");nas_dec(slot);
        nas_print(" refs=");nas_dec(nas_open_files[slot].refcount);
        if(nas_open_files[slot].lease_token)nas_print(" lease");
        if(nas_open_files[slot].origin_path) {
            nas_print(" path=");nas_print(nas_open_files[slot].origin_path);
        }
        nas_print("\n");
    }
    nas_print("[FD CAP SUMMARY] tables=");nas_dec(tables);
    nas_print(" fds=");nas_dec(fd_count);
    nas_print(" unlinked=");nas_dec(without_fd);
    nas_print("\n");
    for(unsigned kind=1;kind<32U;kind++) {
        if(!kinds[kind])continue;
        nas_print("[FD CAP KIND] kind=");nas_dec(kind);
        nas_print(" fds=");nas_dec(kinds[kind]);nas_print("\n");
    }
}


void nas_fd_system_init(void) {
    memset(files_pool,0,sizeof(files_pool));
    for (unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++) {
        nas_open_files[i]=(struct nas_open_file){0};
    }
}

/* Task-local FD indices are disjoint from global open descriptions.
 * A pending syscall holds both the original shared table and an unpublished
 * FD number. Its number is unavailable to sibling CLONE_FILES allocations,
 * while ordinary readers continue to see FD_CLOSED until publication. */
bool nas_fd_available(const struct nas_task *task,unsigned fd) {
    return task && task->files && task->fds==&task->files->table &&
           fd<NAS_FD_LIMIT && task->fds->entries[fd].kind==FD_CLOSED &&
           !(task->files->pending_fd_mask&(UINT64_C(1)<<fd));
}
unsigned nas_fd_first_unused(const struct nas_task *task, unsigned minimum) {
    if (!task || !task->fds) return NAS_FD_LIMIT;
    for (unsigned fd=minimum;fd<NAS_FD_LIMIT;fd++)
        if (nas_fd_available(task,fd)) return fd;
    return NAS_FD_LIMIT;
}

/* Single CPU + no arbitrary kernel preemption makes test-and-set atomic.
 * No syscall C frame parks between selecting and marking the shared table. */
int nas_fd_pending_begin(struct nas_task *task,unsigned *fd,
                         struct nas_files **files_hold) {
    if(!fd || !files_hold)return -EINVAL;
    *fd=NAS_FD_LIMIT;
    *files_hold=0;
    if(!task || !task->files || task->fds!=&task->files->table)
        return -EINVAL;
    unsigned selected=nas_fd_first_unused(task,0);
    if(selected==NAS_FD_LIMIT)return -EMFILE;
    if(task->files->refs==UINT32_MAX)return -EOVERFLOW;
    task->files->pending_fd_mask|=UINT64_C(1)<<selected;
    *files_hold=nas_files_get(task->files);
    *fd=selected;
    return 0;
}
bool nas_fd_pending_valid(const struct nas_files *files_hold,unsigned fd) {
    return files_hold && files_hold->refs && fd<NAS_FD_LIMIT &&
           (files_hold->pending_fd_mask&(UINT64_C(1)<<fd)) &&
           files_hold->table.entries[fd].kind==FD_CLOSED;
}
static bool pending_end(struct nas_files *files_hold,unsigned fd) {
    if(!nas_fd_pending_valid(files_hold,fd))return false;
    files_hold->pending_fd_mask&=~(UINT64_C(1)<<fd);
    nas_files_put(files_hold);
    return true;
}
bool nas_fd_pending_commit(struct nas_files *files_hold,unsigned fd) {
    return pending_end(files_hold,fd);
}
bool nas_fd_pending_cancel(struct nas_files *files_hold,unsigned fd) {
    return pending_end(files_hold,fd);
}

int nas_fd_reserve_filtered(const struct nas_task *task,unsigned minimum,
                            unsigned count,unsigned fds[2],unsigned slots[2],
                            const char *operation,
                            bool (*slot_reusable)(unsigned slot)) {
    if (!task || !task->fds || !fds || !slots || !count || count>2)
        return -EINVAL;
    unsigned nfds=0,nslots=0;
    for(unsigned fd=minimum;fd<NAS_FD_LIMIT && nfds<count;fd++)
        if(nas_fd_available(task,fd)) fds[nfds++]=fd;
    if(nfds<count) return -EMFILE;
    for(unsigned slot=0;slot<NAS_OPEN_FILE_LIMIT && nslots<count;slot++)
        if(!nas_open_files[slot].refcount &&
           (!slot_reusable || slot_reusable(slot)))slots[nslots++]=slot;
    if(nslots<count) {
        if(operation)nas_fd_report_exhaustion(operation);
        return -ENFILE;
    }
    return 0;
}
int nas_fd_reserve(const struct nas_task *task,unsigned minimum,
                   unsigned count,unsigned fds[2],unsigned slots[2],
                   const char *operation) {
    return nas_fd_reserve_filtered(task,minimum,count,fds,slots,operation,0);
}

/* The caller hands off one already-accounted backend description reference.
 * This must NOT increment it: accept() and SCM_RIGHTS transfer ownership. */
bool nas_fd_attach_owned(struct nas_task *task, unsigned fd, unsigned slot,
                         uint8_t kind, bool cloexec) {
    if(!task || !task->fds || fd>=NAS_FD_LIMIT ||
       slot>=NAS_OPEN_FILE_LIMIT || kind==FD_CLOSED ||
       !nas_fd_available(task,fd) ||
       !nas_open_files[slot].refcount ||
       nas_open_files[slot].lease_token) return false;
    task->fds->entries[fd]=(struct nas_fd_entry){
        .kind=kind,.slot=(uint16_t)slot,.cloexec=cloexec ? 1U : 0U
    };
    return true;
}

/* Allocate one shared file description and publish one task-local FD.
 * Backend setup is completed by the caller before exposing the entry. */
bool nas_fd_install_new(struct nas_task *task, unsigned fd, unsigned slot,
                        uint8_t kind, uint64_t status_flags, bool cloexec) {
    if(!task || !task->fds || fd>=NAS_FD_LIMIT ||
       slot>=NAS_OPEN_FILE_LIMIT || kind==FD_CLOSED ||
       !nas_fd_available(task,fd) ||
       nas_open_files[slot].refcount) return false;
    nas_open_files[slot]=(struct nas_open_file){
        .refcount=1,.status_flags=status_flags,
        .ops=nas_fs_ops_for_kind(kind)
    };
    if(nas_fd_attach_owned(task,fd,slot,kind,cloexec))return true;
    /* A failed placement must never strand an unpublished live File. */
    nas_open_files[slot]=(struct nas_open_file){0};
    return false;
}

/* Called when the owning task's FD entry is closed. Detach exactly one
 * descriptor and tell the caller whether a shared open-description became
 * unreachable; it must then tear down the backend before slot reuse.
 */
unsigned nas_fd_close(struct nas_task *task, unsigned fd) {
    if (!task || !task->fds || fd>=NAS_FD_LIMIT ||
        !task->fds->entries[fd].kind) return NAS_OPEN_FILE_LIMIT;
    const unsigned slot=task->fds->entries[fd].slot;
    if (slot>=NAS_OPEN_FILE_LIMIT || !nas_open_files[slot].refcount) {
        /* Fail closed, but retain the actual identity which caused a
         * full Void Xfce crash after widening the global File table.
         * A naked panic leaves no way to distinguish a stale FD mapping,
         * a File lifetime bug, or a stale 8-bit downstream slot index. */
        nas_print("[FD DANGLING CLOSE] pid=");nas_dec(task->pid);
        nas_print(" tgid=");nas_dec(task->tgid);
        nas_print(" fd=");nas_dec(fd);
        nas_print(" slot=");nas_dec(slot);
        nas_print(" kind=");nas_dec(task->fds->entries[fd].kind);
        nas_print(" files_refs=");nas_dec(task->files ? task->files->refs : 0);
        nas_print(" open_refs=");nas_dec(
            slot<NAS_OPEN_FILE_LIMIT ? nas_open_files[slot].refcount : 0);
        nas_print("\n");
        nas_fail("close of dangling open description");
    }
    /* Preserve the exact losing FD identity for the reproducible Void
     * slot-0 premature finalization. No reference counts or close
     * semantics are changed by this diagnostic. */
    const uint8_t closing_kind=task->fds->entries[fd].kind;
    nas_open_files[slot].refcount--;
    bool last=nas_open_files[slot].refcount==0;
    task->fds->entries[fd]=(struct nas_fd_entry){0};
    if(last && slot==0) {
        nas_print("[FD SLOT0 USER LAST] pid=");nas_dec(task->pid);
        nas_print(" fd=");nas_dec(fd);
        nas_print(" kind=");nas_dec(closing_kind);
        nas_print("\n");
    }
    return last ? slot : NAS_OPEN_FILE_LIMIT;
}

/* Same open description, independent descriptor-local CLOEXEC bit. */
uint64_t nas_fd_clone(struct nas_task *task, uint64_t src, uint64_t dst,
                      bool cloexec) {
    if (!task || !task->fds || src>=NAS_FD_LIMIT || dst>=NAS_FD_LIMIT ||
        !task->fds->entries[src].kind) return (uint64_t)-EBADF;
    unsigned slot=task->fds->entries[src].slot;
    if (slot>=NAS_OPEN_FILE_LIMIT || !nas_open_files[slot].refcount ||
        nas_open_files[slot].lease_token)return (uint64_t)-EBADF;
    if (src==dst) return dst;
    if (!nas_fd_available(task,(unsigned)dst)) return (uint64_t)-EBUSY;
    if(nas_open_files[slot].refcount==UINT16_MAX)return (uint64_t)-ENFILE;
    task->fds->entries[dst]=task->fds->entries[src];
    task->fds->entries[dst].cloexec=cloexec ? 1 : 0;
    nas_open_files[slot].refcount++;
    return dst;
}
uint64_t nas_fd_duplicate(struct nas_task *task, uint64_t src,
                          uint64_t minimum, bool cloexec) {
    if (!task || !task->fds || src>=NAS_FD_LIMIT ||
        !task->fds->entries[src].kind)
        return (uint64_t)-EBADF;
    if (minimum>=NAS_FD_LIMIT) return (uint64_t)-EINVAL;
    for (unsigned fd=(unsigned)minimum;fd<NAS_FD_LIMIT;fd++)
        if (nas_fd_available(task,fd))
            return nas_fd_clone(task,src,fd,cloexec);
    return (uint64_t)-EMFILE;
}

/* Fork copies each process-local FD entry, but references shared open
 * descriptions. Validate first to avoid a partially incremented table. */
bool nas_task_hold_files(const struct nas_task *task) {
    if (!task || !task->fds) return false;
    /* Multiple copied descriptors may point to ONE File. Check the whole
     * fork increment before mutating any reference, not just each entry
     * against UINT16_MAX independently (which could wrap on alias two). */
    uint16_t additions[NAS_OPEN_FILE_LIMIT]={0};
    for (unsigned fd=0;fd<NAS_FD_LIMIT;fd++) {
        if(!task->fds->entries[fd].kind)continue;
        unsigned slot=task->fds->entries[fd].slot;
        if(slot>=NAS_OPEN_FILE_LIMIT || !nas_open_files[slot].refcount ||
           nas_open_files[slot].lease_token)return false;
        additions[slot]++;
    }
    for(unsigned slot=0;slot<NAS_OPEN_FILE_LIMIT;slot++)
        if(additions[slot] && nas_open_files[slot].refcount>
           UINT16_MAX-additions[slot])return false;
    for(unsigned slot=0;slot<NAS_OPEN_FILE_LIMIT;slot++)
        nas_open_files[slot].refcount+=additions[slot];
    return true;
}
bool nas_fd_hold_description(unsigned slot) {
    if(slot>=NAS_OPEN_FILE_LIMIT || !nas_open_files[slot].refcount ||
       nas_open_files[slot].lease_token ||
       nas_open_files[slot].refcount==UINT16_MAX)return false;
    nas_open_files[slot].refcount++;
    return true;
}

int nas_fd_slot_lease_begin(struct nas_fd_slot_lease *out,
                            const char *operation) {
    if(!out)return -EINVAL;
    *out=(struct nas_fd_slot_lease){.slot=NAS_OPEN_FILE_LIMIT};
    if(next_lease_token==UINT64_MAX)return -EOVERFLOW;
    for(unsigned slot=0;slot<NAS_OPEN_FILE_LIMIT;slot++) {
        if(nas_open_files[slot].refcount)continue;
        uint64_t token=++next_lease_token;
        nas_open_files[slot]=(struct nas_open_file){
            .refcount=1,.lease_token=token
        };
        *out=(struct nas_fd_slot_lease){.slot=slot,.token=token};
        return 0;
    }
    if(operation)nas_fd_report_exhaustion(operation);
    return -ENFILE;
}
bool nas_fd_slot_lease_valid(struct nas_fd_slot_lease lease) {
    return lease.slot<NAS_OPEN_FILE_LIMIT && lease.token &&
           nas_open_files[lease.slot].refcount==1 &&
           nas_open_files[lease.slot].lease_token==lease.token;
}
int nas_fd_slot_lease_commit(struct nas_fd_slot_lease lease,
                             struct nas_task *task,unsigned fd,uint8_t kind,
                             uint64_t status_flags,bool cloexec,
                             const struct nas_file_ops *provider_ops) {
    if(!nas_fd_slot_lease_valid(lease))return -EBADF;
    if(!task || !task->fds || fd>=NAS_FD_LIMIT || kind==FD_CLOSED)
        return -EINVAL;
    /* Target Task may have installed a different FD while our native
     * accept worker ran. Preserve its entry and leave the lease live. */
    if(!nas_fd_available(task,fd))return -EBUSY;
    const unsigned slot=lease.slot;
    nas_open_files[slot]=(struct nas_open_file){
        .refcount=1,.status_flags=status_flags,
        .ops=provider_ops?provider_ops:nas_fs_ops_for_kind(kind)
    };
    /* Both the lease and this placement live on the same masked-IRQ kernel
     * execution boundary; there is no partially published File visible. */
    if(!nas_fd_attach_owned(task,fd,slot,kind,cloexec))
        nas_fail("FD lease publication violated validated slot ownership");
    return 0;
}
bool nas_fd_slot_lease_cancel(struct nas_fd_slot_lease lease) {
    if(!nas_fd_slot_lease_valid(lease))return false;
    /* Backend cleanup (e.g. async netconn_release) belongs to the caller
     * before aborting the lease; this slot has no FileOps finalizer yet. */
    nas_open_files[lease.slot]=(struct nas_open_file){0};
    return true;
}
