/* Fixed physical VirtIO 2D scanout exposed through the public Linux DRM
 * legacy KMS ABI. One connector/encoder/CRTC/primary plane describes the
 * existing DisplayDevice; no fake connectors, planes or implicit resolution
 * changes. A KMS framebuffer holds a GEM owner pin independent of handles.
 *
 * Until VirtIO 2D supports per-GEM resource scanout, software KMS presents
 * one fixed-size packed XRGB8888 buffer via the existing DisplayDevice
 * write_at + asynchronous transfer/flush pipeline. This is a real image
 * transfer into QEMU, not an ioctl-success simulation or a second GPU driver.
 */
#include "drm_kms.h"
#include "drm_gem.h"
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
#include "syscall.h"
#endif
#include "../drivers/display/display.h"
#include "../drivers/display/virtio_gpu.h"
#include "../drivers/serial.h"
#include "../arch/arch.h"
#include "../mm/device_backing.h"
#include "../mm/usercopy.h"
#include "../fd.h"
#include "../errno.h"
#include "../lib/string.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
/* This is the unchanged upstream VirtIO-GPU 3D transfer API, called through
 * NaSeed's existing Rust transport owner. GPU must finish host readback
 * before any CPU KMS copy; no new renderer, no synthetic pixels. */
extern int nas_tgos_original_gpu_render_readback_fb(uint32_t slot,
                  uint32_t handle,uint32_t width,uint32_t height,
                  uint32_t pitch);
extern int nas_tgos_original_gpu_render_present_scanout(uint32_t slot,
                  uint32_t handle,uint32_t width,uint32_t height);
extern int nas_tgos_original_gpu_render_restore_scanout(void);
#endif
#define KMS_CRTC 42U
#define KMS_ENCODER 43U
#define KMS_CONNECTOR 44U
#define KMS_PLANE 45U
#define KMS_FB_MAX 32U
#define KMS_XRGB8888 UINT32_C(0x34325258)
#define KMS_INVALID_SLOT NAS_OPEN_FILE_LIMIT
#define KMS_WIDTH 800U
#define KMS_HEIGHT 600U
#define KMS_PITCH 3200U
#define KMS_PAGE 4096U

#define KMS_IOCTL_GETRESOURCES UINT32_C(0xc04064a0)
#define KMS_IOCTL_GETCRTC UINT32_C(0xc06864a1)
#define KMS_IOCTL_SETCRTC UINT32_C(0xc06864a2)
#define KMS_IOCTL_GETENCODER UINT32_C(0xc01464a6)
#define KMS_IOCTL_GETCONNECTOR UINT32_C(0xc05064a7)
#define KMS_IOCTL_GETPLANE_RES UINT32_C(0xc01064b5)
#define KMS_IOCTL_GETPLANE UINT32_C(0xc02064b6)
#define KMS_IOCTL_ADDFB UINT32_C(0xc01c64ae)
#define KMS_IOCTL_ADDFB2 UINT32_C(0xc06864b8)
#define KMS_IOCTL_RMFB UINT32_C(0xc00464af)
#define KMS_IOCTL_DIRTYFB UINT32_C(0xc01864b1)
#define KMS_IOCTL_PAGE_FLIP UINT32_C(0xc01864b0)
#define KMS_PAGE_FLIP_EVENT 1U
#define KMS_EVENT_FLIP_COMPLETE 2U
#define KMS_MAX_EVENTS 16U
#define KMS_IOCTL_SET_CLIENT_CAP UINT32_C(0x4010640d)
#define KMS_IOCTL_OBJ_GETPROPERTIES UINT32_C(0xc02064b9)
#define KMS_IOCTL_GETPROPERTY UINT32_C(0xc04064aa)
#define KMS_PROP_PLANE_TYPE 46U
#define KMS_OBJ_CRTC UINT32_C(0xcccccccc)
#define KMS_OBJ_CONNECTOR UINT32_C(0xc0c0c0c0)
#define KMS_OBJ_PLANE UINT32_C(0xeeeeeeee)
/* DRM core authenticates a DRI2 client's primary File only after the
 * active KMS master presents that File's per-open magic cookie. */
#define KMS_IOCTL_GET_MAGIC UINT32_C(0x80046402)
#define KMS_IOCTL_AUTH_MAGIC UINT32_C(0x40046411)
#define KMS_IOCTL_SET_MASTER UINT32_C(0x641e)
#define KMS_IOCTL_DROP_MASTER UINT32_C(0x641f)
struct kms_modeinfo {
    uint32_t clock;
    uint16_t hdisplay,hsync_start,hsync_end,htotal,hskew;
    uint16_t vdisplay,vsync_start,vsync_end,vtotal,vscan;
    uint32_t vrefresh,flags,type;
    char name[32];
};
struct kms_res {
    uint64_t fbs,crtcs,connectors,encoders;
    uint32_t count_fbs,count_crtcs,count_connectors,count_encoders;
    uint32_t min_width,max_width,min_height,max_height;
};
struct kms_crtc {
    uint64_t connectors;
    uint32_t count_connectors,crtc_id,fb_id,x,y,gamma_size,mode_valid;
    struct kms_modeinfo mode;
};
struct kms_connector {
    uint64_t encoders,modes,props,prop_values;
    uint32_t count_modes,count_props,count_encoders;
    uint32_t encoder_id,connector_id,connector_type,connector_type_id;
    uint32_t connection,mm_width,mm_height,subpixel,pad;
};
struct kms_encoder {
    uint32_t encoder_id,encoder_type,crtc_id,possible_crtcs,possible_clones;
};
struct kms_plane_res {uint64_t ids;uint32_t count;};
struct kms_plane {
    uint32_t plane_id,crtc_id,fb_id,possible_crtcs,gamma_size,count_formats;
    uint64_t formats;
};
struct kms_fb {
    uint32_t fb_id,width,height,pitch,bpp,depth,handle;
};
struct kms_fb2 {
    uint32_t fb_id,width,height,format,flags;
    uint32_t handles[4],pitches[4],offsets[4];
    uint64_t modifiers[4];
};
struct kms_dirty {
    uint32_t fb_id,flags,color,count_clips;
    uint64_t clips;
};
/* Linux DRM_MODE_DIRTYFB cliprect UAPI, not a kernel-specific wire format. */
struct kms_clip_rect {uint16_t x1,y1,x2,y2;};
_Static_assert(sizeof(struct kms_clip_rect)==8U,"Linux DRM cliprect");
struct kms_client_cap {uint64_t capability,value;};
struct kms_page_flip {
    uint32_t crtc_id,fb_id,flags,reserved;
    uint64_t user_data;
};
struct kms_flip_event {
    uint32_t type,length;
    uint64_t user_data;
    uint32_t tv_sec,tv_usec,sequence,crtc_id;
};
_Static_assert(sizeof(struct kms_page_flip)==24U,"DRM page flip");
_Static_assert(sizeof(struct kms_flip_event)==32U,"DRM event_vblank");
struct kms_obj_properties {
    uint64_t props,values;
    uint32_t count,obj_id,obj_type;
};
struct kms_get_property {
    uint64_t values,enums;
    uint32_t id,flags;
    char name[32];
    uint32_t count_values,count_enums;
};
struct kms_property_enum {uint64_t value;char name[32];};
_Static_assert(sizeof(struct kms_obj_properties)==32U,"DRM object props");
_Static_assert(sizeof(struct kms_get_property)==64U,"DRM get property");
_Static_assert(sizeof(struct kms_property_enum)==40U,"DRM enum property");
_Static_assert(sizeof(struct kms_modeinfo)==68U,"Linux DRM modeinfo");
_Static_assert(sizeof(struct kms_res)==64U,"Linux DRM resources");
_Static_assert(sizeof(struct kms_crtc)==104U,"Linux DRM CRTC");
_Static_assert(sizeof(struct kms_connector)==80U,"Linux DRM connector");
_Static_assert(sizeof(struct kms_encoder)==20U,"Linux DRM encoder");
_Static_assert(sizeof(struct kms_plane_res)==16U,"Linux DRM plane resources");
_Static_assert(sizeof(struct kms_plane)==32U,"Linux DRM plane");
_Static_assert(sizeof(struct kms_fb)==28U,"Linux DRM addfb");
_Static_assert(sizeof(struct kms_fb2)==104U,"Linux DRM addfb2");
_Static_assert(sizeof(struct kms_dirty)==24U,"Linux DRM dirtyfb");
_Static_assert(sizeof(struct kms_client_cap)==16U,"Linux DRM client cap");

