/* SPDX-License-Identifier: MIT
 * QEMU-only NaSeed providers for the ORIGINAL TGOSKits virtio-gpu 3D core.
 * No hand-written 3D protocol, no second queue owner, no DRM render node.
 * One GPU device is probed exclusively by the imported Rust implementation.
 */
#include "gpu_pci_identity.h"
#include "../../kernel/drivers/core/bus.h"
#include "../../kernel/fs/drm_chrdev.h"
#include "../../kernel/drivers/display/display.h"
#include "../../kernel/drivers/display/virtio_gpu.h"
#include "../../kernel/drivers/virtio/transport.h"
#include "../../kernel/drivers/port/dma.h"
#include "../../kernel/mm/frame.h"
#include "../../kernel/errno.h"
#include "../../kernel/lib/string.h"
#include "../../kernel/drivers/serial.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifndef NAS_EXPERIMENT_TGOS_GPU_OWNER
#error "Original GPU port is permitted only in isolated experimental mode"
#endif

#define TGOS_GPU_ID 16U
#define TGOS_GPU_MAX_PAGES 4096U
#define TGOS_GPU_MAX_BOUNCES 256U
#define TGOS_GPU_PAGE 4096U

/* HAL::share() sees arbitrary TLSF kernel heap allocations. The C kernel
 * image and heap are NOT physically contiguous address ranges, so blindly
 * subtracting the HHDM offset is invalid. Reserve separate contiguous PMM
 * frames for a bounce mapping, kept until HAL::unshare() after completion.
 * This bootstrap bridge is single-threaded and must never run in IRQ.
 */
struct nas_tgos_bounce {
    uint64_t pa;
    void *original;
    uint32_t bytes, pages, direction;
};
static struct nas_tgos_bounce bounce[TGOS_GPU_MAX_BOUNCES];

static bool valid_pages(size_t pages) {
    return pages && pages <= TGOS_GPU_MAX_PAGES &&
           pages <= SIZE_MAX / TGOS_GPU_PAGE;
}
static void *cpu_alias(uint64_t pa) {
    uint64_t offset=nas_hhdm_offset();
    if(!pa || offset>UINTPTR_MAX-pa)return NULL;
    return (void *)(uintptr_t)(offset+pa);
}
static int release_pages(uint64_t pa,size_t pages) {
    if(!pa || !valid_pages(pages) ||
       pages-1U>(UINT64_MAX-pa)/TGOS_GPU_PAGE)return -EINVAL;
    int rc=0;
    for(size_t i=0;i<pages;i++)
        if(!nas_frame_put(pa+i*TGOS_GPU_PAGE))rc=-EIO;
    return rc;
}
int nas_tgos_gpu_dma_alloc(size_t pages,uint64_t *out_pa,void **out_va) {
    if(!out_pa || !out_va || !valid_pages(pages))return -EINVAL;
    *out_pa=0;*out_va=NULL;
    uint64_t pa=nas_frame_alloc_contiguous(pages);
    if(!pa)return -ENOMEM;
    void *alias=cpu_alias(pa);
    if(!alias) {
        (void)release_pages(pa,pages);
        return -EOVERFLOW;
    }
    *out_pa=pa;*out_va=alias;
    return 0;
}
int nas_tgos_gpu_dma_free(uint64_t pa,void *va,size_t pages) {
    if(!valid_pages(pages) || !va || cpu_alias(pa)!=va)return -EINVAL;
    return release_pages(pa,pages);
}
uint64_t nas_tgos_gpu_bounce_share(void *original,size_t bytes,uint32_t direction) {
    if(!original || !bytes || bytes>UINT32_MAX ||
       (direction!=1U && direction!=2U && direction!=3U) ||
       bytes>SIZE_MAX-(TGOS_GPU_PAGE-1U))return 0;
    size_t pages=(bytes+TGOS_GPU_PAGE-1U)/TGOS_GPU_PAGE;
    if(!valid_pages(pages))return 0;
    unsigned index=TGOS_GPU_MAX_BOUNCES;
    for(unsigned i=0;i<TGOS_GPU_MAX_BOUNCES;i++)
        if(!bounce[i].pa){index=i;break;}
    if(index==TGOS_GPU_MAX_BOUNCES)return 0;
    uint64_t pa=nas_frame_alloc_contiguous(pages);
    if(!pa)return 0;
    void *alias=cpu_alias(pa);
    if(!alias) {
        (void)release_pages(pa,pages);
        return 0;
    }
    if(direction!=2U)memcpy(alias,original,bytes);
    bounce[index]=(struct nas_tgos_bounce){
        .pa=pa,.original=original,.bytes=(uint32_t)bytes,
        .pages=(uint32_t)pages,.direction=direction
    };
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return pa; /* QEMU identity-DMA only; NOT an IOMMU physical address API */
}
int nas_tgos_gpu_bounce_unshare(uint64_t pa,void *original,size_t bytes,
                                 uint32_t direction) {
    for(unsigned i=0;i<TGOS_GPU_MAX_BOUNCES;i++) {
        struct nas_tgos_bounce *b=&bounce[i];
        if(b->pa!=pa || !pa)continue;
        if(b->original!=original || bytes!=b->bytes || direction!=b->direction)
            return -EINVAL;
        void *alias=cpu_alias(pa);
        if(!alias)return -EIO;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if(direction!=1U)memcpy(original,alias,bytes);
        int rc=release_pages(pa,b->pages);
        if(rc)return rc; /* retain the mapping, do not pretend success */
        *b=(struct nas_tgos_bounce){0};
        return 0;
    }
    return -EINVAL;
}
void nas_tgos_gpu_bounce_reap_after_reset(void) {
    /* Caller MUST have already reset the entire device. A GPU that can still
     * DMA could otherwise write to free frames. Never copy stale replies. */
    for(unsigned i=0;i<TGOS_GPU_MAX_BOUNCES;i++) {
        struct nas_tgos_bounce *b=&bounce[i];
        if(!b->pa)continue;
        if(!release_pages(b->pa,b->pages))
            *b=(struct nas_tgos_bounce){0};
    }
}

