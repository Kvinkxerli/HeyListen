# Copyright (C) 2026 Sacrappy

"""RX_VK_CHECKPOINTS_MASK and RX_VK_CHECKPOINTS_STAGE (gpu/vk/checkpoint_mask.h), the pure parsing and the kind classes, with no GPU:
- unset or empty: every kind, both stages; a letter that names no kind: invalid, and then every kind (a misspelt line writes all)
- each letter of "dcmu[]RrBklx" is its own bit; spaces and commas between letters are skipped; a letter twice is once
- every marker kind the engine sets (checkpoint(), checkpoint_mark(), diag_mark() calls in the sources) has a class, so no mask can
  silently leave a kind unreachable; a mesh draw is "m", a plain draw "d"
- the wiring: the gates in vk_draw.cpp, the stage in set_checkpoint, the start-up line, the sheet's step.

    python -I -B tests/test_checkpoint_mask.py [--cxx g++]
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

RUN_ALL_ARGS = ["--cxx", "{cxx}"]
ROOT = Path(__file__).resolve().parents[1]

FIXTURE = r"""
#include "checkpoint_mask.h"
#include <cstdio>
using namespace mkwvk::cpmask;
int main(int argc, char** argv) {
    // argv: mask <text|-> | stage <text|-> | class <kind> <mesh 0|1>
    const std::string what = argv[1];
    const char* t = argc > 2 && strcmp(argv[2], "-") ? argv[2] : nullptr;
    if (what == "mask") { uint32_t m; bool ok = parse_mask(t, &m); std::printf("%d %u %s\n", ok, m, letters_of(m).c_str()); }
    else if (what == "stage") { int s; bool ok = parse_stage(t, &s); std::printf("%d %d\n", ok, s); }
    else if (what == "class") { std::printf("%u\n", class_of(argv[2][0], argv[3][0] == '1')); }
    return 0;
}
"""


def run(exe, *args):
    r = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0, r.stderr
    return r.stdout.split()


def kinds_in_sources():
    kinds = set()
    src = ""
    for p in (ROOT / "gpu" / "vk").glob("*.cpp"):
        src += p.read_text(encoding="utf-8", errors="ignore")
    for m in re.finditer(r"checkpoint_mark\([^;]*?,\s*'(.)'", src):
        kinds.add(m.group(1))
    for m in re.finditer(r"diag_mark\(\w+,\s*'(.)'", src):
        kinds.add(m.group(1))
    for m in re.finditer(r"checkpoint\(cmd, \w+, (?:at \? )?'(.)'(?: : '(.)')?", src):
        kinds.update(x for x in m.groups() if x)
    return kinds


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="cpmask-") as t:
        tmp = Path(t)
        exe = tmp / ("fixture" + (".exe" if os.name == "nt" else ""))
        (tmp / "fixture.cpp").write_text(FIXTURE, encoding="utf-8")
        subprocess.run([args.cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "gpu" / "vk"), str(tmp / "fixture.cpp"),
                        "-o", str(exe)], check=True, timeout=120)
        ALL = 4095
        assert run(exe, "mask", "-") == ["1", str(ALL), "dcmu[]RrBklx"]
        assert run(exe, "mask", "") == ["1", str(ALL), "dcmu[]RrBklx"]
        assert run(exe, "mask", "dc")[:2] == ["1", "3"]
        assert run(exe, "mask", "c d")[:2] == ["1", "3"] and run(exe, "mask", "c,d,c")[:2] == ["1", "3"]
        assert run(exe, "mask", "m")[:2] == ["1", "4"]
        assert run(exe, "mask", "xl")[:2] == ["1", str(1024 + 2048)]
        assert run(exe, "mask", "[]")[:2] == ["1", "48"]
        assert run(exe, "mask", "Rr")[:2] == ["1", "192"]
        assert run(exe, "mask", "dcmu[]RrBklx")[:2] == ["1", str(ALL)]
        # a bad letter: invalid, every kind
        assert run(exe, "mask", "dz")[:2] == ["0", str(ALL)]
        assert run(exe, "mask", "D")[:2] == ["0", str(ALL)]
        # stages
        assert run(exe, "stage", "-") == ["1", "3"] and run(exe, "stage", "both") == ["1", "3"]
        assert run(exe, "stage", "top") == ["1", "1"] and run(exe, "stage", "bottom") == ["1", "2"]
        assert run(exe, "stage", "Top") == ["0", "3"] and run(exe, "stage", "middle") == ["0", "3"]
        # classes
        cls = lambda k, mesh="0": int(run(exe, "class", k, mesh)[0])
        assert cls("d") == 1 and cls("d", "1") == 4 and cls("c") == 2 and cls("i") == 2
        assert cls("y") == 4 and cls("s") == 4 and cls("p") == 4
        for k in "mbwhug":
            assert cls(k) == 8, k
        assert (cls("["), cls("]"), cls("R"), cls("r"), cls("B")) == (16, 32, 64, 128, 256)
        for k in "keaofq":
            assert cls(k) == 512, k
        for k in "lnA":
            assert cls(k) == 1024, k
        for k in "xv":
            assert cls(k) == 2048, k
        assert cls("?") == ALL
        # every kind the sources set is a known class (not the catch-all)
        kinds = kinds_in_sources()
        assert len(kinds) >= 20, kinds
        for k in sorted(kinds):
            assert cls(k) != ALL, "marker kind %r has no class in checkpoint_mask.h" % k
    # the wiring
    draw = (ROOT / "gpu" / "vk" / "vk_draw.cpp").read_text(encoding="utf-8")
    assert draw.count("checkpoint_kind_written(") >= 4, "draw, mark and diag marker gates"
    assert "checkpoint_kind_written(kind, p.mesh || p.fallback)" in draw
    assert "if (st & cpmask::kTop) vkCmdWriteBufferMarkerAMD(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT" in draw
    assert "if (st & cpmask::kBottom) vkCmdWriteBufferMarkerAMD(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT" in draw
    assert len(re.findall(r"marker_words\[2 \* \(?\w", draw)) == 4, "only marker_reached / marker_done read the words (two each)"
    assert draw.count("marker_reached(") >= 4 and draw.count("marker_done(") >= 3
    assert "checkpoint_mask_log();" in (ROOT / "gpu" / "vk" / "vk_main.cpp").read_text(encoding="utf-8")
    print("test_checkpoint_mask: ok")


if __name__ == "__main__":
    main()
