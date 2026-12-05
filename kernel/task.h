#ifndef NASEED_TASK_H
#define NASEED_TASK_H
#include <stdint.h>
#include <stdbool.h>
#include "fd.h"
#include "arch/context.h"
#include "task/kernel_context.h"
#include "task/wait_queue.h"
#include "mm/mm.h"
#include "task/resources.h"
#include "task/credentials.h"

/* Common process registry across x86-64, RV64, and AArch64.
 * Each task has its own kernel entry stack; switching still occurs at a
 * syscall boundary; each task retains its own user CPU/VM state.
 * Process slots are finite; exhaustion returns Linux EAGAIN from fork.
 * The bounded registry accommodates genuine concurrent GTK/VTE desktop
 * processes and threads plus independent 16 KiB syscall stacks. Original
 * Void ARM64/Xfce and x86-64/glibc each saturated 192/192 live slots
 * (at most two zombies), preventing real udev workers and GTK children
 * from being created. Reserve measured headroom for original concurrent
 * GTK/GVfs/DBus/network-service threads instead of disabling services.
 * The increased bound adds 192 owned 16-KiB entry stacks plus 8-KiB
 * bootstrap stacks and Task records; all scheduling, exit, futex and
 * signal loops retain the single shared limit. Exhaustion still returns
 * EAGAIN rather than fabricating fork/clone success.
 * This is a capacity experiment, not proof that abnormal thread creation
 * or slow worker completion has been fixed.
 */
#define NAS_TASK_LIMIT 384
#define NAS_POSIX_TIMERS 8
struct nas_posix_timer {
    uint64_t deadline_ns,interval_ns,thread_tid;
    uint32_t clockid,signum;
    int32_t overrun;
    uint8_t notify;
    bool used,armed;
};
#define NAS_KERNEL_STACK_BYTES 16384U

/* Blocked I/O watches system-wide open-description slots, not process FDs.
 * Word-indexed masks preserve correct readiness above slot 63. */
#define NAS_SLOT_MASK_WORDS ((NAS_OPEN_FILE_LIMIT + 63U) / 64U)
struct nas_slot_mask { uint64_t word[NAS_SLOT_MASK_WORDS]; };
static inline void nas_slot_mask_clear(struct nas_slot_mask *mask) {
    for (unsigned i=0; i<NAS_SLOT_MASK_WORDS; i++) mask->word[i]=0;
}
static inline void nas_slot_mask_set(struct nas_slot_mask *mask,unsigned slot) {
    if (slot<NAS_OPEN_FILE_LIMIT) mask->word[slot/64U] |= 1ULL<<(slot%64U);
}
static inline bool nas_slot_mask_test(const struct nas_slot_mask *mask,unsigned slot) {
    return slot<NAS_OPEN_FILE_LIMIT &&
        (mask->word[slot/64U] & (1ULL<<(slot%64U)))!=0;
}
static inline bool nas_slot_mask_any(const struct nas_slot_mask *mask) {
    for (unsigned i=0; i<NAS_SLOT_MASK_WORDS; i++)
        if (mask->word[i]) return true;
    return false;
}


struct limine_file;
struct bootfs_entry;

enum nas_task_state {
    NAS_TASK_FREE = 0,
    NAS_TASK_READY,
    NAS_TASK_RUNNING,
    NAS_TASK_BLOCKED,
    NAS_TASK_ZOMBIE,
    NAS_TASK_STOPPED
};

/* A parked Task retains its original kernel C stack and provider callback.
 * The scheduler must never re-dispatch a syscall from a foreign C frame. */
