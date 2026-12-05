/* Kernel-owned poll interests and shared Linux poll/select ABI. */
#include <stdint.h>
#include <stdbool.h>
#include <limine.h>
#include "../errno.h"
#include "../task.h"
#include "../syscall/ops.h"
#include "../fd.h"
#include "../bootfs.h"
#include "../tmpfs.h"
#include "../lib/string.h"
#include "../mm/usercopy.h"
#include "../mm/heap.h"
#include "../arch/arch.h"
#include "../arch/mmu.h"
#include "../arch/linux_fcntl_abi.h"
#include "io.h"
#include "syscall.h"
#include "../pipe.h"
#include "../time/clock.h"
#include "../drivers/tty.h"
#include "../drivers/pty.h"
#include "file_ops.h"
#include "../task/wait.h"
#include "unix_socket.h"
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
#include "../drivers/serial.h"
#endif
#define TASK (*nas_current_task)

/* One parkable poll/select request owns an immutable interest snapshot and
 * one checked File ref per watched FD. It is created only when the initial
 * attempt actually needs to sleep; no parallel FD map is maintained. */
struct nas_poll_watch {
    uint64_t original; /* original pollfd integer + requested events */
    uint16_t events;
    /* Global OpenFile identity is 0..511, not an 8-bit FD index.
     * Truncation here made poll pin slot >=256, then incorrectly drop
     * slot&255 on wake/exit, prematurely finalizing another live File. */
    uint16_t slot;
    uint8_t kind;
    bool valid,bad_fd,pinned;
};
struct nas_poll_snapshot {
    unsigned count;
    bool selected;
    uint64_t readset,writeset,exceptset;
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
    /* Only the audit record is mutable; File pins and interests remain
     * immutable. No production wake or completion reads these fields. */
    struct {
        uint64_t id,pid,armed_ns,first_ready_ns,ready_slot,retries;
        uint16_t ready_events;
        bool sampled,ready_seen,finished;
    } diag;
#endif
    struct nas_poll_watch watches[NAS_FD_LIMIT];
};
#if defined(NAS_DIAG_VOID_XFWM_WAIT) || defined(NAS_DIAG_ALPINE_XFWM_WAIT)
unsigned nas_fs_diag_poll_watches(const struct nas_poll_snapshot *snapshot,
                                struct nas_wait_watch_diag *out,unsigned cap) {
    if(!snapshot)return 0;
    unsigned count=0;
    for(unsigned i=0;i<snapshot->count && count<cap;i++) {
        const struct nas_poll_watch *watch=&snapshot->watches[i];
        if(watch->valid && watch->pinned)
            out[count++]=(struct nas_wait_watch_diag){
                .slot=watch->slot,.kind=watch->kind,.events=watch->events};
    }
    return count;
}
#endif
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
static void alpine_poll_print_sample(const struct nas_poll_snapshot *snap) {
    nas_print(" poll_id=");nas_dec(snap->diag.id);
    nas_print(" armed_ms=");nas_dec(snap->diag.armed_ns/1000000ULL);
    nas_print(" ready_seen=");nas_dec(snap->diag.ready_seen);
    if(snap->diag.ready_seen) {
        nas_print(" first_ready_ms=");nas_dec(snap->diag.first_ready_ns/1000000ULL);
        nas_print(" ready_slot=");nas_dec(snap->diag.ready_slot);
        nas_print(" ready_events=");nas_hex(snap->diag.ready_events);
    }
    nas_print(" retries=");nas_dec(snap->diag.retries);
}

void nas_fs_diag_alpine_poll_sample(struct nas_poll_snapshot *snap) {
    if(!snap || !snap->diag.id)return;
    /* Only generations selected by the existing 24-sample observer can
     * emit lifecycle lines. A series of short polls cannot flood serial. */
    snap->diag.sampled=true;
    alpine_poll_print_sample(snap);
}

