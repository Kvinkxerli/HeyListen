// Copyright (C) 2026 Sacrappy

// HeyListen native engine: the C surface (hl/c/hl_math.h) over the math kernels, reading the guest's structures in place
// through hl/bridge/MathBridge.h.
#include "hl/c/hl_math.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "hl/bridge/MathBridge.h"
#include "hl/math/Bounds.h"
#include "hl/math/Capsule.h"
#include "hl/math/OccRaster.h"
#include "hl/math/Cloth.h"
#include "hl/math/Collide1.h"
#include "hl/math/Deact.h"
#include "hl/math/Exact.h"
#include "hl/math/MotionStep.h"
#include "hl/math/Sinf.h"
#include "hl/math/Skin.h"
#include "hl/math/Solver.h"
#include "hl/math/SubStep.h"
#include "hl/math/Support.h"

using namespace hl;

namespace {
int written(bool ok, const math::Box& box, void* out) {
    if (ok) std::memcpy(out, &box, sizeof box);
    return ok;
}
}   // namespace

extern "C" int hl_math_vertex_set_box(const void* array, const void* xf, const void* start, void* out) {
    const auto* a = static_cast<const bridge::HavokRelArray*>(array);
    const int32_t n = a->count;
    // (an offset of 0 means no array: the guest then walks from address 0, so only a count of 0 is answered)
    if (a->offset == 0 && n != 0) return 0;
    const auto* v = reinterpret_cast<const float*>(static_cast<const uint8_t*>(array) + a->offset);
    math::Box box;
    return written(math::vertex_set_box(v, n, *static_cast<const math::PreciseTransform*>(xf),
                                        static_cast<const float*>(start), box), box, out);
}

extern "C" int hl_math_oriented_box_box(const void* body, const void* xf, const void* bias, void* out) {
    const auto* b = static_cast<const bridge::HavokBodyBox*>(body);
    math::Box box;
    return written(math::oriented_box_box(*static_cast<const math::PreciseTransform*>(xf), b->frame, b->convex_radius,
                                          static_cast<const bridge::HavokBoxBias*>(bias)->bias, box), box, out);
}

extern "C" int hl_math_model_sphere(const hl_guest_host* host, uint64_t bounds, uint64_t holder, uint64_t sp, void* out) {
    auto at = [host](uint64_t guest) { return host->ptr(host->user, guest); };
    const auto* b = static_cast<const bridge::ModelBounds*>(at(bounds));
    if (!b->sphere_out) return 0;
    const auto* d = static_cast<const bridge::ModelBoundsDesc*>(at(b->desc));
    const auto* palette = static_cast<const float(*)[4][4]>(at(static_cast<const bridge::BonePalette*>(at(holder))->matrices));
    const auto* spheres = static_cast<const float(*)[4]>(at(d->spheres));
    const uint16_t* bone = d->multi ? static_cast<const uint16_t*>(at(d->bones)) : &d->bone;
    const int n = d->multi && d->count >= 2 ? d->count : 1;
    math::SphereRecord rec;
    std::memcpy(&rec, out, sizeof rec);
    const auto* stale = static_cast<const uint8_t*>(at(sp - bridge::kSphereStaleBelowSp));
    if (!math::model_sphere(spheres, bone, n, palette, stale, rec)) return 0;
    std::memcpy(out, &rec, sizeof rec);
    return 1;
}

