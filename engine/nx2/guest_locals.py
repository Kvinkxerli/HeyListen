"""(longshot #1576, Veix; ported by hand into HeyListen) Guest registers and flags as C locals: the kit's A64_LOCAL_REGS /
A64_LOCAL_FLAGS, on by default and made to fit HeyListen's text edits. A function's most used guest registers (6) and the four
flags live in C locals, written back to the context only where something else may read them (the kit's context marks), where
the lifted code otherwise loads and stores the context around every instruction. A64_LOCAL_REGS=0 and A64_LOCAL_FLAGS=0 turn
each off (lift time, so in the lift key); both off, the lift's C is the lift without this change.

The kit's files are not edited (third_party/: CONTRIBUTING.md). install(), called from nx2/lift.py, and the keep_* functions
lift.py asks before the functions are written change these from outside:

  - the defaults: a64_lift.local_regs / local_flags answer 6 registers and flags on with the variables unset (the kit took any
    A64_LOCAL_FLAGS value, "0" too, as on).
  - a function that keeps its registers in the context (Lifter.no_local) keeps its flags there too (localize_regs is wrapped for
    that, emit_function tells it which function is being written): the kit keeps the registers of such a function but makes its
    flags locals all the same.
  - which functions keep the context (the others get locals):
      keep_spliced: C spliced after one of their instructions (Lifter.after: widescreen, the field of view, DLSS jitter, occlusion);
      keep_entered_below: code below their entry (nx2/lift_fixes.py jumps to the entry from the head, over the locals' loads);
      keep_mentioned: the functions HeyListen's text edits find their places in (nx2/oot_patches.py, native_replace.py,
        oot_native_resolution.py, and the hl_gates.py hooks host/hl_*.c ask for): they match the lifted text (c->x[8], c->n ...) and
        the host code they call reads the context. Every function that holds a guest address one of those files names;
      keep_hot: the hot functions (A64_HOT_FUNCS): a64_block.py lifts their float runs as blocks by the shapes of the context
        text (TICK-063), and the PGO profile is recorded on their control flow: they keep the context, and no `if` of nx2/vecfp.py
        and no rewrite of nx2/fastvec.py (A64_SUB_V only changes an expression: it stays);
      keep_not_ran: when A64_LOCAL_FUNCS names a file (one function a line, `f_<address>`), the functions it does not list.
        Longshot ships a list of the 77,725 functions a play session ran; HeyListen ships none (nothing of the game in the
        repository): unset, or `all`, every other function gets locals.
  - every function in no_local is written with the instructions' texts as without the flags as locals (the kit decides once for the
    whole lift how a scalar compare reads the flags; a patch finds its place by the context text), and the mentioned ones, whose text
    the hl_gates hashes and the other edits were recorded against, with the lift's other passes off too (A64_SUB_V, A64_VECFP,
    A64_VBYTES, A64_VMOVES, and nx2/nativefp.py's A64_NATIVE_FP): their text is the lift's as before this change, to the byte.
    (LIFT2) This holds whenever one of those passes is on, the locals off too (text_passes(); nx2/lift.py asks the keep_*
    functions then): with the locals off and the other passes on, the gated functions were written with the passes' text and
    every hl_gates gate and hook missed its recorded hash.
  - check_patched() looks at the written files afterwards and stops the lift if a function carries a text edit's mark and has locals.
"""
import bisect
import glob
import os
import re

import a64_lift

REGS = 6   # (Longshot measured 2026-11-15: 4 and 8 are slower than 6; 8 spills on x86)
HERE = os.path.dirname(os.path.abspath(__file__))


def local_regs():
    """A64_LOCAL_REGS: how many of a function's guest registers become locals (0: none; unset: REGS)"""
    v = os.environ.get("A64_LOCAL_REGS", "")
    return int(v) if v.isdigit() else REGS


def local_flags():
    """the four flags as locals, unless A64_LOCAL_FLAGS=0, or the kit's A64_PACKED_FLAGS experiment is set (any value, as the
    kit's pack_flags reads it): it folds a flag-setting instruction's four stores into a64_set_nzcv(c, ...), which writes the
    context where localize_regs does not see it, so a later B.EQ would read a stale local Z"""
    if os.environ.get("A64_PACKED_FLAGS"):
        return False
    return os.environ.get("A64_LOCAL_FLAGS", "1")[:1] != "0"


