#!/bin/sh
set -e
TGOS_WESTON_PROBE=1 TGOS_WESTON_2D_APP_REPLAY=1 \
  sh tests/tgos-render-alpine.sh
work=build/tgos-weston-alpine
cp "$work/serial.log" "$work/serial-first.log"
cp "$work/weston-desktop.ppm" "$work/weston-desktop-first.ppm"
cp "$work/qmp-input.log" "$work/qmp-first.log"
cp "$work/qmp-terminal-before.xwd" "$work/qmp-terminal-before-first.xwd"
cp "$work/qmp-terminal-after.xwd" "$work/qmp-terminal-after-first.xwd"
grep -Fq "TGOS_WESTON_MORE_APPS_REAL_XFCE4_VTE_SHELL_INPUT_PASS" "$work/serial-first.log"
grep -Fq "TGOS_WESTON_MORE_APPS_REAL_RISTRETTO_PNG_PASS" "$work/serial-first.log"
# The SECOND QEMU process uses the existing physical ext4 file.
# Never mkfs or seed data again; prove persisted bytes after boot.
TGOS_WESTON_PROBE=1 TGOS_WESTON_2D_APP_REPLAY=1 \
  TGOS_WESTON_EXT4_REOPEN=1 sh tests/tgos-render-alpine.sh
grep -Fq "TGOS_WESTON_EXT4_GUI_REOPEN_PASS" "$work/serial.log"
grep -Fq "TGOS_WESTON_EXT4_REOPEN_VTE_COMMAND_PERSISTED_PASS" "$work/serial.log"
# Host e2fsck/debugfs assertions run in tgos-render-alpine.sh
# after each QEMU exits; their PASS lines belong to the host job
# log, not the guest serial.log. Independently verify the offline
# artifact files instead of grep'ing host messages in serial.
grep -Fq "Type: regular" "$work/ext4-vte-command.txt"
test "$(cat "$work/ext4-note.txt")" = "naseed gui roundtrip"
test "$(cat "$work/ext4-archive.txt")" = "naseed gui roundtrip"
test -s "$work/qmp-reopen-visible.xwd"
echo "TGOS_WESTON_EXT4_INDEPENDENT_REBOOT_PASS"