namespace {
volatile int body_scalar_on = 0;
}
extern "C" int hl_math_deact(const hl_guest_host* host, const hl_math_deact_args* a, hl_math_deact_plan* plan) {
    auto at = [host](uint64_t guest) { return static_cast<const uint8_t*>(host->ptr(host->user, guest)); };
    math::DeactIn in;
    std::memcpy(in.rec, at(a->rec), 16);
    const uint8_t* m = at(a->motion);
    std::memcpy(in.m0, m, 16);
    std::memcpy(in.pos, m + 16, 24);
    std::memcpy(in.m40, m + 40, 16);
    std::memcpy(in.m48, m + 48, 16);
    const uint8_t* p = at(a->params);
    std::memcpy(&in.p4, p + 4, 4);
    std::memcpy(&in.p8, p + 8, 4);
    std::memcpy(&in.p12, p + 12, 4);
    std::memcpy(&in.p16, p + 16, 2);
    std::memcpy(&in.p18, p + 18, 2);
    in.p20 = p[20], in.p21 = p[21], in.p22 = p[22], in.p23 = p[23], in.p24 = p[24];
    std::memcpy(in.prev, at(a->prev), 16);
    std::memcpy(in.sq, at(a->sq), 8);
    const uint8_t* g = at(a->global);
    std::memcpy(in.g96, g + 96, 8);
    std::memcpy(in.g336, g + 336, 8);
    // the guest's constant index vector, and the two function-local statics (a guard byte and a value, each reached through
    // a pointer in the module's table); read where the guest reads them, never held here
    static const uint64_t kIndex = 0x83e41000ull + 416, kStatics = 0x84cc1000ull;
    std::memcpy(in.idx, at(kIndex), 16);
    auto stat = [&](uint64_t guard_slot, uint64_t value_slot, float out_v[2]) {
        uint64_t ga, va;
        std::memcpy(&ga, at(kStatics + guard_slot), 8);
        std::memcpy(&va, at(kStatics + value_slot), 8);
        if (!ga || !va || !(*at(ga) & 1)) return false;
        std::memcpy(out_v, at(va), 8);
        return true;
    };
    in.guard1 = stat(792, 800, in.c1);
    in.guard2 = stat(808, 816, in.c2);
    math::DeactOut out;
    math::DeactDecline why;
    const bool ok = a->scalar ? math::deact_check_twin(in, out, why) : math::deact_check(in, out, why);
    if (!ok) {
        plan->decline = (int)why;
        return 0;
    }
    std::memcpy(plan->rec, out.rec, 16);
    plan->stored = out.stored;
    plan->result = out.result;
    plan->decline = 0;
    return 1;
}

extern "C" void hl_math_set_body_scalar(int on) { body_scalar_on = on; }

