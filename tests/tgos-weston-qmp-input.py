#!/usr/bin/env python3
"""Real QMP keyboard input for the existing Alpine VirGL/GTK desktop acceptance.

Only QEMU input-send-event drives applications. File effects are checked by
the guest after the commands, never forged by this host script.
"""
import json
import os
import struct
import subprocess
from pathlib import Path
import socket
import sys
import time


class QMP:
    def __init__(self, address):
        self.address = str(address)
        self.sock = None
        self.stream = None
        self.serial = 0

    def __enter__(self):
        for _ in range(160):
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.settimeout(25)
                self.sock.connect(self.address)
                break
            except (ConnectionError, OSError):
                self.sock.close()
                time.sleep(0.25)
        else:
            raise RuntimeError("QEMU QMP socket not reachable: " + self.address)
        self.stream = self.sock.makefile("rb")
        greeting = self._read()
        if "QMP" not in greeting:
            raise RuntimeError("not a QMP greeting: " + repr(greeting))
        self.call("qmp_capabilities")
        return self

    def __exit__(self, *_):
        if self.stream:
            self.stream.close()
        if self.sock:
            self.sock.close()

    def _read(self):
        data = self.stream.readline()
        if not data:
            raise RuntimeError("QEMU QMP disconnected")
        return json.loads(data)

    def call(self, command, arguments=None):
        self.serial += 1
        payload = {"execute": command, "id": self.serial}
        if arguments is not None:
            payload["arguments"] = arguments
        self.sock.sendall((json.dumps(payload) + "\n").encode())
        while True:
            reply = self._read()
            if reply.get("id") == self.serial:
                if "error" in reply:
                    raise RuntimeError(str(reply["error"]))
                return reply.get("return")

    def relative(self, axis, value):
        self.call("input-send-event", {"events": [{
            "type": "rel", "data": {"axis": axis, "value": value},
        }]})
        time.sleep(0.045)

    # Reuse the calibrated real QMP REL-mouse navigation from the passed
    # 2D original Alpine GUI test: tests/alpine-desktop-gui.py.
    def move_to(self, x, y):
        for _ in range(24):
            self.relative("x", -50)
            self.relative("y", -50)
        dx, dy = round(x * 0.89), round(y * 0.86)
        while dx or dy:
            step_x, step_y = min(35, dx), min(35, dy)
            if step_x:
                self.relative("x", step_x)
            if step_y:
                self.relative("y", step_y)
            dx -= step_x
            dy -= step_y
        time.sleep(0.35)

    def click(self):
        for down in (True, False):
            self.call("input-send-event", {"events": [{
                "type": "btn", "data": {"button": "left", "down": down},
            }]})
            time.sleep(0.045)

    def double_click(self):
        self.click()
        time.sleep(0.07)
        self.click()
        time.sleep(1.4)

    def key(self, name, down):
        self.call("input-send-event", {"events": [{
            "type": "key", "data": {
                "key": {"type": "qcode", "data": name},
                "down": down,
            },
        }]})
        time.sleep(0.045)

    def chord(self, *keys):
        for key in keys:
            self.key(key, True)
        for key in reversed(keys):
            self.key(key, False)
        time.sleep(0.4)

    def type_text(self, text):
        for ch in text:
            keycode = {" ": "spc", "\n": "ret", ".": "dot", "/": "slash"}.get(ch, ch)
            if not (ch.isascii() and (ch.islower() or ch in " \n./")):
                raise ValueError("unsupported original 2D QMP input: " + repr(ch))
            self.key(keycode, True)
            self.key(keycode, False)
            time.sleep(0.06)


def host_region_pixels(xmin, xmax, ymin, ymax):
    """Read REAL QEMU SDL output through the existing Xvfb display.

    The Thunar path bar is in the screen rectangle checked below. A selected
    icon does not change those path glyphs, preventing false navigation PASS.
    XWD visual is true-color 32bpp in the signed Alpine CI's Xvfb fixture.
    """
    shot = subprocess.run(["xwd", "-root", "-silent"], check=True,
                          stdout=subprocess.PIPE, timeout=18).stdout
    h = struct.unpack(">25I", shot[:100])
    header_size, width, height, bytes_per_line, ncolors = (
        h[0], h[4], h[5], h[12], h[19])
    if (width, height, bytes_per_line) != (1280, 800, 5120):
        raise RuntimeError("unexpected original QEMU SDL Xvfb geometry "
                           + repr((width, height, bytes_per_line)))
    frame_start = header_size + ncolors * 12
    return b"".join(
        shot[frame_start + y * bytes_per_line + xmin * 4:
             frame_start + y * bytes_per_line + xmax * 4]
        for y in range(ymin, ymax))


def host_address_pixels():
    return host_region_pixels(495, 700, 286, 317)


def host_icon_pixels():
    # Images 2 and 3 disappear when Thunar really enters documents.
    # Text entered in the location bar alone cannot satisfy this check.
    return host_region_pixels(520, 750, 355, 465)


def changed_pixels(first, second):
    return sum(first[n:n+4] != second[n:n+4]
               for n in range(0, len(first), 4))


