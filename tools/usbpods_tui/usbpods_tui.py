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

STATE_LABELS = {
    "idle": "空闲",
    "connecting": "连接中",
    "connected": "已连接",
    "disconnecting": "断开中",
    "offline": "离线",
}


# --------------------------------------------------------------------------
# 串口发现
# --------------------------------------------------------------------------

def tty_usb_ids(tty: str) -> tuple[str, str] | None:
    """从 sysfs 读取 tty 所属 USB 设备的 (idVendor, idProduct)。"""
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
# 串口读写（termios + select，不依赖 pyserial）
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
                self.error = "设备已关闭"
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
        self.ldac_kbps = 660
        self.ldac_mode = 660
        self.ldac_on = True
        self.kbps = 0
        self.usb_rate = 0
        self.usb_bits = 0
        self.usb_ch = 0
        self.codec_rate = 0
        self.cpu0 = 0
        self.cpu1 = 0
        self.tx_auto = True
        self.tx_dbm = 18
        self.store = ""
        self.pending_confirm: str | None = None
        self.pending_pair: tuple[int, str, str] | None = None
        self.pair_target_slot = 0
        self.link_state = "idle"
        self.last_retry = 0.0

    # ---- 串口 ----
    def connect(self) -> bool:
        if self.sp.open():
            self.log(f"已连接串口 {self.port}")
            self.send("slots")
            self.send("status")
            self.send("metrics")
            self.send("store")
            return True
        self.log(f"打开串口失败：{self.sp.error}")
        return False

    def send(self, cmd: str) -> None:
        if not self.sp.write(cmd):
            self.log(f"写入失败：{self.sp.error}")
            self.disconnected()

    def disconnected(self) -> None:
        self.sp.close()
        self.link_state = "offline"
        self.log("串口断开，正在重试…")

    def log(self, text: str) -> None:
        stamp = time.strftime("%H:%M:%S")
        self.logs.append(f"{stamp} {text}")
        if len(self.logs) > 100:
            self.logs = self.logs[-100:]

    def state_label(self) -> str:
        return STATE_LABELS.get(self.link_state, self.link_state)

    def codec_label(self) -> str:
        if self.codec in ("SBC", "AAC", "LDAC"):
            return self.codec
        return "无"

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
            self.log("开始扫描")
            return
        if line == "EVT SCAN_END":
            self.scan_active = False
            self.log(f"扫描完成，共 {len(self.scan)} 个设备")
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
            self._parse_store(line[6:])
            return
        if line.startswith("metrics: "):
            self._parse_metrics(line[9:])
            return
        if line.startswith("status: "):
            self._parse_status(line[8:])
            return
        if line.startswith("OK ") or line == "OK":
            self.log(f"命令成功：{line}")
            return
        if line.startswith("ERR"):
            self.log(f"命令失败：{line}")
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
        if self.link_state in ("connected", "idle", "disconnecting"):
            self.log(
                f"状态：{self.state_label()}；槽位 {self.cur_slot or '-'}；"
                f"编码 {self.codec_label()}"
            )

    def _parse_pair(self, text: str) -> None:
        parts = text.split()
        if not parts:
            return
        slot = parts[0]
        result = parts[1] if len(parts) > 1 else ""
        if result == "ok":
            self.log(f"配对到槽位 {slot} 成功")
            self.send("slots")
        elif result == "err":
            self.log(f"配对到槽位 {slot} 失败")
        else:
            self.log(f"槽位 {slot} 配对中…")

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

    def _parse_metrics(self, text: str) -> None:
        kv = self._kv(text)
        try:
            self.cpu0 = int(kv.get("cpu0", "0"))
            self.cpu1 = int(kv.get("cpu1", "0"))
            self.usb_rate = int(kv.get("usb_rate", "0"))
            self.usb_bits = int(kv.get("usb_bits", "0"))
            self.usb_ch = int(kv.get("usb_ch", "0"))
            self.codec_rate = int(kv.get("codec_rate", "0"))
            self.kbps = int(kv.get("kbps", "0"))
            self.ldac_mode = int(kv.get("ldac_mode", str(self.ldac_mode)))
        except ValueError:
            pass
        txpwr = kv.get("txpwr", "")
        if txpwr == "auto":
            self.tx_auto = True
        else:
            try:
                self.tx_dbm = int(txpwr)
                self.tx_auto = False
            except ValueError:
                pass

    def _parse_store(self, text: str) -> None:
        kv = self._kv(text)
        used = kv.get("nvs_used", "?")
        free = kv.get("nvs_free", "?")
        total = kv.get("nvs_total", "?")
        slots = kv.get("slots", "?")
        linkkeys = kv.get("linkkeys_est", "?")
        self.store = (
            f"存储：NVS 已用 {used}/{total} 条，空闲 {free}；"
            f"槽位表 {slots} B；链路密钥约 {linkkeys} B"
        )

    def _parse_status(self, text: str) -> None:
        kv = self._kv(text)
        self.connected = kv.get("connected", "0") == "1"
        try:
            self.cur_slot = int(kv.get("slot", "0"))
        except ValueError:
            self.cur_slot = 0
        self.mac = kv.get("mac", "")
        codec_id = kv.get("codec", "0")
        self.codec = {"1": "SBC", "2": "AAC", "3": "LDAC"}.get(codec_id, "none")
        try:
            self.volume = int(kv.get("vol", "0"))
        except ValueError:
            self.volume = 0
        try:
            self.stream = int(kv.get("stream", "0"))
        except ValueError:
            self.stream = 0
        try:
            self.ldac_kbps = int(kv.get("ldac", str(self.ldac_kbps)))
        except ValueError:
            pass
        try:
            self.ldac_mode = int(kv.get("ldac_mode", str(self.ldac_mode)))
        except ValueError:
            pass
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
            self.log(f"槽位 {self.slot_sel} 为空")
            return
        self.send(f"connect {self.slot_sel}")
        self.log(f"正在连接槽位 {self.slot_sel}")

    def begin_pair(self) -> None:
        """在槽位面板按 Enter：选定配对槽位，焦点跳到扫描结果。"""
        slot = self.slots.get(self.slot_sel)
        if slot and slot["used"]:
            name = slot["name"] or slot["mac"]
            self.log(f"槽位 {self.slot_sel} 已有 {name}；配对成功将覆盖")
        self.pair_target_slot = self.slot_sel
        self.focus = 1
        if not self.scan:
            self.log(f"已选择槽位 {self.slot_sel}；按 s 扫描，再在右侧选择设备")
        else:
            self.log(f"已选择槽位 {self.slot_sel}；在右侧选择设备后按 Enter 配对")

    def send_pair(self, slot: int, mac: str, name: str) -> None:
        self.send(f"pair {slot} {mac}")
        self.log(f"配对 {name or mac} 到槽位 {slot}")
        self.pair_target_slot = 0
        self.pending_pair = None
        self.pending_confirm = None
        self.focus = 0

    def pair_scan(self) -> None:
        """把扫描选中设备配对到已选槽位（Enter/p 共用）。"""
        if not self.scan:
            self.log("扫描列表为空，请先按 s 扫描")
            return
        if self.scan_sel >= len(self.scan):
            self.scan_sel = 0
        slot = self.pair_target_slot or self.slot_sel
        item = self.scan[self.scan_sel]
        existing = self.slots.get(slot)
        if existing and existing["used"] and existing["mac"] != item["mac"]:
            self.pending_confirm = "pair"
            self.pending_pair = (slot, item["mac"], item["name"])
            self.log(f"槽位 {slot} 已有耳机；按 y 确认覆盖，其他取消")
            return
        self.send_pair(slot, item["mac"], item["name"])

    def do_pair_from_scan(self) -> None:
        if self.pair_target_slot == 0:
            self.log("请先在左侧选择槽位并按 Enter，再选择扫描设备")
            self.focus = 0
            return
        self.pair_scan()

    def quick_pair(self) -> None:
        if self.pair_target_slot == 0:
            self.pair_target_slot = self.slot_sel
            self.focus = 1
        self.pair_scan()

    def forget(self) -> None:
        slot = self.slots.get(self.slot_sel)
        if slot is None or not slot["used"]:
            self.log(f"槽位 {self.slot_sel} 为空")
            return
        self.pending_confirm = "forget"
        self.log(f"按 y 确认忘记槽位 {self.slot_sel}（会删除链路密钥）")

    def rename(self, stdscr) -> None:
        slot = self.slots.get(self.slot_sel)
        if slot is None or not slot["used"]:
            self.log(f"槽位 {self.slot_sel} 为空")
            return
        name = self.prompt(stdscr, f"重命名槽位 {self.slot_sel}：")
        if name:
            self.send(f"rename {self.slot_sel} {name}")
            self.log(f"槽位 {self.slot_sel} 改名为 {name}")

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
            self.log("已关闭 AAC（下次连接生效）")
        else:
            self.send("codec aac on")
            self.log("已开启 AAC（下次连接生效）")

    def ldac_cycle(self) -> None:
        order = [0, 330, 660, 990]
        try:
            idx = order.index(self.ldac_mode)
        except ValueError:
            idx = 2
        nxt = order[(idx + 1) % len(order)]
        self.ldac_mode = nxt
        if nxt == 0:
            self.send("ldac auto")
            self.log("LDAC 码率切换为 自动（ABR，运行中生效）")
        else:
            self.send(f"ldac {nxt}")
            self.log(f"LDAC 码率切换为 {nxt} kbps（运行中生效）")

    def tx_cycle(self) -> None:
        order = ["auto", 18, 12, 8, 4]
        current = "auto" if self.tx_auto else self.tx_dbm
        try:
            idx = order.index(current)
        except ValueError:
            idx = 0
        nxt = order[(idx + 1) % len(order)]
        if nxt == "auto":
            self.tx_auto = True
            self.send("txpower auto")
            self.log("TX 功率切换为 自动（下次连接生效）")
        else:
            self.tx_auto = False
            self.tx_dbm = int(nxt)
            self.send(f"txpower {nxt}")
            self.log(f"TX 功率切换为 {nxt} dBm（下次连接生效）")

    def ldac_toggle(self) -> None:
        self.ldac_on = not self.ldac_on
        self.send("codec ldac on" if self.ldac_on else "codec ldac off")
        self.log("已开启 LDAC（下次连接生效）" if self.ldac_on
                 else "已关闭 LDAC（下次连接生效）")

    # ---- 帮助 ----
    def show_help(self, stdscr) -> None:
        h, w = stdscr.getmaxyx()
        lines = [
            "USBPods S31 使用说明",
            "",
            "1-4        选择槽位",
            "↑ / ↓      移动选择；Tab 在槽位/扫描结果之间切换",
            "Enter      在槽位：选定配对槽位，焦点跳到扫描结果",
            "           在扫描结果：把选中设备配对到已选槽位",
            "g          连接当前槽位（切换已配对耳机）",
            "p          快捷配对：当前槽位 + 选中的扫描设备",
            "Esc        取消配对选择",
            "s          扫描约 13 秒，结果出现在右侧",
            "d          断开当前耳机（不会自动重连）",
            "f          忘记当前槽位（按 y 确认，会删链路密钥）",
            "r          重命名当前槽位",
            "c          切换 AAC 开/关（下次连接生效）",
            "l          切换 LDAC 码率 自动/330/660/990（运行中生效）",
            "k          开关 LDAC（下次连接生效）",
            "t          切换 TX 功率 自动/18/12/8/4 dBm（下次连接生效）",
            "i          立即刷新",
            "h          显示本帮助",
            "q          退出",
            "",
            "首次配对：耳机进入配对模式 → s 扫描 → 1-4 选槽位 → Enter",
            "          → 右侧 ↑/↓ 选设备 → Enter 配对（已占用槽位需 y 确认）",
            "切换耳机：1-4 选目标槽位 → g；固件会先断开旧耳机再连新的",
            "LDAC：耳机需在 Sony App 开启“声音质量优先/LDAC”，",
            "      连接后按 l 循环 330/660/990；状态栏显示实际协商结果",
            "",
            "按任意键返回",
        ]
        stdscr.timeout(-1)
        stdscr.erase()
        for i, text in enumerate(lines):
            if i >= h - 1:
                break
            stdscr.addstr(i, 0, fit(text, w - 1))
        stdscr.refresh()
        try:
            stdscr.get_wch()
        except (curses.error, KeyboardInterrupt):
            pass
        stdscr.timeout(100)

    # ---- 绘制 ----
    def draw(self, stdscr) -> None:
        stdscr.erase()
        h, w = stdscr.getmaxyx()
        if h < 16 or w < 60:
            stdscr.addstr(0, 0, fit("终端太小（至少需要 60×16）", w - 1))
            stdscr.refresh()
            return

        left_w = max(40, w // 2)
        right_w = w - left_w - 1

        # 顶部状态
        head = f"USBPods S31  {self.port}  [{self.state_label()}]"
        stdscr.addstr(0, 0, fit(head, w - 1), curses.A_BOLD)
        ldac_mode = "自动" if self.ldac_mode == 0 else f"{self.ldac_mode}"
        line2 = (
            f"槽位 {self.cur_slot or '-'}  MAC {self.mac or '--'}  "
            f"编码 {self.codec_label()}  LDAC {ldac_mode}  "
            f"音量 {self.volume}  码流 {self.stream}"
        )
        stdscr.addstr(1, 0, fit(line2, w - 1))

        usb = ("--" if self.usb_rate == 0
               else f"{self.usb_rate // 1000}k/{self.usb_bits}bit/{self.usb_ch}ch")
        codec_rate = "--" if self.codec_rate == 0 else f"{self.codec_rate // 1000}k"
        limit = 990 if self.codec == "LDAC" else 0
        line3 = (
            f"USB {usb}  编码 {codec_rate}  流 {self.kbps}kbps"
            + (f" / 上限 {limit}" if limit else "")
            + f"  CPU0 {self.cpu0}%  CPU1 {self.cpu1}%  "
            + (f"TX 自动" if self.tx_auto else f"TX {self.tx_dbm}dBm")
        )
        stdscr.addstr(2, 0, fit(line3, w - 1), curses.A_DIM)

        top = 4
        bottom = h - LOG_LINES - 3

        # 槽位面板
        title = "配对槽位"
        if self.pair_target_slot:
            title = f"配对槽位（目标 {self.pair_target_slot}）"
        elif self.focus == 0:
            title += "（焦点）"
        stdscr.addstr(top, 0, fit(title, left_w), curses.A_BOLD)
        for idx, n in enumerate(range(1, SLOT_COUNT + 1)):
            row = top + 1 + idx
            if row >= bottom:
                break
            slot = self.slots[n]
            mark = ">" if (self.focus == 0 and n == self.slot_sel) else " "
            cur = "*" if slot["cur"] else " "
            name = slot["name"] or ("（空）" if not slot["used"] else "（未命名）")
            text = f"{mark} {n} {cur} " + fit(name, 14) + " " + slot["mac"]
            attr = curses.A_REVERSE if (self.focus == 0 and n == self.slot_sel) else curses.A_NORMAL
            stdscr.addstr(row, 0, fit(text, left_w), attr)

        # 扫描面板
        sx = left_w + 1
        if self.pair_target_slot:
            scan_title = f"槽位 {self.pair_target_slot} 选设备（Enter 配对）"
        else:
            scan_title = "扫描结果"
        if self.scan_active:
            scan_title += "（扫描中…）"
        stdscr.addstr(top, sx, fit(scan_title, right_w), curses.A_BOLD)
        if not self.scan:
            stdscr.addstr(top + 1, sx, fit("（按 s 开始扫描）", right_w), curses.A_DIM)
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
            stdscr.addstr(bottom, 0, fit(self.store, w - 1), curses.A_DIM)

        # 日志
        log_top = bottom + 1
        stdscr.addstr(log_top, 0, fit("日志", w - 1), curses.A_BOLD)
        for i, text in enumerate(self.logs[-LOG_LINES:]):
            row = log_top + 1 + i
            if row >= h - 1:
                break
            stdscr.addstr(row, 0, fit(text, w - 1))

        # 帮助行
        help_text = (
            "[Tab]切换 [↑↓]选择 [1-4]槽位 [Enter]选槽/配对 [g]连接 "
            "[d]断开 [f]忘记 [r]改名 [c]AAC [l]LDAC码率 [k]LDAC开关 [t]TX功率 [s]扫描 [h]帮助 [q]退出"
        )
        stdscr.addstr(h - 1, 0, fit(help_text, w - 1), curses.A_REVERSE)
        stdscr.refresh()

    # ---- 主循环 ----
    def on_key(self, ch, stdscr) -> None:
        if self.pending_confirm:
            if isinstance(ch, str) and ch.lower() == "y":
                if self.pending_confirm == "forget":
                    self.send(f"forget {self.slot_sel}")
                    self.log(f"已忘记槽位 {self.slot_sel}")
                elif self.pending_confirm == "pair" and self.pending_pair:
                    slot, mac, name = self.pending_pair
                    self.send_pair(slot, mac, name)
            else:
                self.log("已取消")
                self.pair_target_slot = 0
                self.pending_pair = None
                self.focus = 0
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
            elif ch == 27:  # Esc
                if self.pair_target_slot:
                    self.log("已取消配对选择")
                    self.pair_target_slot = 0
                    self.pending_pair = None
                    self.focus = 0
            return

        if ch in ("\n", "\r"):
            if self.focus == 1:
                self.do_pair_from_scan()
            else:
                self.begin_pair()
        elif ch == "\t":
            self.focus = 1 - self.focus
        elif ch in "1234":
            self.slot_sel = int(ch)
            if self.pair_target_slot:
                self.pair_target_slot = int(ch)
            else:
                self.focus = 0
        elif ch == "s":
            self.send("scan")
            self.log("请求扫描")
        elif ch == "g":
            self.connect_slot()
        elif ch == "p":
            self.quick_pair()
        elif ch == "d":
            self.send("disconnect")
            self.log("断开")
        elif ch == "f":
            self.forget()
        elif ch == "r":
            self.rename(stdscr)
        elif ch == "c":
            self.codec_toggle()
        elif ch == "l":
            self.ldac_cycle()
        elif ch == "k":
            self.ldac_toggle()
        elif ch == "t":
            self.tx_cycle()
        elif ch == "i":
            self.refresh()
        elif ch == "h":
            self.show_help(stdscr)
        elif ch == "q":
            self.running = False

    def run(self, stdscr) -> None:
        curses.curs_set(0)
        stdscr.nodelay(True)
        stdscr.timeout(100)
        self.connect()
        last_poll = time.time()
        last_slots = time.time()
        last_metrics = time.time()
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

            if time.time() - last_metrics > 1.0:
                self.send("metrics")
                last_metrics = time.time()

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
    parser = argparse.ArgumentParser(description="USBPods S31 四槽位终端界面")
    parser.add_argument("--port", help="串口设备（默认自动发现 cafe:7015）")
    parser.add_argument("--list", action="store_true", help="列出串口后退出")
    args = parser.parse_args(argv)

    locale.setlocale(locale.LC_ALL, "")

    if args.list:
        ports = list_ports()
        if not ports:
            print("没有找到 /dev/ttyACM*")
            return 1
        for tty, ids, desc in ports:
            print(f"{ids}  {tty}  {desc}")
        return 0

    port = args.port or discover_port()
    if not port:
        print("未找到 USBPods S31（cafe:7015）；请用 --port 指定或 --list 查看", file=sys.stderr)
        return 1
    if not os.path.exists(port):
        print(f"串口不存在：{port}", file=sys.stderr)
        return 1

    app = App(port)
    try:
        curses.wrapper(app.run)
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