extern "C" int hl_math_body_box(const hl_guest_host* host, const hl_math_body_args* a, hl_math_body_plan* plan) {
    auto at = [host](uint64_t guest) { return host->ptr(host->user, guest); };
    auto u64 = [&](uint64_t guest) { uint64_t v; std::memcpy(&v, at(guest), 8); return v; };
    auto u32 = [&](uint64_t guest) { uint32_t v; std::memcpy(&v, at(guest), 4); return v; };
    math::BodyUpdateIn in;
    std::memcpy(&in.body, at(a->body), sizeof in.body);
    const auto* m = static_cast<const bridge::HavokMotion*>(at(a->motion));
    std::memcpy(in.m48, m->f48, 8);
    std::memcpy(in.m64, m->f64, 8);
    in.m80 = m->f80;
    std::memcpy(in.m96, m->f96, 8);
    std::memcpy(in.m104, m->f104, 8);
    std::memcpy(in.m120, m->f120, 8);
    const auto* r = static_cast<const bridge::HavokSolverRecord*>(at(a->record));
    in.r76 = r->f76;
    in.r32 = r->flags;
    std::memcpy(in.prev, at(a->prev), sizeof in.prev);
    const auto* s = static_cast<const bridge::HavokMotionState*>(at(a->state));
    std::memcpy(in.orient, s->orient, sizeof in.orient);
    std::memcpy(in.com, s->com, sizeof in.com);
    std::memcpy(in.s40, s->f40, sizeof in.s40);
    const auto* g = static_cast<const bridge::HavokPhysicsGlobals*>(at(a->global));
    std::memcpy(in.g80, g->f80, 16);
    std::memcpy(in.g96, g->f96, 8);
    in.g96_2 = g->f96[2];
    std::memcpy(in.g336, g->f336, 8);
    std::memcpy(in.g512, g->f512, 8);
    std::memcpy(in.g640, g->f640, 8);
    std::memcpy(in.g1008, g->f1008, 8);
    std::memcpy(in.g1024, g->f1024, 8);
    std::memcpy(in.g1040, g->f1040, 8);
    in.swept_on = a->swept != 0 && (r->flags & 0x20000) != 0;
    if (in.swept_on) {   // (the guest's six constant index vectors, read where the guest reads them)
        static const uint64_t kTables[6] = {0x83e40000ull + 1488, 0x83e41000ull + 304, 0x83e40000ull + 2512,
                                            0x83e40000ull + 32,   0x83e40000ull + 304, 0x83e41000ull + 416};
        for (int i = 0; i < 6; i++) std::memcpy(in.swept_tbl[i], at(kTables[i]), 16);
        static bool dumped = false;   // (HL_MATH_SWEPT_DUMP=<file>: the six vectors once into a local file, for the fuzz test)
        if (!dumped) {
            dumped = true;
            if (const char* path = std::getenv("HL_MATH_SWEPT_DUMP")) {
                if (std::FILE* f = std::fopen(path, "wb")) {
                    std::fwrite(in.swept_tbl, 1, sizeof in.swept_tbl, f);
                    std::fclose(f);
                }
            }
        }
    }
    in.shape_kind = a->shape_kind;
    in.vertices = nullptr;
    in.vertex_count = 0;
    in.box_frame = nullptr;
    in.vertex_start = static_cast<const float*>(at(a->start));
    const uint64_t shape = in.body.shape;
    if (!(in.body.flags140 & 8) && a->shape_kind) {
        const auto* sh = static_cast<const bridge::HavokShape*>(at(shape));
        if (a->shape_kind == 3) {   // (the segment's two vertices are read whatever the array's count)
            if (sh->vertices.offset == 0) {
                plan->decline = (int)math::BodyDecline::shape;
                return 0;
            }
            in.vertices = static_cast<const float*>(at(shape + 56 + (int64_t)sh->vertices.offset));
            in.convex_radius = sh->radius;
        } else if (a->shape_kind == 1) {
            // (an offset of 0 means no array: only a count of 0 is answered, as hl_math_vertex_set_box)
            if (sh->vertices.offset == 0 && sh->vertices.count != 0) {
                plan->decline = (int)math::BodyDecline::shape;
                return 0;
            }
            in.vertices = static_cast<const float*>(at(shape + 56 + (int64_t)sh->vertices.offset));
            in.vertex_count = sh->vertices.count;
            in.convex_radius = sh->radius;
            in.radius_scale = sh->radius_scale;
        } else if (a->shape_kind == 4) {   // (0x81a011b0: the table entry at (shape + 104) + the 64-bit offset stored there + 128 * int32 (shape + 120))
            const uint64_t entry = shape + 104 + u64(shape + 104) + (uint64_t)((int64_t)(int32_t)u32(shape + 120) << 7);
            std::memcpy(in.table_entry, at(entry), sizeof in.table_entry);
        } else if (a->shape_kind == 5) {   // (0x818556f0)
            std::memcpy(in.shape120, at(shape + 120), sizeof in.shape120);
            std::memcpy(&in.shape118, at(shape + 118), 2);
        } else {
            const auto* bb = static_cast<const bridge::HavokBodyBox*>(at(shape));
            in.box_frame = &bb->frame[0][0];
            in.box_radius = bb->convex_radius;
        }
    }
    // the streams
    uint64_t block1 = 0, block2 = 0;
    in.has_ctx = a->ctx != 0;
    in.has_stream2 = in.same_block = false;
    in.header1 = in.header2 = 0;
    if (in.has_ctx) {
        const auto* t = static_cast<const bridge::HavokThreadStreams*>(at(a->ctx));
        block1 = t->block1;
        in.header1 = u32(block1);
        const int64_t index = (int8_t)*static_cast<const uint8_t*>(at(t->index_holder + bridge::kStreamIndexAt));
        if (index != -1 && t->entries) {
            const uint64_t writer = u64(t->entries + (uint64_t)(int64_t)(int32_t)((int32_t)index * (int32_t)bridge::kStreamEntrySize)
                                        + bridge::kStreamEntryWriter);
            block2 = u64(writer);
            in.has_stream2 = true;
            in.header2 = u32(block2);
            in.same_block = block2 == block1;
        }
    }
    math::BodyUpdateOut out;
    math::BodyDecline why = math::BodyDecline::none;
    if (!(body_scalar_on ? math::body_box_update_scalar(in, out, why) : math::body_box_update(in, out, why))) {
        plan->decline = (int)why;
        return 0;
    }
    std::memcpy(plan->body, &out.body, sizeof plan->body);
    std::memcpy(plan->written, out.written, sizeof plan->written);
    plan->appends = 0;
    plan->decline = 0;
    auto add = [&](uint64_t block, const math::BodyAppend& x) {
        hl_math_body_append& d = plan->add[plan->appends++];
        d.block = block;
        d.at = x.at;
        d.header = x.header;
        d.len = x.len;
        std::memcpy(d.rec, x.rec, sizeof d.rec);
    };
    if (out.append1) add(block1, out.add1);
    if (out.append2) add(block2, out.add2);
    return 1;
}

