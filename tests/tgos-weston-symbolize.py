#!/usr/bin/env python3
"""Offline, host-side ELF symbol search for the original Alpine Weston crash.

Evidence from NaSeed/QEMU (2026-11-28):
  fault RIP: 0x5cdfda32
  containing executable VMA: 0x5cdd2000 .. 0x5e56e000 (r-xp)
NaSeed's experimental /proc/pid/maps does not yet expose file names, so
candidate identification must be based on actual ELF executable PT_LOAD
sizes. Do not treat the closest size alone as proof of a DSO identity.
"""
import os
import pathlib
import subprocess
import sys

FAULT_RIP = 0x5cdfda32
VMA_START = 0x5cdd2000
VMA_END = 0x5e56e000
PAGE = 4096
EXPECTED_LENGTH = VMA_END - VMA_START
FAULT_OFFSET = FAULT_RIP - VMA_START


def run(*args):
    p = subprocess.run(args, text=True, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, check=False)
    return p.stdout if p.returncode == 0 else ""


def load_segments(path):
    result = []
    for line in run("readelf", "-lW", path).splitlines():
        fields = line.split()
        if len(fields) < 8 or fields[0] != "LOAD" or "E" not in fields[6:-1]:
            continue
        try:
            va = int(fields[2], 16)
            length = int(fields[5], 16)
        except ValueError:
            continue
        aligned_va = va & ~(PAGE - 1)
        span = ((va + length + PAGE - 1) & ~(PAGE - 1)) - aligned_va
        result.append((span, aligned_va, va, length))
    return result


def debug_path(path):
    rel = path.lstrip("/")
    direct = pathlib.Path("/usr/lib/debug") / (rel + ".debug")
    if direct.exists():
        return str(direct)
    # Alpine's debug layout can be .build-id driven; give the operator
    # enough evidence to resolve it rather than silently guessing.
    stem = os.path.basename(path) + ".debug"
    for root, _, files in os.walk("/usr/lib/debug"):
        if stem in files:
            return os.path.join(root, stem)
    return path


def main():
    print(f"CRASH_RIP=0x{FAULT_RIP:x} VMA_START=0x{VMA_START:x} "
          f"VMA_SIZE=0x{EXPECTED_LENGTH:x} FAULT_OFFSET=0x{FAULT_OFFSET:x}",
          flush=True)
    rows = []
    visited = set()
    for root, dirs, files in os.walk("/usr/lib"):
        dirs[:] = [d for d in dirs if d not in ("debug", "python3.12",
                                               "python3.13", "python3.14")]
        for name in files:
            path = os.path.join(root, name)
            real = os.path.realpath(path)
            if real in visited or ".so" not in name or not os.path.isfile(real):
                continue
            visited.add(real)
            size = os.path.getsize(real)
            if size < 900000 or size > 350000000:
                continue
            for span, aligned_va, va, length in load_segments(real):
                rows.append((abs(span - EXPECTED_LENGTH), span, real,
                             aligned_va, va, length))
    rows.sort()
    print(f"ELF_EXEC_SEGMENT_CANDIDATES={len(rows)}", flush=True)
    for rank, (delta, span, path, aligned_va, va, length) in enumerate(rows[:14], 1):
        shifted_pc = aligned_va + FAULT_OFFSET
        symbol_file = debug_path(path)
        print(f"RANK={rank} DISTANCE=0x{delta:x} EXEC_SPAN=0x{span:x} "
              f"DSO={path} DEBUG={symbol_file} ELF_PC=0x{shifted_pc:x}", flush=True)
        print("ADDR2LINE_BEGIN", flush=True)
        print(run("addr2line", "-a", "-f", "-C", "-i",
                  "-e", symbol_file, hex(shifted_pc)).strip(), flush=True)
        print("ADDR2LINE_END", flush=True)
    if not rows:
        raise SystemExit("NO_ELF_CANDIDATES - crash may be in an anonymous/JIT VMA")
    if rows[0][0] > 16 * PAGE:
        print("NO_SIZE_MATCH_WITHIN_64K: not enough evidence to identify "
              "faulting DSO; inspect anonymous/JIT mappings", flush=True)
    else:
        print("SIZE_CANDIDATE_FOUND: source identification still requires "
              "ELF/debug symbol corroboration", flush=True)
    print("OFFLINE_SYMBOL_TRIAGE_ONLY_NOT_WESTON_ACCEPTANCE", flush=True)


if __name__ == "__main__":
    main()
