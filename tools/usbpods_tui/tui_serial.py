"""串口发现与 termios 读写。"""

from __future__ import annotations

import fcntl
import glob
import os
import queue
import select
import struct
import termios
import threading
import time

USB_VID = "cafe"
USB_PID = "7015"


def tty_usb_ids(tty: str) -> tuple[str, str] | None:
    name = os.path.basename(tty)
    path = os.path.realpath(f"/sys/class/tty/{name}/device")
    for _ in range(10):
        vf = os.path.join(path, "idVendor")
        pf = os.path.join(path, "idProduct")
        if os.path.exists(vf) and os.path.exists(pf):
            try:
                with open(vf, encoding="ascii") as f:
                    vid = f.read().strip()
                with open(pf, encoding="ascii") as f:
                    pid = f.read().strip()
            except OSError:
                return None
            return vid, pid
        parent = os.path.dirname(path)
        if parent == path:
            break
        path = parent
    return None


def list_ports() -> list[tuple[str, str, str]]:
    result = []
    for tty in sorted(glob.glob("/dev/ttyACM*")):
        ids = tty_usb_ids(tty)
        if ids is None:
            result.append((tty, "----:----", ""))
            continue
        vid, pid = ids
        if (vid, pid) == (USB_VID, USB_PID):
            desc = "USBPods S31（控制台）"
        elif (vid, pid) == ("303a", "1001"):
            desc = "Espressif USB Serial/JTAG（调试口）"
        else:
            desc = ""
        result.append((tty, f"{vid}:{pid}", desc))
    return result


def discover_port() -> str | None:
    for tty, ids, _desc in list_ports():
        if ids == f"{USB_VID}:{USB_PID}":
            return tty
    return None


# --------------------------------------------------------------------------
# 串口读写（termios + select）
# --------------------------------------------------------------------------

class SerialPort:
    def __init__(self, port: str, lines: "queue.Queue[str|None]"):
        self.port = port
        self.lines = lines
        self.fd: int | None = None
        self.lock = threading.Lock()
        self.running = False
        self.error: str | None = None
        self.thread: threading.Thread | None = None

    def open(self) -> bool:
        try:
            fd = os.open(self.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError as exc:
            self.error = str(exc)
            return False

        attrs = termios.tcgetattr(fd)
        attrs[0] = 0
        attrs[1] = 0
        attrs[2] = termios.CLOCAL | termios.CREAD | termios.CS8
        attrs[3] = 0
        attrs[4] = termios.B115200
        attrs[5] = termios.B115200
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        # 固件在 DTR 未拉高时会清空 CDC TX 环。
        fcntl.ioctl(
            fd,
            termios.TIOCMBIS,
            struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS),
        )
        time.sleep(0.25)

        self.fd = fd
        self.error = None
        self.running = True
        self.thread = threading.Thread(target=self._reader, name="serial-rx", daemon=True)
        self.thread.start()
        return True

    def close(self) -> None:
        self.running = False
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fd = None

    def write(self, text: str) -> bool:
        if self.fd is None:
            return False
        data = (text + "\n").encode("utf-8")
        try:
            with self.lock:
                os.write(self.fd, data)
            return True
        except OSError as exc:
            self.error = str(exc)
            return False

    def _reader(self) -> None:
        buf = b""
        while self.running and self.fd is not None:
            try:
                ready, _, _ = select.select([self.fd], [], [], 0.2)
            except (OSError, ValueError):
                break
            if not ready:
                continue
            try:
                chunk = os.read(self.fd, 4096)
            except BlockingIOError:
                continue
            except OSError as exc:
                self.error = str(exc)
                break
            if not chunk:
                self.error = "设备已关闭"
                break
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                self.lines.put(raw.rstrip(b"\r").decode("utf-8", "replace"))
        self.running = False
        self.lines.put(None)


# --------------------------------------------------------------------------
# 显示宽度（中文等宽字符）
# --------------------------------------------------------------------------

