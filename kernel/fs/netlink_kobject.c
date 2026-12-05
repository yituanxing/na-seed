/* Linux NETLINK_KOBJECT_UEVENT (15) monitor endpoint.
 * Bound subscriptions describe which real multicast group would be heard.
 * This code does not impersonate eudev's user-space group and never emits
 * a synthetic DEVICE=add event for already-enumerated devices. */
#include "netlink_kobject.h"
#include "netlink_common.h"
#include "file_ops.h"
#include "../errno.h"
#include "../mm/heap.h"
#include "../fd.h"
#include "../task.h"
#include "../drivers/input/core.h"
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
#include "../drivers/serial.h"
#endif

#define KOBJECT_PROTOCOL 15U
#define KOBJECT_KERNEL_GROUP 1U
#define KOBJECT_UDEV_GROUP 2U
#define KOBJECT_SUPPORTED_GROUPS (KOBJECT_KERNEL_GROUP|KOBJECT_UDEV_GROUP)
#define KOBJECT_SNDBUF_MIN 2048U
#define KOBJECT_SNDBUF_MAX 262144U
#define KOBJECT_RCVBUF_MIN 4096U
#define KOBJECT_QUEUE_LIMIT 8U
#define KOBJECT_EVENT_BYTES 2048U
#define KOBJECT_KERNEL_EVENT_BYTES 384U
#define POLL_IN 1U
#define KOBJECT_RCVBUF_MAX 262144U
#define POLL_OUT 4U
#define POLL_ERR 8U

struct kobject_record {
    uint16_t length,group;
    uint32_t port_id,pid,uid,gid;
    uint8_t data[KOBJECT_EVENT_BYTES];
};
struct kobject_socket {
    struct nas_nl_endpoint ep;
    uint32_t groups;
    bool passcred,overrun;
    unsigned queued_bytes;
    struct nas_kobject_filter_insn *filter;
    unsigned filter_count;
    uint32_t last_sender[3],last_group;
    struct kobject_record queue[KOBJECT_QUEUE_LIMIT];
};
static const struct nas_file_ops ops;
static uint32_t next_port=UINT32_C(0x70000000);
static struct kobject_socket *socket_at(unsigned slot) {
    return (struct kobject_socket *)nas_nl_private(slot,&ops);
}
static struct kobject_socket *live(unsigned slot) {
    struct kobject_socket *s=socket_at(slot);
    return s && nas_nl_live(slot,&s->ep)?s:NULL;
}
bool nas_netlink_kobject_is_slot(unsigned slot) {return live(slot)!=NULL;}
int nas_netlink_kobject_open(unsigned slot,uint32_t owner_pid) {
    void *memory=NULL;
    int rc=nas_nl_socket_alloc(slot,&ops,sizeof(struct kobject_socket),&memory);
    if(rc)return rc;
    struct kobject_socket *s=(struct kobject_socket *)memory;
    *s=(struct kobject_socket){
        .ep={.owned=true,.owner_pid=owner_pid,
             .send_quota=NAS_NETLINK_MAX_DATAGRAM,
             .receive_quota=KOBJECT_RCVBUF_MIN}};
    return 0;
}
int nas_netlink_kobject_protocol(unsigned slot) {
    return live(slot)?(int)KOBJECT_PROTOCOL:-EBADF;
}
static bool port_used(uint32_t port,unsigned protocol) {
    (void)protocol;
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++) {
        struct kobject_socket *s=socket_at(i);
        if(s && s->ep.owned && s->ep.bound && s->ep.port_id==port)
            return true;
    }
    return false;
}
int nas_netlink_kobject_bind(unsigned slot,const uint8_t *address,unsigned length) {
    struct kobject_socket *s=live(slot);
    if(!s)return -EBADF;
    uint32_t port=0,groups=0;
    int rc=nas_nl_parse_address(address,length,&port,&groups);
    if(rc)return rc;
    if(groups&~KOBJECT_SUPPORTED_GROUPS)return -EINVAL;
    rc=nas_nl_bind_port(&s->ep.bound,&s->ep.port_id,s->ep.owner_pid,
                        port,&next_port,KOBJECT_PROTOCOL,port_used);
    if(!rc)s->groups=groups;
    return rc;
}
int nas_netlink_kobject_getsockname(unsigned slot,uint8_t address[12]) {
    struct kobject_socket *s=live(slot);
    return nas_nl_name(s?&s->ep:NULL,address,s?s->groups:0);
}
int nas_netlink_kobject_set_sndbuf(unsigned slot,uint32_t requested) {
    struct kobject_socket *s=live(slot);
    return nas_nl_set_quota(s?&s->ep:NULL,false,requested,
                            KOBJECT_SNDBUF_MIN,KOBJECT_SNDBUF_MAX);
}
int nas_netlink_kobject_get_sndbuf(unsigned slot,uint32_t *bytes) {
    struct kobject_socket *s=live(slot);
    return nas_nl_get_quota(s?&s->ep:NULL,false,bytes);
}
int nas_netlink_kobject_set_rcvbuf(unsigned slot,uint32_t requested) {
    struct kobject_socket *s=live(slot);
    return nas_nl_set_quota(s?&s->ep:NULL,true,requested,
                            KOBJECT_RCVBUF_MIN,KOBJECT_RCVBUF_MAX);
}
int nas_netlink_kobject_get_rcvbuf(unsigned slot,uint32_t *bytes) {
    struct kobject_socket *s=live(slot);
    return nas_nl_get_quota(s?&s->ep:NULL,true,bytes);
}
int nas_netlink_kobject_set_passcred(unsigned slot,bool value) {
    struct kobject_socket *s=live(slot);
    if(!s)return -EBADF;
    s->passcred=value;
    return 0;
}
int nas_netlink_kobject_get_passcred(unsigned slot,bool *value) {
    struct kobject_socket *s=live(slot);
    if(!s)return -EBADF;
    if(!value)return -EINVAL;
    *value=s->passcred;
    return 0;
}

