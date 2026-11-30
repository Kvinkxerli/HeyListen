// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

/* The Insert menu's Mods tab: the state and the actions (vk_menu.cpp draws it and feeds it the keys, the pad and the mouse).

   Two views: INSTALLED (the mods of the game folder: switch on and off, order, remove to mods/.removed, read me) and SEARCH (GameBanana's library
   of this game: search, category, sort, pages, a detail pane, ONE press on Install). Both talk to the mod manager's core (builder/py/hookshot_builder/
   mods.py, contract in docs/mod-manager-cli.md) as a HELPER PROCESS started from a worker thread (modmenu_proc.h): never on a game, render or menu
   thread, never blocking a frame. Nothing here runs, and no process starts, until the tab is shown for the first time (shown()); the network is not
   touched until the Search view is opened (and then only after its one-line notice is on the screen).

   Threads: the menu's thread calls input(), tick(), shown() and draws under app().mu; the worker takes the same mutex only to publish an answer. */
#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "modmenu_core.h"

namespace modmenu {

enum View { kInstalled = 0, kSearch = 1 };
enum JobKind { J_NONE, J_STATUS, J_SWITCH, J_MOVE, J_REMOVE, J_README, J_CATEGORIES, J_LIST, J_SHOW, J_INSTALL };

/// The lines of the Installed view: 0 the view switch, then one a mod. The Search view: 0 the switch, 1 the text, 2 the category, 3 the sort, then a
/// result a line
constexpr int kLineText = 1, kLineCategory = 2, kLineSort = 3, kFirstResult = 4;
/// The cells of a mod's line
enum ModCell { kCellSwitch, kCellUp, kCellDown, kCellReadme, kCellRemove, kCells };

struct App {
    std::mutex mu;
    // ---- the core
    bool resolved = false, found = false;
    Launch launch;
    std::string game, why;   // (why: one line, when the core was not found)
    // ---- the tab
    View view = kInstalled;
    // ---- Installed
    Status st;
    bool st_ok = false;
    std::string st_err, start_id;       // (start_id: the state id the first load saw; the game's mods are those)
    bool changed_local = false;         // (something was switched, moved, removed or installed in this session)
    int isel = 0, cell = kCellSwitch;
    int remove_ask = -1;                // (the line whose Remove waits for its second press)
    std::string readme_name, readme_text;
    // ---- Search
    bool gb_opened = false;             // (the Search view was opened once: its notice is shown from then on, and the fetch began)
    std::string text;
    std::vector<Category> cats;
    int cat = 0, sort = 0, ssel = kLineText;   // (cat: 0 all, else cats[cat - 1])
    Page page;
    bool page_ok = false;
    std::string page_err;
    int want_page = 1;
    bool want_list = false, want_status = false;
    Detail det;
    long long det_for = 0, det_want = 0, pending_install = 0;
    bool det_ok = false;
    std::string det_err;
    long long det_sel_since = 0;        // (ns when the selection settled)
    long long last_sel_id = 0;
    bool pick_open = false;
    int pick_sel = 0;
    long long pick_mod = 0;
    std::string pick_name;
    std::vector<FileInfo> pick_files;
    // ---- the one job that runs
    bool busy = false;
    JobKind busy_kind = J_NONE;
    std::string busy_text;
    Progress prog;
    std::atomic<bool> cancel{false};
    std::string result;                 // (the last result, in plain words)
    bool result_bad = false;
    long long result_at = 0;
    std::string install_head, install_extra;   // (the last install's sentence, finished when the list after it says whether the mod holds code)
    std::vector<std::string> install_names;
    bool cats_tried = false;
    bool shutting = false;
};
App& app();

/// What the menu feeds in (one tick)
struct Keys {
    bool up = false, down = false, left = false, right = false, confirm = false, back = false, page_prev = false, page_next = false, clear = false;
    int backspace = 0;
    std::string typed;     // (printable ASCII)
    bool clicked = false;  // (the mouse pressed on a cell: point() chose it first)
};
enum { kChanged = 1, kBackUsed = 2 };

/// The tab is on screen: the core is looked for, the Installed list loaded once. game_dir: the game folder
void shown(const std::string& game_dir, void (*log)(const char*) = nullptr);
/// Each menu tick while the tab is shown: what waits for the worker to be free (a reload, a search, a detail fetched after a rest on one line)
int tick(long long now_ns);
/// One tick of keys; the result is a mask of kChanged and kBackUsed (Esc closed a question or stopped a job: the menu stays open)
int input(const Keys& k);
/// The mouse over or on a line and cell
void point(int line, int cell);
/// Esc belongs to the tab now (a Remove asked, a file list open, a job running)
bool consumes_back();
/// The text field has the keyboard (Q and E type there, they do not change the tab)
bool typing();
/// How many lines the view has now
int line_count();
/// Kill the helper (the game is closing)
void shutdown();

/// The sentences the page shows (so that a test can read them)
inline const char* kGbNotice = "This list comes from GameBanana: opening it contacts gamebanana.com.";
inline const char* kPadNote = "With a pad: pick a category and a sort, and use the pages. Typing a search needs a keyboard.";

}  // namespace modmenu
