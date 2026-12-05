#!/usr/bin/env python3
"""Real SDL X11 viewport + native NaSeed KMS pixel evidence for Kali Xfce.

Original Kali processes must be independently confirmed before calling this.
Never accept a black Xorg surface, login greeter, colored popup, or fake test
pixel as a complete Xfce desktop. This is a copy of the proven Void XWD
decode/viewport/coverage *method*, isolated from Void's successful CI.
"""
import pathlib
import re
import struct
import subprocess
import time
import pexpect

def capture_xwd(work, name):
    path = work / (name + ".xwd")
    subprocess.run(["xwd", "-root", "-screen", "-silent", "-out", str(path)],
                   check=True, timeout=20)
    raw = path.read_bytes()
    if len(raw) < 100:
        raise RuntimeError("truncated XWD")
    h = struct.unpack(">25I", raw[:100])
    head,version,form,depth,width,height = h[:6]
    order,bpp,stride = h[7],h[11],h[12]
    if (version!=7 or form!=2 or depth!=24 or width!=1280
            or height!=800 or order!=0 or bpp not in (24,32)
            or stride < width*(bpp//8)
            or (h[14],h[15],h[16]) != (0x00ff0000,0x0000ff00,0x000000ff)):
        raise RuntimeError(f"unexpected real XWD format: {h!r}")
    off=head+h[19]*12
    if len(raw)!=off+height*stride:
        raise RuntimeError("misaligned real XWD size")
    pix=memoryview(raw)[off:]
    bppbytes=bpp//8
    rgb=bytearray(width*height*3)
    for y in range(height):
        row=pix[y*stride:y*stride+width*bppbytes]
        dst=y*width*3
        rgb[dst:dst+width*3:3]=row[2::bppbytes]
        rgb[dst+1:dst+width*3:3]=row[1::bppbytes]
        rgb[dst+2:dst+width*3:3]=row[0::bppbytes]
    return bytes(rgb)

def qemu_viewport():
    t=subprocess.check_output(["xwininfo","-root","-tree"],text=True,timeout=20)
    a=[]
    for m in re.finditer(r'(?m)^\s*0x[0-9a-fA-F]+\s+"QEMU":.*?\s+(\d+)x(\d+)\+(\d+)\+(\d+)',t):
        w,h,x,y=map(int,m.groups())
        if 0<=x and 0<=y and w>0 and h>0 and x+w<=1280 and y+h<=800:
            a.append((x,y,w,h))
    return max(a,key=lambda x:x[2]*x[3]) if a else None

def crop(rgb, rect):
    x,y,w,h=rect
    return b"".join(rgb[(row*1280+x)*3:(row*1280+x+w)*3]
                    for row in range(y,y+h))

def metrics(rgb,width,height):
    if len(rgb)!=width*height*3:
        raise RuntimeError("invalid viewport pixels")
    samples={}
    for y in range(0,height,8):
        for x in range(0,width,8):
            t=min(3,y*4//height)*6+min(5,x*6//width)
            v=rgb[(y*width+x)*3:(y*width+x+1)*3]
            hit=max(v)>24
            n,f=samples.get(t,(0,0))
            samples[t]=(n+1,f+int(hit))
    colored=sum(p[1] for p in samples.values())
    total=sum(p[0] for p in samples.values())
    regions=sum(1 for n,f in samples.values() if n and f/n>=0.08)
    columns=sum(1 for c in range(6)
                if any((r*6+c in samples and
                        samples[r*6+c][1]/samples[r*6+c][0]>=0.08)
                       for r in range(4)))
    back=totalback=0
    for y in range(int(height*0.20),int(height*0.85),8):
        for x in range(int(width*0.85),int(width*0.98),8):
            totalback+=1
            if max(rgb[(y*width+x)*3:(y*width+x+1)*3])>24:
                back+=1
    colorcount=len({rgb[i:i+3] for i in range(0,len(rgb),111)})
    return colored/max(1,total),regions,columns,back/max(1,totalback),colorcount

def actual_kms(serial):
    # This is from the actual NaSeed kernel physical GPU scanout readback.
    matches=re.findall(
        r"\[KMS ACTUAL FRAME\] fb=(\d+) samples=(\d+) colors=(\d+) nonblack=(\d+).*?present_ok=(\d+)",
        serial)
    candidates=[(int(c),int(n),int(s))
                for fb,s,c,n,ok in matches if ok=="1"]
    return max(candidates,default=(0,0,0))

def validate(work,guest,serial_path,attempts=45):
    for attempt in range(attempts):
        # Keep consuming the *real* guest UART while the host samples SDL;
        # a full virtio/DRM debug buffer must not stall guest progress.
        try:
            guest.expect([pexpect.TIMEOUT,pexpect.EOF],timeout=1)
        except (pexpect.EOF,pexpect.TIMEOUT):
            pass
        if not guest.isalive():
            raise RuntimeError("native NaSeed QEMU exited during real pixels")
        try:
            rect=qemu_viewport()
            if rect is None:
                print(f"KALI_NASEED_GPU_NO_QEMU_VIEWPORT attempt={attempt}",flush=True)
                time.sleep(1)
                continue
            host=capture_xwd(work,f"kali-screen-{attempt}")
            x,y,w,h=rect
            visible=crop(host,rect)
            coverage,regions,columns,backdrop,colors=metrics(visible,w,h)
            kmscolors,kmsnonblack,kmssamples=actual_kms(serial_path.read_text(errors="replace"))
            print(f"KALI_NASEED_GPU_SCREEN attempt={attempt} colors={colors} coverage={coverage:.3f} regions={regions} columns={columns} backdrop={backdrop:.3f} kmscolors={kmscolors} kmsnonblack={kmsnonblack} kmssamples={kmssamples}",flush=True)
            if (colors>=80 and coverage>=0.15 and regions>=6 and columns>=4
                    and backdrop>=0.30 and kmscolors>=80 and kmsnonblack>=3000):
                final=work/"kali-verified-full-xfce.xwd"
                (work/f"kali-screen-{attempt}.xwd").rename(final)
                print("KALI_NASEED_ORIGINAL_XFCE_FULL_DESKTOP_PIXELS_PASS",flush=True)
                return True
        except (OSError,ValueError,RuntimeError,subprocess.SubprocessError) as exc:
            print(f"KALI_NASEED_GPU_DIAG attempt={attempt} error={exc}",flush=True)
        time.sleep(1)
    return False
