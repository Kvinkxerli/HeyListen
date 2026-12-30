// Copyright (C) 2026 Sacrappy

/* HeyListen native engine: the math kernels' C surface for the OS layer (engine/host/hl_math.c; hl/math/Bounds.h,
   hl/bridge/MathBridge.h). Every pointer is a host pointer to the guest's memory (or to scratch memory laid out the same).
   Each function writes its 32-byte box to out and returns 1, or returns 0 having written nothing when the inputs are
   not ones it is exact on (the OS layer then runs the translated code). */
#ifndef HL_C_MATH_H
#define HL_C_MATH_H

#include "hl/c/hl_bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 0x81746440: array = the vertex array's header (relative offset, count), xf = the precise transform, start = the
   starting bound (4 floats), out = the box */
int hl_math_vertex_set_box(const void *array, const void *xf, const void *start, void *out);
/* 0x81a040bc: body, xf = the precise transform, bias = the object holding the extents' bias, out = the box */
int hl_math_oriented_box_box(const void *body, const void *xf, const void *bias, void *out);
/* 0x80ba6d80: box = centre and half extents, m = the matrix's four columns, out = the box */
int hl_math_affine_box(const void *box, const void *m, void *out);
/* 0x800a8400, with its arguments as guest addresses (bounds = x0, holder = x1, sp = the stack pointer at the call) read
   through host->ptr: out = the 32-byte sphere record, holding the guest's record on entry, written whole on 1. Returns 0
   also when the bounds object has no record to write (the translated function then does nothing). */
int hl_math_model_sphere(const hl_guest_host *host, uint64_t bounds, uint64_t holder, uint64_t sp, void *out);

/* 0x817d9d80, the per-body box update (hl/math/BodyBox.h), with its arguments as guest addresses read through host->ptr:
   ctx = x0 (0: none), motion = x1, record = x2, prev = x3, body = x4, state = x5; global = the physics module's global
   object, start = the starting bound of 0x81746440; shape_kind = what the shape-type table gives for the body's shape:
   1 the convex vertex set's function, 2 the oriented box's, 3 the segment's (0x8174bb00), 0 another. Nothing is written to the game: the plan says
   what the function would leave (the body's 192 bytes and which it stores, and the records it appends to the thread's
   stream blocks); the OS layer writes it, or compares it after running the translation. Returns 1, or 0 with the
   reason in plan->decline (hl::math::BodyDecline). */
typedef struct {
    uint64_t ctx, motion, record, prev, body, state, global, start;
    int shape_kind;
    int swept;   /* 1: the swept cast (0x817d8c90) of a body with a shape box is answered (hl::math::swept_transform) */
} hl_math_body_args;
typedef struct {
    uint64_t block;            /* guest address of the block */
    uint32_t at;               /* the record's byte offset in it */
    uint32_t header;           /* the block's first word afterwards */
    uint32_t len;
    uint8_t rec[16];
} hl_math_body_append;
typedef struct {
    uint8_t body[192];
    uint8_t written[192];
    int appends;
    hl_math_body_append add[2];
    int decline;
} hl_math_body_plan;
int hl_math_body_box(const hl_guest_host *host, const hl_math_body_args *a, hl_math_body_plan *plan);
/* 0x81830268, the deactivation check (hl/math/Deact.h; physics-loops.md 35), with its arguments as guest addresses read
   through host->ptr: rec = x0 (16 bytes), motion = x1, params = x2, prev = x3, sq = x4, global = the physics module's
   global object. Nothing is written to the game: plan holds the record as the function leaves it, which of its bytes the
   function stores (bit i: byte i) and its result. Returns 1, or 0 with the reason in plan->decline
   (hl::math::DeactDecline: 1 a value outside the rules, 2 a static of the guest not initialised, 3 a saturating narrow).
   scalar 1: the named-scalar twin answers instead (A/B runs). */
typedef struct {
    uint64_t rec, motion, params, prev, sq, global;
    int scalar;
} hl_math_deact_args;
typedef struct {
    uint8_t rec[16];
    uint16_t stored;
    uint32_t result;
    int decline;
} hl_math_deact_plan;
int hl_math_deact(const hl_guest_host *host, const hl_math_deact_args *a, hl_math_deact_plan *plan);
/* 1: hl_math_body_box answers through the scalar function only (hl::math::body_box_update_scalar: every operation tested one
   at a time), the fast path's twin and the exact one; 0 (the default): the block form. For A/B runs. */
