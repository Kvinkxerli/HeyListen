# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""A look-alike of GameBanana's API on localhost, for running the game's Mods tab without the internet (the proofs of the menu).
Its fixtures are invented and synthetic (tests/test_mod_gamebanana.py's server and zips). It writes {"base", "hostport"} as JSON into the file
it is given, then serves until it is killed. While a file named `down` exists beside that file every request gets HTTP 503 (the service is down).

    python -I -B tests/modmenu_proof_server.py <info file>
and give the game  HL_MODMGR_ARGS="--gb-api <base>/apiv11 --gb-host <hostport>"  (developer switch, gpu/vk/modmenu.cpp)."""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_mod_gamebanana as gbt  # noqa: E402


class Srv(gbt.Server):
    flag = ""

    def route(self, h, path, q):
        if os.path.exists(self.flag):
            return self.send(h, 503, b'{"_sErrorCode":"UNAVAILABLE","_sErrorMessage":"down for the test"}')
        return super().route(h, path, q)


def main():
    info = os.path.abspath(sys.argv[1])
    srv = Srv()
    srv.flag = os.path.join(os.path.dirname(info), "down")
    for i in range(1, 21):
        name = {1: "Solo Mod", 2: "Multi Mod", 3: "Code Module Mod", 4: "Unchecked Mod"}.get(i, "Invented Mod %d" % i)
        srv.index.append(srv.record(i, name, _nLikeCount=100 - i))
    srv.add_mod(1, "Solo Mod", [srv.add_file(11, "solo.zip", {"Solo Mod/romfs/UI/solo.bin": b"solo"}, date=300, label="Solo")],
                _sText="<p>A mod with ONE file: one press on Install takes it.</p>")
    srv.add_mod(2, "Multi Mod", [srv.add_file(21, "multi_old.zip", {"Multi Mod/romfs/UI/multi.bin": b"old"}, date=100, label="Older version"),
                                 srv.add_file(22, "multi_new.zip", {"Multi Mod/romfs/UI/multi.bin": b"newer"}, date=200, label="Newest version")],
                _sText="<p>A mod with TWO files: the newest is preselected.</p>")
    srv.add_mod(3, "Code Module Mod", [srv.add_file(31, "module.zip", {"Code Module Mod/exefs/subsdk4": b"nn"}, date=100, label="Module")])
    srv.add_mod(4, "Unchecked Mod", [srv.add_file(41, "x.zip", {"Unchecked Mod/romfs/n": b"1"}, _sAnalysisResult="warning")])
    for i in range(5, 21):
        srv.add_mod(i, "Invented Mod %d" % i, [srv.add_file(i * 10 + 1, "m%d.zip" % i, {"Invented Mod %d/romfs/UI/m%d.bin" % (i, i): b"m"}, date=100)])
    with open(info, "w", encoding="utf-8") as f:
        json.dump({"base": srv.base, "hostport": srv.hostport}, f)
    srv.thread.join()


if __name__ == "__main__":
    main()
