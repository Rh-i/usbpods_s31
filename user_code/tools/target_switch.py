#!/usr/bin/env python3
"""Explicit, confirmed ESP-IDF target switch.

Normal builds are locked to esp32s31. This script is the only supported way
to change the effective target: it asks you to type the target name, writes
the git-ignored target_override.cmake, and runs `idf.py set-target`.

Run it in the VS Code ESP-IDF terminal (or any terminal with IDF_PATH set).
After it finishes, the extension's Build/Flash/Debug buttons use the new
target. Re-lock with: python3 user_code/tools/target_switch.py esp32s31
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LOCKED = "esp32s31"
OVERRIDE = ROOT / "target_override.cmake"


def idf_command() -> list[str]:
    idf = shutil.which("idf.py")
    if idf:
        return [idf]
    idf_path = os.environ.get("IDF_PATH")
    if not idf_path:
        sys.exit("IDF_PATH not set and idf.py not found; source the ESP-IDF environment")

    # Match the interpreter that the ESP-IDF environment's idf.py wrapper uses.
    # Using sys.executable is fragile: running this script as `python3` can make
    # CMake cache PYTHON=.../python3 while the wrapper uses .../python.
    env_python = os.environ.get("IDF_PYTHON_ENV_PATH")
    if env_python:
        python = Path(env_python) / "bin" / ("python.exe" if os.name == "nt" else "python")
        if python.exists():
            return [str(python), str(Path(idf_path) / "tools/idf.py")]
    return [sys.executable, str(Path(idf_path) / "tools/idf.py")]


def main() -> int:
    if len(sys.argv) != 2:
        sys.exit(f"usage: {sys.argv[0]} <target>   (locked: {LOCKED})")

    target = sys.argv[1].strip().lower()
    if not re.fullmatch(r"esp32[a-z0-9]*", target):
        sys.exit(f"invalid target name: {target}")

    print(f"locked target : {LOCKED}")
    print(f"requested     : {target}")
    if target != LOCKED:
        print("This writes target_override.cmake (gitignored).")
        print("idf.py set-target runs fullclean; then Build/Flash/Debug use the new target.")
        print(f"Re-lock with: python3 {sys.argv[0]} {LOCKED}")
    if input(f"Type '{target}' to confirm: ").strip().lower() != target:
        sys.exit("confirmation failed; nothing changed")

    previous = OVERRIDE.read_text(encoding="utf-8") if OVERRIDE.exists() else None

    if target == LOCKED:
        OVERRIDE.unlink(missing_ok=True)
    else:
        OVERRIDE.write_text(
            "# Created by user_code/tools/target_switch.py after explicit confirmation.\n"
            "# Gitignored. Delete this file or run target_switch.py esp32s31 to re-lock.\n"
            f'set(USBPODS_TARGET "{target}")\n',
            encoding="utf-8",
        )

    env = dict(os.environ)
    env.pop("IDF_TARGET", None)  # idf.py rejects env != -DIDF_TARGET
    try:
        subprocess.run(
            idf_command() + ["set-target", target],
            cwd=ROOT,
            env=env,
            check=True,
        )
    except subprocess.CalledProcessError:
        if previous is None:
            OVERRIDE.unlink(missing_ok=True)
        else:
            OVERRIDE.write_text(previous, encoding="utf-8")
        raise

    print(f"target is now {target}; the VS Code ESP-IDF Build/Flash/Debug buttons follow it.")
    print(f"re-lock: python3 {sys.argv[0]} {LOCKED}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
