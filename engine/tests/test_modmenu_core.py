# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""The Mods tab's core (gpu/vk/modmenu_core.h): the JSON reader on hostile input, the text reduction to printable ASCII, the row models of the
mod manager's answers, the argument list built for each action (a list, never a string), the progress lines.

python -I -B tests/test_modmenu_core.py [--cxx g++]
"""
import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cxx", default="g++")
    a = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "modmenu_core_test.exe"
        subprocess.run([a.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined" if a.cxx == "clang++-asan" else "-O1",
                        "-o", str(exe), str(ROOT / "tests" / "modmenu_core_test.cpp")], check=True)
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        if r.returncode:
            raise SystemExit("FAIL: modmenu_core_test: " + r.stderr.strip())


if __name__ == "__main__":
    main()
