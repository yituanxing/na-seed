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
