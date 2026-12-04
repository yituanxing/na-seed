#!/usr/bin/env python3
"""Fail-closed diagnostic: original Kali preinstalled disk under native NaSeed.

Do NOT label merely reaching /sbin/init or showing a greeter as a full
desktop PASS. Continue to original Xfce session processes and authentic
host/GPU pixels in later acceptance work. This pilot identifies first ABI
boot failure and prints a concise milestone timeline.
"""
import os
import importlib.util
import pathlib
import pexpect
import re
import subprocess
import sys
import time

work = pathlib.Path(sys.argv[1]).resolve()
firmware = next((pathlib.Path(p) for p in (
    "/usr/share/OVMF/OVMF_CODE_4M.fd",
    "/usr/share/OVMF/OVMF_CODE.fd") if pathlib.Path(p).is_file()), None)
if not firmware:
    raise SystemExit("KALI_NASEED_BOOT_BLOCKED: original OVMF firmware not found")
accel = ("kvm:tcg" if pathlib.Path("/dev/kvm").exists()
         and os.access("/dev/kvm", os.R_OK | os.W_OK) else "tcg")
args = [
    "-m", "4096M", "-smp", "1", "-M", f"q35,accel={accel}",
    "-cpu", "qemu64", "-boot", "order=d",
    "-display", "sdl,gl=on", "-vga", "none",
    "-serial", "stdio", "-no-reboot", "-no-shutdown", "-nic", "none",
    "-drive", f"if=pflash,unit=0,format=raw,file={firmware},readonly=on",
    "-cdrom", str(work / "naseed-boot.iso"),
    "-drive", f"if=none,id=root,format=qcow2,file={work / 'naseed-boot-disposable.qcow2'}",
    "-device", "virtio-blk-pci,drive=root,disable-legacy=on",
    "-device", "virtio-gpu-gl-pci,disable-legacy=on",
    "-device", "virtio-keyboard-pci,disable-legacy=on",
    "-device", "virtio-mouse-pci,disable-legacy=on",
]
print(f"KALI_NASEED_QEMU_START accel={accel} original_kali_disk=qcow2-overlay", flush=True)

class Tee:
    def __init__(self, archive):
        self.archive = archive
    def write(self, data):
        self.archive.write(data)
        sys.stdout.write(data)
        sys.stdout.flush()
    def flush(self):
        self.archive.flush()
        sys.stdout.flush()

found = {"native_kernel": False, "pid1": False, "xfwm4": False,
         "xfdesktop": False, "panel": False, "lightdm": False,
         "xorg": False, "session": False}
