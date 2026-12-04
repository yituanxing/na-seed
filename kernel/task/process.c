#include <stdint.h>
#include <stdbool.h>
#include "../errno.h"
#include "../task.h"
#include "../arch/arch.h"
#include "../arch/mmu.h"
#include "../fd.h"
#include "../mm/usercopy.h"
#include "../mm/vm.h"
#include "process.h"
#include "user_stack.h"
#include "wait_pid.h"
#include "rusage.h"
#include "../time/clock.h"
#include "sched.h"
#include "wait.h"
#include "futex_wait.h"
#include "ptrace.h"
#include "capability.h"
extern void nas_print(const char *);
extern void nas_dec(uint64_t);
extern void nas_hex(uint64_t);
static void proc_fail(const char *s) __attribute__((noreturn));
static void proc_fail(const char *s) { nas_print("[FAIL] M1 "); nas_print(s); nas_print("\n"); nas_arch_halt(); }
/* Linux task name is exactly 16 bytes including its NUL terminator.
 * Other prctl options must not quietly report success: they have separate
 * process-control semantics which are not yet implemented. */
uint64_t nas_process_prctl(uint64_t option,uint64_t arg) {
    struct nas_task *task=nas_current_task;
    if(option==7ULL) /* PR_GET_KEEPCAPS */
        return nas_cap_get_keepcaps(&task->credentials);
    if(option==8ULL) /* PR_SET_KEEPCAPS */
        return nas_cap_set_keepcaps(&task->credentials,arg);
    if(option==15ULL) { /* PR_SET_NAME */
        char name[16]={0};
        for(unsigned i=0;i<15;i++) {
            uint8_t c;
            if(!nas_user_read_bytes(arg+i,&c,1))return (uint64_t)-EFAULT;
            name[i]=(char)c;
            if(!c)break;
        }
        for(unsigned i=0;i<16;i++)task->comm[i]=name[i];
        return 0;
    }
    if(option==16ULL) /* PR_GET_NAME */
        return nas_user_write_bytes(arg,(const uint8_t *)task->comm,16)
            ? 0:(uint64_t)-EFAULT;
    return (uint64_t)-EINVAL;
}
/* A cooperative child-first fork; parent remains READY while child runs.
 * Once a child blocks on a pipe, another READY task runs and the blocked
 * syscall is completed later in its owner's address space. No timer
 * preemption, SMP, or independent kernel stack is claimed.
 */
/* One architecture-neutral process fork algorithm, with optional Linux
 * per-child TID setup. The original shared VM and scheduler algorithms
 * remain in charge; no RV-specific fork implementation is introduced. */
static uint64_t fork_common(uint64_t *frame, uint64_t child_tid) {
    struct nas_task *parent = nas_current_task;
    /* The child slot is copied from the parent, including its ARCH context.
     * Save LIVE user GPR/PC/SP/TLS and FPU BEFORE that copy, otherwise a
     * freshly booted task may still have a zero saved thread pointer.
     * This is critical on RV64: libc uses tp-relative stores immediately
     * after clone and zeroing tp causes a real U-mode store page fault.
     * This ordering is common to all architectures, not an RV workaround. */
    nas_arch_save_user_frame(parent, frame);
    nas_arch_save_fpu(parent);
    struct nas_task *child = nas_task_fork_slot();
    if (!child) return (uint64_t)-EAGAIN;
    child->mm=nas_mm_fork_cow(parent->mm);
    if (!child->mm) { nas_task_release(child); return (uint64_t)-ENOMEM; }
    if (!nas_task_hold_files(child)) proc_fail("fork dangling open-file slot");
    nas_arch_set_saved_return(parent,child->pid);
    nas_arch_set_saved_return(child,0);
    child->resume_valid=true;
    /* Linux's schedule_tail() stores CLONE_CHILD_SETTID in the CHILD's
     * running MM, just before returning to user mode. A bad or lazy user
     * pointer must not panic, fail a fork that already published a child,
     * or accidentally modify the parent's COW page. A one-shot SET address
     * must not be conflated with the independent exit-time CLEAR address. */
    child->thread_set_tid=child_tid;
    child->thread_clear_tid=child_tid;
    if(nas_ptrace_fork_created(parent,child,NAS_PTRACE_EVENT_FORK,frame))
        return nas_task_schedule(frame);
    nas_print("[PROC] fork parent="); nas_dec(parent->pid);
    nas_print(" child="); nas_dec(child->pid); nas_print("\n");
    return child->pid;
}
uint64_t nas_process_fork(uint64_t *frame) {
    return fork_common(frame,0);
}
uint64_t nas_process_fork_child_tid(uint64_t *frame,uint64_t child_tid) {
    if(!child_tid) return (uint64_t)-EFAULT;
    return fork_common(frame,child_tid);
}
/* Real shared root for CLONE_VM, parent suspended for CLONE_VFORK.
 * The parent retains page-table ownership; the child never reclaims it. */
