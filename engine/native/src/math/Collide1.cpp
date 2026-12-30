// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: Havok Cloth's collide step, second mode (hl/math/Collide1.h). Each line is one guest operation in
// the guest's order, operands in the guest's order; lanes the guest computes but never uses are left out.
#include "hl/math/Collide1.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <vector>

#include "hl/math/Exact.h"
#include "hl/math/Vec.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {

const M4 kL1 = lanes(1), kL2 = lanes(3), kL3 = lanes(7), kL4 = lanes(15);
constexpr uint32_t kIOC = 1u, kIXC = 0x10u;

struct Undo {
    uint32_t index;
    F4 old;
};
thread_local std::vector<Undo> undo_log;
thread_local std::vector<uint32_t> changed_idx;

inline uint32_t u16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
inline float f32at(const uint8_t* p) { float v; std::memcpy(&v, p, 4); return v; }
inline F4 ldp(const uint8_t* P, uint32_t i) { return _mm_loadu_ps(reinterpret_cast<const float*>(P + 16 * (size_t)i)); }

struct Run {
    Block b;
    const Collide1Args& a;
    F4 A, B, d;   // d = B - A: the guest recomputes it for each sample, from the same two values
    bool bad = false;   // a value the guest's flags or compares would treat differently: decline
    bool degenerate = false;
    uint32_t flags = 0;
    int32_t pushed = 0;
    Run(const Collide1Args& args) : b(args.fz, true), a(args) {}
};

// the guest's t: ((d . (x - A)) * one over the squared length) clamped to [0, 1] by two compare-and-selects
// (FCMP then FCSEL); a NaN or (under FZ) a subnormal is given up
inline float clamp_t(Run& r, F4 X) {
    Block& b = r.b;
    const F4 m = b.mul(r.d, b.sub(X, r.A, kL4), kL4);
    const F4 s01 = b.add(m, bcast<1>(m), kL1);
    const F4 dot = b.add(s01, bcast<2>(m), kL1);
    const F4 tv = b.mul(dot, splat(r.a.inv_l2), kL1);
    float t = lane0(tv);
    const uint32_t tb = bits(t);
    if (t != t || (r.a.fz && (tb & 0x7f800000u) == 0 && (tb & 0x007fffffu))) {
        r.bad = true;
        return 0.0f;
    }
    if (t > 1.0f) t = 1.0f;
    else if (t < 0.0f) t = 0.0f;
    return t;
}

// What both families do for a sample point X of particle p: its closest point C on the capsule's segment, g = X - C, the
// squared length l2 = (g0² + g1²) + g2²; inv = one over its root (0 when l2 is not above the largest subnormal) and the
// depth pen = ((l2 inv) - radius) - th. Returns true when pen < 0 (a push); g, inv, pen as the guest leaves them.
inline bool sample(Run& r, F4 X, F4 th, F4& g, float& inv, F4& pen) {
    Block& b = r.b;
    const float t = clamp_t(r, X);
    if (r.bad) return false;
    const F4 C = b.add(r.A, b.mul(r.d, splat(t), kL4), kL4);
    g = b.sub(X, C, kL4);
    const F4 g2 = b.mul(g, g, kL3);
    const F4 l2 = b.add(b.add(bcast<0>(g2), bcast<1>(g2), kL1), bcast<2>(g2), kL1);
    const M4 above = _mm_and_si128(b.above_subnormal(l2, kL1), kL1);
    F4 iv;
    if (!_mm_testz_si128(above, above)) {
        const F4 l2b = bcast<0>(l2);
        const F4 r0 = b.rsqrte_b(l2b, kL1);
        const F4 r1 = b.mul(r0, b.rsqrts(l2b, b.mul(r0, r0, kL1), kL1), kL1);
        iv = b.mul(r1, b.rsqrts(l2b, b.mul(r1, r1, kL1), kL1), kL1);
    } else {
        iv = _mm_setzero_ps();
    }
    const F4 dist = b.mul(l2, iv, kL1);
    pen = b.sub(b.sub(dist, splat(r.a.radius), kL1), th, kL1);
    inv = lane0(iv);
    return lane0(pen) < 0.0f;   // (a NaN is no push: FCMP then B.PL)
}

