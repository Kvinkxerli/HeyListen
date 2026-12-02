// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the contact solver's normal rows of one record of the second form (hl/math/Solver.h).
#include "hl/math/Solver.h"

#include <cstring>

#include "hl/math/Vec.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {
inline F4 ld(const uint8_t* p) { return load4(reinterpret_cast<const float*>(p)); }
inline F4 pair_of(const uint8_t* p) {
    float f[2];
    std::memcpy(f, p, 8);
    return _mm_setr_ps(f[0], f[1], 0.0f, 0.0f);
}
inline void st4(uint8_t* p, F4 x) { std::memcpy(p, &x, 16); }
inline void st8(uint8_t* p, F4 x) { std::memcpy(p, &x, 8); }
inline void st_f(uint8_t* p, float x) { std::memcpy(p, &x, 4); }
inline void st_u(uint8_t* p, uint32_t x) { std::memcpy(p, &x, 4); }
}   // namespace

bool contact_rows_100(uint8_t* frame, const uint8_t* rec, float* imp, const float v9[2], uint32_t mask_sum, bool fz,
                      uint32_t* last_w14, RowsWhy* why) {
    if (why) *why = RowsWhy::none;
    uint16_t flags;
    std::memcpy(&flags, rec, 2);
    const uint32_t n = rec[4];
    if ((flags & 0x370) != 0x100) {
        if (why) *why = RowsWhy::form;
        return false;
    }
    if (n > kRowsMaxPoints) {
        if (why) *why = RowsWhy::points;
        return false;
    }
    // The values are tested once where they come in (Block::chk) and the operations then test their results only
    // (the clean operations, physics-loops.md 26): every operand below is a value so tested on the lanes used, or the result
    // of a clean operation on them.
    Block k(fz);
    const M4 L1 = lanes(1), L2 = lanes(3), L4 = lanes(15);
    const F4 N = ld(rec + 0x10);
    const float nw = lane<3>(N);
    const F4 nwv = splat(nw);
    k.chk(nwv, L1);
    // the rows' set-up: the factors of the impulse (v9 times the record's byte +7, times the normal's w), and the pair
    // that limits it (chosen by the record's flag bit 2)
    const F4 v9p = _mm_setr_ps(v9[0], v9[1], 0.0f, 0.0f);
    k.chk(v9p, L2);
    const F4 pw = k.mulc(k.mulc(v9p, splat((float)rec[7]), L2), nwv, L2);
    const uint8_t* const sel = frame + ((flags & 4) ? 0xd0 : 0xe0);
    const F4 P = pair_of(sel);
    // the cached velocities and the offsets, as the guest holds them in registers for the points
    F4 c30 = ld(frame + 0x3860), c40 = ld(frame + 0x3870), c50 = ld(frame + 0x3880), c60 = ld(frame + 0x3890);
    const F4 cb0 = ld(frame + 0x38e0), cc0 = ld(frame + 0x38f0);
    const F4 R = ld(frame + 0x3830);
    if (n) k.chk(N, L4), k.chk(c30, L4), k.chk(c40, L4), k.chk(c50, L4), k.chk(c60, L4);   // (every point's relative velocity uses them)
    alignas(16) float rhs[4];
    store4(rhs, R);
    F4 t3910 = pair_of(frame + 0x3910);
    float sum0 = 0.0f, sum1 = 0.0f;
    uint32_t flag = 0, w14 = 0;
    float acc[kRowsMaxPoints];
    bool touched = false;
    for (uint32_t i = 0; i < n; i++) acc[i] = imp[i];
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* pt = rec + 0x40 + 32 * i;
        const F4 J0 = ld(pt), J1 = ld(pt + 16);
        k.chk(J0, L4), k.chk(J1, L4);
        // the relative velocity along the point: (V0 J0 + V1 J1) + n (W0 - W1), summed z + (x + y)
        const F4 dw = k.subc(c50, c60, L4);
        const F4 nd = k.mulc(N, dw, L4);
        const F4 s = k.addc(nd, k.addc(k.mulc(c30, J0, L4), k.mulc(c40, J1, L4), L4), L4);
        const F4 xy = k.addc(s, bcast<1>(s), L1);
        const F4 dot = k.addc(xy, bcast<2>(s), L1);
        const F4 r = splat(rhs[i & 3]);
        k.chk(r, L1);
        const F4 vel = k.addc(r, dot, L1);
        const F4 tgt = bcast<3>(J1);
        const bool reached = lane0(vel) >= lane0(tgt);   // (the guest's FCMGE of the two: both clean, no NaN)
        w14 = reached ? mask_sum : 0u;
        const float a = acc[i];
        k.give_up(k.fz_operands(ib(splat(a)), ib(splat(a))), L1);   // (the guest's compare with zero flushes a subnormal)
        if (w14 != 0 && a == 0.0f) continue;   // (a separating point with no impulse yet: nothing to do)
        if (!touched) {
            k.chk(P, L2), k.chk(cb0, L4), k.chk(cc0, L4), k.chk(t3910, L2);
            touched = true;
        }
        const F4 av = splat(a);
        k.chk(av, L1);
        const F4 diff = bcast<0>(k.subc(tgt, vel, L1));
        const F4 e = k.mulc(diff, bcast<3>(J0), L2);
        const F4 pa = k.mulc(P, av, L2);
        const F4 dr = k.maxc(pa, e);
        const M4 over = ib(_mm_cmpgt_ps(dr, nwv));
        if (lane0(dr) > nw) flag = 0xffffffffu;
        w14 = flag;
        const F4 dc = select(over, pw, dr);
        const float nsum0 = lane0(k.addc(dr, splat(sum0), L1));
        const float nsum1 = lane0(k.addc(dc, splat(sum1), L1));
        const float nacc = lane0(k.addc(av, dc, L1));
        sum0 = nsum0;
        sum1 = nsum1;
        acc[i] = nacc;
        const F4 v31 = _mm_shuffle_ps(dc, dc, _MM_SHUFFLE(1, 0, 1, 0));
        const F4 m0 = k.mulc(v31, cb0, L4), m1 = k.mulc(v31, cc0, L4);
        const F4 j0m = k.mulc(J0, m0, L4), j1m = k.mulc(J1, m1, L4);
        const F4 nm0 = k.mulc(N, bcast<3>(m0), L4), nm1 = k.mulc(N, bcast<3>(m1), L4);
        c30 = k.addc(j0m, c30, L4);
        c40 = k.addc(j1m, c40, L4);
        c50 = k.addc(c50, nm0, L4);
        c60 = k.subc(c60, nm1, L4);
        t3910 = k.addc(dc, t3910, L2);
    }
    if (!k.ok()) {
        if (why) *why = RowsWhy::values;
        return false;
    }
    // every value passed: the stores, as the guest makes them
    st8(frame + 0x37d8, nwv);
    st8(frame + 0x37e0, pw);
    st_f(frame + 0x37e8, sum0);
    st_f(frame + 0x37ec, sum1);
    st_u(frame + 0x37f0, flag);
    st_u(frame + 0x37f4, (uint32_t)rec[5] & 0x40u);
    std::memcpy(frame + 0x37f8, sel, 8);
    if (touched) {
        st4(frame + 0x3860, c30);
        st4(frame + 0x3870, c40);
        st4(frame + 0x3880, c50);
        st4(frame + 0x3890, c60);
        st8(frame + 0x3910, t3910);
        for (uint32_t i = 0; i < n; i++) imp[i] = acc[i];
    }
    if (last_w14) *last_w14 = w14;
    return true;
}

