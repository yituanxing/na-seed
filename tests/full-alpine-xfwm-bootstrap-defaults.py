#!/usr/bin/env python3
"""Materialize only installed xfwm4 reload-triggering defaults in a test guest.

The caller supplies a throwaway Alpine root, never the user's own home.
This is an A/B diagnostic; no vendor files, shortcut bindings, or
existing settings are changed.
"""
import argparse
import hashlib
import json
import os
import re
import secrets
import stat
import xml.etree.ElementTree as ET
from contextlib import ExitStack

TYPES = {
    "borderless_maximize": "bool", "titleless_maximize": "bool",
    "show_dock_shadow": "bool", "show_frame_shadow": "bool",
    "show_popup_shadow": "bool", "frame_opacity": "int",
    "inactive_opacity": "int", "popup_opacity": "int",
    "double_click_action": "string", "theme": "string",
    "button_layout": "string", "title_alignment": "string",
    "title_font": "string", "easy_click": "string",
}
DIR_FLAGS = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC
FILE_FLAGS = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC
MAX_BYTES = 1024 * 1024


def open_directory(stack, name, parent=None):
    fd = os.open(name, DIR_FLAGS, dir_fd=parent)
    stack.callback(os.close, fd)
    return fd


def read_file(parent, name):
    with os.fdopen(os.open(name, FILE_FLAGS, dir_fd=parent), "rb") as file:
        metadata = os.fstat(file.fileno())
        if not stat.S_ISREG(metadata.st_mode) or metadata.st_size > MAX_BYTES:
            raise ValueError(f"not a bounded regular file: {name}")
        data = file.read(MAX_BYTES + 1)
        if len(data) > MAX_BYTES:
            raise ValueError(f"file too large: {name}")
        return metadata, data


def check_value(name, value):
    if value is None:
        raise ValueError(f"no value for {name}")
    kind = TYPES[name]
    if kind == "bool" and value not in ("true", "false"):
        raise ValueError(f"not a canonical bool: {name}")
    if kind == "int" and (not re.fullmatch(r"(?:0|[1-9][0-9]{0,2})", value)
                          or int(value) > 100):
        raise ValueError(f"not an opacity percentage: {name}")
    if kind == "string" and (not value or value != value.strip()
                              or any(ord(ch) < 32 for ch in value)
                              or "\\" in value):
        # A vendor value using alternate RC escaping requires explicit review.
        raise ValueError(f"ambiguous string value: {name}")


def vendor_values(data):
    values = {}
    for line in data.decode("utf-8").splitlines():
        if not line or line.startswith(("#", ";")):
            continue
        if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*=[^\r\n]*", line):
            raise ValueError("unexpected installed xfwm4 defaults syntax")
        name, value = line.split("=", 1)
        if name not in TYPES:
            continue
        if name in values:
            raise ValueError(f"duplicate vendor property: {name}")
        check_value(name, value)
        values[name] = value
    if values.keys() != TYPES.keys():
        raise ValueError("installed xfwm4 defaults incomplete")
    return values


def properties(element):
    result = {}
    for child in element:
        # Comments inserted by the parser are preserved, not properties.
        if child.tag != "property":
            continue
        name = child.get("name")
        if not name or name in result:
            raise ValueError(f"ambiguous xfwm4 user property: {name}")
        result[name] = child
    return result


