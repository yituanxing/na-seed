/* Shared Linux AF_UNIX / AF_INET userspace socket ABI adapter. AF_UNIX
 * remains an owned UNIX File; AF_INET uses the upstream lwIP OpenFile
 * provider on every ISA. This layer parses Linux syscall arguments and sockaddr.
 * No NIC policy, Netconn waits or ISA syscall numbers enter here. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "../errno.h"
#include "../task.h"
#include "../task/capability.h"
#include "../fd.h"
#include "../pipe.h"
#include "lookup.h"
#include "vfs.h"
#include "../lib/string.h"
#include "../mm/usercopy.h"
#include "../mm/heap.h"
#include "../panic.h"
#include "../drivers/serial.h"
#include "io.h"
#include "file_ops.h"
#include "unix_socket.h"
#include "unix_record.h"
#include "syscall.h"
#include "socket_syscall.h"
#include "path_request.h"
#include "../../ports/lwip/socket_port.h"
#include "../../ports/lwip/network_boot.h"
#include "netlink_core.h"
#include "netlink_kobject.h"
#include "netlink_generic.h"
#include "netlink_route.h"
#include "packet_socket.h"
#define TASK (*nas_current_task)

/* The Netlink protocol registry is the only family-specific owner. This
 * Linux syscall adapter deliberately has no provider selection branches. */

/* Only this Linux ABI adapter decodes the network-order sockaddr_in wire
 * format; Netconn and the driver never own this host-order stack value. */
struct nas_ipv4_endpoint { uint32_t address; uint16_t port; };

static bool lwip_fd(uint64_t fd) {
    return fd<NAS_FD_LIMIT && TASK.fds->entries[fd].kind==FD_SOCKET &&
           nas_lwip_socket_is_slot(TASK.fds->entries[fd].slot);
}
static bool netlink_fd(uint64_t fd) {
    return fd<NAS_FD_LIMIT && TASK.fds->entries[fd].kind==FD_SOCKET &&
           nas_netlink_core_is_slot(TASK.fds->entries[fd].slot);
}
static bool packet_fd(uint64_t fd) {
    return fd<NAS_FD_LIMIT && TASK.fds->entries[fd].kind==FD_SOCKET &&
           nas_packet_socket_is_slot(TASK.fds->entries[fd].slot);
}
static struct nas_lwip_bridge_address lwip_address(
                                     struct nas_ipv4_endpoint endpoint) {
    return (struct nas_lwip_bridge_address){
        .ipv4=endpoint.address,.port=endpoint.port
    };
}
/* OPEN is asynchronous. Subsequent local control submissions can queue
 * behind it, but a full worker queue is not a successful parked command.
 * Only a truly queued command reports the Task-block sentinel -EAGAIN. */
static uint64_t lwip_control_result(int rc) {
    return (uint64_t)(int64_t)(rc==-EAGAIN ? -ENOBUFS : rc ? rc : -EAGAIN);
}

/* AF_UNIX SOCK_STREAM: same global refcounted open descriptions as pipe2
 * and socketpair. A listener owns pending accepted slots, never a task-local
 * FD until accept transfers ownership. All ISA-specific numbers are decoded
 * above this shared implementation. */
static bool record_fd(uint64_t fd) {
    return fd<NAS_FD_LIMIT && TASK.fds->entries[fd].kind==FD_SOCKET &&
           nas_unix_record_is_slot(TASK.fds->entries[fd].slot);
}
static bool unix_fd(uint64_t fd) {
    return fd<NAS_FD_LIMIT && TASK.fds->entries[fd].kind==FD_SOCKET &&
           nas_file_slot_live(TASK.fds->entries[fd].slot)
           && !nas_lwip_socket_is_slot(TASK.fds->entries[fd].slot)
           && !nas_netlink_core_is_slot(TASK.fds->entries[fd].slot)
           && !nas_packet_socket_is_slot(TASK.fds->entries[fd].slot)
           && !nas_unix_record_is_slot(TASK.fds->entries[fd].slot)
           ;
}
static uint64_t sys_socket(uint64_t domain,uint64_t type,uint64_t protocol) {
    if(domain!=1 && domain!=2 && domain!=17
       && domain!=16 /* Linux AF_NETLINK */
       )return (uint64_t)-EAFNOSUPPORT;
    unsigned socket_type=(unsigned)(type&15U);
    if(((domain==16 || domain==17) && socket_type!=3U) ||
       (socket_type!=1U
        && !(domain==1 && (socket_type==2U || socket_type==5U))
        && !(domain==2 && (socket_type==2U || socket_type==3U))
        && !(domain==16 && socket_type==3U) /* SOCK_RAW Netlink */
        && !(domain==17 && socket_type==3U) /* SOCK_RAW Ethernet */
       ) || (type&~(15ULL|0x800ULL|0x80000ULL)))
        return (uint64_t)-ESOCKTNOSUPPORT;
    if(domain==2 && socket_type==3U && protocol!=1U)
        return (uint64_t)-EPROTONOSUPPORT;
    if(protocol && !(domain==2 && protocol==6 && socket_type==1U)
       && !(domain==2 && protocol==17 && socket_type==2U)
       && !(domain==2 && protocol==1 && socket_type==3U)
       && !(domain==16 && socket_type==3U && protocol<=UINT32_MAX &&
            nas_netlink_core_supports((unsigned)protocol))
       && domain!=17
       )
        return (uint64_t)-EPROTONOSUPPORT;
    if(((domain==2 && socket_type==3U) || domain==17) &&
       !nas_credentials_can_net_raw(&TASK.credentials))
        return (uint64_t)-EPERM;
    unsigned fds[2],slots[2];
    /* Closing Netconns retain the original indexed bridge generation until
     * native worker teardown. Generic Files may reuse zero-ref slots; a new
     * AF_INET socket must skip the still-closing native bridge slot instead
     * of reporting false ENFILE while many other slots are available. */
    int capacity=
        domain==2 ?
        nas_fd_reserve_filtered(nas_current_task,0,1,fds,slots,"socket",
                                nas_lwip_socket_slot_reusable) :
        nas_fd_reserve(nas_current_task,0,1,fds,slots,"socket");
    if(capacity)return (uint64_t)(int64_t)capacity;
    unsigned fd=fds[0],slot=slots[0];
    if(!nas_fd_install_new(nas_current_task,fd,slot,FD_SOCKET,
                           2ULL|(type&0x800ULL),(type&0x80000ULL)!=0))
        nas_fail("reserved socket descriptor became occupied");
    if(domain==1 && socket_type!=1U) {
        int rc=nas_unix_record_open(slot,socket_type);
        if(rc) {nas_fs_close_fd(fd);return (uint64_t)(int64_t)rc;}
    }
    if(domain==1 && socket_type==1U) {
        int rc=nas_unix_socket_init(slot);
        if(rc) {
            nas_fs_close_fd(fd);
            return (uint64_t)(int64_t)rc;
        }
    }
    if(domain==2) {
        nas_open_files[slot].ops=nas_lwip_socket_port_ops();
        enum nas_lwip_bridge_type native_type=socket_type==1U ?
            NAS_LWIP_BRIDGE_TCP : socket_type==2U ?
            NAS_LWIP_BRIDGE_UDP:NAS_LWIP_BRIDGE_RAW_ICMP;
        int rc=nas_lwip_socket_open(slot,native_type);
        if(rc) {
            nas_fs_close_fd(fd); /* same FileOps finalizer, no second table */
            return (uint64_t)(int64_t)rc;
        }
    }
    if(domain==16) {
        uint32_t pid=(uint32_t)nas_task_process_pid(nas_current_task);
        int rc=nas_netlink_core_open(slot,pid,(unsigned)protocol,
                                    &nas_open_files[slot].ops);
        if(rc) {
            nas_fs_close_fd(fd);
            return (uint64_t)(int64_t)rc;
        }
    }
    if(domain==17) {
        nas_open_files[slot].ops=nas_packet_socket_ops();
        /* socket(AF_PACKET,SOCK_RAW,protocol) takes network-order ETH_P_* */
        uint16_t proto=(uint16_t)((protocol&255U)<<8 | ((protocol>>8)&255U));
        int rc=nas_packet_socket_open(slot,socket_type,proto);
        if(rc) {
            nas_fs_close_fd(fd);
            return (uint64_t)(int64_t)rc;
        }
    }
    return fd;
}
/* Linux sockaddr_ll is an exact 20-byte wire header. Ethernet protocol
 * remains in network byte order at the UAPI boundary; internal matching is
 * host order, just like real tpacket2 frames' skb->protocol. */
static uint64_t sys_packet_bind(uint64_t fd,uint64_t addr,uint64_t length) {
    if(!packet_fd(fd))return (uint64_t)-EBADF;
    if(length<20)return (uint64_t)-EINVAL;
    uint8_t wire[20];
    if(!nas_user_read_bytes(addr,wire,sizeof(wire)))return (uint64_t)-EFAULT;
    if(wire[0]!=17 || wire[1])return (uint64_t)-EAFNOSUPPORT;
    int32_t index=0;
    memcpy(&index,wire+4,sizeof(index));
    if(index<=0)return (uint64_t)-EINVAL;
    uint16_t protocol=(uint16_t)((unsigned)wire[2]<<8|wire[3]);
    return (uint64_t)(int64_t)nas_packet_socket_bind(
        TASK.fds->entries[fd].slot,(unsigned)index,protocol);
}
static uint64_t sys_packet_name(uint64_t fd,uint64_t addr,uint64_t sizeptr) {
    if(!packet_fd(fd))return (uint64_t)-EBADF;
    uint32_t size;
    if(!nas_user_read_bytes(sizeptr,(uint8_t *)&size,4))return (uint64_t)-EFAULT;
    unsigned index=0;uint16_t proto=0;
    int rc=nas_packet_socket_name(TASK.fds->entries[fd].slot,&index,&proto);
    if(rc)return (uint64_t)(int64_t)rc;
    uint8_t wire[20]={17};
    wire[2]=(uint8_t)(proto>>8);wire[3]=(uint8_t)proto;
    memcpy(wire+4,&index,4);
    if(index) {
        char name[NAS_LWIP_DEVICE_NAME_MAX]={0};
        if(!nas_lwip_guest_ifname(index,name)) {
            struct nas_netdev *nic=nas_netdev_get(name);
            if(nic) {
                uint16_t hw=1;
                memcpy(wire+8,&hw,2);
                wire[11]=6;memcpy(wire+12,nic->mac,6);
                nas_netdev_put(nic);
            }
        }
    }
    const uint32_t actual=sizeof(wire);
    if(size>actual)size=actual;
    if(!nas_user_prepare_write(sizeptr,4) ||
       (size && !nas_user_prepare_write(addr,size)))return (uint64_t)-EFAULT;
    return nas_user_write_bytes(sizeptr,(const uint8_t *)&actual,4) &&
           (!size || nas_user_write_bytes(addr,wire,size)) ? 0:(uint64_t)-EFAULT;
}
static uint64_t sys_packet_getsockopt(uint64_t fd,uint64_t level,
                                      uint64_t opt,uint64_t addr,uint64_t sizeptr) {
    if(!packet_fd(fd))return (uint64_t)-EBADF;
    uint32_t size;
    if(!nas_user_read_bytes(sizeptr,(uint8_t *)&size,4))return (uint64_t)-EFAULT;
    if(size<4)return (uint64_t)-EINVAL;
    unsigned slot=TASK.fds->entries[fd].slot;
    uint32_t result[2]={0};uint32_t actual=4;
    int rc=0;
    if(level==1 && opt==3)result[0]=3; /* SO_TYPE */
    else if(level==1 && opt==4)result[0]=0; /* SO_ERROR */
    else if(level==263 && opt==10) {
        unsigned version=0;
        rc=nas_packet_socket_version(slot,&version,false);
        result[0]=version;
    } else if(level==263 && opt==11) { /* PACKET_HDRLEN input version */
        if(!nas_user_read_bytes(addr,(uint8_t *)&result[0],4))
            return (uint64_t)-EFAULT;
        if(result[0]!=1U)return (uint64_t)-EINVAL;
        result[0]=32U; /* sizeof(tpacket2_hdr), NOT TPACKET2_HDRLEN */
    } else if(level==263 && opt==12) {
        unsigned reserve=0;
        rc=nas_packet_socket_reserve(slot,&reserve,false);
        result[0]=reserve;
    } else if(level==263 && opt==6) { /* PACKET_STATISTICS clear-on-read */
        if(size<8)return (uint64_t)-EINVAL;
        actual=8;
        if(!nas_user_prepare_write(addr,actual) ||
           !nas_user_prepare_write(sizeptr,4))return (uint64_t)-EFAULT;
        struct nas_packet_stats stats;
        rc=nas_packet_socket_stats(slot,&stats);
        result[0]=stats.packets;
        result[1]=stats.drops;
    } else return (uint64_t)-ENOPROTOOPT;
    if(rc)return (uint64_t)(int64_t)rc;
    if(!nas_user_prepare_write(addr,actual) ||
       !nas_user_prepare_write(sizeptr,4))return (uint64_t)-EFAULT;
    return nas_user_write_bytes(addr,(const uint8_t *)result,actual) &&
           nas_user_write_bytes(sizeptr,(const uint8_t *)&actual,4) ?
           0:(uint64_t)-EFAULT;
}
static uint64_t sys_packet_setsockopt(uint64_t fd,uint64_t level,
                                      uint64_t opt,uint64_t addr,uint64_t size) {
    if(!packet_fd(fd))return (uint64_t)-EBADF;
    if(level==1 && opt==27) /* SOL_SOCKET / SO_DETACH_FILTER */
        return (uint64_t)(int64_t)nas_packet_socket_detach_filter(
            TASK.fds->entries[fd].slot);
    if(level!=263)return (uint64_t)-ENOPROTOOPT;
    unsigned slot=TASK.fds->entries[fd].slot;
    if(opt==5) { /* PACKET_RX_RING: real PMM-backed TPACKET_V2 frames */
        struct nas_packet_ring_request request;
        if(size<sizeof(request))return (uint64_t)-EINVAL;
        if(!nas_user_read_bytes(addr,(uint8_t *)&request,sizeof(request)))
            return (uint64_t)-EFAULT;
        return (uint64_t)(int64_t)nas_packet_socket_ring(slot,&request);
    }
    if(opt==10 || opt==12) {
        uint32_t value;
        if(size<4)return (uint64_t)-EINVAL;
        if(!nas_user_read_bytes(addr,(uint8_t *)&value,4))return (uint64_t)-EFAULT;
        unsigned answer=value;
        return (uint64_t)(int64_t)(opt==10 ?
            nas_packet_socket_version(slot,&answer,true) :
            nas_packet_socket_reserve(slot,&answer,true));
    }
    /* No pretend promiscuous NIC mode, ignored kernel-BPF filter or fake
     * VLAN auxdata: return a real failure until lower layers implement it. */
    return (uint64_t)-ENOPROTOOPT;
}
/* sockaddr_in: all supported Linux LP64 architectures use native 16-bit
 * AF_INET followed by network-order port/IPv4 bytes. Do not cast a user
 * pointer to a kernel sockaddr or trust its optional trailing padding. */
static int ipv4_endpoint(uint64_t address,uint64_t size,
                         struct nas_ipv4_endpoint *out) {
    uint8_t bytes[16];
    if(!out || size<sizeof(bytes))return -EINVAL;
    if(!nas_user_read_bytes(address,bytes,sizeof(bytes)))return -EFAULT;
    if(bytes[0]!=2 || bytes[1])return -EAFNOSUPPORT;
    out->port=(uint16_t)((unsigned)bytes[2]<<8|bytes[3]);
    out->address=(uint32_t)bytes[4]<<24|(uint32_t)bytes[5]<<16|
                 (uint32_t)bytes[6]<<8|bytes[7];
    return 0;
}
static void ipv4_sockaddr(struct nas_ipv4_endpoint ep,uint8_t bytes[16]) {
    memset(bytes,0,16);
    bytes[0]=2;
    bytes[2]=(uint8_t)(ep.port>>8);bytes[3]=(uint8_t)ep.port;
    bytes[4]=(uint8_t)(ep.address>>24);bytes[5]=(uint8_t)(ep.address>>16);
    bytes[6]=(uint8_t)(ep.address>>8);bytes[7]=(uint8_t)ep.address;
}
static int lwip_name_preflight(uint64_t address,uint64_t length_ptr,
                               uint32_t *capacity) {
    if(!address || !length_ptr || !capacity)return -EFAULT;
    if(!nas_user_read_bytes(length_ptr,(uint8_t *)capacity,4))return -EFAULT;
    unsigned n=*capacity>16?16U:*capacity;
    if(!nas_user_prepare_write(length_ptr,4) ||
       (n && !nas_user_prepare_write(address,n)))return -EFAULT;
    return 0;
}
/* Native GETNAME has its own result payload, unlike status-only control.
 * The issuing Task's virtual memory is available only in this completion,
 * never in the asynchronous Netconn worker or a foreign Task wait scan. */
