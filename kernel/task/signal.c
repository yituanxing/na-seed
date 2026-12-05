#include <stdint.h>
#include "../errno.h"
#include "../task.h"
#include "../fd.h"
#include "../mm/usercopy.h"
#include "signal.h"
#include "../arch/arch.h"
#include "../arch/mmu.h"
#include "../arch/abi.h"
#include "../task/sched.h"
#include "../panic.h"

#if defined(__x86_64__) && defined(NAS_ENABLE_M191_ALPINE_ROOT)
/* The normal x86 syscall entry already retains a bounded 64-call ring.
 * An APK timeout can inspect it without enabling serial-heavy tracing. */
extern void nas_x86_debug_recent_syscalls(uint64_t pid);
#endif

/* Linux UAPI asm-generic signal.h constants for LP64. 0x40000000 is
 * SA_NODEFER, NOT SA_RESETHAND (0x80000000). All three ISAs share them. */
#define NAS_SA_NODEFER UINT64_C(0x40000000)
#define NAS_SA_RESETHAND UINT64_C(0x80000000)
#define NAS_UNMASKABLE ((1ULL<<8) | (1ULL<<18))

/* Linux's LP64 stack_t wire format, shared by x86-64, RISC-V and ARM64.
 * A signal stack is per TID; saved signal dispositions remain per sighand.
 * SS_AUTODISARM is intentionally rejected until switching away from signal
 * handlers is supported, never reported as a feature that silently fails. */

uint32_t nas_signal_altstack_flags(const struct nas_task *task,
                                  uint64_t user_sp) {
    if(!task->signal_stack_enabled)return NAS_SS_DISABLE;
    if(user_sp>=task->signal_stack_sp &&
       user_sp-task->signal_stack_sp<task->signal_stack_size)
        return NAS_SS_ONSTACK;
    return 0;
}

struct nas_sigaltstack_wire nas_signal_stack_snapshot(const struct nas_task *task,
                                                       uint64_t user_sp) {
    return (struct nas_sigaltstack_wire){
        .sp=task->signal_stack_sp,.flags=nas_signal_altstack_flags(task,user_sp),
        .size=task->signal_stack_size
    };
}

uint64_t nas_signal_handler_stack_top(const struct nas_task *task,
                                     uint64_t user_sp,uint64_t action_flags) {
    if((action_flags&NAS_SA_ONSTACK) && task->signal_stack_enabled &&
       nas_signal_altstack_flags(task,user_sp)!=NAS_SS_ONSTACK)
        return task->signal_stack_sp+task->signal_stack_size;
    return user_sp;
}

uint64_t nas_signal_sigaltstack(uint64_t new_ptr,uint64_t old_ptr) {
    struct nas_task *task=nas_current_task;
    struct nas_sigaltstack_wire incoming={0};
    if(new_ptr && !nas_user_read_bytes(new_ptr,(uint8_t *)&incoming,
                                      sizeof(incoming)))return (uint64_t)-EFAULT;
    uint64_t user_sp=nas_arch_signal_user_sp();
    uint32_t state=nas_signal_altstack_flags(task,user_sp);
    if(new_ptr) {
        /* Linux forbids changing a stack while the thread executes on it.
         * SS_ONSTACK is only a status bit returned by an old-stack query,
         * not a valid flag for registering a new alternate stack. */
        if(state==NAS_SS_ONSTACK)return (uint64_t)-EPERM;
        if(incoming.flags!=0 && incoming.flags!=NAS_SS_DISABLE)
            return (uint64_t)-EINVAL;
        if(incoming.flags!=NAS_SS_DISABLE) {
            if(incoming.size<nas_arch_signal_min_altstack())
                return (uint64_t)-ENOMEM;
            if(!incoming.sp || incoming.sp>=USER_LIMIT ||
               incoming.size>USER_LIMIT-incoming.sp)
                return (uint64_t)-ENOMEM;
        }
    }
    if(old_ptr) {
        struct nas_sigaltstack_wire previous=nas_signal_stack_snapshot(task,user_sp);
        if(!nas_user_write_bytes(old_ptr,(const uint8_t *)&previous,
                                 sizeof(previous)))return (uint64_t)-EFAULT;
    }
    if(new_ptr) {
        task->signal_stack_enabled=(incoming.flags!=NAS_SS_DISABLE);
        task->signal_stack_sp=task->signal_stack_enabled?incoming.sp:0;
        task->signal_stack_size=task->signal_stack_enabled?incoming.size:0;
    }
    return 0;
}

/* Shared signal lifecycle. Hardware-specific sigframe assembly is confined
 * to the three native backends below; disposition and mask decisions must
 * agree across all user-visible entry, fork, TTY and pipe paths. */
static bool terminating_default(unsigned sig) {
    return sig==NAS_SIGHUP || sig==NAS_SIGINT || sig==NAS_SIGQUIT ||
           sig==NAS_SIGABRT || sig==NAS_SIGALRM ||
           sig==NAS_SIGKILL ||
           sig==NAS_SIGPIPE || sig==NAS_SIGTERM ||
           sig==NAS_SIGUSR1 || sig==NAS_SIGUSR2;
}
static bool ignored_default(unsigned sig) {
    /* An explicit SIGCHLD can be caught or read from signalfd when masked,
     * but a normal unblocked SIG_DFL SIGCHLD never terminates the parent.
     * Linux also ignores an uncaught SIGWINCH: changing terminal geometry
     * must not terminate the original SSH session or shell. */
    return sig==NAS_SIGCHLD || sig==NAS_SIGWINCH;
}
enum signal_delivery { SIGNAL_UNSUPPORTED, SIGNAL_DISCARD,
                       SIGNAL_QUEUE, SIGNAL_TERMINATE };
/* One decision for kill()'s TGID-pending and tgkill()'s TID-pending paths.
 * Unsupported *default* actions must fail, while installed handlers and
 * masks retain real pending ownership without fabricating a user sigframe. */
static enum signal_delivery signal_delivery_for(const struct nas_task *task,
                                                unsigned sig) {
    if(sig==NAS_SIGKILL)return SIGNAL_TERMINATE;
    const uint64_t disposition=task->sighand->actions[sig][0];
    if(disposition==1)return SIGNAL_DISCARD;
    if(disposition>1 || (task->blocked_signals&(1ULL<<(sig-1))))
        return SIGNAL_QUEUE;
    if(ignored_default(sig))return SIGNAL_DISCARD;
    return terminating_default(sig) ? SIGNAL_TERMINATE : SIGNAL_UNSUPPORTED;
}
/* Linux standard signals have TWO ownership domains. tgkill/pthread_kill
 * enqueue per-TID; kill/TTY/child-exit enqueue once per process. A shared
 * bit must remain eligible for any unmasked sibling, not be stranded on the
 * TID that happened to be preferred when the signal was generated. */
