// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the game's frame builder at 0x814f9460 (rank 18 of the hot list, a leaf over an array of 0x50-byte
// records into an array of 0x60-byte ones). For each record whose float at +0x44 has a magnitude of 1e-5 or more it copies
// some words (the +0x40 word's bits 23 to 27 into the output's first word, then flipped, the two doublewords at +0 and +8,
// the vector at +0x10) and builds three 4-float rows at output +0x20, +0x30 and +0x40:
// - quat (the flags byte has bit 1 or 2): the rotation matrix of the quaternion at +0x20 (x, y, z, w);
// - otherwise: an orthonormal frame from the vector at +0x30 (a) and the vector at +0x20 (b): u = a / |a|, w = (b x a) / |b x a|,
//   rows (t0, u0, w0, 0), (t1, u1, w1, 0), (t2, u2, w2, 0) for t = u x w, and the vector copy's fourth lane at +0x5c zeroed.
// A record whose sum of squares is zero stops where the guest does (partial writes kept: kind 1).
#ifndef HL_MATH_BASIS_H
#define HL_MATH_BASIS_H

#include <cstdint>

namespace hl::math {

struct BasisArgs {
    const uint8_t* in;   // count records of 0x50 bytes
    uint8_t* out;        // count records of 0x60 bytes
    uint32_t count;      // 1 or more
    bool quat;
};

// 0: done (every store made), 1: the buffers overlap (nothing written), 2: a value outside the exact rules (nothing written)
int basis_apply(const BasisArgs& a);

}   // namespace hl::math

#endif