def main():
    if len(sys.argv) != 3 or sys.argv[2] not in ("editor", "fileops", "reopen"):
        raise SystemExit(
            "usage: tgos-weston-qmp-input.py QMP_SOCKET editor|fileops|reopen")
    socket_path, phase = sys.argv[1:]
    with QMP(socket_path) as qmp:
        mice = qmp.call("query-mice")
        print("TGOS_WESTON_2D_APPS_HOST_QMP_MICE: " + repr(mice), flush=True)
        if not any("Virtio" in mouse.get("name", "") and
                   mouse.get("current") for mouse in mice):
            raise RuntimeError("physical VirtIO mouse is not active")

        if phase in ("editor", "reopen"):
            # EXACT physical 2D GUI order, not blind input into an already
            # launched stack of independent GTK windows.
            qmp.move_to(520, 340)
            qmp.click()
            time.sleep(0.7)
            # The old 2D acceptance proved actual key input + Thunar GUI
            # navigation. Do not assume GL mode has identical cursor speed
            # or absolute window placement. Thunar's Ctrl+L opens its own
            # location entry; this is genuine VirtIO keyboard GUI control.
            # Weston may not focus a mapped toplevel automatically: use its
            # real Super+Tab seat cycle as a bounded alternative.
            before = host_address_pixels()
            before_icons = host_icon_pixels()
            navigated = False
            for attempt in range(4):
                if attempt:
                    qmp.chord("meta_l", "tab")
                    time.sleep(0.55)
                qmp.chord("ctrl", "l")
                qmp.chord("ctrl", "a")
                qmp.type_text("/mnt/desktop/documents\n")
                time.sleep(1.2)
                after = host_address_pixels()
                delta = changed_pixels(before, after)
                changed_icons = changed_pixels(before_icons, host_icon_pixels())
                print("TGOS_WESTON_2D_GUI_DOCUMENTS_ADDRESS_DELTA "
                      f"method=keyboard attempt={attempt+1} "
                      f"pixels={delta} icons={changed_icons}", flush=True)
                subprocess.run(
                    ["xwd", "-root", "-silent", "-out",
                     os.path.join(os.path.dirname(socket_path),
                                  f"qmp-documents-attempt-{attempt+1}.xwd")],
                    check=False, timeout=20)
                if delta > 65 and changed_icons > 500:
                    navigated = True
                    break
            if not navigated:
                raise RuntimeError(
                    "real Thunar GUI navigation failed after physical "
                    "Ctrl+L path entry and Weston Super+Tab focus attempts")
            print("TGOS_WESTON_2D_GUI_DOCUMENTS_NAVIGATION_PASS", flush=True)
            # The documents directory has exactly one file, note.txt.
            # Original 2D Xorg acceptance similarly selects the sole file
            # with an ordinary Home/Enter keyboard sequence.
            # On genuine ext4, the original Thunar/MIME/Mousepad startup
            # takes real disk IO and can outlast the former fixed 2s delay.
            # Sending Ctrl+A into a still-mapping window lost all GUI edits.
            # Wait for a visible *different* and *stable* original editor
            # before injecting physical QMP keyboard input.
            folder_frame = host_region_pixels(290, 770, 215, 460)
            qmp.chord("home")
            qmp.chord("ret")
            stable = 0
            last = None
            ready = False
            for attempt in range(90):
                time.sleep(0.5)
                current = host_region_pixels(290, 770, 215, 460)
                changed = changed_pixels(folder_frame, current)
                drift = changed_pixels(last, current) if last else 999999
                if changed > 10000 and drift < 2000:
                    stable += 1
                    if stable >= 3:
                        ready = True
                        break
                else:
                    stable = 0
                last = current
            if not ready:
                raise RuntimeError(
                    "original Thunar MIME handler did not map a stable "
                    "Mousepad GUI before QMP editing")
            print("TGOS_WESTON_2D_GUI_NOTE_EDITOR_VISIBLE_STABLE_PASS "
                  f"frames={attempt+1} delta={changed} drift={drift}",
                  flush=True)
            print("TGOS_WESTON_2D_GUI_NOTE_GUI_OPEN_SENT", flush=True)
            if phase == "reopen":
                # The second boot only OPENS the persisted document through
                # the unmodified Thunar/MIME handler; it must not type a new
                # test string or modify the ext4 file through the guest shell.
                print("TGOS_WESTON_EXT4_HOST_REOPEN_SENT", flush=True)
                return
            qmp.move_to(240, 180)
            qmp.click()
            time.sleep(0.6)
            qmp.chord("ctrl", "a")
            qmp.type_text("naseed gui roundtrip\n")
            qmp.chord("ctrl", "s")
            print("TGOS_WESTON_2D_GUI_MOUSEPAD_SAVE_SENT", flush=True)
        else:
            # Original accepted 2D Round 9 Thunar copy + rename sequence.
            qmp.chord("ctrl", "w")
            time.sleep(1.0)
            qmp.move_to(230, 230)
            qmp.click()
            qmp.chord("ctrl", "c")
            qmp.chord("alt", "up")
            time.sleep(0.8)
            qmp.chord("ctrl", "v")
            time.sleep(1.0)
            # The VirGL regression root contains three real PNG/folder
            # fixtures besides the copied note. Unlike the old 2D rootfs,
            # End selects the last PNG, NOT note.txt. Thunar sorts items by
            # name: Home -> documents, Right -> note.txt. Select precisely
            # the copied note before F2; only the GUI is allowed to rename.
            qmp.chord("home")
            qmp.chord("right")
            qmp.chord("f2")
            time.sleep(0.65)
            qmp.chord("ctrl", "a")
            qmp.type_text("archived.txt\n")
            print("TGOS_WESTON_2D_GUI_FILE_COPY_RENAME_SENT", flush=True)


if __name__ == "__main__":
    main()
