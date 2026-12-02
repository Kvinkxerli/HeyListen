// Copyright (C) 2026 Sacrappy

// HeyListen native engine: bounding-box kernels (hl/math/Bounds.h). Each line is one guest operation, in the guest's
// order; the comments name the guest function the sequence is read from (by address, nothing of its code).
#include "hl/math/Bounds.h"

#include <cstring>

#include "hl/math/Exact.h"
#include "hl/math/Vec.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {

bool inputs_ordinary(Guard& g, const float* v, int n) {
    for (int i = 0; i < n; i++) g.in(v[i]);
    return g.ok;
}

// The binary64 corners of a box rounded outward to binary32 (0x81746440, 0x81a040bc share it).
void outward(Guard& g, const double lo[4], const double hi[4], Box& out) {
    for (int k = 0; k < 4; k++) {
        out.min[k] = g.narrow(outward_min_bits(lo[k]));
        out.max[k] = g.narrow(outward_max_bits(hi[k]));
    }
}

// The binary64 position of a precise transform: high + low per lane, the w lane adding the low z.
void position(Guard& g, const PreciseTransform& t, double p[4]) {
    const float lo[4] = {t.lo[0], t.lo[1], t.lo[2], t.lo[2]};
    for (int k = 0; k < 4; k++) p[k] = g.add((double)t.hi[k], (double)lo[k]);
}

}   // namespace

// 0x81746440
bool vertex_set_box(const float* vertices, int32_t n, const PreciseTransform& t, const float start[4], Box& out, bool blocks) {
    Guard g;
    if (n < 0 || !inputs_ordinary(g, &t.row[0][0], 19) || !inputs_ordinary(g, start, 4)) return false;
    float mn[4], mx[4];
    for (int k = 0; k < 4; k++) {
        mn[k] = start[k];
        mx[k] = f32(bits(start[k]) ^ 0x80000000u);
    }
    // The four lanes of a vertex are one block (physics-loops.md 31): the rows and the starting bound are tested once (the
    // transform's 19 floats and the start are `in`-tested above), each vertex's three coordinates once, each product and sum
    // by the clean operations (the lanes' results are tested, the operands are clean), the FMIN / FMAX of clean operands
    // need no test. The block's one mask is tested at the end; when it is not empty the scalar loop below runs, and decides
    // (the block's rules, built with FZ set, are the Guard's: it gives up on exactly the values the Guard gives up on).
    if (blocks && n > 0) {
        Block bk(true);
        const F4 r0 = load4(t.row[0]), r1 = load4(t.row[1]), r2 = load4(t.row[2]);
        F4 vmn = load4(start), vmx = load4(mx);
        for (int32_t i = 0; i < n; i++) {
            const float* p = vertices + 3 * i;
            bk.chk(_mm_setr_ps(p[0], p[1], p[2], 0.0f), lanes(7));
            const F4 a = bk.mulc(r0, splat(p[0]));
            const F4 b = bk.mulc(r1, splat(p[1]));
            const F4 c = bk.mulc(r2, splat(p[2]));
            const F4 v = bk.addc(c, bk.addc(a, b));
            vmn = bk.minc(vmn, v);
            vmx = bk.maxc(vmx, v);
        }
        if (bk.ok()) {
            store4(mn, vmn);
            store4(mx, vmx);
            n = 0;
        }
    }
    for (int32_t i = 0; i < n; i++) {
        const float* p = vertices + 3 * i;
        const float x = g.in(p[0]), y = g.in(p[1]), z = g.in(p[2]);
        for (int k = 0; k < 4; k++) {
            const float a = g.mul(t.row[0][k], x);
            const float b = g.mul(t.row[1][k], y);
            const float c = g.mul(t.row[2][k], z);
            const float v = g.add(c, g.add(a, b));
            mn[k] = fmin(mn[k], v);
            mx[k] = fmax(mx[k], v);
        }
        if (!g.ok) return false;
    }
    double p[4], lo[4], hi[4];
    position(g, t, p);
    for (int k = 0; k < 4; k++) {
        lo[k] = g.add(p[k], (double)mn[k]);
        hi[k] = g.add(p[k], (double)mx[k]);
    }
    Box r;
    outward(g, lo, hi, r);
    if (!g.ok) return false;
    out = r;
    return true;
}

