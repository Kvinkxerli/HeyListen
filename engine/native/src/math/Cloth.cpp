// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: Havok Cloth's constraint loops (hl/math/Cloth.h). Each line is one guest operation in the
// guest's order, operands in the guest's order; lanes the guest computes but never uses are left out.
#include "hl/math/Cloth.h"

#include <cstring>
#include <vector>

#include "hl/math/Exact.h"
#include "hl/math/Ops.h"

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

// A pass with the Guard; when it gives up, every particle written put back and the pass made again with the exact
// operations (when the caller gave them; else false)
template <class F> bool run_pass(float* P, const ExactHost* slow, F&& pass) {
    undo_log.clear();
    FastNaN g;   // (the cloths' particles keep a quiet NaN in their fourth lane: carried as Arm carries it)
    if (pass(g)) return true;
    for (size_t i = undo_log.size(); i-- > 0;) std::memcpy(P + 4 * (size_t)undo_log[i].index, undo_log[i].before.v, 16);
    if (!slow) return false;
    undo_log.clear();
    Slow s{slow};
    pass(s);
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
    FastNaN g;
    if (box_pass(g, a, out)) return true;
    if (!a.slow) return false;
    Slow s{a.slow};
    return box_pass(s, a, out);
}

bool bend_apply(const BendArgs& a) {
    return run_pass(a.particles, a.slow, [&](auto& g) { return bend_pass(g, a); });
}

bool link_apply(const LinkArgs& a) {
    return run_pass(a.particles, a.slow, [&](auto& g) { return link_pass(g, a); });
}

}   // namespace hl::math
