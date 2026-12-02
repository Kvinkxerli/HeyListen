// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: one solver velocity slot of a non-last substep (hl/math/SubStep.h). Each line is one guest
// operation of 0x8182d2c0 in the guest's order, operands in the guest's order too (physics-loops.md 17.2): the exact
// path's NaN operands propagate as Arm's do. Lanes the function computes and then drops (lane 3 of the V-shaped
// vectors, lane 3 of the W-shaped ones once they leave the clamps) are left out.
#include "hl/math/SubStep.h"

#include <cstring>

#include "hl/math/Exact.h"
#include "hl/math/Ops.h"
#include "hl/math/Vec.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {

float packed15(uint16_t h) { return f32((uint32_t)h << 15); }
float high_half(uint16_t h) { return f32((uint32_t)h << 16); }
// the guest's integer reciprocal-square-root step: 0x5f375a86 - (bits >> 1), 0 when the exponent field is 0
float rs(float x) { return (bits(x) & 0x7f800000u) ? f32(0x5f375a86u - (uint32_t)((int32_t)bits(x) >> 1)) : 0.0f; }

// z² + (x² + y²), the guest's order for a 3-vector's square length
template <class G> float len2(G& g, const float v[3]) {
    return g.add(g.mul(v[2], v[2]), g.add(g.mul(v[0], v[0]), g.mul(v[1], v[1])));
}

bool any_nan(const float v[4]) { return is_nan(v[0]) || is_nan(v[1]) || is_nan(v[2]) || is_nan(v[3]); }

template <class G> bool step(G& g, const SubStepIn& in, SubStepOut& o) {
    o.n_path = 0;
    o.clamp_w = o.clamp_v = false;
    float a[6], b[6];
    for (int k = 0; k < 6; k++) {
        a[k] = g.in(in.a[k]);
        b[k] = g.in(in.b[k]);
    }
    // the differences: V lanes (0, 1, 2, 3), W lanes (4, 5, 3, 3)
    float dv[4] = {g.sub(a[0], b[0]), g.sub(a[1], b[1]), g.sub(a[2], b[2]), g.sub(a[3], b[3])};
    float dw[4] = {g.sub(a[4], b[4]), g.sub(a[5], b[5]), dv[3], dv[3]};
    float cv[4], cw[4];
    std::memcpy(cv, dv, sizeof cv);
    std::memcpy(cw, dw, sizeof cw);
    if (in.a24) {
        const float lw = len2(g, dw), lv = len2(g, dv);
        // the n path (subIntegrateLastStep's step 3)
        if (const uint32_t n = in.b28 & 31) {
            o.n_path = 1;
            const float nf = (float)n;
            const float e = g.mul(g.mul(nf, f32(0x3a800000u)), nf);
            const float s3 = g.mul(e, g.in(in.d32));
            float t0 = s3, t1 = s3, test = g.mul(s3, s3);
            if (in.b28 & 0x40) {
                const float hs = high_half(in.half120);
                if (hs == 1.0f) {
                } else if (g.eqz(hs)) {
                    t0 = g.in(in.g50[0]);
                    t1 = g.in(in.g50[1]);
                    test = g.mul(t0, t0);
                } else {
                    const float m = g.gt(0.0f, g.in(hs)) ? f32(bits(hs) ^ 0x80000000u) : hs;   // (FNEG under a select)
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
                    const float f[2] = {g.max(g.in(in.g50[0]), g.sub(g.in(in.c[0]), g.mul(rw, u0))),
                                        g.max(g.in(in.g50[1]), g.sub(g.in(in.c[1]), g.mul(rw, u1)))};
                    for (int j = 0; j < 4; j++) dw[j] = g.mul(dw[j], f[j & 1]);
                    o.n_path = 2;
                } else {
                    o.n_path = 3;
                    if (g.gt(uu, g.mul(lv, e2))) {   // (V's square length from before: the guest keeps its squares)
                        dv[0] = dv[1] = dv[2] = dv[3] = 0.0f;
                        o.n_path = 4;
                    }
                    dw[0] = dw[1] = dw[2] = dw[3] = 0.0f;
                }
            }
        }
        // W clamped against its square length from before the n path, on dW as the n path left it; then V
        const float max_w = g.in(packed15(in.max_w)), max_v = g.in(packed15(in.max_v));
        const float mw = g.sq(max_w), mv = g.sq(max_v);
        std::memcpy(cw, dw, sizeof cw);
        if (!g.ge_sq(mw, lw)) {
            o.clamp_w = true;
            if (any_nan(dw)) {
                cw[0] = cw[1] = cw[2] = cw[3] = 0.0f;
            } else {
                const float k = g.div(max_w, g.sqrt(lw));
                for (int j = 0; j < 3; j++) cw[j] = g.mul(k, dw[j]);
            }
        }
        std::memcpy(cv, dv, sizeof cv);
        if (!g.ge_sq(mv, lv)) {
            o.clamp_v = true;
            if (any_nan(dv)) {
                cv[0] = cv[1] = cv[2] = cv[3] = 0.0f;
            } else {
                const float k = g.div(max_v, g.sqrt(lv));
                for (int j = 0; j < 3; j++) cv[j] = g.mul(k, dv[j]);
            }
        }
    }
    // the new B, then A: the difference plus the new B (plus R's vector)
    const float bw[3] = {b[4], b[5], b[3]};
    float nv[3], nw[3], sv[3], sw[3];
    for (int j = 0; j < 3; j++) {
        const float q0 = g.in(in.q0[j]);
        nw[j] = g.add(bw[j], g.mul(cw[j], q0));
        nv[j] = g.add(b[j], g.mul(cv[j], q0));
        sv[j] = g.add(cv[j], nv[j]);
        sw[j] = g.add(cw[j], nw[j]);
    }
    if (in.extra == SubExtra::r) {
        for (int j = 0; j < 3; j++) sw[j] = g.add(sw[j], g.in(in.r[j]));
    } else if (in.extra == SubExtra::r_scaled) {
        const float pk = g.in(high_half(in.half120));
        for (int j = 0; j < 3; j++) sw[j] = g.add(sw[j], g.mul(g.in(in.r[j]), pk));
    } else if (in.extra == SubExtra::callbacks) {
        const float pk = g.in(high_half(in.half120));
        for (int j = 0; j < 4; j++) o.x[j] = g.mul(g.mul(g.in(in.r[j]), pk), g.in(in.d152[j & 1]));
    }
    const float bo[6] = {nv[0], nv[1], nv[2], nw[2], nw[0], nw[1]}, ao[6] = {sv[0], sv[1], sv[2], sw[2], sw[0], sw[1]};
    std::memcpy(o.b, bo, sizeof bo);
    std::memcpy(o.a, ao, sizeof ao);
    return g.ok;
}

}   // namespace

