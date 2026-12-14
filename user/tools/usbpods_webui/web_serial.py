"""USBPods S31 WebUI 串口层：只用 Python 标准库。

Linux  : termios + select，扫描 /dev/ttyACM* 并用 sysfs 查 USB VID/PID。
Windows: ctypes 调 Win32 API（CreateFileW / SetCommState / ReadFile），
         用 SetupAPI 枚举串口并匹配 VID_CAFE&PID_7015，零第三方依赖。

与 TUI 的 tui_serial.SerialPort 保持相同的最小接口，便于两套前端共存：

    SerialPort(port, queue)
    .open() -> bool
    .close()
    .write(text) -> bool
    .error

注意：CDC 控制台的输入流在 Linux 上由所有打开者竞争消费，因此 WebUI
和 TUI 不要同时连接同一台设备。
"""

from __future__ import annotations

import glob
import os
import queue
import re
import sys
import threading
import time

IS_WINDOWS = sys.platform.startswith("win")
IS_LINUX = sys.platform.startswith("linux")

USB_VID = "cafe"
USB_PID = "7015"
_USB_VID_INT = 0xCAFE
_USB_PID_INT = 0x7015

if not IS_WINDOWS:
    import fcntl
    import select
    import struct
    import termios


def _ids(vid, pid) -> str:
    if vid is None or pid is None:
        return "----:----"
    return f"{vid:04x}:{pid:04x}"


def platform_name() -> str:
    if IS_WINDOWS:
        return "windows"
    if IS_LINUX:
        return "linux"
    return sys.platform


def backend_name() -> str:
    if IS_WINDOWS:
        return "win32-ctypes"
    if IS_LINUX:
        return "termios"
    return "unsupported"


# ==========================================================================
# Linux 串口发现
# ==========================================================================

def tty_usb_ids(tty: str) -> tuple[str, str] | None:
    """Linux sysfs 查询 tty 对应的 USB VID/PID。"""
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


def _linux_list_ports() -> list[tuple[str, str, str]]:
    result: list[tuple[str, str, str]] = []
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


# ==========================================================================
# Windows：ctypes / Win32
# ==========================================================================

