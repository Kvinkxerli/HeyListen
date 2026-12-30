# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
"""(LIFT1) A game-free differential test of the lifter's hot-function passes (A64_HOT_FLAGS, A64_HOT_LOCALS), in the spirit of
SavageWindRecomp's tools/test_locals.py (MIT, Revivedx and contributors): random hand-assembled functions (compares and their readers,
conditional selects, CCMP, FCMP, loops, calls, BLR, SVCs, tail exits), assembled by clang for aarch64, lifted by the lifter's own pipeline
(nx2/lift.py's passes) once per variant, compiled for the host and run from the same random states: the registers the ABI keeps
(x0-x8, x16-x30, sp, v0-v15, fpsr) and the guest memory must come out equal in every variant. NO game code: the programs are generated.

    python -I tests/test_hot_flags_diff.py [--programs 4] [--seeds 12] [--seed 1] [--keep <dir>]

Variants (every function of the program is hot but for the last): A the context (as today), B A64_HOT_FLAGS=1, C B and A64_HOT_LOCALS=1,
D every function with locals (no hot list; not in the default set since LIFT2: its exact FP paths differ from the hot functions native ones in the vector runs the test now generates, as A64_NATIVE_FP=0 shows), (LIFT2) E B with A64_HOT_VLOCALS=1 (128-bit vector locals), F C with it; the same with the FP blocks (A64_FPX_BLOCK=1). Needs llvm-mingw and the builder's python
(capstone; the suite skips it where they are missing).
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ENGINE = os.path.normpath(os.path.join(HERE, ".."))
KIT = [os.path.join(ENGINE, "third_party", "a64-kit", "lift"), os.path.join(ENGINE, "third_party", "a64-kit", "tools"), os.path.join(ENGINE, "nx2")]
BASE = 0x90000000
SPAN = 0x1000

CC = ["eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le"]
WREGS = [0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 19, 20]   # (x1 is the scratch base: never written)


SCRUB = ["mov x9, #0", "mov x10, #0", "mov x11, #0", "mov x12, #0"]   # (x9-x15 are dead at calls, returns and entries: the AAPCS64 the lifter's locals rely on)


def gen_function(rng, k, nfuncs, last):
    """assembly text of function k: the entry is f<k>; calls and tail exits go only to higher ones (no recursion); the odd functions call nothing (leaves)"""
    lab = [0]

    def L():
        lab[0] += 1
        return ".L%d_%d" % (k, lab[0])

    def r(w=None):
        n = rng.choice(WREGS)
        return ("w%d" if (w if w is not None else rng.random() < 0.4) else "x%d") % n

    def rr(sz):
        return ("w%d" if sz == "w" else "x%d") % rng.choice(WREGS + [1])

    out = [".balign %d" % SPAN, "f%d:" % k, "stp x29, x30, [sp, #-32]!", "stp x19, x20, [sp, #16]", "mov x29, sp",
           "mov x19, x0", "mov x20, x2"] + SCRUB

    def arith():
        sz = rng.choice("wx")
        op = rng.choice(["add", "sub", "eor", "and", "orr", "mul", "lsl", "lsr", "asr", "bic", "orn"])
        d = ("w%d" if sz == "w" else "x%d") % rng.choice(WREGS)
        a = rr(sz)
        if op in ("lsl", "lsr", "asr"):
            return "%s %s, %s, #%d" % (op, d, a, rng.randrange(1, 31))
        if rng.random() < 0.3 and op in ("add", "sub", "eor", "and", "orr"):
            imm = rng.choice([1, 2, 7, 16, 255, 4095]) if op in ("add", "sub") else rng.choice([1, 3, 0xff, 0xf0f0f0f0 if sz == "w" else 0xff00ff00ff00ff00])
            return "%s %s, %s, #%d" % (op, d, a, imm)
        return "%s %s, %s, %s" % (op, d, a, rr(sz))

    def mem():
        kind = rng.choice(["ldr x", "ldr w", "ldrb w", "str x", "str w", "strb w", "ldrh w", "ldp x", "stp x"])
        op, sz = kind.split()
        if op in ("ldp", "stp"):
            a, b = rng.sample([n for n in WREGS if n != 19], 2)
            return "%s x%d, x%d, [x1, #%d]" % (op, a, b, rng.randrange(0, 32) * 8)
        n = rng.choice(WREGS)
        unit = {"ldr x": 8, "str x": 8, "ldr w": 4, "str w": 4, "ldrh w": 2}.get(kind, 1)
        return "%s %s%d, [x1, #%d]" % (op, sz, n, rng.randrange(0, 128) * unit)

    def flagset():
        sz = rng.choice("wx")
        op = rng.choice(["cmp", "cmn", "tst", "subs", "adds", "ands", "bics", "negs", "cmp", "cmp"])
        a, b = rr(sz), rr(sz)
        d = ("w%d" if sz == "w" else "x%d") % rng.choice(WREGS)
        imm = rng.choice([0, 1, 5, 100, 4095])
        if op in ("cmp", "cmn"):
            return "%s %s, %s" % (op, a, b) if rng.random() < 0.6 else "%s %s, #%d" % (op, a, imm)
        if op == "tst":
            return "tst %s, %s" % (a, b)
        if op == "negs":
            return "negs %s, %s" % (d, b)
        if op in ("subs", "adds", "ands"):
            return "%s %s, %s, %s" % (op, d, a, b) if rng.random() < 0.6 or op == "ands" else "%s %s, %s, #%d" % (op, d, a, imm)
        return "bics %s, %s, %s" % (d, a, b)

    def fpset():
        fs = rng.choice("sd")
        a, b = rng.sample(range(8), 2)
        pre = []
        if rng.random() < 0.6:
            pre.append("fadd %s%d, %s%d, %s%d" % (fs, a, fs, a, fs, rng.randrange(8)))
        if rng.random() < 0.5:
            return pre + ["fcmp %s%d, #0.0" % (fs, a)]
        return pre + ["fcmp %s%d, %s%d" % (fs, a, fs, b)]

    def reader(skip_label):
        t = rng.random()
        if t < 0.45:
            return ["b.%s %s" % (rng.choice(CC), skip_label)]
        sz = rng.choice("wx")
        if t < 0.65:
            return ["csel %s, %s, %s, %s" % (("w%d" if sz == "w" else "x%d") % rng.choice(WREGS), rr(sz), rr(sz), rng.choice(CC))]
        if t < 0.8:
            return ["cset %s, %s" % (("w%d" if sz == "w" else "x%d") % rng.choice(WREGS), rng.choice(CC)),
                    "b.%s %s" % (rng.choice(CC), skip_label)]
        if t < 0.9:
            return ["csinc %s, %s, %s, %s" % (("w%d" if sz == "w" else "x%d") % rng.choice(WREGS), rr(sz), rr(sz), rng.choice(CC)),
                    "b.%s %s" % (rng.choice(CC), skip_label)]
        return ["ccmp %s, %s, #%d, %s" % (rr(sz), rr(sz), rng.randrange(16), rng.choice(CC)), "b.%s %s" % (rng.choice(CC), skip_label)]

    def vrun():
        """(LIFT2) a straight run of vector and scalar FP instructions on v0-v7 (live across calls and branches) and v16-v19 (temporaries:
        written before they are read inside the run, dead at the next call by the ABI), loads and stores through x1, and sometimes a
        compare that a branch reads: what the 128-bit vector locals and the FP blocks must keep exact"""
        live = list(range(8))
        ops = []

        def vr():
            return rng.choice(live)

        def vd():
            d = rng.choice(list(range(8)) * 2 + [16, 17, 18, 19])
            if d >= 16 and d not in live:
                fresh.append(d)   # (live once the instruction is written: its own sources never read it first)
            return d
        fresh = []
        for _ in range(rng.randrange(2, 9)):
            live.extend(x for x in fresh if x not in live)
            fresh.clear()
            t = rng.random()
            lane = rng.choice(["4s", "2s"])
            if t < 0.15:
                ops.append("ldr q%d, [x1, #%d]" % (vd(), 16 * rng.randrange(0, 64)))
            elif t < 0.2:
                ops.append("ldr %s%d, [x1, #%d]" % (rng.choice("ds"), vd(), 8 * rng.randrange(0, 128)))
            elif t < 0.45:
                a, b = vr(), vr()
                ops.append("%s v%d.%s, v%d.%s, v%d.%s" % (rng.choice(["fadd", "fsub", "fmul"]), vd(), lane, a, lane, b, lane))
            elif t < 0.52:
                ops.append("fmla v%d.%s, v%d.%s, v%d.%s" % (vr(), lane, vr(), lane, vr(), lane))
            elif t < 0.58:
                a, b = vr(), vr()
                ops.append("fmul v%d.4s, v%d.4s, v%d.s[%d]" % (vd(), a, b, rng.randrange(4)))
            elif t < 0.7:
                fs = rng.choice("s" * 3 + "d")
                a, b = vr(), vr()
                if rng.random() < 0.3:
                    w = vr()
                    ops.append("fmadd %s%d, %s%d, %s%d, %s%d" % (fs, vd(), fs, a, fs, b, fs, w))
                else:
                    ops.append("%s %s%d, %s%d, %s%d" % (rng.choice(["fadd", "fsub", "fmul"]), fs, vd(), fs, a, fs, b))
            elif t < 0.75:
                a = vr()
                ops.append("fneg v%d.4s, v%d.4s" % (vd(), a))
            elif t < 0.8:
                a = vr()
                ops.append("dup v%d.4s, v%d.s[%d]" % (vd(), a, rng.randrange(4)))
            elif t < 0.85:
                a, b = vr(), vr()
                ops.append("ext v%d.16b, v%d.16b, v%d.16b, #%d" % (vd(), a, b, rng.choice([4, 8, 12])))
            elif t < 0.9:
                a = vr()
                ops.append("mov v%d.16b, v%d.16b" % (vd(), a))
            elif t < 0.94:
                a = vr()
                ops.append("faddp s%d, v%d.2s" % (vd(), a))
            elif t < 0.97:
                ops.append("str q%d, [x1, #%d]" % (vr(), 16 * rng.randrange(0, 64)))
            else:
                ops.append("str %s%d, [x1, #%d]" % (rng.choice("ds"), vr(), 8 * rng.randrange(0, 128)))
        if rng.random() < 0.3:
            fs = rng.choice("sd") if False else "s"
            skip = L()
            ops += ["fcmp %s%d, %s%d" % (fs, vr(), fs, vr()), "b.%s %s" % (rng.choice(CC), skip), "mov x%d, #%d" % (rng.choice(WREGS), rng.randrange(100)),
                    skip + ":"]
        return ops

    for _ in range(rng.randrange(8, 22)):
        t = rng.random()
        if t < 0.12:
            out.append(arith())
        elif t < 0.2:
            out.append(mem())
        elif t < 0.5:    # a compare and its readers, with a skipped block between and sometimes a second reader after the merge
            skip, skip2 = L(), L()
            out.extend(fpset() if rng.random() < 0.25 else [flagset()])
            out.extend(reader(skip))
            for _ in range(rng.randrange(0, 4)):
                out.append(arith() if rng.random() < 0.7 else mem())
            if rng.random() < 0.25:
                out.append(flagset())
            out.append(skip + ":")
            if rng.random() < 0.4:
                out.extend(reader(skip2))
                out.append(arith())
                out.append(skip2 + ":")
        elif t < 0.6:    # cbz / tbz
            skip = L()
            n = rng.choice(WREGS)
            out.append(rng.choice(["cbz x%d, %s", "cbnz x%d, %s", "cbz w%d, %s"]) % (n, skip) if rng.random() < 0.6 else
                       "tbz x%d, #%d, %s" % (n, rng.randrange(64), skip))
            out.append(arith())
            out.append(skip + ":")
        elif t < 0.72:   # a loop (a backward branch), flags set inside
            lp = L()
            out.append("mov x%d, #%d" % (13, rng.randrange(2, 6)))
            out.append(lp + ":")
            for _ in range(rng.randrange(1, 4)):
                out.append(arith() if rng.random() < 0.6 else mem())
            out.append(rng.choice([flagset, flagset])())
            skip = L()
            out.extend(reader(skip))
            out.append(arith())
            out.append(skip + ":")
            out.append("subs x13, x13, #1")
            out.append("b.ne " + lp)
        elif t < 0.82 and k + 1 < nfuncs and k % 2 == 0:   # a call (the odd functions are leaves: LIFTREG1), a call through a register, an SVC (flags die here: the generator reads none after)
            target = rng.randrange(k + 1, nfuncs)
            c = rng.random()
            out.extend(SCRUB)
            if c < 0.5:
                out.append("bl f%d" % target)
            elif c < 0.85:
                out.append("movz x16, #0x%x, lsl #16" % (BASE >> 16))
                out.append("add x16, x16, #0x%x" % (target * SPAN))
                out.append("blr x16")
            else:
                out.append("svc #%d" % rng.randrange(1, 9))
            out.append("mov x%d, x0" % rng.choice([9, 10, 11, 12, 19, 20]))
        elif t < 0.86:
            out.extend(SCRUB)
            out.append("svc #%d" % rng.randrange(1, 9))
        elif t < 0.95:
            out.extend(vrun())
        else:
            out.append(arith())
    # the exit: a return, or a tail branch (a direct one, a conditional one, an indirect one)
    tail = rng.random()
    out += SCRUB + ["ldp x19, x20, [sp, #16]", "ldp x29, x30, [sp], #32"]
    if tail < 0.4 and k + 1 < nfuncs:
        target = rng.randrange(k + 1, nfuncs)
        if rng.random() < 0.5:
            out.append("b f%d" % target)
        else:
            out += ["cmp x0, x2", "b.lt f%d" % target, "ret"]
    elif tail < 0.5 and k + 1 < nfuncs:
        out += ["movz x17, #0x%x, lsl #16" % (BASE >> 16), "add x17, x17, #0x%x" % (rng.randrange(k + 1, nfuncs) * SPAN), "br x17"]
    else:
        out.append("ret")
    return "\n".join(out)


def gen_program(seed, nfuncs):
    rng = random.Random(seed)
    return ".text\n.globl f0\n" + "\n".join(gen_function(rng, k, nfuncs, k == nfuncs - 1) for k in range(nfuncs)) + "\n"


def assemble(asm, tmp):
    sys.path[:0] = KIT
    import toolchain
    cc = toolchain.find("clang", host=True)
    s, o = os.path.join(tmp, "p.s"), os.path.join(tmp, "p.o")
    with open(s, "w") as f:
        f.write(asm)
    subprocess.run([cc, "--target=aarch64-w64-mingw32", "-c", s, "-o", o], check=True)
    dis = subprocess.run([os.path.join(os.path.dirname(cc), "llvm-objdump.exe"), "-d", o], capture_output=True, text=True, check=True).stdout
    words = {}
    for line in dis.splitlines():
        p = line.split()
        if len(p) >= 2 and p[0].endswith(":") and len(p[1]) == 8:
            try:
                words[BASE + int(p[0][:-1], 16)] = int(p[1], 16)
            except ValueError:
                pass
    return words


DRIVER = r"""
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "a64.h"
void a64_poll(Ctx *c) { c->poll = 0; }
void hos_fpcr_follow(void) {}
void a64_svc(Ctx *c, uint32_t imm) { c->x[0] = c->x[0] * 3 + imm; c->n = 1; c->z = 0; c->c = 1; c->v = 0; }
%(decls)s
static uint64_t rs;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static uint64_t h;
static void mix(const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ULL; } }
int main(int argc, char **argv) {
    if (!VirtualAlloc((void *)A64_PTR(0), 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) { printf("no window\n"); return 2; }
    const int seeds = argc > 1 ? atoi(argv[1]) : 8;
    for (int s = 1; s <= seeds; s++) {
        Ctx c; memset(&c, 0, sizeof c);
        rs = 0x9E3779B97F4A7C15ULL * (uint64_t)s + 12345;
        for (int i = 0; i < 31; i++) c.x[i] = (rnd() & 3) == 0 ? rnd() : (rnd() & 0xff);
        c.x[1] = 0x10000; c.x[30] = 0; c.x[31] = 0x48000;
        c.fpcr = (s & 1) ? 0x01000000 : 0; c.fpsr = 0x10;
        for (int i = 0; i < 32; i++) {
            float f[4]; for (int l = 0; l < 4; l++) { uint64_t r = rnd() %% 8; f[l] = r == 0 ? 0.0f : r == 1 ? -0.0f : r == 2 ? 1e-40f : (float)((int)(rnd() %% 2001) - 1000) / 16.0f; }
            memcpy(c.vreg[i], f, 16);
        }
        for (int i = 0; i < 0x2000; i += 8) { uint64_t r = rnd(); memcpy(A64_PTR(0x10000 + i), &r, 8); }
        memset(A64_PTR(0x40000), 0, 0x8100);
        f_%(entry)08x(&c);
        h = 0xcbf29ce484222325ULL;
        mix(c.x, 9 * 8); mix(&c.x[16], 16 * 8); mix(c.vreg, 16 * 16);
        mix(A64_PTR(0x10000), 0x2000); mix(A64_PTR(0x40000), 0x8100);
        const uint64_t h1 = h; mix(&c.fpsr, 8);
        printf("%%d %%016llx %%016llx\n", s, (unsigned long long)h1, (unsigned long long)h);
    }
    return 0;
}
"""


def lift_variant(words, entries, gen, hot):
    """in a subprocess: environment set by the caller; writes the lifted C of the program into gen"""
    sys.path[:0] = KIT
    import build_emit
    import toolchain
    dll = os.path.join(os.environ["DT_DLL_DIR"], "a64emit.dll")
    build_emit.build = lambda force=False: dll
    import lift  # noqa: F401  (the lift's module-level installs, nx2/lift.py)
    import a64_lift
    import a64_rtgen
    import guest_locals as local_regs
    import poll
    import rtgen

    class Img:
        def __init__(self):
            self.entries, self.hooks, self.names, self.eh_starts = set(entries), {}, {}, sorted(entries)

        def in_code(self, pc):
            return pc in words

        def word(self, pc):
            return words[pc]

        def read(self, a, n):
            return b"\0" * n

    L = a64_lift.Lifter(Img())
    L.discover()
    if local_regs.text_passes():
        local_regs.keep_spliced(L)
        local_regs.keep_entered_below(L)
        local_regs.keep_hot(L)
    poll.install()
    os.makedirs(gen, exist_ok=True)
    L.write(gen)
    rtgen.write(gen)
    a64_rtgen.write(gen)


VARIANTS = {   # name: (env, hot)
    "A": ({"A64_HOT_FLAGS": "0", "A64_HOT_LOCALS": "0"}, True),
    "B": ({"A64_HOT_FLAGS": "1", "A64_HOT_LOCALS": "0"}, True),
    "C": ({"A64_HOT_FLAGS": "1", "A64_HOT_LOCALS": "1"}, True),
    "D": ({"A64_HOT_FLAGS": "0", "A64_HOT_LOCALS": "0"}, False),
    # (LIFT2) the vector registers as 128-bit locals: E alone with the flags, F with the general registers as locals too
    "E": ({"A64_HOT_FLAGS": "1", "A64_HOT_LOCALS": "0", "A64_HOT_VLOCALS": "1"}, True),
    "F": ({"A64_HOT_FLAGS": "1", "A64_HOT_LOCALS": "1", "A64_HOT_VLOCALS": "1"}, True),
    "G": ({"A64_HOT_FLAGS": "1", "A64_HOT_LOCALS": "0", "A64_HOT_VLOCALS": "1", "A64_HOT_VLOCALS_K": "3"}, True),   # (the 3 most named)
    # (LIFTREG1) the leaf functions alone with locals: H 4 registers, I 3, J 6 within a cap of 40 instructions
    "H": ({"A64_HOT_FLAGS": "1", "A64_HOT_LOCALS": "leaf"}, True),
    "I": ({"A64_HOT_FLAGS": "1", "A64_HOT_LOCALS": "leaf", "A64_HOT_LOCALS_N": "3"}, True),
    "J": ({"A64_HOT_FLAGS": "1", "A64_HOT_LOCALS": "leaf", "A64_HOT_LOCALS_N": "6", "A64_HOT_LOCALS_MAX": "40"}, True),
    # (LIFTREG1) K: every function with locals, but only the ones a list names (the even ones, which call: A64_HOT_LOCALS_FUNCS)
    "K": ({"A64_HOT_FLAGS": "1", "A64_HOT_LOCALS": "1", "A64_HOT_LOCALS_FUNCS": "@even"}, True),
}


def run_variant(tmp, name, blocks, words, entries, seeds, keep):
    env0, hot = VARIANTS[name]
    gen = os.path.join(tmp, "gen_%s%d" % (name, blocks))
    env = dict(os.environ)
    env.update(env0)
    env["A64_FPX_BLOCK"] = "1" if blocks else "0"
    if not blocks:
        env.pop("A64_FPX_BLOCK")
    hotfile = os.path.join(tmp, "hot.txt")
    with open(hotfile, "w") as f:
        f.write("".join("f_%08x\n" % e for e in sorted(entries)[:-1]) if hot else "")
    if env.get("A64_HOT_LOCALS_FUNCS") == "@even":
        names = os.path.join(tmp, "locals_funcs.txt")
        with open(names, "w") as f:
            f.write("".join("f_%08x -1" % e + chr(10) for k, e in enumerate(sorted(entries)) if k % 2 == 0))
        env["A64_HOT_LOCALS_FUNCS"] = names
    if hot:
        env["A64_HOT_FUNCS"] = hotfile
    else:
        env.pop("A64_HOT_FUNCS", None)
    import json
    spec = os.path.join(tmp, "spec_%s%d.json" % (name, blocks))
    with open(spec, "w") as f:
        json.dump({"words": {str(k): v for k, v in words.items()}, "entries": sorted(entries), "gen": gen}, f)
    subprocess.run([sys.executable, "-I", os.path.abspath(__file__), "--lift", spec], env=env, check=True, capture_output=True, text=True)
    sys.path[:0] = KIT
    import toolchain
    cc = toolchain.find("clang", host=True)
    ents = sorted(entries)
    drv = DRIVER % {"decls": "".join("void f_%08x(Ctx *A64_NOESC);\n" % e for e in ents), "entry": ents[0]}
    with open(os.path.join(gen, "driver.c"), "w", newline="\n") as f:
        f.write(drv)
    fl = toolchain.native_target(host=True) + ["-march=x86-64-v3", "-ffp-contract=off", "-fno-strict-aliasing", "-O2", "-g0", "-mcx16",
                                               "-mllvm", "-capture-tracking-max-uses-to-explore=5000", "-DA64_POLLING", "-DA64_WRITE_TRACK",
                                               "-Wno-everything", "-I" + gen]
    srcs = [os.path.join(gen, n) for n in sorted(os.listdir(gen)) if n.endswith(".c") and n != "a64_rt.c" or n == "a64_rt.c"]
    exe = os.path.join(gen, "t.exe")
    c = subprocess.run([cc] + fl + toolchain.native_link(host=True) + srcs + ["-o", exe], check=False, capture_output=True, text=True)
    if not os.path.exists(exe):
        raise SystemExit(c.stderr[-3000:])
    r = subprocess.run([exe, str(seeds)], capture_output=True, text=True)
    return r.stdout


def main():
    if len(sys.argv) > 2 and sys.argv[1] == "--lift":
        import json
        spec = json.load(open(sys.argv[2]))
        lift_variant({int(k): v for k, v in spec["words"].items()}, spec["entries"], spec["gen"], True)
        return
    try:
        import capstone  # noqa: F401  (nx2/lift.py's import)
        sys.path[:0] = KIT
        import toolchain
        toolchain.find("clang", host=True)
        assert os.name == "nt"   # (the driver maps the guest window with VirtualAlloc)
    except Exception as e:
        print("hot_flags_diff: skipped (needs capstone, llvm-mingw's clang and Windows: %s)" % e)
        return
    ap = argparse.ArgumentParser()
    ap.add_argument("--programs", type=int, default=4)
    ap.add_argument("--seeds", type=int, default=12)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--funcs", type=int, default=4)
    ap.add_argument("--keep", default="")
    ap.add_argument("--variants", default="ABCEFGHIJK")
    a = ap.parse_args()
    root = a.keep or tempfile.mkdtemp(prefix="hotflags_", dir=os.environ.get("TMP"))
    os.makedirs(root, exist_ok=True)
    os.environ["DT_DLL_DIR"] = root
    sys.path[:0] = KIT
    import toolchain
    dll = os.path.join(root, "a64emit.dll")
    if not os.path.exists(dll):
        cxx = toolchain.find("clang++", host=True)
        subprocess.run([cxx, "-std=c++20", "-O2", "-shared", "-o", dll, os.path.join(ENGINE, "third_party", "a64-kit", "lift", "a64emit.cpp"),
                        "-Wno-everything"] + toolchain.native_target(host=True) + toolchain.native_link(host=True), check=True)
    bad = 0
    for p in range(a.programs):
        tmp = os.path.join(root, "p%d" % (a.seed + p))
        os.makedirs(tmp, exist_ok=True)
        words = assemble(gen_program(a.seed + p, a.funcs), tmp)
        entries = {BASE + k * SPAN for k in range(a.funcs)}
        outs = {}
        for blocks in (0, 1):
            for v in a.variants:
                outs[(v, blocks)] = run_variant(tmp, v, blocks, words, entries, a.seeds, a.keep)
        ref = outs[(a.variants[0], 0)]
        if not ref.strip() or "TRAP" in ref:
            print("program %d: reference run bad: %r" % (a.seed + p, ref[:80]))
            bad += 1
            continue
        def key(v, o):   # (D has no hot list: its exact FP paths raise FPSR's cumulative flags, the hot functions' native ones do not: D is
            # compared without FPSR, the first hash)
            return "\n".join(" ".join(ln.split()[:2]) for ln in o.split("\n")) if v == "D" else o
        for k, o in outs.items():
            if key(k[0], o) != key(k[0], ref):
                print("program %d: variant %s blocks=%d DIFFERS from %s0" % (a.seed + p, k[0], k[1], a.variants[0]))
                bad += 1
        print("program %d: %d variants, %d runs each" % (a.seed + p, len(outs), len(ref.split("\n")) - 1))
    print("hot_flags_diff: %s" % ("FAIL (%d)" % bad if bad else "pass"))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
