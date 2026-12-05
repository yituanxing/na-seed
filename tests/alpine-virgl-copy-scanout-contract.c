/* Isolated physical transport ordering test, not a QEMU or desktop test. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/fs/drm_kms.c"

static struct nas_vm_device owner;
static uint64_t marker_write_at(struct nas_display_device *dev,uint64_t off,
                               const uint8_t *buf,uint64_t n) {
    (void)dev;(void)off;(void)buf;(void)n;
    assert(0 && "wrapper must not call unit marker callback");
    return 0;
}
static int marker_present(struct nas_display_device *dev) {
    (void)dev;
    assert(0 && "wrapper must not call unit marker callback");
    return 0;
}
static const struct nas_display_ops mock_ops={
    .write_at=marker_write_at,.present=marker_present,
};
static const struct nas_display_device display={
    .mode={.width=KMS_WIDTH,.height=KMS_HEIGHT,.pitch=KMS_PITCH,.bpp=32},
    .ops=&mock_ops,
};
static unsigned direct_calls,readbacks,restores,presents,markers;
static uint64_t copied,clock_ns;
static int readback_rc,restore_rc,present_rc;
static bool short_write,have_fence;

const struct nas_display_device *nas_display_primary(void) {return &display;}
uint64_t nas_arch_monotonic_ns(void) {return clock_ns;}
void nas_print(const char *s) {
    if(s[0]=='[' && !strncmp(s,"[KMS VIRGL COPY SCANOUT]",24))++markers;
}
void nas_dec(uint64_t n) {(void)n;}
int nas_tgos_original_gpu_render_present_scanout(uint32_t slot,uint32_t handle,
        uint32_t width,uint32_t height) {
    assert(slot==12 && handle==34 && width==KMS_WIDTH && height==KMS_HEIGHT);
    ++direct_calls;
    return 0;
}
int nas_tgos_original_gpu_render_readback_fb(uint32_t slot,uint32_t handle,
        uint32_t width,uint32_t height,uint32_t pitch) {
    assert(slot==12 && handle==34 && width==KMS_WIDTH && height==KMS_HEIGHT &&
           pitch==KMS_PITCH);
    ++readbacks;
    if(!readback_rc)have_fence=true;
    return readback_rc;
}
int nas_drm_gem_copy_from(struct nas_vm_device *p,uint64_t offset,uint8_t *data,
                          uint64_t bytes) {
    assert(p==&owner);
#ifdef NAS_EXPERIMENT_ALPINE_VIRGL_COPY_SCANOUT
    assert(have_fence);
#endif
    for(uint64_t i=0;i<bytes;++i)data[i]=(uint8_t)((offset+i)%255U);
    return 0;
}
uint64_t nas_display_write_at(uint64_t offset,const uint8_t *data,uint64_t bytes) {
    assert(have_fence && offset==copied);
    if(short_write)return 0;
    for(uint64_t i=0;i<bytes;++i)assert(data[i]==(uint8_t)((offset+i)%255U));
    copied+=bytes;
    return bytes;
}
int nas_tgos_original_gpu_render_restore_scanout(void) {
    assert(copied==(uint64_t)KMS_PITCH*KMS_HEIGHT);
    ++restores;
    return restore_rc;
}
int nas_display_present(void) {
    assert(restores>presents && copied==(uint64_t)KMS_PITCH*KMS_HEIGHT);
    ++presents;
    copied=0;
    have_fence=false;
    return present_rc;
}
int main(void) {
    fbs[0]=(struct kms_framebuffer){
        .backing=&owner,.id=65,.owner_slot=12,.gpu_bo_handle=34,
        .gpu_source_slot=12,.gpu_source_handle=34,.gpu_source_held=true,
    };
    assert(scanout_copy(&fbs[0])==0 && readbacks==1);
#ifdef NAS_EXPERIMENT_ALPINE_VIRGL_COPY_SCANOUT
    assert(direct_calls==0 && restores==1 && presents==1 && markers==1);
    readback_rc=-EIO;
    assert(scanout_copy(&fbs[0])==-EIO);
    assert(restores==1 && presents==1 && markers==1 && copied==0);
    readback_rc=0;short_write=true;
    assert(scanout_copy(&fbs[0])==-EIO);
    assert(restores==1 && presents==1 && markers==1);
    short_write=false;restore_rc=-EIO;
    assert(scanout_copy(&fbs[0])==-EIO);
    assert(restores==2 && presents==1 && markers==1);
    restore_rc=0;copied=0;present_rc=-EIO;
    assert(scanout_copy(&fbs[0])==-EIO);
    assert(restores==3 && presents==2 && markers==1);
    present_rc=0;
#else
    assert(direct_calls==1 && restores==0 && presents==0 && markers==0);
#endif
    /* Existing relevance gating: real owner submit, no polling at 10 Hz
     * with an idle source, and an unchanged one-second watchdog. */
    crtc_enabled=true;current_fb=fbs[0].id;
    clock_ns=1;
    assert(kms_live_gpu_scanout_refresh()==0);
    unsigned saved=readbacks;
    clock_ns+=UINT64_C(150000000);
    nas_drm_kms_note_gpu_submit(13);
    assert(kms_live_gpu_scanout_refresh()==0 && readbacks==saved);
    nas_drm_kms_note_gpu_submit(12);
    assert(kms_live_gpu_scanout_refresh()==0 && readbacks==saved+1);
    clock_ns+=UINT64_C(150000000);
    assert(kms_live_gpu_scanout_refresh()==0 && readbacks==saved+1);
    clock_ns+=UINT64_C(1000000000);
    assert(kms_live_gpu_scanout_refresh()==0 && readbacks==saved+2);
    puts("ALPINE_VIRGL_SCANOUT_TRANSPORT_CONTRACT_PASS");
}
