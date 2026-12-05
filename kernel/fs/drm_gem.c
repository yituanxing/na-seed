/* Linux GEM dumb buffer backing, independent of VirtIO GPU command queues.
 * This is system RAM suitable for MAP_SHARED software rendering, not yet a
 * KMS framebuffer or a GPU-submitted scanout surface. No shadow copies.
 *
 * One handle reference belongs to the opening shared OpenFile. Every VMA
 * takes its own independent owner pin through nas_vm_device. Pages are freed
 * only when BOTH handles and VMAs have vanished; user PTEs also own PMM refs.
 * mmap offsets are never reused during a boot, so stale cookies cannot alias
 * a new object after the originating handle was destroyed. */
#include "drm_gem.h"
#include "../mm/device_backing.h"
#include "../mm/frame.h"
#include "../mm/heap.h"
#include "../drivers/serial.h"
#include "../lib/string.h"
#include "../errno.h"
#include "../fd.h"
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
#include "syscall.h"
#include "file_ops.h"
#endif
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* The existing 2D driver keeps its 32-slot quota; only the experimental
 * original TGOSKits VirGL multi-application profile uses a larger pool. */
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
/* Full original Xfce starts multiple independent Mesa DRM Files, with
 * hundreds of live, individually refcounted GEM BOs. The old 128-object
 * pool returned ENOSPC for real 4 KiB glyph textures. A complete original
 * Void Xfce session hit 512/512 on a single DRM File, with zero closed-but-
 * pinned objects, followed by >2,500 failed creates and corrupt glyphs.
 * Preserve all per-object pages/VMA ownership; grow only the object ledger. */
#define GEM_MAX_OBJECTS 4096U
#else
#define GEM_MAX_OBJECTS 32U
#endif
#define GEM_MAX_BYTES (32ULL*1024ULL*1024ULL)
#define GEM_PAGE 4096ULL
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
_Static_assert(GEM_MAX_OBJECTS>=NAS_TGOS_MAX_RENDER_BOS,
               "GEM pool must cover one fully populated VirGL File");
#endif
/* Nonzero Linux DRM fake mmap offset; this is not a physical address. */
#define GEM_FIRST_OFFSET UINT64_C(0x10000000)
struct gem_object {
    struct nas_vm_device vm;
    uint64_t *frames;
    uint64_t size,rounded_bytes,mmap_offset;
    uint32_t handle,pitch;
    unsigned pages,owner_slot,refs;
    /* Only valid for TGOSKits 2D image resources, never for dumb GEM. */
    uint32_t image_width,image_height;
    bool handle_live,tgos_image;
};
static struct gem_object objects[GEM_MAX_OBJECTS];
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
#define GEM_IMPORT_MAX 64U
struct gem_import {
    struct gem_object *source;
    uint32_t handle;
    unsigned slot;
    bool live;
};
/* Imports own both physical GEM and the ORIGINAL GPU OpenFile until their
 * last handle disappears. The source File must remain alive while any
 * QEMU resource references its fence/DMA backing. */
static struct gem_import imports[GEM_IMPORT_MAX];
static struct gem_import *find_import(unsigned slot,uint32_t handle) {
    for(unsigned i=0;i<GEM_IMPORT_MAX;i++)
        if(imports[i].live && imports[i].slot==slot &&
           imports[i].handle==handle)return &imports[i];
    return NULL;
}
#endif
/* Keep original VirGL's per-File BO handles 1..4096 disjoint from
 * dumb GEM handles for the same DRM File. The shared limit is declared
 * in drm_gem.h and is not an independently chosen magic number. */
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
static uint32_t next_handle=NAS_TGOS_MAX_RENDER_BOS+1U;
#else
static uint32_t next_handle=1U;
#endif
static uint64_t next_offset=GEM_FIRST_OFFSET;

