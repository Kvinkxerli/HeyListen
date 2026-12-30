# Copyright (C) 2026 Sacrappy

"""(HeyListen native engine) Entry gates: a guest function the game calls directly, answered by a native module.

    python -I nx2/hl_gates.py <gen>            make the lifted code's gates what host/hl_*.c asks for (idempotent)
    python -I nx2/hl_gates.py <gen> --hash 80ba6d80 [...]    print the hash of those functions' lifted text

A function the game reaches only through a pointer needs no gate (host/hl_host.h HL_ANSWER: the runtime's lookup asks the
OS layer first). One that lifted code calls by name does: a module writes, in its host/hl_<module>.c,

    HL_GATE(80ba6d80, "3dc3022f619d8950") { ... return 1; }     /* int hl_gate_80ba6d80(Ctx *c): 1 when it answered */

and this script puts one line at the head of the lifted f_80ba6d80:

    { extern volatile int hl_gate_on_80ba6d80; extern int hl_gate_80ba6d80(Ctx *A64_NOESC);
      if (__builtin_expect(hl_gate_on_80ba6d80, 0) && hl_gate_80ba6d80(c)) return; }   /* hl gate 80ba6d80 */

so the translated body stays, runs whenever the gate is off or says 0, and is there to compare the native answer with.
The second argument is the hash of the lifted function's text the native code was written against (--hash prints it): the
gate is put in only when the text hashes so. Another game version or another lift leaves the function alone, with a
warning, and the module's switch then does nothing (hl_gate_on_<address> is never read).

With the gate, one line goes right before the function, which tells the OS layer at start that the gate is in:

    __attribute__((constructor)) static void hl_gate_in_80ba6d80(void) { ... hl_gate_present(0x80ba6d80ULL); }   /* hl gate 80ba6d80 */

so that a module whose gates must be on together (functions sharing state, half native and half translated otherwise)
switches them on only when every one of them is in the lifted code (host/hl_host.h hl_gates_in). Every function's hash
leaves out every gate's lines, its own and the next function's presence line.

The gates wanted are read from the host sources, so there is no second list to keep. A gate no source asks for any more is
taken out. Only the files whose text changes are written (and so recompiled). Applied after a lift by oot_patches.apply,
and before a build by the development scripts.
"""
import glob
import hashlib
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
HOST = os.path.join(HERE, "..", "host")
# HL_CHECK_GATE(804f5030, "<hash>"): a gate of a CHECK build only (JOBS13): asked for only when RX_STORE_LOG=1 (nx2/build.py),
# so a normal build's lifted text has no line for it
WANT_CHECK = re.compile(r'^HL_CHECK_GATE\(\s*([0-9a-f]{8})\s*,\s*"([0-9a-f]*)"\s*\)', re.M)
WANT = re.compile(r'^HL_GATE\(\s*([0-9a-f]{8})\s*,\s*"([0-9a-f]*)"\s*\)', re.M)
MARK = re.compile(r"^.*/\* hl gate ([0-9a-f]{8}) \*/\n", re.M)
HEAD = "void f_%s(Ctx *__restrict A64_NOESC c) {\n"
FORM = "form 3: gate line, presence line, step hooks"
NEXT = re.compile(r"^void f_[0-9a-f]{8}\(Ctx \*__restrict A64_NOESC c\) \{\n", re.M)


def gate_line(addr):
    return ("    { extern volatile int hl_gate_on_%s; extern int hl_gate_%s(Ctx *A64_NOESC); "
            "if (__builtin_expect(hl_gate_on_%s, 0) && hl_gate_%s(c)) return; }   /* hl gate %s */\n" % ((addr,) * 5))


def present_line(addr):
    return ("__attribute__((constructor)) static void hl_gate_in_%s(void) { extern void hl_gate_present(unsigned long long); "
            "hl_gate_present(0x%sULL); }   /* hl gate %s */\n" % ((addr,) * 3))


# Step hooks (host/hl_step.c HL_STEP_HOOK(80706be0, "<hash>", <vreg>, <probe>)): at the one float divide of f_<addr> that
# makes a time step from the engine's nominal frame rate (base / nominal), one line after it, so that the step is base x
# the host's measured frame time when the host publishes one (hos_frame_seconds_bits, a float's bits; 0: the game's own
# divide). With probe 1 it also tells the host the object (x19) whose +0xd58 is the game clock, and that the hook is in.
# The line carries the marker of the address plus one ("hl gate 80706be1": no function starts at an odd address), so a
# tree that does not ask for it (an older hl_gates.py too) takes it out as a stale gate: the lifted work folder is shared
# by every worktree, and a tree whose host lacks the two symbols must still link. Both or neither: all the step hooks a
# tree asks for go in only when every one of them can (one divide timed and the other stepping 1/60 s would run the
# game's two clocks apart).
WANT_STEP = re.compile(r'^HL_STEP_HOOK\(\s*([0-9a-f]{8})\s*,\s*"([0-9a-f]*)"\s*,\s*(\d+)\s*,\s*([01])\s*\)', re.M)
STEP_DIVIDE = "    _v=a64_fpx_div32_div32(c,_a,_b);\n    a64_vset64(c->vreg[%s],_v);}"


def step_id(addr):
    return "%08x" % (int(addr, 16) + 1)


def step_line(addr, probe):
    return ("    { extern volatile uint32_t hos_frame_seconds_bits; const uint32_t _hs = hos_frame_seconds_bits; if (_hs) { "
            "float _base, _secs; uint32_t _w; memcpy(&_base,&_a,4); memcpy(&_secs,&_hs,4); _base *= _secs; "
            "memcpy(&_w,&_base,4); _v = _w; }%s }   /* hl gate %s */\n"
            % (" extern volatile uint64_t hos_step_probe; hos_step_probe = c->x[19];" if probe else "", step_id(addr)))


def wanted_steps(host=HOST):
    """{address: (hash, vreg, probe)} of every HL_STEP_HOOK in host/hl_*.c"""
    out = {}
    for path in sorted(glob.glob(os.path.join(host, "hl_*.c"))):
        with open(path, encoding="utf-8", errors="replace") as f:
            for addr, h, reg, probe in WANT_STEP.findall(f.read()):
                out[addr] = (h, reg, probe == "1")
    return out


def step_site(s, addr, reg):
    """the offset in s where f_<addr>'s step hook line goes (right after its divide), or None"""
    span = body_of(s, addr)
    if span is None:
        return None
    body = s[span[0]:span[1]]
    divide = STEP_DIVIDE % reg
    if body.count(divide) != 1 or body.count("a64_fpx_div32_div32") != 1:
        return None
    return span[0] + body.index(divide) + len("    _v=a64_fpx_div32_div32(c,_a,_b);\n")


# Movie hooks (host/hl_step.c HL_MOVIE_HOOK(83b7c710, "<hash>", <offset>)): at the one "+1" of the count a movie player keeps
# at +<offset> of itself (x20), one line after the add, so that the count grows by hos_movie_frames(player) instead: the
# frames' time in 60ths above a 60 cap, 1 otherwise. A call and no branch (the function's PGO record stays). The marker is
# the address plus one, as a step hook's, so a tree that does not ask for it takes it out.
WANT_MOVIE = re.compile(r'^HL_MOVIE_HOOK\(\s*([0-9a-f]{8})\s*,\s*"([0-9a-f]*)"\s*,\s*(\d+)\s*\)', re.M)
MOVIE_ADD = ("    c->x[8]=recomp_load32(c,c->x[20] + %d);\n"
             "    { uint64_t _a=c->x[8], _b=1ULL; uint64_t _r=_a+_b; _r&=0xFFFFFFFFULL; c->x[8]=_r; }\n")