def keep_spliced(lifter):
    """the functions with C spliced after an instruction keep the context: into lifter.no_local and lifter.plain0. Returns how many"""
    if not lifter.after:
        return 0
    spliced = {e for e, (body, _) in lifter.funcs.items() if any(pc in body for pc in lifter.after)}
    lifter.no_local |= spliced
    lifter.plain0 |= spliced
    return len(spliced)


def keep_entered_below(lifter):
    """the functions whose code starts below their entry keep the context: into lifter.no_local. Returns how many.
    nx2/lift_fixes.py writes `goto L_<entry>;` right after such a function's head, which is where localize_regs declares the
    locals and loads them from the context: the jump would pass over the loads. A PLT stub is written without its body and is not one"""
    below = {e for e, (body, _) in lifter.funcs.items() if e not in lifter.plt and body and min(body) != e}
    lifter.no_local |= below
    return len(below)


HOT_LOCALS_LIST = os.path.join(HERE, "hot_locals_funcs.txt")   # (the hot functions that get locals by default: addresses and the static net of each)


def hot_locals_mode():
    """A64_HOT_LOCALS (lift time, so in the lift key): None (off: `0`), "listed" (unset, the default since LIFTREG1: only the hot functions
    nx2/hot_locals_funcs.txt names), "all" (`1`: every hot function that may have locals, JOBS8's option) or "leaf" (only the hot leaf
    functions: no bl, no blr). With A64_HOT_VLOCALS on and the variable unset the general registers stay in the context as before"""
    # A64_HOT_LOCALS=0 turns the hot functions' locals off, 1 gives them to every hot function, leaf to the hot leaf functions, listed (unset) to the hot
    # functions nx2/hot_locals_funcs.txt names (lift time, in the lift key)
    raw = os.environ.get("A64_HOT_LOCALS")
    if raw is None:
        if hot_vlocals() or not os.path.isfile(HOT_LOCALS_LIST):
            return None
        return "listed"
    v = raw.strip().lower()
    if v in ("", "0", "off", "false", "no"):
        return None
    if v in ("1", "on", "true", "yes", "all"):
        return "all"
    if v in ("leaf", "listed"):
        return v
    raise SystemExit("A64_HOT_LOCALS=%s: 1, leaf, listed or 0" % raw)


def hot_locals():
    """A64_HOT_LOCALS (lift time, so in the lift key; on for the listed functions unless 0): the hot functions get their most used general registers (and SP)
    as C locals, as every other function has them (JOBS8, game-cpu.md "Tenth session"). The vector registers and the flags stay in
    the context, and the instruction texts stay the plain1 ones (the FP blocks, whose shapes read the context, are made first, and
    the PGO profile's control flow is the same: renaming c->x[N] to locals adds no branch); only the context traffic of the
    general registers changes: they are written back where code outside the function can see them (calls, returns, tail calls,
    SVCs, traps, indirect jumps: the lifter's marks) and not after every instruction. `leaf` (LIFTREG1): only the hot functions that
    call nothing (no bl, no blr), see hot_locals_n and hot_locals_max"""
    return hot_locals_mode() is not None


def hot_locals_n():
    """A64_HOT_LOCALS_N (lift time; unset: the lift's own count, A64_LOCAL_REGS or 6, for 1; 4 for leaf): how many registers the hot functions
    that get locals keep in them (the static count of LIFTREG1 compares 3, 4 and 6)"""
    # A64_HOT_LOCALS_N=<n>: how many guest registers the hot functions that get locals keep in C locals (lift time; unset: 6, 4 for leaf)
    v = os.environ.get("A64_HOT_LOCALS_N", "").strip()
    if v.isdigit():
        return int(v)
    if v:
        raise SystemExit("A64_HOT_LOCALS_N=%s: a number" % v)
    return 4 if hot_locals_mode() == "leaf" else local_regs()


def hot_locals_max():
    """A64_HOT_LOCALS_MAX (lift time; unset or 0: no cap): the most guest instructions of a hot function that gets locals (a huge function's
    locals compete with the FP blocks' values and the address temporaries on x86: JOBS8's static counts)"""
    # A64_HOT_LOCALS_MAX=<n>: the most guest instructions of a hot function that gets locals (lift time; unset or 0: no cap)
    v = os.environ.get("A64_HOT_LOCALS_MAX", "").strip()
    if v and not v.isdigit():
        raise SystemExit("A64_HOT_LOCALS_MAX=%s: a number" % v)
    return int(v) if v else 0


