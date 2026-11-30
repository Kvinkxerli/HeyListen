// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// The Mods tab's state and actions (modmenu.h).
#include "modmenu.h"
#include "modmenu_proc.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

namespace modmenu {
namespace {

constexpr size_t kAnswerCap = 4u << 20;   // (the helper's stdout)
constexpr int kStatusMs = 30000, kNetMs = 45000, kInstallMs = 15 * 60 * 1000;

long long now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

void (*g_log)(const char*) = nullptr;
void note(const std::string& s) {
    if (g_log) g_log(s.c_str());
}

std::string env_text(const char* k) {
    const char* v = getenv(k);
    return v ? v : "";
}
bool file_exists(const std::string& p) {
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::u8path(p), ec);
}
std::string read_small(const std::string& p) {
    std::ifstream f(std::filesystem::u8path(p), std::ios::binary);
    std::string s(65536, '\0');
    f.read(s.data(), (std::streamsize)s.size());
    s.resize((size_t)std::max<std::streamsize>(f.gcount(), 0));
    return s;
}

struct Step {
    JobKind kind;
    std::vector<std::string> argv;
    int timeout_ms;
    long long id;   // (the mod an install is for)
    std::string name;
};

void say(App& a, const std::string& s, bool bad) {
    a.result = s, a.result_bad = bad, a.result_at = now_ns();
}
std::string names_of(const std::vector<std::string>& v) {
    std::string s;
    for (size_t i = 0; i < v.size() && i < 3; i++) s += (i ? ", " : "") + v[i];
    return s.empty() ? "the mod" : s;
}
std::string mb(long long b) {
    char t[32];
    snprintf(t, sizeof t, "%.1f MB", (double)b / 1048576.0);
    return t;
}

void open_picker(App& a, long long id, const std::string& name, const std::vector<FileInfo>& files) {
    a.pick_files.clear();
    for (const FileInfo& f : files)
        if (f.installable) a.pick_files.push_back(f);
    if (a.pick_files.empty()) {   // (none can be installed: the newest file's own reason)
        say(a, "Refused: " + (files.empty() || files[0].refusal.empty() ? std::string("this mod has no file the manager can install.") : files[0].refusal), true);
        return;
    }
    a.pick_open = true, a.pick_sel = 0, a.pick_mod = id, a.pick_name = name;   // (the newest first: it is the one preselected)
}

/// Applies one answer; false stops the steps after it
bool apply(App& a, const Step& st, const RunOut& r, const Json* j, const std::string& perr) {
    std::string fail;
    if (!r.started) fail = r.why.empty() ? "The mod manager could not be started." : "The mod manager could not be started: " + r.why + ".";
    else if (r.cancelled) fail = "Cancelled.";
    else if (r.timed_out) fail = "The mod manager took too long and was stopped.";
    else if (r.too_big) fail = "The mod manager's answer was too big and was thrown away.";
    else if (!j) fail = "The mod manager's answer could not be read (" + perr + ").";
    else fail = error_of(*j);
    std::lock_guard<std::mutex> lk(a.mu);
    if (!fail.empty()) {
        const bool cancelled = r.cancelled;
        switch (st.kind) {
            case J_STATUS: a.st_err = fail, a.st_ok = false; break;
            case J_LIST: a.page_err = fail, a.page_ok = false, a.want_list = false, a.result.clear(); break;
            case J_CATEGORIES: a.cats_tried = true; return true;   // (the list can still be had without categories)
            case J_SHOW: a.det_err = fail, a.det_ok = false, a.det_for = st.id, a.pending_install = 0; break;
            case J_INSTALL:   // (the core's own sentence for what it refused; our own for what went wrong around it)
                say(a, cancelled || !j ? fail : (fail.rfind("refused", 0) == 0 || fail.rfind("Refused", 0) == 0) ? fail : "Refused: " + fail, !cancelled);
                break;
            default: say(a, fail, !cancelled); break;
        }
        return false;
    }
    switch (st.kind) {
        case J_STATUS: {
            Status s;
            std::string e;
            if (!read_status(*j, s, e)) return a.st_err = "The mod list could not be read (" + e + ").", a.st_ok = false, false;
            a.st = std::move(s), a.st_ok = true, a.st_err.clear();
            if (a.start_id.empty()) a.start_id = a.st.state_id;
            a.isel = std::clamp(a.isel, 0, (int)a.st.mods.size());
            a.remove_ask = -1;
            if (!a.install_head.empty()) {   // (the install's result, now that the list says whether what came holds code)
                bool code = false;
                for (const Mod& m : a.st.mods)
                    for (const std::string& n : a.install_names) code |= m.code && m.title == n;
                say(a, a.install_head + (code ? "it holds code: close the game and rebuild it from the launcher." : "restart the game to apply.") + a.install_extra, false);
                a.install_head.clear();
            }
            break;
        }
        case J_SWITCH: a.changed_local = true, say(a, st.name, false); break;
        case J_MOVE: a.changed_local = true; break;
        case J_REMOVE: a.changed_local = true, say(a, st.name + " moved to mods/.removed: nothing was deleted.", false); break;
        case J_README: {
            const std::string t = text_of(*j, "text", 1800);
            a.readme_name = st.name, a.readme_text = t.empty() ? "(empty)" : t;
            break;
        }
        case J_CATEGORIES: {
            std::vector<Category> c;
            std::string e;
            a.cats_tried = true;
            if (read_categories(*j, c, e)) a.cats = std::move(c);
            break;
        }
        case J_LIST: {
            Page p;
            std::string e;
            if (!read_page(*j, p, e)) return a.page_err = "The list could not be read (" + e + ").", a.page_ok = false, a.want_list = false, false;
            a.page = std::move(p), a.page_ok = true, a.page_err.clear(), a.want_list = false, a.det_err.clear(), a.result.clear();
            a.ssel = std::min(a.ssel, kFirstResult + std::max(0, (int)a.page.rows.size() - 1));
            a.det_for = 0;
            break;
        }
        case J_SHOW: {
            Detail d;
            std::string e;
            if (!read_detail(*j, d, e)) return a.det_err = "The mod's page could not be read (" + e + ").", a.det_ok = false, a.det_for = st.id, false;
            a.det = std::move(d), a.det_ok = true, a.det_err.clear(), a.det_for = st.id;
            if (a.pending_install == st.id) {
                a.pending_install = 0;
                if (a.det.files.size() > 1) open_picker(a, st.id, a.det.name, a.det.files);
                else if (a.det.files.empty() || !a.det.files[0].installable)
                    say(a, "Refused: " + (a.det.files.empty() ? std::string("this mod has no file to download.") : a.det.files[0].refusal), true);
                else a.pending_install = -st.id;   // (one file: tick starts the install at once)
            }
            break;
        }
        case J_INSTALL: {
            InstallAnswer ia;
            std::string e;
            if (!read_install(*j, ia, e)) return say(a, "Not installed: the answer could not be read (" + e + ").", true), false;
            if (ia.kind == InstallAnswer::ChooseFile) return open_picker(a, st.id, st.name, ia.files), false;
            if (ia.kind == InstallAnswer::ChooseVariant) return say(a, "Not installed: this archive holds several mods; use the launcher's Mods page for it.", true), false;
            if (ia.installed.empty()) return say(a, "Nothing was installed.", true), false;
            a.changed_local = true;
            for (Row& row : a.page.rows)
                if (row.id == st.id) row.installed = true;
            a.install_head = (ia.updated ? "Updated " : "Installed ") + names_of(ia.installed) + ": ";
            a.install_names = ia.installed;
            a.install_extra.clear();
            if (ia.others > 0 && !ia.picked_label.empty()) a.install_extra = " (took the newest file, " + ia.picked_label + "; " + std::to_string(ia.others) + " other file" + (ia.others > 1 ? "s" : "") + " exist.)";
            std::string w = a.install_head + "restart the game to apply." + a.install_extra;
            say(a, w, false);
            break;
        }
        default: break;
    }
    return true;
}

void progress_cb(const std::string& tail, void*) {
    App& a = app();
    std::lock_guard<std::mutex> lk(a.mu);
    read_progress(tail, a.prog);
}

void worker(std::vector<Step> steps) {
    App& a = app();
    for (const Step& st : steps) {
        {
            std::lock_guard<std::mutex> lk(a.mu);
            a.busy_kind = st.kind;
            a.prog = Progress();
            if (a.cancel.load()) break;
        }
        // (the command word and the sub-command only: never a name or a path of the player's)
        size_t first = 0;
        while (first < st.argv.size() && (st.argv[first].empty() || st.argv[first][0] == '-' || st.argv[first].find(".py") != std::string::npos || st.argv[first].find("ython") != std::string::npos || st.argv[first] == "utf8" || st.argv[first].find("modmgr") != std::string::npos)) first++;
        note("mods: helper starts: " + (first < st.argv.size() ? st.argv[first] : std::string("?")) + (first + 1 < st.argv.size() && st.argv[first] == "gb" ? " " + st.argv[first + 1] : std::string()));
        const auto t_run = std::chrono::steady_clock::now();
        const RunOut r = run_process(st.argv, a.game, kAnswerCap, st.timeout_ms, a.cancel, st.kind == J_INSTALL ? progress_cb : nullptr, nullptr);
        note("mods: helper ended: exit " + std::to_string(r.exit_code) + ", " + std::to_string(r.out.size()) + " bytes, " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_run).count()) + " ms" + (r.cancelled ? ", cancelled" : r.timed_out ? ", timed out" : r.too_big ? ", too big" : ""));
        Json j;
        std::string perr;
        const bool parsed = r.started && !r.cancelled && !r.timed_out && !r.too_big && parse(r.out.data(), r.out.size(), j, perr);
        if (!apply(a, st, r, parsed ? &j : nullptr, perr)) break;
    }
    std::lock_guard<std::mutex> lk(a.mu);
    a.busy = false, a.busy_kind = J_NONE;
}