/* Deliberately limited classic BPF ISA: bounded big-endian packet reads,
 * immediate AND, forward branches and explicit verdicts. This covers the
 * native libudev emitter and never treats an unknown program as allow-all.
 * No VM stores, register-indirect loads, extensions or executable memory. */
enum {
    CBPF_LD_W_ABS=0x20U, CBPF_LD_H_ABS=0x28U, CBPF_LD_B_ABS=0x30U,
    CBPF_AND_K=0x54U, CBPF_JA=0x05U, CBPF_JEQ_K=0x15U,
    CBPF_RET_K=0x06U, CBPF_RET_A=0x16U
};
static int verify_filter(const struct nas_kobject_filter_insn *p,unsigned count) {
    if(!p || !count || count>NAS_KOBJECT_FILTER_LIMIT)return -EINVAL;
    if(p[count-1U].code!=CBPF_RET_K && p[count-1U].code!=CBPF_RET_A)
        return -EINVAL;
    for(unsigned i=0;i<count;i++) {
        const struct nas_kobject_filter_insn ins=p[i];
        const unsigned remaining=count-i-1U;
        switch(ins.code) {
        case CBPF_JA:
            if(ins.k>=remaining)return -EINVAL;
            break;
        case CBPF_JEQ_K:
            if(ins.jt>=remaining || ins.jf>=remaining)return -EINVAL;
            break;
        case CBPF_LD_W_ABS: case CBPF_LD_H_ABS: case CBPF_LD_B_ABS:
            /* Negative offsets in classic BPF describe extensions or
             * alternate headers; none is implemented by this provider. */
            if(ins.k>=UINT32_C(0x80000000))return -EOPNOTSUPP;
            break;
        case CBPF_AND_K: case CBPF_RET_K: case CBPF_RET_A:
            break;
        default:
            return -EOPNOTSUPP;
        }
    }
    return 0;
}
int nas_netlink_kobject_attach_filter(unsigned slot,
        struct nas_kobject_filter_insn *program,unsigned count) {
    struct kobject_socket *s=live(slot);
    if(!s)return -EBADF;
    int rc=verify_filter(program,count);
    if(rc)return rc;
    struct nas_kobject_filter_insn *old=s->filter;
    s->filter=program;
    s->filter_count=count;
    if(old)(void)nas_heap_free(old);
    return 0;
}
static void drop_filter(struct kobject_socket *s) {
    struct nas_kobject_filter_insn *old=s->filter;
    s->filter=NULL;
    s->filter_count=0;
    if(old)(void)nas_heap_free(old);
}
int nas_netlink_kobject_detach_filter(unsigned slot) {
    struct kobject_socket *s=live(slot);
    if(!s)return -EBADF;
    if(!s->filter)return -ENOENT;
    drop_filter(s);
    return 0;
}
static unsigned filter_length(const struct kobject_socket *s,
                              const uint8_t *packet,unsigned length) {
    if(!s->filter)return length;
    uint32_t a=0;
    for(unsigned pc=0;pc<s->filter_count;pc++) {
        const struct nas_kobject_filter_insn ins=s->filter[pc];
        switch(ins.code) {
        case CBPF_LD_W_ABS: case CBPF_LD_H_ABS: case CBPF_LD_B_ABS: {
            const unsigned width=ins.code==CBPF_LD_W_ABS?4U:
                                 ins.code==CBPF_LD_H_ABS?2U:1U;
            if(ins.k>length || width>length-ins.k)return 0;
            a=0;
            for(unsigned j=0;j<width;j++)
                a=(a<<8)|packet[ins.k+j];
            break;
        }
        case CBPF_AND_K:a&=ins.k;break;
        case CBPF_JA:pc+=ins.k;break;
        case CBPF_JEQ_K:pc+=a==ins.k?ins.jt:ins.jf;break;
        case CBPF_RET_K:return ins.k<length?ins.k:length;
        case CBPF_RET_A:return a<length?a:length;
        default:return 0; /* never grant admission on an unknown opcode */
        }
    }
    return 0;
}

