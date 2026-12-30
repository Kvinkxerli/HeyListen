// Copyright (C) 2026 Sacrappy

// HeyListen native engine: the deactivation check of Havok's integrate-and-collect loop (guest 0x81830268, called by the
// driver 0x8182dc20 once per motion, docs/native-engine/physics-loops.md section 35), operation for operation
// (hl/math/Exact.h). It works on copies: the caller gives the values the function reads and gets back the record as the
// function leaves it. It declines (returns false, the reason in `why`) where the exactness rules do not cover a value and
// on the paths it does not answer: a static constant of the guest that is not yet initialised (the guard's slow path).
//
// The record (16 bytes, x0): +0 the packed position of the last mark (three 10-bit fields), +4 four quantised bytes, +8 a
// 16-bit speed accumulator, +10 the call count, +11 the still count, +12 / +13 the two exponent maxima, +14 a third, +15 a
// flag that ends the check. The result is non-zero when the still count is above four times the parameters' byte at +20.
#ifndef HL_MATH_DEACT_H
#define HL_MATH_DEACT_H

#include <cstdint>

namespace hl::math {

struct DeactIn {
    uint8_t rec[16];        // x0
    float m0[4];            // the motion (x1) +0
    double pos[3];          // +16, +24, +32
    float m40[4];           // +40
    float m48[4];           // +48
    float p4, p8, p12;      // the parameters (x2) +4, +8, +12
    int16_t p16, p18;       // +16, +18
    uint8_t p20, p21, p22, p23, p24;
    float prev[4];         // x3 (16 bytes: the motion's previous speeds; lanes 0 to 2 are read)
    float sq[2];           // x4 (the squared step pair)
    float g96[2], g336[2]; // the physics module's global object at +96, +336
    uint8_t idx[16];       // the byte-index vector of the guest's constant table (read from guest memory by the caller)
    float c1[2], c2[2];    // the two function-local statics' values, valid when the guard flag is set
    bool guard1, guard2;   // the statics are initialised
};

struct DeactOut {
    uint8_t rec[16];       // the record as the function leaves it
    uint16_t stored;       // bit i set: the function stores byte i (a stored byte may keep its value)
    uint32_t result;       // the function's w0
};

enum class DeactDecline : uint8_t { none, values, guard, saturate, count };

bool deact_check(const DeactIn& in, DeactOut& out, DeactDecline& why);
// The same function written as named scalars (the fast path's twin, the reference of the fuzz test).
bool deact_check_twin(const DeactIn& in, DeactOut& out, DeactDecline& why);

}   // namespace hl::math

#endif