static uint64_t signal_pending_union(const struct nas_task *task) {
    return task->pending_signals |
           (task->signal_group ? task->signal_group->pending : 0);
}
static void signal_queue_process_origin(struct nas_task *task,unsigned signo,
                                        uint32_t sender_pid,uint32_t sender_uid,
                                        int32_t code) {
    if(!task->signal_group || !task->signal_group->refs)
        nas_fail("process signal without group owner");
    uint64_t bit=1ULL<<(signo-1);
    if(!(task->signal_group->pending&bit))
        task->signal_group->origin[signo]=(struct nas_signal_origin){
            .pid=sender_pid,.uid=sender_uid,.code=code
        };
    task->signal_group->pending|=bit;
}
static void signal_queue_process(struct nas_task *task,unsigned signo) {
    signal_queue_process_origin(task,signo,0,0,128); /* SI_KERNEL */
}
void nas_signal_fill_siginfo(const struct nas_task *task,unsigned signo,
                              uint32_t wire[32]) {
    if(!task || !wire || signo<1 || signo>64)return;
    uint64_t bit=1ULL<<(signo-1);
    const struct nas_signal_origin *sender=NULL;
    if(task->pending_signals&bit)sender=&task->thread_signal_origin[signo];
    else if(task->signal_group && (task->signal_group->pending&bit))
        sender=&task->signal_group->origin[signo];
    wire[0]=signo;
    if(task->signal_sync_info_valid && task->signal_sync_signo==signo) {
        /* Linux LP64 _sigfault: si_code@8, si_addr@16. Non-fault
         * SI_USER/SI_TKILL sender-pid unions remain unchanged. */
        wire[2]=(uint32_t)task->signal_sync_code;
        wire[4]=(uint32_t)task->signal_sync_address;
        wire[5]=(uint32_t)(task->signal_sync_address>>32);
        return;
    }
    if(sender) {
        wire[2]=(uint32_t)sender->code;
        wire[4]=sender->pid;
        wire[5]=sender->uid;
    }
    if(signo==NAS_SIGCHLD && task->signal_group &&
       !(task->pending_signals&bit)) {
        wire[2]=(uint32_t)task->signal_group->sigchld_code;
        wire[4]=task->signal_group->sigchld_pid;
        wire[6]=task->signal_group->sigchld_status;
    }
}
static void signal_consume_one(struct nas_task *task,uint64_t bit) {
    unsigned signo=(unsigned)__builtin_ctzll(bit)+1U;
    if(task->pending_signals&bit) {
        task->pending_signals&=~bit;
        task->thread_signal_origin[signo]=(struct nas_signal_origin){0};
    } else if(task->signal_group) {
        task->signal_group->pending&=~bit;
        task->signal_group->origin[signo]=(struct nas_signal_origin){0};
    }
}
bool nas_signal_signalfd_ready(const struct nas_task *task,uint64_t mask) {
    return task && (signal_pending_union(task)&mask&task->blocked_signals)!=0;
}
unsigned nas_signal_signalfd_take(struct nas_task *task,uint64_t mask,
                                  struct nas_signalfd_event *event) {
    if(!task)return 0;
    uint64_t ready=signal_pending_union(task)&mask&task->blocked_signals;
    for(unsigned sig=1;sig<=64;sig++) {
        uint64_t bit=1ULL<<(sig-1);
        if(ready&bit) {
            if(event) {
                uint32_t info[32]={0};
                nas_signal_fill_siginfo(task,sig,info);
                *event=(struct nas_signalfd_event){
                    .signo=sig,.pid=info[4],.code=(int32_t)info[2]
                };
                if(sig==NAS_SIGCHLD && task->signal_group) {
                    event->pid=task->signal_group->sigchld_pid;
                    event->status=task->signal_group->sigchld_status;
                    event->code=task->signal_group->sigchld_code;
                }
            }
            signal_consume_one(task,bit);
            return sig;
        }
    }
    return 0;
}
static unsigned first_default_pending(const struct nas_task *task,
                                      uint64_t mask) {
    uint64_t ready=signal_pending_union(task) & ~mask;
    for(unsigned sig=1;sig<=64;sig++)
        if((ready & (1ULL<<(sig-1))) && terminating_default(sig) &&
           task->sighand->actions[sig][0]==0)
            return sig;
    return 0;
}
uint64_t nas_signal_action(uint64_t signum,uint64_t incoming,
                           uint64_t previous,uint64_t size) {
    if(size!=8 || signum<1 || signum>64)return (uint64_t)-EINVAL;
    if(incoming && (signum==NAS_SIGKILL || signum==NAS_SIGSTOP))
        return (uint64_t)-EINVAL;
    uint64_t action[4]={0};
    /* Linux asm-generic RV64 has NO sa_restorer field: kernel rt_sigaction
     * is handler/flags/sigmask (24 bytes). x86/ARM64 have 4 words with
     * a native restorer. Canonical in-kernel order remains H/F/R/M. */
#if defined(__riscv) && __riscv_xlen==64
    uint64_t rv_wire[3]={0};
    if(incoming) {
        if(!nas_user_read_bytes(incoming,(uint8_t *)rv_wire,sizeof(rv_wire)))
            return (uint64_t)-EFAULT;
        action[0]=rv_wire[0];action[1]=rv_wire[1];
        action[2]=0;action[3]=rv_wire[2];
    }
    if(previous) {
        uint64_t old[3]={
            nas_current_task->sighand->actions[signum][0],
            nas_current_task->sighand->actions[signum][1],
            nas_current_task->sighand->actions[signum][3],
        };
        if(!nas_user_write_bytes(previous,(const uint8_t *)old,sizeof(old)))
            return (uint64_t)-EFAULT;
    }
#else
    /* Copy before mutation to make overlapping userspace buffers safe. */
    if(incoming && !nas_user_read_bytes(incoming,(uint8_t *)action,32))
        return (uint64_t)-EFAULT;
    if(previous &&
       !nas_user_write_bytes(previous,
           (const uint8_t *)nas_current_task->sighand->actions[signum],32))
        return (uint64_t)-EFAULT;
#endif
    if(incoming) {
        /* SA_ONSTACK is an action attribute even when the calling thread
         * has no alternate stack. Linux falls back to its normal stack in
         * that case; the native signal-frame owner selects the actual SP. */
        action[3] &= ~NAS_UNMASKABLE;
        for(unsigned i=0;i<4;i++)
            nas_current_task->sighand->actions[signum][i]=action[i];
        if(action[0]==1) { /* SIG_IGN discards group + EVERY thread copy */
            struct nas_task *self=nas_current_task;
            uint64_t bit=1ULL<<(signum-1);
            if(self->signal_group)self->signal_group->pending &= ~bit;
            for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
                struct nas_task *peer=nas_task_at(i);
                if(peer && peer->state!=NAS_TASK_FREE &&
                   peer->tgid==self->tgid) {
                    peer->pending_signals &= ~bit;
                    peer->signal_force_deliver &= ~bit;
                }
            }
        }
    }
    return 0;
}
uint64_t nas_signal_pending(uint64_t destination,uint64_t size) {
    if(size!=8)return (uint64_t)-EINVAL;
    return nas_user_write_u64(destination,
        signal_pending_union(nas_current_task) & nas_current_task->blocked_signals)
        ? 0:(uint64_t)-EFAULT;
}

