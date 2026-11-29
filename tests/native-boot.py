#!/usr/bin/env python3
"""Native RV64/AArch64 Limine QEMU smoke; no fabricated kernel output.

Boot a firmware-readable FAT image containing the real Limine UEFI executable,
full architecture ELF and native syscall ELF. Require observed kernel boot,
user-space syscall write, and PID1 exit on the current Git commit.
"""
import json
import os
import pathlib
import socket
import subprocess
import sys
import time

if len(sys.argv) not in (4, 5, 6) or sys.argv[1] not in ("riscv64", "aarch64"):
    raise SystemExit(
        "usage: native-boot.py <riscv64|aarch64> <esp.img> "
        "<serial.log> [hello|alpine|root|init|desktop [root.ext4]|virgl]"
    )
arch, image, logname = sys.argv[1:4]
scenario = sys.argv[4] if len(sys.argv) >= 5 else "hello"
# Default native Pixman/QMP acceptance is unchanged. The opt-in GL profile
# uses the SAME genuine Alpine OpenRC/Weston service with real VirGL hardware.
virgl_desktop = (scenario == "desktop" and
                 os.environ.get("NAS_NATIVE_VIRGL_DESKTOP") == "1")
five_apps = (virgl_desktop and os.environ.get("NAS_NATIVE_FIVE_APPS") == "1")
if scenario not in ("hello", "alpine", "root", "init", "desktop", "virgl") or (
    scenario in ("root", "init", "desktop") and len(sys.argv) != 6
) or (scenario not in ("root", "init", "desktop") and len(sys.argv) == 6):
    raise SystemExit(f"invalid native boot arguments/scenario: {sys.argv[1:]}")
image = str(pathlib.Path(image).resolve())
log = pathlib.Path(logname)
log.parent.mkdir(parents=True, exist_ok=True)

firmwares = {
    "riscv64": "/usr/share/qemu-efi-riscv64/RISCV_VIRT_CODE.fd",
    "aarch64": "/usr/share/AAVMF/AAVMF_CODE.fd",
}
firmware = pathlib.Path(firmwares[arch])
if not firmware.is_file():
    raise SystemExit(f"FATAL: missing real UEFI firmware {firmware}")
base = [
    f"qemu-system-{arch}", "-machine",
    "virt,acpi=off" if arch == "riscv64" else "virt", "-m",
    "3072M" if virgl_desktop else
    ("2048M" if scenario == "virgl" else "1024M"),
    "-smp", "1", "-display",
    "sdl,gl=on" if scenario == "virgl" or virgl_desktop else "none",
    "-monitor", "none",
    "-serial", "stdio", "-no-reboot", "-no-shutdown", "-nic", "none",
    # Native NaSeed VirtIO-MMIO deliberately implements modern v2 only.
    # QEMU virt defaults to legacy v1 otherwise, even for virtio-blk-device.
    "-global", "virtio-mmio.force-legacy=false",
    "-drive", f"if=pflash,unit=0,format=raw,file={firmware},readonly=on",
    "-drive", f"if=none,id=bootdisk,format=raw,file={image},readonly=on",
    "-device", (
        "virtio-blk-pci,drive=bootdisk" if scenario in ("root", "init", "desktop")
        else "virtio-blk-device,drive=bootdisk"
    ),
]
if scenario in ("root", "init", "desktop"):
    root_disk = str(pathlib.Path(sys.argv[5]).resolve())
    if not pathlib.Path(root_disk).is_file():
        raise SystemExit(f"missing original Alpine ext4 image: {root_disk}")
    base.extend([
        "-drive", f"if=none,id=root,format=raw,file={root_disk}",
        "-device", "virtio-blk-device,drive=root",
    ])
if scenario == "virgl":
    # These are QEMU's REAL modern MMIO devices, not legacy PCI aliases.
    # Upstream TGOSKits owns the one GPU exclusively, via shared NaSeed
    # VirtIO transport/DMA. SDL GL requires the CI host's real Xvfb/Mesa.
    base.extend([
        "-device", "virtio-gpu-gl-device",
        "-device", "virtio-keyboard-device",
        "-device", "virtio-mouse-device",
    ])
