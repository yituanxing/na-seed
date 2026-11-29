#!/bin/sh
# Real x86_64 NaSeed kernel + unmodified Alpine libdrm userspace + real
# QEMU virtio-gpu-gl-pci. No fake render ioctl, no synthetic host data.
set -eu
[ "$#" -eq 0 ] || { echo "usage: sh tests/tgos-render-alpine.sh" >&2; exit 2; }

mesa_mode="${TGOS_MESA_PROBE:-0}"
weston_mode="${TGOS_WESTON_PROBE:-0}"
desktop_apps_mode="${TGOS_WESTON_2D_APP_REPLAY:-0}"
reopen_mode="${TGOS_WESTON_EXT4_REOPEN:-0}"
[ "$reopen_mode" = "0" ] || [ "$reopen_mode" = "1" ] || exit 2
[ "$reopen_mode" = "0" ] || [ "$desktop_apps_mode" = "1" ] || {
    echo "FAIL: ext4 reboot requires original 3D application replay" >&2
    exit 2
}
[ "$desktop_apps_mode" = "0" ] || [ "$desktop_apps_mode" = "1" ] || exit 2
[ "$desktop_apps_mode" = "0" ] || [ "$weston_mode" = "1" ] || {
    echo "FAIL: original 2D app replay requires Weston GL profile" >&2
    exit 2
}
gpu_kms_mode="${TGOS_GPU_KMS_PROBE:-0}"
[ "$gpu_kms_mode" = "0" ] || [ "$gpu_kms_mode" = "1" ] || exit 2
[ "$mesa_mode" = "0" ] || [ "$mesa_mode" = "1" ] || exit 2
[ "$weston_mode" = "0" ] || [ "$weston_mode" = "1" ] || exit 2
[ "$((mesa_mode + weston_mode + gpu_kms_mode))" -le 1 ] || {
    echo "FAIL: Mesa, Weston and GPU-KMS profiles must be isolated" >&2
    exit 2
}
if [ "$gpu_kms_mode" = "1" ]; then
    work="$PWD/build/tgos-gpu-kms-alpine"
    guest_script=tgos-gpu-kms-guest.py
    extra_packages=""
    memory=2048M
    timeout_seconds=100
elif [ "$weston_mode" = "1" ]; then
    work="$PWD/build/tgos-weston-alpine"
    guest_script=tgos-weston-guest.py
    extra_packages="mesa-dri-gallium mesa-egl mesa-gbm mesa-gles weston weston-backend-drm weston-shell-desktop weston-clients weston-terminal wayland-utils libseat seatd eudev xkeyboard-config font-dejavu"
    memory=3072M
    timeout_seconds=190
    if [ "$desktop_apps_mode" = "1" ]; then
        # Same exact Alpine packages tested with the old 2D Xorg/Openbox
        # and Weston/Pixman paths, now exercised in GPU VirGL compositor.
        extra_packages="$extra_packages thunar pcmanfm mousepad dbus \
            shared-mime-info adwaita-icon-theme hicolor-icon-theme \
            desktop-file-utils gdk-pixbuf gdk-pixbuf-loaders \
            ristretto xfce4-terminal"
        memory=4096M
        timeout_seconds=460
    fi
elif [ "$mesa_mode" = "1" ]; then
    work="$PWD/build/tgos-mesa-alpine"
    guest_script=tgos-mesa-guest.py
    extra_packages="mesa-dri-gallium mesa-egl mesa-gbm mesa-gles"
    memory=2048M
    timeout_seconds=45
else
    work="$PWD/build/tgos-render-alpine"
    guest_script=tgos-render-guest.py
    extra_packages=""
    memory=1024M
    timeout_seconds=190
fi
out="$work/kernel"
root="$work/rootfs"
# The original Alpine 3.23 image already passed Weston 14/VirGL/EGL and
# interactive Wayland terminal acceptance. Keep this verified kernel and
# original desktop userspace baseline rather than swapping old Mesa runtimes.
alpine_branch=3.23
version=3.23.7
archive="alpine-minirootfs-$version-x86_64.tar.gz"
url="https://dl-cdn.alpinelinux.org/alpine/v$alpine_branch/releases/x86_64/$archive"
mkdir -p "$work"
if [ "$reopen_mode" = "0" ]; then
make ARCH=x86_64 OUT="$out" NAS_ENABLE_VIRTIO_GPU=1 \
    NAS_ENABLE_LWEXT4="$desktop_apps_mode" \
    NAS_ENABLE_VIRTIO_BLK="$desktop_apps_mode" \
    NAS_ENABLE_VIRTIO_INPUT="$weston_mode" \
    NAS_EXPERIMENT_TGOS_DRM_FFI=1 NAS_EXPERIMENT_TGOS_GPU_OWNER=1 iso

