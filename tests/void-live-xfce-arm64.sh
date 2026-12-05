#!/usr/bin/env bash
# Boot the publisher-built ARM64 Void musl Xfce rootfs with native NaSeed.
# This is independent of the proven x86 lane; same publisher, same fail-closed GUI gates.
# Baseline boot uses only the publisher rootfs and no xbps provisioning.
# An explicit VOID_ARM64_VENDOR_MESA_AB=1 runs a SEPARATE diagnostic variant
# adding a real, authenticated Void package to a disposable copy. It must
# never be reported as passing the unchanged original Live image.
set -Eeuo pipefail
arch="${1:-aarch64}"
test "$arch" = aarch64 || { echo "ARM64 Void lane requires aarch64"; exit 2; }
xfwm_defaults_mode=${VOID_ARM64_XFWM_DEFAULTS_AB:-off}
case "$xfwm_defaults_mode" in
    off) ;;
    control|seed)
        # This control is meaningful only with the common explicit
        # compositor/vblank preferences and the same minimal observer.
        if [ "${VOID_ARM64_XFWM_VBLANK_AB:-}" != off ] ||
           [ "${VOID_ARM64_XFWM_COMPOSITOR_AB:-}" != on ] ||
           [ "${NAS_DIAG_VOID_XFWM_WAIT:-0}" != 1 ] ||
           [ "${VOID_ARM64_WM_STALL_SNAPSHOT_AB:-0}" != 0 ]; then
            echo 'Void XFWM defaults A/B requires its identical compositor and observer controls' >&2
            exit 2
        fi ;;
    *) echo 'invalid VOID_ARM64_XFWM_DEFAULTS_AB' >&2; exit 2 ;;
esac
work="$PWD/build/void-xfce/$arch"
mkdir -p "$work"
date=20250202
iso="void-live-aarch64-musl-${date}-xfce.iso"
url="https://repo-default.voidlinux.org/live/$date"
if ! test -s "$work/$iso"; then
    curl --fail --location --retry 3 --output "$work/$iso" "$url/$iso"
fi
curl --fail --location --retry 3 --output "$work/sha256sum.txt" "$url/sha256sum.txt"
# The publisher uses BSD-style SHA256 lines:
# SHA256 (void-live-x86_64-musl-20250202-xfce.iso) = <digest>
# Pin the independently reviewed release digest, not merely a co-downloaded
# manifest, and verify both the upstream manifest and the ISO bytes.
expected=a40556aa54416ef5f31ecd0666ec64e6634620a9473e540e6b3d276237ad8634
manifest=$(awk -v name="$iso" '$1 == "SHA256" && $2 == "(" name ")" && $3 == "=" {print $4}' "$work/sha256sum.txt")
test "$manifest" = "$expected" || { echo "FAIL: official Void manifest digest differs"; exit 1; }
actual=$(sha256sum "$work/$iso" | awk '{print $1}')
test "$actual" = "$expected" || { echo "FAIL: downloaded Void ISO hash mismatch"; exit 1; }
echo "VOID_VENDOR_ISO_SHA256_PASS: $iso"
# Official void-mklive has /LiveOS/squashfs.img -> LiveOS/rootfs.img (ext3).
# Only its published root is used; no package manager provisioning.
rm -f "$work/squashfs.img" "$work/original-rootfs.img"
xorriso -osirrox on -indev "$work/$iso" -extract /LiveOS/squashfs.img "$work/squashfs.img"
# Inspect the real publisher image, rather than guessing a squashfs -cat
# glob. The first CI proved the ISO is authentic but reported:
# "cat: no matches for /LiveOS/rootfs.img". Extract the complete squashfs
# tree once, then locate the exact original ext3 filesystem file by name.
echo "VOID_VENDOR_SQUASHFS_LIST_BEGIN"
unsquashfs -ll "$work/squashfs.img" | head -80
echo "VOID_VENDOR_SQUASHFS_LIST_END"
rm -rf "$work/extracted-squashfs"
unsquashfs -processors 2 -d "$work/extracted-squashfs" "$work/squashfs.img"
# The pinned 20250202 official image calls it LiveOS/ext3fs.img.
# Keep rootfs.img as a future publisher-compatible fallback.
rootfs_source=$(find "$work/extracted-squashfs" -type f \( -name ext3fs.img -o -name rootfs.img \) -print -quit)
if test -z "$rootfs_source"; then
    echo "FAIL: official Void SquashFS contains no ext3fs.img or rootfs.img" >&2
    find "$work/extracted-squashfs" -maxdepth 5 -type f -print | head -80 >&2
    exit 1
fi
echo "VOID_VENDOR_SQUASHFS_ROOTFS_FOUND: ${rootfs_source#"$work/extracted-squashfs"/}"
mv "$rootfs_source" "$work/original-rootfs.img"
rm -rf "$work/extracted-squashfs" "$work/squashfs.img"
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
if [ "$xfwm_defaults_mode" != off ]; then
    # Read only the actual verified ISO's installed-package database,
    # executable, and shipped defaults before any user/package staging.
    xfwm_provenance=$(sudo python3 tests/full-alpine-xfwm-bootstrap-defaults.py "$root" --void verify)
    printf 'VOID_ARM64_XFWM_ISO_PACKAGE %s\n' "$xfwm_provenance"
