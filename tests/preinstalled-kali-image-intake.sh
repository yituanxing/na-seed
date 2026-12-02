#!/usr/bin/env bash
# Intake an ORIGINAL, already-installed Kali QEMU/Xfce virtual-machine disk.
# This is a source-image/ABI compatibility gate, NOT a NaSeed desktop PASS.
# Never boot with the publisher Linux kernel and label it a NaSeed success.
set -Eeuo pipefail
work="${1:-build/preinstalled/kali-2026.3}"
mkdir -p "$work"
work=$(realpath "$work")
release=2026.3
filename="kali-linux-${release}-qemu-amd64.7z"
mirror="https://archive.kali.org/kali-images/kali-${release}"
expected="6a73c8496064cc5e6b26a82084b7a7e6d0aea92047e555af34a9208fd430bae8"
report="$work/source-image-audit.txt"
exec > >(tee "$report") 2>&1
echo "KALI_PREINSTALLED_INTAKE_BEGIN version=$release"
df -h "$work"
if ! test -s "$work/$filename"; then
  curl --fail --location --retry 3 --connect-timeout 20 --max-time 1800 \
    -o "$work/$filename" "$mirror/$filename"
fi
curl --fail --location --retry 3 --connect-timeout 20 \
  -o "$work/upstream-SHA256SUMS" "$mirror/SHA256SUMS"
published=$(awk -v file="$filename" '$2==file {print $1}' "$work/upstream-SHA256SUMS")
test "$published" = "$expected" || {
  echo "KALI_UPSTREAM_SHA_PIN_MISMATCH actual=$published expected=$expected"; exit 1;
}
echo "$expected  $work/$filename" | sha256sum -c -
echo "KALI_PREINSTALLED_ORIGINAL_ARCHIVE_SHA256_PASS"
# Confirm archive is a preinstalled qcow2, not a Live/installer root filesystem.
7z l "$work/$filename" | tail -20
7z x -y "-o$work/unpacked" "$work/$filename" >/dev/null
mapfile -t disks < <(find "$work/unpacked" -type f -name '*.qcow2' -print)
if test "${#disks[@]}" != 1; then
  echo "KALI_QCOW2_EXPECTED_ONE_DISK actual=${#disks[@]}"; exit 1
fi
disk="${disks[0]}"
echo "KALI_QCOW2_DISK_FOUND path=$disk"
qemu-img info --output=json "$disk"
# libguestfs on the hosted runner cannot initialize its supermin appliance.
# Inspect an *unchanged*, read-only RAW conversion instead. This is regular
# Linux loop/blkid/mount, not a guest emulation or a replacement OS install.
raw="$work/original-kali-raw.img"
qemu-img convert -p -f qcow2 -O raw -S 4k "$disk" "$raw"
echo KALI_QCOW2_TO_RAW_CONVERSION_PASS
echo KALI_DISK_PARTITION_TABLE_BEGIN
parted -s -m "$raw" unit s print
echo KALI_DISK_PARTITION_TABLE_END
mount_at="$work/readonly-root"
mkdir -p "$mount_at"
loopdev=""
mounted=0
cleanup_disk() {
  if test "$mounted" = 1; then sudo umount "$mount_at" || :; fi
  if test -n "$loopdev"; then sudo losetup -d "$loopdev" || :; fi
}
trap cleanup_disk EXIT
# The runner has CAP_SYS_ADMIN for loop devices, as already used by the Void
# lanes. Never mount the original QCOW2 and never replay ext4 journal changes.
loopdev=$(sudo losetup --find --partscan --show --read-only "$raw")
sudo udevadm settle || :
echo KALI_DISK_PARTITION_AND_FILESYSTEM_AUDIT_BEGIN
lsblk -p -o NAME,TYPE,SIZE,FSTYPE,LABEL,UUID "$loopdev"
echo KALI_DISK_PARTITION_AND_FILESYSTEM_AUDIT_END
shopt -s nullglob
partitions=("$loopdev"p[0-9]*)
test "${#partitions[@]}" -gt 0 || {
  echo KALI_PREINSTALLED_PARTITION_TABLE_UNRECOGNIZED; exit 1;
}
root=""
for part in "${partitions[@]}"; do
  fstype=$(sudo blkid -o value -s TYPE "$part" 2>/dev/null || :)
  echo "KALI_PREINSTALLED_PARTITION part=$part fstype=${fstype:-unknown}"
  case "$fstype" in
    ext2|ext3|ext4)
      sudo mount -t ext4 -o ro,noload,nodev,nosuid,noexec "$part" "$mount_at" || continue
      mounted=1
      if test -r "$mount_at/etc/os-release" &&
         test -d "$mount_at/usr/share/xsessions"; then
        root="$part"
        break
      fi
      sudo umount "$mount_at"
      mounted=0
      ;;
    *)
      echo "KALI_PREINSTALLED_PARTITION_NON_EXT4 part=$part fstype=${fstype:-unknown}"
      ;;
  esac
