#!/usr/bin/env python3
"""Fail-closed genuine Void musl Xfce Live boot on NaSeed (x86_64)."""
from pathlib import Path
import os
import pexpect
import re
import socket
import struct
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
    subprocess.run(["xwd", "-root", "-screen", "-silent", "-out", str(path)],
                   check=True, timeout=30)
    # Decode the actual Xvfb XWD pixel format, not the generic ImageMagick
    # conversion. This host X11 screen has depth=24, bits_per_pixel=24 but
    # bytes_per_line=width*4: pixels are stored B,G,R,padding. An XWD
    # converter that treats the 24-bit declaration as tightly packed RGB
    # inflates the apparent colored area by ~4/3. That was enough to make
    # an isolated Thunar window on black pass the "full desktop" test.
    raw = path.read_bytes()
    if len(raw) < 100:
        raise RuntimeError("truncated XWD header")
    fields = struct.unpack(">25I", raw[:100])
    (header_size, version, pixmap_format, depth, width, height) = fields[:6]
    byte_order = fields[7]
    bits_per_pixel, bytes_per_line = fields[11], fields[12]
    red_mask, green_mask, blue_mask = fields[14:17]
    ncolors = fields[19]
    if not (version == 7 and pixmap_format == 2 and depth == 24 and
            width == 1280 and height == 800 and byte_order == 0 and
            bits_per_pixel in (24, 32) and bytes_per_line == width * 4 and
            (red_mask, green_mask, blue_mask) ==
            (0x00FF0000, 0x0000FF00, 0x000000FF)):
        raise RuntimeError(f"unsupported XWD screen layout: {fields!r}")
    pixel_start = header_size + ncolors * 12
    if pixel_start < 100 or len(raw) != pixel_start + height * bytes_per_line:
        raise RuntimeError("truncated or misaligned XWD image")
    pixels = memoryview(raw)[pixel_start:]
    rgb = bytearray(width * height * 3)
    rgb[0::3] = pixels[2::4]
    rgb[1::3] = pixels[1::4]
    rgb[2::3] = pixels[0::4]
    return bytes(rgb)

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
    return pixels, width, height

def sample_changed(reference, current):
    # Sample complete pixels. A mode switch must not turn a blank image into
    # a pass: the resulting guest image still needs genuine color diversity.
    indices = range(0, len(current), 3 * 37)
    colors = len({current[i:i+3] for i in indices})
    changed = sum(reference[i:i+3] != current[i:i+3] for i in indices)
    return colors, changed

