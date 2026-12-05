#include "unix_socket.h"
#include "../fd.h"
#include "../pipe.h"
#include "../errno.h"
#include "../panic.h"
#include "../task.h"
#include "../lib/string.h"
#include "../mm/heap.h"
#include "lookup.h"
#include "vfs.h"
#include "file_ops.h"
#include "syscall.h"

/* A listener owns not-yet-accepted open descriptions. Connect allocates
 * BOTH real stream directions before success, so a client can write before
 * accept without losing data. Accepted descriptors transfer (not copy) the
 * listener's kernel-held reference to a real process FD. */
#define NAS_UNIX_BACKLOG 16
enum { SOCK_FREE=0,SOCK_NEW,SOCK_BOUND,SOCK_LISTEN,SOCK_CONNECTED };
struct socket_rights {
    unsigned count;
    bool reserved;
    uint8_t kinds[NAS_UNIX_MAX_RIGHTS];
    uint16_t slots[NAS_UNIX_MAX_RIGHTS];
};
struct local_socket {
    unsigned state;
    struct nas_vfs_path bound;
    uint32_t owner_pid,owner_uid,owner_gid;
    uint32_t peer_pid,peer_uid,peer_gid;
    bool has_peer;
    unsigned first,count,backlog,queue[NAS_UNIX_BACKLOG];
    uint8_t name[109],peer_name[109];
    unsigned name_len,peer_name_len;
    bool abstract,reuseaddr;
    struct socket_rights rights;
};
/* FileOps is the protocol type tag. Never interpret a foreign File's
 * provider union (Netlink/AF_PACKET/inet) as an AF_UNIX endpoint. */
static struct local_socket *socket_at(unsigned slot) {
    if(slot>=NAS_OPEN_FILE_LIMIT ||
       nas_open_files[slot].ops!=nas_fs_ops_for_kind(FD_SOCKET))return NULL;
    return (struct local_socket *)nas_open_files[slot].private.provider;
}
static int socket_alloc(unsigned slot,struct local_socket **out) {
    if(!out || !nas_file_slot_live(slot) ||
       nas_open_files[slot].ops!=nas_fs_ops_for_kind(FD_SOCKET))return -EBADF;
    if(socket_at(slot))return -EBUSY;
    struct local_socket *p=nas_heap_calloc(1,sizeof(*p));
    if(!p)return -ENOMEM;
    nas_open_files[slot].private.provider=p;
    *out=p;
    return 0;
}
int nas_unix_rights_prepare(unsigned sender,const uint8_t *kinds,
                            const uint16_t *slots,unsigned count,
                            struct nas_unix_rights_transfer *transfer) {
    if(!transfer || !count || count>NAS_UNIX_MAX_RIGHTS || !kinds || !slots)
        return -EINVAL;
    *transfer=(struct nas_unix_rights_transfer){0};
    int peer=nas_pipe_peer_slot(sender);
    if(peer<0 || (unsigned)peer>=NAS_OPEN_FILE_LIMIT)return -ENOTCONN;
    struct local_socket *receiver=socket_at((unsigned)peer);
    if(!socket_at(sender) || !receiver)return -ENOTCONN;
    if(receiver->rights.count || receiver->rights.reserved)
        return -EAGAIN;
    /* Both endpoints stay alive even when the payload writer parks and
     * another task closes/reuses its original descriptor. */
    if(sender>=NAS_OPEN_FILE_LIMIT || !nas_open_files[sender].refcount ||
       nas_open_files[sender].lease_token)return -EBADF;
    if(!nas_fd_hold_description(sender))return -ENFILE;
    if(!nas_fd_hold_description((unsigned)peer)) {
        nas_fs_drop_kernel_description(sender);
        return -ENFILE;
    }
    transfer->sender=sender;transfer->receiver=(unsigned)peer;
    transfer->active=true;
    for(unsigned i=0;i<count;i++) {
        unsigned slot=slots[i];
        if(slot>=NAS_OPEN_FILE_LIMIT || !nas_open_files[slot].refcount ||
           nas_open_files[slot].lease_token) {
            nas_unix_rights_cancel(transfer);
            return -EBADF;
        }
        if(!nas_fd_hold_description(slot)) {
            nas_unix_rights_cancel(transfer);
            return -ENFILE;
        }
        transfer->kinds[i]=kinds[i];transfer->slots[i]=(uint16_t)slot;
        transfer->count++;
    }
    receiver->rights.reserved=true;
    return 0;
}
void nas_unix_rights_cancel(struct nas_unix_rights_transfer *transfer) {
    if(!transfer || !transfer->active)return;
    unsigned peer=transfer->receiver,sender=transfer->sender;
    socket_at(peer)->rights.reserved=false;
    for(unsigned i=0;i<transfer->count;i++)
        nas_fs_drop_kernel_description(transfer->slots[i]);
    *transfer=(struct nas_unix_rights_transfer){0};
    nas_fs_drop_kernel_description(peer);
    nas_fs_drop_kernel_description(sender);
}
void nas_unix_rights_commit(struct nas_unix_rights_transfer *transfer) {
    if(!transfer || !transfer->active)return;
    struct socket_rights *r=&socket_at(transfer->receiver)->rights;
    if(!r->reserved || r->count)nas_fail("SCM_RIGHTS reservation lost");
    /* Already-pinned refs move to the receiver's kernel-owned message;
     * no refcount increase and no late failure after data was written. */
    for(unsigned i=0;i<transfer->count;i++) {
        r->kinds[i]=transfer->kinds[i];r->slots[i]=transfer->slots[i];
    }
    r->count=transfer->count;
    r->reserved=false;
    unsigned peer=transfer->receiver,sender=transfer->sender;
    *transfer=(struct nas_unix_rights_transfer){0};
    nas_fs_drop_kernel_description(peer);
    nas_fs_drop_kernel_description(sender);
}
unsigned nas_unix_rights_count(unsigned receiver) {
    const struct local_socket *s=socket_at(receiver);
    return s ? s->rights.count : 0;
}
unsigned nas_unix_rights_receive(unsigned receiver,uint8_t *kinds,
                                 uint16_t *slots,unsigned max_count) {
    struct local_socket *s=socket_at(receiver);
    if(!s)return 0;
    struct socket_rights *r=&s->rights;
    unsigned count=r->count<max_count?r->count:max_count;
    for(unsigned i=0;i<count;i++) {
        kinds[i]=r->kinds[i];slots[i]=r->slots[i];
    }
    /* Transferred refs for delivered descriptors are now process-owned.
     * Any excess rights remain kernel-owned until socket teardown. */
    for(unsigned i=count;i<r->count;i++) {
        r->slots[i-count]=r->slots[i];
        r->kinds[i-count]=r->kinds[i];
    }
    r->count-=count;
    return count;
}

