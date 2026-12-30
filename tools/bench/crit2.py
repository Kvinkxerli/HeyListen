# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""(CRIT1) The game chain's critical path, per frame, by item: a job function's run time, a hand-off gap, a thread's time
outside any job, polls.

    python -I tools/bench/crit2.py <jobtrace.txt> [--top 40] [--names <file with lines "80083960 name">] [--wait-lr]

A frame is one hand-over cycle: from the main thread's hand-over mark (JT_MARK 3, the first of a cluster of submits) to the
next. The path starts at the next hand-over on the main thread and goes back, as tools/bench/critpath.py: on a thread the
time since its last block is work; a block that a signal ended jumps to the signaller at the signal's time (the gap from the
signal to the waiter running again is the hand-off: wake, or a wait for a virtual core); a SleepThread poll jumps to its
setter; a block with no signaller stays on the thread. Each stretch of work is then split by the job the thread was running
(JT_JOB_B / JT_JOB_E, the native dispatcher's marks; the innermost job), and what is outside any job is named by the thread.
Printed: ms a frame on the path and the share of frames in which the item is on the path (any time), for jobs, thread time
outside jobs, and the gaps; then the gaps by caller; then, for each job function of the path, the ready-to-start delay of
its instances that the path crosses (JT_MARK 40 the job made ready, JT_JOB_B its start).
"""
import argparse, bisect, collections, os, statistics, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wakelat as W  # noqa: E402
import critpath as C  # noqa: E402

JOB_B, JOB_E, MARK = W.JOB_B, W.JOB_E, W.MARK


def job_segments(recs):
    """thread -> ([segment start], [(start, end, fn, obj, ready_t)]): the innermost job over time (fn None = outside any job)"""
    stk = collections.defaultdict(list)
    ev = collections.defaultdict(list)       # th -> [(t, fn, obj)] the innermost job from t on
    for t, ty, th, a, b in recs:
        if ty == JOB_B:
            stk[th].append((b & 0xffffffff, a))
            ev[th].append((t, b & 0xffffffff, a))
        elif ty == JOB_E:
            if stk[th]:
                stk[th].pop()
            top = stk[th][-1] if stk[th] else (None, None)
            ev[th].append((t, top[0], top[1]))
    return ev


CULL_OBJS = {0x1034665498, 0x10346654d0, 0x1034665508, 0x1034665540, 0x1034665578, 0x10346655b0}
POLL_LR = 0x8009a478   # the culling group's SleepThread polls (all six participants of a module group poll for the one still working)


def make_psetter(names, segs, ev, guest):
    """psetter for critpath.walk: a poll at POLL_LR waits for the other thread of the same job function that is still working
    (the least poll time in the episode), not for whatever signal or job end happened last (which is a bystander)"""
    polls = {th: sorted((x[0], x[1]) for x in sl if x[2] == "p") for th, sl in segs.items()}
    pends = {th: [x[1] for x in v] for th, v in polls.items()}
    ets = {th: [x[0] for x in v] for th, v in ev.items()}
    lrs = {}
    for th, sl in segs.items():
        for x in sl:
            if x[2] == "p":
                lrs[(th, x[1])] = x[4]

    def cur_fn(th, t):
        l = ev.get(th)
        if not l:
            return None
        i = bisect.bisect_right(ets[th], t) - 1
        return l[i][1] if i >= 0 else None

    def poll_in(th, b, e):
        v = polls.get(th)
        if not v:
            return 0
        i = bisect.bisect_left(pends[th], b)
        tot = 0
        while i < len(v) and v[i][0] < e:
            tot += min(v[i][1], e) - max(v[i][0], b)
            i += 1
        return tot

    def f(th, pb, e):
        if lrs.get((th, e)) != POLL_LR:
            return None
        fn = cur_fn(th, e)
        if fn is None:
            return None
        best = None
        for x in guest:
            if x == th or cur_fn(x, e) != fn:
                continue
            p = poll_in(x, pb, e)
            if best is None or p < best[0]:
                best = (p, x)
        if best is None or best[0] > 0.8 * (e - pb):
            return None
        return (e, best[1])
    return f


def frames_of(recs, main_th):
    hs = []
    for t, ty, th, a, b in recs:
        if ty == MARK and a == 3 and th == main_th:
            if not hs or t - hs[-1] > 100000:
                hs.append(t)
    return hs


_TS = {}
OBJS = None


def split_work(ev, th, b, e, out, main_th, names):
    """add the time of [b, e] on thread th to out: a job function (int) or ('out', thread name) outside any job"""
    lst = ev.get(th) or []
    ts = _TS.get(th)
    if ts is None:
        ts = _TS[th] = [x[0] for x in lst]
    out_key = ("out", W.short(names.get(th, "?")))
    i = bisect.bisect_right(ts, b) - 1
    t = b
    while t < e:
        while i + 1 < len(ts) and ts[i + 1] <= t:   # marks with the same stamp (a job that begins and ends at once): the last one holds
            i += 1
        fn = lst[i][1] if i >= 0 else None
        end = min(e, ts[i + 1]) if i + 1 < len(ts) else e
        if end <= t:
            end = e
        out[fn if fn is not None else out_key] += end - t
        if fn is not None and OBJS is not None:
            OBJS[(fn, lst[i][2])] += end - t
        t = end
        i += 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("trace")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--names", help="a local file with lines '<hex job function> <name>'")
    ap.add_argument("--objs", type=int, default=0, help="the top n (job function, object) items of the path")
    ap.add_argument("--no-psetter", action="store_true", help="the old heuristic for the culling polls")
    ap.add_argument("--csv", help="write a per-frame item table")
    a = ap.parse_args()
    nm = {}
    if a.names:
        for l in open(a.names):
            p = l.split(None, 1)
            if len(p) == 2:
                nm[int(p[0], 16)] = p[1].strip()
    names, hosts, recs = W.load(a.trace)
    segs, vsegs, events, _ = C.build(names, hosts, recs)
    guest = {i for i, n in names.items() if not n.startswith("host:")}
    main_th = next(i for i, n in names.items() if n == "sead::MainThread")
    ev = job_segments(recs)
    psetter = make_psetter(names, segs, ev, guest) if not a.no_psetter else None
    hs = frames_of(recs, main_th)
    tot = collections.Counter()
    seen = collections.Counter()
    hands = collections.defaultdict(list)
    global OBJS
    OBJS = collections.Counter() if a.objs else None
    vw = collections.Counter()
    jthr = collections.defaultdict(collections.Counter)
    lens = []
    rows = []
    for fb, fe in zip(hs, hs[1:]):
        if fe - fb > 40_000_000:
            continue
        work = []
        acc, hand, vwho = C.walk(names, segs, vsegs, events, fb, fe, main_th, guest, work, psetter)
        vw.update(vwho)
        out = collections.Counter()
        for th, b, e in work:
            o1 = collections.Counter()
            split_work(ev, th, b, e, o1, main_th, names)
            out.update(o1)
            for k, v in o1.items():
                if isinstance(k, int):
                    jthr[k][W.short(names.get(th, "?"))[:3]] += v
        item = collections.Counter()
        for k, v in out.items():
            if isinstance(k, int):
                item["job %08x" % k] += v
            else:
                item["outside jobs: " + k[1]] += v
        for k, v in acc.items():
            if not k.startswith("work "):
                item["gap: " + k] += v
        for k, v in item.items():
            tot[k] += v
            if v > 0:
                seen[k] += 1
        for k, v in hand.items():
            hands[k].extend(v)
        lens.append(fe - fb)
        rows.append(item)
    n = len(lens)
    if not n:
        sys.exit("no frame")
    print("%d frames, %.2f ms a cycle (mean); the path, ms a frame (share of frames on the path):" % (n, statistics.mean(lens) / 1e6))
    check = 0
    for k, v in sorted(tot.items(), key=lambda kv: -kv[1]):
        check += v
    for k, v in sorted(tot.items(), key=lambda kv: -kv[1])[:a.top]:
        label = k
        if k.startswith("job "):
            label = k + "  " + nm.get(int(k[4:], 16), "")
        print("  %-52s %7.3f  (%3.0f%%)" % (label, v / n / 1e6, 100 * seen[k] / n))
    print("  sum of all items %.3f ms (cycle mean %.3f)" % (check / n / 1e6, statistics.mean(lens) / 1e6))
    jobs = sum(v for k, v in tot.items() if k.startswith("job "))
    outs = sum(v for k, v in tot.items() if k.startswith("outside"))
    gaps = sum(v for k, v in tot.items() if k.startswith("gap"))
    print("  by class: jobs %.3f, outside jobs %.3f, gaps %.3f ms" % (jobs / n / 1e6, outs / n / 1e6, gaps / n / 1e6))
    print("\nhand-offs and polls on the path, by caller, waiter <- signaller (count a frame, mean us, us a frame):")
    rows2 = sorted(hands.items(), key=lambda kv: -sum(kv[1]))
    for (wk, lr, who, frm), v in rows2[:15]:
        print("  %-8s lr %-9x %-6s <- %-24s %5.2f  %7.1f  %7.1f" % (wk, lr, who, frm[:24], len(v) / n, statistics.mean(v) / 1e3, sum(v) / n / 1e3))
    print("\nvirtual-core waits on the path, waiter (prio, cores) behind holder (prio): us a frame")
    for (th, h, aa), v in sorted(vw.items(), key=lambda kv: -kv[1])[:12]:
        print("  %-12s (prio %3d, cores %#04x) behind %-22s (prio %3d): %7.1f" % (W.short(names.get(th, "?")), aa >> 8 & 0xff, aa & 0xff,
              W.short(names.get(h, "?")) if h >= 0 else "-", aa >> 16 & 0xff, v / n / 1e3))
    print("\nthe top job functions of the path by thread class (us a frame):")
    for k, v in sorted(tot.items(), key=lambda kv: -kv[1])[:14]:
        if k.startswith("job "):
            f = int(k[4:], 16)
            print("  %s %-22s " % (k, nm.get(f, "")) + " ".join("%s %.0f" % (t, x / n / 1e3) for t, x in jthr[f].most_common(6)))
    if a.objs:
        print("\nthe top (job function, object) items of the path, ms a frame:")
        for (fn, ob), v in OBJS.most_common(a.objs):
            print("  %08x obj %x  %.3f  %s" % (fn, ob, v / n / 1e6, nm.get(fn, "")))
        cg = sum(v for (fn, ob), v in OBJS.items() if fn == 0x80083960 and ob in CULL_OBJS)
        print("  the six objects of one module group of 80083960 (0x...5498 .. 0x...55b0, whose jobs poll on lr 0x8009a478): %.3f ms a frame" % (cg / n / 1e6))
        print("  all other 80083960 objects: %.3f ms a frame" % (sum(v for (fn, ob), v in OBJS.items() if fn == 0x80083960 and ob not in CULL_OBJS) / n / 1e6))
    if a.csv:
        keys = sorted(tot, key=lambda k: -tot[k])[:60]
        with open(a.csv, "w") as f:
            f.write("frame," + ",".join(keys) + "\n")
            for i, r in enumerate(rows):
                f.write("%d,%s\n" % (i, ",".join("%d" % r.get(k, 0) for k in keys)))


if __name__ == "__main__":
    main()
