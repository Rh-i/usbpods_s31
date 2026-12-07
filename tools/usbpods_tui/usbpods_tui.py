#!/usr/bin/env python3
"""USBPods S31 终端界面（Python 3 标准库，零第三方依赖）。

通过产品 USB CDC 串口（VID:PID cafe:7015）管理 4 个耳机配对槽位：
扫描、配对、连接、切换、断开、忘记、重命名、查看状态与 NVS 占用。

用法：
  python3 tools/usbpods_tui/usbpods_tui.py            # 自动发现产品口
  python3 tools/usbpods_tui/usbpods_tui.py --port /dev/ttyACM0
  python3 tools/usbpods_tui/usbpods_tui.py --list     # 只列串口，不打开
"""

from __future__ import annotations

import argparse
import curses
import fcntl
import glob
import locale
import os
import queue
import select
import struct
import sys
import termios
import threading
import time
import unicodedata

USB_VID = "cafe"
USB_PID = "7015"
SLOT_COUNT = 4
LOG_LINES = 6


# --------------------------------------------------------------------------
# 串口发现
# --------------------------------------------------------------------------

def tty_usb_ids(tty: str) -> tuple[str, str] | None:
    """读 sysfs，返回 tty 所属 USB 设备的 (idVendor, idProduct)。"""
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
    """返回 [(tty, vid:pid, 描述)]，按设备名排序。"""
    result = []
    for tty in sorted(glob.glob("/dev/ttyACM*")):
        ids = tty_usb_ids(tty)
        if ids is None:
            result.append((tty, "----:----", ""))
            continue
        vid, pid = ids
        if (vid, pid) == (USB_VID, USB_PID):
            desc = "USBPods S31 (console)"
        elif (vid, pid) == ("303a", "1001"):
            desc = "Espressif USB Serial/JTAG (debug)"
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
# 串口读写（termios + select，避免 pyserial 依赖）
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
        attrs[0] = 0  # iflag
        attrs[1] = 0  # oflag
        attrs[2] = termios.CLOCAL | termios.CREAD | termios.CS8
        attrs[3] = 0  # lflag
        attrs[4] = termios.B115200
        attrs[5] = termios.B115200
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        # 固件在 DTR 未拉高时会清空 CDC TX 环，必须显式置位。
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
                self.error = "device closed"
                break
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.rstrip(b"\r").decode("utf-8", "replace")
                self.lines.put(line)
        self.running = False
        self.lines.put(None)  # 通知主循环：端口断了


# --------------------------------------------------------------------------
# 显示宽度（中文等宽字符）
# --------------------------------------------------------------------------

def char_width(ch: str) -> int:
    if unicodedata.combining(ch):
        return 0
    return 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1


def fit(text: str, width: int) -> str:
    """按显示宽度截断/补空格，避免中文把布局撑破。"""
    if width <= 0:
        return ""
    out: list[str] = []
    used = 0
    for ch in text:
        cw = char_width(ch)
        if used + cw > width:
            break
        out.append(ch)
        used += cw
    if used < width:
        out.append(" " * (width - used))
    return "".join(out)


# --------------------------------------------------------------------------
# 应用状态与界面
# --------------------------------------------------------------------------

