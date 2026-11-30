#!/usr/bin/env python3
"""Fail-closed genuine Void musl Xfce Live boot on NaSeed (x86_64)."""
from pathlib import Path
import os
import pexpect
import subprocess
import sys
import time

work = Path(sys.argv[1]).resolve()
def screenshot(stage):
    path = work / (stage + ".xwd")
    subprocess.run(["xwd", "-root", "-silent", "-out", str(path)], check=True, timeout=30)
    rgb = subprocess.check_output(["convert", str(path), "-depth", "8",
                                   "-define", "ppm:format=raw", "rgb:-"], timeout=30)
    assert len(rgb) == 1280 * 800 * 3, f"unexpected host framebuffer {len(rgb)}"
    return rgb

before = screenshot("before")
firmware = next(Path(p) for p in
                ["/usr/share/OVMF/OVMF_CODE_4M.fd",
                 "/usr/share/OVMF/OVMF_CODE.fd"] if Path(p).is_file())
args = [
    "-m", "3072M", "-smp", "1", "-M", "q35", "-cpu", "qemu64",
    "-display", "sdl,gl=on", "-monitor", "none",
    "-serial", "stdio", "-no-reboot", "-no-shutdown", "-nic", "none",
    "-vga", "none",
    "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
    "-drive", f"if=pflash,unit=0,format=raw,file={firmware},readonly=on",
    "-cdrom", str(work / "boot.iso"),
    "-drive", f"if=none,id=root,format=raw,file={work / 'root.img'}",
    "-device", "virtio-blk-pci,drive=root,disable-legacy=on",
    "-device", "virtio-gpu-gl-pci,disable-legacy=on",
    "-device", "virtio-keyboard-pci,disable-legacy=on",
    "-device", "virtio-mouse-pci,disable-legacy=on",
]

def sample_changed(after):
    indices = range(0, len(after), 3 * 37)
    colors = len({after[i:i+3] for i in indices})
    changed = sum(before[i:i+3] != after[i:i+3] for i in indices)
    return colors, changed

errors = []
authenticated = False
with (work / "void-serial.log").open("w") as log:
    guest = pexpect.spawn("qemu-system-x86_64", args, encoding="utf-8",
                          codec_errors="replace", timeout=120)
    guest.logfile_read = log
    try:
        # This is Void's original runit PID1 and original agetty binary;
        # only the serial service definition is staged for observability.
        guest.expect("login:", timeout=180)
        guest.sendline("root")
        guest.expect("Password:", timeout=30)
        guest.sendline("naseed-ci-only")
        guest.expect(r"[#] ", timeout=60)
        authenticated = True

        def run(command, tag, timeout=100, required=True):
            guest.sendline(command + "; rc=$?; printf '\\nVOID_STEP_" + tag +
                           "_%s\\n' \"$rc\"")
            guest.expect(r"VOID_STEP_" + tag + r"_(\d+)\r?\n", timeout=timeout)
            code = int(guest.match.group(1))
            if code and required:
                raise RuntimeError(f"original Void {tag} failed exit={code}")
            return code == 0

        run("test -x /sbin/init && test -x /usr/bin/startxfce4 "
            "&& test -e /etc/sv/lightdm && xbps-query -l | grep -q xfce4",
            "ORIGINAL_VOID_XFCE", 90)
        run("ps -ef; sv status lightdm; cat /etc/os-release; "
            "ls -l /dev/dri /dev/input 2>&1; true",
            "ORIGINAL_VOID_DIAGNOSTICS", 90, required=False)
        # Validate an actual LightDM session, not merely package presence.
        alive = run("for i in $(seq 1 120); do "
                    "if pidof Xorg >/dev/null && pidof xfce4-session >/dev/null "
                    "&& pidof xfwm4 >/dev/null && pidof xfdesktop >/dev/null "
                    "&& pidof xfce4-panel >/dev/null; then break; fi; "
                    "sleep 1; done; "
                    "pidof Xorg && pidof xfce4-session && pidof xfwm4 "
                    "&& pidof xfdesktop && pidof xfce4-panel",
                    "REAL_VOID_XFCE_SESSION", 180, required=False)
        if not alive:
            run("ps -ef; sv status lightdm; "
                "tail -120 /var/log/lightdm/lightdm.log /var/log/Xorg.0.log "
                "/var/log/lightdm/x-0.log 2>/dev/null; "
                "ls -la /home/anon 2>/dev/null; true",
                "REAL_VOID_XFCE_FAILURE_DIAG", 90, required=False)
            raise RuntimeError("Void's original Xorg/LightDM/Xfce session not alive")

        for _ in range(30):
            time.sleep(2)
            colors, changed = sample_changed(screenshot("void-desktop"))
            if colors >= 80 and changed >= 300:
                break
        else:
            raise RuntimeError("genuine host QEMU VirGL pixels not observed")
        print(f"VOID_ORIGINAL_XFCE_VIRGL_PIXELS_PASS colors={colors} changed={changed}",
              flush=True)
        run("sv status lightdm && pidof xfce4-session && pidof xfwm4 "
            "&& pidof xfdesktop && pidof xfce4-panel",
            "STOCK_VOID_DESKTOP_PASS", 60)
    except Exception as exc:
        errors.append(str(exc))
        print(f"VOID_ORIGINAL_XFCE_FAIL: {exc}", flush=True)
        if guest.isalive():
            try:
                guest.sendline("ps -ef; ls -la /dev/dri; sv status lightdm")
                time.sleep(2)
            except Exception:
                pass
    finally:
        # A serial login failure means the guest cannot execute a shell
        # poweroff. Do not burn another 120 seconds by writing that word
        # into agetty's username field; disk is ephemeral and never cached.
        if guest.isalive() and authenticated:
            try:
                guest.sendline("poweroff")
                guest.expect(r"\[LWEXT4 GUEST\] clean upstream unmount and durable flush",
                             timeout=120)
                print("VOID_GUEST_EXT4_CLEAN_FLUSH_PASS", flush=True)
            except Exception as exc:
                errors.append(f"guest clean poweroff failed: {exc}")
        if guest.isalive():
            guest.terminate(force=True)
        guest.close()
if errors:
    raise SystemExit("VOID_ORIGINAL_XFCE_FINAL_FAIL: " + "; ".join(errors))
print("VOID_ORIGINAL_XFCE_FULL_DESKTOP_PASS", flush=True)
