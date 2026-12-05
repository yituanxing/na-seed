#include <stdint.h>
#include <stdbool.h>
#include "futex_wait.h"
#include "wait_queue.h"
#include "run_state.h"
#include "../task.h"
#include "../syscall/ops.h"

#ifdef NAS_DIAG_VOID_XFWM_WAIT
#include "../arch/arch.h"
#include "../drivers/serial.h"
#include "../lib/string.h"

/* Only the original WM's main thread is sampled. Keep O(1) episode state,
 * not a new wait identity or a user-memory inspection. Existing 20s
 * scheduler samples carry episode IDs; completion lines have their own
 * cap so a stream of short lock attempts cannot hide a sustained wait. */
#define XFWM_FUTEX_LONG_NS (1000ULL*1000*1000)
#define XFWM_FUTEX_MAX_FINISH 24U
static struct {
    const struct nas_task *leader;
    uint64_t tid, sequence, started_ns, original_key, cmp_op, wake_ns;
    uint64_t wake_tid,wake_tgid,wake_cpu_ns,last_move_tid;
    uint32_t expected, attempts, moves;
    bool active,woken;
} xfwm_futex;
static unsigned xfwm_futex_finishes;

static bool diag_matches(const struct nas_task *t) {
    return t && xfwm_futex.active && xfwm_futex.leader==t &&
           xfwm_futex.tid==t->pid;
}
void nas_futex_diag_begin(const struct nas_task *t,uint64_t op,uint32_t expected) {
    if(!t || !t->pid || t->pid!=t->tgid || strcmp(t->comm,"xfwm4"))return;
    xfwm_futex.leader=t;
    xfwm_futex.tid=t->pid;
    ++xfwm_futex.sequence;
    xfwm_futex.started_ns=nas_arch_monotonic_ns();
    xfwm_futex.original_key=t->wait.futex_addr;
    xfwm_futex.cmp_op=op;
    xfwm_futex.expected=expected;
    xfwm_futex.attempts=0;
    xfwm_futex.moves=0;
    xfwm_futex.last_move_tid=0;
    xfwm_futex.wake_ns=0;
    xfwm_futex.wake_tid=0;
    xfwm_futex.wake_tgid=0;
    xfwm_futex.wake_cpu_ns=0;
    xfwm_futex.active=true;
    xfwm_futex.woken=false;
}
static uint64_t elapsed_ms(uint64_t start,uint64_t end) {
    return end>=start ? (end-start)/1000000U : 0;
}
static void print_fields(const struct nas_task *t,uint64_t now) {
    nas_print(" seq=");nas_dec(xfwm_futex.sequence);
    nas_print(" start_ms=");nas_dec(xfwm_futex.started_ns/1000000U);
    nas_print(" age_ms=");nas_dec(elapsed_ms(xfwm_futex.started_ns,now));
    nas_print(" origin=");nas_hex(xfwm_futex.original_key);
    nas_print(" key=");nas_hex(t->wait.futex_addr);
    nas_print(" cmdflags=");nas_hex(xfwm_futex.cmp_op);
    nas_print(" expect=");nas_hex(xfwm_futex.expected);
    nas_print(" mask=");nas_hex(t->wait.futex_mask);
    nas_print(" wake_attempts=");nas_dec(xfwm_futex.attempts);
    nas_print(" moves=");nas_dec(xfwm_futex.moves);
    if(xfwm_futex.moves) {
        nas_print(" last_move_tid=");nas_dec(xfwm_futex.last_move_tid);
    }
}
void nas_futex_diag_status(const struct nas_task *t,uint64_t now) {
    if(!diag_matches(t))return;
    print_fields(t,now);
    nas_print(" queued=");nas_dec(t->kernel_exec.wait.queue!=0);
    /* Brief liveness sample, not an assertion about who owns the lock.
     * A joining or condition wait may not have any mutex owner. */
    unsigned sampled=0;
    for(unsigned i=0;i<NAS_TASK_LIMIT && sampled<5;i++) {
        const struct nas_task *peer=nas_task_at(i);
        if(!peer || peer==t || !peer->pid || peer->tgid!=t->tgid ||
           peer->state==NAS_TASK_FREE)continue;
        ++sampled;
        nas_print(" peer_tid=");nas_dec(peer->pid);
        nas_print("/state=");nas_dec(peer->state);
        /* READY is a point sample, not proof of starvation. Accounted CPU
         * deltas across samples show whether the waker was being serviced. */
        nas_print("/cpu_ms=");nas_dec(peer->cpu_runtime_ns/1000000U);
#if defined(__aarch64__)
        if(peer->resume_valid && (peer->state==NAS_TASK_READY ||
                                  peer->state==NAS_TASK_BLOCKED)) {
            nas_print("/saved_pc=");nas_hex(peer->arch.user_elr);
            nas_print("/saved_lr=");nas_hex(peer->arch.user_regs[30]);
        }
#endif
        if(peer->state==NAS_TASK_BLOCKED && peer->wait.pending_valid) {
            nas_print("/op=");nas_dec(peer->wait.blocked_op);
            if(peer->wait.blocked_op==NAS_SC_futex) {
                nas_print("/key=");nas_hex(peer->wait.futex_addr);
            }
        }
    }
}
void nas_futex_diag_finish(const struct nas_task *t,uint64_t rc) {
    if(!diag_matches(t))return;
    xfwm_futex.active=false;
    const uint64_t now=nas_arch_monotonic_ns();
    if(xfwm_futex_finishes==XFWM_FUTEX_MAX_FINISH ||
       now<xfwm_futex.started_ns || now-xfwm_futex.started_ns<XFWM_FUTEX_LONG_NS)
        return;
    ++xfwm_futex_finishes;
    nas_print("[VOID XFWM FUTEX FINISH] tid=");nas_dec(t->pid);
    print_fields(t,now);
    nas_print(" result=");nas_hex(rc);
    if(xfwm_futex.woken) {
        nas_print(" wake_tid=");nas_dec(xfwm_futex.wake_tid);
        nas_print(" wake_tgid=");nas_dec(xfwm_futex.wake_tgid);
        nas_print(" wake_ms=");nas_dec(xfwm_futex.wake_ns/1000000U);
        nas_print(" wake_cpu_ms=");nas_dec(xfwm_futex.wake_cpu_ns/1000000U);
        nas_print(" wake_to_return_ms=");nas_dec(elapsed_ms(xfwm_futex.wake_ns,now));
    }
    nas_print("\n");
}
#endif

