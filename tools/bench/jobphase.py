# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""The chain of job phases from a HOS_JOBTRACE file (JOBS2): where the executors' time goes between and inside the phases.

    python -I tools/bench/jobphase.py <trace.txt> [--phase 8004fe90 ...] [--child 8007f6c0]

Reads the job begin / end records (the executors named BaseProcExecutor*) and prints:
  hand-over   the stretches of 3 to 400 us in which no executor ran a job (the barrier between two stages: the last job's end
              to the next stage's first start), by the pair of job functions around it; longer stretches are the main
              thread's own work and are only totalled
  wake-ups    the executors' blocked event waits: how long from the signal to the wait returning
  phases      for each --phase function: the runs of that function (a gap of 100 us ends one), their span, work, instances,
              executors used, the share of the six executors busy, the longest instance, and, where the dispatcher marked the
              jobs made ready (mark 40), the time from ready to start
  child       the player's actor job 0x800b3ce0 (its longest object) and the job it waits for at the event wait of the cloth
              start (0x80169ee0): when its first runner starts, the runners' lengths, how long the player works meanwhile and
              how long it waits
"""
import argparse, collections, os, statistics, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import jobtrace as J


def q(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(len(v) * p))] if v else 0


def med(v):
    return statistics.median(v) if v else 0


def line(name, v, unit="us", scale=1e3):
    v = [x / scale for x in v]
    return "  %-26s median %8.1f  p10 %8.1f  p90 %8.1f  (%d)" % (name + " " + unit, med(v), q(v, .1), q(v, .9), len(v))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("trace")
    ap.add_argument("--phase", action="append", default=[], help="a job function in hex (default: the usual phases)")
    ap.add_argument("--child", default="8007f6c0", help="the job function of the cloth start the player's job waits for")
    a = ap.parse_args()
    names, host, window, recs = J.load(a.trace)
    ex = {i for i, n in names.items() if n.startswith("BaseProcExec")}
    jobs, open_ = [], {}
    push = collections.defaultdict(list)
    for t, ty, th, ob, b in recs:
        if ty == 22:
            open_[(th, ob)] = (t, b & 0xffffffff)
        elif ty == 23:
            s = open_.pop((th, ob), None)
            if s and th in ex:
                jobs.append((s[0], t, th, ob, s[1]))
        elif ty == 21 and ob == 40:
            push[b].append((t, th))
    jobs.sort()
    if not jobs:
        print("no job records")
        return
    span = jobs[-1][1] - jobs[0][0]
    print("window %.2f s, %d executor jobs" % (span / 1e9, len(jobs)))

    # hand-over: stretches with no executor running a job
    gaps, end, fn = [], jobs[0][1], jobs[0][4]
    for j in jobs[1:]:
        if j[0] > end:
            gaps.append((end, j[0], fn, j[4]))
        if j[1] > end:
            end, fn = j[1], j[4]
    short = [g for g in gaps if 3000 <= g[1] - g[0] <= 400000]
    long_ = [g for g in gaps if g[1] - g[0] > 400000]
    print("\nhand-over (no executor running a job)")
    print("  3 to 400 us: %d stretches, %.1f ms, %.2f%% of the window" % (
        len(short), sum(g[1] - g[0] for g in short) / 1e6, 100 * sum(g[1] - g[0] for g in short) / span))
    print(line("stretch", [g[1] - g[0] for g in short]))
    print("  over 400 us (the main thread's own work): %d, %.1f ms" % (len(long_), sum(g[1] - g[0] for g in long_) / 1e6))
    by = collections.defaultdict(list)
    for g in short:
        by[(g[2], g[3])].append(g[1] - g[0])
    for (f1, f2), v in sorted(by.items(), key=lambda kv: -sum(kv[1]))[:8]:
        print("    %x -> %x: %5d x median %5.0f us, %.1f ms" % (f1, f2, len(v), med(v) / 1e3, sum(v) / 1e6))

    # wake-ups of sleeping executors
    r = J.build(names, host, recs)
    waits = r[0]
    lat, nblk = [], 0
    for e in ex:
        for w in waits.get(e, []):
            if w.e and w.kind == "event" and w.how & 3:
                nblk += 1
                if w.wake_t:
                    lat.append(w.e - w.wake_t)
    print("\nwake-ups: %d blocked event waits of the executors (%d with a known signal)" % (nblk, len(lat)))
    print(line("signal to return", lat))
    print("  summed over executors: %.1f ms a second" % (sum(lat) / 1e6 / (span / 1e9)))

    # phases
    for f in a.phase or ["8004fe90", "800aff80", "83af59c0", "80166100", "800b73d0"]:
        fn = int(f, 16)
        tg = [j for j in jobs if j[4] == fn]
        cl, cur = [], []
        for j in tg:
            if cur and j[0] > max(x[1] for x in cur) + 100000:
                cl.append(cur)
                cur = []
            cur.append(j)
        if cur:
            cl.append(cur)
        cl = [c for c in cl if len(c) >= 4]
        print("\nphase %x: %d runs, instances median %d" % (fn, len(cl), med([len(c) for c in cl])))
        if not cl:
            continue
        sp = [max(x[1] for x in c) - min(x[0] for x in c) for c in cl]
        wk = [sum(x[1] - x[0] for x in c) for c in cl]
        print(line("span", sp)); print(line("work", wk))
        print("  %-26s median %.2f" % ("executors busy of 6", med([w / s / 6 for w, s in zip(wk, sp)])))
        print(line("longest instance", [max(x[1] - x[0] for x in c) for c in cl]))
        lat = []
        for c in cl:
            for x in c:
                pm = [p for p in push.get(x[3] & ~1, []) if p[0] <= x[0] and x[0] - p[0] < 2000000]
                if pm:
                    lat.append(x[0] - pm[-1][0])
        if lat:
            print(line("ready to start", lat), "marked instances:", len(lat))

    # the player's actor job and its cloth child
    PF, CF = 0x800b3ce0, int(a.child, 16)
    tot = collections.Counter()
    for j in jobs:
        if j[4] == PF:
            tot[j[3]] += j[1] - j[0]
    if tot:
        P = tot.most_common(1)[0][0]
        rows = []
        for p in (j for j in jobs if j[3] == P and j[4] == PF):
            w = [x for x in waits.get(p[2], []) if x.e and p[0] <= x.b <= p[1] and x.lr == 0x80169ee0]
            if not w:
                continue
            w = w[0]
            wj = [j for j in jobs if j[2] == w.waker and w.wake_t and j[0] - 20000 <= w.wake_t <= j[1] + 20000]
            if not wj or wj[0][4] != CF:
                continue
            ins = sorted((j for j in jobs if j[3] == wj[0][3] and j[4] == CF and p[0] - 100000 <= j[0] <= p[1] + 100000), key=lambda j: j[0])
            d = sorted((j[1] - j[0] for j in ins), reverse=True)
            rows.append(dict(first=ins[0][0] - p[0], n=len(ins), d1=d[0], d2=d[1] if len(d) > 1 else 0, work=sum(d),
                             own=w.b - ins[0][0], wait=w.e - w.b, dur=p[1] - p[0], after=p[1] - w.e))
        print("\nthe player's job %x: %d runs waiting for the cloth start (job function %x)" % (P & 0xffffffffff, len(rows), CF))
        if rows:
            for k, nm in (("dur", "player's job"), ("first", "first runner starts after its start"), ("n", "runners"), ("d1", "longest runner"),
                          ("d2", "second longest runner"), ("work", "runners' work together"), ("own", "player works after the start"),
                          ("wait", "player waits"), ("after", "player works after the wait")):
                v = [r_[k] for r_ in rows]
                if k == "n":
                    print("  %-26s median %d" % (nm, med(v)))
                else:
                    print(line(nm, v))


main()
