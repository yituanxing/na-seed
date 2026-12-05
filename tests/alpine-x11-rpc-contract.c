/* Exercise the actual native socket rings, not a message-boundary mock. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define NAS_DIAG_ALPINE_XFWM_WAIT 1
#include "../kernel/pipe.c"

struct nas_open_file nas_open_files[NAS_OPEN_FILE_LIMIT];
static uint64_t ms;
uint64_t nas_arch_monotonic_ns(void) {return ms*1000000U;}
void nas_print(const char *s) {(void)s;}
void nas_dec(uint64_t n) {(void)n;}
void nas_epoll_notify(unsigned slot,uint16_t events) {(void)slot;(void)events;}
void *nas_heap_alloc(size_t size) {return malloc(size);}
bool nas_heap_free(void *p) {free(p);return true;}

static void send_bytes(unsigned slot,const uint8_t *b,unsigned n,uint64_t at) {
    ms=at;
    assert(nas_socket_write_amount(slot,n,true)==(int64_t)n);
    for(unsigned i=0;i<n;i++)nas_pipe_write_byte(slot,i,b[i]);
    nas_pipe_write_commit(slot,n);
}
static void drain_bytes(unsigned slot,const uint8_t *b,unsigned n,uint64_t at) {
    ms=at;
    assert(nas_pipe_read_amount(slot,n,true)==(int64_t)n);
    for(unsigned i=0;i<n;i++)assert(nas_pipe_read_byte(slot,i)==b[i]);
    nas_pipe_read_commit(slot,n);
}
static void establish(bool little) {
    const uint8_t hello[24]={little?'l':'B',0,little?11:0,little?0:11,
        0,0,little?3:0,little?0:3,little?5:0,little?0:5,0,0,
        0xaa,0xbb,0xcc,0,0xdd,0xee,0xfa,0xfb,0xfc,0,0,0};
    send_bytes(5,hello,1,1);
    assert(!x11_for_slot(5)->stream[0].established);
    send_bytes(5,hello+1,15,2);
    send_bytes(5,hello+16,8,3);
    drain_bytes(8,hello,13,4);
    drain_bytes(8,hello+13,11,4);
    assert(x11_for_slot(5)->stream[0].established);
    assert(x11_for_slot(5)->sequence==0);
    const uint8_t setup[12]={1,0,little?11:0,little?0:11,0,0,
        little?1:0,little?0:1,0,0,0,0};
    send_bytes(8,setup,6,5);
    send_bytes(8,setup+6,6,6);
    drain_bytes(5,setup,12,7);
    assert(x11_for_slot(5)->stream[1].established);
    assert(x11_for_slot(5)->little==little);
}
static void setup(void) {
    nas_open_files[5].refcount=nas_open_files[8].refcount=1;
    assert(!nas_pipe_create_socketpair(5,8));
    nas_pipe_diag_alpine_x11_begin(5,8);
    assert(x11_for_slot(5)==x11_for_slot(8));
    assert(x11_for_slot(5));
}
static void close_pair(void) {
    nas_pipe_release_description(8);
    assert(!x11_for_slot(5) && !x11_for_slot(8));
    nas_pipe_release_description(5);
    nas_open_files[5].refcount=nas_open_files[8].refcount=0;
}
int main(void) {
    setup();
    establish(true);
    struct x11_trace *x=x11_for_slot(5);
    /* Exercise coalesced requests, commit splitting, and an actual ring wrap.
     * Setup consumed 24/12 bytes and made the streams ready for real frames. */
    struct nas_pipe *p=pipe_for_slot(5,true);
    assert(!p->count);
    p->head=p->capacity-2;
    const uint8_t requests[20]={140,3,4,0, 1,2,3,4, 5,6,7,8, 9,10,11,12,
                               43,17,1,0};
    send_bytes(5,requests,2,10);
    send_bytes(5,requests+2,18,11);
    assert(x->sequence==2);
    assert(x->request[1].major==140 && x->request[1].minor==3);
    assert(x->request[2].major==43 && x->request[2].minor==0);
    drain_bytes(8,requests,16,50);
    assert(x->request[1].dequeued && !x->request[2].dequeued);
    drain_bytes(8,requests+16,4,57);
    assert(x->request[2].dequeued_ms==57);
    /* An event with the same serial is not a reply. GenericEvent has extra
     * words and send-event bit, so the next header must remain aligned. */
    const uint8_t ev[36]={0xa3,0,2,0,1,0,0,0};
    const uint8_t rep[36]={1,0,2,0,1,0,0,0};
    send_bytes(8,ev,36,60);
    assert(!x->matched_since_sample);
    send_bytes(8,rep,2,70);
    send_bytes(8,rep+2,34,72);
    assert(x->last.request.sequence==2 && x->last.reply_ms==70);
    assert(x->last.request.dequeued_ms==57);
    assert(x->matched_since_sample==1 && !x->missed);
    drain_bytes(5,ev,36,74);
    drain_bytes(5,rep,36,74);
    const uint8_t big[12]={140,7,0,0,3,0,0,0,0xdd,0xee,0xfa,0xfb};
    send_bytes(5,big,4,90);
    assert(x->sequence==2);
    send_bytes(5,big+4,8,91);
    drain_bytes(8,big,12,92);
    assert(x->sequence==3 && x->request[3].bytes==12 && x->request[3].minor==7);
    const uint8_t err[32]={0,2,3,0};
    send_bytes(8,err,32,98);
    assert(x->matched_since_sample==2 && x->last.type==0 && !x->missed);
    assert(x->classes[0].major==43 && x->classes[0].type==1 &&
           x->classes[1].major==140 && x->classes[1].type==0);
    nas_pipe_diag_alpine_x11_sample(5);
    assert(!x->matched_since_sample && !x->slow_queue.request.sequence &&
           !x->classes[0].count);
    const uint8_t grab_and_barrier[20]={33,0,4,0, [16]=43,[18]=1};
    const uint8_t ungrab[12]={34,0,3,0};
    const uint8_t mapping_notice[32]={34};
    const uint8_t fake_mapping_notice[32]={34|0x80};
    send_bytes(5,ungrab,12,101);
    send_bytes(5,grab_and_barrier,17,102);
    send_bytes(5,grab_and_barrier+17,3,103);
    drain_bytes(8,ungrab,12,110);
    drain_bytes(8,grab_and_barrier,20,110);
    send_bytes(8,mapping_notice,32,112);
    send_bytes(8,fake_mapping_notice,32,113);
    assert(x->grabs==1 && x->ungrabs==1 && x->grab_barriers==1);
    assert(x->mapping_events==1 && x->last_ungrab_seq==4 && x->last_ungrab_ms==101);
    nas_pipe_diag_alpine_x11_sample(5);
    assert(x->grabs==1 && x->ungrabs==1 && x->grab_barriers==1);
    close_pair();

    setup();
    establish(false);
    x=x11_for_slot(5);
    const uint8_t be[4]={43,0,0,1};
    send_bytes(5,be,4,10);
    drain_bytes(8,be,4,20);
    const uint8_t be_rep[32]={1,0,0,1};
    send_bytes(8,be_rep,32,30);
    assert(x->last.request.sequence==1 && x->last.request.bytes==4 &&
           x->last.reply_ms==30 && !x->missed);
    close_pair();
    puts("ALPINE_X11_RPC_CONTRACT_PASS");
}