def movie_line(addr):
    return ("    { extern uint32_t hos_movie_frames(uint64_t); c->x[8] = (c->x[8] - 1 + hos_movie_frames(c->x[20])) & 0xFFFFFFFFULL; }"
            "   /* hl gate %s */\n" % step_id(addr))


def wanted_movies(host=HOST):
    """{address: (hash, offset)} of every HL_MOVIE_HOOK in host/hl_*.c"""
    out = {}
    for path in sorted(glob.glob(os.path.join(host, "hl_*.c"))):
        with open(path, encoding="utf-8", errors="replace") as f:
            for addr, h, off in WANT_MOVIE.findall(f.read()):
                out[addr] = (h, int(off))
    return out


def movie_site(s, addr, off):
    """the offset in s where f_<addr>'s movie hook line goes (right after the count's add), or None"""
    span = body_of(s, addr)
    if span is None:
        return None
    body = s[span[0]:span[1]]
    add = MOVIE_ADD % off
    if body.count(add) != 1:
        return None
    return span[0] + body.index(add) + len(add)


# Lift hooks: the ports of upstream Hookshot's fixes for the game's systems that count updates instead of time above a 60
# cap (upstream edits the lifted text in nx2/oot_patches.py; the lifted work folder is shared here, so each is lines put
# in after an anchor the function's text has once, its body and hash unchanged). A kind a macro in host/hl_*.c:
# - HL_SOUND_HOOK(80435300, "<hash>"): the sound manager's job. At its head: return at once while hos_oot_sound_gate
#   (host/hl_high_fps.c) says so (the job at 60 Hz above a 60 cap); after its load of the game step: that step through
#   hos_oot_sound_step (a whole one while the gate holds the job to whole steps).
# - HL_BGM_HOOK(83373400, "<hash>"): (Longshot eb5ba6e2 / Hookshot bf802502, CraftyCorvid) the music manager's update, run inside
#   the sound job, so at 60 Hz too: at its head hos_oot_bgm_begin (takes the change flags the sound gate held back); after its
#   two loads of the time object's step (+16) and seconds (+24) both through hos_oot_sound_step / hos_oot_sound_seconds (a
#   whole step while the gate holds the job); after each of its four reads of the battle manager's change flags (x26 + 2200)
#   that byte with the held ones, hos_oot_bgm_flags (the battle music stopped after a fight above 60 fps).
# - HL_TURN_HOOK(8263e8e0, "<hash>"): (Longshot 3ab8cae6 / Hookshot 93a8bff3, PirateKingIsh; Gohma) the steering update's two
#   clamps of the saved rate (+36), vreg 1 = turn x rate and vreg 0 = turn x step (vreg 8): above 60 fps, 0 < step < 1, each is
#   the division instead (the turn was already scaled by the step, so the saved rate kept rate x step squared). Each multiply
#   is jumped over by a line before it that does the division when the step is under 1, and a label after it.
# - HL_HORSE_HOOK(82c59eb0, "<hash>"): (Longshot 8e8a06db, CraftyCorvid; Epona's fences) between the jump state machine's test of
#   its step (vreg 10) against 1 and its branch past the slow-motion branch: a step that is the whole frame's (the time
#   object's, hos_oot_horse_whole_step) takes that branch too.
# - HL_FLOOR_HOOK(80159dc0, "<hash>", "L_8015a39c"): (Longshot 4f755527, CraftyCorvid; the Shadow Temple's barge) a character
#   module's test of the physics' 1/dt (+40) against 100 and its branch to the tenth of a moving floor's velocity (the label
#   given): that branch is skipped above a 60 cap on a frame under a 60 fps one unless hos_oot_floor_carry_slow says time is slow.
# - HL_SOLVER_HOOK(838ceb80, "<hash>"): after the cut of frame step x the solver's steps a 60 fps frame + 0.001, stored to
#   the solver's +712: the count through hos_oot_solver_steps (rounded up while the step is under 1).
# - HL_WHOLE_HOOK(80a87e50, "<hash>", <reg>, "<key>"): after the function's cut of an amount of the frame step (vreg 0's
#   float) to whole frames into x<reg>, that count made hos_frame_whole(<key>, the amount, the game's count) (host/hl_step.c):
#   the fractions carried per counter (<key>, the counter's or its object's guest address) above a 60 cap. The cut is the
#   function's one; where it makes the same cut more than once, the one stored to <key> right after it. A third argument
#   "u" is for an unsigned cut (the conversion's flag 0: a counter the game keeps unsigned), "u<N>" for the unsigned cut that
#   the addition to x<N> follows (a function with another unsigned cut followed by another register's addition).
# - HL_HEAP_HOOK(804566e0, "<hash>"): (Hookshot 1b695334, #2451) the four allocations of the material block's rebuild that the
#   game does not check: its two CPU buffers (the heap's tryAlloc through a pointer, return addresses 0x80456910 and
#   0x80456da4) and its two GPU-memory calls (f_80522050, 0x80456f1c and 0x80457098), each tried again in the heap's parents
#   when it failed (host/hl_heap_retry.c). Upstream replaces those lines; here the game's own line stays, between a line
#   before it (which saves the arguments and may refuse the call, for the test switch: "if (pre) x0 = 0; else {") and a line
#   after it ("}" and the retry), so that taking the hook out leaves the lift as it was.
# - HL_NEW_HOOK(8005ebe0, "<hash>") and HL_NEW_HOOK(8005eca0, "<hash>"): the game's operator new (f_8005ebe0: x0 size, x1 heap or 0
#   for the thread's current heap, x2 alignment) and aligned_alloc (f_8005eca0). The null result is told once with what is known
#   (host/hl_alloc_null.c: the heap, its size and free size, the size asked, the caller). f_8005ebe0 has three ways to a null: no
#   heap to take from (a line before its epilogue), and the heap's own tryAlloc, which it jumps to: that jump becomes a call and a
#   test of x0 (a line before it; the original jump stays behind it, never reached). f_8005eca0: its failure path, before the
#   errno call. Nothing changes for a block that was made.
# - HL_DRIVE_HOOK(804f5030, "<hash>"): (Longshot d30b9479 / Hookshot 72f2a07c, CraftyCorvid; Link's pull-up onto a ledge) a rigid
#   body's update before the physics step, on its path for a body driven to a target, in the function twice (the body loaded into
#   x23 or x24 from the controller's +240): a call hos_oot_drive_target(controller x20, body, the time object's slot) between the
#   body's load and the reads of the target (+0x3c), which may carry last update's shortfall into it (host/hl_high_fps.c).
# - HL_LOOP_HOOK(802cfca0, "<hash>"): (Longshot 6aa5d653 / Hookshot f02132ec, cuecuemoar; the frozen Zoras) an animation entry's
#   clock (x20: flags +0, time +4, speed +12, start +16, end +20): its two advances multiply the step (vreg 8) by the entry's
#   speed; a line before each puts hos_loop_step's step (whole frames for a loop of one frame or less) in vreg 8 and a line after
#   the multiply puts the game's back (host/hl_step.c).
# - HL_POSE_HOOK(80944aa0, "<hash>"): (the same) the one store of the time a skeleton is drawn at (x22 +0, its range +4, +8): a
#   line after it stores hos_loop_pose's time over it (a loop of one frame or less is drawn at its start).
# - HL_SONG_HOOK(832b2af0, "<hash>"): (Longshot 10010630 / Hookshot 23777491, CraftyCorvid; the ocarina's notes) a song's
#   playback's call to f_832b7b50 (is the note flag set), found by its return address: a line after it makes the result
#   hos_oot_song_cue(site, x0): a set flag read again before the sound job ran again reads clear (host/hl_high_fps.c). The
#   two playbacks, f_832b2af0 (site 0) and f_832b2dc0 (site 1), have their own hooks.
# - HL_OCB_HOOK(832b9880, "<hash>"): (Longshot c88f70440, SadTransGirl, #1814; Castle Town's market) the OptimizeChangeBank preload
#   manager's update, at its label L_832b9dc8 (the unit it chose is in x21, bit 31 of w21: none; the manager in x19): the choice
#   goes through hos_oot_ocb_pick (host/hl_ocb_hold.c) before the update tests it. A line after the label, once.
# - HL_TALK_HOOK(826df3c0, "<hash>", <event>): (HeyListen, a diagnostic: host/hl_talklog.c) a call at the entry of a function,
#   hos_oot_talk_event(<event>) with nothing but the number: 0 the talk request, 1 the walk-back's start, 2 its end, 3 one of
#   its updates (host/oot_talk_log.h has what the host does with them). The function is not changed otherwise.
# - HL_NAVITURN_HOOK(808b5ff0, "<hash>,<hash>"): (HeyListen; the sign text's 6 s wait above 120 fps) at the entry of the core of
#   Navi's turn toward Link (host/hl_high_fps.c, hos_oot_navi_turn): above a cap of 60 the core runs at 60 Hz with the arguments
#   (seconds, step) of a whole step, called from the hook itself so that its result (w0, which its callers read) is kept; on the
#   frames between it returns at once with that kept result. The game's call otherwise.
# - HL_WRAP_HOOK(800219e0, "<hash>[,<hash>]"): (HeyListen; host/hl_wrap.c, the ground for modules such as co-op) host code before and
#   after the WHOLE function. At its head: when hl_wrap_active (a module registered something) and the registry has this address, the
#   head calls hl_wrap_enter (the before callback, the arguments x0-x7 in the Ctx may change), runs the function by calling itself
#   once (a thread-local flag sends that second entry past the hook; a recursive call of the game is wrapped too), then hl_wrap_leave
#   (the after callback sees the result x0). Nothing registered: one load and a branch, the function as it was. The hash is of the
#   function's text in the form the lift writes for a hooked function (the context kept); both forms of the lift are listed.
# - HL_PROBE_HOOK(81b5a3c0, "<hash>", "<label> ..."[, <base>]): (HeyListen, a measurement: host/hl_math.c) a call
#   hl_math_probe_hit(c, base + i) after the head of each loop label listed (i its place in the list, from 0): which loops of a
#   long function run, how often. A label written "A>B" calls hl_math_probe_jump(c, base + i) instead and goes to the label B
#   of the same function when it returns non-zero (the contact solver's native rows: host/hl_math.c).
#   A token "*" puts the same hit after every atomic OR / add on a 32-bit word of the function (a wake after a store: host/hl_cull.c).
# Each goes in only where its function's text hashes as recorded, both lines of a kind or none. The marker is the address
# plus one, as a step hook's (one hook a function), so a tree that does not ask for it takes it out as a stale gate.
def probes_on():
    """HL_PROBES=1 where the lift's gates are made: a build for a measurement keeps the probes that only measure (HL_PROBED_HOOK, a label written with a trailing ~)"""
    # HL_PROBES=1 (unset: off): where the lift's gates are made, a build for a measurement keeps the lift's probes that only measure (the culling item's 541 block heads, HL_CULL_PROF; the physics loops' counters, HL_MATH_PROBE_SOLVER / HL_MATH_PROBE_CLOTH / HL_DRV_PROBE); the shipped lift has no call at them
    return os.environ.get("HL_PROBES", "").strip().lower() in ("1", "on", "true", "yes")


