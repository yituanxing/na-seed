#include <stdint.h>
#include <stdbool.h>
#include "../task.h"
#include "../fd.h"
#include "../errno.h"
#include "../arch/console.h"
#include "../arch/mmu.h"
#include "../mm/usercopy.h"
#include "../lib/string.h"
#include "serial.h"
#include "tty.h"
#include "vt.h"
#include "pty.h"
#include "tty_ldisc.h"
#include "core/chrdev.h"
#include "../time/clock.h"
 #include "../arch/arch.h"
/* One console TTY: POSIX session/foreground ownership and native Linux
 * TCGETS wire ABI are common. x86 COM1, RV SBI firmware console_getchar
 * and ARM PL011 provide actual RX bytes via the same nonblocking interface.
 * Independent RX staging is the device counterpart of Linux's N_TTY
 * flip buffers: readiness of a canonical line never blocks draining UART. */
#define NAS_TTY_RX_QUEUE_CAP 512U
static struct {
    uint64_t sid,pgid;
    struct nas_termios t;
    uint16_t ws_row,ws_col,ws_xpixel,ws_ypixel;
    bool rx_enabled;
    bool unsupported_input;
    unsigned pending_signum;
    struct nas_ldisc ldisc;
    uint8_t rx_queue[NAS_TTY_RX_QUEUE_CAP];
    unsigned rx_head,rx_count;
} tty;

static struct nas_chrdev_node tty_nodes[]={
    { .path="/dev/tty", .info={
        .fd_kind=FD_TTY,.dev=2,.ino=103,.rdev=(5U<<8),.mode=0020666U }},
    { .path="/dev/ttyS0", .info={
        .fd_kind=FD_TTY,.dev=2,.ino=102,.rdev=(4U<<8)|64U,.mode=0020666U }},
    { .path="/dev/console", .info={
        .fd_kind=FD_TTY,.dev=2,.ino=101,.rdev=(5U<<8)|1U,.mode=0020666U }}
};
int nas_tty_chrdev_init(void) {
    for(unsigned i=0;i<sizeof(tty_nodes)/sizeof(tty_nodes[0]);i++) {
        int rc=nas_chrdev_node_register(&tty_nodes[i]);
        if(rc)return rc;
    }
    return nas_vt_chrdev_init();
}
void nas_tty_init(void) {
    nas_vt_init();
    /* No process owns the serial controlling terminal before login opens it. */
    tty.sid=0; tty.pgid=0;
    tty.ws_row=24; tty.ws_col=80; tty.ws_xpixel=tty.ws_ypixel=0;
    tty.rx_enabled=false;
    tty.unsupported_input=false;
    tty.pending_signum=0;
    nas_ldisc_reset(&tty.ldisc);
    tty.rx_head=tty.rx_count=0;
    nas_termios_defaults(&tty.t,NAS_TERMIOS_CONSOLE_CFLAG);
}
/* Linux controlling-terminal acquisition by an ordinary open(2):
 * a session leader with no controlling terminal opening an unclaimed
 * physical TTY without O_NOCTTY=0400 may acquire the device implicitly.
 * BusyBox getty also supports the explicit TIOCSCTTY path; util-linux
 * agetty does not have to force ownership through that ioctl. */