/* Stable intrusive waiter identity, per-MM address keys. Hash collision
 * filtering prevents cross-process wake on the same user virtual address. */
#define FUTEX_BUCKETS 64U
static struct nas_wait_queue queues[FUTEX_BUCKETS];
static unsigned hash(const struct nas_mm *mm,uint64_t addr) {
    uint64_t key=((uint64_t)(uintptr_t)mm>>4)^(addr>>2);
    key^=key>>16;key^=key>>32;
    return (unsigned)(key&(FUTEX_BUCKETS-1U));
}
static void notify(struct nas_wait_entry *e,void *opaque) {
    struct nas_task *t=opaque;
    if(t && &t->kernel_exec.wait==e) {
#ifdef NAS_DIAG_VOID_XFWM_WAIT
        if(diag_matches(t)) {
            xfwm_futex.woken=true;
            xfwm_futex.wake_ns=nas_arch_monotonic_ns();
            xfwm_futex.wake_tid=nas_current_task?nas_current_task->pid:0;
            xfwm_futex.wake_tgid=nas_current_task?nas_current_task->tgid:0;
            xfwm_futex.wake_cpu_ns=nas_current_task?nas_current_task->cpu_runtime_ns:0;
        }
#endif
        t->wait.futex_woken=true;
        (void)nas_task_wake_ready(t);
    }
}
bool nas_futex_wait_arm(struct nas_task *t) {
    if(!t || !t->mm || !t->wait.futex_mask ||
       t->wait.futex_woken || t->kernel_exec.wait.queue)return false;
    return nas_wait_queue_enqueue(&queues[hash(t->mm,t->wait.futex_addr)],
                                  &t->kernel_exec.wait,notify,t);
}
void nas_futex_wait_cancel(struct nas_task *t) {
#ifdef NAS_DIAG_VOID_XFWM_WAIT
    if(diag_matches(t))xfwm_futex.active=false;
#endif
    if(t)(void)nas_wait_queue_remove(&t->kernel_exec.wait);
}
struct key {struct nas_mm *mm;uint64_t addr;uint32_t mask;};
static bool matches(const struct nas_wait_entry *e,void *opaque) {
    const struct key *k=opaque;
    const struct nas_task *t=e->opaque;
    return t && t->mm==k->mm && t->wait.futex_addr==k->addr &&
        t->state==NAS_TASK_BLOCKED && t->wait.pending_valid &&
        t->wait.blocked_op==NAS_SC_futex && !t->wait.futex_woken &&
        (t->wait.futex_mask&k->mask)!=0;
}
unsigned nas_futex_wait_wake(struct nas_mm *mm,uint64_t addr,
                            unsigned max,uint32_t mask) {
    if(!mm || !max || !mask)return 0;
#ifdef NAS_DIAG_VOID_XFWM_WAIT
    const struct nas_task *t=xfwm_futex.leader;
    /* Count only eligible, exact current wait-key attempts by this VM.
     * A call may wake a different waiter or have a disjoint bitset. */
    if(diag_matches(t) && t->mm==mm && t->wait.futex_addr==addr &&
       t->state==NAS_TASK_BLOCKED && !t->wait.futex_woken &&
       xfwm_futex.attempts!=UINT32_MAX) ++xfwm_futex.attempts;
#endif
    struct key k={mm,addr,mask};
    return nas_wait_queue_wake_if(&queues[hash(mm,addr)],max,matches,&k);
}
unsigned nas_futex_wait_requeue(struct nas_mm *mm,uint64_t from,
                               uint64_t to,unsigned max) {
    if(!mm || !max || from==to)return 0;
    struct nas_wait_queue *src=&queues[hash(mm,from)];
    struct nas_wait_queue *dst=&queues[hash(mm,to)];
    struct key k={mm,from,UINT32_MAX};
    unsigned visited=src->count,moved=0;
    struct nas_wait_entry *e=src->first;
    /* Limit to the original queue length, including when src == dst.
     * Requeued nodes append to the tail and must not transfer twice. */
    while(e && visited-- && moved<max) {
        struct nas_wait_entry *next=e->next;
        if(matches(e,&k)) {
            struct nas_task *t=e->opaque;
            (void)nas_wait_queue_remove(e);
            t->wait.futex_addr=to;
            if(!nas_wait_queue_enqueue(dst,e,notify,t)) {
                t->wait.futex_addr=from;
                (void)nas_wait_queue_enqueue(src,e,notify,t);
                break;
            }
#ifdef NAS_DIAG_VOID_XFWM_WAIT
            if(diag_matches(t)) {
                if(xfwm_futex.moves!=UINT32_MAX)++xfwm_futex.moves;
                xfwm_futex.last_move_tid=nas_current_task?nas_current_task->pid:0;
            }
#endif
            ++moved;
        }
        e=next;
    }
    return moved;
}
