// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the frame builder of hl/math/Basis.h. Each record is the guest's vector operations in its lane order
// (hl/math/Vec.h: a block's values are tested for the translation's own fast-path rules, once at the end of the call); the fused
// multiply-subtracts are the hardware's (one rounding, as the guest's). The whole array is computed before the first store, so a
// call that gives up writes nothing.
#include "hl/math/Basis.h"

#include <cstring>
#include <vector>

#include "hl/math/Exact.h"
#include "hl/math/Vec.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {

struct Row {
    uint8_t kind;   // 0: untouched, 1: the copies only, 2: everything
    F4 r[3];        // the rows at +0x20, +0x30, +0x40 (the fourth lane of each zero)
};

inline uint32_t ldw(const uint8_t* p) {
    uint32_t w;
    std::memcpy(&w, p, 4);
    return w;
}
inline void stw(uint8_t* p, uint32_t w) { std::memcpy(p, &w, 4); }

inline bool overlap(uintptr_t a0, uintptr_t a1, uintptr_t b0, uintptr_t b1) { return a0 < b1 && b0 < a1; }

// lanes (I0, I1, I2, I3) of x
template <int I0, int I1, int I2, int I3> inline F4 sh(F4 x) { return _mm_shuffle_ps(x, x, _MM_SHUFFLE(I3, I2, I1, I0)); }

thread_local std::vector<Row> plan;

// the rotation matrix of the quaternion (x, y, z, w) at +0x20
void quat_rows(Block& b, const uint8_t* r, Row& o) {
    const F4 q = load4(reinterpret_cast<const float*>(r + 0x20));
    b.chk(q, lanes(15));
    const F4 v26 = _mm_and_ps(q, fb(lanes(7)));   // (x, y, z, 0)
    const F4 yzx = sh<1, 2, 0, 3>(v26), yxx = sh<1, 0, 0, 3>(v26), zzy = sh<2, 2, 1, 3>(v26), zxy = sh<2, 0, 1, 3>(v26);
    F4 p = b.mulc(yzx, v26);                       // (y x, z y, x z, 0)
    F4 s28 = b.mulc(yxx, yxx), s29 = b.mulc(zzy, zzy);
    s28 = b.addc(s28, s28);
    s29 = b.addc(s29, s29);
    p = b.addc(p, p);
    const F4 diag = b.subc(_mm_setr_ps(1.0f, 1.0f, 1.0f, 0.0f), b.addc(s29, s28));
    F4 zw = b.mulc(zxy, bcast<3>(q));              // (z w, x w, y w, 0)
    zw = b.addc(zw, zw);
    const F4 A = b.addc(p, zw), B = b.subc(p, zw);
    alignas(16) float d[4], a[4], c[4];
    store4(d, diag);
    store4(a, A);
    store4(c, B);
    o.r[0] = _mm_setr_ps(d[0], a[0], c[2], 0.0f);
    o.r[1] = _mm_setr_ps(c[0], d[1], a[1], 0.0f);
    o.r[2] = _mm_setr_ps(a[2], c[1], d[2], 0.0f);
    o.kind = 2;
}

// the sum of the four squares as the guest adds them: (s2 + s0) + (s3 + s1), in lane 0
inline F4 sumsq(Block& b, F4 v) {
    const F4 s = b.mulc(v, v);
    const F4 x = b.addc(s, sh<2, 3, 0, 1>(s));
    return b.addc(x, bcast<1>(x));
}

