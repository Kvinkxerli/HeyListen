// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// The Mods tab's page (modmenu.h holds its state and actions). Included by vk_menu.cpp INSIDE its anonymous namespace, after the cells and the
// help box and before draw_options: it draws with those. Everything shown here was reduced to printable ASCII when it was read (modmenu_core.h reduce).

/// A small button in a mod's line: its label, focused when it is the selected line's cell
void mods_button(ui::Ctx& c, ImVec2 a, ImVec2 b, const char* label, bool focus, bool dim, int line, int cell) {
    const float s = c.s, mid = (a.y + b.y) * 0.5f, in = 4 * s;
    c.d->AddRectFilled(a, b, ui::kCellDark);
    c.d->AddRect(a, b, ui::kEdge, 0, std::max(1.0f, s));
    if (focus) ui::gold(c, a + ImVec2(in, in), b - ImVec2(in, in));
    ui::text_mid_centre(c, focus ? c.f.strong : c.f.body, 15.5f * s, (a.x + b.x) * 0.5f, mid, focus ? ui::kGoldInk : dim ? ui::kDim : ui::kInk, label);
    if (focus) ui::glow(c, a, b);
    hits.add(a.x, a.y, b.x, b.y, menu_hit::kMods, line, 0, 0, 0, 0, cell);
}
void mods_arrow_button(ui::Ctx& c, ImVec2 a, ImVec2 b, bool up, bool focus, int line, int cell) {
    const float s = c.s, mid = (a.y + b.y) * 0.5f;
    c.d->AddRectFilled(a, b, ui::kCellDark);
    c.d->AddRect(a, b, ui::kEdge, 0, std::max(1.0f, s));
    if (focus) ui::gold(c, a + ImVec2(4 * s, 4 * s), b - ImVec2(4 * s, 4 * s));
    const ImU32 ink = focus ? ui::kGoldInk : ui::kInk;
    const float cx = (a.x + b.x) * 0.5f, r = 7 * s;
    c.d->AddTriangleFilled(up ? ImVec2(cx, mid - r) : ImVec2(cx, mid + r), ImVec2(cx - r, up ? mid + r * 0.7f : mid - r * 0.7f),
                           ImVec2(cx + r, up ? mid + r * 0.7f : mid - r * 0.7f), ink);
    if (focus) ui::glow(c, a, b);
    hits.add(a.x, a.y, b.x, b.y, menu_hit::kMods, line, 0, 0, 0, 0, cell);
}