namespace {
math::MotionStepIn motion_in(const void* motion, const void* a, const void* b, const void* data, const void* global) {
    const auto* va = static_cast<const bridge::HavokSolverVelocity*>(a);
    const auto* vb = static_cast<const bridge::HavokSolverVelocity*>(b);
    const auto* d = static_cast<const bridge::HavokSolverStepData*>(data);
    const auto* g = static_cast<const bridge::HavokPhysicsGlobals*>(global);
    math::MotionStepIn in;
    std::memcpy(in.motion, motion, sizeof in.motion);
    std::memcpy(in.a, va->f, sizeof in.a);
    std::memcpy(in.b, vb->f, sizeof in.b);
    std::memcpy(&in.a24, static_cast<const uint8_t*>(a) + bridge::kSolverVelocityWord, 8);
    in.max_w = vb->max_w;
    in.max_v = vb->max_v;
    in.b28 = vb->flags;
    in.d32 = d->f32;
    std::memcpy(in.d96, d->f96, 8);
    std::memcpy(in.d104, d->f104, 8);
    in.d136 = d->f136;
    std::memcpy(in.d144, d->f144, 8);
    std::memcpy(in.q0, d->q0, 16);
    std::memcpy(in.q1, d->q1, 16);
    std::memcpy(in.g50, g->f80, 8);
    std::memcpy(in.c, g->f96, 16);
    std::memcpy(in.h, g->f336, 8);
    std::memcpy(in.c1, g->f1008, 8);
    std::memcpy(in.c2, g->f1024, 8);
    std::memcpy(in.c3, g->f1040, 8);
    return in;
}
void planned(const math::MotionStepOut& out, hl_math_motion_plan* plan) {
    std::memcpy(plan->motion, out.motion, sizeof plan->motion);
    plan->clamp_v = out.clamp_v;
    plan->clamp_w = out.clamp_w;
    plan->n_path = out.n_path;
    plan->moving = out.moving;
    plan->body_flag = out.body_flag;
    plan->still_record = out.still_record;
    std::memcpy(plan->cell_pos, out.cell_pos, sizeof plan->cell_pos);
    std::memcpy(plan->acc, out.acc, sizeof plan->acc);
}
math::ExactHost exact_host(const hl_math_exact* ex) {
    return math::ExactHost{ex->ctx, ex->f32, ex->add64, ex->fz != 0};
}
}   // namespace

extern "C" int hl_math_motion_step(const void* motion, const void* a, const void* b, const void* data, const void* global,
                                   hl_math_motion_plan* plan) {
    const math::MotionStepIn in = motion_in(motion, a, b, data, global);
    math::MotionStepOut out;
    math::MotionDecline why = math::MotionDecline::none;
    const bool ok = math::motion_step(in, out, why);
    plan->decline = (int)why;
    if (!ok) return 0;
    planned(out, plan);
    return 1;
}

extern "C" int hl_math_motion_first(const void* motion, const void* a, const void* b, const void* data, const void* global,
                                    const hl_math_exact* ex, hl_math_motion_mid* mid) {
    const math::MotionStepIn in = motion_in(motion, a, b, data, global);
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    math::MotionMid m;
    bool exact = false;
    if (!math::motion_first(in, m, ex ? &host : nullptr, &exact)) return 0;
    std::memcpy(mid->cv, m.cv, 16);
    std::memcpy(mid->cw, m.cw, 16);
    std::memcpy(mid->nv, m.nv, 16);
    std::memcpy(mid->nw, m.nw, 16);
    std::memcpy(mid->rq0, m.rq0, 16);
    mid->clamp_v = m.clamp_v;
    mid->clamp_w = m.clamp_w;
    mid->modifier = m.modifier;
    mid->n_path = m.n_path;
    return exact ? 2 : 1;
}

extern "C" int hl_math_motion_second(const void* motion, const void* a, const void* b, const void* data,
                                     const void* global, const hl_math_motion_mid* mid, const float nv[4],
                                     const float nw[4], const hl_math_exact* ex, hl_math_motion_plan* plan) {
    const math::MotionStepIn in = motion_in(motion, a, b, data, global);
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    math::MotionMid m;
    std::memcpy(m.cv, mid->cv, 16);
    std::memcpy(m.cw, mid->cw, 16);
    std::memcpy(m.nv, mid->nv, 16);
    std::memcpy(m.nw, mid->nw, 16);
    std::memcpy(m.rq0, mid->rq0, 16);
    m.clamp_v = mid->clamp_v;
    m.clamp_w = mid->clamp_w;
    m.modifier = mid->modifier;
    m.n_path = (uint8_t)mid->n_path;
    math::MotionStepOut out;
    bool exact = false;
    plan->decline = 0;
    if (!math::motion_second(in, m, nv, nw, out, ex ? &host : nullptr, &exact)) {
        plan->decline = (int)math::MotionDecline::values;
        return 0;
    }
    planned(out, plan);
    return exact ? 2 : 1;
}

