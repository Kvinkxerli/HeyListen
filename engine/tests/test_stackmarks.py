# Copyright (C) 2026 Sacrappy
"""nx2/stackmarks.py: the vector stores through SP lose their marks, nothing else changes (game-free)"""
import os
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "nx2"))
sys.path.insert(0, os.path.join(ROOT, "third_party", "a64-kit", "lift"))
import stackmarks  # noqa: E402

STP_D = ("{ uint64_t _b=c->x[31]; int64_t _o=160; { uint64_t _p0=0,_p1=0; memcpy(&_p0,&c->vreg[15][0],8); "
         "memcpy(&_p1,&c->vreg[14][0],8); recomp_stp64(c,(_b+_o),_p0,_p1); }}")
STR_S = "{ uint64_t _b=c->x[31]; int64_t _o=180; { uint64_t _v=0; memcpy(&_v,&c->vreg[1][0],8); recomp_store64(c,(_b+_o),_v); } }"
STP_Q = ("{ uint64_t _b=c->x[31]; int64_t _o=144; recomp_stp64_sp(c,(_b+_o),c->vreg[0][0],c->vreg[0][1]); "
         "recomp_stp64(c,(_b+_o)+16,c->vreg[1][0],c->vreg[1][1]); }")


class T(unittest.TestCase):
    def test_sp_shapes(self):
        self.assertIn("recomp_stp64_sp(c,(_b+_o),_p0,_p1)", stackmarks.rewrite(STP_D, 31))
        self.assertIn("recomp_store64_sp(c,(_b+_o),_v)", stackmarks.rewrite(STR_S, 31))
        q = stackmarks.rewrite(STP_Q, 31)
        self.assertIn("recomp_stp64_sp(c,(_b+_o)+16,", q)
        self.assertNotIn("recomp_stp64(c", q)

    def test_only_the_helper_changes(self):
        for t in (STP_D, STR_S, STP_Q):
            self.assertEqual(stackmarks.rewrite(t, 31).replace("_sp(", "("), t.replace("_sp(", "("))

    def test_other_bases_and_loads_stay(self):
        other = STP_D.replace("c->x[31]", "c->x[5]")
        self.assertEqual(stackmarks.rewrite(other, 31), other)
        self.assertEqual(stackmarks.rewrite(other, 29), other)
        self.assertEqual(stackmarks.rewrite(STP_D, 29), STP_D)   # (x29's pass reads x29 lines only)
        ld = "{ uint64_t _b=c->x[31]; int64_t _o=8; recomp_ldp64(c,(_b+_o),&c->x[1],&c->x[2]); }"
        self.assertEqual(stackmarks.rewrite(ld, 31), ld)
        two = "{ uint64_t _b=c->x[31]; int64_t _o=8; { uint64_t _b=c->x[7]; recomp_store64(c,(_b+_o),1); } }"
        self.assertEqual(stackmarks.rewrite(two, 31), two)   # (a second binding in the line: left alone)

    def test_x29(self):
        t = STR_S.replace("c->x[31]", "c->x[29]")
        self.assertIn("recomp_store64_sp(", stackmarks.rewrite(t, 29))

    def test_suspended(self):
        with stackmarks.suspended():
            self.assertEqual(stackmarks._suspended[0], 1)
        self.assertEqual(stackmarks._suspended[0], 0)


if __name__ == "__main__":
    unittest.main()