// the orthonormal frame from a (+0x30) and b (+0x20)
void frame_rows(Block& b, const uint8_t* r, Row& o) {
    const F4 a = load4(reinterpret_cast<const float*>(r + 0x30)), bv = load4(reinterpret_cast<const float*>(r + 0x20));
    b.chk(a, lanes(15));
    b.chk(bv, lanes(15));
    const F4 na = sumsq(b, a);
    if (is_zero(lane0(na))) {
        o.kind = 1;
        return;
    }
    // c = (b1 a2, b2 a0, b0 a1, b3 a3) less the fused (a1 b2, a2 b0, a0 b1, a3 b3)
    const F4 p = b.mulc(sh<1, 2, 0, 3>(bv), sh<2, 0, 1, 3>(a));
    const F4 c = b.sumc(_mm_fnmadd_ps(sh<1, 2, 0, 3>(a), sh<2, 0, 1, 3>(bv), p), lanes(15));
    const F4 nc = sumsq(b, c);
    if (is_zero(lane0(nc))) {
        o.kind = 1;
        return;
    }
    // the two reciprocal lengths at once: 1 / sqrt(|a|^2) in lane 0, 1 / sqrt(|c|^2) in lane 1
    const F4 both = _mm_unpacklo_ps(na, nc);
    const F4 rs = b.div(_mm_set1_ps(1.0f), b.sqrt(both, lanes(3)), lanes(3));
    const F4 u = b.mulc(a, bcast<0>(rs)), w = b.mulc(c, bcast<1>(rs));
    // t = (u1 w2, u2 w0, u0 w1, u3 w3) less the fused (w1 u2, w2 u0, w0 u1, w3 u3); its fourth lane is computed, not stored
    const F4 p2 = b.mulc(sh<1, 2, 0, 3>(u), sh<2, 0, 1, 3>(w));
    F4 t = b.sumc(_mm_fnmadd_ps(sh<1, 2, 0, 3>(w), sh<2, 0, 1, 3>(u), p2), lanes(15));
    F4 z = _mm_setzero_ps(), uu = u, ww = w;
    _MM_TRANSPOSE4_PS(t, uu, ww, z);   // rows (t0, u0, w0, 0), (t1, u1, w1, 0), (t2, u2, w2, 0)
    o.r[0] = t;
    o.r[1] = uu;
    o.r[2] = ww;
    o.kind = 2;
}

}   // namespace

int basis_apply(const BasisArgs& a) {
    const uint32_t n = a.count;
    if (n == 0) return 1;
    const uintptr_t i0 = (uintptr_t)a.in, i1 = i0 + 0x50 * (uintptr_t)n, o0 = (uintptr_t)a.out, o1 = o0 + 0x60 * (uintptr_t)n;
    if (overlap(i0, i1, o0, o1)) return 1;
    if (plan.size() < n) plan.resize(n);
    Block b(true);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* r = a.in + 0x50 * (size_t)i;
        Row& o = plan[i];
        o.kind = 0;
        const uint32_t w44 = ldw(r + 0x44);
        b.chk(_mm_castsi128_ps(_mm_cvtsi32_si128((int)w44)), lanes(1));
        if (f32(w44 & 0x7fffffffu) < f32(0x3727c5acu)) continue;   // FCMP <: the record is skipped
        o.kind = 1;
        if (a.quat) quat_rows(b, r, o);
        else frame_rows(b, r, o);
    }
    if (!b.ok()) return 2;
    constexpr uint32_t M = 0x0f800000u;
    for (uint32_t i = 0; i < n; i++) {
        const Row& o = plan[i];
        if (!o.kind) continue;
        const uint8_t* r = a.in + 0x50 * (size_t)i;
        uint8_t* d = a.out + 0x60 * (size_t)i;
        stw(d, (((ldw(d) & ~M) | (ldw(r + 0x40) & M)) ^ M));
        std::memcpy(d + 0x18, r + 8, 8);
        std::memcpy(d + 0x10, r, 8);
        std::memcpy(d + 0x50, r + 0x10, 16);
        if (o.kind == 1) continue;
        for (int k = 0; k < 3; k++) store4(reinterpret_cast<float*>(d + 0x20 + 0x10 * k), o.r[k]);
        if (!a.quat) stw(d + 0x5c, 0);
    }
    return 0;
}

}   // namespace hl::math