struct nas_task;
struct nas_pending_io;
struct nas_poll_snapshot;
struct nas_fs_broker_request;
typedef uint64_t (*nas_wait_finish_fn)(struct nas_task *);
struct nas_task_wait {
    uint64_t blocked_op, blocked_args[5];
    bool pending_valid;
    nas_wait_finish_fn finish; /* static callback owned by issuing syscall */
    /* Exactly one parked I/O request may own a copied user iovec and a
     * pinned shared File. Task owns it; fork copies no pending request.
     * Callback keeps Task's generic lifetime independent of fs/file_io.c. */
    struct nas_pending_io *pending_io;
    void (*pending_io_release)(struct nas_pending_io *);
    /* A blocked Netlink recvmsg/recvfrom retains its imported Linux ABI
     * snapshot. This is distinct from File readv's data-plane request, but
     * owns the same original OpenFile pin through description_release. */
    void *netlink_receive;
    void (*netlink_receive_release)(void *);
    /* One kernel-owned filesystem request may outlive a parked Task.
     * The worker owns execution and its own reference; Task wait disposal
     * merely detaches, including on signal, exit_group, or teardown. */
    struct nas_fs_broker_request *fs_request;
    bool suppress_sigpipe; /* per-call TCP sendmsg(MSG_NOSIGNAL), not FD state */
    uint64_t deadline_ns;
    bool deadline_active;
    unsigned tty_observed_bytes;
    /* Exact byte length of the issuing read/readv TTY request. The
     * scheduler checks this snapshot, never foreign user iovec memory. */
    uint64_t tty_requested_bytes;
    /* Poll interest records OPEN-DESCRIPTION slots, not pipe numbers or
     * Task-local FDs. All providers use this one readiness representation. */
    struct nas_slot_mask poll_interest_read, poll_interest_write;
    bool poll_tty_read;
    /* poll/ppoll/select retain one copied interest set and ALL referenced
     * OpenFiles across a native park. This pointer is Task-owned, never
     * inherited by fork, and does not depend on mutable user FD integers. */
    struct nas_poll_snapshot *poll_snapshot;
    void (*poll_snapshot_release)(struct nas_poll_snapshot *);
    /* accept/control/epoll each wait on ONE original File. The generic
     * release hook covers completed, interrupted and exited Tasks. */
    unsigned description_slot;
    void (*description_release)(unsigned slot);
    /* A blocking native Netconn accept owns a distinct unpublished OpenFile
     * lease. On EINTR/Task exit cancel its worker command BEFORE releasing
     * the lease; late accepted connections must never target a reused slot. */
    struct nas_fd_slot_lease accept_lease;
    void (*accept_lease_cancel)(unsigned listener_slot,
                                 struct nas_fd_slot_lease lease);
    uint64_t futex_addr;
    uint32_t futex_mask;
    bool futex_woken;
};