def hot_locals_names():
    """A64_HOT_LOCALS_FUNCS (lift time; unset: nx2/hot_locals_funcs.txt for the default `listed` mode, every hot function for the others;
    `all`: every hot function): a file, one `f_<address>` a line (what follows on the line is ignored, so are `#` lines), naming the hot
    functions that may get locals under A64_HOT_LOCALS; the others keep the context to the byte. Static counts choose them (LIFTREG1): the
    locals remove context accesses and add host stack accesses, and win only in some functions"""
    # A64_HOT_LOCALS_FUNCS=<file>|all: the hot functions that may get locals, one f_<address> a line (lift time; unset: nx2/hot_locals_funcs.txt in the
    # default mode, every hot function in the others)
    v = os.environ.get("A64_HOT_LOCALS_FUNCS", "").strip()
    if v.lower() == "all":
        return None
    if not v:
        if hot_locals_mode() != "listed":
            return None
        v = HOT_LOCALS_LIST
    if not os.path.isfile(v):
        raise SystemExit("A64_HOT_LOCALS_FUNCS=%s: not a file" % v)
    with open(v, encoding="ascii") as f:
        return {w for line in f for w in line.split()[:1] if w.startswith("f_")}


def hot_selected(lifter, e):
    """the hot function e gets locals under A64_HOT_LOCALS: always for 1, only a leaf (no bl, no blr in its body) for leaf, in both only
    within A64_HOT_LOCALS_MAX instructions and only when A64_HOT_LOCALS_FUNCS names it (if set)"""
    names = hot_locals_names()
    if names is not None and lifter.fname(e) not in names:
        return False
    body = lifter.funcs[e][0]
    cap = hot_locals_max()
    if cap and len(body) > cap:
        return False
    if hot_locals_mode() == "leaf":
        return not any(k[0] in ("bl", "blr") for k, _w in body.values())
    return True


def hot_vlocals():
    """A64_HOT_VLOCALS (lift time, so in the lift key; off unless 1): the hot functions' vector registers (all they name) as one 128-bit
    local each (`__m128i vN_`), loaded at entry, read whole by the FP blocks, written back before calls (v0-v15 that may have changed),
    returns, tail calls, indirect jumps, SVCs and traps, and read again after a call (v0-v15; v16-v31 are dead at calls and returns by
    the Arm ABI, as in every function with locals). Idea of totk-pc-recomp's recomp/vlocals.py (MIT, valentderah and contributors:
    `--v-locals`, u128 locals in host registers, v8-v15 low halves trusted: not here, all of v0-v15 are reloaded). JOBS8's two-word
    locals stalled on store forwarding; a 128-bit local read whole does not (tools/bench/lifter_mb --vlocals). The general registers
    stay in the context unless A64_HOT_LOCALS=1 too"""
    v = os.environ.get("A64_HOT_VLOCALS", "0").strip().lower()
    if v in ("", "0", "off", "false", "no"):
        return False
    if v in ("1", "on", "true", "yes"):
        import nativefp
        if not (nativefp.native_fp() and nativefp.local_vregs()):
            raise SystemExit("A64_HOT_VLOCALS=1 needs A64_NATIVE_FP and A64_LOCAL_VREGS on (their helpers hold the 128-bit accessors)")
        return True
    raise SystemExit("A64_HOT_VLOCALS=%s: 1 or 0" % os.environ.get("A64_HOT_VLOCALS"))


def vlocals_k():
    """A64_HOT_VLOCALS_K (lift time, so in the lift key; 0 = every vector register a function names): how many of them, the most named,
    are 128-bit locals (totk-pc-recomp's `--v-locals 8`); the others stay in the context"""
    v = os.environ.get("A64_HOT_VLOCALS_K", "0").strip()
    if not v.isdigit():
        raise SystemExit("A64_HOT_VLOCALS_K=%s: a number" % v)
    return int(v)