/// The whole page under the banner (the tab strip is drawn by draw_options)
void draw_mods_page(ui::Ctx& c, float hh) {
    namespace mm = modmenu;
    mm::App& A = mm::app();
    std::lock_guard<std::mutex> lock(A.mu);
    const float s = c.s;
    float cx0, cx1, hx0, hx1;
    bool narrow;
    columns(c, &cx0, &cx1, &hx0, &hx1, &narrow);
    column(c, cx0, cx1, hh);
    const bool search = A.view == mm::kSearch;
    const float bar_top = ui::prompt_bar_top(c);
    const float bottom_all = std::min(bar_top, c.h - c.safe) - 10 * s;
    const float rx0 = cx0 + 26 * s, rx1 = cx1 - 26 * s, pitch = 46 * s, rh = 38 * s;
    float y = hh + 16 * s;
    const char* title = nullptr;
    std::string help, hint, gold;
    ui::Prompt prompts[6];
    int pn = 0;
    prompts[pn++] = {ui::kUpDown, "Choose"};
    if (!A.found) {   // (no core: one line and what to do)
        ui::para(c, c.f.body, 18 * s, ImVec2(rx0, y + 8 * s), ui::kInk, A.why.c_str(), rx1 - rx0);
        prompts[pn++] = {ui::kTabs, "Tabs"}, prompts[pn++] = {ui::kBack, "Close"};
        ui::prompt_bar(c, prompts, pn);
        return;
    }
    // ---- line 0: the view switch
    {
        const bool sel = (search ? A.ssel : A.isel) == 0;
        const ImVec2 a(rx0, y), b(rx1, y + rh);
        const float xm = (a.x + b.x) * 0.5f;
        char left[48];
        snprintf(left, sizeof left, "Installed (%d)", (int)A.st.mods.size());
        c.d->AddRectFilled(a, b, ui::kCellDark);
        c.d->AddRect(a, b, ui::kEdge, 0, std::max(1.0f, s));
        const ImVec2 fa = search ? ImVec2(xm, a.y + 4 * s) : a + ImVec2(4 * s, 4 * s), fb = search ? b - ImVec2(4 * s, 4 * s) : ImVec2(xm, b.y - 4 * s);
        if (sel) ui::gold(c, fa, fb);
        else c.d->AddRectFilled(fa, fb, ui::kBronze);
        const ImU32 on = sel ? ui::kGoldInk : ui::kInk;
        ui::text_mid_centre(c, search ? c.f.body : c.f.strong, 18 * s, (a.x + xm) * 0.5f, (a.y + b.y) * 0.5f, search ? ui::kDim : on, left);
        ui::text_mid_centre(c, search ? c.f.strong : c.f.body, 18 * s, (xm + b.x) * 0.5f, (a.y + b.y) * 0.5f, search ? on : ui::kDim, "Search GameBanana");
        if (sel) ui::glow(c, a, b);
        hits.add(a.x, a.y, xm, b.y, menu_hit::kMods, 0, 0, 0, 0, 0, 0);
        hits.add(xm, a.y, b.x, b.y, menu_hit::kMods, 0, 0, 0, 0, 0, 1);
        y += pitch;
    }
    // ---- the Search view's three fixed lines
    if (search) {
        const char* names[3] = {"Search", "Category", "Sort by"};
        for (int k = 0; k < 3; k++) {
            const int line = mm::kLineText + k;
            const bool sel = A.ssel == line;
            const float split = rx0 + (rx1 - rx0) * 0.30f;
            name_cell(c, ImVec2(rx0, y), ImVec2(split, y + rh), names[k], sel);
            std::string v;
            bool arrows = true;
            if (k == 0) {
                v = A.text.empty() ? (sel ? "type here, then Enter" : "(all mods)") : A.text;
                if (sel && !A.text.empty()) v += "_";
                arrows = false;
            } else if (k == 1) {
                v = A.cat == 0 || A.cat > (int)A.cats.size() ? "All categories" : A.cats[(size_t)A.cat - 1].name;
            } else {
                v = mm::sort_names()[A.sort];
            }
            choice_cell(c, ImVec2(split, y), ImVec2(rx1, y + rh), fit(c, c.f.body, 18 * s, rx1 - split - 60 * s, v, false), sel, arrows, arrows, false);
            hits.add(rx0, y, rx1, y + rh, menu_hit::kMods, line, 0, 0, 0, 0, -1);
            y += pitch;
        }
    }
    // ---- the status lines: what changed, what is going on, the last result
    {
        std::string l1, l1b, l2;
        ImU32 col1 = ui::kGoldHi, col2 = ui::kSoft;
        const bool restart = !search && ((A.st.changed_since == 1) || (A.st.changed_since < 0 && A.changed_local));
        if (restart) l1 = "Restart the game to apply what you changed.";
        if (!search && A.st.needs_rebuild) l1b = "Code mods changed: close the game and rebuild it from the launcher.";
        if (search && A.gb_opened) l1 = mm::kGbNotice, col1 = ui::kSoft;
        if (A.busy) {
            l2 = A.busy_text;
            if (A.busy_kind == mm::J_INSTALL && A.prog.stage) {
                static const char* st[] = {"", "downloading", "checking", "unpacking"};
                l2 += std::string(": ") + st[A.prog.stage];
                if (A.prog.stage == 1 && A.prog.total > 0) {
                    char t[48];
                    snprintf(t, sizeof t, " %d%%", (int)std::min<long long>(100, A.prog.done * 100 / A.prog.total));
                    l2 += t;
                }
                l2 += "   (Esc cancels)";
            } else l2 += "...";
            col2 = ui::kInk;
        } else if (!A.result.empty()) l2 = A.result, col2 = A.result_bad ? ui::rgba(255, 150, 120) : ui::kInk;
        else if (!search && !A.st_err.empty()) l2 = A.st_err + " (Enter tries again)", col2 = ui::rgba(255, 150, 120);
        else if (search && !A.page_err.empty()) l2 = A.page_err, col2 = ui::rgba(255, 150, 120);
        else if (search && A.page_ok) {
            char t[96];
            snprintf(t, sizeof t, "%s%d mods, page %d of %d", A.page.rows.empty() ? "No mod found. " : "", (int)A.page.total, A.page.page, A.page.pages);
            l2 = t;
        }
        const float w = rx1 - rx0;
        for (int k = 0; k < 3; k++) {
            const std::string& t = k == 0 ? l1 : k == 1 ? l1b : l2;
            if (t.empty()) continue;
            if (k == 2) {   // (the result: as long as it is, over at most three lines)
                const float ph = std::min(ui::para(c, c.f.body, 16 * s, ImVec2(), 0, t.c_str(), w - 8 * s, false), 66 * s);
                c.d->PushClipRect(ImVec2(rx0, y), ImVec2(rx1, y + ph + 2 * s), true);
                ui::para(c, c.f.body, 16 * s, ImVec2(rx0 + 4 * s, y + 2 * s), col2, t.c_str(), w - 8 * s);
                c.d->PopClipRect();
                y += ph + 2 * s;
                continue;
            }
            ui::text_mid(c, c.f.body, 16 * s, rx0 + 4 * s, y + 10 * s, col1, fit(c, c.f.body, 16 * s, w - 8 * s, t, false).c_str());
            y += 22 * s;
        }
        y += 8 * s;
    }
    // ---- the list
    const int header = search ? mm::kFirstResult : 1;
    const int total = search ? (A.page_ok ? (int)A.page.rows.size() : 0) : (int)A.st.mods.size();
    const int sel_line = search ? A.ssel : A.isel;
    const float list_top = y, list_bottom = bottom_all - (search && c.pad ? 24 * s : 0);
    int shown = 0;
    const float first = scroll_rows(TAB_MODS, std::max(total, 1), std::max(sel_line - header, 0), list_top, list_bottom, pitch, &shown);
    scroll_bar(c, cx0 + 12 * s, list_top, list_top + shown * pitch - (pitch - rh), total, shown, first);
    c.d->PushClipRect(ImVec2(cx0, list_top - 4 * s), ImVec2(cx1, list_bottom + 4 * s));
    if (total == 0 && !A.busy) {
        const char* none = search ? (A.page_ok ? "Nothing matches. Change the search, the category or the sort." : "") : (A.st_ok ? "No mod is installed. Open Search GameBanana to add one." : "");
        ui::text_mid(c, c.f.body, 17 * s, rx0 + 8 * s, list_top + 20 * s, ui::kSoft, none);
    }
    for (int i = 0; i < total; i++) {
        const float ry = list_top + (i - first) * pitch;
        if (ry + rh < list_top - 4 * s || ry > list_bottom + 4 * s) continue;
        const int line = header + i;
        const bool sel = sel_line == line;
        if (!search) {
            const mm::Mod& m = A.st.mods[(size_t)i];
            const float kw = 52 * s, bw = 52 * s, aw = 32 * s, rw = 76 * s, xw = 72 * s, gap = 4 * s;
            float x = rx1 - xw;
            const float x_remove = x;
            x -= gap + rw;
            const float x_read = x;
            x -= gap + aw;
            const float x_down = x;
            x -= gap + aw;
            const float x_up = x;
            x -= gap + bw;
            const float x_sw = x;
            x -= gap + kw;
            const float x_kind = x;
            const std::string label = m.title + (m.locked ? "  (folder is off)" : "");
            name_cell(c, ImVec2(rx0, ry), ImVec2(x_kind - gap, ry + rh), label.c_str(), sel, false, 18.0f, !m.enabled);
            hits.add(rx0, ry, x_kind - gap, ry + rh, menu_hit::kMods, line, 0, 0, 0, 0, -1);
            const char* kind = m.code && m.files ? "both" : m.code ? "code" : "files";
            c.d->AddRectFilled(ImVec2(x_kind, ry), ImVec2(x_kind + kw, ry + rh), ui::kCellDark);
            c.d->AddRect(ImVec2(x_kind, ry), ImVec2(x_kind + kw, ry + rh), ui::kEdge, 0, std::max(1.0f, s));
            ui::text_mid_centre(c, c.f.body, 15.5f * s, x_kind + kw * 0.5f, ry + rh * 0.5f, m.code ? ui::kGoldHi : ui::kSoft, kind);
            {   // (the switch: filled when on)
                const bool f = sel && A.cell == mm::kCellSwitch;
                const ImVec2 a(x_sw, ry), b(x_sw + bw, ry + rh);
                c.d->AddRectFilled(a, b, ui::kCellDark);
                c.d->AddRect(a, b, ui::kEdge, 0, std::max(1.0f, s));
                if (f) ui::gold(c, a + ImVec2(4 * s, 4 * s), b - ImVec2(4 * s, 4 * s));
                else if (m.enabled) c.d->AddRectFilled(a + ImVec2(4 * s, 4 * s), b - ImVec2(4 * s, 4 * s), ui::kBronze);
                ui::text_mid_centre(c, f || m.enabled ? c.f.strong : c.f.body, 15.5f * s, x_sw + bw * 0.5f, ry + rh * 0.5f,
                                    f ? ui::kGoldInk : m.enabled ? ui::kInkBright : ui::kDim, m.enabled ? "ON" : "OFF");
                if (f) ui::glow(c, a, b);
            }
            hits.add(x_sw, ry, x_sw + bw, ry + rh, menu_hit::kMods, line, 0, 0, 0, 0, mm::kCellSwitch);
            mods_arrow_button(c, ImVec2(x_up, ry), ImVec2(x_up + aw, ry + rh), true, sel && A.cell == mm::kCellUp, line, mm::kCellUp);
            mods_arrow_button(c, ImVec2(x_down, ry), ImVec2(x_down + aw, ry + rh), false, sel && A.cell == mm::kCellDown, line, mm::kCellDown);
            mods_button(c, ImVec2(x_read, ry), ImVec2(x_read + rw, ry + rh), "Read me", sel && A.cell == mm::kCellReadme, !m.has_readme, line, mm::kCellReadme);
            mods_button(c, ImVec2(x_remove, ry), ImVec2(x_remove + xw, ry + rh), A.remove_ask == line ? "Sure?" : "Remove",
                        sel && A.cell == mm::kCellRemove, false, line, mm::kCellRemove);
            if (sel) {
                title = m.title.c_str();
                char t[160];
                snprintf(t, sizeof t, "%s, %s. %d file%s, %s. Place %d of %d (the last one wins).", m.code && m.files ? "Files and code" : m.code ? "Code" : "Files",
                         m.enabled ? "on" : "off", m.file_count, m.file_count == 1 ? "" : "s", mm::size_text(m.size).c_str(), m.order, (int)A.st.mods.size());
                help = t;
                if (!m.author.empty() || !m.source.empty())
                    help += std::string(" ") + (m.author.empty() ? "" : "By " + m.author + ". ") + (m.source.empty() ? "" : "Installed from " + m.source + ".");
                if (m.code) hint = A.st.needs_rebuild ? "Code mod: close the game and rebuild it from the launcher to use it." : "Code mod: it is part of the game's last build.";
                if (!m.conflict.empty()) hint += std::string(hint.empty() ? "" : " ") + m.conflict;
                if (!m.warning.empty()) hint += std::string(hint.empty() ? "" : " ") + m.warning;
                if (A.readme_name == m.title && !A.readme_text.empty()) help += "  Read me: " + A.readme_text;
                gold = "Changes apply at the next start of the game";
            }
        } else {
            const mm::Row& r = A.page.rows[(size_t)i];
            const float iw = 86 * s, lw = 52 * s, aw = 150 * s, gap = 4 * s;
            const float x_i = rx1 - iw, x_l = x_i - gap - lw, x_a = x_l - gap - aw;
            name_cell(c, ImVec2(rx0, ry), ImVec2(x_a - gap, ry + rh), r.name.c_str(), sel);
            c.d->AddRectFilled(ImVec2(x_a, ry), ImVec2(x_l - gap, ry + rh), ui::kCellDark);
            c.d->AddRect(ImVec2(x_a, ry), ImVec2(x_l - gap, ry + rh), ui::kEdge, 0, std::max(1.0f, s));
            const std::string by = r.author;
            ui::text_mid(c, c.f.body, 15 * s, x_a + 8 * s, ry + rh * 0.5f, ui::kSoft, fit(c, c.f.body, 15 * s, aw - 12 * s, by, false).c_str());
            char lk[24];
            snprintf(lk, sizeof lk, "%lld", r.likes);
            c.d->AddRectFilled(ImVec2(x_l, ry), ImVec2(x_i - gap, ry + rh), ui::kCellDark);
            c.d->AddRect(ImVec2(x_l, ry), ImVec2(x_i - gap, ry + rh), ui::kEdge, 0, std::max(1.0f, s));
            ui::text_mid_centre(c, c.f.body, 16 * s, x_l + lw * 0.5f, ry + rh * 0.5f, ui::kSoft, lk);
            mods_button(c, ImVec2(x_i, ry), ImVec2(x_i + iw, ry + rh), r.installed ? "Installed" : "Install", sel, r.installed, line, 0);
            hits.add(rx0, ry, x_i - gap, ry + rh, menu_hit::kMods, line, 0, 0, 0, 0, -1);
            if (sel) {
                title = r.name.c_str();
                if (A.det_for == r.id && A.det_ok) {
                    help = A.det.description;
                    if (!A.det.license.empty()) help += "\nLicence: " + A.det.license;
                    for (const mm::FileInfo& f : A.det.files) {
                        char t[200];
                        snprintf(t, sizeof t, "%s%s: %s, %s%s", hint.empty() ? "" : "\n", f.label.c_str(), mm::size_text(f.size).c_str(),
                                 mm::date_text(f.date).c_str(), f.installable ? "" : " (cannot be installed)");
                        hint += t;
                    }
                } else if (A.det_for == r.id && !A.det_ok) help = A.det_err.empty() ? "The page could not be read." : A.det_err;
                else help = "Reading the mod's page...";
                gold = r.installed ? "Installed already" : "Enter installs it";
            }
        }
    }
    c.d->PopClipRect();
    if (search && c.pad) ui::text_mid(c, c.f.body, 15 * s, rx0 + 4 * s, bottom_all - 8 * s, ui::kDim, mm::kPadNote);
    // ---- the right side: the selected line's detail (the help box of the other tabs)
    const float hy = std::max(hh + 26 * s, c.h * 0.22f);
    if (!narrow)
        help_box(c, hx0, hx1, hy, title ? title : (search ? "GameBanana" : "Installed mods"),
                 title ? help.c_str() : (search ? "Mods for this game, from GameBanana's library. Each press of Install downloads ONE file, checks it and puts it in the mods folder." :
                                                  "Switch a mod on or off, change the order (the last one wins), read its notes or remove it: it moves to mods/.removed, nothing is deleted."),
                 hint.empty() ? nullptr : hint.c_str(), gold.empty() ? nullptr : gold.c_str(), 0, false, hh + 18 * s, bottom_all);
    // ---- the file list of a mod with several files
    if (A.pick_open) {
        const float W = 560 * s, n = (float)A.pick_files.size(), H = (96 + 42 * n) * s;
        const ImVec2 a((c.w - W) * 0.5f, (c.h - H) * 0.5f), b(a.x + W, a.y + H);
        c.d->AddRectFilled(ImVec2(0, 0), ImVec2(c.w, c.h), ui::rgba(0, 0, 0, 120));
        ui::box(c, a, b);
        ui::text_mid(c, c.f.heading, 21 * s, a.x + 24 * s, a.y + 30 * s, ui::kInk, fit(c, c.f.heading, 21 * s, W - 48 * s, "Which file of " + A.pick_name + "?", false).c_str());
        for (int k = 0; k < (int)A.pick_files.size(); k++) {
            const mm::FileInfo& f = A.pick_files[(size_t)k];
            const float fy = a.y + 56 * s + k * 42 * s;
            char t[160];
            snprintf(t, sizeof t, "%s%s  %s", f.label.c_str(), k == 0 ? "  (newest)" : "", mm::size_text(f.size).c_str());
            name_cell(c, ImVec2(a.x + 24 * s, fy), ImVec2(b.x - 24 * s, fy + 36 * s), t, k == A.pick_sel);
        }
        prompts[0] = {ui::kUpDown, "Choose"};
        prompts[1] = {ui::kConfirm, "Install"};
        prompts[2] = {ui::kBack, "Cancel"};
        ui::prompt_bar(c, prompts, 3);
        return;
    }
    // ---- the prompts
    if (sel_line == 0) prompts[pn++] = {ui::kLeftRight, "View"};
    else if (!search) {
        static const char* const cells[] = {"On or off", "Move up", "Move down", "Read me", "Remove"};
        prompts[pn++] = {ui::kLeftRight, "Button"};
        prompts[pn++] = {ui::kConfirm, A.remove_ask == sel_line ? "Remove now" : cells[std::clamp(A.cell, 0, 4)]};
    } else if (sel_line == mm::kLineText) prompts[pn++] = {ui::kConfirm, "Search"};
    else if (sel_line < mm::kFirstResult) prompts[pn++] = {ui::kLeftRight, "Change"};
    else prompts[pn++] = {ui::kConfirm, "Install"}, prompts[pn++] = {ui::kLeftRight, "Page"};
    if (pn < 5) prompts[pn++] = {ui::kTabs, "Tabs"};
    if (pn < 6) prompts[pn++] = {ui::kBack, A.busy ? "Cancel" : "Close"};
    ui::prompt_bar(c, prompts, pn);
}
