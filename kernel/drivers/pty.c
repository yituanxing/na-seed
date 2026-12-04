#include <stdint.h>
#include <stdbool.h>
#include "../errno.h"
#include "../fd.h"
#include "../task.h"
#include "../arch/arch.h"
#include "../mm/usercopy.h"
#include "../lib/string.h"
#include "../mm/heap.h"
#include "tty.h"
#include "tty_ldisc.h"
#include "pty.h"
#include "vt.h"
#include "core/chrdev.h"

/* One multiplexor with N independently allocated master/slave pairs.
 * Two real byte queues transfer data; a slave-side line discipline and
 * termios belong to the device, never to an ISA-specific syscall number.
 * All endpoints reference shared open-description identities. */
#define PTY_RING_CAP 2048U
/* A bounded cross-PTY queue owns event order until the scheduler is safely
 * outside the writer's syscall C frame. Never overwrite an unread signal. */
#define PTY_SIGNAL_FIFO_CAP 64U
struct pty_signal_event {uint64_t sid,pgid;unsigned signo;};
static struct pty_signal_event signal_fifo[PTY_SIGNAL_FIFO_CAP];
static unsigned signal_fifo_head,signal_fifo_count;
struct pty_ring { uint8_t bytes[PTY_RING_CAP]; unsigned head,count; };
struct pty {
    bool used,master_open,locked,packet_mode;
    uint8_t packet_status; /* pending TIOCPKT control events */
    unsigned slave_descriptions;
    uint64_t sid,pgid;
    struct nas_termios termios;
    uint16_t winsize[4];
    struct nas_ldisc input;
    struct pty_ring master_input,slave_input;
};
/* Reserve only PTY index pointers: each real /dev/ptmx owner allocates
 * its own two 2 KiB rings and line discipline state. */
static struct pty *ptys[NAS_PTY_LIMIT];
static uint8_t slot_device[NAS_OPEN_FILE_LIMIT]; /* index + 1 */
static uint8_t slot_is_master[NAS_OPEN_FILE_LIMIT];
/* The same class endpoint can represent successive PTY incarnations.
 * Presence is checked on lookup AND pin; a live OpenFile owns its PTY
 * independently through the existing per-slot PTY reference. */
static struct nas_chrdev_node ptmx_node={.path="/dev/ptmx",.info={
    .fd_kind=FD_PTY_MASTER,.dev=6,.ino=2000,
    .rdev=(5U<<8)|2U,.mode=0020620U
}};
static char pts_names[NAS_PTY_LIMIT][12];
static struct nas_chrdev_node pts_nodes[NAS_PTY_LIMIT];
/* The sole active devpts superblock is backed by the genuine PTY class.
 * A new master inherits its mount's gid/mode; existing slave owners retain
 * their own mutable inode metadata until their last PTY reference closes. */
static uint32_t devpts_gid,devpts_mode=0620U,devpts_ptmxmode=0620U;
void nas_pty_devpts_configure(bool mounted,uint32_t gid,uint32_t mode,
                             uint32_t ptmxmode) {
    devpts_gid=mounted?gid:0U;
    devpts_mode=mounted?mode:0620U;
    devpts_ptmxmode=mounted?ptmxmode:0620U;
    ptmx_node.info.mode=0020000U|devpts_ptmxmode;
    for(unsigned i=0;i<NAS_PTY_LIMIT;i++) {
        if(ptys[i] && ptys[i]->used)continue;
        pts_nodes[i].info.gid=devpts_gid;
        pts_nodes[i].info.mode=0020000U|devpts_mode;
    }
}
_Static_assert(NAS_PTY_LIMIT<=10U,"PTY node names require two digits");
int nas_pty_chrdev_init(void) {
    int rc=nas_chrdev_node_register(&ptmx_node);
    if(rc)return rc;
    static const char prefix[]="/dev/pts/";
    for(unsigned i=0;i<NAS_PTY_LIMIT;i++) {
        memcpy(pts_names[i],prefix,sizeof(prefix)-1U);
        pts_names[i][sizeof(prefix)-1U]=(char)('0'+i);
        pts_names[i][sizeof(prefix)]=0;
        pts_nodes[i]=(struct nas_chrdev_node){
            .path=pts_names[i],.info={
                .fd_kind=FD_PTY_SLAVE,.unit=i,.dev=6,.ino=2000U+i,
                .rdev=(136U<<8)|i,.mode=0020620U
            },
            .present=nas_pty_present
        };
        rc=nas_chrdev_node_register(&pts_nodes[i]);
        if(rc)return rc;
    }
    return 0;
}

