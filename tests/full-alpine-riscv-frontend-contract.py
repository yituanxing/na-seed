#!/usr/bin/env python3
"""A dead/mostly black frontend and a genuinely late paint are distinct."""

from importlib import import_module

observer = import_module("full-alpine-riscv-frontend")
black = bytes(3 * 37 * 500)
late = bytearray(black)
one_pixel = bytearray(black)
one_pixel[:3] = b"\x02\x02\x02"
for i in range(500):
    start = i * 37 * 3
    late[start:start + 3] = bytes([1, i % 127, 255])
late = bytes(late)
one_pixel = bytes(one_pixel)
assert observer.pixel_metrics(black, late) == (127, 500)


def run(capture_fn, budget):
    elapsed = 0
    reports = []

    def drain(sec):
        nonlocal elapsed
        elapsed += sec
        return 1

    result = observer.wait_for_frontend(
        black, lambda: capture_fn(elapsed), drain,
        lambda *event: reports.append(event), clock=lambda: elapsed, budget=budget)
    return result, elapsed, reports


passed, elapsed, reports = run(lambda sec: late if sec >= 303 else black, 540)
assert passed[:3] == (True, 127, 500) and elapsed == 303
assert reports[0][:3] == (3, 1, 0)
for content in [black, one_pixel]:
    failed, elapsed, reports = run(lambda _: content, 540)
    assert failed[0] is False and elapsed == 540 and reports[-1][0] == 540
failed, elapsed, _ = run(lambda sec: late if sec >= 540 else black, 540)
assert failed[0] is False and elapsed == 540
print("ALPINE_RISCV_HOST_FRONTEND_CONTRACT_PASS")
