"""Measure real AF_UNIX round trips in two processes, with bounded CPU competitors."""
import os
import signal
import socket
import statistics
import time


def reap(pid, *, abort=False):
    if abort:
        try:
            os.kill(pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
    _, status = os.waitpid(pid, 0)
    if not abort and status:
        raise RuntimeError(f"echo peer status={status}")


def spin():
    # Independent work; automatically terminates if the probe is killed.
    limit = time.monotonic() + 8
    value = 2
    while time.monotonic() < limit:
        for _ in range(3000):
            value = (7 * value + 1) & 0xffffffff


def run_measured(n_busy):
    parent, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
    echo_pid = os.fork()
    if not echo_pid:
        parent.close()
        try:
            while data := child.recv(1):
                child.sendall(data)
        except Exception:
            os._exit(1)
        os._exit(0)
    child.close()
    busy = []
    success = False
    latencies = []
    try:
        # Enable runnable competition only after spawning the echoing peer.
        for _ in range(n_busy):
            pid = os.fork()
            if not pid:
                parent.close()
                spin()
                os._exit(0)
            busy.append(pid)
        for message in range(25):
            payload = bytes((message,))
            stamp = time.monotonic_ns()
            parent.sendall(payload)
            if parent.recv(1) != payload:
                raise RuntimeError("wrong echo")
            if message:
                latencies.append((time.monotonic_ns()-stamp)//1000)
        success = True
    finally:
        parent.close()
        reap(echo_pid, abort=not success)
        for pid in busy:
            reap(pid, abort=True)
    print(f"ALPINE_STREAM_RTT busy={n_busy} samples={len(latencies)} "
          f"min_us={min(latencies)} median_us={statistics.median(latencies):.1f} "
          f"max_us={max(latencies)}", flush=True)


if __name__ == "__main__":
    run_measured(0)
    run_measured(4)
