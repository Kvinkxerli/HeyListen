// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
// gpu/vk/modmenu.cpp driven as the menu drives it (keys in, ticks), against tests/modmenu_stub_core.py through the real helper process layer.
// Usage: modmenu_flow_test <python> <stub script> <game folder (empty)>
#include "../gpu/vk/modmenu.h"
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <thread>
#ifdef _WIN32
#include <stdlib.h>
#endif

using namespace modmenu;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static long long ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static void settle() {   // (ticks until nothing runs and nothing waits, for at least 0.8 s: the detail fetch rests 0.35 s)
    const auto t0 = std::chrono::steady_clock::now();
    int quiet = 0;
    while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60)) {
        tick(ns());
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        App& a = app();
        std::lock_guard<std::mutex> lk(a.mu);
        quiet = !a.busy && !a.want_list && !a.want_status && a.pending_install == 0 ? quiet + 1 : 0;
        if (quiet > 32) return;
    }
    printf("settle timed out\n");
    failures++;
}
static void key(Keys k) { input(k); }
static Keys K() { return Keys(); }
static void press_down(int n = 1) { for (int i = 0; i < n; i++) { Keys k; k.down = true; input(k); } }
static void press_up(int n = 1) { for (int i = 0; i < n; i++) { Keys k; k.up = true; input(k); } }
static void press_right(int n = 1) { for (int i = 0; i < n; i++) { Keys k; k.right = true; input(k); } }
static void press_left(int n = 1) { for (int i = 0; i < n; i++) { Keys k; k.left = true; input(k); } }
static void press_ok() { Keys k; k.confirm = true; input(k); }
static void press_back() { Keys k; k.back = true; input(k); }
static void type(const std::string& t) { Keys k; k.typed = t; input(k); }
static std::string calls(const std::string& game) {
    std::ifstream f(game + "/stub_calls.txt");
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 4) return 2;
    const std::string py = argv[1], script = argv[2], game = argv[3];
#ifdef _WIN32
    _putenv_s("HL_MODMGR_PYTHON", py.c_str());
    _putenv_s("HL_MODMGR_SCRIPT", script.c_str());
#else
    setenv("HL_MODMGR_PYTHON", py.c_str(), 1);
    setenv("HL_MODMGR_SCRIPT", script.c_str(), 1);
