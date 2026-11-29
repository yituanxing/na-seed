#!/usr/bin/env python3
"""Real QMP keyboard input for the existing Alpine VirGL/GTK desktop acceptance.

Only QEMU input-send-event drives applications. File effects are checked by
the guest after the commands, never forged by this host script.
"""
import json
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
            keycode = {" ": "spc", "\n": "ret", ".": "dot"}.get(ch, ch)
            if not (ch.isascii() and (ch.islower() or ch in " \n.")):
                raise ValueError("unsupported original 2D QMP input: " + repr(ch))
            self.key(keycode, True)
            self.key(keycode, False)
            time.sleep(0.06)


def main():
    if len(sys.argv) != 3 or sys.argv[2] not in ("editor", "fileops"):
        raise SystemExit(
            "usage: tgos-weston-qmp-input.py QMP_SOCKET editor|fileops")
    socket_path, phase = sys.argv[1:]
    with QMP(socket_path) as qmp:
        mice = qmp.call("query-mice")
        print("TGOS_WESTON_2D_APPS_HOST_QMP_MICE: " + repr(mice), flush=True)
        if not any("Virtio" in mouse.get("name", "") and
                   mouse.get("current") for mouse in mice):
            raise RuntimeError("physical VirtIO mouse is not active")

        if phase == "editor":
            # EXACT physical 2D GUI order, not blind input into an already
            # launched stack of independent GTK windows.
            qmp.move_to(520, 340)
            qmp.click()
            time.sleep(0.7)
            qmp.move_to(330, 230)
            qmp.double_click()
            print("TGOS_WESTON_2D_GUI_DOCUMENTS_DOUBLE_CLICK_SENT", flush=True)
            qmp.move_to(330, 230)
            qmp.double_click()
            time.sleep(2.0)
            print("TGOS_WESTON_2D_GUI_NOTE_DOUBLE_CLICK_SENT", flush=True)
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
            qmp.move_to(330, 230)
            qmp.click()
            qmp.chord("ctrl", "c")
            qmp.chord("alt", "up")
            time.sleep(0.8)
            qmp.chord("ctrl", "v")
            time.sleep(1.0)
            qmp.chord("end")
            qmp.chord("f2")
            time.sleep(0.65)
            qmp.chord("ctrl", "a")
            qmp.type_text("archived.txt\n")
            print("TGOS_WESTON_2D_GUI_FILE_COPY_RENAME_SENT", flush=True)


if __name__ == "__main__":
    main()
