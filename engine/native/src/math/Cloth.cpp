// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: Havok Cloth's constraint loops (hl/math/Cloth.h). Each line is one guest operation in the
// guest's order, operands in the guest's order; lanes the guest computes but never uses are left out.
#include "hl/math/Cloth.h"

#include <cstring>
#include <vector>

#include "hl/math/Exact.h"
#include "hl/math/Ops.h"
#include "hl/math/Vec.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {

struct V4 {
    float v[4];
};
V4 load(const float* p, uint32_t i) {
    V4 r;
    std::memcpy(r.v, p + 4 * (size_t)i, 16);
    return r;
}
float field(const uint8_t* p, size_t off) {
    float f;
    std::memcpy(&f, p + off, 4);
    return f;
}

// 1 / sqrt(L) as the guest takes it: the estimate refined by one step, or 0 when L is not above the largest subnormal
template <class G> float inv_sqrt(G& g, float l) {
    if (!g.above_subnormal(l)) return 0.0f;
    const float r = g.rsqrte(l);
    return g.mul(r, g.rsqrts(l, g.mul(r, r)));
}

// (the undo log: every particle a pass wrote, with its bytes before, put back in reverse order on a decline)
struct Undo {
    uint32_t index;
    V4 before;
};
thread_local std::vector<Undo> undo_log;

// A pass in four-lane blocks (hl/math/Vec.h, NaN lanes carried: the cloths' particles keep a quiet NaN in their fourth
// lane); when its mask is not empty, every particle written put back and the pass made again with the exact operations
// (when the caller gave them; else false)
template <class V, class F> bool run_pass(float* P, const ExactHost* slow, V&& vec, F&& pass) {
    undo_log.clear();
    Block b(slow && slow->fz, true);
    if (vec(b)) return true;
    for (size_t i = undo_log.size(); i-- > 0;) std::memcpy(P + 4 * (size_t)undo_log[i].index, undo_log[i].before.v, 16);
    if (!slow) return false;
    undo_log.clear();
    Slow s{slow};
    pass(s);
    return true;
}

const M4 kL1 = lanes(1), kL2 = lanes(3), kL3 = lanes(7), kL4 = lanes(15);
inline F4 rot(F4 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 0, 2, 1)); }   // (v1, v2, v0, v3)
inline F4 pair(float x, float y) { return _mm_setr_ps(x, y, x, y); }
inline void vstore(float* P, uint32_t i, F4 x) {
    undo_log.push_back({i, load(P, i)});
    store4(P + 4 * (size_t)i, x);
}
// 1 / sqrt(L) in lane 0 (L broadcast: every lane equal, so one lookup of the estimate): the estimate refined by one step where L is above the largest subnormal, else 0
F4 vinv_sqrt(Block& b, F4 l) {
    const M4 above = _mm_and_si128(b.above_subnormal(l, kL1), kL1);
    const F4 r = b.rsqrte_b(l, above);
    const F4 inv = b.mul(r, b.rsqrts(l, b.mul(r, r, above), above), above);
    return select(_mm_shuffle_epi32(above, 0), inv, _mm_setzero_ps());
}

