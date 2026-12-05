#include <stdint.h>
#include <stdbool.h>
#include "../errno.h"
#include "../task.h"
#include "../fd.h"
#include "../pipe.h"
#include "../drivers/tty.h"
#include "../drivers/pty.h"
#include "../arch/arch.h"
#include "../arch/mmu.h"
#include "../mm/usercopy.h"
#include "../mm/heap.h"
#include "../time/clock.h"
#include "../lib/string.h"
#include "file_ops.h"
#include "../task/wait.h"
#include "epoll.h"
#include "unix_socket.h"
#include "eventfd.h"

/* Open-description-owned bounded epoll instances, not process-specific
 * syscall aliases. fd slot identity is shared across fork() and dup().
 * User pointers are touched only with the caller's current MMU active.
 * No kernel stack continuation, no app-name or ISA-dependent shortcuts. */
#define NAS_EPOLL_EVENTS_MAX NAS_FD_LIMIT
#define EP_IN   0x0001U
#define EP_PRI  0x0002U
#define EP_OUT  0x0004U
#define EP_ERR  0x0008U
#define EP_HUP  0x0010U
#define EP_RDHUP 0x2000U
#define EP_ONESHOT 0x40000000U
#define EP_EDGE 0x80000000U
#define EP_ALLOWED (EP_IN|EP_PRI|EP_OUT|EP_ERR|EP_HUP|EP_RDHUP|EP_ONESHOT|EP_EDGE)
#define EP_CLOEXEC 0x80000U

struct ep_watch {
    bool used,disabled;
    uint16_t slot;
    uint8_t kind;
    uint16_t fd;
    uint16_t last_ready;
    uint32_t events;
    uint64_t data;
};
struct ep_state {struct ep_watch watches[NAS_EPOLL_EVENTS_MAX];};
/* Provider identity is carried by the File's existing operation table.
 * Final release also needs the instance when refcount has reached zero. */
static struct ep_state *epoll_state(unsigned slot) {
    if(slot>=NAS_OPEN_FILE_LIMIT || !nas_open_files[slot].ops ||
       nas_open_files[slot].ops!=nas_fs_ops_for_kind(FD_EPOLL))return 0;
    return nas_open_files[slot].private.epoll;
}

#if defined(__x86_64__)
#define EP_EVENT_BYTES 12U
#define EP_DATA_OFFSET 4U
#else
/* asm-generic 64-bit epoll_event aligns data on an 8-byte boundary. */
#define EP_EVENT_BYTES 16U
#define EP_DATA_OFFSET 8U
#endif

static bool instance_slot(const struct nas_task *task,uint64_t fd,
                          unsigned *slot){
    const struct nas_fd_entry *entry=nas_task_fd_entry(task,fd);
    if(!entry || entry->kind!=FD_EPOLL || !epoll_state(entry->slot))return false;
    *slot=entry->slot;
    return true;
}
static uint16_t ready_now(const struct ep_watch *w,const struct nas_task *task){
    if(!w->used || w->disabled ||
       !nas_file_slot_live(w->slot))
        return 0;
    /* All kinds share one open-description operation. Future AF_INET,
     * block devices and filesystems only need to implement their own
     * poll_description callback; epoll never learns the backend type. */
    const uint16_t requested =
        (uint16_t)(w->events & (EP_IN|EP_PRI|EP_OUT|EP_RDHUP));
    const uint16_t ready =
        nas_fs_poll_description_task(w->slot,requested,task);
    /* poll providers may return additional Linux bits (e.g.
     * POLLRDNORM together with POLLIN for timerfd). epoll_wait reports
     * only the subscribed bits, plus unconditional ERR/HUP. Forwarding
     * a raw poll mask leaks unrequested events into the epoll ABI. */
    return ready & (uint16_t)(requested|EP_ERR|EP_HUP);
}
static bool instance_ready(unsigned slot,const struct nas_task *task){
    struct ep_state *state=epoll_state(slot);
    if(!state)return false;
    for(unsigned i=0;i<NAS_EPOLL_EVENTS_MAX;i++){
        struct ep_watch *w=&state->watches[i];
        uint16_t ready=ready_now(w,task);
        w->last_ready &= ready;
        if(ready && (!(w->events&EP_EDGE) || (ready & ~w->last_ready)))return true;
    }
    return false;
}
uint64_t nas_epoll_create1(uint64_t flags){
    if(flags&~EP_CLOEXEC)return (uint64_t)-EINVAL;
    struct nas_task *task=nas_current_task;
    unsigned fds[2],slots[2];
    int rc=nas_fd_reserve(task,0,1,fds,slots,"epoll_create1");
    if(rc)return (uint64_t)(int64_t)rc;
    unsigned fd=fds[0],slot=slots[0];
    struct ep_state *state=nas_heap_calloc(1,sizeof(*state));
    if(!state)return (uint64_t)-ENOMEM;
    if(!nas_fd_install_new(task,fd,slot,FD_EPOLL,0,
                           (flags&EP_CLOEXEC)!=0)) {
        (void)nas_heap_free(state);
        return (uint64_t)-EBADF;
    }
    nas_open_files[slot].private.epoll=state;
    return fd;
}
/* Linux accepts epoll-of-epoll as long as the watch graph stays acyclic
 * and bounded. The physical OpenFile slot is the graph vertex, not the
 * process-local descriptor (dup/fork may alias one vertex). */
