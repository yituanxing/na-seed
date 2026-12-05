#!/usr/bin/env bash
# Native NaSeed pilot boot of Kali's UNCHANGED original, preinstalled QEMU
# Xfce disk. Separate source-image audit must PASS before calling this.
# The physical vendor raw disk is read-only through a throwaway QCOW2 overlay.
# No package install, patched Kali executable, synthetic init, or fake desktop.
set -Eeuo pipefail
work="${1:-build/preinstalled/kali-2026.3}"
work=$(realpath "$work")
raw="${KALI_NASEED_ROOT_RAW:-$work/original-kali-raw.img}"
raw=$(realpath "$raw")
test -s "$raw" || { echo KALI_NASEED_ROOT_RAW_MISSING; exit 1; }
if test "$raw" = "$work/original-kali-raw.img"; then
    echo KALI_NASEED_BOOT_SOURCE=pristine-original-vendor-disk
else
    echo KALI_NASEED_BOOT_SOURCE=original-vendor-content-repacked-compat-ext4
fi
# Preserve untouched published disk bytes on every boot.
overlay="$work/naseed-boot-disposable.qcow2"
rm -f "$overlay"
qemu-img create -f qcow2 -F raw -b "$raw" "$overlay"
echo KALI_NASEED_READONLY_BASE_PRESERVED_DISPOSABLE_OVERLAY=1
# Exactly the same tested x86 NaSeed kernel features/boot protocol used
# by the original Void musl + glibc desktop lanes; no Kali-specific ABI hacks.
out="$work/naseed-kernel"
make ARCH=x86_64 OUT="$out" NAS_ENABLE_LWEXT4=1 NAS_ENABLE_VIRTIO_BLK=1 \
 NAS_ENABLE_M191_ALPINE_ROOT=1 NAS_ENABLE_VIRTIO_GPU=1 NAS_ENABLE_VIRTIO_INPUT=1 \
 NAS_EXPERIMENT_TGOS_DRM_FFI=1 NAS_EXPERIMENT_TGOS_GPU_OWNER=1 \
 NAS_ENABLE_M253_NONROOT_DAC=1 NAS_M253_DAC_ENFORCEMENT_COMPLETE=1 iso
rescue="$work/rescue"
mkdir -p "$rescue/bin"
cp /bin/busybox "$rescue/bin/busybox"
(cd "$rescue" && find . -print | LC_ALL=C sort | \
 cpio -o -H newc --quiet --owner=0:0) >"$work/rescue.cpio"
cp "$work/rescue.cpio" "$out/iso/boot/rootfs.cpio"
printf 'timeout: 0\n/NaSeed\n    protocol: limine\n    path: boot():/boot/kernel\n    cmdline: naseed.argv=/sbin/init --log-target=console --log-level=debug\n    module_path: boot():/boot/rootfs.cpio\n' \
 >"$out/iso/boot/limine/limine.conf"
xorriso -as mkisofs -R -r -J \
 --efi-boot boot/limine/limine-uefi-cd.bin --efi-boot-part \
 --efi-boot-image -o "$work/naseed-boot.iso" "$out/iso"
test -s "$work/naseed-boot.iso"
echo KALI_NASEED_REAL_KERNEL_BOOT_MEDIA_BUILT
# Boot only through NaSeed's ISO; Kali's bundled original Linux kernel is
# NEVER selected. Capture all original systemd/LightDM/Xorg startup errors.
LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
 xvfb-run -a -s "-screen 0 1280x800x24 +extension GLX" \
 python3 tests/preinstalled-kali-naseed-boot.py "$work"