// 0x8174bb00
bool segment_box(const float v[6], const PreciseTransform& t, float radius, Box& out, bool blocks) {
    Guard g;
    g.in(radius);
    if (!inputs_ordinary(g, &t.row[0][0], 19) || !inputs_ordinary(g, v, 6)) return false;
    const float lo[4] = {t.lo[0], t.lo[1], t.lo[2], t.lo[2]};
    Box r;
    if (blocks) {   // the four lanes at once (see vertex_set_box): the inputs are tested above, every product and sum below
        Block bk(true);
        const F4 r0 = load4(t.row[0]), r1 = load4(t.row[1]), r2 = load4(t.row[2]), hi = load4(t.hi), lw = load4(lo);
        const F4 a = bk.mulc(r0, splat(v[0])), b = bk.mulc(r1, splat(v[1])), c0 = bk.mulc(r0, splat(v[3]));
        const F4 c1 = bk.mulc(r1, splat(v[4])), e = bk.mulc(r2, splat(v[2])), f = bk.mulc(r2, splat(v[5]));
        const F4 p0 = bk.addc(e, bk.addc(a, b)), q0 = bk.addc(bk.addc(c0, c1), f);
        const F4 p = bk.addc(hi, bk.addc(p0, lw)), q = bk.addc(hi, bk.addc(lw, q0));
        const F4 rad = splat(radius);
        const F4 mn = bk.subc(bk.minc(p, q), rad), mx = bk.addc(bk.maxc(p, q), rad);
        if (bk.ok()) {
            store4(r.min, mn);
            store4(r.max, mx);
            out = r;
            return true;
        }
    }
    for (int k = 0; k < 4; k++) {
        const float a = g.mul(t.row[0][k], v[0]);
        const float b = g.mul(t.row[1][k], v[1]);
        const float c0 = g.mul(t.row[0][k], v[3]);
        const float c1 = g.mul(t.row[1][k], v[4]);
        const float e = g.mul(t.row[2][k], v[2]);
        const float f = g.mul(t.row[2][k], v[5]);
        const float p0 = g.add(e, g.add(a, b));
        const float q0 = g.add(g.add(c0, c1), f);
        const float p = g.add(t.hi[k], g.add(p0, lo[k]));
        const float q = g.add(t.hi[k], g.add(lo[k], q0));
        r.min[k] = g.sub(fmin(p, q), radius);
        r.max[k] = g.add(fmax(p, q), radius);
    }
    if (!g.ok) return false;
    out = r;
    return true;
}