def seed_profile(data, values):
    if data is None:
        channel = ET.Element("channel", {"name": "xfwm4", "version": "1.0"})
    else:
        if b"<!DOCTYPE" in data or b"<!ENTITY" in data or b"\0" in data:
            raise ValueError("unexpected user XML serialization")
        parser = ET.XMLParser(target=ET.TreeBuilder(insert_comments=True))
        channel = ET.fromstring(data, parser)
        if channel.tag != "channel" or channel.attrib != {"name": "xfwm4", "version": "1.0"}:
            raise ValueError("not the expected xfwm4 user channel")
    general = properties(channel).get("general")
    if general is None:
        general = ET.SubElement(channel, "property", {"name": "general", "type": "empty"})
    if general.get("type") != "empty" or general.get("value") is not None:
        raise ValueError("unexpected user /general shape")
    profile = properties(general)
    added = 0
    for name, kind in sorted(TYPES.items()):
        if name in profile:
            prop = profile[name]
            if prop.get("type") != kind or properties(prop):
                raise ValueError(f"unexpected existing user property type: {name}")
            # Keep a valid existing value even if it is not the vendor default.
            check_value(name, prop.get("value"))
        else:
            ET.SubElement(general, "property", {"name": name, "type": kind, "value": values[name]})
            added += 1
    return ET.tostring(channel, encoding="utf-8", xml_declaration=True) + b"\n", added


def profile_directory(stack, home, owner, group):
    for part in (".config", "xfce4", "xfconf", "xfce-perchannel-xml"):
        try:
            fd = open_directory(stack, part, home)
        except FileNotFoundError:
            os.mkdir(part, 0o700, dir_fd=home)
            fd = open_directory(stack, part, home)
            os.fchown(fd, owner, group)
            os.fchmod(fd, 0o700)
        if os.fstat(fd).st_uid != owner:
            raise ValueError(f"non-desktop owner of {part}")
        home = fd
    return home


def install_profile(parent, name, data, metadata, owner, group):
    temp = ".xfwm4-bootstrap-" + secrets.token_hex(12)
    fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW,
                 0o600, dir_fd=parent)
    try:
        with os.fdopen(fd, "wb") as file:
            file.write(data)
            os.fchown(file.fileno(), owner, group)
            if metadata is not None:
                os.fchmod(file.fileno(), stat.S_IMODE(metadata.st_mode) & 0o777)
        if metadata is None:
            os.link(temp, name, src_dir_fd=parent, dst_dir_fd=parent, follow_symlinks=False)
        else:
            current = os.stat(name, dir_fd=parent, follow_symlinks=False)
            if (current.st_dev, current.st_ino, current.st_mtime_ns) != (
                    metadata.st_dev, metadata.st_ino, metadata.st_mtime_ns):
                raise ValueError("user profile changed since it was read")
            os.replace(temp, name, src_dir_fd=parent, dst_dir_fd=parent)
    finally:
        try:
            os.unlink(temp, dir_fd=parent)
        except FileNotFoundError:
            pass


def stage(root):
    with ExitStack() as stack:
        base = open_directory(stack, root)
        package = base
        for part in ("usr", "share", "xfwm4"):
            package = open_directory(stack, part, package)
        _, data = read_file(package, "defaults")
        values = vendor_values(data)
        canonical = sorted((name, TYPES[name], value) for name, value in values.items())
        checksum = hashlib.sha256(json.dumps(canonical, separators=(",", ":"),
                                         ensure_ascii=False).encode("utf-8")).hexdigest()
        home = open_directory(stack, "home", base)
        desktop = open_directory(stack, "desktop", home)
        who = os.fstat(desktop)
        if not who.st_uid:
            raise ValueError("desktop home must not be root-owned")
        parent = profile_directory(stack, desktop, who.st_uid, who.st_gid)
        try:
            metadata, profile = read_file(parent, "xfwm4.xml")
        except FileNotFoundError:
            metadata, profile = None, None
        if metadata is not None and (metadata.st_uid != who.st_uid or metadata.st_nlink != 1):
            raise ValueError("unsafe ownership or alias of user profile")
        data, added = seed_profile(profile, values)
        if added:
            install_profile(parent, "xfwm4.xml", data, metadata, who.st_uid,
                            who.st_gid if metadata is None else metadata.st_gid)
        print(f"ALPINE_XFWM_BOOTSTRAP_DEFAULTS added={added} "
              f"present={len(TYPES)-added} sha256={checksum}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root")
    try:
        stage(parser.parse_args().root)
    except (OSError, ValueError, ET.ParseError) as exc:
        parser.exit(1, f"XFWM bootstrap defaults diagnostic refused: {exc}\n")
