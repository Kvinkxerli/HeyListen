// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: one solver velocity slot in Havok's non-last solver substeps (guest 0x8182d2c0, subIntegrate,
// docs/native-engine/physics-loops.md section 17), operation for operation (hl/math/Exact.h). The slot is two 32-byte
// entries, A (from the step info's +0x68 array) and B (+0x80): V in floats 0, 1, 2 and W in floats 4, 5, 3. The step
// takes the difference A - B, clamps it when A's word at +24 is set (the n path and the two clamps of
// subIntegrateLastStep, hl/math/MotionStep.h, in another order and with another factor), moves B by the difference
// times the data's Q0 and stores in A the difference plus the new B, plus a vector made from the data's R when A's word
// is set. Nothing else is read or written.
#ifndef HL_MATH_SUB_STEP_H
#define HL_MATH_SUB_STEP_H

#include <cstdint>

#include "hl/math/Ops.h"

namespace hl::math {

// What R adds to A's W lanes (chosen by the caller, which reads the motion and the callback list):
enum class SubExtra : uint8_t {
    none,        // A's word clear, or B's bit 6 set and A's half at +30 zero
    r,           // A's word set, B's bit 6 clear: R
    r_scaled,    // B's bit 6 set, A's half at +30 set, no callback: R times the motion's half at +120
    callbacks,   // the same with a callback: x = R times the half times the data's +0x98 pair, for the callbacks; A's W
                 // lanes get the data's +0x90 pair times x as they leave it (sub_step_after)
};

struct SubStepIn {
    float a[6], b[6];         // the entries' floats 0 to 5
    uint64_t a24;             // A +24
    uint16_t max_w, max_v;    // B +24, +26 (a float's bits shifted right by 15)
    uint32_t b28;             // bits 0-4 n, bit 6; the motion id above bit 8
    uint16_t half120;         // the motion's +120 (read when B's bit 6 is set)
    SubExtra extra;
    float d32, d144[2], d152[2], r[4], q0[4];   // the solver step data's +0x20, +0x90, +0x98, +0xb0, +0xc0
    float g50[2], c[2];       // the physics module's constants at 0x83eb0a20 and 0x83eb0a30
};

struct SubStepOut {
    float a[6], b[6];         // what the step stores at A +0 .. +23 and B +0 .. +23 (callbacks: A's before R's vector)
    float x[4];               // (callbacks) the vector the callbacks get
    uint8_t n_path;           // 0 none, 1 within the threshold, 2 W scaled, 3 W zeroed, 4 W and V zeroed
    bool clamp_w, clamp_v;
};

// The whole slot: with the Guard first; when it gives up and slow is given, again with the translation's exact
// operations (*exact true). False only when the Guard gave up and no slow was given.
bool sub_step(const SubStepIn& in, SubStepOut& out, const ExactHost* slow, bool* exact);

// After the callbacks: A's W lanes of a plus the data's +0x90 pair times x (as the callbacks left it), into out.
bool sub_step_after(const float a[6], const float x[4], const float d144[2], float out[6], const ExactHost* slow,
                    bool* exact);

// The slot with A's word clear (no clamp, no R), in one four-lane block, read and written in place: a / b the two
// entries' floats, data the solver step data. Writes A +0 .. +23 and B +0 .. +23 and returns true when every test
// passed; false having written nothing.
bool sub_step_fast(float* a, float* b, const uint8_t* data, bool fz);

}   // namespace hl::math

#endif