// 0x81a040bc, with 0x8170341c (the composition of the body's frame with A)
bool oriented_box_box(const PreciseTransform& a, const float q[4][4], float radius, const float gx[2], Box& out, bool blocks) {
    Guard g;
    g.in(radius);
    if (!inputs_ordinary(g, &a.row[0][0], 19) || !inputs_ordinary(g, &q[0][0], 16) || !inputs_ordinary(g, gx, 2))
        return false;
    // 0x8170341c: T = A composed with q (rows of q[3], q[2], q[1], q[0], each (A0 qx + A1 qy) + A2 qz), then the
    // precise translation: s = T3 + low, high' = high + s, low' = s - (high' - high).
    PreciseTransform tr;
    float t3[4];
    const float low[4] = {a.lo[0], a.lo[1], a.lo[2], a.lo[2]};
    bool composed = false;
    if (blocks) {   // the four lanes at once (see vertex_set_box); the inputs are tested above
        Block bk(true);
        const F4 r0 = load4(a.row[0]), r1 = load4(a.row[1]), r2 = load4(a.row[2]);
        F4 d[4];
        for (int r = 3; r >= 0; r--) {
            const F4 x = bk.mulc(r0, splat(q[r][0])), y = bk.mulc(r1, splat(q[r][1])), z = bk.mulc(r2, splat(q[r][2]));
            d[r] = bk.addc(z, bk.addc(x, y));
        }
        const F4 ah = load4(a.hi), s = bk.addc(d[3], load4(low)), h = bk.addc(ah, s);
        const F4 l = bk.subc(s, bk.subc(h, ah, lanes(7)), lanes(7));
        if (bk.ok()) {
            for (int r = 0; r < 3; r++) store4(tr.row[r], d[r]);
            store4(t3, d[3]);
            store4(tr.hi, h);
            alignas(16) float lv[4];
            store4(lv, l);
            for (int k = 0; k < 3; k++) tr.lo[k] = lv[k];
            composed = true;
        }
    }
    if (!composed) {
        for (int r = 3; r >= 0; r--) {
            float* d = r == 3 ? t3 : tr.row[r];
            for (int k = 0; k < 4; k++) {
                const float x = g.mul(a.row[0][k], q[r][0]);
                const float y = g.mul(a.row[1][k], q[r][1]);
                const float z = g.mul(a.row[2][k], q[r][2]);
                d[k] = g.add(z, g.add(x, y));
            }
        }
        float s[4];
        for (int k = 0; k < 4; k++) {
            s[k] = g.add(t3[k], low[k]);
            tr.hi[k] = g.add(a.hi[k], s[k]);
        }
        for (int k = 0; k < 3; k++) tr.lo[k] = g.sub(s[k], g.sub(tr.hi[k], a.hi[k]));
    }
    // 0x81a040bc: half extents e = (q0.w, q1.w, q2.w) + radius; the extents (C + |T0 ex|) + (|T1 ey| + |T2 ez|) with
    // C = (g0, g1, g0, g1); the box around the binary64 centre.
    const float ex = g.add(q[0][3], radius), ey = g.add(q[1][3], radius), ez = g.add(q[2][3], radius);
    const float cl[4] = {gx[0], gx[1], gx[0], gx[1]};
    float e[4];
    bool extents = false;
    if (blocks) {   // (the products of the rows by the half extents are never subnormal-tested twice: ex, ey, ez are the Guard's)
        Block bk(true);
        const F4 a1 = _mm_and_ps(bk.mulc(load4(tr.row[1]), splat(ey)), fb(_mm_set1_epi32(0x7fffffff)));
        const F4 a0 = _mm_and_ps(bk.mulc(load4(tr.row[0]), splat(ex)), fb(_mm_set1_epi32(0x7fffffff)));
        const F4 a2 = _mm_and_ps(bk.mulc(load4(tr.row[2]), splat(ez)), fb(_mm_set1_epi32(0x7fffffff)));
        const F4 ev = bk.addc(bk.addc(load4(cl), a0), bk.addc(a1, a2));
        if (bk.ok() && g.ok) {
            store4(e, ev);
            extents = true;
        }
    }
    if (!extents)
        for (int k = 0; k < 4; k++) {
            const float a1 = fabs_bits(g.mul(tr.row[1][k], ey));
            const float a0 = fabs_bits(g.mul(tr.row[0][k], ex));
            const float a2 = fabs_bits(g.mul(tr.row[2][k], ez));
            e[k] = g.add(g.add(cl[k], a0), g.add(a1, a2));
        }
    double p[4], lo[4], hi[4];
    position(g, tr, p);
    for (int k = 0; k < 4; k++) {
        lo[k] = g.sub(p[k], (double)e[k]);
        hi[k] = g.add(p[k], (double)e[k]);
    }
    Box r;
    outward(g, lo, hi, r);
    if (!g.ok) return false;
    out = r;
    return true;
}