/* rt_sigtimedwait (sigwaitinfo is its libc wrapper): the wait set is a
 * syscall-entry snapshot of the Linux 8-byte kernel sigset_t. Both pending
 * ownership domains are visible, with thread-private signals consumed first.
 * Never discard a pending signal when writing an optional siginfo faults.
 * The present standard-signal queues retain signo rather than sender data;
 * the 128-byte LP64 siginfo reports the signo and zero-initialized fields. */
bool nas_signal_timedwait_ready(const struct nas_task *task,uint64_t mask) {
    return task && (signal_pending_union(task) & mask & ~NAS_UNMASKABLE)!=0;
}
uint64_t nas_signal_timedwait_consume(uint64_t mask,uint64_t info) {
    struct nas_task *task=nas_current_task;
    uint64_t ready=signal_pending_union(task) & mask & ~NAS_UNMASKABLE;
    if(!ready)return (uint64_t)-EAGAIN;
    unsigned signo=(unsigned)__builtin_ctzll(ready)+1;
    if(info) {
        uint32_t siginfo[32]={0};
        nas_signal_fill_siginfo(task,signo,siginfo);
        if(!nas_user_write_bytes(info,(const uint8_t *)siginfo,sizeof(siginfo)))
            return (uint64_t)-EFAULT;
    }
    signal_consume_one(task,1ULL<<(signo-1));
    return signo;
}
uint64_t nas_signal_procmask(uint64_t how,uint64_t set,
                             uint64_t previous,uint64_t size,uint64_t *frame) {
    if(size!=8)return (uint64_t)-EINVAL;
    uint64_t newbits=0;
    struct nas_task *task=nas_current_task;
    if(set && !nas_user_read_u64(set,&newbits))return (uint64_t)-EFAULT;
    uint64_t mask=task->blocked_signals;
    if(set) {
        if(how==0)mask |= newbits; /* SIG_BLOCK */
        else if(how==1)mask &= ~newbits; /* SIG_UNBLOCK */
        else if(how==2)mask=newbits; /* SIG_SETMASK */
        else return (uint64_t)-EINVAL;
        mask &= ~NAS_UNMASKABLE; /* SIGKILL, SIGSTOP unmaskable */
    }
    if(previous && !nas_user_write_u64(previous,task->blocked_signals))
        return (uint64_t)-EFAULT;
    if(set) {
        task->blocked_signals=mask;
        unsigned signum=first_default_pending(task,mask);
        if(signum) {
            signal_consume_one(task,1ULL<<(signum-1));
            nas_sched_thread_group_exit(0,signum);
            return nas_task_schedule(frame);
        }
    }
    return 0;
}

/* Thread-directed Linux signal ABI: exact TID targeting with TGID
 * verification. Masked/caught signals are queued for ONLY that thread;
 * default-fatal disposition terminates the WHOLE Linux thread group.
 * Never inspect another task's userspace pointers before installing
 * its actual page-table root, including futex/robust TID cleanup. */
static uint64_t signal_send_thread(uint64_t raw_tgid,uint64_t raw_tid,
                                    uint64_t signo,uint64_t *frame,
                                    bool verify_tgid) {
    int64_t tid=(int64_t)(int32_t)(uint32_t)raw_tid;
    int64_t tgid=(int64_t)(int32_t)(uint32_t)raw_tgid;
    if(tid<=0 || (verify_tgid && tgid<=0))return (uint64_t)-EINVAL;
    if(signo>64)return (uint64_t)-EINVAL;
    struct nas_task *target=nas_task_by_pid((uint64_t)tid);
    if(!target || target->state==NAS_TASK_ZOMBIE ||
       (verify_tgid && target->tgid!=(uint64_t)tgid))
        return (uint64_t)-ESRCH;
#ifdef NAS_ENABLE_M253_NONROOT_DAC
    /* signal 0 also checks permission and must not leak a false success. */
    if(!nas_cred_can_signal(&nas_current_task->credentials,
                            &target->credentials,
                            signo==NAS_SIGCONT && nas_current_task->sid==target->sid))
        return (uint64_t)-EPERM;
#endif
    if(!signo)return 0;
    /* BusyBox PID 1 blocks SIGTERM/SIGUSR1/SIGUSR2 and consumes them via
     * sigtimedwait() to run its original shutdown actions. Preserve PID 1's
     * immunity to default-fatal/unmaskable signals, but do not reject
     * signals that its own signal mask or handler explicitly accepts. */
    if(target->tgid==1 &&
       signal_delivery_for(target,(unsigned)signo)!=SIGNAL_QUEUE)
        return (uint64_t)-EPERM;
    if(signo==NAS_SIGSTOP || signo==NAS_SIGCONT)
        return nas_signal_kill(target->tgid,signo,frame);
    switch(signal_delivery_for(target,(unsigned)signo)) {
    case SIGNAL_UNSUPPORTED:return (uint64_t)-EOPNOTSUPP;
    case SIGNAL_DISCARD:return 0;
    case SIGNAL_QUEUE: {
        uint64_t bit=1ULL<<(signo-1);
        if(!(target->pending_signals&bit))
            target->thread_signal_origin[signo]=(struct nas_signal_origin){
                .pid=(uint32_t)nas_current_task->tgid,
                .uid=nas_current_task->credentials.ruid,
                .code=-6 /* SI_TKILL */
            };
        target->pending_signals|=bit;
        return 0;
    }
    case SIGNAL_TERMINATE:break;
    }
    /* Delivery of an unhandled fatal *thread-directed* signal kills
     * the whole group. Killing a thread must NOT leave its leader alive. */
    if(nas_current_task->tgid==target->tgid) {
        nas_sched_thread_group_exit(0,(uint32_t)signo);
        return nas_task_schedule(frame);
    }
    struct nas_task *sender=nas_current_task;
    nas_arch_save_fpu(sender);
    nas_current_task=target;
    nas_arch_restore_cpu(target);
    nas_sched_thread_group_exit(0,(uint32_t)signo);
    nas_current_task=sender;
    nas_arch_restore_cpu(sender);
    return 0;
}
uint64_t nas_signal_tkill(uint64_t raw_tid,uint64_t signo,uint64_t *frame) {
    return signal_send_thread(0,raw_tid,signo,frame,false);
}
uint64_t nas_signal_tgkill(uint64_t raw_tgid,uint64_t raw_tid,
                           uint64_t signo,uint64_t *frame) {
    return signal_send_thread(raw_tgid,raw_tid,signo,frame,true);
}