inline void store_particle(Run& r, uint32_t i, F4 p) {
    undo_log.push_back({i, ldp(r.a.P, i)});
    _mm_storeu_ps(reinterpret_cast<float*>(r.a.P + 16 * (size_t)i), p);
}

// the edge family for one candidate particle
void edge_particle(Run& r, uint32_t i) {
    const Collide1Args& a = r.a;
    Block& b = r.b;
    const uint32_t t0 = u16(a.t310 + 2 * (size_t)i);
    if (t0 == 0xffff) return;
    const uint8_t* rec = a.t2b0 + 6 * (size_t)t0;
    const uint32_t cnt = rec[4];
    if (!cnt) return;
    r.flags |= kIXC;
    const F4 th = b.mul(splat(a.margin_scale), splat(f32at(a.data + 16 * (size_t)i + 8)), kL1);
    F4 p = ldp(a.P, i);
    for (uint32_t j = 0; j < cnt; j++) {
        const uint32_t idx = (u16(rec + 2) + (j & 0xff)) & 0xffff;
        const uint8_t* e = a.t2a0 + 6 * (size_t)idx;
        const uint8_t* sp = a.t270 + 4 * (size_t)u16(e + 4);
        const uint32_t ns = sp[2];
        if (!ns) continue;
        const F4 u = b.sub(ldp(a.P, u16(e)), p, kL4);
        const F4 w = b.sub(ldp(a.P, u16(e + 2)), p, kL4);
        // the cross product u x w with its lanes rotated (cz, cx, cy), and the squares the guest keeps
        const F4 r16 = _mm_shuffle_ps(u, u, _MM_SHUFFLE(1, 0, 2, 1)), r17 = _mm_shuffle_ps(w, w, _MM_SHUFFLE(1, 0, 2, 1));
        const F4 cr = b.sub(b.mul(u, r17, kL3), b.mul(w, r16, kL3), kL3);
        const F4 sqA = b.mul(cr, cr, kL2);
        const F4 crx = _mm_shuffle_ps(cr, cr, _MM_SHUFFLE(0, 3, 2, 1));
        const F4 sqB = b.mul(crx, crx, kL2);
        const F4 nvec = _mm_setr_ps(lane<1>(cr), lane<2>(cr), lane0(cr), 0.0f);   // (cx, cy, cz, 0)
        bool have_inv = false;
        F4 inv_n = _mm_setzero_ps();
        const uint32_t start = u16(sp);
        for (uint32_t s = 0; s < ns; s++) {
            const uint8_t* wt = a.t260 + 8 * (size_t)((start + (s & 0xff)) & 0xffff);
            const F4 a0 = splat(f32at(wt)), a1 = splat(f32at(wt + 4));
            const F4 X = b.add(b.add(p, b.mul(u, a0, kL4), kL4), b.mul(w, a1, kL4), kL4);
            F4 g, pen;
            float inv;
            const bool push = sample(r, X, th, g, inv, pen);
            if (r.bad) return;
            if (!push) continue;
            if (!have_inv) {   // (the unit normal's scale: the same at every push of this edge)
                const F4 cxy2 = b.add(sqB, bcast<1>(sqB), kL1);
                const F4 nn2 = b.add(sqA, cxy2, kL1);
                const M4 above = _mm_and_si128(b.above_subnormal(nn2, kL1), kL1);
                if (_mm_testz_si128(above, above)) {
                    r.degenerate = true;
                    return;
                }
                const F4 nb = bcast<0>(nn2);
                const F4 r0 = b.rsqrte_b(nb, kL1);
                const F4 r1 = b.mul(r0, b.rsqrts(nb, b.mul(r0, r0, kL1), kL1), kL1);
                inv_n = b.mul(r1, b.rsqrts(nb, b.mul(r1, r1, kL1), kL1), kL1);
                have_inv = true;
            }
            const F4 gn = b.mul(g, splat(inv), kL4);
            const F4 nrm = b.mul(nvec, bcast<0>(inv_n), kL4);
            const F4 dv = b.mul(gn, nrm, kL4);
            const F4 s01 = b.add(dv, bcast<1>(dv), kL1);
            const F4 dot = b.add(s01, bcast<2>(dv), kL1);
            const F4 lane1 = b.add(s01, bcast<3>(dv), kL1);   // (the guest's second lane, compared as well)
            const float dv0 = lane0(dot), dv1 = lane0(lane1);
            if (dv0 != dv0) {
                r.bad = true;
                return;
            }
            if (dv1 != dv1) r.flags |= kIOC;   // (FCMGT of a NaN lane raises the invalid operation)
            const F4 neg = _mm_blend_ps(_mm_xor_ps(nrm, _mm_set1_ps(-0.0f)), nrm, 8);
            const F4 sel = (0.0f > dv0) ? neg : nrm;
            p = b.sub(p, b.mul(splat(lane0(pen)), sel, kL4), kL4);
            store_particle(r, i, p);
            r.pushed++;
        }
    }
}

