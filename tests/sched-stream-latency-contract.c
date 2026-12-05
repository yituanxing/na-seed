/* Real native picker, wait state, and AF_UNIX rings, with synthetic Tasks.
 * Include the File providers to construct their unduplicated private state. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../kernel/task/sched_core.h"
#include "../kernel/fs/epoll.c"
#include "../kernel/fs/poll_syscall.c"
#include "../kernel/fs/file_io.c"

static struct nas_task tasks[12];
struct nas_task *nas_current_task=&tasks[0];
struct nas_open_file nas_open_files[NAS_OPEN_FILE_LIMIT];
static bool signal_ready;
static uint64_t now;
void nas_print(const char *s) {(void)s;}
void nas_dec(uint64_t n) {(void)n;}
void nas_arch_halt(void) {abort();}
void nas_fs_drop_kernel_description(unsigned slot) {(void)slot;abort();}
int nas_vfs_path_put(struct nas_vfs_path *path) {(void)path;abort();}
struct nas_task *nas_task_at(unsigned slot) {
    return slot<sizeof(tasks)/sizeof(tasks[0]) ? &tasks[slot]:NULL;
}
void *nas_heap_alloc(size_t size) {return malloc(size);}
void *nas_heap_calloc(size_t n,size_t size) {return calloc(n,size);}
bool nas_heap_free(void *p) {free(p);return true;}
uint64_t nas_arch_monotonic_ns(void) {return now;}
bool nas_signal_user_pending(const struct nas_task *t) {(void)t;return signal_ready;}
bool nas_signal_timedwait_ready(const struct nas_task *t,uint64_t address)
    {(void)t;(void)address;return false;}
bool nas_process_wait4_ready(const struct nas_task *t,uint64_t pid,uint64_t opt)
    {(void)t;(void)pid;(void)opt;return false;}
bool nas_process_waitid_ready(const struct nas_task *t,uint64_t type,uint64_t id,
                              uint64_t opt)
    {(void)t;(void)type;(void)id;(void)opt;return false;}
bool nas_fs_socket_control_ready(unsigned slot) {(void)slot;return false;}
bool nas_tty_poll_readable(void) {return false;}
bool nas_tty_read_ready(struct nas_task *t,uint64_t bytes)
    {(void)t;(void)bytes;return false;}

static uint16_t stream_poll(unsigned slot,uint16_t interest) {
    return ((interest&EP_IN) && nas_pipe_poll_readable(slot) ? EP_IN:0) |
           (nas_pipe_read_hup(slot)?EP_HUP:0);
}
static const struct nas_file_ops local_ops={.poll_description=stream_poll};
static const struct nas_file_ops epoll_ops={0};
const struct nas_file_ops *nas_fs_ops_for_kind(uint8_t kind) {
    if(kind==FD_SOCKET)return &local_ops;
    if(kind==FD_EPOLL)return &epoll_ops;
    return NULL;
}
static void retain(unsigned slot) {(void)slot;}
static void connect_pair(unsigned reader,unsigned writer) {
    nas_open_files[reader]=(struct nas_open_file){.refcount=1,.ops=&local_ops};
    nas_open_files[writer]=(struct nas_open_file){.refcount=1,.ops=&local_ops};
    assert(!nas_unix_socket_pair_ready(reader,writer));
    assert(!nas_pipe_create_socketpair(reader,writer));
}
static void close_slot(unsigned slot) {
    nas_unix_socket_release(slot);
    nas_pipe_release_description(slot);
    nas_open_files[slot]=(struct nas_open_file){0};
}
static void send_one(unsigned writer) {
    assert(nas_socket_write_amount(writer,1,true)==1);
    nas_pipe_write_byte(writer,0,0x42);
    nas_pipe_write_commit(writer,1);
}
static struct nas_task *block(unsigned slot,enum nas_syscall_op op) {
    struct nas_task *task=&tasks[slot];
    task->state=NAS_TASK_BLOCKED;
    task->resume_valid=true;
    task->wait.pending_valid=true;
    task->wait.blocked_op=op;
    return task;
}
static void mark_ready(unsigned slot) {
    tasks[slot].state=NAS_TASK_READY;
    tasks[slot].resume_valid=true;
}

int main(void) {
    enum { READER=15, WRITER=16, EP_READER=22, EP_WRITER=23, EP=28 };
    connect_pair(READER,WRITER);
    connect_pair(EP_READER,EP_WRITER);
    const unsigned polling_slot=2,epolling_slot=7;
    struct nas_task *polling=block(polling_slot,NAS_SC_poll);
    struct nas_poll_snapshot snap={
        .count=1,.watches={{.slot=READER,.events=EP_IN,.valid=true,.pinned=true}}
    };
    polling->wait.poll_snapshot=&snap;
    struct nas_task *epolling=block(epolling_slot,NAS_SC_epoll_pwait);
    struct ep_state ep={0};
    epolling->wait.description_slot=EP;
    epolling->wait.description_release=retain;
    nas_open_files[EP]=(struct nas_open_file){.refcount=1,.ops=&epoll_ops,
        .private.epoll=&ep};
    ep.watches[0]=(struct ep_watch){.used=true,.slot=EP_READER,.events=EP_IN|EP_EDGE};
    assert(!nas_task_wait_stream_rx_ready(polling));
    assert(!nas_task_wait_stream_rx_ready(epolling));
    send_one(WRITER);
    send_one(EP_WRITER);
    assert(nas_task_wait_stream_rx_ready(polling));
    assert(nas_task_wait_stream_rx_ready(epolling));
    /* Live edge mask, not the stale Task interest mask from initial arm. */
    ep.watches[0].last_ready=EP_IN;
    assert(!nas_task_wait_stream_rx_ready(epolling));
    ep.watches[0].last_ready=0;
    ep.watches[0].disabled=true;
    assert(!nas_task_wait_stream_rx_ready(epolling));
    ep.watches[0].disabled=false;
    nas_wait_io_arm(epolling,EP_READER,EP_IN,false);
    ep.watches[0].used=false;
    assert(!nas_task_wait_stream_rx_ready(epolling));
    ep.watches[0].used=true;
    snap.watches[0].pinned=false;
    assert(!nas_task_wait_stream_rx_ready(polling));
    snap.watches[0].pinned=true;
    snap.watches[0].events=EP_OUT;
    assert(!nas_task_wait_stream_rx_ready(polling));
    snap.watches[0].events=EP_IN;
    snap.selected=true;
    assert(nas_task_wait_stream_rx_ready(polling));
    snap.selected=false;
    signal_ready=true;
    assert(!nas_task_wait_stream_rx_ready(polling));
    signal_ready=false;
    polling->wait.deadline_active=true;
    polling->wait.deadline_ns=123;
    now=123;
    assert(!nas_task_wait_stream_rx_ready(polling));
    polling->wait.deadline_active=false;

    /* Keep adversarial receive waiters always ready. Both rings progress;
     * ordinary picks must use the unchanged cursor despite expedited work. */
    mark_ready(0);mark_ready(4);mark_ready(10);
    struct nas_sched_stream_policy policy={0};
    unsigned slot,seen=0,last_stream=EP_READER;
    struct nas_sched_scan ordinary;
    nas_sched_scan_init(&ordinary,0);
    for(unsigned j=0;j<50;j++) {
        bool has_credit=!policy.last_expedited;
#ifdef NAS_EXPERIMENT_READY_STREAM_BURST
        /* Advances much less than the time budget: exhaust count credit. */
        now+=1000U;
        has_credit=policy.burst_picks<NAS_SCHED_STREAM_BURST_MAX;
#endif
        unsigned ordinary_before=policy.ordinary_cursor;
        struct nas_task *selected=nas_sched_stream_pick(&policy,&slot);
        assert(selected==&tasks[slot]);
        seen|=1U<<slot;
        if(has_credit) {
            assert(policy.last_expedited);
            assert(slot==polling_slot || slot==epolling_slot);
            assert(slot!=last_stream);
            last_stream=slot;
            assert(policy.ordinary_cursor==ordinary_before);
        } else {
            unsigned expected;
            nas_sched_scan_init(&ordinary,ordinary_before);
            assert(nas_sched_scan_next(&ordinary,&expected)==selected);
            assert(slot==expected && !policy.last_expedited);
        }
    }
    assert(seen==((1U<<0)|(1U<<2)|(1U<<4)|(1U<<7)|(1U<<10)));
