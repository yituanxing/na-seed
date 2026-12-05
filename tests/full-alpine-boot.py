#!/usr/bin/env python3
"""Boot a normally installed distro root; no application-specific guest shim."""
import os
import re
from importlib import import_module
from tempfile import TemporaryDirectory
from pathlib import Path
import sys
import time
import subprocess
import pexpect

riscv_observer = import_module("full-alpine-riscv-frontend")

arch, work, phase = sys.argv[1:]
xfce_mode = os.environ.get("NAS_FULL_XFCE") == "1"
fast_desktop = os.environ.get("NAS_FAST_DESKTOP") == "1"
if fast_desktop and (not xfce_mode or arch != "x86_64"):
    raise SystemExit("FAST_DESKTOP requires x86_64 + original Alpine XFCE")
accel = os.environ.get("NAS_ALPINE_X86_ACCEL", "tcg")
if accel not in ("tcg", "kvm") or (accel == "kvm" and arch != "x86_64"):
    raise SystemExit("NAS_ALPINE_X86_ACCEL requires tcg, or kvm on x86_64")
host_display = os.environ.get("NAS_ALPINE_HOST_DISPLAY", "sdl")
host_display_ab = os.environ.get("NAS_ALPINE_HOST_DISPLAY_AB") == "1"
if host_display not in ("sdl", "gtk") or (host_display != "sdl" and not (
        host_display_ab and fast_desktop and accel == "kvm")):
    raise SystemExit("Unsupported Alpine host frontend control")
display_arg = {"sdl": "sdl,gl=on", "gtk": "gtk,gl=on,show-menubar=off"}[host_display]
riscv_stock_xfce = arch == "riscv64" and xfce_mode and not fast_desktop
components_audit = os.environ.get("NAS_ALPINE_XFCE_COMPONENTS_AUDIT") == "1"
if components_audit and not (fast_desktop and host_display == "sdl" and
                             os.environ.get("NAS_ALPINE_XFWM_SOURCE_AB") == "fix"):
    raise SystemExit("panel/background audit requires the exact rebuilt XFWM/SDL lane")

xfwm_staged_sha = os.environ.get("NAS_ALPINE_XFWM_STAGED_SHA")
if xfwm_staged_sha:
    if not (fast_desktop and accel == "kvm" and re.fullmatch("[a-f0-9]{64}", xfwm_staged_sha)):
        raise SystemExit("invalid installed XFWM candidate hash")
xfwm_compositor = os.environ.get("NAS_ALPINE_XFWM_COMPOSITOR", "stock")
if xfwm_compositor not in ("stock", "off", "vblank-off") or (
        xfwm_compositor != "stock" and not (fast_desktop and accel == "kvm")):
    raise SystemExit("Alpine xfwm comparison is only a fast x86_64 KVM diagnostic")
bootstrap_defaults = os.environ.get("NAS_ALPINE_XFWM_BOOTSTRAP_DEFAULTS") == "1"
riscv_defaults_ab = os.environ.get("NAS_ALPINE_RISCV_DEFAULTS_AB", "off")
riscv_vendor_sha = os.environ.get("NAS_ALPINE_RISCV_XFWM_VENDOR_SHA", "")
if riscv_defaults_ab not in ("off", "control", "seed"):
    raise SystemExit("invalid RISC-V Alpine XFWM profile")
if riscv_defaults_ab != "off" and not (
        riscv_stock_xfce and xfwm_compositor == "stock" and host_display == "sdl" and
        not host_display_ab and not xfwm_staged_sha and not components_audit and
        bootstrap_defaults == (riscv_defaults_ab == "seed") and
        re.fullmatch("[a-f0-9]{64}", riscv_vendor_sha)):
    raise SystemExit("invalid RISC-V installed original XFWM profile or vendor hash")

if bootstrap_defaults and riscv_defaults_ab == "off" and (not fast_desktop or xfwm_compositor != "stock" or
                           os.environ.get("NAS_EXPERIMENT_READY_STREAM_LATENCY") != "1"):
    raise SystemExit("vendor-default bootstrap is only the explicitly opted-in Alpine diagnostic")
work = Path(work).resolve()
assert phase in ("install", "reboot")
def fw(*paths):
    return str(next(Path(p) for p in paths if Path(p).is_file()))
args = ["-m", "3072M", "-smp", "1", "-display", display_arg,
        "-monitor", "none", "-serial", "stdio", "-no-reboot", "-no-shutdown",
        "-nic", "none"]
if arch == "x86_64":
    firmware = fw("/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_CODE.fd")
    # The diagnostic KVM lane must actually use KVM or fail explicitly.
    # Do not silently fall back, or alter machine/CPU/display parameters.
    print(f"ALPINE_X86_QEMU_ACCEL={accel}", flush=True)
    args += ["-M", f"q35,accel={accel}", "-cpu", "qemu64", "-vga", "none",
             "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
             "-drive", f"if=pflash,unit=0,format=raw,file={firmware},readonly=on",
             "-cdrom", str(work / "boot.iso"),
             "-drive", f"if=none,id=root,format=raw,file={work/'root.img'}",
             "-device", "virtio-blk-pci,drive=root,disable-legacy=on",
             "-device", "virtio-gpu-gl-pci,disable-legacy=on",
             "-device", "virtio-keyboard-pci,disable-legacy=on",
             "-device", "virtio-mouse-pci,disable-legacy=on"]
else:
    firmware = fw("/usr/share/AAVMF/AAVMF_CODE.fd") if arch == "aarch64" else fw(
        "/usr/share/qemu-efi-riscv64/RISCV_VIRT_CODE.fd")
    args += ["-machine", "virt" if arch == "aarch64" else "virt,acpi=off",
             "-cpu", "cortex-a72" if arch == "aarch64" else "rv64",
             "-global", "virtio-mmio.force-legacy=false",
             "-drive", f"if=pflash,unit=0,format=raw,file={firmware},readonly=on",
             "-drive", f"if=none,id=bootdisk,format=raw,file={work/'boot-efi.img'},readonly=on",
             "-device", "virtio-blk-pci,drive=bootdisk",
             "-drive", f"if=none,id=root,format=raw,file={work/'root.ext4'}",
             "-device", "virtio-blk-device,drive=root",
             "-device", "virtio-gpu-gl-device",
             "-device", "virtio-keyboard-device", "-device", "virtio-mouse-device"]
    if arch == "aarch64":
        args += ["-semihosting-config", "enable=on,target=native"]

