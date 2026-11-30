#!/usr/bin/env python3
"""Fail-closed genuine Void musl Xfce Live boot on NaSeed (x86_64)."""
from pathlib import Path
import os
import pexpect
import subprocess
import sys
import time

work = Path(sys.argv[1]).resolve()
def screenshot(stage):
    path = work / (stage + ".xwd")
    subprocess.run(["xwd", "-root", "-silent", "-out", str(path)], check=True, timeout=30)
    rgb = subprocess.check_output(["convert", str(path), "-depth", "8",
                                   "-define", "ppm:format=raw", "rgb:-"], timeout=30)
    assert len(rgb) == 1280 * 800 * 3, f"unexpected host framebuffer {len(rgb)}"
    return rgb

before = screenshot("before")
firmware = next(Path(p) for p in
                ["/usr/share/OVMF/OVMF_CODE_4M.fd",
                 "/usr/share/OVMF/OVMF_CODE.fd"] if Path(p).is_file())
args = [
    "-m", "3072M", "-smp", "1", "-M", "q35", "-cpu", "qemu64",
    "-display", "sdl,gl=on", "-monitor", "none",
    "-serial", "stdio", "-no-reboot", "-no-shutdown", "-nic", "none",
    "-vga", "none",
    "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
    "-drive", f"if=pflash,unit=0,format=raw,file={firmware},readonly=on",
    "-cdrom", str(work / "boot.iso"),
    "-drive", f"if=none,id=root,format=raw,file={work / 'root.img'}",
    "-device", "virtio-blk-pci,drive=root,disable-legacy=on",
    "-device", "virtio-gpu-gl-pci,disable-legacy=on",
    "-device", "virtio-keyboard-pci,disable-legacy=on",
    "-device", "virtio-mouse-pci,disable-legacy=on",
]

def sample_changed(after):
    indices = range(0, len(after), 3 * 37)
    colors = len({after[i:i+3] for i in indices})
    changed = sum(before[i:i+3] != after[i:i+3] for i in indices)
    return colors, changed

errors = []
with (work / "void-serial.log").open("w") as log:
    guest = pexpect.spawn("qemu-system-x86_64", args, encoding="utf-8",
                          codec_errors="replace", timeout=120)
    guest.logfile_read = log
    try:
        # Real Xfce is the first acceptance goal. Do not block its
        # observation on a *different* tty/login/PAM bug. The guest-side
        # observer reads real pidof() and service logs and prints over the
        # physical serial console; it does not manufacture any GUI process.
        outcome = guest.expect([
            "VOID_DESKTOP_OBSERVER_PASS_REAL_XFCE_PROCESSES",
            "VOID_DESKTOP_OBSERVER_FAIL_REAL_XFCE_PROCESSES",
            "Cannot continue due to errors above",
            pexpect.EOF, pexpect.TIMEOUT
        ], timeout=260)
        if outcome != 0:
            labels = ("desktop process failure", "runit emergency shell",
                      "QEMU serial EOF", "guest desktop timeout")
            raise RuntimeError(labels[outcome-1])
        print("VOID_ORIGINAL_XFCE_PROCESS_GATE_PASS", flush=True)

        # Real host framebuffer pixel changes are mandatory in addition
        # to the five genuine original Xfce process names.
        for attempt in range(30):
            time.sleep(2)
            colors, changed = sample_changed(screenshot("void-desktop"))
            if colors >= 80 and changed >= 300:
                break
        else:
            raise RuntimeError("genuine QEMU VirGL desktop pixels not observed")
        print(f"VOID_ORIGINAL_XFCE_VIRGL_PIXELS_PASS colors={colors} changed={changed}",
              flush=True)
    except Exception as exc:
        errors.append(str(exc))
        print(f"VOID_ORIGINAL_XFCE_FAIL: {exc}", flush=True)
    finally:
        # The disk under test is disposable and is never cached.
        # An unrelated broken tty cannot block job teardown for two minutes.
        if guest.isalive():
            guest.terminate(force=True)
        guest.close()
if errors:
    raise SystemExit("VOID_ORIGINAL_XFCE_FINAL_FAIL: " + "; ".join(errors))
print("VOID_ORIGINAL_XFCE_FULL_DESKTOP_PASS", flush=True)
