# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""Pictures of the Linux launcher's Mods page (builder/linux/mods_page.py, a Tk window) in each state, from synthetic data and the local test
server of tests/test_mod_gamebanana.py. Nothing is downloaded and nothing of the game or of GameBanana is used.

    python -I -B scripts/mods_page_shots.py <output folder> [--width 1000 --height 640]

How a picture is made: the page is built in a real, visible Tk window on this PC (Windows or X11), the window is raised on top, and the pixels
of its client area are read back from the screen with the GDI (Windows, ctypes) and written as a PNG by this file (zlib: no image library
is needed). On a PC with no display it stops and says so. It also prints the size the page asks for, which must fit a 1366x768 screen."""
import argparse
import importlib.util
import os
import struct
import sys
import tempfile
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))


def png_bytes(w, h, rows):
    """rows: bytes of w*3 per row"""
    raw = b"".join(b"\0" + r for r in rows)

    def chunk(kind, data):
        c = struct.pack(">I", len(data)) + kind + data
        return c + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b"")


def swatch(seed, w=220, h=165):
    """A synthetic picture for a mod row: a diagonal gradient whose colours come from the seed (no real artwork)"""
    rows = []
    r0, g0, b0 = (seed * 53) % 200 + 30, (seed * 97) % 200 + 30, (seed * 29) % 200 + 30
    for y in range(h):
        row = bytearray()
        for x in range(w):
            t = (x + y) / (w + h)
            row += bytes((min(255, int(r0 * (1 - t) + 255 * t)), min(255, int(g0 * t + 40)), min(255, int(b0 * (1 - t) + 60 * t))))
        rows.append(bytes(row))
    return png_bytes(w, h, rows)


def grab(x, y, w, h):
    """The screen's pixels at (x, y, w, h) as PNG bytes (Windows GDI)"""
    import ctypes
    from ctypes import wintypes
    user32, gdi32 = ctypes.windll.user32, ctypes.windll.gdi32
    hdc = user32.GetDC(0)
    mem = gdi32.CreateCompatibleDC(hdc)
    bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
    gdi32.SelectObject(mem, bmp)
    gdi32.BitBlt(mem, 0, 0, w, h, hdc, x, y, 0x00CC0020)

    class BIH(ctypes.Structure):
        _fields_ = [("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG), ("biHeight", wintypes.LONG), ("biPlanes", wintypes.WORD),
                    ("biBitCount", wintypes.WORD), ("biCompression", wintypes.DWORD), ("biSizeImage", wintypes.DWORD),
                    ("biXPelsPerMeter", wintypes.LONG), ("biYPelsPerMeter", wintypes.LONG), ("biClrUsed", wintypes.DWORD),
                    ("biClrImportant", wintypes.DWORD)]
    bih = BIH(ctypes.sizeof(BIH), w, -h, 1, 32, 0, 0, 0, 0, 0, 0)
    buf = ctypes.create_string_buffer(w * h * 4)
    gdi32.GetDIBits(mem, bmp, 0, h, buf, ctypes.byref(bih), 0)
    gdi32.DeleteObject(bmp)
    gdi32.DeleteDC(mem)
    user32.ReleaseDC(0, hdc)
    data = buf.raw
    rows = []
    for j in range(h):
        line = data[j * w * 4:(j + 1) * w * 4]
        rgb = bytearray(w * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = line[2::4], line[1::4], line[0::4]
        rows.append(bytes(rgb))
    return png_bytes(w, h, rows)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--width", type=int, default=1000)
    ap.add_argument("--height", type=int, default=640)
    a = ap.parse_args()
    if os.name == "nt":
        import ctypes
        try:
            ctypes.windll.shcore.SetProcessDpiAwareness(1)    # (real pixels: what is read back is what Tk drew)
        except Exception:
            pass
    import tkinter as tk
    import test_mod_gamebanana as gbt
    spec = importlib.util.spec_from_file_location("mods_page_shots_page", ROOT / "builder" / "linux" / "mods_page.py")
    mods_page = importlib.util.module_from_spec(spec)
    sys.modules["mods_page_shots_page"] = mods_page
    spec.loader.exec_module(mods_page)
    mods = gbt.mods
    mods.MIN_INTERVAL = 0
    os.makedirs(a.out, exist_ok=True)
    srv = gbt.Server()
    base_route = srv.route

    def route(h, path, q):
        if path.startswith("/img/"):
            return srv.send(h, 200, swatch(int("".join(c for c in path if c.isdigit()) or "1")), "image/png")
        return base_route(h, path, q)
    srv.route = route
    with tempfile.TemporaryDirectory() as tmp:
        try:
            scenes(a, tk, gbt, mods_page, mods, srv, tmp)
        finally:
            srv.close()


def put(path, data=b"x"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode("utf-8"))


def scenes(a, tk, gbt, mods_page, mods, srv, tmp):
    import json
    g = os.path.join(tmp, "game")
    mp = os.path.join(g, "mods")
    ips = gbt.ips
    # six installed mods: on, on with a conflict, off, a code mod (rebuild needed), a GameBanana one with its record, a hand-made one with a subsdk
    put(os.path.join(mp, "Alpha Textures", "romfs", "UI", "menu.zs"), b"a" * 3000)
    put(os.path.join(mp, "Alpha Textures", "romfs", "Tex", "link.zs"), b"a" * 90000)
    put(os.path.join(mp, "Alpha Textures", "mod.json"), json.dumps({"name": "Alpha Textures", "version": "1.2", "author": "Invented Author"}))
    put(os.path.join(mp, "Bravo UI", "romfs", "UI", "menu.zs"), b"b" * 4000)
    put(os.path.join(mp, "Bravo UI", "readme.txt"), b"Bravo's invented read-me.")
    put(os.path.join(mp, "-Charlie Sounds", "romfs", "Sound", "a.bin"), b"c" * 2_500_000)
    put(os.path.join(mp, "Delta Gameplay", "exefs", gbt.BID + ".ips"), ips(0x200, b"\x01\x02"))
    put(os.path.join(mp, "Echo Models", "romfs", "Model", "e.zs"), b"e" * 120000)
    put(os.path.join(mp, "Echo Models", ".heylisten.json"), json.dumps({"source": "gamebanana", "mod_id": 1, "file_id": 21, "file_date": 100, "name": "Echo Models",
                                                                      "version": "2.0", "author": "Another Invented Author", "page_url": "https://gamebanana.com/mods/1"}))
    put(os.path.join(mp, "Foxtrot Hook", "exefs", "subsdk4"), b"n" * 64)
    put(os.path.join(mp, "Foxtrot Hook", "exefs", "ab" * 20 + ".ips"), ips(0x300, b"\x09"))
    ov = {"api": srv.base + "/apiv11", "extra_hosts": [srv.hostport], "cache": os.path.join(tmp, "cache")}
    model = mods_page.ModsModel(g, core=mods, gb_overrides=ov)
    # the service's fixtures
    cats = ["Gameplay Things", "UI Things"]
    for i in range(1, 16):
        srv.index.append(srv.record(i, ["Pretty Sky Textures", "Faster Menus", "Gold Boots Recolour", "Invented Soundtrack", "Wide Camera Tweak"][i % 5] + " %d" % i,
                                    _nLikeCount=i * 7, _tsDateUpdated=1_760_000_000 + i * 86400, _sVersion="1.%d" % (i % 4),
                                    _aRootCategory={"_idRow": 5 + i % 2, "_sName": cats[i % 2]}, _bIsObsolete=(i == 6),
                                    _aPreviewMedia={"_aImages": [{"_sBaseUrl": srv.base + "/img", "_sFile220": "%d.png" % i}]}))
    srv.index[0] = srv.record(1, "Echo Models Remastered Edition With A Very Long Name To Test Wrapping", _tsDateUpdated=1_790_000_000,
                              _aPreviewMedia={"_aImages": [{"_sBaseUrl": srv.base + "/img", "_sFile220": "1.png"}]})
    f1 = srv.add_file(21, "echo_standard.zip", {"Echo Models/romfs/Model/e.zs": b"1"}, date=100, label="Standard")
    f2 = srv.add_file(22, "echo_hd.zip", {"Echo Models/romfs/Model/e.zs": b"22"}, date=1_790_000_000, label="High detail (needs 8 GB of video memory)")
    f3 = srv.add_file(23, "echo_lite.zip", {"Echo Models/romfs/Model/e.zs": b"3"}, date=1_780_000_000, label=gbt.DROP)
    srv.add_mod(1, "Echo Models Remastered Edition With A Very Long Name To Test Wrapping", [f1, f2, f3], _sVersion="2.1",
                _sText="<p>Invented description of the mod, in a paragraph that is long enough to wrap in the text box. It says what it changes, "
                       "which areas it touches and how to report a problem.</p><ul><li>First invented point</li><li>Second invented point</li></ul>",
                _sLicense="<p>Free to use, credit the author, do not re-upload.</p>")
    hook = srv.add_file(41, "hook.zip", {"0123456789ABCDEF/Hook Mod/exefs/subsdk7": b"n", "0123456789ABCDEF/Hook Mod/mod.toml":
                                         b'name = "Hook"\n[relations]\nrequires = ["invented-core@2.0"]\n'}, date=50, label="Loader mod")
    srv.add_mod(3, "A Mod With A Code Module", [hook])
    srv.index[2] = srv.record(3, "A Mod With A Code Module")

    root = tk.Tk()
    root.title("HeyListen: mods")
    root.geometry("%dx%d+20+20" % (a.width, a.height))
    root.attributes("-topmost", True)

    class App:
        scale = 1.0

        def px(self, n):
            return n

        def rebuild(self, folder, on):
            pass
    page = mods_page.ModsPage(root, App(), g, model=model, sync=True, on_close=lambda: None)
    page.pack(fill="both", expand=True)
    shots = []

    def snap(widget, name):
        widget.update_idletasks()
        widget.update()
        time.sleep(0.4)
        widget.update()
        x, y, w, h = widget.winfo_rootx(), widget.winfo_rooty(), widget.winfo_width(), widget.winfo_height()
        data = grab(x, y, w, h)
        with open(os.path.join(a.out, name), "wb") as f:
            f.write(data)
        shots.append((name, w, h))
        print("%s  %dx%d" % (name, w, h))

    root.update()
    print("the page asks for %dx%d (a 1366x768 screen has about 1366x720 free)" % (page.winfo_reqwidth(), page.winfo_reqheight()))
    snap(root, "01-installed-list.png")
    # (the same list after the rebuild banner's button would be pressed is the launcher's own progress page: not drawn here)
    page.notebook.select(page.tab_browse)
    page.loaded = False
    page.first_browse()
    page.pump_once()
    snap(root, "02-browse-results.png")
    page.q.set("Menus")
    page.sort.set("Most liked")
    page.cat.set("UI Things")
    page.search()
    snap(root, "03-browse-search-sort-category.png")
    page.q.set("")
    page.sort.set("Newest")
    page.cat.set("All categories")
    page.search()
    d = model.gb_show(1)
    page.detail_window(d)
    win = [w for w in page.winfo_children() if isinstance(w, tk.Toplevel)][-1]
    win.geometry("+60+40")
    win.attributes("-topmost", True)
    snap(win, "04-detail-three-files.png")
    prog = tk.StringVar()
    from tkinter import ttk
    bar = ttk.Progressbar(win)
    win.destroy()
    d3 = model.gb_show(3)
    page.detail_window(d3)
    win = [w for w in page.winfo_children() if isinstance(w, tk.Toplevel)][-1]
    win.geometry("+60+40")
    win.attributes("-topmost", True)
    widgets = [x for x in win.winfo_children()[0].winfo_children()]
    # find the progress text label and the bar the window made, then press Install
    inst = [b for b in _all(win) if b.winfo_class() == "TButton" and str(b.cget("text")) == "Install"][0]
    inst.invoke()
    page.pump_once()
    snap(win, "05-subsdk-refusal.png")
    win.destroy()
    # an update available: the installed Echo Models is file 21; its author replaced it (file 21 is no longer listed)
    srv.mods[1]["_aFiles"] = [f2, f3]
    page.model.core.NOW = lambda: time.time() + 3600
    page.q.set("Echo")
    page.search()
    page.check_updates()
    page.model.core.NOW = time.time
    snap(root, "06-update-available.png")
    page.notebook.select(page.tab_installed)
    page.refresh()
    # the service down
    page.model.gb_overrides = {"api": "http://127.0.0.1:9/apiv11", "extra_hosts": ["127.0.0.1:9"], "cache": os.path.join(os.path.dirname(g), "c2")}
    page.notebook.select(page.tab_browse)
    page.search()
    snap(root, "07-service-down.png")
    root.destroy()
    print("done: %d pictures in %s" % (len(shots), a.out))


def _all(w):
    out = []
    for c in w.winfo_children():
        out.append(c)
        out += _all(c)
    return out


if __name__ == "__main__":
    main()
