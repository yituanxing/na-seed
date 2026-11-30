#!/usr/bin/env python3
"""Fail-closed genuine Void musl Xfce Live boot on NaSeed (x86_64)."""
from pathlib import Path
import os
import pexpect
import subprocess
import sys
import time

# Preserve every byte of the real guest console in the artifact while
# forwarding it to the live Actions log. Prior feedback came only after
# QEMU exited, hiding a failed Xorg for several minutes.
class LiveSerial:
    def __init__(self, archive):
        self.archive = archive
    def write(self, data):
        self.archive.write(data)
        sys.stdout.write(data)
        sys.stdout.flush()
        return len(data)
    def flush(self):
        self.archive.flush()
        sys.stdout.flush()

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
# GitHub x86 Linux runners may expose nested hardware virtualization.
# Use KVM when usable; QEMU itself falls back to TCG if its KVM init
# fails. An unavailable /dev/kvm must not make correctness CI fail.
accel = "kvm:tcg" if Path("/dev/kvm").exists() and os.access(
    "/dev/kvm", os.R_OK | os.W_OK) else "tcg"
print(f"VOID_QEMU_ACCEL_POLICY={accel}", flush=True)
args = [
    "-m", "3072M", "-smp", "1", "-M", f"q35,accel={accel}", "-cpu", "qemu64",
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
qemu_started = time.monotonic()
print("VOID_QEMU_START", flush=True)
with (work / "void-serial.log").open("w") as log:
    guest = pexpect.spawn("qemu-system-x86_64", args, encoding="utf-8",
                          codec_errors="replace", timeout=120)
    guest.logfile_read = LiveSerial(log)
    try:
        # Real Xfce is the first acceptance goal. Do not block its
        # observation on a *different* tty/login/PAM bug. The guest-side
        # Full original Void Xfce starts xfwm4/xfdesktop after 200+ host
        # seconds under software-emulated QEMU. The old 260-second host
        # timeout preempted the guest's own 160-iteration observer before
        # panel startup or final diagnostics. This is a longer observation
        # window, not a weaker desktop or screenshot acceptance check.
        # observer reads real pidof() and service logs and prints over the
        # physical serial console; it does not manufacture any GUI process.
        outcome = guest.expect([
            "VOID_DESKTOP_OBSERVER_PASS_REAL_XFCE_PROCESSES",
            "VOID_DESKTOP_OBSERVER_FAIL_REAL_XFCE_PROCESSES",
            # A real kernel assertion stops all guest forward progress.
            # Fail the QEMU run immediately instead of waiting 600 seconds
            # to mislabel a known dangling-File panic as desktop timeout.
            # Match only the COMPLETE fatal line. Matching the early
            # "[FD PREMATURE FINAL]" prefix killed QEMU while the kernel
            # was still printing closer_pid, owner_pid, fd, kind and slot,
            # making this persistent refcount failure impossible to triage.
            r"\[FAIL\] M1 [^\r\n]*\r?\n",
            "Cannot continue due to errors above",
            pexpect.EOF, pexpect.TIMEOUT
        ], timeout=600)
        if outcome != 0:
            labels = ("desktop process failure",
                      "kernel M1 fatal assertion (full serial identity captured)",
                      "runit emergency shell", "QEMU serial EOF",
                      "guest desktop timeout")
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
        print(f"VOID_QEMU_TIME_TO_ERROR_SECONDS={time.monotonic()-qemu_started:.1f}", flush=True)
    finally:
        # The disk under test is disposable and is never cached.
        # An unrelated broken tty cannot block job teardown for two minutes.
        if guest.isalive():
            guest.terminate(force=True)
        guest.close()
if errors:
    raise SystemExit("VOID_ORIGINAL_XFCE_FINAL_FAIL: " + "; ".join(errors))
print(f"VOID_QEMU_TOTAL_SECONDS={time.monotonic()-qemu_started:.1f}", flush=True)
print("VOID_ORIGINAL_XFCE_FULL_DESKTOP_PASS", flush=True)
