# Copyright (C) 2026 Sacrappy

"""The pipeline cache file is bounded at the start (gpu/vk/pcache_bound.h, vk_draw.cpp pcache_init).

A cache file that grew to 1.2 GB (an RX 6600 after hours of play; 145 MB fresh) took one save in play 134 s, and the save's gate
(twice the cache and 4 GB more of free memory) could not open on a 16 GB PC before it. The driver's data cannot be trimmed or
written in parts, so the file is let go at the start when it has outgrown what a rebuild from the state list yields (3 times
the first start's size and 256 MB, or 1 GB / 3 GB on NVIDIA when no size was noted), and the gate wants 1 GB of spare, not 4,
for a small cache. This compiles tests/pcache_bound_test.cpp and checks the wiring in vk_draw.cpp.

python -I -B tests/test_pcache_bound.py [--cxx c++]
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
sys.path.insert(0, str(Path(__file__).resolve().parent))   # (tests/srccut.py: python -I leaves this folder off the path)
from srccut import block   # noqa: E402

RUN_ALL_ARGS = ["--cxx", "{cxx}"]

ROOT = Path(__file__).resolve().parents[1]


def check_sources():
    draw = (ROOT / "gpu" / "vk" / "vk_draw.cpp").read_text(encoding="utf-8")
    problems = []
    if '#include "pcache_bound.h"' not in draw:
        return ["vk_draw.cpp does not include pcache_bound.h"]
    init = block(draw, "void pcache_init() {")
    if init.index("pcache_bound_check(data)") > init.index("vkCreatePipelineCache"):
        problems.append("pcache_init lets the file go after the driver was given its data")
    if '".tmp"' not in init:
        problems.append("pcache_init leaves a cut save's temporary file")
    chk = block(draw, "void pcache_bound_check(std::vector<uint8_t>& data) {")
    for need in ("pcache_bound::limit_bytes(", "pcache_bound::too_big(", "remove(pcache_path.c_str())", 'getenv("RX_VK_PCACHE_MAX_MB")'):
        if need not in chk:
            problems.append("pcache_bound_check lacks " + need)
    fin = block(draw, "void precompile_finished(Pre* pre) {")
    if "pcache_note_base()" not in fin:
        problems.append("precompile_finished does not note the size of a start from nothing")
    gate = block(draw, "int pcache_play_save_gate(")
    if "pcache_bound::play_spare_mb(" not in gate:
        problems.append("the gate for a save in play does not size its spare by the cache")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    cxx = shutil.which(args.cxx)
    if not cxx:
        raise SystemExit("C++ compiler not found: " + args.cxx)
    problems = check_sources()
    with tempfile.TemporaryDirectory(prefix="pcache-bound-") as folder:
        exe = Path(folder) / "t"
        r = subprocess.run([cxx, "-std=c++17", "-O0", "-Wall", "-Wextra", "-Werror", str(ROOT / "tests" / "pcache_bound_test.cpp"),
                            "-o", str(exe)], capture_output=True, text=True, timeout=120)
        if r.returncode:
            raise SystemExit("FAIL: pcache_bound_test.cpp does not compile\n" + r.stdout + r.stderr)
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        print(r.stdout, end="")
        if r.returncode:
            problems.append("pcache_bound_test failed:\n" + r.stderr)
    if problems:
        raise SystemExit("FAIL:\n  " + "\n  ".join(problems))
    print("PASS: the pipeline cache file is bounded at the start; a small cache is saved in play with less room")


if __name__ == "__main__":
    main()
