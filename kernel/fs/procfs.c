/* Process information filesystem: generated task entries are read-only;
 * Linux's /proc/sys/kernel/hostname is a real privileged UTS sysctl.
 * All three LP64 ports use the same provider. */
#include "procfs.h"
#include "cgroup2.h"
#include "../task.h"
#include "../mm/frame.h"
#include "../arch/arch.h"
#include "../time/clock.h"
#include "../task/user_stack.h"
#include "../mm/vm.h"
#include "../arch/user_pt.h"
#include "vfs.h"
#include "unix_socket.h"
#include "../lib/string.h"
#include "../mm/heap.h"
#include "../errno.h"
#include "../uts.h"
#include "../ipc/sysv.h"
#include "../drivers/core/irq.h"
#include "../drivers/core/chrdev.h"
#include "../block/device.h"
#ifdef NAS_ENABLE_LWIP
#include "../../ports/lwip/network_boot.h"
#include "../drivers/port/net.h"
#endif
#include <stdint.h>
#include <stdbool.h>
#define LIMIT 1536U
struct writer {char *data; unsigned length,capacity;};
static void ch(struct writer *w,char c) {if(w->length<w->capacity)w->data[w->length++]=c;}
static void word(struct writer *w,const char *s) {while(*s)ch(w,*s++);}
static void decimal(struct writer *w,uint64_t v) {
    char digits[24];unsigned n=0;
    do {digits[n++]=(char)('0'+v%10U);v/=10U;}while(v && n<sizeof(digits));
    while(n)ch(w,digits[--n]);
}
static void octal(struct writer *w,uint64_t v) {
    char digits[24];unsigned n=0;
    do {digits[n++]=(char)('0'+(v&7U));v>>=3;}while(v && n<sizeof(digits));
    while(n)ch(w,digits[--n]);
}
static void signed_decimal(struct writer *w,int64_t v) {
    if(v<0){ch(w,'-');decimal(w,(uint64_t)-v);}
    else decimal(w,(uint64_t)v);
}
static void number_name(uint64_t value,char name[32]) {
    struct writer w={name,0,31};decimal(&w,value);name[w.length]=0;
}
static const struct nas_task *living(uint64_t pid) {
    struct nas_task *t=nas_task_by_pid(pid);
    return t && t->state!=NAS_TASK_FREE ? t : 0;
}
static bool numeric(const char *s,uint64_t *v,const char **after) {
    uint64_t id=0;unsigned count=0;
    while(*s>='0' && *s<='9') {
        if(id>(UINT64_MAX-(unsigned)(*s-'0'))/10U)return false;
        id=id*10U+(unsigned)(*s-'0');s++;count++;
    }
    if(!count || !id)return false;
    *v=id;*after=s;return true;
}
bool nas_proc_lookup(const char *path,struct nas_proc_node *out) {
    if(!path || !out)return false;
    *out=(struct nas_proc_node){0};
    if(!strcmp(path,"/proc")) {out->kind=NAS_PROC_ROOT;return true;}
    if(!strcmp(path,"/proc/self")) {
        if(!nas_current_task)return false;
        out->kind=NAS_PROC_PID_DIR;out->pid=nas_current_task->tgid;
        return living(out->pid)!=0;
    }
    if(!strcmp(path,"/proc/meminfo")) {out->kind=NAS_PROC_MEMINFO;return true;}
    if(!strcmp(path,"/proc/uptime")) {out->kind=NAS_PROC_UPTIME;return true;}
    if(!strcmp(path,"/proc/version")) {out->kind=NAS_PROC_VERSION;return true;}
    if(!strcmp(path,"/proc/cpuinfo")) {out->kind=NAS_PROC_CPUINFO;return true;}
    if(!strcmp(path,"/proc/stat")) {out->kind=NAS_PROC_STAT;return true;}
    if(!strcmp(path,"/proc/loadavg")) {out->kind=NAS_PROC_LOADAVG;return true;}
    if(!strcmp(path,"/proc/vmstat")) {out->kind=NAS_PROC_VMSTAT;return true;}
    if(!strcmp(path,"/proc/mounts")) {out->kind=NAS_PROC_MOUNTS;return true;}
    if(!strcmp(path,"/proc/filesystems")) {out->kind=NAS_PROC_FILESYSTEMS;return true;}
    if(!strcmp(path,"/proc/cmdline")) {out->kind=NAS_PROC_CMDLINE;return true;}
    if(!strcmp(path,"/proc/devices")) {out->kind=NAS_PROC_DEVICES;return true;}
    if(!strcmp(path,"/proc/partitions")) {out->kind=NAS_PROC_PARTITIONS;return true;}
    if(!strcmp(path,"/proc/locks")) {out->kind=NAS_PROC_LOCKS;return true;}
    if(!strcmp(path,"/proc/slabinfo")) {out->kind=NAS_PROC_SLABINFO;return true;}
    if(!strcmp(path,"/proc/sysvipc")) {out->kind=NAS_PROC_SYSVIPC_DIR;return true;}
    if(!strcmp(path,"/proc/sysvipc/shm")) {out->kind=NAS_PROC_SYSVIPC_SHM;return true;}
    if(!strcmp(path,"/proc/sysvipc/sem")) {out->kind=NAS_PROC_SYSVIPC_SEM;return true;}
    if(!strcmp(path,"/proc/sysvipc/msg")) {out->kind=NAS_PROC_SYSVIPC_MSG;return true;}
    if(!strcmp(path,"/proc/net")) {out->kind=NAS_PROC_NET_DIR;return true;}
    if(!strcmp(path,"/proc/net/naseed-resolv.conf")) {
        out->kind=NAS_PROC_NET_RESOLV;return true;
    }
    if(!strcmp(path,"/proc/net/dev")) {
        out->kind=NAS_PROC_NET_DEV;return true;
    }
    if(!strcmp(path,"/proc/net/unix")) {
        out->kind=NAS_PROC_NET_UNIX;return true;
    }
    if(!strcmp(path,"/proc/net/stat")) {
        out->kind=NAS_PROC_NET_STAT_DIR;return true;
    }
    if(!strcmp(path,"/proc/net/stat/rt_cache")) {
        out->kind=NAS_PROC_NET_STAT_RT_CACHE;return true;
    }
    if(!strcmp(path,"/proc/net/stat/naseed_link")) {
        out->kind=NAS_PROC_NET_STAT_NASEED_LINK;return true;
    }
    if(!strcmp(path,"/proc/sys")) {out->kind=NAS_PROC_SYS_DIR;return true;}
    if(!strcmp(path,"/proc/sys/kernel")) {out->kind=NAS_PROC_SYS_KERNEL_DIR;return true;}
    if(!strcmp(path,"/proc/sys/kernel/hostname")) {out->kind=NAS_PROC_SYS_HOSTNAME;return true;}
    if(strncmp(path,"/proc/",6))return false;
    const char *p=path+6;
    uint64_t pid=0;
    if(!numeric(p,&pid,&p)) {
        if(strncmp(p,"self/",5))return false;
        if(!nas_current_task)return false;
        pid=nas_current_task->tgid;p+=5;
        if(!*p)return false;
        p--; /* same component separator handling as the PID branch */
    }
    if(!living(pid))return false;
    out->pid=pid;
    if(!strcmp(p,"/fd")) {
        if(living(pid)->is_thread)return false;
        out->kind=NAS_PROC_FD_DIR;return true;
    }
    if(!strcmp(p,"/fdinfo")) {
        if(living(pid)->is_thread)return false;
        out->kind=NAS_PROC_FDINFO_DIR;return true;
    }
    if(!strncmp(p,"/fd/",4) || !strncmp(p,"/fdinfo/",8)) {
        const bool info=!strncmp(p,"/fdinfo/",8);
        const char *suffix=p+(info?8:4);
        uint64_t fd=0;
        if(*suffix=='0' && suffix[1]==0){fd=0;suffix++;}
        else if(!numeric(suffix,&fd,&suffix))return false;
        if(*suffix ||
           fd>=NAS_FD_LIMIT || !living(pid)->fds ||
           living(pid)->fds->entries[fd].kind==FD_CLOSED)return false;
        out->kind=info?NAS_PROC_FDINFO_FILE:NAS_PROC_FD_LINK;
        out->fd=(uint16_t)fd;return true;
    }
    if(!strcmp(p,"/task")) {
        out->kind=NAS_PROC_TASK_DIR;
        out->tgid=pid;
        return true;
    }
    if(!strncmp(p,"/task/",6)) {
        uint64_t tid=0;
        const char *suffix=0;
        if(!numeric(p+6,&tid,&suffix))return false;
        const struct nas_task *thread=living(tid);
        if(!thread || thread->tgid!=pid)return false;
        out->pid=tid;
        out->tgid=pid;
        p=suffix;
        if(!*p){out->kind=NAS_PROC_TID_DIR;return true;}
        /* Thread-local /proc status/stat/comm are regular files. */
    }
    if(!*p)out->kind=NAS_PROC_PID_DIR;
    else if(!strcmp(p,"/stat"))out->kind=NAS_PROC_PID_STAT;
    else if(!strcmp(p,"/status"))out->kind=NAS_PROC_PID_STATUS;
    else if(!strcmp(p,"/comm"))out->kind=NAS_PROC_PID_COMM;
    else if(!strcmp(p,"/cmdline"))out->kind=NAS_PROC_PID_CMDLINE;
    else if(!strcmp(p,"/statm"))out->kind=NAS_PROC_PID_STATM;
    else if(!strcmp(p,"/maps"))out->kind=NAS_PROC_PID_MAPS;
    else if(!strcmp(p,"/cgroup"))out->kind=NAS_PROC_PID_CGROUP;
    else if(!strcmp(p,"/cwd") && !living(pid)->is_thread)
        out->kind=NAS_PROC_PID_CWD_LINK;
    else if(!strcmp(p,"/mounts"))out->kind=NAS_PROC_MOUNTS;
    else if(!strcmp(p,"/mountinfo"))out->kind=NAS_PROC_PID_MOUNTINFO;
    else return false;
    return true;
}
bool nas_proc_node_from_ino(uint64_t ino,struct nas_proc_node *out) {
    if(!out)return false;
    struct nas_proc_node node={0};
    if(ino>=70000U && ino<80000U) {
        uint64_t kind=ino-70000U;
        switch(kind) {
        case NAS_PROC_ROOT:case NAS_PROC_MEMINFO:case NAS_PROC_UPTIME:
        case NAS_PROC_VERSION:case NAS_PROC_CPUINFO:case NAS_PROC_STAT:
        case NAS_PROC_LOADAVG:case NAS_PROC_VMSTAT:case NAS_PROC_MOUNTS:
        case NAS_PROC_FILESYSTEMS:case NAS_PROC_CMDLINE:
        case NAS_PROC_DEVICES:case NAS_PROC_PARTITIONS:
        case NAS_PROC_SYS_DIR:case NAS_PROC_SYS_KERNEL_DIR:
        case NAS_PROC_SYS_HOSTNAME:case NAS_PROC_LOCKS:case NAS_PROC_SLABINFO:
        case NAS_PROC_SYSVIPC_DIR:case NAS_PROC_SYSVIPC_SHM:
        case NAS_PROC_SYSVIPC_SEM:case NAS_PROC_SYSVIPC_MSG:
        case NAS_PROC_NET_DIR:case NAS_PROC_NET_RESOLV:
        case NAS_PROC_NET_DEV:case NAS_PROC_NET_STAT_DIR:
        case NAS_PROC_NET_STAT_RT_CACHE:case NAS_PROC_NET_STAT_NASEED_LINK:
        case NAS_PROC_NET_UNIX:
            node.kind=(uint8_t)kind;break;
        default:return false;
        }
    } else if(ino>=80000U) {
        uint64_t encoded=ino-80000U,pid=encoded/2048U,tag=encoded%2048U;
        const struct nas_task *task=living(pid);
        if(!pid || !task)return false;
        node.pid=pid;
        /* FD 63 tags straddle 1024. Decode FD identities before
         * thread-group tags and validate against the actual FD table. */
        if(tag>=NAS_PROC_FD_LINK &&
           (tag-NAS_PROC_FD_LINK)%16U==0 &&
           (tag-NAS_PROC_FD_LINK)/16U<NAS_FD_LIMIT) {
            node.kind=NAS_PROC_FD_LINK;
            node.fd=(uint16_t)((tag-NAS_PROC_FD_LINK)/16U);
        } else if(tag>=NAS_PROC_FDINFO_FILE &&
                  (tag-NAS_PROC_FDINFO_FILE)%16U==0 &&
                  (tag-NAS_PROC_FDINFO_FILE)/16U<NAS_FD_LIMIT) {
            node.kind=NAS_PROC_FDINFO_FILE;
            node.fd=(uint16_t)((tag-NAS_PROC_FDINFO_FILE)/16U);
        } else if(tag>=1024U) {
            uint64_t kind=tag-1024U;
            switch(kind) {
            case NAS_PROC_TASK_DIR:
                if(task->is_thread)return false;
                node.kind=(uint8_t)kind;node.tgid=pid;break;
            case NAS_PROC_TID_DIR:
            case NAS_PROC_PID_STAT:case NAS_PROC_PID_STATUS:
            case NAS_PROC_PID_COMM:case NAS_PROC_PID_CMDLINE:
            case NAS_PROC_PID_STATM:case NAS_PROC_PID_CGROUP:
            case NAS_PROC_PID_MOUNTINFO:
                node.kind=(uint8_t)kind;node.tgid=task->tgid;break;
            default:return false;
            }
        } else {
            switch(tag) {
            case NAS_PROC_PID_DIR:case NAS_PROC_PID_STAT:
            case NAS_PROC_PID_STATUS:case NAS_PROC_PID_COMM:
            case NAS_PROC_PID_CMDLINE:case NAS_PROC_PID_STATM:
            case NAS_PROC_TASK_DIR:case NAS_PROC_FD_DIR:
            case NAS_PROC_FDINFO_DIR:case NAS_PROC_PID_MAPS:
            case NAS_PROC_MOUNTS:case NAS_PROC_PID_CWD_LINK:
            case NAS_PROC_PID_CGROUP:case NAS_PROC_PID_MOUNTINFO:
                node.kind=(uint8_t)tag;break;
            default:return false;
            }
        }
        if((node.kind==NAS_PROC_FD_LINK ||
            node.kind==NAS_PROC_FDINFO_FILE) &&
           (!task->fds ||
            task->fds->entries[node.fd].kind==FD_CLOSED))
            return false;
    } else return false;
    if(nas_proc_ino(node)!=ino)return false;
    *out=node;return true;
}
bool nas_proc_directory_from_ino(uint64_t dir_ino,
                                 struct nas_proc_node *out) {
    if(!out)return false;
    struct nas_proc_node candidate;
    if(!nas_proc_node_from_ino(dir_ino,&candidate) ||
       !nas_proc_is_dir(candidate))return false;
    *out=candidate;return true;
}
bool nas_proc_find_child(uint64_t dir_ino,const char *name,
                         struct nas_proc_node *out) {
    if(!name || !name[0] || !out || strchr(name,'/'))return false;
    struct nas_proc_node parent;
    if(!nas_proc_directory_from_ino(dir_ino,&parent))return false;
    unsigned limit=NAS_TASK_LIMIT+NAS_FD_LIMIT+16U;
    for(unsigned i=0;i<limit;i++) {
        char candidate[32];
        struct nas_proc_node child;
        if(!nas_proc_child(parent,i,candidate,&child))break;
        if(!strcmp(candidate,name)){*out=child;return true;}
    }
    return false;
}
bool nas_proc_fd_link_from_ino(uint64_t ino,struct nas_proc_node *out) {
    if(!out)return false;
    struct nas_proc_node candidate;
    if(!nas_proc_node_from_ino(ino,&candidate) ||
       candidate.kind!=NAS_PROC_FD_LINK)return false;
    *out=candidate;return true;
}
bool nas_proc_dir_path(struct nas_proc_node node,char path[256]) {
    if(!path || !nas_proc_is_dir(node))return false;
    const char *prefix="/proc";unsigned p=0;
    while(prefix[p]){path[p]=prefix[p];p++;}
    if(node.kind==NAS_PROC_SYS_DIR || node.kind==NAS_PROC_SYS_KERNEL_DIR) {
        const char *suffix=node.kind==NAS_PROC_SYS_DIR?"/sys":"/sys/kernel";
        for(unsigned i=0;suffix[i];i++)path[p++]=suffix[i];
        path[p]=0;return true;
    }
    if(node.kind==NAS_PROC_SYSVIPC_DIR) {
        const char *suffix="/sysvipc";
        for(unsigned i=0;suffix[i];i++)path[p++]=suffix[i];
        path[p]=0;return true;
    }
    if(node.kind==NAS_PROC_NET_DIR) {
        const char *suffix="/net";
        for(unsigned i=0;suffix[i];i++)path[p++]=suffix[i];
        path[p]=0;return true;
    }
    if(node.kind==NAS_PROC_NET_STAT_DIR) {
        const char *suffix="/net/stat";
        for(unsigned i=0;suffix[i];i++)path[p++]=suffix[i];
        path[p]=0;return true;
    }
    if(node.kind!=NAS_PROC_ROOT) {
        uint64_t leader=node.tgid?node.tgid:node.pid;
        if(!living(leader))return false;
        path[p++]='/';char number[32];number_name(leader,number);
        for(unsigned i=0;number[i];i++)path[p++]=number[i];
        if(node.kind==NAS_PROC_FD_DIR || node.kind==NAS_PROC_FDINFO_DIR) {
            const char *suffix=node.kind==NAS_PROC_FD_DIR?"/fd":"/fdinfo";
            for(unsigned i=0;suffix[i];i++)path[p++]=suffix[i];
        }
        if(node.kind==NAS_PROC_TASK_DIR || node.kind==NAS_PROC_TID_DIR) {
            const char *suffix="/task";
            for(unsigned i=0;suffix[i];i++)path[p++]=suffix[i];
            if(node.kind==NAS_PROC_TID_DIR) {
                if(!living(node.pid) || living(node.pid)->tgid!=leader)return false;
                path[p++]='/';number_name(node.pid,number);
                for(unsigned i=0;number[i];i++)path[p++]=number[i];
            }
        }
    }
    path[p]=0;return true;
}
bool nas_proc_is_dir(struct nas_proc_node node) {
    return node.kind==NAS_PROC_ROOT || node.kind==NAS_PROC_PID_DIR ||
           node.kind==NAS_PROC_SYSVIPC_DIR || node.kind==NAS_PROC_NET_DIR ||
           node.kind==NAS_PROC_NET_STAT_DIR ||
           node.kind==NAS_PROC_SYS_DIR || node.kind==NAS_PROC_SYS_KERNEL_DIR ||
           node.kind==NAS_PROC_TASK_DIR || node.kind==NAS_PROC_TID_DIR ||
           node.kind==NAS_PROC_FD_DIR || node.kind==NAS_PROC_FDINFO_DIR;
}
uint32_t nas_proc_mode(struct nas_proc_node node) {
    if(node.kind==NAS_PROC_FD_LINK || node.kind==NAS_PROC_PID_CWD_LINK)
        return 0120777U;
    if(node.kind==NAS_PROC_SYS_HOSTNAME)return 0100644U;
    return nas_proc_is_dir(node) ? 0040555U : 0100444U;
}
uint64_t nas_proc_ino(struct nas_proc_node node) {
    /* Per-task inode identity is distinct from the process-level name;
     * retain stable inodes across dup/fork/readdir and TID traversal. */
    return node.pid ? 80000U+node.pid*2048U+
           (uint64_t)node.fd*16U+(uint64_t)node.kind +
           (node.tgid ? 1024U : 0U) : 70000U+(uint64_t)node.kind;
}
bool nas_proc_child(struct nas_proc_node directory,unsigned index,
                    char name[32],struct nas_proc_node *node) {
    static const char *const root[]={"self","meminfo","uptime","version","cpuinfo","stat","loadavg","vmstat",
                                    "mounts","filesystems","cmdline","devices",
                                    "partitions","sys","locks","slabinfo","sysvipc","net"};
    static const char *const process[]={"stat","status","comm","cmdline","statm","task","fd","fdinfo","maps","mounts","cwd","cgroup","mountinfo"};
    if(!name || !node)return false;
    if(directory.kind==NAS_PROC_ROOT) {
        if(index<sizeof(root)/sizeof(root[0])) {
            const char *s=root[index];unsigned i=0;
            do{name[i]=s[i];}while(s[i++]);
            char path[80]="/proc/";
            unsigned n=6;for(unsigned j=0;name[j];j++)path[n++]=name[j];
            path[n]=0;
            return nas_proc_lookup(path,node);
        }
        unsigned found=0;
        for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
            const struct nas_task *t=nas_task_at(i);
            if(!t || t->state==NAS_TASK_FREE || t->is_thread)continue;
            if(found++!=index-(sizeof(root)/sizeof(root[0])))continue;
            number_name(t->pid,name);
            *node=(struct nas_proc_node){NAS_PROC_PID_DIR,t->pid,0,0};
            return true;
        }
        return false;
    }
    if(directory.kind==NAS_PROC_SYS_DIR ||
       directory.kind==NAS_PROC_SYS_KERNEL_DIR) {
        if(index)return false;
        const char *s=directory.kind==NAS_PROC_SYS_DIR?"kernel":"hostname";
        unsigned i=0;do{name[i]=s[i];}while(s[i++]);
        *node=(struct nas_proc_node){directory.kind==NAS_PROC_SYS_DIR?
              NAS_PROC_SYS_KERNEL_DIR:NAS_PROC_SYS_HOSTNAME,0,0,0};
        return true;
    }
    if(directory.kind==NAS_PROC_SYSVIPC_DIR) {
        static const char *const names[]={"shm","sem","msg"};
        if(index>=3)return false;
        const char *s=names[index];unsigned i=0;
        do{name[i]=s[i];}while(s[i++]);
        *node=(struct nas_proc_node){(uint8_t)(NAS_PROC_SYSVIPC_SHM+index),0,0,0};
        return true;
    }
    if(directory.kind==NAS_PROC_NET_DIR) {
        if(index>=4)return false;
        const char *s=index==0?"naseed-resolv.conf":
                      index==1?"dev":index==2?"stat":"unix";
        unsigned i=0;do{name[i]=s[i];}while(s[i++]);
        *node=(struct nas_proc_node){
            index==0?NAS_PROC_NET_RESOLV:
            index==1?NAS_PROC_NET_DEV:
            index==2?NAS_PROC_NET_STAT_DIR:NAS_PROC_NET_UNIX,0,0,0};
        return true;
    }
    if(directory.kind==NAS_PROC_NET_STAT_DIR) {
        if(index>=2)return false;
        const char *s=index==0?"rt_cache":"naseed_link";
        unsigned i=0;do{name[i]=s[i];}while(s[i++]);
        *node=(struct nas_proc_node){
            index==0?NAS_PROC_NET_STAT_RT_CACHE:
                     NAS_PROC_NET_STAT_NASEED_LINK,0,0,0};
        return true;
    }
    if(directory.kind==NAS_PROC_FD_DIR ||
       directory.kind==NAS_PROC_FDINFO_DIR) {
        const struct nas_task *target=living(directory.pid);
        if(!target || !target->fds)return false;
        unsigned found=0;
        for(unsigned fd=0;fd<NAS_FD_LIMIT;fd++) {
            if(target->fds->entries[fd].kind==FD_CLOSED)continue;
            if(found++!=index)continue;
            number_name(fd,name);
            *node=(struct nas_proc_node){
                directory.kind==NAS_PROC_FD_DIR?NAS_PROC_FD_LINK:
                                                    NAS_PROC_FDINFO_FILE,
                directory.pid,0,(uint16_t)fd};
            return true;
        }
        return false;
    }
    if(directory.kind==NAS_PROC_TASK_DIR) {
        const struct nas_task *leader=living(directory.pid);
        if(!leader || leader->is_thread)return false;
        unsigned found=0;
        for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
            const struct nas_task *t=nas_task_at(i);
            if(!t || t->state==NAS_TASK_FREE || t->tgid!=directory.pid)
                continue;
            if(found++!=index)continue;
            number_name(t->pid,name);
            *node=(struct nas_proc_node){NAS_PROC_TID_DIR,t->pid,directory.pid,0};
            return true;
        }
        return false;
    }
    if(directory.kind!=NAS_PROC_PID_DIR && directory.kind!=NAS_PROC_TID_DIR)
        return false;
    const struct nas_task *task=living(directory.pid);
    if(!task || (directory.kind==NAS_PROC_TID_DIR &&
                 task->tgid!=directory.tgid))return false;
    unsigned count=directory.kind==NAS_PROC_PID_DIR ?
        sizeof(process)/sizeof(process[0]) :
        5U; /* TID-local stat/status/comm/cmdline/statm only */
    if(directory.kind==NAS_PROC_TID_DIR && (index==count || index==count+1U)) {
        bool mountinfo=index!=count;
        memcpy(name,mountinfo?"mountinfo":"cgroup",mountinfo?10U:7U);
        *node=(struct nas_proc_node){mountinfo?NAS_PROC_PID_MOUNTINFO:
                                    NAS_PROC_PID_CGROUP,directory.pid,
                                    directory.tgid,0};
        return true;
    }
    if(index>=count)return false;
    const char *s=process[index];unsigned i=0;
    do{name[i]=s[i];}while(s[i++]);
    uint8_t kind[]={NAS_PROC_PID_STAT,NAS_PROC_PID_STATUS,
                    NAS_PROC_PID_COMM,NAS_PROC_PID_CMDLINE,
                    NAS_PROC_PID_STATM,NAS_PROC_TASK_DIR,
                    NAS_PROC_FD_DIR,NAS_PROC_FDINFO_DIR,
                    NAS_PROC_PID_MAPS,NAS_PROC_MOUNTS,
                    NAS_PROC_PID_CWD_LINK,NAS_PROC_PID_CGROUP,
                    NAS_PROC_PID_MOUNTINFO};
    *node=(struct nas_proc_node){kind[index],directory.pid,
        directory.kind==NAS_PROC_TID_DIR?directory.tgid:
        (kind[index]==NAS_PROC_TASK_DIR?directory.pid:0),0};
    return true;
}
/* Sum registered ELF/heap/stack/mmap VMAs, including uncommitted PROT_NONE.
 * The kernel currently cannot report full ELF/stack resident PTE counts. */