uint64_t nas_process_vfork(uint64_t *frame, uint64_t child_stack) {
    struct nas_task *parent = nas_current_task;
    if (parent->vfork_child_pid) return (uint64_t)-EAGAIN;
    if (child_stack &&
        (child_stack >= USER_LIMIT || child_stack < 16 ||
         !nas_user_address_writable(child_stack-1) ||
         !nas_user_address_writable(child_stack-8)))
        return (uint64_t)-EFAULT;
    nas_arch_save_user_frame(parent, frame);
    nas_arch_save_fpu(parent);
    struct nas_task *child = nas_task_fork_slot();
    if (!child) return (uint64_t)-EAGAIN;
    /* Fork-slot currently snapshots the parent's complete Task. Vfork
     * does not request either TID operation; never inherit its one-shot
     * set address even if its parent was interrupted before first use. */
    child->thread_set_tid=0;
    child->mm=nas_mm_get(parent->mm);
    child->vfork_parent_pid = parent->pid;
    child->vfork_shared_vm = true;
    if (child_stack)
        nas_arch_context_set_user_sp(&child->arch, child_stack);
    if (!nas_task_hold_files(child))
        proc_fail("vfork dangling file description");
    nas_arch_set_saved_return(parent,child->pid);
    nas_arch_set_saved_return(child,0);
    child->resume_valid=true;
    parent->vfork_child_pid=child->pid;
    parent->resume_valid=true;
    parent->state=NAS_TASK_BLOCKED;
    /* A ptrace vfork event cannot complete the parent's syscall until
     * the child exits or execs, even if the tracer resumes the parent. */
    if(nas_ptrace_fork_created(parent,child,NAS_PTRACE_EVENT_VFORK,frame))
        (void)nas_task_schedule(frame);
    while(parent->vfork_child_pid) {
        parent->state=NAS_TASK_BLOCKED;
        parent->resume_valid=true;
        (void)nas_task_schedule(frame);
    }
    nas_print("[PROC] vfork parent="); nas_dec(parent->pid);
    nas_print(" child="); nas_dec(child->pid);
    nas_print(" shared VM\n");
    return child->pid;
}
void nas_process_vfork_release(void) {
    struct nas_task *child = nas_current_task;
    if (!child->vfork_parent_pid) return;
    struct nas_task *parent = nas_task_by_pid(child->vfork_parent_pid);
    if (!parent || parent->vfork_child_pid != child->pid ||
        parent->state != NAS_TASK_BLOCKED ||
        !parent->resume_valid || parent->wait.pending_valid)
        proc_fail("vfork parent ownership corrupted");
    parent->vfork_child_pid = 0;
    parent->state = NAS_TASK_READY;
    child->vfork_parent_pid = 0;
    child->vfork_shared_vm = false;
    nas_print("[PROC] vfork parent resumed pid="); nas_dec(parent->pid);
    nas_print("\n");
}
/* Linux rlimit64: report resource limits the kernel actually enforces.
 * Reasserting the exact existing limit is a genuine, side-effect-free
 * successful setrlimit (e.g. GnuPG disabling already-disabled core dumps).
 * Reject changes until the resource scheduler/FD/VM policy can enforce them. */
uint64_t nas_process_prlimit(uint64_t pid,uint64_t resource,
                             uint64_t new_addr,uint64_t old_addr) {
    /* All current NaSeed userspace tasks share the one real root UID.
     * The enforced resource limits below are kernel-wide constants:
     * read-only prlimit64 of an existing external PID exposes no private
     * mutable state. Linux permits this same-credential observation.
     * Once UID/ptrace access policy exists, centralize the new check there,
     * not in per-program syscall special cases. */
    if (pid && (pid>UINT32_MAX || !nas_task_by_pid(pid)))
        return (uint64_t)-ESRCH;
#ifdef NAS_ENABLE_M253_NONROOT_DAC
    /* Until a complete ptrace-based process-access check is available,
     * nonroot can only inspect its own resource limits. */
    if(pid && pid!=nas_current_task->pid &&
       nas_current_task->credentials.euid!=0)return (uint64_t)-EPERM;
#endif
    if (resource > 15) return (uint64_t)-EINVAL;
    uint64_t soft=UINT64_MAX, hard=UINT64_MAX;
    switch (resource) {
    case 3: soft=hard=NAS_USER_STACK_RESERVE_PAGES*4096ULL; break; /* RLIMIT_STACK */
    case 4: soft=hard=0; break;             /* RLIMIT_CORE: no dumps */
    case 6: soft=hard=NAS_TASK_LIMIT; break; /* RLIMIT_NPROC */
    case 7: soft=hard=NAS_FD_LIMIT; break; /* RLIMIT_NOFILE */
    case 8: soft=hard=0; break;             /* RLIMIT_MEMLOCK */
    case 13: case 14: soft=hard=0; break;   /* NICE/RTPRIO */
    default: break; /* No separate resource-limit policy. */
    }
    if (new_addr) {
        uint64_t requested[2];
        if (!nas_user_read_bytes(new_addr,(uint8_t *)requested,sizeof(requested)))
            return (uint64_t)-EFAULT;
        /* A true no-op is safe: it does not pretend to change a limit whose
         * accounting/enforcement has not been implemented.  This matters to
         * programs which explicitly set RLIMIT_CORE={0,0} at startup. */
        if (requested[0]!=soft || requested[1]!=hard)
            return (uint64_t)-EOPNOTSUPP;
    }
    if (old_addr) {
        const uint64_t pair[2]={soft,hard};
        if (!nas_user_write_bytes(old_addr,(const uint8_t *)pair,sizeof(pair)))
            return (uint64_t)-EFAULT;
    }
    return 0;
}

/* Linux64 non-PI robust-futex linked-list ABI. Linux's own kernel
 * documents these 3 native unsigned-long fields (list.next,
 * signed futex_offset, list_op_pending). Userspace owns the list.
 * No per-lock registration; no new ISA-specific implementation.
 *
 * Exit reads the dying thread's list inside the ACTIVE shared VM.
 * Never trust user-provided pointers, offsets or cyclic link chains.
 * This stage supports non-PI owner death; PI futex locking remains ENOSYS. */
