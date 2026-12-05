#!/usr/bin/env python3
"""Materialize only installed xfwm4 reload-triggering defaults in a test guest.

The caller supplies a throwaway Alpine or Void root, never the user's own home.
This is an A/B diagnostic; no vendor files, shortcut bindings, or
existing settings are changed.
"""
import argparse
import hashlib
import json
import os
import plistlib
import re
import secrets
import stat
import xml.etree.ElementTree as ET
from contextlib import ExitStack

# Source-proven reload-sensitive schema in upstream xfwm4 4.20.0 settings.c.
# Alpine and this exact Void package use that release; never assume this
# schema for another Void package version or copy defaults across distros.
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
VOID_PKGVER = "xfwm4-4.20.0_1"
VOID_ARCH = "aarch64-musl"
VOID_SOURCE = "xfwm4:83632637612"
VOID_SOURCE_FULL = "xfwm4:836326376121a8e99754bc7a8458a106aad82bdc"


def open_directory(stack, name, parent=None):
    fd = os.open(name, DIR_FLAGS, dir_fd=parent)
    stack.callback(os.close, fd)
    return fd


def read_file(parent, name, limit=MAX_BYTES):
    with os.fdopen(os.open(name, FILE_FLAGS, dir_fd=parent), "rb") as file:
        metadata = os.fstat(file.fileno())
        if not stat.S_ISREG(metadata.st_mode) or metadata.st_size > limit:
            raise ValueError(f"not a bounded regular file: {name}")
        data = file.read(limit + 1)
        if len(data) > limit:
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


def seed_profile(data, values, system_keys=(), refuse_locks=False):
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
    if refuse_locks and any(
        element is not None and {"locked", "unlocked"} & element.attrib.keys()
        for element in (channel, general, *(list(general) if general is not None else ()))
    ):
        raise ValueError("cannot classify locked user XFWM settings")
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
        elif name not in system_keys:
            ET.SubElement(general, "property", {"name": name, "type": kind, "value": values[name]})
            added += 1
    return ET.tostring(channel, encoding="utf-8", xml_declaration=True) + b"\n", added


def profile_directory(stack, home, owner, group, create=True):
    for part in (".config", "xfce4", "xfconf", "xfce-perchannel-xml"):
        try:
            fd = open_directory(stack, part, home)
        except FileNotFoundError:
            if not create:
                raise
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


def descend(stack, base, *parts):
    for part in parts:
        base = open_directory(stack, part, base)
    return base


def package_defaults(stack, base):
    package = descend(stack, base, "usr", "share", "xfwm4")
    _, raw = read_file(package, "defaults")
    values = vendor_values(raw)
    canonical = sorted((name, TYPES[name], value) for name, value in values.items())
    checksum = hashlib.sha256(json.dumps(canonical, separators=(",", ":"),
                                         ensure_ascii=False).encode("utf-8")).hexdigest()
    return values, hashlib.sha256(raw).hexdigest(), checksum


def scoped_profile(stack, base, profile_user, values, system_keys=(), *,
                   write=True, require_profile=False):
    who_fd = descend(stack, base, "home", profile_user)
    who = os.fstat(who_fd)
    if not who.st_uid:
        raise ValueError("desktop home must not be root-owned")
    try:
        # Open read-only first even for the treatment, so a rejected
        # treatment never creates partial XFWM preferences.
        parent = profile_directory(stack, who_fd, who.st_uid, who.st_gid, create=False)
        metadata, profile = read_file(parent, "xfwm4.xml")
    except FileNotFoundError:
        if require_profile:
            raise ValueError("Void must stage the common vblank/compositor preferences first")
        metadata, profile = None, None
    if metadata is not None and (metadata.st_uid != who.st_uid or metadata.st_nlink != 1):
        raise ValueError("unsafe ownership or alias of user profile")
    data, missing = seed_profile(profile, values, system_keys, refuse_locks=require_profile)
    if require_profile:
        general = properties(ET.fromstring(profile)).get("general")
        actual = properties(general) if general is not None else {}
        for key, kind, value in (("vblank_mode", "string", "off"),
                                 ("use_compositing", "bool", "true")):
            prop = actual.get(key)
            if prop is None or prop.get("type") != kind or prop.get("value") != value:
                raise ValueError("unexpected common Void vblank/compositor configuration")
    if write and missing:
        parent = profile_directory(stack, who_fd, who.st_uid, who.st_gid)
        install_profile(parent, "xfwm4.xml", data, metadata, who.st_uid,
                        who.st_gid if metadata is None else metadata.st_gid)
    return missing


