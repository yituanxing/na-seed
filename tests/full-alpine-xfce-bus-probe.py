#!/usr/bin/env python3
"""Post-failure observations of actual Alpine session processes and buses."""
import os
from pathlib import Path
import pwd
import re
import subprocess
import sys

STAT_LIMIT = 4096
UNIX_LIMIT = 256 * 1024
DAEMON_LIMIT = 8
LISTENER_LIMIT = 4
SYSTEM_ADDRESSES = ("/run/dbus/system_bus_socket", "/var/run/dbus/system_bus_socket")


def read_small(path, limit):
    with path.open("r", encoding="ascii", errors="replace") as stream:
        value = stream.read(limit + 1)
    if len(value) > limit:
        raise OSError("limit exceeded")
    return value


def listener_addresses(table):
    for row in table.splitlines()[1:]:
        fields = row.split(maxsplit=7)
        if len(fields) != 8 or not fields[6].isdigit():
            continue
        try:
            flags, socktype, state = (int(fields[i], 16) for i in (3, 4, 5))
        except ValueError:
            continue
        if flags & 0x10000 and socktype == 1 and state == 1:
            yield int(fields[6]), fields[7]


def socket_inodes(fd_directory):
    for fd in fd_directory.iterdir():
        try:
            match = re.fullmatch(r"socket:\[([0-9]+)\]", os.readlink(fd))
        except OSError:
            continue
        if match:
            yield int(match[1])


def classify(name, daemon_uid, desktop_uid):
    if name in SYSTEM_ADDRESSES:
        return "system", f"unix:path={name}"
    if daemon_uid != desktop_uid:
        return None
    if re.fullmatch(r"@?/tmp/dbus-[A-Za-z0-9_-]+", name):
        return ("desktop", f"unix:abstract={name[1:]}" if name.startswith("@")
                else f"unix:path={name}")
    path = f"/run/user/{desktop_uid}/bus"
    if name == path:
        return "desktop", f"unix:path={path}"
    return None


def proc_uid(procdir):
    match = re.search(r"^Uid:\s+[0-9]+\s+([0-9]+)\b",
                      read_small(procdir / "status", STAT_LIMIT), re.MULTILINE)
    if not match:
        raise OSError("missing effective UID")
    return int(match[1])


def process_state(text):
    # comm is parenthesized and can contain spaces and literal parentheses.
    prefix, separator, data = text.rpartition(") ")
    if not separator or " (" not in prefix:
        raise ValueError("invalid stat")
    pid, _ = prefix.split(" (", 1)
    fields = data.split()
    if len(fields) < 18 or fields[0] not in ("R", "S", "D", "T", "t", "Z", "I", "X"):
        raise ValueError("invalid stat fields")
    return int(pid), fields[0], int(fields[11]) + int(fields[12]), int(fields[17])


def snapshot(proc, desktop_uid, pids):
    try:
        addresses = dict(listener_addresses(read_small(proc / "net/unix", UNIX_LIMIT)))
    except OSError:
        print("ALPINE_XFCE_BUS_DISCOVERY status=proc-net-unix-unavailable", flush=True)
        addresses = {}
    found = {}
    for role, pid in pids:
        procdir = proc / str(pid)
        try:
            number, state, ticks, threads = process_state(
                read_small(procdir / "stat", STAT_LIMIT))
            if number != pid:
                continue
        except (OSError, ValueError):
            print(f"ALPINE_XFCE_PROC role={role} pid={pid} status=unavailable", flush=True)
            continue
        print(f"ALPINE_XFCE_PROC role={role} pid={pid} state={state} "
              f"cpu_ticks={ticks} threads={threads}", flush=True)
        if role != "dbus-daemon":
            continue
        try:
            # Only accept real listening stream sockets owned by this live
            # daemon. Never infer an existing bus from a stale PID/address file.
            if read_small(procdir / "comm", 64).strip() != "dbus-daemon":
                continue
            uid = proc_uid(procdir)
            for inode in socket_inodes(procdir / "fd"):
                if inode not in addresses:
                    continue
                candidate = classify(addresses[inode], uid, desktop_uid)
                if candidate:
                    found.setdefault(candidate, set()).add(pid)
        except OSError:
            print(f"ALPINE_XFCE_BUS_DISCOVERY pid={pid} status=proc-fds-unavailable",
                  flush=True)
    return found