/* Linux pid_t is signed32 even in LP64 x86, RV64, and ARM64.
 * Signal-zero, unmaskable SIGKILL/SIGSTOP, and SIGCONT's compulsory
 * continuation side effect are shared across the three Linux ABIs.
 * Unknown signal-delivery semantics cannot fake a user-handler frame. */
static bool signal_target_matches(const struct nas_task *target, int64_t pid,
                                   const struct nas_task *sender) {
    /* Group selection is by process identity (TGID), never a raw worker
     * TID. A process may still be alive after its leader called SYS_exit:
     * the ZOMBIE leader cannot be the sole signal delivery recipient. */
    if (!target || target->state == NAS_TASK_FREE)
        return false;
    if (pid > 0) return target->tgid == (uint64_t)pid;
    if (pid == 0) return target->pgid == sender->pgid;
    if (pid == -1) return target->tgid != sender->tgid && target->tgid != 1;
    return target->pgid == (uint64_t)-pid;
}
static bool signal_live_member(const struct nas_task *task) {
    return task && task->state!=NAS_TASK_FREE &&
           task->state!=NAS_TASK_ZOMBIE;
}
/* Choose a live TID for immediate process-group side effects. Caught/masked
 * signals now remain in their independent group owner until an eligible
 * member returns to userspace. */
static struct nas_task *signal_group_recipient(uint64_t tgid,unsigned sig) {
    struct nas_task *selected=0;
    const uint64_t bit=sig ? 1ULL<<(sig-1) : 0;
    for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
        struct nas_task *candidate=nas_task_at(i);
        if(!signal_live_member(candidate) || candidate->tgid!=tgid)continue;
        if(!selected || (sig && (selected->blocked_signals&bit) &&
                         !(candidate->blocked_signals&bit)))
            selected=candidate;
    }
    return selected;
}
static bool signal_group_already_selected(struct nas_task *const *targets,
                                           unsigned count,uint64_t tgid) {
    for(unsigned i=0;i<count;i++)if(targets[i]->tgid==tgid)return true;
    return false;
}
/* Common cooperative process exit owns fd and pipe last-close, PID1
 * adoption, child TID clear and zombie state. On remote kill, the
 * target's VM MUST be active when clearing child_tid user memory.
 * The active caller's FPU, MMU and TLS are restored before continuing.
 * No kernel task stacks or architecture-specific process tables added. */