fi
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
# Void's Live initramfs supplies live-specific users and boot services.
# Starting the vendor rootfs DIRECTLY with NaSeed skips that initramfs.
# The hosted x86-64 runner cannot chroot into ARM64 binaries natively.
# Use QEMU user-mode only for preparing the disposable publisher rootfs,
# then REMOVE the host emulator before the real NaSeed ARM guest boots.
test -x /usr/bin/qemu-aarch64-static || { echo "FAIL: qemu-user-static missing"; exit 1; }
sudo install -m 0755 /usr/bin/qemu-aarch64-static "$root/usr/bin/qemu-aarch64-static"
# Supply only the missing normal installed-system account / serial console /
# LightDM seat configuration. All vendor packages and runit/LightDM binaries
# remain untouched. This is explicit installation metadata, not a kernel shim.
if ! sudo grep -q '^anon:' "$root/etc/passwd"; then
    test -x "$root/usr/sbin/useradd" || test -x "$root/sbin/useradd" || {
        echo "FAIL: vendor shadow useradd missing; cannot provision normal login"; exit 1;
    }
    sudo chroot "$root" /usr/bin/qemu-aarch64-static /usr/sbin/useradd -m -s /bin/sh anon
fi
sudo grep -q '^anon:' "$root/etc/passwd"
for group in video input audio wheel; do
    if sudo grep -q "^$group:" "$root/etc/group"; then
        sudo chroot "$root" /usr/bin/qemu-aarch64-static /usr/sbin/usermod -aG "$group" anon
    fi
done
# Restore the published Void Live initramfs user setup that direct NaSeed
# rootfs boot intentionally skipped. Source: void-linux/void-mklive,
# dracut/vmklive/adduser.sh at 624cf964 (the actual 2025 implementation).
# This is official per-user/PolicyKit installation metadata, not a patched
# desktop executable, new GPU driver or an invented desktop configuration.
sudo mkdir -p "$root/etc/default"
printf '%s\n' 'USERNAME=anon' | sudo tee "$root/etc/default/live.conf" >/dev/null
sudo chmod 0644 "$root/etc/default/live.conf"
if test -d "$root/etc/polkit-1"; then
    sudo mkdir -p "$root/etc/polkit-1/rules.d"
    printf '%s\n' \
        'polkit.addAdminRule(function(action, subject) {' \
        '    return ["unix-group:wheel"];' \
        '});' \
        '' \
        'polkit.addRule(function(action, subject) {' \
        '    if (subject.isInGroup("wheel")) {' \
        '        return polkit.Result.YES;' \
        '    }' \
        '});' |
        sudo tee "$root/etc/polkit-1/rules.d/void-live.rules" >/dev/null
    sudo chroot "$root" /usr/bin/qemu-aarch64-static /usr/bin/chown polkitd:polkitd /etc/polkit-1/rules.d/void-live.rules
    sudo chmod 0644 "$root/etc/polkit-1/rules.d/void-live.rules"
fi
# The public upstream Live account uses "voidlinux" in its disposable image.
# Root's independent CI lab password remains unchanged below.
printf 'anon:voidlinux\n' | sudo chroot "$root" /usr/bin/qemu-aarch64-static /usr/bin/chpasswd
echo VOID_OFFICIAL_LIVE_ACCOUNT_AND_POLKIT_CONFIG_PASS

# Manufacturer-package diagnostic A/B. The original 2025 Void Xfce Live
# ISO was checksum-verified above. Void's own mkiso.sh includes mesa-dri
# for xfce-wayland, but NOT ordinary xfce. ARM64 Xorg reports missing
# /usr/lib64/dri/swrast_dri.so, eglGetDisplay() failed, and glamor failed.
# This explicit optional variant installs ONLY an official distribution
# package through Void's normal authenticated XBPS, after ISO verification.
# It does not replace vendor Xorg/Xfce/LightDM or any NaSeed driver. Never
# claim that the augmented rootfs is byte-for-byte the publisher's image.
if test "${VOID_ARM64_VENDOR_MESA_AB:-0}" = 1; then
    echo VOID_ARM64_VENDOR_MESA_AB_BEGIN official-xbps-mesa-dri
    test -x "$root/usr/bin/xbps-install" || {
        echo "VOID_ARM64_VENDOR_MESA_AB_FAIL: missing original xbps-install";exit 1;
    }
    sudo rm -f "$root/etc/resolv.conf"
    sudo install -m 0644 /etc/resolv.conf "$root/etc/resolv.conf"
    # Original package manager performs XBPS repository signature checks.
    # Do not set unsigned repository/verification bypass switches.
    # The signed rolling repository requires the 2025 ISO's XBPS to first
    # update itself (xbps-install exits 16 otherwise). This is part of the
    # explicit vendor-package A/B, never of the pristine-image baseline.
    sudo chroot "$root" /usr/bin/qemu-aarch64-static /usr/bin/xbps-install \
         -S -y -R https://repo-default.voidlinux.org/current/aarch64 -u xbps
    sudo chroot "$root" /usr/bin/qemu-aarch64-static /usr/bin/xbps-install \
         -S -y -R https://repo-default.voidlinux.org/current/aarch64 mesa-dri mesa-demos
    if ! sudo test -e "$root/usr/lib64/dri/swrast_dri.so"; then
        echo "VOID_ARM64_VENDOR_MESA_AB_FAIL: signed vendor mesa-dri still lacks swrast_dri.so"
        exit 1
    fi
    # The pinned 2025 Void Xfce ISO includes Wayland <1.24. Real musl
    # dynamic-link audit on standard Linux proved that official Mesa 26.2.8
    # cannot resolve wl_display_dispatch_queue_timeout/wl_fixes_interface.
    # An in-place XBPS update is blocked by the 2025 ISO's pre-existing
    # unrelated libavcodec6/libheif dependency graph. Do NOT bypass XBPS
    # signature/shlib checks, mutate that dependency graph, or patch Mesa.
    # Instead install the authentic signed Wayland package in a clean
    # disposable XBPS root; provide only its ABI-compatible client library
    # through an explicit A/B LD_LIBRARY_PATH, leaving vendor binaries intact.
    echo VOID_ARM64_VENDOR_WAYLAND_ABI_REPAIR_BEGIN
    stage_rel=/var/tmp/naseed-signed-wayland-stage
    stage="$root$stage_rel"
    overlay_rel=/usr/local/lib/naseed-wayland-ab
    overlay="$root$overlay_rel"
    sudo mkdir -p "$stage/var/db/xbps/keys" "$overlay"
    test -d "$root/var/db/xbps/keys" || {
        echo VOID_ARM64_VENDOR_WAYLAND_ABI_REPAIR_FAIL: missing official trust keys >&2; exit 1;
    }
    sudo cp -a "$root/var/db/xbps/keys/." "$stage/var/db/xbps/keys/"
    # XBPS in an EMPTY root otherwise guesses aarch64/glibc from uname,
    # even though our signed publisher image is aarch64-musl. Pin the
    # architecture explicitly as required by the official Void chroot guide.
    sudo chroot "$root" /usr/bin/qemu-aarch64-static \
         -E XBPS_ARCH=aarch64-musl /usr/bin/xbps-install \
         -S -y -R https://repo-default.voidlinux.org/current/aarch64 \
         -r "$stage_rel" wayland
    test -e "$stage/usr/lib/libwayland-client.so.0" || {
        echo VOID_ARM64_VENDOR_WAYLAND_ABI_REPAIR_FAIL: signed package missing library >&2; exit 1;
    }
    sudo cp -a "$stage/usr/lib/libwayland-client.so.0"* "$overlay/"
    sudo rm -rf "$stage"
    for symbol in wl_display_dispatch_queue_timeout wl_fixes_interface; do
        if ! readelf -Ws "$overlay/libwayland-client.so.0" |
            grep -F " $symbol" >/dev/null; then
            echo "VOID_ARM64_VENDOR_WAYLAND_ABI_REPAIR_FAIL: unresolved $symbol" >&2
            exit 1
        fi
    done
    echo VOID_ARM64_SIGNED_WAYLAND_ABI_OVERLAY_PASS
    # Fail before any kernel build if even the explicit authentic loader
    # overlay cannot resolve all the Mesa EGL vendor relocations.
    vendor_link_audit=$(sudo timeout 30 chroot "$root" /usr/bin/qemu-aarch64-static \
        -E LD_LIBRARY_PATH="$overlay_rel" \
        /lib/ld-musl-aarch64.so.1 --list /usr/lib/libEGL_mesa.so.0 2>&1)
    if printf '%s\n' "$vendor_link_audit" | grep -F 'Error relocating' >/dev/null; then
        printf '%s\n' "$vendor_link_audit" >&2
        echo VOID_ARM64_VENDOR_MESA_LINK_ABI_FAIL >&2
        exit 1
    fi
    echo VOID_ARM64_VENDOR_MESA_LINK_ABI_PASS
    echo VOID_ARM64_VENDOR_MESA_AB_PASS signed-distribution-mesa-dri-swrast