def vlocals_names():
    """A64_HOT_VLOCALS_FUNCS (lift time; unset or `all`: every hot function): a file, one `f_<address>` a line, naming the hot functions
    that get A64_HOT_VLOCALS. The others are written as without the option, to the byte (static counts choose them: the option
    removes context accesses and adds host stack accesses, and wins only in some functions)"""
    v = os.environ.get("A64_HOT_VLOCALS_FUNCS", "").strip()
    if v.lower() in ("", "all"):
        return None
    if not os.path.isfile(v):
        raise SystemExit("A64_HOT_VLOCALS_FUNCS=%s: not a file" % v)
    with open(v, encoding="ascii") as f:
        return {w for line in f for w in line.split()[:1] if w.startswith("f_")}


def hot_flags():
    """A64_HOT_FLAGS (lift time, so in the lift key; on unless 0, since LIFT1 proved it exact and cheaper): the hot functions get the four flags as C locals (LIFT1, game-cpu.md
    "Seventeenth session"), as every other function has them: a compare and the branch that reads it become one host compare and the
    flag bytes are written to the context only where control leaves (tail calls, indirect jumps, SVCs, traps), not after every
    compare. Ideas of totk-pc-recomp's recomp/flags.py (MIT, valentderah and contributors: a compare of a known kind keeps its
    operands, the packed form only where something reads it) and SavageWindRecomp's tools/flags.py (MIT, Revivedx and contributors,
    built on LAS Recomp: a jump out stores flags only when the target can read them), here on this lifter's own flag locals
    (a64_lift.localize_regs) plus a text pass for the two helpers that write the flags through the context pointer"""
    # A64_HOT_FLAGS=0 turns it off (lift time, on by default): the hot functions keep n, z, c, v in C locals, so a compare and its branch fuse and the flag bytes are
    # stored to the context only where control leaves the function (the other 99.9 % of the code does this already)
    v = os.environ.get("A64_HOT_FLAGS", "1").strip().lower()
    if v in ("0", "off", "false", "no"):
        return False
    if v in ("", "1", "on", "true", "yes"):
        return True
    raise SystemExit("A64_HOT_FLAGS=%s: 1 or 0" % os.environ.get("A64_HOT_FLAGS"))


# the scalar FCMP's fast path as plain1 writes it, `if (!a64_fcmp32(c,A,B))` (its exact block follows, with the flag stores the dead-flag pass
# left), and the FP blocks' commit of its flags
FCMP_CALL = re.compile(r"a64_fcmp(32|64)\(c,([^,;()]+),([^,;()]+)\)")
FCMP_COMMIT = re.compile(r"a64_bk_fcmp_commit\(c, (\w+)\);")
FLAG_HELPERS = ("a64_fcmp32(", "a64_fcmp64(", "a64_fcmp_set(", "a64_bk_fcmp_commit(", "a64_set_nzcv(", "nzcv")


def fuse_flags(text):
    """(text, ok): a hot function's text with the two helpers that write the flags through `c` (a64_fcmp32/64 and the FP blocks' commit)
    written out as the flags' own stores (`c->n = ...`), where the lift's flag locals can rename them. ok is False when anything else of
    the text still names a flag helper: that function keeps its flags in the context"""
    # (the helper's own result: 1 when it set the flags, which it writes all four of; the code form a64_fcmp32k gives is the same compare)
    text = FCMP_CALL.sub(lambda m: "({ const uint32_t _fk = a64_fcmp%sk(c,%s,%s); if (_fk) { c->n=(uint8_t)(_fk&1); c->z=(uint8_t)(_fk>>1&1); "
                         "c->c=(uint8_t)!(_fk&1); c->v=0; } _fk != 0; })" % (m.group(1), m.group(2), m.group(3)), text)
    text = FCMP_COMMIT.sub(lambda m: "{ const uint32_t _bf = %s; c->n = (uint8_t)(_bf & 1u); c->z = (uint8_t)(_bf >> 1 & 1u); "
                           "c->c = (uint8_t)!(_bf & 1u); c->v = 0; }" % m.group(1), text)
    return text, not any(h in text for h in FLAG_HELPERS)