#define NAS_EPOLL_MAX_NEST 5U
static bool epoll_path_to(unsigned start,unsigned destination,unsigned depth) {
    if(start==destination)return true;
    if(depth>=NAS_EPOLL_MAX_NEST)return true; /* reject invalid chains */
    struct ep_state *state=epoll_state(start);
    if(!state)return false;
    for(unsigned i=0;i<NAS_EPOLL_EVENTS_MAX;i++) {
        const struct ep_watch *w=&state->watches[i];
        if(w->used && w->kind==FD_EPOLL &&
           epoll_path_to(w->slot,destination,depth+1U))return true;
    }
    return false;
}
static bool epoll_chain_too_deep(unsigned start,unsigned depth) {
    if(depth>NAS_EPOLL_MAX_NEST)return true;
    struct ep_state *state=epoll_state(start);
    if(!state)return false;
    for(unsigned i=0;i<NAS_EPOLL_EVENTS_MAX;i++) {
        const struct ep_watch *w=&state->watches[i];
        if(w->used && w->kind==FD_EPOLL &&
           epoll_chain_too_deep(w->slot,depth+1U))return true;
    }
    return false;
}
static bool epoll_graph_over_depth(void) {
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++)
        if(epoll_state(i) && epoll_chain_too_deep(i,1U))return true;
    return false;
}
static bool decode_event(uint64_t addr,uint32_t *events,uint64_t *data){
    uint8_t bytes[EP_EVENT_BYTES];
    if(!addr || !nas_user_read_bytes(addr,bytes,sizeof(bytes)))return false;
    memcpy(events,bytes,4);
    memcpy(data,bytes+EP_DATA_OFFSET,8);
    return true;
}
uint64_t nas_epoll_ctl(uint64_t epfd,uint64_t op,uint64_t fd,uint64_t event){
    struct nas_task *task=nas_current_task;
    unsigned slot;
    if(!instance_slot(task,epfd,&slot))return (uint64_t)-EBADF;
    if(op<1 || op>3)return (uint64_t)-EINVAL;
    const struct nas_fd_entry *target=nas_task_fd_entry(task,fd);
    if(!target)return (uint64_t)-EBADF;
    if(epfd==fd)return (uint64_t)-EINVAL;
    const unsigned target_slot=target->slot;
    struct ep_state *state=epoll_state(slot);
    struct ep_watch *slot_found=0,*free_watch=0;
    for(unsigned i=0;i<NAS_EPOLL_EVENTS_MAX;i++){
        struct ep_watch *w=&state->watches[i];
        if(!w->used) {if(!free_watch)free_watch=w;continue;}
        if(w->fd==fd && w->slot==target_slot)slot_found=w;
    }
    if(op==2){ /* EPOLL_CTL_DEL */
        if(!slot_found)return (uint64_t)-ENOENT;
        *slot_found=(struct ep_watch){0};
        return 0;
    }
    uint32_t events;
    uint64_t data;
    if(!decode_event(event,&events,&data))return (uint64_t)-EFAULT;
    if(events & ~EP_ALLOWED)return (uint64_t)-EINVAL;
    if(op==1){ /* EPOLL_CTL_ADD */
        if(slot_found)return (uint64_t)-EEXIST;
        if(!free_watch)return (uint64_t)-ENOSPC;
        /* A nested epoll watches an independent real event stream; adding
         * itself or an ancestor would recurse indefinitely during poll. */
        if(target->kind==FD_EPOLL &&
           epoll_path_to(target_slot,slot,0U))return (uint64_t)-ELOOP;
        *free_watch=(struct ep_watch){0};
        free_watch->used=true;
        free_watch->fd=(uint16_t)fd;
        free_watch->slot=(uint16_t)target_slot;
        free_watch->kind=target->kind;
        /* The complete graph, including ancestors of this epoll, must
         * stay within Linux's bounded nesting limit. Roll back atomically. */
        if(target->kind==FD_EPOLL && epoll_graph_over_depth()) {
            *free_watch=(struct ep_watch){0};
            return (uint64_t)-ELOOP;
        }
        slot_found=free_watch;
    }else if(!slot_found)return (uint64_t)-ENOENT;
    slot_found->events=events;
    slot_found->data=data;
    slot_found->disabled=false;
    slot_found->last_ready=0; /* MOD rearms EPOLLONESHOT. */
    return 0;
}
int nas_epoll_hold_instance(uint64_t epfd,unsigned *slot) {
    if(!slot || !instance_slot(nas_current_task,epfd,slot))return -EBADF;
    return nas_fd_hold_description(*slot) ? 0:-ENFILE;
}
uint64_t nas_epoll_wait_description(unsigned slot,uint64_t out,
                                    uint64_t maximum,uint64_t timeout){
    struct nas_task *task=nas_current_task;
    struct ep_state *state=epoll_state(slot);
    if(!nas_file_slot_live(slot) || !state)
        return (uint64_t)-EBADF;
    if(maximum==0 || (int64_t)maximum<0 || maximum>INT32_MAX)
        return (uint64_t)-EINVAL;
    const uint64_t maxcopy=maximum<NAS_EPOLL_EVENTS_MAX?maximum:NAS_EPOLL_EVENTS_MAX;
    if(out>=USER_LIMIT || maxcopy>(USER_LIMIT-out)/EP_EVENT_BYTES)
        return (uint64_t)-EFAULT;
    /* Validate the complete requested output window before consuming an
     * edge/ONESHOT event or parking on an unwritable userspace buffer. */
    if(!nas_user_prepare_write(out,maxcopy*EP_EVENT_BYTES))
        return (uint64_t)-EFAULT;
    uint64_t done=0;
    for(unsigned i=0;i<NAS_EPOLL_EVENTS_MAX && done<maximum;i++){
        struct ep_watch *w=&state->watches[i];
        uint16_t ready=ready_now(w,task);
        w->last_ready &= ready;
        if(!ready)continue;
        if((w->events&EP_EDGE) && !(ready & ~w->last_ready))continue;
        uint8_t bytes[EP_EVENT_BYTES]={0};
        uint32_t events=ready;
        memcpy(bytes,&events,sizeof(events));
        memcpy(bytes+EP_DATA_OFFSET,&w->data,sizeof(w->data));
        if(!nas_user_write_bytes(out+done*EP_EVENT_BYTES,bytes,sizeof(bytes)))
            return (uint64_t)-EFAULT;
        done++;
        w->last_ready=ready;
        if(w->events&EP_ONESHOT)w->disabled=true;
    }
    if(done)return done;
    if((int32_t)(uint32_t)timeout==0 ||
       (task->wait.deadline_active &&
        nas_time_deadline_expired(nas_arch_monotonic_ns(),task->wait.deadline_ns)))
        return 0;
    return (uint64_t)-EAGAIN;
}
uint64_t nas_epoll_wait(uint64_t epfd,uint64_t out,uint64_t maximum,
                        uint64_t timeout) {
    unsigned slot;
    if(!instance_slot(nas_current_task,epfd,&slot))return (uint64_t)-EBADF;
    return nas_epoll_wait_description(slot,out,maximum,timeout);
}
uint16_t nas_epoll_description_poll(unsigned slot,uint16_t interests) {
    if(!nas_file_slot_live(slot))
        return 0;
    return instance_ready(slot,nas_current_task)?(interests&EP_IN):0;
}
void nas_epoll_arm_current_task(uint64_t epfd){
    unsigned slot;
    struct nas_task *task=nas_current_task;
    nas_wait_io_clear(task);
    if(!instance_slot(task,epfd,&slot))return;
    struct ep_state *state=epoll_state(slot);
    for(unsigned i=0;i<NAS_EPOLL_EVENTS_MAX;i++){
        struct ep_watch *w=&state->watches[i];
        if(!w->used || w->disabled)continue;
        /* Register ANY watched open description (including eventfd and
         * future network/device providers). No type switch in epoll.
         * TTY's external-RX pump is a separate scheduler responsibility. */
        uint16_t interest=0;
        if(w->events&(EP_IN|EP_PRI|EP_RDHUP))interest|=EP_IN;
        if(w->events&EP_OUT)interest|=EP_OUT;
        nas_wait_io_arm(task,w->slot,interest,
                        (w->kind==FD_TTY || w->kind==FD_UART));
    }
}
bool nas_epoll_task_ready(const struct nas_task *task){
    if(!task || !task->wait.description_release)return true;
    unsigned slot=task->wait.description_slot;
    if(!nas_file_slot_live(slot))return true;
    return instance_ready(slot,task);
}
#ifdef NAS_EXPERIMENT_READY_STREAM_LATENCY
bool nas_epoll_task_stream_rx_ready(const struct nas_task *task) {
    if(!task->wait.description_release ||
       !nas_file_slot_live(task->wait.description_slot))return false;
    const struct ep_state *state=epoll_state(task->wait.description_slot);
    if(!state)return false;
    for(unsigned i=0;i<NAS_EPOLL_EVENTS_MAX;i++) {
        const struct ep_watch *w=&state->watches[i];
        if(!w->used || w->disabled || !(w->events&EP_IN) ||
           !nas_wait_stream_slot_has_rx(w->slot))continue;
        uint16_t ready=ready_now(w,task);
        if((ready&EP_IN) && (!(w->events&EP_EDGE) || !(w->last_ready&EP_IN)))
            return true;
    }
    return false;
}
#endif
/* A provider's successful I/O can produce a new notification even when no
 * epoll_wait observed the intervening empty/full state. Rearm only the
 * affected readiness bits; ONESHOT remains disabled until MOD. */
void nas_epoll_notify(unsigned target,uint16_t events){
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++){
        if(!nas_file_slot_live(i))continue;
        struct ep_state *state=epoll_state(i);
        if(!state)continue;
        for(unsigned j=0;j<NAS_EPOLL_EVENTS_MAX;j++){
            struct ep_watch *w=&state->watches[j];
            if(w->used && !w->disabled && w->slot==target &&
               (w->events&EP_EDGE))
                w->last_ready &= (uint16_t)~events;
        }
    }
}
void nas_epoll_target_final_close(unsigned target){
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++){
        if(!nas_file_slot_live(i))continue;
        struct ep_state *state=epoll_state(i);
        if(!state)continue;
        for(unsigned j=0;j<NAS_EPOLL_EVENTS_MAX;j++){
            struct ep_watch *w=&state->watches[j];
            if(w->used && w->slot==target)*w=(struct ep_watch){0};
        }
    }
}
void nas_epoll_release(unsigned slot){
    struct ep_state *state=epoll_state(slot);
    if(!state)return;
    nas_open_files[slot].private.epoll=0;
    (void)nas_heap_free(state);
}
