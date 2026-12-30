// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: Havok Cloth's capsule contact (hl/math/Capsule.h). Each line is one guest operation in the
// guest's order, operands in the guest's order; lanes the guest computes but never uses are left out.
#include "hl/math/Capsule.h"

#include <cstring>
#include <vector>

#include "hl/math/Exact.h"
#include "hl/math/Vec.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {

const M4 kL1 = lanes(1), kL3 = lanes(7), kL4 = lanes(15);
inline F4 rot(F4 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 0, 2, 1)); }   // (v1, v2, v0, v3)

struct Store {
    uint32_t index;
    F4 p, q, dq;
};
thread_local std::vector<Store> plan;
thread_local Store pend[4];   // (the hits of one group of four, in order)

inline float field_f(const uint8_t* data, uint32_t index, size_t off) {
    float f;
    std::memcpy(&f, data + 16 * (size_t)index + off, 4);
    return f;
}

// (the guest's cross product, as in Cloth.cpp: x * rot(y) - y * rot(x), its lanes rotated, the fourth lane 0)
inline F4 cross(Block& b, F4 x, F4 y) {
    const F4 raw = b.sub(b.mul(x, rot(y), kL3), b.mul(y, rot(x), kL3), kL3);
    return _mm_blend_ps(rot(raw), _mm_setzero_ps(), 8);
}

// One reciprocal square root of a positive normal, refined by two steps (the guest's, lane by lane in four lanes)
inline F4 inv_sqrt2(Block& b, F4 l, M4 m) {
    const F4 r0 = b.rsqrte(l, m);
    const F4 r1 = b.mul(r0, b.rsqrts(l, b.mul(r0, r0, m), m), m);
    return b.mul(r1, b.rsqrts(l, b.mul(r1, r1, m), m), m);
}

// What the guest does with a particle p that penetrates: d = p - (the closest point c), inv = 1 / |d|; thick, fric the
// candidate's two floats; q its previous position. The new p and q go to the plan.
Store contact(Block& b, const CapsuleArgs& a, uint32_t index, F4 p, F4 q, F4 c, F4 d, F4 inv, float thick, float fric) {
    const F4 n = b.mul(d, inv, kL4);
    const F4 s = b.add(c, b.mul(n, splat(a.radius), kL4), kL4);
    const F4 e = b.mul(n, b.sub(p, s, kL4), kL3);
    const F4 pd = b.add(bcast<2>(e), b.add(bcast<0>(e), bcast<1>(e), kL1), kL1);   // (z + (x + y))
    const F4 g = b.sub(splat(thick), pd, kL1);
    const F4 np = b.add(p, b.mul(n, bcast<0>(g), kL4), kL4);
    const F4 sr = b.sub(s, load4(a.pivot), kL3);
    const F4 vs = b.add(load4(a.vel), cross(b, load4(a.spin), sr), kL3);
    const F4 rel = b.sub(b.sub(np, q, kL4), b.mul(vs, splat(a.factor), kL3), kL4);
    const F4 w = b.mul(n, rel, kL3);
    const F4 vn = b.add(b.add(bcast<0>(w), bcast<1>(w), kL1), bcast<2>(w), kL1);   // ((x + y) + z)
    const F4 tang = b.sub(rel, b.mul(n, bcast<0>(vn), kL4), kL4);
    const F4 dq = b.mul(tang, splat(fric), kL4);
    return {index, np, q, dq};
}

