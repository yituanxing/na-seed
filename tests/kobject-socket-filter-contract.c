/* Host fixture exercising the real KOBJECT_UEVENT provider and socket queue. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../kernel/fs/netlink_kobject.c"
#include "../kernel/fs/socket_syscall.c"

struct nas_open_file nas_open_files[NAS_OPEN_FILE_LIMIT];
static struct nas_fd_table fds;
static struct nas_task task={.fds=&fds};
/* Two known fixture user objects. Do not emulate kernel usercopy by blindly
 * dereferencing arbitrary addresses: deliberately malformed ABI pointers
 * must fail without reaching the provider. */
static struct test_fprog {uint16_t len; uint8_t pad[6]; uint64_t code;} uopt;
static struct nas_kobject_filter_insn ucode[NAS_KOBJECT_FILTER_LIMIT];
bool nas_user_read_bytes(uint64_t addr,uint8_t *dst,uint64_t len) {
    if((addr==(uint64_t)(uintptr_t)&uopt && len<=sizeof(uopt)) ||
       (addr==(uint64_t)(uintptr_t)ucode && len<=sizeof(ucode))) {
        memcpy(dst,(const void *)(uintptr_t)addr,(size_t)len);
        return true;
    }
    return false;
}
bool nas_netlink_core_is_slot(unsigned s) {return nas_netlink_kobject_is_slot(s);}
int nas_netlink_core_protocol(unsigned s) {return nas_netlink_kobject_protocol(s);}
int nas_netlink_core_set_sndbuf(unsigned s,uint32_t n) {
    return nas_netlink_kobject_set_sndbuf(s,n);
}
int nas_netlink_core_set_rcvbuf(unsigned s,uint32_t n) {
    return nas_netlink_kobject_set_rcvbuf(s,n);
}
int nas_netlink_generic_set_passcred(unsigned s,bool enabled) {
    (void)s;(void)enabled;return -ENOPROTOOPT;
}
int nas_netlink_route_set_passcred(unsigned s,bool enabled) {
    (void)s;(void)enabled;return -ENOPROTOOPT;
}
int nas_netlink_generic_add_membership(unsigned s,uint32_t group) {
    (void)s;(void)group;return -ENOPROTOOPT;
}
int nas_netlink_route_add_membership(unsigned s,uint32_t group) {
    (void)s;(void)group;return -ENOPROTOOPT;
}
static int64_t setopt(unsigned fd,unsigned op,uint64_t ptr,unsigned len) {
    return (int64_t)sys_netlink_setsockopt(fd,1,op,ptr,len);
}