struct nas_task {
    uint64_t pid, ppid;
    /* Real supplementary root groups, inherited by fork/clone and preserved
     * by exec like Linux process credentials; primary uid/gid remain root. */
    struct nas_credentials credentials;
    uint64_t tgid; /* getpid: thread group; pid remains unique gettid */
    bool is_thread; /* CLONE_THREAD tasks are never wait4 children */
    bool group_exit_pending; /* leader exited via SYS_exit; retain VM and FDs for peers */
    /* Stable thread-group leader identity. Address-space ownership is mm,
     * while FS, files and signal dispositions have independent owners. */
    struct nas_task *group_leader;
    /* Linux process group + session identity, independent of CPU/VM. */
    uint64_t pgid, sid;
    /* Linux ioprio value: class in bits 15:13, class data in bits 12:0.
     * Fork/clone inherits this task-local I/O priority, exec preserves it. */
    uint16_t ioprio;
    char comm[16]; /* Linux per-thread PR_SET_NAME, inherited at fork. */
    bool execed; /* parent may not setpgid(child) after successful exec */
#ifdef NAS_ENABLE_M257_DEBIAN_SHUTDOWN
    /* Kernel-owned successful exec provenance, never derived from prctl
     * task comm or user-supplied argv. Fork inherits the same ELF image;
     * a later exec replaces this flag transactionally at commit. */
    bool m257_original_debian_halt;
#endif
    /* Immutable executable argv snapshot; incomplete overlong vectors
     * are not exposed as fabricated procfs command lines. */
    char commandline[1024];
    uint16_t commandline_bytes;
    /* Single-CPU elapsed Task occupancy, including syscall kernel time;
     * does not pretend to separate user/system CPU instructions. */
    uint64_t cpu_runtime_ns;
    /* Real scheduler CPU occupancy of already released sibling threads;
     * retained by the group leader for Linux RUSAGE_SELF. */
    uint64_t exited_thread_cpu_ns;
    /* Real CPU occupancy of waited child processes, including their own
     * previously waited descendants; Linux RUSAGE_CHILDREN excludes zombies
     * until the parent actually reaps them. */
    uint64_t waited_children_cpu_ns;
    enum nas_task_state state;
    uint32_t exit_code;
    uint32_t termination_signal; /* Linux wait4 WIFSIGNALED status */
    /* Stop is orthogonal to an outstanding, parked syscall. Save whether
     * SIGCONT restores READY (runnable) or BLOCKED (pending replay). */
    enum nas_task_state stopped_from;
    bool stop_report_pending, continue_report_pending;
    /* ptrace ownership is TASK-local; not inherited by fork or CLONE_THREAD.
     * A tracer sees real SIGSTOP events through its existing wait4 owner. */
    uint64_t ptrace_tracer_pid;
    uint64_t ptrace_options;
    uint64_t ptrace_call[7]; /* raw native Linux nr + six register args */
    uint64_t ptrace_ip,ptrace_sp,ptrace_result;
    /* phase: 0=signal/other, 1=syscall entry, 2=syscall exit. */
    uint8_t ptrace_phase;
    bool ptrace_trace_syscalls,ptrace_skip_entry_once;
    uint8_t ptrace_event; /* Linux PTRACE_EVENT_*; zero when no event */
    uint64_t ptrace_event_message;
    bool ptrace_exec_pending_exit,ptrace_exit_event_sent;
    /* Traced child creation and true sleeping syscall completions. */
    bool ptrace_child_initial_stop,ptrace_fork_pending_exit;
    /* A traced exec/fork may publish a synthetic syscall-exit event before
     * the suspended native C frame returns. Never publish that exit twice. */
    bool ptrace_event_exit_published;
    /* One hardware user instruction per request; not inherited by fork. */
    bool ptrace_single_step;
#if defined(__riscv) && __riscv_xlen==64
    /* Single-core RV64 software single-step: one temp instruction in the
     * stopped tracee's owned VM, restored BEFORE reporting SIGTRAP. */
    uint64_t ptrace_step_addr;
    uint32_t ptrace_step_saved;
    uint8_t ptrace_step_width;
#endif
    uint32_t stop_signal;
    /* Native CPU exception siginfo for ptrace GETSIGINFO. Zeroed at
     * non-exception stops; actual #BP/#DB/BRK/EBREAK supply Linux si_code. */
    int32_t ptrace_signal_code;
    uint64_t ptrace_signal_addr;
    /* Task-owned user register snapshot. ISA-specific entry code owns its
     * live return frame; the scheduler parks the entire kernel C stack. */
    struct nas_arch_context arch;
    bool resume_valid;
    /* A blocked syscall retains its arguments and originating completion
     * provider. Its saved kernel continuation runs only in its own MM. */
    struct nas_task_wait wait; /* thread-local blocked syscall/deadline/I/O */
    struct nas_posix_timer timers[NAS_POSIX_TIMERS];
    /* Snapshot poll interest when blocking. NEVER dereference a different
     * task's user pollfd pointer during readiness checks. Each bit names a
     * shared open-file-description slot (0..NAS_OPEN_FILE_LIMIT-1). */
    /* Poll interest snapshots live in wait, not CPU context. */

    /* Owned kernel entry stack and native C continuation. Fork/clone
     * must reset all saved SP and wait links rather than inheriting the
     * parent's active kernel call chain. */
    uint64_t kernel_stack_top;
    /* Same underlying context/queue contract as native kernel workers;
     * no replay scheduler or foreign-Task frame copying remains. */
    struct nas_kernel_execution kernel_exec;
    /* Saved live exception frame while the Task's kernel C stack is parked. */
    uint64_t native_trap_frame;
    /* Independently reference-counted address space (CLONE_VM / vfork). */
    struct nas_mm *mm;
    uint64_t loaded_phdr, loaded_phnum;
    uint64_t loaded_main_entry, loaded_interp_base;
    uint64_t thread_set_tid; /* one-shot CLONE_CHILD_SETTID, first child dispatch */
    uint64_t thread_clear_tid;
    uint64_t robust_list_head; /* per-TID user robust_list_head, not inherited */
    /* Futex wait ownership lives in task.wait. */
    /* A vfork parent sleeps until exec/exit; child holds shared-VM root. */
    uint64_t vfork_child_pid, vfork_parent_pid;
    bool vfork_shared_vm;