/* Ordinary libudev multicast uses group=2 and actual caller identity,
 * never Linux's trusted kernel group=1. Both groups share one bounded FIFO
 * per subscribed socket; no application may inject a kernel-origin event. */
enum queue_outcome {QUEUE_FULL,QUEUE_FILTERED,QUEUE_ACCEPTED};
static enum queue_outcome queue_event(struct kobject_socket *s,const uint8_t *bytes,
                        unsigned length,unsigned group,uint32_t port_id,
                        uint32_t pid,uint32_t uid,uint32_t gid) {
    if(!s)return QUEUE_FULL;
    if(length>KOBJECT_EVENT_BYTES) {
        s->overrun=true;
        return QUEUE_FULL;
    }
    /* Run the recipient's program before checking queue capacity. A
     * rejected packet consumes no memory/quota and raises no overrun. */
    length=filter_length(s,bytes,length);
    if(!length)return QUEUE_FILTERED;
    if(s->ep.count>=KOBJECT_QUEUE_LIMIT ||
       (uint64_t)s->queued_bytes+length>s->ep.receive_quota) {
        s->overrun=true;
        return QUEUE_FULL;
    }
    struct kobject_record *m=&s->queue[
        (s->ep.head+s->ep.count)%KOBJECT_QUEUE_LIMIT];
    m->length=(uint16_t)length;
    m->group=(uint16_t)group;
    m->port_id=port_id;
    m->pid=pid;m->uid=uid;m->gid=gid;
    memcpy(m->data,bytes,length);
    s->queued_bytes+=length;
    s->ep.count++;
    return QUEUE_ACCEPTED;
}
/* A sysfs "uevent" write can re-announce only a device that is still
 * registered with the real input core. This is the same operation invoked
 * by stock udevadm trigger. Merely opening a monitor emits nothing.
 *
 * Each datagram is the Linux NUL-delimited uevent environment format, not a
 * netlink nlmsghdr. Packet size, queue storage, multicast membership and
 * overrun are bounded independently for each real subscriber. */
