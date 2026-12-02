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

// 0x81c7d2e0's loop: one pass of the bend link constraints (20 bytes each: the particles' 16-bit indices a, b, the
// shortest and longest lengths at +4 and +8, their weights at +12 and +16), in order; data and particles as above, k the
// stiffness, g50 the physics globals' pair at +0x50 (the floor of both excesses). Declines as bend_apply.
struct BendLinkArgs {
    int32_t count;
    float* particles;
    const uint8_t* data;
    const uint8_t* constraints;
    float k;
    float g50[2];
    const ExactHost* slow = nullptr;
};
bool bendlink_apply(const BendLinkArgs& a);

// 0x81c7bd00: one pass of the local range constraints, in order: each keeps a particle within a radius of an anchor
// point carried by a transform. One of two arrays: constraints (16 bytes: the particle's and the anchor's 16-bit indices,
// the radius at +4) or, when their count is 0, the weighted ones (20 bytes: the same, the stiffness's weight at +16).
// anchors: an anchor's 16 bytes at stride * its index; m: the transform's four columns (16 floats); scaled: the radius is
// first multiplied by s (a negative s taken as 0); k: the set's stiffness times the caller's factor (the guest's product,
// done here); bias: the physics globals' float4 at +0x270 added to each particle's offset; g50 their pair at +0x50 (the
// ceiling of the pull). Declines as bend_apply.
struct RangeArgs {
    int32_t count;
    bool weighted;
    float* particles;
    const uint8_t* constraints;
    const uint8_t* anchors;
    uint32_t stride;
    float m[16];
    bool scaled;
    float s;
    float k0, k1;   // the set's stiffness and the caller's factor (k = k0 k1)
    float bias[4];
    float g50[2];
    const ExactHost* slow = nullptr;
};
bool range_apply(const RangeArgs& a);

// 0x81c88940's loop: one pass of the stretch link constraints (12 bytes each: the particles' 16-bit indices a, b, the rest
// length at +4, a weight at +8), in order: only b moves, toward a, and only when the link is longer than its rest length;
// particles as above, k the stiffness. Declines as bend_apply.
struct StretchArgs {
    int32_t count;
    float* particles;
    const uint8_t* constraints;
    float k;
    const ExactHost* slow = nullptr;
};
bool stretch_apply(const StretchArgs& a);

// 0x81ce6500's loop ("Mesh Bone Deform"): for each entry, a frame from a triangle of particles, stored as four columns
// (64 bytes, at out + the entry's low 16 bits): entry (32 bits) = output offset (low half), offset of the triangle's
// three 16-bit particle indices from tri (high half). With the triangle's centroid c = ((p0 + p1) + p2) third and its
// edges a = p0 - c, b = p1 - c, n = a x b, and the entry's 64-byte record R (columns R0 .. R3, R1 unused): U = R0 applied
// to (a, b, n, c), V = R2 applied, X = V x U, Y = X x V; stored Y, X, V normalised (the cloth's inverse length, 0 for a
// length not above the largest subnormal) with fourth lanes 0, then R3 applied with fourth lane one (the globals' +0x60).
// third: the globals' float4 at +0x160. Outputs written in order (an undo log puts them back on a decline).
struct BoneDeformArgs {
    int32_t count;
    const uint32_t* entries;
    const uint8_t* records;
    const float* particles;
    const uint8_t* tri;
    uint8_t* out;
    float third[4];
    float one;
    const ExactHost* slow = nullptr;
};
bool bone_deform(const BoneDeformArgs& a);

// 0x81b38800's loop: the boxes of a cloth's particles. p, q: the particles' positions and previous positions (float4);
// words: a 32-bit word a particle (0: the particle counts for the second and third boxes only with a non-zero weight;
// the sign bit: it counts for the third box too); data: the weights as above; big: the starting bound; r: the radius the
// second and third boxes are grown by. out: the three boxes (minimum, maximum), each four floats: the particles, the
// segments' points q + (p - q) / 2 and q + 3 (p - q) / 2 of the counted particles, the same of the marked ones.
struct ClothBoxArgs {
    int32_t count;
    const float* p;
    const float* q;
    const uint32_t* words;
    const uint8_t* data;
    float big[4];
    float r;
    const ExactHost* slow = nullptr;
};
bool cloth_box(const ClothBoxArgs& a, float out[6][4]);

}   // namespace hl::math

#endif
