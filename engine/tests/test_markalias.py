"""nx2/markalias.py (A64_MARK_ALIAS): stores through `x_d = x_b + K` written through x_b, so the kit's grouping covers them.

python -I -B tests/test_markalias.py

The text it works on is the lift's: a random run of instructions (ADD / SUB / MOV immediate forms, constant loads, stores in the
three address forms, the register writes that end an alias) is evaluated with 64-bit registers before and after the pass, and each
store must write the same address with the same size and value. Then the marks: the number of stores that mark themselves, SP roots
written as _sp, runs that end an alias, off switch, idempotence.
"""
import os
import random
import re
import sys
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [os.path.join(ROOT, "third_party", "a64-kit", d) for d in ("lift", "tools")] + [os.path.join(ROOT, "nx2")]
import a64_lift  # noqa: E402
import markalias  # noqa: E402

HEAD = "void f_80000000(Ctx *__restrict A64_NOESC c) {"
M64 = (1 << 64) - 1
SIZES = {"store8": 1, "store16": 2, "store32": 4, "store64": 8, "stp32": 8, "stp64": 16}


def add(d, s, k, sub=False):
    return "    { uint64_t _a=c->x[%d], _b=%dULL; uint64_t _r=_a%s_b; c->x[%d]=_r; }" % (s, k, "-" if sub else "+", d)


def mov(d, s):
    return "    { uint64_t _r = ((uint64_t)0 | ((c->x[%d]) << 0)); c->x[%d] = _r; }" % (s, d)


def const(d, v):
    return "    c->x[%d] = 0x%xULL;" % (d, v)


def store(kind, base, off, form):
    if form == 0:
        return "    recomp_%s(c,c->x[%d] + %d,c->x[1]);" % (kind, base, off)
    if form == 1 and off >= 0:
        return "    recomp_%s(c,(c->x[%d]+%dULL),c->x[1]);" % (kind, base, off)
    return "    { uint64_t _b=c->x[%d]; int64_t _o=%d; recomp_%s(c,(_b+_o),c->x[1],c->x[2]); }" % (base, off, kind) \
        if kind.startswith("stp") else \
        "    { uint64_t _b=c->x[%d]; int64_t _o=%d; recomp_%s(c,(_b+_o),c->x[1]); }" % (base, off, kind)


ADDR = [re.compile(r"recomp_(\w+?)(_sp)?\(c,c->x\[(\d+)\] \+ (-?\d+),"),
        re.compile(r"recomp_(\w+?)(_sp)?\(c,\(c->x\[(\d+)\]\+(\d+)ULL\),"),
        re.compile(r"_b=c->x\[(\d+)\]; int64_t _o=(-?\d+); recomp_(\w+?)(_sp)?\(c,\(_b\+_o\),")]


def run_text(lines, regs):
    """(address, size) of each store of the lines, evaluated on 64-bit registers (the forms above only)"""
    regs = list(regs)
    out = []
    for line in lines:
        m = re.match(r"\s*\{ uint64_t _a=c->x\[(\d+)\], _b=(\d+)ULL; uint64_t _r=_a([+-])_b; c->x\[(\d+)\]=_r; \}\Z", line)
        if m:
            k = int(m.group(2))
            regs[int(m.group(4))] = (regs[int(m.group(1))] + (k if m.group(3) == "+" else -k)) & M64
            continue
        m = re.match(r"\s*\{ uint64_t _r = \(\(uint64_t\)0 \| \(\(c->x\[(\d+)\]\) << 0\)\); c->x\[(\d+)\] = _r; \}\Z", line)
        if m:
            regs[int(m.group(2))] = regs[int(m.group(1))]
            continue
        m = re.match(r"\s*c->x\[(\d+)\] = 0x([0-9a-f]+)ULL;\Z", line)
        if m:
            regs[int(m.group(1))] = int(m.group(2), 16)
            continue
        m = ADDR[0].search(line) or ADDR[1].search(line)
        if m:
            out.append((m.group(1).replace("_sp", ""), (regs[int(m.group(3))] + int(m.group(4))) & M64, "_sp" if m.group(2) else ""))
            continue
        m = ADDR[2].search(line)
        if m:
            out.append((m.group(3), (regs[int(m.group(1))] + int(m.group(2))) & M64, "_sp" if m.group(4) else ""))
            continue
        raise AssertionError(line)
    return out


def pass_(lines, stats=None):
    return markalias.alias_text("\n".join((HEAD,) + tuple(lines) + ("}",)), stats).split("\n")[1:-1]


