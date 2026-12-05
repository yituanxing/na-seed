"""Exercise verified Void package admission and one-factor user profile staging."""
import contextlib
import hashlib
import io
import os
from pathlib import Path
import plistlib
import runpy
import tempfile
import xml.etree.ElementTree as ET

helper = runpy.run_path(str(Path(__file__).with_name("full-alpine-xfwm-bootstrap-defaults.py")))
stage = helper["void_stage"]
types = helper["TYPES"]
pkgver = {"pkgver": "xfwm4-4.20.0_1", "architecture": "aarch64-musl",
          "state": "installed", "source-revisions": "xfwm4:83632637612"}
channel = b'''<?xml version="1.0" encoding="utf-8"?>
<channel name="xfwm4" version="1.0"><property name="general" type="empty">
 <!-- saved preference -->
 <property name="vblank_mode" type="string" value="off"/>
 <property name="use_compositing" type="bool" value="true"/>
 <property name="title_font" type="string" value="user custom font"/>
</property></channel>'''
system_channel = b'''<channel name="xfwm4" version="1.0"><property name="general" type="empty">
 <property name="theme" type="string" value="actual system theme"/>
</property></channel>'''


def invoked(root, action, expected=None):
    with contextlib.redirect_stdout(io.StringIO()) as out:
        stage(root, action, expected)
    return out.getvalue().strip()


def put(root, name, data):
    path = root / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    return path


def must_refuse(root, action, expected=None):
    try:
        invoked(root, action, expected)
    except (OSError, ValueError, ET.ParseError, plistlib.InvalidFileException):
        return
    raise AssertionError(f"accepted an invalid Void {action} configuration")


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    elf = b"\x7fELF\x02\x01" + bytes(12) + b"\xb7\x00" + bytes(44)
    binary = put(root, "usr/bin/xfwm4", elf)
    db = put(root, "var/db/xbps/pkgdb-0.38.plist", plistlib.dumps({"xfwm4": pkgver}))
    raw = "".join(f"{name}=" + {"bool": "true", "int": "44", "string": "Void test literal"}[kind] + "\n"
                  for name, kind in types.items()).encode()
    vendor = put(root, "usr/share/xfwm4/defaults", raw)
    system = put(root, "etc/xdg/xfce4/xfconf/xfce-perchannel-xml/xfwm4.xml", system_channel)
    user = put(root, "home/anon/.config/xfce4/xfconf/xfce-perchannel-xml/xfwm4.xml", channel)
    keyboard = put(user.parent, "xfce4-keyboard-shortcuts.xml", b"leave untouched")
    if not os.getuid():
        for path in (user, *[d for d in user.parents if d.is_relative_to(root / "home/anon")]):
            os.chown(path, 1000, os.getgid())
    before = invoked(root, "verify")
    assert "pkgver=xfwm4-4.20.0_1 arch=aarch64-musl source=xfwm4:83632637612" in before
    assert "binary_sha256=" + hashlib.sha256(elf).hexdigest() in before
    assert "vendor_sha256=" + hashlib.sha256(raw).hexdigest() in before
    metadata = (user.stat().st_mtime_ns, user.stat().st_ino)
    control = invoked(root, "control", before)
    assert "action=control missing=12 added=0 present=2 system_keys=1" in control
    assert user.read_bytes() == channel
    assert (user.stat().st_mtime_ns, user.stat().st_ino) == metadata
    for broken in (dict(pkgver, state="unpacked"), dict(pkgver, architecture="aarch64"),
                   dict(pkgver, pkgver="xfwm4-4.20.0_2"), dict(pkgver, **{"source-revisions": "unexpected"})):
        db.write_bytes(plistlib.dumps({"xfwm4": broken}))
        must_refuse(root, "verify")
    db.write_bytes(plistlib.dumps({"xfwm4": pkgver}))
    must_refuse(root, "seed", "wrong provenance")
    binary.write_bytes(b"not publisher ELF")
    must_refuse(root, "seed", before)
    binary.write_bytes(elf)
    vendor.write_bytes(raw.replace(b"frame_opacity=44", b"frame_opacity=43"))
    must_refuse(root, "seed", before)
    vendor.write_bytes(raw)
    system.write_bytes(system_channel.replace(b'type="empty"', b'type="empty" locked="*"'))
    must_refuse(root, "seed", before)
    system.write_bytes(system_channel)
    override = put(root, "etc/environment", b'XDG_CONFIG_DIRS=/some/site/config\n')
    must_refuse(root, "seed", before)
    override.unlink()
    assert user.read_bytes() == channel
    seeded = invoked(root, "seed", before)
    assert "action=seed missing=12 added=12 present=2 system_keys=1" in seeded
    contents = user.read_bytes()
    assert b"saved preference" in contents and user.stat().st_uid == (os.getuid() or 1000)
    general = ET.parse(user).find("./property[@name='general']")
    values = {p.get("name"): (p.get("type"), p.get("value")) for p in general}
    assert values["vblank_mode"] == ("string", "off")
    assert values["use_compositing"] == ("bool", "true")
    assert values["title_font"] == ("string", "user custom font")
    assert values["popup_opacity"] == ("int", "44")
    assert "theme" not in values  # Copying defaults would shadow distro systems.
    metadata = (user.stat().st_mtime_ns, user.stat().st_ino)
    assert "missing=0 added=0" in invoked(root, "seed", before)
    assert user.read_bytes() == contents and keyboard.read_bytes() == b"leave untouched"
    assert (user.stat().st_mtime_ns, user.stat().st_ino) == metadata
    assert system.read_bytes() == system_channel and vendor.read_bytes() == raw and binary.read_bytes() == elf
    user.unlink()
    user.symlink_to(vendor)
    must_refuse(root, "seed", before)
    assert user.is_symlink() and vendor.read_bytes() == raw
print("VOID_XFWM_BOOTSTRAP_DEFAULTS_CONTRACT_PASS")
