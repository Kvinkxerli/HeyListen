# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""Game-free: the mod manager's core (builder/py/hookshot_builder/mods.py), on temporary folders and archives made here. The commands
(list, enable, disable, order, move, remove, install, needs-rebuild), the old rules kept (a leading - or _ is off, depth, names), the load
order and its effect on which file wins (the same rule host/mods.c applies, written out here), the conflicts (RomFS by order, code
patches by byte), the record of what the game was built with, and the safe install against every hostile archive we know: paths
(absolute, '..', drive, UNC, backslashes, NUL, device names, streams, trailing dots), links and devices, passwords, methods, case
twins, a file that is also a folder, caps on the count, one file, the total and the packing ratio, a lying size, an executable, a
subsdk, anything half written (nothing stays when an archive is refused). Nothing is executed or downloaded.

python -I -B tests/test_mod_manager.py
"""
import importlib.util
import io
import json
import os
import stat
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PKG = ROOT / "builder" / "py"
spec = importlib.util.spec_from_file_location("mods_under_test", PKG / "hookshot_builder" / "mods.py")
mods = importlib.util.module_from_spec(spec)
sys.modules["mods_under_test"] = mods
spec.loader.exec_module(mods)
sys.path.insert(0, str(ROOT / "nx2"))
import exefs_mods as em  # noqa: E402
sys.path.insert(0, str(ROOT / "tests"))
import test_mod_gamebanana as gbt  # noqa: E402  (its game_exefs helper)


def check(what, ok):
    if not ok:
        raise SystemExit("FAIL: " + what)


def refuses(what, fn, *words):
    try:
        fn()
    except mods.ModError as e:
        for w in words:
            check("%s: the message names %r (got: %s)" % (what, w, e), w.lower() in str(e).lower())
        return
    raise SystemExit("FAIL: %s was not refused" % what)


def tree(folder):
    return sorted(os.path.relpath(os.path.join(d, f), folder).replace(os.sep, "/") for d, _ds, fs in os.walk(folder) for f in fs)


def put(path, data=b"x"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())


def ips(offset, data):
    return b"PATCH" + offset.to_bytes(3, "big") + len(data).to_bytes(2, "big") + data + b"EOF"


BID = "aa" * 20


def make_zip(entries, method=zipfile.ZIP_DEFLATED):
    """entries: {name: bytes} or {name: (bytes, external_attr, flag_bits)}; a name ending in / is a folder"""
    buf = io.BytesIO()
    flagged = []
    with zipfile.ZipFile(buf, "w", method) as z:
        for name, v in entries.items():
            zi = zipfile.ZipInfo(name)
            zi.compress_type = method
            data, attr, flags = (v if isinstance(v, tuple) else (v, 0, 0))
            if attr:
                zi.external_attr = attr << 16
            z.writestr(zi, data)
            if flags:
                flagged.append(name)
    raw = bytearray(buf.getvalue())
    for name in flagged:   # (zipfile resets the flag bits on write: set them in the central directory by hand)
        i = raw.find(b"PK")
        while i >= 0:
            n = int.from_bytes(raw[i + 28:i + 30], "little")
            if bytes(raw[i + 46:i + 46 + n]) == name.encode():
                raw[i + 8] |= 1
            i = raw.find(b"PK", i + 4)
    return bytes(raw)


def zip_file(folder, name, entries, method=zipfile.ZIP_DEFLATED):
    p = os.path.join(folder, name)
    with open(p, "wb") as f:
        f.write(make_zip(entries, method))
    return p


def game_in(tmp, name="game"):
    g = os.path.join(tmp, name)
    os.makedirs(os.path.join(g, "mods"))
    return g


def names(res):
    return [m["name"] for m in res["mods"]]


NL = chr(10)


def name_ok(n):
    """host/mods.c load_order_name_ok: a listed name is only compared, never opened, and these are ignored"""
    if not n or n.startswith("/") or any(ord(c) < 32 or c in (chr(92), ":") for c in n):
        return False
    return ".." not in n.split("/")


def folded_romfs(mod_folder):
    """The lower-cased paths of the files under a mod's romfs, with '/' (host/mods.c: lower_slash)"""
    base = os.path.join(mod_folder, "romfs")
    return {os.path.relpath(os.path.join(d, f), base).replace(os.sep, "/").lower() for d, _ds, fs in os.walk(base) for f in fs}


def winner_like_the_game(root, rel):
    """host/mods.c: the mods sorted by name (case ignored), those load_order.txt names after the others in its order; the last one with the
    file wins. Off mods (-, _) are not read"""
    found = [m for m in mods.find_mods(root) if not m["off_self"] and not m["off_parent"]]
    order = sorted((m["name"] for m in found), key=str.lower)
    lo = os.path.join(root, "load_order.txt")
    named = []
    if os.path.isfile(lo):
        for line in open(lo, encoding="utf-8", errors="replace").read().splitlines()[:4096]:   # (host/mods.c: at most 4096 lines)
            if len(line) > 267:   # (a line longer than the loader's buffer is skipped whole)
                continue
            line = line.strip()
            if line and not line.startswith("#") and name_ok(line):
                for n in order:
                    if n.lower() == line.lower() and n not in named:
                        named.append(n)
                        break
    order = [n for n in order if n not in named] + named
    win = None
    for n in order:
        if rel.lower() in folded_romfs(os.path.join(root, *n.split("/"))):   # (the game's index folds the case; a Linux disk does not)
            win = n
    return win


