# Copyright (C) 2026 Sacrappy
"""The slot scan's hook and the measurement-only probes (RECRUN2: nx2/hl_gates.py HL_SCAN_HOOK, HL_PROBED_HOOK, host/hl_scan.c).

The scan hook: in a made-up f_80364080 with the three places the lift writes (the line that makes the slot's address, the lock call,
the unlock call) it puts a peek line after the first and a label after the last, in that order and no other change, idempotently
(applied again to its own output it gives the same text), and not at all when a place is missing or twice. Its jump goes back to
its own label, the next turn of the loop. The probed hook: a HL_PROBED_HOOK is wanted only when HL_PROBES=1; a label of a HL_PROBE_HOOK written with a trailing ~ is left out unless HL_PROBES=1 (RECRUN3).

python -I -B tests/test_scan_hook.py
"""
import os
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "nx2"))
import hl_gates  # noqa: E402

FUNC = ("void f_80364080(Ctx *__restrict A64_NOESC c) {\n"
        "    c->x[8]=1;\n"
        "L_80364200:; A64_POLL(c);\n"
        "    { uint64_t _r = ((uint64_t)0 | ((c->x[23]) << 0)); c->x[0] = _r; }\n"
        "c->x[30] = 0x80364208ULL; f_851048a0(c);\n"
        "    c->x[8]=recomp_load32(c,c->x[20] + 208);\n"
        "L_8036422c:; A64_POLL(c);\n"
        "    { uint64_t _r = c->x[10] + (uint64_t)((int64_t)(int32_t)c->x[8] * (int64_t)(int32_t)c->x[27]); c->x[23] = _r; }\n"
        "    { uint64_t _r = ((uint64_t)0 | ((c->x[23]) << 0)); c->x[0] = _r; }\n"
        "c->x[30] = 0x80364244ULL; f_851047f0(c);\n"
        "    c->x[8]=recomp_load32(c,c->x[23] + 44);\n"
        "}\n")


class ScanHook(unittest.TestCase):
    def test_places_and_lines(self):
        out = hl_gates.apply_lift(FUNC, "80364080", "scan", ())
        self.assertIsNotNone(out)
        lines = out.split("\n")
        i_peek = next(i for i, l in enumerate(lines) if "hl_scan_skip" in l)
        i_lab = next(i for i, l in enumerate(lines) if l.startswith("L_hl_80364081:;"))
        i_unlock = next(i for i, l in enumerate(lines) if "f_851048a0" in l)
        i_lock = next(i for i, l in enumerate(lines) if "f_851047f0" in l)
        self.assertEqual(i_lab, i_unlock + 1)                 # the label right after the unlock
        self.assertLess(i_peek, i_lock)                        # the peek before the lock
        self.assertIn("goto L_hl_80364081", lines[i_peek])
        self.assertGreater(i_peek, i_lab)                      # the jump goes back, to the next turn of the scan's loop
        # the text without the two added lines is the original
        kept = [l for l in lines if not l.endswith("/* hl gate 80364081 */")]
        self.assertEqual("\n".join(kept), FUNC)

    def test_idempotent(self):
        once = hl_gates.apply_lift(FUNC, "80364080", "scan", ())
        twice = hl_gates.apply_lift(once, "80364080", "scan", ())
        self.assertEqual(once, twice)

    def test_missing_or_double_place(self):
        self.assertIsNone(hl_gates.apply_lift(FUNC.replace("f_851048a0", "f_851048b0"), "80364080", "scan", ()))
        double = FUNC.replace("}\n", "c->x[30] = 0x80364208ULL; f_851048a0(c);\n}\n")
        self.assertIsNone(hl_gates.apply_lift(double, "80364080", "scan", ()))
        self.assertIsNone(hl_gates.apply_lift(FUNC, "80364080", "scan", (3,)))


class Probed(unittest.TestCase):
    def test_wanted_only_with_env(self):
        with tempfile.TemporaryDirectory() as d:
            Path(d, "hl_x.c").write_text('HL_PROBED_HOOK(8009bb80, "13d1", "8009bbdc 8009bbec", 4100);\n'
                                         'HL_SCAN_HOOK(80364080, "dc4d");\n')
            old = os.environ.pop("HL_PROBES", None)
            try:
                got = hl_gates.wanted_lifts(d)
                self.assertNotIn("8009bb80", got)
                self.assertEqual(got["80364080"][1], "scan")
                os.environ["HL_PROBES"] = "1"
                got = hl_gates.wanted_lifts(d)
                self.assertEqual(got["8009bb80"][1], "probe")
                self.assertEqual(got["8009bb80"][2], ("8009bbdc 8009bbec", 4100))
            finally:
                os.environ.pop("HL_PROBES", None)
                if old is not None:
                    os.environ["HL_PROBES"] = old


PFUNC = ("void f_81785c60(Ctx *__restrict A64_NOESC c) {\n"
         "    c->x[8]=1;\n"
         "L_81786544:; A64_POLL(c);\n"
         "    c->x[9]=2;\n"
         "L_81787ea0:; A64_POLL(c);\n"
         "    c->x[10]=3;\n"
         "L_81787ee4:; A64_POLL(c);\n"
         "    c->x[11]=4;\n"
         "}\n")


class MeasureOnlyLabels(unittest.TestCase):
    """RECRUN3: a label of a HL_PROBE_HOOK written with a trailing ~ only measures: in the lift when HL_PROBES=1, else left out; the
    others keep their ids (the place in the list)."""
    ARGS = ("81786544~ 81787ea0>81787ee4 81787ee4", 128)

    def lines(self, probes):
        old = os.environ.pop("HL_PROBES", None)
        try:
            if probes:
                os.environ["HL_PROBES"] = "1"
            out = hl_gates.apply_lift(PFUNC, "81785c60", "probe", self.ARGS)
        finally:
            os.environ.pop("HL_PROBES", None)
            if old is not None:
                os.environ["HL_PROBES"] = old
        self.assertIsNotNone(out)
        return [l for l in out.split("\n") if l.endswith("/* hl gate 81785c61 */")]

    def test_left_out_without_env(self):
        got = self.lines(False)
        self.assertEqual(len(got), 2)
        self.assertIn("hl_math_probe_jump(c, 129u)", got[0])   # (the ids are the places in the list: the first, left out, is 128)
        self.assertIn("goto L_81787ee4", got[0])
        self.assertIn("hl_math_probe_hit(c, 130u)", got[1])

    def test_all_with_env(self):
        got = self.lines(True)
        self.assertEqual(len(got), 3)
        self.assertIn("hl_math_probe_hit(c, 128u)", got[0])
        self.assertIn("hl_math_probe_jump(c, 129u)", got[1])


if __name__ == "__main__":
    unittest.main()
