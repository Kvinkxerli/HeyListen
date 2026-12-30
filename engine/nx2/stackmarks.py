# Copyright (C) 2026 Sacrappy
"""(LIFTOPT1) The vector stores through SP (and through the frame pointer x29 where the kit proves it is one) leave out the soft write
watch's page marks too, as the kit's general-register ones do (A64_SP_VSTORES).

The kit's stack_stores / frame_stores (third_party/a64-kit/lift/a64_lift.py) turn a store through SP into its _sp variant, which
leaves out the two byte stores of the page marks: the guest stack is never read by the GPU. They only see the text of a store that
starts with `recomp_store..(c,(c->x[31]` or `{ uint64_t _b=c->x[31]; int64_t _o=N; recomp_stp64(`. The stores of floating point and
vector registers are written with a block in between (`{ uint64_t _b=c->x[31]; int64_t _o=160; { uint64_t _p0=0,_p1=0;
memcpy(&_p0,&c->vreg[15][0],8); ...; recomp_stp64(c,(_b+_o),_p0,_p1); }}`, STP S / D of d8-d15 in every function's prologue, STR S / D,
and the second half of an STP Q), so they kept their marks: 8 byte-store instructions (about 28 x86 instructions) for every callee-saved
register pair a function saves. The counts in the hot code of the lift of 5 Dec: 1,084 STP S and 888 STP D sites through SP, 357 + 70 + 20
of the shapes above in one of the six hot pieces.

Exactness: the same premise as the kit's own _sp stores (the stack is not GPU-visible); only a mark is left out, every guest byte is
written as before. A64_MARK_STACK=1 / A64_MARK_FRAME=1 (the kit's switches) keep the marks, as for the general registers.
A64_SP_VSTORES=0 turns this pass off (unset or 1: on). The functions the text edits and the gates name keep the text their hashes were
recorded against (nx2/guest_locals.py asks suspended()).
"""
import os
import re

import a64_lift

# a line of one instruction that binds the base register to SP (or x29) and then stores through `(_b+_o)` or `(_b+_o)+N`
_LINE = {31: "{ uint64_t _b=c->x[31]; int64_t _o=", 29: "{ uint64_t _b=c->x[29]; int64_t _o="}
_STORE = re.compile(r"recomp_(store8|store16|store32|store64|stp32|stp64)\(c,\(_b\+_o\)")
_suspended = [0]


def on():
    v = os.environ.get("A64_SP_VSTORES", "1").strip().lower()
    if v in ("", "1", "on", "true", "yes"):
        return True
    if v in ("0", "off", "false", "no"):
        return False
    raise SystemExit("A64_SP_VSTORES=%s: 1 or 0" % os.environ.get("A64_SP_VSTORES"))


class suspended:
    """with suspended(): the passes below leave the text as the kit writes it (the functions whose hashes were recorded against it)"""
    def __enter__(self):
        _suspended[0] += 1

    def __exit__(self, *a):
        _suspended[0] -= 1


def rewrite(text, reg):
    """the lines of `text` that bind _b to the register and store through it: their stores' helpers as the _sp variants"""
    head = _LINE[reg]
    if head not in text:
        return text
    out = []
    for line in text.split("\n"):
        if line.startswith(head) and line.count("uint64_t _b=") == 1:
            line = _STORE.sub(lambda m: "recomp_%s_sp(c,(_b+_o)" % m.group(1), line)
        out.append(line)
    return "\n".join(out)


_installed = False


def install():
    """a64_lift.stack_stores and frame_stores wrapped. Once; nothing with A64_SP_VSTORES=0"""
    global _installed
    if _installed or not on():
        return
    _installed = True
    base_stack, base_frame = a64_lift.stack_stores, a64_lift.frame_stores

    def stack_stores(text):
        text = base_stack(text)
        if _suspended[0] or os.environ.get("A64_MARK_STACK"):
            return text
        return rewrite(text, 31)

    def frame_stores(text):
        text = base_frame(text)
        if _suspended[0] or os.environ.get("A64_MARK_FRAME"):
            return text
        return rewrite(text, 29)

    a64_lift.stack_stores, a64_lift.frame_stores = stack_stores, frame_stores
