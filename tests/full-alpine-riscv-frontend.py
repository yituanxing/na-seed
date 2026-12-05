"""Bounded host-only sampling for the slow installed RISC-V Xfce lane."""

import time


def pixel_metrics(before, after):
    if len(before) != len(after) or len(after) % 3:
        raise ValueError("incomparable frontend pixel buffers")
    samples = range(0, len(after), 3 * 37)
    colors = len({after[i:i + 3] for i in samples})
    changed = sum(before[i:i + 3] != after[i:i + 3] for i in samples)
    return colors, changed


def wait_for_frontend(before, capture, drain, report, *, clock=time.monotonic,
                      budget=540):
    """Return real changed/colorful pixels only, never infer from serial."""
    start = clock()
    deadline = start + budget
    next_report = start
    serial_chars = 0
    colors = changed = 0
    while (remaining := deadline - clock()) > 0:
        serial_chars += drain(min(3, remaining))
        if clock() >= deadline:
            break
        colors, changed = pixel_metrics(before, capture())
        now = clock()
        if now >= next_report:
            report(now - start, colors, changed)
            next_report = now + 30
        if now <= deadline and colors > 80 and changed > 300:
            return True, colors, changed, serial_chars
    report(clock() - start, colors, changed)
    return False, colors, changed, serial_chars
