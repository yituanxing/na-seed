#!/bin/sh
# Full original Alpine GUI on native ARM64/RV64: reuse the exact same
# Weston/OpenRC/Thunar desktop startup scripts as the x86-64 acceptance.
# Real signed Alpine packages, no custom Wayland/GTK fixture executables.
set -eu
[ "$#" -eq 1 ] || { echo "usage: native-desktop.sh <riscv64|aarch64>" >&2; exit 2; }
arch=$1
case "$arch" in riscv64|aarch64) ;; *) exit 2 ;; esac
virgl_mode=${NAS_NATIVE_VIRGL_DESKTOP:-0}
case "$virgl_mode" in 0|1) ;; *) exit 2 ;; esac
five_apps=${NAS_NATIVE_FIVE_APPS:-0}
case "$five_apps" in 0|1) ;; *) exit 2 ;; esac
[ "$five_apps" != 1 ] || [ "$virgl_mode" = 1 ] || {
    echo "five original apps require the real VirGL desktop" >&2
    exit 2
}
gl_packages=
if [ "$virgl_mode" = 1 ]; then
    gl_packages="mesa-dri-gallium mesa-egl mesa-gbm mesa-gles ristretto xfce4-terminal pcmanfm"
fi
base="build/native-boot/$arch"
root="$base/desktop-root"
test -s "$base/openrc-root/sbin/init" || test -L "$base/openrc-root/sbin/init"
sudo rm -rf "$root"
mkdir -p "$root"
sudo cp -a "$base/openrc-root/." "$root/"
docker run --rm -v "$PWD/$root:/target" alpine:3.23 sh -ec "
    cp -a /target/etc/apk/keys/. /etc/apk/keys/
    apk --arch $arch --root /target --keys-dir /etc/apk/keys --initdb --no-scripts \\
        -X https://dl-cdn.alpinelinux.org/alpine/v3.23/main \\
        -X https://dl-cdn.alpinelinux.org/alpine/v3.23/community \\
        add weston weston-backend-drm weston-shell-desktop weston-terminal \\
            libseat seatd eudev thunar mousepad dbus \\
            shared-mime-info xkeyboard-config adwaita-icon-theme font-dejavu \\
            python3 libdrm-tests $gl_packages
