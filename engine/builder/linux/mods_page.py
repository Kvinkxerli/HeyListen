# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""The Linux launcher's Mods page: the installed mods as rows (a switch, up and down for the order, remove), a banner when a rebuild is
needed, conflicts on the rows, "Install from a file...", and a "Browse GameBanana" tab. Everything it does is the mod manager's core
(builder/py/hookshot_builder/mods.py, loaded as a file: one implementation for both launchers and the tests); this file is the window.

ModsModel is the window's logic with no Tk in it (so a test can drive it); ModsPage is the Tk view of it. Network work runs in a thread
and its answer comes back through after(); in a test the page is made with sync=True and runs it at once."""
import os
import queue
import sys
import threading
import time
import tkinter as tk
import webbrowser
from tkinter import filedialog, messagebox, ttk
import importlib.util

HERE = os.path.dirname(os.path.abspath(__file__))

GB_NOTICE = ("These mods are other people's works, hosted by GameBanana and shared under their authors' own licences. HeyListen only "
             "lists them and, when you press Install, downloads that one file from GameBanana and unpacks it into your mods folder. "
             "GameBanana sees your IP address, as any website does when you visit it. Nothing else about you is sent.")
REBUILD_ABOUT = ("The whole game is translated to PC code again, then only the changed parts are compiled: about 15 minutes on a fast PC "
                 "(measured: 9 minutes of translation, 6 of compiling), more on a slower one. Taking a code mod out later costs the same.")
SORTS = [("Newest", "Generic_Newest"), ("Recently updated", "Generic_LatestUpdated"), ("Most liked", "Generic_MostLiked"),
         ("Most downloaded", "Generic_MostDownloaded"), ("Most viewed", "Generic_MostViewed"), ("Name A-Z", "Generic_Alphabetically")]


def load_core():
    """The manager's core module, from the release's tools/modmgr/mods.py or the source tree's builder/py/hookshot_builder/mods.py"""
    root = os.environ.get("HOOKSHOT_TOOLS") or os.path.dirname(os.path.dirname(HERE))
    for p in (os.path.join(root, "modmgr", "mods.py"), os.path.join(root, "builder", "py", "hookshot_builder", "mods.py")):
        if os.path.isfile(p):
            spec = importlib.util.spec_from_file_location("hl_mods_core", p)
            mod = importlib.util.module_from_spec(spec)
            sys.modules["hl_mods_core"] = mod
            spec.loader.exec_module(mod)
            return mod
    raise ImportError("the mod manager's core (mods.py) was not found")


def human_size(n):
    for unit, k in (("GB", 1 << 30), ("MB", 1 << 20), ("KB", 1 << 10)):
        if n >= k:
            return "%.1f %s" % (n / k, unit)
    return "%d B" % n


def human_date(ts):
    return time.strftime("%Y-%m-%d", time.gmtime(ts)) if ts else "?"


def wrap_to_width(label, margin=24):
    """A label whose text wraps at its own width (a fixed wraplength is too narrow in a wide window and too wide in a narrow one)"""
    label.bind("<Configure>", lambda e: label.configure(wraplength=max(120, e.width - margin)))


def fit_width(canvas, window_id):
    """The rows inside a scrolled canvas are as wide as the canvas, so that their buttons sit at the right edge"""
    canvas.bind("<Configure>", lambda e: canvas.itemconfigure(window_id, width=e.width))