void hl_math_set_body_scalar(int on);

/* 0x8182dc20's step of one motion (hl/math/MotionStep.h; physics-loops.md 9.3), on host pointers: motion = its 128 bytes
   (or a copy), a / b = the two solver velocity entries, data = the solver step data, global = the physics module's
   global object. Nothing is written but plan: the motion as the step leaves it and what the rest of the function needs.
   Returns 1, or 0 with the reason in plan->decline (hl::math::MotionDecline: 1 values, 2 the modifier's path). */
typedef struct {
    uint8_t motion[128];
    int clamp_v, clamp_w;   /* the clamp records (kind 0, kind 1) the step appends */
    int n_path;             /* 0 none, 1 within the threshold, 2 W scaled, 3 W zeroed, 4 W and V zeroed */
    int moving;
    int body_flag;          /* 0x1000 or 0 */
    int still_record;       /* the deactivation's zero case: the motion's previous V and W all zero */
    float cell_pos[4];
    int32_t acc[4];
    int decline;
} hl_math_motion_plan;
int hl_math_motion_step(const void *motion, const void *a, const void *b, const void *data, const void *global,
                        hl_math_motion_plan *plan);

/* The same step cut where the function may call the integration modifier (hl/math/MotionStep.h): first = steps 1 to 5
   (mid gets the clamped differences, the new velocities, r times Q0 as four-lane vectors, and the records' flags), second
   = steps 6 to 9 and the cell position from the new velocities nv / nw as the modifier left them (motion = the motion's
   bytes as the function reads them then). Each computes with the Guard first and, when it gives up and ex is given, again
   with the translation's exact operations: 1 the fast path, 2 the exact one, 0 declined (only without ex). */
typedef struct {
    void *ctx;                                                   /* (the guest thread's context) */
    uint32_t (*f32)(void *ctx, int op, uint32_t a, uint32_t b);  /* op: 0 add, 1 sub, 2 mul, 3 div, 4 sqrt */
    uint64_t (*add64)(void *ctx, uint64_t a, uint64_t b);
    int fz;                                                      /* FPCR.FZ */
} hl_math_exact;
typedef struct {
    float cv[4], cw[4], nv[4], nw[4], rq0[4];
    int clamp_v, clamp_w, modifier, n_path;
} hl_math_motion_mid;
int hl_math_motion_first(const void *motion, const void *a, const void *b, const void *data, const void *global,
                         const hl_math_exact *ex, hl_math_motion_mid *mid);
int hl_math_motion_second(const void *motion, const void *a, const void *b, const void *data, const void *global,
                          const hl_math_motion_mid *mid, const float nv[4], const float nw[4], const hl_math_exact *ex,
                          hl_math_motion_plan *plan);
/* The common motion (A +24 clear, B bit 5 clear) in four-lane blocks, read and written in place (hl/math/MotionStep.h
   motion_fast): motion = the guest motion, a / b the velocity entries, data, global as above, fz = FPCR.FZ. Returns 1
   with the motion's stores done and plan's moving, still_record and cell_pos set; 0 having written nothing. */
int hl_math_motion_fast(void *motion, const void *a, const void *b, const void *data, const void *global, int fz,
                        hl_math_motion_plan *plan);
/* the accumulators' four lanes from the cell position as read back after the lookup and C.x (same returns) */
int hl_math_cell_lanes(const float pos[4], float cx, const hl_math_exact *ex, int32_t acc[4]);

/* 0x8182d2c0's step of one solver velocity slot (hl/math/SubStep.h; physics-loops.md 17): a / b = the two entries (32
   bytes each, read), data = the solver step data, g50 / c = the physics module's pairs at 0x83eb0a20 / 0x83eb0a30,
   half120 = the motion's half at +120 (read by the caller when B's bit 6 is set), extra = what R adds (0 nothing, 1 R,
   2 R times the motion's half, 3 that times the data's +0x98 pair for the callbacks: out->x). out gets the 24 bytes to store at A and at B. Returns 1 (the Guard), 2 (the exact
   operations; ex given), 0 (the Guard gave up and no ex). Nothing is written but out. */
