// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the game's skinning matrix kernel (0x81cdff40; docs/native-engine/physics-loops.md section 39).
// For each of `count` entries it multiplies a 4x4 matrix of floats (rows of four) by the palette matrix its 16-bit index
// names, then by one post matrix, and stores the product. The product of two matrices is the guest's affine one: the
// left matrix's fourth column is not read (it is taken as 0, 0, 0, 1: the right matrix's fourth row is added to the
// fourth row's sum, not multiplied), every lane of a row is computed. The order of the additions is the guest's.
#ifndef HL_MATH_SKIN_H
#define HL_MATH_SKIN_H

#include <cstdint>

namespace hl::math {

struct SkinArgs {
    int32_t count;           // matrices (1 or more)
    const uint16_t* index;   // one palette index per matrix
    const float* in;         // 16 floats a matrix, 64 bytes apart
    const float* palette;    // 16 floats a matrix
    const float* post;       // the post matrix, 16 floats
    float* out;              // 16 floats a matrix; may be `in` itself (the same matrices), not overlap anything else
    bool fz;                 // FPCR.FZ
};

// 0: done, every product written; 1: the buffers overlap in a way the guest's order would show (nothing written);
// 2: a value the translation's own fast path does not take (non-finite, a subnormal under FZ, a product that is not a normal
// number above the smallest normal or an exact zero of a zero operand, a sum that is not finite and, under FZ, normal or
// zero): nothing written, the translation runs (it flushes such results to zero and raises UFC; not done here: see 39.4).
int skin_apply(const SkinArgs& a);

}   // namespace hl::math

#endif
