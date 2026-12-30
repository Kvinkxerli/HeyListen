# Copyright (C) 2026 Sacrappy

"""Game-free checks of recomplauncher.json (repository root), the file RecompLauncher (recomplauncher.com) reads: it has what the
launcher requires, the build it checks for is the one make_game.py supports, every setting writes a key the in-game menu reads, the
prepare step's arguments are ones make_game.py takes, and the Windows zip and the AppImage carry it.

RecompLauncher's PR 91 asked for two things beside the file: a --fullscreen start (a settings row for the window's mode exists; the
flag is checked here against host/hos_main.c) and a .log crash log (host/hos_run_logs.h keeps one, checked in test_run_logs.py;
here the folder it is declared in is). Neither a Title ID nor a hash of a game file is ever written into the file (checked).

The launcher's JSON schema (https://recomplauncher.com/schema/recomplauncher.json) is not copied here: its repository is GPL v3,
and a copy would age with the next launcher. With RECOMPLAUNCHER_SCHEMA=<a downloaded copy of it> the file is also validated
against it (the subset of JSON Schema that file uses).

Run with: python -I -B tests/test_recomplauncher_json.py
"""
import importlib.util
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import unittest
import zipfile

ENGINE = Path(__file__).resolve().parents[1]
REPO = ENGINE.parent
MANIFEST = REPO / "recomplauncher.json"
GAME = "{install}/HeyListen"


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


make_game = load("make_game_for_recomplauncher_json", ENGINE / "nx2" / "make_game.py")


def menu_rows():
    """The in-game menu's rows as the options file keys them (gpu/vk/vk_menu.cpp ini_key): key -> (lo, hi) or None"""
    menu = (ENGINE / "gpu" / "vk" / "vk_menu.cpp").read_text(encoding="utf-8")
    ini_key = menu.split("const char* ini_key(const Row& r) {", 1)[1].split("\n}", 1)[0]
    renamed = {  # (rows whose key is not their name)
        "Output resolution": "output_res", "Render resolution": "resolution", "Window scaling filter": "upscaling", "Upscaler": "dlss",
        "Send performance statistics": "send_performance_stats", "Send crash reports automatically": "send_crash_reports",
        "Check for updates": "update_check", "Multiplayer (experimental)": "multiplayer", "Multiplayer port": "multiplayer_port", "V-Sync": "vsync", "V-Sync mode": "vsync_mode",
        "VRR (G-Sync / FreeSync)": "vrr",
        "DLAA before the bloom": "dlss_pre_bloom",
        "Display mode": "fullscreen"}
    for key in re.findall(r'return "([a-z_0-9]+)";', ini_key):
        assert key in renamed.values(), key   # (a new special case: add it above)
    rows = {}
    for name, lo, hi in re.findall(r'\{TAB_[A-Z]+, "([^"]+)", &opts\.\w+, (-?\d+|\d+), ([^,]+),', menu):
        key = renamed.get(name, re.sub(" ", "_", name.lower()))
        rows[key] = (int(lo), int(hi) if hi.strip().lstrip("-").isdigit() else None)
    return rows