static void signal_kill_other(struct nas_task *target,unsigned signal) {
    struct nas_task *sender = nas_current_task;
    nas_arch_save_fpu(sender);
    nas_current_task = target;
    nas_arch_restore_cpu(target);
    nas_sched_thread_group_exit(0, signal);
    nas_current_task = sender;
    nas_arch_restore_cpu(sender);
}
uint64_t nas_signal_kill(uint64_t raw_pid, uint64_t signal, uint64_t *frame) {
    int64_t pid = (int64_t)(int32_t)(uint32_t)raw_pid;
    if (signal > 64) return (uint64_t)-EINVAL;
    struct nas_task *sender = nas_current_task;
    struct nas_task *matches[NAS_TASK_LIMIT];
    unsigned count = 0;
    bool protected_init = false, self = false;
#ifdef NAS_ENABLE_M253_NONROOT_DAC
    bool permission_denied = false;
#endif
    bool self_terminate = false;
    const bool per_thread_transition=signal==NAS_SIGSTOP || signal==NAS_SIGCONT;
    for (unsigned i=0;i<NAS_TASK_LIMIT;i++) {
        struct nas_task *target = nas_task_at(i);
        if (!signal_target_matches(target,pid,sender))continue;
#ifdef NAS_ENABLE_M253_NONROOT_DAC
        if(!nas_cred_can_signal(&sender->credentials,
                                &target->credentials,
                                signal==NAS_SIGCONT && sender->sid==target->sid)) {
            permission_denied=true;
            continue;
        }
#endif
        if (signal && target->tgid==1) {
            /* Only a live PID 1 recipient that explicitly catches or
             * blocks this signal may receive it. In particular SIGKILL,
             * SIGSTOP and an unmasked default-fatal signal cannot tear
             * down init before its own ordered shutdown sequence. */
            struct nas_task *init_recipient=
                signal_group_recipient(target->tgid,(unsigned)signal);
            if (!init_recipient ||
                signal_delivery_for(init_recipient,(unsigned)signal)!=SIGNAL_QUEUE) {
                protected_init=true;
                continue;
            }
        }
        if(per_thread_transition) {
            if(!signal_live_member(target))continue;
        } else {
            /* kill(pid), kill(0) and kill(-pgid) address PROCESSES, even
             * when their original leaders are zombies with live workers.
             * Never publish multiple copies of a caught signal or destroy
             * the same thread group twice from this pointer snapshot. */
            if(signal_group_already_selected(matches,count,target->tgid))
                continue;
            struct nas_task *recipient=signal_group_recipient(target->tgid,
                                                    (unsigned)signal);
            if(recipient)target=recipient;
            /* An unreaped zombie is still PID-visible for kill(pid,0).
             * With no live TID, a nonzero signal has no effect. */
        }
        matches[count++]=target;
    }
#ifdef NAS_ENABLE_M253_NONROOT_DAC
    if (!count) return (uint64_t)((protected_init || permission_denied) ? -EPERM : -ESRCH);
#else
    if (!count) return (uint64_t)(protected_init ? -EPERM : -ESRCH);
#endif
    if (!signal) return 0;
    /* Preflight the entire process-group selection before any delivery:
     * an unknown uncaught default must not partially kill other groups. */
    if(!per_thread_transition)for(unsigned i=0;i<count;i++) {
        struct nas_task *target=matches[i];
        if(signal_live_member(target) &&
           signal_delivery_for(target,(unsigned)signal)==SIGNAL_UNSUPPORTED)
            return (uint64_t)-EOPNOTSUPP;
    }
    /* Snapshot before state transitions. A STOPPED task preserves its
     * previous READY/BLOCKED syscall resume contract. On CONT it must
     * either become runnable or remain waiting on its original FD.
     * No CPU-specific signal stack or fake success path is introduced. */
    for (unsigned i=0;i<count;i++) {
        struct nas_task *target=matches[i];
        if(!per_thread_transition && signal_live_member(target)) {
            enum signal_delivery delivery=signal_delivery_for(target,
                                                              (unsigned)signal);
            if(delivery==SIGNAL_DISCARD)continue;
            if(delivery==SIGNAL_QUEUE) {
                signal_queue_process_origin(target,(unsigned)signal,
                    (uint32_t)sender->tgid,sender->credentials.ruid,0 /* SI_USER */);
                continue;
            }
        }
        if(!per_thread_transition && target->tgid==sender->tgid) {
            /* A target in the caller's own group must never be killed by
             * signal_kill_other(): exit_group would release the saved
             * sender Task before restore_cpu(sender). Defer self-fatal
             * teardown until every OTHER group has been processed. */
            if(!signal_live_member(target))continue;
            self=true;
            self_terminate=true;
            continue;
        }
        if (target==sender) {
            self=true;
            if(!per_thread_transition)self_terminate=true;
            continue;
        }
        if (target->state==NAS_TASK_ZOMBIE || target->state==NAS_TASK_FREE) continue;
        if(terminating_default((unsigned)signal)) {
#if defined(__x86_64__) && defined(NAS_ENABLE_M191_ALPINE_ROOT)
            /* Diagnostic for the genuine M204 x86 Redis apk hang. Capture
             * the *live* blocked syscall/FD before SIGTERM tears down the
             * Task and closes its open descriptions. Restrict to timed-out
             * apk processes and two snapshots per boot; no global trace or
             * modified guest timeout, package source or install semantics. */
            if(signal==NAS_SIGTERM &&
               target->comm[0]=='a' && target->comm[1]=='p' &&
               target->comm[2]=='k' && target->comm[3]=='\0') {
                static unsigned apk_term_snapshots;
                if(apk_term_snapshots++<2U) {
                    nas_print("[X86_APK_TERM] pid=");nas_dec(target->pid);
                    nas_print(" state=");nas_dec(target->state);
                    nas_print(" runtime_ns=");nas_dec(target->cpu_runtime_ns);
                    nas_print(" blocked_op=");nas_dec(target->wait.blocked_op);
                    nas_print(" pending=");nas_dec(target->wait.pending_valid);
                    nas_print(" fs_request=");nas_dec(target->wait.fs_request!=0);
                    nas_print(" pending_io=");nas_dec(target->wait.pending_io!=0);
                    nas_print(" arg0=");nas_hex(target->wait.blocked_args[0]);
                    nas_print(" arg1=");nas_hex(target->wait.blocked_args[1]);
                    nas_print("\n");
                    uint64_t fd=target->wait.blocked_args[0];
                    if(target->fds && fd<NAS_FD_LIMIT) {
                        nas_print("[X86_APK_TERM_FD] fd=");nas_dec(fd);
                        nas_print(" kind=");nas_dec(target->fds->entries[fd].kind);
                        nas_print(" slot=");nas_dec(target->fds->entries[fd].slot);
                        nas_print("\n");
                    }
                    nas_x86_debug_recent_syscalls(target->pid);
                }
            }
#endif
            signal_kill_other(target,(unsigned)signal);
        } else if (signal==NAS_SIGSTOP) {
            if (target->state != NAS_TASK_STOPPED) {
                target->stopped_from=target->state;
                target->state=NAS_TASK_STOPPED;
                target->stop_report_pending=true;
                target->continue_report_pending=false;
                target->stop_signal=NAS_SIGSTOP;
            }
        } else if (target->state==NAS_TASK_STOPPED) {
            target->state=target->stopped_from==NAS_TASK_BLOCKED
                ? NAS_TASK_BLOCKED : NAS_TASK_READY;
            target->stopped_from=NAS_TASK_FREE;
            target->stop_report_pending=false;
            target->continue_report_pending=true;
        }
    }
    if (self) {
        if(self_terminate) {
            nas_sched_thread_group_exit(0,(unsigned)signal);
            return nas_task_schedule(frame);
        }
        if (signal==NAS_SIGSTOP && sender->state!=NAS_TASK_STOPPED) {
            nas_arch_save_user_frame(sender,frame);
            nas_arch_save_fpu(sender);
            nas_arch_set_saved_return(sender,0);
            sender->resume_valid=true;
            sender->stopped_from=NAS_TASK_READY;
            sender->state=NAS_TASK_STOPPED;
            sender->stop_report_pending=true;
            sender->continue_report_pending=false;
            sender->stop_signal=NAS_SIGSTOP;
            return nas_task_schedule(frame);
        }
        /* SIGCONT to a running sender is a successful no-op. */
    }
    return 0;
}

/* PID1 has already completed final thread-group teardown and parked on the
 * scheduler stack. Do not ask the dead PID1 to wait4 (or enter a nested
 * scheduler); reuse normal SIGKILL/exit_group to drop orphaned descriptors.
 * The Task table gives a strict bounded visit, even for STOPPED/BLOCKED or
 * double-fork daemon descendants such as BusyBox timeout's /dev/null owner.
 * This gate is unreachable during an ordinary running PID1/user lifetime. */