struct event_builder {
    uint8_t data[KOBJECT_KERNEL_EVENT_BYTES];
    unsigned length;
    bool error;
};
/* Linux KOBJECT_UEVENT SEQNUM belongs to the kernel, not to a single class. */
static uint64_t kobject_sequence;
static void append_piece(struct event_builder *b,const char *piece) {
    if(b->error)return;
    while(*piece) {
        if(b->length>=sizeof(b->data)){b->error=true;return;}
        b->data[b->length++]=(uint8_t)*piece++;
    }
}
static void append_integer(struct event_builder *b,uint64_t value) {
    char digits[24];unsigned count=0;
    do {digits[count++]=(char)('0'+value%10U);value/=10U;}
        while(value && count<sizeof(digits));
    while(count) {
        char digit[2]={digits[--count],0};
        append_piece(b,digit);
    }
}
static void append_nul(struct event_builder *b) {
    if(b->length>=sizeof(b->data)){b->error=true;return;}
    b->data[b->length++]=0;
}
#if defined(NAS_ENABLE_VIRTIO_INPUT) || \
    defined(NAS_ENABLE_H12_QEMU_USB_HID_USERLAND) || \
    defined(NAS_ENABLE_H13_QEMU_USB_MOUSE_USERLAND) || \
    defined(NAS_ENABLE_H14_QEMU_DUAL_HID_USERLAND)
static void event_device_path(struct event_builder *b,unsigned index,
                              bool event_node) {
    append_piece(b,"/devices/virtual/input/input");
    append_integer(b,index);
    if(event_node) {
        append_piece(b,"/event");
        append_integer(b,index);
    }
}
int nas_netlink_kobject_emit_input(unsigned index,bool event_node,
                                  const char *action) {
    const struct nas_input_device *device=nas_input_device_at(index);
    if(!device || !device->registered || device->index!=index)return -ENODEV;
    if(!action || (strcmp(action,"add") && strcmp(action,"change") &&
                   strcmp(action,"remove")))return -EINVAL;
    struct event_builder b={0};
    append_piece(&b,action);
    append_piece(&b,"@");
    event_device_path(&b,index,event_node);
    append_nul(&b);
    append_piece(&b,"ACTION=");append_piece(&b,action);append_nul(&b);
    append_piece(&b,"DEVPATH=");
    event_device_path(&b,index,event_node);
    append_nul(&b);
    append_piece(&b,"SUBSYSTEM=input");append_nul(&b);
    if(event_node) {
        append_piece(&b,"DEVNAME=input/event");
        append_integer(&b,index);
        append_nul(&b);
        append_piece(&b,"MAJOR=13");append_nul(&b);
        append_piece(&b,"MINOR=");append_integer(&b,index+64U);
        append_nul(&b);
    }
    append_piece(&b,"SEQNUM=");append_integer(&b,++kobject_sequence);
    append_nul(&b);
    if(b.error)return -EOVERFLOW;
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
    unsigned subscribers=0,accepted=0,rejected=0;
#endif
    for(unsigned slot=0;slot<NAS_OPEN_FILE_LIMIT;slot++) {
        struct kobject_socket *s=live(slot);
        if(!s || !(s->groups&KOBJECT_KERNEL_GROUP))continue;
        enum queue_outcome queued=queue_event(s,b.data,b.length,KOBJECT_KERNEL_GROUP,
                                0,0,0,0);
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
        ++subscribers;
        if(queued==QUEUE_ACCEPTED)++accepted;else ++rejected;
#else
        (void)queued;
#endif
    }
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
    /* Observes actual kernel queue admission, not user-space processing. */
    if(event_node && index<2U && !strcmp(action,"add")) {
        nas_print("[ARM64 INPUT UEVENT TX] device=");
        nas_dec(index);nas_print(" subscribers=");nas_dec(subscribers);
        nas_print(" queued=");nas_dec(accepted);
        nas_print(" dropped=");nas_dec(rejected);nas_print("\n");
    }
#endif
    return 0;
}
#else
int nas_netlink_kobject_emit_input(unsigned index,bool event_node,
                                  const char *action) {
    (void)index;(void)event_node;(void)action;
    return -EOPNOTSUPP; /* Input core is absent from this kernel build. */
}
#endif
/* Real DRM devices have been enumerated by the physical GPU owner before
 * userspace starts. A write to their existing sysfs uevent attribute
 * replays KOBJ_ADD exactly as Linux udevadm trigger expects. The caller
 * validates the physical sysfs node; this never fabricates a new GPU. */
