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
        if phase == "editor":
            # Mousepad is the last newly mapped original GTK toplevel.
            # A missing focus or wrong window must fail the guest file check.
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