static uint64_t anon_pages(const struct nas_task *t) {
    const struct nas_mm *mm=t->mm;
    uint64_t n=0;
    for(unsigned i=0;i<mm->mmap_vmas.capacity;i++) {
        uint64_t start=mm->mmap_vmas.slots[i].start;
        uint64_t end=mm->mmap_vmas.slots[i].end;
        if(end>start)n+=(end-start)/4096ULL;
    }
    return n;
}
static void load_print(struct writer *w,uint64_t q16) {
    decimal(w,q16/65536ULL);ch(w,'.');
    unsigned cent=(unsigned)((q16%65536ULL)*100ULL/65536ULL);
    ch(w,(char)('0'+cent/10U));ch(w,(char)('0'+cent%10U));
}
/* The util-linux SysV IPC tools consume Linux's actual /proc/sysvipc
 * columns, so these rows reflect kernel IPC objects, not canned output.
 * The IPC_STAT interface independently exports the same live objects. */
static void ipc_columns(struct writer *w,enum nas_sysvipc_kind kind) {
    if(kind==NAS_SYSVIPC_SHM)
        word(w,"       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid      atime      dtime      ctime                   rss                  swap\n");
    else if(kind==NAS_SYSVIPC_SEM)
        word(w,"       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n");
    else
        word(w,"       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid      stime      rtime      ctime\n");
    for(unsigned i=0;i<8;i++) {
        struct nas_sysvipc_snapshot p;
        if(!nas_sysvipc_snapshot(kind,i,&p))break;
        signed_decimal(w,p.key);ch(w,' ');
        decimal(w,p.id);ch(w,' ');
        octal(w,p.mode);ch(w,' ');
        if(kind==NAS_SYSVIPC_SHM) {
            decimal(w,p.count);ch(w,' ');
            decimal(w,p.creator_pid);word(w," 0 0 ");
        } else if(kind==NAS_SYSVIPC_SEM) {
            decimal(w,p.count);ch(w,' ');
        } else {
            word(w,"0 0 0 0 ");
        }
        decimal(w,p.uid);ch(w,' ');decimal(w,p.gid);ch(w,' ');
        decimal(w,p.cuid);ch(w,' ');decimal(w,p.cgid);ch(w,' ');
        if(kind==NAS_SYSVIPC_SHM)word(w,"0 0 ");
        else if(kind==NAS_SYSVIPC_SEM)word(w,"0 ");
        else word(w,"0 0 ");
        decimal(w,p.ctime);
        if(kind==NAS_SYSVIPC_SHM)word(w," 0 0");
        ch(w,'\n');
    }
}
/* A procfd link follows the target process's *live* FD ownership.
 * Open-description identity is preserved by dup/fork, never copied into
 * independent per-process pathname records. A pseudo target does not
 * pretend to be a reopenable regular file. */