/* SO_REUSEADDR is a socket-owned boolean even for AF_UNIX, where
 * it does not override pathname or abstract-name exclusivity. */
int nas_unix_socket_reuseaddr(unsigned slot,bool set,bool value) {
    struct local_socket *s=socket_at(slot);
    if(!s)return -EBADF;
    if(set)s->reuseaddr=value;
    return s->reuseaddr;
}
int nas_unix_socket_init(unsigned slot) {
    struct local_socket *s=NULL;
    int rc=socket_alloc(slot,&s);
    if(rc)return rc;
    s->state=SOCK_NEW;
    s->owner_pid=(uint32_t)nas_current_task->tgid;
    s->owner_uid=nas_current_task->credentials.euid;
    s->owner_gid=nas_current_task->credentials.egid;
    return 0;
}
int nas_unix_socket_pair_ready(unsigned first,unsigned second) {
    struct local_socket *a=NULL,*b=NULL;
    int rc=socket_alloc(first,&a);
    if(rc)return rc;
    rc=socket_alloc(second,&b);
    if(rc)return rc; /* Caller closes both Files; first allocation is owned. */
    uint32_t pid=(uint32_t)nas_current_task->tgid;
    uint32_t uid=nas_current_task->credentials.euid;
    uint32_t gid=nas_current_task->credentials.egid;
    /* Linux SO_PEERCRED snapshots both real socketpair endpoints at
     * creation. Neither peer is privileged merely because the caller can
     * fork or hand the descriptor to a different task later. */
    *a=(struct local_socket){
        .state=SOCK_CONNECTED,.owner_pid=pid,.owner_uid=uid,.owner_gid=gid,
        .peer_pid=pid,.peer_uid=uid,.peer_gid=gid,.has_peer=true
    };
    *b=(struct local_socket){
        .state=SOCK_CONNECTED,.owner_pid=pid,.owner_uid=uid,.owner_gid=gid,
        .peer_pid=pid,.peer_uid=uid,.peer_gid=gid,.has_peer=true
    };
    return 0;
}
void nas_unix_socket_release(unsigned slot) {
    struct local_socket *s=socket_at(slot);
    if(!s)return;
    /* Hide from lookup before recursively releasing queued File owners. */
    nas_open_files[slot].private.provider=NULL;
    struct socket_rights held=s->rights;
    s->rights=(struct socket_rights){0};
    for(unsigned i=0;i<held.count;i++)
        nas_fs_drop_kernel_description(held.slots[i]);
    for(unsigned i=0;i<s->count;i++) {
        unsigned pending=s->queue[(s->first+i)%NAS_UNIX_BACKLOG];
        if(pending<NAS_OPEN_FILE_LIMIT)
            nas_fs_drop_kernel_description(pending);
    }
    if(s->bound.dentry && nas_vfs_path_put(&s->bound))
        nas_fail("UNIX listener final close lost owned inode Path");
    (void)nas_heap_free(s);
}
int nas_unix_socket_bind(unsigned slot,const struct nas_vfs_path *parent,
                         const char *leaf,uint32_t mode,
                         const char *display_name) {
    if(!socket_at(slot) || socket_at(slot)->state!=SOCK_NEW)
        return -EINVAL;
    if(!parent || !parent->dentry || !leaf || !*leaf || !display_name)
        return -EINVAL;
    size_t name_len=strnlen(display_name,sizeof(socket_at(slot)->name));
    if(name_len>=sizeof(socket_at(slot)->name))return -ENAMETOOLONG;
    struct nas_vfs_path created={0};
    int rc=nas_vfs_mknod_child(parent,leaf,0140000U|(mode&07777U),&created);
    /* Linux bind(2) reports a conflicting socket filename as EADDRINUSE,
     * while the generic VFS correctly reports an occupied name as EEXIST. */
    if(rc==-EEXIST)return -EADDRINUSE;
    if(rc)return rc;
    struct local_socket *s=socket_at(slot);
    s->state=SOCK_BOUND;
    s->bound=created;
    memcpy(s->name,display_name,name_len+1);
    s->name_len=(unsigned)name_len+1;
    return 0;
}
/* Abstract addresses are binary, length-delimited keys in the socket
 * namespace, independent of filesystem Paths and permissions. Final close
 * removes the key together with its owning open description. */