uint64_t nas_fs_socket_name_description(unsigned slot,uint64_t address,
                                        uint64_t length_ptr,bool peer) {
    (void)peer; /* begin() captured the caller's local/peer selection */
    if(slot>=NAS_OPEN_FILE_LIMIT || !nas_open_files[slot].refcount ||
       !nas_lwip_socket_is_slot(slot))return (uint64_t)-EBADF;
    struct nas_lwip_bridge_address name={0};
    int rc=nas_lwip_socket_getname_complete(slot,&name);
    if(rc==0)return (uint64_t)-EAGAIN;
    if(rc<0)return (uint64_t)(int64_t)rc;
    if(rc!=1)return (uint64_t)-EIO;
    /* A CLONE_VM peer can unmap the original output while this Task sleeps.
     * Consume the finished native command before revalidating user memory;
     * EFAULT must not strand PORT_CONTROL_DONE on the shared description. */
    uint32_t capacity;
    rc=lwip_name_preflight(address,length_ptr,&capacity);
    if(rc)return (uint64_t)(int64_t)rc;
    uint8_t bytes[16];
    ipv4_sockaddr((struct nas_ipv4_endpoint){name.ipv4,name.port},bytes);
    uint32_t actual=16,n=capacity>16?16:capacity;
    return nas_user_write_bytes(length_ptr,(const uint8_t *)&actual,4) &&
           (!n || nas_user_write_bytes(address,bytes,n))
         ? 0:(uint64_t)-EFAULT;
}
static uint64_t sys_ipv4_bind(uint64_t fd,uint64_t addr,uint64_t len) {
    if(lwip_fd(fd)) {
        struct nas_ipv4_endpoint ep;
        int rc=ipv4_endpoint(addr,len,&ep);
        if(rc)return (uint64_t)(int64_t)rc;
        /* Enforce Linux CAP_NET_BIND_SERVICE on privileged TCP/UDP ports. */
        if(ep.port && ep.port<1024 &&
           !nas_credentials_can_bind_service(&TASK.credentials))
            return (uint64_t)-EACCES;
        return lwip_control_result(nas_lwip_socket_bind(
            TASK.fds->entries[fd].slot,lwip_address(ep)));
    }
    return (uint64_t)-EBADF;
}
static uint64_t sys_ipv4_connect(uint64_t fd,uint64_t addr,uint64_t len) {
    if(lwip_fd(fd)) {
        struct nas_ipv4_endpoint ep;
        int rc=ipv4_endpoint(addr,len,&ep);
        if(rc)return (uint64_t)(int64_t)rc;
        unsigned slot=TASK.fds->entries[fd].slot;
        rc=nas_lwip_socket_connect(slot,lwip_address(ep));
        if(rc)return (uint64_t)(int64_t)(rc==-EAGAIN?-ENOBUFS:rc);
        if(nas_lwip_socket_type(slot)!=NAS_LWIP_BRIDGE_TCP)
            return 0; /* no UDP/RAW remote handshake; SO_ERROR on failure */
        /* SOCK_NONBLOCK observes a pending native connect. The worker,
         * not this user syscall, completes the actual TCP handshake. */
        if(nas_open_files[slot].status_flags&0x800ULL)
            return (uint64_t)-EINPROGRESS;
        return (uint64_t)-EAGAIN;
    }
    return (uint64_t)-EBADF;
}
static uint64_t sys_ipv4_listen(uint64_t fd,uint64_t backlog) {
    if(lwip_fd(fd))return lwip_control_result(nas_lwip_socket_listen(
        TASK.fds->entries[fd].slot,backlog>16U?16U:(unsigned)backlog));
    return (uint64_t)-EBADF;
}

/* A native Task parked in bind/connect/listen pins one OpenFile slot. Its
 * completion never re-decodes a possibly stale integer FD or replays a
 * duplicate network command. The FileOps owner retains the copied native
 * Netconn request and caches exactly one eventual result. */
bool nas_fs_socket_control_ready(unsigned slot) {
    if(slot<NAS_OPEN_FILE_LIMIT && nas_open_files[slot].refcount &&
       nas_lwip_socket_is_slot(slot))
        return nas_lwip_socket_control_ready(slot)!=0;
    return false;
}
uint64_t nas_fs_socket_control_description(unsigned slot) {
    if(slot>=NAS_OPEN_FILE_LIMIT || !nas_open_files[slot].refcount ||
       !nas_lwip_socket_is_slot(slot))return (uint64_t)-EBADF;
    /* Completion state is separate from native errno: a completed Netconn
     * may legitimately report EINPROGRESS or EAGAIN. Only the explicit
     * 'not yet finished' state may re-arm the blocked Task continuation. */
    struct nas_lwip_bridge_result result={0};
    int rc=nas_lwip_socket_port_complete(slot,&result);
    if(rc==0)return (uint64_t)-EAGAIN;
    return (uint64_t)(int64_t)(rc==1 ? result.status:rc);
}
/* Linux sockaddr_un: pathname strings and binary abstract addresses. */
static int unix_address(uint64_t addr,uint64_t length,char out[109]) {
    uint8_t buffer[110];
    if(length<3 || length>sizeof(buffer))return -EINVAL;
    if(!nas_user_read_bytes(addr,buffer,length))return -EFAULT;
    if(buffer[0]!=1 || buffer[1])return -EAFNOSUPPORT;
    if(!buffer[2]) {
        memcpy(out,buffer+2,length-2);
        return (int)(length-2);
    }
    unsigned n=0;
    for(;n<length-2 && buffer[n+2] && n<108;n++)
        out[n]=(char)buffer[n+2];
    out[n]=0;
    return 0;
}
static uint64_t sys_unix_bind(uint64_t fd,uint64_t address,uint64_t size) {
    if(!unix_fd(fd) && !record_fd(fd))return (uint64_t)-EBADF;
    char path[109];
    int rc=unix_address(address,size,path);
    if(rc<0)return (uint64_t)(int64_t)rc;
    unsigned slot=TASK.fds->entries[fd].slot;
    if(rc>0)return (uint64_t)(int64_t)(record_fd(fd) ?
        nas_unix_record_bind_abstract(slot,(const uint8_t *)path,(unsigned)rc) :
        nas_unix_socket_bind_abstract(slot,(const uint8_t *)path,(unsigned)rc));
    struct nas_fs_path_request request;
    rc=nas_fs_kernel_path_begin((uint64_t)-100,path,&request);
    if(rc)return (uint64_t)(int64_t)rc;
    struct nas_vfs_path parent={0};
    char leaf[256];
    rc=nas_fs_lookup_parent_at(request.start.dentry?&request.start:NULL,
                               request.root.dentry?&request.root:NULL,
                               request.pathname,&parent,leaf);
    if(!rc)rc=record_fd(fd) ?
        nas_unix_record_bind(slot,&parent,leaf,
                             0777U & ~(uint32_t)TASK.fs->umask,path) :
        nas_unix_socket_bind(slot,&parent,leaf,
                             0777U & ~(uint32_t)TASK.fs->umask,path);
    if(parent.dentry && nas_vfs_path_put(&parent))
        nas_fail("UNIX bind parent Path ownership corrupted");
    nas_fs_path_end(&request);
    return (uint64_t)(int64_t)rc;
}
static uint64_t sys_unix_listen(uint64_t fd,uint64_t backlog) {
    if(!unix_fd(fd) && !record_fd(fd))return (uint64_t)-EBADF;
    unsigned slot=TASK.fds->entries[fd].slot;
    return (uint64_t)(int64_t)(record_fd(fd) ?
        nas_unix_record_listen(slot,backlog>16U?16U:(unsigned)backlog) :
        nas_unix_socket_listen(slot,backlog>16U?16U:(unsigned)backlog));
}
static uint64_t sys_unix_connect(uint64_t fd,uint64_t address,uint64_t size) {
    if(!unix_fd(fd) && !record_fd(fd))return (uint64_t)-EBADF;
    char path[109];
    int rc=unix_address(address,size,path);
    if(rc<0)return (uint64_t)(int64_t)rc;
    unsigned slot=TASK.fds->entries[fd].slot;
    if(rc>0)return (uint64_t)(int64_t)(record_fd(fd) ?
        nas_unix_record_connect_abstract(slot,(const uint8_t *)path,(unsigned)rc) :
        nas_unix_socket_connect_abstract(slot,(const uint8_t *)path,(unsigned)rc));
    struct nas_fs_path_request request;
    rc=nas_fs_kernel_path_begin((uint64_t)-100,path,&request);
    if(rc)return (uint64_t)(int64_t)rc;
    struct nas_vfs_path found={0};
    rc=nas_fs_lookup_path_at(request.start.dentry?&request.start:NULL,
                             request.root.dentry?&request.root:NULL,
                             request.pathname,true,&found);
    if(!rc)rc=record_fd(fd) ?
        nas_unix_record_connect(slot,&found) :
        nas_unix_socket_connect(slot,&found);
    if(found.dentry && nas_vfs_path_put(&found))
        nas_fail("UNIX connect result Path ownership corrupted");
    nas_fs_path_end(&request);
    return (uint64_t)(int64_t)rc;
}
static uint64_t sys_unix_accept_slot(unsigned listener_slot,uint64_t address,
                                     uint64_t length_ptr,uint64_t flags) {
    if(flags & ~(0x800ULL|0x80000ULL))return (uint64_t)-EINVAL;
    if((address&&!length_ptr)||(!address&&length_ptr))return (uint64_t)-EFAULT;
    uint32_t length=0;
    if(length_ptr && !nas_user_read_bytes(length_ptr,(uint8_t *)&length,4))
        return (uint64_t)-EFAULT;
    /* Validate both output objects before the listener dequeues a pending
     * connection or the process publishes a new FD. Resident != writable:
     * read-only, COW and lazy mapped user pages need their VMA policy. */
    if(length_ptr && (!nas_user_prepare_write(length_ptr,4) ||
                      (length && !nas_user_prepare_write(
                          address,length>2?2:length))))
        return (uint64_t)-EFAULT;
    unsigned nextfd=nas_fd_first_unused(nas_current_task,0);
    if(nextfd==NAS_FD_LIMIT)return (uint64_t)-EMFILE;
    unsigned slot;
    int rc=nas_unix_record_is_slot(listener_slot) ?
        nas_unix_record_accept(listener_slot,&slot) :
        nas_unix_socket_accept(listener_slot,&slot);
    if(rc)return (uint64_t)(int64_t)rc;
    if(!nas_fd_attach_owned(nas_current_task,nextfd,slot,FD_SOCKET,
                            (flags&0x80000ULL)!=0))
        nas_fail("accepted socket ownership transfer violated FD invariant");
    nas_open_files[slot].status_flags|=flags&0x800ULL;
    if(length_ptr) {
        uint32_t actual=2;
        uint8_t family[2]={1,0};
        if((length && !nas_user_write_bytes(address,family,length>2?2:length)) ||
           !nas_user_write_bytes(length_ptr,(const uint8_t *)&actual,4)) {
            /* No ordinary user pointer can halt the kernel. Should the
             * address space change after preflight, unwind the FD slot. */
            nas_fs_close_fd(nextfd);
            return (uint64_t)-EFAULT;
        }
    }
    return nextfd;
}
/* A blocked Task owns the lease, while the bridge owns the native Netconn.
 * Disposal runs for EINTR, task exit and fd unbinding; invalidate the bridge
 * request BEFORE dropping the lease so a late accept cannot resurrect it. */
static void lwip_accept_cancel_wait(unsigned listener_slot,
                                    struct nas_fd_slot_lease lease) {
    (void)nas_lwip_socket_accept_cancel(listener_slot,lease);
    (void)nas_fd_slot_lease_cancel(lease);
}
static void lwip_accept_disarm(void) {
    TASK.wait.accept_lease=(struct nas_fd_slot_lease){0};
    TASK.wait.accept_lease_cancel=NULL;
}
/* One accepted Netconn is published into the EXISTING global OpenFile pool.
 * No network stack-specific FD table, synthetic pipe, or second TCP layer. */
static uint64_t sys_lwip_accept_slot(unsigned listener_slot,uint64_t address,
                                     uint64_t length_ptr,uint64_t flags) {
    if(flags & ~(0x800ULL|0x80000ULL))return (uint64_t)-EINVAL;
    if((address&&!length_ptr)||(!address&&length_ptr))return (uint64_t)-EFAULT;
    uint32_t capacity=0;
    if(length_ptr && !nas_user_read_bytes(length_ptr,(uint8_t *)&capacity,4))
        return (uint64_t)-EFAULT;
    if(length_ptr && (!nas_user_prepare_write(length_ptr,4) ||
                      (capacity && !nas_user_prepare_write(address,
                                                  capacity>16?16:capacity))))
        return (uint64_t)-EFAULT;
    unsigned nextfd=nas_fd_first_unused(nas_current_task,0);
    if(nextfd==NAS_FD_LIMIT)return (uint64_t)-EMFILE;

    struct nas_fd_slot_lease lease=TASK.wait.accept_lease;
    struct nas_lwip_bridge_id accepted={0};
    struct nas_lwip_bridge_address peer={0};
    const bool task_owned=TASK.wait.accept_lease_cancel!=NULL;
    int rc;
    if(!task_owned) {
        /* A nonblocking listener may already own a fully accepted child:
         * poll/select initiated the native worker in the background. This
         * durable ticket belongs to the OpenFile, never to a returning Task.
         * Blocking accept also drains a ticket if F_SETFL changed meanwhile. */
        rc=nas_lwip_socket_accept_prefetched(listener_slot,&lease,
                                               &accepted,&peer);
        if(rc==1)goto publish;
        if(rc==-EAGAIN)return (uint64_t)-EAGAIN;
        if(rc<0)return (uint64_t)(int64_t)rc;
        if(nas_open_files[listener_slot].status_flags&0x800ULL) {
            rc=nas_lwip_socket_accept_prefetch_start(listener_slot);
            return (uint64_t)(int64_t)(rc==0 || rc==-EAGAIN ||
                rc==-EALREADY || rc==-EBUSY ? -EAGAIN:rc);
        }
        rc=nas_fd_slot_lease_begin(&lease,"lwip accept");
        if(rc)return (uint64_t)(int64_t)rc;
        rc=nas_lwip_socket_accept_begin(listener_slot,lease);
        if(rc) {
            (void)nas_fd_slot_lease_cancel(lease);
            return (uint64_t)(int64_t)(rc==-EALREADY || rc==-EBUSY ?
                                       -EAGAIN:rc);
        }
        TASK.wait.description_slot=listener_slot;
        TASK.wait.accept_lease=lease;
        TASK.wait.accept_lease_cancel=lwip_accept_cancel_wait;
        return (uint64_t)-EAGAIN;
    }
    if(TASK.wait.description_slot!=listener_slot ||
       !nas_fd_slot_lease_valid(lease))
        return (uint64_t)-EBADF;

    rc=nas_lwip_socket_accept_complete(listener_slot,lease,&accepted,&peer);
    if(rc==0)return (uint64_t)-EAGAIN; /* the same native command is pending */
    if(rc<0) {
        /* No accepted child was published; the native completion is already
         * consumed. The lease can now be retired without a bridge race. */
        lwip_accept_disarm();
        (void)nas_fd_slot_lease_cancel(lease);
        return (uint64_t)(int64_t)rc;
    }
    if(rc!=1) {
        lwip_accept_disarm();
        (void)nas_fd_slot_lease_cancel(lease);
        return (uint64_t)-EIO;
    }
publish:
    if(!accepted.generation || accepted.slot!=lease.slot) {
        if(accepted.generation)(void)nas_lwip_bridge_release(accepted);
        if(task_owned)lwip_accept_disarm();
        (void)nas_fd_slot_lease_cancel(lease);
        return (uint64_t)-EIO;
    }
    /* Upstream TCP inherits SOF_KEEPALIVE when constructing an accepted
     * child (tcp_in.c: SOF_INHERITED). Mirror that real PCB state on the
     * new OpenFile for Linux getsockopt(), including across dup/fork. */
    bool inherited_keepalive=false;
    rc=nas_lwip_socket_keepalive(listener_slot,false,&inherited_keepalive);
    if(rc) {
        (void)nas_lwip_bridge_release(accepted);
        if(task_owned)lwip_accept_disarm();
        (void)nas_fd_slot_lease_cancel(lease);
        return (uint64_t)(int64_t)rc;
    }
    rc=nas_lwip_socket_port_adopt(accepted,inherited_keepalive);
    if(rc) {
        (void)nas_lwip_bridge_release(accepted);
        if(task_owned)lwip_accept_disarm();
        (void)nas_fd_slot_lease_cancel(lease);
        return (uint64_t)(int64_t)rc;
    }
    /* The native ACCEPT bridge returned the actual peer sockaddr. Retain it
     * with the very same OpenFile being published, so subsequent TCP
     * recvfrom(..., sockaddr*) never needs to call Netconn on a Task. */
    rc=nas_lwip_socket_port_set_peer(lease.slot,peer);
    if(rc) {
        nas_lwip_socket_port_ops()->release(lease.slot);
        if(task_owned)lwip_accept_disarm();
        (void)nas_fd_slot_lease_cancel(lease);
        return (uint64_t)(int64_t)rc;
    }
    rc=nas_fd_slot_lease_commit(lease,nas_current_task,nextfd,FD_SOCKET,
                                2ULL|(flags&0x800ULL),
                                (flags&0x80000ULL)!=0,
                                nas_lwip_socket_port_ops());
    if(rc) {
        /* An FD number may have been claimed by a CLONE_FILES sibling
         * between preflight and publication. Never destroy its entry. */
        nas_lwip_socket_port_ops()->release(lease.slot);
        if(task_owned)lwip_accept_disarm();
        (void)nas_fd_slot_lease_cancel(lease);
        return (uint64_t)(int64_t)rc;
    }
    if(task_owned)lwip_accept_disarm(); /* accepted FD owns it now */
    if(length_ptr) {
        const struct nas_ipv4_endpoint endpoint={peer.ipv4,peer.port};
        uint8_t bytes[16];
        ipv4_sockaddr(endpoint,bytes);
        const uint32_t actual=16;
        uint32_t n=capacity>actual?actual:capacity;
        if((n && !nas_user_write_bytes(address,bytes,n)) ||
           !nas_user_write_bytes(length_ptr,(const uint8_t *)&actual,4)) {
            nas_fs_close_fd(nextfd);
            return (uint64_t)-EFAULT;
        }
    }
    return nextfd;
}
/* A blocking accept pins this exact open description across scheduler
 * sleeps. A sibling may close/dup2 the original integer FD while we wait;
 * completion must still dequeue from the original listener, not the new FD. */