static bool pty_queue_signal(const struct pty *p,unsigned signum) {
    /* No controlling session / foreground process group: consume the
     * ISIG byte but never deliver it to another, unrelated session. */
    if(!p->sid || !p->pgid)return true;
    if(signal_fifo_count==PTY_SIGNAL_FIFO_CAP)return false;
    unsigned tail=(signal_fifo_head+signal_fifo_count)%PTY_SIGNAL_FIFO_CAP;
    signal_fifo[tail]=(struct pty_signal_event){p->sid,p->pgid,signum};
    signal_fifo_count++;
    return true;
}
unsigned nas_pty_take_signal(uint64_t *sid,uint64_t *pgid) {
    if(!sid || !pgid || !signal_fifo_count)return 0;
    struct pty_signal_event e=signal_fifo[signal_fifo_head];
    signal_fifo_head=(signal_fifo_head+1)%PTY_SIGNAL_FIFO_CAP;
    signal_fifo_count--;
    *sid=e.sid;*pgid=e.pgid;
    return e.signo;
}

static struct pty *get(unsigned slot) {
    unsigned id=slot<NAS_OPEN_FILE_LIMIT?slot_device[slot]:0;
    return id && id<=NAS_PTY_LIMIT && ptys[id-1] && ptys[id-1]->used ? ptys[id-1]:0;
}
unsigned nas_pty_number(unsigned slot) {
    return slot<NAS_OPEN_FILE_LIMIT && slot_device[slot] ?
           (unsigned)slot_device[slot]-1 : NAS_PTY_LIMIT;
}
bool nas_pty_present(unsigned number) {
    return number<NAS_PTY_LIMIT && ptys[number] &&
           ptys[number]->used && ptys[number]->master_open;
}
int nas_pty_new(unsigned slot) {
    if(slot>=NAS_OPEN_FILE_LIMIT || slot_device[slot])return -EINVAL;
    for(unsigned i=0;i<NAS_PTY_LIMIT;i++) {
        if(ptys[i])continue;
        struct pty *p=nas_heap_alloc(sizeof(*p));
        if(!p)return -ENOMEM;
        memset(p,0,sizeof(*p));
        p->used=p->master_open=p->locked=true;
        p->winsize[0]=24;p->winsize[1]=80;
        nas_termios_defaults(&p->termios,NAS_TERMIOS_CONSOLE_CFLAG);
        nas_ldisc_reset(&p->input);
        /* A reused /dev/pts/N is a NEW PTY incarnation. Never leak the
         * previous owner's chmod/chown metadata into this allocation. */
        pts_nodes[i].info.uid=0;
        pts_nodes[i].info.gid=devpts_gid;
        pts_nodes[i].info.mode=0020000U|devpts_mode;
        ptys[i]=p;
        slot_device[slot]=(uint8_t)(i+1);
        slot_is_master[slot]=1;
        return 0;
    }
    return -ENOSPC;
}
int nas_pty_attach(unsigned number,unsigned slot) {
    if(slot>=NAS_OPEN_FILE_LIMIT || slot_device[slot])return -EINVAL;
    if(!nas_pty_present(number))return -ENOENT;
    struct pty *p=ptys[number];
    if(p->locked)return -EIO;
    slot_device[slot]=(uint8_t)(number+1);
    slot_is_master[slot]=0;
    p->slave_descriptions++;
    return 0;
}
bool nas_pty_controlling(void) {
    uint64_t sid=nas_current_task->sid;
    if(!sid)return false;
    for(unsigned i=0;i<NAS_PTY_LIMIT;i++)
        if(ptys[i] && ptys[i]->used && ptys[i]->sid==sid)return true;
    return false;
}
void nas_pty_open_session(unsigned slot,uint64_t flags) {
    struct nas_task *task=nas_current_task;
    struct pty *p=get(slot);
    /* O_NOCTTY is 0400 octal on Linux.  A background process, a process
     * with an existing controlling tty or a non-leader can open an unlocked
     * PTY slave, but must not acquire or steal control of that terminal.
     * sshpass relies on the other case: setsid(); open(pts,O_RDWR); close();
     * the acquired controlling terminal then remains available /dev/tty. */
    if(!task || !p || slot_is_master[slot] || (flags&0x100U) ||
       task->pid!=task->sid || p->sid || nas_tty_controlling() ||
       nas_vt_controlling() || nas_pty_controlling())return;
    p->sid=task->sid;
    p->pgid=task->pgid;
}
int nas_pty_attach_controlling(unsigned slot) {
    uint64_t sid=nas_current_task->sid;
    for(unsigned i=0;sid && i<NAS_PTY_LIMIT;i++)
        if(ptys[i] && ptys[i]->used && ptys[i]->sid==sid)
            return nas_pty_attach(i,slot);
    return -ENXIO;
}
void nas_pty_release(unsigned slot) {
    struct pty *p=get(slot);
    if(!p)return;
    if(slot_is_master[slot])p->master_open=false;
    else if(p->slave_descriptions)p->slave_descriptions--;
    unsigned number=(unsigned)slot_device[slot]-1U;
    slot_device[slot]=slot_is_master[slot]=0;
    if(!p->master_open && !p->slave_descriptions) {
        ptys[number]=NULL;
        (void)nas_heap_free(p);
    }
}
static void ring_put(struct pty_ring *r,uint8_t value) {
    r->bytes[(r->head+r->count)%PTY_RING_CAP]=value;
    r->count++;
}
static uint8_t ring_take(struct pty_ring *r) {
    uint8_t value=r->bytes[r->head];
    r->head=(r->head+1)%PTY_RING_CAP;
    r->count--;
    return value;
}
/* Terminal output from slave is the master's actual input. */
static void pty_echo(void *context,uint8_t value) {
    struct pty *p=(struct pty *)context;
    if(p->master_input.count<PTY_RING_CAP)ring_put(&p->master_input,value);
}
bool nas_pty_read_ready(unsigned slot) {
    struct pty *p=get(slot);
    if(!p)return true;
    if(slot_is_master[slot])
        return p->packet_status || p->master_input.count || !p->slave_descriptions;
    if(p->termios.lflag&0000002)
        return p->input.ready || p->input.eof || !p->master_open;
    return nas_ldisc_noncanon_poll(&p->termios,p->slave_input.count) ||
           !p->master_open;
}
/* This is the scheduler's Task-owned timed read state, never a global PTY
 * timer: unrelated slave readers may have independent VMIN/VTIME waits. */
