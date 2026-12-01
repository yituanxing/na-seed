#!/bin/sh
# Fetch original Limine binaries for the x86 ISO; do not alter the bootloader.
# GitHub's latest release redirect sometimes expires at the asset CDN
# (HTTP 618). The immutable upstream binary-branch commit is a fallback.
set -eu
out=${1:?build directory required}
archive=${2:?tarball destination required}
tmp="$archive.tmp"
primary=https://github.com/Limine-Bootloader/Limine/releases/latest/download/limine-binary.tar.gz
fallback=https://raw.githubusercontent.com/Limine-Bootloader/Limine/5be26a73d7b7b4d4477d18be94e1d16e615adf56
mkdir -p "$out/deps"
if curl -fL --retry 3 --retry-all-errors --retry-delay 1 -o "$tmp" "$primary" &&
   tar -tzf "$tmp" | grep -q 'limine-binary/BOOTX64.EFI' &&
   tar -tzf "$tmp" | grep -q 'limine-binary/limine-uefi-cd.bin'; then
    mv "$tmp" "$archive"
    exit 0
fi
rm -f "$tmp"
echo 'LIMINE_RELEASE_ASSET_UNAVAILABLE: using pinned upstream v11.x-binary commit' >&2
dir="$out/deps/limine-binary"
mkdir -p "$dir"
curl -fL --retry 3 --retry-all-errors --retry-delay 1 \
    -o "$dir/BOOTX64.EFI.tmp" "$fallback/BOOTX64.EFI"
test "$(wc -c < "$dir/BOOTX64.EFI.tmp")" -eq 319488
mv "$dir/BOOTX64.EFI.tmp" "$dir/BOOTX64.EFI"
curl -fL --retry 3 --retry-all-errors --retry-delay 1 \
    -o "$dir/limine-uefi-cd.bin.tmp" "$fallback/limine-uefi-cd.bin"
test "$(wc -c < "$dir/limine-uefi-cd.bin.tmp")" -eq 2949120
mv "$dir/limine-uefi-cd.bin.tmp" "$dir/limine-uefi-cd.bin"
tar -czf "$tmp" -C "$out/deps" limine-binary
tar -tzf "$tmp" | grep -q 'limine-binary/BOOTX64.EFI'
tar -tzf "$tmp" | grep -q 'limine-binary/limine-uefi-cd.bin'
mv "$tmp" "$archive"
echo 'LIMINE_PINNED_FALLBACK_READY' >&2
