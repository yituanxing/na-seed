/*
 * Real Alpine + NaSeed LightDM pre-exec Linux ABI probe.
 *
 * LightDM 1.32 session-child.c switches effective UID/GID temporarily to
 * create the XAUTHORITY record in the desktop user's home before spawning
 * the original session command.  Probe the precise kernel credential + DAC
 * transitions independently; NEVER create/replace the actual .Xauthority,
 * modify LightDM, or claim that a passing probe means Xfce works.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/resource.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static void fail(const char *step) {
    fprintf(stderr, "NASEED_LIGHTDM_PREEXEC_FAIL step=%s errno=%d (%s) ruid=%ld euid=%ld rgid=%ld egid=%ld\n",
            step, errno, strerror(errno), (long)getuid(), (long)geteuid(),
            (long)getgid(), (long)getegid());
    exit(2);
}
static void checked_write(int fd, const char *msg) {
    size_t n = strlen(msg);
    if(write(fd,msg,n)!=(ssize_t)n) fail("write-xauth-like-record");
}
int main(void) {
    struct passwd *u=getpwnam("desktop");
    if(!u || !u->pw_dir || u->pw_uid==0) fail("getpwnam-desktop");
    const uid_t uid=u->pw_uid;
    const gid_t gid=u->pw_gid;
    const char *path="/home/desktop/.naseed-lightdm-preexec-auth-probe";
    if(geteuid()!=0) fail("expected-root-service");
    /* Stock pam_limits queries and reapplies this priority in pam_open_session. */
    errno=0;
    if(getpriority(PRIO_PROCESS,0)!=0 || errno) fail("getpriority-self");
    errno=0;
    if(getpriority(PRIO_PROCESS,getpid())!=0 || errno) fail("getpriority-pid");
    if(setpriority(PRIO_PROCESS,0,0)!=0) fail("setpriority-noop");
    errno=0;
    if(getpriority(PRIO_PROCESS,INT_MAX)!=-1 || errno!=ESRCH)
        fail("getpriority-nonexistent");
    errno=0;
    if(getpriority(INT_MAX,0)!=-1 || errno!=EINVAL)
        fail("getpriority-selector");
    puts("NASEED_LIGHTDM_PREEXEC_PRIORITY_ABI_PASS");
    if(setegid(gid)!=0) fail("setegid-drop");
    if(seteuid(uid)!=0) fail("seteuid-drop");
    if(geteuid()!=uid || getegid()!=gid) fail("effective-ids-did-not-change");
    int fd=open(path,O_WRONLY|O_CREAT|O_TRUNC,0600);
    if(fd<0) fail("user-xauth-create");
    checked_write(fd,"MIT-MAGIC-COOKIE-1 exact-user-permission-probe");
    if(close(fd)!=0) fail("user-xauth-close");
    struct stat st;
    if(stat(path,&st)!=0) fail("user-xauth-stat");
    if(st.st_uid!=uid || (st.st_mode & 0777)!=0600) {
        errno=EACCES;
        fail("xauth-owner-or-mode");
    }
    if(seteuid(0)!=0) fail("seteuid-restore-root");
    if(setegid(0)!=0) fail("setegid-restore-root");
    if(geteuid()!=0 || getegid()!=0) fail("effective-root-not-restored");
    if(unlink(path)!=0) fail("cleanup-temp-user-record");
    puts("NASEED_LIGHTDM_PREEXEC_EUID_XAUTH_PASS");
    return 0;
}
