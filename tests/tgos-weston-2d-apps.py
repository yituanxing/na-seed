#!/usr/bin/env python3
"""Replay EXACT original Alpine 2D GUI apps on existing Weston VirGL session.

Sources: tests/alpine-root.sh (OpenRC Weston/Pixman + Thunar, Mousepad, D-Bus),
tests/alpine-root.sh Xorg/Openbox rounds (PCManFM, Mousepad, D-Bus).
No synthetic app/renderer or substitute GUI. Application windows are measured
in the real KMS display framebuffer by the caller, and the QEMU HOST screenshot
is verified by tests/tgos-render-alpine.sh.
"""
import os
import select
import threading
from pathlib import Path
import shutil
import struct
import subprocess
import time
import zlib


def png_chunk(tag, content):
    return (struct.pack(">I", len(content)) + tag + content +
            struct.pack(">I", zlib.crc32(tag + content) & 0xffffffff))


def start_real_input_probe():
    """Observe real /dev/input packets without consuming Weston's evdev data.

    NaSeed evdev has independent per-open queues (same as Linux). This is a
    read-only second client: it never writes/injects a guest input event.
    """
    counts = [0, 0]
    samples = [[], []]
    stop = threading.Event()
    def sample():
        fds = []
        try:
            for name in ("event0", "event1"):
                fds.append(os.open("/dev/input/" + name,
                                   os.O_RDONLY | os.O_NONBLOCK))
            packet_size = struct.calcsize("@llHHi")
            while not stop.is_set():
                ready, _, _ = select.select(fds, [], [], 0.1)
                for fd in ready:
                    idx = fds.index(fd)
                    try:
                        data = os.read(fd, packet_size * 64)
                    except BlockingIOError:
                        continue
                    if len(data) % packet_size:
                        print("TGOS_WESTON_EVDEV_BAD_PACKET size="
                              + str(len(data)), flush=True)
                    for off in range(0, len(data) - packet_size + 1,
                                     packet_size):
                        _, _, typ, code, value = struct.unpack_from(
                            "@llHHi", data, off)
                        counts[idx] += 1
                        if len(samples[idx]) < 10:
                            samples[idx].append((typ, code, value))
        except Exception as error:
            print("TGOS_WESTON_EVDEV_PROBE_ERROR: "
                  + repr(error), flush=True)
        finally:
            for fd in fds:
                os.close(fd)
    thread = threading.Thread(target=sample, daemon=True)
    thread.start()
    return stop, thread, counts, samples


def report_input_probe(stop, thread, counts, samples):
    stop.set()
    thread.join(timeout=3)
    print("TGOS_WESTON_REAL_QMP_EVDEV_COUNTS"
          f" keyboard={counts[0]} pointer={counts[1]}"
          f" sample_keyboard={samples[0]!r}"
          f" sample_pointer={samples[1]!r}", flush=True)


