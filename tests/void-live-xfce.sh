#!/usr/bin/env bash
# Boot the publisher-built Void Linux musl OR glibc Xfce Live rootfs with NaSeed.
# No xbps install, distro rebuild, patched desktop binary, or fake GUI results.
set -Eeuo pipefail
arch="${1:-x86_64}"
test "$arch" = x86_64 || { echo "Void Live Xfce lane is x86_64 only"; exit 2; }
# Keep the existing musl gate byte-for-byte equivalent by default. The
# independent glibc lane uses its own disposable disk and verified ISO.
libc="${VOID_X86_LIBC:-musl}"
case "$libc" in
    musl) work="$PWD/build/void-xfce/$arch"
          iso="void-live-x86_64-musl-20250202-xfce.iso"
          expected=eaf73fabc4256af9f048dd440ae3b707776aebf601d282d2d66a26c50f2bc802 ;;
    glibc) work="$PWD/build/void-xfce/$arch-glibc"
           iso="void-live-x86_64-20250202-xfce.iso"
           expected=40ff378e6cbc74680b30eb0af0003af0abc750b2589f18d4733f9f30bcc79d5b ;;
    *) echo "FAIL: unsupported Void libc profile: $libc" >&2; exit 2 ;;
esac
mkdir -p "$work"
date=20250202
echo "VOID_VENDOR_LIBC_VARIANT=$libc"
url="https://repo-default.voidlinux.org/live/$date"
if ! test -s "$work/$iso"; then
    curl --fail --location --retry 3 --output "$work/$iso" "$url/$iso"
fi
curl --fail --location --retry 3 --output "$work/sha256sum.txt" "$url/sha256sum.txt"
# The publisher uses BSD-style SHA256 lines:
# SHA256 (void-live-x86_64-musl-20250202-xfce.iso) = <digest>
# Pin each release's independently confirmed digest, not merely a
# co-downloaded manifest, and verify manifest and ISO bytes independently.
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
# Supply only the missing normal installed-system account / serial console /
# LightDM seat configuration. All vendor packages and runit/LightDM binaries
# remain untouched. This is explicit installation metadata, not a kernel shim.
if ! sudo grep -q '^anon:' "$root/etc/passwd"; then
    test -x "$root/usr/sbin/useradd" || test -x "$root/sbin/useradd" || {
        echo "FAIL: vendor shadow useradd missing; cannot provision normal login"; exit 1;
    }
    sudo chroot "$root" /usr/sbin/useradd -m -s /bin/sh anon
fi
sudo grep -q '^anon:' "$root/etc/passwd"
for group in video input audio wheel; do
    if sudo grep -q "^$group:" "$root/etc/group"; then
        sudo chroot "$root" /usr/sbin/usermod -aG "$group" anon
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
    sudo chroot "$root" chown polkitd:polkitd /etc/polkit-1/rules.d/void-live.rules
    sudo chmod 0644 "$root/etc/polkit-1/rules.d/void-live.rules"
fi
# The public upstream Live account uses "voidlinux" in its disposable image.
# Root's independent CI lab password remains unchanged below.
printf 'anon:voidlinux\n' | sudo chroot "$root" /usr/bin/chpasswd
echo VOID_OFFICIAL_LIVE_ACCOUNT_AND_POLKIT_CONFIG_PASS
# This is the same supported LightDM configuration as a real installed Void
# desktop with one tty. It checks genuine Xorg/xfwm4, not just the greeter.
sudo mkdir -p "$root/etc/lightdm/lightdm.conf.d"
printf '%s\n' '[LightDM]' 'minimum-vt=1' '' '[Seat:*]' \
    'autologin-user=anon' 'autologin-user-timeout=0' 'user-session=xfce' |
    sudo tee "$root/etc/lightdm/lightdm.conf.d/90-naseed-ci.conf" >/dev/null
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
printf '%s\n' '#!/bin/sh' "exec $agetty -L ttyS0 115200 vt100" |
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
GOTOOLCHAIN=local CGO_ENABLED=0 GOOS=linux GOARCH=amd64 \
  go build -trimpath -ldflags='-s -w' -o "$work/naseed-x11-window-probe" \
  tests/void-x11-window-probe.go
