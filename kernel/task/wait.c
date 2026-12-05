#include <stdint.h>
#include <stdbool.h>
#include "../errno.h"
#include "../syscall/poll_wait_policy.h"
#include "../task.h"
#include "../fd.h"
#include "../pipe.h"
#include "../arch/arch.h"
#include "../fs/io.h"
#include "../drivers/tty.h"
#include "../drivers/pty.h"
#include "process.h"
#include "signal.h"
#include "../time/clock.h"
#include "../fs/epoll.h"
#include "../fs/file_ops.h"
#include "../fs/broker.h"
#include "../fs/eventfd.h"
#include "../fs/unix_socket.h"
#include "../fs/socket_syscall.h"
#include "wait.h"

#ifdef NAS_EXPERIMENT_READY_STREAM_LATENCY
bool nas_wait_stream_slot_has_rx(unsigned slot) {
    /* Unlike POLLIN this excludes EOF-only and listening-only sockets.
     * Read preflight sees committed bytes without peeking/copying payload. */
    return nas_file_slot_live(slot) && nas_unix_socket_connected(slot) &&
           !nas_pipe_socket_read_shutdown(slot) &&
           nas_pipe_read_amount(slot,1U,true)==1;
}
bool nas_task_wait_stream_rx_ready(const struct nas_task *task) {
    if(!task || task->state!=NAS_TASK_BLOCKED || !task->resume_valid ||
       !task->wait.pending_valid || task->wait.fs_request ||
       task->wait.netlink_receive)return false;
    /* Only the wait owner's actual current subscription is authoritative.
     * In particular an epoll_ctl from a sibling can change its live watches
     * after the task's initial wait interest mask was armed. */
    bool received;
    switch(task->wait.blocked_op) {
    case NAS_SC_poll: case NAS_SC_ppoll: case NAS_SC_select: case NAS_SC_pselect6:
        received=nas_fs_poll_stream_rx_ready(task);
        break;
    case NAS_SC_epoll_wait: case NAS_SC_epoll_pwait:
        received=nas_epoll_task_stream_rx_ready(task);
        break;
    case NAS_SC_read: case NAS_SC_readv: case NAS_SC_recvfrom:
        received=nas_fs_io_stream_rx_ready(task->wait.pending_io);
        break;
    default: return false;
    }
    if(!received || nas_signal_user_pending(task))return false;
    return !task->wait.deadline_active ||
        !nas_time_deadline_expired(nas_arch_monotonic_ns(),task->wait.deadline_ns);
}
#endif

/* Inspect only kernel-owned slots; replay only after selected task's VM
 * has been restored. No foreign user pointer read during readiness scan. */
static bool task_io_ready(const struct nas_task *task) {
    /* A blocked syscall retains a File reference even if CLONE_FILES
     * siblings close or dup2 its original integer fd. */
    return nas_fs_io_ready(task->wait.pending_io,task);
}
bool nas_task_wait_ready(const struct nas_task *task) {
    if (task->state != NAS_TASK_BLOCKED || !task->resume_valid ||
        !task->wait.pending_valid) return false;
    /* An in-flight filesystem request may commit durable side effects.
     * Do not wake on EINTR before the worker reaches a terminal state:
     * doing so would return to userspace while a write/create was still
     * able to occur after the syscall had apparently been interrupted.
     * Pending signals are delivered on the eventual user-mode return. */
    if (task->wait.fs_request)
        return nas_fs_broker_request_ready(task->wait.fs_request);
    /* A pending caught signal interrupts an outstanding syscall. Signal
     * frame creation is deferred until the target VM and user frame are
     * selected, not while inspecting an unrelated blocked process. */
    if (nas_signal_user_pending(task)) return true;
    if (task->wait.blocked_op==NAS_SC_rt_sigtimedwait &&
        nas_signal_timedwait_ready(task,task->wait.blocked_args[0]))
        return true;
    /* A kernel-owned monotonic deadline can wake a task independently of
     * pipe/TTY events. No foreign userspace pointer is touched here. */
    if (task->wait.deadline_active &&
        nas_time_deadline_expired(nas_arch_monotonic_ns(),task->wait.deadline_ns)) {
        /* Noncanonical TTY/PTY interbyte timers may be invalidated when
         * another reader consumed the first byte. Give the Task-owned
         * provider one chance to disarm/restart that stale deadline before
         * resuming a native C read that would immediately return EAGAIN. */
        if (task->wait.pending_io &&
            (task->wait.blocked_op==NAS_SC_read ||
             task->wait.blocked_op==NAS_SC_readv))
            return task_io_ready(task);
        return true;
    }
    if (task->wait.blocked_op == NAS_SC_nanosleep ||
        task->wait.blocked_op == NAS_SC_clock_nanosleep) return false;
    if (task->wait.blocked_op == NAS_SC_futex) return task->wait.futex_woken;
    if (task->wait.blocked_op == NAS_SC_wait4)
        return nas_process_wait4_ready(task,task->wait.blocked_args[0],
                                       task->wait.blocked_args[2]);
    if (task->wait.blocked_op == NAS_SC_waitid)
        return nas_process_waitid_ready(task,task->wait.blocked_args[0],
                task->wait.blocked_args[1],task->wait.blocked_args[3]);
    switch(nas_poll_wait_kind(task->wait.blocked_op)) {
    case NAS_POLL_WAIT_EPOLL: return nas_epoll_task_ready(task);
    case NAS_POLL_WAIT_SOCKET:
        return nas_fs_socket_control_ready(task->wait.description_slot);
    case NAS_POLL_WAIT_FDS: return nas_fs_poll_ready(task);
    default: break;
    }
    if (task->wait.blocked_op == NAS_SC_read ||
        task->wait.blocked_op == NAS_SC_readv ||
        task->wait.blocked_op == NAS_SC_recvfrom || /* TCP MSG_PEEK */
        task->wait.blocked_op == NAS_SC_write ||
        task->wait.blocked_op == NAS_SC_writev) {
        if(!task->wait.netlink_receive)return task_io_ready(task);
    }
    /* Netlink wakeup never dereferences the caller's user msghdr/iovecs or
     * the mutable integer fd. The held OpenFile slot is its sole identity. */
    if(task->wait.netlink_receive &&
       (task->wait.blocked_op==NAS_SC_recvmsg ||
        task->wait.blocked_op==NAS_SC_recvfrom))
        return (nas_fs_poll_description_task(task->wait.description_slot,
                                            0x0001U,task)&0x0019U)!=0;
    return false;
}
