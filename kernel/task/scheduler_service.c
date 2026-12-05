#include <stdint.h>
#include "scheduler_service.h"
#include "kthread.h"
#include "sched_core.h"
#include "../drivers/core/bus.h"
#include "../errno.h"
#include "../arch/arch.h"

#if defined(NAS_DIAG_ALPINE_XFWM_WAIT) && !defined(__x86_64__)
#error "Alpine Xfwm wait observation is an x86_64 diagnostic"
#endif
#if defined(NAS_DIAG_VOID_XFWM_WAIT) || defined(NAS_DIAG_ALPINE_XFWM_WAIT)
#include "../task.h"
#include "../syscall/ops.h"
#ifdef NAS_DIAG_VOID_XFWM_WAIT
#include "futex_wait.h"
#endif
#include "../fs/file_ops.h"
#include "../fs/io.h"
#include "../pipe.h"
#include "../fs/unix_socket.h"
#include "../drivers/serial.h"
#include "../lib/string.h"

static const char *xfwm_wait_peer(unsigned slot) {
    /* FileOps type and the wait pin are authoritative. Do not print a
     * possibly private Unix address or access a user pointer. */
    uint8_t address[108];
    unsigned length=nas_unix_socket_name(slot,true,address), start=0;
    if(length && !address[0])start=1;
    while(length>start && !address[length-1]) length--;
    const uint8_t *name=address+start;
    length-=start;
    const char x11[]="/tmp/.X11-unix/X";
    const char system_bus[]="/run/dbus/system_bus_socket";
    const char user_run[]="/run/user/";
    if(length>=sizeof(x11) && !memcmp(name,x11,sizeof(x11)-1)) {
        unsigned i=sizeof(x11)-1;
        while(i<length && name[i]>='0' && name[i]<='9')i++;
        if(i==length)return "x11";
    }
    if(length==sizeof(system_bus)-1 &&
       !memcmp(name,system_bus,sizeof(system_bus)-1))
        return "system-bus";
    if(length>=sizeof(user_run)+3 && !memcmp(name,user_run,sizeof(user_run)-1) &&
       !memcmp(name+length-4,"/bus",4))
        return "user-bus";
    if(length) return "other-unix";
    return "no-named-unix-peer";
}

/* Only a verified AF_UNIX SOCK_STREAM pair may be sampled. The parked
 * request holds a kernel File pin on the client; this scheduler callback runs
 * without another task interleaving between reciprocal validation and read.
 * No bytes, user pointers, queue mutation, or wakeup side effects. */
static void trace_xfwm_x11_queue(const struct nas_task *task,unsigned slot,
                                  uint16_t events) {
    const struct nas_file_ops *stream=nas_fs_ops_for_kind(FD_SOCKET);
    if(!stream || !nas_file_slot_live(slot) ||
       nas_open_files[slot].ops!=stream || !nas_unix_socket_connected(slot)) {
        nas_print("/x11_queue=unknown");
        return;
    }
    int peer=nas_pipe_peer_slot(slot);
    if(peer<0 || (unsigned)peer==slot || !nas_file_slot_live((unsigned)peer) ||
       nas_open_files[peer].ops!=stream ||
       !nas_unix_socket_connected((unsigned)peer) ||
       nas_pipe_peer_slot((unsigned)peer)!=(int)slot) {
        nas_print("/x11_queue=unknown");
        nas_print("/client_hup=");nas_dec(nas_pipe_read_hup(slot));
        nas_print("/client_rd_shutdown=");nas_dec(nas_pipe_socket_read_shutdown(slot));
        nas_print("/client_wr_shutdown=");nas_dec(nas_pipe_socket_write_shutdown(slot));
        return;
    }
    int64_t client_rx=nas_pipe_read_amount(slot,UINT64_MAX,true);
    int64_t server_rx=nas_pipe_read_amount((unsigned)peer,UINT64_MAX,true);
    if((client_rx<0 && client_rx!=-EAGAIN) ||
       (server_rx<0 && server_rx!=-EAGAIN)) {
        nas_print("/x11_queue=unknown");
        return;
    }
    nas_print("/x11_server_slot=");nas_dec((unsigned)peer);
    nas_print("/client_rx=");nas_dec(client_rx>0?(uint64_t)client_rx:0);
    nas_print("/server_rx=");nas_dec(server_rx>0?(uint64_t)server_rx:0);
    nas_print("/client_hup=");nas_dec(nas_pipe_read_hup(slot));
    nas_print("/server_hup=");nas_dec(nas_pipe_read_hup((unsigned)peer));
    /* With validated stream FileOps this only takes the pipe readiness
     * path. Report the real mask for the same events as the parked watch. */
    nas_print("/client_revents=");
    nas_hex(nas_fs_poll_description_task(slot,events,task));
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
    nas_pipe_diag_alpine_x11_sample(slot);
#endif
}