if IS_WINDOWS:  # pragma: no cover - 只在 Windows 上执行
    import ctypes
    from ctypes import (POINTER, Structure, byref, c_char, c_ubyte, c_uint16,
                        c_uint32, c_uint64, c_void_p, c_wchar, c_wchar_p,
                        create_string_buffer, create_unicode_buffer)

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)
    setupapi = ctypes.WinDLL("setupapi", use_last_error=True)

    DWORD = c_uint32
    WORD = c_uint16
    BYTE = c_ubyte
    BOOL = ctypes.c_int
    HANDLE = c_void_p
    LPCWSTR = c_wchar_p
    ULONG_PTR = c_uint64

    GENERIC_READ = 0x80000000
    GENERIC_WRITE = 0x40000000
    OPEN_EXISTING = 3
    FILE_ATTRIBUTE_NORMAL = 0x80
    INVALID_HANDLE_VALUE = c_void_p(-1).value

    NOPARITY = 0
    ONESTOPBIT = 0
    DTR_CONTROL_ENABLE = 0x01
    RTS_CONTROL_ENABLE = 0x01
    MAXDWORD = 0xFFFFFFFF

    DIGCF_PRESENT = 0x00000002
    SPDRP_HARDWAREID = 0x00000001
    SPDRP_FRIENDLYNAME = 0x0000000C
    DICS_FLAG_GLOBAL = 0x00000001
    DIREG_DEV = 0x00000001
    KEY_READ = 0x00020019
    REG_SZ = 1
    REG_MULTI_SZ = 7

    class GUID(Structure):
        _fields_ = [
            ("Data1", DWORD),
            ("Data2", WORD),
            ("Data3", WORD),
            ("Data4", BYTE * 8),
        ]

    class SP_DEVINFO_DATA(Structure):
        _fields_ = [
            ("cbSize", DWORD),
            ("ClassGuid", GUID),
            ("DevInst", DWORD),
            ("Reserved", ULONG_PTR),
        ]

    class DCB(Structure):
        _fields_ = [
            ("DCBlength", DWORD),
            ("BaudRate", DWORD),
            ("fBinary", DWORD, 1),
            ("fParity", DWORD, 1),
            ("fOutxCtsFlow", DWORD, 1),
            ("fOutxDsrFlow", DWORD, 1),
            ("fDtrControl", DWORD, 2),
            ("fDsrSensitivity", DWORD, 1),
            ("fTXContinueOnXoff", DWORD, 1),
            ("fOutX", DWORD, 1),
            ("fInX", DWORD, 1),
            ("fErrorChar", DWORD, 1),
            ("fNull", DWORD, 1),
            ("fRtsControl", DWORD, 2),
            ("fAbortOnError", DWORD, 1),
            ("fDummy2", DWORD, 17),
            ("wReserved", WORD),
            ("XonLim", WORD),
            ("XoffLim", WORD),
            ("ByteSize", BYTE),
            ("Parity", BYTE),
            ("StopBits", BYTE),
            ("XonChar", c_char),
            ("XoffChar", c_char),
            ("ErrorChar", c_char),
            ("EofChar", c_char),
            ("EvtChar", c_char),
            ("wReserved1", WORD),
        ]

    class COMMTIMEOUTS(Structure):
        _fields_ = [
            ("ReadIntervalTimeout", DWORD),
            ("ReadTotalTimeoutMultiplier", DWORD),
            ("ReadTotalTimeoutConstant", DWORD),
            ("WriteTotalTimeoutMultiplier", DWORD),
            ("WriteTotalTimeoutConstant", DWORD),
        ]

    kernel32.CreateFileW.argtypes = [
        LPCWSTR, DWORD, DWORD, c_void_p, DWORD, DWORD, HANDLE]
    kernel32.CreateFileW.restype = HANDLE
    kernel32.CloseHandle.argtypes = [HANDLE]
    kernel32.CloseHandle.restype = BOOL
    kernel32.GetCommState.argtypes = [HANDLE, POINTER(DCB)]
    kernel32.GetCommState.restype = BOOL
    kernel32.SetCommState.argtypes = [HANDLE, POINTER(DCB)]
    kernel32.SetCommState.restype = BOOL
    kernel32.SetCommTimeouts.argtypes = [HANDLE, POINTER(COMMTIMEOUTS)]
    kernel32.SetCommTimeouts.restype = BOOL
    kernel32.ReadFile.argtypes = [HANDLE, c_void_p, DWORD,
                                  POINTER(DWORD), c_void_p]
    kernel32.ReadFile.restype = BOOL
    kernel32.WriteFile.argtypes = [HANDLE, c_void_p, DWORD,
                                   POINTER(DWORD), c_void_p]
    kernel32.WriteFile.restype = BOOL
    kernel32.PurgeComm.argtypes = [HANDLE, DWORD]
    kernel32.PurgeComm.restype = BOOL
    kernel32.EscapeCommFunction.argtypes = [HANDLE, DWORD]
    kernel32.EscapeCommFunction.restype = BOOL

    setupapi.SetupDiGetClassDevsW.argtypes = [
        POINTER(GUID), LPCWSTR, HANDLE, DWORD]
    setupapi.SetupDiGetClassDevsW.restype = HANDLE
    setupapi.SetupDiDestroyDeviceInfoList.argtypes = [HANDLE]
    setupapi.SetupDiDestroyDeviceInfoList.restype = BOOL
    setupapi.SetupDiEnumDeviceInfo.argtypes = [
        HANDLE, DWORD, POINTER(SP_DEVINFO_DATA)]
    setupapi.SetupDiEnumDeviceInfo.restype = BOOL
    setupapi.SetupDiGetDeviceRegistryPropertyW.argtypes = [
        HANDLE, POINTER(SP_DEVINFO_DATA), DWORD, POINTER(DWORD),
        c_void_p, DWORD, POINTER(DWORD)]
    setupapi.SetupDiGetDeviceRegistryPropertyW.restype = BOOL
    setupapi.SetupDiOpenDevRegKey.argtypes = [
        HANDLE, POINTER(SP_DEVINFO_DATA), DWORD, DWORD, DWORD, DWORD]
    setupapi.SetupDiOpenDevRegKey.restype = HANDLE

    advapi32.RegQueryValueExW.argtypes = [
        HANDLE, LPCWSTR, c_void_p, POINTER(DWORD), c_void_p, POINTER(DWORD)]
    advapi32.RegQueryValueExW.restype = ctypes.c_long
    advapi32.RegCloseKey.argtypes = [HANDLE]
    advapi32.RegCloseKey.restype = ctypes.c_long

    _PORT_CLASS_GUID = GUID(
        0x4D36E978, 0xE325, 0x11CE,
        (BYTE * 8)(0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18))

    def _reg_port_name(hdev, info) -> str | None:
        hkey = setupapi.SetupDiOpenDevRegKey(
            hdev, byref(info), DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ)
        if not hkey or hkey == INVALID_HANDLE_VALUE:
            return None
        try:
            buf = create_unicode_buffer(128)
            size = DWORD(256)
            kind = DWORD()
            rc = advapi32.RegQueryValueExW(
                hkey, "PortName", None, byref(kind),
                ctypes.cast(buf, c_void_p), byref(size))
            if rc == 0 and kind.value == REG_SZ:
                return buf.value.strip() or None
        finally:
            advapi32.RegCloseKey(hkey)
        return None

    def _win_list_ports() -> list[tuple[str, str, str]]:
        """SetupAPI 枚举端口类，返回 (COMx, vid:pid, 描述)。"""
        found: list[tuple[str, str, str]] = []
        hdev = setupapi.SetupDiGetClassDevsW(
            byref(_PORT_CLASS_GUID), None, None, DIGCF_PRESENT)
        if not hdev or hdev == INVALID_HANDLE_VALUE:
            return _win_registry_ports()
        try:
            info = SP_DEVINFO_DATA()
            info.cbSize = ctypes.sizeof(SP_DEVINFO_DATA)
            index = 0
            while setupapi.SetupDiEnumDeviceInfo(hdev, index, byref(info)):
                index += 1
                port = _reg_port_name(hdev, info)
                if not port:
                    continue
                hw_buf = create_string_buffer(2048)
                required = DWORD()
                vid = pid = None
                hardware = ""
                if setupapi.SetupDiGetDeviceRegistryPropertyW(
                        hdev, byref(info), SPDRP_HARDWAREID, None,
                        hw_buf, len(hw_buf), byref(required)):
                    raw = hw_buf.raw[:required.value]
                    hardware = raw.decode("utf-16-le", "ignore")
                    match = re.search(
                        r"VID_([0-9A-Fa-f]{4})&PID_([0-9A-Fa-f]{4})",
                        hardware)
                    if match:
                        vid = int(match.group(1), 16)
                        pid = int(match.group(2), 16)
                friendly = ""
                fn_buf = create_unicode_buffer(256)
                if setupapi.SetupDiGetDeviceRegistryPropertyW(
                        hdev, byref(info), SPDRP_FRIENDLYNAME, None,
                        ctypes.cast(fn_buf, c_void_p),
                        ctypes.sizeof(fn_buf), byref(required)):
                    friendly = fn_buf.value
                if (vid, pid) == (_USB_VID_INT, _USB_PID_INT):
                    desc = "USBPods S31（控制台）"
                elif (vid, pid) == (0x303A, 0x1001):
                    desc = "Espressif USB Serial/JTAG（调试口）"
                elif "USBPods" in friendly:
                    desc = "USBPods S31（控制台）"
                else:
                    desc = ""
                found.append((port, _ids(vid, pid), desc))
        finally:
            setupapi.SetupDiDestroyDeviceInfoList(hdev)
        if found:
            return found
        return _win_registry_ports()

    def _win_registry_ports() -> list[tuple[str, str, str]]:
        """SetupAPI 失败时退回 SERIALCOMM 列表；不能识别 VID/PID。"""
        try:
            import winreg
            key = winreg.OpenKey(
                winreg.HKEY_LOCAL_MACHINE,
                r"HARDWARE\DEVICEMAP\SERIALCOMM")
        except OSError:
            return []
        result: list[tuple[str, str, str]] = []
        try:
            i = 0
            while True:
                try:
                    _name, value, _kind = winreg.EnumValue(key, i)
                except OSError:
                    break
                i += 1
                if value:
                    result.append((str(value), "----:----", ""))
        finally:
            winreg.CloseKey(key)
        return result


