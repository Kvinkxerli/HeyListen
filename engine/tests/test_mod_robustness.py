# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""Game-free: what the mod manager does when things go wrong. (a) GameBanana's list with an empty `_aRecords`, `_bIsComplete` false on the last
page, a missing `_aMetadata`, records that are not objects; (b) an archive over the size cap: the message names the cap and the setting
(from a file, from GameBanana, from the command line with the setting in mods.json); (c) a download cancelled half way, in the process
(the progress callback stops it) and by killing the process (the C# launcher's Cancel): nothing is left in mods/.cache/gb/dl; (d) two
installs at once (a double click, or two launchers): the second is refused with a sentence, in one process, across processes, and from the
Tk page; (e) a mods folder that cannot be written (full disk, read-only, no permission): a plain sentence and nothing half written.
Synthetic fixtures and a server on localhost only.

python -I -B tests/test_mod_robustness.py
"""
import contextlib
import errno
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
import test_mod_gamebanana as gbt  # noqa: E402

mods = gbt.mods
mods.MIN_INTERVAL = 0
check, refuses, make_zip = gbt.check, gbt.refuses, gbt.make_zip
SCRIPT = str(ROOT / "builder" / "py" / "hookshot_builder" / "mods.py")


def put(path, data=b"x"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode("utf-8"))


class Srv(gbt.Server):
    """The test server with an override table for any path, and a slow download that sends a megabyte at a time"""

    def __init__(self):
        super().__init__()
        self.override = {}
        self.slow = set()

    def route(self, h, path, q):
        if path in self.override:
            status, body = self.override[path]
            return self.send(h, status, body if isinstance(body, bytes) else json.dumps(body).encode())
        parts = path.strip("/").split("/")
        if parts[0] == "dl" and int(parts[1]) in self.slow:
            data = self.files[int(parts[1])]
            try:
                h.send_response(200)
                h.send_header("Content-Type", "application/zip")
                h.send_header("Content-Length", str(len(data)))
                h.end_headers()
                for i in range(0, len(data), 1 << 20):
                    h.wfile.write(data[i:i + (1 << 20)])
                    h.wfile.flush()
                    time.sleep(0.25)
            except OSError:
                pass      # (the client went away: that is the test)
            return None
        return super().route(h, path, q)


def listing(folder):
    return sorted(os.path.relpath(os.path.join(d, f), folder) for d, _ds, fs in os.walk(folder) for f in fs) if os.path.isdir(folder) else []


def main():
    srv = Srv()
    try:
        run(srv)
    finally:
        srv.close()
    print("mod manager robustness: ok")


def run(srv):
    with tempfile.TemporaryDirectory() as tmp:
        g = os.path.join(tmp, "game")
        mp = os.path.join(g, "mods")
        os.makedirs(mp)
        cache = os.path.join(tmp, "cache")
        st = mods.gb_settings(g, {"api": srv.base + "/apiv11", "extra_hosts": [srv.hostport], "cache": cache})
        clock = [5000.0]
        mods.NOW = lambda: clock[0]

        # --- (a) the list, in the shapes GameBanana may answer ---------------------------------------------------------------------------------
        idx = "/apiv11/Mod/Index"
        rec = srv.record(1, "Invented One")

        def listed(body, page=1):
            srv.override[idx] = (200, body)
            clock[0] += 1000      # (past the cache)
            return mods.gb_list(g, st, page=page)
        r = listed({"_aMetadata": {"_nRecordCount": 15, "_nPerpage": 15, "_bIsComplete": False}, "_aRecords": []}, page=2)
        check("the last page with no records and _bIsComplete false: no rows, one page, no error", r["ok"] and r["mods"] == [] and r["pages"] == 1 and r["complete"] is False)
        r = listed({"_aMetadata": {"_nRecordCount": 40, "_nPerpage": 15, "_bIsComplete": False}, "_aRecords": [rec]})
        check("records with _bIsComplete false are listed, and there are three pages", len(r["mods"]) == 1 and r["pages"] == 3 and r["complete"] is False)
        r = listed({"_aRecords": [rec]})
        check("no _aMetadata at all: the rows are listed, one page", len(r["mods"]) == 1 and r["pages"] == 1 and r["total"] == 0)
        r = listed({})
        check("an empty object: nothing found, no error", r["mods"] == [] and r["pages"] == 1)
        r = listed({"_aMetadata": None, "_aRecords": None})
        check("nulls: nothing found, no error", r["mods"] == [])
        r = listed({"_aMetadata": {"_nRecordCount": "many", "_nPerpage": 0}, "_aRecords": ["x", 5, None, [], {}, {"_idRow": 0}, rec]})
        check("records that are not objects, without an id, and a size that is not a number: skipped, the good one is listed", [m["id"] for m in r["mods"]] == [1] and r["pages"] == 1)
        r = listed({"_aMetadata": {"_nRecordCount": 215, "_nPerpage": 15, "_bIsComplete": True}, "_aRecords": [rec]})
        check("215 records at 15 a page are 15 pages", r["pages"] == 15)
        srv.override[idx] = (200, b"[1, 2, 3]")
        clock[0] += 1000
        check("a JSON list instead of an object: no crash", mods.gb_list(g, st)["mods"] == [])
        del srv.override[idx]

        # --- (b) an archive over the size cap names the cap and the setting -----------------------------------------------------------------------
        big = os.path.join(tmp, "big.zip")
        open(big, "wb").write(_stored_zip({"Big/romfs/x.bin": os.urandom(4 << 20)}))
        saved = mods.MAX_ARCHIVE_BYTES
        try:
            mods.MAX_ARCHIVE_BYTES = 3 << 20
            msg = refuses("a local archive over the cap", lambda: mods.install(g, big), "3 MB", "limits.max_archive_bytes", "mods.json")
            check("nothing was installed", listing(mp) == [])
            f = srv.add_file(51, "big.zip", open(big, "rb").read())
            srv.add_mod(51, "Big Mod", [f])
            refuses("a GameBanana file over the cap, before any download", lambda: mods.gb_install(g, st, 51), "3 MB", "limits.max_archive_bytes")
            check("and nothing was asked for", not any(p.startswith("/dl/") for p in srv.log))
            d = mods.gb_show(g, st, 51)
            check("the refusal is on the file's row", "limits.max_archive_bytes" in d["files"][0]["refusal"])
        finally:
            mods.MAX_ARCHIVE_BYTES = saved
        json.dump({"limits": {"max_archive_bytes": 3 << 20}}, open(os.path.join(mp, "mods.json"), "w"))
        out = subprocess.run([sys.executable, "-I", "-B", SCRIPT, "install", big, "--game", g], capture_output=True, text=True)
        err = json.loads(out.stdout)["error"]
        check("the command line takes the cap from mods.json and names it", out.returncode == 1 and "3 MB" in err and "limits.max_archive_bytes" in err)
        os.remove(os.path.join(mp, "mods.json"))
        for what, limit, entries, word in (("files", "MAX_FILES", {"A/romfs/%d" % i: b"1" for i in range(4)}, "limits.max_files"),
                                           ("one file", "MAX_FILE_BYTES", {"A/romfs/f": os.urandom(5000)}, "limits.max_file_bytes"),
                                           ("the total", "MAX_TOTAL_BYTES", {"A/romfs/f": os.urandom(5000), "A/romfs/g": os.urandom(5000)}, "limits.max_total_bytes")):
            z = os.path.join(tmp, "cap.zip")
            open(z, "wb").write(make_zip(entries))
            old = getattr(mods, limit)
            setattr(mods, limit, {"MAX_FILES": 3, "MAX_FILE_BYTES": 3000, "MAX_TOTAL_BYTES": 6000}[limit])
            try:
                refuses("the cap on " + what, lambda: mods.install(g, z), word)
            finally:
                setattr(mods, limit, old)

        # --- (c) a download cancelled half way leaves nothing -------------------------------------------------------------------------------------
        data = _stored_zip({"Slow/romfs/s.bin": os.urandom(3 << 20)})
        f = srv.add_file(61, "slow.zip", data)
        srv.add_mod(61, "Slow Mod", [f])
        srv.slow.add(61)
        dl = os.path.join(cache, "dl")
        seen = []

        def stop(n, t):
            seen.append(n)
            if n < t:
                raise mods.ModError("cancelled: nothing was installed")
        refuses("the progress callback cancels the download", lambda: mods.gb_install(g, st, 61, progress=stop), "cancelled")
        check("it stopped part way", seen and seen[0] < len(data))
        check("nothing is left in mods/.cache/gb/dl, nothing in the mods folder", listing(dl) == [] and [x for x in listing(mp) if not x.startswith(".")] == [])
        # the process is killed (the C# launcher's Cancel): its half file stays until the next gb command, which removes it
        opts = ["--game", g, "--gb-api", srv.base + "/apiv11", "--gb-host", srv.hostport, "--cache", cache]
        p = subprocess.Popen([sys.executable, "-I", "-B", SCRIPT, "gb", "install", "61", "--file", "61", "--progress"] + opts, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        got = ""
        t0 = time.time()
        while "progress" not in got and time.time() - t0 < 20:
            got += p.stderr.readline()
        p.kill()
        p.wait()
        p.stdout.close()
        p.stderr.close()
        check("the killed process had started to download", "progress" in got)
        time.sleep(0.3)
        check("killed half way: nothing is left in dl at once (the download file goes with the process)", listing(dl) == [])
        out = subprocess.run([sys.executable, "-I", "-B", SCRIPT, "gb", "categories"] + opts, capture_output=True, text=True)
        check("the next gb command cleans the leftovers", out.returncode == 0 and listing(dl) == [])
        srv.slow.discard(61)
        check("and the lock the killed process held is free again: the same install now works", mods.gb_install(g, st, 61)["ok"])
        mods.cmd_remove(g, "Slow Mod")

        # --- (d) two installs at once: the second is refused ----------------------------------------------------------------------------------------
        z = os.path.join(tmp, "two.zip")
        open(z, "wb").write(make_zip({"Two/romfs/a": b"1"}))
        entered, release = threading.Event(), threading.Event()

        def holder():
            with mods.install_lock(mods.mods_root(g)):
                entered.set()
                release.wait(20)
        th = threading.Thread(target=holder)
        th.start()
        entered.wait(5)
        refuses("a second install in the same process (a double click)", lambda: mods.install(g, z), "already running")
        refuses("a second GameBanana install in the same process, before any download", lambda: mods.gb_install(g, st, 1), "already running")
        out = subprocess.run([sys.executable, "-I", "-B", SCRIPT, "install", z, "--game", g], capture_output=True, text=True)
        check("a second install from another process (the other launcher) is refused with a sentence", out.returncode == 1 and
              "already running" in json.loads(out.stdout)["error"] and "Two" not in os.listdir(mp))
        out = subprocess.run([sys.executable, "-I", "-B", SCRIPT, "gb", "install", "1", "--file", "1"] + opts, capture_output=True, text=True)
        check("the same for gb install", out.returncode == 1 and "already running" in json.loads(out.stdout)["error"])
        check("reading and switching mods are not blocked while an install runs", mods.cmd_list(g)["ok"])
        release.set()
        th.join()
        check("when the first one is over the lock is free", mods.install(g, z)["installed"] == ["Two"])
        mods.cmd_remove(g, "Two")
        # the Tk page: a double click on Install
        try:
            import tkinter as tk
            root = tk.Tk()
        except Exception as e:
            print("note: no Tk window here (%s): the page's double-click case is skipped" % str(e)[:60])
        else:
            root.withdraw()
            try:
                page_double_click(root, g, srv, st)
            finally:
                root.destroy()

        # --- (e) a mods folder that cannot be written ----------------------------------------------------------------------------------------------
        z = os.path.join(tmp, "e.zip")
        open(z, "wb").write(make_zip({"Disk/romfs/a": b"1", "Disk/romfs/b": b"22", "Disk/readme.txt": b"r"}))
        before = listing(g)
        real_copy = mods._copy_stream
        calls = [0]

        def full_disk(src, dst, cap, budget):
            calls[0] += 1
            if calls[0] == 2:
                raise OSError(errno.ENOSPC, "No space left on device")
            return real_copy(src, dst, cap, budget)
        mods._copy_stream = full_disk
        try:
            msg = refuses("a full disk in the middle of an install", lambda: mods.install(g, z), "disk is full", "nothing was installed")
        finally:
            mods._copy_stream = real_copy
        check("nothing half written: no mod, no staging folder, no order file", listing(g) == before and not [n for n in os.listdir(mp) if n.startswith(".installing")])
        check("the OS's own text is not in the sentence", "errno" not in msg.lower() and "No space" not in msg)
        real_mkdir = os.mkdir

        def denied(path, *a, **k):
            if ".installing" in str(path):
                raise PermissionError(errno.EACCES, "Permission denied", str(path))
            return real_mkdir(path, *a, **k)
        os.mkdir = denied
        try:
            refuses("a mods folder with no permission", lambda: mods.install(g, z), "cannot write", "read-only")
        finally:
            os.mkdir = real_mkdir
        check("nothing was changed", listing(g) == before)
        buf = io.StringIO()
        os.mkdir = denied
        try:
            with contextlib.redirect_stdout(buf):
                code = mods.main(["install", z, "--game", g])
        finally:
            os.mkdir = real_mkdir
        res = json.loads(buf.getvalue())
        check("through the command line: JSON, exit 1, a plain sentence", code == 1 and res["ok"] is False and "cannot write" in res["error"])
        put(os.path.join(mp, "Sw", "romfs", "a"), b"1")
        real_rename = os.rename

        def no_rename(a, b, *k):
            raise OSError(errno.EROFS, "Read-only file system")
        os.rename = no_rename
        try:
            refuses("switching a mod on a read-only disk", lambda: mods.cmd_disable(g, "Sw"), "read-only", "nothing")
            refuses("removing a mod on a read-only disk", lambda: mods.cmd_remove(g, "Sw"), "read-only")
        finally:
            os.rename = real_rename
        check("the mod is where it was", os.path.isdir(os.path.join(mp, "Sw")) and not os.path.exists(os.path.join(mp, "-Sw")))
        real_makedirs = os.makedirs

        def no_space(path, *a, **k):
            if os.sep + "dl" in str(path) or str(path).endswith("dl"):
                raise OSError(errno.ENOSPC, "No space left on device")
            return real_makedirs(path, *a, **k)
        f = srv.add_file(71, "ok.zip", {"Okay/romfs/a": b"1"})
        srv.add_mod(71, "Okay Mod", [f])
        os.makedirs = no_space
        try:
            refuses("a full disk for the download", lambda: mods.gb_install(g, st, 71), "disk is full")
        finally:
            os.makedirs = real_makedirs
        check("no mod from it", "Okay Mod" not in os.listdir(mp))
        check("and it installs once the disk allows", mods.gb_install(g, st, 71)["ok"])
        if os.name != "nt" and hasattr(os, "geteuid") and os.geteuid() != 0:
            os.chmod(mp, 0o555)
            try:
                refuses("a really read-only mods folder", lambda: mods.install(g, z), "read-only")
            finally:
                os.chmod(mp, 0o755)
        plain = [mods.plain_oserror(OSError(c, "x")) for c in (errno.ENOSPC, errno.EACCES, errno.EROFS, errno.EIO)]
        check("every disk error has a sentence that says nothing was changed", all("Nothing" in x for x in plain))


def _stored_zip(entries):
    import io as _io
    import zipfile
    buf = _io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_STORED) as z:
        for n, d in entries.items():
            z.writestr(n, d)
    return buf.getvalue()


def page_double_click(root, g, srv, st):
    """The Tk page, not in sync mode: the Install button pressed twice. The model blocks inside the first install; the second press is refused"""
    spec = importlib.util.spec_from_file_location("mods_page_robust", ROOT / "builder" / "linux" / "mods_page.py")
    mp = importlib.util.module_from_spec(spec)
    sys.modules["mods_page_robust"] = mp
    spec.loader.exec_module(mp)
    import tkinter as tk
    from tkinter import ttk
    gate, started = threading.Event(), threading.Event()
    calls = []

    class Slow(mp.ModsModel):
        def gb_install(self, mod_id, file_id=None, variant=None, progress=None):
            calls.append(file_id)
            started.set()
            gate.wait(10)
            return {"ok": True, "installed": ["X"], "warnings": []}

    class App:
        scale = 1.0

        def px(self, n):
            return n
    model = Slow(g, core=mods, gb_overrides={"api": srv.base + "/apiv11", "extra_hosts": [srv.hostport], "cache": os.path.join(os.path.dirname(g), "c9")})
    page = mp.ModsPage(root, App(), g, model=model, sync=False)
    win = tk.Toplevel(page)
    prog = tk.StringVar()
    bar = ttk.Progressbar(win)
    d = {"id": 1}
    page.install_gb(d, 5, win, prog, bar)
    started.wait(5)
    page.install_gb(d, 5, win, prog, bar)       # (the double click)
    check("the second press is refused with a sentence, not queued", "already running" in prog.get() and calls == [5])
    gate.set()
    t0 = time.time()
    while page.installing and time.time() - t0 < 10:
        root.update()
        time.sleep(0.05)
    root.update()
    check("the first one finishes and the page accepts an install again", not page.installing and "Installed" in prog.get())
    gate.clear()
    win.destroy()
    page.destroy()


if __name__ == "__main__":
    main()
