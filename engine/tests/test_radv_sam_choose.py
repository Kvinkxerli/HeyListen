"""RADV_PERFTEST=nosam is set before Vulkan loads on Linux with an AMD card (host/hos_main.c radv_sam_choose).

With resizable BAR RADV puts its command streams in VRAM, and the replay thread writes every frame's commands there across
PCIe (suite cl42, RX 9070 XT: the replay thread 5.65 -> 5.37 ms a frame in Kokiri Forest). This cuts radv_sam_choose out of
hos_main.c, compiles it and runs it:
 - an AMD card and no RADV_PERFTEST: it is set to nosam, and said for the game's log;
 - RADV_PERFTEST the user set (any value): kept as it is, and said;
 - RX_VK_RADV_SAM=1: nothing set, and said;
 - no AMD card: nothing set, nothing said;
and checks it runs in the Linux main after hookshot_env.txt is read and before the window (SDL) may load Vulkan, and that
game_main says it again once its log is open. On Windows only the source is checked.
python -I -B tests/test_radv_sam_choose.py [--cxx g++]
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r"""
#include <cstdio>
#include <cstdlib>
#include <cstring>
static int hos_drm_has_amdgpu(const char *) { return getenv("TEST_AMDGPU") != nullptr; }
%s
int main() {
    radv_sam_choose();
    const char *v = getenv("RADV_PERFTEST");
    printf("RADV_PERFTEST=%%s\n", v ? v : "(unset)");
    printf("SAID=%%s\n", radv_sam_said);
    return 0;
}
"""


def function(source, signature):
    start = source.index(signature)
    first = source.index("{", start)
    depth, at = 1, first + 1
    while depth:
        depth += {"{": 1, "}": -1}.get(source[at], 0)
        at += 1
    return source[start:at]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    args = parser.parse_args()
    src = (ROOT / "host" / "hos_main.c").read_text(encoding="utf-8")
    if "static void radv_sam_choose(void) {" not in src:
        raise SystemExit("FAIL: host/hos_main.c has no radv_sam_choose: RADV keeps its command streams in VRAM")
    problems = []
    main_fn = src[src.rindex("int main(int argc, char **argv) {"):]
    if "radv_sam_choose();" not in main_fn:
        problems.append("the Linux main does not call radv_sam_choose")
    elif not (main_fn.index("load_hookshot_env();") < main_fn.index("radv_sam_choose();") < main_fn.index("hos_display_init()")):
        problems.append("radv_sam_choose runs before hookshot_env.txt is read or after the window may have loaded Vulkan")
    game = function(src, "static int game_main(int argc, char **argv) {")
    if "radv_sam_said" not in game or game.index("radv_sam_said") < game.index('hos_log("hookshot %s"'):
        problems.append("game_main does not say what radv_sam_choose did once its log is open")
    if sys.platform == "win32":
        if problems:
            raise SystemExit("FAIL:\n  " + "\n  ".join(problems))
        print("radv_sam_choose: Linux only (the source checked, the function not compiled)")
        return
    decl = "static char radv_sam_said[256];\n"
    with tempfile.TemporaryDirectory(prefix="radv-sam-") as folder:
        tmp = Path(folder)
        (tmp / "t.cpp").write_text(HARNESS % (decl + function(src, "static void radv_sam_choose(void) {")), encoding="utf-8")
        subprocess.run([args.cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-format-truncation", str(tmp / "t.cpp"),
                        "-o", str(tmp / "t")], check=True)
        base = {k: v for k, v in os.environ.items() if k not in ("RADV_PERFTEST", "RX_VK_RADV_SAM", "TEST_AMDGPU")}

        def run(**env):
            out = subprocess.run([str(tmp / "t")], env={**base, **env}, capture_output=True, text=True, check=True).stdout
            return dict(line.split("=", 1) for line in out.splitlines())

        r = run(TEST_AMDGPU="1")
        if r["RADV_PERFTEST"] != "nosam" or "RADV_PERFTEST=nosam" not in r["SAID"]:
            problems.append(f"an AMD card with no RADV_PERFTEST: {r}")
        r = run(TEST_AMDGPU="1", RADV_PERFTEST="gpl")
        if r["RADV_PERFTEST"] != "gpl" or "left as the user set it" not in r["SAID"]:
            problems.append(f"the user's RADV_PERFTEST=gpl was not kept: {r}")
        r = run(TEST_AMDGPU="1", RX_VK_RADV_SAM="1")
        if r["RADV_PERFTEST"] != "(unset)" or "RX_VK_RADV_SAM=1" not in r["SAID"]:
            problems.append(f"RX_VK_RADV_SAM=1 still set it: {r}")
        r = run(RX_VK_RADV_SAM="0", TEST_AMDGPU="1")
        if r["RADV_PERFTEST"] != "nosam":
            problems.append(f"RX_VK_RADV_SAM=0 did not set it: {r}")
        r = run()
        if r["RADV_PERFTEST"] != "(unset)" or r["SAID"]:
            problems.append(f"no AMD card, but something was set or said: {r}")
    if problems:
        raise SystemExit("FAIL:\n  " + "\n  ".join(problems))
    print("radv_sam_choose: nosam set on an AMD card, the user's RADV_PERFTEST and RX_VK_RADV_SAM=1 kept: ok")


if __name__ == "__main__":
    main()