WANT_LIFT = re.compile(r'^HL_(SOUND|SOLVER|WHOLE|HEAP|NEW|BGM|TURN|HORSE|FLOOR|DRIVE|LOOP|POSE|SONG|OCB|TALK|NAVITURN|WRAP|PROBE|PROBED|SCAN)_HOOK\(\s*([0-9a-f]{8})\s*,\s*"([0-9a-f,]*)"((?:\s*,\s*(?:\d+|"[^"\n]*"))*)\s*\)',
                       re.M)
# (a probe token "*": the lifted atomic OR / add on a 32-bit word, as the lift writes it, a whole line from its start)
ATOMIC_RE = re.compile(r"^\{ uint64_t _a = c->x\[\d+\]; uint32_t \*_p = \(uint32_t \*\)A64_PTR\(_a\); uint32_t _o = __atomic_fetch_(?:or|add)\([^\n]*\n", re.M)
CUT = "    c->x[%d]=recomp_fp_to_int(c->vreg[0][0]&UINT64_C(0xffffffff),32,32,1,3,c->fpcr,&c->fpsr);\n"
SOUND_SLOT = "g_module_base + 0x80435000ULL + (int64_t)75927552"   # (the page of the step's pointer, whose +2192 holds it)
SOUND_LOAD = ("    c->x[8]=" + SOUND_SLOT + ";\n"
              "    { uint64_t _r = ((uint64_t)0 | ((c->x[0]) << 0)); c->x[19] = _r; }\n"
              "    c->x[8]=recomp_load64(c,c->x[8] + 2192);\n"
              "    c->x[8]=recomp_load64(c,c->x[8] + 0);\n"
              "    { { uint64_t _v=recomp_load32(c,(c->x[8]+16ULL)); a64_vset64(c->vreg[0],_v); } }\n")
BGM_TIME = ("    { { uint64_t _v=recomp_load32(c,(c->x[8]+16ULL)); a64_vset64(c->vreg[8],_v); } }\n"
            "    { { uint64_t _v=recomp_load32(c,(c->x[8]+24ULL)); a64_vset64(c->vreg[9],_v); } }\n")
BGM_FLAGS = "    c->x[8]=recomp_load8(c,c->x[26] + 2200);\n"   # (the update's four reads of the change flags)
TURN_MULS = ("    {uint64_t _a=0,_b=0,_z,_v;memcpy(&_a,c->vreg[0],4);memcpy(&_b,c->vreg[1],4);_z=(_a^_b)&0x80000000ULL;\n"
             "    _v=a64_fpx_mul32_fma32(c,_a,_b,_z);\n"
             "    a64_vset64(c->vreg[1],_v);}\n")
TURN_MULS2 = ("    {uint64_t _a=0,_b=0,_z,_v;memcpy(&_a,c->vreg[0],4);memcpy(&_b,c->vreg[8],4);_z=(_a^_b)&0x80000000ULL;\n"
              "    _v=a64_fpx_mul32_fma32(c,_a,_b,_z);\n"
              "    a64_vset64(c->vreg[0],_v);}\n")
