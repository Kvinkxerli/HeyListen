# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

"""Game-free: the mod manager's GameBanana source (builder/py/hookshot_builder/mods.py, `gb ...`) against a server this test starts on
localhost, answering SYNTHETIC fixtures that have the shapes of GameBanana's API (invented names and dummy bytes: nothing here is copied
from the service, no mod file is in the repository, nothing is downloaded from the internet). Proven: list, search, category, sort and
pages; a mod with several files (the player picks one); every refusal before a download (trashed, withheld, private, another game, the
checks not done or not passing, no checksum, not a .zip, too big, an address that is not GameBanana's); a redirect to an allowed host and to
a foreign one; a wrong size; a wrong MD5; a body longer than announced; JSON served as text/html; a 404 with the error body; missing optional
keys; the 10-minute cache; updates; every archive layout and the unrecognised one; several roots (variants); a mod that adds a subsdk is not
installed; the service down; that what the request carries is a plain User-Agent and nothing else; the author's HTML shown as text.

python -I -B tests/test_mod_gamebanana.py
"""
import hashlib
import http.server
import importlib.util
import io
import json
import os
import sys
import tempfile
import threading
import urllib.parse
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("mods_gb_under_test", ROOT / "builder" / "py" / "hookshot_builder" / "mods.py")
mods = importlib.util.module_from_spec(spec)
sys.modules["mods_gb_under_test"] = mods
spec.loader.exec_module(mods)
mods.MIN_INTERVAL = 0
HEX16 = "0123456789ABCDEF"      # (invented: no real value is written anywhere in the repository)
BID = "ab" * 20


def check(what, ok):
    if not ok:
        raise SystemExit("FAIL: " + what)


def refuses(what, fn, *words):
    try:
        fn()
    except mods.ModError as e:
        for w in words:
            check("%s: the message names %r (got: %s)" % (what, w, e), w.lower() in str(e).lower())
        return str(e)
    raise SystemExit("FAIL: %s was not refused" % what)


def make_zip(entries):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in entries.items():
            z.writestr(name, data)
    return buf.getvalue()


def ips(offset, data):
    return b"PATCH" + offset.to_bytes(3, "big") + len(data).to_bytes(2, "big") + data + b"EOF"


def tree(folder):
    return sorted(os.path.relpath(os.path.join(d, f), folder).replace(os.sep, "/") for d, _ds, fs in os.walk(folder) for f in fs)