/// Starts the steps on a worker thread (the lock held by the caller; nothing runs while busy)
void start(App& a, std::vector<Step> steps, const std::string& label) {
    if (a.busy || !a.found || steps.empty() || a.shutting) return;
    static bool registered = false;
    if (!registered) registered = true, atexit([] { shutdown(); });
    a.busy = true, a.busy_kind = steps[0].kind, a.busy_text = label, a.cancel = false, a.prog = Progress();
    try {
        std::thread(worker, std::move(steps)).detach();
    } catch (...) {
        a.busy = false, say(a, "The mod manager could not be started (no thread).", true);
    }
}
Step status_step(App& a) { return {J_STATUS, a_status(a.launch, a.start_id), kStatusMs, 0, ""}; }
void start_list(App& a) {
    std::vector<Step> v;
    if (a.cats.empty() && !a.cats_tried) v.push_back({J_CATEGORIES, a_gb_categories(a.launch), kNetMs, 0, ""});
    const long long cat = a.cat > 0 && a.cat <= (int)a.cats.size() ? a.cats[(size_t)a.cat - 1].id : 0;
    v.push_back({J_LIST, a_gb_list(a.launch, a.want_page, a.sort, a.text, cat), kNetMs, 0, ""});
    start(a, std::move(v), "Searching GameBanana");
}
void start_install(App& a, long long id, long long file, const std::string& name) {
    start(a, {{J_INSTALL, a_gb_install(a.launch, id, file), kInstallMs, id, name}, status_step(a)}, "Installing " + name);
}