HORSE_TEST = "    a64_vset64(c->vreg[9],0x3f800000ULL);\n    { if (!a64_fcmp32(c,c->vreg[10],c->vreg[9])) "   # (its line goes on)
HORSE_BRANCH = "if (!c->n) { goto L_82c5ae48; }\n"
FLOOR_TEST = ("    { { uint64_t _v=recomp_load32(c,(c->x[8]+40ULL)); a64_vset64(c->vreg[0],_v); } }\n"
              "    c->x[8] = 0x42c80000ULL;\n"
              "    c->x[8] &= 0xFFFFFFFFULL;\n"
              "    { a64_vset64(c->vreg[1],0); memcpy(&c->vreg[1][0],&c->x[8],4); }\n")
FLOOR_FCMP = "    { if (!a64_fcmp32(c,c->vreg[0],c->vreg[1])) "   # (its line goes on, then the branch)
FLOOR_BRANCH = "if ((c->n == c->v) && !c->z) { goto %s; }\n"
SOLVER_STORE = "    recomp_store32(c,c->x[0] + 712,c->x[1]);\n"
WHOLE_STORE = "    recomp_store32(c,%s,c->x[%d]);\n"
WHOLE_TIMES_LOAD = "    c->x[%d]=recomp_load32(c,c->x[19] + 76);\n"   # (the water's substeps, loaded right before the cut of the frame)
# (the unsigned cut's addition of the elapsed counter: "u<N>" anchors on the cut followed by the addition to x<N>)
WHOLE_ADD = ("    { uint64_t _a=c->x[%d],_b=((uint64_t)(uint32_t)(((uint32_t)(c->x[8])) << 0)),_r=_a+_b; _r&=0xFFFFFFFFULL; "
             "c->x[8]=_r; }\n")


# (the slot scan 0x80364080, HL_SCAN_HOOK: the line that makes the slot's address, the lock call, the unlock call)
SCAN_SLOT = "    { uint64_t _r = c->x[10] + (uint64_t)((int64_t)(int32_t)c->x[8] * (int64_t)(int32_t)c->x[27]); c->x[23] = _r; }\n"
SCAN_LOCK_CALL = "c->x[30] = 0x80364244ULL; f_851047f0(c);\n"
SCAN_UNLOCK = "c->x[30] = 0x80364208ULL; f_851048a0(c);\n"


# (Link's driven body: the path's two copies, the body loaded into x23 or x24, then the target's reads: the line goes after the load)
DRIVE_REGS = (23, 24)
DRIVE_READ = ("    c->x[%d]=recomp_load64(c,c->x[20] + 240);\n"
              "    { uint64_t _b=c->x[20]; int64_t _o=60; { uint64_t _p0,_p1; recomp_ldp32(c,(_b+_o),&_p0,&_p1); "
              "a64_vset64(c->vreg[2],_p0); a64_vset64(c->vreg[1],_p1); }}\n"
              "    { { uint64_t _v=recomp_load32(c,(c->x[20]+68ULL)); a64_vset64(c->vreg[0],_v); } }\n")
# (the clocks of an animation entry: the branch past its flags test, then the multiply of the step (vreg 8) by the speed in vreg <r>)
LOOP_SITES = (("if (((c->x[9] >> 3) & 1)) { goto L_802d077c; }\n", 1),
              ("if (((c->x[9] >> 3) & 1)) { goto L_802d07f4; }\n", 0))
LOOP_MUL = "    {uint64_t _a=0,_b=0,_z,_v;memcpy(&_a,c->vreg[8],4);memcpy(&_b,c->vreg[%d],4);_z=(_a^_b)&0x80000000ULL;\n"
LOOP_MUL_REST = re.compile(r"    _v=a64_fpx_(?:hot_)?mul32_fma32\(c,_a,_b,_z\);\n    a64_vset64\(c->vreg\[\d+\],_v\);\}\n")
POSE_STORE = "    { { uint64_t _v=0; memcpy(&_v,&c->vreg[0][0],4); recomp_store32(c,(c->x[22]+0ULL),_v); } }\n"
# (a song's playback: the call asking whether the note flag is set, by its return address)
SONG_CALLS = {"832b2af0": "c->x[30] = 0x832b2c84ULL; f_832b7b50(c);\n", "832b2dc0": "c->x[30] = 0x832b2ed4ULL; f_832b7b50(c);\n"}


# (the preload manager's choice: the label, then the test of bit 31 of w21 (none chosen); the line goes between them)
OCB_LABEL = "L_832b9dc8:;\n"
OCB_TEST = "if (((c->x[21] >> 31) & 1)) { goto L_832b9e0c; }\n"


HEAP_CPU = (0x80456910, 0x80456da4)   # (f_804566e0's tryAlloc calls, by their return addresses, and the GPU memory's)
HEAP_GPU = (0x80456f1c, 0x80457098)
HEAP_CPU_LINE = "{ uint64_t _t = c->x[8]; c->x[30] = %#xULL; A64_ICALL(c, _t); }\n"
HEAP_GPU_LINE = "c->x[30] = %#xULL; f_80522050(c);\n"


# (operator new's variants f_8005e9d0, f_8005eb20, f_8005ebe0 and aligned_alloc's failure path: where each ends in null. The new's
# forms are one function written two ways, the lift keeping registers in locals (x0_, x31_) or not (c->x[0]): the places are found
# by shape, the tail call through the heap's vtable (+0x30 tryAlloc; the line holding "A64_IJUMP(c, c->x[3]); return;", with the
# stores before it on the same line) and the one line setting x0 to 0 before the epilogue. A hook's hashes may be a list
# "<hash>,<hash>": one per form of the lift's text)
NEW_TAIL_RE = re.compile(r"^([^\n]*?)A64_IJUMP\(c, c->x\[3\]\); return;\n", re.M)
NEW_ZERO_RE = re.compile(r"^    \{ uint64_t _r = \(\(uint64_t\)0 \| \(\(\(uint64_t\)0\) << 0\)\); (?:x0_|c->x\[0\]) = _r; \}\n", re.M)
NEW_ALIGNED_FAIL = "c->x[30] = 0x8005ecd8ULL; f_85717f00(c);\n"
NEW_DECL = "extern void hl_oot_new_null(Ctx *A64_NOESC, uint64_t, uint64_t, uint64_t, uint64_t, int); "
NEW_ADDRS = ("8005e9d0", "8005eb20", "8005ebe0")
# (the module system makes each module heap in f_83b7b340 (the size in x0 from the heap definition, 0 when it has none for the module; a record at sp+8 whose first word is the name; the parent heap in x23); a size of 0 and a heap that fails are told)
NEW_MHEAP = "c->x[30] = 0x83b7b440ULL; f_809df710(c);\n"
NEW_MHEAP_IF = "if (c->x[0] == 0) { goto L_83b7b440; }\n"


def new_places(body):
    """[start of the tail line, start of the zero line] in an operator new variant's body, or None"""
    tails, zeros = list(NEW_TAIL_RE.finditer(body)), list(NEW_ZERO_RE.finditer(body))
    if len(tails) != 1 or len(zeros) != 1 or tails[0].start() > zeros[0].start():
        return None
    return [tails[0].start(), zeros[0].start()]