/* A Dentry is the authoritative live path for both proc cwd and fd
 * symlinks. Short names need no heap; deep valid names use PATH_MAX exactly
 * once. The caller releases *full when it differs from its inline buffer. */
static int proc_owned_path_name(const struct nas_vfs_path *owned,
                                char short_name[256],char **full) {
    *full=short_name;
    int rc=nas_vfs_path_string(owned,short_name);
    if(rc!=-ENAMETOOLONG)return rc;
    char *long_name=nas_heap_alloc(NAS_VFS_WALK_PATH_LIMIT);
    if(!long_name)return -ENOMEM;
    rc=nas_vfs_path_string_buf(owned,long_name,NAS_VFS_WALK_PATH_LIMIT);
    if(rc) {
        (void)nas_heap_free(long_name);
        return rc;
    }
    *full=long_name;
    return 0;
}
int64_t nas_proc_readlink(struct nas_proc_node node,char *out,unsigned cap) {
    if(node.kind==NAS_PROC_PID_CWD_LINK) {
        const struct nas_task *task=living(node.pid);
        if(!task || !task->fs)return -ENOENT;
        char pathname[256];
        char *full=pathname;
        if(task->fs->cwd_path.dentry) {
            int rc=proc_owned_path_name(&task->fs->cwd_path,pathname,&full);
            if(rc)return rc;
        } else if(task->fs->cwd_pinned)return -ENOENT;
        else {
            memcpy(pathname,task->fs->cwd,sizeof(pathname));
            pathname[sizeof(pathname)-1]=0;
        }
        unsigned n=0;
        while(full[n] && n<cap){if(out)out[n]=full[n];n++;}
        if(full!=pathname)(void)nas_heap_free(full);
        return (int64_t)n;
    }
    if(node.kind!=NAS_PROC_FD_LINK)return -EINVAL;
    const struct nas_task *task=living(node.pid);
    if(!task || !task->fds || node.fd>=NAS_FD_LIMIT)return -ENOENT;
    struct nas_fd_entry e=task->fds->entries[node.fd];
    if(e.kind==FD_CLOSED || !nas_file_slot_live(e.slot))return -ENOENT;
    const struct nas_open_file *f=&nas_open_files[e.slot];
    /* A genuine VFS-owned open retains its Dentry, so /proc/pid/fd must
     * describe that owned location before consulting the legacy 256-byte
     * open-time hint (which can become stale after rename). */
    char owned_path[256]={0};
    char *owned_name=owned_path;
    const char *path=f->origin_path ? f->origin_path : "";
    if(f->vpath.dentry) {
        int rc=proc_owned_path_name(&f->vpath,owned_path,&owned_name);
        if(!rc)path=owned_name;
        else if(rc==-ENOMEM)return rc; /* no stale hint on heap failure */
        /* Detached/unspeakable Path retains the old diagnostic fallback. */
    }
    char temporary[64];
    if(!path[0]) {
        switch(e.kind) {
        case FD_UART: case FD_TTY: path="/dev/console";break;
        case FD_VT:path="/dev/tty1";break;
        case FD_NULL:path="/dev/null";break;
        case FD_ZERO:path="/dev/zero";break;
        case FD_RANDOM:path="/dev/urandom";break;
        case FD_PIPE_R:case FD_PIPE_W:path="pipe:[";break;
        case FD_SOCKET:path="socket:[";break;
        case FD_EPOLL:path="anon_inode:[eventpoll]";break;
        case FD_EVENTFD:path="anon_inode:[eventfd]";break;
        case FD_INOTIFY:path="anon_inode:inotify";break;
        case FD_SIGNALFD:path="anon_inode:[signalfd]";break;
        case FD_PTY_MASTER:path="/dev/ptmx";break;
        case FD_PTY_SLAVE:path="/dev/pts/0";break;
        default:path="anon_inode:[unknown]";break;
        }
    }
    if(!strcmp(path,"pipe:[") || !strcmp(path,"socket:[")) {
        struct writer w={temporary,0,sizeof(temporary)-1};
        word(&w,path);decimal(&w,e.slot+1U);ch(&w,']');
        temporary[w.length]=0;path=temporary;
    }
    unsigned n=0;
    while(path[n] && n<cap){if(out)out[n]=path[n];n++;}
    if(owned_name!=owned_path)(void)nas_heap_free(owned_name);
    return n;
}
/* Linux /proc/pid/maps reports logical VMA ranges, not only present
 * physical PTEs. A PROT_NONE reservation belongs here; COW/demand paging
 * will not change the output merely because pages are nonresident.
 * Every read(offset) traverses the selected Task's actual MM metadata. */
