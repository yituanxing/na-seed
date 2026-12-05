#!/bin/sh
# Host C compiler and e2fsprogs; does not mount a host filesystem.
set -eu
root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cd "$root"
truncate -s 32M "$tmp/disk.img"
"${MKE2FS:-mke2fs}" -qF -t ext4 "$tmp/disk.img"
"${CC:-cc}" -std=gnu11 -O1 -g -ffunction-sections -fdata-sections \
    -DCONFIG_USE_DEFAULT_CFG=1 -Ithird_party/lwext4/include \
    tests/lwext4-rename-reconcile-contract.c \
    ports/lwext4/guest_vfs.c ports/lwext4/lwext4_block.c \
    kernel/block/device.c kernel/block/ramdisk.c third_party/lwext4/src/*.c \
    -Wl,--gc-sections,--wrap=ext4_dir_mv,--wrap=ext4_frename \
    -Wl,--wrap=ext4_fremove,--wrap=ext4_dir_rm \
    -Wl,--wrap=ext4_dir_iterator_init,--wrap=ext4_dir_iterator_next \
    -Wl,--wrap=ext4_dir_iterator_fini \
    -o "$tmp/contract"
"$tmp/contract" "$tmp/disk.img"