// the segment family for one candidate particle
void segment_particle(Run& r, uint32_t i) {
    const Collide1Args& a = r.a;
    Block& b = r.b;
    const uint32_t t0 = u16(a.t300 + 2 * (size_t)i);
    if (t0 == 0xffff) return;
    const uint8_t* rec = a.t290 + 6 * (size_t)t0;
    const uint32_t cnt = rec[4];
    if (!cnt) return;
    r.flags |= kIXC;
    F4 p = ldp(a.P, i);
    const F4 th = b.mul(splat(a.margin_scale), splat(f32at(a.data + 16 * (size_t)i + 8)), kL1);
    for (uint32_t j = 0; j < cnt; j++) {
        const uint32_t idx = (u16(rec + 2) + (j & 0xff)) & 0xffff;
        const uint8_t* e = a.t280 + 4 * (size_t)idx;
        const uint8_t* sp = a.t250 + 4 * (size_t)u16(e + 2);
        const uint32_t ns = sp[2];
        if (!ns) continue;
        const F4 u = b.sub(ldp(a.P, u16(e)), p, kL4);
        const uint32_t start = u16(sp);
        for (uint32_t s = 0; s < ns; s++) {
            const F4 a0 = splat(f32at(a.t240 + 4 * (size_t)((start + (s & 0xff)) & 0xffff)));
            const F4 X = b.add(p, b.mul(u, a0, kL4), kL4);
            F4 g, pen;
            float inv;
            const bool push = sample(r, X, th, g, inv, pen);
            if (r.bad) return;
            if (!push) continue;
            p = b.sub(p, b.mul(b.mul(g, splat(inv), kL4), splat(lane0(pen)), kL4), kL4);
            store_particle(r, i, p);
            r.pushed++;
        }
    }
}

// ---- the clean-operation form (physics-loops.md 40) ----
// The same operations with the clean operations of Vec.h (the operands are checked once when they come in; each result is
// tested, nothing else), in the guest's order and on the lanes the plain form tests. A particle's fourth lane is a live finite
// number for most particles (1.0 in the game) and a quiet NaN for the others, which the guest carries without ever reading
// it. The form is taken per candidate:
//   W (live): the candidate's and its neighbours' fourth lanes are finite: every operation is tested on all four lanes where
//     the plain form tests four (the fourth lane evolves in the segment family and is exact like the others);
//   N (NaN): the candidate's fourth lane is a quiet NaN and its neighbours' are not signalling NaNs: every operation on that
//     lane returns that same NaN (Arm gives the first operand's NaN when it is quiet, and the candidate's lane is the first
//     operand of every operation that makes its new value), nothing is raised by it, the result's fourth lane is the
//     candidate's own word, and the compare of the dot product's second lane (the guest's FCMGT on a vector that holds that
//     NaN) raises the invalid-operation flag at every edge push;
//   any other mix (a NaN or an infinity among the neighbours of a live candidate, a signalling NaN, a live candidate with
//     an infinite lane) ends the attempt: the particles are put back and the plain form runs.
struct FRun {
    Block b;
    const Collide1Args& a;
    F4 A, B, d, rad, ms;
    bool bad = false;
    bool degenerate = false;
    uint32_t flags = 0;
    int32_t pushed = 0;
    uint32_t why = 0, word = 0;   // (why the form was not taken, for the counters: 1 a value of the call, 2 the candidate's fourth lane, 3 a neighbour's, 4 a value in the loops, 5 degenerate)
    explicit FRun(const Collide1Args& args) : b(args.fz, false), a(args) {}
};