# Independent host console observation only. Never used as a desktop PASS.
qmp_dir = None
if fast_desktop and os.environ.get("NAS_DIAG_ALPINE_HOST_SCANOUT") == "1":
    qmp_dir = TemporaryDirectory(prefix="na-qmp-", dir="/tmp")
    qmp_address = Path(qmp_dir.name) / "monitor"
    args += ["-qmp", f"unix:{qmp_address},server=on,wait=off"]

def host_scanout_samples(stage):
    if qmp_dir is None:
        return {}
    results = {}
    observer = import_module("full-alpine-qmp-frame")
    samples = [
        ("FRONTEND_WINDOW", work / f"{phase}-{host_display}-{stage}.xwd", observer.capture_sdl_window),
        ("QMP_FRAME", work / f"{phase}-qmp-{stage}.ppm",
         lambda path: observer.capture(qmp_address, path)),
    ]
    for source, path, capture in samples:
        try:
            width, height, colors, nonblack = results[source] = capture(path)
            print(f"ALPINE_{source} stage={stage} width={width} height={height} "
                  f"colors={colors} sampled_nonblack={nonblack}", flush=True)
        except (OSError, ValueError, subprocess.SubprocessError) as exc:
            path.unlink(missing_ok=True)
            print(f"ALPINE_{source} stage={stage} unavailable={exc}", flush=True)
    return results


def observe_serial(guest, seconds):
    """Keep QEMU's stdio PTY flowing without sending guest commands."""
    end = time.monotonic() + seconds
    received = 0
    while (remaining := end - time.monotonic()) > 0:
        try:
            # pexpect writes these bytes to the configured guest log itself.
            received += len(guest.read_nonblocking(8192, timeout=remaining))
        except pexpect.TIMEOUT:
            break
        # EOF is a real early guest exit; leave it for existing diagnostics.
    return received


def screenshot(name):
    path = work / (phase + "-" + name + ".xwd")
    subprocess.run(["xwd", "-root", "-silent", "-out", str(path)],
                   check=True, timeout=20)
    raw = subprocess.check_output(["convert", str(path), "-depth", "8",
                                   "-define", "ppm:format=raw", "rgb:-"], timeout=30)
    assert len(raw) == 1280 * 800 * 3, len(raw)
    return raw

