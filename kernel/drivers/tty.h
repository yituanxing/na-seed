#ifndef NASEED_TTY_H
#define NASEED_TTY_H
#include <stdint.h>
#include <stdbool.h>
struct nas_task;
struct nas_termios { uint32_t iflag,oflag,cflag,lflag; uint8_t line,cc[19]; };
/* One source of truth for native Linux N_TTY defaults. The caller supplies
 * its actual hardware c_cflag: the USB-serial FTDI link is 115200 8N1,
 * whereas the serial/PTY/virtual console use the historical B38400 mode.
 * Linux termios padding and unused control characters must remain zero. */
#define NAS_TERMIOS_CONSOLE_CFLAG (0000060U|0000200U|0004000U|0000017U)
static inline void nas_termios_defaults(struct nas_termios *t,uint32_t cflag) {
    *t=(struct nas_termios){
        .iflag=0000400U, /* ICRNL */
        .oflag=0000001U|0000004U, /* OPOST | ONLCR */
        .cflag=cflag,
        .lflag=0000001U|0000002U|0000010U, /* ISIG | ICANON | ECHO */
        .cc={[0]=3,[1]=28,[2]=127,[3]=21,[4]=4,[6]=1,[10]=26,[14]=23}
    };
}
_Static_assert(sizeof(struct nas_termios)==36,"native Linux TCGETS size");
/* Linux asm-generic TCGETS2: the same termios prefix followed by two
 * numeric rates. Legacy TCSETS carries only the encoded standard rates. */
#define NAS_TCGETS2 0x802c542aU
struct nas_termios2 { struct nas_termios termios; uint32_t ispeed,ospeed; };
_Static_assert(sizeof(struct nas_termios2)==44,"native Linux TCGETS2 size");
static inline bool nas_termios2_snapshot(const struct nas_termios *t,
                                          struct nas_termios2 *out) {
    static const uint32_t standard[]={0,50,75,110,134,150,200,300,
        600,1200,1800,2400,4800,9600,19200,38400};
    static const uint32_t extended[]={0,57600,115200,230400,460800,500000,
        576000,921600,1000000,1152000,1500000,2000000,2500000,3000000,
        3500000,4000000};
    uint32_t oc=t->cflag&0x100fU;
    uint32_t ic=(t->cflag>>16)&0x100fU;
    if(!ic)ic=oc; /* Linux input B0 means use the output rate. */
    /* BOTHER needs separately configured numeric rates, which are not
     * carried in legacy termios and not implemented by these owners. */
    if(oc==0x1000U || ic==0x1000U)return false;
    *out=(struct nas_termios2){.termios=*t,
        .ispeed=(ic&0x1000U?extended:standard)[ic&15U],
        .ospeed=(oc&0x1000U?extended:standard)[oc&15U]};
    return true;
}
void nas_tty_init(void);
void nas_tty_session_leader_exit(uint64_t sid);
/* Publish TTY class endpoints independently of the VFS namei path. */
int nas_tty_chrdev_init(void);
bool nas_tty_controlling(void);
bool nas_tty_enabled(void);
/* Genuine Linux session-leader open(2) controlling-TTY acquisition. */
void nas_tty_open_session(uint64_t rdev,uint64_t flags);
/* TTY access policy for explicit /dev/tty open-file descriptions only;
 * preserve the diagnostic raw boot serial contract. */
bool nas_tty_background_fd(uint64_t fd);
bool nas_tty_tostop(void);
bool nas_tty_onlcr(void);
void nas_tty_write_char(uint8_t byte);
/* Hardware pump -> line discipline -> task wake predicate (no usercopy).
 * Input is still polled on a real serial device until IRQ support lands. */
void nas_tty_pump(void);
bool nas_tty_read_waitable(void);
void nas_tty_blocking_read_start(struct nas_task *task);
bool nas_tty_read_ready(struct nas_task *task,uint64_t length);
bool nas_tty_poll_readable(void);
unsigned nas_tty_take_signal(uint64_t *sid,uint64_t *pgid);
void nas_tty_signal_unsupported(void);
uint64_t nas_tty_ioctl(uint64_t cmd,uint64_t arg);
/* Receive only into kernel memory; caller prepares the userspace destination
 * before the line discipline consumes any queued input. */
/* One logical read/readv request is admitted against the ORIGINAL length.
 * In particular, noncanonical VMIN must not be recalculated per iovec. */
uint64_t nas_tty_read_plan(uint64_t requested,bool nonblock);
uint64_t nas_tty_read(uint8_t *kernel_dst,uint64_t len,bool nonblock);
#endif