else
    echo VOID_ARM64_PUBLISHER_ORIGINAL_PACKAGE_SET_PASS no-xbps-provisioning
fi
# This is the same supported LightDM configuration as a real installed Void
# desktop with one tty. It checks genuine Xorg/xfwm4, not just the greeter.
sudo mkdir -p "$root/etc/lightdm/lightdm.conf.d"
printf '%s\n' '[LightDM]' 'minimum-vt=1' '' '[Seat:*]' \
    'autologin-user=anon' 'autologin-user-timeout=0' 'user-session=xfce' |
    sudo tee "$root/etc/lightdm/lightdm.conf.d/90-naseed-ci.conf" >/dev/null
# Precise EGL/GBM failure diagnostics, only on the independently marked
# official-package A/B rootfs. No Xorg, LightDM, Mesa, or DRM executable is
# substituted. Run the same genuine Xfce process and the same pixel gate.
if test "${VOID_ARM64_VENDOR_MESA_AB:-0}" = 1; then
    echo VOID_ARM64_MESA_DRI_INVENTORY_BEGIN
    sudo find "$root/usr/lib" "$root/usr/lib64" -maxdepth 3 \
         \( -name '*_dri.so' -o -name 'libEGL*.so*' -o -name 'libgbm*.so*' \) \
         -printf '%p -> %l\n' 2>/dev/null | head -85 || :
    echo VOID_ARM64_MESA_DRI_INVENTORY_END
    vendor_json="$root/usr/share/glvnd/egl_vendor.d/50_mesa.json"
    if ! sudo test -s "$vendor_json"; then
        echo VOID_ARM64_EGL_VENDOR_JSON_MISSING: official Mesa GLVND discovery file absent
        sudo find "$root/usr/share" -path '*/egl_vendor.d/*' -print || :
        exit 1
    fi
    echo VOID_ARM64_EGL_VENDOR_JSON_PRESENT
    sudo cat "$vendor_json"
    if ! sudo test -x "$root/usr/bin/eglinfo"; then
        echo "VOID_ARM64_EGL_PROBE_MISSING: official mesa-demos must include eglinfo"
        exit 1
    fi
    # Guest-only forensic mark. The observer uses the original vendor EGL
    # tool; success criteria remain the real Xfce desktop and GPU pixels.
    sudo touch "$root/etc/naseed-arm64-mesa-egl-probe"
    # Distinguish a broken Void musl Mesa/GLVND userland from NaSeed's own
    # kernel ABI *before* a 10-minute native TCG boot. Run the authentic
    # signed AArch64 eglinfo under Linux qemu-user with the same verified
    # ISO-derived rootfs and the official GLVND JSON. EGL surfaceless
    # requires no fake NaSeed GPU or host DRM node.
    echo VOID_ARM64_HOST_MESA_EGL_PREFLIGHT_BEGIN
    if sudo env EGL_LOG_LEVEL=debug LIBGL_DEBUG=verbose \
        __EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json \
        timeout 40 chroot "$root" /usr/bin/qemu-aarch64-static \
        -E LD_LIBRARY_PATH=/usr/local/lib/naseed-wayland-ab \
        /usr/bin/eglinfo -p surfaceless > "$work/host-egl-preflight.log" 2>&1; then
        preflight_rc=0
    else
        preflight_rc=$?
    fi
    head -100 "$work/host-egl-preflight.log"
    echo "VOID_ARM64_HOST_MESA_EGL_PREFLIGHT_END rc=$preflight_rc"
    if test "${VOID_ARM64_MESA_PREFLIGHT_ONLY:-0}" = 1; then
        # Dedicated short CI lane: no guest GPU and no unrelated full kernel
        # compilation. This *only* verifies vendor EGL can initialize on a
        # conventional Linux host using the same signed ARM64 Void packages.
        echo "VOID_ARM64_HOST_MESA_EGL_FAST_DIAGNOSTIC_DONE rc=$preflight_rc"
        # QEMU's authentic Linux guest-syscall trace identifies which
        # library or vendor JSON GLVND actually tries to open. The original
        # EGL failure occurs in under a second, so this is far cheaper than
        # running the entire desktop to reproduce a userspace loader error.
        sudo chroot "$root" /usr/bin/qemu-aarch64-static -strace \
            -E LD_LIBRARY_PATH=/usr/local/lib/naseed-wayland-ab \
            /usr/bin/eglinfo -p surfaceless \
            >"$work/host-egl-qemu-syscalls.log" 2>&1 || :
        echo VOID_ARM64_EGL_QEMU_SYSCALL_TRACE_BEGIN
        grep -E 'libEGL|egl_vendor|libgbm|libdrm|libgallium|libGLdispatch|libglapi|/etc/ld|ENOENT|EINVAL|dlopen|openat|faccessat' \
             "$work/host-egl-qemu-syscalls.log" | tail -125 || :
        echo VOID_ARM64_EGL_QEMU_SYSCALL_TRACE_END
        echo VOID_ARM64_EGL_MESA_ELF_DEPS_BEGIN
        readelf -d "$root/usr/lib/libEGL_mesa.so.0" 2>&1 |
            grep -E 'NEEDED|RPATH|RUNPATH|SONAME' || :
        readelf -d "$root/usr/lib/libEGL.so.1" 2>&1 |
            grep -E 'NEEDED|RPATH|RUNPATH|SONAME' || :
        echo VOID_ARM64_EGL_MESA_ELF_DEPS_END
        # musl's own dynamic loader diagnoses unresolved symbols and missing
        # dependencies that GLVND swallows when dlopen(vendor) fails. Run it
        # against the exact publisher-root + authenticated Mesa binaries,
        # entirely outside NaSeed, before touching GPU kernel code.
        echo VOID_ARM64_MUSL_DYNAMIC_LINK_AUDIT_BEGIN
        for elf in /usr/lib/libEGL_mesa.so.0 /usr/lib/libgallium-26.2.8.so /usr/bin/eglinfo; do
            echo "VOID_ARM64_MUSL_LINK_CHECK: $elf"
            sudo timeout 30 chroot "$root" /usr/bin/qemu-aarch64-static \
                -E LD_LIBRARY_PATH=/usr/local/lib/naseed-wayland-ab \
                /lib/ld-musl-aarch64.so.1 --list "$elf" 2>&1 | tail -75 || :
        done
        echo VOID_ARM64_MUSL_DYNAMIC_LINK_AUDIT_END
        echo VOID_ARM64_EGL_LAST_SYSCALLS_BEGIN
        tail -95 "$work/host-egl-qemu-syscalls.log" || :
        echo VOID_ARM64_EGL_LAST_SYSCALLS_END
        exit "$preflight_rc"
    fi
    # For this vendor-only A/B, bypass GLVND's implicit filesystem vendor
    # enumeration using GLVND's own documented explicit filename override.
    # This exercises the untouched official Mesa EGL vendor binary directly,
    # NOT a software renderer substitute, a patched Xorg, or fake GPU.
    lightdm_run="$root/etc/sv/lightdm/run"
    test -f "$lightdm_run" || {
        echo "FAIL: original LightDM run script missing for EGL diagnostics";exit 1;
    }
    # Environment variables are upstream-supported Mesa diagnostics. The
    # vendor LightDM run-script command and all user binaries stay untouched.
    sudo sed -i '2i export LD_LIBRARY_PATH=/usr/local/lib/naseed-wayland-ab' "$lightdm_run"
    sudo sed -i '2i export EGL_LOG_LEVEL=debug LIBGL_DEBUG=verbose __EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json' "$lightdm_run"
    echo VOID_ARM64_EGL_VENDOR_EXPLICIT_AB_ENABLED
