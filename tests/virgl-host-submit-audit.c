/* Host-only QEMU virglrenderer return-code audit.
 * QEMU's virtio-gpu SUBMIT_3D can acknowledge the guest command even when
 * virgl_renderer_submit_cmd rejects its payload. Interpose the genuine host
 * API solely to observe its return value, forwarding unmodified buffers,
 * context IDs and results. Never draw or emulate a guest GPU command. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <errno.h>
typedef int (*submit_command_fn)(void *,int,int);
int virgl_renderer_submit_cmd(void *buffer,int ctx_id,int ndw) {
    static submit_command_fn next;
    static int initialized;
    static unsigned calls;
    if(!initialized) {
        initialized=1;
        next=(submit_command_fn)dlsym(RTLD_NEXT,"virgl_renderer_submit_cmd");
    }
    if(!next) {
        fprintf(stderr,"[VIRGL HOST SUBMIT AUDIT ERROR] missing real symbol\n");
        fflush(stderr);
        return ENOSYS;
    }
    const int rc=next(buffer,ctx_id,ndw);
    if(rc || calls<4U) {
        fprintf(stderr,
                "[VIRGL HOST SUBMIT RESULT] ctx=%d dwords=%d rc=%d\n",
                ctx_id,ndw,rc);
        fflush(stderr);
    }
    ++calls;
    return rc;
}