"
# Reuse the exact desktop supervisor/service from the x86-64 integration
# suite. Do not fork an ad-hoc native ISA launcher or substitute fake apps.
sudo python3 - "$root" "$virgl_mode" "$five_apps" <<'PY'
from pathlib import Path
import sys
source = Path("tests/alpine-root.sh").read_text()
root = Path(sys.argv[1])
virgl_mode = sys.argv[2] == "1"
five_apps = sys.argv[3] == "1"
entries = [
    ("DESKTOP_SESSION", "usr/local/sbin/naseed-desktop-session"),
    ("DESKTOP_SERVICE", "etc/init.d/naseed-desktop"),
    ("DRM_PROBE", "root/drm-probe.py"),
]
for marker, relative in entries:
    start_marker = "<<'" + marker + "'\n"
    start = source.index(start_marker) + len(start_marker)
    end = source.index("\n" + marker + "\n", start)
    dest = root / relative
    dest.parent.mkdir(parents=True, exist_ok=True)
    content = source[start:end] + "\n"
    if virgl_mode and marker == "DESKTOP_SESSION":
        # Change ONLY the service command, never signed Alpine binaries.
        assert "--renderer=pixman" in content
        content = content.replace("--renderer=pixman", "--renderer=gl")
        # Observe genuine udev + Linux DRM topology BEFORE Weston (no fake
        # files, no rootfs mutation, no manually generated device IDs).
        check = (
            "echo NASEED_GPU_SYSFS_DIAG_BEGIN; "
            "ls -la /dev/dri /sys/class/drm /sys/dev/char/226:0 "
            "/sys/devices/platform 2>&1; "
            "readlink /sys/class/drm/card0 2>&1; "
            "readlink /sys/dev/char/226:0/device/subsystem 2>&1; "
            "cat /sys/dev/char/226:0/device/uevent 2>&1; "
            "udevadm info --query=all --name=/dev/dri/card0 2>&1; "
            "python3 -c 'import os; f=os.open(\"/dev/dri/card0\",os.O_RDWR);"
            " print(\"NASEED_DRM_REAL_OPEN_PASS\",f);os.close(f)' 2>&1; "
            "echo NASEED_GPU_SYSFS_DIAG_END"
        )
        content = content.replace(
            "weston --backend=drm", "(" + check +
            ") > /var/log/naseed-desktop/gpu-sysfs-diag.log 2>&1\n"
            "weston --backend=drm", 1)

        if five_apps:
            # Five ORIGINAL signed Alpine APK applications under the SAME
            # Weston GL/VirGL/DBus session, never substituted fixtures.
            pids = 'seat_pid= weston_pid= bus_pid= thunar_pid= terminal_pid='
            assert content.count(pids) == 1
            content = content.replace(
                pids, pids + ' pcmanfm_pid= mousepad_pid= xfce_pid= ristretto_pid=')
            loop = ('for pid in "$terminal_pid" "$thunar_pid" '
                    '"$weston_pid" "$bus_pid" "$seat_pid"; do')
            assert content.count(loop) == 2
            content = content.replace(
                loop, 'for pid in "$ristretto_pid" "$xfce_pid" '
                '"$mousepad_pid" "$pcmanfm_pid" "$terminal_pid" '
                '"$thunar_pid" "$weston_pid" "$bus_pid" "$seat_pid"; do')
            point = ("thunar_pid=$!\n"
                     "echo 'DESKTOP_SESSION_APPS_STARTED=1'")
            assert content.count(point) == 1
            original_apps = (
                'thunar_pid=$!\n'
                'sleep 2\n'
                'WAYLAND_DEBUG=client pcmanfm /root/desktop '
                '>/var/log/naseed-desktop/pcmanfm.log 2>&1 &\n'
                'pcmanfm_pid=$!\n'
                'sleep 2\n'
                'WAYLAND_DEBUG=client mousepad '
                '/root/desktop/documents/note.txt '
                '>/var/log/naseed-desktop/mousepad.log 2>&1 &\n'
                'mousepad_pid=$!\n'
                'sleep 2\n'
                'WAYLAND_DEBUG=client xfce4-terminal --disable-server '
                '--execute /bin/sh -i '
                '>/var/log/naseed-desktop/xfce4-terminal.log 2>&1 &\n'
                'xfce_pid=$!\n'
                'sleep 2\n'
                'WAYLAND_DEBUG=client ristretto /root/desktop/verification.png '
                '>/var/log/naseed-desktop/ristretto.log 2>&1 &\n'
                'ristretto_pid=$!\n'
                "echo 'DESKTOP_SESSION_APPS_STARTED=1'")
            content = content.replace(point, original_apps)
    dest.write_text(content)
    dest.chmod(0o755)
PY
sudo mkdir -p "$root/etc/runlevels/default" "$root/root/desktop/documents"
sudo ln -s /etc/init.d/naseed-desktop "$root/etc/runlevels/default/naseed-desktop"
printf 'original native text\n' |
    sudo tee "$root/root/desktop/documents/note.txt" >/dev/null
sudo mkdir -p "$root/root/.config"
printf '[Default Applications]\ntext/plain=org.xfce.mousepad.desktop;\n' |
    sudo tee "$root/root/.config/mimeapps.list" >/dev/null
# Test image DATA for original unmodified Ristretto/GdkPixbuf.
# No self-written GUI executable is installed into Alpine.
if [ "$five_apps" = 1 ]; then
    sudo python3 - "$root/root/desktop/verification.png" <<'PYPNG'
from pathlib import Path
import struct, sys, zlib
width, height = 96, 96
pixels = b"".join(
    b"\0" + b"".join(
        bytes(((3*x+2*y)&255, (2*y+40)&255, (x+2*y)&255, 255))
        for x in range(width))
    for y in range(height)
)
def chunk(tag, data):
    return (struct.pack(">I", len(data)) + tag + data +
            struct.pack(">I", zlib.crc32(tag+data)&0xffffffff))
png = (bytes([137,80,78,71,13,10,26,10]) +
       chunk(b"IHDR", struct.pack(">IIBBBBB", width,height,8,6,0,0,0)) +
       chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b""))
Path(sys.argv[1]).write_bytes(png)
assert len(png) > 1200
PYPNG
fi

# Test-only read-only observer. Every GUI executable is still an unmodified
# Alpine APK; a short serial command invokes this script from the real ext4.
if [ "$five_apps" = 1 ]; then
    sudo python3 - "$root/root/naseed-fiveapps-gate.sh" <<'PYGATE'