typedef struct {
    float a[6], b[6];
    float x[4];   /* (extra 3, the callbacks: the vector they get; a holds A's bytes before it is added) */
    int n_path, clamp_w, clamp_v;
} hl_math_sub_out;
int hl_math_sub_step(const void *a, const void *b, const void *data, const float g50[2], const float c[2],
                     uint16_t half120, int extra, const hl_math_exact *ex, hl_math_sub_out *out);
/* after the callbacks: a (out->a) plus the data's +0x90 pair times x as they left it, into out (same returns) */
int hl_math_sub_after(const float a[6], const float x[4], const void *data, const hl_math_exact *ex, float out[6]);
/* the slot with A's word at +24 clear in one four-lane block, in place (hl::math::sub_step_fast): 1 written, 0 nothing */
int hl_math_sub_step_fast(void *a, void *b, const void *data, int fz);

/* 0x8177b2a0's normal rows of one record of the second form (hl/math/Solver.h; physics-loops.md 20): frame = the solver's
   frame (its stack pointer), rec = the record, imp = the impulses' output (read and written), v9 = the guest's v9 pair,
   mask_sum = the sum of the four words of the constant its compare is masked with, fz = the FPCR's FZ. Returns 1 (the
   frame, the cache and the impulses written; *last_w14 the guest's w14 after the last point), 0 having written nothing
   (*why: 1 the record's form, 2 too many points, 3 a value outside the rules). */
int hl_math_contact_rows(void *frame, const void *rec, void *imp, const float v9[2], uint32_t mask_sum, int fz,
                         uint32_t *last_w14, int *why);

/* the same function's inline rows of a record of the first form (no friction kind) of its bit 7 path (Solver.h contact_rows_f0;
   physics-loops.md 21): obj = the object the guest holds in x0 (its floats at +0 and +0xd0 scale the two-body target). Same
   returns. */
int hl_math_contact_rows_f0(void *frame, const void *rec, const void *obj, void *imp, uint32_t mask_sum, int fz,
                            uint32_t *last_w14, int *why);

/* 0x81785c60's search loop (Solver.h deferred_scan; physics-loops.md 22): the first of n 12-byte points (from items) with thr > d;
   returns 1 with *found (n when none), 0 when a value was outside the rules. Writes nothing. */
int hl_math_deferred_scan(const float v0[4], float w, float thr, const void *items, uint64_t n, int fz, uint64_t *found);

/* 0x817472e0, the support point of a small vertex set: set = the vertex array's header (relative offset, count), dir = the
   direction (4 floats), t = the guest's constants (read by the OS layer), out = 16 bytes: the vertex and its index word.
   Returns 0, writing nothing, when the inputs are not ones it is exact on. */
typedef struct {
    uint8_t jump[4];
    float pad;
    uint32_t index[4];
    uint32_t step[4];
    int8_t select[8];
} hl_math_support_tables;
int hl_math_support_point(const void *set, const void *dir, const hl_math_support_tables *t, void *out);
/* 0x817036a0: the placement of b (x2) relative to a (x1), both precise transforms (76 bytes); out = 80 bytes */
int hl_math_relative_transform(const void *a, const void *b, void *out);

/* 0x81c7f880, one pass of a cloth's bend constraints (hl/math/Cloth.h): count = w0, particles = x1 (changed in place),
   data = x2, constraints = x3, threshold = x4 (two floats), k = x5 (a float), global = the physics module's global
   object. Returns 1; or, without ex (hl_math_exact above), 0 with every particle as it was when a value is outside the
   Guard's rules (with ex such a pass is made again with the translation's exact operations). */
int hl_math_cloth_bend(int32_t count, void *particles, const void *data, const void *constraints, const void *threshold,
                       const void *k, const void *global, const hl_math_exact *ex);
/* 0x81b38800's loop, a cloth's three particle boxes (hl/math/Cloth.h): out = the 96 bytes the function stores at its
   object's +0x60, +0x70, +0x80, +0x90, +0xb0, +0xc0 (A min, A max, B min, B max, C min, C max). Returns 1 (0 only without ex
   and a value outside the rules). Nothing else is written. */
