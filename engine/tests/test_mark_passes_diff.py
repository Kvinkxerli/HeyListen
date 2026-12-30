# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
"""(LIFTMARK2) A game-free differential test of the page-mark passes: A64_MARK_ALIAS (nx2/markalias.py), A64_SP_VSTORES (nx2/stackmarks.py)
and RX_MARK_ONE (-DA64_MARK_ONE, nx2/rtgen.py), in the manner of tests/test_hot_flags_diff.py: random hand-assembled functions (its generator)
with, between their lines, runs of stores through a register that is x1 (the data base) or SP plus a constant (add / sub / mov, alias chains,
one to eight bytes and 16-byte vector stores, a store that crosses a page), lifted by the lifter's own pipeline with the marks' step
(markalias.pre, the kit's grouping, markalias.post), compiled for the host with A64_WRITE_TRACK and run from the same random states.
Per variant: the registers the ABI keeps and the guest memory (the whole 1 MB window's used parts) must be equal, and the page marks of
the data pages (0x10000-0x12fff, where every non-stack store lands) must be the SAME set: the passes change how many marks are written,
never which GPU-visible pages get one. The stack pages (0x40000 up) are compared only among the variants with A64_SP_VSTORES off
(on, the stack's vector stores leave no mark by design).

    python -I tests/test_mark_passes_diff.py [--programs 4] [--seeds 8] [--seed 1] [--keep <dir>]

Needs llvm-mingw and the builder's python (capstone); the suite skips it where they are missing. NO game code: the programs are generated.
"""
import argparse
import glob
import os
import random
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import test_hot_flags_diff as hfd  # noqa: E402

KIT, BASE, SPAN = hfd.KIT, hfd.BASE, hfd.SPAN
DATA = [3, 4, 5, 6, 7, 8]