#ifdef NAS_EXPERIMENT_READY_STREAM_BURST
    assert(!policy.burst_picks); /* 50 handoffs finish 10 complete bursts. */
    assert(nas_sched_stream_pick(&policy,&slot));
    assert(policy.burst_picks==1);
    now=policy.burst_start_ns+NAS_SCHED_STREAM_BURST_NS-1;
    assert(nas_sched_stream_pick(&policy,&slot));
    assert(policy.burst_picks==2);
    /* Slow stream task ran for the remaining budget. Expire at equality,
     * even though count credit is left and both real providers have data. */
    now=policy.burst_start_ns+NAS_SCHED_STREAM_BURST_NS;
    unsigned expected;
    nas_sched_scan_init(&ordinary,policy.ordinary_cursor);
    struct nas_task *normal=nas_sched_scan_next(&ordinary,&expected);
    assert(normal && nas_sched_stream_pick(&policy,&slot)==normal);
    assert(!policy.last_expedited && !policy.burst_picks && slot==expected);
    assert(nas_sched_stream_pick(&policy,&slot) && policy.burst_picks==1);
    now=policy.burst_start_ns-1; /* fail closed on an anomalous clock */
    nas_sched_scan_init(&ordinary,policy.ordinary_cursor);
    normal=nas_sched_scan_next(&ordinary,&expected);
    assert(normal && nas_sched_stream_pick(&policy,&slot)==normal);
    assert(!policy.last_expedited && !policy.burst_picks && slot==expected);
#endif

    /* Direct wait reads preserve the File slot after the integer fd changes.
     * No socket transmit, empty receive/EOF, timeout, or disposed Task hint. */
    polling->wait.blocked_op=NAS_SC_read;
    struct nas_pending_io pending={.op=NAS_SC_read,.request.slot=READER};
    polling->wait.pending_io=&pending;
    assert(nas_task_wait_stream_rx_ready(polling));
    pending.op=NAS_SC_write;
    assert(!nas_task_wait_stream_rx_ready(polling));
    pending.op=NAS_SC_read;
    assert(nas_pipe_read_byte(READER,0)==0x42);
    nas_pipe_read_commit(READER,1);
    assert(!nas_task_wait_stream_rx_ready(polling));
    close_slot(WRITER);
    assert(!nas_task_wait_stream_rx_ready(polling));
    assert(nas_task_wait_ready(polling)); /* genuine HUP still wakes normally */
    polling->wait.pending_io=NULL;
    assert(!nas_task_wait_stream_rx_ready(polling));
    epolling->resume_valid=false;
    assert(!nas_task_wait_stream_rx_ready(epolling));
    close_slot(READER);
    close_slot(EP_READER);
    close_slot(EP_WRITER);
    puts("NAS_SCHED_STREAM_LATENCY_CONTRACT_PASS");
}