def query_owner(address, name, account="desktop"):
    # Talking ONLY to the D-Bus daemon (not the referenced service) cannot
    # autostart it or route to a replacement session daemon.
    command = ["dbus-send", f"--bus={address}", "--print-reply", "--reply-timeout=2300",
               "--dest=org.freedesktop.DBus", "/org/freedesktop/DBus",
               "org.freedesktop.DBus.GetConnectionUnixProcessID", f"string:{name}"]
    try:
        creds = {}
        if account is not None:
            creds.update(user=account, group=pwd.getpwnam(account).pw_gid, extra_groups=[])
        result = subprocess.run(command, capture_output=True, text=True, timeout=4,
                                env={"PATH": "/usr/bin:/bin"}, **creds)
    except subprocess.TimeoutExpired:
        return "timeout", None
    except OSError:
        return "send-unavailable", None
    if result.returncode == 0:
        owner = re.search(r"^\s*uint32 ([1-9][0-9]*)\s*$", result.stdout, re.MULTILINE)
        return ("owner", int(owner[1])) if owner else ("unexpected-reply", None)
    for suffix, label in (("NameHasNoOwner", "unowned"), ("NoReply", "timeout"),
                          ("AccessDenied", "denied"), ("Disconnected", "disconnected")):
        if f"org.freedesktop.DBus.Error.{suffix}" in result.stderr:
            return label, None
    return "connection-or-query-error", None


def unique_pid_rows(text):
    """Use only unique authenticated peers and explicit bus-reported PIDs."""
    pids = set()
    known = unknown = 0
    for line in text.splitlines():
        fields = line.split(maxsplit=2)
        if len(fields) < 2 or not re.fullmatch(r":[0-9]+\.[0-9]+", fields[0]):
            continue
        raw_pid = fields[1]
        if not raw_pid.isascii() or not raw_pid.isdigit() or len(raw_pid) > 10:
            unknown += 1
            continue
        pid = int(raw_pid)
        if not 0 < pid < 2**31:
            unknown += 1
            continue
        known += 1
        pids.add(pid)
    return known, unknown, pids