struct nas_map_stream {
    uint64_t skip,position,start,end;
    unsigned access,produced,cap;
    uint8_t *output;
    bool active,shared;
};
static void map_ch(struct nas_map_stream *s,char c) {
    if(s->position>=s->skip && s->produced<s->cap)
        s->output[s->produced++]=(uint8_t)c;
    s->position++;
}
static void map_word(struct nas_map_stream *s,const char *p) {
    while(*p)map_ch(s,*p++);
}
static void map_hex(struct nas_map_stream *s,uint64_t n) {
    for(unsigned i=0;i<16;i++) {
        unsigned j=(unsigned)((n>>((15U-i)*4U))&15ULL);
        map_ch(s,(char)(j<10?'0'+j:'a'+j-10));
    }
}
static void map_flush(struct nas_map_stream *s) {
    if(!s->active)return;
    map_hex(s,s->start);map_ch(s,'-');map_hex(s,s->end);
    map_ch(s,' ');
    map_ch(s,(s->access&NAS_UP_READ)?'r':'-');
    map_ch(s,(s->access&NAS_UP_WRITE)?'w':'-');
    map_ch(s,(s->access&NAS_UP_EXEC)?'x':'-');
    map_ch(s,s->shared?'s':'p');
    map_word(s," 00000000 00:00 0\n");
    s->active=false;
}
static bool map_visit_vma(const struct nas_anon_region *vma,void *ctx) {
    struct nas_map_stream *s=(struct nas_map_stream*)ctx;
    map_flush(s);
    s->start=vma->start;
    s->end=vma->end;
    s->access=vma->prot;
    s->shared=vma->kind==NAS_VMA_FILE_IMMUTABLE_SHARED ||
              vma->kind==NAS_VMA_FILE_MUTABLE_SHARED;
    s->active=true;
    return true;
}
static int64_t proc_maps_read(const struct nas_task *task,uint64_t offset,
                              uint8_t *output,unsigned capacity) {
    struct nas_map_stream s={.skip=offset,.output=output,.cap=capacity};
    if(!nas_vm_walk_task_vmas(task,map_visit_vma,&s))return -EIO;
    map_flush(&s);
    return (int64_t)s.produced;
}
/* /proc/mounts is a view of the live VFS mount registry, never a second
 * filesystem-specific list. In particular a real ext4/GPT mount can appear
 * after procfs initialization and a detached mount must disappear. Stream
 * by byte offset: the VFS supports more mounts than the fixed-size buffer
 * used by the small /proc scalar files, and short reads must not truncate
 * the list at that buffer's boundary. */