static void alpine_poll_return(struct nas_poll_snapshot *snap,
                                const struct nas_task *task,uint64_t rc) {
    if(!snap->diag.id)return;
    if((int64_t)rc==-EAGAIN) {
        if(snap->diag.retries!=UINT64_MAX)++snap->diag.retries;
        return; /* Existing continuation re-parks, same generation. */
    }
    snap->diag.finished=true;
    if(!snap->diag.sampled)return;
    const uint64_t now=nas_arch_monotonic_ns();
    nas_print("[ALPINE XFWM POLL RETURN] pid=");nas_dec(snap->diag.pid);
    alpine_poll_print_sample(snap);
    nas_print(" return_ms=");nas_dec(now/1000000ULL);
    nas_print(" deadline_expired=");
    nas_dec(task->wait.deadline_active &&
            nas_time_deadline_expired(now,task->wait.deadline_ns));
    nas_print(" rc=");
    if((int64_t)rc<0) {
        nas_print("-");nas_dec(0ULL-rc);
    } else nas_dec(rc);
    nas_print("\n");
}
#endif
/* Poll snapshots must never narrow the same global description identity
 * carried by task FDs. Keep this invariant if the File capacity grows. */
_Static_assert(sizeof(((struct nas_poll_watch *)0)->slot) >=
               sizeof(((struct nas_fd_entry *)0)->slot),
               "poll watch slot narrower than shared File identity");
_Static_assert(NAS_OPEN_FILE_LIMIT <= UINT16_MAX + 1U,
               "poll watch requires a wider OpenFile slot");
void nas_fs_poll_snapshot_release(struct nas_poll_snapshot *snap) {
    if(!snap)return;
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
    /* Release can occur without poll re-evaluation (e.g. signal or exit).
     * Do not mislabel such a teardown as timeout or successful copyout. */
    if(snap->diag.sampled && !snap->diag.finished) {
        nas_print("[ALPINE XFWM POLL RELEASE] pid=");nas_dec(snap->diag.pid);
        alpine_poll_print_sample(snap);
        nas_print(" release_ms=");nas_dec(nas_arch_monotonic_ns()/1000000ULL);
        nas_print("\n");
    }
#endif
    for(unsigned i=0;i<snap->count;i++)
        if(snap->watches[i].pinned)
            nas_fs_drop_kernel_description(snap->watches[i].slot);
    (void)nas_heap_free(snap);
}
/* Both Linux ABIs snapshot the same live open description. Only their
 * handling of an invalid fd differs: POLLNVAL versus EBADF. */
static int import_watch(struct nas_poll_watch *w,unsigned fd,bool pin) {
    const struct nas_fd_entry *entry=nas_task_fd_entry(nas_current_task,fd);
    if(!entry)return -EBADF;
    unsigned slot=entry->slot;
    w->slot=entry->slot;
    w->kind=entry->kind;
    w->valid=true;
    if(pin) {
        if(!nas_fd_hold_description(slot))return -ENFILE;
        w->pinned=true;
    }
    return 0;
}
static int poll_import(struct nas_poll_snapshot *snap,uint64_t address,
                       uint64_t nfds,bool pin) {
    *snap=(struct nas_poll_snapshot){0};
    if(nfds>NAS_FD_LIMIT)return -EINVAL;
    snap->count=(unsigned)nfds;
    if(nfds && (address>=USER_LIMIT || nfds>(USER_LIMIT-address)/8))
        return -EFAULT;
    for(unsigned i=0;i<nfds;i++) {
        uint64_t word;
        if(!nas_user_read_u64(address+i*8,&word))return -EFAULT;
        struct nas_poll_watch *w=&snap->watches[i];
        w->original=word&0x0000ffffffffffffULL;
        w->events=(uint16_t)(word>>32);
        int32_t fd=(int32_t)(uint32_t)word;
        if(fd<0)continue;
        int rc=import_watch(w,(unsigned)fd,pin);
        if(rc==-EBADF)w->bad_fd=true;
        else if(rc)return rc;
    }
    return 0;
}
static bool select_read_bits(uint64_t ptr,uint64_t *mask) {
    *mask=0;
    return !ptr || nas_user_read_u64(ptr,mask);
}
static int select_import(struct nas_poll_snapshot *snap,uint64_t nfds,
                         uint64_t readfds,uint64_t writefds,
                         uint64_t exceptfds,bool pin) {
    *snap=(struct nas_poll_snapshot){.selected=true};
    if(nfds>NAS_FD_LIMIT)return -EINVAL;
    snap->count=(unsigned)nfds;
    if(!select_read_bits(readfds,&snap->readset) ||
       !select_read_bits(writefds,&snap->writeset) ||
       !select_read_bits(exceptfds,&snap->exceptset))return -EFAULT;
    const uint64_t limit=nfds==64?UINT64_MAX:((1ULL<<nfds)-1);
    snap->readset&=limit;snap->writeset&=limit;snap->exceptset&=limit;
    for(unsigned fd=0;fd<nfds;fd++) {
        uint64_t bit=1ULL<<fd;
        struct nas_poll_watch *w=&snap->watches[fd];
        if(snap->readset&bit)w->events|=1U;
        if(snap->writeset&bit)w->events|=4U;
        if(snap->exceptset&bit)w->events|=2U;
        if(!w->events)continue;
        int rc=import_watch(w,fd,pin);
        if(rc)return rc;
    }
    return 0;
}
static bool poll_snapshot_ready(struct nas_poll_snapshot *snap,
                                 const struct nas_task *task) {
    for(unsigned i=0;i<snap->count;i++) {
        const struct nas_poll_watch *w=&snap->watches[i];
        if(w->bad_fd)return true;
        if(!w->valid)continue;
        const uint16_t revents=nas_fs_poll_description_task(w->slot,w->events,task);
        if(!revents)continue;
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
        if(snap->diag.id && !snap->diag.ready_seen) {
            snap->diag.first_ready_ns=nas_arch_monotonic_ns();
            snap->diag.ready_slot=w->slot;
            snap->diag.ready_events=revents;
            snap->diag.ready_seen=true;
        }
#endif
        return true;
    }
    return false;
}