/* NaSeed PCI/MMIO transport is borrowed by the GPU owner. The Rust driver
 * chooses ring layout and owns descriptor memory. The C port only forwards
 * accesses to the existing, tested transport ops, never owns a second ring.
 */
static const struct nas_virtio_transport *vt(const void *opaque) {
    return (const struct nas_virtio_transport *)opaque;
}
uint32_t nas_tgos_gpu_vt_status(const void *opaque) {
    const struct nas_virtio_transport *t=vt(opaque);
    return t && t->ops && t->ops->read_status ?
        t->ops->read_status(t->context):0;
}
void nas_tgos_gpu_vt_set_status(const void *opaque,uint32_t value) {
    const struct nas_virtio_transport *t=vt(opaque);
    if(!t || !t->ops)return;
    if(!value) {
        if(t->ops->reset)t->ops->reset(t->context);
    } else if(t->ops->write_status) {
        t->ops->write_status(t->context,value);
    }
}
uint64_t nas_tgos_gpu_vt_features(const void *opaque) {
    const struct nas_virtio_transport *t=vt(opaque);
    if(!t || !t->ops || !t->ops->read_features)return 0;
    return (uint64_t)t->ops->read_features(t->context,0U) |
           ((uint64_t)t->ops->read_features(t->context,1U)<<32U);
}
void nas_tgos_gpu_vt_set_features(const void *opaque,uint64_t features) {
    const struct nas_virtio_transport *t=vt(opaque);
    if(!t || !t->ops || !t->ops->write_features)return;
    t->ops->write_features(t->context,0U,(uint32_t)features);
    t->ops->write_features(t->context,1U,(uint32_t)(features>>32));
}
int nas_tgos_gpu_vt_setup_queue(const void *opaque,uint32_t q,uint32_t size,
                          uint64_t desc,uint64_t driver,uint64_t device) {
    return nas_virtio_setup_queue(vt(opaque),q,size,desc,driver,device);
}
void nas_tgos_gpu_vt_notify(const void *opaque,uint32_t q) {
    nas_virtio_notify(vt(opaque),q);
}
int nas_tgos_gpu_vt_read(const void *opaque,uint32_t off,void *dst,uint32_t len) {
    return nas_virtio_config_read(vt(opaque),off,dst,len);
}
int nas_tgos_gpu_vt_write(const void *opaque,uint32_t off,const void *src,
                           uint32_t len) {
    return nas_virtio_config_write(vt(opaque),off,src,len);
}
uint32_t nas_tgos_gpu_vt_irq_ack(const void *opaque) {
    return nas_virtio_irq_ack(vt(opaque));
}

extern int nas_tgos_original_gpu_probe(const void *,uint32_t *);
extern int nas_tgos_original_gpu_shutdown(void);
static struct nas_bus_device *gpu_owner;
static bool gpu_claimed;
static bool scanout_registered,scanout_dirty;
static uint64_t scanout_dirty_serial,scanout_presented_serial;
#define TGOS_SCANOUT_WIDTH 800U
#define TGOS_SCANOUT_HEIGHT 600U
#define TGOS_SCANOUT_PITCH 3200U
#define TGOS_SCANOUT_BYTES (TGOS_SCANOUT_HEIGHT*TGOS_SCANOUT_PITCH)
extern int nas_tgos_original_gpu_scanout_setup(void);
extern int nas_tgos_original_gpu_scanout_copy(uintptr_t offset,
                                               uint8_t *buf,size_t len,
                                               uint32_t is_write);