bool contact_rows_f0(uint8_t* frame, const uint8_t* rec, const uint8_t* obj, float* imp, uint32_t mask_sum, bool fz,
                     uint32_t* last_w14, RowsWhy* why) {
    if (why) *why = RowsWhy::none;
    uint16_t flags;
    std::memcpy(&flags, rec, 2);
    const uint32_t n = rec[4];
    if ((flags & 0x330) != 0) {
        if (why) *why = RowsWhy::form;
        return false;
    }
    if (n > kRowsMaxPoints) {
        if (why) *why = RowsWhy::points;
        return false;
    }
    const bool two = (flags & 0x40) != 0;
    Block k(fz);   // (the clean operations: see contact_rows_100)
    const M4 L1 = lanes(1), L2 = lanes(3), L4 = lanes(15);
    const uint8_t* const sel = frame + ((flags & 4) ? 0xd0 : 0xe0);
    const F4 P = pair_of(sel);
    const F4 N = ld(rec + 0x10);
    F4 V = ld(frame + 0x3860), W = ld(frame + 0x3880);
    const F4 m0 = ld(frame + 0x38e0);
    alignas(16) float rhs[4];
    store4(rhs, ld(frame + 0x3830));
    F4 t3910 = pair_of(frame + 0x3910);
    F4 WB = _mm_setzero_ps(), VB = _mm_setzero_ps(), WBN = _mm_setzero_ps();
    float f0 = 0.0f, fd = 0.0f;
    if (n) k.chk(N, L4), k.chk(V, L4), k.chk(W, L4);   // (every point's relative velocity uses them)
    if (n && two) {
        WB = ld(frame + 0x38a0);
        VB = ld(frame + 0x38c0);
        k.chk(WB, L4), k.chk(VB, L4);
        WBN = k.mulc(WB, N, L4);
        std::memcpy(&f0, obj, 4);
        std::memcpy(&fd, obj + 0xd0, 4);
        k.chk(splat(f0), L1), k.chk(splat(fd), L1);
    }
    uint32_t w14 = 0;
    float acc[kRowsMaxPoints];
    bool touched = false;
    for (uint32_t i = 0; i < n; i++) acc[i] = imp[i];
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* pt = rec + 0x40 + 32 * i;
        const F4 J = ld(pt);
        k.chk(J, L4);
        float tg;
        std::memcpy(&tg, pt + 0x1c, 4);
        const F4 tgt = splat(tg);
        const F4 r = splat(rhs[i & 3]);
        k.chk(r, L1);
        F4 cmp;   // what vel is compared with
        F4 vel;
        if (!two) {
            const F4 s = k.addc(k.mulc(N, W, L4), k.mulc(V, J, L4), L4);
            const F4 xy = k.addc(s, bcast<1>(s), L1);
            const F4 dot = k.addc(xy, bcast<2>(s), L1);
            vel = k.addc(r, dot, L1);
            cmp = tgt;
            k.give_up(k.fz_operands(ib(tgt), ib(tgt)), L1);   // (the compare flushes a subnormal under FZ)
        } else {
            k.chk(tgt, L1);
            const F4 s = k.addc(k.mulc(N, k.subc(W, WB, L4), L4), k.mulc(k.subc(V, VB, L4), J, L4), L4);
            const F4 xy = k.addc(s, bcast<1>(s), L1);
            const F4 dot = k.addc(xy, bcast<2>(s), L1);
            vel = k.addc(r, dot, L1);
            const F4 s2 = k.addc(WBN, k.mulc(VB, J, L4), L4);
            const F4 xy2 = k.addc(s2, bcast<1>(s2), L1);
            const F4 dB = k.addc(bcast<2>(s2), xy2, L1);
            const F4 e = k.mulc(k.subc(tgt, dB, L1), splat(fd), L1);
            const F4 g = k.mulc(e, splat(f0), L1);
            cmp = k.minc(e, g);
        }
        const bool reached = lane0(vel) >= lane0(cmp);   // (the guest's FCMGE, no NaN: both clean)
        w14 = reached ? mask_sum : 0u;
        const float a = acc[i];
        k.give_up(k.fz_operands(ib(splat(a)), ib(splat(a))), L1);   // (the compare with zero flushes a subnormal)
        if (w14 != 0 && a == 0.0f) continue;
        if (!touched) {
            k.chk(P, L2), k.chk(m0, L4), k.chk(t3910, L2);
            touched = true;
        }
        const F4 av = splat(a);
        k.chk(av, L1);
        if (!two) k.chk(cmp, L1);   // (in the second form it is the result of clean operations)
        const F4 diff = bcast<0>(k.subc(cmp, vel, L1));
        const F4 e = k.mulc(diff, bcast<3>(J), L2);
        const F4 pa = k.mulc(P, av, L2);
        const F4 dr = k.maxc(pa, e);
        acc[i] = lane0(k.addc(av, dr, L1));
        t3910 = k.addc(dr, t3910, L2);
        const F4 q = _mm_shuffle_ps(dr, dr, _MM_SHUFFLE(1, 0, 1, 0));
        const F4 mm = k.mulc(m0, q, L4);
        const F4 jm = k.mulc(J, mm, L4);
        const F4 nm = k.mulc(N, bcast<3>(mm), L4);
        V = k.addc(V, jm, L4);
        W = k.addc(W, nm, L4);
    }
    if (!k.ok()) {
        if (why) *why = RowsWhy::values;
        return false;
    }
    st_u(frame + 0x37f0, 0);
    st8(frame + 0x37e8, _mm_setzero_ps());
    st_u(frame + 0x37f4, (uint32_t)rec[5] & 0x40u);
    std::memcpy(frame + 0x37f8, sel, 8);
    if (touched) {
        st4(frame + 0x3860, V);
        st4(frame + 0x3880, W);
        st8(frame + 0x3910, t3910);
        for (uint32_t i = 0; i < n; i++) imp[i] = acc[i];
    }
    if (last_w14) *last_w14 = w14;
    return true;
}

