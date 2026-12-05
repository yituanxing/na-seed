#!/bin/sh
# Genuine EWMH ownership from an authenticated X connection. xprop can
# return zero even when the requested property does not exist.
set -eu
read_check() {
    xprop "$@" _NET_SUPPORTING_WM_CHECK
}
get_id() {
    sed -nE 's/^_NET_SUPPORTING_WM_CHECK\(WINDOW\): window id #[[:space:]]*(0x[0-9a-fA-F]+)[[:space:]]*$/\1/p'
}
root=$(read_check -root)
printf 'X11_EWMH_ROOT %s\n' "$root"
id=$(printf '%s\n' "$root" | get_id)
case "$id" in
    0x*[1-9a-fA-F]*) ;;
    *) echo X11_EWMH_CHECK_WINDOW_MISSING; exit 1 ;;
esac
child=$(read_check -id "$id")
printf 'X11_EWMH_SELF %s\n' "$child"
[ "$(printf '%s\n' "$child" | get_id)" = "$id" ] || {
    echo X11_EWMH_CHECK_WINDOW_NOT_SELF
    exit 1
}
name=$(xprop -id "$id" _NET_WM_NAME)
printf 'X11_EWMH_WM_NAME %s\n' "$name"
printf '%s\n' "$name" | grep -Eiq '^_NET_WM_NAME\(UTF8_STRING\) = "xfwm4"$' || {
    echo X11_EWMH_CHECK_WINDOW_NOT_XFWM4
    exit 1
}
echo X11_EWMH_REAL_XFWM4_PASS