fi
test -L "$root/etc/runit/runsvdir/default/lightdm"
test -L "$root/etc/runit/runsvdir/default/dbus"
# A graphical virtual machine has one LightDM-owned VT; six stock gettys
# concurrently restarting on unconfigured text VTs starve the Xorg session.
# Disable these ENABLED-SERVICE SYMLINKS only, as a normal installed Void
# configuration. Keep original vendor service directories and binaries.
for vt in 1 2 3 4 5 6; do
    sudo rm -f "$root/etc/runit/runsvdir/default/agetty-tty$vt"
done
echo "VOID_GRAPHICAL_SEAT_CONFIG_PASS: stock LightDM owns the virtual terminals"
# Controlled A/B diagnostic only. Earlier unchanged-vendor-service CI
# observed chronyd exit/restart 221 times and NetworkManager 63 times in
# approximately six minutes. These do not own the graphical seat.
# Remove only enabled runsvdir links on the disposable TEST disk; preserve
# every original Void package, executable and service directory. This
# run cannot claim coverage of these two production services.
if [ "${VOID_DIAGNOSTIC_ISOLATE_SERVICE_STORM:-0}" = "1" ]; then
    for svc in chronyd NetworkManager; do
        test -L "$root/etc/runit/runsvdir/default/$svc" || {
            echo "FAIL: original Void enabled service absent: $svc"; exit 1;
        }
        test -x "$root/etc/sv/$svc/run" || {
            echo "FAIL: original Void service executable absent: $svc"; exit 1;
        }
        sudo rm "$root/etc/runit/runsvdir/default/$svc"
    done
    echo "VOID_DIAGNOSTIC_SERVICE_STORM_ISOLATED: chronyd and NetworkManager only, desktop pixel gate unchanged"