constexpr uint32_t kQuietNaNBits = 0x7fc00000u;
inline uint32_t w3(const uint8_t* P, uint32_t i) { uint32_t v; std::memcpy(&v, P + 16 * (size_t)i + 12, 4); return v; }
inline bool quiet_nan(uint32_t w) { return (w & kQuietNaNBits) == kQuietNaNBits; }
inline bool signalling_nan(uint32_t w) { return (w & 0x7fc00000u) == 0x7f800000u && (w & 0x003fffffu) != 0; }
inline bool finite_word(uint32_t w) { return (w & 0x7f800000u) != 0x7f800000u; }
const float kMaxSubnormal = std::bit_cast<float>(0x007fffffu);

// t of the guest's closest-point step: clean operands, so no NaN and no subnormal can come out of the clean operations
// (the plain form tests the fourth lane of its first two operations: only a live fourth lane has anything to test)
template <bool W>
inline float f_clamp_t(FRun& r, F4 X) {
    Block& b = r.b;
    const M4 L = W ? kL4 : kL3;
    const F4 m = b.mulc(r.d, b.subc(X, r.A, L), L);
    const F4 s01 = b.addc(m, bcast<1>(m), kL1);
    const F4 dot = b.addc(s01, bcast<2>(m), kL1);
    float t = lane0(b.mulc(dot, splat(r.a.inv_l2), kL1));
    if (t > 1.0f) t = 1.0f;
    else if (t < 0.0f) t = 0.0f;
    return t;
}

template <bool W>
inline bool f_sample(FRun& r, F4 X, F4 th, F4& g, float& inv, F4& pen) {
    Block& b = r.b;
    const float t = f_clamp_t<W>(r, X);
    const F4 C = b.addc(r.A, b.mulc(r.d, splat(t), kL4), kL4);   // (the capsule's fourth lanes are finite: tested like the others)
    g = b.subc(X, C, W ? kL4 : kL3);
    const F4 g2 = b.mulc(g, g, kL3);
    const F4 l2 = b.addc(b.addc(bcast<0>(g2), bcast<1>(g2), kL1), bcast<2>(g2), kL1);
    const float l2s = lane0(l2);
    F4 iv = _mm_setzero_ps();
    if (l2s > (r.a.fz ? 0.0f : kMaxSubnormal)) {   // (above the largest subnormal; l2 is clean, so not a NaN)
        const F4 l2b = bcast<0>(l2);
        const F4 r0 = splat(f32(rsqrte_bits(bits(l2s))));   // (l2 is a normal number here)
        const F4 r1 = b.mulc(r0, b.rsqrtsc(l2b, b.mulc(r0, r0, kL1), kL1), kL1);
        iv = b.mulc(r1, b.rsqrtsc(l2b, b.mulc(r1, r1, kL1), kL1), kL1);
    }
    const F4 dist = b.mulc(l2, iv, kL1);
    pen = b.subc(b.subc(dist, r.rad, kL1), th, kL1);
    inv = lane0(iv);
    return lane0(pen) < 0.0f;
}

inline void f_store(FRun& r, uint32_t i, F4 p, F4 before, bool& logged) {
    if (!logged) {
        undo_log.push_back({i, before});
        logged = true;
    }
    _mm_storeu_ps(reinterpret_cast<float*>(r.a.P + 16 * (size_t)i), p);
}

template <bool W>
inline F4 f_load(FRun& r, uint32_t i) {
    const F4 x = ldp(r.a.P, i);
    r.b.chk(x, W ? kL4 : kL3);
    return x;
}

