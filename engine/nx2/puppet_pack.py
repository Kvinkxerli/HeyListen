# Copyright (C) 2026 Sacrappy
"""The co-op puppet's actor pack, made on the player's PC from the game's own files (a romfs folder: the one the installed game
reads; read only). Nothing of the game is in the repository: this script reads what the game has, writes a mod folder
(<out>/romfs/...: the pack, two table rows, the size table) and nothing else.

    python -I nx2/puppet_pack.py --romfs <game romfs folder> --out <mod folder> [--inspect]

The formats here are the engine's public ones (SARC archives, BYML version 7 documents, the RESTBL size table, zstd with the
game's own dictionaries), read and written by the small codecs below. The idea (a small actor of its own that uses the player's
model, animation and equipment components by path, and keeps out everything that makes a Link "the player") is the one the
co-op mods use; this is our own code, shorter on purpose: no sound, perception, colour or look parts."""
import argparse
import json
import os
import struct
import sys
import zlib

# ------------------------------------------------------------------ zstd with the game's dictionaries


def _zstd():
    import zstandard
    return zstandard


def sarc_read(b):
    """{name: bytes} of a SARC archive (little endian)"""
    if b[:4] != b"SARC":
        raise ValueError("not a SARC")
    hl, = struct.unpack_from("<H", b, 4)
    data_off, = struct.unpack_from("<I", b, 12)
    if b[hl:hl + 4] != b"SFAT":
        raise ValueError("no SFAT")
    n, = struct.unpack_from("<H", b, hl + 6)
    names = hl + 12 + 16 * n + 8
    out = {}
    for i in range(n):
        _h, attr, start, end = struct.unpack_from("<IIII", b, hl + 12 + 16 * i)
        o = names + (attr & 0xFFFFFF) * 4
        out[b[o:b.index(b"\0", o)].decode("utf-8")] = bytes(b[data_off + start:data_off + end])
    return out


def sarc_hash(name, mult=0x65):
    h = 0
    for c in name.encode("utf-8"):
        h = (h * mult + (c if c < 0x80 else c - 0x100)) & 0xFFFFFFFF
    return h