// 0x80825860: the box (min, max) under the transform t. An empty box (a minimum above its maximum in lane 0, 1 or 2: the
// guest's compare, true lanes ORed) is returned as it is. Else: centre c = (min + max) G336p, half h = (max - min) G336p (p: the pair repeated),
// the rotated centre cl = row2 cz + (row0 cx + row1 cy), extents E = (G80p + |row0 hx|) + (|row1 hy| + |row2 hz|) lane
// by lane (hx, hy, hz the lanes 0, 1, 2), the binary64 centre (high + low) + cl, minus / plus E, rounded outward.
static bool box_under_transform(Guard& g, const PreciseTransform& t, const Box& bx, const float g80[2], const float g336[2],
                                Box& out) {
    if (bx.min[0] > bx.max[0] || bx.min[1] > bx.max[1] || bx.min[2] > bx.max[2]) {
        out = bx;
        return true;
    }
    if (!inputs_ordinary(g, &t.row[0][0], 12) || !inputs_ordinary(g, t.hi, 4) || !inputs_ordinary(g, t.lo, 3) ||
        !inputs_ordinary(g, g80, 2) || !inputs_ordinary(g, g336, 2))
        return false;
    float c[4], h[4];
    for (int k = 0; k < 4; k++) {
        const float s = g.add(bx.min[k], bx.max[k]);
        const float d = g.sub(bx.max[k], bx.min[k]);
        c[k] = g.mul(s, g336[k & 1]);
        h[k] = g.mul(d, g336[k & 1]);
    }
    float cl[4], e[4];
    for (int k = 0; k < 4; k++) {
        const float a1 = fabs_bits(g.mul(t.row[1][k], h[1]));
        const float a0 = fabs_bits(g.mul(t.row[0][k], h[0]));
        const float a2 = fabs_bits(g.mul(t.row[2][k], h[2]));
        const float x = g.mul(t.row[0][k], c[0]);
        const float y = g.mul(t.row[1][k], c[1]);
        const float z = g.mul(t.row[2][k], c[2]);
        e[k] = g.add(g.add(g80[k & 1], a0), g.add(a1, a2));
        cl[k] = g.add(z, g.add(x, y));
    }
    double p[4], lo[4], hi[4];
    position(g, t, p);
    for (int k = 0; k < 4; k++) {
        const double q = g.add(p[k], (double)cl[k]);
        lo[k] = g.sub(q, (double)e[k]);
        hi[k] = g.add(q, (double)e[k]);
    }
    Box r;
    outward(g, lo, hi, r);
    if (!g.ok) return false;
    out = r;
    return true;
}

// 0x81a011b0
bool table_shape_box(const float en[24], const PreciseTransform& t, const float g80[2], const float g336[2], Box& out) {
    Guard g;
    if (!inputs_ordinary(g, en, 24)) return false;
    Box bx;
    for (int i = 0; i < 3; i++) {
        const float* mn = en + 8 * i;       // entry + 32 i
        const float* mx = en + 8 * i + 4;   // entry + 32 i + 16
        bx.max[i] = fmax(fmax(mx[0], mx[1]), fmax(mx[2], mx[3]));
        bx.min[i] = fmin(fmin(mn[0], mn[1]), fmin(mn[2], mn[3]));
    }
    bx.max[3] = 0.0f;
    bx.min[3] = 0.0f;
    return box_under_transform(g, t, bx, g80, g336, out);
}