curl -fLsS --retry 3 -o "$work/$archive" "$url"
curl -fLsS --retry 3 -o "$work/$archive.sha256" "$url.sha256"
(cd "$work" && sha256sum -c "$archive.sha256")
sudo rm -rf -- "$root"
sudo mkdir -p "$root"
sudo tar --numeric-owner -xzf "$work/$archive" -C "$root"
# Genuine signed Alpine Python and libdrm. The test file is only a workload;
# these shared libraries and the libc are not modified.
docker run --rm -v "$root:/target" \
    -e "MESA_EXTRA_PACKAGES=$extra_packages" \
    -e "ALPINE_PACKAGE_BRANCH=$alpine_branch" \
    "alpine:$alpine_branch" sh -ec '
    cp -a /target/etc/apk/keys/. /etc/apk/keys/
    apk --arch x86_64 --root /target --keys-dir /etc/apk/keys --initdb --no-scripts \
      -X "https://dl-cdn.alpinelinux.org/alpine/v$ALPINE_PACKAGE_BRANCH/main" \
      -X "https://dl-cdn.alpinelinux.org/alpine/v$ALPINE_PACKAGE_BRANCH/community" \
      add python3 libdrm $MESA_EXTRA_PACKAGES
'
sudo mkdir -p "$root/root" "$root/dev" "$root/proc" "$root/tmp" "$root/run"
if [ "$desktop_apps_mode" = "1" ]; then
    # Reuse the SAME original Alpine post-install cache restoration as the
    # previously accepted 2D desktop, not a special 3D/GTK compatibility shim.
    # APK --no-scripts skips the real triggers; rebuild genuine distro assets
    # before packing the immutable CPIO. Without MIME and GSettings, genuine
    # GTK applications may render a window and then abort on PNG icons.
    sudo chroot "$root" /bin/busybox sh -ec '
        glib-compile-schemas /usr/share/glib-2.0/schemas
        update-mime-database /usr/share/mime
        gdk-pixbuf-query-loaders --update-cache
        for theme in /usr/share/icons/Adwaita /usr/share/icons/hicolor; do
            [ ! -f "$theme/index.theme" ] || gtk-update-icon-cache -f -t "$theme"
        done
        update-desktop-database /usr/share/applications
        fc-cache --system-only
    '
    test -f "$root/usr/share/applications/org.xfce.mousepad.desktop" || {
        echo "FAIL: original Alpine MIME Mousepad handler missing" >&2
        exit 1
    }
    test -s "$root/usr/share/mime/mime.cache" || {
        echo "FAIL: 2D app replay missing original Alpine MIME database" >&2
        exit 1
    }
    test -s "$root/usr/share/glib-2.0/schemas/gschemas.compiled" || {
        echo "FAIL: 2D app replay missing original Alpine compiled GSettings" >&2
        exit 1
    }
    echo "TGOS_WESTON_2D_APPS_ORIGINAL_ALPINE_ASSETS_READY"
fi
sudo cp "tests/$guest_script" "$root/root/$guest_script"
test -x "$root/usr/bin/python3"
test -e "$root/usr/lib/libdrm.so.2"
test -e "$root/lib/ld-musl-x86_64.so.1"
if [ "$desktop_apps_mode" = "1" ]; then
    sudo cp tests/tgos-weston-2d-apps.py "$root/root/tgos_weston_2d_apps.py"
fi
(cd "$root" && sudo find . -print | LC_ALL=C sort |
    sudo cpio -o -H newc --quiet --owner=0:0) > "$work/rootfs.cpio"
test -s "$work/rootfs.cpio"

cp "$work/rootfs.cpio" "$out/iso/boot/rootfs.cpio"
cat > "$out/iso/boot/limine/limine.conf" <<LIMINE
timeout: 0
/NaSeed
    protocol: limine
    path: boot():/boot/kernel
    cmdline: naseed.argv=/usr/bin/python3 /root/$guest_script
    module_path: boot():/boot/rootfs.cpio