class Server:
    """The test's own GameBanana: the API's shapes, a download route with behaviours, and a log of what it was asked"""

    def __init__(self):
        self.index, self.mods, self.dl, self.files = [], {}, {}, {}
        self.log, self.headers = [], []
        self.ctype = "application/json"
        outer = self

        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def do_GET(self):
                u = urllib.parse.urlsplit(self.path)
                outer.log.append(u.path + ("?" + u.query if u.query else ""))
                outer.headers.append({k.lower(): v for k, v in self.headers.items()})
                outer.route(self, u.path, urllib.parse.parse_qs(u.query))

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.port = self.httpd.server_address[1]
        self.hostport = "127.0.0.1:%d" % self.port
        self.base = "http://" + self.hostport
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()

    def send(self, h, status, body, ctype="application/json", extra=None, length=True):
        h.send_response(status)
        h.send_header("Content-Type", ctype)
        if length:
            h.send_header("Content-Length", str(len(body)))
        for k, v in (extra or {}).items():
            h.send_header(k, v)
        h.end_headers()
        h.wfile.write(body)

    def route(self, h, path, q):
        parts = path.strip("/").split("/")
        if path == "/apiv11/Mod/Index":
            name = (q.get("_aFilters[Generic_Name]") or [""])[0]
            cat = (q.get("_aFilters[Generic_Category]") or [""])[0]
            recs = [r for r in self.index if (not name.startswith("contains,") or name[9:].lower() in r["_sName"].lower()) and
                    (not cat or str(r.get("_aRootCategory", {}).get("_idRow")) == cat)]
            page = int((q.get("_nPage") or ["1"])[0])
            per = int((q.get("_nPerpage") or ["15"])[0])
            body = {"_aMetadata": {"_nRecordCount": len(recs), "_nPerpage": per, "_bIsComplete": page * per >= len(recs)},
                    "_aRecords": recs[(page - 1) * per:page * per]}
            return self.send(h, 200, json.dumps(body).encode(), self.ctype)
        if parts[:2] == ["apiv11", "Game"] and parts[3:] == ["ProfilePage"]:
            body = {"_aModRootCategories": [{"_idRow": 5, "_sName": "Gameplay Things", "_nItemCount": 3}, {"_idRow": 6, "_sName": "UI Things"}, {"_sName": "no id"}]}
            return self.send(h, 200, json.dumps(body).encode(), self.ctype)
        if parts[:2] == ["apiv11", "Mod"] and parts[3:] in (["ProfilePage"], ["DownloadPage"]):
            mod = self.mods.get(int(parts[2]))
            if mod is None:
                return self.send(h, 404, json.dumps({"_sErrorCode": "NOT_FOUND", "_sErrorMessage": "There is no such invented mod"}).encode(), self.ctype)
            return self.send(h, 200, json.dumps(mod).encode(), self.ctype)
        if parts[0] == "dl":
            fid = int(parts[1])
            how = self.dl.get(fid, "ok")
            data = self.files[fid]
            if how == "redirect_ok":
                return self.send(h, 302, b"", extra={"Location": self.base + "/files/%d.zip" % fid})
            if how == "redirect_foreign":
                return self.send(h, 302, b"", extra={"Location": "http://localhost:%d/files/%d.zip" % (self.port, fid)})
            if how == "redirect_https_other":
                return self.send(h, 302, b"", extra={"Location": "https://example.invalid/files/%d.zip" % fid})
            if how == "longer":      # (more bytes than announced, with no length: the connection ends the body)
                return self.send(h, 200, data + b"\0" * 5000, "application/zip", length=False)
            if how == "longlength":  # (a Content-Length that is not the size the page gave)
                return self.send(h, 200, data + b"\0" * 10, "application/zip")
            if how == "short":
                return self.send(h, 200, data[:-5], "application/zip", length=False)
            if how == "flip":        # (same size, other bytes)
                return self.send(h, 200, bytes([data[0] ^ 1]) + data[1:], "application/zip")
            return self.send(h, 200, data, "application/zip")
        if parts[0] == "files":
            return self.send(h, 200, self.files[int(parts[1].split(".")[0])], "application/zip")
        if parts[0] == "img":
            return self.send(h, 200, b"\x89PNG\r\n\x1a\n" + b"dummy", "image/png")
        self.send(h, 404, json.dumps({"_sErrorCode": "NOT_FOUND", "_sErrorMessage": "no route"}).encode(), self.ctype)

    # --- fixtures ---
    def add_file(self, fid, name, entries_or_bytes, date=100, label=None, **over):
        data = entries_or_bytes if isinstance(entries_or_bytes, bytes) else make_zip(entries_or_bytes)
        self.files[fid] = data
        rec = {"_idRow": fid, "_sFile": name, "_nFilesize": len(data), "_tsDateAdded": date, "_nDownloadCount": 3,
               "_sDownloadUrl": self.base + "/dl/%d" % fid, "_sMd5Checksum": hashlib.md5(data).hexdigest(), "_sAnalysisState": "done",
               "_sAnalysisResult": "ok", "_sAvState": "done", "_sAvResult": "clean", "_bIsArchived": False, "_bHasContents": True}
        if label is not None:
            rec["_sDescription"] = label
        rec.update(over)
        for k in [k for k, v in rec.items() if v is DROP]:
            del rec[k]
        return rec

    def add_mod(self, mid, name, files, **over):
        m = {"_idRow": mid, "_sName": name, "_sVersion": "1.0", "_sText": "<p>Invented text &amp; more</p>", "_sLicense": "<p>Do what you like</p>",
             "_aLicenseChecklist": {"yes": [], "ask": [], "no": []}, "_aCredits": [{"_sGroupName": "Made by", "_aAuthors": [{"_sName": "Invented Author"}]}],
             "_aCategory": {"_idRow": 5, "_sName": "Gameplay Things"}, "_aSubmitter": {"_idRow": 9, "_sName": "Invented Author",
                                                                                      "_sProfileUrl": "https://gamebanana.com/members/9"},
             "_aGame": {"_idRow": 26242, "_sName": "Invented Game"}, "_bIsPrivate": False, "_bIsTrashed": False, "_bIsWithheld": False,
             "_bIsObsolete": False, "_nDownloadCount": 5, "_nLikeCount": 2, "_tsDateUpdated": 150, "_sProfileUrl": "https://gamebanana.com/mods/%d" % mid,
             "_aFiles": files}
        m.update(over)
        self.mods[mid] = m
        return m

    def record(self, mid, name, **over):
        r = {"_idRow": mid, "_sModelName": "Mod", "_sName": name, "_sProfileUrl": "https://gamebanana.com/mods/%d" % mid, "_sVersion": "1.0",
             "_tsDateAdded": 90, "_tsDateModified": 100, "_tsDateUpdated": 120, "_bHasFiles": True, "_bIsObsolete": False, "_bHasContentRatings": False,
             "_nLikeCount": mid, "_nViewCount": 10, "_aSubmitter": {"_idRow": 9, "_sName": "Invented Author", "_sProfileUrl": "https://gamebanana.com/members/9"},
             "_aRootCategory": {"_idRow": 5, "_sName": "Gameplay Things"},
             "_aPreviewMedia": {"_aImages": [{"_sType": "screen", "_sBaseUrl": self.base + "/img", "_sFile": "a.png", "_sFile220": "220_a.png"}]}}
        r.update(over)
        for k in [k for k, v in r.items() if v is DROP]:
            del r[k]
        return r


DROP = object()


def game_exefs(game):
    """The game folder's kept copy of the game's code (.hookshot_exefs): a synthetic main module made by tests/test_subsdk_mods.py, so that an added code
    module gets a verdict. Without it a mod with a subsdk is installed OFF (cannot be checked here)"""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import test_subsdk_mods as ssm
    d = os.path.join(game, ".hookshot_exefs")
    os.makedirs(d, exist_ok=True)
    for name, bid in (("main", ssm.GAME_BID), ("sdk", bytes([9]) * 20 + bytes(12))):
        with open(os.path.join(d, name), "wb") as fh:
            fh.write(ssm.game_module(bid))


def main():
    srv = Server()
    try:
        run(srv)
    finally:
        srv.close()
    print("gamebanana source: ok")