#define NAS_ROBUST_HEAD_BYTES 24U
#define NAS_ROBUST_OWNER_MASK 0x3fffffffU
#define NAS_ROBUST_WAITERS 0x80000000U
#define NAS_ROBUST_OWNER_DIED 0x40000000U
#define NAS_ROBUST_WALK_LIMIT 2048U
uint64_t nas_process_set_robust_list(uint64_t head,uint64_t len) {
    if(len != NAS_ROBUST_HEAD_BYTES)return (uint64_t)-EINVAL;
    /* Linux stores a user pointer and validates the list when exiting.
     * NULL unregisters the robust list for this thread. */
    if(head>=USER_LIMIT && head)return (uint64_t)-EFAULT;
    nas_current_task->robust_list_head=head;
    return 0;
}
uint64_t nas_process_get_robust_list(uint64_t pid,uint64_t head_addr,
                                     uint64_t len_addr) {
    struct nas_task *task;
    if(!pid) task=nas_current_task;
    else {
        if(pid>UINT32_MAX)return (uint64_t)-ESRCH;
        task=nas_task_by_pid(pid);
        if(!task)return (uint64_t)-ESRCH;
        /* Only within-thread-group introspection is currently proven.
         * Never expose another process's pointer with a fake ptrace check. */
        if(task->tgid!=nas_current_task->tgid)return (uint64_t)-EPERM;
    }
    if(!head_addr || !len_addr || head_addr>USER_LIMIT-8 ||
       len_addr>USER_LIMIT-8 ||
       !nas_user_address_writable(head_addr) ||
       !nas_user_address_writable(head_addr+7) ||
       !nas_user_address_writable(len_addr) ||
       !nas_user_address_writable(len_addr+7))
        return (uint64_t)-EFAULT;
    if(!nas_user_write_u64(head_addr,task->robust_list_head) ||
       !nas_user_write_u64(len_addr,NAS_ROBUST_HEAD_BYTES))
        return (uint64_t)-EFAULT;
    return 0;
}
/* A raw node points at a robust_list.next field, NOT the futex word.
 * A signed futex_offset may be negative (musl/glibc mutex layout).
 * The low bit of a list link flags an unsupported PI entry: it must not
 * be mistaken for a regular futex, nor permit invalid memory access. */
static void robust_mark_owner_died(struct nas_task *thread,uint64_t node,
                                    int64_t offset,bool is_pi,bool pending_op) {
    if(is_pi || !node)return;
    uint64_t addr=node+(uint64_t)offset;
    if((offset>=0 && addr<node) || (offset<0 && addr>node) ||
       (addr&3U) || addr>USER_LIMIT-4)return;
    uint8_t word_bytes[4];
    if(!nas_user_read_bytes(addr,word_bytes,4))return;
    uint32_t word=(uint32_t)word_bytes[0] |
                 ((uint32_t)word_bytes[1]<<8) |
                 ((uint32_t)word_bytes[2]<<16) |
                 ((uint32_t)word_bytes[3]<<24);
    if((word&NAS_ROBUST_OWNER_MASK)!=(uint32_t)thread->pid) {
        /* Linux's pending-op exception: an unlocker, a woken waiter or
         * another thread may have released/reacquired this futex before
         * the dying waiter could re-arm FUTEX_WAITERS. When there is no
         * WAITERS bit, wake one more peer without changing OWNER_DIED.
         * Otherwise a remaining waiter can sleep forever on a free
         * futex (upstream Linux futex/core.c, 2026 robust-exit fix). */
        /* OWNER_DIED with TID==0 also needs the wake even when the old
         * WAITERS bit remains set (Linux state D). */
        if(pending_op && (!(word&NAS_ROBUST_OWNER_MASK) ||
                          !(word&NAS_ROBUST_WAITERS)))
            (void)nas_process_futex_wake(addr,1,UINT32_MAX);
        return;
    }
    uint32_t changed=(word&NAS_ROBUST_WAITERS)|NAS_ROBUST_OWNER_DIED;
    uint8_t updated[4]={(uint8_t)changed,(uint8_t)(changed>>8),
                        (uint8_t)(changed>>16),(uint8_t)(changed>>24)};
    if(!nas_user_write_bytes(addr,updated,4))return;
    if(word&NAS_ROBUST_WAITERS)
        (void)nas_process_futex_wake(addr,1,UINT32_MAX);
}
void nas_process_robust_exit(struct nas_task *thread) {
    if(!thread || !thread->robust_list_head)return;
    if(thread->mm!=nas_current_task->mm)
        proc_fail("robust list exit from unrelated page table");
    uint64_t head=thread->robust_list_head;
    thread->robust_list_head=0; /* never walk twice after deferred leader exit */
    uint64_t next=0,offbits=0,pending=0;
    if(head>USER_LIMIT-NAS_ROBUST_HEAD_BYTES ||
       !nas_user_read_u64(head,&next) ||
       !nas_user_read_u64(head+8,&offbits) ||
       !nas_user_read_u64(head+16,&pending))return;
    int64_t offset=(int64_t)offbits;
    uint64_t cursor=next;
    for(unsigned i=0;i<NAS_ROBUST_WALK_LIMIT;i++) {
        uint64_t node=cursor&~1ULL;
        if(!node || node==head || node>USER_LIMIT-8)break;
        uint64_t following=0;
        if(!nas_user_read_u64(node,&following))break;
        if(node!=(pending&~1ULL))
            robust_mark_owner_died(thread,node,offset,(cursor&1U)!=0,false);
        cursor=following;
    }
    if(pending)
        robust_mark_owner_died(thread,pending&~1ULL,offset,
                               (pending&1U)!=0,true);
}
void nas_process_clear_tid_for_exit(struct nas_task *thread) {
    if (!thread || !thread->thread_clear_tid) return;
    if (thread->mm != nas_current_task->mm)
        proc_fail("cross-VM clear_child_tid on thread-group exit");
    uint64_t tid_addr=thread->thread_clear_tid;
    /* Linux CLONE_CHILD_CLEARTID stores zero before FUTEX_WAKE in the
     * exiting group's shared userspace VM, including remote dying workers.
     * Linux mm_release() ignores a failed put_user and still issues the
     * futex wake: a userspace-supplied invalid/unmapped pointer must NEVER
     * bring down the kernel or leave a waiting peer blocked indefinitely. */
    thread->thread_clear_tid=0;
    static const uint8_t zero[4]={0,0,0,0};
    (void)nas_user_write_bytes(tid_addr,zero,sizeof(zero));
    (void)nas_process_futex_wake(tid_addr,1,UINT32_MAX);
}
/* First dispatch is the only place with the child's own MM installed and
 * before its first user instruction. Parent TID writes occur in the parent
 * before clone returns; CHILD_SETTID is deliberately independent of them.
 * A failed write (including a lazy page fault OOM) does not revoke the
 * already-created thread, matching the Linux schedule_tail() put_user. */