static unsigned abstract_lookup(const uint8_t *name,unsigned length) {
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++) {
        const struct local_socket *s=socket_at(i);
        if(s && s->abstract && s->name_len==length &&
           !memcmp(s->name,name,length))return i;
    }
    return NAS_OPEN_FILE_LIMIT;
}
int nas_unix_socket_bind_abstract(unsigned slot,const uint8_t *name,
                                 unsigned length) {
    struct local_socket *s=socket_at(slot);
    if(!s || s->state!=SOCK_NEW || !name || !length ||
       length>108 || name[0])return -EINVAL;
    if(abstract_lookup(name,length)!=NAS_OPEN_FILE_LIMIT)return -EADDRINUSE;
    memcpy(s->name,name,length);
    s->name_len=length;
    s->abstract=true;
    s->state=SOCK_BOUND;
    return 0;
}
int nas_unix_socket_listen(unsigned slot,unsigned backlog) {
    if(!socket_at(slot) || socket_at(slot)->state!=SOCK_BOUND)
        return -EINVAL;
    socket_at(slot)->backlog=backlog>NAS_UNIX_BACKLOG ? NAS_UNIX_BACKLOG :
                             backlog ? backlog : 1U;
    socket_at(slot)->state=SOCK_LISTEN;
    socket_at(slot)->owner_pid=(uint32_t)nas_current_task->tgid;
    socket_at(slot)->owner_uid=nas_current_task->credentials.euid;
    socket_at(slot)->owner_gid=nas_current_task->credentials.egid;
    return 0;
}
static int stream_connect_source(const struct local_socket *client) {
    if(!client)return -EBADF;
    /* A local address is independent of remote connection state. sd-bus,
     * for example, binds a fresh abstract source name before connecting. */
    if(client->state==SOCK_NEW || client->state==SOCK_BOUND)return 0;
    return client->state==SOCK_CONNECTED ? -EISCONN : -EINVAL;
}
#if defined(NAS_DIAG_ALPINE_XFWM_WAIT) || defined(NAS_DIAG_VOID_XFWM_WAIT)
/* Recognize only a genuine Xorg listener opened by the observed guest.
 * xfwm connects at stream byte zero; a scheduler probe would start too late
 * to distinguish setup/authentication and arbitrary mid-request bytes. */