extern "C" int hl_math_motion_fast(void* motion, const void* a, const void* b, const void* data, const void* global,
                                   int fz, hl_math_motion_plan* plan) {
    math::MotionFastOut out;
    if (!math::motion_fast(static_cast<uint8_t*>(motion), static_cast<const float*>(a), static_cast<const float*>(b),
                           static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(global), fz != 0, out))
        return 0;
    plan->moving = out.moving;
    plan->still_record = out.still_record;
    plan->body_flag = 0;
    plan->clamp_v = plan->clamp_w = plan->n_path = 0;
    std::memcpy(plan->cell_pos, out.cell_pos, sizeof plan->cell_pos);
    return 1;
}

extern "C" int hl_math_sub_step(const void* a, const void* b, const void* data, const float g50[2], const float c[2],
                                uint16_t half120, int extra, const hl_math_exact* ex, hl_math_sub_out* out) {
    math::SubStepIn in;
    const uint8_t* pa = static_cast<const uint8_t*>(a);
    const uint8_t* pb = static_cast<const uint8_t*>(b);
    const uint8_t* d = static_cast<const uint8_t*>(data);
    std::memcpy(in.a, pa, 24);
    std::memcpy(in.b, pb, 24);
    std::memcpy(&in.a24, pa + 24, 8);
    std::memcpy(&in.max_w, pb + 24, 2);
    std::memcpy(&in.max_v, pb + 26, 2);
    std::memcpy(&in.b28, pb + 28, 4);
    in.half120 = half120;
    in.extra = (math::SubExtra)extra;
    std::memcpy(&in.d32, d + 0x20, 4);
    std::memcpy(in.d144, d + 0x90, 8);
    std::memcpy(in.d152, d + 0x98, 8);
    std::memcpy(in.r, d + 0xb0, 16);
    std::memcpy(in.q0, d + 0xc0, 16);
    std::memcpy(in.g50, g50, 8);
    std::memcpy(in.c, c, 8);
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    math::SubStepOut o;
    bool exact = false;
    if (!math::sub_step(in, o, ex ? &host : nullptr, &exact)) return 0;
    std::memcpy(out->a, o.a, 24);
    std::memcpy(out->b, o.b, 24);
    std::memcpy(out->x, extra == 3 ? o.x : o.a, 16);
    out->n_path = o.n_path;
    out->clamp_w = o.clamp_w;
    out->clamp_v = o.clamp_v;
    return exact ? 2 : 1;
}

extern "C" int hl_math_sub_after(const float a[6], const float x[4], const void* data, const hl_math_exact* ex,
                                 float out[6]) {
    float d144[2];
    std::memcpy(d144, static_cast<const uint8_t*>(data) + 0x90, 8);
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    bool exact = false;
    if (!math::sub_step_after(a, x, d144, out, ex ? &host : nullptr, &exact)) return 0;
    return exact ? 2 : 1;
}

extern "C" int hl_math_sub_step_fast(void* a, void* b, const void* data, int fz) {
    return math::sub_step_fast(static_cast<float*>(a), static_cast<float*>(b), static_cast<const uint8_t*>(data), fz != 0);
}

extern "C" int hl_math_contact_rows(void* frame, const void* rec, void* imp, const float v9[2], uint32_t mask_sum, int fz,
                                    uint32_t* last_w14, int* why) {
    math::RowsWhy w = math::RowsWhy::none;
    const bool ok = math::contact_rows_100(static_cast<uint8_t*>(frame), static_cast<const uint8_t*>(rec),
                                           static_cast<float*>(imp), v9, mask_sum, fz != 0, last_w14, &w);
    if (why) *why = static_cast<int>(w);
    return ok;
}

extern "C" int hl_math_contact_rows_f0(void* frame, const void* rec, const void* obj, void* imp, uint32_t mask_sum, int fz,
                                       uint32_t* last_w14, int* why) {
    math::RowsWhy w = math::RowsWhy::none;
    const bool ok = math::contact_rows_f0(static_cast<uint8_t*>(frame), static_cast<const uint8_t*>(rec),
                                          static_cast<const uint8_t*>(obj), static_cast<float*>(imp), mask_sum, fz != 0, last_w14, &w);
    if (why) *why = static_cast<int>(w);
    return ok;
}

extern "C" int hl_math_deferred_scan(const float v0[4], float w, float thr, const void* items, uint64_t n, int fz, uint64_t* found) {
    return math::deferred_scan(v0, w, thr, static_cast<const uint8_t*>(items), n, fz != 0, found);
}

extern "C" int hl_math_cell_lanes(const float pos[4], float cx, const hl_math_exact* ex, int32_t acc[4]) {
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    bool exact = false;
    if (!math::cell_lanes(pos, cx, acc, ex ? &host : nullptr, &exact)) return 0;
    return exact ? 2 : 1;
}