const Row* result_row(const App& a, int line) {
    const int i = line - kFirstResult;
    return a.page_ok && i >= 0 && i < (int)a.page.rows.size() ? &a.page.rows[(size_t)i] : nullptr;
}
void change_view(App& a, View v) {
    if (a.view == v) return;
    a.view = v, a.remove_ask = -1, a.pick_open = false;
    (v == kSearch ? a.ssel : a.isel) = 0;   // (the cursor stays on the switch: Down goes to the first line)
    if (v == kSearch && !a.gb_opened) a.gb_opened = true, a.want_list = true, a.want_page = 1;   // (the first time: the notice is shown, the fetch begins)
}
void activate_cell(App& a, int line, int cell) {
    const int i = line - 1;
    if (i < 0 || i >= (int)a.st.mods.size()) return;
    const Mod& m = a.st.mods[(size_t)i];
    if (cell != kCellRemove) a.remove_ask = -1;
    if (m.locked && (cell == kCellSwitch)) return say(a, m.title + " sits inside a folder that is off: switch that folder.", true);
    switch (cell) {
        case kCellSwitch:
            start(a, {{J_SWITCH, a_switch(a.launch, m.name, !m.enabled), kStatusMs, 0, m.title + (m.enabled ? " is off." : " is on.")}, status_step(a)}, "Switching " + m.title);
            break;
        case kCellUp:
        case kCellDown:
            start(a, {{J_MOVE, a_move(a.launch, m.name, cell == kCellUp), kStatusMs, 0, ""}, status_step(a)}, "Moving " + m.title);
            break;
        case kCellReadme:
            if (!m.has_readme) return say(a, m.title + " has no read-me.", false);
            start(a, {{J_README, a_readme(a.launch, m.name), kStatusMs, 0, m.title}}, "Reading " + m.title);
            break;
        case kCellRemove:
            if (a.remove_ask != line) return a.remove_ask = line, void();   // (the first press asks)
            a.remove_ask = -1;
            start(a, {{J_REMOVE, a_remove(a.launch, m.name), kStatusMs, 0, m.title}, status_step(a)}, "Removing " + m.title);
            break;
        default: break;
    }
}
void install_press(App& a, int line) {
    const Row* r = result_row(a, line);
    if (!r) return;
    if (r->installed) return say(a, r->name + " is installed already: see the Installed view.", false);
    if (!r->has_files) return say(a, "Refused: this mod has no file to download.", true);
    if (a.det_for == r->id && a.det_ok) {
        if (a.det.files.size() > 1) return open_picker(a, r->id, r->name, a.det.files);
        if (a.det.files.empty() || !a.det.files[0].installable)
            return say(a, "Refused: " + (a.det.files.empty() ? std::string("this mod has no file to download.") : a.det.files[0].refusal), true);
        return start_install(a, r->id, 0, r->name);
    }
    a.pending_install = r->id, a.det_want = r->id, a.det_for = 0, a.det_err.clear();   // (its page first: how many files)
    say(a, "Looking at " + r->name + "...", false);
}

}  // namespace

