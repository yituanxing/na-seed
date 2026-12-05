#!/bin/sh
set -eu
arch=$1
case "$arch" in
 x86_64) platform=linux/amd64 ;;
 aarch64) platform=linux/arm64 ;;
 riscv64) platform=linux/riscv64 ;;
 *) exit 2 ;;
esac
if [ "${NAS_FULL_XFCE:-0}" = 1 ]; then
    work="$PWD/build/full-alpine-xfce/$arch"
else
    work="$PWD/build/full-alpine/$arch"
fi
xfwm_compositor=${NAS_ALPINE_XFWM_COMPOSITOR:-stock}
case "$xfwm_compositor" in
    stock) ;;
    off|vblank-off) test "$arch" = x86_64 && test "${NAS_FULL_XFCE:-0}" = 1 &&
         test "${NAS_FAST_DESKTOP:-0}" = 1 && test "${NAS_ALPINE_X86_ACCEL:-tcg}" = kvm ||
         { echo "xfwm comparison is only an explicit x86_64 KVM Xfce diagnostic" >&2; exit 2; } ;;
    *) echo "invalid NAS_ALPINE_XFWM_COMPOSITOR: $xfwm_compositor" >&2; exit 2 ;;
esac
xfwm_wait=${NAS_DIAG_ALPINE_XFWM_WAIT:-0}
case "$xfwm_wait" in
    0) ;;
    1) test "$arch" = x86_64 && test "${NAS_FAST_DESKTOP:-0}" = 1 &&
        test "${NAS_FULL_XFCE:-0}" = 1 && test "${NAS_ALPINE_X86_ACCEL:-tcg}" = kvm ||
        { echo "xfwm wait sampling is only a fast x86_64 KVM diagnostic" >&2; exit 2; } ;;
    *) exit 2 ;;
esac
stream_latency=${NAS_EXPERIMENT_READY_STREAM_LATENCY:-0}
bootstrap_defaults=${NAS_ALPINE_XFWM_BOOTSTRAP_DEFAULTS:-0}
stream_burst=${NAS_EXPERIMENT_READY_STREAM_BURST:-0}
burst_compositor_ab=${NAS_ALPINE_BURST_COMPOSITOR_AB:-0}
case "$burst_compositor_ab" in
    0) ;;
    1) test "$xfwm_wait" = 1 && test "$stream_latency" = 1 &&
         test "$stream_burst" = 1 && test "$bootstrap_defaults" = 0 &&
         { test "$xfwm_compositor" = stock || test "$xfwm_compositor" = off; } ||
         { echo "burst/compositor A/B needs unseeded stock or compositor-off KVM with identical burst and observer" >&2; exit 2; } ;;
    *) exit 2 ;;
esac
case "$stream_latency" in
    0) ;;
    1) test "$xfwm_wait" = 1 &&
         { test "$xfwm_compositor" = stock || test "$burst_compositor_ab" = 1; } ||
         { echo "stream latency requires stock KVM Xfce or its explicit burst/compositor comparison" >&2; exit 2; } ;;
    *) exit 2 ;;
esac
case "$bootstrap_defaults" in
    0) ;;
    1) test "$stream_latency" = 1 && test "$xfwm_wait" = 1 &&
         test "$xfwm_compositor" = stock ||
         { echo "vendor-default bootstrap is only an explicit Alpine diagnostic" >&2; exit 2; } ;;
    *) exit 2 ;;
esac
case "$stream_burst" in
    0) ;;
    1) test "$stream_latency" = 1 && test "$bootstrap_defaults" = 0 &&
         test "$xfwm_wait" = 1 &&
         { test "$xfwm_compositor" = stock || test "$burst_compositor_ab" = 1; } ||
         { echo "stream burst requires opt-in unseeded Alpine with stream sampling" >&2; exit 2; } ;;
    *) exit 2 ;;
esac
host_display=${NAS_ALPINE_HOST_DISPLAY:-sdl}
host_display_ab=${NAS_ALPINE_HOST_DISPLAY_AB:-0}
case "$host_display:$host_display_ab" in
    sdl:0) ;;
    sdl:1|gtk:1) test "$xfwm_wait:$stream_latency:$stream_burst:$bootstrap_defaults:$xfwm_compositor" = 1:1:1:0:stock ||
         { echo "host display A/B needs unseeded stock KVM Xfce and the same burst" >&2; exit 2; } ;;
    *) echo "invalid or unmarked Alpine host frontend" >&2; exit 2 ;;