// 0x818556f0 (the body's rows in x21 are what its tail tests and the helper returns its box in the out pointer)
bool scaled_shape_box(const float s[6], uint16_t scale, const PreciseTransform& t, const float g80[2], const float g96[3],
                      const float g336[2], Box& out) {
    Guard g;
    if (!inputs_ordinary(g, s, 6) || !inputs_ordinary(g, g96, 3)) return false;
    const float half = f32((uint32_t)scale << 16);
    g.in(half);
    if (!g.ok) return false;
    Box bx;
    bx.min[0] = s[4], bx.min[1] = s[5], bx.min[2] = s[3], bx.min[3] = s[3];
    bx.max[0] = s[0], bx.max[1] = s[1], bx.max[2] = s[2], bx.max[3] = s[3];
    Box r;
    if (!box_under_transform(g, t, bx, g80, g336, r)) return false;
    float mn2[4], mx2[4], r2[4];
    for (int k = 0; k < 4; k++) {
        mn2[k] = g.mul(t.row[0][k], t.row[0][k]);   // (the tail reads the body's rows: 0x818556f0 keeps the transform in x21)
        mx2[k] = g.mul(t.row[1][k], t.row[1][k]);
        r2[k] = g.mul(t.row[2][k], t.row[2][k]);
    }
    const float m_lo = g.add(mn2[2], g.add(mn2[1], mn2[0]));
    const float m_hi = g.add(mx2[2], g.add(mx2[1], mx2[0]));
    const float row = g.add(g.add(r2[0], r2[1]), r2[2]);
    const float d0 = fabs_bits(g.sub(m_lo, g96[0])), d1 = fabs_bits(g.sub(m_hi, g96[1])), d2 = fabs_bits(g.sub(row, g96[2]));
    const float gap = f32(0x38d1b717u);
    if (!g.ok) return false;
    if (gap >= d0 && gap >= d1 && gap >= d2) {
        if (!inputs_ordinary(g, g336, 2)) return false;
        for (int k = 0; k < 4; k++) {
            const float c = g.mul(g.add(r.min[k], r.max[k]), g336[k & 1]);
            const float lo = g.sub(c, half), hi = g.add(c, half);
            r.min[k] = fmax(r.min[k], lo);
            r.max[k] = fmin(r.max[k], hi);
        }
        if (!g.ok) return false;
    }
    out = r;
    return true;
}

namespace {

// A guest vector register as four floats, and the operations of the sequence below on it (n lanes; the Arm 64-bit forms
// clear the upper half). Each operation goes through the Guard.
struct R {
    float f[4];
};

R mulv(Guard& g, const R& a, const R& b, int n) {
    R r{};
    for (int i = 0; i < n; i++) r.f[i] = g.mul(a.f[i], b.f[i]);
    return r;
}
R addv(Guard& g, const R& a, const R& b, int n) {
    R r{};
    for (int i = 0; i < n; i++) r.f[i] = g.add(a.f[i], b.f[i]);
    return r;
}
R subv(Guard& g, const R& a, const R& b, int n) {
    R r{};
    for (int i = 0; i < n; i++) r.f[i] = g.sub(a.f[i], b.f[i]);
    return r;
}
R mule(Guard& g, const R& a, float e, int n) {
    R r{};
    for (int i = 0; i < n; i++) r.f[i] = g.mul(a.f[i], e);
    return r;
}
// a scalar result: lane 0 only, the others cleared
R sc(float v) { return R{{v, 0.0f, 0.0f, 0.0f}}; }
// TBL with one table register: a byte of the index vector selects a byte of the data, 16 or more gives zero
R tbl(const R& data, const uint8_t idx[16]) {
    uint8_t d[16], o[16];
    std::memcpy(d, data.f, 16);
    for (int i = 0; i < 16; i++) o[i] = idx[i] < 16 ? d[idx[i]] : 0;
    R r;
    std::memcpy(r.f, o, 16);
    return r;
}
float flip(float a) { return f32(bits(a) ^ 0x80000000u); }
R neg(const R& a) { return R{{flip(a.f[0]), flip(a.f[1]), flip(a.f[2]), flip(a.f[3])}}; }

}   // namespace