App& app() {
    static App a;
    return a;
}

void shown(const std::string& game_dir, void (*log)(const char*)) {
    App& a = app();
    std::lock_guard<std::mutex> lk(a.mu);
    if (a.resolved) return;
    a.resolved = true, a.game = game_dir, g_log = log;
    note("mods: the tab was opened for the first time: the mod manager's helper is looked for now (it is not started at launch)");
    Finder f;
    f.getenv_fn = [](const char* k) { return env_text(k); };
    f.exists = file_exists;
    f.read_text = read_small;
#ifdef _WIN32
    const bool win = true;
#else
    const bool win = false;
#endif
    std::vector<std::string> prefix;
    a.found = find_core(f, game_dir, win, prefix, a.why);
    note(a.found ? "mods: the mod manager's helper is found" : "mods: no mod manager helper: " + a.why);
    if (!a.found) return;
    a.launch.prefix = prefix, a.launch.game = game_dir;
    // (HL_MODMGR_ARGS, a developer's switch: more arguments for the core, split at spaces, such as the test server's --gb-api and --gb-host)
    const std::string extra = env_text("HL_MODMGR_ARGS");
    for (size_t i = 0; i < extra.size() && a.launch.extra.size() < 16;) {
        const size_t sp = extra.find_first_of(" \t", i);
        const std::string tok = extra.substr(i, sp == std::string::npos ? std::string::npos : sp - i);
        if (!tok.empty() && tok.size() < 300) a.launch.extra.push_back(tok);
        if (sp == std::string::npos) break;
        i = sp + 1;
    }
}

int tick(long long now) {
    App& a = app();
    std::lock_guard<std::mutex> lk(a.mu);
    if (!a.found || a.busy) return 0;
    if (a.pending_install < 0) {   // (the page came and the mod has one file: install it)
        const long long id = -a.pending_install;
        a.pending_install = 0;
        std::string name = a.det.name;
        start_install(a, id, 0, name);
        return kChanged;
    }
    if (a.view == kInstalled) {
        if (a.want_status || (!a.st_ok && a.st_err.empty())) {
            a.want_status = false;
            start(a, {status_step(a)}, "Reading the mods");
            return kChanged;
        }
        return 0;
    }
    if (a.want_list) {
        start_list(a);
        return kChanged;
    }
    // (a result left alone for a moment: its page, for the detail pane and for the one press that installs)
    const Row* r = result_row(a, a.ssel);
    const long long id = r ? r->id : 0;
    if (id != a.last_sel_id) a.last_sel_id = id, a.det_sel_since = now;
    const bool forced = a.det_want == id;
    if (id && (id != a.det_for || forced) && (now - a.det_sel_since > 350000000LL || forced)) {
        a.det_want = 0;
        a.det_ok = false;
        start(a, {{J_SHOW, a_gb_show(a.launch, id), kNetMs, id, ""}}, "Reading the mod's page");
        return kChanged;
    }
    return 0;
}

bool consumes_back() {
    App& a = app();
    std::lock_guard<std::mutex> lk(a.mu);
    return a.found && (a.remove_ask >= 0 || a.busy || a.pick_open);
}
bool typing() {
    App& a = app();
    std::lock_guard<std::mutex> lk(a.mu);
    return a.view == kSearch && a.ssel == kLineText && !a.pick_open;
}
int line_count() {
    App& a = app();
    std::lock_guard<std::mutex> lk(a.mu);
    return a.view == kInstalled ? 1 + (int)a.st.mods.size() : kFirstResult + (a.page_ok ? (int)a.page.rows.size() : 0);
}
void point(int line, int cell) {
    App& a = app();
    std::lock_guard<std::mutex> lk(a.mu);
    if (a.pick_open) return;
    if (a.view == kInstalled) {
        if (line != a.isel) a.remove_ask = -1;
        a.isel = line;
        if (line > 0 && cell >= 0 && cell < kCells) a.cell = cell;
    } else {
        a.ssel = line;
    }
}