# ==========================================================================
# 串口发现（对外）
# ==========================================================================

def list_ports() -> list[tuple[str, str, str]]:
    """返回 (设备名, vid:pid, 描述)。Windows 上设备名是 COMx。"""
    if IS_WINDOWS:
        try:
            return _win_list_ports()
        except Exception:
            return []
    return _linux_list_ports()


def _stable_path(device: str) -> str | None:
    """Linux: return the /dev/serial/by-id symlink for a tty, if any."""
    if not IS_LINUX:
        return None
    target = os.path.realpath(device)
    for link in sorted(glob.glob("/dev/serial/by-id/*")):
        try:
            if os.path.realpath(link) == target:
                return link
        except OSError:
            pass
    return None


def list_port_info() -> list[dict]:
    """Ports with role and access information for the UI selector."""
    result = []
    for device, ids, desc in list_ports():
        if ids == f"{USB_VID}:{USB_PID}" or "USBPods S31" in desc:
            role = "control"
        elif ids == "303a:1001" or "Espressif USB JTAG" in desc:
            role = "debug"
        else:
            role = "unknown"
        accessible = None
        if IS_LINUX:
            accessible = os.path.exists(device) and os.access(device, os.R_OK | os.W_OK)
        result.append({
            "device": device,
            "id": ids,
            "desc": desc,
            "role": role,
            "accessible": accessible,
            "stable": _stable_path(device),
        })
    return result