LIMINE
xorriso -as mkisofs -R -r -J \
    --efi-boot boot/limine/limine-uefi-cd.bin \
    --efi-boot-part --efi-boot-image \
    -o "$work/tgos-render-alpine.iso" "$out/iso"
if [ "$desktop_apps_mode" = "1" ]; then
    # Reuse the real lwext4 /mnt mount and VirtIO-Blk implementation that
    # passed original Alpine ext4 tests. The host may seed INITIAL data but
    # must never edit the files later modified via real GUI input.
    disk_root="$work/persistent-desktop-root"
    sudo rm -rf -- "$disk_root"
    mkdir -p "$disk_root/desktop/documents"
    printf '%s\n' 'naseed-original-alpine-virgl-ext4' > "$disk_root/desktop-persistence.marker"
    printf 'NaSeed real 2D-to-3D application parity\nOriginal Alpine Thunar / PCManFM / Mousepad / D-Bus\n' \
        > "$disk_root/desktop/documents/note.txt"
    sudo chown -R 0:0 "$disk_root"
    disk="$work/desktop-persistent.ext4"
    truncate -s 256M "$disk"
    sudo mkfs.ext4 -q -F -t ext4 -b 4096 \
        -O '^metadata_csum,^64bit' -d "$disk_root" "$disk"
    e2fsck -fn "$disk"
    echo "TGOS_WESTON_EXT4_INITIAL_IMAGE_CREATED"
fi
else
    # Second invocation is a NEW QEMU process using the previous image
    # and the same ISO; never run apk/mkfs, reset guest files or change
    # disk bytes on the host between two genuine boots.
    test -s "$work/tgos-render-alpine.iso"
    test -s "$work/desktop-persistent.ext4"
    test -s "$work/serial-first.log"
    echo "TGOS_WESTON_EXT4_SECOND_BOOT_USING_ORIGINAL_IMAGE"
fi

ovmf=""
for path in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
    if [ -f "$path" ]; then ovmf="$path"; break; fi
done
test -n "$ovmf"
# The QEMU GL device has no legacy HMP screenshot Surface. The actual
# SDL OpenGL presentation is visible instead in the HOST Xvfb window.
# The Weston job wraps the entire test with xvfb-run so this watcher
# captures the SAME X11 display as QEMU, not a separate blank server.
monitor_opt=none
desktop_snapshot_pid=""
# Each boot must produce fresh evidence, never reuse the first screenshot
# or stale monitor socket to satisfy an independent-boot assertion.
rm -f "$work/weston-desktop.ppm" "$work/weston-desktop.xwd" \
      "$work/qmp-input.log" "$work/desktop-qmp.sock" \
      "$work/desktop-monitor.sock" "$work/weston-monitor.log" \
      "$work/qmp-reopen-visible.xwd" \
      "$work/qmp-terminal-before.xwd" "$work/qmp-terminal-after.xwd"
