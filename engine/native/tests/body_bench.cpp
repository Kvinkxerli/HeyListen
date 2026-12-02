// Copyright (C) 2026 Sacrappy

// A micro-benchmark of the per-body box update (hl/math/BodyBox.h, docs/native-engine/physics-loops.md 31): not part of the
// test suite (the runner builds *_test.cpp only). Build it by hand with every source of the tree, at -O2 and the game's
// flags, and run it: it prints the time of body_box_update alone, of the vertex set's box alone and of the C surface
// around them, per call, for moving bodies (a convex vertex set of several sizes, an oriented box, the inline path) and
// for still ones.
//   clang++ -std=c++20 -O2 -march=x86-64-v3 -ffp-contract=off -I engine/native/include engine/native/tests/body_bench.cpp \
//       $(find engine/native/src -name '*.cpp') -o body_bench.exe
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "hl/bridge/MathBridge.h"
#include "hl/c/hl_math.h"
#include "hl/math/BodyBox.h"
#include "hl/math/Exact.h"

using namespace hl;

namespace {

uint64_t rng_state = 0x9e3779b97f4a7c15ull;
uint32_t rnd() {
    rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(rng_state >> 33);
}
float unit() { return (float)(rnd() & 0xffffff) / 16777216.0f; }
float range(float lo, float hi) { return lo + (hi - lo) * unit(); }

void quaternion(float q[4]) {
    float n;
    do {
        for (int k = 0; k < 4; k++) q[k] = range(-1, 1);
        n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    } while (n < 0.1f || n > 1.0f);
    n = 1.0f / std::sqrt(n);
    for (int k = 0; k < 4; k++) q[k] *= n;
}

struct Case {
    math::BodyUpdateIn in;
    std::vector<float> verts;
};

void make(Case& c, bool moving, int kind, int nverts) {
    math::BodyUpdateIn& in = c.in;
    std::memset(&in, 0, sizeof in);
    math::Body& b = in.body;
    quaternion(b.orient);
    // the rows: a rotation of the body's own (any valid ones: the update rebuilds them when it moves)
    float q[4];
    quaternion(q);
    const float t[4] = {q[0] + q[0], q[1] + q[1], q[2] + q[2], q[3] + q[3]};
    b.xf.row[0][0] = (1 - q[2] * t[2]) - q[1] * t[1];
    b.xf.row[0][1] = q[1] * t[0] + q[2] * t[3];
    b.xf.row[0][2] = q[2] * t[0] - q[1] * t[3];
    b.xf.row[1][0] = q[1] * t[0] - q[2] * t[3];
    b.xf.row[1][1] = (1 - q[2] * t[2]) - q[0] * t[0];
    b.xf.row[1][2] = q[2] * t[1] + q[0] * t[3];
    b.xf.row[2][0] = q[2] * t[0] + q[1] * t[3];
    b.xf.row[2][1] = q[2] * t[1] - q[0] * t[3];
    b.xf.row[2][2] = (1 - q[0] * t[0]) - q[1] * t[1];
    for (int j = 0; j < 3; j++) b.xf.row[j][3] = range(-0.5f, 0.5f);
    for (int k = 0; k < 3; k++) {
        b.xf.hi[k] = range(-200, 200);
        b.xf.lo[k] = range(-1e-5f, 1e-5f);
    }
    b.xf.hi[3] = range(0.01f, 0.5f);
    b.flags = moving ? 0x400 : 0;
    b.id = rnd();
    b.scale154 = 0x4000;
    b.b156 = (uint8_t)(100 + rnd() % 100);
    for (int k = 0; k < 3; k++) b.ext157[k] = (uint8_t)(20 + rnd() % 200);
    b.at176 = ((uint64_t)rnd() << 32) | rnd();
    if (kind == 4) b.flags140 = 8;
    for (int k = 0; k < 3; k++) b.box_hi[k] = b.xf.hi[k] + 5.0f;
    b.box_hi[3] = b.xf.hi[2] - 5.0f;
    b.box_lo[0] = b.xf.hi[0] - 5.0f;
    b.box_lo[1] = b.xf.hi[1] - 5.0f;
    in.m48[0] = range(0, 1), in.m48[1] = range(0, 1);
    in.m64[0] = in.m64[1] = 30.0f;
    in.m80 = 0.05f;
    in.m96[0] = in.m96[1] = 1.0f;
    in.m104[0] = in.m104[1] = 0.5f;
    in.m120[0] = in.m120[1] = 0.016f;
    in.r76 = 0.01f;
    in.r32 = 0;
    quaternion(in.orient);
    for (int k = 0; k < 3; k++) in.com[k] = b.xf.hi[k];
    for (int k = 0; k < 12; k++) in.s40[k] = moving ? range(-3, 3) : 0.0f;
    in.g80[0] = 0.02f, in.g80[1] = 0.03f;
    in.g96[0] = in.g96[1] = 10.0f;
    in.g336[0] = 0.1f, in.g336[1] = 0.2f;
    in.g512[0] = in.g512[1] = 0.0625f;
    in.g640[0] = in.g640[1] = 0.5f;
    in.shape_kind = kind == 4 ? 0 : kind;
    c.verts.resize(3 * (size_t)(nverts > 2 ? nverts : 2));
    for (float& v : c.verts) v = range(-1, 1);
    in.vertices = c.verts.data();
    in.vertex_count = nverts;
    in.convex_radius = 0.05f;
    in.radius_scale = 0x3f80;
    static const float frame[4][4] = {{1, 0, 0, 1}, {0, 1, 0, 2}, {0, 0, 1, 3}, {0, 0, 0, 0}};
    in.box_frame = &frame[0][0];
    in.box_radius = 0.05f;
    static const float big[4] = {math::f32(0x7f7fffeeu), math::f32(0x7f7fffeeu), math::f32(0x7f7fffeeu), math::f32(0x7f7fffeeu)};
    in.vertex_start = big;
    for (int k = 0; k < 8; k++) in.prev[k] = k < 4 ? 500.0f : 600.0f;
    in.has_ctx = true;
    in.header1 = 0x00020020u;
    in.has_stream2 = true;
    in.header2 = 0x0;
}

template <class F> double ticks(F f, int calls) {
    const auto t0 = std::chrono::steady_clock::now();
    f();
    const auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / calls;
}


// the C surface around it, on a flat guest memory (guest address = offset + 0x10000)
struct Flat {
    std::vector<uint8_t> mem = std::vector<uint8_t>(1 << 16);
    hl_guest_host host{};
    hl_math_body_args args{};
    static void* ptr(void* user, uint64_t guest) { return static_cast<Flat*>(user)->mem.data() + (guest - 0x10000); }
    template <class T> void put(uint64_t at, const T& v) { std::memcpy(mem.data() + (at - 0x10000), &v, sizeof v); }
    void load(const Case& c) {
        constexpr uint64_t kBody = 0x10000, kShape = 0x10100, kMotion = 0x10200, kRecord = 0x10280, kPrev = 0x102f0,
                           kState = 0x10310, kGlobal = 0x10400, kStart = 0x10a00, kBlock = 0x10b00, kHolder = 0x10c00,
                           kEntries = 0x10e00, kWriter = 0x10f00, kBlock2 = 0x11000, kCtx = 0x12000, kVerts = 0x13000;
        host.user = this;
        host.ptr = ptr;
        args = {};
        args.ctx = kCtx, args.motion = kMotion, args.record = kRecord, args.prev = kPrev, args.body = kBody;
        args.state = kState, args.global = kGlobal, args.start = kStart, args.shape_kind = c.in.shape_kind;
        math::Body b = c.in.body;
        b.shape = kShape;
        put(kBody, b);
        bridge::HavokShape sh = {};
        sh.type = 1;
        sh.vertices.offset = (int32_t)(kVerts - (kShape + 56));
        sh.vertices.count = c.in.vertex_count;
        sh.radius = c.in.convex_radius;
        sh.radius_scale = c.in.radius_scale;
        put(kShape, sh);
        std::memcpy(mem.data() + (kVerts - 0x10000), c.verts.data(), c.verts.size() * 4);
        bridge::HavokMotion m = {};
        std::memcpy(m.f48, c.in.m48, 8), std::memcpy(m.f64, c.in.m64, 8), m.f80 = c.in.m80;
        std::memcpy(m.f96, c.in.m96, 8), std::memcpy(m.f104, c.in.m104, 8), std::memcpy(m.f120, c.in.m120, 8);
        put(kMotion, m);
        bridge::HavokSolverRecord r = {};
        r.f76 = c.in.r76;
        put(kRecord, r);
        put(kPrev, c.in.prev);
        bridge::HavokMotionState s = {};
        std::memcpy(s.orient, c.in.orient, 16), std::memcpy(s.com, c.in.com, 24), std::memcpy(s.f40, c.in.s40, 48);
        put(kState, s);
        bridge::HavokPhysicsGlobals g = {};
        std::memcpy(g.f80, c.in.g80, 16), std::memcpy(g.f96, c.in.g96, 8), std::memcpy(g.f336, c.in.g336, 8);
        std::memcpy(g.f512, c.in.g512, 8), std::memcpy(g.f640, c.in.g640, 8);
        put(kGlobal, g);
        put(kStart, math::f32(0x7f7fffeeu));
        for (int k = 0; k < 4; k++) put(kStart + 4 * k, math::f32(0x7f7fffeeu));
        put(kBlock, (uint32_t)0x00020020u);
        put(kBlock2, (uint32_t)0);
        put(kCtx + 1568, (uint64_t)kBlock);
        put(kCtx + 1888, (uint64_t)kHolder);
        put(kCtx + 1896, (uint64_t)kEntries);
        put(kHolder + 677, (int8_t)1);
        put(kEntries + 80 + 32, (uint64_t)kWriter);
        put(kWriter, (uint64_t)kBlock2);
    }
};

}   // namespace

