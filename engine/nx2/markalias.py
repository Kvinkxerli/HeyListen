# Copyright (C) 2026 Sacrappy
"""(LIFTMARK1) Stores through a register that is another register plus a constant are written through that other register, so
the kit's mark grouping (a64_lift.mark_groups) puts them in the group of its stores: A64_MARK_ALIAS.

Where the guest computes `add x13, x12, #1876` and stores through x13, the lift writes `recomp_store64(c,c->x[13] + 0,v)`: a base
register of its own that the group of x12's stores does not include, so that store keeps two page marks of its own (and each such
store of the unrolled zero-fill of 0x8009bb80 paid them, next to the group's one). Inside a run of code (the kit's run: no label,
branch, call, return or other synchronisation, a64_lift.mg_ends_run), after `x13 = x12 + K` and until x12 or x13 is written, the
address c->x[13] + off is c->x[12] + (K + off) to the bit (64-bit add, modulo 2^64 either way). Each such store is rewritten
through x12; the lines that define x13 stay. The kit's grouping then marks the span of all of them once, as it does for stores
through x12 written that way; its own proof stands (every store of a group is followed by the release store of a mark of its
page before any synchronisation, the group's span covers each store).

A root register of 31 (SP): the store is written as its _sp variant at once (the stack is never GPU-visible: the same premise as the
kit's stack_stores; A64_MARK_STACK=1 keeps the marks).

Not rewritten: a line that writes a register (post- and pre-index forms: the order inside the line is the kit's), a 32-bit add
(the result is masked: not a plain sum), a function with registers as C locals (xN_: the kit leaves those alone).
A64_MARK_ALIAS=0 turns the pass off (unset or 1: on); then the text is the kit's, byte for byte. Running it again changes nothing.
"""
import os
import re

import a64_lift

# one instruction: `{ uint64_t _a=c->x[B], _b=KULL; uint64_t _r=_a+_b; c->x[D]=_r; }` (ADD / SUB immediate, 64-bit, flags not set)
ADD = re.compile(r"\{ uint64_t _a=c->x\[(\d+)\], _b=(\d+)ULL; uint64_t _r=_a([+-])_b; c->x\[(\d+)\]=_r; \}\Z")
# MOV (register): `{ uint64_t _r = ((uint64_t)0 | ((c->x[S]) << 0)); c->x[D] = _r; }`
MOV = re.compile(r"\{ uint64_t _r = \(\(uint64_t\)0 \| \(\(c->x\[(\d+)\]\) << 0\)\); c->x\[(\d+)\] = _r; \}\Z")
# the address forms of a store (the text after "recomp_X(c,"), as the kit's MG_ADDR reads them
ADDR_X = re.compile(r"(recomp_(?:store8|store16|store32|store64|stp32|stp64)\(c,)c->x\[(\d+)\] \+ (-?\d+),")
ADDR_XU = re.compile(r"(recomp_(?:store8|store16|store32|store64|stp32|stp64)\(c,)\(c->x\[(\d+)\]\+(\d+)ULL\),")
BASE_BO = re.compile(r"\A(\s*\{ uint64_t _b=)c->x\[(\d+)\]; int64_t _o=(-?\d+);")
STORE_ANY = re.compile(r"recomp_(?:store8|store16|store32|store64|stp32|stp64)\(c,")
STORE_NAME = re.compile(r"recomp_(store8|store16|store32|store64|stp32|stp64)\(c,")
MG_HEAD = a64_lift.MG_HEAD


HEAD_NAME = re.compile(r"\s*void (f_[0-9a-f]+)\(")
_held = []


def protected():
    """the functions nx2/hl_gates.py gates or hooks (host/hl_*.c): their lifted text is hashed after the marks' grouping, as the kit leaves it, so
    this pass leaves them alone (a changed store address there and the gate or the hook is lost). {"f_<address>"}; empty when hl_gates is not importable"""
    if not _held:
        try:
            import hl_gates
            found = set()
            for table in (hl_gates.wanted(), hl_gates.wanted_steps(), hl_gates.wanted_movies(), hl_gates.wanted_lifts()):
                found |= {"f_%x" % int(a, 16) for a in table}
            _held.append(found)
        except ImportError:
            _held.append(set())
    return _held[0]


def on():
    # A64_MARK_ALIAS (lift time, on unless 0): stores through a register that is another register plus a constant are written through that other
    # register, so the page marks of its group cover them (nx2/markalias.py); 0: the kit's text, byte for byte
    v = os.environ.get("A64_MARK_ALIAS", "1").strip().lower()
    if v in ("", "1", "on", "true", "yes"):
        return True
    if v in ("0", "off", "false", "no"):
        return False
    raise SystemExit("A64_MARK_ALIAS=%s: 1 or 0" % os.environ.get("A64_MARK_ALIAS"))


def _writes(line):
    return {int(a or b) for a, b in a64_lift.REG_WRITE.findall(line)} if (
        "=" in line or "&c->x" in line or "++" in line or "--" in line) else set()


def _sp_variant(text):
    return STORE_NAME.sub(lambda m: "recomp_%s_sp(c," % m.group(1), text)


