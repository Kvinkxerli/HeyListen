// Copyright (C) 2026 Sacrappy
// Ported from Longshot bfa644f79 (HumanBean; "RX_VK_GP_FAST32", building on greenwafflezz / Davi Bezerra's #2515), GPL-3.0-or-later; the code is
// written again for this tree's two page-table windows.
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
#pragma once
// The guest page table's lookup in 32-bit words (spirv_emit_context.cpp guest_lookup). The table has two windows of guest addresses; an
// address's entry is its 4 KB page, numbered after the windows before it. The 64-bit form subtracts each window's base, compares the offset
// with its size and shifts it: GCN has no 64-bit add or compare and a slow 64-bit shift, and every GPU pays the extra instructions before the
// table load that depends on them. Each window starts on a multiple of its own power-of-two size of at least 4 GB, so an address's high word
// alone says whether it is in one, (hi & mask) == base_hi, and its entry is ((hi + delta) << 20) | (lo >> 12): the same entry and the same
// byte in the page as before for every address (gpu/vk/tests/guest_page_fast32_test.cpp checks it against the 64-bit form).
#include <cstdint>
#include <cstdlib>

namespace Shader::Backend::SPIRV {

struct GuestPageWindow {
    uint64_t base, bytes;
};
// (spirv_emit_context.cpp kGuestPagesBase .. kGuestPagesBytes2)
inline constexpr GuestPageWindow kGuestPageWindows[2] = {{0x1000000000ull, 8ull << 30}, {0x7f00000000ull, 4ull << 30}};

struct GuestPageWindow32 {
    uint32_t mask, base_hi, delta;   // (in: (hi & mask) == base_hi; entry: ((hi + delta) << 20) | (lo >> 12), mod 2^32)
};

constexpr bool fast32_window_ok(const GuestPageWindow& w) {
    return w.bytes >= (1ull << 32) && (w.bytes & (w.bytes - 1)) == 0 && w.base % w.bytes == 0 && (w.base >> 32) < (1ull << 32);
}
constexpr GuestPageWindow32 fast32_window(int i) {
    uint64_t first = 0;   // (the window's first entry: the entries of the windows before it)
    for (int k = 0; k < i; ++k) first += kGuestPageWindows[k].bytes >> 12;
    const GuestPageWindow& w = kGuestPageWindows[i];
    return {static_cast<uint32_t>(~((w.bytes >> 32) - 1)), static_cast<uint32_t>(w.base >> 32),
            static_cast<uint32_t>((first >> 20) - (w.base >> 32))};
}
inline constexpr GuestPageWindow32 kGuestPageWindows32[2] = {fast32_window(0), fast32_window(1)};
static_assert(fast32_window_ok(kGuestPageWindows[0]) && fast32_window_ok(kGuestPageWindows[1]),
              "a window the 32-bit lookup cannot take: not 4 GB-aligned to its own power-of-two size");
static_assert(((kGuestPageWindows[0].bytes >> 12) % (1u << 20)) == 0, "a window's first entry is not a multiple of 2^20");

struct Fast32Lookup {
    bool in_window;
    uint32_t index;    // (the entry; meaningful where in_window)
    uint32_t offset;   // (the byte in the page)
};
// (the emitted sequence: two window tests on hi, the delta chosen by them, one add, shift and or)
constexpr Fast32Lookup fast32_lookup(uint32_t lo, uint32_t hi) {
    const GuestPageWindow32* w = kGuestPageWindows32;
    const bool in_a = (hi & w[0].mask) == w[0].base_hi;
    const bool in_b = (hi & w[1].mask) == w[1].base_hi;
    const uint32_t delta = in_a ? w[0].delta : w[1].delta;
    return {in_a || in_b, ((hi + delta) << 20) | (lo >> 12), lo & 0xfffu};
}

// RX_VK_GP_FAST32: off unless 1. The translation reads it, and so does the program cache's stamp (vk_shader.cpp disk_stamp): the lookup is
// in the shaders' code. Streak check (LSDRAW L5): a build with it on once showed golden streaks on an NPC and the ground in one Market frame;
// DRAW_CHECK cannot see GPU output, so 3 interleaved pairs of 100 s on the Market save (a picture every 300 frames, about 30 a run) were
// checked, on and off (contact sheets of 4 of the 6 runs looked at, a gold-pixel count on all): no streaks in either arm. It is not shown to cause them
inline bool gp_fast32_on() {
    static const bool on = getenv("RX_VK_GP_FAST32") && atoi(getenv("RX_VK_GP_FAST32")) != 0;   // (off by default: GPU time did not move on the RTX 3050, 12.24 -> 12.20 ms Market)
    return on;
}

} // namespace Shader::Backend::SPIRV
