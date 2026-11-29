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


def wait_for_real_host_desktop(socket_path):
    """Do not send GUI keys to the UEFI boot screen.

    The original guest can print its Wayland/GTK ready marker *before* QEMU's
    SDL GL window has replaced the firmware frame. A real 600x600 desktop
    contains >350k nonblack pixels; the TianoCore firmware contains ~14k.
    Synchronize on real host XWD pixels, not arbitrary fixed startup delays.
    """
    end = time.monotonic() + 90
    last_lit = 0
    for attempt in range(90):
        pixels = host_region_pixels(240, 840, 160, 760)
        lit = sum(any(pixels[i:i+3])
                  for i in range(0, len(pixels), 4*17))
        last_lit = lit
        if lit >= 12000:
            print("TGOS_WESTON_REAL_HOST_SDL_DESKTOP_READY "
                  f"sampled_nonblack={lit} attempt={attempt+1}", flush=True)
            subprocess.run(
                ["xwd", "-root", "-silent", "-out",
                 os.path.join(os.path.dirname(socket_path),
                              "qmp-host-desktop-ready.xwd")],
                check=True, timeout=20)
            return
        time.sleep(min(1, max(0.1, end - time.monotonic())))
    raise RuntimeError(
        "real QEMU SDL still shows UEFI/black frame when guest claims GTK "
        f"ready: sampled_nonblack={last_lit}")


def main():
    if len(sys.argv) != 3 or sys.argv[2] not in ("editor", "fileops", "terminal"):
        raise SystemExit(
            "usage: tgos-weston-qmp-input.py QMP_SOCKET editor|fileops|terminal")
    socket_path, phase = sys.argv[1:]
    with QMP(socket_path) as qmp:
        wait_for_real_host_desktop(socket_path)
        mice = qmp.call("query-mice")
        print("TGOS_WESTON_2D_APPS_HOST_QMP_MICE: " + repr(mice), flush=True)
        if not any("Virtio" in mouse.get("name", "") and
                   mouse.get("current") for mouse in mice):
            raise RuntimeError("physical VirtIO mouse is not active")

        if phase == "terminal":
            # A KMS display delta can come from another app's popup, and
            # the original Ristretto thumbnail warning has occluded VTE.
            # Verify that the ACTUAL host SDL region is the black original
            # Xfce VTE text canvas before sending physical keyboard events.
            qmp.move_to(380, 260)
            qmp.click()
            deadline = time.monotonic() + 75
            samples = dark = 0
            while time.monotonic() < deadline:
                pixels = host_region_pixels(310, 735, 335, 690)
                sample = range(0, len(pixels), 4 * 17)
                samples = len(sample)
                dark = sum(max(pixels[i:i+3]) <= 28 for i in sample)
                if dark >= samples * 0.90:
                    break
                time.sleep(0.6)
            if dark < samples * 0.90:
                raise RuntimeError(
                    "original Xfce terminal VTE was not foreground on REAL "
                    f"QEMU SDL: dark_pixels={dark}/{samples}")
            print("TGOS_WESTON_MORE_APPS_REAL_VTE_FOREGROUND_PASS "
                  f"dark_pixels={dark}/{samples}", flush=True)
            # A first mouse click can dismiss the Ristretto modal window
            # while only now mapping VTE. Refocus its REAL text area AFTER
            # verifying black VTE pixels, then type through physical VirtIO.
            qmp.move_to(380, 260)
            qmp.click()
            time.sleep(0.8)
            qmp.type_text("touch /run/desktop/vtetermok\n")
            print("TGOS_WESTON_MORE_APPS_REAL_VTE_COMMAND_SENT", flush=True)
            return
        if phase == "editor":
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
                qmp.type_text("/run/desktop/documents\n")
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
            qmp.chord("home")
            qmp.chord("ret")
            time.sleep(2.0)
            print("TGOS_WESTON_2D_GUI_NOTE_GUI_OPEN_SENT", flush=True)
            qmp.move_to(240, 180)
            qmp.click()
            time.sleep(1.0)
            # Real Mousepad/GTK can interpret Ctrl+A as moving to the
            # beginning of a line instead of selecting the whole document.
            # The prior QMP log showed the new text PREFIXED to the old
            # 92-byte fixture. Use standard terminal-document navigation:
            # move to end, select backwards to beginning with physical
            # Ctrl+Shift+Home, then type over the actual selection.
            # Detect whether the *actual* GTK text became selected before
            # typing. Previous full QEMU artifacts show this command is
            # occasionally lost: a white, unselected Mousepad then prepends
            # new text to old content. An original XWD selection flips
            # thousands of text-area pixels to GTK blue; a caret blink alone
            # changes only a few. Never accept a keyboard injection ACK as
            # proof that the editor selected the document.
            before_selection = host_region_pixels(395, 1023, 305, 338)
            qmp.chord("ctrl", "end")
            qmp.chord("ctrl", "shift", "home")
            selection_delta = changed_pixels(
                before_selection, host_region_pixels(395, 1023, 305, 338))
            if selection_delta < 4000:
                # The ordinary GTK Select All accelerator is a second real
                # physical keyboard route, not a guest-side file mutation.
                qmp.chord("ctrl", "a")
                selection_delta = changed_pixels(
                    before_selection, host_region_pixels(395, 1023, 305, 338))
            print("TGOS_WESTON_2D_GUI_MOUSEPAD_SELECTION_DELTA "
                  f"pixels={selection_delta}", flush=True)
            subprocess.run(
                ["xwd", "-root", "-silent", "-out",
                 os.path.join(os.path.dirname(socket_path),
                              "qmp-editor-selected.xwd")],
                check=False, timeout=20)
            if selection_delta < 4000:
                raise RuntimeError(
                    "real original GTK Mousepad did not visually select "
                    "the entire source document before physical typing")
            print("TGOS_WESTON_2D_GUI_MOUSEPAD_SELECTION_PASS", flush=True)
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
