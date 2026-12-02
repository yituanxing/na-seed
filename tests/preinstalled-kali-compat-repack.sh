#!/usr/bin/env bash
# FALLBACK ONLY: convert a verified OFFICIAL preinstalled Kali ext4 rootfs
# into a NaSeed-compatible ext4 container. Every distro file, owner, link,
# xattr, ACL, device inode, and package remains from the upstream image.
# Unlike the as-shipped image, this is NOT bit-identical disk/filesystem
# metadata. Keep the official RAW untouched for authentic-source controls.
set -Eeuo pipefail
work="${1:-build/preinstalled/kali-2026.3}"
work=$(realpath "$work")
original="$work/original-kali-raw.img"
compat="$work/compat-ext4-from-original-contents.raw"
test -s "$original" || { echo KALI_COMPAT_ORIGINAL_RAW_MISSING; exit 1; }
source_mount="$work/original-source-ro"
compat_mount="$work/compat-write"
mkdir -p "$source_mount" "$compat_mount"
src_loop="" dst_loop="" src_mounted=0 dst_mounted=0
cleanup() {
  if test "$dst_mounted" = 1; then sudo umount "$compat_mount" || :; fi
  if test "$src_mounted" = 1; then sudo umount "$source_mount" || :; fi
  if test -n "$dst_loop"; then sudo losetup -d "$dst_loop" || :; fi
  if test -n "$src_loop"; then sudo losetup -d "$src_loop" || :; fi
}
trap cleanup EXIT
src_loop=$(sudo losetup --find --partscan --show --read-only "$original")
sudo udevadm settle
source_part="${src_loop}p1"
test -b "$source_part"
test "$(sudo blkid -s TYPE -o value "$source_part")" = ext4
sudo mount -t ext4 -o ro,noload,nodev,nosuid,noexec "$source_part" "$source_mount"
src_mounted=1
test -f "$source_mount/usr/bin/xfce4-session"
test -f "$source_mount/etc/os-release"
grep -q 'ID=kali' "$source_mount/etc/os-release"
used=$(df -B1 --output=used "$source_mount" | tail -1 | tr -d ' ')
# Actual used bytes + 50% headroom + 2GiB, rounded to full GiB.
# The official image is an 80GiB virtual disk, mostly unallocated;
# do not make the new runner's compatibility disk 80GiB needlessly.
bytes=$(( (used*3/2 + 3221225472 + 1073741823) / 1073741824 * 1073741824 ))
echo "KALI_COMPAT_REPACK_SOURCE_BYTES=$used target_disk_bytes=$bytes"
test "$bytes" -gt 4294967296 && test "$bytes" -lt 120000000000
rm -f "$compat"
truncate -s "$bytes" "$compat"
printf 'label: dos\nunit: sectors\n\nstart=4096, type=83\n' | sudo sfdisk "$compat" >/dev/null
dst_loop=$(sudo losetup --find --partscan --show "$compat")
sudo udevadm settle
target_part="${dst_loop}p1"
test -b "$target_part"
# Only the new disposable root filesystem is formatted. Deliberately
# avoid recently introduced metadata features not yet supported by the
# pinned upstream lwext4, while preserving file contents and original UUID.
source_uuid=$(sudo blkid -s UUID -o value "$source_part")
sudo mkfs.ext4 -F -L root -U "$source_uuid" \
  -O '^64bit,^metadata_csum,^orphan_file' \
  -E lazy_itable_init=0,lazy_journal_init=0 "$target_part" >/dev/null
sudo mount "$target_part" "$compat_mount"
dst_mounted=1
sudo rsync -aHAX --numeric-ids --one-file-system \
  "$source_mount/" "$compat_mount/"
sudo cmp "$source_mount/usr/bin/xfce4-session" \
         "$compat_mount/usr/bin/xfce4-session"
test -f "$compat_mount/usr/share/xsessions/xfce.desktop"
# Preinstalled publisher VMs normally stop at the stock LightDM greeter.
# CI cannot click through that login. Add one explicitly LAB-ONLY
# autologin configuration on this disposable compatibility filesystem;
# no upstream service, library, binary or existing config is modified.
if grep -q '^kali:' "$compat_mount/etc/passwd" && \
   test -d "$compat_mount/etc/lightdm"; then
  sudo mkdir -p "$compat_mount/etc/lightdm/lightdm.conf.d"
  printf '[Seat:*]\\nautologin-user=kali\\nautologin-user-timeout=0\\nautologin-session=xfce\\n' | \
    sudo tee "$compat_mount/etc/lightdm/lightdm.conf.d/99-naseed-ci-automatic-login.conf" >/dev/null
  echo KALI_COMPAT_LAB_LIGHTDM_AUTOLOGIN_CONFIG_ADDED=1
else
  echo KALI_COMPAT_LAB_AUTLOGIN_USER_OR_LIGHTDM_ABSENT
fi
sync
sudo umount "$compat_mount"
dst_mounted=0
sudo e2fsck -fn "$target_part" || {
  echo KALI_COMPAT_REPACK_EXT4_NOT_CLEAN_FAIL
  exit 1
}
echo KALI_COMPAT_REPACK_ORIGINAL_FILES_PRESERVED=1
echo KALI_COMPAT_REPACK_DISK_READY="$compat"