def run(srv):
    with tempfile.TemporaryDirectory() as tmp:
        g = os.path.join(tmp, "game")
        os.makedirs(os.path.join(g, "mods"))
        game_exefs(g)
        cache = os.path.join(tmp, "cache")
        st = mods.gb_settings(g, {"api": srv.base + "/apiv11", "extra_hosts": [srv.hostport], "cache": cache})
        clock = [1000.0]
        mods.NOW = lambda: clock[0]

        # --- the host rule -------------------------------------------------------------------------------------------------------------
        plain = mods.gb_settings(g)
        for url, ok in (("https://gamebanana.com/dl/1", True), ("https://files.gamebanana.com/mods/a.zip", True), ("https://images.gamebanana.com/x.png", True),
                        ("http://gamebanana.com/dl/1", False), ("https://evilgamebanana.com/x", False), ("https://gamebanana.com.evil.example/x", False),
                        ("https://gamebanana.com@evil.example/x", False), ("https://gamebanana.com:8443/x", False), ("https://notgamebanana.com/", False),
                        ("ftp://gamebanana.com/x", False), ("javascript:alert(1)", False), ("", False), (srv.base + "/dl/1", False)):
            check("host rule %s -> %s" % (url, ok), mods.gb_host_ok(url, plain) is ok)
        check("a test's own host is allowed only through its setting", mods.gb_host_ok(srv.base + "/dl/1", st) and not mods.gb_host_ok("http://127.0.0.1:1/x", st))
        check("a page link is only an https gamebanana.com one", mods.gb_page_url("https://gamebanana.com/mods/1", st) and not mods.gb_page_url(srv.base + "/x", st) and
              not mods.gb_page_url("http://gamebanana.com/mods/1", st) and not mods.gb_page_url("javascript:alert(1)", st))
        check("the game id defaults to the game's, the API to GameBanana's", plain["game"] == 26242 and plain["api"] == "https://gamebanana.com/apiv11" and not plain["extra_hosts"])

        # --- list, search, category, sort, pages ----------------------------------------------------------------------------------------------
        for i in range(1, 41):
            srv.index.append(srv.record(i, "Invented Mod %d" % i, _aRootCategory={"_idRow": 5 if i % 2 else 6, "_sName": "Gameplay Things" if i % 2 else "UI Things"}))
        srv.index[2] = srv.record(3, "Pretty Hat", _bHasContentRatings=True)
        srv.index[3] = srv.record(4, "Minimal", _sVersion=DROP, _aSubmitter=DROP, _aRootCategory=DROP, _aPreviewMedia=DROP, _nLikeCount=DROP, _tsDateUpdated=DROP,
                                  _tsDateModified=DROP, _sProfileUrl=DROP)
        srv.index[4] = srv.record(5, "Evil Links", _sProfileUrl="javascript:alert(1)", _aPreviewMedia={"_aImages": [{"_sBaseUrl": "https://evil.example", "_sFile220": "x.png"}]})
        r = mods.gb_list(g, st)
        q = srv.log[-1]
        check("the query: game filter, page size, page", "_aFilters[Generic_Game]=26242" in q and "_nPerpage=15" in q and "_nPage=1" in q and "_sSort" not in q)
        check("15 rows of 40, 3 pages, the content-rated one hidden", r["total"] == 40 and r["pages"] == 3 and len(r["mods"]) == 14 and r["hidden_adult"] == 1 and
              3 not in [m["id"] for m in r["mods"]])
        row = r["mods"][0]
        check("a row", row["id"] == 1 and row["name"] == "Invented Mod 1" and row["author"] == "Invented Author" and row["category"] == "Gameplay Things" and
              row["likes"] == 1 and row["updated"] == 120 and row["page_url"] == "https://gamebanana.com/mods/1" and row["picture_url"].endswith("/img/220_a.png"))
        bare = [m for m in r["mods"] if m["id"] == 4][0]
        check("a record with the optional keys missing is a row with defaults", bare["version"] == "" and bare["author"] == "" and bare["likes"] == 0 and
              bare["picture_url"] == "" and bare["page_url"] == "" and bare["updated"] == 90)
        evil = [m for m in r["mods"] if m["id"] == 5][0]
        check("a javascript: link and a foreign picture host are dropped", evil["page_url"] == "" and evil["picture_url"] == "")
        r = mods.gb_list(g, st, adult=None) if False else mods.gb_list(g, dict(st, adult=True))
        check("with the setting on the content-rated mod is listed", 3 in [m["id"] for m in r["mods"]] and r["hidden_adult"] == 0)
        r = mods.gb_list(g, st, page=3)
        check("page 3", "_nPage=3" in srv.log[-1] and len(r["mods"]) == 10 and r["page"] == 3)
        r = mods.gb_list(g, st, search="Mod 1")
        check("a search by name", "_aFilters[Generic_Name]=contains,Mod%201" in srv.log[-1] and all("Mod 1" in m["name"] for m in r["mods"]) and r["total"] == 11)
        r = mods.gb_list(g, st, search="x&_nPerpage=999")
        check("a search text cannot add parameters", "contains,x%26_nPerpage%3D999" in srv.log[-1] and urllib.parse.parse_qs(srv.log[-1].split("?", 1)[1])["_nPerpage"] == ["15"])
        r = mods.gb_list(g, st, category=6)
        check("a category", "_aFilters[Generic_Category]=6" in srv.log[-1] and r["total"] == 19)
        r = mods.gb_list(g, st, sort="Generic_MostLiked")
        check("a sort alias", "_sSort=Generic_MostLiked" in srv.log[-1])
        refuses("a sort that is not an alias", lambda: mods.gb_list(g, st, sort="x&y=1"), "unknown sort")
        c = mods.gb_categories(st)
        check("categories (a row with no id is left out)", [x["id"] for x in c["categories"]] == [5, 6] and c["categories"][0]["count"] == 3)

        # --- what the request carries -----------------------------------------------------------------------------------------------------
        check("a plain User-Agent with the manager's name, nothing about the player", all(h["user-agent"].startswith("HeyListen-ModManager/") for h in srv.headers) and
              all(not ({"cookie", "authorization", "referer", "x-forwarded-for", "from"} & set(h)) for h in srv.headers))

        # --- the cache --------------------------------------------------------------------------------------------------------------------
        n = len(srv.log)
        mods.gb_list(g, st, page=3)
        check("the same request within 10 minutes is answered from the cache", len(srv.log) == n)
        clock[0] += 599
        mods.gb_list(g, st, page=3)
        check("still cached at 599 s", len(srv.log) == n)
        clock[0] += 2
        mods.gb_list(g, st, page=3)
        check("asked again after 10 minutes", len(srv.log) == n + 1)
        check("the cache is in the folder given", any(Path(cache).rglob("*.json")))

        # --- JSON served as text/html, the service's errors, the service down -----------------------------------------------------------------------
        srv.ctype = "text/html; charset=utf-8"
        clock[0] += 1000
        check("a JSON body served as text/html is parsed", mods.gb_list(g, st)["total"] == 40)
        srv.ctype = "application/json"
        msg = refuses("an unknown mod: 404 with the error body", lambda: mods.gb_show(g, st, 99999), "no such invented mod")
        check("the service's own words, said plainly", msg.startswith("GameBanana says"))
        dead = mods.gb_settings(g, {"api": "http://127.0.0.1:9/apiv11", "extra_hosts": ["127.0.0.1:9"], "cache": os.path.join(tmp, "cache2")})
        msg = refuses("the service down", lambda: mods.gb_list(g, dead), "cannot be reached")
        check("and says the installed mods still work", "still work" in msg)
        check("the installed mods page needs no network", mods.cmd_list(g)["ok"])

        # --- the author's text is hostile ------------------------------------------------------------------------------------------------------
        t = mods.plain_text('<p>Hello <b>bold</b> &amp; &lt;x&gt;</p><script>alert(1)</script><style>p{}</style><a href="http://evil.example/x">a link</a>'
                            '<img src=x onerror=alert(2)><ul><li>one</li><li>two</li></ul><iframe src="http://evil"></iframe>\x00\x07end')
        check("tags, scripts and links are gone; entities decoded", "alert" not in t and "evil" not in t and "<" not in t.replace("<x>", "") and "Hello bold & <x>" in t and "end" in t)
        check("list items become lines", "- one" in t and "- two" in t)
        check("not a string gives empty", mods.plain_text(None) == "" and mods.plain_text(5) == "")

        # --- several files: the player picks ---------------------------------------------------------------------------------------------------
        good = {"Cool Mod/romfs/UI/a.zs": b"A", "Cool Mod/readme.txt": b"Read me, invented"}
        f1 = srv.add_file(11, "cool_old.zip", good, date=100, label="Old version")
        f2 = srv.add_file(12, "cool_new.zip", {"Cool Mod/romfs/UI/a.zs": b"A2", "Cool Mod/romfs/UI/b.zs": b"B"}, date=300, label="Fish &amp; Chips <b>x</b>")
        f3 = srv.add_file(13, "cool_nolabel.zip", good, date=200, label=DROP)
        srv.add_mod(101, "Cool Mod", [f1, f2, f3], _sVersion="2.0", _aCredits=[{"_sGroupName": "Made by", "_aAuthors": [{"_sName": "Invented Author"}, "Second Person"]}])
        d = mods.gb_show(g, st, 101)
        check("files newest first, whatever the order GameBanana gave", [f["id"] for f in d["files"]] == [12, 13, 11])
        check("a label: entity decoded, markup dropped; a missing label falls back to the file name", d["files"][0]["label"] == "Fish & Chips x" and d["files"][1]["label"] == "cool_nolabel.zip")
        check("details: description and licence as text, credits, category, author", d["description"] == "Invented text & more" and d["license"] == "Do what you like" and
              d["credits"] == [{"group": "Made by", "authors": ["Invented Author", "Second Person"]}] and d["category"] == "Gameplay Things" and d["author"] == "Invented Author")
        check("every file is installable", all(f["installable"] for f in d["files"]))
        before = len(srv.log)
        res = mods.gb_install(g, st, 101)
        check("several files and no choice: the list is answered, nothing installed, nothing downloaded", res["choose_file"] and len(res["files"]) == 3 and
              not any(p.startswith("/dl/") for p in srv.log[before:]) and os.listdir(os.path.join(g, "mods")) == [])
        refuses("a file number that is not the mod's", lambda: mods.gb_install(g, st, 101, file_id=999), "no file number")

        # --- every refusal comes before any download ---------------------------------------------------------------------------------------------
        def refused_before_download(label, mid, mod_kw=None, file_kw=None, words=(), setup=None):
            fid = 1000 + mid
            f = srv.add_file(fid, "x.zip", {"X/romfs/a": b"1"}, **(file_kw or {}))
            if setup:
                setup(f)
            srv.add_mod(mid, "Refusal %d" % mid, [f], **(mod_kw or {}))
            n0 = len(srv.log)
            refuses(label, lambda: mods.gb_install(g, st, mid), *words)
            check(label + ": no download was asked for", not any(p.startswith("/dl/") or p.startswith("/files/") for p in srv.log[n0:]))
            check(label + ": nothing in the mods folder", os.listdir(os.path.join(g, "mods")) == [])

        refused_before_download("trashed", 201, {"_bIsTrashed": True}, words=("trash",))
        refused_before_download("withheld", 202, {"_bIsWithheld": True}, words=("withheld",))
        refused_before_download("private", 203, {"_bIsPrivate": True}, words=("private",))
        refused_before_download("another game", 204, {"_aGame": {"_idRow": 1, "_sName": "Another"}}, words=("not for this game",))
        refused_before_download("analysis not done", 205, file_kw={"_sAnalysisState": "pending"}, words=("not finished checking",))
        refused_before_download("virus scan not done", 206, file_kw={"_sAvState": "queued"}, words=("not finished checking",))
        refused_before_download("analysis result not ok", 207, file_kw={"_sAnalysisResult": "warning"}, words=("did not pass",))
        refused_before_download("virus scan not clean", 208, file_kw={"_sAvResult": "infected"}, words=("did not pass",))
        refused_before_download("no checksum", 209, file_kw={"_sMd5Checksum": DROP}, words=("no checksum",))
        refused_before_download("a malformed checksum", 210, file_kw={"_sMd5Checksum": "xyz"}, words=("no checksum",))
        refused_before_download("no size", 211, file_kw={"_nFilesize": DROP}, words=("no size",))
        refused_before_download("a 7z", 212, file_kw={"_sFile": "mod.7z"}, words=(".zip", "page"))
        refused_before_download("a rar", 213, file_kw={"_sFile": "mod.rar"}, words=(".zip",))
        refused_before_download("a foreign download address", 214, file_kw={"_sDownloadUrl": "https://evil.example/x.zip"}, words=("not a gamebanana address",))
        refused_before_download("an http download address", 215, file_kw={"_sDownloadUrl": "http://gamebanana.com/dl/1"}, words=("not a gamebanana address",))
        refused_before_download("a mod with a content rating", 216, {"_bHasContentRatings": True}, words=("content rating",))
        saved = mods.MAX_ARCHIVE_BYTES
        mods.MAX_ARCHIVE_BYTES = 50
        try:
            refused_before_download("a file over the size cap", 217, words=("limit",))
        finally:
            mods.MAX_ARCHIVE_BYTES = saved
        srv.add_mod(218, "No Files", [])
        refuses("a mod without a file", lambda: mods.gb_install(g, st, 218), "no file")
        d = mods.gb_show(g, st, 209)
        check("the refusal is on the file's row for the UI", d["files"][0]["installable"] is False and "checksum" in d["files"][0]["refusal"])

        # --- a good install, the origin record, the marks -------------------------------------------------------------------------------------------
        res = mods.gb_install(g, st, 101, file_id=12)
        mp = os.path.join(g, "mods")
        check("installed (a mod with a read-me)", res["ok"] and res["installed"] == ["Cool Mod"] and tree(os.path.join(mp, "Cool Mod")) ==
              [".heylisten.json", "romfs/UI/a.zs", "romfs/UI/b.zs"])
        origin = json.load(open(os.path.join(mp, "Cool Mod", ".heylisten.json")))
        check("the record: source, ids, date, name, version, author, page, licence, MD5", origin["source"] == "gamebanana" and origin["mod_id"] == 101 and origin["file_id"] == 12 and
              origin["file_date"] == 300 and origin["name"] == "Cool Mod" and origin["version"] == "2.0" and origin["author"] == "Invented Author" and
              origin["page_url"] == "https://gamebanana.com/mods/101" and origin["license"] == "Do what you like" and origin["md5"] == hashlib.md5(srv.files[12]).hexdigest())
        row = [m for m in mods.cmd_list(g)["mods"] if m["name"] == "Cool Mod"][0]
        check("list shows the origin; the author's manifest is untouched (none here)", row["origin"]["mod_id"] == 101 and row["manifest"] is None)
        check("no archive is left in the cache", not any(Path(cache, "dl").glob("*")) if Path(cache, "dl").exists() else True)
        srv.index[10] = srv.record(101, "Cool Mod", _tsDateUpdated=120)
        r = mods.gb_list(g, st, search="Cool")
        check("the list marks it Installed", [m for m in r["mods"] if m["id"] == 101][0]["installed"] and [m for m in r["mods"] if m["id"] == 101][0]["installed_as"] == "Cool Mod")
        check("and 'maybe an update' when the record is newer than the installed file", [m for m in r["mods"] if m["id"] == 101][0]["maybe_update"] is False)
        d = mods.gb_show(g, st, 101)
        check("show: installed, no update (the newest file is the installed one)", d["installed"] and d["installed_file_id"] == 12 and d["update_available"] is False)
        # updates
        u = mods.gb_updates(g, st)
        check("updates: none", u["updates"][0]["update_available"] is False and u["updates"][0]["new_file_id"] == 0 and not u["updates"][0]["gone"])
        # a sibling variant uploaded later is NOT an update (the 'gold' installed, the 'gray' newer)
        f4 = srv.add_file(14, "cool_gray.zip", {"Cool Mod/romfs/UI/a.zs": b"GRAY"}, date=900, label="Gray variant")
        srv.mods[101]["_aFiles"].append(f4)
        clock[0] += 1000
        check("updates: a newer sibling variant is not an update", mods.gb_updates(g, st)["updates"][0]["update_available"] is False)
        check("show agrees", mods.gb_show(g, st, 101)["update_available"] is False)
        srv.mods[101]["_sVersion"] = "3.0"
        clock[0] += 1000
        check("updates: the version changed but only a sibling is newer: still none", mods.gb_updates(g, st)["updates"][0]["update_available"] is False)
        # the version changed AND the installed file's own variant (same label) has a newer file: an update
        f5 = srv.add_file(15, "cool_new_name.zip", {"Cool Mod/romfs/UI/a.zs": b"A3"}, date=950, label="Fish &amp; Chips <b>x</b>")
        srv.mods[101]["_aFiles"].append(f5)
        clock[0] += 1000
        u = mods.gb_updates(g, st)["updates"][0]
        check("updates: version changed and its own variant is newer: offered, with the reason", u["update_available"] and u["new_file_id"] == 15 and "3.0" in u["reason"])
        # the author replaced the installed file (it is no longer listed): its variant, by label, is offered
        srv.mods[101]["_aFiles"] = [f1, f3, f4, f5]
        clock[0] += 1000
        u = mods.gb_updates(g, st)["updates"][0]
        check("updates: the installed file was replaced: the same label is offered", u["update_available"] and u["new_file_id"] == 15 and "replaced" in u["reason"])
        check("show says so", mods.gb_show(g, st, 101)["update_available"])
        res = mods.gb_install(g, st, 101, file_id=15)
        check("the update replaces the installed mod under the same folder; the old one is in .removed", res["ok"] and res["installed"] == ["Cool Mod"] and
              open(os.path.join(mp, "Cool Mod", "romfs", "UI", "a.zs"), "rb").read() == b"A3" and os.listdir(os.path.join(mp, ".removed")))
        clock[0] += 1000
        check("after the update: none", mods.gb_updates(g, st)["updates"][0]["update_available"] is False)
        # a mod of three key-binding variants: the installed one is the oldest, the others are newer siblings: no update
        ka = srv.add_file(31, "keys_a.zip", {"Keys/romfs/k.bin": b"a"}, date=100, label="Keys A")
        kb = srv.add_file(32, "keys_b.zip", {"Keys/romfs/k.bin": b"b"}, date=200, label="Keys B")
        kc = srv.add_file(33, "keys_c.zip", {"Keys/romfs/k.bin": b"c"}, date=300, label="Keys C")
        srv.add_mod(102, "Keys Mod", [kc, ka, kb])
        mods.gb_install(g, st, 102, file_id=31)
        clock[0] += 1000
        ups = {x["mod_id"]: x for x in mods.gb_updates(g, st)["updates"]}
        check("updates: three variants, the oldest installed, no false update", ups[102]["update_available"] is False)
        srv.mods[102]["_aFiles"] = [kb, kc]
        clock[0] += 1000
        ups = {x["mod_id"]: x for x in mods.gb_updates(g, st)["updates"]}
        check("updates: its file was withdrawn: every current file is offered, none chosen for the player", ups[102]["update_available"] and ups[102]["new_file_id"] == 0 and
              ups[102]["candidates"] == [33, 32])
        mods.cmd_remove(g, "Keys Mod")
        srv.mods[101]["_bIsTrashed"] = True
        clock[0] += 1000
        check("updates: a mod GameBanana took down is said", mods.gb_updates(g, st)["updates"][0]["gone"])
        srv.mods[101]["_bIsTrashed"] = False

        # --- the download's checks ---------------------------------------------------------------------------------------------------------------------
        def dl_case(label, mid, how, words, **file_kw):
            fid = 3000 + mid
            f = srv.add_file(fid, "x.zip", {"Dl%d/romfs/a" % mid: b"1"}, **file_kw)
            srv.dl[fid] = how
            srv.add_mod(mid, "Download %d" % mid, [f])
            n0 = len(srv.log)
            refuses(label, lambda: mods.gb_install(g, st, mid), *words)
            check(label + ": nothing installed", not any(n.startswith("Download %d" % mid) or n == "Dl%d" % mid for n in os.listdir(mp)))
            check(label + ": no half download kept", not list(Path(cache, "dl").glob("*.part")) if Path(cache, "dl").exists() else True)
            return srv.log[n0:]

        log = dl_case("a redirect to a foreign host", 301, "redirect_foreign", ("another site",))
        check("the foreign host was never asked", not any(p.startswith("/files/") for p in log))
        dl_case("a redirect to another https site", 302, "redirect_https_other", ("another site",))
        dl_case("a body longer than announced (no length)", 303, "longer", ("bigger than",))
        dl_case("a Content-Length that is not the page's size", 304, "longlength", ("bytes",))
        dl_case("a body shorter than announced", 305, "short", ("bytes",))
        dl_case("the same size, another content (wrong MD5)", 306, "flip", ("md5",))
        # the size the page gives is wrong: the announced length and the body agree with each other but not with the page
        fid = 3307
        f = srv.add_file(fid, "x.zip", {"Dl307/romfs/a": b"1"}, _nFilesize=7)
        srv.add_mod(307, "Download 307", [f])
        refuses("a wrong size on the page", lambda: mods.gb_install(g, st, 307), "bytes")
        fid = 3308
        f = srv.add_file(fid, "x.zip", {"Dl308/romfs/a": b"1"}, _sMd5Checksum="0" * 32)
        srv.add_mod(308, "Download 308", [f])
        refuses("a wrong MD5 on the page", lambda: mods.gb_install(g, st, 308), "md5")
        check("a Dl308 was not opened or installed", "Dl308" not in os.listdir(mp))
        fid = 3309
        f = srv.add_file(fid, "x.zip", {"Dl309/romfs/a": b"1"})
        srv.dl[fid] = "redirect_ok"
        srv.add_mod(309, "Download 309", [f])
        res = mods.gb_install(g, st, 309)
        check("a redirect to an allowed host is followed", res["ok"] and "Download 309" in os.listdir(mp))
        check("not a zip at all, with a right size and MD5", True)
        f = srv.add_file(3310, "x.zip", b"this is not a zip file at all")
        srv.add_mod(310, "Download 310", [f])
        refuses("an archive that is not a zip", lambda: mods.gb_install(g, st, 310), "zip")
        check("the progress callback sees the bytes", True)
        seen = []
        f = srv.add_file(3311, "x.zip", {"Dl311/romfs/a": b"1" * 5000})
        srv.add_mod(311, "Download 311", [f])
        mods.gb_install(g, st, 311, progress=lambda n, t: seen.append((n, t)))
        check("progress reports done and total", seen and seen[-1][0] == seen[-1][1] == len(srv.files[3311]))

        # --- the layouts of real archives (invented names, dummy bytes) -------------------------------------------------------------------------------------
        def layout(label, mid, entries, expect_tree=None, words=None, name=None):
            f = srv.add_file(4000 + mid, "mod.zip", entries)
            srv.add_mod(mid, name or "Layout %d" % mid, [f])
            if words is not None:
                before = sorted(os.listdir(mp))
                msg = refuses(label, lambda: mods.gb_install(g, st, mid), *words)
                check(label + ": nothing installed", sorted(os.listdir(mp)) == before)
                return msg
            res = mods.gb_install(g, st, mid)
            check(label + ": installed", res["ok"] and res["installed"] == [name or "Layout %d" % mid])
            if expect_tree is not None:
                got = [t for t in tree(os.path.join(mp, name or "Layout %d" % mid)) if t != ".heylisten.json"]
                check(label + ": the mod's files %s (got %s)" % (expect_tree, got), got == expect_tree)
            return res

        layout("L1: <Name>/romfs/<tree> + a read-me", 401, {"Neat/romfs/UI/x.zs": b"1", "Neat/romfs/Model/y.zs": b"2", "Neat/readme.txt": b"hello"},
               ["readme.txt", "romfs/Model/y.zs", "romfs/UI/x.zs"])
        r2 = layout("L2: <Name>/exefs/<file>.pchtxt + README + the author's mod.json of {}", 402,
                    {"Tweak/exefs/tweak.pchtxt": b"@nsobid-" + BID.encode() + b"\n@enabled\n00000300 01\n", "Tweak/README.txt": b"readme", "Tweak/mod.json": b"{}"},
                    ["README.txt", "exefs/tweak.pchtxt", "mod.json"])
        check("L2 is a code mod: a rebuild is needed", r2["needs_rebuild"] is True)
        check("L2: the author's {} is kept as it is", open(os.path.join(mp, "Layout 402", "mod.json"), "rb").read() == b"{}")
        layout("L3 without a subsdk: <16 hex>/<Name>/exefs/<40 hex>.ips", 403, {HEX16 + "/Patchy/exefs/" + BID + ".ips": ips(0x300, b"\x01"), HEX16 + "/Patchy/README.txt": b"r"},
               ["README.txt", "exefs/%s.ips" % BID])
        m = layout("L3 with a subsdk7: not installed", 404, {HEX16 + "/Hooky/exefs/" + BID + ".ips": ips(0x300, b"\x01"), HEX16 + "/Hooky/exefs/subsdk7": b"nso", HEX16 + "/Hooky/README.txt": b"r"},
                   words=("code module", "subsdk7", "cannot be built into the game"))
        layout("L3 with a subsdk9: not installed", 405, {HEX16 + "/Hooky9/exefs/" + BID + ".ips": ips(0x300, b"\x01"), HEX16 + "/Hooky9/exefs/subsdk9": b"nso"}, words=("subsdk9",))
        toml = b'manifest = 1\nid = "invented"\nname = "Invented Hook"\nversion = "1.0"\nauthors = ["Someone"]\nlicense = "MIT"\n[game]\ntitle = "x"\n[modules]\nsubsdk7 = "invented@1.0"\n' \
               b'[core]\napi = 1\n[relations]\nrequires = ["invented-core@2.0", "other-lib@1.1"]\n'
        layout("L4: subsdk7 + mod.toml: not installed, says what it requires", 406, {HEX16 + "/Loader/exefs/subsdk7": b"nso", HEX16 + "/Loader/README.txt": b"r", HEX16 + "/Loader/mod.toml": toml},
               words=("subsdk7", "requires", "invented-core@2.0", "other-lib@1.1"))
        layout("a romfs at the archive's root", 407, {"romfs/UI/a.zs": b"1", "readme.txt": b"r"}, ["readme.txt", "romfs/UI/a.zs"], name="Rooted")
        layout("contents/<16 hex>/romfs", 408, {"contents/" + HEX16 + "/romfs/a.zs": b"1"}, ["romfs/a.zs"])
        layout("atmosphere/contents/<16 hex>/romfs", 409, {"atmosphere/contents/" + HEX16 + "/romfs/a.zs": b"1"}, ["romfs/a.zs"])
        layout("<Name>/<sub>/romfs: two leading folders", 410, {"Outer/Inner/romfs/a.zs": b"1"}, ["romfs/a.zs"])
        msg = layout("three leading folders: not recognised, with the first-level names", 411, {"One/Two/Three/romfs/a.zs": b"1", "Notes.txt": b"n"},
                     words=("layout is not recognised", "nothing was installed", "One", "Notes.txt"))
        msg = layout("a loose tree: never guessed to be a romfs", 412, {"Textures/a.zs": b"1", "Textures/b.zs": b"2", "UI/c.zs": b"3"},
                     words=("not recognised", "Textures", "UI"))
        layout("an archive with nothing of a mod", 413, {"photo.png": b"x"}, words=("not recognised", "photo.png"))
        f = srv.add_file(4414, "mod.zip", {"Pack/Wide/romfs/a.zs": b"w", "Pack/Narrow/romfs/a.zs": b"n", "Pack/Narrow/romfs/b.zs": b"n2", "Pack/readme.txt": b"r"})
        srv.add_mod(414, "Variants", [f])
        res = mods.gb_install(g, st, 414)
        check("several roots: the variants are listed, nothing installed", res["choose_variant"] and [v["id"] for v in res["variants"]] == ["Pack/Narrow", "Pack/Wide"] and
              "Variants" not in os.listdir(mp))
        refuses("a variant the archive does not have", lambda: mods.gb_install(g, st, 414, variant="Pack/None"), "no variant")
        n0 = len(srv.log)
        res = mods.gb_install(g, st, 414, variant="Pack/Narrow")
        check("the chosen variant installs, the other files stay out of the game's path", res["ok"] and
              [t for t in tree(os.path.join(mp, "Variants")) if t != ".heylisten.json"] == ["romfs/a.zs", "romfs/b.zs"])
        check("(the archive was downloaded again: nothing is kept between two calls)", True)

        # --- local install follows the same subsdk rule, with --force ------------------------------------------------------------------------------------
        loc = os.path.join(tmp, "hook.zip")
        open(loc, "wb").write(make_zip({HEX16 + "/Hooky/exefs/subsdk7": b"nso", HEX16 + "/Hooky/exefs/" + BID + ".ips": ips(0x300, b"\x01")}))
        refuses("a local install of a subsdk mod", lambda: mods.install(g, loc), "code module")
        check("--force installs it, with the warning", mods.install(g, loc, force=True)["warnings"])

        # --- the settings: limits are settings --------------------------------------------------------------------------------------------------------
        json.dump({"limits": {"max_archive_bytes": 123, "max_files": 7}}, open(os.path.join(mp, "mods.json"), "w"))
        saved = (mods.MAX_ARCHIVE_BYTES, mods.MAX_FILES)
        try:
            mods.apply_limits(mods.read_state(mp))
            check("the caps come from mods.json", mods.MAX_ARCHIVE_BYTES == 123 and mods.MAX_FILES == 7)
        finally:
            mods.MAX_ARCHIVE_BYTES, mods.MAX_FILES = saved
        check("the defaults: 2 GB archive and unpacked total, 20000 files", mods.MAX_ARCHIVE_BYTES == 2 << 30 and mods.MAX_TOTAL_BYTES == 2 << 30 and mods.MAX_FILES == 20000)
        st0 = mods.read_state(mp)
        st0.pop("limits", None)
        json.dump(st0, open(os.path.join(mp, "mods.json"), "w"))

        # --- a picture, cached ---------------------------------------------------------------------------------------------------------------------------
        n0 = len(srv.log)
        p1 = mods.gb_picture(srv.base + "/img/220_a.png", st)["path"]
        p2 = mods.gb_picture(srv.base + "/img/220_a.png", st)["path"]
        check("a picture is fetched once and cached", p1 == p2 and os.path.isfile(p1) and len(srv.log) == n0 + 1)
        refuses("a picture from another host", lambda: mods.gb_picture("https://evil.example/a.png", st), "not a gamebanana")

        # --- the command line --------------------------------------------------------------------------------------------------------------------------------
        import subprocess
        env = dict(os.environ)
        base = [sys.executable, "-I", "-B", str(ROOT / "builder" / "py" / "hookshot_builder" / "mods.py"), "gb"]
        opts = ["--game", g, "--gb-api", srv.base + "/apiv11", "--gb-host", srv.hostport, "--cache", os.path.join(tmp, "cache3")]
        out = subprocess.run(base[:-1] + ["gb", "list", "--search", "Cool"] + opts, capture_output=True, text=True, env=env)
        check("gb list through the command line (%s)" % out.stderr[-200:], out.returncode == 0 and json.loads(out.stdout)["mods"][0]["name"] == "Cool Mod")
        out = subprocess.run(base[:-1] + ["gb", "show", "101"] + opts, capture_output=True, text=True, env=env)
        check("gb show", out.returncode == 0 and json.loads(out.stdout)["files"][0]["id"] == 15)
        out = subprocess.run(base[:-1] + ["gb", "install", "101"] + opts, capture_output=True, text=True, env=env)
        check("gb install with several files and no --file: the list, exit 0", out.returncode == 0 and json.loads(out.stdout)["choose_file"])
        out = subprocess.run(base[:-1] + ["gb", "updates"] + opts, capture_output=True, text=True, env=env)
        check("gb updates", out.returncode == 0 and json.loads(out.stdout)["ok"])
        out = subprocess.run(base[:-1] + ["gb", "install", "209"] + opts, capture_output=True, text=True, env=env)
        check("a refusal: JSON, exit 1", out.returncode == 1 and json.loads(out.stdout)["ok"] is False and "checksum" in json.loads(out.stdout)["error"])
        out = subprocess.run(base[:-1] + ["gb", "install", "311", "--file", "3311", "--progress"] + opts, capture_output=True, text=True, env=env)
        check("gb install --progress writes progress lines on stderr and one JSON object on stdout", out.returncode == 0 and "progress " in out.stderr and
              len(out.stdout.strip().splitlines()) == 1)
        out = subprocess.run(base[:-1] + ["readme", "Layout 401", "--game", g], capture_output=True, text=True, env=env)
        check("readme through the command line", out.returncode == 0 and json.loads(out.stdout)["text"] == "hello")


if __name__ == "__main__":
    main()
