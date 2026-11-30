# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""The Mods tab's helper process and its state machine (gpu/vk/modmenu_proc.cpp, modmenu.cpp), driven as the menu drives them against a stand-in core
(tests/modmenu_stub_core.py): an argument list reaches the program element by element, the output cap, the time limit, the cancel, the progress lines,
nothing started before the tab is shown, every answer reduced to ASCII, the broken and oversize answers one plain line, the install flow with one file
and with several, a refused mod, a cancel during a download. Windows (the process layer's POSIX half is not built here).

python -I -B tests/test_modmenu_helper.py [--cxx clang++]
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cxx", default="g++")
    a = ap.parse_args()
    if os.name != "nt":
        print("modmenu helper: skipped (Windows only)")
        return
    with tempfile.TemporaryDirectory() as tmp:
        for name, sources, extra in (("proc", ["tests/modmenu_proc_test.cpp", "gpu/vk/modmenu_proc.cpp"], [sys.executable]),
                                     ("flow", ["tests/modmenu_flow_test.cpp", "gpu/vk/modmenu.cpp", "gpu/vk/modmenu_proc.cpp"],
                                      [sys.executable, str(ROOT / "tests" / "modmenu_stub_core.py"), tmp])):
            exe = Path(tmp) / (name + ".exe")
            subprocess.run([a.cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Wno-deprecated-declarations", "-Wno-unused-function", "-o", str(exe)] +
                           [str(ROOT / s) for s in sources], check=True)
            r = subprocess.run([str(exe)] + extra, capture_output=True, text=True, timeout=300)
            sys.stdout.write(r.stdout)
            if r.returncode:
                raise SystemExit("FAIL: modmenu %s: %s" % (name, r.stderr.strip()))


if __name__ == "__main__":
    main()