extern int nas_tgos_original_gpu_scanout_present(void);
extern bool nas_drm_tgos_card_busy(void);

static uint64_t scanout_read_at(struct nas_display_device *d,uint64_t offset,
                                 uint8_t *dst,uint64_t bytes) {
    (void)d;
    if(!scanout_registered || !dst || !bytes ||
       offset>TGOS_SCANOUT_BYTES || bytes>TGOS_SCANOUT_BYTES-offset ||
       bytes>INT32_MAX)return 0;
    int rc=nas_tgos_original_gpu_scanout_copy((uintptr_t)offset,dst,
                                              (size_t)bytes,0);
    return rc<0?0:(uint64_t)rc;
}
static uint64_t scanout_write_at(struct nas_display_device *d,uint64_t offset,
                                  const uint8_t *src,uint64_t bytes) {
    (void)d;
    if(!scanout_registered || !src || !bytes ||
       offset>TGOS_SCANOUT_BYTES || bytes>TGOS_SCANOUT_BYTES-offset ||
       bytes>INT32_MAX)return 0;
    int rc=nas_tgos_original_gpu_scanout_copy((uintptr_t)offset,
                                 (uint8_t *)(uintptr_t)src,(size_t)bytes,1);
    if(rc>0) {
        ++scanout_dirty_serial;
        scanout_dirty=true;
    }
    return rc<0?0:(uint64_t)rc;
}
static int scanout_present(struct nas_display_device *d) {
    (void)d;
    if(!scanout_registered)return -ENODEV;
    if(!scanout_dirty)return 0;
    int rc=nas_tgos_original_gpu_scanout_present();
    if(rc)return rc;
    // VirtIoGpu::flush and wait_idle consumed REAL 2D completion.
    scanout_presented_serial=scanout_dirty_serial;
    scanout_dirty=false;
    return 0;
}
static const struct nas_display_ops scanout_ops={
    .read_at=scanout_read_at,.write_at=scanout_write_at,
    .present=scanout_present
};
static struct nas_display_device scanout_display={
    .name="TGOSKits original VirtIO-GPU 2D/3D",
    .mode={.width=TGOS_SCANOUT_WIDTH,.height=TGOS_SCANOUT_HEIGHT,
           .pitch=TGOS_SCANOUT_PITCH,.bpp=32,
           .red_size=8,.red_shift=16,.green_size=8,.green_shift=8,
           .blue_size=8,.blue_shift=0},
    .ops=&scanout_ops
};
unsigned nas_tgos_original_gpu_active(void) { return gpu_claimed?1U:0U; }
unsigned nas_tgos_original_gpu_scanout_active(void) {
    return gpu_claimed && scanout_registered &&
           nas_display_primary()==&scanout_display;
}
void nas_tgos_original_gpu_scanout_state(struct nas_virtio_gpu_scanout_state *out) {
    if(!out)return;
    *out=(struct nas_virtio_gpu_scanout_state){
        .dirty_serial=scanout_dirty_serial,
        .displayed_serial=scanout_presented_serial,
        .dirty=scanout_dirty,.busy=false,
        .ready=nas_tgos_original_gpu_scanout_active()!=0
    };
}
/* Real device ownership and PCI config are borrowed from the common bus.
 * Never guess QEMU BDF or invent vendor/device IDs to satisfy Mesa.
 * A pending unbind keeps its owner pinned until all render Files retire. */
int nas_tgos_original_gpu_pci_identity(struct nas_tgos_gpu_pci_identity *out) {
    if(!out)return -EINVAL;
    *out=(struct nas_tgos_gpu_pci_identity){0};
    if(!gpu_claimed || !gpu_owner || gpu_owner->bus!=NAS_BUS_PCI ||
       gpu_owner->resource.kind!=NAS_BUS_RESOURCE_PCI)return -ENODEV;
    const struct nas_bus_resource *r=&gpu_owner->resource;
    const uint8_t *c=r->view.pci.config;
    if(!c || r->view.pci.config_bytes<48U)return -ENODEV;
    *out=(struct nas_tgos_gpu_pci_identity){
        .domain=0,.bus=r->view.pci.bus,.slot=r->view.pci.slot,
        .function=r->view.pci.function,
        .vendor=(uint32_t)c[0] | ((uint32_t)c[1]<<8U),
        .device=(uint32_t)c[2] | ((uint32_t)c[3]<<8U),
        .revision=c[8],
        .subvendor=(uint32_t)c[44] | ((uint32_t)c[45]<<8U),
        .subdevice=(uint32_t)c[46] | ((uint32_t)c[47]<<8U)
    };
    return 0;
}

