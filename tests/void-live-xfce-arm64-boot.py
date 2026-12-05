#!/usr/bin/env python3
"""Fail-closed real ARM64 Void musl Xfce Live desktop on native NaSeed."""
from pathlib import Path
import os
import pexpect
import re
import shutil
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
    # XWD depth=24 and bits_per_pixel=24 means 3 B,G,R bytes PER PIXEL.
    # Crucially bytes_per_line may be width*4: the EXTRA width bytes are
    # row-end padding, NOT a fourth per-pixel byte. The old BGRX decoder
    # interpreted 800 guest columns as 600, producing fake rainbow stripes
    # and making the host-screen-wide spatial acceptance falsely fail.
    raw = path.read_bytes()
    if len(raw) < 100:
        raise RuntimeError("truncated XWD header")
    fields = struct.unpack(">25I", raw[:100])
    (header_size, version, pixmap_format, depth, width, height) = fields[:6]
    byte_order = fields[7]
    bits_per_pixel, bytes_per_line = fields[11], fields[12]
    red_mask, green_mask, blue_mask = fields[14:17]
    ncolors = fields[19]
    pixel_bytes = bits_per_pixel // 8
    if not (version == 7 and pixmap_format == 2 and depth == 24 and
            width == 1280 and height == 800 and byte_order == 0 and
            bits_per_pixel in (24, 32) and
            bytes_per_line >= width * pixel_bytes and
            bytes_per_line % 4 == 0 and
            (red_mask, green_mask, blue_mask) ==
            (0x00FF0000, 0x0000FF00, 0x000000FF)):
        raise RuntimeError(f"unsupported XWD screen layout: {fields!r}")
    pixel_start = header_size + ncolors * 12
    if pixel_start < 100 or len(raw) != pixel_start + height * bytes_per_line:
        raise RuntimeError("truncated or misaligned XWD image")
    pixels = memoryview(raw)[pixel_start:]
    rgb = bytearray(width * height * 3)
    for y in range(height):
        row = pixels[y * bytes_per_line:y * bytes_per_line +
                     width * pixel_bytes]
        dst = y * width * 3
        rgb[dst:dst + width * 3:3] = row[2::pixel_bytes]
        rgb[dst + 1:dst + width * 3:3] = row[1::pixel_bytes]
        rgb[dst + 2:dst + width * 3:3] = row[0::pixel_bytes]
    return bytes(rgb)

def qemu_viewport(tree):
    # Query real SDL windows instead of pretending the entire 1280x800
    # Xvfb desktop is a guest display. QEMU creates both a smaller helper
    # and a larger actual display; take the largest valid QEMU rectangle.
    candidates = []
    for match in re.finditer(
            r'(?m)^\s*0x[0-9a-fA-F]+\s+"QEMU":.*?\s+(\d+)x(\d+)\+(\d+)\+(\d+)',
            tree):
        w, h, x, y = map(int, match.groups())
        if w > 0 and h > 0 and x >= 0 and y >= 0 and x + w <= 1280 and y + h <= 800:
            candidates.append((x, y, w, h))
    return max(candidates, key=lambda rect: rect[2] * rect[3]) if candidates else None

def crop_to_viewport(rgb, viewport, host_width=1280, host_height=800):
    x, y, w, h = viewport
    if x < 0 or y < 0 or w <= 0 or h <= 0 or x + w > host_width or y + h > host_height:
        raise RuntimeError(f"invalid host QEMU viewport: {viewport}")
    return b"".join(
        rgb[(row * host_width + x) * 3:(row * host_width + x + w) * 3]
        for row in range(y, y + h))

before = screenshot("before")
# Xvfb's XWD root can be solid black even when the SDL/OpenGL guest window
# is alive. The QEMU monitor reads the *actual emulated GPU scanout*.
monitor_path = work / "void-qemu-monitor.sock"
monitor_path.unlink(missing_ok=True)
firmware = next(Path(p) for p in
                ["/usr/share/AAVMF/AAVMF_CODE.fd"] if Path(p).is_file())
# The existing three-ISA Alpine tests have proved this QEMU virt device
# model and original TGOSKits VirtIO-MMIO GPU path. This lane changes only
# the published Void distro rootfs, not the guest's desktop applications.
# TCG is currently unavoidable on the standard x86 GitHub host. QEMU
# defaults to a small JIT translation-block cache; the real Void/Xorg/Mesa
# workload loads thousands of distinct AArch64 user-space code pages.
# Use a bounded host-side cache, preserving guest CPU/memory/ABI precisely.
# This is a PERFORMANCE experiment, never an alternative desktop PASS gate.
tb_mib = int(os.environ.get("VOID_ARM64_TCG_TB_MIB", "256"))
if tb_mib not in (32, 128, 256, 512):
    raise SystemExit("VOID_ARM64_TCG_TB_MIB must be one of 32/128/256/512")
