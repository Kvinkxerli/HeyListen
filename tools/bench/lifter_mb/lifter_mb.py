# Copyright (C) 2026 Sacrappy

"""(TICK-055) Micro-benchmarks of the lifter's lowering on x86-64, game-free: synthetic AArch64 kernels (hand-encoded words)
lifted by the lifter's own pipeline (a64emit.translate -> a64_lift.op_text -> hot_text), once with the lift switches off
and once with them on, compiled with the hot pieces' flags against the build's guest model (nx2/rtgen.py) and timed.

    python -I tools/bench/lifter_mb/lifter_mb.py <out dir> [--switches A64_FPX_XMM,A64_LR_SCALAR] [--build-only]

(TICK-063) Kernels written as assembly (KER_ASM) are assembled by llvm-mingw's clang for aarch64 (no game code: the NavMesh-style
and vec3 kernels are the lifter test's synthetic sequences). `--switches A64_FPX_BLOCK` measures the speculative FP blocks.

(JOBS8) `--locals` compares instead the hot text as it is (registers in the context) with the same text of a function whose
general registers are C locals (A64_HOT_LOCALS: the hot passes first, then nx2/nativefp.py's localize_regs with the vector registers
and the flags left in the context), written back at the end of the function; the whole Ctx and the guest memory must come out equal.

(LIFT1) `--vlocals` compares the hot text with its vector registers in the context against the same text with every vector register
it names held as one 128-bit local (`__m128i vN_`, TotK's vlocals.py idea: loaded at entry, read whole by the FP blocks, written back
at the end), the general registers staying in the context in both; `--vcalls` puts a call of an external function (and, for the
locals, the store of the vector registers v0-v15 before it and their reload after, as the lifter's marks do) between the 8 repeats,
in both variants.

Writes <out>/lifter_mb.exe (run it there or copy it to another PC: `lifter_mb.exe [calls]`). Each kernel repeats its words
8 times in one function; the driver checks that both lowerings leave the same Ctx and guest memory, then times them
interleaved (best of 41 runs of <calls> calls) and prints ns per guest instruction. The FPX gate is marked likely in
both (the PGO profile lays the game's hot code out that way). Windows (VirtualAlloc of the guest window); needs
HOOKSHOT_MINGW (llvm-mingw).
"""
import argparse
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ENGINE = os.path.normpath(os.path.join(HERE, "..", "..", "..", "engine"))
sys.path[:0] = [os.path.join(ENGINE, "third_party", "a64-kit", "lift"), os.path.join(ENGINE, "third_party", "a64-kit", "tools"),
                os.path.join(ENGINE, "nx2")]
import toolchain  # noqa: E402

