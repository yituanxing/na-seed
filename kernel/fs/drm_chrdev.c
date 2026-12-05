/* Linux DRM primary character device. Device discovery is owned by the
 * common chrdev registry; VirtIO GPU remains the sole hardware owner.
 * Keep user pointers and Linux ioctl wire structs out of the GPU driver.
 * Do not claim unimplemented GEM/KMS capabilities merely to start Weston. */
#include "drm_chrdev.h"
#include "drm_gem.h"
#include "drm_kms.h"
#include "syscall.h"
#include "io.h"
#include "eventfd.h"
#include "../drivers/core/chrdev.h"
#include "../drivers/display/virtio_gpu.h"
#include "../fd.h"
#include "../task.h"
#include "../errno.h"
#include "../mm/usercopy.h"
#include "../mm/heap.h"
#include "../lib/string.h"
#include "../drivers/serial.h"
#include <stdint.h>
#include <stddef.h>

#if defined(NAS_EXPERIMENT_TGOS_DRM_FFI)
/* The source of this symbol is ORIGINAL TGOSKits DRM code called through
 * a Rust/C staticlib bridge, not a self-written alternate DRM driver. */
extern int nas_tgos_drm_check_original_abi(void);
#endif

#define NAS_DRM_IOCTL_VERSION UINT32_C(0xc0406400)
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
/* Exact Linux UAPI ioctl numbers: /uapi/drm/virtgpu_drm.h.
 * Only original GPU capset discovery is implemented. There is deliberately
 * no fake GEM, EXECBUFFER, KMS or OpenGL 3D advertising. */
#define NAS_DRM_IOCTL_PRIME_HANDLE_TO_FD UINT32_C(0xc00c642d)
#define NAS_DRM_IOCTL_PRIME_FD_TO_HANDLE UINT32_C(0xc00c642e)
#define NAS_DRM_PRIME_CLOEXEC 1U
#define NAS_DRM_PRIME_RDWR 2U
#define NAS_DRM_IOCTL_VIRTGPU_MAP UINT32_C(0xc0106441)
#define NAS_DRM_IOCTL_VIRTGPU_EXECBUFFER UINT32_C(0xc0406442)
#define NAS_DRM_IOCTL_VIRTGPU_WAIT UINT32_C(0xc0086448)
#define NAS_TGOS_MAX_RENDER_COMMAND (1024U*1024U)
/* The genuine TGOS per-File BO count is shared with GEM (drm_gem.h).
 * BO handles 1..4096 map to distinct 16-bit low host-resource IDs. */
#define NAS_DRM_IOCTL_VIRTGPU_RESOURCE_CREATE UINT32_C(0xc0386444)
#define NAS_DRM_IOCTL_VIRTGPU_RESOURCE_INFO UINT32_C(0xc0106445)
#define NAS_DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST UINT32_C(0xc02c6446)
#define NAS_DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST UINT32_C(0xc02c6447)
#define NAS_DRM_IOCTL_VIRTGPU_GETPARAM UINT32_C(0xc0106443)
#define NAS_DRM_IOCTL_VIRTGPU_GET_CAPS UINT32_C(0xc0186449)
#define NAS_TGOS_MAX_CAPSET_BYTES 65536U
extern unsigned nas_tgos_original_gpu_active(void);
extern unsigned nas_tgos_original_gpu_scanout_active(void);
extern int nas_tgos_original_gpu_render_open(uint32_t slot);
extern int nas_tgos_original_gpu_render_close(uint32_t slot);
extern int nas_tgos_original_gpu_render_exec(uint32_t slot,
                 const uint8_t *command,size_t bytes,
                 const uint32_t *handles,size_t handle_count);
extern int nas_tgos_original_gpu_render_wait(uint32_t slot,
                                              uint32_t handle,uint32_t flags);
struct nas_drm_virtgpu_resource_create;
extern int nas_tgos_original_gpu_render_resource_create(uint32_t slot,
                  const struct nas_drm_virtgpu_resource_create *request,
                  uint32_t *handle,uint32_t *resource);
extern int nas_tgos_original_gpu_render_resource_info(uint32_t slot,
                   uint32_t handle,uint32_t *resource,uint32_t *size);
extern int nas_tgos_original_gpu_render_resource_close(uint32_t slot,uint32_t handle);
struct nas_drm_virtgpu_transfer;
extern int nas_tgos_original_gpu_render_transfer(uint32_t slot,
                   const struct nas_drm_virtgpu_transfer *request,uint32_t to_host);
extern int nas_tgos_original_gpu_get_param(uint64_t param,uint64_t *value);
extern int nas_tgos_original_gpu_get_caps(uint32_t id,uint32_t version,
                                          uint8_t *out,size_t size,size_t *written);
#endif
#define NAS_DRM_IOCTL_GET_CAP UINT32_C(0xc010640c)
#define NAS_DRM_IOCTL_GEM_CLOSE UINT32_C(0x40086409)
#define NAS_DRM_IOCTL_MODE_CREATE_DUMB UINT32_C(0xc02064b2)
#define NAS_DRM_IOCTL_MODE_MAP_DUMB UINT32_C(0xc01064b3)
#define NAS_DRM_IOCTL_MODE_DESTROY_DUMB UINT32_C(0xc00464b4)

/* Native Linux LP64 UAPI; checked independently of the compiler's padding. */
struct nas_drm_version {
    int32_t major,minor,patchlevel;
    uint32_t padding;
    uint64_t name_len,name,date_len,date,desc_len,desc;
};
struct nas_drm_get_cap {uint64_t capability,value;};
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
struct nas_drm_prime_handle {
    uint32_t handle,flags;
    int32_t fd;
};
_Static_assert(sizeof(struct nas_drm_prime_handle)==12U,
               "Linux DRM PRIME ioctl ABI");
#endif
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
/* Exact pinned TGOSKits axdrm VirtGPU UAPI field order and LP64 size. */
struct nas_drm_virtgpu_execbuffer {
    uint32_t flags,size;
    uint64_t command,bo_handles;
    uint32_t num_bo_handles;
    int32_t fence_fd;
    uint32_t ring_idx,syncobj_stride,num_in_syncobjs,num_out_syncobjs;
    uint64_t in_syncobjs,out_syncobjs;
};
_Static_assert(sizeof(struct nas_drm_virtgpu_execbuffer)==64U,
               "Linux virtgpu EXECBUFFER LP64 ABI");
struct nas_drm_virtgpu_wait {
    uint32_t handle,flags;
};
_Static_assert(sizeof(struct nas_drm_virtgpu_wait)==8U,
               "Linux VirtGPU WAIT LP64 ABI");
struct nas_drm_virtgpu_map {
    uint64_t offset;
    uint32_t handle,pad;
};
_Static_assert(sizeof(struct nas_drm_virtgpu_map)==16U,
               "Linux VirtGPU MAP LP64 ABI");