log = work / (phase + "-serial.log")
before = screenshot("before")
with log.open("w") as output:
    guest = pexpect.spawn("qemu-system-" + arch, args, encoding="utf-8",
                          codec_errors="replace", timeout=300)
    guest.logfile_read = output
    try:
        guest.expect("login:", timeout=600)
        guest.sendline("root")
        guest.expect("Password:")
        guest.sendline("naseed-ci-only")
        guest.expect(r"# ")
        def run(command, name, timeout=120, required=True):
            guest.sendline(command + "; rc=$?; printf '\\nFULL_STEP_%s_%s\\n' " + name + " \"$rc\"")
            guest.expect(r"\r*\nFULL_STEP_" + name + r"_([0-9]+)\r*\n", timeout=timeout)
            rc = int(guest.match.group(1))
            guest.expect(r"# ")
            if rc:
                print(f"FAIL: {arch}/{phase} {name} returned {rc}", flush=True)
                if required:
                    raise RuntimeError(f"{arch}/{phase}: {name} returned {rc}")
                return False
            print(f"PASS: {arch}/{phase} {name}", flush=True)
            return True

        if riscv_defaults_ab != "off":
            run(f"test \"$(sha256sum /usr/bin/xfwm4 | cut -d ' ' -f 1)\" = {riscv_vendor_sha} "
                f"&& echo ALPINE_RISCV_XFWM_GUEST_VENDOR_SHA={riscv_vendor_sha}",
                "RISCV_ORIGINAL_XFWM_PACKAGE", 90)

        # Fast developer acceptance: do NOT redo apk/git/sqlite or full ABI
        # regression on every kernel edit. These stay in the untouched final
        # three-ISA two-boot job. Still require stock init, LightDM, Xorg,
        # real input services, sender PID and actual compositor pixels.
        if fast_desktop:
            print("FAST_DESKTOP: cached original Alpine, one real x86 GUI boot", flush=True)
            run("test -s /etc/apk/world && test -x /usr/bin/startxfce4 && "
                "apk info -e alpine-base openrc xfce4 lightdm xorg-server thunar",
                "FAST_ORIGINAL_ALPINE_ROOTFS", 90)
            run("cc -O2 -Wall -Wextra -Werror /root/naseed-siginfo-probe.c "
                "-o /root/naseed-siginfo-probe && /root/naseed-siginfo-probe",
                "SIGUSR1_REAL_SENDER_PID", 100)
            # The LightDM 1.32 session-child code must drop effective UID/GID,
            # create the real user's X11 auth file with O_CREAT|O_TRUNC,
            # then reclaim root before it ever forks /etc/X11/xinit/Xsession.
            # Reproduce those Linux ABI operations as an INDEPENDENT probe,
            # not by pre-creating a fake .Xauthority for LightDM itself.
            run("cc -O2 -Wall -Wextra -Werror "
                "/root/naseed-lightdm-preexec-probe.c -o /root/naseed-lightdm-preexec-probe "
                "&& /root/naseed-lightdm-preexec-probe",
                "LIGHTDM_REAL_EUID_XAUTH_PREEXEC", 100, required=False)
            # Match sd-device's resolved sysfs validation without disabling
            # it in the vendor daemon or changing its device database.
            run("cc -O2 -Wall -Wextra -Werror /root/naseed-sysfs-device-probe.c "
                "-o /root/naseed-sysfs-device-probe && /root/naseed-sysfs-device-probe",
                "SYSFS_PINNED_DRM_DEVICE_ABI", 70, required=False)
            udev_ok = run("rc-service udev status && "
                          "test -f /run/udev/data/c13:64 && "
                          "test -f /run/udev/data/c13:65",
                          "FAST_STOCK_UDEV_INPUT", 100, required=False)
            seatd_ok = run("rc-service seatd status", "FAST_STOCK_SEATD",
                           80, required=False)
            system_dbus_ok = run("rc-service dbus status", "FAST_STOCK_DBUS",
                                 80, required=False)
            elogind_ok = run("rc-service elogind status", "FAST_STOCK_ELOGIND",
                             80, required=False)
            polkit_ok = run("rc-service polkit status", "FAST_STOCK_POLKIT",
                            80, required=False)
            if not elogind_ok or not polkit_ok:
                run("rc-status -a; rc-service elogind status; "
                    "rc-service polkit status; "
                    "cat /etc/pam.d/lightdm-autologin 2>/dev/null; "
                    "tail -80 /var/log/messages 2>/dev/null; true",
                    "FAST_REAL_SESSION_SERVICE_DIAG", 100, required=False)
        else:
            run("cat /etc/alpine-release && test -s /etc/apk/world && "
                "test -x /usr/bin/startxfce4 && apk info -e alpine-base openrc xfce4", "ROOTFS")
            if os.environ.get("NAS_ENABLE_M253_PROBE") == "1":
                run("python3 /root/naseed-dac-probe.py", "REAL_NONROOT_DAC", 120)
            # OpenRC legitimately loads built-in AF_UNIX via stock modprobe;
            # then assert actual Linux listen(0) and record boundaries, not
            # merely a socket() success stub.
            run("release=$(uname -r) && "
                "printf 'ALPINE_GUEST_BUILTIN_UNIX_RELEASE=%s\\n' \"$release\" && "
                "test -s /lib/modules/\"$release\"/modules.builtin && modprobe -q unix",
                "UNIX_BUILTIN")
            run("python3 /root/naseed-unix-probe.py", "UNIX_REAL_ABI", 120)
            run("python3 /root/naseed-pidfd-probe.py", "PIDFD_WAITID_ABI", 120)
            run("python3 /root/naseed-drm-cap-probe.py", "DRM_CAPABILITIES", 120)
            run("python3 /root/naseed-auxv-probe.py", "ELF_REAL_AUXV_CREDENTIALS", 120)
            run("cc -O2 -Wall -Wextra -Werror /root/naseed-siginfo-probe.c "
                "-o /root/naseed-siginfo-probe && /root/naseed-siginfo-probe",
                "SIGUSR1_REAL_SENDER_PID", 180)
            run("python3 /root/naseed-devtmpfs-probe.py", "DEVTMPFS_REAL_SYMLINK_RENAME", 120)
            run("python3 /root/naseed-kobject-probe.py", "KOBJECT_UDEV_GROUP2", 120)
            # A failed system daemon must not conceal independent distro
            # capability results. The final verdict still fails closed.
            # Real unmodified Alpine eudev must enumerate physical VirtIO input
            # before Weston's input backend starts. Do not fake ID_INPUT or
            # --continue-without-input to suppress missing device state.
            udev_ok = run(
                "rc-status -a; test -L /etc/runlevels/sysinit/udev && "
                "test -L /etc/runlevels/sysinit/udev-trigger && "
                "grep -Eq '^[[:space:]]*nodev[[:space:]]+devtmpfs$' /proc/filesystems && "
                "awk '$2==\"/dev\" && $3==\"devtmpfs\" {ok=1} END {exit !ok}' /proc/mounts && "
                "rc-service udev status && "
                "test -f /run/udev/data/c13:64 && "
                "test -f /run/udev/data/c13:65 && "
                "grep -qx 'E:ID_INPUT=1' /run/udev/data/c13:64 && "
                "grep -qx 'E:ID_INPUT=1' /run/udev/data/c13:65 && "
                "udevadm info --query=property --name=/dev/input/event0 | grep -qx 'ID_INPUT=1' && "
                "udevadm info --query=property --name=/dev/input/event1 | grep -qx 'ID_INPUT=1' && "
                "test \"$(grep -l '^E:ID_INPUT_KEYBOARD=1$' /run/udev/data/c13:64 /run/udev/data/c13:65 | wc -l)\" -eq 1 && "
                "test \"$(grep -l '^E:ID_INPUT_MOUSE=1$' /run/udev/data/c13:64 /run/udev/data/c13:65 | wc -l)\" -eq 1",
                "UDEV_REAL_DEVICE", required=False)
            if not udev_ok:
                # Distinguish absent live udevd, control socket IPC, failed
                # uevent dispatch, and rules not assigning ID_INPUT. The test
                # remains FAILED: none of this is substituted for boot-time udev.
                run("rc-service udev status; pidof udevd || :; "
                    "ls -la /run/udev /run/udev/control /run/udev/data 2>&1; "
                    "cat /sys/devices/virtual/input/input0/event0/uevent; "
                    "cat /sys/devices/virtual/input/input0/capabilities/ev; "
                    "cat /sys/devices/virtual/input/input0/capabilities/key; "
                    "cat /sys/devices/virtual/input/input1/capabilities/rel; "
                    "timeout 8 udevadm control --ping 2>&1; true",
                    "UDEV_LIVE_STATE", 80, required=False)
                run("timeout 12 udevadm trigger --action=add "
                    "--subsystem-match=input --verbose 2>&1; "
                    "timeout 12 udevadm settle --timeout=8 2>&1; "
                    "udevadm info --query=property --name=/dev/input/event0; "
                    "udevadm info --query=property --name=/dev/input/event1; "
                    "ls -la /run/udev/data 2>&1; true",
                    "UDEV_REAL_TRIGGER_DIAG", 80, required=False)
                run("timeout 12 udevadm test --action=add "
                    "/sys/devices/virtual/input/input0/event0 "
                    "> /root/naseed-udev-test.log 2>&1; "
                    "tail -100 /root/naseed-udev-test.log; true",
                    "UDEV_UPSTREAM_RULE_DIAG", 80, required=False)
            seatd_ok = run("rc-status -a; rc-service seatd status", "SEATD", required=False)
            system_dbus_ok = run("rc-service dbus status", "SYSTEM_DBUS", required=False)
            if not system_dbus_ok:
                # Genuine system-daemon stderr reveals whether failure comes from
                # nonroot credential transitions, socket ABI or configuration.
                # Never replace upstream D-Bus with a mock or run it as root.
                guest.sendline("timeout 8 dbus-daemon --system --nofork --nopidfile "
                               "--print-address=1 2>&1; echo FULL_DBUS_DIAG_END")
                guest.expect(r"\r*\nFULL_DBUS_DIAG_END\r*\n", timeout=40)
                guest.expect(r"# ", timeout=30)
    
            if phase == "install":
                run("! apk info -e tree && apk add --no-network /root/offline-apk/tree-*.apk "
                    "&& apk info -e tree && tree --version", "APK_INSTALL", 300)
                run("mkdir -p /root/native-build && cd /root/native-build && "
                    "printf '%s\\n' '#include <stdio.h>' 'int main(void) { puts(\"native installed Alpine\"); }' > main.c "
                    "&& cc -O2 main.c -o app && ./app > /root/full-rootfs-result.txt "
                    "&& grep -Fx 'native installed Alpine' /root/full-rootfs-result.txt", "NATIVE_TOOLCHAIN", 300)
                run("git init -q /root/native-repo && git -C /root/native-repo config user.name NaSeed "
                    "&& git -C /root/native-repo config user.email naseed@example.invalid "
                    "&& cp /root/full-rootfs-result.txt /root/native-repo/result "
                    "&& git -C /root/native-repo add result && git -C /root/native-repo commit -qm initial "
                    "&& sqlite3 /root/native.db 'create table t(x); insert into t values(42);' "
                    "&& python3 -c 'import sqlite3; assert sqlite3.connect(\"/root/native.db\").execute(\"select x from t\").fetchone()==(42,)'",
                    "REAL_USERLAND", 300)
            else:
                run("apk info -e tree && tree --version && /root/native-build/app "
                    "&& git -C /root/native-repo fsck --full && "
                    "test \"$(sqlite3 /root/native.db 'select x from t')\" = 42 "
                    "&& grep -Fx 'native installed Alpine' /root/full-rootfs-result.txt", "PERSISTENCE", 180)
    
        # Full acceptance remains fail-closed, but a genuine compositor
        # failure must not suppress independent ext4 shutdown/reboot coverage.
        gui_failures = []
        try:
            if xfce_mode:
                # Normal original Alpine OpenRC/LightDM graphical login, no
                # guest-specific compositor, fake WM or substituted application.
                # Auto-login is an ordinary supported LightDM seat setting for CI.
                lightdm_ok = run("rc-service lightdm status", "STOCK_LIGHTDM",
                                 required=False)
                run("test -f /usr/share/xsessions/xfce.desktop && "
                    "apk info -e xfce4 lightdm xorg-server && "
                    "test -x /usr/bin/startxfce4", "STOCK_XFCE_PACKAGES")
                session_limit = 90 if fast_desktop else 180
                session_ok = run(
                    f"for i in $(seq 1 {session_limit}); do "
                    "if pidof xfce4-session >/dev/null && "
                    "pidof xfwm4 >/dev/null && "
                    "pidof xfdesktop >/dev/null && "
                    "pidof xfce4-panel >/dev/null; then break; fi; "
                    # Early observation of an actual upstream session exit is
                    # more informative than polling four absent processes for
                    # another 90 seconds. Only the developer lane short-circuits.
                    + ("if grep -Eq 'Session pid=[0-9]+: Exited with return value [1-9]' "
                       "/var/log/lightdm/lightdm.log; then "
                       "echo FAST_XFCE_AUTLOGIN_FAILED; break; fi; "
                       if fast_desktop else "")
                    + "sleep 1; done; pidof xfce4-session && pidof xfwm4 && "
                    "pidof xfdesktop && pidof xfce4-panel",
                    "STOCK_XFCE_SESSION", 180 if fast_desktop else 400,
                    required=False)
                if xfwm_staged_sha and session_ok:
                    # Require a live xfwm process and the exact unchanged
                    # staged file; the kernel exec record below proves the
                    # launch path even when synthetic maps omit executable names.
                    run("( pids=$(pidof xfwm4) || exit 1; test -n \"$pids\" || exit 1; "
                        "printf 'ALPINE_XFWM_SOURCE_LIVE_PIDS=%s\\n' \"$pids\"; "
                        "for p in $pids; do "
                        "if grep -Eq ' /usr/bin/xfwm4$' /proc/\"$p\"/maps 2>/dev/null; then "
                        "printf 'ALPINE_XFWM_SOURCE_MAPS pid=%s executable=present\\n' \"$p\"; "
                        "else printf 'ALPINE_XFWM_SOURCE_MAPS pid=%s executable=unreported\\n' \"$p\"; fi; done; "
                        "actual=$(sha256sum /usr/bin/xfwm4) || exit 1; actual=${actual%% *}; "
                        "printf 'ALPINE_XFWM_SOURCE_GUEST_SHA=%s\\n' \"$actual\"; "
                        f"test \"$actual\" = '{xfwm_staged_sha}' && echo ALPINE_XFWM_SOURCE_RUNNING_MATCH )",
                        "XFWM_SOURCE_RUNNING_PROVENANCE", 45)
                elogind_stderr = (
                    "echo ALPINE_ELOGIND_OPENRC_STDERR; "
                    "tail -80 /var/log/naseed-elogind-stderr.log 2>/dev/null; "
                    "echo ALPINE_ELOGIND_OPENRC_STDERR_END; true")
                if not lightdm_ok or not session_ok:
                    run("rc-status -a; ps -ef | grep -E 'lightdm|Xorg|xfce' ; "
                        "ls -l /dev/tty0 /dev/tty1 /dev/tty7 /dev/dri/card0 2>&1; "
                        "echo LIGHTDM_SUPERVISOR_STDERR; "
                        "tail -100 /var/log/lightdm/naseed-openrc-stderr.log 2>/dev/null; "
                        "tail -100 /var/log/lightdm/lightdm.log "
                        "/var/log/lightdm/x-0.log /var/log/Xorg.0.log "
                        "/home/desktop/.xsession-errors 2>/dev/null; true",
                        "STOCK_XFCE_DIAG", 100, required=False)
                    if fast_desktop:
                        # Stock LightDM skips a logind seat when CanGraphical
                        # is false. Query the existing owner and real seat,
                        # then compare the DRM sysfs node with udev's on-disk
                        # record and tag index. Do not re-trigger or fake it.
                        run(
                            "call() { timeout 6 dbus-send --system --print-reply "
                            "--reply-timeout=3500 \"$@\"; }; "
                            "bus=/org/freedesktop/DBus; login=/org/freedesktop/login1; "
                            "owner() { call --dest=org.freedesktop.DBus \"$bus\" "
                            "org.freedesktop.DBus.GetNameOwner \"string:$1\" | "
                            "sed -n 's/^[[:space:]]*string \"\\(:[0-9.]*\\)\"$/\\1/p'; }; "
                            "ld=$(owner org.freedesktop.login1); "
                            "dm=$(owner org.freedesktop.DisplayManager); "
                            "printf 'ALPINE_LOGIN_BUS_OWNERS login1=%s lightdm=%s\\n' \"$ld\" \"$dm\"; "
                            "for name in \"$ld\" \"$dm\"; do "
                            "[ -z \"$name\" ] || call --dest=org.freedesktop.DBus \"$bus\" "
                            "org.freedesktop.DBus.GetConnectionUnixProcessID \"string:$name\"; "
                            "done; if [ -n \"$ld\" ]; then echo ALPINE_LOGIN_LIST_SEATS; "
                            "call --dest=\"$ld\" \"$login\" org.freedesktop.login1.Manager.ListSeats; "
                            "echo ALPINE_LOGIN_SEAT0_PROPERTIES; "
                            "call --dest=\"$ld\" \"$login/seat/seat0\" "
                            "org.freedesktop.DBus.Properties.GetAll string:org.freedesktop.login1.Seat; "
                            "fi; if [ -n \"$dm\" ]; then echo ALPINE_DISPLAY_MANAGER_SEATS; "
                            "call --dest=\"$dm\" /org/freedesktop/DisplayManager "
                            "org.freedesktop.DBus.Properties.Get "
                            "string:org.freedesktop.DisplayManager string:Seats; fi; "
                            "echo ALPINE_SEAT_DRM_UDEV; "
                            "ls -l /sys/class/drm/card0 /sys/class/drm/card0/device /sys/dev/char/226:0 "
                            "/dev/dri/card0 /sys/class/tty/tty0/active /run/udev/tags/seat "
                            "/run/udev/tags/master-of-seat /run/udev/tags/master-of-seat/c226:0; "
                            "readlink -f /sys/class/drm/card0; "
                            "grep -n master-of-seat /etc/udev/rules.d/*seat*.rules "
                            "/usr/lib/udev/rules.d/*seat*.rules /lib/udev/rules.d/*seat*.rules 2>/dev/null; "
                            "cat /sys/class/drm/card0/uevent /run/udev/data/c226:0; "
                            "timeout 6 udevadm info --query=all --name=/dev/dri/card0; "
                            "echo ALPINE_LOGIN_SEAT_DIAG_END; true",
                            "ALPINE_LOGIN_SEAT_DIAG", 65, required=False)
                        # Collect original wrapper and real session logs if the
                        # vendor session reached that stage; don't start one.
                        run(
                            "echo XFCE_DEBUG_ACCOUNT; getent passwd desktop; "
                            "echo XFCE_DEBUG_LOGIN_DAEMONS; "
                            "rc-service elogind status; rc-service polkit status; "
                            "cat /etc/pam.d/lightdm-autologin 2>/dev/null; "
                            "id desktop; ls -ld /home/desktop; ls -la /home/desktop; "
                            "echo XFCE_DEBUG_WRAPPERS; "
                            "for f in /usr/bin/lightdm-session /etc/lightdm/Xsession "
                            "/usr/bin/startxfce4; do "
                            "if test -f \"$f\"; then ls -l \"$f\"; "
                            "head -65 \"$f\"; fi; done; "
                            "echo XFCE_DEBUG_USER_LOGS; "
                            "find /home/desktop /var/log/lightdm -maxdepth 3 "
                            "-type f -name '*session*' -o -name '*error*' "
                            "2>/dev/null; "
                            "for f in /home/desktop/.xsession-errors "
                            "/home/desktop/.cache/lightdm/log/xsession-errors "
                            "/var/log/lightdm/seat0-greeter.log; do "
                            "if test -f \"$f\"; then "
                            "echo XFCE_FILE=\"$f\"; tail -160 \"$f\"; fi; "
                            "done; echo XFCE_DEBUG_END; true",
                            "FAST_XFCE_USER_SESSION_DIAG", 110, required=False)
                        run(elogind_stderr, "ALPINE_ELOGIND_STARTUP_FAILURE", 30,
                            required=False)
                    if fast_desktop:
                        # Keep the failed installed session unchanged for
                        # the live authority diagnostic below.
                        run("sh /root/naseed-xfce-diagnose.sh",
                            "FAST_REAL_XFCE_EXEC_DIAG", 140,
                            required=False)
                    raise RuntimeError("original Alpine LightDM/Xfce session did not start")
                x11_env = "su desktop -c 'export DISPLAY=:0 XAUTHORITY=/home/desktop/.Xauthority; "
                wm_check = x11_env + "timeout 18 sh /usr/local/share/naseed/x11-wm-check.sh'"
                x11_probe = x11_env + "timeout 30 python3 /usr/local/share/naseed/x11-pixel-probe.py"
                stream_rtt = (fast_desktop and
                              os.environ.get("NAS_EXPERIMENT_READY_STREAM_LATENCY") in ("0", "1") and
                              os.environ.get("NAS_DIAG_ALPINE_XFWM_WAIT") == "1")
                stream_rtt_probe = "timeout 15 python3 /usr/local/share/naseed/stream-rtt.py"
                # Sample startup without aborting the independent host
                # pixel measurement; final PASS still requires real EWMH.
                run(wm_check, "STOCK_XFCE_WM_EARLY", 45, required=False)
                guest.sendline(
                    "su desktop -c 'DISPLAY=:0 XAUTHORITY=/home/desktop/.Xauthority "
                    "thunar /home/desktop' >/root/xfce-thunar.log 2>&1 &")
                guest.expect(r"# ")
                thunar_limit = 60 if fast_desktop else 120
                run(f"for i in $(seq 1 {thunar_limit}); do pidof thunar >/dev/null "
                    "&& break; sleep 1; done; pidof thunar",
                    "STOCK_XFCE_THUNAR", 135 if fast_desktop else 260)
                serial_chars = 0
                visible = False
                if riscv_stock_xfce:
                    # Both actual 7ca boots reached Xfce. The second produced
                    # colorful KMS frames only after the old ~120s host gate.
                    # Keep sampling without changing guest config/traffic.
                    visible, colors, changed, serial_chars = riscv_observer.wait_for_frontend(
                        before, lambda: screenshot("xfce-desktop"),
                        lambda seconds: observe_serial(guest, seconds),
                        report=lambda elapsed, colors, changed: print(
                            f"ALPINE_RISCV_FRONTEND elapsed={elapsed:.1f} "
                            f"colors={colors} changed={changed}", flush=True))
                else:
                    for _ in range(45 if fast_desktop else 120):
                        serial_chars += observe_serial(guest, 2 if fast_desktop else 1)
                        after = screenshot("xfce-desktop")
                        sample = range(0, len(after), 3*37)
                        colors = len({after[i:i+3] for i in sample})
                        changed = sum(before[i:i+3] != after[i:i+3] for i in sample)
                        if colors > 80 and changed > 300:
                            visible = True
                            break
                if not visible:
                    print(f"X11_HOST_SCANOUT colors={colors} changed={changed} "
                          f"serial_chars={serial_chars}", flush=True)
                    host_scanout_samples("failed-display-gate")
                    # Observe the shared session path before the many separate
                    # X11 probes; this does not launch a new bus/activate a service.
                    if fast_desktop:
                        # Read actual thread state after the image gate has
                        # already failed. A running process or X selection
                        # is not proof that the compositor completed startup.
                        run(
                            "for name in xfwm4 Xorg; do "
                            "for pid in $(pidof $name); do "
                            "echo ALPINE_BLACK_THREADS process=$name pid=$pid; "
                            "head -48 /proc/$pid/maps; "
                            "n=0; for st in /proc/$pid/task/*/stat; do "
                            "[ -r \"$st\" ] || continue; "
                            "n=$((n+1)); [ $n -le 12 ] || break; "
                            "printf 'ALPINE_BLACK_THREAD %s ' \"$st\"; head -1 \"$st\"; "
                            "done; break; done; done; true",
                            "ALPINE_BLACK_THREAD_STATE", 40, required=False)
                        roles = ("xfwm4", "xfce4-session", "xfconfd", "Xorg",
                                 "dbus-daemon", "elogind")
                        run("python3 /root/naseed-xfce-bus-probe.py " +
                            " ".join(f'{role} "$(pidof {role})"' for role in roles),
                            "X11_XFCE_REAL_BUSES_ON_BLACK", 100, required=False)
                        run(elogind_stderr, "ALPINE_ELOGIND_ON_BLACK", 30, required=False)
                    if fast_desktop and os.environ.get("NAS_DIAG_ALPINE_XFWM_WAIT") == "1":
                        # After the verdict, on an independent authenticated
                        # client; narrow whether all Xorg RPCs are slow.
                        run(x11_probe + " --core-rtt'", "X11_CORE_RTT_ON_BLACK",
                            38, required=False)
                    run(wm_check, "STOCK_XFCE_WM_ON_BLACK", 45, required=False)
                    run(x11_env + "timeout 12 xprop -root _NET_CURRENT_DESKTOP _NET_WORKAREA "
                        "_NET_NUMBER_OF_DESKTOPS _NET_CLIENT_LIST; "
                        "LC_ALL=C timeout 12 xwininfo -root -events; "
                        "tree=$(timeout 12 xwininfo -root -tree) && "
                        "printf \"%s\\n\" \"$tree\" | head -45'",
                        "X11_WINDOWS_ON_BLACK", 75, required=False)
                    # Failure-only sample, after the last host capture. A
                    # colored drawable does not satisfy the scanout gate.
                    run(x11_probe + "'",
                        "X11_DRAWABLE_PIXELS", 70, required=False)
                    # Obtain the WM client's resource counts independently
                    # of the pixel probe. No XComposite overlay acquisition.
                    run(x11_probe + " --wm-resources'", "X11_WM_RESOURCES_ON_BLACK",
                        70, required=False)
                    if fast_desktop:
                        # Independent authenticated drawable; never a window
                        # or part of the screen/WM/clean shutdown acceptance.
                        run(x11_probe + " --offscreen'", "X11_OFFSCREEN_RENDER_ON_BLACK",
                            55, required=False)
                        run(x11_probe + " --client-pixmaps'", "X11_CLIENT_PIXMAPS_ON_BLACK",
                            55, required=False)
                    if stream_rtt:
                        run(stream_rtt_probe, "ALPINE_STREAM_RTT_ON_BLACK", 22, required=False)
                        # Observe once after existing failure diagnostics; this
                        # never changes the earlier gate or waits for recovery.
                        try:
                            late = screenshot("xfce-late-diagnostic")
                            late_samples = range(0, len(late), 3 * 37)
                            print("X11_HOST_LATE_DIAGNOSTIC "
                                  f"colors={len({late[i:i+3] for i in late_samples})} "
                                  f"changed={sum(before[i:i+3] != late[i:i+3] for i in late_samples)}",
                                  flush=True)
                        except (OSError, subprocess.SubprocessError, AssertionError) as exc:
                            print(f"X11_HOST_LATE_DIAGNOSTIC unavailable={exc}", flush=True)
                        host_scanout_samples("late-display-diagnostic")
                    if riscv_stock_xfce:
                        # Failure diagnostics may give a late paint time. Save
                        # that frame separately, never rewriting the verdict.
                        try:
                            late = screenshot("xfce-late-diagnostic")
                            lc, ld = riscv_observer.pixel_metrics(before, late)
                            print(f"ALPINE_RISCV_LATE_DIAGNOSTIC colors={lc} changed={ld}",
                                  flush=True)
                        except (OSError, subprocess.SubprocessError, AssertionError) as exc:
                            print(f"ALPINE_RISCV_LATE_DIAGNOSTIC unavailable={exc}", flush=True)
                    raise RuntimeError("stock Xfce did not produce real VirtIO-GPU host pixels")
                host_samples = host_scanout_samples("passed-display-gate")
                if host_display_ab:
                    # Do not let chrome satisfy the existing root visual test.
                    # Both diagnostics also need the mapped 800x600 client.
                    w, h, colors_window, colored_pixels = host_samples.get(
                        "FRONTEND_WINDOW", (0, 0, 0, 0))
                    if (w, h) != (800, 600) or colors_window <= 80 or colored_pixels <= 300:
                        raise RuntimeError("QEMU client itself lacks real 800x600 desktop pixels")
                    print(f"ALPINE_HOST_DISPLAY_CLIENT_PASS backend={host_display}", flush=True)
                # c73 reboot passed the primary real-pixel gate but the
                # authenticated EWMH command hit the 18s shell timeout (143).
                # Allow the same bounded actual three-Xprop check in both A/B arms.
                if riscv_defaults_ab != "off":
                    run(x11_env + "timeout 60 sh /usr/local/share/naseed/x11-wm-check.sh'",
                        "STOCK_XFCE_WINDOW_MANAGER", 110)
                else:
                    run(wm_check, "STOCK_XFCE_WINDOW_MANAGER", 45)
                if stream_rtt:
                    run(stream_rtt_probe, "ALPINE_STREAM_RTT_AFTER_PIXELS", 22, required=False)
                    # Run the same independent control after a real pixel
                    # and WM pass, without allowing it to affect the verdict.
                    run(x11_probe + " --core-rtt'", "X11_CORE_RTT_AFTER_PIXELS",
                        38, required=False)
                if fast_desktop:
                    # A visual PASS and an actual bus-owned login service
                    # are separate results. Read the daemon's existing
                    # owner after the pixel gate, without early activation.
                    run("pid=$(dbus-send --system --print-reply --reply-timeout=2500 "
                        "--dest=org.freedesktop.DBus /org/freedesktop/DBus "
                        "org.freedesktop.DBus.GetConnectionUnixProcessID "
                        "string:org.freedesktop.login1 | awk '/uint32/ {print $2}') && "
                        'test -n "$pid" && test "$(cat /proc/$pid/comm)" = elogind && '
                        "echo ALPINE_ELOGIND_REAL_LOGIN1_OWNER_PID=$pid",
                        "ALPINE_REAL_LOGIN1_OWNER", 25, required=False)
                if components_audit or riscv_stock_xfce:
                    # A managed Thunar window isn't evidence of panel or
                    # background. Assess additional mapped regions against
                    # the actual SDL client, after all original pixel gates.
                    if riscv_stock_xfce:
                        run(x11_env + "timeout 85 python3 "
                            "/usr/local/share/naseed/x11-pixel-probe.py --desktop-components "
                            "--component-tree-timeout 30'", "STOCK_XFCE_COMPONENT_REGIONS", 110)
                    else:
                        run(x11_probe + " --desktop-components'",
                            "STOCK_XFCE_COMPONENT_REGIONS", 45)
                    output.flush()
                    desktop_client = work / f"{phase}-sdl-visible-components.xwd"
                    observer = import_module("full-alpine-qmp-frame")
                    try:
                        observer.capture_sdl_window(desktop_client)
                        subprocess.run(
                            [sys.executable, "tests/full-alpine-x11-pixel-probe.py",
                             "--desktop-components-host", str(log), str(desktop_client)],
                            check=True, timeout=20)
                    except (OSError, ValueError, subprocess.SubprocessError) as exc:
                        raise RuntimeError(f"no proof of visible XFCE panel and background: {exc}") from exc
                if xfwm_compositor == "off":
                    # Keep normal WM and pixel acceptance. Additionally
                    # disqualify this control if a compositor did register.
                    run(x11_probe + " --require-uncomposited'",
                        "ALPINE_COMPOSITOR_OFF_CONTROL", 70)
                    print(f"DIAGNOSTIC PASS: {arch}/{phase} Alpine Xfce compositor-off pixels "
                          f"colors={colors} changed={changed} serial_chars={serial_chars}",
                          flush=True)
                elif xfwm_compositor == "vblank-off":
                    run(x11_probe + " --require-composited'",
                        "ALPINE_VBLANK_OFF_CONTROL", 70)
                    print(f"DIAGNOSTIC PASS: {arch}/{phase} Alpine Xfce vblank-off pixels "
                          f"colors={colors} changed={changed} serial_chars={serial_chars}",
                          flush=True)
                elif bootstrap_defaults:
                    print(f"DIAGNOSTIC PASS: {arch}/{phase} Alpine vendor defaults prefilled, "
                          f"desktop pixels colors={colors} changed={changed}", flush=True)
                else:
                    print(f"PASS: {arch}/{phase} stock Alpine Xfce desktop pixels "
                          f"colors={colors} changed={changed} serial_chars={serial_chars}", flush=True)
            else:
                # Run the stock compositor from a normal login. The installed distro
                # service owns seatd; no custom service that launches a fixed app set.
                run("mkdir -p /run/user/0 && chmod 700 /run/user/0 && "
                    "export XDG_RUNTIME_DIR=/run/user/0 XDG_SESSION_TYPE=wayland "
                    "WAYLAND_DISPLAY=wayland-0 LIBSEAT_BACKEND=seatd GDK_BACKEND=wayland "
                    "XKB_CONFIG_ROOT=/usr/share/X11/xkb NO_AT_BRIDGE=1", "SESSION_ENV")
                guest.sendline("dbus-run-session -- weston --backend=drm --renderer=gl --drm-device=card0 "
                               "--idle-time=0 --socket=wayland-0 >/root/weston.log 2>&1 &")
                guest.expect(r"# ")
                run("for i in $(seq 1 180); do test -S /run/user/0/wayland-0 && break; sleep 1; done; "
                    "test -S /run/user/0/wayland-0 && grep -qi 'GL renderer:.*virgl' /root/weston.log "
                    "&& wayland-info > /root/wayland-info.log && grep -q xdg_wm_base /root/wayland-info.log",
                    "REAL_VIRGL_SESSION", 400)
                guest.sendline("WAYLAND_DEBUG=client thunar /root/desktop >/root/thunar.log 2>&1 &")
                guest.expect(r"# ")
                run("for i in $(seq 1 120); do grep -q get_toplevel /root/thunar.log && break; sleep 1; done; "
                    "pidof thunar >/dev/null && grep -q get_toplevel /root/thunar.log", "REAL_DESKTOP_APP", 300)
                for _ in range(90):
                    time.sleep(1)
                    after = screenshot("desktop")
                    sample = range(0, len(after), 3*37)
                    colors = len({after[i:i+3] for i in sample})
                    changed = sum(before[i:i+3] != after[i:i+3] for i in sample)
                    if colors > 80 and changed > 300:
                        break
                else:
                    raise RuntimeError("original desktop did not produce real VirGL host pixels")
                print(f"PASS: {arch}/{phase} real SDL colors={colors}, changed={changed}", flush=True)
        except (RuntimeError, pexpect.TIMEOUT, pexpect.EOF) as exc:
            gui_failures.append(str(exc))
            print(f"FAIL: {arch}/{phase} real GUI: {exc}", flush=True)
            try:
                if xfce_mode:
                    run("sh /root/naseed-xfce-diagnose.sh --xauthority-only",
                        "LIVE_XAUTH_DIAGNOSTICS", 100, required=False)
                    # If the guest polling loop times out, its normal failure
                    # dump is skipped. The post-PAM Xfce clients write their
                    # errors to the user's real .xsession-errors, not the
                    # LightDM daemon or the manual Weston logs.
                    run("for f in /home/desktop/.xsession-errors "
                        "/home/desktop/.cache/lightdm/log/xsession-errors "
                        "/var/log/lightdm/naseed-openrc-stderr.log "
                        "/var/log/lightdm/lightdm.log /var/log/lightdm/x-0.log "
                        "/var/log/Xorg.0.log; do "
                        "if test -f \"$f\"; then "
                        "printf '\\nORIGINAL_XFCE_DIAG_FILE %s\\n' \"$f\"; "
                        "tail -120 \"$f\"; fi; done; true",
                        "REAL_GUI_DIAGNOSTICS", 80, required=False)
                else:
                    run("tail -90 /root/weston.log /root/thunar.log 2>/dev/null; true",
                        "REAL_GUI_DIAGNOSTICS", 40, required=False)
            except (RuntimeError, pexpect.TIMEOUT, pexpect.EOF) as diag:
                print(f"WARN: {arch}/{phase} GUI diagnostic failed: {diag}", flush=True)
        guest.sendline("poweroff")
        guest.expect(r"\[LWEXT4 GUEST\] clean upstream unmount and durable flush", timeout=300)
        guest.expect(r"\[PASS\] cmdline userspace exit 0", timeout=120)
    except Exception:
        if guest.isalive():
            try:
                guest.sendline("tail -80 /root/weston.log /root/thunar.log 2>/dev/null; rc-status -a")
                time.sleep(2)
                guest.read_nonblocking(8192, timeout=3)
            except Exception:
                pass
        raise
    finally:
        if guest.isalive():
            guest.terminate(force=True)
        guest.close()
        if qmp_dir is not None:
            qmp_dir.cleanup()