#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
static const char *alpine_xfwm_op_name(uint64_t op) {
    switch(op) {
    case NAS_SC_futex: return "futex";
    case NAS_SC_poll: return "poll";
    case NAS_SC_ppoll: return "ppoll";
    case NAS_SC_select: return "select";
    case NAS_SC_pselect6: return "pselect6";
    case NAS_SC_epoll_wait: return "epoll_wait";
    case NAS_SC_epoll_pwait: return "epoll_pwait";
    case NAS_SC_read: return "read";
    case NAS_SC_readv: return "readv";
    case NAS_SC_recvfrom: return "recvfrom";
    case NAS_SC_recvmsg: return "recvmsg";
    case NAS_SC_write: return "write";
    case NAS_SC_writev: return "writev";
    default: return "other";
    }
}

static void trace_alpine_xfwm_io(const struct nas_task *task,unsigned slot) {
    const char *peer=xfwm_wait_peer(slot);
    nas_print("/peer=");nas_print(peer);
    if(strcmp(peer,"x11"))return;
    /* Direct I/O may not own a pollfd array. Use the actual parked
     * interest bits instead of assuming all blocked syscalls await RX. */
    uint16_t events=0;
    if(nas_slot_mask_test(&task->wait.poll_interest_read,slot))events|=0x0001U;
    if(nas_slot_mask_test(&task->wait.poll_interest_write,slot))events|=0x0004U;
    nas_print("/events=");nas_hex(events);
    trace_xfwm_x11_queue(task,slot,events);
}
#endif

static void trace_xfwm_wait(uint64_t now) {
    static unsigned samples;
    static uint64_t next;
    if(samples==24 || now<next)return;
    next=now+20ULL*1000*1000*1000;
    for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
        const struct nas_task *task=nas_task_at(i);
        if(!task || !task->pid || task->pid!=task->tgid ||
           task->state==NAS_TASK_FREE || task->state==NAS_TASK_ZOMBIE ||
           strcmp(task->comm,"xfwm4"))continue;
        samples++;
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
        nas_print("[ALPINE XFWM WAIT] ms=");
#else
        nas_print("[VOID XFWM WAIT] ms=");
#endif
        nas_dec(now/1000000U);
        nas_print(" pid=");nas_dec(task->pid);
        nas_print(" state=");nas_dec(task->state);
        if(task->state==NAS_TASK_BLOCKED && task->resume_valid &&
           task->wait.pending_valid) {
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
            /* x86 saves return RIP before publishing BLOCKED. RAX is not
             * a stable original syscall number once a request is parked. */
            nas_print(" op=");nas_dec(task->wait.blocked_op);
            nas_print(" syscall=");nas_print(alpine_xfwm_op_name(task->wait.blocked_op));
            nas_print(" resume_pc=");nas_hex(task->arch.resume_user_rip);
#else
            /* AArch64 block saves the SVC x8 and post-SVC ELR in the
             * task's copied arch context before publishing BLOCKED. */
            nas_print(" linux_nr=");nas_dec(task->arch.user_regs[8]);
            nas_print(" op=");nas_dec(task->wait.blocked_op);
            nas_print(" resume_pc=");nas_hex(task->arch.user_elr);
            if(task->wait.blocked_op==NAS_SC_futex) {
                nas_print(" user_lr=");nas_hex(task->arch.user_regs[30]);
                nas_futex_diag_status(task,now);
            }
#endif
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
            nas_print(" deadline_active=");nas_dec(task->wait.deadline_active);
#endif
            if(task->wait.deadline_active) {
                const uint64_t then=task->wait.deadline_ns;
                nas_print(" deadline_left_ms=");
                nas_dec(then>now?(then-now)/1000000U:0);
            }
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
            nas_fs_diag_alpine_poll_sample(task->wait.poll_snapshot);
#endif
            struct nas_wait_watch_diag watching[6];
            const unsigned count=nas_fs_diag_poll_watches(task->wait.poll_snapshot,
                                                          watching,6);
            for(unsigned w=0;w<count;w++) {
                nas_print(" watch=");nas_dec(watching[w].slot);
                nas_print("/kind=");nas_dec(watching[w].kind);
                nas_print("/events=");nas_hex(watching[w].events);
                if(watching[w].kind==FD_SOCKET) {
                    const char *peer=xfwm_wait_peer(watching[w].slot);
                    nas_print("/peer=");nas_print(peer);
                    if(!strcmp(peer,"x11"))
                        trace_xfwm_x11_queue(task,watching[w].slot,watching[w].events);
                }
            }
            const unsigned slot=task->wait.description_release ?
                                task->wait.description_slot :
                                nas_fs_diag_io_slot(task->wait.pending_io);
            if(slot<NAS_OPEN_FILE_LIMIT) {
                nas_print(" pinned_slot=");nas_dec(slot);
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
                trace_alpine_xfwm_io(task,slot);
#else
                nas_print("/peer=");nas_print(xfwm_wait_peer(slot));
#endif
            }
        }
#ifdef NAS_DIAG_VOID_XFWM_WAIT
        nas_pipe_diag_void_x11_sample(task->tgid);
#endif
        nas_print("\n");
        return;
    }
}
#endif

