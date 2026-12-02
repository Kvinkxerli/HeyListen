# Copyright (C) 2026 Sacrappy

"""A report carries the start of the log and its end (host/hos_logcut.h, host/hos_crash_dialog.c).

A report of a long run held only the newest lines of its log: the version and source line, "vk: device 0", "vk: driver", the
"env:" lines and often every "map:" line were gone. The crash report's log_tail now opens with the start-up block (up to the
first line of play), one line saying how many bytes lie between it and the newest lines, then the newest lines; the pasted report
has the start-up block in a section of its own. The map is also logged again once a minute (host/hos_main.c), so the newest lines
of any log name where the player was. This compiles tests/hos_logcut_test.c and checks the wiring.

python -I -B tests/test_logcut.py [--cc cc]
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

RUN_ALL_ARGS = ["--cc", "{cc}"]

ROOT = Path(__file__).resolve().parents[1]


def check_sources():
    problems = []
    dialog = (ROOT / "host" / "hos_crash_dialog.c").read_text(encoding="utf-8")
    if '#include "hos_logcut.h"' not in dialog:
        problems.append("hos_crash_dialog.c does not include hos_logcut.h")
    build = block(dialog, "static int build_report(const Shown *s, Buf *json, Buf *shown, const char **why) {")
    for need in ("hos_logcut_head_keep(", "hos_logcut_gap_lines(", "hos_logcut_gap_line(", "ex.head.at[i]"):
        if need not in build:
            problems.append("build_report lacks " + need)
    if build.index("ex.head.at[i]") > build.index("tail.at[i], limit"):
        problems.append("build_report puts the tail before the head")
    crash = block(dialog, "static int crash_lines(const Shown *s, Lines *tail, Lines *crash, char *lifted, size_t lifted_cap, Extras *ex) {")
    if "hos_logcut_play_started(line)" not in crash or "HOS_LOGCUT_HEAD_LINES" not in crash:
        problems.append("crash_lines does not collect the start-up block")
    text = block(dialog, "static char *report_text(const Report *in, size_t *len) {")
    if "The start of hookshot_log.txt" not in text or "hos_logcut_gap_line(" not in text:
        problems.append("the pasted report has no start-up block and gap line")
    main = (ROOT / "host" / "hos_main.c").read_text(encoding="utf-8")
    refresh = block(main, "static void oot_inventory_refresh(Ctx *c, int64_t now) {")
    if "map_repeat_next" not in refresh:
        problems.append("hos_main.c does not repeat the map line")
    header = (ROOT / "host" / "hos_crash_dialog.h").read_text(encoding="utf-8")
    if "HOS_CRASH_HEAD_BUDGET" not in header:
        problems.append("hos_crash_dialog.h has no budget for the head")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    args = parser.parse_args()
    cc = shutil.which(args.cc)
    if not cc:
        raise SystemExit("C compiler not found: " + args.cc)
    problems = check_sources()
    with tempfile.TemporaryDirectory(prefix="logcut-") as folder:
        exe = Path(folder) / "t"
        r = subprocess.run([cc, "-std=c11", "-O0", "-Wall", "-Wextra", "-Werror", str(ROOT / "tests" / "hos_logcut_test.c"), "-o", str(exe)],
                           capture_output=True, text=True, timeout=120)
        if r.returncode:
            raise SystemExit("FAIL: hos_logcut_test.c does not compile\n" + r.stdout + r.stderr)
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        print(r.stdout, end="")
        if r.returncode:
            problems.append("hos_logcut_test failed:\n" + r.stderr)
    if problems:
        raise SystemExit("FAIL:\n  " + "\n  ".join(problems))
    print("PASS: a report carries the start of the log, a line saying what was left out, and its end")


if __name__ == "__main__":
    main()
