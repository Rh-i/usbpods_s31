#!/usr/bin/env python3
"""Detect an attached ESP32-S31 module and write hw_profile.json.

The JSON is consumed by the top-level CMakeLists.txt. It is a local,
git-ignored build input; it does not modify sdkconfig.defaults.

Examples:
    python3 user/tools/hw_detect.py --port /dev/serial/by-id/usb-Espressif_USB_JTAG_...
    python3 user/tools/hw_detect.py --profile N32R16V
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PROFILES = {
    "N16R32": {"flash_mb": 16, "psram_mb": 32},
    "N32R16V": {"flash_mb": 32, "psram_mb": 16},
}


def vscode_port() -> str | None:
    """Fall back to the ESP-IDF extension's local idf.port setting."""
    settings = ROOT / ".vscode" / "settings.json"
    try:
        data = json.loads(settings.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    port = data.get("idf.port")
    if isinstance(port, str) and port not in ("", "detect"):
        # .vscode/settings.json 里的端口可能已过期；Linux 上确认设备
        # 仍存在才采用，否则让 esptool 自动探测。
        if os.name == "nt" or os.path.exists(port):
            return port
    return None


def esptool_python() -> str:
    """Prefer the ESP-IDF virtualenv Python so `-m esptool` is available."""
    env_py = os.environ.get("IDF_PYTHON_ENV_PATH")
    if env_py:
        if os.name == "nt":
            candidate = Path(env_py) / "Scripts" / "python.exe"
        else:
            candidate = Path(env_py) / "bin" / "python"
        if candidate.exists():
            return str(candidate)
    return sys.executable


def detect(port: str | None, baud: int) -> dict:
    cmd = [
        esptool_python(), "-m", "esptool",
        "--chip", "esp32s31",
        "--baud", str(baud),
    ]
    if port:
        cmd += ["--port", port]
    cmd += ["--before", "default-reset", "--after", "hard-reset", "flash-id"]

    proc = subprocess.run(cmd, text=True, capture_output=True)
    output = (proc.stdout or "") + (proc.stderr or "")
    if proc.returncode != 0:
        raise RuntimeError(
            "esptool flash-id failed. Connect the board and pass --port, "
            "or use --profile N16R32|N32R16V.\n"
            "If esptool is only installed in the ESP-IDF venv, run "
            "`. user/tools/env/env_idf.sh` first.\n" + output
        )

    chip = re.search(r"Chip type:\s*(\S+)", output)
    flash = re.search(r"Detected flash size:\s*(\d+)\s*MB", output, re.I)
    psram = re.search(r"Embedded PSRAM\s+(\d+)\s*MB", output, re.I)
    if not flash:
        raise RuntimeError("Could not parse the flash size from esptool output:\n" + output)

    flash_mb = int(flash.group(1))
    psram_mb = int(psram.group(1)) if psram else None
    if psram_mb is None and chip:
        # Some modules report only the part number (N16R32, etc.).
        name = re.search(r"N(\d+)R(\d+)", chip.group(1))
        if name:
            flash_mb = int(name.group(1))
            psram_mb = int(name.group(2))
    if psram_mb is None:
        raise RuntimeError("Could not determine the PSRAM size:\n" + output)

    profile = next(
        (name for name, p in PROFILES.items()
         if p["flash_mb"] == flash_mb and p["psram_mb"] == psram_mb),
        f"custom-{flash_mb}MB-flash-{psram_mb}MB-psram",
    )
    return {
        "schema": 1,
        "chip": "esp32s31",
        "chip_type": chip.group(1) if chip else "",
        "profile": profile,
        "flash_mb": flash_mb,
        "psram_mb": psram_mb,
        "psram_mode": "oct",
        "detected_by": "esptool flash-id",
        "port": port or "",
        "detected_at_utc": datetime.now(timezone.utc).isoformat(timespec="seconds"),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--port",
        default=os.environ.get("ESPPORT") or None,
        help="serial port (default: ESPPORT, idf.port, or esptool auto-detect)",
    )
    parser.add_argument("--baud", type=int, default=460800)
    parser.add_argument(
        "--profile",
        choices=sorted(PROFILES),
        help="skip hardware detection and select a known module",
    )
    parser.add_argument("--output", type=Path, default=ROOT / "user" / "config" / "hw_profile.json")
    args = parser.parse_args()

    if args.profile:
        p = PROFILES[args.profile]
        data = {
            "schema": 1,
            "chip": "esp32s31",
            "chip_type": "",
            "profile": args.profile,
            "flash_mb": p["flash_mb"],
            "psram_mb": p["psram_mb"],
            "psram_mode": "oct",
            "detected_by": "user profile",
            "port": args.port or "",
            "detected_at_utc": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        }
    else:
        data = detect(args.port or vscode_port(), args.baud)

    args.output.parent.mkdir(parents=True, exist_ok=True)
    tmp = args.output.with_suffix(args.output.suffix + ".tmp")
    tmp.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    tmp.replace(args.output)
    print(
        f"wrote {args.output}: profile={data['profile']} "
        f"flash={data['flash_mb']}MB psram={data['psram_mb']}MB {data['psram_mode']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