static bool xfwm_x11_diagnostic_peer(const struct local_socket *s) {
    if(strcmp(nas_current_task->comm,"xfwm4"))return false;
    static const char prefix[]="/tmp/.X11-unix/X";
    const unsigned start=s->abstract?1U:0U;
    unsigned n=s->name_len;
    while(n>start && !s->name[n-1])--n;
    unsigned i=start+sizeof(prefix)-1U;
    if(n<=i || memcmp(s->name+start,prefix,sizeof(prefix)-1U))return false;
    while(i<n && s->name[i]>='0' && s->name[i]<='9')++i;
    if(i!=n)return false;
    for(unsigned slot=0;slot<NAS_TASK_LIMIT;slot++) {
        const struct nas_task *t=nas_task_at(slot);
        if(t && t->pid==s->owner_pid && t->pid==t->tgid &&
           t->state!=NAS_TASK_FREE && t->state!=NAS_TASK_ZOMBIE &&
           !strcmp(t->comm,"Xorg"))return true;
    }
    return false;
}
#endif
static int connect_listener(unsigned slot,unsigned listener) {
    struct local_socket *client=socket_at(slot);
    int source_result=stream_connect_source(client);
    if(source_result)return source_result;
    struct local_socket *s=socket_at(listener);
    if(!s || s->state!=SOCK_LISTEN)return -ECONNREFUSED;
    if(s->count>=s->backlog)return -EAGAIN;
    unsigned peer=NAS_OPEN_FILE_LIMIT;
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++)
        if(!nas_open_files[i].refcount && i!=slot) {peer=i;break;}
    if(peer==NAS_OPEN_FILE_LIMIT)return -ENFILE;
    struct local_socket *peer_socket=nas_heap_calloc(1,sizeof(*peer_socket));
    if(!peer_socket)return -ENOMEM;
    int rc=nas_pipe_create_socketpair(slot,peer);
    if(rc) { (void)nas_heap_free(peer_socket); return rc; }
    nas_open_files[peer]=(struct nas_open_file){
        .refcount=1,.status_flags=2,
        .ops=nas_fs_ops_for_kind(FD_SOCKET)
    };
    nas_open_files[peer].private.provider=peer_socket;
    uint32_t client_pid=(uint32_t)nas_current_task->tgid;
    uint32_t client_uid=nas_current_task->credentials.euid;
    uint32_t client_gid=nas_current_task->credentials.egid;
    /* SO_PEERCRED on accept reports the connecting task's immutable
     * credentials, not root. The listener's own identity is captured at
     * listen time; every accepted client gets its own credential snapshot. */
    *peer_socket=(struct local_socket){
        .state=SOCK_CONNECTED,.owner_pid=s->owner_pid,
        .owner_uid=s->owner_uid,.owner_gid=s->owner_gid,
        .peer_pid=client_pid,.peer_uid=client_uid,.peer_gid=client_gid,
        .has_peer=true
    };
    /* Accepted endpoints inherit the address, not ownership of the bind. */
    memcpy(peer_socket->name,s->name,s->name_len);
    peer_socket->name_len=s->name_len;
    /* Transfer a name snapshot, not ownership of the client's bound
     * dentry/abstract name. Zero bytes within abstract names are data. */
    memcpy(peer_socket->peer_name,client->name,client->name_len);
    peer_socket->peer_name_len=client->name_len;
    memcpy(client->peer_name,s->name,s->name_len);
    client->peer_name_len=s->name_len;
    client->state=SOCK_CONNECTED;
    client->peer_pid=s->owner_pid;
    client->peer_uid=s->owner_uid;
    client->peer_gid=s->owner_gid;
    client->has_peer=true;
    s->queue[(s->first+s->count)%NAS_UNIX_BACKLOG]=peer;
    s->count++;
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
    if(xfwm_x11_diagnostic_peer(s))nas_pipe_diag_alpine_x11_begin(slot,peer);
