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
    Block k(fz);
    const M4 L1 = lanes(1), L2 = lanes(3), L4 = lanes(15);
    const F4 N = ld(rec + 0x10);
    const float nw = lane<3>(N);
    const F4 nwv = splat(nw);
    // the rows' set-up: the factors of the impulse (v9 times the record's byte +7, times the normal's w), and the pair
    // that limits it (chosen by the record's flag bit 2)
    const F4 pw = k.mul(k.mul(_mm_setr_ps(v9[0], v9[1], 0.0f, 0.0f), splat((float)rec[7]), L2), nwv, L2);
    const uint8_t* const sel = frame + ((flags & 4) ? 0xd0 : 0xe0);
    const F4 P = pair_of(sel);
    // the cached velocities and the offsets, as the guest holds them in registers for the points
    F4 c30 = ld(frame + 0x3860), c40 = ld(frame + 0x3870), c50 = ld(frame + 0x3880), c60 = ld(frame + 0x3890);
    const F4 cb0 = ld(frame + 0x38e0), cc0 = ld(frame + 0x38f0);
    const F4 R = ld(frame + 0x3830);
    alignas(16) float rhs[4];
    store4(rhs, R);
    F4 t3910 = pair_of(frame + 0x3910);
    float sum0 = 0.0f, sum1 = 0.0f;
    uint32_t flag = 0, w14 = 0;
    float acc[kRowsMaxPoints];
    bool touched = false;
    // (the guest also makes, before its first point, the two-bodies difference of the second body's cached velocities and the
    // normal's product with it, which a record with one body moving never reads: the operations are made here for their
    // flags, so that a value they give up on sends the record to the translation, which sets the sticky flags as the guest does)
    if (n) k.mul(N, k.sub(ld(frame + 0x38a0), ld(frame + 0x38b0), L4), L4);
    for (uint32_t i = 0; i < n; i++) acc[i] = imp[i];
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* pt = rec + 0x40 + 32 * i;
        const F4 J0 = ld(pt), J1 = ld(pt + 16);
        // the relative velocity along the point: (V0 J0 + V1 J1) + n (W0 - W1), summed z + (x + y)
        const F4 dw = k.sub(c50, c60, L4);
        const F4 nd = k.mul(N, dw, L4);
        const F4 s = k.add(nd, k.add(k.mul(c30, J0, L4), k.mul(c40, J1, L4), L4), L4);
        const F4 xy = k.add(s, bcast<1>(s), L1);
        const F4 dot = k.add(xy, bcast<2>(s), L1);
        const F4 vel = k.add(splat(rhs[i & 3]), dot, L1);
        const F4 tgt = bcast<3>(J1);
        k.give_up(k.fz_operands(ib(vel), ib(tgt)), L1);
        const bool reached = lane0(vel) >= lane0(tgt);   // (the guest's FCMGE of the two, a NaN being false: none here)
        w14 = reached ? mask_sum : 0u;
        const float a = acc[i];
        k.give_up(k.fz_operands(ib(splat(a)), ib(splat(a))), L1);
        if (w14 != 0 && a == 0.0f) continue;   // (a separating point with no impulse yet: nothing to do)
        touched = true;
        const F4 diff = bcast<0>(k.sub(tgt, vel, L1));
        const F4 e = k.mul(diff, bcast<3>(J0), L2);
        const F4 pa = k.mul(P, splat(a), L2);
        const F4 dr = k.max(pa, e, L2);
        k.give_up(k.fz_operands(ib(dr), ib(nwv)), L2);
        const M4 over = ib(_mm_cmpgt_ps(dr, nwv));
        if (lane0(dr) > nw) flag = 0xffffffffu;
        w14 = flag;
        const F4 dc = select(over, pw, dr);
        const float nsum0 = lane0(k.add(dr, splat(sum0), L1));
        const float nsum1 = lane0(k.add(dc, splat(sum1), L1));
        const float nacc = lane0(k.add(splat(a), dc, L1));
        sum0 = nsum0;
        sum1 = nsum1;
        acc[i] = nacc;
        const F4 v31 = _mm_shuffle_ps(dc, dc, _MM_SHUFFLE(1, 0, 1, 0));
        const F4 m0 = k.mul(v31, cb0, L4), m1 = k.mul(v31, cc0, L4);
        const F4 j0m = k.mul(J0, m0, L4), j1m = k.mul(J1, m1, L4);
        const F4 nm0 = k.mul(N, bcast<3>(m0), L4), nm1 = k.mul(N, bcast<3>(m1), L4);
        c30 = k.add(j0m, c30, L4);
        c40 = k.add(j1m, c40, L4);
        c50 = k.add(c50, nm0, L4);
        c60 = k.sub(c60, nm1, L4);
        t3910 = k.add(dc, t3910, L2);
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

}   // namespace hl::math
