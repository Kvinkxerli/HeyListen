// Copyright (C) 2026 Sacrappy

// HeyListen native engine: the deactivation check (hl/math/Deact.h), the guest's operations in its order with its register
// names where a value lives in one (x8 ... x18 and the lanes of v0 ... v7), each floating-point operation through the
// Guard. Lanes the function never reads are not computed. The labels in the comments are the guest's.
#include "hl/math/Deact.h"

#include <cstring>

#include "hl/math/Exact.h"

namespace hl::math {
namespace {

float lane_in(Guard& g, float a) { return g.in(a); }

// FCVTZS of an ordinary value: false when it is out of the int32 range (the translation's slow path saturates and flags)
bool cvtzs_exact(float f, int32_t& r) {
    if (f >= 2147483648.0f || f < -2147483648.0f) return false;
    r = (int32_t)f;
    return true;
}

// the high bits of a float's pattern as the guest uses them (sign and exponent, nine bits)
uint32_t exp9(float f) { return (bits(f) >> 23) & 0x1ffu; }

// ARM's FRSQRTE-free "magic" estimate: 0x5f375a86 - (bits >> 1 arithmetic)
uint32_t magic(float f) { return 0x5f375a86u - (uint32_t)((int32_t)bits(f) >> 1); }

}   // namespace

bool deact_check(const DeactIn& in, DeactOut& out, DeactDecline& why) {
    Guard g;
    why = DeactDecline::none;
    uint8_t rec[16];
    std::memcpy(rec, in.rec, 16);
    uint16_t stored = 0;
    auto st8 = [&](int at, uint32_t v) {
        rec[at] = (uint8_t)v;
        stored |= (uint16_t)(1u << at);
    };
    auto st16 = [&](int at, uint32_t v) {
        st8(at, v);
        st8(at + 1, v >> 8);
    };
    auto st32 = [&](int at, uint32_t v) {
        for (int i = 0; i < 4; i++) st8(at + i, v >> (8 * i));
    };
    auto done = [&](uint32_t result) {
        std::memcpy(out.rec, rec, 16);
        out.stored = stored;
        out.result = result;
        return true;
    };
    auto fail = [&](DeactDecline w) {
        why = w;
        return false;
    };
    const uint32_t lim4 = ((uint32_t)in.p20 & 0x3fffffffu) << 2;   // (the parameters' byte at +20, times four)
    // L_8183070c: the common exit
    auto exit_with = [&](uint32_t x9, uint32_t x10) {
        st8(10, x9);
        st8(11, x10);
        return done(lim4 >= (x10 & 0xffu) ? 0u : 0xffffffffu);
    };

    if (rec[15] == 1) return done(0);

    uint32_t x8 = rec[10];
    uint32_t x9 = x8 + 1;
    uint32_t x10 = rec[11];
    uint32_t x11 = 0;   // the shift
    uint32_t mask = 3;  // x8 of L_81830470
    if (x10 != 0) {
        // ---- the still count is not zero: the exponent maxima ----
        const uint32_t x12 = x10 - 1;
        x11 = x12 >> 2;
        const uint32_t x14p = in.p20;
        x11 = (int32_t)x11 < (int32_t)x14p ? x11 : x14p;
        // v3 = TBL(motion +48, index vector): three lanes are read
        uint8_t m48[16], tb[16];
        std::memcpy(m48, in.m48, 16);
        for (int i = 0; i < 16; i++) tb[i] = in.idx[i] < 16 ? m48[in.idx[i]] : 0;
        float v3[4];
        std::memcpy(v3, tb, 16);
        for (int i = 0; i < 3; i++) v3[i] = lane_in(g, v3[i]);
        if (!g.ok) return fail(DeactDecline::values);
        float sqv[3];
        for (int i = 0; i < 3; i++) sqv[i] = g.mul(v3[i], v3[i]);
        const float A = g.add(g.add(sqv[0], sqv[1]), sqv[2]);   // v0 lanes 0 and 1
        float m40[3];
        for (int i = 0; i < 3; i++) m40[i] = lane_in(g, in.m40[i]);   // (the fourth lane only reaches the unread lane 1)
        if (!g.ok) return fail(DeactDecline::values);
        float q[3];
        for (int i = 0; i < 3; i++) q[i] = g.mul(m40[i], m40[i]);
        const float t2 = g.add(q[0], q[1]);                    // v2 lanes 0 and 1
        if (A != 0.0f) {
            // the squared speed is not zero: the 16-bit accumulator at +8 (the inverse square roots by the magic number)
            const float y0 = lane_in(g, f32(magic(A)));
            float sy[3];
            for (int i = 0; i < 3; i++) sy[i] = g.mul(y0, v3[i]);
            const float pw0 = lane_in(g, in.prev[0]), pw1 = lane_in(g, in.prev[1]), pw2 = lane_in(g, in.prev[2]);
            if (!g.ok) return fail(DeactDecline::values);
            const float w0 = g.mul(pw0, pw0), w1 = g.mul(pw1, pw1), w2 = g.mul(pw2, pw2);
            const float E = g.add(g.add(w0, w1), w2);
            uint32_t yEb = 0x5f375a86u - (uint32_t)((int32_t)bits(E) >> 1);
            if ((bits(E) & 0x7f800000u) == 0) yEb = 0;
            const float yE = lane_in(g, f32(yEb));
            const uint32_t x13s = 0x10u << (x11 & 31);
            if (!g.ok) return fail(DeactDecline::values);
            const float pwy0 = g.mul(pw0, yE), pwy1 = g.mul(pw1, yE), pwy2 = g.mul(pw2, yE);
            const float d0 = g.mul(sy[0], pwy0), d1 = g.mul(sy[1], pwy1), d2 = g.mul(sy[2], pwy2);
            const float D = g.add(g.add(d0, d1), d2);
            const float s5 = (float)(int32_t)x13s;                 // SCVTF
            const float r = lane_in(g, f32(0x7ef504f3u - bits(s5)));
            if (!g.ok) return fail(DeactDecline::values);
            const float Dr = g.mul(D, r);
            const float t3 = g.mul(Dr, 32767.0f);
            const float ga = lane_in(g, in.g336[0]);
            if (!g.ok) return fail(DeactDecline::values);
            const float sum = g.add(ga, t3);
            int32_t ia;
            if (!g.ok) return fail(DeactDecline::values);
            if (!cvtzs_exact(sum, ia)) return fail(DeactDecline::values);
            const int32_t s16 = (int16_t)(uint16_t)(rec[8] | (rec[9] << 8));
            const int32_t va = (int32_t)((uint32_t)ia + (uint32_t)s16);
            if (va > INT16_MAX || va < INT16_MIN) return fail(DeactDecline::saturate);
            // the 32-bit store at +8 keeps +10 and +11
            st32(8, (uint32_t)rec[8] | ((uint32_t)rec[9] << 8) | ((uint32_t)rec[10] << 16) | ((uint32_t)rec[11] << 24));
            st16(8, (uint16_t)va);
        }
        // L_818303ac
        const float B0 = g.add(t2, q[2]);                          // v1 lane 0
        if (!g.ok) return fail(DeactDecline::values);
        const uint32_t x16 = (x12 >> 1) & 1u;
        uint32_t x13 = rec[12 + x16];
        uint32_t x15 = exp9(A);
        if (!(x10 > lim4)) {
            const uint32_t x14s = 8u << (x11 & 31);
            const uint32_t hi = x13 > x15 ? x13 : x15;
            x13 = x14s == x8 ? x15 : hi;
        }
        // L_818303ec
        const uint32_t x8m = 4u << (x11 & 31);
        const uint32_t x17 = exp9(B0);
        const uint32_t x18 = rec[14];
        const uint32_t x14 = x18 > (x17 & 0xffu) ? x18 : x17;
        if (x10 >= 3) {
            const uint32_t x3 = in.p23, x5 = in.p24;
            bool zero = false;
            if (x15 > x5) {
                const uint32_t other = rec[12 + (x16 ^ 1u)];
                if (x15 > other + x3) zero = true;
            }
            if (!zero) {
                // L_81830434
                const uint32_t x15b = x3 + x18;
                if (x17 > x5 && x17 > x15b) zero = true;
            }
            if (zero) x10 = 0;   // L_81830444
        }
        // L_81830448
        st8(12 + x16, x13);
        st8(14, x14);
        mask = x8m - 1;
    }
    if ((mask & x9) != 0) return exit_with(x9, x10);

    // ---- L_81830490: the position check, every fourth (or 4 << k th) call ----
    const float fx = g.narrow(g.in(in.pos[0])), fy = g.narrow(g.in(in.pos[1])), fz = g.narrow(g.in(in.pos[2]));
    uint8_t m48[16], tb[16];
    std::memcpy(m48, in.m48, 16);
    for (int i = 0; i < 16; i++) tb[i] = in.idx[i] < 16 ? m48[in.idx[i]] : 0;
    float s[4];
    std::memcpy(s, tb, 16);
    for (int i = 0; i < 4; i++) s[i] = lane_in(g, s[i]);
    const float p4 = lane_in(g, in.p4), p12 = lane_in(g, in.p12), p8 = lane_in(g, in.p8);
    const float sq0 = lane_in(g, in.sq[0]);
    if (!g.ok) return fail(DeactDecline::values);
    float qq[4];
    for (int i = 0; i < 4; i++) qq[i] = g.mul(s[i], s[i]);
    const float s3 = g.add(g.add(qq[0], qq[1]), qq[2]);
    const float T0 = g.mul(sq0, s3);
    if (!g.ok) return fail(DeactDecline::values);
    const float f4[4] = {fx, fy, fz, 0.0f};
    const float k1 = g.mul(1024.0f, p12);
    float prod[4];
    for (int i = 0; i < 4; i++) prod[i] = g.mul(k1, f4[i]);
    if (!g.ok) return fail(DeactDecline::values);
    int32_t n[4];
    for (int i = 0; i < 4; i++)
        if (!cvtzs_exact(prod[i], n[i])) return fail(DeactDecline::values);
    uint32_t v7[4];
    for (int i = 0; i < 4; i++) v7[i] = (uint32_t)n[i] & 0x3ffu;

    // the moved test: 1 moved (L_818306bc), 0 not
    bool moved;
    bool slow_still = false;
    float c1[4] = {}, c2[4] = {};
    if (T0 > p4) {
        moved = true;
    } else {
        const float g96a = lane_in(g, in.g96[0]), g96b = lane_in(g, in.g96[1]);
        const float g3a = lane_in(g, in.g336[0]), g3b = lane_in(g, in.g336[1]);
        if (!g.ok) return fail(DeactDecline::values);
        const float d[2] = {g.div(g96a, p12), g.div(g96b, p12)};
        uint32_t rec0;
        std::memcpy(&rec0, rec, 4);
        const uint32_t fo[4] = {rec0 & 1023u, (rec0 >> 10) & 1023u, (rec0 >> 20) & 1023u, (rec0 >> 10) & 1023u};
        const float e[2] = {g.mul(d[0], f32(0x3a800000u)), g.mul(d[1], f32(0x3a800000u))};
        float va[4], vb[4], diff[4];
        for (int i = 0; i < 4; i++) {
            va[i] = g.mul(e[i & 1], (float)(int32_t)v7[i]);
            vb[i] = g.mul(e[i & 1], (float)(int32_t)fo[i]);
            diff[i] = fabs_bits(g.sub(vb[i], va[i]));
        }
        const float th[2] = {g.mul(d[0], g3a), g.mul(d[1], g3b)};
        float pick[4], r[4];
        for (int i = 0; i < 4; i++) {
            const float other = g.sub(d[i & 1], diff[i]);
            pick[i] = th[i & 1] > diff[i] ? diff[i] : other;
            r[i] = g.mul(pick[i], pick[i]);
        }
        const float ssum = g.add(g.add(r[0], r[1]), r[2]);
        if (!g.ok) return fail(DeactDecline::values);
        if (ssum > p4) {
            moved = true;
        } else {
            if (!in.guard1 || !in.guard2) return fail(DeactDecline::guard);
            c1[0] = c1[2] = lane_in(g, in.c1[0]);
            c1[1] = c1[3] = lane_in(g, in.c1[1]);
            c2[0] = c2[2] = lane_in(g, in.c2[0]);
            c2[1] = c2[3] = lane_in(g, in.c2[1]);
            float m0[4];
            for (int i = 0; i < 4; i++) m0[i] = lane_in(g, in.m0[i]);
            if (!g.ok) return fail(DeactDecline::values);
            float scaled[4];
            for (int i = 0; i < 4; i++) {
                int32_t t;
                if (!cvtzs_exact(g.mul(c1[i], m0[i]), t)) return fail(DeactDecline::values);
                scaled[i] = (float)t;
            }
            float v2[4], v0[4], tot4[4];
            for (int i = 0; i < 4; i++) v2[i] = g.mul(c2[i], scaled[i]);
            for (int i = 0; i < 4; i++) {
                const float bsc = (float)((int32_t)rec[4 + i] - 128);
                v0[i] = g.sub(g.mul(c2[i], bsc), v2[i]);
                tot4[i] = g.mul(v0[i], v0[i]);
            }
            const float tot = g.add(g.add(tot4[0], tot4[1]), g.add(tot4[2], tot4[3]));
            if (!g.ok) return fail(DeactDecline::values);
            moved = tot > p8;
            if (!moved) slow_still = true;
        }
    }
    if (!g.ok) return fail(DeactDecline::values);

    // L_818306bc / L_81830760: the new packed position and the quantised speed bytes
    auto store_marks = [&]() -> bool {
        if (!in.guard1) return fail(DeactDecline::guard);
        st32(0, v7[0] | (v7[1] << 10) | (v7[2] << 20));
        return true;
    };
    auto store_bytes = [&]() -> bool {
        float m0[4];
        for (int i = 0; i < 4; i++) m0[i] = lane_in(g, in.m0[i]);
        const float cc[4] = {lane_in(g, in.c1[0]), lane_in(g, in.c1[1]), lane_in(g, in.c1[0]), lane_in(g, in.c1[1])};
        if (!g.ok) return fail(DeactDecline::values);
        uint32_t w = 0;
        for (int i = 0; i < 4; i++) {
            int32_t t;
            if (!cvtzs_exact(g.mul(cc[i], m0[i]), t)) return fail(DeactDecline::values);
            const int32_t u = (int32_t)((uint32_t)t + 0x80u);
            if (u > INT16_MAX || u < INT16_MIN) return fail(DeactDecline::saturate);
            if (u < 0 || u > 255) return fail(DeactDecline::saturate);
            w |= (uint32_t)u << (8 * i);
        }
        if (!g.ok) return fail(DeactDecline::values);
        st32(4, w);
        return true;
    };
    (void)slow_still;
    if (moved) {
        if (!store_marks()) return false;
        if (!store_bytes()) return false;
        return exit_with(x9, 0);
    }

    // not moved: the still logic (lines 365 to 387 of the guest)
    if (x10 == 0) {
        st16(8, 0);
        st16(12, 0);
        st8(14, 0);
        return exit_with(0, x10 + 1);   // L_81830730 then L_818307b8
    }
    if ((x10 & 3u) != 0) return exit_with(x9, x10 + 1);   // L_818307b8
    {
        const uint32_t p16 = (uint32_t)(int32_t)in.p16;
        uint32_t y15 = 0x7fffu - p16;
        const uint32_t r8 = rec[12], r9 = rec[13];
        y15 = y15 >> (x11 & 31);
        const int32_t acc = (int16_t)(uint16_t)(rec[8] | (rec[9] << 8));
        const uint32_t y16 = 0x7fffu - y15;
        const uint32_t p4x = lim4;
        bool to_744 = (int32_t)y16 >= acc;
        bool to_760 = false;
        if (!to_744) {
            const uint32_t p22 = in.p22;
            const bool c = r8 >= p22 || r9 >= p22;
            const bool still_ok = (x10 == (p4x & 0xffu)) && c;   // (z, and x8 & 1 clear: c set)
            if (still_ok) {
                if (!store_marks()) return false;
                if (!store_bytes()) return false;
                return exit_with(x9, 0);   // L_818306bc
            }
            to_760 = true;
        }
        if (to_744) {
            const uint32_t p21 = in.p21;
            const bool c = r9 >= p21 || r8 >= p21;
            const int32_t p18 = (int32_t)in.p18;
            const bool lt = c ? (acc < p18) : true;   // n != v
            if (lt) x10 = p4x & 0xffu;
            to_760 = true;
        }
        if (to_760) {
            // L_81830760 then L_81830784
            if (!store_marks()) return false;
            st8(12, 0);
            st16(8, 0);
            if (!store_bytes()) return false;
            return exit_with(0, x10 + 1);
        }
    }
    return fail(DeactDecline::values);
}

// ---- the twin: the same function as named scalars, with the exactness rules written again from the rules' text (a value is
// used when finite and not subnormal; a result of a sum, product or quotient is kept when it lies above the smallest normal
// or is an exact zero, a product or quotient only from a zero operand). Reference of the fuzz test. ----
namespace {
struct Tw {
    bool bad = false;
    static bool ord(float x) {
        const uint32_t e = (bits(x) >> 23) & 0xffu, m = bits(x) & 0x7fffffu;
        return e != 0xffu && (e != 0 || m == 0);
    }
    static bool ordd(double x) {
        const uint64_t e = (bits(x) >> 52) & 0x7ffu, m = bits(x) & 0xfffffffffffffull;
        return e != 0x7ffu && (e != 0 || m == 0);
    }
    static bool above(float x) {
        const uint32_t m = bits(x) & 0x7fffffffu;
        return m >= 0x00800001u && m <= 0x7f7fffffu;
    }
    static bool zero(float x) { return (bits(x) & 0x7fffffffu) == 0; }
    float in(float x) {
        if (!ord(x)) bad = true;
        return x;
    }
    float add(float a, float b) {
        const float t = a + b;
        if (!(above(t) || zero(t))) bad = true;
        return t;
    }
    float sub(float a, float b) {
        const float t = a - b;
        if (!(above(t) || zero(t))) bad = true;
        return t;
    }
    float mul(float a, float b) {
        const float t = a * b;
        if (!(above(t) || (zero(t) && (zero(a) || zero(b))))) bad = true;
        return t;
    }
    float div(float a, float b) {
        const float t = a / b;
        if (!(above(t) || (zero(t) && zero(a) && !zero(b)))) bad = true;
        return t;
    }
    float narrow(double d) {
        if (!ordd(d)) {
            bad = true;
            return 0.0f;
        }
        const float t = (float)d;
        if (!(above(t) || zero(t))) bad = true;
        return t;
    }
    // FCVTZS of an ordinary value (out of range: not answered)
    int32_t toint(float x) {
        if (x >= 2147483648.0f || x < -2147483648.0f) {
            bad = true;
            return 0;
        }
        return (int32_t)x;
    }
};
}   // namespace

bool deact_check_twin(const DeactIn& in, DeactOut& out, DeactDecline& why) {
    Tw t;
    why = DeactDecline::none;
    uint8_t r[16];
    std::memcpy(r, in.rec, 16);
    uint16_t st = 0;
    auto put = [&](int at, uint32_t v, int n) {
        for (int i = 0; i < n; i++) {
            r[at + i] = (uint8_t)(v >> (8 * i));
            st |= (uint16_t)(1u << (at + i));
        }
    };
    auto fin = [&](uint32_t result) {
        std::memcpy(out.rec, r, 16);
        out.stored = st;
        out.result = result;
        return true;
    };
    const uint32_t limit = (uint32_t)in.p20 * 4u;
    auto leave = [&](uint32_t calls, uint32_t still) {
        put(10, calls, 1);
        put(11, still, 1);
        return fin(limit >= (still & 0xffu) ? 0u : 0xffffffffu);
    };
    auto bail = [&](DeactDecline w) {
        why = t.bad ? DeactDecline::values : w;
        return false;
    };
    if (r[15] == 1) return fin(0);

    const uint32_t calls0 = r[10];
    const uint32_t calls = calls0 + 1;
    uint32_t still = r[11];
    uint32_t shift = 0, period_mask = 3;

    // the shuffled floats of the motion's +48
    uint8_t sh[16];
    for (int i = 0; i < 16; i++) sh[i] = in.idx[i] < 16 ? reinterpret_cast<const uint8_t*>(in.m48)[in.idx[i]] : 0;
    float w[4];
    std::memcpy(w, sh, 16);

    if (still != 0) {
        shift = (still - 1) >> 2;
        if ((int32_t)shift >= (int32_t)in.p20) shift = in.p20;
        for (int i = 0; i < 3; i++) t.in(w[i]);
        const float A = t.add(t.add(t.mul(w[0], w[0]), t.mul(w[1], w[1])), t.mul(w[2], w[2]));
        float v[3];
        for (int i = 0; i < 3; i++) v[i] = t.in(in.m40[i]);
        const float B = t.add(t.add(t.mul(v[0], v[0]), t.mul(v[1], v[1])), t.mul(v[2], v[2]));
        if (t.bad) return bail(DeactDecline::values);
        if (A != 0.0f) {
            // the speed accumulator at +8
            const float y = t.in(f32(0x5f375a86u - (uint32_t)((int32_t)bits(A) >> 1)));
            const float p0 = t.in(in.prev[0]), p1 = t.in(in.prev[1]), p2 = t.in(in.prev[2]);
            const float E = t.add(t.add(t.mul(p0, p0), t.mul(p1, p1)), t.mul(p2, p2));
            uint32_t eb = 0x5f375a86u - (uint32_t)((int32_t)bits(E) >> 1);
            if (!(bits(E) & 0x7f800000u)) eb = 0;
            const float yE = t.in(f32(eb));
            const float sc = (float)(int32_t)(0x10u << (shift & 31));
            const float rcp = t.in(f32(0x7ef504f3u - bits(sc)));
            if (t.bad) return bail(DeactDecline::values);
            float dot = t.mul(t.mul(y, w[0]), t.mul(p0, yE));
            dot = t.add(dot, t.mul(t.mul(y, w[1]), t.mul(p1, yE)));
            dot = t.add(dot, t.mul(t.mul(y, w[2]), t.mul(p2, yE)));
            const float total = t.add(t.in(in.g336[0]), t.mul(t.mul(dot, rcp), 32767.0f));
            if (t.bad) return bail(DeactDecline::values);
            const int32_t q = t.toint(total);
            if (t.bad) return bail(DeactDecline::values);
            const int64_t acc = (int64_t)(int16_t)(uint16_t)(r[8] | (r[9] << 8)) + (int64_t)q;
            if (acc > 32767 || acc < -32768) return bail(DeactDecline::saturate);
            put(8, (uint32_t)r[8] | ((uint32_t)r[9] << 8) | ((uint32_t)r[10] << 16) | ((uint32_t)r[11] << 24), 4);
            put(8, (uint32_t)(uint16_t)acc, 2);
        }
        const uint32_t slot = ((still - 1) >> 1) & 1u;
        uint32_t keep = r[12 + slot];
        const uint32_t expA = (bits(A) >> 23) & 0x1ffu, expB = (bits(B) >> 23) & 0x1ffu;
        if (still <= limit) {
            const uint32_t eight = 8u << (shift & 31);
            keep = eight == calls0 ? expA : (keep > expA ? keep : expA);
        }
        const uint32_t third = r[14];
        const uint32_t third_new = third > (expB & 0xffu) ? third : expB;
        if (still >= 3) {
            const uint32_t lo = in.p23, hi = in.p24;
            const bool a_above = expA > hi && expA > (uint32_t)r[12 + (slot ^ 1u)] + lo;
            const bool b_above = expB > hi && expB > lo + third;
            if (a_above || b_above) still = 0;
        }
        put(12 + slot, keep, 1);
        put(14, third_new, 1);
        period_mask = (4u << (shift & 31)) - 1u;
    }
    if (period_mask & calls) return leave(calls, still);

    // the position check
    float pf[4];
    for (int i = 0; i < 3; i++) pf[i] = t.narrow(in.pos[i]);
    pf[3] = 0.0f;
    float ww[4];
    for (int i = 0; i < 4; i++) ww[i] = t.in(w[i]);
    const float p4 = t.in(in.p4), p8 = t.in(in.p8), p12 = t.in(in.p12), sq0 = t.in(in.sq[0]);
    if (t.bad) return bail(DeactDecline::values);
    const float step = t.mul(sq0, t.add(t.add(t.mul(ww[0], ww[0]), t.mul(ww[1], ww[1])), t.mul(ww[2], ww[2])));
    (void)t.mul(ww[3], ww[3]);
    const float k1 = t.mul(1024.0f, p12);
    uint32_t cell[4];
    for (int i = 0; i < 4; i++) {
        const float pr = t.mul(k1, pf[i]);
        if (t.bad) return bail(DeactDecline::values);
        cell[i] = (uint32_t)t.toint(pr) & 0x3ffu;
    }
    if (t.bad) return bail(DeactDecline::values);

    auto marks = [&]() -> bool {
        if (!in.guard1) return false;
        put(0, cell[0] | (cell[1] << 10) | (cell[2] << 20), 4);
        return true;
    };
    auto bytes_of_motion = [&]() -> bool {
        uint32_t packed = 0;
        for (int i = 0; i < 4; i++) {
            const float c = t.in(in.c1[i & 1]), mv = t.in(in.m0[i]);
            if (t.bad) return false;
            const float pr = t.mul(c, mv);
            if (t.bad) return false;
            const int64_t s = (int64_t)t.toint(pr) + 128;
            if (t.bad) return false;
            if (s < 0 || s > 255) {
                why = DeactDecline::saturate;
                return false;
            }
            packed |= (uint32_t)s << (8 * i);
        }
        put(4, packed, 4);
        return true;
    };
    auto moved_exit = [&]() -> bool {
        if (!marks()) {
            why = DeactDecline::guard;
            return false;
        }
        if (!bytes_of_motion()) {
            if (why == DeactDecline::none) why = DeactDecline::values;
            return false;
        }
        leave(calls, 0);
        return true;
    };

    if (step > p4) return moved_exit();
    {
        const float da = t.div(t.in(in.g96[0]), p12), db = t.div(t.in(in.g96[1]), p12);
        const float ga = t.in(in.g336[0]), gb = t.in(in.g336[1]);
        if (t.bad) return bail(DeactDecline::values);
        uint32_t old;
        std::memcpy(&old, r, 4);
        const uint32_t olds[4] = {old & 1023u, (old >> 10) & 1023u, (old >> 20) & 1023u, (old >> 10) & 1023u};
        const float ea = t.mul(da, f32(0x3a800000u)), eb2 = t.mul(db, f32(0x3a800000u));
        float sumsq[4];
        for (int i = 0; i < 4; i++) {
            const float e = (i & 1) ? eb2 : ea, d = (i & 1) ? db : da, g = (i & 1) ? gb : ga;
            const float now = t.mul(e, (float)(int32_t)cell[i]), was = t.mul(e, (float)(int32_t)olds[i]);
            float delta = t.sub(was, now);
            delta = f32(bits(delta) & 0x7fffffffu);
            const float limit_i = t.mul(d, g);
            const float rest = t.sub(d, delta);
            const float chosen = limit_i > delta ? delta : rest;
            sumsq[i] = t.mul(chosen, chosen);
        }
        const float dist = t.add(t.add(sumsq[0], sumsq[1]), sumsq[2]);
        if (t.bad) return bail(DeactDecline::values);
        if (dist > p4) return moved_exit();
    }
    if (!in.guard1 || !in.guard2) return bail(DeactDecline::guard);
    {
        float acc4[4];
        for (int i = 0; i < 4; i++) {
            const float c1 = t.in(in.c1[i & 1]), c2 = t.in(in.c2[i & 1]), mv = t.in(in.m0[i]);
            if (t.bad) return bail(DeactDecline::values);
            const float q = (float)t.toint(t.mul(c1, mv));
            const float cur = t.mul(c2, q);
            const float kept = t.mul(c2, (float)((int32_t)r[4 + i] - 128));
            const float d = t.sub(kept, cur);
            acc4[i] = t.mul(d, d);
        }
        const float all = t.add(t.add(acc4[0], acc4[1]), t.add(acc4[2], acc4[3]));
        if (t.bad) return bail(DeactDecline::values);
        if (all > p8) return moved_exit();
    }

    // the call is still
    if (still == 0) {
        put(8, 0, 2);
        put(12, 0, 2);
        put(14, 0, 1);
        return leave(0, 1);
    }
    if (still & 3u) return leave(calls, still + 1);
    const int32_t cap = 0x7fff - (int32_t)((0x7fffu - (uint32_t)(int32_t)in.p16) >> (shift & 31));
    const int32_t acc = (int16_t)(uint16_t)(r[8] | (r[9] << 8));
    const uint32_t m12 = r[12], m13 = r[13];
    if (cap >= acc) {
        const bool high = m13 >= in.p21 || m12 >= in.p21;
        if (high ? acc < (int32_t)in.p18 : true) still = limit & 0xffu;
    } else {
        const bool high = m12 >= in.p22 || m13 >= in.p22;
        if (still == (limit & 0xffu) && high) return moved_exit();
    }
    if (!marks()) return bail(DeactDecline::guard);
    put(12, 0, 1);
    put(8, 0, 2);
    if (!bytes_of_motion()) {
        if (why == DeactDecline::none) why = DeactDecline::values;
        return false;
    }
    return leave(0, still + 1);
}


}   // namespace hl::math