class ModsModel:
    """What the page does, with no window: every method returns the core's JSON-able answer or raises core.ModError (a sentence for the player)"""

    def __init__(self, folder, core=None, gb_overrides=None):
        self.folder = folder
        self.core = core or load_core()
        self.gb_overrides = gb_overrides or {}

    def installed(self):
        return self.core.cmd_list(self.folder)

    def set_enabled(self, name, on):
        return (self.core.cmd_enable if on else self.core.cmd_disable)(self.folder, name)

    def move(self, name, delta):
        return self.core.cmd_move(self.folder, name, delta)

    def remove(self, name):
        return self.core.cmd_remove(self.folder, name)

    def install_file(self, path, force=False):
        return self.core.install(self.folder, path, force=force)

    def readme(self, name):
        return self.core.cmd_readme(self.folder, name)

    def settings(self):
        return self.core.gb_settings(self.folder, self.gb_overrides)

    def gb_list(self, page=1, sort="", search="", category=0):
        return self.core.gb_list(self.folder, self.settings(), page, sort, search, category)

    def gb_categories(self):
        return self.core.gb_categories(self.settings())

    def gb_show(self, mod_id):
        return self.core.gb_show(self.folder, self.settings(), mod_id)

    def gb_install(self, mod_id, file_id=None, variant=None, progress=None):
        return self.core.gb_install(self.folder, self.settings(), mod_id, file_id, variant, False, progress)

    def gb_updates(self):
        return self.core.gb_updates(self.folder, self.settings())

    def gb_picture(self, url):
        return self.core.gb_picture(url, self.settings())["path"]

    def page_url_ok(self, url):
        return bool(self.core.gb_page_url(url, dict(self.settings(), extra_hosts=[])))