void nas_process_child_tid_first_dispatch(void) {
    struct nas_task *child=nas_current_task;
    if(!child || !child->thread_set_tid)return;
    uint64_t set_addr=child->thread_set_tid;
    child->thread_set_tid=0; /* consume once, even when usercopy faults */
    uint32_t tid=(uint32_t)child->pid;
    uint8_t value[4]={(uint8_t)tid,(uint8_t)(tid>>8),
                      (uint8_t)(tid>>16),(uint8_t)(tid>>24)};
    (void)nas_user_write_bytes(set_addr,value,sizeof(value));
}
/* Both execve and exit_group retire the noncaller, nonleader Tasks with
 * their shared old MM active. Keep exit_group's early futex cancellation;
 * execve's original ordering cancels the waiter inside nas_task_release. */
void nas_process_release_siblings(struct nas_task *caller,
                                  struct nas_task *leader,bool cancel_first) {
    for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
        struct nas_task *peer=nas_task_at(i);
        if(peer==caller || peer==leader || peer->state==NAS_TASK_FREE ||
           peer->tgid!=leader->tgid)continue;
        if(!peer->is_thread)proc_fail(cancel_first ?
            "exit_group crossed process boundary":"execve crossed process boundary");
        if(cancel_first)nas_futex_wait_cancel(peer);
        nas_process_robust_exit(peer);
        nas_process_clear_tid_for_exit(peer);
        peer->state=NAS_TASK_ZOMBIE;
        peer->resume_valid=false;
        nas_task_release(peer);
    }
}
/* execve succeeds atomically at the old-VM cleanup boundary. Threads
 * that did not request exec cease to exist; unlike exit_group, we DO
 * NOT signal the parent, close inherited files or create wait4 zombies.
 * Robust owner death and clear_child_tid run while the OLD root remains
 * installed. A replaced nonleader adopts the old TGID in exec.c. */
void nas_process_exec_quiesce_siblings(void) {
    struct nas_task *caller=nas_current_task;
    struct nas_task *leader=caller->group_leader;
    if(!leader || leader->tgid!=caller->tgid || leader->is_thread)
        proc_fail("execve thread-group owner invalid");
    nas_process_release_siblings(caller,leader,false);
    if(caller!=leader) {
        /* The original leader is replaced by this worker. It is NEVER
         * exposed as a zombie to parent wait4 during execve. */
        nas_process_robust_exit(leader);
        nas_process_clear_tid_for_exit(leader);
    }
}
void nas_process_clear_tid_on_exit(void) {
    nas_process_clear_tid_for_exit(nas_current_task);
}

/* Shared wait readiness used by both synchronous wait4 and the scheduler
 * blocked-syscall wake predicate. Stop/continue notifications are one-shot;
 * exit zombies take priority and are reclaimed only on successful wait4.
 */
bool nas_process_wait_owner(const struct nas_task *child,
                            const struct nas_task *waiter) {
    return child && waiter &&
        ((!child->is_thread && child->ppid==nas_task_process_pid(waiter)) ||
         (child->ptrace_tracer_pid && child->ptrace_tracer_pid==waiter->pid));
}
bool nas_process_waitable(const struct nas_task *child,uint64_t options,
                          const struct nas_task *waiter) {
    if(!nas_process_wait_owner(child,waiter))return false;
    bool is_tracer=child->ptrace_tracer_pid &&
                   child->ptrace_tracer_pid==waiter->pid;
    bool is_parent=!child->is_thread &&
                   child->ppid==nas_task_process_pid(waiter);
    if(child->state==NAS_TASK_ZOMBIE) {
        /* While a foreign tracer is attached, only that tracer receives
         * the first death observation. The real parent reaps later,
         * after the tracer has detached: otherwise its wait4 would
         * destroy the tracee slot before strace can inspect the exit. */
        if(child->ptrace_tracer_pid && !is_tracer)return false;
        return !child->group_exit_pending && (is_tracer||is_parent);
    }
    if(child->state==NAS_TASK_STOPPED && child->stop_report_pending) {
        /* An attached tracee's ptrace stop is PRIVATE to its tracer.
         * The original parent (even with WUNTRACED) must not steal
         * the event, which would leave the tracer blocked forever. */
        if(child->ptrace_tracer_pid)return is_tracer;
        return is_parent && (options&NAS_WAIT_UNTRACED)!=0;
    }
    if((options&NAS_WAIT_CONTINUED) && child->continue_report_pending)
        return is_parent;
    return false;
}
/* Linux RUSAGE_SELF/CHILDREN/THREAD use the scheduler's measured CPU time.
 * We have no reliable user-vs-kernel split yet; rusage.h advertises total
 * observed occupancy as utime and leaves unknown counters zero. */