// bend's pass in blocks (the scalar pass below says each operation; the lanes here are the guest's own)
bool bend_vec(Block& b, const BendArgs& a) {
    float* P = a.particles;
    const F4 thr = pair(a.threshold[0], a.threshold[1]), C = pair(a.c[0], a.c[1]), g50 = pair(a.g50[0], a.g50[1]);
    const F4 k = splat(a.k);
    for (int32_t n = 0; n < a.count; n++) {
        const uint8_t* rec = a.constraints + 32 * (size_t)n;
        uint16_t ix[4];
        std::memcpy(ix, rec + 24, 8);
        F4 r[6];
        for (int j = 0; j < 6; j++) r[j] = splat(field(rec, 4 * j));
        const F4 pa = load4(P + 4 * (size_t)ix[0]), pb = load4(P + 4 * (size_t)ix[1]);
        const F4 pc = load4(P + 4 * (size_t)ix[2]), pd = load4(P + 4 * (size_t)ix[3]);
        const F4 e1 = b.sub(pa, pc, kL3), e2 = b.sub(pd, pc, kL3), e3 = b.sub(pb, pc, kL3);
        const F4 nn = b.sub(b.mul(e2, rot(e1), kL3), b.mul(e1, rot(e2), kL3), kL3);
        const F4 mm = b.sub(b.mul(e3, rot(e2), kL3), b.mul(e2, rot(e3), kL3), kL3);
        const F4 sn = b.mul(nn, nn, kL3), sm = b.mul(mm, mm, kL3);
        const F4 l1 = b.add(b.add(bcast<1>(sn), bcast<2>(sn), kL1), bcast<0>(sn), kL1);
        const F4 l2 = b.add(bcast<0>(sm), b.add(bcast<1>(sm), bcast<2>(sm), kL1), kL1);
        const F4 i1 = vinv_sqrt(b, l1), i2 = vinv_sqrt(b, l2);
        const F4 len1 = b.mul(l1, i1, kL1), len2 = b.mul(l2, i2, kL1);
        const F4 nr = _mm_blend_ps(rot(nn), _mm_setzero_ps(), 8), mr = _mm_blend_ps(rot(mm), _mm_setzero_ps(), 8);
        const F4 sv = b.add(b.mul(nr, i1, kL4), b.mul(mr, i2, kL4), kL4);
        const F4 ss = b.mul(sv, sv, kL3);
        const F4 i3 = vinv_sqrt(b, b.add(b.add(bcast<0>(ss), bcast<1>(ss), kL1), bcast<2>(ss), kL1));
        const F4 nh = b.mul(sv, i3, kL4);
        const F4 se = b.mul(e2, e2, kL3);
        const F4 le = b.add(bcast<2>(se), b.add(bcast<0>(se), bcast<1>(se), kL1), kL1);
        const F4 prod = b.mul(len1, len2, kL1);
        const F4 q = (bits(lane0(le)) & 0x7f800000u) ? b.div(C, le, kL2) : _mm_setzero_ps();
        const F4 q2 = b.mul(bcast<0>(prod), q, kL2);
        const F4 t = b.mul(q2, r[5], kL2);
        const F4 kk = bcast<0>(b.mul(r[4], k, kL1));
        const F4 sel = select(b.gt(b.mul(t, t, kL2), thr, kL2), g50, kk);
        const F4 bv = b.add(b.add(b.add(b.mul(pa, r[0]), b.mul(pb, r[1])), b.mul(pc, r[2])), b.mul(pd, r[3]));
        const F4 D = b.add(b.mul(b.mul(nh, q2), r[5]), bv);
        const F4 wa = splat(field(a.data, 16 * (size_t)ix[0] + 4)), wb = splat(field(a.data, 16 * (size_t)ix[1] + 4));
        const F4 wc = splat(field(a.data, 16 * (size_t)ix[2] + 4)), wd = splat(field(a.data, 16 * (size_t)ix[3] + 4));
        const F4 ca = b.mul(b.mul(r[0], sel, kL2), wa, kL2), cb = b.mul(b.mul(sel, r[1], kL2), wb, kL2);
        const F4 cc = b.mul(b.mul(sel, r[2], kL2), wc, kL2), cd = b.mul(b.mul(sel, r[3], kL2), wd, kL2);
        vstore(P, ix[0], b.add(pa, b.mul(ca, D)));
        vstore(P, ix[1], b.add(load4(P + 4 * (size_t)ix[1]), b.mul(D, cb)));
        vstore(P, ix[2], b.add(load4(P + 4 * (size_t)ix[2]), b.mul(D, cc)));
        vstore(P, ix[3], b.add(b.mul(D, cd), load4(P + 4 * (size_t)ix[3])));
    }
    return b.ok();
}

bool link_vec(Block& b, const LinkArgs& a) {
    float* P = a.particles;
    const F4 k = splat(a.k);
    for (int32_t n = 0; n < a.count; n++) {
        const uint8_t* rec = a.constraints + 12 * (size_t)n;
        uint16_t ix[2];
        std::memcpy(ix, rec, 4);
        const F4 pb = load4(P + 4 * (size_t)ix[1]), pa = load4(P + 4 * (size_t)ix[0]);
        const F4 d = b.sub(pb, pa);
        const F4 sq = b.mul(d, d, kL3);
        const F4 l2 = b.add(b.add(bcast<0>(sq), bcast<1>(sq), kL1), bcast<2>(sq), kL1);
        const F4 inv = vinv_sqrt(b, l2);
        const F4 len = b.mul(l2, inv, kL1);
        const F4 t = bcast<0>(b.mul(b.mul(b.sub(len, splat(field(rec, 4)), kL1), splat(field(rec, 8)), kL1), k, kL1));
        const F4 dn = b.mul(b.mul(d, inv), t);
        vstore(P, ix[0], b.add(pa, b.mul(dn, splat(field(a.data, 16 * (size_t)ix[0] + 4)))));
        vstore(P, ix[1], b.sub(load4(P + 4 * (size_t)ix[1]), b.mul(dn, splat(field(a.data, 16 * (size_t)ix[1] + 4)))));
    }
    return b.ok();
}

bool bendlink_vec(Block& b, const BendLinkArgs& a) {
    float* P = a.particles;
    const F4 k = splat(a.k), g50 = pair(a.g50[0], a.g50[1]);
    for (int32_t n = 0; n < a.count; n++) {
        const uint8_t* rec = a.constraints + 20 * (size_t)n;
        uint16_t ix[2];
        std::memcpy(ix, rec, 4);
        const F4 pb = load4(P + 4 * (size_t)ix[1]), pa = load4(P + 4 * (size_t)ix[0]);
        const F4 d = b.sub(pb, pa);
        const F4 sq = b.mul(d, d, kL3);
        const F4 l2 = b.add(b.add(bcast<0>(sq), bcast<1>(sq), kL1), bcast<2>(sq), kL1);
        const F4 inv = vinv_sqrt(b, l2);
        const F4 len = b.mul(l2, inv, kL1);
        const F4 dn0 = b.mul(d, inv);
        const F4 lo = b.max(g50, b.sub(splat(field(rec, 4)), len, kL2), kL2);
        const F4 hi = b.max(g50, b.sub(len, splat(field(rec, 8)), kL2), kL2);
        const F4 t = b.mul(b.sub(b.mul(hi, splat(field(rec, 16)), kL2), b.mul(lo, splat(field(rec, 12)), kL2), kL2), k, kL2);
        const F4 dn = b.mul(dn0, t);
        vstore(P, ix[0], b.add(pa, b.mul(dn, splat(field(a.data, 16 * (size_t)ix[0] + 4)))));
        vstore(P, ix[1], b.sub(load4(P + 4 * (size_t)ix[1]), b.mul(dn, splat(field(a.data, 16 * (size_t)ix[1] + 4)))));
    }
    return b.ok();
}

