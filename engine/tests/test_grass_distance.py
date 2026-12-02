# Copyright (C) 2026 Sacrappy

"""The Grass distance row (gpu/vk/vk_menu.cpp), the reach it gives (gpu/vk/vk_draw.cpp grass_reach) and the patch of the scene
buffer (gpu/vk/grass_distance.h, ported from Longshot) agree: as many labels as values and reaches, the game's own at 1x and the
default, the reaches rising, the patched buffer never the memo's (no game, no GPU).

    python -I -B tests/test_grass_distance.py [--cxx g++]
"""
import argparse
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
VK = ROOT / "gpu" / "vk"


def need(ok, what):
    if not ok:
        raise SystemExit("FAIL: " + what)


def check_sources():
    menu = (VK / "vk_menu.cpp").read_text(encoding="utf-8").replace("\r\n", "\n")
    draw = (VK / "vk_draw.cpp").read_text(encoding="utf-8").replace("\r\n", "\n")
    header = (VK / "vk_menu.h").read_text(encoding="utf-8").replace("\r\n", "\n")
    row = re.search(r'\{TAB_GRAPHICS, "Grass distance", &opts\.grass_distance, (\d+), (\d+), 1, tx_grass_distance,.*?'
                    r'hn_grass_distance, false, true\},', menu, re.S)
    need(row, "no Grass distance row (not a restart row, exempt from the presets)")
    lo, hi = int(row.group(1)), int(row.group(2))
    labels = re.search(r'const char\* tx_grass_distance\(int v\) \{\s*static const char\* t\[\] = \{([^}]*)\}', menu)
    reaches = re.search(r'float grass_reach\(\) \{.*?static const float times\[\] = \{([^}]*)\}', draw, re.S)
    need(labels and reaches, "tx_grass_distance or grass_reach's table")
    names = re.findall(r'"([^"]*)"', labels.group(1))
    times = [float(x.strip().rstrip("f")) for x in reaches.group(1).split(",")]
    need(lo == 0 and hi + 1 == len(names) == len(times), "labels, values and reaches agree")
    need(times == sorted(times) and len(set(times)) == len(times), "the reaches rise")
    need(times[:3] == [0.25, 0.5, 0.75] and times[3:] == [1.0, 2.0, 3.0, 4.0], "1/4, 1/2, 3/4, the game's, 2x, 3x, 4x")
    default = int(re.search(r"int grass_distance = (\d+);", header).group(1))
    need(times[default] == 1.0 and names[default] == "Game's", "the default is the game's own reach")
    need("int menu_grass_distance()" in header and "menu_grass_distance() { return std::atomic_ref<int>(opts.grass_distance)" in menu,
         "the replay threads read the row through menu_grass_distance")
    # the patched copy: no memo, taken for the scene buffer's slot, both builds know the program
    need("&& !grass && u.addr < (1ull << 40)" in draw, "uniform_range: the memo is not asked for a patched buffer")
    need("if (grass && stream_reserve(n, align))" in draw and "grass_patch(ub_prog_key, index, cur->mapped + at, n, reach," in draw,
         "uniform_range makes the patched copy")
    need(draw.count("ub_prog_key = p.key;") == 2, "build_descriptors and rebuild_uniform_slots name the program")
    need('#include "grass_distance.h"' in draw, "vk_draw.cpp includes grass_distance.h")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    check_sources()
    with tempfile.TemporaryDirectory(prefix="grass-") as tmp:
        exe = Path(tmp) / "grass-test"
        subprocess.run([args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", str(ROOT / "tests/test_grass_distance.cpp"),
                        "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
