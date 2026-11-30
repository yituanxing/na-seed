#!/bin/sh
# Diagnostic-only. Runs ONCE before unmodified Void runit stage 2.
# Never marks login/Xfce PASS or substitutes a daemon. Only publisher
# user programs and a disposable runsv service in the real guest are used.
set +e
echo NASEED_VOID_STAGE2_PROBE_BEGIN
echo "NASEED_VOID_PROBE_MOUNTS"
cat /proc/mounts
echo "NASEED_VOID_PROBE_CONSOLE"
ls -l /dev/ttyS0 /dev/console /dev/null /dev/ptmx /dev/pts /run /tmp /proc /sys
echo "NASEED_VOID_PROBE_RUNIT"
ls -la /etc/runit/runsvdir/default /etc/sv/lightdm /etc/sv/dbus 2>&1
echo "NASEED_VOID_PROBE_FS"
mkdir -p /root/naseed-runsv-probe
echo "NASEED_VOID_PROBE_MKDIR_EXIT=$?"
printf '#!/bin/sh\nexec sleep 9\n' > /root/naseed-runsv-probe/run
chmod 755 /root/naseed-runsv-probe/run
timeout -s TERM 4 /usr/bin/runsv /root/naseed-runsv-probe 2>&1
echo "NASEED_VOID_PROBE_RUNSV_EXIT=$?"
ls -la /root/naseed-runsv-probe /root/naseed-runsv-probe/supervise 2>&1
echo NASEED_VOID_STAGE2_PROBE_END
exit 0
