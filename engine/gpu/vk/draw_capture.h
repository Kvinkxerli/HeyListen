// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// (HeyListen, refactor WP3 step 1, RX_VK_DRAW_CAPTURE=1) The capture-and-compare scaffold of the flat draw array. Two lists of
// draw records are made for each frame: the FLAT list, one record per draw filled by the replay's dry pass (or its serial walk)
// as it passes the draw in stream order, which is the shape the flat array will carry; and the EXECUTED list, one record per
// draw at the point where the existing path hands it to draw() (the helper recorders' segments, or the serial walk), rebuilt
// from the arguments draw() gets, by another decode. At the present both are put in sequence order, cut into passes (a pass
// is a run of draws on one render-target set) and compared: draw count, pass count, the count and the sequence hash of every
// pass, and draw by draw (missing, extra, different). Pure, no Vulkan: tests/test_draw_capture.cpp.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mkwvk::drawcap {

constexpr int kStateParts = 6;
/// One draw: what the flat array's record will carry at least (the program and the targets by identity for now)
struct Rec {
    uint64_t serial = 0;   // the replay's stream number of the draw (its own counter: shared by both lists)
    uint64_t key = 0;      // (step 2) the program key the draw resolves to (0: not resolved)
    uint64_t prog = 0;     // identity of the bound program object (a hash of its stages' code and control addresses and serial)
    uint64_t pass = 0;     // identity of the render-target set (a hash of the color and depth targets)
    uint64_t ibuf = 0, indirect = 0, count_addr = 0;
    int32_t op = 0, prim = 0, itype = 0, count = 0, first = 0, base_vertex = 0, base_instance = 0, instances = 0;
    int32_t max = 0, stride = 0, groups[3] = {0, 0, 0}, first_task = 0;
    uint8_t indexed = 0, mesh = 0;
    uint64_t st = 0, uni = 0;
    uint64_t stc[kStateParts] = {};   // (st by parts: textures and samplers, vertex inputs, fixed-function and targets state, storage buffers, texture registrations, uniform sizes)   // (step 4, not in the hash: the draw's Vulkan-visible state without its uniform data, and the uniform data)
    uint8_t enabled = 1;   // (render enabled and no raster discard: the draws that reach draw(); a disabled one is counted only)
};

inline uint64_t mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * 1099511628211ull;
    return h ^ (h >> 31);
}
/// Everything but the serial and the enabled flag (the serial is the join key, and a disabled draw is not in the sequence)
inline uint64_t rec_hash(const Rec& r) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t v : {r.key, r.prog, r.pass, r.ibuf, r.indirect, r.count_addr, (uint64_t)(uint32_t)r.op, (uint64_t)(uint32_t)r.prim,
                       (uint64_t)(uint32_t)r.itype, (uint64_t)(uint32_t)r.count, (uint64_t)(uint32_t)r.first,
                       (uint64_t)(uint32_t)r.base_vertex, (uint64_t)(uint32_t)r.base_instance, (uint64_t)(uint32_t)r.instances,
                       (uint64_t)(uint32_t)r.max, (uint64_t)(uint32_t)r.stride, (uint64_t)(uint32_t)r.groups[0],
                       (uint64_t)(uint32_t)r.groups[1], (uint64_t)(uint32_t)r.groups[2], (uint64_t)(uint32_t)r.first_task,
                       (uint64_t)r.indexed | (uint64_t)r.mesh << 8})
        h = mix(h, v);
    return h;
}
inline std::string describe(const Rec& r) {
    char b[320];
    snprintf(b, sizeof b,
             "#%llu key %016llx op %d prim %d count %d first %d bv %d bi %d inst %d idx %d ibuf %#llx ind %#llx/%#llx mesh %d prog %016llx pass %016llx",
             (unsigned long long)r.serial, (unsigned long long)r.key, r.op, r.prim, r.count, r.first, r.base_vertex, r.base_instance, r.instances, (int)r.indexed,
             (unsigned long long)r.ibuf, (unsigned long long)r.indirect, (unsigned long long)r.count_addr, (int)r.mesh,
             (unsigned long long)r.prog, (unsigned long long)r.pass);
    return b;
}

struct PassSum {
    uint64_t key = 0, seq = 0;
    uint32_t draws = 0;
    bool operator==(const PassSum& o) const { return key == o.key && seq == o.seq && draws == o.draws; }
};

