"""Navi's turn toward Link never finished above 120 fps, and a sign's or a chest's text waited for a 6 s timeout: the turn core
(f_808b5ff0) integrates with the frame's seconds and step and, under a step of about 0.5, stops short of its heading
(host/oot_high_fps.h oot_navi_turn, host/hl_high_fps.c hos_oot_navi_turn, nx2/hl_gates.py HL_NAVITURN_HOOK).

The rule (the header, compiled alone): at a cap of 60 (not timed), a whole step or more, and a step of 0, below 0 or NaN, the game's
call: runs with its arguments, the remainder cleared; a part of a step adds to the remainder, the core returns at once until a whole
step has built up and then runs with a whole step's arguments (1/60 s, step 1) keeping the rest; at 190 fps (0.31) it runs one
call in about 3 and the steps run add up to the time that passed; a long frame does not run a burst afterwards.

The hook: a made-up lifted function gets one line at its entry, hash unchanged, idempotent, taken out when the tree stops asking;
the host asks for the address with both lifts' hashes and has the switch HOS_FPS_NAVITURN (documented).

python -I -B tests/test_navi_turn.py
"""
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "nx2"))
import hl_gates  # noqa: E402

FIXTURE = r"""
#include "oot_high_fps.h"
#include <stdio.h>
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static int call(OotSoundGate *g, float seconds, float step, int timed, float *s_out, float *p_out) {
    uint32_t s = oot_float_bits(seconds), p = oot_float_bits(step);
    const int run = oot_navi_turn(g, &s, &p, timed);
    *s_out = oot_bits_float(s), *p_out = oot_bits_float(p);
    return run;
}

int main(void) {
    float s, p;
    {   /* a cap of 60: the game's call, whatever the step (and the remainder cleared) */
        OotSoundGate g = OOT_SOUND_GATE_INIT;
        g.part = 0.5f;
        CHECK(call(&g, 1.0f / 60, 1.0f, 0, &s, &p) && s == 1.0f / 60 && p == 1.0f && g.part == 0.0f);
        CHECK(call(&g, 0.006f, 0.36f, 0, &s, &p) && s == 0.006f && p == 0.36f);   /* (not timed: untouched) */
    }
    {   /* timed, a whole step or more, 0, negative, NaN: as the game has it */
        OotSoundGate g = OOT_SOUND_GATE_INIT;
        CHECK(call(&g, 1.0f / 60, 1.0f, 1, &s, &p) && s == 1.0f / 60 && p == 1.0f);
        CHECK(call(&g, 0.05f, 3.0f, 1, &s, &p) && s == 0.05f && p == 3.0f);
        CHECK(call(&g, 0.0f, 0.0f, 1, &s, &p) && p == 0.0f);
        CHECK(call(&g, 0.0f, -1.0f, 1, &s, &p) && p == -1.0f);
        CHECK(call(&g, 0.0f, 0.0f / 0.0f, 1, &s, &p));
    }
    {   /* 190 fps: one call in about three, each with a whole step, the time kept */
        OotSoundGate g = OOT_SOUND_GATE_INIT;
        int runs = 0;
        float total = 0.0f;
        for (int i = 0; i < 1900; i++) {
            const float step = 0.31f + 0.04f * (float)((i * 7) % 5) / 4.0f;   /* (0.31 to 0.35: the jitter) */
            if (call(&g, step / 60.0f, step, 1, &s, &p)) {
                runs++;
                CHECK(p == 1.0f && s > 0.0165f && s < 0.0168f);   /* (a whole step's seconds: 1/60) */
                total += p;
            }
        }
        CHECK(runs > 560 && runs < 640);   /* (the steps that passed: 1900 * 0.33, about 630 whole ones) */
        CHECK(total == (float)runs);
    }
    {   /* 120 fps: every other call, exactly */
        OotSoundGate g = OOT_SOUND_GATE_INIT;
        int runs = 0;
        for (int i = 0; i < 100; i++) runs += call(&g, 1.0f / 120, 0.5f, 1, &s, &p);
        CHECK(runs == 50);
    }
    {   /* a long frame: no burst afterwards */
        OotSoundGate g = OOT_SOUND_GATE_INIT;
        CHECK(call(&g, 0.5f, 0.9f, 1, &s, &p) == 0);
        CHECK(call(&g, 0.5f, 0.9f, 1, &s, &p) == 1 && g.part < 1.0f);
    }
    printf(fails ? "failed\n" : "all passed\n");
    return fails != 0;
}
"""

