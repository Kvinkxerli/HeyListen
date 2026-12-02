// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: Havok's contact solver (guest 0x8177b2a0, docs/native-engine/physics-loops.md section 19 and 20),
// the normal rows of one Jacobian record of the second form (flags 0x100) with one body moving, no friction and no
// "two bodies" bit, operation for operation in the guest's order (hl/math/Exact.h, hl/math/Vec.h). The record's points are
// solved one after the other (Gauss-Seidel): each point's impulse changes the cached velocities of the two bodies before
// the next point reads them. The kernel works on the solver's frame as the guest lays it out (the stack pointer), reads the
// record and the impulses' output, and writes only when every value was one on which x86 and the translation agree.
#ifndef HL_MATH_SOLVER_H
#define HL_MATH_SOLVER_H

#include <cstdint>

namespace hl::math {

// The solver frame's places, in bytes from the stack pointer, that the rows read and write (the guest's own, in our words):
//   0xd0, 0xe0   two float pairs: the impulse limits' factors (the one at 0xe0 when the record's flag bit 2 is clear)
//   0x3830       the points' right-hand-side offsets (four floats, taken in turn)
//   0x3860, 0x3870   the two bodies' linear velocities (W's z in the fourth lane); 0x3880, 0x3890 their angular velocities
//   0x38e0, 0x38f0   the two bodies' inverse-mass lanes
//   0x37d8 .. 0x37fc  the rows' scratch and counters (set here as the guest sets them), 0x3910 the sum of the impulses
inline constexpr unsigned kRowsFrame = 0x3920;
inline constexpr unsigned kRowsMaxPoints = 32;

enum class RowsWhy : uint8_t { none, form, points, values };

// The record (guest layout: flags at +0, point count at +4, bytes +5 and +7, the normal and its factor at +0x10, two float4
// of Jacobians a point from +0x40) must be form 0x100 with flag bits 4, 5 (friction) and 6 (two bodies) clear and at most
// kRowsMaxPoints points. imp: the impulses' output (one float a point, read and written), v9: the guest's v9 pair, mask_sum:
// the sum of the four words of the constant the guest masks its compare with, fz: the thread's FPCR.FZ. On success the
// rows' effects on the frame and the impulses are written and last_w14 is the guest's w14 after the last point (when the
// record has points); on false nothing was written and why says whether the form, the point count or a value was the cause.
bool contact_rows_100(uint8_t* frame, const uint8_t* rec, float* imp, const float v9[2], uint32_t mask_sum, bool fz,
                      uint32_t* last_w14, RowsWhy* why);

// The same solver's inline rows of a record of the first form (flags 0x300 clear, no friction kind) of the "bit 7" path, from the
// label where the guest sets them up (physics-loops.md 21): one body moving (flag bit 6 clear) or against a second, still body
// (bit 6 set). Frame places: 0x3830 the offsets, 0x3860 the moving body's linear and 0x3880 its angular velocity, 0x38e0 its
// inverse-mass lanes, for two bodies 0x38a0 the second's angular and 0x38c0 its linear velocity, 0x3910 the sum of the impulses;
// obj the object the guest holds in x0 (its +0 and +0xd0 floats scale the target of the two-body rows). Same contract as above.
bool contact_rows_f0(uint8_t* frame, const uint8_t* rec, const uint8_t* obj, float* imp, uint32_t mask_sum, bool fz,
                     uint32_t* last_w14, RowsWhy* why);

// The deferred rows' search loop (guest 0x81787ea0, physics-loops.md 22): points of three floats (12 bytes each, from items) tested
// against a plane, d = (v0.x x + v0.y y) + (v0.z z + w), until the first point with thr > d (false for a NaN). found: the index of
// that point, or n when none. Writes nothing; false when a value of a point the guest would have tested is outside the Guard's rules.
bool deferred_scan(const float v0[4], float w, float thr, const uint8_t* items, uint64_t n, bool fz, uint64_t* found);

}   // namespace hl::math

#endif