struct nas_drm_virtgpu_resource_create {
    uint32_t target,format,bind,width,height,depth,array_size,last_level;
    uint32_t nr_samples,flags,bo_handle,res_handle,size,stride;
};
struct nas_drm_virtgpu_box {uint32_t x,y,z,w,h,d;};
struct nas_drm_virtgpu_transfer {
    uint32_t bo_handle;
    struct nas_drm_virtgpu_box box;
    uint32_t level,offset,stride,layer_stride;
};
_Static_assert(sizeof(struct nas_drm_virtgpu_transfer)==44U,
               "Linux VirtGPU TRANSFER 3D LP64 ABI");
struct nas_drm_virtgpu_resource_info {
    uint32_t bo_handle,res_handle,size,blob_mem;
};
_Static_assert(sizeof(struct nas_drm_virtgpu_resource_create)==56U,
               "Linux VirtGPU RESOURCE_CREATE LP64 ABI");
_Static_assert(sizeof(struct nas_drm_virtgpu_resource_info)==16U,
               "Linux VirtGPU RESOURCE_INFO LP64 ABI");
struct nas_drm_virtgpu_getparam {uint64_t param,value;};
struct nas_drm_virtgpu_get_caps {
    uint32_t cap_set_id,cap_set_ver;
    uint64_t addr;
    uint32_t size,pad;
};
_Static_assert(sizeof(struct nas_drm_virtgpu_getparam)==16U,
               "Linux virtgpu GETPARAM LP64 ABI");
_Static_assert(sizeof(struct nas_drm_virtgpu_get_caps)==24U,
               "Linux virtgpu GET_CAPS LP64 ABI");
#endif
struct nas_drm_mode_create_dumb {
    uint32_t height,width,bpp,flags,handle,pitch;
    uint64_t size;
};
struct nas_drm_mode_map_dumb {uint32_t handle,pad;uint64_t offset;};
struct nas_drm_mode_destroy_dumb {uint32_t handle;};
struct nas_drm_gem_close {uint32_t handle,pad;};
_Static_assert(sizeof(struct nas_drm_version)==64U,"DRM LP64 version");
_Static_assert(sizeof(struct nas_drm_get_cap)==16U,"DRM get_cap");
_Static_assert(sizeof(struct nas_drm_mode_create_dumb)==32U,"DRM dumb create");
_Static_assert(sizeof(struct nas_drm_mode_map_dumb)==16U,"DRM dumb map");
_Static_assert(sizeof(struct nas_drm_mode_destroy_dumb)==4U,"DRM dumb destroy");
_Static_assert(sizeof(struct nas_drm_gem_close)==8U,"DRM GEM close");

static bool drm_present(unsigned unit) {
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    return nas_tgos_original_gpu_active()!=0U &&
           (unit==128U ||
            (unit==0U && nas_tgos_original_gpu_scanout_active()!=0U));
#else
    return unit==0U && nas_virtio_gpu_count()!=0U;
#endif
}
static int drm_file_open(unsigned slot,unsigned unit) {
    if(!drm_present(unit))return -ENODEV;
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    if(unit==128U)
        return nas_tgos_original_gpu_render_open((uint32_t)slot);
    /* The real primary and render nodes are the SAME original TGOS GPU.
     * Mesa/Weston may submit real VirGL on the primary fd used for modeset.
     * Keep one per-open-file upstream GPU context while KMS owns its master,
     * framebuffer and page-flip state independently. */
    int rc=nas_drm_kms_open(slot);
    if(!rc)rc=nas_tgos_original_gpu_render_open((uint32_t)slot);
    if(rc)nas_drm_kms_release(slot);
    /* A valid global File slot can be 128..255. Report actual slot and
     * upstream errno to distinguish capacity faults from DRM UAPI bugs.
     * Bounded trace, no fabricated successful open or GPU operation. */
    static unsigned primary_open_trace;
    if(primary_open_trace++<24U || rc) {
        nas_print("[TGOS DRM PRIMARY OPEN] slot=");nas_dec(slot);
        nas_print(" rc=");nas_dec((uint64_t)(rc<0?-rc:rc));
        nas_print(rc?" failed\n":" pass\n");
    }
    return rc;
#else
    return nas_drm_kms_open(slot);
#endif
}
static const struct nas_chrdev_provider drm_provider={
    .name="linux-drm-primary",.open=drm_file_open
};
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
/* This is the live Rust GPU owner, not a card0 alias or a second driver.
 * Only the explicit feature-gated experimental kernel publishes this node. */
static struct nas_chrdev_node render_node={
    .path="/dev/dri/renderD128",
    .info={
        .fd_kind=FD_DRM,.unit=128,.dev=2,.ino=3061,
        .rdev=(226U<<8)|128U,.mode=0020600U
    },
    .present=drm_present,.provider=&drm_provider
};
static bool render_file(unsigned slot) {
    return slot<NAS_OPEN_FILE_LIMIT &&
           nas_open_files[slot].chrdev_node==&render_node;
}
/* Vendor commands are allowed on the GPU's primary fd too, as on Linux.
 * Do not forward KMS, GEM_CLOSE or unrelated ioctls through this path. */