static struct gem_object *find_handle(unsigned slot,uint32_t handle) {
    if(!handle)return NULL;
    for(unsigned i=0;i<GEM_MAX_OBJECTS;i++) {
        struct gem_object *o=&objects[i];
        if(o->handle_live && o->owner_slot==slot && o->handle==handle)
            return o;
    }
    return NULL;
}
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
static struct gem_object *find_any(unsigned slot,uint32_t handle) {
    struct gem_object *o=find_handle(slot,handle);
    if(o)return o;
    struct gem_import *entry=find_import(slot,handle);
    return entry?entry->source:NULL;
}
static void import_drop(struct gem_import *entry) {
    if(!entry || !entry->live)__builtin_trap();
    struct gem_object *o=entry->source;
    unsigned source_slot=o->owner_slot;
    *entry=(struct gem_import){0};
    /* The pin belongs to the imported GEM handle, not its numeric value. */
    o->vm.put(o);
    nas_fs_drop_kernel_description(source_slot);
}
#endif
static void object_put(struct gem_object *o) {
    if(!o || !o->refs)__builtin_trap();
    if(--o->refs)return;
    /* A zero owner count means no VMA references remain. Their PTE refs
     * have already been dropped (or must be dropped by ordinary MM unmap). */
    for(unsigned i=0;i<o->pages;i++)
        if(o->frames[i] && !nas_frame_put(o->frames[i]))
            __builtin_trap();
    if(o->frames && !nas_heap_free(o->frames))__builtin_trap();
    *o=(struct gem_object){0};
}
static bool vm_get(void *context) {
    struct gem_object *o=context;
    if(!o || !o->frames || !o->refs || o->refs==UINT32_MAX)return false;
    ++o->refs;
    return true;
}
static void vm_put(void *context) {object_put(context);}
static int vm_page(void *context,uint64_t offset,uint64_t *out) {
    struct gem_object *o=context;
    if(!out)return -EINVAL;
    *out=0;
    if(!o || !o->refs || !o->frames ||
       (offset&(GEM_PAGE-1U)) || offset<o->mmap_offset ||
       offset-o->mmap_offset>=o->rounded_bytes)return -EINVAL;
    unsigned index=(unsigned)((offset-o->mmap_offset)/GEM_PAGE);
    if(index>=o->pages || !o->frames[index])return -EIO;
    *out=o->frames[index];
    return 0;
}
int nas_drm_gem_create(unsigned slot,uint32_t width,uint32_t height,
                       uint32_t bpp,uint32_t flags,
                       struct nas_drm_gem_created *out) {
    if(!out || slot>=NAS_OPEN_FILE_LIMIT)return -EINVAL;
    *out=(struct nas_drm_gem_created){0};
    if(!width || !height || !bpp || bpp>32U || flags)return -EINVAL;
    uint64_t bits=(uint64_t)width*bpp;
    uint64_t pitch=((bits+7U)/8U+3U)&~UINT64_C(3);
    if(!pitch || pitch>UINT32_MAX || height>UINT64_MAX/pitch)
        return -EINVAL;
    uint64_t size=pitch*height;
    if(!size || size>GEM_MAX_BYTES)return -ENOMEM;
    uint64_t rounded=(size+GEM_PAGE-1U)&~(GEM_PAGE-1U);
    unsigned pages=(unsigned)(rounded/GEM_PAGE);
    if(next_handle==UINT32_MAX ||
       next_offset>INT64_MAX-rounded-GEM_PAGE)return -ENOSPC;
    struct gem_object *o=NULL;
    for(unsigned i=0;i<GEM_MAX_OBJECTS;i++)
        if(!objects[i].refs) {o=&objects[i];break;}
    if(!o) {
        /* Distinguish exhaustion of the GLOBAL real GEM object ledger from
         * the per-File VirGL handle limit. Never enlarge either blindly:
         * the correct fix may be delayed teardown or missing GEM_CLOSE. */
        static unsigned full_reports;
        if(full_reports++<12U) {
            nas_print("[GEM POOL FULL] requester_slot=");nas_dec(slot);
            nas_print(" objects=");nas_dec(GEM_MAX_OBJECTS);
            unsigned live_on_slot=0,held_by_vma=0;
            for(unsigned i=0;i<GEM_MAX_OBJECTS;i++) {
                if(objects[i].owner_slot==slot)live_on_slot++;
                if(objects[i].refs && !objects[i].handle_live)held_by_vma++;
            }
            nas_print(" requester_objects=");nas_dec(live_on_slot);
            nas_print(" handle_closed_but_pinned=");nas_dec(held_by_vma);
            nas_print("\n");
        }
        return -ENOSPC;
    }
    uint64_t *frames=nas_heap_calloc(pages,sizeof(*frames));
    if(!frames)return -ENOMEM;
    unsigned allocated=0;
    for(;allocated<pages;allocated++) {
        frames[allocated]=nas_frame_alloc();
        if(!frames[allocated])break;
    }
    if(allocated!=pages) {
        for(unsigned i=0;i<allocated;i++)
            if(!nas_frame_put(frames[i]))__builtin_trap();
        if(!nas_heap_free(frames))__builtin_trap();
        return -ENOMEM;
    }
    *o=(struct gem_object){
        .frames=frames,.size=size,.rounded_bytes=rounded,
        .mmap_offset=next_offset,.handle=next_handle++,
        .pitch=(uint32_t)pitch,.pages=pages,.owner_slot=slot,
        .refs=1,.handle_live=true
    };
    o->vm=(struct nas_vm_device){
        .context=o,.extent_bytes=o->mmap_offset+rounded,
        .get=vm_get,.put=vm_put,.page=vm_page
    };
    next_offset+=rounded+GEM_PAGE;
    *out=(struct nas_drm_gem_created){
        .handle=o->handle,.pitch=o->pitch,.size=size
    };
    return 0;
}
/* Experimental original-TGOSKits GPU backing reuses the EXISTING GEM
 * page/VMA ownership rather than introducing a second memory allocator.
 * The GPU BO handle is chosen by its File-local upstream VirtGPU bridge;
 * the existing GEM cookie/mmap and VMA refcount apply unchanged.
 */