def keep_hot(lifter):
    """the hot functions (A64_HOT_FUNCS) keep the context: into lifter.no_local, and into lifter.plain1 (written without
    nx2/vecfp.py's `if` and nx2/fastvec.py's rewrite: the PGO profile was recorded on their control flow, which a wrapped
    instruction or a removed byte loop changes, and clang drops a profile whose function hash differs). With A64_HOT_LOCALS=1
    they are written without the `if` all the same (plain1) but with locals: not into no_local (the functions the text edits,
    the gates and the splices name were put there before: keep_mentioned, keep_spliced, keep_entered_below stay in the context)"""
    names = a64_lift.hot_functions()
    hot = {e for e in lifter.funcs if lifter.fname(e) in names}
    lifter.hotflags = (hot - lifter.no_local) if hot_flags() else set()   # (before the union: what an edit, a gate or a splice names stays)
    if not (hot_locals() or hot_vlocals()):
        lifter.no_local |= hot
    elif hot_locals() and (hot_locals_mode() != "all" or hot_locals_max() or hot_locals_names() is not None):   # (LIFTREG1: the others keep the context, as without the option)
        if hot_vlocals():
            raise SystemExit("A64_HOT_LOCALS=%s (or A64_HOT_LOCALS_MAX, A64_HOT_LOCALS_FUNCS) with A64_HOT_VLOCALS: not supported together" % hot_locals_mode())
        lifter.no_local |= {e for e in hot if not hot_selected(lifter, e)}
    elif not hot_locals() and vlocals_names() is not None:   # (A64_HOT_VLOCALS_FUNCS: the others keep the context, as without the option)
        names_v = vlocals_names()
        lifter.no_local |= {e for e in hot if lifter.fname(e) not in names_v}
    lifter.plain1 |= hot - lifter.plain0
    return len(hot)


def ran_functions():
    """the functions that may get locals (A64_LOCAL_FUNCS=<file>, one `f_<address>` a line): None (every function) when it is
    unset, empty or `all`"""
    v = os.environ.get("A64_LOCAL_FUNCS", "").strip()
    if v.lower() in ("", "all") or not os.path.isfile(v):
        return None
    with open(v, encoding="ascii") as f:
        return {int(w[2:], 16) for line in f for w in line.split()[:1] if w.startswith("f_")}


def keep_not_ran(lifter, ran=None):
    """the functions the list does not name keep the context: into lifter.no_local. Returns how many, or None when every function
    may have locals"""
    ran = ran_functions() if ran is None else ran
    if ran is None:
        return None
    cold = {e for e in lifter.funcs if e not in ran and e not in lifter.plt}
    lifter.no_local |= cold
    return len(cold)


# (a function by its own head, a label, a hex address; not a function merely called: "f_80522050(c)" names the callee,
# and the call's place is its return address, which is named too)
_ADDRESS = re.compile(r"(?:void f_|L_|0x)(8[0-9a-fA-F]{7})(?![0-9a-fA-F])")
# (LIFT2) a function named in prose, "f_810a7b70 sets up ..." or "nnMain (f_81222ce0)": the output size edits
# (oot_patches.OUT_EDITS) name their functions only so, and two of their eight places hold no address the pattern above sees
# (f_810a7b70's x0 + 724 and nnMain's 2560 x 1440): the lift gave those functions locals and the edits found nothing. A name
# right before "(" is a call, whose callee keeps its locals. ProjectReLink (pixl27) keeps every f_ name of these files.
_NAMED = re.compile(r"(?<![0-9A-Za-z_])f_(8[0-9a-fA-F]{7})(?![0-9a-fA-F(])")
EDIT_FILES = ("oot_patches.py", "native_replace.py", "oot_native_resolution.py")


def text_passes():
    """a pass that changes the lifted text is on (the locals, A64_SUB_V, A64_VECFP, A64_VBYTES / A64_VMOVES, A64_NATIVE_FP): the
    functions the text edits and the gates read are then written as main writes them (keep_mentioned's plain0), and the hot
    ones without vecfp's `if` (keep_hot). (LIFT1's pieces 1-4 alone, with the locals off, wrote the gated functions with the
    other passes' text: every hl_gates gate and hook missed its recorded hash)"""
    import cmpflags
    import fastvec
    import nativefp
    import stackmarks
    import vecfp
    return bool(a64_lift.local_regs() or a64_lift.local_flags() or cmpflags.on() or stackmarks.on() or vecfp.groups() or
                fastvec.pass_on("VBYTES") or fastvec.pass_on("VMOVES") or nativefp.native_fp())