int input(const Keys& k) {
    App& a = app();
    std::lock_guard<std::mutex> lk(a.mu);
    int out = 0;
    if (!a.found) return 0;
    if (a.pick_open) {   // (the file list of a mod with several files: the newest is chosen, a second press installs it)
        const int n = (int)a.pick_files.size();
        if (k.up) a.pick_sel = (a.pick_sel + n - 1) % n, out |= kChanged;
        if (k.down) a.pick_sel = (a.pick_sel + 1) % n, out |= kChanged;
        if (k.back) a.pick_open = false, out |= kChanged | kBackUsed;
        else if (k.confirm && !a.busy) {
            const FileInfo f = a.pick_files[(size_t)a.pick_sel];
            a.pick_open = false;
            start_install(a, a.pick_mod, f.id, a.pick_name);
            out |= kChanged;
        }
        return out;
    }
    if (k.back) {
        if (a.remove_ask >= 0) a.remove_ask = -1, out |= kChanged | kBackUsed;
        else if (a.busy) a.cancel = true, out |= kChanged | kBackUsed;
    }
    const int n = a.view == kInstalled ? 1 + (int)a.st.mods.size() : kFirstResult + (a.page_ok ? (int)a.page.rows.size() : 0);
    int& sel = a.view == kInstalled ? a.isel : a.ssel;
    if (n > 0) {
        if (k.up) sel = (sel + n - 1) % n, a.remove_ask = -1, out |= kChanged;
        if (k.down) sel = (sel + 1) % n, a.remove_ask = -1, out |= kChanged;
    }
    sel = std::clamp(sel, 0, std::max(0, n - 1));
    const View v = a.view;
    if (sel == 0) {   // (the view switch)
        if (k.left || k.right || k.confirm) {
            if (v == kInstalled && k.confirm && !a.st_err.empty()) a.st_err.clear();   // (Enter on a failed list: try again)
            else change_view(a, k.confirm ? (v == kInstalled ? kSearch : kInstalled) : k.left ? kInstalled : kSearch);
            out |= kChanged;
        }
        return out;
    }
    if (v == kInstalled) {
        if (k.left) a.cell = std::max(0, a.cell - 1), a.remove_ask = -1, out |= kChanged;
        if (k.right) a.cell = std::min(kCells - 1, a.cell + 1), a.remove_ask = -1, out |= kChanged;
        if (k.confirm) activate_cell(a, sel, a.cell), out |= kChanged;
        return out;
    }
    // ---- Search
    if (sel == kLineText) {
        for (char c : k.typed)
            if (c >= 0x20 && c < 0x7F && a.text.size() < 60) a.text += c, out |= kChanged;
        for (int i = 0; i < k.backspace && !a.text.empty(); i++) a.text.pop_back(), out |= kChanged;
        if (k.clear && !a.text.empty()) a.text.clear(), out |= kChanged;
        if (k.confirm) a.want_page = 1, a.want_list = true, out |= kChanged;
    } else if (sel == kLineCategory || sel == kLineSort) {
        const int d = (k.right || k.confirm ? 1 : 0) - (k.left ? 1 : 0);
        if (d) {
            if (sel == kLineCategory) a.cat = (a.cat + (int)a.cats.size() + 1 + d) % ((int)a.cats.size() + 1);
            else a.sort = (a.sort + sort_count() + d) % sort_count();
            a.want_page = 1, a.want_list = true, out |= kChanged;
        }
    } else {
        if (k.confirm) install_press(a, sel), out |= kChanged;
    }
    const bool prev = k.page_prev || (sel >= kFirstResult && k.left), next = k.page_next || (sel >= kFirstResult && k.right);
    if (a.page_ok && !a.busy) {
        if (prev && a.page.page > 1) a.want_page = a.page.page - 1, a.want_list = true, out |= kChanged;
        if (next && a.page.page < a.page.pages) a.want_page = a.page.page + 1, a.want_list = true, out |= kChanged;
    }
    return out;
}

void shutdown() {
    App& a = app();
    a.cancel = true;
    a.shutting = true;
    kill_all();
}

}  // namespace modmenu