esac
virgl_copy=${NAS_EXPERIMENT_ALPINE_VIRGL_COPY_SCANOUT:-0}
virgl_copy_ab=${NAS_ALPINE_VIRGL_COPY_AB:-0}
case "$virgl_copy:$virgl_copy_ab" in
    0:0) ;;
    0:1|1:1) test "$xfwm_wait:$stream_latency:$stream_burst:$bootstrap_defaults:$xfwm_compositor:$host_display:$host_display_ab:$burst_compositor_ab" = 1:1:1:0:stock:sdl:0:0 ||
         { echo "VirGL copy A/B needs identical stock unseeded Alpine and SDL host" >&2; exit 2; } ;;
    *) echo "invalid or unmarked Alpine VirGL scanout route" >&2; exit 2 ;;
esac
xfwm_source_ab=${NAS_ALPINE_XFWM_SOURCE_AB:-off}
case "$xfwm_source_ab" in
    off) ;;
    vanilla|fix) test "$xfwm_wait:$stream_latency:$stream_burst:$bootstrap_defaults:$xfwm_compositor:$host_display:$host_display_ab:$burst_compositor_ab:$virgl_copy_ab" = 1:1:1:0:stock:sdl:0:0:0 ||
         { echo "XFWM source A/B needs identical unseeded x86 KVM Alpine and original SDL/VirGL" >&2; exit 2; } ;;
    *) echo "invalid Alpine XFWM source comparison" >&2; exit 2 ;;
esac
riscv_defaults_ab=${NAS_ALPINE_RISCV_DEFAULTS_AB:-off}
case "$riscv_defaults_ab" in
    off) ;;
    control|seed)
        test "$arch:${NAS_FULL_XFCE:-0}:${NAS_FAST_DESKTOP:-0}:${NAS_KMS_DIAG_FIRST_BOOT:-0}" = riscv64:1:0:0 &&
        test "$xfwm_compositor:$host_display:$host_display_ab:$xfwm_source_ab" = stock:sdl:0:off &&
        test "$xfwm_wait:$stream_latency:$stream_burst:$bootstrap_defaults:$burst_compositor_ab:$virgl_copy:$virgl_copy_ab" = 0:0:0:0:0:0:0 &&
        test "${NAS_ALPINE_XFWM_STAGED_SHA:-}:${NAS_ALPINE_XFCE_COMPONENTS_AUDIT:-0}:${NAS_ALPINE_X86_ACCEL:-tcg}" = :0:tcg ||
        { echo "RISC-V defaults A/B requires the stock installed two-boot Xfce lane" >&2; exit 2; }
        if [ "$riscv_defaults_ab" = seed ]; then
            bootstrap_defaults=1
        fi
        ;;
    *) echo "invalid NAS_ALPINE_RISCV_DEFAULTS_AB" >&2; exit 2 ;;
esac
# Host-only preflight of the exact conditional path before extraction or boot.
# CI never sets this variable in the boot step.
if [ "${NAS_ALPINE_XFWM_CONTROLS_ONLY:-0}" = 1 ]; then
    printf 'ALPINE_XFWM_CONTROLS_OK comparator=%s compositor=%s stream=%s burst=%s defaults=%s riscv_defaults=%s\n' \
        "$burst_compositor_ab" "$xfwm_compositor" "$stream_latency" "$stream_burst" "$bootstrap_defaults" "$riscv_defaults_ab"
    exit 0
fi
if [ "$burst_compositor_ab" = 1 ]; then
    echo "ALPINE_BURST_COMPOSITOR_AB=$xfwm_compositor"
fi
if [ "$host_display_ab" = 1 ]; then
    printf 'ALPINE_HOST_DISPLAY_AB=%s\n' "$host_display"
    qemu-system-x86_64 -display help | grep -Eq "^[[:blank:]]*$host_display$"
fi
root="$work/root"
mkdir -p "$work"
version=3.23.7
# The fast feedback lane is the SAME unmodified upstream Alpine installed
# with apk/setup-desktop xfce.  Cache only the pre-boot installed export keyed
# by Alpine release, target ISA and install-profile hash in GitHub Actions.
# Never cache a dirty post-boot disk, and never reuse the cached export in the
# normal three-architecture final acceptance.
if [ "${NAS_FAST_DESKTOP:-0}" = 1 ] && [ -s "$work/installed-root.tar" ]; then
    echo "PASS: x86 fast desktop restoring original Alpine installed-root.tar"
