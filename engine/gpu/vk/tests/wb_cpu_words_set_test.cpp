// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
// Game-free test for wb_cpu_words_set.h (RX_VK_WB_CPU_WORDS_FAST): the page-keyed bitset against a std::set of the same 8-byte words, on
// hand-made addresses: for_each over random ranges gives the sorted set's words in order, contains and size agree, clear empties it.
//   clang++ -std=c++20 -O1 -Wall -Wextra gpu/vk/tests/wb_cpu_words_set_test.cpp -o wb_cpu_words_set_test.exe && wb_cpu_words_set_test.exe
#include <cstdint>
#include <cstdio>
#include <set>
#include <vector>

#include "../wb_cpu_words_set.h"

namespace {
int failures = 0;
uint64_t rng = 0x243f6a8885a308d3ull;
uint64_t next() {
    rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
    return rng * 0x2545f4914f6cdd1dull;
}
void expect(bool ok, const char* what, long long a = 0) {
    if (ok) return;
    if (failures++ < 10) std::fprintf(stderr, "failed: %s (%lld)\n", what, a);
}
} // namespace

int main() {
    for (int round = 0; round < 6; round++) {
        mkwvk::CpuWordsSet s;
        std::set<uint64_t> ref;
        const uint64_t base = 0x1000000000ull + (next() % 1000) * 0x100000ull;
        const uint64_t span = round % 2 ? (1ull << 20) : (1ull << 28);   // (dense and sparse)
        for (int i = 0; i < 60000; i++) {
            const uint64_t a = base + next() % span;
            s.insert(a);
            ref.insert(a & ~7ull);
            if (i % 5000 == 0) expect(s.size() == ref.size(), "size", (long long)i);
        }
        expect(s.size() == ref.size(), "size at the end");
        for (int i = 0; i < 4000; i++) {
            const uint64_t a = base + next() % span;
            expect(s.contains(a) == (ref.count(a & ~7ull) != 0), "contains", (long long)i);
        }
        for (int i = 0; i < 3000; i++) {
            uint64_t first = (base + next() % (span + 8192) - 4096) & ~7ull, len = next() % (i % 3 ? 5000 : (1ull << 22));
            const uint64_t last = first + len;
            std::vector<uint64_t> got, want;
            s.for_each(first, last, [&](uint64_t w) { got.push_back(w); });
            for (auto it = ref.lower_bound(first); it != ref.end() && *it < last; ++it) want.push_back(*it);
            expect(got == want, "for_each range", (long long)i);
        }
        // a range outside every page, an empty range, then clear
        std::vector<uint64_t> none;
        s.for_each(0x10, 0x4000, [&](uint64_t w) { none.push_back(w); });
        s.for_each(base, base, [&](uint64_t w) { none.push_back(w); });
        expect(none.empty(), "outside and empty ranges");
        s.clear();
        expect(s.empty() && s.size() == 0, "clear");
        expect(!s.contains(base), "contains after clear");
        s.insert(base + 12);
        expect(s.size() == 1 && s.contains(base + 8) && !s.contains(base + 16), "insert after clear");
    }
    std::printf("wb_cpu_words_set_test: %d failed\n", failures);
    return failures ? 1 : 0;
}
