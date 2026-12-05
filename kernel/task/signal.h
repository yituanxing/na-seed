#ifndef NASEED_TASK_SIGNAL_H
#define NASEED_TASK_SIGNAL_H
#include <stdint.h>
#include <stdbool.h>
struct nas_task;
#define NAS_SIGHUP 1U
#define NAS_SIGINT 2U
#define NAS_SIGILL 4U
#define NAS_SIGTRAP 5U
#define NAS_SIGABRT 6U
#define NAS_SIGSEGV 11U
#define NAS_SIGUSR1 10U
#define NAS_SIGUSR2 12U
#define NAS_SIGPIPE 13U
#define NAS_SIGALRM 14U
#define NAS_SIGCHLD 17U
#define NAS_SIGTERM 15U
#define NAS_SIGQUIT 3U
#define NAS_SIGTSTP 20U
#define NAS_SIGTTIN 21U
#define NAS_SIGTTOU 22U
#define NAS_SIGWINCH 28U
#define NAS_SIGKILL 9U
#define NAS_SIGCONT 18U
#define NAS_SIGSTOP 19U
#define NAS_SA_ONSTACK UINT64_C(0x08000000)
/* Linux stack_t ABI is the same 24-byte LP64 struct on all three ports. */
#define NAS_SS_ONSTACK 1U
#define NAS_SS_DISABLE 2U
/* One Linux LP64 stack_t wire layout, used by sigaltstack and rt_sigframe. */
struct nas_sigaltstack_wire {
    uint64_t sp;
    uint32_t flags,padding;
    uint64_t size;
};
_Static_assert(sizeof(struct nas_sigaltstack_wire)==24,"Linux LP64 stack_t ABI");
struct nas_sigaltstack_wire nas_signal_stack_snapshot(const struct nas_task *,
                                                       uint64_t user_sp);
uint64_t nas_signal_action(uint64_t signum, uint64_t new_action,
                           uint64_t old_action, uint64_t size);
uint64_t nas_signal_sigaltstack(uint64_t new_stack, uint64_t old_stack);
uint32_t nas_signal_altstack_flags(const struct nas_task *task,
                                   uint64_t current_user_sp);
uint64_t nas_signal_handler_stack_top(const struct nas_task *task,
                                      uint64_t current_user_sp,
                                      uint64_t action_flags);
uint64_t nas_signal_procmask(uint64_t how, uint64_t set,
                             uint64_t old_set, uint64_t size,uint64_t *frame);
/* Always run with the chosen Task's userspace MMU active and a complete
 * user-return trap image; never deliver by switching to a foreign task. */
void nas_signal_user_return(uint64_t *frame);
/* Synchronous EL0 instruction faults are delivered to a real installed
 * Linux handler (including SIGILL feature probes) before default termination.
 * The native live trap frame/SP are required; ptrace retains first refusal. */
bool nas_signal_deliver_sync(struct nas_task *task,unsigned signo,int32_t code,
                             uint64_t address,uint64_t *trap_frame,
                             uint64_t interrupted_sp);
uint64_t nas_signal_sigreturn(uint64_t *frame);
/* Install native RX restorer into each new user address space, before exec. */
bool nas_signal_install_trampoline(void);
bool nas_signal_user_pending(const struct nas_task *task);
/* signalfd consumes genuinely pending masked TID/TGID signals; no synthetic
 * wake events, and the caller is always the active reader's task. */
bool nas_signal_signalfd_ready(const struct nas_task *task,uint64_t mask);
struct nas_signalfd_event {
    uint32_t signo,pid,status;
    int32_t code;
};
unsigned nas_signal_signalfd_take(struct nas_task *task,uint64_t mask,
                                  struct nas_signalfd_event *event);
void nas_signal_ppoll_restore(struct nas_task *task,bool interrupted);
/* Emit SIGPIPE for caught or masked broken-pipe writes; default action is
 * handled by the scheduler before returning to userspace. */
void nas_signal_broken_pipe(bool pipe_like);
/* A reaped child does not vanish when SIGCHLD is ignored: deliver a
 * caught/blocked change notification separately from wait4 zombie state. */
void nas_signal_child_exit(const struct nas_task *child);
/* A ptrace STOP, unlike a normal job STOP, notifies the AUTHORIZED tracer.
 * The real parent remains unchanged; a caught SIGCHLD must interrupt the
 * tracer's blocking poll/epoll so a debugger can run waitpid/__WALL. */
void nas_signal_ptrace_stop(const struct nas_task *tracee);
/* Called by the selected ISA's frame provider after saving the old mask.
 * Correct SA_NODEFER/RESETHAND semantics are owned by the common core. */
void nas_signal_handler_enter(struct nas_task *task,unsigned signum,
                              const uint64_t action[4]);
/* Native LP64 siginfo_t: signo offset 0, code 8, sender PID 16, UID 20. */
void nas_signal_fill_siginfo(const struct nas_task *task,unsigned signum,
                             uint32_t wire[32]);
uint64_t nas_signal_pending(uint64_t destination,uint64_t size);
/* Synchronous signal acceptance consumes one pending TID or TGID signal
 * without handler delivery. The scheduler tests the kernel-copied set, never
 * reads a parked task's user memory from another MM. */
bool nas_signal_timedwait_ready(const struct nas_task *task,uint64_t mask);
uint64_t nas_signal_timedwait_consume(uint64_t mask,uint64_t info);
/* Linux pid_t group selectors, nonmaskable SIGKILL and signal-zero probe. */
uint64_t nas_signal_kill(uint64_t raw_pid, uint64_t signal, uint64_t *frame);
/* Test-only PID1 post-exit quiescence: invoked from the independent native
 * scheduler stack, never from a dying Task's syscall/IRQ C continuation.
 * Non-init live process groups receive ordinary unmaskable SIGKILL, whose
 * established exit_group path releases their real OpenFiles and cwd pins.
 * Returns zero only when no non-init user Task remains live. */
int nas_signal_shutdown_users(void);
/* After the original BusyBox vfork reboot child has exited, retire its
 * permanently sleeping PID1 on the independent scheduler stack through the
 * normal exit_group/FD-close path. Leaves current Task pointing to zombie
 * PID1 so the existing post-exit user quiescence may run safely. */
int nas_signal_shutdown_init(void);
uint64_t nas_signal_tkill(uint64_t raw_tid,uint64_t signum,uint64_t *frame);
uint64_t nas_signal_tgkill(uint64_t raw_tgid,uint64_t raw_tid,
                           uint64_t signum,uint64_t *frame);
bool nas_signal_tty_event(uint64_t sid,uint64_t pgid,unsigned signum);
/* A background job's TTY read/write/ioctl may STOP the whole process
 * group; on SIGCONT the current syscall completes EINTR (caller retries).
 * If handled is false, continue the underlying fd operation normally. */
uint64_t nas_signal_background_job(unsigned signum,uint64_t *frame,
                                    bool *handled);
#endif