bool range_vec(Block& b, const RangeArgs& a) {
    float* P = a.particles;
    const F4 k = splat(lane0(b.mul(splat(a.k0), splat(a.k1), kL1)));
    const F4 g50 = pair(a.g50[0], a.g50[1]), bias = load4(a.bias);
    const F4 m0 = load4(a.m), m1 = load4(a.m + 4), m2 = load4(a.m + 8), m3 = load4(a.m + 12);
    F4 r_scale = _mm_setzero_ps();
    if (a.scaled) {   // (FCMP with zero, FCSEL on "less than": a negative s gives +0; NaN stays)
        const F4 s = splat(a.s);
        b.gt(_mm_setzero_ps(), s, kL1);   // (under FZ a subnormal s gives up)
        r_scale = a.s < 0.0f ? _mm_setzero_ps() : s;
    }
    const size_t size = a.weighted ? 20 : 16;
    for (int32_t n = 0; n < a.count; n++) {
        const uint8_t* rec = a.constraints + size * (size_t)n;
        uint16_t ix[2];
        std::memcpy(ix, rec, 4);
        const F4 an = load4((const float*)(a.anchors + (size_t)a.stride * ix[1]));
        const F4 w = b.add(b.add(b.add(m3, b.mul(m0, bcast<0>(an))), b.mul(m1, bcast<1>(an))), b.mul(m2, bcast<2>(an)));
        const F4 p = load4(P + 4 * (size_t)ix[0]);
        const F4 d = b.add(bias, b.sub(p, w));
        const F4 sq = b.mul(d, d, kL3);
        const F4 l2 = b.add(b.add(bcast<0>(sq), bcast<1>(sq), kL1), bcast<2>(sq), kL1);
        const F4 inv = vinv_sqrt(b, l2);
        const F4 len = b.mul(l2, inv, kL1);
        F4 r = splat(field(rec, 4));
        if (a.scaled) r = b.mul(r_scale, r, kL1);
        const F4 kk = a.weighted ? b.mul(k, splat(field(rec, 16)), kL1) : k;
        const F4 t = b.min(b.mul(b.sub(bcast<0>(r), len, kL2), bcast<0>(kk), kL2), g50, kL2);
        vstore(P, ix[0], b.add(p, b.mul(b.mul(d, inv), t)));
    }
    return b.ok();
}

bool stretch_vec(Block& b, const StretchArgs& a) {
    float* P = a.particles;
    const F4 k = splat(a.k), zero = _mm_setzero_ps();
    for (int32_t n = 0; n < a.count; n++) {
        const uint8_t* rec = a.constraints + 12 * (size_t)n;
        uint16_t ix[2];
        std::memcpy(ix, rec, 4);
        const F4 pb = load4(P + 4 * (size_t)ix[1]), pa = load4(P + 4 * (size_t)ix[0]);
        const F4 d = b.sub(pb, pa);
        const F4 sq = b.mul(d, d, kL3);
        const F4 l2 = b.add(b.add(bcast<0>(sq), bcast<1>(sq), kL1), bcast<2>(sq), kL1);
        const F4 inv = vinv_sqrt(b, l2);
        const F4 len = b.mul(l2, inv, kL1);
        const F4 t0 = b.min(b.sub(splat(field(rec, 4)), len, kL1), zero, kL1);
        const F4 dn0 = b.mul(d, inv);
        const F4 t = bcast<0>(b.mul(b.mul(splat(field(rec, 8)), t0, kL1), k, kL1));
        vstore(P, ix[1], b.add(pb, b.mul(dn0, t)));
    }
    return b.ok();
}

