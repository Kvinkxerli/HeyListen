// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// A log line for something counted thousands of times: the first few as they come, then one every so many milliseconds (with the
// count so far, which the caller prints). The line of a texture read with no capture of its own submission was logged every 1024th
// page, and a run of an hour on an NVIDIA card made 11 million of them: 570 to 690 lines in a log of 6 minutes of play, a
// tenth of its 2 MB. Standard library only: tests/log_every_test.cpp.
#pragma once
#include <atomic>
#include <cstdint>

class LogEvery {
public:
    constexpr LogEvery(int first, int64_t every_ms) : first_(first), every_ms_(every_ms) {}
    /// Whether this occurrence is to be logged: one of the first `first`, or the first after every_ms since the last that was
    /// (any thread: one caller gets each period)
    bool due(int64_t now_ms) {
        if (told_.fetch_add(1, std::memory_order_relaxed) < first_) {
            next_ms_.store(now_ms + every_ms_, std::memory_order_relaxed);
            return true;
        }
        int64_t next = next_ms_.load(std::memory_order_relaxed);
        while (now_ms >= next) {
            if (next_ms_.compare_exchange_weak(next, now_ms + every_ms_, std::memory_order_relaxed)) return true;
        }
        return false;
    }
private:
    const int first_;
    const int64_t every_ms_;
    std::atomic<int> told_{0};
    std::atomic<int64_t> next_ms_{0};
};