static struct nas_ldisc_wait_clock pty_wait_clock(struct nas_task *task) {
    return (struct nas_ldisc_wait_clock){&task->wait.deadline_active,
        &task->wait.deadline_ns,&task->wait.tty_observed_bytes};
}
void nas_pty_read_wait_start(unsigned slot,struct nas_task *task,
                              uint64_t requested) {
    struct pty *p=get(slot);
    if(!p || !task || slot_is_master[slot] || !requested ||
       !p->master_open || (p->termios.lflag&0000002U))return;
    nas_ldisc_noncanon_wait_start(&p->termios,p->slave_input.count,
                                   pty_wait_clock(task),nas_arch_monotonic_ns());
}
bool nas_pty_read_wait_ready(unsigned slot,struct nas_task *task,
                              uint64_t requested) {
    struct pty *p=get(slot);
    if(!p || !task || !requested || slot_is_master[slot] ||
       !p->master_open || (p->termios.lflag&0000002U))
        return nas_pty_read_ready(slot);
    return nas_ldisc_noncanon_wait_ready(&p->termios,p->slave_input.count,
                       requested,pty_wait_clock(task),nas_arch_monotonic_ns());
}
bool nas_pty_write_ready(unsigned slot) {
    struct pty *p=get(slot);
    if(!p)return true; /* wake a blocked writer to report EBADF */
    if(slot_is_master[slot]) {
        if(!p->slave_descriptions)return true; /* wake to report EIO */
        if(signal_fifo_count==PTY_SIGNAL_FIFO_CAP)return false;
        /* Canonical input is owned by N_TTY, not the raw slave ring.
         * A completed line waits for its reader and must not silently
         * consume further master writes or advertise false POLLOUT. */
        if(p->termios.lflag&0000002)
            return !p->input.ready && p->input.used<NAS_LDISC_CAPACITY;
        return p->slave_input.count<PTY_RING_CAP-2;
    }
    return !p->master_open || p->master_input.count<PTY_RING_CAP-2;
}
uint16_t nas_pty_poll(unsigned slot,uint16_t events) {
    struct pty *p=get(slot);
    if(!p)return 0x0020U; /* POLLNVAL, not a permanently asleep waiter */
    bool peer_closed=slot_is_master[slot] ?
        !p->slave_descriptions : !p->master_open;
    /* Linux poll reports HUP/ERR even when the caller requested only
     * POLLIN/POLLOUT. Unread slave output must remain POLLIN after the last
     * slave description closes: terminal emulators drain the final prompt
     * before observing HUP. A disconnected peer is not writable. */
    if(peer_closed) {
        uint16_t ready=0x0018U; /* POLLERR | POLLHUP */
        if((events&1U) && (int64_t)nas_pty_read_plan(slot,1)>0)
            ready|=1U;
        return ready;
    }
    uint16_t ready=0;
    if((events&1U) && nas_pty_read_ready(slot))ready|=1U;
    /* TIOCPKT control status is urgent data on the master endpoint. */
    if((events&2U) && slot_is_master[slot] && p->packet_status)
        ready|=2U; /* POLLPRI */
    if((events&4U) && nas_pty_write_ready(slot))ready|=4U;
    return ready;
}
/* Inspect a PTY read without consuming a queue byte or an N_TTY EOF token.
 * Short reads must validate only the bytes they can actually return: a
 * request for 1024 with four queued bytes may legally land at the end of a
 * four-byte writable user mapping. Keep this plan in lockstep with read(). */