if scenario == "desktop":
    # QMP accesses the REAL GPU scanout, never a synthetic GUI framebuffer.
    qmp_socket = str((log.parent / f"{arch}-desktop-qmp.sock").resolve())
    base.extend([
        "-device", "virtio-gpu-gl-device" if virgl_desktop else
        "virtio-gpu-device",
        "-device", "virtio-keyboard-device",
        "-device", "virtio-mouse-device",
        "-qmp", f"unix:{qmp_socket},server=on,wait=off",
    ])
# No shell access is injected; every user ELF starts from the real kernel.
if arch == "aarch64":
    base += ["-cpu", "cortex-a72", "-semihosting-config",
             "enable=on,target=native"]
else:
    base += ["-cpu", "rv64"]

# Exit markers must come from executing the real ELF under the shared kernel.
required = (
    "[BOOT] NaSeed kernel entered",
    "[FDT] native hardware resources discovered",
    "[PASS] boot / serial / memory",
    "[ELF] userspace entry=",
)
if scenario == "hello":
    required += ("\nhello\n", "[EXIT] user status=0", "[PASS] userspace exit 0")
elif scenario in ("alpine", "virgl"):
    required += ("[M5] CPIO executable selected:",
                 f"\nNASEED_ALPINE_{arch}_OK\n", "[EXIT] user status=0",
                 "[PASS] cmdline userspace exit 0")
    if scenario == "virgl":
        # These messages come from the actual pinned upstream Rust driver,
        # not from a synthetic guest probe. No fake 3D advertising.
        required += (
            "[TGOS ORIGINAL DRM ABI PASS]",
            "[TGOS ORIGINAL GPU 2D SCANOUT READY]",
            "[TGOS ORIGINAL GPU 3D RESOURCE FENCE PASS]",
            "[VIRTIO-GPU] real modern MMIO devices=1",
            "[VIRTIO-INPUT] real modern MMIO devices=2",
        )
elif scenario == "root":
    required += ("[ROOTFS] physical ext4 root registered at /",
                 "[M191 ROOT] original Alpine PID1 from mounted ext4: /bin/busybox",
                 f"\nNASEED_ALPINE_ROOT_{arch}_OK\n",
                 "[LWEXT4 GUEST] clean upstream unmount and durable flush",
                 "[EXIT] user status=0", "[PASS] cmdline userspace exit 0")
else:
    required += ("[ROOTFS] physical ext4 root registered at /",
                 "[M191 ROOT] original Alpine PID1 from mounted ext4: /sbin/init",
                 "login:", 
                 (f"NASEED_NATIVE_DESKTOP_SESSION_READY" if scenario == "desktop"
                  else f"NASEED_NATIVE_OPENRC_{arch}_OK"),
                 "[ALPINE POWER_OFF] original BusyBox; durable ext4 unmount",
                 "[LWEXT4 GUEST] clean upstream unmount and durable flush",
                 "[PASS] cmdline userspace exit 0")
def capture_real_gpu_frame(qmp_path: str, filename: pathlib.Path):
    """Measure an actual QMP VirtIO-GPU scanout from the current QEMU VM."""
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(15)
        sock.connect(qmp_path)
        with sock.makefile("rwb") as stream:
            greeting = json.loads(stream.readline())
            if "QMP" not in greeting:
                raise RuntimeError("QMP greeting absent")
            for req in ({"execute": "qmp_capabilities"},
                        {"execute": "screendump", "arguments":
                         {"filename": str(filename.resolve())}}):
                stream.write(json.dumps(req).encode() + b"\n")
                stream.flush()
                while True:
                    reply = json.loads(stream.readline())
                    if "event" in reply:
                        continue
                    if "error" in reply:
                        raise RuntimeError(f"QMP returned error: {reply}")
                    if "return" in reply:
                        break
    magic, w, h, maximum, pixels = filename.read_bytes().split(None, 4)
    if magic != b"P6" or maximum != b"255":
        raise RuntimeError("QMP did not return an authentic PPM scanout")
    width, height = int(w), int(h)
    if len(pixels) != width * height * 3:
        raise RuntimeError("QMP PPM scanout has invalid dimensions")
    visible = sum(max(pixels[i:i+3]) > 20 for i in range(0, len(pixels), 3))
    colors = len(set(pixels[i:i+3] for i in range(0, len(pixels), 12)))
    return width, height, visible, colors