def lift_lines(kind, addr, args, body=None):
    """the lines a lift hook puts in, in the order of their places"""
    mark = "   /* hl gate %s */\n" % step_id(addr)
    if kind == "sound":
        return ["    { extern int hos_oot_sound_gate(Ctx *A64_NOESC, uint32_t, uint64_t); "
                "if (!hos_oot_sound_gate(c, (uint32_t)c->x[2], " + SOUND_SLOT + " + 2192)) return; }" + mark,
                "    { extern uint32_t hos_oot_sound_step(uint32_t); "
                "a64_vset64(c->vreg[0], hos_oot_sound_step((uint32_t)c->vreg[0][0])); }" + mark]
    if kind == "bgm":
        return (["    { extern void hos_oot_bgm_begin(void); hos_oot_bgm_begin(); }" + mark,
                 "    { extern uint32_t hos_oot_sound_step(uint32_t); extern uint32_t hos_oot_sound_seconds(uint32_t, uint32_t); "
                 "const uint32_t _st = (uint32_t)c->vreg[8][0]; a64_vset64(c->vreg[9], hos_oot_sound_seconds((uint32_t)c->vreg[9][0], _st)); "
                 "a64_vset64(c->vreg[8], hos_oot_sound_step(_st)); }" + mark] +
                ["    { extern uint64_t hos_oot_bgm_flags(uint64_t, uint64_t); "
                 "c->x[8] = hos_oot_bgm_flags(c->x[26] + 2200, c->x[8]); }" + mark] * 4)
    if kind == "turn":
        cond = "(uint32_t)c->vreg[8][0] > 0 && (uint32_t)c->vreg[8][0] < 0x3f800000u"   # (0 < step < 1, by its bits: no host compare)
        out = []
        for tag, src, dst in (("a", 1, 1), ("b", 8, 0)):
            out += ["    if (" + cond + ") { {uint64_t _a=0,_b=0,_v;memcpy(&_a,c->vreg[0],4);memcpy(&_b,c->vreg[%d],4);"
                    "_v=a64_fpx_div32_div32(c,_a,_b);a64_vset64(c->vreg[%d],_v);} goto L_hl_%s_%s; }" % (src, dst, step_id(addr), tag) + mark,
                    "L_hl_%s_%s:;" % (step_id(addr), tag) + mark]
        return out
    if kind == "horse":
        return ["    { extern int hos_oot_horse_whole_step(uint32_t, uint64_t); "
                "if (hos_oot_horse_whole_step((uint32_t)c->vreg[10][0], " + SOUND_SLOT + " + 2192)) { goto L_82c5ae48; } }" + mark]
    if kind == "floor":
        return ["    { extern int hos_oot_floor_carry_slow(uint32_t, uint64_t); if ((c->n == c->v) && !c->z && "
                "!hos_oot_floor_carry_slow((uint32_t)c->vreg[0][0], " + SOUND_SLOT + " + 2192)) goto L_hl_%s; }" % step_id(addr) + mark,
                "L_hl_%s:;" % step_id(addr) + mark]
    if kind == "solver":
        return ["    { extern uint32_t hos_oot_solver_steps(uint32_t, uint32_t, uint32_t); c->x[1] = "
                "hos_oot_solver_steps((uint32_t)c->x[1], (uint32_t)c->vreg[0][0], (uint32_t)c->vreg[1][0]); }" + mark]
    if kind == "whole":
        reg, key = args[:2]
        times = int(args[2][1:]) if len(args) > 2 and args[2][:1] == "t" else 0
        if times:   # (the substeps' count in x<times> too: the whole substeps in x<reg>, x<times> made 1: the game multiplies them)
            return ["    { extern uint32_t hos_frame_whole_times(uint64_t, uint32_t, uint32_t); c->x[%d] = hos_frame_whole_times(%s, "
                    "(uint32_t)c->vreg[0][0], (uint32_t)c->x[%d]); c->x[%d] = 1; }%s" % (reg, key, times, times, mark)]
        return ["    { extern uint32_t hos_frame_whole(uint64_t, uint32_t, uint32_t); c->x[%d] = hos_frame_whole(%s, "
                "(uint32_t)c->vreg[0][0], (uint32_t)c->x[%d]); }%s" % (reg, key, reg, mark)]
    if kind == "drive":
        return ["    { extern void hos_oot_drive_target(uint64_t, uint64_t, uint64_t); "
                "hos_oot_drive_target(c->x[20], c->x[%d], " % reg + SOUND_SLOT + " + 2192); }" + mark for reg in DRIVE_REGS]
    if kind == "loop":
        out = []
        for n in range(len(LOOP_SITES)):
            out += ["    uint64_t _hl_ls%d_%s = c->vreg[8][0]; { extern uint32_t hos_loop_step(uint64_t, uint32_t, uint32_t, uint32_t); "
                    "c->vreg[8][0] = (_hl_ls%d_%s & ~0xffffffffULL) | hos_loop_step(c->x[20], (uint32_t)_hl_ls%d_%s, "
                    "(uint32_t)recomp_load32(c,c->x[20] + 16), (uint32_t)recomp_load32(c,c->x[20] + 20)); }" %
                    (n, step_id(addr), n, step_id(addr), n, step_id(addr)) + mark,
                    "    c->vreg[8][0] = _hl_ls%d_%s;" % (n, step_id(addr)) + mark]
        return out
    if kind == "pose":
        return ["    { extern uint32_t hos_loop_pose(uint32_t, uint32_t, uint32_t); const uint32_t _t = (uint32_t)c->vreg[0][0], "
                "_p = hos_loop_pose(_t, (uint32_t)recomp_load32(c,c->x[22] + 4), (uint32_t)recomp_load32(c,c->x[22] + 8)); "
                "if (_p != _t) recomp_store32(c,(c->x[22]+0ULL),_p); }" + mark]
    if kind == "song":
        return ["    { extern uint64_t hos_oot_song_cue(uint32_t, uint64_t); c->x[0] = hos_oot_song_cue(%d, c->x[0]); }" %
                (0 if addr == "832b2af0" else 1) + mark]
    if kind == "talk":
        return ["    { extern void hos_oot_talk_event(int); hos_oot_talk_event(%d); }" % args[0] + mark]
    if kind == "wrap":
        return ["    { extern volatile int hl_wrap_active; static _Thread_local int _hlw; if (_hlw) _hlw = 0; else if (__builtin_expect(hl_wrap_active, 0)) { "
                "extern int hl_wrap_enter(Ctx *A64_NOESC, uint64_t, uint64_t *); extern void hl_wrap_leave(Ctx *A64_NOESC, uint64_t *); uint64_t _w[16]; "
                "if (hl_wrap_enter(c, 0x%sULL, _w)) { _hlw = 1; f_%s(c); hl_wrap_leave(c, _w); return; } } }" % (addr, addr) + mark]
    if kind == "naviturn":
        return ["    { extern int hos_oot_navi_turn(uint64_t, uint64_t *, uint64_t *); extern uint64_t hos_oot_navi_last(uint64_t); "
                "extern void hos_oot_navi_result(uint64_t, uint64_t); static _Thread_local int _in; "
                "if (!_in) { const uint64_t _o = c->x[0]; const int _r = hos_oot_navi_turn(_o, c->vreg[0], c->vreg[1]); "
                "if (_r == 0) { c->x[0] = hos_oot_navi_last(_o); return; } "
                "if (_r == 1) { _in = 1; f_%s(c); _in = 0; hos_oot_navi_result(_o, c->x[0]); return; } } }" % addr + mark]
    if kind == "probe":
        base = args[1] if len(args) > 1 else 0   # (a hook's numbers start there: several probed functions share the call)
        out = []
        for i, token in enumerate(args[0].split()):
            if token.endswith("~"):   # (RECRUN3: a label that only measures: in the lift only when HL_PROBES=1; i keeps counting it, the ids of the others do not move)
                if not probes_on():
                    continue
                token = token[:-1]
            if token == "*":
                out += ["    { extern void hl_math_probe_hit(Ctx *A64_NOESC, unsigned); hl_math_probe_hit(c, %du); }" % (base + i) + mark
                        for _ in ATOMIC_RE.finditer(body)]
            elif ">" in token:   # (a label "A>B": the hook may take the jump to B, as the function would have gone there)
                out.append("    { extern int hl_math_probe_jump(Ctx *A64_NOESC, unsigned); if (hl_math_probe_jump(c, %du)) goto L_%s; }"
                           % (base + i, token.split(">")[1]) + mark)
            else:
                out.append("    { extern void hl_math_probe_hit(Ctx *A64_NOESC, unsigned); hl_math_probe_hit(c, %du); }" % (base + i) + mark)
        return out
    if kind == "scan":   # (the slot scan's empty slots: the peek before the lock, and the label after the unlock it jumps to)
        return ["    { extern volatile int hl_scan_on; extern int hl_scan_skip(Ctx *A64_NOESC); "
                "if (__builtin_expect(hl_scan_on, 0) && hl_scan_skip(c)) goto L_hl_%s; }" % step_id(addr) + mark,
                "L_hl_%s:;" % step_id(addr) + mark]
    if kind == "ocb":
        return ["    { extern uint64_t hos_oot_ocb_pick(Ctx *A64_NOESC, uint64_t, uint64_t); "
                "c->x[21] = hos_oot_ocb_pick(c, c->x[19], c->x[21]); }" + mark]
    if kind == "new":
        if addr == "8005eca0":
            return ["    { " + NEW_DECL + "hl_oot_new_null(c, 0, 0, 0, recomp_load64(c, c->x[31] + 8), 2); }" + mark]
        if addr == "83b7b340":
            return ["    { extern void hl_oot_mheap_pre(Ctx *A64_NOESC); hl_oot_mheap_pre(c); }" + mark,
                    "    { extern void hl_oot_mheap_post(Ctx *A64_NOESC); hl_oot_mheap_post(c); }" + mark]
        tail = NEW_TAIL_RE.search(body)
        sp = "x31_" if re.search(r"x31_", body) else "c->x[31]"
        return [tail.group(1) + "{ " + NEW_DECL + "const uint64_t _hl_h = c->x[0], _hl_s = c->x[1], _hl_a = c->x[2], _hl_lr = c->x[30]; "
                "A64_ICALL(c, c->x[3]); if (__builtin_expect(c->x[0] == 0, 0)) "
                "hl_oot_new_null(c, _hl_h, _hl_s, _hl_a, _hl_lr, 0); return; }" + mark,
                "    { " + NEW_DECL + "hl_oot_new_null(c, 0, 0, 0, recomp_load64(c, " + sp + " + 8), 1); }" + mark]
    if kind == "heap":
        lines = []
        for lr in HEAP_CPU:
            lines += ["    { extern int hos_oot_heap_pre(Ctx *A64_NOESC); extern void hos_oot_heap_post(Ctx *A64_NOESC, uint64_t); "
                      "if (hos_oot_heap_pre(c)) c->x[0] = 0; else {" + mark,
                      "    } hos_oot_heap_post(c, %#xULL); }" % lr + mark]
        for lr in HEAP_GPU:
            lines += ["    { extern int hos_oot_gpu_pre(Ctx *A64_NOESC, uint64_t); extern void hos_oot_gpu_post(Ctx *A64_NOESC, A64Fn); "
                      "if (hos_oot_gpu_pre(c, %#xULL)) c->x[0] = 0; else {" % lr + mark,
                      "    } hos_oot_gpu_post(c, f_80522050); }" + mark]
        return lines
    raise ValueError(kind)


