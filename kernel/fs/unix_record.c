/* Record-oriented AF_UNIX transport: SOCK_DGRAM and SOCK_SEQPACKET.
 * Unlike stream-backed SOCK_STREAM, each send consumes exactly ONE record
 * and each receive reads at most ONE record, truncating its tail if required.
 * No address is considered valid after its owning File has been recycled. */
#include "unix_record.h"
#include "file_ops.h"
#include "syscall.h"
#include "lookup.h"
#include "../fd.h"
#include "../task.h"
#include "../mm/heap.h"
#include "../lib/string.h"
#include "../errno.h"
#include "../panic.h"
#define RECORD_BYTES 1024U
#define RECORD_QUEUE 8U
#define RECORD_ACCEPT 16U
#define POLL_IN 1U
#define POLL_OUT 4U
#define POLL_HUP 16U
enum {R_NEW=0,R_BOUND,R_LISTEN,R_CONNECTED};
struct record_message {
    uint16_t length,source_length;
    uint32_t credentials[3];
    uint8_t source[109],data[RECORD_BYTES];
};
struct record_socket {
    uint64_t identity,peer_identity;
    unsigned type,state,peer_slot,owner_pid,peer_pid,peer_uid,peer_gid;
    unsigned head,count,accept_head,accept_count,backlog;
    unsigned accept[RECORD_ACCEPT];
    struct record_message *messages[RECORD_QUEUE];
    uint8_t name[109],peer_name[109];
    unsigned name_len,peer_name_len,planned,done;
    bool abstract,reuseaddr,passcred;
    struct nas_vfs_path bound;
};
static const struct nas_file_ops ops;
static uint64_t next_identity=1;
static struct record_socket *at(unsigned slot) {
    /* final-close calls FileOps.release AFTER refcount drops to zero.
     * Ownership is the FileOps identity and its private provider pointer,
     * not the current reference count. This also prevents socket leaks. */
    if(slot>=NAS_OPEN_FILE_LIMIT || nas_open_files[slot].ops!=&ops)
        return NULL;
    return (struct record_socket *)nas_open_files[slot].private.provider;
}
bool nas_unix_record_is_slot(unsigned slot) {
    return slot<NAS_OPEN_FILE_LIMIT && nas_open_files[slot].refcount &&
           at(slot)!=NULL;
}
const struct nas_file_ops *nas_unix_record_ops(void){return &ops;}
int nas_unix_record_type(unsigned slot) {
    const struct record_socket *s=at(slot);
    return s?(int)s->type:-EBADF;
}
int nas_unix_record_open(unsigned slot,unsigned socket_type) {
    if(socket_type!=2U && socket_type!=5U)return -ESOCKTNOSUPPORT;
    if(slot>=NAS_OPEN_FILE_LIMIT || !nas_open_files[slot].refcount ||
       nas_open_files[slot].private.provider)return -EBADF;
    struct record_socket *s=nas_heap_calloc(1,sizeof(*s));
    if(!s)return -ENOMEM;
    *s=(struct record_socket){
        .identity=next_identity++,.type=socket_type,.state=R_NEW,
        .owner_pid=(unsigned)nas_current_task->tgid,
        .peer_slot=NAS_OPEN_FILE_LIMIT
    };
    nas_open_files[slot].ops=&ops;
    nas_open_files[slot].private.provider=s;
    return 0;
}
/* socketpair(AF_UNIX,SOCK_DGRAM/SEQPACKET) creates two genuine
 * connected record endpoints. File table owns both allocations, including
 * rollback on a partial failure; no stream/pipe backend is installed. */
