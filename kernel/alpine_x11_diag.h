/* Included only inside pipe.c for explicitly enabled Xfwm observations.
 * No queue, protocol, scheduler, or File lifetime depends on this observer. */
#include "arch/arch.h"
#include "lib/string.h"

#define X11_DIAG_CONNECTIONS 2U
#define X11_DIAG_HISTORY 128U
#define X11_DIAG_CLASSES 8U
struct x11_frame {
    uint8_t header[12];
    unsigned used;
    uint64_t skip,offset,first_ms;
    bool established,bad;
};
struct x11_request {
    uint64_t sequence,bytes,end,queued_ms,dequeued_ms;
    uint8_t major,minor;
    bool dequeued;
};
struct x11_response {
    struct x11_request request;
    uint64_t reply_ms;
    uint8_t type;
};
struct x11_reply_class {
    uint64_t bytes,count;
    uint8_t major,minor,type;
};
struct x11_trace {
    bool active,little;
    unsigned client,server;
#ifdef NAS_DIAG_VOID_XFWM_WAIT
    uint64_t owner_tgid;
#endif
    struct x11_frame stream[2];
    uint64_t sequence,consumed,next_unread,missed;
    struct x11_request request[X11_DIAG_HISTORY];
    struct x11_response last,slow_queue,slow_server;
    uint64_t matched_since_sample,repeat,class_overflow;
    uint64_t grabs,ungrabs,grab_barriers,mapping_events,last_ungrab_seq,last_ungrab_ms;
    struct x11_reply_class classes[X11_DIAG_CLASSES];
};
static struct x11_trace x11_trace[X11_DIAG_CONNECTIONS];

