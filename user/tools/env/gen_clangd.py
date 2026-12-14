#!/usr/bin/env python3
"""生成仓库根目录的 .clangd（clangd 的 ESP-IDF 工具链适配）。

clangd 不能完整解析 ESP-IDF GCC 的 -f/-m、响应文件和 picolibc specs
参数；这个脚本从本机 ESP-IDF 工具链目录自动找出 picolibc 头文件路径，
写入 .clangd。不同开发者工具链版本不同，所以 .clangd 不提交仓库。

用法：
  python3 user/tools/env/gen_clangd.py
  IDF_TOOLS_PATH=/opt/esp/tools python3 user/tools/env/gen_clangd.py
"""

from __future__ import annotations

import glob
import os
import sys
from pathlib import Path


def find_picolibc(tools_root: Path) -> Path | None:
    pattern = str(
        tools_root
        / "tools"
        / "riscv32-esp-elf"
        / "*"
        / "riscv32-esp-elf"
        / "picolibc"
        / "riscv32-esp-elf"
    )
    candidates = [Path(p) for p in glob.glob(pattern) if (Path(p) / "sys-include").is_dir()]
    if not candidates:
        return None
    # 工具链目录名带日期/版本；排序取最新的一个。
    return sorted(candidates, key=lambda p: str(p))[-1]


def main(argv: list[str]) -> int:
    tools_root = Path(
        argv[1]
        if len(argv) > 1
        else os.environ.get("IDF_TOOLS_PATH", str(Path.home() / ".espressif"))
    )
    root = Path(__file__).resolve().parents[3]
    picolibc = find_picolibc(tools_root)
    if picolibc is None:
        print(
            f"未找到 riscv32-esp-elf picolibc（IDF_TOOLS_PATH={tools_root}）。\n"
            "先安装 ESP-IDF 6.1.x 工具链，或设置 IDF_TOOLS_PATH。",
            file=sys.stderr,
        )
        return 1

    includes = [picolibc / "sys-include", picolibc / "include"]
    cxx_root = picolibc / "include" / "c++"
    cxx_versions = sorted([p for p in cxx_root.glob("*") if p.is_dir()])
    if cxx_versions:
        cxx = cxx_versions[-1]
        includes += [cxx, cxx / "riscv32-esp-elf", cxx / "backward"]

    # GCC's own resource headers (float.h, stdarg.h, ...) are not part of
    # picolibc. clangd needs them explicitly when it does not query the
    # riscv32-esp-elf driver.
    sysroot = picolibc.parent.parent
    gcc_root = sysroot / "lib" / "gcc" / "riscv32-esp-elf"
    gcc_includes = sorted(p for p in gcc_root.glob("*/include") if p.is_dir())
    if gcc_includes:
        includes.append(gcc_includes[-1])
        fixed = gcc_includes[-1].parent / "include-fixed"
        if fixed.is_dir():
            includes.append(fixed)

    lines = [
        "# 由 user/tools/env/gen_clangd.py 自动生成；不要提交。",
        "# 重新生成：python3 user/tools/env/gen_clangd.py",
        "CompileFlags:",
        "  Remove: [-f*, -m*, \"@*\", \"-specs=*\"]",
        "  Add:",
        "    - -target",
        "    - riscv32-unknown-elf",
        "    - -march=rv32imac",
        "    - -mabi=ilp32",
    ]
    for path in includes:
        lines += ["    - -isystem", f"    - {path}"]

    out = root / ".clangd"
    out.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"已生成 {out}（工具链：{picolibc.parent.parent.name}）")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
