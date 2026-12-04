#include "../kernel/drivers/tty.h"
#include <asm/ioctls.h>
#include <asm/termbits.h>
#include <asm-generic/ioctl.h>
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

_Static_assert(NAS_TCGETS2 == TCGETS2, "Linux TCGETS2 ioctl");
_Static_assert(sizeof(struct nas_termios2) == sizeof(struct termios2), "TCGETS2 size");
_Static_assert(offsetof(struct nas_termios2,ispeed) == offsetof(struct termios2,c_ispeed), "TCGETS2 input speed offset");
_Static_assert(offsetof(struct nas_termios2,ospeed) == offsetof(struct termios2,c_ospeed), "TCGETS2 output speed offset");

int main(void)
{
    struct nas_termios legacy;
    struct nas_termios2 extended;
    nas_termios_defaults(&legacy,NAS_TERMIOS_CONSOLE_CFLAG);
    assert(nas_termios2_snapshot(&legacy,&extended));
    assert(!memcmp(&legacy,&extended.termios,sizeof(legacy)));
    assert(extended.ispeed==38400 && extended.ospeed==38400);
    legacy.cflag=B115200 | ((uint32_t)B9600 << 16);
    assert(nas_termios2_snapshot(&legacy,&extended));
    assert(extended.ispeed==9600 && extended.ospeed==115200);
    legacy.cflag=B0;
    assert(nas_termios2_snapshot(&legacy,&extended) && !extended.ispeed && !extended.ospeed);
    legacy.cflag=BOTHER;
    assert(!nas_termios2_snapshot(&legacy,&extended));
    puts("TERMIO2_QUERY_ABI_CONTRACT_PASS");
    return 0;
}