def lift_places(body, addr, kind, args):
    """the offsets in f_<addr>'s body (without its hook) where the lines of lift_lines go, or None when an anchor is not
    there once"""
    if kind == "sound":
        if body.count(SOUND_LOAD) != 1:
            return None
        return [len(HEAD % addr), body.index(SOUND_LOAD) + len(SOUND_LOAD)]
    if kind == "bgm":
        if body.count(BGM_TIME) != 1 or body.count(BGM_FLAGS) != 4:
            return None
        places, at = [len(HEAD % addr), body.index(BGM_TIME) + len(BGM_TIME)], 0
        for _ in range(4):
            at = body.index(BGM_FLAGS, at) + len(BGM_FLAGS)
            places.append(at)
        return places if places == sorted(places) else None
    if kind == "turn":
        if body.count(TURN_MULS + TURN_MULS2) != 1:
            return None
        at = body.index(TURN_MULS + TURN_MULS2)
        mid, end = at + len(TURN_MULS), at + len(TURN_MULS + TURN_MULS2)
        return [at, mid, mid, end]
    if kind == "horse":
        if body.count(HORSE_TEST) != 1 or "L_82c5ae48:;" not in body:
            return None
        line_end = body.find("\n", body.index(HORSE_TEST) + len(HORSE_TEST))
        if line_end < 0 or not body.startswith(HORSE_BRANCH, line_end + 1):
            return None
        return [line_end + 1]
    if kind == "floor":
        branch = FLOOR_BRANCH % args[0]
        if body.count(FLOOR_TEST) != 1 or body.count(branch) != 1:
            return None
        fcmp = body.index(FLOOR_TEST) + len(FLOOR_TEST)
        line_end = body.find("\n", fcmp)
        if not body.startswith(FLOOR_FCMP, fcmp) or line_end < 0 or not body.startswith(branch, line_end + 1):
            return None
        return [line_end + 1, line_end + 1 + len(branch)]
    if kind == "solver":
        anchor = CUT % 1 + SOLVER_STORE
        if body.count(anchor) != 1:
            return None
        return [body.index(anchor) + len(CUT % 1)]
    if kind == "whole":
        reg, key = args[:2]
        cut = CUT % reg
        mode = args[2] if len(args) > 2 else ""
        if mode[:1] == "t":   # (the substeps: the load of their count right before the cut, the water renderer's +76 of its pass)
            cut = WHOLE_TIMES_LOAD % int(mode[1:]) + cut
            return [body.index(cut) + len(cut)] if body.count(cut) == 1 else None
        if mode:
            cut = cut.replace(",32,32,1,3,", ",32,32,0,3,")
            if mode[1:]:
                anchor = cut + WHOLE_ADD % int(mode[1:])
                return [body.index(anchor) + len(cut)] if body.count(anchor) == 1 else None
        for anchor in (cut, cut + WHOLE_STORE % (key, reg)):
            if body.count(anchor) == 1:
                return [body.index(anchor) + len(cut)]
        return None
    if kind == "drive":
        places = []
        for reg in DRIVE_REGS:
            read = DRIVE_READ % reg
            if body.count(read) != 1:
                return None
            places.append(body.index(read) + len(read.split("\n", 1)[0]) + 1)   # (after the body's load, before the target's reads)
        return places
    if kind == "loop":
        places = []
        for before, reg in LOOP_SITES:
            mul = before + LOOP_MUL % reg
            if body.count(mul) != 1:
                return None
            start = body.index(mul) + len(before)
            rest = LOOP_MUL_REST.match(body, start + len(LOOP_MUL % reg))
            if not rest:
                return None
            places += [start, rest.end()]
        return places if places == sorted(places) else None
    if kind == "pose":
        return [body.index(POSE_STORE) + len(POSE_STORE)] if body.count(POSE_STORE) == 1 else None
    if kind == "song":
        call = SONG_CALLS.get(addr)
        return [body.index(call) + len(call)] if call and body.count(call) == 1 else None
    if kind == "talk":
        return [len(HEAD % addr)] if len(args) == 1 and isinstance(args[0], int) else None
    if kind == "wrap":
        return [len(HEAD % addr)] if not args else None
    if kind == "naviturn":
        return [len(HEAD % addr)] if not args else None
    if kind == "probe":
        if len(args) not in (1, 2) or not isinstance(args[0], str) or (len(args) == 2 and not isinstance(args[1], int)):
            return None
        places = []
        for token in args[0].split():
            if token.endswith("~"):   # (RECRUN3: see apply_lift's emit: a measuring label is left out unless HL_PROBES=1)
                if not probes_on():
                    continue
                token = token[:-1]
            if token == "*":   # (every atomic OR / add of the function: the place right after its line)
                places += [m.end() for m in ATOMIC_RE.finditer(body)]
                continue
            label, _, to = token.partition(">")
            anchor = "L_%s:; A64_POLL(c);\n" % label
            if body.count(anchor) == 0:   # (a label only a forward branch reaches carries no poll)
                anchor = "L_%s:;\n" % label
            if body.count(anchor) != 1 or (to and body.count("\nL_%s:" % to) != 1):
                return None
            places.append(body.index(anchor) + len(anchor))
        return places
    if kind == "scan":
        if args or body.count(SCAN_SLOT) != 1 or body.count(SCAN_LOCK_CALL) != 1 or body.count(SCAN_UNLOCK) != 1:
            return None
        if body.index(SCAN_SLOT) > body.index(SCAN_LOCK_CALL):
            return None
        return [body.index(SCAN_SLOT) + len(SCAN_SLOT), body.index(SCAN_UNLOCK) + len(SCAN_UNLOCK)]
    if kind == "ocb":
        anchor = OCB_LABEL + OCB_TEST
        return [body.index(anchor) + len(OCB_LABEL)] if body.count(anchor) == 1 else None
    if kind == "new":
        if addr == "8005eca0":
            return [body.index(NEW_ALIGNED_FAIL)] if body.count(NEW_ALIGNED_FAIL) == 1 else None
        if addr == "83b7b340":
            if body.count(NEW_MHEAP) != 1 or body.count(NEW_MHEAP_IF) != 1 or body.index(NEW_MHEAP_IF) > body.index(NEW_MHEAP):
                return None
            return [body.index(NEW_MHEAP_IF), body.index(NEW_MHEAP) + len(NEW_MHEAP)]
        return new_places(body) if addr in NEW_ADDRS else None
    if kind == "heap":
        places = []
        for lines in ((HEAP_CPU_LINE, HEAP_CPU), (HEAP_GPU_LINE, HEAP_GPU)):
            for lr in lines[1]:
                text = lines[0] % lr
                if body.count("\n" + text) != 1:
                    return None
                at = body.index("\n" + text) + 1
                places += [at, at + len(text)]
        return places
    raise ValueError(kind)