struct nas_mount_stream {
    uint64_t skip,position;
    unsigned produced,capacity;
    uint8_t *output;
};
static void mount_ch(struct nas_mount_stream *s,char c) {
    if(s->position>=s->skip && s->produced<s->capacity)
        s->output[s->produced++]=(uint8_t)c;
    ++s->position;
}
static void mount_word(struct nas_mount_stream *s,const char *word) {
    while(*word)mount_ch(s,*word++);
}
/* Linux /proc/mounts (fstab/mntent) escapes whitespace and backslash in
 * every pathname-like field. Do not emit malformed extra columns when a
 * user-created mountpoint contains such characters. */
static void mount_field(struct nas_mount_stream *s,const char *field) {
    for(;*field;field++) {
        switch(*field) {
        case ' ':mount_word(s,"\\040");break;
        case '\t':mount_word(s,"\\011");break;
        case '\n':mount_word(s,"\\012");break;
        case '\\':mount_word(s,"\\134");break;
        default:mount_ch(s,*field);break;
        }
    }
}
/* Per-attachment restrictions precede the mountinfo separator. They do
 * not appear in the shared superblock option field. */
static void mount_attachment_options(struct nas_mount_stream *s,
                                     const struct nas_vfs_mount_snapshot *mount) {
    mount_word(s,mount->read_only?" ro":" rw");
    if(mount->private_restrictions&NAS_VFS_MOUNT_NOSUID)mount_word(s,",nosuid");
    if(mount->private_restrictions&NAS_VFS_MOUNT_NODEV)mount_word(s,",nodev");
}
static int64_t proc_mounts_read(const struct nas_vfs_mount_view *view,
                                uint64_t offset,uint8_t *output,unsigned size) {
    if(!size)return 0;
    struct nas_mount_stream stream={
        .skip=offset,.output=output,.capacity=size
    };
    for(unsigned ordinal=0;;ordinal++) {
        struct nas_vfs_mount_snapshot mount;
        int rc=nas_vfs_mount_view_snapshot(view,ordinal,&mount);
        if(rc==-ENOENT)return (int64_t)stream.produced;
        if(rc)return stream.produced ? (int64_t)stream.produced : rc;
        mount_field(&stream,mount.source);mount_ch(&stream,' ');
        mount_field(&stream,mount.target);mount_ch(&stream,' ');
        mount_field(&stream,mount.fstype);
        mount_attachment_options(&stream,&mount);
        mount_word(&stream," 0 0\n");
        if(stream.produced==size)return (int64_t)size;
    }
}
static void mount_decimal(struct nas_mount_stream *s,uint64_t n) {
    char digits[24];unsigned count=0;
    do {digits[count++]=(char)('0'+n%10U);n/=10U;}
    while(n && count<sizeof(digits));
    while(count)mount_ch(s,digits[--count]);
}
/* A mountinfo line describes one actual attachment in the selected view.
 * The snapshot owns a provider-relative root and the visible target.
 * Shared/slave tags are absent, never synthesized. */
static int64_t proc_mountinfo_read(const struct nas_vfs_mount_view *view,
                                    uint64_t offset,uint8_t *output,unsigned size) {
    if(!size)return 0;
    struct nas_mount_stream s={.skip=offset,.output=output,.capacity=size};
    for(unsigned ordinal=0;;ordinal++) {
        struct nas_vfs_mount_snapshot mount;
        int rc=nas_vfs_mount_view_snapshot(view,ordinal,&mount);
        if(rc==-ENOENT)return (int64_t)s.produced;
        if(rc)return s.produced ? (int64_t)s.produced : rc;
        mount_decimal(&s,mount.mount_id);mount_ch(&s,' ');
        mount_decimal(&s,mount.parent_id);mount_ch(&s,' ');
        mount_decimal(&s,((mount.device>>8)&0xfffU)|((mount.device>>32)&~0xfffULL));
        mount_ch(&s,':');
        mount_decimal(&s,(mount.device&0xffU)|((mount.device>>12)&~0xffULL));
        mount_ch(&s,' ');
        mount_field(&s,mount.root);mount_ch(&s,' ');
        mount_field(&s,mount.target);
        mount_attachment_options(&s,&mount);
        mount_word(&s," - ");
        mount_field(&s,mount.fstype);mount_ch(&s,' ');
        mount_field(&s,mount.source);
        mount_word(&s,mount.super_read_only?" ro\n":" rw\n");
        if(s.produced==size)return (int64_t)size;
    }
}
/* The kernel device registries are authoritative for /proc/devices and
 * /proc/partitions. No static Linux major-number fiction: only registered,
 * currently present character and block devices are published. Stream
 * by byte offset so arbitrary procfs read sizes cannot truncate results. */
static int64_t proc_devices_read(uint64_t offset,uint8_t *output,unsigned size) {
    struct nas_mount_stream s={.skip=offset,.output=output,.capacity=size};
    if(!size)return 0;
    mount_word(&s,"Character devices:\n");
    for(unsigned i=0;;i++) {
        const struct nas_chrdev_node *node=nas_chrdev_node_at(i);
        if(!node)break;
        uint64_t major=node->info.rdev>>8;
        bool duplicate=false;
        for(unsigned prev=0;prev<i;prev++) {
            const struct nas_chrdev_node *old=nas_chrdev_node_at(prev);
            if(old && (old->info.rdev>>8)==major) {duplicate=true;break;}
        }
        if(duplicate)continue;
        mount_decimal(&s,major);mount_ch(&s,' ');
        const char *name=node->provider && node->provider->name ?
                          node->provider->name : node->path;
        const char *leaf=strrchr(name,'/');
        mount_word(&s,leaf?leaf+1:name);mount_ch(&s,'\n');
    }
    mount_word(&s,"\nBlock devices:\n");
    for(unsigned i=0;;i++) {
        const struct nas_block_device *block=nas_block_at(i);
        if(!block)break;
        uint64_t major=block->rdev>>8;
        bool duplicate=false;
        for(unsigned prev=0;prev<i;prev++) {
            const struct nas_block_device *old=nas_block_at(prev);
            if(old && (old->rdev>>8)==major) {duplicate=true;break;}
        }
        if(duplicate)continue;
        mount_decimal(&s,major);mount_ch(&s,' ');
        mount_word(&s,block->name);mount_ch(&s,'\n');
    }
    return (int64_t)s.produced;
}
static int64_t proc_partitions_read(uint64_t offset,uint8_t *output,unsigned size) {
    struct nas_mount_stream s={.skip=offset,.output=output,.capacity=size};
    if(!size)return 0;
    mount_word(&s,"   major minor  #blocks  name\n\n");
    for(unsigned i=0;;i++) {
        const struct nas_block_device *b=nas_block_at(i);
        if(!b)break;
        uint64_t blocks=(b->sectors/1024U)*b->sector_bytes+
                        ((b->sectors%1024U)*b->sector_bytes)/1024U;
        mount_word(&s,"   ");
        mount_decimal(&s,b->rdev>>8);mount_ch(&s,' ');
        mount_decimal(&s,b->rdev&255U);mount_ch(&s,' ');
        mount_decimal(&s,blocks);mount_ch(&s,' ');
        mount_word(&s,b->name);mount_ch(&s,'\n');
    }
    return (int64_t)s.produced;
}
static void mount_hex_counter(struct nas_mount_stream *s,uint64_t value) {
    static const char hex[]="0123456789abcdef";
    /* iproute2 lnstat consumes the kernel's /proc/net/stat values as
     * hexadecimal unsigned long. Preserve the complete 64-bit NIC totals
     * instead of wrapping them at 2^32 like a narrow hardware counter. */
    bool leading=true;
    for(unsigned shift=60;shift>0;shift-=4) {
        unsigned digit=(unsigned)((value>>shift)&15U);
        if(digit || shift<=28)leading=false;
        if(!leading)mount_ch(s,hex[digit]);
    }
    mount_ch(s,hex[(unsigned)(value&15U)]);
}
/* Upstream Linux's /proc/net/stat/rt_cache has seventeen hex fields and
 * one line per possible CPU. NaSeed's lwIP IP stack has no Linux IPv4
 * route cache, cached dst_entry, FIB-route garbage collector or route
 * statistics owner: those cache-event counters therefore have an invariant
 * value of zero. Do not mislabel Ethernet RX/TX traffic as cache misses or
 * slow route lookups. A separate file below exposes actual moving traffic.
 * NaSeed currently schedules a single kernel CPU in each supported port. */