fi

# Capture actual daemon stderr WITHOUT replacing or disabling either
# publisher service. The original runit log/run scripts call Void's vlogger,
# whose documented -s option mirrors logged lines to stderr while still
# forwarding to syslog. Redirect only that copy to the real guest console.
# This disposable-image diagnostic does not alter chronyd, NetworkManager,
# their run scripts, args, libraries or startup state.
if [ "${VOID_DIAGNOSTIC_ISOLATE_SERVICE_STORM:-0}" != "1" ]; then
    # Void upstream's NetworkManager run script discards stdout/stderr:
    #   exec NetworkManager -n >/dev/null 2>&1
    # For this disposable diagnostic disk ONLY, mirror that same unmodified
    # command's output to console. No command-line flag, ordering, executable,
    # runtime file or daemon service status is changed.
    nmrun="$root/etc/sv/NetworkManager/run"
    echo "VOID_DIAGNOSTIC_NM_STOCK_RUN_SCRIPT_BEGIN"
    sudo sed -n '1,30p' "$nmrun"
    echo "VOID_DIAGNOSTIC_NM_STOCK_RUN_SCRIPT_END"
    # The pinned Void ISO may differ from upstream's current package.
    # Detect the actual existing command, not one hardcoded whitespace
    # representation. Preserve its exact executable and all arguments.
    if sudo grep -Eq '^[[:space:]]*exec[[:space:]]+.*NetworkManager.*>[[:space:]]*/dev/null' "$nmrun"; then
        # Void 2025 has "exec NetworkManager -n > /dev/null 2>&1":
        # the space after > is important. Preserve -n and the command.
        sudo sed -i '/^[[:space:]]*exec[[:space:]]\+.*NetworkManager/ s#>[[:space:]]*/dev/null#>/dev/console#g' "$nmrun"
        sudo grep -Eq '^[[:space:]]*exec[[:space:]]+.*NetworkManager.*>[[:space:]]*/dev/console' "$nmrun" || {
            echo "FAIL: NM stderr diagnostic redirection was not installed"
            exit 1
        }
        echo "VOID_DIAGNOSTIC_NM_STDERR_SERIAL_MIRROR=1"
    else
        echo "VOID_DIAGNOSTIC_NM_RUN_REDIRECT_UNKNOWN"
    fi
    for svc in chronyd NetworkManager; do
        logrun="$root/etc/sv/$svc/log/run"
        if sudo test -f "$logrun" &&
           sudo grep -q 'vlogger ' "$logrun"; then
            sudo sed -i '/vlogger / {
                s/vlogger /vlogger -s /
                s|$| 2>/dev/console|
            }' "$logrun"
            echo "VOID_SERVICE_ORIGINAL_VLOGGER_SERIAL_MIRROR name=$svc"
        else
            echo "VOID_SERVICE_LOG_SCRIPT_UNEXPECTED name=$svc path=$logrun"
        fi
    done
fi

# Add only a diagnostic serial getty (original Void agetty) so the guest can
# reveal real runit/LightDM errors. Never replace init or session services.
agetty=/sbin/agetty
if ! test -x "$root/sbin/agetty"; then
    test -x "$root/usr/bin/agetty" || { echo "FAIL: vendor agetty missing"; exit 1; }
    agetty=/usr/bin/agetty
fi
sudo mkdir -p "$root/etc/sv/naseed-serial-observer" "$root/etc/runit/runsvdir/default"
printf '%s\n' '#!/bin/sh' "exec $agetty -L ttyAMA0 115200 vt100" |
    sudo tee "$root/etc/sv/naseed-serial-observer/run" >/dev/null
sudo chmod 0755 "$root/etc/sv/naseed-serial-observer/run"
sudo ln -sfn /etc/sv/naseed-serial-observer "$root/etc/runit/runsvdir/default/naseed-serial-observer"
# Insert an observer BEFORE original runsvdir, only for this test image.
# It runs original runsv once against an isolated disposable service and
# does not change upstream runit/Xorg/LightDM binaries or success gates.
sudo install -m 0755 tests/void-runit-diagnose.sh "$root/root/naseed-void-runit-diagnose.sh"
sudo test -f "$root/etc/runit/2"
sudo sed -i '2i /bin/sh /root/naseed-void-runit-diagnose.sh || :' "$root/etc/runit/2"
# Observe original LightDM/Xorg/Xfce even if agetty/login/PAM cannot
# acquire the physical serial terminal. This must not substitute for a
# service or turn an absent desktop into a synthetic PASS.
# Read-only X11 protocol inspector, built with the host's preinstalled Go.
# Pure static helper: does not alter original publisher Xorg/Xfce binaries.
GOTOOLCHAIN=local CGO_ENABLED=0 GOOS=linux GOARCH=arm64 \
  go build -trimpath -ldflags='-s -w' -o "$work/naseed-x11-window-probe" \
  tests/void-x11-window-probe.go
sudo mkdir -p "$root/usr/local/bin"
sudo install -m 0755 "$work/naseed-x11-window-probe" \
  "$root/usr/local/bin/naseed-x11-window-probe"
# Architecture-correct static ptrace sampler of genuine AArch64 Xfce
# threads. Unlike an existence-only check, capture where xfwm4 is blocked
# BEFORE and AFTER launching Thunar. Never patch the original desktop binaries
# or fake X11 windows. The existing observer already uses this optional tool.
GOTOOLCHAIN=local CGO_ENABLED=0 GOOS=linux GOARCH=arm64 \
  go build -trimpath -ldflags='-s -w' -o "$work/naseed-stall-snapshot" \
  tests/void-stall-snapshot-arm64.go