// A group of 16 candidates, four at a time (four candidates across the lanes of a vector)
void group16(Block& b, const CapsuleArgs& a, int32_t at, const F4& A, const F4& axis, const F4& zero) {
    const uint16_t* ix = a.list + at;
    for (int quad = 0; quad < 4; quad++) {
        const uint16_t* qi = ix + 4 * quad;
        F4 p[4], w[4];
        for (int j = 0; j < 4; j++) {
            p[j] = load4(a.P + 4 * (size_t)qi[j]);
            w[j] = b.mul(axis, b.sub(p[j], A, kL4), kL3);
        }
        _MM_TRANSPOSE4_PS(w[0], w[1], w[2], w[3]);
        const F4 dot = b.add(w[2], b.add(w[0], w[1]));
        F4 t = b.mul(dot, splat(a.inv_l2));
        t = b.max(t, zero);
        t = b.min(t, load4(a.clamp));
        F4 c[4], d[4], sq[4];
        alignas(16) float tl[4];
        store4(tl, t);
        for (int j = 0; j < 4; j++) {
            c[j] = b.add(A, b.mul(axis, splat(tl[j]), kL4), kL4);
            d[j] = b.sub(p[j], c[j], kL4);
            sq[j] = b.mul(d[j], d[j], kL3);
        }
        _MM_TRANSPOSE4_PS(sq[0], sq[1], sq[2], sq[3]);
        const F4 l2 = b.add(load4(a.bias), b.add(sq[2], b.add(sq[0], sq[1])));
        const F4 inv = inv_sqrt2(b, l2, kL4);
        const F4 dist = b.mul(l2, inv);
        const F4 pen = b.sub(b.sub(dist, splat(a.radius)), load4(a.first + at + 4 * quad));
        int hit = _mm_movemask_ps(_mm_cmplt_ps(pen, zero));
        alignas(16) float il[4];
        store4(il, inv);
        int nh = 0;
        for (; hit; hit &= hit - 1) {
            const int j = __builtin_ctz(hit);
            const uint32_t index = qi[j];
            const F4 q = load4(a.Q + 4 * (size_t)index);
            pend[nh++] = contact(b, a, index, p[j], q, c[j], d[j], splat(il[j]), a.first[at + 4 * quad + j], a.second[at + 4 * quad + j]);
        }
        // The guest's code for a group with two hits or more adds the second hit's friction to the FIRST hit's previous
        // position (after its own) and leaves the second hit's previous position as it was; the third and fourth are as
        // alone. Kept as the guest does it (checked in all 55 patterns of the four groups).
        for (int h = 0; h < nh; h++) {
            Store& s = pend[h];
            F4 nq = b.add(s.q, s.dq, kL4);
            if (h == 0 && nh >= 2) nq = b.add(pend[1].dq, nq, kL4);
            if (h == 1) nq = s.q;
            plan.push_back({s.index, s.p, nq, s.dq});
        }
    }
}

// One candidate of the n mod 16 left
void single(Block& b, const CapsuleArgs& a, int32_t k, const F4& A, const F4& axis, const F4& zero, const F4& one) {
    const uint32_t index = a.list[k];
    const F4 p = load4(a.P + 4 * (size_t)index);
    (void)zero;
    const F4 w = b.mul(axis, b.sub(p, A, kL4), kL3);
    const F4 xy = b.add(bcast<0>(w), bcast<1>(w), kL1);
    F4 t = b.mul(b.add(xy, bcast<2>(w), kL1), splat(a.inv_l2), kL1);
    {   // (FCMP and FCSEL: above one gives one, then below zero gives zero; a NaN stays and is given up below)
        const float tv = lane0(t);
        if (tv < 0.0f) t = _mm_setzero_ps();
        else if (tv > 1.0f) t = one;
    }
    const F4 c = b.add(A, b.mul(axis, bcast<0>(t), kL4), kL4);
    const F4 d = b.sub(p, c, kL4);
    const F4 sq = b.mul(d, d, kL3);
    const F4 l2 = b.add(b.add(bcast<0>(sq), bcast<1>(sq), kL1), bcast<2>(sq), kL1);   // ((x² + y²) + z²)
    const M4 above = _mm_and_si128(b.above_subnormal(l2, kL1), kL1);
    const F4 r0 = b.rsqrte_b(l2, above);
    const F4 r1 = b.mul(r0, b.rsqrts(l2, b.mul(r0, r0, above), above), above);
    const F4 r2 = b.mul(r1, b.rsqrts(l2, b.mul(r1, r1, above), above), above);
    const F4 inv = bcast<0>(select(_mm_shuffle_epi32(above, 0), r2, _mm_setzero_ps()));
    const F4 dist = b.mul(l2, inv, kL1);
    const float thick = field_f(a.data, index, 8);
    const F4 pen = b.sub(b.sub(dist, splat(a.radius), kL1), splat(thick), kL1);
    if (!(lane0(pen) < 0.0f)) return;
    const Store s = contact(b, a, index, p, load4(a.Q + 4 * (size_t)index), c, d, inv, thick, field_f(a.data, index, 12));
    plan.push_back({s.index, s.p, b.add(s.q, s.dq, kL4), s.dq});
}

}   // namespace

int capsule_apply(const CapsuleArgs& a) {
    for (int32_t i = 0; i + 1 < a.count; i++)
        if (a.list[i] >= a.list[i + 1]) return kCapsuleOrder;
    plan.clear();
    Block b(a.fz, true);
    const F4 A = load4(a.A), axis = b.sub(load4(a.B), A, kL4), zero = _mm_setzero_ps(), one = splat(1.0f);
    const int32_t groups = a.count >> 4;
    for (int32_t g = 0; g < groups; g++) group16(b, a, 16 * g, A, axis, zero);
    for (int32_t k = 16 * groups; k < a.count; k++) single(b, a, k, A, axis, zero, one);
    if (!b.ok()) return kCapsuleValue;
    for (const Store& s : plan) {
        store4(a.P + 4 * (size_t)s.index, s.p);
        store4(a.Q + 4 * (size_t)s.index, s.q);
    }
    return kCapsuleOk;
}