int nas_netlink_kobject_emit_drm(const char *devpath,bool render,
                                const char *action) {
    if(!devpath || strncmp(devpath,"/devices/",9U))return -EINVAL;
    if(!action || (strcmp(action,"add") && strcmp(action,"change") &&
                   strcmp(action,"remove")))return -EINVAL;
    struct event_builder b={0};
    append_piece(&b,action);append_piece(&b,"@");
    append_piece(&b,devpath);append_nul(&b);
    append_piece(&b,"ACTION=");append_piece(&b,action);append_nul(&b);
    append_piece(&b,"DEVPATH=");append_piece(&b,devpath);append_nul(&b);
    append_piece(&b,"SUBSYSTEM=drm");append_nul(&b);
    append_piece(&b,"DEVTYPE=drm_minor");append_nul(&b);
    append_piece(&b,"DEVNAME=dri/");
    append_piece(&b,render?"renderD128":"card0");append_nul(&b);
    append_piece(&b,"MAJOR=226");append_nul(&b);
    append_piece(&b,render?"MINOR=128":"MINOR=0");append_nul(&b);
    append_piece(&b,"SEQNUM=");append_integer(&b,++kobject_sequence);
    append_nul(&b);
    if(b.error)return -EOVERFLOW;
    for(unsigned slot=0;slot<NAS_OPEN_FILE_LIMIT;slot++) {
        struct kobject_socket *s=live(slot);
        if(!s || !(s->groups&KOBJECT_KERNEL_GROUP))continue;
        (void)queue_event(s,b.data,b.length,KOBJECT_KERNEL_GROUP,
                          0,0,0,0);
    }
    return 0;
}
int64_t nas_netlink_kobject_sendto(unsigned slot,const uint8_t *bytes,
    unsigned length,const uint8_t *destination,unsigned destination_length) {
    struct kobject_socket *sending=live(slot);
    if(!sending)return -EBADF;
    if(!bytes || !length)return -EINVAL;
    if(length>KOBJECT_EVENT_BYTES)return -EMSGSIZE;
    uint32_t target_pid=0,groups=0;
    int rc=nas_nl_parse_address(destination,destination_length,
                                &target_pid,&groups);
    if(rc)return rc;
    /* Real eudev 3.2.14 dispatches queued device events by unicast
     * from the manager's bound NETLINK_KOBJECT port to its bound worker
     * monitor port (nl_groups=0), then multicasts processed events to
     * libudev listeners (nl_pid=0,nl_groups=2). No user may inject the
     * kernel-origin group=1. Compare the immutable bound File port,
     * NOT the caller's tgid, when routing to a worker. */
    const bool unicast=target_pid!=0U && groups==0U;
    const bool multicast=target_pid==0U && groups==KOBJECT_UDEV_GROUP;
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
    /* Stock eudev manager/worker outcome, not merely group-1 broadcast:
     * prove whether unicast to the worker port succeeds and whether the
     * userspace processed-event multicast (group 2) is ever sent. */
    static unsigned eudev_send_audits;
    const bool audit_eudev=nas_current_task &&
       (!strcmp(nas_current_task->comm,"udevd") ||
        !strcmp(nas_current_task->comm,"eudevd")) &&
       eudev_send_audits<96U;
    /* The input uevent queue already reaches udevd. Different workers
     * emit unrelated group-2 completion packets, so log the ACTUAL
     * DEVPATH property of each unmodified worker/monitor message before
     * attributing a completion to /devices/virtual/input/event{0,1}. */
    char event_path[116]={0};
    if(audit_eudev) {
        static const char prefix[]="DEVPATH=";
        for(unsigned offset=0;offset+sizeof(prefix)-1U<length;offset++) {
            if(memcmp(bytes+offset,prefix,sizeof(prefix)-1U))continue;
            unsigned n=0;
            for(unsigned pos=offset+sizeof(prefix)-1U;
                pos<length && n<sizeof(event_path)-1U;pos++) {
                unsigned char c=bytes[pos];
                if(!c || c=='\n')break;
                event_path[n++]=c>=32U && c<=126U?(char)c:'?';
            }
            break;
        }
    }
#endif
    if(!unicast && !multicast)return -EOPNOTSUPP;
    if(!nas_current_task || nas_current_task->credentials.euid!=0U)
        return -EPERM;
    /* Linux autobinds an unbound AF_NETLINK sender; a second socket in
     * the same process gets a unique port distinct from its Task PID.
     * The sender's sockaddr_nl port and SCM_CREDENTIALS PID are separate
     * authenticated identities and MUST NOT be conflated. */
    if(!sending->ep.bound) {
        rc=nas_nl_bind_port(&sending->ep.bound,&sending->ep.port_id,
                            sending->ep.owner_pid,0,&next_port,
                            KOBJECT_PROTOCOL,port_used);
        if(rc)return rc;
    }
    const uint32_t source_port=sending->ep.port_id;
    const uint32_t task_pid=(uint32_t)nas_current_task->tgid;
    const uint32_t uid=nas_current_task->credentials.euid;
    const uint32_t gid=nas_current_task->credentials.egid;
    if(unicast) {
        for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++) {
            struct kobject_socket *dst=live(i);
            if(!dst || !dst->ep.bound ||
               dst->ep.port_id!=target_pid)continue;
            const int64_t delivered=
                queue_event(dst,bytes,length,0U,source_port,
                            task_pid,uid,gid)==QUEUE_FULL ? -EAGAIN:(int64_t)length;
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
            if(audit_eudev) {
                eudev_send_audits++;
                nas_print("[ARM64 EUDEV WORKER TX] sender=");
                nas_dec(task_pid);nas_print(" target_port=");
                nas_dec(target_pid);nas_print(" owner=");
                nas_dec(dst->ep.owner_pid);
                if(event_path[0]) {nas_print(" devpath=");nas_print(event_path);}
                nas_print(" rc=");
                if(delivered<0) {nas_print("-");nas_dec((uint64_t)-delivered);}
                else nas_dec((uint64_t)delivered);
                nas_print("\n");
            }
#endif
            return delivered;
        }
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
        if(audit_eudev) {
            eudev_send_audits++;
            nas_print("[ARM64 EUDEV WORKER TX] sender=");
            nas_dec(task_pid);nas_print(" target_port=");
            nas_dec(target_pid);nas_print(" rc=-");
            nas_dec(ECONNREFUSED);nas_print("\n");
        }
#endif
        return -ECONNREFUSED;
    }
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
    unsigned group2_accepted=0,group2_dropped=0;
