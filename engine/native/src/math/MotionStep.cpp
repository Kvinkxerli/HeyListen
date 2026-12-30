// Copyright (C) 2026 Sacrappy

// HeyListen native engine: one motion's step of the last substep (hl/math/MotionStep.h). Each line is one guest operation
// of 0x8182dc20 in the guest's order, operands in the guest's order too (physics-loops.md 9.3): the exact path's NaN
// operands propagate as Arm's do. Lanes the function computes but never uses are left out (the fourth lane of the
// V-shaped vectors is computed only when the modifier gets them).
#include "hl/math/MotionStep.h"

#include <cstring>

#include "hl/math/Exact.h"
#include "hl/math/Ops.h"
#include "hl/math/Vec.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {

// the motion's fields (byte offsets)
constexpr int kQuat = 0, kCom = 16, kVel = 40, kInt = 64, kOne = 94, kHalf102 = 102, kMod = 100, kDamp = 112,
              kHalf120 = 120;

float packed15(uint16_t h) { return f32((uint32_t)h << 15); }
float high_half(uint16_t h) { return f32((uint32_t)h << 16); }
// the guest's integer reciprocal-square-root step: 0x5f375a86 - (bits >> 1), 0 when the exponent field is 0
float rs(float x) { return (bits(x) & 0x7f800000u) ? f32(0x5f375a86u - (uint32_t)((int32_t)bits(x) >> 1)) : 0.0f; }

template <class T> T get(const uint8_t* m, int off) {
    T v;
    std::memcpy(&v, m + off, sizeof v);
    return v;
}
template <class T> void put(uint8_t* m, int off, T v) { std::memcpy(m + off, &v, sizeof v); }

// z² + (x² + y²), the guest's order for a 3-vector's square length
template <class G> float len2(G& g, const float v[3]) {
    return g.add(g.mul(v[2], v[2]), g.add(g.mul(v[0], v[0]), g.mul(v[1], v[1])));
}

// a clamp's factor pair (steps 2 and 4): (C / sqrt(L)) times max, lanes 0 and 1 (0 when L's exponent field is 0)
template <class G> void clamp_factor(G& g, float l, float max, const float c[4], float k[2], float p[2]) {
    k[0] = k[1] = 0.0f;
    if (bits(l) & 0x7f800000u) {
        const float r = g.sqrt(l);
        k[0] = g.div(c[0], r);
        k[1] = g.div(c[1], r);
    }
    p[0] = g.mul(k[0], max);
    p[1] = g.mul(k[1], max);
}