def run_replay(env, weston, app_window, require, show_file, snapshot_fb):
    # The physical VirtIO-Blk/lwext4 backend already mounts an actual ext4
    # volume at /mnt.  A tmpfs test would lose the bytes after reboot and
    # could never prove real desktop persistence. Fail closed without it.
    require(Path("/mnt/desktop-persistence.marker").read_text().strip() ==
            "naseed-original-alpine-virgl-ext4",
            "missing real mounted ext4 GUI persistence disk")
    base = Path("/mnt/desktop")
    documents = base / "documents"
    require(documents.is_dir(), "original ext4 desktop directory missing")
    note = documents / "note.txt"
    archived = base / "archived.txt"
    original = ("NaSeed real 2D-to-3D application parity\n"
                "Original Alpine Thunar / PCManFM / Mousepad / D-Bus\n")
    expected = "naseed gui roundtrip"
    contents = note.read_text()
    first_boot = contents == original and not archived.exists()
    reboot = contents.strip() == expected and archived.is_file()
    require(first_boot or reboot,
            "on-disk desktop state not recognized; refusing to overwrite data")
    print("TGOS_WESTON_EXT4_PHYSICAL_DISK_PASS phase=" +
          ("edit" if first_boot else "reopen"), flush=True)

    # Same signed package components as the existing full 2D GUI acceptance.
    # Rebuild targets' post-install MIME/icon/GSettings caches on the HOST,
    # then validate real PNG decoding inside NaSeed before launching GTK3.
    thumbnailer = shutil.which("gdk-pixbuf-thumbnailer")
    require(thumbnailer is not None,
            "original Alpine GdkPixbuf thumbnailer missing")
    png = (bytes([137,80,78,71,13,10,26,10]) +
           png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1,1,8,6,0,0,0)) +
           png_chunk(b"IDAT", zlib.compress(bytes([0,240,64,32,255]))) +
           png_chunk(b"IEND", b""))
    source_png = base / "original-pixbuf.png"
    decoded_png = base / "real-gdkpixbuf-decoded.png"
    source_png.write_bytes(png)
    thumbnail = subprocess.run(
        [thumbnailer, "-s", "16", str(source_png), str(decoded_png)],
        env=env, capture_output=True, text=True, timeout=20)
    require(thumbnail.returncode == 0 and decoded_png.stat().st_size > 24,
            "original Alpine GdkPixbuf PNG decode failed: "
            + thumbnail.stderr[-1600:])
    print("TGOS_WESTON_2D_APPS_REAL_GDK_PIXBUF_PNG_PASS", flush=True)

    daemon = shutil.which("dbus-daemon")
    sender = shutil.which("dbus-send")
    require(daemon is not None and sender is not None,
            "original Alpine D-Bus session tools missing")
    created = subprocess.run(
        [daemon, "--session", "--fork", "--print-address=1",
         "--print-pid=1"],
        env=env, capture_output=True, text=True, timeout=15)
    require(created.returncode == 0,
            "original D-Bus session failed: " + created.stderr[-2000:])
    lines = [x.strip() for x in created.stdout.splitlines() if x.strip()]
    require(len(lines) >= 2 and lines[0].startswith("unix:"),
            "original D-Bus session did not provide real address/PID: "
            + repr(lines))
    env["DBUS_SESSION_BUS_ADDRESS"] = lines[0]
    reply = subprocess.run(
        [sender, "--session", "--print-reply",
         "--dest=org.freedesktop.DBus", "/org/freedesktop/DBus",
         "org.freedesktop.DBus.ListNames"],
        env=env, capture_output=True, text=True, timeout=15)
    require(reply.returncode == 0 and "org.freedesktop.DBus" in reply.stdout,
            "real session bus ListNames rejected: " + reply.stderr[-2000:])
    print("TGOS_WESTON_2D_APPS_DBUS_SESSION_PASS", flush=True)

    if reboot:
        # This process is running in a DIFFERENT QEMU boot on the exact same
        # physical ext4 disk. Only the GUI can open the existing file.
        require(archived.read_text().strip() == expected,
                "ext4 archive content missing after independent reboot")
        require((base / "vtetermok").is_file(),
                "original Xfce VTE shell command not durable across reboot")
        print("TGOS_WESTON_EXT4_REOPEN_VTE_COMMAND_PERSISTED_PASS", flush=True)
        thunar = app_window(
            "restarted original Alpine Thunar", ["thunar", str(base)],
            "EXT4_REOPEN_THUNAR", required_pixels=500, wait_seconds=75.0)
        # app_window already proved the original file manager is visible.
        # Capture the true KMS framebuffer before QMP navigates in Thunar.
        # A pidof hit alone does NOT prove the MIME-launched editor displayed.
        before_open = snapshot_fb()
        print("TGOS_WESTON_EXT4_QMP_REOPEN_READY", flush=True)
        deadline = time.monotonic() + 105
        mousepad_pids = []
        observed_pixels = 0
        while time.monotonic() < deadline:
            require(weston.poll() is None and thunar.poll() is None,
                    "rebooted Alpine GUI or compositor died before reopening")
            pidof = subprocess.run(["pidof", "mousepad"], capture_output=True,
                                   text=True, timeout=8)
            if pidof.returncode == 0:
                mousepad_pids = [int(x) for x in pidof.stdout.split()
                                if x.isdigit()]
                frame = snapshot_fb()
                observed_pixels = sum(
                    before_open[i:i+4] != frame[i:i+4]
                    for i in range(0, len(frame), 4))
                # Original Mousepad redraws >150k pixels in the established
                # VirGL GUI test. The changed Thunar location bar/icons alone
                # cannot satisfy this threshold.
                if mousepad_pids and observed_pixels >= 50000:
                    break
            time.sleep(0.5)
        require(mousepad_pids and observed_pixels >= 50000,
                "MIME-launched Mousepad never displayed a real new KMS window")
        print("TGOS_WESTON_EXT4_REOPEN_MOUSEPAD_DISPLAY_CHANGED_PIXELS: "
              + str(observed_pixels), flush=True)
        print("TGOS_WESTON_EXT4_REOPEN_WINDOW_VISIBLE_PASS", flush=True)
        # Leave the real window present long enough for host SDL/XWD
        # verification, then perform normal GUI-session shutdown before
        # the kernel's strict ext4 final-unmount/durability gate.
        time.sleep(4)
        require(note.read_text().strip() == expected,
                "rebooted original Mousepad did not preserve ext4 note bytes")
        require(archived.read_text().strip() == expected,
                "rebooted desktop lost the physically renamed ext4 archive")
        # Mousepad was spawned by original Thunar, not by Python Popen.
        # A voluntary SIGTERM is not a durable-shutdown oracle: some real
        # GTK services defer termination or remain as reparented children.
        # Do NOT declare they quit while pidof can still see them, and do
        # NOT fail before NaSeed's real post-PID1 scheduler quiescence runs.
        # The kernel's existing nas_signal_shutdown_users() must release
        # every remaining File/VMA owner before lwext4_umount. The host
        # separately requires [LWEXT4 PID1 QUIESCED], clean ext4 unmount,
        # QEMU exit status 1, e2fsck and offline note/archive bytes.
        print("TGOS_WESTON_EXT4_GUI_SHUTDOWN_DEFERRED_TO_KERNEL_PASS "
              f"mousepad_pids={mousepad_pids!r}", flush=True)
        print("TGOS_WESTON_EXT4_GUI_REOPEN_PASS", flush=True)
        print("TGOS_WESTON_2D_APPS_REAL_DESKTOP_PASS", flush=True)
        print("TGOS_WESTON_2D_APPS_ALL_ORIGINAL_APPS_STABLE_PASS", flush=True)
        return

    # Reuse the VERIFIED original 2D desktop GUI order rather than blindly
    # sending keys to three overlapping GTK windows.
    # Reference: tests/alpine-desktop-gui.py original QMP file-manager flow.
    mimeapps = Path(env["XDG_CONFIG_HOME"]) / "mimeapps.list"
    mimeapps.parent.mkdir(parents=True, exist_ok=True)
    mimeapps.write_text(
        "[Default Applications]\n"
        "text/plain=org.xfce.mousepad.desktop;\n")
    require(Path("/usr/share/applications/org.xfce.mousepad.desktop").exists(),
            "original Alpine Mousepad MIME handler missing")

    applications = []
    thunar = app_window(
        "original 2D Thunar file manager", ["thunar", str(base)],
        "2D_APPS_GTK_THUNAR", required_pixels=500, wait_seconds=75.0)
    applications.append(
        ("original Thunar", thunar, Path("/run/tgos-2D_APPS_GTK_THUNAR.log")))

    probe_stop, probe_thread, probe_counts, probe_samples = start_real_input_probe()
    # True 2D GUI sequence: Thunar -> documents -> note.txt double-click ->
    # Mousepad -> Ctrl+A -> physically typed text -> Ctrl+S.
    print("TGOS_WESTON_2D_APPS_QMP_EDITOR_READY", flush=True)
    deadline = time.monotonic() + 140
    while time.monotonic() < deadline:
        if note.read_text().strip() == expected:
            break
        require(weston.poll() is None, "Weston died during original 2D GUI edit")
        require(thunar.poll() is None, "Thunar died during original 2D GUI edit")
        time.sleep(0.5)
    report_input_probe(probe_stop, probe_thread, probe_counts, probe_samples)
    if note.read_text().strip() != expected:
        print("TGOS_WESTON_2D_APPS_QMP_EDITOR_ACTUAL_FILE: " +
              repr(note.read_text()[:200]), flush=True)
    require(note.read_text().strip() == expected,
            "ORIGINAL Thunar-to-Mousepad QMP GUI roundtrip did not save")
    require(subprocess.run(["pidof", "mousepad"], capture_output=True,
                           timeout=10).returncode == 0,
            "original Mousepad was not started by Thunar GUI")
    print("TGOS_WESTON_2D_APPS_QMP_EDITOR_SAVED_PASS", flush=True)
    print("TGOS_WESTON_2D_APPS_ORIGINAL_THUNAR_MOUSEPAD_GUI_PASS", flush=True)

    # Replay the 2D Round 9 file operations: Ctrl+C, Alt+Up, Ctrl+V,
    # select copied file and F2 rename. These must modify actual FS bytes.
    copied = base / "note.txt"
    require(not archived.exists() and not copied.exists(),
            "2D fileops fixture not clean")
    print("TGOS_WESTON_2D_APPS_QMP_FILEOPS_READY", flush=True)
    deadline = time.monotonic() + 130
    while time.monotonic() < deadline:
        if (archived.exists() and not copied.exists() and
                archived.read_text().strip() == expected):
            break
        require(weston.poll() is None, "Weston died during original 2D fileops")
        require(thunar.poll() is None, "Thunar died during original 2D fileops")
        time.sleep(0.5)
    require(archived.is_file() and not copied.exists() and
            archived.read_text().strip() == expected,
            "ORIGINAL 2D Thunar GUI copy and rename failed")
    # The archive must already be persisted in the real mounted ext4, not
    # copied into the image by the host for the next boot.
    with archived.open("rb") as stream:
        os.fsync(stream.fileno())
    with note.open("rb") as stream:
        os.fsync(stream.fileno())
    print("TGOS_WESTON_EXT4_FIRST_BOOT_FILEOPS_PASS", flush=True)
    require(note.read_text().strip() == expected,
            "fileops modified original source note")
    print("TGOS_WESTON_2D_APPS_QMP_FILEOPS_PASS", flush=True)

    # Keep existing 3D coexisting applications regression, but ONLY after
    # the original GUI roundtrip, so their overlapping windows cannot steal
    # mouse/key focus before the original editor is opened.
    for title, argv, label in (
        ("original 2D PCManFM file manager", ["pcmanfm", str(base)],
         "2D_APPS_GTK_PCMANFM"),
        ("original 2D Mousepad GTK editor", ["mousepad", str(note)],
         "2D_APPS_GTK_MOUSEPAD"),
    ):
        proc = app_window(title, argv, label, required_pixels=500,
                          wait_seconds=75.0)
        applications.append((title, proc, Path("/run/tgos-" + label + ".log")))
        require(note.read_text().strip() == expected,
                "original GTK app damaged saved GUI document")
        require(weston.poll() is None,
                f"Weston VirGL died while launching {title}")

    # Differentiate basic genuine PTY+BusyBox shell process creation from
    # Xfce VTE-specific spawn behavior. This runs original /bin/sh through
    # the real NaSeed /dev/ptmx and /dev/pts implementation, never a fake
    # terminal or direct host-side edit of the GUI verification document.
    master, slave = os.openpty()
    try:
        pty_shell = subprocess.Popen(
            ["/bin/sh", "-c", "printf naseed-pty-shell-ok"],
            stdin=slave, stdout=slave, stderr=slave, env=env)
        os.close(slave)
        slave = -1
        readable, _, _ = select.select([master], [], [], 15.0)
        require(bool(readable), "real Alpine /bin/sh emitted no PTY output")
        received = os.read(master, 512)
        require(b"naseed-pty-shell-ok" in received,
                "real Alpine /bin/sh PTY result incorrect: " + repr(received))
        require(pty_shell.wait(timeout=15) == 0,
                "original /bin/sh subprocess did not exit through PTY")
        print("TGOS_WESTON_MORE_APPS_POSIX_PTY_SHELL_PASS", flush=True)
    finally:
        if slave >= 0:
            os.close(slave)
        os.close(master)

    # A simple openpty() with inherited descriptors does NOT cover VTE's
    # session-leader/controlling-terminal setup. Run a real unmodified Alpine
    # Python -> setsid -> TIOCSCTTY -> execve(/bin/sh) differential probe.
    # This is diagnostic only: it never substitutes for VTE or relaxes the
    # downstream five-original-application acceptance.
    session_master, session_slave = os.openpty()
    session_child = None
    try:
        ctty_code = (
            "import fcntl, os, termios\n"
            "os.setsid()\n"
            "fcntl.ioctl(0, termios.TIOCSCTTY, 0)\n"
            "os.execv('/bin/sh', ['/bin/sh', '-c', "
            "'printf naseed-ctty-shell-ok'])\n"
        )
        session_child = subprocess.Popen(
            [shutil.which("python3") or "/usr/bin/python3", "-c", ctty_code],
            env=env, stdin=session_slave, stdout=session_slave,
            stderr=session_slave)
        os.close(session_slave)
        session_slave = -1
        data = bytearray()
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            readable, _, _ = select.select([session_master], [], [], 0.5)
            if readable:
                try:
                    chunk = os.read(session_master, 512)
                except OSError:  # Linux PTY master EIO after slave close
                    break
                if not chunk:
                    break
                data.extend(chunk)
                if b"naseed-ctty-shell-ok" in data:
                    break
            if session_child.poll() is not None:
                break
        exit_code = session_child.wait(timeout=8)
        print("TGOS_WESTON_VTE_CTTY_DIAGNOSTIC "
              f"exit={exit_code} output={bytes(data)!r}", flush=True)
        require(exit_code == 0 and b"naseed-ctty-shell-ok" in data,
                "Alpine setsid/TIOCSCTTY/execve shell PTY chain failed")
        print("TGOS_WESTON_MORE_APPS_CTTY_EXEC_SHELL_PASS", flush=True)
    finally:
        if session_child is not None and session_child.poll() is None:
            session_child.kill()
            session_child.wait(timeout=8)
        if session_slave >= 0:
            os.close(session_slave)
        os.close(session_master)

    # Exercise Linux's real PTY packet framing, not just successful ioctl.
    # VTE 0.82 enables TIOCPKT during PTY creation and rejects ENOTTY.
    import fcntl
    packet_master, packet_slave = os.openpty()
    try:
        fcntl.ioctl(packet_master, 0x5420, struct.pack("i", 1))
        setting = struct.unpack("i", fcntl.ioctl(
            packet_master, 0x80045438, bytes(4)))[0]
        require(setting == 1, "TIOCGPKT did not report enabled packet mode")
        os.write(packet_slave, b"naseed-packet")
        ready, _, _ = select.select([packet_master], [], [], 5)
        require(bool(ready), "TIOCPKT master never became readable")
        observed = os.read(packet_master, 64)
        require(observed == b"\0naseed-packet",
                "TIOCPKT master read lacked real data prefix: " + repr(observed))
        fcntl.ioctl(packet_master, 0x5420, struct.pack("i", 0))
        require(struct.unpack("i", fcntl.ioctl(
            packet_master, 0x80045438, bytes(4)))[0] == 0,
            "TIOCGPKT did not report disabled packet mode")
        os.write(packet_slave, b"naseed-raw")
        ready, _, _ = select.select([packet_master], [], [], 5)
        require(bool(ready) and os.read(packet_master, 64) == b"naseed-raw",
                "normal master PTY framing changed after TIOCPKT disable")
        print("TGOS_WESTON_MORE_APPS_REAL_TIOCPKT_PASS", flush=True)
    finally:
        os.close(packet_slave)
        os.close(packet_master)

    # Do not launch Ristretto before the interactive terminal: its genuine
    # thumbnail-service warning is a modal GTK toplevel and can occlude VTE.
    # The original Xfce CLI accepts '--execute' followed by the exact child
    # argv; this differs from the prior '--command=/bin/sh' code path. Both
    # variants must still create an unmodified Alpine /bin/sh via VTE/PTY.
    for title, argv, label in (
        ("original Alpine Xfce VTE interactive terminal",
         ["xfce4-terminal", "--disable-server", "--execute", "/bin/sh", "-i"],
         "REAL_XFCE4_TERMINAL"),
    ):
        require(shutil.which(argv[0]) is not None,
                f"signed Alpine {argv[0]} binary absent")
        proc = app_window(title, argv, label, required_pixels=500,
                          wait_seconds=75.0)
        applications.append((title, proc,
                             Path("/run/tgos-" + label + ".log")))
        require(proc.poll() is None and weston.poll() is None,
                f"real Alpine {argv[0]} failed after drawing")
        print("TGOS_WESTON_MORE_APPS_" + label + "_PASS", flush=True)

    # A drawn terminal window is not proof VTE actually launched a PTY
    # child. First REQUIRE a real /bin/sh process, then physical QMP input.
    shell_pids = []
    deadline = time.monotonic() + 45
    while time.monotonic() < deadline:
        ps = subprocess.run(["pidof", "sh"], text=True,
                            capture_output=True, timeout=8)
        if ps.returncode == 0:
            shell_pids = [int(pid) for pid in ps.stdout.split()
                          if pid.isdigit()]
            if shell_pids:
                break
        require(applications[-1][1].poll() is None and weston.poll() is None,
                "Xfce VTE/Weston terminated before spawning real /bin/sh")
        time.sleep(0.5)
    require(shell_pids,
            "Xfce VTE --execute did not spawn original Alpine /bin/sh PTY")
    print("TGOS_WESTON_MORE_APPS_REAL_VTE_PTY_CHILD_READY pids=" +
          repr(shell_pids), flush=True)

    # A terminal window alone is not enough. Inject the actual host QMP
    # VirtIO keyboard into the upstream VTE + PTY + /bin/sh; only the
    # unmodified in-guest shell can create this file.
    terminal_file = base / "vtetermok"
    require(not terminal_file.exists(), "VTE keyboard fixture already exists")
    print("TGOS_WESTON_MORE_APPS_VTE_QMP_INPUT_READY", flush=True)
    deadline = time.monotonic() + 75
    while time.monotonic() < deadline:
        if terminal_file.is_file():
            break
        require(weston.poll() is None and applications[-1][1].poll() is None,
                "real Xfce VTE or VirGL compositor died during input")
        time.sleep(0.4)
    if not terminal_file.is_file():
        show_file(Path("/run/tgos-REAL_XFCE4_TERMINAL.log"))
        probe = subprocess.run(["pidof", "sh"], capture_output=True,
                               text=True, timeout=10)
        print("TGOS_WESTON_VTE_SHELL_PROCESSES "
              f"rc={probe.returncode} pids={probe.stdout.strip()!r}",
              flush=True)
    require(terminal_file.is_file(),
            "QMP VirtIO keyboard did not execute touch in original Xfce VTE shell")
    require(note.read_text().strip() == expected,
            "physical terminal input corrupted the previously saved GTK note")
    print("TGOS_WESTON_MORE_APPS_REAL_XFCE4_VTE_SHELL_INPUT_PASS", flush=True)

    # Finally prove five ORIGINAL Alpine GTK desktop apps coexist on the
    # same live GPU. Ristretto's real modal thumbnail warning is deliberately
    # left intact, never patched or bypassed to make terminal typing pass.
    label = "REAL_RISTRETTO_PNG"
    proc = app_window(
        "original Alpine Ristretto PNG image viewer",
        ["ristretto", str(decoded_png)], label,
        required_pixels=500, wait_seconds=75.0)
    applications.append(("original Alpine Ristretto PNG image viewer", proc,
                         Path("/run/tgos-" + label + ".log")))
    print("TGOS_WESTON_MORE_APPS_REAL_RISTRETTO_PNG_PASS", flush=True)

    # This marker is created ONLY by a physical QMP keyboard command
    # in the real upstream VTE /bin/sh, on the mounted ext4 disk.
    # The second independent boot must prove it survived clean shutdown.
    terminal_file = base / "vtetermok"
    require(terminal_file.is_file(), "VTE Shell result not on real ext4")
    with terminal_file.open("rb") as stream:
        os.fsync(stream.fileno())
    print("TGOS_WESTON_EXT4_REAL_VTE_COMMAND_ON_DISK_PASS", flush=True)

    time.sleep(4)
    for title, proc, logfile in applications:
        if proc.poll() is not None:
            show_file(logfile)
        require(proc.poll() is None,
                f"original GTK app {title} exited: {proc.poll()}")
    require(weston.poll() is None, "VirGL compositor exited during GTK replay")
    print("TGOS_WESTON_2D_APPS_REAL_DESKTOP_PASS", flush=True)
    print("TGOS_WESTON_2D_APPS_ALL_ORIGINAL_APPS_STABLE_PASS", flush=True)