print(f"VOID_QEMU_ACCEL_POLICY=tcg (x86 host, AArch64 guest); "
      f"translation_block_cache_mib={tb_mib}", flush=True)
# Isolate widespread *real guest* SIGILL on original sshd/ssh-keygen/NetworkManager
# with a real CPU lacking SVE and SME. QEMU 8.2's "max,sve=off"
# triggers an internal sve_access_check assertion on the very first
# legitimate OpenSSL SIGILL catch, so that configuration is not a valid
# diagnostic or a production VM profile. Cortex-A72 supports the required
# original ARM64 userland and exercises the real Linux SIGILL handler.
# Do not mutate vendor
# executables or suppress any stock service/desktop acceptance.
arm_cpu = os.environ.get("VOID_ARM64_QEMU_CPU", "cortex-a72")
if arm_cpu not in ("max,sve=off", "cortex-a72"):
    raise SystemExit("unsupported diagnostic QEMU CPU model")
print(f"VOID_ARM64_QEMU_CPU={arm_cpu}", flush=True)
# Controlled TCG scheduling A/B. Two AArch64 vCPUs + multi-threaded TCG
# test whether the original single-vCPU guest starves desktop X11/GL
# presentation. Not a production kernel change or weaker screenshot gate.
smp = int(os.environ.get("VOID_ARM64_TCG_SMP_AB", "1"))
if smp not in (1, 2):
    raise SystemExit("VOID_ARM64_TCG_SMP_AB must be 1 or 2")