else
    archive="alpine-minirootfs-$version-$arch.tar.gz"
    url="https://dl-cdn.alpinelinux.org/alpine/v3.23/releases/$arch/$archive"
    curl -fLsS --retry 3 -o "$work/$archive" "$url"
    curl -fLsS --retry 3 -o "$work/$archive.sha256" "$url.sha256"
    (cd "$work" && sha256sum -c "$archive.sha256")
    # Execute Alpine's genuine APK hooks. No patched init, packages or shims.
    tag="naseed-full-alpine:$arch"
    docker import --platform "$platform" "$work/$archive" "$tag" >/dev/null
    if [ "${NAS_FULL_XFCE:-0}" = 1 ]; then
        cid=$(docker create --platform "$platform" --env NAS_FULL_XFCE=1 "$tag" /bin/sh /root/install-profile.sh)
    else
        cid=$(docker create --platform "$platform" "$tag" /bin/sh /root/install-profile.sh)
    fi
    trap 'docker rm -f "$cid" >/dev/null 2>&1 || :' EXIT
    docker cp tests/full-alpine-install.sh "$cid:/root/install-profile.sh"
    docker start -a "$cid"
    test "$(docker inspect -f '{{.State.ExitCode}}' "$cid")" = 0
    docker export "$cid" > "$work/installed-root.tar"
fi
sudo rm -rf "$root"
mkdir -p "$root"
sudo tar --numeric-owner -xf "$work/installed-root.tar" -C "$root"
if [ "$xfwm_source_ab" != off ]; then
    # Only in this disposable root, after verifying vendor package identity.
    # Candidate jobs never modify the cached APK-installed export.
    # Ask this image's APK client, not a host parser for one DB format.
    xfwm_vendor_package=$(sudo chroot "$root" /sbin/apk --no-network info -v |
        grep -E '^xfwm4-[0-9]')
    xfwm_vendor_arch=$(sudo chroot "$root" /sbin/apk --print-arch)
    xfwm_vendor_record="$xfwm_vendor_package $xfwm_vendor_arch"
    test "$xfwm_vendor_record" = 'xfwm4-4.20.0-r1 x86_64'
    exe="$root/usr/bin/xfwm4"
    test -f "$exe" && test ! -L "$exe" && test -x "$exe"
    vendor_sha=$(sudo sha256sum "$exe" | cut -d ' ' -f 1)
    vendor_interp=$(LC_ALL=C readelf -lW "$exe" | sed -n 's/.*Requesting program interpreter: \(.*\)\]/\1/p')
    test "$vendor_interp" = /lib/ld-musl-x86_64.so.1
    candidate="$work/xfwm4-candidate-$xfwm_source_ab"
    sh tests/build-alpine-xfwm-candidate.sh "$xfwm_source_ab" "$candidate"
    test -s "$candidate/xfwm4" && test -s "$candidate/xfwm4-build-manifest.txt"
    test ! -L "$candidate/xfwm4" && test ! -L "$candidate/xfwm4-build-manifest.txt"
    candidate_interp=$(LC_ALL=C readelf -lW "$candidate/xfwm4" | sed -n 's/.*Requesting program interpreter: \(.*\)\]/\1/p')
    test "$candidate_interp" = "$vendor_interp"
    LC_ALL=C readelf -hW "$candidate/xfwm4" | grep 'Machine:.*X86-64'
    candidate_sha=$(sha256sum "$candidate/xfwm4" | cut -d ' ' -f 1)
    test "$candidate_sha" != "$vendor_sha"
    cp "$candidate/xfwm4-build-manifest.txt" "$work/xfwm4-build-manifest.txt"
    printf 'ALPINE_XFWM_SOURCE_AB mode=%s vendor=%s vendor_sha=%s candidate_sha=%s\n' \
        "$xfwm_source_ab" "$xfwm_vendor_record" "$vendor_sha" "$candidate_sha" | tee -a "$work/xfwm4-build-manifest.txt"
    sudo install -o root -g root -m 0755 "$candidate/xfwm4" "$exe"
    test "$(sudo sha256sum "$exe" | cut -d ' ' -f 1)" = "$candidate_sha"
    export NAS_ALPINE_XFWM_STAGED_SHA="$candidate_sha"