def mentioned_addresses():
    """Every guest code address HeyListen's text edits name: the heads, labels and hex addresses of nx2/oot_patches.py,
    native_replace.py and oot_native_resolution.py, the functions they name in prose (f_<address> not followed by a call's
    parenthesis), and the addresses host/hl_*.c asks hl_gates.py to gate or hook (gates, step hooks, movie hooks, lift hooks).
    An edit pins its place by such an address, so a function that holds one is a function an edit may change, whatever else
    it wants to see before it acts: the lift leaves each as the edits expect it. An address named for another reason costs
    one function its locals"""
    found = set()
    for name in EDIT_FILES:
        with open(os.path.join(HERE, name), encoding="utf-8") as f:
            s = f.read()
        found |= {int(a, 16) for a in _ADDRESS.findall(s)}
        found |= {int(a, 16) for a in _NAMED.findall(s)}
    import hl_gates
    for table in (hl_gates.wanted(), hl_gates.wanted_steps(), hl_gates.wanted_movies(), hl_gates.wanted_lifts()):
        found |= {int(a, 16) for a in table}
    return found


def keep_mentioned(lifter, addresses):
    """the functions that hold one of `addresses` (an entry, or an instruction's address) keep the context: into lifter.no_local
    and lifter.plain0. Returns how many"""
    entries = sorted(lifter.funcs)
    found = set()
    for a in addresses:
        i = bisect.bisect_right(entries, a) - 1
        e = entries[i] if i >= 0 else None
        if e is not None and (e == a or a in lifter.funcs[e][0]):
            found.add(e)
        else:   # (not in the function that starts before it: code shared with another, or no code at all)
            found.update(x for x, (body, _) in lifter.funcs.items() if a in body)
    lifter.no_local |= found
    lifter.plain0 |= found
    return len(found)


# (what an edit's inserted line carries: the text edits of nx2/oot_patches.py, native_replace.py, oot_native_resolution.py, the
# hl_gates.py hooks, and the output size edits)
PATCH_MARKS = ("(nx2/oot_patches.py", "(nx2/native_replace.py", "(nx2/oot_native_resolution.py", "/* hl gate ", "/* hl step ",
               "/* hl movie ", "/* hl lift ", "(nx2/oot_wide.py")
LOCAL_DECL = re.compile(r"^    uint(?:64_t x\d+_ = c->x\[|8_t fn_ = c->n)", re.M)   # (localize_regs' declarations)
HEAD = re.compile(r"^void f_([0-9a-f]+)\(Ctx \*__restrict A64_NOESC c\) \{$", re.M)


def check_patched(gen):
    """the written C: no function with an edit's mark has locals (the edit's host code would read a stale context). Stops the lift
    naming them; returns how many marked functions it looked at"""
    bad, seen = [], 0
    for path in sorted(glob.glob(os.path.join(glob.escape(gen), "code_*.c"))):
        with open(path, encoding="utf-8", newline="") as f:
            s = f.read()
        if not any(m in s for m in PATCH_MARKS):
            continue
        heads = list(HEAD.finditer(s))
        for k, m in enumerate(heads):
            fn = s[m.start():heads[k + 1].start() if k + 1 < len(heads) else len(s)]
            # (LIFT2) up to its closing brace: what stands between it and the next head belongs to the next function (hl_gates
            # puts a gate's constructor line right above the gated function's head, which counted for the one before it)
            end = fn.rfind("\n}\n")
            if end >= 0:
                fn = fn[:end + 3]
            if any(mk in fn for mk in PATCH_MARKS):
                seen += 1
                if LOCAL_DECL.search(fn):
                    bad.append(m.group(1))
    if bad:
        raise SystemExit("locals: %d edited functions were given locals (%s): the edit's text was not found by the lift's "
                         "keep_mentioned when the function was written" % (len(bad), " ".join(bad[:12])))
    return seen


_keep = [False]   # (the function being emitted keeps its context: emit_function below sets it for localize_regs)
_hotflags = [None]   # (A64_HOT_FLAGS: the entry of the hot function being emitted with flag locals, else None)
_hot = [None]     # (A64_HOT_LOCALS: the entry of the hot function being emitted with locals, else None)
# (the hot functions whose hot passes ran before the locals: the lift's own call of hot_text leaves them as they are). A dict of
# counts, not a set: nx2/chunks.py emits in forked processes and sends their counters back, and the lift's call of hot_text is in
# the parent (nx2/lift.py hands it to chunks.write). As a set it stayed in the workers: on Linux the parent ran hot_text again on
# every such function, and its native names came out doubled (a64_fpx_nat_nat_*: the link found none of them)
_pre_hot = {}
_chain = [lambda text: text]   # (the lift's hot_text, with every pass installed on it: install_hot)
_installed = False