extern "C" int hl_math_cloth_bend(int32_t count, void* particles, const void* data, const void* constraints,
                                  const void* threshold, const void* k, const void* global, const hl_math_exact* ex) {
    const auto* g = static_cast<const bridge::HavokPhysicsGlobals*>(global);
    math::BendArgs a;
    a.count = count;
    a.particles = static_cast<float*>(particles);
    a.data = static_cast<const uint8_t*>(data);
    a.constraints = static_cast<const uint8_t*>(constraints);
    std::memcpy(a.threshold, threshold, 8);
    std::memcpy(&a.k, k, 4);
    std::memcpy(a.c, g->f96, 8);
    std::memcpy(a.g50, g->f80, 8);
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    a.slow = ex ? &host : nullptr;
    return math::bend_apply(a) ? 1 : 0;
}

extern "C" int hl_math_cloth_box(int32_t count, const void* p, const void* q, const void* words, const void* data,
                                 const void* big, float r, const hl_math_exact* ex, void* out) {
    math::ClothBoxArgs a;
    a.count = count;
    a.p = static_cast<const float*>(p);
    a.q = static_cast<const float*>(q);
    a.words = static_cast<const uint32_t*>(words);
    a.data = static_cast<const uint8_t*>(data);
    std::memcpy(a.big, big, 16);
    a.r = r;
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    a.slow = ex ? &host : nullptr;
    float b[6][4];
    if (!math::cloth_box(a, b)) return 0;
    std::memcpy(out, b, sizeof b);
    return 1;
}

extern "C" int hl_math_cloth_link(int32_t count, void* particles, const void* data, const void* constraints, float k,
                                  const hl_math_exact* ex) {
    math::LinkArgs a;
    a.count = count;
    a.particles = static_cast<float*>(particles);
    a.data = static_cast<const uint8_t*>(data);
    a.constraints = static_cast<const uint8_t*>(constraints);
    a.k = k;
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    a.slow = ex ? &host : nullptr;
    return math::link_apply(a) ? 1 : 0;
}

extern "C" int hl_math_cloth_bendlink(int32_t count, void* particles, const void* data, const void* constraints, float k,
                                      const void* global, const hl_math_exact* ex) {
    const auto* g = static_cast<const bridge::HavokPhysicsGlobals*>(global);
    math::BendLinkArgs a;
    a.count = count;
    a.particles = static_cast<float*>(particles);
    a.data = static_cast<const uint8_t*>(data);
    a.constraints = static_cast<const uint8_t*>(constraints);
    a.k = k;
    std::memcpy(a.g50, g->f80, 8);
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    a.slow = ex ? &host : nullptr;
    return math::bendlink_apply(a) ? 1 : 0;
}

extern "C" int hl_math_cloth_range(const hl_math_range* r, const hl_math_exact* ex) {
    const auto* g = static_cast<const uint8_t*>(r->global);
    math::RangeArgs a;
    a.count = r->count;
    a.weighted = r->weighted != 0;
    a.particles = static_cast<float*>(r->particles);
    a.constraints = static_cast<const uint8_t*>(r->constraints);
    a.anchors = static_cast<const uint8_t*>(r->anchors);
    a.stride = r->stride;
    std::memcpy(a.m, r->m, sizeof a.m);
    a.scaled = r->scaled != 0;
    a.s = r->s;
    a.k0 = r->k0;
    a.k1 = r->k1;
    std::memcpy(a.bias, g + 0x270, 16);
    std::memcpy(a.g50, g + 0x50, 8);
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    a.slow = ex ? &host : nullptr;
    return math::range_apply(a) ? 1 : 0;
}

extern "C" int hl_math_cloth_capsule(const hl_math_capsule* c) {
    const auto* g = static_cast<const uint8_t*>(c->global);
    math::CapsuleArgs a;
    a.count = c->count;
    a.list = static_cast<const uint16_t*>(c->list);
    a.first = static_cast<const float*>(c->first);
    a.second = static_cast<const float*>(c->second);
    a.data = static_cast<const uint8_t*>(c->data);
    a.P = static_cast<float*>(c->particles);
    a.Q = static_cast<float*>(c->previous);
    std::memcpy(a.A, c->a, 16);
    std::memcpy(a.B, c->b, 16);
    a.radius = c->radius;
    a.inv_l2 = c->inv_l2;
    a.factor = c->factor;
    std::memcpy(a.pivot, c->pivot, 16);
    std::memcpy(a.vel, c->vel, 16);
    std::memcpy(a.spin, c->spin, 16);
    std::memcpy(a.clamp, g + 0x60, 16);
    std::memcpy(a.bias, g + 0x270, 16);
    a.fz = c->fz != 0;
    return math::capsule_apply(a);
}