sudo install -m 0755 "$work/naseed-stall-snapshot" \
  "$root/usr/local/bin/naseed-stall-snapshot"
echo VOID_ARM64_PTRACE_DIAG_INSTALLED
sudo install -m 0755 tests/void-desktop-observer.sh "$root/root/naseed-void-desktop-observer.sh"
sudo sed -i '3i /bin/sh /root/naseed-void-desktop-observer.sh \&' "$root/etc/runit/2"
# Stage a deterministic lab password for the ORIGINAL Void login/PAM chain.
# Do not bypass agetty, login, or LightDM authentication.
printf 'root:naseed-ci-only\n' | sudo chroot "$root" /usr/bin/qemu-aarch64-static /usr/bin/chpasswd
# Controlled Xfwm4 compositor A/B: reports of real VirGL + Xfce black
# screens identify GLX-vblank as a separate failure from GPU rendering.
# Preserve the original xfwm4 binary, other publisher services and entire
# strict KMS+SDL visual gate. This is an explicitly MODIFIED user preference
# and must never be represented as pristine original Void acceptance.
if [ "${VOID_ARM64_XFWM_VBLANK_AB:-}" = xpresent ] || [ "${VOID_ARM64_XFWM_VBLANK_AB:-}" = off ]; then
    cfg="$root/home/anon/.config/xfce4/xfconf/xfce-perchannel-xml/xfwm4.xml"
    sudo mkdir -p "$(dirname "$cfg")"
    sudo python3 - "$cfg" "${VOID_ARM64_XFWM_VBLANK_AB}" "${VOID_ARM64_XFWM_COMPOSITOR_AB:-default}" <<'PY_XFWM_VBLANK'
import sys
import xml.etree.ElementTree as ET
from pathlib import Path
path=Path(sys.argv[1])
mode=sys.argv[2]
compositor=sys.argv[3]
assert mode in ("xpresent", "off")
assert compositor in ("default", "on", "off")
if path.exists():
    tree=ET.parse(path)
    channel=tree.getroot()
    if channel.tag!="channel" or channel.get("name")!="xfwm4":
        raise SystemExit("unexpected preexisting xfwm4 user channel; refuse overlay")
else:
    channel=ET.Element("channel", {"name":"xfwm4", "version":"1.0"})
    tree=ET.ElementTree(channel)
general=next((x for x in channel.findall("property")
              if x.get("name")=="general"),None)
if general is None:
    general=ET.SubElement(channel,"property",{"name":"general","type":"empty"})
vblank=next((x for x in general.findall("property")
             if x.get("name")=="vblank_mode"),None)
if vblank is None:
    vblank=ET.SubElement(general,"property",{"name":"vblank_mode"})
vblank.set("type","string")
vblank.set("value",mode)
# A/B only: disable xfwm4 compositing without changing the signed
# xfwm4 binary, Xorg, Mesa, KMS, services or screenshot pass criteria.
# This isolates compositor Damage/Present behaviour from basic X11 drawing.
if compositor in ("on", "off"):
    prop=next((x for x in general.findall("property")
               if x.get("name")=="use_compositing"),None)
    if prop is None:
        prop=ET.SubElement(general,"property",{"name":"use_compositing"})
    prop.set("type","bool")
    prop.set("value","true" if compositor=="on" else "false")
tree.write(path,encoding="utf-8",xml_declaration=True)
print(f"VOID_ARM64_XFWM_VBLANK_AB_FILE={mode}")
print(f"VOID_ARM64_XFWM_COMPOSITOR_AB_FILE={compositor}")
prop=next((x for x in general.findall("property")
           if x.get("name")=="use_compositing"), None)
print("VOID_ARM64_XFWM_COMPOSITOR_STAGED_VALUE="+
      (prop.get("value","missing") if prop is not None else "absent"))
PY_XFWM_VBLANK
    owner=$(stat -c '%u:%g' "$root/home/anon")
    sudo chown "$owner" "$root/home/anon/.config" \
        "$root/home/anon/.config/xfce4" \
        "$root/home/anon/.config/xfce4/xfconf" \
        "$root/home/anon/.config/xfce4/xfconf/xfce-perchannel-xml" "$cfg"
    sudo touch "$root/etc/naseed-arm64-xfwm-vblank-ab"
    echo "VOID_ARM64_XFWM_VBLANK_AB_STAGED=${VOID_ARM64_XFWM_VBLANK_AB}"
    echo "VOID_ARM64_XFWM_COMPOSITOR_AB_STAGED=${VOID_ARM64_XFWM_COMPOSITOR_AB:-default}"
fi
if [ "$xfwm_defaults_mode" != off ]; then
    # Only the seed leg writes absent settings in this throwaway home.
    # The helper rechecks the exact installed-package provenance, keeping
    # existing user and system choices (including the common settings above).
    result=$(sudo python3 tests/full-alpine-xfwm-bootstrap-defaults.py "$root" \
        --void "$xfwm_defaults_mode" --expected "$xfwm_provenance")
    printf '%s\n' "$result"
    if ! grep -Eq '^VOID_ARM64_XFWM_DEFAULTS_PROFILE action=(control|seed) missing=[1-9][0-9]* ' <<< "$result"; then
        echo 'Void XFWM defaults comparison has no absent settings to exercise' >&2
        exit 2
    fi
    echo "VOID_ARM64_XFWM_DEFAULTS_AB_DIAGNOSTIC=$xfwm_defaults_mode"
