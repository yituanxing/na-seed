#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
/* Upstream Alpine/musl SIGUSR1 signal handoff, same as Xorg->LightDM. */
static volatile sig_atomic_t ready=0,source_pid=-1,source_uid=-1,source_code=999;
static void handler(int signo,siginfo_t *info,void *context) {
    (void)context;
    if(signo==SIGUSR1) {
        source_pid=info->si_pid;
        source_uid=info->si_uid;
        source_code=info->si_code;
        ready=1;
    }
}
int main(void) {
    sigset_t blocked,oldmask;
    if(sigemptyset(&blocked)<0 || sigaddset(&blocked,SIGUSR1)<0 ||
       sigprocmask(SIG_BLOCK,&blocked,&oldmask)<0) {perror("mask");return 1;}
    struct sigaction action={0};
    action.sa_sigaction=handler;
    action.sa_flags=SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if(sigaction(SIGUSR1,&action,NULL)<0) {perror("action");return 1;}
    pid_t parent=getpid(),child=fork();
    if(child<0) {perror("fork");return 1;}
    if(child==0) {
        if(kill(parent,SIGUSR1)<0)_exit(2);
        _exit(0);
    }
    while(!ready) {
        if(sigsuspend(&oldmask)<0 && errno!=EINTR) {
            perror("sigsuspend");return 1;
        }
    }
    int status=0;
    if(waitpid(child,&status,0)!=child || !WIFEXITED(status) ||
       WEXITSTATUS(status)!=0) {fprintf(stderr,"child failed %d\n",status);return 1;}
    if(source_pid!=child || source_uid!=(sig_atomic_t)getuid() ||
       source_code!=SI_USER) {
        fprintf(stderr,"sender pid=%d expected %d, uid=%d, code=%d\n",
            (int)source_pid,(int)child,(int)source_uid,(int)source_code);
        return 1;
    }
    puts("NASEED_REAL_ALPINE_SIGUSR1_SI_PID_PASS");
    return 0;
}