static int64_t proc_rt_cache_read(uint64_t offset,uint8_t *output,unsigned size) {
    struct nas_mount_stream s={.skip=offset,.output=output,.capacity=size};
    mount_word(&s,"entries in_hit in_slow_tot in_slow_mc in_no_route in_brd in_martian_dst in_martian_src out_hit out_slow_tot out_slow_mc gc_total gc_ignored gc_goal_miss gc_dst_overflow in_hlist_search out_hlist_search\n");
    for(unsigned i=0;i<17;i++) {
        if(i)mount_ch(&s,' ');
        mount_word(&s,"00000000");
    }
    mount_ch(&s,'\n');
    return (int64_t)s.produced;
}
/* A truthful, generalized lnstat source: its fields are the exact driver
 * counters also served by /proc/net/dev and RTM_GETLINK, not route-cache
 * guesses. Snapshot each pinned live NIC, then sum across the whole system. */
static int64_t proc_link_stats_read(uint64_t offset,uint8_t *output,unsigned size) {
    struct nas_mount_stream s={.skip=offset,.output=output,.capacity=size};
    uint64_t totals[6]={0};
#ifdef NAS_ENABLE_LWIP
    for(unsigned ordinal=0;;ordinal++) {
        struct nas_netdev *device=nas_netdev_get_ordinal(ordinal);
        if(!device)break;
        struct nas_netdev_stats stats;
        int rc=nas_netdev_stats_snapshot(device,&stats);
        (void)nas_netdev_put(device);
        if(rc)return rc;
        totals[0]+=stats.rx_bytes;totals[1]+=stats.rx_packets;
        totals[2]+=stats.rx_dropped;totals[3]+=stats.tx_bytes;
        totals[4]+=stats.tx_packets;totals[5]+=stats.tx_errors;
    }
#endif
    mount_word(&s,"rx_bytes rx_packets rx_dropped tx_bytes tx_packets tx_errors\n");
    for(unsigned i=0;i<6;i++) {
        if(i)mount_ch(&s,' ');
        mount_hex_counter(&s,totals[i]);
    }
    mount_ch(&s,'\n');
    return (int64_t)s.produced;
}
/* Linux /proc/net/dev exposes real Ethernet-device byte/packet totals, not
 * synthetic network activity. The shared netdev adapter counts frames at
 * driver TX submission and accepted RX callbacks, so all three ISAs share
 * the exact same source of truth. Fields with no hardware statistic (FIFO,
 * collisions, compressed, multicast, carrier) are zero by definition until
 * their drivers expose those optional counters. Stream instead of copying
 * into the small scalar /proc buffer: 8 NICs can exceed its 1536 bytes. */
static int64_t proc_netdev_read(uint64_t offset,uint8_t *output,unsigned size) {
    if(!size)return 0;
    struct nas_mount_stream s={.skip=offset,.output=output,.capacity=size};
    mount_word(&s,"Inter-|   Receive                                                |  Transmit\n");
    mount_word(&s," face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");
#ifdef NAS_ENABLE_LWIP
    for(unsigned ordinal=0;;ordinal++) {
        struct nas_netdev *device=nas_netdev_get_ordinal(ordinal);
        if(!device)break;
        struct nas_netdev_stats stats;
        int rc=nas_netdev_stats_snapshot(device,&stats);
        if(!rc) {
            mount_word(&s,"  ");mount_word(&s,device->name);mount_word(&s,": ");
            mount_decimal(&s,stats.rx_bytes);mount_ch(&s,' ');
            mount_decimal(&s,stats.rx_packets);mount_word(&s," 0 ");
            mount_decimal(&s,stats.rx_dropped);mount_word(&s," 0 0 0 0 ");
            mount_decimal(&s,stats.tx_bytes);mount_ch(&s,' ');
            mount_decimal(&s,stats.tx_packets);mount_ch(&s,' ');
            mount_decimal(&s,stats.tx_errors);mount_word(&s," 0 0 0 0 0\n");
        }
        (void)nas_netdev_put(device);
        if(rc)return s.produced?(int64_t)s.produced:rc;
        if(s.produced==size)return (int64_t)size;
    }
#endif
    return (int64_t)s.produced;
}
/* Linux /proc/net/unix is a live AF_UNIX socket view, not a sign that a
 * fictional module was loaded. Read directly from the File-owned stream
 * socket registry. Stream by byte offset: active endpoints may exceed the
 * small scalar procfs buffer.  Num is a stable non-pointer File identity
 * corresponding to the existing /proc/<pid>/fd socket:[inode] label. */
static void mount_hex_width(struct nas_mount_stream *s,uint64_t v,
                            unsigned digits) {
    const char chars[]="0123456789abcdef";
    for(unsigned i=digits;i>0;i--)
        mount_ch(s,chars[(unsigned)((v>>((i-1U)*4U))&15U)]);
}
static int64_t proc_unix_read(uint64_t offset,uint8_t *output,unsigned size) {
    if(!size)return 0;
    struct nas_mount_stream s={.skip=offset,.output=output,.capacity=size};
    mount_word(&s,"Num       RefCount Protocol Flags    Type St Inode Path\n");
    if(s.produced==size)return (int64_t)size;
    for(unsigned slot=0;slot<NAS_OPEN_FILE_LIMIT;slot++) {
        struct nas_unix_proc_record entry;
        if(!nas_unix_socket_proc_snapshot(slot,&entry))continue;
        mount_hex_width(&s,entry.inode,16);mount_word(&s,": ");
        mount_hex_width(&s,entry.references,8);
        mount_word(&s," 00000000 ");
        mount_hex_width(&s,entry.flags,8);
        mount_ch(&s,' ');
        mount_hex_width(&s,entry.type,4);mount_ch(&s,' ');
        mount_hex_width(&s,entry.state,2);mount_ch(&s,' ');
        mount_decimal(&s,entry.inode);
        if(entry.name_length) {
            mount_ch(&s,' ');
            for(unsigned i=0;i<entry.name_length;i++) {
                unsigned c=entry.name[i];
                if(!c && ((entry.abstract && i==0) ||
                          (i==entry.name_length-1 && !entry.abstract))) {
                    if(entry.abstract)mount_ch(&s,'@');
                    continue;
                }
                /* Preserve ordinary pathname bytes; binary abstract name
                 * bytes with control chars get a safe printable escape. */
                mount_ch(&s,c>=32U && c<=126U?(char)c:'?');
            }
        }
        mount_ch(&s,'\n');
        if(s.produced==size)return (int64_t)size;
    }
    return (int64_t)s.produced;
}
static uint64_t lock_owner_pid(const void *owner) {
    if(!owner)return 0;
    for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
        const struct nas_task *t=nas_task_at(i);
        if(!t || t->state==NAS_TASK_FREE || !t->fds)continue;
        for(unsigned fd=0;fd<NAS_FD_LIMIT;fd++) {
            const struct nas_fd_entry *e=&t->fds->entries[fd];
            if(e->kind==FD_CLOSED || !nas_file_slot_live(e->slot))continue;
            if(owner==&nas_open_files[e->slot])return t->tgid;
        }
    }
    return 0;
}
static int64_t proc_locks_read(uint64_t offset,uint8_t *output,unsigned size) {
    struct nas_mount_stream s={.skip=offset,.output=output,.capacity=size};
    for(unsigned ordinal=0;;ordinal++) {
        struct nas_vfs_lock_snapshot lock;
        int rc=nas_vfs_lock_snapshot(ordinal,&lock);
        if(rc==-ENOENT)return (int64_t)s.produced;
        if(rc)return s.produced?(int64_t)s.produced:rc;
        mount_decimal(&s,(uint64_t)ordinal+1U);mount_word(&s,": ");
        mount_word(&s,lock.flock?"FLOCK  ":"POSIX  ");
        mount_word(&s,"ADVISORY  ");
        mount_word(&s,lock.exclusive?"WRITE ":"READ ");
        uint64_t pid=lock.flock?lock_owner_pid(lock.file_owner):lock.pid;
        mount_decimal(&s,pid);mount_word(&s," 00:00:");
        mount_decimal(&s,lock.ino);mount_ch(&s,' ');
        mount_decimal(&s,lock.start);mount_ch(&s,' ');
        if(lock.end==UINT64_MAX)mount_word(&s,"EOF");
        else if(lock.end>0)mount_decimal(&s,lock.end-1U);
        else mount_ch(&s,'0');
        mount_ch(&s,'\n');
        if(s.produced==size)return (int64_t)size;
    }
}
/* True Linux /proc/sys/kernel/hostname: one privileged UTS owner shared
 * with sethostname(2), uname(2) and the procfs read generator. No per-app
 * pretend hostname and no writes to unrelated procfs diagnostics. */