if [ "$weston_mode" = "1" ]; then
    test -n "${DISPLAY:-}" || {
        echo "FAIL: Weston host screenshot requires DISPLAY from outer Xvfb" >&2
        exit 1
    }
    monitor_opt="unix:$work/desktop-monitor.sock,server,nowait"
    xwd -root -silent -display "$DISPLAY" -out "$work/desktop-before.xwd"
    convert "$work/desktop-before.xwd" -depth 8 -define ppm:format=raw \
        "ppm:$work/desktop-before.ppm"
    (
        counter=0
        qmp_editor_sent=0
        qmp_folder_sent=0
        qmp_terminal_sent=0
        qmp_reopen_sent=0
        reopen_snapshot_taken=0
        while [ "$counter" -lt 8000 ]; do
            # Only actual guest process failure causes early HMP quit;
            # never treat a QEMU monitor 'quit' as a passing guest exit.
            if [ -S "$work/desktop-monitor.sock" ] &&
               [ -f "$work/serial.log" ] &&
               grep -Fq "[FAIL] M1 userspace exited nonzero" "$work/serial.log"; then
                (printf 'quit\\n'; sleep 0.2) |
                    timeout 5 socat - "UNIX-CONNECT:$work/desktop-monitor.sock" \
                    >> "$work/weston-monitor.log" 2>&1 || :
                exit 1
            fi
            if [ "$desktop_apps_mode" = "1" ] && [ -f "$work/serial.log" ]; then
                if [ "$reopen_mode" = "1" ]; then
                    if [ "$qmp_reopen_sent" = "0" ] &&
                       grep -Fq "TGOS_WESTON_EXT4_QMP_REOPEN_READY" "$work/serial.log"; then
                        python3 tests/tgos-weston-qmp-input.py "$work/desktop-qmp.sock" reopen \
                            >> "$work/qmp-input.log" 2>&1 || {
                            cat "$work/qmp-input.log" >&2
                            exit 1
                        }
                        qmp_reopen_sent=1
                    fi
                    if [ "$qmp_reopen_sent" = "1" ] &&
                       [ "$reopen_snapshot_taken" = "0" ] &&
                       grep -Fq "TGOS_WESTON_EXT4_REOPEN_WINDOW_VISIBLE_PASS" "$work/serial.log"; then
                        xwd -root -silent -display "$DISPLAY" \
                            -out "$work/qmp-reopen-visible.xwd" || exit 1
                        reopen_snapshot_taken=1
                        echo "TGOS_WESTON_EXT4_HOST_REOPEN_SCREEN_CAPTURED" \
                            >> "$work/qmp-input.log"
                    fi
                else
                if [ "$qmp_editor_sent" = "0" ] &&
                   grep -Fq "TGOS_WESTON_2D_APPS_QMP_EDITOR_READY" "$work/serial.log"; then
                    # Preserve REAL host Xvfb/QEMU SDL pixels even on failure.
                    # The guest staging FB alone cannot diagnose visible focus.
                    xwd -root -silent -display "$DISPLAY" \
                        -out "$work/qmp-editor-before.xwd" || :
                    python3 tests/tgos-weston-qmp-input.py "$work/desktop-qmp.sock" editor \
                        >> "$work/qmp-input.log" 2>&1 || {
                        cat "$work/qmp-input.log" >&2
                        exit 1
                    }
                    xwd -root -silent -display "$DISPLAY" \
                        -out "$work/qmp-editor-after.xwd" || :
                    qmp_editor_sent=1
                fi
                if [ "$qmp_editor_sent" = "1" ] && [ "$qmp_folder_sent" = "0" ] &&
                   grep -Fq "TGOS_WESTON_2D_APPS_QMP_FILEOPS_READY" "$work/serial.log"; then
                    python3 tests/tgos-weston-qmp-input.py "$work/desktop-qmp.sock" fileops \
                        >> "$work/qmp-input.log" 2>&1 || {
                        cat "$work/qmp-input.log" >&2
                        exit 1
                    }
                    qmp_folder_sent=1
                fi
                if [ "$qmp_folder_sent" = "1" ] && [ "$qmp_terminal_sent" = "0" ] &&
                   grep -Fq "TGOS_WESTON_MORE_APPS_VTE_QMP_INPUT_READY" "$work/serial.log"; then
                    xwd -root -silent -display "$DISPLAY" \
                        -out "$work/qmp-terminal-before.xwd" || :
                    python3 tests/tgos-weston-qmp-input.py "$work/desktop-qmp.sock" terminal \
                        >> "$work/qmp-input.log" 2>&1 || {
                        cat "$work/qmp-input.log" >&2
                        exit 1
                    }
                    xwd -root -silent -display "$DISPLAY" \
                        -out "$work/qmp-terminal-after.xwd" || :
                    qmp_terminal_sent=1
                fi
                fi
            fi
            if [ -f "$work/serial.log" ] &&
               grep -Fq "TGOS_WESTON_REAL_DESKTOP_APPLICATIONS_PASS" "$work/serial.log"; then
                # True X11 host display pixels from QEMU's SDL GL window.
                # Do not use guest FB shadow, HMP's nonexistent GL Surface
                # or a generated/placeholder screenshot.
                xwd -root -silent -display "$DISPLAY" \
                    -out "$work/weston-desktop.xwd" || exit 1
                convert "$work/weston-desktop.xwd" -depth 8 -define ppm:format=raw \
                    "ppm:$work/weston-desktop.ppm" || exit 1
                echo "HOST_XVFB_GENUINE_SDL_SCREEN_CAPTURED" \
                    > "$work/weston-monitor.log"
                exit 0
            fi
            counter=$((counter+1))
            sleep 0.1
        done
        exit 1
    ) &
    desktop_snapshot_pid=$!
fi

# Real interactive desktop needs keyboard/pointer hardware. The Weston
# runner supplies the Xvfb DISPLAY to BOTH screenshot watcher and QEMU.
if [ "$weston_mode" = "1" ]; then
    set -- timeout "$timeout_seconds" qemu-system-x86_64 \
           -device virtio-keyboard-pci,disable-legacy=on \
           -device virtio-mouse-pci,disable-legacy=on