#elif defined(NAS_DIAG_VOID_XFWM_WAIT)
    if(xfwm_x11_diagnostic_peer(s))
        nas_pipe_diag_void_x11_begin(slot,peer,nas_current_task->tgid);
#endif
    return 0;
}
int nas_unix_socket_connect_abstract(unsigned slot,const uint8_t *name,
                                    unsigned length) {
    int rc=stream_connect_source(socket_at(slot));
    if(rc)return rc;
    if(!name || !length || length>108 || name[0])return -EINVAL;
    return connect_listener(slot,abstract_lookup(name,length));
}
int nas_unix_socket_connect(unsigned slot,const struct nas_vfs_path *target) {
    int rc=stream_connect_source(socket_at(slot));
    if(rc)return rc;
    struct nas_fs_node node={0};
    rc=nas_vfs_path_node(target,&node);
    if(rc)return rc;
    if((node.mode&0170000U)!=0140000U)return -ECONNREFUSED;
    unsigned listener=NAS_OPEN_FILE_LIMIT;
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++) {
        if(!socket_at(i) || socket_at(i)->state!=SOCK_LISTEN || !socket_at(i)->bound.dentry)continue;
        struct nas_fs_node bound={0};
        if(nas_vfs_path_node(&socket_at(i)->bound,&bound))continue;
        if(nas_fs_node_same_identity(&bound,&node)) {
            listener=i;break;
        }
    }
    return connect_listener(slot,listener);
}
int nas_unix_socket_accept(unsigned slot,unsigned *peer_slot) {
    if(!socket_at(slot) || socket_at(slot)->state!=SOCK_LISTEN)
        return -EINVAL;
    struct local_socket *s=socket_at(slot);
    if(!s->count)return -EAGAIN;
    *peer_slot=s->queue[s->first];
    s->first=(s->first+1)%NAS_UNIX_BACKLOG;
    s->count--;
    return 0;
}
bool nas_unix_socket_connected(unsigned slot) {
    return socket_at(slot) && socket_at(slot)->state==SOCK_CONNECTED;
}
bool nas_unix_socket_listening(unsigned slot) {
    return socket_at(slot) && socket_at(slot)->state==SOCK_LISTEN;
}
bool nas_unix_socket_readable(unsigned slot) {
    return nas_unix_socket_listening(slot) && socket_at(slot)->count!=0;
}
/* Linux's /proc/net/unix reports the live AF_UNIX socket table.
 * This projects exactly the existing socket File state: AF_UNIX stream
 * type 1, SS_UNCONNECTED (1)/SS_CONNECTED (3), SO_ACCEPTCON (0x10000).
 * A shared File may have several process FD references; do not count it
 * as several sockets or expose private provider pointers as addresses. */
bool nas_unix_socket_proc_snapshot(unsigned slot,
                                   struct nas_unix_proc_record *out) {
    if(!out)return false;
    const struct local_socket *s=socket_at(slot);
    if(!s || !nas_file_slot_live(slot))return false;
    *out=(struct nas_unix_proc_record){
        .inode=(uint64_t)slot+1U,
        .references=nas_open_files[slot].refcount,
        .flags=s->state==SOCK_LISTEN?0x00010000U:0U,
        .type=1U,
        .state=s->state==SOCK_CONNECTED?3U:1U,
        .name_length=s->name_len,
        .abstract=s->abstract
    };
    if(out->name_length>sizeof(out->name))
        out->name_length=sizeof(out->name);
    if(out->name_length)
        memcpy(out->name,s->name,out->name_length);
    return true;
}
unsigned nas_unix_socket_name(unsigned slot,bool peer,uint8_t out[108]) {
    const struct local_socket *s=socket_at(slot);
    if(!s)return 0;
    unsigned length=peer?s->peer_name_len:s->name_len;
    if(length>108)length=108;
    if(length)memcpy(out,peer?s->peer_name:s->name,length);
    return length;
}
int nas_unix_socket_peercred(unsigned slot,uint32_t credentials[3]) {
    if(!socket_at(slot) || !socket_at(slot)->has_peer)
        return -ENOTCONN;
    credentials[0]=socket_at(slot)->peer_pid;
    credentials[1]=socket_at(slot)->peer_uid;
    credentials[2]=socket_at(slot)->peer_gid;
    return 0;
}
