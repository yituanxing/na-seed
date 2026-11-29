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
        time.sleep(0.09)

    def focus_editor(self):
        # Match the existing 2D hardware-input workflow: move the *real*
        # VirtIO mouse to a known corner, then into Mousepad's text area.
        # The accepted QEMU screenshot shows this area around guest (240,180).
        for _ in range(24):
            self.relative("x", -50)
            self.relative("y", -50)
        for axis, distance in (("x", 214), ("y", 155)):
            while distance:
                delta = min(35, distance)
                self.relative(axis, delta)
                distance -= delta
        time.sleep(0.45)
        # A Wayland compositor is not required to focus a new window merely
        # because it mapped. The already-verified native DRM regression
        # similarly uses bounded, repeated physical clicks for this reason.
        for attempt in range(3):
            for down in (True, False):
                self.call("input-send-event", {"events": [{
                    "type": "btn", "data": {"button": "left", "down": down},
                }]})
                time.sleep(0.13)
            time.sleep(0.85)
            print(f"TGOS_WESTON_2D_APPS_HOST_QMP_FOCUS_CLICK_{attempt+1}", flush=True)
        print("TGOS_WESTON_2D_APPS_HOST_QMP_MOUSE_FOCUS_SENT", flush=True)

    def key(self, name, down):
        self.call("input-send-event", {"events": [{
            "type": "key", "data": {
                "key": {"type": "qcode", "data": name},
                "down": down,
            },
        }]})
        time.sleep(0.09)

    def chord(self, *keys):
        for key in keys:
            self.key(key, True)
        for key in reversed(keys):
            self.key(key, False)
        time.sleep(0.5)

    def type_text(self, text):
        for char in text:
            key = {" ": "spc", "\n": "ret"}.get(char, char)
            if not (len(char) == 1 and (char.islower() or char in " \n")):
                raise ValueError("unsupported QMP test character: " + repr(char))
            self.chord(key)


def main():
    if len(sys.argv) != 3 or sys.argv[2] not in ("editor", "folder"):
        raise SystemExit("usage: tgos-weston-qmp-input.py QMP_SOCKET editor|folder")
    socket_path, phase = sys.argv[1:]
    with QMP(socket_path) as qmp:
        try:
            mice = qmp.call("query-mice")
            print("TGOS_WESTON_2D_APPS_HOST_QMP_MICE: " + repr(mice),
                  flush=True)
        except RuntimeError as error:
            print("TGOS_WESTON_2D_APPS_HOST_QMP_MICE_UNAVAILABLE: "
                  + str(error), flush=True)
        if phase == "editor":
            # Focus the real GTK text area with QEMU VirtIO mouse hardware,
            # then drive the keyboard. Mere top-level mapping is not focus.
            qmp.focus_editor()
            qmp.chord("ctrl", "a")
            qmp.type_text("naseed gpu desktop works")
            qmp.chord("ctrl", "s")
        else:
            # Mousepad closes; the previously mapped GTK file manager receives
            # Ctrl+Shift+N. The guest must observe a new real directory.
            qmp.chord("alt", "f4")
            time.sleep(1.0)
            qmp.chord("ctrl", "shift", "n")
            time.sleep(0.8)
            qmp.type_text("newfolder\n")
    print("TGOS_WESTON_2D_APPS_HOST_QMP_" + phase.upper() + "_SENT", flush=True)


if __name__ == "__main__":
    main()
