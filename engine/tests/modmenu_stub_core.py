# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""A stand-in for the mod manager's core (docs/mod-manager-cli.md) that answers the commands the Mods tab sends, from fixed data and a small state
file in the game folder: what tests/modmenu_flow_test.cpp drives. NOT the real core (tests/test_mod_cli_contract.py checks that one)."""
import json
import os
import sys
import time

argv = sys.argv[1:]
game = None
flags = {}
pos = []
rest = False
for a in argv:
    if rest:
        pos.append(a)
    elif a == "--":
        rest = True
    elif a.startswith("--") and "=" in a:
        k, v = a[2:].split("=", 1)
        flags[k] = v
    elif a.startswith("--"):
        flags[a[2:]] = True
    else:
        pos.append(a)
game = flags.get("game", ".")
state_path = os.path.join(game, "stub_state.json")
LOG = os.path.join(game, "stub_calls.txt")
with open(LOG, "a", encoding="utf-8") as f:
    f.write(json.dumps(argv) + "\n")


def load():
    if os.path.isfile(state_path):
        return json.load(open(state_path, encoding="utf-8"))
    return {"mods": [
        {"name": "Gold Sword", "title": "Gold Sword", "kind": "romfs", "enabled": True, "order": 1, "author": "Zed", "readme": "README.txt"},
        {"name": "café %s %n mod", "title": "café %s %n mod", "kind": "romfs", "enabled": False, "order": 2, "author": "", "readme": ""},
        {"name": "Fast Boots", "title": "Fast Boots", "kind": "exefs", "enabled": True, "order": 3, "author": "Q", "readme": ""}],
        "removed": [], "installed_gb": []}


def save(s):
    json.dump(s, open(state_path, "w", encoding="utf-8"))


def out(o, code=0):
    sys.stdout.write(json.dumps(o, ensure_ascii=False) + "\n")
    sys.stdout.flush()
    sys.exit(code)


def err(t):
    out({"ok": False, "error": t}, 1)


def sid(s):
    return ",".join("%s:%d:%d" % (m["name"], m["enabled"], m["order"]) for m in s["mods"])[:80]


def row(m):
    return {"name": m["name"], "title": m["title"], "folder": m["name"], "kind": m["kind"], "enabled": m["enabled"], "locked": False, "order": m["order"],
            "size": 1000, "files": 2, "replaces": [], "replaces_total": 0, "code_patches": ["a.ips"] if m["kind"] != "romfs" else [],
            "manifest": {"author": m["author"]} if m["author"] else None,
            "origin": {"source": "gamebanana", "mod_id": 11, "author": "GBA"} if m.get("gb") else None, "readme": m["readme"], "warnings": [],
            "conflicts": ["2 file(s) are in A and B: B wins"] if m["name"] == "Gold Sword" else []}


s = load()
cmd = pos[0] if pos else ""
if cmd == "status":
    mods = sorted(s["mods"], key=lambda m: m["order"])
    code = [m for m in mods if m["enabled"] and m["kind"] != "romfs"]
    out({"ok": True, "game": game, "mods_folder": game, "mods": [row(m) for m in mods], "conflicts": [], "needs_rebuild": bool(code) and s.get("code_changed", False),
         "rebuild": {"needs_rebuild": False, "reason": "code mods changed", "added": [], "removed": [], "changed": [], "code_mods": "on", "enabled_code_mods": []},
         "state_id": sid(s), "changed_since": (sid(s) != flags["since"]) if "since" in flags else None,
         "counts": {"mods": len(mods), "enabled": 1, "conflicts": 0}, "gb_installed": []})
elif cmd in ("enable", "disable"):
    for m in s["mods"]:
        if m["name"] == pos[1]:
            m["enabled"] = cmd == "enable"
            if m["kind"] != "romfs":
                s["code_changed"] = True
            save(s)
            out({"ok": True, "name": m["name"], "enabled": m["enabled"], "changed": True})
    err("no such mod: " + pos[1])
elif cmd == "move":
    mods = sorted(s["mods"], key=lambda m: m["order"])
    i = [m["name"] for m in mods].index(pos[1])
    j = i - 1 if pos[2] == "up" else i + 1
    if 0 <= j < len(mods):
        mods[i]["order"], mods[j]["order"] = mods[j]["order"], mods[i]["order"]
    save(s)
    out({"ok": True, "order": [m["name"] for m in sorted(s["mods"], key=lambda m: m["order"])]})
elif cmd == "remove":
    s["mods"] = [m for m in s["mods"] if m["name"] != pos[1]]
    for i, m in enumerate(sorted(s["mods"], key=lambda m: m["order"])):
        m["order"] = i + 1
    save(s)
    out({"ok": True, "name": pos[1], "moved_to": game + "/mods/.removed/x", "note": "nothing was deleted"})
elif cmd == "readme":
    out({"ok": True, "name": pos[1], "file": "README.txt", "text": "Gold Sword\nA golden sword. Café ☃ snowman. %s %n"})
elif cmd == "gb":
    sub = pos[1]
    if sub == "categories":
        out({"ok": True, "categories": [{"id": 3, "name": "Skins", "count": 4}, {"id": 5, "name": "Sounds", "count": 2}]})
    search = flags.get("search", "")
    if sub == "list":
        if search == "down":
            err("GameBanana could not be reached (the service is down): try again later.")
        if search == "broken":
            sys.stdout.write("{not json\n")
            sys.exit(0)
        if search == "huge":
            sys.stdout.write('{"ok":true,"junk":"' + "x" * (5 << 20) + '"}\n')
            sys.exit(0)
        mods = [{"id": 100 + i, "name": "Mod %d é☃ %%s" % i, "version": "1", "author": "Au%d" % i, "author_url": "", "category": "Skins", "likes": 10 * i,
                 "views": 1, "updated": 1700000000, "added": 1700000000, "has_files": True, "obsolete": False, "adult": False, "page_url": "", "picture_url": "",
                 "installed": 100 + i in s["installed_gb"], "installed_as": "", "maybe_update": False} for i in range(1, 6)]
        if search == "none":
            mods = []
        page = int(flags.get("page", "1"))
        out({"ok": True, "page": page, "per_page": 15, "total": 40, "pages": 3, "complete": False, "hidden_adult": 0, "mods": mods})
    if sub == "show":
        mid = int(pos[2])
        one = mid in (101, 103)
        files = [{"id": mid * 10 + 1, "file": "new.zip", "label": "Newest", "size": 5 << 20, "date": 1700000500, "downloads": 3, "url": "", "md5": "", "archived": False,
                  "installable": True, "refusal": ""}]
        if mid == 104:
            files[0].update({"installable": False, "refusal": "refused: GameBanana has not finished checking this file"})
        if not one:
            files.append({"id": mid * 10 + 2, "file": "old.zip", "label": "Older", "size": 4 << 20, "date": 1700000100, "downloads": 9, "url": "", "md5": "",
                          "archived": False, "installable": True, "refusal": ""})
        out({"ok": True, "id": mid, "name": "Mod %d" % (mid - 100), "version": "1", "trashed": False, "withheld": False, "private": False, "obsolete": False,
             "game": 26242, "description": "A very good mod.\nLine two. café", "license": "CC-BY", "license_checklist": {"yes": [], "ask": [], "no": []}, "credits": [],
             "downloads": 5, "likes": 2, "updated": 1700000000, "page_url": "", "category": "Skins", "author": "Au%d" % (mid - 100), "author_url": "", "adult": False,
             "files": files, "installed": mid in s["installed_gb"], "installed_file_id": 0, "update_available": False})
    if sub == "install":
        mid = int(pos[2])
        fid = flags.get("file", "auto")
        if mid == 105:
            err("refused: this archive adds a code module (subsdk), which a recompiled game cannot run")
        if "progress" in flags:
            sys.stderr.write("stage download\n")
            for i in range(1, 5):
                sys.stderr.write("progress %d 4194304\n" % (i * 1048576))
                sys.stderr.flush()
                time.sleep(float(os.environ.get("STUB_SLOW", "0.1")))
            sys.stderr.write("stage verify\nstage unpack\n")
            sys.stderr.flush()
        s["installed_gb"].append(mid)
        s["mods"].append({"name": "Mod %d" % (mid - 100), "title": "Mod %d" % (mid - 100), "kind": "romfs", "enabled": True, "order": len(s["mods"]) + 1, "author": "", "readme": "", "gb": True})
        save(s)
        picked = {"id": mid * 10 + 1, "file": "new.zip", "label": "Newest", "size": 1, "date": 1, "downloads": 1, "url": "", "md5": "", "archived": False, "installable": True, "refusal": ""}
        out({"ok": True, "installed": ["Mod %d" % (mid - 100)], "enabled": True, "warnings": [], "notes": [], "needs_rebuild": False, "mod_id": mid, "file_id": 1, "page_url": "",
             "author": "", "updated": False, "picked": picked, "others": [picked]})
    err("unknown gb command")
else:
    err("unknown command " + cmd)
