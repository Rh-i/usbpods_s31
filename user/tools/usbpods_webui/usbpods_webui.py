#!/usr/bin/env python3
"""USBPods S31 WebUI：只用 Python 标准库的跨平台浏览器界面。

与 TUI 共存（二选一运行，见 README）：
  - 同一套 CDC 控制台协议（cafe:7015）
  - 同样的槽位、编码、格式、TX、音量、扫描、配对操作
  - 增加主机格式按钮、诊断面板、日志面板、自动刷新等

运行：
  python3 user/tools/usbpods_webui/usbpods_webui.py
  python3 user/tools/usbpods_webui/usbpods_webui.py --list
  python3 user/tools/usbpods_webui/usbpods_webui.py --port /dev/serial/by-id/usb-USBPods_USBPods_S31_*-if02
  python3 user/tools/usbpods_webui/usbpods_webui.py --demo
"""

from __future__ import annotations

import argparse
import json
import os
import queue
import re
import secrets
import shutil
import subprocess
import sys
import threading
import time
import webbrowser
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

from web_serial import (IS_LINUX, IS_WINDOWS, SerialPort, backend_name,
                        discover_port, list_port_info, list_ports, platform_name)

VERSION = "1.0.10"
SLOT_COUNT = 4
CODEC_ORDER = ("LDAC", "LHDC", "AAC-ELD", "AAC", "SBC")
CODEC_BITS = {"SBC": 1, "AAC": 2, "LDAC": 3, "AAC-ELD": 4, "LHDC": 5}
CODEC_ID_NAMES = {1: "SBC", 2: "AAC", 3: "LDAC", 4: "AAC-ELD", 5: "LHDC"}
LDAC_MODES = ("auto", 330, 660, 990)
LHDC_MODES = ("auto", 256, 400, 500, 900, 1000)
LDAC_HZ_MODES = ("auto", 44100, 48000, 88200, 96000)
LDAC_BITS_MODES = ("auto", 16, 24)
LHDC_HZ_MODES = ("auto", 44100, 48000, 96000)
LHDC_BITS_MODES = ("auto", 16, 24)
PKT_MODES = ("auto", "2dh5", "3dh5")
TX_MODES = ("auto", 4, 8, 12, 14, 18)
HOST_RATES = (44100, 48000, 88200, 96000)
STATE_LABELS = {
    "idle": "空闲",
    "connecting": "连接中",
    "connected": "已连接",
    "disconnecting": "断开中",
    "offline": "串口离线",
}
DIAG_PREFIXES = ("metrics:", "MEM ", "stats:", "STORE ", "btinfo:", "rssi",
                 "CODEC ", "SLOT ", "SLOTCFG ", "TASK ", "rates:", "MODE ",
                 "BTMODE ")
MAC_RE = re.compile(r"^[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}$")


def _kv(text: str) -> dict[str, str]:
    result: dict[str, str] = {}
    for token in text.split():
        if "=" in token:
            key, value = token.split("=", 1)
            result[key] = value
    return result


def _as_int(value, default: int = 0) -> int:
    try:
        return int(value)
    except (TypeError, ValueError):
        return default