fi
if [ "$riscv_defaults_ab" != off ]; then
    # Both jobs verify the same official ELF and the values read from the
    # installed package. Never change the binary or cached APK tar.
    riscv_vendor_package=$(sudo chroot "$root" /sbin/apk --no-network info -v |
        grep -E '^xfwm4-[0-9]')
    test "$(sudo chroot "$root" /sbin/apk --print-arch)" = riscv64
    for member in /usr/bin/xfwm4 /usr/share/xfwm4/defaults; do
        test "$(sudo chroot "$root" /sbin/apk --no-network info --who-owns "$member")" = \
            "$member is owned by $riscv_vendor_package"
    done
    exe="$root/usr/bin/xfwm4"
    test -f "$exe" && test ! -L "$exe" && test -x "$exe"
    LC_ALL=C readelf -hW "$exe" | grep -Eq 'Machine:.*RISC-V'
    vendor_sha=$(sudo sha256sum "$exe" | cut -d ' ' -f 1)
    printf 'ALPINE_RISCV_XFWM_VENDOR package=%s arch=riscv64 binary_sha256=%s\n' \
        "$riscv_vendor_package" "$vendor_sha" > "$work/xfwm-riscv-provenance.txt"
    sudo python3 tests/full-alpine-xfwm-bootstrap-defaults.py "$root" \
        --alpine-profile "$riscv_defaults_ab" >> "$work/xfwm-riscv-provenance.txt"
    test "$(sudo sha256sum "$exe" | cut -d ' ' -f 1)" = "$vendor_sha"
    export NAS_ALPINE_RISCV_XFWM_VENDOR_SHA="$vendor_sha"
    cat "$work/xfwm-riscv-provenance.txt"
elif [ "$bootstrap_defaults" = 1 ]; then
    # Touch only the extracted profile, not the vendor image or shortcuts.
    sudo python3 tests/full-alpine-xfwm-bootstrap-defaults.py "$root"
fi
if [ "$xfwm_compositor" != stock ]; then
    # Only the throwaway extracted guest/user preference changes. Never
    # rewrite packages, distro binaries, the cached tar or the visual gate.
    home="$root/home/desktop"
    test -d "$home" && test ! -L "$home"
    owner=$(stat -c '%u' "$home")
    group=$(stat -c '%g' "$home")
    test "$owner" != 0
    dir="$home"
    for part in .config xfce4 xfconf xfce-perchannel-xml; do
        dir="$dir/$part"
        test ! -L "$dir"
        if [ ! -d "$dir" ]; then
            sudo install -d -m 0755 -o "$owner" -g "$group" "$dir"
        fi
    done
    sudo python3 tests/full-alpine-xfwm-preference.py "$dir/xfwm4.xml" "$xfwm_compositor"
    sudo chown "$owner:$group" "$dir/xfwm4.xml"
    echo "ALPINE_XFWM_COMPOSITOR_DIAGNOSTIC=$xfwm_compositor"
fi
# Docker export includes the container sentinel /.dockerenv. It belongs to
# the image-building *host*, not to the installed Alpine operating system.
# If carried into the physical ext4, OpenRC classifies NaSeed as [DOCKER]
# and deliberately skips the entire sysinit/udev chain. Remove the export
# provenance only; leave stock OpenRC scripts and runtime rules untouched.
sudo rm -f "$root/.dockerenv" "$root/run/.containerenv"
test ! -e "$root/.dockerenv" && test ! -e "$root/run/.containerenv"
# AF_UNIX is statically built into NaSeed's kernel. Original Alpine
# OpenRC legitimately calls "modprobe -q unix" before starting the upstream
# udev daemon. Install the standard Linux built-in-module inventory for the
# actual kernel's uname release. It is truthful installation metadata, not a
# pretend loadable driver or a modification of Alpine's init scripts.
kernel_release=$(sh tests/naseed-uts-release.sh kernel/uts.h)
test -d "$root/lib"
test ! -L "$root/lib"
printf 'ALPINE_STAGE_BUILTIN_UNIX_RELEASE=%s\n' "$kernel_release"
sudo mkdir -p "$root/lib/modules/$kernel_release"
printf '%s\n' 'kernel/net/unix/unix.ko' | \
    sudo tee "$root/lib/modules/$kernel_release/modules.builtin" >/dev/null
sudo touch "$root/lib/modules/$kernel_release/modules.dep"
echo "PASS: exported Alpine is a real installed OS, not a Docker container"
sudo rm -f "$root/root/install-profile.sh"
sudo install -m 0755 tests/full-alpine-dac-probe.py "$root/root/naseed-dac-probe.py"
sudo install -m 0755 tests/full-alpine-unix-probe.py "$root/root/naseed-unix-probe.py"
sudo install -m 0755 tests/full-alpine-pidfd-probe.py "$root/root/naseed-pidfd-probe.py"
sudo install -m 0755 tests/full-alpine-drm-cap-probe.py "$root/root/naseed-drm-cap-probe.py"
sudo install -m 0755 tests/full-alpine-auxv-probe.py "$root/root/naseed-auxv-probe.py"
sudo install -m 0644 tests/full-alpine-siginfo-probe.c "$root/root/naseed-siginfo-probe.c"
sudo install -m 0755 tests/full-alpine-xfce-diagnose.sh "$root/root/naseed-xfce-diagnose.sh"
sudo install -D -m 0644 tests/full-alpine-x11-pixel-probe.py "$root/usr/local/share/naseed/x11-pixel-probe.py"
if [ "${NAS_EXPERIMENT_READY_STREAM_LATENCY+x}" = x ] && [ "$xfwm_wait" = 1 ]; then
    sudo install -D -m 0644 tests/full-alpine-stream-rtt.py "$root/usr/local/share/naseed/stream-rtt.py"