// 0x817d8c90 up to the test of the body's flag +140 bit 3; the guest's register names are kept, in its order.
bool swept_transform(const SweptIn& s, PreciseTransform& out) {
    Guard g;
    // the values read
    R v0 = {{g.in(s.m120[0]), g.in(s.m120[1]), 0.0f, 0.0f}};
    R v4 = {{g.in(s.g1040[0]), g.in(s.g1040[1]), 0.0f, 0.0f}};
    R v5 = {{g.in(s.g1024[0]), g.in(s.g1024[1]), 0.0f, 0.0f}};
    R v7 = {{g.in(s.g1008[0]), g.in(s.g1008[1]), 0.0f, 0.0f}};
    R v2 = {{g.in(s.s64[0]), g.in(s.s64[1]), g.in(s.s64[2]), g.in(s.s64[3])}};
    R v3 = {{g.in(s.orient[0]), g.in(s.orient[1]), g.in(s.orient[2]), g.in(s.orient[3])}};
    const R g336 = {{g.in(s.g336[0]), g.in(s.g336[1]), s.g336[0], s.g336[1]}};
    const R g96 = {{g.in(s.g96[0]), g.in(s.g96[1]), 0.0f, 0.0f}};
    const R bo = {{g.in(s.body_orient[0]), g.in(s.body_orient[1]), g.in(s.body_orient[2]), g.in(s.body_orient[3])}};
    const R s72 = {{g.in(s.s72[0]), g.in(s.s72[1]), g.in(s.s72[2]), g.in(s.s72[3])}};
    const float cx = g.in(s.body_com[0]), cy = g.in(s.body_com[1]), cz = g.in(s.body_com[2]);
    for (int k = 0; k < 3; k++) g.in(s.com[k]);
    if (!g.ok) return false;
    R v1, v6;
    v0.f[2] = v0.f[0];
    v0.f[3] = v0.f[1];
    v2 = mulv(g, v2, v0, 4);
    v1 = mulv(g, v2, g336, 4);                      // the angular step per lane
    v2 = mulv(g, v1, v1, 4);
    {   // the sum of the first three squares, in lanes 0 and 1
        const float p = g.add(v2.f[0], v2.f[1]);
        v2 = addv(g, R{{v2.f[2], v2.f[2], 0.0f, 0.0f}}, R{{p, p, 0.0f, 0.0f}}, 2);
    }
    v4 = mulv(g, v4, v2, 2);
    v6 = R{{v3.f[2], v3.f[3], v3.f[0], v3.f[1]}};
    v4 = addv(g, v5, v4, 2);
    v5 = R{{v3.f[1], v6.f[0], 0.0f, 0.0f}};
    v6 = R{{v1.f[1], v1.f[2], v1.f[3], v1.f[0]}};
    v4 = mulv(g, v2, v4, 2);
    v5.f[2] = v3.f[0];
    v5.f[3] = v3.f[1];
    v4 = addv(g, v4, v7, 2);
    v6.f[2] = v1.f[0];
    v6.f[3] = v1.f[1];
    v7 = g96;
    v5 = mulv(g, v1, v5, 4);
    v2 = mulv(g, v2, v4, 2);
    v6 = mulv(g, v6, v3, 4);
    v2 = addv(g, v7, v2, 2);
    v4 = subv(g, v6, v5, 4);
    v6 = R{{v4.f[1], v4.f[2], v4.f[3], v4.f[0]}};
    v5 = mulv(g, v1, v3, 4);
    {
        const float p = g.add(v5.f[0], v5.f[1]);
        v7 = R{{p, p, 0.0f, 0.0f}};
    }
    v1 = mule(g, v1, v3.f[3], 4);
    v5 = R{{v5.f[2], v5.f[3], v5.f[0], v5.f[1]}};
    v6.f[2] = v4.f[0];
    v6.f[3] = v4.f[1];
    v4 = R{{v2.f[0], v2.f[1], v2.f[0], v2.f[1]}};
    v2 = mule(g, v2, v3.f[3], 2);
    v1 = addv(g, v1, v6, 4);
    v3 = mulv(g, v3, v4, 4);
    v4 = addv(g, v7, v5, 2);
    v1 = addv(g, v1, v3, 4);
    v2 = subv(g, v2, v4, 2);
    v1.f[3] = v2.f[0];
    v2 = mulv(g, v1, v1, 4);
    {   // the two pairwise adds, the square root of the four squares' sum, the division by it
        const float a = g.add(v2.f[0], v2.f[1]), b = g.add(v2.f[2], v2.f[3]);
        const float r = g.sqrt(g.add(a, b));
        v2 = R{{r, r, r, r}};
    }
    for (int k = 0; k < 4; k++) v1.f[k] = g.div(v1.f[k], v2.f[k]);
    // the product with the body's orientation, through the tables
    v2 = neg(bo);
    v2.f[3] = bo.f[3];
    v5 = tbl(v2, s.tbl[2]);
    v2 = tbl(v2, s.tbl[3]);
    v3 = tbl(v1, s.tbl[0]);
    v1 = tbl(v1, s.tbl[1]);
    v4 = mulv(g, v1, v2, 4);
    v6 = mulv(g, v3, v5, 4);
    v2 = mulv(g, v3, v2, 4);
    v1 = mulv(g, v1, v5, 4);
    v3 = subv(g, v4, v6, 4);
    v1 = addv(g, v1, v2, 4);
    v3 = tbl(v3, s.tbl[4]);
    v1 = subv(g, v3, v1, 4);                        // the new orientation
    // the rows from it (the sequence of 0x80168130), the position
    v2 = neg(v1);
    v4 = v2;
    v4.f[3] = v1.f[3];
    v3 = addv(g, v4, v4, 4);
    v4 = mulv(g, v2, v3, 4);
    v5 = mule(g, v3, v2.f[0], 4);
    v2 = mule(g, v3, v2.f[1], 4);
    v3 = mule(g, v3, v1.f[3], 4);
    const float one_zz = g.sub(1.0f, v4.f[2]);      // (the guest's v19)
    v6 = sc(v2.f[1]);
    v7 = sc(v5.f[1]);
    R v16 = sc(v3.f[2]);
    const float v21a = g.add(v7.f[0], v16.f[0]);
    const float v20 = v2.f[2];
    v1 = sc(g.sub(v7.f[0], v16.f[0]));
    v16 = R{{0.0f, 0.0f, 0.0f, 0.0f}};
    v4 = sc(v5.f[2]);
    const float v18 = v3.f[1];
    v2 = sc(g.sub(one_zz, v6.f[0]));
    v7 = sc(g.sub(one_zz, v5.f[0]));
    R v19 = tbl(s72, s.tbl[5]);
    v2.f[1] = v21a;
    v1.f[1] = v7.f[0];
    v7 = sc(g.add(v4.f[0], v18));
    v4 = sc(g.sub(v4.f[0], v18));
    v2.f[2] = v4.f[0];
    const float v4n = g.add(v20, v3.f[0]), v3n = g.sub(v20, v3.f[0]);
    v16.f[0] = g.narrow(s.com[0]);
    v19 = mulv(g, v0, v19, 4);
    v1.f[2] = v4n;
    v2.f[3] = v3n;
    v16.f[1] = g.narrow(s.com[1]);
    v1.f[3] = v7.f[0];
    v16.f[2] = g.narrow(s.com[2]);
    v0 = sc(v7.f[0]);
    v4 = mule(g, v1, cy, 4);
    v0.f[1] = v3n;
    v0.f[2] = g.sub(g.sub(1.0f, v5.f[0]), v6.f[0]);
    v6 = addv(g, v16, v19, 4);
    v3 = mule(g, v2, cx, 4);
    v5 = mule(g, v0, cz, 4);
    v3 = addv(g, v4, v3, 4);
    v4 = addv(g, v5, v3, 4);
    v3 = subv(g, v6, v4, 4);
    if (!g.ok) return false;
    std::memcpy(out.row[0], v2.f, 16);
    std::memcpy(out.row[1], v1.f, 16);
    std::memcpy(out.row[2], v0.f, 16);
    std::memcpy(out.hi, v3.f, 16);
    out.lo[0] = out.lo[1] = out.lo[2] = 0.0f;
    return true;
}