from pathlib import Path
import sys
gate = """#!/bin/sh
set -eu
check_ready() {
    test -S /run/user/0/wayland-0 || return 1
    grep -qi 'GL renderer:.*virgl' /var/log/naseed-desktop/weston.log ||
        return 1
    for app in thunar pcmanfm mousepad xfce4-terminal ristretto; do
        pidof "$app" >/dev/null 2>&1 || return 1
        grep -q get_toplevel "/var/log/naseed-desktop/$app.log" 2>/dev/null ||
            return 1
    done
}
n=0
while [ "$n" -lt 200 ]; do
    if check_ready; then
        echo NASEED_NATIVE_FIVE_APPS_READY
        echo NASEED_NATIVE_DESKTOP_SESSION_READY
        exit 0
    fi
    n=$((n+1))
    sleep 1
done
for app in thunar pcmanfm mousepad xfce4-terminal ristretto; do
    if pidof "$app" >/dev/null 2>&1; then
        echo "FIVEAPP_DIAG_${app}_PID=1"
    else
        echo "FIVEAPP_DIAG_${app}_PID=0"
    fi
    if grep -q get_toplevel "/var/log/naseed-desktop/$app.log" 2>/dev/null; then
        echo "FIVEAPP_DIAG_${app}_TOPLEVEL=1"
    else
        echo "FIVEAPP_DIAG_${app}_TOPLEVEL=0"
    fi
done
tail -12 /var/log/naseed-desktop/*.log 2>&1 || :
echo NASEED_NATIVE_DESKTOP_SESSION_FAILED
exit 1
"""
p = Path(sys.argv[1])
p.write_text(gate)
p.chmod(0o755)
PYGATE
fi

# XML/GSettings caches are architecture-neutral and must be regenerated
# after --no-scripts APK staging. Use actual Alpine host tools, not a guest
# syscall escape hatch.
docker run --rm -v "$PWD/$root:/target" alpine:3.23 sh -ec '
    apk add --no-cache glib gtk+3.0 shared-mime-info >/dev/null
    glib-compile-schemas /target/usr/share/glib-2.0/schemas
    update-mime-database /target/usr/share/mime
'
disk="$base/desktop.ext4"
truncate -s 1536M "$disk"
sudo mkfs.ext4 -q -F -t ext4 -b 4096 -O '^metadata_csum,^64bit' -d "$root" "$disk"
e2fsck -fn "$disk"
cp "$base/efi.img" "$base/desktop-efi.img"
mcopy -o -i "$base/desktop-efi.img" \
    "build/port-$arch/full/kernel.elf" ::/boot/kernel
mcopy -i "$base/desktop-efi.img" "$base/alpine.cpio" ::/boot/alpine.cpio
printf 'timeout: 0\n/NaSeed\n    protocol: limine\n    path: boot():/boot/kernel\n    cmdline: naseed.realtime=%s naseed.argv=/sbin/init\n    module_path: boot():/boot/alpine.cpio\n    dtb_path: boot():/boot/qemu-virt.dtb\n' "$(date -u +%s)" > "$base/desktop-limine.conf"
mcopy -o -i "$base/desktop-efi.img" "$base/desktop-limine.conf" \
    "::/boot/limine/limine.conf"