/* Kernel Linux pollfd ABI: int32 fd, int16 events, int16 revents.
 * The only supported blocking timeout is infinite; positive timeouts need
 * monotonic deadline ownership is provided by the Task scheduler.
 * Readiness and the snapshot are distinct: pollfd copy-out is in the
 * owning task's VM, scheduler tests only a kernel-owned interest snapshot.
 */
static uint64_t poll_execute(const struct nas_poll_snapshot *snap,
                             const struct nas_task *task,uint64_t address,
                             uint64_t timeout) {
    uint64_t ready=0;
    uint16_t revents[NAS_FD_LIMIT]={0};
    for(unsigned i=0;i<snap->count;i++) {
        const struct nas_poll_watch *w=&snap->watches[i];
        revents[i]=w->bad_fd ? 0x0020U :
            w->valid ? nas_fs_poll_description_task(w->slot,w->events,task):0;
        if(revents[i])ready++;
    }
    /* A read-only output buffer is EFAULT even when nothing is ready.
     * Never park a Task on a destination that cannot be written. */
    if(snap->count && !nas_user_prepare_write(address,snap->count*8U))
        return (uint64_t)-EFAULT;
    int32_t ms=(int32_t)(uint32_t)timeout;
    if(!ready && ms!=0 &&
       !(task->wait.deadline_active &&
         nas_time_deadline_expired(nas_arch_monotonic_ns(),
                                   task->wait.deadline_ns)))
        return (uint64_t)-EAGAIN;
    /* All output pages were preflighted before modifying the first fd. */
    for(unsigned i=0;i<snap->count;i++) {
        uint64_t word=snap->watches[i].original|
                      ((uint64_t)revents[i]<<48);
        if(!nas_user_write_u64(address+i*8,word))return (uint64_t)-EFAULT;
    }
    return ready;
}
uint64_t nas_fs_poll(uint64_t address, uint64_t nfds, uint64_t timeout) {
    struct nas_poll_snapshot snap;
    int rc=poll_import(&snap,address,nfds,false);
    if(rc)return (uint64_t)(int64_t)rc;
    return poll_execute(&snap,nas_current_task,address,timeout);
}
uint64_t nas_fs_poll_resume(const struct nas_task *task) {
    if(!task || !task->wait.poll_snapshot ||
       task->wait.poll_snapshot->selected)return (uint64_t)-EINVAL;
    const uint64_t rc=poll_execute(task->wait.poll_snapshot,task,
                                  task->wait.blocked_args[0],
                                  task->wait.blocked_op==NAS_SC_poll ?
                                  task->wait.blocked_args[2]:(uint64_t)-1);
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
    alpine_poll_return(task->wait.poll_snapshot,task,rc);
#endif
    return rc;
}
/* Linux asm-generic supplies ppoll(73), not legacy poll(7).
 * A NULL timeout means infinity, zero timespec means immediate. A finite
 * timeout is converted once by the dispatcher to an absolute Task deadline.
 * Atomic temporary sigmask remains unsupported until signal frames exist. */