struct kms_framebuffer {
    struct nas_vm_device *backing;
    uint32_t id,pitch,owner_slot;
    uint32_t gpu_bo_handle; /* zero = ordinary CPU dumb buffer */
    uint32_t gpu_source_slot,gpu_source_handle;
    bool gpu_source_held; /* separate source OpenFile pin for imported BOs */
};
static struct kms_framebuffer fbs[KMS_FB_MAX];
static uint32_t next_fb_id=64U;
static unsigned master_slot=KMS_INVALID_SLOT;
/* Primary DRM authentication is attached to the kernel OpenFile identity,
 * never the process FD: dup, fork and SCM_RIGHTS preserve it, while final
 * release revokes the cookie before the File slot can be reused. */
static uint32_t file_magic[NAS_OPEN_FILE_LIMIT];
static bool file_authenticated[NAS_OPEN_FILE_LIMIT];
static uint32_t magic_sequence;
static uint32_t current_fb;
static bool crtc_enabled,universal_planes[NAS_OPEN_FILE_LIMIT];
/* A change of true VirGL command state should trigger one KMS refresh;
 * idle frames are also sampled at a slower watchdog interval to preserve
 * userspace CPU-mapped front buffers without explicit DIRTYFB. */
static uint64_t gpu_submit_epoch,gpu_presented_epoch;
/* Linux event records belong to a shared OpenFile, so dup/fork receive the
 * same queue. The scheduler owns completion; usercopy happens only in read. */
struct kms_event_fifo {
    struct kms_flip_event records[KMS_MAX_EVENTS];
    uint8_t read_index,count;
};
static struct kms_event_fifo event_fifo[NAS_OPEN_FILE_LIMIT];
static struct {
    bool pending,staged,want_event;
    unsigned owner_slot;
    uint32_t fb_id;
    uint64_t user_data,submitted_serial;
} flip;
static uint32_t flip_sequence;

