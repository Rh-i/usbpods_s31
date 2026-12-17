#!/usr/bin/env python3
"""USBPods S31 bug-branch VHCI/BTstack error-path reproduction helper.

Requires:
  - firmware built from branch 'bug' with the console commands vhcifail/
    vhcistat/bterrortest (added on that branch)
  - the WebUI must not hold the product CDC port
  - board connected via product CDC + debug USB Serial/JTAG

Example:
  python3 user/tools/repro/vhci_repro.py --label fixed --out user/tools/repro/results/fixed.log
"""
from __future__ import annotations
import argparse, glob, os, select, sys, termios, threading, time, tty

def open_raw(path: str, rdwr: bool = True) -> int:
    fd = os.open(path, (os.O_RDWR if rdwr else os.O_RDONLY) | os.O_NOCTTY | os.O_NONBLOCK)
    tty.setraw(fd)
    return fd

def read_for(fd: int, seconds: float) -> str:
    end = time.time() + seconds
    data = b""
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.1)
        if r:
            try:
                chunk = os.read(fd, 8192)
                if chunk:
                    data += chunk
            except BlockingIOError:
                pass
    return data.decode("utf-8", "replace")

def product_dev() -> str | None:
    g = glob.glob("/dev/serial/by-id/usb-USBPods_USBPods_S31_*-if02")
    return g[0] if g else None

def debug_dev() -> str | None:
    g = glob.glob("/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*-if00")
    return g[0] if g else None

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--label", default="run")
    ap.add_argument("--out", required=True)
    ap.add_argument("--no-reboot", action="store_true")
    args = ap.parse_args()

    ddev, pdev = debug_dev(), product_dev()
    if not ddev or not pdev:
        print("missing serial port", ddev, pdev, file=sys.stderr)
        return 2
    log_lines: list[str] = []
    def emit(s: str = "") -> None:
        print(s)
        log_lines.append(s)

    dbg: list[str] = []
    stop = False
    dfd = open_raw(ddev, rdwr=False)
    def reader() -> None:
        while not stop:
            r, _, _ = select.select([dfd], [], [], 0.05)
            if r:
                try:
                    b = os.read(dfd, 8192)
                    if b:
                        dbg.append(b.decode("utf-8", "replace"))
                except BlockingIOError:
                    pass
    th = threading.Thread(target=reader, daemon=True)
    th.start()
    time.sleep(0.5)

    pfd = open_raw(pdev)
    def send(cmd: str) -> None:
        os.write(pfd, (cmd + "\n").encode())
        time.sleep(0.15)
    def cmd(c: str, wait: float = 0.4) -> str:
        send(c)
        out = read_for(pfd, wait)
        emit(f">>> {c}")
        emit(out.rstrip("\r\n"))
        return out

    if not args.no_reboot:
        emit(">>> reboot (capture boot probe)")
        send("reboot")
        os.close(pfd)
        time.sleep(8)
        for _ in range(20):
            pdev = product_dev()
            if pdev:
                try:
                    pfd = open_raw(pdev)
                    break
                except OSError:
                    pass
            time.sleep(0.5)
        else:
            print("product port did not come back", file=sys.stderr)
            return 3
        for _ in range(10):
            out = read_for(pfd, 0.3)
            send("status")
            out = read_for(pfd, 0.5)
            emit(out.rstrip("\r\n"))
            if "connected=1" in out and "stream=1" in out:
                break
            time.sleep(1)

    cmd("status")
    cmd("vhcistat")
    cmd("rates", 1.3)
    cmd("bterrortest")
    time.sleep(0.6)
    cmd("vhcistat")
    cmd("rates", 1.3)
    cmd("vhcifail 20")
    time.sleep(3)
    cmd("vhcistat")
    cmd("rates", 1.3)
    cmd("vhcifail 0")
    time.sleep(3)
    cmd("vhcistat")
    cmd("rates", 1.3)
    cmd("stats")
    cmd("status")
    time.sleep(0.5)
    stop = True
    time.sleep(0.2)
    try:
        os.close(dfd)
    except OSError:
        pass
    debug_text = "".join(dbg)
    emit("\n=== DEBUG (filtered) ===")
    keys = ("VHCI_REPRO", "REPRO hci", "BTSTACK_REPRO", "ACL Packet sent failed")
    for line in debug_text.splitlines():
        if any(k in line for k in keys):
            emit(line)
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as f:
        f.write("\n".join(log_lines) + "\n")
    print(f"saved {args.out}")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
