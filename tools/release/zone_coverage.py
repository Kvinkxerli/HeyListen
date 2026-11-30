# Copyright (C) 2026 Sacrappy
"""How much of what players' games really drew, zone by zone, the pipeline notes of a prepared game folder cover.

    python -I zone_coverage.py <zones_map.csv> <zones_key.csv> <hookshot_pipelines.bin>... [--maps] [--version v0.4.4]

The two CSV files are the relay's per-zone usage (64-bit keys only: a program key, a pipeline "state" key, a bucketed
use count, how many reports, how many of them used the key within the map's arrival). A notes file
(hookshot_pipelines.bin, "HKPIPES2") holds one record per pipeline the game's start builds: its first three u64 are the
pipeline key, the program key and the variant. A zone key found in the notes is a pipeline the start has ready; one not
found is built in play (a stutter the first time). Keys are only comparable under one layout of the pipeline state (the
state stamp); the shader stamp is printed to show whether it matters.
"""
import argparse, collections, csv, os, struct


def notes(path):
    with open(path, "rb") as f:
        head = f.read(40)
        if head[:8] != b"HKPIPES2": raise SystemExit("%s: not a notes file" % path)
        fmt, keyv, size, state, tr = struct.unpack_from("<IIQQQ", head, 8)
        keys, progs = set(), set()
        while True:
            rec = f.read(size)
            if len(rec) < size: break
            k, p, _v = struct.unpack_from("<QQQ", rec, 0)
            keys.add(k); progs.add(p)
    return "%016x" % state, "%016x" % tr, keys, progs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("zones_map"); ap.add_argument("zones_key"); ap.add_argument("notes", nargs="+")
    ap.add_argument("--maps", action="store_true"); ap.add_argument("--version", default="")
    a = ap.parse_args()
    keys, progs, stamps = set(), set(), set()
    for p in a.notes:
        st, tr, k, pr = notes(p)
        keys |= k; progs |= pr; stamps.add(st)
        print("%s: state stamp %s, translator %s, %d pipelines, %d programs" % (os.path.basename(os.path.dirname(p)) or p, st, tr, len(k), len(pr)))
    print("notes together: %d pipeline keys, %d program keys; state stamps %s" % (len(keys), len(progs), ", ".join(sorted(stamps))))
    stamp_of = {}
    for r in csv.DictReader(open(a.zones_map, newline="")):
        stamp_of[(r["version"], r["vendor_id"], r["map"])] = (r["state_stamp"], r["shader_stamp"], int(r["reports"]))
    rows = [r for r in csv.DictReader(open(a.zones_key, newline="")) if not a.version or r["version"] == a.version]
    vend = {"4318": "NVIDIA", "4098": "AMD", "32902": "Intel"}

    def table(title, group):
        print("\n" + title)
        print("  %-46s %7s %7s %6s | %7s %7s %6s | %9s %7s" % ("", "states", "covered", "%", "arrival", "covered", "%", "programs", "covered"))
        agg = collections.OrderedDict()
        for r in rows:
            g = group(r)
            if g is None: continue
            d = agg.setdefault(g, {"s": set(), "a": set(), "p": set()})
            k = int(r["key_hex"], 16)
            if r["kind"] == "state":
                d["s"].add(k)
                if int(r["arrivals"]) > 0: d["a"].add(k)
            else: d["p"].add(k)
        for g, d in sorted(agg.items(), key=lambda x: -len(x[1]["s"])):
            cs, ca, cp = len(d["s"] & keys), len(d["a"] & keys), len(d["p"] & progs)
            pct = lambda c, n: "%5.1f" % (100.0 * c / n) if n else "    -"
            print("  %-46s %7d %7d %s | %7d %7d %s | %9d %7d" % (str(g)[:46], len(d["s"]), cs, pct(cs, len(d["s"])), len(d["a"]), ca, pct(ca, len(d["a"])), len(d["p"]), cp))

    table("by version, GPU vendor and state stamp", lambda r: "%s %s state %s" % (r["version"], vend.get(r["vendor_id"], r["vendor_id"]),
                                                                             stamp_of.get((r["version"], r["vendor_id"], r["map"]), ("?",))[0][:8]))
    table("by shader stamp (does the key depend on it?)", lambda r: "%s shader %s" % (vend.get(r["vendor_id"], r["vendor_id"]),
                                                                                     stamp_of.get((r["version"], r["vendor_id"], r["map"]), ("?", "?"))[1][:8]))
    ours = lambda r: stamp_of.get((r["version"], r["vendor_id"], r["map"]), ("?",))[0] in stamps
    table("all reports of the notes' state stamp, together", lambda r: "all vendors" if ours(r) else None)
    if a.maps:
        table("by map (reports of the notes' state stamp only)", lambda r: "%s %s" % (r["map"], vend.get(r["vendor_id"], r["vendor_id"])) if ours(r) else None)


main()
