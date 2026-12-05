"""Test isolation and exact typing of the XFWM bootstrap diagnostic."""
import contextlib
import io
import os
from pathlib import Path
import runpy
import tempfile
import xml.etree.ElementTree as ET

module = runpy.run_path(str(Path(__file__).with_name("full-alpine-xfwm-bootstrap-defaults.py")))
stage = module["stage"]
vendor_values = module["vendor_values"]
types = module["TYPES"]


def case_directory(root):
    vendor = root / "usr/share/xfwm4/defaults"
    vendor.parent.mkdir(parents=True)
    values = {name: {"bool": "false", "int": "0", "string": "Vendor literal | café"}[kind]
              for name, kind in types.items()}
    raw = "".join(f"{k}={v}\n" for k, v in values.items()).encode()
    vendor.write_bytes(raw)
    home = root / "home/desktop"
    home.mkdir(parents=True)
    owner = os.getuid() or 1000
    if not os.getuid():
        os.chown(home, owner, os.getgid())
    user = home / ".config/xfce4/xfconf/xfce-perchannel-xml/xfwm4.xml"
    return vendor, raw, user, owner, values


def invoke(root):
    with contextlib.redirect_stdout(io.StringIO()) as out:
        stage(root)
    return out.getvalue()


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    vendor, raw, user, owner, values = case_directory(root)
    observed = invoke(root)
    assert "added=14 present=0" in observed
    assert vendor.read_bytes() == raw
    assert user.stat().st_uid == owner
    assert ET.parse(user).getroot().get("name") == "xfwm4"
    tree = ET.parse(user)
    general = tree.find("./property[@name='general']")
    assert {p.get("name"): (p.get("type"), p.get("value")) for p in general} == {
        name: (types[name], value) for name, value in values.items()}
    digest = observed.split("sha256=")[1]
    assert digest and invoke(root).endswith(digest)
    assert "added=0 present=14" in invoke(root)
    same = user.read_bytes()
    assert user.read_bytes() == same
    general.find("property[@name='theme']").set("value", "existing theme")
    general.remove(general.find("property[@name='popup_opacity']"))
    unrelated = ET.SubElement(general, "property", {"name": "unrelated", "type": "bool", "value": "true"})
    tree.write(user)
    keymap = user.with_name("xfce4-keyboard-shortcuts.xml")
    keymap.write_bytes(b"test must not touch")
    assert "added=1 present=13" in invoke(root)
    p = ET.parse(user).find("./property[@name='general']")
    assert p.find("property[@name='theme']").get("value") == "existing theme"
    assert p.find("property[@name='popup_opacity']").get("value") == "0"
    assert p.find("property[@name='unrelated']").attrib == unrelated.attrib
    assert keymap.read_bytes() == b"test must not touch"
    assert vendor.read_bytes() == raw
    user.unlink()
    user.symlink_to(vendor)
    try:
        invoke(root)
    except OSError:
        assert user.is_symlink() and vendor.read_bytes() == raw
    else:
        raise AssertionError("accepted a user profile symlink")
    for invalid in (raw + b"theme=duplicate\n",
                    raw.replace(b"popup_opacity=0", b"popup_opacity=101"),
                    raw.replace(b"show_frame_shadow=false", b"show_frame_shadow=xyz"),
                    raw.replace(b"button_layout=Vendor literal | caf\xc3\xa9\n", b"")):
        try:
            vendor_values(invalid)
        except ValueError:
            pass
        else:
            raise AssertionError("accepted ambiguous vendor data")
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    vendor, raw, user, owner, values = case_directory(root)
    (root / "etc/xdg/xfce4/xfconf/xfce-perchannel-xml").mkdir(parents=True)
    system = root / "etc/xdg/xfce4/xfconf/xfce-perchannel-xml/xfwm4.xml"
    system.write_text('<channel name="xfwm4"><property type="empty" name="general">'
                      '<property name="theme" type="string" value="System theme"/>'
                      '</property></channel>')
    profile = module["alpine_profile"]
    with contextlib.redirect_stdout(io.StringIO()) as control:
        profile(root, "control")
    assert "action=control missing=13 added=0" in control.getvalue()
    assert not (root / "home/desktop/.config").exists()
    with contextlib.redirect_stdout(io.StringIO()) as seed:
        profile(root, "seed")
    assert "action=seed missing=13 added=13" in seed.getvalue()
    assert control.getvalue().split("vendor_sha256=")[1] == seed.getvalue().split("vendor_sha256=")[1]
    restored = ET.parse(user).find("./property[@name='general']")
    assert set(el.get("name") for el in restored) == set(values) - {"theme"}
    assert user.stat().st_uid == owner and vendor.read_bytes() == raw
    try:
        profile(root, "control")
    except ValueError as exc:
        assert "missing vendor keys" in str(exc)
    else:
        raise AssertionError("accepted a profile which did not differ by any key")
print("ALPINE_XFWM_BOOTSTRAP_DEFAULTS_CONTRACT_PASS")