static bool tgos_virtgpu_vendor_ioctl(uint64_t request) {
    switch(request) {
    case NAS_DRM_IOCTL_VIRTGPU_EXECBUFFER:
    case NAS_DRM_IOCTL_VIRTGPU_WAIT:
    case NAS_DRM_IOCTL_VIRTGPU_MAP:
    case NAS_DRM_IOCTL_VIRTGPU_RESOURCE_CREATE:
    case NAS_DRM_IOCTL_VIRTGPU_RESOURCE_INFO:
    case NAS_DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST:
    case NAS_DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST:
    case NAS_DRM_IOCTL_VIRTGPU_GETPARAM:
    case NAS_DRM_IOCTL_VIRTGPU_GET_CAPS:
        return true;
    default:
        return false;
    }
}
bool nas_drm_tgos_render_busy(void) {
    return render_node.pins!=0U;
}
#endif
static struct nas_chrdev_node drm_node={
    .path="/dev/dri/card0",
    .info={
        .fd_kind=FD_DRM,.unit=0,.dev=2,.ino=3060,
        .rdev=(226U<<8),.mode=0020600U
    },
    .present=drm_present,.provider=&drm_provider
};
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
bool nas_drm_tgos_card_busy(void) {return drm_node.pins!=0U;}
#endif
int nas_drm_chrdev_init(void) {
#if defined(NAS_EXPERIMENT_TGOS_DRM_FFI)
    /* This opt-in experiment must execute real original upstream Rust
     * symbols IN the NaSeed kernel. Refuse DRM publication on mismatch.
     * It does not provide a new GPU owner, render node or 3D ioctl. */
    int abi_rc=nas_tgos_drm_check_original_abi();
    if(abi_rc) {
        nas_print("[TGOS ORIGINAL DRM ABI FAIL]\n");
        return abi_rc;
    }
    /* Emitted AFTER the native C code has called and verified the actual
     * original TGOSKits DRM FOURCC and DRM-KAPI provider-slot functions. */
    nas_print("[TGOS ORIGINAL DRM ABI PASS]\n");
#endif
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    /* Both nodes are on one ORIGINAL TGOSKits PCI GPU owner. card0 is
     * published only once real Rust SET_SCANOUT/DisplayDevice is live.
     * If either publication fails, leave no phantom device behind. */
    int rc=nas_chrdev_node_register(&render_node);
    if(rc)return rc;
    rc=nas_chrdev_node_register(&drm_node);
    if(rc)(void)nas_chrdev_node_unregister(&render_node);
    return rc;
#else
    return nas_chrdev_node_register(&drm_node);
#endif
}
static int copy_string(uint64_t user_addr,uint64_t capacity,
                       const char *text,uint64_t length) {
    if(!user_addr || !capacity || !length)return 0;
    uint64_t count=capacity<length?capacity:length;
    return nas_user_write_bytes(user_addr,(const uint8_t *)text,count) ?
           0:-EFAULT;
}
static uint64_t drm_version(uint64_t user_arg,bool is_render) {
    struct nas_drm_version version;
    if(!nas_user_read_bytes(user_arg,(uint8_t *)&version,sizeof(version)))
        return (uint64_t)-EFAULT;
    /* Linux virtio_gpu exposes the original driver name used by libdrm.
     * The date field is intentionally empty: no invented upstream date. */
    static const char name[]="virtio_gpu";
    /* Linux's virtio_gpu DRM driver reports DRIVER_DATE "0" in this UAPI.
     * Do not return an absent date for an existing driver ABI field: some
     * original libdrm/Xorg versions treat it as a required C string. */
    static const char driver_date[]="0";
    static const char description[]="VirtIO GPU 2D";
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    static const char render_description[]=
        "TGOSKits VirtIO-GPU / live VirGL capset (GEM/exec not wired)";
    const char *desc=is_render?render_description:description;
    const uint64_t desc_len=is_render?(sizeof(render_description)-1U):
                                   (sizeof(description)-1U);
#else
    (void)is_render;
    const char *desc=description;
    const uint64_t desc_len=sizeof(description)-1U;
#endif
    int rc=copy_string(version.name,version.name_len,
                       name,sizeof(name)-1U);
    if(!rc)rc=copy_string(version.date,version.date_len,
                          driver_date,sizeof(driver_date)-1U);
    if(!rc)rc=copy_string(version.desc,version.desc_len,desc,desc_len);
    if(rc)return (uint64_t)(int64_t)rc;
    version.major=0;
    version.minor=1;
    version.patchlevel=0;
    version.name_len=sizeof(name)-1U;
    version.date_len=sizeof(driver_date)-1U;
    version.desc_len=desc_len;
    bool written=nas_user_write_bytes(user_arg,
                                       (const uint8_t *)&version,sizeof(version));
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    static unsigned version_trace;
    if(version_trace++<20U) {
        nas_print("[TGOS DRM VERSION] name_capacity=");
        nas_dec(version.name_len);
        nas_print(" name_ptr=");nas_hex(version.name);
        nas_print(" returned=");nas_dec(written?0U:(uint64_t)EFAULT);
        nas_print("\n");
    }
#endif
    return written?0:(uint64_t)-EFAULT;
}
static uint64_t drm_cap(uint64_t user_arg,bool is_render) {
    struct nas_drm_get_cap cap;
    if(!nas_user_read_bytes(user_arg,(uint8_t *)&cap,sizeof(cap)))
        return (uint64_t)-EFAULT;
    /* Report the actual GEM allocation and completion-clock semantics.
     * PAGE_FLIP events use the architecture's monotonic nanosecond clock. */
    switch(cap.capability) {
    case 0x01U: /* DRM_CAP_DUMB_BUFFER: Boolean, never a PRIME bitmask. */
        /* Only card0 owns CPU dumb GEM and modesetting; renderD128 does not. */
        cap.value=is_render?0U:1U;
        break;
    case 0x05U: /* DRM_CAP_PRIME: IMPORT=1 | EXPORT=2. */
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
        /* The real imported TGOSKits GPU owner handles PRIME on both nodes.
         * Never copy this capability into unrelated DRM_GET_CAP queries. */
        cap.value=3U;
#else
        cap.value=0U;
#endif
        break;
    case 0x06U: /* DRM_CAP_TIMESTAMP_MONOTONIC */
        cap.value=1U;
        break;
    case 0x04U: /* DRM_CAP_DUMB_PREFER_SHADOW */
        /* Our dumb GEM is CPU RAM; every displayed KMS frame is copied
         * through original TGOSKits VirtIO-GPU's 2D staging/flush path,
         * NOT directly scanned out from the user's mapped dumb BO.
         * Linux's truthful hint tells Xorg modesetting to use its native
         * ShadowFB/damage-to-KMS path when glamor/EGL is unavailable.
         * Original VirGL-backed images still use the GPU BO/PRIME path.
         * The previous zero suppressed Xorg ShadowFB on AArch64 Void,
         * leaving a black desktop despite live Xfce/Thunar processes. */
        cap.value=is_render?0U:1U;
        break;
    case 0x02U: /* DRM_CAP_VBLANK_HIGH_CRTC */
    case 0x03U: /* DRM_CAP_DUMB_PREFERRED_DEPTH */
    case 0x07U: /* DRM_CAP_ASYNC_PAGE_FLIP */
    case 0x10U: /* DRM_CAP_ADDFB2_MODIFIERS */
    case 0x11U: /* DRM_CAP_PAGE_FLIP_TARGET */
    case 0x12U: /* DRM_CAP_CRTC_IN_VBLANK_EVENT */
    case 0x13U: /* DRM_CAP_SYNCOBJ */
    case 0x14U: /* DRM_CAP_SYNCOBJ_TIMELINE */
        cap.value=0U;
        break;
    case 0x08U: /* DRM_CAP_CURSOR_WIDTH */
    case 0x09U: /* DRM_CAP_CURSOR_HEIGHT */
        /* The native DRM facade does not expose hardware-cursor ioctls.
         * Reporting successful capabilities with zero-size cursors makes
         * upstream Xorg allocate a zero-byte cursor BO and dereference NULL
         * during drmmode_map_cursor_bos. Unsupported caps must fail, so
         * libdrm/Xorg retain their standard fallback dimensions. */
        return (uint64_t)-EINVAL;
    default:
        return (uint64_t)-EINVAL;
    }
    return nas_user_write_bytes(user_arg,(const uint8_t *)&cap,
                                sizeof(cap))?0:(uint64_t)-EFAULT;
}
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
/* Linux virtgpu GETPARAM carries a u64 user pointer to a C int,
 * NOT to a u64-sized result (as upstream TGOSKits ioctl_getparam proves).
 * Copying eight bytes corrupts the adjacent userspace object. */