def sarc_write(members, align=8):
    """a SARC of {name: bytes}: nodes by name hash, each file's data aligned"""
    names = sorted(members, key=sarc_hash)
    name_blob, nodes, data = bytearray(), [], bytearray()
    for nm in names:
        nodes.append((sarc_hash(nm), 0x01000000 | (len(name_blob) // 4)))
        name_blob += nm.encode("utf-8") + b"\0"
        name_blob += b"\0" * (-len(name_blob) % 4)
    sfat_len = 12 + 16 * len(names)
    sfnt_len = 8 + len(name_blob)
    data_off = 0x14 + sfat_len + sfnt_len
    data_off += -data_off % 0x1000 if False else (-data_off % align)
    spans = []
    for nm in names:
        data += b"\0" * (-(data_off + len(data)) % align)
        s = len(data)
        data += members[nm]
        spans.append((s, len(data)))
    out = bytearray(struct.pack("<4sHHIIHH", b"SARC", 0x14, 0xFEFF, data_off + len(data), data_off, 0x100, 0))
    out += struct.pack("<4sHHI", b"SFAT", 12, len(names), 0x65)
    for (h, attr), (s, e) in zip(nodes, spans):
        out += struct.pack("<IIII", h, attr, s, e)
    out += struct.pack("<4sHH", b"SFNT", 8, 0) + name_blob
    out += b"\0" * (data_off - len(out))
    return bytes(out + data)


class Zs:
    """the game's zstd files: each frame names its dictionary, and Pack/ZsDic.pack.zs holds them"""

    def __init__(self, romfs):
        z = _zstd()
        self.romfs = romfs
        with open(os.path.join(romfs, "Pack", "ZsDic.pack.zs"), "rb") as f:
            raw = z.ZstdDecompressor().decompressobj().decompress(f.read())
        self.dicts = {}
        self.by_name = {}
        for name, blob in sarc_read(raw).items():
            d = z.ZstdCompressionDict(blob)
            self.dicts[d.dict_id()] = d
            self.by_name[os.path.basename(name)] = d

    def unpack(self, blob):
        z = _zstd()
        did = z.get_frame_parameters(blob).dict_id
        d = self.dicts.get(did)
        dec = z.ZstdDecompressor(dict_data=d) if d else z.ZstdDecompressor()
        return dec.decompressobj().decompress(blob)

    def pack(self, raw, like):
        """raw compressed with the dictionary the file `like` (compressed bytes) was, level 16"""
        z = _zstd()
        d = self.dicts.get(z.get_frame_parameters(like).dict_id)
        return z.ZstdCompressor(level=16, dict_data=d).compress(raw) if d else z.ZstdCompressor(level=16).compress(raw)

    def read(self, rel):
        with open(os.path.join(self.romfs, rel), "rb") as f:
            return f.read()


# ------------------------------------------------------------------ BYML version 7 (little endian)
# Values: dict (string keys), list, str, bool, int, float, None; the other number kinds keep their type in a small wrapper.

class Num:
    def __init__(self, kind, v):
        self.kind, self.v = kind, v

    def __eq__(self, o):
        return isinstance(o, Num) and (o.kind, o.v) == (self.kind, self.v)

    def __hash__(self):
        return hash((self.kind, self.v))

    def __repr__(self):
        return "%s(%r)" % (self.kind, self.v)


def byml_loads(data):
    if data[:2] != b"YB":
        raise ValueError("not a little-endian BYML")
    _ver, koff, soff, root = struct.unpack_from("<HIII", data, 2)

    def table(off):
        if not off:
            return []
        n = int.from_bytes(data[off + 1:off + 4], "little")
        offs = struct.unpack_from("<%dI" % (n + 1), data, off + 4)
        return [data[off + offs[i]:data.index(b"\0", off + offs[i])].decode("utf-8") for i in range(n)]

    keys, strs = table(koff), table(soff)

    def val(t, raw):
        if t == 0xA0:
            return strs[raw]
        if t == 0xD0:
            return raw != 0
        if t == 0xD1:
            return struct.unpack("<i", struct.pack("<I", raw))[0]
        if t == 0xD2:
            return struct.unpack("<f", struct.pack("<I", raw))[0]
        if t == 0xD3:
            return Num("u32", raw)
        if t == 0xFF:
            return None
        if t == 0xD4:
            return Num("i64", struct.unpack_from("<q", data, raw)[0])
        if t == 0xD5:
            return Num("u64", struct.unpack_from("<Q", data, raw)[0])
        if t == 0xD6:
            return Num("f64", struct.unpack_from("<d", data, raw)[0])
        if t in (0xC0, 0xC1):
            return node(raw)
        raise ValueError("byml node type %#x" % t)

    def node(off):
        t = data[off]
        n = int.from_bytes(data[off + 1:off + 4], "little")
        if t == 0xC0:
            types = data[off + 4:off + 4 + n]
            vals = struct.unpack_from("<%dI" % n, data, off + 4 + ((n + 3) & ~3))
            return [val(types[i], vals[i]) for i in range(n)]
        if t == 0xC1:
            out = {}
            for i in range(n):
                e = off + 4 + 8 * i
                out[keys[int.from_bytes(data[e:e + 3], "little")]] = val(data[e + 3], struct.unpack_from("<I", data, e + 4)[0])
            return out
        raise ValueError("byml container %#x" % t)

    return node(root) if root else None


def byml_dumps(root, version=7):
    keys, strs = set(), set()

    def walk(v):
        if isinstance(v, dict):
            for k, x in v.items():
                keys.add(k)
                walk(x)
        elif isinstance(v, list):
            for x in v:
                walk(x)
        elif isinstance(v, str):
            strs.add(v)
    walk(root)
    keys = sorted(keys, key=lambda s: s.encode("utf-8"))
    strs = sorted(strs, key=lambda s: s.encode("utf-8"))
    kix, six = {k: i for i, k in enumerate(keys)}, {s: i for i, s in enumerate(strs)}
    buf = bytearray(16)

    def strtab(items):
        blobs = [s.encode("utf-8") + b"\0" for s in items]
        pos, offs = 4 + 4 * (len(items) + 1), []
        for b in blobs:
            offs.append(pos)
            pos += len(b)
        offs.append(pos)
        out = bytes([0xC2]) + len(items).to_bytes(3, "little") + struct.pack("<%dI" % len(offs), *offs) + b"".join(blobs)
        return out + b"\0" * (-len(out) % 4)
    koff = soff = 0
    if keys:
        koff = len(buf)
        buf += strtab(keys)
    if strs:
        soff = len(buf)
        buf += strtab(strs)

    def kind(v):
        if v is None:
            return 0xFF
        if isinstance(v, bool):
            return 0xD0
        if isinstance(v, int):
            return 0xD1
        if isinstance(v, float):
            return 0xD2
        if isinstance(v, str):
            return 0xA0
        if isinstance(v, list):
            return 0xC0
        if isinstance(v, dict):
            return 0xC1
        return {"u32": 0xD3, "i64": 0xD4, "u64": 0xD5, "f64": 0xD6}[v.kind]

    def align(n=4):
        buf.extend(b"\0" * (-len(buf) % n))

    def slot(v):
        t = kind(v)
        if t == 0xFF:
            return 0
        if t == 0xD0:
            return int(v)
        if t == 0xD1:
            return struct.unpack("<I", struct.pack("<i", v))[0]
        if t == 0xD2:
            return struct.unpack("<I", struct.pack("<f", v))[0]
        if t == 0xA0:
            return six[v]
        if t == 0xD3:
            return v.v
        if t in (0xC0, 0xC1):
            return node(v)
        align(8)
        off = len(buf)
        buf.extend(struct.pack({0xD4: "<q", 0xD5: "<Q", 0xD6: "<d"}[t], v.v))
        return off

    def node(v):
        align()
        off = len(buf)
        if isinstance(v, list):
            n = len(v)
            hdr = bytes([0xC0]) + n.to_bytes(3, "little") + bytes(kind(x) for x in v)
            buf.extend(hdr + b"\0" * (-len(hdr) % 4))
            at = len(buf)
            buf.extend(b"\0" * (4 * n))
            for i, x in enumerate(v):
                struct.pack_into("<I", buf, at + 4 * i, slot(x))
        else:
            items = sorted(v.items(), key=lambda kv: kix[kv[0]])
            buf.extend(bytes([0xC1]) + len(items).to_bytes(3, "little"))
            at = len(buf)
            buf.extend(b"\0" * (8 * len(items)))
            for i, (k, x) in enumerate(items):
                buf[at + 8 * i:at + 8 * i + 3] = kix[k].to_bytes(3, "little")
                buf[at + 8 * i + 3] = kind(x)
                struct.pack_into("<I", buf, at + 8 * i + 4, slot(x))
        return off
    root_off = node(root)
    struct.pack_into("<2sHIII", buf, 0, b"YB", version, koff, soff, root_off)
    align()
    return bytes(buf)


# ------------------------------------------------------------------ the size table (RESTBL)

class SizeTable:
    """"RESTBL", u32 version, u32 name length, u32 hashed count, u32 named count; hashed rows (crc32 of the path, size) by hash"""

    def __init__(self, raw):
        if raw[:6] != b"RESTBL":
            raise ValueError("not a RESTBL")
        self.head = raw[:14]
        hashed, named = struct.unpack_from("<II", raw, 14)
        self.rows = {}
        for i in range(hashed):
            h, s = struct.unpack_from("<II", raw, 22 + 8 * i)
            self.rows[h] = s
        self.tail = raw[22 + 8 * hashed:]
        self.named = named

    @staticmethod
    def key(path):
        return zlib.crc32(path.encode("utf-8"))

    def get(self, path):
        return self.rows.get(self.key(path))

    def set(self, path, size):
        self.rows[self.key(path)] = size

    def dumps(self):
        out = bytearray(self.head) + struct.pack("<II", len(self.rows), self.named)
        for h in sorted(self.rows):
            out += struct.pack("<II", h, self.rows[h])
        return bytes(out + self.tail)


# ------------------------------------------------------------------ the actor pack
ACTOR_SOURCE = "Player_Child"
# the components a Link needs to be SEEN and animated (names are the ActorParam's own keys); everything else (input, camera,
# the player's name, physics, life, the player's AI) stays out, so the game takes the actor for nothing but a body
KEEP = ("ASRef", "ASInfoRef", "ASOptimize", "AnimationRef", "ModelInfoRef", "ModelBindRef", "BoneBindRef", "LODRef",
        "LocalDepthShadowRef", "PhysicsRef", "EquipmentUserRef")
# (EquipmentUserRef alone crashed the create (physics body table never allocated: PhysicsRef gives it); left-out variant: --drop; was: left out on purpose: with it the game's create of this actor reads a null pointer in its equipment set-up,
#  proven by dropping it (MP3 runs q-eq); a figure with no sword or shield is what the first version shows)


def inspect(romfs, actor=ACTOR_SOURCE):
    """prints what the source actor's pack holds and its ActorParam's keys (to see the layout on this game build)"""
    zs = Zs(romfs)
    members = sarc_read(zs.unpack(zs.read("Pack/Actor/%s.pack.zs" % actor)))
    for name, data in sorted(members.items()):
        print("%8d  %s" % (len(data), name))
    for name, data in members.items():
        if name.startswith("Actor/") and name.endswith("ActorParam.bgyml"):
            doc = byml_loads(data)
            print(json.dumps(doc, indent=1, default=repr)[:6000])


def strings(v):
    if isinstance(v, str):
        yield v
    elif isinstance(v, dict):
        for x in v.values():
            yield from strings(x)
    elif isinstance(v, list):
        for x in v:
            yield from strings(x)


# shared defaults that every small actor of the game carries (files of the game's romfs, in no actor pack)
DEFAULTS = {
    "ActorLogicNodeRef": "Work/Logic/NodeDefinition/Node/ActorLogicSimpleActor.aidefn",
    "PreActorSettingRef": "?ActorSystem/PreActorSetting/ActorOnly.game__actor__PreActorSetting.bgyml",
    "SystemSetting": "?ActorSystem/ActorSystemSetting/GameActorDefault.engine__actor__ActorSystemSetting.bgyml",
    "WorldInfoRef": "?Component/WorldInfoParam/Default.game__component__WorldInfoParam.bgyml",
    "XLinkRef": "?Component/XLink/ActorBasic.engine__component__XLinkParam.bgyml",
}


def build_pack(members, name, source=ACTOR_SOURCE, drop=()):
    """({member: bytes} of the new pack, the new ActorParam's merged size) for actor `name` made from `source`"""
    child = byml_loads(members["Actor/%s.engine__actor__ActorParam.bgyml" % source])
    base = {}
    if "$parent" in child:
        pm = child["$parent"].rsplit("/", 1)[-1].replace(".gyml", ".bgyml")
        base = byml_loads(members["Actor/" + pm]).get("Components", {})
    comps = dict(base)
    comps.update(child.get("Components", {}))
    mine = {k: v for k, v in comps.items() if k in KEEP and k not in drop}
    mine.update(DEFAULTS)
    out = {"Actor/%s.engine__actor__ActorParam.bgyml" % name: None}
    want, todo = set(), []
    for v in mine.values():
        todo.append(v)
    while todo:
        ref = todo.pop().lstrip("?")
        if ref in members and ref not in want:
            want.add(ref)
            if ref.endswith(".bgyml"):
                try:
                    todo.extend(strings(byml_loads(members[ref])))
                except Exception:   # (a member that is not a BYML document stays as it is)
                    pass
    for ref in want:
        out[ref] = members[ref]
    out["Actor/%s.engine__actor__ActorParam.bgyml" % name] = byml_dumps({"Components": mine})
    return out


def row_for(row, name):
    new = {k: v for k, v in row.items() if k not in ("ActorName", "ELinkUserName", "SLinkUserName")}
    new["CalcRadius"] = 100000.0
    new["CoreUsedLevel"] = Num("u32", 0)
    new["__RowId"] = name
    return new


def insert_row(rows, row):
    rows[:] = [r for r in rows if r.get("__RowId") != row["__RowId"]]
    rows.append(row)
    rows.sort(key=lambda r: r["__RowId"].encode("utf-8"))


PUPPETS = (("Player_Child", "CoopPuppet_Child"), ("Player_Adult", "CoopPuppet_Adult"))


def build(romfs, out, name=None, drop=()):
    """writes the mod: for each age a pack, a row in the two actor tables and the size table's entries (name: only that one)"""
    zs = Zs(romfs)
    todo = [(src, n) for src, n in PUPPETS if name in (None, n)]
    files, sizes = {}, {}
    packs = []
    for source, nm in todo:
        src_zs = zs.read("Pack/Actor/%s.pack.zs" % source)
        members = sarc_read(zs.unpack(src_zs))
        child = members["Actor/%s.engine__actor__ActorParam.bgyml" % source]
        pack_raw = sarc_write(build_pack(members, nm, source, drop=drop))
        files["Pack/Actor/%s.pack.zs" % nm] = zs.pack(pack_raw, src_zs)
        packs.append((source, nm, pack_raw, child))
    for table in ("ActorInfo", "GameActorInfo"):
        rel = "RSDB/%s.Product.111.rstbl.byml.zs" % table
        raw_zs = zs.read(rel)
        rows = byml_loads(zs.unpack(raw_zs))
        for source, nm, _p, _c in packs:
            src = next(r for r in rows if r["__RowId"] == source)
            insert_row(rows, row_for(src, nm) if table == "ActorInfo" else {"__RowId": nm})
        data = byml_dumps(rows)
        files[rel] = zs.pack(data, raw_zs)
        sizes["RSDB/%s.Product.111.rstbl.byml" % table] = len(data)
    rel = "System/Resource/ResourceSizeTable.Product.111.Nin_Ounce_NVN2.rsizetable.zs"
    st_zs = zs.read(rel)
    st = SizeTable(zs.unpack(st_zs))
    base_size = st.get("Actor/Player_Base.engine__actor__ActorParam.bgyml") or 0
    for source, nm, pack_raw, child in packs:
        own = st.get("Actor/%s.engine__actor__ActorParam.bgyml" % source) or len(child)
        st.set("Pack/Actor/%s.pack" % nm, ((len(pack_raw) + 0xFFF) & ~0xFFF) + 0x1000)
        st.set("Actor/%s.engine__actor__ActorParam.bgyml" % nm, base_size + own)
    for path, size in sizes.items():
        old = st.get(path)
        if old is not None:
            st.set(path, max(old, size + 0x1000))
    files[rel] = zs.pack(st.dumps(), st_zs)
    for r, data in files.items():
        dest = os.path.join(out, "romfs", *r.split("/"))
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        with open(dest, "wb") as f:
            f.write(data)
    print("puppet_pack: %s: %d files written under %s" % (", ".join(n for _s, n in todo), len(files), out))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--romfs", required=True)
    ap.add_argument("--out")
    ap.add_argument("--inspect", action="store_true")
    ap.add_argument("--actor", default=ACTOR_SOURCE)
    ap.add_argument("--drop", default="", help="comma list of components left out of the pack (a test: which piece the game cannot take)")
    a = ap.parse_args(argv)
    if a.inspect:
        inspect(a.romfs, a.actor)
        return 0
    if not a.out:
        raise SystemExit("puppet_pack: --out <mod folder> is needed")
    build(a.romfs, a.out, drop=tuple(x for x in a.drop.split(",") if x))
    return 0


if __name__ == "__main__":
    sys.exit(main())
