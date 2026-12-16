#!/usr/bin/env python3
"""USBPods S31 HIL console smoke test (does NOT flash the device).

Requires an already programmed board connected via the product CDC port
(cafe:7015) or an explicit --port. Refuses the Espressif USB-Serial/JTAG
debug port (303a:1001).

Example:
    python3 user/tools/hil_smoke.py
    python3 user/tools/hil_smoke.py --port /dev/serial/by-id/usb-USBPods_*
"""

from __future__ import annotations

import argparse
import queue
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / "usbpods_webui"))
from web_serial import SerialPort, discover_port, list_ports, tty_usb_ids  # noqa: E402

CHECKS = [
    ("status", "status:", 2.0),
    ("metrics", "metrics:", 2.0),
    ("slots", "SLOT ", 2.0),
    ("tasks", "TASK ", 6.0),
    ("rates", "rates:", 4.0),
]


def is_debug_port(port: str) -> bool:
    ids = tty_usb_ids(port) if port.startswith("/dev/") else None
    return ids == ("303a", "1001")


def wait_for(lines: "queue.Queue[str|None]", prefix: str, timeout: float) -> str:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        remaining = max(0.0, deadline - time.monotonic())
        try:
            line = lines.get(timeout=min(remaining, 0.2))
        except queue.Empty:
            continue
        if line is None:
            break
        if line.startswith(prefix):
            return line
    raise TimeoutError(f"no line starting with {prefix!r} within {timeout:.1f}s")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default=None, help="product CDC serial port")
    args = parser.parse_args(argv)

    port = args.port or discover_port()
    if not port:
        print("ERROR: no USBPods product port found; pass --port", file=sys.stderr)
        return 2
    if is_debug_port(port):
        print("ERROR: refusing USB-Serial/JTAG debug port; use product CDC (cafe:7015)",
              file=sys.stderr)
        return 2

    lines: "queue.Queue[str|None]" = queue.Queue()
    sp = SerialPort(port, lines)
    if not sp.open():
        print(f"ERROR: open {port} failed: {sp.error}", file=sys.stderr)
        return 2
    failures = 0
    try:
        for cmd, prefix, timeout in CHECKS:
            # Drain stale output before sending each command.
            while True:
                try:
                    lines.get_nowait()
                except queue.Empty:
                    break
            if not sp.write(cmd):
                print(f"FAIL {cmd}: write error: {sp.error}")
                failures += 1
                continue
            try:
                line = wait_for(lines, prefix, timeout)
                print(f"OK {cmd}: {line[:120]}")
            except TimeoutError as exc:
                print(f"FAIL {cmd}: {exc}")
                failures += 1
        sp.write("trace clear")
    finally:
        sp.close()
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