int nas_signal_shutdown_users(void) {
    const struct nas_task *init=nas_current_task;
    if(!init || init->pid!=1 || init->tgid!=1 ||
       init->state!=NAS_TASK_ZOMBIE || init->group_exit_pending)
        return -EPERM;
    const uint64_t result=nas_signal_kill((uint64_t)-1,NAS_SIGKILL,0);
    if(result && result!=(uint64_t)-ESRCH)
        return -EIO;
    for(unsigned slot=0;slot<NAS_TASK_LIMIT;slot++) {
        const struct nas_task *task=nas_task_at(slot);
        if(signal_live_member(task))
            return -EBUSY;
    }
    /* This runs on the independent scheduler stack, AFTER PID1's final
     * thread-group teardown and after every other user Task is quiesced.
     * A zombie is intentionally wait4-visible and can retain its MM root:
     * nas_mm_put() cannot reclaim the currently selected CPU page tables.
     * Its VMAs, however, will never fault again. Drop their inode/device
     * leases now, so a dynamically linked glibc PID1 (and unreaped zombie
     * children) cannot keep the real ext4 root busy through file-backed
     * MAP_PRIVATE mappings. Final nas_mm_put() sees an empty ledger and
     * cannot release these leases twice. Shared CLONE_VM address spaces
     * are safe here only because NO user Task is still runnable. */
    unsigned released_vmas=0;
    for(unsigned slot=0;slot<NAS_TASK_LIMIT;slot++) {
        struct nas_task *task=nas_task_at(slot);
        if(!task || task->state!=NAS_TASK_ZOMBIE || !task->mm)continue;
        struct nas_anon_regions *vmas=&task->mm->mmap_vmas;
        for(unsigned i=0;i<vmas->capacity;i++)
            if(vmas->slots[i].end &&
               (vmas->slots[i].backing || vmas->slots[i].device))
                released_vmas++;
        nas_anon_reset(vmas);
    }
    if(released_vmas) {
        nas_print("[M191 ZOMBIE VMA RELEASE] backed_vmas=");
        nas_dec(released_vmas);
        nas_print("\n");
    }
    return 0;
}

/* Original BusyBox init does NOT return from its final shutdown routine:
 * after its vfork child calls reboot(2), PID1 sleeps forever. The syscall
 * records only the authorized command. Once the child is fully gone and
 * releases vfork, the normal scheduler stack owns this last process exit.
 * No foreign syscall stack, live vfork VM, or mounted ext4 is torn down here.
 * Leave the CPU and Task identity on zombie PID1 for the established
 * non-init Task shutdown and deferred durable unmount service. */
int nas_signal_shutdown_init(void) {
    struct nas_task *init=nas_task_by_pid(1);
    if(!init || init->pid!=1 || init->tgid!=1 || init->is_thread ||
       init->state==NAS_TASK_ZOMBIE || init->state==NAS_TASK_FREE ||
       init->vfork_child_pid || init->group_exit_pending)
        return -EPERM;
    struct nas_task *previous=nas_current_task;
    if(previous && previous!=init)nas_arch_save_fpu(previous);
    nas_current_task=init;
    nas_arch_restore_cpu(init);
    nas_sched_thread_group_exit(0,0);
    if(init->state!=NAS_TASK_ZOMBIE || init->group_exit_pending)
        return -EIO;
    return 0;
}

/* TTY ISIG acts on the foreground group, not on the running kernel Task.
 * Caught or masked signals are queued and delivered on that member's own
 * user-return boundary with its MMU context; default termination and stop
 * reuse the existing Task lifecycle. */
bool nas_signal_tty_event(uint64_t sid,uint64_t pgid,unsigned signum) {
    if(!sid || !pgid || (signum!=NAS_SIGINT && signum!=NAS_SIGQUIT &&
                         signum!=NAS_SIGTSTP &&
                         signum!=NAS_SIGWINCH))return false;
    struct nas_task *targets[NAS_TASK_LIMIT];
    unsigned count=0;
    for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
        struct nas_task *task=nas_task_at(i);
        if(!signal_live_member(task) ||
           task->sid!=sid || task->pgid!=pgid || task->tgid==1)continue;
        /* A masked default SIGTSTP needs full delayed job-control STOP
         * semantics; fail explicitly instead of silently losing it. */
        if(signum==NAS_SIGTSTP &&
           task->sighand->actions[signum][0]==0 &&
           (task->blocked_signals&(1ULL<<(signum-1))))return false;
        /* SIGTSTP's default job-control stop affects every TID, whereas
         * a caught/ignored TSTP and every SIGINT/SIGQUIT are exactly ONE
         * process-directed event per TGID. Retaining raw Task* for every
         * worker would be unsafe: the first fatal exit_group releases
         * those other snapshots before this loop can inspect them. */
        const bool whole_group_stop=signum==NAS_SIGTSTP &&
                                      task->sighand->actions[signum][0]==0;
        if(!whole_group_stop) {
            if(signal_group_already_selected(targets,count,task->tgid))
                continue;
            task=signal_group_recipient(task->tgid,signum);
            if(!task)continue;
        }
        targets[count++]=task;
    }
    bool self_group_fatal=false;
    for(unsigned i=0;i<count;i++) {
        struct nas_task *task=targets[i];
        if(task->sighand->actions[signum][0]==1)continue; /* ignored */
        if(task->sighand->actions[signum][0]>1 ||
           (task->blocked_signals&(1ULL<<(signum-1)))) {
            signal_queue_process(task,signum);
            continue;
        }
        if(signum==NAS_SIGWINCH) {
            /* POSIX terminal resize: default is ignored. A caught or
             * masked resize was already queued above once per TGID. */
            continue;
        } else if(signum==NAS_SIGTSTP) {
            if(task->state!=NAS_TASK_STOPPED) {
                task->stopped_from=task->state;
                task->state=NAS_TASK_STOPPED;
                task->stop_report_pending=true;
                task->continue_report_pending=false;
                task->stop_signal=signum;
            }
        } else if(task->tgid==nas_current_task->tgid) {
            /* A remote exit_group of another TID in OUR group can release
             * the saved current Task. TTY/PTY signals run from the native
             * scheduler pump, which owns an independent kernel stack and
             * can safely terminate it directly. Process OTHER groups first
             * so their CPU/MM restores never return to a dead sender. */
            self_group_fatal=true;
        } else signal_kill_other(task,signum);
    }
    if(self_group_fatal)nas_sched_thread_group_exit(0,signum);
    return true;
}