// (the guest's cross product: (a b_r - b a_r) with r = (1, 2, 0) by lane, its lanes then rotated, the fourth lane 0)
inline F4 cross(Block& b, F4 x, F4 y) {
    const F4 raw = b.sub(b.mul(x, rot(y), kL3), b.mul(y, rot(x), kL3), kL3);
    return _mm_blend_ps(rot(raw), _mm_setzero_ps(), 8);
}
// R applied to (a, b, n, c): c R.w + ((a R.x + b R.y) + n R.z)
inline F4 apply(Block& b, F4 r, F4 x, F4 y, F4 z, F4 c) {
    return b.add(b.mul(c, bcast<3>(r), kL3),
                 b.add(b.add(b.mul(x, bcast<0>(r), kL3), b.mul(y, bcast<1>(r), kL3), kL3), b.mul(z, bcast<2>(r), kL3), kL3), kL3);
}
// 1 / |v| (lanes 0 to 2) by the guest's sum: (x² + y²) + z², or z² + (x² + y²) when z_first
inline F4 inv_len(Block& b, F4 v, bool z_first) {
    const F4 sq = b.mul(v, v, kL3);
    const F4 xy = b.add(bcast<0>(sq), bcast<1>(sq), kL1);
    return vinv_sqrt(b, z_first ? b.add(bcast<2>(sq), xy, kL1) : b.add(xy, bcast<2>(sq), kL1));
}
bool bone_vec(Block& b, const BoneDeformArgs& a, std::vector<uint8_t>& undo) {
    const F4 third = load4(a.third);
    const float* P = a.particles;
    for (int32_t n = 0; n < a.count; n++) {
        const uint32_t e = a.entries[n];
        uint16_t ix[3];
        std::memcpy(ix, a.tri + (e >> 16), 6);
        const F4 p0 = load4(P + 4 * (size_t)ix[0]), p1 = load4(P + 4 * (size_t)ix[1]), p2 = load4(P + 4 * (size_t)ix[2]);
        const F4 cc = b.mul(b.add(b.add(p0, p1, kL3), p2, kL3), third, kL3);
        const F4 ea = b.sub(p0, cc, kL3), eb = b.sub(p1, cc, kL3);
        const F4 nn = cross(b, ea, eb);
        const F4 z = _mm_setzero_ps();
        const F4 a0 = _mm_blend_ps(ea, z, 8), b0 = _mm_blend_ps(eb, z, 8);
        const F4 c1 = _mm_blend_ps(cc, splat(a.one), 8);
        const uint8_t* rec = a.records + 64 * (size_t)n;
        const F4 U = apply(b, load4((const float*)rec), a0, b0, nn, c1);
        const F4 V = apply(b, load4((const float*)(rec + 32)), a0, b0, nn, c1);
        const F4 X = cross(b, V, U);
        const F4 iV = inv_len(b, V, false);
        const F4 iX = inv_len(b, X, true);
        const F4 Y = _mm_blend_ps(rot(b.sub(b.mul(rot(V), X, kL3), b.mul(V, rot(X), kL3), kL3)), _mm_setzero_ps(), 8);
        const F4 iY = inv_len(b, Y, true);
        const F4 pos = apply(b, load4((const float*)(rec + 48)), a0, b0, nn, c1);
        uint8_t* o = a.out + (e & 0xffffu);
        const size_t at = undo.size();
        undo.resize(at + 72);
        std::memcpy(undo.data() + at, &o, 8);
        std::memcpy(undo.data() + at + 8, o, 64);
        store4((float*)o, _mm_blend_ps(b.mul(Y, iY, kL3), z, 8));
        store4((float*)(o + 16), _mm_blend_ps(b.mul(X, iX, kL3), z, 8));
        store4((float*)(o + 32), _mm_blend_ps(b.mul(V, iV, kL3), z, 8));
        store4((float*)(o + 48), _mm_blend_ps(pos, splat(a.one), 8));
    }
    return b.ok();
}

bool box_vec(Block& b, const ClothBoxArgs& a, float out[6][4]) {
    const F4 big = load4(a.big), neg = _mm_xor_ps(big, _mm_set1_ps(-0.0f));
    F4 bx[6] = {big, neg, big, neg, big, neg};
    const F4 half = splat(0.5f), three_halves = splat(1.5f);
    for (int32_t i = 0; i < a.count; i++) {
        const F4 p = load4(a.p + 4 * (size_t)i);
        const uint32_t w = a.words[i];
        if (w != 0 || !(_mm_movemask_ps(fb(b.eqz(splat(field(a.data, 16 * (size_t)i + 4)), kL1))) & 1)) {
            const F4 q = load4(a.q + 4 * (size_t)i);
            const F4 d = b.sub(p, q);
            const F4 h = b.add(q, b.mul(d, half)), t = b.add(q, b.mul(d, three_halves));
            bx[2] = b.min(b.min(bx[2], h), t);
            bx[3] = b.max(b.max(bx[3], h), t);
            if (w & 0x80000000u) {
                bx[4] = b.min(b.min(bx[4], h), t);
                bx[5] = b.max(b.max(bx[5], h), t);
            }
        }
        bx[0] = b.min(bx[0], p);
        bx[1] = b.max(bx[1], p);
    }
    const F4 r = splat(a.r);
    bx[3] = b.add(bx[3], r);
    bx[2] = b.sub(bx[2], r);
    bx[5] = b.add(bx[5], r);
    bx[4] = b.sub(bx[4], r);
    if (!b.ok()) return false;
    for (int k = 0; k < 6; k++) store4(out[k], bx[k]);
    return true;
}