def stage(root):
    # Keep the Alpine CLI and existing artifact marker backward compatible.
    with ExitStack() as stack:
        base = open_directory(stack, root)
        values, _, checksum = package_defaults(stack, base)
        added = scoped_profile(stack, base, "desktop", values)
        print(f"ALPINE_XFWM_BOOTSTRAP_DEFAULTS added={added} "
              f"present={len(TYPES)-added} sha256={checksum}", flush=True)


def alpine_profile(root, action):
    """Observe/seed exactly the same packaged keys, in a disposable profile."""
    with ExitStack() as stack:
        base = open_directory(stack, root)
        values, vendor_sha, checksum = package_defaults(stack, base)
        keys = system_xfwm_keys(stack, base)
        missing = scoped_profile(stack, base, "desktop", values, keys,
                                 write=False)
        if not missing:
            raise ValueError("Alpine A/B requires a first load with missing vendor keys")
        if action == "seed":
            staged = scoped_profile(stack, base, "desktop", values, keys)
            if staged != missing or scoped_profile(
                    stack, base, "desktop", values, keys, write=False) != 0:
                raise ValueError("Alpine A/B seed differs from the observed packaged keys")
        added = missing if action == "seed" else 0
        print(f"ALPINE_RISCV_XFWM_PROFILE action={action} missing={missing} added={added} "
              f"vendor_sha256={vendor_sha} typed_sha256={checksum} system_keys={len(keys)}", flush=True)


def void_package(stack, base):
    db = descend(stack, base, "var", "db", "xbps")
    _, raw = read_file(db, "pkgdb-0.38.plist", limit=16 * MAX_BYTES)
    packages = plistlib.loads(raw)
    pkg = packages.get("xfwm4") if isinstance(packages, dict) else None
    if (not isinstance(pkg, dict) or pkg.get("pkgver") != VOID_PKGVER
            or pkg.get("architecture") != VOID_ARCH or pkg.get("state") != "installed"):
        raise ValueError("unsupported Void installed xfwm4 package, state or architecture")
    revision = pkg.get("source-revisions")
    if revision is not None and revision not in (VOID_SOURCE, VOID_SOURCE_FULL):
        raise ValueError("Void xfwm4 package source revision does not match the reviewed schema")
    bindir = descend(stack, base, "usr", "bin")
    _, binary = read_file(bindir, "xfwm4", limit=16 * MAX_BYTES)
    if (len(binary) < 64 or binary[:6] != b"\x7fELF\x02\x01"
            or binary[18:20] != b"\xb7\x00"):
        raise ValueError("installed Void xfwm4 is not an AArch64 ELF")
    return revision or "not-recorded", hashlib.sha256(binary).hexdigest()


def system_xfwm_keys(stack, base):
    # Xfce's normal /etc/xdg and the common local system XDG prefix.
    # Never copy a fallback over a value already supplied at system scope;
    # do not attempt to implement Xfconf's lock/inheritance semantics here.
    keys = set()
    paths = (("etc", "xdg"), ("usr", "local", "etc", "xdg"))
    for path in paths:
        try:
            directory = descend(stack, base, *path, "xfce4", "xfconf", "xfce-perchannel-xml")
            _, data = read_file(directory, "xfwm4.xml")
        except FileNotFoundError:
            continue
        if b"<!DOCTYPE" in data or b"<!ENTITY" in data or b"\0" in data:
            raise ValueError("unsafe system XFWM channel XML")
        channel = ET.fromstring(data)
        if channel.tag != "channel" or channel.get("name") != "xfwm4":
            raise ValueError("unexpected system XFWM channel")
        general = properties(channel).get("general")
        if {"locked", "unlocked"} & channel.attrib.keys():
            raise ValueError("cannot classify locked system XFWM channel")
        if general is None:
            continue
        if (general.get("type") != "empty" or general.get("value") is not None
                or any({"locked", "unlocked"} & e.attrib.keys() for e in general.iter())):
            raise ValueError("cannot classify locked or malformed /general system XFWM settings")
        for name, prop in properties(general).items():
            if name in TYPES:
                if prop.get("type") != TYPES[name] or properties(prop):
                    raise ValueError(f"cannot classify system XFWM setting: {name}")
                check_value(name, prop.get("value"))
                keys.add(name)
    return keys