int hl_math_cloth_box(int32_t count, const void *p, const void *q, const void *words, const void *data, const void *big,
                      float r, const hl_math_exact *ex, void *out);
/* 0x81c86720's loop, one pass of a cloth's link constraints (hl/math/Cloth.h), k the stiffness; returns as above */
int hl_math_cloth_link(int32_t count, void *particles, const void *data, const void *constraints, float k,
                       const hl_math_exact *ex);

/* 0x81c7d2e0's loop, one pass of a cloth's bend link constraints (hl/math/Cloth.h), k the stiffness, global the physics
   module's global object (its pair at +0x50); returns as above */
int hl_math_cloth_bendlink(int32_t count, void *particles, const void *data, const void *constraints, float k,
                           const void *global, const hl_math_exact *ex);

/* 0x81c7bd00, one pass of a cloth's local range constraints (hl/math/Cloth.h RangeArgs): the set's constraints (count;
   weighted: the 20-byte kind), the particles (changed in place), the anchors (stride bytes an anchor) and the transform's
   four columns m, scaled and s (the radius factor), k0 and k1 the stiffness's two factors, global the physics module's
   global object (its float4 at +0x270, its pair at +0x50); returns as hl_math_cloth_bend */
typedef struct {
    int32_t count;
    int weighted;
    void *particles;
    const void *constraints;
    const void *anchors;
    uint32_t stride;
    const void *m;
    int scaled;
    float s, k0, k1;
    const void *global;
} hl_math_range;
int hl_math_cloth_range(const hl_math_range *r, const hl_math_exact *ex);

/* 0x81b8c000's capsule contact (hl/math/Capsule.h CapsuleArgs): the candidates' index list (count entries), the two
   float arrays and the particle data (16 bytes a particle), the particles and their previous positions (changed in
   place), the capsule's end points a and b, radius, one over the squared length, the friction's factor, the collidable's
   pivot, velocity and spin (float4 each), global the physics module's global object (its float4 at +0x60, the clamp, and
   at +0x270, the bias), fz the guest's flush-to-zero. Returns 0 when answered, else why it was declined (1: the list is not
   ascending, 2: a value outside the rules); nothing is written then. hl_math_capsule_ends: the end points from the
   record's float4s at +0x20, +0x30, +0x40, +0x50 under the transform's float4s at +0x20 and +0x30 (1: done, 0: declined) */
typedef struct {
    int32_t count;
    const void *list, *first, *second, *data;
    void *particles, *previous;
    float a[4], b[4];
    float radius, inv_l2, factor;
    float pivot[4], vel[4], spin[4];
    const void *global;
    int fz;
} hl_math_capsule;
int hl_math_cloth_capsule(const hl_math_capsule *c);
int hl_math_capsule_ends(const void *record20, const void *transform20, int fz, float *a, float *b);
/* the guest's single-precision sine (hl/math/Sinf.h) from the 232-byte table at its sign table: 0 declined, 1 *out is the
   answer, 2 the guest returns its argument unchanged; inexact: the narrowing lost a bit */
int hl_math_sinf(const void *table, float y, float *out, int *inexact);
/* the candidate box 0x81b507e0 makes (hl/math/Capsule.h capsule_box): the record's float4s at +0x20 .. +0x50, the transform's at
   +0x20 and +0x30, the 16-byte start vector, the transform's radius and the margin; lo and hi (float4 each) written; 1, or
   0: declined, nothing written */
int hl_math_capsule_box(const void *record20, const void *transform20, const void *start, float radius, float margin, int fz,
                        float *lo, float *hi);
/* one over the capsule's squared length as the guest's helper 0x81b50724 makes it from the end points a and b (1, or 0:
   declined) */
int hl_math_capsule_frame(const float *a, const float *b, int fz, float *inv_l2);

/* Havok Cloth's collide step, second mode: the two push loops (hl/math/Collide1.h). The candidates' indices, the particles
   (16 bytes each, changed in place), the cloth data's 16-byte records, the thickness scale, the capsule's ends, radius and
   one over its squared length, the ten tables (edge family: t310 t2b0 t2a0 t270 t260; segment family: t300 t290 t280 t250 t240),
   segments (run the segment family), fz. Returns 0 when answered (flags: the FPSR bits the guest raises; pushed; changed:
   how many distinct particles changed), else why it was declined (1: a value outside the rules, 2: a degenerate triangle);
   nothing is changed then. */
