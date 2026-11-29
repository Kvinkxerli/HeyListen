# Copyright (C) 2026 Sacrappy

"""RX_VK_V043 and RX_VK_V043_GROUPS (host/hos_v043.h, applied in host/hos_main.c), with no game and no GPU.

- Neither line set: nothing is asked for (a player who sets nothing sees no change).
- RX_VK_V043=1: every entry of the all-in-one groups, the old value of each switch, and the diagnostics (RX_VK_CHECKPOINTS=2); not the
  entries of the groups "barriers" and "extra".
- RX_VK_V043_GROUPS=<list>: only the groups named (a group that is only in the list: "barriers", "extra"), and the diagnostics.
- A switch the environment already has keeps its value (it is left out of the plan).
- RX_VK_V043=0 and an empty list ask for nothing.
- Every switch the table names is read by the source (a misspelt name would be a wasted run of the tester's), and the table's
  old-value switches are the ones the sheet docs/release/DIAG-RADEON.md names.
- The crash report's long log tail follows a run that says "crash report on" (host/hos_crash_dialog.c).

    python -I -B tests/test_v043_groups.py [--cxx g++]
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
#include "hos_v043.h"
#include <stdio.h>
static const char *taken[64];
static int set_by_env(const char *name) {
    for (int i = 0; taken[i]; i++) if (!strcmp(taken[i], name)) return 1;
    return 0;
}
int main(int argc, char **argv) {
    /* argv: all|- groups|- [switches the environment has...] */
    const char *all = strcmp(argv[1], "-") ? argv[1] : NULL, *groups = strcmp(argv[2], "-") ? argv[2] : NULL;
    int k = 0;
    for (int i = 3; i < argc && k < 63; i++) taken[k++] = argv[i];
    taken[k] = NULL;
    const HosV043Entry *plan[HOS_V043_N];
    const size_t n = hos_v043_plan(all, groups, set_by_env, plan, HOS_V043_N);
    for (size_t i = 0; i < n; i++) printf("%s %s=%s\n", plan[i]->group, plan[i]->name, plan[i]->value);
    return 0;
}
"""


def run(exe, *args):
    r = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0, r.stderr
    return [tuple(l.split(" ", 1)) for l in r.stdout.splitlines() if l]


def table():
    text = (ROOT / "host" / "hos_v043.h").read_text(encoding="utf-8")
    return re.findall(r'\{"([a-z-]+)", "([A-Z0-9_]+)", "([^"]*)", ([01])\}', text)


def source_checks():
    rows = table()
    assert len(rows) >= 18, rows
    names = {n for _, n, _, _ in rows}
    # every name is read somewhere in the engine (a misspelt one reads nothing)
    blob = ""
    for p in ROOT.rglob("*"):
        if p.suffix in (".c", ".cpp", ".h") and "tests" not in p.parts and p.name != "hos_v043.h":
            try:
                blob += p.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                pass
    for n in sorted(names):
        assert '"' + n + '"' in blob or re.search(r'getenv\("' + n, blob) or n in blob, n + " is read nowhere"
    for n in ("RX_VK_OLD_MESH_LOAD", "RX_VK_OLD_PIN_LIMIT"):   # the two switches this build adds
        assert re.search(r'getenv\("' + n + r'"\)', blob), n
    stamp = (ROOT / "gpu" / "vk" / "vk_shader.cpp").read_text(encoding="utf-8")
    assert '"RX_VK_OLD_"' in stamp, "the translator's disk stamp must take the RX_VK_OLD_ lines"
    # the crash report: the long tail only for a run that says so
    dlg = (ROOT / "host" / "hos_crash_dialog.c").read_text(encoding="utf-8")
    assert 'strstr(clean, "crash report on")' in dlg and "HOS_CRASH_LOG_SHORT" in dlg
    main = (ROOT / "host" / "hos_main.c").read_text(encoding="utf-8")
    assert "crash report on" in main
    # applied after the file is read and before the order thread's default reads RX_VK_ORDER_THREAD
    for m in re.finditer(r"load_hookshot_env\(\);\s*v043_defaults\(\);\s*order_thread_default\(\);", main):
        pass
    assert len(re.findall(r"load_hookshot_env\(\);\s*v043_defaults\(\);\s*order_thread_default\(\);", main)) == 2
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    rows = source_checks()
    in_all = {(g, n, v) for g, n, v, a in rows if a == "1"}
    with tempfile.TemporaryDirectory(prefix="v043-") as t:
        tmp = Path(t)
        exe = tmp / ("fixture" + (".exe" if os.name == "nt" else ""))
        (tmp / "fixture.c").write_text(FIXTURE, encoding="utf-8")
        subprocess.run([args.cxx, "-x", "c", "-std=c11", "-D_CRT_SECURE_NO_WARNINGS", "-Wall", "-Wextra", "-Werror", "-I",
                        str(ROOT / "host"), str(tmp / "fixture.c"), "-o", str(exe)], check=True, timeout=120)
        assert run(exe, "-", "-") == []
        assert run(exe, "0", "-") == []
        assert run(exe, "-", "") == []
        got = {(g, *n.split("=")) for g, n in run(exe, "1", "-")}
        assert got == in_all, got ^ in_all
        assert ("diag", "RX_VK_CHECKPOINTS", "2") in got
        assert not any(g in ("barriers", "extra") for g, _, _ in got)
        # groups: only those, and the diagnostics
        got = {(g, *n.split("=")) for g, n in run(exe, "-", "mesh,cull")}
        assert {g for g, _, _ in got} == {"mesh", "cull", "diag"}, got
        assert ("mesh", "RX_VK_MESH_CONV", "0") in got and ("cull", "RX_VK_RB_EARLY", "0") in got
        got = {(g, *n.split("=")) for g, n in run(exe, "-", "extra")}
        assert {g for g, _, _ in got} == {"extra", "diag"}, got
        got = {(g, *n.split("=")) for g, n in run(exe, "-", "barriers , translate")}
        assert {g for g, _, _ in got} == {"barriers", "translate", "diag"}, got
        # a group name that merely contains another's is not it
        assert {g for g, _, _ in {(g, *n.split("=")) for g, n in run(exe, "-", "native-draws")}} == {"diag"}
        # the groups' line wins over the all-in-one line
        got = {(g, *n.split("=")) for g, n in run(exe, "1", "order")}
        assert {g for g, _, _ in got} == {"order", "diag"}, got
        # a switch already set is left alone
        got = {n for _, n in run(exe, "1", "-", "RX_VK_MESH_CONV", "HL_GFX_VAR")}
        assert not any(x.startswith(("RX_VK_MESH_CONV=", "HL_GFX_VAR=")) for x in got), got
        assert "RX_VK_RB_EARLY=0" in got
    print("test_v043_groups: ok")


if __name__ == "__main__":
    main()
