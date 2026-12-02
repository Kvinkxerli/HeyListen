// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the two operation sets a kernel of hl::math is written over (a template on the set), so it
// can run fast under the Guard's rules and, when a value falls outside them, again with the translation's own exact
// operations instead of giving up (docs/native-engine/physics-loops.md 9.6):
// - Fast: SSE under the Guard (hl/math/Exact.h); a value outside the rules makes the kernel give up (ok false);
// - Slow: the runtime's soft-float bodies through an ExactHost (the guest thread's FPCR and FPSR), and Arm's
//   flush-to-zero rules for what is done here: FPCR.FZ flushes subnormal inputs of compares, FMIN / FMAX and the
//   widening, and a narrowing whose value is below 2^-126 before rounding gives a signed zero; FCVTZS of NaN is 0.
// Every operation takes its operands in the guest's order (NaN propagation is Arm's on the Slow path).
#ifndef HL_MATH_OPS_H
#define HL_MATH_OPS_H

#include <cstdint>

#include "hl/math/Exact.h"

namespace hl::math {

// The translation's exact binary32 operations and binary64 add (the runtime's soft-float bodies on the calling guest
// thread's FPCR / FPSR), and whether FPCR.FZ is set. op: 0 add, 1 subtract, 2 multiply, 3 divide, 4 square root,
// 5 reciprocal square-root estimate (FRSQRTE), 6 reciprocal square-root step (FRSQRTS); b unused by 4 and 5.
struct ExactHost {
    void* ctx;
    uint32_t (*f32)(void* ctx, int op, uint32_t a, uint32_t b);
    uint64_t (*add64)(void* ctx, uint64_t a, uint64_t b);
    bool fz;
};

inline bool is_nan(float x) { return (bits(x) & 0x7fffffffu) > 0x7f800000u; }

struct Fast : Guard {
    using Guard::in;
    double widen(float a) { return (double)in(a); }
    float min(float a, float b) { return fmin(a, b); }
    float max(float a, float b) { return fmax(a, b); }
    bool ge(float a, float b) { return in(a) >= in(b); }
    bool gt(float a, float b) { return in(a) > in(b); }
    bool eqz(float a) { return in(a) == 0.0f; }
    // a square that is only ever compared with a square length the Guard passed (big or zero): one that overflows is
    // +inf on both, one that underflows is below every non-zero square length on both, flushed or not
    float sq(float a) { return a * a; }
    bool ge_sq(float sq, float l) { return sq >= l; }
    int32_t cvt(float a) { return cvtzs(in(a)); }
    // FCMP with the largest subnormal (0x007fffff), the cloth's test before an inverse square root: of a value the
    // Guard passed (big or zero), "above" is "not zero"
    bool above_subnormal(float a) { return in(a) > 0.0f; }
};

// Fast, with NaN operands carried as Arm carries them (FPCR.DN clear): an operation with a NaN operand gives the first
// signalling NaN quieted, else the first quiet NaN; x86's choice when both are NaN, and the compiler's freedom to swap
// the operands of a commutative operation, are not relied on. Ordinary operands keep the Guard's rules (a NaN can then
// only come from a NaN operand: infinities and the range cases still give up). For loops whose data hold NaN lanes on
// purpose (the cloths' particles keep a quiet NaN in their fourth lane).
inline float arm_nan(float a, float b) {
    const uint32_t x = bits(a), y = bits(b);
    const bool xn = is_nan(a), yn = is_nan(b);
    const bool xs = xn && !(x & 0x00400000u), ys = yn && !(y & 0x00400000u);
    if (xs) return f32(x | 0x00400000u);
    if (ys) return f32(y | 0x00400000u);
    return f32((xn ? x : y) | 0x00400000u);
}
struct FastNaN : Fast {
    float in(float a) { return is_nan(a) ? a : Fast::in(a); }
    float add(float a, float b) { return is_nan(a) || is_nan(b) ? arm_nan(a, b) : Fast::add(a, b); }
    float sub(float a, float b) { return is_nan(a) || is_nan(b) ? arm_nan(a, b) : Fast::sub(a, b); }
    float mul(float a, float b) { return is_nan(a) || is_nan(b) ? arm_nan(a, b) : Fast::mul(a, b); }
    float div(float a, float b) { return is_nan(a) || is_nan(b) ? arm_nan(a, b) : Fast::div(a, b); }
    bool gt(float a, float b) { return in(a) > in(b); }
    bool eqz(float a) { return in(a) == 0.0f; }
};

struct Slow {
    const ExactHost* h;
    bool ok = true;
    float flush(float a) const { return h->fz && !(bits(a) & 0x7f800000u) ? f32(bits(a) & 0x80000000u) : a; }
    float op(int o, float a, float b) const { return f32(h->f32(h->ctx, o, bits(a), bits(b))); }
    float in(float a) { return a; }
    double in(double a) { return a; }
    float add(float a, float b) { return op(0, a, b); }
    float sub(float a, float b) { return op(1, a, b); }
    float mul(float a, float b) { return op(2, a, b); }
    float div(float a, float b) { return op(3, a, b); }
    float sqrt(float a) { return op(4, a, 0.0f); }
    float rsqrte(float a) { return op(5, a, 0.0f); }
    float rsqrts(float a, float b) { return op(6, a, b); }
    double add(double a, double b) { return f64(h->add64(h->ctx, bits(a), bits(b))); }
    double widen(float a) { return (double)flush(a); }
    float narrow(double d) {
        if (h->fz && (bits(d) & 0x7ff0000000000000ull) < 0x3810000000000000ull)   // below 2^-126
            return f32((uint32_t)(bits(d) >> 32) & 0x80000000u);
        return (float)d;
    }
    float min(float a, float b) { return fmin(flush(a), flush(b)); }
    float max(float a, float b) { return fmax(flush(a), flush(b)); }
    bool ge(float a, float b) { return flush(a) >= flush(b); }
    bool gt(float a, float b) { return flush(a) > flush(b); }
    bool eqz(float a) { return flush(a) == 0.0f; }
    float sq(float a) { return mul(a, a); }
    bool ge_sq(float sq, float l) { return ge(sq, l); }
    int32_t cvt(float a) { return is_nan(a) ? 0 : cvtzs(a); }
    // (unordered is "above": FCMP then B.LS does not branch on NaN; under FZ the constant itself flushes to zero)
    bool above_subnormal(float a) { return is_nan(a) || (h->fz ? flush(a) > 0.0f : a > f32(0x007fffffu)); }
};

}   // namespace hl::math

#endif