static struct x11_trace *x11_for_slot(unsigned slot) {
    for(unsigned i=0;i<X11_DIAG_CONNECTIONS;i++)
        if(x11_trace[i].active &&
           (x11_trace[i].client==slot || x11_trace[i].server==slot))
            return &x11_trace[i];
    return NULL;
}
static void x11_forget(unsigned slot) {
    struct x11_trace *x=x11_for_slot(slot);
    if(x)x->active=false;
}
static struct x11_trace *x11_begin(unsigned client,unsigned server) {
    if(client>=NAS_OPEN_FILE_LIMIT || server>=NAS_OPEN_FILE_LIMIT ||
       nas_pipe_peer_slot(client)!=(int)server ||
       nas_pipe_peer_slot(server)!=(int)client || client==server ||
       !pipe_for_slot(client,true)->socket_channel ||
       !pipe_for_slot(server,true)->socket_channel ||
       pipe_for_slot(client,true)->count || pipe_for_slot(server,true)->count ||
       x11_for_slot(client) || x11_for_slot(server))return NULL;
    for(unsigned i=0;i<X11_DIAG_CONNECTIONS;i++) {
        struct x11_trace *x=&x11_trace[i];
        if(x->active)continue;
        memset(x,0,sizeof(*x));
        x->client=client;
        x->server=server;
        x->next_unread=1;
        x->active=true;
        return x;
    }
    return NULL;
}
#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
void nas_pipe_diag_alpine_x11_begin(unsigned client,unsigned server) {
    (void)x11_begin(client,server);
}
#endif
#ifdef NAS_DIAG_VOID_XFWM_WAIT
void nas_pipe_diag_void_x11_begin(unsigned client,unsigned server,uint64_t tgid) {
    if(!tgid)return;
    struct x11_trace *x=x11_begin(client,server);
    if(x)x->owner_tgid=tgid;
}
#endif
static uint64_t x11_number(const struct x11_trace *x,const uint8_t *p,unsigned n) {
    uint64_t out=0;
    for(unsigned i=0;i<n;i++)out=(out<<8)|p[x->little?n-1-i:i];
    return out;
}
static unsigned x11_header_size(bool reply,const struct x11_frame *f) {
    if(!f->established)return reply ? 8U : 12U;
    if(reply)return 8U;
    /* Both zero bytes means Big Requests independent of byte order. */
    return f->used>=4 && !f->header[2] && !f->header[3] ? 8U : 4U;
}
static void x11_count_reply(struct x11_trace *x,const struct x11_request *r,
                            uint8_t type) {
    for(unsigned i=0;i<X11_DIAG_CLASSES;i++) {
        struct x11_reply_class *c=&x->classes[i];
        if(!c->count) {
            *c=(struct x11_reply_class){r->bytes,1,r->major,r->minor,type};
            return;
        }
        if(c->major==r->major && c->minor==r->minor &&
           c->bytes==r->bytes && c->type==type) {
            ++c->count;
            return;
        }
    }
    ++x->class_overflow;
}
static void x11_response(struct x11_trace *x,const struct x11_frame *f,
                         uint64_t now) {
    /* A server may send asynchronous events, not replies, on this socket.
     * Sequence matching is only for actual replies/errors; the live history
     * is far shorter than the protocol's 16-bit wrapping serial. */
    const uint8_t type=f->header[0];
    if(type==34U)++x->mapping_events; /* genuine core MappingNotify; not synthetic */
    if(type>1)return;
    const uint64_t serial=x11_number(x,f->header+2,2);
    const struct x11_request *r=&x->request[serial%X11_DIAG_HISTORY];
    if(!r->sequence || (r->sequence&0xffffU)!=serial ||
       !r->dequeued || r->dequeued_ms>now) {
        x->missed++;
        return;
    }
    struct x11_response response={.request=*r,.reply_ms=now,.type=type};
    if(x->last.request.sequence && x->last.request.major==r->major &&
       x->last.request.minor==r->minor && x->last.request.bytes==r->bytes &&
       x->last.type==type)x->repeat++;
    else x->repeat=1;
    x->last=response;
    x->matched_since_sample++;
    x11_count_reply(x,r,type);
    if(!x->slow_queue.request.sequence ||
       r->dequeued_ms-r->queued_ms >
       x->slow_queue.request.dequeued_ms-x->slow_queue.request.queued_ms)
        x->slow_queue=response;
    if(!x->slow_server.request.sequence ||
       now-r->dequeued_ms >
       x->slow_server.reply_ms-x->slow_server.request.dequeued_ms)
        x->slow_server=response;
}
static void x11_complete(struct x11_trace *x,bool reply,struct x11_frame *f,
                         uint64_t now) {
    if(!f->established) {
        f->established=true;
    } else if(!reply) {
        uint64_t seq=++x->sequence;
        const uint8_t major=f->header[0];
        const uint64_t words=x11_number(x,f->header+2,2);
        if(major==33U && words==4U)++x->grabs; /* GrabKey */
        if(major==34U && words==3U) { /* UngrabKey, exact target not inspected */
            ++x->ungrabs;
            x->last_ungrab_seq=seq;
            x->last_ungrab_ms=now;
        }
        if(major==43U && words==1U && seq>1U) {
            const struct x11_request *previous=&x->request[(seq-1U)%X11_DIAG_HISTORY];
            if(previous->major==33U && previous->bytes==16U)++x->grab_barriers;
        }
        x->request[seq%X11_DIAG_HISTORY]=(struct x11_request){
            .sequence=seq,.end=f->offset,.queued_ms=now,
            .bytes=4U*(words?words:x11_number(x,f->header+4,4)),
            .major=major,.minor=major>=128U?f->header[1]:0U,
        };
    }
    f->used=0;
}
static void x11_classify_header(struct x11_trace *x,bool reply,
                                 struct x11_frame *f) {
    const uint8_t *h=f->header;
    if(!f->established) {
        if(reply) {
            if(!x->stream[0].established || h[0]!=1U ||
               x11_number(x,h+2,2)!=11U)f->bad=true;
            else f->skip=x11_number(x,h+6,2)*4U;
        } else {
            if(h[0]!='l' && h[0]!='B') {f->bad=true;return;}
            x->little=h[0]=='l';
            if(x11_number(x,h+2,2)!=11U) {f->bad=true;return;}
            /* Do NOT copy the two authentication strings. */
            f->skip=((x11_number(x,h+6,2)+3U)&~3ULL)+
                    ((x11_number(x,h+8,2)+3U)&~3ULL);
        }
    } else if(reply) {
        uint64_t extra=(h[0]==1U || (h[0]&0x7fU)==35U)?
                       x11_number(x,h+4,4)*4U:0U;
        f->skip=24U+extra; /* Already saw eight bytes of the 32-byte header. */
    } else {
        uint64_t words=x11_number(x,h+2,2);
        uint64_t header_words=words?1U:2U;
        if(!words)words=x11_number(x,h+4,4);
        if(words<header_words) {f->bad=true;return;}
        f->skip=(words-header_words)*4U;
    }
}
static void x11_write(const struct nas_pipe *pipe,unsigned slot,unsigned count) {
    struct x11_trace *x=x11_for_slot(slot);
    if(!x)return;
    const bool reply=slot==x->server;
    if(!pipe->socket_channel || pipe->read_slot!=(reply?x->client:x->server))
        return;
    struct x11_frame *f=&x->stream[reply];
    if(f->bad)return;
    const uint64_t now=nas_arch_monotonic_ns()/1000000U;
    unsigned offset=0;
    while(offset<count && !f->bad) {
        if(f->skip) {
            unsigned n=f->skip<count-offset?(unsigned)f->skip:count-offset;
            f->skip-=n;
            f->offset+=n;
            offset+=n;
            if(!f->skip)x11_complete(x,reply,f,now);
            continue;
        }
        if(!f->used)f->first_ms=now;
        unsigned end=pipe->head+pipe->count+offset;
        f->header[f->used++]=pipe->data[end%pipe->capacity];
        ++f->offset;
        ++offset;
        if(f->used<x11_header_size(reply,f))continue;
        x11_classify_header(x,reply,f);
        /* Correlate only a complete header, but report the first committed
         * byte's time even if multiple writes were needed for its header. */
        if(!f->bad && reply && f->established)x11_response(x,f,f->first_ms);
        if(!f->bad && !f->skip)x11_complete(x,reply,f,now);
    }
}
static void x11_read(const struct nas_pipe *pipe,unsigned slot,unsigned count) {
    struct x11_trace *x=x11_for_slot(slot);
    if(!x || slot!=x->server || pipe->write_slot!=x->client || !count)return;
    x->consumed+=count;
    /* Skip expired diagnostics even if more requests than fit were queued
     * before the server was scheduled. Count the uncertainty separately. */
    if(x->sequence>=x->next_unread &&
       x->sequence-x->next_unread>=X11_DIAG_HISTORY) {
        uint64_t live=x->sequence-X11_DIAG_HISTORY+1U;
        x->missed+=live-x->next_unread;
        x->next_unread=live;
    }
    uint64_t now=nas_arch_monotonic_ns()/1000000U;
    while(x->next_unread<=x->sequence) {
        struct x11_request *r=&x->request[x->next_unread%X11_DIAG_HISTORY];
        if(r->end>x->consumed)break;
        r->dequeued_ms=now;
        r->dequeued=true;
        ++x->next_unread;
    }
}
static void x11_print_request(const struct x11_request *r) {
    nas_dec(r->sequence);
    nas_print(":");nas_dec(r->major);
    nas_print(":");nas_dec(r->minor);
    nas_print(":");nas_dec(r->bytes);
    nas_print(":");nas_dec(r->queued_ms);
    nas_print(":");
    if(r->dequeued)nas_dec(r->dequeued_ms);
    else nas_print("-");
}
static void x11_print_response(const char *key,const struct x11_response *r) {
    if(!r->request.sequence)return;
    nas_print(key);x11_print_request(&r->request);
    nas_print(":");nas_dec(r->reply_ms);
    nas_print(":");nas_dec(r->type);
}
static void x11_sample(struct x11_trace *x) {
    nas_print("/rpc_client_framed=");nas_dec(x->stream[0].established && !x->stream[0].bad);
    nas_print("/rpc_server_framed=");nas_dec(x->stream[1].established && !x->stream[1].bad);
    nas_print("/rpc_matched=");nas_dec(x->matched_since_sample);
    nas_print("/rpc_missed_total=");nas_dec(x->missed);
    nas_print("/rpc_reply_repeat=");nas_dec(x->repeat);
    nas_print("/rpc_grab_epochs=");nas_dec(x->grabs);
    nas_print(":");nas_dec(x->ungrabs);
    nas_print(":");nas_dec(x->grab_barriers);
    nas_print(":");nas_dec(x->mapping_events);
    nas_print(":");nas_dec(x->last_ungrab_seq);
    nas_print(":");nas_dec(x->last_ungrab_ms);
    for(unsigned i=0;i<X11_DIAG_CLASSES && x->classes[i].count;i++) {
        const struct x11_reply_class *c=&x->classes[i];
        nas_print("/rpc_class=");nas_dec(c->major);
        nas_print(":");nas_dec(c->minor);
        nas_print(":");nas_dec(c->bytes);
        nas_print(":");nas_dec(c->type);
        nas_print(":");nas_dec(c->count);
    }
    if(x->class_overflow) {
        nas_print("/rpc_class_overflow=");nas_dec(x->class_overflow);
    }
    if(x->sequence) {
        nas_print("/rpc_latest_request=");
        x11_print_request(&x->request[x->sequence%X11_DIAG_HISTORY]);
    }
    if(x->sequence>1U) {
        nas_print("/rpc_previous_request=");
        x11_print_request(&x->request[(x->sequence-1U)%X11_DIAG_HISTORY]);
    }
    x11_print_response("/rpc_last_reply=",&x->last);
    x11_print_response("/rpc_worst_queue=",&x->slow_queue);
    x11_print_response("/rpc_worst_server=",&x->slow_server);
    x->matched_since_sample=0;
    x->class_overflow=0;
    memset(x->classes,0,sizeof(x->classes));
    x->slow_queue.request.sequence=0;
    x->slow_server.request.sequence=0;
}

