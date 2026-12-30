# Copyright (C) 2026 Sacrappy
"""HOT40: the hottest translated game functions on the critical path's jobs, from an all-thread sample (HOS_SAMPLE_ALL with
HOS_SAMPLE_NS and HOS_SAMPLE_JOBS), with the guest instruction count, the x86 the lift emitted, and where the sampled time sits.

  python hot40.py --scene Market@<samples>@<period ms> [--scene Field@...] --map HeyListen.map --exe HeyListen.exe
         --guest gcount.json [--top 40] [--out hot40.json]

Weights: a sample round is every thread once; a round is span / rounds ms (the sampler's own interval, ~3.4 ms), and a frame
is the scene's critical-path period (crit2.py cycle). CPU ms a frame is summed over threads (a parallel job counts every
participant), not chain time; the job's chain ms comes from crit2.py. Only samples tagged with a critical-path job count.
"""
import argparse, bisect, collections, json, re, subprocess, sys, os

OBJDUMP = os.environ.get("OBJDUMP", "E:/OOT/rl-devbuild/tools/llvm-mingw/bin/llvm-objdump.exe")
CRIT = {0x80083960, 0x8004fe90, 0x800b3ce0, 0x83b78d80, 0x80166100, 0x80048090, 0x83af59c0, 0x8007f6c0, 0x83ad04e0,
        0x800aff80, 0x800b73d0, 0x82bcfae0, 0x83af6150}
WAIT = ("spin_until_set", "sleep_away", "hos_slack_wait", "hos_cv_sleep", "mutex_lock", "hos_vcore_checkpoint", "hos_now_ns",
        "vc_acquire", "vc_free_for", "vc_cores", "vc_yield", "obj", "hos_thread_of")


def load_map(path):
    pat = re.compile(r"^\s*0001:([0-9a-f]+)\s+(\S+)\s+([0-9a-f]{16})\s", re.I)
    syms = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = pat.match(line)
            if m:
                syms.append((int(m.group(3), 16) - 0x140000000, m.group(2)))
    syms.sort()
    return [a for a, _ in syms], [n for _, n in syms]


def hclass(n):
    if n.startswith(("a64_fpx", "a64_vfx", "a64_vfpx", "a64_nat", "recomp_fp", "a64_fcmp", "recomp_fixed")):
        return "softfloat"
    if n.startswith(("a64_lookup", "a64_icall", "site_call", "a64_ret", "a64_poll", "hos_setjmp")):
        return "dispatch"
    if n.startswith(("hl_math", "_ZN2hl4math", "_ZNK2hl4math", "hl_gate")) or "hl::math" in n:
        return "native_unit"
    if n in WAIT or n.startswith(("spin_", "sleep")):
        return "wait"
    if n.startswith(("memcpy", "memset", "memmove", "ucrtbase", "ntdll")):
        return "libc"
    if n.startswith(("recomp_", "a64_")):
        return "rt_helper"
    return "host_other"