else
    set -- timeout "$timeout_seconds" xvfb-run -a \
           -s "-screen 0 1280x800x24 +extension GLX" qemu-system-x86_64
fi
if [ "$desktop_apps_mode" = "1" ]; then
    set -- "$@" -qmp "unix:$work/desktop-qmp.sock,server=on,wait=off" \
        -drive "if=none,id=desktop,format=raw,file=$work/desktop-persistent.ext4" \
        -device virtio-blk-pci,drive=desktop,disable-legacy=on
fi
rc=0
LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
"$@" -M q35 -m "$memory" -cpu qemu64 \
    -display sdl,gl=on -monitor "$monitor_opt" -serial stdio \
    -no-reboot -no-shutdown -nic none \
    -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
    -drive "if=pflash,unit=0,format=raw,file=$ovmf,readonly=on" \
    -cdrom "$work/tgos-render-alpine.iso" -vga none \
    -device virtio-gpu-gl-pci,disable-legacy=on \
    > "$work/serial.log" 2>&1 || rc=$?

if [ "$weston_mode" = "1" ]; then
    # QEMU has now exited; do not leave the monitor worker running on failure.
    if [ -s "$work/weston-desktop.ppm" ]; then
        wait "$desktop_snapshot_pid" || :
    else
        kill "$desktop_snapshot_pid" 2>/dev/null || :
        wait "$desktop_snapshot_pid" || :
    fi
fi

cat "$work/serial.log"
# Debug exit 0 maps to QEMU isa-debug-exit process status 1.
[ "$rc" -eq 1 ] || {
    echo "FAIL: actual Alpine userspace did not exit 0, qemu=$rc" >&2
    exit 1
}
if [ "$gpu_kms_mode" = "1" ]; then
    for marker in \
        "TGOS_GPU_KMS_REAL_PRIME_CAP_PASS" \
        "TGOS_GPU_KMS_REAL_PRIME_EXPORT_IMPORT_PASS" \
        "TGOS_GPU_KMS_IMPORTED_HANDLE_CLOSE_LIVE_FB_PASS" \
        "TGOS_GPU_KMS_REAL_VIRGL_3D_RESOURCE_PASS" \
        "TGOS_GPU_KMS_REAL_HOST_UPLOAD_PASS" \
        "TGOS_GPU_KMS_REAL_3D_FB_BIND_PASS" \
        "TGOS_GPU_KMS_ACTIVE_BO_UNREF_GUARD_PASS" \
        "TGOS_GPU_TO_KMS_UPSTREAM_FENCED_READBACK_PIXELS_PASS" \
        "TGOS_GPU_KMS_REAL_SETCRTC_PRESENT_PASS" \
        "TGOS_GPU_KMS_RMFB_RELEASE_PASS" \
        "TGOS_GPU_KMS_GPU_RESOURCE_FINAL_CLOSE_PASS" \
        "TGOS_GPU_KMS_REAL_UPSTREAM_TRANSFER_BRIDGE_PASS" \
        "[PASS] cmdline userspace exit 0"; do
        grep -Fq "$marker" "$work/serial.log" || {
            echo "FAIL: original TGOS GPU-KMS transfer bridge missing $marker" >&2
            exit 1
        }
    done
elif [ "$weston_mode" = "1" ]; then
    test -s "$work/weston-desktop.ppm" || {
        echo "FAIL: no genuine QEMU scanout screenshot captured" >&2
        if [ -f "$work/weston-monitor.log" ]; then
            cat "$work/weston-monitor.log" >&2
        fi
        exit 1
    }
    # Compare host SDL output with the *same* Xvfb display before QEMU
    # existed. This proves that mapped QEMU graphics changed actual host
    # display pixels and rules out a uniform, fabricated or blank screenshot.
    python3 - "$work/desktop-before.ppm" "$work/weston-desktop.ppm" <<'PY'
import pathlib, sys