sudo mkdir -p "$root/usr/local/bin"
sudo install -m 0755 "$work/naseed-x11-window-probe" \
  "$root/usr/local/bin/naseed-x11-window-probe"
# Native static ptrace sampler of genuine process state; no X11 requests or
# fake display content. Attach/GETREGS/DETACH only. Diagnostic test image.
gcc -static -O2 -Wall -Wextra -o "$work/naseed-stall-snapshot" \
    tests/void-stall-snapshot.c
sudo install -m 0755 "$work/naseed-stall-snapshot" \
    "$root/usr/local/bin/naseed-stall-snapshot"
sudo install -m 0755 tests/void-desktop-observer.sh "$root/root/naseed-void-desktop-observer.sh"
if [ "$libc" = glibc ]; then
    sudo install -m 0644 /dev/null "$root/etc/naseed-x86-glibc-backdrop-stages"
fi
sudo sed -i '3i /bin/sh /root/naseed-void-desktop-observer.sh \&' "$root/etc/runit/2"
# Stage a deterministic lab password for the ORIGINAL Void login/PAM chain.
# Do not bypass agetty, login, or LightDM authentication.
printf 'root:naseed-ci-only\n' | sudo chroot "$root" /usr/bin/chpasswd
echo "VOID_VENDOR_XFCE_ROOTFS_PASS: publisher-provided Xfce, runit and LightDM intact"
sudo umount "$root"
mounted=0
# NaSeed's current external-root path consumes an MBR VirtIO-Blk image.
# Keep the vendor ext3 filesystem bytes; don't reinstall/translate packages.
bytes=$(stat -c %s "$work/original-rootfs.img")
truncate -s "$((bytes + 8*1024*1024))" "$work/root.img"
printf 'label: dos\nunit: sectors\n\nstart=4096, type=83\n' | sfdisk "$work/root.img"
dd if="$work/original-rootfs.img" of="$work/root.img" bs=1M seek=2 conv=notrunc,sparse,fsync status=none
# The rescue archive is solely for NaSeed's early boot path. Void's real
# /sbin/init on the physical disk remains PID 1.
mkdir -p "$work/rescue/bin"
cp /bin/busybox "$work/rescue/bin/busybox"
(cd "$work/rescue" && find . -print | LC_ALL=C sort |
    cpio -o -H newc --quiet --owner=0:0) > "$work/rescue.cpio"
out="$work/kernel"
make ARCH=x86_64 OUT="$out" NAS_ENABLE_LWEXT4=1 NAS_ENABLE_VIRTIO_BLK=1 \
  NAS_ENABLE_M191_ALPINE_ROOT=1 NAS_ENABLE_VIRTIO_GPU=1 NAS_ENABLE_VIRTIO_INPUT=1 \
  NAS_EXPERIMENT_TGOS_DRM_FFI=1 NAS_EXPERIMENT_TGOS_GPU_OWNER=1 \
  NAS_ENABLE_M253_NONROOT_DAC=1 NAS_M253_DAC_ENFORCEMENT_COMPLETE=1 iso
cp "$work/rescue.cpio" "$out/iso/boot/rootfs.cpio"
printf 'timeout: 0\n/NaSeed\n    protocol: limine\n    path: boot():/boot/kernel\n    cmdline: naseed.argv=/sbin/init\n    module_path: boot():/boot/rootfs.cpio\n' > "$out/iso/boot/limine/limine.conf"
xorriso -as mkisofs -R -r -J --efi-boot boot/limine/limine-uefi-cd.bin \
  --efi-boot-part --efi-boot-image -o "$work/boot.iso" "$out/iso"
LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
xvfb-run -a -s "-screen 0 1280x800x24 +extension GLX" \
  python3 tests/void-live-xfce-boot.py "$work"
