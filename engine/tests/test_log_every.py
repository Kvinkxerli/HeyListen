# Copyright (C) 2026 Sacrappy

"""A line logged for something counted thousands of times a second is bounded (gpu/vk/log_every.h, vk_memory.cpp).

"texture read with no capture of its own submission" counts pages a texture's re-upload read from guest memory where the recorded
submission's capture took none (memory_as_submitted): 11 million in an hour on an NVIDIA card, logged every 1024th, 570 to 690
lines in a log of 6 minutes. It is logged four times and then once a minute. This compiles tests/log_every_test.cpp and checks the wiring.

python -I -B tests/test_log_every.py [--cxx c++]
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
    text = (ROOT / "gpu" / "vk" / "vk_memory.cpp").read_text(encoding="utf-8")
    problems = []
    if '#include "log_every.h"' not in text:
        problems.append("vk_memory.cpp does not include log_every.h")
    fn = block(text, "const uint8_t* memory_as_submitted(uint64_t guest, const uint8_t* live, uint64_t n, std::vector<uint8_t>& scratch, bool first,")
    i = fn.index("texture read with no capture of its own submission")
    before = fn[:i]
    if "static LogEvery no_own_log(4, 60000);" not in before or "no_own_log.due(" not in before[-600:]:
        problems.append("the no-capture line is not bounded by LogEvery (4 first, then a minute)")
    if "seen % 1024" in before[-800:]:
        problems.append("the no-capture line is still logged every 1024th page")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    cxx = shutil.which(args.cxx)
    if not cxx:
        raise SystemExit("C++ compiler not found: " + args.cxx)
    problems = check_sources()
    with tempfile.TemporaryDirectory(prefix="log-every-") as folder:
        exe = Path(folder) / "t"
        r = subprocess.run([cxx, "-std=c++17", "-O0", "-Wall", "-Wextra", "-Werror", "-pthread", str(ROOT / "tests" / "log_every_test.cpp"),
                            "-o", str(exe)], capture_output=True, text=True, timeout=120)
        if r.returncode:
            raise SystemExit("FAIL: log_every_test.cpp does not compile\n" + r.stdout + r.stderr)
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        print(r.stdout, end="")
        if r.returncode:
            problems.append("log_every_test failed:\n" + r.stderr)
    if problems:
        raise SystemExit("FAIL:\n  " + "\n  ".join(problems))
    print("PASS: the no-capture line is logged 4 times, then once a minute")


if __name__ == "__main__":
    main()