int nas_drm_gem_tgos_backing_create(unsigned slot,uint32_t handle,uint32_t bytes) {
    if(!handle || !bytes || bytes>GEM_MAX_BYTES ||
       slot>=NAS_OPEN_FILE_LIMIT || find_handle(slot,handle))
        return -EINVAL;
    /* Reuse the already-proven page allocator with 8 bits per byte and
     * one row. Bytes must be dword-aligned, as required by DRM pitches. */
    if(bytes&3U)return -EINVAL;
    struct nas_drm_gem_created created={0};
    int rc=nas_drm_gem_create(slot,bytes,1U,8U,0U,&created);
    if(rc)return rc;
    struct gem_object *o=find_handle(slot,created.handle);
    if(!o || o->size!=bytes || o->pitch!=bytes)__builtin_trap();
    o->handle=handle;
    return 0;
}
/* A Rust-created, real VirGL 2D resource can also be a KMS framebuffer
 * after host transfer has retired its fence. The image layout is set while
 * still exclusively owned by the creating OpenFile, before the resource is
 * exposed to userspace. Physical GEM backing remains page rounded. */
int nas_drm_gem_tgos_image_layout(unsigned slot,uint32_t handle,
                                  uint32_t width,uint32_t height,
                                  uint32_t pitch) {
    struct gem_object *o=find_handle(slot,handle);
    /* Real VirGL BOs can have a padded source row stride. Rust's
     * RESOURCE_CREATE owner already checked image format, one-plane
     * geometry, alignment and the bounded page-rounded backing; do not
     * overwrite that physical stride with width*4 here. Ordinary dumb GEM
     * buffers remain unchanged. */
    if(!o || o->tgos_image || !width || !height || !pitch ||
       width>UINT32_MAX/4U || pitch<width*4U || (pitch&3U) ||
       (uint64_t)pitch*height>o->size)return -EINVAL;
    o->pitch=pitch;
    o->image_width=width;
    o->image_height=height;
    o->tgos_image=true;
    return 0;
}
int nas_drm_gem_tgos_image_info(unsigned slot,uint32_t handle,
                                uint32_t *width,uint32_t *height) {
    if(!width || !height)return -EINVAL;
    *width=0;*height=0;
    struct gem_object *o=
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
        find_any(slot,handle);
#else
        find_handle(slot,handle);
#endif
    if(!o || !o->tgos_image)return -ENOENT;
    *width=o->image_width;
    *height=o->image_height;
    return 0;
}
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
int nas_drm_gem_tgos_image_source(unsigned slot,uint32_t handle,
                                  uint32_t *source_slot,uint32_t *source_handle) {
    if(!source_slot || !source_handle)return -EINVAL;
    *source_slot=0;*source_handle=0;
    struct gem_object *o=find_any(slot,handle);
    if(!o || !o->tgos_image)return -ENOENT;
    *source_slot=(uint32_t)o->owner_slot;
    *source_handle=o->handle;
    return 0;
}
static bool is_dmabuf_slot(unsigned slot) {
    return slot<NAS_OPEN_FILE_LIMIT &&
        nas_open_files[slot].ops==nas_fs_ops_for_kind(FD_GPU_DMABUF);
}
/* Only the actual original 3D resource has a valid DRI texture and
 * VMA-backed backing. Do not advertise PRIME on CPU dumb GEM buffers. */