fi
# Single-variable, stock-vs-inhibited screensaver A/B against the same
# original Void binaries, session services, VirGL device and strict pixels.
# Only a disposable user's Xfconf saver preference changes in the
# inhibited lane; DPMS, xfce4-power-manager and Xorg stay untouched.
screen_idle_mode=${VOID_ARM64_SCREEN_IDLE_AB:-stock}
case "$screen_idle_mode" in
    stock)
        echo VOID_ARM64_SCREEN_IDLE_AB_STAGED=stock
        ;;
    inhibit)
        cfg="$root/home/anon/.config/xfce4/xfconf/xfce-perchannel-xml/xfce4-screensaver.xml"
        sudo mkdir -p "$(dirname "$cfg")"
        sudo python3 - "$cfg" <<'PY_SCREEN_IDLE_AB'
import sys
import xml.etree.ElementTree as ET
from pathlib import Path
path = Path(sys.argv[1])
if path.exists():
    tree = ET.parse(path)
    channel = tree.getroot()
    if channel.tag != "channel" or channel.get("name") != "xfce4-screensaver":
        raise SystemExit("unexpected original xfce4-screensaver Xfconf channel")
else:
    channel = ET.Element("channel", {"name": "xfce4-screensaver", "version": "1.0"})
    tree = ET.ElementTree(channel)
def child(parent, name, kind):
    found = next((x for x in parent.findall("property")
                  if x.get("name") == name), None)
    if found is None:
        found = ET.SubElement(parent, "property", {"name": name})
    found.set("type", kind)
    return found
saver = child(channel, "saver", "empty")
child(saver, "enabled", "bool").set("value", "false")
idle = child(saver, "idle-activation", "empty")
child(idle, "enabled", "bool").set("value", "false")
tree.write(path, encoding="utf-8", xml_declaration=True)
assert ET.parse(path).getroot().find("./property[@name='saver']/property[@name='enabled']").get("value") == "false"
assert ET.parse(path).getroot().find("./property[@name='saver']/property[@name='idle-activation']/property[@name='enabled']").get("value") == "false"
print("VOID_ARM64_SCREEN_IDLE_AB_XFCONF_VERIFIED=1")
PY_SCREEN_IDLE_AB
        owner=$(stat -c '%u:%g' "$root/home/anon")
        sudo chown "$owner" "$root/home/anon/.config" \
            "$root/home/anon/.config/xfce4" \
            "$root/home/anon/.config/xfce4/xfconf" \
            "$root/home/anon/.config/xfce4/xfconf/xfce-perchannel-xml" "$cfg"
        sudo touch "$root/etc/naseed-arm64-screen-idle-inhibited-ab"
        echo VOID_ARM64_SCREEN_IDLE_AB_STAGED=inhibit
        ;;
    *)
        echo "VOID_ARM64_SCREEN_IDLE_AB_INVALID=$screen_idle_mode" >&2
        exit 2
        ;;
esac

# Isolate the actual eudev event path from pure rule-engine workload.
# These are mutually exclusive, fail-closed diagnostic lanes on disposable
# publisher rootfs copies. Baseline 'none' is unchanged.
udev_diag_ab=${VOID_ARM64_UDEV_DIAG_AB:-none}
case "$udev_diag_ab" in
    none)
        echo VOID_ARM64_UDEV_DIAG_MODE_STAGED=none
        ;;
    trigger-only)
        sudo touch "$root/etc/naseed-arm64-udev-trigger-only"
        echo VOID_ARM64_UDEV_DIAG_MODE_STAGED=trigger-only
        ;;
    rules-only)
        sudo touch "$root/etc/naseed-arm64-udev-rules-only"
        echo VOID_ARM64_UDEV_DIAG_MODE_STAGED=rules-only
        ;;
    *)
        echo "VOID_ARM64_UDEV_DIAG_MODE_INVALID=$udev_diag_ab" >&2
        exit 2
        ;;
esac

# Extra guest diagnostics (udevadm trigger/settle/rules tests) are
# invasive to the genuine eudev event pipeline and expensive under TCG.
# Leave OFF for real-original-desktop baseline, opt in only when required.
if [ "${VOID_ARM64_UDEV_REPLAY_AB:-0}" = 1 ]; then
    sudo touch "$root/etc/naseed-arm64-input-replay-optin"
    echo VOID_ARM64_UDEV_REPLAY_OPTIN_STAGED=1
else
    echo VOID_ARM64_UDEV_REPLAY_OPTIN_STAGED=0
fi

# Controlled no-ptrace A/B: only the test observer's optional invasive
# thread snapshots are omitted. Stock Xfce, services, required filesystem
# and host GPU spatial-pixel acceptance stay completely unchanged.
if [ "${VOID_ARM64_NO_PTRACE_AB:-0}" = 1 ]; then
    sudo touch "$root/etc/naseed-arm64-observer-no-ptrace"
    echo VOID_ARM64_NO_PTRACE_AB_STAGED=1
fi
# Controlled lightweight-observer A/B: omit only optional vendor EGL probe
# and deep X11 window introspection during single-vCPU guest startup.
# Preserve original processes/services, verified filesystem I/O,
# and strictly measured host GPU screenshot/spatial acceptance.
if [ "${VOID_ARM64_LIGHT_OBSERVER_AB:-0}" = 1 ]; then
    sudo touch "$root/etc/naseed-arm64-observer-lightweight"
    echo VOID_ARM64_LIGHT_OBSERVER_AB_STAGED=1
fi
# Isolated passive X11 root event monitor: runs only on opt-in ARM64 CI.
# Original guest/Xfce binaries and strict GPU screenshot criteria are unchanged.
if [ "${VOID_ARM64_X11_EVENT_TRACE_AB:-0}" = 1 ]; then
    sudo touch "$root/etc/naseed-arm64-x11-event-trace"
    echo VOID_ARM64_X11_EVENT_TRACE_AB_STAGED=1
fi
if [ "${VOID_ARM64_WM_STALL_SNAPSHOT_AB:-0}" = 1 ]; then
    test "${VOID_ARM64_X11_EVENT_TRACE_AB:-0}" = 1 || {
        echo "ARM64 WM stall snapshot needs the existing authenticated X11 trace" >&2
        exit 2
    }
    sudo touch "$root/etc/naseed-arm64-wm-stall-snapshot"
    echo VOID_ARM64_WM_STALL_SNAPSHOT_AB_STAGED=1