uint64_t nas_pty_read_plan_mode(unsigned slot,uint64_t requested,
                                bool nonblocking) {
    if(!requested)return 0;
    struct pty *p=get(slot);
    if(!p)return (uint64_t)-EBADF;
    bool master=slot_is_master[slot]!=0;
    if(!master && (p->termios.lflag&0000002)) {
        if(p->input.eof && !p->input.used)return 0;
        unsigned limit=requested>NAS_LDISC_CAPACITY ?
                       NAS_LDISC_CAPACITY:(unsigned)requested;
        if(!nas_ldisc_readable(&p->input,&p->termios,limit))
            return p->master_open ? (uint64_t)-EAGAIN : 0;
        /* peek performs its own VMIN/canonical readiness check. Its
         * snapshot buffer stays kernel-owned and the line is not committed. */
        uint8_t snapshot[NAS_LDISC_CAPACITY];
        return nas_ldisc_peek(&p->input,&p->termios,snapshot,limit);
    }
    const struct pty_ring *ring=master?&p->master_input:&p->slave_input;
    if(master) {
        /* Linux TIOCPKT: control bytes are returned separately; ordinary
         * slave output is prefixed with one zero byte. Plan exactly the
         * destination size that read_mode will write before usercopy. */
        if(p->packet_mode && p->packet_status)return 1;
        if(!ring->count)return p->slave_descriptions ?
                            (uint64_t)-EAGAIN:(uint64_t)-EIO;
        if(!p->packet_mode)return requested>ring->count?ring->count:requested;
        uint64_t payload=requested-1;
        if(payload>ring->count)payload=ring->count;
        return payload+1;
    }
    if(!ring->count && !p->master_open)return 0;
    /* Hangup terminates the wait: return the buffered short tail even if
     * it is below VMIN, then EOF. A blocked read must not repark forever
     * after its master's final description closed. */
    if(!p->master_open)
        return requested>ring->count?ring->count:requested;
    bool expired=nas_current_task->wait.deadline_active &&
        nas_arch_monotonic_ns()>=nas_current_task->wait.deadline_ns;
    return nas_ldisc_noncanon_budget(&p->termios,requested,ring->count,
                                      nonblocking,expired);
}
uint64_t nas_pty_read_plan(unsigned slot,uint64_t requested) {
    return nas_pty_read_plan_mode(slot,requested,false);
}
uint64_t nas_pty_read_mode(unsigned slot,uint8_t *dst,uint64_t count,
                           bool nonblocking) {
    if(!count) {
        /* A positive-length caller whose read_plan observed canonical EOF
         * calls read(..., 0) as an explicit zero-payload EOF commit. Other
         * empty PTY reads do not alter queues, readiness or peer state. */
        struct pty *p=get(slot);
        if(p && !slot_is_master[slot] && (p->termios.lflag&0000002) &&
           p->input.eof && !p->input.used)
            nas_ldisc_reset(&p->input);
        return 0;
    }
    if(!dst)return (uint64_t)-EFAULT;
    struct pty *p=get(slot);
    if(!p)return (uint64_t)-EBADF;
    uint64_t budget=nas_pty_read_plan_mode(slot,count,nonblocking);
    if((int64_t)budget<=0) {
        /* A canonical EOF is consumed by read, never by read_plan. */
        if(!budget && !slot_is_master[slot] &&
           (p->termios.lflag&0000002) && p->input.eof && !p->input.used)
            nas_ldisc_reset(&p->input);
        return budget;
    }
    bool master=slot_is_master[slot]!=0;
    struct pty_ring *ring=master?&p->master_input:&p->slave_input;
    if(master && p->packet_mode) {
        if(p->packet_status) {
            dst[0]=p->packet_status;
            p->packet_status=0;
            return 1;
        }
        /* Data packets contain a mandatory TIOCPKT_DATA (zero) prefix.
         * A one-byte read returns the prefix without losing payload. */
        dst[0]=0;
        if(budget==1)return 1;
        unsigned payload=(unsigned)budget-1;
        unsigned first=payload;
        if(first>PTY_RING_CAP-ring->head)first=PTY_RING_CAP-ring->head;
        memcpy(dst+1,ring->bytes+ring->head,first);
        if(payload>first)memcpy(dst+1+first,ring->bytes,payload-first);
        for(unsigned i=0;i<payload;i++)(void)ring_take(ring);
        return (uint64_t)payload+1;
    }
    if(!master && (p->termios.lflag&0000002)) {
        uint8_t buffer[NAS_LDISC_CAPACITY];
        unsigned n=nas_ldisc_peek(&p->input,&p->termios,buffer,(unsigned)budget);
        /* The syscall adapter has already prepared the user destination;
         * no user virtual address crosses into the PTY data plane. */
        memcpy(dst,buffer,n);
        nas_ldisc_commit(&p->input,n);
        return n;
    }
    unsigned n=(unsigned)budget;
    /* Copy from the bounded queue, then commit only the bytes returned.
     * The common syscall adapter validates/COW-prepares the destination
     * before invoking this potentially consuming read operation. */
    unsigned first=n;
    if(first>PTY_RING_CAP-ring->head)first=PTY_RING_CAP-ring->head;
    memcpy(dst,ring->bytes+ring->head,first);
    if(n>first)memcpy(dst+first,ring->bytes,n-first);
    for(unsigned i=0;i<n;i++)(void)ring_take(ring);
    return n;
}
uint64_t nas_pty_read(unsigned slot,uint8_t *dst,uint64_t count) {
    return nas_pty_read_mode(slot,dst,count,false);
}
uint64_t nas_pty_write(unsigned slot,const uint8_t *src,uint64_t count) {
    if(!count)return 0;
    if(!src)return (uint64_t)-EFAULT;
    struct pty *p=get(slot);
    if(!p)return (uint64_t)-EBADF;
    bool master=slot_is_master[slot]!=0;
    if((master && !p->slave_descriptions) || (!master && !p->master_open))
        return (uint64_t)-EIO;
    struct pty_ring *r=master?&p->slave_input:&p->master_input;
    unsigned done=0;
    while(done<count) {
        uint8_t value=src[done];
        if(master) {
            /* N_TTY generates terminal signals with ICANON on OR off.
             * The master is often a shell/tmux in a different process
             * group; never synchronously kill the currently executing
             * writer's Task inside this syscall. */
            enum nas_ldisc_event ev=nas_ldisc_signal_event(&p->termios,value);
            if(ev!=NAS_LDISC_OK) {
                unsigned signo=ev==NAS_LDISC_SIGNAL_INT?2U:
                    ev==NAS_LDISC_SIGNAL_QUIT?3U:20U;
                if(!pty_queue_signal(p,signo))break; /* bounded, no loss */
                /* Linux NOFLSH (lflag bit 0x80) preserves both canonical
                 * and noncanonical unread input when ISIG is generated.
                 * The default clears both queues, including typed data
                 * ahead of the signal byte. */
                if(!(p->termios.lflag&0000200U)) {
                    nas_ldisc_reset(&p->input);
                    p->slave_input.head=p->slave_input.count=0;
                }
                done++;
                continue;
            }
        }
        if(master && !(p->termios.lflag&0000002)) {
            /* Noncanonical PTY input still obeys the same ICRNL/IGNCR/
             * INLCR rules as the canonical line discipline. ISIG already
             * inspected the original byte above, before translation. */
            if(value=='\r') {
                if(p->termios.iflag&0000200) {done++;continue;}
                if(p->termios.iflag&0000400)value='\n';
            } else if(value=='\n' && (p->termios.iflag&0000100))value='\r';
        }
        if(master && (p->termios.lflag&0000002)) {
            /* nas_ldisc_feed() intentionally rejects input after a full
             * canonical line. Do not count a rejected byte as written. */
            if(p->input.ready || p->input.used==NAS_LDISC_CAPACITY)break;
            enum nas_ldisc_event ev=nas_ldisc_feed(&p->input,&p->termios,
                                                    value,pty_echo,p);
            /* Already classified above, including translated CR/NL and
             * noncanonical ISIG. This branch only appends ordinary data. */
            if(ev!=NAS_LDISC_OK)return done?done:(uint64_t)-EIO;
        }else{
            if(r->count>=PTY_RING_CAP-2)break;
            if(!master && value=='\n' && (p->termios.oflag&5U)==5U)
                ring_put(r,'\r');
            ring_put(r,value);
        }
        done++;
    }
    return done?done:(uint64_t)-EAGAIN;
}
static uint64_t copy_u32(uint64_t ptr,uint32_t value) {
    return nas_user_write_bytes(ptr,(const uint8_t *)&value,4)?0:(uint64_t)-EFAULT;
}
uint64_t nas_pty_ioctl(uint64_t fd,uint64_t cmd,uint64_t arg) {
    if(fd>=NAS_FD_LIMIT)return (uint64_t)-EBADF;
    unsigned slot=nas_current_task->fds->entries[fd].slot;
    struct pty *p=get(slot);
    if(!p)return (uint64_t)-EBADF;
    bool master=slot_is_master[slot]!=0;
    switch(cmd) {
    case 0x5420ULL: { /* TIOCPKT: master packet mode, Linux tty ABI */
        if(!master)return (uint64_t)-ENOTTY;
        uint32_t enabled;
        if(!nas_user_read_bytes(arg,(uint8_t *)&enabled,4))
            return (uint64_t)-EFAULT;
        p->packet_mode=enabled!=0;
        if(!p->packet_mode)p->packet_status=0;
        return 0;
    }
    case 0x80045438ULL: /* TIOCGPKT */
        return master?copy_u32(arg,p->packet_mode?1U:0U):
                      (uint64_t)-ENOTTY;
    case 0x80045430ULL: /* TIOCGPTN */
        return master?copy_u32(arg,nas_pty_number(slot)):(uint64_t)-ENOTTY;
    case 0x40045431ULL: { /* TIOCSPTLCK */
        if(!master)return (uint64_t)-ENOTTY;
        uint32_t lock;
        if(!nas_user_read_bytes(arg,(uint8_t *)&lock,4))return (uint64_t)-EFAULT;
        p->locked=lock!=0;return 0;
    }
    case 0x80045439ULL: /* TIOCGPTLCK */
        return master?copy_u32(arg,p->locked?1U:0U):(uint64_t)-ENOTTY;
    case NAS_TCGETS2: {
        struct nas_termios2 value;
        if(!nas_termios2_snapshot(&p->termios,&value))
            return (uint64_t)-EOPNOTSUPP;
        return nas_user_write_bytes(arg,(const uint8_t *)&value,sizeof(value))?
            0:(uint64_t)-EFAULT;
    }
    case 0x5401ULL: /* TCGETS */
        return nas_user_write_bytes(arg,(const uint8_t *)&p->termios,36)
               ? 0:(uint64_t)-EFAULT;
    case 0x5402ULL:case 0x5403ULL:case 0x5404ULL: { /* TCSETS */
        struct nas_termios new_termios;
        if(!nas_user_read_bytes(arg,(uint8_t *)&new_termios,36))
            return (uint64_t)-EFAULT;
        if(new_termios.line)return (uint64_t)-EINVAL;
        p->termios=new_termios;
        if(cmd==0x5404ULL) {
            nas_ldisc_reset(&p->input);
            /* TCSETSF discards the slave's pending input. The master can
             * observe a real FLUSHREAD event when packet mode is enabled. */
            if(!master && p->packet_mode)p->packet_status|=0x01U;
        }
        return 0;
    }
    case 0x5413ULL: /* TIOCGWINSZ */
        return nas_user_write_bytes(arg,(const uint8_t *)p->winsize,8)
               ? 0:(uint64_t)-EFAULT;
    case 0x5414ULL: { /* TIOCSWINSZ */
        uint16_t size[4];
        if(!nas_user_read_bytes(arg,(uint8_t *)size,sizeof(size)))
            return (uint64_t)-EFAULT;
        if(!memcmp(p->winsize,size,sizeof(size)))return 0;
        /* The foreground group observes SIGWINCH only for real geometry
         * changes.  As with ISIG, deliver safely after the writer's C
         * frame; a full event FIFO must never silently lose a signal. */
        if(!pty_queue_signal(p,28U))return (uint64_t)-EAGAIN;
        memcpy(p->winsize,size,sizeof(size));
        return 0;
    }
    case 0x540eULL: /* TIOCSCTTY */
        if(master)return (uint64_t)-ENOTTY;
        if(nas_current_task->pid!=nas_current_task->sid)return (uint64_t)-EPERM;
        if(p->sid && p->sid!=nas_current_task->sid)return (uint64_t)-EPERM;
        p->sid=nas_current_task->sid;
        p->pgid=nas_current_task->pgid;
        return 0;
    case 0x5422ULL: /* TIOCNOTTY */
        if(p->sid!=nas_current_task->sid)return (uint64_t)-ENOTTY;
        if(nas_current_task->pid==p->sid)p->sid=p->pgid=0;
        return 0;
    case 0x5429ULL: /* TIOCGSID */
        return p->sid==nas_current_task->sid?
               copy_u32(arg,(uint32_t)p->sid):(uint64_t)-ENOTTY;
    case 0x540fULL: /* TIOCGPGRP */
        return p->sid==nas_current_task->sid?
               copy_u32(arg,(uint32_t)p->pgid):(uint64_t)-ENOTTY;
    case 0x5410ULL: { /* TIOCSPGRP */
        if(p->sid!=nas_current_task->sid)return (uint64_t)-ENOTTY;
        uint32_t group;
        if(!nas_user_read_bytes(arg,(uint8_t *)&group,4))return (uint64_t)-EFAULT;
        if(!group)return (uint64_t)-EINVAL;
        for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
            struct nas_task *task=nas_task_at(i);
            if(task && task->state!=NAS_TASK_FREE && task->sid==p->sid &&
               task->pgid==group){p->pgid=group;return 0;}
        }
        return (uint64_t)-EPERM;
    }
    default:return (uint64_t)-ENOTTY;
    }
}