// the candidate's class: 1 live (W), 2 quiet NaN (N), 0 neither (the form is not taken)
inline int f_class(FRun& r, uint32_t i) {
    const uint32_t w = w3(r.a.P, i);
    if (finite_word(w)) return 1;
    if (quiet_nan(w)) return 2;
    r.bad = true, r.why = 2, r.word = w;
    return 0;
}

// a neighbour's fourth lane suits the candidate's class
template <bool W>
inline bool f_neighbour(FRun& r, uint32_t j) {
    const uint32_t w = w3(r.a.P, j);
    if (W ? finite_word(w) : !signalling_nan(w)) return true;
    r.bad = true, r.why = 3, r.word = w;
    return false;
}

template <bool W>
void f_edge_particle(FRun& r, uint32_t i, const uint8_t* rec, uint32_t cnt) {
    const Collide1Args& a = r.a;
    Block& b = r.b;
    const F4 thk = splat(f32at(a.data + 16 * (size_t)i + 8));
    b.chk(thk, kL1);
    const F4 th = b.mulc(r.ms, thk, kL1);
    F4 p = f_load<W>(r, i);
    bool logged = false;
    for (uint32_t j = 0; j < cnt; j++) {
        const uint32_t idx = (u16(rec + 2) + (j & 0xff)) & 0xffff;
        const uint8_t* e = a.t2a0 + 6 * (size_t)idx;
        const uint8_t* sp = a.t270 + 4 * (size_t)u16(e + 4);
        const uint32_t ns = sp[2];
        if (!ns) continue;
        const uint32_t ia = u16(e), ib = u16(e + 2);
        if (!f_neighbour<W>(r, ia) || !f_neighbour<W>(r, ib)) return;
        const F4 u = b.subc(f_load<W>(r, ia), p, W ? kL4 : kL3);
        const F4 w = b.subc(f_load<W>(r, ib), p, W ? kL4 : kL3);
        const F4 r16 = _mm_shuffle_ps(u, u, _MM_SHUFFLE(1, 0, 2, 1)), r17 = _mm_shuffle_ps(w, w, _MM_SHUFFLE(1, 0, 2, 1));
        const F4 cr = b.subc(b.mulc(u, r17, kL3), b.mulc(w, r16, kL3), kL3);
        const F4 sqA = b.mulc(cr, cr, kL2);
        const F4 crx = _mm_shuffle_ps(cr, cr, _MM_SHUFFLE(0, 3, 2, 1));
        const F4 sqB = b.mulc(crx, crx, kL2);
        const F4 nvec = _mm_setr_ps(lane<1>(cr), lane<2>(cr), lane0(cr), 0.0f);
        bool have_inv = false;
        F4 inv_n = _mm_setzero_ps();
        const uint32_t start = u16(sp);
        for (uint32_t s = 0; s < ns; s++) {
            const uint8_t* wt = a.t260 + 8 * (size_t)((start + (s & 0xff)) & 0xffff);
            const F4 wv = _mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(wt)));
            b.chk(wv, kL2);
            const M4 L = W ? kL4 : kL3;
            const F4 X = b.addc(b.addc(p, b.mulc(u, bcast<0>(wv), L), L), b.mulc(w, bcast<1>(wv), L), L);
            F4 g, pen;
            float inv;
            if (!f_sample<W>(r, X, th, g, inv, pen)) continue;
            if (!have_inv) {
                const F4 cxy2 = b.addc(sqB, bcast<1>(sqB), kL1);
                const F4 nn2 = b.addc(sqA, cxy2, kL1);
                const float n2 = lane0(nn2);
                if (!(n2 > (a.fz ? 0.0f : kMaxSubnormal))) {
                    r.degenerate = true, r.why = 5;
                    return;
                }
                const F4 nb = bcast<0>(nn2);
                const F4 r0 = splat(f32(rsqrte_bits(bits(n2))));
                const F4 r1 = b.mulc(r0, b.rsqrtsc(nb, b.mulc(r0, r0, kL1), kL1), kL1);
                inv_n = b.mulc(r1, b.rsqrtsc(nb, b.mulc(r1, r1, kL1), kL1), kL1);
                have_inv = true;
            }
            const F4 gn = b.mulc(g, splat(inv), W ? kL4 : kL3);
            const F4 nrm = b.mulc(nvec, bcast<0>(inv_n), W ? kL4 : kL3);
            const F4 dv = b.mulc(gn, nrm, W ? kL4 : kL3);
            const F4 s01 = b.addc(dv, bcast<1>(dv), kL1);
            const F4 dot = b.addc(s01, bcast<2>(dv), kL1);
            if (W) b.addc(s01, bcast<3>(dv), kL1);   // (the guest's second compare lane: tested like the first; finite, so no invalid operation)
            else r.flags |= kIOC;                     // (the second compare lane holds the fourth lane's NaN)
            const F4 neg = _mm_blend_ps(_mm_xor_ps(nrm, _mm_set1_ps(-0.0f)), nrm, 8);
            const F4 sel = (0.0f > lane0(dot)) ? neg : nrm;
            const F4 before = p;
            p = b.subc(p, b.mulc(splat(lane0(pen)), sel, L), L);
            f_store(r, i, p, before, logged);
            r.pushed++;
        }
        if (!b.ok()) {
            r.bad = true, r.why = 4;
            return;
        }
    }
}