done
if test -z "$root"; then
  echo KALI_PREINSTALLED_NO_COMPATIBLE_EXT_ROOT
  exit 1
fi
echo "KALI_PREINSTALLED_EXT_ROOT_FOUND part=$root"
# Read the *original disk* ext4 superblock. NaSeed's pinned upstream
# lwext4 rejects any incompatible bit outside CONFIG_SUPPORTED_FINCOM.
# Report exact raw bits, rather than guessing at filesystem corruption.
sudo tune2fs -l "$root" | grep -E 'Filesystem features:|Filesystem state:|Filesystem flags:|Block size:|Inode size:|Filesystem created:|Journal features:' || :
sudo python3 - "$root" <<'PY'
import struct,sys
with open(sys.argv[1],'rb',buffering=0) as disk:
    disk.seek(1024+0x5c)
    compat,incompat,rocompat=struct.unpack('<III',disk.read(12))
supported=0x000023d6 # ext4_types.h: FILETYPE|META_BG|EXTENTS|FLEX_BG|64BIT|RECOVER|MMP|CSUM_SEED
unsupported=incompat & ~supported
print(f'KALI_EXT4_SUPERBLOCK_FLAGS compatible=0x{compat:08x} incompatible=0x{incompat:08x} rocompat=0x{rocompat:08x} upstream_unsupported_incompat=0x{unsupported:08x}')
if unsupported: print('KALI_UPSTREAM_LWEXT4_UNSUPPORTED_FEATURE_EVIDENCE=1')
PY
echo KALI_ORIGINAL_OS_RELEASE_BEGIN
cat "$mount_at/etc/os-release"
echo KALI_ORIGINAL_OS_RELEASE_END
echo KALI_ORIGINAL_DESKTOP_SESSIONS_BEGIN
ls -1 "$mount_at/usr/share/xsessions"
echo KALI_ORIGINAL_DESKTOP_SESSIONS_END
if ! find "$mount_at/usr/share/xsessions" -maxdepth 1 -type f -iname '*xfce*.desktop' | grep -q .; then
  echo KALI_PREINSTALLED_XFCE_SESSION_MISSING
  exit 1
fi
# This audit deliberately uses -o noexec on the pristine vendor root.
# access(X_OK) can reject an otherwise executable file on that mount.
# Verify the actual on-disk regular file and ELF mode bits instead.
if ! test -f "$mount_at/usr/bin/xfce4-session"; then
  echo KALI_PREINSTALLED_XFCE_BINARY_MISSING
  ls -l "$mount_at/usr/bin/xfce4-session" || :
  exit 1
fi
xfce_mode=$(stat -Lc '%a' "$mount_at/usr/bin/xfce4-session")
if (( (8#$xfce_mode & 0111) == 0 )); then
  echo "KALI_PREINSTALLED_XFCE_BINARY_NOT_EXECUTABLE_ON_DISK mode=$xfce_mode"
  exit 1
fi
echo "KALI_PREINSTALLED_XFCE_BINARY_VERIFIED mode=$xfce_mode"
echo KALI_PREINSTALLED_ROOT_INIT_BEGIN
ls -l "$mount_at/sbin/init" "$mount_at/lib/systemd/systemd" 2>&1 || :
echo KALI_PREINSTALLED_ROOT_INIT_END
echo "KALI_PREINSTALLED_XFCE_DISK_AUDIT_PASS (NOT a NaSeed boot)"