uint64_t nas_fs_socket_accept_description(unsigned listener_slot,
                                           uint64_t address,
                                           uint64_t length_ptr,uint64_t flags) {
    if(listener_slot>=NAS_OPEN_FILE_LIMIT ||
       !nas_open_files[listener_slot].refcount)
        return (uint64_t)-EBADF;
    if(nas_lwip_socket_is_slot(listener_slot))
        return sys_lwip_accept_slot(listener_slot,address,length_ptr,flags);
    if(nas_unix_socket_listening(listener_slot) ||
       nas_unix_record_listening(listener_slot))
        return sys_unix_accept_slot(listener_slot,address,length_ptr,flags);
    return (uint64_t)-EINVAL;
}
static uint64_t sys_socket_accept_fd(uint64_t fd,uint64_t address,
                                     uint64_t length_ptr,uint64_t flags) {
    if(!unix_fd(fd) && !record_fd(fd) && !lwip_fd(fd))return (uint64_t)-EBADF;
    return nas_fs_socket_accept_description(TASK.fds->entries[fd].slot,
                                             address,length_ptr,flags);
}
static uint64_t sys_unix_name(uint64_t fd,uint64_t address,
                              uint64_t length_ptr,bool peer) {
    if(!unix_fd(fd) && !record_fd(fd))return (uint64_t)-EBADF;
    if(!address || !length_ptr)return (uint64_t)-EFAULT;
    uint32_t size;
    if(!nas_user_read_bytes(length_ptr,(uint8_t *)&size,4))
        return (uint64_t)-EFAULT;
    uint8_t output[110]={1,0};
    uint32_t actual=2+(record_fd(fd) ?
        nas_unix_record_name(TASK.fds->entries[fd].slot,peer,output+2) :
        nas_unix_socket_name(TASK.fds->entries[fd].slot,peer,output+2));
    if(size>actual)size=actual;
    if(!nas_user_prepare_write(length_ptr,4) ||
       (size && !nas_user_prepare_write(address,size)))
        return (uint64_t)-EFAULT;
    return nas_user_write_bytes(address,output,size) &&
           nas_user_write_bytes(length_ptr,(const uint8_t *)&actual,4)
         ? 0:(uint64_t)-EFAULT;
}
static uint64_t sys_ipv4_name(uint64_t fd,uint64_t address,
                              uint64_t length_ptr,bool peer) {
    if(lwip_fd(fd)) {
        uint32_t capacity;
        int rc=lwip_name_preflight(address,length_ptr,&capacity);
        if(rc)return (uint64_t)(int64_t)rc;
        rc=nas_lwip_socket_getname_begin(TASK.fds->entries[fd].slot,peer);
        return lwip_control_result(rc);
    }
    return (uint64_t)-EBADF;
}
static uint64_t sys_unix_setsockopt(uint64_t fd,uint64_t level,
                                    uint64_t opt,uint64_t address,uint64_t size) {
    if(!unix_fd(fd) && !record_fd(fd))return (uint64_t)-EBADF;
    if(level!=1 || (opt!=2 && !(record_fd(fd) && opt==16)))return (uint64_t)-ENOPROTOOPT;
    if(size<4)return (uint64_t)-EINVAL;
    uint32_t value;
    if(!nas_user_read_bytes(address,(uint8_t *)&value,4))
        return (uint64_t)-EFAULT;
    unsigned slot=TASK.fds->entries[fd].slot;
    int rc=record_fd(fd) ?
        (opt==16 ? nas_unix_record_passcred(slot,true,value!=0) :
                   nas_unix_record_reuseaddr(slot,true,value!=0)) :
        nas_unix_socket_reuseaddr(slot,true,value!=0);
    return rc<0?(uint64_t)(int64_t)rc:0;
}
static uint64_t sys_unix_getsockopt(uint64_t fd,uint64_t level,
                                    uint64_t opt,uint64_t address,
                                    uint64_t size_ptr) {
    if(!unix_fd(fd) && !record_fd(fd))return (uint64_t)-EBADF;
    if(level!=1)return (uint64_t)-ENOPROTOOPT;
    uint32_t size;
    if(!nas_user_read_bytes(size_ptr,(uint8_t *)&size,4))
        return (uint64_t)-EFAULT;
    if(opt==17) { /* SO_PEERCRED: Linux struct ucred {pid,uid,gid}. */
        uint32_t credentials[3];
        int rc=record_fd(fd) ?
            nas_unix_record_peercred(TASK.fds->entries[fd].slot,credentials) :
            nas_unix_socket_peercred(TASK.fds->entries[fd].slot,credentials);
        if(rc)return (uint64_t)(int64_t)rc;
        if(size<sizeof(credentials))return (uint64_t)-EINVAL;
        size=sizeof(credentials);
        if(!nas_user_prepare_write(address,size) ||
           !nas_user_prepare_write(size_ptr,4))return (uint64_t)-EFAULT;
        return nas_user_write_bytes(address,(const uint8_t *)credentials,size) &&
               nas_user_write_bytes(size_ptr,(const uint8_t *)&size,4)
             ? 0:(uint64_t)-EFAULT;
    }
    if(size<4)return (uint64_t)-EINVAL;
    uint32_t value;
    if(opt==2) { /* SO_REUSEADDR */
        int rc=record_fd(fd) ?
            nas_unix_record_reuseaddr(TASK.fds->entries[fd].slot,false,false) :
            nas_unix_socket_reuseaddr(TASK.fds->entries[fd].slot,false,false);
        if(rc<0)return (uint64_t)(int64_t)rc;
        value=(uint32_t)rc;
    }
    else if(opt==3)value=record_fd(fd) ?
        (uint32_t)nas_unix_record_type(TASK.fds->entries[fd].slot) : 1U;
    else if(opt==16 && record_fd(fd)) {
        int rc=nas_unix_record_passcred(TASK.fds->entries[fd].slot,false,false);
        if(rc<0)return (uint64_t)(int64_t)rc;
        value=(uint32_t)rc;
    }
    else if(opt==4)value=0; /* SO_ERROR: no pending asynchronous error */
    else return (uint64_t)-ENOPROTOOPT;
    size=4;
    if(!nas_user_prepare_write(address,4) ||
       !nas_user_prepare_write(size_ptr,4))return (uint64_t)-EFAULT;
    return nas_user_write_bytes(address,(const uint8_t *)&value,4) &&
           nas_user_write_bytes(size_ptr,(const uint8_t *)&size,4)
         ? 0:(uint64_t)-EFAULT;
}
static uint64_t sys_ipv4_getsockopt(uint64_t fd,uint64_t level,
                                    uint64_t opt,uint64_t address,
                                    uint64_t size_ptr) {
    if(lwip_fd(fd)) {
        uint32_t length;
        if(!size_ptr || !nas_user_read_bytes(size_ptr,(uint8_t *)&length,4))
            return (uint64_t)-EFAULT;
        if(level==1 && opt==25) { /* SO_BINDTODEVICE: physical NIC name */
            int index=nas_lwip_socket_bound_ifindex(
                TASK.fds->entries[fd].slot);
            if(index<0)return (uint64_t)(int64_t)index;
            char name[NAS_LWIP_DEVICE_NAME_MAX]={0};
            uint32_t actual=0;
            if(index) {
                int rc=nas_lwip_guest_ifname((unsigned)index,name);
                if(rc)return (uint64_t)(int64_t)rc;
                actual=(uint32_t)strnlen(name,sizeof(name))+1U;
                if(actual>sizeof(name))return (uint64_t)-EIO;
            }
            if(length<actual)return (uint64_t)-EINVAL;
            if((actual && !nas_user_prepare_write(address,actual)) ||
               !nas_user_prepare_write(size_ptr,4))return (uint64_t)-EFAULT;
            return (!actual || nas_user_write_bytes(
                       address,(const uint8_t *)name,actual)) &&
                   nas_user_write_bytes(size_ptr,
                                        (const uint8_t *)&actual,4) ?
                   0:(uint64_t)-EFAULT;
        }
        if(level==6 && opt==11) { /* Linux TCP_INFO: real PCB snapshot */
            unsigned slot=TASK.fds->entries[fd].slot;
            if(nas_lwip_socket_type(slot)!=NAS_LWIP_BRIDGE_TCP)
                return (uint64_t)-ENOPROTOOPT;
            /* The first 104 bytes are the stable Linux tcp_info ABI from
             * 2.6 onward. A newer user's larger struct is truncated to
             * this supported prefix; smaller optlen is a valid partial
             * request. The user buffer is checked BEFORE worker enqueue. */
            const uint32_t copy=length<104U?length:104U;
            if(!nas_user_prepare_write(size_ptr,4) ||
               (copy && !nas_user_prepare_write(address,copy)))
                return (uint64_t)-EFAULT;
            if(!copy) {
                uint32_t zero=0;
                return nas_user_write_bytes(size_ptr,(uint8_t *)&zero,4) ?
                    0:(uint64_t)-EFAULT;
            }
            return lwip_control_result(nas_lwip_socket_tcp_info_begin(slot));
        }
        if(length<4)return (uint64_t)-EINVAL;
        unsigned slot=TASK.fds->entries[fd].slot;
        int type=nas_lwip_socket_type(slot);
        if(type<0)return (uint64_t)(int64_t)type;
        uint32_t value;
        if(level==0 && (opt==11 || opt==8)) { /* IP_RECVERR/IP_PKTINFO */
            bool enabled=false;
            int rc=opt==8 ? nas_lwip_socket_ip_pktinfo(slot,false,&enabled) :
                             nas_lwip_socket_ip_recverr(slot,false,&enabled);
            if(rc)return (uint64_t)(int64_t)rc;
            value=enabled?1U:0U;
        } else if(level==6 && opt==1) { /* TCP_NODELAY */
            bool enabled=false;
            int rc=nas_lwip_socket_tcp_nodelay(slot,false,&enabled);
            if(rc)return (uint64_t)(int64_t)rc;
            value=enabled?1U:0U;
        } else if(level==1 && opt==9) { /* SO_KEEPALIVE */
            bool enabled=false;
            int rc=nas_lwip_socket_keepalive(slot,false,&enabled);
            if(rc)return (uint64_t)(int64_t)rc;
            value=enabled?1U:0U;
        } else if(level==1) {
            switch(opt) {
            case 3:value=type==NAS_LWIP_BRIDGE_TCP ? 1U:
                         type==NAS_LWIP_BRIDGE_UDP ? 2U:3U;break;
            case 4: {
                int error=nas_lwip_socket_port_take_error(slot);
                value=(uint32_t)(error<0?-error:error);break;
            }
            case 7: /* SO_SNDBUF: actual configured upstream TCP queue */
            case 8: { /* SO_RCVBUF: actual upstream TCP window */
                int capacity=nas_lwip_socket_buffer_capacity(slot,opt==7);
                if(capacity<0)return (uint64_t)(int64_t)capacity;
                value=(uint32_t)capacity;break;
            }
            case 30:value=nas_lwip_socket_is_listening(slot)?1U:0U;break;
            case 38:value=type==NAS_LWIP_BRIDGE_TCP ? 6U:
                          type==NAS_LWIP_BRIDGE_UDP ? 17U:1U;break;
            case 39:value=2U;break;
            default:return (uint64_t)-ENOPROTOOPT;
            }
        } else return (uint64_t)-ENOPROTOOPT;
        uint32_t actual=4;
        if(!nas_user_prepare_write(address,4) ||
           !nas_user_prepare_write(size_ptr,4))return (uint64_t)-EFAULT;
        return nas_user_write_bytes(address,(const uint8_t *)&value,4) &&
               nas_user_write_bytes(size_ptr,(const uint8_t *)&actual,4) ?
               0:(uint64_t)-EFAULT;
    }
    return (uint64_t)-EBADF;
}

/* Linux's original 104-byte TCP_INFO prefix is shared by x86-64, RV64 and
 * AArch64; each field is an explicit fixed-width integer, not a host libc
 * struct with compiler- or ISA-specific padding. Zeros denote fields which
 * this upstream lwIP PCB cannot observe, notably *lifetime* total_retrans:
 * current pcb->nrtx must NOT be mislabeled as cumulative retransmits. */
struct nas_linux_tcp_info {
    uint8_t state,ca_state,retransmits,probes,backoff,options,wscale,app_limited;
    uint32_t rto,ato,snd_mss,rcv_mss,unacked,sacked,lost,retrans,fackets;
    uint32_t last_data_sent,last_ack_sent,last_data_recv,last_ack_recv;
    uint32_t pmtu,rcv_ssthresh,rtt,rttvar,snd_ssthresh,snd_cwnd,advmss;
    uint32_t reordering,rcv_rtt,rcv_space,total_retrans;
};
_Static_assert(sizeof(struct nas_linux_tcp_info)==104,
               "Linux TCP_INFO original wire prefix is 104 bytes");
_Static_assert(offsetof(struct nas_linux_tcp_info,snd_cwnd)==80 &&
               offsetof(struct nas_linux_tcp_info,total_retrans)==100,
               "Linux tcp_info 32-bit wire field offsets on all native ISAs");