def wanted_lifts(host=HOST):
    """{address: (hash, kind, args)} of every lift hook (HL_SOUND_HOOK, HL_SOLVER_HOOK, HL_WHOLE_HOOK) in host/hl_*.c"""
    out = {}
    for path in sorted(glob.glob(os.path.join(host, "hl_*.c"))):
        with open(path, encoding="utf-8", errors="replace") as f:
            for kind, addr, h, rest in WANT_LIFT.findall(f.read()):
                args = tuple(int(a) if a.isdigit() else a.strip('"')
                             for a in re.findall(r'\d+|"[^"\n]*"', rest))
                if kind == "PROBED":
                    if not probes_on():   # (RECRUN2) HL_PROBES=1: the lift of a build made for a measurement keeps the probes that only measure (HL_PROBED_HOOK, e.g. the culling item's 541 block heads for HL_CULL_PROF); unset: the shipped lift has no call at them
                        continue
                    kind = "PROBE"
                out[addr] = (h, kind.lower(), args)
    return out


def apply_lift(s, addr, kind, args):
    """s with f_<addr>'s lift hook in (made again from the lift's text: a hook of an older form is replaced), or None when
    its anchors are not there"""
    span = body_of(s, addr)
    if span is None:
        return None
    mark = "/* hl gate %s */" % step_id(addr)
    lines = s[span[0]:span[1]].split("\n")
    body = "\n".join(line for i, line in enumerate(lines) if i == len(lines) - 1 or not line.endswith(mark))
    places = lift_places(body, addr, kind, args)
    if places is None:
        return None
    # (the lines in reverse order of place, those of one place the last first, so that they end up in their order)
    for _, at, line in sorted(((i, at, line) for i, (at, line) in enumerate(zip(places, lift_lines(kind, addr, args, body)))),
                              key=lambda t: (t[1], t[0]), reverse=True):
        body = body[:at] + line + body[at:]
    return s[:span[0]] + body + s[span[1]:]


def wanted(host=HOST):
    """{address: hash} of every HL_GATE in host/hl_*.c"""
    out = {}
    for path in sorted(glob.glob(os.path.join(host, "hl_*.c"))):
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
            for addr, h in WANT.findall(text) + (WANT_CHECK.findall(text) if os.environ.get("RX_STORE_LOG", "").strip().lower()
                                                 in ("1", "on", "true", "yes") else []):
                if addr in out and out[addr] != h:
                    raise SystemExit("hl_gates: %s is gated twice with different hashes" % addr)
                out[addr] = h
    return out


def body_of(s, addr):
    """(start, end) of f_<addr>'s lifted text in a file's text, its gate line left out of neither; None when not there"""
    head = HEAD % addr
    start = s.find(head)
    if start < 0:
        return None
    m = NEXT.search(s, start + len(head))
    return start, (m.start() if m else len(s))


def text_hash(s, addr):
    """the hash of f_<addr>'s lifted text, without any gate's lines: the same before and after gates are put in"""
    span = body_of(s, addr)
    if span is None:
        return None
    body = MARK.sub("", s[span[0]:span[1]])
    return hashlib.sha1(body.encode("utf-8")).hexdigest()[:16]


def apply_text(s, want, steps=None, movies=None, lifts=None):
    """(new text, {address: status}) for one file: gates of `want` whose function is here put in, others' taken out; the
    step hooks of `steps` ({address: (vreg, probe)}, all of them found in the lift: apply) put in, others' taken out; the
    movie hooks of `movies` ({address: offset}, each found with its hash: apply) and the lift hooks of `lifts` ({address:
    (kind, args)}, the same) too"""
    status = {}
    steps = steps or {}
    movies = movies or {}
    lifts = lifts or {}
    keep = set(want) | {step_id(a) for a in steps} | {step_id(a) for a in movies} | {step_id(a) for a in lifts}
    # (stale gates out first)
    def stale(m):
        if m.group(1) in keep:
            return m.group(0)
        status[m.group(1)] = "taken out"
        return ""
    s = MARK.sub(stale, s)
    for addr, (reg, probe) in steps.items():
        line = step_line(addr, probe)
        if line in s:
            status["step " + addr] = "hooked already"
            continue
        at = step_site(s, addr, reg)
        if at is None:
            continue
        s = s[:at] + line + s[at:]
        status["step " + addr] = "hooked"
    for addr, off in movies.items():
        line = movie_line(addr)
        if line in s:
            status["movie " + addr] = "hooked already"
            continue
        at = movie_site(s, addr, off)
        if at is None:
            continue
        s = s[:at] + line + s[at:]
        status["movie " + addr] = "hooked"
    for addr, (kind, args) in lifts.items():
        out = apply_lift(s, addr, kind, args)
        if out is None:
            continue
        status["%s %s" % (kind, addr)] = "hooked already" if out == s else "hooked"
        s = out
    for addr, h in want.items():
        span = body_of(s, addr)
        if span is None:
            continue
        got = text_hash(s, addr)
        line, present = gate_line(addr), present_line(addr)
        has = line in s[span[0]:span[1]]
        has_present = s[:span[0]].endswith(present)
        if got != h:
            if has:
                s = s[:span[0]] + s[span[0]:span[1]].replace(line, "", 1) + s[span[1]:]
            if has_present:
                s = s[:span[0] - len(present)] + s[span[0]:]
            status[addr] = "NOT gated: its lifted text hashes %s, the native code was written against %s" % (got, h or "(none given)")
            continue
        if has and has_present:
            status[addr] = "gated already"
            continue
        if not has:
            at = span[0] + len(HEAD % addr)
            s = s[:at] + line + s[at:]
        if not has_present:
            s = s[:span[0]] + present + s[span[0]:]
        status[addr] = "gated"
    return s, status


