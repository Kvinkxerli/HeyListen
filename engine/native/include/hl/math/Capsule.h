// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: Havok Cloth's capsule contact (docs/native-engine/physics-loops.md section 35), the arithmetic
// of the collide step's solver leaf 0x81b8c000 for a collidable that is a capsule, operation for operation in the guest's
// order under the rules of hl/math/Exact.h (hl/math/Vec.h blocks).
#ifndef HL_MATH_CAPSULE_H
#define HL_MATH_CAPSULE_H

#include <cstdint>

namespace hl::math {

// One call of the leaf for a capsule: the candidates (16-bit particle indices, ascending: each particle at most once) are
// pushed out of the capsule one after another. The capsule is the segment A..B of radius `radius` (inv_l2: one over the
// segment's squared length, from the guest's helper). For a candidate i whose particle p lies at distance less than
// radius + thickness from the segment: p moves along the contact normal to the thickness, and the previous position q
// takes the friction's share of the tangential motion of p relative to the capsule's surface velocity (`vel` plus
// `spin` x (surface point - pivot)), scaled by `factor`; thickness and friction's weight are the candidate's two floats
// (the +8 and +12 of its record in the particle data, read from `first` / `second` for the candidates of full groups of 16
// and from `data` for the rest). P, Q: float4 per particle (position, previous position), changed in place.
// Two paths, as the guest's: the full groups of 16 candidates run four candidates at a time (a clamp from `clamp`, a
// squared distance biased by `bias`, lane by lane), the n mod 16 left run one at a time (clamp to one, no bias).
struct CapsuleArgs {
    int32_t count;
    const uint16_t* list;
    const float* first;
    const float* second;
    const uint8_t* data;   // 16 bytes a particle
    float* P;
    float* Q;
    float A[4], B[4];
    float radius, inv_l2, factor;
    float pivot[4], vel[4], spin[4];
    float clamp[4], bias[4];
    bool fz;
};

// Why a call was declined (0: answered). Nothing is written when it is declined.
enum CapsuleWhy : int {
    kCapsuleOk = 0,
    kCapsuleOrder = 1,    // the index list is not strictly ascending
    kCapsuleValue = 2,    // a value outside the rules of hl/math/Exact.h (a block's mask was not empty)
};
int capsule_apply(const CapsuleArgs& a);

// The capsule's two end points from the collidable's record (its four vectors r20, r30, r40, r50: the record's +0x20,
// +0x30, +0x40, +0x50) under the transform's two columns t20, t30 (the transform's +0x20, +0x30): the guest's twelve vector
// operations; false (nothing written) on a value outside the rules.
bool capsule_ends(const float r20[4], const float r30[4], const float r40[4], const float r50[4], const float t20[4],
                  const float t30[4], bool fz, float a[4], float b[4]);

// The candidate box of collide and solve (0x81b507e0): the same two end points, then per lane the minimum and the maximum of
// them started from `start` and its sign-flipped copy (the guest's constant vector, read from its image by the caller),
// the minimum less and the maximum plus the scalar radius + margin (all four lanes). A NaN lane is carried as Arm does; a
// signalling NaN, an infinity, or a value outside the rules of hl/math/Exact.h returns false, nothing written.
bool capsule_box(const float r20[4], const float r30[4], const float r40[4], const float r50[4], const float t20[4],
                 const float t30[4], const float start[4], float radius, float margin, bool fz, float lo[4], float hi[4]);

// What the guest's helper makes of the two ends (0x81b50724): one over the capsule's squared length, as it computes it
// (the length by the reciprocal square root refined twice, squared, then one divided by it). False (nothing written) on a
// value outside the rules, or a squared length that is not above the largest subnormal (the helper then divides by zero).
bool capsule_frame(const float a[4], const float b[4], bool fz, float* inv_l2);

}   // namespace hl::math

#endif
