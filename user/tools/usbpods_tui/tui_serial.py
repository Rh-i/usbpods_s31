"""串口发现与读写：Linux termios 或 pyserial（Linux/Windows）。

优先使用 pyserial（跨平台，Windows 必需）；Linux 没装 pyserial 时退回
标准库 termios，保持原来的零依赖用法。
"""

from __future__ import annotations

import glob
import os
import queue
import sys
import threading
import time

IS_WINDOWS = sys.platform.startswith("win")

try:
    import serial as _pyserial
    from serial.tools import list_ports as _serial_ports

    HAVE_PYSERIAL = True
except ImportError:  # Linux 可以退回 termios；Windows 会在 open() 报错提示安装
    _pyserial = None
    _serial_ports = None
    HAVE_PYSERIAL = False

if not IS_WINDOWS:
    import fcntl
    import select
    import struct
    import termios

USB_VID = "cafe"
USB_PID = "7015"
_USB_VID_INT = 0xCAFE
_USB_PID_INT = 0x7015


def _ids(vid, pid) -> str:
    if vid is None or pid is None:
        return "----:----"
    return f"{vid:04x}:{pid:04x}"


def tty_usb_ids(tty: str) -> tuple[str, str] | None:
    """Linux sysfs 查询；Windows 没有这个路径，返回 None。"""
    if IS_WINDOWS:
        return None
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


def _is_usbpods(vid, pid, *texts: str) -> bool:
    if (vid, pid) == (_USB_VID_INT, _USB_PID_INT):
        return True
    return any("USBPods" in (t or "") for t in texts)


def list_ports() -> list[tuple[str, str, str]]:
    """返回 (设备名, vid:pid, 描述)。Windows 上设备名是 COMx。"""
    result: list[tuple[str, str, str]] = []
    seen: set[str] = set()

    if HAVE_PYSERIAL:
        try:
            comports = _serial_ports.comports()
        except Exception:
            comports = []
        for port in comports:
            vid = getattr(port, "vid", None)
            pid = getattr(port, "pid", None)
            description = getattr(port, "description", "") or ""
            product = getattr(port, "product", "") or ""
            manufacturer = getattr(port, "manufacturer", "") or ""
            if vid is None and pid is None:
                # 过滤 Linux 的 ttyS* 等非 USB 串口；Windows 的 CDC 通常
                # 描述里带 "USB"，仍然保留。
                text = f"{description} {product} {manufacturer}".lower()
                if "usb" not in text and "usbpods" not in text:
                    continue
            if _is_usbpods(vid, pid, description, product, manufacturer):
                desc = "USBPods S31（控制台）"
            elif (vid, pid) == (0x303A, 0x1001):
                desc = "Espressif USB Serial/JTAG（调试口）"
            else:
                desc = ""
            result.append((port.device, _ids(vid, pid), desc))
            seen.add(port.device)

    if not IS_WINDOWS:
        # pyserial 不可用时仍然保留原来的 /dev/ttyACM* 扫描。
        for tty in sorted(glob.glob("/dev/ttyACM*")):
            if tty in seen:
                continue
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
    for device, ids, desc in list_ports():
        if ids == f"{USB_VID}:{USB_PID}" or "USBPods S31" in desc:
            return device
    return None


# --------------------------------------------------------------------------
# 串口读写
# --------------------------------------------------------------------------


class SerialPort:
    def __init__(self, port: str, lines: "queue.Queue[str|None]"):
        self.port = port
        self.lines = lines
        self.fd: int | None = None
        self._ser = None
        self.lock = threading.Lock()
        self.running = False
        self.error: str | None = None
        self.thread: threading.Thread | None = None

    def open(self) -> bool:
        # pyserial 在 Windows 必需；Linux 失败时还可以退回 termios。
        if HAVE_PYSERIAL:
            try:
                ser = _pyserial.Serial(
                    self.port,
                    baudrate=115200,
                    timeout=0.2,
                    write_timeout=1,
                )
                try:
                    ser.dtr = True
                    ser.rts = True
                except Exception:
                    pass
                time.sleep(0.25)
                self._ser = ser
                self.error = None
                self.running = True
                self.thread = threading.Thread(
                    target=self._reader_serial, name="serial-rx", daemon=True
                )
                self.thread.start()
                return True
            except Exception as exc:
                self.error = str(exc)
                if IS_WINDOWS:
                    return False

        if IS_WINDOWS:
            self.error = "Windows 需要 pyserial：pip install pyserial"
            return False

        try:
            fd = os.open(self.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError as exc:
            self.error = str(exc)
            return False

        try:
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
        except (OSError, termios.error) as exc:
            try:
                os.close(fd)
            except OSError:
                pass
            self.error = str(exc)
            return False
        time.sleep(0.25)

        self.fd = fd
        self.error = None
        self.running = True
        self.thread = threading.Thread(target=self._reader, name="serial-rx", daemon=True)
        self.thread.start()
        return True

    def close(self) -> None:
        self.running = False
        if self._ser is not None:
            try:
                self._ser.close()
            except Exception:
                pass
            self._ser = None
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fd = None

    def write(self, text: str) -> bool:
        data = (text + "\n").encode("utf-8")
        if self._ser is not None:
            try:
                with self.lock:
                    self._ser.write(data)
                    self._ser.flush()
                return True
            except Exception as exc:
                self.error = str(exc)
                return False
        if self.fd is None:
            return False
        try:
            with self.lock:
                os.write(self.fd, data)
            return True
        except OSError as exc:
            self.error = str(exc)
            return False

    def _reader_serial(self) -> None:
        buf = b""
        while self.running and self._ser is not None:
            try:
                chunk = self._ser.read(4096)
            except Exception as exc:
                self.error = str(exc)
                break
            if not chunk:
                continue
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                self.lines.put(raw.rstrip(b"\r").decode("utf-8", "replace"))
        self.running = False
        self.lines.put(None)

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