namespace {
// the twelve vector operations the guest's two users (the capsule leaf's driver and the candidate box 0x81b507e0) share:
// pa and pb are the record's two points moved by the transform's two columns
struct EndsPair {
    F4 pa, pb;
};
EndsPair ends_pair(Block& bk, const float r20[4], const float r30[4], const float r40[4], const float r50[4], const float t20[4],
                   const float t30[4]) {
    const F4 v0 = load4(r20), v1 = load4(r30), v6 = load4(r40), v7 = load4(r50), v2 = load4(t20), v3 = load4(t30);
    const F4 x4 = bk.mul(v0, bcast<0>(v2), kL4), x5 = bk.mul(v1, bcast<1>(v2), kL4);
    const F4 y0 = bk.mul(v0, bcast<0>(v3), kL4), y1 = bk.mul(v1, bcast<1>(v3), kL4);
    const F4 x2 = bk.mul(v6, bcast<2>(v2), kL4), y3 = bk.mul(v6, bcast<2>(v3), kL4);
    const F4 s4 = bk.add(x4, x5, kL4), s0 = bk.add(y0, y1, kL4);
    const F4 s1 = bk.add(x2, s4, kL4), s0b = bk.add(y3, s0, kL4);
    return {bk.add(v7, s1, kL4), bk.add(v7, s0b, kL4)};
}
// a signalling NaN in any of the n floats: the guest's operations would raise the invalid-operation flag (nothing here does)
bool has_signalling_nan(const float* v, int n) {
    for (int i = 0; i < n; i++) {
        const uint32_t b = bits(v[i]);
        if ((b & 0x7f800000u) == 0x7f800000u && (b & 0x007fffffu) && !(b & 0x00400000u)) return true;
    }
    return false;
}
}   // namespace

bool capsule_ends(const float r20[4], const float r30[4], const float r40[4], const float r50[4], const float t20[4],
                  const float t30[4], bool fz, float a[4], float b[4]) {
    Block bk(fz, true);
    const EndsPair e = ends_pair(bk, r20, r30, r40, r50, t20, t30);
    if (!bk.ok()) return false;
    store4(a, e.pa);
    store4(b, e.pb);
    return true;
}

bool capsule_box(const float r20[4], const float r30[4], const float r40[4], const float r50[4], const float t20[4],
                 const float t30[4], const float start[4], float radius, float margin, bool fz, float lo[4], float hi[4]) {
    if (has_signalling_nan(r20, 4) || has_signalling_nan(r30, 4) || has_signalling_nan(r40, 4) || has_signalling_nan(r50, 4) ||
        has_signalling_nan(t20, 4) || has_signalling_nan(t30, 4) || has_signalling_nan(start, 4) ||
        has_signalling_nan(&radius, 1) || has_signalling_nan(&margin, 1))
        return false;
    Block bk(fz, true);
    const EndsPair e = ends_pair(bk, r20, r30, r40, r50, t20, t30);
    F4 mn = load4(start);
    F4 mx = _mm_xor_ps(mn, _mm_set1_ps(-0.0f));
    mn = bk.min(mn, e.pa, kL4);
    mx = bk.max(mx, e.pa, kL4);
    mn = bk.min(mn, e.pb, kL4);
    mx = bk.max(mx, e.pb, kL4);
    const F4 m = bcast<0>(bk.add(_mm_set_ss(radius), _mm_set_ss(margin), kL1));
    mx = bk.add(mx, m, kL4);
    mn = bk.sub(mn, m, kL4);
    if (!bk.ok()) return false;
    store4(lo, mn);
    store4(hi, mx);
    return true;
}

bool capsule_frame(const float a[4], const float b[4], bool fz, float* inv_l2) {
    Block bk(fz, true);
    const F4 d = bk.sub(load4(b), load4(a), kL4);
    const F4 sq = bk.mul(d, d, kL3);
    const F4 l2 = bk.add(bk.add(bcast<0>(sq), bcast<1>(sq), kL1), bcast<2>(sq), kL1);   // ((x² + y²) + z²)
    const M4 above = _mm_and_si128(bk.above_subnormal(l2, kL1), kL1);
    if (!bk.ok() || _mm_testz_si128(above, above)) return false;
    const F4 r0 = bk.rsqrte_b(l2, above);
    const F4 r1 = bk.mul(r0, bk.rsqrts(l2, bk.mul(r0, r0, above), above), above);
    const F4 r2 = bk.mul(r1, bk.rsqrts(l2, bk.mul(r1, r1, above), above), above);
    const F4 len = bk.mul(l2, r2, kL1);
    const F4 len2 = bk.mul(len, len, kL1);
    const F4 q = bk.div(splat(1.0f), len2, kL1);
    if (!bk.ok()) return false;
    *inv_l2 = lane0(q);
    return true;
}

}   // namespace hl::math