void nas_tty_open_session(uint64_t rdev,uint64_t flags) {
    struct nas_task *task=nas_current_task;
    if(!task || (flags&0x100U) || task->pid!=task->sid ||
       tty.rx_enabled || nas_vt_controlling() || nas_pty_controlling())
        return;
    if(rdev!=((4U<<8)|64U) && rdev!=((5U<<8)|1U))return;
    tty.sid=task->sid;
    tty.pgid=task->pgid;
    tty.rx_enabled=true;
    nas_ldisc_reset(&tty.ldisc);
    tty.rx_head=tty.rx_count=0;
    tty.unsupported_input=false;
    tty.pending_signum=0;
}
bool nas_tty_enabled(void) { return tty.rx_enabled; }
bool nas_tty_background_fd(uint64_t fd) {
    return tty.rx_enabled && tty.sid &&
        nas_current_task->sid==tty.sid &&
        nas_current_task->pgid!=tty.pgid &&
        fd<NAS_FD_LIMIT &&
        nas_current_task->fds->entries[fd].kind==FD_TTY;
}
bool nas_tty_tostop(void) { return (tty.t.lflag&0000400U)!=0; }
bool nas_tty_controlling(void) {
    return tty.sid && tty.sid==nas_current_task->sid;
}
bool nas_tty_onlcr(void) {
    return tty.rx_enabled && (tty.t.oflag&5U)==5U;
}
void nas_tty_write_char(uint8_t byte) {
    if(byte=='\n'&&nas_tty_onlcr())nas_putchar('\r');
    nas_putchar((char)byte);
}
static void tty_echo(void *ignored,uint8_t b) {
    (void)ignored;nas_putchar((char)b);
}
static uint64_t pid_out(uint64_t dst,uint64_t pid) {
    uint32_t x=(uint32_t)pid;
    uint8_t b[4]={(uint8_t)x,(uint8_t)(x>>8),
                  (uint8_t)(x>>16),(uint8_t)(x>>24)};
    return nas_user_write_bytes(dst,b,4)?0:(uint64_t)-EFAULT;
}
static uint64_t pid_in(uint64_t src,int32_t *pid) {
    uint8_t b[4];
    if(!nas_user_read_bytes(src,b,4))return (uint64_t)-EFAULT;
    *pid=(int32_t)((uint32_t)b[0]|(uint32_t)b[1]<<8|
                   (uint32_t)b[2]<<16|(uint32_t)b[3]<<24);
    return 0;
}
uint64_t nas_tty_ioctl(uint64_t cmd,uint64_t arg) {
    struct nas_task *self=nas_current_task;
    switch(cmd) {
    case NAS_TCGETS2: {
        struct nas_termios2 value;
        if(!nas_termios2_snapshot(&tty.t,&value))
            return (uint64_t)-EOPNOTSUPP;
        return nas_user_write_bytes(arg,(const uint8_t *)&value,sizeof(value))?
            0:(uint64_t)-EFAULT;
    }
    case 0x5401: /* TCGETS */
        return nas_user_write_bytes(arg,(const uint8_t *)&tty.t,36)
               ? 0:(uint64_t)-EFAULT;
    case 0x5402: case 0x5403: case 0x5404: { /* TCSETS/W/F */
        struct nas_termios t;
        if(!nas_user_read_bytes(arg,(uint8_t *)&t,36))
            return (uint64_t)-EFAULT;
        if(t.line) return (uint64_t)-EINVAL;
        bool old_canon=(tty.t.lflag&0000002U)!=0;
        tty.t.iflag=t.iflag;tty.t.oflag=t.oflag;
        tty.t.cflag=t.cflag;tty.t.lflag=t.lflag;
        tty.t.line=t.line;
        for(unsigned i=0;i<19;i++)tty.t.cc[i]=t.cc[i];
        /* Switching canonical -> raw must expose already buffered bytes;
         * the old completed-line flag must not hold the hardware RX queue
         * hostage after a Vim/tmux termios transition. */
        if(old_canon && !(tty.t.lflag&0000002U)) {
            tty.ldisc.ready=false;
            tty.ldisc.eof=false;
        }
        if(cmd==0x5404) {
            /* TCSETSF flushes pending transport bytes as well as N_TTY. */
            nas_ldisc_reset(&tty.ldisc);
            tty.rx_head=tty.rx_count=0;
            tty.unsupported_input=false;
            tty.pending_signum=0;
        }
        return 0;
    }
    case 0x5413: { /* TIOCGWINSZ: serial console conventional 80x24 default */
        uint16_t ws[4]={tty.ws_row,tty.ws_col,tty.ws_xpixel,tty.ws_ypixel};
        return nas_user_write_bytes(arg,(const uint8_t *)ws,sizeof(ws))
            ? 0:(uint64_t)-EFAULT;
    }
    case 0x5414: { /* TIOCSWINSZ: set per-console terminal geometry */
        uint16_t ws[4];
        if(!nas_user_read_bytes(arg,(uint8_t *)ws,sizeof(ws)))
            return (uint64_t)-EFAULT;
        if(!ws[0]||!ws[1])return (uint64_t)-EINVAL;
        tty.ws_row=ws[0];tty.ws_col=ws[1];
        tty.ws_xpixel=ws[2];tty.ws_ypixel=ws[3];
        return 0;
    }
    case 0x540e: /* TIOCSCTTY: only owning session leader */
        if(self->pid!=self->sid) return (uint64_t)-EPERM;
        if(tty.sid && tty.sid!=self->sid) {
            /* Linux lets a root/CAP_SYS_ADMIN session leader forcibly
             * steal a controlling TTY with arg=1. This kernel currently
             * models every userspace process as root; original BusyBox
             * getty uses exactly this operation after setsid(). */
            if(arg!=1)return (uint64_t)-EPERM;
            nas_ldisc_reset(&tty.ldisc);
            tty.rx_head=tty.rx_count=0;
            tty.unsupported_input=false;
            tty.pending_signum=0;
        }
        tty.sid=self->sid;tty.pgid=self->pgid;
        tty.rx_enabled=true; /* explicit switch; old noninteractive tests safe */
        return 0;
    case 0x5422: /* TIOCNOTTY */
        if(!nas_tty_controlling()) return (uint64_t)-ENOTTY;
        if(self->pid==self->sid) {
            tty.sid=tty.pgid=0;tty.rx_enabled=false;
            nas_ldisc_reset(&tty.ldisc);
            tty.rx_head=tty.rx_count=0;
            tty.unsupported_input=false;
            tty.pending_signum=0;
        }
        return 0;
    case 0x5429: /* TIOCGSID */
        return nas_tty_controlling()?pid_out(arg,tty.sid):(uint64_t)-ENOTTY;
    case 0x540f: /* TIOCGPGRP */
        return nas_tty_controlling()?pid_out(arg,tty.pgid):(uint64_t)-ENOTTY;
    case 0x5410: { /* TIOCSPGRP */
        if(!nas_tty_controlling())return (uint64_t)-ENOTTY;
        int32_t group;uint64_t rc=pid_in(arg,&group);
        if((int64_t)rc<0)return rc;
        if(group<=0)return (uint64_t)-EINVAL;
        for(unsigned i=0;i<NAS_TASK_LIMIT;i++){
            struct nas_task *t=nas_task_at(i);
            if(t && t->state!=NAS_TASK_FREE && t->sid==tty.sid &&
               t->pgid==(uint32_t)group) {
                tty.pgid=(uint32_t)group;return 0;
            }
        }
        return (uint64_t)-EPERM;
    }
    default:return (uint64_t)-ENOTTY;
    }
}
/* Final process-group exit is the only point at which the controlling
 * session leader can release this physical console. A later getty then
 * acquires it as a different session; arbitrary sibling exits do nothing.
 * The caller has already waited for the last thread-group worker. */