def apply(gen, host=HOST, quiet=False, skip=None):
    """Returns the number of gates wanted that are in place. skip: {address: mod name} of functions an exeFS mod patches (the builder's
    code mods): no gate and no step or movie hook goes into those (the translated, patched body runs), and a gate already there is
    taken out; the build log says so for each. The step hooks go in both or neither, so one patched step function leaves both out."""
    skip = {a: m for a, m in (skip or {}).items()}
    want = wanted(host)
    asked = wanted_steps(host)
    movies_asked = wanted_movies(host)
    lifts_asked = wanted_lifts(host)
    for addr in sorted(a for a in set(want) | set(asked) | set(movies_asked) | set(lifts_asked) if a in skip):
        print("hl_gates: f_%s NOT gated: an exeFS mod patches it (mods/%s)" % (addr, skip[addr]))
    if any(a in skip for a in asked):
        asked = {}
    want = {a: h for a, h in want.items() if a not in skip}
    movies_asked = {a: v for a, v in movies_asked.items() if a not in skip}
    lifts_asked = {a: v for a, v in lifts_asked.items() if a not in skip}
    state_path = os.path.join(gen, "hl_gates.state")
    # (FORM: the gates' lines as this script writes them; a new form makes a gen folder stamped by the old one read again)
    state = FORM + "\n" + "\n".join("%s %s" % kv for kv in sorted(want.items())) + "\n" + \
        "\n".join("step %s %s" % (a, v) for a, v in sorted(asked.items())) + \
        "".join("\nmovie %s %s" % (a, v) for a, v in sorted(movies_asked.items())) + \
        "".join("\nlift %s %s" % (a, v) for a, v in sorted(lifts_asked.items())) + \
        "\n".join("skip %s %s" % kv for kv in sorted(skip.items()))
    files = sorted(glob.glob(os.path.join(gen, "code_*.c")))
    stamp = state + "\n" + "\n".join("%s %d %d" % (os.path.basename(p), os.path.getsize(p), os.stat(p).st_mtime_ns) for p in files)
    if os.path.isfile(state_path):   # (nothing asked for changed and no file was written since: nothing to read)
        with open(state_path, encoding="utf-8") as f:
            if f.read() == stamp:
                return len(want)
    found = {}
    # (the step hooks: each asked-for divide found with its recorded hash, or none of them hooked)
    steps, seen = {}, set()
    if asked:
        for path in files:
            with open(path, encoding="utf-8", newline="") as f:
                s = f.read()
            for addr, (h, reg, probe) in asked.items():
                if body_of(s, addr) is not None and text_hash(s, addr) == h and \
                        step_site(MARK.sub("", s[body_of(s, addr)[0]:body_of(s, addr)[1]]), addr, reg) is not None:
                    seen.add(addr)
        if seen == set(asked):
            steps = {a: (reg, probe) for a, (h, reg, probe) in asked.items()}
        else:
            print("hl_gates: WARNING: the step hooks' divides found at %d of %d (%s): none hooked" %
                  (len(seen), len(asked), " ".join(sorted(set(asked) - seen))))
    movies_hooked, lifts_hooked = set(), set()
    for path in files:
        with open(path, encoding="utf-8", newline="") as f:
            s = f.read()
        # (a movie or lift hook goes in only where its function's text hashes as recorded; elsewhere a stale one is taken out)
        movies = {a: off for a, (h, off) in movies_asked.items() if body_of(s, a) is not None and text_hash(s, a) == h}
        lifts = {a: (k, v) for a, (h, k, v) in lifts_asked.items() if body_of(s, a) is not None and text_hash(s, a) in h.split(",")}
        if not want and not steps and not movies and not lifts and "/* hl gate " not in s:
            continue
        out, status = apply_text(s, want, steps, movies, lifts)
        movies_hooked |= {a for a in movies if movie_line(a) in out}
        lifts_hooked |= {a for a, (k, v) in lifts.items() if status.get("%s %s" % (k, a), "").startswith("hooked")}
        for addr, st in status.items():
            found[addr] = st
            if not quiet or st.startswith("NOT gated"):   # (a gate left out is always said: a code mod changed that function's text)
                print("hl_gates: f_%s in %s: %s" % (addr, os.path.basename(path), st))
        if out != s:
            with open(path, "w", encoding="utf-8", newline="") as f:
                f.write(out)
    for addr in want:
        if addr not in found:
            print("hl_gates: WARNING: f_%s is not in the lifted code: not gated" % addr)
    for addr in sorted(set(movies_asked) - movies_hooked):
        print("hl_gates: WARNING: f_%s's movie count not found with its recorded hash: not hooked" % addr)
    for addr in sorted(set(lifts_asked) - lifts_hooked):
        print("hl_gates: WARNING: f_%s (%s hook) not found with its recorded hash and anchors: not hooked" %
              (addr, lifts_asked[addr][1]))
    files = sorted(glob.glob(os.path.join(gen, "code_*.c")))
    stamp = state + "\n" + "\n".join("%s %d %d" % (os.path.basename(p), os.path.getsize(p), os.stat(p).st_mtime_ns) for p in files)
    with open(state_path, "w", encoding="utf-8") as f:
        f.write(stamp)
    return sum(1 for a in want if found.get(a, "").startswith("gated"))


def main(argv):
    if not argv:
        raise SystemExit(__doc__)
    gen = argv[0]
    if len(argv) > 1 and argv[1] == "--hash":
        left = set(argv[2:])
        for path in sorted(glob.glob(os.path.join(gen, "code_*.c"))):
            if not left:
                break
            with open(path, encoding="utf-8", newline="") as f:
                s = f.read()
            for addr in sorted(left):
                h = text_hash(s, addr)
                if h:
                    print("%s %s %s" % (addr, h, os.path.basename(path)))
                    left.discard(addr)
        for addr in sorted(left):
            print("%s not found" % addr)
        return 1 if left else 0
    apply(gen)
    return 0


if __name__ == "__main__":
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # (python -I leaves the script folder off)
    import genlock
    if len(sys.argv) > 2 and sys.argv[2] == "--hash":   # (reads only)
        sys.exit(main(sys.argv[1:]))
    with genlock.hold(sys.argv[1] if len(sys.argv) > 1 else ".", "hl_gates.py"):
        sys.exit(main(sys.argv[1:]))
