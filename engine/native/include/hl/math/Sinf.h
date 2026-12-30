// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the guest's single-precision sine (0x85751760, the optimised-routines sinf as the game's libm
// has it; docs/native-engine/physics-loops.md section 38). Every operation is double precision, one by one in the guest's
// order: the widening of the argument, plain products, fused multiply-adds (one rounding, as the guest's FMADD), a round
// to nearest with ties away (FRINTA) for the quadrant, one narrowing back to binary32. The constants are the guest's own
// module data and are read by the caller from the guest's memory (a 232-byte table); nothing of them is in this tree.
#ifndef HL_MATH_SINF_H
#define HL_MATH_SINF_H

#include <cstdint>

namespace hl::math {

enum SinfResult : int {
    kSinfDecline = 0,   // an argument or a result outside what is handled (|y| of 120 or more, NaN, infinity, a denormal; a
                        // tiny or subnormal result): nothing is written, the translation runs
    kSinfValue = 1,     // *out is the answer (the guest's v0 is then {out, 0, 0, 0})
    kSinfUnchanged = 2, // the guest returns its argument register as it is (a tiny argument: sin y = y), nothing to write
};

// tab: the guest's table at its sign table (232 bytes). inexact: set when the narrowing lost a bit (the guest raises IXC).
int sinf_fast(const uint8_t* tab, float y, float* out, bool* inexact);

}   // namespace hl::math

#endif