static uint64_t render_getparam(uint64_t arg) {
    struct nas_drm_virtgpu_getparam req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    if(!req.value || !nas_user_prepare_write(req.value,sizeof(uint32_t)))
        return (uint64_t)-EFAULT;
    uint64_t original_value=0;
    int rc=nas_tgos_original_gpu_get_param(req.param,&original_value);
    /* Trace real Mesa's VirtGPU feature negotiation without changing any
     * returned feature bit. A failed query or missing capset can prevent
     * GBM/DRI loading long before any render ioctl is submitted. */
    static unsigned getparam_trace;
    if(getparam_trace++<48U || rc) {
        nas_print("[TGOS VIRTGPU GETPARAM] param=");
        nas_dec(req.param);
        nas_print(" rc=");nas_dec(rc<0?(uint64_t)(-(int64_t)rc):0U);
        nas_print(" value=");nas_hex(original_value);
        nas_print("\n");
    }
    if(rc)return (uint64_t)(int64_t)rc;
    /* Match Linux's 32-bit result, including the capset-ID mask truncation. */
    uint32_t value=(uint32_t)original_value;
    return nas_user_write_bytes(req.value,(const uint8_t *)&value,
                                sizeof(value))?0:(uint64_t)-EFAULT;
}
/* Linux VirtGPU EXECBUFFER UAPI is unchanged: user pointers are copied to
 * bounded kernel-owned buffers BEFORE calling the original Rust GPU owner.
 * This is the real Mesa-encoded VirGL byte stream, NOT a NaSeed encoder.
 * Unsupported fence-fd, syncobj and ring modes fail explicitly.
 * The TGOSKits control queue performs the real GPU submit+fence wait.
 */
/* The original GPU driver completes the real host fence before returning.
 * For the current synchronous experimental API, expose a *signaled* and
 * pollable NaSeed eventfd AFTER that completion for FENCE_FD_OUT. This is
 * not a complete Linux sync_file implementation (cross-device fence import
 * and dma_resv still need the original upstream axdrm/kdrm-core services).
 * Never report completion before QEMU has actually retired the fence. */
extern void nas_fs_description_final_close(unsigned slot);
/* This diagnostic is confined to the opt-in original-GPU experiment.
 * Mesa's "got error from kernel" message does not tell us which ioctl failed.
 * Always print the exact rejected request and parameters BEFORE returning;
 * do not relax resource/BO validation to make tests pass. */