R = 8
KER = {
    # one dependent scalar FP chain on s0: FMUL s0,s0,s1; FADD s0,s0,s2; FMADD s0,s0,s1,s3; FSUB s0,s0,s2
    "fpchain": [0x1E210800, 0x1E222800, 0x1F010C00, 0x1E223800],
    # vec3 dot from memory: LDP s4,s5,[x0]; LDR s6,[x0,#8]; FMUL s7,s4,s1; FMADD s7,s5,s2,s7; FMADD s7,s6,s3,s7; STR s7,[x1]
    "dot3": [0x2D401404, 0xBD400806, 0x1E210887, 0x1F021CA7, 0x1F031CC7, 0xBD000027],
    # FDIV s0,s0,s1; FMUL s0,s0,s1
    "divmul": [0x1E211800, 0x1E210800],
    # FNEG s0,s1; FADD v2.4s,v0.4s,v3.4s; FNEG s1,s2 (a scalar result read whole)
    "fnegvec": [0x1E214020, 0x4E23D402, 0x1E214041],
    # LDR s0,[x0]; FADD s0,s0,s1; STR s0,[x0] (through guest memory)
    "ldst": [0xBD400000, 0x1E212800, 0xBD000000],
    # LDR q0,[x0]; FADD v1.4s,v0.4s,v1.4s (a Q load read whole)
    "ldq": [0x3DC00000, 0x4E21D401],
}
# (TICK-063) assembled kernels: the NavMesh crowd-step kernel's opening sequence (f_820e2520's shape: 4-lane sub/mul, DUP, FADDP,
# 2-lane add/mul), a vec3 leaf kernel (the model kernels' shape: EXT shuffles, 4- and 2-lane mul/sub, FADDP, scalar add), a
# scalar FP chain with an FCMP, and the dot product with FMLA by element. x0-x3 and sp point into the guest window.
KER_ASM = {
    "navmesh": """
ldr q20, [x1]
ldr q21, [x2]
fsub v1.4s, v21.4s, v20.4s
ldr d17, [x3]
ldp q7, q6, [sp, #32]
fmul v2.4s, v7.4s, v1.4s
fmul v1.4s, v6.4s, v1.4s
dup v3.2s, v2.s[2]
faddp v2.2s, v2.2s, v2.2s
fadd v22.2s, v2.2s, v3.2s
dup v2.2s, v1.s[2]
faddp v1.2s, v1.2s, v1.2s
fadd v24.2s, v1.2s, v2.2s
fmul v1.2s, v22.2s, v22.2s
fmul v2.2s, v24.2s, v24.2s
fadd v1.2s, v1.2s, v2.2s
fcmp s1, #0.0
""",
    "vec3leaf": """
ldr q1, [x0]
ldr q0, [x1]
ldr q2, [x2]
fsub v3.4s, v0.4s, v1.4s
fsub v4.4s, v2.4s, v1.4s
ext v0.16b, v3.16b, v3.16b, #12
ext v2.16b, v4.16b, v4.16b, #12
ext v0.16b, v0.16b, v3.16b, #8
ext v2.16b, v2.16b, v4.16b, #8
fmul v2.4s, v3.4s, v2.4s
fmul v0.4s, v4.4s, v0.4s
fsub v0.4s, v2.4s, v0.4s
mov v7.16b, v0.16b
ext v2.16b, v0.16b, v0.16b, #4
fmul v6.2s, v0.2s, v0.2s
mov v7.s[1], wzr
mov v0.16b, v2.16b
fmul v16.2s, v2.2s, v2.2s
faddp s8, v6.2s
fadd s9, s8, s16
fsqrt s9, s9
fdiv s10, s8, s9
""",
    "schain": """
fmul s0, s1, s2
fmadd s3, s0, s2, s1
fsub s4, s3, s0
fmul s5, s4, s4
fadd s6, s5, s1
fmsub s7, s6, s2, s5
fmul s8, s7, v2.s[1]
fcmp s8, s1
""",
    "dotelem": """
ldr q0, [x0]
ldr q1, [x0, #16]
ldr q2, [x0, #32]
fmul v3.4s, v0.4s, v1.s[0]
fmla v3.4s, v1.4s, v1.s[1]
fmla v3.4s, v2.4s, v1.s[2]
fmul v4.4s, v3.4s, v3.4s
faddp v4.4s, v4.4s, v4.4s
faddp s5, v4.2s
fsqrt s5, s5
""",
}
DRIVER = r"""
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "a64.h"
uint8_t a64_dirty[A64_DIRTY_PAGES];
void a64_poll(Ctx *c) { c->poll = 0; }
void hos_fpcr_follow(void) {}
void hos_fpcr_sync(Ctx *c) { (void)c; }
__attribute__((noinline)) void a64_mb_call(Ctx *c) { c->x[9] += 1; }
#define KER(n, k) void K_##n##_base(Ctx *); void K_##n##_new(Ctx *);
#include "kernels.h"
#undef KER
typedef void (*Fn)(Ctx *);
static double now(void) { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return (double)t.QuadPart / f.QuadPart; }
static void init(Ctx *c) {
    memset(c, 0, sizeof *c);
    c->fpcr = 0x01000000; c->fpsr = 0x9f;
    float v[8] = {1.5f, 0.999f, 0.001f, 0.5f, 1.25f, 2.5f, 3.75f, 0.0f};
    for (int i = 0; i < 8; i++) memcpy(&c->vreg[i][0], &v[i], 4);
    c->x[0] = 0x1000; c->x[1] = 0x2000; c->x[2] = 0x3000; c->x[3] = 0x3010; c->x[31] = 0x8000;
    for (int i = 8; i < 32; i++) for (int l = 0; l < 4; l++) { float f = 0.5f + 0.125f * (float)((i * 3 + l) % 7); memcpy((uint8_t *)c->vreg[i] + 4 * l, &f, 4); }
    float m[4] = {0.25f, 0.5f, 0.75f, 1.0f}; memcpy(A64_PTR(0x1000), m, 16); memset(A64_PTR(0x2000), 0, 64);
    float m2[12] = {1.5f, 2.5f, 0.75f, 1.0f, 0.5f, 1.25f, 3.0f, 0.25f, 2.0f, 1.75f, 0.125f, 4.0f};
    memcpy(A64_PTR(0x1010), m2, 48); memcpy(A64_PTR(0x3000), m2, 48); memcpy(A64_PTR(0x8020), m2, 48);
}
static double once(Fn f, int n) { Ctx c; init(&c); double t0 = now(); for (int i = 0; i < n; i++) f(&c); return now() - t0; }
int main(int argc, char **argv) {
    if (!VirtualAlloc((void *)A64_PTR(0), 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) { printf("no guest window\n"); return 2; }
    SetThreadAffinityMask(GetCurrentThread(), 1 << 2);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    const int n = argc > 1 ? atoi(argv[1]) : 100000;
    int bad = 0;
#define KER(name, k) { Ctx a, b; uint8_t ma[64], mb[64]; \
    init(&a); for (int i = 0; i < 100; i++) K_##name##_base(&a); memcpy(ma, A64_PTR(0x1000), 64); \
    init(&b); for (int i = 0; i < 100; i++) K_##name##_new(&b); memcpy(mb, A64_PTR(0x1000), 64); \
    const int same = !memcmp(&a, &b, sizeof a) && !memcmp(ma, mb, 64); bad += !same; \
    double tb = 1e9, tn = 1e9; \
    for (int r = 0; r < 41; r++) { double x = once(K_##name##_base, n), y = once(K_##name##_new, n); if (x < tb) tb = x; if (y < tn) tn = y; } \
    printf("%-10s base %6.3f ns/insn  new %6.3f ns/insn  (%+.1f%%)  state %s\n", #name, tb * 1e9 / ((double)n * k), \
           tn * 1e9 / ((double)n * k), 100.0 * (tn - tb) / tb, same ? "same" : "DIFFERENT"); }
#include "kernels.h"
    return bad != 0;
}
"""