template <class G> bool first(G& g, const MotionStepIn& in, MotionMid& o) {
    o.clamp_v = o.clamp_w = false;
    o.n_path = 0;
    o.modifier = in.a24 && (get<uint16_t>(in.motion, kMod) & 0x7fff);
    const int lanes = o.modifier ? 4 : 3;   // (lane 3 only reaches the modifier)
    float c[4];
    for (int k = 0; k < 4; k++) c[k] = g.in(in.c[k]);
    float a[6], b[6];
    for (int k = 0; k < 6; k++) {
        a[k] = g.in(in.a[k]);
        b[k] = g.in(in.b[k]);
    }
    // 1. the differences (lane 3 of V-shaped vectors is the float at +12, W.z's)
    float dv[4] = {g.sub(a[0], b[0]), g.sub(a[1], b[1]), g.sub(a[2], b[2]), g.sub(a[3], b[3])};
    float dw[4] = {g.sub(a[4], b[4]), g.sub(a[5], b[5]), g.sub(a[3], b[3]), 0.0f};
    dw[3] = dw[2];
    float cv[4], cw[4], r[2] = {c[0], c[1]};
    std::memcpy(cv, dv, sizeof cv);
    std::memcpy(cw, dw, sizeof cw);
    // steps 2 to 4 only when A's word at +24 is set (0x8182e2e0: otherwise straight to step 5)
    if (in.a24) {
        const float max_w = g.in(packed15(in.max_w)), max_v = g.in(packed15(in.max_v));
        const float mw = g.sq(max_w), mv = g.sq(max_v);
        const float lv = len2(g, dv);
        // 2. V clamped (any NaN lane, the fourth included: V zeroed, k = C)
        if (!g.ge_sq(mv, lv)) {
            o.clamp_v = true;
            float k[2] = {c[0], c[1]};
            if (is_nan(dv[0]) || is_nan(dv[1]) || is_nan(dv[2]) || is_nan(dv[3])) {
                cv[0] = cv[1] = cv[2] = cv[3] = 0.0f;
            } else {
                float p[2];
                clamp_factor(g, lv, max_v, c, k, p);
                for (int j = 0; j < 4; j++) cv[j] = g.mul(dv[j], p[j & 1]);
            }
            const float pk = g.in(high_half(get<uint16_t>(in.motion, kHalf102)));
            for (int j = 0; j < 2; j++) r[j] = g.min(c[j], g.mul(k[j], g.mul(g.in(in.d104[j]), pk)));
        }
        // 3. the n path
        const float lw = len2(g, dw);
        if (const uint32_t n = in.b28 & 31) {
            o.n_path = 1;
            const float nf = (float)n;
            const float e = g.mul(g.mul(nf, f32(0x3a800000u)), nf);
            const float s3 = g.mul(e, g.in(in.d32));
            float t0 = s3, t1 = s3, test = g.mul(s3, s3);
            if (in.b28 & 0x40) {
                const float hs = high_half(get<uint16_t>(in.motion, kHalf120));
                if (hs == 1.0f) {
                } else if (g.eqz(hs)) {
                    t0 = g.in(in.g50[0]);
                    t1 = g.in(in.g50[1]);
                    test = g.mul(t0, t0);
                } else {
                    const float m = g.gt(0.0f, g.in(hs)) ? -hs : hs;   // (a compare and a select, as the guest)
                    const float ms = g.mul(m, s3);
                    t0 = t1 = g.mul(ms, rs(m));
                    test = g.mul(ms, ms);
                }
            }
            if (!g.ge(lw, test)) {
                const float u0 = g.mul(g.in(in.d144[0]), t0), u1 = g.mul(g.in(in.d144[1]), t1);
                const float e2 = g.add(g.mul(e, g.mul(e, 0.75f)), 0.25f);
                const float uu = g.mul(u0, u0);
                if (g.gt(g.mul(lw, e2), uu)) {
                    const float rw = rs(lw);
                    const float f[2] = {g.max(g.in(in.g50[0]), g.sub(c[0], g.mul(rw, u0))),
                                        g.max(g.in(in.g50[1]), g.sub(c[1], g.mul(rw, u1)))};
                    for (int j = 0; j < 4; j++) dw[j] = g.mul(dw[j], f[j & 1]);
                    o.n_path = 2;
                } else {
                    o.n_path = 3;
                    if (g.gt(uu, g.mul(len2(g, cv), e2))) {
                        cv[0] = cv[1] = cv[2] = cv[3] = 0.0f;
                        o.n_path = 4;
                    }
                    dw[0] = dw[1] = dw[2] = dw[3] = 0.0f;
                }
            }
        }
        // 4. W clamped (against the square length from before step 3, on dW as step 3 left it)
        std::memcpy(cw, dw, sizeof cw);
        if (!g.ge_sq(mw, lw)) {
            o.clamp_w = true;
            if (is_nan(dw[0]) || is_nan(dw[1]) || is_nan(dw[2]) || is_nan(dw[3])) {
                cw[0] = cw[1] = cw[2] = cw[3] = 0.0f;
            } else {
                float k[2], p[2];
                clamp_factor(g, lw, max_w, c, k, p);
                for (int j = 0; j < 4; j++) cw[j] = g.mul(dw[j], p[j & 1]);
            }
        }
    }
    // 5. the new velocities: B's W lanes are its floats 4, 5, 3, 3
    const float bv[4] = {b[0], b[1], b[2], b[3]}, bw[4] = {b[4], b[5], b[3], b[3]};
    const float s = g.in(in.d136);
    for (int k = 0; k < 4; k++) o.nv[k] = o.nw[k] = o.rq0[k] = 0.0f;
    for (int k = 0; k < lanes; k++) {
        const float q0 = g.in(in.q0[k]), m1 = g.mul(g.in(in.q1[k]), s);
        o.nw[k] = g.mul(g.add(bw[k], g.mul(cw[k], q0)), m1);
        o.nv[k] = g.mul(g.add(g.mul(cv[k], q0), bv[k]), m1);
        if (o.modifier) o.rq0[k] = g.mul(r[k & 1], o.nw[k]);   // (the game multiplies r by the register that holds the new W by then, not Q0: issue 156, azy2)
    }
    std::memcpy(o.cv, cv, sizeof cv);
    std::memcpy(o.cw, cw, sizeof cw);
    return g.ok;
}