bool deferred_scan(const float v0[4], float w, float thr, const uint8_t* items, uint64_t n, bool fz, uint64_t* found) {
    const F4 X0 = splat(v0[0]), Y0 = splat(v0[1]), Z0 = splat(v0[2]), Wv = splat(w), T = splat(thr);
    {   // (the constants, tested once: a bad one fails the first block's first lane, which the guest always tests)
        Block k0(fz);
        const M4 L1 = lanes(1);
        k0.chk(X0, L1), k0.chk(Y0, L1), k0.chk(Z0, L1), k0.chk(Wv, L1);
        k0.give_up(k0.fz_operands(ib(T), ib(T)), L1);   // (the compare flushes a subnormal under FZ)
        if (n && !k0.ok()) return false;
    }
    for (uint64_t j = 0; j < n; j += 4) {
        const uint32_t m = (uint32_t)(n - j < 4 ? n - j : 4);
        alignas(16) float x[4], y[4], z[4];
        for (uint32_t t = 0; t < 4; t++) {   // (the lanes past the last point repeat it: read nothing beyond the list)
            const uint8_t* q = items + 12 * (j + (t < m ? t : m - 1));
            std::memcpy(&x[t], q, 4);
            std::memcpy(&y[t], q + 4, 4);
            std::memcpy(&z[t], q + 8, 4);
        }
        Block k(fz);
        const M4 L = lanes((int)((1u << m) - 1));
        const F4 xv = load4(x), yv = load4(y), zv = load4(z);
        k.chk(xv, L), k.chk(yv, L), k.chk(zv, L);
        const F4 a = k.addc(k.mulc(X0, xv, L), k.mulc(Y0, yv, L), L);
        const F4 b = k.addc(k.mulc(Z0, zv, L), Wv, L);
        const F4 d = k.addc(a, b, L);
        const uint32_t hit = (uint32_t)_mm_movemask_ps(_mm_cmpgt_ps(T, d)) & ((1u << m) - 1);
        const uint32_t bad = (uint32_t)_mm_movemask_ps(fb(k.bad));
        // (only the points up to the first hit are ones the guest tests)
        const uint32_t seen = hit ? ((2u << __builtin_ctz(hit)) - 1) : ((1u << m) - 1);
        if (bad & seen) return false;
        if (hit) {
            *found = j + (uint64_t)__builtin_ctz(hit);
            return true;
        }
    }
    *found = n;
    return true;
}

}   // namespace hl::math