CALL = "a64_mb_call(c);"
VL_LD = re.compile(r"a64_bk_ld\(c->vreg\[(\d+)\]\)")
VL_ST = re.compile(r"a64_bk_st\(c->vreg\[(\d+)\],")
VL_ANY = re.compile(r"c->vreg\[(\d+)\]")


def vlocal_text(parts, call):
    """(LIFT1) the repeats' texts (the hot text of one kernel pass each) joined, with the vector registers they name as 128-bit
    locals: a block's load of c->vreg[N] is the local, its commit assigns it (kept whole by A64_OPAQUE as a64_bk_st does), any other
    use (a helper's pointer, a word) goes through the local's address. With `call`, between two repeats the registers v0-v15 are
    stored, an external function called and the registers read again."""
    body = []
    for i, t in enumerate(parts):
        t = VL_LD.sub(lambda m: "v%s_" % m.group(1), t)
        t = VL_ST.sub(lambda m: "a64_mb_stl(&v%s_," % m.group(1), t)
        t = VL_ANY.sub(lambda m: "((uint64_t *)&v%s_)" % m.group(1), t)
        body.append(t)
    regs = sorted({int(n) for n in re.findall(r"\bv(\d+)_\b", "\n".join(body))})
    sync = ""
    if call:
        sync = ("\n" + " ".join("_mm_storeu_si128((__m128i *)c->vreg[%d], v%d_);" % (n, n) for n in regs if n < 16) +
                " a64_mb_call(c); " + " ".join("v%d_ = _mm_loadu_si128((const __m128i *)c->vreg[%d]);" % (n, n) for n in regs if n < 16) + "\n")
    decl = " ".join("__m128i v%d_ = _mm_loadu_si128((const __m128i *)c->vreg[%d]);" % (n, n) for n in regs)
    tail = " ".join("_mm_storeu_si128((__m128i *)c->vreg[%d], v%d_);" % (n, n) for n in regs)
    return decl + "\n" + (sync or "\n").join(body) + "\n" + tail


