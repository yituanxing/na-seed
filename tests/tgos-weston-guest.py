#!/usr/bin/env python3
"""Fail-closed test of UNMODIFIED Alpine Weston GL on NaSeed TGOSKits VirtIO-GPU.

This is an exploratory runtime gate, not an assertion that accelerated Weston
works. Never allow Weston to silently switch to Pixman or software GL.
"""
import os
import ctypes as C
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

ENV = os.environ.copy()
ENV.update({
    "HOME": "/root", "USER": "root", "LOGNAME": "root",
    "XDG_RUNTIME_DIR": "/run/user/0",
    "XDG_SESSION_TYPE": "wayland",
    "WAYLAND_DISPLAY": "wayland-tgos-gl",
    "XKB_CONFIG_ROOT": "/usr/share/X11/xkb",
    "LIBSEAT_BACKEND": "seatd",
    "LIBGL_ALWAYS_SOFTWARE": "0",
    "MESA_LOADER_DRIVER_OVERRIDE": "virtio_gpu",
    "EGL_PLATFORM": "gbm",
    "GDK_BACKEND": "wayland",
    "GTK_USE_PORTAL": "0",
    "GSETTINGS_BACKEND": "memory",
    "XDG_CACHE_HOME": "/run/cache",
    "XDG_CONFIG_HOME": "/run/config",
    "XDG_DATA_HOME": "/run/data",
    "NO_AT_BRIDGE": "1",
})
ENV.pop("DISPLAY", None)
LOG = Path("/run/tgos-weston.log")
SEAT_LOG = Path("/run/tgos-seatd.log")
PROCS = []


def show_file(path):
    try:
        text = path.read_text(errors="replace")
        print(f"=== {path} ({len(text)} bytes) ===", flush=True)
        print(text[-18000:], flush=True)
    except OSError as error:
        print(f"Cannot read {path}: {error}", flush=True)


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def start(name, command, logfile):
    path = shutil.which(command[0])
    require(path is not None, f"missing original Alpine {name} executable: {command[0]}")
    stream = logfile.open("wb")
    try:
        proc = subprocess.Popen([path, *command[1:]], env=ENV,
                                stdin=subprocess.DEVNULL,
                                stdout=stream, stderr=subprocess.STDOUT)
    finally:
        stream.close()
    PROCS.append(proc)
    print(f"TGOS_WESTON_LAUNCH {name} pid={proc.pid}", flush=True)
    return proc


def wait_for_socket(proc, path, seconds=25):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        if path.is_socket() and proc.poll() is None:
            return
        if proc.poll() is not None:
            break
        time.sleep(0.25)
    raise RuntimeError(f"Weston did not expose real Wayland socket (exit={proc.poll()})")


def snapshot_fb():
    # This is the EXISTING 2D staging framebuffer, NOT proof of QMP scanout.
    with open("/dev/fb0", "rb", buffering=0) as stream:
        buf = stream.read(800 * 600 * 4)
    require(len(buf) == 800 * 600 * 4,
            f"unexpected original 800x600 display framebuffer bytes={len(buf)}")
    return buf