def xclass(txt, ctxreg):
    """one x86 instruction (AT&T, llvm-objdump) -> class: ctx_gpr / ctx_vreg / ctx_flags (the guest register file in memory),
    mark (the write watch's page marks), guest_mem (a load or store through the guest window), spill (the stack), glob (rip
    relative), call, branch (jumps and compares), fp_simd, int_alu, rr_mov"""
    m = txt.split(None, 1)
    op = m[0]
    rest = m[1] if len(m) > 1 else ""
    if op.startswith("call"):
        return "call"
    if op.startswith("j") or op.startswith(("cmp", "test", "ucomis", "vucomis", "comis", "vcomis")):
        mm = re.search(r"\((%\w+)", rest)
        if not (mm and ctxreg and mm.group(1) == ctxreg):
            return "branch"
    if re.match(r"mov[bwlq]?\s+\$0x1, \(%\w+,%\w+\)", txt):
        return "mark"
    mem = re.search(r"(-?0x[0-9a-f]+|-?\d+)?\((%\w+|%rip)(?:,(%\w+)(?:,\d)?)?\)", rest)
    if mem:
        base, idx = mem.group(2), mem.group(3)
        if base == "%rip":
            return "glob"
        if base == "%rsp":
            return "spill"
        if idx is None and base == ctxreg:
            d = int(mem.group(1), 0) if mem.group(1) else 0
            if 0 <= d < 0x100:
                return "ctx_gpr"
            if 0x100 <= d < 0x300:
                return "ctx_vreg"
            if 0x300 <= d < 0x400:
                return "ctx_flags"
            return "ctx_other"
        if idx is not None:
            return "guest_mem"
        return "guest_mem" if op.startswith(("mov", "vmov")) else "int_alu"
    if "%xmm" in rest or "%ymm" in rest:
        return "fp_simd"
    if re.match(r"mov[qlwb]?$", op) and rest.count("%") == 2 and "$" not in rest:
        return "rr_mov"
    if op.startswith(("shr", "shl", "sar", "and", "or", "xor", "lea", "add", "sub", "imul", "neg", "not", "movz", "movs", "cmov", "set", "bt", "mov", "inc", "dec", "adc", "sbb", "rol", "ror", "xchg", "bsr", "bsf", "lzcnt", "tzcnt", "popcnt", "mul", "div")):
        return "int_alu"
    return "other"