#ifdef NAS_DIAG_ALPINE_XFWM_WAIT
void nas_pipe_diag_alpine_x11_sample(unsigned client) {
    struct x11_trace *x=x11_for_slot(client);
    if(x && x->client==client)x11_sample(x);
}
#endif
#ifdef NAS_DIAG_VOID_XFWM_WAIT
/* The ARM window manager can be sampled in futex, running, or parked on
 * another descriptor after X11 traffic. Drain each bounded histogram
 * once per owner sample, separately from any live poll-watch fields. */
void nas_pipe_diag_void_x11_sample(uint64_t tgid) {
    if(!tgid)return;
    for(unsigned i=0;i<X11_DIAG_CONNECTIONS;i++) {
        struct x11_trace *x=&x11_trace[i];
        if(!x->active || x->owner_tgid!=tgid ||
           nas_pipe_peer_slot(x->client)!=(int)x->server ||
           nas_pipe_peer_slot(x->server)!=(int)x->client)continue;
        const struct nas_pipe *client=pipe_for_slot(x->client,false);
        const struct nas_pipe *server=pipe_for_slot(x->server,false);
        if(!client || !server || !client->socket_channel || !server->socket_channel)
            continue;
        nas_print(" wire_watch=");nas_dec(x->client);
        nas_print("/peer=x11/x11_server_slot=");nas_dec(x->server);
        nas_print("/client_rx=");nas_dec(client->count);
        nas_print("/server_rx=");nas_dec(server->count);
        x11_sample(x);
    }
}
#endif