/* The composition root installs an ordered, fixed-capacity set of native
 * scheduler callbacks once at boot. This is NOT a second task scheduler:
 * no dynamic allocation, blocking, worker creation or driver dispatch here.
 * Registration never occurs in the IRQ path or while callbacks execute. */
#define NAS_SCHED_DEFERRED_LIMIT 12U
struct deferred_service {
    nas_sched_deferred_fn run;
    void *context;
};
static struct deferred_service services[2][NAS_SCHED_DEFERRED_LIMIT];
static unsigned service_count[2];
static bool in_services;

int nas_sched_register_deferred(enum nas_sched_service_phase phase,
                                nas_sched_deferred_fn service,void *context) {
    if((unsigned)phase>NAS_SCHED_AFTER_WORKERS || !service)return -EINVAL;
    if(in_services)return -EBUSY;
    const unsigned index=(unsigned)phase;
    for(unsigned i=0;i<service_count[index];i++)
        if(services[index][i].run==service &&
           services[index][i].context==context)return -EEXIST;
    if(service_count[index]>=NAS_SCHED_DEFERRED_LIMIT)return -ENOSPC;
    services[index][service_count[index]++]=
        (struct deferred_service){.run=service,.context=context};
    return 0;
}

static void run_services(enum nas_sched_service_phase phase) {
    in_services=true;
    const unsigned count=service_count[(unsigned)phase];
    for(unsigned i=0;i<count;i++) {
        const struct deferred_service *owner=&services[(unsigned)phase][i];
        owner->run(owner->context);
    }
    in_services=false;
}

/* Experimental bounded worker batch: several dependent native continuations
 * (NIC RX -> lwIP core -> Netconn) may advance in the same kernel turn.
 * The domain-fairness gate still alternates with ready user Tasks, and the
 * next user Task is selected after this finite batch. This is a slice-count
 * bound, NOT a wall-time bound: measure user/PTY tail latency on real QEMU. */
#define NAS_SCHED_WORKER_BATCH 4U
void nas_sched_service_kernel(void) {
    run_services(NAS_SCHED_BEFORE_WORKERS);
    const uint64_t now=nas_arch_monotonic_ns();
    (void)nas_kthread_timers_tick(now);
#if defined(NAS_DIAG_VOID_XFWM_WAIT) || defined(NAS_DIAG_ALPINE_XFWM_WAIT)
    trace_xfwm_wait(now);
#endif
    if(nas_sched_allow_kernel_slice(nas_sched_has_ready_users(),
                                    nas_kthread_runnable()))
        (void)nas_kthread_run(NAS_SCHED_WORKER_BATCH);
    run_services(NAS_SCHED_AFTER_WORKERS);
    /* Driver reclamation must never run inside an IRQ or a lwIP callback.
     * One bounded retry per ordinary scheduling boundary is enough to
     * complete a queued hot-unbind after its final consumer drops a pin. */
    (void)nas_bus_service_removals(1);
}