template <bool W>
void f_segment_particle(FRun& r, uint32_t i, const uint8_t* rec, uint32_t cnt) {
    const Collide1Args& a = r.a;
    Block& b = r.b;
    F4 p = f_load<W>(r, i);
    const F4 thk = splat(f32at(a.data + 16 * (size_t)i + 8));
    b.chk(thk, kL1);
    const F4 th = b.mulc(r.ms, thk, kL1);
    bool logged = false;
    const M4 L = W ? kL4 : kL3;
    for (uint32_t j = 0; j < cnt; j++) {
        const uint32_t idx = (u16(rec + 2) + (j & 0xff)) & 0xffff;
        const uint8_t* e = a.t280 + 4 * (size_t)idx;
        const uint8_t* sp = a.t250 + 4 * (size_t)u16(e + 2);
        const uint32_t ns = sp[2];
        if (!ns) continue;
        const uint32_t ia = u16(e);
        if (!f_neighbour<W>(r, ia)) return;
        const F4 u = b.subc(f_load<W>(r, ia), p, L);
        const uint32_t start = u16(sp);
        for (uint32_t s = 0; s < ns; s++) {
            const F4 a0 = splat(f32at(a.t240 + 4 * (size_t)((start + (s & 0xff)) & 0xffff)));
            b.chk(a0, kL1);
            const F4 X = b.addc(p, b.mulc(u, a0, L), L);
            F4 g, pen;
            float inv;
            if (!f_sample<W>(r, X, th, g, inv, pen)) continue;
            const F4 before = p;
            p = b.subc(p, b.mulc(b.mulc(g, splat(inv), L), splat(lane0(pen)), L), L);
            f_store(r, i, p, before, logged);
            r.pushed++;
        }
        if (!b.ok()) {
            r.bad = true, r.why = 4;
            return;
        }
    }
}

// a candidate of the edge family
void f_edge(FRun& r, uint32_t i) {
    const Collide1Args& a = r.a;
    const uint32_t t0 = u16(a.t310 + 2 * (size_t)i);
    if (t0 == 0xffff) return;
    const uint8_t* rec = a.t2b0 + 6 * (size_t)t0;
    const uint32_t cnt = rec[4];
    if (!cnt) return;
    r.flags |= kIXC;
    const int c = f_class(r, i);
    if (c == 1) f_edge_particle<true>(r, i, rec, cnt);
    else if (c == 2) f_edge_particle<false>(r, i, rec, cnt);
}

void f_segment(FRun& r, uint32_t i) {
    const Collide1Args& a = r.a;
    const uint32_t t0 = u16(a.t300 + 2 * (size_t)i);
    if (t0 == 0xffff) return;
    const uint8_t* rec = a.t290 + 6 * (size_t)t0;
    const uint32_t cnt = rec[4];
    if (!cnt) return;
    r.flags |= kIXC;
    const int c = f_class(r, i);
    if (c == 1) f_segment_particle<true>(r, i, rec, cnt);
    else if (c == 2) f_segment_particle<false>(r, i, rec, cnt);
}

