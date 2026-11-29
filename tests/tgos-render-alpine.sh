#!/bin/sh
# Real x86_64 NaSeed kernel + unmodified Alpine libdrm userspace + real
# QEMU virtio-gpu-gl-pci. No fake render ioctl, no synthetic host data.
set -eu
[ "$#" -eq 0 ] || { echo "usage: sh tests/tgos-render-alpine.sh" >&2; exit 2; }

mesa_mode="${TGOS_MESA_PROBE:-0}"
weston_mode="${TGOS_WESTON_PROBE:-0}"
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
    extra_packages="mesa-dri-gallium mesa-egl mesa-gbm mesa-gles weston weston-backend-drm weston-shell-desktop weston-clients weston-terminal wayland-utils libseat seatd eudev xkeyboard-config mousepad font-dejavu gdk-pixbuf gdk-pixbuf-loaders"
    memory=3072M
    timeout_seconds=160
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
# Run the real Weston/GTK desktop on Alpine 3.22's normal PNG-capable
# GdkPixbuf 2.42.12 and Weston 14, rather than Alpine 3.23's GdkPixbuf 2.44
# that delegates PNG decoding to sandboxed Glycin processes. This keeps
# the GPU/Mesa/KMS kernel acceptance independent of new sandbox/namespace
# kernel features. All other GPU profiles retain their pinned Alpine 3.23.
if [ "$weston_mode" = "1" ]; then
    alpine_branch=3.22
    version=3.22.2
else
    alpine_branch=3.23
    version=3.23.7
fi
archive="alpine-minirootfs-$version-x86_64.tar.gz"
url="https://dl-cdn.alpinelinux.org/alpine/v$alpine_branch/releases/x86_64/$archive"
mkdir -p "$work"
make ARCH=x86_64 OUT="$out" NAS_ENABLE_VIRTIO_GPU=1 \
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
# APK --no-scripts intentionally skips post-install triggers. GTK's genuine
# PNG/image module loader and GSettings databases MUST be generated for the
# target Alpine rootfs. Build them with the ORIGINAL target binaries before
# packing the immutable CPIO. This is distro packaging, not a fake GTK shim.
if [ "$weston_mode" = "1" ]; then
    # GdkPixbuf 2.42 uses GIO MIME sniffing on Alpine. The --no-scripts
    # rootfs installation omitted shared-mime-info's update-mime-database
    # trigger, so even the BUILTIN libpng decoder could not be selected.
    # Reconstruct the original distro MIME cache before testing PNG.
    test -s "$root/usr/share/mime/packages/freedesktop.org.xml" || {
        echo "FAIL: actual Alpine shared-mime-info XML not installed" >&2
        exit 1
    }
    sudo chroot "$root" /usr/bin/update-mime-database /usr/share/mime
    test -s "$root/usr/share/mime/mime.cache" || {
        echo "FAIL: original Alpine GIO MIME database absent" >&2
        exit 1
    }
    sudo chroot "$root" /usr/bin/gdk-pixbuf-query-loaders --update-cache
    sudo chroot "$root" /usr/bin/glib-compile-schemas /usr/share/glib-2.0/schemas
    pixbuf_cache="$root/usr/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache"
    test -s "$pixbuf_cache" || {
        echo "FAIL: original Alpine GDK-Pixbuf loader cache was not generated" >&2
        exit 1
    }
    # GdkPixbuf 2.42 on Alpine can compile the PNG decoder directly into
    # libgdk_pixbuf (via libpng), so a PNG entry in loaders.cache is *not*
    # required. Test real image decoding with the ORIGINAL Alpine utility,
    # not an invalid cache-text grep or a fake GTK shim. The generated PNG
    # exists only for an image-decoder smoke test and is excluded from CPIO.
    sudo python3 - "$root/tmp/pixbuf-probe.png" <<'PY_PNG'