uint64_t nas_fs_socket_tcp_info_description(unsigned slot,uint64_t address,
                                             uint64_t length_ptr) {
    if(slot>=NAS_OPEN_FILE_LIMIT || !nas_open_files[slot].refcount ||
       !nas_lwip_socket_is_slot(slot))return (uint64_t)-EBADF;
    struct nas_lwip_bridge_result result={0};
    int rc=nas_lwip_socket_port_complete(slot,&result);
    if(rc==0)return (uint64_t)-EAGAIN;
    if(rc<0)return (uint64_t)(int64_t)rc;
    if(result.status)return (uint64_t)(int64_t)result.status;
    const struct nas_lwip_tcp_metrics *m=&result.tcp_metrics;
    struct nas_linux_tcp_info info={0};
    info.state=(uint8_t)m->state;
    info.retransmits=(uint8_t)m->current_retransmissions;
    info.rto=m->retransmission_timeout_us;
    info.snd_mss=m->send_mss;
    info.unacked=m->unacked_segments;
    info.rtt=m->smoothed_rtt_us;
    info.rttvar=m->rtt_variance_us;
    info.snd_ssthresh=m->send_mss ?
        m->slow_start_threshold/m->send_mss:0;
    info.snd_cwnd=m->send_mss ? m->congestion_window/m->send_mss:0;
    info.advmss=m->send_mss;
    info.rcv_space=m->receive_window;
    uint32_t requested;
    if(!nas_user_read_bytes(length_ptr,(uint8_t *)&requested,4))
        return (uint64_t)-EFAULT;
    uint32_t copied=requested<sizeof(info)?requested:(uint32_t)sizeof(info);
    if(!nas_user_prepare_write(length_ptr,4) ||
       (copied && !nas_user_prepare_write(address,copied)))
        return (uint64_t)-EFAULT;
    return (!copied || nas_user_write_bytes(address,(uint8_t *)&info,copied)) &&
           nas_user_write_bytes(length_ptr,(uint8_t *)&copied,4) ?
           0:(uint64_t)-EFAULT;
}
static uint64_t sys_ipv4_setsockopt(uint64_t fd,uint64_t level,
                                    uint64_t opt,uint64_t address,
                                    uint64_t length) {
    if(lwip_fd(fd)) {
        if(level==1 && opt==25) { /* Linux SO_BINDTODEVICE = 25 */
            if(!address)return (uint64_t)-EFAULT;
            if(!length || length>NAS_LWIP_DEVICE_NAME_MAX)
                return (uint64_t)-EINVAL;
            char name[NAS_LWIP_DEVICE_NAME_MAX]={0};
            if(!nas_user_read_bytes(address,(uint8_t *)name,length))
                return (uint64_t)-EFAULT;
            unsigned namelen=(unsigned)strnlen(name,sizeof(name));
            if(namelen==sizeof(name))return (uint64_t)-ENAMETOOLONG;
            /* An empty name is Linux's request to clear the binding.
             * For a genuinely unbound socket it is already satisfied,
             * including Nping/libnsock's initial empty-device request.
             * Upstream Netconn has no API to clear an existing PCB bind;
             * reject that case instead of claiming a phantom unbind. */
            if(!namelen) {
                int current=nas_lwip_socket_bound_ifindex(
                    TASK.fds->entries[fd].slot);
                if(current<0)return (uint64_t)(int64_t)current;
                return current ? (uint64_t)-EOPNOTSUPP:0;
            }
            int index=nas_lwip_guest_ifindex(name);
            if(index<0)return (uint64_t)(int64_t)index;
            return lwip_control_result(nas_lwip_socket_bind_if(
                TASK.fds->entries[fd].slot,(unsigned)index));
        }
        if((level!=1 || (opt!=2 && opt!=6 && opt!=9)) &&
           (level!=0 || (opt!=11 && opt!=8)) &&
           (level!=6 || opt!=1))return (uint64_t)-ENOPROTOOPT;
        if(length<4 || !address)return (uint64_t)-EINVAL;
        uint32_t value;
        if(!nas_user_read_bytes(address,(uint8_t *)&value,4))
            return (uint64_t)-EFAULT;
        unsigned slot=TASK.fds->entries[fd].slot;
        if(level==0 && opt==8) { /* IP_PKTINFO: real Netbuf destination */
            bool enabled=value!=0;
            return lwip_control_result(nas_lwip_socket_ip_pktinfo(
                slot,true,&enabled));
        }
        if(level==0) { /* IP_RECVERR: per-OpenFile opt-in, no fake errqueue */
            bool enabled=value!=0;
            return (uint64_t)(int64_t)nas_lwip_socket_ip_recverr(
                slot,true,&enabled);
        }
        if(level==6) { /* TCP_NODELAY: real PCB Nagle flag */
            bool enabled=value!=0;
            int rc=nas_lwip_socket_tcp_nodelay(slot,true,&enabled);
            /* Async nonblocking CONNECT already owns the native command.
             * A separately held deferred option must not park on its
             * consumable connect completion or claim a phantom EBUSY. */
            return rc==1 ? 0 : lwip_control_result(rc);
        }
        if(opt==9) { /* SO_KEEPALIVE: real TCP probe-enable PCB flag */
            bool enabled=value!=0;
            return lwip_control_result(nas_lwip_socket_keepalive(
                slot,true,&enabled));
        }
        if(opt==6) {
            if(nas_lwip_socket_type(slot)==NAS_LWIP_BRIDGE_TCP)
                return (uint64_t)-EOPNOTSUPP;
            return lwip_control_result(nas_lwip_socket_setbroadcast(
                slot,value!=0));
        }
        return lwip_control_result(nas_lwip_socket_setreuseaddr(slot,value!=0));
    }
    return (uint64_t)-EBADF;
}
/* The three Linux LP64 ISAs share the 56-byte msghdr/iovec wire layout.
 * Ancillary SCM_RIGHTS preserves open-description identity across processes,
 * including FD flags and pipe/PTY lifetime. Unknown cmsgs are rejected. */
struct nas_msghdr {
    uint64_t name;
    uint32_t namelen,pad;
    uint64_t iov,iovlen,control,controllen;
    uint32_t flags,pad2;
};
struct nas_iovec { uint64_t base,length; };
_Static_assert(sizeof(struct nas_msghdr)==56,"native Linux msghdr ABI");
/* AF_NETLINK exposes kernel-owned ROUTE and SOCK_DIAG query Files, not a
 * second TCP/IP stack. This syscall adapter is the sole owner of usercopy,
 * iovec import, and Linux sockaddr_nl/msghdr layout on all three LP64 ISAs. */
static uint64_t sys_netlink_bind(uint64_t fd,uint64_t address,uint64_t length) {
    if(!netlink_fd(fd))return (uint64_t)-EBADF;
    if(length<NAS_NETLINK_SOCKADDR_SIZE)return (uint64_t)-EINVAL;
    uint8_t local[NAS_NETLINK_SOCKADDR_SIZE];
    if(!nas_user_read_bytes(address,local,sizeof(local)))
        return (uint64_t)-EFAULT;
    return (uint64_t)(int64_t)nas_netlink_core_bind(
        TASK.fds->entries[fd].slot,local,sizeof(local));
}
static uint64_t sys_netlink_name(uint64_t fd,uint64_t address,
                                  uint64_t length_ptr) {
    if(!netlink_fd(fd))return (uint64_t)-EBADF;
    if(!address || !length_ptr)return (uint64_t)-EFAULT;
    uint32_t capacity=0;
    if(!nas_user_read_bytes(length_ptr,(uint8_t *)&capacity,sizeof(capacity)))
        return (uint64_t)-EFAULT;
    uint8_t name[NAS_NETLINK_SOCKADDR_SIZE];
    int rc=nas_netlink_core_getsockname(TASK.fds->entries[fd].slot,name);
    if(rc)return (uint64_t)(int64_t)rc;
    uint32_t actual=sizeof(name),n=capacity<actual?capacity:actual;
    if(!nas_user_prepare_write(length_ptr,4) ||
       (n && !nas_user_prepare_write(address,n)))return (uint64_t)-EFAULT;
    return nas_user_write_bytes(length_ptr,(const uint8_t *)&actual,4) &&
           (!n || nas_user_write_bytes(address,name,n)) ?
           0:(uint64_t)-EFAULT;
}
static uint64_t sys_netlink_sendto(uint64_t fd,uint64_t user_data,
                                   uint64_t length,uint64_t flags,
                                   uint64_t user_name,uint64_t name_length) {
    if(!netlink_fd(fd))return (uint64_t)-EBADF;
    if(flags&~0x40ULL)return (uint64_t)-EOPNOTSUPP; /* MSG_DONTWAIT */
    if(length>NAS_NETLINK_MAX_DATAGRAM)return (uint64_t)-EMSGSIZE;
    if(user_name && name_length<NAS_NETLINK_SOCKADDR_SIZE)
        return (uint64_t)-EINVAL;
    if(!user_name && name_length)return (uint64_t)-EINVAL;
    uint8_t packet[NAS_NETLINK_MAX_DATAGRAM];
    uint8_t name[NAS_NETLINK_SOCKADDR_SIZE];
    if(length && !nas_user_read_bytes(user_data,packet,length))
        return (uint64_t)-EFAULT;
    if(user_name && !nas_user_read_bytes(user_name,name,sizeof(name)))
        return (uint64_t)-EFAULT;
    return (uint64_t)nas_netlink_core_sendto(TASK.fds->entries[fd].slot,
        packet,(unsigned)length,user_name?name:NULL,
        user_name?sizeof(name):0);
}
static uint64_t sys_netlink_sendmsg(uint64_t fd,uint64_t user_message,
                                    uint64_t flags) {
    if(!netlink_fd(fd))return (uint64_t)-EBADF;
    if(flags&~0x40ULL)return (uint64_t)-EOPNOTSUPP; /* MSG_DONTWAIT */
    struct nas_msghdr msg;
    if(!nas_user_read_bytes(user_message,(uint8_t *)&msg,sizeof(msg)))
        return (uint64_t)-EFAULT;
    if(msg.iovlen>32)return (uint64_t)-EMSGSIZE;
    if(msg.controllen || msg.control)return (uint64_t)-EOPNOTSUPP;
    if((!msg.name && msg.namelen) ||
       (msg.name && msg.namelen<NAS_NETLINK_SOCKADDR_SIZE))
        return (uint64_t)-EINVAL;
    /* Datagrams use the same File-owned LP64 vector validation and gather
     * as writev: no separate netlink-only copy loop or overflow policy. */
    unsigned slot=TASK.fds->entries[fd].slot;
    struct nas_fs_io_vectors vectors={0};
    int rc=nas_fs_io_vectors_import_datagram(slot,msg.iov,msg.iovlen,true,&vectors);
    if(rc)return (uint64_t)(int64_t)rc;
    if(vectors.total>NAS_NETLINK_MAX_DATAGRAM) {
        nas_fs_io_vectors_release(&vectors);
        return (uint64_t)-EMSGSIZE;
    }
    uint8_t packet[NAS_NETLINK_MAX_DATAGRAM],name[NAS_NETLINK_SOCKADDR_SIZE];
    bool copied=nas_fs_io_vectors_copyin(&vectors,packet,vectors.total);
    unsigned length=(unsigned)vectors.total;
    nas_fs_io_vectors_release(&vectors);
    if(!copied)return (uint64_t)-EFAULT;
    if(msg.name && !nas_user_read_bytes(msg.name,name,sizeof(name)))
        return (uint64_t)-EFAULT;
    return (uint64_t)nas_netlink_core_sendto(slot,packet,length,
          msg.name?name:NULL,msg.name?sizeof(name):0);
}
/* The same immutable, kernel-owned import serves synchronous socket syscalls
 * and a Task continuation after an asynchronous Netlink event. Foreign user
 * iovecs must never be re-read by the scheduler or via a recycled integer FD. */
struct nas_netlink_rx_snapshot {
    unsigned slot,capacity,flags;
    bool message,nonblocking;
    uint64_t user_ptr,user_source,user_source_length;
    struct nas_msghdr msg;
    struct nas_fs_io_vectors vectors; /* single kernel-owned import */
    uint32_t source_capacity;
};
/* AF_NETLINK protocol-specific SO_PASSCRED: only real providers may
 * expose kernel-origin SCM_CREDENTIALS, never synthetic userspace identity. */