/* Only a claimed REAL MMIO GPU can own a native Linux platform device.
 * No invented PCI config, bus slot or device IDs: resource identity comes
 * directly from the platform enumerator's already registered bus device. */
int nas_tgos_original_gpu_mmio_identity(struct nas_tgos_gpu_mmio_identity *out) {
    if(!out)return -EINVAL;
    *out=(struct nas_tgos_gpu_mmio_identity){0};
    if(!gpu_claimed || !gpu_owner ||
       gpu_owner->bus!=NAS_BUS_VIRTIO_MMIO ||
       gpu_owner->resource.kind!=NAS_BUS_RESOURCE_VIRTIO_MMIO)
        return -ENODEV;
    const struct nas_bus_resource *r=&gpu_owner->resource;
    if(!r->view.mmio.registers || !r->view.mmio.physical_base ||
       !r->view.mmio.mapped_bytes)return -ENODEV;
    *out=(struct nas_tgos_gpu_mmio_identity){
        .physical_base=r->view.mmio.physical_base,
        .mapped_bytes=r->view.mmio.mapped_bytes,
        .vendor_id=gpu_owner->vendor_id,
        .device_id=gpu_owner->device_id
    };
    return 0;
}

static bool match(const struct nas_bus_device *dev) {
    return dev && dev->device_id==TGOS_GPU_ID && dev->virtio;
}
static int probe(struct nas_bus_device *dev) {
    if(!dev || !dev->virtio)return -ENODEV;
    if(gpu_owner)return -EBUSY;
    if(dev->virtio->dma!=&nas_dma_qemu_coherent ||
       !dev->virtio->dma->coherent)
        return -EOPNOTSUPP; /* no IOMMU, noncoherent or hardware DMA port */
    uint32_t capset_id=0;
    int rc=nas_tgos_original_gpu_probe(dev->virtio,&capset_id);
    if(rc) {
        nas_print("[TGOS ORIGINAL GPU OWNER FAIL] error=");
        nas_dec((uint64_t)(-((int64_t)rc)));nas_print("\n");
        return rc;
    }
    /* Publish the imported driver's own REAL resource/SET_SCANOUT to the
     * existing NaSeed DisplayDevice class. DRM card0 KMS and renderD128 now
     * share ONE Rust GPU queue owner; the old 2D C driver stays unbound. */
    rc=nas_tgos_original_gpu_scanout_setup();
    if(rc) {
        (void)nas_tgos_original_gpu_shutdown();
        nas_print("[TGOS ORIGINAL GPU SCANOUT FAIL] error=");
        nas_dec((uint64_t)(-((int64_t)rc)));nas_print("\n");
        return rc;
    }
    if(!nas_display_boot_takeover(&scanout_display) &&
       !nas_display_register_primary(&scanout_display)) {
        (void)nas_tgos_original_gpu_shutdown();
        return -EBUSY;
    }
    scanout_registered=true;
    scanout_dirty=false;
    scanout_dirty_serial=1;
    scanout_presented_serial=1;
    gpu_owner=dev;
    gpu_claimed=true;
    nas_print("[TGOS ORIGINAL GPU 2D SCANOUT READY] width=800 height=600 original-driver=1\n");
    nas_print("[TGOS ORIGINAL GPU 3D RESOURCE FENCE PASS] capset_id=");
    nas_dec(capset_id);
    nas_print(" original-res3d-submit3d-fence=1 render-node=caps-only\n");
    return 0;
}
static int remove_gpu(struct nas_bus_device *dev) {
    if(!gpu_claimed || gpu_owner!=dev)return -ENODEV;
    if(nas_drm_tgos_render_busy() || nas_drm_tgos_card_busy())
        return -EBUSY;
    if(scanout_registered) {
        int removed=nas_display_unregister_primary(&scanout_display);
        if(removed)return removed;
        scanout_registered=false;
    }
    int rc=nas_tgos_original_gpu_shutdown();
    if(rc)return rc;
    gpu_owner=NULL;gpu_claimed=false;
    scanout_dirty=false;
    return 0;
}
static const struct nas_bus_driver tgos_driver={
    .name="tgos-original-virtio-gpu",
    .bus_mask=NAS_BUS_MASK_ALL,
    .match=match,.probe=probe,.remove=remove_gpu
};
int nas_tgos_original_gpu_driver_register(void) {
    return nas_bus_driver_register(&tgos_driver);
}