template <class G> bool bend_pass(G& g, const BendArgs& a) {
    float* P = a.particles;
    auto store = [&](uint32_t i, const V4& x) {
        undo_log.push_back({i, load(P, i)});
        std::memcpy(P + 4 * (size_t)i, x.v, 16);
    };
    const float thr[2] = {g.in(a.threshold[0]), g.in(a.threshold[1])};
    const float k = g.in(a.k), C[2] = {g.in(a.c[0]), g.in(a.c[1])}, g50[2] = {g.in(a.g50[0]), g.in(a.g50[1])};
    for (int32_t n = 0; n < a.count && g.ok; n++) {
        const uint8_t* rec = a.constraints + 32 * (size_t)n;
        uint16_t ix[4];
        std::memcpy(ix, rec + 24, 8);
        const uint32_t ia = ix[0], ib = ix[1], ic = ix[2], id = ix[3];
        V4 pa = load(P, ia), pc = load(P, ic), pd = load(P, id), pb = load(P, ib);
        for (int l = 0; l < 4; l++) {
            g.in(pa.v[l]), g.in(pb.v[l]), g.in(pc.v[l]), g.in(pd.v[l]);
        }
        float r[6];
        for (int j = 0; j < 6; j++) r[j] = g.in(field(rec, 4 * j));
        // the two triangles' normals (lanes as the guest's rotated vectors: x of the first is lane 2)
        float e1[3], e2[4], e3[3];
        for (int l = 0; l < 3; l++) {
            e1[l] = g.sub(pa.v[l], pc.v[l]);
            e3[l] = g.sub(pb.v[l], pc.v[l]);
        }
        for (int l = 0; l < 4; l++) e2[l] = g.sub(pd.v[l], pc.v[l]);
        static constexpr int rot[3] = {1, 2, 0};
        float nn[3], mm[3];   // n_l = e2_l e1_rot(l) - e1_l e2_rot(l); m_l = e3_l e2_rot(l) - e2_l e3_rot(l)
        for (int l = 0; l < 3; l++) {
            nn[l] = g.sub(g.mul(e2[l], e1[rot[l]]), g.mul(e1[l], e2[rot[l]]));
            mm[l] = g.sub(g.mul(e3[l], e2[rot[l]]), g.mul(e2[l], e3[rot[l]]));
        }
        const float l1 = g.add(g.add(g.mul(nn[1], nn[1]), g.mul(nn[2], nn[2])), g.mul(nn[0], nn[0]));
        const float inv1 = inv_sqrt(g, l1);
        const float l2 = g.add(g.mul(mm[0], mm[0]), g.add(g.mul(mm[1], mm[1]), g.mul(mm[2], mm[2])));
        const float inv2 = inv_sqrt(g, l2);
        const float len1 = g.mul(l1, inv1), len2 = g.mul(l2, inv2);
        // the normals' sum, (n1, n2, n0) and (m1, m2, m0) scaled, then made unit
        float s[3];
        for (int l = 0; l < 3; l++) s[l] = g.add(g.mul(nn[rot[l]], inv1), g.mul(mm[rot[l]], inv2));
        const float ls = g.add(g.add(g.mul(s[0], s[0]), g.mul(s[1], s[1])), g.mul(s[2], s[2]));
        const float inv3 = inv_sqrt(g, ls);
        float nh[4];
        for (int l = 0; l < 3; l++) nh[l] = g.mul(s[l], inv3);
        nh[3] = g.mul(g.add(g.mul(0.0f, inv1), g.mul(0.0f, inv2)), inv3);   // (the guest's zero lanes, scaled too)
        // the shared edge's square length, the target factor
        const float le = g.add(g.mul(e2[2], e2[2]), g.add(g.mul(e2[0], e2[0]), g.mul(e2[1], e2[1])));
        const float prod = g.mul(len1, len2);
        float q2[2], sel[2];
        const float kk = g.mul(r[4], k);
        for (int j = 0; j < 2; j++) {
            const float q = (bits(le) & 0x7f800000u) ? g.div(C[j], le) : 0.0f;
            q2[j] = g.mul(prod, q);
            const float t = g.mul(q2[j], r[5]);
            sel[j] = g.gt(g.mul(t, t), thr[j]) ? g50[j] : kk;
        }
        // the bend vector D and the four moves
        float D[4];
        for (int l = 0; l < 4; l++) {
            const float pw = g.add(g.mul(pa.v[l], r[0]), g.mul(pb.v[l], r[1]));
            const float bv = g.add(g.add(pw, g.mul(pc.v[l], r[2])), g.mul(pd.v[l], r[3]));
            D[l] = g.add(g.mul(g.mul(nh[l], q2[l & 1]), r[5]), bv);
        }
        const float wa = g.in(field(a.data, 16 * (size_t)ia + 4)), wb = g.in(field(a.data, 16 * (size_t)ib + 4));
        const float wc = g.in(field(a.data, 16 * (size_t)ic + 4)), wd = g.in(field(a.data, 16 * (size_t)id + 4));
        float ca[2], cb[2], cc[2], cd[2];
        for (int j = 0; j < 2; j++) {
            ca[j] = g.mul(g.mul(r[0], sel[j]), wa);
            cb[j] = g.mul(g.mul(sel[j], r[1]), wb);
            cc[j] = g.mul(g.mul(sel[j], r[2]), wc);
            cd[j] = g.mul(g.mul(sel[j], r[3]), wd);
        }
        if (!g.ok) break;
        V4 x;
        for (int l = 0; l < 4; l++) x.v[l] = g.add(pa.v[l], g.mul(ca[l & 1], D[l]));
        if (!g.ok) break;
        store(ia, x);
        V4 y = load(P, ib);
        for (int l = 0; l < 4; l++) x.v[l] = g.add(g.in(y.v[l]), g.mul(D[l], cb[l & 1]));
        if (!g.ok) break;
        store(ib, x);
        y = load(P, ic);
        for (int l = 0; l < 4; l++) x.v[l] = g.add(g.in(y.v[l]), g.mul(D[l], cc[l & 1]));
        if (!g.ok) break;
        store(ic, x);
        y = load(P, id);
        for (int l = 0; l < 4; l++) x.v[l] = g.add(g.mul(D[l], cd[l & 1]), g.in(y.v[l]));
        if (!g.ok) break;
        store(id, x);
    }
    return g.ok;
}

