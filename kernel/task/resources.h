#ifndef NASEED_PROCESS_RESOURCES_H
#define NASEED_PROCESS_RESOURCES_H
#include <stdint.h>
#include <stdbool.h>
#include "../fs/lookup.h"

/* Independently owned process resources, shared by explicit get/put.
 * Task leadership is never an allocation or lifetime owner. */
struct nas_fs_context {
    unsigned refs;
    uint32_t umask;
    char cwd[256];
    /* CLONE_FS shares the mount ref; fork duplicates it. */
    struct nas_fs_node cwd_node;
    bool cwd_pinned;
    /* Independent refcounted directory Dentry: parent/name updates on
     * namespace rename; CLONE_FS shares the FS context, fork gets a ref. */
    struct nas_vfs_path cwd_path;
};
struct nas_sighand {
    unsigned refs;
    uint64_t actions[65][4];
};
/* Process-directed standard signals belong to the thread group, never an
 * arbitrary TID or CLONE_SIGHAND's disposition table. CLONE_SIGHAND may
 * share dispositions outside one TGID; only CLONE_THREAD shares this owner.
 * A dead leader cannot destroy signals still pending for live workers. */
/* Coalesced standard signals retain the first sender until consumed. */
struct nas_signal_origin {uint32_t pid,uid;int32_t code;};
struct nas_signal_group {
    unsigned refs;
    uint64_t pending;
    struct nas_signal_origin origin[65];
    /* SIGCHLD is a standard (non-queued) process signal. Its latest real
     * child-exit payload is owned by the TGID so signalfd can report Linux
     * CLD_EXITED/CLD_KILLED and the actual child PID/status. */
    uint32_t sigchld_pid, sigchld_status;
    int32_t sigchld_code;
    /* ITIMER_REAL belongs to the process's signal group (not a TID,
     * disposition table, or POSIX timer ID). Survives CLONE_THREAD and
     * leader exit; fork creates a fresh, unarmed signal-group owner. */
    uint64_t itimer_real_deadline_ns, itimer_real_interval_ns;
    bool itimer_real_armed;
};
void nas_resources_system_init(void);
struct nas_fs_context *nas_fs_context_new(void);
struct nas_fs_context *nas_fs_context_copy(const struct nas_fs_context *);
struct nas_fs_context *nas_fs_context_get(struct nas_fs_context *);
void nas_fs_context_put(struct nas_fs_context *);
struct nas_sighand *nas_sighand_new(void);
struct nas_sighand *nas_sighand_copy(const struct nas_sighand *);
struct nas_sighand *nas_sighand_get(struct nas_sighand *);
void nas_sighand_put(struct nas_sighand *);
struct nas_signal_group *nas_signal_group_new(void);
struct nas_signal_group *nas_signal_group_get(struct nas_signal_group *);
void nas_signal_group_put(struct nas_signal_group *);
#endif