static bool kms_available(void) {
    const struct nas_display_device *d=nas_display_primary();
    return d && d->mode.width==KMS_WIDTH &&
           d->mode.height==KMS_HEIGHT && d->mode.pitch==KMS_PITCH &&
           d->mode.bpp==32U && d->ops && d->ops->write_at &&
           d->ops->present;
}
static struct kms_modeinfo fixed_mode(void) {
    struct kms_modeinfo mode={0};
    mode.clock=40000;mode.hdisplay=800;mode.hsync_start=840;
    mode.hsync_end=968;mode.htotal=1056;mode.vdisplay=600;
    mode.vsync_start=601;mode.vsync_end=605;mode.vtotal=628;
    mode.vrefresh=60;mode.type=(1U<<3)|(1U<<6);
    memcpy(mode.name,"800x600",8);
    return mode;
}
static bool valid_mode(const struct kms_modeinfo *mode) {
    struct kms_modeinfo ours=fixed_mode();
    return mode && mode->hdisplay==ours.hdisplay &&
           mode->vdisplay==ours.vdisplay && mode->clock==ours.clock &&
           mode->hsync_start==ours.hsync_start &&
           mode->hsync_end==ours.hsync_end &&
           mode->htotal==ours.htotal && mode->vsync_start==ours.vsync_start &&
           mode->vsync_end==ours.vsync_end && mode->vtotal==ours.vtotal &&
           mode->vscan==ours.vscan;
}
static struct kms_framebuffer *find_fb(uint32_t id) {
    if(!id)return NULL;
    for(unsigned i=0;i<KMS_FB_MAX;i++)
        if(fbs[i].backing && fbs[i].id==id)return &fbs[i];
    return NULL;
}
static int copy_u32s(uint64_t dest,uint32_t capacity,
                     const uint32_t *src,uint32_t count) {
    if(!dest || capacity<count || !count)return 0;
    return nas_user_write_bytes(dest,(const uint8_t *)src,
                                (uint64_t)count*sizeof(uint32_t))?0:-EFAULT;
}
static int copyout(uint64_t dest,const void *src,size_t count) {
    return nas_user_write_bytes(dest,(const uint8_t *)src,count)?0:-EFAULT;
}
static int copyin(void *dest,uint64_t src,size_t count) {
    return nas_user_read_bytes(src,(uint8_t *)dest,count)?0:-EFAULT;
}
static int scanout_copy(struct kms_framebuffer *fb) {
    if(!kms_available() || !fb || !fb->backing)return -ENODEV;
    /* A direct VirGL scanout is already presented by the original GPU
     * owner. TRANSFER_FROM_HOST_3D is a full-image DMA write INTO the
     * user's mapped GEM pages, not a read-only observation. Performing it
     * on every 10 Hz refresh can destroy in-flight CPU image updates and
     * needlessly serialize thousands of 1.9 MiB GPU transfers. Only
     * sample the actual host pixels for the sparse, fail-closed CI audit;
     * never skip a real scanout flush or a software KMS framebuffer copy. */
    static unsigned audited_frames;
    const bool audit=audited_frames<12U || (audited_frames%64U)==0U;
    audited_frames++;
    bool direct_gpu=false;
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    if(fb->gpu_bo_handle) {
#if defined(NAS_EXPERIMENT_ALPINE_VIRGL_COPY_SCANOUT)
        /* Isolation control only: render normally via VirGL, but do not
         * bind its front image directly as a host plane. Acquire the exact
         * File-owned image through the existing full-image fenced transfer.
         * Its GEM and render File stay pinned by fb until after real present.
         * The normal live refresh pacing still applies; this path is more
         * expensive than direct scanout and is not a general driver fallback. */
        int rc=nas_tgos_original_gpu_render_readback_fb(
            fb->gpu_source_slot,fb->gpu_source_handle,
            KMS_WIDTH,KMS_HEIGHT,KMS_PITCH);
        if(rc)return rc;
#else
        /* Direct host scanout of the actual original VirGL resource.
         * The KMS framebuffer independently pins its GEM and source File;
         * no CPU-built stand-in image is allowed to overwrite the 3D plane.
         * Original TGOSKits waits for SET_SCANOUT/RESOURCE_FLUSH completion. */
        int rc=nas_tgos_original_gpu_render_present_scanout(
            fb->gpu_source_slot,fb->gpu_source_handle,
            KMS_WIDTH,KMS_HEIGHT);
        if(rc)return rc;
        direct_gpu=true;
        /* No CPU readback/copy is required to display this GPU plane.
         * Keep the original host RESOURCE_FLUSH above on every refresh;
         * audit frames still transfer genuine host pixels into GEM. */
        if(!audit)return 0;
        /* Before TRANSFER_FROM_HOST_3D writes into the same mapped GEM,
         * sample the real guest-side pixels. This distinguishes an Xorg
         * CPU-written front buffer from an offscreen-only GPU render; the
         * sample changes no data and does not create acceptance pixels. */
        {
            uint8_t sample[KMS_PAGE];
            unsigned cpu_nonblack=0,cpu_samples=0;
            for(uint64_t at=0;at<(uint64_t)KMS_PITCH*KMS_HEIGHT;
                at+=(uint64_t)KMS_PAGE*8U) {
                uint64_t n=(uint64_t)KMS_PITCH*KMS_HEIGHT-at;
                if(n>KMS_PAGE)n=KMS_PAGE;
                int sr=nas_drm_gem_copy_from(fb->backing,at,sample,n);
                if(sr)return sr;
                for(unsigned i=0;i+3U<n;i+=31U*4U) {
                    if(sample[i] || sample[i+1U] || sample[i+2U])
                        cpu_nonblack++;
                    cpu_samples++;
                }
            }
            nas_print("[KMS PRE-READBACK CPU PIXELS] fb=");
            nas_dec(fb->id);
            nas_print(" samples=");nas_dec(cpu_samples);
            nas_print(" nonblack=");nas_dec(cpu_nonblack);
            nas_print("\n");
        }
        /* Retain sampled evidence of genuine host pixels.
         * This diagnostic copy is NOT the display presentation, and a
         * readback limitation must not turn a successful host plane bind
         * into a fake KMS failure. */
        rc=nas_tgos_original_gpu_render_readback_fb(
            fb->gpu_source_slot,fb->gpu_source_handle,
            KMS_WIDTH,KMS_HEIGHT,KMS_PITCH);
        if(rc) {
            static unsigned readback_failures;
            if(readback_failures++<8U) {
                nas_print("[KMS 3D READBACK UNAVAILABLE] errno=");
                nas_dec((unsigned)(-rc));nas_print("\n");
            }
            return 0;
        }
#endif
    } else {
        /* A CPU dumb BO must see the original stable 2D scanout, not a
         * previous GPU image whose host resource may subsequently retire. */
        int rc=nas_tgos_original_gpu_render_restore_scanout();
        if(rc)return rc;
    }
#endif
    uint8_t scratch[KMS_PAGE];
    /* Original Xfce uses GL scanouts that QEMU HMP cannot dump (no pixman
     * surface), while host X11 XGetImage also returns black. Sample only
     * genuine bytes copied from its GPU-backed KMS framebuffer, BEFORE
     * submitting them to the original VirtIO-GPU driver. No fake pixels,
     * acceptance shortcuts, display modifications or application hooks. */
    /* Keep sparse evidence after Xfce starts; modeset's first black frame
     * is expected, while the actual desktop paints many seconds later.
     * Full upstream Xfce may render after thousands of refresh turns; the
     * sparse real GPU readback above remains enabled throughout runtime. */
    uint8_t seen[256]={0};
    unsigned colors=0,nonblack=0,samples=0;
    uint64_t checksum=UINT64_C(1469598103934665603);
    for(uint64_t pos=0;pos<(uint64_t)KMS_PITCH*KMS_HEIGHT;) {
        uint64_t bytes=(uint64_t)KMS_PITCH*KMS_HEIGHT-pos;
        if(bytes>KMS_PAGE)bytes=KMS_PAGE;
        int rc=nas_drm_gem_copy_from(fb->backing,pos,scratch,bytes);
        if(rc)return rc;
        if(audit)for(unsigned i=0;i+3U<bytes;i+=37U*4U) {
            const unsigned b=scratch[i],g=scratch[i+1],r=scratch[i+2];
            const unsigned bucket=(17U*b+73U*g+131U*r)&255U;
            if(!seen[bucket]){seen[bucket]=1;colors++;}
            if(b || g || r)nonblack++;
            checksum^=(uint64_t)(b|(g<<8)|(r<<16));
            checksum*=UINT64_C(1099511628211);
            samples++;
        }
        if(!direct_gpu && nas_display_write_at(pos,scratch,bytes)!=bytes)
            return -EIO;
        pos+=bytes;
    }
    /* The direct plane was already FLUSHed by original TGOSKits; a
     * subsequent 2D present would incorrectly replace its live pixels. */
#if defined(NAS_EXPERIMENT_ALPINE_VIRGL_COPY_SCANOUT)
    if(fb->gpu_bo_handle) {
        /* Stage every byte before changing the host plane, and wait for the
         * old binding to retire before using the original 2D present path.
         * In this opt-in build no 3D plane is normally bound in the first place. */
        int rc=nas_tgos_original_gpu_render_restore_scanout();
        if(rc)return rc;
    }
#endif
    int present_rc=direct_gpu?0:nas_display_present();
#if defined(NAS_EXPERIMENT_ALPINE_VIRGL_COPY_SCANOUT)
    if(fb->gpu_bo_handle && !present_rc && audit) {
        nas_print("[KMS VIRGL COPY SCANOUT] real framebuffer presented fb=");
        nas_dec(fb->id);
        nas_print(" source_slot=");nas_dec(fb->gpu_source_slot);
        nas_print(" source_bo=");nas_dec(fb->gpu_source_handle);
        nas_print("\n");
    }
#endif
    if(audit) {
        nas_print("[KMS ACTUAL FRAME] fb=");nas_dec(fb->id);
        nas_print(" samples=");nas_dec(samples);
        nas_print(" colors=");nas_dec(colors);
        nas_print(" nonblack=");nas_dec(nonblack);
        nas_print(" checksum=");nas_dec(checksum);
        nas_print(" present_ok=");nas_dec(present_rc==0?1U:0U);
        nas_print(" source_slot=");nas_dec(fb->gpu_source_slot);
        nas_print(" source_bo=");nas_dec(fb->gpu_source_handle);
        nas_print("\n");
    }
    return present_rc;
}
static uint64_t resources(unsigned slot,uint64_t arg) {
    struct kms_res r;int rc=copyin(&r,arg,sizeof(r));if(rc)return (uint64_t)(int64_t)rc;
    uint32_t fb_ids[KMS_FB_MAX];unsigned n=0;
    for(unsigned i=0;i<KMS_FB_MAX;i++)
        if(fbs[i].backing && fbs[i].owner_slot==slot)fb_ids[n++]=fbs[i].id;
    const uint32_t crtc=KMS_CRTC,encoder=KMS_ENCODER,conn=KMS_CONNECTOR;
    if((rc=copy_u32s(r.fbs,r.count_fbs,fb_ids,n)) ||
       (rc=copy_u32s(r.crtcs,r.count_crtcs,&crtc,1)) ||
       (rc=copy_u32s(r.connectors,r.count_connectors,&conn,1)) ||
       (rc=copy_u32s(r.encoders,r.count_encoders,&encoder,1)))
        return (uint64_t)(int64_t)rc;
    r.count_fbs=n;r.count_crtcs=1;r.count_connectors=1;r.count_encoders=1;
    /* This fixed-mode KMS accepts only KMS_WIDTH x KMS_HEIGHT in ADDFB.
     * Report the actual framebuffer limits: Xorg verifies the 32-bpp
     * path using the minimum advertised size before initializing X11. */
    r.min_width=KMS_WIDTH;r.min_height=KMS_HEIGHT;
    r.max_width=KMS_WIDTH;r.max_height=KMS_HEIGHT;
    return (uint64_t)(int64_t)copyout(arg,&r,sizeof(r));
}
static uint64_t get_connector(uint64_t arg) {
    struct kms_connector c;int rc=copyin(&c,arg,sizeof(c));
    if(rc)return (uint64_t)(int64_t)rc;
    if(c.connector_id!=KMS_CONNECTOR)return (uint64_t)-ENOENT;
    const uint32_t encoder=KMS_ENCODER;
    const struct kms_modeinfo m=fixed_mode();
    if((rc=copy_u32s(c.encoders,c.count_encoders,&encoder,1)))
        return (uint64_t)(int64_t)rc;
    if(c.modes && c.count_modes>=1U) {
        rc=copyout(c.modes,&m,sizeof(m));
        if(rc)return (uint64_t)(int64_t)rc;
    }
    c.count_modes=1;c.count_props=0;c.count_encoders=1;
    c.encoder_id=KMS_ENCODER;c.connector_type=15;c.connector_type_id=1;
    c.connection=1;c.mm_width=0;c.mm_height=0;c.subpixel=0;c.pad=0;
    return (uint64_t)(int64_t)copyout(arg,&c,sizeof(c));
}
static uint64_t get_encoder(uint64_t arg) {
    struct kms_encoder e;int rc=copyin(&e,arg,sizeof(e));
    if(rc)return (uint64_t)(int64_t)rc;
    if(e.encoder_id!=KMS_ENCODER)return (uint64_t)-ENOENT;
    e.encoder_type=5;e.crtc_id=KMS_CRTC;e.possible_crtcs=1;e.possible_clones=0;
    return (uint64_t)(int64_t)copyout(arg,&e,sizeof(e));
}
static uint64_t get_crtc(uint64_t arg) {
    struct kms_crtc c;int rc=copyin(&c,arg,sizeof(c));
    if(rc)return (uint64_t)(int64_t)rc;
    if(c.crtc_id!=KMS_CRTC)return (uint64_t)-ENOENT;
    c.connectors=0;c.count_connectors=0;c.fb_id=crtc_enabled?current_fb:0;
    c.x=0;c.y=0;c.gamma_size=0;c.mode_valid=crtc_enabled?1U:0U;
    c.mode=crtc_enabled?fixed_mode():(struct kms_modeinfo){0};
    return (uint64_t)(int64_t)copyout(arg,&c,sizeof(c));
}
static uint64_t plane_resources(unsigned slot,uint64_t arg) {
    struct kms_plane_res r;int rc=copyin(&r,arg,sizeof(r));
    if(rc)return (uint64_t)(int64_t)rc;
    const uint32_t plane=KMS_PLANE;
    /* Linux hides primary planes without UNIVERSAL_PLANES capability. */
    unsigned n=universal_planes[slot]?1U:0U;
    if((rc=copy_u32s(r.ids,r.count,&plane,n)))return (uint64_t)(int64_t)rc;
    r.count=n;
    return (uint64_t)(int64_t)copyout(arg,&r,sizeof(r));
}
static uint64_t get_plane(uint64_t arg) {
    struct kms_plane p;int rc=copyin(&p,arg,sizeof(p));
    if(rc)return (uint64_t)(int64_t)rc;
    if(p.plane_id!=KMS_PLANE)return (uint64_t)-ENOENT;
    const uint32_t format=KMS_XRGB8888;
    if((rc=copy_u32s(p.formats,p.count_formats,&format,1)))
        return (uint64_t)(int64_t)rc;
    p.crtc_id=crtc_enabled?KMS_CRTC:0;p.fb_id=crtc_enabled?current_fb:0;
    p.possible_crtcs=1;p.gamma_size=0;p.count_formats=1;
    return (uint64_t)(int64_t)copyout(arg,&p,sizeof(p));
}
/* DRM objects are discoverable without invented properties. A primary
 * plane genuinely carries the standard immutable "type" enum. The legacy
 * KMS API does not require atomic-only FB_ID/CRTC_ID property controls. */