template <class G>
bool second(G& g, const MotionStepIn& in, const MotionMid& mid, const float nv_in[4], const float nw_in[4],
            MotionStepOut& out) {
    std::memcpy(out.motion, in.motion, sizeof out.motion);
    out.clamp_v = mid.clamp_v;
    out.clamp_w = mid.clamp_w;
    out.n_path = mid.n_path;
    out.moving = out.still_record = false;
    out.body_flag = 0;
    uint8_t* m = out.motion;
    float c[4], nv[3], nw[3], cv[3], cw[3];
    for (int k = 0; k < 4; k++) c[k] = g.in(in.c[k]);
    for (int k = 0; k < 3; k++) {
        nv[k] = g.in(nv_in[k]);
        nw[k] = g.in(nw_in[k]);
        cv[k] = g.in(mid.cv[k]);
        cw[k] = g.in(mid.cw[k]);
    }
    // 6. damping: lanes 2 and 3 of C - FMIN(t * d, C)
    const float t[2] = {g.in(in.d96[0]), g.in(in.d96[1])};
    const float d2 = g.in(high_half(get<uint16_t>(in.motion, kDamp + 4)));
    const float d3 = g.in(high_half(get<uint16_t>(in.motion, kDamp + 6)));
    const float f2 = g.sub(c[2], g.min(g.mul(t[0], d2), c[2]));
    const float f3 = g.sub(c[3], g.min(g.mul(t[1], d3), c[3]));
    float iw[3], iv[3];
    for (int k = 0; k < 3; k++) {
        iw[k] = g.mul(cw[k], f2);
        iv[k] = g.mul(cv[k], f3);
    }
    if (in.b28 & 0x20) {
        out.body_flag = 0x1000;
        const float liw = len2(g, iw), liv = len2(g, iv);
        // (the new velocities' square lengths sum the pair first: only compared, so the order is not seen)
        const float lnw = g.add(g.add(g.mul(nw[0], nw[0]), g.mul(nw[1], nw[1])), g.mul(nw[2], nw[2]));
        const float lnv = g.add(g.add(g.mul(nv[0], nv[0]), g.mul(nv[1], nv[1])), g.mul(nv[2], nv[2]));
        if (!g.gt(lnw, liw))
            for (int k = 0; k < 3; k++) iw[k] = nw[k];
        if (!g.gt(lnv, liv))
            for (int k = 0; k < 3; k++) iv[k] = nv[k];
    }
    // (the previous V and W, read before the stores: the deactivation's zero case)
    out.still_record = true;
    static constexpr int kOld[6] = {kVel, kVel + 4, kVel + 8, kVel + 16, kVel + 20, kVel + 12};
    for (int off : kOld)
        if (!g.eqz(get<float>(in.motion, off))) out.still_record = false;

    // 8. stores
    for (int k = 0; k < 3; k++) {
        put(m, kInt + 4 * k, iv[k]);
        put(m, kVel + 4 * k, nv[k]);
    }
    put(m, kInt + 12, iw[2]);
    put(m, kInt + 16, iw[0]);
    put(m, kInt + 20, iw[1]);
    put(m, kVel + 12, nw[2]);
    put(m, kVel + 16, nw[0]);
    put(m, kVel + 20, nw[1]);
    put<uint16_t>(m, kOne, 0x3f80);
    for (int k = 0; k < 3; k++)
        if (!g.eqz(iw[k]) || !g.eqz(iv[k]) || !g.eqz(nw[k]) || !g.eqz(nv[k])) out.moving = true;

    // 9. integration
    double com[3];
    for (int k = 0; k < 3; k++) com[k] = g.in(get<double>(in.motion, kCom + 8 * k));
    if (out.moving) {
        const float h[2] = {g.in(in.h[0]), g.in(in.h[1])};
        float av[3], x[3];
        for (int k = 0; k < 3; k++) {
            av[k] = g.mul(g.mul(nv[k], t[k & 1]), h[k & 1]);
            x[k] = g.mul(nw[k], t[k & 1]);
        }
        const float s2 = g.add(g.mul(av[2], av[2]), g.add(g.mul(av[0], av[0]), g.mul(av[1], av[1])));
        float kq[2];
        for (int l = 0; l < 2; l++)
            kq[l] = g.add(c[l], g.mul(s2, g.add(g.in(in.c1[l]),
                                                g.mul(s2, g.add(g.in(in.c2[l]), g.mul(g.in(in.c3[l]), s2))))));
        float q[4];
        for (int k = 0; k < 4; k++) q[k] = g.in(get<float>(in.motion, kQuat + 4 * k));
        const float cr[3] = {g.sub(g.mul(av[2], q[1]), g.mul(av[1], q[2])), g.sub(g.mul(av[0], q[2]), g.mul(av[2], q[0])),
                             g.sub(g.mul(av[1], q[0]), g.mul(av[0], q[1]))};
        float qn[4];
        for (int k = 0; k < 3; k++) qn[k] = g.add(g.add(g.mul(av[k], q[3]), cr[k]), g.mul(q[k], kq[k & 1]));
        const float dot = g.add(g.add(g.mul(av[0], q[0]), g.mul(av[1], q[1])), g.mul(av[2], q[2]));
        qn[3] = g.sub(g.mul(kq[0], q[3]), dot);
        const float nn = g.add(g.add(g.mul(qn[0], qn[0]), g.mul(qn[1], qn[1])), g.add(g.mul(qn[2], qn[2]), g.mul(qn[3], qn[3])));
        const float r = g.sqrt(nn);
        for (int k = 0; k < 3; k++) com[k] = g.add(com[k], g.widen(x[k]));
        for (int k = 0; k < 4; k++) qn[k] = g.div(qn[k], r);
        for (int k = 0; k < 3; k++) put(m, kCom + 8 * k, com[k]);
        for (int k = 0; k < 4; k++) put(m, kQuat + 4 * k, qn[k]);
    }
    // 11. the cell position and the accumulators' lanes
    for (int k = 0; k < 3; k++) {
        out.cell_pos[k] = g.narrow(com[k]);
        out.acc[k] = g.cvt(g.mul(out.cell_pos[k], 128.0f));
    }
    out.cell_pos[3] = 0.0f;
    out.acc[3] = g.cvt(c[0]);
    return g.ok;
}

