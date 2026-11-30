# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""Game-free: the added code modules of exeFS mods (nx2/subsdk_mods.py) on modules this test assembles from words written here:
the check's verdicts (the supported family, and each refusal: no NSO0, a cut or lying header, a bad compressed segment, no MOD0,
no start code, symbol imports, DT_NEEDED, a system call that maps or protects memory, an unknown one, instruction cache
maintenance, a system register write, an indirect branch whose target the reading cannot prove, a direct branch out of the
module, a base used without QueryMemory, a slot of the game's own, a patch outside main), that the check survives hostile files
(mutated modules: a verdict every time, never an exception), the placement (the game's modules where they were, the added one
after the last, the image byte-identical without one), the text page tail (patchable, refused past it), the slot rename and the
shared-slot refusal, the build log's report on our replacements (hard point D), and the one JSON line of `check`.

python -I -B tests/test_subsdk_mods.py
"""
import contextlib
import io
import json
import os
import random
import struct
import sys
import tempfile
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "nx2"))
import exefs_mods as em  # noqa: E402
import subsdk_mods as sm  # noqa: E402


def check(what, ok):
    if not ok:
        raise SystemExit("FAIL: " + what)


# --- an assembler for the few instructions the module needs -----------------------------------------------------------------

def movz(rd, imm, hw=0):
    return 0xD2800000 | hw << 21 | (imm & 0xFFFF) << 5 | rd


def movk(rd, imm, hw):
    return 0xF2800000 | hw << 21 | (imm & 0xFFFF) << 5 | rd


def adr(rd, pc, target):
    d = target - pc
    return 0x10000000 | (d & 3) << 29 | ((d >> 2) & 0x7FFFF) << 5 | rd


def adrp(rd, pc, target):
    d = (target >> 12) - (pc >> 12)
    return 0x90000000 | (d & 3) << 29 | ((d >> 2) & 0x7FFFF) << 5 | rd


def ldr(rt, rn, off):
    return 0xF9400000 | (off // 8) << 10 | rn << 5 | rt


def str_(rt, rn, off):
    return 0xF9000000 | (off // 8) << 10 | rn << 5 | rt


def stlr(rt, rn):
    return 0xC89FFC00 | rn << 5 | rt


def add(rd, rn, rm):
    return 0x8B000000 | rm << 16 | rn << 5 | rd


def blr(rn):
    return 0xD63F0000 | rn << 5


def br(rn):
    return 0xD61F0000 | rn << 5


def b(pc, target):
    return 0x14000000 | ((target - pc) >> 2) & 0x3FFFFFF


def bl(pc, target):
    return 0x94000000 | ((target - pc) >> 2) & 0x3FFFFFF


def svc(n):
    return 0xD4000001 | n << 5


RET = 0xD65F03C0
DATA = 0x2000          # the module's .data (a page after .rodata at 0x1000)
BASE_SLOT = DATA + 0x100
FN = 0x80              # the function the module hands to the game


def family_text(change=None):
    """a module of the family: its start code finds a base with QueryMemory, keeps it, stores a pointer to FN in a slot of the
    game's (base + 0x4000); FN calls the game at base + 0x234 and returns. change: {word index: word} to break it"""
    w = [RET, 0x1000] + [0] * 6
    pc = 0x20
    init = [
        movz(2, 0), movz(9, 0x60), add(0, 31, 31), svc(6),           # (QueryMemory; the walk itself is not what is read)
        ldr(8, 31, 0x10),                                             # x8 = the base found
        adrp(10, 0, DATA), str_(8, 10, 0x100),                        # kept in the module's slot
        movz(10, 0x4000), add(10, 8, 10),                             # the game's slot
        adr(11, 0, FN), stlr(11, 10),                                 # FN stored there
        svc(0x27), RET]
    w += init
    # (fix the PC-relative words now that their addresses are known)
    w[8 + 5] = adrp(10, pc + 4 * 5, DATA)
    w[8 + 9] = adr(11, pc + 4 * 9, FN)
    while len(w) < FN // 4:
        w.append(0)
    fn = [adrp(16, FN, DATA), ldr(16, 16, 0x100), movz(17, 0x0234), movk(17, 0, 1), add(16, 16, 17), blr(16), RET]
    fn[0] = adrp(16, FN, DATA)
    w += fn
    for k, word in (change or {}).items():
        if k >= len(w):
            w += [0] * (k + 1 - len(w))
        w[k] = word
    return w