def main():
    with tempfile.TemporaryDirectory() as tmp:
        os.environ.pop("HOS_MODS", None)
        # --- list: kinds, off by name, sizes, files, manifest, order ---------------------------------------------------------------
        g = game_in(tmp)
        m = os.path.join(g, "mods")
        put(os.path.join(m, "Alpha", "romfs", "UI", "a.zs"), b"alpha-a")
        put(os.path.join(m, "Alpha", "romfs", "Common", "shared.bin"), b"1234")
        put(os.path.join(m, "Beta", "romfs", "common", "SHARED.bin"), b"beta")
        put(os.path.join(m, "Beta", "mod.json"), json.dumps({"name": "Beta Pack", "version": "1.2", "author": "Someone", "description": "d",
                                                              "page_url": "https://example.org/beta", "licence": "CC0", "game_build": "1.0.0"}))
        put(os.path.join(m, "Gamma", "exefs", BID + ".ips"), ips(0x200, b"\x01\x02"))
        put(os.path.join(m, "Gamma", "romfs", "x.bin"), b"g")
        put(os.path.join(m, "-Off1", "romfs", "UI", "a.zs"), b"off")
        put(os.path.join(m, "_Off2", "romfs", "UI", "a.zs"), b"off")
        put(os.path.join(m, ".removed", "Old", "romfs", "z"), b"z")      # (hidden: not a mod)
        put(os.path.join(m, "contents", "0100", "Nested", "romfs", "n.bin"), b"nn")
        r = mods.cmd_list(g)
        check("list ok", r["ok"] and r["mods_folder"] == m)
        by = {x["name"]: x for x in r["mods"]}
        check("the mods found (hidden and off ones: off ones listed as off)", sorted(by) == ["Alpha", "Beta", "Gamma", "Off1", "Off2", "contents/0100/Nested"])
        check("kinds", by["Alpha"]["kind"] == "romfs" and by["Gamma"]["kind"] == "both" and by["Beta"]["kind"] == "romfs")
        check("off by - and _", not by["Off1"]["enabled"] and not by["Off2"]["enabled"] and by["Alpha"]["enabled"])
        check("size and files", by["Alpha"]["size"] == 11 and by["Alpha"]["files"] == 2)
        check("replaces", sorted(by["Alpha"]["replaces"]) == ["Common/shared.bin", "UI/a.zs"])
        check("manifest", by["Beta"]["manifest"] == {"name": "Beta Pack", "version": "1.2", "author": "Someone", "description": "d",
                                                    "page_url": "https://example.org/beta", "license": "CC0", "game_build": ["1.0.0"]})
        check("no manifest is None", by["Alpha"]["manifest"] is None)
        check("code patches named", by["Gamma"]["code_patches"] == [BID + ".ips"])
        check("order is 1.. and by name before any list", [x["name"] for x in r["mods"]] == sorted(by, key=str.lower) and
              [x["order"] for x in r["mods"]] == list(range(1, 7)))
        check("list wrote nothing", not os.path.exists(os.path.join(m, "mods.json")) and not os.path.exists(os.path.join(m, "load_order.txt")))
        # the same finding as the builder's (nx2/exefs_mods.py) and the game's rules
        theirs = {x["name"]: x["on"] for x in em.find_mods(m)}
        check("nx2/exefs_mods.py finds as many mods", len(theirs) == len(by))
        check("exefs_mods agrees on which are on", sorted(n for n, on in theirs.items() if on) == sorted(n for n in by if by[n]["enabled"]))
        # --- conflicts: only between enabled mods; the later in the order wins --------------------------------------------------------
        check("one romfs conflict, case folded as the game does", len(r["conflicts"]) == 1 and r["conflicts"][0]["mods"] == ["Alpha", "Beta"] and
              r["conflicts"][0]["winner"] == "Beta" and r["conflicts"][0]["type"] == "romfs")
        check("the rows carry it", by["Alpha"]["conflicts"] and by["Beta"]["conflicts"] and not by["Gamma"]["conflicts"])
        check("the game agrees: Beta wins", winner_like_the_game(m, "Common/shared.bin") == "Beta")
        # --- order ----------------------------------------------------------------------------------------------------------------
        res = mods.cmd_order(g, ["Beta", "Alpha"])
        check("order ok", res["ok"] and res["order"][-2:] == ["Beta", "Alpha"])
        r = mods.cmd_list(g)
        check("Alpha wins now", r["conflicts"][0]["winner"] == "Alpha" and winner_like_the_game(m, "Common/shared.bin") == "Alpha")
        check("the list's order", [x["name"] for x in r["mods"]][-2:] == ["Beta", "Alpha"])
        check("mods.json", json.load(open(os.path.join(m, "mods.json")))["order"][-2:] == ["Beta", "Alpha"])
        lo = open(os.path.join(m, "load_order.txt"), encoding="utf-8").read().splitlines()
        check("load_order.txt: the enabled ones only, the last wins", [x for x in lo if not x.startswith("#")][-2:] == ["Beta", "Alpha"] and "Off1" not in lo)
        mods.cmd_move(g, "Beta", 1)
        check("move down", winner_like_the_game(m, "Common/shared.bin") == "Beta")
        mods.cmd_move(g, "Beta", -1)
        check("move up", winner_like_the_game(m, "Common/shared.bin") == "Alpha")
        refuses("order with an unknown mod", lambda: mods.cmd_order(g, ["Nope"]), "Nope")
        refuses("a mod named twice", lambda: mods.cmd_order(g, ["Alpha", "Alpha"]), "twice")
        # a folder put by hand after the manager wrote its list comes before the listed ones
        put(os.path.join(m, "Zeta", "romfs", "Common", "shared.bin"), b"z")
        r = mods.cmd_list(g)
        check("a hand-made folder is before the listed ones (lowest priority)", r["conflicts"] and winner_like_the_game(m, "Common/shared.bin") == "Alpha"
              and mods.inspect_mods(g)[0][0]["name"] in ("Zeta", "Gamma", "contents/0100/Nested", "Off1", "Off2"))
        shutil_rm = __import__("shutil").rmtree
        shutil_rm(os.path.join(m, "Zeta"))
        # --- load_order.txt as the game reads it: absent, stale, hostile ---------------------------------------------------------------------
        gl = game_in(tmp, "gameLO")
        ml = os.path.join(gl, "mods")
        for n in ("01-first", "02-second", "-off", "_off2"):
            put(os.path.join(ml, n, "romfs", "same.bin"), n.encode())
        check("no mods.json, no load_order.txt: the old rule, the name that sorts last wins; - and _ are off",
              winner_like_the_game(ml, "same.bin") == "02-second" and [x["name"] for x in mods.cmd_list(gl)["mods"] if x["enabled"]] == ["01-first", "02-second"])
        check("listing it changed nothing on disk", sorted(os.listdir(ml)) == ["-off", "01-first", "02-second", "_off2"])
        mods.cmd_order(gl, ["02-second", "01-first"])
        check("the manager's order beats the names", winner_like_the_game(ml, "same.bin") == "01-first")
        lo_path = os.path.join(ml, "load_order.txt")
        text = open(lo_path, encoding="utf-8").read()
        check("a mod taken out by hand is skipped quietly (a stale name stays in the file)", (shutil_rm(os.path.join(ml, "01-first")) or True) and
              winner_like_the_game(ml, "same.bin") == "02-second" and "01-first" in text)
        hostile_lines = ["../02-second", "..", "a" + chr(92) + "b", "C:/x", "/abs", chr(1) + "bad", "x" * 400, "nonexistent", "02-second", "02-second"]
        put(lo_path, NL.join(hostile_lines) + NL)
        check("hostile lines are ignored, a name twice counts once", winner_like_the_game(ml, "same.bin") == "02-second")
        put(lo_path, NL.join(["junk%d" % i for i in range(5000)] + ["02-second"]) + NL)
        check("only the first 4096 lines are read", winner_like_the_game(ml, "same.bin") == "02-second")
        put(os.path.join(ml, "03-third", "romfs", "same.bin"), b"3")
        put(lo_path, NL.join(["junk%d" % i for i in range(4096)] + ["02-second"]) + NL)
        check("a name past line 4096 does not count: 03-third wins by its name", winner_like_the_game(ml, "same.bin") == "03-third")
        mods.cmd_order(gl, ["02-second", "03-third"])
        written = [l for l in open(lo_path, encoding="utf-8").read().splitlines() if l and not l.startswith("#")]
        check("what the manager writes passes the loader's own filter, with no stale name", written == ["02-second", "03-third"] and all(name_ok(n) and len(n) < 200 for n in written))
        put(os.path.join(ml, "contents", "0100", "Deep", "romfs", "same.bin"), b"d")
        mods.cmd_order(gl, ["contents/0100/Deep", "02-second"])
        written = [l for l in open(lo_path, encoding="utf-8").read().splitlines() if l and not l.startswith("#")]
        check("a nested mod's name (with '/') is accepted by the filter and wins when last", name_ok("contents/0100/Deep") and written[-2:] == ["contents/0100/Deep", "02-second"] or
              written[-1] == "02-second")
        # --- enable / disable ---------------------------------------------------------------------------------------------------------
        res = mods.cmd_disable(g, "Alpha")
        check("disable renames to -", res["changed"] and os.path.isdir(os.path.join(m, "-Alpha")) and not os.path.exists(os.path.join(m, "Alpha")))
        check("the old rules read it as off", not {x["name"]: x["on"] for x in em.find_mods(m)}.get("Alpha", False))
        r = mods.cmd_list(g)
        check("no conflict while off, Beta wins", not r["conflicts"] and winner_like_the_game(m, "Common/shared.bin") == "Beta")
        check("disable twice is a no-op", mods.cmd_disable(g, "Alpha")["changed"] is False)
        res = mods.cmd_enable(g, "Alpha")
        check("enable renames back", res["changed"] and os.path.isdir(os.path.join(m, "Alpha")))
        res = mods.cmd_enable(g, "Off2")
        check("a _ prefix is taken off too", os.path.isdir(os.path.join(m, "Off2")) and not os.path.exists(os.path.join(m, "_Off2")))
        mods.cmd_disable(g, "contents/0100/Nested")
        check("a nested mod: its last folder gets the -", os.path.isdir(os.path.join(m, "contents", "0100", "-Nested")))
        check("and is read as off by the builder", not [x for x in em.find_mods(m) if x["name"].endswith("Nested")][0]["on"])
        mods.cmd_enable(g, "contents/0100/Nested")
        put(os.path.join(m, "Beta2", "romfs", "q"), b"q")
        os.rename(os.path.join(m, "Beta2"), os.path.join(m, "-Beta"))     # (a -Beta beside Beta: the same name twice)
        r = mods.cmd_list(g)
        check("two folders with one name: said on the rows", any("same name" in w for x in r["mods"] for w in x["warnings"]))
        refuses("enable with an ambiguous name", lambda: mods.cmd_enable(g, "Beta"), "two mod folders")
        os.rename(os.path.join(m, "-Beta"), os.path.join(m, "Beta2"))
        shutil_rm(os.path.join(m, "Beta2"))
        refuses("an unknown mod", lambda: mods.cmd_enable(g, "Nope"), "Nope")
        os.makedirs(os.path.join(m, "-Locked", "Inner", "romfs"))
        put(os.path.join(m, "-Locked", "Inner", "romfs", "l"), b"l")
        r = mods.cmd_list(g)
        inner = [x for x in r["mods"] if x["name"].endswith("Inner")][0]
        check("a mod inside an off folder is off and locked", not inner["enabled"] and inner["locked"])
        refuses("switching a locked mod", lambda: mods.cmd_enable(g, inner["name"]), "folder that is off")
        shutil_rm(os.path.join(m, "-Locked"))
        # --- remove: to .removed, never a delete ---------------------------------------------------------------------------------------
        res = mods.cmd_remove(g, "Gamma")
        check("remove moved the folder", os.path.isfile(os.path.join(res["moved_to"], "romfs", "x.bin")) and not os.path.exists(os.path.join(m, "Gamma")))
        check("it is under .removed", os.path.dirname(res["moved_to"]) == os.path.join(m, ".removed"))
        check("it is not listed", "Gamma" not in names(mods.cmd_list(g)))
        mods.install(g, zip_file(tmp, "g.zip", {"Gamma/romfs/x.bin": b"g2"}))
        res = mods.cmd_remove(g, "Gamma")
        check("a second remove of the same name does not overwrite the first", len(os.listdir(os.path.join(m, ".removed"))) == 3)

        # --- install: the good cases ------------------------------------------------------------------------------------------------------
        g2 = game_in(tmp, "game2")
        m2 = os.path.join(g2, "mods")
        gbt.game_exefs(g2)       # (the game's kept code: an added module gets a verdict)
        z = zip_file(tmp, "Wrapped.zip", {"Cool Mod/": b"", "Cool Mod/romfs/UI/a.zs": b"A", "Cool Mod/romfs/b/c.bin": b"BC",
                                         "Cool Mod/mod.json": json.dumps({"name": "Cool", "version": "2"}), "Cool Mod/readme.txt": b"hi"})
        res = mods.install(g2, z)
        check("installed under the wrapper's name", res["ok"] and res["installed"] == ["Cool Mod"] and
              tree(os.path.join(m2, "Cool Mod")) == ["mod.json", "readme.txt", "romfs/UI/a.zs", "romfs/b/c.bin"])
        check("the read-me stays with the mod, outside romfs and exefs, and is shown as plain text", mods.cmd_list(g2)["mods"][-1]["readme"] == "readme.txt" and
              mods.cmd_readme(g2, "Cool Mod")["text"] == "hi")
        check("the author's mod.json is kept byte for byte and no origin record is made for a local install",
              open(os.path.join(m2, "Cool Mod", "mod.json"), "rb").read() == json.dumps({"name": "Cool", "version": "2"}).encode() and
              mods.cmd_list(g2)["mods"][-1]["origin"] is None and not os.path.exists(os.path.join(m2, "Cool Mod", ".heylisten.json")))
        check("no staging left", [n for n in os.listdir(m2) if n.startswith(".installing")] == [])
        check("it is last in the order and listed", mods.cmd_list(g2)["mods"][-1]["name"] == "Cool Mod" and
              mods.cmd_list(g2)["mods"][-1]["manifest"]["version"] == "2")
        refuses("the same mod again", lambda: mods.install(g2, z), "already installed")
        res = mods.install(g2, z, replace=True)
        check("replace swaps and keeps the old in .removed", res["ok"] and os.listdir(os.path.join(m2, ".removed")))
        z = zip_file(tmp, "Root Layout.zip", {"romfs/x/y.bin": b"1", "exefs/" + BID + ".ips": ips(0x300, b"\x09")})
        res = mods.install(g2, z)
        check("romfs at the archive's root: named after the file", res["installed"] == ["Root Layout"] and "exefs/%s.ips" % BID in tree(os.path.join(m2, "Root Layout")))
        check("a code mod installed needs a rebuild", res["needs_rebuild"] is True)
        res = mods.install(g2, zip_file(tmp, "p.zip", {"x.zip.d/romfs/a": b"a"}), name="Renamed")
        check("--name", res["installed"] == ["Renamed"])
        z = zip_file(tmp, "pack.zip", {"One/romfs/a": b"1", "Two/exefs/" + BID + ".pchtxt": b"@nsobid-" + BID.encode() + b"\n", "contents/0100/Three/romfs/c": b"3"})
        res = mods.install(g2, z)
        check("an archive with three mods", res["installed"] == ["One", "Three", "Two"])
        refuses("--name with a pack", lambda: mods.install(g2, zip_file(tmp, "pack2.zip", {"A/romfs/a": b"1", "B/romfs/b": b"1"}), name="X"), "--name")
        res = mods.install(g2, zip_file(tmp, "off.zip", {"Sleepy/romfs/a": b"1"}), enable=False)
        check("--off installs it off", os.path.isdir(os.path.join(m2, "-Sleepy")) and not [x for x in mods.cmd_list(g2)["mods"] if x["name"] == "Sleepy"][0]["enabled"])
        src = os.path.join(tmp, "srcmod")
        put(os.path.join(src, "romfs", "f", "g.bin"), b"gg")
        put(os.path.join(src, "mod.json"), json.dumps({"version": "9"}))
        res = mods.install(g2, src)
        check("a folder installs too", res["installed"] == ["srcmod"] and tree(os.path.join(m2, "srcmod")) == ["mod.json", "romfs/f/g.bin"])
        res = mods.install(g2, zip_file(tmp, "Case.zip", {"Cased/ROMFS/Dir/File.BIN": b"1", "Cased/EXEFS/" + BID + ".ips": ips(0x400, b"z")}))
        check("folder names romfs/exefs are written in lower case, files keep their case", tree(os.path.join(m2, "Cased")) ==
              ["exefs/%s.ips" % BID, "romfs/Dir/File.BIN"])
        res = mods.install(g2, zip_file(tmp, "w.zip", {"WinStyle\\romfs\\a\\b.bin": b"1"}))
        check("backslashes in an archive are separators", "romfs/a/b.bin" in tree(os.path.join(m2, "WinStyle")))

        # --- install: the warnings ----------------------------------------------------------------------------------------------------
        sub = zip_file(tmp, "subsdk.zip", {"Skyline/exefs/subsdk4": b"\x00" * 16, "Skyline/exefs/main.npdm": b"n",
                                           "Skyline/exefs/" + "bb" * 20 + ".ips": ips(0x500, b"q"),
                                           "Skyline/mod.toml": b'manifest = 1\nname = "Sky"\nauthors = ["Someone"]\n[relations]\nrequires = ["core@1.0"]\n',
                                           "Skyline/romfs/run.exe": b"MZ", "Skyline/romfs/go.bat": b"calc", "Skyline/romfs/tool.nro": b"nro",
                                           "Skyline/romfs/ok.bin": b"ok"})
        before2 = sorted(os.listdir(m2))
        refuses("a mod with a subsdk is not installed (half-installing is worse)", lambda: mods.install(g2, sub), "code module", "subsdk4", "cannot be built into the game",
                "core@1.0")
        check("and nothing was written", sorted(os.listdir(m2)) == before2)
        res = mods.install(g2, sub, force=True)
        w = " | ".join(res["warnings"])
        check("subsdk with --force: installed with a warning that it cannot work", "subsdk4" in w and "cannot work" in w and "exefs/subsdk4" in tree(os.path.join(m2, "Skyline")))
        check("its mod.toml is read for display only", mods.cmd_list(g2)["mods"][-1]["manifest"] == {"name": "Sky", "author": "Someone", "requires": ["core@1.0"]} or
              [x for x in mods.cmd_list(g2)["mods"] if x["name"] == "Skyline"][0]["manifest"]["name"] == "Sky")
        res2 = mods.install(g2, zip_file(tmp, "ipsonly.zip", {"0123456789ABCDEF/CodeOnly/exefs/" + "cc" * 20 + ".ips": ips(0x600, b"w"),
                                                              "0123456789ABCDEF/CodeOnly/README.txt": b"r"}))
        check("a code mod without a subsdk stays a code mod (rebuild needed), under a 16-hex folder", res2["installed"] == ["CodeOnly"] and res2["needs_rebuild"])
        res2 = mods.install(g2, zip_file(tmp, "empty.zip", {"EmptyJson/exefs/x.pchtxt": b"@nsobid-" + b"dd" * 20 + b"\n", "EmptyJson/mod.json": b"{}"}))
        row = [x for x in mods.cmd_list(g2)["mods"] if x["name"] == "EmptyJson"][0]
        check("an author's mod.json of {} is fine and shows nothing", row["manifest"] is None and row["origin"] is None)
        fake = os.path.join(m2, "EmptyJson", "mod.json")
        open(fake, "w").write(json.dumps({"source": "gamebanana", "mod_id": 1, "file_id": 2}))
        row = [x for x in mods.cmd_list(g2)["mods"] if x["name"] == "EmptyJson"][0]
        check("an author's mod.json cannot pose as the manager's record", row["origin"] is None and 1 not in mods.installed_gb(g2))
        check("an executable or a script is not installed, and said", "run.exe" in w and "go.bat" in w and not any(f.endswith((".exe", ".bat")) for f in tree(os.path.join(m2, "Skyline"))))
        check("a console program is kept with a warning", "tool.nro" in w and "romfs/tool.nro" in tree(os.path.join(m2, "Skyline")))
        row = [x for x in mods.cmd_list(g2)["mods"] if x["name"] == "Skyline"][0]
        check("list says which case the module is in, and why", row["code_module"] == "unsupported" and "NSO0" in row["code_module_note"] and
              any("cannot be built into the game" in x for x in row["warnings"]))
        marker = os.path.join(tmp, "EXECUTED")
        mods.install(g2, zip_file(tmp, "py.zip", {"Sneaky/romfs/a": b"1", "Sneaky/romfs/x.py": ("open(%r,'w').write('x')" % marker).encode(),
                                                 "Sneaky/romfs/x.js": b"1", "Sneaky/romfs/x.sh": b"touch x"}))
        check("nothing is executed", not os.path.exists(marker))

        # --- install: the hostile archives (each refused, and nothing left behind) ----------------------------------------------------------
        g3 = game_in(tmp, "game3")
        m3 = os.path.join(g3, "mods")
        before = sorted(os.listdir(m3))

        def hostile(label, entries, *words, method=zipfile.ZIP_DEFLATED, **kw):
            p = zip_file(tmp, "h.zip", entries, method)
            refuses(label, lambda: mods.install(g3, p, **kw), *words)
            check(label + ": nothing left in the mods folder", sorted(os.listdir(m3)) == before)
            check(label + ": nothing written beside it", sorted(os.listdir(g3)) == ["mods"])

        good = {"Mod/romfs/ok": b"ok"}
        hostile("absolute path", dict(good, **{"/etc/evil": b"x"}), "absolute")
        hostile("absolute path inside romfs", dict(good, **{"/Mod/romfs/evil": b"x"}), "absolute")
        hostile("backslash absolute", dict(good, **{"\\evil": b"x"}), "absolute")
        hostile("drive letter", dict(good, **{"C:/Windows/evil": b"x"}), "drive")
        hostile("drive letter, backslash", dict(good, **{"C:\\evil": b"x"}), "drive")
        hostile("UNC path", dict(good, **{"//server/share/evil": b"x"}), "absolute")
        hostile("dot dot", dict(good, **{"Mod/romfs/../../evil": b"x"}), "..")
        hostile("dot dot at the start", dict(good, **{"../evil": b"x"}), "..")
        hostile("dot dot, backslashes", dict(good, **{"Mod\\romfs\\..\\..\\evil": b"x"}), "..")
        hostile("empty part", dict(good, **{"Mod/romfs//a": b"x"}), "empty")
        refuses("NUL character (zipfile cuts such a name itself: tried directly)", lambda: mods.safe_parts("Mod/romfs/a\x00b"), "NUL")
        hostile("control character", dict(good, **{"Mod/romfs/a\x01b": b"x"}), "character")
        hostile("device name CON", dict(good, **{"Mod/romfs/CON": b"x"}), "device")
        hostile("device name with an extension", dict(good, **{"Mod/romfs/aux.txt": b"x"}), "device")
        hostile("device name NUL in a folder", dict(good, **{"Mod/romfs/nul/a": b"x"}), "device")
        hostile("device name COM1, lower case", dict(good, **{"Mod/romfs/com1.bin": b"x"}), "device")
        hostile("device name LPT9 with spaces", dict(good, **{"Mod/romfs/lpt9 .bin": b"x"}), "device")
        hostile("alternate data stream", dict(good, **{"Mod/romfs/a.txt:stream": b"x"}), "character")
        hostile("invalid character", dict(good, **{"Mod/romfs/a<b": b"x"}), "character")
        hostile("trailing dot", dict(good, **{"Mod/romfs/a.": b"x"}), "dot")
        hostile("trailing space", dict(good, **{"Mod/romfs/a ": b"x"}), "space")
        hostile("a very long path", dict(good, **{"Mod/romfs/" + "/".join(["d" * 50] * 5) + "/f": b"x"}), "longer")
        hostile("a very long name", dict(good, **{"Mod/romfs/" + "n" * 150: b"x"}), "longer")
        hostile("a symbolic link", dict(good, **{"Mod/romfs/link": (b"/etc/passwd", stat.S_IFLNK | 0o777, 0)}), "link")
        hostile("a device file", dict(good, **{"Mod/romfs/dev": (b"", stat.S_IFCHR | 0o666, 0)}), "special")
        hostile("a fifo", dict(good, **{"Mod/romfs/fifo": (b"", stat.S_IFIFO | 0o666, 0)}), "special")
        hostile("password protected", dict(good, **{"Mod/romfs/enc": (b"x", 0, 1)}), "password")
        hostile("another compression method", good, "compression", method=zipfile.ZIP_BZIP2)
        hostile("case twins", dict(good, **{"Mod/romfs/Dup.bin": b"1", "Mod/romfs/dup.BIN": b"2"}), "case")
        hostile("case twins by folder", dict(good, **{"Mod/romfs/Dir/a": b"1", "Mod/ROMFS/dir/a": b"2"}), "case")
        hostile("a file that is also a folder", dict(good, **{"Mod/romfs/a": b"1", "Mod/romfs/a/b": b"2"}), "file and a folder")
        hostile("a file named romfs", {"Mod/romfs": b"1"}, "romfs")
        hostile("not a mod", {"readme.txt": b"1", "pic/a.png": b"2"}, "not a mod")
        hostile("one evil entry last: all or nothing", dict(good, **{"Mod/romfs/b": b"b", "Mod/romfs/c": b"c", "../../x": b"x"}), "..")
        p = zip_file(tmp, "h2.zip", good)
        refuses("--name with a slash", lambda: mods.install(g3, p, name="../x"), "slash")
        refuses("--name with a leading dash", lambda: mods.install(g3, p, name="-x"), "start with")
        refuses("--name that is a device", lambda: mods.install(g3, p, name="con"), "device")
        refuses("--name mods.json", lambda: mods.install(g3, p, name="mods.json"), "name")
        bad = os.path.join(tmp, "notzip.zip")
        put(bad, b"this is not a zip")
        refuses("not a zip", lambda: mods.install(g3, bad), "zip")
        refuses("a missing file", lambda: mods.install(g3, os.path.join(tmp, "missing.zip")), "does not exist")
        trunc = os.path.join(tmp, "trunc.zip")
        put(trunc, make_zip(good)[:-10])
        refuses("a cut zip", lambda: mods.install(g3, trunc), "zip")
        # the caps (lowered here so that the archives stay small)
        saved = (mods.MAX_FILES, mods.MAX_FILE_BYTES, mods.MAX_TOTAL_BYTES, mods.MAX_RATIO, mods.MAX_ENTRIES, mods.MAX_MODS_PER_ARCHIVE)
        try:
            mods.MAX_FILES = 5
            hostile("too many files", {"Mod/romfs/f%d" % i: b"x" for i in range(6)}, "files")
            mods.MAX_FILES = saved[0]
            mods.MAX_ENTRIES = 8
            hostile("too many entries", {"Mod/romfs/d%d/" % i: b"" for i in range(9)}, "entries")
            mods.MAX_ENTRIES = saved[4]
            mods.MAX_FILE_BYTES = 1000
            hostile("a file over the cap", {"Mod/romfs/big": os.urandom(2000)}, "limit for one file")
            mods.MAX_FILE_BYTES = saved[1]
            mods.MAX_TOTAL_BYTES = 3000
            hostile("the total over the cap", {"Mod/romfs/a": os.urandom(2000), "Mod/romfs/b": os.urandom(2000)}, "more than")
            mods.MAX_TOTAL_BYTES = saved[2]
            mods.MAX_RATIO = 50
            hostile("a zip bomb (packed ratio)", {"Mod/romfs/bomb": b"\x00" * (3 << 20)}, "bomb")
            mods.MAX_RATIO = saved[3]
            mods.MAX_MODS_PER_ARCHIVE = 2
            hostile("too many mods in one archive", {"A/romfs/a": b"1", "B/romfs/a": b"1", "C/romfs/a": b"1"}, "mods")
            mods.MAX_MODS_PER_ARCHIVE = saved[5]
            res = mods.install(g3, zip_file(tmp, "z0.zip", {"Zeros/romfs/z": b"\x00" * (3 << 20)}))
            check("zeros under the real ratio cap are fine", res["ok"])
        finally:
            (mods.MAX_FILES, mods.MAX_FILE_BYTES, mods.MAX_TOTAL_BYTES, mods.MAX_RATIO, mods.MAX_ENTRIES, mods.MAX_MODS_PER_ARCHIVE) = saved
        # a header that lies: the bytes counted while writing hold the cap (a stream longer than its header says)
        class Liar(io.BytesIO):
            pass
        try:
            mods._copy_stream(Liar(b"x" * 5000), os.path.join(tmp, "lied.bin"), 100, [0])
            check("a lying size is stopped", False)
        except mods.ModError as e:
            check("a lying size is stopped, with a message", "header" in str(e))
        try:
            mods._copy_stream(io.BytesIO(b"x"), os.path.join(tmp, "lied.bin"), 100, [0])
            check("an existing file is never overwritten", False)
        except OSError:
            pass
        # a folder with a link is refused (where the OS lets this test make one)
        lk = os.path.join(tmp, "linked")
        put(os.path.join(lk, "romfs", "a"), b"1")
        try:
            os.symlink(os.path.join(lk, "romfs", "a"), os.path.join(lk, "romfs", "ln"))
            refuses("a folder holding a symlink", lambda: mods.install(g3, lk), "link")
        except (OSError, NotImplementedError):
            print("note: this PC does not let the test make a symlink (needs developer mode): the folder-link case is skipped")
        check("the hostile runs left the game folder clean", sorted(os.listdir(g3)) == ["mods"])

        # --- needs-rebuild and the build's record --------------------------------------------------------------------------------------------
        g4 = game_in(tmp, "game4")
        m4 = os.path.join(g4, "mods")
        check("no mods: no rebuild", mods.needs_rebuild(g4)["needs_rebuild"] is False)
        put(os.path.join(m4, "Rom", "romfs", "a"), b"1")
        check("a RomFS mod never needs one", mods.needs_rebuild(g4)["needs_rebuild"] is False)
        put(os.path.join(m4, "Code", "exefs", BID + ".ips"), ips(0x200, b"\x01"))
        rb = mods.needs_rebuild(g4)
        check("an enabled code mod, the game built without: rebuild, with the option on", rb["needs_rebuild"] and rb["added"] == ["Code"] and rb["code_mods"] == "on")
        check("the CLI's list says it too", mods.cmd_list(g4)["needs_rebuild"] is True)
        # what make_game records
        open(os.path.join(g4, ".hookshot_code_mods"), "w").write("on\n")
        snap = em.built_snapshot(em.mods_root(g4), em.read_state(g4))
        em.write_built(g4, snap)
        check("the builder's record names the code mod", list(snap) == ["Code"])
        check("the same fingerprint in both modules", snap["Code"] == mods.fingerprint(os.path.join(m4, "Code")) != "")
        check("built with it: no rebuild", mods.needs_rebuild(g4)["needs_rebuild"] is False)
        mods.cmd_disable(g4, "Code")
        rb = mods.needs_rebuild(g4)
        check("taken out: rebuild (the option can go off)", rb["needs_rebuild"] and rb["removed"] == ["Code"] and rb["code_mods"] == "off")
        mods.cmd_enable(g4, "Code")
        check("back on: no rebuild", mods.needs_rebuild(g4)["needs_rebuild"] is False)
        put(os.path.join(m4, "Code", "exefs", BID + ".ips"), ips(0x200, b"\x02"))
        rb = mods.needs_rebuild(g4)
        check("a patch changed: rebuild", rb["needs_rebuild"] and rb["changed"] == ["Code"])
        put(os.path.join(m4, "Code", "exefs", BID + ".ips"), ips(0x200, b"\x01"))
        check("changed back: no rebuild", mods.needs_rebuild(g4)["needs_rebuild"] is False)
        put(os.path.join(m4, "Code2", "exefs", "notes.pchtxt"), "@nsobid-%s\n@enabled\n00000300 01\n@stop\n" % BID)
        rb = mods.needs_rebuild(g4)
        check("a second code mod: rebuild", rb["needs_rebuild"] and rb["added"] == ["Code2"])
        em.write_built(g4, em.built_snapshot(em.mods_root(g4), True))
        check("built with both: none", mods.needs_rebuild(g4)["needs_rebuild"] is False)
        os.remove(os.path.join(g4, ".hookshot_code_mods_built"))
        rb = mods.needs_rebuild(g4)
        check("option on and no record (a game built before the manager): says so", rb["needs_rebuild"] and "before" in rb["reason"])
        open(os.path.join(g4, ".hookshot_code_mods"), "w").write("off\n")
        em.write_built(g4, {})
        rb = mods.needs_rebuild(g4)
        check("option off in the game: the mods are not in it", rb["needs_rebuild"] and rb["added"] == ["Code", "Code2"])
        # --- code conflicts, reported before the build ---------------------------------------------------------------------------------------
        r = mods.cmd_list(g4)
        check("two code mods that agree: no conflict", not [c for c in r["conflicts"] if c["type"] == "code"])
        put(os.path.join(m4, "Code3", "exefs", BID + ".ips"), ips(0x200, b"\x77"))       # (offset 0x200: the byte Code writes as 1)
        r = mods.cmd_list(g4)
        cc = [c for c in r["conflicts"] if c["type"] == "code"]
        check("two code mods that write a byte differently: reported", len(cc) == 1 and sorted(cc[0]["mods"]) == ["Code", "Code3"] and cc[0]["count"] == 1)
        check("and the builder really refuses it", _builder_refuses(m4))
        mods.cmd_disable(g4, "Code3")
        check("off: no conflict", not [c for c in mods.cmd_list(g4)["conflicts"] if c["type"] == "code"])
        put(os.path.join(m4, "Bad", "exefs", "zz.ips"), b"not an ips")
        r = mods.cmd_list(g4)
        check("an unreadable patch is said on its row", any("cannot be read" in w for x in r["mods"] if x["name"] == "Bad" for w in x["warnings"]))

        # --- the command line, as a program (and as the single file a release ships) --------------------------------------------------------------
        g5 = game_in(tmp, "game5")
        put(os.path.join(g5, "mods", "Cli", "romfs", "a"), b"1")
        env = dict(os.environ)
        env.pop("PYTHONPATH", None)
        out = subprocess.run([sys.executable, "-B", "-m", "hookshot_builder.mods", "list", "--game", g5], cwd=str(PKG), capture_output=True, text=True, env=env)
        check("python -m hookshot_builder.mods list: one JSON line, exit 0 (run from builder/py: %s)" % out.stderr[-300:], out.returncode == 0 and
              json.loads(out.stdout)["mods"][0]["name"] == "Cli" and len(out.stdout.strip().splitlines()) == 1)
        out = subprocess.run([sys.executable, "-I", "-B", str(PKG / "hookshot_builder" / "mods.py"), "disable", "Cli", "--game", g5], capture_output=True, text=True, env=env)
        check("as a script: disable", out.returncode == 0 and json.loads(out.stdout)["enabled"] is False and os.path.isdir(os.path.join(g5, "mods", "-Cli")))
        out = subprocess.run([sys.executable, "-I", "-B", str(PKG / "hookshot_builder" / "mods.py"), "enable", "Nope", "--game", g5], capture_output=True, text=True, env=env)
        check("an error: JSON, exit 1", out.returncode == 1 and json.loads(out.stdout) == {"ok": False, "error": "no mod is named 'Nope'"})
        out = subprocess.run([sys.executable, "-I", "-B", str(PKG / "hookshot_builder" / "mods.py"), "list", "--game", os.path.join(tmp, "nowhere")], capture_output=True, text=True, env=env)
        check("a missing game folder: JSON, exit 1", out.returncode == 1 and "does not exist" in json.loads(out.stdout)["error"])
        out = subprocess.run([sys.executable, "-I", "-B", str(PKG / "hookshot_builder" / "mods.py"), "install", zip_file(tmp, "cli.zip", {"Z/romfs/a": b"1"}), "--game", g5],
                             capture_output=True, text=True, env=env)
        check("install through the CLI", out.returncode == 0 and json.loads(out.stdout)["installed"] == ["Z"])
        out = subprocess.run([sys.executable, "-I", "-B", str(PKG / "hookshot_builder" / "mods.py"), "order", "Z", "--game", g5], capture_output=True, text=True, env=env)
        check("order through the CLI", out.returncode == 0)
        out = subprocess.run([sys.executable, "-I", "-B", str(PKG / "hookshot_builder" / "mods.py"), "needs-rebuild", "--game", g5], capture_output=True, text=True, env=env)
        check("needs-rebuild through the CLI", out.returncode == 0 and json.loads(out.stdout)["needs_rebuild"] is False)
        out = subprocess.run([sys.executable, "-I", "-B", str(PKG / "hookshot_builder" / "mods.py"), "remove", "Z", "--game", g5], capture_output=True, text=True, env=env)
        check("remove through the CLI", out.returncode == 0 and os.path.isdir(os.path.join(g5, "mods", ".removed")))

    # --- the game reads the same list (host/mods.c) -----------------------------------------------------------------------------------------------
    c = (ROOT / "host" / "mods.c").read_text(encoding="utf-8")
    check("host/mods.c reads load_order.txt, after the name sort", "load_order.txt" in c and c.index("qsort(mods") < c.index("apply_load_order(root);"))
    bs = chr(92)
    check("host/mods.c keeps its backslashes (a char literal and a path written with one lost backslash does not compile)",
          "*p == '" + bs + bs + "'" in c and '"%s' + bs + bs + 'load_order.txt"' in c and "*p == '" + bs + "'" not in c.replace("'" + bs + bs + "'", ""))
    cs = (ROOT / "builder" / "HookshotBuilder" / "ModsWindow.cs").read_text(encoding="utf-8")
    check("the Windows page starts the core as a file with -I -B, from an argument list, never with -m or a command string",
          '"-I", "-B", script' in cs and '"-m"' not in cs and "ArgumentList.Add" in cs and "UseShellExecute = false" in cs)
    # (30 Nov 2026, the owner: the mod manager lives in the game's own menu, "pas une fenêtre seule": the launchers keep their one link to the
    # code mods' rebuild and do NOT open the separate Mods window; its code stays unused until he decides whether it goes)
    xaml = (ROOT / "builder" / "HookshotBuilder" / "MainWindow.xaml").read_text(encoding="utf-8")
    check("the Windows launch page keeps the code mods' rebuild link and opens no separate Mods window", "LaunchCodeModsClick" in xaml and "LaunchModsClick" not in xaml)
    check("the Linux launch page does the same", "show_mods" not in (ROOT / "builder" / "linux" / "hookshot_builder.py").read_text(encoding="utf-8"))
    check("the Linux page loads the core as a file", "spec_from_file_location" in (ROOT / "builder" / "linux" / "mods_page.py").read_text(encoding="utf-8"))
    check("the file name is the manager's", mods.LOAD_ORDER_FILE == "load_order.txt")
    check("the build records what it applied", 'write_built(out, code_built)' in (ROOT / "nx2" / "make_game.py").read_text(encoding="utf-8"))
    print("mod manager core: ok")


