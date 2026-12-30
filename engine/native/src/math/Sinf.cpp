// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the guest's single-precision sine (hl/math/Sinf.h). Each line is one guest operation in the
// guest's order, operands in the guest's order.
#include "hl/math/Sinf.h"

#include <cmath>
#include <cstring>

#include "hl/math/Exact.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {

inline double ld(const uint8_t* t, int off) {
    double d;
    std::memcpy(&d, t + off, 8);
    return d;
}
// FRINTA: to nearest, ties away from zero (the argument here is far below 2^52, where the fraction is exact)
inline double round_away(double v) {
    const double t = std::trunc(v), d = v - t;
    return (d >= 0.5 || d <= -0.5) ? t + std::copysign(1.0, v) : t;
}

}   // namespace

int sinf_fast(const uint8_t* T, float y, float* out, bool* inexact) {
    const uint32_t top = (bits(y) >> 20) & 0x7ffu;   // the argument's exponent and top fraction bit: the guest's range test
    const double x = (double)y;
    double res;
    if (top <= 1011u) {
        if (top > 919u) {   // below pi/4: x + x s (c1 + s c2) style polynomial, s = x x
            const double s = x * x;
            const double v4 = ld(T, 88), v3 = ld(T, 96), v2c = ld(T, 104);
            const double v0 = s * x;
            const double v2 = std::fma(s, v2c, v3);
            const double v1 = s * v0;
            res = std::fma(v1, v2, std::fma(v0, v4, x));
        } else if (top > 7u) {   // tiny: the guest returns y as it is
            return kSinfUnchanged;
        } else if (y == 0.0f) {   // (a zero: the guest's squares and narrowing of it raise nothing)
            return kSinfUnchanged;
        } else {
            return kSinfDecline;
        }
    } else if (top <= 1070u) {   // up to 120: the quadrant by a rounded multiple of pi/2
        const double v8 = ld(T, 32) * x;
        const double r1 = round_away(v8);
        const int64_t n = (int64_t)r1;
        const double r = std::fma(-r1, ld(T, 40), x);
        const double s = r * r;
        const bool z = (n & 2) == 0;
        if (!(n & 1)) {   // sine polynomial, the sign by n & 3, the coefficient set by n & 2
            const double sign = ld(T, 8 * (int)(n & 3));
            double v3 = ld(T, z ? 96 : 208);
            const double v4 = ld(T, z ? 104 : 216);
            const double xs = r * sign;
            const double x3 = s * xs;
            v3 = std::fma(s, v4, v3);
            const double v4b = ld(T, z ? 88 : 200);
            const double x7 = s * x3;
            const double v1 = std::fma(x3, v4b, xs);
            res = std::fma(x7, v3, v1);
        } else {   // cosine polynomial
            const int B = 48;
            const double x4 = s * s;
            double v2 = ld(T, B + (z ? 24 : 136));
            const double v3a = ld(T, B + (z ? 32 : 144));
            v2 = std::fma(s, v3a, v2);
            double v3 = ld(T, B + (z ? 0 : 112));
            const double v4 = ld(T, B + (z ? 8 : 120));
            v3 = std::fma(s, v4, v3);
            const double v4b = ld(T, B + (z ? 16 : 128));
            const double x6 = s * x4;
            const double v1 = std::fma(x4, v4b, v3);
            res = std::fma(x6, v2, v1);
        }
    } else {
        return kSinfDecline;
    }
    const float f = (float)res;
    if ((bits(f) & 0x7fffffffu) < 0x00800000u || (bits(f) & 0x7f800000u) == 0x7f800000u) return kSinfDecline;   // tiny, inf, NaN
    *out = f;
    *inexact = (double)f != res;
    return kSinfValue;
}

}   // namespace hl::math