void nas_tty_session_leader_exit(uint64_t sid) {
    if(!sid || tty.sid!=sid)return;
    tty.sid=tty.pgid=0;
    tty.rx_enabled=false;
    nas_ldisc_reset(&tty.ldisc);
    tty.rx_head=tty.rx_count=0;
    tty.unsupported_input=false;
    tty.pending_signum=0;
}
unsigned nas_tty_take_signal(uint64_t *sid,uint64_t *pgid) {
    unsigned sig=tty.pending_signum;
    if(sig) { *sid=tty.sid; *pgid=tty.pgid; tty.pending_signum=0; }
    return sig;
}
void nas_tty_signal_unsupported(void) { tty.unsupported_input=true; }
/* Physical RX owns this bounded staging FIFO, not the canonical reader.
 * Continue draining the actual UART after one line is ready for userspace.
 * This kernel-only pump never copies user memory or switches Task context. */
void nas_tty_pump(void) {
    if(!tty.rx_enabled || !nas_arch_console_has_rx())return;
    for(unsigned i=0;i<32 && tty.rx_count<NAS_TTY_RX_QUEUE_CAP;i++) {
        uint8_t byte;
        if(!nas_arch_console_getc(&byte))break;
         tty.rx_queue[(tty.rx_head+tty.rx_count)%NAS_TTY_RX_QUEUE_CAP]=byte;
        tty.rx_count++;
    }
    for(unsigned i=0;i<32 && tty.rx_count &&
        !tty.unsupported_input && !tty.pending_signum;i++) {
        uint8_t byte=tty.rx_queue[tty.rx_head];
        /* A completed line/full ldisc holds ordinary bytes, but Linux
         * N_TTY still recognizes ISIG controls at that boundary. Leave
         * any non-signal byte in the RX queue for the eventual reader. */
        if((tty.ldisc.ready || tty.ldisc.used==NAS_LDISC_CAPACITY) &&
           nas_ldisc_signal_event(&tty.t,byte)==NAS_LDISC_OK)break;
        tty.rx_head=(tty.rx_head+1)%NAS_TTY_RX_QUEUE_CAP;
        tty.rx_count--;
        enum nas_ldisc_event e=nas_ldisc_feed(&tty.ldisc,&tty.t,byte,tty_echo,0);
        if(e!=NAS_LDISC_OK) {
            /* NOFLSH applies to both canonical N_TTY bytes and staged
             * transport input; default Ctrl-C discards both. */
            if(!(tty.t.lflag&0000200U)) {
                nas_ldisc_reset(&tty.ldisc);
                tty.rx_head=tty.rx_count=0;
            }
            tty.pending_signum=e==NAS_LDISC_SIGNAL_INT?2U:
                e==NAS_LDISC_SIGNAL_QUIT?3U:20U;
            break;
        }
    }
}
void nas_tty_blocking_read_start(struct nas_task *task) {
    struct nas_ldisc_wait_clock clock={&task->wait.deadline_active,
        &task->wait.deadline_ns,&task->wait.tty_observed_bytes};
    nas_ldisc_noncanon_wait_start(&tty.t,tty.ldisc.used-tty.ldisc.pos,
                                  clock,nas_arch_monotonic_ns());
}
bool nas_tty_read_waitable(void) {
    /* Any supported TTY read may wait: the Task owns the monotonic timer,
     * never the UART device or an unrelated user address space. */
    return tty.rx_enabled && nas_arch_console_has_rx();
}
bool nas_tty_read_ready(struct nas_task *task,uint64_t length) {
    if(!length || !nas_tty_read_waitable())return true;
    nas_tty_pump();
    if(tty.unsupported_input || tty.pending_signum)return true;
    unsigned available=tty.ldisc.used-tty.ldisc.pos;
    if(tty.t.lflag&0000002)return tty.ldisc.ready;
    struct nas_ldisc_wait_clock clock={&task->wait.deadline_active,
        &task->wait.deadline_ns,&task->wait.tty_observed_bytes};
    return nas_ldisc_noncanon_wait_ready(&tty.t,available,length,clock,
                                          nas_arch_monotonic_ns());
}
bool nas_tty_poll_readable(void) {
    if(!tty.rx_enabled || !nas_arch_console_has_rx())return false;
    nas_tty_pump();
    if(tty.unsupported_input || tty.pending_signum)return true;
    if(tty.t.lflag&0000002)return tty.ldisc.ready;
    return nas_ldisc_noncanon_poll(&tty.t,tty.ldisc.used-tty.ldisc.pos);
}
/* Read admission is shared by scalar read and iter-style readv. The decision
 * uses the WHOLE logical request, before a usercopy iterator can split the
 * destination into pages and iovecs. Without this, VMIN=2 with [1,1] would
 * silently become two independent VMIN=1 reads. */