fi
sudo install -D -m 0644 tests/full-alpine-x11-wm-check.sh "$root/usr/local/share/naseed/x11-wm-check.sh"
sudo install -m 0755 tests/full-alpine-xfce-bus-probe.py "$root/root/naseed-xfce-bus-probe.py"
sudo install -m 0644 tests/full-alpine-lightdm-preexec-probe.c "$root/root/naseed-lightdm-preexec-probe.c"
sudo install -m 0644 tests/full-alpine-sysfs-device-probe.c "$root/root/naseed-sysfs-device-probe.c"
sudo install -m 0755 tests/full-alpine-devtmpfs-probe.py "$root/root/naseed-devtmpfs-probe.py"
sudo install -m 0755 tests/full-alpine-kobject-probe.py "$root/root/naseed-kobject-probe.py"
printf 'naseed-alpine\n' | sudo tee "$root/etc/hostname" >/dev/null
# Preserve the stock Alpine OpenRC runlevels after Docker export.
# These are symlinks to ORIGINAL APK init scripts, not synthetic services.
for entry in \
    sysinit/devfs sysinit/dmesg sysinit/udev sysinit/udev-trigger \
    sysinit/udev-settle boot/hostname boot/bootmisc boot/localmount \
    default/dbus default/elogind default/polkit default/seatd; do
    level=${entry%/*}
    service=${entry#*/}
    test -x "$root/etc/init.d/$service" || {
        echo "FAIL: stock Alpine OpenRC service unavailable: $service" >&2
        exit 1
    }
    sudo mkdir -p "$root/etc/runlevels/$level"
    sudo ln -sfn "/etc/init.d/$service" "$root/etc/runlevels/$entry"
    test -L "$root/etc/runlevels/$entry"
done
# setup-desktop may register LightDM in the current runlevel in the install
# container. The exported sysinit link starts it before the boot runlevel
# sets the hostname, so clients started later cannot select its X11 cookie.
# Register the original service in default, after system initialization.
if [ "${NAS_FULL_XFCE:-0}" = 1 ]; then
    test -x "$root/etc/init.d/lightdm"
    for level in sysinit boot; do
        early="$root/etc/runlevels/$level/lightdm"
        if test -L "$early"; then sudo rm "$early"; fi
        test ! -e "$early"
    done
    sudo ln -sfn /etc/init.d/lightdm "$root/etc/runlevels/default/lightdm"
    test "$(readlink "$root/etc/runlevels/default/lightdm")" = /etc/init.d/lightdm
fi
# Start Alpine's unmodified elogind/polkit session daemons through real
# OpenRC. Both packages are installed by the official setup-desktop profile;
# without a running org.freedesktop.login1, LightDM PAM can't establish the
# native nonroot desktop session (system-bus activation returns EPERM).
test -L "$root/etc/runlevels/default/elogind"
test -L "$root/etc/runlevels/default/polkit"
# The LightDM display manager may launch its autologin child while the
# default runlevel is still starting elogind.  The real boot log showed
# /etc/init.d/lightdm started before /etc/init.d/elogind and the first
# org.freedesktop.login1 D-Bus activation failed with EPERM.  Express the
# actual display-manager dependencies through OpenRC's stock rc_need mechanism.
# LightDM also keys its FamilyLocal Xauthority record by hostname. Starting
# it before the hostname service lets the first clients connect but rejects
# later clients once the hostname changes. Keep the stock hostname service
# first instead of rewriting the authority record or disabling auth. Do not patch
# /etc/init.d/lightdm, alter upstream login scripts, invent any service or
# skip the real user session.
sudo mkdir -p "$root/etc/conf.d"
if sudo grep -Eq '^[[:space:]]*rc_need=' "$root/etc/conf.d/lightdm" 2>/dev/null; then
    echo "FAIL: stock lightdm already defines rc_need; inspect and merge instead of overriding" >&2
    exit 1
fi
printf '\n# Wait for real desktop session services before graphical login.\nrc_need="hostname dbus elogind polkit"\n' |
    sudo tee -a "$root/etc/conf.d/lightdm" >/dev/null