uint64_t nas_process_getrusage(uint64_t who,uint64_t address) {
    const int64_t selector=(int64_t)who;
    if(selector!=0 && selector!=-1 && selector!=1)
        return (uint64_t)-EINVAL;
    if(!address)return (uint64_t)-EFAULT;
    /* Flush the currently running task before sampling its ledger. */
    nas_task_cpu_account_snapshot(0,0,0,0);
    struct nas_task *caller=nas_current_task;
    struct nas_task *leader=caller->group_leader;
    uint64_t cpu_ns=0;
    if(selector==1) {
        cpu_ns=caller->cpu_runtime_ns; /* RUSAGE_THREAD */
    } else if(selector==-1) {
        cpu_ns=leader->waited_children_cpu_ns; /* RUSAGE_CHILDREN */
    } else {
        cpu_ns=leader->exited_thread_cpu_ns; /* RUSAGE_SELF */
        for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
            const struct nas_task *t=nas_task_at(i);
            if(t->state!=NAS_TASK_FREE && t->tgid==caller->tgid)
                cpu_ns=nas_rusage_cpu_add(cpu_ns,t->cpu_runtime_ns);
        }
    }
    const struct nas_linux_rusage usage=nas_rusage_from_cpu_ns(cpu_ns);
    if(!nas_user_write_bytes(address,(const uint8_t *)&usage,sizeof(usage)))
        return (uint64_t)-EFAULT;
    return 0;
}
#define NAS_ID_ALL 0U
#define NAS_ID_PID 1U
#define NAS_ID_PGID 2U
#define NAS_ID_PIDFD 3U
#define NAS_WEXITED 4ULL
#define NAS_WSTOPPED 2ULL
#define NAS_WNOWAIT 0x01000000ULL
#define NAS_WAITID_OPTIONS (NAS_WAIT_NOHANG|NAS_WEXITED|NAS_WSTOPPED|\
                            NAS_WAIT_CONTINUED|NAS_WNOWAIT|NAS_WAIT_ALL)
enum child_event { CHILD_NONE, CHILD_EXITED, CHILD_STOPPED, CHILD_CONTINUED };
struct child_wait {
    struct nas_task *child;
    enum child_event event;
    bool have_child;
};
static bool wait_child_selected(const struct nas_task *child,
                                const struct nas_task *waiter,
                                bool waitid,uint64_t idtype,uint64_t id) {
    if(!child || child->state==NAS_TASK_FREE ||
       !nas_process_wait_owner(child,waiter))return false;
    if(!waitid)return nas_wait_pid_matches(id,child->pid,waiter->pgid,child->pgid);
    uint32_t value=(uint32_t)id;
    if(idtype==NAS_ID_PID)return value && child->pid==value;
    if(idtype==NAS_ID_PGID)return child->pgid==(value ? value : waiter->pgid);
    return idtype==NAS_ID_ALL;
}
/* Resolve Linux waitid(P_PIDFD, fd) through the shared open File.
 * Only real pidfds are accepted, and ordinary parent/tracer ownership
 * remains enforced by the preexisting PID child-selection logic. */
static int waitid_pidfd_target(const struct nas_task *waiter,
                                uint64_t fd_number,uint64_t *pid) {
    if(fd_number>=NAS_FD_LIMIT || !waiter || !waiter->fds)return -EBADF;
    const struct nas_fd_entry *entry=
        &waiter->fds->entries[(unsigned)fd_number];
    if(entry->kind==FD_CLOSED)return -EBADF;
    if(entry->kind!=FD_PIDFD)return -EINVAL;
    unsigned slot=entry->slot;
    if(!nas_file_slot_live(slot) ||
       !nas_open_files[slot].private.pidfd_target)return -EBADF;
    *pid=nas_open_files[slot].private.pidfd_target;
    return 0;
}
static enum child_event wait_child_event(const struct nas_task *child,
                                        const struct nas_task *waiter,
                                        bool waitid,uint64_t options) {
    uint64_t wait4_options=waitid ?
        ((options&NAS_WSTOPPED ? NAS_WAIT_UNTRACED : 0) |
         (options&(NAS_WAIT_CONTINUED|NAS_WAIT_ALL))) : options;
    if(!nas_process_waitable(child,wait4_options,waiter))return CHILD_NONE;
    if(child->state==NAS_TASK_ZOMBIE)
        return !waitid || (options&NAS_WEXITED) ? CHILD_EXITED : CHILD_NONE;
    if(child->state==NAS_TASK_STOPPED && child->stop_report_pending)
        return !waitid || (options&NAS_WSTOPPED) ? CHILD_STOPPED : CHILD_NONE;
    return !waitid || (options&NAS_WAIT_CONTINUED) ? CHILD_CONTINUED : CHILD_NONE;
}
static struct child_wait wait_find(const struct nas_task *waiter,bool waitid,
                                   uint64_t idtype,uint64_t id,uint64_t options) {
    struct child_wait result={0};
    for(unsigned slot=0;slot<NAS_TASK_LIMIT;slot++) {
        struct nas_task *child=nas_task_at(slot);
        if(!wait_child_selected(child,waiter,waitid,idtype,id))continue;
        result.have_child=true;
        result.event=wait_child_event(child,waiter,waitid,options);
        if(result.event!=CHILD_NONE) {
            result.child=child;
            break;
        }
    }
    return result;
}
bool nas_process_wait4_ready(const struct nas_task *waiter,uint64_t desired,
                             uint64_t options) {
    return wait_find(waiter,false,0,desired,options).child!=0;
}
bool nas_process_waitid_ready(const struct nas_task *waiter,uint64_t idtype,
                              uint64_t id,uint64_t options) {
    if(idtype==NAS_ID_PIDFD) {
        uint64_t selected_pid;
        /* If a sibling closes a shared FD while blocked, wake to report
         * EBADF instead of sleeping forever on the replaced descriptor. */
        if(waitid_pidfd_target(waiter,id,&selected_pid))return true;
        idtype=NAS_ID_PID;
        id=selected_pid;
    }
    return wait_find(waiter,true,idtype,id,options).child!=0;
}
static bool wait_copy_rusage(const struct nas_task *child,uint64_t rusage) {
    if(!rusage)return true;
    struct nas_linux_rusage usage=nas_rusage_from_cpu_ns(nas_rusage_cpu_add(
        child->cpu_runtime_ns,child->exited_thread_cpu_ns));
    return nas_user_write_bytes(rusage,(const uint8_t *)&usage,sizeof(usage));
}
static uint32_t wait_status(const struct nas_task *child,enum child_event event) {
    if(event==CHILD_EXITED)
        return child->termination_signal ? child->termination_signal :
               (child->exit_code&255U)<<8;
    if(event==CHILD_STOPPED)
        return ((child->stop_signal ? child->stop_signal : NAS_SIGSTOP)<<8)|0x7fU;
    return 0xffffU;
}
/* Consume only the already selected child after successful ABI copyout. */
static void wait_consume(struct nas_task *child,enum child_event event) {
    if(event==CHILD_EXITED) {
        nas_print("[PROC] wait4 reaped pid="); nas_dec(child->pid);
        nas_print(" status="); nas_dec(wait_status(child,event)); nas_print("\n");
        /* A tracer-only death leaves the zombie for the real parent.
         * A CLONE_THREAD death has no independent process parent. */
        if(child->is_thread) {
            nas_task_release(child);
        } else if(child->ppid!=nas_task_process_pid(nas_current_task)) {
            child->ptrace_tracer_pid=0;
        } else {
            struct nas_task *leader=nas_current_task->group_leader;
            uint64_t consumed=nas_rusage_cpu_add(child->cpu_runtime_ns,
                                                child->exited_thread_cpu_ns);
            consumed=nas_rusage_cpu_add(consumed,child->waited_children_cpu_ns);
            leader->waited_children_cpu_ns=nas_rusage_cpu_add(
                leader->waited_children_cpu_ns,consumed);
            nas_task_release(child);
        }
    } else if(event==CHILD_STOPPED) {
        child->stop_report_pending=false;
    } else {
        child->continue_report_pending=false;
    }
}
uint64_t nas_process_wait4(uint64_t desired, uint64_t status_addr,
                           uint64_t options, uint64_t rusage) {
    if(options&~NAS_WAIT_SUPPORTED)return (uint64_t)-EINVAL;
    struct child_wait selected=wait_find(nas_current_task,false,0,desired,options);
    struct nas_task *child=selected.child;
    if(!child)return selected.have_child ?
        ((options&NAS_WAIT_NOHANG) ? 0 : (uint64_t)-EOPNOTSUPP) :
        (uint64_t)-ECHILD;
    uint64_t pid=child->pid;
    if(status_addr) {
        uint32_t code=wait_status(child,selected.event);
        uint8_t bytes[4]={(uint8_t)code,(uint8_t)(code>>8),
                          (uint8_t)(code>>16),(uint8_t)(code>>24)};
        if(!nas_user_write_bytes(status_addr,bytes,sizeof(bytes)))
            return (uint64_t)-EFAULT;
    }
    if(!wait_copy_rusage(child,rusage))return (uint64_t)-EFAULT;
    wait_consume(child,selected.event);
    return pid;
}

