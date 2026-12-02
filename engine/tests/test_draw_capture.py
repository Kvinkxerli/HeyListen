# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""(WP3 step 1) RX_VK_DRAW_CAPTURE: the capture-and-compare scaffold of the flat draw array (gpu/vk/draw_capture.h; no game or GPU).

By the text of gpu/vk/vk_replay.cpp: off by default; the flat record is made where the walk does not record (not a worker), before
the draw counter moves; the executed record is made right before every draw() call of the four draw ops, with the serial the
occlusion counters use; the comparison is made at the present. Then the header's logic is compiled and run (tests/test_draw_capture.cpp).

    python -I -B tests/test_draw_capture.py [--cxx clang++]
"""
import argparse
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def need(cond, why):
    if not cond:
        raise SystemExit("FAIL: " + why)


def check_source():
    rp = (ROOT / "gpu/vk/vk_replay.cpp").read_text(encoding="utf-8")
    on = rp[rp.index("bool drawcap_on()"):]
    on = on[:on.index("return on;")]
    need('getenv("RX_VK_DRAW_CAPTURE")' in on and on.count("getenv") == 1 and "static const bool on" in on,
         "the switch is read once, from RX_VK_DRAW_CAPTURE, and is off when unset (e && atoi(e) != 0)")
    need("e && atoi(e) != 0" in on, "off unless set to a non-zero number")
    # the flat record: not a worker, before the counter of the draw moves
    flat = rp.index("drawcap_flat(h.op, a, avail, s, occ_serial)")
    line = rp[rp.rindex("\n", 0, flat) + 1:rp.index("\n", flat)]
    need(line.strip().startswith("if (!worker && drawcap_is_draw(h.op) && drawcap_on())"), "the flat record's guard: " + line)
    need(rp.index("if (worker) occ_wserial++;", flat) - flat < 1400, "the flat record is not right before the counters move")
    # every one of the four draw ops: the key cleared, draw(), then the executed record (it carries the key draw() found: step 2)
    for op in ("NOP_DRAW", "NOP_DRAW_IDX", "NOP_DRAW_INDIRECT", "NOP_DRAW_MESH"):
        need("if (drawcap_on()) drawcap_exec(%s, da, s, worker ? occ_wserial : occ_serial);" % op in rp, "no executed record for " + op)
    need(len(re.findall(r"drawcap_exec\(NOP_\w+, da, s", rp)) == 4, "four executed records")
    need(len(re.findall(r"drawcap_draw_key = 0;[^\n]*\n\s*draw\(cmd, s, da\);\n\s*if \(drawcap_on\(\)\) drawcap_exec\(NOP_\w+, da, s, worker \? occ_wserial : occ_serial\);", rp)) == 4,
         "an executed record is not right after its draw()")
    # step 2: its own switch, off by default; the key is the one draw() left, and draw() leaves it from its own lookup
    dr = (ROOT / "gpu/vk/vk_draw.cpp").read_text(encoding="utf-8")
    k = dr[dr.index("bool drawcap_key_on()"):]
    k = k[:k.index("return on;")]
    need('getenv("RX_VK_DRAW_CAPTURE_KEY")' in k and "e && atoi(e) != 0" in k and k.count("getenv") == 1, "the key switch: read once, off when unset")
    m = dr[dr.index("bool drawcap_key_mask_on()"):]
    m = m[:m.index("return on;")]
    need('getenv("RX_VK_DRAW_CAPTURE_KEY_MASK")' in m and "e && atoi(e) != 0" in m and m.count("getenv") == 1, "the mask switch: read once, off when unset")
    need("prog_front_mask(*cp)" in dr and "m.amask >> k & 1" in rp, "the mask mode does not use the program's answer stages")
    # step 4: the marker is written by the host only on its own switch, uncounted, and the replay reads it outside a worker
    hn = (ROOT / "host/nvn_native.c").read_text(encoding="utf-8")
    need('getenv("RX_VK_DRAW_CAPTURE_LISTS")' in hn and "if (lists_marked()) call_mark(o, h, n);" in hn, "the host's list marker is not on its switch")
    cm = hn[hn.index("static void call_mark(nvn_cmd *o, uint64_t h, uint64_t n) {"):]
    cm = cm[:cm.index("\n}\n")]
    need("o->cmd_used = cu, o->hw_used = hu, o->last_rec = lr;" in cm and "->extra +=" in cm, "the list marker is counted in the accounting")
    need("if (!worker && drawcap_lists_on()) {" in rp and "list_walk.enter(p, h.size, a, avail, occ_serial)" in rp, "the replay does not read the list marker")
    need('getenv("RX_VK_DRAW_CAPTURE_LISTS")' in dr and "e && atoi(e) != 0" in dr, "the lists switch: off when unset")
    # step 5: compare only, own switch, off by default; nothing the rebuild makes is used by the replay
    need('getenv("RX_VK_DRAW_CAPTURE_DRYREBUILD")' in rp and "e && atoi(e) != 0" in rp[rp.index("bool dryrb_on()"):rp.index("bool dryrb_on()") + 200], "the dry rebuild switch: off when unset")
    need(rp.count("dryrb_compare(h, stop, ub0, cond0, serial0, total,") == 1 and "if (dryrb_on())" in rp, "the rebuild is not called once, on its switch")
    cmp_ = rp[rp.index("void dryrb_compare("):rp.index("const uint8_t* replay_handle(")]
    need("par_points.push_back" not in cmp_ and "ub_updates.push_back" not in cmp_, "the rebuild writes what the dry pass makes")
    # step 7: the marks compared on one switch and, on another, a dispatch whose program is known to write no image not looked up
    need('getenv("RX_VK_DRAW_CAPTURE_MARKSET")' in dr and 'getenv("RX_VK_DRY_MARK_SKIP")' in dr, "the step 7 switches are not read")
    need(dr.count("e && atoi(e) != 0") >= 4, "the switches are off when unset")
    need(rp.count("drawcap_dry_epoch++") == 2, "a dry pass does not bump the marks' epoch at each start")
    dm = dr[dr.index("void dry_mark_written(NvnState& s, bool compute, bool first) {"):]
    dm = dm[:dm.index("\n}\n")]
    need("if (drawcap_markset_on()) return dry_mark_written_cmp(s, compute, first);" in dm, "the compare mode is not behind its switch")
    need("if (skip_on)" in dm and "dry_no_images().count(pkey)" in dm and "prog_writes_images(*p)" in dm, "the skip is not on its switch, by the program object")
    # the cached answer is made only from a program found ready that writes no image, and the lookup follows for any other
    need(dm.index("program_for(s, ProgramKind::Compute, types)") > dm.index("dry_no_images().count(pkey)"), "the lookup is not after the cache")
    need("p->failed) return;\n    if (skip_on && !prog_writes_images(*p))" in dm, "a program not ready is cached")
    # step 8: the kept program answers looked for before the lock on their own switch (off by default); a hit takes no lock unless the
    # check is on, which asks program_for under the lock and compares
    need('env_on("RX_VK_DRAW_FRONT_UNLOCKED")' in dr and 'env_on("RX_VK_DRAW_LOOKUP_TIME")' in dr, "the step 8 switches are not read")
    fb = dr[dr.index("ProgFrontNow front_now{};\n        const bool use_front = !d.mesh"):]
    fb = fb[:fb.index("    if (dck) {\n        drawcap_draw_key")]
    need(fb.index("prog_front_find(s, types, &front_now) : nullptr;") < fb.index("ParLock lk(d.mesh);"), "the kept answers are not looked for before the lock")
    need("if (front && unlocked && !draw_check_on())" in fb and "if (!unlocked) front = use_front" in fb, "a hit without the lock is not only for the unlocked switch, without the check")
    need("if (cp != front) st_front_wrong++" in fb, "a kept answer is not compared with program_for's")
    # step 9: compare only: the build is timed and its content hashed after it, nothing is reused
    need('env_on("RX_VK_DRAW_DESCCMP")' in dr, "the descriptor compare switch is not read")
    need(dr.count("desc_cmp_note(s, p, why,") == 1 and dr.index("build_descriptors(s, p);   // (textures first used here") < dr.index("desc_cmp_note(s, p, why,"), "the content is not noted after the build")
    need("drawcap_draw_key = cp ? cp->key : 0;" in dr, "draw() does not leave its program key")
    need("if (drawcap_key_on() && rec.enabled) rec.key = drawcap_key_for(s, da.mesh);" in rp, "the flat record has no resolved key")
    need("if (drawcap_key_on()) rec.key = drawcap_draw_key;" in rp, "the executed record has no key")
    need("if (drawcap_on()) drawcap_frame_end((int64_t)presents);" in rp, "no comparison at the present")
    # the flat decode has the four ops
    fl = rp[rp.index("void drawcap_flat("):rp.index("void drawcap_exec(")]
    for t in ("nvn_p_draw>", "nvn_p_draw_idx>", "nvn_p_draw_indirect>", "nvn_p_draw_mesh>"):
        need(t in fl, "the flat decode lacks " + t)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    check_source()
    cxx = shutil.which(args.cxx)
    if not cxx:
        raise SystemExit("C++ compiler not found: " + args.cxx)
    env = dict(os.environ)
    env["PATH"] = str(Path(cxx).parent) + os.pathsep + env.get("PATH", "")   # (a MinGW compiler's runtime DLLs)
    with tempfile.TemporaryDirectory(prefix="draw-capture-") as tmp:
        exe = Path(tmp) / ("draw-capture.exe" if os.name == "nt" else "draw-capture")
        subprocess.run([cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
                        str(ROOT / "tests/test_draw_capture.cpp"), "-o", str(exe)], check=True, env=env)
        subprocess.run([str(exe)], check=True, env=env)
    print("draw capture: ok")


if __name__ == "__main__":
    main()