class AliasTests(unittest.TestCase):
    def test_the_zero_fill_shape(self):
        body = [add(13, 12, 1876), store("store64", 13, 0, 0), add(13, 12, 1884), store("store64", 13, 0, 0),
                add(13, 12, 1904), store("store32", 13, 23, 2)]
        out = pass_(body)
        self.assertEqual(out[1], "    recomp_store64(c,c->x[12] + 1876,c->x[1]);")
        self.assertEqual(out[3], "    recomp_store64(c,c->x[12] + 1884,c->x[1]);")
        self.assertIn("int64_t _o=1927;", out[5])
        self.assertEqual(out[0], body[0])

    def test_a_write_of_either_register_ends_the_alias(self):
        for w in (const(13, 5), const(12, 5), "    c->x[12]=recomp_load64(c,c->x[19] + 0);"):
            out = pass_([add(13, 12, 8), w, store("store64", 13, 0, 0)])
            self.assertEqual(out[2], "    recomp_store64(c,c->x[13] + 0,c->x[1]);", w)

    def test_runs_end_at_labels_calls_and_branches(self):
        for end in ("L_80000010:; A64_POLL(c);", "    f_80000100(c);", "if (c->x[3] != 0) { goto L_80000010; }"):
            out = pass_([add(13, 12, 8), end, store("store64", 13, 0, 0)])
            self.assertEqual(out[2], "    recomp_store64(c,c->x[13] + 0,c->x[1]);", end)

    def test_chains_and_moves_reach_the_root(self):
        out = pass_([add(13, 12, 16), add(14, 13, 8, sub=True), mov(15, 14), store("store64", 15, 4, 0)])
        self.assertEqual(out[3], "    recomp_store64(c,c->x[12] + 12,c->x[1]);")

    def test_a_32_bit_add_is_not_an_alias(self):
        line = "    { uint64_t _a=c->x[12], _b=8ULL; uint64_t _r=_a+_b; _r&=0xFFFFFFFFULL; c->x[13]=_r; }"
        out = pass_([line, store("store64", 13, 0, 0)])
        self.assertEqual(out[1], "    recomp_store64(c,c->x[13] + 0,c->x[1]);")

    def test_sp_root_writes_the_sp_variant(self):
        out = pass_([add(9, 31, 392), store("store64", 9, 8, 0), store("stp64", 9, 16, 2)])
        self.assertEqual(out[1], "    recomp_store64_sp(c,c->x[31] + 400,c->x[1]);")
        self.assertIn("recomp_stp64_sp(c,(_b+_o)", out[2])
        with mock.patch.dict(os.environ, {"A64_MARK_STACK": "1"}):
            out = pass_([add(9, 31, 392), store("store64", 9, 8, 0)])
        self.assertEqual(out[1], "    recomp_store64(c,c->x[31] + 400,c->x[1]);")

    def test_lines_that_write_are_left_alone(self):
        line = "    { uint64_t _b=c->x[13]; int64_t _o=8; recomp_store64(c,(_b+_o),c->x[1]); c->x[13]=_b+_o; }"
        out = pass_([add(13, 12, 8), line])
        self.assertEqual(out[1], line)

    def test_functions_with_locals_are_left_alone(self):
        text = "\n".join((HEAD, "    x8_ = c->x[8];", add(13, 12, 8), store("store64", 13, 0, 0), "}"))
        self.assertEqual(markalias.alias_text(text), text)

    def test_gated_functions_are_left_alone(self):
        body = [add(13, 12, 8), store("store64", 13, 0, 0)]
        text = "\n".join((HEAD,) + tuple(body) + ("}",))
        self.assertNotEqual(markalias.alias_text(text), text)
        with mock.patch.object(markalias, "_held", [{"f_80000000"}]):
            self.assertEqual(markalias.alias_text(text), text)

    def test_off_switch_and_idempotence(self):
        body = [add(13, 12, 8), store("store64", 13, 0, 0), store("store64", 12, 0, 0)]
        with mock.patch.dict(os.environ, {"A64_MARK_ALIAS": "0"}):
            self.assertEqual(pass_(body), body)
        once = pass_(body)
        self.assertEqual(pass_(once), once)

    def test_the_kit_groups_the_rewritten_stores(self):
        body = [add(13, 12, 8), store("store64", 12, 0, 0), store("store64", 13, 0, 0), add(13, 12, 24), store("store64", 13, 0, 0),
                "    TAILCALL(f_80000100);"]
        text = "\n".join((HEAD,) + tuple(body) + ("}",))
        plain = a64_lift.mark_groups(text)
        grouped = a64_lift.mark_groups(markalias.alias_text(text))
        self.assertEqual(markalias.count_marks(plain), (3, 0))
        self.assertEqual(markalias.count_marks(grouped), (0, 1))
        self.assertIn("A64_MARK((c->x[12] + (uint64_t)(int64_t)(0)), 32);", grouped)

    def test_random_runs_store_where_they_did(self):
        rnd = random.Random(20261205)
        kinds = list(SIZES)
        for _ in range(400):
            body = []
            for _ in range(rnd.randint(4, 40)):
                r = rnd.random()
                if r < 0.30:
                    body.append(add(rnd.randint(9, 14), rnd.randint(9, 14), rnd.randint(0, 4000), rnd.random() < 0.3))
                elif r < 0.38:
                    body.append(mov(rnd.randint(9, 14), rnd.randint(9, 14)))
                elif r < 0.45:
                    body.append(const(rnd.randint(9, 14), rnd.getrandbits(40)))
                else:
                    body.append(store(rnd.choice(kinds), rnd.randint(9, 14), rnd.randint(-64, 300), rnd.randint(0, 2)))
            regs = [rnd.getrandbits(40) for _ in range(32)]
            out = pass_(body)
            self.assertEqual(run_text(body, regs), run_text(out, regs), "\n".join(body))


if __name__ == "__main__":
    unittest.main()