fi
echo "VOID_VENDOR_XFCE_ROOTFS_PASS: publisher-provided Xfce, runit and LightDM intact"
# Keep a native ARM64 rescue BusyBox, not the host amd64 executable.
sudo rm -f "$root/usr/bin/qemu-aarch64-static"
sudo umount "$root"
mounted=0
# Native ARM64 path: use the publisher ext3 image without MBR conversion;
# its original filesystem contents are preserved. Reuse the already-proven
# ARM64 Limine/UEFI + VirtIO-MMIO GPU, block and input integration.
cp --sparse=always "$work/original-rootfs.img" "$work/root.ext4"
# Void's genuine Live image has no /bin/busybox. Keep the original Void
# userspace untouched. For Limine's separate recovery-only initrd, reuse
# the EXACT signed-release Alpine ARM64 BusyBox + musl-loader profile already
# used in the existing 3-ISA original-Alpine rootfs acceptance.
rescue_release=3.23.7
rescue_archive="alpine-minirootfs-${rescue_release}-aarch64.tar.gz"
rescue_url="https://dl-cdn.alpinelinux.org/alpine/v3.23/releases/aarch64"
curl -fLsS --retry 3 -o "$work/$rescue_archive" "$rescue_url/$rescue_archive"
curl -fLsS --retry 3 -o "$work/$rescue_archive.sha256" "$rescue_url/$rescue_archive.sha256"
(cd "$work" && sha256sum -c "$rescue_archive.sha256")
mkdir -p "$work/rescue-upstream" "$work/rescue/bin" "$work/rescue/lib"
tar -xzf "$work/$rescue_archive" -C "$work/rescue-upstream"
cat "$work/rescue-upstream/bin/busybox" > "$work/rescue/bin/busybox"
cat "$work/rescue-upstream/lib/ld-musl-aarch64.so.1" > "$work/rescue/lib/ld-musl-aarch64.so.1"
chmod 0755 "$work/rescue/bin/busybox" "$work/rescue/lib/ld-musl-aarch64.so.1"
rm -rf "$work/rescue-upstream"
echo VOID_ARM64_NATIVE_RESCUE_FROM_VERIFIED_ALPINE_PASS
(cd "$work/rescue" && find . -print | LC_ALL=C sort |
    cpio -o -H newc --quiet --owner=0:0) > "$work/rescue.cpio"
make ARCH=aarch64 kernel
sh tests/native-boot.sh aarch64
xfwm_wait_observer=${NAS_DIAG_VOID_XFWM_WAIT:-0}
case "$xfwm_wait_observer" in
    0|1) ;;
    *) echo 'NAS_DIAG_VOID_XFWM_WAIT must be 0 or 1' >&2; exit 2 ;;
esac
NAS_ENABLE_LWEXT4=1 NAS_ENABLE_VIRTIO_BLK=1 NAS_ENABLE_VIRTIO_INPUT=1 \
NAS_ENABLE_VIRTIO_GPU=1 NAS_ENABLE_M191_ALPINE_ROOT=1 NAS_M241_PLATFORM_POWERDOWN=1 \
NAS_EXPERIMENT_TGOS_DRM_FFI=1 NAS_EXPERIMENT_TGOS_GPU_OWNER=1 \
NAS_ENABLE_M253_NONROOT_DAC=1 NAS_M253_DAC_ENFORCEMENT_COMPLETE=1 \
NAS_DIAG_VOID_XFWM_WAIT="$xfwm_wait_observer" make ARCH=aarch64 kernel
kernel_elf=build/port-aarch64/full/kernel.elf
# Check the exact staged ELF, not only the requested setting. Keep this
# separate from the original/unchanged desktop pixel and process gates.
test -s "$kernel_elf"
compiled_observer=0
if LC_ALL=C grep -aFq '[VOID XFWM WAIT]' "$kernel_elf"; then
    compiled_observer=1
fi
if [ "$compiled_observer" != "$xfwm_wait_observer" ]; then
    echo "VOID_ARM64_KERNEL_XFWM_WAIT_OBSERVER_MISMATCH requested=$xfwm_wait_observer compiled=$compiled_observer" >&2
    exit 1
fi
echo "VOID_ARM64_KERNEL_XFWM_WAIT_OBSERVER=$compiled_observer"
compiled_rpc=0
if LC_ALL=C grep -aFq '/rpc_client_framed=' "$kernel_elf"; then
    compiled_rpc=1
fi
if [ "$compiled_rpc" != "$xfwm_wait_observer" ]; then
    echo "VOID_ARM64_KERNEL_X11_RPC_OBSERVER_MISMATCH requested=$xfwm_wait_observer compiled=$compiled_rpc" >&2
    exit 1
fi
echo "VOID_ARM64_KERNEL_X11_RPC_OBSERVER=$compiled_rpc"
cp "build/native-boot/aarch64/efi.img" "$work/boot-efi.img"
mcopy -o -i "$work/boot-efi.img" "$kernel_elf" ::/boot/kernel
mcopy -i "$work/boot-efi.img" "$work/rescue.cpio" ::/boot/rescue.cpio
printf 'timeout: 0\n/NaSeed\n    protocol: limine\n    path: boot():/boot/kernel\n    cmdline: naseed.realtime=%s naseed.argv=/sbin/init\n    module_path: boot():/boot/rescue.cpio\n    dtb_path: boot():/boot/qemu-virt.dtb\n' "$(date -u +%s)" > "$work/limine.conf"
mcopy -o -i "$work/boot-efi.img" "$work/limine.conf" ::/boot/limine/limine.conf
LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
xvfb-run -a -s "-screen 0 1280x800x24 +extension GLX" \
  python3 tests/void-live-xfce-arm64-boot.py "$work"
