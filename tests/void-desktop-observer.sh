#!/bin/sh
# Real guest-side observer. The publisher's runsvdir/LightDM/Xorg/Xfce
# continue unmodified; this script ONLY observes their real process state
# and prints diagnostic logs on the physical serial console.
# Invoked only by the opt-in ARM64 pre-CM stall observation, under timeout.
# Procfs reports genuine VMA ranges but does not necessarily expose mapped
# file paths or their offsets. Preserve its raw evidence, never infer names.
if [ "${1:-}" = --snapshot-wm-stall ]; then
    printf 'VOID_ARM64_WM_STALL_PROC_BEGIN guest_epoch=%s\n' "$(date +%s)"
    seen=0
    for pid in $(pidof xfwm4 2>/dev/null); do
        case $pid in ''|*[!0-9]*) continue ;; esac
        comm=
        IFS= read -r comm < "/proc/$pid/comm" 2>/dev/null || continue
        [ "$comm" = xfwm4 ] || continue
        printf 'VOID_ARM64_WM_STALL_PROC_PID pid=%s\n' "$pid"
        if [ -r "/proc/$pid/maps" ]; then
            head -c 32768 "/proc/$pid/maps" | awk -v pid="$pid" '
                $2 ~ /^..x[ps]$/ {
                    print "VOID_ARM64_WM_STALL_EXEC_MAP pid=" pid " " $0
                    if (++n == 96) exit
                }
                END {print "VOID_ARM64_WM_STALL_EXEC_MAP_COUNT pid=" pid " count=" n+0}
            '
        else
            printf 'VOID_ARM64_WM_STALL_MAPS_UNAVAILABLE pid=%s\n' "$pid"
        fi
        threads=0
        for taskdir in "/proc/$pid/task/"*; do
            tid=${taskdir##*/}
            case $tid in ''|*[!0-9]*) continue ;; esac
            if IFS= read -r statline < "$taskdir/stat" 2>/dev/null; then
                printf 'VOID_ARM64_WM_STALL_TASK pid=%s tid=%s stat=%s\n' "$pid" "$tid" "$statline"
            fi
            threads=$((threads + 1))
            [ "$threads" -lt 16 ] || break
        done
        seen=$((seen + 1))
        [ "$seen" -lt 2 ] || break
    done
    printf 'VOID_ARM64_WM_STALL_PROC_END xfwm4_count=%s\n' "$seen"
    exit 0
fi

exec >/dev/console 2>&1
echo VOID_DESKTOP_OBSERVER_BEGIN
# Opt-in passive X11 event tracing. Attach once, early, before the Xfce
# process gate; unlike periodic xwininfo/ptrace this waits for server events.
# It never supplies visual PASS and it does not modify stock Xfce or Xorg.
if [ -f /etc/naseed-arm64-x11-event-trace ] && \
   [ -x /usr/local/bin/naseed-x11-window-probe ]; then
    (
        trace_retry=0
        while [ "$trace_retry" -lt 180 ]; do
            if [ -S /tmp/.X11-unix/X0 ] && [ -r /home/anon/.Xauthority ]; then
                echo VOID_X11_EVENT_TRACE_STARTING
                su -s /bin/sh anon -c 'DISPLAY=:0 XAUTHORITY=/home/anon/.Xauthority timeout 780 /usr/local/bin/naseed-x11-window-probe --watch'
                echo "VOID_X11_EVENT_TRACE_CHILD_EXIT status=$?"
                exit 0
            fi
            trace_retry=$((trace_retry+1))
            sleep 3
        done
        echo VOID_X11_EVENT_TRACE_NOT_READY
    ) </dev/null >/dev/console 2>&1 &
    echo VOID_X11_EVENT_TRACE_MONITOR_LAUNCHED
fi
# Regress the original Void install -d failure on /tmp/.ICE-unix:
# /proc/<pid>/fd/N MUST follow an actual File-backed VFS inode, not
# chmod the read-only procfs magic-link object itself.
procfd_probe=/tmp/.naseed-procfd-magic-probe
: >"$procfd_probe" || exit 1
exec 8<"$procfd_probe"
if ! chmod 0600 "/proc/$$/fd/8" 2>&1; then
    echo VOID_PROC_FD_MAGIC_CHMOD_FAIL
    exec 8<&-
    rm -f "$procfd_probe"
    echo VOID_DESKTOP_OBSERVER_FAIL_REAL_XFCE_PROCESSES
    exit 1
fi
procfd_mode=$(stat -c '%a' "$procfd_probe" 2>/dev/null)
exec 8<&-
rm -f "$procfd_probe"
if [ "$procfd_mode" != 600 ]; then
    echo "VOID_PROC_FD_MAGIC_CHMOD_FAIL mode=$procfd_mode"
    echo VOID_DESKTOP_OBSERVER_FAIL_REAL_XFCE_PROCESSES
    exit 1
