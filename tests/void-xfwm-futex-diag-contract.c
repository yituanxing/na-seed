/* Host contract for the optional observer, linked to the real wait queue. */
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/task.h"
#include "../kernel/task/futex_wait.h"
#include "../kernel/syscall/ops.h"

static struct nas_mm vm,other_vm;
static struct nas_task tasks[6];
struct nas_task *nas_current_task;
static uint64_t now;
static char logbuf[4096];
static unsigned emitted;

uint64_t nas_arch_monotonic_ns(void) {return now;}
struct nas_task *nas_task_at(unsigned i) {
    return i<sizeof(tasks)/sizeof(*tasks)?&tasks[i]:NULL;
}
bool nas_task_wake_ready(struct nas_task *task) {
    assert(task->state==NAS_TASK_BLOCKED);
    task->state=NAS_TASK_READY;
    return true;
}
void nas_print(const char *s) {
    if(!strncmp(s,"[VOID XFWM FUTEX FINISH]",24U))++emitted;
    const size_t n=strlen(logbuf),len=strlen(s);
    assert(n+len<sizeof(logbuf));
    memcpy(logbuf+n,s,len+1U);
}
void nas_dec(uint64_t n) {
    char s[32];snprintf(s,sizeof(s),"%" PRIu64,n);nas_print(s);
}
void nas_hex(uint64_t n) {
    char s[32];snprintf(s,sizeof(s),"0x%016" PRIx64,n);nas_print(s);
}
static void require(const char *fragment) {
    assert(strstr(logbuf,fragment));
}
static void init(unsigned slot,uint64_t tid,uint64_t tgid,
                 struct nas_mm *mm,const char *comm) {
    assert(strlen(comm)<sizeof(tasks[slot].comm));
    strcpy(tasks[slot].comm,comm);
    tasks[slot].pid=tid;
    tasks[slot].tgid=tgid;
    tasks[slot].mm=mm;
    tasks[slot].state=NAS_TASK_READY;
}
static void park(unsigned slot,uint64_t addr) {
    struct nas_task *t=&tasks[slot];
    t->wait.futex_addr=addr;
    t->wait.futex_mask=2;
    t->wait.futex_woken=false;
    t->wait.pending_valid=true;
    t->wait.blocked_op=NAS_SC_futex;
    assert(nas_futex_wait_arm(t));
    nas_futex_diag_begin(t,0x89,4);
    t->state=NAS_TASK_BLOCKED;
}

int main(void) {
    init(0,250,250,&vm,"xfwm4");
    init(1,251,250,&vm,"xfwm4");
    init(2,252,250,&vm,"helper");
    init(3,300,300,&other_vm,"xfdesktop");
    init(4,253,250,&vm,"dead");
    tasks[4].state=NAS_TASK_ZOMBIE;
    init(5,301,301,&other_vm,"xfwm4");
    now=1000000000ULL;
    park(0,0x800);
    park(1,0x900);
    park(3,0x800);
    nas_current_task=&tasks[3];
    assert(nas_futex_wait_wake(&other_vm,0x800,1,2)==1);
    nas_futex_diag_finish(&tasks[3],0);
    nas_current_task=&tasks[2];
    assert(nas_futex_wait_wake(&vm,0x800,1,1)==0);
    assert(nas_futex_wait_requeue(&vm,0x800,0x880,1)==1);
    now=2000000000ULL;
    nas_futex_diag_status(&tasks[0],now);
    require("seq=1 start_ms=1000 age_ms=1000");
    require("origin=0x0000000000000800 key=0x0000000000000880");
    require("cmdflags=0x0000000000000089 expect=0x0000000000000004");
    require("wake_attempts=1 moves=1 last_move_tid=252 queued=1");
    require("peer_tid=251/state=3/cpu_ms=0");
    require("peer_tid=253/state=4");
    assert(!strstr(logbuf,"peer_tid=300"));
    assert(!strstr(logbuf,"peer_tid=301"));

    logbuf[0]=0;
    tasks[2].cpu_runtime_ns=805000000ULL;
    assert(nas_futex_wait_wake(&vm,0x880,1,2)==1);
    now=2250000000ULL;
    nas_futex_diag_finish(&tasks[0],0);
    nas_futex_wait_cancel(&tasks[0]); /* already detached, safe */
    require("wake_attempts=2");
    require("result=0x0000000000000000 wake_tid=252 wake_tgid=250");
    require("wake_ms=2000 wake_cpu_ms=805 wake_to_return_ms=250");
    assert(emitted==1);
    logbuf[0]=0;
    nas_futex_diag_status(&tasks[0],now);
    assert(!*logbuf);

    park(0,0x800);
    now+=2000;
    nas_futex_diag_finish(&tasks[0],(uint64_t)-4);
    nas_futex_wait_cancel(&tasks[0]);
    assert(!*logbuf); /* normal fast waits can't fill the long-wait budget */

    for(unsigned i=0;i<28U;i++){
        logbuf[0]=0;
        park(0,0x800);
        now+=2000000000ULL;
        nas_futex_diag_finish(&tasks[0],(uint64_t)-110);
        nas_futex_wait_cancel(&tasks[0]);
        if(i==0) {
            require("seq=3");
            require("result=0xffffffffffffff92");
            assert(!strstr(logbuf,"wake_tid="));
        }
    }
    assert(emitted==24U);
    park(0,0x800);
    nas_futex_wait_cancel(&tasks[0]);
    logbuf[0]=0;
    nas_futex_diag_status(&tasks[0],now);
    assert(!*logbuf);
    puts("VOID_XFWM_FUTEX_EPISODE_HOST_PASS");
    return 0;
}