def run():
    for name in ("card0", "renderD128"):
        path = Path("/dev/dri") / name
        require(path.exists(), f"original TGOSKits GPU device missing: {path}")
    print("TGOS_WESTON_SAME_GPU_NODES_READY", flush=True)

    # Inspect the ORIGINAL kernel's *advertised* DRM PRIME capability;
    # do not enable/export a fake dma-buf just to coerce GBM into its
    # image-backed branch. DRM_CAP_PRIME is bitmask (IMPORT=1, EXPORT=2).
    libdrm = C.CDLL("libdrm.so.2")
    libdrm.drmGetCap.argtypes = [C.c_int, C.c_uint64,
                                C.POINTER(C.c_uint64)]
    libdrm.drmGetCap.restype = C.c_int
    for name in ("card0", "renderD128"):
        fd = os.open("/dev/dri/" + name, os.O_RDWR | os.O_CLOEXEC)
        try:
            prime = C.c_uint64()
            rc = libdrm.drmGetCap(fd, 0x05, C.byref(prime))
            print(f"TGOS_WESTON_REAL_PRIME_CAP node={name} "
                  f"rc={rc} mask={prime.value:#x}", flush=True)
            if rc == 0 and not (prime.value & 2):
                print(f"TGOS_WESTON_PRIME_EXPORT_NOT_ADVERTISED node={name}",
                      flush=True)
        finally:
            os.close(fd)

    # The Mesa-only cpio fixture was intentionally read-only. Weston and seatd
    # require actual writable UNIX socket directories; do not hard-code a fake
    # Wayland socket or create a synthetic compositor process.
    subprocess.run(["mount", "-t", "tmpfs", "tmpfs", "/run"],
                   check=True, capture_output=True)
    Path("/run/user/0").mkdir(parents=True)
    Path("/run/user/0").chmod(0o700)
    Path("/run/udev").mkdir()
    Path("/run/seatd").mkdir()
    for directory in ("/run/cache", "/run/cache/fontconfig", "/run/config",
                      "/run/data", "/run/tmp", "/run/foot", "/run/gtk"):
        Path(directory).mkdir(parents=True, exist_ok=True)
    # Original Fontconfig and GTK cannot write into the read-only Alpine CPIO
    # rootfs. Their documented XDG paths now point at the REAL tmpfs /run.
    assert os.access("/run/cache/fontconfig", os.W_OK)
    Path("/tmp").mkdir(exist_ok=True)

    if shutil.which("udevadm"):
        for event in Path("/sys/class/input").glob("event*"):
            subprocess.run(["udevadm", "test", str(event)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           timeout=8, check=False)

    seat = start("seatd", ["seatd", "-g", "root", "-l", "info"], SEAT_LOG)
    time.sleep(1.0)
    require(seat.poll() is None, f"original seatd exited: {seat.poll()}")

    before = snapshot_fb()
    # NO pixman fallback: test the real GBM/EGL GL renderer against card0.
    weston = start("weston", [
        "weston", "--backend=drm", "--renderer=gl",
        "--drm-device=card0", "--no-config",
        "--continue-without-input", "--idle-time=0",
        "--socket=wayland-tgos-gl",
    ], LOG)
    wait_for_socket(weston, Path("/run/user/0/wayland-tgos-gl"))
    print("TGOS_WESTON_WAYLAND_SOCKET_PASS", flush=True)

    original_log = LOG.read_text(errors="replace")
    renderer_match = re.search(r"GL renderer:\s*(.+)", original_log, re.I)
    require(renderer_match is not None,
            "Weston started without declaring a real GL renderer")
    renderer = renderer_match.group(1).strip()
    print("TGOS_WESTON_GL_RENDERER: " + renderer, flush=True)
    require("virgl" in renderer.lower() and "llvmpipe" not in
            renderer.lower().split("virgl", 1)[0],
            "Weston did not use Mesa's guest VirGL renderer")
    require("pixman renderer" not in original_log.lower(),
            "Weston fell back to Pixman; GPU compositor NOT proven")
    print("TGOS_WESTON_GL_VIRGL_PASS", flush=True)

    # Keep original Weston DSO mapping for offline symbolization if it
    # exits before the first client. No local debugger/ptrace dependency.
    try:
        mapping = Path(f"/proc/{weston.pid}/maps").read_text(errors="replace")
        print("TGOS_WESTON_MAPS_BEGIN", flush=True)
        print(mapping[-18000:], flush=True)
        print("TGOS_WESTON_MAPS_END", flush=True)
    except OSError as error:
        print(f"TGOS_WESTON_MAPS_UNAVAILABLE: {error}", flush=True)

    info = subprocess.run(["wayland-info"], env=ENV, capture_output=True,
                          text=True, timeout=15)
    require(info.returncode == 0 and "wl_compositor" in info.stdout
            and "xdg_wm_base" in info.stdout,
            f"original wayland-info registry failed: {info.returncode}; "
            f"{info.stdout[-2500:]} {info.stderr[-2500:]}")
    print("TGOS_WESTON_WAYLAND_PROTOCOL_PASS", flush=True)
    require("wl_seat" in info.stdout,
            "original Weston has no genuine wl_seat for keyboard and pointer")
    input_devices = sorted(Path("/dev/input").glob("event*"))
    print("TGOS_WESTON_REAL_INPUT_EVENT_NODES: " +
          " ".join(str(path) for path in input_devices), flush=True)
    require(len(input_devices) >= 2,
            "real QEMU keyboard and mouse are not available in NaSeed evdev")
    print("TGOS_WESTON_REAL_VIRTIO_INPUT_SEAT_PASS", flush=True)

    client = start("wayland client", ["weston-simple-shm"],
                   Path("/run/tgos-weston-client.log"))
    time.sleep(2.5)
    require(client.poll() is None and weston.poll() is None,
            f"real Wayland client/compositor exited: {client.poll()}/{weston.poll()}")
    print("TGOS_WESTON_REAL_CLIENT_PASS", flush=True)
    after = snapshot_fb()
    changed = sum(before[i:i+4] != after[i:i+4]
                  for i in range(0, len(after), 4))
    print(f"TGOS_WESTON_KMS_STAGING_CHANGED_PIXELS: {changed}", flush=True)
    require(changed >= 100,
            "GPU compositor produced no pixels in NaSeed's 2D KMS staging path;"
            " render-to-dumb BO bridge may be missing")
    print("TGOS_WESTON_KMS_STAGING_PIXELS_PASS", flush=True)
    print("TGOS_WESTON_GL_DESKTOP_BRINGUP_PASS", flush=True)

    # A real desktop is more than a shell/socket and one SHM demo. Exercise
    # ORIGINAL Alpine apps in the SAME DRM/GL session: guest EGL drawing,
    # a practical Wayland terminal, then the GTK file editor.
    #
    # Stop animated samples between comparisons: an unrelated animation must
    # not be mistaken for the newly started application's window pixels.
    client.terminate()
    client.wait(timeout=10)
    time.sleep(0.75)

    def changes(previous, current):
        require(len(previous) == len(current), "framebuffer resized unexpectedly")
        return sum(previous[i:i+4] != current[i:i+4]
                   for i in range(0, len(current), 4))

    def app_window(name, command, marker, required_pixels=500,
                   wait_seconds=3.0):
        baseline = snapshot_fb()
        log_file = Path("/run/tgos-" + marker + ".log")
        proc = start(name, command, log_file)
        # A real GTK file manager needs GIO/MIME/D-Bus initialisation; unlike
        # tiny Weston clients, rendering may be delayed while it loads the
        # signed Alpine modules. Never accept mere process existence: wait for
        # actual DIFFERENT screen pixels and reject a crashed compositor.
        until = time.monotonic() + wait_seconds
        observed = 0
        while time.monotonic() < until:
            time.sleep(min(1.5, max(0.1, until - time.monotonic())))
            if proc.poll() is not None or weston.poll() is not None:
                show_file(log_file)
                show_file(LOG)
                raise RuntimeError(
                    f"{name} exited during real Wayland desktop rendering: "
                    f"app={proc.poll()} compositor={weston.poll()}")
            observed = changes(baseline, snapshot_fb())
            if observed >= required_pixels:
                break
        print(f"TGOS_WESTON_{marker}_DISPLAY_CHANGED_PIXELS: {observed}",
              flush=True)
        if observed < required_pixels:
            show_file(log_file)
            show_file(LOG)
        require(observed >= required_pixels,
                f"real {name} window did not alter Weston/KMS pixels "
                f"within {wait_seconds:.0f}s")
        print(f"TGOS_WESTON_{marker}_PASS", flush=True)
        return proc

    # The signed 2D GUI app suite shares the SAME proven Weston GL device
    # and kernel as the independent full Weston/EGL/terminal baseline.
    # Do not start extra EGL/terminal/editor windows first: those original
    # baseline clients already have their own passing QEMU workflow, and
    # duplicate windows can occlude GTK's first mapped file manager.
    if Path("/root/tgos_weston_2d_apps.py").is_file():
        from tgos_weston_2d_apps import run_replay
        run_replay(ENV, weston, app_window, require, show_file)
        print("TGOS_WESTON_REAL_DESKTOP_APPLICATIONS_PASS", flush=True)
        time.sleep(6)
        require(weston.poll() is None,
                "real VirGL desktop collapsed after original GTK GUI replay")
        print("TGOS_WESTON_REAL_DESKTOP_STABLE_PASS", flush=True)
        return

    egl = app_window("original EGL app", ["weston-simple-egl"],
                     "NATIVE_EGL_APP")
    egl.terminate()
    egl.wait(timeout=10)
    time.sleep(0.75)

    terminal = app_window("original Alpine Weston Wayland terminal",
                          ["weston-terminal"], "REAL_TERMINAL")
    terminal.terminate()
    terminal.wait(timeout=10)
    time.sleep(0.75)

    # Prove an actual native Wayland editor window and interactive terminal
    # using the ORIGINAL Weston 14 clients from Alpine. Unlike the GTK
    # Mousepad/Glycin runtime, these operate on the already validated Weston
    # ABI and are not hand-written test windows or synthetic framebuffer art.
    editor = app_window("original Alpine Weston native Wayland editor",
                        ["weston-editor"], "REAL_WAYLAND_EDITOR")
    require(editor.poll() is None, "original Wayland editor exited unexpectedly")

    print("TGOS_WESTON_REAL_DESKTOP_APPLICATIONS_PASS", flush=True)

    # Keep ORIGINAL applications and the complete GPU scanout alive while
    # the GitHub CI QEMU monitor captures a HOST screendump. This remains
    # only a test hold, never a kernel or compositor timing workaround.
    time.sleep(6)
    require(editor.poll() is None and weston.poll() is None,
            "real GPU desktop collapsed before host screenshot")
    print("TGOS_WESTON_REAL_DESKTOP_STABLE_PASS", flush=True)



try:
    run()
except Exception as error:
    print(f"TGOS_WESTON_GL_BRINGUP_FAIL: {error}", file=sys.stderr, flush=True)
    show_file(LOG)
    show_file(SEAT_LOG)
    show_file(Path("/run/tgos-weston-client.log"))
    show_file(Path("/run/tgos-NATIVE_EGL_APP.log"))
    show_file(Path("/run/tgos-REAL_TERMINAL.log"))
    show_file(Path("/run/tgos-REAL_GTK_EDITOR.log"))
    show_file(Path("/run/tgos-2D_APPS_GTK_THUNAR.log"))
    show_file(Path("/run/tgos-2D_APPS_GTK_PCMANFM.log"))
    show_file(Path("/run/tgos-2D_APPS_GTK_MOUSEPAD.log"))
    show_file(Path("/run/tgos-REAL_XFCE4_TERMINAL.log"))
    show_file(Path("/run/tgos-REAL_RISTRETTO_PNG.log"))
    raise
finally:
    for proc in reversed(PROCS):
        if proc.poll() is None:
            proc.terminate()
    for proc in reversed(PROCS):
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)