def decode_ppm(filename):
    raw = pathlib.Path(filename).read_bytes()
    assert raw.startswith(b"P6"), "not a raw P6 host X11 screenshot"
    pos = 2
    tokens = []
    while len(tokens) < 3:
        while raw[pos] in b" \t\r\n":
            pos += 1
        if raw[pos] == 35:
            pos = raw.index(10, pos) + 1
            continue
        end = pos
        while raw[end] not in b" \t\r\n":
            end += 1
        tokens.append(int(raw[pos:end]))
        pos = end
    assert raw[pos] in b" \t\r\n", "PPM header missing pixel delimiter"
    rgb = raw[pos+1:]
    width, height, maximum = tokens
    assert (width,height,maximum)==(1280,800,255), tokens
    assert len(rgb)==width*height*3, "incomplete actual host RGB frame"
    return rgb

blank = decode_ppm(sys.argv[1])
desktop = decode_ppm(sys.argv[2])
positions = range(0, len(desktop)-2, 3*37)
colors = {desktop[i:i+3] for i in positions}
changed = sum(blank[i:i+3]!=desktop[i:i+3] for i in positions)
assert len(colors)>=5, f"host SDL screen is flat ({len(colors)} colors)"
assert changed>=300, f"QEMU SDL did not alter host X11 output: {changed}"
print(f"TGOS_WESTON_HOST_QEMU_SCREENSHOT_PASS width=1280 height=800 "
      f"sampled_colors={len(colors)} changed_host_pixels={changed}")