extern "C" int hl_math_collide1_apply(hl_math_collide1* c) {
    math::Collide1Args a;
    a.count = c->count;
    a.list = static_cast<const uint16_t*>(c->list);
    a.P = static_cast<uint8_t*>(c->particles);
    a.data = static_cast<const uint8_t*>(c->data);
    a.margin_scale = c->margin_scale;
    std::memcpy(a.A, c->a, 16);
    std::memcpy(a.B, c->b, 16);
    a.radius = c->radius;
    a.inv_l2 = c->inv_l2;
    a.t310 = static_cast<const uint8_t*>(c->t310);
    a.t2b0 = static_cast<const uint8_t*>(c->t2b0);
    a.t2a0 = static_cast<const uint8_t*>(c->t2a0);
    a.t270 = static_cast<const uint8_t*>(c->t270);
    a.t260 = static_cast<const uint8_t*>(c->t260);
    a.t300 = static_cast<const uint8_t*>(c->t300);
    a.t290 = static_cast<const uint8_t*>(c->t290);
    a.t280 = static_cast<const uint8_t*>(c->t280);
    a.t250 = static_cast<const uint8_t*>(c->t250);
    a.t240 = static_cast<const uint8_t*>(c->t240);
    a.segments = c->segments != 0;
    a.fz = c->fz != 0;
    a.plain = c->plain != 0;
    const int why = math::collide1_apply(a);
    c->fast = a.fast ? 1 : 0;
    c->fast_why = a.fast_why;
    c->fast_word = a.fast_word;
    c->flags = a.flags;
    c->pushed = a.pushed;
    c->changed = a.particles;
    return why;
}

extern "C" const uint32_t* hl_math_collide1_changed(int32_t* n) { return math::collide1_changed(n); }

extern "C" int hl_math_capsule_ends(const void* record20, const void* transform20, int fz, float* a, float* b) {
    const auto* r = static_cast<const float*>(record20);
    const auto* t = static_cast<const float*>(transform20);
    return math::capsule_ends(r, r + 4, r + 8, r + 12, t, t + 4, fz != 0, a, b) ? 1 : 0;
}

extern "C" int hl_math_skin(int32_t count, const void* index, const void* in, const void* palette, const void* post, void* out, int fz) {
    math::SkinArgs a;
    a.count = count;
    a.index = static_cast<const uint16_t*>(index);
    a.in = static_cast<const float*>(in);
    a.palette = static_cast<const float*>(palette);
    a.post = static_cast<const float*>(post);
    a.out = static_cast<float*>(out);
    a.fz = fz != 0;
    return math::skin_apply(a);
}

extern "C" int hl_math_sinf(const void* table, float y, float* out, int* inexact) {
    bool ix = false;
    const int k = math::sinf_fast(static_cast<const uint8_t*>(table), y, out, &ix);
    *inexact = ix ? 1 : 0;
    return k;
}

extern "C" int hl_math_capsule_box(const void* record20, const void* transform20, const void* start, float radius, float margin, int fz,
                                   float* lo, float* hi) {
    const auto* r = static_cast<const float*>(record20);
    const auto* t = static_cast<const float*>(transform20);
    return math::capsule_box(r, r + 4, r + 8, r + 12, t, t + 4, static_cast<const float*>(start), radius, margin, fz != 0, lo, hi) ? 1 : 0;
}

extern "C" int hl_math_capsule_frame(const float* a, const float* b, int fz, float* inv_l2) {
    return math::capsule_frame(a, b, fz != 0, inv_l2) ? 1 : 0;
}

extern "C" int hl_math_cloth_stretch(int32_t count, void* particles, const void* constraints, float k,
                                     const hl_math_exact* ex) {
    math::StretchArgs a;
    a.count = count;
    a.particles = static_cast<float*>(particles);
    a.constraints = static_cast<const uint8_t*>(constraints);
    a.k = k;
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    a.slow = ex ? &host : nullptr;
    return math::stretch_apply(a) ? 1 : 0;
}

