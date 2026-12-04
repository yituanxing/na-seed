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


def compositor_off(config):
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
    use_compositing = one_property(general, "use_compositing", {})
    if ((use_compositing.get("type") not in (None, "bool"))
            or list(use_compositing)):
        raise ValueError("invalid xfwm4 use_compositing preference")
    use_compositing.set("type", "bool")
    use_compositing.set("value", "false")
    tree.write(config, encoding="utf-8", xml_declaration=True)


if __name__ == "__main__":
    compositor_off(Path(sys.argv[1]))
