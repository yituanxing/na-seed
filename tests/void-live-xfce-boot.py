#!/usr/bin/env python3
"""Fail-closed genuine Void musl Xfce Live boot on NaSeed (x86_64)."""
from pathlib import Path
import os
import pexpect
import re
import socket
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
    subprocess.run(["xwd", "-root", "-screen", "-silent", "-out", str(path)], check=True, timeout=30)
    rgb = subprocess.check_output(["convert", str(path), "-depth", "8",
                                   "-define", "ppm:format=raw", "rgb:-"], timeout=30)
    assert len(rgb) == 1280 * 800 * 3, f"unexpected host framebuffer {len(rgb)}"
    return rgb

before = screenshot("before")
# Xvfb's XWD root can be solid black even when the SDL/OpenGL guest window
# is alive. The QEMU monitor reads the *actual emulated GPU scanout*.
monitor_path = work / "void-qemu-monitor.sock"
monitor_path.unlink(missing_ok=True)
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
    "-display", "sdl,gl=on", "-monitor", f"unix:{monitor_path},server,nowait",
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

def monitor_read_prompt(sock):
    result = b""
    while len(result) < 65536:
        chunk = sock.recv(4096)
        if not chunk:
            raise RuntimeError("QEMU HMP monitor disconnected")
        result += chunk
        if result.rstrip().endswith(b"(qemu)"):
            return result
    raise RuntimeError("QEMU HMP monitor prompt not received")

def monitor_connect():
    deadline = time.monotonic() + 20
    last_error = None
    while time.monotonic() < deadline:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(5)
        try:
            sock.connect(str(monitor_path))
            monitor_read_prompt(sock)
            return sock
        except (OSError, TimeoutError) as exc:
            last_error = exc
            sock.close()
            time.sleep(0.2)
    raise RuntimeError(f"QEMU HMP monitor unavailable: {last_error}")

def monitor_screen(sock, stage):
    """Read genuine QEMU GPU console pixels, not the host Xvfb root."""
    path = work / (stage + ".ppm")
    path.unlink(missing_ok=True)
    # HMP has a limited interactive command-line editor. Feeding the full
    # GitHub runner path triggers readline's cursor-edit buffer and silently
    # truncates the file name. Use a SHORT command, then archive the image.
    short_path = Path("/tmp/ns-guest.ppm")
    short_path.unlink(missing_ok=True)
    sock.sendall(f"screendump {short_path}\n".encode("ascii"))
    output = monitor_read_prompt(sock)
    if not short_path.is_file():
        raise RuntimeError("QEMU guest screendump unavailable: " +
                           output.decode("utf-8", "replace")[-400:])
    os.replace(short_path, path)
    raw = path.read_bytes()
    match = re.match(rb"P6\s+(\d+)\s+(\d+)\s+(\d+)\s", raw)
    if not match:
        raise RuntimeError(f"unexpected QEMU screendump format: {raw[:48]!r}")
    width, height, maximum = (int(v) for v in match.groups())
    pixels = raw[match.end():]
    if maximum != 255 or len(pixels) != width * height * 3:
        raise RuntimeError(f"invalid QEMU RGB frame: {width}x{height}, {len(pixels)} bytes")
    return pixels

def sample_changed(reference, current):
    # Sample complete pixels. A mode switch must not turn a blank image into
    # a pass: the resulting guest image still needs genuine color diversity.
    indices = range(0, len(current), 3 * 37)
    colors = len({current[i:i+3] for i in indices})
    changed = sum(reference[i:i+3] != current[i:i+3] for i in indices)
    return colors, changed