uint64_t nas_fs_ppoll(uint64_t addr,uint64_t nfds,
                      uint64_t timeout_ptr,uint64_t sigmask_ptr) {
    /* Temporary sigmask belongs to dispatcher/scheduler, not FS I/O. */
    (void)sigmask_ptr;
    if(!timeout_ptr)return nas_fs_poll(addr,nfds,(uint64_t)-1);
    uint64_t secs,nsecs;
    if(!nas_user_read_u64(timeout_ptr,&secs) ||
       timeout_ptr>UINT64_MAX-8 ||
       !nas_user_read_u64(timeout_ptr+8,&nsecs))
        return (uint64_t)-EFAULT;
    uint64_t ns;
    if(!nas_time_duration_ns(secs,nsecs,&ns))return (uint64_t)-EINVAL;
    return nas_fs_poll(addr,nfds,ns ? (uint64_t)-1 : 0);
}
/* Native Linux pselect6 over the EXISTING file-ops poll providers.
 * Like ppoll, only the owning Task touches userspace. No foreign address
 * space is consulted while another task's pipe/jobserver wakes up.
 * fd_set is an array of native unsigned-long words; our bounded 64-FD
 * implementation validates and transfers exactly one 64-bit word.
 * Input interests are preserved on EAGAIN for syscall-boundary replay. */
static uint64_t select_execute(const struct nas_poll_snapshot *snap,
                               const struct nas_task *task,
                               uint64_t readfds,uint64_t writefds,
                               uint64_t exceptfds,bool immediate) {
    uint64_t readready=0,writeready=0,exceptready=0;
    uint64_t count=0;
    for(unsigned fd=0;fd<snap->count;fd++) {
        uint64_t bit=1ULL<<fd;
        const struct nas_poll_watch *w=&snap->watches[fd];
        if(!w->valid)continue;
        uint16_t revents=nas_fs_poll_description_task(w->slot,w->events,task);
        bool any=false;
        if((snap->readset&bit) && (revents&(1U|8U|16U))) {
            readready|=bit;any=true;
        }
        if((snap->writeset&bit) && (revents&(4U|8U|16U))) {
            writeready|=bit;any=true;
        }
        if((snap->exceptset&bit) && (revents&2U)) {
            exceptready|=bit;any=true;
        }
        if(any)count++;
    }
    if((readfds && !nas_user_prepare_write(readfds,8)) ||
       (writefds && !nas_user_prepare_write(writefds,8)) ||
       (exceptfds && !nas_user_prepare_write(exceptfds,8)))
        return (uint64_t)-EFAULT;
    if(!count && !immediate &&
       !(task->wait.deadline_active &&
         nas_time_deadline_expired(nas_arch_monotonic_ns(),task->wait.deadline_ns)))
        return (uint64_t)-EAGAIN;
    if((readfds && !nas_user_write_u64(readfds,readready)) ||
       (writefds && !nas_user_write_u64(writefds,writeready)) ||
       (exceptfds && !nas_user_write_u64(exceptfds,exceptready)))
        return (uint64_t)-EFAULT;
    return count;
}
uint64_t nas_fs_pselect6(uint64_t nfds,uint64_t readfds,
                         uint64_t writefds,uint64_t exceptfds,
                         bool immediate) {
    struct nas_poll_snapshot snap;
    int rc=select_import(&snap,nfds,readfds,writefds,exceptfds,false);
    if(rc)return (uint64_t)(int64_t)rc;
    return select_execute(&snap,nas_current_task,readfds,writefds,
                          exceptfds,immediate);
}
uint64_t nas_fs_pselect_resume(const struct nas_task *task) {
    if(!task || !task->wait.poll_snapshot ||
       !task->wait.poll_snapshot->selected)return (uint64_t)-EINVAL;
    const uint64_t *a=task->wait.blocked_args;
    return select_execute(task->wait.poll_snapshot,task,a[1],a[2],a[3],false);
}
/* Staging is transactional: a failed late hold drops every earlier File
 * pin. Task.wait owns the final snapshot through completion, EINTR and exit. */
