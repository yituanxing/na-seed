#!/usr/bin/env bash
# Boot the publisher-built Void Linux musl Xfce Live rootfs with the NaSeed kernel.
# No xbps install, distro rebuild, patched desktop binary, or fake GUI results.
set -Eeuo pipefail
arch="${1:-x86_64}"
test "$arch" = x86_64 || { echo "Void Live Xfce lane is x86_64 only"; exit 2; }
work="$PWD/build/void-xfce/$arch"
mkdir -p "$work"
date=20250202
iso="void-live-x86_64-musl-${date}-xfce.iso"
url="https://repo-default.voidlinux.org/live/$date"
if ! test -s "$work/$iso"; then
    curl --fail --location --retry 3 --output "$work/$iso" "$url/$iso"
fi
curl --fail --location --retry 3 --output "$work/sha256sum.txt" "$url/sha256sum.txt"
checksum=$(awk -v name="$iso" '$2==name {print}' "$work/sha256sum.txt")
test -n "$checksum"
(cd "$work"; printf '%s\n' "$checksum" | sha256sum --check --status)
echo "VOID_VENDOR_ISO_SHA256_PASS: $iso"
# Official void-mklive has /LiveOS/squashfs.img -> LiveOS/rootfs.img (ext3).
# Only its published root is used; no package manager provisioning.
rm -f "$work/squashfs.img" "$work/original-rootfs.img"
xorriso -osirrox on -indev "$work/$iso" -extract /LiveOS/squashfs.img "$work/squashfs.img"
unsquashfs -cat "$work/squashfs.img" LiveOS/rootfs.img |
    dd of="$work/original-rootfs.img" bs=1M conv=sparse,fsync status=none
rm "$work/squashfs.img"
test -s "$work/original-rootfs.img"
sudo e2fsck -fy "$work/original-rootfs.img" || test "$?" = 1
root="$work/mounted-root"
mkdir -p "$root"
mounted=0
cleanup() {
    if test "$mounted" = 1; then sudo umount "$root" || :; fi
}
trap cleanup EXIT
sudo mount -o loop,rw "$work/original-rootfs.img" "$root"
mounted=1
# Reject incomplete or base-only images. Original Void binaries stay intact.
for binary in sbin/init usr/bin/startxfce4; do
    if ! test -e "$root/$binary" && ! test -L "$root/$binary"; then
        echo "VOID_VENDOR_DESKTOP_MISSING: $binary"; exit 1
    fi
done
if ! test -e "$root/usr/sbin/lightdm" && ! test -e "$root/usr/bin/lightdm"; then
    echo "VOID_VENDOR_DESKTOP_MISSING: genuine LightDM"; exit 1
fi
test -d "$root/etc/sv" && test -d "$root/etc/runit"
test -f "$root/etc/passwd"
# Add only a diagnostic serial getty (original Void agetty) so the guest can
# reveal real runit/LightDM errors. Never replace init or session services.
sudo mkdir -p "$root/etc/sv/naseed-serial-observer" "$root/etc/runit/runsvdir/default"
printf '%s\n' '#!/bin/sh' 'exec /sbin/agetty -L ttyS0 115200 vt100' |
    sudo tee "$root/etc/sv/naseed-serial-observer/run" >/dev/null
sudo chmod 0755 "$root/etc/sv/naseed-serial-observer/run"
sudo ln -sfn /etc/sv/naseed-serial-observer "$root/etc/runit/runsvdir/default/naseed-serial-observer"
echo "VOID_VENDOR_XFCE_ROOTFS_PASS: publisher-provided Xfce, runit and LightDM intact"
sudo umount "$root"
mounted=0
# NaSeed's current external-root path consumes an MBR VirtIO-Blk image.
# Keep the vendor ext3 filesystem bytes; don't reinstall/translate packages.
bytes=$(stat -c %s "$work/original-rootfs.img")
truncate -s "$((bytes + 8*1024*1024))" "$work/root.img"
printf 'label: dos\nunit: sectors\n\nstart=4096, type=83\n' | sfdisk "$work/root.img"
dd if="$work/original-rootfs.img" of="$work/root.img" bs=1M seek=2 conv=notrunc,sparse,fsync status=none
# The rescue archive is solely for NaSeed's early boot path. Void's real
# /sbin/init on the physical disk remains PID 1.
mkdir -p "$work/rescue/bin"
cp /bin/busybox "$work/rescue/bin/busybox"
(cd "$work/rescue" && find . -print | LC_ALL=C sort |
    cpio -o -H newc --quiet --owner=0:0) > "$work/rescue.cpio"
out="$work/kernel"
make ARCH=x86_64 OUT="$out" NAS_ENABLE_LWEXT4=1 NAS_ENABLE_VIRTIO_BLK=1 \
  NAS_ENABLE_M191_ALPINE_ROOT=1 NAS_ENABLE_VIRTIO_GPU=1 NAS_ENABLE_VIRTIO_INPUT=1 \
  NAS_EXPERIMENT_TGOS_DRM_FFI=1 NAS_EXPERIMENT_TGOS_GPU_OWNER=1 \
  NAS_ENABLE_M253_NONROOT_DAC=1 NAS_M253_DAC_ENFORCEMENT_COMPLETE=1 iso
cp "$work/rescue.cpio" "$out/iso/boot/rootfs.cpio"
printf 'timeout: 0\n/NaSeed\n    protocol: limine\n    path: boot():/boot/kernel\n    cmdline: naseed.argv=/sbin/init\n    module_path: boot():/boot/rootfs.cpio\n' > "$out/iso/boot/limine/limine.conf"
xorriso -as mkisofs -R -r -J --efi-boot boot/limine/limine-uefi-cd.bin \
  --efi-boot-part --efi-boot-image -o "$work/boot.iso" "$out/iso"
LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
xvfb-run -a -s "-screen 0 1280x800x24 +extension GLX" \
  python3 tests/void-live-xfce-boot.py "$work"
