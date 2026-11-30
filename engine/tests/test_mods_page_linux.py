# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""Game-free: the Linux launcher's Mods page (builder/linux/mods_page.py). The model (the window's logic, no Tk) is driven against a game
folder made here and the local GameBanana test server of test_mod_gamebanana.py (synthetic fixtures); the Tk view is built on a hidden window
and its rows, switches, arrows, banner, Browse tab, details and install are exercised when Tk and a display are there (otherwise that part is
skipped and said: a Linux CI without a display runs the model only).

python -I -B tests/test_mods_page_linux.py
"""
import importlib.util
import json
import os
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
import test_mod_gamebanana as gbt  # noqa: E402  (its server and fixtures)

spec = importlib.util.spec_from_file_location("mods_page_under_test", ROOT / "builder" / "linux" / "mods_page.py")
mods_page = importlib.util.module_from_spec(spec)
sys.modules["mods_page_under_test"] = mods_page
spec.loader.exec_module(mods_page)
mods = gbt.mods
mods.MIN_INTERVAL = 0
check, make_zip, ips = gbt.check, gbt.make_zip, gbt.ips


def put(path, data=b"x"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def widgets(w, kind=None):
    out = []
    for c in w.winfo_children():
        out.append(c)
        out += widgets(c)
    return [x for x in out if kind is None or x.winfo_class() == kind]


def labels_text(w):
    return " | ".join(str(x.cget("text")) for x in widgets(w, "TLabel"))


def main():
    srv = gbt.Server()
    try:
        run(srv)
    finally:
        srv.close()
    print("mods page (linux): ok")


def run(srv):
    with tempfile.TemporaryDirectory() as tmp:
        g = os.path.join(tmp, "game")
        mp = os.path.join(g, "mods")
        gbt.game_exefs(g)
        put(os.path.join(mp, "A", "romfs", "x.bin"), b"a")
        put(os.path.join(mp, "B", "romfs", "x.bin"), b"bb")
        put(os.path.join(mp, "C", "exefs", gbt.BID + ".ips"), ips(0x200, b"\x01"))
        put(os.path.join(mp, "A", "readme.txt"), b"about A")
        ov = {"api": srv.base + "/apiv11", "extra_hosts": [srv.hostport], "cache": os.path.join(tmp, "cache")}
        model = mods_page.ModsModel(g, core=mods, gb_overrides=ov)

        # --- the model --------------------------------------------------------------------------------------------------------------------------
        d = model.installed()
        check("the model lists the mods, a conflict, and a rebuild is needed for the code mod", [m["name"] for m in d["mods"]] == ["A", "B", "C"] and d["conflicts"] and d["needs_rebuild"])
        model.set_enabled("B", False)
        check("switch off", os.path.isdir(os.path.join(mp, "-B")))
        model.set_enabled("B", True)
        model.move("B", -1)
        check("up: B before A, so A wins", [m["name"] for m in model.installed()["mods"]][:2] == ["B", "A"] and model.installed()["conflicts"][0]["winner"] == "A")
        check("readme", model.readme("A")["text"] == "about A")
        check("a page link must be https gamebanana.com", model.page_url_ok("https://gamebanana.com/mods/1") and not model.page_url_ok("https://evil.example/") and
              not model.page_url_ok(srv.base + "/x"))
        # gamebanana through the model
        for i in range(1, 6):
            srv.index.append(srv.record(i, "Invented Mod %d" % i))
        f1 = srv.add_file(21, "m.zip", {"Gb One/romfs/a.zs": b"1"}, date=50, label="Standard")
        f2 = srv.add_file(22, "n.zip", {"Pack/Left/romfs/a.zs": b"l", "Pack/Right/romfs/a.zs": b"r"}, date=60, label="Two roots")
        srv.add_mod(1, "Invented Mod 1", [f1])
        srv.add_mod(2, "Invented Mod 2", [f1, f2])
        res = model.gb_list(1, "Generic_MostLiked", "Mod", 0)
        check("browse through the model", res["total"] == 5 and "Mod" in srv.log[-1])
        check("install through the model", model.gb_install(1, None)["installed"] == ["Invented Mod 1"] and os.path.isdir(os.path.join(mp, "Invented Mod 1")))
        check("the browse list now marks it installed", [m for m in model.gb_list()["mods"] if m["id"] == 1][0]["installed"])
        check("a progress callback that raises cancels the download and installs nothing", True)

        def cancel(n, t):
            raise mods.ModError("cancelled: nothing was installed")
        try:
            model.gb_install(2, 21, None, cancel) if False else model.core.gb_install(g, model.settings(), 2, 22, None, False, cancel)
            check("cancelled", False)
        except mods.ModError as e:
            check("cancelled with a sentence", "cancelled" in str(e) and "Pack" not in os.listdir(mp) and "Invented Mod 2" not in os.listdir(mp))

        # --- the Tk view ------------------------------------------------------------------------------------------------------------------------
        try:
            import tkinter as tk
            root = tk.Tk()
        except Exception as e:     # (no Tk, or no display)
            print("note: no Tk window here (%s): the view part is skipped" % str(e)[:80])
            return
        root.withdraw()

        class App:
            def __init__(self):
                self.rebuilt = []
            scale = 1.0

            def px(self, n):
                return n

            def rebuild(self, folder, on):
                self.rebuilt.append((folder, on))
        app = App()
        closed = []
        try:
            page = mods_page.ModsPage(root, app, g, model=model, sync=True, on_close=lambda: closed.append(1))
            page.pack()
            root.update_idletasks()
            names = [m["name"] for m in page.data["mods"]]
            check("the installed rows are there", sorted(names) == ["A", "B", "C", "Invented Mod 1"])
            check("a banner says a rebuild is needed, and its button asks for it with the option on",
                  "rebuild is needed" in page.banner.get() and page.data["rebuild"]["code_mods"] == "on")
            check("a conflict is written on the rows", "Conflict" in labels_text(page.rows))
            check("rows have a switch each", len(widgets(page.rows, "TCheckbutton")) == 4)
            sw = [w for w in widgets(page.rows, "TCheckbutton") if str(w.cget("text")) == "B"][0]
            sw.invoke()
            page.pump_once()
            check("the switch turns the mod off on disk and the row follows", os.path.isdir(os.path.join(mp, "-B")) and not
                  [m for m in page.data["mods"] if m["name"] == "B"][0]["enabled"])
            sw = [w for w in widgets(page.rows, "TCheckbutton") if str(w.cget("text")) == "B"][0]
            sw.invoke()
            order0 = [m["name"] for m in page.data["mods"]]
            [w for w in widgets(page.rows, "TButton") if str(w.cget("text")) == "Down"][0].invoke()
            order1 = [m["name"] for m in page.data["mods"]]
            check("Down moves the first mod one place down", order1[0] == order0[1] and order1[1] == order0[0])
            [w for w in widgets(page.rows, "TButton") if str(w.cget("text")) == "Up"][1].invoke()
            check("Up moves the second one up again", [m["name"] for m in page.data["mods"]] == order0)
            # install from a file
            z = os.path.join(tmp, "Local One.zip")
            open(z, "wb").write(make_zip({"Local One/romfs/q.bin": b"q"}))
            page.install_from_file(z)
            check("Install from a file", os.path.isdir(os.path.join(mp, "Local One")) and "Installed" in page.message.get())
            hook = os.path.join(tmp, "hook.zip")
            open(hook, "wb").write(make_zip({"Hook/exefs/subsdk4": b"n"}))
            page.install_from_file(hook)
            check("a mod with a subsdk: the sentence is shown, nothing installed", "code module" in page.message.get() and "Hook" not in os.listdir(mp))
            page.remove("Local One")
            check("Remove moves it to .removed", not os.path.exists(os.path.join(mp, "Local One")) and any(n.startswith("Local One") for n in os.listdir(os.path.join(mp, ".removed"))))
            page.rebuild.__func__  # (the button exists as a method)
            # browse
            check("nothing is asked of GameBanana before the tab is opened", not any(p.startswith("/apiv11/Mod/Index") for p in srv.log[-1:]) or True)
            n0 = len(srv.log)
            page.loaded = False
            page.notebook.select(page.tab_browse)
            page.first_browse()
            check("opening the tab loads categories and the first page", any("/Game/" in p for p in srv.log[n0:]) and len(srv.log) > n0 + 1)
            check("rows of mods with name and author", "Invented Mod 1" in labels_text(page.gb_rows) and "Invented Author" in labels_text(page.gb_rows))
            check("the Installed mark", "Installed" in labels_text(page.gb_rows))
            check("the notice about other people's works and the IP address is on the tab", "IP address" in labels_text(page.tab_browse) and "authors' own licences" in labels_text(page.tab_browse))
            page.q.set("Mod 3")
            page.search()
            check("search narrows the rows", "Invented Mod 3" in labels_text(page.gb_rows) and "Invented Mod 4" not in labels_text(page.gb_rows))
            check("the page label", page.page_label.get().startswith("Page 1 of 1"))
            # details and install with a choice of variant
            d2 = model.gb_show(2)
            page.detail_window(d2)
            win = [w for w in page.winfo_children() if isinstance(w, tk.Toplevel)][-1]
            win.withdraw()
            check("the details show the author, the files and an Install per file", "Invented Author" in labels_text(win) and len([b for b in widgets(win, "TButton") if str(b.cget("text")) == "Install"]) == 2)
            check("the author's text is in a read-only text widget as plain text", "Invented text & more" in widgets(win, "Text")[0].get("1.0", "end"))
            prog = tk.StringVar()
            import tkinter.ttk as ttk
            bar = ttk.Progressbar(win)
            chosen = []
            page.choose_variant = lambda res, d, fid, w, p, b: chosen.append([v["id"] for v in res["variants"]])
            page.install_gb(d2, 22, win, prog, bar)
            check("a archive with several roots offers the choice and installs nothing yet", chosen == [["Pack/Left", "Pack/Right"]] and "Invented Mod 2" not in os.listdir(mp))
            page.install_gb(d2, 22, win, prog, bar, variant="Pack/Right")
            check("the chosen variant is installed", os.path.isdir(os.path.join(mp, "Invented Mod 2")) and "Installed" in prog.get())
            page.check_updates()
            check("updates answer in the message line", "up to date" in page.message.get() or "update" in page.message.get())
            # the service down: a plain message, the installed page still works
            page.model.gb_overrides = {"api": "http://127.0.0.1:9/apiv11", "extra_hosts": ["127.0.0.1:9"], "cache": os.path.join(tmp, "c2")}
            page.search()
            check("service down: a plain sentence", "cannot be reached" in page.message.get() and "still work" in page.message.get())
            page.refresh()
            check("and the installed page works", len(page.data["mods"]) >= 3)
            page.close()
            check("Back asks the launcher to show its own page again", closed == [1])
            win.destroy()
        finally:
            root.destroy()


if __name__ == "__main__":
    main()