def query_clients(address, account="desktop"):
    # The existing bus reports credentials for its already connected peers.
    # Do not ask /proc to infer peers or send messages to names being listed.
    command = ["busctl", f"--address={address}", "--no-pager", "--no-legend",
               "--unique", "--full", "--augment-creds=no", "--timeout=2s", "list"]
    try:
        creds = {}
        if account is not None:
            creds.update(user=account, group=pwd.getpwnam(account).pw_gid, extra_groups=[])
        result = subprocess.run(command, capture_output=True, text=True, timeout=5,
                                env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"}, **creds)
    except subprocess.TimeoutExpired:
        return "timeout", 0, 0, set()
    except OSError:
        return "list-unavailable", 0, 0, set()
    if result.returncode:
        return "connection-or-query-error", 0, 0, set()
    if len(result.stdout) > UNIX_LIMIT:
        return "reply-over-limit", 0, 0, set()
    known, unknown, pids = unique_pid_rows(result.stdout)
    # The listing connection itself ordinarily has a unique name. An
    # empty/unrecognized reply is not evidence a target uses neither bus.
    return ("observed" if known else "no-pid-credentials"), known, unknown, pids


def live_xfwm_property(address, prop, allowed, account="desktop"):
    """Read only the existing Xfwm channel on the identified desktop bus."""
    try:
        result = subprocess.run(
            ["xfconf-query", "-c", "xfwm4", "-p", prop],
            capture_output=True, text=True, timeout=5, user=account,
            group=pwd.getpwnam(account).pw_gid, extra_groups=[],
            env={"PATH": "/usr/bin:/bin", "LC_ALL": "C",
                 "HOME": pwd.getpwnam(account).pw_dir,
                 "DBUS_SESSION_BUS_ADDRESS": address})
    except (OSError, subprocess.TimeoutExpired):
        return "unavailable"
    mode = result.stdout.strip()
    return mode if not result.returncode and mode in allowed else "unknown"


def main(argv):
    roles = ("xfwm4", "xfce4-session", "xfconfd", "Xorg", "dbus-daemon", "elogind")
    if not argv or len(argv) != 2 * len(roles):
        raise SystemExit("expected one PID-list pair per Alpine desktop role")
    pids = []
    for i, role in enumerate(roles):
        if argv[2 * i] != role:
            raise SystemExit("invalid role")
        for value in argv[2 * i + 1].split()[:DAEMON_LIMIT]:
            if value.isascii() and value.isdigit() and 0 < int(value) < 2**31:
                pids.append((role, int(value)))
    found = snapshot(Path("/proc"), pwd.getpwnam("desktop").pw_uid, pids)
    print(f"ALPINE_XFCE_BUS_DISCOVERY system={sum(k[0] == 'system' for k in found)} "
          f"desktop={sum(k[0] == 'desktop' for k in found)}", flush=True)
    matched_buses = []
    for (kind, address), daemon_pids in sorted(found.items(), reverse=True)[:LISTENER_LIMIT]:
        names = (("org.freedesktop.login1", "org.freedesktop.PolicyKit1") if kind == "system"
                 else ("org.xfce.Xfconf", "org.xfce.SessionManager"))
        daemon_ids = ",".join(str(p) for p in sorted(daemon_pids))
        owners = {}
        for name in names:
            status, pid = query_owner(address, name)
            owners[name] = pid if status == "owner" else None
            print(f"ALPINE_XFCE_BUS kind={kind} daemon_pids={daemon_ids} "
                  f"name={name} status={status} owner_pid={pid or 0}", flush=True)
        status, known, unknown, connected = query_clients(address)
        print(f"ALPINE_XFCE_BUS_CLIENTS kind={kind} daemon_pids={daemon_ids} "
              f"status={status} known={known} unknown={unknown}", flush=True)
        wm_pids = set(pid for role, pid in pids if role == "xfwm4")
        if (kind == "desktop" and status == "observed" and wm_pids & connected and
                owners.get("org.xfce.Xfconf")):
            matched_buses.append((address, daemon_ids))
        for role, pid in pids:
            if role not in ("xfwm4", "xfce4-session", "xfconfd", "elogind"):
                continue
            if pid in connected:
                state = "listed"
            elif status == "observed" and not unknown:
                state = "not-listed"
            else:
                state = "unknown"
            print(f"ALPINE_XFCE_BUS_CLIENT kind={kind} daemon_pids={daemon_ids} "
                  f"role={role} pid={pid} state={state}", flush=True)

    if len(matched_buses) == 1:
        address, daemon_ids = matched_buses[0]
        vblank = live_xfwm_property(address, "/general/vblank_mode",
                                    ("auto", "off", "glx", "xpresent"))
        enabled = live_xfwm_property(address, "/general/use_compositing",
                                     ("true", "false"))
        print(f"ALPINE_XFWM_LIVE_VBLANK daemon_pids={daemon_ids} mode={vblank}",
              flush=True)
        print(f"ALPINE_XFWM_LIVE_COMPOSITING daemon_pids={daemon_ids} use_compositing={enabled}",
              flush=True)
    else:
        print(f"ALPINE_XFWM_LIVE_VBLANK mode=unconfirmed candidate_buses={len(matched_buses)}",
              flush=True)
        print("ALPINE_XFWM_LIVE_COMPOSITING use_compositing=unconfirmed", flush=True)


if __name__ == "__main__":
    main(sys.argv[1:])