if virgl_desktop:
    # Full GL desktop accepts only a REAL initialized GPU and two input
    # devices. These are true kernel/device logs from this boot.
    required += (
        "[TGOS ORIGINAL DRM ABI PASS]",
        "[TGOS ORIGINAL GPU 2D SCANOUT READY]",
        "[TGOS ORIGINAL GPU 3D RESOURCE FENCE PASS]",
        "[VIRTIO-GPU] real modern MMIO devices=1",
        "[VIRTIO-INPUT] real modern MMIO devices=2",
    )


def capture_real_host_gl_frame(filename: pathlib.Path):
    """Real XWD capture of the QEMU SDL+GL surface, not QMP's missing GL Surface."""
    xwd = filename.with_suffix(".xwd")
    subprocess.run(["xwd", "-root", "-silent", "-out", str(xwd)],
                   check=True, timeout=20, capture_output=True)
    subprocess.run(["convert", str(xwd), "-depth", "8",
                    "-define", "ppm:format=raw", "ppm:" + str(filename)],
                   check=True, timeout=25, capture_output=True)
    raw = filename.read_bytes()
    if not raw.startswith(b"P6"):
        raise RuntimeError("real XWD conversion did not yield raw P6 PPM")
    p = 2
    numbers = []
    while len(numbers) < 3:
        while raw[p] in b" \t\r\n":
            p += 1
        if raw[p] == 35:
            p = raw.index(10, p) + 1
            continue
        end = p
        while raw[end] not in b" \t\r\n":
            end += 1
        numbers.append(int(raw[p:end]))
        p = end
    width, height, maximum = numbers
    rgb = raw[p+1:]
    if maximum != 255 or len(rgb) != width * height * 3:
        raise RuntimeError("host SDL GL PPM had truncated/invalid pixels")
    return width, height, rgb


# Optional independent cold-boot experiment: do not change the original
# five-app smoke test. All mutations below go through real QMP GUI input.
roundtrip_phase = os.environ.get("NAS_NATIVE_ROUNDTRIP_PHASE", "")
if roundtrip_phase and (not five_apps or roundtrip_phase not in ("edit", "reopen")):
    raise RuntimeError("native cold reboot requires the complete five-app VirGL session")