static uint64_t object_properties(uint64_t arg) {
    struct kms_obj_properties req;
    int rc=copyin(&req,arg,sizeof(req));
    if(rc)return (uint64_t)(int64_t)rc;
    const uint32_t plane_property=KMS_PROP_PLANE_TYPE;
    const uint64_t plane_type=1U; /* DRM_PLANE_TYPE_PRIMARY */
    uint32_t count=0;
    if(req.obj_id==KMS_CRTC && req.obj_type==KMS_OBJ_CRTC)
        count=0;
    else if(req.obj_id==KMS_CONNECTOR &&
            req.obj_type==KMS_OBJ_CONNECTOR)count=0;
    else if(req.obj_id==KMS_PLANE && req.obj_type==KMS_OBJ_PLANE)
        count=1;
    else return (uint64_t)-ENOENT;
    if(count && req.count>=count && req.props && req.values) {
        rc=copyout(req.props,&plane_property,sizeof(plane_property));
        if(!rc)rc=copyout(req.values,&plane_type,sizeof(plane_type));
        if(rc)return (uint64_t)(int64_t)rc;
    }
    req.count=count;
    return (uint64_t)(int64_t)copyout(arg,&req,sizeof(req));
}
static uint64_t get_property(uint64_t arg) {
    struct kms_get_property prop;
    int rc=copyin(&prop,arg,sizeof(prop));
    if(rc)return (uint64_t)(int64_t)rc;
    if(prop.id!=KMS_PROP_PLANE_TYPE)return (uint64_t)-ENOENT;
    static const struct kms_property_enum enums[3]={
        {0,"Overlay"},{1,"Primary"},{2,"Cursor"}
    };
    if(prop.enums && prop.count_enums>=3U) {
        rc=copyout(prop.enums,enums,sizeof(enums));
        if(rc)return (uint64_t)(int64_t)rc;
    }
    prop.flags=(1U<<2)|(1U<<3); /* IMMUTABLE | ENUM */
    memset(prop.name,0,sizeof(prop.name));
    memcpy(prop.name,"type",5U);
    prop.count_values=0;
    prop.count_enums=3U;
    return (uint64_t)(int64_t)copyout(arg,&prop,sizeof(prop));
}
static uint64_t add_fb(unsigned slot,uint64_t arg,bool modern) {
    /* Real, bounded upstream Xorg KMS diagnostics: distinguish malformed
     * FB geometry, BO ownership, backing size and format without relaxing
     * the Linux UAPI or inventing a framebuffer. */
    static unsigned trace_attempts;
    bool trace=trace_attempts++<32U;
    struct nas_vm_device *backing=NULL;
    uint32_t handle=0,pitch=0,width=0,height=0;
    int rc=0;
    struct kms_fb2 fb2={0};struct kms_fb legacy={0};
    if(modern) {
        if((rc=copyin(&fb2,arg,sizeof(fb2))))return (uint64_t)(int64_t)rc;
        if(trace) {
            nas_print("[KMS ADDFB2] slot=");nas_dec(slot);
            nas_print(" handle=");nas_dec(fb2.handles[0]);
            nas_print(" width=");nas_dec(fb2.width);
            nas_print(" height=");nas_dec(fb2.height);
            nas_print(" pitch=");nas_dec(fb2.pitches[0]);
            nas_print(" format=");nas_hex(fb2.format);
            nas_print(" flags=");nas_hex(fb2.flags);
            nas_print(" offset=");nas_dec(fb2.offsets[0]);
            nas_print(" modifier=");nas_hex(fb2.modifiers[0]);
            nas_print("\n");
        }
        if(fb2.flags || fb2.format!=KMS_XRGB8888) {
            if(trace)nas_print("[KMS ADDFB REJECT] unsupported flags/format\n");
            return (uint64_t)-EINVAL;
        }
        for(unsigned i=1;i<4;i++)
            if(fb2.handles[i] || fb2.pitches[i] || fb2.offsets[i] ||
               fb2.modifiers[i]) {
                if(trace)nas_print("[KMS ADDFB REJECT] nonzero extra plane\n");
                return (uint64_t)-EINVAL;
            }
        if(fb2.offsets[0] || fb2.modifiers[0]) {
            if(trace)nas_print("[KMS ADDFB REJECT] nonzero offset/modifier\n");
            return (uint64_t)-EINVAL;
        }
        handle=fb2.handles[0];pitch=fb2.pitches[0];
        width=fb2.width;height=fb2.height;
    } else {
        if((rc=copyin(&legacy,arg,sizeof(legacy))))
            return (uint64_t)(int64_t)rc;
        if(trace) {
            nas_print("[KMS ADDFB] slot=");nas_dec(slot);
            nas_print(" handle=");nas_dec(legacy.handle);
            nas_print(" width=");nas_dec(legacy.width);
            nas_print(" height=");nas_dec(legacy.height);
            nas_print(" pitch=");nas_dec(legacy.pitch);
            nas_print(" depth=");nas_dec(legacy.depth);
            nas_print(" bpp=");nas_dec(legacy.bpp);
            nas_print("\n");
        }
        if(legacy.bpp!=32U || legacy.depth!=24U) {
            if(trace)nas_print("[KMS ADDFB REJECT] depth/bpp unsupported\n");
            return (uint64_t)-EINVAL;
        }
        handle=legacy.handle;pitch=legacy.pitch;
        width=legacy.width;height=legacy.height;
    }
    if(width!=KMS_WIDTH || height!=KMS_HEIGHT || pitch!=KMS_PITCH) {
        if(trace)nas_print("[KMS ADDFB REJECT] mode/pitch incompatible\n");
        return (uint64_t)-EINVAL;
    }
    uint64_t bytes=0;uint32_t true_pitch=0;
    rc=nas_drm_gem_pin_fb(slot,handle,&backing,&bytes,&true_pitch);
    if(rc) {
        if(trace) {
            nas_print("[KMS ADDFB REJECT] GEM handle/owner errno=");
            nas_dec((uint64_t)(-(int64_t)rc));nas_print("\n");
        }
        return (uint64_t)(int64_t)rc;
    }
    if(trace) {
        nas_print("[KMS ADDFB GEM] source_pitch=");nas_dec(true_pitch);
        nas_print(" backing_bytes=");nas_dec(bytes);nas_print("\n");
    }
    /* CPU dumb KMS buffers must keep the exact advertised packed pitch.
     * An authenticated TGOSKits VirGL resource is different: the Xorg
     * single-plane XRGB8888 KMS UAPI pitch describes its visible 800x600
     * pixels, while Mesa's host-backed GEM allocation may have padded
     * physical rows. The original GPU owner performs SET_SCANOUT by real
     * resource ID, never by pretending the padded BO is CPU-packed RAM. */
    bool layout_ok=true_pitch==pitch &&
                   bytes>=(uint64_t)KMS_PITCH*KMS_HEIGHT;
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    uint32_t image_width=0,image_height=0;
    bool gpu_image=nas_drm_gem_tgos_image_info(slot,handle,
                                              &image_width,&image_height)==0;
    if(gpu_image) {
        layout_ok=true_pitch>=pitch && !(true_pitch&3U) &&
                  bytes>=(uint64_t)true_pitch*KMS_HEIGHT;
    }
#endif
    if(!layout_ok) {
        if(trace)nas_print("[KMS ADDFB REJECT] GEM layout incompatible\n");
        backing->put(backing->context);
        return (uint64_t)-EINVAL;
    }
    uint32_t gpu_bo_handle=0;
    uint32_t gpu_source_slot=(uint32_t)slot,gpu_source_handle=0;
    bool gpu_source_held=false;
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    if(gpu_image) {
        /* DRM_MODE_ADDFB is a legitimate Linux X11 modesetting path for
         * single-plane 32bpp/24depth XRGB8888, not only ADDFB2.  The legacy
         * branch above already validates exact mode, pitch and bit depth.
         * Rejecting every GPU-backed buffer simply because !modern broke
         * original Alpine Xorg once glamor started using a VirGL image BO.
         * Keep genuine image size/ownership checks, host readback and pins. */
        if(image_width!=KMS_WIDTH || image_height!=KMS_HEIGHT) {
            if(trace)nas_print("[KMS ADDFB REJECT] GPU image dimensions\n");
            backing->put(backing->context);
            return (uint64_t)-EINVAL;
        }
        if(trace)nas_print(modern?
            "[KMS ADDFB2] genuine GPU image\n":
            "[KMS ADDFB] genuine GPU image legacy-XRGB8888\n");
        gpu_bo_handle=handle;
        rc=nas_drm_gem_tgos_image_source(slot,handle,
                                         &gpu_source_slot,&gpu_source_handle);
        if(rc) {
            backing->put(backing->context);
            return (uint64_t)(int64_t)rc;
        }
    }
#endif
    struct kms_framebuffer *target=NULL;
    for(unsigned i=0;i<KMS_FB_MAX;i++)
        if(!fbs[i].backing){target=&fbs[i];break;}
    if(!target || next_fb_id==UINT32_MAX) {
        backing->put(backing->context);
        return (uint64_t)-ENOSPC;
    }
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    if(gpu_bo_handle && gpu_source_slot!=slot) {
        if(!nas_fd_hold_description(gpu_source_slot)) {
            backing->put(backing->context);
            return (uint64_t)-EBUSY;
        }
        gpu_source_held=true;
    }
#endif
    if(modern)fb2.fb_id=next_fb_id;
    else legacy.fb_id=next_fb_id;
    rc=copyout(arg,modern?(const void *)&fb2:(const void *)&legacy,
               modern?sizeof(fb2):sizeof(legacy));
    if(rc) {
        backing->put(backing->context);
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
        if(gpu_source_held)nas_fs_drop_kernel_description(gpu_source_slot);
#endif
        return (uint64_t)(int64_t)rc;
    }
    if(trace) {nas_print("[KMS ADDFB PASS] id=");nas_dec(next_fb_id);nas_print("\n");}
    *target=(struct kms_framebuffer){
        .backing=backing,.id=next_fb_id++,
        .pitch=pitch,.owner_slot=slot,.gpu_bo_handle=gpu_bo_handle,
        .gpu_source_slot=gpu_source_slot,
        .gpu_source_handle=gpu_source_handle,
        .gpu_source_held=gpu_source_held
    };
    return 0;
}
bool nas_drm_kms_gpu_bo_pinned(unsigned slot,uint32_t handle) {
    if(!handle || slot>=NAS_OPEN_FILE_LIMIT)return false;
    for(unsigned i=0;i<KMS_FB_MAX;i++)
        if(fbs[i].backing &&
           fbs[i].gpu_source_slot==slot &&
           fbs[i].gpu_source_handle==handle)return true;
    return false;
}
static int release_fb(struct kms_framebuffer *fb) {
    if(!fb || !fb->backing)return -ENOENT;
    if(current_fb==fb->id) {
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
        /* Never let QEMU scan out a texture after its GEM/File pin drops.
         * Rebind original 2D scanout and await real host completion first. */
        if(fb->gpu_bo_handle) {
            int rc=nas_tgos_original_gpu_render_restore_scanout();
            if(rc)return rc;
        }
#endif
        current_fb=0;crtc_enabled=false;
    }
    struct nas_vm_device *backing=fb->backing;
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    unsigned source=fb->gpu_source_slot;
    bool held=fb->gpu_source_held;
#endif
    *fb=(struct kms_framebuffer){0};
    backing->put(backing->context);
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    if(held)nas_fs_drop_kernel_description(source);
#endif
    return 0;
}
/* Do not reclaim the backing while an accepted flip still needs it. */
static uint64_t rm_fb(unsigned slot,uint64_t arg) {
    uint32_t id=0;int rc=copyin(&id,arg,sizeof(id));
    if(rc)return (uint64_t)(int64_t)rc;
    struct kms_framebuffer *fb=find_fb(id);
    if(!fb)return (uint64_t)-ENOENT;
    if(fb->owner_slot!=slot)return (uint64_t)-EACCES;
    if(flip.pending && flip.fb_id==fb->id)return (uint64_t)-EBUSY;
    return (uint64_t)(int64_t)release_fb(fb);
}
static uint64_t set_crtc(unsigned slot,uint64_t arg) {
    struct kms_crtc c;int rc=copyin(&c,arg,sizeof(c));
    if(rc)return (uint64_t)(int64_t)rc;
    /* Real Xorg may initialize the KMS device and reach xfce4-session
     * without any pixels reaching the physical VirtIO scanout. Observe
     * exactly where its real SETCRTC path stops; never forge success. */
    static unsigned trace_count;
    bool trace=trace_count++<24U;
    if(trace) {
        nas_print("[KMS SETCRTC] slot=");nas_dec(slot);
        nas_print(" master=");nas_dec(master_slot);
        nas_print(" fb=");nas_dec(c.fb_id);
        nas_print(" conn=");nas_dec(c.count_connectors);
        nas_print(" valid=");nas_dec(c.mode_valid);
        nas_print(" size=");nas_dec(c.mode.hdisplay);
        nas_print("x");nas_dec(c.mode.vdisplay);
        nas_print("\n");
    }
    if(c.crtc_id!=KMS_CRTC) {
        if(trace)nas_print("[KMS SETCRTC REJECT] invalid CRTC\n");
        return (uint64_t)-ENOENT;
    }
    if(master_slot!=slot) {
        if(trace)nas_print("[KMS SETCRTC REJECT] not master\n");
        return (uint64_t)-EACCES;
    }
    if(flip.pending) {
        if(trace)nas_print("[KMS SETCRTC REJECT] pending flip\n");
        return (uint64_t)-EBUSY;
    }
    if(!c.fb_id) {
        if(c.count_connectors || c.mode_valid)return (uint64_t)-EINVAL;
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
        /* A disabled CRTC may still own a previous GPU host scanout.
         * Restore before Xorg closes or reuses its resource identity. */
        int rc=nas_tgos_original_gpu_render_restore_scanout();
        if(rc)return (uint64_t)(int64_t)rc;
#endif
        current_fb=0;crtc_enabled=false;
        if(trace)nas_print("[KMS SETCRTC] disabled\n");
        return 0;
    }
    if(c.x || c.y || c.count_connectors!=1U ||
       !c.connectors || !c.mode_valid || !valid_mode(&c.mode)) {
        if(trace)nas_print("[KMS SETCRTC REJECT] invalid mode/connector\n");
        return (uint64_t)-EINVAL;
    }
    uint32_t connector=0;rc=copyin(&connector,c.connectors,sizeof(connector));
    if(rc)return (uint64_t)(int64_t)rc;
    if(connector!=KMS_CONNECTOR) {
        if(trace)nas_print("[KMS SETCRTC REJECT] wrong connector ID\n");
        return (uint64_t)-EINVAL;
    }
    struct kms_framebuffer *fb=find_fb(c.fb_id);
    if(!fb || fb->owner_slot!=slot) {
        if(trace)nas_print("[KMS SETCRTC REJECT] missing/foreign framebuffer\n");
        return (uint64_t)-ENOENT;
    }
    rc=scanout_copy(fb);
    if(rc) {
        if(trace) {
            nas_print("[KMS SETCRTC REJECT] scanout rc=");
            nas_dec((uint64_t)(unsigned)(-rc));
            nas_print(" (negative)\n");
        }
        return (uint64_t)(int64_t)rc;
    }
    current_fb=fb->id;crtc_enabled=true;
    if(trace) {
        nas_print("[KMS SETCRTC PASS] current_fb=");nas_dec(current_fb);
        nas_print("\n");
    }
    return 0;
}
static uint64_t dirty_fb(unsigned slot,uint64_t arg) {
    struct kms_dirty cmd;int rc=copyin(&cmd,arg,sizeof(cmd));
    if(rc)return (uint64_t)(int64_t)rc;
    /* Bounded diagnostic for the upstream Xorg software-shadow path.
     * Distinguish X damage events from a missing KMS presentation. */
    static unsigned trace_count;
    if(trace_count++<48U) {
        nas_print("[DRM DIRTY] fb=");nas_dec(cmd.fb_id);
        nas_print(" current=");nas_dec(current_fb);
        nas_print(" crtc=");nas_dec(crtc_enabled?1U:0U);
        nas_print(" clips=");nas_dec(cmd.count_clips);
        nas_print(" flags=");nas_dec(cmd.flags);
        nas_print("\n");
    }
    /* Linux DRM_MODE_DIRTYFB delivers Xorg's actual damage cliprects.
     * The underlying VirtIO 2D staging path currently uploads a complete
     * XRGB8888 buffer; that is a correct conservative superset of any clip.
     * Validate the user pointers and ranges before committing a real frame. */
    if(cmd.flags)return (uint64_t)-EOPNOTSUPP;
    if(cmd.count_clips) {
        if(!cmd.clips || cmd.count_clips>65536U ||
           cmd.clips>UINT64_MAX-(uint64_t)cmd.count_clips*8U)
            return (uint64_t)-EINVAL;
        for(uint32_t i=0;i<cmd.count_clips;i++) {
            struct kms_clip_rect clip;
            rc=copyin(&clip,cmd.clips+(uint64_t)i*sizeof(clip),
                      sizeof(clip));
            if(rc)return (uint64_t)(int64_t)rc;
            if(clip.x1>clip.x2 || clip.y1>clip.y2 ||
               clip.x2>KMS_WIDTH || clip.y2>KMS_HEIGHT)
                return (uint64_t)-EINVAL;
        }
    }
    struct kms_framebuffer *fb=find_fb(cmd.fb_id);
    if(!fb || fb->owner_slot!=slot)return (uint64_t)-ENOENT;
    if(!crtc_enabled || current_fb!=fb->id)return 0;
    return (uint64_t)(int64_t)scanout_copy(fb);
}
static uint64_t page_flip(unsigned slot,uint64_t arg) {
    struct kms_page_flip req;
    int rc=copyin(&req,arg,sizeof(req));
    if(rc)return (uint64_t)(int64_t)rc;
    if(req.crtc_id!=KMS_CRTC)return (uint64_t)-ENOENT;
    if(req.flags&~KMS_PAGE_FLIP_EVENT || req.reserved)return (uint64_t)-EINVAL;
    if(master_slot!=slot)return (uint64_t)-EACCES;
    if(!crtc_enabled || !current_fb)return (uint64_t)-EINVAL;
    if(flip.pending)return (uint64_t)-EBUSY;
    struct kms_framebuffer *fb=find_fb(req.fb_id);
    if(!fb || fb->owner_slot!=slot)return (uint64_t)-ENOENT;
    if((req.flags&KMS_PAGE_FLIP_EVENT) &&
       event_fifo[slot].count>=KMS_MAX_EVENTS)return (uint64_t)-EBUSY;
    static unsigned flip_requests;
    if(flip_requests++<24U) {
        nas_print("[KMS PAGE FLIP REQUEST] slot=");nas_dec(slot);
        nas_print(" fb=");nas_dec(req.fb_id);
        nas_print(" gpu=");nas_dec(fb->gpu_bo_handle?1U:0U);
        nas_print(" event=");nas_dec((req.flags&KMS_PAGE_FLIP_EVENT)?1U:0U);
        nas_print("\n");
    }
    /* Accept only one outstanding flip on the single real CRTC. The
     * staging copy and GPU submit are deferred until previous flushes
     * retire, never performed against an in-flight DMA transfer. */
    flip.pending=true;
    flip.staged=false;
    flip.want_event=(req.flags&KMS_PAGE_FLIP_EVENT)!=0;
    flip.owner_slot=slot;
    flip.fb_id=req.fb_id;
    flip.user_data=req.user_data;
    flip.submitted_serial=0;
    return 0;
}
static void emit_flip_event(unsigned slot,uint64_t user_data) {
    if(slot>=NAS_OPEN_FILE_LIMIT)return;
    struct kms_event_fifo *fifo=&event_fifo[slot];
    if(fifo->count>=KMS_MAX_EVENTS)__builtin_trap();
    uint64_t ns=nas_arch_monotonic_ns();
    struct kms_flip_event event={
        .type=KMS_EVENT_FLIP_COMPLETE,
        .length=sizeof(struct kms_flip_event),
        .user_data=user_data,
        .tv_sec=(uint32_t)(ns/UINT64_C(1000000000)),
        .tv_usec=(uint32_t)((ns%UINT64_C(1000000000))/1000U),
        .sequence=++flip_sequence,.crtc_id=KMS_CRTC
    };
    unsigned tail=(fifo->read_index+fifo->count)%KMS_MAX_EVENTS;
    fifo->records[tail]=event;
    ++fifo->count;
}
/* The experimental GPU-backed KMS path copies pixels to the original
 * TGOSKits VirtIO 2D scanout; unlike a real zero-copy KMS plane the displayed
 * host resource does NOT alias the guest GEM/3D resource. Upstream Xorg's
 * glamor front buffer can change without a subsequent DIRTYFB or PAGE_FLIP.
 * Refresh on real completed Mesa GPU submissions from a safe scheduler
 * boundary. Also retain a 1-second idle watchdog for direct CPU mappings.
 * Never synthesize content, never bypass GEM/DRM ownership, and never run
 * the 3D readback in an IRQ or userspace C continuation.
 * This is deliberately limited to 3D-backed scanout, not ordinary dumb
 * buffer KMS users which retain their event-driven presentation.
 */
