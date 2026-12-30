// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: Havok Cloth's collide step in its second mode (docs/native-engine/physics-loops.md section 36):
// the two push loops that run, for the candidate particles of one collidable, between the mode's set-up and the frees,
// operation for operation in the guest's order under the rules of hl/math/Exact.h (hl/math/Vec.h blocks).
#ifndef HL_MATH_COLLIDE1_H
#define HL_MATH_COLLIDE1_H

#include <cstdint>

namespace hl::math {

// The tables of the cloth's collision data (all read only; the indices are the guest's 16-bit ones). For a candidate
// particle i of the list:
//   edge family:    t310[i] -> a record of t2b0 (six bytes: first, count at +4) -> entries of t2a0 (six bytes: two particle
//                   indices, then an index into t270 (four bytes: first, count at +2) -> weight pairs of t260 (eight bytes);
//   segment family: t300[i] -> a record of t290 (six bytes) -> entries of t280 (four bytes: a particle index, then an index
//                   into t250 (four bytes: first, count at +2)) -> weights of t240 (four bytes).
// Every particle i is pushed against the capsule segment A..B of radius `radius` (inv_l2 one over its squared length, from the
// guest's helper) once for each weight sample: the sample point lies on the triangle (i, a, b) (edge family: i + (a - i) w0 +
// (b - i) w1) or the segment (i, a) (segment family: i + (a - i) w); when it penetrates the capsule's skin by more than
// `margin_scale` times the particle's thickness (the +8 float of its 16-byte record in `data`) the particle moves out along
// the direction from the capsule's closest point (segment family) or along the triangle's unit normal (edge family) by the
// penetration depth. Particles are changed in place, one candidate after another, each push seen by the next.
struct Collide1Args {
    int32_t count;
    const uint16_t* list;
    uint8_t* P;            // the particles, 16 bytes each
    const uint8_t* data;   // 16 bytes a particle (the thickness at +8)
    float margin_scale;
    float A[4], B[4], radius, inv_l2;
    const uint8_t *t310, *t2b0, *t2a0, *t270, *t260;
    const uint8_t *t300, *t290, *t280, *t250, *t240;
    bool segments;   // run the segment family (the guest tests a count in the data)
    bool fz;
    bool plain = false;   // run only the plain form (every operation NaN-carrying), for the check and the A / B measure
    // out
    uint32_t flags;      // the FPSR bits the guest raises (bit 0 IOC, bit 4 IXC)
    int32_t pushed;      // pushes made
    int32_t particles;   // distinct candidates changed (their indices in `changed`, at most `count`)
    bool fast = false;   // out: the clean-operation form answered (false: the plain form did)
    uint32_t fast_why = 0, fast_word = 0;   // out: when it did not (the plain form ran): the reason (1 a value of the call, 2 the candidate's fourth lane (its word in fast_word), 3 another particle's, 4 a value in the loops, 5 a degenerate triangle) and the odd word
};

// Why a call was declined (0: answered). Nothing is changed when it is declined.
enum Collide1Why : int {
    kCollide1Ok = 0,
    kCollide1Value = 1,    // a value outside the rules of hl/math/Exact.h
    kCollide1Degenerate = 2,   // a degenerate triangle at a push (its squared normal not above the largest subnormal)
};
int collide1_apply(Collide1Args& a);

// The particles the last answered call changed (their indices, in order of first change), valid until the next call on this thread
const uint32_t* collide1_changed(int32_t* n);

}   // namespace hl::math

#endif