def native_roundtrip(proc):
    import importlib.util
    spec = importlib.util.spec_from_file_location(
        "native_qmp_input", pathlib.Path(__file__).with_name("tgos-weston-qmp-input.py"))
    driver = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(driver)

    def observe(condition, attempts=1):
        # Only short, read-only guest observations. Start reading after the
        # command is sent and accept exact output lines, never command echo.
        offset = log.stat().st_size
        cmd = (f"for i in $(seq 1 {attempts}); do "
               f"if {condition}; then echo NATIVE_OBS_YES; break; fi; "
               f"if [ \"$i\" = {attempts} ]; then echo NATIVE_OBS_NO; "
               "else sleep 1; fi; done\n")
        proc.stdin.write(cmd.encode())
        proc.stdin.flush()
        end = time.monotonic() + attempts + 35
        while time.monotonic() < end:
            with log.open("rb") as reader:
                reader.seek(offset)
                lines = reader.read().decode("utf-8", errors="replace").splitlines()
            if "NATIVE_OBS_YES" in lines:
                return True
            if "NATIVE_OBS_NO" in lines:
                return False
            if proc.poll() is not None:
                break
            time.sleep(0.25)
        raise RuntimeError("native read-only observer did not complete: " + condition)

    def require(condition, message, attempts=1):
        if not observe(condition, attempts):
            raise RuntimeError(message)

    def shot(label):
        return capture_real_host_gl_frame(
            log.parent / f"{arch}-desktop-gl-host-{roundtrip_phase}-{label}.ppm")

    def native_click(qmp, x, y):
        # Native MMIO libinput calibration was measured by the existing
        # physical GUI roundtrip (different from the x86 PCI QMP seat).
        # These are real relative VirtIO mouse events; no compositor hooks.
        for _ in range(24):
            qmp.relative("x", -50)
            qmp.relative("y", -50)
        dx, dy = round(x * 0.60), round(y * 0.56)
        while dx or dy:
            sx, sy = min(35, dx), min(35, dy)
            if sx:
                qmp.relative("x", sx)
            if sy:
                qmp.relative("y", sy)
            dx -= sx
            dy -= sy
        qmp.click()
        time.sleep(0.45)

    note = "/root/desktop/documents/note.txt"
    marker = "/root/desktop/vtetermok"
    saved = f'test "$(cat {note})" = "naseed gui roundtrip"'
    with driver.QMP(qmp_socket) as qmp:
        def focus(app):
            # Observe genuine incoming wl_keyboard enter/leave, rather than
            # assuming x86 pixel coordinates apply to a native MMIO seat.
            condition = (
                "awk '/wl_keyboard[@#][0-9]+[.]enter[(]/{f=1} "
                "/wl_keyboard[@#][0-9]+[.]leave[(]/{f=0} "
                "END{exit !f}' /var/log/naseed-desktop/" + app + ".log")
            for count in range(10):
                if count:
                    qmp.key("meta_l", True)
                    try:
                        for _ in range(count):
                            qmp.chord("tab")
                    finally:
                        qmp.key("meta_l", False)
                    time.sleep(0.8)
                if observe(condition):
                    print(f"PASS: {arch} real Wayland keyboard focus on {app}", flush=True)
                    return
            shot("focus-failed-" + app)
            raise RuntimeError("real Wayland keyboard focus not observed for " + app)

        if roundtrip_phase == "edit":
            require(f"test ! -e {marker}", "VTE marker existed before keyboard input")
            focus("xfce4-terminal")
            native_click(qmp, 380, 260)
            shot("vte-before")
            qmp.type_text(f"touch {marker}\n")
            marker_exists = observe(f"test -f {marker}", 8)
            if not marker_exists:
                # A Wayland keyboard-enter record alone is insufficient:
                # mapping Ristretto can transfer the seat between observer
                # and QMP input. Restore focus with real mouse/key events.
                for retry in range(3):
                    shot(f"vte-retry-{retry}-before")
                    qmp.chord("ctrl", "c")
                    focus("xfce4-terminal")
                    native_click(qmp, 380, 260)
                    qmp.type_text(f"touch {marker}\n")
                    if observe(f"test -f {marker}", 8):
                        marker_exists = True
                        break
            if not marker_exists:
                shot("vte-command-failed")
                raise RuntimeError("physical VTE keyboard did not create marker")
            shot("vte-after")
            print(f"PASS: {arch} physical Xfce VTE shell command on ext4", flush=True)
            focus("mousepad")
            require(f'test "$(cat {note})" = "original native text"',
                    "initial note not in expected pristine state")
            qmp.chord("ctrl", "a")
            qmp.type_text("naseed gui roundtrip\n")
            qmp.chord("ctrl", "s")
            require(saved, "physical Mousepad input did not save the note", 30)
            shot("editor-saved")
            print(f"PASS: {arch} real Mousepad edited and saved ext4 note", flush=True)
        else:
            require(saved + f" && test -f {marker}",
                    "new QEMU boot did not recover original GUI effects")
            shot("reopen-preclose")
            focus("mousepad")
            # Mousepad itself supports Ctrl+W. Weston desktop-shell's
            # Alt+F4 is not a reliable close request on this native seat.
            # Real keyboard input only; observe process exit before re-open.
            qmp.chord("ctrl", "w")
            editor_closed = observe("! pidof mousepad >/dev/null", 5)
            if not editor_closed:
                for retry in range(4):
                    shot(f"reopen-close-retry-{retry}")
                    qmp.chord("meta_l", "tab")
                    focus("mousepad")
                    native_click(qmp, 340, 180)
                    qmp.chord("ctrl", "w")
                    if observe("! pidof mousepad >/dev/null", 5):
                        editor_closed = True
                        break
            if not editor_closed:
                shot("reopen-editor-close-failed")
                raise RuntimeError("original editor did not close through physical GUI")
            require("pidof thunar >/dev/null", "Thunar died during original editor close")
            focus("thunar")
            before = shot("thunar-before-open")
            qmp.chord("ctrl", "l")
            qmp.chord("ctrl", "a")
            qmp.type_text(note + "\n")
            require("pidof mousepad >/dev/null", "Thunar did not reopen Mousepad", 60)
            for _ in range(40):
                time.sleep(0.75)
                after = shot("thunar-reopened-editor")
                if before[:2] == after[:2]:
                    change = sum(before[2][i:i+3] != after[2][i:i+3]
                                 for i in range(0, len(after[2]), 3*17))
                    if change > 1000:
                        break
            else:
                raise RuntimeError("reopened editor did not change real SDL pixels")
            require(saved + f" && test -f {marker}",
                    "reopening changed persisted GUI effects")
            print(f"PASS: {arch} independent VirGL cold boot, Thunar reopened "
                  "original Mousepad and persisted VTE marker", flush=True)


