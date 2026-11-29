#!/bin/sh
# Native RV64/ARM64 original TGOSKits VirGL-MMIO runtime acceptance.
# The same original Alpine image from native-alpine.sh executes on NaSeed.
# No custom userspace GPU test fixture, no replaced upstream driver.
set -eu
[ "$#" -eq 1 ] || { echo "usage: native-virgl-mmio.sh riscv64|aarch64" >&2; exit 2; }
arch=$1
case "$arch" in riscv64|aarch64) ;; *) exit 2 ;; esac
base="build/native-boot/$arch"
test -s "$base/alpine-efi.img"
test -s "$base/alpine.cpio"
test -s "build/port-$arch/full/kernel.elf"
LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
xvfb-run -a -s "-screen 0 1280x800x24 +extension GLX" \
    python3 tests/native-boot.py "$arch" "$base/alpine-efi.img" \
        "$base/virgl-serial.log" virgl