class App:
    """设备状态、CDC 协议解析和动作分发。"""

    def __init__(self, port: str | None, demo: bool = False):
        self.demo = demo
        self.port = port or ""
        self.q: "queue.Queue[str|None]" = queue.Queue()
        self.sp: SerialPort | None = None
        self.stop_event = threading.Event()
        self.lock = threading.RLock()
        # Serializes port open/close/switch; _send also checks object identity
        # so a write failure on an old port cannot close a newly opened one.
        self._serial_lock = threading.RLock()
        self.token = secrets.token_urlsafe(18)

        self.link_state = "idle"
        self.connected = False
        self.cur_slot = 0
        self.mac = ""
        self.codec = "none"
        self.volume = 0
        self.stream = 0
        self.playing = 0
        self.bt_mode = "unified"
        self.kbps = 0
        self.sbc_bp = 0
        self.usb_rate = 0
        self.usb_bits = 0
        self.usb_ch = 0
        self.codec_rate = 0
        self.codec_bits = 0
        self.req_rate = 0
        self.req_bits = 0
        self.rx_bytes = 0
        self.rx_pkts = 0
        self.slot_ready = 0
        self.cpu0 = 0
        self.cpu1 = 0
        self.temp_c = None
        self.tx_mode: str | int = "auto"
        self.mem = {"int_used": 0, "int_total": 0, "int_largest": 0,
                    "ps_used": 0, "ps_total": 0}
        self.mem2 = {}
        self.iram = {}
        self.psram = {}
        self.nvs = {"used": 0, "free": 0, "total": 0}
        self.stats = {"tx_pkts": 0, "push_drops": 0, "send_fails": 0}
        self.rates = {}
        self.trace: list[dict] = []
        self.trace_total = 0
        self.trace_at = 0.0
        self._trace_batch: list[dict] = []
        # 设备重连/清空后忽略旧请求残留的 TRACE 行，直到下一条
        # TRACE_BEGIN 到达（固件重启时 seq 会从 0 重新开始）。
        self._trace_wait_begin = True
        # Diagnostic polling is expensive on the firmware console; allow
        # disabling it for A/B tests and low-overhead operation.  Rates are
        # useful on every firmware; trace is only present on newer builds.
        diag = os.environ.get("USBPODS_DIAG_POLL", "1") != "0"
        self.rates_poll = os.environ.get("USBPODS_RATES_POLL", "1" if diag else "0") != "0"
        self.trace_poll = os.environ.get("USBPODS_TRACE_POLL", "1" if diag else "0") != "0"
        self.slot_cfg = {
            "codec_dis": 8, "codecs": "LHDC,AAC-ELD,AAC,SBC",
            "ldac": "auto", "ldac_hz": "auto", "ldac_bits": "auto",
            "ldac_pkt": "auto",
            "lhdc": "auto", "lhdc_hz": "auto", "lhdc_bits": "auto",
            "lhdc_pkt": "auto", "tx": "auto",
        }
        self.slot_cfg_slot = 0
        # 0 = 尚未手动选择；连接/状态上报后自动跟随当前槽位。
        # slot_manual is set by an explicit UI select/connect so auto-follow
        # does not fight the user's choice.
        self.selected_slot = 0
        self.slot_manual = False
        self.slots: dict[int, dict] = {
            n: {"used": False, "cur": False, "mac": "--", "name": "",
                "caps": set()}
            for n in range(1, SLOT_COUNT + 1)
        }
        self.scan: list[dict] = []
        self.scan_active = False
        self.scan_ts = 0.0
        self.auto_host = True
        self.last_usbreq: tuple[int, int] | None = None
        self.last_usbreq_at = 0.0
        # 连续多次请求主机切换仍不匹配时停止 Pause/Start 重试；主机格式
        # 追平或目标格式变化后自动复位。避免与固件的 S16→S24 兜底互相打架。
        self.host_apply_target: tuple[int, int] | None = None
        self.host_apply_attempts = 0
        self.host_apply_warned = False
        self.last_rx = time.time()
        self.last_retry = 0.0
        self.vol_sync_until = 0.0
        self.host_vol_poll_at = 0.0
        self.logs: deque[dict] = deque(maxlen=400)
        self.diag_text = ""
        self.diag_at = 0.0
        self.diag_collect_until = 0.0
        self._cfg_request_at = 0.0
        self._node_id: int | None = None
        self._node_at = 0.0
        self._host_apply_lock = threading.Lock()
        self._demo_slot_macs = {
            1: "02:00:00:00:00:01",
            2: "02:00:00:00:00:02",
            3: "02:00:00:00:00:03",
        }
        self._demo_names = {
            1: "Demo Buds Pro", 2: "Demo Headphones", 3: "Demo IEM"}
        self._demo_caps = {
            1: {"AAC-ELD", "AAC", "SBC"},
            2: {"LDAC", "AAC", "SBC"},
            3: {"LHDC", "AAC", "SBC"},
        }
        if demo:
            self.port = "demo"
            self.tx_mode = 18

    # ------------------------------------------------------------------
    # 日志
    # ------------------------------------------------------------------
    def log(self, text: str) -> None:
        stamp = time.strftime("%H:%M:%S")
        with self.lock:
            self.logs.append({"t": stamp, "text": text})

    def _reset_trace_cache(self) -> None:
        """Device reboot/reconnect clears firmware trace and restarts seq."""
        with self.lock:
            self.trace = []
            self.trace_total = 0
            self.trace_at = 0.0
            self._trace_batch = []
            self._trace_wait_begin = True

    def _reset_host_apply_state(self) -> None:
        """New link/session gets a fresh host-format retry budget."""
        with self.lock:
            self.host_apply_target = None
            self.host_apply_attempts = 0
            self.host_apply_warned = False
            self.last_usbreq = None
            self.last_usbreq_at = 0.0

    # ------------------------------------------------------------------
    # 串口连接
    # ------------------------------------------------------------------
    def _open_serial(self) -> bool:
        with self._serial_lock:
            return self._open_serial_locked()

    def _open_serial_locked(self) -> bool:
        if self.demo:
            return True
        if not self.port:
            self.port = discover_port() or ""
        if not self.port:
            self.link_state = "offline"
            self.sp = None
            return False
        try:
            info = next((p for p in list_port_info()
                         if p["device"] == self.port or p.get("stable") == self.port), None)
        except Exception:
            info = None
        if info is not None and info.get("role") == "debug":
            self.link_state = "offline"
            self.sp = None
            err = "调试口只用于烧录/日志，不能作为控制台"
            if getattr(self, "_last_open_error", None) != err:
                self._last_open_error = err
                self.log(err)
            return False
        self.q = queue.Queue()
        self.sp = SerialPort(self.port, self.q)
        if self.sp.open():
            self.link_state = "idle"
            self._last_open_error = None
            self.last_rx = time.time()
            self._reset_trace_cache()
            self._reset_host_apply_state()
            self.log(f"串口 {self.port} 已连接（{backend_name()}）")
            for cmd in ("slots", "status", "metrics", "store", "txpower",
                        "btmode", "codec"):
                self._send(cmd)
            self._send(f"slotcfg {self.selected_slot or 1}")
            # A failed initial write disconnects the port synchronously.
            # Do not report success with an empty/recycled port.
            return self.sp is not None
        self.link_state = "offline"
        error = self.sp.error or "未知错误"
        # 自动重试每 2 秒一次；同样的错误只在变化时写日志，避免刷屏。
        if getattr(self, "_last_open_error", None) != error:
            self._last_open_error = error
            self.log(f"打开串口失败：{error}")
        self.sp = None
        return False

    def select_port(self, path: str) -> tuple[bool, str]:
        with self._serial_lock:
            return self._select_port_locked(path)

    def _select_port_locked(self, path: str) -> tuple[bool, str]:
        """Switch serial port from the UI; empty path means auto-discover."""
        path = (path or "").strip()
        if path == "auto":
            path = ""
        if path:
            info = next((p for p in list_port_info()
                         if p["device"] == path or p.get("stable") == path), None)
            if info is not None:
                if info["role"] == "debug":
                    return False, "调试口只用于烧录/日志，不能作为控制台"
                # The UI may send /dev/ttyACMx.  Keep the stable by-id
                # path so a later re-enumeration does not strand the server.
                path = info.get("stable") or path
            else:
                # 只允许已发现的串口或平台标准稳定路径，避免任意文件被
                # 当作串口交给 SerialPort.open()。
                is_stable = (
                    (not IS_WINDOWS and path.startswith("/dev/serial/by-id/")
                     and os.path.exists(path)) or
                    (IS_WINDOWS and re.fullmatch(r"COM\d+", path, re.I) is not None)
                )
                if not is_stable:
                    return False, f"未找到串口：{path}"
        if self.sp is not None:
            self.sp.close()
            self.sp = None
        self.port = path
        self.q = queue.Queue()
        self.link_state = "offline"
        self.connected = False
        self._last_open_error = None
        self.last_retry = 0.0
        if self._open_serial():
            return True, f"已连接 {self.port}"
        return False, getattr(self, "_last_open_error", None) or "打开串口失败"

    def _serial_disconnected(self, source_q: "queue.Queue|None" = None,
                             source_sp=None) -> None:
        with self._serial_lock:
            self._serial_disconnected_locked(source_q, source_sp)

    def _serial_disconnected_locked(self, source_q: "queue.Queue|None" = None,
                                    source_sp=None) -> None:
        if self.demo:
            return
        # An old writer/reader can report a failure after the user switched
        # ports.  Only the object currently installed may tear it down.
        if source_sp is not None and source_sp is not self.sp:
            return
        # An old reader can deliver None after the user switched ports.
        # Ignore events that did not come from the current queue.
        if source_q is not None and source_q is not self.q:
            return
        if self.sp is not None:
            self.sp.close()
            self.sp = None
        # 丢弃旧 reader 线程可能延迟投递的 None，避免它关掉新端口。
        self.q = queue.Queue()
        self.link_state = "offline"
        self.connected = False
        self._reset_trace_cache()
        # A bare /dev/ttyACM* path is not stable across re-enumeration
        # (flash/reboot can move the product port from ACM1 to ACM3).
        # Clear it so the retry loop re-discovers the by-id product port.
        if self.port.startswith("/dev/ttyACM"):
            self.port = ""
        self.log("串口断开，自动重试…")

    def start(self) -> None:
        if self.demo:
            self._demo_init()
            threading.Thread(target=self._demo_loop,
                             name="web-demo", daemon=True).start()
            return
        self._open_serial()
        threading.Thread(target=self._loop, name="web-poller",
                         daemon=True).start()

    def stop(self) -> None:
        self.stop_event.set()
        if self.sp is not None:
            self.sp.close()

    def _send(self, cmd: str) -> None:
        if self.demo:
            self._demo_command(cmd)
            return
        sp = self.sp
        if sp is None:
            self.log(f"串口未打开，忽略命令：{cmd}")
            return
        if not sp.write(cmd):
            self.log(f"写入失败：{sp.error}")
            # If the port was switched while this write was in flight, the
            # failure belongs to the old object; do not close the new one.
            if sp is self.sp:
                self._serial_disconnected(source_sp=sp)

    # ------------------------------------------------------------------
    # CDC 协议解析
    # ------------------------------------------------------------------
    def _collect_diag(self, line: str) -> None:
        """诊断面板：把命令的多行输出收集到 diag_text。"""
        if time.time() > self.diag_collect_until:
            return
        if line.startswith(DIAG_PREFIXES):
            with self.lock:
                self.diag_text = (self.diag_text + line + "\n")[-8000:]
                self.diag_at = time.time()

    def _handle_line(self, line: str) -> None:
        if not line:
            return
        self.last_rx = time.time()
        self._collect_diag(line)
        if line.startswith("EVT SCAN "):
            self._parse_scan(line[9:])
        elif line == "EVT SCAN_BEGIN":
            with self.lock:
                self.scan_active = True
                self.scan_ts = time.time()
                self.scan.clear()
            self.log("扫描中…请让耳机进入配对模式")
        elif line == "EVT SCAN_END":
            with self.lock:
                self.scan_active = False
                count = len(self.scan)
            self.log(f"扫描完成：{count} 个设备")
        elif line.startswith("EVT USBREQ "):
            self._parse_usbreq(line[11:])
        elif line.startswith("BTMODE "):
            parts = line.split()
            if len(parts) >= 2:
                with self.lock:
                    self.bt_mode = parts[1]
        elif line.startswith("EVT VOL "):
            value = _as_int(line[8:].strip(), -1)
            if value < 0:
                return
            value = max(0, min(100, value))
            with self.lock:
                self.volume = value
            self._sync_host_volume(value)
        elif line.startswith("EVT STATE "):
            self._parse_state(line[10:])
        elif line.startswith("EVT PAIR "):
            self._parse_pair(line[9:])
        elif line.startswith("EVT A2DP "):
            self.log(line[4:])
        elif line.startswith("EVT AVRCP ") or line.startswith("EVT HID "):
            self.log(line[4:])
        elif line.startswith("SLOT "):
            self._parse_slot(line[5:])
        elif line.startswith("SLOTCFG "):
            self._parse_slotcfg(line[8:])
        elif line.startswith("TXPOWER "):
            self._parse_txpower(line[8:])
        elif line.startswith("metrics: "):
            self._parse_metrics(line[9:])
        elif line.startswith("MEM "):
            self._parse_mem(line[4:])
        elif line.startswith("MEM2 "):
            self._parse_mem2(line[5:])
        elif line.startswith("IRAM "):
            self._parse_iram(line[5:])
        elif line.startswith("PSRAM "):
            self._parse_psram(line[6:])
        elif line.startswith("rates: "):
            self._parse_rates(line[7:])
        elif line.startswith("TRACE"):
            self._parse_trace(line)
        elif line.startswith("status: "):
            self._parse_status(line[8:])
        elif line.startswith("STORE "):
            self._parse_store(line[6:])
        elif line.startswith("stats: "):
            self._parse_stats(line[7:])
        elif line.startswith("ERR"):
            self.log(f"命令失败：{line}")
        # OK / NOTE 不写日志，避免每条命令刷屏

    def _parse_scan(self, text: str) -> None:
        parts = text.split(" ", 2)
        if len(parts) < 2:
            return
        mac, major_s = parts[0], parts[1]
        name = parts[2] if len(parts) > 2 else ""
        major = _as_int(major_s.split("=", 1)[-1], 0)
        with self.lock:
            for item in self.scan:
                if item["mac"] == mac:
                    item["name"] = name or item["name"]
                    item["major"] = major
                    return
            self.scan.append({"mac": mac, "name": name, "major": major})

    def _parse_state(self, text: str) -> None:
        kv = _kv(text)
        new_state = kv.get("state", self.link_state)
        with self.lock:
            self.link_state = new_state
            self.connected = new_state == "connected"
            self.cur_slot = _as_int(kv.get("slot"), 0)
            self.mac = kv.get("mac", "")
            if "codec" in kv:
                self.codec = kv["codec"]
            if "volpct" in kv:
                self.volume = max(0, min(100, _as_int(kv.get("volpct"), self.volume)))
            elif "vol" in kv:
                raw = max(0, min(127, _as_int(kv.get("vol"), 64)))
                self.volume = int(round(raw * 100.0 / 127.0))
            for n, slot in self.slots.items():
                slot["cur"] = n == self.cur_slot
        if new_state in ("connected", "idle", "disconnecting"):
            self.log(f"{STATE_LABELS.get(new_state, new_state)}  "
                     f"槽位 {self.cur_slot or '-'}  "
                     f"{self.codec if self.codec != 'none' else '无'}")
        if new_state == "connected":
            with self.lock:
                if not self.slot_manual:
                    self.selected_slot = self.cur_slot or self.selected_slot or 1
                self.host_apply_target = None
                self.host_apply_attempts = 0
                self.host_apply_warned = False
                self.last_usbreq_at = 0.0
            self._send("slots")
            target = self.selected_slot or self.cur_slot
            if 1 <= target <= SLOT_COUNT:
                self._send(f"slotcfg {target}")

    def _parse_pair(self, text: str) -> None:
        parts = text.split()
        if not parts:
            return
        slot, result = parts[0], (parts[1] if len(parts) > 1 else "")
        if result == "ok":
            self.log(f"槽位 {slot} 配对成功")
            self._send("slots")
            self._send(f"slotcfg {self.selected_slot}")
        elif result == "err":
            self.log(f"槽位 {slot} 配对失败")
        else:
            self.log(f"槽位 {slot} 配对中…")

    def _parse_slot(self, text: str) -> None:
        parts = text.split(" ", 1)
        if len(parts) != 2:
            return
        n = _as_int(parts[0], 0)
        if n not in self.slots:
            return
        body = parts[1]
        name = ""
        if "name=" in body:
            body, name = body.split("name=", 1)
        kv = _kv(body)
        caps_s = kv.get("caps", "--")
        caps = set() if caps_s in ("--", "") else set(caps_s.split(","))
        with self.lock:
            self.slots[n] = {
                "used": kv.get("used", "0") == "1",
                "cur": kv.get("cur", "0") == "1",
                "mac": kv.get("mac", "--"),
                "name": name,
                "caps": caps,
            }

    def _parse_slotcfg(self, text: str) -> None:
        parts = text.split(" ", 1)
        if len(parts) != 2:
            return
        slot = _as_int(parts[0], 0)
        if slot < 1 or slot > SLOT_COUNT:
            return
        # On first open nobody has selected a slot yet. Adopt the slot whose
        # config we just requested, otherwise this reply would be discarded
        # and the UI would stay on "reading configuration" forever.
        if self.selected_slot == 0:
            self.selected_slot = slot
        if slot != self.selected_slot:
            return
        kv = _kv(parts[1])
        cfg = {
            "codec_dis": _as_int(kv.get("codec_dis"), 0),
            "codecs": kv.get("codecs", ""),
            "tx": kv.get("tx", "auto"),
        }
        for key in ("ldac", "lhdc"):
            raw = kv.get(key, "")
            if raw == "auto":
                cfg[key] = "auto"
            elif raw.isdigit():
                cfg[key] = int(raw)
        for key in ("ldac_hz", "ldac_bits", "lhdc_hz", "lhdc_bits"):
            raw = kv.get(key, "auto")
            cfg[key] = "auto" if raw == "auto" else (
                int(raw) if raw.isdigit() else "auto")
        for key in ("ldac_pkt", "lhdc_pkt"):
            raw = kv.get(key, "auto")
            cfg[key] = raw if raw in PKT_MODES else "auto"
        with self.lock:
            self.slot_cfg = cfg
            self.slot_cfg_slot = slot

    def _parse_txpower(self, text: str) -> None:
        value = text.split()[0] if text.split() else ""
        with self.lock:
            if value == "auto":
                self.tx_mode = "auto"
            elif value:
                self.tx_mode = _as_int(value, self.tx_mode)

    def _parse_usbreq(self, text: str) -> None:
        kv = _kv(text)
        rate = _as_int(kv.get("rate"), 0)
        bits = _as_int(kv.get("bits"), 0)
        if rate <= 0:
            return
        with self.lock:
            self.req_rate = rate
            self.req_bits = bits
        self._maybe_apply_host_rate(rate, bits)

    def _parse_metrics(self, text: str) -> None:
        kv = _kv(text)
        with self.lock:
            self.cpu0 = _as_int(kv.get("cpu0"), self.cpu0)
            self.cpu1 = _as_int(kv.get("cpu1"), self.cpu1)
            if "temp_c" in kv:
                t = _as_int(kv.get("temp_c"), -128)
                self.temp_c = t if t > -100 else None
            self.usb_rate = _as_int(kv.get("usb_rate"), 0)
            self.usb_bits = _as_int(kv.get("usb_bits"), 0)
            self.usb_ch = _as_int(kv.get("usb_ch"), 0)
            self.codec_rate = _as_int(kv.get("codec_rate"), 0)
            self.codec_bits = _as_int(kv.get("codec_bits"), 0)
            self.kbps = _as_int(kv.get("kbps"), 0)
            self.sbc_bp = _as_int(kv.get("sbc_bp"), 0)
            self.req_rate = _as_int(kv.get("req_rate"), 0)
            self.req_bits = _as_int(kv.get("req_bits"), 0)
            self.rx_bytes = _as_int(kv.get("rx_bytes"), self.rx_bytes)
            self.rx_pkts = _as_int(kv.get("rx_pkts"), self.rx_pkts)
            self.slot_ready = _as_int(kv.get("slot_ready"), self.slot_ready)
        if (self.req_rate and self.usb_rate == self.req_rate and
                self.usb_bits == self.req_bits):
            # 主机格式已追平：清掉重试计数，后续新的 USBREQ 仍可自动切换。
            with self.lock:
                self.last_usbreq = (self.req_rate, self.req_bits)
                self.last_usbreq_at = time.time()
                self.host_apply_target = (self.req_rate, self.req_bits)
                self.host_apply_attempts = 0
                self.host_apply_warned = False
        if (self.req_rate and self.codec_rate == self.req_rate and
                (self.codec_bits == self.req_bits or self.codec_bits == 0) and
                (self.usb_rate != self.req_rate or
                 self.usb_bits != self.req_bits)):
            self._maybe_apply_host_rate(self.req_rate, self.req_bits)

    def _parse_mem(self, text: str) -> None:
        kv = _kv(text)
        with self.lock:
            self.mem["int_used"] = _as_int(kv.get("ram_used"), 0)
            self.mem["int_total"] = _as_int(kv.get("ram_total"), 0)
            self.mem["int_largest"] = _as_int(kv.get("ram_largest"), 0)
            self.mem["ps_used"] = _as_int(kv.get("ps_used"), 0)
            self.mem["ps_total"] = _as_int(kv.get("ps_total"), 0)

    def _parse_store(self, text: str) -> None:
        kv = _kv(text)
        with self.lock:
            self.nvs["used"] = _as_int(kv.get("nvs_used"), 0)
            self.nvs["free"] = _as_int(kv.get("nvs_free"), 0)
            self.nvs["total"] = _as_int(kv.get("nvs_total"), 0)

    def _parse_stats(self, text: str) -> None:
        kv = _kv(text)
        with self.lock:
            self.stats["tx_pkts"] = _as_int(kv.get("tx_pkts"), 0)
            self.stats["push_drops"] = _as_int(kv.get("push_drops"), 0)
            self.stats["send_fails"] = _as_int(kv.get("send_fails"), 0)

    def _parse_mem2(self, text: str) -> None:
        kv = _kv(text)
        with self.lock:
            self.mem2 = {
                key: _as_int(value, 0) for key, value in kv.items()
            }

    def _parse_iram(self, text: str) -> None:
        kv = _kv(text)
        with self.lock:
            self.iram = {
                key: _as_int(value, 0) for key, value in kv.items()
            }

    def _parse_psram(self, text: str) -> None:
        kv = _kv(text)
        with self.lock:
            self.psram = {
                key: _as_int(value, 0) for key, value in kv.items()
            }

    def _parse_rates(self, text: str) -> None:
        kv = _kv(text)
        with self.lock:
            self.rates = {key: _as_int(value, 0) for key, value in kv.items()}

    def _parse_trace(self, text: str) -> None:
        """Parse the firmware TRACE lines into a bounded, de-duplicated ring."""
        if text.startswith("TRACE_BEGIN"):
            with self.lock:
                self._trace_wait_begin = False
                self.trace_total = _as_int(_kv(text).get("total"), 0)
                self._trace_batch = []
            return
        if text.startswith("TRACE_END"):
            with self.lock:
                if self._trace_wait_begin:
                    return
                batch = self._trace_batch
                existing = {int(e["seq"]): e for e in self.trace}
                incoming = {int(e["seq"]): e for e in batch}
                if existing and incoming:
                    incoming_last = max(incoming)
                    existing_last = max(existing)
                    # 设备重启/清空后 seq 从 0 重新开始，不能与旧缓存合并，
                    # 否则旧的高 seq 记录会把新事件挤出 UI 列表。
                    if (incoming_last < existing_last and
                            not set(incoming).issubset(set(existing))):
                        existing = {}
                existing.update(incoming)
                # The firmware ring is 64 entries; keeping more than that
                # makes the UI header report "last N of total" with N > total.
                limit = self.trace_total if self.trace_total > 0 else 64
                self.trace = [existing[k] for k in sorted(existing)[-limit:]]
                self.trace_at = time.time()
                self._trace_batch = []
            return
        if not text.startswith("TRACE "):
            return
        with self.lock:
            if self._trace_wait_begin:
                return
        kv = _kv(text[6:])
        try:
            entry = {
                "seq": _as_int(kv.get("seq"), 0),
                "t": _as_int(kv.get("t"), 0),
                "ev": str(kv.get("ev", "?")),
                "a": _as_int(kv.get("a"), 0),
                "b": _as_int(kv.get("b"), 0),
                "c": _as_int(kv.get("c"), 0),
            }
        except (TypeError, ValueError):
            return
        with self.lock:
            self._trace_batch.append(entry)

    def _parse_status(self, text: str) -> None:
        kv = _kv(text)
        with self.lock:
            self.connected = kv.get("connected", "0") == "1"
            self.cur_slot = _as_int(kv.get("slot"), 0)
            self.mac = kv.get("mac", "")
            codec_id = _as_int(kv.get("codec"), 0)
            self.codec = CODEC_ID_NAMES.get(codec_id, "none")
            if "volpct" in kv:
                self.volume = _as_int(kv.get("volpct"), 0)
            else:
                self.volume = (_as_int(kv.get("vol"), 0) * 100 + 63) // 127
            self.stream = _as_int(kv.get("stream"), 0)
            self.playing = _as_int(kv.get("playing"), 0)
            self.link_state = "connected" if self.connected else "idle"
            if self.connected and not self.slot_manual:
                self.selected_slot = self.cur_slot or self.selected_slot or 1
            for n, slot in self.slots.items():
                slot["cur"] = n == self.cur_slot
        # 打开页面后自动读取当前槽位配置，避免一直显示“读取中”。
        target = self.selected_slot or self.cur_slot
        now = time.time()
        if (target and self.slot_cfg_slot != target and
                now - self._cfg_request_at > 2.0):
            self._cfg_request_at = now
            self._send(f"slotcfg {target}")

    # ------------------------------------------------------------------
    # 主机格式 / 音量（Linux PipeWire）
    # ------------------------------------------------------------------
    def _usbpods_node_id(self, force: bool = False) -> int | None:
        if not IS_LINUX:
            return None
        now = time.time()
        if not force and now - self._node_at < 2.0:
            return self._node_id
        self._node_at = now
        self._node_id = None
        try:
            out = subprocess.run(["pw-dump"], timeout=3, check=False,
                                 capture_output=True, text=True)
            data = json.loads(out.stdout or "[]")
        except (OSError, subprocess.SubprocessError, json.JSONDecodeError):
            return None
        for obj in data:
            if obj.get("type") != "PipeWire:Interface:Node":
                continue
            props = obj.get("info", {}).get("props", {})
            text = f"{props.get('node.name', '')} {props.get('node.description', '')}"
            if ("USBPods" in text and
                    str(props.get("media.class", "")).startswith("Audio/Sink")):
                self._node_id = int(obj["id"])
                break
        return self._node_id

    def _maybe_apply_host_rate(self, rate: int, bits: int) -> None:
        if rate <= 0:
            return
        if rate not in HOST_RATES:
            self.log(f"忽略不支持的主机采样率请求 {rate} Hz")
            return
        if not self.auto_host:
            if self.last_usbreq != (rate, bits):
                self.last_usbreq = (rate, bits)
                self.log(f"主机需要 {rate // 1000}k/{bits}bit；自动切换已关闭")
            return
        now = time.time()
        if self.usb_rate == rate and self.usb_bits == bits:
            self.last_usbreq = (rate, bits)
            self.last_usbreq_at = now
            self.host_apply_target = (rate, bits)
            self.host_apply_attempts = 0
            self.host_apply_warned = False
            return
        if not IS_LINUX:
            if self.last_usbreq == (rate, bits) and now - self.last_usbreq_at < 10.0:
                return
            self.last_usbreq = (rate, bits)
            self.last_usbreq_at = now
            fmt = "16" if bits == 16 else "24"
            self.log(f"Windows：请在 声音设置 → USBPods S31 → 高级 "
                     f"设为 {rate // 1000}k/{fmt}bit")
            return
        if self.host_apply_target != (rate, bits):
            self.host_apply_target = (rate, bits)
            self.host_apply_attempts = 0
            self.host_apply_warned = False
        if self.host_apply_attempts >= 3:
            if not self.host_apply_warned:
                self.host_apply_warned = True
                self.log(f"主机未采用 {rate // 1000}k/{bits}bit，停止自动 Pause/Start；"
                         f"可手动切换主机格式")
            return
        if self.last_usbreq == (rate, bits) and now - self.last_usbreq_at < 10.0:
            return
        self.last_usbreq = (rate, bits)
        self.last_usbreq_at = now
        self.host_apply_attempts += 1
        threading.Thread(target=self._apply_host_rate, args=(rate, bits),
                         name="web-host-format", daemon=True).start()

    def _apply_host_rate(self, rate: int, bits: int) -> None:
        if not self._host_apply_lock.acquire(blocking=False):
            return
        try:
            if not IS_LINUX:
                return
            node = self._usbpods_node_id(force=True)
            if node is None:
                self.log("未找到 USBPods PipeWire 节点，无法自动切主机格式")
                return
            fmt = "S16LE" if bits == 16 else "S24LE"
            self.log(f"耳机需要 USB {rate // 1000}k/{bits}bit，请求电脑重采样")
            payload = ('{ "params": [ "audio.format", "%s", "audio.rate", %d ] }'
                       % (fmt, rate))
            try:
                if shutil.which("pw-cli"):
                    subprocess.run(["pw-cli", "set-param", str(node), "Props", payload],
                                   timeout=2, check=False,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    # 只改 Props 时已打开的流可能停在旧 alt；Pause→Start 强制重协商。
                    subprocess.run(["pw-cli", "send-command", str(node), "1", "{}"],
                                   timeout=2, check=False,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    time.sleep(0.1)
                    subprocess.run(["pw-cli", "send-command", str(node), "2", "{}"],
                                   timeout=2, check=False,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    self.log(f"PipeWire 节点 {node} 已请求 {fmt}/{rate // 1000}k")
                if shutil.which("pw-metadata"):
                    allowed = "[ " + " ".join(str(r) for r in HOST_RATES) + " ]"
                    subprocess.run(["pw-metadata", "-n", "settings", "0",
                                    "clock.allowed-rates", allowed],
                                   timeout=2, check=False,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    subprocess.run(["pw-metadata", "-n", "settings", "0",
                                    "clock.force-rate", str(rate)],
                                   timeout=2, check=False,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    self.log(f"PipeWire 已切到 {rate // 1000}k")
            except (OSError, subprocess.SubprocessError) as exc:
                self.log(f"PipeWire 设置失败：{exc}")
        finally:
            self._host_apply_lock.release()

    def _poll_host_volume(self) -> None:
        if not IS_LINUX or self.demo:
            return
        now = time.time()
        if now < self.vol_sync_until or now < self.host_vol_poll_at:
            return
        self.host_vol_poll_at = now + 1.0
        if not self.connected or not shutil.which("wpctl"):
            return
        node = self._usbpods_node_id()
        if node is None:
            return
        try:
            out = subprocess.run(["wpctl", "get-volume", str(node)],
                                 capture_output=True, text=True, timeout=2).stdout
            match = re.search(r"Volume:\s*([0-9.]+)", out)
            if not match:
                return
            pct = int(round(float(match.group(1)) * 100.0))
        except (OSError, subprocess.SubprocessError, ValueError):
            return
        pct = max(0, min(100, pct))
        if pct != self.volume:
            with self.lock:
                self.volume = pct
            self._send(f"volpct {pct}")
            self.vol_sync_until = now + 0.8

    def _sync_host_volume(self, volume: int, force: bool = False) -> None:
        if not IS_LINUX or self.demo:
            return
        now = time.time()
        if not force and now < self.vol_sync_until:
            return
        if not shutil.which("wpctl"):
            return
        node = self._usbpods_node_id()
        if node is None:
            return
        level = max(0.0, min(1.0, volume / 100.0))
        try:
            subprocess.run(["wpctl", "set-volume", str(node), f"{level:.4f}"],
                           timeout=2, check=False,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            self.vol_sync_until = now + 0.5
        except (OSError, subprocess.SubprocessError):
            pass

    # ------------------------------------------------------------------
    # 轮询
    # ------------------------------------------------------------------
    def _loop(self) -> None:
        last_status = last_slots = last_metrics = last_stats = 0.0
        last_rates = last_trace = 0.0
        while not self.stop_event.is_set():
            q = self.q
            try:
                line = q.get(timeout=0.1)
            except queue.Empty:
                line = ""
            # 一次把积压行全部处理完；tasks 等诊断一次会输出几十行。
            while True:
                if q is not self.q:
                    break
                if line is None:
                    self._serial_disconnected(q)
                elif line:
                    self._handle_line(line)
                try:
                    line = q.get_nowait()
                except queue.Empty:
                    break

            now = time.time()
            if (self.link_state != "offline" and self.sp is not None and
                    now - self.last_rx > 10.0):
                self._serial_disconnected(self.q)
            if self.link_state == "offline" and now - self.last_retry > 2.0:
                self.last_retry = now
                self._open_serial()

            self._poll_host_volume()
            if self.sp is not None and self.link_state != "offline":
                if now - last_metrics > 2.0:
                    self._send("metrics")
                    last_metrics = now
                if now - last_stats > 2.0:
                    self._send("stats")
                    last_stats = now
                if self.rates_poll and now - last_rates > 4.0:
                    self._send("rates")
                    last_rates = now
                if self.trace_poll and now - last_trace > 2.0:
                    self._send("trace 64")
                    last_trace = now
                if now - last_status > 5.0:
                    self._send("status")
                    last_status = now
                if now - last_slots > 15.0:
                    self._send("slots")
                    self._send("store")
                    last_slots = now

    # ------------------------------------------------------------------
    # 状态快照
    # ------------------------------------------------------------------
    def snapshot(self) -> dict:
        with self.lock:
            slots = []
            for n in range(1, SLOT_COUNT + 1):
                s = self.slots[n]
                caps = [c for c in CODEC_ORDER if c in s["caps"]]
                slots.append({
                    "n": n, "used": s["used"], "cur": s["cur"],
                    "mac": s["mac"], "name": s["name"], "caps": caps,
                })
            effective_slot = self.selected_slot or self.cur_slot or 1
            cfg = None
            if self.slot_cfg_slot == effective_slot:
                cfg = dict(self.slot_cfg)
            platform = {
                "os": platform_name(),
                "backend": backend_name(),
                "host_control": IS_LINUX,
                "host_volume": IS_LINUX,
                "demo": self.demo,
            }
            return {
                "ok": True,
                "version": VERSION,
                "demo": self.demo,
                "platform": platform,
                "port": self.port,
                "serial": {
                    "state": self.link_state,
                    "label": STATE_LABELS.get(self.link_state, self.link_state),
                    "last_rx": round(time.time() - self.last_rx, 1),
                    "error": (self.sp.error if self.sp is not None
                              else getattr(self, "_last_open_error", None)),
                },
                "auto_host": self.auto_host,
                "bt_mode": self.bt_mode,
                "tx_mode": self.tx_mode,
                "selected_slot": effective_slot,
                "link": {
                    "connected": self.connected,
                    "slot": self.cur_slot,
                    "mac": self.mac,
                    "codec": self.codec,
                    "volume": self.volume,
                    "stream": self.stream,
                    "playing": self.playing,
                },
                "slots": slots,
                "scan": {
                    "active": self.scan_active,
                    "devices": [dict(d) for d in self.scan],
                },
                "cfg": cfg,
                "cfg_slot": self.slot_cfg_slot,
                "metrics": {
                    "cpu0": self.cpu0, "cpu1": self.cpu1, "temp_c": self.temp_c,
                    "usb_rate": self.usb_rate, "usb_bits": self.usb_bits,
                    "usb_ch": self.usb_ch, "codec_rate": self.codec_rate,
                    "codec_bits": self.codec_bits, "kbps": self.kbps,
                    "sbc_bp": self.sbc_bp, "req_rate": self.req_rate,
                    "req_bits": self.req_bits, "rx_bytes": self.rx_bytes,
                    "rx_pkts": self.rx_pkts, "slot_ready": self.slot_ready,
                },
                "mem": dict(self.mem),
                "mem2": dict(self.mem2),
                "iram": dict(self.iram),
                "psram": dict(self.psram),
                "nvs": dict(self.nvs),
                "stats": dict(self.stats),
                "rates": dict(self.rates),
                "trace": [dict(e) for e in self.trace],
                "trace_total": self.trace_total,
                "trace_at": self.trace_at,
                "logs": list(self.logs)[-250:],
                "diag": {"text": self.diag_text, "at": self.diag_at},
            }

    # ------------------------------------------------------------------
    # 动作
    # ------------------------------------------------------------------
    def action(self, body: dict) -> tuple[bool, str]:
        if self.demo:
            return self._demo_action(str(body.get("action", "")), body)
        return self._action_core(body)

    def _action_core(self, body: dict) -> tuple[bool, str]:
        act = str(body.get("action", ""))
        if (not self.demo and self.sp is None and
                act not in ("select_port", "set_auto_host", "clear_logs")):
            return False, "串口未连接 / Serial port is offline"
        try:
            if act == "select_port":
                return self.select_port(str(body.get("port", "")))
            if act == "refresh":
                for cmd in ("slots", "status", "metrics", "store", "stats",
                            "txpower", "btmode", "codec", "rates", "trace 64"):
                    self._send(cmd)
                return True, "已刷新 / Refreshed"
            if act == "select_slot":
                slot = self._slot(body)
                with self.lock:
                    self.selected_slot = slot
                    self.slot_manual = True
                self._send(f"slotcfg {slot}")
                return True, f"已选择槽位 {slot}"
            if act == "scan":
                with self.lock:
                    self.scan.clear()
                    self.scan_active = True
                    self.scan_ts = time.time()
                self._send("scan")
                return True, "开始扫描"
            if act == "pair":
                slot = self._slot(body)
                mac = str(body.get("mac", "")).strip().upper()
                if not MAC_RE.match(mac):
                    return False, "MAC 地址格式错误"
                self._send(f"pair {slot} {mac}")
                return True, f"配对 {mac} → 槽位 {slot}"
            if act == "connect":
                slot = self._slot(body)
                if not self.slots[slot]["used"]:
                    return False, f"槽位 {slot} 为空"
                with self.lock:
                    self.selected_slot = slot
                    self.slot_manual = True
                self._send(f"connect {slot}")
                return True, f"正在连接槽位 {slot}"
            if act == "disconnect":
                self._send("disconnect")
                return True, "断开当前耳机"
            if act == "forget":
                slot = self._slot(body)
                self._send(f"forget {slot}")
                with self.lock:
                    self.slots[slot].update({
                        "used": False, "cur": False, "mac": "--",
                        "name": "", "caps": set()})
                    if self.slot_cfg_slot == slot:
                        self.slot_cfg_slot = 0
                return True, f"已忘记槽位 {slot}"
            if act == "rename":
                slot = self._slot(body)
                name = self._clean_name(body.get("name"))
                if not name:
                    return False, "名称不能为空"
                self._send(f"rename {slot} {name}")
                return True, f"槽位 {slot} 改名为 {name}"
            if act == "slotcfg":
                return self._action_slotcfg(body)
            if act == "quality_preset":
                return self._action_quality_preset(body)
            if act == "trace_mark":
                self._send("mark")
                return True, "已添加事件标记 / Event marked"
            if act == "trace_clear":
                self._send("trace clear")
                with self.lock:
                    self.trace.clear()
                    self.trace_total = 0
                    self.trace_at = 0.0
                    self._trace_batch = []
                    self._trace_wait_begin = True
                return True, "事件记录已清空 / Trace cleared"
            if act == "volume":
                pct = max(0, min(100, _as_int(body.get("pct"), self.volume)))
                with self.lock:
                    self.volume = pct
                self._send(f"volpct {pct}")
                self._sync_host_volume(pct, force=True)
                return True, f"音量 {pct}%"
            if act == "volume_step":
                step = 5 if _as_int(body.get("step"), 0) >= 0 else -5
                pct = max(0, min(100, self.volume + step))
                with self.lock:
                    self.volume = pct
                self._send(f"volpct {pct}")
                self._sync_host_volume(pct, force=True)
                return True, f"音量 {pct}%"
            if act == "host_format":
                rate = _as_int(body.get("rate"), 0)
                bits = _as_int(body.get("bits"), 0)
                if rate not in HOST_RATES or bits not in (16, 24):
                    return False, "不支持的主机格式"
                if not IS_LINUX:
                    return False, "Windows 请到系统声音设置里手动选择格式"
                threading.Thread(target=self._apply_host_rate, args=(rate, bits),
                                 name="web-host-format-manual", daemon=True).start()
                return True, f"请求主机 {rate // 1000}k/{bits}bit"
            if act == "set_auto_host":
                with self.lock:
                    self.auto_host = bool(body.get("value", True))
                return True, ("自动主机格式已开启" if self.auto_host
                              else "自动主机格式已关闭")
            if act == "diagnostics":
                kind = str(body.get("kind", ""))
                allowed = {
                    "tasks", "stats", "store", "btinfo", "rssi", "codec",
                    "slots", "metrics", "status", "list",
                }
                if kind not in allowed:
                    return False, "未知诊断命令"
                with self.lock:
                    self.diag_text = ""
                    self.diag_at = time.time()
                    self.diag_collect_until = time.time() + 2.0
                self._send(kind)
                return True, f"已请求 {kind}"
            if act == "clear_logs":
                with self.lock:
                    self.logs.clear()
                return True, "日志已清空"
            return False, f"未知动作：{act}"
        except (ValueError, KeyError, TypeError) as exc:
            return False, f"参数错误：{exc}"

    def _slot(self, body: dict) -> int:
        slot = _as_int(body.get("slot"), self.selected_slot)
        if slot < 1 or slot > SLOT_COUNT:
            raise ValueError("槽位必须在 1–4")
        return slot

    @staticmethod
    def _clean_name(value) -> str:
        text = "".join(ch for ch in str(value or "").strip() if ch.isprintable())
        # 固件 PAIR_SLOT_NAME_LEN=32（31 字节 + NUL）；按 UTF-8 字节截断，
        # 不能把一个中文码点切断，否则槽位名变成非法 UTF-8。
        out: list[str] = []
        used = 0
        for ch in text:
            size = len(ch.encode("utf-8"))
            if used + size > 31:
                break
            out.append(ch)
            used += size
        return "".join(out)

    def _action_quality_preset(self, body: dict) -> tuple[bool, str]:
        """Apply the simple-view Auto / High / Stable preset to one slot.

        This deliberately uses the same slotcfg commands as the detailed view,
        so no second configuration path is introduced.
        """
        slot = self._slot(body)
        mode = str(body.get("mode", "auto")).lower()
        if mode not in ("auto", "high", "stable"):
            return False, "未知音质模式 / Unknown quality mode"
        with self.lock:
            caps = set(self.slots[slot].get("caps") or ())
            current = (
                self.codec if slot == self.cur_slot else
                ("LHDC" if "LHDC" in caps else
                 "LDAC" if "LDAC" in caps else "")
            )
        if mode == "auto":
            fields = ("lhdc", "lhdc_hz", "lhdc_bits", "lhdc_pkt",
                      "ldac", "ldac_hz", "ldac_bits", "ldac_pkt", "tx")
            commands = [f"slotcfg {slot} {field} auto" for field in fields]
            label = "自动 / Auto"
        else:
            want = current if current in ("LHDC", "LDAC") else (
                "LHDC" if "LHDC" in caps else
                ("LDAC" if "LDAC" in caps else ""))
            if want == "LHDC":
                rate, hz, bits = (1000, 96000, 24) if mode == "high" else (500, 48000, 16)
                commands = [
                    f"slotcfg {slot} lhdc {rate}",
                    f"slotcfg {slot} lhdc_hz {hz}",
                    f"slotcfg {slot} lhdc_bits {bits}",
                ]
            elif want == "LDAC":
                rate, hz, bits = (990, 96000, 24) if mode == "high" else (660, 48000, 16)
                commands = [
                    f"slotcfg {slot} ldac {rate}",
                    f"slotcfg {slot} ldac_hz {hz}",
                    f"slotcfg {slot} ldac_bits {bits}",
                ]
            else:
                return False, "当前耳机不支持 LHDC/LDAC / No LHDC or LDAC capability"
            label = "高音质 / High quality" if mode == "high" else "稳定 / Stable"
        for command in commands:
            self._send(command)
        timer = threading.Timer(0.5, lambda: self._send(f"slotcfg {slot}"))
        timer.daemon = True
        timer.start()
        return True, f"槽位 {slot} → {label}"

    def _action_slotcfg(self, body: dict) -> tuple[bool, str]:
        slot = self._slot(body)
        field = str(body.get("field", ""))
        value = body.get("value")
        commands: list[str] = []
        if field == "codec":
            name = str(body.get("codec", "")).lower()
            state = str(value).lower() if value is not None else ""
            if name not in ("ldac", "lhdc", "aac", "aac-eld"):
                return False, "未知编码"
            if state not in ("on", "off"):
                return False, "编码状态必须是 on/off"
            commands.append(f"slotcfg {slot} codec {name} {state}")
        elif field == "ldac":
            if value not in LDAC_MODES:
                return False, "LDAC 码率无效"
            commands.append(f"slotcfg {slot} ldac {value}")
        elif field == "ldac_hz":
            if value not in LDAC_HZ_MODES:
                return False, "LDAC 采样率无效"
            commands.append(f"slotcfg {slot} ldac_hz {value}")
        elif field == "ldac_bits":
            if value not in LDAC_BITS_MODES:
                return False, "LDAC 位深无效"
            commands.append(f"slotcfg {slot} ldac_bits {value}")
        elif field == "ldac_pkt":
            if value not in PKT_MODES:
                return False, "LDAC 包型无效"
            commands.append(f"slotcfg {slot} ldac_pkt {value}")
        elif field == "lhdc":
            if value not in LHDC_MODES:
                return False, "LHDC 码率无效"
            commands.append(f"slotcfg {slot} lhdc {value}")
        elif field == "lhdc_hz":
            if value not in LHDC_HZ_MODES:
                return False, "LHDC 采样率无效"
            commands.append(f"slotcfg {slot} lhdc_hz {value}")
        elif field == "lhdc_bits":
            if value not in LHDC_BITS_MODES:
                return False, "LHDC 位深无效"
            commands.append(f"slotcfg {slot} lhdc_bits {value}")
        elif field == "lhdc_pkt":
            if value not in PKT_MODES:
                return False, "LHDC 包型无效"
            commands.append(f"slotcfg {slot} lhdc_pkt {value}")
        elif field == "tx":
            if value not in TX_MODES and value != "auto":
                dbm = _as_int(value, 999)
                if dbm < -18 or dbm > 18:
                    return False, "TX 功率无效"
                value = dbm
            commands.append(f"slotcfg {slot} tx {value}")
        else:
            return False, "未知配置项"
        for cmd in commands:
            self._send(cmd)
        # 0.4 秒后刷新配置，避免连续点击时读到旧值。
        timer = threading.Timer(0.4, lambda: self._send(f"slotcfg {slot}"))
        timer.daemon = True
        timer.start()
        label = {"codec": "编码开关", "ldac": "LDAC 码率",
                 "ldac_hz": "LDAC 采样率", "ldac_bits": "LDAC 位深",
                 "ldac_pkt": "LDAC 包型",
                 "lhdc": "LHDC 码率", "lhdc_hz": "LHDC 采样率",
                 "lhdc_bits": "LHDC 位深", "lhdc_pkt": "LHDC 包型",
                 "tx": "TX 功率"}.get(field, field)
        return True, f"槽位 {slot} {label} → {value}"

    # ------------------------------------------------------------------
    # Demo 模拟器
    # ------------------------------------------------------------------
    def _demo_init(self) -> None:
        now = time.time()
        with self.lock:
            for n in (1, 2, 3):
                self.slots[n] = {
                    "used": True, "cur": n == 3,
                    "mac": self._demo_slot_macs[n],
                    "name": self._demo_names[n],
                    "caps": set(self._demo_caps[n]),
                }
            self.selected_slot = 3
            self.cur_slot = 3
            self.connected = True
            self.link_state = "connected"
            self.mac = self._demo_slot_macs[3]
            self.codec = "LHDC"
            self.volume = 60
            self.stream = 1
            self.playing = 1
            self.slot_cfg = {
                "codec_dis": 8, "codecs": "LHDC,AAC-ELD,AAC,SBC",
                "ldac": "auto", "ldac_hz": "auto", "ldac_bits": "auto",
                "ldac_pkt": "auto",
                "lhdc": 1000, "lhdc_hz": 96000, "lhdc_bits": 24,
                "lhdc_pkt": "auto", "tx": 18,
            }
            self.slot_cfg_slot = 3
            self.usb_rate = 96000
            self.usb_bits = 24
            self.usb_ch = 2
            self.codec_rate = 96000
            self.codec_bits = 24
            self.kbps = 1000
            self.req_rate = 96000
            self.req_bits = 24
            self.slot_ready = 2
            self.mem = {"int_used": 243848, "int_total": 298151,
                        "int_largest": 31744, "ps_used": 41464,
                        "ps_total": 16777216}
            self.mem2 = {
                "sram_phys": 524288, "sram_app": 503744,
                "sram_static": 186800, "sram_heap_used": 113000,
                "sram_heap_total": 206000, "sram_free": 88000,
                "sram_largest": 38000, "sram_min": 31000,
            }
            self.iram = {"used": 115584, "total": 524288,
                         "text": 114782, "data": 0}
            self.psram = {"used": 1363148, "total": 33554432,
                          "free": 32191284, "largest": 31457280,
                          "phys": 33554432}
            self.rates = {"ms": 1000, "rx_bytes": 46000, "rx_pkts": 1000,
                          "tx_pkts": 200, "push_drops": 0, "send_fails": 0,
                          "slot_ready": 2, "enc_avg_us": 3400,
                          "enc_max_us": 4300, "enc_over4_5": 12,
                          "enc_over5": 0, "pktq": 3}
            self.trace = [
                {"seq": 1, "t": 18004, "ev": "USB_ALT", "a": 1, "b": 24, "c": 96000},
                {"seq": 2, "t": 18005, "ev": "AVDTP_START_OK", "a": 5, "b": 0, "c": 0},
                {"seq": 3, "t": 18006, "ev": "PUMP_START", "a": 0, "b": 96000, "c": 0},
                {"seq": 4, "t": 18401, "ev": "ENC_OVER_BUDGET", "a": 24, "b": 4632, "c": 626},
                {"seq": 5, "t": 19006, "ev": "HEARTBEAT", "a": 2, "b": 200, "c": 0},
            ]
            self.trace_total = len(self.trace)
            self.trace_at = now
            self.nvs = {"used": 72, "free": 548, "total": 620}
            self.stats = {"tx_pkts": 14922, "push_drops": 3014080,
                          "send_fails": 0}
            self.last_rx = now
        self.log("Demo 模式：未连接真实设备，数据为模拟值")

    def _demo_loop(self) -> None:
        tick = 0
        while not self.stop_event.is_set():
            time.sleep(1.0)
            tick += 1
            with self.lock:
                base = 32
                self.cpu0 = base + (tick % 5) - 2
                self.cpu1 = 27 + (tick % 3) - 1
                self.temp_c = 42 + (tick % 4)
                if self.connected and self.stream:
                    self.stats["tx_pkts"] += 200
                if tick % 2 == 0:
                    self.trace.append({
                        "seq": (self.trace[-1]["seq"] + 1) if self.trace else 1,
                        "t": (self.trace[-1]["t"] + 1000) if self.trace else tick * 1000,
                        "ev": "HEARTBEAT",
                        "a": self.slot_ready or 2,
                        "b": self.stats["tx_pkts"],
                        "c": self.stats["push_drops"],
                    })
                    self.trace = self.trace[-256:]
                    self.trace_total += 1
                    self.trace_at = time.time()
                if tick % 30 == 0:
                    self.log(f"Demo 心跳：槽位 {self.cur_slot} "
                             f"{self.codec} {self.codec_rate // 1000}k")

    def _demo_command(self, cmd: str) -> None:
        """动作层仍然发真实控制台命令；Demo 用同一套命令更新模拟状态。"""
        parts = cmd.split()
        if not parts:
            return
        head = parts[0]
        with self.lock:
            if head == "slotcfg":
                self._demo_slotcfg(parts)
            elif head == "scan":
                self.scan_active = True
                self.scan.clear()
                self.scan_ts = time.time()
                self.log("扫描中…（Demo）")
                timer = threading.Timer(1.2, self._demo_finish_scan)
                timer.daemon = True
                timer.start()
            elif head == "connect":
                slot = _as_int(parts[1] if len(parts) > 1 else 0, 0)
                if slot in self.slots and self.slots[slot]["used"]:
                    self.cur_slot = slot
                    self.selected_slot = slot
                    self.connected = True
                    self.link_state = "connected"
                    self.mac = self.slots[slot]["mac"]
                    caps = self.slots[slot]["caps"]
                    self.codec = ("LHDC" if "LHDC" in caps else
                                  "LDAC" if "LDAC" in caps else
                                  "AAC-ELD" if "AAC-ELD" in caps else "SBC")
                    for n, slot_info in self.slots.items():
                        slot_info["cur"] = n == slot
                    self.stream = 1
                    self.playing = 1
                    self.log(f"Demo：已连接槽位 {slot} {self.codec}")
            elif head == "disconnect":
                self.connected = False
                self.link_state = "idle"
                self.stream = 0
                self.playing = 0
                self.log("Demo：已断开")
            elif head == "pair":
                slot = _as_int(parts[1] if len(parts) > 1 else 0, 0)
                mac = parts[2] if len(parts) > 2 else "00:00:00:00:00:00"
                if slot in self.slots:
                    self.slots[slot].update({
                        "used": True, "mac": mac.upper(),
                        "name": self.slots[slot]["name"] or f"Demo 设备 {slot}",
                        "caps": {"LHDC", "AAC", "SBC"},
                    })
                    self.log(f"Demo：槽位 {slot} 配对 {mac.upper()}")
                self.scan_active = False
            elif head == "forget":
                slot = _as_int(parts[1] if len(parts) > 1 else 0, 0)
                if slot in self.slots:
                    self.slots[slot].update({
                        "used": False, "cur": False, "mac": "--",
                        "name": "", "caps": set()})
                    self.log(f"Demo：已忘记槽位 {slot}")
            elif head == "rename":
                slot = _as_int(parts[1] if len(parts) > 1 else 0, 0)
                if slot in self.slots:
                    self.slots[slot]["name"] = " ".join(parts[2:])[:40]
            elif head == "volpct":
                self.volume = max(0, min(100, _as_int(
                    parts[1] if len(parts) > 1 else self.volume, self.volume)))
            elif head == "mark":
                seq = (self.trace[-1]["seq"] + 1) if self.trace else 1
                t = (self.trace[-1]["t"] + 1) if self.trace else 0
                self.trace.append({"seq": seq, "t": t, "ev": "MARK",
                                   "a": 0, "b": 0, "c": 0})
                self.trace = self.trace[-256:]
                self.trace_total += 1
                self.trace_at = time.time()
            elif head == "trace" and len(parts) > 1 and parts[1] == "clear":
                self.trace.clear()
                self.trace_total = 0
                self.trace_at = time.time()
            elif head == "tasks":
                self.diag_text = (
                    "TASK name             core prio cpu% stack\n"
                    "TASK lhdc_enc            0    8   63  5820\n"
                    "TASK btstack             1    5   25  2048\n"
                    "TASK usb                 0    4    6  3120\n")
                self.diag_at = time.time()
            elif head in ("btinfo", "rssi", "store", "stats", "status",
                          "slots", "metrics", "codec", "list"):
                if head == "btinfo":
                    self.diag_text = "btinfo: acl_max=1021 usable_types=0xcc18\n"
                    self.diag_at = time.time()

    def _demo_slotcfg(self, parts: list[str]) -> None:
        if len(parts) < 2:
            return
        slot = _as_int(parts[1], 0)
        if slot < 1 or slot > SLOT_COUNT:
            return
        if len(parts) == 2:
            self.selected_slot = slot
            self.slot_cfg_slot = slot
            return
        field = parts[2]
        value = parts[3] if len(parts) > 3 else ""
        if field == "codec":
            name = value
            state = parts[4] if len(parts) > 4 else "on"
            bit = CODEC_BITS.get({"ldac": "LDAC", "lhdc": "LHDC",
                                  "aac": "AAC", "aac-eld": "AAC-ELD"}
                                 .get(name, "SBC"))
            if bit:
                if state == "on":
                    self.slot_cfg["codec_dis"] &= ~(1 << bit)
                else:
                    self.slot_cfg["codec_dis"] |= (1 << bit)
        elif field in ("ldac", "lhdc", "tx"):
            self.slot_cfg[field] = _as_int(value, value)
        elif field in ("ldac_hz", "ldac_bits", "lhdc_hz", "lhdc_bits"):
            self.slot_cfg[field] = _as_int(value, value)
        elif field in ("ldac_pkt", "lhdc_pkt"):
            self.slot_cfg[field] = value if value in PKT_MODES else "auto"
        if slot == self.cur_slot:
            if field == "lhdc":
                self.kbps = _as_int(value, self.kbps)
            elif field == "ldac":
                self.kbps = _as_int(value, self.kbps)
            elif field == "lhdc_hz" and value != "auto":
                self.codec_rate = _as_int(value, self.codec_rate)
            elif field == "lhdc_bits" and value != "auto":
                self.codec_bits = _as_int(value, self.codec_bits)

    def _demo_finish_scan(self) -> None:
        with self.lock:
            self.scan_active = False
            self.scan = [
                {"mac": "AA:BB:CC:00:11:22", "name": "Demo Buds Pro",
                 "major": 7},
                {"mac": "11:22:33:44:55:66", "name": "Demo Headphone",
                 "major": 6},
            ]
        self.log("扫描完成：2 个设备（Demo）")

    def _demo_action(self, act: str, body: dict) -> tuple[bool, str]:
        """Demo 下动作层复用真实命令字符串；这里只补 demo 特有的行为。"""
        if act == "host_format":
            rate = _as_int(body.get("rate"), 0)
            bits = _as_int(body.get("bits"), 0)
            if rate not in HOST_RATES or bits not in (16, 24):
                return False, "不支持的主机格式"
            with self.lock:
                self.req_rate = rate
                self.req_bits = bits
                self.usb_rate = rate
                self.usb_bits = bits
            self.log(f"Demo：主机格式 → {rate // 1000}k/{bits}bit")
            return True, f"请求主机 {rate // 1000}k/{bits}bit"
        # 其余动作走真实校验逻辑；_send 在 demo 下交给 _demo_command。
        return self._action_core(body)


# ==========================================================================
# HTTP 服务
# ==========================================================================

class WebHandler(BaseHTTPRequestHandler):
    server_version = f"USBPodsWebUI/{VERSION}"
    protocol_version = "HTTP/1.1"

    @property
    def app(self) -> App:
        return self.server.app  # type: ignore[attr-defined]

    def log_message(self, fmt, *args):  # noqa: A003
        pass

    def _json(self, code: int, obj: dict) -> None:
        data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def _text(self, code: int, text: str, content_type: str) -> None:
        data = text.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self) -> None:  # noqa: N802
        path = urlparse(self.path).path
        if path in ("/", "/index.html"):
            html = self.server.index_html  # type: ignore[attr-defined]
            self._text(200, html, "text/html; charset=utf-8")
        elif path == "/api/state":
            self._json(200, self.app.snapshot())
        elif path == "/api/ports":
            self._json(200, {
                "ok": True,
                "ports": list_port_info(),
                "selected": self.app.port,
                "serial_error": getattr(self.app, "_last_open_error", None),
            })
        elif path == "/api/ping":
            self._json(200, {"ok": True, "version": VERSION})
        elif path == "/favicon.ico":
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()
        else:
            self._json(404, {"ok": False, "error": "not found"})

    def do_POST(self) -> None:  # noqa: N802
        path = urlparse(self.path).path
        if path != "/api/action":
            self._json(404, {"ok": False, "error": "not found"})
            return
        token = self.headers.get("X-USBPods-Token", "")
        try:
            token_ok = secrets.compare_digest(token, self.app.token)
        except TypeError:
            token_ok = False
        length = _as_int(self.headers.get("Content-Length"), 0)
        if not token_ok:
            # 不消费请求体时关闭连接，避免 keep-alive 把残留字节当成
            # 下一个请求解析。
            self.close_connection = True
            self._json(403, {"ok": False, "error": "令牌无效"})
            return
        if length <= 0 or length > 65536:
            self.close_connection = True
            self._json(400, {"ok": False, "error": "请求体无效"})
            return
        try:
            body = json.loads(self.rfile.read(length).decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            self._json(400, {"ok": False, "error": "JSON 解析失败"})
            return
        if not isinstance(body, dict):
            self._json(400, {"ok": False, "error": "请求体必须是对象"})
            return
        ok, message = self.app.action(body)
        self._json(200 if ok else 400, {"ok": ok, "message": message})


# ==========================================================================
# 入口
# ==========================================================================

def load_index_html() -> str:
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "index.html")
    with open(path, encoding="utf-8") as f:
        return f.read()


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="USBPods S31 WebUI（Python 标准库，跨平台）")
    parser.add_argument("--port", help="串口设备（默认自动发现 cafe:7015）")
    parser.add_argument("--http-port", type=int, default=8765,
                        help="HTTP 端口（默认 8765）")
    parser.add_argument("--listen", default="127.0.0.1",
                        help="监听地址（默认仅本机 127.0.0.1）")
    parser.add_argument("--no-browser", action="store_true",
                        help="启动后不自动打开浏览器")
    parser.add_argument("--demo", action="store_true",
                        help="演示模式：不连接设备，使用模拟数据")
    parser.add_argument("--list", action="store_true", help="列出串口后退出")
    args = parser.parse_args(argv)

    if args.list:
        ports = list_ports()
        if not ports:
            print("没有找到串口（USBPods S31）")
            return 1
        for device, ids, desc in ports:
            print(f"{ids}  {device}  {desc}")
        return 0

    if not IS_LINUX and not IS_WINDOWS:
        print("仅支持 Linux / Windows", file=sys.stderr)
        return 1

    app = App(args.port, demo=args.demo)
    if args.listen not in ("127.0.0.1", "localhost", "::1"):
        print("警告：--listen 非本机地址时页面/只读 API 无访问控制，"
              "任何能访问该端口的客户端都可获取令牌并操作设备；仅用于可信局域网。",
              file=sys.stderr)
    html = load_index_html().replace("{{TOKEN}}", app.token)
    html = html.replace("{{VERSION}}", VERSION)

    try:
        httpd = ThreadingHTTPServer((args.listen, args.http_port), WebHandler)
    except OSError as exc:
        print(f"HTTP 端口 {args.http_port} 无法监听：{exc}", file=sys.stderr)
        return 1
    httpd.daemon_threads = True
    httpd.app = app  # type: ignore[attr-defined]
    httpd.index_html = html  # type: ignore[attr-defined]

    app.start()
    url = f"http://{args.listen}:{args.http_port}/"
    print(f"USBPods S31 WebUI {VERSION}")
    print(f"  串口: {app.port or '未找到（自动重试）'}")
    print(f"  界面: {url}")
    print("  Ctrl+C 退出")
    if not args.no_browser:
        threading.Timer(0.6, lambda: webbrowser.open(url)).start()

    try:
        httpd.serve_forever(poll_interval=0.3)
    except KeyboardInterrupt:
        pass
    finally:
        app.stop()
        httpd.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