static int netlink_passcred_get(unsigned slot,bool *enabled) {
    int proto=nas_netlink_core_protocol(slot);
    if(proto==15)return nas_netlink_kobject_get_passcred(slot,enabled);
    if(proto==16)return nas_netlink_generic_get_passcred(slot,enabled);
    if(proto==0)return nas_netlink_route_get_passcred(slot,enabled);
    return -ENOPROTOOPT;
}
static int netlink_passcred_set(unsigned slot,bool enabled) {
    int proto=nas_netlink_core_protocol(slot);
    if(proto==15)return nas_netlink_kobject_set_passcred(slot,enabled);
    if(proto==16)return nas_netlink_generic_set_passcred(slot,enabled);
    if(proto==0)return nas_netlink_route_set_passcred(slot,enabled);
    return -ENOPROTOOPT;
}
static uint64_t netlink_rx_import(struct nas_netlink_rx_snapshot *p,
                                  enum nas_syscall_op op,const uint64_t *args) {
    uint64_t fd=args[1],flags=args[op==NAS_SC_recvmsg?3:4];
    if(!netlink_fd(fd))return (uint64_t)-EBADF;
    if(flags&~(0x2ULL|0x20ULL|0x40ULL))return (uint64_t)-EOPNOTSUPP;
    memset(p,0,sizeof(*p));
    p->slot=TASK.fds->entries[fd].slot;
    p->flags=(unsigned)flags;
    p->nonblocking=(flags&0x40ULL)!=0 ||
         (nas_open_files[p->slot].status_flags&0x800ULL)!=0;
    p->message=op==NAS_SC_recvmsg;
    p->user_ptr=args[2];
    if(p->message) {
        if(!nas_user_read_bytes(p->user_ptr,(uint8_t *)&p->msg,
                                sizeof(p->msg)) ||
           !nas_user_prepare_write(p->user_ptr,sizeof(p->msg)))
            return (uint64_t)-EFAULT;
        if(p->msg.iovlen>32)return (uint64_t)-EMSGSIZE;
        /* One copied, immutable vector survives a Task park; a later
         * scheduler resume must never reload foreign userspace iovecs. */
        int rc=nas_fs_io_vectors_import_datagram(p->slot,p->msg.iov,
                                                 p->msg.iovlen,false,&p->vectors);
        if(rc)return (uint64_t)(int64_t)rc;
        p->capacity=p->vectors.total>NAS_NETLINK_MAX_DATAGRAM ?
                    NAS_NETLINK_MAX_DATAGRAM:(unsigned)p->vectors.total;
        if(nas_fs_io_vectors_accessible_prefix(&p->vectors,p->capacity,
                                                false)!=p->capacity) {
            nas_fs_io_vectors_release(&p->vectors);
            return (uint64_t)-EFAULT;
        }
        const uint32_t name_room=p->msg.namelen>NAS_NETLINK_SOCKADDR_SIZE ?
                              NAS_NETLINK_SOCKADDR_SIZE:p->msg.namelen;
        if(p->msg.name && name_room &&
           !nas_user_prepare_write(p->msg.name,name_room)) {
            nas_fs_io_vectors_release(&p->vectors);
            return (uint64_t)-EFAULT;
        }
        /* Preflight genuine kernel Netlink ancillary credentials before
         * dequeuing the record. KOBJECT and GENERIC have real providers. */
        int proto=nas_netlink_core_protocol(p->slot);
        if((proto==0 || proto==15 || proto==16) &&
           p->msg.control && p->msg.controllen>=32U) {
            bool subscribed=false;
            int credential_rc=netlink_passcred_get(p->slot,&subscribed);
            if(credential_rc || (subscribed &&
               !nas_user_prepare_write(p->msg.control,32U))) {
                nas_fs_io_vectors_release(&p->vectors);
                return (uint64_t)(int64_t)(credential_rc ?
                                           credential_rc:-EFAULT);
            }
        }
    } else {
        /* musl getifaddrs() calls recvfrom(..., MSG_DONTWAIT) with no
         * sockaddr. Preserve optional sockaddr/len preflight in full. */
        p->capacity=args[3]>NAS_NETLINK_MAX_DATAGRAM ?
                    NAS_NETLINK_MAX_DATAGRAM:(unsigned)args[3];
        p->user_source=args[5];p->user_source_length=args[6];
        if(p->user_source && !p->user_source_length)
            return (uint64_t)-EFAULT;
        if(p->user_source) {
            if(!nas_user_read_bytes(p->user_source_length,
                                    (uint8_t *)&p->source_capacity,4))
                return (uint64_t)-EFAULT;
            unsigned n=p->source_capacity>NAS_NETLINK_SOCKADDR_SIZE ?
                       NAS_NETLINK_SOCKADDR_SIZE:p->source_capacity;
            if(!nas_user_prepare_write(p->user_source_length,4) ||
               (n && !nas_user_prepare_write(p->user_source,n)))
                return (uint64_t)-EFAULT;
        }
        if(p->capacity && !nas_user_prepare_write(p->user_ptr,p->capacity))
            return (uint64_t)-EFAULT;
    }
    return 0;
}
static uint64_t netlink_rx_execute(const struct nas_netlink_rx_snapshot *p) {
    uint8_t packet[NAS_NETLINK_MAX_DATAGRAM];
    uint8_t source[NAS_NETLINK_SOCKADDR_SIZE];
    uint32_t source_length=0,received_flags=0;
    int64_t got=nas_netlink_core_recvmsg(p->slot,packet,p->capacity,p->flags,
                       source,&source_length,&received_flags);
    if(got<0)return (uint64_t)got;
    unsigned copied=(uint64_t)got<p->capacity?(unsigned)got:p->capacity;
    if(p->message) {
        uint64_t transferred=0;
        if(!nas_fs_io_vectors_copyout(&p->vectors,packet,copied,
                                       &transferred))
            return (uint64_t)-EFAULT;
        struct nas_msghdr msg=p->msg;
        if(msg.name) {
            uint32_t n=msg.namelen<source_length?msg.namelen:source_length;
            if(n>NAS_NETLINK_SOCKADDR_SIZE)n=NAS_NETLINK_SOCKADDR_SIZE;
            if(n && !nas_user_write_bytes(msg.name,source,n))
                return (uint64_t)-EFAULT;
            msg.namelen=source_length;
        } else msg.namelen=0;
        msg.controllen=0;msg.flags=received_flags;
        /* Kernel-origin NETLINK_KOBJECT_UEVENT datagrams are authenticated
         * by sockaddr_nl pid=0/group=1. Only those genuine records carry
         * ucred(pid=0,uid=0,gid=0); no userspace NETLINK_ROUTE record may
         * acquire kernel credentials by opting into a socket option. */
        int rx_protocol=nas_netlink_core_protocol(p->slot);
        if((rx_protocol==0 || rx_protocol==16) &&
           source_length>=NAS_NETLINK_SOCKADDR_SIZE) {
            /* Only the actual kernel nlctrl provider generates GENERIC
             * reply records: authenticated source port/group must be zero. */
            bool subscribed=false;
            int rc=netlink_passcred_get(p->slot,&subscribed);
            if(rc)return (uint64_t)(int64_t)rc;
            uint32_t source_pid=UINT32_MAX,source_group=UINT32_MAX;
            memcpy(&source_pid,source+4,4);
            memcpy(&source_group,source+8,4);
            if(subscribed && source_pid==0 &&
               (rx_protocol==0 || source_group==0)) {
                if(p->msg.control && p->msg.controllen>=32U) {
                    uint8_t cmsg[32]={0};
                    const uint64_t cmsg_len=28ULL;
                    const uint32_t level=1U,kind=2U;
                    memcpy(cmsg,&cmsg_len,8);
                    memcpy(cmsg+8,&level,4);
                    memcpy(cmsg+12,&kind,4);
                    if(!nas_user_write_bytes(p->msg.control,cmsg,sizeof(cmsg)))
                        return (uint64_t)-EFAULT;
                    msg.controllen=sizeof(cmsg);
                } else msg.flags|=0x8U;
            }
        }
        if(nas_netlink_core_protocol(p->slot)==15 &&
           source_length>=NAS_NETLINK_SOCKADDR_SIZE) {
            bool subscribed=false;
            int cred_rc=nas_netlink_kobject_get_passcred(p->slot,
                                                         &subscribed);
            if(cred_rc)return (uint64_t)(int64_t)cred_rc;
            uint32_t origin_pid=UINT32_MAX,origin_group=0;
            memcpy(&origin_pid,source+4,4);
            memcpy(&origin_group,source+8,4);
            uint32_t real_sender[3]={0},record_group=0;
            cred_rc=nas_netlink_kobject_last_sender(p->slot,
                                                     real_sender,&record_group);
            if(cred_rc)return (uint64_t)(int64_t)cred_rc;
            /* Group 1: a kernel event, authenticated pid=0 uid=0 gid=0.
             * Group 2: genuine root udev sender from the kernel-owned
             * record's captured process credentials. These classes
             * never borrow credentials from untrusted message contents. */
            bool origin_valid=(record_group==1U && !origin_pid &&
                               !real_sender[0] && !real_sender[1] &&
                               !real_sender[2]) ||
                              ((record_group==0U || record_group==2U) &&
                               origin_pid!=0U && real_sender[0]!=0U &&
                               real_sender[1]==0U);
            /* For userspace netlink, origin_pid is a bound socket PORT,
             * not the thread group ID. eudevd's worker checks the exact
             * trusted manager port, while SCM_CREDENTIALS contains the
             * separately captured actual sender Task PID/UID/GID. */
            if(subscribed && origin_valid && origin_group==record_group) {
                if(p->msg.control && p->msg.controllen>=32U) {
                    uint8_t cmsg[32]={0};
                    const uint64_t cmsg_len=28ULL;
                    const uint32_t level=1U,kind=2U; /* SOL_SOCKET/SCM_CREDENTIALS */
                    memcpy(cmsg,&cmsg_len,8);
                    memcpy(cmsg+8,&level,4);
                    memcpy(cmsg+12,&kind,4);
                    memcpy(cmsg+16,real_sender,sizeof(real_sender));
                    if(!nas_user_write_bytes(p->msg.control,cmsg,sizeof(cmsg)))
                        return (uint64_t)-EFAULT;
                    msg.controllen=sizeof(cmsg);
                } else msg.flags|=0x8U; /* MSG_CTRUNC */
            }
        }
        return nas_user_write_bytes(p->user_ptr,(const uint8_t *)&msg,
                                    sizeof(msg)) ? (uint64_t)got:(uint64_t)-EFAULT;
    }
    if(copied && !nas_user_write_bytes(p->user_ptr,packet,copied))
        return (uint64_t)-EFAULT;
    if(p->user_source) {
        unsigned n=p->source_capacity<source_length ?
                   p->source_capacity:source_length;
        if((n && !nas_user_write_bytes(p->user_source,source,n)) ||
           !nas_user_write_bytes(p->user_source_length,
                                 (const uint8_t *)&source_length,4))
            return (uint64_t)-EFAULT;
    }
    return (uint64_t)got;
}
static uint64_t sys_netlink_recvmsg(uint64_t fd,uint64_t user_message,
                                    uint64_t flags) {
    uint64_t args[]={0,fd,user_message,flags,0,0,0};
    struct nas_netlink_rx_snapshot current;
    uint64_t rc=netlink_rx_import(&current,NAS_SC_recvmsg,args);
    if((int64_t)rc<0)return rc;
    rc=netlink_rx_execute(&current);
    nas_fs_io_vectors_release(&current.vectors);
    return rc;
}
static uint64_t sys_netlink_recvfrom(uint64_t fd,uint64_t user_buffer,
                                     uint64_t length,uint64_t flags,
                                     uint64_t user_source,
                                     uint64_t user_source_length) {
    uint64_t args[]={0,fd,user_buffer,length,flags,user_source,
                     user_source_length};
    struct nas_netlink_rx_snapshot current;
    uint64_t rc=netlink_rx_import(&current,NAS_SC_recvfrom,args);
    if((int64_t)rc<0)return rc;
    rc=netlink_rx_execute(&current);
    nas_fs_io_vectors_release(&current.vectors);
    return rc;
}
void nas_fs_netlink_receive_start(enum nas_syscall_op op,const uint64_t *args,
                                  struct nas_netlink_receive_attempt *out) {
    *out=(struct nas_netlink_receive_attempt){0};
    if((op!=NAS_SC_recvmsg && op!=NAS_SC_recvfrom) || !netlink_fd(args[1]))
        return;
    out->applicable=true;
    struct nas_netlink_rx_snapshot current;
    uint64_t rc=netlink_rx_import(&current,op,args);
    if((int64_t)rc<0){out->result=rc;return;}
    out->slot=current.slot;
    if(!nas_fd_hold_description(current.slot)) {
        nas_fs_io_vectors_release(&current.vectors);
        out->result=(uint64_t)-EBADF;return;
    }
    rc=netlink_rx_execute(&current);
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    /* Report actual recv-before-park semantics for original Void iproute2.
     * No replay, synthetic reply, errno rewriting or changed acceptance. */
    static unsigned void_route_recv_trace;
    if(nas_netlink_core_protocol(current.slot)==0 &&
       void_route_recv_trace++<96U) {
        nas_print("[VOID ROUTE RECV] pid=");
        nas_dec(TASK.pid);
        nas_print(" slot=");nas_dec(current.slot);
        nas_print(" errno_or_bytes=");
        if((int64_t)rc<0) {
            nas_print("-");nas_dec((uint64_t)(-(int64_t)rc));
        } else nas_dec(rc);
        nas_print(" blocking=");nas_dec(!current.nonblocking);
        nas_print("\n");
    }
#endif
    if((int64_t)rc==-EAGAIN && !current.nonblocking) {
        struct nas_netlink_rx_snapshot *owned=nas_heap_alloc(sizeof(*owned));
        if(owned) {
            *owned=current;
            out->pending=owned;
            return; /* Task will release both snapshot and OpenFile pin. */
        }
        rc=(uint64_t)-ENOMEM;
    }
    nas_fs_io_vectors_release(&current.vectors);
    nas_fs_drop_kernel_description(current.slot);
    out->result=rc;
}
uint64_t nas_fs_netlink_receive_resume(void *pending) {
    return pending ? netlink_rx_execute((const struct nas_netlink_rx_snapshot *)pending):
                     (uint64_t)-EINVAL;
}
void nas_fs_netlink_receive_release(void *pending) {
    if(!pending)return;
    struct nas_netlink_rx_snapshot *snapshot=pending;
    nas_fs_io_vectors_release(&snapshot->vectors);
    (void)nas_heap_free(snapshot);
}
static uint64_t sys_netlink_getsockopt(uint64_t fd,uint64_t level,
                                       uint64_t option,uint64_t value,
                                       uint64_t length_ptr) {
    if(!netlink_fd(fd))return (uint64_t)-EBADF;
    if(level!=1)return (uint64_t)-ENOPROTOOPT; /* SOL_SOCKET */
    uint32_t answer;
    switch(option) {
    case 3:answer=3;break;  /* SO_TYPE: SOCK_RAW */
    case 4:answer=0;break;  /* SO_ERROR: synchronous native Netlink */
    case 7: { /* SO_SNDBUF: actual per-socket outbound admission quota */
        int rc=nas_netlink_core_get_sndbuf(TASK.fds->entries[fd].slot,&answer);
        if(rc)return (uint64_t)(int64_t)rc;
        break;
    }
    case 8: { /* SO_RCVBUF: actual bounded NETLINK reply ring quota */
        int rc=nas_netlink_core_get_rcvbuf(TASK.fds->entries[fd].slot,&answer);
        if(rc)return (uint64_t)(int64_t)rc;
        break;
    }
    case 38: { /* SO_PROTOCOL: actual owner protocol namespace */
        int protocol=nas_netlink_core_protocol(TASK.fds->entries[fd].slot);
        if(protocol<0)return (uint64_t)(int64_t)protocol;
        answer=(uint32_t)protocol;
        break;
    }
    case 39:answer=16;break;/* SO_DOMAIN: AF_NETLINK */
    case 16: { /* SO_PASSCRED: credential ancillary-data subscription */
        bool enabled=false;
        int rc=netlink_passcred_get(TASK.fds->entries[fd].slot,&enabled);
        if(rc)return (uint64_t)(int64_t)rc;
        answer=enabled?1U:0U;
        break;
    }
    default:return (uint64_t)-ENOPROTOOPT;
    }
    uint32_t length;
    if(!nas_user_read_bytes(length_ptr,(uint8_t *)&length,4))
        return (uint64_t)-EFAULT;
    if(length<4)return (uint64_t)-EINVAL;
    const uint32_t actual=4;
    if(!nas_user_prepare_write(value,4) ||
       !nas_user_prepare_write(length_ptr,4))return (uint64_t)-EFAULT;
    return nas_user_write_bytes(value,(const uint8_t *)&answer,4) &&
           nas_user_write_bytes(length_ptr,(const uint8_t *)&actual,4) ?
           0:(uint64_t)-EFAULT;
}
/* Linux LP64 sock_fprog: 16-bit count at offset 0, 64-bit pointer
 * at offset 8. All supported native architectures use this layout.
 * Import once into an owned heap snapshot; provider rejects unsafe code
 * without replacing the prior filter. */
static int import_kobject_filter(unsigned slot,uint64_t value,uint64_t length) {
    struct {uint16_t count; uint8_t padding[6]; uint64_t program;} opt;
    _Static_assert(sizeof(opt)==16 && offsetof(__typeof__(opt),program)==8,
                   "native sock_fprog ABI");
    if(length!=sizeof(opt))return -EINVAL;
    if(!value || !nas_user_read_bytes(value,(uint8_t *)&opt,sizeof(opt)))
        return -EFAULT;
    if(!opt.count || opt.count>NAS_KOBJECT_FILTER_LIMIT)return -EINVAL;
    if(!opt.program)return -EFAULT;
    size_t bytes=(size_t)opt.count*sizeof(struct nas_kobject_filter_insn);
    struct nas_kobject_filter_insn *copy=nas_heap_alloc(bytes);
    if(!copy)return -ENOMEM;
    int rc=nas_user_read_bytes(opt.program,(uint8_t *)copy,bytes)?
        nas_netlink_kobject_attach_filter(slot,copy,opt.count):-EFAULT;
    if(rc)(void)nas_heap_free(copy);
    return rc;
}
static uint64_t sys_netlink_setsockopt(uint64_t fd,uint64_t level,
                                      uint64_t option,uint64_t value,
                                      uint64_t length) {
    if(!netlink_fd(fd))return (uint64_t)-EBADF;
    const unsigned slot=TASK.fds->entries[fd].slot;
    if(level==1U && (option==26U || option==27U)) {
        if(nas_netlink_core_protocol(slot)!=15)return (uint64_t)-ENOPROTOOPT;
        if(option==26U)
            return (uint64_t)(int64_t)import_kobject_filter(slot,value,length);
        /* SO_DETACH_FILTER uses the normal SOL_SOCKET int optval
         * validation even though its value is not used. */
        uint8_t ignored[4];
        if(length<sizeof(ignored))return (uint64_t)-EINVAL;
        if(!value || !nas_user_read_bytes(value,ignored,sizeof(ignored)))
            return (uint64_t)-EFAULT;
        return (uint64_t)(int64_t)nas_netlink_kobject_detach_filter(slot);
    }
    /* NETLINK_ADD_MEMBERSHIP=1 at SOL_NETLINK=270 is distinct
     * from SOL_SOCKET. The nlctrl group has real per-socket membership. */
    bool membership=level==270U && option==1U;
    if(!membership && (level!=1 || (option!=7 && option!=8 && option!=16)))
        return (uint64_t)-ENOPROTOOPT;
    if(length<4)return (uint64_t)-EINVAL;
    if(!value)return (uint64_t)-EFAULT;
    int32_t requested;
    if(!nas_user_read_bytes(value,(uint8_t *)&requested,4))
        return (uint64_t)-EFAULT;
    if(requested<0)return (uint64_t)-EINVAL;
    if(membership) {
        int proto=nas_netlink_core_protocol(slot);
        if(proto==16)return (uint64_t)(int64_t)nas_netlink_generic_add_membership(
            slot,(uint32_t)requested);
        if(proto==0)return (uint64_t)(int64_t)nas_netlink_route_add_membership(
            slot,(uint32_t)requested);
        return (uint64_t)-ENOPROTOOPT;
    }
    int rc=option==7 ? nas_netlink_core_set_sndbuf(slot,(uint32_t)requested) :
           option==8 ? nas_netlink_core_set_rcvbuf(slot,(uint32_t)requested) :
                       netlink_passcred_set(slot,requested!=0);
    return (uint64_t)(int64_t)rc;
}
/* Linux LP64 cmsghdr (16 bytes) + struct in_pktinfo (12 bytes).
 * IP addresses are byte strings in network order, unlike the native
 * interface index and cmsg fields. CMSG_SPACE(12)=32, CMSG_LEN(12)=28. */