static void render_ioctl_reject(uint32_t request,int error) {
    nas_print("[TGOS DRM IOCTL REJECT] cmd=");
    nas_hex((uint64_t)request);
    nas_print(" errno=");
    nas_dec((uint64_t)(-(int64_t)error));
    nas_print("\n");
}
static uint64_t render_execbuffer(unsigned slot,uint64_t arg) {
    struct nas_drm_virtgpu_execbuffer req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    /* Linux ignores pointer fields when the corresponding element count is
     * zero. Mesa can retain a non-NULL bo_handles/syncobj pointer across a
     * zero-count EXECBUFFER. Reject unsupported *real* syncobj/ring uses,
     * but do not reject irrelevant stale pointers or invent fake BOs. */
    if((req.flags & ~UINT32_C(2)) ||
       req.num_bo_handles>NAS_TGOS_MAX_RENDER_BOS ||
       (req.num_bo_handles!=0U && req.bo_handles==0) ||
       req.ring_idx ||
       req.num_in_syncobjs || req.num_out_syncobjs ||
       (req.num_in_syncobjs && !req.in_syncobjs) ||
       (req.num_out_syncobjs && !req.out_syncobjs)) {
        nas_print("[TGOS EXECBUFFER UNSUPPORTED] flags=");
        nas_hex(req.flags);
        nas_print(" bos=");nas_dec(req.num_bo_handles);
        nas_print(" bo_ptr=");nas_hex(req.bo_handles);
        nas_print(" ring=");nas_dec(req.ring_idx);
        nas_print(" stride=");nas_dec(req.syncobj_stride);
        nas_print(" in=");nas_dec(req.num_in_syncobjs);
        nas_print(" out=");nas_dec(req.num_out_syncobjs);
        nas_print("\n");
        return (uint64_t)-EOPNOTSUPP;
    }
    if(!req.size || req.size>NAS_TGOS_MAX_RENDER_COMMAND ||
       (req.size&3U) || !req.command)
        return (uint64_t)-EINVAL;
    /* _IOWR EXECBUFFER has an output fence_fd on FENCE_FD_OUT.
     * Validate the return slot before consuming any GPU commands. */
    if((req.flags & 2U) &&
       !nas_user_prepare_write(arg,sizeof(req)))
        return (uint64_t)-EFAULT;
    /* The original 512-entry BO list fitted the kernel C stack, but the
     * full Void Xfce session needs 4096 concurrent GEM handles. Allocate
     * the bounded BO references next to the copied command bytes so a
     * larger userspace list cannot overflow the kernel stack. The stream
     * length is already <=1 MiB and divisible by four (BO alignment). */
    const size_t bo_bytes=(size_t)req.num_bo_handles*sizeof(uint32_t);
    uint8_t *command=nas_heap_alloc((size_t)req.size+bo_bytes);
    if(!command)return (uint64_t)-ENOMEM;
    uint32_t *bo_handles=(uint32_t *)(void *)(command+req.size);
    if(req.num_bo_handles &&
       !nas_user_read_bytes(req.bo_handles,(uint8_t *)bo_handles,bo_bytes)) {
        if(!nas_heap_free(command))__builtin_trap();
        return (uint64_t)-EFAULT;
    }
    if(!nas_user_read_bytes(req.command,command,req.size)) {
        if(!nas_heap_free(command))__builtin_trap();
        return (uint64_t)-EFAULT;
    }
    /* Parse only the upstream VirGL command HEADER (opcode:8, object:8,
     * payload dwords:16) to distinguish missing actual Xorg drawing from
     * failed GPU presentation. The original command bytes are untouched and
     * are still submitted verbatim to the original TGOSKits GPU owner.
     * Never decode/render/modify the actual commands in NaSeed. */
    static unsigned command_stream_audits;
    if(command_stream_audits++<32U) {
        unsigned count=0,clear=0,draw=0,fb_state=0,blit=0,copy=0,bad=0;
        for(uint32_t pos=0;pos<req.size;) {
            uint32_t header=0;
            memcpy(&header,command+pos,sizeof(header));
            const uint32_t words=(header>>16)+1U;
            if(words>(req.size-pos)/4U) {bad=1;break;}
            const unsigned op=header&255U;
            const unsigned object=(header>>8)&255U;
            const unsigned payload=header>>16;
            ++count;
            /* Original VirGL wire protocol: surface creation carries a
             * resource ID, framebuffer binding carries SURFACE object IDs.
             * Log these two links without modifying or executing commands.
             * BO-list membership alone cannot establish render targets. */
            static unsigned surface_events,fb_events,draw_events;
            if(op==1U && object==8U && payload>=5U &&
               surface_events++<48U) {
                uint32_t surf=0,res=0;
                memcpy(&surf,command+pos+4U,sizeof(surf));
                memcpy(&res,command+pos+8U,sizeof(res));
                nas_print("[VIRGL SURFACE RESOURCE] slot=");nas_dec(slot);
                nas_print(" surface=");nas_hex(surf);
                nas_print(" resource=");nas_hex(res);
                nas_print("\n");
            }
            if(op==5U && payload>=2U && fb_events++<64U) {
                uint32_t n=0,z=0,color=0;
                memcpy(&n,command+pos+4U,sizeof(n));
                memcpy(&z,command+pos+8U,sizeof(z));
                if(n && payload>=3U)
                    memcpy(&color,command+pos+12U,sizeof(color));
                nas_print("[VIRGL FB SURFACE BIND] slot=");nas_dec(slot);
                nas_print(" colors=");nas_dec(n);
                nas_print(" first_surface=");nas_hex(color);
                nas_print(" zsurface=");nas_hex(z);
                nas_print("\n");
            }
            if(op==8U && payload>=2U && draw_events++<64U) {
                uint32_t vertices=0;
                memcpy(&vertices,command+pos+8U,sizeof(vertices));
                nas_print("[VIRGL DRAW] slot=");nas_dec(slot);
                nas_print(" vertices=");nas_dec(vertices);
                nas_print("\n");
            }
            if(op==7U)++clear;          /* VIRGL_CCMD_CLEAR */
            if(op==8U)++draw;           /* VIRGL_CCMD_DRAW_VBO */
            if(op==5U)++fb_state;       /* VIRGL_CCMD_SET_FRAMEBUFFER_STATE */
            if(op==16U)++blit;          /* VIRGL_CCMD_BLIT */
            if(op==17U)++copy;          /* VIRGL_CCMD_RESOURCE_COPY_REGION */
            pos+=words*4U;
        }
        nas_print("[TGOS VIRGL COMMAND REALITY] slot=");nas_dec(slot);
        nas_print(" bytes=");nas_dec(req.size);
        nas_print(" cmds=");nas_dec(count);
        nas_print(" clear=");nas_dec(clear);
        nas_print(" draw=");nas_dec(draw);
        nas_print(" fb_bind=");nas_dec(fb_state);
        nas_print(" blit=");nas_dec(blit);
        nas_print(" copy=");nas_dec(copy);
        nas_print(" malformed_header=");nas_dec(bad);
        nas_print("\n");
    }
    /* Compute the real front-BO reference audit while the kernel-owned
     * copied BO list is still live. It shares the command heap allocation. */
    bool touches_kms_image=false;
    for(uint32_t i=0;i<req.num_bo_handles;i++)
        if(nas_drm_kms_gpu_bo_pinned(slot,bo_handles[i])) {
            touches_kms_image=true;
            break;
        }
    int rc=nas_tgos_original_gpu_render_exec((uint32_t)slot,
                command,req.size,bo_handles,req.num_bo_handles);
    if(rc)render_ioctl_reject(NAS_DRM_IOCTL_VIRTGPU_EXECBUFFER,rc);
    if(!nas_heap_free(command))__builtin_trap();
    if(rc)return (uint64_t)(int64_t)rc;
    nas_drm_kms_note_gpu_submit(slot);
    /* The original Mesa command stream is opaque. Do not decode or edit
     * its VirGL opcodes. Instead audit whether its actual referenced BOs
     * include the original source held by the KMS front framebuffer.
     * A successful Execbuffer that never targets the front BO explains
     * why real GPU scanout readback can remain black after Xfce starts. */
    static uint64_t render_exec_count,front_exec_count;
    ++render_exec_count;
    if(touches_kms_image)++front_exec_count;
    if(render_exec_count<=24U || (touches_kms_image && front_exec_count<=32U) ||
       (render_exec_count%256U)==0U) {
        nas_print("[TGOS EXEC GPU BO AUDIT] slot=");nas_dec(slot);
        nas_print(" bytes=");nas_dec(req.size);
        nas_print(" bos=");nas_dec(req.num_bo_handles);
        nas_print(" kms_image_ref=");nas_dec(touches_kms_image?1U:0U);
        nas_print(" submits=");nas_dec(render_exec_count);
        nas_print(" kms_submits=");nas_dec(front_exec_count);
        nas_print("\n");
    }
    if(req.flags & 2U) {
        /* Original VirtIoGpu::wait_fence already proved QEMU completion.
         * The eventfd is an honest already-signaled pollable *compatibility*
         * fence for basic Mesa waits; it is NOT a generic sync_file object. */
        uint64_t created=nas_eventfd_create(1U,0x800U|0x80000U);
        if((int64_t)created<0)return created;
        req.fence_fd=(int32_t)created;
        if(!nas_user_write_bytes(arg,(const uint8_t *)&req,sizeof(req))) {
            unsigned last=nas_fd_close(nas_current_task,(unsigned)created);
            if(last!=NAS_OPEN_FILE_LIMIT)
                nas_fs_description_final_close(last);
            return (uint64_t)-EFAULT;
        }
    }
    return 0;
}
static uint64_t render_wait(unsigned slot,uint64_t arg) {
    struct nas_drm_virtgpu_wait req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    return (uint64_t)(int64_t)
        nas_tgos_original_gpu_render_wait((uint32_t)slot,req.handle,req.flags);
}
/* Linux VirtGPU resource ioctls. The NaSeed VFS side only validates and
 * copies user pointers; ALL real GPU commands go through pinned TGOSKits.
 * This is a host 3D-object gate, not completed mmap-backed GEM or Mesa.
 */
static uint64_t render_resource_create(unsigned slot,uint64_t arg) {
    struct nas_drm_virtgpu_resource_create req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    if(!nas_user_prepare_write(arg,sizeof(req)))
        return (uint64_t)-EFAULT;
    /* Match upstream TGOSKits axdrm: GEM allocations are page rounded,
     * with a minimum one-page backing even when a texture asks size=0. */
    uint64_t bytes=req.size;
    if(bytes<4096U)bytes=4096U;
    bytes=(bytes+4095U)&~UINT64_C(4095);
    if(bytes>32ULL*1024ULL*1024ULL)return (uint64_t)-EINVAL;
    req.size=(uint32_t)bytes;
    uint32_t handle=0,resource=0;
    int rc=nas_tgos_original_gpu_render_resource_create((uint32_t)slot,
                                                    &req,&handle,&resource);
    if(rc) {
        render_ioctl_reject(NAS_DRM_IOCTL_VIRTGPU_RESOURCE_CREATE,rc);
        nas_print("[TGOS RESOURCE_CREATE REJECT] target=");nas_dec(req.target);
        nas_print(" format=");nas_dec(req.format);
        nas_print(" bind=");nas_hex(req.bind);
        nas_print(" width=");nas_dec(req.width);
        nas_print(" height=");nas_dec(req.height);
        nas_print(" bytes=");nas_dec(req.size);nas_print("\n");
        return (uint64_t)(int64_t)rc;
    }
    if(req.target==2U && req.width==800U && req.height==600U) {
        static unsigned front_image_reports;
        if(front_image_reports++<16U) {
            nas_print("[TGOS DISPLAY-SIZED IMAGE] slot=");nas_dec(slot);
            nas_print(" handle=");nas_dec(handle);
            nas_print(" resource=");nas_hex(resource);
            nas_print(" format=");nas_dec(req.format);
            nas_print(" bind=");nas_hex(req.bind);
            nas_print(" flags=");nas_hex(req.flags);
            nas_print(" stride=");nas_dec(req.stride);
            nas_print(" backing_bytes=");nas_dec(req.size);
            nas_print("\n");
        }
    }
    req.bo_handle=handle;
    req.res_handle=resource;
    if(nas_user_write_bytes(arg,(const uint8_t *)&req,sizeof(req)))return 0;
    /* User mappings can disappear under concurrent unmap; rollback the BO. */
    (void)nas_tgos_original_gpu_render_resource_close((uint32_t)slot,handle);
    return (uint64_t)-EFAULT;
}
/* Exact Linux VirtGPU MAP ioctl; return EXISTING NaSeed GEM mmap
 * cookie. The VMA's independent object refcount protects physical pages
 * if the user closes the BO while a mapping is still live. */