import pathlib, struct, sys, zlib
def chunk(kind, payload):
    return (struct.pack(">I", len(payload)) + kind + payload +
            struct.pack(">I", zlib.crc32(kind + payload) & 0xffffffff))
scanline = bytes([0, 240, 64, 32, 255])
png = (bytes([137, 80, 78, 71, 13, 10, 26, 10]) +
       chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0)) +
       chunk(b"IDAT", zlib.compress(scanline)) +
       chunk(b"IEND", b""))
pathlib.Path(sys.argv[1]).write_bytes(png)
PY_PNG
    sudo chroot "$root" /usr/bin/gdk-pixbuf-thumbnailer -s 16 \
        /tmp/pixbuf-probe.png /tmp/pixbuf-probe-decoded.png
    test -s "$root/tmp/pixbuf-probe-decoded.png" || {
        echo "FAIL: original Alpine GdkPixbuf could not decode PNG" >&2
        exit 1
    }
    sudo rm -f "$root/tmp/pixbuf-probe.png" "$root/tmp/pixbuf-probe-decoded.png"
    echo "TGOS_WESTON_ORIGINAL_ALPINE_PNG_DECODER_PASS"
    test -s "$root/usr/share/glib-2.0/schemas/gschemas.compiled" || {
        echo "FAIL: original Alpine GSettings compiled schemas missing" >&2
        exit 1
    }
    # Modules and cache are real Alpine package artifacts: no static PNG
    # or custom replacement for GTK's normal GdkPixbuf decode pipeline.
    echo "TGOS_WESTON_ALPINE_GTK_ASSET_CACHE_READY"
fi
sudo mkdir -p "$root/root" "$root/dev" "$root/proc" "$root/tmp" "$root/run"
sudo cp "tests/$guest_script" "$root/root/$guest_script"
test -x "$root/usr/bin/python3"
test -e "$root/usr/lib/libdrm.so.2"
test -e "$root/lib/ld-musl-x86_64.so.1"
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

ovmf=""
for path in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
    if [ -f "$path" ]; then ovmf="$path"; break; fi
done
test -n "$ovmf"
# Full desktop proof must come from the *HOST QEMU scanout*, not only
# the guest's /dev/fb0 shadow. Capture a live screendump while original GTK
# Mousepad is still on screen. No guest screenshot faking or baked-in image.
monitor_opt=none
desktop_snapshot_pid=""
if [ "$weston_mode" = "1" ]; then
    monitor_opt="unix:$work/desktop-monitor.sock,server,nowait"
    (
        counter=0
        while [ "$counter" -lt 1400 ]; do
            # A guest application failure is a failed desktop test, not a
            # reason to burn the entire QEMU timeout. Exit only AFTER the
            # kernel records userspace nonzero status in the real serial log.
            # HMP quit cannot turn failure into a PASS (QEMU exits != 1).
            if [ -S "$work/desktop-monitor.sock" ] &&
               [ -f "$work/serial.log" ] &&
               grep -Fq "[FAIL] M1 userspace exited nonzero" "$work/serial.log"; then
                (printf 'quit\n'; sleep 0.2) |
                    timeout 5 socat - "UNIX-CONNECT:$work/desktop-monitor.sock" \
                    >> "$work/weston-monitor.log" 2>&1 || :
                exit 1
            fi
            if [ -S "$work/desktop-monitor.sock" ] &&
               [ -f "$work/serial.log" ] &&
               grep -Fq "TGOS_WESTON_REAL_DESKTOP_APPLICATIONS_PASS" "$work/serial.log"; then
                (printf 'screendump %s\n' "$work/weston-desktop.ppm"; sleep 0.3) |
                    timeout 5 socat - "UNIX-CONNECT:$work/desktop-monitor.sock" \
                    > "$work/weston-monitor.log" 2>&1 || :
                exit 0
            fi
            counter=$((counter+1))
            sleep 0.1
        done
        exit 1
    ) &
    desktop_snapshot_pid=$!