def main():
    p = argparse.ArgumentParser()
    p.add_argument("out")
    p.add_argument("--switches", default="A64_FPX_XMM,A64_LR_SCALAR")
    p.add_argument("--build-only", action="store_true")
    p.add_argument("--locals", action="store_true", help="the new variant is the hot text with general registers as locals (A64_HOT_LOCALS)")
    p.add_argument("--vlocals", action="store_true", help="(LIFT1) the new variant keeps the vector registers as 128-bit locals")
    p.add_argument("--vcalls", action="store_true", help="(LIFT1) with --vlocals: a call between the repeats, in both variants")
    p.add_argument("--native", action="store_true", help="(LIFT1) install nx2/nativefp.py's A64_NATIVE_FP text and helpers, as the game's lift has them")
    a = p.parse_args()
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    import build_emit
    dll = os.path.join(out, "a64emit.dll")
    cxx, cc = toolchain.find("clang++", host=True), toolchain.find("clang", host=True)
    if not os.path.exists(dll):
        subprocess.run([cxx, "-std=c++20", "-O2", "-shared", "-o", dll, os.path.join(ENGINE, "third_party", "a64-kit", "lift", "a64emit.cpp"),
                        "-Wno-everything"] + toolchain.native_target(host=True) + toolchain.native_link(host=True), check=True)
    build_emit.build = lambda force=False: dll
    import a64emit
    import a64_lift
    if a.native:   # (LIFT1) the game's hot text: A64_NATIVE_FP's helpers (nx2/nativefp.py), as the lift installs them
        import fastvec
        import nativefp
        nativefp.install()
    import a64_rtgen
    import rtgen
    rtgen.write(out)
    a64_rtgen.write(out)
    path = os.path.join(out, "a64_suyu.h")
    h = open(path, encoding="utf-8").read()
    old = "#define RECOMP_FPX_OPEN(c) (((c)->fpsr & 16u) && !((c)->fpcr & RECOMP_FPX_FPCR_MASK))"
    assert old in h, "the FPX gate's definition moved"
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(h.replace(old, "#define RECOMP_FPX_OPEN(c) __builtin_expect(((c)->fpsr & 16u) && !((c)->fpcr & RECOMP_FPX_FPCR_MASK), 1)"))
    switches = [s for s in a.switches.split(",") if s]
    used = {("add32", "add32", 2, 2), ("sub32", "sub32", 2, 2), ("mul32", "fma32", 2, 3), ("fma32", "fma32", 3, 3),
            ("div32", "div32", 2, 2), ("sqrt32", "sqrt32", 1, 1)}
    kernels = dict(KER)
    objdump = os.path.join(os.path.dirname(cc), "llvm-objdump.exe")
    for k, src in KER_ASM.items():   # (TICK-063: assembled by clang for aarch64)
        sp, op = os.path.join(out, k + ".s"), os.path.join(out, k + ".o")
        with open(sp, "w") as f:
            f.write(src)
        subprocess.run([cc, "--target=aarch64-w64-mingw32", "-c", sp, "-o", op], check=True)
        dis = subprocess.run([objdump, "-d", op], capture_output=True, text=True, check=True).stdout
        kernels[k] = [int(p[1], 16) for p in (l.split() for l in dis.splitlines()) if len(p) >= 2 and p[0].endswith(":") and len(p[1]) == 8]
    texts = {}
    for var, on in (("base", "0"), ("new", "1")):
        for s in switches:
            os.environ[s] = on
        tx = {}
        for k, words in kernels.items():
            t, fl = a64emit.translate([(0x1000 + 4 * i, w) for i, w in enumerate(words)])
            assert not any(fl), (k, fl)
            raw = "\n".join(a64_lift.op_text(x, used) for x in t)
            if a.locals and var == "new":   # (JOBS8) the hot passes, then the general registers as locals, all written back at the end
                import nativefp
                full = "void K_%s_new(Ctx *__restrict A64_NOESC c) {\n%s\n\x01A0\x01\n}\n" % (k, "\n".join([raw] * R))
                full = a64_lift.hot_text(full)
                saved = {n: os.environ.get(n) for n in ("A64_LOCAL_REGS", "A64_VBYTES", "A64_VMOVES")}
                os.environ["A64_LOCAL_REGS"] = "6"
                os.environ["A64_VBYTES"] = os.environ["A64_VMOVES"] = "0"
                vref, nativefp.VREG_REF = nativefp.VREG_REF, re.compile(r"(?!)")
                try:
                    tx[k] = nativefp.localize_regs(full, True, ([0xFFFFFFFF | (0xFFFFFFFF << 32)], [0xFFFFFFFF | (0xFFFFFFFF << 32)]))
                finally:
                    nativefp.VREG_REF = vref
                    for n, v in saved.items():
                        if v is None:
                            os.environ.pop(n, None)
                        else:
                            os.environ[n] = v
            elif a.vlocals:   # (LIFT1) one hot text a repeat; the new variant holds the vector registers in 128-bit locals
                part = a64_lift.hot_text(raw)
                if var == "base":
                    tx[k] = (("\n" + CALL + "\n") if a.vcalls else "\n").join([part] * R)
                else:
                    tx[k] = vlocal_text([part] * R, a.vcalls)
            else:
                tx[k] = a64_lift.hot_text(raw)   # (the whole kernel: the block pass joins statements)
        texts[var] = tx
    header = a64_lift.fpx_header(used)   # (the switches still on: the header with every helper)
    for s in switches:
        os.environ[s] = "0"
    with open(os.path.join(out, "a64_fpx.h"), "w", newline="\n") as f:
        f.write(header)
    for var, tx in texts.items():
        src = ["#include <math.h>", '#include "a64.h"', "void a64_mb_call(Ctx *A64_NOESC c);",
               "static inline __attribute__((always_inline)) void a64_mb_stl(__m128i *d, __m128i x) { A64_OPAQUE(x); *d = x; }"]
        for k, t in tx.items():
            if a.locals and var == "new":
                src.append("__attribute__((noinline)) " + t)
            elif a.vlocals:
                src.append("__attribute__((noinline)) void K_%s_%s(Ctx *__restrict A64_NOESC c) {\n%s\n}" % (k, var, t))
            else:
                src.append("__attribute__((noinline)) void K_%s_%s(Ctx *__restrict A64_NOESC c) {\n%s\n}" % (k, var, "\n".join([t] * R)))
        with open(os.path.join(out, "cases_%s.c" % var), "w", newline="\n") as f:
            f.write("\n".join(src) + "\n")
    with open(os.path.join(out, "kernels.h"), "w") as f:
        f.write("".join("KER(%s,%d)\n" % (k, len(v) * R) for k, v in kernels.items()))
    with open(os.path.join(out, "driver.c"), "w", newline="\n") as f:
        f.write(DRIVER)
    fl = toolchain.native_target(host=True) + ["-march=x86-64-v3", "-ffp-contract=off", "-fno-strict-aliasing", "-O2", "-g0", "-mcx16",
                                               "-mllvm", "-rotation-max-header-size=0", "-mllvm",
                                               "-capture-tracking-max-uses-to-explore=5000", "-DA64_POLLING", "-DA64_WRITE_TRACK",
                                               "-Wno-everything", "-I" + out]
    objs = []
    for s in ("cases_base.c", "cases_new.c", "a64_suyu.c"):
        o = os.path.join(out, s[:-2] + ".o")
        subprocess.run([cc] + fl + ["-c", os.path.join(out, s), "-o", o], check=True)
        objs.append(o)
    exe = os.path.join(out, "lifter_mb.exe")
    subprocess.run([cc] + fl + toolchain.native_link(host=True) + [os.path.join(out, "driver.c")] + objs + ["-o", exe], check=True)
    print("built", exe)
    if not a.build_only:
        sys.exit(subprocess.run([exe]).returncode)


if __name__ == "__main__":
    main()
