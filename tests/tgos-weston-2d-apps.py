#!/usr/bin/env python3
"""Replay EXACT original Alpine 2D GUI apps on existing Weston VirGL session.

Sources: tests/alpine-root.sh (OpenRC Weston/Pixman + Thunar, Mousepad, D-Bus),
tests/alpine-root.sh Xorg/Openbox rounds (PCManFM, Mousepad, D-Bus).
No synthetic app/renderer or substitute GUI. Application windows are measured
in the real KMS display framebuffer by the caller, and the QEMU HOST screenshot
is verified by tests/tgos-render-alpine.sh.
"""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import time
import zlib


def png_chunk(tag, content):
    return (struct.pack(">I", len(content)) + tag + content +
            struct.pack(">I", zlib.crc32(tag + content) & 0xffffffff))


def run_replay(env, weston, app_window, require, show_file):
    base = Path("/run/desktop")
    documents = base / "documents"
    documents.mkdir(parents=True, exist_ok=True)
    note = documents / "note.txt"
    note.write_text("NaSeed real 2D-to-3D application parity\n"
                    "Original Alpine Thunar / PCManFM / Mousepad / D-Bus\n")
    require(note.read_text().startswith("NaSeed real 2D-to-3D"),
            "real writable desktop rootfs not accessible")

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

    # Reproduce the THREE original signed Alpine applications, not only
    # weston-editor. They run on the *same* Weston --renderer=gl compositor.
    applications = []
    for title, argv, label in (
        ("original 2D Thunar file manager", ["thunar", str(base)],
         "2D_APPS_GTK_THUNAR"),
        ("original 2D PCManFM file manager", ["pcmanfm", str(base)],
         "2D_APPS_GTK_PCMANFM"),
        ("original 2D Mousepad GTK editor", ["mousepad", str(note)],
         "2D_APPS_GTK_MOUSEPAD"),
    ):
        proc = app_window(title, argv, label, required_pixels=500,
                          wait_seconds=75.0)
        applications.append((title, proc, Path("/run/tgos-" + label + ".log")))
        require(note.read_text().startswith("NaSeed real 2D-to-3D"),
                "original GTK programs unexpectedly corrupted user note")
        require(weston.poll() is None,
                f"Weston VirGL died while launching {title}")

    # Optional deeper acceptance from the ORIGINAL 2D GUI workflow:
    # only the QEMU host's hardware keyboard/mouse may mutate Mousepad's
    # open document. Python inside NaSeed is strictly a READ-ONLY observer.
    # A 2D application window does not count as functionally equivalent until
    # the actual VirtIO input -> Wayland -> GTK -> filesystem save works.
    if Path("/root/tgos_weston_2d_gui_input.flag").exists():
        print("TGOS_WESTON_2D_APPS_HW_INPUT_READY", flush=True)
        expected = "naseedgpu3d"
        deadline = time.monotonic() + 110
        while time.monotonic() < deadline:
            if note.read_text().strip() == expected:
                break
            require(weston.poll() is None,
                    "real Weston VirGL exited during physical GUI file save")
            for title, proc, logfile in applications:
                if proc.poll() is not None:
                    show_file(logfile)
                require(proc.poll() is None,
                        f"{title} died during physical keyboard edit/save")
            time.sleep(0.5)
        require(note.read_text().strip() == expected,
                "QMP physical VirtIO mouse/key -> Mousepad Ctrl+S did not "
                "write expected content to the ACTUAL guest note")
        print("TGOS_WESTON_2D_APPS_HW_MOUSEPAD_SAVED_PASS", flush=True)

    # Real simultaneous multiwindow desktop session rather than rapidly
    # killing isolated apps. Take the host QEMU screenshot during this hold.
    time.sleep(4)
    for title, proc, logfile in applications:
        if proc.poll() is not None:
            show_file(logfile)
        require(proc.poll() is None,
                f"original 2D app {title} exited during VirGL multiwindow "
                f"desktop: exit={proc.poll()}")
    require(weston.poll() is None, "VirGL compositor exited during GTK replay")
    print("TGOS_WESTON_2D_APPS_REAL_DESKTOP_PASS", flush=True)
    print("TGOS_WESTON_2D_APPS_ALL_ORIGINAL_APPS_STABLE_PASS", flush=True)

    # The Xorg round already proved QMP/VirtIO physical input through the
    # original GTK programs. Reuse that path on the actual VirGL session:
    # the host sends QMP keyboard events, only the guest checks file effects.
    expected_text = "naseed gpu desktop works"
    print("TGOS_WESTON_2D_APPS_QMP_EDITOR_READY", flush=True)
    editor_saved = False
    for _ in range(100):
        if note.read_text() == expected_text:
            editor_saved = True
            break
        require(weston.poll() is None, "Weston died during QMP GTK editing")
        require(applications[-1][1].poll() is None,
                "Mousepad died before QMP keyboard save")
        time.sleep(0.5)
    if not editor_saved:
        print("TGOS_WESTON_2D_APPS_QMP_EDITOR_ACTUAL_FILE: "
              + repr(note.read_text()[:180]), flush=True)
    require(editor_saved,
            "QMP keyboard did not modify and save the original Mousepad document")
    print("TGOS_WESTON_2D_APPS_QMP_EDITOR_SAVED_PASS", flush=True)

    # The host closes Mousepad through the window manager and sends the
    # PCManFM/Thunar new-folder accelerator. A fresh on-disk directory is
    # required, not a dialog screenshot or a synthetic guest-side mkdir.
    folder = base / "newfolder"
    require(not folder.exists(), "GUI folder fixture already exists")
    print("TGOS_WESTON_2D_APPS_QMP_FOLDER_READY", flush=True)
    folder_created = False
    for _ in range(180):
        if folder.is_dir():
            folder_created = True
            break
        require(weston.poll() is None, "Weston died during GUI folder creation")
        time.sleep(0.5)
    require(folder_created,
            "QMP keyboard did not create a directory through the file manager")
    print("TGOS_WESTON_2D_APPS_QMP_FOLDER_CREATED_PASS", flush=True)
