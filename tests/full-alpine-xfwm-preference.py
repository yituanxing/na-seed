#!/usr/bin/env python3
"""Stage only the supported xfwm4 compositor preference in a throwaway root."""
from pathlib import Path
import sys
import xml.etree.ElementTree as ET


def one_property(parent, name, attrib):
    matches = [p for p in parent.findall("property") if p.get("name") == name]
    if len(matches) > 1:
        raise ValueError(f"ambiguous xfwm4 property {name}")
    return matches[0] if matches else ET.SubElement(parent, "property", {"name": name, **attrib})


def set_preference(config, lane="off"):
    if config.is_symlink():
        raise ValueError("refuse symlink for xfwm4 preference")
    if config.exists():
        tree = ET.parse(config)
        channel = tree.getroot()
        if channel.tag != "channel" or channel.get("name") != "xfwm4":
            raise ValueError("unexpected xfwm4 user channel")
    else:
        channel = ET.Element("channel", {"name": "xfwm4", "version": "1.0"})
        tree = ET.ElementTree(channel)
    general = one_property(channel, "general", {"type": "empty"})
    settings = {"off": ("use_compositing", "bool", "false"),
                "vblank-off": ("vblank_mode", "string", "off")}
    name, kind, value = settings[lane]
    child = one_property(general, name, {})
    if child.get("type") not in (None, kind) or list(child):
        raise ValueError(f"invalid xfwm4 {name} preference")
    child.set("type", kind)
    child.set("value", value)
    tree.write(config, encoding="utf-8", xml_declaration=True)


if __name__ == "__main__":
    set_preference(Path(sys.argv[1]), sys.argv[2] if len(sys.argv) == 3 else "off")
