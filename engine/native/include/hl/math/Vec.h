// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: four-lane binary32 kernels tested by block (docs/native-engine/physics-loops.md 15). The
// scalar Guard (hl/math/Exact.h) tests each operation with its own compare and branch; a block here runs its four-lane
// SSE operations and only gathers, lane by lane, whether every value is one on which x86 and the translation agree, into
// one mask tested once at the end of the block (the lifter's speculative blocks, A64_BK, work the same way). The rules
// per operation are the translation's own fast-path rules: with FPCR.FZ clear only a non-finite result (or, for a
// product or quotient, a result neither above the smallest normal nor an exact zero of a zero operand) gives up; with FZ
// set, also any subnormal operand and any sum that is neither above the smallest normal nor zero.
// NaN operands: with carry_nan, a lane with a NaN operand takes Arm's result (the first signalling NaN quieted, else the
// first quiet NaN), decided here and not left to x86's operand order (which the compiler may swap); without it such a
// lane gives up. A lane mask says which lanes a kernel uses: the others are computed and never tested.
// When the block's mask is not empty the kernel gives up and the caller takes the exact path (hl/math/Ops.h, Slow).
#ifndef HL_MATH_VEC_H
#define HL_MATH_VEC_H

#include <immintrin.h>

#include <cstdint>

#include "hl/math/Exact.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

using F4 = __m128;
using M4 = __m128i;

inline M4 lanes(int m) { return _mm_setr_epi32(m & 1 ? -1 : 0, m & 2 ? -1 : 0, m & 4 ? -1 : 0, m & 8 ? -1 : 0); }
inline M4 ib(F4 x) { return _mm_castps_si128(x); }
inline F4 fb(M4 x) { return _mm_castsi128_ps(x); }
inline F4 load4(const float* p) { return _mm_loadu_ps(p); }
inline void store4(float* p, F4 x) { _mm_storeu_ps(p, x); }
inline F4 splat(float x) { return _mm_set1_ps(x); }
inline float lane0(F4 x) { return _mm_cvtss_f32(x); }
template <int K> inline float lane(F4 x) { return _mm_cvtss_f32(_mm_shuffle_ps(x, x, _MM_SHUFFLE(K, K, K, K))); }
template <int K> inline F4 bcast(F4 x) { return _mm_shuffle_ps(x, x, _MM_SHUFFLE(K, K, K, K)); }

namespace vec_detail {
inline M4 ult(M4 x, uint32_t k) {   // unsigned x < k, by lane
    return _mm_cmplt_epi32(_mm_xor_si128(x, _mm_set1_epi32((int)0x80000000u)), _mm_set1_epi32((int)(k ^ 0x80000000u)));
}
inline M4 mag(M4 x) { return _mm_and_si128(x, _mm_set1_epi32(0x7fffffff)); }
inline M4 big(M4 t) { return ult(_mm_sub_epi32(mag(t), _mm_set1_epi32(0x00800001)), 0x7effffffu); }   // above the smallest normal
inline M4 zero(M4 x) { return _mm_cmpeq_epi32(mag(x), _mm_setzero_si128()); }
inline M4 nonfin(M4 t) {
    const M4 e = _mm_set1_epi32(0x7f800000);
    return _mm_cmpeq_epi32(_mm_and_si128(t, e), e);
}
inline M4 subn(M4 x) { return ult(_mm_sub_epi32(_mm_slli_epi32(x, 1), _mm_set1_epi32(1)), 0x00ffffffu); }
inline M4 nan(M4 x) { return _mm_cmpgt_epi32(mag(x), _mm_set1_epi32(0x7f800000)); }
inline M4 notm(M4 x) { return _mm_xor_si128(x, _mm_set1_epi32(-1)); }
inline M4 sel(M4 m, M4 a, M4 b) { return _mm_or_si128(_mm_and_si128(m, a), _mm_andnot_si128(m, b)); }   // m ? a : b
// Arm's NaN result of a two-operand operation, by lane (lanes without a NaN operand: anything)
inline M4 arm_nan(M4 a, M4 b) {
    const M4 q = _mm_set1_epi32(0x00400000);
    const M4 an = nan(a), bn = nan(b);
    const M4 as = _mm_andnot_si128(_mm_cmpeq_epi32(_mm_and_si128(a, q), q), an);   // a signalling
    const M4 bs = _mm_andnot_si128(_mm_cmpeq_epi32(_mm_and_si128(b, q), q), bn);
    const M4 pick_a = _mm_or_si128(as, _mm_andnot_si128(bs, an));
    return _mm_or_si128(sel(pick_a, a, b), q);
}
}   // namespace vec_detail

struct Block {
    M4 bad = _mm_setzero_si128();
    M4 fzm;
    bool carry_nan;
    explicit Block(bool fz, bool nan_lanes = false) : fzm(_mm_set1_epi32(fz ? -1 : 0)), carry_nan(nan_lanes) {}

    bool ok() const { return _mm_testz_si128(bad, bad); }
    void give_up(M4 m, M4 l) { bad = _mm_or_si128(bad, _mm_and_si128(m, l)); }