// 0x81c86720's loop: one pass of the standard link constraints (12 bytes each: the two particles' 16-bit indices a, b,
// the rest length at +4, the constraint's weight at +8), in order
template <class G> bool link_pass(G& g, const LinkArgs& a) {
    float* P = a.particles;
    auto store = [&](uint32_t i, const V4& x) {
        undo_log.push_back({i, load(P, i)});
        std::memcpy(P + 4 * (size_t)i, x.v, 16);
    };
    const float k = g.in(a.k);
    for (int32_t n = 0; n < a.count && g.ok; n++) {
        const uint8_t* rec = a.constraints + 12 * (size_t)n;
        uint16_t ix[2];
        std::memcpy(ix, rec, 4);
        const uint32_t ia = ix[0], ib = ix[1];
        const V4 pb = load(P, ib), pa = load(P, ia);
        float d[4];
        for (int l = 0; l < 4; l++) d[l] = g.sub(g.in(pb.v[l]), g.in(pa.v[l]));
        const float l2 = g.add(g.add(g.mul(d[0], d[0]), g.mul(d[1], d[1])), g.mul(d[2], d[2]));
        const float inv = inv_sqrt(g, l2);
        const float len = g.mul(l2, inv);
        const float wa = g.in(field(a.data, 16 * (size_t)ia + 4)), wb = g.in(field(a.data, 16 * (size_t)ib + 4));
        const float t = g.mul(g.mul(g.sub(len, g.in(field(rec, 4))), g.in(field(rec, 8))), k);
        V4 x;
        float dn[4];
        for (int l = 0; l < 4; l++) dn[l] = g.mul(g.mul(d[l], inv), t);
        for (int l = 0; l < 4; l++) x.v[l] = g.add(pa.v[l], g.mul(dn[l], wa));
        if (!g.ok) break;
        store(ia, x);
        const V4 y = load(P, ib);
        for (int l = 0; l < 4; l++) x.v[l] = g.sub(g.in(y.v[l]), g.mul(dn[l], wb));
        if (!g.ok) break;
        store(ib, x);
    }
    return g.ok;
}

// 0x81c7d2e0's loop: one pass of the bend link constraints (20 bytes each), in order; the excesses below the shortest
// and above the longest length floored by g50 (by pair lane), weighted, their difference the stiffness's share
template <class G> bool bendlink_pass(G& g, const BendLinkArgs& a) {
    float* P = a.particles;
    auto store = [&](uint32_t i, const V4& x) {
        undo_log.push_back({i, load(P, i)});
        std::memcpy(P + 4 * (size_t)i, x.v, 16);
    };
    const float k = g.in(a.k);
    for (int32_t n = 0; n < a.count && g.ok; n++) {
        const uint8_t* rec = a.constraints + 20 * (size_t)n;
        uint16_t ix[2];
        std::memcpy(ix, rec, 4);
        const uint32_t ia = ix[0], ib = ix[1];
        const V4 pb = load(P, ib), pa = load(P, ia);
        float d[4];
        for (int l = 0; l < 4; l++) d[l] = g.sub(g.in(pb.v[l]), g.in(pa.v[l]));
        const float l2 = g.add(g.add(g.mul(d[0], d[0]), g.mul(d[1], d[1])), g.mul(d[2], d[2]));
        const float inv = inv_sqrt(g, l2);
        const float len = g.mul(l2, inv);
        float dn[4];
        for (int l = 0; l < 4; l++) dn[l] = g.mul(d[l], inv);
        float t[2];
        for (int j = 0; j < 2; j++) {
            const float lo = g.max(g.in(a.g50[j]), g.sub(g.in(field(rec, 4)), len));
            const float hi = g.max(g.in(a.g50[j]), g.sub(len, g.in(field(rec, 8))));
            t[j] = g.mul(g.sub(g.mul(hi, g.in(field(rec, 16))), g.mul(lo, g.in(field(rec, 12)))), k);
        }
        for (int l = 0; l < 4; l++) dn[l] = g.mul(dn[l], t[l & 1]);
        const float wa = g.in(field(a.data, 16 * (size_t)ia + 4)), wb = g.in(field(a.data, 16 * (size_t)ib + 4));
        V4 x;
        for (int l = 0; l < 4; l++) x.v[l] = g.add(pa.v[l], g.mul(dn[l], wa));
        if (!g.ok) break;
        store(ia, x);
        const V4 y = load(P, ib);
        for (int l = 0; l < 4; l++) x.v[l] = g.sub(g.in(y.v[l]), g.mul(dn[l], wb));
        if (!g.ok) break;
        store(ib, x);
    }
    return g.ok;
}

