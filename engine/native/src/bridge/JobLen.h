// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: how long each job object took the last times it ran (CHAIN1, HL_JOB_LPT).
//
// A frame's jobs are the same objects every frame, and their lengths are stable (the player's actor job 1.4 ms next to
// 250 us ones; four cloth worlds of 1 to 2 ms next to jobs of 10 us). When a finished job makes several dependents ready at
// once, the order they are pushed in is the order they are taken in: running the longest first (the classic list-scheduling
// rule) lets them end together instead of leaving the longest alone at the end. Nothing is read from the game here: a
// table keyed by the job's object address, filled by the native dispatch loop's own clock.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace hl::bridge {

class JobLen {
public:
    /// HL_JOB_LPT: bit 0 the dependents a finished job readies are pushed longest first, bit 1 a job pushed whose runs have
    /// been long (HL_JOB_LPT_US, default 250 us) goes into its level's A ring, taken before the jobs waiting in the B ring.
    static unsigned mode() {
        static const unsigned v = [] {
            const char* e = std::getenv("HL_JOB_LPT");
            return e ? (unsigned)std::atoi(e) & 3u : 0u;
        }();
        return v;
    }
    static bool on() { return mode() != 0; }
    static bool sort_dependents() { return (mode() & 1u) != 0; }
    static bool promote() { return (mode() & 2u) != 0; }
    /// The length (ns) from which a pushed job is promoted.
    static uint32_t promote_ns() {
        static const uint32_t v = [] {
            const char* e = std::getenv("HL_JOB_LPT_US");
            const int us = e ? std::atoi(e) : 250;
            return (uint32_t)(us > 0 ? us : 250) * 1000u;
        }();
        return v;
    }
    /// HL_JOB_HOT (us, default 0 = off): an executor with nothing to take looks at the rings this long before it sleeps.
    static uint32_t hot_ns() {
        static const uint32_t v = [] {
            const char* e = std::getenv("HL_JOB_HOT");
            const int us = e ? std::atoi(e) : 0;
            return (uint32_t)(us > 0 ? (us > 1000 ? 1000 : us) : 0) * 1000u;
        }();
        return v;
    }
    static uint64_t now_ns() {
        return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    /// Notes that `object`'s job ran for `ns` (a running average over the last runs).
    static void note(uint64_t object, uint64_t ns) {
        std::atomic<uint64_t>& c = cell(object);
        const uint64_t old = c.load(std::memory_order_relaxed);
        uint64_t len = ns > 0x7fffffffu ? 0x7fffffffu : ns;
        if ((old >> 32) == tag(object)) len = ((old & 0xffffffffu) + len) / 2;
        c.store((uint64_t)tag(object) << 32 | len, std::memory_order_relaxed);
    }
    /// The running average of `object`'s last runs in ns; 0 when it is not known.
    static uint32_t predict(uint64_t object) {
        const uint64_t v = cell(object).load(std::memory_order_relaxed);
        return (v >> 32) == tag(object) ? (uint32_t)v : 0;
    }

private:
    static constexpr unsigned kCells = 8192;
    static uint32_t tag(uint64_t o) { return (uint32_t)((o >> 3) * 0x9e3779b1u) | 1u; }
    static std::atomic<uint64_t>& cell(uint64_t o) {
        static std::atomic<uint64_t> cells[kCells];
        return cells[((o >> 3) * 0x9e3779b97f4a7c15ull) >> (64 - 13)];
    }
};

}   // namespace hl::bridge