bool sub_step(const SubStepIn& in, SubStepOut& out, const ExactHost* slow, bool* exact) {
    if (exact) *exact = false;
    Fast g;
    if (step(g, in, out)) return true;
    if (!slow) return false;
    Slow s{slow};
    step(s, in, out);
    if (exact) *exact = true;
    return true;
}

bool sub_step_after(const float a[6], const float x[4], const float d144[2], float out[6], const ExactHost* slow,
                    bool* exact) {
    auto run = [&](auto& g) {
        std::memcpy(out, a, 24);
        const int at[3] = {4, 5, 3};   // (W's lanes x, y, z)
        for (int j = 0; j < 3; j++) out[at[j]] = g.add(g.in(a[at[j]]), g.mul(g.in(d144[j & 1]), g.in(x[j])));
        return g.ok;
    };
    if (exact) *exact = false;
    Fast g;
    if (run(g)) return true;
    if (!slow) return false;
    Slow s{slow};
    run(s);
    if (exact) *exact = true;
    return true;
}

bool sub_step_fast(float* a, float* b, const uint8_t* data, bool fz) {
    Block k(fz);
    const M4 L3 = lanes(7);
    const F4 av = load4(a), bv = load4(b);
    const F4 aw = _mm_shuffle_ps(load4(a + 4), av, _MM_SHUFFLE(3, 3, 1, 0));   // (a4, a5, a3, a3)
    const F4 bw = _mm_shuffle_ps(load4(b + 4), bv, _MM_SHUFFLE(3, 3, 1, 0));
    const F4 dv = k.sub(av, bv, L3), dw = k.sub(aw, bw, L3);
    const F4 q0 = load4(reinterpret_cast<const float*>(data + 192));
    const F4 nw = k.add(bw, k.mul(dw, q0, L3), L3);
    const F4 nv = k.add(bv, k.mul(dv, q0, L3), L3);
    const F4 sv = k.add(dv, nv, L3), sw = k.add(dw, nw, L3);
    if (!k.ok()) return false;
    alignas(16) float s[4];
    store4(s, _mm_blend_ps(nv, bcast<2>(nw), 8));   // (nV x, y, z, nW z)
    std::memcpy(b, s, 16);
    store4(s, nw);
    std::memcpy(b + 4, s, 8);
    store4(s, _mm_blend_ps(sv, bcast<2>(sw), 8));
    std::memcpy(a, s, 16);
    store4(s, sw);
    std::memcpy(a + 4, s, 8);
    return true;
}

}   // namespace hl::math