#endif
    App& a = app();
    // nothing before the tab is shown
    CHECK(calls(game).empty());
    tick(ns());
    CHECK(calls(game).empty());
    shown(game);
    CHECK(a.found);
    settle();
    // ---- Installed
    { std::lock_guard<std::mutex> lk(a.mu);
      CHECK(a.st_ok && a.st.mods.size() == 3);
      CHECK(a.st.mods[1].title == "caf? %s %n mod" && !a.st.mods[1].enabled);          // the title is drawn reduced, the name stays exact
      CHECK(a.st.mods[1].name == "caf\xC3\xA9 %s %n mod");
      CHECK(a.st.mods[2].code && a.st.mods[0].conflict.size() && a.st.mods[0].author == "Zed" && a.st.mods[0].has_readme);
      CHECK(a.st.changed_since == -1 && !a.start_id.empty()); }
    CHECK(calls(game).find("\"gb\"") == std::string::npos);                              // no network before the Search view
    CHECK(calls(game).find("--ascii") != std::string::npos && calls(game).find("--maxlen=") != std::string::npos);
    press_down();                                                                         // line 1: Gold Sword, cell: the switch
    press_ok();
    settle();
    { std::lock_guard<std::mutex> lk(a.mu);
      CHECK(!a.st.mods[0].enabled);                                                       // switched off
      CHECK(a.st.changed_since == 1 && a.changed_local);                                  // "restart to apply"
      CHECK(a.result == "Gold Sword is off." && !a.result_bad); }
    press_down(); press_ok(); settle();                                                   // the odd name: switched on, the exact name passed back
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.st.mods[1].enabled); }
    CHECK(calls(game).find("caf\\u00e9 %s %n mod") != std::string::npos);
    press_down(); press_right();                                                           // line 3 (Fast Boots), cell Up
    press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.st.mods[1].name == "Fast Boots" && a.st.mods[2].name != "Fast Boots"); }
    { std::lock_guard<std::mutex> lk(a.mu); a.view = kInstalled; a.isel = 1; a.cell = kCellReadme; }
    press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.readme_name == "Gold Sword" && a.readme_text.find("Caf?") != std::string::npos && a.readme_text.find("%s %n") != std::string::npos); }
    // remove: the first press asks, a second removes, Esc cancels
    { std::lock_guard<std::mutex> lk(a.mu); a.cell = kCellRemove; }
    press_ok();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.remove_ask == 1 && a.st.mods.size() == 3); }
    press_back();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.remove_ask == -1); }
    press_ok(); press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.st.mods.size() == 2 && a.result.find("moved to mods/.removed") != std::string::npos); }
    // ---- Search: the network is touched only now
    press_up(); press_right();                                                            // line 0, Right: the Search view
    settle();
    press_down();                                                                         // the text line
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.view == kSearch && a.gb_opened && a.page_ok && a.page.rows.size() == 5 && a.cats.size() == 2);
      CHECK(a.page.rows[0].name == "Mod 1 ?? %s"); }
    CHECK(calls(game).find("\"gb\", \"categories\"") != std::string::npos);
    // the hostile and broken answers: one plain line
    CHECK(typing()); type("down"); press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(!a.page_ok && a.page_err.find("service is down") != std::string::npos); }
    { Keys k; k.clear = true; input(k); } type("broken"); press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(!a.page_ok && a.page_err.find("could not be read") != std::string::npos); }
    { Keys k; k.clear = true; input(k); } type("huge"); press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(!a.page_ok && a.page_err.find("too big") != std::string::npos); }
    { Keys k; k.clear = true; input(k); } type("none"); press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.page_ok && a.page.rows.empty()); }
    { Keys k; k.clear = true; input(k); } type("Ab-c"); { Keys k; k.backspace = 1; input(k); } press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.text == "Ab-" && a.page_ok && a.page.rows.size() == 5); }
    CHECK(calls(game).find("--search=Ab-") != std::string::npos);
    // paging and the sort
    press_down(); press_down(); press_right(); settle();                                  // sort: next
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.sort == 1); }
    CHECK(calls(game).find("--sort=Generic_MostLiked") != std::string::npos);
    press_down(); press_right(); settle();                                                // on a result: next page
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.page.page == 2); }
    // ---- one press installs a mod with one file (101)
    press_down(); settle();                                                               // line 5 = id 102?  (line 4 = 101): go back to 4
    press_up(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.det_for == 101 && a.det_ok && a.det.files.size() == 1); }
    press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu);
      CHECK(a.result.rfind("Installed Mod 1: restart the game to apply.", 0) == 0 && !a.result_bad);
      CHECK(a.page.rows[0].installed && a.st.mods.size() == 3 && a.st.changed_since == 1); }
    CHECK(calls(game).find("--file=auto") != std::string::npos);
    // ---- a mod with two files: the newest is preselected, two presses install
    press_down(); settle();                                                               // 102
    press_ok();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.pick_open && a.pick_files.size() == 2 && a.pick_sel == 0 && a.pick_files[0].label == "Newest"); }
    press_back();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(!a.pick_open); }
    press_ok(); press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.result.rfind("Installed Mod 2", 0) == 0); }
    CHECK(calls(game).find("--file=1021") != std::string::npos);
    // ---- a mod GameBanana has not checked: its sentence, nothing installed
    press_down(); press_down(); settle();                                                 // 104
    press_ok();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.pick_open || a.result_bad); }
    { std::lock_guard<std::mutex> lk(a.mu); if (a.pick_open) a.pick_open = false; }
    // ---- a refused one (105: the core's sentence)
    press_down(); settle(); press_ok(); press_ok(); settle();
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.result_bad && a.result.find("refused: this archive adds a code module") != std::string::npos); }
    // ---- Cancel during an install
    press_up(); press_up(); settle();                                                     // 103: one file
#ifdef _WIN32
    _putenv_s("STUB_SLOW", "3");
#else
    setenv("STUB_SLOW", "3", 1);
#endif
    press_ok();
    for (int i = 0; i < 100; i++) { tick(ns()); std::this_thread::sleep_for(std::chrono::milliseconds(30)); std::lock_guard<std::mutex> lk(a.mu); if (a.busy_kind == J_INSTALL && a.prog.stage == 1 && a.prog.done > 0) break; }
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.busy && a.busy_kind == J_INSTALL && a.prog.stage == 1 && a.prog.total == 4194304 && a.prog.done >= 1048576); }
    press_back();
    const auto t0 = std::chrono::steady_clock::now();
    settle();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(8));
    { std::lock_guard<std::mutex> lk(a.mu); CHECK(a.result == "Cancelled." && !a.result_bad && !a.page.rows[2].installed); }
    shutdown();
    printf(failures ? "%d FAILED\n" : "ok\n", failures);
    return failures ? 1 : 0;
}