/// The enabled draws of one list in serial order, cut into passes; the sequence hash folds the records' hashes in that order
inline std::vector<PassSum> passes_of(const std::vector<Rec>& v, uint64_t* whole, uint64_t* draws) {
    std::vector<PassSum> out;
    uint64_t all = 1469598103934665603ull, n = 0;
    for (const Rec& r : v) {
        if (!r.enabled) continue;
        if (out.empty() || out.back().key != r.pass) out.push_back({r.pass, 1469598103934665603ull, 0});
        out.back().seq = mix(out.back().seq, rec_hash(r));
        out.back().draws++;
        all = mix(all, rec_hash(r));
        n++;
    }
    if (whole) *whole = all;
    if (draws) *draws = n;
    return out;
}

struct Result {
    uint64_t flat_draws = 0, exec_draws = 0, flat_passes = 0, exec_passes = 0;
    uint64_t flat_hash = 0, exec_hash = 0;   // the frame's sequence hash, each list
    uint64_t missing = 0;     // in the flat list, never executed
    uint64_t extra = 0;       // executed, not in the flat list
    uint64_t different = 0;   // the same serial, another record
    uint64_t pass_diff = 0;   // passes that differ in key, count or sequence hash (and the difference in the number of passes)
    uint64_t disabled = 0;    // flat records left out of the comparison (render disabled)
    uint64_t exec_disabled = 0;   // executed records that came with the flag clear (should be 0)
    std::string first;        // the first mismatch, described
    bool equal() const {
        return !missing && !extra && !different && !pass_diff && !exec_disabled && flat_draws == exec_draws &&
               flat_passes == exec_passes && flat_hash == exec_hash;
    }
};

/// Compares the two lists of a frame (both are taken by value: sorted here)
inline Result compare(std::vector<Rec> flat, std::vector<Rec> exec) {
    Result r;
    auto by_serial = [](const Rec& a, const Rec& b) { return a.serial < b.serial; };
    std::stable_sort(flat.begin(), flat.end(), by_serial);
    std::stable_sort(exec.begin(), exec.end(), by_serial);
    for (const Rec& x : flat) r.disabled += !x.enabled;
    for (const Rec& x : exec) r.exec_disabled += !x.enabled;
    // draw by draw over the enabled records
    std::vector<const Rec*> f, e;
    for (const Rec& x : flat) if (x.enabled) f.push_back(&x);
    for (const Rec& x : exec) if (x.enabled) e.push_back(&x);
    auto note = [&](const char* what, const Rec& x, const Rec* y) {
        if (!r.first.empty()) return;
        r.first = std::string(what) + ": " + describe(x);
        if (y) r.first += " | executed: " + describe(*y);
    };
    size_t i = 0, j = 0;
    while (i < f.size() || j < e.size()) {
        if (j == e.size() || (i < f.size() && f[i]->serial < e[j]->serial)) {
            r.missing++, note("missing", *f[i], nullptr), i++;
        } else if (i == f.size() || e[j]->serial < f[i]->serial) {
            r.extra++, note("extra", *e[j], nullptr), j++;
        } else {
            if (rec_hash(*f[i]) != rec_hash(*e[j])) r.different++, note("different", *f[i], e[j]);
            i++, j++;
        }
    }
    const std::vector<PassSum> pf = passes_of(flat, &r.flat_hash, &r.flat_draws), pe = passes_of(exec, &r.exec_hash, &r.exec_draws);
    r.flat_passes = pf.size(), r.exec_passes = pe.size();
    for (size_t k = 0; k < std::max(pf.size(), pe.size()); k++)
        if (k >= pf.size() || k >= pe.size() || !(pf[k] == pe[k])) r.pass_diff++;
    return r;
}


