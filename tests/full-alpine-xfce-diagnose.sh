#!/bin/sh
# Observe why the *original* Alpine Xfce login aborted; no altered
# LightDM/Xsession source, fake dbus owner, or substituted desktop.
set +e
echo NASEED_REAL_XFCE_DIAG_BEGIN
echo "=== ORIGINAL SESSION WRAPPER AND STARTXFCE4 TAIL ==="
tail -90 /etc/X11/xinit/Xsession
tail -105 /usr/bin/startxfce4
echo "=== REAL SYSTEM BUS / LOGIN1 HANDSHAKE ==="
ls -l /run/dbus/system_bus_socket /run/elogind /run/user /var/run/lightdm/root/:0
rc-service dbus status
rc-service elogind status
rc-service polkit status
dbus-send --system --print-reply --reply-timeout=4000 \
    --dest=org.freedesktop.DBus /org/freedesktop/DBus \
    org.freedesktop.DBus.NameHasOwner string:org.freedesktop.login1
dbus-send --system --print-reply --reply-timeout=4000 \
    --dest=org.freedesktop.login1 /org/freedesktop/login1 \
    org.freedesktop.DBus.Introspectable.Introspect >/root/naseed-login1-introspect.log 2>&1
rc=$?
echo "NASEED_LOGIN1_INTROSPECT_EXIT=$rc"
tail -28 /root/naseed-login1-introspect.log
echo "=== LIVE ALPINE USER DAC / HOME / ENV ==="
su desktop -s /bin/sh -c 'id; umask; pwd; printf "HOME=%s USER=%s PATH=%s\n" "$HOME" "$USER" "$PATH"; test -w /home/desktop && echo DESKTOP_HOME_WRITABLE; touch /home/desktop/.naseed-original-user-can-write; echo "NASEED_DESKTOP_HOME_TOUCH_EXIT=$?"; ls -lad /home/desktop /home/desktop/.cache /run/user/1000 2>&1'
echo "=== ORIGINAL AUTOLOGIN RESIDUAL FILES ==="
find /home/desktop /var/lib/lightdm-data/desktop /var/log/lightdm -maxdepth 4 -type f 2>/dev/null | head -50
for f in /home/desktop/.xsession-errors /home/desktop/.cache/lightdm/log/xsession-errors /root/.xsession-errors; do
    if test -f "$f"; then echo "REAL_FILE=$f"; tail -90 "$f"; fi
done
echo "=== RERUN ORIGINAL STARTXFCE4 AS NONROOT UNDER REAL XORG FOR DIAG ==="
# Preserve a COPY of the genuine active Xorg MIT-MAGIC-COOKIE,
# not an invented token or relaxed Xorg authentication.
if test -r /var/run/lightdm/root/:0; then
    cp /var/run/lightdm/root/:0 /home/desktop/.Xauthority
    chown desktop:desktop /home/desktop/.Xauthority
    chmod 0600 /home/desktop/.Xauthority
    timeout 20 su desktop -s /bin/sh -c 'HOME=/home/desktop DISPLAY=:0 XAUTHORITY=/home/desktop/.Xauthority /usr/bin/startxfce4' > /root/naseed-original-xfce-stderr.log 2>&1
    rc=$?
    echo "NASEED_DIRECT_ORIGINAL_XFCE_EXIT=$rc"
    tail -100 /root/naseed-original-xfce-stderr.log
else
    echo NASEED_XORG_REAL_AUTHORITY_UNREADABLE
fi
echo NASEED_REAL_XFCE_DIAG_END
exit 0
