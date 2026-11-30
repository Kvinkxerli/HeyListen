# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""Added code modules (exefs/subsdk1..9) of exeFS mods: which ones the recompiled game can run, and how the build takes them.

    python -I nx2/subsdk_mods.py check <mod folder> [--exefs <the game's exefs folder>]     one JSON line: the verdict
    python -I nx2/subsdk_mods.py scan <module file>                                          what the reading found (JSON)

The game is translated ahead of time, so code a mod brings must be translated with it, and code that rewrites the game's
instructions in memory while it runs (exlaunch, Skyline and the loaders built on them) cannot work: there is nothing in memory
to rewrite. One family can: a module with no symbol imports that finds the game's main module with QueryMemory, writes the
addresses of its own functions into data slots of the game, and calls the game's functions through computed addresses, while
the mod's .ips turns one or two of the game's instructions into calls to small bridges (in main's code page tail) that read
those slots and jump to the module when a slot is set. Nothing is rewritten at run time, so the build can translate the
module, the bridges and the patched game together.

The cost: the module's functions keep their registers in the context (keep_context below: hand-written code of this family keeps
values in caller-saved registers across its own calls), so they lose the register-locals speed-up of the game's code. A module
runs a few hundred instructions a frame: nothing measurable. The game's own code is lifted exactly as without the mod, except
the functions a patch changes and a function an added module jumps into the middle of (it is cut there).

What the check reads, never runs: the NSO's header and segments (sizes capped, every offset bounded), its MOD0 and dynamic
section (bounded counts, no recursion), its relocations and symbols, and every instruction of its .text. Supported = all of:
  - a well formed NSO0 within the caps below, with a MOD0 and a DT_INIT (its start code, which the console's loader calls);
  - no DT_NEEDED and no symbol import (we provide none: such a module needs another module, a "core");
  - relocations: R_AARCH64_RELATIVE only;
  - system calls only from SVC_OK; no instruction cache maintenance, no data cache clean to the point of unification (both are
    how code that rewrites code makes its writes run), no other system instruction than barriers, hints, DC ZVA, and reads of
    the counters, thread registers and floating-point state; no write to system registers other than FPCR / FPSR / NZCV;
  - every indirect branch (BR / BLR) has a target the reading proves: the game's base + a constant (found as a lifted entry),
    an address in the module itself, a pointer read from memory (the game's vtables and data, the module's own slots);
  - every .ips record of the mod writes inside main (its .text and that segment's page tail, .rodata, .data), when the game's
    exefs is given; the module's slot (subsdkN) is not one the game uses.
"""
import json
import os
import struct
import sys

CAP_FILE = 16 << 20
CAP_TEXT = 4 << 20
CAP_SEGMENT = 16 << 20
CAP_BSS = 64 << 20
CAP_DYNAMIC = 512
CAP_RELOCS = 1 << 18
CAP_SYMBOLS = 1 << 16
PAGE = 0x1000
SLOTS = ["subsdk%d" % i for i in range(1, 10)]

SVC_OK = {0x06: "QueryMemory", 0x1E: "GetSystemTick", 0x27: "OutputDebugString"}
SVC_WHY = {
    0x01: "SetHeapSize (it would take the game's heap)",
    0x02: "SetMemoryPermission (it changes memory permissions)", 0x03: "SetMemoryAttribute (it changes memory attributes)",
    0x04: "MapMemory (it maps memory)", 0x05: "UnmapMemory (it unmaps memory)",
    0x13: "MapSharedMemory (it maps memory)", 0x14: "UnmapSharedMemory (it unmaps memory)",
    0x15: "CreateTransferMemory (it maps memory)", 0x2A: "FlushEntireDataCache (cache maintenance, the mark of code that writes code)",
    0x2B: "FlushDataCache (cache maintenance, the mark of code that writes code)",
    0x2C: "MapPhysicalMemory (it maps memory)", 0x2D: "UnmapPhysicalMemory (it unmaps memory)",
    0x4B: "CreateCodeMemory (it makes code at run time)", 0x4C: "ControlCodeMemory (it makes code at run time)",
    0x73: "SetProcessMemoryPermission (it changes code permissions)", 0x74: "MapProcessMemory (it maps memory)",
    0x75: "UnmapProcessMemory (it unmaps memory)", 0x77: "MapProcessCodeMemory (it maps code)",
    0x78: "UnmapProcessCodeMemory (it unmaps code)", 0x08: "CreateThread (a thread of its own)",
}
# system registers by their 15-bit encoding (op0's low bit, op1, CRn, CRm, op2)
SYSREG = {0x5F01: "cntpct_el0", 0x5F02: "cntvct_el0", 0x5F00: "cntfrq_el0", 0x5E82: "tpidr_el0", 0x5E83: "tpidrro_el0",
          0x5A20: "fpcr", 0x5A21: "fpsr", 0x5A10: "nzcv", 0x5807: "dczid_el0"}
MRS_OK = set(SYSREG)
MSR_OK = {0x5A20, 0x5A21, 0x5A10}


class Unsupported(Exception):
    pass


# --- the NSO, read with every offset bounded ---------------------------------------------------------------------------

def lz4_block(src, size):
    """An LZ4 block decoded into exactly size bytes; raises Unsupported on anything malformed (bounded: never more than size)"""
    out = bytearray()
    i, n = 0, len(src)
    while i < n:
        t = src[i]
        i += 1
        lit = t >> 4
        if lit == 15:
            while True:
                if i >= n:
                    raise Unsupported("a compressed segment is cut short")
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        if i + lit > n or len(out) + lit > size:
            raise Unsupported("a compressed segment runs past its size")
        out += src[i:i + lit]
        i += lit
        if i >= n:
            break
        if i + 2 > n:
            raise Unsupported("a compressed segment is cut short")
        off = src[i] | src[i + 1] << 8
        i += 2
        m = t & 15
        if m == 15:
            while True:
                if i >= n:
                    raise Unsupported("a compressed segment is cut short")
                b = src[i]
                i += 1
                m += b
                if b != 255:
                    break
        m += 4
        if off == 0 or off > len(out) or len(out) + m > size:
            raise Unsupported("a compressed segment refers outside itself")
        for _ in range(m):
            out.append(out[-off])
    if len(out) != size:
        raise Unsupported("a compressed segment decodes to %d bytes, %d expected" % (len(out), size))
    return bytes(out)


def read_nso(raw):
    """{segs: [(module offset, bytes)] x3, bss, image (bytearray: the module as mapped, bss included), text_size}"""
    if len(raw) > CAP_FILE:
        raise Unsupported("the module is %d bytes, more than the %d MB a module of this family needs" % (len(raw), CAP_FILE >> 20))
    if len(raw) < 0x100 or raw[:4] != b"NSO0":
        raise Unsupported("the file is not a module (no NSO0 header)")
    flags = struct.unpack_from("<I", raw, 0xC)[0]
    segs = []
    for i in range(3):
        foff, moff, size = struct.unpack_from("<III", raw, 0x10 + 0x10 * i)
        csize = struct.unpack_from("<I", raw, 0x60 + 4 * i)[0]
        if size > (CAP_TEXT if i == 0 else CAP_SEGMENT) or moff % PAGE or moff > CAP_SEGMENT * 3:
            raise Unsupported("segment %d is too large or misplaced" % i)
        if foff < 0x100 or foff + csize > len(raw):
            raise Unsupported("segment %d lies outside the file" % i)
        data = raw[foff:foff + csize]
        if flags >> i & 1:
            data = lz4_block(data, size)
        elif csize != size:
            raise Unsupported("segment %d's stored size is not its size" % i)
        segs.append((moff, data))
    if segs[0][0] != 0 or not (segs[0][0] + len(segs[0][1]) <= segs[1][0] and segs[1][0] + len(segs[1][1]) <= segs[2][0]):
        raise Unsupported("the segments are not in order (.text at 0, then .rodata, then .data)")
    bss = struct.unpack_from("<I", raw, 0x3C)[0]
    if bss > CAP_BSS:
        raise Unsupported("the module asks for %d MB of zeroed memory" % (bss >> 20))
    end = segs[2][0] + len(segs[2][1])
    image = bytearray(end + bss)
    for moff, data in segs:
        image[moff:moff + len(data)] = data
    return {"segs": segs, "bss": bss, "image": image, "text_size": len(segs[0][1])}


def _u32(img, off):
    if off < 0 or off + 4 > len(img):
        raise Unsupported("a header field points outside the module")
    return struct.unpack_from("<I", img, off)[0]


def read_dynamic(m):
    """MOD0 and the dynamic section: {init, needed, relocs [(offset, type, symbol, addend)], imports [names]}"""
    img = m["image"]
    mod0 = _u32(img, 4)
    if mod0 & 3 or mod0 + 28 > len(img) or img[mod0:mod0 + 4] != b"MOD0":
        raise Unsupported("no MOD0 header (the console's loader could not load it)")
    dyn = mod0 + struct.unpack_from("<i", img, mod0 + 4)[0]
    if dyn < 0 or dyn + 16 > len(img):
        raise Unsupported("the dynamic section lies outside the module")
    d = {}
    for i in range(CAP_DYNAMIC):
        at = dyn + 16 * i
        if at + 16 > len(img):
            raise Unsupported("the dynamic section runs past the module")
        tag, val = struct.unpack_from("<qQ", img, at)
        if tag == 0:
            break
        d.setdefault(tag, []).append(val)
    else:
        raise Unsupported("the dynamic section has no end")
    out = {"init": d.get(12, [None])[0], "needed": len(d.get(1, [])), "relocs": [], "imports": []}
    strtab, strsz = d.get(5, [0])[0], d.get(10, [0])[0]
    syms = []
    if 6 in d:
        symtab, ent = d[6][0], d.get(11, [24])[0]
        if ent != 24:
            raise Unsupported("its symbol table is not of the usual form")
        count = (strtab - symtab) // 24 if strtab > symtab else 0
        if count > CAP_SYMBOLS or symtab + 24 * count > len(img):
            raise Unsupported("its symbol table is out of bounds")
        for k in range(count):
            name_off, info, _, shndx, value, _ = struct.unpack_from("<IBBHQQ", img, symtab + 24 * k)
            name = ""
            if name_off:
                if strtab + name_off >= len(img) or name_off >= max(strsz, 1):
                    raise Unsupported("a symbol name lies outside the string table")
                e = img.find(b"\0", strtab + name_off, min(len(img), strtab + name_off + 512))
                name = bytes(img[strtab + name_off:e if e >= 0 else strtab + name_off + 512]).decode("latin-1")
            syms.append((name, shndx))
            if name and shndx == 0:
                out["imports"].append(name)
    for tag_off, tag_size in ((7, 8), (23, 2)):
        if tag_off in d:
            off, size = d[tag_off][0], d.get(tag_size, [0])[0]
            if size % 24 or size // 24 > CAP_RELOCS or off + size > len(img):
                raise Unsupported("its relocation table is out of bounds")
            for j in range(off, off + size, 24):
                r_off, info, add = struct.unpack_from("<QQq", img, j)
                out["relocs"].append((r_off, info & 0xFFFFFFFF, info >> 32, add))
    if 36 in d:
        out["relr"] = True
    return out


# --- the instructions ----------------------------------------------------------------------------------------------------

def _sx(v, bits):
    return v - (1 << bits) if v >> (bits - 1) & 1 else v


def branch_target(pc, w):
    """the target of a direct branch (B, BL, B.cond, CBZ/CBNZ, TBZ/TBNZ), or None"""
    if (w & 0x7C000000) == 0x14000000:
        return pc + 4 * _sx(w & 0x3FFFFFF, 26)
    if (w & 0xFF000010) == 0x54000000 or (w & 0x7E000000) == 0x34000000:
        return pc + 4 * _sx((w >> 5) & 0x7FFFF, 19)
    if (w & 0x7E000000) == 0x36000000:
        return pc + 4 * _sx((w >> 5) & 0x3FFF, 14)
    return None


def ends_block(w):
    return ((w & 0xFC000000) == 0x14000000 or (w & 0xFFFFFC1F) in (0xD61F0000, 0xD63F0000, 0xD65F0000)
            or (w & 0xFE1FFC1F) == 0xD61F0000)


def writes(w, r):
    """does w write general register r (0..30)? Conservative: a form not known to leave r alone counts as writing it when its
    destination field is r (the value is then unknown: a target is unproved, never wrongly proved)"""
    rd, rn, rt2, rs = w & 31, (w >> 5) & 31, (w >> 10) & 31, (w >> 16) & 31
    op0 = (w >> 25) & 0xF
    if op0 in (0xA, 0xB):   # branches, exceptions, system
        if (w & 0xFC000000) == 0x94000000 or (w & 0xFFFFFC1F) == 0xD63F0000:
            return r == 30
        if (w & 0xFFF00000) == 0xD5300000 or (w & 0xFFF80000) == 0xD5280000:   # MRS, SYSL
            return rd == r
        return False
    if op0 & 0b0101 == 0b0100:   # loads and stores
        vec = (w >> 26) & 1
        if (w & 0x3F000000) == 0x08000000:   # exclusives, acquire / release
            return r in (rd, rs, rt2)
        if (w & 0x3A000000) == 0x28000000:   # pairs
            load = (w >> 22) & 1
            return bool((load and not vec and r in (rd, rt2)) or ((w >> 23) & 3 in (1, 3) and rn == r))
        if (w & 0x3B000000) == 0x18000000:   # literal loads
            return not vec and rd == r
        if (w & 0x3B000000) == 0x39000000:   # unsigned offset
            return bool((w >> 22) & 3) and not vec and rd == r
        if (w & 0x3B000000) == 0x38000000:   # register offset, unscaled, pre / post index, atomics
            if (w >> 21) & 1 and (w >> 10) & 3 == 0:
                return rd == r   # (atomics return the old value)
            wb = not (w >> 21) & 1 and (w >> 10) & 3 in (1, 3)
            return bool((((w >> 22) & 3) and not vec and rd == r) or (wb and rn == r))
        return rd == r
    return rd == r   # (data processing; SIMD and floating point: FMOV, UMOV, FCVTZS... write a general register)


# abstract register values: ("c", v) a constant, ("own", v) an address in the module, ("slot", S, c) the word read from the
# module's own address S plus c (S holds the found game base when c is an offset into the game's code), ("load",) a pointer
# read from memory, ("u",) unknown
U = ("u",)
LOAD = ("load",)
MASK64 = (1 << 64) - 1


def _meet(a, b):
    return a if a == b else U


def _adr(pc, w):
    imm = _sx(((w >> 5) & 0x7FFFF) << 2 | (w >> 29) & 3, 21)
    return pc + imm if not w >> 31 else (pc & ~0xFFF) + (imm << 12)


def _plus(v, k):
    if v[0] == "c":
        return ("c", (v[1] + k) & MASK64)
    if v[0] == "own":
        return ("own", v[1] + k)
    if v[0] == "slot":
        return ("slot", v[1], v[2] + k)
    return U


def step(pc, w, st):
    """the state after the instruction (st: a list of 31 values, changed in place); calls clobber x0-x18 and x30"""
    rd, rn, rm = w & 31, (w >> 5) & 31, (w >> 16) & 31
    get = lambda r: st[r] if r < 31 else U   # (31: sp or the zero register; neither holds an address the reading follows)
    new = None
    if (w & 0x1F000000) == 0x10000000:   # ADR, ADRP
        new = ("own", _adr(pc, w))
    elif (w & 0x7F800000) in (0x52800000, 0x12800000):   # MOVZ, MOVN
        hw, imm = (w >> 21) & 3, (w >> 5) & 0xFFFF
        v = imm << (16 * hw)
        if (w & 0x60000000) == 0:
            v = ~v
        new = ("c", v & (MASK64 if w >> 31 else 0xFFFFFFFF))
    elif (w & 0x7F800000) == 0x72800000:   # MOVK
        hw, imm = (w >> 21) & 3, (w >> 5) & 0xFFFF
        p = get(rd)
        new = ("c", (p[1] & ~(0xFFFF << (16 * hw)) | imm << (16 * hw)) & (MASK64 if w >> 31 else 0xFFFFFFFF)) if p[0] == "c" else U
    elif (w & 0xFFE0FFE0) == 0xAA0003E0:   # MOV Xd, Xm
        new = get(rm)
    elif (w & 0xFFE0FFE0) == 0x2A0003E0:   # MOV Wd, Wm
        p = get(rm)
        new = ("c", p[1] & 0xFFFFFFFF) if p[0] == "c" else U
    elif (w & 0xFF800000) == 0x91000000:   # ADD Xd, Xn, #imm
        new = _plus(get(rn), ((w >> 10) & 0xFFF) << (12 if (w >> 22) & 1 else 0))
    elif (w & 0xFF20FC00) == 0x8B000000:   # ADD Xd, Xn, Xm
        a, b = get(rn), get(rm)
        new = _plus(a, b[1]) if b[0] == "c" else _plus(b, a[1]) if a[0] == "c" else U
    elif (w & 0xFFC00000) == 0xF9400000:   # LDR Xt, [Xn, #imm]
        a = _plus(get(rn), ((w >> 10) & 0xFFF) * 8)
        new = ("slot", a[1], 0) if a[0] == "own" else LOAD
    elif (w & 0xFFFFFC00) == 0xC8DFFC00:   # LDAR Xt, [Xn]
        a = get(rn)
        new = ("slot", a[1], 0) if a[0] == "own" else LOAD
    elif (w & 0xFF000000) == 0x58000000:   # LDR Xt, literal
        new = ("slot", pc + 4 * _sx((w >> 5) & 0x7FFFF, 19), 0)
    elif (w & 0xFFE00C00) == 0xF8600800:   # LDR Xt, [Xn, Xm]
        new = LOAD
    if (w & 0xFC000000) == 0x94000000 or (w & 0xFFFFFC1F) == 0xD63F0000 or (w & 0xFFE0001F) == 0xD4000001:
        for r in list(range(19)) + [30]:
            st[r] = U
        return
    if new is not None:
        if rd < 31:
            st[rd] = new
        if (w & 0x3B000000) == 0x38000000 and writes(w, rn) and rn != rd:   # (a load's write-back)
            st[rn] = U
        return
    for r in range(31):
        if st[r] is not U and writes(w, r):
            st[r] = U


def _ascii(text, at):
    b = text[at:at + 4]
    return len(b) == 4 and all(32 <= c < 127 or c == 0 for c in b)


def analyse(text, entries):
    """A forward reading of the module's code from its entries: (targets: [(pc, value)] of every BR / BLR reached, own
    pointers found [offsets], direct branches out of the module [pcs]). Calls carry the caller's state to the callee (helpers
    that use a register their caller set), with x0-x18 and x30 unknown after them."""
    n = len(text) // 4
    words = struct.unpack_from("<%dI" % n, text)
    state_in = {}
    work = []
    own_ptrs = set()
    out_of_module = set()

    def push(at, st):
        if not (0 <= at < 4 * n) or at & 3:
            return
        old = state_in.get(at)
        new = tuple(st) if old is None else tuple(_meet(a, b) for a, b in zip(old, st))
        if new != old:
            state_in[at] = new
            work.append(at)

    leaders = set(entries)
    for i, w in enumerate(words):
        t = branch_target(4 * i, w)
        if t is not None:
            leaders.add(t)
    for e in sorted(entries):
        push(e, [U] * 31)
    rounds = 0
    targets = {}
    while work:
        rounds += 1
        if rounds > 200000:
            raise Unsupported("its code is too tangled to read through")
        at = work.pop()
        st = list(state_in[at])
        pc = at
        while 0 <= pc < 4 * n:
            w = words[pc // 4]
            if pc != at and (pc in state_in or pc in leaders):   # (a block that others enter too: carried there)
                push(pc, st)
                break
            if (w & 0xFFFFFC1F) in (0xD61F0000, 0xD63F0000):   # BR / BLR
                v = st[(w >> 5) & 31] if ((w >> 5) & 31) < 31 else U
                targets[pc] = _meet(targets[pc], v) if pc in targets else v
                if v[0] == "own" and 0 <= v[1] < 4 * n and not v[1] & 3 and v[1] not in own_ptrs:
                    own_ptrs.add(v[1])
                    push(v[1], [U] * 31)
            if ((w & 0xFFFFFC00) == 0xC89FFC00 or (w & 0xFFC00000) == 0xF9000000 or (w & 0xFFE00C00) == 0xF8200800) and (w & 31) < 31:
                v = st[w & 31]
                if v[0] == "own" and 0 <= v[1] < 4 * n and not v[1] & 3 and ((w >> 5) & 31) != 31 and not _ascii(text, v[1]) and v[1] not in own_ptrs:
                    own_ptrs.add(v[1])
                    push(v[1], [U] * 31)
            if (w & 0xFFFFFC1F) == 0xD63F0000:
                for r in range(8):
                    v = st[r]
                    if v[0] == "own" and 0 <= v[1] < 4 * n and not v[1] & 3 and not _ascii(text, v[1]) and v[1] not in own_ptrs:
                        own_ptrs.add(v[1])
                        push(v[1], [U] * 31)
            t = branch_target(pc, w)
            if t is not None and not (0 <= t < 4 * n):
                out_of_module.add(pc)
            if (w & 0xFC000000) == 0x94000000:   # BL: the callee gets the caller's state
                push(t, [U if r == 30 else v for r, v in enumerate(st)])
            elif t is not None:
                after = list(st)
                step(pc, w, after)
                push(t, after)
                if (w & 0xFC000000) == 0x14000000:
                    break
            if (w & 0xFFFFFC1F) in (0xD61F0000, 0xD65F0000) or w >> 16 == 0 or (w & 0xFFE0001F) == 0xD4200000:   # BR, RET, UDF, BRK
                break
            step(pc, w, st)
            pc += 4
    return targets, own_ptrs, out_of_module, words


def scan(raw):
    """Everything the check and the build need from one module: {init, svcs, sysregs, base_targets (offsets into the game's
    main the module branches to: the found base + a constant), own_targets (its own code reached by pointer), unproved:
    [(pc, why)], refusals: [why]}. Raises Unsupported for a module that cannot be read"""
    m = read_nso(raw)
    dyn = read_dynamic(m)
    text = bytes(m["segs"][0][1])
    if len(text) % 4 or not text:
        raise Unsupported("its code is not a whole number of instructions")
    res = {"init": dyn["init"], "text_size": len(text), "image_size": (len(m["image"]) + PAGE - 1) & ~(PAGE - 1),
           "svcs": {}, "sysregs": [], "base_targets": set(), "own_targets": set(), "unproved": [], "refusals": [],
           "imports": dyn["imports"], "needed": dyn["needed"], "relocs": len(dyn["relocs"]), "base_slots": [], "indirect": 0}
    init_ok = dyn["init"] is not None and dyn["init"] < len(text) and not dyn["init"] & 3
    if not init_ok:
        res["refusals"].append("it has no start code (DT_INIT) in its code")
    for (_, typ, sym, _) in dyn["relocs"]:
        if typ != 1027 or sym:
            res["refusals"].append("it has relocations of a kind (%d) only a module linked against another one has" % typ)
            break
    if dyn.get("relr"):
        res["refusals"].append("it has packed relocations (DT_RELR), which this family does not use")
    entries = {0} | ({dyn["init"]} if init_ok else set())
    entries |= {add for (_, typ, _, add) in dyn["relocs"] if typ == 1027 and 0 <= add < len(text) and not add & 3}
    targets, own_ptrs, out_of_module, words = analyse(text, entries)
    for i, w in enumerate(words):
        if (w & 0xFFE0001F) == 0xD4000001:
            k = (w >> 5) & 0xFFFF
            res["svcs"][k] = res["svcs"].get(k, 0) + 1
            if k not in SVC_OK:
                res["refusals"].append("it calls the system: %s" % SVC_WHY.get(k, "system call 0x%x, which is not known to be harmless" % k))
        elif (w & 0xFFE0001F) in (0xD4000002, 0xD4000003):
            res["refusals"].append("it calls the hypervisor or the secure monitor")
        elif (w & 0xFFF00000) == 0xD5300000:   # MRS
            key = (w >> 5) & 0x7FFF
            if key not in MRS_OK:
                res["refusals"].append("it reads a system register (encoding 0x%x) the game never reads" % key)
            else:
                res["sysregs"].append(SYSREG[key])
        elif (w & 0xFFF00000) == 0xD5100000:   # MSR (register)
            if (w >> 5) & 0x7FFF not in MSR_OK:
                res["refusals"].append("it writes a system register")
        elif (w & 0xFFF80000) == 0xD5080000:   # SYS: IC / DC / AT / TLBI
            op1, crn, crm, op2 = (w >> 16) & 7, (w >> 12) & 15, (w >> 8) & 15, (w >> 5) & 7
            if crn == 7 and crm in (1, 5):
                res["refusals"].append("it maintains the instruction cache: it rewrites code at run time")
            elif crn == 7 and crm in (11, 13):
                res["refusals"].append("it cleans the data cache to the point of unification: it writes code at run time")
            elif not (crn == 7 and crm == 4 and op1 == 3 and op2 == 1):   # (DC ZVA: zeroing, harmless)
                res["refusals"].append("it uses a system instruction (cache or translation maintenance)")
        elif (w & 0xFFF8F01F) == 0xD500401F:   # MSR (immediate): PSTATE
            res["refusals"].append("it changes the processor state (MSR to PSTATE)")
        elif (w & 0xFE9FF000) == 0xD61F0800:   # BRAA / BLRAA ...
            res["unproved"].append((4 * i, "an authenticated indirect branch"))
    slots = {v[1] for v in targets.values() if v[0] == "slot" and v[2]}
    res["base_slots"] = sorted(slots)
    for pc, v in sorted(targets.items()):
        res["indirect"] += 1
        call = words[pc // 4] & 0x200000
        if v[0] == "slot" and v[2]:
            res["base_targets"].add(v[2])
        elif v[0] == "own" and 0 <= v[1] < len(text) and not v[1] & 3:
            res["own_targets"].add(v[1])
        elif v[0] in ("load", "slot"):   # (a pointer read from memory: the game's vtables and tables, its own slots)
            pass
        else:
            res["unproved"].append((pc, "an indirect %s whose target the reading cannot prove" % ("call" if call else "jump")))
    res["own_targets"] |= {p for p in own_ptrs if p not in entries}
    for pc in sorted(out_of_module):
        res["unproved"].append((pc, "a direct branch out of its own code"))
    if len(slots) > 1:
        res["unproved"].append((0, "more than one base it branches from (slots %s)" % ", ".join("0x%x" % s for s in sorted(slots))))
    if res["base_targets"] and 0x06 not in res["svcs"]:
        res["unproved"].append((0, "a base it branches from but never asks the system for"))
    if res["imports"]:
        res["refusals"].insert(0, "it needs symbols another module provides (%s): it needs another module (a core) to load it" %
                               ", ".join(sorted(set(res["imports"]))[:4]))
    if res["needed"]:
        res["refusals"].insert(0, "it names other modules it needs (DT_NEEDED)")
    return res



# --- a mod's folder --------------------------------------------------------------------------------------------------------

def module_files(mod_path):
    """[(slot name, path)] of the exefs/subsdk* files of a mod folder"""
    d = os.path.join(mod_path, "exefs")
    out = []
    if os.path.isdir(d):
        for n in sorted(os.listdir(d), key=str.lower):
            low = n.lower()
            if low.startswith("subsdk") and os.path.isfile(os.path.join(d, n)):
                out.append((low, os.path.join(d, n)))
    return out


def ips_records(mod_path):
    """[(file name, build id, [(module offset, bytes)])] of a mod's .ips files (nx2/exefs_mods.py reads them)"""
    import exefs_mods
    out = []
    patches, _ = exefs_mods.patch_files({"path": mod_path})
    for name, path, kind in patches:
        bid, recs, _ = exefs_mods.read_patch(name, path, kind)
        out.append((name, bid, [(off - exefs_mods.HEADER, val) for off, val in recs]))
    return out


def bridge_slots(recs, main_text_end):
    """the game addresses (main offsets) the mod's bridges read through ADRP + ADD / LDR: the data slots they share with the
    module. Two mods whose bridges read the same slot cannot both work (the second module finds it taken and stops)"""
    found = set()
    for off, val in recs:
        if off + len(val) <= 0 or off > main_text_end + PAGE:
            continue
        ws = [int.from_bytes(val[j:j + 4], "little") for j in range(0, len(val) - 3, 4)]
        for j, w in enumerate(ws[:-1]):
            if (w & 0x9F000000) == 0x90000000:
                pc = off + 4 * j
                page = (pc & ~0xFFF) + (_sx(((w >> 5) & 0x7FFFF) << 2 | (w >> 29) & 3, 21) << 12)
                n = ws[j + 1]
                if (n & 0xFF000000) == 0x91000000 and ((n >> 5) & 31) == (w & 31):
                    found.add(page + ((n >> 10) & 0xFFF))
                elif (n & 0xFFC00000) == 0xF9400000 and ((n >> 5) & 31) == (w & 31):
                    found.add(page + ((n >> 10) & 0xFFF) * 8)
    return found


def main_layout(exefs):
    """(main's build id, [(lo, hi)] the patches may write: .text up to its page end, .rodata, .data; main's text end; the game's
    own module slots)"""
    import exefs_mods
    p = os.path.join(exefs, "main")
    m = exefs_mods.Module(p)
    segs = [(s[0], s[0] + len(s[1])) for s in m.segs]
    segs[0] = (segs[0][0], (segs[0][1] + PAGE - 1) & ~(PAGE - 1))
    taken = {n for n in exefs_mods.MODULES if n.startswith("subsdk") and os.path.isfile(os.path.join(exefs, n))}
    return exefs_mods.norm_bid(m.bid), segs, m.segs[0][0] + len(m.segs[0][1]), taken


def verdict(mod_path, exefs=None):
    """{supported, reason, modules: [{slot, ...}]} of a mod folder, for the mod manager. Never raises on a bad file"""
    try:
        mods = module_files(mod_path)
        if not mods:
            return {"supported": True, "reason": "nothing to check: a plain patch (no added code module)", "modules": []}
        rows = []
        layout = main_layout(exefs) if exefs else None
        for slot, path in mods:
            if slot not in SLOTS:
                raise Unsupported("its %s %s" % (slot, "replaces one of the game's own modules" if slot == "subsdk0" else
                                                 "is not a slot an added module can take (subsdk1 to subsdk9)"))
            if os.path.getsize(path) > CAP_FILE:
                raise Unsupported("its %s is larger than %d MB" % (slot, CAP_FILE >> 20))
            with open(path, "rb") as f:
                s = scan(f.read())
            if s["refusals"]:
                raise Unsupported("its %s: %s" % (slot, s["refusals"][0]))
            if s["unproved"]:
                pc, why = s["unproved"][0]
                raise Unsupported("its %s has %s (at 0x%x)" % (slot, why, pc))
            if layout:
                bad = [t for t in s["base_targets"] if t & 3 or not t < layout[1][0][1]]
                if bad:
                    raise Unsupported("its %s branches to main+0x%x, which is not in the game's code" % (slot, bad[0]))
            rows.append({"slot": slot, "svcs": sorted("0x%x" % k for k in s["svcs"]), "calls_into_game": len(s["base_targets"]),
                         "renamed": None})
        try:
            ips = ips_records(mod_path)
        except Exception as e:   # (exefs_mods.PatchError, OSError: its own message)
            raise Unsupported("its patch cannot be read: %s" % e)
        if layout:
            bid, segs, _, taken = layout
            for name, pbid, recs in ips:
                if pbid != bid:
                    raise Unsupported("its patch %s is for another version of the game" % name)
                for off, val in recs:
                    if not any(lo <= off and off + len(val) <= hi for lo, hi in segs):
                        raise Unsupported("its patch %s writes outside the game's main module (0x%x)" % (name, off))
            for row in rows:
                if row["slot"] in taken:
                    row["renamed"] = "a free slot at build time (the game has its own %s)" % row["slot"]
        reason = "a patch and %s added module%s of the supported family (no code rewritten at run time); the game is rebuilt with it" % (
            len(rows), "" if len(rows) == 1 else "s")
        if not layout:
            reason += " (its patch was not checked against the game: no exefs given)"
        return {"supported": True, "reason": reason, "modules": rows}
    except Unsupported as e:
        return {"supported": False, "reason": "not supported: %s" % e, "modules": []}
    except (OSError, ValueError, struct.error, MemoryError, RecursionError) as e:
        return {"supported": False, "reason": "not supported: the module could not be read (%s)" % type(e).__name__, "modules": []}


# --- the build ---------------------------------------------------------------------------------------------------------------

ADDED_LIST = "hookshot_added_modules.json"   # (in the work copy of the exefs: the lift key hashes it with the modules)


def add_to_exefs(exefs, mods, say=print):
    """The added modules of the enabled mods (find_mods' rows, in their order) checked and copied into the work exefs as
    added.<slot>, slots made unique (a second module asking for a taken slot gets the first free one: nothing inside these
    modules reads its own file name), with hookshot_added_modules.json listing them in load order. Raises Unsupported with the
    mod's name. Nothing is written when no enabled mod has a module, so a build without one is the plain game's"""
    plan = []
    bid, segs, text_end, taken = main_layout(exefs)
    used = set(taken)
    slot_owner = {}
    for mod in mods:
        if not mod["on"]:
            continue
        files = module_files(mod["path"])
        if not files:
            continue
        v = verdict(mod["path"], exefs)
        if not v["supported"]:
            raise Unsupported("%s: %s" % (mod["name"], v["reason"]))
        slots = set()
        for _, _, recs in ips_records(mod["path"]):
            slots |= bridge_slots(recs, text_end)
        for s in sorted(slots):
            if s in slot_owner:
                raise Unsupported("%s and %s both use the game's memory at main+0x%x for their modules: only one of the two can be on" %
                                  (slot_owner[s], mod["name"], s))
            slot_owner[s] = mod["name"]
        for slot, path in files:
            want = slot
            if want in used:
                free = [s for s in SLOTS if s not in used]
                if not free:
                    raise Unsupported("%s: no free module slot is left (subsdk1 to subsdk9)" % mod["name"])
                say("code mods: %s: its %s takes the free slot %s (%s is taken)" % (mod["name"], slot, free[0], slot))
                want = free[0]
            used.add(want)
            with open(path, "rb") as f:
                raw = f.read()
            s = scan(raw)
            plan.append({"slot": want, "asked": slot, "mod": mod["name"], "raw": raw, "file": "added." + want,
                         "base_targets": sorted(s["base_targets"]), "own_targets": sorted(s["own_targets"])})
    if not plan:
        return []
    plan.sort(key=lambda p: SLOTS.index(p["slot"]))   # (the console's module order: subsdk1 .. subsdk9, each after the game's)
    rows = []
    for p in plan:
        with open(os.path.join(exefs, p["file"]), "wb") as f:
            f.write(p["raw"])
        rows.append({k: p[k] for k in ("slot", "asked", "mod", "file", "base_targets", "own_targets")})
        say("code mods: %s: added module %s (%d calls into the game at fixed places)" % (p["mod"], p["slot"], len(p["base_targets"])))
    with open(os.path.join(exefs, ADDED_LIST), "w", encoding="utf-8") as f:
        json.dump(rows, f, indent=0)
    return rows


def read_added(exefs):
    """the rows add_to_exefs wrote, or [] (no added module: the plain game's image)"""
    p = os.path.join(exefs, ADDED_LIST) if exefs else ""
    if not p or not os.path.isfile(p):
        return []
    with open(p, encoding="utf-8") as f:
        return json.load(f)


ADDED_ENTRIES = "added_entries.json"   # (in the lift's image folder: what make_game.py reads for the engine's list)


def _module(img, name):
    return next(m for m in img.modules if m.name == name)


def keep_game_refs(img, refs):
    """the ADR / ADRP+ADD entries outside the added modules (inside them only the pointers the reading proved are entries)"""
    spans = [(m.base, m.base + m.code_range()[1]) for m in img.modules if m.name in {r["slot"] for r in img.added}]
    return {e for e in refs if not any(lo <= e < hi for lo, hi in spans)}


def keep_context(lifter, img):
    """Every function of the added modules keeps its registers in the context (lifter.no_local: no registers as C locals).
    A module of this family is often written by hand and keeps values in caller-saved registers across calls to its own helpers
    (a pointer in x13 across a call that only advances x15): the locals assume the procedure call standard and leave such a
    register's value out of the context at the call, so it came back stale (HUD and Rupee Counter: a read of address 0x3bea)"""
    spans = [(m.base, m.base + m.code_range()[1]) for m in img.modules if m.name in {r["slot"] for r in img.added}]
    fs = {e for e in lifter.funcs if any(lo <= e < hi for lo, hi in spans)}
    lifter.no_local |= fs
    return "added modules: %d functions keep their registers in the context" % len(fs)


def lift_entries(img, img_dir):
    """Adds the entries of the added modules (their own pointers) and the game's addresses they branch to (main's base + the
    constants the reading found) to img.entries; writes img_dir/added_entries.json: {mid: [the game's addresses that were no
    entry: a function of the game entered in its middle], entry: [...], own: [...], modules: [{slot, mod, base, end}]}.
    Returns the line the lift prints"""
    main = _module(img, "main")
    before = set(img.entries)
    out = {"mid": [], "entry": [], "own": [], "modules": []}
    for row in img.added:
        m = _module(img, row["slot"])
        out["modules"].append({"slot": row["slot"], "mod": row["mod"], "base": m.base, "end": m.base + len(m.image)})
        for off in row["own_targets"]:
            out["own"].append(m.base + off)
        for off in row["base_targets"]:
            a = main.base + off
            if not img.in_code(a):
                raise SystemExit("added module %s (mods/%s): main+0x%x is not code of the game" % (row["slot"], row["mod"], off))
            (out["entry"] if a in before else out["mid"]).append(a)
            if a not in before:
                out.setdefault("mid_mod", {})["%x" % a] = row["mod"]
    img.entries |= set(out["own"]) | set(out["mid"])
    for k in ("mid", "entry", "own"):
        out[k] = sorted(set(out[k]))
    with open(os.path.join(img_dir, ADDED_ENTRIES), "w", encoding="utf-8") as f:
        json.dump(out, f, indent=0)
    return "added modules: %s; %d entries of their own, %d of the game's functions they call, %d places inside a game function they jump to (%s)" % (
        ", ".join("%s@%#x (mods/%s)" % (r["slot"], r["base"], r["mod"]) for r in out["modules"]), len(out["own"]),
        len(out["entry"]), len(out["mid"]), ", ".join("%#x" % a for a in out["mid"]) or "none")


def our_replacements():
    """{guest address: what} of every function HeyListen answers, gates or hooks by its address: the entry gates, step, movie and
    lift hooks host/ declares (nx2/hl_gates.py), the native replacements' functions (nx2/native_replace.py)"""
    import re
    import hl_gates
    import native_replace
    out = {}
    for what, table in (("entry gate", hl_gates.wanted()), ("step hook", hl_gates.wanted_steps()),
                        ("movie hook", hl_gates.wanted_movies()), ("lift hook", hl_gates.wanted_lifts())):
        for a in table:
            out.setdefault(int(a, 16), what)
    for r in native_replace.REPLACEMENTS:
        m = re.search(r"f_([0-9a-f]{8})\(", r["head"])
        if m:
            out.setdefault(int(m.group(1), 16), "native replacement %s" % r["name"])
    return out


def replacement_report(patched, added_entries):
    """the build log's lines on hard point D: which of our replacements a mod's patch or module meets. patched: {function as 8 hex
    digits: mod} (exefs_mods.patched_functions); a gate or hook there is left out (the lifted, patched code runs), a native
    answer is left to the lifted code at run time (host/hl_patched.c). The functions the modules call at their entries need
    nothing: a native body there is what they call, as the game would"""
    ours = our_replacements()
    lines = []
    for key, mod in sorted(patched.items()):
        what = ours.get(int(key, 16))
        if what:
            lines.append("code mods: %s touches f_%s, which has our %s: left out of this build, the patched game code runs" % (mod, key, what))
    for a in (added_entries or {}).get("entry", []):
        if a in ours:
            lines.append("code mods: an added module calls f_%08x, which has our %s: the module gets that (same behaviour)" % (a, ours[a]))
    if not lines:
        lines.append("code mods: none of our native answers, gates, hooks or native replacements is in a function the mods patch")
    return lines


def add_mid_ranges(code_ranges, img_dir):
    """The places inside a game function an added module jumps to, added to code_ranges ({module: [(lo, hi, mod)]}, what
    exefs_mods.patched_functions reads) as 4-byte ranges of main: such a function is cut in two there, so it counts as patched (no
    gate, no native answer: the lifted code runs). Returns the lift's added_entries.json, or None"""
    added = read_entries(img_dir)
    if code_ranges is None or not added or not added["mid"]:
        return added
    with open(os.path.join(img_dir, "image.json"), encoding="utf-8") as f:
        main_base = next(m["base"] for m in json.load(f)["modules"] if m["name"] == "main")
    for a in added["mid"]:
        code_ranges.setdefault("main", []).append((a - main_base, a - main_base + 4, added.get("mid_mod", {}).get("%x" % a, "?")))
    return added


def read_entries(img_dir):
    p = os.path.join(img_dir, ADDED_ENTRIES)
    if not os.path.isfile(p):
        return None
    with open(p, encoding="utf-8") as f:
        return json.load(f)


def _c_string(text):
    """a C string literal of text (UTF-8; anything but plain printable ASCII as octal escapes)"""
    return '"' + "".join(chr(b) if 32 <= b < 127 and b not in (34, 92, 63) else "\\%03o" % b for b in text.encode("utf-8")) + '"'


def image_c_lines(meta, img_dir):
    """hos_image.c's lines for the OS layer (host/hos_svc.c's QueryMemory, host/hos_thread.c's trap): with added modules, every
    module's segments as the console maps them (.text to its page end R-X, .rodata R, .data with .bss RW) and the added modules'
    spans and mod names; without, the counts 0 (QueryMemory then answers as it always did)"""
    added = read_entries(img_dir) or {"modules": []}
    segs = []
    if added["modules"]:
        mods = meta["modules"]
        for i, m in enumerate(mods):
            end = mods[i + 1]["base"] if i + 1 < len(mods) else meta["end"]
            s = m["segments"]
            text_end = (s[0]["addr"] + s[0]["size"] + PAGE - 1) & ~(PAGE - 1)
            segs += [(m["base"], text_end, 5), (s[1]["addr"], s[2]["addr"], 1), (s[2]["addr"], end, 3)]
    lines = ["const int hos_segment_count = %d;" % len(segs),
             "const uint64_t hos_segments[][3] = {%s};" % (", ".join("{%#xULL, %#xULL, %d}" % s for s in segs) or "{0, 0, 0}"),
             "const int hos_added_count = %d;" % len(added["modules"]),
             "const uint64_t hos_added_span[][2] = {%s};" % (", ".join("{%#xULL, %#xULL}" % (r["base"], r["end"]) for r in added["modules"]) or "{0, 0}"),
             "const char *const hos_added_mod[] = {%s};" % (", ".join(_c_string("%s (%s)" % (r["mod"], r["slot"])) for r in added["modules"]) or "0")]
    return lines


def main(argv):
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError):
            pass
    if len(argv) >= 2 and argv[0] == "check":
        exefs = argv[argv.index("--exefs") + 1] if "--exefs" in argv[2:] else None
        print(json.dumps(verdict(argv[1], exefs)))
        return 0
    if len(argv) == 2 and argv[0] == "scan":
        try:
            with open(argv[1], "rb") as f:
                s = scan(f.read())
        except Unsupported as e:
            print(json.dumps({"error": str(e)}))
            return 1
        s["svcs"] = {"0x%x" % k: v for k, v in s["svcs"].items()}
        for k in ("base_targets", "own_targets"):
            s[k] = ["0x%x" % v for v in sorted(s[k])]
        s["base_slots"] = ["0x%x" % v for v in s["base_slots"]]
        s["unproved"] = ["0x%x %s" % u for u in s["unproved"]]
        s["sysregs"] = sorted(set(s["sysregs"]))
        print(json.dumps(s))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    sys.exit(main(sys.argv[1:]))
