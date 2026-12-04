#include "../kernel/errno.h"
#include "../kernel/fd.h"
#include "../kernel/fs/timerfd.h"
#include "../kernel/task.h"
#include "../kernel/time/clock.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/timex.h>

/* Native contract test: run real NaSeed clock and timerfd owners with an
 * isolated fake hardware counter and kernel userspace-copy stand-ins. */
static uint64_t now=1;
static struct nas_fd_table fds;
static struct nas_task task={.fds=&fds};
struct nas_task *nas_current_task=&task;
struct nas_open_file nas_open_files[NAS_OPEN_FILE_LIMIT];

uint64_t nas_arch_monotonic_ns(void) { return now; }
bool nas_user_read_bytes(uint64_t addr,uint8_t *dst,uint64_t len) {
    if(!addr)return false;
    memcpy(dst,(const void *)(uintptr_t)addr,(size_t)len);
    return true;
}
bool nas_user_write_bytes(uint64_t addr,const uint8_t *src,uint64_t len) {
    if(!addr)return false;
    memcpy((void *)(uintptr_t)addr,src,(size_t)len);
    return true;
}
static int64_t set(unsigned fd,unsigned flags,uint64_t sec,uint64_t ns) {
    uint64_t spec[4]={0,0,sec,ns};
    return (int64_t)nas_timerfd_settime(fd,flags,(uintptr_t)spec,0);
}
static int64_t adjust(unsigned mode,int64_t seconds,int64_t usec) {
    struct timex tx={.modes=mode,.time={.tv_sec=seconds,.tv_usec=usec}};
    return (int64_t)nas_time_adjtimex((uintptr_t)&tx);
}
static void create_fake_file(unsigned fd,unsigned clock) {
    fds.entries[fd]=(struct nas_fd_entry){.kind=FD_TIMERFD,.slot=fd};
    nas_open_files[fd].refcount=1;
    nas_open_files[fd].status_flags=0x800U;
    nas_open_files[fd].private.timerfd.clockid=clock;
}
int main(void) {
    uint8_t buf[8];
    uint64_t spec[4];
    nas_timekeeper_init(1700000000);
    create_fake_file(1,0);
    create_fake_file(2,1);
    assert(!set(1,3,INT64_MAX,0)); /* stock systemd */
    assert(!set(2,3,INT64_MAX,0)); /* flags accepted, no wall-step cancel */
    assert(set(1,3,INT64_MAX,NAS_NSEC_PER_SEC)==-EINVAL);
    assert(set(1,3,UINT64_MAX,0)==-EINVAL); /* negative signed seconds */
    assert(set(1,4,0,0)==-EINVAL);
    assert(!nas_timerfd_gettime(1,(uintptr_t)spec) && spec[2]>7000000000ULL);
    assert(!nas_timerfd_poll_slot(1,1));
    assert(adjust(ADJ_FREQUENCY,0,0)>=0);
    assert(!nas_time_realtime_step_generation());
    assert(!nas_timerfd_poll_slot(1,1));
    assert(adjust(ADJ_SETOFFSET|ADJ_NANO,1,0)>=0);
    assert(nas_time_realtime_step_generation()==1);
    assert(nas_timerfd_poll_slot(1,1)&1);
    assert(!nas_timerfd_poll_slot(2,1));
    assert(nas_timerfd_read_plan(1,8)==8 && nas_timerfd_read_plan(1,8)==8);
    assert((int64_t)nas_timerfd_read(1,buf,8)==-ECANCELED);
    assert(!nas_timerfd_poll_slot(1,1));
    assert((int64_t)nas_timerfd_read(1,buf,8)==-EAGAIN);
    assert(adjust(ADJ_SETOFFSET|ADJ_NANO,-1,0)>=0);
    assert(set(1,3,INT64_MAX,0)==-ECANCELED);
    assert(!nas_timerfd_poll_slot(1,1));
    assert(!nas_timerfd_gettime(1,(uintptr_t)spec) && spec[2]>7000000000ULL);
    assert(!set(2,0,0,10));
    now+=10;
    assert(nas_timerfd_poll_slot(2,1)&1);
    assert(nas_timerfd_read(2,buf,8)==8 && buf[0]==1);
    puts("TIMERFD_WALLSTEP_CONTRACT_PASS");
    return 0;
}
