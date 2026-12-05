"""Conservative exposure and actual displayed RGB correlation contracts."""
from importlib import import_module
import json

probe = import_module("full-alpine-x11-pixel-probe")
screen = (800, 600)
desktop = (0, 0, 800, 600)
panel = (0, 0, 800, 26)
thunar = (320, 90, 650, 510)
candidates = {"desktop": [(10, 10, desktop)], "panel": [(22, 20, panel)]}
stack = [(10, desktop), (30, thunar), (20, panel)]
record = probe.component_regions(screen, stack, candidates)
assert all(r["status"] == "exposed" for r in record["roles"].values())
dtiles = record["roles"]["desktop"]["tiles"]
assert all(y >= 26 and not (x < 650 and x+8 > 320 and y < 510 and y+8 > 90)
           for x, y in dtiles)

# Shape alone never proves desktop pixels, nor a lone painted overlay.
meta = json.loads(json.dumps(record))
zero = bytes(800*600*3)
for r in probe.component_host_summary(meta, zero).values():
    assert r["status"] == "insufficient-paint"
pixels = bytearray(zero)


def paint_tile(tile, palette):
    x, y = tile
    for j in range(8):
        for i in range(8):
            offset = ((y+j)*800+x+i)*3
            pixels[offset:offset+3] = palette[(i+j) % len(palette)]


for tile in dtiles:
    paint_tile(tile, [bytes((0, 40, 76))])
result = probe.component_host_summary(meta, bytes(pixels))
assert result["desktop"]["status"] == "visible-painted-regions"
assert result["panel"]["status"] == "insufficient-paint"
ptiles = record["roles"]["panel"]["tiles"]
palette = [bytes((50, 50, 50)), bytes((60, 60, 60)), bytes((160, 160, 160))]
paint_tile(ptiles[0], palette)
assert probe.component_host_summary(meta, bytes(pixels))["panel"]["status"] == "insufficient-paint"
paint_tile(ptiles[-1], palette)
assert probe.component_host_summary(meta, bytes(pixels))["panel"]["status"] == "visible-painted-regions"

hidden = probe.component_regions(screen, stack + [(40, desktop)], candidates)
assert all(r["status"] == "obscured" for r in hidden["roles"].values())
assert all(r["status"] == "obscured"
           for r in probe.component_host_summary(json.loads(json.dumps(hidden)), bytes(pixels)).values())
missing = probe.component_regions(screen, stack, {"panel": [(24, 24, panel)]})
assert all(r["status"] == "no-mapped-candidate" for r in missing["roles"].values())

for bad in (dict(meta, size=[1280, 800]), dict(meta, size=[600, 800])):
    try:
        probe.component_host_summary(bad, bytes(pixels))
    except ValueError:
        pass
    else:
        raise AssertionError("misaligned surface accepted")
bad = json.loads(json.dumps(meta))
bad["roles"]["panel"]["tiles"] = [[0, 0], [1, 1]]
try:
    probe.component_host_summary(bad, bytes(pixels))
except ValueError:
    pass
else:
    raise AssertionError("overlapping samples accepted")
# Verify the actual read-only X tool receives the exact bounded budget.
from unittest.mock import patch
with patch.object(probe.subprocess, "run") as run:
    run.return_value.returncode = 0
    run.return_value.stdout = "authentic-tree"
    assert probe.xwininfo("-root", "-tree") == "authentic-tree"
    assert run.call_args.kwargs["timeout"] == 4
    assert probe.xwininfo("-root", "-tree", timeout=30) == "authentic-tree"
    assert run.call_args.kwargs["timeout"] == 30
    assert run.call_args.args[0] == ["xwininfo", "-root", "-tree"]
print("ALPINE_DESKTOP_COMPONENTS_CONTRACT_PASS")