sudo grep -Fqx 'rc_need="hostname dbus elogind polkit"' "$root/etc/conf.d/lightdm"
# The stock OpenRC supervisor otherwise drops the daemon's stderr, which
# the pre-fork LightDM session child inherits. Retain it for failed boots.
sudo install -d -m 0755 "$root/var/log/lightdm"
if ! sudo grep -Eq '^[[:space:]]*error_log=' "$root/etc/conf.d/lightdm"; then
    sudo install -m 0600 /dev/null "$root/var/log/lightdm/naseed-openrc-stderr.log"
    printf '%s\n' 'error_log="/var/log/lightdm/naseed-openrc-stderr.log"' |
        sudo tee -a "$root/etc/conf.d/lightdm" >/dev/null
fi
# OpenRC may mark the supervisor started even when its elogind child
# exits before acquiring login1. Preserve the *original daemon's* fatal
# message instead of replacing it, its service, or its activation policy.
# Keep logging local to this disposable fast image, not the cached APK tree.
if [ "${NAS_FAST_DESKTOP:-0}" = 1 ]; then
    test -x "$root/usr/bin/busctl"
    elogind_log=/var/log/naseed-elogind-stderr.log
    if sudo grep -Eq '^[[:space:]]*((export[[:space:]]+)?SYSTEMD_LOG_TARGET|error_log)=' \
        "$root/etc/conf.d/elogind" 2>/dev/null; then
        echo "FAIL: unexpected stock elogind log setting; not overriding it" >&2
        exit 1
    fi
    sudo install -m 0600 /dev/null "$root$elogind_log"
    printf '\n%s\n%s\n' 'export SYSTEMD_LOG_TARGET=console' \
        "error_log=\"$elogind_log\"" | sudo tee -a "$root/etc/conf.d/elogind" >/dev/null
fi
echo "PASS: unmodified Alpine LightDM ordered after original hostname/dbus/elogind/polkit"
echo "PASS: original Alpine OpenRC desktop session services staged"
sudo cat "$root/root/installed-package-manifest.txt" > "$work/packages.txt"
sudo cat "$root/etc/apk/world" > "$work/apk-world.txt"
test "$(wc -l < "$work/packages.txt")" -gt 100
# Exact upstream BusyBox and loader as an immutable rescue module only.
mkdir -p "$work/rescue/bin" "$work/rescue/lib"
sudo cat "$root/bin/busybox" > "$work/rescue/bin/busybox"
sudo cat "$root/lib/ld-musl-$arch.so.1" > "$work/rescue/lib/ld-musl-$arch.so.1"
chmod 755 "$work/rescue/bin/busybox" "$work/rescue/lib/ld-musl-$arch.so.1"
(cd "$work/rescue" && find . -print | LC_ALL=C sort | cpio -o -H newc --quiet --owner=0:0) > "$work/rescue.cpio"
disk="$work/root.ext4"
rm -f "$disk"
truncate -s 3072M "$disk"
sudo mkfs.ext4 -q -F -t ext4 -b 4096 -O '^metadata_csum,^64bit' -d "$root" "$disk"
e2fsck -fn "$disk"
if [ "$arch" = x86_64 ]; then
    out="$work/kernel"
    make ARCH=x86_64 OUT="$out" NAS_ENABLE_LWEXT4=1 NAS_ENABLE_VIRTIO_BLK=1 \
        NAS_EXPERIMENT_READY_STREAM_BURST="$stream_burst" \
        NAS_EXPERIMENT_ALPINE_VIRGL_COPY_SCANOUT="$virgl_copy" \
        NAS_EXPERIMENT_READY_STREAM_LATENCY="$stream_latency" \
        NAS_DIAG_ALPINE_XFWM_WAIT="$xfwm_wait" \
        NAS_ENABLE_M191_ALPINE_ROOT=1 NAS_ENABLE_VIRTIO_GPU=1 NAS_ENABLE_VIRTIO_INPUT=1 \
        NAS_EXPERIMENT_TGOS_DRM_FFI=1 NAS_EXPERIMENT_TGOS_GPU_OWNER=1 \
        NAS_ENABLE_M253_NONROOT_DAC=1 NAS_M253_DAC_ENFORCEMENT_COMPLETE=1 iso
    if [ "$xfwm_wait" = 1 ]; then
        strings "$out/kernel.elf" | grep -Fq '[ALPINE XFWM WAIT]' ||
            { echo "xfwm wait diagnostic missing from the real boot kernel" >&2; exit 2; }
    fi
    nm "$out/kernel.elf" > "$out/stream-latency-symbols.txt"
    if [ "$stream_latency" = 1 ]; then
        grep -Eq '[[:space:]]nas_sched_stream_pick$' "$out/stream-latency-symbols.txt" ||
            { echo "requested stream scheduling missing from the real boot kernel" >&2; exit 2; }
    elif grep -Eq '[[:space:]]nas_sched_stream_pick$' "$out/stream-latency-symbols.txt"; then
        echo "unexpected stream policy in the control boot kernel" >&2
        exit 2
    fi
    strings "$out/kernel.elf" > "$out/stream-burst-strings.txt"
    burst_marker='[SCHED STREAM BURST] consecutive expedited native handoff pid='
    if [ "$stream_burst" = 1 ]; then
        grep -Fq "$burst_marker" "$out/stream-burst-strings.txt" ||
            { echo "requested bounded stream burst missing from the real boot kernel" >&2; exit 2; }
    elif grep -Fq "$burst_marker" "$out/stream-burst-strings.txt"; then
        echo "unexpected stream burst marker in nonburst boot kernel" >&2
        exit 2
    fi
    virgl_copy_marker='[KMS VIRGL COPY SCANOUT] real framebuffer presented'
    if [ "$virgl_copy" = 1 ]; then
        grep -Fq "$virgl_copy_marker" "$out/stream-burst-strings.txt" ||
            { echo "requested VirGL copy unavailable in boot kernel" >&2; exit 2; }
    elif grep -Fq "$virgl_copy_marker" "$out/stream-burst-strings.txt"; then
        echo "unexpected VirGL copy in the direct scanout control" >&2
        exit 2
    fi
    cp "$work/rescue.cpio" "$out/iso/boot/rootfs.cpio"
    printf 'timeout: 0\n/NaSeed\n    protocol: limine\n    path: boot():/boot/kernel\n    cmdline: naseed.argv=/sbin/init\n    module_path: boot():/boot/rootfs.cpio\n' > "$out/iso/boot/limine/limine.conf"
    xorriso -as mkisofs -R -r -J --efi-boot boot/limine/limine-uefi-cd.bin \
        --efi-boot-part --efi-boot-image -o "$work/boot.iso" "$out/iso"
    # Match the proven M191 x86 partition layout.
    # Must be a fresh sparse file. The following dd skips zero-filled blocks;
    # retaining a previous disk would leave stale ext4 bytes behind the holes.
    rm -f "$work/root.img"
    truncate -s 3074M "$work/root.img"
    printf 'label: dos\nunit: sectors\n\nstart=4096, type=83\n' | sfdisk "$work/root.img"
    dd if="$disk" of="$work/root.img" bs=1M seek=2 conv=notrunc,sparse,fsync status=none
