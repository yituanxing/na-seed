#!/bin/sh
# Observe why the *original* Alpine Xfce login aborted; no altered
# LightDM/Xsession source, fake dbus owner, or substituted desktop.
set +e
if [ "${1-}" = --xauthority-only ]; then
    # Do not copy/replace the session's authority file, print cookies, or
    # alter Xorg access control. Compare the existing credentials in a pipe.
    echo NASEED_LIVE_XAUTH_BEGIN
    hostname
    user_auth=/home/desktop/.Xauthority
    pid=$(pidof xfce4-session | awk '{print $1}')
    if [ -n "$pid" ]; then
        session_env=$(tr '\000' '\n' < "/proc/$pid/environ" 2>/dev/null |
            grep -E '^(DISPLAY|XAUTHORITY|HOME)=')
        printf '%s\n' "$session_env"
        session_auth=$(printf '%s\n' "$session_env" | sed -n 's/^XAUTHORITY=//p')
        case "$session_auth" in /*) user_auth=$session_auth ;; esac
    fi
    server_auth=/var/run/lightdm/root/:0
    stat -c 'XAUTH_METADATA uid=%u gid=%g mode=%a size=%s %n' "$server_auth" "$user_auth"
    {
        timeout 8 xauth -i -f "$server_auth" list
        printf '%s\n' __XAUTH_NEXT__
        timeout 8 xauth -i -f "$user_auth" list
        printf '%s\n' __XAUTH_NEXT__
        timeout 8 xauth -i -f "$user_auth" list :0
    } | awk '
        BEGIN { part = 0 }
        $0 == "__XAUTH_NEXT__" { part++; next }
        NF == 3 && $2 == "MIT-MAGIC-COOKIE-1" && length($3) == 32 && $3 ~ /^[0-9a-fA-F]+$/ {
            n[part]++
            printf "XAUTH_SELECTOR bucket=%d display=%s\n", part, $1
            if (part == 0) server[$3] = 1
            else if ($3 in server) match_count[part]++
        }
        END {
            printf "XAUTH_COUNTS server=%d user=%d selected=%d user_matches_server=%d selected_matches_server=%d\n", n[0], n[1], n[2], match_count[1], match_count[2]
        }'
    export XAUTHORITY="$user_auth" DISPLAY=:0
    # Run two actual authenticated connections as the original desktop UID.
    timeout 25 su -p desktop -s /bin/sh -c '
        id
        test -r "$XAUTHORITY" && echo XAUTH_DESKTOP_READABLE
        for i in 1 2; do
            timeout 8 xdpyinfo >/dev/null
            printf "XAUTH_DESKTOP_CONNECTION_%s=%s\n" "$i" "$?"
        done'
    echo NASEED_LIVE_XAUTH_END
    exit 0
fi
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
echo NASEED_REAL_XFCE_DIAG_END
exit 0