int nas_drm_gem_dmabuf_export(unsigned source_slot,uint32_t handle,
                              unsigned dmabuf_slot) {
    if(!is_dmabuf_slot(dmabuf_slot))return -EBADF;
    struct gem_object *o=find_handle(source_slot,handle);
    if(!o || !o->tgos_image || !handle ||
       handle>NAS_TGOS_MAX_RENDER_BOS)return -EINVAL;
    if(nas_open_files[dmabuf_slot].private.provider)return -EBUSY;
    if(!nas_fd_hold_description(source_slot))return -EBUSY;
    if(!o->vm.get(o)) {
        nas_fs_drop_kernel_description(source_slot);
        return -EBUSY;
    }
    nas_open_files[dmabuf_slot].private.provider=o;
    return 0;
}
void nas_drm_gem_dmabuf_release(unsigned dmabuf_slot) {
    if(dmabuf_slot>=NAS_OPEN_FILE_LIMIT)return;
    struct gem_object *o=nas_open_files[dmabuf_slot].private.provider;
    nas_open_files[dmabuf_slot].private.provider=NULL;
    if(!o)return;
    unsigned owner=o->owner_slot;
    o->vm.put(o);
    nas_fs_drop_kernel_description(owner);
}
int nas_drm_gem_dmabuf_import(unsigned dmabuf_slot,unsigned target_slot,
                              uint32_t *out_handle) {
    if(!out_handle || target_slot>=NAS_OPEN_FILE_LIMIT ||
       !is_dmabuf_slot(dmabuf_slot))return -EINVAL;
    *out_handle=0;
    struct gem_object *o=nas_open_files[dmabuf_slot].private.provider;
    if(!o || !o->refs || !o->tgos_image)return -ENOENT;
    if(o->owner_slot==target_slot) {
        if(!o->handle_live)return -ENOENT;
        *out_handle=o->handle;
        return 0;
    }
    for(unsigned i=0;i<GEM_IMPORT_MAX;i++) {
        struct gem_import *e=&imports[i];
        if(e->live && e->slot==target_slot && e->source==o) {
            *out_handle=e->handle;return 0;
        }
    }
    struct gem_import *entry=NULL;
    for(unsigned i=0;i<GEM_IMPORT_MAX;i++)
        if(!imports[i].live) {entry=&imports[i];break;}
    if(!entry || next_handle==UINT32_MAX)return -ENOSPC;
    if(!nas_fd_hold_description(o->owner_slot))return -EBUSY;
    if(!o->vm.get(o)) {
        nas_fs_drop_kernel_description(o->owner_slot);
        return -EBUSY;
    }
    *entry=(struct gem_import){
        .source=o,.slot=target_slot,.handle=next_handle++,.live=true
    };
    *out_handle=entry->handle;
    return 0;
}
bool nas_drm_gem_tgos_external_pins(unsigned slot,uint32_t handle) {
    struct gem_object *o=find_handle(slot,handle);
    if(!o)return false;
    for(unsigned i=0;i<GEM_IMPORT_MAX;i++)
        if(imports[i].live && imports[i].source==o)return true;
    for(unsigned i=0;i<NAS_OPEN_FILE_LIMIT;i++)
        if(is_dmabuf_slot(i) &&
           nas_open_files[i].private.provider==o)return true;
    return false;
}
#endif