else
    make ARCH="$arch" kernel
    sh tests/native-boot.sh "$arch"
    NAS_ENABLE_LWEXT4=1 NAS_ENABLE_VIRTIO_BLK=1 NAS_ENABLE_VIRTIO_INPUT=1 \
    NAS_ENABLE_VIRTIO_GPU=1 NAS_ENABLE_M191_ALPINE_ROOT=1 NAS_M241_PLATFORM_POWERDOWN=1 \
    NAS_EXPERIMENT_TGOS_DRM_FFI=1 NAS_EXPERIMENT_TGOS_GPU_OWNER=1 \
    NAS_ENABLE_M253_NONROOT_DAC=1 NAS_M253_DAC_ENFORCEMENT_COMPLETE=1 make ARCH="$arch" kernel
    cp "build/native-boot/$arch/efi.img" "$work/boot-efi.img"
    mcopy -o -i "$work/boot-efi.img" "build/port-$arch/full/kernel.elf" ::/boot/kernel
    if [ "$riscv_defaults_ab" != off ]; then
        for sample in "build/port-$arch/full/kernel.elf" "$work/packages.txt" "$work/apk-world.txt"; do
            printf 'ALPINE_RISCV_BUILD sample=%s sha256=%s\n' "$(basename "$sample")" \
                "$(sha256sum "$sample" | cut -d ' ' -f 1)"
        done >> "$work/xfwm-riscv-provenance.txt"
    fi
    mcopy -i "$work/boot-efi.img" "$work/rescue.cpio" ::/boot/rescue.cpio
    printf 'timeout: 0\n/NaSeed\n    protocol: limine\n    path: boot():/boot/kernel\n    cmdline: naseed.realtime=%s naseed.argv=/sbin/init\n    module_path: boot():/boot/rescue.cpio\n    dtb_path: boot():/boot/qemu-virt.dtb\n' "$(date -u +%s)" > "$work/limine.conf"
    mcopy -o -i "$work/boot-efi.img" "$work/limine.conf" ::/boot/limine/limine.conf