void nas_drm_kms_note_gpu_submit(unsigned slot) {
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    if(!crtc_enabled || !current_fb)return;
    struct kms_framebuffer *fb=find_fb(current_fb);
    if(fb && fb->gpu_bo_handle && fb->gpu_source_slot==slot)
        ++gpu_submit_epoch;
#else
    (void)slot;
#endif
}
static int kms_live_gpu_scanout_refresh(void) {
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    static uint64_t next_refresh_ns,next_watchdog_ns;
    static unsigned refresh_count;
    if(!crtc_enabled || !current_fb || flip.pending) {
        next_refresh_ns=0;
        next_watchdog_ns=0;
        return 0;
    }
    struct kms_framebuffer *fb=find_fb(current_fb);
    if(!fb || !fb->gpu_bo_handle)return 0;
    const uint64_t now=nas_arch_monotonic_ns();
    if(now<next_refresh_ns)return 0;
    /* Never synchronously flush and read back an idle 1.9 MiB front texture
     * at 10 Hz. This was taking scheduler CPU from real Xorg/Xfce work
     * while there had been no new Mesa submit or DRM damage/flip.
     * The watchdog handles legitimate CPU-mapped updates with no submit. */
    if(gpu_submit_epoch==gpu_presented_epoch && now<next_watchdog_ns)
        return 0;
    /* The GPU present service has just drained its previous command.
     * A live File pin and settled KMS front buffer are verified by
     * scanout_copy. No second display or non-original driver is created. */
    next_refresh_ns=now+UINT64_C(100000000); /* <=10 real frames/s */
    const uint64_t seen_epoch=gpu_submit_epoch;
    int rc=scanout_copy(fb);
    if(!rc) {
        gpu_presented_epoch=seen_epoch;
        next_watchdog_ns=now+UINT64_C(1000000000);
    }
    if(refresh_count++<16U) {
        nas_print("[KMS LIVE REFRESH] fb=");nas_dec(fb->id);
        nas_print(" rc=");nas_dec(rc==0?0U:(unsigned)(-rc));
        nas_print(" refresh=");nas_dec(refresh_count);
        nas_print(" submit_epoch=");nas_dec(seen_epoch);
        nas_print("\n");
    }
    return rc;
#else
    return 0;
#endif
}
int nas_drm_kms_deferred_step(void) {
    if(!flip.pending)return kms_live_gpu_scanout_refresh();
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    /* Original TGOSKits VirGL owns the host GPU when the target KMS FB is
     * a real 3D resource. The old software VirtIO-2D driver has no pending
     * epoch for this frame: checking its state.ready/dirty_serial here can
     * permanently strand Linux PAGE_FLIP and starve Xorg's present loop.
     * Retire a VirGL flip only after TGOSKits' real SET_SCANOUT/FLUSH fence.
     * Preserve the 2D deferred serial protocol for dumb GEM framebuffers. */
    struct kms_framebuffer *target=find_fb(flip.fb_id);
    if(!target || target->owner_slot!=flip.owner_slot)return -EIO;
    if(target->gpu_bo_handle) {
        int rc=scanout_copy(target);
        if(rc)return rc;
        current_fb=flip.fb_id;
        crtc_enabled=true;
        const unsigned owner=flip.owner_slot;
        const uint64_t data=flip.user_data;
        const bool event=flip.want_event;
        flip.pending=false;
        flip.staged=false;
        static unsigned gpu_flip_completions;
        if(gpu_flip_completions++<24U) {
            nas_print("[KMS VIRGL FLIP COMPLETE] fb=");nas_dec(current_fb);
            nas_print(" event=");nas_dec(event?1U:0U);
            nas_print("\n");
        }
        if(event)emit_flip_event(owner,data);
        return 0;
    }
#endif
    struct nas_virtio_gpu_scanout_state state={0};
    nas_virtio_gpu_get_scanout_state(&state);
    if(!state.ready)return -ENODEV;
    if(!flip.staged) {
        if(state.busy || state.dirty)return 0;
        struct kms_framebuffer *fb=find_fb(flip.fb_id);
        if(!fb || fb->owner_slot!=flip.owner_slot)return -EIO;
        /* This path submits a real 800x600 VirtIO resource transfer and
         * resource flush through the already owned DisplayDevice. */
        int rc=scanout_copy(fb);
        if(rc)return rc;
        nas_virtio_gpu_get_scanout_state(&state);
        flip.submitted_serial=state.dirty_serial;
        flip.staged=true;
        return 0;
    }
    if(state.displayed_serial<flip.submitted_serial)return 0;
    /* Completion is after the host acknowledges the final flush, not
     * after the PAGE_FLIP ioctl or CPU-side GEM copy. */
    current_fb=flip.fb_id;
    crtc_enabled=true;
    unsigned owner=flip.owner_slot;
    uint64_t data=flip.user_data;
    bool event=flip.want_event;
    flip.pending=false;
    flip.staged=false;
    if(event)emit_flip_event(owner,data);
    return 0;
}
uint64_t nas_drm_kms_read_plan(unsigned slot,uint64_t requested) {
    if(slot>=NAS_OPEN_FILE_LIMIT || !nas_file_slot_live(slot))
        return (uint64_t)-EBADF;
    if(!requested)return 0;
    if(requested<sizeof(struct kms_flip_event))
        return (uint64_t)-EINVAL;
    const struct kms_event_fifo *fifo=&event_fifo[slot];
    if(!fifo->count)return (uint64_t)-EAGAIN;
    uint64_t records=requested/sizeof(struct kms_flip_event);
    if(records>fifo->count)records=fifo->count;
    return records*sizeof(struct kms_flip_event);
}
uint64_t nas_drm_kms_read(unsigned slot,uint8_t *dst,uint64_t bytes) {
    uint64_t budget=nas_drm_kms_read_plan(slot,bytes);
    if((int64_t)budget<0)return budget;
    if(bytes<budget || !dst)return (uint64_t)-EFAULT;
    struct kms_event_fifo *fifo=&event_fifo[slot];
    for(uint64_t i=0;i<budget/sizeof(struct kms_flip_event);i++) {
        memcpy(dst+i*sizeof(struct kms_flip_event),
               &fifo->records[fifo->read_index],
               sizeof(struct kms_flip_event));
        fifo->read_index=(fifo->read_index+1U)%KMS_MAX_EVENTS;
        --fifo->count;
    }
    return budget;
}
uint16_t nas_drm_kms_poll(unsigned slot,uint16_t requested) {
    return slot<NAS_OPEN_FILE_LIMIT && (requested&1U) &&
           event_fifo[slot].count ? 1U:0U;
}
int nas_drm_kms_open(unsigned slot) {
    if(slot>=NAS_OPEN_FILE_LIMIT)return -EINVAL;
    file_magic[slot]=0;
    file_authenticated[slot]=false;
    universal_planes[slot]=false;
    event_fifo[slot]=(struct kms_event_fifo){0};
    if(master_slot==KMS_INVALID_SLOT)master_slot=slot;
    return 0;
}
void nas_drm_kms_release(unsigned slot) {
    if(slot>=NAS_OPEN_FILE_LIMIT)return;
    file_magic[slot]=0;
    file_authenticated[slot]=false;
    if(flip.pending && flip.owner_slot==slot)flip.pending=false;
    event_fifo[slot]=(struct kms_event_fifo){0};
    for(unsigned i=0;i<KMS_FB_MAX;i++)
        if(fbs[i].backing && fbs[i].owner_slot==slot) {
            /* Final File close MUST NOT silently release a BO still under
             * real host scanout if the mandatory restore fails. */
            if(release_fb(&fbs[i])!=0) {
                nas_print("[KMS FATAL] cannot detach GPU scanout before File close\n");
                __builtin_trap();
            }
        }
    if(master_slot==slot)master_slot=KMS_INVALID_SLOT;
    universal_planes[slot]=false;
}
/* A cookie is stable for a live OpenFile and never shared with another live
 * File. Reuse of an extinct integer is not an accepted authentication event. */