def validate(value, schema, root, where="$"):
    """The subset of JSON Schema recomplauncher.json's schema uses: type, enum, const, required, properties,
    additionalProperties, items, minItems, maxItems, uniqueItems, minimum, exclusiveMinimum, pattern, minLength,
    maxLength, propertyNames, allOf, anyOf, if/then/else, not and $ref. Returns the problems"""
    if "$ref" in schema:
        node = root
        for part in schema["$ref"].lstrip("#/").split("/"):
            node = node[part]
        return validate(value, node, root, where)
    problems = []
    kinds = {"object": dict, "array": list, "string": str, "integer": int, "boolean": bool, "number": (int, float)}
    if "type" in schema:
        ok = isinstance(value, kinds[schema["type"]]) and not (schema["type"] in ("integer", "number") and isinstance(value, bool))
        if not ok:
            return ["%s: not a %s" % (where, schema["type"])]
    if "const" in schema and value != schema["const"]:
        problems.append("%s: %r is not %r" % (where, value, schema["const"]))
    if "enum" in schema and value not in schema["enum"]:
        problems.append("%s: %r is not one of %s" % (where, value, schema["enum"]))
    if isinstance(value, str) and "pattern" in schema and not re.search(schema["pattern"], value):
        problems.append("%s: %r does not match %s" % (where, value, schema["pattern"]))
    if isinstance(value, str):
        if "minLength" in schema and len(value) < schema["minLength"]:
            problems.append("%s: shorter than %s" % (where, schema["minLength"]))
        if "maxLength" in schema and len(value) > schema["maxLength"]:
            problems.append("%s: longer than %s" % (where, schema["maxLength"]))
    if isinstance(value, (int, float)):
        if "minimum" in schema and value < schema["minimum"]:
            problems.append("%s: below %s" % (where, schema["minimum"]))
        if "exclusiveMinimum" in schema and value <= schema["exclusiveMinimum"]:
            problems.append("%s: not above %s" % (where, schema["exclusiveMinimum"]))
    if isinstance(value, dict):
        for name in schema.get("required", []):
            if name not in value:
                problems.append("%s: no %s" % (where, name))
        if "propertyNames" in schema:
            for name in value:
                problems += validate(name, schema["propertyNames"], root, "%s name %r" % (where, name))
        props = schema.get("properties", {})
        for name, item in value.items():
            if name in props:
                problems += validate(item, props[name], root, where + "." + name)
            elif schema.get("additionalProperties") is False:
                problems.append("%s: %s is not a known field" % (where, name))
            elif isinstance(schema.get("additionalProperties"), dict):
                problems += validate(item, schema["additionalProperties"], root, where + "." + name)
    if isinstance(value, list):
        if len(value) < schema.get("minItems", 0):
            problems.append("%s: fewer than %d items" % (where, schema["minItems"]))
        if "maxItems" in schema and len(value) > schema["maxItems"]:
            problems.append("%s: more than %d items" % (where, schema["maxItems"]))
        if schema.get("uniqueItems") and len({json.dumps(v, sort_keys=True) for v in value}) != len(value):
            problems.append("%s: repeated items" % where)
        if "items" in schema:
            for i, item in enumerate(value):
                problems += validate(item, schema["items"], root, "%s[%d]" % (where, i))
    if "not" in schema and not validate(value, schema["not"], root, where):
        problems.append("%s: matches a not" % where)
    if "if" in schema:
        branch = schema.get("then" if not validate(value, schema["if"], root, where) else "else")
        if branch is not None:
            problems += validate(value, branch, root, where)
    if "allOf" in schema:
        for part in schema["allOf"]:
            problems += validate(value, part, root, where)
    if "anyOf" in schema and all(validate(value, part, root, where) for part in schema["anyOf"]):
        problems.append("%s: matches none of anyOf" % where)
    return problems


class RecompLauncherJsonTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.doc = json.loads(MANIFEST.read_text(encoding="utf-8"))

    def test_the_launcher_reads_it(self):
        d = self.doc
        self.assertEqual(d["format"], 1)
        self.assertEqual(d["$schema"], "https://recomplauncher.com/schema/recomplauncher.json")
        self.assertEqual(d["name"], "HeyListen")
        self.assertEqual(d["repo"], "Sacrappy/HeyListen")
        # (a UTF-8 file with no byte order mark: the launcher shows the line and column of a JSON mistake)
        self.assertFalse(MANIFEST.read_bytes().startswith(b"\xef\xbb\xbf"))
        for level2 in ("config", "settings"):
            self.assertTrue(d[level2], level2)
        for level3 in ("prepare", "saves", "folders", "actions"):
            self.assertTrue(d[level3], level3)

    def test_validates_against_the_schema_when_it_is_at_hand(self):
        path = os.environ.get("RECOMPLAUNCHER_SCHEMA")
        if not path or not os.path.isfile(path):
            self.skipTest("RECOMPLAUNCHER_SCHEMA is not set (a copy of recomplauncher.com/schema/recomplauncher.json)")
        schema = json.loads(Path(path).read_text(encoding="utf-8"))
        self.assertEqual(validate(self.doc, schema, schema), [])

    def test_the_game_is_the_one_make_game_supports(self):
        # (the player's copy is the first input, `game`: the launcher's one way to ask for files; the old `game` field is gone)
        self.assertNotIn("game", self.doc)
        game = self.doc["inputs"][0]
        self.assertEqual((game["id"], game["role"]), ("game", "game"))
        self.assertEqual(game["check"], {"nup_build_id": make_game.BUILD_ID})
        self.assertIn(make_game.BUILD_ID, game["label"])
        # (the .nup, or its romfs and exefs: make_game.py --game takes both)
        self.assertEqual(game["formats"], [{"type": "file"}, {"type": "folder"}])

    def test_start_plays_through_the_builder(self):
        # (like Longshot's: the program that starts the game is the builder's own, so updates are looked for before each launch.
        # Windows: the setup program in the zip, which looks for a newer release and starts the game; Linux: the AppImage's AppRun)
        start = self.doc["start"]
        self.assertEqual(start["program"], ["HeyListenBuilder-Setup.exe", "HeyListen.AppImage"])
        out = self.doc["prepare"]["args"][self.doc["prepare"]["args"].index("--out") + 1]
        self.assertEqual(start["args"], ["--play", out])   # (the folder prepare builds into is the one it plays)
        # (no env: the setup tells the game not to ask again once it asked itself, and on Linux the game's own offer is the question)
        self.assertNotIn("env", start)
        # (the launcher features list was not the cause of the developer page's 0 of 6 features: it is not declared)
        self.assertNotIn("requires", self.doc)
        # (make_game.py puts the game where the setup and AppRun look: the Windows launcher layout, bin/ beside image.bin, and the Linux one)
        self.assertTrue("HeyListen.exe" in make_game.BESIDE or "hookshot" in make_game.BESIDE)   # (BESIDE is the host platform's)

    def test_the_setup_program_takes_play(self):
        setup = (ENGINE / "builder" / "setup" / "setup.c").read_text(encoding="utf-8")
        self.assertIn('L"--play"', setup)
        self.assertIn('#include "../../host/hos_update_ver.h"', setup)   # (the same version order and update_check line as the game's offer)
        play = setup[setup.index("static int play_folder("):setup.index("int WINAPI wWinMain(")]
        self.assertIn("ver_newer(look.tag, have)", play)                 # (a newer release: asked about, never installed here)
        self.assertIn("ini_update_off(ini)", play)                       # (the player's Never ask again, or the Settings row)
        self.assertIn('_wputenv_s(L"HOOKSHOT_NO_UPDATE_CHECK", L"1")', play)   # (asked here: the game does not ask again)
        # (RecompLauncher sets RECOMPLAUNCHER=1 for the program it starts and offers updates itself: neither the setup's --play nor
        # the game asks a second time, on either platform)
        self.assertIn('getenv("RECOMPLAUNCHER")', play)
        self.assertIn('!(launcher && strcmp(launcher, "0"))', play)
        offer = (ENGINE / "host" / "hos_update.c").read_text(encoding="utf-8")
        self.assertEqual(offer.count('getenv("RECOMPLAUNCHER")'), 3)   # (Windows: test and value; Linux: one read)
        self.assertIn("WaitForSingleObject(t, 4500)", play)              # (never held back by the network)
        self.assertLess(play.index("WaitForSingleObject(t, 4500)"), play.index("CreateProcessW"))
        # (no network: no question, the game starts; a folder that is not there or not built: an error and exit 1, no start)
        self.assertGreaterEqual(play.count("play_error("), 4)

    def test_the_game_takes_a_fullscreen_flag(self):
        """RecompLauncher's PR 91, first ask: a start in the display mode a launcher or a shortcut asks for. The launcher's own
        way is the settings row, which writes the menu's Fullscreen key in hookshot_options.ini (the player's saved choice); the
        flag is one run, written nowhere: it sets HOS_FULLSCREEN, which the window applies when it is made and the menu's row
        then leaves alone (vk_menu.cpp fullscreen_tick)."""
        main = (ENGINE / "host" / "hos_main.c").read_text(encoding="utf-8")
        self.assertIn('"--fullscreen"', main)
        self.assertLess(main.index('"--fullscreen"'), main.index("else if (!image) image = argv[i]"))
        # (the parse consumes the flag, before the argument that is not one becomes the image's path)
        self.assertIn('_putenv("HOS_FULLSCREEN=1")', main)   # (Windows: the window is made after the parse)
        linux = main[main.index("int prepare_shaders = 0;"):main.index("const int window =")]
        self.assertIn('setenv("HOS_FULLSCREEN", "1", 1)', linux)   # (Linux: before the display is made, on the one thread)
        for path in (ENGINE / "host" / "display.c", ENGINE / "host" / "posix" / "display_sdl.c"):
            src = path.read_text(encoding="utf-8")
            self.assertRegex(src, r'getenv\("HOS_FULLSCREEN"\).*set_fullscreen', path.name)   # (the start applies it)
        menu = (ENGINE / "gpu" / "vk" / "vk_menu.cpp").read_text(encoding="utf-8")
        tick = menu[menu.index("void fullscreen_tick()"):menu.index("void menu_option_set(")]
        self.assertIn("HOS_FULLSCREEN", tick)   # (while it is set the row leaves the window alone: the flag writes nothing)
        by_key = {k: s for s in self.doc["settings"] for k in s["choices"][0]["set"]}
        self.assertEqual([c["set"]["fullscreen"] for c in by_key["fullscreen"]["choices"]], ["0", "1", "2"])   # (the launcher's row)

    def test_the_crash_log_is_the_newest_log_of_the_declared_folder(self):
        """RecompLauncher's PR 91, second ask: the crash report reads .log files, and the game keeps them. The manifest's
        "logs" folder is where host/hos_run_logs.h puts logs/hookshot.log (this run, a hard link to hookshot_log.txt), on
        Windows and Linux (test_run_logs.py checks the making of them)."""
        self.assertEqual([f["path"] for f in self.doc["folders"]["logs"]], [GAME + "/logs"])
        (action,) = [a for a in self.doc["actions"] if a.get("open") == "logs"]
        self.assertIn("hookshot.log", action["help"])
        header = (ENGINE / "host" / "hos_run_logs.h").read_text(encoding="utf-8")
        self.assertIn('snprintf(from, sizeof from, "%s/hookshot.log", folder)', header)   # (this run's, the newest)

    def test_no_title_id_and_no_dump_hashes(self):
        """What the file does not say, on purpose. The launcher's "Checks your copy" tick is game.dumps, a CRC32 of a whole
        known copy from Redump: that is a hash of a game file, and HeyListen publishes none (game.check's build ID, the one
        build make_game.py supports, is read from the player's own copy and needs no key). A Title ID is not written either:
        the launcher's own 64-line profile in PR 91 names one, ours names the version and the build. No top-level "mods": the
        launcher's Mods tab needs a Thunderstore community or a GameBanana game with an nrm, otr or hmm loader, and ours is
        a folder of file mods the actions open."""
        text = MANIFEST.read_text(encoding="utf-8")
        self.assertNotRegex(text, r"\b0[0-9A-Fa-f]{15}\b")   # (a Title ID, like 0400486024DEC000)
        self.assertNotIn("dumps", self.doc)
        self.assertNotIn("title_id", text)
        self.assertNotIn("mods", self.doc)   # (folders.mods, the folder the action opens, is not the launcher's Mods tab)

    def test_prepare_takes_arguments_make_game_has(self):
        prepare = self.doc["prepare"]
        # (every new release builds again by itself, and only an hour without output stops the step: nothing to bump or time out)
        self.assertNotIn("version", prepare)
        self.assertNotIn("timeout", prepare)
        self.assertIn("HeyListenBuilder.exe", prepare["program"])   # (the window-less builder: HeadlessCli.cs)
        self.assertIn("HeyListen.AppImage", prepare["program"])      # (AppRun --cli: the same arguments, make_game.py)
        args = prepare["args"]
        self.assertEqual(args[0], "--cli")
        self.assertIn(GAME + "/image.bin", prepare["done"])           # (a folder the builder made counts as prepared)
        asked = [a.replace("{input:game}", "X").replace("{install}", "Y") for a in args[1:]]
        for option in prepare["options"]:
            asked += option["args"]
        old = sys.argv
        try:
            sys.argv = ["make_game.py"] + asked
            parsed = make_game.parse_args()
        finally:
            sys.argv = old
        self.assertTrue(parsed.prepare)
        self.assertEqual(parsed.game, "X")
        self.assertEqual(parsed.out, "Y/HeyListen")
        self.assertTrue(parsed.fetch_ngx_sdk and parsed.accept_nvidia_license)
        self.assertTrue(parsed.fsr and parsed.fetch_fsr_runtime and parsed.accept_amd_license)
        # (a vendor's SDK is fetched only by ticking its license)
        for option in prepare["options"]:
            self.assertRegex(option["id"], r"^[a-z0-9_]+$")
            if option["id"] in ("dlss", "fsr4"):
                self.assertTrue(option["license"]["url"].startswith("https://"), option["id"])
            else:   # (the two opt-in reports: no license, and they start OFF, which the launcher takes as ticked when "default" is left out)
                self.assertIs(option["default"], False, option["id"])
                self.assertNotIn("license", option)
        self.assertTrue(parsed.send_perf_stats and parsed.send_crash_reports)
        self.assertEqual(sorted(o["id"] for o in prepare["options"]), ["dlss", "fsr4", "send_crash_reports", "send_perf_stats"])

    def test_privacy_settings_write_the_two_opt_in_keys_off_by_default(self):
        privacy = [x for x in self.doc["settings"] if x.get("group") == "Privacy"]
        self.assertEqual([x["id"] for x in privacy], ["send_perf", "send_crash"])
        for x in privacy:
            self.assertEqual([c["label"] for c in x["choices"]], ["Off", "On"])
            (key,) = x["defaults"]
            self.assertIn(key, ("send_performance_stats", "send_crash_reports"))
            self.assertEqual(x["defaults"][key], "0")
            self.assertEqual(x.get("in", "main"), "main")
        self.assertIn("Privacy", [g["id"] for g in self.doc["groups"]])

    def test_dlss_runtime_is_the_launchers_optional_shared_input(self):
        (inp,) = [i for i in self.doc["inputs"] if i["id"] == "dlss"]   # (the other input is the player's copy)
        self.assertEqual((inp["role"], inp["shared"], inp["optional"]), ("runtime", "nvidia.dlss", True))
        self.assertEqual(inp["destination"], "HeyListen/ngx/nvngx_dlss.dll")   # (gpu/vk/vk_dlss.cpp: the game folder's ngx folder)
        src = (ENGINE / "gpu" / "vk" / "vk_dlss.cpp").read_text(encoding="utf-8")
        self.assertIn('game / L"ngx"', src)   # (runtime_dirs(game_dir()): the game folder's ngx folder first after RX_VK_DLSS_DIR)
        self.assertIn('runtime_dirs(game_dir())', src)

    def test_set_option_keys_touches_only_its_keys(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(make_game.set_option_keys(d, {"send_performance_stats": "1"}), ["send_performance_stats"])
            ini = Path(d) / "hookshot_options.ini"
            self.assertEqual(ini.read_bytes(), b"send_performance_stats=1\n")
            ini.write_bytes(b"fullscreen=1\r\nsend_crash_reports=0\r\n# note\r\nsend_crash_reports=0\r\ndlss=3")
            make_game.set_option_keys(d, {"send_crash_reports": "1", "send_performance_stats": "1"})
            self.assertEqual(ini.read_bytes(), b"fullscreen=1\r\nsend_crash_reports=1\r\n# note\r\ndlss=3\r\nsend_performance_stats=1\r\n")

    def test_license_links_are_the_ones_the_build_shows(self):
        ngx = load("ngx_sdk_for_recomplauncher_json", ENGINE / "scripts" / "ngx_sdk.py")
        ffx = load("ffx_sdk_for_recomplauncher_json", ENGINE / "scripts" / "ffx_sdk.py")
        urls = {o["id"]: o["license"]["url"] for o in self.doc["prepare"]["options"] if "license" in o}
        self.assertEqual(urls["dlss"], ngx.LICENSE_URL)
        self.assertEqual(urls["fsr4"], ffx.LICENSE_URL)

    def test_settings_are_menu_rows_with_values_the_row_takes(self):
        rows = menu_rows()
        config_ids = {c["id"] for c in self.doc["config"]}
        groups = {g["id"] for g in self.doc.get("groups", [])}
        seen_ids, seen_keys = set(), set()
        for setting in self.doc["settings"]:
            self.assertNotIn(setting["id"], seen_ids)
            seen_ids.add(setting["id"])
            self.assertIn(setting.get("in", "main"), config_ids)
            if "group" in setting:
                self.assertIn(setting["group"], groups)
            self.assertGreaterEqual(len(setting["choices"]), 2, setting["id"])
            keys = {k for c in setting["choices"] for k in c["set"]}
            self.assertEqual(len(keys), 1, setting["id"])
            (key,) = keys
            self.assertIn(key, rows, "%s: no menu row writes %s" % (setting["id"], key))
            seen_keys.add(key)
            lo, hi = rows[key]
            values = [c["set"][key] for c in setting["choices"]]
            self.assertEqual(len(set(values)), len(values), setting["id"])
            for v in values + list(setting.get("defaults", {}).values()):
                self.assertRegex(v, r"^\d+$")
                self.assertGreaterEqual(int(v), lo, setting["id"])
                if hi is not None:
                    self.assertLessEqual(int(v), hi, setting["id"])
            if key == "dlss_model":   # (no default: the game picks one for the GPU at the first run, vk_menu.cpp menu_first_run_model)
                self.assertNotIn("defaults", setting)
                continue
            self.assertEqual(set(setting["defaults"]), {key})
            self.assertIn(setting["defaults"][key], values)
        # (the main video and gameplay rows are there)
        for key in ("fullscreen", "output_res", "dlss", "resolution", "frame_generation", "frame_rate_limit", "sharpness", "ultrawide",
                    "text_speed", "upscaling", "game_speed"):
            self.assertIn(key, seen_keys)

    def test_the_upscaler_and_frame_rate_rows_have_the_menu_values(self):
        by_key = {k: s for s in self.doc["settings"] for k in s["choices"][0]["set"]}
        up = {c["set"]["dlss"]: c["label"] for c in by_key["dlss"]["choices"]}
        # (DLAA (2) and FSR 4's Native AA (5) are not choices of the Upscaler row: they are the Render resolution's native choice (7) of
        # DLSS and FSR 4; a saved dlss=2 or 5 is still read, and migrated, by the game: gpu/vk/upscaler_rows.h migrate)
        self.assertEqual(up, {"0": "The game's own", "1": "NVIDIA DLSS", "3": "AMD FSR 3.1", "4": "AMD FSR 4", "6": "Off"})
        res = {c["set"]["resolution"]: c["label"] for c in by_key["resolution"]["choices"]}
        self.assertEqual(sorted(res), ["0", "1", "2", "3", "4", "5", "6", "7"])
        self.assertIn("DLAA", res["7"])
        self.assertIn("Native AA", res["7"])
        fps = [c["label"].split()[0] for c in by_key["frame_rate_limit"]["choices"]]
        self.assertEqual(fps, ["60", "90", "120", "144", "165", "240", "Unlimited"])   # (vk_menu.cpp tx_fps_limit)
        # (the saved 0 to 5 keep their meaning: Unlimited is a new 6, in the row's range)
        self.assertEqual([c["set"]["frame_rate_limit"] for c in by_key["frame_rate_limit"]["choices"]], [str(i) for i in range(7)])
        gen = [c["set"]["frame_generation"] for c in by_key["frame_generation"]["choices"]]
        self.assertEqual(gen, [str(i) for i in range(9)])
        # (Frame generation by: the renderer's own and NVIDIA DLSS FG as saved before, AMD FSR 3.1 after them)
        by = {c["set"]["frame_generation_by"]: c["label"] for c in by_key["frame_generation_by"]["choices"]}
        self.assertEqual(sorted(by), ["0", "1", "2"])
        self.assertIn("DLSS", by["1"])
        self.assertIn("FSR 3.1", by["2"])

    def test_every_file_is_in_the_game_folder_prepare_makes(self):
        main = next(c for c in self.doc["config"] if c["id"] == "main")
        self.assertEqual(main["format"], "ini")
        self.assertEqual([f["path"] for f in main["file"]], [GAME + "/hookshot_options.ini"])
        for path in [f["path"] for f in self.doc["folders"]["game"]]:
            self.assertEqual(path, GAME)
        self.assertEqual([f["path"] for f in self.doc["folders"]["logs"]], [GAME + "/logs"])   # (host/hos_run_logs.h)
        self.assertIn("{data}/save", self.doc["saves"])   # (host/hos_main.c: RECOMPLAUNCHER_DATA is the user folder)
        for action in self.doc["actions"]:
            self.assertIn(action.get("open", action.get("clear", "").split("/")[0]), self.doc["folders"])

    def test_the_options_file_name_is_the_one_the_game_reads(self):
        self.assertIn('"hookshot_options.ini"', (ENGINE / "gpu" / "vk" / "vk_menu.cpp").read_text(encoding="utf-8"))

    def test_the_appimage_carries_it(self):
        script = (ENGINE / "scripts" / "linux" / "appimage.sh").read_text(encoding="utf-8")
        self.assertIn('cp ../recomplauncher.json "$APPDIR/recomplauncher.json"', script)
        self.assertIn("OUT=$B/HeyListen-$VERSION-Linux-x64.AppImage", script)

    def test_the_windows_zip_carries_it_at_the_top(self):
        zipper = load("make_launcher_zip_under_test", REPO / "tools" / "release" / "make_launcher_zip.py")
        self.assertEqual(zipper.asset_name("v0.4.1"), "HeyListen-v0.4.1-Windows-x64.zip")
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            release = tmp / "release"
            (release / "parts").mkdir(parents=True)

            def part(name, members):
                with zipfile.ZipFile(release / "parts" / name, "w") as z:
                    for member, data in members.items():
                        z.writestr(member, data)
                return name, (release / "parts" / name).stat().st_size

            app, app_size = part("HeyListenBuilder-app-aaaaaaaaaaaa.zip", {
                "HookshotBuilder/HeyListenBuilder.exe": b"MZ", "HookshotBuilder/HeyListenBuilder-Setup.exe": b"MZ",
                "HookshotBuilder/tools/nx2/make_game.py": b"#",
                "HookshotBuilder/tools/version.txt": b"v0.4.1\n"})
            py, py_size = part("HookshotBuilder-python-bbbbbbbbbbbb.zip", {"HookshotBuilder/tools/python/python.exe": b"MZ"})
            llvm, llvm_size = part("llvm-mingw.zip", {"llvm-mingw-20261104-ucrt-x86_64/bin/clang.exe": b"MZ"})
            base = "https://github.com/Sacrappy/HeyListen/releases/download/builder-parts/"
            (release / zipper.LIST).write_text(
                "tag v0.4.1\npart %s %d . - - %s%s\npart %s %d . - - %s%s\npart %s %d HookshotBuilder/tools "
                "llvm-mingw-20261104-ucrt-x86_64 llvm-mingw %s%s\nrun HookshotBuilder/HeyListenBuilder.exe\n"
                % ("a" * 64, app_size, base, app, "b" * 64, py_size, base, py, "c" * 64, llvm_size, base, llvm), encoding="utf-8")
            out = tmp / zipper.asset_name("v0.4.1")
            names = zipper.make_zip(str(release), "v0.4.1", str(out), fetch=lambda *a: self.fail("a part was downloaded"))
            with zipfile.ZipFile(out) as z:
                self.assertEqual(sorted(z.namelist()), sorted([
                    "recomplauncher.json", "HeyListenBuilder.exe", "HeyListenBuilder-Setup.exe", "tools/nx2/make_game.py", "tools/version.txt",
                    "tools/python/python.exe", "tools/llvm-mingw/bin/clang.exe"]))
                self.assertEqual(z.read("recomplauncher.json"), MANIFEST.read_bytes())
            self.assertEqual(sorted(names), sorted(zipfile.ZipFile(out).namelist()))
            # (the program the launcher starts, and the one it prepares with, are at the top, where the file says)
            self.assertIn(self.doc["prepare"]["program"][0], names)
            self.assertIn(self.doc["start"]["program"][0], names)


if __name__ == "__main__":
    unittest.main()
