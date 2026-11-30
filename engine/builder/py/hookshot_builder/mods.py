# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""The mod manager's core: ONE implementation that the Windows launcher (C#), the Linux launcher (Python) and the tests all use.

    python -m hookshot_builder.mods <command> --game <game folder> [...]       (from engine/builder/py)
    python -I mods.py <command> --game <game folder> [...]                     (a release ships the file as tools/modmgr/mods.py)

    list                              every mod: name, kind, on or off, order, size, the files it replaces, its manifest, conflicts
    enable <name> | disable <name>    a mod is off when its folder's name starts with - (the convention the game and the builder read)
    order <name> [<name> ...]         the load order, lowest priority first: the LAST mod that has a file wins
    remove <name>                     moves the mod to mods/.removed/ (nothing is deleted)
    install <zip or folder> [--name N] [--replace] [--off]
                                      a local archive or folder, written as if it were hostile (see SAFE INSTALL below)
    readme <name>                     the mod's read-me as plain text (the author's file, kept beside romfs and exefs)
    needs-rebuild                     true when the enabled code (exeFS) mods differ from what the game was last built with
    gb list | categories | show <id> | install <id> | updates | picture <url>
                                      GameBanana's library of this game (see GAMEBANANA below): read-only until the player picks one file

Every command prints ONE JSON object on stdout ({"ok": true, ...} or {"ok": false, "error": "..."}, exit 0 or 1) and never asks anything.

The mods folder is <game folder>/mods (HOS_MODS=<dir> when set, as the game reads it). A mod is a folder holding romfs/ or exefs/ at any depth
up to 4 (host/mods.c and nx2/exefs_mods.py read the same way). Optional mod.json beside them: name, version, author, description, page_url,
license, game_build.

ORDER. mods/mods.json ({"version": 1, "order": [names, lowest priority first], "gamebanana": {settings}, "limits": {...}}) is the manager's own state, and every
command that changes something also writes mods/load_order.txt, one enabled mod's name per line in the same order: that plain list is what the
game reads at run time (host/mods.c), so the game and the manager agree. A mod that is in neither list (a folder put there by hand) comes
BEFORE the listed ones, in the order of its name (the old rule: the name that sorts last wins). The builder's code mods do not depend on the
order: two code mods that write the same byte differently are refused (nx2/exefs_mods.py), and `list` reports that before the build.
"""
import argparse
import contextlib
import datetime
import errno
import hashlib
import html.parser
import json
import os
import re
import shutil
import stat
import sys
import threading
import time
import unicodedata
import urllib.error
import urllib.parse
import urllib.request
import zipfile

OFF_PREFIXES = ("-", "_")      # (a folder whose name starts with one of these is off; the manager writes "-")
MAX_DEPTH = 4                  # (how deep a mod may sit: the game's rule, host/mods.c)
ORDER_FILE = "mods.json"
LOAD_ORDER_FILE = "load_order.txt"
REMOVED_DIR = ".removed"
STAGING_PREFIX = ".installing-"
BUILT_RECORD = ".hookshot_code_mods_built"   # (in the game folder, written by nx2/make_game.py: what the last build applied)
STATE_FILE = ".hookshot_code_mods"           # ("on" or "off": the builder's Code mods option)

# --- limits of a safe install (module level, so that a test can lower them) -------------------------------------------------
MAX_ENTRIES = 30000            # (entries in an archive, folders included)
MAX_FILES = 20000              # (files that are installed)
MAX_FILE_BYTES = 1 << 30       # (one file: 1 GiB)
MAX_TOTAL_BYTES = 2 << 30      # (everything an archive writes: 2 GiB)
MAX_ARCHIVE_BYTES = 2 << 30    # (the archive itself: 2 GiB)
MAX_RATIO = 2000               # (an entry bigger than 1 MiB that was packed more than this many times is a bomb)
MAX_PATH_CHARS = 200           # (a path inside a mod)
MAX_COMPONENT_CHARS = 100
MAX_MODS_PER_ARCHIVE = 100
MAX_MANIFEST_BYTES = 64 * 1024
MAX_EXTRA_BYTES = 256 * 1024     # (an author's read-me, mod.json or mod.toml)
ORIGIN_FILE = ".heylisten.json"   # (the manager's record of where a mod came from, in the mod's folder; the author's mod.json is never ours)
MAX_LISTED_FILES = 2000        # (the files `list` names per mod; the count is always whole)

MODULE_NAMES = ["rtld", "main", "sdk"] + ["subsdk%d" % i for i in range(10)]
WINDOWS_PROGRAMS = (".exe", ".dll", ".bat", ".cmd", ".com", ".scr", ".msi", ".ps1", ".psm1", ".vbs", ".vbe", ".wsf", ".jar", ".lnk", ".url",
                    ".sh", ".so", ".dylib", ".app", ".cpl", ".hta", ".reg", ".appimage", ".py", ".pyc", ".js")
SWITCH_PROGRAMS = (".nro", ".nso", ".nrr", ".nca")   # (a console program: nothing here runs it; kept, with a warning)
RESERVED = {"con", "prn", "aux", "nul", "conin$", "conout$", "clock$"} | {"com%d" % i for i in range(1, 10)} | {"lpt%d" % i for i in range(1, 10)}
RESERVED |= {"com¹", "com²", "com³", "lpt¹", "lpt²", "lpt³"}
BAD_CHARS = set('<>:"|?*')


def apply_limits(state):
    """mods.json's "limits" {max_archive_bytes, max_total_bytes, max_files, max_file_bytes}: each cap is a setting (a number above 0)"""
    lim = state.get("limits")
    if isinstance(lim, dict):
        g = globals()
        for key, name in (("max_archive_bytes", "MAX_ARCHIVE_BYTES"), ("max_total_bytes", "MAX_TOTAL_BYTES"), ("max_files", "MAX_FILES"),
                          ("max_file_bytes", "MAX_FILE_BYTES")):
            if isinstance(lim.get(key), int) and not isinstance(lim.get(key), bool) and lim[key] > 0:
                g[name] = lim[key]


class ModError(Exception):
    """A refusal or a failure with a message a player can read"""


def plain_oserror(e):
    """A disk error in words a player can act on (the OS's own text is in the local language and says little)"""
    code = getattr(e, "errno", None)
    if code in (errno.ENOSPC, getattr(errno, "EDQUOT", -1)):
        return "the disk is full: free some space and try again. Nothing was installed or changed."
    if code in (errno.EACCES, errno.EPERM, errno.EROFS) or getattr(e, "winerror", None) in (5, 19):
        return "HeyListen cannot write to the mods folder (it is read-only, or this account has no permission for it). Nothing was installed or changed."
    if code in (errno.ENAMETOOLONG,) or getattr(e, "winerror", None) == 206:
        return "a file name in this mod is too long for this disk. Nothing was installed."
    return "the file system refused (%s). Nothing was installed or changed." % (getattr(e, "strerror", None) or e.__class__.__name__)


def _plain(fn):
    """A command whose disk errors reach the caller as a ModError with a plain sentence"""
    import functools

    @functools.wraps(fn)
    def run(*a, **k):
        try:
            return fn(*a, **k)
        except OSError as e:
            raise ModError(plain_oserror(e))
    return run


PROGRESS_LINES = [False]


def _stage(name):
    """With --progress: a line 'stage <name>' on stderr (download, verify, unpack), as docs/mod-manager-cli.md says"""
    if PROGRESS_LINES[0]:
        sys.stderr.write("stage %s" % name + chr(10))
        sys.stderr.flush()


BUSY = "another install is already running in this game folder: wait for it to finish (or cancel it), then try again."
_lock_guard = threading.Lock()
_lock_owner = [None]