fi

# Real interactive desktop needs actual keyboard and pointer hardware.
# Preserve original 2D/Mesa tests unchanged: only Weston boots virtio-input.
if [ "$weston_mode" = "1" ]; then
    set -- -device virtio-keyboard-pci,disable-legacy=on \
           -device virtio-mouse-pci,disable-legacy=on
else
    set --
fi
rc=0
LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
timeout "${timeout_seconds}s" xvfb-run -a -s "-screen 0 1280x800x24 +extension GLX" \
    qemu-system-x86_64 -M q35 -m "$memory" -cpu qemu64 \
    -display sdl,gl=on -monitor "$monitor_opt" -serial stdio -no-reboot -no-shutdown -nic none \
    -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
    -drive "if=pflash,unit=0,format=raw,file=$ovmf,readonly=on" \
    -cdrom "$work/tgos-render-alpine.iso" -vga none \
    -device virtio-gpu-gl-pci,disable-legacy=on "$@" \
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
    # Parse untouched P6 screenshot with only Python stdlib; require real
    # 800x600 RGB data and a varied desktop picture (not a blank scanout).
    python3 - "$work/weston-desktop.ppm" <<'PY'
import pathlib, sys
raw = pathlib.Path(sys.argv[1]).read_bytes()
parts = raw.split(b'\n', 3)
assert len(parts) == 4 and parts[0] == b'P6', "not a host PPM screenshot"
dims = parts[1].split()
width, height = int(dims[0]), int(dims[1])
assert (width, height) == (800, 600), (width, height)
assert parts[2] == b'255', "invalid host screenshot RGB depth"
rgb = parts[3]
assert len(rgb) == width * height * 3, "host screenshot pixel data truncated"
sample = {rgb[i:i+3] for i in range(0, len(rgb)-3, 3 * 31)}
assert len(sample) >= 5, f"host screenshot blank or flat ({len(sample)} colors)"
print(f"TGOS_WESTON_HOST_QEMU_SCREENSHOT_PASS width={width} height={height} sampled_colors={len(sample)}")
PY
    for marker in \
        "TGOS_WESTON_SAME_GPU_NODES_READY" \
        "TGOS_WESTON_WAYLAND_SOCKET_PASS" \
        "TGOS_WESTON_GL_VIRGL_PASS" \
        "TGOS_WESTON_WAYLAND_PROTOCOL_PASS" \
        "TGOS_WESTON_REAL_VIRTIO_INPUT_SEAT_PASS" \
        "TGOS_WESTON_REAL_CLIENT_PASS" \
        "TGOS_WESTON_KMS_STAGING_PIXELS_PASS" \
        "TGOS_WESTON_GL_DESKTOP_BRINGUP_PASS" \
        "TGOS_WESTON_NATIVE_EGL_APP_PASS" \
        "TGOS_WESTON_REAL_TERMINAL_PASS" \
        "TGOS_WESTON_REAL_GTK_EDITOR_PASS" \
        "TGOS_WESTON_REAL_DESKTOP_APPLICATIONS_PASS" \
        "TGOS_WESTON_REAL_DESKTOP_STABLE_PASS" \
        "[PASS] cmdline userspace exit 0"; do
        grep -Fq "$marker" "$work/serial.log" || {
            echo "FAIL: real Weston GL acceptance missing $marker" >&2
            exit 1
        }
    done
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
    echo "NOTE: guest framebuffer staging is not yet a host QMP screenshot or zero-copy proof."
elif [ "$mesa_mode" = "1" ]; then
    echo "PASS: original Alpine Mesa/EGL/GLES2 rendered verified pixels through QEMU VirGL"
else
    echo "PASS: unmodified Alpine libdrm invoked NaSeed renderD128 and got actual QEMU capset"
    echo "Genuine Alpine mmap -> QEMU 3D texture upload -> host DMA readback verified."
fi
