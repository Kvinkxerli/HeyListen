# Copyright (C) 2026 Sacrappy

"""The ground for co-op modules: the call bridge (host/hl_guest.h) and the function wraps (host/hl_wrap.c, host/hl_wrap.h,
nx2/hl_gates.py HL_WRAP_HOOK).

The bridge and the registry are compiled as they are (copies of the real files) over a fake guest (tests/hl_coop_ground_test.c):
ranges (heap and main, the end that cuts, a range that wraps), reads and writes (a write marks the GPU mirror, a refused one marks
and touches nothing), a guest call (the Ctx as it was, the arguments, the stack, no function there, more than eight arguments).
The head the lift writes (hl_gates.apply_lift) is put in a made-up lifted function and compiled with them: nothing registered
the body as it was; a before that changes the arguments, an after that changes the result; the second entry of the head passes
the hook (the body runs once a call) and a recursive call of the game is wrapped too; a full table, a taken address and a bad
address refused. A second run with HL_WRAP_TEST=1: the proof registers itself, counts, finds no difference, logs its lines.
The hook: idempotent, hash unchanged, taken out when the tree stops asking; the host asks for the proof's address.

python -I -B tests/test_coop_ground.py
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "nx2"))
import hl_gates  # noqa: E402

ADDR = "800219e0"
BODY = """void f_800219e0(Ctx *__restrict A64_NOESC c) {
    if (getter_mode) { uint32_t w = 0; hl_game_read(c->x[0] + 8, &w, 4); c->x[0] = w; return; }
    body_runs++; c->x[0] += 1;
    if (c->x[1]) { c->x[1]--; f_800219e0(c); }
}
"""
FAKE_HOS = """#ifndef HOS_H
#define HOS_H
#include <stdarg.h>
#include <stdint.h>
#define HOS_HEAP_BASE 0x1000000000ULL
#define A64_NOESC
typedef struct Ctx { uint64_t x[32]; uint64_t vreg[32][2]; } Ctx;
typedef void (*A64Fn)(Ctx *);
A64Fn a64_lookup(uint64_t fn);
extern uint8_t *fake_ptr(uint64_t a);
extern int marks;
extern uint64_t mark_a, mark_n;
#define A64_PTR(a) fake_ptr(a)
#define A64_MARK(a, n) (marks++, mark_a = (a), mark_n = (n))
void hos_log(const char *fmt, ...);
#endif
"""
FAKE_HOST = """#include "hos.h"
void hl_gate_declared(unsigned long long guest);
#define HL_WRAP_HOOK(addr, hash) \
    __attribute__((constructor)) static void hl_wrap_decl_##addr(void) { hl_gate_declared(0x##addr##ULL); } \
    extern const int hl_wrap_hook_##addr
"""


class CoopGround(unittest.TestCase):
    def test_fixture(self):
        compiler = shutil.which("gcc") or shutil.which("clang")
        if not compiler:
            self.skipTest("no C compiler")
        with tempfile.TemporaryDirectory(prefix="coop-ground-") as tmp:
            tmp = Path(tmp)
            for name in ("hl_guest.h", "hl_wrap.h", "hl_wrap.c"):
                shutil.copy(ROOT / "host" / name, tmp / name)
            (tmp / "hos.h").write_text(FAKE_HOS, encoding="utf-8")
            (tmp / "hl_host.h").write_text(FAKE_HOST, encoding="utf-8")
            hooked = hl_gates.apply_lift(BODY, ADDR, "wrap", ())
            self.assertIsNotNone(hooked)
            (tmp / "wrapped_fn.inc").write_text(hooked, encoding="utf-8")
            exe = tmp / "ground.exe"
            build = subprocess.run([compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-I", str(tmp),
                                    str(ROOT / "tests" / "hl_coop_ground_test.c"), str(tmp / "hl_wrap.c"), "-o", str(exe)],
                                   text=True, capture_output=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            env = {k: v for k, v in os.environ.items() if k != "HL_WRAP_TEST"}
            run = subprocess.run([str(exe)], text=True, capture_output=True, timeout=60, env=env)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all passed", run.stdout)
            env["HL_WRAP_TEST"] = "1"
            run = subprocess.run([str(exe), "proof"], text=True, capture_output=True, timeout=60, env=env)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all passed", run.stdout)
            env["HL_WRAP_TEST"] = "0"   # (anything but "1": the proof stays off)
            run = subprocess.run([str(exe)], text=True, capture_output=True, timeout=60, env=env)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_hook(self):
        out = hl_gates.apply_lift(BODY, ADDR, "wrap", ())
        self.assertIsNotNone(out)
        self.assertEqual(out.count("hl_wrap_enter(c, 0x%sULL, _w)" % ADDR), 1)
        self.assertTrue(out.startswith("void f_%s(Ctx *__restrict A64_NOESC c) {\n    { extern volatile int hl_wrap_active;" % ADDR))
        self.assertEqual(hl_gates.text_hash(out, ADDR), hl_gates.text_hash(BODY, ADDR))   # (the hash leaves the hook out)
        self.assertEqual(hl_gates.apply_lift(out, ADDR, "wrap", ()), out)                  # (hooked before: as it is)
        self.assertIsNone(hl_gates.apply_lift(BODY, "91000000", "wrap", ()))              # (no such function)
        self.assertIsNone(hl_gates.apply_lift(BODY, ADDR, "wrap", (1,)))                   # (no argument is asked for)
        out, _ = hl_gates.apply_text(out, {}, None, None, None)                            # (the tree stops asking: taken out)
        self.assertEqual(out, BODY)

    def test_host_asks_and_documents(self):
        got = hl_gates.wanted_lifts()
        self.assertEqual(got[ADDR][1:], ("wrap", ()))
        host = (ROOT / "host" / "hl_wrap.c").read_text(encoding="utf-8")
        self.assertIn('HL_WRAP_HOOK(%s, "%s")' % (ADDR, got[ADDR][0]), host)
        macro = (ROOT / "host" / "hl_host.h").read_text(encoding="utf-8").replace(chr(13) + chr(10), chr(10))
        self.assertIn("#define HL_WRAP_HOOK(addr, hash) " + chr(92) + chr(10), macro)   # (a real line continuation)
        main_c = (ROOT / "host" / "hos_main.c").read_text(encoding="utf-8")
        self.assertIn("hl_game_call(c, fn, sp, args, 3, ret)", main_c)               # (the First person option's call is the bridge's)
        sw = json.loads((ROOT / "docs" / "switches.json").read_text(encoding="utf-8"))
        rows = [r for r in (sw["switches"] if isinstance(sw, dict) else sw) if r["name"] == "HL_WRAP_TEST"]
        self.assertEqual(len(rows), 1)
        self.assertIn("host/hl_wrap.c", [f["path"] for f in rows[0]["files"]])


if __name__ == "__main__":
    unittest.main()
