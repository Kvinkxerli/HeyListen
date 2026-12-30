// Copyright (C) 2026 Sacrappy

// HeyListen native engine: one motion's step in Havok's last solver substep (guest 0x8182dc20, subIntegrateLastStep,
// docs/native-engine/physics-loops.md section 9.3, steps 1 to 9 and the position of step 11), operation for operation
// (hl/math/Exact.h). It works on copies: the caller gives the motion's 128 bytes and the values the function reads, and
// gets back the motion as the function leaves it and what the rest of the function needs (the records to append, the
// moving flag, the deactivation test, the cell position).
//
// The step is cut in two where the function may call the integration modifier (a virtual call that may change the new
// velocities): motion_first (steps 1 to 5: the differences, the clamps, the n path, the new velocities) and
// motion_second (steps 6 to 9 and the cell position, from the new velocities as the modifier left them). Each stage is
// computed with the Guard first; when a value falls outside its rules and the caller gives an ExactHost, the stage is
// computed again with the translation's own exact operations (the runtime's soft-float bodies, Arm's flush-to-zero
// rules for the rest), so a native driver never has to give up half-way through a call.
#ifndef HL_MATH_MOTION_STEP_H
#define HL_MATH_MOTION_STEP_H

#include <cstdint>

#include "hl/math/Ops.h"

namespace hl::math {

// What the step reads beside the motion: the two solver velocity entries A and B (32 bytes each: V in floats 0, 1, 2,
// W in floats 4, 5, 3; then A's 64-bit word at +24, B's two packed maxima at +24, +26 and its flags word at +28), the
// solver step data D and the physics module's globals G (their fields by offset).
struct MotionStepIn {
    uint8_t motion[128];
    float a[6], b[6];
    uint64_t a24;
    uint16_t max_w, max_v;   // B +24, +26: a float's bits shifted right by 15
    uint32_t b28;            // bits 0-4 n, bit 5, bit 6; the motion id above bit 8
    float d32, d96[2], d104[2], d136, d144[2], q0[4], q1[4];
    float g50[2], c[4], h[2], c1[2], c2[2], c3[2];
};

enum class MotionDecline : uint8_t { none, values, modifier, count };

// Steps 1 to 5: the four-lane vectors as the guest holds them (lane 3 of V-shaped vectors is W.z's: +12).
struct MotionMid {
    float cv[4], cw[4];      // the clamped differences (the damping's inputs)
    float nv[4], nw[4];      // the new velocities (the modifier gets them on the stack: nW at +0x190, nV at +0x180)
    float rq0[4];            // r times the new W (the modifier's third argument; the name is from an earlier, wrong reading: issue 156)
    bool clamp_v, clamp_w;   // a clamp record of kind 0 / kind 1 is appended (in that order)
    bool modifier;           // A +24 set and the motion's +100 word & 0x7fff: the integration modifier is called
    uint8_t n_path;          // 0 no n; 1 within the threshold; 2 W scaled; 3 W zeroed (V kept); 4 W and V zeroed
};

// How the step went (a histogram's classes) and what it leaves for the rest of the function.
struct MotionStepOut {
    uint8_t motion[128];    // as the step leaves it
    bool clamp_v, clamp_w;
    uint8_t n_path;
    bool moving;
    uint16_t body_flag;     // 0x1000 when B's bit 5 chose the smaller velocities, else 0
    bool still_record;      // the deactivation's zero case: the motion's previous V and W all zero
    float cell_pos[4];      // the position the cell lookup gets (the centre of mass in binary32, w 0)
    int32_t acc[4];         // the accumulators' lanes before the weight: FCVTZS of the position times 128, then of C.x
};

// Each returns false only when the Guard gave up and no ExactHost was given; *exact says the exact path was taken.
bool motion_first(const MotionStepIn& in, MotionMid& mid, const ExactHost* slow, bool* exact);
bool motion_second(const MotionStepIn& in, const MotionMid& mid, const float nv[4], const float nw[4], MotionStepOut& out,
                   const ExactHost* slow, bool* exact);
// The accumulators' lanes from a cell position (as the function reads it back after the cell lookup) and C.x.
bool cell_lanes(const float pos[4], float cx, int32_t acc[4], const ExactHost* slow, bool* exact);

// The step of a motion with A's word at +24 clear and B's bit 5 clear (no clamp, no n path, no modifier, no choice of the
// smaller velocities), in four-lane blocks (hl/math/Vec.h), read and written in place: m = the motion's 128 bytes, a / b
// = the two velocity entries' floats, data = the solver step data, global = the physics globals. Writes the bytes the
// function stores (only when every test passed) and returns true; false having written nothing (the caller then takes
// motion_first / motion_second).
struct MotionFastOut {
    bool moving, still_record;
    float cell_pos[4];
};
bool motion_fast(uint8_t* m, const float* a, const float* b, const uint8_t* data, const uint8_t* global, bool fz,
                 MotionFastOut& out);

// The whole step with the Guard only (no modifier: declined with MotionDecline::modifier).
bool motion_step(const MotionStepIn& in, MotionStepOut& out, MotionDecline& why);

}   // namespace hl::math

#endif