def nso(words, imports=(), needed=False, packed=False, bss=0x200, mod0=True, init=0x20):
    """an NSO0 file: .text from words at 0, .rodata at 0x1000 (MOD0, symbols, strings), .data at 0x2000 (dynamic section)"""
    text = struct.pack("<%dI" % len(words), *words)
    ro = bytearray(0x200)
    if mod0:
        ro[0:4] = b"MOD0"
        # MOD0 at 0x1000: dynamic at 0x2000 (+0x1000 from MOD0), bss after .data, eh empty, the module object at the bss
        struct.pack_into("<6i", ro, 4, 0x1000, 0x1200, 0x1200 + bss, 0, 0, 0x1200)
    strtab = b"\0" + b"".join(n.encode() + b"\0" for n in imports)
    syms = bytes(24)
    off = 1
    for n in imports:
        syms += struct.pack("<IBBHQQ", off, 0x12, 0, 0, 0, 0)
        off += len(n) + 1
    ro[0x40:0x40 + len(syms)] = syms
    st = 0x40 + len(syms)
    ro[st:st + len(strtab)] = strtab
    dyn = []
    if init is not None:
        dyn += [(12, init)]
    dyn += [(6, 0x1040), (5, 0x1000 + st), (10, len(strtab)), (11, 24)]
    if needed:
        dyn += [(1, 1)]
    data = b"".join(struct.pack("<qQ", t, v) for t, v in dyn) + bytes(16)
    data += bytes(0x200 - len(data))
    segs = [bytes(text), bytes(ro), bytes(data)]
    stored = []
    for s in segs:
        if packed:
            stored.append(lz4_literals(s))
        else:
            stored.append(s)
    hdr = bytearray(0x100)
    hdr[0:4] = b"NSO0"
    struct.pack_into("<I", hdr, 0xC, 7 if packed else 0)
    foff = 0x100
    for i, (moff, s, st_) in enumerate(zip((0, 0x1000, 0x2000), segs, stored)):
        struct.pack_into("<III", hdr, 0x10 + 0x10 * i, foff, moff, len(s))
        struct.pack_into("<I", hdr, 0x60 + 4 * i, len(st_))
        foff += len(st_)
    struct.pack_into("<I", hdr, 0x3C, bss)
    hdr[0x40:0x54] = bytes(range(0x40, 0x54))
    return bytes(hdr) + b"".join(stored)


GAME_BID = bytes(range(1, 21)) + bytes(12)


def lz4_literals(data):
    """A valid LZ4 block made of literals only (no module is needed to make one): the token's high nibble is the literal count, 15 meaning more
    length bytes follow (255 each, then a last byte), then the literals; the block ends after them"""
    n = len(data)
    out = bytearray()
    if n < 15:
        out.append(n << 4)
    else:
        out.append(0xF0)
        rest = n - 15
        while rest >= 255:
            out.append(255)
            rest -= 255
        out.append(rest)
    return bytes(out) + data


def game_module(bid=GAME_BID, text_words=0x3C0):
    """a game module for the placement: plain code words, a MOD0, an empty dynamic section; .text 0xF00 bytes (a page tail)"""
    raw = bytearray(nso([RET, 0x1000] + [0xD503201F] * (text_words - 2), init=None))
    raw[0x40:0x60] = bid
    return bytes(raw)


def world(d, mods):
    """exefs (main, sdk) and a mods folder: mods = {"name/exefs/file": bytes}"""
    exefs = Path(d) / "exefs"
    exefs.mkdir()
    (exefs / "main").write_bytes(game_module())
    (exefs / "sdk").write_bytes(game_module(bytes([9]) * 20 + bytes(12)))
    root = Path(d) / "mods"
    for rel, data in mods.items():
        p = root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
    return exefs, root


def ips(records):
    out = b"PATCH"
    for off, data in records:
        out += (off + 0x100).to_bytes(3, "big") + struct.pack(">H", len(data)) + data
    return out + b"EOF"


def bridge(at, slot):
    """the bridge words of the family at main offset at: adrp + add to the slot, ldar, cbz, br, b back"""
    words = [adrp(16, at, slot), 0x91000000 | (slot & 0xFFF) << 10 | 16 << 5 | 16, 0xC8DFFE10, 0xB4000050, br(16), RET]
    return struct.pack("<6I", *words)


