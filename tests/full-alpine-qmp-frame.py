"""Read one QEMU console image as evidence separate from SDL/Xvfb."""
import json
import os
import re
import socket
import subprocess

_MAX_FRAME_BYTES = 64 * 1024 * 1024


def ppm_summary(path):
    with path.open("rb") as source:
        raw = source.read(_MAX_FRAME_BYTES + 1)
    match = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", raw)
    if not match or len(raw) > _MAX_FRAME_BYTES:
        raise ValueError("invalid QEMU PPM")
    width, height = map(int, match.groups())
    pos = match.end()
    if not width or not height or len(raw) - pos != width * height * 3:
        raise ValueError("truncated or invalid QEMU PPM")
    black = b"\x00\x00\x00"
    pixels = [raw[i:i + 3] for i in range(pos, len(raw), 37 * 3)]
    return width, height, len(set(pixels)), sum(p != black for p in pixels)


def capture(address, path):
    path.unlink(missing_ok=True)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(3)
        sock.connect(str(address))
        with sock.makefile("rb") as stream:
            def read():
                line = stream.readline(65536)
                if not line.endswith(b"\n"):
                    raise ValueError("QEMU monitor disconnected or message too long")
                reply = json.loads(line)
                if not isinstance(reply, dict):
                    raise ValueError("invalid QEMU monitor reply")
                return reply

            def call(serial, command, args=None):
                request = {"id": serial, "execute": command}
                if args is not None:
                    request["arguments"] = args
                sock.sendall(json.dumps(request).encode() + b"\n")
                for _ in range(6):
                    reply = read()
                    if reply.get("id") == serial:
                        if "error" in reply or "return" not in reply:
                            raise ValueError(f"{command}: {reply.get('error', 'invalid response')}")
                        return
                raise ValueError(f"{command}: no matching QEMU reply")

            if "QMP" not in read():
                raise ValueError("missing QEMU greeting")
            call(1, "qmp_capabilities")
            call(2, "screendump", {"filename": str(path)})
    try:
        return ppm_summary(path)
    except (OSError, ValueError):
        path.unlink(missing_ok=True)
        raise


def qemu_window_ids(tree):
    return re.findall(r'^\s*(0x[0-9a-fA-F]+)\s+"QEMU(?:[ (][^"]*)?"\s*:', tree,
                      flags=re.MULTILINE)


def capture_sdl_window(path):
    """Sample the mapped SDL Window separately from the Xvfb root."""
    path.unlink(missing_ok=True)
    env = dict(os.environ, LC_ALL="C")
    tree = subprocess.check_output(["xwininfo", "-root", "-tree"],
                                   env=env, timeout=4, text=True)
    mapped = []
    for wid in qemu_window_ids(tree)[:8]:
        confirm = subprocess.check_output(["xwininfo", "-id", wid],
                                          env=env, timeout=4, text=True)
        if re.search(r"^\s*Map State: IsViewable\s*$", confirm, re.MULTILINE):
            mapped.append(wid)
    if len(mapped) != 1:
        raise ValueError(f"expected one mapped QEMU SDL window, found {len(mapped)}")
    subprocess.run(["xwd", "-id", mapped[0], "-silent", "-out", str(path)],
                   env=env, timeout=4, check=True)
    dims = subprocess.check_output(["identify", "-format", "%wx%h", str(path)],
                                   env=env, timeout=4, text=True)
    match = re.fullmatch(r"(\d+)x(\d+)", dims)
    if not match:
        raise ValueError("unknown SDL window geometry")
    width, height = map(int, match.groups())
    if not width or not height or width * height * 3 > _MAX_FRAME_BYTES:
        raise ValueError("unsupported SDL window geometry")
    raw = subprocess.check_output(["convert", str(path), "-depth", "8", "rgb:-"],
                                  env=env, timeout=4)
    if len(raw) != 3 * width * height:
        raise ValueError("incomplete SDL pixel buffer")
    pixels = [raw[i:i + 3] for i in range(0, len(raw), 37 * 3)]
    return width, height, len(set(pixels)), sum(p != b"\x00\x00\x00" for p in pixels)