@contextlib.contextmanager
def install_lock(root, wait=False):
    """One install at a time per game folder: a second one is refused at once with BUSY, never queued behind the first. The lock is an OS file
    lock on a file in the user's temp folder named after the mods folder (so a process that is killed, as the launcher's Cancel does, gives it up) and a thread lock for the callers in
    one process (the Linux page). The same thread may take it again (gb_install calls install)"""
    me = threading.get_ident()
    if _lock_owner[0] == me:
        yield
        return
    if not _lock_guard.acquire(blocking=False):
        raise ModError(BUSY)
    fh = None
    try:
        try:
            import tempfile
            key = hashlib.sha1(os.path.abspath(root).lower().encode("utf-8")).hexdigest()[:16]
            fh = open(os.path.join(tempfile.gettempdir(), "heylisten-mods-%s.lock" % key), "a+b")   # (not in the game folder: nothing to clean up there)
        except OSError as e:
            raise ModError(plain_oserror(e))
        try:
            if os.name == "nt":
                import msvcrt
                fh.seek(0)
                msvcrt.locking(fh.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl
                fcntl.flock(fh, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            raise ModError(BUSY)
        _lock_owner[0] = me
        try:
            yield
        finally:
            _lock_owner[0] = None
    finally:
        if fh is not None:
            fh.close()      # (closing releases the OS lock)
        _lock_guard.release()


# --- the folders -------------------------------------------------------------------------------------------------------------

def mods_root(game):
    return os.environ.get("HOS_MODS") or os.path.join(game, "mods")


def _is_link(path):
    try:
        st = os.lstat(path)
    except OSError:
        return False
    if stat.S_ISLNK(st.st_mode):
        return True
    return bool(getattr(st, "st_file_attributes", 0) & 0x400)   # (a Windows junction or other reparse point)


def _base(component):
    """A folder's name without the off prefix"""
    return component[1:] if component.startswith(OFF_PREFIXES) else component


def find_mods(root):
    """[{folder, path, name, off_self, off_parent}] the mods of a folder: the same finding as host/mods.c and nx2/exefs_mods.py. name is the
    folder's relative path with '/' and without the off prefix of its last part. An ancestor folder with an off prefix turns its mods off"""
    found = []
    if root and os.path.isdir(root):
        _scan_top(root, found)
    return found


def _scan_top(root, found):
    try:
        names = sorted(os.listdir(root))
    except OSError:
        return
    for n in names:
        p = os.path.join(root, n)
        if n.startswith(".") or not os.path.isdir(p) or _is_link(p):
            continue
        _scan_sub(root, n, 1, False, found)


def _scan_sub(root, rel, depth, off_parent, found):
    """rel (a folder at this depth): a mod, or a folder to look into. off_parent: an ancestor's name starts with an off prefix"""
    d = os.path.join(root, rel)
    if os.path.isdir(os.path.join(d, "romfs")) or os.path.isdir(os.path.join(d, "exefs")):
        comps = rel.replace(os.sep, "/").split("/")
        found.append({"folder": "/".join(comps), "path": d, "name": "/".join(comps[:-1] + [_base(comps[-1])]),
                      "off_self": comps[-1].startswith(OFF_PREFIXES), "off_parent": off_parent})
        return
    if depth >= MAX_DEPTH:
        return
    last = rel.replace(os.sep, "/").split("/")[-1]
    try:
        names = sorted(os.listdir(d))
    except OSError:
        return
    for n in names:
        p = os.path.join(d, n)
        if n.startswith(".") or not os.path.isdir(p) or _is_link(p):
            continue
        _scan_sub(root, os.path.join(rel, n), depth + 1, off_parent or last.startswith(OFF_PREFIXES), found)


def _read_json(path):
    try:
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def _write_atomic(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    os.replace(tmp, path)


def read_state(root):
    st = _read_json(os.path.join(root, ORDER_FILE))
    order = st.get("order")
    st["order"] = [n for n in order if isinstance(n, str)] if isinstance(order, list) else []
    return st


def effective_order(names, saved):
    """The mod names (all of them) lowest priority first: the ones the order list does not know, by name (case ignored), then the listed ones"""
    known = set(names)
    listed = []
    for n in saved:
        if n in known and n not in listed:
            listed.append(n)
    rest = sorted((n for n in names if n not in listed), key=lambda n: n.lower())
    return rest + listed


def _write_state(root, mods, order, extra=None):
    """mods.json (the manager's) and load_order.txt (what the game reads: the enabled mods, lowest priority first)"""
    st = read_state(root)
    st.update(extra or {})
    st["version"] = 1
    st["order"] = order
    _write_atomic(os.path.join(root, ORDER_FILE), json.dumps(st, indent=1, ensure_ascii=False) + "\n")
    on = {m["name"] for m in mods if m["enabled"]}
    lines = ["# Written by the mod manager: the mods that are on, the LAST one wins when two have the same file.",
             "# A mod this list does not name comes before them, in the order of its name."]
    lines += [n for n in order if n in on]
    _write_atomic(os.path.join(root, LOAD_ORDER_FILE), "\n".join(lines) + "\n")


# --- reading a mod -----------------------------------------------------------------------------------------------------------

def _clip(v, n):
    return v.strip()[:n] if isinstance(v, str) else ""


def read_manifest(folder):
    """(what the AUTHOR's mod.json (else mod.toml) says, sanitised, for display only, or None; a problem text or ""). Never the manager's record"""
    out, problem = _read_mod_json(folder)
    if not out:
        p = os.path.join(folder, "mod.toml")
        if os.path.isfile(p) and not _is_link(p):
            try:
                with open(p, "rb") as f:
                    t = parse_toml_display(f.read(MAX_EXTRA_BYTES).decode("utf-8", "replace"))
            except OSError:
                t = {}
            if t:
                out = {k: t[k] for k in ("name", "version", "license") if k in t}
                if t.get("authors"):
                    out["author"] = ", ".join(t["authors"])[:100]
                if t.get("requires"):
                    out["requires"] = t["requires"]
    return (out or None), problem


def read_origin(folder):
    """The manager's own record in a mod's folder (.heylisten.json): where it came from. Only GameBanana installs have one; None otherwise"""
    p = os.path.join(folder, ORIGIN_FILE)
    if not os.path.isfile(p) or _is_link(p):
        return None
    d = _read_json(p)
    if d.get("source") != "gamebanana":
        return None
    out = {"source": "gamebanana"}
    for k in ("mod_id", "file_id", "file_date"):
        if isinstance(d.get(k), int) and not isinstance(d.get(k), bool):
            out[k] = d[k]
    for k, cap in (("name", 100), ("version", 40), ("author", 100), ("license", 1000), ("md5", 32), ("page_url", 500), ("label", 100), ("file_name", 200)):
        if isinstance(d.get(k), str):
            out[k] = _clip(d[k], cap)
    if "page_url" in out and not out["page_url"].startswith("https://"):
        del out["page_url"]
    return out


def find_readme(folder):
    """The file name of a mod's read-me (beside romfs and exefs), or ''"""
    try:
        for n in sorted(os.listdir(folder)):
            if _is_extra(n) and n.lower() not in ("mod.json", "mod.toml") and os.path.isfile(os.path.join(folder, n)) and not _is_link(os.path.join(folder, n)):
                return n
    except OSError:
        pass
    return ""


def cmd_readme(game, name):
    rows, _c, _r = inspect_mods(game)
    r = _find(rows, name)
    fn = find_readme(r["_path"])
    if not fn:
        raise ModError("this mod has no read-me")
    with open(os.path.join(r["_path"], fn), "rb") as f:
        raw = f.read(MAX_EXTRA_BYTES)
    text = raw.decode("utf-8", "replace")
    text = "".join(c for c in text if c in "\n\t" or (ord(c) >= 32 and unicodedata.category(c) not in ("Cc", "Cf", "Cs", "Co")))
    return {"ok": True, "name": r["name"], "file": fn, "text": text[:20000]}


def _read_mod_json(folder):
    """(the sanitised mod.json or None, a problem text or "")"""
    p = os.path.join(folder, "mod.json")
    if not os.path.isfile(p) or _is_link(p):
        return None, ""
    try:
        if os.path.getsize(p) > MAX_MANIFEST_BYTES:
            return None, "mod.json is bigger than %d KB: ignored" % (MAX_MANIFEST_BYTES // 1024)
        with open(p, encoding="utf-8-sig") as f:
            data = json.load(f)
    except (OSError, ValueError) as e:
        return None, "mod.json is not readable (%s): ignored" % e
    if not isinstance(data, dict):
        return None, "mod.json is not a JSON object: ignored"
    out = {}
    for key, alias, cap in (("name", (), 100), ("version", (), 40), ("author", (), 100), ("description", (), 2000),
                            ("license", ("licence",), 1000)):
        for k in (key,) + alias:
            if k in data and isinstance(data[k], str) and data[k].strip():
                out[key] = _clip(data[k], cap)
                break
    for k in ("page_url", "page", "url"):
        if isinstance(data.get(k), str) and re.match(r"https?://", data[k].strip(), re.I):
            out["page_url"] = _clip(data[k], 500)
            break
    gb = data.get("game_build", data.get("game_builds"))
    if isinstance(gb, str) and gb.strip():
        out["game_build"] = [_clip(gb, 80)]
    elif isinstance(gb, list):
        out["game_build"] = [_clip(x, 80) for x in gb if isinstance(x, str) and x.strip()][:20]
    return out, ""


def _walk_files(d):
    """[(relative path with '/', size)] of the regular files under d (links are left out, as the game does)"""
    out = []
    stack = [(d, "")]
    while stack:
        cur, rel = stack.pop()
        try:
            with os.scandir(cur) as it:
                entries = sorted(it, key=lambda e: e.name)
        except OSError:
            continue
        for e in entries:
            r = rel + e.name if not rel else rel + "/" + e.name
            try:
                if e.is_symlink() or _is_link(e.path):
                    continue
                if e.is_dir(follow_symlinks=False):
                    stack.append((e.path, r))
                elif e.is_file(follow_symlinks=False):
                    out.append((r, e.stat(follow_symlinks=False).st_size))
            except OSError:
                continue
    return out


def code_patch_files(folder):
    """[(file name, path)] of the exefs patches of a mod folder (.ips, .pchtxt), by name; and the other files of its exefs"""
    d = os.path.join(folder, "exefs")
    patches, others = [], []
    if os.path.isdir(d) and not _is_link(d):
        for n in sorted(os.listdir(d), key=str.lower):
            p = os.path.join(d, n)
            if not os.path.isfile(p) or _is_link(p):
                continue
            if n.lower().endswith((".ips", ".pchtxt")):
                patches.append((n, p))
            else:
                others.append(n)
    return patches, others


def fingerprint(folder):
    """What a build of the code mod depends on: the SHA-256 of its patch files' names and bytes (nx2/exefs_mods.py writes the same)"""
    patches, others = code_patch_files(folder)
    h = hashlib.sha256()
    for n, p in patches:
        with open(p, "rb") as f:
            data = f.read()
        h.update(n.lower().encode("utf-8") + b"\0" + hashlib.sha256(data).digest())
    for n in others:                 # (an added module, subsdk1..9: changing it changes the build)
        if is_added_module_name(n):
            with open(os.path.join(folder, "exefs", n), "rb") as f:
                h.update(n.lower().encode("utf-8") + b"\0" + hashlib.sha256(f.read()).digest())
    return h.hexdigest() if patches else ""


def _subsdk_module():
    """nx2/subsdk_mods.py (the verdict on a mod's added code modules), loaded as a FILE from the source tree (builder/py/hookshot_builder/../../../nx2)
    or a release (tools/modmgr/../nx2); None when it is not there or cannot be loaded. The nx2 folder is put on the import path: the module reads
    the mod's patches with nx2/exefs_mods.py"""
    if "hookshot_subsdk_mods" in sys.modules:
        return sys.modules["hookshot_subsdk_mods"]
    here = os.path.dirname(os.path.abspath(__file__))
    for rel in (("..", "nx2"), ("..", "..", "..", "nx2")):
        d = os.path.normpath(os.path.join(here, *rel))
        p = os.path.join(d, "subsdk_mods.py")
        if os.path.isfile(p) and os.path.isfile(os.path.join(d, "exefs_mods.py")):
            import importlib.util
            try:
                if d not in sys.path:
                    sys.path.insert(0, d)
                spec = importlib.util.spec_from_file_location("hookshot_subsdk_mods", p)
                mod = importlib.util.module_from_spec(spec)
                spec.loader.exec_module(mod)
            except Exception:       # (a file that does not load: the old refusal speaks)
                return None
            sys.modules["hookshot_subsdk_mods"] = mod
            return mod
    return None


UNCHECKED = ("cannot be checked here: the game folder keeps no copy of the game's code; install it and the builder will check it at the rebuild")
NO_CHECKER = "this mod adds a code module (%s); HeyListen runs a recompiled game and cannot load it."


def module_verdict(game, mod_folder):
    """How a mod with exefs/subsdk* stands: ("supported" | "unsupported" | "unchecked" | "unavailable", a sentence). The game folder's
    .hookshot_exefs is the exefs the game was built from: the check reads the module and the patch against it and never runs anything"""
    sm = _subsdk_module()
    if sm is None:
        return "unavailable", ""
    exefs = os.path.join(game, ".hookshot_exefs")
    if not os.path.isdir(exefs):
        return "unchecked", UNCHECKED
    try:
        v = sm.verdict(mod_folder, exefs)
    except Exception as e:      # (the verdict does not raise on a bad file; anything else is a refusal, never a crash)
        return "unsupported", "not supported: the module could not be checked (%s)" % type(e).__name__
    return ("supported" if v.get("supported") else "unsupported"), str(v.get("reason", ""))


def _reason(text):
    """The verdict's reason without its 'not supported: ' lead, for a sentence of ours"""
    t = text[len("not supported: "):] if text.startswith("not supported: ") else text
    return t or "it was not accepted"


def is_added_module_name(name):
    low = name.lower()
    return low.startswith("subsdk") and low in MODULE_NAMES


def _nx2_module():
    """nx2/exefs_mods.py, when it can be found (the source tree or a release's tools folder): its readers of .ips and .pchtxt"""
    here = os.path.dirname(os.path.abspath(__file__))
    for rel in (("..", "nx2"), ("..", "..", "..", "nx2"), ("..", "..", "nx2")):
        p = os.path.normpath(os.path.join(here, *rel, "exefs_mods.py"))
        if os.path.isfile(p):
            import importlib.util
            spec = importlib.util.spec_from_file_location("hookshot_exefs_mods", p)
            mod = importlib.util.module_from_spec(spec)
            sys.modules.setdefault("hookshot_exefs_mods", mod)
            spec.loader.exec_module(mod)
            return mod
    return None


def inspect_mods(game):
    """The whole picture of a game folder's mods: [mod rows in load order], the conflicts, and the folders' paths"""
    root = mods_root(game)
    found = find_mods(root)
    state = read_state(root)
    by_name = {}
    for m in found:
        by_name.setdefault(m["name"], []).append(m)
    names = list(by_name)
    order = effective_order(names, state["order"])
    rows = []
    for m in found:
        enabled = not m["off_self"] and not m["off_parent"]
        files = _walk_files(m["path"])
        romfs = [(r[len("romfs/"):], s) for r, s in files if r.startswith("romfs/")]
        exefs = [(r[len("exefs/"):], s) for r, s in files if r.startswith("exefs/")]
        patches, others = code_patch_files(m["path"])
        kind = "both" if (os.path.isdir(os.path.join(m["path"], "romfs")) and os.path.isdir(os.path.join(m["path"], "exefs"))) else \
            ("exefs" if os.path.isdir(os.path.join(m["path"], "exefs")) else "romfs")
        manifest, problem = read_manifest(m["path"])
        warnings = [problem] if problem else []
        if len(by_name[m["name"]]) > 1:
            warnings.append("another mod folder has the same name (%s): rename one of them" % ", ".join(x["folder"] for x in by_name[m["name"]]))
        if m["off_parent"] and not m["off_self"]:
            warnings.append("a folder above it is off, which turns it off: the manager cannot switch it alone")
        code_module, code_note = "none", ""
        added = [n for n in others if is_added_module_name(n)]
        if added:
            code_module, code_note = module_verdict(game, m["path"])
            if code_module == "unavailable":
                code_module, code_note = "unsupported", NO_CHECKER % ", ".join(added)
            warnings.append(("adds a code module of the supported kind: %s" % code_note) if code_module == "supported" else
                            (code_note if code_module == "unchecked" else "adds a code module that cannot be built into the game: %s" % _reason(code_note)))
        for n in others:
            low = n.lower()
            if low in MODULE_NAMES and not is_added_module_name(n):
                warnings.append("exefs/%s is a program that hooks the game while it runs: a recompiled game cannot run it, the builder lists it "
                                "as NOT USED" % n)
            elif is_added_module_name(n):
                pass       # (said once, above, with the verdict)
            elif low == "main.npdm":
                warnings.append("exefs/main.npdm is not read by the recompiled game")
            else:
                warnings.append("exefs/%s is not a code patch (.ips or .pchtxt): not used" % n)
        rows.append({
            "name": m["name"], "title": "", "folder": m["folder"], "kind": kind, "enabled": enabled, "locked": bool(m["off_parent"]),
            "order": 0, "size": sum(s for _, s in files), "files": len(files),
            "replaces": [r for r, _ in romfs[:MAX_LISTED_FILES]], "replaces_total": len(romfs),
            "code_patches": [n for n, _ in patches], "manifest": manifest, "origin": read_origin(m["path"]), "readme": find_readme(m["path"]),
            "code_module": code_module, "code_module_note": code_note,
            "warnings": warnings, "conflicts": [],
            "_path": m["path"], "_romfs": [r for r, _ in romfs],
        })
    pos = {n: i + 1 for i, n in enumerate(order)}
    rows.sort(key=lambda r: (pos[r["name"]], r["folder"]))
    for r in rows:
        r["order"] = pos[r["name"]]
        r["title"] = _label((r["manifest"] or {}).get("name") or (r["origin"] or {}).get("name") or r["name"], r["name"], 100)
    conflicts = []
    # RomFS: two enabled mods with the same file (the game's key: lower case, '/'); the one later in the order wins
    owners = {}
    for r in rows:
        if not r["enabled"] or r["kind"] == "exefs":
            continue
        for rel in r["_romfs"]:
            owners.setdefault(rel.lower(), []).append((r["name"], rel))
    per_pair = {}
    for key, who in owners.items():
        names_ = []
        for n, _ in who:
            if n not in names_:
                names_.append(n)
        if len(names_) > 1:
            per_pair.setdefault(tuple(names_), []).append(who[0][1])
    for names_, rels in sorted(per_pair.items()):
        conflicts.append({"type": "romfs", "mods": list(names_), "winner": names_[-1], "files": rels[:50], "count": len(rels),
                          "text": "%d file(s) are in %s: %s wins (the later one in the order), for example %s" %
                                  (len(rels), " and ".join(names_), names_[-1], rels[0])})
    # code: two enabled mods that write the same byte of the same module differently (the builder refuses that)
    conflicts += _code_conflicts([r for r in rows if r["enabled"] and r["code_patches"]], warn=lambda r, t: r["warnings"].append(t))
    for c in conflicts:
        for n in c["mods"]:
            for r in rows:
                if r["name"] == n:
                    r["conflicts"].append(c["text"])
    return rows, conflicts, root


def _code_conflicts(rows, warn):
    out = []
    nx2 = _nx2_module() if rows else None
    if not rows:
        return out
    if nx2 is None:
        for r in rows:
            warn(r, "the code patches could not be compared (nx2/exefs_mods.py was not found)")
        return out
    seen = {}   # (build id, offset) -> (value, mod name)
    found = {}  # (mod a, mod b) -> [build id, first offset, count]
    for r in rows:
        for n, p in [(n, os.path.join(r["_path"], "exefs", n)) for n in r["code_patches"]]:
            kind = "ips" if n.lower().endswith(".ips") else "pchtxt"
            try:
                bid, recs, _notes = nx2.read_patch(n, p, kind)
            except (nx2.PatchError, OSError, ValueError) as e:
                warn(r, "exefs/%s cannot be read: %s (the build stops until the mod is off)" % (n, e))
                continue
            own = {}
            for off, value in recs:
                for i, b in enumerate(value):
                    own[off + i] = b
            for off, b in own.items():
                old = seen.get((bid, off))
                if old and old[1] != r["name"] and old[0] != b:
                    key = (old[1], r["name"])
                    f = found.setdefault(key, [bid, off, 0])
                    f[2] += 1
                if not old or old[1] == r["name"]:
                    seen[(bid, off)] = (b, r["name"])
    for (a, b), (bid, off, count) in sorted(found.items()):
        out.append({"type": "code", "mods": [a, b], "winner": None, "build_id": bid[:16], "offset": off, "count": count,
                    "text": "%s and %s write %d byte(s) of the same module differently (the first at offset 0x%x): the build is refused "
                            "until one of them is off" % (a, b, count, off)})
    return out


def _public(row):
    return {k: v for k, v in row.items() if not k.startswith("_")}


# --- needs-rebuild -----------------------------------------------------------------------------------------------------------

def read_built(game):
    """{mod name: fingerprint} the last build applied, or None when the folder has no record (a build older than the manager)"""
    p = os.path.join(game, BUILT_RECORD)
    if not os.path.isfile(p):
        return None
    data = _read_json(p)
    cm = data.get("code_mods")
    return {k: str(v) for k, v in cm.items()} if isinstance(cm, dict) else None


def needs_rebuild(game, rows=None):
    if rows is None:
        rows = inspect_mods(game)[0]
    want = {}
    for r in rows:
        if r["enabled"] and r["code_patches"]:
            want[r["name"]] = fingerprint(r["_path"])
    built = read_built(game)
    option_on = False
    try:
        with open(os.path.join(game, STATE_FILE)) as f:
            option_on = f.read().strip() == "on"
    except OSError:
        pass
    added, removed, changed, reason = [], [], [], ""
    if option_on and built is None:
        # (built with the option on by a build older than the record: what it applied is not known)
        need, reason = True, "this game was built before the manager kept a record of its code mods"
    else:
        applied = built if (option_on and built is not None) else {}   # (the option off: nothing was applied, whatever the record says)
        added = sorted(n for n in want if n not in applied)
        removed = sorted(n for n in applied if n not in want)
        changed = sorted(n for n in want if n in applied and applied[n] != want[n])
        need = bool(added or removed or changed)
        if need:
            reason = ("code mods are on in the manager but the game was built without them" if not option_on and want
                      else "the code mods differ from the ones the game was built with")
    return {"needs_rebuild": need, "reason": reason, "added": added, "removed": removed, "changed": changed,
            "code_mods": "on" if want else "off", "enabled_code_mods": sorted(want)}


# --- the commands that change something ----------------------------------------------------------------------------------------

def _find(rows, name):
    hits = [r for r in rows if r["name"] == name or r["folder"] == name]
    if not hits:
        raise ModError("no mod is named %r" % name)
    if len(hits) > 1:
        raise ModError("two mod folders have the name %r: rename one of them first" % name)
    return hits[0]


def _rewrite_state(game, extra=None, order=None):
    rows, _c, root = inspect_mods(game)
    names = []
    for r in rows:
        if r["name"] not in names:
            names.append(r["name"])
    if order is None:
        order = [r["name"] for r in sorted({r["name"]: r for r in rows}.values(), key=lambda r: r["order"])]
    _write_state(root, rows, order, extra)
    return rows


def cmd_list(game):
    rows, conflicts, root = inspect_mods(game)
    rb = needs_rebuild(game, rows)
    return {"ok": True, "game": game, "mods_folder": root, "mods": [_public(r) for r in rows], "conflicts": conflicts,
            "needs_rebuild": rb["needs_rebuild"], "rebuild": rb}


def romfs_state_id(game):
    """A short text that changes when what the game READS at its start changes: which mods are on, their order, and their RomFS files (name, size,
    modification time). The menu keeps the one from the game's start and compares (status --since)"""
    root = mods_root(game)
    found = find_mods(root)
    order = effective_order(sorted({m["name"] for m in found}), read_state(root)["order"])
    pos = {n: i for i, n in enumerate(order)}
    h = hashlib.sha256()
    on = [m for m in found if not m["off_self"] and not m["off_parent"] and os.path.isdir(os.path.join(m["path"], "romfs"))]
    for m in sorted(on, key=lambda m: (pos[m["name"]], m["folder"])):
        h.update(("mod " + m["name"].lower() + chr(10)).encode("utf-8"))
        stack = [(os.path.join(m["path"], "romfs"), "")]
        files = []
        while stack:
            cur, rel = stack.pop()
            try:
                with os.scandir(cur) as it:
                    for e in it:
                        if e.is_symlink():
                            continue
                        r = (rel + "/" + e.name) if rel else e.name
                        if e.is_dir(follow_symlinks=False):
                            stack.append((e.path, r))
                        elif e.is_file(follow_symlinks=False):
                            st = e.stat(follow_symlinks=False)
                            files.append("%s %d %d" % (r.lower(), st.st_size, st.st_mtime_ns))
            except OSError:
                continue
        for line in sorted(files):
            h.update((line + chr(10)).encode("utf-8"))
    return h.hexdigest()[:16]


def cmd_state_id(game):
    return {"ok": True, "state_id": romfs_state_id(game)}


def cmd_status(game, since=None):
    """The Installed view in one answer: list + rebuild + the game-changed inputs (see docs/mod-manager-cli.md)"""
    _clean_idle(game, None)
    res = cmd_list(game)
    sid = romfs_state_id(game)
    res["state_id"] = sid
    res["changed_since"] = None if not since else (since != sid)
    res["counts"] = {"mods": len(res["mods"]), "enabled": sum(1 for m in res["mods"] if m["enabled"]), "conflicts": len(res["conflicts"])}
    res["gb_installed"] = sorted(installed_gb(game))
    return res


def _toggle(game, name, on):
    rows, _c, root = inspect_mods(game)
    r = _find(rows, name)
    if r["locked"]:
        raise ModError("%s sits inside a folder that is off: switch that folder, or move the mod out of it" % name)
    if r["enabled"] == on:
        return {"ok": True, "name": r["name"], "enabled": on, "changed": False}
    parent, last = os.path.split(r["_path"])
    new_last = _base(last) if on else "-" + last
    target = os.path.join(parent, new_last)
    if os.path.lexists(target):
        raise ModError("cannot rename the folder: %s already exists" % new_last)
    os.rename(r["_path"], target)
    _rewrite_state(game)
    rb = needs_rebuild(game)
    return {"ok": True, "name": r["name"], "enabled": on, "changed": True, "needs_rebuild": rb["needs_rebuild"]}


@_plain
def cmd_enable(game, name):
    return _toggle(game, name, True)


@_plain
def cmd_disable(game, name):
    return _toggle(game, name, False)


@_plain
def cmd_order(game, names):
    rows, _c, root = inspect_mods(game)
    have = []
    for r in rows:
        if r["name"] not in have:
            have.append(r["name"])
    for n in names:
        if n not in have:
            raise ModError("no mod is named %r" % n)
    if len(set(names)) != len(names):
        raise ModError("a mod is named twice")
    # (the names given are put in that order, as the last of the list; the others keep their place before them)
    current = effective_order(have, read_state(root)["order"])
    order = [n for n in current if n not in names] + list(names)
    _rewrite_state(game, order=order)
    return {"ok": True, "order": order}


@_plain
def cmd_move(game, name, delta):
    """One step up (delta -1: lower priority) or down in the order: what the launchers' arrows do"""
    rows, _c, root = inspect_mods(game)
    have = []
    for r in rows:
        if r["name"] not in have:
            have.append(r["name"])
    if name not in have:
        raise ModError("no mod is named %r" % name)
    order = effective_order(have, read_state(root)["order"])
    i = order.index(name)
    j = i + delta
    if 0 <= j < len(order):
        order[i], order[j] = order[j], order[i]
    _rewrite_state(game, order=order)
    return {"ok": True, "order": order}


def _unique_removed(root, flat):
    rd = os.path.join(root, REMOVED_DIR)
    os.makedirs(rd, exist_ok=True)
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    cand = os.path.join(rd, "%s-%s" % (flat, stamp))
    n = 1
    while os.path.lexists(cand):
        n += 1
        cand = os.path.join(rd, "%s-%s-%d" % (flat, stamp, n))
    return cand


@_plain
def cmd_remove(game, name):
    rows, _c, root = inspect_mods(game)
    r = _find(rows, name)
    dest = _unique_removed(root, r["name"].replace("/", "__"))
    os.rename(r["_path"], dest)
    _rewrite_state(game)
    return {"ok": True, "name": r["name"], "moved_to": dest, "note": "nothing was deleted: the folder is in mods/.removed, put it back to undo"}


# --- SAFE INSTALL ------------------------------------------------------------------------------------------------------------

class Entry:
    """One thing in an archive or a folder: name (as the source spells it), kind "file" or "dir", size, how to read it"""
    def __init__(self, name, kind, size, opener, packed=0):
        self.name, self.kind, self.size, self.opener, self.packed = name, kind, size, opener, packed


def _check_component(c, full):
    if c in ("", ".."):
        raise ModError("%r: a path with an empty or '..' part" % full)
    if len(c) > MAX_COMPONENT_CHARS:
        raise ModError("%r: a name longer than %d characters" % (full, MAX_COMPONENT_CHARS))
    for ch in c:
        if ch in BAD_CHARS or ord(ch) < 32 or ord(ch) == 127 or unicodedata.category(ch) in ("Cc", "Cf", "Cs", "Co", "Cn"):
            raise ModError("%r: a character that is not allowed in a file name" % full)
    if c[-1] in ". ":
        raise ModError("%r: a name ending with a dot or a space" % full)
    stem = c.split(".")[0].rstrip(" ").lower()
    if stem in RESERVED:
        raise ModError("%r: a name Windows keeps for a device (%s)" % (full, stem))


def safe_parts(name):
    """The parts of an archive path, or ModError: no absolute path, drive, '..', device name, stream, control character or empty part"""
    if "\x00" in name:
        raise ModError("a path with a NUL character")
    p = name.replace("\\", "/")
    if p.startswith("/") or (len(p) >= 2 and p[1] == ":") or p.startswith("//"):
        raise ModError("%r: an absolute path or a drive" % name)
    if p.endswith("/"):
        p = p[:-1]
    parts = [c for c in p.split("/")]
    out = []
    for c in parts:
        if c == ".":
            continue
        _check_component(c, name)
        out.append(c)
    if not out:
        raise ModError("%r: an empty path" % name)
    if len("/".join(out)) > MAX_PATH_CHARS:
        raise ModError("%r: a path longer than %d characters" % (name, MAX_PATH_CHARS))
    return out


def valid_mod_name(name):
    """A mod's folder name, or ModError. No leading - _ . (those mean off or hidden), no separators, not a device name"""
    if not isinstance(name, str) or not name.strip():
        raise ModError("a mod needs a name")
    if name != name.strip() or len(name) > 64:
        raise ModError("%r: a mod name is at most 64 characters, without spaces at its ends" % name)
    if "/" in name or "\\" in name:
        raise ModError("%r: a mod's name cannot hold a slash" % name)
    if name[0] in "-_." or name.lower() in (ORDER_FILE, LOAD_ORDER_FILE):
        raise ModError("%r: a mod's name cannot start with - _ or . (those mean off or hidden), or be a file the manager keeps" % name)
    _check_component(name, name)
    return name


def _suggest_name(text):
    n = re.sub(r"[^\w .()+,'!#@~\[\]-]", "_", text, flags=re.UNICODE).strip(" .-_")[:64].strip(" .-_")
    return n or "mod"


def zip_entries(path):
    """The entries of a zip, with every header check that does not need the data (links, devices, passwords, methods, bombs)"""
    try:
        z = zipfile.ZipFile(path)
    except (zipfile.BadZipFile, OSError, ValueError) as e:
        raise ModError("%s is not a readable zip archive (%s)" % (os.path.basename(path) if isinstance(path, str) else "the download", e))
    infos = z.infolist()
    if len(infos) > MAX_ENTRIES:
        raise ModError("the archive has %d entries (the limit is %d)" % (len(infos), MAX_ENTRIES))
    out = []
    for zi in infos:
        mode = (zi.external_attr >> 16) & 0xFFFF
        is_dir = zi.filename.endswith(("/", "\\")) or stat.S_ISDIR(mode)
        if mode and not is_dir and stat.S_IFMT(mode) not in (0, stat.S_IFREG):
            raise ModError("%r is a %s, not a plain file: archives with links or devices are refused" %
                           (zi.filename, "link" if stat.S_ISLNK(mode) else "special file"))
        if zi.create_system == 0 and (zi.external_attr & 0x400):
            raise ModError("%r is a link (a reparse point): archives with links are refused" % zi.filename)
        if zi.flag_bits & 0x1:
            raise ModError("%r is password protected: an archive that needs a password is refused" % zi.filename)
        if zi.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
            raise ModError("%r uses a compression method that is not accepted (only stored and deflate)" % zi.filename)
        if not is_dir and zi.file_size > (1 << 20) and zi.compress_size and zi.file_size / zi.compress_size > MAX_RATIO:
            raise ModError("%r is packed %dx smaller: that is how a zip bomb looks, refused" % (zi.filename, zi.file_size // zi.compress_size))
        out.append(Entry(zi.filename, "dir" if is_dir else "file", zi.file_size, (lambda zi=zi: z.open(zi)), zi.compress_size))
    return out, z


def folder_entries(path):
    """The entries of a folder, the same shape. A link or a device is refused"""
    out = []
    root = os.path.abspath(path)
    count = 0
    for d, dirs, files in os.walk(root, followlinks=False):
        for n in sorted(dirs):
            p = os.path.join(d, n)
            if _is_link(p):
                raise ModError("%s is a link: folders with links are refused" % os.path.relpath(p, root))
            out.append(Entry(os.path.relpath(p, root).replace(os.sep, "/") + "/", "dir", 0, None))
        for n in sorted(files):
            p = os.path.join(d, n)
            st = os.lstat(p)
            if _is_link(p) or not stat.S_ISREG(st.st_mode):
                raise ModError("%s is a link or a special file: folders with those are refused" % os.path.relpath(p, root))
            out.append(Entry(os.path.relpath(p, root).replace(os.sep, "/"), "file", st.st_size, (lambda p=p: open(p, "rb"))))
        count = len(out)
        if count > MAX_ENTRIES:
            raise ModError("the folder has more than %d entries" % MAX_ENTRIES)
    return out


def _is_extra(name):
    """A file the author keeps beside romfs and exefs that stays with the mod: mod.json, mod.toml, a read-me"""
    low = name.lower()
    if low in ("mod.json", "mod.toml"):
        return True
    stem, dot, ext = low.rpartition(".")
    if not dot:
        stem, ext = low, ""
    return stem.replace(" ", "").replace("_", "").replace("-", "") in ("readme", "readmefirst") and ext in ("", "txt", "md")


def parse_toml_display(text):
    """The display fields of an author's mod.toml (name, version, authors, license, requires) as short plain strings. Untrusted text: tomllib
    when this Python has it, else a guarded line reader; any failure gives {}"""
    out = {}
    try:
        try:
            import tomllib
            data = tomllib.loads(text)
        except ImportError:
            data = _toml_lines(text)
    except Exception:
        return {}
    if not isinstance(data, dict):
        return {}
    for k in ("name", "version", "license", "id"):
        if isinstance(data.get(k), str) and data[k].strip():
            out[k] = _clip(data[k], 100)
    for k in ("authors", "author"):
        v = data.get(k)
        if isinstance(v, str):
            v = [v]
        if isinstance(v, list):
            out["authors"] = [_clip(x, 60) for x in v if isinstance(x, str)][:20]
            break
    rel = data.get("relations")
    req = rel.get("requires") if isinstance(rel, dict) else data.get("requires")
    if isinstance(req, str):
        req = [req]
    if isinstance(req, list):
        out["requires"] = [_clip(x, 80) for x in req if isinstance(x, str)][:20]
    return out


def _toml_lines(text):
    """key = "value" and key = ["a", "b"] lines, with [section] names: all a display needs (a fallback for a Python without tomllib)"""
    data = {}
    cur = data
    for line in text.splitlines()[:500]:
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        m = re.fullmatch(r"\[([A-Za-z0-9_.-]+)\]", line)
        if m:
            cur = data.setdefault(m.group(1), {})
            continue
        m = re.fullmatch(r"([A-Za-z0-9_-]+)\s*=\s*(.*)", line)
        if not m:
            continue
        v = m.group(2).split(" #")[0].strip()
        if v.startswith("["):
            cur[m.group(1)] = re.findall(r'"([^"]*)"', v)
        elif len(v) >= 2 and v[0] == v[-1] == '"':
            cur[m.group(1)] = v[1:-1]
    return data


def _toml_requires(extras):
    for fname, e in extras:
        if fname.lower() == "mod.toml" and e.size <= MAX_EXTRA_BYTES:
            try:
                with e.opener() as src:
                    return parse_toml_display(src.read(MAX_EXTRA_BYTES).decode("utf-8", "replace")).get("requires", [])
            except OSError:
                return []
    return []


def plan_install(entries, default_name, forced_name=None, only_prefix=None, force=False):
    """Checks every name and decides what is installed, before anything is written. Returns
    ({mod name: {"files": [(parts under the mod, Entry)], "manifest": Entry or None}}, [warnings], [notes])"""
    files = {}       # (casefolded path) -> parts
    prefixes = {}    # mod root parts -> {"files": [], "manifest": None}
    seen_dirs = set()
    items = []
    for e in entries:
        parts = safe_parts(e.name)
        key = "/".join(unicodedata.normalize("NFC", c).casefold() for c in parts)
        if e.kind == "dir":
            seen_dirs.add(key)
            continue
        if key in files:
            raise ModError("%r and %r have the same name apart from the case: refused (the game folds the case, Windows too)" %
                           (e.name, "/".join(files[key])))
        files[key] = parts
        items.append((parts, key, e))
    keys = set(files)
    for key in keys | seen_dirs:
        pk = key.rsplit("/", 1)[0] if "/" in key else ""
        while pk:
            if pk in keys:
                raise ModError("%r is a file and a folder at once" % pk)
            pk = pk.rsplit("/", 1)[0] if "/" in pk else ""
    outside = 0
    if only_prefix is not None:
        n_all = len(items)
        items = [(p_, k_, e_) for p_, k_, e_ in items if tuple(p_[:len(only_prefix)]) == tuple(only_prefix)]
        outside = n_all - len(items)
    if len(items) > MAX_FILES:
        raise ModError("the archive holds %d files (the limit is %d; the setting is limits.max_files in mods/mods.json)" % (len(items), MAX_FILES))
    total = 0
    warnings, notes = [], []
    extras = []      # (folder prefix, file name, Entry): the author's mod.json, mod.toml and read-me, kept beside romfs and exefs
    for parts, key, e in items:
        if e.size > MAX_FILE_BYTES:
            raise ModError("%r is %d MB: the limit for one file is %d MB (the setting is limits.max_file_bytes in mods/mods.json)" % (e.name, e.size >> 20, MAX_FILE_BYTES >> 20))
        total += e.size
        if total > MAX_TOTAL_BYTES:
            raise ModError("the archive unpacks to more than %d MB (the limit; the setting is limits.max_total_bytes in mods/mods.json): refused" % (MAX_TOTAL_BYTES >> 20))
        idx = next((i for i, c in enumerate(parts) if c.lower() in ("romfs", "exefs")), None)
        if idx is None:
            if _is_extra(parts[-1]) and e.size <= MAX_EXTRA_BYTES:
                extras.append((tuple(parts[:-1]), parts[-1], e))
            else:
                notes.append("%s: not inside a romfs or exefs folder: not installed" % "/".join(parts))
            continue
        if idx == len(parts) - 1:
            raise ModError("%r is a file named like a mod's folder (romfs or exefs)" % e.name)
        prefix = tuple(parts[:idx])
        kind = parts[idx].lower()
        rest = parts[idx + 1:]
        slot = prefixes.setdefault(prefix, {"files": [], "extras": [], "modules": []})
        low = rest[-1].lower()
        if kind == "exefs":
            if len(rest) > 1:
                notes.append("%s: exefs holds files, not folders: not installed" % "/".join(parts))
                continue
            if low.endswith((".ips", ".pchtxt")):
                pass
            elif low in MODULE_NAMES:
                slot["modules"].append(rest[0])
                warnings.append("%s is a program that hooks the game while it runs (exlaunch, Skyline): a recompiled game has no instructions "
                                "to rewrite in memory, so it cannot work. It is installed (--force); the builder lists it as NOT USED" % "/".join(rest))
            elif low == "main.npdm":
                warnings.append("main.npdm describes the console's permissions: the recompiled game does not read it. It is installed")
            else:
                notes.append("%s: not a code patch (.ips or .pchtxt): not installed" % "/".join(parts))
                continue
        else:
            if low.endswith(WINDOWS_PROGRAMS):
                warnings.append("%s is a program or a script: nothing in HeyListen ever runs it and it would do nothing in a mod, so it is NOT "
                                "installed" % "/".join(parts))
                continue
            if low.endswith(SWITCH_PROGRAMS):
                warnings.append("%s is a console program: a recompiled game cannot run it. It is installed and does nothing" % "/".join(parts))
        slot["files"].append((tuple([kind] + rest), e))
    if outside:
        notes.append("%d file(s) of the archive are outside the chosen folder: not installed" % outside)
    if not prefixes:
        raise ModError("this is not a mod: it has no romfs or exefs folder (a mod: <name>/romfs/... or <name>/exefs/...)")
    if len(prefixes) > MAX_MODS_PER_ARCHIVE:
        raise ModError("the archive holds %d mods (the limit is %d)" % (len(prefixes), MAX_MODS_PER_ARCHIVE))
    for pref, fname, e in extras:
        if pref in prefixes and len(prefixes[pref]["extras"]) < 12:
            prefixes[pref]["extras"].append((fname, e))
        else:
            notes.append("%s: not beside a romfs or exefs folder: not installed" % "/".join(pref + (fname,)))
    modules = [(pref, slot) for pref, slot in prefixes.items() if slot["modules"]]
    if modules and not force:
        # (an added module is checked once it is unpacked, in _install: the verdict reads files. Until then no warning of ours: the verdict speaks)
        warnings[:] = [w for w in warnings if "(--force)" not in w]
    if not modules:
        warnings[:] = [w for w in warnings if "(--force)" not in w]
    if forced_name is not None and len(prefixes) > 1:
        raise ModError("the archive holds %d mods: --name works for one" % len(prefixes))
    plan = {}
    for pref, slot in prefixes.items():
        if forced_name is not None:
            name = valid_mod_name(forced_name)
        elif pref:
            name = pref[-1]
            try:
                valid_mod_name(name)
            except ModError:
                name = _suggest_name(name)
        else:
            name = _suggest_name(default_name)
        if name.lower() in {n.lower() for n in plan}:
            raise ModError("two mods of the archive would be named %r" % name)
        valid_mod_name(name)
        plan[name] = slot
    return plan, warnings, notes


def _copy_stream(src, dst_path, size_cap, budget):
    """Writes src to dst_path (a new file, never overwritten) counting the real bytes: a header that lies cannot go past the caps"""
    n = 0
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0)
    fd = os.open(dst_path, flags, 0o644)
    with os.fdopen(fd, "wb") as out:
        while True:
            chunk = src.read(1 << 20)
            if not chunk:
                break
            n += len(chunk)
            budget[0] += len(chunk)
            if n > size_cap or budget[0] > MAX_TOTAL_BYTES:
                raise ModError("an entry unpacked to more than its header said: refused (a damaged or hostile archive)")
            out.write(chunk)
    return n


@_plain
def install(game, source, name=None, replace=False, enable=True, only_prefix=None, origin=None, force=False):
    """The safe install, one at a time per game folder (install_lock): see _install"""
    with install_lock(mods_root(game)):
        return _install(game, source, name, replace, enable, only_prefix, origin, force)


def _install(game, source, name=None, replace=False, enable=True, only_prefix=None, origin=None, force=False):
    """The safe install: a zip file or a folder into mods/<name>/ of the game folder. Returns the result dict; raises ModError"""
    root = mods_root(game)
    z = None
    _clean_staging(root)       # (what a killed install left; this one holds the lock)
    if hasattr(source, "read"):      # (an archive that is already open: the verified download)
        entries, z = zip_entries(source)
        default = "mod"
    else:
        source = os.path.abspath(source)
    if z is not None:
        pass
    elif os.path.isdir(source):
        entries = folder_entries(source)
        default = os.path.basename(source)
    elif os.path.isfile(source):
        if os.path.getsize(source) > MAX_ARCHIVE_BYTES:
            raise ModError("the archive is bigger than the %d MB limit (the setting is limits.max_archive_bytes in mods/mods.json)" % (MAX_ARCHIVE_BYTES >> 20))
        entries, z = zip_entries(source)
        default = os.path.splitext(os.path.basename(source))[0]
    else:
        raise ModError("%s does not exist" % source)
    try:
        plan, warnings, notes = plan_install(entries, default, name, only_prefix, force)
        rows, _c, _r = inspect_mods(game) if os.path.isdir(root) else ([], [], root)
        taken = {r["name"].lower(): r for r in rows}
        for n in plan:
            if n.lower() in taken and not replace:
                raise ModError("a mod named %r is already installed (install it again with the replace option to swap it)" % n)
        need = sum(e.size for slot in plan.values() for _p, e in slot["files"])
        os.makedirs(root, exist_ok=True)
        free = shutil.disk_usage(root).free
        if need + (64 << 20) > free:
            raise ModError("not enough free space: the mod needs %d MB and the disk has %d MB" % (need >> 20, free >> 20))
        staging = os.path.join(root, STAGING_PREFIX + "%d-%s" % (os.getpid(), hashlib.sha1(os.urandom(8)).hexdigest()[:8]))
        os.mkdir(staging)
        budget = [0]
        off, supported = set(), False
        try:
            for n, slot in plan.items():
                base = os.path.join(staging, n)
                for parts, e in slot["files"]:
                    dest = os.path.join(base, *parts)
                    if os.path.commonpath([os.path.abspath(dest), os.path.abspath(base)]) != os.path.abspath(base):
                        raise ModError("%r would leave the mod's folder" % e.name)
                    os.makedirs(os.path.dirname(dest), exist_ok=True)
                    with e.opener() as src:
                        _copy_stream(src, dest, min(e.size, MAX_FILE_BYTES), budget)
                for fname, e in slot["extras"]:      # (the author's own files, as they are: never ours, never changed)
                    os.makedirs(base, exist_ok=True)
                    with e.opener() as src:
                        _copy_stream(src, os.path.join(base, fname), MAX_EXTRA_BYTES, budget)
                if origin is not None:               # (where the mod came from: a file of the manager's own, not the author's mod.json)
                    os.makedirs(base, exist_ok=True)
                    _write_atomic(os.path.join(base, ORIGIN_FILE), json.dumps(origin, indent=1, ensure_ascii=False) + "\n")
            off = set()          # mods installed OFF because their module could not be checked here
            supported = False
            if not force:
                for n, slot in plan.items():
                    if not slot["modules"]:
                        continue
                    state, why = module_verdict(game, os.path.join(staging, n))
                    req = _toml_requires(slot["extras"])
                    tail = (" It requires: %s." % ", ".join(req)) if req else ""
                    if state == "unavailable":
                        raise ModError(NO_CHECKER % ", ".join(slot["modules"]) + " Nothing was installed." + tail)
                    if state == "unsupported":
                        raise ModError("this mod adds a code module (%s) that cannot be built into the game: %s. Nothing was installed.%s" %
                                       (", ".join(slot["modules"]), _reason(why), tail))
                    if state == "unchecked":
                        off.add(n)
                        warnings.append("%s: %s. It was installed OFF." % (n, why))
                    else:
                        supported = True
                        notes.append("%s: this mod adds a code module of the supported kind: the game is rebuilt with it." % n)
            for n in plan:
                for r in [x for x in rows if x["name"].lower() == n.lower()]:
                    dest = _unique_removed(root, r["name"].replace("/", "__"))
                    os.rename(r["_path"], dest)
                final = os.path.join(root, n if enable and n not in off else "-" + n)
                if os.path.lexists(final):
                    raise ModError("%s already exists in the mods folder" % os.path.basename(final))
                os.rename(os.path.join(staging, n), final)
        finally:
            shutil.rmtree(staging, ignore_errors=True)
    finally:
        if z is not None:
            z.close()
    # the new mods go last in the order (highest priority), as a player expects of the mod just added
    rows2, _c2, root2 = inspect_mods(game)
    have = []
    for r in rows2:
        if r["name"] not in have:
            have.append(r["name"])
    cur = effective_order(have, read_state(root2)["order"])
    order = [n for n in cur if n not in plan] + [n for n in plan]
    _write_state(root2, rows2, order)
    rb = needs_rebuild(game)
    return {"ok": True, "installed": sorted(plan), "enabled": bool(enable) and not off, "warnings": warnings, "notes": notes,
            "needs_rebuild": bool(rb["needs_rebuild"] or supported)}


# --- the command line ---------------------------------------------------------------------------------------------------------

def _for_display(res, a):
    cs = "ascii" if getattr(a, "ascii", False) else (getattr(a, "charset", "") or "")
    ml = getattr(a, "maxlen", 0) or 0
    if not cs and not ml:
        return res
    return reduce_answer(res, cs, ml, IDENT_GB if a.command == "gb" else IDENT_LOCAL)


def _out(obj):
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


# --- text the menu can draw: --ascii / --charset / --maxlen, done on the finished answer ----------------------------------------------------------

# Values under these keys are identifiers the caller passes back (or opens), so they stay exact. For the gb commands a name is display text.
IDENT_LOCAL = {"name", "folder", "installed_as", "order", "installed", "moved_to", "path", "mods_folder", "game", "md5", "winner", "mods", "id"}
IDENT_GB = {"installed", "installed_as", "moved_to", "path", "mods_folder", "game", "md5", "id", "order"}


def reduce_text(text, charset="", maxlen=0):
    """text reduced to a character set ('ascii' or a codec name: accents dropped for ascii, '?' for what cannot be drawn, control characters as a
    space, a new line kept) and cut to maxlen characters, ending with '...' when it was cut"""
    if charset:
        t = unicodedata.normalize("NFKD" if charset == "ascii" else "NFC", text)
        if charset == "ascii":
            t = "".join(c for c in t if not unicodedata.combining(c))
        t = "".join(" " if (ord(c) < 32 and c != chr(10)) or ord(c) == 127 else c for c in t)
        if charset == "ascii":
            t = "".join(c if ord(c) < 127 or c == chr(10) else "?" for c in t)
        else:
            t = t.encode(charset, errors="replace").decode(charset)
    else:
        t = text
    if maxlen and len(t) > maxlen:
        t = t[:maxlen - 3] + "..." if maxlen > 3 else t[:maxlen]
    return t


def reduce_answer(value, charset, maxlen, ident, key=""):
    """The answer with every string reduced, except the values of identifier keys (strings, or lists of strings, under a key in ident or ending in url)"""
    keep = key in ident or key.endswith("url")
    if isinstance(value, str):
        return value if keep else reduce_text(value, charset, maxlen)
    if isinstance(value, list):
        if keep and all(isinstance(x, str) for x in value):
            return value
        return [reduce_answer(x, charset, maxlen, ident, key) for x in value]
    if isinstance(value, dict):
        if key in ("manifest", "origin"):       # (what an author or GameBanana says: display text, nothing in it is passed back)
            ident = {"md5"}
        return {k: reduce_answer(v, charset, maxlen, ident, k) for k, v in value.items()}
    return value


class _Parser(argparse.ArgumentParser):
    def error(self, message):
        _out({"ok": False, "error": "wrong arguments: " + message})
        sys.exit(2)


def main(argv=None):
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError):
            pass
    p = _Parser(prog="hookshot_builder.mods", description=__doc__.split("\n")[0])
    p.add_argument("command", choices=["status", "state-id", "list", "enable", "disable", "order", "move", "remove", "install", "needs-rebuild", "readme", "gb"])
    p.add_argument("args", nargs="*")
    p.add_argument("--game", required=True, help="the game folder (its mods folder is <game>/mods)")
    p.add_argument("--name", help="install: the mod's folder name (default: the archive's top folder or its file name)")
    p.add_argument("--replace", action="store_true", help="install: swap a mod of the same name (the old one goes to mods/.removed)")
    p.add_argument("--force", action="store_true", help="install: also a mod that adds a code module (subsdk), which cannot work")
    p.add_argument("--off", action="store_true", help="install: leave the new mod off")
    p.add_argument("--page", type=int, default=1, help="gb list: the page")
    p.add_argument("--sort", default="", help="gb list: a sort alias (Generic_MostLiked, ...)")
    p.add_argument("--search", default="", help="gb list: words in the mod's name")
    p.add_argument("--category", type=int, default=0, help="gb list: a category id (gb categories)")
    p.add_argument("--file", help="gb install: the file's id, or auto (the only file, else the newest one that is installable and not archived)")
    p.add_argument("--since", help="status: the state_id kept from the game's start (changed_since says whether the mods the game reads changed)")
    p.add_argument("--ascii", action="store_true", help="reduce every string of the answer to printable ASCII")
    p.add_argument("--charset", help="reduce every string of the answer to this character set (latin1, cp1252, ...)")
    p.add_argument("--maxlen", type=int, default=0, help="cut every display string of the answer to this many characters")
    p.add_argument("--variant", help="gb install: which root of an archive that holds several")
    p.add_argument("--progress", action="store_true", help="gb install: lines 'progress <done> <total>' on stderr while it downloads")
    p.add_argument("--adult", action="store_true", help="gb: show mods that carry a content rating (also the setting gamebanana.adult)")
    p.add_argument("--cache", help="gb: the cache folder (default mods/.cache/gb)")
    p.add_argument("--gb-api", help="gb: another API base (a test's own server needs --gb-host too)")
    p.add_argument("--gb-game", type=int, help="gb: another game id")
    p.add_argument("--gb-host", action="append", help="gb: host:port that may be reached over plain http (tests only)")
    a = p.parse_args(argv)
    if a.charset and a.charset != "ascii":
        try:
            "x".encode(a.charset)
        except LookupError:
            _out({"ok": False, "error": "unknown character set %r" % a.charset})
            return 1
    game = os.path.abspath(a.game)
    try:
        if not os.path.isdir(game):
            raise ModError("the game folder %s does not exist" % game)
        c = a.command
        apply_limits(read_state(mods_root(game)))
        if c == "status":
            res = cmd_status(game, a.since)
        elif c == "state-id":
            res = cmd_state_id(game)
        elif c == "list":
            res = cmd_list(game)
        elif c in ("enable", "disable", "remove"):
            if len(a.args) != 1:
                raise ModError("%s needs one mod name" % c)
            res = {"enable": cmd_enable, "disable": cmd_disable, "remove": cmd_remove}[c](game, a.args[0])
        elif c == "order":
            if not a.args:
                raise ModError("order needs the mod names, lowest priority first")
            res = cmd_order(game, a.args)
        elif c == "move":
            if len(a.args) != 2 or a.args[1] not in ("up", "down"):
                raise ModError("move needs a mod name and up or down")
            res = cmd_move(game, a.args[0], -1 if a.args[1] == "up" else 1)
        elif c == "install":
            if len(a.args) != 1:
                raise ModError("install needs one zip file or folder")
            res = install(game, a.args[0], name=a.name, replace=a.replace, enable=not a.off, force=a.force)
        elif c == "readme":
            if len(a.args) != 1:
                raise ModError("readme needs one mod name")
            res = cmd_readme(game, a.args[0])
        elif c == "needs-rebuild":
            res = dict(needs_rebuild(game), ok=True)
        else:
            res = gb_command(game, a)
        _out(_for_display(res, a))
        return 0
    except ModError as e:
        _out(_for_display({"ok": False, "error": str(e)}, a))
        return 1
    except OSError as e:
        _out(_for_display({"ok": False, "error": plain_oserror(e)}, a))
        return 1


# --- GAMEBANANA: the Browse tab's source ---------------------------------------------------------------------------------------
# The repository and our releases hold NO mod and no index of mods. These functions read GameBanana's public API for this game and, only
# after the player picks ONE file, download it from GameBanana's own link, check its size and MD5, and hand it to the safe install above.
# Manners: one request at a time, a plain User-Agent (no identifier of the player, no cookie, no telemetry), answers cached 10 minutes,
# pictures fetched only when asked for and cached, no crawl, timeouts, and a plain message when the service is down.

MANAGER_VERSION = "0.5.0"
USER_AGENT = "HeyListen-ModManager/" + MANAGER_VERSION
GB_API = "https://gamebanana.com/apiv11"
GB_GAME = 26242
GB_PERPAGE = 15
GB_SORTS = ("Generic_Newest", "Generic_Oldest", "Generic_LatestModified", "Generic_NewAndUpdated", "Generic_LatestUpdated",
            "Generic_Alphabetically", "Generic_ReverseAlphabetically", "Generic_MostLiked", "Generic_MostViewed", "Generic_MostCommented",
            "Generic_LatestComment", "Generic_MostDownloaded")
CACHE_SECONDS = 600
HTTP_TIMEOUT = 25
MIN_INTERVAL = 0.25            # (seconds between two requests of this process: they are made one at a time)
MAX_API_BYTES = 8 << 20        # (one JSON answer)
MAX_PICTURE_BYTES = 2 << 20
MAX_REDIRECTS = 5
NOW = time.time                # (a test replaces it)
_last_request = [0.0]


class GbUnavailable(ModError):
    """GameBanana could not be reached or answered something that is not what its API says"""


def gb_settings(game, overrides=None):
    """{api, game, extra_hosts, adult, cache}: the defaults, mods.json's "gamebanana" section, then the command line's. extra_hosts: ["host:port"]
    that may be reached over plain http (a test's own server): empty for a player"""
    root = mods_root(game)
    sec = read_state(root).get("gamebanana")
    sec = sec if isinstance(sec, dict) else {}
    st = {"api": GB_API, "game": GB_GAME, "extra_hosts": [], "adult": False, "cache": os.path.join(root, ".cache", "gb")}
    for k in ("api", "game", "extra_hosts", "adult", "cache"):
        if k in sec:
            st[k] = sec[k]
    for k, v in (overrides or {}).items():
        if v not in (None, [], ""):
            st[k] = v
    try:
        st["game"] = int(st["game"])
    except (TypeError, ValueError):
        raise ModError("the GameBanana game id is not a number")
    st["extra_hosts"] = [h for h in st["extra_hosts"] if isinstance(h, str)] if isinstance(st["extra_hosts"], list) else []
    st["adult"] = bool(st["adult"])
    return st


def gb_host_ok(url, st):
    """True for https://gamebanana.com or a name ending .gamebanana.com (any port a name carries is refused), and for an extra host a test named"""
    try:
        u = urllib.parse.urlsplit(url)
        host = (u.hostname or "").lower()
        port = u.port
    except ValueError:
        return False
    if "@" in u.netloc or not host:
        return False
    if u.scheme == "https" and port in (None, 443) and (host == "gamebanana.com" or host.endswith(".gamebanana.com")):
        return True
    return u.scheme in ("http", "https") and ("%s:%s" % (host, port)) in [h.lower() for h in st["extra_hosts"]]


def gb_page_url(url, st):
    """The author's page link for the 'open the page' button: only an https gamebanana.com one, else empty"""
    return url if isinstance(url, str) and url.startswith("https://") and gb_host_ok(url, dict(st, extra_hosts=[])) else ""


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *a, **k):
        return None


def _open(url, st, accept="application/json"):
    """One GET with every redirect hop checked against the host rule. Returns (response, final url). Raises GbUnavailable / ModError"""
    if not gb_host_ok(url, st):
        raise ModError("refused: %s is not a GameBanana address (only https://gamebanana.com and *.gamebanana.com are used)" % _short(url))
    wait = MIN_INTERVAL - (time.monotonic() - _last_request[0])
    if wait > 0:
        time.sleep(wait)
    handlers = [_NoRedirect()]
    if any(url.startswith(p) for p in ("http://127.", "http://localhost", "http://[::1]")):
        handlers.append(urllib.request.ProxyHandler({}))
    opener = urllib.request.build_opener(*handlers)
    for _hop in range(MAX_REDIRECTS + 1):
        req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT, "Accept": accept, "Accept-Encoding": "identity"})
        try:
            resp = opener.open(req, timeout=HTTP_TIMEOUT)
        except urllib.error.HTTPError as e:
            if e.code in (301, 302, 303, 307, 308):
                loc = e.headers.get("Location", "")
                e.close()
                url = urllib.parse.urljoin(url, loc)
                if not gb_host_ok(url, st):
                    raise ModError("stopped: GameBanana sent the download to another site (%s). Only gamebanana.com is allowed" % _short(url))
                continue
            return e, url     # (an error answer: its body may be the API's {_sErrorMessage})
        except (urllib.error.URLError, OSError, ValueError) as e:
            raise GbUnavailable("GameBanana cannot be reached right now. Check your internet connection and try again. The mods you have installed still work.")
        finally:
            _last_request[0] = time.monotonic()
        return resp, url
    raise ModError("stopped: too many redirects")


def _short(url):
    return url if len(url) < 90 else url[:87] + "..."


def _cache_path(st, kind, key, ext=".json"):
    return os.path.join(st["cache"], kind, hashlib.sha1(key.encode("utf-8")).hexdigest() + ext)


def gb_json(path, st, fresh=False):
    """The API's answer to path (a /Route?query) as parsed JSON, from the cache when it is under 10 minutes old. The body is parsed whatever its
    content type says (the service sometimes serves JSON as text/html)"""
    url = st["api"].rstrip("/") + path
    cp = _cache_path(st, "api", url)
    if not fresh:
        try:
            with open(cp, encoding="utf-8") as f:
                kept = json.load(f)
            if 0 <= NOW() - kept["t"] < CACHE_SECONDS:
                return kept["data"]
        except (OSError, ValueError, KeyError, TypeError):
            pass
    resp, _final = _open(url, st)
    try:
        body = resp.read(MAX_API_BYTES + 1)
    except OSError as e:
        raise GbUnavailable("GameBanana stopped answering (%s)" % e)
    finally:
        resp.close()
    if len(body) > MAX_API_BYTES:
        raise GbUnavailable("GameBanana's answer is too big: ignored")
    try:
        data = json.loads(body.decode("utf-8-sig", "replace"))
    except ValueError:
        raise GbUnavailable("GameBanana answered something that is not its API's JSON (is the service down?)")
    status = getattr(resp, "status", getattr(resp, "code", 200))
    if status >= 400 or (isinstance(data, dict) and "_sErrorCode" in data and "_aRecords" not in data):
        msg = data.get("_sErrorMessage") if isinstance(data, dict) else ""
        raise GbUnavailable("GameBanana says: %s" % (_clip(msg, 200) or "error %s" % status))
    try:
        os.makedirs(os.path.dirname(cp), exist_ok=True)
        _write_atomic(cp, json.dumps({"t": NOW(), "data": data}))
    except OSError:
        pass
    return data


# --- the author's text is hostile: plain text only -----------------------------------------------------------------------------------

class _Plain(html.parser.HTMLParser):
    BREAKS = {"br", "p", "div", "li", "tr", "h1", "h2", "h3", "h4", "h5", "h6", "ul", "ol", "table", "hr", "blockquote"}

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.out, self.skip = [], 0

    def handle_starttag(self, tag, attrs):
        if tag in ("script", "style", "iframe", "object", "embed", "template"):
            self.skip += 1
        elif tag in self.BREAKS:
            self.out.append("\n" + ("- " if tag == "li" else ""))

    def handle_endtag(self, tag):
        if tag in ("script", "style", "iframe", "object", "embed", "template"):
            self.skip = max(0, self.skip - 1)
        elif tag in self.BREAKS and tag not in ("li", "tr"):
            self.out.append("\n")

    def handle_data(self, data):
        if not self.skip:
            self.out.append(data)


def plain_text(value, limit=20000):
    """HTML as text: tags and scripts dropped, entities decoded, links not followed or kept, blank runs squeezed. Never anything but a string"""
    if not isinstance(value, str):
        return ""
    p = _Plain()
    try:
        p.feed(value[:200000])
        p.close()
    except Exception:    # (a parser that chokes on hostile markup: the text is dropped, not shown raw)
        return ""
    text = "".join(p.out)
    text = "".join(c for c in text if c in "\n\t" or (ord(c) >= 32 and unicodedata.category(c) not in ("Cc", "Cf", "Cs", "Co")))
    text = re.sub(r"[ \t\r\f\v]+", " ", text)
    text = re.sub(r" ?\n ?", "\n", text)
    text = re.sub(r"\n{3,}", "\n\n", text).strip()
    return text[:limit]


def _label(value, fallback, cut=60):
    t = " ".join(plain_text(value, 500).split())
    t = t or fallback
    return t if len(t) <= cut else t[:cut - 1] + "…"


def _int(v, default=0):
    try:
        return int(v)
    except (TypeError, ValueError):
        return default


def _d(v):
    return v if isinstance(v, dict) else {}


def _l(v):
    return v if isinstance(v, list) else []


def _s(v, cap=200):
    return _clip(v, cap) if isinstance(v, str) else (str(v)[:cap] if isinstance(v, (int, float)) and not isinstance(v, bool) else "")


# --- reading the API's shapes (every key read with a default) -----------------------------------------------------------------------------

def installed_gb(game):
    """{mod id: {name (the mod's folder name), file_id, file_date, enabled}} of the installed mods that came from GameBanana"""
    out = {}
    for r in inspect_mods(game)[0]:
        m = r["origin"] or {}
        if m.get("source") == "gamebanana" and m.get("mod_id"):
            out[_int(m["mod_id"])] = {"name": r["name"], "file_id": _int(m.get("file_id")), "file_date": _int(m.get("file_date")), "enabled": r["enabled"],
                                 "label": m.get("label", ""), "file_name": m.get("file_name", ""), "version": m.get("version", "")}
    return out


def gb_row(rec, st, inst):
    rec = _d(rec)
    mid = _int(rec.get("_idRow"))
    sub = _d(rec.get("_aSubmitter"))
    img = ""
    for im in _l(_d(rec.get("_aPreviewMedia")).get("_aImages")):
        im = _d(im)
        if isinstance(im.get("_sBaseUrl"), str) and isinstance(im.get("_sFile220"), str):
            img = im["_sBaseUrl"].rstrip("/") + "/" + im["_sFile220"]
            break
    updated = _int(rec.get("_tsDateUpdated")) or _int(rec.get("_tsDateModified")) or _int(rec.get("_tsDateAdded"))
    have = inst.get(mid)
    return {"id": mid, "name": _label(rec.get("_sName"), "(no name)", 100), "version": _s(rec.get("_sVersion"), 40),
            "author": _label(sub.get("_sName"), "", 60), "author_url": gb_page_url(sub.get("_sProfileUrl"), st),
            "category": _label(_d(rec.get("_aRootCategory")).get("_sName"), "", 60), "likes": _int(rec.get("_nLikeCount")),
            "views": _int(rec.get("_nViewCount")), "updated": updated, "added": _int(rec.get("_tsDateAdded")),
            "has_files": bool(rec.get("_bHasFiles", True)), "obsolete": bool(rec.get("_bIsObsolete")),
            "adult": bool(rec.get("_bHasContentRatings")), "page_url": gb_page_url(rec.get("_sProfileUrl"), st),
            "picture_url": img if img and gb_host_ok(img, st) else "",
            "installed": have is not None, "installed_as": have["name"] if have else "",
            "maybe_update": bool(have and have["file_date"] and updated > have["file_date"] + 60)}


def gb_list(game, st, page=1, sort="", search="", category=0):
    page = max(1, _int(page, 1))
    q = ["_nPerpage=%d" % GB_PERPAGE, "_aFilters[Generic_Game]=%d" % st["game"], "_nPage=%d" % page]
    if sort:
        if sort not in GB_SORTS:
            raise ModError("unknown sort %r (one of %s)" % (sort, ", ".join(GB_SORTS)))
        q.append("_sSort=" + sort)
    if search and search.strip():
        q.append("_aFilters[Generic_Name]=contains," + urllib.parse.quote(search.strip()[:80], safe=""))
    if category:
        q.append("_aFilters[Generic_Category]=%d" % _int(category))
    data = _d(gb_json("/Mod/Index?" + "&".join(q), st))
    meta = _d(data.get("_aMetadata"))
    inst = installed_gb(game)
    rows, hidden = [], 0
    for rec in _l(data.get("_aRecords")):
        row = gb_row(rec, st, inst)
        if not row["id"]:
            continue
        if row["adult"] and not st["adult"]:
            hidden += 1
            continue
        rows.append(row)
    total, per = _int(meta.get("_nRecordCount")), _int(meta.get("_nPerpage")) or GB_PERPAGE
    return {"ok": True, "page": page, "per_page": per, "total": total, "pages": max(1, -(-total // per)) if total else 1,
            "complete": bool(meta.get("_bIsComplete")), "hidden_adult": hidden, "mods": rows}


def gb_categories(st):
    data = _d(gb_json("/Game/%d/ProfilePage" % st["game"], st))
    cats = [{"id": _int(c.get("_idRow")), "name": _label(c.get("_sName"), "", 60), "count": _int(c.get("_nItemCount"))}
            for c in map(_d, _l(data.get("_aModRootCategories"))) if _int(c.get("_idRow"))]
    return {"ok": True, "categories": cats}


def file_verdict(f, mod, st):
    """(why not, "") for a file GameBanana lists: the reasons it is refused before any download, in the words the player reads"""
    name = _s(f.get("_sFile"), 200)
    if mod["trashed"] or mod["withheld"] or mod["private"]:
        return "this mod is %s on GameBanana" % ("in the trash" if mod["trashed"] else "withheld" if mod["withheld"] else "private")
    if mod["game"] != st["game"]:
        return "this mod is not for this game"
    if not isinstance(f.get("_sMd5Checksum"), str) or not re.fullmatch(r"[0-9a-fA-F]{32}", f["_sMd5Checksum"]):
        return "GameBanana gives no checksum for this file"
    if not _int(f.get("_nFilesize")) > 0:
        return "GameBanana gives no size for this file"
    if f.get("_sAnalysisState") != "done" or f.get("_sAvState") != "done":
        return "GameBanana has not finished checking this file"
    if f.get("_sAnalysisResult") != "ok" or f.get("_sAvResult") != "clean":
        return "GameBanana's checks did not pass this file (%s / %s)" % (_s(f.get("_sAnalysisResult"), 30) or "?", _s(f.get("_sAvResult"), 30) or "?")
    if not name.lower().endswith(".zip"):
        return "this file is not a .zip: HeyListen opens only .zip archives. Open the mod's page and install it by hand"
    if _int(f.get("_nFilesize")) > MAX_ARCHIVE_BYTES:
        return "this file is bigger than the %d MB limit (the setting is limits.max_archive_bytes in mods/mods.json)" % (MAX_ARCHIVE_BYTES >> 20)
    url = f.get("_sDownloadUrl")
    if not isinstance(url, str) or not gb_host_ok(url, st):
        return "this file's download link is not a GameBanana address"
    return ""


def parse_mod(data, st):
    """A /Mod/<id>/ProfilePage or DownloadPage answer, reduced to what the UI and the install need"""
    data = _d(data)
    mod = {"id": _int(data.get("_idRow")), "name": _label(data.get("_sName"), "(no name)", 100), "version": _s(data.get("_sVersion"), 40),
           "trashed": bool(data.get("_bIsTrashed")), "withheld": bool(data.get("_bIsWithheld")), "private": bool(data.get("_bIsPrivate")),
           "obsolete": bool(data.get("_bIsObsolete")), "game": _int(_d(data.get("_aGame")).get("_idRow"), st["game"]),
           "description": plain_text(data.get("_sText")), "license": plain_text(data.get("_sLicense"), 4000),
           "license_checklist": {k: [plain_text(x, 200) for x in _l(_d(data.get("_aLicenseChecklist")).get(k))][:20] if isinstance(
               _d(data.get("_aLicenseChecklist")).get(k), list) else [] for k in ("yes", "ask", "no")},
           "credits": [], "downloads": _int(data.get("_nDownloadCount")), "likes": _int(data.get("_nLikeCount")),
           "updated": _int(data.get("_tsDateUpdated")), "page_url": gb_page_url(data.get("_sProfileUrl"), st),
           "category": _label(_d(data.get("_aCategory")).get("_sName"), "", 60),
           "author": _label(_d(data.get("_aSubmitter")).get("_sName"), "", 60),
           "author_url": gb_page_url(_d(data.get("_aSubmitter")).get("_sProfileUrl"), st), "adult": bool(data.get("_bHasContentRatings"))}
    for grp in map(_d, _l(data.get("_aCredits"))):
        names = []
        for a in _l(grp.get("_aAuthors")):
            n = a if isinstance(a, str) else _d(a).get("_sName")
            if isinstance(n, str) and n.strip():
                names.append(_label(n, "", 60))
        if names:
            mod["credits"].append({"group": _label(grp.get("_sGroupName"), "", 60), "authors": names[:40]})
    files = []
    for f in map(_d, _l(data.get("_aFiles"))):
        fid = _int(f.get("_idRow"))
        if not fid:
            continue
        why = file_verdict(f, mod, st)
        name = _s(f.get("_sFile"), 200)
        files.append({"id": fid, "file": name, "label": _label(f.get("_sDescription"), name or "file %d" % fid), "size": _int(f.get("_nFilesize")),
                      "date": _int(f.get("_tsDateAdded")), "downloads": _int(f.get("_nDownloadCount")), "url": f.get("_sDownloadUrl") if isinstance(
                          f.get("_sDownloadUrl"), str) else "", "md5": (f.get("_sMd5Checksum") or "").lower() if isinstance(f.get("_sMd5Checksum"), str) else "",
                      "archived": bool(f.get("_bIsArchived")), "installable": not why, "refusal": why})
    files.sort(key=lambda x: (-x["date"], x["id"]))      # (newest first: the order GameBanana lists them in is not to be trusted)
    mod["files"] = files
    return mod


def gb_show(game, st, mod_id, fresh=False):
    mod = parse_mod(gb_json("/Mod/%d/ProfilePage" % _int(mod_id), st, fresh=fresh), st)
    if mod["id"] and mod["id"] != _int(mod_id):
        raise GbUnavailable("GameBanana answered for another mod")
    mod["id"] = _int(mod_id)
    have = installed_gb(game).get(mod["id"])
    mod["installed"] = have is not None
    mod["installed_file_id"] = have["file_id"] if have else 0
    mod["update_available"] = bool(have and update_for(have, mod)["update_available"])
    mod["ok"] = True
    return mod


# --- the download: https, GameBanana's hosts only, size and MD5 checked before anything is opened ---------------------------------------------

def _anon_file(folder):
    """A new empty file in folder that the OS removes when it is closed or the process ends, even when the process is killed: on Windows it is
    opened with O_TEMPORARY (delete on close), elsewhere it is unlinked at once and lives on as an open file. Nothing can be left behind"""
    os.makedirs(folder, exist_ok=True)
    path = os.path.join(folder, "%d-%s.tmp" % (os.getpid(), hashlib.sha1(os.urandom(8)).hexdigest()[:8]))
    flags = os.O_RDWR | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0)
    if os.name == "nt":
        flags |= os.O_TEMPORARY
    fd = os.open(path, flags, 0o600)
    if os.name != "nt":
        try:
            os.unlink(path)
        except OSError:
            pass
    return os.fdopen(fd, "w+b")


def gb_download(url, size, md5, st, dest_dir, file_id, progress=None):
    """Downloads url and returns the verified archive as an open file (positioned at the start) that the OS removes when it is closed or the process
    ends: stops at size + 1 bytes; then the size and the MD5 must match. Nothing is opened as an archive here"""
    resp, _final = _open(url, st, accept="application/zip, application/octet-stream, */*")
    status = getattr(resp, "status", getattr(resp, "code", 200))
    out = None
    try:
        if status != 200:
            raise GbUnavailable("GameBanana did not give the file (answer %s)" % status)
        announced = resp.headers.get("Content-Length")
        if announced is not None and _int(announced, -1) != size:
            raise ModError("stopped: the download is %s bytes and GameBanana's page says %d" % (announced, size))
        out = _anon_file(dest_dir)
        h = hashlib.md5(usedforsecurity=False)
        n = 0
        while True:
            chunk = resp.read(min(1 << 20, size + 1 - n))
            if not chunk:
                break
            n += len(chunk)
            if n > size:
                raise ModError("stopped: the download is bigger than the %d bytes GameBanana's page says" % size)
            h.update(chunk)
            out.write(chunk)
            if progress:
                progress(n, size)
        _stage("verify")
        if n != size:
            raise ModError("stopped: the download is %d bytes and GameBanana's page says %d" % (n, size))
        if h.hexdigest() != md5.lower():
            raise ModError("stopped: the download's MD5 is not the one GameBanana's page gives (a damaged or swapped file). Nothing was opened")
        out.flush()
        out.seek(0)
        return out
    except BaseException:
        if out is not None:
            out.close()
        raise
    finally:
        resp.close()


# --- layouts (what an archive may look like for a GameBanana install) ------------------------------------------------------------------------

def gb_roots(entries):
    """{prefix tuple: [file count]} the places holding romfs or exefs folders, at the archive's root or under one or two leading folders (also
    atmosphere/contents/<16 hex>/ and contents/<16 hex>/, which are two and three). Returns (roots, first-level names)"""
    roots, first = {}, []
    for e in entries:
        parts = safe_parts(e.name)
        if parts[0] not in first:
            first.append(parts[0])
        if e.kind == "dir":
            continue
        idx = next((i for i, c in enumerate(parts) if c.lower() in ("romfs", "exefs")), None)
        if idx is None or idx == len(parts) - 1:
            continue
        prefix = tuple(parts[:idx])
        lows = [c.lower() for c in prefix]
        ok = idx <= 2 or (idx == 3 and lows[0] == "atmosphere" and lows[1] == "contents" and re.fullmatch(r"[0-9a-f]{16}", lows[2]))
        if ok:
            roots[prefix] = roots.get(prefix, 0) + 1
    return roots, first


def variant_label(prefix):
    return "/".join(prefix) if prefix else "(the archive's top level)"


@_plain
def gb_install(game, st, mod_id, file_id=None, variant=None, replace=False, progress=None):
    """One install at a time per game folder, taken before anything is downloaded (install_lock)"""
    with install_lock(mods_root(game)):
        return _gb_install(game, st, mod_id, file_id, variant, replace, progress)


def pick_auto_file(files):
    """The file a player expects: the mod's only file; else the newest one that can be installed and is not archived (files are newest first);
    when none can be installed, the newest (its refusal is then the answer)"""
    if len(files) == 1:
        return files[0]
    ok = [f for f in files if f["installable"]]
    pool = [f for f in ok if not f["archived"]] or ok
    return pool[0] if pool else files[0]


def _gb_install(game, st, mod_id, file_id=None, variant=None, replace=False, progress=None):
    mod = gb_show(game, st, mod_id, fresh=True)
    if mod["trashed"] or mod["withheld"] or mod["private"]:
        raise ModError("refused: " + file_verdict({}, mod, st))
    if mod["game"] != st["game"]:
        raise ModError("refused: this mod is not for this game")
    if mod["adult"] and not st["adult"]:
        raise ModError("refused: this mod carries a content rating and these are hidden (turn them on in the settings)")
    files = mod["files"]
    if not files:
        raise ModError("this mod has no file to download: open its page on GameBanana")
    auto = file_id == "auto"
    if file_id is None:
        if len(files) > 1:
            return {"ok": True, "installed": [], "choose_file": True, "mod_id": mod["id"], "name": mod["name"], "files": files}
        file_id = files[0]["id"]
    elif auto:
        file_id = pick_auto_file(files)["id"]
    f = next((x for x in files if x["id"] == _int(file_id)), None)
    if f is None:
        raise ModError("this mod has no file number %s" % file_id)
    if not f["installable"]:
        raise ModError("refused: %s" % f["refusal"])
    cache_dl = os.path.join(st["cache"], "dl")
    _clean_downloads(cache_dl)
    _clean_staging(mods_root(game))
    _stage("download")
    fobj = gb_download(f["url"], f["size"], f["md5"], st, cache_dl, f["id"], progress)
    try:
        entries, z = zip_entries(fobj)
        try:
            roots, first = gb_roots(entries)
            if not roots:
                raise ModError("this archive's layout is not recognised: nothing was installed. It holds: %s. (A mod is a romfs or exefs folder, "
                               "at the top or one or two folders down.)" % (", ".join(first[:20]) + (", ..." if len(first) > 20 else "")))
            if len(roots) > 1 and variant is None:
                return {"ok": True, "installed": [], "choose_variant": True, "mod_id": mod["id"], "file_id": f["id"], "name": mod["name"],
                        "variants": [{"id": variant_label(p), "files": n} for p, n in sorted(roots.items())]}
            if variant is not None:
                match = [p for p in roots if variant_label(p) == variant]
                if not match:
                    raise ModError("this archive has no variant %r" % variant)
                prefix = match[0]
            else:
                prefix = next(iter(roots))
            keep = [e for e in entries if e.kind == "dir" or _under(safe_parts(e.name), prefix)]
        finally:
            z.close()
        have = installed_gb(game).get(mod["id"])
        name = have["name"] if have else _free_name(game, _suggest_name(mod["name"]), mod["id"])
        meta = {"source": "gamebanana", "mod_id": mod["id"], "file_id": f["id"], "file_date": f["date"], "name": mod["name"], "version": mod["version"],
                "author": mod["author"], "page_url": mod["page_url"], "license": mod["license"][:1000] or "see the mod's page", "md5": f["md5"],
                "label": f["label"], "file_name": f["file"]}
        _stage("unpack")
        res = install(game, fobj, name=name, replace=bool(have) or replace, enable=True, only_prefix=prefix, origin=meta)
        res.update(mod_id=mod["id"], file_id=f["id"], page_url=mod["page_url"], author=mod["author"], updated=bool(have))
        if auto:
            res["picked"] = f
            res["others"] = [x for x in files if x["id"] != f["id"]]
        return res
    finally:
        fobj.close()      # (the file goes with it)


def _under(parts, prefix):
    return tuple(parts[:len(prefix)]) == tuple(prefix)


def _free_name(game, name, mod_id):
    taken = {r["name"].lower() for r in inspect_mods(game)[0]}
    cand, n = name, 1
    while cand.lower() in taken:
        n += 1
        cand = "%s (gb%d)" % (name[:50], mod_id) if n == 2 else "%s (gb%d-%d)" % (name[:46], mod_id, n)
    return cand


def _clean_staging(root):
    """Hidden staging folders of an install that was killed half way (the caller holds the install lock)"""
    try:
        for n in os.listdir(root):
            if n.startswith(STAGING_PREFIX):
                shutil.rmtree(os.path.join(root, n), ignore_errors=True)
    except OSError:
        pass


def _clean_idle(game, st):
    """What a process that was killed (the menu's Cancel) left: old half downloads and staging folders, removed unless an install is running now"""
    root = mods_root(game)
    try:
        if not any(n.startswith(STAGING_PREFIX) for n in os.listdir(root)) and st is None:
            return
    except OSError:
        return
    try:
        with install_lock(root):
            _clean_staging(root)
            if st is not None:
                _clean_downloads(os.path.join(st["cache"], "dl"))
    except ModError:
        pass


def _clean_idle_downloads(game, st):
    _clean_idle(game, st)


def _clean_downloads(folder):
    """Half downloads of an earlier call (a cancelled one) and archives left for a day are removed"""
    try:
        for n in os.listdir(folder):
            p = os.path.join(folder, n)
            if n.endswith(".part") or NOW() - os.path.getmtime(p) > 86400:
                os.remove(p)
    except OSError:
        pass


def _stem(name):
    """A file name without its extension and without version digits: 'gold_v2.zip' and 'gold_v3.zip' share 'gold_v'"""
    base = name.rsplit(".", 1)[0].lower() if "." in name else name.lower()
    return re.sub(r"[\d._ -]+$", "", re.sub(r"\d+", "", base)) or base


def _same_variant(f, label, file_name):
    """True when GameBanana's file f is the installed file's variant: the same label, else the same file-name stem"""
    if label and f["label"].strip().lower() == label.strip().lower():
        return True
    return bool(file_name) and _stem(f["file"]) == _stem(file_name) and _stem(file_name) != ""


def update_for(have, mod):
    """Is there an update for the installed file `have` of the mod GameBanana now shows? A SIBLING variant that is merely newer is not one.
    An update exists when the installed file is no longer among the mod's files (the author replaced it: its variant, by label or file-name
    stem, is offered, else every current file), or when it is still there but the mod's version is not the recorded one and its own variant
    has a newer file"""
    files = mod["files"]
    ok = [f for f in files if f["installable"]]
    none = {"update_available": False, "new_file_id": 0, "new_label": "", "reason": "", "candidates": []}
    if not files:
        return none
    here = [f for f in files if f["id"] == have["file_id"]]
    label, name = have.get("label", ""), have.get("file_name", "")
    if not here:
        same = [f for f in ok if _same_variant(f, label, name)]
        if not ok:
            return none
        pick = same or (ok if len(ok) > 1 else ok[:1])
        return {"update_available": True, "new_file_id": pick[0]["id"] if len(pick) == 1 or same else 0, "new_label": pick[0]["label"] if len(pick) == 1 or same else "",
                "reason": "the file you installed was replaced by its author", "candidates": [f["id"] for f in pick]}
    if have.get("version") and mod["version"] and mod["version"] != have["version"]:
        newer = [f for f in ok if f["id"] != have["file_id"] and f["date"] > have["file_date"] and _same_variant(f, here[0]["label"], here[0]["file"])]
        if newer:
            return {"update_available": True, "new_file_id": newer[0]["id"], "new_label": newer[0]["label"],
                    "reason": "the mod is now version %s (you have %s)" % (mod["version"], have["version"]), "candidates": [f["id"] for f in newer]}
    return none


def gb_updates(game, st):
    """The installed mods that came from GameBanana and whose author has replaced or renewed the installed file (see update_for). One request
    each (cached)"""
    out = []
    for mid, have in sorted(installed_gb(game).items()):
        try:
            mod = parse_mod(gb_json("/Mod/%d/DownloadPage" % mid, st), st)
        except GbUnavailable as e:
            out.append({"mod_id": mid, "name": have["name"], "error": str(e)})
            continue
        u = update_for(have, mod)
        out.append({"mod_id": mid, "name": have["name"], "installed_file_id": have["file_id"], "update_available": u["update_available"],
                    "new_file_id": u["new_file_id"], "new_label": u["new_label"], "reason": u["reason"], "candidates": u["candidates"],
                    "gone": bool(mod["trashed"] or mod["withheld"] or mod["private"])})
    return {"ok": True, "updates": out}


def gb_picture(url, st):
    """The picture at url (an https gamebanana.com address, as a row gave it), cached; returns the cache file's path"""
    if not gb_host_ok(url, st):
        raise ModError("refused: not a GameBanana picture address")
    cp = _cache_path(st, "img", url, "")
    for ext in (".png", ".jpg", ".gif", ".webp"):
        if os.path.isfile(cp + ext):
            return {"ok": True, "path": cp + ext}
    resp, _f = _open(url, st, accept="image/*")
    try:
        body = resp.read(MAX_PICTURE_BYTES + 1)
    except OSError as e:
        raise GbUnavailable("the picture could not be read (%s)" % e)
    finally:
        resp.close()
    if len(body) > MAX_PICTURE_BYTES:
        raise ModError("the picture is too big: not kept")
    ext = (".png" if body[:8] == b"\x89PNG\r\n\x1a\n" else ".jpg" if body[:3] == b"\xff\xd8\xff" else ".gif" if body[:4] == b"GIF8" else
           ".webp" if body[:4] == b"RIFF" and body[8:12] == b"WEBP" else None)
    if ext is None:
        raise ModError("this is not a picture the manager keeps")
    os.makedirs(os.path.dirname(cp), exist_ok=True)
    with open(cp + ext, "wb") as f:
        f.write(body)
    return {"ok": True, "path": cp + ext}


def _progress_line(n, t):
    sys.stderr.write("progress %d %d" % (n, t) + chr(10))
    sys.stderr.flush()


def gb_command(game, a):
    sub = a.args[0] if a.args else ""
    rest = a.args[1:]
    st = gb_settings(game, {"api": a.gb_api, "game": a.gb_game, "extra_hosts": a.gb_host, "cache": a.cache, "adult": True if a.adult else None})
    if sub != "install":
        _clean_idle_downloads(game, st)
    if sub == "list":
        return gb_list(game, st, a.page, a.sort, a.search, a.category)
    if sub == "categories":
        return gb_categories(st)
    if sub == "show" and len(rest) == 1:
        return gb_show(game, st, rest[0])
    if sub == "install" and len(rest) == 1:
        PROGRESS_LINES[0] = bool(a.progress)
        prog = _progress_line if a.progress else None
        return gb_install(game, st, rest[0], a.file if a.file == "auto" or a.file is None else _int(a.file, -1), a.variant, a.replace, prog)
    if sub == "updates":
        return gb_updates(game, st)
    if sub == "picture" and len(rest) == 1:
        return gb_picture(rest[0], st)
    raise ModError("gb needs: list | categories | show <mod id> | install <mod id> [--file id] [--variant name] | updates | picture <url>")


if __name__ == "__main__":
    sys.exit(main())