    // the NaN lanes of a two-operand operation: carried (result replaced, not a failure) or failures
    M4 nans(M4 a, M4 b, M4& t, M4 l) {
        using namespace vec_detail;
        const M4 n = _mm_or_si128(nan(a), nan(b));
        if (carry_nan) {
            // Arm's NaN only where a lane the kernel uses holds one (a NaN in a lane outside l keeps x86's result: the kernels
            // never read those lanes), and the selection is skipped when there is none
            const M4 nl = _mm_and_si128(n, l);
            if (!_mm_testz_si128(nl, nl)) t = sel(nl, arm_nan(a, b), t);
        } else give_up(n, l);
        return n;
    }
    M4 fz_operands(M4 a, M4 b) {
        using namespace vec_detail;
        return _mm_and_si128(fzm, _mm_or_si128(subn(a), subn(b)));
    }
    F4 sum(M4 a, M4 b, M4 t, M4 l) {
        using namespace vec_detail;
        const M4 n = nans(a, b, t, l);
        const M4 fz = _mm_or_si128(fz_operands(a, b), _mm_and_si128(fzm, notm(_mm_or_si128(big(t), zero(t)))));
        give_up(_mm_andnot_si128(n, _mm_or_si128(nonfin(t), fz)), l);
        return fb(t);
    }
    F4 add(F4 a, F4 b, M4 l = lanes(15)) { return sum(ib(a), ib(b), ib(_mm_add_ps(a, b)), l); }
    F4 sub(F4 a, F4 b, M4 l = lanes(15)) { return sum(ib(a), ib(b), ib(_mm_sub_ps(a, b)), l); }
    F4 mul(F4 a, F4 b, M4 l = lanes(15)) {
        using namespace vec_detail;
        const M4 x = ib(a), y = ib(b);
        M4 t = ib(_mm_mul_ps(a, b));
        const M4 n = nans(x, y, t, l);
        const M4 keep = _mm_or_si128(big(t), _mm_andnot_si128(nonfin(t), _mm_or_si128(zero(x), zero(y))));
        give_up(_mm_andnot_si128(n, _mm_or_si128(notm(keep), fz_operands(x, y))), l);
        return fb(t);
    }
    F4 div(F4 a, F4 b, M4 l = lanes(15)) {
        using namespace vec_detail;
        const M4 x = ib(a), y = ib(b);
        M4 t = ib(_mm_div_ps(a, b));
        const M4 n = nans(x, y, t, l);
        const M4 keep = _mm_or_si128(big(t), _mm_andnot_si128(nonfin(t), zero(x)));
        give_up(_mm_andnot_si128(n, _mm_or_si128(notm(keep), fz_operands(x, y))), l);
        return fb(t);
    }
    // The "clean" operations (physics-loops.md 26): the operands are known clean on the lanes tested, that is finite and, under
    // FZ, not subnormal, either by chk() or because they are results of these operations on those lanes. A clean operand is
    // never a NaN, so the NaN test goes, and never a subnormal under FZ, so the operand test goes: what is left is the test
    // of the result, with the same rules as sum / mul above (a product of a zero operand is an exact zero: the other cases
    // need a result above the smallest normal). For clean operands each gives up on exactly the lanes its plain twin does.
    void chk(F4 a, M4 l) {
        using namespace vec_detail;
        const M4 x = ib(a);
        give_up(_mm_or_si128(nonfin(x), _mm_and_si128(fzm, subn(x))), l);
    }
    F4 sumc(F4 t, M4 l) {
        using namespace vec_detail;
        const M4 x = ib(t);
        give_up(_mm_or_si128(nonfin(x), _mm_and_si128(fzm, notm(_mm_or_si128(big(x), zero(x))))), l);
        return t;
    }
    F4 addc(F4 a, F4 b, M4 l = lanes(15)) { return sumc(_mm_add_ps(a, b), l); }
    F4 subc(F4 a, F4 b, M4 l = lanes(15)) { return sumc(_mm_sub_ps(a, b), l); }
    F4 mulc(F4 a, F4 b, M4 l = lanes(15)) {
        using namespace vec_detail;
        const F4 t = _mm_mul_ps(a, b);
        give_up(notm(_mm_or_si128(big(ib(t)), _mm_or_si128(zero(ib(a)), zero(ib(b))))), l);
        return t;
    }
    // FMIN / FMAX of clean operands: the result is one of them (or the zero Arm picks): nothing to test
    F4 minc(F4 a, F4 b) { return minmaxc(a, b, true); }
    F4 maxc(F4 a, F4 b) { return minmaxc(a, b, false); }
    F4 minmaxc(F4 a, F4 b, bool lo) {
        using namespace vec_detail;
        const M4 x = ib(a), y = ib(b);
        const M4 both_zero = _mm_and_si128(zero(x), zero(y));
        const M4 pick_a = ib(lo ? _mm_cmplt_ps(a, b) : _mm_cmpgt_ps(a, b));
        return fb(sel(both_zero, lo ? _mm_or_si128(x, y) : _mm_and_si128(x, y), sel(pick_a, x, y)));
    }
    // FSQRT (correctly rounded on both): of a zero or a positive finite value; under FZ not of a subnormal
    F4 sqrt(F4 a, M4 l) {
        using namespace vec_detail;
        const M4 x = ib(a);
        const M4 keep = _mm_or_si128(zero(x), ult(_mm_sub_epi32(x, _mm_set1_epi32(1)), 0x7f7fffffu));
        give_up(_mm_or_si128(notm(keep), _mm_and_si128(fzm, subn(x))), l);
        return _mm_sqrt_ps(a);
    }
    // FRSQRTE: of a positive normal by lane (others give up)
    F4 rsqrte(F4 a, M4 l) {
        using namespace vec_detail;
        const M4 x = ib(a);
        give_up(notm(ult(_mm_sub_epi32(x, _mm_set1_epi32(0x00800000)), 0x7f000000u)), l);
        alignas(16) uint32_t v[4];
        _mm_store_si128((M4*)v, x);
        for (int k = 0; k < 4; k++) v[k] = rsqrte_bits(v[k]);
        return fb(_mm_load_si128((const M4*)v));
    }
    // FRSQRTE of a value broadcast to every lane (the lanes are equal: one table lookup, its result broadcast)
    F4 rsqrte_b(F4 a, M4 l) {
        using namespace vec_detail;
        const M4 x = ib(a);
        give_up(notm(ult(_mm_sub_epi32(x, _mm_set1_epi32(0x00800000)), 0x7f000000u)), l);
        return fb(_mm_set1_epi32((int)rsqrte_bits((uint32_t)_mm_cvtsi128_si32(x))));
    }
    // FRSQRTS: (3 - a b) / 2 rounded once: the fused 3 - a b (one rounding, the hardware's FMA) halved, exact while the
    // halved result is above the smallest normal; operands finite and, under FZ, not subnormal
    F4 rsqrts(F4 a, F4 b, M4 l) {
        using namespace vec_detail;
        const M4 x = ib(a), y = ib(b);
        const F4 f = _mm_fnmadd_ps(a, b, _mm_set1_ps(3.0f));
        const F4 h = _mm_mul_ps(f, _mm_set1_ps(0.5f));
        give_up(_mm_or_si128(_mm_or_si128(nonfin(x), nonfin(y)),
                             _mm_or_si128(notm(big(ib(h))), fz_operands(x, y))), l);
        return h;
    }
    // FRSQRTS of clean operands (finite and, under FZ, not subnormal: chk() or results of the clean operations): the plain
    // rsqrts' test of its operands goes, the result test stays
    F4 rsqrtsc(F4 a, F4 b, M4 l) {
        using namespace vec_detail;
        const F4 h = _mm_mul_ps(_mm_fnmadd_ps(a, b, _mm_set1_ps(3.0f)), _mm_set1_ps(0.5f));
        give_up(notm(big(ib(h))), l);
        return h;
    }
    // Arm's FMIN / FMAX by lane (NaN as above; zeros of both signs ordered; under FZ a subnormal operand gives up)
    F4 min(F4 a, F4 b, M4 l = lanes(15)) { return minmax(a, b, l, true); }
    F4 max(F4 a, F4 b, M4 l = lanes(15)) { return minmax(a, b, l, false); }
    F4 minmax(F4 a, F4 b, M4 l, bool lo) {
        using namespace vec_detail;
        const M4 x = ib(a), y = ib(b);
        const M4 both_zero = _mm_and_si128(zero(x), zero(y));
        const M4 pick_a = ib(lo ? _mm_cmplt_ps(a, b) : _mm_cmpgt_ps(a, b));
        M4 t = sel(both_zero, lo ? _mm_or_si128(x, y) : _mm_and_si128(x, y), sel(pick_a, x, y));
        nans(x, y, t, l);
        give_up(fz_operands(x, y), l);
        return fb(t);
    }
    // ordered compares (a NaN lane is false, as Arm's FCMGT / FCMP); under FZ a subnormal operand gives up
    M4 gt(F4 a, F4 b, M4 l) {
        give_up(fz_operands(ib(a), ib(b)), l);
        return ib(_mm_cmpgt_ps(a, b));
    }
    M4 eqz(F4 a, M4 l) {
        give_up(fz_operands(ib(a), ib(a)), l);
        return ib(_mm_cmpeq_ps(a, _mm_setzero_ps()));
    }
    // FCMP with the largest subnormal then B.LS: "above" is a value greater than it, or NaN (unordered does not branch);
    // under FZ the constant flushes to zero and a subnormal operand gives up
    M4 above_subnormal(F4 a, M4 l) {
        using namespace vec_detail;
        give_up(_mm_and_si128(fzm, subn(ib(a))), l);
        const M4 gt_max = ib(_mm_cmpgt_ps(a, fb(_mm_set1_epi32(0x007fffff))));
        const M4 gt_zero = ib(_mm_cmpgt_ps(a, _mm_setzero_ps()));
        return _mm_or_si128(nan(ib(a)), sel(fzm, gt_zero, gt_max));
    }
};

inline F4 select(M4 m, F4 a, F4 b) { return fb(vec_detail::sel(m, ib(a), ib(b))); }

}   // namespace hl::math

#endif