/* Linux waitid is a separate ABI from wait4: success returns 0 with child
 * identity/status in siginfo_t, not the child's PID as a syscall result.
 * All three supported LP64 Linux targets use this 128-byte layout. */
struct nas_linux_child_siginfo {
    int32_t signo,error,code,padding0;
    int32_t pid,uid,status,padding1;
    int64_t utime,stime;
    uint8_t padding2[80];
};
_Static_assert(sizeof(struct nas_linux_child_siginfo)==128,
               "Linux LP64 waitid siginfo_t layout");

uint64_t nas_process_waitid(uint64_t idtype,uint64_t id,uint64_t infop,
                            uint64_t options,uint64_t rusage) {
    if(idtype>NAS_ID_PIDFD ||
       (options&~NAS_WAITID_OPTIONS) ||
       !(options&(NAS_WEXITED|NAS_WSTOPPED|NAS_WAIT_CONTINUED)))
        return (uint64_t)-EINVAL;
    if(!infop)return (uint64_t)-EFAULT;
    if(idtype==NAS_ID_PIDFD) {
        uint64_t selected_pid=0;
        int rc=waitid_pidfd_target(nas_current_task,id,&selected_pid);
        if(rc)return (uint64_t)(int64_t)rc;
        /* The existing PID selector still enforces real child/tracer
         * ownership, WNOWAIT and two-phase siginfo copyout. */
        idtype=NAS_ID_PID;
        id=selected_pid;
    }
    struct child_wait selected=wait_find(nas_current_task,true,idtype,id,options);
    struct nas_task *child=selected.child;
    if(child) {
        const bool zombie=selected.event==CHILD_EXITED;
        const bool stopped=selected.event==CHILD_STOPPED;
        struct nas_linux_child_siginfo info={0};
        info.signo=NAS_SIGCHLD;
        info.pid=(int32_t)child->pid;
#ifdef NAS_ENABLE_M253_NONROOT_DAC
        info.uid=(int32_t)child->credentials.ruid;
#else
        info.uid=0; /* The current kernel credential model is root-only. */
#endif
        if(zombie) {
            info.code=child->termination_signal ? 2 : 1; /* CLD_KILLED/EXITED */
            info.status=(int32_t)(child->termination_signal ?
                child->termination_signal : (child->exit_code&255U));
        } else if(stopped) {
            info.code=child->ptrace_tracer_pid ? 4 : 5; /* TRAPPED/STOPPED */
            info.status=(int32_t)(child->stop_signal ?
                child->stop_signal : NAS_SIGSTOP);
        } else {
            info.code=6; /* CLD_CONTINUED */
            info.status=NAS_SIGCONT;
        }
        /* Two-phase commit: failed copyout cannot consume the event. */
        if(!nas_user_write_bytes(infop,(const uint8_t *)&info,sizeof(info)))
            return (uint64_t)-EFAULT;
        if(!wait_copy_rusage(child,rusage))return (uint64_t)-EFAULT;
        if(!(options&NAS_WNOWAIT))wait_consume(child,selected.event);
        return 0;
    }
    if(!selected.have_child)return (uint64_t)-ECHILD;
    if(!(options&NAS_WAIT_NOHANG))return (uint64_t)-EOPNOTSUPP;
    const struct nas_linux_child_siginfo empty={0};
    return nas_user_write_bytes(infop,(const uint8_t *)&empty,sizeof(empty))
        ? 0:(uint64_t)-EFAULT;
}


