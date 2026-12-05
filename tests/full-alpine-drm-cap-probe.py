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
DRM_CAP_DUMB_PREFER_SHADOW = 4
DRM_CAP_PRIME = 5
DRM_CAP_TIMESTAMP_MONOTONIC = 6

def get_cap(fd, cap):
    req=bytearray(struct.pack("=QQ",cap,0))
    fcntl.ioctl(fd,DRM_IOCTL_GET_CAP,req,True)
    identifier,value=struct.unpack("=QQ",req)
    assert identifier==cap, (identifier,cap)
    return value

def expected_caps(is_render):
    dumb=0 if is_render else 1
    # The live card0 dumb GEM is CPU-backed and copied to the actual 2D
    # output. Only the primary node truthfully prefers ShadowFB.
    return {DRM_CAP_DUMB_BUFFER:dumb,2:0,3:0,
            DRM_CAP_DUMB_PREFER_SHADOW:dumb,DRM_CAP_PRIME:3,
            DRM_CAP_TIMESTAMP_MONOTONIC:1,7:0,
            0x10:0,0x11:0,0x12:0,0x13:0,0x14:0}


def main():
    for path,is_render in (("/dev/dri/card0",False),("/dev/dri/renderD128",True)):
        fd=os.open(path,os.O_RDWR|os.O_CLOEXEC)
        try:
            for cap,want in expected_caps(is_render).items():
                actual=get_cap(fd,cap)
                assert actual==want,(path,cap,actual,want)
                print(f"DRM_CAP {path} cap={cap} value={actual}",flush=True)
        finally:
            os.close(fd)
    print("NASEED_STOCK_XORG_REAL_DRM_CAPABILITIES_PASS",flush=True)


if __name__ == "__main__":
    main()