errors = []
qemu_started = time.monotonic()
print("VOID_QEMU_START", flush=True)
with (work / "void-serial.log").open("w") as log:
    guest = pexpect.spawn("qemu-system-x86_64", args, encoding="utf-8",
                          codec_errors="replace", timeout=120)
    guest.logfile_read = LiveSerial(log)
    monitor = None
    try:
        monitor = monitor_connect()
        # A cold VirtIO-GPU may not expose a scanout until its guest driver
        # sets the first mode. This is diagnostic only, not a precondition
        # for capturing the fully booted Xfce display.
        try:
            initial_guest_frame = monitor_screen(monitor, "void-before-guest")
            print(f"VOID_QEMU_CONSOLE_BASELINE bytes={len(initial_guest_frame)}", flush=True)
        except RuntimeError as exc:
            print(f"VOID_QEMU_CONSOLE_BASELINE_UNAVAILABLE: {exc}", flush=True)
            initial_guest_frame = b""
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
            r"\[FAIL\] M1 [^\r\n]+[\r\n]+",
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

        # GL-backed QEMU scanout can bypass HMP's pixman CPU surface.
        # xwd -root (old test) only captured a black root background;
        # -screen explicitly includes inferior SDL/OpenGL windows.
        # Process gate is independently required above.
        try:
            tree = subprocess.check_output(
                ["xwininfo", "-root", "-tree"], text=True, timeout=15)
            print("VOID_HOST_X11_WINDOWS\n" + tree[-5000:], flush=True)
        except (OSError, subprocess.CalledProcessError,
                subprocess.TimeoutExpired) as exc:
            print(f"VOID_HOST_X11_WINDOWS_UNAVAILABLE: {exc}", flush=True)

        guest_capture_supported = True
        for attempt in range(30):
            time.sleep(2)
            # Preserve QEMU-native PPM when the UI backend exposes a CPU
            # surface. A GL-only scanout may correctly return 'no surface',
            # which must not invalidate a real on-screen image.
            guest_ok = False
            if guest_capture_supported:
                try:
                    guest_frame = monitor_screen(monitor, "void-desktop-guest")
                    guest_colors, guest_changed = sample_changed(
                        initial_guest_frame, guest_frame)
                    print(f"VOID_QEMU_SCANOUT colors={guest_colors} changed={guest_changed}",
                          flush=True)
                    guest_ok = guest_colors >= 80 and guest_changed >= 300
                except RuntimeError as exc:
                    guest_capture_supported = False
                    print(f"VOID_HMP_GL_SCANOUT_UNAVAILABLE: {exc}", flush=True)
            host_frame = screenshot("void-desktop")
            colors, changed = sample_changed(before, host_frame)
            if attempt in (0, 5, 10, 20, 29):
                print(f"VOID_SDL_X11_SCREEN_SAMPLE attempt={attempt} colors={colors} changed={changed}",
                      flush=True)
            if guest_ok or (colors >= 80 and changed >= 300):
                method = "qemu-console" if guest_ok else "sdl-x11-screen"
                print(f"VOID_ORIGINAL_XFCE_VIRGL_PIXELS_PASS method={method} colors={guest_colors if guest_ok else colors} changed={guest_changed if guest_ok else changed}",
                      flush=True)
                break
        else:
            raise RuntimeError(
                f"genuine QEMU VirGL desktop pixels not observed via SDL/X11 screen: colors={colors} changed={changed}")
    except Exception as exc:
        errors.append(str(exc))
        print(f"VOID_ORIGINAL_XFCE_FAIL: {exc}", flush=True)
        print(f"VOID_QEMU_TIME_TO_ERROR_SECONDS={time.monotonic()-qemu_started:.1f}", flush=True)
    finally:
        if monitor is not None:
            monitor.close()
        # The disk under test is disposable and is never cached.
        # An unrelated broken tty cannot block job teardown for two minutes.
        if guest.isalive():
            guest.terminate(force=True)
        guest.close()
if errors:
    raise SystemExit("VOID_ORIGINAL_XFCE_FINAL_FAIL: " + "; ".join(errors))
print(f"VOID_QEMU_TOTAL_SECONDS={time.monotonic()-qemu_started:.1f}", flush=True)
print("VOID_ORIGINAL_XFCE_FULL_DESKTOP_PASS", flush=True)