serial = log.read_text(errors="replace")
assert "[M191 ROOT] original Alpine PID1 from mounted ext4: /sbin/init" in serial
assert "[FAIL]" not in serial
virgl_copy = os.environ.get("NAS_EXPERIMENT_ALPINE_VIRGL_COPY_SCANOUT") == "1"
copy_present = "[KMS VIRGL COPY SCANOUT] real framebuffer presented" in serial
if virgl_copy != copy_present:
    raise RuntimeError("expected VirGL copy presentation does not match the actual boot log")
if gui_failures:
    raise RuntimeError(f"{arch}/{phase}: real VirGL desktop acceptance failed: "
                       + "; ".join(gui_failures))
if not (udev_ok and seatd_ok and system_dbus_ok):
    raise RuntimeError(f"{arch}/{phase}: original system services failed "
                       f"udev={udev_ok} seatd={seatd_ok} dbus={system_dbus_ok} (see guest diagnostics)")
if xfwm_staged_sha:
    lines = serial.splitlines()
    exec_record = "[EXEC] replaced process with lwext4 ELF: /usr/bin/xfwm4"
    if "ALPINE_XFWM_SOURCE_RUNNING_MATCH" not in lines:
        raise RuntimeError("running XFWM did not match the staged diagnostic executable")
    if exec_record not in lines:
        raise RuntimeError("no real kernel exec of the staged XFWM path")
    print(f"DIAGNOSTIC PASS: {arch}/{phase} rebuilt Alpine XFWM, real pixels and clean shutdown", flush=True)
elif virgl_copy:
    print(f"DIAGNOSTIC PASS: {arch}/{phase} Alpine genuine VirGL through copy scanout, clean shutdown", flush=True)
elif host_display_ab:
    print(f"DIAGNOSTIC PASS: {arch}/{phase} Alpine host frontend={host_display}, clean shutdown", flush=True)
elif bootstrap_defaults:
    print(f"DIAGNOSTIC PASS: {arch}/{phase} Alpine vendor defaults prefilled, clean shutdown", flush=True)
elif xfwm_compositor != "stock":
    print(f"DIAGNOSTIC PASS: {arch}/{phase} Alpine {xfwm_compositor}, clean shutdown", flush=True)
else:
    print(f"PASS: {arch}/{phase} full installed Alpine rootfs and clean shutdown", flush=True)