// ---- (step 4, RX_VK_DRAW_CAPTURE_LISTS=1) the lists a game thread calls into a recording (CallCommands copies them into the caller, so the
// stream has no boundaries: the host leaves an uncounted marker before each copy). For each outermost list called in a frame: its draws
// (a range of stream numbers), and whether what they would do is what they did when the same list was last executed ----
struct ListExec {
    uint64_t id = 0;       // a hash of the list's records (not the key of the comparison: that is what the list draws)
    uint64_t s0 = 0, s1 = 0;   // the stream numbers of its draws and dispatches: [s0, s1)
};
struct ListStats {
    uint64_t frames = 0, draws = 0, in_lists = 0, lists = 0;
    uint64_t first_l = 0, same_l = 0, uni_l = 0, state_l = 0;   // lists by what they were against their last execution
    uint64_t first_d = 0, same_d = 0, uni_d = 0, state_d = 0;   // the draws in them
    uint64_t part_l[kStateParts] = {}, part_d[kStateParts] = {};   // of the lists whose state changed: those where each part of it changed (a list can count in several)
};
class ListMemory {
public:
    /// exec: the frame's executed records (any order); the lists of the frame
    void analyse(const std::vector<ListExec>& lists, std::vector<Rec> exec, ListStats& st) {
        std::stable_sort(exec.begin(), exec.end(), [](const Rec& a, const Rec& b) { return a.serial < b.serial; });
        st.frames++;
        for (const Rec& r : exec) st.draws += r.enabled;
        for (const ListExec& l : lists) {
            uint64_t n = 0, sd = 1469598103934665603ull, sl = 1469598103934665603ull, ul = 1469598103934665603ull, sc[kStateParts];
            for (uint64_t& x : sc) x = 1469598103934665603ull;
            auto it = std::lower_bound(exec.begin(), exec.end(), l.s0, [](const Rec& r, uint64_t v) { return r.serial < v; });
            for (; it != exec.end() && it->serial < l.s1; ++it) {
                if (!it->enabled) continue;
                n++, sd = mix(sd, rec_hash(*it)), sl = mix(sl, it->st), ul = mix(ul, it->uni);
                for (int k = 0; k < kStateParts; k++) sc[k] = mix(sc[k], it->stc[k]);
            }
            if (!n) continue;
            st.lists++, st.in_lists += n;
            // the list is known by what it draws (the draws' arguments, programs and targets in order), not by the bytes of its records,
            // which carry per-frame addresses: the same draws again are what a recorded segment could be reused for
            const uint64_t id = mix(sd, n);
            auto m = last_.find(id);
            if (m == last_.end()) st.first_l++, st.first_d += n;
            else if (m->second.first != sl) {
                st.state_l++, st.state_d += n;
                for (int k = 0; k < kStateParts; k++)
                    if (m->second.parts[k] != sc[k]) st.part_l[k]++, st.part_d[k] += n;
            }
            else if (m->second.second != ul) st.uni_l++, st.uni_d += n;
            else st.same_l++, st.same_d += n;
            Last& L = last_[id];
            L.first = sl, L.second = ul;
            for (int k = 0; k < kStateParts; k++) L.parts[k] = sc[k];
        }
        if (last_.size() > (1u << 20)) last_.clear();   // (a handle's copy is freed some frames after its last call)
    }

private:
    struct Last {
        uint64_t first = 0, second = 0, parts[kStateParts] = {};
    };
    std::unordered_map<uint64_t, Last> last_;
};
inline uint64_t hash_bytes(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const unsigned char* b = (const unsigned char*)p;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, b + i, 8);
        h = mix(h, v);
    }
    for (; i < n; i++) h = mix(h, b[i]);
    return h;
}

/// The two lists of the frame being made, from any thread
class Store {
public:
    void add_flat(const Rec& r) { add(flat_, r); }
    void add_exec(const Rec& r) { add(exec_, r); }
    struct Frame {
        std::vector<Rec> flat, exec;
        std::vector<ListExec> lists;
    };
    /// At the present: the frame's lists taken, the next frame's started
    Frame take() {
        Frame f;
        std::lock_guard lk(mu_);
        f.flat.swap(flat_), f.exec.swap(exec_), f.lists.swap(lists_);
        dropped_ = 0;
        return f;
    }
    /// At the present: compares and starts the next frame's lists
    Result end_frame() {
        Frame f = take();
        return compare(std::move(f.flat), std::move(f.exec));
    }
    void add_list(const ListExec& l) {
        std::lock_guard lk(mu_);
        if (lists_.size() < kMax) lists_.push_back(l);
    }
    uint64_t pending() {
        std::lock_guard lk(mu_);
        return flat_.size() + exec_.size();
    }

private:
    void add(std::vector<Rec>& v, const Rec& r) {
        std::lock_guard lk(mu_);
        if (v.size() < kMax) v.push_back(r);
        else dropped_++;
    }
    static constexpr size_t kMax = 1u << 19;   // (a frame's draws: a few thousand; a stuck present cannot grow it past this)
    std::mutex mu_;
    std::vector<Rec> flat_, exec_;
    std::vector<ListExec> lists_;
    uint64_t dropped_ = 0;
};

}  // namespace mkwvk::drawcap