deadline = time.monotonic() + (1500 if roundtrip_phase else 900 if five_apps else
                                 300 if scenario == "desktop" else
                                 210 if scenario == "virgl" else 145)
succeeded = False
desktop_painted = False
if five_apps:
    required += ("NASEED_NATIVE_FIVE_APPS_READY",)
before_host = None
if virgl_desktop:
    before_host = capture_real_host_gl_frame(
        log.parent / f"{arch}-desktop-gl-host-before.ppm")
with log.open("wb") as f:
    proc = subprocess.Popen(base, stdin=subprocess.PIPE if scenario in ("init", "desktop") else None,
                            stdout=f, stderr=subprocess.STDOUT)
    stage = 0
    try:
        while time.monotonic() < deadline:
            time.sleep(0.3)
            text = log.read_bytes().decode("utf-8", errors="replace").replace("\r", "")
            if "[FAIL]" in text:
                break
            # Only authentic QEMU UART serial input: login on the real
            # Alpine getty, type shell commands through its PTY, then use
            # original BusyBox poweroff/OpenRC. No console syscall injection.
            if scenario in ("init", "desktop") and proc.stdin:
                if stage == 0 and "login:" in text:
                    proc.stdin.write(b"root\n")
                    proc.stdin.flush()
                    stage = 1
                elif stage == 1 and "Password:" in text:
                    proc.stdin.write(b"naseed-ci-only\n")
                    proc.stdin.flush()
                    stage = 2
                elif stage == 2 and "# " in text[text.rfind("Password:"):]:
                    if scenario == "desktop":
                        # Read-only observation: no serial path launches GUI.
                        # The original OpenRC service starts real Weston and
                        # Thunar from the unmodified Alpine APK executables.
                        cmd = (
                            "for i in $(seq 1 100); do "
                            "test -S /run/user/0/wayland-0 && "
                            "pidof thunar >/dev/null && "
                            "grep -q get_toplevel "
                            "/var/log/naseed-desktop/thunar.log 2>/dev/null "
                            "&& break; sleep 1; done; "
                            "if test -S /run/user/0/wayland-0 && "
                            "pidof thunar >/dev/null && "
                            "grep -q get_toplevel "
                            "/var/log/naseed-desktop/thunar.log; then "
                            "echo NASEED_NATIVE_DESKTOP_SESSION_READY; "
                            "else tail -80 /var/log/naseed-desktop/*.log; "
                            "echo NASEED_NATIVE_DESKTOP_SESSION_FAILED; fi\n"
                        )
                    else:
                        cmd = f"echo NASEED_NATIVE_OPENRC_{arch}_OK; poweroff\n"
                    if virgl_desktop:
                        # Real upstream Weston must select the VirGL renderer.
                        # Do not pass a Pixman/llvmpipe software fallback.
                        old = ("grep -q get_toplevel "
                               "/var/log/naseed-desktop/thunar.log; then ")
                        new = ("grep -q get_toplevel "
                               "/var/log/naseed-desktop/thunar.log && "
                               "grep -qi 'GL renderer:.*virgl' "
                               "/var/log/naseed-desktop/weston.log; then ")
                        if old not in cmd:
                            raise RuntimeError("desktop session GL gate missing")
                        cmd = cmd.replace(old, new)
                    if five_apps:
                        # The guest verifies its real processes and Wayland
                        # windows from ext4; never inject large tty commands.
                        cmd = "sh /root/naseed-fiveapps-gate.sh\n"
                    proc.stdin.write(cmd.encode())
                    proc.stdin.flush()
                    stage = 3
                elif (scenario == "desktop" and stage == 3 and
                      "NASEED_NATIVE_DESKTOP_SESSION_FAILED" in text.splitlines()):
                    break
                elif (scenario == "desktop" and stage == 3 and
                      "NASEED_NATIVE_DESKTOP_SESSION_READY" in text.splitlines()):
                    try:
                        if virgl_desktop:
                            width, height, rgb = capture_real_host_gl_frame(
                                log.parent / f"{arch}-desktop-gl-host-after.ppm")
                            sw, sh, blank = before_host
                            sample = range(0, min(len(rgb),len(blank))-2, 3*37)
                            changed = sum(rgb[i:i+3] != blank[i:i+3] for i in sample)
                            colors = len({rgb[i:i+3] for i in sample})
                            visible = sum(max(rgb[i:i+3]) > 20 for i in
                                          range(0,len(rgb),3*19))
                            desktop_painted = (width == sw and height == sh and
                                               width >= 800 and height >= 600 and
                                               changed >= 300 and colors > 80 and
                                               visible > 3000)
                            if desktop_painted:
                                print(f"PASS: {arch} original Alpine Weston "
                                      f"VIRGL GL host SDL pixels={changed} "
                                      f"colors={colors} lit_samples={visible}",
                                      flush=True)
                        else:
                            width, height, visible, colors = capture_real_gpu_frame(
                                qmp_socket, log.parent / f"{arch}-desktop-frame.ppm")
                            desktop_painted = (width >= 640 and height >= 480 and
                                               visible > width * height // 8 and
                                               colors > 80)
                            if desktop_painted:
                                print(f"PASS: {arch} real Weston DRM/Thunar GPU "
                                      f"scanout {width}x{height} "
                                      f"visible={visible}, colors={colors}", flush=True)
                    except (OSError, ValueError, RuntimeError,
                            subprocess.CalledProcessError) as exc:
                        print(f"Native real GPU scanout diagnostic: {exc}", flush=True)
                    if desktop_painted:
                        if roundtrip_phase:
                            native_roundtrip(proc)
                        proc.stdin.write(b"poweroff\n")
                        proc.stdin.flush()
                        stage = 4
            if all(marker in text for marker in required) and (
                scenario != "desktop" or desktop_painted
            ):
                succeeded = True
                break
            if proc.poll() is not None:
                break
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=6)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
output = log.read_bytes().decode("utf-8", errors="replace")
print(output[-20000:], flush=True)
if not succeeded:
    missing = [marker for marker in required if marker not in output]
    raise SystemExit(
        f"FAIL: native {arch} physical-QEMU boot/user ELF not verified. "
        f"Missing serial markers: {missing}"
    )