fi
echo VOID_PROC_FD_MAGIC_CHMOD_PASS
# Passive service snapshots: preserve stock Void runsv, run and daemon binaries.
# A process exec count alone cannot explain the daemon's first exit.
void_original_service_snapshot() {
    snapshot_stage=$1
    echo "VOID_ORIGINAL_SERVICE_SNAPSHOT_BEGIN stage=$snapshot_stage"
    for service in chronyd NetworkManager; do
        if [ ! -L "/etc/runit/runsvdir/default/$service" ]; then
            echo "VOID_ORIGINAL_SERVICE_ISOLATED name=$service"
            continue
        fi
        echo "VOID_ORIGINAL_SERVICE_ENABLED name=$service"
        sv status "$service" 2>&1 || :
        echo "VOID_ORIGINAL_SERVICE_PIDS name=$service pids=$(pidof "$service" 2>/dev/null || :)"
        for f in "/var/log/sv/$service/current" "/var/log/$service/current" "/var/log/$service.log"; do
            if [ -r "$f" ]; then
                echo "VOID_ORIGINAL_SERVICE_LOG name=$service path=$f"
                tail -30 "$f" 2>&1 || :
            fi
        done
    done
    echo "VOID_ORIGINAL_SERVICE_SNAPSHOT_END stage=$snapshot_stage"
}
# Read the ORIGINAL runit-supervised process identity, never a synthetic
# replacement daemon. Under heavy GPU/ELF workload some POSIX probes have
# transiently returned ENOENT/ESRCH even while runit and /proc show the SAME
# living daemon. In particular kill(pid,0) can be briefly unreliable in the
# current NaSeed compatibility layer. Use runit plus real procfs task state;
# record unexpected kill(0) disagreement rather than calling it a restart.
void_original_service_live_pid() {
    service_name=$1
    service_attempt=0
    while [ "$service_attempt" -lt 3 ]; do
        service_status=$(sv status "$service_name" 2>/dev/null) || service_status=
        service_pid=$(printf '%s\n' "$service_status" |
            sed -n 's/^run: [^:]*: (pid \([0-9][0-9]*\)).*/\1/p' | head -1)
        if [ -n "$service_pid" ] && [ -r "/proc/$service_pid/status" ]; then
            service_state=$(sed -n 's/^State:[[:space:]]*\([A-Z]\).*/\1/p' \
                "/proc/$service_pid/status" | head -1)
            case "$service_state" in
                R|S|D|I|T|t)
                    if ! kill -0 "$service_pid" 2>/dev/null; then
                        echo "VOID_ORIGINAL_SERVICE_KILL0_DISAGREEMENT name=$service_name pid=$service_pid proc_state=$service_state runit=run" >&2
                    fi
                    printf '%s\n' "$service_pid"
                    return 0
                    ;;
                Z|X)
                    echo "VOID_ORIGINAL_SERVICE_DEAD_TASK name=$service_name pid=$service_pid proc_state=$service_state" >&2
                    return 1
                    ;;
            esac
        fi
        service_attempt=$((service_attempt+1))
        [ "$service_attempt" -lt 3 ] && sleep 1
    done
    echo "VOID_ORIGINAL_SERVICE_NO_LIVE_RUNIT_PROC name=$service_name status=$service_status" >&2
    return 1
}
n=0
stable=0
# The real stock Xorg takes 70+ guest seconds under QEMU before LightDM
# authenticates; an earlier 32-loop gate incorrectly failed at the exact
# moment Xsession started. Observe long enough for actual Xfce to initialize.
while [ "$n" -lt 160 ]; do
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
        # Process existence is NOT proof that X11 clients created any actual
        # mapped windows. Inspect the original Xorg root and the real Xfce
        # session's diagnostic output before handing the visual gate to CI.
        # Run the original distribution's signed Mesa eglinfo against
        # NaSeed's real render node, with the SAME vendor selection as Xorg.
        # Never paint a test pattern, replace LightDM, or adjust pixel gates.
        if [ -f /etc/naseed-arm64-mesa-egl-probe ] &&
           [ ! -f /etc/naseed-arm64-observer-lightweight ]; then
            echo VOID_ARM64_EGL_INDEPENDENT_PROBE_BEGIN
            for xp in $(pidof Xorg 2>/dev/null); do
                echo "VOID_ARM64_EGL_XORG_PID=$xp"
                if [ -r "/proc/$xp/environ" ]; then
                    tr '\000' '\n' <"/proc/$xp/environ" |
                        grep -E '^(__EGL_|EGL_|LIBGL_|GBM_|MESA_|LD_)' | head -32 || :
                fi
                if [ -r "/proc/$xp/maps" ]; then
                    echo VOID_ARM64_EGL_XORG_MAPPED_LIBRARIES
                    grep -E '/(libEGL|libgbm|libgallium|libGLdispatch|libglapi|libdrm|libdril|libepoxy)' "/proc/$xp/maps" |
                        head -45 || :
                fi
            done
            EGL_LOG_LEVEL=debug LIBGL_DEBUG=verbose \
            __EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json \
                timeout 35 /usr/bin/eglinfo -p gbm 2>&1 |
                head -115 || :
            echo VOID_ARM64_EGL_INDEPENDENT_PROBE_END
        fi
        if [ -f /etc/naseed-arm64-observer-lightweight ]; then
            echo VOID_ARM64_LIGHT_OBSERVER_SKIPPED=eglinfo-and-deep-x11-probes
        fi
        echo VOID_REAL_X11_WINDOWS_BEGIN
        if command -v xwininfo >/dev/null 2>&1; then
            su -s /bin/sh anon -c 'DISPLAY=:0 XAUTHORITY=/home/anon/.Xauthority timeout 5 xwininfo -root -tree' 2>&1 || :
        elif command -v xprop >/dev/null 2>&1; then
            su -s /bin/sh anon -c 'DISPLAY=:0 XAUTHORITY=/home/anon/.Xauthority timeout 5 xprop -root' 2>&1 || :
        else
            echo VOID_REAL_X11_INSPECTOR_ABSENT
        fi
        echo VOID_REAL_X11_WINDOWS_END
        # A live PID is not an X11 drawing proof. Stock Void may lack
        # xwininfo/xprop, but xdpyinfo or xrandr can still distinguish an
        # authenticated, responsive original Xorg from a blocked X11 client.
        # Queries are read-only and cannot draw artificial acceptance pixels.
        echo VOID_REAL_X11_SESSION_QUERY_BEGIN
        for tool in xwininfo xprop xdpyinfo xrandr; do
            if command -v "$tool" >/dev/null 2>&1; then
                echo "VOID_REAL_X11_QUERY_TOOL=$tool"
            fi
        done
        if command -v xdpyinfo >/dev/null 2>&1; then
            su -s /bin/sh anon -c 'DISPLAY=:0 XAUTHORITY=/home/anon/.Xauthority timeout 10 xdpyinfo -display :0' 2>&1 || echo VOID_REAL_X11_QUERY_FAILED
        elif command -v xrandr >/dev/null 2>&1; then
            su -s /bin/sh anon -c 'DISPLAY=:0 XAUTHORITY=/home/anon/.Xauthority timeout 10 xrandr --current' 2>&1 || echo VOID_REAL_X11_QUERY_FAILED
        else
            echo VOID_REAL_X11_QUERY_TOOL_ABSENT
        fi
        echo VOID_REAL_X11_SESSION_QUERY_END
        if [ -e /home/anon/.xsession-errors ]; then
            echo VOID_XFCE_POST_STARTUP_ERRORS
            tail -80 /home/anon/.xsession-errors 2>&1
        fi
        # The previous process-only gate exited while the freshly launched
        # Xfce session had not yet created a visible window. Exercise a real
        # upstream X11 client from the installed Void desktop, not a synthetic
        # test pattern or altered compositor. Thunar is already installed and
        # its per-user daemon is started by the original Xfce session.
        if [ -f /etc/naseed-arm64-observer-no-ptrace ]; then
            echo VOID_ARM64_PTRACE_OBSERVER_AB_SKIPPED=before-thunar
        fi
        echo VOID_PROCESS_SNAPSHOT_BEFORE_BEGIN
        if [ -x /usr/local/bin/naseed-stall-snapshot ] &&
           [ ! -f /etc/naseed-arm64-observer-no-ptrace ]; then
            for name in xfwm4 xfdesktop xfce4-panel; do
                for taskpid in $(pidof "$name" 2>/dev/null); do
                    echo "VOID_PROCESS_SNAPSHOT_BEFORE_TASK name=$name pid=$taskpid"
                    # A pthread's process leader may wait on a legitimate
                    # private futex. Observe every live TID in the same group
                    # before attributing the uncompleted Xfwm4 startup to an
                    # incorrect kernel wake. Original processes are unchanged.
                    if [ -d "/proc/$taskpid/task" ]; then
                        for tid_path in "/proc/$taskpid/task/"*; do
                            [ -d "$tid_path" ] || continue
                            tid=${tid_path##*/}
                            echo "VOID_PROCESS_SNAPSHOT_THREAD name=$name tgid=$taskpid tid=$tid"
                            grep -E '^(Name|State|Tgid|Pid|PPid|Threads):' "$tid_path/status" 2>&1 || :
                            /usr/local/bin/naseed-stall-snapshot "$tid" 2>&1
                        done
                    else
                        /usr/local/bin/naseed-stall-snapshot "$taskpid" 2>&1
                    fi
                    if [ -r "/proc/$taskpid/maps" ]; then
                        grep -E '/(xfwm4|libX11|libxcb|libgdk|libglib|libc\.so)' "/proc/$taskpid/maps" | head -16 || :
                    fi
                done
            done
        fi
        echo VOID_PROCESS_SNAPSHOT_BEFORE_END
        if [ -f /etc/naseed-arm64-observer-lightweight ]; then
            echo VOID_ARM64_LIGHT_OBSERVER_SKIPPED=deep-tree-before-thunar
        fi
        echo VOID_X11_TREE_BEFORE_THUNAR_BEGIN
        if [ -x /usr/local/bin/naseed-x11-window-probe ] &&
           [ ! -f /etc/naseed-arm64-observer-lightweight ]; then
            su -s /bin/sh anon -c 'DISPLAY=:0 XAUTHORITY=/home/anon/.Xauthority timeout 28 /usr/local/bin/naseed-x11-window-probe' 2>&1 || echo VOID_X11_TREE_BEFORE_THUNAR_ERROR
        fi
        echo VOID_X11_TREE_BEFORE_THUNAR_END
        # Functional rootfs smoke: non-root writes on the ORIGINAL Void ext3
        # volume, reads data back, renames, and syncs. A launched Xfce alone
        # does not prove its home directory is usable.
        echo VOID_REAL_USER_FILESYSTEM_BEGIN
        if su -s /bin/sh anon -c '
            set -eu
            umask 077
            dir=/home/anon/.naseed-real-rootfs-io
            mkdir -p "$dir"
            cd "$dir"
            printf "naseed-void-xfce-real-filesystem\\n" > first.txt
            test "$(cat first.txt)" = "naseed-void-xfce-real-filesystem"
            mv first.txt renamed.txt
            test ! -e first.txt
            test -s renamed.txt
            test "$(cat renamed.txt)" = "naseed-void-xfce-real-filesystem"
            sync
            rm renamed.txt
            rmdir "$dir"
        ' 2>&1; then
            echo VOID_REAL_USER_FILESYSTEM_PASS
        else
            echo VOID_REAL_USER_FILESYSTEM_FAIL
            echo VOID_DESKTOP_OBSERVER_FAIL_REAL_XFCE_PROCESSES
            exit 1
        fi
        echo VOID_REAL_THUNAR_WINDOW_REQUEST_BEGIN
        if [ -x /usr/bin/Thunar ]; then
            # Do not put a GUI app in foreground under timeout: when the
            # Thunar window owns its GTK loop, timeout(1) kills the *actual*
            # window before the host can observe any pixels. Keep the vendor
            # user application alive and independently query X11 thereafter.
            su -s /bin/sh anon -c '
                export DISPLAY=:0
                export XAUTHORITY=/home/anon/.Xauthority
                /usr/bin/Thunar /home/anon </dev/null \
                    >/tmp/naseed-thunar-window.log 2>&1 &
                echo "VOID_REAL_THUNAR_LAUNCHED_PID=$!"
            ' 2>&1
            rc=$?
            echo "VOID_REAL_THUNAR_LAUNCH_RC=$rc"
        else
            echo VOID_REAL_THUNAR_WINDOW_MISSING
        fi
        # Allow original xfwm4/xfdesktop/Thunar to submit the real frame.
        # This is not an acceptance bypass; the host still requires the
        # original KMS scanout to contain genuine nonblack desktop pixels.
        sleep 8
        # Diagnose why original ARM64 xfwm4 remains alive but has not
        # claimed X11 SubstructureRedirect / EWMH WM ownership. Read only:
        # never modify xfconf, wallpaper files, or upstream session state.
        echo VOID_XFCE_WM_BACKGROUND_DIAG_BEGIN
        for location in /usr/share/backgrounds /usr/share/xfce4/backdrops; do
            if [ -d "$location" ]; then
                echo "VOID_XFCE_WALLPAPER_DIR=$location"
                find "$location" -maxdepth 2 -type f 2>/dev/null | head -30 || :
            fi
        done
        for config in /etc/xdg/xfce4/xfconf/xfce-perchannel-xml/xfce4-desktop.xml \
                      /home/anon/.config/xfce4/xfconf/xfce-perchannel-xml/xfce4-desktop.xml; do
            if [ -r "$config" ]; then
                echo "VOID_XFCE_WALLPAPER_CONFIG=$config"
                grep -E 'image|backdrop|workspace|last-image' "$config" | head -45 || :
            fi
        done
        # Controlled ARM64 A/B: preserve the previous seven-second
        # observation interval while NOT calling xfconf-query. That tool
        # may auto-launch a D-Bus session even when reading configuration.
        # This isolates an observer-induced startup side effect from an
        # intrinsic kernel/Xfce initialization race. No Xfce binary, service,
        # user config or acceptance threshold is modified.
        if [ -f /etc/naseed-arm64-mesa-egl-probe ]; then
            echo VOID_ARM64_XFCONF_PASSIVE_CONTROL_BEGIN
            sleep 7
            echo VOID_ARM64_XFCONF_PASSIVE_CONTROL_END
        fi
        echo VOID_XFCE_WM_BACKGROUND_DIAG_END
        if [ -f /etc/naseed-arm64-observer-no-ptrace ]; then
            echo VOID_ARM64_PTRACE_OBSERVER_AB_SKIPPED=after-thunar
        fi
        echo VOID_PROCESS_SNAPSHOT_AFTER_BEGIN
        if [ -x /usr/local/bin/naseed-stall-snapshot ] &&
           [ ! -f /etc/naseed-arm64-observer-no-ptrace ]; then
            for name in xfwm4 xfdesktop xfce4-panel; do
                for taskpid in $(pidof "$name" 2>/dev/null); do
                    echo "VOID_PROCESS_SNAPSHOT_AFTER_TASK name=$name pid=$taskpid"
                    # A pthread's process leader may wait on a legitimate
                    # private futex. Observe every live TID in the same group
                    # before attributing the uncompleted Xfwm4 startup to an
                    # incorrect kernel wake. Original processes are unchanged.
                    if [ -d "/proc/$taskpid/task" ]; then
                        for tid_path in "/proc/$taskpid/task/"*; do
                            [ -d "$tid_path" ] || continue
                            tid=${tid_path##*/}
                            echo "VOID_PROCESS_SNAPSHOT_THREAD name=$name tgid=$taskpid tid=$tid"
                            grep -E '^(Name|State|Tgid|Pid|PPid|Threads):' "$tid_path/status" 2>&1 || :
                            /usr/local/bin/naseed-stall-snapshot "$tid" 2>&1
                        done
                    else
                        /usr/local/bin/naseed-stall-snapshot "$taskpid" 2>&1
                    fi
                    if [ -r "/proc/$taskpid/maps" ]; then
                        grep -E '/(xfwm4|libX11|libxcb|libgdk|libglib|libc\.so)' "/proc/$taskpid/maps" | head -16 || :
                    fi
                done
            done
        fi
        echo VOID_PROCESS_SNAPSHOT_AFTER_END
        if [ -f /etc/naseed-arm64-observer-lightweight ]; then
            echo VOID_ARM64_LIGHT_OBSERVER_SKIPPED=deep-tree-after-thunar
        fi
        echo VOID_X11_TREE_AFTER_THUNAR_BEGIN
        if [ -x /usr/local/bin/naseed-x11-window-probe ] &&
           [ ! -f /etc/naseed-arm64-observer-lightweight ]; then
            su -s /bin/sh anon -c 'DISPLAY=:0 XAUTHORITY=/home/anon/.Xauthority timeout 28 /usr/local/bin/naseed-x11-window-probe' 2>&1 || echo VOID_X11_TREE_AFTER_THUNAR_ERROR
        fi
        echo VOID_X11_TREE_AFTER_THUNAR_END
        echo VOID_REAL_THUNAR_LAUNCH_LOG
        if grep -q 'Unknown option' /tmp/naseed-thunar-window.log 2>/dev/null; then
            echo VOID_REAL_THUNAR_INVALID_CLI_FAIL
            exit 1
        fi
        if [ -e /tmp/naseed-thunar-window.log ]; then
            tail -40 /tmp/naseed-thunar-window.log
        fi
        echo VOID_REAL_THUNAR_POST_REQUEST_PROCESSES
        ps -ef | grep -E 'Xorg|xfdesktop|xfwm4|Thunar|xfce4-panel' 2>&1 || :
        # A real desktop PASS cannot hide a continuous vendor-service
        # restart storm. For the restored-service lane require both original
        # daemons to keep their PID for 15 seconds after Xfce/Thunar starts.
        # A missing PID or restart prints a specific failure, never silently
        # disables a service or weakens the host pixel acceptance.
        void_original_service_snapshot desktop-ready
        if [ -L /etc/runit/runsvdir/default/chronyd ] &&
           [ -L /etc/runit/runsvdir/default/NetworkManager ]; then
            chronyd_before=$(void_original_service_live_pid chronyd || :)
            network_before=$(void_original_service_live_pid NetworkManager || :)
            echo "VOID_ORIGINAL_SERVICE_STABILITY_BEGIN chronyd=$chronyd_before NetworkManager=$network_before source=runit-supervisor+kill0"
            sleep 15
            chronyd_after=$(void_original_service_live_pid chronyd || :)
            network_after=$(void_original_service_live_pid NetworkManager || :)
            void_original_service_snapshot stability-check
            if [ -z "$chronyd_before" ] || [ -z "$network_before" ] ||
               [ "$chronyd_before" != "$chronyd_after" ] ||
               [ "$network_before" != "$network_after" ]; then
                echo "VOID_ORIGINAL_SERVICE_STABILITY_FAIL chronyd_before=$chronyd_before chronyd_after=$chronyd_after NetworkManager_before=$network_before NetworkManager_after=$network_after"
                echo VOID_DESKTOP_OBSERVER_FAIL_REAL_XFCE_PROCESSES
                exit 1
            fi
            echo "VOID_ORIGINAL_SERVICE_STABILITY_PASS chronyd=$chronyd_after NetworkManager=$network_after"
        fi
        # Cross-ISA fault isolation: stock x86 Void Xorg explicitly logs
        # "Adding input device QEMU Virtio Mouse/Keyboard" while the real
        # ARM64 Void Xorg log has no such records despite two registered
        # VirtIO-Input MMIO devices. Query the unchanged distro's actual
        # eudev database, class symlinks and input_id builtin without
        # installing tags, emitting synthetic uevents or altering Xfce.
        # Replaying input uevents is NOT passive observation. Every
        # trigger/settle/test competes with original Xorg and Mesa under
        # one-vCPU AArch64 TCG; the historical FULL PASS did not run it.
        # Keep this entire forensic sweep opt-in, never part of the
        # production Xfce process or GPU acceptance gate.
        if [ -f /etc/naseed-arm64-input-replay-optin ]; then
            echo VOID_ARM64_REAL_INPUT_UDEV_AUDIT_BEGIN
            for event in 0 1; do
                dev="/dev/input/event$event"
                sys="/sys/class/input/event$event"
                minor=$((64 + event))
                echo "VOID_ARM64_INPUT_NODE event=$event"
                ls -l "$dev" "$sys" 2>&1 || :
                if [ -r "$sys/device/name" ]; then
                    cat "$sys/device/name" 2>&1 || :
                fi
                for cap in ev key rel abs prop; do
                    if [ -r "$sys/device/capabilities/$cap" ]; then
                        echo "VOID_ARM64_INPUT_CAP event=$event kind=$cap"
                        cat "$sys/device/capabilities/$cap" 2>&1 || :
                    fi
                done
                db="/run/udev/data/c13:$minor"
                if [ -r "$db" ]; then
                    echo "VOID_ARM64_INPUT_UDEV_DB_PRESENT event=$event"
                    grep -E '^(E:(ID_INPUT|ID_SEAT|DEVNAME|TAGS)|G:)' "$db" 2>&1 || :
                else
                    echo "VOID_ARM64_INPUT_UDEV_DB_ABSENT event=$event"
                fi
                if [ -e "$dev" ] && command -v udevadm >/dev/null 2>&1; then
                    echo "VOID_ARM64_INPUT_UDEV_INFO_BEGIN event=$event"
                    timeout 8 udevadm info --query=property --name="$dev" 2>&1 |
                        grep -E '^(ID_INPUT|ID_SEAT|DEVNAME|SUBSYSTEM|DEVPATH|TAGS)=' || :
                    echo "VOID_ARM64_INPUT_UDEV_INFO_END event=$event"
                    echo "VOID_ARM64_INPUT_ID_BUILTIN_BEGIN event=$event"
                    timeout 8 udevadm test-builtin input_id "$sys" 2>&1 |
                        grep -E 'ID_INPUT|error|Error|Unknown|failed' | head -30 || :
                    echo "VOID_ARM64_INPUT_ID_BUILTIN_END event=$event"
                fi
            done
            echo VOID_ARM64_REAL_INPUT_UDEV_AUDIT_END
            # Controlled coldplug recovery against the real original udevd.
            # Previous immutable ARM64 CI proved the real /dev/input/eventN
            # and /sys/class/input/eventN objects exist, but BOTH persisted
            # /run/udev/data/c13:64,65 records are absent. Unlike synthetic
            # ID_INPUT tags or Xorg InputClass overlays, this invokes the
            # publisher's unmodified udevadm trigger: its real sysfs uevent
            # writes must reach NaSeed's genuine kobject netlink emitter and
            # then the running stock udevd. A kernel/udev failure stays a
            # failure; no visual pixels or desktop PASS are synthesized.
            echo VOID_ARM64_GENUINE_UDEV_INPUT_COLDPLUG_REPLAY_BEGIN
            if command -v udevadm >/dev/null 2>&1; then
                # A real kernel/userspace uevent monitor separates a sysfs
                # trigger failure from an event lost before udevd, and a
                # successfully delivered kernel event not processed by udevd.
                # Observe only: never set ID_INPUT or bypass stock Xorg.
                monitor_log=/run/naseed-arm64-udev-monitor.log
                timeout 35 udevadm monitor --kernel --udev --property \
                    --subsystem-match=input >"$monitor_log" 2>&1 &
                monitor_pid=$!
                sleep 1
                trigger_log=/run/naseed-arm64-input-trigger.log
                if timeout 20 udevadm trigger --action=add \
                    --subsystem-match=input --verbose >"$trigger_log" 2>&1; then
                    trigger_rc=0
                else
                    trigger_rc=$?
                fi
                sed -n '1,36p' "$trigger_log" || :
                echo "VOID_ARM64_GENUINE_UDEV_INPUT_TRIGGER_RC=$trigger_rc"
                if timeout 24 udevadm settle --timeout=20; then
                    settle_rc=0
                else
                    settle_rc=$?
                fi
                echo "VOID_ARM64_GENUINE_UDEV_INPUT_SETTLE_RC=$settle_rc"
                kill "$monitor_pid" 2>/dev/null || :
                wait "$monitor_pid" 2>/dev/null || :
                echo VOID_ARM64_UDEV_KERNEL_USER_EVENT_TRACE_BEGIN
                grep -E '(KERNEL|UDEV|ACTION=|DEVPATH=|DEVNAME=|SEQNUM=|event[01])' \
                    "$monitor_log" | head -72 || :
                echo VOID_ARM64_UDEV_KERNEL_USER_EVENT_TRACE_END
                for event in 0 1; do
                    minor=$((64+event))
                    db="/run/udev/data/c13:$minor"
                    if [ -r "$db" ]; then
                        echo "VOID_ARM64_UDEV_REPLAY_DB_PASS event=$event"
                        grep -E '^(E:ID_INPUT|E:ID_SEAT|E:DEVNAME|G:)' "$db" 2>&1 || :
                    else
                        echo "VOID_ARM64_UDEV_REPLAY_DB_MISSING event=$event"
                    fi
                done
                # Original eudev rule engine, dry-run only. input_id works
                # in isolation; this checks whether full parent/sysfs/rule
                # evaluation fails before the manager persists c13:64/65.
                # Do not modify any distro rule, tag or daemon service.
                for event in 0 1; do
                    test_log="/run/naseed-arm64-udev-rule-test-$event.log"
                    if timeout 25 udevadm test --action=add \
                        "/sys/devices/virtual/input/input$event/event$event" \
                        >"$test_log" 2>&1; then
                        test_rc=0
                    else
                        test_rc=$?
                    fi
                    echo "VOID_ARM64_REAL_EUDEV_RULE_TEST_RC event=$event rc=$test_rc"
                    grep -Ei '(^|[[:space:]])(error|failed|invalid|unable|not found)|ID_INPUT|ID_SEAT|DEVNAME|DEVPATH|RUN\{|rules.d' \
                        "$test_log" | head -55 || :
                done
                if [ -r /var/log/Xorg.0.log ]; then
                    echo VOID_ARM64_UDEV_REPLAY_REAL_XORG_INPUT_LOG
                    grep -E 'config/udev: Adding input device|Using input driver.*libinput|No input driver' \
                        /var/log/Xorg.0.log | tail -25 || :
                fi
            else
                echo VOID_ARM64_GENUINE_UDEV_INPUT_COLDPLUG_UNAVAILABLE
            fi
            echo VOID_ARM64_GENUINE_UDEV_INPUT_COLDPLUG_REPLAY_END
        fi
        # Native-original Xfce udev isolation: both modes are genuine
        # publisher udevadm calls. Neither injects fake device tags or
        # changes any desktop process, graphics API or pixel threshold.
        # Compare their effect separately against the already repeated
        # no-diagnostic ARM64 2/2 FULL DESKTOP PASS control.
        if [ -f /etc/naseed-arm64-udev-trigger-only ]; then
            echo VOID_ARM64_UDEV_TRIGGER_ONLY_BEGIN
            if command -v udevadm >/dev/null 2>&1; then
                if timeout 20 udevadm trigger --action=add \
                    --subsystem-match=input --verbose; then
                    trigger_rc=0
                else
                    trigger_rc=$?
                fi
                echo "VOID_ARM64_UDEV_TRIGGER_ONLY_RC=$trigger_rc"
                if timeout 24 udevadm settle --timeout=20; then
                    settle_rc=0
                else
                    settle_rc=$?
                fi
                echo "VOID_ARM64_UDEV_TRIGGER_ONLY_SETTLE_RC=$settle_rc"
                for event in 0 1; do
                    minor=$((64+event))
                    if [ -r "/run/udev/data/c13:$minor" ]; then
                        echo "VOID_ARM64_UDEV_TRIGGER_ONLY_DB_PRESENT event=$event"
                    else
                        echo "VOID_ARM64_UDEV_TRIGGER_ONLY_DB_ABSENT event=$event"
                    fi
                done
            else
                echo VOID_ARM64_UDEV_TRIGGER_ONLY_UNAVAILABLE
            fi
            echo VOID_ARM64_UDEV_TRIGGER_ONLY_END
        fi
        if [ -f /etc/naseed-arm64-udev-rules-only ]; then
            echo VOID_ARM64_UDEV_RULES_ONLY_BEGIN
            if command -v udevadm >/dev/null 2>&1; then
                for event in 0 1; do
                    rules_log="/run/naseed-udev-rules-only-$event.log"
                    if timeout 25 udevadm test --action=add \
                        "/sys/devices/virtual/input/input$event/event$event" \
                        >"$rules_log" 2>&1; then
                        rules_rc=0
                    else
                        rules_rc=$?
                    fi
                    echo "VOID_ARM64_UDEV_RULES_ONLY_RC event=$event rc=$rules_rc"
                    grep -Ei 'ID_INPUT|ID_SEAT|error|failed|DEVPATH' \
                        "$rules_log" | head -30 || :
                done
            else
                echo VOID_ARM64_UDEV_RULES_ONLY_UNAVAILABLE
            fi
            echo VOID_ARM64_UDEV_RULES_ONLY_END
        fi
        echo VOID_DESKTOP_OBSERVER_PASS_REAL_XFCE_PROCESSES
        # The current glibc failure has real foreground windows but no
        # backdrop. Read Xfdesktop's actual ownership, mapped-window and
        # root-pixmap milestones after PASS, never activating a service.
        if [ -f /etc/naseed-x86-glibc-backdrop-stages ] &&
           [ -x /usr/local/bin/naseed-x11-window-probe ]; then
            (
                start=$(date +%s)
                for target in 1 30 60; do
                    delay=$((start + target - $(date +%s)))
                    if [ "$delay" -gt 0 ]; then sleep "$delay"; fi
                    echo "VOID_X11_BACKDROP_STAGE_SAMPLE target_elapsed=$target"
                    su -s /bin/sh anon -c 'DISPLAY=:0 XAUTHORITY=/home/anon/.Xauthority timeout 5 /usr/local/bin/naseed-x11-window-probe --backdrop-stage'
                    echo "VOID_X11_BACKDROP_STAGE_EXIT rc=$?"
                done
            ) </dev/null >/dev/console 2>&1 &
        fi
        # Opt-in read-only snapshots relative to the stock PID gate. The
        # real session user supplies normal authentication, not PASS.
        if [ -f /etc/naseed-arm64-x11-event-trace ] && \
           [ -x /usr/local/bin/naseed-x11-window-probe ]; then
            (
                start=$(date +%s)
                targets="80 190 235"
                if [ -f /etc/naseed-arm64-wm-stall-snapshot ]; then
                    # On the partial-dialog failure, a real early front
                    # starts the existing visual deadline before +190s.
                    targets="80 100 190 235"
                fi
                for target in $targets; do
                    delay=$((start + target - $(date +%s)))
                    if [ "$delay" -gt 0 ]; then sleep "$delay"; fi
                    echo "VOID_X11_WM_STAGE_SAMPLE target_elapsed=$target"
                    if { [ "$target" = 100 ] || [ "$target" = 190 ] ||
                         [ "$target" = 235 ]; } &&
                       [ -f /etc/naseed-arm64-wm-stall-snapshot ]; then
                        # Reuse the existing authenticated X11 query. On
                        # absent CM/check only, read /proc without ptrace or
                        # touching vendor processes. This may add late guest
                        # overhead, so it is never part of the stock control.
                        rc=0
                        result=$(su -s /bin/sh anon -c 'DISPLAY=:0 XAUTHORITY=/home/anon/.Xauthority timeout 5 /usr/local/bin/naseed-x11-window-probe --wm-stage' 2>&1) || rc=$?
                        printf '%s\n' "$result"
                        echo "VOID_X11_WM_STAGE_SAMPLE_EXIT rc=$rc"
                        if [ "$rc" -eq 0 ] && printf '%s\n' "$result" |
                           grep -Eq '^VOID_X11_WM_STAGE root=0x[0-9a-f]+ wm_owner=0x[1-9a-f][0-9a-f]* cm_owner=0x0 wm_check=0x0 wm_check_self=0x0$'; then
                            echo "VOID_ARM64_WM_STALL_SNAPSHOT_TARGET=$target"
                            timeout 8 /bin/sh "$0" --snapshot-wm-stall
                            echo "VOID_ARM64_WM_STALL_PROC_EXIT rc=$?"
                        else
                            echo VOID_ARM64_WM_STALL_PROC_SKIPPED
                        fi
                    else
                        # Keep the stock milestones and 5s bound. Read only
                        # root readiness here; no per-child tree requests.
                        # Compare their serial position with native KMS
                        # front-reference records, not with the PID gate.
                        su -s /bin/sh anon -c 'DISPLAY=:0 XAUTHORITY=/home/anon/.Xauthority timeout 5 /usr/local/bin/naseed-x11-window-probe --wm-stage-summary'
                        echo "VOID_X11_WM_STAGE_SAMPLE_EXIT mode=summary rc=$?"
                    fi
                done
            ) </dev/null >/dev/console 2>&1 &
        fi
        ps -ef
        sv status lightdm
        exit 0
    fi
    n=$((n+1))
    if [ "$n" = 8 ] || [ "$n" = 16 ] || [ "$n" = 24 ] ||
       [ "$n" = 32 ] || [ "$n" = 40 ] ||
       [ "$n" = 48 ] || [ "$n" = 80 ] || [ "$n" = 120 ]; then
        echo "VOID_DESKTOP_OBSERVER_PROGRESS iteration=$n"
        # ARM64 TCG runs the real Xfce and all original runit services on a
        # software-emulated boot CPU. The full early-boot forensic sweep below
        # spawns dozens of stat/ps/tail/udevadm/xauth processes and competes
        # with the actual Xorg/xfdesktop renderer for minutes. In the
        # explicitly opted-in lightweight A/B, keep a cheap PID heartbeat at
        # each progress milestone. The full original service snapshot and
        # its 15-second PID-stability assertion STILL execute at desktop
        # readiness; no publisher service, ABI, GPU or pixel gate is skipped.
        if [ -f /etc/naseed-arm64-observer-lightweight ]; then
            cpid=$(pidof chronyd 2>/dev/null || :)
            npid=$(pidof NetworkManager 2>/dev/null || :)
            echo "VOID_ARM64_LIGHT_OBSERVER_PROGRESS_AUDIT iteration=$n chronyd=$cpid NetworkManager=$npid"
        else
        # Diagnostic-only Xauthority inspection is unusually expensive
        # under QEMU AArch64 TCG (multiple xauth/awk/hostname subprocesses).
        # Keep it opt-in to compare real desktop progress without probe
        # contention. This changes no X11 cookies, original services,
        # process/pixel acceptance gate or fail-closed visual deadline.
        # Enable VOID_XAUTH_DIAGNOSTICS=1 explicitly for an auth-debug run.
        if [ "${VOID_XAUTH_DIAGNOSTICS:-0}" = 1 ] &&
           { [ "$n" = 16 ] || [ "$n" = 24 ] ||
             [ "$n" = 32 ] || [ "$n" = 40 ] ||
             [ "$n" = 48 ]; }; then
            echo "VOID_XAUTH_AUDIT_BEGIN iteration=$n"
            echo "VOID_XAUTH_CURRENT_HOSTNAME=$(hostname 2>/dev/null || :)"
            if command -v xauth >/dev/null 2>&1; then
                for authority in /var/run/lightdm/root/:0 /home/anon/.Xauthority; do
                    if [ -f "$authority" ]; then
                        stat -c 'VOID_XAUTH_FILE size=%s uid=%u gid=%g mode=%a name=%n' "$authority" 2>&1 || :
                        xauth -f "$authority" list 2>/dev/null |
                            awk 'NF >= 2 {print "VOID_XAUTH_RECORD display=" $1 " type=" $2}' || :
                    else
                        echo "VOID_XAUTH_FILE_ABSENT name=$authority"
                    fi
                done
                server_cookie=$(xauth -f /var/run/lightdm/root/:0 list 2>/dev/null |
                    awk '$2=="MIT-MAGIC-COOKIE-1" {print $3; exit}')
                user_cookie=$(xauth -f /home/anon/.Xauthority list 2>/dev/null |
                    awk '$2=="MIT-MAGIC-COOKIE-1" {print $3; exit}')
                if [ -n "$server_cookie" ] && [ -n "$user_cookie" ]; then
                    if [ "$server_cookie" = "$user_cookie" ]; then
                        echo VOID_XAUTH_COOKIE_COMPARE=same
                    else
                        echo VOID_XAUTH_COOKIE_COMPARE=different
                    fi
                else
                    echo VOID_XAUTH_COOKIE_COMPARE=missing-record
                fi
                unset server_cookie user_cookie
            else
                echo VOID_XAUTH_ORIGINAL_TOOL_UNAVAILABLE
            fi
            echo "VOID_XAUTH_AUDIT_END iteration=$n"
        fi
        void_original_service_snapshot "iteration-$n"
        sv status lightdm 2>&1
        ps -ef | grep -E 'lightdm|Xorg|xfce|dbus|elogind|udev' 2>&1
        echo VOID_TMPFS_LIVE_MODES
        stat -c 'mode=%a uid=%u gid=%g dev=%d ino=%i path=%n' /tmp /tmp/.ICE-unix /tmp/.X11-unix /run /dev/shm 2>&1
        stat -f -c 'fs=%T type=%t path=%n' /tmp /tmp/.ICE-unix /tmp/.X11-unix 2>&1
        if [ "$n" = 48 ]; then
            # Probe chmod on an entirely disposable fresh inode. Never
            # change the original X11/ICE service directories or paper
            # over an immutable underlay selected by VFS namei.
            echo VOID_TMPFS_CHMOD_INDEPENDENT_PROBE_BEGIN
            if mkdir -m 1755 /tmp/.naseed-chmod-probe 2>&1; then
                chmod 1777 /tmp/.naseed-chmod-probe 2>&1
                echo "VOID_TMPFS_CHMOD_RESULT=$?"
                stat -c 'probe_mode=%a probe_dev=%d probe_ino=%i' /tmp/.naseed-chmod-probe 2>&1
                rmdir /tmp/.naseed-chmod-probe 2>&1
            fi
            echo VOID_TMPFS_CHMOD_INDEPENDENT_PROBE_END
        fi
        echo VOID_DESKTOP_OBSERVER_HOME_PERMISSIONS
        ls -ld /home /home/anon /home/anon/.config /home/anon/.cache 2>&1
        ls -la /home/anon 2>&1
        id anon 2>&1
        # This is a read-only diagnostic except for one disposable dot-dir.
        # Xdg-user-dirs reports "Can't create dir" without errno, so check
        # real nonroot mkdir and disk capacity before attributing it to Xfce.
        if [ "$n" = 48 ] || [ "$n" = 80 ]; then
            echo VOID_HOME_FILESYSTEM_DIAGNOSTICS
            df -h / /home/anon 2>&1
            df -i / /home/anon 2>&1
            echo VOID_HOME_MKDIR_AS_ANON_BEGIN
            su -s /bin/sh anon -c '
                mkdir /home/anon/.naseed-mkdir-probe 2>&1
                result=$?
                echo "VOID_HOME_MKDIR_AS_ANON_RESULT=$result"
                if [ "$result" = 0 ]; then
                    ls -ld /home/anon/.naseed-mkdir-probe
                    rmdir /home/anon/.naseed-mkdir-probe
                fi
            ' 2>&1
            echo VOID_HOME_MKDIR_AS_ANON_END
        fi
        echo VOID_GPU_UDEV_STATE
        ls -ld /dev/dri /sys/class/drm 2>&1
        ls -l /dev/dri/card0 /dev/dri/renderD128 /run/udev/data/c226:0 /run/udev/data/c226:128 2>&1
        udevadm info --query=property --name=/dev/dri/card0 2>&1
        cat /proc/mounts 2>&1
        ls -l /usr/bin/xrdb /usr/bin/xfce4-session 2>&1
        # Compare actual task credentials with the session user; a process
        # still running as root or an Xsession failure must not be obscured
        # by ps or by the host's QEMU timeout.
        for name in xfce4-session xfwm4 xfdesktop xfce4-panel; do
            for pid in $(pidof "$name" 2>/dev/null); do
                echo "VOID_DESKTOP_TASK_STATUS name=$name pid=$pid"
                grep -E '^(Name|State|Uid|Gid|Groups|PPid|Threads):' "/proc/$pid/status" 2>&1
            done
        done
        for f in /home/anon/.xsession-errors /var/log/lightdm/lightdm.log /var/log/lightdm/x-0.log /var/log/Xorg.0.log; do
            if [ -e "$f" ]; then
                echo "VOID_DESKTOP_OBSERVER_FILE $f"
                tail -70 "$f"
            fi
        done
        fi
    fi
    sleep 1
done
echo VOID_DESKTOP_OBSERVER_SERVICE_STATE
void_original_service_snapshot timeout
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