def discover_port() -> str | None:
    ports = list_ports()
    for device, ids, desc in ports:
        if ids == f"{USB_VID}:{USB_PID}" or "USBPods S31" in desc:
            # Prefer the /dev/serial/by-id symlink on Linux: it survives
            # ACM renumbering after a reboot/reflash.  On Windows (and
            # when no symlink exists) fall back to the device path.
            return _stable_path(device) or device
    # SetupAPI 失败时至少别把调试口当成产品口；多个未知 COM 口时不猜。
    unknown = [device for device, ids, desc in ports
               if "Espressif" not in desc and ids == "----:----"]
    if IS_WINDOWS and len(unknown) == 1:
        return unknown[0]
    return None


# ==========================================================================
# 串口读写
# ==========================================================================

class SerialPort:
    """阻塞写 + 后台读线程；每个换行切一行放进 queue。"""

    def __init__(self, port: str, lines: "queue.Queue[str|None]"):
        self.port = port
        self.lines = lines
        self.fd: int | None = None
        self._handle = None
        self.lock = threading.Lock()
        self.running = False
        self.error: str | None = None
        self.thread: threading.Thread | None = None

    # ---- 打开 ----
    def open(self) -> bool:
        if IS_WINDOWS:
            return self._open_windows()
        if not IS_LINUX:
            self.error = "不支持的平台（仅 Linux / Windows）"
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
                fd, termios.TIOCMBIS,
                struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS))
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
        self.thread = threading.Thread(
            target=self._reader_fd, name="web-serial-rx", daemon=True)
        self.thread.start()
        return True

    def _open_windows(self) -> bool:  # pragma: no cover - Windows only
        path = self.port
        if not path.startswith("\\\\"):
            path = "\\\\.\\" + path.lstrip("\\")
        handle = kernel32.CreateFileW(
            path, GENERIC_READ | GENERIC_WRITE, 0, None,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, None)
        if not handle or handle == INVALID_HANDLE_VALUE:
            err = ctypes.get_last_error()
            self.error = f"打开 {self.port} 失败（Win32 错误 {err}）"
            return False
        try:
            dcb = DCB()
            dcb.DCBlength = ctypes.sizeof(DCB)
            if not kernel32.GetCommState(handle, byref(dcb)):
                raise OSError("GetCommState 失败")
            dcb.BaudRate = 115200
            dcb.ByteSize = 8
            dcb.Parity = NOPARITY
            dcb.StopBits = ONESTOPBIT
            dcb.fBinary = 1
            dcb.fDtrControl = DTR_CONTROL_ENABLE
            dcb.fRtsControl = RTS_CONTROL_ENABLE
            dcb.fOutxCtsFlow = 0
            dcb.fOutxDsrFlow = 0
            dcb.fOutX = 0
            dcb.fInX = 0
            dcb.fAbortOnError = 0
            if not kernel32.SetCommState(handle, byref(dcb)):
                raise OSError("SetCommState 失败")
            timeouts = COMMTIMEOUTS()
            timeouts.ReadIntervalTimeout = MAXDWORD
            timeouts.ReadTotalTimeoutMultiplier = 0
            timeouts.ReadTotalTimeoutConstant = 200
            timeouts.WriteTotalTimeoutMultiplier = 0
            timeouts.WriteTotalTimeoutConstant = 1000
            if not kernel32.SetCommTimeouts(handle, byref(timeouts)):
                raise OSError("SetCommTimeouts 失败")
            kernel32.PurgeComm(handle, 0x0004 | 0x0008)  # RX/TX clear
        except OSError as exc:
            kernel32.CloseHandle(handle)
            self.error = str(exc)
            return False
        time.sleep(0.25)
        self._handle = handle
        self.error = None
        self.running = True
        self.thread = threading.Thread(
            target=self._reader_win32, name="web-serial-rx", daemon=True)
        self.thread.start()
        return True

    # ---- 关闭 ----
    def close(self) -> None:
        self.running = False
        if self.fd is not None:
            # Linux：先关 fd 让 select 立即返回，再等读线程退出。
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fd = None
        thread = self.thread
        if thread is not None and thread.is_alive():
            thread.join(timeout=1.0)
        self.thread = None
        if self._handle is not None:
            # Windows：ReadFile 有 200 ms 超时，等读线程退出后再关句柄，
            # 避免在 pending I/O 上直接 CloseHandle。
            try:
                kernel32.CloseHandle(self._handle)
            except Exception:
                pass
            self._handle = None

    # ---- 写 ----
    def write(self, text: str) -> bool:
        data = (text + "\n").encode("utf-8")
        if self._handle is not None:
            return self._write_win32(data)
        fd = self.fd
        if fd is None:
            self.error = "串口未打开"
            return False
        try:
            with self.lock:
                view = memoryview(data)
                deadline = time.monotonic() + 1.0
                while view:
                    try:
                        written = os.write(fd, view)
                    except BlockingIOError:
                        remaining = deadline - time.monotonic()
                        if remaining <= 0:
                            self.error = "串口写超时"
                            return False
                        select.select([], [fd], [], min(remaining, 0.05))
                        continue
                    if written <= 0:
                        self.error = "串口写失败"
                        return False
                    view = view[written:]
            return True
        except OSError as exc:
            self.error = str(exc)
            return False

    def _write_win32(self, data: bytes) -> bool:  # pragma: no cover
        written = DWORD()
        try:
            with self.lock:
                buf = create_string_buffer(data)
                if not kernel32.WriteFile(
                        self._handle, ctypes.cast(buf, c_void_p), len(data),
                        byref(written), None):
                    self.error = f"WriteFile 失败（Win32 错误 {ctypes.get_last_error()}）"
                    return False
        except Exception as exc:
            self.error = str(exc)
            return False
        return written.value == len(data)

    # ---- 读 ----
    @staticmethod
    def _feed(buf: bytes, lines: "queue.Queue[str|None]") -> bytes:
        while b"\n" in buf:
            raw, buf = buf.split(b"\n", 1)
            lines.put(raw.rstrip(b"\r").decode("utf-8", "replace"))
        return buf

    def _reader_fd(self) -> None:
        buf = b""
        while self.running:
            # close() may set self.fd to None while this thread is waking up.
            # Keep a local fd so select()/os.read() never receive None.
            fd = self.fd
            if fd is None:
                break
            try:
                ready, _, _ = select.select([fd], [], [], 0.2)
            except (OSError, ValueError):
                break
            if not ready:
                continue
            try:
                chunk = os.read(fd, 8192)
            except BlockingIOError:
                continue
            except OSError as exc:
                if self.running:
                    self.error = str(exc)
                break
            if not chunk:
                if self.running:
                    self.error = "设备已关闭"
                break
            buf = self._feed(buf + chunk, self.lines)
        self.running = False
        self.lines.put(None)

    def _reader_win32(self) -> None:  # pragma: no cover - Windows only
        buf = b""
        chunk = create_string_buffer(8192)
        read = DWORD()
        while self.running:
            handle = self._handle
            if handle is None:
                break
            try:
                ok = kernel32.ReadFile(
                    handle, ctypes.cast(chunk, c_void_p),
                    len(chunk), byref(read), None)
            except Exception as exc:
                if self.running:
                    self.error = str(exc)
                break
            if not ok:
                if self.running:
                    self.error = (
                        f"ReadFile 失败（Win32 错误 {ctypes.get_last_error()}）")
                break
            if read.value:
                buf = self._feed(buf + chunk.raw[:read.value], self.lines)
        self.running = False
        self.lines.put(None)