class _Both(str):
    """an instruction's C as the lift writes it (flags as locals); .raw: the translator's text it was made from (after the lift's
    translate passes). .plain, .plain1 and .plain0 are the same instruction written with the flags in the context; .plain1 with
    nx2/vecfp.py's fast path taken off again (a hot function: PGO), .plain0 with nx2/cmpflags.py's too, as the lift wrote it
    before them; each made the first time a function asks, kept"""
    __slots__ = ("raw", "plain", "plain0", "plain1")

    def __new__(cls, text, raw):
        o = str.__new__(cls, text)
        o.raw, o.plain, o.plain0, o.plain1 = raw, None, None, None
        return o


class _View:
    """a function's view of the instructions' texts in one mode (emit_function reads texts[key] only)"""

    def __init__(self, texts, get):
        self.texts = texts
        self.get = get

    def __getitem__(self, key):
        text, flags = self.texts[key]
        return (self.get(text) if isinstance(text, _Both) else text), flags


def install():
    """the defaults, and localize_regs, op_text and Lifter.emit_function wrapped. Once"""
    global _installed
    if _installed:
        return
    _installed = True
    import cmpflags
    import fastvec
    import stackmarks
    import vecfp
    a64_lift.local_regs = local_regs
    a64_lift.local_flags = local_flags
    base_localize = a64_lift.localize_regs
    base_op_text = a64_lift.op_text
    base_emit = a64_lift.Lifter.emit_function

    def kept(text):
        """the function with its registers and flags in the context"""
        a64_lift.local_flags = lambda: False
        try:
            return base_localize(text, False, None)
        finally:
            a64_lift.local_flags = local_flags

    def hot_localized(text, dirty, flags=False):
        """(A64_HOT_LOCALS) a hot function with locals: the hot passes on the text first (their shapes spell c->vreg[N], c->x[N] and
        the helpers' names: after the renaming they would find nothing), then the general and vector registers as locals; the flags
        stay in the context: the text is the plain1 one (a64_fcmp32 and the FP blocks' commit write c->n, c->z ... themselves)"""
        text = _chain[0](text)
        return hot_localized_pre(text, dirty, flags)

    def hot_localized_pre(text, dirty, flags=False):
        """hot_localized on a text the hot passes were already applied to (flags: the flags as locals too, A64_HOT_FLAGS)"""
        if not flags:
            a64_lift.local_flags = lambda: False
        # (nativefp.localize_regs runs nx2/fastvec.py's two passes on a function with locals before it renames the vector registers: a
        # hot function is written without them, the PGO profile was recorded on the control flow they change)
        saved = {n: os.environ.get(n) for n in ("A64_VBYTES", "A64_VMOVES")}
        os.environ["A64_VBYTES"] = os.environ["A64_VMOVES"] = "0"
        # (the vector registers stay in the context: a vector register as a two-word local read whole by the next block is a store-forwarding
        # stall on x86 (tools/bench/lifter_mb --locals: a Q load read by the next op 0.62 -> 0.80 ns, a scalar FNEG read whole 0.55 -> 0.84 ns),
        # and the blocks' loads and stores of a run are one 16-byte access each)
        import nativefp
        vref = nativefp.VREG_REF
        wide = hot_vlocals()
        if not wide:
            nativefp.VREG_REF = re.compile(r"(?!)")
        nativefp.WIDE[0] = wide             # (A64_HOT_VLOCALS: 128-bit locals for the vector registers, and the general
        nativefp.NOGPR[0] = not hot_locals()   # registers stay in the context unless A64_HOT_LOCALS=1 too)
        nativefp.VK[0] = vlocals_k() if wide else 0
        if hot_locals():   # (LIFTREG1: how many registers; the kit's localize_regs reads a64_lift.local_regs() once)
            n = hot_locals_n()
            a64_lift.local_regs = lambda: n
        try:
            return base_localize(text, True, dirty)
        finally:
            a64_lift.local_regs = local_regs
            nativefp.VREG_REF = vref
            nativefp.WIDE[0] = nativefp.NOGPR[0] = False
            nativefp.VK[0] = 0
            a64_lift.local_flags = local_flags
            for n, v in saved.items():
                if v is None:
                    os.environ.pop(n, None)
                else:
                    os.environ[n] = v

    def hot_flag_localized(text, local, dirty):
        """(A64_HOT_FLAGS) a hot function whose flags are locals: the hot passes on the text first (as hot_localized), the two flag helpers
        written out, then the lift's own renaming of c->n, c->z, c->c, c->v (stored back at the tail exits' marks); the registers as the
        function would have them otherwise (the context, or locals under A64_HOT_LOCALS). Not fused: the function as before"""
        text = _chain[0](text)
        _pre_hot[_hotflags[0]] = 1
        fused, ok = fuse_flags(text)
        if local:
            return hot_localized_pre(fused if ok else text, dirty, ok)
        return base_localize(fused, False, None) if ok else kept(text)

    def localize_regs(text, local, dirty):
        if _hotflags[0] is not None:
            return hot_flag_localized(text, _hot[0] is not None, dirty)
        if _keep[0]:
            return kept(text)
        if _hot[0] is not None:
            _pre_hot[_hot[0]] = 1
            return hot_localized(text, dirty)
        return base_localize(text, local, dirty)

    def op_text(t, fpx):
        r = base_op_text(t, fpx)
        if not (local_flags() or text_passes()):
            return r
        return _Both(r, t)

    def written(raw):
        keep = a64_lift.local_flags
        a64_lift.local_flags = lambda: False
        try:
            return base_op_text(raw, set())   # (the FPX shapes it needs were noted at the first writing, from the same text)
        finally:
            a64_lift.local_flags = keep

    def plain_of(text):
        if text.plain is None:
            text.plain = written(text.raw)
        return text.plain

    def plain0_of(text):
        if text.plain0 is None:
            with stackmarks.suspended():   # (the text the gates' hashes were recorded against: the kit's stores, marks and all)
                text.plain0 = written(vecfp.undo(cmpflags.undo(text.raw)))
        return text.plain0

    def plain1_of(text):
        if text.plain1 is None:
            text.plain1 = written(vecfp.undo(text.raw))
        return text.plain1

    def emit_function(self, e, texts):
        _keep[0] = e in self.no_local
        _hotflags[0] = e if e in getattr(self, "hotflags", ()) and e not in self.plain0 else None
        _hot[0] = e if ((hot_locals() or hot_vlocals()) and e in self.plain1 and e not in self.no_local and not _keep[0]) else None
        try:
            if e in self.plain0:
                texts = _View(texts, plain0_of)
            elif e in self.plain1:
                texts = _View(texts, plain1_of)
            elif e in self.no_local:
                texts = _View(texts, plain_of)
            if e in self.plain0:
                with stackmarks.suspended():   # (frame_stores runs in base_emit: those functions keep the kit's marks)
                    return base_emit(self, e, texts)
            return base_emit(self, e, texts)
        finally:
            _keep[0] = False
            _hot[0] = None
            _hotflags[0] = None

    a64_lift.localize_regs = localize_regs
    a64_lift.op_text = op_text
    a64_lift.Lifter.emit_function = emit_function
    # (the lifter's own sets: no_local is the kit's; plain0 is ours. A Lifter is made once a lift: its __init__ is wrapped)
    base_init = a64_lift.Lifter.__init__

    def init(self, *a, **k):
        base_init(self, *a, **k)
        fastvec.PLAIN0.clear()
        self.plain1 = set()   # (the hot functions: the text edits' and the FP blocks' texts, the PGO profile's control flow)
        self.plain0 = fastvec.PLAIN0   # (functions written with the lift's own passes off: the text edits' hashes were recorded against it)

    a64_lift.Lifter.__init__ = init


_HEAD = re.compile(r"^void f_([0-9a-f]{8})\(", re.M)


def install_hot():
    """A64_HOT_LOCALS: a64_lift.hot_text wrapped, after every pass that wraps it (nx2/nativefp.py): a hot function written with locals
    had the whole hot_text applied before its registers were renamed (hot_localized), so the lift's call after it must not apply it
    again. Once; nothing with the option off"""
    if not (hot_locals() or hot_flags() or hot_vlocals()) or getattr(install_hot, "done", False):
        return
    install_hot.done = True
    chain = a64_lift.hot_text
    _chain[0] = chain

    def hot_text(text):
        m = _HEAD.search(text[:400])
        if m and int(m.group(1), 16) in _pre_hot:
            return text
        return chain(text)
    a64_lift.hot_text = hot_text
