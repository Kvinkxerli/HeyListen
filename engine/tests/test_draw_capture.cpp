// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

#include "../gpu/vk/draw_capture.h"

#include <cstdio>
#include <thread>
#include <vector>

#define CHECK(name, condition) do { if (!(condition)) { std::fprintf(stderr, "FAIL %s at line %d\n", name, __LINE__); return 1; } } while (0)

using mkwvk::drawcap::Rec;

static Rec draw(uint64_t serial, uint64_t pass, int count) {
    Rec r;
    r.serial = serial, r.pass = pass, r.prog = 7 + serial % 3, r.op = 26, r.prim = 4, r.count = count, r.instances = 1, r.indexed = 1;
    r.ibuf = 0x1000 + serial * 16;
    return r;
}
static std::vector<Rec> frame() {
    std::vector<Rec> v;
    for (uint64_t i = 0; i < 10; i++) v.push_back(draw(100 + i, 1, 30 + (int)i));   // pass 1: 10 draws
    for (uint64_t i = 10; i < 14; i++) v.push_back(draw(100 + i, 2, 6));            // pass 2: 4 draws
    for (uint64_t i = 14; i < 20; i++) v.push_back(draw(100 + i, 1, 9));            // the first set again: a third pass
    return v;
}

int main() {
    // the same list on both sides, the executed one in another order (segments end in any order)
    {
        std::vector<Rec> f = frame(), e = frame();
        std::vector<Rec> shuffled(e.rbegin(), e.rend());
        const auto r = mkwvk::drawcap::compare(f, shuffled);
        CHECK("equal", r.equal());
        CHECK("counts", r.flat_draws == 20 && r.exec_draws == 20);
        CHECK("passes cut at a change of targets, a set seen again is a new pass", r.flat_passes == 3 && r.exec_passes == 3);
        CHECK("hashes", r.flat_hash == r.exec_hash && r.flat_hash != 0);
        CHECK("nothing left over", !r.missing && !r.extra && !r.different && !r.pass_diff && r.first.empty());
    }
    // a draw the existing path did not execute, one it executed that the flat list lacks, one that differs
    {
        std::vector<Rec> f = frame(), e = frame();
        e.erase(e.begin() + 3);
        auto r = mkwvk::drawcap::compare(f, e);
        CHECK("missing", !r.equal() && r.missing == 1 && !r.extra && !r.different && r.flat_draws == 20 && r.exec_draws == 19);
        CHECK("missing: first named", r.first.find("missing: #103") == 0);
        CHECK("missing: its pass differs", r.pass_diff == 1);
        r = mkwvk::drawcap::compare(e, f);
        CHECK("extra", !r.equal() && r.extra == 1 && !r.missing);
        e = frame();
        e[5].count++;
        r = mkwvk::drawcap::compare(f, e);
        CHECK("different", !r.equal() && r.different == 1 && r.pass_diff == 1 && r.flat_hash != r.exec_hash);
        e = frame();
        e[12].pass = 9;   // a draw on other targets: the pass cut and the draw's hash both change
        r = mkwvk::drawcap::compare(f, e);
        CHECK("pass moved", !r.equal() && r.different == 1 && r.pass_diff >= 1);
        e = frame();
        std::swap(e[4].serial, e[5].serial);   // the same two draws, their places swapped: the sequence differs
        r = mkwvk::drawcap::compare(f, e);
        CHECK("order", !r.equal() && r.flat_hash != r.exec_hash);
        e = frame();
        e.push_back(e.back());   // a draw seen twice
        r = mkwvk::drawcap::compare(f, e);
        CHECK("duplicate", !r.equal() && r.extra == 1);
    }
    // (step 2) the program key is part of the record: a draw whose key the flat side resolved otherwise is a difference
    {
        std::vector<Rec> f = frame(), e = frame();
        for (Rec& r : f) r.key = 0x1000 + r.serial % 5;
        for (Rec& r : e) r.key = 0x1000 + r.serial % 5;
        CHECK("same keys", mkwvk::drawcap::compare(f, e).equal());
        e[7].key ^= 1;
        const auto r = mkwvk::drawcap::compare(f, e);
        CHECK("another key", !r.equal() && r.different == 1 && r.first.find("key") != std::string::npos);
    }
    // disabled draws are counted, not compared
    {
        std::vector<Rec> f = frame(), e = frame();
        f[2].enabled = 0, e.erase(e.begin() + 2);
        const auto r = mkwvk::drawcap::compare(f, e);
        CHECK("disabled left out", r.equal() && r.disabled == 1 && r.flat_draws == 19);
        e = frame();
        e[2].enabled = 0;
        CHECK("an executed draw cannot be disabled", !mkwvk::drawcap::compare(frame(), e).equal());
    }
    // the store: both lists filled from threads, the frame compared and the lists emptied
    {
        mkwvk::drawcap::Store st;
        const std::vector<Rec> v = frame();
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; t++)
            ts.emplace_back([&, t] {
                for (size_t i = t; i < v.size(); i += 4) st.add_exec(v[i]);
            });
        for (const Rec& r : v) st.add_flat(r);
        for (auto& th : ts) th.join();
        CHECK("pending", st.pending() == 40);
        const auto r = st.end_frame();
        CHECK("store equal", r.equal() && r.flat_draws == 20);
        CHECK("emptied", st.pending() == 0 && st.end_frame().flat_draws == 0);
    }
    // (step 4) lists against their last execution
    {
        using mkwvk::drawcap::ListExec;
        mkwvk::drawcap::ListMemory mem;
        mkwvk::drawcap::ListStats st;
        auto exec = [](uint64_t uni_salt, uint64_t st_salt) {
            std::vector<Rec> v = frame();
            for (Rec& r : v) r.st = st_salt, r.uni = uni_salt + r.serial;
            return v;
        };
        const std::vector<ListExec> ls = {{11, 100, 110}, {12, 110, 120}};   // two lists of 10 draws
        mem.analyse(ls, exec(1, 1), st);
        CHECK("first", st.first_l == 2 && st.first_d == 20 && st.in_lists == 20 && st.draws == 20);
        mem.analyse(ls, exec(1, 1), st);
        CHECK("unchanged", st.same_l == 2 && st.same_d == 20);
        mem.analyse(ls, exec(2, 1), st);
        CHECK("uniform data only", st.uni_l == 2 && st.uni_d == 20 && st.state_l == 0);
        mem.analyse(ls, exec(2, 5), st);
        CHECK("state", st.state_l == 2 && st.state_d == 20);
        std::vector<Rec> e = exec(2, 5);
        e[3].count++;   // a draw of the first list changes its arguments
        mem.analyse(ls, e, st);
        CHECK("one list drew something else (a new list), one did not", st.first_l == 3 && st.state_l == 2 && st.same_l == 3 && st.frames == 5);
        mkwvk::drawcap::Store s2;
        s2.add_list({1, 2, 3});
        CHECK("store lists", s2.take().lists.size() == 1 && s2.take().lists.empty());
    }
    std::puts("draw_capture: ok");
    return 0;
}