static uint64_t render_map(unsigned slot,uint64_t arg) {
    struct nas_drm_virtgpu_map req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    if(req.pad)return (uint64_t)-EINVAL;
    if(!nas_user_prepare_write(arg,sizeof(req)))
        return (uint64_t)-EFAULT;
    uint64_t offset=0;
    int rc=nas_drm_gem_map_offset(slot,req.handle,&offset);
    /* This is VIRTGPU_MAP (driver private), not DRM_MODE_MAP_DUMB. */
    static unsigned render_map_traces;
    if(render_map_traces++<16U) {
        nas_print("[TGOS VIRTGPU MAP] handle=");nas_dec(req.handle);
        nas_print(" rc=");nas_dec(rc<0?(uint64_t)(-(int64_t)rc):0U);
        nas_print(" offset=");nas_hex(offset);nas_print("\n");
    }
    if(rc)return (uint64_t)(int64_t)rc;
    req.offset=offset;
    return nas_user_write_bytes(arg,(const uint8_t *)&req,sizeof(req))?
           0:(uint64_t)-EFAULT;
}
static uint64_t render_resource_info(unsigned slot,uint64_t arg) {
    struct nas_drm_virtgpu_resource_info req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    if(!nas_user_prepare_write(arg,sizeof(req)))
        return (uint64_t)-EFAULT;
    uint32_t res=0,size=0;
    int rc=nas_tgos_original_gpu_render_resource_info((uint32_t)slot,
                                                req.bo_handle,&res,&size);
    if(rc)return (uint64_t)(int64_t)rc;
    req.res_handle=res;
    req.size=size;
    req.blob_mem=0;
    return nas_user_write_bytes(arg,(const uint8_t *)&req,sizeof(req))?
           0:(uint64_t)-EFAULT;
}
/* Standard VirtGPU host transfer ioctl. User-supplied fields are copied
 * into a trusted stack struct; original Rust GPU driver checks the exact
 * transfer extent against its file-owned BO before DMA is permitted. */
static uint64_t render_transfer(unsigned slot,uint64_t arg,uint32_t to_host) {
    struct nas_drm_virtgpu_transfer req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    int rc=nas_tgos_original_gpu_render_transfer((uint32_t)slot,&req,to_host);
    if(rc)render_ioctl_reject(
        to_host?NAS_DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST:
                NAS_DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST,rc);
    return (uint64_t)(int64_t)rc;
}
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
/* Actual upstream Linux DRM PRIME handle->dma-buf FD and dma-buf FD->handle.
 * Distinct source/importer OpenFiles retain the SAME genuine VirGL resource,
 * whose backing and fence belong to the pinned TGOSKits driver. No fake FD
 * integers, no invented pixel buffers and no separate VirtGPU protocol. */
