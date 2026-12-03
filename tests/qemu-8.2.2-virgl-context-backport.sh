#!/usr/bin/env bash
# Reproduce QEMU upstream's post-display-callback VirGL context restoration
# against the EXACT QEMU 8.2.2 baseline used by Ubuntu 24.04.
# Host-only A/B: no NaSeed guest/kernel/Mesa code is modified.
set -euo pipefail

repo_root="$(pwd)"
dest="$repo_root/build/void-xfce/aarch64/qemu-context-backport"
mkdir -p "$dest"
cd "$dest"
source_url="https://download.qemu.org/qemu-8.2.2.tar.xz"
source_sha="847346c1b82c1a54b2c38f6edbd85549edeb17430b7d4d3da12620e2962bc4f3"
archive=qemu-8.2.2.tar.xz
if [[ ! -f "$archive" ]] || ! echo "$source_sha  $archive" | sha256sum -c --status; then
    curl --fail --location --retry 3 --connect-timeout 15 --max-time 240 \
      "$source_url" -o "$archive.part"
    mv "$archive.part" "$archive"
fi
echo "$source_sha  $archive" | sha256sum -c -
if [[ ! -d qemu-8.2.2 ]]; then
    tar -xf "$archive"
fi
src="$dest/qemu-8.2.2/hw/display/virtio-gpu-virgl.c"
python3 - "$src" <<'PY'
import sys
from pathlib import Path
p=Path(sys.argv[1])
s=p.read_text()
cases=[
    ("VIRTIO_GPU_CMD_SET_SCANOUT", "virgl_cmd_set_scanout(g, cmd)"),
    ("VIRTIO_GPU_CMD_RESOURCE_FLUSH", "virgl_cmd_resource_flush(g, cmd)"),
]
for tag, call in cases:
    expected=f"    case {tag}:\n        {call};\n        break;"
    replacement=(f"    case {tag}:\n        {call};\n"
                 "        /* Upstream QEMU 2026: display callback switched GL context. */\n"
                 "        virgl_renderer_force_ctx_0();\n        break;")
    if s.count(replacement)==1:
        continue
    if s.count(expected)!=1:
        raise SystemExit(f"QEMU 8.2.2 upstream switch mismatch: {tag}")
    s=s.replace(expected,replacement)
p.write_text(s)
for tag, call in cases:
    expected=(f"    case {tag}:\n        {call};\n"
              "        /* Upstream QEMU 2026: display callback switched GL context. */\n"
              "        virgl_renderer_force_ctx_0();\n        break;")
    assert s.count(expected)==1, tag
print("VOID_QEMU_8_2_2_UPSTREAM_CONTEXT_BACKPORT_VERIFIED=1")
PY

mkdir -p "$dest/qemu-8.2.2/build"
cd "$dest/qemu-8.2.2/build"
if [[ ! -f build.ninja ]]; then
    ../configure --target-list=aarch64-softmmu \
      --enable-system --disable-user --disable-tools --disable-docs \
      --disable-werror --enable-sdl --enable-opengl \
      --enable-virglrenderer --disable-gtk --disable-vnc
fi
ninja -j 3 qemu-system-aarch64
test -x qemu-system-aarch64
./qemu-system-aarch64 --version
# Verification: the guest test resolves QEMU through its PATH, so only
# the child emulator is replaced. Preserve independent system tools.
mkdir -p "$dest/bin"
ln -sfn "$PWD/qemu-system-aarch64" "$dest/bin/qemu-system-aarch64"
echo "$dest/bin" >> "$GITHUB_PATH"
echo VOID_QEMU_UPSTREAM_CONTEXT_BACKPORT_READY=1