#endif
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++) {
        struct kobject_socket *dst=live(i);
        if(dst && (dst->groups&KOBJECT_UDEV_GROUP)) {
            const enum queue_outcome queued=queue_event(dst,bytes,length,
                                          KOBJECT_UDEV_GROUP,source_port,
                                          task_pid,uid,gid);
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
            if(queued==QUEUE_ACCEPTED)group2_accepted++;else group2_dropped++;
#else
            (void)queued;
#endif
        }
    }
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
    if(audit_eudev) {
        eudev_send_audits++;
        nas_print("[ARM64 EUDEV PROCESSED TX] sender=");
        nas_dec(task_pid);nas_print(" group2_queued=");
        nas_dec(group2_accepted);nas_print(" group2_dropped=");
        nas_dec(group2_dropped);
        if(event_path[0]) {nas_print(" devpath=");nas_print(event_path);}
        nas_print("\n");
    }
#endif
    return (int64_t)length;
}
int64_t nas_netlink_kobject_recvmsg(unsigned slot,uint8_t *destination,
    unsigned capacity,unsigned flags,uint8_t source[12],
    uint32_t *source_length,uint32_t *msg_flags) {
    struct kobject_socket *s=live(slot);
    if(!s)return -EBADF;
    const struct kobject_record *record=&s->queue[s->ep.head];
    const unsigned payload_len=record->length;
    const uint32_t group=record->group,source_port=record->port_id;
    const uint32_t pid=record->pid,uid=record->uid,gid=record->gid;
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
    const char input_prefix[]="add@/devices/virtual/input/input";
    bool input_record=s->ep.count && payload_len>=sizeof(input_prefix)-1U &&
                      !memcmp(record->data,input_prefix,
                              sizeof(input_prefix)-1U);
#endif
    int64_t got=nas_nl_receive_checked(&s->ep,KOBJECT_QUEUE_LIMIT,
          destination,capacity,record->data,payload_len,flags,
          source,group,source_length,msg_flags,&s->overrun);
#if defined(__aarch64__) && defined(NAS_ENABLE_VIRTIO_INPUT)
    static unsigned input_recv_audit_count;
    if(input_record && input_recv_audit_count++<32U) {
        nas_print("[ARM64 INPUT UEVENT RX] task=");
        nas_dec(nas_current_task?(uint64_t)nas_current_task->tgid:0);
        nas_print(" socket_owner=");nas_dec(s->ep.owner_pid);
        nas_print(" group=");nas_dec(group);
        nas_print(" bytes=");nas_dec(payload_len);
        nas_print(" ret=");
        if(got<0){nas_print("-");nas_dec((uint64_t)-got);}
        else nas_dec((uint64_t)got);
        nas_print("\n");
    }
#endif
    if(got>=0) {
        if(source)nas_nl_wr32(source+4,source_port);
        s->last_sender[0]=pid;
        s->last_sender[1]=uid;
        s->last_sender[2]=gid;
        s->last_group=group;
        if(!(flags&2U))s->queued_bytes-=payload_len;
    }
    return got;
}
/* Called immediately after an actual Netlink recvmsg, on NaSeed's
 * currently single-CPU Task/FD ownership path. No caller chooses creds. */