static uint64_t prime_handle_to_fd(unsigned source_slot,uint64_t user_arg) {
    struct nas_drm_prime_handle req;
    if(!nas_user_read_bytes(user_arg,(uint8_t *)&req,sizeof(req)) ||
       !nas_user_prepare_write(user_arg,sizeof(req)))
        return (uint64_t)-EFAULT;
    if(req.flags&~(NAS_DRM_PRIME_CLOEXEC|NAS_DRM_PRIME_RDWR))
        return (uint64_t)-EINVAL;
    unsigned fds[2],slots[2];
    int rc=nas_fd_reserve(nas_current_task,0,1,fds,slots,
                          "drm PRIME_HANDLE_TO_FD");
    if(rc)return (uint64_t)(int64_t)rc;
    if(!nas_fd_install_new(nas_current_task,fds[0],slots[0],
                           FD_GPU_DMABUF,2U,
                           (req.flags&NAS_DRM_PRIME_CLOEXEC)!=0))
        return (uint64_t)-EAGAIN;
    rc=nas_drm_gem_dmabuf_export(source_slot,req.handle,slots[0]);
    if(rc) {
        nas_fs_close_fd(fds[0]);
        return (uint64_t)(int64_t)rc;
    }
    static unsigned prime_export_reports;
    if(prime_export_reports++<16U) {
        nas_print("[TGOS PRIME EXPORT] source_slot=");nas_dec(source_slot);
        nas_print(" handle=");nas_dec(req.handle);
        nas_print(" dmabuf_slot=");nas_dec(slots[0]);
        nas_print("\n");
    }
    req.fd=(int32_t)fds[0];
    if(!nas_user_write_bytes(user_arg,(const uint8_t *)&req,sizeof(req))) {
        nas_fs_close_fd(fds[0]);
        return (uint64_t)-EFAULT;
    }
    return 0;
}
static uint64_t prime_fd_to_handle(unsigned target_slot,uint64_t user_arg) {
    struct nas_drm_prime_handle req;
    if(!nas_user_read_bytes(user_arg,(uint8_t *)&req,sizeof(req)) ||
       !nas_user_prepare_write(user_arg,sizeof(req)))
        return (uint64_t)-EFAULT;
    if(req.flags || req.fd<0 || req.fd>=NAS_FD_LIMIT ||
       nas_current_task->fds->entries[req.fd].kind!=FD_GPU_DMABUF)
        return (uint64_t)-EBADF;
    unsigned dmabuf_slot=nas_current_task->fds->entries[req.fd].slot;
    uint32_t handle=0;
    int rc=nas_drm_gem_dmabuf_import(dmabuf_slot,target_slot,&handle);
    if(rc)return (uint64_t)(int64_t)rc;
    static unsigned prime_import_reports;
    if(prime_import_reports++<16U) {
        uint32_t source_slot=0,source_handle=0;
        int sr=nas_drm_gem_tgos_image_source(target_slot,handle,
                                              &source_slot,&source_handle);
        nas_print("[TGOS PRIME IMPORT] target_slot=");nas_dec(target_slot);
        nas_print(" handle=");nas_dec(handle);
        nas_print(" source_slot=");nas_dec(source_slot);
        nas_print(" source_handle=");nas_dec(source_handle);
        nas_print(" resolve_errno=");nas_dec(sr<0?(unsigned)(-sr):0U);
        nas_print("\n");
    }
    req.handle=handle;
    if(!nas_user_write_bytes(user_arg,(const uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    return 0;
}
#endif
static uint64_t render_gem_close(unsigned slot,uint64_t arg) {
    struct nas_drm_gem_close req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    if(req.pad)return (uint64_t)-EINVAL;
    /* This File's KMS framebuffer retains the resource until RMFB (or
     * final File close). Never unref the upstream host BO mid-scanout. */
    static uint64_t close_attempts,close_success,close_pinned;
    ++close_attempts;
    if(nas_drm_kms_gpu_bo_pinned(slot,req.handle) ||
       nas_drm_gem_tgos_external_pins(slot,req.handle)) {
        ++close_pinned;
        if(close_pinned<=8U) {
            nas_print("[TGOS GEM CLOSE PINNED] slot=");nas_dec(slot);
            nas_print(" handle=");nas_dec(req.handle);nas_print("\n");
        }
        return (uint64_t)-EBUSY;
    }
    int rc=nas_tgos_original_gpu_render_resource_close((uint32_t)slot,
                                                        req.handle);
    if(!rc)++close_success;
    if(close_attempts<=8U || (close_attempts%128U)==0U) {
        nas_print("[TGOS GEM CLOSE AUDIT] slot=");nas_dec(slot);
        nas_print(" handle=");nas_dec(req.handle);
        nas_print(" rc=");nas_dec(rc<0?(uint64_t)(-rc):0U);
        nas_print(" requests=");nas_dec(close_attempts);
        nas_print(" succeeded=");nas_dec(close_success);
        nas_print(" pinned=");nas_dec(close_pinned);
        nas_print("\n");
    }
    return (uint64_t)(int64_t)rc;
}
static uint64_t render_getcaps(uint64_t arg) {
    struct nas_drm_virtgpu_get_caps req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    if(!req.addr || !req.size || req.size>NAS_TGOS_MAX_CAPSET_BYTES ||
       req.pad)return (uint64_t)-EINVAL;
    if(!nas_user_prepare_write(req.addr,req.size))
        return (uint64_t)-EFAULT;
    uint8_t *data=nas_heap_alloc(req.size);
    if(!data)return (uint64_t)-ENOMEM;
    size_t written=0;
    int rc=nas_tgos_original_gpu_get_caps(req.cap_set_id,req.cap_set_ver,
                                          data,req.size,&written);
    static unsigned getcaps_trace;
    if(getcaps_trace++<32U || rc) {
        nas_print("[TGOS VIRTGPU GET_CAPS] id=");nas_dec(req.cap_set_id);
        nas_print(" version=");nas_dec(req.cap_set_ver);
        nas_print(" requested=");nas_dec(req.size);
        nas_print(" written=");nas_dec(written);
        nas_print(" rc=");nas_dec(rc<0?(uint64_t)(-(int64_t)rc):0U);
        nas_print("\n");
    }
    bool copied=!rc && written>0 && written<=req.size &&
                nas_user_write_bytes(req.addr,data,written);
    if(!nas_heap_free(data))__builtin_trap();
    if(rc)return (uint64_t)(int64_t)rc;
    return copied?0:(uint64_t)-EFAULT;
}
#endif

static uint64_t dumb_create(unsigned slot,uint64_t arg) {
    struct nas_drm_mode_create_dumb req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
        return (uint64_t)-EFAULT;
    /* Validate writable userspace BEFORE reserving physical frames. */
    if(!nas_user_prepare_write(arg,sizeof(req)))return (uint64_t)-EFAULT;
    struct nas_drm_gem_created new_object;
    int rc=nas_drm_gem_create(slot,req.width,req.height,req.bpp,
                              req.flags,&new_object);
    /* Diagnose original Xorg allocator negotiation before treating the
     * subsequent NULL dumb_bo as a caller or MM failure. Never fake IOCTL
     * results, and retain normal GEM ownership and errno semantics. */
    nas_print("[DRM DUMB] width=");nas_dec(req.width);
    nas_print(" height=");nas_dec(req.height);
    nas_print(" bpp=");nas_dec(req.bpp);
    nas_print(" flags=");nas_dec(req.flags);
    nas_print(" rc=");nas_dec(rc<0?(uint64_t)(-(int64_t)rc):0);
    nas_print(" handle=");nas_dec(rc?0:new_object.handle);
    nas_print("\n");
    if(rc)return (uint64_t)(int64_t)rc;
    req.handle=new_object.handle;
    req.pitch=new_object.pitch;
    req.size=new_object.size;
    if(nas_user_write_bytes(arg,(const uint8_t *)&req,sizeof(req)))return 0;
    (void)nas_drm_gem_destroy(slot,new_object.handle);
    return (uint64_t)-EFAULT;
}
static uint64_t dumb_map(unsigned slot,uint64_t arg) {
    /* Diagnostic restricted to the actual Linux DRM_MODE_MAP_DUMB ABI.
     * The previously added MAP_DUMB trace accidentally instrumented
     * VIRTGPU_MAP, so its absence could not locate the Weston crash. */
    static unsigned dumb_map_traces;
    bool trace=dumb_map_traces++<24U;
    if(trace) {
        nas_print("[DRM DUMB MAP ENTER] slot=");nas_dec(slot);
        nas_print(" arg=");nas_hex(arg);nas_print("\n");
    }
    struct nas_drm_mode_map_dumb req;
    if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req))) {
        if(trace)nas_print("[DRM DUMB MAP FAIL] usercopy-in\n");
        return (uint64_t)-EFAULT;
    }
    if(trace) {
        nas_print("[DRM DUMB MAP INPUT] handle=");nas_dec(req.handle);
        nas_print(" pad=");nas_dec(req.pad);nas_print("\n");
    }
    if(req.pad)return (uint64_t)-EINVAL;
    uint64_t offset=0;
    int rc=nas_drm_gem_map_offset(slot,req.handle,&offset);
    if(trace) {
        nas_print("[DRM DUMB MAP LOOKUP] rc=");
        nas_dec(rc<0?(uint64_t)(-(int64_t)rc):0U);
        nas_print(" offset=");nas_hex(offset);nas_print("\n");
    }
    if(rc)return (uint64_t)(int64_t)rc;
    req.offset=offset;
    bool copied=nas_user_write_bytes(arg,(const uint8_t *)&req,sizeof(req));
    if(trace) {
        nas_print(copied?"[DRM DUMB MAP RETURN] success\n":
                          "[DRM DUMB MAP FAIL] usercopy-out\n");
    }
    return copied?0:(uint64_t)-EFAULT;
}
static uint64_t dumb_destroy(unsigned slot,uint64_t arg,bool gem_close) {
    uint32_t handle=0;
    if(gem_close) {
        struct nas_drm_gem_close req;
        if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
            return (uint64_t)-EFAULT;
        if(req.pad)return (uint64_t)-EINVAL;
        handle=req.handle;
    } else {
        struct nas_drm_mode_destroy_dumb req;
        if(!nas_user_read_bytes(arg,(uint8_t *)&req,sizeof(req)))
            return (uint64_t)-EFAULT;
        handle=req.handle;
    }
    return (uint64_t)(int64_t)nas_drm_gem_destroy(slot,handle);
}
int nas_drm_chrdev_mmap_pin(unsigned slot,uint64_t offset,
                            struct nas_vm_device **out) {
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    if(render_file(slot))
        return nas_drm_gem_mmap_pin(slot,offset,out);
#endif
    if(!drm_present(0))return -ENODEV;
    return nas_drm_gem_mmap_pin(slot,offset,out);
}
void nas_drm_chrdev_release(unsigned slot) {
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    if(render_file(slot)) {
        int rc=nas_tgos_original_gpu_render_close((uint32_t)slot);
        if(rc) {
            nas_print("[TGOS RENDER CONTEXT RETIRE FAIL] code=");
            nas_dec((uint64_t)(-(int64_t)rc));nas_print("\n");
        }
        return; /* Owns no KMS/GEM allocations yet. */
    }
#endif
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    /* First retire all KMS framebuffer pins, including pending GPU copy
     * references, BEFORE upstream RESOURCE_UNREF can retire host DMA. */
    nas_drm_kms_release(slot);
    int rc=nas_tgos_original_gpu_render_close((uint32_t)slot);
    if(rc) {
        nas_print("[TGOS PRIMARY GPU CONTEXT RETIRE FAIL] code=");
        nas_dec((uint64_t)(-(int64_t)rc));nas_print("\n");
    }
#endif
#if !defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    nas_drm_kms_release(slot);
#endif
    nas_drm_gem_file_release(slot);
}
uint64_t nas_drm_chrdev_ioctl(uint64_t fd,uint64_t request,uint64_t user_arg) {
    /* Linux DRM ioctl command numbers are a 32-bit UAPI. Native C code
     * (including original Weston/libdrm) can pass a sign-extended int via
     * the 64-bit syscall ABI: 0xffffffffc01064b3 is MAP_DUMB, not ENOTTY.
     * Reject unrelated high bits, then compare the canonical 32-bit cmd. */
    uint64_t upper=request>>32;
    if(upper!=0U && upper!=UINT32_MAX)return (uint64_t)-ENOTTY;
    request=(uint32_t)request;
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    /* Bounded real Weston ABI trace. A post-fault syscall ring does not
     * distinguish a rejected ioctl from a userspace crash before return. */
    static unsigned ioctl_trace;
    if(ioctl_trace++<96U) {
        nas_print("[TGOS DRM IOCTL ENTER] fd=");nas_dec(fd);
        nas_print(" cmd=");nas_hex(request);nas_print("\n");
    }
#endif
    if(fd>=NAS_FD_LIMIT ||
       nas_current_task->fds->entries[fd].kind!=FD_DRM)
        return (uint64_t)-EBADF;
    unsigned slot=nas_current_task->fds->entries[fd].slot;
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    if(request==NAS_DRM_IOCTL_PRIME_HANDLE_TO_FD ||
       request==NAS_DRM_IOCTL_PRIME_FD_TO_HANDLE) {
        if(!drm_present(render_file(slot)?128U:0U))
            return (uint64_t)-ENODEV;
        return request==NAS_DRM_IOCTL_PRIME_HANDLE_TO_FD ?
            prime_handle_to_fd(slot,user_arg):
            prime_fd_to_handle(slot,user_arg);
    }
    if(render_file(slot) || tgos_virtgpu_vendor_ioctl(request)) {
        if(!drm_present(128U))return (uint64_t)-ENODEV;
        if(request==NAS_DRM_IOCTL_VERSION)return drm_version(user_arg,true);
        if(request==NAS_DRM_IOCTL_GET_CAP)return drm_cap(user_arg,true);
        if(request==NAS_DRM_IOCTL_VIRTGPU_EXECBUFFER)
            return render_execbuffer(slot,user_arg);
        if(request==NAS_DRM_IOCTL_VIRTGPU_WAIT)
            return render_wait(slot,user_arg);
        if(request==NAS_DRM_IOCTL_VIRTGPU_MAP)
            return render_map(slot,user_arg);
        if(request==NAS_DRM_IOCTL_VIRTGPU_RESOURCE_CREATE)
            return render_resource_create(slot,user_arg);
        if(request==NAS_DRM_IOCTL_VIRTGPU_RESOURCE_INFO)
            return render_resource_info(slot,user_arg);
        if(request==NAS_DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST)
            return render_transfer(slot,user_arg,1U);
        if(request==NAS_DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST)
            return render_transfer(slot,user_arg,0U);
        if(request==NAS_DRM_IOCTL_GEM_CLOSE)
            return render_gem_close(slot,user_arg);
        if(request==NAS_DRM_IOCTL_VIRTGPU_GETPARAM)
            return render_getparam(user_arg);
        if(request==NAS_DRM_IOCTL_VIRTGPU_GET_CAPS)
            return render_getcaps(user_arg);
        render_ioctl_reject((uint32_t)request,-EOPNOTSUPP);
        return (uint64_t)-EOPNOTSUPP; /* No pretend GPU rendering. */
    }
#endif
    if(!drm_present(0))return (uint64_t)-ENODEV;
    if(request==NAS_DRM_IOCTL_VERSION)return drm_version(user_arg,false);
    if(request==NAS_DRM_IOCTL_GET_CAP)return drm_cap(user_arg,false);
    if(request==NAS_DRM_IOCTL_MODE_CREATE_DUMB)
        return dumb_create(slot,user_arg);
    if(request==NAS_DRM_IOCTL_MODE_MAP_DUMB)
        return dumb_map(slot,user_arg);
    if(request==NAS_DRM_IOCTL_MODE_DESTROY_DUMB)
        return dumb_destroy(slot,user_arg,false);
    if(request==NAS_DRM_IOCTL_GEM_CLOSE) {
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
        /* Per-file VirGL handles 1..64 are reserved. Dumb GEM handles
         * start at 65 in this experimental kernel; never destroy an
         * in-flight GPU BO with dumb_destroy before the host fence. */
        struct nas_drm_gem_close req;
        if(!nas_user_read_bytes(user_arg,(uint8_t *)&req,sizeof(req)))
            return (uint64_t)-EFAULT;
        if(req.handle>0U && req.handle<=NAS_TGOS_MAX_RENDER_BOS)
            return render_gem_close(slot,user_arg);
#endif
        return dumb_destroy(slot,user_arg,true);
    }
    return nas_drm_kms_ioctl(slot,(uint32_t)request,user_arg);
}
