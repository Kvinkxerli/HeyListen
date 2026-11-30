# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""Game-free: the mod manager and the added code modules (exefs/subsdk1..9). The manager asks nx2/subsdk_mods.py for its verdict, against the exefs the
game folder keeps (.hookshot_exefs): a supported module is installed like any code mod (a rebuild is needed, and said); an unsupported one is refused
with the checker's reason and nothing is installed; with no kept copy of the game's code it is installed OFF with a plain sentence; --force keeps its
meaning; when the checker file cannot be found the old refusal speaks. The same for `gb install` (after the download and its checks), in the rows of
`status` / `list`, in both layouts (the source tree; a release's tools/modmgr beside tools/nx2), and in what makes a rebuild needed. The modules are
SYNTHETIC (made by tests/test_subsdk_mods.py); nothing is run or downloaded.

python -I -B tests/test_mod_subsdk_join.py
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
import test_mod_gamebanana as gbt  # noqa: E402
import test_mod_robustness as rob  # noqa: E402
import test_mod_cli_contract as cc  # noqa: E402  (the contract's reader and checker)
import test_subsdk_mods as ssm  # noqa: E402

mods = gbt.mods
mods.MIN_INTERVAL = 0
check, refuses, make_zip, put = gbt.check, gbt.refuses, gbt.make_zip, rob.put
SCRIPT = str(ROOT / "builder" / "py" / "hookshot_builder" / "mods.py")


def good_module_files(prefix):
    """The files of a mod of the supported family: its module and the patch that calls it (a bridge in main's page tail)"""
    return {prefix + "exefs/subsdk7": ssm.nso(ssm.family_text()), prefix + "exefs/" + ssm.IPS_NAME: ssm.ips([(0xF00, ssm.bridge(0xF00, 0x2100))])}


def bad_module_files(prefix):
    return {prefix + "exefs/subsdk7": ssm.nso(ssm.family_text({ssm.FN // 4: ssm.blr(0)})), prefix + "exefs/" + ssm.IPS_NAME: ssm.ips([(0x200, b"\x01")])}


def tree(folder):
    return sorted(os.path.relpath(os.path.join(d, f), folder).replace(os.sep, "/") for d, _ds, fs in os.walk(folder) for f in fs)


def cli(game, *args, mods_py=SCRIPT, expect=0):
    out = subprocess.run([sys.executable, "-I", "-B", mods_py, *[str(a) for a in args], "--game", game], capture_output=True, text=True, encoding="utf-8")
    check("%s: exit %d (stdout %r)" % (args[:2], out.returncode, out.stdout[:200]), out.returncode == expect)
    return json.loads(out.stdout)


def main():
    srv = rob.Srv()
    try:
        run(srv)
    finally:
        srv.close()
    print("mod manager and added modules: ok")


def run(srv):
    with tempfile.TemporaryDirectory() as tmp:
        g = os.path.join(tmp, "game")
        mp = os.path.join(g, "mods")
        os.makedirs(mp)
        gbt.game_exefs(g)

        # --- a supported module, from a file ----------------------------------------------------------------------------------------------------
        z = os.path.join(tmp, "Good.zip")
        open(z, "wb").write(make_zip(good_module_files("Good/")))
        res = mods.install(g, z)
        check("a supported module is installed like any code mod, enabled", res["installed"] == ["Good"] and res["enabled"] is True and
              sorted(tree(os.path.join(mp, "Good"))) == ["exefs/" + ssm.IPS_NAME, "exefs/subsdk7"])
        check("a rebuild is needed, and the note says why", res["needs_rebuild"] is True and
              any("adds a code module of the supported kind" in n for n in res["notes"]))
        row = [r for r in mods.cmd_list(g)["mods"] if r["name"] == "Good"][0]
        check("the row says which case it is in", row["code_module"] == "supported" and "supported family" in row["code_module_note"] and row["enabled"])
        check("and its warning line says it too", any("supported kind" in w for w in row["warnings"]))
        check("the manager asks for a rebuild with the option on", mods.needs_rebuild(g)["needs_rebuild"] and mods.needs_rebuild(g)["code_mods"] == "on")
        # (what the builder records for this mod: its patch AND its module count, so a changed module asks for a rebuild)
        sys.path.insert(0, str(ROOT / "nx2"))
        import exefs_mods as em
        open(os.path.join(g, ".hookshot_code_mods"), "w").write("on\n")
        em.write_built(g, em.built_snapshot(em.mods_root(g), True))
        check("built with it: no rebuild", mods.needs_rebuild(g)["needs_rebuild"] is False)
        check("the two modules compute the same fingerprint, module included", em.fingerprint({"path": os.path.join(mp, "Good"), "name": "Good", "on": True}) ==
              mods.fingerprint(os.path.join(mp, "Good")) != "")
        before = mods.fingerprint(os.path.join(mp, "Good"))
        put(os.path.join(mp, "Good", "exefs", "subsdk7"), ssm.nso(ssm.family_text({8 + 11: ssm.svc(0x73)})))
        check("a changed module changes the fingerprint and asks for a rebuild", mods.fingerprint(os.path.join(mp, "Good")) != before and
              mods.needs_rebuild(g)["needs_rebuild"] and mods.needs_rebuild(g)["changed"] == ["Good"])
        mods.cmd_remove(g, "Good")
        os.remove(os.path.join(g, ".hookshot_code_mods_built"))
        os.remove(os.path.join(g, ".hookshot_code_mods"))

        # --- an unsupported one ----------------------------------------------------------------------------------------------------------------
        z = os.path.join(tmp, "Bad.zip")
        open(z, "wb").write(make_zip(bad_module_files("Bad/")))
        before = tree(g)
        refuses("an unsupported module", lambda: mods.install(g, z), "code module", "subsdk7", "cannot be built into the game", "cannot prove", "nothing was installed")
        check("nothing was installed, nothing left", tree(g) == before and not [n for n in os.listdir(mp) if n.startswith(".installing")])
        res = mods.install(g, z, force=True)
        check("--force keeps its meaning: installed, with the warning that it cannot work", res["installed"] == ["Bad"] and any("cannot work" in w for w in res["warnings"]))
        row = [r for r in mods.cmd_list(g)["mods"] if r["name"] == "Bad"][0]
        check("its row: unsupported, with the checker's reason", row["code_module"] == "unsupported" and "cannot prove" in row["code_module_note"] and
              any("cannot be built into the game" in w for w in row["warnings"]))
        mods.cmd_remove(g, "Bad")
        # a mod whose toml names what it requires
        z = os.path.join(tmp, "Core.zip")
        open(z, "wb").write(make_zip({"Core/exefs/subsdk7": b"junk", "Core/mod.toml": b'[relations]\nrequires = ["invented-core@2.0"]\n'}))
        refuses("the requirement is named", lambda: mods.install(g, z), "invented-core@2.0")

        # --- no kept copy of the game's code: installed OFF -------------------------------------------------------------------------------------
        g2 = os.path.join(tmp, "game2")
        os.makedirs(os.path.join(g2, "mods"))
        z = os.path.join(tmp, "Good2.zip")
        open(z, "wb").write(make_zip(good_module_files("Good/")))
        res = mods.install(g2, z)
        check("installed OFF", res["installed"] == ["Good"] and res["enabled"] is False and os.path.isdir(os.path.join(g2, "mods", "-Good")))
        check("with the plain sentence", any("cannot be checked here: the game folder keeps no copy of the game's code; install it and the builder will check it at "
                                              "the rebuild" in w for w in res["warnings"]))
        row = [r for r in mods.cmd_list(g2)["mods"] if r["name"] == "Good"][0]
        check("its row: unchecked, off", row["code_module"] == "unchecked" and row["enabled"] is False and "cannot be checked here" in row["code_module_note"])
        check("it needs no rebuild while it is off", mods.needs_rebuild(g2)["needs_rebuild"] is False)

        # --- the checker file cannot be found: today's refusal -----------------------------------------------------------------------------------
        real = mods._subsdk_module
        mods._subsdk_module = lambda: None
        try:
            refuses("no checker: the old refusal", lambda: mods.install(g, os.path.join(tmp, "Good2.zip")), "code module", "subsdk7", "recompiled game", "cannot load it")
            put(os.path.join(mp, "Hand", "exefs", "subsdk4"), b"n")
            row = [r for r in mods.cmd_list(g)["mods"] if r["name"] == "Hand"][0]
            check("no checker: the row is unsupported with the old sentence", row["code_module"] == "unsupported" and "cannot load it" in row["code_module_note"])
        finally:
            mods._subsdk_module = real
        shutil.rmtree(os.path.join(mp, "Hand"))

        # --- GameBanana: after the download and its checks --------------------------------------------------------------------------------------
        st = mods.gb_settings(g, {"api": srv.base + "/apiv11", "extra_hosts": [srv.hostport], "cache": os.path.join(tmp, "cache")})
        f1 = srv.add_file(11, "good.zip", good_module_files("Good Gb/"), date=10)
        srv.add_mod(1, "Good Gb", [f1])
        res = mods.gb_install(g, st, 1)
        check("gb install: a supported module is installed, a rebuild is needed", res["installed"] == ["Good Gb"] and res["needs_rebuild"] is True and
              any("supported kind" in n for n in res["notes"]) and os.path.isdir(os.path.join(mp, "Good Gb")))
        f2 = srv.add_file(21, "bad.zip", bad_module_files("Bad Gb/"), date=10)
        srv.add_mod(2, "Bad Gb", [f2])
        n0 = len(srv.log)
        refuses("gb install: an unsupported module is refused after the download", lambda: mods.gb_install(g, st, 2), "code module", "cannot prove")
        check("it was downloaded (the check needs the files) and nothing was installed", any(p.startswith("/dl/21") for p in srv.log[n0:]) and "Bad Gb" not in os.listdir(mp))
        mods.cmd_remove(g, "Good Gb")

        # --- the rows against the contract; the command line ------------------------------------------------------------------------------------
        open(z, "wb").write(make_zip(good_module_files("Good/")))
        mods.install(g, z)
        st_ans = cli(g, "status")
        bad = cc.problems(cc.CONTRACT["status"], st_ans)
        check("status answers as the contract says: %s" % bad[:3], not bad)
        check("status rows carry the case", [r["code_module"] for r in st_ans["mods"] if r["name"] == "Good"] == ["supported"] and
              all(r["code_module"] == "none" for r in st_ans["mods"] if r["name"] != "Good"))
        out = cli(g, "install", z, "--name", "Good", "--replace")
        bad = cc.problems(cc.CONTRACT["install"], out)
        check("install answers as the contract says: %s" % bad[:3], not bad and out["needs_rebuild"] is True)
        err = cli(g, "install", os.path.join(tmp, "Bad.zip"), expect=1)
        check("a refusal is an error sentence", "cannot be built into the game" in err["error"] and not cc.problems(cc.CONTRACT["error"], err))

        # --- both layouts: the source tree (above) and a release's tools/modmgr beside tools/nx2 ----------------------------------------------
        rel = os.path.join(tmp, "tools")
        os.makedirs(os.path.join(rel, "modmgr"))
        os.makedirs(os.path.join(rel, "nx2"))
        shutil.copyfile(SCRIPT, os.path.join(rel, "modmgr", "mods.py"))
        for n in ("subsdk_mods.py", "exefs_mods.py"):
            shutil.copyfile(str(ROOT / "nx2" / n), os.path.join(rel, "nx2", n))
        ans = cli(g, "list", mods_py=os.path.join(rel, "modmgr", "mods.py"))
        check("the release layout finds nx2/subsdk_mods.py as a file", [r["code_module"] for r in ans["mods"] if r["name"] == "Good"] == ["supported"])
        os.remove(os.path.join(rel, "nx2", "subsdk_mods.py"))
        ans = cli(g, "list", mods_py=os.path.join(rel, "modmgr", "mods.py"))
        row = [r for r in ans["mods"] if r["name"] == "Good"][0]
        check("without the checker file: unsupported, the old sentence", row["code_module"] == "unsupported" and "cannot load it" in row["code_module_note"])
        err = cli(g, "install", os.path.join(tmp, "Good2.zip"), "--name", "Other", mods_py=os.path.join(rel, "modmgr", "mods.py"), expect=1)
        check("and an install is refused with it", "cannot load it" in err["error"])
        shutil.rmtree(os.path.join(rel, "nx2"))
        ans = cli(g, "status", mods_py=os.path.join(rel, "modmgr", "mods.py"))
        check("with no nx2 folder at all the manager still answers", ans["ok"] is True)


if __name__ == "__main__":
    main()