// the clean form for the whole call; false: not taken (the particles are as they were)
bool fast_apply(Collide1Args& a) {
    FRun r(a);
    r.A = _mm_loadu_ps(a.A);
    r.B = _mm_loadu_ps(a.B);
    r.rad = splat(a.radius);
    r.ms = splat(a.margin_scale);
    r.b.chk(r.A, lanes(15));
    r.b.chk(r.B, lanes(15));
    r.b.chk(r.rad, kL1);
    r.b.chk(r.ms, kL1);
    r.b.chk(splat(a.inv_l2), kL1);
    r.d = r.b.subc(r.B, r.A, kL4);
    bool answered = r.b.ok();
    if (!answered) r.why = 1;
    for (int32_t k = 0; answered && k < a.count; k++) {
        f_edge(r, a.list[k]);
        answered = !r.bad && !r.degenerate && r.b.ok();
        if (!answered && !r.why) r.why = 4;
    }
    if (answered && a.segments)
        for (int32_t k = 0; answered && k < a.count; k++) {
            f_segment(r, a.list[k]);
            answered = !r.bad && !r.degenerate && r.b.ok();
            if (!answered && !r.why) r.why = 4;
        }
    if (!answered) {
        a.fast_why = r.why, a.fast_word = r.word;
        for (size_t k = undo_log.size(); k-- > 0;)
            _mm_storeu_ps(reinterpret_cast<float*>(a.P + 16 * (size_t)undo_log[k].index), undo_log[k].old);
        undo_log.clear();
        return false;
    }
    a.flags = r.flags;
    a.pushed = r.pushed;
    a.fast_why = 0;
    return true;
}

thread_local std::vector<uint64_t> seen_bits(1024);   // (one bit a particle index: 16-bit indices)

}   // namespace

int collide1_apply(Collide1Args& a) {
    for (uint32_t c : changed_idx) seen_bits[c >> 6] &= ~(1ull << (c & 63));
    undo_log.clear();
    changed_idx.clear();
    a.fast = false;
    a.fast_why = 0, a.fast_word = 0;
    auto collect = [&]() {
        for (const Undo& u : undo_log) {
            uint64_t& w = seen_bits[(u.index & 0xffff) >> 6];
            const uint64_t m = 1ull << (u.index & 63);
            if (!(w & m)) {
                w |= m;
                changed_idx.push_back(u.index);
            }
        }
    };
    if (!a.plain && fast_apply(a)) {
        a.fast = true;
        collect();
        a.particles = (int32_t)changed_idx.size();
        return kCollide1Ok;
    }
    undo_log.clear();
    Run r(a);
    r.A = _mm_loadu_ps(a.A);
    r.B = _mm_loadu_ps(a.B);
    r.d = r.b.sub(r.B, r.A, kL4);
    for (int32_t k = 0; k < a.count && !r.bad && !r.degenerate && r.b.ok(); k++) edge_particle(r, a.list[k]);
    if (a.segments)
        for (int32_t k = 0; k < a.count && !r.bad && !r.degenerate && r.b.ok(); k++) segment_particle(r, a.list[k]);
    if (r.bad || r.degenerate || !r.b.ok()) {
        for (size_t k = undo_log.size(); k-- > 0;)
            _mm_storeu_ps(reinterpret_cast<float*>(a.P + 16 * (size_t)undo_log[k].index), undo_log[k].old);
        return r.degenerate && !r.bad && r.b.ok() ? kCollide1Degenerate : kCollide1Value;
    }
    collect();
    a.flags = r.flags;
    a.pushed = r.pushed;
    a.particles = (int32_t)changed_idx.size();
    return kCollide1Ok;
}

const uint32_t* collide1_changed(int32_t* n) {
    *n = (int32_t)changed_idx.size();
    return changed_idx.data();
}

}   // namespace hl::math