static void ipv4_pktinfo_cmsg(uint8_t out[32],
                              struct nas_lwip_bridge_pktinfo info) {
    memset(out,0,32);
    const uint64_t cmsg_len=28;
    const uint32_t level=0,type=8;
    memcpy(out,&cmsg_len,8);
    memcpy(out+8,&level,4);memcpy(out+12,&type,4);
    memcpy(out+16,&info.ifindex,4);
    const uint32_t ip[2]={info.spec_dst,info.destination};
    for(unsigned i=0;i<2;i++)for(unsigned b=0;b<4;b++)
        out[20+4*i+b]=(uint8_t)(ip[i]>>(24-8*b));
}
static int ipv4_pktinfo_import(const struct nas_msghdr *msg,
                               struct nas_lwip_bridge_pktinfo *info) {
    if(!msg->controllen)return 0;
    if(!msg->control)return -EFAULT;
    if(msg->controllen<28 || msg->controllen>32)return -EOPNOTSUPP;
    uint8_t bytes[32]={0};
    if(!nas_user_read_bytes(msg->control,bytes,msg->controllen))return -EFAULT;
    uint64_t cmsg_len;
    uint32_t level,type;
    memcpy(&cmsg_len,bytes,8);memcpy(&level,bytes+8,4);
    memcpy(&type,bytes+12,4);
    if(cmsg_len!=28 || level!=0 || type!=8)return -EOPNOTSUPP;
    /* Trailing CMSG_ALIGN padding is unspecified userspace memory. Its
     * contents have no protocol meaning and are not a second header. */
    memcpy(&info->ifindex,bytes+16,4);
    info->spec_dst=0;info->destination=0;
    for(unsigned b=0;b<4;b++) {
        info->spec_dst=info->spec_dst<<8|bytes[20+b];
        info->destination=info->destination<<8|bytes[24+b];
    }
    return 1;
}
int nas_fs_socket_tcp_sendmsg_iov(uint64_t fd,uint64_t address,
                                 uint64_t flags,uint64_t *iov,
                                 uint64_t *count) {
    if(!lwip_fd(fd) || nas_lwip_socket_type(TASK.fds->entries[fd].slot)!=
       NAS_LWIP_BRIDGE_TCP)return 0;
    if(!iov || !count)return -EINVAL;
    struct nas_msghdr msg;
    if(!nas_user_read_bytes(address,(uint8_t *)&msg,sizeof(msg)))return -EFAULT;
    if(flags & ~0x4000ULL)return -EOPNOTSUPP; /* only MSG_NOSIGNAL */
    if(msg.name)return -EISCONN;
    if(msg.controllen)return -EOPNOTSUPP;
    /* writev's shared importer validates every iovec before data transfer
     * and pins the copied vector across Task parking and FD reuse. */
    *iov=msg.iov;
    *count=msg.iovlen;
    return 1;
}
/* Linux MSG_DONTWAIT is per-call: do not change a dup/fork-shared
 * open description's O_NONBLOCK state. Pipe-backed AF_UNIX streams use
 * -EOPNOTSUPP solely as their internal "would block" sentinel when the
 * File is blocking. Translate that sentinel only while the corresponding
 * direction is genuinely not ready; preserve all real provider errors. */
static uint64_t unix_msg_dontwait_result(uint64_t result,uint64_t flags,
                                         unsigned slot,bool receiving) {
    if((flags&0x40ULL) && (int64_t)result==-EOPNOTSUPP &&
       !(receiving ? nas_pipe_read_ready(slot) :
                     nas_pipe_write_ready(slot)))
        return (uint64_t)-EAGAIN;
    return result;
}
static uint64_t sys_unix_sendmsg(uint64_t fd,uint64_t address,uint64_t flags) {
    if(!unix_fd(fd))return (uint64_t)-EBADF;
    if(flags & ~(0x4000ULL|0x40ULL))return (uint64_t)-EOPNOTSUPP;
    struct nas_msghdr msg;
    if(!nas_user_read_bytes(address,(uint8_t *)&msg,sizeof(msg)))
        return (uint64_t)-EFAULT;
    if(msg.name)return (uint64_t)-EISCONN;
    if(msg.iovlen>32)return (uint64_t)-EMSGSIZE;
    uint8_t kinds[NAS_UNIX_MAX_RIGHTS];
        uint16_t slots[NAS_UNIX_MAX_RIGHTS];
    unsigned rights_count=0;
    if(msg.controllen) {
        uint8_t control[16+NAS_UNIX_MAX_RIGHTS*4];
        if(!msg.control || msg.controllen<16 || msg.controllen>sizeof(control) ||
           !nas_user_read_bytes(msg.control,control,msg.controllen))
            return (uint64_t)-EINVAL;
        uint64_t cmsglen;
        memcpy(&cmsglen,control,8);
        uint32_t level,type;
        memcpy(&level,control+8,4);memcpy(&type,control+12,4);
        if(cmsglen<16 || cmsglen>msg.controllen || level!=1 ||
           (cmsglen-16)%4)return (uint64_t)-EOPNOTSUPP;
        if(type==2) { /* SCM_CREDENTIALS: Linux struct ucred (3 x u32). */
            if(cmsglen!=28 || msg.controllen>32)return (uint64_t)-EINVAL;
            uint32_t identity[3];
            memcpy(identity,control+16,sizeof(identity));
            const struct nas_credentials *actual=&TASK.credentials;
            /* Do not let the sender forge another process or identity.
             * CAP_SYS_ADMIN/CAP_SETUID/CAP_SETGID are not granted by
             * NaSeed's intentionally narrow capability implementation. */
            if(identity[0]!=(uint32_t)TASK.tgid ||
               (identity[1]!=actual->ruid && identity[1]!=actual->euid &&
                identity[1]!=actual->suid) ||
               (identity[2]!=actual->rgid && identity[2]!=actual->egid &&
                identity[2]!=actual->sgid))
                return (uint64_t)-EPERM;
            /* Valid credentials are accepted for the stream write.
             * Ancillary receipt additionally requires SO_PASSCRED; do not
             * fabricate per-message credentials on an unsubscribed peer. */
        } else if(type==1) { /* SCM_RIGHTS: owned File descriptions. */
            rights_count=(unsigned)((cmsglen-16)/4);
            if(!rights_count || rights_count>NAS_UNIX_MAX_RIGHTS)
                return (uint64_t)-EINVAL;
            for(unsigned i=0;i<rights_count;i++) {
                int32_t transferred;
                memcpy(&transferred,control+16+i*4,4);
                if(transferred<0 || transferred>=NAS_FD_LIMIT ||
                   TASK.fds->entries[transferred].kind==FD_CLOSED)
                    return (uint64_t)-EBADF;
                kinds[i]=TASK.fds->entries[transferred].kind;
                slots[i]=TASK.fds->entries[transferred].slot;
            }
        } else return (uint64_t)-EOPNOTSUPP;
    }
    struct nas_unix_rights_transfer transfer={0};
    if(rights_count) {
        int rc=nas_unix_rights_prepare(TASK.fds->entries[fd].slot,
                                       kinds,slots,rights_count,&transfer);
        if(rc)return (uint64_t)(int64_t)rc;
    }
    /* Shared vector importer validates the WHOLE iovec and owns one File
     * through wait/retry. Ancillary references were pinned before parking. */
    uint64_t wrote=nas_fs_fd_writev(fd,msg.iov,msg.iovlen);
    if(rights_count) {
        if((int64_t)wrote>0)nas_unix_rights_commit(&transfer);
        else nas_unix_rights_cancel(&transfer);
    }
    return unix_msg_dontwait_result(wrote,flags,
                                     TASK.fds->entries[fd].slot,false);
}
static uint64_t unix_recvmsg_pinned(uint64_t fd,uint64_t address,
                                    uint64_t flags,unsigned receiver_slot) {
    struct nas_msghdr msg;
    if(!nas_user_read_bytes(address,(uint8_t *)&msg,sizeof(msg)))
        return (uint64_t)-EFAULT;
    if(!nas_user_prepare_write(address,sizeof(msg)))
        return (uint64_t)-EFAULT;
    if(msg.iovlen>32)return (uint64_t)-EMSGSIZE;
    unsigned capacity=0;
    if(msg.control && msg.controllen>=20) {
        /* Clamp in uint64_t before narrowing an untrusted controllen.
         * UINT64_MAX must not wrap the deliverable rights count to zero. */
        uint64_t control_capacity=(msg.controllen-16)/4;
        if(control_capacity>NAS_UNIX_MAX_RIGHTS)
            control_capacity=NAS_UNIX_MAX_RIGHTS;
        capacity=(unsigned)control_capacity;
    }
    if(capacity && !nas_user_prepare_write(
        msg.control,16ULL+(uint64_t)capacity*4ULL))
        return (uint64_t)-EFAULT;
    uint64_t received=nas_fs_fd_readv(fd,msg.iov,msg.iovlen);
    if((int64_t)received<0)
        return unix_msg_dontwait_result(received,flags,receiver_slot,true);
    /* Rights may arrive while readv parks. Inspect the pinned endpoint,
     * not the original integer FD, which another task may have reused. */
    unsigned pending=nas_unix_rights_count(receiver_slot);
    unsigned deliver=capacity<pending?capacity:pending;
    unsigned free_fd=0;
    for(unsigned i=3;i<NAS_FD_LIMIT;i++)
        if(nas_fd_available(nas_current_task,i))free_fd++;
    if(deliver>free_fd)deliver=free_fd;
    msg.namelen=0;
    msg.flags=pending>deliver ? 0x8U : 0U; /* MSG_CTRUNC */
    msg.controllen=0;
    unsigned installed[NAS_UNIX_MAX_RIGHTS];
    unsigned installed_count=0;
    if(deliver && received) {
        uint8_t kinds[NAS_UNIX_MAX_RIGHTS];
        uint16_t slots[NAS_UNIX_MAX_RIGHTS];
        unsigned count=nas_unix_rights_receive(receiver_slot,kinds,slots,deliver);
        uint8_t control[16+NAS_UNIX_MAX_RIGHTS*4]={0};
        uint64_t clen=16+(uint64_t)count*4;
        uint32_t level=1,type=1;
        memcpy(control,&clen,8);
        memcpy(control+8,&level,4);memcpy(control+12,&type,4);
        unsigned done=0;
        for(unsigned i=3;i<NAS_FD_LIMIT && done<count;i++) {
            if(!nas_fd_available(nas_current_task,i))continue;
            if(!nas_fd_attach_owned(nas_current_task,i,slots[done],
                                    kinds[done],(flags&0x40000000ULL)!=0))
                nas_fail("received SCM_RIGHTS slot violated FD invariant");
            installed[installed_count++]=i;
            int32_t number=(int32_t)i;
            memcpy(control+16+done*4,&number,4);
            done++;
        }
        msg.controllen=(clen+7ULL)&~7ULL;
        if(!nas_user_write_bytes(msg.control,control,(size_t)clen))
            goto bad_user_output;
    }
    if(!nas_user_write_bytes(address,(const uint8_t *)&msg,sizeof(msg)))
        goto bad_user_output;
    return received;
bad_user_output:
    /* Invalidation after preflight must not strand rights in an FD table
     * that userspace never learned about. The consumed message cannot be
     * requeued, but its transferred references can always be released. */
    for(unsigned i=0;i<installed_count;i++)nas_fs_close_fd(installed[i]);
    return (uint64_t)-EFAULT;
}
static uint64_t sys_unix_recvmsg(uint64_t fd,uint64_t address,uint64_t flags) {
    if(!unix_fd(fd))return (uint64_t)-EBADF;
    if(flags & ~(0x40000000ULL|0x40ULL|0x2ULL))
        return (uint64_t)-EOPNOTSUPP; /* CMSG_CLOEXEC/DONTWAIT/PEEK */
    if(flags&0x2ULL)return (uint64_t)-EOPNOTSUPP;
    unsigned slot=TASK.fds->entries[fd].slot;
    if(!nas_fd_hold_description(slot))return (uint64_t)-ENFILE;
    uint64_t result=unix_recvmsg_pinned(fd,address,flags,slot);
    nas_fs_drop_kernel_description(slot);
    return result;
}

/* Record socket usercopy boundary: one complete message, one data-plane
 * commit. No stream pipe fallback and no passing user pointers to providers.
 * Udev's SOCK_DGRAM monitor and SEQPACKET control socket share this path. */