def desktop_area(rgb, width, height):
    """A colored error popup on an otherwise black screen is not Xfce."""
    if len(rgb) != width * height * 3:
        raise ValueError("invalid framebuffer dimensions")
    filled, total = [0] * 24, [0] * 24
    colored, count = 0, 0
    for y in range(0, height, 8):
        for x in range(0, width, 8):
            i = (y * width + x) * 3
            t = min(3, y * 4 // height) * 6 + min(5, x * 6 // width)
            total[t] += 1
            count += 1
            if rgb[i] > 24 or rgb[i + 1] > 24 or rgb[i + 2] > 24:
                colored += 1
                filled[t] += 1
    coverage = colored / max(1, count)
    regions = sum(1 for n, d in zip(filled, total) if d and n / d >= 0.08)
    columns = sum(1 for col in range(6)
                  if any(total[row * 6 + col] and
                         filled[row * 6 + col] / total[row * 6 + col] >= 0.08
                         for row in range(4)))
    return coverage, regions, columns

def full_desktop_visible(rgb, width, height):
    coverage, regions, columns = desktop_area(rgb, width, height)
    # Both the 380x142 PolicyKit warning and a 486x512 isolated Thunar
    # window against black falsely passed the previous color-only gate.
    # Demand broad desktop *distribution*, not just a single app window.
    # The Thunar-only screenshot occupied only 3 of 6 screen columns.
    return coverage >= 0.15 and regions >= 6 and columns >= 4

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
            initial_guest_frame, _, _ = monitor_screen(monitor, "void-before-guest")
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
        verified_scanout_frames = 0
        best_scanout = (0, 0, 0)
        actual_frame = re.compile(
            r"\[KMS ACTUAL FRAME\] fb=(\d+) samples=(\d+) colors=(\d+) "
            r"nonblack=(\d+) checksum=(\d+) present_ok=(\d+)")
        # A GL scanout can have no CPU surface in QEMU HMP, and Xvfb
        # XGetImage may return black for an SDL OpenGL window. Neither
        # capture limitation warrants inventing pixels. In that case
        # inspect the actual GPU->GEM->KMS->present pixel samples emitted
        # by the kernel's existing ORIGINAL resource readback path.
        # Two post-session real frames with >=80 colors, >=300 nonblack
        # sampled pixels and a successful hardware present are required.
        for attempt in range(60):
            if guest_capture_supported and attempt == 0:
                try:
                    guest_frame, guest_w, guest_h = monitor_screen(monitor, "void-desktop-guest")
                    guest_colors, guest_changed = sample_changed(
                        initial_guest_frame, guest_frame)
                    guest_area, guest_regions, guest_columns = desktop_area(
                        guest_frame, guest_w, guest_h)
                    print(f"VOID_QEMU_SCANOUT colors={guest_colors} changed={guest_changed} "
                          f"area={guest_area:.3f} regions={guest_regions} columns={guest_columns}", flush=True)
                    if (guest_colors >= 80 and guest_changed >= 300 and
                            full_desktop_visible(guest_frame, guest_w, guest_h)):
                        print(f"VOID_ORIGINAL_XFCE_VIRGL_PIXELS_PASS method=qemu-console colors={guest_colors} changed={guest_changed}",
                              flush=True)
                        break
                except RuntimeError as exc:
                    guest_capture_supported = False
                    print(f"VOID_HMP_GL_SCANOUT_UNAVAILABLE: {exc}", flush=True)

            # Actually read serial continuously: after the first
            # pexpect gate this also prevents a verbose guest from being
            # frozen by the host PTY output buffer filling up.
            matched = guest.expect([
                actual_frame,
                r"\[FAIL\] M1 [^\r\n]+[\r\n]+",
                pexpect.EOF, pexpect.TIMEOUT
            ], timeout=2)
            if matched == 1:
                raise RuntimeError("kernel fatal assertion during GPU presentation")
            if matched == 2:
                raise RuntimeError("QEMU exited during Xfce visual acceptance")
            if matched == 0:
                fb, samples, colors, nonblack, checksum, presented = (
                    int(guest.match.group(i)) for i in range(1, 7))
                best_scanout = (colors, nonblack, samples)
                if samples >= 10000 and colors >= 80 and nonblack >= 300 and presented == 1:
                    verified_scanout_frames += 1
                    print(f"VOID_GPU_GENUINE_PRESENT_SAMPLE fb={fb} colors={colors} nonblack={nonblack} checksum={checksum} verified={verified_scanout_frames}",
                          flush=True)
                else:
                    verified_scanout_frames = 0
                if verified_scanout_frames >= 2:
                    # Physical GPU pixels alone cannot distinguish a real
                    # desktop from a single colored GTK warning popup.
                    # Screenshot spatial coverage is mandatory for full PASS.
                    print(f"VOID_GPU_FRAME_PIXELS_CONFIRMED fb={fb} colors={colors} "
                          f"nonblack={nonblack} frames={verified_scanout_frames}", flush=True)
            if attempt % 5 == 0:
                host_frame = screenshot("void-desktop")
                host_colors, host_changed = sample_changed(before, host_frame)
                host_area, host_regions, host_columns = desktop_area(host_frame, 1280, 800)
                print(f"VOID_SDL_X11_SCREEN_SAMPLE attempt={attempt} colors={host_colors} "
                      f"changed={host_changed} area={host_area:.3f} "
                      f"regions={host_regions} columns={host_columns}", flush=True)
                if (host_colors >= 80 and host_changed >= 300 and
                        full_desktop_visible(host_frame, 1280, 800)):
                    print(f"VOID_ORIGINAL_XFCE_VIRGL_PIXELS_PASS method=sdl-x11-screen colors={host_colors} changed={host_changed}",
                          flush=True)
                    break
        else:
            raise RuntimeError(
                "genuine Xfce GPU visual acceptance failed; "
                f"best real KMS colors/nonblack/samples={best_scanout}; "
                "no broad desktop content in actual captured GPU screen")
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