if [ "$virgl_mode" = 1 ]; then
    # Same REAL Alpine/OpenRC/Weston/Thunar; only compositor renderer and
    # QEMU GPU switch to VirGL. Host XWD is required (QMP lacks GL Surface).
    phase=
    if [ "${NAS_NATIVE_COLD_REBOOT:-0}" = 1 ]; then
        test "$five_apps" = 1
        phase=edit
    fi
    NAS_NATIVE_ROUNDTRIP_PHASE="$phase" \
    NAS_NATIVE_VIRGL_DESKTOP=1 NAS_NATIVE_FIVE_APPS="$five_apps" \
      LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
      xvfb-run -a -s "-screen 0 1280x800x24 +extension GLX" \
      python3 tests/native-boot.py "$arch" "$base/desktop-efi.img" \
      "$base/desktop-virgl-serial.log" desktop "$disk"
    e2fsck -fn "$disk"
    if [ "$phase" = edit ]; then
        # First QEMU has exited. No formatting, staging or write access to
        # the guest files between independent boot processes.
        debugfs -R 'cat /root/desktop/documents/note.txt' "$disk" > "$base/gui-note-first.txt"
        test "$(cat "$base/gui-note-first.txt")" = 'naseed gui roundtrip'
        debugfs -R 'stat /root/desktop/vtetermok' "$disk" > "$base/gui-vte-first.txt"
        grep -Fq 'Type: regular' "$base/gui-vte-first.txt"
        NAS_NATIVE_ROUNDTRIP_PHASE=reopen NAS_NATIVE_VIRGL_DESKTOP=1 NAS_NATIVE_FIVE_APPS=1 \
          LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
          xvfb-run -a -s "-screen 0 1280x800x24 +extension GLX" \
          python3 tests/native-boot.py "$arch" "$base/desktop-efi.img" \
          "$base/desktop-virgl-reopen-serial.log" desktop "$disk"
        e2fsck -fn "$disk"
        debugfs -R 'cat /root/desktop/documents/note.txt' "$disk" > "$base/gui-note-reopen.txt"
        test "$(cat "$base/gui-note-reopen.txt")" = 'naseed gui roundtrip'
        debugfs -R 'stat /root/desktop/vtetermok' "$disk" > "$base/gui-vte-reopen.txt"
        grep -Fq 'Type: regular' "$base/gui-vte-reopen.txt"
        echo "PASS: $arch two independent VirGL GUI boots and persisted VTE/Mousepad effects"
    fi
    if [ "$five_apps" = 1 ]; then
        echo "PASS: $arch five original Alpine apps under shared Weston VirGL GL with real host pixels and clean ext4"
    else
        echo "PASS: $arch original Alpine OpenRC -> Weston VirGL GL -> Thunar, real SDL pixels and durable ext4"
    fi
    exit 0
fi
python3 tests/native-boot.py "$arch" "$base/desktop-efi.img" \
    "$base/desktop-serial.log" desktop "$disk"
e2fsck -fn "$disk"
echo "PASS: $arch original Alpine OpenRC -> Weston DRM -> Thunar GTK compositor and clean poweroff"
# Isolate original X11 packages in a DIFFERENT authentic Alpine image.
# CPU-emulated ARM64/RV64 startup of the large Xorg font/module set must not
# affect the already-proven Weston's startup and physical Thunar GUI tests.
sh tests/native-xorg.sh "$arch"
# Original GUI, no test-side file mutation: x86-like physical QMP input
# drives the actual guest's native MMIO VirtIO keyboard and mouse.
python3 tests/native-gui-roundtrip.py "$arch" edit
e2fsck -fn "$disk"
debugfs -R 'cat /root/desktop/documents/note.txt' "$disk" > "$base/gui-note.txt"
test "$(cat "$base/gui-note.txt")" = 'naseed gui roundtrip'
echo "PASS: $arch GUI Mousepad edited the actual ext4 disk; offline content confirmed"
# The second QEMU process/boot must independently navigate Thunar and reopen
# the saved file. No in-guest CLI performs the editing or opening.
python3 tests/native-gui-roundtrip.py "$arch" reopen
e2fsck -fn "$disk"
debugfs -R 'cat /root/desktop/documents/note.txt' "$disk" > "$base/gui-note.txt"
test "$(cat "$base/gui-note.txt")" = 'naseed gui roundtrip'
echo "PASS: $arch GUI persisted across independent QEMU boot; offline ext4 consistent"
# The same upstream Thunar input/clipboard/rename/delete semantics already
# passed on x86-64 Round 9. The actual MMIO QMP pointer calibration remains
# native, while the navigation/observation helpers are byte-equivalent.
python3 tests/native-gui-roundtrip.py "$arch" fileops
e2fsck -fn "$disk"
debugfs -R 'cat /root/desktop/archived.txt' "$disk" > "$base/gui-archive.txt"
test "$(cat "$base/gui-archive.txt")" = 'naseed gui roundtrip'
echo "PASS: $arch original Thunar multi-window copy rename permanent-delete; offline ext4 archive"
python3 tests/native-gui-roundtrip.py "$arch" fileops-reopen
e2fsck -fn "$disk"
debugfs -R 'cat /root/desktop/archived.txt' "$disk" > "$base/gui-archive.txt"
test "$(cat "$base/gui-archive.txt")" = 'naseed gui roundtrip'
echo "PASS: $arch Round 9 GUI reopened archive, deleted copy still absent after reboot"
# Deeper architecture-neutral graphics parity. Weston releases the real
# DRM master via OpenRC; upstream libdrm/GEM and modetest independently
# verify real KMS modeset and PageFlip completion on this native ISA.
python3 tests/native-drm.py "$arch"
e2fsck -fn "$disk"
echo "PASS: $arch upstream libdrm/GEM and KMS PageFlip verified after GUI roundtrip"
