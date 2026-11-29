// Copyright (C) 2026 Sacrappy
// (RADEON2) RX_VK_CHECKPOINTS_MASK=<letters> and RX_VK_CHECKPOINTS_STAGE=top|bottom|both: which kinds of marker are written, and where in the
// pipe. Pure functions, no Vulkan: tests/test_checkpoint_mask.py. The markers' serialisation may be what hides the device loss on Radeon
// cards, so the diagnostic build can write only some of them, to find the one kind (and stage) that is enough.
//
// Letters: d draw (not a mesh draw), c dispatch (compute, indirect ones too), m mesh and task draws (and the indirect-mesh conversion's
// own markers and the grid-patch copy), u uploads and other transfer work marked since RADEON1 (mirror syncs, write-backs and their diff
// pass, texture uploads, GPU unswizzles), [ ] command buffer begin and end, R r pass begin and end, B barriers, k copies (and buffer fill and
// update), l clears, x blits (and resolves). Default: all. A marker of a kind not written takes no number in the ring: the report works
// with the ones written.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>

namespace mkwvk::cpmask {

enum : uint32_t {
    kDraw = 1u << 0, kCompute = 1u << 1, kMesh = 1u << 2, kUpload = 1u << 3, kCbBegin = 1u << 4, kCbEnd = 1u << 5, kPassBegin = 1u << 6,
    kPassEnd = 1u << 7, kBarrier = 1u << 8, kCopy = 1u << 9, kClear = 1u << 10, kBlit = 1u << 11,
    kAll = (1u << 12) - 1,
};
constexpr char kLetters[] = "dcmu[]RrBklx";   // (the bit i of the mask is kLetters[i])

/// The mask of a letter, 0 for a letter that names no kind
inline uint32_t bit_of(char c) {
    for (uint32_t i = 0; i < sizeof kLetters - 1; i++)
        if (kLetters[i] == c) return 1u << i;
    return 0;
}

/// The text of RX_VK_CHECKPOINTS_MASK: null or empty is all. Spaces and commas between the letters are skipped. A letter that names no
/// kind makes it invalid (false, *out = kAll, so a misspelt line writes every marker instead of none). A letter twice is the same as once.
inline bool parse_mask(const char* s, uint32_t* out) {
    *out = kAll;
    if (!s) return true;
    uint32_t m = 0;
    for (const char* p = s; *p; p++) {
        if (*p == ' ' || *p == ',') continue;
        const uint32_t b = bit_of(*p);
        if (!b) return false;
        m |= b;
    }
    if (m) *out = m;
    return true;
}

/// The kind class a marker's kind character belongs to. mesh: the draw is a mesh draw (told by the program, before the call's own shape is
/// known). A kind of no class here is always written.
inline uint32_t class_of(char kind, bool mesh) {
    switch (kind) {
    case 'd': return mesh ? kMesh : kDraw;
    case 'c': case 'i': return kCompute;
    case 'y': case 's': case 'p': return kMesh;
    case 'm': case 'b': case 'w': case 'h': case 'u': case 'g': return kUpload;
    case '[': return kCbBegin;
    case ']': return kCbEnd;
    case 'R': return kPassBegin;
    case 'r': return kPassEnd;
    case 'B': return kBarrier;
    case 'k': case 'e': case 'a': case 'o': case 'f': case 'q': return kCopy;
    case 'l': case 'n': case 'A': return kClear;
    case 'x': case 'v': return kBlit;
    default: return kAll;
    }
}

enum Stage : int { kTop = 1, kBottom = 2, kBoth = 3 };

/// RX_VK_CHECKPOINTS_STAGE: top, bottom or both (the default; null or empty too). Anything else is invalid (false, *out = kBoth).
inline bool parse_stage(const char* s, int* out) {
    *out = kBoth;
    if (!s || !*s || !strcmp(s, "both")) return true;
    if (!strcmp(s, "top")) { *out = kTop; return true; }
    if (!strcmp(s, "bottom")) { *out = kBottom; return true; }
    return false;
}

/// The letters of a mask in the fixed order ("dcmu[]RrBklx"), for the start-up line
inline std::string letters_of(uint32_t mask) {
    std::string t;
    for (uint32_t i = 0; i < sizeof kLetters - 1; i++)
        if (mask >> i & 1) t += kLetters[i];
    return t;
}

}  // namespace mkwvk::cpmask