// 0x81c7bd00: one pass of the local range constraints (RangeArgs), in order
template <class G> bool range_pass(G& g, const RangeArgs& a) {
    float* P = a.particles;
    const float k = g.mul(g.in(a.k0), g.in(a.k1));
    float rs = 0.0f;
    if (a.scaled) rs = g.gt(0.0f, a.s) ? 0.0f : g.in(a.s);
    const size_t size = a.weighted ? 20 : 16;
    for (int32_t n = 0; n < a.count && g.ok; n++) {
        const uint8_t* rec = a.constraints + size * (size_t)n;
        uint16_t ix[2];
        std::memcpy(ix, rec, 4);
        const uint32_t ia = ix[0];
        float an[4];
        std::memcpy(an, a.anchors + (size_t)a.stride * ix[1], 16);
        const V4 p = load(P, ia);
        float d[4];
        for (int l = 0; l < 4; l++) {
            const float w = g.add(g.add(g.add(g.in(a.m[12 + l]), g.mul(g.in(a.m[l]), g.in(an[0]))), g.mul(g.in(a.m[4 + l]), g.in(an[1]))),
                                  g.mul(g.in(a.m[8 + l]), g.in(an[2])));
            d[l] = g.add(g.in(a.bias[l]), g.sub(g.in(p.v[l]), w));
        }
        const float l2 = g.add(g.add(g.mul(d[0], d[0]), g.mul(d[1], d[1])), g.mul(d[2], d[2]));
        const float inv = inv_sqrt(g, l2);
        const float len = g.mul(l2, inv);
        float r = g.in(field(rec, 4));
        if (a.scaled) r = g.mul(rs, r);
        const float kk = a.weighted ? g.mul(k, g.in(field(rec, 16))) : k;
        float t[2];
        for (int j = 0; j < 2; j++) t[j] = g.min(g.mul(g.sub(r, len), kk), g.in(a.g50[j]));
        V4 x;
        for (int l = 0; l < 4; l++) x.v[l] = g.add(p.v[l], g.mul(g.mul(d[l], inv), t[l & 1]));
        if (!g.ok) break;
        undo_log.push_back({ia, p});
        std::memcpy(P + 4 * (size_t)ia, x.v, 16);
    }
    return g.ok;
}

// 0x81c88940's loop: one pass of the stretch link constraints (12 bytes each), in order; only the second particle moves,
// and only when the link is longer than its rest length
template <class G> bool stretch_pass(G& g, const StretchArgs& a) {
    float* P = a.particles;
    const float k = g.in(a.k);
    for (int32_t n = 0; n < a.count && g.ok; n++) {
        const uint8_t* rec = a.constraints + 12 * (size_t)n;
        uint16_t ix[2];
        std::memcpy(ix, rec, 4);
        const uint32_t ia = ix[0], ib = ix[1];
        const V4 pb = load(P, ib), pa = load(P, ia);
        float d[4];
        for (int l = 0; l < 4; l++) d[l] = g.sub(g.in(pb.v[l]), g.in(pa.v[l]));
        const float l2 = g.add(g.add(g.mul(d[0], d[0]), g.mul(d[1], d[1])), g.mul(d[2], d[2]));
        const float inv = inv_sqrt(g, l2);
        const float len = g.mul(l2, inv);
        const float t = g.mul(g.mul(g.in(field(rec, 8)), g.min(g.sub(g.in(field(rec, 4)), len), 0.0f)), k);
        V4 x;
        for (int l = 0; l < 4; l++) x.v[l] = g.add(pb.v[l], g.mul(g.mul(d[l], inv), t));
        if (!g.ok) break;
        undo_log.push_back({ib, pb});
        std::memcpy(P + 4 * (size_t)ib, x.v, 16);
    }
    return g.ok;
}

// 0x81ce6500's loop (BoneDeformArgs), lane by lane in the guest's operand order
template <class G> bool bone_pass(G& g, const BoneDeformArgs& a, std::vector<uint8_t>& undo) {
    const float* P = a.particles;
    // (the guest's cross product, lanes 0 to 2: raw_l = x_l y_r(l) - y_l x_r(l), then rotated; first_rot: the first
    // product's operands are (x_r(l), y_l) instead, as the guest takes them for Y)
    auto cross = [&](const float* x, const float* y, float* out, bool first_rot) {
        float raw[3];
        for (int l = 0; l < 3; l++) {
            const int r = l == 2 ? 0 : l + 1;
            const float p = first_rot ? g.mul(g.in(y[r]), g.in(x[l])) : g.mul(g.in(x[l]), g.in(y[r]));
            raw[l] = g.sub(p, g.mul(g.in(y[l]), g.in(x[r])));
        }
        out[0] = raw[1], out[1] = raw[2], out[2] = raw[0];
    };
    auto inv_len = [&](const float* v, bool z_first) {
        const float xy = g.add(g.mul(v[0], v[0]), g.mul(v[1], v[1])), zz = g.mul(v[2], v[2]);
        return inv_sqrt(g, z_first ? g.add(zz, xy) : g.add(xy, zz));
    };
    for (int32_t n = 0; n < a.count && g.ok; n++) {
        const uint32_t e = a.entries[n];
        uint16_t ix[3];
        std::memcpy(ix, a.tri + (e >> 16), 6);
        const V4 p0 = load(P, ix[0]), p1 = load(P, ix[1]), p2 = load(P, ix[2]);
        float c[3], ea[3], eb[3], nn[3];
        for (int l = 0; l < 3; l++) {
            c[l] = g.mul(g.add(g.add(g.in(p0.v[l]), g.in(p1.v[l])), g.in(p2.v[l])), g.in(a.third[l]));
            ea[l] = g.sub(p0.v[l], c[l]);
            eb[l] = g.sub(p1.v[l], c[l]);
        }
        cross(ea, eb, nn, false);
        const uint8_t* rec = a.records + 64 * (size_t)n;
        auto apply = [&](const uint8_t* r, float* out) {
            const float rx = g.in(field(r, 0)), ry = g.in(field(r, 4)), rz = g.in(field(r, 8)), rw = g.in(field(r, 12));
            for (int l = 0; l < 3; l++)
                out[l] = g.add(g.mul(c[l], rw), g.add(g.add(g.mul(ea[l], rx), g.mul(eb[l], ry)), g.mul(nn[l], rz)));
        };
        float U[3], V[3], X[3], Y[3], pos[3];
        apply(rec, U);
        apply(rec + 32, V);
        cross(V, U, X, false);
        const float iV = inv_len(V, false), iX = inv_len(X, true);
        cross(X, V, Y, true);
        const float iY = inv_len(Y, true);
        apply(rec + 48, pos);
        float col[16] = {};
        for (int l = 0; l < 3; l++) {
            col[l] = g.mul(Y[l], iY);
            col[4 + l] = g.mul(X[l], iX);
            col[8 + l] = g.mul(V[l], iV);
            col[12 + l] = pos[l];
        }
        col[15] = a.one;
        if (!g.ok) break;
        uint8_t* o = a.out + (e & 0xffffu);
        const size_t at = undo.size();
        undo.resize(at + 72);
        std::memcpy(undo.data() + at, &o, 8);
        std::memcpy(undo.data() + at + 8, o, 64);
        std::memcpy(o, col, 64);
    }
    return g.ok;
}

}   // namespace