int nas_netlink_kobject_last_sender(unsigned slot,uint32_t sender[3],
                                   uint32_t *group) {
    struct kobject_socket *s=live(slot);
    if(!s)return -EBADF;
    if(!sender || !group)return -EINVAL;
    memcpy(sender,s->last_sender,sizeof(s->last_sender));
    *group=s->last_group;
    return 0;
}
static uint64_t read_plan(unsigned slot,uint64_t requested) {
    struct kobject_socket *s=live(slot);
    if(!s)return (uint64_t)-EBADF;
    if(requested && s->overrun)return (uint64_t)-ENOBUFS;
    return nas_nl_read_plan(&s->ep,requested,
                            s->queue[s->ep.head].length);
}
static uint64_t read_bytes(unsigned slot,uint8_t *dst,uint64_t count) {
    return (uint64_t)nas_netlink_kobject_recvmsg(slot,dst,(unsigned)count,
                                                  0,NULL,NULL,NULL);
}
static uint16_t poll_description(unsigned slot,uint16_t events) {
    struct kobject_socket *s=live(slot);
    return s?nas_nl_poll(&s->ep,events,
             s->ep.count<KOBJECT_QUEUE_LIMIT &&
             s->queued_bytes<s->ep.receive_quota,
             s->overrun):POLL_ERR;
}
static void release(unsigned slot) {
    struct kobject_socket *s=socket_at(slot);
    if(s)drop_filter(s);
    nas_nl_socket_release(slot,&ops);
}
static const struct nas_file_ops ops={
    .read_plan=read_plan,.read=read_bytes,
    .io_wait_flags=NAS_IO_WAIT_INITIAL_EAGAIN|NAS_IO_WAIT_RETRY,
    .poll_description=poll_description,.release=release
};
const struct nas_file_ops *nas_netlink_kobject_ops(void){return &ops;}