def _builder_refuses(mods_folder):
    """nx2/exefs_mods.apply_mods itself refuses two mods that write one byte differently (on a module made here)"""
    import hashlib
    import struct
    segs = [bytes(range(256)) * 16, b"rodata-" * 100, b"data!" * 200]
    hdr = bytearray(0x100)
    hdr[0:4] = b"NSO0"
    struct.pack_into("<I", hdr, 0xC, 0x38)
    pos = 0x100
    for i, (sg, off) in enumerate(zip(segs, (0, 0x1000, 0x2000))):
        struct.pack_into("<4I", hdr, 0x10 + 0x10 * i, pos, off, len(sg), 0)
        struct.pack_into("<I", hdr, 0x60 + 4 * i, len(sg))
        hdr[0xA0 + 0x20 * i:0xC0 + 0x20 * i] = hashlib.sha256(sg).digest()
        pos += len(sg)
    hdr[0x40:0x60] = bytes.fromhex(BID) + bytes(12)
    with tempfile.TemporaryDirectory() as d:
        exefs = os.path.join(d, "exefs")
        os.makedirs(exefs)
        put(os.path.join(exefs, "main"), bytes(hdr) + b"".join(segs))
        try:
            em.apply_mods(exefs, mods_folder, say=lambda t: None)
        except em.PatchError as e:
            return "differently" in str(e)
    return False


if __name__ == "__main__":
    main()