IPS_NAME = GAME_BID[:20].hex() + ".ips"


def verdict_of(words=None, raw=None, **kw):
    with tempfile.TemporaryDirectory(prefix="hookshot-subsdk-") as d:
        p = Path(d) / "m" / "exefs"
        p.mkdir(parents=True)
        (p / "subsdk7").write_bytes(raw if raw is not None else nso(words if words is not None else family_text(), **kw))
        return sm.verdict(str(p.parent))


def refused(what, v, *words):
    check("%s is refused (%s)" % (what, v), not v["supported"] and v["reason"].startswith("not supported: "))
    check("%s: the reason names %r (%s)" % (what, words, v["reason"]), all(w in v["reason"] for w in words))


def main():
    # the literal-only LZ4 block this test makes is read back by the module's own decoder, at every length boundary of the token
    for n in (0, 1, 14, 15, 16, 269, 270, 271, 525, 100000):
        data = bytes((i * 7) & 255 for i in range(n))
        check("a literal-only LZ4 block of %d bytes is decoded by nx2/subsdk_mods.py" % n, sm.lz4_block(lz4_literals(data), n) == data)

    # the supported family, plain and compressed
    s = sm.scan(nso(family_text()))
    check("the reading: the call into the game at base + 0x234 (%s)" % s, s["base_targets"] == {0x234})
    check("the reading: FN is its own pointer (%s)" % s["own_targets"], s["own_targets"] == {FN})
    check("the reading: every indirect branch proved", not s["unproved"] and not s["refusals"] and s["indirect"] == 1)
    check("the supported family", verdict_of()["supported"])
    check("the supported family, compressed", verdict_of(packed=True)["supported"])

    # each refusal
    t = family_text()
    refused("a file that is not a module", verdict_of(raw=b"hello world" * 40), "NSO0")
    refused("a header whose segment lies past the file", verdict_of(raw=nso(t)[:0x180]), "outside the file")
    bad = bytearray(nso(t, packed=True))
    bad[0x100:0x110] = b"\xff" * 16
    refused("a compressed segment that lies", verdict_of(raw=bytes(bad)), "compressed segment")
    refused("no MOD0", verdict_of(raw=nso(t, mod0=False)), "MOD0")
    refused("no start code", verdict_of(raw=nso(t, init=None)), "start code")
    refused("symbol imports (a core module)", verdict_of(raw=nso(t, imports=("core_draw", "core_log"))), "another module", "core_draw")
    refused("DT_NEEDED", verdict_of(raw=nso(t, needed=True)), "DT_NEEDED")
    refused("a system call that changes memory permissions", verdict_of(family_text({8 + 11: svc(0x73)})), "code permissions")
    refused("a system call that maps code", verdict_of(family_text({8 + 11: svc(0x77)})), "maps code")
    refused("an unknown system call", verdict_of(family_text({8 + 11: svc(0x55)})), "0x55")
    refused("instruction cache maintenance", verdict_of(family_text({8 + 11: 0xD50B7520})), "rewrites code")
    refused("a data cache clean to unification", verdict_of(family_text({8 + 11: 0xD50B7B20})), "writes code")
    refused("a system register write", verdict_of(family_text({8 + 11: 0xD51BD040})), "system register")
    refused("an indirect call it cannot prove", verdict_of(family_text({FN // 4: blr(0)})), "cannot prove")
    refused("an indirect jump it cannot prove", verdict_of(family_text({FN // 4 + 5: br(3)})), "cannot prove")
    refused("a direct branch out of the module", verdict_of(family_text({FN // 4 + 6: b(FN + 24, -0x10000)})), "out of its own code")
    refused("a base used without QueryMemory", verdict_of(family_text({8 + 3: 0xD503201F})), "never asks")
    with tempfile.TemporaryDirectory(prefix="hookshot-subsdk-") as d:
        (Path(d) / "exefs").mkdir()
        (Path(d) / "exefs" / "p.pchtxt").write_text("@nsobid-01\n")
        v = sm.verdict(d)
        check("a plain patch: nothing to check (%s)" % v, v["supported"] and v["reason"].startswith("nothing to check"))
    v = verdict_of(raw=nso(t), imports=())
    check("the verdict's rows", v["supported"] and v["modules"][0]["slot"] == "subsdk7")

    # hostile files: a verdict every time, never an exception
    rng = random.Random(1129)
    good = nso(t, packed=True)
    for i in range(300):
        m = bytearray(good)
        for _ in range(rng.randint(1, 12)):
            m[rng.randrange(len(m))] = rng.randrange(256)
        if i % 7 == 0:
            m = m[:rng.randrange(len(m))]
        v = verdict_of(raw=bytes(m))
        check("a mutated module gets a verdict (%d)" % i, isinstance(v, dict) and "supported" in v and v["reason"])

    # the check command: one JSON line
    with tempfile.TemporaryDirectory(prefix="hookshot-subsdk-") as d:
        exefs, root = world(d, {"m/exefs/subsdk7": nso(t), "m/exefs/" + IPS_NAME: ips([(0xF00, bridge(0xF00, 0x2100))])})
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            sm.main(["check", str(root / "m"), "--exefs", str(exefs)])
        lines = out.getvalue().splitlines()
        check("check prints one JSON line (%s)" % lines, len(lines) == 1 and json.loads(lines[0])["supported"])
        (root / "m" / "exefs" / IPS_NAME).write_bytes(ips([(0x1300, b"\x01")]))
        refused("a patch outside main", sm.verdict(str(root / "m"), str(exefs)), "outside")
        (root / "m" / "exefs" / IPS_NAME).write_bytes(ips([(0xF00, bridge(0xF00, 0x2100))]))
        (root / "m" / "exefs" / "subsdk0").write_bytes(nso(t))
        refused("a module in the game's own slot", sm.verdict(str(root / "m"), str(exefs)), "replaces one of the game's own modules")

    # the build: placement, the page tail, the image without a module
    try:
        import kit  # noqa: F401
        import image
    except ImportError as e:   # (the translator's own module reader needs the lz4 module: this PC may lack it; CI has it)
        image = None
        print("note: %s: the image part of this test is skipped" % e)
    if image is not None:
        with tempfile.TemporaryDirectory(prefix="hookshot-subsdk-") as d:
            exefs, root = world(d, {"m/exefs/subsdk7": nso(t), "m/exefs/" + IPS_NAME: ips([(0xF00, bridge(0xF00, 0x2100))])})
            plain = image.EdenImage(str(exefs))
            plain_mem, plain_mods = bytes(plain.mem), [(m.name, m.base, len(m.image)) for m in plain.modules]
            ranges = {}
            em.apply_mods(str(exefs), str(root), say=lambda x: None, ranges=ranges)
            check("the page tail is patched and counted (%s)" % ranges, ranges.get("main") and ranges["main"][0][0] == 0xF00)
            check("the module is in the work exefs", (exefs / "added.subsdk7").is_file() and sm.read_added(str(exefs))[0]["slot"] == "subsdk7")
            mod = image.EdenImage(str(exefs))
            names = [(m.name, m.base, len(m.image)) for m in mod.modules]
            check("the game's modules where they were (%s / %s)" % (plain_mods, names), names[:len(plain_mods)] == plain_mods)
            check("the added module after the last", names[-1][0] == "subsdk7" and names[-1][1] == plain.end)
            main_base = plain_mods[0][1]
            lo = main_base - 0x80000000
            changed = [i for i in range(0, len(plain_mem), 4) if plain_mem[i:i + 4] != bytes(mod.mem[i:i + 4])]
            check("only the patched words of the game differ (%s)" % changed[:8],
                  all(lo + 0xF00 <= i < lo + 0xF18 for i in changed) and len(changed) == 6)
            check("main's text reaches the bridge", mod.in_code(main_base + 0xF14) and not plain.in_code(main_base + 0xF14))
    with tempfile.TemporaryDirectory(prefix="hookshot-subsdk-") as d:
        exefs, root = world(d, {"m/exefs/" + IPS_NAME: ips([(0xFFE, b"\x01\x02\x03\x04")])})
        try:
            em.apply_mods(str(exefs), str(root), say=lambda x: None)
            check("a write past the text page is refused", False)
        except em.PatchError as e:
            check("a write past the text page: %s" % e, "writes outside" in str(e))
    if image is not None:
        with tempfile.TemporaryDirectory(prefix="hookshot-subsdk-") as d:
            exefs, root = world(d, {})
            before = image.EdenImage(str(exefs))
            em.apply_mods(str(exefs), str(root), say=lambda x: None)
            after = image.EdenImage(str(exefs))
            check("no mod: the image is byte-identical and nothing is added", bytes(before.mem) == bytes(after.mem) and
                  not after.added and sorted(os.listdir(exefs)) == ["main", "sdk"])

    # two mods with modules: the slot rename, and two that share the game's slot
    with tempfile.TemporaryDirectory(prefix="hookshot-subsdk-") as d:
        exefs, root = world(d, {"a/exefs/subsdk7": nso(t), "a/exefs/" + IPS_NAME: ips([(0xF00, bridge(0xF00, 0x2100))]),
                                "b/exefs/subsdk7": nso(t), "b/exefs/" + IPS_NAME: ips([(0xF20, bridge(0xF20, 0x2108))])})
        said = []
        em.apply_mods(str(exefs), str(root), say=said.append)
        rows = sm.read_added(str(exefs))
        check("the second subsdk7 takes a free slot (%s)" % rows, [(r["mod"], r["slot"]) for r in rows] == [("b", "subsdk1"), ("a", "subsdk7")])
        check("the rename is said", any("takes the free slot subsdk1" in x for x in said))
    with tempfile.TemporaryDirectory(prefix="hookshot-subsdk-") as d:
        exefs, root = world(d, {"a/exefs/subsdk7": nso(t), "a/exefs/" + IPS_NAME: ips([(0xF00, bridge(0xF00, 0x2100))]),
                                "b/exefs/subsdk9": nso(t), "b/exefs/" + IPS_NAME: ips([(0xF20, bridge(0xF20, 0x2100))])})
        main_before = (exefs / "main").read_bytes()
        try:
            em.apply_mods(str(exefs), str(root), say=lambda x: None)
            check("two mods on one slot of the game are refused", False)
        except em.PatchError as e:
            check("two mods on one slot: %s" % e, "a and b" in str(e) and "main+0x2100" in str(e))
        check("refused: nothing changed", (exefs / "main").read_bytes() == main_before and not (exefs / "added.subsdk7").exists())
    with tempfile.TemporaryDirectory(prefix="hookshot-subsdk-") as d:
        exefs, root = world(d, {"a/exefs/subsdk7": nso(family_text({FN // 4: blr(0)})), "a/exefs/" + IPS_NAME: ips([(0x200, b"\x01")])})
        try:
            em.apply_mods(str(exefs), str(root), say=lambda x: None)
            check("an unsupported module refuses its mod", False)
        except em.PatchError as e:
            check("an unsupported module: %s" % e, str(e).startswith("a: not supported") and "Turn the mod off" in str(e))

    # the added modules' functions keep their registers in the context (hand-written code keeps values in caller-saved registers)
    class M:
        def __init__(self, name, base):
            self.name, self.base = name, base

        def code_range(self):
            return 0, 0x1000
    img = mock.Mock(modules=[M("main", 0x80000000), M("subsdk7", 0x90000000)], added=[{"slot": "subsdk7"}])
    lifter = mock.Mock(funcs={0x80000010: 1, 0x90000020: 1, 0x90000400: 1}, no_local=set())
    sm.keep_context(lifter, img)
    check("only the added module's functions keep the context (%s)" % lifter.no_local, lifter.no_local == {0x90000020, 0x90000400})

    # hard point D: the build log names our replacements a patch meets
    with mock.patch.object(sm, "our_replacements", lambda: {0x80001000: "entry gate", 0x80002000: "native replacement x"}):
        lines = sm.replacement_report({"80001000": "a"}, {"entry": [0x80002000], "mid": [], "own": [], "modules": []})
        check("D: a gated function a mod patches is said (%s)" % lines, any("f_80001000" in x and "entry gate" in x and "left out" in x for x in lines))
        check("D: a native body a module calls is said", any("f_80002000" in x and "the module gets that" in x for x in lines))
        check("D: nothing met is said", "none of our" in sm.replacement_report({"80003000": "a"}, {})[0])

    # the OS layer's lines: counts 0 without a module
    with tempfile.TemporaryDirectory(prefix="hookshot-subsdk-") as d:
        lines = sm.image_c_lines({"modules": [], "end": 0}, d)
        check("hos_image.c without added modules: counts 0 (%s)" % lines, "const int hos_segment_count = 0;" in lines and
              "const int hos_added_count = 0;" in lines)
    print("ok: added modules (subsdk) checked, placed, renamed and refused as they should")


if __name__ == "__main__":
    main()
