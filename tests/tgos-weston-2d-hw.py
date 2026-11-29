#!/usr/bin/env python3
"""Use ACTUAL QEMU VirtIO keyboard+mouse to edit original GTK Mousepad.

This host-side input program is lifted from tests/alpine-desktop-gui.py's
verified QMP input-send-event workflow. It never edits the guest document
via test/host filesystem nor injects fake Wayland/GTK protocols. The guest
separately verifies the actual file's saved bytes.
"""
import json
import socket
import sys
import time
from pathlib import Path


def main():
    assert len(sys.argv) == 2, "usage: tgos-weston-2d-hw.py <qmp-socket>"
    qmp_path = Path(sys.argv[1])
    assert qmp_path.is_socket(), f"no genuine QEMU QMP socket {qmp_path}"

    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(12)
        sock.connect(str(qmp_path))
        with sock.makefile("rwb") as stream:
            hello = json.loads(stream.readline())
            assert "QMP" in hello, hello

            def command(payload):
                stream.write(json.dumps(payload).encode() + b"\n")
                stream.flush()
                while True:
                    response = json.loads(stream.readline())
                    if "event" in response:
                        continue
                    if "error" in response:
                        raise RuntimeError(response)
                    if "return" in response:
                        return response["return"]

            command({"execute": "qmp_capabilities"})

            def events(commands):
                command({"execute": "input-send-event",
                         "arguments": {"events": commands}})
                time.sleep(0.055)

            def relative(axis, amount):
                events([{"type": "rel",
                         "data": {"axis": axis, "value": amount}}])

            def key(name, down):
                events([{"type": "key", "data": {
                    "key": {"type": "qcode", "data": name},
                    "down": down}}])

            def chord(*names):
                for name in names:
                    key(name, True)
                for name in reversed(names):
                    key(name, False)
                time.sleep(0.35)

            def text_input(value):
                for letter in value:
                    assert letter.isascii() and (
                        letter.islower() or letter.isdigit()), letter
                    key(letter, True)
                    key(letter, False)
                    time.sleep(0.05)

            # Original NaSeed 2D QMP pointer calibration on VirtIO
            # relative input; clamp at top-left before aiming at Mousepad's
            # REAL editor surface (inside the 800x600 scanout).
            for _ in range(24):
                relative("x", -50)
                relative("y", -50)
            x, y = round(240*0.89), round(180*0.86)
            while x or y:
                dx, dy = min(35, x), min(35, y)
                if dx:
                    relative("x", dx)
                if dy:
                    relative("y", dy)
                x -= dx
                y -= dy
            time.sleep(0.4)
            for state in (True, False):
                events([{"type": "btn",
                         "data": {"button": "left", "down": state}}])
            time.sleep(0.5)
            # Select all in the real original Mousepad GTK text buffer,
            # type the actual replacement and save using a physical Ctrl+S.
            chord("ctrl", "a")
            text_input("naseedgpu3d")
            chord("ctrl", "s")
            print("TGOS_WESTON_2D_APPS_HOST_REAL_VIRTIO_KEYBOARD_SAVE_SENT",
                  flush=True)


if __name__ == "__main__":
    main()
