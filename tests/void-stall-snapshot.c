#define _GNU_SOURCE
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/user.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc,char **argv) {
    for(int i=1;i<argc;i++) {
        char *end;long pid=strtol(argv[i],&end,10);
        if(*end||pid<=1)continue;
        errno=0;
        if(ptrace(PTRACE_ATTACH,(pid_t)pid,NULL,NULL)<0) {
            printf("VOID_PTRACE_ATTACH_ERROR pid=%ld errno=%d %s\n",pid,errno,strerror(errno));
            continue;
        }
        int status=0;pid_t rc=waitpid((pid_t)pid,&status,__WALL);
        if(rc!=(pid_t)pid||!WIFSTOPPED(status)) {
            printf("VOID_PTRACE_STOP_ERROR pid=%ld rc=%ld status=0x%x errno=%d\n",pid,(long)rc,status,errno);
            ptrace(PTRACE_DETACH,(pid_t)pid,NULL,NULL);
            continue;
        }
        struct user_regs_struct regs={0};
        errno=0;
        if(ptrace(PTRACE_GETREGS,(pid_t)pid,NULL,&regs)<0) {
            printf("VOID_PTRACE_GETREGS_ERROR pid=%ld errno=%d %s\n",pid,errno,strerror(errno));
        }else{
            printf("VOID_PTRACE_SNAPSHOT pid=%ld rip=0x%llx rsp=0x%llx orig_rax=%llu rax=%llu rdi=0x%llx rsi=0x%llx rdx=0x%llx r10=0x%llx\n",
                pid,(unsigned long long)regs.rip,(unsigned long long)regs.rsp,
                (unsigned long long)regs.orig_rax,(unsigned long long)regs.rax,
                (unsigned long long)regs.rdi,(unsigned long long)regs.rsi,
                (unsigned long long)regs.rdx,(unsigned long long)regs.r10);
        }
        if(ptrace(PTRACE_DETACH,(pid_t)pid,NULL,NULL)<0)
            printf("VOID_PTRACE_DETACH_ERROR pid=%ld errno=%d\n",pid,errno);
    }
    fflush(stdout);return 0;
}