/* A bounded single-CPU Linux thread group: the ISA decoder accepts the
 * precise musl/glibc pthread and observed Go shared-thread clone flags.
 * The VM and FD table are truly
 * shared, while user stack, TLS, TID and trap/FPU registers are task-local.
 * No clone of another ISA backend or special application code exists. */
uint64_t nas_process_clone_thread(uint64_t *frame,uint64_t stack,
                                 uint64_t parent_tid,uint64_t child_tid,
                                 uint64_t tls,uint64_t flags) {
    struct nas_task *parent=nas_current_task;
    const bool set_tls=(flags & 0x00080000ULL)!=0; /* CLONE_SETTLS */
    const bool parent_settid=(flags & 0x00100000ULL)!=0;
    const bool child_cleartid=(flags & 0x00200000ULL)!=0;
    /* Only stack/TLS affect whether a runnable child can be constructed.
     * Linux ignores put_user faults for PARENT_SETTID/CHILD_SETTID; their
     * pointers must not be treated as transaction-aborting prerequisites. */
    if (!stack || stack>=USER_LIMIT || (set_tls && tls>=USER_LIMIT) || stack<16 ||
        !nas_user_address_writable(stack-8))return (uint64_t)-EFAULT;
    nas_arch_save_user_frame(parent,frame);
    nas_arch_save_fpu(parent);
    struct nas_task *child=nas_task_fork_slot();
    if (!child)return (uint64_t)-EAGAIN;
    child->tgid=parent->tgid;
    child->is_thread=true;
    /* Linux clone with shared VM (without vfork) starts with no alternate
     * signal stack, despite inheriting the shared signal dispositions. */
    child->signal_stack_sp=0;
    child->signal_stack_size=0;
    child->signal_stack_enabled=false;
    child->ppid=parent->ppid;
    child->group_leader=parent->group_leader;
    nas_files_put(child->files); /* cloned table never held description refs */
    child->files=nas_files_get(parent->files);
    child->fds=&child->files->table;
    child->mm=nas_mm_get(parent->mm);
    /* musl pthread CLONE_FS and CLONE_SIGHAND share resource identities. */
    nas_fs_context_put(child->fs);
    child->fs=nas_fs_context_get(parent->fs);
    nas_sighand_put(child->sighand);
    child->sighand=nas_sighand_get(parent->sighand);
    /* Thread-local pending_signals stays empty; process-directed pending
     * survives a dead group leader and is shared by every live TID. */
    nas_signal_group_put(child->signal_group);
    child->signal_group=nas_signal_group_get(parent->signal_group);
    nas_arch_context_set_user_sp(&child->arch,stack);
    /* fork_slot copied the parent's architecture context, including TLS.
     * Go on AArch64 omits CLONE_SETTLS and passes a non-TLS arg4; preserve
     * the inherited register. On x86 Go provides real TLS via SETTLS. */
    if(set_tls)nas_arch_context_set_tls(&child->arch,tls);
    /* Neither pthread nor observed Go clone masks request CHILD_SETTID.
     * CLONE_CHILD_CLEARTID is independent of the pointer's nonzero value. */
    child->thread_set_tid=0;
    child->thread_clear_tid=child_cleartid ? child_tid : 0;
    uint32_t tid=(uint32_t)child->pid;
    uint8_t value[4]={(uint8_t)tid,(uint8_t)(tid>>8),
                      (uint8_t)(tid>>16),(uint8_t)(tid>>24)};
    /* CLONE_PARENT_SETTID is best effort in the parent MM; the child's
     * independent CLONE_CHILD_SETTID is written on first dispatch. Do not
     * return an error after publishing a runnable child (ghost process). */
    if(parent_settid && parent_tid)
        (void)nas_user_write_bytes(parent_tid,value,sizeof(value));
    nas_arch_set_saved_return(parent,child->pid);
    nas_arch_set_saved_return(child,0);
    child->resume_valid=true;
    if(nas_ptrace_fork_created(parent,child,NAS_PTRACE_EVENT_CLONE,frame))
        return nas_task_schedule(frame);
    nas_print("[THREAD] clone tid=");nas_dec(child->pid);
    nas_print(" tgid=");nas_dec(child->tgid);nas_print("\n");
    return child->pid;
}
#ifdef NASEED_SYSCALL_TRACE
static unsigned futex_trace_count;
static void futex_debug(const char *act,uint64_t addr,uint64_t val,uint64_t ret) {
    if(futex_trace_count++>700)return;
    nas_print("[FUTEX] "); nas_print(act);
    nas_print(" tid=");nas_dec(nas_current_task->pid);
    nas_print(" addr=");nas_hex(addr);
    nas_print(" val=");nas_hex(val);
    nas_print(" result=");nas_dec(ret);
    nas_print("\n");
}
#else
#define futex_debug(a,b,c,d) ((void)0)
#endif
unsigned nas_process_futex_wake(uint64_t uaddr,unsigned max,uint32_t mask) {
    unsigned n=nas_futex_wait_wake(nas_current_task->mm,uaddr,max,mask);
    futex_debug("wake",uaddr,max,n);
    return n;
}
/* Linux futex word ABI is a native aligned 32-bit user value, on each ISA.
 * WAIT and WAIT_BITSET are truly blocking in shared single-CPU scheduler.
 * Unsupported PI/requeue/robust operations return ENOSYS, never success. */