def alias_lines(lines, st):
    """lines with the stores through an alias written through its root"""
    alias = {}   # register -> (root, K)
    keep_stack = bool(os.environ.get("A64_MARK_STACK"))
    out = []
    for line in lines:
        if "c->x" not in line and not alias:
            out.append(line)
            continue
        if a64_lift.mg_ends_run(line):
            alias.clear()
            out.append(line)
            continue
        w = _writes(line)
        stripped = line.strip()
        new = line
        if alias and not w and "recomp_st" in line:
            m = BASE_BO.match(line)
            if m and int(m.group(2)) in alias and line.count("uint64_t _b=") == 1:
                root, k = alias[int(m.group(2))]
                new = "%sc->x[%d]; int64_t _o=%d;%s" % (m.group(1), root, int(m.group(3)) + k, line[m.end():])
                if root == 31 and not keep_stack:
                    new = _sp_variant(new)
                st["rewritten"] += len(STORE_ANY.findall(new))
            else:
                def x_form(m):
                    r = int(m.group(2))
                    if r not in alias:
                        return m.group(0)
                    root, k = alias[r]
                    pre = m.group(1)
                    if root == 31 and not keep_stack:
                        pre = _sp_variant(pre)
                    st["rewritten"] += 1
                    return "%sc->x[%d] + %d," % (pre, root, int(m.group(3)) + k)

                def xu_form(m):
                    r = int(m.group(2))
                    if r not in alias:
                        return m.group(0)
                    root, k = alias[r]
                    pre = m.group(1)
                    if root == 31 and not keep_stack:
                        pre = _sp_variant(pre)
                    st["rewritten"] += 1
                    return "%sc->x[%d] + %d," % (pre, root, int(m.group(3)) + k)
                new = ADDR_X.sub(x_form, line)
                new = ADDR_XU.sub(xu_form, new)
        out.append(new)
        # the state after the line
        a = ADD.match(stripped)
        mv = MOV.match(stripped) if a is None else None
        if a is not None or mv is not None:
            if a is not None:
                src, k, d = int(a.group(1)), int(a.group(2)), int(a.group(4))
                if a.group(3) == "-":
                    k = -k
            else:
                src, k, d = int(mv.group(1)), 0, int(mv.group(2))
            root, kk = alias.get(src, (src, 0))
            for r in [r for r, (b, _) in alias.items() if b == d or r == d]:
                del alias[r]
            if d != src and d != root and root != d:
                alias[d] = (root, kk + k)
            continue
        for r in w:
            alias.pop(r, None)
            for q in [q for q, (b, _) in alias.items() if b == r]:
                del alias[q]
    return out


def alias_text(text, stats=None):
    """text (C of lifted functions) with the stores through aliases written through their roots"""
    st = stats if stats is not None else {}
    st.setdefault("rewritten", 0)
    if not on() or "recomp_st" not in text:
        return text
    starts = [0] + [m.start() + 1 for m in MG_HEAD.finditer(text)]
    starts.append(len(text))
    out = []
    held = protected()
    for a, b in zip(starts, starts[1:]):
        part = text[a:b]
        if part.count("recomp_st") < 1 or part.count("_ = c->x[") and a64_lift.MG_LOCAL.search(part):
            out.append(part)
            continue
        if held and HEAD_NAME.match(part) and HEAD_NAME.match(part).group(1) in held:
            st["held"] = st.get("held", 0) + 1
            out.append(part)
            continue
        out.append("\n".join(alias_lines(part.split("\n"), st)))
    return "".join(out)


def alias_files(paths, stats=None):
    """alias_text over C files, in place. The files changed"""
    if not on():
        return 0
    changed = 0
    for path in paths:
        with open(path, encoding="utf-8", newline="") as f:
            text = f.read()
        new = alias_text(text, stats)
        if new != text:
            with open(path, "w", encoding="utf-8", newline="") as f:
                f.write(new)
            changed += 1
    return changed


# the marks a text pays: a store without _sp marks its pages itself, a group mark line marks its span
MARKED = re.compile(r"recomp_(?:store8|store16|store32|store64|stp32|stp64)\(c,")


def count_marks(text):
    """(stores that mark by themselves, group mark lines) of a lifted C text"""
    own = 0
    group = 0
    for line in text.split("\n"):
        if line.startswith("A64_INLINE"):
            continue
        if line.startswith("    A64_MARK(("):
            group += 1
        elif "recomp_st" in line:
            own += len(MARKED.findall(line))
    return own, group


def _want_stats():
    return os.environ.get("A64_MARK_STATS", "").strip() not in ("", "0")


def _add(stats, key, counts):
    stats[key + "_own"] = stats.get(key + "_own", 0) + counts[0]
    stats[key + "_group"] = stats.get(key + "_group", 0) + counts[1]


def pre(paths, stats):
    """before the kit's grouping (nx2/chunks.py edit_c): the stores through aliases rewritten (A64_MARK_ALIAS), in place. A64_MARK_EACH=1:
    nothing. A64_MARK_STATS=1: first the counts the text would have with the kit's grouping alone (for the lift's report)"""
    if os.environ.get("A64_MARK_EACH"):
        return 0
    want = _want_stats()
    changed = 0
    for path in paths:
        with open(path, encoding="utf-8", newline="") as f:
            text = f.read()
        if want:
            _add(stats, "marks_kit", count_marks(a64_lift.mark_groups(text)))
        new = alias_text(text, stats)
        if new != text:
            with open(path, "w", encoding="utf-8", newline="") as f:
                f.write(new)
            changed += 1
    return changed


def post(paths, stats):
    """after the kit's grouping: the counts of the finished text (A64_MARK_STATS=1)"""
    if not _want_stats() or os.environ.get("A64_MARK_EACH"):
        return
    for path in paths:
        with open(path, encoding="utf-8", newline="") as f:
            _add(stats, "marks_new", count_marks(f.read()))


def group_files(paths, stats):
    """pre, the kit's grouping, post (the whole of the marks' step, as one call)"""
    pre(paths, stats)
    a64_lift.group_marks(paths, stats)
    post(paths, stats)