#define UNIX_RECORD_MAX 1024U
static uint64_t sys_record_sendto(uint64_t fd,uint64_t user_data,
                                  uint64_t length,uint64_t flags,
                                  uint64_t addr,uint64_t addr_len) {
    if(!record_fd(fd))return (uint64_t)-EBADF;
    if(flags&~(0x40ULL|0x4000ULL))return (uint64_t)-EOPNOTSUPP;
    if(length>UNIX_RECORD_MAX)return (uint64_t)-EMSGSIZE;
    unsigned slot=TASK.fds->entries[fd].slot;
    if(!addr) {
        if(addr_len)return (uint64_t)-EINVAL;
        return nas_fs_fd_write(fd,user_data,length);
    }
    char name[109];
    int rc=unix_address(addr,addr_len,name);
    if(rc<0)return (uint64_t)(int64_t)rc;
    uint8_t packet[UNIX_RECORD_MAX];
    if(length && !nas_user_read_bytes(user_data,packet,(size_t)length))
        return (uint64_t)-EFAULT;
    if(rc>0)return (uint64_t)nas_unix_record_sendto(slot,NULL,
                        (const uint8_t *)name,(unsigned)rc,packet,(unsigned)length);
    struct nas_fs_path_request request;
    rc=nas_fs_kernel_path_begin((uint64_t)-100,name,&request);
    if(rc)return (uint64_t)(int64_t)rc;
    struct nas_vfs_path target={0};
    rc=nas_fs_lookup_path_at(request.start.dentry?&request.start:NULL,
                            request.root.dentry?&request.root:NULL,
                            request.pathname,true,&target);
    int64_t result=rc;
    if(!rc)result=nas_unix_record_sendto(slot,&target,NULL,0,
                                         packet,(unsigned)length);
    if(target.dentry && nas_vfs_path_put(&target))
        nas_fail("Unix record sendto Path pin corrupted");
    nas_fs_path_end(&request);
    return (uint64_t)result;
}
static uint64_t sys_record_sendmsg(uint64_t fd,uint64_t address,uint64_t flags) {
    if(!record_fd(fd))return (uint64_t)-EBADF;
    if(flags&~(0x40ULL|0x4000ULL|0x80ULL))
        return (uint64_t)-EOPNOTSUPP;
    struct nas_msghdr msg;
    if(!nas_user_read_bytes(address,(uint8_t *)&msg,sizeof(msg)))
        return (uint64_t)-EFAULT;
    if(msg.iovlen>32U)return (uint64_t)-EMSGSIZE;
    if(msg.controllen) {
        /* SCM_CREDENTIALS is the sender's real Task identity, not a way
         * to forge one. SCM_RIGHTS needs per-record File ownership and
         * therefore remains explicitly unsupported here. */
        uint8_t control[32]={0};
        if(!msg.control || msg.controllen<28U || msg.controllen>32U ||
           !nas_user_read_bytes(msg.control,control,(size_t)msg.controllen))
            return (uint64_t)-EINVAL;
        uint64_t cmsg_len=0;
        uint32_t level=0,type=0,cred[3];
        memcpy(&cmsg_len,control,8);
        memcpy(&level,control+8,4);
        memcpy(&type,control+12,4);
        memcpy(cred,control+16,sizeof(cred));
        if(cmsg_len!=28ULL || level!=1U || type!=2U)
            return (uint64_t)-EOPNOTSUPP;
        const struct nas_credentials *actual=&TASK.credentials;
        if(cred[0]!=(uint32_t)TASK.tgid ||
           (cred[1]!=actual->ruid && cred[1]!=actual->euid &&
            cred[1]!=actual->suid) ||
           (cred[2]!=actual->rgid && cred[2]!=actual->egid &&
            cred[2]!=actual->sgid))return (uint64_t)-EPERM;
    }
    unsigned slot=TASK.fds->entries[fd].slot;
    struct nas_fs_io_vectors vectors={0};
    int rc=nas_fs_io_vectors_import_datagram(slot,msg.iov,msg.iovlen,true,&vectors);
    if(rc)return (uint64_t)(int64_t)rc;
    if(vectors.total>UNIX_RECORD_MAX) {
        nas_fs_io_vectors_release(&vectors);
        return (uint64_t)-EMSGSIZE;
    }
    uint8_t data[UNIX_RECORD_MAX];
    bool copied=!vectors.total ||
        nas_fs_io_vectors_copyin(&vectors,data,vectors.total);
    unsigned count=(unsigned)vectors.total;
    nas_fs_io_vectors_release(&vectors);
    if(!copied)return (uint64_t)-EFAULT;
    if(!msg.name) {
        if(msg.namelen)return (uint64_t)-EINVAL;
        /* Stage the complete checked userspace iovec exactly once and
         * send exactly one message. Never re-read racy user pages. */
        return (uint64_t)nas_unix_record_send_connected(slot,data,count);
    }
    /* Reuse one address parser and kernel-only sendto backend. */
    char name[109];
    rc=unix_address(msg.name,msg.namelen,name);
    if(rc<0)return (uint64_t)(int64_t)rc;
    if(rc>0)return (uint64_t)nas_unix_record_sendto(slot,NULL,
                     (const uint8_t *)name,(unsigned)rc,data,count);
    struct nas_fs_path_request request;
    rc=nas_fs_kernel_path_begin((uint64_t)-100,name,&request);
    if(rc)return (uint64_t)(int64_t)rc;
    struct nas_vfs_path target={0};
    rc=nas_fs_lookup_path_at(request.start.dentry?&request.start:NULL,
                            request.root.dentry?&request.root:NULL,
                            request.pathname,true,&target);
    int64_t result=rc;
    if(!rc)result=nas_unix_record_sendto(slot,&target,NULL,0,data,count);
    if(target.dentry && nas_vfs_path_put(&target))
        nas_fail("Unix record sendmsg Path pin corrupted");
    nas_fs_path_end(&request);
    return (uint64_t)result;
}
static uint64_t sys_record_recvmsg(uint64_t fd,uint64_t address,uint64_t flags) {
    if(!record_fd(fd))return (uint64_t)-EBADF;
    if(flags&~(0x40ULL|0x2ULL|0x20ULL))return (uint64_t)-EOPNOTSUPP;
    struct nas_msghdr msg;
    if(!nas_user_read_bytes(address,(uint8_t *)&msg,sizeof(msg)) ||
       !nas_user_prepare_write(address,sizeof(msg)))return (uint64_t)-EFAULT;
    if(msg.iovlen>32U)return (uint64_t)-EMSGSIZE;
    unsigned slot=TASK.fds->entries[fd].slot;
    struct nas_fs_io_vectors vectors={0};
    int rc=nas_fs_io_vectors_import_datagram(slot,msg.iov,msg.iovlen,false,&vectors);
    if(rc)return (uint64_t)(int64_t)rc;
    unsigned capacity=vectors.total>UNIX_RECORD_MAX ?
                       UNIX_RECORD_MAX:(unsigned)vectors.total;
    if(nas_fs_io_vectors_accessible_prefix(&vectors,capacity,false)!=capacity) {
        nas_fs_io_vectors_release(&vectors);
        return (uint64_t)-EFAULT;
    }
    uint32_t credentials[3]={0};
    uint64_t control_capacity=msg.controllen;
    int passcred=nas_unix_record_passcred(slot,false,false);
    if(passcred<0){nas_fs_io_vectors_release(&vectors);return (uint64_t)(int64_t)passcred;}
    if(msg.name && msg.namelen &&
       !nas_user_prepare_write(msg.name,msg.namelen>112U?112U:msg.namelen)) {
        nas_fs_io_vectors_release(&vectors);
        return (uint64_t)-EFAULT;
    }
    if(passcred && msg.control && msg.controllen>=32U &&
       !nas_user_prepare_write(msg.control,32U)) {
        nas_fs_io_vectors_release(&vectors);
        return (uint64_t)-EFAULT;
    }
    uint8_t data[UNIX_RECORD_MAX],source[112]={0};
    unsigned source_len=0,actual=0;
    int64_t got=nas_unix_record_recvfrom(slot,data,capacity,
                   (flags&0x2ULL)!=0,source,&source_len,&actual,credentials);
    if(got<0) {nas_fs_io_vectors_release(&vectors);return (uint64_t)got;}
    uint64_t transferred=0;
    bool ok=nas_fs_io_vectors_copyout(&vectors,data,(unsigned)got,&transferred);
    nas_fs_io_vectors_release(&vectors);
    if(!ok)return (uint64_t)-EFAULT;
    if(msg.name) {
        uint32_t actual_name=source_len ? source_len+2U : 0U;
        unsigned n=msg.namelen<actual_name?msg.namelen:actual_name;
        if(n && !nas_user_write_bytes(msg.name,source,n))return (uint64_t)-EFAULT;
        msg.namelen=actual_name;
    } else msg.namelen=0;
    msg.flags=actual>(unsigned)got?0x20U:0U;
    msg.controllen=0;
    if(passcred) {
        if(msg.control && control_capacity>=32U) {
            uint8_t control[32]={0};
            uint64_t cmsg_len=28ULL;
            uint32_t level=1U,cmsg_type=2U;
            memcpy(control,&cmsg_len,8U);
            memcpy(control+8U,&level,4U);
            memcpy(control+12U,&cmsg_type,4U);
            memcpy(control+16U,credentials,sizeof(credentials));
            if(!nas_user_write_bytes(msg.control,control,sizeof(control)))
                return (uint64_t)-EFAULT;
            msg.controllen=sizeof(control);
        } else msg.flags|=0x8U; /* MSG_CTRUNC */
    }
    if(!nas_user_write_bytes(address,(const uint8_t *)&msg,sizeof(msg)))
        return (uint64_t)-EFAULT;
    return (flags&0x20ULL)?actual:(uint64_t)got;
}
static uint64_t sys_record_recvfrom(uint64_t fd,uint64_t user_data,
                                    uint64_t requested,uint64_t flags,
                                    uint64_t user_name,uint64_t user_namelen) {
    if(!record_fd(fd))return (uint64_t)-EBADF;
    if(flags&~(0x2ULL|0x20ULL|0x40ULL))return (uint64_t)-EOPNOTSUPP;
    if((user_name && !user_namelen) ||
       (!user_name && user_namelen))return (uint64_t)-EFAULT;
    uint32_t capacity=0;
    if(user_namelen && !nas_user_read_bytes(user_namelen,
                      (uint8_t *)&capacity,sizeof(capacity)))
        return (uint64_t)-EFAULT;
    unsigned amount=requested>UNIX_RECORD_MAX ?
                    UNIX_RECORD_MAX:(unsigned)requested;
    if((amount && !nas_user_prepare_write(user_data,amount)) ||
       (user_namelen && !nas_user_prepare_write(user_namelen,4)) ||
       (user_name && capacity && !nas_user_prepare_write(
          user_name,capacity>112U?112U:capacity)))return (uint64_t)-EFAULT;
    uint8_t data[UNIX_RECORD_MAX],source[112]={0};
    unsigned name_length=0,original=0;
    int64_t got=nas_unix_record_recvfrom(TASK.fds->entries[fd].slot,
                       data,amount,(flags&0x2ULL)!=0,
                       source,&name_length,&original,NULL);
    if(got<0)return (uint64_t)got;
    if(got && !nas_user_write_bytes(user_data,data,(unsigned)got))
        return (uint64_t)-EFAULT;
    if(user_name) {
        uint32_t name_size=name_length?name_length+2U:0U;
        uint32_t n=capacity<name_size?capacity:name_size;
        if((n && !nas_user_write_bytes(user_name,source,n)) ||
           !nas_user_write_bytes(user_namelen,
                                 (const uint8_t *)&name_size,4))
            return (uint64_t)-EFAULT;
    }
    return flags&0x20ULL?(uint64_t)original:(uint64_t)got;
}
static uint64_t sys_ipv4_sendmsg(uint64_t fd,uint64_t address,uint64_t flags) {
    if(lwip_fd(fd)) {
        unsigned slot=TASK.fds->entries[fd].slot;
        struct nas_msghdr msg;
        if(!nas_user_read_bytes(address,(uint8_t *)&msg,sizeof(msg)))
            return (uint64_t)-EFAULT;
        if(nas_lwip_socket_type(slot)==NAS_LWIP_BRIDGE_TCP) {
            /* Linux sendmsg() on connected TCP is a scatter/gather stream
             * write, not a datagram-only operation. Use the exact same
             * held-OpenFile vector writer as writev(): real Netconn TX,
             * bounds-checked guest iovecs and honest partial writes. The
             * per-call MSG_DONTWAIT override needs a separate I/O mode and
             * must not silently mutate shared O_NONBLOCK state. */
            uint64_t iov=0,count=0;
            int rc=nas_fs_socket_tcp_sendmsg_iov(fd,address,flags,&iov,&count);
            if(rc<0)return (uint64_t)(int64_t)rc;
            if(rc!=1)return (uint64_t)-EIO;
            return nas_fs_fd_writev(fd,iov,count);
        }
        const int socket_type=nas_lwip_socket_type(slot);
        if(socket_type!=NAS_LWIP_BRIDGE_UDP &&
           socket_type!=NAS_LWIP_BRIDGE_RAW_ICMP)
            return (uint64_t)-EOPNOTSUPP;
        if(flags & ~(0x4000ULL|0x40ULL))return (uint64_t)-EOPNOTSUPP;
        struct nas_lwip_bridge_pktinfo pktinfo={0};
        int ancillary=ipv4_pktinfo_import(&msg,&pktinfo);
        if(ancillary<0)return (uint64_t)(int64_t)ancillary;
        if(socket_type==NAS_LWIP_BRIDGE_RAW_ICMP && ancillary)
            return (uint64_t)-EOPNOTSUPP;
        if(msg.iovlen>32)return (uint64_t)-EMSGSIZE;
        struct nas_lwip_bridge_address destination={0};
        if(msg.name) {
            struct nas_ipv4_endpoint ep;
            int rc=ipv4_endpoint(msg.name,msg.namelen,&ep);
            if(rc)return (uint64_t)(int64_t)rc;
            destination=lwip_address(ep);
        }
        /* Import the complete Linux iovec through the same File-owned path
         * as writev. No second hand-rolled range or overflow validator. */
        struct nas_fs_io_vectors vectors={0};
        int rc=nas_fs_io_vectors_import(slot,msg.iov,msg.iovlen,true,&vectors);
        if(rc)return (uint64_t)(int64_t)rc;
        if(vectors.total>NAS_LWIP_BRIDGE_DATA) {
            nas_fs_io_vectors_release(&vectors);
            return (uint64_t)-EMSGSIZE;
        }
        uint8_t packet[NAS_LWIP_BRIDGE_DATA];
        bool copied=nas_fs_io_vectors_copyin(&vectors,packet,vectors.total);
        uint16_t bytes=(uint16_t)vectors.total;
        nas_fs_io_vectors_release(&vectors);
        if(!copied)return (uint64_t)-EFAULT;
        return (uint64_t)nas_lwip_socket_sendto_pktinfo(slot,packet,bytes,
                    destination,ancillary ? &pktinfo:NULL);
    }
    return (uint64_t)-EBADF;
}
static uint64_t sys_ipv4_recvmsg(uint64_t fd,uint64_t address,uint64_t flags) {
    if(lwip_fd(fd)) {
        unsigned slot=TASK.fds->entries[fd].slot;
        const int socket_type=nas_lwip_socket_type(slot);
        if(socket_type!=NAS_LWIP_BRIDGE_UDP &&
           socket_type!=NAS_LWIP_BRIDGE_RAW_ICMP)
            return (uint64_t)-EOPNOTSUPP;
        if(flags & ~(0x40ULL|0x4000ULL))return (uint64_t)-EOPNOTSUPP;
        struct nas_msghdr msg;
        if(!nas_user_read_bytes(address,(uint8_t *)&msg,sizeof(msg)) ||
           !nas_user_prepare_write(address,sizeof(msg)))
            return (uint64_t)-EFAULT;
        if(msg.iovlen>32)return (uint64_t)-EMSGSIZE;
        /* Import the whole iovec using the canonical File-owned validator.
         * Preflight the bounded RX payload before consuming the datagram;
         * unrelated trailing iovecs cannot escape checked user ranges. */
        struct nas_fs_io_vectors vectors={0};
        int rc=nas_fs_io_vectors_import_datagram(slot,msg.iov,msg.iovlen,
                                                false,&vectors);
        if(rc)return (uint64_t)(int64_t)rc;
        uint64_t capacity=vectors.total;
        if(capacity>NAS_LWIP_BRIDGE_DATA)capacity=NAS_LWIP_BRIDGE_DATA;
        bool writable=nas_fs_io_vectors_accessible_prefix(&vectors,capacity,
                                                            false)==capacity;
        if(!writable) {
            nas_fs_io_vectors_release(&vectors);
            return (uint64_t)-EFAULT;
        }
        unsigned name_capacity=msg.namelen>16?16U:msg.namelen;
        if(msg.name && name_capacity &&
           !nas_user_prepare_write(msg.name,name_capacity)) {
            nas_fs_io_vectors_release(&vectors);
            return (uint64_t)-EFAULT;
        }
        bool enabled=false;
        int option=socket_type==NAS_LWIP_BRIDGE_UDP ?
            nas_lwip_socket_ip_pktinfo(slot,false,&enabled):0;
        if(option) {
            nas_fs_io_vectors_release(&vectors);
            return (uint64_t)(int64_t)option;
        }
        /* Preflight ancillary output BEFORE consuming the datagram. */
        unsigned control_bytes=enabled && msg.control && msg.controllen>=28 ?
                               (msg.controllen>=32 ? 32U:28U):0U;
        if(control_bytes && !nas_user_prepare_write(msg.control,control_bytes)) {
            nas_fs_io_vectors_release(&vectors);
            return (uint64_t)-EFAULT;
        }
        uint8_t packet[NAS_LWIP_BRIDGE_DATA];
        struct nas_lwip_bridge_address source={0};
        struct nas_lwip_bridge_pktinfo info={0};
        bool truncated=false;
        int64_t received=nas_lwip_socket_recvfrom(slot,packet,
            (uint16_t)capacity,&source,&truncated,&info);
        if(received<0) {
            nas_fs_io_vectors_release(&vectors);
            return (uint64_t)received;
        }
        uint64_t copied=0;
        bool scattered=nas_fs_io_vectors_copyout(&vectors,packet,
                                                (uint64_t)received,&copied);
        nas_fs_io_vectors_release(&vectors);
        if(!scattered)return (uint64_t)-EFAULT;
        if(msg.name) {
            uint8_t bytes[16];
            ipv4_sockaddr((struct nas_ipv4_endpoint){source.ipv4,
                          source.port},bytes);
            if(name_capacity && !nas_user_write_bytes(
                msg.name,bytes,name_capacity))return (uint64_t)-EFAULT;
            msg.namelen=16;
        } else msg.namelen=0;
        if(control_bytes) {
            /* A configured option must report actual inbound metadata;
             * never construct fictitious destination or interface info. */
            if(!info.ifindex || !info.destination)return (uint64_t)-EIO;
            uint8_t control[32];
            ipv4_pktinfo_cmsg(control,info);
            if(!nas_user_write_bytes(msg.control,control,control_bytes))
                return (uint64_t)-EFAULT;
        }
        msg.controllen=control_bytes;
        msg.flags=(truncated?0x20U:0U) |
                  (enabled && !control_bytes ? 0x8U:0U); /* MSG_CTRUNC */
        return nas_user_write_bytes(address,(const uint8_t *)&msg,sizeof(msg)) ?
               (uint64_t)received:(uint64_t)-EFAULT;
    }
    return (uint64_t)-EBADF;
}
static uint64_t sys_ipv4_sendto(uint64_t fd,uint64_t buffer,
                                uint64_t length,uint64_t flags,
                                uint64_t destination,uint64_t address_size) {
    if(lwip_fd(fd)) {
        /* Connected TCP/UDP goes through the existing parked FileOps path.
         * Connectionless UDP is copied as ONE kernel-owned datagram with
         * its actual destination, never split into stream writes. */
        /* Linux MSG_MORE on TCP is a packet-coalescing hint, NOT an
         * additional stream boundary. The upstream Netconn TX queue may
         * flush promptly; preserve every accepted byte instead of rejecting
         * legitimate HAProxy proxy replies with EOPNOTSUPP. This does not
         * implement UDP MSG_MORE corking (which changes datagram framing). */
        unsigned slot=TASK.fds->entries[fd].slot;
        const bool tcp=nas_lwip_socket_type(slot)==NAS_LWIP_BRIDGE_TCP;
        if(flags & ~(0x40ULL|0x4000ULL|(tcp?0x8000ULL:0ULL)))
            return (uint64_t)-EOPNOTSUPP;
        if(destination) {
            if(nas_lwip_socket_type(slot)==NAS_LWIP_BRIDGE_TCP)
                return (uint64_t)-EISCONN;
            struct nas_ipv4_endpoint ep;
            int rc=ipv4_endpoint(destination,address_size,&ep);
            if(rc)return (uint64_t)(int64_t)rc;
            if(length>NAS_LWIP_BRIDGE_DATA)return (uint64_t)-EMSGSIZE;
            uint8_t packet[NAS_LWIP_BRIDGE_DATA];
            if(length && !nas_user_read_bytes(buffer,packet,length))
                return (uint64_t)-EFAULT;
            return (uint64_t)nas_lwip_socket_sendto(slot,packet,
                (uint16_t)length,lwip_address(ep));
        }
        if(address_size)return (uint64_t)-EINVAL;
        return nas_fs_fd_write(fd,buffer,length);
    }
    return (uint64_t)-EBADF;
}
static uint64_t sys_ipv4_recvfrom(uint64_t fd,uint64_t buffer,
                                  uint64_t length,uint64_t flags,
                                  uint64_t address,uint64_t length_ptr) {
    if(lwip_fd(fd)) {
        unsigned slot=TASK.fds->entries[fd].slot;
        if(nas_lwip_socket_type(slot)!=NAS_LWIP_BRIDGE_TCP) {
            if(flags & ~(0x40ULL|0x4000ULL))return (uint64_t)-EOPNOTSUPP;
            if(address && !length_ptr)return (uint64_t)-EFAULT;
            uint32_t capacity=0;
            if(address) {
                if(!nas_user_read_bytes(length_ptr,(uint8_t *)&capacity,4))
                    return (uint64_t)-EFAULT;
                unsigned n=capacity>16?16U:capacity;
                if(!nas_user_prepare_write(length_ptr,4) ||
                   (n && !nas_user_prepare_write(address,n)))
                    return (uint64_t)-EFAULT;
            }
            uint64_t available=length>NAS_LWIP_BRIDGE_DATA ?
                               NAS_LWIP_BRIDGE_DATA:length;
            if(available && !nas_user_prepare_write(buffer,available))
                return (uint64_t)-EFAULT;
            uint8_t packet[NAS_LWIP_BRIDGE_DATA];
            struct nas_lwip_bridge_address source={0};
            int64_t received=nas_lwip_socket_recvfrom(slot,packet,
                (uint16_t)available,&source,NULL,NULL);
            if(received<0)return (uint64_t)received;
            if(received && !nas_user_write_bytes(buffer,packet,
                                                  (size_t)received))
                return (uint64_t)-EFAULT;
            if(address) {
                uint8_t bytes[16];
                ipv4_sockaddr((struct nas_ipv4_endpoint){
                    source.ipv4,source.port},bytes);
                unsigned n=capacity>16?16U:capacity;
                const uint32_t actual=16;
                if((n && !nas_user_write_bytes(address,bytes,n)) ||
                   !nas_user_write_bytes(length_ptr,
                                         (const uint8_t *)&actual,4))
                    return (uint64_t)-EFAULT;
            }
            return (uint64_t)received;
        }
        /* Pure MSG_PEEK is a non-consuming TCP FileOps read. Mixed flags
         * require separate per-call O_NONBLOCK semantics, not silent ignore. */
        if(flags && flags!=0x2ULL)return (uint64_t)-EOPNOTSUPP;
        if(address && !length_ptr)return (uint64_t)-EFAULT;
        uint32_t capacity=0;
        uint8_t peer_bytes[16];
        if(address) {
            /* A connected TCP recvfrom may legitimately request its peer
             * sockaddr. The native worker/accept path already captured that
             * endpoint in the OpenFile; never use the fake-loopback state or
             * call Netconn from this userspace syscall. UDP requires true
             * per-datagram RX metadata and stays explicitly unsupported. */
            struct nas_lwip_bridge_address peer={0};
            int rc=nas_lwip_socket_peer_snapshot(
                TASK.fds->entries[fd].slot,&peer);
            if(rc)return (uint64_t)(int64_t)rc;
            if(!nas_user_read_bytes(length_ptr,(uint8_t *)&capacity,4))
                return (uint64_t)-EFAULT;
            unsigned n=capacity>16?16U:capacity;
            if(!nas_user_prepare_write(length_ptr,4) ||
               (n && !nas_user_prepare_write(address,n)))
                return (uint64_t)-EFAULT;
            ipv4_sockaddr((struct nas_ipv4_endpoint){peer.ipv4,peer.port},
                          peer_bytes);
        }
        uint64_t received=(flags&0x2ULL) ?
            nas_fs_fd_peek(fd,buffer,length) :
            nas_fs_fd_read(fd,buffer,length);
        if((int64_t)received<0)return received;
        if(address) {
            const uint32_t actual=16;
            unsigned n=capacity>16?16U:capacity;
            if((n && !nas_user_write_bytes(address,peer_bytes,n)) ||
               !nas_user_write_bytes(length_ptr,(const uint8_t *)&actual,4))
                return (uint64_t)-EFAULT;
        }
        return received;
    }
    return (uint64_t)-EBADF;
}
static uint64_t sys_socket_shutdown(uint64_t fd,uint64_t how) {
    if(!unix_fd(fd) && !lwip_fd(fd))return (uint64_t)-EBADF;
    if(how>2ULL)return (uint64_t)-EINVAL;
    if(lwip_fd(fd))return lwip_control_result(nas_lwip_socket_shutdown(
        TASK.fds->entries[fd].slot,(unsigned)how));
    unsigned slot=TASK.fds->entries[fd].slot;
    return (uint64_t)(int64_t)nas_pipe_socket_shutdown(slot,(unsigned)how);
}