template <class F> bool staged(const ExactHost* slow, bool* exact, F&& run) {
    if (exact) *exact = false;
    Fast g;
    if (run(g)) return true;
    if (!slow) return false;
    Slow s{slow};
    run(s);
    if (exact) *exact = true;
    return true;
}

}   // namespace

bool motion_first(const MotionStepIn& in, MotionMid& mid, const ExactHost* slow, bool* exact) {
    return staged(slow, exact, [&](auto& g) { return first(g, in, mid); });
}

bool motion_second(const MotionStepIn& in, const MotionMid& mid, const float nv[4], const float nw[4], MotionStepOut& out,
                   const ExactHost* slow, bool* exact) {
    return staged(slow, exact, [&](auto& g) { return second(g, in, mid, nv, nw, out); });
}

bool cell_lanes(const float pos[4], float cx, int32_t acc[4], const ExactHost* slow, bool* exact) {
    return staged(slow, exact, [&](auto& g) {
        for (int k = 0; k < 3; k++) acc[k] = g.cvt(g.mul(g.in(pos[k]), 128.0f));
        acc[3] = g.cvt(g.in(cx));
        return g.ok;
    });
}

bool motion_step(const MotionStepIn& in, MotionStepOut& out, MotionDecline& why) {
    MotionMid mid;
    if (!motion_first(in, mid, nullptr, nullptr)) {
        why = MotionDecline::values;
        return false;
    }
    if (mid.modifier) {
        why = MotionDecline::modifier;
        return false;
    }
    if (!motion_second(in, mid, mid.nv, mid.nw, out, nullptr, nullptr)) {
        why = MotionDecline::values;
        return false;
    }
    why = MotionDecline::none;
    return true;
}