class ModsPage(ttk.Frame):
    """The page. app: the launcher window (it has px(), and rebuild(folder, code_mods) which starts the existing rebuild); sync: no threads (tests)"""

    def __init__(self, parent, app, folder, model=None, sync=False, on_close=None):
        super().__init__(parent)
        self.app, self.folder, self.sync, self.on_close = app, folder, sync, on_close
        self.model = model or ModsModel(folder)
        self.px = getattr(app, "px", lambda n: n)
        self.answers = queue.Queue()
        self.data = None
        self.gb_page, self.gb_pages = 1, 1
        self.pictures = {}
        self.busy = {}
        self.cancel_flag = threading.Event()
        self.last_rows = []
        self.updates = {}      # {mod id: the update's answer} after "Check for updates"
        self.installing = False   # (one install at a time: a second press is refused, not queued)
        head = ttk.Frame(self)
        head.pack(fill="x", padx=self.px(12), pady=self.px(6))
        ttk.Label(head, text="Mods", font=("TkDefaultFont", 16, "bold")).pack(side="left")
        ttk.Button(head, text="Back", command=self.close).pack(side="right")
        self.notebook = ttk.Notebook(self)
        self.notebook.pack(fill="both", expand=True, padx=self.px(8), pady=self.px(4))
        self.tab_installed = ttk.Frame(self.notebook)
        self.tab_browse = ttk.Frame(self.notebook)
        self.notebook.add(self.tab_installed, text="Installed")
        self.notebook.add(self.tab_browse, text="Browse GameBanana")
        self.build_installed()
        self.build_browse()
        self.message = tk.StringVar()
        msg = ttk.Label(self, textvariable=self.message, wraplength=self.px(640), foreground="#a06000")
        msg.pack(fill="x", padx=self.px(12), pady=self.px(4))
        wrap_to_width(msg, 24)
        self.bind_all("<MouseWheel>", self.wheel)
        self.bind_all("<Button-4>", self.wheel)
        self.bind_all("<Button-5>", self.wheel)
        self.after(100, self.pump)
        self.refresh()

    def wheel(self, e):
        """The mouse wheel scrolls the list of the tab that is open"""
        try:
            canvas = self.canvas if self.notebook.select() == str(self.tab_installed) else self.gb_canvas
            up = getattr(e, "num", 0) == 4 or getattr(e, "delta", 0) > 0
            canvas.yview_scroll(-3 if up else 3, "units")
        except (tk.TclError, AttributeError):
            pass

    # ---- threads ----
    def run(self, work, done, key=None):
        """work() in a thread (or at once in a test); done(result, error) back in the window's thread"""
        def go():
            try:
                res, err = work(), None
            except Exception as e:   # (every failure of the core is a sentence; anything else is shown as it is, never a crash of the launcher)
                res, err = None, e
            self.answers.put((done, res, err))
        if self.sync:
            go()
            self.pump_once()
        else:
            threading.Thread(target=go, daemon=True).start()

    def pump_once(self):
        try:
            while True:
                done, res, err = self.answers.get_nowait()
                done(res, err)
        except queue.Empty:
            pass

    def pump(self):
        self.pump_once()
        if self.winfo_exists():
            self.after(100, self.pump)

    def say(self, text):
        self.message.set(text)

    def fail(self, err):
        self.say(str(err))

    # ---- the installed mods ----
    def build_installed(self):
        t = self.tab_installed
        self.banner = tk.StringVar()
        self.banner_row = ttk.Frame(t)
        ttk.Button(self.banner_row, text="Rebuild the game now", command=self.rebuild).pack(side="right", padx=self.px(4))
        bl = ttk.Label(self.banner_row, textvariable=self.banner, wraplength=self.px(520), foreground="#a06000")
        bl.pack(side="left", fill="x", expand=True, padx=self.px(4))
        wrap_to_width(bl, 200)
        outer = ttk.Frame(t)
        outer.pack(fill="both", expand=True)
        self.canvas = tk.Canvas(outer, highlightthickness=0, height=self.px(260))
        bar = ttk.Scrollbar(outer, orient="vertical", command=self.canvas.yview)
        self.rows = ttk.Frame(self.canvas)
        self.rows.bind("<Configure>", lambda e: self.canvas.configure(scrollregion=self.canvas.bbox("all")))
        win = self.canvas.create_window((0, 0), window=self.rows, anchor="nw")
        fit_width(self.canvas, win)
        self.canvas.configure(yscrollcommand=bar.set)
        self.canvas.pack(side="left", fill="both", expand=True)
        bar.pack(side="right", fill="y")
        foot = ttk.Frame(t)
        foot.pack(fill="x", pady=self.px(6))
        ttk.Button(foot, text="Install from a file...", command=self.install_from_file).pack(side="left", padx=self.px(4))
        ttk.Button(foot, text="Open the mods folder", command=self.open_folder).pack(side="left", padx=self.px(4))
        ttk.Label(foot, text="The mod that is lower in the list wins when two have the same file.").pack(side="right", padx=self.px(4))

    def refresh(self):
        def done(res, err):
            if err:
                return self.fail(err)
            self.data = res
            self.draw_installed()
        self.run(self.model.installed, done)

    def draw_installed(self):
        for w in self.rows.winfo_children():
            w.destroy()
        d = self.data
        if d["needs_rebuild"]:
            rb = d["rebuild"]
            self.banner.set("A rebuild is needed: %s. It takes about 15 minutes on a fast PC; you are asked before it starts." % (rb["reason"] or "the code mods changed"))
            self.banner_row.pack(fill="x", before=self.canvas.master, pady=self.px(4))
        else:
            self.banner_row.pack_forget()
        self.row_widgets = {}
        if not d["mods"]:
            ttk.Label(self.rows, text="No mod is installed. Use Install from a file..., or browse GameBanana.").pack(anchor="w", padx=self.px(8), pady=self.px(8))
        n = len(d["mods"])
        for i, m in enumerate(d["mods"]):
            r = ttk.Frame(self.rows, relief="groove", padding=self.px(4))
            r.pack(fill="x", padx=self.px(4), pady=self.px(2))
            on = tk.BooleanVar(value=m["enabled"])
            sw = ttk.Checkbutton(r, text=m["name"], variable=on, command=lambda name=m["name"], v=on: self.toggle(name, v.get()))
            if m["locked"]:
                sw.state(["disabled"])
            sw.grid(row=0, column=0, sticky="w")
            meta = [{"romfs": "RomFS", "exefs": "code (exeFS)", "both": "RomFS + code"}[m["kind"]]]
            mf = m["manifest"] or {}
            org = m.get("origin") or {}
            if mf.get("version") or org.get("version"):
                meta.append("v" + (mf.get("version") or org.get("version")))
            if mf.get("author") or org.get("author"):
                meta.append("by " + (mf.get("author") or org.get("author")))
            meta.append(human_size(m["size"]))
            ttk.Label(r, text=" · ".join(meta)).grid(row=0, column=1, sticky="w", padx=self.px(8))
            ttk.Button(r, text="Up", width=4, command=lambda name=m["name"]: self.move(name, -1)).grid(row=0, column=2, padx=1)
            ttk.Button(r, text="Down", width=5, command=lambda name=m["name"]: self.move(name, 1)).grid(row=0, column=3, padx=1)
            if m["readme"]:
                ttk.Button(r, text="Read me", command=lambda name=m["name"]: self.show_readme(name)).grid(row=0, column=4, padx=1)
            if org.get("page_url") and self.model.page_url_ok(org["page_url"]):
                ttk.Button(r, text="GameBanana page", command=lambda u=org["page_url"]: webbrowser.open(u)).grid(row=0, column=5, padx=1)
            ttk.Button(r, text="Remove", command=lambda name=m["name"]: self.remove(name)).grid(row=0, column=6, padx=1)
            r.columnconfigure(1, weight=1)
            extra = []
            for c in m["conflicts"]:
                extra.append(("Conflict: " + c, "#b00020"))
            for w in m["warnings"]:
                extra.append((w, "#a06000"))
            for k, (text, color) in enumerate(extra):
                lab = ttk.Label(r, text=text, wraplength=self.px(560), foreground=color)
                lab.grid(row=1 + k, column=0, columnspan=7, sticky="ew")
                wrap_to_width(lab, 24)
            self.row_widgets[m["name"]] = (r, sw, on)

    def toggle(self, name, on):
        def done(res, err):
            if err:
                self.fail(err)
            else:
                self.say("")
            self.refresh()
        self.run(lambda: self.model.set_enabled(name, on), done)

    def move(self, name, delta):
        self.run(lambda: self.model.move(name, delta), lambda res, err: (self.fail(err) if err else self.refresh()))

    def remove(self, name):
        if not self.sync and not messagebox.askyesno("HeyListen", "Remove %s?\n\nIt is moved to mods/.removed in your game folder, not deleted." % name, parent=self):
            return

        def done(res, err):
            self.fail(err) if err else self.say("%s was moved to %s" % (name, res["moved_to"]))
            self.refresh()
        self.run(lambda: self.model.remove(name), done)

    def show_readme(self, name):
        def done(res, err):
            if err:
                return self.fail(err)
            self.text_window("Read me: " + name, res["text"])
        self.run(lambda: self.model.readme(name), done)

    def text_window(self, title, text):
        win = tk.Toplevel(self)
        win.title(title)
        box = tk.Text(win, width=80, height=24, wrap="word")
        box.insert("1.0", text)
        box.configure(state="disabled")
        box.pack(fill="both", expand=True, padx=self.px(8), pady=self.px(8))
        ttk.Button(win, text="Close", command=win.destroy).pack(pady=self.px(4))

    def install_from_file(self, path=None, force=False):
        path = path or filedialog.askopenfilename(parent=self, title="Choose a mod (.zip)", filetypes=[("Zip archive", "*.zip"), ("All files", "*")])
        if not path:
            return

        def done(res, err):
            if err:
                if "code module" in str(err) and not self.sync and messagebox.askyesno(
                        "HeyListen", str(err) + "\n\nInstall it anyway? It will do nothing in this game.", parent=self):
                    return self.install_from_file(path, True)
                self.fail(err)
            else:
                self.say("Installed: %s. %s" % (", ".join(res["installed"]), " ".join(res.get("warnings", []))))
            self.refresh()
        self.run(lambda: self.model.install_file(path, force), done)

    def open_folder(self):
        import subprocess
        subprocess.Popen(["xdg-open", self.model.core.mods_root(self.folder)])

    def rebuild(self):
        rb = self.data["rebuild"]
        on = rb["code_mods"]
        if messagebox.askyesno("HeyListen", "The game will be rebuilt %s code mods. %s\n\nContinue?" % ("with" if on == "on" else "without", REBUILD_ABOUT), parent=self):
            self.app.rebuild(self.folder, on)

    def close(self):
        self.cancel_flag.set()
        if self.on_close:
            self.on_close()

    # ---- the GameBanana tab ----
    def build_browse(self):
        t = self.tab_browse
        notice = ttk.Label(t, text=GB_NOTICE, wraplength=self.px(640), foreground="#555555")
        notice.pack(fill="x", padx=self.px(8), pady=self.px(4))
        wrap_to_width(notice, 24)
        bar = ttk.Frame(t)
        bar.pack(fill="x", padx=self.px(8))
        self.q = tk.StringVar()
        e = ttk.Entry(bar, textvariable=self.q, width=28)
        e.pack(side="left")
        e.bind("<Return>", lambda ev: self.search())
        self.sort = tk.StringVar(value=SORTS[0][0])
        ttk.Combobox(bar, textvariable=self.sort, values=[s[0] for s in SORTS], state="readonly", width=16).pack(side="left", padx=self.px(4))
        self.cat = tk.StringVar(value="All categories")
        self.cat_box = ttk.Combobox(bar, textvariable=self.cat, values=["All categories"], state="readonly", width=22)
        self.cat_box.pack(side="left", padx=self.px(4))
        self.cats = {}
        ttk.Button(bar, text="Search", command=self.search).pack(side="left", padx=self.px(4))
        outer = ttk.Frame(t)
        outer.pack(fill="both", expand=True)
        self.gb_canvas = tk.Canvas(outer, highlightthickness=0, height=self.px(240))
        sb = ttk.Scrollbar(outer, orient="vertical", command=self.gb_canvas.yview)
        self.gb_rows = ttk.Frame(self.gb_canvas)
        self.gb_rows.bind("<Configure>", lambda e: self.gb_canvas.configure(scrollregion=self.gb_canvas.bbox("all")))
        gwin = self.gb_canvas.create_window((0, 0), window=self.gb_rows, anchor="nw")
        fit_width(self.gb_canvas, gwin)
        self.gb_canvas.configure(yscrollcommand=sb.set)
        self.gb_canvas.pack(side="left", fill="both", expand=True)
        sb.pack(side="right", fill="y")
        nav = ttk.Frame(t)
        nav.pack(fill="x", pady=self.px(4))
        ttk.Button(nav, text="Previous", command=lambda: self.go_page(-1)).pack(side="left", padx=self.px(4))
        self.page_label = tk.StringVar()
        ttk.Label(nav, textvariable=self.page_label).pack(side="left", padx=self.px(8))
        ttk.Button(nav, text="Next", command=lambda: self.go_page(1)).pack(side="left", padx=self.px(4))
        ttk.Button(nav, text="Check for updates", command=self.check_updates).pack(side="right", padx=self.px(4))
        self.loaded = False
        self.notebook.bind("<<NotebookTabChanged>>", lambda e: self.first_browse())

    def first_browse(self):
        """Nothing is asked of GameBanana until the player opens this tab"""
        if self.loaded or self.notebook.select() != str(self.tab_browse):
            return
        self.loaded = True
        self.load_categories()
        self.search()

    def load_categories(self):
        def done(res, err):
            if err:
                return
            self.cats = {c["name"]: c["id"] for c in res["categories"]}
            self.cat_box.configure(values=["All categories"] + list(self.cats))
        self.run(self.model.gb_categories, done)

    def search(self):
        self.gb_page = 1
        self.load_page()

    def go_page(self, d):
        if 1 <= self.gb_page + d <= self.gb_pages:
            self.gb_page += d
            self.load_page()

    def load_page(self):
        sort = dict(SORTS).get(self.sort.get(), "")
        cat = self.cats.get(self.cat.get(), 0)
        q = self.q.get().strip()
        page = self.gb_page

        def done(res, err):
            if err:
                self.page_label.set("")
                self.draw_gb([], str(err))      # (the old rows would look current: the list says what happened instead)
                return self.fail(err)
            self.say("" if not res["hidden_adult"] else "%d mod(s) with a content rating are hidden." % res["hidden_adult"])
            self.gb_pages = res["pages"]
            self.page_label.set("Page %d of %d (%d mods)" % (res["page"], res["pages"], res["total"]))
            self.last_rows = res["mods"]
            self.draw_gb(res["mods"])
        self.run(lambda: self.model.gb_list(page, sort, q, cat), done)

    def draw_gb(self, mods, problem=""):
        for w in self.gb_rows.winfo_children():
            w.destroy()
        if not mods:
            lab = ttk.Label(self.gb_rows, text=problem or "Nothing found.", wraplength=self.px(560), foreground="#a06000" if problem else "")
            lab.pack(fill="x", padx=self.px(8), pady=self.px(8))
            wrap_to_width(lab, 24)
        for m in mods:
            r = ttk.Frame(self.gb_rows, relief="groove", padding=self.px(4))
            r.pack(fill="x", padx=self.px(4), pady=self.px(2))
            pic = ttk.Label(r)
            pic.grid(row=0, column=0, rowspan=3, padx=self.px(4))
            self.fetch_picture(m, pic)
            ttk.Label(r, text=m["name"], font=("TkDefaultFont", 11, "bold"), wraplength=self.px(520)).grid(row=0, column=1, sticky="w")
            bits = ["by " + m["author"] if m["author"] else "", m["category"], ("v" + m["version"]) if m["version"] else "", ("%d like" if m["likes"] == 1 else "%d likes") % m["likes"],
                    "updated " + human_date(m["updated"])]
            ttk.Label(r, text=" · ".join(b for b in bits if b), wraplength=self.px(520)).grid(row=1, column=1, sticky="w")
            marks = []
            if m["installed"]:
                marks.append("Installed")
            if m["id"] in self.updates and self.updates[m["id"]].get("update_available"):
                marks.append("Update available: open Details and install the new file")
            elif m["maybe_update"]:
                marks.append("Update available?")
            if m["obsolete"]:
                marks.append("Obsolete")
            if marks:
                ttk.Label(r, text=" · ".join(marks), foreground="#2a6f2a", wraplength=self.px(520)).grid(row=2, column=1, sticky="w")
            ttk.Button(r, text="Details", command=lambda mid=m["id"]: self.details(mid)).grid(row=0, column=2, rowspan=3, padx=self.px(4))
            r.columnconfigure(1, weight=1)

    def fetch_picture(self, m, label):
        """Only for the rows on screen, cached on disk by the core"""
        if not m["picture_url"]:
            return

        def done(res, err):
            if err or not label.winfo_exists():
                return
            try:
                img = tk.PhotoImage(file=res)
                k = max(1, round(img.width() / self.px(110)))     # (a row's picture is about 110 px wide: Tk can only shrink by whole numbers)
                if k > 1:
                    img = img.subsample(k, k)
                label.configure(image=img)
                self.pictures[m["id"]] = img
            except tk.TclError:
                pass   # (a format Tk cannot show: the row has no picture)
        self.run(lambda: self.model.gb_picture(m["picture_url"]), done)

    def details(self, mod_id):
        def done(res, err):
            if err:
                return self.fail(err)
            self.detail_window(res)
        self.run(lambda: self.model.gb_show(mod_id), done)

    def detail_window(self, d):
        win = tk.Toplevel(self)
        win.title(d["name"])
        wrap = self.px(560)
        f = ttk.Frame(win, padding=self.px(10))
        f.pack(fill="both", expand=True)
        ttk.Label(f, text=d["name"] + ("  (obsolete)" if d["obsolete"] else ""), font=("TkDefaultFont", 14, "bold")).pack(anchor="w")
        ttk.Label(f, text="by %s · %s · v%s · %d like(s)" % (d["author"] or "?", d["category"], d["version"] or "?", d["likes"]), wraplength=wrap).pack(anchor="w")
        for c in d["credits"]:
            ttk.Label(f, text="%s: %s" % (c["group"], ", ".join(c["authors"])), wraplength=wrap).pack(anchor="w")
        links = ttk.Frame(f)
        links.pack(anchor="w", pady=self.px(4))
        if d["page_url"]:
            ttk.Button(links, text="Open the page on GameBanana", command=lambda: webbrowser.open(d["page_url"])).pack(side="left")
        if d["author_url"]:
            ttk.Button(links, text="The author's page", command=lambda: webbrowser.open(d["author_url"])).pack(side="left", padx=self.px(4))
        holder = ttk.Frame(f)
        holder.pack(fill="both", expand=True, pady=self.px(4))
        box = tk.Text(holder, width=72, height=9, wrap="word", font="TkDefaultFont")
        sb = ttk.Scrollbar(holder, orient="vertical", command=box.yview)
        box.configure(yscrollcommand=sb.set)
        box.insert("1.0", d["description"] or "(no description)")
        box.insert("end", "\n\nLicence (the author's words):\n" + (d["license"] or "none given: see the page"))
        box.configure(state="disabled")
        sb.pack(side="right", fill="y")
        box.pack(side="left", fill="both", expand=True)
        ttk.Label(f, text="Files (choose one):", font=("TkDefaultFont", 10, "bold")).pack(anchor="w")
        prog = tk.StringVar()
        bar = ttk.Progressbar(f, maximum=100)
        buttons = []
        for fl in d["files"]:
            r = ttk.Frame(f)
            r.pack(fill="x", pady=1)
            ttk.Label(r, text="%s  (%s, %s)" % (fl["label"], human_size(fl["size"]), human_date(fl["date"])), wraplength=wrap - self.px(120)).pack(side="left")
            b = ttk.Button(r, text="Install", command=lambda fl=fl: self.install_gb(d, fl["id"], win, prog, bar))
            if not fl["installable"]:
                b.state(["disabled"])
                ttk.Label(r, text=fl["refusal"], foreground="#a06000", wraplength=self.px(200)).pack(side="right")
            b.pack(side="right", padx=self.px(4))
            buttons.append(b)
        ttk.Label(f, textvariable=prog, wraplength=wrap).pack(anchor="w", pady=self.px(4))
        bar.pack(fill="x")
        row = ttk.Frame(f)
        row.pack(anchor="e", pady=self.px(4))
        ttk.Button(row, text="Cancel the download", command=self.cancel_flag.set).pack(side="left", padx=self.px(4))
        ttk.Button(row, text="Close", command=win.destroy).pack(side="left")

    def install_gb(self, d, file_id, win, prog, bar, variant=None):
        if self.installing:       # (a double click, or a second Install while one runs: refused with a sentence, never queued)
            prog.set("An install is already running. Wait for it to finish, or cancel it first.")
            return
        self.installing = True
        self.cancel_flag.clear()

        def progress(n, total):
            if self.cancel_flag.is_set():
                raise self.model.core.ModError("cancelled: nothing was installed")
            self.answers.put((lambda r, e: (prog.set("Downloading %s of %s" % (human_size(n), human_size(total))), bar.configure(value=100.0 * n / max(1, total))), None, None))

        def done(res, err):
            self.installing = False
            if err:
                prog.set(str(err))
                bar.configure(value=0)
                return
            if res.get("choose_variant"):
                return self.choose_variant(res, d, file_id, win, prog, bar)
            prog.set("Installed %s. %s" % (", ".join(res["installed"]), " ".join(res.get("warnings", []))))
            self.refresh()
        prog.set("Starting the download...")
        self.run(lambda: self.model.gb_install(d["id"], file_id, variant, progress), done)

    def choose_variant(self, res, d, file_id, win, prog, bar):
        v = tk.Toplevel(win)
        v.title("Which one?")
        ttk.Label(v, text="This archive holds several mods. Choose one:").pack(padx=self.px(10), pady=self.px(6))
        lb = tk.Listbox(v, height=min(10, len(res["variants"])), width=60)
        for x in res["variants"]:
            lb.insert("end", x["id"])
        lb.pack(padx=self.px(10))
        lb.selection_set(0)

        def go():
            sel = lb.get(lb.curselection()[0])
            v.destroy()
            self.install_gb(d, file_id, win, prog, bar, variant=sel)
        ttk.Button(v, text="Install", command=go).pack(pady=self.px(6))

    def check_updates(self):
        def done(res, err):
            if err:
                return self.fail(err)
            self.updates = {u["mod_id"]: u for u in res["updates"] if "mod_id" in u}
            ups = [u for u in res["updates"] if u.get("update_available")]
            self.say("%d update(s) available: %s" % (len(ups), ", ".join(u["name"] for u in ups)) if ups else "Your GameBanana mods are up to date.")
            if self.last_rows:
                self.draw_gb(self.last_rows)     # (the rows get their "Update available" marks)
        self.run(self.model.gb_updates, done)
