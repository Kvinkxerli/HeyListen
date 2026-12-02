// Copyright (C) 2026 Sacrappy

// HeyListen native engine: bounding-box kernels of the physics and actor loops (docs/native-engine/physics-loops.md
// section 6, critical-jobs.md). Plain functions on plain values; each computes exactly what the guest function it
// replaces computes, operation for operation (hl/math/Exact.h), or returns false having written nothing when an input or
// a value on the way is one the exactness rules do not cover (the caller then runs the translated code).
//
// Boxes are 8 floats: min x, y, z, w then max x, y, z, w (the w lanes are computed like the others, not cleared).
#ifndef HL_MATH_BOUNDS_H
#define HL_MATH_BOUNDS_H

#include <cstdint>

namespace hl::math {

// Havok's precise transform: three rotation rows (each a float4: the rotated basis vectors, applied as
// row0 * x + row1 * y + row2 * z), a translation in two parts, high (4 lanes) and low (3 lanes; the w lane reuses z's),
// added in binary64 where the position is needed.
struct PreciseTransform {
    float row[3][4];
    float hi[4];
    float lo[3];
};
static_assert(sizeof(PreciseTransform) == 76);

struct Box {
    float min[4];
    float max[4];
};
static_assert(sizeof(Box) == 32);

// Box of n vertices (packed x, y, z, 12 bytes each) under a precise transform: each vertex rotated (three products, then
// (row0 x + row1 y) + row2 z, separately rounded), the lanes' Arm FMIN / FMAX from start (min = start, max = -start),
// then the translation added in binary64 and rounded outward to binary32.
// (`blocks` false: every operation through the Guard, the exact path of the four-lane blocks and the reference of their fuzz.)
bool vertex_set_box(const float* vertices, int32_t n, const PreciseTransform& t, const float start[4], Box& out,
                    bool blocks = true);

// Box of a segment (two vertices, packed xyz) under a precise transform, then grown by a radius, all in binary32 (guest
// 0x8174bb00, a capsule's box): each end rotated as (row2 z + (row0 x + row1 y)) for the first and ((row0 x + row1 y)
// + row2 z) for the second, the low then the high translation added, Arm FMIN / FMAX of the two ends, minus / plus
// the radius.
bool segment_box(const float v[6], const PreciseTransform& t, float radius, Box& out, bool blocks = true);

// Box of a body's oriented box under a precise transform A. q: the body's four float4 at its +128 (its local frame: the
// rows' w lanes hold the half extents, q[3] the centre); radius: its convex radius; g: two floats added to the extents
// (lanes x, y, x, y). The body's frame is composed with A (rows, then the precise translation in two parts), the
// extents are the absolute rows times the half extents plus the radius, and the box is the binary64 centre minus / plus
// the extents, rounded outward.
bool oriented_box_box(const PreciseTransform& a, const float q[4][4], float radius, const float g[2], Box& out,
                      bool blocks = true);

// The two shape boxes of the table path that end in 0x80825860 (a box under a precise transform, with G's constants).
// 0x81a011b0: a shape whose table entry (128 bytes at (shape + 104) + the 64-bit offset stored there + 128 * int32 at shape + 120) holds six float4:
// axis i's four candidates for the minimum at entry + 32 i, for the maximum at entry + 32 i + 16; the box is the
// lane-wise Arm FMIN / FMAX over each float4 (w lanes 0). 0x818556f0: a box in the shape's own floats (+120 .. +143)
// clipped to a cube of half size h (a float from the 16-bit scale at shape + 118) around its centre when the three squared
// lengths of the transform's rows are within 1e-4 of G + 96's. Both: an empty box (a minimum above its maximum in lane 0, 1 or 2) is passed
// unchanged, otherwise taken as centre and half extents (times G + 336's
// pair), rotated by the transform's rows, extents (G + 80's pair + |row0 hx|) + (|row1 hy| + |row2 hz|), the centre in
// binary64 with the high and low translation, rounded outward.
// entry: the table entry's first 96 bytes as 24 floats. g80, g336: G's pairs; g96: G + 96's first three floats.
bool table_shape_box(const float entry[24], const PreciseTransform& t, const float g80[2], const float g336[2], Box& out);
// s: shape + 120 .. +143 as six floats; scale: the 16-bit value at shape + 118.
bool scaled_shape_box(const float s[6], uint16_t scale, const PreciseTransform& t, const float g80[2], const float g96[3],
                      const float g336[2], Box& out);

// The second precise transform of the swept cast (guest 0x817d8c90, lines up to its test of the body's flag +140 bit 3): the
// body's transform moved by the motion's angular and linear step. Inputs, all values the guest reads: the motion's +120 pair,
// the state's orientation (+0), centre of mass in binary64 (+16, +24, +32) and its +64 .. +79 and +72 .. +87 floats, G's
// +96, +336, +1008, +1024 and +1040 pairs, the body's orientation (+160) and the local
// centre of mass (the rows' w lanes), and six 16-byte index vectors of the guest's constant tables (read from guest memory
// by the caller, never held here). The result is the new rows and the position in single precision (lo = 0).
struct SweptIn {
    float m120[2];
    float orient[4];
    double com[3];
    float s64[4];
    float s72[4];
    float g96[2], g336[2], g1008[2], g1024[2], g1040[2];
    float body_orient[4];
    float body_com[3];
    uint8_t tbl[6][16];
};
bool swept_transform(const SweptIn& in, PreciseTransform& out);

// A box given as centre (3 floats) and half extents (3 floats) under a 3x4 affine matrix m (four float4 columns: the
// rotation's three, then the translation): centre' = m0 cx + m1 cy + m2 cz + m3 with the guest's two fused
// multiply-adds, half extents' = |m0| ex + |m1| ey + |m2| ez; out = centre' -/+ extents'.
bool affine_box(const float centre_extents[6], const float m[4][4], Box& out);

// A model's bounding sphere record: centre (4 lanes), radius, and 12 bytes the guest copies along when a sphere replaces
// the record whole (from its own stack: the kernel is given them).
struct SphereRecord {
    float centre[4];
    float radius;
    uint8_t tail[12];
};
static_assert(sizeof(SphereRecord) == 32);

// The bounding sphere of n >= 1 local spheres (centre x, y, z, radius: 16 bytes each), sphere i under the matrix
// palette[bone[i]] (four float4 columns): its centre transformed as in affine_box, its radius times the largest column
// length (squares summed as (z + x) + (w + y), square roots, the largest by compares). The first sphere is the record;
// each next one grows it in order: when the distance squared between the centres is under max((r - R)^2, 1e-4), the
// larger of the two spheres is kept (the new one whole, with `stale` as the tail, unless the record's radius is the
// larger); otherwise the record moves towards the new centre and grows to cover both. `out` is read for its tail and
// written whole.
bool model_sphere(const float (*spheres)[4], const uint16_t* bone, int n, const float (*palette)[4][4],
                  const uint8_t stale[12], SphereRecord& out);

}   // namespace hl::math

#endif