static int snapshot_arm(struct nas_poll_snapshot *snap) {
    struct nas_task *task=nas_current_task;
    if(task->wait.poll_snapshot) {
        nas_fs_poll_snapshot_release(snap);
        return -EBUSY;
    }
    nas_wait_io_clear(task);
    for(unsigned fd=0;fd<snap->count;fd++) {
        const struct nas_poll_watch *w=&snap->watches[fd];
        if(!w->valid)continue;
        uint16_t interest=0;
        if(w->events&(0x0001U|0x0002U|0x2000U))interest|=1U;
        if(w->events&0x0004U)interest|=4U;
        /* POLLERR/HUP are observable even with events=0. */
        if(!interest)interest=5U;
        nas_wait_io_arm(task,w->slot,interest,
                        (w->events&(0x0001U|0x0002U)) &&
                        (w->kind==FD_TTY || w->kind==FD_UART) &&
                        nas_tty_read_waitable());
    }
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
    static uint64_t next_alpine_poll_id;
    if(!snap->selected && task->pid && task->tgid==task->pid &&
       !strcmp(task->comm,"xfwm4") && next_alpine_poll_id!=UINT64_MAX) {
        snap->diag.id=++next_alpine_poll_id;
        snap->diag.pid=task->pid;
        snap->diag.armed_ns=nas_arch_monotonic_ns();
    }
#endif
    task->wait.poll_snapshot=snap;
    task->wait.poll_snapshot_release=nas_fs_poll_snapshot_release;
    return nas_wait_io_has_interest(task)?1:0;
}
int nas_fs_pselect_arm(uint64_t nfds,uint64_t readfds,
                       uint64_t writefds,uint64_t exceptfds) {
    struct nas_poll_snapshot *snap=nas_heap_alloc(sizeof(*snap));
    if(!snap)return -ENOMEM;
    int rc=select_import(snap,nfds,readfds,writefds,exceptfds,true);
    if(rc){nas_fs_poll_snapshot_release(snap);return rc;}
    return snapshot_arm(snap);
}
int nas_fs_poll_arm(uint64_t address,uint64_t nfds) {
    struct nas_poll_snapshot *snap=nas_heap_alloc(sizeof(*snap));
    if(!snap)return -ENOMEM;
    int rc=poll_import(snap,address,nfds,true);
    if(rc){nas_fs_poll_snapshot_release(snap);return rc;}
    return snapshot_arm(snap);
}
#ifdef NAS_EXPERIMENT_READY_STREAM_LATENCY
bool nas_fs_poll_stream_rx_ready(const struct nas_task *task) {
    const struct nas_poll_snapshot *snap=task->wait.poll_snapshot;
    if(!snap)return false; /* never guess from a legacy/fallback slot bitmap */
    for(unsigned i=0;i<snap->count;i++) {
        const struct nas_poll_watch *w=&snap->watches[i];
        if(w->valid && w->pinned && (w->events&0x0001U) &&
           nas_wait_stream_slot_has_rx(w->slot) &&
           (nas_fs_poll_description_task(w->slot,w->events,task)&0x0001U))
            return true;
    }
    return false;
}
#endif
bool nas_fs_poll_ready(const struct nas_task *task) {
    if(!task)return false;
    if(task->wait.poll_tty_read && nas_tty_poll_readable())return true;
    if(task->wait.poll_snapshot)
        return poll_snapshot_ready(task->wait.poll_snapshot,task);
    for(unsigned slot=0;slot<NAS_OPEN_FILE_LIMIT;slot++) {
        uint16_t events=0;
        if(nas_slot_mask_test(&task->wait.poll_interest_read,slot))events|=1U;
        if(nas_slot_mask_test(&task->wait.poll_interest_write,slot))events|=4U;
        if(!events)continue;
        /* ERR/HUP must wake waiters even if the original requested
         * direction cannot make forward progress (EPIPE/EOF on replay). */
        uint16_t ready=nas_fs_poll_description_task(slot,events,task);
        if(ready&(events|0x0018U))return true;
    }
    return false;
}