/* Linux job control: reads by a non-foreground process group generate
 * SIGTTIN; TOSTOP writes and TIOCSPGRP by background groups generate
 * SIGTTOU. No hardware nor ISA-dependent policy is needed here.
 *
 * A Task now owns its kernel C continuation. A running task
 * cannot be stopped in-place and then return directly to user code: capture
 * its live frame, mark STOPPED, and schedule its parent. SIGCONT resumes
 * after the interrupted syscall with EINTR, which is a legitimate
 * restartable user-space boundary. No imaginary signal handler runs. */
uint64_t nas_signal_background_job(unsigned signum,uint64_t *frame,
                                    bool *handled) {
    *handled=false;
    if(signum!=NAS_SIGTTIN && signum!=NAS_SIGTTOU)
        return (uint64_t)-EINVAL;
    struct nas_task *self=nas_current_task;
    if(self->tgid==1 || self->pgid==0 || self->sid==0)
        return 0; /* protected init / no controlling session */
    uint64_t bit=1ULL<<(signum-1);
    if(self->sighand->actions[signum][0]==1 ||
       (self->blocked_signals&bit)) {
        /* POSIX: background read without deliverable SIGTTIN fails EIO.
         * SIGTTOU ignored/blocked permits a background writer. */
        if(signum==NAS_SIGTTIN) {
            *handled=true;
            return (uint64_t)-EIO;
        }
        return 0;
    }
    struct nas_task *members[NAS_TASK_LIMIT];
    unsigned count=0;
    bool orphaned=true;
    for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
        struct nas_task *t=nas_task_at(i);
        if(t->state==NAS_TASK_FREE || t->state==NAS_TASK_ZOMBIE ||
           t->sid!=self->sid || t->pgid!=self->pgid)continue;
        struct nas_task *parent=nas_task_by_pid(t->ppid);
        if(parent && parent->sid==t->sid && parent->pgid!=t->pgid)
            orphaned=false;
        if(t->sighand->actions[signum][0]>1 &&
           !(t->blocked_signals&bit)) {
            *handled=true;
            return (uint64_t)-EOPNOTSUPP; /* requires real sigframe */
        }
        members[count++]=t;
    }
    if(orphaned || !count) {
        *handled=true;
        return (uint64_t)-EIO; /* POSIX orphaned process-group rule */
    }
    /* Validate all process-group members BEFORE stopping any. */
    bool self_stopped=false;
    for(unsigned i=0;i<count;i++) {
        struct nas_task *t=members[i];
        if(t->sighand->actions[signum][0]==1 ||
           (t->blocked_signals&bit) || t->state==NAS_TASK_STOPPED)
            continue;
        if(t==self) {
            nas_arch_save_user_frame(t,frame);
            nas_arch_save_fpu(t);
            nas_arch_set_saved_return(t,(uint64_t)-EINTR);
            t->resume_valid=true;
            t->stopped_from=NAS_TASK_READY;
            self_stopped=true;
        } else {
            t->stopped_from=t->state;
        }
        t->state=NAS_TASK_STOPPED;
        t->stop_signal=signum;
        t->stop_report_pending=true;
        t->continue_report_pending=false;
    }
    if(self_stopped) {
        *handled=true;
        return nas_task_schedule(frame);
    }
    /* If the caller was already ignored or masked, we returned above.
     * An active background process must either STOP or get a true error. */
    *handled=true;
    return (uint64_t)-EIO;
}

/* Broken pipe needs a real pending SIGPIPE even when blocked, not only an
 * EPIPE return. The default unblocked action remains the existing immediate
 * termination path used by the scheduler; this only queues handler/masked
 * instances for that same Task's subsequent user return. */
void nas_signal_broken_pipe(bool pipe_like) {
    struct nas_task *t=nas_current_task;
    if(!t || !t->ppid)return;
    if(!pipe_like)return;
    uint64_t disp=t->sighand->actions[NAS_SIGPIPE][0];
    if(disp!=1 && (disp>1 ||
                   (t->blocked_signals&(1ULL<<(NAS_SIGPIPE-1)))))
        t->pending_signals |= 1ULL<<(NAS_SIGPIPE-1);
}

/* Linux automatic blocking and one-shot disposition reset are separate
 * operations: SA_NODEFER controls the current signal's automatic mask,
 * SA_RESETHAND resets all four saved action fields after frame creation.
 * Explicit sa_mask always applies, excluding unmaskable KILL/STOP. */
void nas_signal_handler_enter(struct nas_task *t,unsigned signo,
                                 const uint64_t act[4]) {
    uint64_t flags=act[1];
    uint64_t bits=act[3]&~NAS_UNMASKABLE;
    if(!(flags&NAS_SA_NODEFER))bits |= 1ULL<<(signo-1);
    t->blocked_signals |= bits;
    if(flags&NAS_SA_RESETHAND)
        for(unsigned i=0;i<4;i++)t->sighand->actions[signo][i]=0;
}

/* Keep signal frames in a complete native user-return context. The single
 * outstanding frame constraint is intentional until recursive SA_ONSTACK
 * and untrusted multi-frame validation are complete. Other caught signals
 * remain pending rather than corrupting a saved first handler frame. */
/* Linux child-exit notification: the zombie and wait4 status remain owned
 * by process.c. A caught SIGCHLD interrupts an actual pselect/ppoll wait
 * so an event-driven parent can reap its children and replenish jobserver
 * pipe tokens. Queue even if masked: pselect6 installs its own temporary
 * signal mask and must observe the pending transition atomically.
 * SIG_DFL/SIG_IGN SIGCHLD cause no signal delivery; wait4 still works. */
