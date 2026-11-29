#!/usr/bin/env python3
"""REAL QEMU VirtIO-GPU 3D BO -> fenced host readback -> KMS 2D scanout.

Uses Alpine's original Python and the existing Linux DRM/VirtGPU ioctls on a
separate renderD128 and card0 files. It proves real PRIME FD export/import
and KMS GPU buffer sharing; it does not claim zero-copy or Weston itself.
All test pixels are uploaded to the actual QEMU 3D resource first, then erased
from the CPU backing. The KMS SETCRTC path must use the original TGOSKits
3D TRANSFER_FROM_HOST + fence to restore the exact bytes before presenting.
"""
import ctypes as C
import errno
import fcntl
import mmap
import os
import struct

CREATE_3D = 0xC0386444
VIRTGPU_MAP = 0xC0106441
TRANSFER_TO_HOST = 0xC02C6447
ADDFB2 = 0xC06864B8
SETCRTC = 0xC06864A2
RMFB = 0xC00464AF
GEM_CLOSE = 0x40086409
GETCAP = 0xC010640C
PRIME_HANDLE_TO_FD = 0xC00C642D
PRIME_FD_TO_HANDLE = 0xC00C642E
WIDTH, HEIGHT, PITCH = 800, 600, 3200
LOGICAL = PITCH * HEIGHT
ALLOCATED = (LOGICAL + 4095) & ~4095

libc = C.CDLL(None, use_errno=True)
libc.ioctl.argtypes = [C.c_int, C.c_long, C.c_void_p]
libc.ioctl.restype = C.c_int


def ioctl(fd, request, data):
    # Linux ioctl C API accepts a signed int request then passes a long
    # register; NaSeed must implement the exact sign-extended ABI.
    code = C.c_int32(request).value
    rc = libc.ioctl(fd, code, C.byref(data))
    if rc < 0:
        err = C.get_errno()
        raise OSError(err, f"real ioctl 0x{request:08x} rejected")
    return rc


class Resource(C.Structure):
    _fields_ = [(f, C.c_uint32) for f in (
        "target", "format", "bind", "width", "height", "depth", "array_size",
        "last_level", "nr_samples", "flags", "bo_handle", "res_handle",
        "size", "stride",
    )]


class GpuMap(C.Structure):
    _fields_ = [("offset", C.c_uint64), ("handle", C.c_uint32),
                ("pad", C.c_uint32)]


class PrimeHandle(C.Structure):
    _fields_ = [("handle", C.c_uint32), ("flags", C.c_uint32),
                ("fd", C.c_int32)]


class FB2(C.Structure):
    _fields_ = [("fb_id", C.c_uint32), ("width", C.c_uint32),
                ("height", C.c_uint32), ("format", C.c_uint32),
                ("flags", C.c_uint32), ("handles", C.c_uint32 * 4),
                ("pitches", C.c_uint32 * 4), ("offsets", C.c_uint32 * 4),
                ("modifiers", C.c_uint64 * 4)]


class Mode(C.Structure):
    _fields_ = [("clock", C.c_uint32),
                *[(f, C.c_uint16) for f in (
                    "hdisplay", "hsync_start", "hsync_end", "htotal", "hskew",
                    "vdisplay", "vsync_start", "vsync_end", "vtotal", "vscan")],
                ("vrefresh", C.c_uint32), ("flags", C.c_uint32),
                ("type", C.c_uint32), ("name", C.c_char * 32)]


class CRTC(C.Structure):
    _fields_ = [("connectors", C.c_uint64),
                *[(f, C.c_uint32) for f in (
                    "count_connectors", "crtc_id", "fb_id", "x", "y",
                    "gamma_size", "mode_valid")], ("mode", Mode)]


assert (C.sizeof(Resource), C.sizeof(GpuMap), C.sizeof(FB2),
        C.sizeof(Mode), C.sizeof(CRTC)) == (56, 16, 104, 68, 104)

