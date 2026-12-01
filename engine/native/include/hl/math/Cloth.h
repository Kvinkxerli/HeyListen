// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: Havok Cloth's constraint loops (docs/native-engine/physics-loops.md section 14), operation for
// operation under the rules of hl/math/Exact.h, Arm's reciprocal square-root estimate and step included.
#ifndef HL_MATH_CLOTH_H
#define HL_MATH_CLOTH_H

#include <cstdint>

#include "hl/math/Ops.h"

namespace hl::math {

// 0x81c7f880: one pass of the bend constraints over a cloth's particles, in order (each constraint moves four particles
// and the next one reads them moved). particles: float4 per particle, changed in place; data: 16 bytes per particle,
// the float at +4 its weight; constraints: 32 bytes each (six floats r0..r5, then the four particles' 16-bit indices
// a, b, c, d); threshold: two floats; k: the stiffness; c, g50: the physics globals' pairs at +0x60 and +0x50.
// On a value outside the Guard's rules every particle written is put back and the pass is made again with the exact
// operations of slow (hl/math/Ops.h); without them false is returned (the caller then runs the translation).
struct BendArgs {
    int32_t count;
    float* particles;
    const uint8_t* data;
    const uint8_t* constraints;
    float threshold[2];
    float k;
    float c[2], g50[2];
    const ExactHost* slow = nullptr;
};
bool bend_apply(const BendArgs& a);

// 0x81c86720's loop: one pass of the standard link constraints (12 bytes each: the two particles' 16-bit indices a, b,
// the rest length at +4, the constraint's weight at +8), in order; data and particles as above, k the stiffness.
// Declines as bend_apply (every particle put back).
struct LinkArgs {
    int32_t count;
    float* particles;
    const uint8_t* data;
    const uint8_t* constraints;
    float k;
    const ExactHost* slow = nullptr;
};
bool link_apply(const LinkArgs& a);

}   // namespace hl::math

#endif