int main() {
    struct Row { const char* name; bool moving; int kind, n; };
    const Row rows[] = {{"convex 8 moving", true, 1, 8}, {"convex 16 moving", true, 1, 16}, {"convex 32 moving", true, 1, 32},
                        {"convex 8 still", false, 1, 8}, {"oriented box moving", true, 2, 0}, {"segment moving", true, 3, 2},
                        {"inline moving", true, 4, 0}};
    constexpr int kCases = 64, kRounds = 20000;
    for (const Row& r : rows) {
        std::vector<Case> cases(kCases);
        for (Case& c : cases) make(c, r.moving, r.kind, r.n);
        math::BodyUpdateOut out;
        math::BodyDecline why;
        int answered = 0;
        for (Case& c : cases) answered += math::body_box_update(c.in, out, why);
        volatile uint32_t sink = 0;
        const double whole = ticks([&] {
            for (int i = 0; i < kRounds; i++)
                for (Case& c : cases) {
                    math::body_box_update(c.in, out, why);
                    sink += out.body.q76;
                }
        }, kRounds * kCases);
        const double scalar = ticks([&] {
            for (int i = 0; i < kRounds; i++)
                for (Case& c : cases) {
                    math::body_box_update_scalar(c.in, out, why);
                    sink += out.body.q76;
                }
        }, kRounds * kCases);
        double verts = 0;
        if (r.kind == 1) {
            math::Box box;
            verts = ticks([&] {
                for (int i = 0; i < kRounds; i++)
                    for (Case& c : cases) {
                        math::vertex_set_box(c.in.vertices, c.in.vertex_count, c.in.body.xf, c.in.vertex_start, box);
                        sink += (uint32_t)box.min[0];
                    }
            }, kRounds * kCases);
        }
        const double copy = ticks([&] {
            for (int i = 0; i < kRounds; i++)
                for (Case& c : cases) {
                    math::BodyUpdateIn tmp;
                    std::memcpy(&tmp, &c.in, sizeof tmp);
                    std::memcpy(&out.body, &tmp.body, 192);
                    std::memset(out.written, 0, 192);
                    sink += out.body.q76 + tmp.body.q78;
                }
        }, kRounds * kCases);
        double surface = 0;
        {
            Flat f;
            f.load(cases[0]);
            hl_math_body_plan plan;
            const int ok = hl_math_body_box(&f.host, &f.args, &plan);
            surface = ticks([&] {
                for (int i = 0; i < kRounds * kCases; i++) {
                    hl_math_body_box(&f.host, &f.args, &plan);
                    sink += plan.body[76];
                }
            }, kRounds * kCases);
            if (!ok) surface = -1;
        }
        std::printf("   C surface (one body) %7.1f ns\n", surface);
        std::printf("%-22s answered %2d/%d  blocks %7.1f ns  scalar %7.1f ns  (vertex-set box, blocks %7.1f ns)  copy-in+out %6.1f ns\n", r.name, answered,
                    kCases, whole, scalar, verts, copy);
    }
    return 0;
}
