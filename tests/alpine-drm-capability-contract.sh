#!/bin/sh
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cc -std=c11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -DNAS_EXPERIMENT_TGOS_GPU_OWNER=1 tests/alpine-drm-capability-contract.c \
  -Wl,--gc-sections -o "$tmp/caps"
"$tmp/caps" > "$tmp/kernel-caps"
python3 - "$tmp/kernel-caps" <<'PY'
import importlib.util
import sys
from pathlib import Path

spec = importlib.util.spec_from_file_location("probe", "tests/full-alpine-drm-cap-probe.py")
probe = importlib.util.module_from_spec(spec)
spec.loader.exec_module(probe)
actual = {False: {}, True: {}}
for line in Path(sys.argv[1]).read_text().splitlines():
    render, cap, value = map(int, line.split())
    assert render in (0, 1) and cap not in actual[bool(render)]
    actual[bool(render)][cap] = value
for render in actual:
    assert actual[render] == probe.expected_caps(render), (render, actual[render], probe.expected_caps(render))
print("ALPINE_REAL_KERNEL_CAPABILITY_CONTRACT_PASS")
PY