# Older host fixtures also call the parser directly.
void_system_keys = system_xfwm_keys


def audit_void_environment(stack, base):
    # Nondefault login XDG paths may introduce other effective system layers.
    # Fail closed on explicit login overrides rather than guess their shell
    # evaluation, for the pinned image's ordinary LightDM/PAM session.
    def check(parent, name):
        _, data = read_file(parent, name)
        if re.search(rb"(?m)^[ \t]*(?!#)[^#\r\n]*\bXDG_CONFIG_(?:DIRS|HOME)\b", data):
            raise ValueError(f"unsupported login XDG configuration override: {name}")

    for parts in (("etc", "environment"), ("etc", "security", "pam_env.conf"),
                  ("etc", "profile"), ("etc", "lightdm", "lightdm.conf"),
                  ("etc", "lightdm", "Xsession"), ("etc", "X11", "Xsession"),
                  ("home", "anon", ".pam_environment"), ("home", "anon", ".profile"),
                  ("home", "anon", ".xprofile"), ("home", "anon", ".xsession")):
        try:
            parent = descend(stack, base, *parts[:-1])
            check(parent, parts[-1])
        except FileNotFoundError:
            continue
    for parts, suffix in ((("etc", "environment.d"), ".conf"),
                          (("etc", "lightdm", "lightdm.conf.d"), ".conf"),
                          (("etc", "profile.d"), ".sh"),
                          (("etc", "X11", "Xsession.d"), None)):
        try:
            parent = descend(stack, base, *parts)
        except FileNotFoundError:
            continue
        for name in sorted(os.listdir(parent)):
            if not name.startswith(".") and (suffix is None or name.endswith(suffix)):
                check(parent, name)


def void_stage(root, action, expected=None):
    with ExitStack() as stack:
        base = open_directory(stack, root)
        revision, binary = void_package(stack, base)
        values, vendor_sha, checksum = package_defaults(stack, base)
        provenance = (f"pkgver={VOID_PKGVER} arch={VOID_ARCH} source={revision} "
                      f"binary_sha256={binary} vendor_sha256={vendor_sha} typed_sha256={checksum}")
        if expected is not None and provenance != expected:
            raise ValueError("Void XFWM vendor files or recorded package changed during staging")
        if action == "verify":
            print(provenance, flush=True)
            return
        audit_void_environment(stack, base)
        keys = system_xfwm_keys(stack, base)
        missing = scoped_profile(stack, base, "anon", values, keys,
                                 write=action == "seed", require_profile=True)
        added = missing if action == "seed" else 0
        print(f"VOID_ARM64_XFWM_DEFAULTS_PROFILE action={action} missing={missing} "
              f"added={added} present={len(TYPES)-missing} system_keys={len(keys)} "
              f"{provenance}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root")
    profile = parser.add_mutually_exclusive_group()
    profile.add_argument("--void", choices=("verify", "control", "seed"))
    profile.add_argument("--alpine-profile", choices=("control", "seed"))
    parser.add_argument("--expected")
    args = parser.parse_args()
    if (args.void in ("control", "seed")) != bool(args.expected):
        parser.error("--expected provenance is required for control and seed only")
    try:
        if args.void:
            void_stage(args.root, args.void, args.expected)
        elif args.alpine_profile:
            alpine_profile(args.root, args.alpine_profile)
        else:
            stage(args.root)
    except (OSError, ValueError, ET.ParseError, plistlib.InvalidFileException) as exc:
        parser.exit(1, f"XFWM bootstrap defaults diagnostic refused: {exc}\n")