accel = f"tcg,tb-size={tb_mib}" + (",thread=multi" if smp == 2 else "")
print(f"VOID_ARM64_TCG_SMP_AB={smp} accel={accel}", flush=True)
args = [
    "-accel", accel,
    "-m", "3072M", "-smp", str(smp), "-M", "virt", "-cpu", arm_cpu,
    "-global", "virtio-mmio.force-legacy=false",
    "-display", "sdl,gl=on",
    "-monitor", f"unix:{monitor_path},server,nowait",
    "-serial", "stdio", "-no-reboot", "-no-shutdown", "-nic", "none",
    "-drive", f"if=pflash,unit=0,format=raw,file={firmware},readonly=on",
    "-drive", f"if=none,id=bootdisk,format=raw,file={work / 'boot-efi.img'},readonly=on",
    "-device", "virtio-blk-pci,drive=bootdisk",
    "-drive", f"if=none,id=root,format=raw,file={work / 'root.ext4'}",
    "-device", "virtio-blk-device,drive=root",
    "-device", "virtio-gpu-gl-device",
    "-device", "virtio-keyboard-device",
    "-device", "virtio-mouse-device",
    "-semihosting-config", "enable=on,target=native",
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

def arm64_idle_mouse_activity(sock, movement):
    """Send genuine QEMU virtio-mouse input so stock Xfce can reset its own
    inactivity timer. Never edit vendor screensaver/power settings, inject
    pixels or count this host input as visual acceptance."""
    sock.sendall(f"mouse_move {movement} 0\n".encode("ascii"))
    reply = monitor_read_prompt(sock).decode("utf-8", "replace")
    if ("unknown command" in reply.lower() or "invalid" in reply.lower() or
            "error" in reply.lower()):
        raise RuntimeError("QEMU HMP rejected original virtio-mouse event: "
                           + reply[-200:])
    print(f"VOID_ARM64_REAL_VIRTIO_MOUSE_ACTIVITY_SENT dx={movement}",
          flush=True)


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

def backdrop_coverage(rgb, width, height):
    # This is the right-hand, central-height background of the REAL guest
    # viewport, not the host's unused black margins. The stock Void Live
    # wallpaper fills it; a centered PolicyKit popup or isolated Thunar on
    # black does not. Check this independently of global color diversity.
    filled = total = 0
    for y in range(int(height * 0.20), int(height * 0.85), 8):
        for x in range(int(width * 0.85), int(width * 0.98), 8):
            i = (y * width + x) * 3
            total += 1
            if max(rgb[i:i + 3]) > 24:
                filled += 1
    return filled / max(1, total)

def full_desktop_visible(rgb, width, height):
    coverage, regions, columns = desktop_area(rgb, width, height)
    # The correctly decoded isolated Thunar window covers 4/6 host columns
    # and would pass the previous global coverage gate. Require the actual
    # guest background on the right as well, not just any colorful window.
    return (coverage >= 0.15 and regions >= 6 and columns >= 4 and
            backdrop_coverage(rgb, width, height) >= 0.30)

errors = []
qemu_started = time.monotonic()
print("VOID_QEMU_START", flush=True)
with (work / "void-serial.log").open("w") as log:
    guest = pexpect.spawn("qemu-system-aarch64", args, encoding="utf-8",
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
        ], timeout=900)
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
        host_viewport = None
        try:
            tree = subprocess.check_output(
                ["xwininfo", "-root", "-tree"], text=True, timeout=15)
            print("VOID_HOST_X11_WINDOWS\n" + tree[-5000:], flush=True)
            host_viewport = qemu_viewport(tree)
            print(f"VOID_HOST_QEMU_VIEWPORT={host_viewport}", flush=True)
        except (OSError, subprocess.CalledProcessError,
                subprocess.TimeoutExpired) as exc:
            print(f"VOID_HOST_X11_WINDOWS_UNAVAILABLE: {exc}", flush=True)

        guest_capture_supported = True
        verified_scanout_frames = 0
        best_scanout = (0, 0, 0)
        best_host_content = (0.0, 0.0, 0, 0)
        actual_frame = re.compile(
            r"\[KMS ACTUAL FRAME\] fb=(\d+) samples=(\d+) colors=(\d+) "
            r"nonblack=(\d+) checksum=(\d+) present_ok=(\d+)")
        # Count *original Mesa* submissions that explicitly reference the
        # active KMS image BO, not unrelated Xfce background GPU draws.
        # In the previous failing run, front draw #2 first reached the
        # serial at 11:45:12, only five seconds before the fixed cutoff.
        # The known PASS needed ~27 s for real color and ~75 s for desktop.
        front_gpu_audit = re.compile(
            r"\[TGOS EXEC GPU BO AUDIT\][^\r\n]*kms_image_ref=1 "
            r"submits=(\d+) kms_submits=(\d+)")
        # A GL scanout can have no CPU surface in QEMU HMP, and Xvfb
        # XGetImage may return black for an SDL OpenGL window. Neither
        # capture limitation warrants inventing pixels. In that case
        # inspect the actual GPU->GEM->KMS->present pixel samples emitted
        # by the kernel's existing ORIGINAL resource readback path.
        # Two post-session real frames with >=80 colors, >=300 nonblack
        # sampled pixels and a successful hardware present are required.
        # TCG can take most of the initial 120-second viewport window
        # before the very first authentic Xfce/Thunar GPU image appears.
        # Do not lower pixel, spatial or process acceptance thresholds.
        # Once significant real guest coverage starts, grant a further
        # 120 seconds for stock xfdesktop/xfce4-panel to finish mapping.
        # A completely blank guest retains the original 120-second cutoff.
        first_real_viewport_attempt = None
        first_genuine_progress_attempt = None
        first_genuine_progress_time = None
        first_sustained_front_gpu_attempt = None
        first_sustained_front_gpu_time = None
        visual_started = time.monotonic()
        # Bound a REAL late-starting front-render by guest GPU work rather
        # than time since the shell/process gate. An idle GPU still uses
        # the original strict cutoff; no dummy frame or service override
        # can extend the pass window.
        front_gpu_settle_seconds = 135
        maximum_visual_seconds = 600
        # Diagnostic A/B only: extend observation AFTER the unchanged strict
        # window fails. Any late recovery remains a test FAILURE, but gets
        # its own log marker instead of being misclassified as a permanent
        # black screen. Never allow this switch to weaken full-desktop PASS.
        diagnostic_late_observe = os.environ.get("VOID_ARM64_DIAG_LATE_VISUAL", "0") == "1"
        strict_window_expired = False
        # A first genuine Void Xfce framebuffer may take >10 minutes of
        # host time on single-vCPU ARM64 TCG. The ORIGINAL xfce4-screensaver
        # and xfce4-power-manager remain active, and their own idle blanking
        # must not be mistaken for a broken GPU scanout. Controlled A/B:
        # generate ordinary physical input through the existing virtio-mouse,
        # exactly as a person testing this desktop would do. No guest
        # binaries, policies, display settings or PASS criteria are changed.
        keep_guest_awake = os.environ.get("VOID_ARM64_REAL_INPUT_AB", "0") == "1"
        next_mouse_activity = time.monotonic() if keep_guest_awake else float("inf")
        mouse_activity_count = 0
        if keep_guest_awake:
            print("VOID_ARM64_REAL_INPUT_IDLE_AB_ENABLED "
                  "method=QEMU-HMP-virtio-mouse cadence_seconds=45", flush=True)
        # Enforce hard real elapsed-time bounds. Counting serial events as
        # seconds is unsound: a genuine Mesa command burst may produce many
        # EXECBUFFER markers in a few milliseconds on ARM64 QEMU TCG.
        for attempt in range(4000):
            now = time.monotonic()
            if now - visual_started >= maximum_visual_seconds:
                raise RuntimeError(
                    "full Xfce pixel acceptance exceeded hard 600s "
                    f"wall-clock bound; front_gpu_attempt="
                    f"{first_sustained_front_gpu_attempt}; "
                    f"best_scanout={best_scanout}")
            if now >= next_mouse_activity:
                arm64_idle_mouse_activity(
                    monitor, 6 if (mouse_activity_count % 2 == 0) else -6)
                mouse_activity_count += 1
                next_mouse_activity = time.monotonic() + 45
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
                actual_frame, front_gpu_audit,
                r"\[FAIL\] M1 [^\r\n]+[\r\n]+",
                pexpect.EOF, pexpect.TIMEOUT
            ], timeout=2)
            if matched == 2:
                raise RuntimeError("kernel fatal assertion during GPU presentation")
            if matched == 3:
                raise RuntimeError("QEMU exited during Xfce visual acceptance")
            if matched == 1:
                submits, kms_submits = (
                    int(guest.match.group(i)) for i in range(1, 3))
                if kms_submits >= 2 and first_sustained_front_gpu_attempt is None:
                    first_sustained_front_gpu_attempt = attempt
                    first_sustained_front_gpu_time = time.monotonic()
                    # A process-only visual deadline cannot reject a GPU
                    # that demonstrably JUST started drawing the front BO.
                    # This changes ONLY the bounded observation clock,
                    # never the real screenshot/pixel PASS conditions.
                    if strict_window_expired:
                        print("VOID_ARM64_OLD_PROCESS_DEADLINE_OVERRIDDEN_BY_REAL_FRONT_DRAW "
                              f"attempt={attempt}", flush=True)
                        strict_window_expired = False
                    print(f"VOID_ARM64_FIRST_SUSTAINED_FRONT_GPU_DRAW attempt={attempt} "
                          f"submits={submits} kms_submits={kms_submits} "
                          f"gpu_settle_seconds={front_gpu_settle_seconds}",
                          flush=True)
            if matched == 0:
                fb, samples, colors, nonblack, checksum, presented = (
                    int(guest.match.group(i)) for i in range(1, 7))
                if presented == 1:
                    best_scanout = max(best_scanout, (colors, nonblack, samples),
                                       key=lambda sample: (sample[1], sample[0], sample[2]))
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
                if host_viewport is None:
                    print(f"VOID_SDL_X11_NO_QEMU_WINDOW attempt={attempt}", flush=True)
                else:
                    viewport_frame = crop_to_viewport(host_frame, host_viewport)
                    _, _, viewport_w, viewport_h = host_viewport
                    guest_area, guest_regions, guest_columns = desktop_area(
                        viewport_frame, viewport_w, viewport_h)
                    guest_backdrop = backdrop_coverage(
                        viewport_frame, viewport_w, viewport_h)
                    print(f"VOID_SDL_X11_SCREEN_SAMPLE attempt={attempt} colors={host_colors} "
                          f"changed={host_changed} guest_area={guest_area:.3f} "
                          f"guest_regions={guest_regions} guest_columns={guest_columns} "
                          f"guest_backdrop={guest_backdrop:.3f} viewport={host_viewport}", flush=True)
                    # Preserve the best ONSCREEN evidence before a
                    # following black capture can overwrite the usual
                    # artifact. Never feed this archival copy to any gate.
                    content_score = (guest_backdrop, guest_area,
                                     host_changed, host_colors)
                    if guest_area >= 0.04 and content_score > best_host_content:
                        best_host_content = content_score
                        try:
                            shutil.copyfile(work / "void-desktop.xwd",
                                            work / "void-best-actual-desktop.xwd")
                        except OSError as exc:
                            print(f"VOID_BEST_SCREEN_CAPTURE_ERROR: {exc}",
                                  flush=True)
                        else:
                            print(f"VOID_BEST_ACTUAL_HOST_FRAME attempt={attempt} "
                                  f"viewport={host_viewport}", flush=True)
                    # Genuine partial Xfce panels can precede the complete
                    # wallpaper. Track real guest visual progress for the
                    # bounded TCG settling window, not for desktop PASS.
                    # Run 46647024616 showed a partial frame at attempt 40,
                    # the old timeout at 59, and FULL desktop at 65.
                    if (first_genuine_progress_attempt is None and
                            host_colors >= 24 and host_changed >= 300 and
                            guest_area >= 0.04 and guest_regions >= 3 and
                            guest_columns >= 3):
                        first_genuine_progress_attempt = attempt
                        first_genuine_progress_time = time.monotonic()
                        print(f"VOID_ARM64_FIRST_GENUINE_PROGRESS attempt={attempt} "
                              f"colors={host_colors} changed={host_changed} "
                              f"area={guest_area:.3f} deadline_attempt={attempt + 60}",
                              flush=True)
                    if (first_real_viewport_attempt is None and
                            host_colors >= 80 and host_changed >= 300 and
                            guest_area >= 0.08 and guest_regions >= 3 and
                            guest_columns >= 3):
                        first_real_viewport_attempt = attempt
                        print(f"VOID_ARM64_FIRST_ACTUAL_FRAME attempt={attempt} "
                              f"post-first-frame-budget=120s", flush=True)
                    if (host_colors >= 80 and host_changed >= 300 and
                            full_desktop_visible(viewport_frame, viewport_w, viewport_h)):
                        if strict_window_expired:
                            print(f"VOID_ARM64_LATE_VISUAL_RECOVERY attempt={attempt} colors={host_colors} changed={host_changed} backdrop={guest_backdrop:.3f}",
                                  flush=True)
                            raise RuntimeError(
                                "full genuine Xfce screen recovered AFTER the original "
                                "strict visual deadline; diagnostic only, not PASS")
                        print(f"VOID_ORIGINAL_XFCE_VIRGL_PIXELS_PASS method=sdl-x11-screen colors={host_colors} changed={host_changed}",
                              flush=True)
                        break
            # Require original Mesa to reference the *pinned* KMS BO at
            # least twice. The initial setup submit (kms_submits=1) is
            # frequently followed by minutes without a drawn front plane,
            # so it must NOT extend a completely blank run.
            if first_sustained_front_gpu_time is not None:
                if time.monotonic() - first_sustained_front_gpu_time >= front_gpu_settle_seconds:
                    raise RuntimeError(
                        "original Mesa rendered the KMS front buffer but "
                        "full genuine Xfce pixels did not appear inside "
                        f"bounded {front_gpu_settle_seconds}s real-time settling "
                        f"window; front_attempt={first_sustained_front_gpu_attempt}; "
                        f"best_scanout={best_scanout}")
                continue
            visual_elapsed = time.monotonic() - visual_started
            if (visual_elapsed >= 120 and
                    (first_genuine_progress_time is None or
                     time.monotonic() - first_genuine_progress_time >= 120)):
                if diagnostic_late_observe and visual_elapsed < 240:
                    if not strict_window_expired:
                        strict_window_expired = True
                        print(f"VOID_ARM64_PROCESS_ONLY_WINDOW_EXPIRED attempt={attempt} "
                              f"elapsed_s={visual_elapsed:.1f} "
                              f"first_actual_frame={first_real_viewport_attempt} "
                              f"best_scanout={best_scanout}; diagnostic-only extra 120s "
                              "unless genuine KMS front drawing begins",
                              flush=True)
                    continue
                raise RuntimeError(
                    "genuine Xfce GPU visual acceptance failed after real-frame "
                    f"settling window; first_actual_frame={first_real_viewport_attempt}; "
                    f"best real KMS colors/nonblack/samples={best_scanout}; "
                    "no broad desktop content in actual captured GPU screen")
        else:
            raise RuntimeError(
                "genuine Xfce GPU visual acceptance failed by bounded maximum "
                f"attempt count; best real KMS colors/nonblack/samples={best_scanout}")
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
# Original XFCE and Thunar must not silently exhaust NaSeed's global
# shared File descriptions while maintaining a visually plausible desktop.
# ENFILE broke genuine panel plugin hosts even though wallpaper/pixels passed.
# The guest serial is copied verbatim, never a synthesized test result.
if "[FD CAP] operation=" in (work / "void-serial.log").read_text(errors="replace"):
    errors.append("global OpenFile exhaustion: original Void workload hit ENFILE")
else:
    print("VOID_NO_GLOBAL_OPENFILE_EXHAUSTION_PASS", flush=True)
if errors:
    raise SystemExit("VOID_ORIGINAL_XFCE_FINAL_FAIL: " + "; ".join(errors))
print(f"VOID_QEMU_TOTAL_SECONDS={time.monotonic()-qemu_started:.1f}", flush=True)
print("VOID_ORIGINAL_XFCE_FULL_DESKTOP_PASS", flush=True)
