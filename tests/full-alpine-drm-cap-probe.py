#!/usr/bin/env python3
"""Exercise Linux DRM_GET_CAP UAPI on both real VirtIO GPU device nodes.

The stock Alpine Xorg/modesetting path requires DRM_CAP_DUMB_BUFFER == 1
on card0. PRIME import/export == 3 is a BITMASK that must never leak into
any other cap. This test uses unmodified Python's fcntl.ioctl against the
NaSeed kernel, not a simulated Xorg or a fabricated /dev/dri endpoint.
"""
import fcntl
import os
import struct

DRM_IOCTL_GET_CAP = 0xC010640C
DRM_CAP_DUMB_BUFFER = 1
DRM_CAP_PRIME = 5
DRM_CAP_TIMESTAMP_MONOTONIC = 6

def get_cap(fd, cap):
    req=bytearray(struct.pack("=QQ",cap,0))
    fcntl.ioctl(fd,DRM_IOCTL_GET_CAP,req,True)
    identifier,value=struct.unpack("=QQ",req)
    assert identifier==cap, (identifier,cap)
    return value

for path,dumb in (("/dev/dri/card0",1),("/dev/dri/renderD128",0)):
    fd=os.open(path,os.O_RDWR|os.O_CLOEXEC)
    try:
        expected={1:dumb,2:0,3:0,4:0,5:3,6:1,7:0,
                  0x10:0,0x11:0,0x12:0,0x13:0,0x14:0}
        for cap,want in expected.items():
            actual=get_cap(fd,cap)
            assert actual==want,(path,cap,actual,want)
            print(f"DRM_CAP {path} cap={cap} value={actual}",flush=True)
    finally:
        os.close(fd)

print("NASEED_STOCK_XORG_REAL_DRM_CAPABILITIES_PASS",flush=True)
