from importlib import import_module
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import patch
import io
import json

probe = import_module("full-alpine-qmp-frame")


class Monitor:
    def __init__(self, path, frame):
        self.path, self.frame = path, frame
        self.count = 0
        self.data = io.BytesIO(b'{"QMP": {}}\r\n{"event":"RESET"}\r\n'
                               b'{"return":{},"id":1}\r\n{"return":{},"id":2}\r\n')

    def __enter__(self): return self
    def __exit__(self, *_): pass
    def settimeout(self, timeout): assert timeout == 3
    def connect(self, address): assert address == "local-test"
    def makefile(self, mode): assert mode == "rb"; return self.data

    def sendall(self, data):
        self.count += 1
        message = json.loads(data)
        if self.count == 1:
            assert message == {"id": 1, "execute": "qmp_capabilities"}
        else:
            assert message == {"id": 2, "execute": "screendump",
                               "arguments": {"filename": str(self.path)}}
            self.path.write_bytes(self.frame)


window_lines = '''
     0x999 "Not QEMU": ()  40x1+0+0  +0+0
     0x11 "QEMU (test)": ("qemu" "Qemu")  40x1+0+0  +0+0
     0x12 "QEMU": ("qemu" "Qemu")  40x1+0+0  +0+0
'''
rgb = b"\n\x10\xff" + b"\x00\x00\x00" * 39
assert probe.qemu_window_ids(window_lines) == ["0x11", "0x12"]


def command(args, **_):
    if args[:3] == ["xwininfo", "-root", "-tree"]:
        return window_lines
    if args[:2] == ["xwininfo", "-id"]:
        return "  Map State: " + ("IsViewable" if args[2] == "0x12" else "IsUnmapped")
    if args[0] == "identify":
        return "40x1"
    assert args[0] == "convert"
    return rgb


with TemporaryDirectory() as directory:
    ppm = Path(directory) / "test.ppm"
    frame = b"P6\n40 1\n255\n" + rgb
    for invalid in (False, True):
        with patch.object(probe.socket, "socket", return_value=Monitor(ppm, frame[:-1] if invalid else frame)):
            try:
                assert probe.capture("local-test", ppm) == (40, 1, 2, 1) and not invalid
            except ValueError:
                assert invalid and not ppm.exists()
    with patch.object(probe.subprocess, "check_output", side_effect=command), \
         patch.object(probe.subprocess, "run") as run:
        xwd = Path(directory) / "test.xwd"
        assert probe.capture_sdl_window(xwd) == (40, 1, 2, 1)
        assert run.call_args.args[0] == ["xwd", "-id", "0x12", "-silent", "-out", str(xwd)]
print("ALPINE_HOST_SCANOUT_MOCK_CONTRACT_PASS")