// 0x80ba6d80
bool affine_box(const float ce[6], const float m[4][4], Box& out) {
    Guard g;
    if (!inputs_ordinary(g, ce, 6) || !inputs_ordinary(g, &m[0][0], 16)) return false;
    Box r;
    for (int k = 0; k < 4; k++) {
        float c = g.mul(m[0][k], ce[0]);
        c = g.fma(c, m[1][k], ce[1]);
        c = g.fma(c, m[2][k], ce[2]);
        c = g.add(c, m[3][k]);
        float e = g.mul(fabs_bits(m[0][k]), ce[3]);
        e = g.add(e, g.mul(fabs_bits(m[1][k]), ce[4]));
        e = g.add(e, g.mul(fabs_bits(m[2][k]), ce[5]));
        r.min[k] = g.sub(c, e);
        r.max[k] = g.add(c, e);
    }
    if (!g.ok) return false;
    out = r;
    return true;
}

// 0x800a8400
bool model_sphere(const float (*s)[4], const uint16_t* bone, int n, const float (*palette)[4][4], const uint8_t stale[12],
                  SphereRecord& out) {
    const float kMinGap = f32(0x38d1b717u);   // (1e-4 as the guest builds it)
    Guard g;
    if (n < 1) return false;
    SphereRecord rec = out;
    for (int i = 0; i < n; i++) {
        const float (*m)[4] = palette[bone[i]];
        if (!inputs_ordinary(g, s[i], 4) || !inputs_ordinary(g, &m[0][0], 16)) return false;
        float ci[4];
        for (int k = 0; k < 4; k++) {
            float c = g.mul(m[0][k], s[i][0]);
            c = g.fma(c, m[1][k], s[i][1]);
            c = g.fma(c, m[2][k], s[i][2]);
            ci[k] = g.add(c, m[3][k]);
        }
        float len[3];
        for (int j = 0; j < 3; j++) {
            float sq[4];
            for (int k = 0; k < 4; k++) sq[k] = g.mul(m[j][k], m[j][k]);
            len[j] = g.sqrt(g.add(g.add(sq[2], sq[0]), g.add(sq[3], sq[1])));
        }
        float scale = len[0];
        if (scale < len[1]) scale = len[1];
        if (scale < len[2]) scale = len[2];
        const float ri = g.mul(s[i][3], scale);
        if (!g.ok) return false;
        if (i == 0) {
            for (int k = 0; k < 4; k++) rec.centre[k] = ci[k];
            rec.radius = ri;
            continue;
        }
        const float R = rec.radius;
        float d[4], dd[4];
        for (int k = 0; k < 4; k++) {
            d[k] = g.sub(ci[k], rec.centre[k]);
            dd[k] = g.mul(d[k], d[k]);
        }
        const float d2 = g.add(g.add(dd[2], dd[0]), g.add(dd[3], dd[1]));
        float gap = g.sub(ri, R);
        gap = g.mul(gap, gap);
        if (gap < kMinGap) gap = kMinGap;
        if (!g.ok) return false;
        if (d2 < gap) {   // one inside the other: the larger stays
            if (!(R > ri)) {
                for (int k = 0; k < 4; k++) rec.centre[k] = ci[k];
                rec.radius = ri;
                for (int k = 0; k < 12; k++) rec.tail[k] = stale[k];
            }
            continue;
        }
        const float dist = g.sqrt(d2);
        const float q = g.mul(d2, g.div(1.0f, dist));
        const float grown = g.mul(g.add(q, g.add(ri, R)), 0.5f);
        const float t = g.div(g.sub(grown, R), q);
        rec.radius = grown;
        for (int k = 0; k < 4; k++) rec.centre[k] = g.add(rec.centre[k], g.mul(d[k], t));
        if (!g.ok) return false;
    }
    out = rec;
    return true;
}

}   // namespace hl::math
