#!/bin/sh
# Build a real installed Alpine root using native apk with normal scripts.
# This is an OS installation profile, not a collection of replacement ELF files.
set -eu
printf '%s\n' https://dl-cdn.alpinelinux.org/alpine/v3.23/main \
    https://dl-cdn.alpinelinux.org/alpine/v3.23/community > /etc/apk/repositories
apk add --no-cache alpine-base openrc alpine-conf dbus seatd eudev \
    weston weston-backend-drm weston-shell-desktop weston-terminal wayland-utils \
    mesa-dri-gallium mesa-egl mesa-gbm mesa-gles xfce4 xfce4-terminal \
    thunar mousepad ristretto pcmanfm xkeyboard-config font-dejavu \
    adwaita-icon-theme shared-mime-info git python3 sqlite lua5.4 zstd build-base
# The full-desktop profile is NOT an assembly of selected GUI demos.
# Run Alpine's own upstream setup-desktop xfce (Xorg, LightDM, elogind,
# policykit, gvfs, real XFCE components, stock OpenRC service definitions).
# Use links as the browser because upstream Firefox is not shipped for all
# three CPU architectures; this is an official setup-desktop option.
if [ "${NAS_FULL_XFCE:-0}" = 1 ]; then
    adduser -D -h /home/desktop -s /bin/sh desktop
    echo 'desktop:naseed-ci-only' | chpasswd
    for group in video input audio; do
        addgroup desktop "$group"
    done
    apk add --no-cache links
    BROWSER=links setup-desktop xfce
    apk add --no-cache xwininfo xprop xdpyinfo
    mkdir -p /etc/lightdm/lightdm.conf.d
    cat > /etc/lightdm/lightdm.conf.d/70-naseed-acceptance.conf <<'LIGHTDM'
# NaSeed provides one genuine Linux VT (/dev/tty1). LightDM upstream's
# default vt7 cannot open it, and inventing a fake /dev/tty7 is not a fix.
[LightDM]
minimum-vt=1

[Seat:*]
autologin-user=desktop
autologin-user-timeout=0
user-session=xfce
LIGHTDM
    test -x /usr/bin/startxfce4
    apk info -e xorg-server xfce4 lightdm xfce4-terminal
    test -f /usr/share/xsessions/xfce.desktop
fi
# Standard installed services, not a custom desktop supervisor.
for service in devfs dmesg udev udev-trigger udev-settle; do
    if [ -x "/etc/init.d/$service" ]; then rc-update add "$service" sysinit; fi
done
for service in hostname bootmisc localmount; do rc-update add "$service" boot; done
for service in dbus seatd; do rc-update add "$service" default; done
printf '\nexport SEATD_VTBOUND=0\n' >> /etc/conf.d/seatd
sed -i '/^tty[1-6]:/d; /^ttyS0:/d' /etc/inittab
echo 'ttyS0::respawn:/sbin/getty -L ttyS0 115200 vt100' >> /etc/inittab
grep -qx ttyS0 /etc/securetty || echo ttyS0 >> /etc/securetty
echo 'root:naseed-ci-only' | chpasswd
mkdir -p /root/offline-apk /root/desktop/documents
printf 'full Alpine rootfs\n' > /root/desktop/documents/note.txt
# Save an official signed package NOT yet installed. The guest must install
# it with real apk on its own ext4 root, not a host-side pre-install.
if apk info -e tree; then exit 1; fi
apk update
apk fetch --output /root/offline-apk tree
apk info | sort > /root/installed-package-manifest.txt
test -s /etc/apk/world
test -x /sbin/init
test -x /usr/bin/startxfce4
test -x /usr/bin/weston
# Docker bind-mounts /etc/hostname; the installed target hostname is
# written to the exported rootfs by the image builder (not this container).