int nas_unix_record_pair_ready(unsigned first,unsigned second,
                                unsigned socket_type) {
    if(first==second || (socket_type!=2U && socket_type!=5U))
        return -EINVAL;
    int rc=nas_unix_record_open(first,socket_type);
    if(rc)return rc;
    rc=nas_unix_record_open(second,socket_type);
    if(rc)return rc;
    struct record_socket *a=at(first),*b=at(second);
    if(!a || !b)return -EBADF;
    uint32_t pid=(uint32_t)nas_current_task->tgid;
    uint32_t uid=nas_current_task->credentials.euid;
    uint32_t gid=nas_current_task->credentials.egid;
    a->state=b->state=R_CONNECTED;
    a->peer_slot=second;
    a->peer_identity=b->identity;
    a->peer_pid=pid;a->peer_uid=uid;a->peer_gid=gid;
    b->peer_slot=first;
    b->peer_identity=a->identity;
    b->peer_pid=pid;b->peer_uid=uid;b->peer_gid=gid;
    return 0;
}
static unsigned find_abstract(const uint8_t *name,unsigned len) {
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++) {
        struct record_socket *s=at(i);
        if(s && s->abstract && s->name_len==len &&
           !memcmp(s->name,name,len))return i;
    }
    return NAS_OPEN_FILE_LIMIT;
}
static unsigned find_path(const struct nas_vfs_path *target) {
    struct nas_fs_node node={0};
    if(!target || nas_vfs_path_node(target,&node))return NAS_OPEN_FILE_LIMIT;
    if((node.mode&0170000U)!=0140000U)return NAS_OPEN_FILE_LIMIT;
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++) {
        struct record_socket *s=at(i);
        if(!s || !s->bound.dentry)continue;
        struct nas_fs_node bound={0};
        if(!nas_vfs_path_node(&s->bound,&bound) &&
           nas_fs_node_same_identity(&bound,&node))return i;
    }
    return NAS_OPEN_FILE_LIMIT;
}
int nas_unix_record_bind(unsigned slot,const struct nas_vfs_path *parent,
                          const char *leaf,uint32_t mode,const char *display) {
    struct record_socket *s=at(slot);
    if(!s || s->state!=R_NEW)return -EINVAL;
    if(!parent || !leaf || !display || !*leaf)return -EINVAL;
    size_t len=strnlen(display,sizeof(s->name));
    if(len>=sizeof(s->name))return -ENAMETOOLONG;
    struct nas_vfs_path path={0};
    int rc=nas_vfs_mknod_child(parent,leaf,0140000U|(mode&07777U),&path);
    if(rc==-EEXIST)return -EADDRINUSE;
    if(rc)return rc;
    s->bound=path;
    memcpy(s->name,display,len+1U);
    s->name_len=(unsigned)len+1U;
    s->state=R_BOUND;
    return 0;
}
int nas_unix_record_bind_abstract(unsigned slot,const uint8_t *name,
                                  unsigned length) {
    struct record_socket *s=at(slot);
    if(!s || s->state!=R_NEW || !name || !length || length>108U ||
       name[0])return -EINVAL;
    if(find_abstract(name,length)!=NAS_OPEN_FILE_LIMIT)return -EADDRINUSE;
    memcpy(s->name,name,length);
    s->name_len=length;s->abstract=true;s->state=R_BOUND;
    return 0;
}
int nas_unix_record_listen(unsigned slot,unsigned backlog) {
    struct record_socket *s=at(slot);
    if(!s || s->type!=5U || s->state!=R_BOUND)return -EOPNOTSUPP;
    s->backlog=backlog>RECORD_ACCEPT?RECORD_ACCEPT:
               backlog?backlog:1U;
    s->state=R_LISTEN;
    return 0;
}
bool nas_unix_record_listening(unsigned slot) {
    struct record_socket *s=at(slot);
    return s && s->state==R_LISTEN;
}
static int connect_to(unsigned slot,unsigned remote) {
    struct record_socket *s=at(slot),*dst=at(remote);
    if(!s || s->state!=R_NEW || !dst || s->type!=dst->type)
        return -ECONNREFUSED;
    if(s->type==5U) {
        if(dst->state!=R_LISTEN)return -ECONNREFUSED;
        if(dst->accept_count>=dst->backlog)return -EAGAIN;
        unsigned accepted=NAS_OPEN_FILE_LIMIT;
        for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++)
            if(!nas_open_files[i].refcount && i!=slot)
                {accepted=i;break;}
        if(accepted==NAS_OPEN_FILE_LIMIT)return -ENFILE;
        struct record_socket *peer=nas_heap_calloc(1,sizeof(*peer));
        if(!peer)return -ENOMEM;
        *peer=(struct record_socket){
            .identity=next_identity++,.type=5U,.state=R_CONNECTED,
            .peer_slot=slot,.peer_identity=s->identity,
            .owner_pid=dst->owner_pid,.peer_pid=s->owner_pid,
            .peer_uid=nas_current_task->credentials.ruid,
            .peer_gid=nas_current_task->credentials.rgid
        };
        peer->name_len=dst->name_len;
        memcpy(peer->name,dst->name,dst->name_len);
        nas_open_files[accepted]=(struct nas_open_file){
            .refcount=1,.status_flags=2,.ops=&ops
        };
        nas_open_files[accepted].private.provider=peer;
        dst->accept[(dst->accept_head+dst->accept_count)%RECORD_ACCEPT]=accepted;
        dst->accept_count++;
        s->peer_slot=accepted;s->peer_identity=peer->identity;
    } else if(dst->state!=R_BOUND && dst->state!=R_CONNECTED)
        return -ECONNREFUSED;
    else {s->peer_slot=remote;s->peer_identity=dst->identity;}
    s->state=R_CONNECTED;
    s->peer_pid=dst->owner_pid;
    s->peer_uid=0;s->peer_gid=0;
    memcpy(s->peer_name,dst->name,dst->name_len);
    s->peer_name_len=dst->name_len;
    return 0;
}
int nas_unix_record_connect(unsigned slot,const struct nas_vfs_path *target) {
    return connect_to(slot,find_path(target));
}
int nas_unix_record_connect_abstract(unsigned slot,const uint8_t *name,
                                     unsigned length) {
    if(!name || !length || length>108U)return -EINVAL;
    return connect_to(slot,find_abstract(name,length));
}
int nas_unix_record_accept(unsigned slot,unsigned *new_slot) {
    struct record_socket *s=at(slot);
    if(!s || s->type!=5U || s->state!=R_LISTEN)return -EINVAL;
    if(!new_slot)return -EINVAL;
    if(!s->accept_count)return -EAGAIN;
    *new_slot=s->accept[s->accept_head];
    s->accept_head=(s->accept_head+1U)%RECORD_ACCEPT;
    s->accept_count--;
    return 0;
}
int nas_unix_record_passcred(unsigned slot,bool set,bool value) {
    struct record_socket *s=at(slot);
    if(!s)return -EBADF;
    if(set)s->passcred=value;
    return s->passcred?1:0;
}
int nas_unix_record_reuseaddr(unsigned slot,bool set,bool value) {
    struct record_socket *s=at(slot);
    if(!s)return -EBADF;
    if(set)s->reuseaddr=value;
    return s->reuseaddr?1:0;
}
unsigned nas_unix_record_name(unsigned slot,bool peer,uint8_t out[108]) {
    struct record_socket *s=at(slot);
    if(!s || !out)return 0;
    unsigned n=peer?s->peer_name_len:s->name_len;
    if(n>108U)n=108U;
    if(n)memcpy(out,peer?s->peer_name:s->name,n);
    return n;
}
int nas_unix_record_peercred(unsigned slot,uint32_t credentials[3]) {
    struct record_socket *s=at(slot);
    if(!s || s->state!=R_CONNECTED)return -ENOTCONN;
    credentials[0]=s->peer_pid;
    credentials[1]=s->peer_uid;
    credentials[2]=s->peer_gid;
    return 0;
}
static struct record_socket *connected_peer(const struct record_socket *s) {
    if(s->state!=R_CONNECTED)return NULL;
    struct record_socket *peer=at(s->peer_slot);
    return peer && peer->identity==s->peer_identity ? peer:NULL;
}
static int64_t queue_send(unsigned slot,struct record_socket *dst,
                          const uint8_t *bytes,unsigned length) {
    struct record_socket *sender=at(slot);
    if(!sender || !dst)return -ENOTCONN;
    if(length>RECORD_BYTES)return -EMSGSIZE;
    /* Linux's AF_UNIX SOCK_DGRAM zero-byte write is ONE REAL datagram.
     * Original eudevd uses an empty struct worker_message: its worker
     * calls write(fd, &message, 0) to signal completion to the manager.
     * Ignore bytes only when length==0, but preserve credentials and
     * queue occupancy exactly like any nonempty datagram. */
    if(length && !bytes)return -EINVAL;
    if(dst->count>=RECORD_QUEUE)return -EAGAIN;
    struct record_message *m=nas_heap_calloc(1,sizeof(*m));
    if(!m)return -ENOMEM;
    m->length=(uint16_t)length;
    m->credentials[0]=(uint32_t)nas_current_task->tgid;
    m->credentials[1]=nas_current_task->credentials.ruid;
    m->credentials[2]=nas_current_task->credentials.rgid;
    m->source_length=(uint16_t)sender->name_len;
    if(length)memcpy(m->data,bytes,length);
    if(m->source_length)memcpy(m->source,sender->name,m->source_length);
    dst->messages[(dst->head+dst->count)%RECORD_QUEUE]=m;
    dst->count++;
    return length;
}
int64_t nas_unix_record_send_connected(unsigned slot,
                                       const uint8_t *data,unsigned length) {
    struct record_socket *s=at(slot);
    return s?queue_send(slot,connected_peer(s),data,length):-EBADF;
}
int64_t nas_unix_record_sendto(unsigned slot,const struct nas_vfs_path *target,
                                const uint8_t *abstract_name,unsigned abstract_len,
                                const uint8_t *data,unsigned length) {
    struct record_socket *s=at(slot);
    if(!s)return -EBADF;
    if(s->type!=2U)return -EOPNOTSUPP;
    unsigned destination=target?find_path(target):
       abstract_name?find_abstract(abstract_name,abstract_len):NAS_OPEN_FILE_LIMIT;
    struct record_socket *dst=at(destination);
    if(!dst || dst->type!=2U)return -ECONNREFUSED;
    return queue_send(slot,dst,data,length);
}
static uint64_t record_read_plan(unsigned slot,uint64_t requested) {
    struct record_socket *s=at(slot);
    if(!s)return (uint64_t)-EBADF;
    if(!requested)return 0;
    if(!s->count) {
        if(s->type==5U && !connected_peer(s))return 0;
        return (uint64_t)-EAGAIN;
    }
    const struct record_message *m=s->messages[s->head];
    s->planned=requested<m->length?requested:m->length;
    s->done=0;
    return s->planned;
}
static uint64_t record_read(unsigned slot,uint8_t *out,uint64_t n) {
    struct record_socket *s=at(slot);
    if(!s || !s->count)return (uint64_t)-EAGAIN;
    struct record_message *m=s->messages[s->head];
    if(n>s->planned-s->done)n=s->planned-s->done;
    if(n)memcpy(out,m->data+s->done,(size_t)n);
    s->done+=(unsigned)n;
    if(s->done==s->planned) {
        s->messages[s->head]=NULL;
        s->head=(s->head+1U)%RECORD_QUEUE;
        s->count--;
        s->planned=s->done=0;
        (void)nas_heap_free(m);
    }
    return n;
}
static uint64_t record_write_plan(unsigned slot,uint64_t requested) {
    struct record_socket *s=at(slot);
    if(!s)return (uint64_t)-EBADF;
    if(!requested)return 0;
    if(requested>RECORD_BYTES)return (uint64_t)-EMSGSIZE;
    struct record_socket *peer=connected_peer(s);
    if(!peer)return (uint64_t)-ENOTCONN;
    return peer->count<RECORD_QUEUE?requested:(uint64_t)-EAGAIN;
}
static uint64_t record_write(unsigned slot,const uint8_t *buf,uint64_t length) {
    struct record_socket *s=at(slot);
    if(!s)return (uint64_t)-EBADF;
    return (uint64_t)queue_send(slot,connected_peer(s),buf,(unsigned)length);
}
int64_t nas_unix_record_recvfrom(unsigned slot,uint8_t *data,unsigned cap,
                                  bool peek,uint8_t source[112],
                                  unsigned *source_len,unsigned *original_len,
                                  uint32_t credentials[3]) {
    struct record_socket *s=at(slot);
    if(!s)return -EBADF;
    if(!s->count)return -EAGAIN;
    const struct record_message *m=s->messages[s->head];
    if(original_len)*original_len=m->length;
    if(credentials)memcpy(credentials,m->credentials,sizeof(m->credentials));
    if(source_len)*source_len=m->source_length;
    if(source) {
        source[0]=1U;source[1]=0;
        if(m->source_length)memcpy(source+2,m->source,m->source_length);
    }
    unsigned copied=cap<m->length?cap:m->length;
    if(copied && data)memcpy(data,m->data,copied);
    if(!peek) {
        s->messages[s->head]=NULL;
        s->head=(s->head+1U)%RECORD_QUEUE;
        s->count--;
        (void)nas_heap_free((void *)m);
    }
    return copied;
}
static uint16_t record_poll(unsigned slot,uint16_t events) {
    struct record_socket *s=at(slot);
    if(!s)return 8U;
    unsigned ready=(s->count || s->accept_count ? POLL_IN:0U);
    struct record_socket *peer=connected_peer(s);
    if(peer && peer->count<RECORD_QUEUE)ready|=POLL_OUT;
    if(s->type==5U && s->state==R_CONNECTED && !peer)ready|=POLL_HUP;
    return (uint16_t)(ready&events);
}
static void record_release(unsigned slot) {
    struct record_socket *s=at(slot);
    if(!s)return;
    nas_open_files[slot].private.provider=NULL;
    for(unsigned i=0;i<s->count;i++) {
        unsigned index=(s->head+i)%RECORD_QUEUE;
        if(s->messages[index])nas_heap_free(s->messages[index]);
    }
    for(unsigned i=0;i<s->accept_count;i++) {
        unsigned index=(s->accept_head+i)%RECORD_ACCEPT;
        nas_fs_drop_kernel_description(s->accept[index]);
    }
    if(s->bound.dentry && nas_vfs_path_put(&s->bound))
        nas_fail("record socket final bound Path pin corrupted");
    (void)nas_heap_free(s);
}
static const struct nas_file_ops ops={
    .read_plan=record_read_plan,.read=record_read,
    .read_finalize_zero=true, /* read(fd, n>0) consumes one empty datagram. */
    .write_plan=record_write_plan,.write=record_write,
    .write_empty_record=true,
    .atomic_write_limit=RECORD_BYTES,
    .aggregate_readv=true,.aggregate_writev=true,
    .io_wait_flags=NAS_IO_WAIT_INITIAL_EAGAIN|NAS_IO_WAIT_RETRY,
    .poll_description=record_poll,.release=record_release
};