PY
    # All profiles must first prove real Weston GL, actual VirGL renderer,
    # Wayland client, real input and KMS changes. The large GTK 2D replay
    # extends this already-proven baseline without relaunching the native
    # EGL/terminal/editor windows that can occlude the new GTK windows.
    for marker in \
        "TGOS_WESTON_SAME_GPU_NODES_READY" \
        "TGOS_WESTON_WAYLAND_SOCKET_PASS" \
        "TGOS_WESTON_GL_VIRGL_PASS" \
        "TGOS_WESTON_WAYLAND_PROTOCOL_PASS" \
        "TGOS_WESTON_REAL_VIRTIO_INPUT_SEAT_PASS" \
        "TGOS_WESTON_REAL_CLIENT_PASS" \
        "TGOS_WESTON_KMS_STAGING_PIXELS_PASS" \
        "TGOS_WESTON_GL_DESKTOP_BRINGUP_PASS" \
        "TGOS_WESTON_REAL_DESKTOP_APPLICATIONS_PASS" \
        "TGOS_WESTON_REAL_DESKTOP_STABLE_PASS" \
        "[PASS] cmdline userspace exit 0"; do
        grep -Fq "$marker" "$work/serial.log" || {
            echo "FAIL: true Weston GL compositor acceptance missing $marker" >&2
            exit 1
        }
    done
    if [ "$desktop_apps_mode" = "1" ]; then
        grep -Fq "[LWEXT4 PID1 QUIESCED] no live non-init user Tasks" "$work/serial.log" || {
            echo "FAIL: ordinary ext4 session skipped scheduler-owned user Task quiescence" >&2
            exit 1
        }
        grep -Fq "[LWEXT4 GUEST] clean upstream unmount and durable flush" "$work/serial.log" || {
            echo "FAIL: original ext4 guest shutdown was not clean" >&2
            exit 1
        }
        grep -Fq "TGOS_WESTON_EXT4_PHYSICAL_DISK_PASS" "$work/serial.log" || {
            echo "FAIL: GUI did not use the physical ext4 disk" >&2
            exit 1
        }
        if [ "$reopen_mode" = "1" ]; then
            for marker in \
                "TGOS_WESTON_EXT4_PHYSICAL_DISK_PASS phase=reopen" \
                "TGOS_WESTON_EXT4_REOPEN_THUNAR_PASS" \
                "TGOS_WESTON_EXT4_REOPEN_WINDOW_VISIBLE_PASS" \
                "TGOS_WESTON_EXT4_GUI_SHUTDOWN_DEFERRED_TO_KERNEL_PASS" \
                "TGOS_WESTON_EXT4_GUI_REOPEN_PASS" \
                "TGOS_WESTON_EXT4_REOPEN_VTE_COMMAND_PERSISTED_PASS"; do
                grep -Fq "$marker" "$work/serial.log" || {
                    echo "FAIL: reopened Alpine ext4 desktop missing $marker" >&2
                    exit 1
                }
            done
            grep -Fq "TGOS_WESTON_EXT4_HOST_REOPEN_SENT" "$work/qmp-input.log" || {
                echo "FAIL: host did not physically send reopening key events" >&2
                exit 1
            }
            test -s "$work/qmp-reopen-visible.xwd" || {
                echo "FAIL: no host SDL screenshot of reopened original Mousepad" >&2
                exit 1
            }
        else
        for marker in \
            "TGOS_WESTON_EXT4_PHYSICAL_DISK_PASS phase=edit" \
            "TGOS_WESTON_EXT4_FIRST_BOOT_FILEOPS_PASS" \
            "TGOS_WESTON_2D_APPS_REAL_GDK_PIXBUF_PNG_PASS" \
            "TGOS_WESTON_2D_APPS_DBUS_SESSION_PASS" \
            "TGOS_WESTON_2D_APPS_GTK_THUNAR_PASS" \
            "TGOS_WESTON_2D_APPS_GTK_PCMANFM_PASS" \
            "TGOS_WESTON_2D_APPS_GTK_MOUSEPAD_PASS" \
            "TGOS_WESTON_MORE_APPS_POSIX_PTY_SHELL_PASS" \
            "TGOS_WESTON_MORE_APPS_CTTY_EXEC_SHELL_PASS" \
            "TGOS_WESTON_MORE_APPS_REAL_TIOCPKT_PASS" \
            "TGOS_WESTON_MORE_APPS_REAL_VTE_PTY_CHILD_READY" \
            "TGOS_WESTON_MORE_APPS_REAL_XFCE4_VTE_SHELL_INPUT_PASS" \
            "TGOS_WESTON_MORE_APPS_REAL_RISTRETTO_PNG_PASS" \
            "TGOS_WESTON_EXT4_REAL_VTE_COMMAND_ON_DISK_PASS" \
            "TGOS_WESTON_2D_APPS_REAL_DESKTOP_PASS" \
            "TGOS_WESTON_2D_APPS_ALL_ORIGINAL_APPS_STABLE_PASS" \
            "TGOS_WESTON_2D_APPS_QMP_EDITOR_SAVED_PASS" \
            "TGOS_WESTON_2D_APPS_QMP_FILEOPS_PASS" \
            "TGOS_WESTON_2D_APPS_ORIGINAL_THUNAR_MOUSEPAD_GUI_PASS"; do
            grep -Fq "$marker" "$work/serial.log" || {
                echo "FAIL: original 2D application under 3D VirGL missing $marker" >&2
                exit 1
            }
        done
        fi
        # Offline host oracle: never mutate the volume while it is mounted.
        # Real GUI actions must survive journal commit and clean shutdown.
        e2fsck -fn "$work/desktop-persistent.ext4"
        debugfs -R 'cat /desktop/documents/note.txt' \
            "$work/desktop-persistent.ext4" > "$work/ext4-note.txt" 2>/dev/null
        debugfs -R 'cat /desktop/archived.txt' \
            "$work/desktop-persistent.ext4" > "$work/ext4-archive.txt" 2>/dev/null
        test "$(cat "$work/ext4-note.txt")" = 'naseed gui roundtrip'
        test "$(cat "$work/ext4-archive.txt")" = 'naseed gui roundtrip'
        # Read-only host oracle: the ORIGINAL guest VTE shell (not Python)
        # created this metadata through the physical QMP keyboard. Require
        # a regular ext4 file after BOTH clean boots, not just an in-guest mark.
        debugfs -R 'stat /desktop/vtetermok' \
            "$work/desktop-persistent.ext4" > "$work/ext4-vte-command.txt" 2>&1
        grep -Fq 'Type: regular' "$work/ext4-vte-command.txt"
        echo "TGOS_WESTON_EXT4_OFFLINE_VTE_COMMAND_PASS"
        echo "TGOS_WESTON_EXT4_OFFLINE_CONTENT_PASS phase=$( [ "$reopen_mode" = 1 ] && echo reopen || echo edit )"
    else
        # Unchanged strict original Weston/EGL/terminal/editor acceptance.
        for marker in \
            "TGOS_WESTON_NATIVE_EGL_APP_PASS" \
            "TGOS_WESTON_REAL_TERMINAL_PASS" \
            "TGOS_WESTON_REAL_WAYLAND_EDITOR_PASS"; do
            grep -Fq "$marker" "$work/serial.log" || {
                echo "FAIL: original Weston application baseline missing $marker" >&2
                exit 1
            }
        done
    fi
