// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the game's skinning matrix kernel (hl/math/Skin.h). Each product is the guest's operations in
// the guest's order (a row of the right matrix times one lane of a row of the left, summed lane by lane left to right,
// the fourth row starting from the right matrix's fourth row), every block tested once at the end (hl/math/Vec.h).
#include "hl/math/Skin.h"

#include <cstring>
#include <vector>

#include "hl/math/Vec.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {

// R = A * B for the affine case: rows 0 to 2 of R are (B0 a.x + B1 a.y) + B2 a.z, row 3 is ((B3 + B0 a.x) + B1 a.y) + B2 a.z.
// A's rows and B's rows are clean (finite and, under FZ, not subnormal: Block::chk), so are the results (mulc / addc).
inline void product(Block& b, const F4 A[4], const F4 B[4], F4 R[4]) {
    for (int i = 0; i < 3; i++) {
        const F4 t0 = b.mulc(B[0], bcast<0>(A[i]));
        const F4 t1 = b.mulc(B[1], bcast<1>(A[i]));
        const F4 t2 = b.mulc(B[2], bcast<2>(A[i]));
        R[i] = b.addc(b.addc(t0, t1), t2);
    }
    const F4 t0 = b.mulc(B[0], bcast<0>(A[3]));
    const F4 t1 = b.mulc(B[1], bcast<1>(A[3]));
    const F4 t2 = b.mulc(B[2], bcast<2>(A[3]));
    R[3] = b.addc(b.addc(b.addc(B[3], t0), t1), t2);
}

inline bool overlap(uintptr_t a0, uintptr_t a1, uintptr_t b0, uintptr_t b1) { return a0 < b1 && b0 < a1; }

thread_local std::vector<float> plan;

}   // namespace

int skin_apply(const SkinArgs& a) {
    const int32_t n = a.count;
    if (n <= 0) return 1;
    uint32_t top = 0;
    for (int32_t k = 0; k < n; k++) top = a.index[k] > top ? a.index[k] : top;
    const uintptr_t o0 = (uintptr_t)a.out, o1 = o0 + 64 * (uintptr_t)n;
    const uintptr_t i0 = (uintptr_t)a.in, i1 = i0 + 64 * (uintptr_t)n;
    const uintptr_t x0 = (uintptr_t)a.index, x1 = x0 + 2 * (uintptr_t)n;
    const uintptr_t p0 = (uintptr_t)a.palette, p1 = p0 + 64 * ((uintptr_t)top + 1);
    const uintptr_t c0 = (uintptr_t)a.post, c1 = c0 + 64;
    if ((o0 != i0 && overlap(o0, o1, i0, i1)) || overlap(o0, o1, x0, x1) || overlap(o0, o1, p0, p1) || overlap(o0, o1, c0, c1))
        return 1;
    if (plan.size() < 16 * (size_t)n) plan.resize(16 * (size_t)n);
    Block b(a.fz);
    F4 C[4];
    for (int r = 0; r < 4; r++) {
        C[r] = load4(a.post + 4 * r);
        b.chk(C[r], lanes(15));
    }
    for (int32_t k = 0; k < n; k++) {
        const float* m = a.in + 16 * (size_t)k;
        const float* pal = a.palette + 16 * (size_t)a.index[k];
        F4 A[4], B[4], R[4], S[4];
        for (int r = 0; r < 4; r++) {
            A[r] = load4(m + 4 * r);
            B[r] = load4(pal + 4 * r);
            b.chk(A[r], lanes(15));
            b.chk(B[r], lanes(15));
        }
        product(b, A, B, R);
        product(b, R, C, S);
        float* d = plan.data() + 16 * (size_t)k;
        for (int r = 0; r < 4; r++) store4(d + 4 * r, S[r]);
    }
    if (!b.ok()) return 2;
    std::memcpy(a.out, plan.data(), 64 * (size_t)n);
    return 0;
}

}   // namespace hl::math
