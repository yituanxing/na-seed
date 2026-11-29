#!/usr/bin/env python3
"""Boot a normally installed distro root; no application-specific guest shim."""
import os
from pathlib import Path
import sys
import time
import subprocess
import pexpect

arch, work, phase = sys.argv[1:]
work = Path(work).resolve()
assert phase in ("install", "reboot")
def fw(*paths):
    return str(next(Path(p) for p in paths if Path(p).is_file()))
args = ["-m", "3072M", "-smp", "1", "-display", "sdl,gl=on",
        "-monitor", "none", "-serial", "stdio", "-no-reboot", "-no-shutdown",
        "-nic", "none"]
if arch == "x86_64":
    firmware = fw("/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_CODE.fd")
    args += ["-M", "q35", "-cpu", "qemu64", "-vga", "none",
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

        run("cat /etc/alpine-release && test -s /etc/apk/world && "
            "test -x /usr/bin/startxfce4 && apk info -e alpine-base openrc xfce4", "ROOTFS")
        if os.environ.get("NAS_ENABLE_M253_PROBE") == "1":
            run("python3 /root/naseed-dac-probe.py", "REAL_NONROOT_DAC", 120)
        # OpenRC legitimately loads built-in AF_UNIX via stock modprobe;
        # then assert actual Linux listen(0) and record boundaries, not
        # merely a socket() success stub.
        run("modprobe -q unix && test -s /lib/modules/$(uname -r)/modules.builtin",
            "UNIX_BUILTIN")
        run("python3 /root/naseed-unix-probe.py", "UNIX_REAL_ABI", 120)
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
            "test \"$(grep -l '^E:ID_INPUT_KEYBOARD=1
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
                run("tail -90 /root/weston.log /root/thunar.log 2>/dev/null; true", "REAL_GUI_DIAGNOSTICS", 40, required=False)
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
serial = log.read_text(errors="replace")
assert "[M191 ROOT] original Alpine PID1 from mounted ext4: /sbin/init" in serial
assert "[FAIL]" not in serial
if gui_failures:
    raise RuntimeError(f"{arch}/{phase}: real VirGL desktop acceptance failed: "
                       + "; ".join(gui_failures))
if not (udev_ok and seatd_ok and system_dbus_ok):
    raise RuntimeError(f"{arch}/{phase}: original system services failed "
                       f"udev={udev_ok} seatd={seatd_ok} dbus={system_dbus_ok} (see guest diagnostics)")
print(f"PASS: {arch}/{phase} full installed Alpine rootfs and clean shutdown", flush=True)
 /run/udev/data/c13:64 /run/udev/data/c13:65 | wc -l)\" -eq 1 && "
            "test \"$(grep -l '^E:ID_INPUT_MOUSE=1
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
                run("tail -90 /root/weston.log /root/thunar.log 2>/dev/null; true", "REAL_GUI_DIAGNOSTICS", 40, required=False)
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
serial = log.read_text(errors="replace")
assert "[M191 ROOT] original Alpine PID1 from mounted ext4: /sbin/init" in serial
assert "[FAIL]" not in serial
if gui_failures:
    raise RuntimeError(f"{arch}/{phase}: real VirGL desktop acceptance failed: "
                       + "; ".join(gui_failures))
if not (udev_ok and seatd_ok and system_dbus_ok):
    raise RuntimeError(f"{arch}/{phase}: original system services failed "
                       f"udev={udev_ok} seatd={seatd_ok} dbus={system_dbus_ok} (see guest diagnostics)")
print(f"PASS: {arch}/{phase} full installed Alpine rootfs and clean shutdown", flush=True)
 /run/udev/data/c13:64 /run/udev/data/c13:65 | wc -l)\" -eq 1",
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
                run("tail -90 /root/weston.log /root/thunar.log 2>/dev/null; true", "REAL_GUI_DIAGNOSTICS", 40, required=False)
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
serial = log.read_text(errors="replace")
assert "[M191 ROOT] original Alpine PID1 from mounted ext4: /sbin/init" in serial
assert "[FAIL]" not in serial
if gui_failures:
    raise RuntimeError(f"{arch}/{phase}: real VirGL desktop acceptance failed: "
                       + "; ".join(gui_failures))
if not (udev_ok and seatd_ok and system_dbus_ok):
    raise RuntimeError(f"{arch}/{phase}: original system services failed "
                       f"udev={udev_ok} seatd={seatd_ok} dbus={system_dbus_ok} (see guest diagnostics)")
print(f"PASS: {arch}/{phase} full installed Alpine rootfs and clean shutdown", flush=True)
