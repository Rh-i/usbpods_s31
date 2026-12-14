#!/usr/bin/env python3
"""USBPods S31 终端界面（Linux 标准库；Windows 需要 pyserial + windows-curses）。

设计目标：一个主界面完成播放相关的全部操作，不再堆一排功能键。

  左栏  4 个配对槽位：名称、MAC、该耳机上次协商到的编码
  右栏  默认是“编码 / TX 功率”；按 Enter 选槽位后自动切到扫描结果
  顶部  当前连接、USB/编码码率、CPU、RAM/PSRAM/NVS 用量百分比
  底部  3 行日志 + 一行快捷键

用法：
  python3 user/tools/usbpods_tui/usbpods_tui.py
  python3 user/tools/usbpods_tui/usbpods_tui.py --port /dev/serial/by-id/usb-USBPods_USBPods_S31_*-if02
  python3 user/tools/usbpods_tui/usbpods_tui.py --list
"""

from __future__ import annotations

from tui_serial import SerialPort, discover_port, list_ports
from tui_text import char_width, fit, fmt_bytes, pct

import argparse
import json
import locale
import os
import queue
import re
import shutil
import subprocess
import sys
import threading
import time

try:
    import curses
except ImportError:  # Windows: pip install windows-curses
    curses = None

IS_LINUX = sys.platform.startswith("linux")
IS_WINDOWS = sys.platform.startswith("win")

USB_VID = "cafe"
USB_PID = "7015"
SLOT_COUNT = 4
LOG_LINES = 3

STATE_LABELS = {
    "idle": "空闲",
    "connecting": "连接中",
    "connected": "已连接",
    "disconnecting": "断开中",
    "offline": "串口离线",
}

def _khz(rate: int) -> str:
    rate = int(rate)
    if rate <= 0:
        return "--"
    return f"{rate / 1000:.1f}k".replace(".0k", "k")


CODEC_ORDER = ("LDAC", "LHDC", "AAC-ELD", "AAC", "SBC")
LDAC_MODES = ("auto", 330, 660, 990)
LHDC_MODES = ("auto", 256, 400, 500, 900, 1000)
LDAC_HZ_MODES = ("auto", 44100, 48000, 88200, 96000)
LDAC_BITS_MODES = ("auto", 16, 24)
LHDC_HZ_MODES = ("auto", 44100, 48000, 96000)
LHDC_BITS_MODES = ("auto", 16, 24)
TX_MODES = ("auto", 4, 8, 12, 14, 18)
HOST_RATES = (44100, 48000, 88200, 96000)


# --------------------------------------------------------------------------
# 串口发现
# --------------------------------------------------------------------------