typedef struct {
    int32_t count;
    const void *list;
    void *particles;
    const void *data;
    float margin_scale;
    float a[4], b[4], radius, inv_l2;
    const void *t310, *t2b0, *t2a0, *t270, *t260, *t300, *t290, *t280, *t250, *t240;
    int segments, fz;
    int plain;   /* 1: only the plain form (every operation NaN-carrying), for A / B */
    uint32_t flags;
    int32_t pushed, changed;
    int fast;    /* out: the clean-operation form answered */
    uint32_t fast_why, fast_word;   /* out: when it did not, why (hl/math/Collide1.h) and the odd fourth-lane word */
} hl_math_collide1;
int hl_math_collide1_apply(hl_math_collide1 *c);
/* the particles the last answered call changed (indices; n of them), valid until the next call on this thread */
const uint32_t *hl_math_collide1_changed(int32_t *n);

/* 0x81c88940's loop, one pass of a cloth's stretch link constraints (hl/math/Cloth.h), k the stiffness; returns as above */
int hl_math_cloth_stretch(int32_t count, void *particles, const void *constraints, float k, const hl_math_exact *ex);

/* 0x81ce6500's loop, a cloth's mesh bone deform (hl/math/Cloth.h BoneDeformArgs): the deformer's entries (count) and
   64-byte records, the mesh's particles and triangles' index bytes, the output frames (written: 64 bytes at out + an
   entry's low half), global the physics module's global object (its float4 at +0x160, its float at +0x60); returns as
   hl_math_cloth_bend */
typedef struct {
    int32_t count;
    const void *entries;
    const void *records;
    const void *particles;
    const void *tri;
    void *out;
    const void *global;
} hl_math_bone;
int hl_math_bone_deform(const hl_math_bone *b, const hl_math_exact *ex);

/* the skinning matrix kernel 0x81cdff40 (hl/math/Skin.h): count matrices of 64 bytes at in, each times the palette matrix its 16-bit
   index names, then times the post matrix, into out (which may be in itself). Returns 0 done, 1 the buffers overlap otherwise,
   2 a value outside the rules; nothing is written for 1 and 2. */
int hl_math_skin(int32_t count, const void *index, const void *in, const void *palette, const void *post, void *out, int fz);

/* 0x808226e0's occlusion rasterizer, the cells' rectangles into tiles and the Hi-Z pyramid (hl/math/OccRaster.h OccArgs, field for
   field; siantm's Longshot a5cae004d is the reference). Returns 0 done (tiles, mips and the out fields written), 1 a layout
   or constant the kernel does not know, 2 a value outside the rules; nothing is written for 1 and 2. */
typedef struct {
    int32_t grid_w, grid_h, tile_w, tile_h;
    uint32_t x_cnt, z_cnt, mip_cap, mip_desc_cnt, full_mask, flag_mask, flag_hi_bit;
    uint8_t tile_dim, n_mips, max_mip_cfg, interior;
    float y_min, y_max, height_step, far_depth, far_scale, cull_min_z, clamp_depth_min, flag_depth_thresh, bias;
    float sw, sw_m1, sh, sh_m1;
    float vx[4], vy[4], vz[4], vw[4];
    int32_t screen_h;
    const float *heights;
    const uint8_t *cell_flags;
    const uint8_t *x_bounds;
    const uint8_t *z_bounds;
    const uint8_t *mip_descs;
    uint8_t *tiles;
    uint8_t *mips;
    uint32_t pixel_count;
    float stats[4];
    float global_min, global_max;
    uint8_t global_flags, max_mip_out;
    uint32_t cells_kept;
} hl_math_occ;
int hl_math_occ_raster(hl_math_occ *o);

/* The calling thread's reason the last declining kernel gave up (hl::math::Why: 0 none; see hl/math/Exact.h), cleared
   by the call; values gets the operation's operands and result (bits). */
int hl_math_last_why(uint64_t values[3]);

#ifdef __cplusplus
}
#endif
#endif