def snippet(rng):
    """a self-contained run (x15 / x14 as aliases; flags and every other register but the data ones untouched)"""
    lines = []
    kind = rng.choice(["add", "add", "near", "mov", "chain", "sp", "sp", "spmov", "end"])
    if kind == "add":
        lines.append("add x15, x1, #%d" % rng.randrange(0x800, 0xe00, 8))
        base, lo = "x15", 0
    elif kind == "near":     # the span of its stores crosses the page 0x10 / 0x11 border
        lines.append("add x15, x1, #%d" % rng.choice([0xff0, 0xff8, 0xffc, 0xfff]))
        base, lo = "x15", 0
    elif kind == "mov":
        lines.append("mov x15, x1")
        base, lo = "x15", 0
    elif kind == "chain":
        lines += ["add x15, x1, #%d" % rng.randrange(0x800, 0xc00, 8), "add x14, x15, #%d" % rng.randrange(8, 0x100, 8)]
        base, lo = rng.choice(["x15", "x14"]), 0
    elif kind == "sp":
        lines.append("sub x14, sp, #64")
        base, lo = "x14", 0
    elif kind == "spmov":
        lines += ["mov x14, sp", "sub x14, x14, #96"]
        base, lo = "x14", 0
    else:                    # an alias that a register write ends: the later store must use the new value
        lines += ["add x15, x1, #%d" % rng.randrange(0x800, 0xc00, 8), "str x%d, [x15, #8]" % rng.choice(DATA),
                  "add x15, x15, #%d" % rng.randrange(8, 0x200, 8)]
        base, lo = "x15", 0
    stack = base == "x14" and kind in ("sp", "spmov")
    top = 24 if stack else 40
    for _ in range(rng.randrange(1, 6)):
        f = rng.choice(["str x", "str w", "strb w", "strh w", "stp x", "str q", "str d", "str s", "stur x", "stur w"])
        off = rng.randrange(0, top, 8)
        d = rng.choice(DATA)
        if f == "stp x":
            a, b = rng.sample(DATA, 2)
            lines.append("stp x%d, x%d, [%s, #%d]" % (a, b, base, off))
        elif f in ("str q", "str d", "str s"):
            lines.append("%s%d, [%s, #%d]" % (f, rng.randrange(0, 8), base, off if f != "str q" else off & ~15))
        elif f.startswith("stur"):
            lines.append("%s%d, [%s, #%d]" % (f, d, base, off - 4))
        else:
            unit = {"str x": 8, "str w": 4, "strh w": 2, "strb w": 1}[f]
            lines.append("%s%d, [%s, #%d]" % (f, d, base, off // unit * unit))
    if rng.random() < 0.3:    # the alias ends: a store through the register after the write goes to the new place
        lines += ["add %s, x1, #%d" % (base, rng.randrange(0x800, 0xa00, 8)), "str x%d, [%s, #8]" % (rng.choice(DATA), base)]
    return lines


def program(seed, nfuncs, rate=0.2):
    rng = random.Random(seed)
    asm = hfd.gen_program(seed, nfuncs).split("\n")
    out = []
    after_prologue = False
    for ln in asm:
        out.append(ln)
        s = ln.strip()
        if s.startswith("mov x20, x2") or (after_prologue is False and s.startswith("mov x29, sp")):
            after_prologue = True
            continue
        if after_prologue and s and not s.endswith(":") and not s.startswith((".", "b", "ret", "cbz", "cbnz", "tbz", "tbnz", "blr", "br ", "svc", "bl ",
                                                                           "movz x17", "add x17", "add x16", "movz x16", "ldp", "cmp", "ccmp", "fcmp",
                                                                           "tst", "subs", "adds", "ands", "bics", "negs", "cmn", "fccmp")) \
                and rng.random() < rate:
            out += snippet(rng)
    return "\n".join(out) + "\n"


VARIANTS = {}
for loc in (0, 1):
    for name, (al, spv, one) in {"off": (0, 0, 0), "alias": (1, 0, 0), "spv": (0, 1, 0), "one": (0, 0, 1), "all": (1, 1, 1)}.items():
        VARIANTS["%s%d" % (name, loc)] = {"A64_MARK_ALIAS": str(al), "A64_SP_VSTORES": str(spv), "ONE": one, "A64_HOT_FLAGS": "1",
                                          "A64_HOT_LOCALS": str(loc)}

DRIVER = hfd.DRIVER.replace(
    "static uint64_t h;",
    "extern uint8_t a64_dirty[];\nstatic uint64_t h;").replace(
    "        f_%(entry)08x(&c);",
    "        memset(a64_dirty, 0, 0x80);\n        f_%(entry)08x(&c);").replace(
    '        printf("%%d %%016llx %%016llx\\n", s, (unsigned long long)h1, (unsigned long long)h);',
    '        { char dd[0x31], ds[0x41]; for (int i = 0; i < 0x30; i++) dd[i] = a64_dirty[0x10 + i] ? \'1\' : \'0\';\n'
    '          for (int i = 0; i < 0x40; i++) ds[i] = a64_dirty[0x40 + i] ? \'1\' : \'0\'; dd[0x30] = 0; ds[0x40] = 0;\n'
    '          printf("%%d %%016llx %%016llx %%s %%s\\n", s, (unsigned long long)h1, (unsigned long long)h, dd, ds); }')
# (the data pages are 0x10-0x3f, printed first; the stack's, 0x40-0x7f, apart)


def lift_variant(words, entries, gen):
    sys.path[:0] = KIT
    hfd.lift_variant(words, entries, gen, True)
    import markalias
    import a64_lift
    files = sorted(glob.glob(os.path.join(gen, "code_*.c")))
    markalias.group_files(files, {})


def run_variant(tmp, name, words, entries, seeds):
    spec = VARIANTS[name]
    gen = os.path.join(tmp, "gen_%s" % name)
    env = dict(os.environ)
    env.update({k: v for k, v in spec.items() if k != "ONE"})
    env.pop("A64_FPX_BLOCK", None)
    hotfile = os.path.join(tmp, "hot.txt")
    with open(hotfile, "w") as f:
        f.write("".join("f_%08x\n" % e for e in sorted(entries)[:-1]))
    env["A64_HOT_FUNCS"] = hotfile
    import json
    sp = os.path.join(tmp, "spec_%s.json" % name)
    with open(sp, "w") as f:
        json.dump({"words": {str(k): v for k, v in words.items()}, "entries": sorted(entries), "gen": gen}, f)
    r = subprocess.run([sys.executable, "-I", os.path.abspath(__file__), "--lift", sp], env=env, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit("lift %s failed: %s" % (name, (r.stdout + r.stderr)[-2000:]))
    sys.path[:0] = KIT
    import toolchain
    cc = toolchain.find("clang", host=True)
    ents = sorted(entries)
    with open(os.path.join(gen, "driver.c"), "w", newline="\n") as f:
        f.write(DRIVER % {"decls": "".join("void f_%08x(Ctx *A64_NOESC);\n" % e for e in ents), "entry": ents[0]})
    fl = toolchain.native_target(host=True) + ["-march=x86-64-v3", "-ffp-contract=off", "-fno-strict-aliasing", "-O2", "-g0", "-mcx16",
                                               "-mllvm", "-capture-tracking-max-uses-to-explore=5000", "-DA64_POLLING", "-DA64_WRITE_TRACK",
                                               "-Wno-everything", "-I" + gen] + (["-DA64_MARK_ONE"] if spec["ONE"] else [])
    srcs = [os.path.join(gen, n) for n in sorted(os.listdir(gen)) if n.endswith(".c")]
    exe = os.path.join(gen, "t.exe")
    c = subprocess.run([cc] + fl + toolchain.native_link(host=True) + srcs + ["-o", exe], capture_output=True, text=True)
    if not os.path.exists(exe):
        raise SystemExit(c.stderr[-3000:])
    try:   # (a random loop can run for ever: such a program is skipped; the snippets' stores stay at x1 + 0x800 and up, where nothing is loaded)
        return subprocess.run([exe, str(seeds)], capture_output=True, text=True, timeout=30).stdout
    except subprocess.TimeoutExpired:
        return "TRAP timeout"


def main():
    if len(sys.argv) > 2 and sys.argv[1] == "--lift":
        import json
        spec = json.load(open(sys.argv[2]))
        lift_variant({int(k): v for k, v in spec["words"].items()}, spec["entries"], spec["gen"])
        return
    try:
        import capstone  # noqa: F401
        sys.path[:0] = KIT
        import toolchain
        toolchain.find("clang", host=True)
        assert os.name == "nt"
    except Exception as e:
        print("mark_passes_diff: skipped (needs capstone, llvm-mingw's clang and Windows: %s)" % e)
        return
    ap = argparse.ArgumentParser()
    ap.add_argument("--programs", type=int, default=4)
    ap.add_argument("--seeds", type=int, default=8)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--funcs", type=int, default=4)
    ap.add_argument("--keep", default="")
    ap.add_argument("--rate", type=float, default=0.2)
    a = ap.parse_args()
    root = a.keep or tempfile.mkdtemp(prefix="markdiff_", dir=os.environ.get("TMP"))
    os.makedirs(root, exist_ok=True)
    os.environ["DT_DLL_DIR"] = root
    dll = os.path.join(root, "a64emit.dll")
    if not os.path.exists(dll):
        cxx = toolchain_find()
        subprocess.run([cxx, "-std=c++20", "-O2", "-shared", "-o", dll, os.path.join(hfd.ENGINE, "third_party", "a64-kit", "lift", "a64emit.cpp"),
                        "-Wno-everything"] + native(), check=True)
    bad = skipped = 0
    for p in range(a.programs):
        tmp = os.path.join(root, "p%d" % (a.seed + p))
        os.makedirs(tmp, exist_ok=True)
        asm = program(a.seed + p, a.funcs, a.rate)
        words = hfd.assemble(asm, tmp)
        entries = {BASE + k * SPAN for k in range(a.funcs)}
        outs = {"off0": run_variant(tmp, "off0", words, entries, a.seeds)}
        ref = outs["off0"]
        if not ref.strip() or "TRAP" in ref or len(ref.split()) < 5:
            print("program %d: reference run bad: %r" % (a.seed + p, ref[:120]))
            skipped += 1
            continue
        outs.update({n: run_variant(tmp, n, words, entries, a.seeds) for n in VARIANTS if n != "off0"})
        def parts(o):
            rows = [ln.split() for ln in o.strip().split("\n")]
            return [(r[0], r[1], r[2]) for r in rows], [r[3] for r in rows], [r[4] for r in rows]
        r_state, r_data, r_stack = parts(ref)
        nmarks = sum(x.count("1") for x in r_data)
        for n, o in outs.items():
            st, da, sk = parts(o)
            if st != r_state:
                print("program %d: %s: registers or memory DIFFER from off0" % (a.seed + p, n))
                bad += 1
            if da != r_data:
                print("program %d: %s: the data pages' marks DIFFER from off0" % (a.seed + p, n))
                bad += 1
            if "spv" not in n and "all" not in n and sk != r_stack:
                print("program %d: %s: the stack pages' marks DIFFER from off0" % (a.seed + p, n))
                bad += 1
        print("program %d: %d variants, %d runs each, %d data-page marks in the reference" % (a.seed + p, len(outs), len(r_state), nmarks))
    print("mark_passes_diff: %s (%d programs skipped: a reference that does not end)" % ("FAIL (%d)" % bad if bad else "pass", skipped))
    if skipped == a.programs:
        bad += 1
    sys.exit(1 if bad else 0)


def toolchain_find():
    sys.path[:0] = KIT
    import toolchain
    return toolchain.find("clang++", host=True)


def native():
    import toolchain
    return toolchain.native_target(host=True) + toolchain.native_link(host=True)


if __name__ == "__main__":
    main()
