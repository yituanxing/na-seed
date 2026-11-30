#!/bin/sh
# Real guest-side observer. The publisher's runsvdir/LightDM/Xorg/Xfce
# continue unmodified; this script ONLY observes their real process state
# and prints diagnostic logs on the physical serial console.
exec >/dev/console 2>&1
echo VOID_DESKTOP_OBSERVER_BEGIN
n=0
stable=0
while [ "$n" -lt 32 ]; do
    if pidof Xorg >/dev/null 2>&1 &&
       pidof xfce4-session >/dev/null 2>&1 &&
       pidof xfwm4 >/dev/null 2>&1 &&
       pidof xfdesktop >/dev/null 2>&1 &&
       pidof xfce4-panel >/dev/null 2>&1; then
        stable=$((stable+1))
    else
        stable=0
    fi
    if [ "$stable" -ge 3 ]; then
        echo VOID_DESKTOP_OBSERVER_PASS_REAL_XFCE_PROCESSES
        ps -ef
        sv status lightdm
        exit 0
    fi
    n=$((n+1))
    if [ "$n" = 8 ] || [ "$n" = 16 ] || [ "$n" = 24 ]; then
        echo "VOID_DESKTOP_OBSERVER_PROGRESS iteration=$n"
        sv status lightdm 2>&1
        ps -ef | grep -E 'lightdm|Xorg|xfce|dbus|elogind|udev' 2>&1
        for f in /var/log/lightdm/lightdm.log /var/log/lightdm/x-0.log /var/log/Xorg.0.log; do
            if [ -e "$f" ]; then
                echo "VOID_DESKTOP_OBSERVER_FILE $f"
                tail -70 "$f"
            fi
        done
    fi
    sleep 1
done
echo VOID_DESKTOP_OBSERVER_SERVICE_STATE
ps -ef
sv status lightdm
echo VOID_DESKTOP_OBSERVER_DEVICE_STATE
ls -l /dev/dri /dev/input /dev/pts /dev/shm 2>&1
echo VOID_DESKTOP_OBSERVER_LOGS
for f in /var/log/lightdm/lightdm.log /var/log/lightdm/x-0.log /var/log/Xorg.0.log /home/anon/.xsession-errors; do
    if [ -e "$f" ]; then
        echo "VOID_DESKTOP_OBSERVER_FILE $f"
        tail -120 "$f"
    fi
done
# This MUST be the last marker: the host tears down QEMU on receipt.
# Earlier versions emitted FAIL before logs and lost the only useful
# LightDM/Xorg evidence during host shutdown.
echo VOID_DESKTOP_OBSERVER_DIAGNOSTICS_COMPLETE
echo VOID_DESKTOP_OBSERVER_FAIL_REAL_XFCE_PROCESSES
exit 1
