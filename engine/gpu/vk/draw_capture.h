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
#include <mutex>
#include <string>
#include <vector>

namespace mkwvk::drawcap {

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

/// The two lists of the frame being made, from any thread
class Store {
public:
    void add_flat(const Rec& r) { add(flat_, r); }
    void add_exec(const Rec& r) { add(exec_, r); }
    /// At the present: compares and starts the next frame's lists
    Result end_frame() {
        std::vector<Rec> f, e;
        {
            std::lock_guard lk(mu_);
            f.swap(flat_), e.swap(exec_);
            dropped_ = 0;
        }
        return compare(std::move(f), std::move(e));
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
    uint64_t dropped_ = 0;
};

}  // namespace mkwvk::drawcap