elif [ "$mesa_mode" = "1" ]; then
    for marker in \
        "TGOS_MESA_GBM_RENDER_NODE_PASS" \
        "TGOS_MESA_REAL_SYSFS_PCI_PASS" \
        "TGOS_MESA_LIBDRM_DEVICE_ENUM_PASS" \
        "TGOS_MESA_EGL_INITIALIZE_PASS" \
        "TGOS_MESA_VIRGL_RENDERER_PASS" \
        "TGOS_MESA_GL_CLEAR_PIXELS_PASS" \
        "TGOS_MESA_GLES2_SHADER_VBO_PASS" \
        "TGOS_MESA_GLES2_TRIANGLE_PIXELS_PASS" \
        "TGOS_MESA_REAL_APPLICATION_PASS" \
        "[PASS] cmdline userspace exit 0"; do
        grep -Fq "$marker" "$work/serial.log" || {
            echo "FAIL: genuine Mesa EGL app missing marker $marker" >&2
            exit 1
        }
    done
else
for marker in \
    "TGOS_ALPINE_KMS_VIRGL_SAME_GPU_PCI_PASS" \
    "TGOS_ALPINE_ORIGINAL_GPU_KMS_RESOURCES_PASS" \
    "TGOS_ALPINE_ORIGINAL_GPU_2D_KMS_SCANOUT_PASS" \
    "TGOS_ALPINE_LIBDRM_RENDER_OPEN_PASS" \
    "TGOS_ALPINE_GETPARAM_INT_ABI_PASS" \
    "TGOS_ALPINE_REAL_GETCAPS_PASS" \
    "TGOS_ALPINE_GETCAPS_SHORT_BUFFER_PASS" \
    "TGOS_ALPINE_NONEMPTY_EXECBUFFER_FENCE_PASS" \
    "TGOS_ALPINE_MULTI_BO_FENCED_EXECBUFFER_PASS" \
    "TGOS_ALPINE_SIGNED_IOCTL_ABI_PASS" \
    "TGOS_ALPINE_MESA_PIPE_BUFFER_FENCE_FD_PASS" \
    "TGOS_ALPINE_REAL_RESOURCE_CREATE_INFO_EXEC_PASS" \
    "TGOS_ALPINE_REAL_BO_MMAP_PAGE_ISOLATION_PASS" \
    "TGOS_ALPINE_GPU_HOST_DMA_ROUNDTRIP_PASS" \
    "TGOS_ALPINE_GPU_TRANSFER_BOUNDS_PASS" \
    "TGOS_ALPINE_GEM_CLOSE_LIVE_VMA_PASS" \
    "TGOS_ALPINE_RESOURCE_FILE_ISOLATION_PASS" \
    "TGOS_ALPINE_GEM_CLOSE_DEVICE_RELEASE_PASS" \
    "TGOS_ALPINE_RENDER_FILE_CONTEXT_LIFETIME_PASS" \
    "TGOS_ALPINE_NONEMPTY_UNSUPPORTED_REJECT_PASS" \
    "TGOS_ALPINE_EXECBUFFER_ZERO_SIZE_REJECT_PASS" \
    "TGOS_ALPINE_RENDER_USERSPACE_PASS" \
    "[TGOS ORIGINAL GPU 3D RESOURCE FENCE PASS]" \
    "[PASS] cmdline userspace exit 0"; do
    grep -Fq "$marker" "$work/serial.log" || {
        echo "FAIL: genuine Alpine GPU test missing marker $marker" >&2
        exit 1
    }
done
fi
if grep -Fq "[FAIL]" "$work/serial.log"; then
    echo "FAIL: NaSeed kernel printed failure" >&2
    exit 1
fi
if [ "$gpu_kms_mode" = "1" ]; then
    echo "PASS: real upstream VirGL upload + fenced GPU readback reached KMS via GEM"
    echo "NOTE: no PRIME/dma-buf sharing, zero-copy or accelerated Weston claim."
elif [ "$weston_mode" = "1" ]; then
    echo "PASS: original Alpine Weston GL used VirGL and painted via the KMS staging path"
    echo "NOTE: verified host screenshot, Wayland editor, terminal and EGL; GPU staging remains non-zero-copy."
elif [ "$mesa_mode" = "1" ]; then
    echo "PASS: original Alpine Mesa/EGL/GLES2 rendered verified pixels through QEMU VirGL"
else
    echo "PASS: unmodified Alpine libdrm invoked NaSeed renderD128 and got actual QEMU capset"
    echo "Genuine Alpine mmap -> QEMU 3D texture upload -> host DMA readback verified."
fi