namespace {
template <class G> bool box_pass(G& g, const ClothBoxArgs& a, float out[6][4]) {
    float b[6][4];   // A min, A max, B min, B max, C min, C max
    for (int l = 0; l < 4; l++) {
        const float big = g.in(a.big[l]), neg = f32(bits(big) ^ 0x80000000u);
        for (int k = 0; k < 6; k += 2) b[k][l] = big, b[k + 1][l] = neg;
    }
    for (int32_t i = 0; i < a.count && g.ok; i++) {
        const float* p = a.p + 4 * (size_t)i;
        const uint32_t w = a.words[i];
        if (w != 0 || !g.eqz(field(a.data, 16 * (size_t)i + 4))) {
            const float* q = a.q + 4 * (size_t)i;
            for (int l = 0; l < 4; l++) {
                const float qq = g.in(q[l]), d = g.sub(g.in(p[l]), qq);
                const float h = g.add(qq, g.mul(d, 0.5f)), t = g.add(qq, g.mul(d, 1.5f));
                b[2][l] = g.min(g.min(b[2][l], h), t);
                b[3][l] = g.max(g.max(b[3][l], h), t);
                if (w & 0x80000000u) {
                    b[4][l] = g.min(g.min(b[4][l], h), t);
                    b[5][l] = g.max(g.max(b[5][l], h), t);
                }
            }
        }
        for (int l = 0; l < 4; l++) {
            const float pp = g.in(p[l]);
            b[0][l] = g.min(b[0][l], pp);
            b[1][l] = g.max(b[1][l], pp);
        }
    }
    const float r = g.in(a.r);
    for (int l = 0; l < 4; l++) {
        b[3][l] = g.add(b[3][l], r);
        b[2][l] = g.sub(b[2][l], r);
        b[5][l] = g.add(b[5][l], r);
        b[4][l] = g.sub(b[4][l], r);
    }
    if (g.ok) std::memcpy(out, b, sizeof b);
    return g.ok;
}
}   // namespace

bool cloth_box(const ClothBoxArgs& a, float out[6][4]) {
    Block b(a.slow && a.slow->fz, true);
    if (box_vec(b, a, out)) return true;
    if (!a.slow) return false;
    Slow s{a.slow};
    return box_pass(s, a, out);
}

bool bend_apply(const BendArgs& a) {
    return run_pass(a.particles, a.slow, [&](Block& b) { return bend_vec(b, a); }, [&](auto& g) { return bend_pass(g, a); });
}

bool link_apply(const LinkArgs& a) {
    return run_pass(a.particles, a.slow, [&](Block& b) { return link_vec(b, a); }, [&](auto& g) { return link_pass(g, a); });
}

bool bendlink_apply(const BendLinkArgs& a) {
    return run_pass(a.particles, a.slow, [&](Block& b) { return bendlink_vec(b, a); },
                    [&](auto& g) { return bendlink_pass(g, a); });
}

bool range_apply(const RangeArgs& a) {
    return run_pass(a.particles, a.slow, [&](Block& b) { return range_vec(b, a); }, [&](auto& g) { return range_pass(g, a); });
}

bool stretch_apply(const StretchArgs& a) {
    return run_pass(a.particles, a.slow, [&](Block& b) { return stretch_vec(b, a); },
                    [&](auto& g) { return stretch_pass(g, a); });
}

bool bone_deform(const BoneDeformArgs& a) {
    thread_local std::vector<uint8_t> undo;
    undo.clear();
    Block b(a.slow && a.slow->fz, true);
    if (bone_vec(b, a, undo)) return true;
    for (size_t at = undo.size(); at >= 72; at -= 72) {
        uint8_t* o;
        std::memcpy(&o, undo.data() + at - 72, 8);
        std::memcpy(o, undo.data() + at - 64, 64);
    }
    if (!a.slow) return false;
    undo.clear();
    Slow s{a.slow};
    return bone_pass(s, a, undo);
}

}   // namespace hl::math
