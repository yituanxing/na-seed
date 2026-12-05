#!/bin/sh
set -eu
env_for() {
    env -i PATH="$PATH" NAS_ALPINE_XFWM_CONTROLS_ONLY=1 NAS_FULL_XFCE=1 NAS_FAST_DESKTOP=1 \
        NAS_ALPINE_X86_ACCEL=kvm NAS_DIAG_ALPINE_XFWM_WAIT="${7:-1}" \
        NAS_EXPERIMENT_READY_STREAM_LATENCY="$1" NAS_EXPERIMENT_READY_STREAM_BURST="$2" \
        NAS_ALPINE_XFWM_COMPOSITOR="$3" NAS_ALPINE_XFWM_BOOTSTRAP_DEFAULTS="$4" \
        NAS_ALPINE_BURST_COMPOSITOR_AB="$5" NAS_ALPINE_HOST_DISPLAY="${8:-sdl}" \
        NAS_ALPINE_HOST_DISPLAY_AB="${9:-0}" NAS_EXPERIMENT_ALPINE_VIRGL_COPY_SCANOUT="${10:-0}" \
        NAS_ALPINE_VIRGL_COPY_AB="${11:-0}" NAS_ALPINE_XFWM_SOURCE_AB="${12:-off}" sh tests/full-alpine-rootfs.sh "$6"
}
ok() {
    env_for "$@" | grep -q '^ALPINE_XFWM_CONTROLS_OK '
}
bad() {
    if env_for "$@" >/dev/null 2>&1; then
        echo "unexpected accepted Alpine control: $*" >&2
        exit 1
    fi
}
ok 0 0 stock 0 0 x86_64 0
ok 1 0 stock 1 0 x86_64
ok 1 1 stock 0 0 x86_64
ok 0 0 off 0 0 x86_64
ok 1 1 stock 0 1 x86_64
ok 1 1 off 0 1 x86_64
bad 1 1 off 0 0 x86_64
bad 1 0 off 0 1 x86_64
bad 1 1 vblank-off 0 1 x86_64
bad 1 1 stock 1 1 x86_64
bad 1 1 stock 0 1 aarch64
bad 1 1 off 0 1 x86_64 0
ok 1 1 stock 0 0 x86_64 1 sdl 1
ok 1 1 stock 0 0 x86_64 1 gtk 1
bad 1 1 stock 0 0 x86_64 1 gtk 0
bad 1 1 off 0 1 x86_64 1 gtk 1
bad 1 0 stock 0 0 x86_64 1 gtk 1
bad 1 1 stock 0 0 x86_64 1 other 1
ok 1 1 stock 0 0 x86_64 1 sdl 0 0 1
ok 1 1 stock 0 0 x86_64 1 sdl 0 1 1
bad 1 1 stock 0 0 x86_64 1 sdl 0 1 0
bad 1 1 stock 0 0 x86_64 1 gtk 1 1 1
bad 1 1 off 0 1 x86_64 1 sdl 0 1 1
ok 1 1 stock 0 0 x86_64 1 sdl 0 0 0 vanilla
ok 1 1 stock 0 0 x86_64 1 sdl 0 0 0 fix
bad 1 1 stock 0 0 x86_64 1 sdl 0 0 1 fix
bad 1 1 stock 0 0 x86_64 1 gtk 1 0 0 vanilla
bad 1 0 stock 1 0 x86_64 1 sdl 0 0 0 fix
bad 1 1 off 0 1 x86_64 1 sdl 0 0 0 fix
echo ALPINE_XFWM_BOOT_CONTROLS_CONTRACT_PASS
