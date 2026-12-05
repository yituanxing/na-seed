#!/bin/sh
set -eu
preflight() {
    profile=$1
    arch=$2
    shift 2
    env -i PATH="$PATH" NAS_ALPINE_XFWM_CONTROLS_ONLY=1 NAS_FULL_XFCE=1 \
        NAS_ALPINE_RISCV_DEFAULTS_AB="$profile" "$@" sh tests/full-alpine-rootfs.sh "$arch"
}
preflight control riscv64 | grep -q '^ALPINE_XFWM_CONTROLS_OK .*defaults=0 riscv_defaults=control$'
preflight seed riscv64 | grep -q '^ALPINE_XFWM_CONTROLS_OK .*defaults=1 riscv_defaults=seed$'
preflight off aarch64 | grep -q '^ALPINE_XFWM_CONTROLS_OK .*defaults=0 riscv_defaults=off$'
reject() {
    if preflight "$@" >/dev/null 2>&1; then
        echo "incompatible RISC-V defaults lane accepted: $*" >&2
        exit 1
    fi
}
reject seed aarch64
reject control x86_64
reject seed riscv64 NAS_FAST_DESKTOP=1
reject seed riscv64 NAS_KMS_DIAG_FIRST_BOOT=1
reject seed riscv64 NAS_FULL_XFCE=0
reject control riscv64 NAS_ALPINE_XFWM_BOOTSTRAP_DEFAULTS=1
reject control riscv64 NAS_ALPINE_XFWM_STAGED_SHA=bad
reject arbitrary riscv64
python3 tests/full-alpine-xfwm-bootstrap-defaults-contract.py
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sha=$(printf '%064d' 0)
manifest() {
    printf 'ALPINE_RISCV_XFWM_VENDOR package=xfwm4-4.20.0-r1 arch=riscv64 binary_sha256=%s\n' "$sha"
    printf 'ALPINE_RISCV_XFWM_PROFILE action=%s missing=13 added=%s vendor_sha256=%s typed_sha256=%s system_keys=1\n' "$1" "$2" "$sha" "$sha"
    for sample in kernel.elf packages.txt apk-world.txt; do
        printf 'ALPINE_RISCV_BUILD sample=%s sha256=%s\n' "$sample" "$sha"
    done
}
manifest control 0 > "$tmp/control"
manifest seed 13 > "$tmp/seed"
python3 tests/full-alpine-riscv-defaults-ab-compare.py "$tmp/control" "$tmp/seed"
sed '/sample=kernel.elf/s/0$/1/' "$tmp/seed" > "$tmp/different-kernel"
if python3 tests/full-alpine-riscv-defaults-ab-compare.py "$tmp/control" "$tmp/different-kernel"; then
    echo 'mixed kernel inputs must not be compared' >&2
    exit 1
fi
echo ALPINE_RISCV_DEFAULTS_AB_CONTRACT_PASS