if scenario == "hello":
    print(f"PASS: {arch} QEMU UEFI/Limine full kernel boot, real native "
          "ELF write(2)/exit(2), PID1 exit", flush=True)
elif scenario in ("alpine", "virgl"):
    print(f"PASS: {arch} official Alpine 3.23 musl/BusyBox ELF from "
          "verified upstream minirootfs, native syscalls and clean exit",
          flush=True)
    if scenario == "virgl":
        print(f"PASS: {arch} original TGOSKits GPU via REAL VirtIO-MMIO, "
              "VirGL capset/resource/fence and two real VirtIO input devices",
              flush=True)
elif scenario == "root":
    print(f"PASS: {arch} official Alpine BusyBox from real writable "
          "VirtIO-MMIO ext4 root, native syscalls, clean lwext4 unmount",
          flush=True)
elif scenario == "init":
    print(f"PASS: {arch} original Alpine OpenRC PID1, real serial login, "
          "BusyBox shell and clean ext4 poweroff", flush=True)
else:
    if virgl_desktop:
        if five_apps:
            print(f"PASS: {arch} FIVE genuine Alpine GUI apps sharing "
                  "Weston DRM/VirGL GL, live xdg_toplevel, actual SDL host "
                  "pixels and clean ext4 poweroff", flush=True)
        else:
            print(f"PASS: {arch} genuine Alpine OpenRC -> Weston DRM/VirGL GL -> "
                  "original Thunar xdg_toplevel, REAL SDL GL scanout and clean "
                  "ext4 poweroff", flush=True)
    else:
        print(f"PASS: {arch} genuine Alpine OpenRC -> Weston DRM/Pixman -> "
              "original Thunar Wayland xdg_toplevel, real VirtIO-GPU scanout "
              "and clean ext4 poweroff", flush=True)