def disasm(exe, lo, hi):
    out = subprocess.run([OBJDUMP, "-d", "--no-show-raw-insn", "--start-address=0x%x" % (0x140000000 + lo),
                          "--stop-address=0x%x" % (0x140000000 + hi), exe], capture_output=True, text=True, errors="replace").stdout
    ins = []
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(.*?)\s*(#.*)?$", line)
        if m:
            ins.append((int(m.group(1), 16) - 0x140000000, m.group(2).strip()))
    return ins


def analyse_fn(exe, addrs, names, name, leaf):
    i = bisect.bisect_left(names_idx(names), name)
    return None


_NI = {}


def names_idx(names):
    return names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--scene", action="append", required=True)
    ap.add_argument("--map", required=True)
    ap.add_argument("--exe", required=True)
    ap.add_argument("--guest")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--out", default="hot40.json")
    a = ap.parse_args()
    addrs, names = load_map(a.map)
    nameat = {n: addrs[i] for i, n in enumerate(names) if n.startswith("f_") and "." not in n}
    cache = {}

    def sym(fr):
        r = cache.get(fr)
        if r is None:
            mod, _, off = fr.rpartition("+")
            r = mod
            if mod == "HeyListen.exe":
                i = bisect.bisect_right(addrs, int(off, 16)) - 1
                r = names[i] if i >= 0 else mod
            cache[fr] = r
        return r

    res = {}
    for sc in a.scene:
        label, path, period = sc.split("@")
        period = float(period)
        ids = set()
        selfc = collections.Counter(); incl = collections.Counter(); jobs = collections.defaultdict(collections.Counter)
        thr = collections.defaultdict(collections.Counter); hcl = collections.defaultdict(collections.Counter)
        leafrva = collections.defaultdict(collections.Counter); incode = collections.Counter()
        tot_all = 0
        for line in open(path, errors="replace"):
            head, _, stack = line.rstrip("\n").partition("|")
            sid, _, tn = head.partition(" ")
            try:
                ids.add(int(sid))
            except ValueError:
                continue
            fr = stack.split(";")
            tags = [x for x in fr if x.startswith("#")]
            if not tags:
                continue
            fn, _, ob = tags[-1][1:].partition(":")
            try:
                jf = int(fn, 16)
            except ValueError:
                continue
            if jf not in CRIT:
                continue
            frames = [x for x in fr if not x.startswith(("@", "#"))]
            nn = [sym(f) for f in frames]
            if not nn or nn[0].startswith(("ntdll", "KERNELBASE", "KERNEL32")):
                continue
            first = None; lead = None
            for k, x in enumerate(nn):
                if x.startswith("f_"):
                    first = x; lead = k; break
            if first is None:
                continue
            if lead == 0:
                hc = "code"
            else:
                h = nn[0]
                hc = hclass(h)
                if hc == "wait":
                    continue
            selfc[first] += 1; hcl[first][hc] += 1
            jobs[first]["%08x" % jf] += 1; thr[first][re.sub(r"\d+$", "", tn)] += 1
            if lead == 0:
                leafrva[first][int(frames[0].rpartition("+")[2], 16)] += 1
            seen = set()
            for x in nn:
                if x.startswith("f_") and x not in seen:
                    incl[x] += 1; seen.add(x)
        rounds = sorted(ids)
        span = rounds[-1] - rounds[0]
        dt = span / max(1, len(rounds) - 1)
        frames_n = span / period
        res[label] = dict(dt=dt, span=span, frames=frames_n, period=period, selfc=selfc, incl=incl, jobs=jobs, thr=thr, hcl=hcl, leafrva=leafrva)
        print(label, "rounds", len(rounds), "dt %.2f ms" % dt, "span %d ms" % span, "frames~%.0f" % frames_n, file=sys.stderr)
    # rank by the mean of the scenes' self ms a frame
    def ms(sc, c, k):
        r = res[sc]
        return c[k] * r["dt"] / r["frames"]
    keys = set()
    for sc in res:
        keys |= set(res[sc]["selfc"])
    rank = sorted(keys, key=lambda k: -sum(ms(sc, res[sc]["selfc"], k) for sc in res) / len(res))
    guest = json.load(open(a.guest)) if a.guest and os.path.exists(a.guest) else {}
    rows = []
    for k in rank[:a.top]:
        row = {"fn": k, "scenes": {}}
        for sc in res:
            r = res[sc]
            tot = r["selfc"][k] or 1
            row["scenes"][sc] = {"self_ms": ms(sc, r["selfc"], k), "incl_ms": ms(sc, r["incl"], k),
                                 "jobs": [(j, round(c / tot, 2)) for j, c in r["jobs"][k].most_common(3)],
                                 "threads": [(j, round(c / tot, 2)) for j, c in r["thr"][k].most_common(2)],
                                 "host": {h: round(c / tot, 3) for h, c in r["hcl"][k].most_common(6)}}
        # x86 emitted and where the in-code samples sit
        base = nameat.get(k)
        if base is not None:
            j = bisect.bisect_right(addrs, base)
            end = addrs[j] if j < len(addrs) else base + 4096
            if end - base > 3_000_000:
                end = base + 3_000_000
            ins = disasm(a.exe, base, end)
            ctxreg = None
            for _, t in ins[:60]:
                m = re.match(r"movq\s+%rcx, (%\w+)", t)
                if m:
                    ctxreg = m.group(1); break
            if ctxreg is None:
                ctxreg = "%rcx"
            cls = [xclass(t, ctxreg) for _, t in ins]
            # the instructions that build a mark's address belong to the mark: walk back from each mark store
            for i, c in enumerate(cls):
                if c == "mark":
                    q = i - 1
                    while q >= 0 and q > i - 5 and cls[q] in ("int_alu", "mov", "other") and re.match(r"(shr|and|lea|add|movq\s+0x\w+\(%rip\))", ins[q][1]):
                        cls[q] = "mark"; q -= 1
            static = collections.Counter(cls)
            at = {rva: c for (rva, _), c in zip(ins, cls)}
            starts = [rva for rva, _ in ins]
            dyn = collections.Counter()
            for sc in res:
                for rva, c in res[sc]["leafrva"][k].items():
                    p = bisect.bisect_right(starts, rva) - 1
                    dyn[cls[p] if p >= 0 else "other"] += c
            row["x86"] = {"n": len(ins), "bytes": end - base, "ctx": ctxreg, "static": dict(static), "dyn": dict(dyn)}
        g = guest.get(k[2:])
        if g:
            row["guest"] = g
        rows.append(row)
    json.dump({"rows": rows, "scenes": {s: {x: res[s][x] for x in ("dt", "span", "frames", "period")} for s in res}}, open(a.out, "w"), indent=1)


if __name__ == "__main__":
    main()