class App:
    def __init__(self, port: str):
        self.port = port
        self.q: "queue.Queue[str|None]" = queue.Queue()
        self.sp = SerialPort(port, self.q)
        self.running = True
        self.logs: list[str] = []
        self.slots: dict[int, dict] = {
            n: {"used": False, "cur": False, "mac": "--", "name": ""}
            for n in range(1, SLOT_COUNT + 1)
        }
        self.scan: list[dict] = []
        self.scan_active = False
        self.focus = 0          # 0=槽位, 1=扫描结果
        self.slot_sel = 1
        self.scan_sel = 0
        self.connected = False
        self.cur_slot = 0
        self.mac = ""
        self.codec = "none"
        self.volume = 0
        self.stream = 0
        self.store = ""
        self.pending_confirm: str | None = None
        self.link_state = "idle"
        self.last_retry = 0.0

    # ---- 串口 ----
    def connect(self) -> bool:
        if self.sp.open():
            self.log(f"connected {self.port}")
            self.send("slots")
            self.send("status")
            self.send("store")
            return True
        self.log(f"open failed: {self.sp.error}")
        return False

    def send(self, cmd: str) -> None:
        if not self.sp.write(cmd):
            self.log(f"write failed: {self.sp.error}")
            self.disconnected()

    def disconnected(self) -> None:
        self.sp.close()
        self.link_state = "offline"
        self.log("serial disconnected; retrying...")

    def log(self, text: str) -> None:
        stamp = time.strftime("%H:%M:%S")
        self.logs.append(f"{stamp} {text}")
        if len(self.logs) > 100:
            self.logs = self.logs[-100:]

    # ---- 协议解析 ----
    def handle_line(self, line: str) -> None:
        if not line:
            return
        if line.startswith("EVT SCAN "):
            self._parse_scan(line[9:])
            return
        if line == "EVT SCAN_BEGIN":
            self.scan_active = True
            self.scan.clear()
            self.log("scan started")
            return
        if line == "EVT SCAN_END":
            self.scan_active = False
            self.log(f"scan done ({len(self.scan)})")
            self.send("slots")
            return
        if line.startswith("EVT STATE "):
            self._parse_state(line[10:])
            return
        if line.startswith("EVT PAIR "):
            self._parse_pair(line[9:])
            return
        if line.startswith("SLOT "):
            self._parse_slot(line[5:])
            return
        if line.startswith("STORE "):
            self.store = line[6:]
            return
        if line.startswith("status: "):
            self._parse_status(line[8:])
            return
        if line.startswith("OK ") or line == "OK":
            self.log(f"> {line}")
            return
        if line.startswith("ERR"):
            self.log(f"! {line}")
            return

    @staticmethod
    def _kv(text: str) -> dict[str, str]:
        result: dict[str, str] = {}
        for token in text.split():
            if "=" in token:
                key, value = token.split("=", 1)
                result[key] = value
        return result

    def _parse_scan(self, text: str) -> None:
        # EVT SCAN <mac> major=<n> [name...]
        parts = text.split(" ", 2)
        if len(parts) < 2:
            return
        mac, major_s = parts[0], parts[1]
        name = parts[2] if len(parts) > 2 else ""
        try:
            major = int(major_s.split("=", 1)[1])
        except (IndexError, ValueError):
            major = 0
        for item in self.scan:
            if item["mac"] == mac:
                item["name"] = name
                item["major"] = major
                return
        self.scan.append({"mac": mac, "name": name, "major": major})
        if self.scan_sel >= len(self.scan):
            self.scan_sel = max(0, len(self.scan) - 1)

    def _parse_state(self, text: str) -> None:
        kv = self._kv(text)
        self.link_state = kv.get("state", self.link_state)
        self.connected = self.link_state == "connected"
        try:
            self.cur_slot = int(kv.get("slot", "0"))
        except ValueError:
            self.cur_slot = 0
        self.mac = kv.get("mac", "")
        self.codec = kv.get("codec", self.codec)
        try:
            self.volume = int(kv.get("vol", str(self.volume)))
        except ValueError:
            pass
        for n, slot in self.slots.items():
            slot["cur"] = n == self.cur_slot
        self.log(f"state={self.link_state} slot={self.cur_slot} codec={self.codec}")

    def _parse_pair(self, text: str) -> None:
        parts = text.split()
        if not parts:
            return
        slot = parts[0]
        result = parts[1] if len(parts) > 1 else ""
        if result == "ok":
            self.log(f"pair slot {slot} ok")
            self.send("slots")
        elif result == "err":
            self.log(f"pair slot {slot} failed")
        else:
            self.log(f"pair slot {slot} ...")

    def _parse_slot(self, text: str) -> None:
        # SLOT <n> used=.. cur=.. mac=.. name=<rest>
        parts = text.split(" ", 1)
        if len(parts) != 2:
            return
        try:
            n = int(parts[0])
        except ValueError:
            return
        if n not in self.slots:
            return
        body = parts[1]
        name = ""
        if "name=" in body:
            body, name = body.split("name=", 1)
        kv = self._kv(body)
        self.slots[n] = {
            "used": kv.get("used", "0") == "1",
            "cur": kv.get("cur", "0") == "1",
            "mac": kv.get("mac", "--"),
            "name": name,
        }

    def _parse_status(self, text: str) -> None:
        kv = self._kv(text)
        self.connected = kv.get("connected", "0") == "1"
        try:
            self.cur_slot = int(kv.get("slot", "0"))
        except ValueError:
            self.cur_slot = 0
        self.mac = kv.get("mac", "")
        codec_id = kv.get("codec", "0")
        self.codec = {"1": "SBC", "2": "AAC"}.get(codec_id, "none")
        try:
            self.volume = int(kv.get("vol", "0"))
        except ValueError:
            self.volume = 0
        try:
            self.stream = int(kv.get("stream", "0"))
        except ValueError:
            self.stream = 0
        self.link_state = "connected" if self.connected else "idle"
        for n, slot in self.slots.items():
            slot["cur"] = n == self.cur_slot

    # ---- 操作 ----
    def refresh(self) -> None:
        self.send("slots")
        self.send("status")
        self.send("store")

    def connect_slot(self) -> None:
        slot = self.slots.get(self.slot_sel)
        if slot is None or not slot["used"]:
            self.log(f"slot {self.slot_sel}: empty")
            return
        self.send(f"connect {self.slot_sel}")
        self.log(f"connect slot {self.slot_sel}")

    def pair_scan(self) -> None:
        if not self.scan:
            self.log("scan list empty; press s first")
            return
        if self.scan_sel >= len(self.scan):
            self.scan_sel = 0
        item = self.scan[self.scan_sel]
        self.send(f"pair {self.slot_sel} {item['mac']}")
        self.log(f"pair {item['name'] or item['mac']} -> slot {self.slot_sel}")

    def forget(self) -> None:
        slot = self.slots.get(self.slot_sel)
        if slot is None or not slot["used"]:
            self.log(f"slot {self.slot_sel}: empty")
            return
        self.pending_confirm = "forget"
        self.log(f"press y to confirm forget slot {self.slot_sel}")

    def rename(self, stdscr) -> None:
        slot = self.slots.get(self.slot_sel)
        if slot is None or not slot["used"]:
            self.log(f"slot {self.slot_sel}: empty")
            return
        name = self.prompt(stdscr, f"rename slot {self.slot_sel}: ")
        if name:
            self.send(f"rename {self.slot_sel} {name}")

    def prompt(self, stdscr, label: str) -> str:
        h, w = stdscr.getmaxyx()
        curses.curs_set(1)
        stdscr.timeout(-1)
        stdscr.addstr(h - 2, 0, fit(label, w - 1), curses.A_BOLD)
        stdscr.refresh()
        try:
            raw = stdscr.getstr(h - 2, min(len(label), w - 2), max(1, w - len(label) - 2))
            text = raw.decode("utf-8", "replace") if isinstance(raw, bytes) else raw
        except (curses.error, KeyboardInterrupt):
            text = ""
        finally:
            curses.curs_set(0)
            stdscr.timeout(100)
        return text.strip()

    def codec_toggle(self) -> None:
        if self.codec == "AAC":
            self.send("codec aac off")
            self.log("AAC disabled (next connection)")
        else:
            self.send("codec aac on")
            self.log("AAC enabled (next connection)")

    # ---- 绘制 ----
    def draw(self, stdscr) -> None:
        stdscr.erase()
        h, w = stdscr.getmaxyx()
        if h < 16 or w < 60:
            stdscr.addstr(0, 0, "terminal too small (need 60x16)")
            stdscr.refresh()
            return

        left_w = max(40, w // 2)
        right_w = w - left_w - 1

        # Header
        status = self.link_state.upper()
        head = f"USBPods S31  {self.port}  [{status}]"
        stdscr.addstr(0, 0, fit(head, w - 1), curses.A_BOLD)
        line2 = (
            f"slot={self.cur_slot or '-'} mac={self.mac or '--'} "
            f"codec={self.codec} vol={self.volume} stream={self.stream}"
        )
        stdscr.addstr(1, 0, fit(line2, w - 1))

        top = 3
        bottom = h - LOG_LINES - 3
        panel_h = max(4, bottom - top)

        # 槽位面板
        title = "SLOTS" + ("  <focus>" if self.focus == 0 else "")
        stdscr.addstr(top, 0, fit(title, left_w), curses.A_BOLD)
        for idx, n in enumerate(range(1, SLOT_COUNT + 1)):
            row = top + 1 + idx
            if row >= bottom:
                break
            slot = self.slots[n]
            mark = ">" if (self.focus == 0 and n == self.slot_sel) else " "
            cur = "*" if slot["cur"] else " "
            name = slot["name"] or ("(empty)" if not slot["used"] else "(unnamed)")
            text = f"{mark} {n} {cur} " + fit(name, 14) + " " + slot["mac"]
            attr = curses.A_REVERSE if (self.focus == 0 and n == self.slot_sel) else curses.A_NORMAL
            stdscr.addstr(row, 0, fit(text, left_w), attr)

        # 扫描面板
        sx = left_w + 1
        scan_title = "SCAN RESULTS"
        if self.scan_active:
            scan_title += "  [scanning...]"
        stdscr.addstr(top, sx, fit(scan_title, right_w), curses.A_BOLD)
        if not self.scan:
            stdscr.addstr(top + 1, sx, fit("(press s to scan)", right_w), curses.A_DIM)
        for idx, item in enumerate(self.scan):
            row = top + 1 + idx
            if row >= bottom:
                break
            selected = self.focus == 1 and idx == self.scan_sel
            name = item["name"] or item["mac"]
            text = f"{'>' if selected else ' '} " + fit(name, 12) + " " + item["mac"]
            attr = curses.A_REVERSE if selected else curses.A_NORMAL
            stdscr.addstr(row, sx, fit(text, right_w), attr)

        # 存储行
        if self.store:
            stdscr.addstr(bottom, 0, fit("STORE " + self.store, w - 1), curses.A_DIM)

        # 日志
        log_top = bottom + 1
        stdscr.addstr(log_top, 0, fit("LOG", w - 1), curses.A_BOLD)
        for i, text in enumerate(self.logs[-LOG_LINES:]):
            row = log_top + 1 + i
            if row >= h - 1:
                break
            stdscr.addstr(row, 0, fit(text, w - 1))

        # 帮助
        help_text = (
            "[Tab]focus [↑↓]select [1-4]slot [Enter]connect [p]air "
            "[d]isconnect [f]orget [r]ename [c]odec [s]can [i]refresh [q]uit"
        )
        stdscr.addstr(h - 1, 0, fit(help_text, w - 1), curses.A_REVERSE)
        stdscr.refresh()

    # ---- 主循环 ----
    def on_key(self, ch, stdscr) -> None:
        if self.pending_confirm:
            if isinstance(ch, str) and ch.lower() == "y":
                if self.pending_confirm == "forget":
                    self.send(f"forget {self.slot_sel}")
                    self.log(f"forget slot {self.slot_sel}")
            else:
                self.log("cancelled")
            self.pending_confirm = None
            return

        if isinstance(ch, int):
            if ch == curses.KEY_UP:
                if self.focus == 0:
                    self.slot_sel = max(1, self.slot_sel - 1)
                else:
                    self.scan_sel = max(0, self.scan_sel - 1)
            elif ch == curses.KEY_DOWN:
                if self.focus == 0:
                    self.slot_sel = min(SLOT_COUNT, self.slot_sel + 1)
                elif self.scan:
                    self.scan_sel = min(len(self.scan) - 1, self.scan_sel + 1)
            return

        if ch in ("\n", "\r"):
            if self.focus == 1:
                self.pair_scan()
            else:
                self.connect_slot()
        elif ch == "\t":
            self.focus = 1 - self.focus
        elif ch in "1234":
            self.slot_sel = int(ch)
            self.focus = 0
        elif ch == "s":
            self.send("scan")
            self.log("scan requested")
        elif ch == "p":
            self.pair_scan()
        elif ch == "d":
            self.send("disconnect")
            self.log("disconnect")
        elif ch == "f":
            self.forget()
        elif ch == "r":
            self.rename(stdscr)
        elif ch == "c":
            self.codec_toggle()
        elif ch == "i":
            self.refresh()
        elif ch == "q":
            self.running = False

    def run(self, stdscr) -> None:
        curses.curs_set(0)
        stdscr.nodelay(True)
        stdscr.timeout(100)
        self.connect()
        last_poll = time.time()
        last_slots = time.time()
        while self.running:
            try:
                ch = stdscr.get_wch()
            except curses.error:
                ch = None
            except KeyboardInterrupt:
                break
            if ch is not None:
                self.on_key(ch, stdscr)

            while True:
                try:
                    line = self.q.get_nowait()
                except queue.Empty:
                    break
                if line is None:
                    self.disconnected()
                else:
                    self.handle_line(line)

            if self.link_state == "offline" and time.time() - self.last_retry > 2.0:
                self.last_retry = time.time()
                port = discover_port() or self.port
                self.port = port
                self.sp = SerialPort(port, self.q)
                self.connect()

            if time.time() - last_poll > 5.0:
                self.send("status")
                last_poll = time.time()

            if time.time() - last_slots > 10.0:
                self.send("slots")
                self.send("store")
                last_slots = time.time()

            self.draw(stdscr)

        self.sp.close()


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="USBPods S31 4-slot TUI")
    parser.add_argument("--port", help="serial device (default: auto-detect cafe:7015)")
    parser.add_argument("--list", action="store_true", help="list serial ports and exit")
    args = parser.parse_args(argv)

    locale.setlocale(locale.LC_ALL, "")

    if args.list:
        ports = list_ports()
        if not ports:
            print("no /dev/ttyACM* found")
            return 1
        for tty, ids, desc in ports:
            print(f"{ids}  {tty}  {desc}")
        return 0

    port = args.port or discover_port()
    if not port:
        print("USBPods S31 (cafe:7015) not found; use --port or --list", file=sys.stderr)
        return 1
    if not os.path.exists(port):
        print(f"port not found: {port}", file=sys.stderr)
        return 1

    app = App(port)
    try:
        curses.wrapper(app.run)
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
