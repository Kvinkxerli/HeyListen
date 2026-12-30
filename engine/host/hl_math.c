// Copyright (C) 2026 Sacrappy

/* (HeyListen native engine) The OS layer's side of hl::math (engine/native, hl/c/hl_math.h;
   docs/native-engine/physics-loops.md section 8): small numeric kernels of the physics and actor loops answered natively,
   bit for bit, and the differential check that proves it.

   Units (names for HL_MATH_UNITS):
     u2      0x81a040bc  a body's world box from its oriented box (with 0x8170341c), reached through a pointer: HL_ANSWER
     affine  0x80ba6d80  a centre / half-extents box under a 3x4 matrix, called directly: HL_GATE
     u1      0x81746440  the box of a convex vertex set under a precise transform, called directly: HL_GATE
     sphere  0x800a8400  a model's bounding sphere over its bones' spheres, called directly: HL_GATE
     u3      0x817d9d80  the per-body box update of the solver's last substep (u1, u2 and the segment's box inside),
                         called directly: HL_GATE; it writes through pointers it computes (run_body)
     support 0x817472e0  the support point of a 1 to n vertex set along a direction (narrow phase), called directly (a thunk
                         tail-calls it): HL_GATE; its answer is 16 bytes
     bend    0x81c7f880  one pass of Havok Cloth's bend constraints, particles moved in place, called directly: HL_GATE
                         (run_bend)
     link    0x81c86720  one pass of Havok Cloth's link constraints (the loop native, the phive timer around it called as the
                         guest does), reached through a pointer: HL_ANSWER (run_link)
     clothbox 0x81b38800 a cloth's three particle boxes (the phive timer around the loop called as the guest does), called
                         directly: HL_GATE (run_clothbox)
     bendlink 0x81c7d2e0 one pass of Havok Cloth's bend link constraints (link's pattern: run_linkset), reached through a
                         pointer: HL_ANSWER
     range   0x81c7bd00  one pass of Havok Cloth's local range constraints, particles moved in place, called directly:
                         HL_GATE (run_range)
     stretch 0x81c88940  one pass of Havok Cloth's stretch link constraints (link's pattern), reached through a pointer:
                         HL_ANSWER
     bonedeform 0x81ce6500 Havok Cloth's mesh bone deform (a frame from each listed triangle of particles; the phive timer
                         around it called as the guest does), reached through a pointer: HL_ANSWER (run_bone)
     collide 0x81b5a3c0  Havok Cloth's collide and solve, its mode 0 calls (the candidate scan, the arrays, its call of
                         0x81b8c000 and the frees: no arithmetic but compares), called directly: HL_GATE (run_collide);
                         the check compares what the call hands 0x81b8c000 (build ph3b, the four scenes: no mismatch)
     relxf   0x817036a0  the placement of one precise transform relative to another (narrow phase), called directly:
                         HL_GATE; its answer is 80 bytes
     sil     0x8182dc20  subIntegrateLastStep (u3's caller), called directly: HL_GATE; the whole function for the solver
                         task's calls, its callees called as the guest calls them (run_sil, sil_native); its check
                         replays the call on the entry state and compares every byte it may write
     solver  0x8177b2a0  the contact solver's solveJacobians, the calls whose records all only advance the impulse pointer (60 % of
                         the calls, 8 % of its time), reached through a pointer: HL_ANSWER (run_solver); its check compares the
                         stored pointer, x0, the registers and every record header and velocity entry named
     solskip 0x8177b2a0  the same records inside the other calls: runs of them taken at once from the lift hook at the record loop's
                         head (sk_hook); exact (checked against the translation's own walk), no measurable gain: off
     rows    0x8177b2a0  the same function's normal rows of a record of the second form (flags 0x100, one body moving, no friction),
                         from the lift hook at 0x8177b9d0 that may jump to 0x8177cbc8 (rows_hook); its check compares the frame, the
                         impulses and the registers where the translation reaches 0x8177cbc8
     capsule 0x81b8c000  the collide step's solver leaf for a capsule (kind byte 0, the only kind the game uses): the transform of its
                         two points, the helper's arithmetic, then each candidate pushed out of the capsule, particles and
                         previous positions in place (cap_go, from the gate of 0x81b8c000 that run_solve answers); its check runs
                         the native pass, puts the rows back, runs the translation and compares the rows and the FPSR
     subint  0x8182d2c0  subIntegrate, the solver's non-last substeps (the slots' arithmetic native, the phive timer around
                         it and the motion callbacks called as the guest does), called directly: HL_GATE (run_subint); its
                         check replays the call and compares the two arrays' entries of the range
     skin    0x81cdff40  the skinning step's matrix kernel: each 4x4 matrix times the palette matrix its index names, times a post
                         matrix (run_skin, from the gate of 0x81cdff40, physics-loops.md 39); its check puts the input back, runs the
                         translation and compares the output matrices and the FPSR
   A call takes the native path only when the thread's guest FPCR has no bit but FZ set and the kernel finds every value
   ordinary (hl/math/Exact.h); otherwise ("declined") the translated function runs, as before.

     HL_MATH=0        nothing native
     HL_MATH=1        every validated unit native (the default; a unit is validated by the check below, see `validated`)
     HL_MATH_UNITS=u1,affine   these units native instead of the validated ones (while developing; "all": every unit)
     HL_MATH_CHECK=1  the differential check, on every unit (or those of HL_MATH_UNITS): each call computes the native
                      answer into scratch, then runs the translated function for real (a gate calls the lifted function
                      again under a per-thread bypass; an answered pointer calls hl_translated), and compares the 32 bytes
                      it wrote. The game gets the translated results only. Counts and the first mismatches, with their
                      inputs and both outputs, go to the log
     HL_MATH_LOG=1    the counters every 10 s (always with the check)
     HL_MATH_PROBE_CLOTH=1  count what Havok Cloth's collide and solve 0x81b5a3c0 is called with (a measurement)
     HL_MATH_PROBE_SOLVER=1 count what the contact solver's solveJacobians 0x8177b2a0 is given and which of its loops run
                      (a measurement)
     HL_MATH_TIME=1   every unit's gate up and each call timed whole, native or translated (a measurement: timed())
     HL_MATH_OCC=1    the occlusion rasterizer 0x808226e0 native (unit "occ", native by default; =0 off; checked under HL_MATH_CHECK=1)
   The counters also say which FPCR values the calls came with (the open question of physics-loops.md 4.1). */
#include "hl_host.h"
#include "hl/c/hl_math.h"
#include "hl_guest.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emmintrin.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define HL_MATH_DEFAULT 1
#define FPCR_FZ (1ull << 24)
#define FPSR_IXC 0x10ull
#define BOX_BIAS_PTR 0x84ca4680ULL   /* (a global pointer: 0x81a040bc adds the two floats at its +80 to every extent) */
#define VERTEX_START 0x83eb0c20ULL   /* (the starting bound 0x81746440 loads: Havok's large float in four lanes) */
enum { LOG_FIRST = 10, SNAP = 512, SPANS = 6 };

typedef struct { uint64_t at; uint32_t n; } Span;   /* guest bytes a call reads, logged with a mismatch */

enum { WHYS = 14, BODY_DECLINES = 6, OTHER_SHAPES = 8 };
/* (hl::math::Why and hl::math::BodyDecline, in their order) */
static const char *const why_name[WHYS] = {"none", "input-nan-inf", "input-subnormal", "sum-tiny", "sum-overflow",
                                           "mul-underflow", "mul-overflow", "fma-midpoint", "fma-range", "div-range",
                                           "sqrt-range", "narrow-tiny", "narrow-overflow", "est-range"};
static const char *const body_decline_name[BODY_DECLINES] = {"none", "values", "shape", "cast", "no-ctx", "block-full"};

typedef struct {
    const char *name;
    uint64_t guest;
    int validated;                        /* native under HL_MATH=1: zero mismatches over full runs in the three scenes */
    int out_len;                          /* the bytes the function writes at out_at (0: 32) */
    int (*native)(const Ctx *c, void *out);   /* the answer into out: 1, or 0 when the kernel declines */
    uint64_t (*out_at)(const Ctx *c);      /* where the function writes its 32 bytes */
    int (*inputs)(const Ctx *c, Span *s);  /* what it reads (at most SPANS ranges) */
    volatile int *gate;                    /* its gate's switch; NULL: answered through the pointer */
    A64Fn translated;
    int native_on, check_on;
    volatile LONG64 calls, answered, declined_fpcr, declined_inputs, compared, mismatches, fpsr_differs;
    volatile LONG64 why[WHYS];             /* declined by the value rules: which rule (hl_math_last_why) */
    volatile LONG64 body[BODY_DECLINES];   /* (u3) declined, by reason */
    volatile LONG64 other_fn[OTHER_SHAPES][2];   /* (u3) shape box functions not answered: address, calls */
    volatile LONG fpcr_or, fpcr_and, logged, why_logged;
} Unit;

/* ---- the units: where their inputs and outputs are as the function receives them ---- */
static int u2_native(const Ctx *c, void *out) {
    return hl_math_oriented_box_box(GP(c->x[0]), GP(c->x[1]), GP(G64(BOX_BIAS_PTR)), out);
}
static uint64_t u2_out(const Ctx *c) { return c->x[2]; }
static int u2_inputs(const Ctx *c, Span *s) {
    s[0] = (Span){c->x[0] + 104, 4};
    s[1] = (Span){c->x[0] + 128, 64};
    s[2] = (Span){c->x[1], 76};
    s[3] = (Span){G64(BOX_BIAS_PTR) + 80, 8};
    return 4;
}

static int affine_native(const Ctx *c, void *out) { return hl_math_affine_box(GP(c->x[1]), GP(c->x[2]), out); }
static uint64_t affine_out(const Ctx *c) { return c->x[0]; }
static int affine_inputs(const Ctx *c, Span *s) {
    s[0] = (Span){c->x[1], 24};
    s[1] = (Span){c->x[2], 64};
    return 2;
}

static int u1_native(const Ctx *c, void *out) { return hl_math_vertex_set_box(GP(c->x[0]), GP(c->x[1]), GP(VERTEX_START), out); }
static uint64_t u1_out(const Ctx *c) { return c->x[2]; }
static int u1_inputs(const Ctx *c, Span *s) {
    const int32_t off = (int32_t)G32(c->x[0]), n = (int32_t)G32(c->x[0] + 4);
    s[0] = (Span){c->x[0], 8};
    s[1] = (Span){c->x[1], 76};
    s[2] = (Span){VERTEX_START, 16};
    s[3] = (Span){c->x[0] + (int64_t)off, off && n > 0 ? (uint32_t)(n < 32 ? n : 32) * 12 : 0};
    return 4;
}

static int sphere_native(const Ctx *c, void *out) { return hl_math_model_sphere(hl_host(), c->x[0], c->x[1], c->x[31], out); }
static uint64_t sphere_out(const Ctx *c) { return G64(c->x[0] + 56); }
static int sphere_inputs(const Ctx *c, Span *s) {
    const uint64_t d = G64(c->x[0]);
    s[0] = (Span){c->x[0], 64};
    s[1] = (Span){d, 96};
    s[2] = (Span){G64(d + 64), 8 * 16};
    s[3] = (Span){G64(c->x[0] + 56), 32};
    s[4] = (Span){c->x[31] - 28, 12};
    s[5] = (Span){c->x[1] + 32, 8};
    return 6;
}

/* ---- support (0x817472e0): the constants the function reads from its module's data, as the native side is given them ---- */
#define SUPPORT_JUMP 0x83eb4560ULL     /* (four bytes: the case by n & 3) */
#define SUPPORT_SELECT 0x83eb09b0ULL   /* (eight bytes: the three-vertex case's mask to index) */
#define SUPPORT_PAD_PTR 0x84ca4680ULL  /* (a pointer to a block holding the padding float at +0x30) */
#define SUPPORT_LANES_PTR 0x84cb8120ULL /* (a pointer to a block holding the step at +0x40 and the lane indices at +0x50) */
static int support_native(const Ctx *c, void *out) {
    hl_math_support_tables t;
    memcpy(t.jump, GP(SUPPORT_JUMP), 4);
    memcpy(t.select, GP(SUPPORT_SELECT), 8);
    memcpy(&t.pad, GP(G64(SUPPORT_PAD_PTR) + 0x30), 4);
    memcpy(t.step, GP(G64(SUPPORT_LANES_PTR) + 0x40), 16);
    memcpy(t.index, GP(G64(SUPPORT_LANES_PTR) + 0x50), 16);
    return hl_math_support_point(GP(c->x[0]), GP(c->x[1]), &t, out);
}
static uint64_t support_out(const Ctx *c) { return c->x[2]; }
static int support_inputs(const Ctx *c, Span *s) {
    const int32_t off = (int32_t)G32(c->x[0]), n = (int32_t)G32(c->x[0] + 4);
    s[0] = (Span){c->x[0], 8};
    s[1] = (Span){c->x[1], 16};
    s[2] = (Span){c->x[0] + (int64_t)off, off && n > 0 ? (uint32_t)(n < 17 ? n + 3 : 20) * 12 : 0};
    return 3;
}

static int relxf_native(const Ctx *c, void *out) { return hl_math_relative_transform(GP(c->x[1]), GP(c->x[2]), out); }
static uint64_t relxf_out(const Ctx *c) { return c->x[0]; }
static int relxf_inputs(const Ctx *c, Span *s) {
    s[0] = (Span){c->x[1], 76};
    s[1] = (Span){c->x[2], 76};
    return 2;
}

extern volatile int hl_gate_on_81c7bd00, hl_gate_on_81b38800, hl_gate_on_81c7f880, hl_gate_on_80ba6d80, hl_gate_on_81746440, hl_gate_on_800a8400, hl_gate_on_817d9d80, hl_gate_on_8182dc20, hl_gate_on_817036a0, hl_gate_on_817472e0, hl_gate_on_81b5a3c0, hl_gate_on_81b8c000, hl_gate_on_8182d2c0, hl_gate_on_85751760, hl_gate_on_81cdff40;
enum { U2, AFFINE, U1, SPHERE, U3, SIL, SUPPORT, RELXF, BEND, LINK, CLOTHBOX, BENDLINK, RANGE, STRETCH, BONEDEFORM, COLLIDE, SUBINT, SOLVER, SOLSKIP, ROWS, ROWS7, TAILCOPY, TAILSCAN, DEFSCAN, CAPSULE, COLLIDE1, CPROLOG, SINF, SKIN, OCC, UNITS };
/* validated: HL_MATH_CHECK=1 over full runs of kokiri-idle, castle-move and hyrule-walk (PC 3050, 2026-11-13) compared
   0.95 M (u2), 27 M (affine), 2.0 M (u1), 1.9 M (sphere) calls with no mismatch (physics-loops.md section 8); u3 over
   the three scenes on the main PC (2026-11-14): 1.01 M calls compared, no mismatch; sil (the whole function, replayed)
   over castle-move, kokiri-idle, hyrule-walk and the Market on the main PC (2026-12-01): 53,714 calls compared, no mismatch; bend and link
   (Havok Cloth) over the same four: 431,246 and 946,047 calls compared, no mismatch;
   clothbox over the same four (build ph1g): 829,207 calls, no mismatch; bendlink (build ph2a, Kokiri with the village
   save): no mismatch (physics-loops.md 14.5); range (build ph2c): no mismatch (14.6); stretch (build ph2d, the four corrected scenes): no mismatch
   (14.7); capsule (build jb4b, the four scenes: 2.13 M calls compared, no mismatch, physics-loops.md 35); subint (build ph4c, the four scenes): 195,181 calls compared, no mismatch (17.4); rows7, tailcopy and defscan (builds ph7c and
   ph7e, the four scenes): no mismatch (physics-loops.md 21, 22, 23); tailscan is by construction and off */
static Unit units[UNITS] = {
    [U2] = {.name = "u2", .guest = 0x81a040bcULL, .validated = 1, .native = u2_native, .out_at = u2_out,
            .inputs = u2_inputs},
    [AFFINE] = {.name = "affine", .guest = 0x80ba6d80ULL, .validated = 1, .native = affine_native, .out_at = affine_out,
                .inputs = affine_inputs, .gate = &hl_gate_on_80ba6d80},
    [U1] = {.name = "u1", .guest = 0x81746440ULL, .validated = 1, .native = u1_native, .out_at = u1_out,
            .inputs = u1_inputs, .gate = &hl_gate_on_81746440},
    [SPHERE] = {.name = "sphere", .guest = 0x800a8400ULL, .validated = 1, .native = sphere_native, .out_at = sphere_out,
                .inputs = sphere_inputs, .gate = &hl_gate_on_800a8400},
    /* (writes through pointers it computes: run_body below, not run) */
    [U3] = {.name = "u3", .guest = 0x817d9d80ULL, .validated = 1, .gate = &hl_gate_on_817d9d80},
    /* (the whole function: run_sil below) */
    [SIL] = {.name = "sil", .guest = 0x8182dc20ULL, .validated = 1, .gate = &hl_gate_on_8182dc20},
    /* (the narrow-phase leaves of physics-loops.md section 12: HL_MATH_CHECK clean in kokiri-idle, castle-move and
       hyrule-walk on the PC 3050, 2026-11-17: 1.8 M support and 0.18 M relxf calls compared, no mismatch) */
    [SUPPORT] = {.name = "support", .guest = 0x817472e0ULL, .validated = 1, .out_len = 16, .native = support_native, .out_at = support_out,
                 .inputs = support_inputs, .gate = &hl_gate_on_817472e0},
    [RELXF] = {.name = "relxf", .guest = 0x817036a0ULL, .validated = 1, .out_len = 80, .native = relxf_native, .out_at = relxf_out,
               .inputs = relxf_inputs, .gate = &hl_gate_on_817036a0},
    /* (Havok Cloth's bend constraints: in place, run_bend below) */
    [BEND] = {.name = "bend", .guest = 0x81c7f880ULL, .validated = 1, .gate = &hl_gate_on_81c7f880},
    /* (Havok Cloth's link constraints, reached through a pointer: run_link below) */
    [LINK] = {.name = "link", .guest = 0x81c86720ULL, .validated = 1},
    /* (Havok Cloth's particle boxes: run_clothbox below) */
    [CLOTHBOX] = {.name = "clothbox", .guest = 0x81b38800ULL, .validated = 1, .gate = &hl_gate_on_81b38800},
    /* (Havok Cloth's bend link constraints, reached through a pointer: run_bendlink, the link pattern) */
    [BENDLINK] = {.name = "bendlink", .guest = 0x81c7d2e0ULL, .validated = 1},
    /* (Havok Cloth's local range constraints: in place, run_range) */
    [RANGE] = {.name = "range", .guest = 0x81c7bd00ULL, .validated = 1, .gate = &hl_gate_on_81c7bd00},
    /* (Havok Cloth's stretch link constraints, reached through a pointer: run_stretch, the link pattern) */
    [STRETCH] = {.name = "stretch", .guest = 0x81c88940ULL, .validated = 1},
    /* (Havok Cloth's mesh bone deform, reached through a pointer: run_bone) */
    [BONEDEFORM] = {.name = "bonedeform", .guest = 0x81ce6500ULL, .validated = 0},
    /* (Havok Cloth's collide and solve, its mode 0 calls: run_collide, the whole function as sil's) */
    [COLLIDE] = {.name = "collide", .guest = 0x81b5a3c0ULL, .validated = 1, .gate = &hl_gate_on_81b5a3c0},
    /* (subIntegrate, the solver's non-last substeps: run_subint, the whole function as sil's) */
    [SUBINT] = {.name = "subint", .guest = 0x8182d2c0ULL, .validated = 1, .gate = &hl_gate_on_8182d2c0},
    /* (the contact solver's solveJacobians, reached through a pointer: run_solver, the calls whose records only advance
       the impulse pointer; checked, build ph5c: no mismatch) */
    [SOLVER] = {.name = "solver", .guest = 0x8177b2a0ULL, .validated = 1},
    /* (the same function's record loop, runs of report-only records skipped from a hook inside the translation: sk_hook) */
    [SOLSKIP] = {.name = "solskip", .guest = 0x8177b2a0ULL, .validated = 0},
    /* (the same function's normal rows of a record of the second form, from a hook inside the translation: rows_hook) */
    [ROWS] = {.name = "rows", .guest = 0x8177b2a0ULL, .validated = 1},
    /* (the same function's inline rows of a first-form record of its bit 7 path, from a hook inside the translation: rows7_hook) */
    [ROWS7] = {.name = "rows7", .guest = 0x8177b2a0ULL, .validated = 1},
    /* (the same function's copy of a record's impulses into its contact point, from a hook inside the translation: tailcopy_hook) */
    [TAILCOPY] = {.name = "tailcopy", .guest = 0x8177b2a0ULL, .validated = 1},
    /* (the same function's fire-modifier loops, the entries that cannot match stepped over from a hook: tailscan) */
    [TAILSCAN] = {.name = "tailscan", .guest = 0x8177b2a0ULL, .validated = 0},
    /* (the deferred rows' search loop, from a hook inside the translation of 0x81785c60: dl_hook) */
    [DEFSCAN] = {.name = "defscan", .guest = 0x81785c60ULL, .validated = 1},
    /* (the collide step's solver leaf for a capsule, kind 0: run_solve's native branch, cap_go; its gate is 0x81b8c000's, set in gates_extra) */
    [CAPSULE] = {.name = "capsule", .guest = 0x81b8c000ULL, .validated = 1},
    /* (Havok Cloth's collide and solve, its mode 1 calls: col1_native in run_collide, the same gate as collide's) */
    [COLLIDE1] = {.name = "collide1", .guest = 0x81b5a3c0ULL, .validated = 1},
    /* (the collide step's two prologue callees, the candidate box 0x81b507e0 and the set's key 0x81b37f00, answered inside the
       drivers of collide's modes 0 and 1: col_box, col_key; physics-loops.md 38) */
    [CPROLOG] = {.name = "cprolog", .guest = 0x81b507e0ULL, .validated = 1},
    /* (the libm single-precision sine, called directly from about a thousand sites: run_sinf through its gate; physics-loops.md 38) */
    [SINF] = {.name = "sinf", .guest = 0x85751760ULL, .validated = 1, .gate = &hl_gate_on_85751760},
    /* (the skinning matrix kernel, under the skinning step 0x81db9a40: skin_gate through its gate; physics-loops.md 39) */
    [SKIN] = {.name = "skin", .guest = 0x81cdff40ULL, .validated = 1, .gate = &hl_gate_on_81cdff40},
    /* (the software occlusion rasterizer's cell loop and Hi-Z pyramid, from a hook inside the translation of 0x808226e0: oc_hook;
       validated on the PC 3050 (2026-12-04, build o3053): the replay check compared 14,179 calls on Market, Field, Kakariko and Kokiri with no
       mismatch (and 12,590 more in the build before), 20 runs of 100 s native without a crash; about 380-420k ticks a call native against
       1.77-1.90M translated; HL_MATH_OCC=0 or HL_MATH_UNITS without occ turns it off) */
    [OCC] = {.name = "occ", .guest = 0x808226e0ULL, .validated = 1},
};

/* ---- switches ---- */
static int mode = HL_MATH_DEFAULT, check = 0, log_on = 0;
static int probe_cloth;
static int col1_plain;   /* (HL_MATH_COLLIDE1_PLAIN=1: mode 1's loops take only the plain form, for A / B and the check) */
static int skin_off;   /* (HL_MATH_SKIN=0: the skinning unit's gate stays in and declines every call, for A / B under HL_MATH_TIME) */
static int sinf_off;   /* (HL_MATH_SINF=0: the sine unit's gate stays in and declines every call: the translation, timed the same way, for A / B) */
static int probe_solver;
static void ps_report(void);
static void probe_report(void);
static void cap_report(void);
static void skn_report(void);
static void cp_report(void);
static void col1_report(void);
static void gates_extra(void);
static _Thread_local int bypass;   /* the check is running the translated function on this thread: its gate says 0 */
/* ---- HL_MATH_TIME=1: what a unit's call costs, native or translated (a measurement, off by default) ----
   Every unit's gate (or answer) is up; a call is timed whole (time stamp counter) from the gate's entry to its return: a
   unit answered natively counts in "native", a unit that is off (or a call it declined) runs the translated function
   under the gate and counts in "translated". Counts and mean ticks every 10 s with the other counters. One run with the
   units native and one with HL_MATH_UNITS naming none of them give the two sides on the same calls. */
static int time_on;
static int deact_mode = 0;    /* HL_MATH_DEACT=1: sil answers the deactivation check 0x81830268 natively (exact, checked, but not cheaper than the translation on the laptop: off by default); 2: its named-scalar twin answers (PHYS-L3) */
static int swept_cast = 1;    /* HL_MATH_SWEPT_CAST=0: u3 leaves the swept cast (0x817d8c90) to the translation (native since PHYS-L2) */
static int shape_boxes = 1;   /* HL_MATH_SHAPE_BOXES=0: u3 declines the shapes 0x81a011b0 and 0x818556f0 (native since PHYS-L) */
static int body_scalar;   /* HL_MATH_BODY_SCALAR=1: u3's every operation tested one at a time (the exact path, the check's twin) */
static volatile LONG64 t_calls[UNITS][2], t_ticks[UNITS][2];
static void col_time_report(void);
static void sv_time_report(void);
static void ct_report(void);
static void rw_report(void);
static void oc_report(void);
static void sc_report(void);
static void dl_report(void);
static void tc_report(void);
static void live_log(void);
static void bp_report(void);
static void time_report(void) {
    bp_report();
    col_time_report();
    sv_time_report();
    ct_report();
    rw_report();
    oc_report();
    sc_report();
    skn_report();
    for (int i = 0; i < UNITS; i++) {
        if (!t_calls[i][0] && !t_calls[i][1]) continue;
        hos_log("hl math time: %s: native %lld calls, %.0f ticks a call; translated %lld calls, %.0f ticks a call",
                units[i].name, (long long)t_calls[i][0], t_calls[i][0] ? (double)t_ticks[i][0] / t_calls[i][0] : 0.0,
                (long long)t_calls[i][1], t_calls[i][1] ? (double)t_ticks[i][1] / t_calls[i][1] : 0.0);
    }
}
static int timed(Unit *u, Ctx *c, int (*f)(Unit *, Ctx *)) {
    if (!time_on) return f(u, c);
    if (bypass) return 0;
    const uint64_t t0 = __builtin_ia32_rdtsc();
    int side = 0;
    if (!f(u, c)) {
        bypass = 1;
        u->translated(c);
        bypass = 0;
        side = 1;
    }
    const uint64_t t1 = __builtin_ia32_rdtsc();
    const int i = (int)(u - units);
    InterlockedIncrement64(&t_calls[i][side]);
    InterlockedAdd64(&t_ticks[i][side], (LONG64)(t1 - t0));
    static volatile LONG64 last;
    const int64_t now = hos_now_ns(), was = last;
    if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) time_report();
    return 1;
}


static const char *chosen;   /* HL_MATH_UNITS */

static int listed(const char *list, const char *name) {
    if (!strcmp(list, "all")) return 1;
    const size_t n = strlen(name);
    for (const char *p = list; *p;) {
        while (*p == ',' || *p == ' ') p++;
        size_t k = 0;
        while (p[k] && p[k] != ',' && p[k] != ' ') k++;
        if (k == n && !_strnicmp(p, name, n)) return 1;
        p += k;
    }
    return 0;
}

/* (a constructor: the gates' switches must be up before the game's first call for their units to be asked at all; the
   build and the lifted table are looked at once the game runs, in start()) */
__attribute__((constructor)) static void hl_math_switches(void) {
    const char *e = getenv("HL_MATH"), *k = getenv("HL_MATH_CHECK");
    mode = e && e[0] ? atoi(e) : HL_MATH_DEFAULT;
    check = k && atoi(k) == 1;
    log_on = check || getenv("HL_MATH_LOG") != NULL;
    chosen = getenv("HL_MATH_UNITS");
    {
        const char *pr = getenv("HL_MATH_PROBE_CLOTH");   /* (1: count what 0x81b5a3c0 is called with: run_probe_cloth) */
        probe_cloth = pr && atoi(pr) == 1;
        if (probe_cloth) atexit(probe_report);
        const char *ps = getenv("HL_MATH_PROBE_SOLVER");   /* (1: what 0x8177b2a0 is given, its loops: solver_probe_answer) */
        probe_solver = ps && atoi(ps) == 1;
        if (probe_solver) atexit(ps_report);
    }
    {
        const char *t = getenv("HL_MATH_TIME");   /* (1: every unit's call timed, native or translated: timed() below) */
        time_on = t && atoi(t) == 1;
        const char *bs = getenv("HL_MATH_BODY_SCALAR");   /* (1: u3 through the scalar Guard only: the exact path, for A/B and the check's twin) */
        body_scalar = bs && atoi(bs) == 1;
        const char *sb = getenv("HL_MATH_SHAPE_BOXES");   /* (0: u3 leaves the two shapes that end in 0x80825860 to the translation) */
        shape_boxes = !(sb && atoi(sb) == 0);
        const char *dm = getenv("HL_MATH_DEACT");   /* (1: native; 2: the scalar twin; default 0: the translation) */
        deact_mode = dm ? atoi(dm) : 0;
        const char *sf = getenv("HL_MATH_SINF");   /* (0: the sine's gate declines every call, for A / B under HL_MATH_TIME) */
        sinf_off = sf && atoi(sf) == 0;
        const char *sk = getenv("HL_MATH_SKIN");   /* (0: the skinning kernel's gate declines every call, for A / B under HL_MATH_TIME) */
        skin_off = sk && atoi(sk) == 0;
        const char *cp1 = getenv("HL_MATH_COLLIDE1_PLAIN");
        col1_plain = cp1 && atoi(cp1) != 0;
        const char *sw = getenv("HL_MATH_SWEPT_CAST");   /* (0: the swept cast stays with the translation) */
        swept_cast = !(sw && atoi(sw) == 0);
        hl_math_set_body_scalar(body_scalar);
    }
    if (chosen && !chosen[0]) chosen = NULL;
    for (int i = 0; i < UNITS; i++) {
        Unit *u = &units[i];
        u->check_on = check && (!chosen || listed(chosen, u->name));
        u->native_on = !check && mode != 0 && (chosen ? listed(chosen, u->name) : u->validated);
        u->fpcr_and = -1;
        if (u->gate) *u->gate = u->native_on || u->check_on || time_on;
    }
    {
        const char *oc = getenv("HL_MATH_OCC");   /* (1: the occlusion rasterizer native (checked under HL_MATH_CHECK=1); 0: off; unset: native, or as HL_MATH_UNITS says) */
        if (oc && oc[0]) {
            Unit *u = &units[OCC];
            const int on = atoi(oc) == 1;
            u->native_on = on && !check && mode != 0;
            u->check_on = on && check;
        }
    }
    gates_extra();
}

static volatile LONG started;   /* 0: not yet, 1: done, 2: being done */
static void start(void) {
    for (;;) {
        const LONG s = started;
        if (s == 1) return;
        if (s == 0 && InterlockedCompareExchange(&started, 2, 0) == 0) break;
        Sleep(0);
    }
    const int supported = hl_supported_build();
    char line[512];
    int n = snprintf(line, sizeof line, "hl math:");
    for (int i = 0; i < UNITS; i++) {
        Unit *u = &units[i];
        if (!supported || !(u->translated = hl_translated(u->guest))) u->native_on = u->check_on = 0;
        if (u->gate) *u->gate = u->native_on || u->check_on || (time_on && u->translated);
        n += snprintf(line + n, sizeof line - n, " %s %s;", u->name, u->check_on ? "checked" : u->native_on ? "native" : "off");
    }
    gates_extra();
    if (!supported) snprintf(line + n, sizeof line - n, " (not the build the native engine's addresses are of)");
    else snprintf(line + n, sizeof line - n, " (HL_MATH=%d%s%s)", mode, chosen ? ", units " : "", chosen ? chosen : "");
    hos_log("%s", line);
    started = 1;
}

/* ---- the counters ---- */
static void report(int force) {
    static volatile LONG64 last;
    const int64_t now = hos_now_ns(), was = last;
    if (!force && (now - was < 10000000000LL || InterlockedCompareExchange64(&last, now, was) != was)) return;
    dl_report();
    oc_report();
    tc_report();
    cap_report();
    col1_report();
    cp_report();
    for (int i = 0; i < UNITS; i++) {
        const Unit *u = &units[i];
        if (!u->calls) continue;
        hos_log("hl math: %s: calls %lld native %lld declined %lld (fpcr %lld, inputs %lld) compared %lld mismatches %lld "
                "fpsr-differs %lld; fpcr bits in every call %#lx, in some %#lx",
                u->name, (long long)u->calls, (long long)u->answered, (long long)(u->declined_fpcr + u->declined_inputs),
                (long long)u->declined_fpcr, (long long)u->declined_inputs, (long long)u->compared,
                (long long)u->mismatches, (long long)u->fpsr_differs, (unsigned long)u->fpcr_and, (unsigned long)u->fpcr_or);
        char line[640];
        int n = 0;
        for (int w = 1; w < WHYS; w++)
            if (u->why[w]) n += snprintf(line + n, sizeof line - n, " %s %lld", why_name[w], (long long)u->why[w]);
        if (n) hos_log("hl math: %s: declined by rule:%s", u->name, line);
        n = 0;
        for (int w = 1; w < BODY_DECLINES; w++)
            if (u->body[w]) n += snprintf(line + n, sizeof line - n, " %s %lld", body_decline_name[w], (long long)u->body[w]);
        for (int k = 0; k < OTHER_SHAPES && n < 500; k++)
            if (u->other_fn[k][0])
                n += snprintf(line + n, sizeof line - n, "%s %#llx x%lld", k ? "," : "; other shape functions",
                              (unsigned long long)u->other_fn[k][0], (long long)u->other_fn[k][1]);
        if (n) hos_log("hl math: %s: declined:%s", u->name, line);
    }
}

/* the value rule a kernel gave up on, counted (and the first few logged with the operation's values) */
static void count_why(Unit *u) {
    uint64_t v[3];
    const int w = hl_math_last_why(v);
    if (w <= 0 || w >= WHYS) return;
    InterlockedIncrement64(&u->why[w]);
    if (InterlockedIncrement(&u->why_logged) <= 8)
        hos_log("hl math: %s declined: %s, operands %#llx %#llx result %#llx", u->name, why_name[w],
                (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2]);
}
static void report_at_exit(void) { report(1); }

static void hex(char *to, size_t cap, const uint8_t *p, size_t n) {
    size_t at = 0;
    for (size_t i = 0; i < n && at + 3 < cap; i++) at += snprintf(to + at, cap - at, "%s%02x", i && !(i & 3) ? " " : "", p[i]);
    to[at] = 0;
}

/* ---- one call ---- */

/* The check: native answer computed (mine), the translated function run for real, the 32 bytes at out compared. */
static void compare(Unit *u, Ctx *c, uint64_t out, const uint8_t *mine) {
    const int len = u->out_len ? u->out_len : 32;
    Span s[SPANS];
    uint8_t in[SNAP];
    int ns = 0;
    size_t used = 0;
    if (u->logged < LOG_FIRST) {   /* (the inputs as they were, should this call mismatch) */
        ns = u->inputs(c, s);
        for (int i = 0; i < ns; i++) {
            if (used + s[i].n > SNAP) s[i].n = (uint32_t)(SNAP - used);
            memcpy(in + used, GP(s[i].at), s[i].n);
            used += s[i].n;
        }
    }
    const uint64_t fpcr = c->fpcr, fpsr = c->fpsr | FPSR_IXC;
    bypass = 1;
    u->translated(c);
    bypass = 0;
    InterlockedIncrement64(&u->compared);
    if ((c->fpsr | FPSR_IXC) != fpsr) InterlockedIncrement64(&u->fpsr_differs);
    const uint8_t *theirs = (const uint8_t *)GP(out);
    if (!memcmp(theirs, mine, len)) return;
    InterlockedIncrement64(&u->mismatches);
    if (!ns || InterlockedIncrement(&u->logged) > LOG_FIRST) return;
    char a[256], b[256], h[1400];
    hex(a, sizeof a, theirs, len);
    hex(b, sizeof b, mine, len);
    hos_log("hl math: %s MISMATCH at out %#llx, fpcr %#llx: translated %s / native %s", u->name, (unsigned long long)out,
            (unsigned long long)fpcr, a, b);
    used = 0;
    for (int i = 0; i < ns; i++) {
        hex(h, sizeof h, in + used, s[i].n);
        hos_log("hl math: %s   input %d at %#llx: %s", u->name, i, (unsigned long long)s[i].at, h);
        used += s[i].n;
    }
}

/* 1 when the call was answered (natively, or by the check's run of the translated function); 0: run the translation */
static int run(Unit *u, Ctx *c) {
    if (bypass) return 0;
    /* (start() is safe from any thread; the unit's state is tested on every call, after it: a thread that read the gate's
       switch before another thread's start() turned the unit off must not go on, review B3) */
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    InterlockedIncrement64(&u->calls);
    InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
    InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
    /* (the scratch starts as the guest's 32 bytes: a kernel that writes part of them leaves the rest as they are) */
    const uint64_t out = u->out_at(c);
    uint8_t mine[96];
    const int len = u->out_len ? u->out_len : 32;
    int answered = 0;
    if (c->fpcr & ~FPCR_FZ) InterlockedIncrement64(&u->declined_fpcr);
    else if (!out || (memcpy(mine, GP(out), len), !u->native(c, mine))) {
        InterlockedIncrement64(&u->declined_inputs);
        count_why(u);
    } else if (u->check_on) {
        compare(u, c, out, mine);
        answered = 1;
    } else {
        memcpy(GP(out), mine, len);
        c->fpsr |= FPSR_IXC;   /* (sticky, and the translation sets it on any inexact operation: keeps its fast path open) */
        InterlockedIncrement64(&u->answered);
        answered = 1;
    }
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
        report(0);
    }
    return answered;
}

/* ---- u3: 0x817d9d80, the per-body box update of the last substep (physics-loops.md 6.3) ----
   Called once per body by 0x8182dc20. It writes the body (its transform, quantised speeds, flags and stored box) and
   appends records to the thread's stream blocks, through pointers it computes: the native side makes a plan (what the
   function would leave), which the native run writes and the check compares, byte for byte, after running the
   translation: the body's 192 bytes, the moved-bodies block's header word, and each record and header the plan
   appends. The shape's own box is reached through the shape-type table; the native unit answers the two shapes whose
   box functions are native (u1's convex vertex set through 0x8173e2ac, and u2) and declines the others. */
#define SHAPE_TABLE_PTR 0x84ca78c8ULL   /* (a pointer to the pointer to the shape-type table: 512-byte entries, box function at +24) */
#define CONVEX_BOX_FN 0x8173e2acULL
#define TABLE_SHAPE_FN 0x81a011b0ULL   /* (a table entry of six float4, its box under the body's transform: 0x80825860) */
#define SCALED_SHAPE_FN 0x818556f0ULL  /* (a box in the shape's floats, clipped to a cube: 0x80825860 then a clip) */
#define SEGMENT_BOX_FN 0x8174bb00ULL   /* (a two-vertex convex: the box of the segment plus the radius) */
static int shape_kind(Unit *u, uint64_t body) {
    if ((*(uint8_t *)GP(body + 140)) & 8) return 0;   /* (the inline path: no table) */
    const uint64_t shape = G64(body + 120);
    const uint64_t fn = G64(G64(G64(SHAPE_TABLE_PTR)) + ((uint64_t)(*(uint8_t *)GP(shape + 24)) << 9) + 24);
    if (fn == CONVEX_BOX_FN) return 1;
    if (fn == units[U2].guest) return 2;
    if (fn == SEGMENT_BOX_FN) return 3;
    if (shape_boxes && fn == TABLE_SHAPE_FN) return 4;
    if (shape_boxes && fn == SCALED_SHAPE_FN) return 5;
    for (int k = 0; k < OTHER_SHAPES; k++) {   /* (counted for the log: which functions the native unit leaves) */
        const LONG64 was = InterlockedCompareExchange64(&u->other_fn[k][0], (LONG64)fn, 0);
        if (was == 0 || (uint64_t)was == fn) {
            InterlockedIncrement64(&u->other_fn[k][1]);
            break;
        }
    }
    return 0;
}

static void body_mismatch(Unit *u, const Ctx *in, const char *what, const uint8_t *theirs, const uint8_t *mine, int n,
                          const uint8_t *before) {
    InterlockedIncrement64(&u->mismatches);
    if (InterlockedIncrement(&u->logged) > LOG_FIRST) return;
    char a[400], b[400], h[400];
    for (int off = 0; off < n; off += 64) {
        const int k = n - off < 64 ? n - off : 64;
        if (!memcmp(theirs + off, mine + off, k)) continue;
        hex(a, sizeof a, theirs + off, k);
        hex(b, sizeof b, mine + off, k);
        hos_log("hl math: u3 MISMATCH %s +%d, fpcr %#llx: translated %s / native %s", what, off,
                (unsigned long long)in->fpcr, a, b);
        if (before) {
            hex(h, sizeof h, before + off, k);
            hos_log("hl math: u3   before %s", h);
        }
    }
}

/* (the u3 call's counters, batched: the calls, the answers and the FPCR bits seen were four locked operations a call on lines
   every executor thread writes; the unit's totals are now added from a thread's own counts every 256 calls, and the FPCR masks
   only when this thread sees a bit it has not seen. Only the counters' timing changes: with the log or the check on, the
   exact per-call counts are kept as before) */
static _Thread_local struct { uint32_t n; LONG64 calls, answered; uint32_t or_seen, and_seen; } u3c = {.and_seen = ~0u};
static void u3_flush(Unit *u) {
    if (u3c.calls) InterlockedAdd64(&u->calls, u3c.calls);
    if (u3c.answered) InterlockedAdd64(&u->answered, u3c.answered);
    u3c.calls = u3c.answered = 0;
    u3c.n = 0;
}
/* HL_MATH_TIME=1: where a u3 call's ticks go (a measurement), per thread slot, no shared line: the shape lookup and the arguments
   (BP_KIND), the native function with its copies in and out (BP_BOX), the writes into the guest (BP_WRITE) */
enum { BP_KIND, BP_BOX, BP_WRITE, BP_CALLS, BP_N };
static volatile LONG64 bp_ticks[64][8];
static volatile LONG bp_slots;
static _Thread_local int bp_slot = -1;
static void bp_add(int phase, uint64_t t) {
    if (bp_slot < 0) bp_slot = (InterlockedIncrement(&bp_slots) - 1) & 63;
    bp_ticks[bp_slot][phase] += (LONG64)t;
}
static void bp_report(void) {
    LONG64 sum[BP_N] = {0};
    for (int i = 0; i < 64; i++)
        for (int k = 0; k < BP_N; k++) sum[k] += bp_ticks[i][k];
    if (!sum[BP_CALLS]) return;
    hos_log("hl math time: u3 phases, %lld answered calls: shape lookup and arguments %.0f, native function and copies %.0f, "
            "writes %.0f ticks a call", (long long)sum[BP_CALLS], (double)sum[BP_KIND] / sum[BP_CALLS],
            (double)sum[BP_BOX] / sum[BP_CALLS], (double)sum[BP_WRITE] / sum[BP_CALLS]);
}

static int run_body(Unit *u, Ctx *c) {
    if (bypass) return 0;
    /* (start() is safe from any thread; the unit's state is tested on every call, after it: a thread that read the gate's
       switch before another thread's start() turned the unit off must not go on, review B3) */
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    if (log_on) {
        InterlockedIncrement64(&u->calls);
        InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
        InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
        report(0);
    } else {
        const uint32_t f = (uint32_t)c->fpcr;
        u3c.calls++;
        if ((u3c.or_seen | f) != u3c.or_seen) {
            u3c.or_seen |= f;
            InterlockedOr(&u->fpcr_or, (LONG)f);
        }
        if ((u3c.and_seen & f) != u3c.and_seen) {
            u3c.and_seen &= f;
            InterlockedAnd(&u->fpcr_and, (LONG)f);
        }
        if (++u3c.n >= 256) u3_flush(u);
    }
    if (c->fpcr & ~FPCR_FZ) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    const uint64_t p0 = time_on ? __builtin_ia32_rdtsc() : 0;
    const hl_math_body_args args = {.ctx = c->x[0], .motion = c->x[1], .record = c->x[2], .prev = c->x[3],
                                    .body = c->x[4], .state = c->x[5], .global = G64(BOX_BIAS_PTR),
                                    .start = VERTEX_START, .shape_kind = shape_kind(u, c->x[4]), .swept = swept_cast};
    static _Thread_local hl_math_body_plan plan;
    const uint64_t p1 = time_on ? __builtin_ia32_rdtsc() : 0;
    if (!hl_math_body_box(hl_host(), &args, &plan)) {
        InterlockedIncrement64(&u->declined_inputs);
        if (plan.decline > 0 && plan.decline < BODY_DECLINES) InterlockedIncrement64(&u->body[plan.decline]);
        if (plan.decline == 1) count_why(u);
        return 0;
    }
    uint8_t *body = (uint8_t *)GP(args.body);
    if (u->check_on) {
        uint8_t before[192];
        memcpy(before, body, 192);
        const uint64_t block1 = args.ctx ? G64(args.ctx + 1568) : 0;
        uint32_t want1 = block1 ? G32(block1) : 0;
        for (int i = 0; i < plan.appends; i++)
            if (plan.add[i].block == block1) want1 = plan.add[i].header;
        const uint64_t fpsr = c->fpsr | FPSR_IXC;
        bypass = 1;
        u->translated(c);
        bypass = 0;
        InterlockedIncrement64(&u->compared);
        if ((c->fpsr | FPSR_IXC) != fpsr) InterlockedIncrement64(&u->fpsr_differs);
        if (memcmp(body, plan.body, 192)) body_mismatch(u, c, "body", body, plan.body, 192, before);
        else if (block1 && G32(block1) != want1) {
            const uint32_t got = G32(block1);
            body_mismatch(u, c, "block header", (const uint8_t *)&got, (const uint8_t *)&want1, 4, NULL);
        } else
            for (int i = 0; i < plan.appends; i++) {
                const hl_math_body_append *a = &plan.add[i];
                const uint8_t *at = (const uint8_t *)GP(a->block);
                if (G32(a->block) != a->header || memcmp(at + a->at, a->rec, a->len)) {
                    uint8_t mine[20], theirs[20];
                    memcpy(mine, &a->header, 4);
                    memcpy(mine + 4, a->rec, 16);
                    memcpy(theirs, at, 4);
                    memcpy(theirs + 4, at + a->at, 16);
                    body_mismatch(u, c, i ? "append 2" : "append 1", theirs, mine, 4 + (int)a->len, NULL);
                    break;
                }
            }
        return 1;
    }
    const uint64_t p2 = time_on ? __builtin_ia32_rdtsc() : 0;
    for (int i = 0; i < 192;) {   /* (the bytes the function stores, in runs) */
        if (!plan.written[i]) { i++; continue; }
        int j = i;
        while (j < 192 && plan.written[j]) j++;
        memcpy(body + i, plan.body + i, j - i);
        HOS_WRITTEN(body + i, j - i);
        i = j;
    }
    for (int i = 0; i < plan.appends; i++) {
        const hl_math_body_append *a = &plan.add[i];
        uint8_t *at = (uint8_t *)GP(a->block);
        memcpy(at + a->at, a->rec, a->len);
        memcpy(at, &a->header, 4);
        HOS_WRITTEN(at + a->at, a->len);
        HOS_WRITTEN(at, 4);
    }
    c->fpsr |= FPSR_IXC;
    if (log_on) InterlockedIncrement64(&u->answered);
    else u3c.answered++;
    if (time_on) {
        const uint64_t p3 = __builtin_ia32_rdtsc();
        bp_add(BP_KIND, p1 - p0);
        bp_add(BP_BOX, p2 - p1);
        bp_add(BP_WRITE, p3 - p2);
        bp_add(BP_CALLS, 1);
    }
    return 1;
}

/* ---- sil: 0x8182dc20, subIntegrateLastStep (physics-loops.md 9) ----
   The native driver of the whole function for the solver task's calls (0x8182f860's: return address 0x8182f958, x7 0),
   in the guest's order: each motion's step is native (hl_math_motion_first / _second: the Guard, or the translation's
   exact operations when a value is outside its rules, so a call never gives up half-way), the records it appends are
   written here, and every function it calls is called as the guest calls it, from a frame laid out as the guest's
   (0x530 bytes below the caller's stack pointer, the cell cache, the chunk and the temporaries at the guest's offsets):
   the profiler hooks, the work-range dealer, the cell set-up and lookup, the integration modifier, the deactivation
   check, the block allocator, u3 (0x817d9d80, native itself) and the frees of the cell cache. Declined (the translation
   runs), before anything is written: the other callers and the stream-range path (x7), an FPCR with a bit but FZ, Havok's
   own profiler switched on, a motion callback list with a mask, a count out of range.
   The check (HL_MATH_CHECK=1, unit "sil") replays: the bytes the function may write are copied, the native driver runs
   (the profiler hooks left out; the accumulator cells it adds to are logged, the table being one of several threads'
   tables side by side), its results are kept and the entry state put back (the logged additions taken off), the
   translation runs for real on it and both results are compared byte for byte; the translation's stay. The listener
   bits (atomic ORs of the same bits) are not put back. A call that took a new stream block is not compared (counted). */
#define SIL_RETURN 0x8182f958ULL       /* (the return address of 0x8182f860's call, the solver task's path) */
#define SIL_PROFILER_FLAG 0x84cb83b0ULL /* (a pointer to Havok's profiler switch, a byte) */
#define SIL_ALLOCATOR 0x84cb8168ULL     /* (a pointer to the heap object the cell cache's arrays are freed to) */
#define SIL_NAME_IN 0x83cd977aULL       /* (the phive timer's names, at entry and exit) */
#define SIL_NAME_OUT 0x83d0a419ULL
#define SIL_FRAME 0x530u                /* (the guest's frame: 0xa0 of saved registers, then 0x490) */
enum { SIL_MAX = 4096 };
enum {
    H_CALLS, H_OTHER_CALLER, H_FPCR, H_PROFILER_ON, H_CALLBACK_MASK, H_BIG, H_NATIVE, H_MOTIONS, H_EXACT_A, H_EXACT_B,
    H_MODIFIER, H_CLAMP_V, H_CLAMP_W, H_N_PATH, H_BIT5, H_MOVING, H_DEACT_CALL, H_DEACT_ZERO, H_CELL_RECORD, H_NEW_BLOCK,
    H_PROFILER_RACE, H_COMPARED, H_CHECK_SKIPPED, H_MISMATCH, H_FAST, H_DEACT_NATIVE, H_DEACT_VALUES, H_DEACT_GUARD,
    H_DEACT_SAT, H_DEACT_COMPARED, H_DEACT_MISMATCH, H_COUNT
};
static const char *const sil_name[H_COUNT] = {
    "calls", "other-caller", "fpcr", "profiler-on", "callback-mask", "big", "native", "motions", "exact-a", "exact-b",
    "modifier", "clamp-v", "clamp-w", "n-path", "bit5", "moving", "deact-call", "deact-zero", "cell-record",
    "new-block", "profiler-race", "compared", "check-skipped", "mismatches", "fast", "deact-native", "deact-values", "deact-guard",
    "deact-saturate", "deact-compared", "deact-mismatch"};
static volatile LONG64 sil_hist[H_COUNT];
static volatile LONG sil_logged, sil_targets_logged;
static void sil_count(int h) { InterlockedIncrement64(&sil_hist[h]); }

static void sil_report(void) {
    if (!sil_hist[H_CALLS]) return;
    char line[1400];
    int n = 0;
    for (int h = 0; h < H_COUNT && n < (int)sizeof line - 40; h++)
        n += snprintf(line + n, sizeof line - n, " %s %lld", sil_name[h], (long long)sil_hist[h]);
    hos_log("hl math: sil:%s", line);
}

/* the translation's exact operations, on the calling guest thread's context (hl_math_exact) */
static uint32_t sil_f32(void *ctx, int op, uint32_t a, uint32_t b) {
    Ctx *c = (Ctx *)ctx;
    switch (op) {
    case 0: return (uint32_t)recomp_fpe_add32(c, a, b);
    case 1: return (uint32_t)recomp_fpe_sub32(c, a, b);
    case 2: return (uint32_t)recomp_fpe_fma32(c, a, b, (a ^ b) & 0x80000000u);   /* (FMUL, as the translation's fallback) */
    case 3: return (uint32_t)recomp_fpe_div32(c, a, b);
    case 5: return (uint32_t)recomp_fp_estimate(c, a, 32, 1);   /* (FRSQRTE) */
    case 6: return (uint32_t)recomp_fpe_rsqrts32(c, a, b);      /* (FRSQRTS: (3 - a b) / 2, one rounding) */
    default: return (uint32_t)recomp_fpe_sqrt32(c, a);
    }
}
static uint64_t sil_add64(void *ctx, uint64_t a, uint64_t b) { return recomp_fpe_add64((Ctx *)ctx, a, b); }

/* (the check's log of the accumulator cells a native run added to: they are known only from the lookups) */
enum { SIL_ACC_LOG = 8192 };
typedef struct {
    int n;
    struct { uint64_t at; uint64_t add[4]; } e[SIL_ACC_LOG];
    uint64_t after[SIL_ACC_LOG][4];
} SilAccLog;

typedef struct {
    Ctx *c;
    uint64_t sp, fp;        /* the guest frame */
    uint64_t T, I, D, G, P;
} Sil;

/* a guest call from the frame, with the guest's return address */
/* HL_MATH_TIME=1: the functions a native driver calls (sil's, collide's), timed whole by address (a measurement, PHYS-L): calls and ticks */
enum { SC_N = 32 };
static volatile LONG64 sc_fn[SC_N];
static volatile LONG64 sc_t[SC_N][2];
static void sc_note(uint64_t fn, uint64_t ticks) {
    for (int k = 0; k < SC_N; k++) {
        const LONG64 was = InterlockedCompareExchange64(&sc_fn[k], (LONG64)fn, 0);
        if (was == 0 || (uint64_t)was == fn) {
            InterlockedIncrement64(&sc_t[k][0]);
            InterlockedAdd64(&sc_t[k][1], (LONG64)ticks);
            return;
        }
    }
}
static void sc_report(void) {
    for (int k = 0; k < SC_N; k++)
        if (sc_fn[k])
            hos_log("hl math time: driver callee %#llx: %lld calls, %.0f ticks a call, %.1f M ticks", (unsigned long long)sc_fn[k],
                    (long long)sc_t[k][0], (double)sc_t[k][1] / sc_t[k][0], sc_t[k][1] / 1e6);
}
static uint64_t sil_call(Sil *s, uint64_t fn, uint64_t ret) {
    Ctx *c = s->c;
    c->x[31] = s->sp;
    c->x[29] = s->fp;
    c->x[30] = ret;
    const uint64_t t0 = time_on ? __builtin_ia32_rdtsc() : 0;
    a64_icall(c, fn);
    if (time_on) sc_note(fn, __builtin_ia32_rdtsc() - t0);
    return c->x[0];
}
static uint64_t sil_vcall(Sil *s, uint64_t obj, uint32_t slot, uint64_t ret) {
    s->c->x[0] = obj;
    return sil_call(s, G64(G64(obj) + slot), ret);
}
static void put32(uint64_t at, uint32_t v) { memcpy(GP(at), &v, 4); }
static void put64(uint64_t at, uint64_t v) { memcpy(GP(at), &v, 8); }

/* the writer at T +0x520: a block with room for a 32-byte record (the allocator while it is full); the record's address */
static uint64_t sil_record(Sil *s, uint64_t ret) {
    uint64_t block = G64(s->T + 0x520);
    uint32_t h = G32(block);
    if ((h & 0xffff) >= 0xfc0) {
        const uint64_t heap = G64(s->T + 0x4e0);
        do {
            s->c->x[0] = s->T + 0x520;
            s->c->x[1] = heap;
            block = sil_call(s, 0x816ef7bcULL, ret);
            h = G32(block);
        } while ((h & 0xffff) > 0xfbf);
        sil_count(H_NEW_BLOCK);
    }
    put32(block, h + 0x10020);
    HOS_WRITTEN(GP(block), 4);
    const uint64_t at = block + (h & 0xffff) + 0x20;
    HOS_WRITTEN(GP(at), 18);
    return at;
}
static void sil_clamp_record(Sil *s, uint32_t id, uint32_t kind, uint64_t ret) {
    const uint64_t at = sil_record(s, ret);
    put32(at, 0x03000020u);
    put64(at + 4, 0x00ffffff00000006ull);
    put32(at + 12, id);
    put32(at + 16, kind);
}

/* the deactivation check 0x81830268 (physics-loops.md 35): answered natively (hl::math::deact_check) and applied to the record, or
   declined (a value outside the rules, a static of the guest not yet initialised, a saturating narrow) and called as the guest
   calls it. With HL_MATH_CHECK=1 the translation runs for real after the native answer and the record and the result are
   compared; the translation's stay. The registers x0 to x4 are set by the caller (the translation reads them). */
static uint64_t sil_deact(Sil *s, uint64_t rec, uint64_t M, uint64_t P, uint64_t pw, uint64_t sq) {
    Ctx *c = s->c;
    const uint64_t t0 = time_on ? __builtin_ia32_rdtsc() : 0;
    if (deact_mode) {
        const hl_math_deact_args args = {.rec = rec, .motion = M, .params = P, .prev = pw, .sq = sq, .global = s->G,
                                         .scalar = deact_mode == 2};
        hl_math_deact_plan plan;
        if (hl_math_deact(hl_host(), &args, &plan)) {
            sil_count(H_DEACT_NATIVE);
            if (check) {
                const uint64_t r = sil_call(s, 0x81830268ULL, 0x8182eab4ULL);
                sil_count(H_DEACT_COMPARED);
                if (memcmp(GP(rec), plan.rec, 16) || (uint32_t)r != plan.result) {
                    sil_count(H_DEACT_MISMATCH);
                    static volatile LONG logged;
                    if (InterlockedIncrement(&logged) <= LOG_FIRST) {
                        char a[80], b[80], h[80];
                        hex(a, sizeof a, (const uint8_t *)GP(rec), 16);
                        hex(b, sizeof b, plan.rec, 16);
                        hex(h, sizeof h, (const uint8_t *)GP(M + 0), 16);
                        hos_log("hl math: deact MISMATCH rec translated %s / native %s (result %#x / %#x) motion %s", a, b, (uint32_t)r,
                                plan.result, h);
                    }
                }
                return r;
            }
            for (int i = 0; i < 16;) {
                if (!(plan.stored >> i & 1)) {
                    i++;
                    continue;
                }
                int j = i;
                while (j < 16 && (plan.stored >> j & 1)) j++;
                memcpy(GP(rec + i), plan.rec + i, (size_t)(j - i));
                HOS_WRITTEN(GP(rec + i), j - i);
                i = j;
            }
            if (time_on) sc_note(0x81830268ULL, __builtin_ia32_rdtsc() - t0);
            return plan.result;
        }
        sil_count(plan.decline == 2 ? H_DEACT_GUARD : plan.decline == 3 ? H_DEACT_SAT : H_DEACT_VALUES);
    }
    (void)c;
    return sil_call(s, 0x81830268ULL, 0x8182eab4ULL);
}

/* the whole function, natively; the preconditions are the caller's (run_sil). profiler 0: the phive timer hooks left
   out (the check's replay) */
static void sil_native(Ctx *c, int profiler, SilAccLog *log) {
    const uint64_t sp0 = c->x[31], fp0 = c->x[29], lr0 = c->x[30];
    Sil s = {.c = c, .sp = sp0 - SIL_FRAME, .fp = sp0 - 0x60, .T = c->x[0], .I = c->x[1], .P = G64(sp0)};
    const uint64_t T = s.T, I = s.I, sp = s.sp, obj = c->x[6];
    const uint32_t substep = (uint32_t)c->x[2] & 0xff, count = (uint32_t)c->x[4], w5 = (uint32_t)c->x[5];
    const int32_t first = (int32_t)c->x[3];
    s.D = G64(I + 0x10);
    s.G = G64(BOX_BIAS_PTR);
    const hl_math_exact ex = {.ctx = c, .f32 = sil_f32, .add64 = sil_add64, .fz = (c->fpcr & FPCR_FZ) != 0};

    /* entry: the phive timer, the deactivation bit field, the squared step pair at fp - 0x58, the cell cache, the chunk */
    const int timed = s.P != 0;
    if (timed && profiler) {
        c->x[0] = s.P;
        c->x[1] = SIL_NAME_IN;
        c->x[2] = SIL_NAME_IN + 0x12;
        sil_call(&s, 0x800430a0ULL, 0x8182dd80ULL);
    }
    const uint64_t bits = G64(G64(T + 8) + 0xdb8) ? G64(G64(T + 0x4b8)) : 0;
    {
        uint32_t t[2];
        memcpy(t, GP(s.D + 0x60), 8);
        for (int k = 0; k < 2; k++) t[k] = sil_f32(c, 2, t[k], t[k]);
        memcpy(GP(sp + 0x478), t, 8);
    }
    const uint64_t acc_table = G64(T + 0x4d8);
    const uint64_t va = G64(I + 0x68) + (uint64_t)(int64_t)first * 32, vb = G64(I + 0x80) + (uint64_t)(int64_t)first * 32;
    const uint64_t cache = sp + 0x1c0;
    put64(cache, 0xff);
    put64(cache + 8, cache + 0x18);
    put32(cache + 0x10, 0);
    put32(cache + 0x14, 0x80000020u);
    put64(cache + 0x120, cache + 0x130);
    put64(cache + 0x128, 0x8000000800000000ull);
    put64(sp + 0x1a0, obj);
    put64(sp + 0x1a8, 0);
    put32(sp + 0x1b0, 0);
    put32(sp + 0x1b4, w5);
    float cx;
    memcpy(&cx, GP(s.G + 0x60), 4);

    uint32_t end = 0, i = 0;
    for (;;) {
        if (!(end > i)) {
            if (!obj) break;
            c->x[0] = obj;
            c->x[1] = sp + 0x1a0;
            if ((int32_t)sil_call(&s, 0x8170901cULL, 0x8182df40ULL) < 0) break;
            i = G32(sp + 0x1a8);
        }
        if (G32(cache) == 0xff) {
            c->x[1] = substep;
            c->x[2] = count;
            c->x[3] = cache;
            sil_vcall(&s, G64(I + 0x18), 0x20, 0x8182e264ULL);
        }
        sil_count(H_MOTIONS);
        const uint64_t A = va + (uint64_t)i * 32, B = vb + (uint64_t)i * 32;
        const uint64_t a24 = G64(A + 24);
        const uint32_t b28 = G32(B + 28), id = b28 >> 8;
        const uint64_t M = G64(G64(G64(I + 0x50) + 0x10) + ((b28 >> 11) & 0x1ffff8)) + (uint64_t)(id & 63) * 128;
        uint8_t *m = (uint8_t *)GP(M);
        uint8_t prev_w[16];   /* (the previous W, lanes x, y, z, z, as the deactivation check gets it) */
        memcpy(prev_w, m + 56, 8);
        memcpy(prev_w + 8, m + 52, 4);
        memcpy(prev_w + 12, m + 52, 4);
        const uint8_t prop = m[123];
        hl_math_motion_plan plan;
        if (!a24 && !(b28 & 0x20) && hl_math_motion_fast(m, GP(A), GP(B), GP(s.D), GP(s.G), ex.fz, &plan)) {
            /* (the common motion in four-lane blocks, in place: no clamp, no modifier) */
            sil_count(H_FAST);
            HOS_WRITTEN(m, 96);
        } else {
        uint8_t mcopy[128];
        memcpy(mcopy, m, 128);

        /* steps 1 to 5, the clamp records */
        hl_math_motion_mid mid;
        if (hl_math_motion_first(mcopy, GP(A), GP(B), GP(s.D), GP(s.G), &ex, &mid) == 2) sil_count(H_EXACT_A);
        if (mid.clamp_v) sil_count(H_CLAMP_V), sil_clamp_record(&s, id, 0, 0x8182e40cULL);
        if (mid.clamp_w) sil_count(H_CLAMP_W), sil_clamp_record(&s, id, 1, 0x8182e6ccULL);
        if (mid.n_path) sil_count(H_N_PATH);
        float nv[4], nw[4];
        memcpy(nv, mid.nv, 16);
        memcpy(nw, mid.nw, 16);
        if (mid.modifier) {   /* (it gets r Q0, nW and nV on the frame and may change the last two) */
            sil_count(H_MODIFIER);
            memcpy(GP(sp + 0x130), mid.rq0, 16);
            memcpy(GP(sp + 0x190), nw, 16);
            memcpy(GP(sp + 0x180), nv, 16);
            c->x[1] = M;
            c->x[2] = s.D;
            c->x[3] = sp + 0x130;
            c->x[4] = sp + 0x190;
            c->x[5] = sp + 0x180;
            c->x[6] = T;
            c->x[7] = 0;
            sil_vcall(&s, G64(G64(T + 8) + 0xd70), 0x28, 0x8182e7c0ULL);
            memcpy(nw, GP(sp + 0x190), 16);
            memcpy(nv, GP(sp + 0x180), 16);
            /* (the motion as the function reads it from here on; the damping halves were read before the call) */
            uint8_t damp[8];
            memcpy(damp, mcopy + 112, 8);
            memcpy(mcopy, m, 128);
            memcpy(mcopy + 112, damp, 8);
            memcpy(prev_w, mcopy + 56, 8);   /* (read after the call, as the guest) */
            memcpy(prev_w + 8, mcopy + 52, 4);
            memcpy(prev_w + 12, mcopy + 52, 4);
        }

        /* steps 6 to 9: the motion's stores */
        if (hl_math_motion_second(mcopy, GP(A), GP(B), GP(s.D), GP(s.G), &mid, nv, nw, &ex, &plan) == 2)
            sil_count(H_EXACT_B);
        const int lo = plan.moving ? 0 : 40;
        memcpy(m + lo, plan.motion + lo, 88 - lo);
        memcpy(m + 94, plan.motion + 94, 2);
        HOS_WRITTEN(m + lo, 96 - lo);
        }
        if (plan.body_flag) sil_count(H_BIT5);
        if (plan.moving) sil_count(H_MOVING);

        /* 10. deactivation */
        if (bits) {
            const uint64_t rec = G64(G64(I + 0x88) + ((b28 >> 11) & 0x1ffff8)) + (uint64_t)(id & 63) * 16;
            if (!a24 && plan.moving) {
                if (plan.still_record) {
                    *(uint8_t *)GP(rec + 11) = 0;
                    HOS_WRITTEN(GP(rec + 11), 1);
                    sil_count(H_DEACT_ZERO);
                }
            } else {
                memcpy(GP(sp + 0x170), prev_w, 16);
                c->x[0] = rec;
                c->x[1] = M;
                c->x[2] = G64(T + 0x30) + (uint64_t)prop * 68;
                c->x[3] = sp + 0x170;
                c->x[4] = s.fp - 0x58;
                sil_count(H_DEACT_CALL);
                if ((uint32_t)sil_deact(&s, rec, M, c->x[2], sp + 0x170, s.fp - 0x58)) {
                    const int32_t bit = (int32_t)(i + (uint32_t)first);
                    const uint64_t word = bits + (uint64_t)(int64_t)(bit >> 5) * 4;
                    put32(word, G32(word) | (1u << (bit & 31)));
                    HOS_WRITTEN(GP(word), 4);
                }
            }
        }

        /* 11. the cell: lookup, record, accumulators */
        memcpy(GP(sp + 0x130), plan.cell_pos, 16);
        c->x[1] = sp + 0x130;
        c->x[2] = cache;
        const uint32_t cell = (uint32_t)sil_vcall(&s, G64(I + 0x18), 0x28, 0x8182eb20ULL);
        const uint8_t old = *(const uint8_t *)GP(M + 0x5c);
        if (old != 0xff && cell != old) {
            sil_count(H_CELL_RECORD);
            const uint32_t first_body = G32(M + 0x60);
            const uint64_t at = sil_record(&s, 0x8182eb6cULL);
            put64(at, 0x03000020ull);
            put32(at + 8, first_body);
            put32(at + 12, id);
            *(uint8_t *)GP(at + 16) = old;
            *(uint8_t *)GP(at + 17) = (uint8_t)cell;
        }
        if (acc_table) {
            float pos[4];
            int32_t lane[4];
            memcpy(pos, GP(sp + 0x130), 16);
            hl_math_cell_lanes(pos, cx, &ex, lane);
            const uint32_t wgt = (uint32_t)*(const uint8_t *)GP(M + 0x5d) * *(const uint8_t *)GP(I + (a24 ? 0x98 : 0x99));
            const uint64_t e = acc_table + (uint64_t)(int64_t)(int32_t)cell * 32;
            uint64_t add[4];
            for (int k = 0; k < 4; k++) {
                add[k] = (uint64_t)(int64_t)(int32_t)((uint32_t)lane[k] * wgt);
                put64(e + 8 * k, G64(e + 8 * k) + add[k]);
            }
            HOS_WRITTEN(GP(e), 32);
            if (log && log->n < SIL_ACC_LOG) {
                log->e[log->n].at = e;
                memcpy(log->e[log->n].add, add, 32);
                log->n++;
            }
        }

        /* 12. the bodies of the motion's ring */
        const uint16_t flags = (uint16_t)((plan.moving ? 0x400 : 0) | plan.body_flag);
        uint32_t w20 = G32(M + 0x60);
        do {
            const uint32_t b = w20 & 0xffffff;
            const uint64_t world = G64(I + 0x48);
            const uint64_t body = G64(G64(world + 0x20) + (uint64_t)(b / 42) * 8) + (uint64_t)(b % 42) * 192;
            if (!(*(const uint8_t *)GP(body + 0x8c) & 1)) {
                const int64_t n = (int32_t)G32(world + 0x500);
                const uint64_t list = G64(world + 0x4f8);
                for (int64_t j = 0; j < n; j++) {
                    volatile LONG64 *word = (volatile LONG64 *)GP(G64(G64(list + (uint64_t)j * 8)) + (uint64_t)(b >> 6) * 8);
                    InterlockedOr64(word, (LONG64)(1ull << (w20 & 63)));
                    HOS_WRITTEN((void *)word, 8);
                }
            }
            uint16_t f;
            memcpy(&f, GP(body + 0x5c), 2);
            f = (uint16_t)(flags | ((f >> 9) & 0x20));
            memcpy(GP(body + 0x5c), &f, 2);
            HOS_WRITTEN(GP(body + 0x5c), 2);
            c->x[0] = T;
            c->x[1] = s.D;
            c->x[2] = G64(T + 0x10) + (uint64_t)*(const uint8_t *)GP(body + 0x8d) * 104;
            c->x[3] = I + 0x20;
            c->x[4] = body;
            c->x[5] = M;
            sil_call(&s, units[U3].guest, 0x8182ecb8ULL);
            const uint64_t ce = G64(G64(T + 0x4e8) + (uint64_t)(b >> 8) * 8) + (uint64_t)(w20 & 0xff) * 32;
            put32(ce + 12, 0);
            put64(ce + 16, 0);
            HOS_WRITTEN(GP(ce + 12), 12);
            w20 = G32(body + 0x84);
        } while (w20 != G32(M + 0x60));
        i++;
        end = G32(sp + 0x1ac);
    }

    /* exit: the cell cache's arrays freed when they were allocated, the phive timer */
    {
        const uint64_t heap = G64(SIL_ALLOCATOR);
        const uint32_t cap2 = G32(cache + 0x12c);
        put32(cache + 0x128, 0);
        if (!(cap2 & 0x80000000u) && G64(cache + 0x120)) {
            c->x[1] = G64(cache + 0x120);
            c->x[2] = (uint64_t)cap2 * 48;
            sil_vcall(&s, heap, 0x20, 0x8182f168ULL);
        }
        const uint32_t cap1 = G32(cache + 0x14);
        put64(cache + 0x120, 0);
        put32(cache + 0x12c, 0x80000000u);
        put32(cache + 0x10, 0);
        if (!(cap1 & 0x80000000u) && G64(cache + 8)) {
            c->x[1] = G64(cache + 8);
            c->x[2] = (uint64_t)cap1 * 8;
            sil_vcall(&s, heap, 0x20, 0x8182f1a0ULL);
        }
    }
    if (timed && profiler) {
        if (*(const uint8_t *)GP(G64(SIL_PROFILER_FLAG)) && G64(s.P + 0x70))
            sil_count(H_PROFILER_RACE);   /* (switched on during the call: its monitor records are left out) */
        c->x[0] = s.P;
        c->x[1] = SIL_NAME_OUT;
        c->x[2] = SIL_NAME_OUT + 2;
        sil_call(&s, 0x800431c8ULL, 0x8182f288ULL);
    }
    c->x[31] = sp0;
    c->x[29] = fp0;
    c->x[30] = lr0;
    c->fpsr |= FPSR_IXC;
}

/* ---- the check's replay: the bytes the function may write ---- */
typedef struct {
    uint64_t at;
    uint32_t n, kind;
    uint8_t *before, *after;
} SilRegion;
enum { R_MOTION, R_BODY, R_CACHE, R_DEACT, R_BITS, R_ACC, R_BLOCK, R_RANGE, R_WRITER, R_KINDS };
static const char *const region_name[R_KINDS] = {"motion", "body", "body cache", "deactivation record", "deactivation bits",
                                                 "accumulators", "stream block", "range object", "writer"};
typedef struct {
    SilRegion *r;
    int n, cap;
} SilRegions;
static void region_add(SilRegions *rs, uint64_t at, uint32_t n, int kind) {
    if (!at || !n) return;
    if (rs->n == rs->cap) {
        rs->cap = rs->cap ? rs->cap * 2 : 256;
        rs->r = (SilRegion *)realloc(rs->r, sizeof(SilRegion) * rs->cap);
    }
    SilRegion *r = &rs->r[rs->n++];
    r->at = at;
    r->n = n;
    r->kind = (uint32_t)kind;
    r->before = (uint8_t *)malloc(n);
    r->after = (uint8_t *)malloc(n);
    memcpy(r->before, GP(at), n);
}
static void regions_free(SilRegions *rs) {
    for (int i = 0; i < rs->n; i++) free(rs->r[i].before), free(rs->r[i].after);
    free(rs->r);
}
static uint64_t sil_block2(uint64_t T) {
    const int64_t index = (int8_t)*(const uint8_t *)GP(G64(T + 1888) + 677);
    const uint64_t entries = G64(T + 1896);
    if (index == -1 || !entries) return 0;
    return G64(G64(entries + (uint64_t)(int64_t)(int32_t)((int32_t)index * 80) + 32));
}

/* (the registers only: a whole context copied back could undo what other threads asked of this one) */
typedef struct {
    uint64_t x[32], vreg[32][2], fpsr;
    uint8_t n, z, c, v;
} SilRegs;
static void regs_save(SilRegs *r, const Ctx *c) {
    memcpy(r->x, c->x, sizeof r->x);
    memcpy(r->vreg, c->vreg, sizeof r->vreg);
    r->fpsr = c->fpsr;
    r->n = c->n, r->z = c->z, r->c = c->c, r->v = c->v;
}
static void regs_load(Ctx *c, const SilRegs *r) {
    memcpy(c->x, r->x, sizeof r->x);
    memcpy(c->vreg, r->vreg, sizeof r->vreg);
    c->fpsr = r->fpsr;
    c->n = r->n, c->z = r->z, c->c = r->c, c->v = r->v;
}

static void sil_check(Unit *u, Ctx *c) {
    const uint64_t T = c->x[0], I = c->x[1];
    const int32_t first = (int32_t)c->x[3];
    const uint32_t count = (uint32_t)c->x[4];
    const uint64_t vb = G64(I + 0x80) + (uint64_t)(int64_t)first * 32;
    const uint64_t bits = G64(G64(T + 8) + 0xdb8) ? G64(G64(T + 0x4b8)) : 0;
    static _Thread_local SilAccLog *log;
    if (!log && !(log = (SilAccLog *)malloc(sizeof *log))) {
        bypass = 1;
        u->translated(c);
        bypass = 0;
        return;
    }
    SilRegions rs = {0};
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t b28 = G32(vb + (uint64_t)i * 32 + 28), id = b28 >> 8;
        const uint64_t M = G64(G64(G64(I + 0x50) + 0x10) + ((b28 >> 11) & 0x1ffff8)) + (uint64_t)(id & 63) * 128;
        region_add(&rs, M, 128, R_MOTION);
        if (bits) region_add(&rs, G64(G64(I + 0x88) + ((b28 >> 11) & 0x1ffff8)) + (uint64_t)(id & 63) * 16, 16, R_DEACT);
        uint32_t w20 = G32(M + 0x60);
        int guard = 0;
        do {
            const uint32_t b = w20 & 0xffffff;
            const uint64_t body = G64(G64(G64(I + 0x48) + 0x20) + (uint64_t)(b / 42) * 8) + (uint64_t)(b % 42) * 192;
            region_add(&rs, body, 192, R_BODY);
            region_add(&rs, G64(G64(T + 0x4e8) + (uint64_t)(b >> 8) * 8) + (uint64_t)(w20 & 0xff) * 32, 32, R_CACHE);
            w20 = G32(body + 0x84);
        } while (w20 != G32(M + 0x60) && ++guard < 4096);
    }
    if (bits && count) {
        const int32_t lo = first >> 5, hi = (int32_t)(first + (int32_t)count - 1) >> 5;
        region_add(&rs, bits + (uint64_t)(int64_t)lo * 4, (uint32_t)(hi - lo + 1) * 4, R_BITS);
    }
    const uint64_t blk0 = G64(T + 0x520), blk1 = G64(T + 1568), blk2 = sil_block2(T);
    region_add(&rs, blk0, 4096, R_BLOCK);
    if (blk1 != blk0) region_add(&rs, blk1, 4096, R_BLOCK);
    if (blk2 != blk0 && blk2 != blk1) region_add(&rs, blk2, 4096, R_BLOCK);
    region_add(&rs, c->x[6], 0x4a0 + 4 * 64, R_RANGE);
    region_add(&rs, T + 0x520, 0x20, R_WRITER);

    /* the native driver first (the phive timer left out), the accumulator cells it adds to logged */
    log->n = 0;
    SilRegs entry;
    regs_save(&entry, c);
    sil_native(c, 0, log);
    if (G64(T + 0x520) != blk0 || G64(T + 1568) != blk1 || sil_block2(T) != blk2) {
        sil_count(H_CHECK_SKIPPED);   /* (a new stream block: the native results stay) */
        regions_free(&rs);
        return;
    }
    for (int k = 0; k < rs.n; k++) {
        SilRegion *r = &rs.r[k];
        memcpy(r->after, GP(r->at), r->n);
        memcpy(GP(r->at), r->before, r->n);
    }
    for (int k = 0; k < log->n; k++) memcpy(log->after[k], GP(log->e[k].at), 32);
    for (int k = log->n; k-- > 0;)
        for (int j = 0; j < 4; j++) put64(log->e[k].at + 8 * j, G64(log->e[k].at + 8 * j) - log->e[k].add[j]);

    /* then the translation, for real, on the entry state; its results stay */
    regs_load(c, &entry);
    bypass = 1;
    u->translated(c);
    bypass = 0;
    if (G64(T + 0x520) != blk0 || G64(T + 1568) != blk1 || sil_block2(T) != blk2) {
        sil_count(H_CHECK_SKIPPED);
        regions_free(&rs);
        return;
    }
    InterlockedIncrement64(&u->compared);
    sil_count(H_COMPARED);
    int bad = 0;
    for (int k = 0; k < rs.n + log->n; k++) {
        const int acc = k >= rs.n;
        SilRegion tmp, *r = &tmp;
        if (acc) {   /* (an accumulator cell: compared at its last native addition, with the value after the whole call) */
            const int e = k - rs.n;
            int last = e;
            for (int f = e + 1; f < log->n; f++)
                if (log->e[f].at == log->e[e].at) last = f;
            if (last != e) continue;
            tmp.at = log->e[e].at;
            tmp.n = 32;
            tmp.kind = R_ACC;
            tmp.after = (uint8_t *)log->after[e];
            tmp.before = tmp.after;
        } else
            r = &rs.r[k];
        const uint8_t *now = (const uint8_t *)GP(r->at);
        if (!memcmp(now, r->after, r->n)) continue;
        if (!bad++) {
            sil_count(H_MISMATCH);
            InterlockedIncrement64(&u->mismatches);
        }
        if (InterlockedIncrement(&sil_logged) <= LOG_FIRST) {
            int off = 0;
            while (off < (int)r->n && now[off] == r->after[off]) off++;
            off &= ~15;
            char a[200], b[200], h[200];
            const int len = (int)r->n - off < 32 ? (int)r->n - off : 32;
            hex(a, sizeof a, now + off, len);
            hex(b, sizeof b, r->after + off, len);
            hex(h, sizeof h, r->before + off, len);
            hos_log("hl math: sil MISMATCH %s at %#llx +%d (call first %d count %u): translated %s / native %s / before %s",
                    region_name[r->kind], (unsigned long long)r->at, off, first, count, a, b, acc ? "-" : h);
        }
    }
    regions_free(&rs);
}

static int run_sil(Unit *u, Ctx *c) {
    if (bypass) return 0;
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    InterlockedIncrement64(&u->calls);
    sil_count(H_CALLS);
    InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
    InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(sil_report);
        static volatile LONG64 last;
        const int64_t now = hos_now_ns(), was = last;
        if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) sil_report();
    }
    /* what is declined, before anything is written */
    if (c->x[30] != SIL_RETURN || c->x[7]) {
        sil_count(H_OTHER_CALLER);
        return 0;
    }
    if (c->fpcr & ~FPCR_FZ) {
        sil_count(H_FPCR);
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    if (*(const uint8_t *)GP(G64(SIL_PROFILER_FLAG))) {
        sil_count(H_PROFILER_ON);
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    const uint64_t T = c->x[0], lists = G64(T + 0x40);
    if (G64(lists + 0x1210) || G64(lists + 0x1320)) {
        sil_count(H_CALLBACK_MASK);
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    const int32_t count = (int32_t)c->x[4];
    if (count <= 0 || count > SIL_MAX) {
        sil_count(H_BIG);
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    if (InterlockedIncrement(&sil_targets_logged) == 1) {
        const uint64_t I = c->x[1], cells = G64(I + 0x18), mod = G64(G64(T + 8) + 0xd70);
        hos_log("hl math: sil: cell set-up %#llx, lookup %#llx; modifier %#llx; deactivation %d; accumulators %d;"
                " listeners %d",
                (unsigned long long)G64(G64(cells) + 0x20), (unsigned long long)G64(G64(cells) + 0x28),
                (unsigned long long)(mod ? G64(G64(mod) + 0x28) : 0), G64(G64(T + 8) + 0xdb8) != 0,
                G64(T + 0x4d8) != 0, (int)G32(G64(I + 0x48) + 0x500));
    }
    if (u->check_on) {
        sil_check(u, c);
        return 1;
    }
    sil_native(c, 1, NULL);
    sil_count(H_NATIVE);
    InterlockedIncrement64(&u->answered);
    return 1;
}

/* ---- subint: 0x8182d2c0, subIntegrate, the solver's non-last substeps (physics-loops.md 17) ----
   The native driver of the whole function: for each solver velocity slot of the range (first = x2, count = x3) the
   step of hl::math::sub_step (the four-lane block when A's word at +24 is clear, else the Guard, else the translation's
   exact operations: a call never gives up half-way), B's then A's 24 bytes stored in the guest's order; the phive timer
   (P = x5) called around it as the guest calls it, from a frame laid out as the guest's (0x100 bytes below the caller's
   stack pointer), the motion callbacks too (the list at the context's +0x40: x on the frame at +0x50, each entry's
   vtable +0xa8 with the guest's return address). Declined (the translation runs), before anything is written: an FPCR
   with a bit but FZ, Havok's own profiler switched on, a count above SUB_MAX.
   The check (HL_MATH_CHECK=1, unit "subint") replays: the two arrays' entries of the range are copied, the native
   driver runs (the timer left out), its results are kept and the entries put back, the translation runs for real and
   both are compared byte for byte; the translation's stay. In a call with callbacks they run twice (native, then
   translated): the check holds for callbacks whose effect is only on the vector they are given. */
#define SUB_NAME_IN 0x83e27395ULL      /* (the phive timer's names, at entry (+0xe) and exit (+2)) */
#define SUB_NAME_OUT 0x83d0a419ULL
#define SUB_CONSTANTS 0x83eb09d0ULL    /* (the physics module's constants: a pair at +0x50, the pair "one" at +0x60) */
#define SUB_FRAME 0x100u
enum { SUB_MAX = 65536 };
enum {
    S_CALLS, S_SOLVER_CALLER, S_FPCR, S_PROFILER_ON, S_CALLBACK, S_BIG, S_NATIVE, S_SLOTS, S_FAST, S_GUARD, S_EXACT,
    S_A24, S_N_PATH, S_N_SCALED, S_N_ZEROED, S_CLAMP_W, S_CLAMP_V, S_EXTRA_R, S_EXTRA_RS, S_PROFILER_RACE, S_COMPARED,
    S_MISMATCH, S_CB_CALLS, S_COUNT
};
static const char *const sub_name[S_COUNT] = {
    "calls", "solver-caller", "fpcr", "profiler-on", "callback-slots", "big", "native", "slots", "fast", "guard", "exact",
    "a24", "n-path", "n-scaled", "n-zeroed", "clamp-w", "clamp-v", "extra-r", "extra-r-scaled", "profiler-race",
    "compared", "mismatches", "callback-calls"};
static volatile LONG64 sub_hist[S_COUNT];
static volatile LONG sub_logged;
static void sub_count(int h) { InterlockedIncrement64(&sub_hist[h]); }
static void sub_report(void) {
    if (!sub_hist[S_CALLS]) return;
    char line[1000];
    int n = 0;
    for (int h = 0; h < S_COUNT && n < (int)sizeof line - 40; h++)
        n += snprintf(line + n, sizeof line - n, " %s %lld", sub_name[h], (long long)sub_hist[h]);
    hos_log("hl math: subint:%s", line);
}

/* the motion of a slot, from B's word at +28 (the pages at the context's +8 -> +0x708) */
static uint64_t sub_motion(uint64_t T, uint32_t b28) {
    return G64(G64(G64(T + 8) + 0x708) + ((b28 >> 11) & 0x1ffff8)) + (uint64_t)((b28 >> 8) & 63) * 128;
}

/* the callbacks' targets, the first few logged (what they are: physics-loops.md 17) */
static void sub_target(uint64_t obj) {
    static volatile LONG64 seen[8];
    const uint64_t fn = G64(G64(obj) + 0xa8);
    for (int k = 0; k < 8; k++) {
        if (seen[k] == (LONG64)fn) return;
        if (!seen[k] && InterlockedCompareExchange64(&seen[k], (LONG64)fn, 0) == 0) {
            hos_log("hl math: subint: motion callback object %#llx (vtable %#llx) -> %#llx", (unsigned long long)obj,
                    (unsigned long long)G64(obj), (unsigned long long)fn);
            return;
        }
    }
}

/* 1 when some slot of the range reaches the motion callbacks (A's word set, B's bit 6, A's half at +30, and the list's
   mask meets the motion's +124 word | 2) */
static int sub_callbacks(uint64_t T, uint64_t va, uint64_t vb, int32_t count) {
    const uint64_t mask = G64(G64(T + 0x40) + 0xff0);
    if (!mask) return 0;
    for (int32_t i = 0; i < count; i++) {
        const uint64_t A = va + (uint64_t)i * 32;
        const uint32_t b28 = G32(vb + (uint64_t)i * 32 + 28);
        if (!G64(A + 24) || !(b28 & 0x40) || !*(const uint16_t *)GP(A + 0x1e)) continue;
        if (mask & ((uint64_t)G32(sub_motion(T, b28) + 0x7c) | 2)) return 1;
    }
    return 0;
}

/* the whole function, natively; the preconditions are the caller's (run_subint). profiler 0: the phive timer left out
   (the check's replay) */
static void sub_native(Ctx *c, int profiler) {
    const uint64_t sp0 = c->x[31], fp0 = c->x[29], lr0 = c->x[30];
    Sil s = {.c = c, .sp = sp0 - SUB_FRAME, .fp = sp0 - 0x60, .T = c->x[0], .I = c->x[1], .P = c->x[5]};
    const int32_t first = (int32_t)c->x[2], count = (int32_t)c->x[3];
    if (s.P && profiler) {
        c->x[0] = s.P;
        c->x[1] = SUB_NAME_IN;
        c->x[2] = SUB_NAME_IN + 0xe;
        sil_call(&s, 0x800430a0ULL, 0x8182d408ULL);
    }
    const uint64_t T = s.T, I = s.I, D = G64(I + 0x10);
    const uint64_t va = G64(I + 0x68) + (uint64_t)(int64_t)first * 32, vb = G64(I + 0x80) + (uint64_t)(int64_t)first * 32;
    const hl_math_exact ex = {.ctx = c, .f32 = sil_f32, .add64 = sil_add64, .fz = (c->fpcr & FPCR_FZ) != 0};
    float g50[2], one[2];
    memcpy(g50, GP(SUB_CONSTANTS + 0x50), 8);
    memcpy(one, GP(SUB_CONSTANTS + 0x60), 8);
    for (int32_t i = 0; i < count; i++) {
        sub_count(S_SLOTS);
        const uint64_t A = va + (uint64_t)i * 32, B = vb + (uint64_t)i * 32;
        const uint64_t a24 = G64(A + 24);
        if (!a24 && hl_math_sub_step_fast(GP(A), GP(B), GP(D), ex.fz)) {
            sub_count(S_FAST);
            HOS_WRITTEN(GP(A), 24);
            HOS_WRITTEN(GP(B), 24);
            continue;
        }
        const uint32_t b28 = G32(B + 28);
        uint16_t half = 0;
        int extra = 0;
        if (a24) {
            sub_count(S_A24);
            const int a30 = *(const uint16_t *)GP(A + 0x1e) != 0;
            if (b28 & 0x40) {
                const uint64_t M = (b28 & 31) || a30 ? sub_motion(T, b28) : 0;
                if (M) half = *(const uint16_t *)GP(M + 0x78);
                extra = a30 ? 2 : 0;
                if (a30 && (G64(G64(T + 0x40) + 0xff0) & ((uint64_t)G32(M + 0x7c) | 2))) extra = 3;
            } else
                extra = 1;
        }
        hl_math_sub_out o;
        sub_count(hl_math_sub_step(GP(A), GP(B), GP(D), g50, one, half, extra, &ex, &o) == 2 ? S_EXACT : S_GUARD);
        if (o.n_path) sub_count(o.n_path == 2 ? S_N_SCALED : o.n_path >= 3 ? S_N_ZEROED : S_N_PATH);
        if (o.clamp_w) sub_count(S_CLAMP_W);
        if (o.clamp_v) sub_count(S_CLAMP_V);
        if (extra) sub_count(extra == 1 ? S_EXTRA_R : extra == 2 ? S_EXTRA_RS : S_CALLBACK);
        memcpy(GP(B), o.b, 24);
        if (extra == 3) {   /* (the callbacks: x on the frame, each entry whose mask meets the motion's word, x read back) */
            const uint64_t lists = G64(T + 0x40), x19 = (uint64_t)G32(sub_motion(T, b28) + 0x7c) | 2;
            memcpy(GP(s.sp + 0x50), o.x, 16);
            for (int64_t j = 0;;) {
                const uint64_t e = lists + 0x1000 + (uint64_t)j * 16;
                if (G64(e) & x19) {
                    const uint64_t obj = G64(e + 8);
                    sub_target(obj);
                    c->x[1] = T;
                    c->x[2] = G32(B + 28) >> 8;
                    c->x[3] = s.sp + 0x50;
                    sil_vcall(&s, obj, 0xa8, 0x8182d86cULL);
                }
                if (++j >= (int64_t)(int32_t)G32(lists + 0xff8)) break;
            }
            float x[4], a6[6];
            memcpy(x, GP(s.sp + 0x50), 16);
            if (hl_math_sub_after(o.a, x, GP(D), &ex, a6) == 2) sub_count(S_EXACT);
            memcpy(o.a, a6, 24);
        }
        memcpy(GP(A), o.a, 24);
        HOS_WRITTEN(GP(A), 24);
        HOS_WRITTEN(GP(B), 24);
    }
    if (s.P && profiler) {
        if (*(const uint8_t *)GP(G64(SIL_PROFILER_FLAG)) && G64(s.P + 0x70))
            sub_count(S_PROFILER_RACE);   /* (switched on during the call: its monitor records are left out) */
        c->x[0] = s.P;
        c->x[1] = SUB_NAME_OUT;
        c->x[2] = SUB_NAME_OUT + 2;
        sil_call(&s, 0x800431c8ULL, 0x8182d968ULL);
    }
    c->x[31] = sp0;
    c->x[29] = fp0;
    c->x[30] = lr0;
    c->fpsr |= FPSR_IXC;
}

static void sub_check(Unit *u, Ctx *c) {
    const uint64_t I = c->x[1];
    const int32_t first = (int32_t)c->x[2], count = (int32_t)c->x[3];
    const uint32_t n = count > 0 ? (uint32_t)count * 32 : 0;
    const uint64_t va = G64(I + 0x68) + (uint64_t)(int64_t)first * 32, vb = G64(I + 0x80) + (uint64_t)(int64_t)first * 32;
    uint8_t *mem = n ? (uint8_t *)malloc((size_t)n * 4) : NULL;
    if (n && !mem) {
        bypass = 1;
        u->translated(c);
        bypass = 0;
        return;
    }
    uint8_t *a0 = mem, *b0 = mem + n, *a1 = mem + 2 * (size_t)n, *b1 = mem + 3 * (size_t)n;
    if (n) memcpy(a0, GP(va), n), memcpy(b0, GP(vb), n);
    SilRegs entry;
    regs_save(&entry, c);
    sub_native(c, 0);
    if (n) {
        memcpy(a1, GP(va), n), memcpy(b1, GP(vb), n);
        memcpy(GP(va), a0, n), memcpy(GP(vb), b0, n);
    }
    regs_load(c, &entry);
    bypass = 1;
    u->translated(c);
    bypass = 0;
    InterlockedIncrement64(&u->compared);
    sub_count(S_COMPARED);
    for (int side = 0; side < 2 && n; side++) {
        const uint8_t *now = (const uint8_t *)GP(side ? vb : va), *mine = side ? b1 : a1, *before = side ? b0 : a0;
        if (!memcmp(now, mine, n)) continue;
        sub_count(S_MISMATCH);
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&sub_logged) > LOG_FIRST) continue;
        uint32_t off = 0;
        while (off < n && now[off] == mine[off]) off++;
        off &= ~31u;
        char x[120], y[120], z[120], w[120];
        hex(x, sizeof x, now + off, 32);
        hex(y, sizeof y, mine + off, 32);
        hex(z, sizeof z, before + off, 32);
        hex(w, sizeof w, (side ? a0 : b0) + off, 32);
        hos_log("hl math: subint MISMATCH %s slot %u of %d (first %d, fpcr %#llx, D %#llx): translated %s / native %s /"
                " before %s; the other entry before %s", side ? "B" : "A", off / 32, count, first,
                (unsigned long long)c->fpcr, (unsigned long long)G64(I + 0x10), x, y, z, w);
    }
    free(mem);
}

static int run_subint(Unit *u, Ctx *c) {
    if (bypass) return 0;
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    InterlockedIncrement64(&u->calls);
    sub_count(S_CALLS);
    if (c->x[30] == 0x8182f5e0ULL) sub_count(S_SOLVER_CALLER);
    InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
    InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(sub_report);
        static volatile LONG64 last;
        const int64_t now = hos_now_ns(), was = last;
        if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) sub_report();
    }
    /* what is declined, before anything is written */
    if (c->fpcr & ~FPCR_FZ) {
        sub_count(S_FPCR);
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    if (*(const uint8_t *)GP(G64(SIL_PROFILER_FLAG))) {
        sub_count(S_PROFILER_ON);
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    const int32_t count = (int32_t)c->x[3];
    if (count > SUB_MAX) {
        sub_count(S_BIG);
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    if (count > 0 && u->check_on) {   /* (the calls with callbacks: counted apart, the callbacks run twice in the check) */
        const uint64_t I = c->x[1];
        const int32_t first = (int32_t)c->x[2];
        if (sub_callbacks(c->x[0], G64(I + 0x68) + (uint64_t)(int64_t)first * 32,
                          G64(I + 0x80) + (uint64_t)(int64_t)first * 32, count))
            sub_count(S_CB_CALLS);
    }
    if (u->check_on) {
        sub_check(u, c);
        return 1;
    }
    sub_native(c, 1);
    sub_count(S_NATIVE);
    InterlockedIncrement64(&u->answered);
    return 1;
}

/* ---- solver: 0x8177b2a0, the contact solver's solveJacobians (physics-loops.md 19) ----
   Reached through the stream contact solver's vtable (HL_ANSWER). The native driver answers the calls whose every
   record takes the path 0x8177e0ec with the parameters' flag bit 1 clear (flag bit 10 of the record: the "report only"
   records): for those the whole function does nothing but walk the stream and advance the impulse pointer, its frame
   (the modifier lists' set-up 0x81775920, the monitor cell) being dead: no velocity entry, no record and no list is
   written, no floating-point operation runs. The one result is the impulse pointer stored through x5 and the last
   range's address in x0. The walk is the guest's (ranges from x4 by their stream id; records by their size byte; a
   block's next at +8); a call with a record of another kind, the parameters' bit 1 or bit 3 set, a null link or a walk
   past SV_GUARD steps is declined (the translation runs), nothing having been written.
   The check (HL_MATH_CHECK=1, unit "solver") replays: every record's header and the four velocity entries it names are
   copied, the native answer is computed and its stored pointer taken back, the translation runs for real, and the
   stored pointer, x0, the callee-saved registers, the flags and every copied span are compared. */
enum { SV_GUARD = 1 << 22, SV_MAXREC = 4096 };
enum {
    V_CALLS, V_NATIVE, V_P_BIT3, V_P_BIT1, V_BIT7, V_RECORD_OTHER, V_BAD, V_EMPTY, V_RECORDS, V_RANGES, V_COMPARED,
    V_MISMATCH, V_CHECK_SKIPPED, V_COUNT
};
static const char *const sv_name[V_COUNT] = {"calls",   "native",   "p-bit3",  "p-bit1",   "bit7",     "other-record",
                                              "bad-walk", "no-range", "records", "ranges",   "compared", "mismatches",
                                              "check-skipped"};
static volatile LONG64 sv_hist[V_COUNT];
static volatile LONG sv_logged;
static _Thread_local int sv_why;   /* the last decline's reason (0: none) */
static void sv_count(int h) { InterlockedIncrement64(&sv_hist[h]); }
static void sv_report(void) {
    if (!sv_hist[V_CALLS]) return;
    char line[800];
    int n = 0;
    for (int h = 0; h < V_COUNT && n < (int)sizeof line - 40; h++)
        n += snprintf(line + n, sizeof line - n, " %s %lld", sv_name[h], (long long)sv_hist[h]);
    hos_log("hl math: solver:%s", line);
}

typedef struct {
    uint64_t x22, x23;   /* the impulse pointer after the walk, the range the walk ended on (the function's result) */
    uint32_t records, ranges;
    int why;             /* 0: every record only advances; else the decline's reason (V_...) */
} SvWalk;

/* the guest's walk (0x8177b438 to 0x8177b480, 0x8177e718 to 0x8177e748) over a call whose records all take 0x8177e0ec's
   first test; recs (when given) receives the record addresses */
static void sv_walk(const Ctx *c, SvWalk *w, uint64_t *recs, uint32_t maxrec, uint32_t *nrecs) {
    const uint8_t pf = *(const uint8_t *)GP(c->x[3] + 16);
    w->x22 = G64(c->x[5]);
    w->x23 = 0;
    w->records = w->ranges = 0;
    w->why = 0;
    if (nrecs) *nrecs = 0;
    if (pf & 8) { w->why = V_P_BIT3; return; }
    if (pf & 2) { w->why = V_P_BIT1; return; }
    const uint64_t first = c->x[4];
    if (!first) return;
    const uint8_t id = *(const uint8_t *)GP(first + 0x18);
    int64_t guard = 0;
    for (uint64_t r = first;;) {
        if (*(const uint8_t *)GP(r + 0x18) != id) { w->x23 = r; return; }
        w->ranges++;
        int32_t left = (int32_t)G32(r + 0xc);
        if (left) {
            uint64_t blk = G64(r);
            uint64_t p = blk + 0x20 + *(const uint16_t *)GP(r + 8);
            uint64_t end = blk + 0x20 + *(const uint16_t *)GP(blk);
            for (;;) {
                if (++guard > SV_GUARD || !p) { w->why = V_BAD; return; }
                const uint16_t f = *(const uint16_t *)GP(p);
                if (!(f & 0x400)) { w->why = (f & 0x80) ? V_BIT7 : V_RECORD_OTHER; return; }
                if (recs && nrecs && *nrecs < maxrec) recs[*nrecs] = p;
                if (nrecs) (*nrecs)++;
                w->x22 += (uint64_t)(*(const uint8_t *)GP(p + 6) & 7) * 4;
                w->records++;
                if (left < 2) break;
                p += (uint64_t)*(const uint8_t *)GP(p + 3) << 4;
                left--;
                if (!(end > p)) {
                    blk = G64(blk + 8);
                    if (!blk) { w->why = V_BAD; return; }
                    p = blk + 0x20;
                    end = p + *(const uint16_t *)GP(blk);
                }
            }
        }
        r = G64(r + 0x10);
        if (!r) { w->x23 = 0; return; }
        if (++guard > SV_GUARD) { w->why = V_BAD; return; }
    }
}

static void sv_apply(Ctx *c, const SvWalk *w) {
    memcpy(GP(c->x[5]), &w->x22, 8);
    HOS_WRITTEN(GP(c->x[5]), 8);
    c->x[0] = w->x23;
}

/* the entries a record names: its two bodies' in both velocity arrays (the cache the guest builds from x6 and x7) */
static void sv_spans(const Ctx *c, uint64_t rec, uint64_t *at) {
    const uint64_t I = c->x[2];
    const uint32_t f = *(const uint16_t *)GP(rec);
    const uint64_t i6 = (uint64_t)(int64_t)(int32_t)G32(c->x[6]) * 32, i7 = (uint64_t)(int64_t)(int32_t)G32(c->x[7]) * 32;
    for (int a = 0; a < 2; a++) {
        const uint64_t base = G64(I + (a ? 0x80 : 0x68));
        const uint64_t set[3] = {base + i6, base + i7, base + i6};
        at[a * 2] = set[f & 1] + (uint64_t)G32(rec + 0x28) * 32;
        at[a * 2 + 1] = set[(f & 1) + 1] + (uint64_t)G32(rec + 0x2c) * 32;
    }
}

static void sv_check(Unit *u, Ctx *c, const SvWalk *w, const uint64_t *recs, uint32_t nrecs) {
    enum { SPAN = 32, HEAD = 64 };
    const uint32_t n = nrecs < SV_MAXREC ? nrecs : SV_MAXREC;
    const size_t each = HEAD + 4 * SPAN;
    uint8_t *mem = (uint8_t *)malloc(each * n * 2 + 1);
    uint64_t (*at)[4] = (uint64_t(*)[4])malloc(sizeof(uint64_t[4]) * n + 8);
    if (!mem || !at) {
        free(mem);
        free(at);
        sv_count(V_CHECK_SKIPPED);
        return;
    }
    uint8_t *before = mem, *after = mem + each * n;
    for (uint32_t i = 0; i < n; i++) {
        sv_spans(c, recs[i], at[i]);
        memcpy(before + each * i, GP(recs[i]), HEAD);
        for (int k = 0; k < 4; k++) memcpy(before + each * i + HEAD + SPAN * k, GP(at[i][k]), SPAN);
    }
    SilRegs entry;
    regs_save(&entry, c);
    uint64_t old5;
    memcpy(&old5, GP(c->x[5]), 8);
    sv_apply(c, w);   /* (the native answer) */
    regs_load(c, &entry);
    memcpy(GP(c->x[5]), &old5, 8);
    bypass = 1;
    u->translated(c);
    bypass = 0;
    InterlockedIncrement64(&u->compared);
    sv_count(V_COMPARED);
    uint64_t got5;
    memcpy(&got5, GP(c->x[5]), 8);
    int bad = got5 != w->x22 || c->x[0] != w->x23 || c->x[31] != entry.x[31] || c->x[29] != entry.x[29] ||
              c->x[30] != entry.x[30] || c->fpsr != entry.fpsr;
    for (int k = 19; k < 29; k++) bad |= c->x[k] != entry.x[k];
    for (uint32_t i = 0; i < n && !bad; i++) {
        memcpy(after + each * i, GP(recs[i]), HEAD);
        for (int k = 0; k < 4; k++) memcpy(after + each * i + HEAD + SPAN * k, GP(at[i][k]), SPAN);
        bad |= memcmp(before + each * i, after + each * i, each) != 0;
    }
    if (bad) {
        sv_count(V_MISMATCH);
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&sv_logged) <= LOG_FIRST)
            hos_log("hl math: solver MISMATCH: x22 translated %#llx / native %#llx, x0 %#llx / %#llx, fpsr %#llx / %#llx, "
                    "sp %#llx / %#llx, %u records, %u ranges", (unsigned long long)got5, (unsigned long long)w->x22,
                    (unsigned long long)c->x[0], (unsigned long long)w->x23, (unsigned long long)c->fpsr,
                    (unsigned long long)entry.fpsr, (unsigned long long)c->x[31], (unsigned long long)entry.x[31],
                    w->records, w->ranges);
    }
    free(mem);
    free(at);
}

static int run_solver(Unit *u, Ctx *c) {
    if (bypass) return 0;
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    InterlockedIncrement64(&u->calls);
    sv_count(V_CALLS);
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(sv_report);
        static volatile LONG64 last;
        const int64_t now = hos_now_ns(), was = last;
        if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) sv_report();
    }
    SvWalk w;
    uint64_t *recs = NULL;
    uint32_t nrecs = 0;
    if (u->check_on) recs = (uint64_t *)malloc(sizeof(uint64_t) * SV_MAXREC);
    sv_walk(c, &w, recs, SV_MAXREC, &nrecs);
    if (w.why) {
        sv_why = w.why;
        sv_count(w.why);
        InterlockedIncrement64(&u->declined_inputs);
        free(recs);
        return 0;
    }
    if (!c->x[4]) sv_count(V_EMPTY);
    InterlockedAdd64(&sv_hist[V_RECORDS], w.records);
    InterlockedAdd64(&sv_hist[V_RANGES], w.ranges);
    if (u->check_on) {
        sv_check(u, c, &w, recs, nrecs);
        free(recs);
        return 1;
    }
    sv_apply(c, &w);
    sv_count(V_NATIVE);
    InterlockedIncrement64(&u->answered);
    return 1;
}

/* ---- solskip: the contact solver's record loop, runs of "report only" records skipped (physics-loops.md 19) ----
   Inside the translated 0x8177b2a0 (a lift hook at the loop head 0x8177b480, shared with the probe: hl_math_probe_hit
   id 65). A record with flag bit 10, in a call whose parameters' flag bits 1 and 3 are clear and while the frame's three
   deferred lists are empty, does nothing but advance the impulse pointer by (byte +6 & 7) * 4 and the walk to the next
   record (0x8177e0ec -> 0x8177e718). The hook takes a whole run of them at once: x22 advanced, x24 / x26 / x27 (the next
   record, its block and the block's end) and x21 (the count) as the guest would have left them at the loop head
   (a block change included), and the previous-record slot [sp + 0x7b0] and the slot [sp + 0x148] it writes; it stops
   before a record that is not of that kind, before the last record of a range (the guest ends the range there) and
   before a block link that is null. Nothing else is written. The check (HL_MATH_CHECK=1, unit "solskip") plans the run at
   its first record and lets the translation walk it: where the translation reaches the record the plan stops at, its
   registers (x21, x22, x26, x27), the previous-record slot and the whole frame (14,624 bytes, but the two slots) are
   compared with the plan's and with the frame as it was. */
enum { K_HITS, K_RUNS, K_SKIPPED, K_LONGEST, K_COMPARED, K_MISMATCH, K_UNRESOLVED, K_COUNT };
static const char *const sk_name[K_COUNT] = {"hits", "runs", "records-skipped", "longest-run", "compared", "mismatches", "unresolved"};
static volatile LONG64 sk_hist[K_COUNT];
static volatile LONG sk_logged;
static void sk_report(void) {
    if (!sk_hist[K_HITS]) return;
    char line[400];
    int n = 0;
    for (int h = 0; h < K_COUNT; h++) n += snprintf(line + n, sizeof line - n, " %s %lld", sk_name[h], (long long)sk_hist[h]);
    hos_log("hl math: solskip:%s", line);
}
enum { SK_FRAME = 0x3920 };
typedef struct {
    uint64_t stop, x22, x26, x27, prev, lastend, sp;
    uint32_t x21, m;
    int valid;
    uint8_t *frame;   /* (the check: the frame when the run began) */
} SkPlan;
static _Thread_local SkPlan sk_pending;

/* the run starting at the loop head: its length, and the registers the guest would hold after it */
static uint32_t sk_plan(const Ctx *c, SkPlan *e) {
    const uint64_t sp = c->x[31];
    if (G32(sp + 0x188) | G32(sp + 0x398) | G32(sp + 0x5a8)) return 0;
    if (*(const uint8_t *)GP(c->x[19] + 16) & 0xa) return 0;
    int32_t left = (int32_t)(uint32_t)c->x[21] - 1;
    uint64_t rec = c->x[24], blk = c->x[26], end = c->x[27], x22 = c->x[22], prev = 0, lastend = 0;
    uint32_t m = 0;
    while (left >= 2 && rec) {
        if (!(*(const uint16_t *)GP(rec) & 0x400)) break;
        uint64_t nrec = rec + ((uint64_t)*(const uint8_t *)GP(rec + 3) << 4), nblk = blk, nend = end;
        if (!(end > nrec)) {
            nblk = G64(blk + 8);
            if (!nblk) break;
            nrec = nblk + 0x20;
            nend = nrec + *(const uint16_t *)GP(nblk);
        }
        if (!nrec) break;
        x22 += (uint64_t)(*(const uint8_t *)GP(rec + 6) & 7) * 4;
        prev = rec;
        lastend = end;
        rec = nrec;
        blk = nblk;
        end = nend;
        left--;
        m++;
    }
    if (m) *e = (SkPlan){.stop = rec, .x22 = x22, .x26 = blk, .x27 = end, .prev = prev, .lastend = lastend, .sp = sp,
                         .x21 = (uint32_t)c->x[21] - m, .m = m, .valid = 1, .frame = NULL};
    return m;
}
static void sk_apply(Ctx *c, const SkPlan *e) {
    c->x[21] = e->x21;
    c->x[22] = e->x22;
    c->x[24] = e->stop;
    c->x[26] = e->x26;
    c->x[27] = e->x27;
    const uint64_t sp = e->sp;
    memcpy(GP(sp + 0x7b0), &e->prev, 8);
    memcpy(GP(sp + 0x148), &e->lastend, 8);   /* (b75c: the block end, stored with each record) */
    HOS_WRITTEN(GP(sp + 0x148), 8);
    HOS_WRITTEN(GP(sp + 0x7b0), 8);
}
/* a call of the solver begins (the answer): an expectation left over from the last call was never reached */
static void sk_call_begin(void) {
    SkPlan *p = &sk_pending;
    if (p->valid) {
        InterlockedIncrement64(&sk_hist[K_UNRESOLVED]);
        InterlockedIncrement64(&units[SOLSKIP].mismatches);
        if (InterlockedIncrement(&sk_logged) <= LOG_FIRST)
            hos_log("hl math: solskip UNRESOLVED: the walk never reached %#llx (a run of %u)", (unsigned long long)p->stop, p->m);
    }
    free(p->frame);
    *p = (SkPlan){0};
}
static void sk_hook(Ctx *c) {
    Unit *u = &units[SOLSKIP];
    if (!u->native_on && !u->check_on) return;
    {
        static volatile LONG once;
        if (log_on && !InterlockedExchange(&once, 1)) atexit(sk_report);
        static volatile LONG64 last;
        if (log_on) {
            const int64_t now = hos_now_ns(), was = last;
            if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) sk_report();
        }
    }
    InterlockedIncrement64(&sk_hist[K_HITS]);
    SkPlan *p = &sk_pending;
    if (u->check_on && p->valid) {
        if (c->x[24] != p->stop) return;   /* (the translation is still inside the run) */
        InterlockedIncrement64(&u->compared);
        InterlockedIncrement64(&sk_hist[K_COMPARED]);
        const uint64_t sp = c->x[31];
        int bad = (uint32_t)c->x[21] != p->x21 || c->x[22] != p->x22 || c->x[26] != p->x26 || c->x[27] != p->x27 ||
                  G64(sp + 0x7b0) != p->prev || G64(sp + 0x148) != p->lastend || sp != p->sp;
        int off = -1;
        if (!bad && p->frame) {
            const uint8_t *now = (const uint8_t *)GP(sp);
            for (int i = 0; i < SK_FRAME && off < 0; i++) {
                if ((i >= 0x7b0 && i < 0x7b8) || (i >= 0x148 && i < 0x150)) continue;   /* (compared above) */
                if (now[i] != p->frame[i]) off = i;
            }
            bad = off >= 0;
        }
        if (bad) {
            InterlockedIncrement64(&sk_hist[K_MISMATCH]);
            InterlockedIncrement64(&u->mismatches);
            if (InterlockedIncrement(&sk_logged) <= LOG_FIRST)
                hos_log("hl math: solskip MISMATCH after %u records: x21 %#x / %#x, x22 %#llx / %#llx, x26 %#llx / %#llx, x27 %#llx / "
                        "%#llx, prev %#llx / %#llx, frame byte %d", p->m, (uint32_t)c->x[21], p->x21, (unsigned long long)c->x[22],
                        (unsigned long long)p->x22, (unsigned long long)c->x[26], (unsigned long long)p->x26,
                        (unsigned long long)c->x[27], (unsigned long long)p->x27, (unsigned long long)G64(sp + 0x7b0),
                        (unsigned long long)p->prev, off);
        }
        free(p->frame);
        *p = (SkPlan){0};
    }
    if (p->valid) return;
    SkPlan e;
    const uint32_t m = sk_plan(c, &e);
    if (!m) return;
    InterlockedIncrement64(&sk_hist[K_RUNS]);
    InterlockedAdd64(&sk_hist[K_SKIPPED], m);
    for (LONG64 l = sk_hist[K_LONGEST]; (LONG64)m > l && InterlockedCompareExchange64(&sk_hist[K_LONGEST], m, l) != l; l = sk_hist[K_LONGEST]) {}
    if (u->check_on) {
        *p = e;
        p->frame = (uint8_t *)malloc(SK_FRAME);
        if (p->frame) memcpy(p->frame, GP(e.sp), SK_FRAME);
        return;
    }
    sk_apply(c, &e);
}

/* ---- rows: the contact solver's normal rows of a record of the second form, inside the translated 0x8177b2a0 (physics-loops.md 20) ----
   A lift hook at the label 0x8177b9d0 ("8177b9d0>8177cbc8": hl_math_probe_jump, id 70) sees every record that reaches the
   normal rows after the cache of the two bodies' velocities is loaded. For a record of the form 0x100 with no friction kind,
   no "two bodies" bit and flag bit 1 clear (one point after another against one moving body: the Market's 8.5 M records) the
   native rows (hl/math/Solver.h) are run on the frame, the registers the guest would hold are set and the hook takes the jump
   to the label 0x8177cbc8, where the guest leaves the rows (the write-back of the velocities, then the contact-point output
   and the tail, all of which stay translated). Anything else, or a value outside the rules, leaves the translation to run.
   Registers: x0, x8 .. x15 as the rows' loop leaves them (x14 the guest's w14 after the last point), x23 zero (0x8177cb58),
   x26 the saved block, x15 the module's data page; the vector registers and the flags are the loop's scratch (dead at the label:
   the code after it loads what it reads from memory) and are not set.
   The check (HL_MATH_CHECK=1, unit "rows") replays: the hook runs the native rows on copies of the frame and the impulses
   (the real ones untouched), keeps the result and the registers it would set, and lets the translation run the rows; the hit of
   the label 0x8177cbc8 (id 81) then compares the real frame (0x3920 bytes), the impulses, the registers x0 .. x30 and sp
   with the plan's (FPSR only counted: see rows_arrive). HL_MATH_TIME=1 times the rows: the native path, or (the unit off) the translation from the hook to the label. */
enum { RW_HITS, RW_ANSWERED, RW_FORM, RW_FPCR, RW_FLAG1, RW_POINTS, RW_VALUES, RW_FRAME, RW_COMPARED, RW_MISMATCH,
       RW_UNRESOLVED, RW_REGS_DIFFER, RW_COUNT };
static const char *const rw_name[RW_COUNT] = {"hits", "answered", "other-form", "fpcr", "flag1", "points", "values", "bad-frame",
                                              "compared", "mismatches", "unresolved", "flags-differ"};
static volatile LONG64 rw_hist[RW_COUNT];
static volatile LONG64 rw_time[2][2];   /* HL_MATH_TIME: [0] native, [1] translated: calls, ticks */
static volatile LONG rw_logged;
static void rw_report(void) {
    if (!rw_hist[RW_HITS]) return;
    char line[600];
    int n = 0;
    for (int h = 0; h < RW_COUNT; h++) n += snprintf(line + n, sizeof line - n, " %s %lld", rw_name[h], (long long)rw_hist[h]);
    hos_log("hl math: rows:%s", line);
    for (int k = 0; k < 2; k++)
        if (rw_time[k][0])
            hos_log("hl math time: rows %s: %lld calls, %.0f ticks a call", k ? "translated" : "native", (long long)rw_time[k][0],
                    (double)rw_time[k][1] / rw_time[k][0]);
}
enum { RW_KFRAME = 0x3920, RW_MASKS = 0x83e40bc0ULL, RW_PAGE = 0x83e40000ULL };
typedef struct {
    int valid;
    uint64_t rec, sp, x22, regs[32], fpsr, t0;
    uint32_t n;
    uint8_t frame[RW_KFRAME];
    float imp[32];
} RwPlan;
static _Thread_local RwPlan rw_pending;
static _Thread_local uint64_t rw_t0;   /* (HL_MATH_TIME, the unit off: the rdtsc at the hook, 0 when none) */

/* the registers the rows' loop and its set-up leave, from a context's, for a record that passed the kernel */
static void rw_regs(uint64_t *x, uint64_t sp, uint64_t rec, uint64_t x22, uint32_t flags, uint32_t n, uint32_t w14) {
    x[0] = G64(G64(sp + 0x118) + 0x10);
    x[8] = flags;
    x[9] = *(const uint8_t *)GP(rec + 5);
    x[10] = n;
    if (n) {
        x[11] = rec + 0x50 + 32ULL * n;
        x[12] = x22 + 4ULL * n;
        x[13] = 0;
        x[14] = w14;
    }
    x[15] = RW_PAGE;
    x[23] = 0;
    x[26] = G64(sp + 0x140);
}
static void rw_span(void *p, size_t n) { HOS_WRITTEN(p, n); }

static int rw_run(Ctx *c, uint8_t *frame, float *imp, uint32_t *w14, int *why) {
    float v9[2];
    memcpy(v9, c->vreg[9], 8);
    uint32_t m = 0;
    for (int k = 0; k < 4; k++) m += G32(RW_MASKS + 4 * k);
    return hl_math_contact_rows(frame, GP(c->x[24]), imp, v9, m, (c->fpcr & FPCR_FZ) != 0, w14, why);
}

static int rows_hook(Ctx *c) {
    Unit *u = &units[ROWS];
    if (started != 1) start();
    if (!u->native_on && !u->check_on && !time_on) return 0;
    const uint64_t rec = c->x[24], sp = c->x[31];
    const uint32_t flags = *(const uint16_t *)GP(rec);
    if ((flags & 0x370) != 0x100) return 0;   /* (not the form: the translation's, uncounted) */
    const int counting = log_on || time_on;   /* (the counters are contended atomics: not in the steady state) */
    if (counting) InterlockedIncrement64(&rw_hist[RW_HITS]);
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(rw_report);
        static volatile LONG64 last;
        const int64_t now = hos_now_ns(), was = last;
        if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) rw_report();
    }
    RwPlan *p = &rw_pending;
    if (p->valid) {   /* (a plan the translation never closed) */
        InterlockedIncrement64(&rw_hist[RW_UNRESOLVED]);
        InterlockedIncrement64(&u->mismatches);
        p->valid = 0;
    }
    const uint32_t n = *(const uint8_t *)GP(rec + 4);
    if (c->fpcr & ~FPCR_FZ) { if (counting) InterlockedIncrement64(&rw_hist[RW_FPCR]); return 0; }
    if (flags & 2) { if (counting) InterlockedIncrement64(&rw_hist[RW_FLAG1]); return 0; }
    if (c->x[20] != sp + 0x3830) { if (counting) InterlockedIncrement64(&rw_hist[RW_FRAME]); return 0; }
    if (n > 32) { if (counting) InterlockedIncrement64(&rw_hist[RW_POINTS]); return 0; }
    uint32_t w14 = 0;
    int why = 0;
    if (!u->native_on && !u->check_on) {   /* (HL_MATH_TIME with the unit off: time the translation from here to the label) */
        rw_t0 = __builtin_ia32_rdtsc();
        return 0;
    }
    if (u->check_on) {
        memcpy(p->frame, GP(sp), RW_KFRAME);
        memcpy(p->imp, GP(c->x[22]), 4 * n);
        if (!rw_run(c, p->frame, p->imp, &w14, &why)) {
            InterlockedIncrement64(&rw_hist[why == 1 ? RW_FORM : why == 2 ? RW_POINTS : RW_VALUES]);
            return 0;
        }
        p->valid = 1;
        p->rec = rec;
        p->sp = sp;
        p->x22 = c->x[22];
        p->n = n;
        memcpy(p->regs, c->x, sizeof p->regs);
        rw_regs(p->regs, sp, rec, c->x[22], flags, n, w14);
        p->fpsr = c->fpsr;
        return 0;   /* (the translation runs the rows; the label's hit compares) */
    }
    const uint64_t t0 = time_on ? __builtin_ia32_rdtsc() : 0;
    if (!rw_run(c, (uint8_t *)GP(sp), (float *)GP(c->x[22]), &w14, &why)) {
        if (counting) InterlockedIncrement64(&rw_hist[why == 1 ? RW_FORM : why == 2 ? RW_POINTS : RW_VALUES]);
        return 0;
    }
    /* (the frame is the stack: the guest's own stores to it are not marked; the impulses are heap, marked as its store does) */
    if (n) rw_span(GP(c->x[22]), 4 * n);
    rw_regs(c->x, sp, rec, c->x[22], flags, n, w14);
    if (counting) {
        InterlockedIncrement64(&rw_hist[RW_ANSWERED]);
        InterlockedIncrement64(&u->answered);
    }
    if (time_on) {
        InterlockedIncrement64(&rw_time[0][0]);
        InterlockedAdd64(&rw_time[0][1], (LONG64)(__builtin_ia32_rdtsc() - t0));
    }
    return 1;
}

/* the hit of the label 0x8177cbc8: where the rows end (the check's comparison, the translation's timing) */
static void rows_arrive(Ctx *c) {
    Unit *u = &units[ROWS];
    if (rw_t0) {
        const uint64_t t = __builtin_ia32_rdtsc() - rw_t0;
        rw_t0 = 0;
        InterlockedIncrement64(&rw_time[1][0]);
        InterlockedAdd64(&rw_time[1][1], (LONG64)t);
    }
    RwPlan *p = &rw_pending;
    if (!p->valid || c->x[24] != p->rec) return;
    p->valid = 0;
    InterlockedIncrement64(&u->compared);
    InterlockedIncrement64(&rw_hist[RW_COMPARED]);
    const uint64_t sp = c->x[31];
    /* (FPSR: the sticky flags the guest's rows set from operands nobody reads (the second body's stale cache, a difference of two
       garbage vectors the loop makes before its first point) are not made natively: counted, and a mismatch only when the native
       plan has a bit the translation lacks, which cannot be) */
    int bad = sp != p->sp;
    if (c->fpsr != p->fpsr) {
        InterlockedIncrement64(&rw_hist[RW_REGS_DIFFER]);
        if (p->fpsr & ~c->fpsr) bad = 1;
    }
    int reg = -1, off = -1;
    for (int k = 0; k < 32 && reg < 0; k++)
        if (c->x[k] != p->regs[k]) reg = k;
    if (reg >= 0) bad = 1;
    const uint8_t *now = (const uint8_t *)GP(sp);
    for (int i = 0; i < RW_KFRAME && off < 0; i++)
        if (now[i] != p->frame[i]) off = i;
    if (off >= 0) bad = 1;
    int impbad = -1;
    for (uint32_t i = 0; i < p->n && impbad < 0; i++)
        if (memcmp((const uint8_t *)GP(p->x22) + 4 * i, &p->imp[i], 4) != 0) impbad = (int)i;
    if (impbad >= 0) bad = 1;
    if (bad) {
        InterlockedIncrement64(&rw_hist[RW_MISMATCH]);
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&rw_logged) <= LOG_FIRST)
            hos_log("hl math: rows MISMATCH: %u points, register %d (%#llx / plan %#llx), frame byte %#x, impulse %d, sp %#llx / %#llx, "
                    "fpsr %#llx / %#llx", p->n, reg, reg >= 0 ? (unsigned long long)c->x[reg] : 0ULL,
                    reg >= 0 ? (unsigned long long)p->regs[reg] : 0ULL, off, impbad, (unsigned long long)sp, (unsigned long long)p->sp,
                    (unsigned long long)c->fpsr, (unsigned long long)p->fpsr);
    }
}

/* ---- defscan: the deferred rows' search loop (0x81787ea0 .. 0x81787ee0) of 0x81785c60 (physics-loops.md 22) ----
   For one entry of the deferred list the guest tests a run of 12-byte points (three floats each, from x10 -8; x9 the index, x8
   the count) against a plane: d = (v0.x x + v0.y y) + (v0.z z + v1.s0), and stops at the first point with v2.s0 > d (a compare
   that is false for a NaN). It writes nothing: its results are x9 (the index reached), x10 (the pointer), w11 (1 while the index
   is below the count, 0 at the end), w12 (the last compare's mask word), and the flags. A lift hook at the loop head
   ("81787ea0>81787ee4", id 136) runs the whole search in four-point blocks (hl::math::deferred_scan, the Guard's rules), sets
   x9 .. x12 as the guest would leave them and takes the jump to the label 0x81787ee4 (id 160, the loop's exit). Declined
   (the translation runs the loop, the hook stays out of it until the exit): flags other than FZ in FPCR, w11 not 1, an
   index at or past the count, a value outside the rules. The check replays: the hook keeps the plan, the translation runs the
   loop, the hit of 0x81787ee4 compares x0 .. x30. */
static volatile LONG64 dl_time[2][2], dl_hist[4];   /* [answered, declined by value, declined by state, compared] */
static _Thread_local int dl_off;
static _Thread_local uint64_t dl_t0;
typedef struct { int valid; uint64_t regs[32]; } DlPlan;
static _Thread_local DlPlan dl_pending;
static void dl_report(void) {
    if (!dl_hist[0] && !dl_hist[3] && !dl_time[1][0]) return;
    hos_log("hl math: defscan: answered %lld, declined by a value %lld, declined by state %lld, compared %lld, mismatches %lld",
            (long long)dl_hist[0], (long long)dl_hist[1], (long long)dl_hist[2], (long long)dl_hist[3], (long long)units[DEFSCAN].mismatches);
    for (int k = 0; k < 2; k++)
        if (dl_time[k][0])
            hos_log("hl math time: defscan %s: %lld calls, %.0f ticks a call", k ? "translated" : "native", (long long)dl_time[k][0],
                    (double)dl_time[k][1] / dl_time[k][0]);
}
static int dl_hook(Ctx *c) {
    Unit *u = &units[DEFSCAN];
    if (started != 1) start();
    if (!u->native_on && !u->check_on && !time_on) return 0;
    if (log_on) live_log();
    if (dl_off) return 0;
    if (!u->native_on && !u->check_on) {   /* (HL_MATH_TIME, the unit off: the translation timed from the loop's first hit to its exit) */
        if (!dl_t0) dl_t0 = __builtin_ia32_rdtsc();
        return 0;
    }
    DlPlan *p = &dl_pending;
    if (p->valid) return 0;   /* (the check: the loop's later hits) */
    const uint64_t i0 = c->x[9], cnt = c->x[8], p0 = c->x[10];
    if ((c->fpcr & ~FPCR_FZ) || (uint32_t)c->x[11] != 1 || i0 >= cnt || cnt > (1u << 24)) {
        InterlockedIncrement64(&dl_hist[2]);
        dl_off = 1;
        return 0;
    }
    const uint64_t t0 = time_on ? __builtin_ia32_rdtsc() : 0;
    float v0[4], v1[4], v2[4];
    memcpy(v0, c->vreg[0], 16);
    memcpy(v1, c->vreg[1], 16);
    memcpy(v2, c->vreg[2], 16);
    uint64_t found = 0;
    if (!hl_math_deferred_scan(v0, v1[0], v2[0], GP(p0 - 8), cnt - i0, (c->fpcr & FPCR_FZ) != 0, &found)) {
        InterlockedIncrement64(&dl_hist[1]);
        dl_off = 1;
        return 0;
    }
    uint64_t *x = u->check_on ? p->regs : c->x;
    if (u->check_on) memcpy(p->regs, c->x, sizeof p->regs);
    x[9] = i0 + found;
    x[10] = p0 + 12 * found;
    x[11] = found < cnt - i0 ? 1 : 0;
    x[12] = found < cnt - i0 ? 0xffffffffULL : 0;
    if (u->check_on) {
        p->valid = 1;
        return 0;
    }
    InterlockedIncrement64(&dl_hist[0]);
    if (time_on) {
        InterlockedIncrement64(&dl_time[0][0]);
        InterlockedAdd64(&dl_time[0][1], (LONG64)(__builtin_ia32_rdtsc() - t0));
    }
    return 1;
}
static void dl_arrive(Ctx *c) {   /* the hit of 0x81787ee4 */
    Unit *u = &units[DEFSCAN];
    dl_off = 0;
    if (dl_t0) {
        InterlockedIncrement64(&dl_time[1][0]);
        InterlockedAdd64(&dl_time[1][1], (LONG64)(__builtin_ia32_rdtsc() - dl_t0));
        dl_t0 = 0;
    }
    DlPlan *p = &dl_pending;
    if (!p->valid) return;
    p->valid = 0;
    InterlockedIncrement64(&dl_hist[3]);
    InterlockedIncrement64(&u->compared);
    int reg = -1;
    for (int k = 0; k < 32 && reg < 0; k++)
        if (c->x[k] != p->regs[k]) reg = k;
    if (reg >= 0) {
        InterlockedIncrement64(&u->mismatches);
        static volatile LONG logged;
        if (InterlockedIncrement(&logged) <= LOG_FIRST)
            hos_log("hl math: defscan MISMATCH: register %d (%#llx / plan %#llx), x9 %#llx / %#llx, x10 %#llx / %#llx", reg,
                    (unsigned long long)c->x[reg], (unsigned long long)p->regs[reg], (unsigned long long)c->x[9], (unsigned long long)p->regs[9],
                    (unsigned long long)c->x[10], (unsigned long long)p->regs[10]);
    }
}

/* ---- occ: the software occlusion rasterizer 0x808226e0's cell loop and Hi-Z pyramid (hl/math/OccRaster.h) ----
   The idea of moving this loop onto a host kernel is siantm's (Longshot a5cae004d, GPL-3); the method here is this tree's. A
   lift hook at the loop's set-up ("80822b6c>80823864 80823864", ids from OCC_BASE) reads the function's state as the guest holds
   it there (self x19, the tiles x20, the stack slots and vector registers the set-up filled), runs hl::math::occ_apply on the
   real tiles and pyramid and takes the jump to the function's epilogue (0x80823864), the guest's last stores to self and the
   registers its loops leave dead (x8 is the pixel count, set). Declined, before the first write (the translation runs): FPCR
   with a bit but FZ, x9 not zero (the set-up's first row), the debug bits of self+1 (the loop's tail tests them), a layout the
   kernel does not know or a pointer outside the guest, a value outside the rules. The check (HL_MATH_CHECK=1, unit "occ")
   replays: the hook runs the kernel on copies of the tiles and the pyramid and keeps the outputs, lets the translation run, and
   the hit of the epilogue (id +1) compares the real tiles, the pyramid, self +0x690 .. +0x6db, x8, the callee-saved registers
   and sp with the plan's (FPSR only counted). HL_MATH_TIME=1 times the whole region, hook to epilogue, by thread name:
   the native path, or the translation (the unit off, or declined). Native by default (HL_MATH_OCC=0 turns it off). */
enum { OC_HITS, OC_ANSWERED, OC_FPCR, OC_STATE, OC_LAYOUT, OC_VALUE, OC_COMPARED, OC_MISMATCH, OC_UNRESOLVED, OC_FPSR, OC_COUNT };
static const char *const oc_name[OC_COUNT] = {"hits", "answered", "fpcr", "state", "layout", "value", "compared", "mismatches",
                                              "unresolved", "fpsr-differs"};
static volatile LONG64 oc_hist[OC_COUNT];
static volatile LONG64 oc_sum[4];   /* what the answered and checked calls were: grid cells, tiles, cells kept, pyramid entries */
enum { OC_THREADS = 12 };
static struct { char name[28]; volatile LONG64 t[2][2]; } oc_th[OC_THREADS];   /* HL_MATH_TIME by thread: [native, translated][calls, ticks] */
static volatile LONG oc_nth, oc_logged;
static _Thread_local int oc_my = -1;
static _Thread_local uint64_t oc_t0;
static _Thread_local uint8_t *oc_scratch;
static _Thread_local size_t oc_scratch_cap;
static void oc_time_add(int side, uint64_t ticks) {
    if (oc_my < 0) {
        const char *nm = hos_thread_name(hos_self());
        int k = -1;
        for (int i = 0; i < oc_nth && i < OC_THREADS; i++)
            if (!strncmp(oc_th[i].name, nm, sizeof oc_th[i].name - 1)) { k = i; break; }
        if (k < 0) {
            const LONG n = InterlockedIncrement(&oc_nth) - 1;
            k = n < OC_THREADS ? (int)n : OC_THREADS - 1;
            if (n < OC_THREADS) snprintf(oc_th[k].name, sizeof oc_th[k].name, "%s", nm);
        }
        oc_my = k;
    }
    InterlockedIncrement64(&oc_th[oc_my].t[side][0]);
    InterlockedAdd64(&oc_th[oc_my].t[side][1], (LONG64)ticks);
}
static void oc_report(void) {
    if (!oc_hist[OC_HITS]) return;
    char line[400];
    int n = 0;
    for (int h = 0; h < OC_COUNT; h++) n += snprintf(line + n, sizeof line - n, " %s %lld", oc_name[h], (long long)oc_hist[h]);
    hos_log("hl math: occ:%s", line);
    if (oc_hist[OC_ANSWERED] + oc_hist[OC_COMPARED])
        hos_log("hl math: occ a call (mean): %.0f grid cells, %.0f tiles, %.0f cells kept, %.0f pyramid entries",
                (double)oc_sum[0] / (oc_hist[OC_ANSWERED] + oc_hist[OC_COMPARED]), (double)oc_sum[1] / (oc_hist[OC_ANSWERED] + oc_hist[OC_COMPARED]),
                (double)oc_sum[2] / (oc_hist[OC_ANSWERED] + oc_hist[OC_COMPARED]), (double)oc_sum[3] / (oc_hist[OC_ANSWERED] + oc_hist[OC_COMPARED]));
    LONG64 tot[2][2] = {{0, 0}, {0, 0}};
    for (int i = 0; i < oc_nth && i < OC_THREADS; i++)
        for (int k = 0; k < 2; k++) {
            if (!oc_th[i].t[k][0]) continue;
            tot[k][0] += oc_th[i].t[k][0];
            tot[k][1] += oc_th[i].t[k][1];
            hos_log("hl math time: occ %s on %s: %lld calls, %.0f ticks a call", k ? "translated" : "native", oc_th[i].name,
                    (long long)oc_th[i].t[k][0], (double)oc_th[i].t[k][1] / oc_th[i].t[k][0]);
        }
    for (int k = 0; k < 2; k++)
        if (tot[k][0])
            hos_log("hl math time: occ %s: %lld calls, %.0f ticks a call", k ? "translated" : "native", (long long)tot[k][0],
                    (double)tot[k][1] / tot[k][0]);
    if (tot[0][0] + tot[1][0])
        hos_log("hl math time: occ all: %lld calls, %.0f ticks a call", (long long)(tot[0][0] + tot[1][0]),
                (double)(tot[0][1] + tot[1][1]) / (tot[0][0] + tot[1][0]));
}
enum { OCC_BASE = 2000, OC_FAR_SCALE = 0x83e60ac4 };
typedef struct {
    int valid;
    uint64_t sp, self, x19, x20, x8;
    uint8_t *tiles, *mips;
    size_t tb, mb;
    uint8_t *copy_tiles, *copy_mips;
    uint8_t selfbytes[0x6db - 0x690];
    uint64_t fpsr;
} OcPlan;
static _Thread_local OcPlan oc_pending;

static float oc_f(uint64_t a) { return *(const float *)GP(a); }
static float oc_v(const Ctx *c, int r, int lane) {
    const uint64_t w = c->vreg[r][lane >> 1];
    const uint32_t u = (uint32_t)(lane & 1 ? (w >> 32) : w);
    float f;
    memcpy(&f, &u, 4);
    return f;
}
/* the call's state from a context at the hook: 0 (o filled), else the counter that says why not */
static int oc_extract(const Ctx *c, hl_math_occ *o, uint8_t **self_out, size_t *tb, size_t *mb) {
    if (c->fpcr & ~FPCR_FZ) return OC_FPCR;
    if (c->x[9] != 0) return OC_STATE;
    const uint64_t sv = c->x[19], tv = c->x[20], sp = c->x[31];
    if (!hl_game_ok(sv, 0x700) || !hl_game_ok(OC_FAR_SCALE, 4)) return OC_LAYOUT;   /* (sp: the running function's own frame; the main thread's stack is a range hl_game_ok does not list) */
    uint8_t *const self = (uint8_t *)GP(sv);
    if (self[1] & 3u) return OC_STATE;   /* (the debug dump and the loop's tail test) */
    const int32_t gw = (int32_t)G32(sv + 0x510), gh = (int32_t)G32(sv + 0x514), tw = (int32_t)G32(sv + 0x5c0), th = (int32_t)G32(sv + 0x5c4);
    const uint8_t td = self[0x6dd];
    if (gw < 1 || gh < 1 || tw < 1 || th < 1 || td < 1 || td > 4) return OC_STATE;
    const uint32_t xc = G32(sv + 0x4f0), zc = G32(sv + 0x500), mcap = G32(sv + 0x6b0), mdc = G32(sv + 0x6c0);
    const uint8_t nm = self[0x6d8];
    const uint64_t gn = (uint64_t)(uint32_t)gw * (uint32_t)gh, tn = (uint64_t)(uint32_t)tw * (uint32_t)th;
    if (gn > (1u << 20) || tn > (1u << 22) || mcap > (1u << 22) || (nm > 0 && mcap == 0)) return OC_STATE;
    const uint64_t xm = xc ? ((uint32_t)gw < xc ? (uint64_t)(uint32_t)gw : xc) - 1ull : 0ull;
    const uint64_t zm = zc ? ((uint32_t)gh < zc ? (uint64_t)(uint32_t)gh : zc) - 1ull : 0ull;
    const uint64_t mdn = nm > 0 ? (mdc > 0 ? (nm < mdc ? nm : mdc) : 1ull) : 0ull;
    *tb = (size_t)tn * 8u;
    *mb = nm > 0 ? (size_t)mcap * 12u : 0u;
    const uint64_t hv = G64(sv + 0x650), fv = G64(sv + 0x658), xv = G64(sv + 0x4f8), zv = G64(sv + 0x508);
    const uint64_t dv = G64(sv + 0x6c8), mv = G64(sv + 0x6b8);
    if (!hl_game_ok(hv, gn * 4) || !hl_game_ok(fv, gn) || !hl_game_ok(xv, xm * 48 + 16) || !hl_game_ok(zv, zm * 48 + 16) ||
        !hl_game_ok(tv, *tb) || (nm > 0 && (!hl_game_ok(dv, mdn * 6) || !hl_game_ok(mv, *mb))))
        return OC_LAYOUT;
    memset(o, 0, sizeof *o);
    o->grid_w = gw, o->grid_h = gh, o->tile_w = tw, o->tile_h = th;
    o->x_cnt = xc, o->z_cnt = zc, o->mip_cap = mcap, o->mip_desc_cnt = mdc;
    o->full_mask = (uint32_t)c->x[12];
    o->flag_mask = G32(sp + 0x0c), o->flag_hi_bit = G32(sp + 0x10);
    o->tile_dim = td, o->n_mips = nm, o->max_mip_cfg = self[0x6d9], o->interior = (uint8_t)(c->x[13] & 1u);
    o->y_min = oc_f(sv + 0x1d8), o->y_max = oc_f(sv + 0x1dc), o->height_step = oc_f(sp + 0x1c);
    o->far_depth = oc_f(sv + 0x44c), o->far_scale = oc_f(OC_FAR_SCALE), o->cull_min_z = oc_f(sp + 0x20);
    o->clamp_depth_min = oc_f(sp + 0x14), o->flag_depth_thresh = oc_f(sp + 0x18), o->bias = oc_f(sv + 0x67c);
    o->sw = oc_f(sp + 0x58), o->sw_m1 = oc_f(sp + 0x54), o->sh = oc_f(sp + 0x50), o->sh_m1 = oc_f(sp + 0x4c);
    o->screen_h = (int32_t)c->x[10];
    o->vx[0] = oc_v(c, 7, 0), o->vx[1] = oc_v(c, 25, 0), o->vx[2] = oc_f(sp + 0xa0), o->vx[3] = oc_f(sp + 0x90);
    o->vy[0] = oc_v(c, 12, 0), o->vy[1] = oc_v(c, 26, 0), o->vy[2] = oc_f(sp + 0x80), o->vy[3] = oc_f(sp + 0x70);
    o->vz[0] = oc_v(c, 31, 0), o->vz[1] = oc_f(sp + 0x24), o->vz[2] = oc_f(sp + 0x2c), o->vz[3] = oc_f(sp + 0x28);
    o->vw[0] = oc_v(c, 9, 0), o->vw[1] = oc_v(c, 24, 0), o->vw[2] = oc_f(sp + 0x60), o->vw[3] = oc_f(sp + 0x5c);
    o->heights = (const float *)GP(hv), o->cell_flags = (const uint8_t *)GP(fv);
    o->x_bounds = (const uint8_t *)GP(xv), o->z_bounds = (const uint8_t *)GP(zv);
    o->mip_descs = nm > 0 ? (const uint8_t *)GP(dv) : NULL;
    o->tiles = (uint8_t *)GP(tv);
    o->mips = nm > 0 ? (uint8_t *)GP(mv) : NULL;
    *self_out = self;
    return 0;
}
static void oc_self_out(uint8_t *self, const hl_math_occ *o) {
    memcpy(self + 0x690, o->stats, 16);
    memcpy(self + 0x6a0, &o->global_min, 4);
    memcpy(self + 0x6a4, &o->global_max, 4);
    self[0x6a8] = o->global_flags;
    self[0x6da] = o->max_mip_out;
}
static int oc_hook(Ctx *c) {
    Unit *u = &units[OCC];
    if (started != 1) start();
    if (!u->native_on && !u->check_on && !time_on) return 0;
    if (c->x[9] != 0) return 0;   /* (the loop's later rows: the hook sits on the row loop's back edge; a call is its first row) */
    const int counting = log_on || time_on;
    if (counting) {
        InterlockedIncrement64(&oc_hist[OC_HITS]);
        if (log_on) {
            static volatile LONG once;
            if (!InterlockedExchange(&once, 1)) atexit(oc_report);
            static volatile LONG64 last;
            const int64_t now = hos_now_ns(), was = last;
            if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) oc_report();
        }
    }
    OcPlan *p = &oc_pending;
    if (p->valid) {   /* (a plan the translation never closed) */
        InterlockedIncrement64(&oc_hist[OC_UNRESOLVED]);
        InterlockedIncrement64(&u->mismatches);
        p->valid = 0;
    }
    const uint64_t t0 = time_on ? __builtin_ia32_rdtsc() : 0;
    if (!u->native_on && !u->check_on) {   /* (HL_MATH_TIME with the unit off: the translation, timed to the epilogue) */
        oc_t0 = t0;
        return 0;
    }
    hl_math_occ o;
    uint8_t *self = NULL;
    size_t tb = 0, mb = 0;
    const int why = oc_extract(c, &o, &self, &tb, &mb);
    if (why) {
        if (counting) InterlockedIncrement64(&oc_hist[why]);
        oc_t0 = t0;
        return 0;
    }
    if (u->check_on) {
        const size_t need = tb + mb;
        if (oc_scratch_cap < need) {
            uint8_t *q = (uint8_t *)realloc(oc_scratch, need);
            if (!q) return 0;
            oc_scratch = q;
            oc_scratch_cap = need;
        }
        uint8_t *const ct = oc_scratch, *const cm = oc_scratch + tb;
        memcpy(ct, o.tiles, tb);
        if (mb) memcpy(cm, o.mips, mb);
        hl_math_occ sh = o;
        sh.tiles = ct;
        sh.mips = mb ? cm : NULL;
        const int r = hl_math_occ_raster(&sh);
        if (r) {
            InterlockedIncrement64(&oc_hist[r == 1 ? OC_LAYOUT : OC_VALUE]);
            return 0;
        }
        InterlockedAdd64(&oc_sum[0], (LONG64)o.grid_w * o.grid_h);
        InterlockedAdd64(&oc_sum[1], (LONG64)o.tile_w * o.tile_h);
        InterlockedAdd64(&oc_sum[2], sh.cells_kept);
        InterlockedAdd64(&oc_sum[3], o.mip_cap);
        p->valid = 1;
        p->sp = c->x[31], p->self = c->x[19], p->x19 = c->x[19], p->x20 = c->x[20];
        p->x8 = sh.pixel_count;
        p->tiles = o.tiles, p->mips = o.mips, p->tb = tb, p->mb = mb;
        p->copy_tiles = ct, p->copy_mips = cm;
        uint8_t tmp[0x6db];
        memcpy(tmp + 0x690, self + 0x690, sizeof p->selfbytes);
        oc_self_out(tmp, &sh);
        memcpy(p->selfbytes, tmp + 0x690, sizeof p->selfbytes);
        p->fpsr = c->fpsr | FPSR_IXC;
        oc_t0 = 0;
        return 0;   /* (the translation runs the loops; the epilogue's hit compares) */
    }
    const int r = hl_math_occ_raster(&o);
    if (r) {
        if (counting) InterlockedIncrement64(&oc_hist[r == 1 ? OC_LAYOUT : OC_VALUE]);
        if (r == 2) count_why(u);
        oc_t0 = t0;
        return 0;
    }
    if (counting) {
        InterlockedAdd64(&oc_sum[0], (LONG64)o.grid_w * o.grid_h);
        InterlockedAdd64(&oc_sum[1], (LONG64)o.tile_w * o.tile_h);
        InterlockedAdd64(&oc_sum[2], o.cells_kept);
        InterlockedAdd64(&oc_sum[3], o.mip_cap);
    }
    oc_self_out(self, &o);
    HOS_WRITTEN(o.tiles, tb);
    if (mb) HOS_WRITTEN(o.mips, mb);
    HOS_WRITTEN(self + 0x690, 0x6db - 0x690);
    c->x[8] = o.pixel_count;
    c->fpsr |= FPSR_IXC;
    if (counting) {
        InterlockedIncrement64(&oc_hist[OC_ANSWERED]);
        InterlockedIncrement64(&u->answered);
    }
    if (time_on) oc_time_add(0, __builtin_ia32_rdtsc() - t0);
    return 1;
}
/* the hit of 0x80823864, where the loops end (the check's comparison, the translation's timing) */
static void oc_arrive(Ctx *c) {
    Unit *u = &units[OCC];
    if (oc_t0) {
        oc_time_add(1, __builtin_ia32_rdtsc() - oc_t0);
        oc_t0 = 0;
    }
    OcPlan *p = &oc_pending;
    if (!p->valid || c->x[19] != p->x19) return;
    p->valid = 0;
    InterlockedIncrement64(&u->compared);
    InterlockedIncrement64(&oc_hist[OC_COMPARED]);
    const char *what = NULL;
    size_t at = 0;
    if ((uint32_t)c->x[8] != (uint32_t)p->x8) what = "pixel count";
    else if (c->x[31] != p->sp || c->x[19] != p->x19 || c->x[20] != p->x20) what = "registers";
    else if (memcmp(GP(p->self + 0x690), p->selfbytes, sizeof p->selfbytes)) {
        what = "self";
        while (((const uint8_t *)GP(p->self + 0x690))[at] == p->selfbytes[at]) at++;
    } else if (memcmp(p->tiles, p->copy_tiles, p->tb)) {
        what = "tile";
        while (p->tiles[at] == p->copy_tiles[at]) at++;
    } else if (p->mb && memcmp(p->mips, p->copy_mips, p->mb)) {
        what = "mip";
        while (p->mips[at] == p->copy_mips[at]) at++;
    }
    if (c->fpsr != p->fpsr) {   /* (sticky flags: counted; a bit the plan has and the translation lacks cannot be) */
        InterlockedIncrement64(&oc_hist[OC_FPSR]);
        if (p->fpsr & ~c->fpsr) what = what ? what : "fpsr";
    }
    if (what) {
        InterlockedIncrement64(&oc_hist[OC_MISMATCH]);
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&oc_logged) <= LOG_FIRST)
            hos_log("hl math: occ MISMATCH: %s at %zu (tile %zu byte %zu), x8 %#llx / plan %#llx, fpsr %#llx / %#llx", what, at,
                    at / 8, at % 8, (unsigned long long)c->x[8], (unsigned long long)p->x8, (unsigned long long)c->fpsr,
                    (unsigned long long)p->fpsr);
    }
}

/* ---- tailcopy and tailscan: two plain pieces of the contact solver's per-record tail (physics-loops.md 23) ----
   tailcopy: after a record's contact-point output the guest copies the record's impulses (byte +4 floats, from x22) into the
   contact point (x8 +0x40), by a four-wide move, an unrolled loop of eight and a loop of one. A lift hook at the label 0x8177e39c
   ("8177e39c>8177e480", id 116) does the copy at once (memcpy, bit for bit: the guest moves words), sets the registers the guest
   holds at the label 0x8177e480 (id 117) and takes the jump. Declined: flag bit 0 of w11 (the guest skips the copy), no points,
   source and destination overlapping. The check replays: the hook keeps the plan (registers, the bytes the destination must
   hold), the translation runs, the hit of the label 0x8177e480 compares the registers x0 .. x30 and the destination's bytes.
   tailscan: the two "fire modifier" loops (0x8177e6ac with the list at x23 +0xbb8 / +0xbc8, 0x8177e4ec with +0xcc8 / +0xcd8)
   walk 16-byte entries (a mask at the entry's +0 as x26 -8, an object at +8 as x26) and call the object's vtable only for an
   entry whose mask has a bit of the record's mask (at x24 +x28) set. The lift hook at the loop-back label (ids 106, 103) looks
   ahead for the next such entry and sets x25 and x26 (the guest then adds one entry and tests it) so that the translation does
   not step through the entries that cannot match; with none left it leaves x25 and x26 where the guest's exit has them. A pure
   integer test of memory nothing writes between the hook and the guest's own test, so no replay could see more than the two
   end states: the unit is by construction, not replayed, and stays off until a run shows it cheaper. */
static volatile LONG64 tc_time[2][2];
static volatile LONG64 ts_entries, ts_skipped, ts_calls;
typedef struct {
    int valid;
    uint64_t rec, dst, regs[32];
    uint32_t n;
    uint8_t bytes[1024];
} TcPlan;
static _Thread_local TcPlan tc_pending;
static _Thread_local uint64_t tc_t0;
static void tc_report(void) {
    for (int k = 0; k < 2; k++)
        if (tc_time[k][0])
            hos_log("hl math time: tailcopy %s: %lld calls, %.0f ticks a call", k ? "translated" : "native", (long long)tc_time[k][0],
                    (double)tc_time[k][1] / tc_time[k][0]);
    if (units[TAILCOPY].compared || units[TAILCOPY].answered)
        hos_log("hl math: tailcopy: answered %lld compared %lld mismatches %lld", (long long)units[TAILCOPY].answered,
                (long long)units[TAILCOPY].compared, (long long)units[TAILCOPY].mismatches);
    if (ts_calls) hos_log("hl math: tailscan: %lld hooks, %lld entries looked at, %lld skipped", (long long)ts_calls, (long long)ts_entries, (long long)ts_skipped);
}
/* the registers the copy leaves (x9 the loops' counter, x10 / x11 the destination / source pointers or the unrolled loop's index,
   x12 / x13 the unrolled loop's pointers) */
static void tc_regs(uint64_t *x, uint32_t n) {
    const uint64_t dst = x[8] + 0x40, src = x[22];
    x[9] = n;
    if (n == 4) return;
    x[9] = 0;
    const uint64_t b = n & 0xf8u, r = n & 7u;
    if (n >= 8) {
        x[12] = x[8] + 0x5c + 4 * b;
        x[13] = src + 0x10 + 4 * b;
    }
    if (n >= 8 && r == 0) {
        x[10] = b;
        x[11] = (uint64_t)(-(int64_t)b);
    } else {
        x[10] = dst + 4ULL * n;
        x[11] = src + 4ULL * n;
    }
}
static int tailcopy_hook(Ctx *c) {
    Unit *u = &units[TAILCOPY];
    if (started != 1) start();
    if (!u->native_on && !u->check_on && !time_on) return 0;
    if (log_on) live_log();
    const uint64_t rec = c->x[24];
    const uint32_t n = *(const uint8_t *)GP(rec + 4);
    if ((c->x[11] & 1) || n == 0) return 0;
    const uint64_t dst = c->x[8] + 0x40, src = c->x[22];
    if (dst < src + 4ULL * n && src < dst + 4ULL * n) return 0;   /* (overlapping: the guest's order matters) */
    TcPlan *p = &tc_pending;
    if (p->valid) {   /* (a plan the translation never closed) */
        InterlockedIncrement64(&u->mismatches);
        p->valid = 0;
    }
    if (!u->native_on && !u->check_on) {   /* (HL_MATH_TIME with the unit off: time the translation from here to the label) */
        tc_t0 = __builtin_ia32_rdtsc();
        return 0;
    }
    if (u->check_on) {
        p->rec = rec;
        p->n = n;
        p->dst = dst;
        memcpy(p->regs, c->x, sizeof p->regs);
        tc_regs(p->regs, n);
        memcpy(p->bytes, GP(src), 4ULL * n);
        p->valid = 1;
        return 0;
    }
    const uint64_t t0 = time_on ? __builtin_ia32_rdtsc() : 0;
    memcpy(GP(dst), GP(src), 4ULL * n);
    rw_span(GP(dst), 4ULL * n);
    tc_regs(c->x, n);
    if (time_on) {
        InterlockedIncrement64(&tc_time[0][0]);
        InterlockedAdd64(&tc_time[0][1], (LONG64)(__builtin_ia32_rdtsc() - t0));
        InterlockedIncrement64(&u->answered);
    }
    return 1;
}
static void tailcopy_arrive(Ctx *c) {   /* the hit of 0x8177e480 */
    Unit *u = &units[TAILCOPY];
    if (tc_t0) {
        InterlockedIncrement64(&tc_time[1][0]);
        InterlockedAdd64(&tc_time[1][1], (LONG64)(__builtin_ia32_rdtsc() - tc_t0));
        tc_t0 = 0;
    }
    TcPlan *p = &tc_pending;
    if (!p->valid || c->x[24] != p->rec) return;
    p->valid = 0;
    InterlockedIncrement64(&u->compared);
    int bad = 0, reg = -1;
    for (int k = 0; k < 32 && reg < 0; k++)
        if (c->x[k] != p->regs[k]) reg = k;
    if (reg >= 0) bad = 1;
    if (memcmp(GP(p->dst), p->bytes, 4ULL * p->n) != 0) bad = 1;
    if (bad) {
        InterlockedIncrement64(&u->mismatches);
        static volatile LONG logged;
        if (InterlockedIncrement(&logged) <= LOG_FIRST)
            hos_log("hl math: tailcopy MISMATCH: %u floats, register %d (%#llx / plan %#llx)", p->n, reg,
                    reg >= 0 ? (unsigned long long)c->x[reg] : 0ULL, reg >= 0 ? (unsigned long long)p->regs[reg] : 0ULL);
    }
}
/* the loop-back label of a fire-modifier loop: look ahead (count at x23 +cnt_off, entries from x23 +cnt_off +0x10) */
static void tailscan(Ctx *c, unsigned cnt_off) {
    Unit *u = &units[TAILSCAN];
    if (!u->native_on) return;
    const uint64_t rmask = G64(c->x[24] + c->x[28]);
    const int64_t cnt = (int32_t)G32(c->x[23] + cnt_off);
    int64_t j = (int64_t)c->x[25] + 1;
    uint64_t p = c->x[26] + 16;
    const int64_t j0 = j;
    while (j < cnt && !(G64(p - 8) & rmask)) {
        j++;
        p += 16;
    }
    if (j == j0) return;
    c->x[25] = (uint64_t)(j - 1);
    c->x[26] = p - 16;
    if (log_on || time_on) {
        InterlockedIncrement64(&ts_calls);
        InterlockedAdd64(&ts_entries, cnt - j0);
        InterlockedAdd64(&ts_skipped, j - j0);
    }
}

/* ---- rows7: the contact solver's inline rows of a first-form record of its bit 7 path (physics-loops.md 21) ----
   A lift hook at the label 0x8177db2c ("8177db2c>8177dd64": hl_math_probe_jump, id 114) sees every bit 7 record of the first form
   (flags bits 8 and 9 clear) just before the guest sets up its rows. For one without a friction kind (flags bits 4 and 5 clear) the
   native rows (hl::math::contact_rows_f0: one body moving, or against a second still body) are run on the frame, the registers the
   guest holds where its loop ends are set (x8 the flags, x9 byte +5, x10 the point count, and for a record with points x11 the
   point pointer past the last, x12 the impulse pointer past the last, x13 zero, x14 the last compare's mask word) and the hook
   takes the jump to the label 0x8177dd64 (id 115). Everything else, or a value outside the rules, runs translated.
   The check replays as for rows: the hook runs the kernel on copies, the translation runs, the hit of the label 0x8177dd64
   compares the frame (0x3920 bytes), the impulses and x0 .. x30. */
static volatile LONG64 r7_hist[RW_COUNT];
static volatile LONG64 r7_time[2][2];
static volatile LONG r7_logged;
static void r7_report(void) {
    if (!r7_hist[RW_HITS]) return;
    char line[600];
    int n = 0;
    for (int h = 0; h < RW_COUNT; h++) n += snprintf(line + n, sizeof line - n, " %s %lld", rw_name[h], (long long)r7_hist[h]);
    hos_log("hl math: rows7:%s", line);
    for (int k = 0; k < 2; k++)
        if (r7_time[k][0])
            hos_log("hl math time: rows7 %s: %lld calls, %.0f ticks a call", k ? "translated" : "native", (long long)r7_time[k][0],
                    (double)r7_time[k][1] / r7_time[k][0]);
}
static void live_report(void) {
    r7_report();
    dl_report();
    tc_report();
}
/* (the hooks' counters under HL_MATH_LOG, HL_MATH_TIME or the check: every 10 s and at exit) */
static void live_log(void) {
    static volatile LONG once;
    if (!InterlockedExchange(&once, 1)) atexit(live_report);
    static volatile LONG64 last;
    const int64_t now = hos_now_ns(), was = last;
    if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) live_report();
}
static _Thread_local RwPlan r7_pending;
static _Thread_local uint64_t r7_t0;

static void r7_regs(uint64_t *x, uint64_t rec, uint64_t x22, uint32_t flags, uint32_t n, uint32_t w14) {
    x[8] = flags;
    x[9] = *(const uint8_t *)GP(rec + 5);
    x[10] = n;
    if (n) {
        x[11] = rec + 0x40 + 32ULL * n;
        x[12] = x22 + 4ULL * n;
        x[13] = 0;
        x[14] = w14;
    }
}
static int r7_run(Ctx *c, uint8_t *frame, float *imp, uint32_t *w14, int *why) {
    uint32_t m = 0;
    for (int k = 0; k < 4; k++) m += G32(RW_MASKS + 4 * k);
    return hl_math_contact_rows_f0(frame, GP(c->x[24]), GP(c->x[0]), imp, m, (c->fpcr & FPCR_FZ) != 0, w14, why);
}
static int rows7_hook(Ctx *c) {
    Unit *u = &units[ROWS7];
    if (started != 1) start();
    if (!u->native_on && !u->check_on && !time_on) return 0;
    const uint64_t rec = c->x[24], sp = c->x[31];
    const uint32_t flags = *(const uint16_t *)GP(rec);
    if ((flags & 0x330) != 0) return 0;   /* (another form, a friction kind: the translation's, uncounted) */
    const int counting = log_on || time_on;
    if (counting) InterlockedIncrement64(&r7_hist[RW_HITS]);
    if (log_on) live_log();
    RwPlan *p = &r7_pending;
    if (p->valid) {   /* (a plan the translation never closed) */
        InterlockedIncrement64(&r7_hist[RW_UNRESOLVED]);
        InterlockedIncrement64(&u->mismatches);
        p->valid = 0;
    }
    const uint32_t n = *(const uint8_t *)GP(rec + 4);
    if (c->fpcr & ~FPCR_FZ) { if (counting) InterlockedIncrement64(&r7_hist[RW_FPCR]); return 0; }
    if (c->x[20] != sp + 0x3830) { if (counting) InterlockedIncrement64(&r7_hist[RW_FRAME]); return 0; }
    if (n > 32) { if (counting) InterlockedIncrement64(&r7_hist[RW_POINTS]); return 0; }
    uint32_t w14 = 0;
    int why = 0;
    if (!u->native_on && !u->check_on) {   /* (HL_MATH_TIME with the unit off: time the translation from here to the label) */
        r7_t0 = __builtin_ia32_rdtsc();
        return 0;
    }
    if (u->check_on) {
        memcpy(p->frame, GP(sp), RW_KFRAME);
        memcpy(p->imp, GP(c->x[22]), 4 * n);
        if (!r7_run(c, p->frame, p->imp, &w14, &why)) {
            InterlockedIncrement64(&r7_hist[why == 1 ? RW_FORM : why == 2 ? RW_POINTS : RW_VALUES]);
            return 0;
        }
        p->valid = 1;
        p->rec = rec;
        p->sp = sp;
        p->x22 = c->x[22];
        p->n = n;
        memcpy(p->regs, c->x, sizeof p->regs);
        r7_regs(p->regs, rec, c->x[22], flags, n, w14);
        p->fpsr = c->fpsr;
        return 0;
    }
    const uint64_t t0 = time_on ? __builtin_ia32_rdtsc() : 0;
    if (!r7_run(c, (uint8_t *)GP(sp), (float *)GP(c->x[22]), &w14, &why)) {
        if (counting) InterlockedIncrement64(&r7_hist[why == 1 ? RW_FORM : why == 2 ? RW_POINTS : RW_VALUES]);
        return 0;
    }
    if (n) rw_span(GP(c->x[22]), 4 * n);
    r7_regs(c->x, rec, c->x[22], flags, n, w14);
    if (counting) {
        InterlockedIncrement64(&r7_hist[RW_ANSWERED]);
        InterlockedIncrement64(&u->answered);
    }
    if (time_on) {
        InterlockedIncrement64(&r7_time[0][0]);
        InterlockedAdd64(&r7_time[0][1], (LONG64)(__builtin_ia32_rdtsc() - t0));
    }
    return 1;
}
static void rows7_arrive(Ctx *c) {
    Unit *u = &units[ROWS7];
    if (r7_t0) {
        const uint64_t t = __builtin_ia32_rdtsc() - r7_t0;
        r7_t0 = 0;
        InterlockedIncrement64(&r7_time[1][0]);
        InterlockedAdd64(&r7_time[1][1], (LONG64)t);
    }
    RwPlan *p = &r7_pending;
    if (!p->valid || c->x[24] != p->rec) return;
    p->valid = 0;
    InterlockedIncrement64(&u->compared);
    InterlockedIncrement64(&r7_hist[RW_COMPARED]);
    const uint64_t sp = c->x[31];
    int bad = sp != p->sp;
    if (c->fpsr != p->fpsr) {
        InterlockedIncrement64(&r7_hist[RW_REGS_DIFFER]);
        if (p->fpsr & ~c->fpsr) bad = 1;
    }
    int reg = -1, off = -1;
    for (int k = 0; k < 32 && reg < 0; k++)
        if (c->x[k] != p->regs[k]) reg = k;
    if (reg >= 0) bad = 1;
    const uint8_t *now = (const uint8_t *)GP(sp);
    for (int i = 0; i < RW_KFRAME && off < 0; i++)
        if (now[i] != p->frame[i]) off = i;
    if (off >= 0) bad = 1;
    int impbad = -1;
    for (uint32_t i = 0; i < p->n && impbad < 0; i++)
        if (memcmp((const uint8_t *)GP(p->x22) + 4 * i, &p->imp[i], 4) != 0) impbad = (int)i;
    if (impbad >= 0) bad = 1;
    if (bad) {
        InterlockedIncrement64(&r7_hist[RW_MISMATCH]);
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&r7_logged) <= LOG_FIRST)
            hos_log("hl math: rows7 MISMATCH: %u points, register %d (%#llx / plan %#llx), frame byte %#x, impulse %d, sp %#llx / %#llx, "
                    "fpsr %#llx / %#llx", p->n, reg, reg >= 0 ? (unsigned long long)c->x[reg] : 0ULL,
                    reg >= 0 ? (unsigned long long)p->regs[reg] : 0ULL, off, impbad, (unsigned long long)sp, (unsigned long long)p->sp,
                    (unsigned long long)c->fpsr, (unsigned long long)p->fpsr);
    }
}

/* ---- bend: 0x81c7f880, one pass of a cloth's bend constraints (physics-loops.md 14.1) ----
   A leaf: it moves the cloth's particles in place, four a constraint, in order. The native pass writes in place too;
   when a value is outside the Guard's rules it puts every particle back and makes the pass again with the translation's
   exact operations (hl/math/Ops.h: the game's cloths hold a quiet NaN in their particles' fourth lane).
   The check runs the native pass, keeps what it left in the particles it touched, puts them back, runs the translation
   for real and compares those particles' 16 bytes. */
static int run_bend(Unit *u, Ctx *c) {
    if (bypass) return 0;
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    InterlockedIncrement64(&u->calls);
    InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
    InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
        report(0);
    }
    if (c->fpcr & ~FPCR_FZ) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    const int32_t count = (int32_t)c->x[0];
    if (count < 1) return 0;
    const uint64_t particles = c->x[1], cons = c->x[3];
    uint8_t *P = (uint8_t *)GP(particles);
    static _Thread_local uint8_t *snap;
    static _Thread_local size_t snap_cap;
    if (u->check_on) {   /* (the touched particles before: index, then 16 bytes, for each of the 4 count indices) */
        const size_t need = (size_t)count * 4 * 20;
        if (need > snap_cap) {
            free(snap);
            snap = (uint8_t *)malloc(need * 2);
            snap_cap = snap ? need * 2 : 0;
            if (!snap) return 0;
        }
        for (int32_t n = 0; n < count; n++)
            for (int j = 0; j < 4; j++) {
                const uint32_t ix = *(const uint16_t *)GP(cons + 32 * (uint64_t)n + 24 + 2 * j);
                uint8_t *s = snap + ((size_t)n * 4 + j) * 20;
                memcpy(s, &ix, 4);
                memcpy(s + 4, P + 16 * (size_t)ix, 16);
            }
    }
    const hl_math_exact ex = {.ctx = c, .f32 = sil_f32, .add64 = sil_add64, .fz = (c->fpcr & FPCR_FZ) != 0};
    if (!hl_math_cloth_bend(count, P, GP(c->x[2]), GP(cons), GP(c->x[4]), GP(c->x[5]), GP(G64(BOX_BIAS_PTR)), &ex)) {
        InterlockedIncrement64(&u->declined_inputs);
        count_why(u);
        return 0;
    }
    if (!u->check_on) {
        c->fpsr |= FPSR_IXC;
        InterlockedIncrement64(&u->answered);
        return 1;
    }
    /* the check: the native results kept beside the snapshot, the particles put back, the translation for real */
    static _Thread_local uint8_t *mine;
    static _Thread_local size_t mine_cap;
    const size_t total = (size_t)count * 4;
    if (total * 16 > mine_cap) {
        free(mine);
        mine = (uint8_t *)malloc(total * 32);
        mine_cap = mine ? total * 32 : 0;
        if (!mine) return 0;   /* (the native results stay: they are the ones the check would compare) */
    }
    for (size_t e = 0; e < total; e++) {
        uint32_t ix;
        memcpy(&ix, snap + e * 20, 4);
        memcpy(mine + e * 16, P + 16 * (size_t)ix, 16);
    }
    for (size_t e = total; e-- > 0;) {
        uint32_t ix;
        memcpy(&ix, snap + e * 20, 4);
        memcpy(P + 16 * (size_t)ix, snap + e * 20 + 4, 16);
    }
    bypass = 1;
    u->translated(c);
    bypass = 0;
    InterlockedIncrement64(&u->compared);
    for (size_t e = 0; e < total; e++) {
        uint32_t ix;
        memcpy(&ix, snap + e * 20, 4);
        if (!memcmp(P + 16 * (size_t)ix, mine + e * 16, 16)) continue;
        /* (a particle touched again later holds the later value on both sides: compare each at its last touch) */
        int later = 0;
        for (size_t f = e + 1; f < total && !later; f++) later = !memcmp(snap + f * 20, &ix, 4);
        if (later) continue;
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&u->logged) <= LOG_FIRST) {
            char a[64], b[64], h[64];
            hex(a, sizeof a, P + 16 * (size_t)ix, 16);
            hex(b, sizeof b, mine + e * 16, 16);
            hex(h, sizeof h, snap + e * 20 + 4, 16);
            hos_log("hl math: bend MISMATCH particle %u (constraint %d of %d), fpcr %#llx: translated %s / native %s / before %s",
                    ix, (int)(e / 4), count, (unsigned long long)c->fpcr, a, b, h);
        }
        break;
    }
    return 1;
}

/* ---- link: 0x81c86720, one pass of a cloth's standard link constraints (physics-loops.md 14.2) ----
   Reached through the constraint set's virtual "apply" (HL_ANSWER). s0 the stiffness (none above zero: nothing is
   done), x0 the constraint set (+0x28 the constraints, +0x30 their count), x1 the simulation data (+0x20 the particles,
   +0x18 -> +0x40 the particles' data). Around its loop the function times itself with the phive timer of the thread's
   Havok context (`tpidr +0x20` -> +0x3e0) and, with Havok's profiler on, writes monitor records: the native answer runs
   the loop first (it puts every particle back when a value is outside the rules, and the translation then runs whole),
   then the timer's two calls with the guest's arguments; declined before anything: no Havok context on the thread yet
   (the function makes it), the profiler on, an FPCR with a bit but FZ. The check runs the native loop, keeps the touched
   particles, puts them back, runs the translation whole for real, compares the particles' 16 bytes. */
#define LINK_NAME_IN 0x83dd9798ULL
/* The cloth constraint sets laid out as link's (the set's +0x28 the constraints, +0x30 their count; the simulation's +0x20
   the particles, +0x18 -> +0x40 their data; s0 the stiffness, nothing done unless above zero; the phive timer around
   the loop): what differs from one to the other */
typedef struct {
    uint32_t stride;            /* bytes a constraint (the two particles' 16-bit indices first) */
    uint64_t name, name_end;    /* the phive timer's name at entry */
    uint32_t frame, fp;         /* the guest's frame: sp and x29 below the caller's stack pointer */
    uint64_t ret;               /* the timer entry's return address */
    int (*pass)(int32_t count, void *particles, const void *data, const void *constraints, float k, const hl_math_exact *ex);
} LinkKind;
static int link_pass(int32_t count, void *P, const void *data, const void *cons, float k, const hl_math_exact *ex) {
    return hl_math_cloth_link(count, P, data, cons, k, ex);
}
static int bendlink_pass(int32_t count, void *P, const void *data, const void *cons, float k, const hl_math_exact *ex) {
    return hl_math_cloth_bendlink(count, P, data, cons, k, GP(G64(BOX_BIAS_PTR)), ex);
}
static const LinkKind link_kind = {12, LINK_NAME_IN, LINK_NAME_IN + 0x1b, 0x60, 0x50, 0x81c86880ULL, link_pass};
/* (0x81c7d2e0, "Bend Link Constraints": 20 bytes a constraint) */
#define BENDLINK_NAME_IN 0x83d3247aULL
static const LinkKind bendlink_kind = {20, BENDLINK_NAME_IN, BENDLINK_NAME_IN + 0x17, 0x60, 0x50, 0x81c7d440ULL, bendlink_pass};
/* (0x81c88940, "Stretch Link Constraints": 12 bytes a constraint, no particle data: x1 +0x18 is not read) */
#define STRETCH_NAME_IN 0x83d0bd7aULL
static int stretch_pass(int32_t count, void *P, const void *data, const void *cons, float k, const hl_math_exact *ex) {
    (void)data;
    return hl_math_cloth_stretch(count, P, cons, k, ex);
}
static const LinkKind stretch_kind = {12, STRETCH_NAME_IN, STRETCH_NAME_IN + 0x1a, 0x60, 0x40, 0x81c88a98ULL, stretch_pass};
static int run_linkset(Unit *u, Ctx *c, const LinkKind *K) {
    if (bypass) return 0;
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    InterlockedIncrement64(&u->calls);
    InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
    InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
        report(0);
    }
    if (c->fpcr & ~FPCR_FZ) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    uint32_t kb;
    memcpy(&kb, c->vreg[0], 4);
    float k;
    memcpy(&k, &kb, 4);
    const int nan = (kb & 0x7fffffffu) > 0x7f800000u;
    const uint32_t kf = (c->fpcr & FPCR_FZ) && !(kb & 0x7f800000u) ? (kb & 0x80000000u) : kb;   /* (FZ: the compare flushes) */
    float kz;
    memcpy(&kz, &kf, 4);
    if (!nan && !(kz > 0.0f)) return 0;   /* (nothing to do: the translation returns at once; let it) */
    const uint64_t ctx = G64(c->tpidr_el0 + 0x20);
    if (!ctx || *(const uint8_t *)GP(G64(SIL_PROFILER_FLAG))) {
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    const uint64_t set = c->x[0], sim = c->x[1];
    const int32_t count = (int32_t)G32(set + 0x30);
    const uint64_t cons = G64(set + 0x28), particles = G64(sim + 0x20);
    const uint64_t data = K == &stretch_kind ? 0 : G64(G64(sim + 0x18) + 0x40);
    uint8_t *P = (uint8_t *)GP(particles);
    static _Thread_local uint8_t *snap, *mine;
    static _Thread_local size_t cap;
    const size_t total = count > 0 ? (size_t)count * 2 : 0;
    if (u->check_on) {
        if (total * 20 > cap) {
            free(snap), free(mine);
            snap = (uint8_t *)malloc(total * 40);
            mine = (uint8_t *)malloc(total * 32);
            cap = snap && mine ? total * 40 / 2 : 0;
            if (!cap) return 0;
        }
        for (size_t e = 0; e < total; e++) {
            const uint32_t ix = *(const uint16_t *)GP(cons + K->stride * (uint64_t)(e / 2) + 2 * (e & 1));
            memcpy(snap + e * 20, &ix, 4);
            memcpy(snap + e * 20 + 4, P + 16 * (size_t)ix, 16);
        }
    }
    const hl_math_exact ex = {.ctx = c, .f32 = sil_f32, .add64 = sil_add64, .fz = (c->fpcr & FPCR_FZ) != 0};
    if (count > 0 && !K->pass(count, P, GP(data), GP(cons), k, &ex)) {
        InterlockedIncrement64(&u->declined_inputs);
        count_why(u);
        return 0;
    }
    if (u->check_on) {
        for (size_t e = 0; e < total; e++) {
            uint32_t ix;
            memcpy(&ix, snap + e * 20, 4);
            memcpy(mine + e * 16, P + 16 * (size_t)ix, 16);
        }
        for (size_t e = total; e-- > 0;) {
            uint32_t ix;
            memcpy(&ix, snap + e * 20, 4);
            memcpy(P + 16 * (size_t)ix, snap + e * 20 + 4, 16);
        }
        bypass = 1;
        u->translated(c);
        bypass = 0;
        InterlockedIncrement64(&u->compared);
        for (size_t e = 0; e < total; e++) {
            uint32_t ix;
            memcpy(&ix, snap + e * 20, 4);
            if (!memcmp(P + 16 * (size_t)ix, mine + e * 16, 16)) continue;
            InterlockedIncrement64(&u->mismatches);
            if (InterlockedIncrement(&u->logged) <= LOG_FIRST) {
                char a[64], b[64], h[64];
                hex(a, sizeof a, P + 16 * (size_t)ix, 16);
                hex(b, sizeof b, mine + e * 16, 16);
                hex(h, sizeof h, snap + e * 20 + 4, 16);
                hos_log("hl math: %s MISMATCH particle %u (constraint %d of %d), fpcr %#llx: translated %s / native %s / before %s",
                        u->name, ix, (int)(e / 2), count, (unsigned long long)c->fpcr, a, b, h);
            }
            break;
        }
        return 1;
    }
    /* the phive timer around the loop, as the guest calls it (from the function's frame) */
    const uint64_t P_ = G64(ctx + 0x3e0);
    if (P_) {
        const uint64_t sp0 = c->x[31], fp0 = c->x[29], lr0 = c->x[30];
        c->x[31] = sp0 - K->frame;
        c->x[29] = sp0 - K->fp;
        c->x[30] = K->ret;
        c->x[0] = P_;
        c->x[1] = K->name;
        c->x[2] = K->name_end;
        a64_icall(c, 0x800430a0ULL);
        c->x[31] = sp0;   /* (the exit is a tail call: from the caller's frame, returning to the caller) */
        c->x[29] = fp0;
        c->x[30] = lr0;
        c->x[0] = P_;
        c->x[1] = SIL_NAME_OUT;
        c->x[2] = SIL_NAME_OUT + 2;
        a64_icall(c, 0x800431c8ULL);
        c->x[31] = sp0;
        c->x[29] = fp0;
        c->x[30] = lr0;
    }
    c->fpsr |= FPSR_IXC;
    InterlockedIncrement64(&u->answered);
    return 1;
}
static int run_link(Unit *u, Ctx *c) { return run_linkset(u, c, &link_kind); }
static int run_bendlink(Unit *u, Ctx *c) { return run_linkset(u, c, &bendlink_kind); }
static int run_stretch(Unit *u, Ctx *c) { return run_linkset(u, c, &stretch_kind); }
static int link_on(void) {
    start();
    return units[LINK].native_on || units[LINK].check_on || time_on;
}
static void link_answer(Ctx *A64_NOESC c) {
    if (!timed(&units[LINK], c, run_link)) units[LINK].translated(c);
}
HL_ANSWER(0x81c86720ULL, link_answer, link_on, "one pass of a cloth's link constraints")
static int bendlink_on(void) {
    start();
    return units[BENDLINK].native_on || units[BENDLINK].check_on || time_on;
}
static void bendlink_answer(Ctx *A64_NOESC c) {
    if (!timed(&units[BENDLINK], c, run_bendlink)) units[BENDLINK].translated(c);
}
HL_ANSWER(0x81c7d2e0ULL, bendlink_answer, bendlink_on, "one pass of a cloth's bend link constraints")
static int stretch_on(void) {
    start();
    return units[STRETCH].native_on || units[STRETCH].check_on || time_on;
}
static void stretch_answer(Ctx *A64_NOESC c) {
    if (!timed(&units[STRETCH], c, run_stretch)) units[STRETCH].translated(c);
}
HL_ANSWER(0x81c88940ULL, stretch_answer, stretch_on, "one pass of a cloth's stretch link constraints")

/* ---- clothbox: 0x81b38800, a cloth's three particle boxes (physics-loops.md 14.3) ----
   Called directly. x0 the cloth object: +0x18 the simulation data (+0x40 the particles' data, +0xe8 a word a particle,
   +0x194 a default radius record), +0x20 the particles, +0x28 their count, +0x30 their previous positions, +0x2d8 a radius
   record (none: the default), the radius at the record's +0x14; the boxes stored at +0x60 .. +0xc0. The global object's
   +0x250 is the starting bound. Around its loop the function times itself with the phive timer of the thread's Havok
   context, as link: the native answer calls the timer's entry, computes the boxes (never giving up: the exact operations
   take what the Guard does not; quiet NaN lanes are carried as Arm carries them), stores them, calls the timer's exit;
   declined before anything as link. The check computes the boxes natively, runs the translation for real and compares
   the 96 bytes it stores. */
#define CLOTHBOX_NAME_IN 0x83d65167ULL
static const int clothbox_at[6] = {0x60, 0x70, 0x80, 0x90, 0xb0, 0xc0};
static int run_clothbox(Unit *u, Ctx *c) {
    if (bypass) return 0;
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    InterlockedIncrement64(&u->calls);
    InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
    InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
        report(0);
    }
    if (c->fpcr & ~FPCR_FZ) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    const uint64_t ctx = G64(c->tpidr_el0 + 0x20);
    if (!ctx || *(const uint8_t *)GP(G64(SIL_PROFILER_FLAG))) {
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    const uint64_t obj = c->x[0], sim = G64(obj + 0x18);
    const uint64_t rec = G64(obj + 0x2d8) ? G64(obj + 0x2d8) : sim + 0x194;
    float r;
    memcpy(&r, GP(rec + 0x14), 4);
    const int32_t count = (int32_t)G32(obj + 0x28);
    const hl_math_exact ex = {.ctx = c, .f32 = sil_f32, .add64 = sil_add64, .fz = (c->fpcr & FPCR_FZ) != 0};
    uint8_t box[96];
    const uint64_t P_ = G64(ctx + 0x3e0);
    const uint64_t sp0 = c->x[31], fp0 = c->x[29], lr0 = c->x[30];
    if (u->check_on) {
        hl_math_cloth_box(count, GP(G64(obj + 0x20)), GP(G64(obj + 0x30)), GP(G64(sim + 0xe8)), GP(G64(sim + 0x40)),
                          GP(G64(BOX_BIAS_PTR) + 0x250), r, &ex, box);
        bypass = 1;
        u->translated(c);
        bypass = 0;
        InterlockedIncrement64(&u->compared);
        for (int k = 0; k < 6; k++) {
            const uint8_t *now = (const uint8_t *)GP(obj + clothbox_at[k]);
            if (!memcmp(now, box + 16 * k, 16)) continue;
            InterlockedIncrement64(&u->mismatches);
            if (InterlockedIncrement(&u->logged) <= LOG_FIRST) {
                char a[64], b[64];
                hex(a, sizeof a, now, 16);
                hex(b, sizeof b, box + 16 * k, 16);
                hos_log("hl math: clothbox MISMATCH box %d (+%#x), %d particles, fpcr %#llx: translated %s / native %s", k,
                        clothbox_at[k], count, (unsigned long long)c->fpcr, a, b);
            }
            break;
        }
        return 1;
    }
    if (P_) {   /* (the timer's entry, from the function's frame: 0x40 below the caller's stack pointer) */
        c->x[31] = sp0 - 0x40;
        c->x[29] = sp0 - 0x40;
        c->x[30] = 0x81b38930ULL;
        c->x[0] = P_;
        c->x[1] = CLOTHBOX_NAME_IN;
        c->x[2] = CLOTHBOX_NAME_IN + 0xe;
        a64_icall(c, 0x800430a0ULL);
        c->x[31] = sp0;
        c->x[29] = fp0;
        c->x[30] = lr0;
    }
    hl_math_cloth_box(count, GP(G64(obj + 0x20)), GP(G64(obj + 0x30)), GP(G64(sim + 0xe8)), GP(G64(sim + 0x40)),
                      GP(G64(BOX_BIAS_PTR) + 0x250), r, &ex, box);
    for (int k = 0; k < 6; k++) {
        memcpy(GP(obj + clothbox_at[k]), box + 16 * k, 16);
        HOS_WRITTEN(GP(obj + clothbox_at[k]), 16);
    }
    if (P_) {   /* (the exit is a tail call: from the caller's frame, returning to the caller) */
        c->x[0] = P_;
        c->x[1] = SIL_NAME_OUT;
        c->x[2] = SIL_NAME_OUT + 2;
        a64_icall(c, 0x800431c8ULL);
        c->x[31] = sp0;
        c->x[29] = fp0;
        c->x[30] = lr0;
    }
    c->fpsr |= FPSR_IXC;
    InterlockedIncrement64(&u->answered);
    return 1;
}

/* ---- range: 0x81c7bd00, one pass of a cloth's local range constraints (physics-loops.md 14.6) ----
   Called directly; a leaf (no call, no timer). x0 the constraint set (+0x6c its stiffness; +0x28 / +0x30 the 16-byte
   constraints and their count; when that count is 0, +0x38 / +0x40 the 20-byte weighted ones), x1 the particles, x3 the
   anchors' object (+0x18 the anchors, +0x24 a byte: bytes an anchor; +0x90 .. +0xcf the transform's four columns), x4 a
   pointer to the caller's factor (a float), x5 a scale object or 0 (+0x18 .. +0x20 three floats: the radius is scaled
   by the first unless all three are 1.0). The check is bend's: the touched particles compared after the translation. */
static int run_range(Unit *u, Ctx *c) {
    if (bypass) return 0;
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    InterlockedIncrement64(&u->calls);
    InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
    InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
        report(0);
    }
    if (c->fpcr & ~FPCR_FZ) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    const uint64_t obj = c->x[0], an = c->x[3], sc = c->x[5];
    const int32_t n16 = (int32_t)G32(obj + 0x30);
    const int weighted = n16 == 0;
    const int32_t count = weighted ? (int32_t)G32(obj + 0x40) : n16;
    if (count < 0) {   /* (the guest's loop would run to the end of the address space) */
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    if (count == 0) return 0;   /* (nothing written: the translation returns at once; let it) */
    const uint64_t cons = G64(obj + (weighted ? 0x38 : 0x28));
    const uint32_t size = weighted ? 20 : 16;
    float k0, k1, s3[3] = {0, 0, 0};
    memcpy(&k0, GP(obj + 0x6c), 4);
    memcpy(&k1, GP(c->x[4]), 4);
    if (sc) memcpy(s3, GP(sc + 0x18), 12);
    hl_math_range r = {.count = count, .weighted = weighted, .particles = GP(c->x[1]), .constraints = GP(cons),
                       .anchors = GP(G64(an + 0x18)), .stride = *(const uint8_t *)GP(an + 0x24), .m = GP(an + 0x90),
                       .scaled = sc && !(s3[0] == 1.0f && s3[1] == 1.0f && s3[2] == 1.0f), .s = s3[0], .k0 = k0, .k1 = k1,
                       .global = GP(G64(BOX_BIAS_PTR))};
    uint8_t *P = (uint8_t *)GP(c->x[1]);
    static _Thread_local uint8_t *snap, *mine;
    static _Thread_local size_t cap;
    if (u->check_on) {   /* (the touched particles before: index, then 16 bytes) */
        if ((size_t)count * 20 > cap) {
            free(snap), free(mine);
            snap = (uint8_t *)malloc((size_t)count * 40);
            mine = (uint8_t *)malloc((size_t)count * 32);
            cap = snap && mine ? (size_t)count * 40 : 0;
            if (!cap) return 0;
        }
        for (int32_t n = 0; n < count; n++) {
            const uint32_t ix = *(const uint16_t *)GP(cons + (uint64_t)size * n);
            memcpy(snap + (size_t)n * 20, &ix, 4);
            memcpy(snap + (size_t)n * 20 + 4, P + 16 * (size_t)ix, 16);
        }
    }
    const hl_math_exact ex = {.ctx = c, .f32 = sil_f32, .add64 = sil_add64, .fz = (c->fpcr & FPCR_FZ) != 0};
    if (!hl_math_cloth_range(&r, &ex)) {
        InterlockedIncrement64(&u->declined_inputs);
        count_why(u);
        return 0;
    }
    if (!u->check_on) {
        c->fpsr |= FPSR_IXC;
        InterlockedIncrement64(&u->answered);
        return 1;
    }
    for (int32_t e = 0; e < count; e++) {
        uint32_t ix;
        memcpy(&ix, snap + (size_t)e * 20, 4);
        memcpy(mine + (size_t)e * 16, P + 16 * (size_t)ix, 16);
    }
    for (int32_t e = count; e-- > 0;) {
        uint32_t ix;
        memcpy(&ix, snap + (size_t)e * 20, 4);
        memcpy(P + 16 * (size_t)ix, snap + (size_t)e * 20 + 4, 16);
    }
    bypass = 1;
    u->translated(c);
    bypass = 0;
    InterlockedIncrement64(&u->compared);
    for (int32_t e = 0; e < count; e++) {
        uint32_t ix;
        memcpy(&ix, snap + (size_t)e * 20, 4);
        if (!memcmp(P + 16 * (size_t)ix, mine + (size_t)e * 16, 16)) continue;
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&u->logged) <= LOG_FIRST) {
            char a[64], b[64], h[64];
            hex(a, sizeof a, P + 16 * (size_t)ix, 16);
            hex(b, sizeof b, mine + (size_t)e * 16, 16);
            hex(h, sizeof h, snap + (size_t)e * 20 + 4, 16);
            hos_log("hl math: range MISMATCH particle %u (constraint %d of %d, %s, %s), fpcr %#llx: translated %s / native %s / "
                    "before %s", ix, e, count, weighted ? "weighted" : "plain", r.scaled ? "scaled" : "unscaled",
                    (unsigned long long)c->fpcr, a, b, h);
        }
        break;
    }
    return 1;
}

/* ---- bonedeform: 0x81ce6500, "Mesh Bone Deform": a frame from each listed triangle of a cloth's particles (physics-loops.md
   14.8) ----
   Reached through a pointer (HL_ANSWER). x0 the deformer (+0x50 its 32-bit entries, +0x58 their count, +0x60 its 64-byte
   records), x1 the mesh (+0x18 the particles, +0x30 the triangles' index bytes, +0x38 a word: 0 means nothing to do), x2
   the output object (+0x18 the 64-byte frames). Around its loop the function times itself with the thread's phive timer,
   as link; when the mesh's word is 0 it returns after the timer's entry without the exit (the guest's own path, kept).
   Declined before anything: Havok's profiler on, no Havok context on the thread yet, an FPCR with a bit but FZ. The check
   computes the frames natively, puts the outputs back, runs the translation for real and compares each frame's 64 bytes. */
#define BONE_NAME_IN 0x83cb4065ULL
static int run_bone(Unit *u, Ctx *c) {
    if (bypass) return 0;
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    InterlockedIncrement64(&u->calls);
    InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
    InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
        report(0);
    }
    if (c->fpcr & ~FPCR_FZ) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    const uint64_t ctx = G64(c->tpidr_el0 + 0x20);
    if (!ctx || *(const uint8_t *)GP(G64(SIL_PROFILER_FLAG))) {
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    const uint64_t obj = c->x[0], mesh = c->x[1], outo = c->x[2];
    const int on = G32(mesh + 0x38) != 0;
    const int32_t count = on ? (int32_t)G32(obj + 0x58) : 0;
    const uint64_t entries = G64(obj + 0x50), out = G64(outo + 0x18);
    const hl_math_exact ex = {.ctx = c, .f32 = sil_f32, .add64 = sil_add64, .fz = (c->fpcr & FPCR_FZ) != 0};
    const hl_math_bone bone = {.count = count, .entries = GP(entries), .records = GP(G64(obj + 0x60)),
                               .particles = GP(G64(mesh + 0x18)), .tri = GP(G64(mesh + 0x30)), .out = GP(out),
                               .global = GP(G64(BOX_BIAS_PTR))};
    if (u->check_on) {
        static _Thread_local uint8_t *snap, *mine;
        static _Thread_local size_t cap;
        const size_t n = count > 0 ? (size_t)count : 0;
        if (n * 64 > cap) {
            free(snap), free(mine);
            snap = (uint8_t *)malloc(n * 128);
            mine = (uint8_t *)malloc(n * 128);
            cap = snap && mine ? n * 128 : 0;
            if (!cap) return 0;
        }
        for (size_t e = 0; e < n; e++) memcpy(snap + e * 64, GP(out + (G32(entries + 4 * e) & 0xffffu)), 64);
        if (n) hl_math_bone_deform(&bone, &ex);
        for (size_t e = 0; e < n; e++) memcpy(mine + e * 64, GP(out + (G32(entries + 4 * e) & 0xffffu)), 64);
        for (size_t e = n; e-- > 0;) memcpy(GP(out + (G32(entries + 4 * e) & 0xffffu)), snap + e * 64, 64);
        bypass = 1;
        u->translated(c);
        bypass = 0;
        InterlockedIncrement64(&u->compared);
        for (size_t e = 0; e < n; e++) {
            const uint8_t *now = (const uint8_t *)GP(out + (G32(entries + 4 * e) & 0xffffu));
            if (!memcmp(now, mine + e * 64, 64)) continue;
            InterlockedIncrement64(&u->mismatches);
            if (InterlockedIncrement(&u->logged) <= LOG_FIRST) {
                for (int k = 0; k < 4; k++) {
                    char a[64], b[64];
                    hex(a, sizeof a, now + 16 * k, 16);
                    hex(b, sizeof b, mine + e * 64 + 16 * k, 16);
                    hos_log("hl math: bonedeform MISMATCH entry %d of %d, column %d, fpcr %#llx: translated %s / native %s", (int)e,
                            count, k, (unsigned long long)c->fpcr, a, b);
                }
            }
            break;
        }
        return 1;
    }
    const uint64_t P_ = G64(ctx + 0x3e0);
    const uint64_t sp0 = c->x[31], fp0 = c->x[29], lr0 = c->x[30];
    if (P_) {   /* (the timer's entry, from the function's frame: 0x50 below the caller's stack pointer) */
        c->x[31] = sp0 - 0x50;
        c->x[29] = sp0 - 0x40;
        c->x[30] = 0x81ce6624ULL;
        c->x[0] = P_;
        c->x[1] = BONE_NAME_IN;
        c->x[2] = BONE_NAME_IN + 0x12;
        a64_icall(c, 0x800430a0ULL);
        c->x[31] = sp0;
        c->x[29] = fp0;
        c->x[30] = lr0;
    }
    if (count > 0) hl_math_bone_deform(&bone, &ex);
    if (on) {
        const uint64_t P2 = G64(G64(c->tpidr_el0 + 0x20) + 0x3e0);
        if (P2) {   /* (the exit is a tail call: from the caller's frame, returning to the caller) */
            c->x[0] = P2;
            c->x[1] = SIL_NAME_OUT;
            c->x[2] = SIL_NAME_OUT + 2;
            a64_icall(c, 0x800431c8ULL);
            c->x[31] = sp0;
            c->x[29] = fp0;
            c->x[30] = lr0;
        }
    }
    c->fpsr |= FPSR_IXC;
    InterlockedIncrement64(&u->answered);
    return 1;
}
static int bone_on(void) {
    start();
    const int on = units[BONEDEFORM].native_on || units[BONEDEFORM].check_on || time_on;
    if (log_on) hos_log("hl math: bonedeform asked by the runtime's lookup: %s", on ? "answered" : "left to the translation");
    return on;
}
static void bone_answer(Ctx *A64_NOESC c) {
    if (!timed(&units[BONEDEFORM], c, run_bone)) units[BONEDEFORM].translated(c);
}
HL_ANSWER(0x81ce6500ULL, bone_answer, bone_on, "a cloth's mesh bone deform: frames from triangles of particles")

/* ---- collide: 0x81b5a3c0, Havok Cloth's collide and solve, mode 0 (physics-loops.md 14.4, 16.4) ----
   Mode 0 with every flag clear (75 to 86 % of the calls) runs no per-shape loop: the candidate box of the collidable
   set (0x81b507e0), the set's key and its byte in the simulation's map (0x81b37f00, 0x816d8540), the particles inside
   the box whose word holds the set's bit (an index list on the thread's stack allocator), two float arrays filled from
   the candidates' data, one call of 0x81b8c000 with the three arrays, then the three arrays freed. The driver does the
   same from a frame laid out as the guest's (0x370 bytes below the caller's stack pointer, x29 0x60 below it), its
   callees called as the guest calls them with the guest's return addresses; the scan, the copies and the allocator's
   fast paths are native. Declined before anything: another caller, mode not 0 or a flag set, an FPCR with a bit but
   FZ, no Havok context on the thread yet, no stack allocator, a particle count outside 0 .. 65535.
   The check runs the driver up to the call of 0x81b8c000 (its arguments, the three arrays and the frame captured
   instead of the call), puts the allocator and the registers back, runs the translation for real with a capture at
   its own call of 0x81b8c000 (the gate of 0x81b8c000), and compares the two captures. */
#define COL_RETURN 0x81b57eb0ULL     /* (the single caller 0x81b57a80's return address) */
#define COL_FRAME 0x370u             /* (0x70 of saved registers, then 0x300) */
#define COL_SOLVE_RET 0x81b5cbf8ULL  /* (the return address of its call of 0x81b8c000 in mode 0) */
#define COL_HEAP_TABLE 0x84ca78c0ULL /* (a pointer to the heap's function table: +0 allocate, +8 free) */
#define COL_FREE_OBJ 0x84cf1458ULL   /* (the heap object two arrays go back to when 0x81b8c000 grew them) */
typedef struct {
    int seen;
    uint64_t x[6], v0[2], sp, fp, lr, fpsr;
    uint8_t frame[0x300], rec[3][16];
    uint8_t *arr;
    size_t cap, len;
} ColCap;
static _Thread_local ColCap *col_want;   /* (the check: capture the translation's call of 0x81b8c000) */
static _Thread_local int col_bypass;     /* (the translation of 0x81b5a3c0 runs under its own gate) */
static _Thread_local int64_t col_nested; /* (HL_MATH_TIME: ticks spent in 0x81b8c000) */
static void col_capture(ColCap *k, const Ctx *c, int records) {
    k->seen = 1;
    memcpy(k->x, c->x, sizeof k->x);
    memcpy(k->v0, c->vreg[0], 16);
    k->sp = c->x[31], k->fp = c->x[29], k->lr = c->x[30], k->fpsr = c->fpsr;
    memcpy(k->frame, GP(k->sp), sizeof k->frame);
    k->len = 0;
    for (int r = 0; r < 3 && records; r++) {
        const uint64_t at = c->x[1 + r];
        memcpy(k->rec[r], GP(at), 16);
        const int32_t n = (int32_t)G32(at + 8);
        const size_t bytes = n > 0 && n <= 65536 ? (size_t)n * (r ? 4 : 2) : 0;
        if (k->len + bytes > k->cap) {
            k->cap = (k->len + bytes) * 2 + 1024;
            k->arr = (uint8_t *)realloc(k->arr, k->cap);
        }
        if (bytes) memcpy(k->arr + k->len, GP(G64(at)), bytes);
        k->len += bytes;
    }
}
static uint64_t al64(uint64_t n) { return (n + 0x3f) & ~0x3fULL; }
/* an array as the guest takes it: from the stack allocator X (its fast path inline, 0x80ab8e00 when it is full; the
   aligned size kept at aslot) or, X == 0, from the heap's table (the raw size already at hslot). dry (the check):
   nothing but the fast path, else 0 is returned and *fail set */
static uint64_t col_alloc(Sil *s, uint64_t X, uint64_t raw, uint64_t aslot, uint64_t aret, uint64_t hslot, uint64_t hret,
                          int dry, int *fail) {
    Ctx *c = s->c;
    if (X) {
        const uint64_t n = al64(raw);
        put64(aslot, n);
        if (n <= G64(X + 0x28)) {
            const uint64_t top = G64(X + 0x38);
            if (G64(X + 0x40) >= top + n) {
                put64(X + 0x38, top + n);
                HOS_WRITTEN(GP(X + 0x38), 8);
                return top;
            }
        }
        if (dry) { *fail = 1; return 0; }
        c->x[0] = X;
        c->x[1] = aslot;
        return sil_call(s, 0x80ab8e00ULL, aret);
    }
    if (dry) { *fail = 1; return 0; }
    c->x[0] = 1;
    c->x[1] = hslot;
    c->x[2] = 0x40;
    return sil_call(s, G64(G64(COL_HEAP_TABLE)), hret);
}
/* its free, as the guest makes it: the allocator's top given back (0x816ae060 when the block is the allocator's
   current one), 0x816ae208 when it is not the top, the heap's table when X == 0 */
static void col_free(Sil *s, uint64_t X, uint64_t p, uint64_t raw, uint64_t ret_free, uint64_t ret_pop, uint64_t ret_heap) {
    Ctx *c = s->c;
    if (X) {
        const uint64_t n = al64(raw);
        if (n <= G64(X + 0x28) && G64(X + 0x38) == n + p) {
            const uint64_t m = G64(X + 0x48);
            put64(X + 0x38, p);
            HOS_WRITTEN(GP(X + 0x38), 8);
            if (m == p) {
                c->x[0] = X;
                c->x[2] = n;
                sil_call(s, 0x816ae060ULL, ret_pop);
            }
            return;
        }
        c->x[0] = X;
        c->x[1] = p;
        c->x[2] = n;
        sil_call(s, 0x816ae208ULL, ret_free);
        return;
    }
    c->x[0] = 1;
    c->x[1] = p;
    c->x[2] = raw;
    sil_call(s, G64(G64(COL_HEAP_TABLE) + 8), ret_heap);
}
/* an array 0x81b8c000 grew (its capacity word's bit 31 cleared) goes back to a heap object's virtual free */
static void col_vfree(Sil *s, uint64_t obj, uint64_t p, uint32_t capw, int shift, uint64_t ret) {
    if (!p || (capw & 0x80000000u)) return;
    s->c->x[1] = p;
    s->c->x[2] = (uint64_t)capw << shift;
    sil_vcall(s, obj, 0x20, ret);
}
static uint64_t col_allocator(uint64_t ctx) {
    const uint64_t X = G64(G64(ctx + 0x3d0) + 0x10);
    return G64(X + 8) ? 0 : X;
}
/* Arm's FCMGE of four lanes under the thread's FZ, with the flags the translation raises (IDC for a flushed subnormal,
   IOC for a NaN); the mask of lanes where a >= b */
static int col_ge(__m128i a, __m128i b, int fz, uint64_t *fpsr) {
    const __m128i abs = _mm_set1_epi32(0x7fffffff), expo = _mm_set1_epi32(0x7f800000), z = _mm_setzero_si128();
    const __m128i aa = _mm_and_si128(a, abs), ab = _mm_and_si128(b, abs);
    const __m128i nan = _mm_or_si128(_mm_cmpgt_epi32(aa, expo), _mm_cmpgt_epi32(ab, expo));
    if (_mm_movemask_epi8(nan)) *fpsr |= 1;
    if (fz) {
        const __m128i sa = _mm_and_si128(_mm_cmpeq_epi32(_mm_and_si128(a, expo), z), _mm_cmpgt_epi32(aa, z));
        const __m128i sb = _mm_and_si128(_mm_cmpeq_epi32(_mm_and_si128(b, expo), z), _mm_cmpgt_epi32(ab, z));
        if (_mm_movemask_epi8(_mm_or_si128(sa, sb))) {
            *fpsr |= 128;
            a = _mm_andnot_si128(_mm_and_si128(sa, abs), a);   /* (the sign kept: a signed zero) */
            b = _mm_andnot_si128(_mm_and_si128(sb, abs), b);
        }
    }
    return _mm_movemask_ps(_mm_cmpge_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b)));
}
/* ---- cprolog: the two callees of collide's prologue, answered natively inside the drivers of modes 0 and 1 (physics-loops.md 38) ----
   0x81b507e0 makes the candidate box (mode 0 reads it from the frame; mode 1 never does): the capsule's two end points,
   per lane their minimum and maximum started from a constant vector of the image, then the radius and the margin out and in.
   0x81b37f00 is the set's key: two arrays of keys, indexed by the set's number. With the unit on the driver answers them
   itself (declined: the translation is called as before); in check mode it runs both and compares. */
#define CBOX_START 0x83eb0c20ULL   /* (16 bytes: the constant vector the minimum and maximum start from) */
static volatile LONG64 cp_n[8];   /* [box answered, box declined, box compared, box mismatches, key answered, key compared, key mismatches, box fpsr differs] */
static void col_box(Sil *s, uint64_t sp, uint64_t T, uint64_t set) {
    Ctx *c = s->c;
    Unit *u = &units[CPROLOG];
    float lo[4], hi[4];
    int ok = 0;
    if ((u->native_on || u->check_on) && !(c->fpcr & ~FPCR_FZ)) {
        float radius, margin;
        memcpy(&radius, GP(T + 0x50), 4);
        memcpy(&margin, GP(sp + 0xd0), 4);
        ok = hl_math_capsule_box(GP(set + 0x20), GP(T + 0x20), GP(CBOX_START), radius, margin, (c->fpcr & FPCR_FZ) != 0, lo, hi);
        if (!ok) InterlockedIncrement64(&cp_n[1]);
    }
    if (ok && u->native_on && !u->check_on) {
        memcpy(GP(sp + 0x90), lo, 16);
        memcpy(GP(sp + 0xa0), hi, 16);
        c->fpsr |= FPSR_IXC;
        if (log_on) InterlockedIncrement64(&cp_n[0]);
        return;
    }
    const uint64_t fpsr0 = c->fpsr;
    c->x[0] = sp + 0x90;
    c->x[1] = T;
    c->x[2] = sp + 0xd0;
    c->x[3] = set + 0x20;
    sil_call(s, 0x81b507e0ULL, 0x81b5a448ULL);
    if (ok && u->check_on) {
        InterlockedIncrement64(&cp_n[2]);
        if (memcmp(GP(sp + 0x90), lo, 16) || memcmp(GP(sp + 0xa0), hi, 16)) {
            InterlockedIncrement64(&cp_n[3]);
            if (InterlockedIncrement(&u->logged) <= LOG_FIRST) hos_log("hl math: cprolog box MISMATCH (set %#llx)", (unsigned long long)set);
        }
        if ((c->fpsr | FPSR_IXC) != (fpsr0 | FPSR_IXC)) InterlockedIncrement64(&cp_n[7]);
    }
}
static uint64_t col_key(Sil *s, uint64_t sim, int32_t idx) {
    Ctx *c = s->c;
    Unit *u = &units[CPROLOG];
    uint64_t key = 0;
    if (u->native_on || u->check_on) {
        const int32_t n1 = (int32_t)G32(sim + 480), n2 = (int32_t)G32(sim + 496);
        /* (the guest compares idx with n1, then n1 + n2 with idx, as signed 32-bit values; a miss gives 0) */
        if (idx < n1)
            key = G64(G64(sim + 472) + ((uint64_t)(int64_t)idx << 3));
        else if ((int32_t)((uint32_t)n1 + (uint32_t)n2) > idx)
            key = G64(G64(sim + 488) + ((uint64_t)(int64_t)(int32_t)((uint32_t)idx - (uint32_t)n1) << 3));
        if (u->native_on && !u->check_on) {
            if (log_on) InterlockedIncrement64(&cp_n[4]);
            return key;
        }
    }
    c->x[0] = sim;
    c->x[1] = (uint32_t)idx;
    const uint64_t r = sil_call(s, 0x81b37f00ULL, 0x81b5a454ULL);
    if (u->check_on) {
        InterlockedIncrement64(&cp_n[5]);
        if (r != key) InterlockedIncrement64(&cp_n[6]);
    }
    return r;
}
static void cp_report(void) {
    if (cp_n[0] || cp_n[2] || cp_n[4] || cp_n[5])
        hos_log("hl math: cprolog: box answered %lld declined %lld compared %lld mismatches %lld fpsr-differs %lld; key answered %lld compared %lld mismatches %lld",
                (long long)cp_n[0], (long long)cp_n[1], (long long)cp_n[2], (long long)cp_n[3], (long long)cp_n[7], (long long)cp_n[4],
                (long long)cp_n[5], (long long)cp_n[6]);
}
/* the whole mode 0 call. mine (the check): the driver stops where it would call 0x81b8c000 (or would free, with no
   candidate), captures, and returns; 0 when the check cannot replay the call (an allocation off the fast path) */
static int col_native(Ctx *c, ColCap *mine) {
    const uint64_t sp0 = c->x[31], fp0 = c->x[29], lr0 = c->x[30];
    Sil s = {.c = c, .sp = sp0 - COL_FRAME, .fp = sp0 - 0x60};
    const uint64_t sp = s.sp, fp = s.fp, sim = c->x[2];
    const int32_t idx = (int32_t)c->x[0];
    const uint64_t factor[2] = {c->vreg[0][0] & 0xffffffffull, 0};
    const uint64_t data = G64(sim + 0x18), sets = G64(sim + 0x200);
    const int32_t count = (int32_t)G32(data + 0x48);
    const uint64_t set = sets + (uint64_t)((int64_t)idx * 176);
    int fail = 0;
    uint32_t n = 0;
    uint64_t list = 0, bytes = 0, fb = 0, fc = 0;
    put64(sp + 0x30, sets);
    put64(sp + 0x20, set + 0x98);
    put64(sp + 0x10, set);
    put64(sp + 0x18, set + 0x20);
    {
        const uint32_t r = G32(data + 0xe0);
        put32(sp + 0xd0, r);
        put32(sp + 0xd4, r);
    }
    /* the candidate box */
    col_box(&s, sp, G64(set + 0x98), set);
    /* the set's key, and its byte in the simulation's map */
    const uint64_t key = col_key(&s, sim, idx);
    uint32_t byte = 0;
    {
        const int32_t nk = (int32_t)G32(sim + 0x1c0);
        if (nk >= 1) {
            const uint64_t keys = G64(sim + 0x1b8);
            uint64_t i = 0;
            while (G64(keys + 8 * i) != key && ++i != (uint64_t)(uint32_t)nk) {}
            if (i != (uint64_t)(uint32_t)nk && !(i & 0x80000000u)) {
                put64(sp + 0xd0, key);
                put64(fp - 0x40, 0);
                c->x[0] = sim + 0x1a8;
                c->x[1] = sp + 0xd0;
                c->x[2] = fp - 0x40;
                byte = *(const uint8_t *)GP(sil_call(&s, 0x816d8540ULL, 0x81b5a4a4ULL));
            }
        }
    }
    put32(sp + 0x3c, byte);
    put32(sp + 0x70, 0);
    const uint32_t mask = 1u << ((idx < 30 ? idx : 30) & 31);
    const uint64_t slot = c->tpidr_el0 + 0x20;
    put64(fp - 8, slot);
    const uint64_t ctx = G64(slot);
    /* the index list */
    const uint64_t A = col_allocator(ctx);
    put64(sp + 0x28, (uint64_t)(int64_t)idx);
    put64(sp + 0x88, (uint64_t)(int64_t)count * 2);
    put64(fp - 0x40, (uint64_t)(int64_t)count * 2);
    put64(sp + 0x78, A);
    list = col_alloc(&s, A, (uint64_t)(int64_t)count * 2, sp + 0xd0, 0x81b5a558ULL, fp - 0x40, 0x81b5a58cULL, mine != NULL,
                     &fail);
    if (fail) goto undo;
    put64(sp + 0x68, list);
    put64(sp + 0x80, list);
    put32(sp + 0x74, (uint32_t)count | 0x80000000u);
    /* the scan: the particles inside the box (lanes 0 to 2) whose word holds the set's bit */
    {
        const __m128i lo = _mm_loadu_si128((const __m128i *)GP(sp + 0x90)), hi = _mm_loadu_si128((const __m128i *)GP(sp + 0xa0));
        const uint8_t *P = (const uint8_t *)GP(G64(sim + 0x20));
        const uint32_t *W = (const uint32_t *)GP(G64(data + 0xe8));
        uint16_t *L = (uint16_t *)GP(list);
        const int fz = (c->fpcr & FPCR_FZ) != 0;
        uint64_t fpsr = c->fpsr;
        for (int32_t i = 0; i < count; i++) {
            const __m128i p = _mm_loadu_si128((const __m128i *)(P + 16 * (size_t)i));
            const int in = col_ge(p, lo, fz, &fpsr) & col_ge(hi, p, fz, &fpsr);
            if ((in & 7) == 7 && (W[i] & mask)) L[n++] = (uint16_t)i;
        }
        c->fpsr = fpsr;
        if (n) HOS_WRITTEN(L, 2 * (size_t)n);
    }
    put32(sp + 0x70, n);
    if (n) {
        bytes = (uint64_t)(int64_t)(int32_t)n * 4;
        put32(sp + 0xd8, 0);
        const uint64_t B = col_allocator(ctx);
        put64(sp + 0xe0, B);
        put64(sp + 0xf0, bytes);
        put64(sp + 0x40, bytes);
        fb = col_alloc(&s, B, bytes, fp - 0x40, 0x81b5ab34ULL, sp + 0x40, 0x81b5ca7cULL, mine != NULL, &fail);
        if (fail) goto undo;
        put64(sp + 0xd0, fb);
        put64(sp + 0xe8, fb);
        put32(sp + 0xdc, n | 0x80000000u);
        const uint64_t C = col_allocator(ctx);
        put64(fp - 0x30, C);
        put64(fp - 0x20, bytes);
        put64(sp + 0xc0, bytes);
        fc = col_alloc(&s, C, bytes, sp + 0x40, 0x81b5cae8ULL, sp + 0xc0, 0x81b5cb7cULL, mine != NULL, &fail);
        if (fail) goto undo;
        put64(fp - 0x40, fc);
        put64(fp - 0x28, fc);
        put32(sp + 0xd8, n);
        put32(fp - 0x38, n);
        put32(fp - 0x34, n | 0x80000000u);
        const uint8_t *D = (const uint8_t *)GP(G64(data + 0x40));
        const uint16_t *L = (const uint16_t *)GP(list);
        uint32_t *FB = (uint32_t *)GP(fb), *FC = (uint32_t *)GP(fc);
        for (uint32_t j = 0; j < n; j++) {
            const uint8_t *e = D + 16 * (size_t)L[j];
            memcpy(FB + j, e + 8, 4);
            memcpy(FC + j, e + 12, 4);
        }
        HOS_WRITTEN(FB, 4 * (size_t)n);
        HOS_WRITTEN(FC, 4 * (size_t)n);
        c->x[0] = set;
        c->x[1] = sp + 0x68;
        c->x[2] = sp + 0xd0;
        c->x[3] = fp - 0x40;
        c->x[4] = sim;
        c->x[5] = byte;
        memcpy(c->vreg[0], factor, 16);
        if (mine) {
            c->x[31] = sp, c->x[29] = fp, c->x[30] = COL_SOLVE_RET;
            col_capture(mine, c, 1);
            goto undo;
        }
        sil_call(&s, 0x81b8c000ULL, COL_SOLVE_RET);
        put32(fp - 0x38, 0);
        /* the frees, the last array first */
        col_free(&s, G64(fp - 0x30), fc, G64(fp - 0x20), 0x81b5cc38ULL, 0x81b5cdc0ULL, 0x81b5cc54ULL);
        col_vfree(&s, COL_FREE_OBJ, fc, G32(fp - 0x34), 2, 0x81b5cc84ULL);
        col_free(&s, G64(sp + 0xe0), G64(sp + 0xe8), G64(sp + 0xf0), 0x81b5ccbcULL, 0x81b5cdd8ULL, 0x81b5ccd4ULL);
        col_vfree(&s, COL_FREE_OBJ, G64(sp + 0xd0), G32(sp + 0xdc), 2, 0x81b5ccf8ULL);
    } else if (mine) {
        c->x[31] = sp, c->x[29] = fp, c->x[30] = 0;
        col_capture(mine, c, 0);
        mine->seen = 2;   /* (no candidate: no call) */
        goto undo;
    }
    col_free(&s, G64(sp + 0x78), G64(sp + 0x80), G64(sp + 0x88), 0x81b5cd30ULL, 0x81b5cda8ULL, 0x81b5cd48ULL);
    col_vfree(&s, G64(SIL_ALLOCATOR), G64(sp + 0x68), G32(sp + 0x74), 1, 0x81b5cd70ULL);
    c->x[31] = sp0;
    c->x[29] = fp0;
    c->x[30] = lr0;
    c->vreg[8][1] = 0;   /* (the guest's epilogue reloads d8: the register's upper half zeroed) */
    return 1;
undo:
    c->x[31] = sp0;
    c->x[29] = fp0;
    c->x[30] = lr0;
    return !fail;
}
static int col_declines(Unit *u, Ctx *c) {
    if (c->x[30] != COL_RETURN || (uint32_t)c->x[5] != 0 || ((c->x[1] | c->x[3] | c->x[4]) & 1)) return 1;
    if (c->fpcr & ~FPCR_FZ) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 1;
    }
    const uint64_t ctx = G64(c->tpidr_el0 + 0x20);
    const int32_t count = (int32_t)G32(G64(c->x[2] + 0x18) + 0x48);
    if (!ctx || !G64(G64(ctx + 0x3d0) + 0x10) || count < 0 || count > 65535) {
        InterlockedIncrement64(&u->declined_inputs);
        return 1;
    }
    return 0;
}
static void col_mismatch(Unit *u, Ctx *c, const char *what) {
    InterlockedIncrement64(&u->mismatches);
    if (InterlockedIncrement(&u->logged) <= LOG_FIRST)
        hos_log("hl math: collide MISMATCH (%s): set %d, sim %#llx, fpcr %#llx", what, (int)(int32_t)c->x[0],
                (unsigned long long)c->x[2], (unsigned long long)c->fpcr);
}
static volatile LONG64 col_uncompared;
static void col_check(Unit *u, Ctx *c) {
    static _Thread_local ColCap mine, theirs;
    static _Thread_local SilRegs r0;
    regs_save(&r0, c);
    const uint64_t X = G64(G64(G64(c->tpidr_el0 + 0x20) + 0x3d0) + 0x10), top = G64(X + 0x38);
    mine.seen = theirs.seen = 0;
    const int ok = col_native(c, &mine);
    put64(X + 0x38, top);
    regs_load(c, &r0);
    col_want = &theirs;
    col_bypass = 1;
    u->translated(c);
    col_bypass = 0;
    col_want = NULL;
    if (!ok) {
        InterlockedIncrement64(&col_uncompared);
        return;
    }
    InterlockedIncrement64(&u->compared);
    if (mine.seen == 2) {   /* (no candidate: the translation must not have called 0x81b8c000 either) */
        if (theirs.seen) { col_mismatch(u, c, "called with no candidate"); return; }
        if (mine.fpsr != c->fpsr) InterlockedIncrement64(&u->fpsr_differs);
        if (memcmp(mine.frame, GP(mine.sp), 0x100)) col_mismatch(u, c, "frame, no candidate");
        return;
    }
    if (!theirs.seen) { col_mismatch(u, c, "no call in the translation"); return; }
    if (memcmp(mine.x, theirs.x, sizeof mine.x) || memcmp(mine.v0, theirs.v0, 16) || mine.sp != theirs.sp ||
        mine.fp != theirs.fp || mine.lr != theirs.lr) { col_mismatch(u, c, "arguments"); return; }
    if (mine.fpsr != theirs.fpsr) InterlockedIncrement64(&u->fpsr_differs);
    if (memcmp(mine.rec, theirs.rec, sizeof mine.rec)) { col_mismatch(u, c, "records"); return; }
    if (mine.len != theirs.len || memcmp(mine.arr, theirs.arr, mine.len)) { col_mismatch(u, c, "arrays"); return; }
    for (int k = 0; k < (int)sizeof mine.frame; k += 8)
        if (memcmp(mine.frame + k, theirs.frame + k, 8)) {
            char what[48];
            snprintf(what, sizeof what, "frame +%#x", k);
            col_mismatch(u, c, what);
            break;
        }
}
/* HL_MATH_TIME: per mode, native or translated, the call's ticks whole and without its calls of 0x81b8c000 */
static volatile LONG64 b8_t[4][3];   /* [kind byte 0, 1, 2, other][calls, ticks, candidates] (HL_MATH_TIME) */
static volatile LONG64 b8n_t[3];     /* (the capsule unit answered natively: calls, ticks, candidates) */
static volatile LONG64 b8_h[2][10][3];   /* HL_MATH_TIME: by candidate count (0, 1-3, 4-7, 8-11, 12-15, 16-31, 32-47, 48-63, 64-127, 128+), [translated, native][calls, ticks, candidates] */
static int b8_bucket(int64_t n) { return n <= 0 ? 0 : n < 4 ? 1 : n < 8 ? 2 : n < 12 ? 3 : n < 16 ? 4 : n < 32 ? 5 : n < 48 ? 6 : n < 64 ? 7 : n < 128 ? 8 : 9; }
static void cl_report(void);
static volatile LONG64 col_t[2][2][3];   /* [mode 0, other][native, translated][calls, ticks, ticks without 0x81b8c000] */
static volatile LONG64 cap_seg[8], cap_seg_n;
/* (CLOTH-L1, HL_MATH_TIME: collide1's driver parts, [no candidate, candidates][part] summed ticks, calls, candidates) */
static volatile LONG64 col1_seg[2][8], col1_seg_n[2], col1_seg_c[2];
static void col_time_report(void) {
    for (int m = 0; m < 2; m++)
        for (int k = 0; k < 2; k++)
            if (col_t[m][k][0])
                hos_log("hl math time: collide mode %s %s: %lld calls, %.0f ticks a call, %.0f without 0x81b8c000",
                        m ? "1+" : "0", k ? "translated" : "native", (long long)col_t[m][k][0],
                        (double)col_t[m][k][1] / col_t[m][k][0], (double)col_t[m][k][2] / col_t[m][k][0]);
    for (int k = 0; k < 2; k++)
        for (int h = 0; h < 10; h++)
            if (b8_h[k][h][0])
                hos_log("hl math time: 0x81b8c000 %s by candidates, bucket %d (0, 1-3, 4-7, 8-11, 12-15, 16-31, 32-47, 48-63, 64-127, 128+): %lld calls, %.0f ticks a call, %.1f candidates a call, %.1f M ticks",
                        k ? "native" : "translated", h, (long long)b8_h[k][h][0], (double)b8_h[k][h][1] / b8_h[k][h][0],
                        (double)b8_h[k][h][2] / b8_h[k][h][0], b8_h[k][h][1] / 1e6);
    for (int q = 0; q < 2; q++)
        if (col1_seg_n[q])
            hos_log("hl math time: collide1 driver (%s), ticks a call by part: scan %.0f, ends %.0f, set-up %.0f, box 0x81b507e0 %.0f, key 0x81b37f00 %.0f, map lookup and argument block %.0f, loops %.0f, allocs and frees %.0f (%lld calls, %.1f candidates a call)",
                    q ? "candidates" : "none", (double)col1_seg[q][0] / col1_seg_n[q], (double)col1_seg[q][1] / col1_seg_n[q],
                    (double)col1_seg[q][2] / col1_seg_n[q], (double)col1_seg[q][3] / col1_seg_n[q], (double)col1_seg[q][4] / col1_seg_n[q],
                    (double)col1_seg[q][5] / col1_seg_n[q], (double)col1_seg[q][6] / col1_seg_n[q], (double)col1_seg[q][7] / col1_seg_n[q],
                    (long long)col1_seg_n[q], (double)col1_seg_c[q] / col1_seg_n[q]);
    if (cap_seg_n)
        hos_log("hl math time: capsule driver, ticks a call by part: counters %.0f, inputs %.0f, ends and frame %.0f, argument block %.0f, kernel %.0f, epilogue %.0f (%lld calls)",
                (double)cap_seg[0] / cap_seg_n, (double)cap_seg[1] / cap_seg_n, (double)cap_seg[2] / cap_seg_n,
                (double)cap_seg[3] / cap_seg_n, (double)cap_seg[4] / cap_seg_n, (double)cap_seg[5] / cap_seg_n, (long long)cap_seg_n);
    if (b8n_t[0])
        hos_log("hl math time: 0x81b8c000 capsule (native): %lld calls, %.0f ticks a call, %.1f candidates a call", (long long)b8n_t[0],
                (double)b8n_t[1] / b8n_t[0], (double)b8n_t[2] / b8n_t[0]);
    for (int v = 0; v < 4; v++)
        if (b8_t[v][0])
            hos_log("hl math time: 0x81b8c000 kind %d: %lld calls, %.0f ticks a call, %.1f candidates a call", v,
                    (long long)b8_t[v][0], (double)b8_t[v][1] / b8_t[v][0], (double)b8_t[v][2] / b8_t[v][0]);
    cl_report();
}
/* ---- collide1: 0x81b5a3c0, Havok Cloth's collide and solve, mode 1 (physics-loops.md 36) ----
   Mode 1 with every flag clear and the map's byte 0 (every mode 1 call the probes ever saw): the same set-up as mode 0
   (the candidate box call, the set's key and its map byte), then every particle whose word holds the set's bit is a
   candidate (no box test), two float arrays of 4 bytes a candidate are filled from the candidates' data (read by nothing:
   the loops below take the same floats from the data), the capsule's end points are made by 0x81b50724, and two loops push
   the candidates out of the capsule (hl/math/Collide1.h; the second runs only when the data's count at +0x298 is not zero).
   The arrays and the list are then freed. The driver finds the candidates and runs the loops FIRST on the particles in
   place (their old values kept: a value outside the rules puts them back and the translation runs, nothing else written),
   then does the guest's allocations, copies and frees from the guest's frame in the guest's order. */
static volatile LONG64 col1_why[6];     /* (calls by the reason the clean-operation form was not taken: [0] taken, [1..5] as hl/math/Collide1.h) */
static volatile LONG64 col1_n[5];       /* (calls with candidates, candidates, pushes, calls with a push, calls the clean-operation form answered) */
static volatile LONG64 col1_decl[6];   /* [byte, inputs, value, degenerate, ends, check-uncompared] */
static _Thread_local struct {
    uint8_t *before, *after;
    size_t cap, len;
    uint64_t fpsr, top;
    uint64_t X;
    int used;
} col1_chk;
/* returns 1: answered (the registers as the guest leaves them), 0: declined, nothing visible written (the translation
   runs); in check mode (chk) the particles, the FPSR and the allocator's top are captured and the particles put back */
static int col1_native(Ctx *c, int chk) {
    uint64_t seg[8] = {0}, tprev = time_on ? __builtin_ia32_rdtsc() : 0;
#define C1_TS(k) do { if (time_on) { const uint64_t t_ = __builtin_ia32_rdtsc(); seg[k] += t_ - tprev; tprev = t_; } } while (0)
    static _Thread_local SilRegs saved;
    const uint64_t sp0 = c->x[31], fp0 = c->x[29], lr0 = c->x[30];
    Sil s = {.c = c, .sp = sp0 - COL_FRAME, .fp = sp0 - 0x60};
    const uint64_t sp = s.sp, fp = s.fp, sim = c->x[2];
    const int32_t idx = (int32_t)c->x[0];
    const uint64_t data = G64(sim + 0x18), sets = G64(sim + 0x200);
    const int32_t count = (int32_t)G32(data + 0x48);
    const uint64_t set = sets + (uint64_t)((int64_t)idx * 176);
    const uint64_t T = G64(set + 0x98);
    const int fz = (c->fpcr & FPCR_FZ) != 0;
    const uint32_t mask = 1u << ((idx < 30 ? idx : 30) & 31);
    static _Thread_local uint16_t *cand;
    static _Thread_local size_t cand_cap;
    if ((size_t)count > cand_cap) {
        free(cand);
        cand_cap = (size_t)count * 2 + 64;
        cand = (uint16_t *)malloc(cand_cap * 2);
        if (!cand) {
            cand_cap = 0;
            return 0;
        }
    }
    uint32_t n = 0;
    {
        const uint32_t *W = (const uint32_t *)GP(G64(data + 0xe8));
        for (int32_t i = 0; i < count; i++)
            if (W[i] & mask) cand[n++] = (uint16_t)i;
    }
    C1_TS(0);
    /* what the loops need first, from the entry state (nothing is written here) */
    float ea[4], eb[4], inv_l2 = 0;
    if (n && (!T || !hl_math_capsule_ends(GP(set + 0x20), GP(T + 0x20), fz, ea, eb) || !hl_math_capsule_frame(ea, eb, fz, &inv_l2))) {
        InterlockedIncrement64(&col1_decl[4]);
        return 0;
    }
    C1_TS(1);
    const uint64_t ctx = G64(c->tpidr_el0 + 0x20);
    regs_save(&saved, c);
    /* the map byte: the guest's key lookup (its callees run from the guest's frame) */
    put64(sp + 0x30, sets);
    put64(sp + 0x20, set + 0x98);
    put64(sp + 0x10, set);
    put64(sp + 0x18, set + 0x20);
    {
        const uint32_t r = G32(data + 0xe0);
        put32(sp + 0xd0, r);
        put32(sp + 0xd4, r);
    }
    C1_TS(2);
    col_box(&s, sp, T, set);
    C1_TS(3);
    const uint64_t key = col_key(&s, sim, idx);
    C1_TS(4);
    uint32_t byte = 0;
    {
        const int32_t nk = (int32_t)G32(sim + 0x1c0);
        if (nk >= 1) {
            const uint64_t keys = G64(sim + 0x1b8);
            uint64_t i = 0;
            while (G64(keys + 8 * i) != key && ++i != (uint64_t)(uint32_t)nk) {}
            if (i != (uint64_t)(uint32_t)nk && !(i & 0x80000000u)) {
                put64(sp + 0xd0, key);
                put64(fp - 0x40, 0);
                c->x[0] = sim + 0x1a8;
                c->x[1] = sp + 0xd0;
                c->x[2] = fp - 0x40;
                byte = *(const uint8_t *)GP(sil_call(&s, 0x816d8540ULL, 0x81b5a4a4ULL));
            }
        }
    }
    C1_TS(5);
    if (byte != 0) {   /* (the other collidable kinds' families: never seen) */
        InterlockedIncrement64(&col1_decl[0]);
        regs_load(c, &saved);
        return 0;
    }
    uint64_t fpsr_after = c->fpsr;
    const uint64_t P = G64(sim + 0x20);
    if (n) {
        const uint64_t Dd = G64(sim + 0x18);
        hl_math_collide1 k = {.count = (int32_t)n,
                              .list = cand,
                              .particles = GP(P),
                              .data = GP(G64(Dd + 0x40)),
                              .margin_scale = 0,
                              .radius = 0,
                              .inv_l2 = inv_l2,
                              .t310 = GP(G64(Dd + 0x310)),
                              .t2b0 = GP(G64(Dd + 0x2b0)),
                              .t2a0 = GP(G64(Dd + 0x2a0)),
                              .t270 = GP(G64(Dd + 0x270)),
                              .t260 = GP(G64(Dd + 0x260)),
                              .t300 = GP(G64(Dd + 0x300)),
                              .t290 = GP(G64(Dd + 0x290)),
                              .t280 = GP(G64(Dd + 0x280)),
                              .t250 = GP(G64(Dd + 0x250)),
                              .t240 = GP(G64(Dd + 0x240)),
                              .segments = G32(Dd + 0x298) != 0,
                              .fz = fz,
                              .plain = col1_plain};
        memcpy(&k.margin_scale, GP(sim + 0x270), 4);
        memcpy(&k.radius, GP(T + 0x50), 4);
        memcpy(k.a, ea, 16);
        memcpy(k.b, eb, 16);
        if (chk) {
            const size_t bytes = (size_t)count * 16;
            if (bytes > col1_chk.cap) {
                free(col1_chk.before), free(col1_chk.after);
                col1_chk.before = (uint8_t *)malloc(bytes * 2);
                col1_chk.after = (uint8_t *)malloc(bytes * 2);
                col1_chk.cap = col1_chk.before && col1_chk.after ? bytes * 2 : 0;
                if (!col1_chk.cap) return 0;
            }
            col1_chk.len = bytes;
            memcpy(col1_chk.before, GP(P), bytes);
        }
        C1_TS(5);
        const int why = hl_math_collide1_apply(&k);
        C1_TS(6);
        if (why) {
            InterlockedIncrement64(&col1_decl[why == 2 ? 3 : 2]);
            regs_load(c, &saved);
            return 0;
        }
        fpsr_after |= k.flags;
        if (log_on) {
            InterlockedIncrement64(&col1_n[0]);
            InterlockedAdd64(&col1_n[1], n);
            InterlockedAdd64(&col1_n[2], k.pushed);
            if (k.pushed) InterlockedIncrement64(&col1_n[3]);
            if (k.fast) InterlockedIncrement64(&col1_n[4]);
            InterlockedIncrement64(&col1_why[k.fast_why < 6 ? k.fast_why : 5]);
            if (k.fast_why == 2 || k.fast_why == 3) {
                static volatile LONG odd_logged;
                if (InterlockedIncrement(&odd_logged) <= 12) hos_log("hl math: collide1: clean form not taken, reason %u, fourth lane word %08x", k.fast_why, k.fast_word);
            }
        }
        if (chk) {
            memcpy(col1_chk.after, GP(P), col1_chk.len);
            memcpy(GP(P), col1_chk.before, col1_chk.len);
            col1_chk.fpsr = fpsr_after;
        }
    } else if (chk) {
        col1_chk.len = 0;
        col1_chk.fpsr = fpsr_after;
    }
    /* the guest's allocations, copies and frees (the guest's frame, the guest's order) */
    int fail = 0;
    put32(sp + 0x3c, byte);
    put32(sp + 0x70, 0);
    const uint64_t slot = c->tpidr_el0 + 0x20;
    put64(fp - 8, slot);
    const uint64_t A = col_allocator(ctx);
    put64(sp + 0x28, (uint64_t)(int64_t)idx);
    put64(sp + 0x88, (uint64_t)(int64_t)count * 2);
    put64(fp - 0x40, (uint64_t)(int64_t)count * 2);
    put64(sp + 0x78, A);
    const uint64_t list = col_alloc(&s, A, (uint64_t)(int64_t)count * 2, sp + 0xd0, 0x81b5a558ULL, fp - 0x40, 0x81b5a58cULL, chk, &fail);
    if (fail) goto undo;
    put64(sp + 0x68, list);
    put64(sp + 0x80, list);
    put32(sp + 0x74, (uint32_t)count | 0x80000000u);
    if (n) {
        memcpy(GP(list), cand, 2 * (size_t)n);
        HOS_WRITTEN(GP(list), 2 * (size_t)n);
    }
    put32(sp + 0x70, n);
    if (n) {
        const uint64_t bytes = (uint64_t)n * 4;
        put64(fp - 0x40, bytes);
        const uint64_t X1 = col_allocator(ctx);
        const uint64_t fb = col_alloc(&s, X1, bytes, sp + 0xd0, 0x81b5aacc, fp - 0x40, 0x81b5ac1cULL, chk, &fail);
        if (fail) goto undo;
        put64(fp - 0x40, bytes);
        const uint64_t X2 = col_allocator(ctx);
        const uint64_t fc = col_alloc(&s, X2, bytes, sp + 0xd0, 0x81b5ac74ULL, fp - 0x40, 0x81b5acd4ULL, chk, &fail);
        if (fail) goto undo;
        {
            const uint8_t *Dt = (const uint8_t *)GP(G64(data + 0x40));
            uint32_t *FB = (uint32_t *)GP(fb), *FC = (uint32_t *)GP(fc);
            for (uint32_t j = 0; j < n; j++) {
                const uint8_t *e = Dt + 16 * (size_t)cand[j];
                memcpy(FB + j, e + 8, 4);
                memcpy(FC + j, e + 12, 4);
            }
            HOS_WRITTEN(FB, 4 * (size_t)n);
            HOS_WRITTEN(FC, 4 * (size_t)n);
        }
        if (chk) {   /* (the frees of the fast paths only: the callee's pop would change the allocator) */
            const uint64_t X[3] = {A, X1, X2}, p[3] = {list, fb, fc};
            for (int q = 0; q < 3; q++)
                if (X[q] && G64(X[q] + 0x48) == p[q]) {
                    InterlockedIncrement64(&col1_decl[5]);
                    fail = 1;
                    goto undo;
                }
        }
        col_free(&s, X2, fc, bytes, 0x81b5c97cULL, 0x81b5ca0cULL, 0x81b5c99cULL);
        col_free(&s, X1, fb, bytes, 0x81b5c9d0ULL, 0x81b5ca28ULL, 0x81b5c9f0ULL);
    }
    col_free(&s, G64(sp + 0x78), G64(sp + 0x80), G64(sp + 0x88), 0x81b5cd30ULL, 0x81b5cda8ULL, 0x81b5cd48ULL);
    col_vfree(&s, G64(SIL_ALLOCATOR), G64(sp + 0x68), G32(sp + 0x74), 1, 0x81b5cd70ULL);
    c->fpsr = fpsr_after;
    c->x[31] = sp0;
    c->x[29] = fp0;
    c->x[30] = lr0;
    c->vreg[8][1] = 0;   /* (the guest's epilogue reloads d8: the register's upper half zeroed) */
    if (time_on && !chk) {
        C1_TS(7);
        const int q = n != 0;
        for (int k = 0; k < 8; k++) InterlockedAdd64(&col1_seg[q][k], (LONG64)seg[k]);
        InterlockedIncrement64(&col1_seg_n[q]);
        InterlockedAdd64(&col1_seg_c[q], (LONG64)n);
    }
    return 1;
undo:
    regs_load(c, &saved);
    if (chk && n) memcpy(GP(P), col1_chk.before, col1_chk.len);
    return 0;
}
static int col1_check(Unit *u, Ctx *c) {
    static _Thread_local SilRegs r0;
    regs_save(&r0, c);
    const uint64_t X = G64(G64(G64(c->tpidr_el0 + 0x20) + 0x3d0) + 0x10);
    const uint64_t top = G64(X + 0x38), fpsr0 = c->fpsr;
    const uint64_t P = G64(c->x[2] + 0x20);
    const int32_t set_index = (int32_t)c->x[0];
    const int ok = col1_native(c, 1);
    const int allocator_ok = G64(X + 0x38) == top;
    const uint64_t fpsr_native = ok ? col1_chk.fpsr : 0;
    put64(X + 0x38, top);
    regs_load(c, &r0);
    c->fpsr = fpsr0;
    if (!ok) {
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    col_bypass = 1;
    u->translated(c);
    col_bypass = 0;
    InterlockedIncrement64(&u->compared);
    if (col1_chk.len && memcmp(GP(P), col1_chk.after, col1_chk.len)) {
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&u->logged) <= LOG_FIRST) {
            size_t k = 0;
            while (k < col1_chk.len && !memcmp(GP(P) + k, col1_chk.after + k, 16 - 0)) k += 16;
            char a[64], b[64], d[64];
            hex(a, sizeof a, GP(P) + k, k < col1_chk.len ? 16 : 0);
            hex(b, sizeof b, col1_chk.after + k, k < col1_chk.len ? 16 : 0);
            hex(d, sizeof d, col1_chk.before + k, k < col1_chk.len ? 16 : 0);
            hos_log("hl math: collide1 MISMATCH: particle %zu of the set %d: translated %s / native %s (before %s)", k / 16,
                    (int)set_index, a, b, d);
        }
    }
    if (c->fpsr != fpsr_native) {
        InterlockedIncrement64(&u->fpsr_differs);
        if (InterlockedIncrement(&u->why_logged) <= 8) hos_log("hl math: collide1 FPSR: translated %#llx native %#llx", (unsigned long long)c->fpsr, (unsigned long long)fpsr_native);
    }
    if (!allocator_ok || G64(X + 0x38) != top) InterlockedIncrement64(&u->mismatches);
    return 1;
}
static int col1_declines(Unit *u, Ctx *c) {
    if (c->x[30] != COL_RETURN || (uint32_t)c->x[5] != 1 || ((c->x[1] | c->x[3] | c->x[4]) & 1)) return 1;
    if (c->fpcr & ~FPCR_FZ) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 1;
    }
    const uint64_t ctx = G64(c->tpidr_el0 + 0x20);
    const int32_t count = (int32_t)G32(G64(c->x[2] + 0x18) + 0x48);
    if (!ctx || !G64(G64(ctx + 0x3d0) + 0x10) || count < 0 || count > 65535) {
        InterlockedIncrement64(&u->declined_inputs);
        return 1;
    }
    return 0;
}
static int col1_go(Unit *u, Ctx *c) {
    if (!u->native_on && !u->check_on) return 0;
    if (col1_declines(u, c)) return 0;
    if (u->check_on) return col1_check(u, c);
    if (!col1_native(c, 0)) return 0;
    InterlockedIncrement64(&u->answered);
    return 1;
}
static void col1_report(void) {
    if (units[COLLIDE1].calls)
        hos_log("hl math: collide1: declined: byte %lld, ends %lld, value %lld, degenerate %lld, check-uncompared %lld",
                (long long)col1_decl[0], (long long)col1_decl[4], (long long)col1_decl[2], (long long)col1_decl[3],
                (long long)col1_decl[5]);
    if (col1_n[0])
        hos_log("hl math: collide1: %lld calls with candidates, %.1f candidates a call, %lld pushes, %lld calls with a push, %lld answered by the clean-operation form (not taken: call values %lld, candidate fourth lane %lld, other fourth lane %lld, loop values %lld, degenerate %lld)",
                (long long)col1_n[0], (double)col1_n[1] / col1_n[0], (long long)col1_n[2], (long long)col1_n[3], (long long)col1_n[4],
                (long long)col1_why[1], (long long)col1_why[2], (long long)col1_why[3], (long long)col1_why[4], (long long)col1_why[5]);
}
static int col_go(Unit *u, Ctx *c) {
    if (!u->native_on && !u->check_on) return 0;
    if (col_declines(u, c)) return 0;
    if (u->check_on) {
        col_check(u, c);
        return 1;
    }
    col_native(c, NULL);
    InterlockedIncrement64(&u->answered);
    return 1;
}
static int run_collide(Ctx *c) {
    const int m1 = (uint32_t)c->x[5] == 1;   /* (mode 1: the collide1 unit) */
    Unit *u = m1 ? &units[COLLIDE1] : &units[COLLIDE];
    if (col_bypass) return 0;
    if (started != 1) start();
    if (!u->native_on && !u->check_on && !time_on) return 0;
    if (u->native_on || u->check_on) {
        InterlockedIncrement64(&u->calls);
        InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
        InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
        if (log_on) {
            static volatile LONG once;
            if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
            report(0);
            static volatile LONG64 last;
            const int64_t now = hos_now_ns(), was = last;
            if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was)
                hos_log("hl math: collide: not compared (an allocation off the fast path) %lld", (long long)col_uncompared);
        }
    }
    if (!time_on) return m1 ? col1_go(u, c) : col_go(u, c);
    const int m = (uint32_t)c->x[5] != 0;
    const int64_t n0 = col_nested;
    const uint64_t t0 = __builtin_ia32_rdtsc();
    int k = 0;
    if (!(m1 ? col1_go(u, c) : col_go(u, c))) {
        col_bypass = 1;
        u->translated(c);
        col_bypass = 0;
        k = 1;
    }
    const uint64_t t1 = __builtin_ia32_rdtsc();
    InterlockedIncrement64(&col_t[m][k][0]);
    InterlockedAdd64(&col_t[m][k][1], (LONG64)(t1 - t0));
    InterlockedAdd64(&col_t[m][k][2], (LONG64)(t1 - t0) - (col_nested - n0));
    static volatile LONG64 last;
    const int64_t now = hos_now_ns(), was = last;
    if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) col_time_report();
    return 1;
}
/* ---- capsule: 0x81b8c000 for a capsule (kind byte 0), the collide step's solver leaf (physics-loops.md 35) ----
   x0 the collidable's 176-byte record R (+0x20 .. +0x5f four float4, +0x50 the pivot, +0x70 its velocity, +0x80 its spin,
   +0x98 its transform), x1 the candidate list (pointer, count), x2 and x3 the two float arrays, x4 the simulation S (+0x18
   its data, +0x20 and +0x30 the particles and their previous positions), w5 the kind byte, s0 the friction's factor. It
   transforms two points of the record (twelve vector operations), has the helper 0x81b50724 turn them into the capsule's
   frame (here its arithmetic is done natively too: one over the squared length; the block it fills on the caller's frame
   is read by nothing else), and pushes each candidate out of the capsule (hl/math/Capsule.h). Declined before anything
   is written for another kind, a count outside 1 .. 65535, an FPCR with a bit but FZ, a value the kernel gives up on
   (the translation then runs, helper included). The check runs the native pass, puts the rows back, runs the translation
   for real and compares the candidates' particles and previous positions and the FPSR (build jb4a ran the frame and the
   helper as the translation does, the kernel the same: 0 mismatches, physics-loops.md 35.3). */
static volatile LONG64 cap_decl[4];   /* [kind, inputs, list order, value] */
static _Thread_local int b8_bypass;
static void cap_report(void) {
    if (units[CAPSULE].calls)
        hos_log("hl math: capsule: declined: kind %lld, inputs %lld, list order %lld, value %lld", (long long)cap_decl[0],
                (long long)cap_decl[1], (long long)cap_decl[2], (long long)cap_decl[3]);
}
/* (cap_seg: HL_MATH_TIME, ticks of the capsule driver's parts summed over the answered calls) */
static int cap_go(Unit *u, Ctx *c) {
    uint64_t seg[8] = {0}, tprev = time_on ? __builtin_ia32_rdtsc() : 0;
#define CAP_TS(k) do { if (time_on) { const uint64_t t_ = __builtin_ia32_rdtsc(); seg[k] += t_ - tprev; tprev = t_; } } while (0)
    if (started != 1) start();
    const int stats = log_on || u->check_on;   /* (the counters are shared by the threads: their atomic operations are not free) */
    if (stats) {
        InterlockedIncrement64(&u->calls);
        InterlockedOr(&u->fpcr_or, (LONG)c->fpcr);
        InterlockedAnd(&u->fpcr_and, (LONG)c->fpcr);
    }
    CAP_TS(0);
    if (log_on) {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
        report(0);
    }
    if (c->fpcr & ~FPCR_FZ) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    if ((c->x[5] & 0xff) != 0) {
        InterlockedIncrement64(&cap_decl[0]);
        return 0;
    }
    const uint64_t R = c->x[0], L = c->x[1], S = c->x[4];
    const int32_t n = (int32_t)G32(L + 8);
    const uint64_t T = G64(R + 0x98);
    if (n <= 0 || n > 65535 || !T) {
        InterlockedIncrement64(&cap_decl[1]);
        return 0;
    }
    const int fz = (c->fpcr & FPCR_FZ) != 0;
    float ea[4], eb[4], inv_l2;
    CAP_TS(1);
    if (!hl_math_capsule_ends(GP(R + 0x20), GP(T + 0x20), fz, ea, eb) || !hl_math_capsule_frame(ea, eb, fz, &inv_l2)) {
        InterlockedIncrement64(&cap_decl[3]);
        return 0;
    }
    CAP_TS(2);
    const uint32_t factor_bits = (uint32_t)c->vreg[0][0];
    float factor;
    memcpy(&factor, &factor_bits, 4);
    hl_math_capsule cp = {.count = n,
                          .list = GP(G64(L)),
                          .first = GP(G64(c->x[2])),
                          .second = GP(G64(c->x[3])),
                          .data = GP(G64(G64(S + 0x18) + 0x40)),
                          .particles = GP(G64(S + 0x20)),
                          .previous = GP(G64(S + 0x30)),
                          .inv_l2 = inv_l2,
                          .factor = factor,
                          .global = GP(G64(BOX_BIAS_PTR)),
                          .fz = fz};
    memcpy(cp.a, ea, 16);
    memcpy(cp.b, eb, 16);
    memcpy(&cp.radius, GP(T + 0x50), 4);
    memcpy(cp.pivot, GP(R + 0x50), 16);
    memcpy(cp.vel, GP(R + 0x70), 16);
    memcpy(cp.spin, GP(R + 0x80), 16);
    static _Thread_local uint8_t *snap, *mine;
    static _Thread_local size_t cap;
    const uint16_t *list = (const uint16_t *)cp.list;
    if (u->check_on) {
        if ((size_t)n * 32 > cap) {
            free(snap), free(mine);
            snap = (uint8_t *)malloc((size_t)n * 32);
            mine = (uint8_t *)malloc((size_t)n * 32);
            cap = snap && mine ? (size_t)n * 32 : 0;
            if (!cap) return 0;
        }
        for (int32_t k = 0; k < n; k++) {
            memcpy(snap + 32 * (size_t)k, (const uint8_t *)cp.particles + 16 * (size_t)list[k], 16);
            memcpy(snap + 32 * (size_t)k + 16, (const uint8_t *)cp.previous + 16 * (size_t)list[k], 16);
        }
    }
    CAP_TS(3);
    const int why = hl_math_cloth_capsule(&cp);
    if (why) {
        InterlockedIncrement64(&u->declined_inputs);
        InterlockedIncrement64(&cap_decl[why == 1 ? 2 : 3]);
        return 0;
    }
    CAP_TS(4);
    if (!u->check_on) {
        c->fpsr |= FPSR_IXC;
        if (log_on) InterlockedIncrement64(&u->answered);
        CAP_TS(5);
        if (time_on) {
            for (int k = 0; k < 6; k++) InterlockedAdd64(&cap_seg[k], (LONG64)seg[k]);
            InterlockedIncrement64(&cap_seg_n);
        }
        return 1;
    }
    for (int32_t k = 0; k < n; k++) {
        memcpy(mine + 32 * (size_t)k, (const uint8_t *)cp.particles + 16 * (size_t)list[k], 16);
        memcpy(mine + 32 * (size_t)k + 16, (const uint8_t *)cp.previous + 16 * (size_t)list[k], 16);
    }
    for (int32_t k = n; k-- > 0;) {
        memcpy((uint8_t *)cp.particles + 16 * (size_t)list[k], snap + 32 * (size_t)k, 16);
        memcpy((uint8_t *)cp.previous + 16 * (size_t)list[k], snap + 32 * (size_t)k + 16, 16);
    }
    const uint64_t fpsr = c->fpsr | FPSR_IXC;
    b8_bypass = 1;
    u->translated(c);
    b8_bypass = 0;
    InterlockedIncrement64(&u->compared);
    if ((c->fpsr | FPSR_IXC) != fpsr) InterlockedIncrement64(&u->fpsr_differs);
    for (int32_t k = 0; k < n; k++) {
        const uint8_t *np = (const uint8_t *)cp.particles + 16 * (size_t)list[k];
        const uint8_t *nq = (const uint8_t *)cp.previous + 16 * (size_t)list[k];
        if (!memcmp(np, mine + 32 * (size_t)k, 16) && !memcmp(nq, mine + 32 * (size_t)k + 16, 16)) continue;
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&u->logged) <= LOG_FIRST) {
            char a[64], b[64], d[64], e[64], h[64], i[64];
            hex(a, sizeof a, np, 16);
            hex(b, sizeof b, mine + 32 * (size_t)k, 16);
            hex(d, sizeof d, nq, 16);
            hex(e, sizeof e, mine + 32 * (size_t)k + 16, 16);
            hex(h, sizeof h, snap + 32 * (size_t)k, 16);
            hex(i, sizeof i, snap + 32 * (size_t)k + 16, 16);
            hos_log("hl math: capsule MISMATCH candidate %d of %d (particle %u), fpcr %#llx: position translated %s / native %s; "
                    "previous translated %s / native %s; before %s / %s", (int)k, (int)n, (unsigned)list[k],
                    (unsigned long long)c->fpcr, a, b, d, e, h, i);
        }
        break;
    }
    return 1;
}

/* the gate of 0x81b8c000: the check's capture of the translation's call; the capsule unit; HL_MATH_TIME: its ticks */
static int run_solve(Ctx *c) {
    if (b8_bypass) return 0;
    if (col_want && c->x[30] == COL_SOLVE_RET) {
        col_capture(col_want, c, 1);
        col_want = NULL;
    }
    {
        Unit *u = &units[CAPSULE];
        if (u->native_on || u->check_on) {
            const uint64_t t0 = time_on ? __builtin_ia32_rdtsc() : 0;
            const int32_t cand = time_on ? (int32_t)G32(c->x[1] + 8) : 0;
            if (cap_go(u, c)) {
                if (time_on) {
                    const int64_t dt = (int64_t)(__builtin_ia32_rdtsc() - t0);
                    col_nested += dt;
                    InterlockedIncrement64(&b8n_t[0]);
                    InterlockedAdd64(&b8n_t[1], dt);
                    InterlockedAdd64(&b8n_t[2], cand);
                    const int hb = b8_bucket(cand);
                    InterlockedIncrement64(&b8_h[1][hb][0]);
                    InterlockedAdd64(&b8_h[1][hb][1], dt);
                    InterlockedAdd64(&b8_h[1][hb][2], cand);
                }
                return 1;
            }
        }
    }
    if (!time_on) return 0;
    static A64Fn tr;
    if (!tr) tr = hl_translated(0x81b8c000ULL);
    if (!tr) return 0;
    const uint64_t t0 = __builtin_ia32_rdtsc();
    const unsigned var = (unsigned)(c->x[5] & 0xff) < 3 ? (unsigned)(c->x[5] & 0xff) : 3;   /* (the collidable's kind byte: 0, 1, 2, other) */
    const int64_t cand = (int32_t)G32(c->x[2] + 8);
    b8_bypass = 1;
    tr(c);
    b8_bypass = 0;
    const int64_t dt = (int64_t)(__builtin_ia32_rdtsc() - t0);
    col_nested += dt;
    InterlockedIncrement64(&b8_t[var][0]);
    InterlockedAdd64(&b8_t[var][1], dt);
    InterlockedAdd64(&b8_t[var][2], cand);
    if (var == 0) {
        const int hb = b8_bucket(cand);
        InterlockedIncrement64(&b8_h[0][hb][0]);
        InterlockedAdd64(&b8_h[0][hb][1], dt);
        InterlockedAdd64(&b8_h[0][hb][2], cand);
    }
    return 1;
}

/* ---- HL_MATH_PROBE_SOLVER=1, the deferred rows 0x81785c60 and the Jacobian build (0x819aeae8, 0x819ae440, 0x8192f8a0, 0x81973300):
   which of their loops run and where the time goes (a measurement, physics-loops.md 22 and 24) ----
   Lift hooks (ids from 128, one block of ids to a function) count the entries of the functions' loop heads (every back-edge target
   of their images, a few other labels besides) and the ticks from a hit to the next hit of the same thread, whichever function the
   next hit is in (a hit of one of the contact solver's labels, ids 64 .. 127, closes the interval and starts none). Logged with the
   solver's counters. */
enum { DP_BASE = 128, DP_HEADS = 1168 };
static const uint32_t dp_l0[] = {0x81786544, 0x81786540, 0x81787124, 0x81786da4, 0x8178717c, 0x817871b4, 0x8178720c, 0x817864cc, 0x81787ea0, 0x81787d54, 0x81787d40, 0x81788080, 0x8178844c, 0x81788154, 0x81788740, 0x81788768, 0x817888a0, 0x81788900, 0x81788aa8, 0x81788af4, 0x81788bc8, 0x81789000, 0x8178904c, 0x81789080, 0x817890e0, 0x81788b64, 0x81788bc4, 0x81787bdc, 0x81787a90, 0x81789180, 0x8178929c, 0x817892b8, 0x81787ee4, 0x81787f60, 0x817880dc};   /* 0x81785c60: ids 128 .. */
static const uint32_t dp_l1[] = {0x819aeb20};   /* 0x819aeae8: ids 192 .. */
static const uint32_t dp_l2[] = {0x819ae4c0, 0x819ae58c, 0x819ae688, 0x819ae7ac, 0x819ae880, 0x819ae898, 0x819ae924};   /* 0x819ae440: ids 224 .. */
static const uint32_t dp_l3[] = {0x8192f950, 0x8192f9bc, 0x8192f9ec, 0x8192fa04, 0x8192fb4c, 0x8192fb54, 0x8192fc60, 0x8192fc68, 0x8192fd04, 0x8192fd5c, 0x8192fdc0, 0x8192fdc8, 0x8192fe70, 0x8192fe80, 0x8192fef8, 0x819300dc, 0x81930150, 0x8193026c, 0x81930600, 0x81930608, 0x81930620, 0x81930664, 0x8193069c, 0x819308d0, 0x81930920, 0x81930928, 0x81930b10, 0x81930b24, 0x81930ccc, 0x81930d80, 0x81930e34, 0x81930f28, 0x81931008, 0x81931084, 0x81931094, 0x819310bc, 0x819310c4, 0x81931100, 0x81931120, 0x819311a4, 0x81931240};   /* 0x8192f8a0: ids 256 .. */
static const uint32_t dp_l4[] = {0x819738c0, 0x81973950, 0x81973a70, 0x81973abc, 0x81973adc, 0x81973ae4, 0x81974080, 0x819740a8, 0x81974214, 0x81974218, 0x8197421c, 0x81974248, 0x8197432c, 0x81974560, 0x819745d0, 0x819745d8, 0x81974600, 0x819748e4, 0x819749e8, 0x819749f8, 0x81974b48, 0x81974bc0, 0x81974c00, 0x81974cd4, 0x81974ce4, 0x81974e80, 0x81974f1c, 0x81974f30, 0x81975060, 0x8197509c, 0x81975178, 0x81975240, 0x819752ac, 0x819752c8};   /* 0x81973300: ids 352 .. */
static const uint32_t dp_m0[] = {0x81775a70, 0x81775e64, 0x81775ecc, 0x81776198, 0x81776260};   /* 0x81775a00: ids 400 .. */
static const uint32_t dp_m1[] = {0x81773c20, 0x81773cb0, 0x81773d2c, 0x81773d70, 0x81773d74, 0x81773dd4, 0x81773e40, 0x81773efc, 0x81773f30, 0x81773f50, 0x81773f58, 0x81773f80, 0x81774328, 0x81774330, 0x817743a0, 0x81774460, 0x81774494};   /* 0x817738e0: ids 464 .. */
static const uint32_t dp_m2[] = {0x81779b40, 0x8177a188, 0x8177a200, 0x8177a240, 0x8177a2e0, 0x8177a9dc, 0x8177a9e0, 0x8177a9e4, 0x8177a9f0, 0x8177a9f4, 0x8177ade0, 0x8177af40};   /* 0x81779980: ids 528 .. */
static const uint32_t dp_m3[] = {0x8176a848, 0x8176a980, 0x8176aa00, 0x8176ae64, 0x8176af48, 0x8176b3f8, 0x8176b430, 0x8176b484, 0x8176b540, 0x8176b620, 0x8176b740, 0x8176b7c8, 0x8176b8e0, 0x8176b900, 0x8176baa0, 0x8176baa4, 0x8176bacc, 0x8176bb2c, 0x8176bba4, 0x8176bc44, 0x8176bcc8, 0x8176bd20, 0x8176bdc4, 0x8176bdec, 0x8176be20, 0x8176be68, 0x8176c1e8, 0x8176c20c, 0x8176c230, 0x8176c328, 0x8176c350, 0x8176c3c8, 0x8176c448, 0x8176c84c, 0x8176c920, 0x8176c950};   /* 0x8176a780: ids 592 .. */
static const uint32_t dp_m4[] = {0x8177fed8, 0x817800cc, 0x81780160, 0x817801c8, 0x8178045c, 0x817804fc, 0x8178051c, 0x81780534, 0x817805b8, 0x8178075c, 0x81780800, 0x81780850, 0x81780ab4, 0x81780b54, 0x81780b74, 0x81780b8c, 0x81780bf8, 0x81780d60, 0x81780d98, 0x81780e24, 0x81780e5c, 0x8178107c, 0x8178111c, 0x81781140, 0x81781158, 0x81781194, 0x817813e4, 0x81781660, 0x817816a8, 0x81781724, 0x817817dc, 0x81781800, 0x817818e0, 0x81781d88, 0x81781dd0, 0x8178206c, 0x8178210c, 0x8178211c, 0x8178242c, 0x81782444, 0x81782498, 0x817825cc, 0x81782620, 0x817826a0, 0x8178275c, 0x81782780, 0x81782860};   /* 0x8177fe40: ids 656 .. */
static const uint32_t dp_m5[] = {0x81a01374, 0x81a013a0, 0x81a01478};   /* 0x81a012e0: ids 720 .. */
static const uint32_t dp_m6[] = {0x819317f4, 0x81931964, 0x8193196c, 0x819319c0, 0x81931c88, 0x81931db4, 0x81931dec, 0x81931e44};   /* 0x81931760: ids 784 .. */
static const uint32_t dp_m7[] = {0x819313b4, 0x819313c0, 0x819313c4, 0x81931580, 0x819315d0, 0x81931608, 0x81931660};   /* 0x81931300: ids 848 .. */
static const uint32_t dp_m8[] = {0x81855d28, 0x81855d30, 0x81855ddc};   /* 0x81855ca0: ids 912 .. */
static const uint32_t dp_m9[] = {0x817753a0, 0x81775540};   /* 0x81775280: ids 976 .. */
static const uint32_t dp_m10[] = {0x81782d30, 0x81782d34, 0x8178307c, 0x817830b8};   /* 0x81782ca8: ids 1040 .. */
static const uint32_t dp_m11[] = {0x817894a8, 0x81789c4c, 0x81789cc4, 0x81789cd0, 0x81789cd4, 0x8178a1e8, 0x8178a5cc, 0x8178a88c, 0x8178ab4c, 0x8178aea0, 0x8178aefc, 0x8178af30, 0x8178af84, 0x8178b484, 0x8178b87c, 0x8178b9a4, 0x8178bb20, 0x8178bb38, 0x8178bb3c, 0x8178bcac, 0x8178be64, 0x8178bf34, 0x8178c248, 0x8178c540, 0x8178c568, 0x8178c6a4, 0x8178c704, 0x8178c8a0, 0x8178c8ec, 0x8178c960, 0x8178c9d0, 0x8178cfa0, 0x8178d000, 0x8178d040, 0x8178d0a0, 0x8178d154, 0x8178d270, 0x8178d28c};   /* 0x817893a0: ids 1104 .. */
static const uint32_t dp_m12[] = {0x817854b0, 0x81785738, 0x81785854, 0x817858a0, 0x81785900};   /* 0x81785360: ids 1168 .. */
static const uint32_t dp_m13[] = {0x8177f7ec, 0x8177f840, 0x8177fce0};   /* 0x8177f720: ids 1232 .. */
static uint32_t dp_addr(unsigned i) {
    const unsigned id = i + DP_BASE;
#define DP_PICK(L, B) if (id >= (B) && id - (B) < sizeof(L) / sizeof((L)[0])) return (L)[id - (B)];
    DP_PICK(dp_l0, 128) DP_PICK(dp_l1, 192) DP_PICK(dp_l2, 224) DP_PICK(dp_l3, 256) DP_PICK(dp_l4, 352) DP_PICK(dp_m0, 400) DP_PICK(dp_m1, 464) DP_PICK(dp_m2, 528) DP_PICK(dp_m3, 592) DP_PICK(dp_m4, 656) DP_PICK(dp_m5, 720) DP_PICK(dp_m6, 784) DP_PICK(dp_m7, 848) DP_PICK(dp_m8, 912) DP_PICK(dp_m9, 976) DP_PICK(dp_m10, 1040) DP_PICK(dp_m11, 1104) DP_PICK(dp_m12, 1168) DP_PICK(dp_m13, 1232) 
#undef DP_PICK
    return 0;
}
static volatile LONG64 dp_hcalls[DP_HEADS], dp_hiters[DP_HEADS], dp_ticks[DP_HEADS];
static _Thread_local LONG64 dp_call, dp_seen[DP_HEADS];
static _Thread_local int dp_last_i = -1;
static _Thread_local uint64_t dp_last_t;
static void dp_close(void) {
    if (dp_last_i >= 0) {
        InterlockedAdd64(&dp_ticks[dp_last_i], (LONG64)(__builtin_ia32_rdtsc() - dp_last_t));
        dp_last_i = -1;
        dp_call++;
    }
}
static void dp_hit(unsigned i) {
    if (!probe_solver || i >= DP_HEADS) return;
    const uint64_t now = __builtin_ia32_rdtsc();
    if (dp_last_i >= 0) InterlockedAdd64(&dp_ticks[dp_last_i], (LONG64)(now - dp_last_t));
    InterlockedIncrement64(&dp_hiters[i]);
    if (dp_seen[i] != dp_call + 1) {
        dp_seen[i] = dp_call + 1;
        InterlockedIncrement64(&dp_hcalls[i]);
    }
    dp_last_i = (int)i;
    dp_last_t = now;
}
static void dp_report(void) {
    static const char *const part[] = {"deferred rows 0x81785c60", "0x819aeae8", "0x819ae440", "0x8192f8a0", "0x81973300", "0x81775a00", "0x817738e0", "0x81779980", "0x8176a780", "0x8177fe40", "0x81a012e0", "0x81931760", "0x81931300", "0x81855ca0", "0x81775280", "0x81782ca8", "0x817893a0", "0x81785360", "0x8177f720"};
    static const unsigned from[] = {0, 64, 96, 128, 224, 272, 336, 400, 464, 528, 592, 656, 720, 784, 848, 912, 976, 1040, 1104}, to[] = {64, 96, 128, 224, 272, 336, 400, 464, 528, 592, 656, 720, 784, 848, 912, 976, 1040, 1104, 1168};
    double tot = 0;
    for (int i = 0; i < DP_HEADS; i++) tot += (double)dp_ticks[i];
    for (int f = 0; f < 19; f++) {
        char line[2600];
        int n = snprintf(line, sizeof line, "hl math probe defer: %s, loop head: calls entering / iterations / M ticks to the next hit:", part[f]);
        double sub = 0;
        for (unsigned i = from[f]; i < to[f]; i++) sub += (double)dp_ticks[i];
        for (unsigned i = from[f]; i < to[f] && n < (int)sizeof line - 60; i++)
            if (dp_hcalls[i])
                n += snprintf(line + n, sizeof line - n, " %x %lld/%lld/%.1f", dp_addr(i), (long long)dp_hcalls[i], (long long)dp_hiters[i],
                              (double)dp_ticks[i] / 1e6);
        if (sub > 0) hos_log("%s (%.0f M ticks of %.0f)", line, sub / 1e6, tot / 1e6);
    }
}

/* ---- HL_MATH_PROBE_CLOTH=1: the loops of 0x81b5a3c0 that run (a measurement, physics-loops.md 14.4) ----
   A lift hook puts a call after the head of each of the function's loops (the outermost back-edge target of each run of
   loops in the image's instructions, in address order): per mode (w5: 0, 1, other), the calls that entered a loop and its
   iterations. Logged with the probe's other counters. */
#define PROBE_HEADS 40
static const uint32_t probe_head[PROBE_HEADS] = {0x81b5a468, 0x81b5a508, 0x81b5a824, 0x81b5a8c8, 0x81b5a968, 0x81b5aa44, 0x81b5ac38, 0x81b5ace4, 0x81b5ade0, 0x81b5b080, 0x81b5b320, 0x81b5b5c0, 0x81b5b86c, 0x81b5bb40, 0x81b5bdec, 0x81b5bfc0, 0x81b5c1a0, 0x81b5c380, 0x81b5c560, 0x81b5c76c, 0x81b5c99c, 0x81b5caa8, 0x81b5cc54, 0x81b5ce40, 0x81b5cee4, 0x81b5cfec, 0x81b5d2b4, 0x81b5d590, 0x81b5d868, 0x81b5db40, 0x81b5de44, 0x81b5e10c, 0x81b5e2f8, 0x81b5e4e0, 0x81b5e6dc, 0x81b5e8dc, 0x81b5eb0c, 0x81b5ed68, 0x81b5ee84, 0x81b5ef20};
static volatile LONG64 ph_calls[3][PROBE_HEADS], ph_iters[3][PROBE_HEADS], ph_next;
static _Thread_local LONG64 ph_call, ph_seen[PROBE_HEADS];
static _Thread_local int ph_mode;
static void ps_hit(unsigned i);
/* ---- HL_DRV_PROBE=<file> (JOBS12, a measurement): the loop heads of the physics driver's queue runner 0x8037adc0 ----
   A lift hook (HL_PROBED_HOOK on 0x8037adc0, in the lift only when HL_PROBES=1; ids from DRV_BASE) stamps each hit of the heads of its loops: id 0 the outer loop
   of the first queue, 1 the head that pops one controller and calls 0x804f5030 (one body), 2 to 5 the heads of its later loops; id 10 (0x803798c0, the per-entry clearing loop) once an entry.
   The records (the host clock in ns, the id, the thread) fill a ring from DRV_FROM_S seconds after the first hit until it is
   full, and are written to <file> at exit: tools read bodies a call, the stretch between hits, and the two graphs of a frame.
   Nothing is changed in what the game computes. */
enum { DRV_BASE = 1400, DRV_RING = 1 << 21 };
typedef struct { int64_t t; uint32_t id, th; uint64_t a, b, d, e, f, g; } drv_rec;
static drv_rec *drv_ring;
static const char *drv_path;
static volatile LONG drv_n;
static volatile LONG64 drv_t0;
static int64_t drv_from_ns;
static void drv_dump(void);
static volatile LONG drv_closed;
static int64_t drv_len_ns;
static void drv_hit(Ctx *A64_NOESC c, unsigned i) {
    if (!drv_ring || drv_closed) return;
    const int64_t t = hos_now_ns();
    if (!drv_t0) InterlockedCompareExchange64(&drv_t0, t, 0);
    if (t - drv_t0 < drv_from_ns) return;
    LONG k = 0;
    if (t - drv_t0 >= drv_from_ns + drv_len_ns || (k = InterlockedIncrement(&drv_n) - 1) >= DRV_RING) {
        if (!InterlockedExchange(&drv_closed, 1)) drv_dump();   /* (the window is over or the ring full: written once, here, for the run is ended without exit handlers) */
        return;
    }
    drv_ring[k].t = t; drv_ring[k].id = i; drv_ring[k].th = GetCurrentThreadId();
    drv_ring[k].a = drv_ring[k].b = drv_ring[k].d = drv_ring[k].e = drv_ring[k].f = drv_ring[k].g = 0;
    if (i == 1 && c->x[24]) {   /* (a controller popped for 0x804f5030: its address, its flags +256, its owner's flags +112, its target +60 (three
                                   floats), the owner's position +0x8c, +0x9c, +0xac as the driven path reads them: raw bits) */
        const uint64_t o = G64(c->x[24] + 240);
        drv_ring[k].a = c->x[24]; drv_ring[k].b = G64(c->x[24] + 256); drv_ring[k].d = o ? G64(o + 112) : 0;
        drv_ring[k].e = G64(c->x[24] + 60);
        drv_ring[k].f = G32(c->x[24] + 68) | (o ? (uint64_t)G32(o + 0x8c) << 32 : 0);
        drv_ring[k].g = o ? (uint64_t)G32(o + 0x9c) | (uint64_t)G32(o + 0xac) << 32 : 0;
    }
}
static void drv_dump(void) {
    FILE *f = drv_path ? fopen(drv_path, "w") : NULL;
    if (!f) return;
    LONG n = drv_n < DRV_RING ? drv_n : DRV_RING;
    for (LONG k = 0; k < n; k++) fprintf(f, "%lld %u %u %llx %llx %llx %llx %llx %llx\n", (long long)drv_ring[k].t, drv_ring[k].id, drv_ring[k].th, (unsigned long long)drv_ring[k].a, (unsigned long long)drv_ring[k].b, (unsigned long long)drv_ring[k].d, (unsigned long long)drv_ring[k].e, (unsigned long long)drv_ring[k].f, (unsigned long long)drv_ring[k].g);
    fclose(f);
    hos_log("hl drv probe: %ld records written to %s", (long)n, drv_path);
}
__attribute__((constructor)) static void hl_drv_switches(void) {
    drv_path = getenv("HL_DRV_PROBE");
    if (!drv_path || !drv_path[0]) { drv_path = NULL; return; }
    /* HL_DRV_PROBE_FROM_S=<s>: record from that many seconds after the first hit of a probe head (default 40);
       HL_DRV_PROBE_LEN_S=<s>: for that long, then write the file at once (default 25; a full ring writes it earlier) */
    const char *fr = getenv("HL_DRV_PROBE_FROM_S");
    drv_from_ns = (fr ? atoll(fr) : 40) * 1000000000LL;
    const char *ln = getenv("HL_DRV_PROBE_LEN_S");
    drv_len_ns = (ln ? atoll(ln) : 25) * 1000000000LL;
    drv_ring = (drv_rec *)calloc(DRV_RING, sizeof(drv_rec));
}
void hl_math_probe_hit(Ctx *A64_NOESC c, unsigned i) {
    (void)c;
    if (i >= 4000) { extern void hl_cull_hit(Ctx *A64_NOESC, unsigned); hl_cull_hit(c, i); return; }   /* (the culling item's probes: host/hl_cull.c) */
    if (i >= OCC_BASE) {   /* (the occlusion rasterizer's hook: 2000 the loops' set-up, 2001 the epilogue) */
        if (i == OCC_BASE + 1) oc_arrive(c);
        return;
    }
    if (i >= DRV_BASE) { drv_hit(c, i - DRV_BASE); return; }
    if (i >= DP_BASE) {   /* (the deferred rows' and the Jacobian build's loop heads: their hooks start at 128) */
        if (i == 160) dl_arrive(c);   /* (0x81787ee4, where the deferred rows' search loop ends) */
        dp_hit(i - DP_BASE);
        return;
    }
    if (i >= 64) {
        if (probe_solver) dp_close();   /* (the contact solver's heads: its hook starts at 64) */
        ps_hit(i - 64);
        if (i == 65) sk_hook(c);   /* (0x8177b480, the record loop's head) */
        if (i == 81) rows_arrive(c);   /* (0x8177cbc8, where the normal rows end) */
        if (i == 115) rows7_arrive(c);   /* (0x8177dd64, where the bit 7 inline rows end) */
        if (i == 117) tailcopy_arrive(c);   /* (0x8177e480, where the impulses' copy ends) */
        if (i == 103 || i == 106) tailscan(c, i == 106 ? 0xbb8 : 0xcc8);   /* (the fire-modifier loops' loop-back labels) */
        return;
    }
    if (!probe_cloth || i >= PROBE_HEADS) return;
    InterlockedIncrement64(&ph_iters[ph_mode][i]);
    if (ph_seen[i] != ph_call) {
        ph_seen[i] = ph_call;
        InterlockedIncrement64(&ph_calls[ph_mode][i]);
    }
}
/* a label of the contact solver's hook written "A>B": 0x8177b9d0 (id 70), where the normal rows begin; non-zero takes the jump */
int hl_math_probe_jump(Ctx *A64_NOESC c, unsigned i) {
    if (i >= 4000) { extern int hl_cull_jump(Ctx *A64_NOESC, unsigned); return hl_cull_jump(c, i); }   /* (host/hl_cull.c) */
    if (i >= OCC_BASE) return i == OCC_BASE ? oc_hook(c) : 0;   /* (0x80822b6c, the occlusion rasterizer's loops) */
    if (i >= DP_BASE) {
        dp_hit(i - DP_BASE);
        return i == 136 ? dl_hook(c) : 0;   /* (0x81787ea0, the deferred rows' search loop) */
    }
    if (i < 64) return 0;
    ps_hit(i - 64);
    return i == 70 ? rows_hook(c) : i == 114 ? rows7_hook(c) : i == 116 ? tailcopy_hook(c) : 0;
}
static void probe_heads_report(void) {
    for (int m = 0; m < 3; m++) {
        char line[2400];
        int n = snprintf(line, sizeof line, "hl math probe cloth: mode %d, loop head: calls entering / iterations:", m);
        int any = 0;
        for (int i = 0; i < PROBE_HEADS && n < (int)sizeof line - 48; i++)
            if (ph_calls[m][i]) {
                any = 1;
                n += snprintf(line + n, sizeof line - n, " %x %lld/%lld", probe_head[i], (long long)ph_calls[m][i],
                              (long long)ph_iters[m][i]);
            }
        if (any) hos_log("%s", line);
    }
}
HL_PROBED_HOOK(81b5a3c0, "f96f0ef08f86608d", "81b5a468 81b5a508 81b5a824 81b5a8c8 81b5a968 81b5aa44 81b5ac38 81b5ace4 81b5ade0 81b5b080 81b5b320 81b5b5c0 81b5b86c 81b5bb40 81b5bdec 81b5bfc0 81b5c1a0 81b5c380 81b5c560 81b5c76c 81b5c99c 81b5caa8 81b5cc54 81b5ce40 81b5cee4 81b5cfec 81b5d2b4 81b5d590 81b5d868 81b5db40 81b5de44 81b5e10c 81b5e2f8 81b5e4e0 81b5e6dc 81b5e8dc 81b5eb0c 81b5ed68 81b5ee84 81b5ef20");

/* ---- HL_MATH_PROBE_SOLVER=1: what the contact solver's solveJacobians 0x8177b2a0 is given and which of its loops run
   (a measurement, physics-loops.md 18) ----
   Reached through the stream contact solver's vtable: an answer that counts and runs the translation. Before each call
   it walks the Jacobian stream as the function does (ranges from x4: +0 block, +8 the first record's offset from block
   +32, +12 the record count, +16 the next range, +24 the stream id that must stay the first range's; a record's size is
   its byte +3 times 16; a block's used bytes are its first 16 bits, its next block at +8) and counts the records by their
   header: the normal rows' form (flags 0x300), the friction kind (flags 0x30), "two bodies" (flags bit 6), the second
   Jacobian type (bit 7), flags bits 10, 11, 13, 14, the deferred lists (byte +2 bits 0-2), the material scaling and the
   bit-4 path (byte +5), the separate path (byte +6 0xe0), the point count (byte +4); and the parameters' flags (x3 +16,
   bits 1, 2, 3). A lift hook counts the calls entering each loop head of the function and its iterations. Logged every
   10 s and at exit. */
enum { PS_HEADS = 64 };
static const uint32_t ps_head[] = {0x8177b428, 0x8177b480, 0x8177b790, 0x8177b9b0, 0x8177b9c8, 0x8177b9cc, 0x8177b9d0, 0x8177baa0, 0x8177bb40, 0x8177be60, 0x8177bee8, 0x8177c4e0, 0x8177c538, 0x8177c978, 0x8177cb60, 0x8177cb94, 0x8177cbc4, 0x8177cbc8, 0x8177cbd0, 0x8177cec8, 0x8177cee4, 0x8177d218, 0x8177d234, 0x8177d484, 0x8177d4a8, 0x8177d4ac, 0x8177d4b0, 0x8177d568, 0x8177d5d0, 0x8177d9dc, 0x8177db00, 0x8177dba0, 0x8177dbe4, 0x8177dc80, 0x8177dcc8, 0x8177df98, 0x8177e0e8, 0x8177e3ec, 0x8177e460, 0x8177e4ec, 0x8177e5a4, 0x8177e5cc, 0x8177e6ac, 0x8177e728, 0x8177e7a8, 0x8177e7c4, 0x8177e9e0, 0x8177e9fc, 0x8177ed40, 0x8177eedc, 0x8177db2c, 0x8177dd64, 0x8177e39c, 0x8177e480};   /* (the lift hook's labels, in its order) */
static const int ps_nheads = (int)(sizeof ps_head / sizeof ps_head[0]);
static volatile LONG64 ps_calls, ps_records, ps_ranges, ps_points, ps_pflags[16], ps_form[4][4][2], ps_flag[16],
    ps_defer[8], ps_b5[16], ps_b6e0, ps_npoints[9], ps_size[16], ps_walk_cut;
static volatile LONG64 ps_hcalls[PS_HEADS], ps_hiters[PS_HEADS], ps_first_ns;
static volatile LONG64 ps_ticks[PS_HEADS + 1];   /* ticks from a head's hit to the next hit (or the call's end); [PS_HEADS]: the entry up to the first hit */
static _Thread_local LONG64 ps_call, ps_seen[PS_HEADS];
static volatile LONG64 ps_next;
static void ps_report(void) {
    if (!ps_calls) return;
    dp_report();
    const double s = (hos_now_ns() - ps_first_ns) / 1e9;
    hos_log("hl math probe solver: %lld calls (%.1f a second), %lld ranges, %lld records, %lld points; parameters' "
            "flags (x3 +16 bits 1-3) by value: %lld %lld %lld %lld %lld %lld %lld %lld; walks cut %lld",
            (long long)ps_calls, s > 0 ? ps_calls / s : 0.0, (long long)ps_ranges, (long long)ps_records,
            (long long)ps_points, (long long)ps_pflags[0], (long long)ps_pflags[1], (long long)ps_pflags[2],
            (long long)ps_pflags[3], (long long)ps_pflags[4], (long long)ps_pflags[5], (long long)ps_pflags[6],
            (long long)ps_pflags[7], (long long)ps_walk_cut);
    char line[1600];
    int n = snprintf(line, sizeof line, "hl math probe solver: records by form / friction kind / two bodies:");
    for (int f = 0; f < 4; f++)
        for (int k = 0; k < 4; k++)
            for (int t = 0; t < 2; t++)
                if (ps_form[f][k][t])
                    n += snprintf(line + n, sizeof line - n, " %#x/%#x/%d %lld", f << 8, k << 4, t,
                                  (long long)ps_form[f][k][t]);
    hos_log("%s", line);
    n = snprintf(line, sizeof line, "hl math probe solver: flag bits (0-15):");
    for (int b = 0; b < 16; b++) n += snprintf(line + n, sizeof line - n, " %lld", (long long)ps_flag[b]);
    n += snprintf(line + n, sizeof line - n, "; deferred (byte 2 & 7):");
    for (int b = 0; b < 8; b++) n += snprintf(line + n, sizeof line - n, " %lld", (long long)ps_defer[b]);
    n += snprintf(line + n, sizeof line - n, "; byte 5 bits 1-4 by value:");
    for (int b = 0; b < 16; b++) n += snprintf(line + n, sizeof line - n, " %lld", (long long)ps_b5[b]);
    n += snprintf(line + n, sizeof line - n, "; byte 6 0xe0 %lld; points 0-8:", (long long)ps_b6e0);
    for (int b = 0; b < 9; b++) n += snprintf(line + n, sizeof line - n, " %lld", (long long)ps_npoints[b]);
    n += snprintf(line + n, sizeof line - n, "; size /16 (0-15):");
    for (int b = 0; b < 16; b++) n += snprintf(line + n, sizeof line - n, " %lld", (long long)ps_size[b]);
    hos_log("%s", line);
    n = snprintf(line, sizeof line, "hl math probe solver: loop head: calls entering / iterations:");
    for (int i = 0; i < ps_nheads && n < (int)sizeof line - 40; i++)
        if (ps_hcalls[i])
            n += snprintf(line + n, sizeof line - n, " %x %lld/%lld", ps_head[i], (long long)ps_hcalls[i],
                          (long long)ps_hiters[i]);
    hos_log("%s", line);
    {
        double tot = 0;
        for (int i = 0; i <= PS_HEADS; i++) tot += (double)ps_ticks[i];
        n = snprintf(line, sizeof line, "hl math probe solver: ticks from a head to the next, M ticks (%.0f in all):", tot / 1e6);
        for (int i = 0; i <= PS_HEADS && n < (int)sizeof line - 40; i++)
            if (ps_ticks[i] > 1000000) n += snprintf(line + n, sizeof line - n, " %x %.1f", i == PS_HEADS ? 0 : ps_head[i], (double)ps_ticks[i] / 1e6);
        hos_log("%s", line);
    }
}
static _Thread_local int ps_last_i = -1;
static _Thread_local uint64_t ps_last_t;
static void ps_tick(int to) {
    const uint64_t now = __builtin_ia32_rdtsc();
    if (ps_last_i >= 0) InterlockedAdd64(&ps_ticks[ps_last_i], (LONG64)(now - ps_last_t));
    ps_last_i = to;
    ps_last_t = now;
}
static void ps_hit(unsigned i) {
    if (!probe_solver || i >= PS_HEADS) return;
    InterlockedIncrement64(&ps_hiters[i]);
    if (ps_seen[i] != ps_call) {
        ps_seen[i] = ps_call;
        InterlockedIncrement64(&ps_hcalls[i]);
    }
    ps_tick((int)i);
}
static void ps_walk(const Ctx *c) {
    InterlockedIncrement64(&ps_pflags[(*(const uint8_t *)GP(c->x[3] + 16) >> 1) & 7]);
    uint64_t r = c->x[4];
    if (!r) return;
    const uint8_t id = *(const uint8_t *)GP(r + 0x18);
    long guard = 0;
    for (; r && *(const uint8_t *)GP(r + 0x18) == id; r = G64(r + 0x10)) {
        InterlockedIncrement64(&ps_ranges);
        uint32_t left = G32(r + 0xc);
        if (!left) continue;
        uint64_t block = G64(r);
        uint64_t p = block + 0x20 + *(const uint16_t *)GP(r + 8);
        uint64_t end = block + 0x20 + *(const uint16_t *)GP(block);
        for (;;) {
            if (++guard > 1000000) {
                InterlockedIncrement64(&ps_walk_cut);
                return;
            }
            const uint16_t f = *(const uint16_t *)GP(p);
            const uint8_t *h = (const uint8_t *)GP(p);
            InterlockedIncrement64(&ps_records);
            InterlockedIncrement64(&ps_form[(f >> 8) & 3][(f >> 4) & 3][(f >> 6) & 1]);
            for (int b = 0; b < 16; b++)
                if (f & (1u << b)) InterlockedIncrement64(&ps_flag[b]);
            InterlockedIncrement64(&ps_defer[h[2] & 7]);
            InterlockedIncrement64(&ps_b5[(h[5] >> 1) & 15]);
            if (h[6] == 0xe0) InterlockedIncrement64(&ps_b6e0);
            InterlockedIncrement64(&ps_npoints[h[4] < 8 ? h[4] : 8]);
            InterlockedAdd64(&ps_points, h[4]);
            InterlockedIncrement64(&ps_size[h[3] < 15 ? h[3] : 15]);
            if (left < 2 || !h[3]) break;
            left--;
            p += (uint64_t)h[3] * 16;
            if (p >= end) {
                block = G64(block + 8);
                if (!block) break;
                p = block + 0x20;
                end = p + *(const uint16_t *)GP(block);
            }
        }
    }
}
static int solver_probe_on(void) {
    start();
    return (probe_solver && hl_supported_build()) || units[SOLVER].native_on || units[SOLVER].check_on || time_on ||
           units[SOLSKIP].check_on;
}
static volatile LONG64 sv_t[V_COUNT][2];   /* HL_MATH_TIME: by outcome (0 native, else the decline's reason), calls and ticks */
static void sv_time_report(void) {
    for (int k = 0; k < V_COUNT; k++)
        if (sv_t[k][0])
            hos_log("hl math time: solver %s: %lld calls, %.0f ticks a call, %.1f M ticks", k == 0 ? "native" : k == V_NATIVE ? "pure, translated" : sv_name[k],
                    (long long)sv_t[k][0], (double)sv_t[k][1] / sv_t[k][0], sv_t[k][1] / 1e6);
}
static void solver_probe_answer(Ctx *A64_NOESC c) {
    if (units[SOLSKIP].check_on) sk_call_begin();
    if (probe_solver) {
        if (!ps_first_ns) InterlockedCompareExchange64(&ps_first_ns, hos_now_ns(), 0);
        InterlockedIncrement64(&ps_calls);
        ps_call = InterlockedIncrement64(&ps_next);
        ps_walk(c);
        ps_tick(PS_HEADS);
    }
    if (time_on && !bypass) {   /* (timed by outcome: native, or the translation by the reason it was declined) */
        sv_why = 0;
        int classified = 0;
        if (!units[SOLVER].native_on && !units[SOLVER].check_on) {   /* (the unit is off: the calls still sorted, as a walk would) */
            SvWalk w;
            sv_walk(c, &w, NULL, 0, NULL);
            sv_why = w.why ? w.why : V_NATIVE;
            classified = 1;
        }
        const uint64_t t0 = __builtin_ia32_rdtsc();
        const int r = classified ? 0 : run_solver(&units[SOLVER], c);
        const int why = r ? 0 : sv_why;
        if (!r) units[SOLVER].translated(c);   /* (an answer: calling the lifted function does not come back here) */
        const uint64_t t1 = __builtin_ia32_rdtsc();
        InterlockedIncrement64(&sv_t[why][0]);
        InterlockedAdd64(&sv_t[why][1], (LONG64)(t1 - t0));
        static volatile LONG64 lastt;
        const int64_t now = hos_now_ns(), was = lastt;
        if (now - was >= 10000000000LL && InterlockedCompareExchange64(&lastt, now, was) == was) sv_time_report();
    } else if (!run_solver(&units[SOLVER], c))
        units[SOLVER].translated(c);
    static volatile LONG64 last;
    if (probe_solver) {
        ps_tick(-1);
        const int64_t now = hos_now_ns(), was = last;
        if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) ps_report();
    }
}
HL_ANSWER(0x8177b2a0ULL, solver_probe_answer, solver_probe_on, "the contact solver's solveJacobians (a probe)")
HL_PROBE_HOOK(8177b2a0, "876a71bb9a7880cc,44e85d5d5495e07f", "8177b428~ 8177b480 8177b790~ 8177b9b0~ 8177b9c8~ 8177b9cc~ 8177b9d0>8177cbc8 8177baa0~ 8177bb40~ 8177be60~ 8177bee8~ 8177c4e0~ 8177c538~ 8177c978~ 8177cb60~ 8177cb94~ 8177cbc4~ 8177cbc8 8177cbd0~ 8177cec8~ 8177cee4~ 8177d218~ 8177d234~ 8177d484~ 8177d4a8~ 8177d4ac~ 8177d4b0~ 8177d568~ 8177d5d0~ 8177d9dc~ 8177db00~ 8177dba0~ 8177dbe4~ 8177dc80~ 8177dcc8~ 8177df98~ 8177e0e8~ 8177e3ec~ 8177e460~ 8177e4ec 8177e5a4~ 8177e5cc~ 8177e6ac 8177e728~ 8177e7a8~ 8177e7c4~ 8177e9e0~ 8177e9fc~ 8177ed40~ 8177eedc~ 8177db2c>8177dd64 8177dd64 8177e39c>8177e480 8177e480", 64);
HL_PROBE_HOOK(81785c60, "e9e107f973d9c931", "81786544~ 81786540~ 81787124~ 81786da4~ 8178717c~ 817871b4~ 8178720c~ 817864cc~ 81787ea0>81787ee4 81787d54~ 81787d40~ 81788080~ 8178844c~ 81788154~ 81788740~ 81788768~ 817888a0~ 81788900~ 81788aa8~ 81788af4~ 81788bc8~ 81789000~ 8178904c~ 81789080~ 817890e0~ 81788b64~ 81788bc4~ 81787bdc~ 81787a90~ 81789180~ 8178929c~ 817892b8~ 81787ee4 81787f60~ 817880dc~", 128);
HL_PROBED_HOOK(819aeae8, "83526d822cbe6d5e,e0a4f62c62b5bb74", "819aeb20", 192);
HL_PROBED_HOOK(819ae440, "b5b9453e1df3fbaa,a66dc4e41dafef44", "819ae4c0 819ae58c 819ae688 819ae7ac 819ae880 819ae898 819ae924", 224);
HL_PROBED_HOOK(8192f8a0, "eb56967de5a1d361,0442ed24249cc7ac", "8192f950 8192f9bc 8192f9ec 8192fa04 8192fb4c 8192fb54 8192fc60 8192fc68 8192fd04 8192fd5c 8192fdc0 8192fdc8 8192fe70 8192fe80 8192fef8 819300dc 81930150 8193026c 81930600 81930608 81930620 81930664 8193069c 819308d0 81930920 81930928 81930b10 81930b24 81930ccc 81930d80 81930e34 81930f28 81931008 81931084 81931094 819310bc 819310c4 81931100 81931120 819311a4 81931240", 256);
HL_PROBED_HOOK(81973300, "4d988872c879b428,87e675ec3663c329", "819738c0 81973950 81973a70 81973abc 81973adc 81973ae4 81974080 819740a8 81974214 81974218 8197421c 81974248 8197432c 81974560 819745d0 819745d8 81974600 819748e4 819749e8 819749f8 81974b48 81974bc0 81974c00 81974cd4 81974ce4 81974e80 81974f1c 81974f30 81975060 8197509c 81975178 81975240 819752ac 819752c8", 352);
HL_PROBED_HOOK(81775a00, "950b2c4bf506bd60", "81775a70 81775e64 81775ecc 81776198 81776260", 400);
HL_PROBED_HOOK(817738e0, "0a8b74796ae8823b", "81773c20 81773cb0 81773d2c 81773d70 81773d74 81773dd4 81773e40 81773efc 81773f30 81773f50 81773f58 81773f80 81774328 81774330 817743a0 81774460 81774494", 464);
HL_PROBED_HOOK(81779980, "71b603da7bd66c30", "81779b40 8177a188 8177a200 8177a240 8177a2e0 8177a9dc 8177a9e0 8177a9e4 8177a9f0 8177a9f4 8177ade0 8177af40", 528);
HL_PROBED_HOOK(8176a780, "54acdc1664ba357b", "8176a848 8176a980 8176aa00 8176ae64 8176af48 8176b3f8 8176b430 8176b484 8176b540 8176b620 8176b740 8176b7c8 8176b8e0 8176b900 8176baa0 8176baa4 8176bacc 8176bb2c 8176bba4 8176bc44 8176bcc8 8176bd20 8176bdc4 8176bdec 8176be20 8176be68 8176c1e8 8176c20c 8176c230 8176c328 8176c350 8176c3c8 8176c448 8176c84c 8176c920 8176c950", 592);
HL_PROBED_HOOK(8177fe40, "ca92a874e7712e50", "8177fed8 817800cc 81780160 817801c8 8178045c 817804fc 8178051c 81780534 817805b8 8178075c 81780800 81780850 81780ab4 81780b54 81780b74 81780b8c 81780bf8 81780d60 81780d98 81780e24 81780e5c 8178107c 8178111c 81781140 81781158 81781194 817813e4 81781660 817816a8 81781724 817817dc 81781800 817818e0 81781d88 81781dd0 8178206c 8178210c 8178211c 8178242c 81782444 81782498 817825cc 81782620 817826a0 8178275c 81782780 81782860", 656);
HL_PROBED_HOOK(81a012e0, "f43d26e4560e0b0c", "81a01374 81a013a0 81a01478", 720);
HL_PROBED_HOOK(81931760, "3803427963eb0127", "819317f4 81931964 8193196c 819319c0 81931c88 81931db4 81931dec 81931e44", 784);
HL_PROBED_HOOK(81931300, "efd8be02481ce445", "819313b4 819313c0 819313c4 81931580 819315d0 81931608 81931660", 848);
HL_PROBED_HOOK(81855ca0, "457f6259e9f14ca3", "81855d28 81855d30 81855ddc", 912);
HL_PROBED_HOOK(81775280, "f795bfed525ae166", "817753a0 81775540", 976);
HL_PROBED_HOOK(81782ca8, "aee5c3569188c401", "81782d30 81782d34 8178307c 817830b8", 1040);
HL_PROBED_HOOK(817893a0, "02272c7b3652f818", "817894a8 81789c4c 81789cc4 81789cd0 81789cd4 8178a1e8 8178a5cc 8178a88c 8178ab4c 8178aea0 8178aefc 8178af30 8178af84 8178b484 8178b87c 8178b9a4 8178bb20 8178bb38 8178bb3c 8178bcac 8178be64 8178bf34 8178c248 8178c540 8178c568 8178c6a4 8178c704 8178c8a0 8178c8ec 8178c960 8178c9d0 8178cfa0 8178d000 8178d040 8178d0a0 8178d154 8178d270 8178d28c", 1104);
HL_PROBED_HOOK(81785360, "57c77c80573049be", "817854b0 81785738 81785854 817858a0 81785900", 1168);
HL_PROBED_HOOK(8177f720, "6556234d4d897b42", "8177f7ec 8177f840 8177fce0", 1232);
HL_PROBED_HOOK(8037adc0, "e8c180fb186fe302", "8037ae84 8037b31c 8037b51c 8037b6a8 8037b838 8037b904", 1400);
HL_PROBED_HOOK(803798c0, "d5fd6de39ba986ef", "80379950", 1410);

/* ---- HL_MATH_PROBE_CLOTH=1: what Havok Cloth's collide and solve (0x81b5a3c0) is called with (a measurement) ----
   Gates on 0x81b5a3c0 and on 0x81b8c000 that only count and let the translation run: calls a second of each; the mode
   (w5) and the three flags (bit 0 of w1, w3, w4) by call; the particle count the candidate scan walks (the simulation
   data's +0x48: x2 +0x18 -> +0x48); the targets of its indirect calls through the global heap objects (the object at
   *0x84ca78c0: its vtable's +0 and +8; the object at *0x84cb8168: its vtable's +0x20). Logged every 10 s. For the
   physics map's runtime questions 1 to 4 (physics-loops.md 14.4). */
static volatile LONG64 pc_calls, pc_solver_calls, pc_combo[64], pc_count_sum, pc_count_max, pc_first_ns;
static volatile LONG pc_logged;
static void probe_report(void) {
    const int64_t now = hos_now_ns(), secs = (now - pc_first_ns) / 1000000000LL;
    char line[900];
    int n = snprintf(line, sizeof line, "hl math probe cloth: 0x81b5a3c0 %lld calls, 0x81b8c000 %lld calls in %lld s; "
                     "particles a call %.1f (max %lld); by (mode, w1, w3, w4):",
                     (long long)pc_calls, (long long)pc_solver_calls, (long long)secs,
                     pc_calls ? (double)pc_count_sum / pc_calls : 0.0, (long long)pc_count_max);
    for (int k = 0; k < 64 && n < (int)sizeof line - 40; k++)
        if (pc_combo[k]) n += snprintf(line + n, sizeof line - n, " (%d,%d,%d,%d) %lld", k >> 3, k >> 2 & 1, k >> 1 & 1, k & 1,
                                       (long long)pc_combo[k]);
    hos_log("%s", line);
    probe_heads_report();
}
static int run_probe_cloth(Ctx *c) {
    static int supported = -1;
    if (!probe_cloth) return 0;
    if (supported < 0) supported = hl_supported_build();
    if (!supported) return 0;
    if (!pc_first_ns) InterlockedCompareExchange64(&pc_first_ns, hos_now_ns(), 0);
    InterlockedIncrement64(&pc_calls);
    const uint32_t mode = (uint32_t)c->x[5];
    ph_call = InterlockedIncrement64(&ph_next);
    ph_mode = mode < 2 ? (int)mode : 2;
    const int key = ((mode < 7 ? (int)mode : 7) << 3) | (int)((c->x[1] & 1) << 2 | (c->x[3] & 1) << 1 | (c->x[4] & 1));
    InterlockedIncrement64(&pc_combo[key]);
    const int64_t n = (int32_t)G32(G64(c->x[2] + 0x18) + 0x48);
    InterlockedAdd64(&pc_count_sum, n);
    for (int64_t m = pc_count_max; n > m && InterlockedCompareExchange64(&pc_count_max, n, m) != m; m = pc_count_max) {}
    if (InterlockedIncrement(&pc_logged) == 1) {
        const uint64_t heap = G64(0x84ca78c0ULL), heap2 = G64(0x84cb8168ULL);
        hos_log("hl math probe cloth: indirect targets: *0x84ca78c0 = %#llx, its vtable +0 %#llx, +8 %#llx; *0x84cb8168 = %#llx, "
                "its vtable +0x20 %#llx",
                (unsigned long long)heap, (unsigned long long)(heap ? G64(G64(heap)) : 0),
                (unsigned long long)(heap ? G64(G64(heap) + 8) : 0), (unsigned long long)heap2,
                (unsigned long long)(heap2 ? G64(G64(heap2) + 0x20) : 0));
    }
    static volatile LONG64 last;
    const int64_t now = hos_now_ns(), was = last;
    if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) probe_report();
    return 0;
}
static int run_probe_solver(Ctx *c) {
    (void)c;
    if (probe_cloth) InterlockedIncrement64(&pc_solver_calls);
    return 0;
}

static int u2_on(void) {
    start();
    return units[U2].native_on || units[U2].check_on || time_on;
}
static void u2_answer(Ctx *A64_NOESC c) {
    if (!timed(&units[U2], c, run)) units[U2].translated(c);
}
HL_ANSWER(0x81a040bcULL, u2_answer, u2_on, "a body's world box from its oriented box")

HL_GATE(80ba6d80, "fc814e67d0dad1eb") { return timed(&units[AFFINE], c, run); }
HL_GATE(81746440, "851bc99bf31be697") { return timed(&units[U1], c, run); }
HL_GATE(800a8400, "42b7877d24ec9c57") { return timed(&units[SPHERE], c, run); }
HL_GATE(817d9d80, "fff55648d2f990a0") { return timed(&units[U3], c, run_body); }
HL_GATE(8182dc20, "34e889a38dac6751") { return timed(&units[SIL], c, run_sil); }
HL_GATE(8182d2c0, "f17e224529c19ed6") { return timed(&units[SUBINT], c, run_subint); }
HL_GATE(817036a0, "b55701fae919e72f") { return timed(&units[RELXF], c, run); }
HL_GATE(81c7f880, "19080c61db3e646a") { return timed(&units[BEND], c, run_bend); }
HL_GATE(81b5a3c0, "f96f0ef08f86608d") {
    run_probe_cloth(c);
    return run_collide(c);
}
HL_GATE(81b8c000, "fca024621d3048d8") {
    run_probe_solver(c);
    return run_solve(c);
}

/* ---- HL_MATH_TIME=1: the contact solver's callees timed whole (a measurement, physics-loops.md 19): gates that call the
   lifted function under the bypass and count its ticks ---- */
enum { CT_N = 9 };
static const uint64_t ct_addr[CT_N] = {0x81785c60ULL, 0x817893a0ULL, 0x81784840ULL, 0x81784a80ULL, 0x81784260ULL,
                                       0x81784460ULL, 0x81784620ULL, 0x8178413cULL, 0x81775920ULL};
static A64Fn ct_tr[CT_N];
static volatile LONG64 ct_t[CT_N][2];
static void ct_report(void) {
    for (int i = 0; i < CT_N; i++)
        if (ct_t[i][0])
            hos_log("hl math time: callee %#llx: %lld calls, %.0f ticks a call, %.1f M ticks", (unsigned long long)ct_addr[i],
                    (long long)ct_t[i][0], (double)ct_t[i][1] / ct_t[i][0], ct_t[i][1] / 1e6);
}
static int callee_timer(int i, Ctx *c) {
    if (!time_on || bypass) return 0;
    if (!ct_tr[i]) ct_tr[i] = hl_translated(ct_addr[i]);
    if (!ct_tr[i]) return 0;
    const uint64_t t0 = __builtin_ia32_rdtsc();
    bypass = 1;
    ct_tr[i](c);
    bypass = 0;
    const uint64_t t1 = __builtin_ia32_rdtsc();
    InterlockedIncrement64(&ct_t[i][0]);
    InterlockedAdd64(&ct_t[i][1], (LONG64)(t1 - t0));
    return 1;
}
HL_GATE(81785c60, "e9e107f973d9c931") { return callee_timer(0, c); }
HL_GATE(817893a0, "02272c7b3652f818") { return callee_timer(1, c); }
HL_GATE(81784840, "854ab60d7c5c29a0") { return callee_timer(2, c); }
HL_GATE(81784a80, "173937463fcd2b28") { return callee_timer(3, c); }
HL_GATE(81784260, "42c2313aace9eee2") { return callee_timer(4, c); }
HL_GATE(81784460, "2d9d0419711bbcde") { return callee_timer(5, c); }
HL_GATE(81784620, "28594c4ff4e333c2") { return callee_timer(6, c); }
HL_GATE(8178413c, "256912e95a61b6bd") { return callee_timer(7, c); }
HL_GATE(81775920, "afcad463c0f949a0") { return callee_timer(8, c); }
/* ---- HL_MATH_TIME=1: the cloth step's functions timed whole (a measurement, game-cpu.md "sixth session"): gates that call the
   lifted function and count its ticks, inclusive of what it calls, by the root that runs it (0x8016b320: the player's world;
   0x80166100: the other worlds). A function already running under its own timer on the thread is not timed again. ---- */
enum { CL_N = 21 };
static const uint64_t cl_addr[CL_N] = {0x8016b320ULL, 0x80166100ULL, 0x8016b620ULL, 0x81b47080ULL, 0x81b56de0ULL, 0x81b58720ULL,
                                       0x81b57a80ULL, 0x81c66a60ULL, 0x8003d320ULL, 0x8003dac0ULL, 0x80168320ULL, 0x80162aa0ULL,
                                       0x81db9a40ULL, 0x81cdff40ULL, 0x81b3a558ULL, 0x85751760ULL, 0x81c1a240ULL, 0x81b574bcULL, 0x81cdefa0ULL, 0x81b56000ULL, 0x80ab8e00ULL};
static A64Fn cl_tr[CL_N];
static volatile LONG64 cl_t[3][CL_N][2];   /* [root: none, 0x8016b320, 0x80166100][function][calls, ticks] */
static volatile LONG64 cl_first_ns;
static _Thread_local unsigned cl_busy;     /* bit i: function i runs on this thread under its timer */
static _Thread_local int cl_root;
static void cl_report(void) {
    const double secs = cl_first_ns ? (double)(hos_now_ns() - cl_first_ns) / 1e9 : 1.0;
    static const char *const rn[3] = {"no root", "0x8016b320", "0x80166100"};
    for (int r = 0; r < 3; r++)
        for (int i = 0; i < CL_N; i++)
            if (cl_t[r][i][0])
                hos_log("hl math time: cloth %s: %#llx: %lld calls (%.0f a second), %.0f ticks a call, %.2f M ticks a second", rn[r],
                        (unsigned long long)cl_addr[i], (long long)cl_t[r][i][0], cl_t[r][i][0] / secs,
                        (double)cl_t[r][i][1] / cl_t[r][i][0], cl_t[r][i][1] / secs / 1e6);
}
static int cl_timer(int i, Ctx *c) {
    if (!time_on || (cl_busy >> i & 1)) return 0;
    if (!cl_tr[i]) cl_tr[i] = hl_translated(cl_addr[i]);
    if (!cl_tr[i]) return 0;
    if (!cl_first_ns) InterlockedCompareExchange64(&cl_first_ns, hos_now_ns(), 0);
    const int prev = cl_root, mine = i == 0 ? 1 : i == 1 ? 2 : 0;
    if (mine) cl_root = mine;
    cl_busy |= 1u << i;
    const uint64_t t0 = __builtin_ia32_rdtsc();
    cl_tr[i](c);
    const uint64_t t1 = __builtin_ia32_rdtsc();
    cl_busy &= ~(1u << i);
    InterlockedIncrement64(&cl_t[cl_root][i][0]);
    InterlockedAdd64(&cl_t[cl_root][i][1], (LONG64)(t1 - t0));
    cl_root = prev;
    return 1;
}
HL_GATE(8016b320, "ae4e1f9631edfc5b") { return cl_timer(0, c); }
HL_GATE(80166100, "9936120bfbe65718") { return cl_timer(1, c); }
HL_GATE(8016b620, "8a0c12fdbb0cdc49") { return cl_timer(2, c); }
int hl_cloth60_hold(Ctx *c);   /* (hl_high_fps.c: HOS_FPS_CLOTH_60) */
int hl_cloth60_on(void);
HL_GATE(81b47080, "8b45135399d3b829") { if (hl_cloth60_hold(c)) return 1; return cl_timer(3, c); }
HL_GATE(81b56de0, "e1b6135bb72f7b0c") { return cl_timer(4, c); }
HL_GATE(81b58720, "12e66e99c3bb935c") { return cl_timer(5, c); }
HL_GATE(81b57a80, "7d4cf7b51619ea91") { return cl_timer(6, c); }
HL_GATE(81c66a60, "94f14ccef66b41fc") { return cl_timer(7, c); }
HL_GATE(8003d320, "99cd5cd5df050290") { return cl_timer(8, c); }
HL_GATE(8003dac0, "71fc7e13c22860ec") { return cl_timer(9, c); }
HL_GATE(80168320, "490bee0648016b49") { return cl_timer(10, c); }
HL_GATE(80162aa0, "1da772215b3ca0c3") { return cl_timer(11, c); }
HL_GATE(81db9a40, "49dd9a819cf8cc8a") { return cl_timer(12, c); }
/* ---- skin: 0x81cdff40, the skinning step's matrix kernel (physics-loops.md 39) ----
   x0 the post matrix (64 bytes), x1 the palette (64-byte matrices), x2 the 16-bit palette indices, x3 the matrices to skin
   (64 bytes each), w4 the count (bits 4 .. 19 the groups of 16, bits 0 .. 3 the rest), x5 the output (64 bytes a matrix). Each
   output is its matrix times the palette matrix its index names, times the post matrix. The function ends with the callee-saved
   d8 .. d15 restored from its frame (their upper halves come back zero) and leaves the rest of its registers as scratch; the
   native answer sets those halves and the cumulative inexact flag. Declined before anything is written for an FPCR with a
   bit but FZ, a count of zero, buffers overlapping in a way the guest's order would show, a value outside the fast path's
   rules; the translation then runs. The check runs the native kernel, puts the input back, runs the translation and compares
   the output matrices and the FPSR. HL_MATH_TIME: calls and ticks by count (skn_h, below). */
static volatile LONG64 skn_decl[3];   /* [fpcr or count, overlap, value] */
static volatile LONG64 skn_h[2][8][3];   /* HL_MATH_TIME: by matrix count (1-3, 4-7, 8-15, 16-31, 32-63, 64-127, 128-255, 256+), [native, translated][calls, ticks, matrices] */
static int skn_bucket(int64_t n) { return n < 4 ? 0 : n < 8 ? 1 : n < 16 ? 2 : n < 32 ? 3 : n < 64 ? 4 : n < 128 ? 5 : n < 256 ? 6 : 7; }
static void skn_report(void) {
    static const char *const nm[8] = {"1-3", "4-7", "8-15", "16-31", "32-63", "64-127", "128-255", "256+"};
    for (int k = 0; k < 2; k++)
        for (int h = 0; h < 8; h++)
            if (skn_h[k][h][0])
                hos_log("hl math time: 0x81cdff40 %s, %s matrices: %lld calls, %.0f ticks a call, %.1f matrices a call, %.2f M ticks", k ? "translated" : "native",
                        nm[h], (long long)skn_h[k][h][0], (double)skn_h[k][h][1] / skn_h[k][h][0], (double)skn_h[k][h][2] / skn_h[k][h][0], skn_h[k][h][1] / 1e6);
    if (skn_decl[0] + skn_decl[1] + skn_decl[2])
        hos_log("hl math: skin: declined: fpcr or count %lld, overlap %lld, value %lld", (long long)skn_decl[0], (long long)skn_decl[1], (long long)skn_decl[2]);
}
/* (the first declines for a value, said in words: which input, if an input, else "a result"; diagnostics only) */
static void skn_why(const Ctx *c, int32_t n, int fz) {
    static volatile LONG seen;
    if (InterlockedIncrement(&seen) > 8) return;
    const uint32_t *in = (const uint32_t *)GP(c->x[3]), *pal = (const uint32_t *)GP(c->x[1]), *post = (const uint32_t *)GP(c->x[0]);
    const uint16_t *ix = (const uint16_t *)GP(c->x[2]);
    const char *nm[3] = {"matrix", "palette", "post"};
    for (int k = -1; k < n; k++)
        for (int w = 0; w < 3; w++) {
            if (k < 0 && w < 2) continue;
            if (k >= 0 && w == 2) continue;
            const uint32_t *m = k < 0 ? post : w == 0 ? in + 16 * (size_t)k : pal + 16 * (size_t)ix[k];
            for (int j = 0; j < 16; j++) {
                const uint32_t e = (m[j] >> 23) & 0xff, f = m[j] & 0x7fffff;
                if (e == 0xff || (fz && e == 0 && f)) {
                    hos_log("hl math: skin: a value declined: %s of entry %d (palette index %d), lane %d of row %d: %08x (%s), %d entries, fz %d", nm[w], k, k < 0 ? -1 : (int)ix[k], j & 3, j >> 2, (unsigned)m[j],
                            e == 0xff ? (f ? "NaN" : "infinity") : "subnormal", (int)n, fz);
                    return;
                }
            }
        }
    hos_log("hl math: skin: a value declined: no input is non-finite or subnormal (a result outside the rules), %d entries, fz %d, first matrix %08x %08x %08x %08x / %08x %08x %08x %08x, palette %08x %08x %08x %08x",
            (int)n, fz, (unsigned)in[0], (unsigned)in[1], (unsigned)in[2], (unsigned)in[3], (unsigned)in[12], (unsigned)in[13], (unsigned)in[14], (unsigned)in[15],
            (unsigned)pal[16 * (size_t)ix[0]], (unsigned)pal[16 * (size_t)ix[0] + 1], (unsigned)pal[16 * (size_t)ix[0] + 2], (unsigned)pal[16 * (size_t)ix[0] + 3]);
}
static int run_skin(Unit *u, Ctx *c) {
    if (bypass) return 0;
    if (started != 1) start();
    if (skin_off) return 0;
    if (log_on || u->check_on) {
        InterlockedIncrement64(&u->calls);
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
        report(0);
    }
    const uint32_t w4 = (uint32_t)c->x[4];
    const int32_t n = (int32_t)(((w4 >> 4) & 0xffff) * 16 + (w4 & 0xf));
    if ((c->fpcr & ~FPCR_FZ) || n <= 0) {
        InterlockedIncrement64(&skn_decl[0]);
        return 0;
    }
    const int fz = (c->fpcr & FPCR_FZ) != 0;
    void *const out = GP(c->x[5]);
    static _Thread_local uint8_t *snap, *mine;
    static _Thread_local size_t cap;
    const size_t bytes = 64 * (size_t)n;
    if (u->check_on) {
        if (bytes > cap) {
            free(snap), free(mine);
            snap = (uint8_t *)malloc(bytes);
            mine = (uint8_t *)malloc(bytes);
            cap = snap && mine ? bytes : 0;
            if (!cap) return 0;
        }
        memcpy(snap, GP(c->x[3]), bytes);
    }
    const int why = hl_math_skin(n, GP(c->x[2]), GP(c->x[3]), GP(c->x[1]), GP(c->x[0]), out, fz);
    if (why) {
        InterlockedIncrement64(&u->declined_inputs);
        InterlockedIncrement64(&skn_decl[why == 1 ? 1 : 2]);
        if (why == 2) skn_why(c, n, fz);
        return 0;
    }
    HOS_WRITTEN(out, bytes);
    for (int k = 8; k < 16; k++) c->vreg[k][1] = 0;
    if (!u->check_on) {
        c->fpsr |= FPSR_IXC;
        if (log_on) InterlockedIncrement64(&u->answered);
        return 1;
    }
    memcpy(mine, out, bytes);
    memcpy(GP(c->x[3]), snap, bytes);   /* (the input put back: the call may have been in place) */
    const uint64_t fpsr = c->fpsr | FPSR_IXC;
    bypass = 1;
    u->translated(c);
    bypass = 0;
    InterlockedIncrement64(&u->compared);
    if ((c->fpsr | FPSR_IXC) != fpsr) InterlockedIncrement64(&u->fpsr_differs);
    if (memcmp(out, mine, bytes)) {
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&u->logged) <= LOG_FIRST) {
            size_t k = 0;
            while (k < bytes && ((const uint8_t *)out)[k] == mine[k]) k++;
            const size_t m = k & ~(size_t)15;
            char a[64], b[64], d[64];
            hex(a, sizeof a, (const uint8_t *)out + m, 16);
            hex(b, sizeof b, mine + m, 16);
            hex(d, sizeof d, snap + (k & ~(size_t)63), 16);
            hos_log("hl math: skin MISMATCH matrix %d of %d, row %d, fpcr %#llx: translated %s / native %s; input row 0 %s", (int)(k / 64), (int)n,
                    (int)((k & 63) / 16), (unsigned long long)c->fpcr, a, b, d);
        }
    }
    return 1;
}
static A64Fn skn_tr;
static int skin_gate(Ctx *c) {
    Unit *u = &units[SKIN];
    if (bypass) return 0;
    const int on = u->native_on || u->check_on;
    if (!time_on) return on ? run_skin(u, c) : 0;
    const uint32_t w4 = (uint32_t)c->x[4];
    const int64_t n = (int64_t)(((w4 >> 4) & 0xffff) * 16 + (w4 & 0xf));
    const uint64_t t0 = __builtin_ia32_rdtsc();
    int side = 0;
    if (!(on && run_skin(u, c))) {
        side = 1;
        if (!cl_timer(13, c)) {
            if (!skn_tr) skn_tr = hl_translated(0x81cdff40ULL);
            if (!skn_tr) return 0;
            bypass = 1;
            skn_tr(c);
            bypass = 0;
        }
    }
    const int64_t dt = (int64_t)(__builtin_ia32_rdtsc() - t0);
    const int hb = skn_bucket(n);
    InterlockedIncrement64(&skn_h[side][hb][0]);
    InterlockedAdd64(&skn_h[side][hb][1], dt);
    InterlockedAdd64(&skn_h[side][hb][2], n);
    return 1;
}
HL_GATE(81cdff40, "c379705ef009e6fa") { return skin_gate(c); }
HL_GATE(81b3a558, "22d464ce57f109b0") { return cl_timer(14, c); }
/* ---- sinf: 0x85751760, the game's libm single-precision sine (physics-loops.md 38) ----
   s0 the argument, the answer in s0 (v0 = {answer, 0, 0, 0}); d8 and d9 are saved and restored by the function (their upper
   halves come back zero), everything else it touches is a caller-saved register. The guest's fast paths (|y| below 120; the
   tiny arguments it returns as they are) are answered; the rest (large arguments, NaN, infinity, a denormal, a subnormal
   answer) is declined before anything is written and the translation runs. The check runs both and compares v0, the upper
   halves of v8 and v9 and the FPSR (IXC aside: the translation raises it on an inexact narrowing, the check ORs it in). */
#define SINF_TAB 0x85c7f930ULL   /* (232 bytes of the module's data: the two coefficient sets and the reduction constants) */
static int run_sinf(Unit *u, Ctx *c) {
    if (bypass) return 0;
    if (started != 1) start();
    if (!u->native_on && !u->check_on) return 0;
    if (sinf_off) return 0;
    if (log_on) {
        InterlockedIncrement64(&u->calls);
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) atexit(report_at_exit);
        report(0);
    }
    if (c->fpcr & ~FPCR_FZ) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    float y, r = 0;
    int inexact = 0;
    memcpy(&y, &c->vreg[0][0], 4);
    uint32_t yb;
    memcpy(&yb, &y, 4);
    const int k = hl_math_sinf(GP(SINF_TAB), y, &r, &inexact);
    if (!k) {
        InterlockedIncrement64(&u->declined_inputs);
        return 0;
    }
    uint32_t rb;
    memcpy(&rb, &r, 4);
    if (u->check_on) {
        const uint64_t v0a = c->vreg[0][0], v0b = c->vreg[0][1], fpsr0 = c->fpsr, v8 = c->vreg[8][0], v9 = c->vreg[9][0];
        bypass = 1;
        u->translated(c);
        bypass = 0;
        InterlockedIncrement64(&u->compared);
        const uint64_t want0 = k == 1 ? (uint64_t)rb : v0a, want1 = k == 1 ? 0 : v0b;
        if (c->vreg[0][0] != want0 || c->vreg[0][1] != want1 || c->vreg[8][1] != 0 || c->vreg[9][1] != 0 || c->vreg[8][0] != v8 ||
            c->vreg[9][0] != v9) {
            InterlockedIncrement64(&u->mismatches);
            if (InterlockedIncrement(&u->logged) <= LOG_FIRST)
                hos_log("hl math: sinf MISMATCH y %08x: translated v0 %016llx %016llx native %016llx %016llx", yb,
                        (unsigned long long)c->vreg[0][0], (unsigned long long)c->vreg[0][1], (unsigned long long)want0, (unsigned long long)want1);
        }
        const uint64_t fw = fpsr0 | (inexact && k == 1 ? FPSR_IXC : 0);
        if ((c->fpsr | FPSR_IXC) != (fw | FPSR_IXC)) InterlockedIncrement64(&u->fpsr_differs);
        return 1;
    }
    if (k == 1) {
        c->vreg[0][0] = rb;
        c->vreg[0][1] = 0;
        if (inexact) c->fpsr |= FPSR_IXC;
    }
    c->vreg[8][1] = 0;
    c->vreg[9][1] = 0;
    InterlockedIncrement64(&u->answered);
    return 1;
}
HL_GATE(85751760, "336f164ea0805865") {
    if (units[SINF].native_on || units[SINF].check_on) return timed(&units[SINF], c, run_sinf);
    return cl_timer(15, c);
}
HL_GATE(81c1a240, "dab1235b0bb71989") { return cl_timer(16, c); }
HL_GATE(81b574bc, "67ce9007e33f5a2e") { return cl_timer(17, c); }
HL_GATE(81cdefa0, "9d6b409a64d3ea63") { return cl_timer(18, c); }
HL_GATE(81b56000, "dfcd61aa21a2630d") { return cl_timer(19, c); }
HL_GATE(80ab8e00, "69a6f264021f0e4c") { return cl_timer(20, c); }
/* (the probe's and the collide unit's gates: 0x81b5a3c0 also for HL_MATH_PROBE_CLOTH, 0x81b8c000 for the probe, the
   collide check's capture and HL_MATH_TIME) */
static void gates_extra(void) {
    if (probe_cloth || units[COLLIDE1].native_on || units[COLLIDE1].check_on) hl_gate_on_81b5a3c0 = 1;
    hl_gate_on_81b8c000 = probe_cloth || units[COLLIDE].check_on || time_on || units[CAPSULE].native_on || units[CAPSULE].check_on;
    hl_gate_on_8016b320 = hl_gate_on_80166100 = hl_gate_on_8016b620 = hl_gate_on_81b56de0 = time_on;
    hl_gate_on_81b47080 = time_on || hl_cloth60_on();   /* (HOS_FPS_CLOTH_60 holds the solve job: hl_high_fps.c) */
    hl_gate_on_81b58720 = hl_gate_on_81b57a80 = hl_gate_on_81c66a60 = hl_gate_on_8003d320 = hl_gate_on_8003dac0 = time_on;
    hl_gate_on_80168320 = hl_gate_on_80162aa0 = hl_gate_on_81db9a40 = hl_gate_on_81b3a558 = time_on;
    hl_gate_on_81cdff40 = time_on || units[SKIN].native_on || units[SKIN].check_on;
    hl_gate_on_85751760 = time_on || units[SINF].native_on || units[SINF].check_on;
    hl_gate_on_81c1a240 = hl_gate_on_81b574bc = time_on;
    hl_gate_on_81785c60 = hl_gate_on_817893a0 = hl_gate_on_81784840 = hl_gate_on_81784a80 = time_on;
    hl_gate_on_81784260 = hl_gate_on_81784460 = hl_gate_on_81784620 = hl_gate_on_8178413c = hl_gate_on_81775920 = time_on;
}
HL_GATE(81b38800, "aa5fe1163300bd2c") { return timed(&units[CLOTHBOX], c, run_clothbox); }
HL_GATE(81c7bd00, "f1d6033f419bd56d") { return timed(&units[RANGE], c, run_range); }

/* (reached through a thunk that tail-calls it directly, f_81743538, and not through the answer table: a gate) */
HL_GATE(817472e0, "94e7125010797ae2") { return timed(&units[SUPPORT], c, run); }
HL_PROBE_HOOK(808226e0, "d351ad65c2d032f5", "80822b6c>80823864 80823864", 2000);
