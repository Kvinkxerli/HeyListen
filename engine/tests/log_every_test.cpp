// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// gpu/vk/log_every.h: the first few lines, then one a period
#include "../gpu/vk/log_every.h"

#include <cstdio>
#include <thread>
#include <vector>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #c); failures++; } } while (0)

int main() {
    {   // the first 4 as they come, then none until the period is over
        LogEvery e(4, 60000);
        int logged = 0;
        for (int i = 0; i < 4; i++) logged += e.due(1000);
        CHECK(logged == 4);
        CHECK(!e.due(1000));
        CHECK(!e.due(60999));
        CHECK(e.due(61000));      // (one period after the fourth)
        CHECK(!e.due(61001));
        CHECK(!e.due(120999));
        CHECK(e.due(121000));
    }
    {   // 11 million occurrences in an hour of play at 3000 a second: the first 4 and about one a minute
        LogEvery e(4, 60000);
        long long logged = 0, n = 0;
        for (int64_t ms = 0; ms < 3600 * 1000; ms++)
            for (int k = 0; k < 3; k++, n++) logged += e.due(ms);
        CHECK(n == 10800000);
        CHECK(logged >= 58 && logged <= 64);
    }
    {   // threads: one caller gets each period
        LogEvery e(0, 1000);
        std::atomic<int> logged{0};
        std::vector<std::thread> t;
        for (int i = 0; i < 8; i++) t.emplace_back([&] {
            for (int k = 0; k < 100000; k++) logged += e.due(5000 + k / 10000);   // (ten periods: 5000..5009 ms, every 1000)
        });
        for (auto& x : t) x.join();
        CHECK(logged.load() >= 1 && logged.load() <= 2);
    }
    if (failures) return 1;
    std::puts("log_every: all checks passed");
    return 0;
}