    /* Signal dispositions, signal mask, and FS context have distinct lifetimes. */
    uint64_t blocked_signals;
    uint64_t pending_signals; /* Linux per-task pending standard signals */
    struct nas_signal_origin thread_signal_origin[65];
    struct nas_signal_group *signal_group; /* per-TGID pending, independent of leader */
    struct nas_sighand *sighand; /* CLONE_SIGHAND shares this owner */
    /* While executing a caught handler, the original full CPU/FPU state
     * remains kernel-owned until a checked rt_sigreturn from its restorer.
     * This deliberately supports one handler frame; further signals
     * remain pending until that frame returns. */
    bool signal_frame_active;
    uint64_t signal_frame_sp, signal_saved_mask;
    /* Only populated while building a native synchronous fault handler's
     * siginfo_t. This transient record is never a pending async signal. */
    bool signal_sync_info_valid;
    uint32_t signal_sync_signo;
    int32_t signal_sync_code;
    uint64_t signal_sync_address;
    /* Linux sigaltstack belongs to the calling THREAD, not shared sighand.
     * Fork inherits it, CLONE_VM threads begin disabled, exec clears it.
     * Unlike a copied signal disposition, this range is an MM address. */
    uint64_t signal_stack_sp, signal_stack_size;
    bool signal_stack_enabled;
    /* ppoll installs a temporary signal mask atomically for the wait.
     * Its original mask is restored on ALL completion paths, but a
     * pending caught signal must still be delivered after EINTR. */
    uint64_t ppoll_saved_mask;
    bool ppoll_mask_active;
    uint64_t signal_force_deliver;
    struct nas_arch_context signal_saved_arch;
    struct nas_fs_context *fs; /* CLONE_FS shares this owner */
    /* Independent Task lease; NULL selects the legacy live default. */
    struct nas_vfs_mount_view *mount_view;
    struct nas_files *files; /* CLONE_FILES owns or shares this resource */
    struct nas_fd_table *fds; /* borrowed compatibility view */
    /* Zero denotes the unified root. Fork/clone inherit the Task field;
     * exec preserves the current Task's membership. */
    uint64_t cgroup_id;

};

/* Process-owned operations (wait4, fcntl, sessions) use TGID.
 * ptrace and thread-directed operations continue to use the exact TID. */
static inline uint64_t nas_task_process_pid(const struct nas_task *t) {
    return t ? t->tgid : 0;
}
/* Called before paging_init. get_current is non-null afterwards.
 * Shared open-file-description state and hold-on-fork live in fd.h.
 */
extern struct nas_task *nas_current_task;
void nas_task_boot_init(void);
void nas_task_set_commandline(struct nas_task *,const char *const *,unsigned);
void nas_task_cpu_account_switch(struct nas_task *);
void nas_task_cpu_account_snapshot(uint64_t *busy_ns,uint64_t *idle_ns,
                                   uint64_t load_q16[3],uint64_t *switches);
bool nas_task_kernel_stack_ok(const struct nas_task *task);
struct nas_task *nas_task_current(void);
struct nas_task *nas_task_fork_slot(void);
void nas_task_release(struct nas_task *task);
/* Take a new reference before dropping the previous view. NULL restores
 * the default. Internal resource plumbing, not an isolation syscall. */
int nas_task_replace_mount_view(struct nas_task *,struct nas_vfs_mount_view *);
void nas_task_drop_mount_view(struct nas_task *);
/* Linux orphan semantics: children of an exiting non-init task are adopted
 * by PID 1 (which is responsible for eventually wait4-reaping zombies). */
void nas_task_adopt_orphans(uint64_t exiting_pid);
uint64_t nas_task_page_root(const struct nas_task *task);
uint64_t nas_task_tls_base(const struct nas_task *task);
struct nas_task *nas_task_by_pid(uint64_t pid);
struct nas_task *nas_task_at(unsigned slot);
/* TGID owns process lifetime, including a leader that exited before its peers. */
static inline bool nas_task_group_has_live_peers(const struct nas_task *leader) {
    for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
        const struct nas_task *peer=nas_task_at(i);
        if(peer && peer!=leader && peer->tgid==leader->tgid &&
           peer->state!=NAS_TASK_FREE && peer->state!=NAS_TASK_ZOMBIE)
            return true;
    }
    return false;
}
/* Borrow the published descriptor only; callers that block must take a File ref. */
static inline const struct nas_fd_entry *nas_task_fd_entry(const struct nas_task *task,
                                                           uint64_t fd) {
    if(!task || !task->fds || fd>=NAS_FD_LIMIT)return 0;
    const struct nas_fd_entry *entry=&task->fds->entries[fd];
    return entry->kind!=FD_CLOSED && nas_file_slot_live(entry->slot) &&
           !nas_open_files[entry->slot].lease_token ? entry : 0;
}
#endif
