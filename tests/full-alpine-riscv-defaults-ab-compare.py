#!/usr/bin/env python3
"""Reject an A/B interpretation if the recorded original inputs differ."""
from pathlib import Path
import re
import sys


def provenance(path, expected):
    lines = Path(path).read_text().splitlines()
    if len(lines) != 5:
        raise ValueError("expected vendor, profile, kernel, package and world records")
    row = re.fullmatch(
        r"ALPINE_RISCV_XFWM_PROFILE action=(control|seed) missing=([1-9][0-9]*) "
        r"added=(\d+) vendor_sha256=([a-f0-9]{64}) typed_sha256=([a-f0-9]{64}) "
        r"system_keys=(\d+)", lines[1])
    if not row or row[1] != expected or int(row[3]) != (int(row[2]) if expected == "seed" else 0):
        raise ValueError(f"invalid profile record for {expected}")
    for line, sample in zip(lines[2:], ("kernel.elf", "packages.txt", "apk-world.txt")):
        if not re.fullmatch(r"ALPINE_RISCV_BUILD sample=" + re.escape(sample)
                            + r" sha256=[a-f0-9]{64}", line):
            raise ValueError(f"missing comparable build digest for {sample}")
    if not re.fullmatch(r"ALPINE_RISCV_XFWM_VENDOR package=xfwm4-\S+ arch=riscv64 "
                        r"binary_sha256=[a-f0-9]{64}", lines[0]):
        raise ValueError("missing original XFWM package identity")
    return lines[0], row[2], row[4], row[5], row[6], lines[2:]


if __name__ == "__main__":
    try:
        control, seed = sys.argv[1:]
        if provenance(control, "control") != provenance(seed, "seed"):
            raise ValueError("different original A/B inputs")
    except (OSError, ValueError) as exc:
        raise SystemExit(f"ALPINE_RISCV_DEFAULTS_AB_NOT_COMPARABLE {exc}") from exc
    print("ALPINE_RISCV_DEFAULTS_AB_COMPARABLE")