class App:
    def __init__(self, port: str):
        self.port = port
        self.q: "queue.Queue[str|None]" = queue.Queue()
        self.sp = SerialPort(port, self.q)
        self.running = True
        self.logs: list[str] = []
        self.slots: dict[int, dict] = {
            n: {"used": False, "cur": False, "mac": "--", "name": "", "caps": set()}
            for n in range(1, SLOT_COUNT + 1)
        }
        self.scan: list[dict] = []
        self.scan_active = False
        self.scan_ts = 0.0
        self.focus = "slots"          # slots | settings | scan
        self.slot_sel = 1
        self.scan_sel = 0
        self.settings_sel = 0         # 0..4 codec, 5 TX, 6/7 LDAC, 8/9 LHDC format
        self.pair_target = 0
        self.pending_confirm: str | None = None
        self.pending_pair: tuple[int, str, str] | None = None

        self.connected = False
        self.cur_slot = 0
        self.mac = ""
        self.codec = "none"
        self.volume = 0
        self.bt_mode = "unified"
        self.stream = 0
        self.kbps = 0
        self.sbc_bp = 0
        self.usb_rate = 0
        self.usb_bits = 0
        self.usb_ch = 0
        self.codec_rate = 0
        self.codec_bits = 0
        self.req_rate = 0
        self.req_bits = 0
        self.cpu0 = 0
        self.cpu1 = 0
        self.link_state = "idle"
        self.last_retry = 0.0
        self.last_rx = time.time()
        self.refresh_codecs_at = 0.0
        self.vol_sync_until = 0.0
        self.host_vol_poll_at = 0.0

        self.tx_mode: str | int = "auto"   # current ACL power, from metrics
        self.slot_cfg = {"codec_dis": 0, "ldac": 660, "lhdc": "auto",
                         "ldac_hz": "auto", "ldac_bits": "auto",
                         "lhdc_hz": "auto", "lhdc_bits": "auto", "tx": 18}
        self.slot_cfg_slot = 0
        self.mem = {"int_used": 0, "int_total": 0, "int_largest": 0,
                    "ps_used": 0, "ps_total": 0}
        self.nvs = {"used": 0, "free": 0, "total": 0}
        self.last_usbreq: tuple[int, int] | None = None
        self.last_usbreq_at = 0.0
        # 主机格式连续切换失败时停止反复 Pause/Start，避免和固件位深兜底冲突。
        self.host_apply_target: tuple[int, int] | None = None
        self.host_apply_attempts = 0
        self.host_apply_warned = False

    # ---- 串口 ----
    def connect(self) -> bool:
        if self.sp.open():
            self.link_state = "idle"
            self.connected = False
            self.host_apply_target = None
            self.host_apply_attempts = 0
            self.host_apply_warned = False
            self.last_usbreq_at = 0.0
            self.last_rx = time.time()
            self.log(f"串口 {self.port} 已连接")
            self.send("slots")
            self.send("status")
            self.send("metrics")
            self.send("store")
            self.send("txpower")
            self.send("btmode")
            if 1 <= self.slot_sel <= SLOT_COUNT:
                self.send(f"slotcfg {self.slot_sel}")
            return True
        self.log(f"打开串口失败：{self.sp.error}")
        return False

    def send(self, cmd: str) -> None:
        if not self.sp.write(cmd):
            self.log(f"写入失败：{self.sp.error}")
            self.disconnected()

    def disconnected(self) -> None:
        if self.sp is not None:
            self.sp.close()
        # 丢弃旧 reader 线程可能延迟投递的 None，避免它关掉新端口。
        self.q = queue.Queue()
        self.link_state = "offline"
        self.connected = False
        if self.port.startswith("/dev/ttyACM"):
            self.port = ""
        self.log("串口断开，自动重试…")

    def log(self, text: str) -> None:
        stamp = time.strftime("%H:%M:%S")
        self.logs.append(f"{stamp} {text}")
        if len(self.logs) > 60:
            self.logs = self.logs[-60:]

    def state_label(self) -> str:
        return STATE_LABELS.get(self.link_state, self.link_state)

    def codec_label(self) -> str:
        return self.codec if self.codec in ("SBC", "AAC", "LDAC", "LHDC", "AAC-ELD") else "无"

    # ---- 协议解析 ----
    @staticmethod
    def _kv(text: str) -> dict[str, str]:
        result: dict[str, str] = {}
        for token in text.split():
            if "=" in token:
                key, value = token.split("=", 1)
                result[key] = value
        return result

    def handle_line(self, line: str) -> None:
        if not line:
            return
        self.last_rx = time.time()
        if line.startswith("EVT SCAN "):
            self._parse_scan(line[9:])
        elif line == "EVT SCAN_BEGIN":
            self.scan_active = True
            self.scan_ts = time.time()
            self.scan.clear()
            self.scan_sel = 0
            self.log("扫描中…请让耳机进入配对模式")
        elif line == "EVT SCAN_END":
            self.scan_active = False
            self.log(f"扫描完成：{len(self.scan)} 个设备")
        elif line.startswith("EVT USBREQ "):
            self._parse_usbreq(line[11:])
        elif line.startswith("BTMODE "):
            parts = line.split()
            if len(parts) >= 2:
                self.bt_mode = parts[1]
        elif line.startswith("EVT VOL "):
            try:
                volume = max(0, min(100, int(line[8:].strip())))
            except ValueError:
                return
            self.volume = volume
            self._sync_host_volume(volume)
        elif line.startswith("EVT STATE "):
            self._parse_state(line[10:])
        elif line.startswith("EVT PAIR "):
            self._parse_pair(line[9:])
        elif line.startswith("EVT A2DP "):
            self.log(line[4:])          # 编码/流状态诊断，直接显示在日志里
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
        elif line.startswith("status: "):
            self._parse_status(line[8:])
        elif line.startswith("STORE "):
            self._parse_store(line[6:])
        elif line.startswith("ERR"):
            self.log(f"命令失败：{line}")
        # OK / NOTE 不写日志，避免每条命令刷屏

    def _parse_scan(self, text: str) -> None:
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
                item["name"] = name or item["name"]
                item["major"] = major
                return
        self.scan.append({"mac": mac, "name": name, "major": major})
        if self.scan_sel >= len(self.scan):
            self.scan_sel = max(0, len(self.scan) - 1)

    def _parse_state(self, text: str) -> None:
        kv = self._kv(text)
        new_state = kv.get("state", self.link_state)
        self.link_state = new_state
        self.connected = new_state == "connected"
        try:
            self.cur_slot = int(kv.get("slot", "0"))
        except ValueError:
            self.cur_slot = 0
        self.mac = kv.get("mac", "")
        if "codec" in kv:
            self.codec = kv["codec"]
        try:
            if "volpct" in kv:
                self.volume = max(0, min(100, int(kv["volpct"])))
            elif "vol" in kv:
                raw = max(0, min(127, int(kv["vol"])))
                self.volume = int(round(raw * 100.0 / 127.0))
        except ValueError:
            pass
        for n, slot in self.slots.items():
            slot["cur"] = n == self.cur_slot
        if new_state in ("connected", "idle", "disconnecting"):
            self.log(f"{self.state_label()}  槽位 {self.cur_slot or '-'}  "
                     f"{self.codec_label()}")
        if new_state == "connected":
            self.host_apply_target = None
            self.host_apply_attempts = 0
            self.host_apply_warned = False
            self.last_usbreq_at = 0.0
            self.send("slots")
            target = self.slot_sel if self.focus == "settings" else (self.cur_slot or self.slot_sel)
            if 1 <= target <= SLOT_COUNT:
                self.send(f"slotcfg {target}")

    def _parse_pair(self, text: str) -> None:
        parts = text.split()
        if not parts:
            return
        slot, result = parts[0], (parts[1] if len(parts) > 1 else "")
        if result == "ok":
            self.log(f"槽位 {slot} 配对成功")
            self.pair_target = 0
            self.focus = "slots"
            self.send("slots")
            try:
                self.send(f"slotcfg {int(slot)}")
            except ValueError:
                pass
        elif result == "err":
            self.log(f"槽位 {slot} 配对失败")
        else:
            self.log(f"槽位 {slot} 配对中…")

    def _parse_slot(self, text: str) -> None:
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
        caps_s = kv.get("caps", "--")
        caps = set() if caps_s in ("--", "") else set(caps_s.split(","))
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
        try:
            slot = int(parts[0])
        except ValueError:
            return
        if slot != self.slot_sel:
            return
        self.slot_cfg_slot = slot
        kv = self._kv(parts[1])
        try:
            self.slot_cfg["codec_dis"] = int(kv.get("codec_dis", "0"))
        except ValueError:
            pass
        for key in ("ldac", "lhdc", "tx"):
            raw = kv.get(key, "")
            if raw == "auto":
                self.slot_cfg[key] = "auto"
            elif raw:
                try:
                    self.slot_cfg[key] = int(raw)
                except ValueError:
                    pass
        for key in ("ldac_hz", "ldac_bits", "lhdc_hz", "lhdc_bits"):
            raw = kv.get(key, "auto")
            self.slot_cfg[key] = "auto" if raw == "auto" else (
                int(raw) if raw.isdigit() else "auto")
        self.settings_sel = min(self.settings_sel, self.settings_max())

    def _parse_txpower(self, text: str) -> None:
        value = text.split()[0] if text.split() else ""
        if value == "auto":
            self.tx_mode = "auto"
        else:
            try:
                self.tx_mode = int(value)
            except ValueError:
                pass

    def _parse_metrics(self, text: str) -> None:
        kv = self._kv(text)
        try:
            self.cpu0 = int(kv.get("cpu0", "0"))
            self.cpu1 = int(kv.get("cpu1", "0"))
            self.usb_rate = int(kv.get("usb_rate", "0"))
            self.usb_bits = int(kv.get("usb_bits", "0"))
            self.usb_ch = int(kv.get("usb_ch", "0"))
            self.codec_rate = int(kv.get("codec_rate", "0"))
            self.codec_bits = int(kv.get("codec_bits", "0"))
            self.kbps = int(kv.get("kbps", "0"))
            self.sbc_bp = int(kv.get("sbc_bp", "0"))
            self.req_rate = int(kv.get("req_rate", "0"))
            self.req_bits = int(kv.get("req_bits", "0"))
            if (self.req_rate and self.usb_rate == self.req_rate and
                    self.usb_bits == self.req_bits):
                self.last_usbreq = (self.req_rate, self.req_bits)
                self.last_usbreq_at = time.time()
                self.host_apply_target = (self.req_rate, self.req_bits)
                self.host_apply_attempts = 0
                self.host_apply_warned = False
            if (self.req_rate and self.codec_rate == self.req_rate and
                    (self.codec_bits == self.req_bits or self.codec_bits == 0) and
                    (self.usb_rate != self.req_rate or
                     self.usb_bits != self.req_bits)):
                self._apply_host_rate(self.req_rate, self.req_bits)
        except ValueError:
            pass

    @staticmethod
    def _usbpods_node_id() -> int | None:
        if not IS_LINUX:
            return None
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
            if ("USBPods" in str(props.get("node.name", "")) or
                    "USBPods" in str(props.get("node.description", ""))):
                if str(props.get("media.class", "")).startswith("Audio/Sink"):
                    return int(obj["id"])
        return None

    @staticmethod
    def _format_bits(fmt: str) -> int:
        fmt = fmt.upper()
        if "S16" in fmt:
            return 16
        return 24   # S24/S32/F32/F64：UAC2 实际按 24-bit 发送

    def _apply_host_rate(self, rate: int, bits: int) -> None:
        now = time.time()
        if rate <= 0:
            return
        if rate not in HOST_RATES:
            self.log(f"忽略不支持的主机采样率请求 {rate} Hz")
            return
        if not IS_LINUX:
            if self.last_usbreq == (rate, bits) and now - self.last_usbreq_at < 10.0:
                return
            self.last_usbreq = (rate, bits)
            self.last_usbreq_at = now
            fmt = "16" if bits == 16 else "24"
            self.log(
                f"Windows：请在 声音设置 → USBPods S31 → 高级 "
                f"设为 {_khz(rate)}/{fmt}bit"
            )
            return
        # 主机已经是目标格式时不要再 Pause/Start：每次编码连接都会
        # 重发 USBREQ，旧的 10 秒去重会让节点在播放中被无故暂停。
        if self.usb_rate == rate and self.usb_bits == bits:
            self.last_usbreq = (rate, bits)
            self.last_usbreq_at = now
            self.host_apply_target = (rate, bits)
            self.host_apply_attempts = 0
            self.host_apply_warned = False
            return
        if self.host_apply_target != (rate, bits):
            self.host_apply_target = (rate, bits)
            self.host_apply_attempts = 0
            self.host_apply_warned = False
        if self.host_apply_attempts >= 3:
            if not self.host_apply_warned:
                self.host_apply_warned = True
                self.log(f"主机未采用 {_khz(rate)}/{bits}bit，停止自动切换；可手动设置")
            return
        if self.last_usbreq == (rate, bits) and now - self.last_usbreq_at < 10.0:
            return
        self.last_usbreq = (rate, bits)
        self.last_usbreq_at = now
        self.host_apply_attempts += 1
        self.log(f"耳机需要 USB {_khz(rate)}/{bits}bit，请求电脑重采样")
        # 主机 PipeWire 负责采样率/位深切换；固件只对同采样率 16-bit
        # 主机 PCM 做位深左对齐扩展兜底。子进程放到后台线程，避免 curses
        # 主循环在 pw-dump/pw-cli 超时（最长数秒）期间卡住按键和刷新。
        fmt = "S16LE" if bits == 16 else "S24LE"
        threading.Thread(target=self._apply_host_rate_cmds,
                         args=(rate, bits, fmt),
                         name="tui-host-format", daemon=True).start()

    def _apply_host_rate_cmds(self, rate: int, bits: int, fmt: str) -> None:
        node = self._usbpods_node_id()
        if node is not None and shutil.which("pw-cli"):
            payload = ('{ "params": [ "audio.format", "%s", "audio.rate", %d ] }'
                       % (fmt, rate))
            try:
                subprocess.run(["pw-cli", "set-param", str(node), "Props", payload],
                               timeout=2, check=False,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                self.log(f"PipeWire 节点 {node} 已请求 {fmt}/{_khz(rate)}")
                # 只改 node.param.Props 时，已经打开的流可能停留在旧 alt，
                # 甚至进入 ALSA XRUN；Pause→Start 强制节点重新协商格式。
                try:
                    subprocess.run(["pw-cli", "send-command", str(node), "1", "{}"],
                                   timeout=2, check=False,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    time.sleep(0.1)
                    subprocess.run(["pw-cli", "send-command", str(node), "2", "{}"],
                                   timeout=2, check=False,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                except (OSError, subprocess.SubprocessError):
                    pass
            except (OSError, subprocess.SubprocessError) as exc:
                self.log(f"pw-cli 设置失败：{exc}")
        if node is not None and shutil.which("pw-metadata"):
            allowed = "[ " + " ".join(str(r) for r in HOST_RATES) + " ]"
            try:
                subprocess.run(["pw-metadata", "-n", "settings", "0",
                                "clock.allowed-rates", allowed],
                               timeout=2, check=False,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                subprocess.run(["pw-metadata", "-n", "settings", "0",
                                "clock.force-rate", str(rate)],
                               timeout=2, check=False,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                self.log(f"PipeWire 已切到 {_khz(rate)}（主机重采样）")
            except (OSError, subprocess.SubprocessError) as exc:
                self.log(f"PipeWire 切换失败：{exc}")

    def _poll_host_volume(self) -> None:
        if not IS_LINUX:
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
            self.volume = pct
            self.send(f"volpct {pct}")
            self.vol_sync_until = now + 0.8

    def _sync_host_volume(self, volume: int, force: bool = False) -> None:
        if not IS_LINUX:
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

    def _parse_usbreq(self, text: str) -> None:
        kv = self._kv(text)
        try:
            rate = int(kv.get("rate", "0"))
            bits = int(kv.get("bits", "0"))
        except ValueError:
            return
        if rate <= 0:
            return
        self.req_rate = rate
        self.req_bits = bits
        self._apply_host_rate(rate, bits)

    def _parse_mem(self, text: str) -> None:
        kv = self._kv(text)
        try:
            self.mem["int_used"] = int(kv.get("ram_used", "0"))
            self.mem["int_total"] = int(kv.get("ram_total", "0"))
            self.mem["int_largest"] = int(kv.get("ram_largest", "0"))
            self.mem["ps_used"] = int(kv.get("ps_used", "0"))
            self.mem["ps_total"] = int(kv.get("ps_total", "0"))
        except ValueError:
            pass

    def _parse_store(self, text: str) -> None:
        kv = self._kv(text)
        try:
            self.nvs["used"] = int(kv.get("nvs_used", "0"))
            self.nvs["free"] = int(kv.get("nvs_free", "0"))
            self.nvs["total"] = int(kv.get("nvs_total", "0"))
        except ValueError:
            pass

    def _parse_status(self, text: str) -> None:
        kv = self._kv(text)
        self.connected = kv.get("connected", "0") == "1"
        try:
            self.cur_slot = int(kv.get("slot", "0"))
        except ValueError:
            self.cur_slot = 0
        self.mac = kv.get("mac", "")
        codec_id = kv.get("codec", "0")
        self.codec = {"1": "SBC", "2": "AAC", "3": "LDAC", "4": "AAC-ELD", "5": "LHDC"}.get(codec_id, "none")
        try:
            if "volpct" in kv:
                self.volume = int(kv.get("volpct", "0"))
            else:
                self.volume = (int(kv.get("vol", "0")) * 100 + 63) // 127
            self.stream = int(kv.get("stream", "0"))
        except ValueError:
            pass
        self.link_state = "connected" if self.connected else "idle"
        for n, slot in self.slots.items():
            slot["cur"] = n == self.cur_slot

    # ---- 槽位/扫描/配对 ----
    def selected_slot(self) -> dict:
        return self.slots[self.slot_sel]

    def begin_pair(self) -> None:
        self.pair_target = self.slot_sel
        self.focus = "scan"
        slot = self.selected_slot()
        if slot["used"]:
            self.log(f"目标槽位 {self.pair_target}（已有 {slot['name'] or slot['mac']}）")
        else:
            self.log(f"目标槽位 {self.pair_target}（空）")
        if not self.scan or time.time() - self.scan_ts > 45.0:
            self.send("scan")
            self.log("开始扫描；选中设备后按 Enter 配对")
        else:
            self.log("在右侧选择设备，Enter 配对（s 重新扫描）")

    def pair_scan(self) -> None:
        if not self.pair_target:
            self.log("请先在左侧选槽位并按 Enter")
            self.focus = "slots"
            return
        if not self.scan:
            self.log("扫描列表为空，按 s 扫描")
            return
        self.scan_sel = min(self.scan_sel, len(self.scan) - 1)
        item = self.scan[self.scan_sel]
        slot = self.pair_target
        existing = self.slots.get(slot)
        if existing and existing["used"] and existing["mac"] != item["mac"]:
            self.pending_confirm = "pair"
            self.pending_pair = (slot, item["mac"], item["name"])
            self.log(f"槽位 {slot} 已有耳机：按 y 覆盖，其他键取消")
            return
        self.send_pair(slot, item["mac"], item["name"])

    def send_pair(self, slot: int, mac: str, name: str) -> None:
        self.send(f"pair {slot} {mac}")
        self.log(f"配对 {name or mac} → 槽位 {slot}")
        self.pending_confirm = None
        self.pending_pair = None
        self.pair_target = 0
        self.focus = "slots"

    def connect_slot(self) -> None:
        slot = self.selected_slot()
        if not slot["used"]:
            self.log(f"槽位 {self.slot_sel} 为空")
            return
        self.send(f"connect {self.slot_sel}")
        self.log(f"正在连接槽位 {self.slot_sel}")

    def forget(self) -> None:
        slot = self.selected_slot()
        if not slot["used"]:
            self.log(f"槽位 {self.slot_sel} 为空")
            return
        self.pending_confirm = "forget"
        self.log(f"按 y 确认忘记槽位 {self.slot_sel}")

    @staticmethod
    def _truncate_utf8(text: str, max_bytes: int = 31) -> str:
        out: list[str] = []
        used = 0
        for ch in text:
            size = len(ch.encode("utf-8"))
            if used + size > max_bytes:
                break
            out.append(ch)
            used += size
        return "".join(out)

    def rename(self, stdscr) -> None:
        slot = self.selected_slot()
        if not slot["used"]:
            self.log(f"槽位 {self.slot_sel} 为空")
            return
        name = self._truncate_utf8(self.prompt(stdscr, f"槽位 {self.slot_sel} 新名称："))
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

    # ---- 编码 / 功率 ----
    def open_settings(self) -> None:
        if not self.selected_slot().get("used"):
            self.log(f"槽位 {self.slot_sel} 为空，先配对耳机")
            self.focus = "slots"
            return
        self.pair_target = 0
        self.focus = "settings"
        self.settings_sel = 0
        self.slot_cfg_slot = 0
        self.send(f"slotcfg {self.slot_sel}")

    def slot_caps(self) -> set[str]:
        return set(self.slots[self.slot_sel].get("caps", set()))

    def codec_supported(self, name: str) -> bool:
        if name == "SBC":
            return True
        caps = self.slot_caps()
        return not caps or name in caps

    CODEC_BITS = {"SBC": 1, "AAC": 2, "LDAC": 3, "AAC-ELD": 4, "LHDC": 5}

    def slot_codec_on(self, name: str) -> bool:
        return (self.slot_cfg["codec_dis"] & (1 << self.CODEC_BITS[name])) == 0

    def toggle_codec(self) -> None:
        if self.slot_cfg_slot != self.slot_sel:
            self.log(f"正在读取槽位 {self.slot_sel} 配置…")
            self.send(f"slotcfg {self.slot_sel}")
            return
        if self.settings_sel >= 5:
            self.cycle_selected()
            return
        name = CODEC_ORDER[self.settings_sel]
        if name == "SBC":
            self.log("SBC 是强制基线，不能关闭")
            return
        if not self.codec_supported(name):
            self.log(f"槽位 {self.slot_sel} 不支持 {name}")
            return
        enable = not self.slot_codec_on(name)
        bit = 1 << self.CODEC_BITS[name]
        if enable:
            self.slot_cfg["codec_dis"] &= ~bit
        else:
            self.slot_cfg["codec_dis"] |= bit
        self.send(f"slotcfg {self.slot_sel} codec {name.lower()} "
                  f"{'on' if enable else 'off'}")
        self.refresh_codecs_at = time.time() + 0.4
        self.log(f"槽位 {self.slot_sel} {name} "
                 f"{'开启' if enable else '关闭'}（下次连接生效）")

    def cycle_codec_mode(self, step: int) -> None:
        if self.slot_cfg_slot != self.slot_sel:
            self.log(f"正在读取槽位 {self.slot_sel} 配置…")
            self.send(f"slotcfg {self.slot_sel}")
            return
        if self.settings_sel >= 5:
            self.cycle_selected(step)
            return
        name = CODEC_ORDER[self.settings_sel]
        if name == "LDAC":
            modes = LDAC_MODES
            key = "ldac"
        elif name == "LHDC":
            modes = LHDC_MODES
            key = "lhdc"
        else:
            return
        current = self.slot_cfg.get(key, "auto")
        try:
            idx = modes.index(current)
        except ValueError:
            idx = 0
        mode = modes[(idx + step) % len(modes)]
        self.slot_cfg[key] = mode
        arg = "auto" if mode == "auto" else str(mode)
        self.send(f"slotcfg {self.slot_sel} {key} {arg}")
        self.refresh_codecs_at = time.time() + 0.4
        self.log(f"槽位 {self.slot_sel} {name} 码率 "
                 f"{'自动' if mode == 'auto' else str(mode) + ' kbps'}（运行中生效）")

    def format_rows(self):
        rows = []
        if self.codec_supported("LDAC"):
            rows.append(("ldac_hz", "LDAC 采样率", LDAC_HZ_MODES))
            rows.append(("ldac_bits", "LDAC 位深", LDAC_BITS_MODES))
        if self.codec_supported("LHDC"):
            rows.append(("lhdc_hz", "LHDC 采样率", LHDC_HZ_MODES))
            rows.append(("lhdc_bits", "LHDC 位深", LHDC_BITS_MODES))
        return rows

    def settings_max(self) -> int:
        return 5 + len(self.format_rows())

    def cycle_selected(self, step: int = 1) -> None:
        if self.settings_sel == 5:
            self.cycle_tx(step)
            return
        rows = self.format_rows()
        idx = self.settings_sel - 6
        if 0 <= idx < len(rows):
            key, _label, modes = rows[idx]
            self.cycle_codec_format(key, modes, step)

    def cycle_codec_format(self, key: str, modes, step: int) -> None:
        if self.slot_cfg_slot != self.slot_sel:
            self.log(f"正在读取槽位 {self.slot_sel} 配置…")
            self.send(f"slotcfg {self.slot_sel}")
            return
        # LHDC 的 96k profile 只有 24-bit：UI 直接跳过无效组合。
        if key == "lhdc_hz" and self.slot_cfg.get("lhdc_bits") == 16:
            modes = tuple(m for m in modes if m != 96000)
        elif key == "lhdc_bits" and self.slot_cfg.get("lhdc_hz") == 96000:
            modes = tuple(m for m in modes if m != 16)
        current = self.slot_cfg.get(key, "auto")
        try:
            idx = modes.index(current)
        except ValueError:
            idx = 0
        mode = modes[(idx + step) % len(modes)]
        self.slot_cfg[key] = mode
        arg = "auto" if mode == "auto" else str(mode)
        self.send(f"slotcfg {self.slot_sel} {key} {arg}")
        self.refresh_codecs_at = time.time() + 0.4
        if key == "lhdc_hz" and mode == 96000 and \
                self.slot_cfg.get("lhdc_bits") == 16:
            self.log("LHDC 96k 固定 24-bit；固件会覆盖 16-bit 设置")
        elif key == "lhdc_bits" and mode == 16 and \
                self.slot_cfg.get("lhdc_hz") == 96000:
            self.log("LHDC 96k 固定 24-bit；固件会覆盖 16-bit 设置")
        label = "采样率" if key.endswith("_hz") else "位深"
        if key.startswith("ldac"):
            codec = "LDAC"
        elif key.startswith("aac"):
            codec = "AAC"
        elif key.startswith("sbc"):
            codec = "SBC"
        else:
            codec = "LHDC"
        self.log(f"槽位 {self.slot_sel} {codec} {label} {arg}（下次连接生效）")

    def cycle_tx(self, step: int = 1) -> None:
        if self.slot_cfg_slot != self.slot_sel:
            self.log(f"正在读取槽位 {self.slot_sel} 配置…")
            self.send(f"slotcfg {self.slot_sel}")
            return
        try:
            idx = TX_MODES.index(self.slot_cfg.get("tx", "auto"))
        except ValueError:
            idx = 0
        mode = TX_MODES[(idx + step) % len(TX_MODES)]
        self.slot_cfg["tx"] = mode
        arg = "auto" if mode == "auto" else str(mode)
        self.send(f"slotcfg {self.slot_sel} tx {arg}")
        self.log(f"槽位 {self.slot_sel} TX 功率："
                 f"{'自动' if mode == 'auto' else str(mode) + ' dBm'}（下次连接生效）")

    # ---- 帮助 ----
    def show_help(self, stdscr) -> None:
        h, w = stdscr.getmaxyx()
        lines = [
            "USBPods S31 使用说明",
            "",
            "配对：耳机进入配对模式 → ↑↓ 选槽位 → Enter（自动扫描）",
            "      → 右侧 ↑↓ 选设备 → Enter；占用槽位按 y 覆盖",
            "切换：↑↓ 选槽位 → g；固件会先断开旧耳机再连新的",
            "断开：d；忘记：f（y 确认，会删链路密钥）；改名：r",
            "",
            "编码：Tab 进入右侧“编码/功率”面板",
            "      ↑↓ 选行；Enter/空格 开关；←→ 改 LDAC/LHDC 码率/格式",
            "      LDAC/LHDC 格式可选 auto 或手动值，上限由编码器和 USB 决定",
            "      每个槽位的编码设置独立保存，切耳机自动加载",
            "TX：面板最后一行，←→ 切换 自动/4/8/12/14/18 dBm",
            "    TX 功率只影响新连接，改完需要重新连接；按槽位保存",
            "音量：+ / - 每次调 5%（范围 0–100%，AVRCP 绝对音量）",
            "",
            "顶部内存：RAM/PSRAM 已用百分比；NVS 为配对/设置存储",
            "         “最大块”是内部 RAM 最大连续空闲块",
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
        if h < 20 or w < 72:
            stdscr.addstr(0, 0, fit("终端太小（至少 72×20）", w - 1))
            stdscr.refresh()
            return

        # 顶部状态
        title = f"USBPods S31  [{self.state_label()}]  {self.port}"
        stdscr.addstr(0, 0, fit(title, w - 1), curses.A_BOLD | curses.A_REVERSE)

        slot = self.slots.get(self.cur_slot) if self.cur_slot else None
        peer = slot["name"] if slot and slot["name"] else (self.mac or "--")
        mode_text = "统一" if self.bt_mode == "unified" else self.bt_mode
        line1 = (f"槽位 {self.cur_slot or '-'}  {peer}  "
                 f"编码 {self.codec_label()}  核心 {mode_text}  音量 {self.volume}%  "
                 f"{'播放' if self.stream else '待机'}")
        stdscr.addstr(1, 0, fit(line1, w - 1), curses.A_BOLD)

        usb = ("--" if self.usb_rate == 0
               else f"{_khz(self.usb_rate)}/{self.usb_bits}bit/{self.usb_ch}ch")
        cr = ("--" if self.codec_rate == 0
              else f"{_khz(self.codec_rate)}/{self.codec_bits or '?'}bit")
        tx = "自动" if self.tx_mode == "auto" else f"{self.tx_mode}dBm"
        wait = ""
        if self.req_rate and (self.usb_rate != self.req_rate or
                              self.usb_bits != self.req_bits):
            wait = f"  等PC {_khz(self.req_rate)}/{self.req_bits}bit"
        stream_rate = (f"SBC bitpool {self.sbc_bp}" if self.codec == "SBC"
                       else f"{self.kbps}kbps")
        line2 = (f"USB {usb} → 编码 {cr}  流 {stream_rate}  "
                 f"CPU0 {self.cpu0}%  CPU1 {self.cpu1}%  TX {tx}{wait}")
        stdscr.addstr(2, 0, fit(line2, w - 1), curses.A_DIM)

        mem = self.mem
        ram = (f"RAM {pct(mem['int_used'], mem['int_total'])} "
               f"{fmt_bytes(mem['int_used'])}/{fmt_bytes(mem['int_total'])}"
               f"(块{fmt_bytes(mem['int_largest'])})")
        ps = (f"PSRAM {pct(mem['ps_used'], mem['ps_total'])} "
              f"{fmt_bytes(mem['ps_used'])}/{fmt_bytes(mem['ps_total'])}")
        nvs_pct = (f"{self.nvs['used'] * 100 // self.nvs['total']}%"
                   if self.nvs["total"] else "--")
        nvs = f"NVS {nvs_pct}"
        stdscr.addstr(3, 0, fit(f"内存  {ram}  {ps}  {nvs}", w - 1), curses.A_DIM)

        top = 5
        bottom = h - LOG_LINES - 2
        left_w = max(38, w * 46 // 100)
        right_w = w - left_w - 1
        sx = left_w + 1

        # 左侧槽位（每槽两行：名称 + MAC/能力）
        title = "配对槽位"
        if self.pair_target:
            title += f"（配对目标 {self.pair_target}）"
        stdscr.addstr(top, 0, fit(title, left_w), curses.A_BOLD)
        row = top + 1
        for n in range(1, SLOT_COUNT + 1):
            if row + 1 >= bottom:
                break
            slot = self.slots[n]
            selected = self.focus == "slots" and n == self.slot_sel
            target = self.pair_target == n
            name = slot["name"] or ("（空）" if not slot["used"] else "（未命名）")
            mark = ">" if selected else ("→" if target else " ")
            star = "*" if slot["cur"] else " "
            text = f"{mark} {n} {star} " + fit(name, left_w - 7)
            attr = curses.A_REVERSE if selected else (curses.A_BOLD if target else curses.A_NORMAL)
            stdscr.addstr(row, 0, fit(text, left_w), attr)
            if slot["used"]:
                caps = ",".join(c for c in CODEC_ORDER if c in slot["caps"]) or "--"
                sub = f"    {slot['mac']}  支持 {caps}"
            else:
                sub = "    --"
            stdscr.addstr(row + 1, 0, fit(sub, left_w), curses.A_DIM)
            row += 2

        # 右侧：扫描 / 编码功率
        if self.focus == "scan" or self.pair_target:
            self._draw_scan(stdscr, top, sx, right_w, bottom, h, w)
        else:
            self._draw_settings(stdscr, top, sx, right_w, bottom, h, w)

        # 日志
        log_top = h - LOG_LINES - 2
        stdscr.addstr(log_top, 0, fit("日志", w - 1), curses.A_BOLD)
        for i, text in enumerate(self.logs[-LOG_LINES:]):
            r = log_top + 1 + i
            if r >= h - 1:
                break
            stdscr.addstr(r, 0, fit(text, w - 1), curses.A_DIM)
        if self.pending_confirm:
            stdscr.addstr(h - 2, 0,
                          fit("按 y 确认，其他键取消", w - 1),
                          curses.A_REVERSE | curses.A_BOLD)

        help_text = ("↑↓选择  Tab编码/功率  Enter配对  g连接  s扫描  "
                     "+/-音量  d断开  f忘记  r改名  h帮助  q退出")
        stdscr.addstr(h - 1, 0, fit(help_text, w - 1), curses.A_REVERSE)
        stdscr.refresh()

    def _draw_settings(self, stdscr, top: int, sx: int, width: int,
                       bottom: int, h: int, w: int) -> None:
        slot = self.slots[self.slot_sel]
        caps = ",".join(c for c in CODEC_ORDER if c in slot["caps"]) or "--"
        title = f"编码 / TX 功率（槽位 {self.slot_sel} 支持 {caps}）"
        stdscr.addstr(top, sx, fit(title, width), curses.A_BOLD)
        row = top + 1
        if not slot["used"]:
            stdscr.addstr(row, sx, fit("（空槽位，先配对）", width), curses.A_DIM)
            row += 1
        elif self.slot_cfg_slot != self.slot_sel:
            stdscr.addstr(row, sx, fit("读取槽位配置…", width), curses.A_DIM)
            return
        codec_rows = 5
        for i, name in enumerate(CODEC_ORDER):
            r = row + i
            if r >= bottom:
                break
            supported = self.codec_supported(name)
            selected = self.focus == "settings" and self.settings_sel == i
            on = self.slot_codec_on(name) if slot["used"] else True
            check = "[x]" if on else "[ ]"
            if not supported:
                check = "[-]"
            if name == "LDAC":
                mode = self.slot_cfg.get("ldac", 660)
                mode = "自动" if mode == "auto" else f"{mode} kbps"
                text = f"{check} {name:<4} {mode}"
            elif name == "LHDC":
                mode = self.slot_cfg.get("lhdc", "auto")
                mode = "自动" if mode == "auto" else f"{mode} kbps"
                text = f"{check} {name:<4} {mode}"
            elif name == "SBC":
                text = f"{check} {name:<4} 固定"
            else:
                text = f"{check} {name:<4}"
            attr = curses.A_REVERSE if selected else (curses.A_NORMAL if supported else curses.A_DIM)
            stdscr.addstr(r, sx, fit(text, width), attr)
        # TX / LHDC 格式
        r = row + codec_rows
        if r < bottom:
            selected = self.focus == "settings" and self.settings_sel == 5
            txv = self.slot_cfg.get("tx", 18)
            tx = "自动" if txv == "auto" else f"{txv} dBm"
            text = f"TX 功率  {tx}"
            attr = curses.A_REVERSE if selected else curses.A_NORMAL
            stdscr.addstr(r, sx, fit(text, width), attr)
            r += 1
        for i, (key, label, _modes) in enumerate(self.format_rows()):
            if r >= bottom:
                break
            sel = 6 + i
            selected = self.focus == "settings" and self.settings_sel == sel
            value = self.slot_cfg.get(key, "auto")
            text = f"{label}  {value}"
            attr = curses.A_REVERSE if selected else curses.A_NORMAL
            stdscr.addstr(r, sx, fit(text, width), attr)
            r += 1
        if r < bottom:
            stdscr.addstr(r, sx, fit("Enter/空格 开关  ←/→ 码率/格式/功率", width),
                          curses.A_DIM)
            r += 1
        if r < bottom:
            stdscr.addstr(r, sx, fit("编码开关和格式下次连接生效；码率运行中生效",
                                     width), curses.A_DIM)

    def _draw_scan(self, stdscr, top: int, sx: int, width: int,
                   bottom: int, h: int, w: int) -> None:
        if self.pair_target:
            title = f"槽位 {self.pair_target} 选设备（Enter 配对，Esc 取消）"
        else:
            title = "扫描结果"
        if self.scan_active:
            title += "（扫描中）"
        stdscr.addstr(top, sx, fit(title, width), curses.A_BOLD)
        if not self.scan:
            msg = "扫描中…让耳机进入配对模式" if self.scan_active else "按 s 扫描"
            stdscr.addstr(top + 1, sx, fit(msg, width), curses.A_DIM)
            return
        for idx, item in enumerate(self.scan):
            r = top + 1 + idx
            if r >= bottom:
                break
            selected = self.focus == "scan" and idx == self.scan_sel
            name = item["name"] or item["mac"]
            text = f"{'>' if selected else ' '} {fit(name, 14)} {item['mac']}"
            attr = curses.A_REVERSE if selected else curses.A_NORMAL
            stdscr.addstr(r, sx, fit(text, width), attr)

    # ---- 键盘 ----
    def on_key(self, ch, stdscr) -> None:
        if self.pending_confirm:
            if isinstance(ch, str) and ch.lower() == "y":
                if self.pending_confirm == "forget":
                    slot = self.slot_sel
                    self.send(f"forget {slot}")
                    self.log(f"已忘记槽位 {slot}")
                    # 忘记后必须退出“选设备”视图，否则界面还停在
                    # “槽位 N 选设备”，看起来像删除失败。
                    self.slots[slot].update({
                        "used": False, "cur": False, "mac": "--",
                        "name": "", "caps": set(),
                    })
                    self.pair_target = 0
                    self.focus = "slots"
                    self.slot_cfg_slot = 0
                    self.scan_sel = 0
                    self.send("slots")
                elif self.pending_confirm == "pair" and self.pending_pair:
                    slot, mac, name = self.pending_pair
                    self.send_pair(slot, mac, name)
            else:
                self.log("已取消")
                self.pair_target = 0
                self.pending_pair = None
                self.focus = "slots"
            self.pending_confirm = None
            return

        if isinstance(ch, int):
            if ch == curses.KEY_UP:
                self._move(-1)
            elif ch == curses.KEY_DOWN:
                self._move(1)
            elif ch == curses.KEY_LEFT:
                if self.focus == "settings":
                    self.cycle_codec_mode(-1)
            elif ch == curses.KEY_RIGHT:
                if self.focus == "settings":
                    self.cycle_codec_mode(1)
            elif ch == 27:  # Esc
                if self.focus in ("scan", "settings"):
                    self.pair_target = 0
                    self.focus = "slots"
                    self.log("已返回槽位")
            return

        if ch == "\x1b":
            if self.focus in ("scan", "settings"):
                self.pair_target = 0
                self.focus = "slots"
                self.log("已返回槽位")
            return
        if ch in ("\n", "\r"):
            if self.focus == "scan":
                self.pair_scan()
            elif self.focus == "settings":
                if self.settings_sel >= 5:
                    self.cycle_selected(1)
                else:
                    self.toggle_codec()
            else:
                self.begin_pair()
        elif ch == "\t":
            if self.focus == "scan":
                self.focus = "slots"
            elif self.focus == "settings":
                self.focus = "slots"
            else:
                self.open_settings()
        elif ch in "1234":
            self.slot_sel = int(ch)
            if self.pair_target:
                self.pair_target = int(ch)
            if self.focus != "settings":
                self.focus = "slots"
            self.slot_cfg_slot = 0
            self.send(f"slotcfg {self.slot_sel}")
        elif ch == " " and self.focus == "settings":
            self.toggle_codec()
        elif ch in ("+", "=", "-", "_"):
            step = 5 if ch in ("+", "=") else -5
            self.volume = max(0, min(100, self.volume + step))
            self.send(f"volpct {self.volume}")
            self._sync_host_volume(self.volume, force=True)
            self.log(f"音量 {self.volume}%")
        elif ch == "b":
            self.log("核心已统一：Controller/BTstack/编码在 CPU1，USB/控制台在 CPU0，无需切换")
        elif ch == "g":
            self.connect_slot()
        elif ch == "s":
            self.focus = "scan"
            self.send("scan")
            self.scan_ts = time.time()
            self.log("请求扫描")
        elif ch == "d":
            self.send("disconnect")
            self.log("断开当前耳机")
        elif ch == "f":
            self.forget()
        elif ch == "r":
            self.rename(stdscr)
        elif ch == "c":
            self.open_settings()
        elif ch == "t":
            self.open_settings()
            self.settings_sel = 5
            self.cycle_tx(1)
        elif ch == "h":
            self.show_help(stdscr)
        elif ch == "q":
            self.running = False

    def _move(self, step: int) -> None:
        if self.focus == "slots":
            self.slot_sel = min(SLOT_COUNT, max(1, self.slot_sel + step))
            self.slot_cfg_slot = 0
            self.send(f"slotcfg {self.slot_sel}")
        elif self.focus == "settings":
            self.settings_sel = min(self.settings_max(), max(0, self.settings_sel + step))
        elif self.focus == "scan" and self.scan:
            self.scan_sel = min(len(self.scan) - 1, max(0, self.scan_sel + step))

    # ---- 主循环 ----
    def run(self, stdscr) -> None:
        curses.curs_set(0)
        stdscr.nodelay(True)
        stdscr.timeout(100)
        self.connect()
        last_status = 0.0
        last_slots = 0.0
        last_metrics = 0.0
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

            now = time.time()
            # 音频可能仍在播放，但 CDC 控制台已经停止响应/重新枚举；
            # 超过 10 秒没有一行输出就主动重连，避免界面看起来卡死。
            if (self.link_state != "offline" and
                    now - self.last_rx > 10.0):
                self.disconnected()
            if self.link_state == "offline" and now - self.last_retry > 2.0:
                self.last_retry = now
                if self.sp is not None:
                    self.sp.close()
                self.port = discover_port() or ""
                if self.port:
                    self.sp = SerialPort(self.port, self.q)
                    self.connect()

            self._poll_host_volume()
            online = self.link_state != "offline" and self.sp is not None
            if online and now - last_metrics > 2.0:
                self.send("metrics")
                last_metrics = now
            if online and now - last_status > 5.0:
                self.send("status")
                last_status = now
            if online and now - last_slots > 15.0:
                self.send("slots")
                self.send("store")
                last_slots = now
            if online and self.refresh_codecs_at and now >= self.refresh_codecs_at:
                self.refresh_codecs_at = 0.0
                self.send(f"slotcfg {self.slot_sel}")

            self.draw(stdscr)

        self.sp.close()


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="USBPods S31 四槽位终端界面")
    parser.add_argument("--port", help="串口设备（默认自动发现 cafe:7015）")
    parser.add_argument("--list", action="store_true", help="列出串口后退出")
    args = parser.parse_args(argv)

    if IS_WINDOWS:
        # Windows Terminal 默认代码页不一定是 UTF-8；中文 curses 界面需要 65001。
        try:
            subprocess.run(["chcp", "65001"], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, check=False, timeout=3)
        except (OSError, subprocess.SubprocessError):
            pass
        try:
            sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError):
            pass

    try:
        locale.setlocale(locale.LC_ALL, "")
    except locale.Error:
        pass

    if args.list:
        ports = list_ports()
        if not ports:
            print("没有找到串口（USBPods S31）")
            return 1
        for tty, ids, desc in ports:
            print(f"{ids}  {tty}  {desc}")
        return 0

    if curses is None:
        print("curses 不可用：Windows 请先执行 pip install windows-curses",
              file=sys.stderr)
        return 1

    port = args.port or discover_port()
    if not port:
        print("未找到 USBPods S31（cafe:7015）；请用 --port 指定或 --list 查看", file=sys.stderr)
        return 1
    # Windows 的 COMx 不是文件系统路径，不能做 os.path.exists。
    if not IS_WINDOWS and not os.path.exists(port):
        print(f"串口不存在：{port}", file=sys.stderr)
        return 1
    real = os.path.realpath(port) if not IS_WINDOWS else port
    for dev, ids, desc in list_ports():
        same = (dev == port or (not IS_WINDOWS and os.path.realpath(dev) == real))
        if same and (ids == "303a:1001" or "调试口" in desc):
            print("调试口只用于烧录/日志，不能作为 USBPods 控制台", file=sys.stderr)
            return 1

    app = App(port)
    try:
        curses.wrapper(app.run)
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