int nas_drm_gem_tgos_backing_count(unsigned slot,uint32_t handle,
                                   uint32_t *out_count) {
    if(!out_count)return -EINVAL;
    struct gem_object *o=find_handle(slot,handle);
    if(!o)return -ENOENT;
    *out_count=o->pages;
    return 0;
}
int nas_drm_gem_tgos_backing_page(unsigned slot,uint32_t handle,
                                  uint32_t page,uint64_t *out_pa) {
    if(!out_pa)return -EINVAL;
    struct gem_object *o=find_handle(slot,handle);
    if(!o || page>=o->pages || !o->frames[page])return -ENOENT;
    *out_pa=o->frames[page];
    return 0;
}
int nas_drm_gem_map_offset(unsigned slot,uint32_t handle,uint64_t *out) {
    if(!out || slot>=NAS_OPEN_FILE_LIMIT)return -EINVAL;
    *out=0;
    struct gem_object *o=find_handle(slot,handle);
    if(!o)return -EINVAL;
    *out=o->mmap_offset;
    return 0;
}
int nas_drm_gem_destroy(unsigned slot,uint32_t handle) {
    if(slot>=NAS_OPEN_FILE_LIMIT)return -EINVAL;
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    struct gem_import *entry=find_import(slot,handle);
    if(entry) {import_drop(entry);return 0;}
#endif
    struct gem_object *o=find_handle(slot,handle);
    if(!o)return -EINVAL;
    o->handle_live=false;
    object_put(o);
    return 0;
}
int nas_drm_gem_mmap_pin(unsigned slot,uint64_t offset,
                         struct nas_vm_device **out) {
    if(!out || slot>=NAS_OPEN_FILE_LIMIT)return -EINVAL;
    *out=NULL;
    for(unsigned i=0;i<GEM_MAX_OBJECTS;i++) {
        struct gem_object *o=&objects[i];
        if(!o->handle_live || o->owner_slot!=slot ||
           offset<o->mmap_offset ||
           offset-o->mmap_offset>=o->rounded_bytes)continue;
        if(!o->vm.get(o))return -EBUSY;
        *out=&o->vm;
        return 0;
    }
    return -EINVAL;
}
int nas_drm_gem_pin_fb(unsigned slot,uint32_t handle,
                       struct nas_vm_device **out,uint64_t *bytes,
                       uint32_t *pitch) {
    if(!out || !bytes || !pitch)return -EINVAL;
    *out=NULL;*bytes=0;*pitch=0;
    struct gem_object *o=
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
        find_any(slot,handle);
#else
        find_handle(slot,handle);
#endif
    if(!o)return -ENOENT;
    if(!vm_get(o))return -EBUSY;
    *out=&o->vm;
    *bytes=o->size;
    *pitch=o->pitch;
    return 0;
}
int nas_drm_gem_copy_from(struct nas_vm_device *owner,uint64_t offset,
                           uint8_t *dst,uint64_t bytes) {
    if(!owner || !dst)return -EINVAL;
    struct gem_object *o=owner->context;
    if(!o || &o->vm!=owner || !o->refs || !o->frames ||
       offset>o->size || bytes>o->size-offset)return -EINVAL;
    uint64_t done=0;
    while(done<bytes) {
        uint64_t at=offset+done;
        unsigned page=(unsigned)(at/GEM_PAGE);
        uint64_t within=at%GEM_PAGE;
        uint64_t chunk=GEM_PAGE-within;
        if(chunk>bytes-done)chunk=bytes-done;
        if(page>=o->pages || !o->frames[page])return -EIO;
        memcpy(dst+done,(const void *)(uintptr_t)
               (nas_hhdm_offset()+o->frames[page]+within),(size_t)chunk);
        done+=chunk;
    }
    return 0;
}
void nas_drm_gem_file_release(unsigned slot) {
    if(slot>=NAS_OPEN_FILE_LIMIT)return;
#if defined(NAS_EXPERIMENT_TGOS_GPU_OWNER)
    for(unsigned i=0;i<GEM_IMPORT_MAX;i++)
        if(imports[i].live && imports[i].slot==slot)
            import_drop(&imports[i]);
#endif
    for(unsigned i=0;i<GEM_MAX_OBJECTS;i++) {
        struct gem_object *o=&objects[i];
        if(o->handle_live && o->owner_slot==slot) {
            o->handle_live=false;
            object_put(o);
        }
    }
}