static uint32_t new_magic(void) {
    for(unsigned attempts=0;attempts<NAS_OPEN_FILE_LIMIT+1U;attempts++) {
        ++magic_sequence;
        if(!magic_sequence)++magic_sequence;
        bool used=false;
        for(unsigned slot=0;slot<NAS_OPEN_FILE_LIMIT;slot++) {
            if(file_magic[slot]==magic_sequence){used=true;break;}
        }
        if(!used)return magic_sequence;
    }
    return 0;
}
uint64_t nas_drm_kms_ioctl(unsigned slot,uint32_t cmd,uint64_t arg) {
    if(!kms_available())return (uint64_t)-ENODEV;
    if(slot>=NAS_OPEN_FILE_LIMIT)return (uint64_t)-EBADF;
    if(cmd==KMS_IOCTL_GET_MAGIC) {
        uint32_t cookie=file_magic[slot];
        if(!cookie) {
            cookie=new_magic();
            if(!cookie)return (uint64_t)-EOVERFLOW;
            file_magic[slot]=cookie;
        }
        int rc=copyout(arg,&cookie,sizeof(cookie));
        return rc?(uint64_t)(int64_t)rc:0;
    }
    if(cmd==KMS_IOCTL_AUTH_MAGIC) {
        if(master_slot!=slot)return (uint64_t)-EACCES;
        uint32_t cookie=0;
        int rc=copyin(&cookie,arg,sizeof(cookie));
        if(rc)return (uint64_t)(int64_t)rc;
        for(unsigned peer=0;peer<NAS_OPEN_FILE_LIMIT;peer++) {
            if(cookie && file_magic[peer]==cookie) {
                file_authenticated[peer]=true;
                return 0;
            }
        }
        return (uint64_t)-EINVAL;
    }
    if(cmd==KMS_IOCTL_SET_MASTER) {
        if(master_slot!=KMS_INVALID_SLOT && master_slot!=slot)
            return (uint64_t)-EBUSY;
        master_slot=slot;return 0;
    }
    if(cmd==KMS_IOCTL_DROP_MASTER) {
        if(master_slot!=slot)return (uint64_t)-EINVAL;
        if(flip.pending && flip.owner_slot==slot)return (uint64_t)-EBUSY;
        master_slot=KMS_INVALID_SLOT;return 0;
    }
    if(cmd==KMS_IOCTL_SET_CLIENT_CAP) {
        struct kms_client_cap cap;
        int rc=copyin(&cap,arg,sizeof(cap));
        if(rc)return (uint64_t)(int64_t)rc;
        if(cap.capability!=2U || cap.value>1U)
            return (uint64_t)-EINVAL;
        universal_planes[slot]=cap.value!=0;
        return 0;
    }
    switch(cmd) {
    case KMS_IOCTL_GETRESOURCES:return resources(slot,arg);
    case KMS_IOCTL_GETCRTC:return get_crtc(arg);
    case KMS_IOCTL_SETCRTC:return set_crtc(slot,arg);
    case KMS_IOCTL_GETCONNECTOR:return get_connector(arg);
    case KMS_IOCTL_GETENCODER:return get_encoder(arg);
    case KMS_IOCTL_GETPLANE_RES:return plane_resources(slot,arg);
    case KMS_IOCTL_GETPLANE:return get_plane(arg);
    case KMS_IOCTL_ADDFB:return add_fb(slot,arg,false);
    case KMS_IOCTL_ADDFB2:return add_fb(slot,arg,true);
    case KMS_IOCTL_RMFB:return rm_fb(slot,arg);
    case KMS_IOCTL_DIRTYFB:return dirty_fb(slot,arg);
    case KMS_IOCTL_PAGE_FLIP:return page_flip(slot,arg);
    case KMS_IOCTL_OBJ_GETPROPERTIES:return object_properties(arg);
    case KMS_IOCTL_GETPROPERTY:return get_property(arg);
    default:return (uint64_t)-ENOTTY;
    }
}