/* Original futex wait C continuation resumes here after wake or timeout. */
static uint64_t futex_wait_finish(struct nas_task *task) {
    return task->wait.futex_woken ? 0 : (uint64_t)-ETIMEDOUT;
}
uint64_t nas_process_futex(uint64_t *frame,uint64_t addr,uint64_t op,
                           uint64_t val,uint64_t timeout,uint64_t addr2,
                           uint64_t val3) {
    if ((addr&3U) || addr>USER_LIMIT-4)return (uint64_t)-EINVAL;
    uint64_t command=op&127U;
    if(op & ~(uint64_t)(127U|128U|256U))return (uint64_t)-EINVAL;
    if((op&256U) && command!=9U)return (uint64_t)-ENOSYS;
    /* Linux FUTEX_REQUEUE / FUTEX_CMP_REQUEUE: argument 4 is a COUNT,
     * NOT a userspace timespec. musl's pthread condvar release uses
     * FUTEX_REQUEUE|PRIVATE with (wake=0,requeue=1,target=mutex).
     * A woken waiter completes its original WAIT with success; a
     * transferred waiter stays parked until the target mutex wakes it.
     * Non-PI queue transfer is process/VM scoped, not an invented wake. */
    if(command==3U || command==4U) {
        if((addr2&3U) || addr2>USER_LIMIT-4)return (uint64_t)-EINVAL;
        uint8_t source[4],destination[4];
        /* A valid futex word may live in a not-yet-faulted VMA.  Use the
         * same fault-aware path as FUTEX_WAIT before mutating wait queues. */
        if(!nas_user_read_bytes(addr,source,sizeof(source)) ||
           !nas_user_read_bytes(addr2,destination,sizeof(destination)))
            return (uint64_t)-EFAULT;
        if(command==4U) {
            uint32_t word=(uint32_t)source[0]|((uint32_t)source[1]<<8)|
                          ((uint32_t)source[2]<<16)|((uint32_t)source[3]<<24);
            if(word!=(uint32_t)val3)return (uint64_t)-EAGAIN;
        }
        unsigned nwake=val>NAS_TASK_LIMIT?NAS_TASK_LIMIT:(unsigned)val;
        unsigned nmove=timeout>NAS_TASK_LIMIT?NAS_TASK_LIMIT:(unsigned)timeout;
        unsigned woke=nas_process_futex_wake(addr,nwake,UINT32_MAX);
        unsigned moved=nas_futex_wait_requeue(nas_current_task->mm,
                                               addr,addr2,nmove);
        futex_debug("requeue",addr,addr2,((uint64_t)woke<<32)|moved);
        return woke+moved;
    }
    if(command==1U || command==10U) {
        uint32_t mask=command==10U?(uint32_t)val3:UINT32_MAX;
        if(!mask)return (uint64_t)-EINVAL;
        uint8_t word[4];
        if(!nas_user_read_bytes(addr,word,sizeof(word)))
            return (uint64_t)-EFAULT;
        unsigned n=val>NAS_TASK_LIMIT?NAS_TASK_LIMIT:(unsigned)val;
        return nas_process_futex_wake(addr,n,mask);
    }
    if(command!=0U && command!=9U)return (uint64_t)-ENOSYS;
    uint32_t mask=command==9U?(uint32_t)val3:UINT32_MAX;
    if(!mask)return (uint64_t)-EINVAL;
    uint8_t bytes[4];
    if(!nas_user_read_bytes(addr,bytes,4))return (uint64_t)-EFAULT;
    uint32_t word=(uint32_t)bytes[0]|((uint32_t)bytes[1]<<8)|
                  ((uint32_t)bytes[2]<<16)|((uint32_t)bytes[3]<<24);
    if(word!=(uint32_t)val) {futex_debug("mismatch",addr,val,word);return (uint64_t)-EAGAIN;}
    futex_debug("wait",addr,val,op);
    nas_current_task->wait.deadline_active=false;
    if(timeout) {
        uint64_t sec,nsec,ns;
        if(timeout>USER_LIMIT-16 ||
           !nas_user_read_u64(timeout,&sec) ||
           !nas_user_read_u64(timeout+8,&nsec))
            return (uint64_t)-EFAULT;
        if(!nas_time_duration_ns(sec,nsec,&ns))return (uint64_t)-EINVAL;
        uint64_t now=nas_arch_monotonic_ns();
        if(command==9U) { /* absolute CLOCK_MONOTONIC / REALTIME */
            if(op&256U) {
                uint64_t epoch;
                if(!nas_time_realtime_ns(&epoch))return (uint64_t)-EOPNOTSUPP;
                ns=ns>epoch?ns-epoch:0;
                ns=nas_time_add_deadline(now,ns);
            }
            if(ns<=now)return (uint64_t)-ETIMEDOUT;
        }else{
            if(!ns)return (uint64_t)-ETIMEDOUT;
            ns=nas_time_add_deadline(now,ns);
        }
        nas_current_task->wait.deadline_ns=ns;
        nas_current_task->wait.deadline_active=true;
    }
    nas_current_task->wait.futex_addr=addr;
    nas_current_task->wait.futex_mask=mask;
    nas_current_task->wait.futex_woken=false;
    if(!nas_futex_wait_arm(nas_current_task))return (uint64_t)-ENOMEM;
#ifdef NAS_DIAG_VOID_XFWM_WAIT
    nas_futex_diag_begin(nas_current_task,op,(uint32_t)val);
#endif
    return nas_task_block(frame,NAS_SC_futex,addr,op,val,timeout,
                          futex_wait_finish);
}