int64_t nas_proc_write(struct nas_proc_node node,uint64_t offset,
                       const uint8_t *source,uint64_t length) {
    if(node.kind!=NAS_PROC_SYS_HOSTNAME)return -EROFS;
    if(!source && length)return -EFAULT;
    if(offset)return -EINVAL;
    if(!length)return 0;
    if(length>NAS_UTS_NODENAME_MAX+1U)return -EINVAL;
    uint64_t n=length;
    if(source[n-1]=='\n')--n; /* echo(1) supplies one trailing newline */
    if(!n || n>NAS_UTS_NODENAME_MAX)return -EINVAL;
    for(uint64_t i=0;i<n;i++)
        if(!source[i] || source[i]=='\n')return -EINVAL;
    if(!nas_uts_set_hostname((const char *)source,(size_t)n))return -EINVAL;
    return (int64_t)length;
}
static int64_t proc_task_mount_table_read(enum nas_proc_kind kind,
                                          const struct nas_task *target,
                                          uint64_t offset,uint8_t *output,
                                          unsigned size) {
    /* Once final exit released its resources, there is no Task mount
     * table. A deferred leader still has one until its last peer exits. */
    if(target && target->state==NAS_TASK_ZOMBIE && !target->group_exit_pending)
        return -ENOENT;
    const struct nas_vfs_mount_view *view=target ? target->mount_view : NULL;
    return kind==NAS_PROC_MOUNTS ? proc_mounts_read(view,offset,output,size) :
                                 proc_mountinfo_read(view,offset,output,size);
}
int64_t nas_proc_read(struct nas_proc_node node,uint64_t offset,
                      uint8_t *output,unsigned size) {
    if(nas_proc_is_dir(node))return -EISDIR;
    if(size && !output)return -EFAULT;
    const struct nas_task *t=node.pid ? living(node.pid) : 0;
    if(node.pid && !t)return -ENOENT;
    if(node.tgid && (!t || t->tgid!=node.tgid))return -ENOENT;
    if(node.kind==NAS_PROC_PID_MAPS)
        return proc_maps_read(t,offset,output,size);
    if(node.kind==NAS_PROC_MOUNTS || node.kind==NAS_PROC_PID_MOUNTINFO)
        return proc_task_mount_table_read(node.kind,node.pid ? t : nas_current_task,
                                          offset,output,size);
    if(node.kind==NAS_PROC_PID_CGROUP) {
        char path[512];
        int rc=nas_cgroup2_task_path(t,path,sizeof(path));
        if(rc)return rc;
        struct nas_mount_stream stream={.skip=offset,.output=output,.capacity=size};
        mount_word(&stream,"0::");
        mount_word(&stream,path);
        mount_ch(&stream,'\n');
        return (int64_t)stream.produced;
    }
    if(node.kind==NAS_PROC_DEVICES)
        return proc_devices_read(offset,output,size);
    if(node.kind==NAS_PROC_PARTITIONS)
        return proc_partitions_read(offset,output,size);
    if(node.kind==NAS_PROC_LOCKS)
        return proc_locks_read(offset,output,size);
    if(node.kind==NAS_PROC_NET_DEV)
        return proc_netdev_read(offset,output,size);
    if(node.kind==NAS_PROC_NET_UNIX)
        return proc_unix_read(offset,output,size);
    if(node.kind==NAS_PROC_NET_STAT_RT_CACHE)
        return proc_rt_cache_read(offset,output,size);
    if(node.kind==NAS_PROC_NET_STAT_NASEED_LINK)
        return proc_link_stats_read(offset,output,size);
    char data[LIMIT];struct writer w={data,0,LIMIT};
    if(node.kind==NAS_PROC_FD_LINK || node.kind==NAS_PROC_PID_CWD_LINK)
        return -EINVAL;
    if(node.kind==NAS_PROC_FDINFO_FILE) {
        if(!t || !t->fds || node.fd>=NAS_FD_LIMIT ||
           t->fds->entries[node.fd].kind==FD_CLOSED)return -ENOENT;
        unsigned slot=t->fds->entries[node.fd].slot;
        word(&w,"pos:\t");decimal(&w,nas_open_files[slot].position);ch(&w,'\n');
        word(&w,"flags:\t");
        uint64_t flags=nas_open_files[slot].status_flags |
                       (t->fds->entries[node.fd].cloexec?02000000ULL:0ULL);
        char digits[25];unsigned count=0;
        do {digits[count++]=(char)('0'+(flags&7U));flags>>=3;}while(flags && count<sizeof(digits));
        while(count)ch(&w,digits[--count]);
        ch(&w,'\n');
        word(&w,"mnt_id:\t0\nino:\t");
        decimal(&w,slot+1U);ch(&w,'\n');
        goto done;
    }
    switch(node.kind) {
    case NAS_PROC_CMDLINE: {
        extern const char *nas_cmdline(void);
        const char *cmdline=nas_cmdline();
        if(cmdline)word(&w,cmdline);
        ch(&w,'\n');
        break;
    }
    case NAS_PROC_SYSVIPC_SHM: ipc_columns(&w,NAS_SYSVIPC_SHM);break;
    case NAS_PROC_SYSVIPC_SEM: ipc_columns(&w,NAS_SYSVIPC_SEM);break;
    case NAS_PROC_SYSVIPC_MSG: ipc_columns(&w,NAS_SYSVIPC_MSG);break;
    case NAS_PROC_NET_RESOLV: {
        /* A Linux-compatible resolver file from the live lwIP DHCP owner.
         * Never overwrite an ext4 /etc file in the kernel. An optional
         * Alpine /etc/resolv.conf symlink can consume this volatile view.
         * No live lease (or no network support) must NOT expose stale DNS. */
#ifdef NAS_ENABLE_LWIP
        uint32_t dns[NAS_LWIP_DNS_SERVER_LIMIT]={0};
        unsigned count=nas_lwip_guest_dns_snapshot(dns);
        if(count>NAS_LWIP_DNS_SERVER_LIMIT)return -EIO;
        for(unsigned i=0;i<count;i++) {
            word(&w,"nameserver ");
            decimal(&w,(dns[i]>>24)&255U);ch(&w,'.');
            decimal(&w,(dns[i]>>16)&255U);ch(&w,'.');
            decimal(&w,(dns[i]>>8)&255U);ch(&w,'.');
            decimal(&w,dns[i]&255U);ch(&w,'\n');
        }
#endif
        break;
    }
    case NAS_PROC_FILESYSTEMS:
        /* Filesystem types are real registered providers. Only advertise
         * ext4 in kernel builds that link its external-root implementation. */
        word(&w,"nodev\tproc\nnodev\tsysfs\nnodev\ttmpfs\n");
        word(&w,"nodev\tdevfs\nnodev\tdevtmpfs\nnodev\tcgroup2\n");
#ifdef NAS_ENABLE_LWEXT4
        word(&w,"\text4\n");
#endif
        break;
    case NAS_PROC_MEMINFO:
        word(&w,"MemTotal:       ");decimal(&w,nas_managed_frames()*4U);word(&w," kB\n");
        word(&w,"MemFree:        ");decimal(&w,nas_free_frames()*4U);word(&w," kB\n");
        word(&w,"MemAvailable:   ");decimal(&w,nas_free_frames()*4U);word(&w," kB\n");
        word(&w,"Buffers:        0 kB\nCached:         0 kB\nSwapTotal:      0 kB\nSwapFree:       0 kB\n");
        break;
    case NAS_PROC_UPTIME: {
        uint64_t tns=nas_arch_monotonic_ns();
        decimal(&w,tns/NAS_NSEC_PER_SEC);ch(&w,'.');
        unsigned hundredths=(unsigned)((tns%NAS_NSEC_PER_SEC)/10000000U);
        ch(&w,(char)('0'+hundredths/10U));
        ch(&w,(char)('0'+hundredths%10U));
        word(&w," 0.00\n");break;
    }
    case NAS_PROC_STAT: {
        uint64_t busy=0,idle=0,switches=0;
        nas_task_cpu_account_snapshot(&busy,&idle,0,&switches);
        uint64_t bt=busy/10000000ULL,it=idle/10000000ULL;
        /* Monotonic single-CPU task occupancy, 100 ticks/sec. This is
         * coarse elapsed CPU time, not precise user/kernel cycle sampling. */
        for(unsigned row=0;row<2;row++) {
            word(&w,row?"cpu0  ":"cpu  ");
            word(&w,"0 0 ");decimal(&w,bt);ch(&w,' ');
            decimal(&w,it);word(&w," 0 0 0 0 0 0\n");
        }
        /* Linux /proc/stat presents `intr` immediately after its cpuN
         * records. The original btop CPU parser treats subsequent leading
         * 'c' records as additional cores, so omitting this Linux boundary
         * makes it attempt stoi("t") on `ctxt`. This total is counted at
         * real hardware timer/IRQ entry points, not synthesized from time. */
        word(&w,"intr ");decimal(&w,nas_irq_total_snapshot());ch(&w,'\n');
        word(&w,"ctxt ");decimal(&w,switches);ch(&w,'\n');
        uint64_t boot_epoch=0;
        if(nas_time_boot_epoch_seconds(&boot_epoch)) {
            word(&w,"btime ");decimal(&w,boot_epoch);ch(&w,'\n');
        }
        unsigned run=0,blocked=0;
        for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
            const struct nas_task *t=nas_task_at(i);
            if(!t || t->state==NAS_TASK_FREE)continue;
            if(t->state==NAS_TASK_RUNNING || t->state==NAS_TASK_READY)run++;
            if(t->state==NAS_TASK_BLOCKED)blocked++;
        }
        word(&w,"procs_running ");decimal(&w,run);ch(&w,'\n');
        word(&w,"procs_blocked ");decimal(&w,blocked);ch(&w,'\n');
        /* NaSeed has no Linux softirq subsystem, so its counter is zero. */
        word(&w,"softirq 0\n");
        break;
    }
    case NAS_PROC_LOADAVG: {
        uint64_t q16[3]={0};
        nas_task_cpu_account_snapshot(0,0,q16,0);
        for(unsigned i=0;i<3;i++){if(i)ch(&w,' ');load_print(&w,q16[i]);}
        unsigned run=0,total=0;uint64_t last=0;
        for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
            const struct nas_task *t=nas_task_at(i);
            if(!t || t->state==NAS_TASK_FREE)continue;
            if(t->state==NAS_TASK_READY || t->state==NAS_TASK_RUNNING)run++;
            total++;if(t->pid>last)last=t->pid;
        }
        ch(&w,' ');decimal(&w,run);ch(&w,'/');decimal(&w,total);
        ch(&w,' ');decimal(&w,last);ch(&w,'\n');break;
    }
    case NAS_PROC_VMSTAT:
        word(&w,"nr_free_pages ");decimal(&w,nas_free_frames());ch(&w,'\n');break;
    case NAS_PROC_SYS_HOSTNAME: {
        char name[NAS_UTS_NODENAME_MAX+1];
        nas_uts_copy_hostname(name);
        word(&w,name);ch(&w,'\n');break;
    }
    case NAS_PROC_SLABINFO:
        /* NaSeed uses frame/heap allocators, no Linux slab cache. */
        word(&w,"slabinfo - version: 2.1\n");
        word(&w,"# name            <active_objs> <num_objs> <objsize> <objperslab> <pagesperslab> : tunables <limit> <batchcount> <sharedfactor> : slabdata <active_slabs> <num_slabs> <sharedavail>\n");
        break;
    case NAS_PROC_VERSION: word(&w,"NaSeed experimental kernel\n");break;
    case NAS_PROC_CPUINFO:
#if defined(__x86_64__)
        word(&w,"processor\t: 0\narchitecture\t: x86_64\n");
#elif defined(__aarch64__)
        word(&w,"processor\t: 0\narchitecture\t: aarch64\n");
#else
        word(&w,"processor\t: 0\narchitecture\t: riscv64\n");
#endif
        break;
    case NAS_PROC_PID_COMM:
        word(&w,t->comm);ch(&w,'\n');break;
    case NAS_PROC_PID_CMDLINE:
        for(unsigned i=0;i<t->commandline_bytes && i<sizeof(t->commandline);i++)
            ch(&w,t->commandline[i]);
        break;
    case NAS_PROC_PID_STATM:
        decimal(&w,anon_pages(t));
        word(&w," 0 0 0 0 0 0\n"); /* resident pages not measured */
        break;
    case NAS_PROC_PID_STATUS: {
        word(&w,"Name:\t");word(&w,t->comm);
        word(&w,"\nState:\t");ch(&w,t->state==NAS_TASK_ZOMBIE?'Z':
            t->state==NAS_TASK_STOPPED?'T':
            t->state==NAS_TASK_BLOCKED?'S':'R');
        word(&w,"\nTgid:\t");decimal(&w,t->tgid);
        word(&w,"\nPid:\t");decimal(&w,t->pid);
        word(&w,"\nPPid:\t");decimal(&w,t->ppid);
        /* /proc/<pid>/status is the task's REAL Linux identity ABI.
         * Hard-coding root here breaks ps, session supervision and
         * nonroot desktop policy even after setresuid/setresgid succeeds.
         * A legacy zero-credential Task still reports root naturally. */
        const struct nas_credentials *cred=&t->credentials;
        word(&w,"\nUid:\t");decimal(&w,cred->ruid);
        ch(&w,'\t');decimal(&w,cred->euid);
        ch(&w,'\t');decimal(&w,cred->suid);
        ch(&w,'\t');decimal(&w,cred->fsuid);
        word(&w,"\nGid:\t");decimal(&w,cred->rgid);
        ch(&w,'\t');decimal(&w,cred->egid);
        ch(&w,'\t');decimal(&w,cred->sgid);
        ch(&w,'\t');decimal(&w,cred->fsgid);
        word(&w,"\nGroups:");
        for(unsigned g=0;g<cred->group_count && g<NAS_CREDENTIAL_GROUP_LIMIT;g++){
            ch(&w,'\t');decimal(&w,cred->groups[g]);
        }
        ch(&w,'\n');
        unsigned threads=0;
        for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
            const struct nas_task *other=nas_task_at(i);
            if(other && other->state!=NAS_TASK_FREE && other->tgid==t->tgid)threads++;
        }
        word(&w,"Threads:\t");decimal(&w,threads);ch(&w,'\n');
        break;
    }
    case NAS_PROC_PID_STAT: {
        decimal(&w,t->pid);word(&w," (");word(&w,t->comm);
        word(&w,") ");ch(&w,t->state==NAS_TASK_ZOMBIE?'Z':
            t->state==NAS_TASK_STOPPED?'T':
            t->state==NAS_TASK_BLOCKED?'S':'R');
        /* Untracked accounting fields remain zero, not fabricated CPU use. */
        for(unsigned field=4;field<=52;field++) {
            ch(&w,' ');
            if(field==4)decimal(&w,t->ppid);
            else if(field==5)decimal(&w,t->pgid);
            else if(field==6)decimal(&w,t->sid);
            else if(field==14)decimal(&w,t->cpu_runtime_ns/10000000ULL);
            else if(field==20) {
                unsigned threads=0;
                for(unsigned i=0;i<NAS_TASK_LIMIT;i++) {
                    const struct nas_task *other=nas_task_at(i);
                    if(other && other->state!=NAS_TASK_FREE && other->tgid==t->tgid)threads++;
                }
                decimal(&w,threads);
            }else if(field==23)decimal(&w,anon_pages(t)*4096ULL);
            else decimal(&w,0);
        }
        ch(&w,'\n');break;
    }
    default:return -ENOENT;
    }
done:
    if(offset>=w.length)return 0;
    uint64_t n=w.length-offset;
    if(n>size)n=size;
    for(unsigned i=0;i<n;i++)output[i]=(uint8_t)data[offset+i];
    return (int64_t)n;
}
