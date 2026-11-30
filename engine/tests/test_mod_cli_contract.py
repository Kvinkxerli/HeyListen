# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""Game-free: the mod manager's command line against its CONTRACT, docs/mod-manager-cli.md (the in-game menu starts the core as a helper process and
reads its JSON). The `contract` blocks of that page are read and every real answer is compared with them, both ways: a key the page does not list, a
key it lists that is missing, a value of another type, fails the test; and a block that no answer here exercised fails it too (a page that has grown
stale). Every command is run as the menu runs it: python -I -B <mods.py> <command> ... --game <folder>, as a process. Also: exit codes and the error
form (including wrong arguments), `status` with its state id, `--file auto`, `--ascii` / `--charset` / `--maxlen` (identifiers stay exact), the progress
lines of a download, and that killing a download leaves nothing behind. Synthetic fixtures and a server on localhost only.

python -I -B tests/test_mod_cli_contract.py
"""
import json
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DOC = ROOT.parent / "docs" / "mod-manager-cli.md"
sys.path.insert(0, str(ROOT / "tests"))
import test_mod_robustness as rob  # noqa: E402  (its server with the slow download and the overrides)
import test_mod_gamebanana as gbt  # noqa: E402

SCRIPT = str(ROOT / "builder" / "py" / "hookshot_builder" / "mods.py")
check, make_zip, ips, put, listing = gbt.check, gbt.make_zip, gbt.ips, rob.put, rob.listing
used = set()


# --- the contract ----------------------------------------------------------------------------------------------------------------------------

def load_contract():
    text = DOC.read_text(encoding="utf-8")
    blocks = {}
    for m in re.finditer(r"```contract ([a-z-]+)\n(.*?)\n```", text, re.S):
        blocks[m.group(1)] = json.loads(m.group(2))
    return blocks


def type_ok(t, v):
    for one in t.split("|"):
        if one == "any" or (one == "str" and isinstance(v, str)) or (one == "bool" and isinstance(v, bool)) or (one == "null" and v is None) or \
                (one == "int" and isinstance(v, int) and not isinstance(v, bool)) or (one == "obj" and isinstance(v, dict)):
            return True
    return False


def problems(schema, value, path="$"):
    """[text] of what is wrong with value against schema (empty: it conforms)"""
    if isinstance(schema, bool):      # (a literal: "ok": false in the error form)
        return [] if value is schema else ["%s: must be %s" % (path, str(schema).lower())]
    if isinstance(schema, str):
        return [] if type_ok(schema, value) else ["%s: %r is not %s" % (path, value if len(repr(value)) < 60 else type(value).__name__, schema)]
    if isinstance(schema, dict) and list(schema) == ["$oneof"]:
        tried = [problems(alt, value, path) for alt in schema["$oneof"]]
        return [] if any(not t for t in tried) else ["%s: matches none of the %d forms: %s" % (path, len(tried), " / ".join("; ".join(t[:2]) for t in tried))]
    if isinstance(schema, dict):
        if not isinstance(value, dict):
            return ["%s: not an object" % path]
        out = []
        names = {}
        for k, sub in schema.items():
            names[k[:-1] if k.endswith("?") else k] = (sub, k.endswith("?"))
        for k, (sub, opt) in names.items():
            if k not in value:
                if not opt:
                    out.append("%s: the key %r is missing" % (path, k))
            else:
                out += problems(sub, value[k], "%s.%s" % (path, k))
        for k in value:
            if k not in names:
                out.append("%s: the key %r is not in the contract" % (path, k))
        return out
    if isinstance(schema, list):
        if not isinstance(value, list):
            return ["%s: not a list" % path]
        out = []
        for i, item in enumerate(value):
            out += problems(schema[0], item, "%s[%d]" % (path, i))
        return out
    return ["%s: bad contract entry %r" % (path, schema)]


def run(game, *args, expect=0, contract=None, extra=()):
    """Runs the command as the menu would. Returns (answer, stderr text). Checks the exit code, that stdout is ONE line of JSON, and the contract"""
    cmd = [sys.executable, "-I", "-B", SCRIPT] + [str(a) for a in args] + (["--game", game] if game else []) + list(extra)
    out = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8")
    check("%s: exit code %d, wanted %d (stdout %r stderr %r)" % (args[:2], out.returncode, expect, out.stdout[:200], out.stderr[-200:]), out.returncode == expect)
    lines = out.stdout.splitlines()
    check("%s: stdout is exactly one line (%r)" % (args[:2], out.stdout[:200]), len(lines) == 1)
    ans = json.loads(lines[0])
    check("%s: ok matches the exit code" % (args[:2],), ans["ok"] is (expect == 0))
    if contract:
        bad = problems(CONTRACT[contract], ans)
        check("%s answers as the contract block %r says: %s" % (args[:2], contract, "; ".join(bad[:4])), not bad)
        used.add(contract)
    return ans, out.stderr


CONTRACT = load_contract()


def main():
    srv = rob.Srv()
    try:
        scenario(srv)
    finally:
        srv.close()
    check("every contract block of the page was exercised (a stale block: %s)" % sorted(set(CONTRACT) - used), set(CONTRACT) <= used)
    print("mod manager contract: ok (%d blocks)" % len(CONTRACT))


def scenario(srv):
    check("the page has its contract blocks", {"error", "status", "list", "state-id", "switch", "order", "remove", "install", "readme", "needs-rebuild",
                                               "gb-list", "gb-categories", "gb-show", "gb-install", "gb-updates", "gb-picture"} <= set(CONTRACT))
    with tempfile.TemporaryDirectory() as tmp:
        g = os.path.join(tmp, "game")
        mp = os.path.join(g, "mods")
        gbt.game_exefs(g)
        bid = gbt.BID
        accent = "Café Ünïcode 日本"
        put(os.path.join(mp, accent, "romfs", "UI", "a.zs"), b"a")
        put(os.path.join(mp, accent, "mod.json"), json.dumps({"name": "Café title 日本", "version": "1", "author": "Zoë"}).encode("utf-8"))
        put(os.path.join(mp, "Beta", "romfs", "UI", "A.zs"), b"b")
        put(os.path.join(mp, "Beta", "readme.txt"), b"beta read-me")
        put(os.path.join(mp, "-Gamma", "romfs", "g"), b"g")
        put(os.path.join(mp, "CodeA", "exefs", bid + ".ips"), ips(0x200, b"\x01"))
        put(os.path.join(mp, "CodeB", "exefs", bid + ".ips"), ips(0x200, b"\x02"))
        put(os.path.join(mp, "Sub", "exefs", "subsdk4"), b"n")
        put(os.path.join(mp, "Origin", "romfs", "o"), b"o")
        put(os.path.join(mp, "Origin", ".heylisten.json"), json.dumps({"source": "gamebanana", "mod_id": 7, "file_id": 70, "file_date": 5, "name": "Origin",
                                                                      "version": "1", "author": "A", "page_url": "https://gamebanana.com/mods/7"}))
        opts = ["--gb-api", srv.base + "/apiv11", "--gb-host", srv.hostport, "--cache", os.path.join(tmp, "cache")]

        # --- the installed view -----------------------------------------------------------------------------------------------------------------
        st, _ = run(g, "status", contract="status")
        check("status: rows, conflicts of both kinds, the counts", st["counts"] == {"mods": 7, "enabled": 6, "conflicts": len(st["conflicts"])} and
              {c["type"] for c in st["conflicts"]} == {"romfs", "code"} and st["changed_since"] is None and st["gb_installed"] == [7])
        lst, _ = run(g, "list", contract="list")
        check("list is status without the extras", [m["name"] for m in lst["mods"]] == [m["name"] for m in st["mods"]] and "state_id" not in lst)
        sid, _ = run(g, "state-id", contract="state-id")
        check("state-id is the status' id", sid["state_id"] == st["state_id"])
        s2, _ = run(g, "status", "--since", st["state_id"])
        check("status --since the same id: changed_since false", s2["changed_since"] is False)
        run(g, "disable", "Beta", contract="switch")
        s3, _ = run(g, "status", "--since", st["state_id"])
        check("switching a RomFS mod off changes the id: changed_since true", s3["changed_since"] is True and s3["state_id"] != st["state_id"])
        sw, _ = run(g, "enable", "Beta", contract="switch")
        s4, _ = run(g, "status", "--since", st["state_id"])
        check("and back: false again", s4["changed_since"] is False and s4["state_id"] == st["state_id"])
        sw, _ = run(g, "enable", "Beta", contract="switch")
        check("a switch that changes nothing says so", sw["changed"] is False)
        put(os.path.join(mp, "Beta", "romfs", "UI", "A.zs"), b"bbbb")
        s5, _ = run(g, "status", "--since", st["state_id"])
        check("a changed RomFS file changes the id", s5["changed_since"] is True)
        put(os.path.join(mp, "Beta", "romfs", "UI", "A.zs"), b"b")
        run(g, "order", "Beta", accent, contract="order")
        run(g, "move", "Beta", "up", contract="order")
        run(g, "needs-rebuild", contract="needs-rebuild")
        rd, _ = run(g, "readme", "Beta", contract="readme")
        check("readme text", rd["text"] == "beta read-me")
        z = os.path.join(tmp, "Local.zip")
        open(z, "wb").write(make_zip({"Local/romfs/x": b"1"}))
        ins, _ = run(g, "install", z, contract="install")
        check("install", ins["installed"] == ["Local"])
        rm, _ = run(g, "remove", "Local", contract="remove")
        hook = os.path.join(tmp, "Hook.zip")
        open(hook, "wb").write(make_zip({"Hook/exefs/subsdk7": b"n"}))
        err, _ = run(g, "install", hook, expect=1, contract="error")
        check("a refusal is a sentence", "code module" in err["error"])
        err, _ = run(g, "enable", "Nope", expect=1, contract="error")
        err, _ = run(tmp + "/nowhere", "list", expect=1, contract="error")
        bad, _ = run(g, "frobnicate", expect=2, contract="error")
        check("wrong arguments: the JSON error form, exit 2", "wrong arguments" in bad["error"])
        bad, _ = run(g, "enable", expect=1, contract="error")
        bad, _ = run(None, "list", expect=2, contract="error")

        # --- display options --------------------------------------------------------------------------------------------------------------------
        a, _ = run(g, "status", extra=["--ascii"], contract="status")
        row = [m for m in a["mods"] if m["name"] == accent]
        check("--ascii: the identifier is exact, the title is plain ASCII", len(row) == 1 and row[0]["title"] == "Cafe title ??" and
              all(ord(c) < 128 for c in row[0]["title"]) and row[0]["manifest"]["author"] == "Zoe")
        check("--ascii reaches every string that is not an identifier", all(all(ord(c) < 128 for c in json.dumps(m["manifest"] or {}, ensure_ascii=False)) for m in a["mods"]))
        check("the identifiers in the answer are still exact (the mods folder, the names in the order)", a["mods_folder"] == mp and accent in [m["name"] for m in a["mods"]])
        check("a command given the exact name works", run(g, "readme", "Beta")[0]["ok"])
        l1, _ = run(g, "status", extra=["--charset", "latin1"])
        row = [m for m in l1["mods"] if m["name"] == accent][0]
        check("--charset latin1 keeps what latin1 can draw and puts ? for the rest", row["manifest"]["author"] == "Zoë" and row["title"] == "Café title ??")
        err, _ = run(g, "status", extra=["--charset", "nosuch"], expect=1, contract="error")
        ml, _ = run(g, "status", extra=["--maxlen", "8"])
        check("--maxlen cuts display strings and leaves identifiers", all(len(m["title"]) <= 8 for m in ml["mods"]) and any(len(m["name"]) > 8 for m in ml["mods"]))
        check("a cut ends with ...", any(m["title"].endswith("...") for m in ml["mods"]))
        e2, _ = run(g, "enable", "Nope", expect=1, extra=["--ascii", "--maxlen", "10"])
        check("errors are reduced too", len(e2["error"]) <= 10)

        # --- GameBanana ---------------------------------------------------------------------------------------------------------------------------
        for i in range(1, 4):
            srv.index.append(srv.record(i, "Invented 日本 Mod %d" % i))
        gl, _ = run(g, "gb", "list", "--search=Mod", extra=opts, contract="gb-list")
        check("gb list", gl["total"] == 3)
        gl, _ = run(g, "gb", "list", extra=opts + ["--ascii"], contract="gb-list")
        check("--ascii on gb rows: the name is display text and is reduced", gl["mods"][0]["name"] == "Invented ?? Mod 1" and gl["mods"][0]["picture_url"].startswith("http"))
        run(g, "gb", "categories", extra=opts, contract="gb-categories")
        f1 = srv.add_file(21, "one.zip", {"Solo/romfs/s.zs": b"1"}, date=100, label="Only")
        srv.add_mod(1, "Solo Mod", [f1], _sText="<p>Café 日本</p>")
        sh, _ = run(g, "gb", "show", "1", extra=opts, contract="gb-show")
        check("gb show", sh["files"][0]["archived"] is False and sh["description"] == "Café 日本")
        sh, _ = run(g, "gb", "show", "1", extra=opts + ["--ascii"], contract="gb-show")
        check("--ascii reduces the author's text", sh["description"] == "Cafe ??")
        sh, _ = run(g, "gb", "show", "999", expect=1, extra=opts, contract="error")
        # several files: choose_file, then one click with auto
        fa = srv.add_file(31, "old.zip", {"Multi/romfs/m.zs": b"old"}, date=100, label="Old", _bIsArchived=False)
        fb = srv.add_file(32, "arch.zip", {"Multi/romfs/m.zs": b"arch"}, date=300, label="Archived newest", _bIsArchived=True)
        fc = srv.add_file(33, "mid.zip", {"Multi/romfs/m.zs": b"mid"}, date=200, label="Middle")
        fd = srv.add_file(34, "bad.zip", {"Multi/romfs/m.zs": b"bad"}, date=400, label="Not checked", _sAvState="queued")
        srv.add_mod(2, "Multi Mod", [fa, fb, fc, fd])
        ch, _ = run(g, "gb", "install", "2", extra=opts, contract="gb-install")
        check("choose_file without --file", ch["choose_file"] and len(ch["files"]) == 4 and not [n for n in os.listdir(mp) if n.startswith("Multi")])
        au, _ = run(g, "gb", "install", "2", "--file", "auto", extra=opts, contract="gb-install")
        check("--file auto: the newest installable file that is not archived (not the archived newer one, not the unchecked newest)",
              au["picked"]["id"] == 33 and sorted(x["id"] for x in au["others"]) == [31, 32, 34] and au["file_id"] == 33)
        check("it installed that file", open(os.path.join(mp, "Multi Mod", "romfs", "m.zs"), "rb").read() == b"mid")
        one, _ = run(g, "gb", "install", "1", "--file", "auto", extra=opts, contract="gb-install")
        check("auto with one file takes it and lists no other", one["picked"]["id"] == 21 and one["others"] == [])
        plain, _ = run(g, "gb", "install", "1", "--file", "21", extra=opts, contract="gb-install")
        check("with an id there is no picked key", "picked" not in plain)
        srv.add_mod(3, "Nothing Installable", [srv.add_file(41, "x.zip", {"N/romfs/n": b"1"}, _sAnalysisResult="warning")])
        err, _ = run(g, "gb", "install", "3", "--file", "auto", expect=1, extra=opts, contract="error")
        check("auto with nothing installable gives the reason", "did not pass" in err["error"])
        pk = srv.add_file(51, "pack.zip", {"Pack/Left/romfs/a": b"l", "Pack/Right/romfs/a": b"r"})
        srv.add_mod(4, "Pack Mod", [pk])
        cv, _ = run(g, "gb", "install", "4", "--file", "auto", extra=opts, contract="gb-install")
        check("choose_variant", cv["choose_variant"] and [v["id"] for v in cv["variants"]] == ["Pack/Left", "Pack/Right"])
        vi, _ = run(g, "gb", "install", "4", "--file", "51", "--variant=Pack/Left", extra=opts, contract="gb-install")
        run(g, "gb", "updates", extra=opts, contract="gb-updates")
        srv.mods[1]["_aFiles"] = [srv.add_file(22, "new.zip", {"Solo/romfs/s.zs": b"2"}, date=900, label="Only")]
        up, _ = run(g, "gb", "updates", extra=opts + ["--cache", os.path.join(tmp, "cache2")], contract="gb-updates")
        check("an update: the file was replaced", [u for u in up["updates"] if u.get("mod_id") == 1][0]["update_available"])
        srv.mods[1]["_bIsTrashed"] = False
        # an error entry in updates (a mod GameBanana does not know any more)
        del srv.mods[2]
        up, _ = run(g, "gb", "updates", extra=opts + ["--cache", os.path.join(tmp, "cache3")], contract="gb-updates")
        check("a mod GameBanana no longer knows: an entry with an error", any("error" in u for u in up["updates"]))
        pic, _ = run(g, "gb", "picture", srv.base + "/img/220_a.png", extra=opts, contract="gb-picture")
        check("the picture is a file", os.path.isfile(pic["path"]))
        err, _ = run(g, "gb", "picture", "https://evil.example/a.png", expect=1, extra=opts, contract="error")

        # --- progress lines, and killing a download ---------------------------------------------------------------------------------------------
        data = rob._stored_zip({"Big/romfs/b.bin": os.urandom(3 << 20)})
        srv.add_mod(8, "Big Mod", [srv.add_file(81, "big.zip", data)])
        ans, errtext = run(g, "gb", "install", "8", "--file", "81", "--progress", extra=opts, contract="gb-install")
        lines = errtext.splitlines()
        check("every stderr line is a progress or a stage line, in the fixed forms (%r)" % lines[:3],
              lines and all(re.fullmatch(r"stage (download|verify|unpack)|progress \d+ \d+", x) for x in lines))
        check("the stages come in order", [x for x in lines if x.startswith("stage")] == ["stage download", "stage verify", "stage unpack"])
        prog = [x.split() for x in lines if x.startswith("progress")]
        check("progress counts up to the size", prog and int(prog[-1][1]) == int(prog[-1][2]) == len(data) and [int(p[1]) for p in prog] == sorted(int(p[1]) for p in prog))
        mods_rm = run(g, "remove", "Big Mod")[0]
        srv.slow.add(81)
        dl = os.path.join(tmp, "cache", "dl")
        p = subprocess.Popen([sys.executable, "-I", "-B", SCRIPT, "gb", "install", "8", "--file", "81", "--progress", "--game", g] + opts, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True)
        got = ""
        t0 = time.time()
        while "progress" not in got and time.time() - t0 < 20:
            got += p.stderr.readline()
        p.kill()
        p.wait()
        p.stdout.close()
        p.stderr.close()
        check("the killed process had begun to download", "progress" in got)
        check("killed half way: nothing is left in mods/.cache/gb/dl, nothing was installed", listing(dl) == [] and "Big Mod" not in os.listdir(mp))
        srv.slow.discard(81)
        # a staging folder of an install killed while it unpacked is removed by the next command that runs when no install does
        os.makedirs(os.path.join(mp, ".installing-123-dead", "X", "romfs"))
        run(g, "status")
        check("a stale staging folder is cleaned by status", not [n for n in os.listdir(mp) if n.startswith(".installing")])
        os.makedirs(os.path.join(mp, ".installing-124-dead", "X", "romfs"))
        run(g, "install", z)
        check("and by the next install", not [n for n in os.listdir(mp) if n.startswith(".installing")])
        check("nothing half installed", all(os.path.isdir(os.path.join(mp, n)) for n in os.listdir(mp) if not n.startswith(".") and os.path.isdir(os.path.join(mp, n))))


if __name__ == "__main__":
    main()