ADDR = "808b5ff0"
LIFTED = ('#include "a64.h"\n' + hl_gates.HEAD % ADDR + "    c->x[0] = 1;\n    return;\n}\n" + hl_gates.HEAD % "808b6000" + "    c->x[0] = 2;\n}\n")
CALL = ("    { extern int hos_oot_navi_turn(uint64_t, uint64_t *, uint64_t *); extern uint64_t hos_oot_navi_last(uint64_t); "
        "extern void hos_oot_navi_result(uint64_t, uint64_t); static _Thread_local int _in; "
        "if (!_in) { const uint64_t _o = c->x[0]; const int _r = hos_oot_navi_turn(_o, c->vreg[0], c->vreg[1]); "
        "if (_r == 0) { c->x[0] = hos_oot_navi_last(_o); return; } "
        "if (_r == 1) { _in = 1; f_808b5ff0(c); _in = 0; hos_oot_navi_result(_o, c->x[0]); return; } } }   /* hl gate 808b5ff1 */\n")


class NaviTurn(unittest.TestCase):
    def test_rule(self):
        compiler = shutil.which("gcc") or shutil.which("clang")
        if not compiler:
            self.skipTest("no C compiler")
        with tempfile.TemporaryDirectory(prefix="navi-turn-") as tmp:
            tmp = Path(tmp)
            (tmp / "rule.c").write_text(FIXTURE, encoding="utf-8")
            binary = tmp / "rule.exe"
            build = subprocess.run([compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-I", str(ROOT / "host"),
                                    str(tmp / "rule.c"), "-o", str(binary), "-lm"], text=True, capture_output=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(binary)], text=True, capture_output=True, timeout=30)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all passed", run.stdout)

    def test_hook(self):
        out = hl_gates.apply_lift(LIFTED, ADDR, "naviturn", ())
        self.assertIsNotNone(out)
        self.assertIn("void f_%s(Ctx *__restrict A64_NOESC c) {\n%s    c->x[0] = 1;" % (ADDR, CALL), out)   # (the entry, nothing else changed)
        self.assertEqual(out.count("hos_oot_navi_turn(_o,"), 1)
        self.assertEqual(hl_gates.text_hash(out, ADDR), hl_gates.text_hash(LIFTED, ADDR))   # (the hash leaves the hook out)
        self.assertEqual(hl_gates.apply_lift(out, ADDR, "naviturn", ()), out)               # (hooked before: as it is)
        self.assertIsNone(hl_gates.apply_lift(LIFTED, "91000000", "naviturn", ()))          # (no such function)
        self.assertIsNone(hl_gates.apply_lift(LIFTED, ADDR, "naviturn", (1,)))              # (no argument is asked for)
        out, _ = hl_gates.apply_text(out, {}, None, None, None)                              # (the tree stops asking: taken out)
        self.assertEqual(out, LIFTED)

    def test_hook_is_asked_for_by_the_host(self):
        host = (ROOT / "host" / "hl_high_fps.c").read_text(encoding="utf-8")
        got = hl_gates.wanted_lifts()
        self.assertEqual(got[ADDR][1:], ("naviturn", ()))
        self.assertIn('HL_NAVITURN_HOOK(%s, "%s")' % (ADDR, got[ADDR][0]), host)
        self.assertIn("a72b7adc64a7b93a", got[ADDR][0].split(","))   # (the lift with the native floating point and the lift without it hash the same)
        self.assertIn('"HOS_FPS_NAVITURN"', host)
        self.assertIn("int hos_oot_navi_turn(uint64_t object, uint64_t *seconds, uint64_t *step) {", host)
        self.assertIn("(int)((unsigned)(object >> 4) % NAVI_GATES)", host)   # (never a negative index)
        self.assertIn("uint64_t hos_oot_navi_last(uint64_t object) {", host)
        macro = (ROOT / "host" / "hl_host.h").read_text(encoding="utf-8").replace(chr(13) + chr(10), chr(10))
        self.assertIn("#define HL_NAVITURN_HOOK(addr, hash) " + chr(92) + chr(10), macro)   # (a real line continuation)

    def test_switch_documented(self):
        sw = json.loads((ROOT / "docs" / "switches.json").read_text(encoding="utf-8"))
        rows = [r for r in (sw["switches"] if isinstance(sw, dict) else sw) if r["name"] == "HOS_FPS_NAVITURN"]
        self.assertEqual(len(rows), 1)
        self.assertIn("host/hl_high_fps.c", [f["path"] for f in rows[0]["files"]])
        self.assertIn("HOS_FPS_NAVITURN", (ROOT.parent / "docs" / "SWITCHES.md").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
