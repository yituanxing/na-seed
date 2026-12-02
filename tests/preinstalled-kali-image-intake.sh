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
curl --fail --location --retry 3 --connect-timeout 20 --max-time 1800 \
  -o "$work/$filename" "$mirror/$filename"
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
echo KALI_DISK_PARTITION_AND_FILESYSTEM_AUDIT_BEGIN
virt-filesystems -a "$disk" --filesystems --partitions --long --uuid
echo KALI_DISK_PARTITION_AND_FILESYSTEM_AUDIT_END
# libguestfs inspects a read-only disposable VM disk; it does not
# mutate the vendor rootfs or run any of its guest programs.
echo KALI_ORIGINAL_OS_RELEASE_BEGIN
virt-cat -a "$disk" /etc/os-release
echo KALI_ORIGINAL_OS_RELEASE_END
echo KALI_ORIGINAL_DESKTOP_SESSIONS_BEGIN
virt-ls -a "$disk" /usr/share/xsessions
echo KALI_ORIGINAL_DESKTOP_SESSIONS_END
if ! virt-ls -a "$disk" /usr/share/xsessions | grep -Ei '^xfce.*\.desktop$'; then
  echo KALI_PREINSTALLED_XFCE_SESSION_MISSING
  exit 1
fi
if ! virt-ls -a "$disk" /usr/bin | grep -Fx 'xfce4-session'; then
  echo KALI_PREINSTALLED_XFCE_BINARY_MISSING
  exit 1
fi
echo "KALI_PREINSTALLED_XFCE_DISK_AUDIT_PASS (NOT a NaSeed boot)"