struct nas_task *nas_current_task=&task;
static unsigned allocations;
void *nas_heap_alloc(size_t bytes) {
    void *p=malloc(bytes);
    if(p)++allocations;
    return p;
}
void *nas_heap_calloc(size_t n,size_t bytes) {
    void *p=calloc(n,bytes);
    if(p)++allocations;
    return p;
}
bool nas_heap_free(void *pointer) {
    assert(pointer && allocations);
    --allocations;
    free(pointer);
    return true;
}
static void open_bound(unsigned slot,uint32_t port,uint32_t groups) {
    nas_open_files[slot].refcount=1;
    nas_open_files[slot].ops=nas_netlink_kobject_ops();
    assert(!nas_netlink_kobject_open(slot,port));
    uint8_t addr[12];
    nas_nl_make_address(addr,port,groups);
    assert(!nas_netlink_kobject_bind(slot,addr,sizeof(addr)));
}
static int install(unsigned slot,const struct nas_kobject_filter_insn *p,unsigned n) {
    struct nas_kobject_filter_insn *copy=nas_heap_alloc(n*sizeof(*p));
    assert(copy);
    memcpy(copy,p,n*sizeof(*p));
    const int rc=nas_netlink_kobject_attach_filter(slot,copy,n);
    if(rc)assert(nas_heap_free(copy));
    return rc;
}
static int64_t send_to(const uint8_t *p,unsigned n,uint32_t port,uint32_t groups) {
    uint8_t addr[12];
    nas_nl_make_address(addr,port,groups);
    return nas_netlink_kobject_sendto(0,p,n,addr,sizeof(addr));
}
int main(void) {
    task.tgid=432;
    task.credentials.euid=0;
    task.credentials.egid=77;
    open_bound(0,100,0);
    open_bound(1,200,KOBJECT_UDEV_GROUP);
    open_bound(2,300,KOBJECT_UDEV_GROUP);
    open_bound(3,400,KOBJECT_KERNEL_GROUP);

    /* Minimal libudev-shaped program: recognize non-udev bytes separately,
     * then evaluate a big-endian bloom word and keep only the chosen prefix. */
    const struct nas_kobject_filter_insn filter[]={
        {0x20,0,0,8}, {0x15,1,0,0xfeedcafe}, {0x06,0,0,0xffffffff},
        {0x20,0,0,32}, {0x54,0,0,0x101}, {0x15,1,0,0x101},
        {0x06,0,0,0}, {0x06,0,0,36},
    };
    const struct nas_kobject_filter_insn unchecked[]={
        {0x15,255,0,0}, {0x06,0,0,0xffffffff},
    };
    const struct nas_kobject_filter_insn unknown[]={
        {0x88,0,0,0}, {0x06,0,0,0xffffffff},
    };
    const struct nas_kobject_filter_insn drop[]={ {0x06,0,0,0} };
    fds.entries[1]=(struct nas_fd_entry){.kind=FD_SOCKET,.slot=1};
    fds.entries[3]=(struct nas_fd_entry){.kind=FD_SOCKET,.slot=3};
    uint64_t user=(uint64_t)(uintptr_t)&uopt;
    assert(setopt(2,26,user,sizeof(uopt))==-EBADF);
    assert(setopt(1,26,user,8)==-EINVAL);
    assert(setopt(1,26,user,17)==-EINVAL);
    assert(setopt(1,26,0,sizeof(uopt))==-EFAULT);
    assert(setopt(1,26,user,sizeof(uopt))==-EINVAL); /* zero count */
    uopt.len=NAS_KOBJECT_FILTER_LIMIT+1;
    assert(setopt(1,26,user,sizeof(uopt))==-EINVAL);
    uopt.len=sizeof(filter)/sizeof(*filter);
    uopt.code=UINT64_MAX;
    const unsigned before_attach=allocations;
    assert(setopt(1,26,user,sizeof(uopt))==-EFAULT);
    assert(allocations==before_attach);
    memcpy(ucode,filter,sizeof(filter));
    uopt.code=(uint64_t)(uintptr_t)ucode;
    assert(!setopt(1,26,user,sizeof(uopt)));
    memset(ucode,0,sizeof(ucode)); /* provider must own a stable snapshot */

    assert(install(1,unchecked,2)==-EINVAL);
    assert(install(1,unknown,2)==-EOPNOTSUPP);
    assert(!install(3,drop,1));

    uint8_t bytes[40]={0},out[48],source[12];
    bytes[8]=0xfe; bytes[9]=0xed; bytes[10]=0xca; bytes[11]=0xfe;
    bytes[34]=1;
    assert(send_to(bytes,40,200,0)==40); /* rejected silently, no queue/overrun */
    assert(nas_netlink_kobject_recvmsg(1,out,sizeof(out),0,NULL,NULL,NULL)==-EAGAIN);
    bytes[35]=1;
    assert(send_to(bytes,33,200,0)==33); /* checked packet load out of bounds */
    assert(nas_netlink_kobject_recvmsg(1,out,sizeof(out),0,NULL,NULL,NULL)==-EAGAIN);
    assert(send_to(bytes,40,0,KOBJECT_UDEV_GROUP)==40);
    uint32_t flags=48,len=0,creds[3],group=0;
    assert(nas_netlink_kobject_recvmsg(1,out,sizeof(out),0,source,&len,&flags)==36);
    assert(!flags && len==12 && nas_nl_rd32(source+4)==100);
    assert(!memcmp(out,bytes,36));
    assert(!nas_netlink_kobject_last_sender(1,creds,&group));
    assert(creds[0]==432 && creds[1]==0 && creds[2]==77 && group==2);
    assert(nas_netlink_kobject_recvmsg(2,out,sizeof(out),0,NULL,NULL,NULL)==40);

    assert(!nas_netlink_kobject_emit_drm("/devices/test/drm/card0",false,"add"));
    assert(nas_netlink_kobject_recvmsg(3,out,sizeof(out),0,NULL,NULL,NULL)==-EAGAIN);
    assert(setopt(3,27,user,3)==-EINVAL);
    assert(setopt(3,27,UINT64_MAX,4)==-EFAULT);
    assert(!setopt(3,27,user,4));
    assert(setopt(3,27,user,sizeof(uopt))==-ENOENT);
    assert(!nas_netlink_kobject_emit_drm("/devices/test/drm/card0",false,"add"));
    assert(nas_netlink_kobject_recvmsg(3,out,sizeof(out),0,source,&len,&flags)>0);
    assert(nas_nl_rd32(source+4)==0);
    assert(!nas_netlink_kobject_last_sender(3,creds,&group));
    assert(!creds[0] && !creds[1] && !creds[2] && group==1);

    /* Fill the receiver with accepted records; a filtered send must not
     * raise ENOBUFS, and replacing the program must retain queued records. */
    for(unsigned i=0;i<KOBJECT_QUEUE_LIMIT;i++)assert(send_to(bytes,40,200,0)==40);
    assert(!install(1,drop,1));
    assert(send_to(bytes,40,200,0)==40);
    for(unsigned i=0;i<KOBJECT_QUEUE_LIMIT;i++)
        assert(nas_netlink_kobject_recvmsg(1,out,sizeof(out),0,NULL,NULL,NULL)==36);
    assert(nas_netlink_kobject_recvmsg(1,out,sizeof(out),0,NULL,NULL,NULL)==-EAGAIN);
    assert(send_to(bytes,40,0,KOBJECT_KERNEL_GROUP)==-EOPNOTSUPP);
    task.credentials.euid=1000;
    assert(send_to(bytes,40,200,0)==-EPERM);

    for(unsigned slot=0;slot<4;slot++)nas_netlink_kobject_ops()->release(slot);
    assert(!allocations);
    puts("KOBJECT_SOCKET_FILTER_CONTRACT_PASS");
}