static uint64_t tty_read_budget(uint64_t len,bool nonblock) {
    if(!len)return 0;
    if(!tty.rx_enabled)return (uint64_t)-EAGAIN;
    if(!nas_arch_console_has_rx())return (uint64_t)-EOPNOTSUPP;
    nas_tty_pump();
    if(tty.unsupported_input)return (uint64_t)-EOPNOTSUPP;
    unsigned wanted=len>NAS_LDISC_CAPACITY?NAS_LDISC_CAPACITY:(unsigned)len;
    bool noncanon=!(tty.t.lflag&0000002);
    unsigned available=tty.ldisc.used-tty.ldisc.pos;
    bool expired=nas_current_task->wait.deadline_active &&
        nas_time_deadline_expired(nas_arch_monotonic_ns(),
                                  nas_current_task->wait.deadline_ns);
    if(noncanon)
        return nas_ldisc_noncanon_budget(&tty.t,wanted,available,
                                         nonblock,expired);
    if(!nas_ldisc_readable(&tty.ldisc,&tty.t,wanted))
        return (uint64_t)-EAGAIN;
    if(tty.ldisc.eof)return 0;
    return available<wanted?available:wanted;
}
uint64_t nas_tty_read_plan(uint64_t requested,bool nonblock) {
    uint64_t budget=tty_read_budget(requested,nonblock);
    /* The planner does not consume error state. An unsupported RX event
     * must reach the real read callback, which retires the one-shot flag. */
    if((int64_t)budget==-EOPNOTSUPP && tty.unsupported_input && requested)
        return 1;
    return budget;
}
uint64_t nas_tty_read(uint8_t *dst,uint64_t len,bool nonblock) {
    if(!len) {
        /* read_plan may admit a zero-byte canonical EOF for a nonempty
         * syscall; this zero-length provider commit retires that token. */
        if(tty.ldisc.eof && tty.ldisc.ready)nas_ldisc_reset(&tty.ldisc);
        return 0;
    }
    if(!dst)return (uint64_t)-EFAULT;
    uint64_t budget=tty_read_budget(len,nonblock);
    if(tty.unsupported_input) {
        tty.unsupported_input=false;
        return (uint64_t)-EOPNOTSUPP;
    }
    if((int64_t)budget<0)return budget;
    if(!budget) {
        if(tty.ldisc.eof && tty.ldisc.ready)nas_ldisc_reset(&tty.ldisc);
        return 0;
    }
    unsigned n=(unsigned)budget;
    memcpy(dst,tty.ldisc.bytes+tty.ldisc.pos,n);
    nas_ldisc_commit(&tty.ldisc,n);
    return n;
}