void nas_signal_ptrace_stop(const struct nas_task *tracee) {
    if(!tracee || !tracee->ptrace_tracer_pid ||
       !tracee->stop_report_pending)return;
    struct nas_task *tracer=nas_task_by_pid(tracee->ptrace_tracer_pid);
    if(!tracer || tracer->state==NAS_TASK_FREE ||
       tracer->state==NAS_TASK_ZOMBIE)return;
    /* Linux SIGCHLD is pending only if a handler is installed. The
     * waitable ptrace-stop remains independent of this signal, and the
     * signal disposition belongs to the tracer's real process group. */
    const struct nas_task *owner=tracer;
    if(owner->sighand->actions[NAS_SIGCHLD][0]>1)
        signal_queue_process(tracer,NAS_SIGCHLD);
}
void nas_signal_child_exit(const struct nas_task *child) {
    if (!child || !child->ppid) return;
    /* A process can reap its children from a live worker after the
     * original leader called SYS_exit. SIGCHLD is process-directed;
     * never silently enqueue it on the ZOMBIE leader's dead user frame. */
    struct nas_task *parent=signal_group_recipient(child->ppid,NAS_SIGCHLD);
    if (!parent) return;
    /* SIG_DFL SIGCHLD still becomes pending while blocked: signalfd users
     * (util-linux script) observe it and perform the real waitpid themselves.
     * Only unblocked default/ignored dispositions skip this notification. */
    if (parent->sighand->actions[NAS_SIGCHLD][0] > 1 ||
        (parent->blocked_signals&(1ULL<<(NAS_SIGCHLD-1U)))) {
        parent->signal_group->sigchld_pid=(uint32_t)child->pid;
        parent->signal_group->sigchld_status=child->termination_signal ?
                       child->termination_signal:child->exit_code;
        parent->signal_group->sigchld_code=child->termination_signal ? 2 : 1;
        signal_queue_process(parent,NAS_SIGCHLD);
    }
}
void nas_signal_ppoll_restore(struct nas_task *task,bool interrupted) {
    if(!task || !task->ppoll_mask_active)return;
    if(interrupted)task->signal_force_deliver |=
        signal_pending_union(task) & ~task->blocked_signals;
    task->blocked_signals=task->ppoll_saved_mask;
    task->ppoll_mask_active=false;
}
bool nas_signal_user_pending(const struct nas_task *task) {
    if(!task || task->signal_frame_active) return false;
    uint64_t bits=signal_pending_union(task) &
        (~task->blocked_signals | task->signal_force_deliver);
    for(unsigned sig=1;sig<=64;sig++)
        if((bits & (1ULL<<(sig-1))) && task->sighand->actions[sig][0]>1)
            return true;
    return false;
}

/* Linux synchronous faults with an installed handler are not fatal.
 * OpenSSL's native AArch64 CPU feature probes deliberately run unsupported
 * instructions inside sigsetjmp + SIGILL/siglongjmp. Terminating the process
 * before installing the signal frame caused runit to restart OpenSSL users
 * (sshd, ssh-keygen and NetworkManager) indefinitely.
 *
 * siglongjmp may bypass rt_sigreturn by design. Its restored original
 * stack pointer is above the previously allocated downward-growing signal
 * frame. Reconcile only at the NEXT synchronous trap; the siglongjmp caller
 * must restore its own signal mask (sigsetjmp(...,1)).
 */
bool nas_signal_deliver_sync(struct nas_task *task,unsigned signo,int32_t code,
                             uint64_t address,uint64_t *trap_frame,
                             uint64_t interrupted_sp) {
    if(!task || task!=nas_current_task || !task->sighand ||
       !trap_frame || signo<1 || signo>64)return false;
    if(task->signal_frame_active && interrupted_sp>task->signal_frame_sp) {
        task->signal_frame_active=false;
        task->signal_frame_sp=0;
    }
    if(task->signal_frame_active ||
       (task->blocked_signals & (1ULL<<(signo-1))))return false;
    uint64_t action[4];
    for(unsigned i=0;i<4;i++)action[i]=task->sighand->actions[signo][i];
    if(action[0]<=1)return false; /* SIG_DFL / SIG_IGN: synchronous fatal */
    task->signal_sync_info_valid=true;
    task->signal_sync_signo=signo;
    task->signal_sync_code=code;
    task->signal_sync_address=address;
    bool installed=nas_arch_signal_install_handler(trap_frame,signo,action);
    task->signal_sync_info_valid=false;
    task->signal_sync_signo=0;
    task->signal_sync_address=0;
    task->signal_sync_code=0;
    return installed;
}

void nas_signal_user_return(uint64_t *frame) {
    if(!frame)return;
    /* This is the LAST gate before native IRET/SRET/ERET. A malformed
     * USER stack or restorer may prevent sigframe construction; that is a
     * fault of the chosen userspace process, NEVER a kernel-wide panic.
     *
     * On failure terminate the thread group (as with a fatal SIGSEGV) and
     * schedule a different real Task on this SAME architecture trap frame.
     * The returned syscall result MUST be installed into the new Task's
     * genuine native return image before its other pending signals run.
     * Loop rather than recurse if another Task also has a bad user stack.
     */
    for(;;) {
        struct nas_task *t=nas_current_task;
        if(!t || t->signal_frame_active || !nas_signal_user_pending(t))
            return;
        uint64_t ready=signal_pending_union(t) &
            (~t->blocked_signals | t->signal_force_deliver);
        for(unsigned sig=1;sig<=64;sig++) {
            if(!(ready&(1ULL<<(sig-1))))continue;
            const uint64_t *act=t->sighand->actions[sig];
            if(act[0]<=1)continue;
            if(!nas_arch_signal_install_handler(frame,sig,act)) {
                /* Do not attempt to construct a second sigframe on the
                 * same broken user stack or re-deliver a corrupt handler. */
                nas_sched_thread_group_exit(0,NAS_SIGSEGV);
                (void)nas_task_schedule(frame);
                nas_fail("fatal Task resumed after thread-group exit");
            }
            signal_consume_one(t,1ULL<<(sig-1));
            t->signal_force_deliver &= ~(1ULL<<(sig-1));
            return;
        }
        return;
    }
}

uint64_t nas_signal_sigreturn(uint64_t *frame) {
    /* Native provider owns trap-state validation and safe context restore.
     * Common signal state remains owned by the Task, never a guest sigframe. */
    return nas_arch_signal_sigreturn(frame);
}

bool nas_signal_install_trampoline(void) {
    if(!nas_arch_signal_install_trampoline())return false;
    /* x86 uses SA_RESTORER from libc and does not map a helper page.
     * Native RV64/ARM64 install an actual RX user trampoline. */
    if(!nas_mmu_user_byte(NAS_USER_SIGNAL_TRAMPOLINE))return true;
    return nas_vma_record(&nas_current_task->mm->mmap_vmas,
                          NAS_USER_SIGNAL_TRAMPOLINE,4096,5,
                          NAS_VMA_SIGNAL_TRAMPOLINE,0);
}