fi
# The default full acceptance always performs both original Alpine boots.
# NAS_FAST_DESKTOP=1 is a SEPARATE x86-only developer lane: it still boots
# the genuine distro, checks real userland and desktop pixels, then ends
# after a clean first shutdown; dirty-disk persistence is final-lane only.
# Both original Alpine boots always run: a compositor failure on the first
# boot cannot conceal APK/GCC/Git/SQLite persistence on the second.
# Retain the failure verdict and never repair a dirty ext4 behind QEMU.
failed=0
for phase in install reboot; do
    if LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
      xvfb-run -a -s "-screen 0 1280x800x24 +extension GLX" \
      env NAS_ENABLE_M253_PROBE=1 NAS_ALPINE_XFWM_BOOTSTRAP_DEFAULTS="$bootstrap_defaults" python3 tests/full-alpine-boot.py "$arch" "$work" "$phase"; then
        if [ "$xfwm_source_ab" != off ]; then
            echo "DIAGNOSTIC PASS: $arch $phase Alpine rebuilt XFWM $xfwm_source_ab"
        elif [ "$virgl_copy" = 1 ]; then
            echo "DIAGNOSTIC PASS: $arch $phase Alpine actual VirGL copy scanout"
        elif [ "$bootstrap_defaults" = 1 ]; then
            echo "DIAGNOSTIC PASS: $arch $phase Alpine identical vendor defaults prefilled"
        elif [ "$xfwm_compositor" != stock ]; then
            echo "DIAGNOSTIC PASS: $arch $phase Alpine $xfwm_compositor comparison"
        else
            echo "PASS: $arch $phase full original Alpine guest acceptance"
        fi
    else
        if [ "$bootstrap_defaults" = 1 ]; then
            echo "DIAGNOSTIC FAIL: $arch $phase Alpine identical vendor defaults prefilled" >&2
        elif [ "$xfwm_compositor" != stock ]; then
            echo "DIAGNOSTIC FAIL: $arch $phase Alpine $xfwm_compositor comparison" >&2
        else
            echo "FAIL: $arch $phase full original Alpine guest acceptance" >&2
        fi
        failed=1
    fi
    if [ "${NAS_FAST_DESKTOP:-0}" = 1 ]; then
        # The guest test has already required actual desktop+Thunar pixels,
        # a real Alpine poweroff and ext4 unmount; no stale reboot checks.
        echo "FAST_DESKTOP_RESULT: $arch $phase exit=$failed"
        break
    fi
    if [ "$arch" = x86_64 ]; then
        dd if="$work/root.img" of="$disk" bs=1M skip=2 status=none
    fi
    e2fsck -fn "$disk"
    if debugfs -R 'cat /root/full-rootfs-result.txt' "$disk" \
        > "$work/result-$phase.txt" 2> "$work/result-$phase.stderr" \
       && test "$(cat "$work/result-$phase.txt")" = 'native installed Alpine'; then
        echo "PASS: $arch $phase real guest C program persisted on ext4"
    else
        echo "FAIL: $arch $phase original C program persistence" >&2
        failed=1
    fi
    # This branch is an explicit fail-fast root-cause experiment. Production
    # acceptance continues to test BOTH boots; a failed first boot here
    # deliberately stops before spending another VM boot on the same error.
    if [ "${NAS_KMS_DIAG_FIRST_BOOT:-0}" = 1 ] && [ "$failed" != 0 ]; then
        break
    fi
done
test "$failed" -eq 0
if [ "$xfwm_source_ab" != off ]; then
    echo "DIAGNOSTIC PASS: $arch Alpine rebuilt XFWM $xfwm_source_ab, real pixels and clean shutdown"
elif [ "$virgl_copy" = 1 ]; then
    echo "DIAGNOSTIC PASS: $arch Alpine actual VirGL copy scanout, real pixels and clean shutdown"
elif [ "$host_display_ab" = 1 ]; then
    echo "DIAGNOSTIC PASS: $arch Alpine host frontend=$host_display, real pixels and clean shutdown"
elif [ "$bootstrap_defaults" = 1 ]; then
    echo "DIAGNOSTIC PASS: $arch Alpine Xfce identical vendor defaults prefilled, real pixels and clean shutdown"
elif [ "$xfwm_compositor" != stock ]; then
    echo "DIAGNOSTIC PASS: $arch Alpine Xfce $xfwm_compositor, real pixels and clean shutdown"
elif [ "${NAS_FAST_DESKTOP:-0}" = 1 ]; then
    echo "PASS: $arch FAST original Alpine Xfce, Thunar, real VirGL pixels, clean shutdown"
else
    echo "PASS: $arch installed Alpine complete profile booted, apk/desktop/toolchain and reboot verified"
fi