// ---- the common motion, in four-lane blocks (A's word at +24 clear, B's bit 5 clear: no clamp, no n path, no
// modifier, no choice of the smaller velocities), read and written in place ----
namespace {
template <int A, int B, int C, int D> inline F4 sh(F4 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(D, C, B, A)); }
inline F4 ld2(const void* p) { return _mm_castpd_ps(_mm_load_sd(static_cast<const double*>(p))); }   // (x, y, 0, 0)
}   // namespace

bool motion_fast(uint8_t* m, const float* a, const float* b, const uint8_t* data, const uint8_t* global, bool fz,
                 MotionFastOut& out) {
    Block k(fz);
    Guard g;   // (the three binary64 additions and the narrowings)
    const M4 L3 = lanes(7), L2 = lanes(3), L1 = lanes(1);
    const F4 c = load4(reinterpret_cast<const float*>(global + 96));
    // 1. the differences: V lanes (0, 1, 2), W lanes (4, 5, 3)
    const F4 av = load4(a), bv = load4(b);
    const F4 aw = _mm_shuffle_ps(load4(a + 4), av, _MM_SHUFFLE(3, 3, 1, 0)), bw = _mm_shuffle_ps(load4(b + 4), bv, _MM_SHUFFLE(3, 3, 1, 0));
    const F4 dv = k.sub(av, bv, L3), dw = k.sub(aw, bw, L3);
    // 5. the new velocities
    const F4 q0 = load4(reinterpret_cast<const float*>(data + 192)), q1 = load4(reinterpret_cast<const float*>(data + 208));
    const F4 m1 = k.mul(q1, splat(*reinterpret_cast<const float*>(data + 136)), L3);
    const F4 nw = k.mul(k.add(bw, k.mul(dw, q0, L3), L3), m1, L3);
    const F4 nv = k.mul(k.add(k.mul(dv, q0, L3), bv, L3), m1, L3);
    // 6. damping: lanes 2 and 3 of C - FMIN(t d, C)
    const F4 t = _mm_movelh_ps(ld2(data + 96), ld2(data + 96));   // (t0, t1, t0, t1)
    uint16_t hd[4];
    std::memcpy(hd, m + kDamp, 8);
    const F4 d = _mm_castsi128_ps(_mm_slli_epi32(_mm_cvtepu16_epi32(_mm_loadl_epi64(reinterpret_cast<const M4*>(hd))), 16));
    const M4 L23 = lanes(12);
    const F4 f = k.sub(c, k.min(k.mul(t, d, L23), c, L23), L23);
    const F4 iw = k.mul(dw, bcast<2>(f), L3), iv = k.mul(dv, bcast<3>(f), L3);
    // (the previous V and W, read before the stores)
    const F4 pv = load4(reinterpret_cast<const float*>(m + kVel));
    const F4 pw = _mm_shuffle_ps(load4(reinterpret_cast<const float*>(m + kVel + 16)), pv, _MM_SHUFFLE(3, 3, 1, 0));
    out.still_record = (_mm_movemask_ps(fb(_mm_and_si128(k.eqz(pv, L3), k.eqz(pw, L3)))) & 7) == 7;
    const int nonzero = (_mm_movemask_ps(fb(k.eqz(iw, L3))) & _mm_movemask_ps(fb(k.eqz(iv, L3))) &
                         _mm_movemask_ps(fb(k.eqz(nw, L3))) & _mm_movemask_ps(fb(k.eqz(nv, L3)))) & 7;
    out.moving = nonzero != 7;
    // 9. integration
    double com[3];
    std::memcpy(com, m + kCom, 24);
    for (int j = 0; j < 3; j++) g.in(com[j]);
    F4 qn = _mm_setzero_ps();
    if (out.moving) {
        const F4 h = _mm_movelh_ps(ld2(global + 336), ld2(global + 336));
        const F4 av2 = k.mul(k.mul(nv, t, L3), h, L3), x = k.mul(nw, t, L3);
        const F4 sq = k.mul(av2, av2, L3);
        const F4 s2 = bcast<0>(k.add(bcast<2>(sq), k.add(bcast<0>(sq), bcast<1>(sq), L1), L1));
        const F4 c1 = _mm_movelh_ps(ld2(global + 1008), ld2(global + 1008)), c2 = _mm_movelh_ps(ld2(global + 1024), ld2(global + 1024));
        const F4 c3 = _mm_movelh_ps(ld2(global + 1040), ld2(global + 1040));
        const F4 kq2 = k.add(c, k.mul(s2, k.add(c1, k.mul(s2, k.add(c2, k.mul(c3, s2, L2), L2), L2), L2), L2), L2);
        const F4 kq = _mm_movelh_ps(kq2, kq2);   // (k0, k1, k0, k1)
        const F4 q = load4(reinterpret_cast<const float*>(m + kQuat));
        const F4 e = k.sub(k.mul(sh<1, 2, 0, 1>(av2), q, L3), k.mul(av2, sh<1, 2, 0, 1>(q), L3), L3);
        const F4 qv = k.add(k.add(k.mul(av2, bcast<3>(q), L3), sh<1, 2, 0, 3>(e), L3), k.mul(q, kq, L3), L3);
        const F4 pq = k.mul(av2, q, L3);
        const F4 dot = k.add(k.add(bcast<0>(pq), bcast<1>(pq), L1), bcast<2>(pq), L1);
        const F4 w = k.sub(k.mul(kq, bcast<3>(q), L1), dot, L1);
        qn = _mm_blend_ps(qv, bcast<0>(w), 8);
        const F4 qq = k.mul(qn, qn);
        const F4 nn = bcast<0>(k.add(k.add(bcast<0>(qq), bcast<1>(qq), L1), k.add(bcast<2>(qq), bcast<3>(qq), L1), L1));
        qn = k.div(qn, k.sqrt(nn, L1));
        alignas(16) float xs[4];
        store4(xs, x);
        for (int j = 0; j < 3; j++) com[j] = g.add(com[j], (double)xs[j]);
    }
    // 11. the cell position and the accumulators' lanes
    for (int j = 0; j < 3; j++) out.cell_pos[j] = g.narrow(com[j]);
    out.cell_pos[3] = 0.0f;
    if (!k.ok() || !g.ok) return false;
    // 8. the stores (after every test: nothing is written when the block gives up)
    alignas(16) float s[4];
    store4(s, _mm_blend_ps(iv, bcast<2>(iw), 8));   // (iV x, y, z, iW z)
    std::memcpy(m + kInt, s, 16);
    store4(s, iw);
    std::memcpy(m + kInt + 16, s, 8);
    store4(s, _mm_blend_ps(nv, bcast<2>(nw), 8));   // (nV x, y, z, nW z)
    std::memcpy(m + kVel, s, 16);
    store4(s, nw);
    std::memcpy(m + kVel + 16, s, 8);
    const uint16_t one = 0x3f80;
    std::memcpy(m + kOne, &one, 2);
    if (out.moving) {
        std::memcpy(m + kCom, com, 24);
        store4(s, qn);
        std::memcpy(m + kQuat, s, 16);
    }
    return true;
}

}   // namespace hl::math