visual_pass = False
fatal = ""
start = time.monotonic()
log = work / "kali-naseed-real-serial.log"
with log.open("w") as archive:
    guest = pexpect.spawn("qemu-system-x86_64", args,
                          encoding="utf-8", codec_errors="replace", timeout=12)
    guest.logfile_read = Tee(archive)
    try:
        # Real native kernel diagnostics and original binaries, never a host
        # process or a generated synthetic PASS marker.
        patterns = [
            # Must catch real physical-root failures immediately: an early
            # generic M191 prefix match otherwise consumes the error line
            # before a full ext4 error can be classified.
            r"\[M191 ROOT FAIL\] [^\r\n]*[\r\n]+",
            r"\[BOOT\] memory map entries=",
            r"\[EXEC\] replaced process with lwext4 ELF: [^\r\n]*[\r\n]+",
            r"\[FAIL\] [^\r\n]*[\r\n]+",
            r"Kernel panic[^\r\n]*[\r\n]+",
            r"\[M1\] entering actual ring 3",
            r"Freezing execution\.",
            # Read the entire real kernel ring before stopping. Match the
            # literal line, not an ANSI "\[" escape followed by a regex
            # character class, which can terminate a still-booting guest.
            re.escape("[ORIGINAL_PID1_PAUSE_SYSCALL_RING_END]") + r"[\r\n]+",
            pexpect.EOF, pexpect.TIMEOUT,
        ]
        deadline = start + 300
        while time.monotonic() < deadline:
            index = guest.expect(patterns, timeout=min(12, max(1,deadline-time.monotonic())))
            if index == 0:
                fatal = guest.match.group(0).strip()
                print("KALI_NASEED_REAL_ROOT_MOUNT_ERROR=" + fatal, flush=True)
                break
            elif index == 1:
                found["native_kernel"] = True
            elif index == 2:
                entry = guest.match.group(0)
                lower = entry.lower()
                if ("/sbin/init" in lower or "/lib/systemd/systemd" in lower
                        or "/usr/lib/systemd/systemd" in lower):
                    if not found["pid1"]:
                        print(f"KALI_NASEED_ORIGINAL_INIT_EXEC_OBSERVED at_seconds={time.monotonic()-start:.1f}", flush=True)
                    found["pid1"] = True
                for key, name in (("xorg","xorg"),("session","xfce4-session"),
                                  ("xfwm4","xfwm4"),("xfdesktop","xfdesktop"),
                                  ("panel","xfce4-panel"),("lightdm","lightdm")):
                    if name in lower:
                        found[key] = True
                        print(f"KALI_NASEED_REAL_PROCESS_EXEC name={name} at_seconds={time.monotonic()-start:.1f}", flush=True)
            elif index in (3, 4):
                fatal = guest.match.group(0)
                print("KALI_NASEED_REAL_KERNEL_FATAL=" + fatal, flush=True)
                break
            elif index == 5:
                # The boot selected /sbin/init from the real ext4 root;
                # NaSeed has now actually transferred to user mode.  This
                # is stronger than a pathname probe but does not claim
                # systemd service startup or a complete graphical session.
                found["pid1"] = True
                print("KALI_NASEED_ORIGINAL_PID1_ENTERED_RING3",flush=True)
            elif index == 6:
                fatal = "original systemd PID1 reported a fatal freeze"
                print("KALI_NASEED_SYSTEMD_FROZEN",flush=True)
                # Give the real kernel time to flush the syscall ring
                # entered after systemd prints its final fatal message.
                deadline = min(deadline, time.monotonic() + 6)
                continue
            elif index == 7:
                if not fatal:
                    fatal = ("original systemd PID1 entered pause() before "
                             "starting any LightDM or Xfce service")
                print("KALI_NASEED_ORIGINAL_PID1_EARLY_PAUSE_FAIL", flush=True)
                break
            elif index == 8:
                if not fatal:
                    fatal = "QEMU guest serial EOF"
                break
            if (not fatal and found["pid1"] and all(found[key] for key in
                    ("xorg","session","xfwm4","xfdesktop","panel","lightdm"))):
                print("KALI_NASEED_REAL_ORIGINAL_XFCE_PROCESS_GATE_PASS",flush=True)
                mod = pathlib.Path(__file__).with_name(
                    "preinstalled-kali-visual-gate.py")
                spec = importlib.util.spec_from_file_location(
                    "naseed_kali_visual_gate",mod)
                visual = importlib.util.module_from_spec(spec)
                spec.loader.exec_module(visual)
                visual_pass = visual.validate(work,guest,log)
                break
        print("KALI_NASEED_BOOT_MILESTONES " +
              " ".join(f"{key}={int(value)}" for key,value in found.items()) +
              f" elapsed_seconds={time.monotonic()-start:.1f}",flush=True)
    finally:
        if guest.isalive():
            guest.terminate(force=True)
        guest.close()
if fatal:
    raise SystemExit("KALI_NASEED_NATIVE_BOOT_FAILED: " + fatal)
if not found["native_kernel"]:
    raise SystemExit("KALI_NASEED_NATIVE_BOOT_FAILED: no genuine NaSeed kernel signal")
if not found["pid1"]:
    raise SystemExit("KALI_NASEED_ORIGINAL_PID1_NOT_CONFIRMED: preserve serial for ABI diagnosis")
# Keep process gate and GPU real-pixel gate independent. An original
# greeter, partial window, or mere ELF execution NEVER grants desktop PASS.
if not all(found[k] for k in
           ("xorg","session","xfwm4","xfdesktop","panel","lightdm")):
    raise SystemExit("KALI_NASEED_DESKTOP_PROCESS_GATE_FAILED: original Xfce incomplete")
if not visual_pass:
    raise SystemExit("KALI_NASEED_DESKTOP_REAL_GPU_VISUAL_GATE_FAILED")
print("KALI_NASEED_ORIGINAL_XFCE_FULL_DESKTOP_PASS",flush=True)