/* A valid pipe/file/TTY FD is not a socket: Linux reports ENOTSOCK, whereas
 * an unallocated/closed FD reports EBADF. Check the whole socket syscall
 * family before protocol routing; Ncat probes piped stdin with recvfrom(). */
static int socket_fd_error(enum nas_syscall_op op,uint64_t fd) {
    switch (op) {
    case NAS_SC_bind: case NAS_SC_listen: case NAS_SC_connect:
    case NAS_SC_accept: case NAS_SC_accept4:
    case NAS_SC_getsockname: case NAS_SC_getpeername:
    case NAS_SC_getsockopt: case NAS_SC_setsockopt:
    case NAS_SC_sendmsg: case NAS_SC_recvmsg:
    case NAS_SC_sendto: case NAS_SC_recvfrom: case NAS_SC_shutdown:
        if(fd>=NAS_FD_LIMIT || TASK.fds->entries[fd].kind==FD_CLOSED)
            return -EBADF;
        return TASK.fds->entries[fd].kind==FD_SOCKET ? 0:-ENOTSOCK;
    default: return 0;
    }
}
#define SOCKET_RESULT(expr) return (struct nas_fs_result){ .handled=true, .value=(expr) }
struct nas_fs_result nas_fs_socket_syscall(enum nas_syscall_op op,
                                         const uint64_t *args) {
    int fd_error=socket_fd_error(op,args[1]);
    if(fd_error)SOCKET_RESULT((uint64_t)(int64_t)fd_error);
    if(op!=NAS_SC_socket && packet_fd(args[1])) {
        switch(op) {
        case NAS_SC_bind:
            SOCKET_RESULT(sys_packet_bind(args[1],args[2],args[3]));
        case NAS_SC_getsockname:
            SOCKET_RESULT(sys_packet_name(args[1],args[2],args[3]));
        case NAS_SC_getsockopt:
            SOCKET_RESULT(sys_packet_getsockopt(args[1],args[2],args[3],
                                                args[4],args[5]));
        case NAS_SC_setsockopt:
            SOCKET_RESULT(sys_packet_setsockopt(args[1],args[2],args[3],
                                                args[4],args[5]));
        case NAS_SC_getpeername:SOCKET_RESULT((uint64_t)-ENOTCONN);
        case NAS_SC_connect:case NAS_SC_listen:
        case NAS_SC_accept:case NAS_SC_accept4:
        case NAS_SC_sendto:case NAS_SC_recvfrom:
        case NAS_SC_sendmsg:case NAS_SC_recvmsg:
        case NAS_SC_shutdown:
            SOCKET_RESULT((uint64_t)-EOPNOTSUPP);
        default:break;
        }
    }
    if(op!=NAS_SC_socket && record_fd(args[1])) {
        switch(op) {
        case NAS_SC_bind:
            SOCKET_RESULT(sys_unix_bind(args[1],args[2],args[3]));
        case NAS_SC_listen:
            SOCKET_RESULT(sys_unix_listen(args[1],args[2]));
        case NAS_SC_connect:
            SOCKET_RESULT(sys_unix_connect(args[1],args[2],args[3]));
        case NAS_SC_accept:
            SOCKET_RESULT(sys_socket_accept_fd(args[1],args[2],args[3],0));
        case NAS_SC_accept4:
            SOCKET_RESULT(sys_socket_accept_fd(args[1],args[2],args[3],args[4]));
        case NAS_SC_getsockname:
            SOCKET_RESULT(sys_unix_name(args[1],args[2],args[3],false));
        case NAS_SC_getpeername:
            SOCKET_RESULT(sys_unix_name(args[1],args[2],args[3],true));
        case NAS_SC_setsockopt:
            SOCKET_RESULT(sys_unix_setsockopt(args[1],args[2],args[3],
                                             args[4],args[5]));
        case NAS_SC_getsockopt:
            SOCKET_RESULT(sys_unix_getsockopt(args[1],args[2],args[3],
                                             args[4],args[5]));
        case NAS_SC_sendto:
            SOCKET_RESULT(sys_record_sendto(args[1],args[2],args[3],
                                             args[4],args[5],args[6]));
        case NAS_SC_recvfrom:
            SOCKET_RESULT(sys_record_recvfrom(args[1],args[2],args[3],
                                               args[4],args[5],args[6]));
        case NAS_SC_sendmsg:
            SOCKET_RESULT(sys_record_sendmsg(args[1],args[2],args[3]));
        case NAS_SC_recvmsg:
            SOCKET_RESULT(sys_record_recvmsg(args[1],args[2],args[3]));
        case NAS_SC_shutdown:
            SOCKET_RESULT((uint64_t)-EOPNOTSUPP);
        default:break;
        }
    }
    if(op!=NAS_SC_socket && netlink_fd(args[1])) {
        switch(op) {
        case NAS_SC_bind:
            SOCKET_RESULT(sys_netlink_bind(args[1],args[2],args[3]));
        case NAS_SC_getsockname:
            SOCKET_RESULT(sys_netlink_name(args[1],args[2],args[3]));
        case NAS_SC_getsockopt:
            SOCKET_RESULT(sys_netlink_getsockopt(args[1],args[2],args[3],
                                                  args[4],args[5]));
        case NAS_SC_setsockopt:
            SOCKET_RESULT(sys_netlink_setsockopt(args[1],args[2],args[3],
                                                  args[4],args[5]));
        case NAS_SC_sendto:
            SOCKET_RESULT(sys_netlink_sendto(args[1],args[2],args[3],
                           args[4],args[5],args[6]));
        case NAS_SC_sendmsg:
            SOCKET_RESULT(sys_netlink_sendmsg(args[1],args[2],args[3]));
        case NAS_SC_recvmsg:
            SOCKET_RESULT(sys_netlink_recvmsg(args[1],args[2],args[3]));
        case NAS_SC_recvfrom:
            SOCKET_RESULT(sys_netlink_recvfrom(args[1],args[2],args[3],
                        args[4],args[5],args[6]));
        case NAS_SC_getpeername:SOCKET_RESULT((uint64_t)-ENOTCONN);
        case NAS_SC_connect:case NAS_SC_listen:
        case NAS_SC_accept:case NAS_SC_accept4:
        case NAS_SC_shutdown:
            SOCKET_RESULT((uint64_t)-EOPNOTSUPP);
        default:break;
        }
    }
    switch (op) {
    case NAS_SC_socket: SOCKET_RESULT(sys_socket(args[1],args[2],args[3]));
    case NAS_SC_bind: SOCKET_RESULT(lwip_fd(args[1]) ?
        sys_ipv4_bind(args[1],args[2],args[3]) :
        sys_unix_bind(args[1],args[2],args[3]));
    case NAS_SC_listen: SOCKET_RESULT(lwip_fd(args[1]) ?
        sys_ipv4_listen(args[1],args[2]) : sys_unix_listen(args[1],args[2]));
    case NAS_SC_connect: SOCKET_RESULT(lwip_fd(args[1]) ?
        sys_ipv4_connect(args[1],args[2],args[3]) :
        sys_unix_connect(args[1],args[2],args[3]));
    case NAS_SC_accept: SOCKET_RESULT(sys_socket_accept_fd(
        args[1],args[2],args[3],0));
    case NAS_SC_accept4: SOCKET_RESULT(sys_socket_accept_fd(
        args[1],args[2],args[3],args[4]));
    case NAS_SC_getsockname: SOCKET_RESULT(lwip_fd(args[1]) ?
        sys_ipv4_name(args[1],args[2],args[3],false) :
        sys_unix_name(args[1],args[2],args[3],false));
    case NAS_SC_getpeername: SOCKET_RESULT(lwip_fd(args[1]) ?
        sys_ipv4_name(args[1],args[2],args[3],true) :
        sys_unix_name(args[1],args[2],args[3],true));
    case NAS_SC_getsockopt:
        SOCKET_RESULT(lwip_fd(args[1]) ?
            sys_ipv4_getsockopt(args[1],args[2],args[3],args[4],args[5]) :
            sys_unix_getsockopt(args[1],args[2],args[3],args[4],args[5]));
    case NAS_SC_setsockopt: SOCKET_RESULT(lwip_fd(args[1]) ?
        sys_ipv4_setsockopt(args[1],args[2],args[3],args[4],args[5]) :
        sys_unix_setsockopt(args[1],args[2],args[3],args[4],args[5]));
    case NAS_SC_sendmsg: SOCKET_RESULT(lwip_fd(args[1]) ?
        sys_ipv4_sendmsg(args[1],args[2],args[3]) :
        sys_unix_sendmsg(args[1],args[2],args[3]));
    case NAS_SC_recvmsg: SOCKET_RESULT(lwip_fd(args[1]) ?
        sys_ipv4_recvmsg(args[1],args[2],args[3]) :
        sys_unix_recvmsg(args[1],args[2],args[3]));
    /* Connected UNIX send/recv without ancillary addresses uses the common
     * parked File path in dispatch.c; do not misreport unsupported forms
     * as an invalid IPv4 descriptor. */
    case NAS_SC_sendto:
        if(unix_fd(args[1]))SOCKET_RESULT((uint64_t)(
            nas_unix_socket_connected(TASK.fds->entries[args[1]].slot) ?
            -EOPNOTSUPP : -ENOTCONN));
        SOCKET_RESULT(sys_ipv4_sendto(args[1],args[2],args[3],args[4],args[5],args[6]));
    case NAS_SC_recvfrom:
        if(unix_fd(args[1]))SOCKET_RESULT((uint64_t)(
            nas_unix_socket_connected(TASK.fds->entries[args[1]].slot) ?
            -EOPNOTSUPP : -ENOTCONN));
        SOCKET_RESULT(sys_ipv4_recvfrom(args[1],args[2],args[3],args[4],args[5],args[6]));
    case NAS_SC_shutdown: SOCKET_RESULT(sys_socket_shutdown(args[1],args[2]));
    default: return (struct nas_fs_result){ .handled=false, .value=0 };
    }
}
#undef SOCKET_RESULT