extern "C" int hl_math_bone_deform(const hl_math_bone* b, const hl_math_exact* ex) {
    const auto* g = static_cast<const uint8_t*>(b->global);
    math::BoneDeformArgs a;
    a.count = b->count;
    a.entries = static_cast<const uint32_t*>(b->entries);
    a.records = static_cast<const uint8_t*>(b->records);
    a.particles = static_cast<const float*>(b->particles);
    a.tri = static_cast<const uint8_t*>(b->tri);
    a.out = static_cast<uint8_t*>(b->out);
    std::memcpy(a.third, g + 0x160, 16);
    std::memcpy(&a.one, g + 0x60, 4);
    const math::ExactHost host = ex ? exact_host(ex) : math::ExactHost{};
    a.slow = ex ? &host : nullptr;
    return math::bone_deform(a) ? 1 : 0;
}

extern "C" int hl_math_last_why(uint64_t values[3]) {
    const int w = (int)math::last_why;
    math::last_why = math::Why::none;
    for (int k = 0; k < 3; k++) values[k] = math::last_why_values[k];
    return w;
}

extern "C" int hl_math_affine_box(const void* box_in, const void* m, void* out) {
    const auto* ce = static_cast<const bridge::CentreExtents*>(box_in);
    const float v[6] = {ce->centre[0], ce->centre[1], ce->centre[2], ce->extents[0], ce->extents[1], ce->extents[2]};
    math::Box box;
    return written(math::affine_box(v, static_cast<const bridge::AffineColumns*>(m)->col, box), box, out);
}

extern "C" int hl_math_support_point(const void* set, const void* dir, const hl_math_support_tables* t, void* out) {
    static_assert(sizeof(hl_math_support_tables) == sizeof(math::SupportTables));
    const auto* a = static_cast<const bridge::HavokRelArray*>(set);
    // (an offset of 0 means no array: the guest then reads from address 0)
    if (a->offset == 0) return 0;
    math::SupportTables tables;
    std::memcpy(&tables, t, sizeof tables);
    uint8_t rec[16];
    if (!math::support_point(static_cast<const uint8_t*>(set) + a->offset, a->count, static_cast<const float*>(dir), tables, rec))
        return 0;
    std::memcpy(out, rec, 16);
    return 1;
}

extern "C" int hl_math_relative_transform(const void* a, const void* b, void* out) {
    math::RelativeTransform r;
    if (!math::relative_transform(*static_cast<const math::PreciseTransform*>(a), *static_cast<const math::PreciseTransform*>(b), r))
        return 0;
    std::memcpy(out, &r, sizeof r);
    return 1;
}

extern "C" int hl_math_occ_raster(hl_math_occ* o) {
    math::OccArgs a;
    a.grid_w = o->grid_w, a.grid_h = o->grid_h, a.tile_w = o->tile_w, a.tile_h = o->tile_h;
    a.x_cnt = o->x_cnt, a.z_cnt = o->z_cnt, a.mip_cap = o->mip_cap, a.mip_desc_cnt = o->mip_desc_cnt;
    a.full_mask = o->full_mask, a.flag_mask = o->flag_mask, a.flag_hi_bit = o->flag_hi_bit;
    a.tile_dim = o->tile_dim, a.n_mips = o->n_mips, a.max_mip_cfg = o->max_mip_cfg, a.interior = o->interior != 0;
    a.y_min = o->y_min, a.y_max = o->y_max, a.height_step = o->height_step, a.far_depth = o->far_depth;
    a.far_scale = o->far_scale, a.cull_min_z = o->cull_min_z, a.clamp_depth_min = o->clamp_depth_min;
    a.flag_depth_thresh = o->flag_depth_thresh, a.bias = o->bias;
    a.sw = o->sw, a.sw_m1 = o->sw_m1, a.sh = o->sh, a.sh_m1 = o->sh_m1;
    for (int i = 0; i < 4; i++) a.vx[i] = o->vx[i], a.vy[i] = o->vy[i], a.vz[i] = o->vz[i], a.vw[i] = o->vw[i];
    a.screen_h = o->screen_h;
    a.heights = o->heights, a.cell_flags = o->cell_flags, a.x_bounds = o->x_bounds, a.z_bounds = o->z_bounds;
    a.mip_descs = o->mip_descs, a.tiles = o->tiles, a.mips = o->mips;
    a.pixel_count = 0, a.global_min = a.global_max = 0.0f, a.global_flags = a.max_mip_out = 0, a.cells_kept = 0;
    for (float& f : a.stats) f = 0.0f;
    const int r = math::occ_apply(a);
    if (r != 0) return r;
    o->pixel_count = a.pixel_count;
    for (int i = 0; i < 4; i++) o->stats[i] = a.stats[i];
    o->global_min = a.global_min, o->global_max = a.global_max;
    o->global_flags = a.global_flags, o->max_mip_out = a.max_mip_out, o->cells_kept = a.cells_kept;
    return 0;
}