source_fd = os.open("/dev/dri/renderD128", os.O_RDWR | os.O_CLOEXEC)
fd = os.open("/dev/dri/card0", os.O_RDWR | os.O_CLOEXEC)
fbid = None
bo_handle = None
imported_handle = None
imported_closed = False
export_fd = None
pixels = None
try:
    for drm_fd, label in ((source_fd, "renderD128"), (fd, "card0")):
        prime = (C.c_uint64 * 2)(5, 0)
        ioctl(drm_fd, GETCAP, prime)
        assert prime[1] == 3, (
            f"{label} lacks genuine PRIME import/export: {prime[1]:#x}")
    print("TGOS_GPU_KMS_REAL_PRIME_CAP_PASS", flush=True)

    req = Resource(2, 1, 2, WIDTH, HEIGHT, 1, 1, 0, 0, 0, 0, 0,
                   LOGICAL, PITCH)
    ioctl(source_fd, CREATE_3D, req)
    bo_handle = req.bo_handle
    assert bo_handle and req.res_handle and req.size == ALLOCATED, (
        bo_handle, req.res_handle, req.size, ALLOCATED)
    print("TGOS_GPU_KMS_REAL_VIRGL_3D_RESOURCE_PASS", flush=True)

    gpu_map = GpuMap(0, bo_handle, 0)
    ioctl(source_fd, VIRTGPU_MAP, gpu_map)
    assert gpu_map.offset >= 0x10000000 and gpu_map.offset % 4096 == 0
    pixels = mmap.mmap(source_fd, ALLOCATED, flags=mmap.MAP_SHARED,
                       prot=mmap.PROT_READ | mmap.PROT_WRITE,
                       offset=gpu_map.offset)

    # Repeating a nonzero pixel across the entire host DMA extent catches
    # partial copies, but we also test two independently coloured corners.
    color = bytes((0x34, 0x83, 0xD1, 0xFF))
    corner = bytes((0x11, 0xC8, 0x49, 0xFF))
    pixels[:LOGICAL] = color * (WIDTH * HEIGHT)
    pixels[LOGICAL - 4:LOGICAL] = corner

    # Original TGOSKits sends a real RESOURCE_TRANSFER_TO_HOST_3D to QEMU.
    transfer = struct.pack("=11I", bo_handle, 0, 0, 0, WIDTH, HEIGHT, 1,
                           0, 0, PITCH, LOGICAL)
    fcntl.ioctl(source_fd, TRANSFER_TO_HOST, transfer)
    print("TGOS_GPU_KMS_REAL_HOST_UPLOAD_PASS", flush=True)
    # Destroy the CPU copy BEFORE KMS: a pass without a real GPU->guest
    # readback would now leave a black scanout and black mapped pixels.
    pixels[:LOGICAL] = b"\x00" * LOGICAL
    assert pixels[:64] == b"\x00" * 64

    # Export an actual source GPU buffer as a Linux DMA-BUF fd; import the
    # very same resource into a DIFFERENT card0 shared File. Neither handle
    # number nor the source GPU context is silently reused across Files.
    exported = PrimeHandle(bo_handle, 3, -1)
    ioctl(source_fd, PRIME_HANDLE_TO_FD, exported)
    export_fd = exported.fd
    assert export_fd is not None and export_fd >= 0
    imported = PrimeHandle(0, 0, export_fd)
    ioctl(fd, PRIME_FD_TO_HANDLE, imported)
    imported_handle = imported.handle
    assert imported_handle and imported_handle != bo_handle
    os.close(export_fd)
    export_fd = None  # KMS import must keep GPU owner alive WITHOUT PRIME fd
    print("TGOS_GPU_KMS_REAL_PRIME_EXPORT_IMPORT_PASS", flush=True)

    fb = FB2()
    fb.width = WIDTH
    fb.height = HEIGHT
    fb.format = 0x34325258  # DRM_FORMAT_XRGB8888
    fb.handles[0] = imported_handle
    fb.pitches[0] = PITCH
    ioctl(fd, ADDFB2, fb)
    fbid = fb.fb_id
    assert fbid
    print("TGOS_GPU_KMS_REAL_3D_FB_BIND_PASS", flush=True)

    # Linux GEM import-handle close is legal after FB creation: the KMS
    # framebuffer has its OWN object+source GPU OpenFile pins. The imported
    # handle and exported dma-buf fd can BOTH vanish before scanout.
    ioctl(fd, GEM_CLOSE, (C.c_uint32 * 2)(imported_handle, 0))
    imported_closed = True
    print("TGOS_GPU_KMS_IMPORTED_HANDLE_CLOSE_LIVE_FB_PASS", flush=True)

    # Original host Resource must nevertheless stay valid until RMFB.
    try:
        fcntl.ioctl(source_fd, GEM_CLOSE, struct.pack("=II", bo_handle, 0))
        raise AssertionError("KMS still uses this upstream GPU resource")
    except OSError as error:
        assert error.errno == errno.EBUSY, error
    print("TGOS_GPU_KMS_ACTIVE_BO_UNREF_GUARD_PASS", flush=True)

    # Standard Linux DRM MODE_SETCRTC, not a NaSeed-specific display API.
    # The mode values match the fixed mode reported by real card0 KMS.
    connector = C.c_uint32(44)
    mode = Mode()
    mode.clock = 40000
    mode.hdisplay, mode.hsync_start, mode.hsync_end = 800, 840, 968
    mode.htotal = 1056
    mode.vdisplay, mode.vsync_start, mode.vsync_end = 600, 601, 605
    mode.vtotal, mode.vrefresh = 628, 60
    mode.type = (1 << 3) | (1 << 6)
    mode.name = b"800x600"
    crtc = CRTC()
    crtc.connectors = C.addressof(connector)
    crtc.count_connectors = 1
    crtc.crtc_id = 42
    crtc.fb_id = fbid
    crtc.mode_valid = 1
    crtc.mode = mode
    ioctl(fd, SETCRTC, crtc)

    # KMS must have invoked the upstream fenced TRANSFER_FROM_HOST_3D
    # *before* copying its framebuffer into the existing 2D DisplayDevice.
    assert pixels[:64] == color * 16, (
        "host-to-guest GPU readback did not restore the first 16 pixels")
    assert pixels[LOGICAL - 4:LOGICAL] == corner, (
        "host-to-guest GPU readback lost the last pixel")
    print("TGOS_GPU_TO_KMS_UPSTREAM_FENCED_READBACK_PIXELS_PASS", flush=True)
    print("TGOS_GPU_KMS_REAL_SETCRTC_PRESENT_PASS", flush=True)
finally:
    if fbid:
        ioctl(fd, RMFB, C.c_uint32(fbid))
        print("TGOS_GPU_KMS_RMFB_RELEASE_PASS", flush=True)
    if imported_handle and not imported_closed:
        ioctl(fd, GEM_CLOSE, (C.c_uint32 * 2)(imported_handle, 0))
    if export_fd is not None:
        os.close(export_fd)
    if bo_handle:
        ioctl(source_fd, GEM_CLOSE, (C.c_uint32 * 2)(bo_handle, 0))
        print("TGOS_GPU_KMS_GPU_RESOURCE_FINAL_CLOSE_PASS", flush=True)
    if pixels:
        pixels.close()
    os.close(fd)
    os.close(source_fd)

print("TGOS_GPU_KMS_REAL_UPSTREAM_TRANSFER_BRIDGE_PASS", flush=True)
