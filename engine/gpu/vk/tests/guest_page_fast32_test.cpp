// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
// Game-free test for eden/shader_recompiler/backend/spirv/guest_page_fast32.h (RX_VK_GP_FAST32): the 32-bit page lookup must give the same
// entry and byte-in-page as the 64-bit form (offset from each window's base, compared with its size, shifted by 12, the second window's
// entries after the first's) for every address, in and out of both windows. A hand-made page table of two windows, no game data.
//   clang++ -std=c++20 -O1 -Wall -Wextra gpu/vk/tests/guest_page_fast32_test.cpp -o guest_page_fast32_test.exe && guest_page_fast32_test.exe
#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include "../eden/shader_recompiler/backend/spirv/guest_page_fast32.h"

namespace {
using namespace Shader::Backend::SPIRV;
int failures = 0, checked = 0;

struct Ref {
    bool in_window;
    uint64_t index, offset;
};
// the 64-bit form, written from the windows' numbers alone
Ref lookup64(uint64_t addr) {
    const GuestPageWindow& a = kGuestPageWindows[0];
    const GuestPageWindow& b = kGuestPageWindows[1];
    const uint64_t off_a = addr - a.base, off_b = addr - b.base;   // (wraps below the base, which the size compare rejects)
    const bool in_a = off_a < a.bytes, in_b = off_b < b.bytes;
    if (in_a) return {true, off_a >> 12, addr & 0xfff};
    if (in_b) return {true, (off_b >> 12) + (a.bytes >> 12), addr & 0xfff};
    return {false, 0, addr & 0xfff};
}

void check(uint64_t addr) {
    checked++;
    const Ref r = lookup64(addr);
    const Fast32Lookup f = fast32_lookup(static_cast<uint32_t>(addr), static_cast<uint32_t>(addr >> 32));
    // (the entry is a 32-bit number: the whole table is 3 * 2^20 * 4 KB / 4 KB = 3 * 2^20 entries... both forms agree on it modulo 2^32)
    const bool ok = f.in_window == r.in_window && f.offset == r.offset && (!r.in_window || f.index == static_cast<uint32_t>(r.index));
    if (ok) return;
    if (failures++ < 10) std::fprintf(stderr, "address %llx: 64-bit in=%d entry=%llx, 32-bit in=%d entry=%x\n", (unsigned long long)addr,
                                      r.in_window, (unsigned long long)r.index, f.in_window, f.index);
}

uint64_t rng = 0x9e3779b97f4a7c15ull;
uint64_t next() {   // (xorshift64*)
    rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
    return rng * 0x2545f4914f6cdd1dull;
}
} // namespace

int main() {
    // the window edges: first byte, last byte, one before, one after, each page's first and last byte around them
    for (const GuestPageWindow& w : kGuestPageWindows) {
        for (const uint64_t edge : {w.base, w.base + w.bytes}) {
            for (int64_t d = -9000; d <= 9000; d += 1) check(edge + static_cast<uint64_t>(d));
        }
        for (uint64_t p = 0; p < 40; p++) check(w.base + (w.bytes >> 1) + p * 4096 + (p & 1 ? 4095 : 0));
    }
    // addresses with the high word of each window but nothing below it, and the powers of two of the 32-bit halves
    for (int s = 0; s < 64; s++) check(1ull << s), check((1ull << s) - 1), check(~(1ull << s));
    check(0), check(~0ull);
    // random inside each window, and random anywhere
    for (int i = 0; i < 2000000; i++) {
        const GuestPageWindow& w = kGuestPageWindows[i & 1];
        check(w.base + next() % w.bytes);
        check(next());
        check(w.base + next() % (w.bytes * 2) - w.bytes / 2);
    }
    // the windows' numbers the shader is built from
    if (kGuestPageWindows32[0].mask != 0xfffffffeu || kGuestPageWindows32[0].base_hi != 0x10u) {
        std::fprintf(stderr, "window 0 constants: mask %x base_hi %x\n", kGuestPageWindows32[0].mask, kGuestPageWindows32[0].base_hi);
        failures++;
    }
    if (kGuestPageWindows32[1].mask != 0xffffffffu || kGuestPageWindows32[1].base_hi != 0x7fu) {
        std::fprintf(stderr, "window 1 constants: mask %x base_hi %x\n", kGuestPageWindows32[1].mask, kGuestPageWindows32[1].base_hi);
        failures++;
    }
    std::printf("guest_page_fast32_test: %d addresses, %d failed\n", checked, failures);
    return failures ? 1 : 0;
}
