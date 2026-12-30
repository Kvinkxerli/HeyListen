// Copyright (C) 2026 Sacrappy

// HeyListen native engine: hl::math with no game (tests/test_native_engine.py): the exactness helpers' truth tables, each
// kernel against a reference written straight from its specification (docs/native-engine/physics-loops.md section 6,
// critical-jobs.md), the inputs the kernels must give up on, and the C surface reading the guest's layouts.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <initializer_list>
#include <limits>

#include "hl/bridge/MathBridge.h"
#include "hl/c/hl_math.h"
#include "hl/math/Bounds.h"
#include "hl/math/Capsule.h"
#include "hl/math/Cloth.h"
#include "hl/math/Deact.h"
#include "hl/math/Exact.h"
#include "hl/math/MotionStep.h"
#include "hl/math/Sinf.h"
#include "hl/math/Skin.h"
#include "hl/math/Solver.h"
#include "hl/math/SubStep.h"
#include "hl/math/Vec.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

using namespace hl;
using math::bits;
using math::f32;

#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); std::exit(1); } } while (0)

namespace {

const uint32_t kQNaN = 0x7fc00001u, kQNaN2 = 0xffc00002u, kSNaN = 0x7f800003u, kSNaN2 = 0xff800004u;

void fmin_fmax_are_arms() {
    struct Row { uint32_t a, b, min, max; };
    const Row rows[] = {
        {0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},   // +0, -0
        {0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u},   // -0, +0
        {0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u},
        {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
        {0x3f800000u, 0x40000000u, 0x3f800000u, 0x40000000u},   // 1, 2
        {0x40000000u, 0x3f800000u, 0x3f800000u, 0x40000000u},
        {0xbf800000u, 0x3f800000u, 0xbf800000u, 0x3f800000u},   // -1, 1
        {0xff800000u, 0x7f800000u, 0xff800000u, 0x7f800000u},   // -inf, +inf
        {0x00000001u, 0x80000001u, 0x80000001u, 0x00000001u},   // subnormals (FZ clear: ordered as values)
        {kQNaN, 0x3f800000u, kQNaN, kQNaN},                     // a quiet NaN is returned, the first operand's first
        {0x3f800000u, kQNaN2, kQNaN2, kQNaN2},
        {kQNaN, kQNaN2, kQNaN, kQNaN},
        {kSNaN, 0x3f800000u, kSNaN | 0x00400000u, kSNaN | 0x00400000u},   // a signalling NaN comes back quieted
        {0x3f800000u, kSNaN2, kSNaN2 | 0x00400000u, kSNaN2 | 0x00400000u},
        {kQNaN, kSNaN2, kSNaN2 | 0x00400000u, kSNaN2 | 0x00400000u},       // and wins over a quiet one
        {kSNaN, kSNaN2, kSNaN | 0x00400000u, kSNaN | 0x00400000u},
    };
    for (const Row& r : rows) {
        CHECK(bits(math::fmin(f32(r.a), f32(r.b))) == r.min);
        CHECK(bits(math::fmax(f32(r.a), f32(r.b))) == r.max);
    }
}

void outward_steps_are_the_guests() {
    const double one = 1.0, minus = -2.5, nan = std::nan("");
    CHECK(bits(math::outward_min_bits(one)) == bits(one) - 0x10000000u);
    CHECK(bits(math::outward_min_bits(minus)) == bits(minus) + 0x10000000u);
    CHECK(bits(math::outward_min_bits(0.0)) == 0x10000000u);
    CHECK(bits(math::outward_min_bits(-0.0)) == 0x8000000010000000ull);
    CHECK(bits(math::outward_min_bits(nan)) == bits(nan) - 0x10000000u);   // (unordered selects the step down)
    CHECK(bits(math::outward_max_bits(one)) == bits(one) + 0x10000000u);
    CHECK(bits(math::outward_max_bits(minus)) == bits(minus) - 0x10000000u);
    CHECK(bits(math::outward_max_bits(0.0)) == 0x10000000u);
    CHECK(bits(math::outward_max_bits(-0.0)) == 0x8000000010000000ull);
    CHECK(bits(math::outward_max_bits(nan)) == bits(nan) - 0x10000000u);
    // a corner on a float rounds outward or stays (a tie to even), never inward
    for (float f : {1.0f, 3.0f, -7.25f, 1e-3f, -1e6f}) {
        CHECK((float)math::outward_min_bits((double)f) <= f);
        CHECK((float)math::outward_max_bits((double)f) >= f);
    }
    // a corner between two floats goes to the outer one
    const double between = 1.0 + std::ldexp(1.0, -30);
    CHECK((float)math::outward_max_bits(between) == f32(0x3f800001u));
    CHECK((float)math::outward_min_bits(between) == 1.0f);
}

void the_guard_gives_up_where_x86_and_arm_may_differ() {
    math::Guard g;
    g.in(1.0f);
    g.in(-0.0f);
    g.in(f32(0x00800000u));   // the smallest normal is an ordinary input
    CHECK(g.ok);
    for (uint32_t b : {0x00000001u, 0x807fffffu, 0x7f800000u, 0xff800000u, kQNaN, kSNaN}) {
        math::Guard h;
        h.in(f32(b));
        CHECK(!h.ok);
    }
    {   // a product at or below the smallest normal
        math::Guard h;
        h.mul(f32(0x00800000u), 1.0f);
        CHECK(!h.ok);
        math::Guard k;
        k.mul(1e-30f, 1e-30f);   // underflows to zero from two non-zero operands
        CHECK(!k.ok);
        math::Guard z;
        CHECK(bits(z.mul(-0.0f, 5.0f)) == 0x80000000u && z.ok);
    }
    {   // an overflow
        math::Guard h;
        h.mul(3e38f, 10.0f);
        CHECK(!h.ok);
    }
    {   // an exact cancellation is fine, a tiny sum is not
        math::Guard h;
        CHECK(bits(h.sub(1.5f, 1.5f)) == 0 && h.ok);
        math::Guard k;
        k.sub(f32(0x00800003u), f32(0x00800001u));
        CHECK(!k.ok);
    }
    {   // a narrowing to a subnormal float, and to zero
        math::Guard h;
        h.narrow(1e-40);
        CHECK(!h.ok);
        math::Guard k;
        CHECK(bits(k.narrow(-1e-300)) == 0x80000000u && k.ok);
    }
}

// fused multiply-add through binary64 against the C library's correctly rounded one
void fma_is_rounded_once() {
    uint64_t s = 0x9e3779b97f4a7c15ull;
    auto next = [&] { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; };
    auto value = [&] {   // a float of moderate exponent, either sign
        const uint32_t m = (uint32_t)next() & 0x007fffffu, e = 100 + (uint32_t)(next() % 54), sg = (uint32_t)next() & 0x80000000u;
        return f32(sg | e << 23 | m);
    };
    int taken = 0, midpoints = 0;
    for (int i = 0; i < 2000000; i++) {
        const float w = value(), a = value(), b = value();
        math::Guard g;
        const float t = g.fma(w, a, b);
        if (!g.ok) { midpoints++; continue; }
        CHECK(bits(t) == bits(std::fmaf(a, b, w)));
        taken++;
    }
    CHECK(taken > 1900000);
    CHECK(midpoints < 100000);
    // where rounding twice is wrong: w + b c = (1 + 2^-23) + (2^-24 - 2^-70), just under the midpoint between
    // 1 + 2^-23 and 1 + 2^-22; binary64 rounds it onto the midpoint, and the tie then goes to the even neighbour above
    const float w = f32(0x3f800001u), b = f32(0x3f800001u), c = f32(0x337ffffeu);
    CHECK(bits(std::fmaf(b, c, w)) == 0x3f800001u);
    CHECK(bits((float)((double)b * (double)c + (double)w)) == 0x3f800002u);
    math::Guard h;
    h.fma(w, b, c);
    CHECK(!h.ok);
    // a midpoint reached exactly in binary64 is rounded as Arm's single rounding (a case seen in the game: w + a b
    // with a b = -1.5 units in w's last place)
    {
        const float w2 = f32(0x30c3f2efu), a2 = f32(0xb3c00000u), b2 = f32(0x31000000u);
        math::Guard k;
        CHECK(bits(k.fma(w2, a2, b2)) == bits(std::fmaf(a2, b2, w2)) && k.ok);
        const double s = (double)a2 * (double)b2 + (double)w2;
        CHECK((bits(s) & 0x1fffffffull) == 0x10000000ull);   // (it is a midpoint)
    }
    // exact midpoints in bulk: values with short mantissas
    uint64_t r = 0x123456789abcdefull;
    int exact = 0;
    for (int i = 0; i < 2000000; i++) {
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        const float w3 = f32(0x30000000u | ((uint32_t)r & 0x00ffffffu));
        const float a3 = f32(((uint32_t)(r >> 24) & 0x80000000u) | (0x33000000u + ((uint32_t)(r >> 32) & 0x01e00000u)));
        const float b3 = f32(0x31000000u | ((uint32_t)(r >> 40) & 0x00600000u));
        math::Guard k;
        const float t = k.fma(w3, a3, b3);
        if (!k.ok) continue;
        CHECK(bits(t) == bits(std::fmaf(a3, b3, w3)));
        const double s = (double)a3 * (double)b3 + (double)w3;
        if ((bits(s) & 0x1fffffffull) == 0x10000000ull) exact++;
    }
    CHECK(exact > 100);
}

// ---- references written from the specifications, without the guard ----
float ref_narrow_min(double a) {
    uint64_t u;
    std::memcpy(&u, &a, 8);
    u += (a > 0.0 || a != a) ? (uint64_t)-0x10000000ll : 0x10000000ull;
    double d;
    std::memcpy(&d, &u, 8);
    return (float)d;
}
float ref_narrow_max(double a) {
    uint64_t u;
    std::memcpy(&u, &a, 8);
    u += a >= 0.0 ? 0x10000000ull : (uint64_t)-0x10000000ll;
    double d;
    std::memcpy(&d, &u, 8);
    return (float)d;
}
float ref_min(float a, float b) { return (a == 0 && b == 0) ? (std::signbit(a) ? a : b) : (a < b ? a : b); }
float ref_max(float a, float b) { return (a == 0 && b == 0) ? (std::signbit(a) ? b : a) : (a > b ? a : b); }

math::Box ref_vertex_set_box(const float* v, int n, const math::PreciseTransform& t, const float big[4]) {
    float mn[4], mx[4];
    for (int k = 0; k < 4; k++) { mn[k] = big[k]; mx[k] = -big[k]; }
    for (int i = 0; i < n; i++)
        for (int k = 0; k < 4; k++) {
            const float tt = t.row[0][k] * v[3 * i];
            const float u = t.row[1][k] * v[3 * i + 1];
            const float w = t.row[2][k] * v[3 * i + 2];
            const float tu = tt + u;
            const float s = tu + w;
            mn[k] = ref_min(mn[k], s);
            mx[k] = ref_max(mx[k], s);
        }
    const double p[4] = {(double)t.hi[0] + t.lo[0], (double)t.hi[1] + t.lo[1], (double)t.hi[2] + t.lo[2], (double)t.hi[3] + t.lo[2]};
    math::Box b;
    for (int k = 0; k < 4; k++) {
        b.min[k] = ref_narrow_min(p[k] + (double)mn[k]);
        b.max[k] = ref_narrow_max(p[k] + (double)mx[k]);
    }
    return b;
}

math::Box ref_oriented_box_box(const math::PreciseTransform& A, const float B[4][4], float r, const float G[2]) {
    float T[4][4];
    for (int q = 0; q < 4; q++)
        for (int k = 0; k < 4; k++) {
            const float x = A.row[0][k] * B[q][0];
            const float y = A.row[1][k] * B[q][1];
            const float z = A.row[2][k] * B[q][2];
            const float xy = x + y;
            T[q][k] = xy + z;
        }
    const float L[4] = {A.lo[0], A.lo[1], A.lo[2], A.lo[2]};
    float hi[4], lo[3];
    for (int k = 0; k < 4; k++) {
        const float s = T[3][k] + L[k];
        hi[k] = A.hi[k] + s;
        if (k < 3) {
            const float back = hi[k] - A.hi[k];
            lo[k] = s - back;
        }
    }
    const float e[3] = {B[0][3] + r, B[1][3] + r, B[2][3] + r};
    const float C[4] = {G[0], G[1], G[0], G[1]};
    math::Box b;
    for (int k = 0; k < 4; k++) {
        const float a0 = std::fabs(T[0][k] * e[0]), a1 = std::fabs(T[1][k] * e[1]), a2 = std::fabs(T[2][k] * e[2]);
        const float l = C[k] + a0, rr = a1 + a2;
        const float E = l + rr;
        const double P = (double)hi[k] + (double)lo[k < 3 ? k : 2];
        b.min[k] = ref_narrow_min(P - (double)E);
        b.max[k] = ref_narrow_max(P + (double)E);
    }
    return b;
}

math::Box ref_affine_box(const float ce[6], const float m[4][4]) {
    math::Box b;
    for (int k = 0; k < 4; k++) {
        const float c0 = m[0][k] * ce[0];
        const float c1 = std::fmaf(m[1][k], ce[1], c0);
        const float c2 = std::fmaf(m[2][k], ce[2], c1);
        const float c = c2 + m[3][k];
        const float e0 = std::fabs(m[0][k]) * ce[3], e1 = std::fabs(m[1][k]) * ce[4], e2 = std::fabs(m[2][k]) * ce[5];
        const float e01 = e0 + e1;
        const float e = e01 + e2;
        b.min[k] = c - e;
        b.max[k] = c + e;
    }
    return b;
}

math::SphereRecord ref_model_sphere(const float (*s)[4], const uint16_t* bone, int n, const float (*pal)[4][4],
                                    const uint8_t stale[12], math::SphereRecord rec) {
    for (int i = 0; i < n; i++) {
        const float (*m)[4] = pal[bone[i]];
        float c[4];
        for (int k = 0; k < 4; k++) {
            const float a = m[0][k] * s[i][0];
            const float b = std::fmaf(m[1][k], s[i][1], a);
            const float d = std::fmaf(m[2][k], s[i][2], b);
            c[k] = d + m[3][k];
        }
        float big = 0;
        for (int j = 0; j < 3; j++) {
            const float x = m[j][0] * m[j][0], y = m[j][1] * m[j][1], z = m[j][2] * m[j][2], w = m[j][3] * m[j][3];
            const float zx = z + x, wy = w + y;
            const float len = std::sqrt(zx + wy);
            if (j == 0 || big < len) big = len;
        }
        const float r = s[i][3] * big;
        if (i == 0) {
            std::memcpy(rec.centre, c, 16);
            rec.radius = r;
            continue;
        }
        float d[4], d2 = 0;
        for (int k = 0; k < 4; k++) d[k] = c[k] - rec.centre[k];
        const float z2 = d[2] * d[2], x2 = d[0] * d[0], w2 = d[3] * d[3], y2 = d[1] * d[1];
        const float a = z2 + x2, b = w2 + y2;
        d2 = a + b;
        const float gap0 = r - rec.radius;
        float gap = gap0 * gap0;
        if (gap < 1e-4f) gap = 1e-4f;
        if (d2 < gap) {
            if (rec.radius <= r) {
                std::memcpy(rec.centre, c, 16);
                rec.radius = r;
                std::memcpy(rec.tail, stale, 12);
            }
            continue;
        }
        const float inv = 1.0f / std::sqrt(d2);
        const float q = d2 * inv;
        const float both = r + rec.radius;
        const float sum = q + both;
        const float grown = sum * 0.5f;
        const float diff = grown - rec.radius;
        const float t = diff / q;
        rec.radius = grown;
        for (int k = 0; k < 4; k++) {
            const float step = d[k] * t;
            rec.centre[k] = rec.centre[k] + step;
        }
    }
    return rec;
}

bool same(const math::Box& a, const math::Box& b) { return std::memcmp(&a, &b, sizeof a) == 0; }

struct Rng {
    uint64_t s = 0x243f6a8885a308d3ull;
    uint64_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
    float uniform(float lo, float hi) { return lo + (hi - lo) * (float)((next() >> 40) * (1.0 / 16777216.0)); }
    float pick(float lo, float hi) {   // mostly ordinary values, with exact zeros and signed zeros among them
        const uint64_t r = next() % 32;
        return r == 0 ? 0.0f : r == 1 ? -0.0f : uniform(lo, hi);
    }
};

math::PreciseTransform random_transform(Rng& r) {
    math::PreciseTransform t;
    for (auto& row : t.row)
        for (float& f : row) f = r.pick(-1.0f, 1.0f);
    for (float& f : t.hi) f = r.uniform(-4000.0f, 4000.0f);
    for (float& f : t.lo) f = r.uniform(-1e-4f, 1e-4f);
    return t;
}

void vertex_set_box_matches_the_specification() {
    Rng r;
    const float big[4] = {f32(0x7f7fffeeu), f32(0x7f7fffeeu), f32(0x7f7fffeeu), f32(0x7f7fffeeu)};
    float v[3 * 40];
    int taken = 0;
    for (int i = 0; i < 20000; i++) {
        const math::PreciseTransform t = random_transform(r);
        const int n = (int)(r.next() % 40);
        for (int j = 0; j < 3 * n; j++) v[j] = r.pick(-50.0f, 50.0f);
        math::Box got;
        if (!math::vertex_set_box(v, n, t, big, got)) continue;
        CHECK(same(got, ref_vertex_set_box(v, n, t, big)));
        taken++;
    }
    CHECK(taken > 19000);
    // no vertex: the starting bound around the position
    {
        math::PreciseTransform t = random_transform(r);
        math::Box got;
        CHECK(math::vertex_set_box(v, 0, t, big, got) && same(got, ref_vertex_set_box(v, 0, t, big)));
    }
    // given up: a NaN, an infinity, a subnormal vertex; a negative count
    for (uint32_t bad : {kQNaN, 0x7f800000u, 0x00000010u}) {
        math::PreciseTransform t = random_transform(r);
        for (int j = 0; j < 9; j++) v[j] = 1.0f;
        v[4] = f32(bad);
        math::Box got;
        std::memset(&got, 0xab, sizeof got);
        CHECK(!math::vertex_set_box(v, 3, t, big, got));
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&got);
        CHECK(p[0] == 0xab && p[31] == 0xab);   // (nothing written)
    }
    {
        math::PreciseTransform t = random_transform(r);
        math::Box got;
        CHECK(!math::vertex_set_box(v, -1, t, big, got));
    }
}

void oriented_box_box_matches_the_specification() {
    Rng r;
    int taken = 0;
    for (int i = 0; i < 100000; i++) {
        const math::PreciseTransform a = random_transform(r);
        float q[4][4];
        for (auto& row : q)
            for (float& f : row) f = r.pick(-2.0f, 2.0f);
        for (int k = 0; k < 3; k++) q[k][3] = r.uniform(0.0f, 3.0f);
        for (int k = 0; k < 3; k++) q[3][k] = r.uniform(-20.0f, 20.0f);
        const float radius = r.uniform(0.0f, 0.1f), g[2] = {r.uniform(0.0f, 0.05f), r.uniform(0.0f, 0.05f)};
        math::Box got;
        if (!math::oriented_box_box(a, q, radius, g, got)) continue;
        CHECK(same(got, ref_oriented_box_box(a, q, radius, g)));
        taken++;
    }
    CHECK(taken > 95000);
}

void affine_box_matches_the_specification() {
    Rng r;
    int taken = 0;
    for (int i = 0; i < 200000; i++) {
        float m[4][4], ce[6];
        for (int c = 0; c < 3; c++)
            for (int k = 0; k < 3; k++) m[c][k] = r.pick(-3.0f, 3.0f);
        for (int k = 0; k < 3; k++) m[3][k] = r.uniform(-5000.0f, 5000.0f);
        m[0][3] = m[1][3] = m[2][3] = 0.0f;
        m[3][3] = 1.0f;
        for (int k = 0; k < 3; k++) ce[k] = r.uniform(-100.0f, 100.0f);
        for (int k = 3; k < 6; k++) ce[k] = r.uniform(0.0f, 50.0f);
        math::Box got;
        if (!math::affine_box(ce, m, got)) continue;
        CHECK(same(got, ref_affine_box(ce, m)));
        taken++;
    }
    CHECK(taken > 190000);
}

void model_sphere_matches_the_specification() {
    Rng r;
    float pal[6][4][4];
    float s[12][4];
    uint16_t bone[12];
    uint8_t stale[12];
    for (int k = 0; k < 12; k++) stale[k] = (uint8_t)(0xa0 + k);
    int taken = 0, kept = 0, grown = 0;
    for (int it = 0; it < 30000; it++) {
        for (auto& m : pal) {
            for (int c = 0; c < 3; c++)
                for (int k = 0; k < 3; k++) m[c][k] = r.pick(-1.5f, 1.5f);
            for (int k = 0; k < 3; k++) m[3][k] = r.uniform(-30.0f, 30.0f);
            m[0][3] = m[1][3] = m[2][3] = 0.0f;
            m[3][3] = 1.0f;
        }
        const int n = 1 + (int)(r.next() % 12);
        for (int i = 0; i < n; i++) {
            for (int k = 0; k < 3; k++) s[i][k] = r.uniform(-2.0f, 2.0f);
            s[i][3] = r.uniform(0.0f, r.next() % 4 ? 0.5f : 20.0f);
            bone[i] = (uint16_t)(r.next() % 6);
        }
        math::SphereRecord got, start;
        std::memset(&start, 0x5c, sizeof start);
        got = start;
        if (!math::model_sphere(s, bone, n, pal, stale, got)) continue;
        const math::SphereRecord want = ref_model_sphere(s, bone, n, pal, stale, start);
        CHECK(std::memcmp(&got, &want, sizeof got) == 0);
        taken++;
        if (got.tail[0] == stale[0]) kept++;
        if (n > 1) grown++;
    }
    CHECK(taken > 28000 && kept > 100 && grown > 20000);
    float none[1][4] = {{1, 2, 3, 1}};
    math::SphereRecord out = {};
    CHECK(!math::model_sphere(none, bone, 0, pal, stale, out));
}

// a guest memory of 4 KB at guest address 0x10000 for the C surface's reads through the host's callback
struct Arena {
    alignas(16) uint8_t mem[4096] = {};
    static void* ptr(void* user, uint64_t guest) { return static_cast<Arena*>(user)->mem + (guest - 0x10000); }
    hl_guest_host host() {
        hl_guest_host h = {};   // (only the memory callback is used by the surface under test)
        h.user = this;
        h.ptr = ptr;
        return h;
    }
    template <class T> void put(uint64_t at, const T& v) { std::memcpy(mem + (at - 0x10000), &v, sizeof v); }
};

void the_c_surface_reads_the_model_bounds() {
    Arena a;
    const hl_guest_host host = a.host();
    // bounds object at 0x10000 -> descriptor 0x10100, record 0x10200; holder 0x10300 -> palette 0x10400 (2 matrices);
    // spheres 0x10600, bones 0x10700; the caller's stack pointer 0x10f00
    bridge::ModelBounds b = {};
    b.desc = 0x10100;
    b.sphere_out = 0x10200;
    a.put(0x10000, b);
    bridge::ModelBoundsDesc d = {};
    d.bones = 0x10700;
    d.spheres = 0x10600;
    d.bone = 1;
    d.count = 2;
    d.multi = 1;
    a.put(0x10100, d);
    bridge::BonePalette h = {};
    h.matrices = 0x10400;
    a.put(0x10300, h);
    float pal[2][4][4] = {};
    for (int m = 0; m < 2; m++)
        for (int k = 0; k < 4; k++) pal[m][k][k] = 1.0f;
    pal[1][3][0] = 100.0f;   // matrix 1 moves by 100 in x
    a.put(0x10400, pal);
    const float spheres[2][4] = {{0, 0, 0, 1}, {10, 0, 0, 1}};
    a.put(0x10600, spheres);
    const uint16_t bones[2] = {0, 1};
    a.put(0x10700, bones);
    uint8_t out[32];
    std::memset(out, 0x11, sizeof out);
    CHECK(hl_math_model_sphere(&host, 0x10000, 0x10300, 0x10f00, out) == 1);
    math::SphereRecord rec;
    std::memcpy(&rec, out, sizeof rec);
    CHECK(rec.radius > 55.0f && rec.radius < 56.5f && rec.centre[0] > 54.0f && rec.centre[0] < 56.0f && rec.tail[0] == 0x11);
    // single: one sphere under the descriptor's own index
    d.multi = 0;
    a.put(0x10100, d);
    std::memset(out, 0x11, sizeof out);
    CHECK(hl_math_model_sphere(&host, 0x10000, 0x10300, 0x10f00, out) == 1);
    std::memcpy(&rec, out, sizeof rec);
    CHECK(rec.centre[0] == 100.0f && rec.radius == 1.0f && rec.centre[3] == 1.0f);
    // no record: nothing to answer
    b.sphere_out = 0;
    a.put(0x10000, b);
    CHECK(hl_math_model_sphere(&host, 0x10000, 0x10300, 0x10f00, out) == 0);
}

// The C surface reads the guest's layouts: a vertex array placed by its relative offset, a body at its offsets.
void the_c_surface_reads_the_layouts() {
    alignas(16) uint8_t mem[512] = {};
    const float verts[6] = {1.0f, 2.0f, 3.0f, -4.0f, 0.5f, 8.0f};
    std::memcpy(mem + 256, verts, sizeof verts);
    const bridge::HavokRelArray head = {256 - 64, 2};
    std::memcpy(mem + 64, &head, sizeof head);
    math::PreciseTransform t = {};
    t.row[0][0] = t.row[1][1] = t.row[2][2] = 1.0f;
    t.hi[0] = 10.0f;
    const float big[4] = {1e30f, 1e30f, 1e30f, 1e30f};
    math::Box out, want = ref_vertex_set_box(verts, 2, t, big);
    CHECK(hl_math_vertex_set_box(mem + 64, &t, big, &out) == 1 && same(out, want));
    CHECK(out.min[0] <= 6.0f && out.max[0] >= 11.0f && out.min[2] <= 3.0f && out.max[2] >= 8.0f);
    const bridge::HavokRelArray none = {0, 3};
    CHECK(hl_math_vertex_set_box(&none, &t, big, &out) == 0);

    alignas(16) bridge::HavokBodyBox body = {};
    body.convex_radius = 0.05f;
    for (int k = 0; k < 3; k++) body.frame[k][k] = 1.0f, body.frame[k][3] = 0.5f;
    body.frame[3][0] = 3.0f;
    bridge::HavokBoxBias bias = {};
    bias.bias[0] = 0.01f;
    bias.bias[1] = 0.02f;
    CHECK(hl_math_oriented_box_box(&body, &t, &bias, &out) == 1);
    CHECK(same(out, ref_oriented_box_box(t, body.frame, 0.05f, bias.bias)));
    CHECK(out.min[0] < 13.0f - 0.5f && out.max[0] > 13.0f + 0.5f);

    const bridge::CentreExtents ce = {{1.0f, 2.0f, 3.0f}, {0.5f, 0.5f, 0.5f}};
    bridge::AffineColumns m = {};
    m.col[0][0] = m.col[1][1] = m.col[2][2] = m.col[3][3] = 1.0f;
    m.col[3][1] = 100.0f;
    CHECK(hl_math_affine_box(&ce, &m, &out) == 1);
    CHECK(out.min[1] == 101.5f && out.max[1] == 102.5f && out.min[3] == 1.0f && out.max[3] == 1.0f);
}

void segment_box_matches_the_specification() {
    Rng r;
    int taken = 0;
    for (int i = 0; i < 100000; i++) {
        const math::PreciseTransform t = random_transform(r);
        float v[6];
        for (float& f : v) f = r.pick(-3.0f, 3.0f);
        const float radius = r.uniform(0.0f, 0.5f);
        math::Box got;
        if (!math::segment_box(v, t, radius, got)) continue;
        const float L[4] = {t.lo[0], t.lo[1], t.lo[2], t.lo[2]};
        for (int k = 0; k < 4; k++) {
            const float a = t.row[0][k] * v[0], b = t.row[1][k] * v[1], e = t.row[2][k] * v[2];
            const float c0 = t.row[0][k] * v[3], c1 = t.row[1][k] * v[4], f = t.row[2][k] * v[5];
            const float ab = a + b, c01 = c0 + c1;
            const float p0 = e + ab, q0 = c01 + f;
            const float pl = p0 + L[k], ql = L[k] + q0;
            const float p = t.hi[k] + pl, q = t.hi[k] + ql;
            const float mn = ref_min(p, q), mx = ref_max(p, q);
            CHECK(bits(got.min[k]) == bits(mn - radius) && bits(got.max[k]) == bits(mx + radius));
        }
        taken++;
    }
    CHECK(taken > 95000);
}

// Output over the inputs: each C surface reads all it needs before writing its box, so an out that overlaps the
// inputs gives what a separate one gives (the translated functions read their inputs before their stores too: the
// check in the game compares every such call).
void outputs_over_inputs() {
    alignas(16) uint8_t mem[256] = {};
    {   // affine: the box written over its centre / extents and the matrix
        bridge::CentreExtents ce = {{1.5f, -2.0f, 3.25f}, {0.5f, 0.75f, 2.0f}};
        bridge::AffineColumns m = {};
        for (int c = 0; c < 4; c++)
            for (int k = 0; k < 4; k++) m.col[c][k] = 0.1f * (float)(c * 4 + k + 1);
        math::Box want;
        CHECK(hl_math_affine_box(&ce, &m, &want) == 1);
        std::memcpy(mem, &ce, sizeof ce);
        CHECK(hl_math_affine_box(mem, &m, mem) == 1 && std::memcmp(mem, &want, 32) == 0);
        std::memcpy(mem, &m, sizeof m);
        CHECK(hl_math_affine_box(&ce, mem, mem) == 1 && std::memcmp(mem, &want, 32) == 0);
    }
    {   // the oriented box and the vertex set: the box written over the transform
        math::PreciseTransform t = {};
        t.row[0][0] = t.row[1][1] = t.row[2][2] = 1.0f;
        t.row[0][1] = 0.25f;
        t.hi[0] = 3.0f, t.hi[1] = -1.0f, t.lo[0] = 1e-5f;
        alignas(16) bridge::HavokBodyBox body = {};
        body.convex_radius = 0.05f;
        for (int k = 0; k < 3; k++) body.frame[k][k] = 1.0f, body.frame[k][3] = 0.5f + (float)k;
        bridge::HavokBoxBias bias = {};
        math::Box want;
        CHECK(hl_math_oriented_box_box(&body, &t, &bias, &want) == 1);
        std::memcpy(mem, &t, sizeof t);
        CHECK(hl_math_oriented_box_box(&body, mem, &bias, mem) == 1 && std::memcmp(mem, &want, 32) == 0);
        const float verts[6] = {1, 2, 3, -1, 0.5f, 2};
        const float big[4] = {1e30f, 1e30f, 1e30f, 1e30f};
        alignas(16) uint8_t arr[64] = {};
        const bridge::HavokRelArray head = {16, 2};
        std::memcpy(arr, &head, 8);
        std::memcpy(arr + 16, verts, sizeof verts);
        CHECK(hl_math_vertex_set_box(arr, &t, big, &want) == 1);
        std::memcpy(mem, &t, sizeof t);
        CHECK(hl_math_vertex_set_box(arr, mem, big, mem) == 1 && std::memcmp(mem, &want, 32) == 0);
    }
}

// ---- u3, 0x817d9d80: the body box update through its C surface, on a guest memory laid out as the game's ----
struct BodyWorld {
    Arena a;
    hl_guest_host host;
    hl_math_body_args args;
    // guest addresses (Arena: 4 KB from 0x10000)
    static constexpr uint64_t kBody = 0x10000, kShape = 0x10100, kMotion = 0x10200, kRecord = 0x10280,
                              kPrev = 0x102f0, kState = 0x10310, kGlobal = 0x10400, kStart = 0x106a0,
                              kBlock = 0x10700, kHolder = 0x10800, kEntries = 0x10900, kWriter = 0x10960,
                              kBlock2 = 0x10b00;
    uint8_t ctx_mem[2048] = {};
    BodyWorld() {
        host = a.host();
        args = {};
        args.ctx = 0x20000;   // (the context lives in ctx_mem: see at())
        args.motion = kMotion;
        args.record = kRecord;
        args.prev = kPrev;
        args.body = kBody;
        args.state = kState;
        args.global = kGlobal;
        args.start = kStart;
        args.shape_kind = 2;
        host.user = this;
        host.ptr = at;
        math::Body b = {};
        b.xf.row[0][0] = b.xf.row[1][1] = b.xf.row[2][2] = 1.0f;
        b.xf.hi[0] = 100.0f;
        b.xf.hi[1] = -20.0f;
        b.xf.hi[2] = 7.0f;
        b.xf.hi[3] = 0.25f;   // (the w lane: the margin's base)
        b.id = 0x1234;
        b.shape = kShape;
        b.scale154 = 0x4000;  // 2.0
        b.b156 = 51;
        b.at176 = 0xfeedfacecafebeefull;
        a.put(kBody, b);
        // an oriented box shape: radius, frame with half extents 1, 2, 3, centre 0
        bridge::HavokBodyBox sh = {};
        sh.convex_radius = 0.05f;
        for (int k = 0; k < 3; k++) sh.frame[k][k] = 1.0f, sh.frame[k][3] = 1.0f + k;
        a.put(kShape, sh);
        bridge::HavokMotion m = {};
        m.f48[0] = 0.5f, m.f48[1] = 0.25f;
        m.f64[0] = 30.0f, m.f64[1] = 30.0f;
        m.f96[0] = 1.0f, m.f96[1] = 1.0f;
        m.f104[0] = 0.5f, m.f104[1] = 0.5f;
        m.f120[0] = 0.016f, m.f120[1] = 0.016f;
        a.put(kMotion, m);
        bridge::HavokSolverRecord r = {};
        r.f76 = 0.01f;
        a.put(kRecord, r);
        const float prev[8] = {500, 500, 500, 0, 600, 600, 600, 0};   // far away: no overlap
        a.put(kPrev, prev);
        bridge::HavokPhysicsGlobals g = {};
        g.f80[0] = 0.02f, g.f80[1] = 0.03f;
        g.f96[0] = g.f96[1] = 10.0f;
        g.f336[0] = 0.1f, g.f336[1] = 0.2f;
        g.f512[0] = g.f512[1] = 0.0625f;
        g.f640[0] = g.f640[1] = 0.5f;
        a.put(kGlobal, g);
        const float big[4] = {f32(0x7f7fffeeu), f32(0x7f7fffeeu), f32(0x7f7fffeeu), f32(0x7f7fffeeu)};
        a.put(kStart, big);
        bridge::HavokMotionState s = {};
        s.orient[3] = 1.0f;
        s.com[0] = 100.0, s.com[1] = -20.0, s.com[2] = 7.0;
        a.put(kState, s);
        const uint32_t header = 0x00020020u;   // two records, 32 bytes used
        a.put(kBlock, header);
        const uint32_t header2 = 0x00000000u;
        a.put(kBlock2, header2);
        put_ctx(1568, kBlock);
        put_ctx(1888, kHolder);
        put_ctx(1896, kEntries);
        const int8_t index = 1;
        a.put(kHolder + 677 - 0x200, index);   // (kHolder + 677 lies past the arena's 4 KB: moved below, see at())
        a.put(kEntries + 80 + 32, kWriter);
        a.put(kWriter, kBlock2);
    }
    void put_ctx(size_t off, uint64_t v) { std::memcpy(ctx_mem + off, &v, 8); }
    static void* at(void* user, uint64_t guest) {
        BodyWorld* w = static_cast<BodyWorld*>(user);
        if (guest >= 0x20000) return w->ctx_mem + (guest - 0x20000);
        if (guest == kHolder + 677) return w->a.mem + (kHolder + 677 - 0x200 - 0x10000);
        return w->a.mem + (guest - 0x10000);
    }
    math::Body body() const { math::Body b; std::memcpy(&b, a.mem + (kBody - 0x10000), sizeof b); return b; }
    template <class T> T get(uint64_t at) const { T v; std::memcpy(&v, a.mem + (at - 0x10000), sizeof v); return v; }
};

void body_box_still_box_shape() {
    BodyWorld w;
    hl_math_body_plan plan;
    CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 1);
    math::Body after;
    std::memcpy(&after, plan.body, sizeof after);
    const math::Body before = w.body();
    // not moving: the quantised speeds cleared, the transform kept
    CHECK(after.q76 == 0 && after.q78 == 0 && after.q94 == 0 && plan.written[76] && plan.written[94]);
    CHECK(std::memcmp(&after.xf, &before.xf, sizeof after.xf) == 0 && !plan.written[0]);
    // the box: the oriented box's (u2) grown by the margin max(max(0.25 - m48 g336, m48 g336), r76)
    bridge::HavokBodyBox sh = w.get<bridge::HavokBodyBox>(BodyWorld::kShape);
    const float bias[2] = {0.02f, 0.03f};
    const math::Box box = ref_oriented_box_box(before.xf, sh.frame, sh.convex_radius, bias);
    float f[2];
    const float m48[2] = {0.5f, 0.25f}, g336[2] = {0.1f, 0.2f};
    for (int k = 0; k < 2; k++) {
        const float t = m48[k] * g336[k];
        const float d = 0.25f - t;
        f[k] = std::fmax(std::fmax(d, t), 0.01f);
    }
    for (int k = 0; k < 3; k++) CHECK(after.box_hi[k] == f[k & 1] + box.max[k]);
    CHECK(after.box_hi[3] == box.min[2] - f[0] && after.box_lo[0] == box.min[0] - f[0] && after.box_lo[1] == box.min[1] - f[1]);
    CHECK((after.flags & 0x10) && plan.written[92] && plan.written[96] && plan.written[119] && !plan.written[120]);
    // B148 / B150: the margin times m64, toward zero, saturated to 16 bits
    CHECK(after.q148 == (uint16_t)(int)((0.0f + f[0]) * 30.0f) && after.q150 == (uint16_t)(int)(f[0] * 30.0f));
    // both appends: the old box (zero) does not hold the new one; the prev box is far away
    CHECK(plan.appends == 2);
    CHECK(plan.add[0].block == BodyWorld::kBlock && plan.add[0].at == 32 + 0x20 && plan.add[0].header == 0x00030030u);
    uint32_t id;
    std::memcpy(&id, plan.add[0].rec + 8, 4);
    CHECK(id == 0x1234 && plan.add[0].len == 12 && plan.add[0].rec[0] == 0x10 && plan.add[0].rec[3] == 0x03);
    uint64_t tail;
    std::memcpy(&tail, plan.add[1].rec + 8, 8);
    CHECK(plan.add[1].block == BodyWorld::kBlock2 && plan.add[1].at == 32 && plan.add[1].header == 0x00010010u &&
          tail == 0xfeedfacecafebeefull && plan.add[1].len == 16);
    // the guest's memory is not written by the plan
    CHECK(std::memcmp(&before, w.a.mem, sizeof before) == 0);

    // the same box stored already, still: nothing stored, no flag
    math::Body same = after;
    same.flags = before.flags;
    w.a.put(BodyWorld::kBody, same);
    CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 1);
    CHECK(!plan.written[92] && !plan.written[96]);
    // and inside the prev box: no second append
    const float around[8] = {-1000, -1000, -1000, 0, 1000, 1000, 1000, 0};
    w.a.put(BodyWorld::kPrev, around);
    CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 1 && plan.appends == 0);
}

void body_box_declines() {
    {   // a shape whose box function is not native
        BodyWorld w;
        w.args.shape_kind = 0;
        hl_math_body_plan plan;
        CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 0 && plan.decline == (int)math::BodyDecline::shape);
    }
    {   // no thread context
        BodyWorld w;
        w.args.ctx = 0;
        hl_math_body_plan plan;
        CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 0 && plan.decline == (int)math::BodyDecline::no_ctx);
    }
    {   // the block full
        BodyWorld w;
        const uint32_t full = 0x00fd0fd0u;
        w.a.put(BodyWorld::kBlock, full);
        hl_math_body_plan plan;
        CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 0 && plan.decline == (int)math::BodyDecline::block_full);
    }
    {   // a NaN in the state's velocities
        BodyWorld w;
        bridge::HavokMotionState s = w.get<bridge::HavokMotionState>(BodyWorld::kState);
        s.f40[6] = f32(kQNaN);
        w.a.put(BodyWorld::kState, s);
        hl_math_body_plan plan;
        CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 0 && plan.decline == (int)math::BodyDecline::values);
        uint64_t v[3];
        CHECK(hl_math_last_why(v) == (int)math::Why::in_nan_inf && v[0] == kQNaN);
        CHECK(hl_math_last_why(v) == 0);
    }
    {   // fast enough for the swept cast (record flag bit 17, |v|^2 above the threshold)
        BodyWorld w;
        bridge::HavokMotionState s = w.get<bridge::HavokMotionState>(BodyWorld::kState);
        s.f40[6] = 50.0f;
        w.a.put(BodyWorld::kState, s);
        bridge::HavokSolverRecord r = w.get<bridge::HavokSolverRecord>(BodyWorld::kRecord);
        r.flags = 0x20000;
        w.a.put(BodyWorld::kRecord, r);
        hl_math_body_plan plan;
        CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 0 && plan.decline == (int)math::BodyDecline::cast);
        r.flags = 0;   // without the flag: answered, the box grown along the motion
        w.a.put(BodyWorld::kRecord, r);
        CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 1);
    }
}

// a moving body: the transform rebuilt from the motion's orientation and the body's own, the position from the
// centre of mass in binary64 (high + low parts), the quantised speeds
void body_box_moving() {
    BodyWorld w;
    math::Body b = w.body();
    b.flags = 0x400;
    b.xf.row[0][3] = 0.5f;   // the local centre of mass (the rows' w lanes)
    b.xf.row[1][3] = -0.25f;
    b.xf.row[2][3] = 0.125f;
    b.orient[3] = 1.0f;      // (the body's own orientation: identity)
    w.a.put(BodyWorld::kBody, b);
    bridge::HavokMotionState s = w.get<bridge::HavokMotionState>(BodyWorld::kState);
    const float h = std::sqrt(0.5f);
    s.orient[0] = 0, s.orient[1] = 0, s.orient[2] = h, s.orient[3] = h;   // 90 degrees about z
    s.com[0] = 1000.123456789, s.com[1] = -2.5, s.com[2] = 3.0;
    for (int k = 0; k < 6; k++) s.f40[k] = 0.1f * (float)(k + 1);
    w.a.put(BodyWorld::kState, s);
    hl_math_body_plan plan;
    CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 1);
    math::Body after;
    std::memcpy(&after, plan.body, sizeof after);
    // rows of the quarter turn about z (to rounding), w lanes kept
    CHECK(std::fabs(after.xf.row[0][1] - 1.0f) < 1e-6f && std::fabs(after.xf.row[1][0] + 1.0f) < 1e-6f &&
          std::fabs(after.xf.row[2][2] - 1.0f) < 1e-6f && std::fabs(after.xf.row[0][0]) < 1e-6f);
    CHECK(after.xf.row[0][3] == 0.5f && after.xf.row[1][3] == -0.25f && after.xf.row[2][3] == 0.125f);
    // position = com - R c, as high + low
    for (int k = 0; k < 3; k++) {
        const double c = (double)after.xf.row[0][k] * 0.5 + (double)after.xf.row[1][k] * -0.25 + (double)after.xf.row[2][k] * 0.125;
        const double p = (double)after.xf.hi[k] + (double)after.xf.lo[k];
        CHECK(std::fabs(p - (s.com[k] - c)) < 1e-6);
        CHECK((double)after.xf.hi[k] == (double)(float)(s.com[k] - c) || std::fabs(after.xf.lo[k]) < 1e-3f);
    }
    CHECK(plan.written[0] && plan.written[11] && !plan.written[12] && plan.written[48] && !plan.written[60] &&
          plan.written[72] && !plan.written[76 + 12]);
    // speeds: lane 0 of the guest's sums, plus about 0.999, toward zero
    const float a0 = 0.1f * 1.0f, a1 = 0.2f * 1.0f, a2 = 0.3f * 1.0f;
    const float l = std::sqrt((a0 * a0 + a1 * a1) + a2 * a2);
    const float mn = l < 10.0f ? l : 10.0f;
    float sc = (float)51 * f32(0x3b808081u);
    sc = (sc + 0.0f) * 2.0f;
    const float v4 = mn * sc;
    CHECK(after.q78 == (uint16_t)(int)(30.0f * v4 + f32(0x3f7fbe77u)));
    CHECK(after.q94 == (uint16_t)((int)(f32(0x4722f8e0u) * mn + f32(0x3f7fbe77u)) < 0xffff ? (int)(f32(0x4722f8e0u) * mn + f32(0x3f7fbe77u)) : 0xffff));
}

// the inline path: the quantised local box (bytes times the global scale times the body's), rotated, around the
// precise position plus the rotated centre of mass, rounded outward
void body_box_inline() {
    BodyWorld w;
    math::Body b = w.body();
    b.flags140 = 8;
    b.ext157[0] = 10, b.ext157[1] = 20, b.ext157[2] = 30;
    b.xf.row[0][3] = 0.5f;
    b.xf.lo[0] = 1e-5f;
    w.a.put(BodyWorld::kBody, b);
    w.args.shape_kind = 0;   // (not asked on this path)
    hl_math_body_plan plan;
    CHECK(hl_math_body_box(&w.host, &w.args, &plan) == 1);
    math::Body after;
    std::memcpy(&after, plan.body, sizeof after);
    const float s154 = 2.0f, g = 0.0625f;
    const float e[3] = {g * s154 * 10, g * s154 * 20, g * s154 * 30};
    float mn[3], mx[3];
    for (int k = 0; k < 3; k++) {
        float ext = std::fabs(b.xf.row[2][k] * e[2]) + (std::fabs(b.xf.row[0][k] * e[0]) + std::fabs(b.xf.row[1][k] * e[1]));
        if (ext > s154) ext = s154;
        const float c = b.xf.row[2][k] * b.xf.row[2][3] + (b.xf.row[0][k] * b.xf.row[0][3] + b.xf.row[1][k] * b.xf.row[1][3]);
        const double p = ((double)b.xf.hi[k] + (double)b.xf.lo[k]) + (double)c;
        mn[k] = ref_narrow_min(p + (double)-ext);
        mx[k] = ref_narrow_max(p + (double)ext);
    }
    float f0;
    {
        const float t = 0.5f * 0.1f;
        f0 = std::fmax(std::fmax(0.25f - t, t), 0.01f);
    }
    const float f1 = std::fmax(std::fmax(0.25f - 0.25f * 0.2f, 0.25f * 0.2f), 0.01f);
    const float f[3] = {f0, f1, f0};
    for (int k = 0; k < 3; k++) CHECK(after.box_hi[k] == f[k] + mx[k]);
    CHECK(after.box_lo[0] == mn[0] - f0 && after.box_lo[1] == mn[1] - f1 && after.box_hi[3] == mn[2] - f0);
    CHECK(mx[0] - mn[0] == 2 * s154 || mx[0] - mn[0] > 2 * 1.25f);   // (x clamped to the body's scale: 1.25 < 2)
}

// ---- 0x8182dc20's step of one motion (physics-loops.md 9.3) ----
template <class T> T at_off(const uint8_t* m, int off) {
    T v;
    std::memcpy(&v, m + off, sizeof v);
    return v;
}
// a motion at rest at (10, 20, 30) with the identity orientation; unit factors; maxima of 65536 (B +24 0x8f00)
math::MotionStepIn motion_in() {
    math::MotionStepIn in = {};
    const float q[4] = {0, 0, 0, 1};
    const double com[3] = {10, 20, 30};
    std::memcpy(in.motion, q, 16);
    std::memcpy(in.motion + 16, com, 24);
    in.motion[92] = 0xff;
    in.max_w = in.max_v = 0x8f00;
    in.d32 = 1;
    in.d96[0] = in.d96[1] = 0.5f;
    in.d136 = 1;
    in.d144[0] = in.d144[1] = 1;
    for (int k = 0; k < 4; k++) in.q0[k] = in.q1[k] = in.c[k] = 1;
    in.h[0] = in.h[1] = 0.5f;
    in.c1[0] = in.c1[1] = -0.5f;
    return in;
}

void motion_step_still() {
    const math::MotionStepIn in = motion_in();
    math::MotionStepOut out;
    math::MotionDecline why;
    CHECK(math::motion_step(in, out, why) && why == math::MotionDecline::none);
    CHECK(!out.moving && !out.clamp_v && !out.clamp_w && out.n_path == 0 && out.still_record && out.body_flag == 0);
    CHECK(std::memcmp(out.motion, in.motion, 40) == 0);   // (the orientation and the centre of mass untouched)
    CHECK(at_off<uint16_t>(out.motion, 94) == 0x3f80);
    CHECK(out.cell_pos[0] == 10 && out.cell_pos[1] == 20 && out.cell_pos[2] == 30 && out.cell_pos[3] == 0);
    CHECK(out.acc[0] == 1280 && out.acc[1] == 2560 && out.acc[2] == 3840 && out.acc[3] == 1);
}

void motion_step_moving() {
    math::MotionStepIn in = motion_in();
    in.a[4] = 1, in.a[5] = 2, in.a[3] = 3;   // W = (1, 2, 3): it moves the centre of mass by W t
    math::MotionStepOut out;
    math::MotionDecline why;
    CHECK(math::motion_step(in, out, why));
    CHECK(out.moving && !out.clamp_w && out.still_record);   // (the motion's previous V and W were zero)
    CHECK(at_off<double>(out.motion, 16) == 10.5 && at_off<double>(out.motion, 24) == 21 && at_off<double>(out.motion, 32) == 31.5);
    CHECK(at_off<float>(out.motion, 12) == 1 && at_off<float>(out.motion, 0) == 0);   // (no turn)
    CHECK(at_off<float>(out.motion, 56) == 1 && at_off<float>(out.motion, 60) == 2 && at_off<float>(out.motion, 52) == 3);
    CHECK(at_off<float>(out.motion, 80) == 1 && at_off<float>(out.motion, 84) == 2 && at_off<float>(out.motion, 76) == 3);
    // a turn about z: V = (0, 0, 1) and t h = 1/4 make a = (0, 0, 0.25), s = 1/16, kq = 1 - 1/32
    in = motion_in();
    in.a[2] = 1;
    CHECK(math::motion_step(in, out, why) && out.moving);
    const float kq = 1.0f + (1.0f / 16) * -0.5f, n = std::sqrt(0.25f * 0.25f + kq * kq);
    CHECK(at_off<float>(out.motion, 8) == 0.25f / n && at_off<float>(out.motion, 12) == kq / n);
    // W clamped to 2.5 (B +24 0x8040): (3, 4, 0) is 5 long, so it is halved
    in = motion_in();
    in.a[4] = 3, in.a[5] = 4;
    in.max_w = 0x8040;
    in.a24 = 1;   // (the clamps and the n path only with A's word at +24 set)
    CHECK(math::motion_step(in, out, why) && out.clamp_w && !out.clamp_v);
    CHECK(at_off<float>(out.motion, 56) == 1.5f && at_off<float>(out.motion, 60) == 2);
    in.a24 = 0;
    CHECK(math::motion_step(in, out, why) && !out.clamp_w && at_off<float>(out.motion, 56) == 3);
    // the n path: a slow W under the threshold is zeroed, and V with it
    in = motion_in();
    in.a[4] = 0.001f;
    in.b28 = 4;
    in.a24 = 1;
    CHECK(math::motion_step(in, out, why) && out.n_path == 4 && !out.moving);
}

void motion_step_declines() {
    math::MotionStepIn in = motion_in();
    math::MotionStepOut out;
    math::MotionDecline why;
    in.a[1] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!math::motion_step(in, out, why) && why == math::MotionDecline::values);
    in = motion_in();
    in.a24 = 1;
    in.motion[100] = 1;
    CHECK(!math::motion_step(in, out, why) && why == math::MotionDecline::modifier);
    in.motion[100] = 0;   // (a modifier word with no modifier bit: answered)
    CHECK(math::motion_step(in, out, why));
}

// an exact host for the tests: the host's IEEE operations (the game's is the runtime's soft-float with Arm's FZ)
uint32_t test_f32(void*, int op, uint32_t a, uint32_t b) {
    const float x = math::f32(a), y = math::f32(b);
    if (op == 5) return math::rsqrte_bits(a);
    if (op == 6) return math::bits((float)((3.0 - (double)x * (double)y) / 2.0));
    const float r = op == 0 ? x + y : op == 1 ? x - y : op == 2 ? x * y : op == 3 ? x / y : std::sqrt(x);
    return math::bits(r);
}
uint64_t test_add64(void*, uint64_t a, uint64_t b) { return math::bits(math::f64(a) + math::f64(b)); }

void motion_stages() {
    const math::ExactHost host{nullptr, test_f32, test_add64, false};
    // the two stages give the whole step's answer
    math::MotionStepIn in = motion_in();
    in.a[4] = 1, in.a[5] = 2, in.a[3] = 3, in.a[2] = 1;
    math::MotionStepOut whole, out;
    math::MotionDecline why;
    CHECK(math::motion_step(in, whole, why));
    math::MotionMid mid;
    bool exact = true;
    CHECK(math::motion_first(in, mid, &host, &exact) && !exact && !mid.modifier);
    CHECK(math::motion_second(in, mid, mid.nv, mid.nw, out, &host, &exact) && !exact);
    CHECK(std::memcmp(whole.motion, out.motion, 128) == 0 && out.moving && std::memcmp(whole.acc, out.acc, 16) == 0);
    // values outside the Guard's rules: the exact path answers (a subnormal velocity), the Guard alone declines
    in.a[0] = 1e-40f;
    CHECK(!math::motion_first(in, mid, nullptr, nullptr));
    CHECK(math::motion_first(in, mid, &host, &exact) && exact);
    CHECK(math::motion_second(in, mid, mid.nv, mid.nw, out, &host, &exact) && exact && out.moving);
    // the modifier's path: the four lanes it gets, r = C without a V clamp
    in = motion_in();
    in.a24 = 1;
    in.motion[100] = 1;
    in.a[3] = 2;
    in.q0[3] = 0.5f;
    CHECK(math::motion_first(in, mid, &host, &exact) && mid.modifier && !exact);
    // (the third argument is r times the NEW W, lane by lane, r = 1 here: issue 156; with r times Q0 its lane 3 was 0.5)
    CHECK(mid.nw[3] == 1 && mid.nw[2] == 2 && mid.nv[3] == 1);
    CHECK(mid.rq0[0] == mid.nw[0] && mid.rq0[1] == mid.nw[1] && mid.rq0[2] == 2 && mid.rq0[3] == 1);
    // the new velocities as the modifier left them are the ones stored and integrated
    const float nv[4] = {0, 0, 0, 0}, nw[4] = {4, 0, 0, 0};
    CHECK(math::motion_second(in, mid, nv, nw, out, &host, &exact) && out.moving);
    CHECK(at_off<float>(out.motion, 56) == 4 && at_off<float>(out.motion, 52) == 0 && at_off<double>(out.motion, 16) == 12);
    // a NaN: answered by the exact path, V clamped to zero (any NaN lane) as the guest does
    in = motion_in();
    in.a24 = 1;
    in.max_v = 0x7e00;   // (a small maximum: the clamp is taken)
    in.a[1] = std::numeric_limits<float>::quiet_NaN();
    CHECK(math::motion_first(in, mid, &host, &exact) && exact && mid.clamp_v && mid.cv[1] == 0 && mid.cv[0] == 0);
    // the accumulators' lanes
    int32_t acc[4];
    const float pos[4] = {1.5f, -2.25f, 0, 0};
    CHECK(math::cell_lanes(pos, 1.0f, acc, nullptr, nullptr) && acc[0] == 192 && acc[1] == -288 && acc[3] == 1);
}

// ---- 0x81c7f880, the cloth's bend constraints (physics-loops.md 14.1) ----
// the pass written out plainly (each line one rounding), to compare the kernel with on ordinary values
void bend_reference(int count, float* P, const uint8_t* data, const uint8_t* cons, const float thr[2], float k,
                    const float C[2], const float g50[2]) {
    auto f = [](const uint8_t* p, size_t off) { float v; std::memcpy(&v, p + off, 4); return v; };
    auto rsq = [](float l) {
        if (!(l > 0.0f)) return 0.0f;
        const float r = math::f32(math::rsqrte_bits(math::bits(l)));
        const float rr = r * r;
        const double st = (3.0 - (double)l * (double)rr) / 2.0;   // (exact enough for these values: checked by the Guard)
        return r * (float)st;
    };
    for (int n = 0; n < count; n++) {
        const uint8_t* rec = cons + 32 * n;
        uint16_t ix[4];
        std::memcpy(ix, rec + 24, 8);
        float* pa = P + 4 * ix[0]; float* pb = P + 4 * ix[1]; float* pc = P + 4 * ix[2]; float* pd = P + 4 * ix[3];
        float r[6];
        for (int j = 0; j < 6; j++) r[j] = f(rec, 4 * j);
        float e1[3], e2[3], e3[3];
        for (int l = 0; l < 3; l++) e1[l] = pa[l] - pc[l], e2[l] = pd[l] - pc[l], e3[l] = pb[l] - pc[l];
        const int rot[3] = {1, 2, 0};
        float nn[3], mm[3];
        for (int l = 0; l < 3; l++) {
            nn[l] = e2[l] * e1[rot[l]] - e1[l] * e2[rot[l]];
            mm[l] = e3[l] * e2[rot[l]] - e2[l] * e3[rot[l]];
        }
        const float l1 = (nn[1] * nn[1] + nn[2] * nn[2]) + nn[0] * nn[0], i1 = rsq(l1);
        const float l2 = mm[0] * mm[0] + (mm[1] * mm[1] + mm[2] * mm[2]), i2 = rsq(l2);
        float s[3];
        for (int l = 0; l < 3; l++) s[l] = nn[rot[l]] * i1 + mm[rot[l]] * i2;
        const float i3 = rsq((s[0] * s[0] + s[1] * s[1]) + s[2] * s[2]);
        const float nh[4] = {s[0] * i3, s[1] * i3, s[2] * i3, 0.0f};
        const float le = e2[2] * e2[2] + (e2[0] * e2[0] + e2[1] * e2[1]);
        const float prod = (l1 * i1) * (l2 * i2), kk = r[4] * k;
        float q2[2], sel[2];
        for (int j = 0; j < 2; j++) {
            q2[j] = prod * (C[j] / le);
            const float t = q2[j] * r[5];
            sel[j] = t * t > thr[j] ? g50[j] : kk;
        }
        float D[4];
        for (int l = 0; l < 4; l++)
            D[l] = (nh[l] * q2[l & 1]) * r[5] + (((pa[l] * r[0] + pb[l] * r[1]) + pc[l] * r[2]) + pd[l] * r[3]);
        const float w[4] = {f(data, 16 * ix[0] + 4), f(data, 16 * ix[1] + 4), f(data, 16 * ix[2] + 4), f(data, 16 * ix[3] + 4)};
        for (int l = 0; l < 4; l++) pa[l] = pa[l] + ((r[0] * sel[l & 1]) * w[0]) * D[l];
        for (int l = 0; l < 4; l++) pb[l] = pb[l] + D[l] * ((sel[l & 1] * r[1]) * w[1]);
        for (int l = 0; l < 4; l++) pc[l] = pc[l] + D[l] * ((sel[l & 1] * r[2]) * w[2]);
        for (int l = 0; l < 4; l++) pd[l] = D[l] * ((sel[l & 1] * r[3]) * w[3]) + pd[l];
    }
}

void cloth_bend() {
    // Arm's estimate: 1/sqrt(4) = 0.5 is the table's 0x3f000000 + (255 - 0x..) step: check a few known values
    CHECK(math::rsqrte_bits(math::bits(1.0f)) == 0x3f7f8000u);   // (Arm: FRSQRTE(1.0) = 0.998046875)
    CHECK(math::rsqrte_bits(math::bits(4.0f)) == 0x3eff8000u);
    CHECK(math::rsqrte_bits(math::bits(0.25f)) == 0x3fff8000u);
    // a strip of six particles, three constraints sharing them
    float P[24], Q[24];
    uint8_t data[96] = {}, cons[96] = {};
    for (int i = 0; i < 6; i++) {
        P[4 * i] = 0.3f * i + 0.01f * i * i;
        P[4 * i + 1] = (i & 1) ? 0.5f : -0.25f;
        P[4 * i + 2] = 0.1f * i;
        P[4 * i + 3] = 1.0f + i;
        const float w = 0.5f + 0.1f * i;
        std::memcpy(data + 16 * i + 4, &w, 4);
    }
    for (int n = 0; n < 3; n++) {
        const float r[6] = {0.25f, -0.5f, 0.75f, -0.5f, 0.2f, 0.9f};
        std::memcpy(cons + 32 * n, r, 24);
        const uint16_t ix[4] = {(uint16_t)n, (uint16_t)(n + 3), (uint16_t)(n + 1), (uint16_t)(n + 2)};
        std::memcpy(cons + 32 * n + 24, ix, 8);
    }
    std::memcpy(Q, P, sizeof P);
    math::BendArgs a{3, P, data, cons, {0.5f, 0.5f}, 0.8f, {1.0f, 1.0f}, {0.1f, 0.1f}};
    CHECK(math::bend_apply(a));
    bend_reference(3, Q, data, cons, a.threshold, a.k, a.c, a.g50);
    CHECK(std::memcmp(P, Q, sizeof P) == 0);
    // a quiet NaN in every particle's fourth lane (as the game's cloths hold): carried natively, the same with an exact
    // host given, and the first three lanes are the ones of the plain pass
    {
        const math::ExactHost host{nullptr, test_f32, test_add64, false};
        float N[24];
        std::memcpy(N, Q, sizeof N);
        std::memcpy(P, Q, sizeof P);
        for (int i = 0; i < 6; i++) N[4 * i + 3] = std::numeric_limits<float>::quiet_NaN();
        math::BendArgs b = a;
        b.particles = N;
        CHECK(math::bend_apply(b));   // (carried natively, as Arm carries it)
        float N2[24];
        std::memcpy(N2, N, sizeof N2);
        for (int i = 0; i < 24; i++) N[i] = Q[i];
        for (int i = 0; i < 6; i++) N[4 * i + 3] = std::numeric_limits<float>::quiet_NaN();
        b.slow = &host;
        CHECK(math::bend_apply(b) && std::memcmp(N, N2, sizeof N) == 0);
        math::bend_apply(a);
        for (int i = 0; i < 6; i++) CHECK(std::memcmp(N + 4 * i, P + 4 * i, 12) == 0 && N[4 * i + 3] != N[4 * i + 3]);
        std::memcpy(P, Q, sizeof P);
    }
    // a NaN in the last constraint's particle: declined, every particle put back
    std::memcpy(P, Q, sizeof P);
    P[4 * 5 + 1] = std::numeric_limits<float>::quiet_NaN();
    float R[24];
    std::memcpy(R, P, sizeof P);
    CHECK(!math::bend_apply(a) && std::memcmp(P, R, sizeof P) == 0);
    // through the C surface: the globals' pairs at +0x50 and +0x60
    std::memcpy(P, Q, sizeof P);
    uint8_t global[0x70] = {};
    std::memcpy(global + 0x50, a.g50, 8);
    std::memcpy(global + 0x60, a.c, 8);
    const float thr[2] = {0.5f, 0.5f}, k = 0.8f;
    CHECK(hl_math_cloth_bend(3, P, data, cons, thr, &k, global, nullptr) == 1);
    bend_reference(3, Q, data, cons, a.threshold, a.k, a.c, a.g50);
    CHECK(std::memcmp(P, Q, sizeof P) == 0);
}

void cloth_link() {
    // a chain of five particles, four links (one repeated), against the pass written out plainly
    float P[20], Q[20];
    uint8_t data[80] = {}, cons[60] = {};
    for (int i = 0; i < 5; i++) {
        P[4 * i] = 0.4f * i;
        P[4 * i + 1] = (i & 1) ? 0.3f : -0.2f;
        P[4 * i + 2] = 0.05f * i * i;
        P[4 * i + 3] = 2.0f;
        const float w = 0.25f + 0.125f * i;
        std::memcpy(data + 16 * i + 4, &w, 4);
    }
    const uint16_t pairs[5][2] = {{0, 1}, {1, 2}, {2, 3}, {3, 4}, {1, 2}};
    for (int n = 0; n < 5; n++) {
        const float rest = 0.35f, w = 0.9f;
        std::memcpy(cons + 12 * n, pairs[n], 4);
        std::memcpy(cons + 12 * n + 4, &rest, 4);
        std::memcpy(cons + 12 * n + 8, &w, 4);
    }
    std::memcpy(Q, P, sizeof P);
    CHECK(hl_math_cloth_link(5, P, data, cons, 0.7f, nullptr) == 1);
    auto f = [](const uint8_t* p, size_t off) { float v; std::memcpy(&v, p + off, 4); return v; };
    for (int n = 0; n < 5; n++) {
        float* a = Q + 4 * pairs[n][0];
        float* b = Q + 4 * pairs[n][1];
        float d[4];
        for (int l = 0; l < 4; l++) d[l] = b[l] - a[l];
        const float l2 = (d[0] * d[0] + d[1] * d[1]) + d[2] * d[2];
        const float r = math::f32(math::rsqrte_bits(math::bits(l2)));
        const float inv = r * (float)((3.0 - (double)l2 * (double)(r * r)) / 2.0);
        const float t = (((l2 * inv) - f(cons, 12 * n + 4)) * f(cons, 12 * n + 8)) * 0.7f;
        const float wa = f(data, 16 * pairs[n][0] + 4), wb = f(data, 16 * pairs[n][1] + 4);
        for (int l = 0; l < 4; l++) {
            const float dn = (d[l] * inv) * t;
            a[l] = a[l] + dn * wa;
        }
        for (int l = 0; l < 4; l++) {
            const float dn = (d[l] * inv) * t;
            b[l] = b[l] - dn * wb;
        }
    }
    CHECK(std::memcmp(P, Q, sizeof P) == 0);
    // a coincident pair: the inverse length is 0, the particles stay where they are
    std::memcpy(P + 4, P, 16);
    std::memcpy(Q, P, sizeof P);
    CHECK(hl_math_cloth_link(1, P, data, cons, 0.7f, nullptr) == 1 && std::memcmp(P, Q, 32) == 0);
    // an infinity: declined, every particle put back
    P[4 * 4] = std::numeric_limits<float>::infinity();
    std::memcpy(Q, P, sizeof P);
    CHECK(hl_math_cloth_link(5, P, data, cons, 0.7f, nullptr) == 0 && std::memcmp(P, Q, sizeof P) == 0);
}

void cloth_bendlink() {
    // five particles, five bend links (one repeated; some shorter than the shortest length, some longer than the longest),
    // against the pass written out plainly; g50 = (0, 0)
    float P[20], Q[20], S[20];
    uint8_t data[80] = {}, cons[100] = {};
    for (int i = 0; i < 5; i++) {
        P[4 * i] = 0.4f * i;
        P[4 * i + 1] = (i & 1) ? 0.3f : -0.2f;
        P[4 * i + 2] = 0.05f * i * i;
        P[4 * i + 3] = 2.0f;
        const float w = 0.25f + 0.125f * i;
        std::memcpy(data + 16 * i + 4, &w, 4);
    }
    const uint16_t pairs[5][2] = {{0, 1}, {1, 3}, {2, 3}, {0, 4}, {1, 3}};
    for (int n = 0; n < 5; n++) {
        const float r[4] = {0.3f + 0.1f * n, 0.6f, 0.8f, 0.7f};
        std::memcpy(cons + 20 * n, pairs[n], 4);
        std::memcpy(cons + 20 * n + 4, r, 16);
    }
    auto f = [](const uint8_t* p, size_t off) { float v; std::memcpy(&v, p + off, 4); return v; };
    auto reference = [&](float* R, const uint8_t* w8) {
        for (int n = 0; n < 5; n++) {
            float* a = R + 4 * pairs[n][0];
            float* b = R + 4 * pairs[n][1];
            const uint8_t* c = cons + 20 * n;
            float d[4];
            for (int l = 0; l < 4; l++) d[l] = b[l] - a[l];
            const float l2 = (d[0] * d[0] + d[1] * d[1]) + d[2] * d[2];
            const float r = math::f32(math::rsqrte_bits(math::bits(l2)));
            const float inv = r * (float)((3.0 - (double)l2 * (double)(r * r)) / 2.0);
            const float len = l2 * inv;
            const float lo = math::fmax(0.0f, f(c, 4) - len), hi = math::fmax(0.0f, len - f(c, 8));
            const float t = (hi * f(c, 16) - lo * f(c, 12)) * 0.7f;
            const float wa = f(w8, 16 * pairs[n][0] + 4), wb = f(w8, 16 * pairs[n][1] + 4);
            for (int l = 0; l < 4; l++) a[l] = a[l] + ((d[l] * inv) * t) * wa;
            for (int l = 0; l < 4; l++) b[l] = b[l] - ((d[l] * inv) * t) * wb;
        }
    };
    std::memcpy(Q, P, sizeof P);
    std::memcpy(S, P, sizeof P);
    uint8_t global[0x70] = {};
    CHECK(hl_math_cloth_bendlink(5, P, data, cons, 0.7f, global, nullptr) == 1);
    reference(Q, data);
    CHECK(std::memcmp(P, Q, sizeof P) == 0);
    // a tiny weight: the blocks give up (a product below the smallest normal), the exact pass gives the plain result
    {
        const math::ExactHost host{nullptr, test_f32, test_add64, false};
        uint8_t tiny[80];
        std::memcpy(tiny, data, sizeof tiny);
        const float w = 1e-38f;
        std::memcpy(tiny + 16 * 2 + 4, &w, 4);
        std::memcpy(P, S, sizeof P);
        std::memcpy(Q, S, sizeof Q);
        math::BendLinkArgs a{5, P, tiny, cons, 0.7f, {0.0f, 0.0f}};
        CHECK(!math::bendlink_apply(a) && std::memcmp(P, S, sizeof P) == 0);
        a.slow = &host;
        CHECK(math::bendlink_apply(a));
        reference(Q, tiny);
        CHECK(std::memcmp(P, Q, sizeof P) == 0);
    }
    // an infinity: declined, every particle put back
    std::memcpy(P, S, sizeof P);
    P[4 * 4] = std::numeric_limits<float>::infinity();
    std::memcpy(Q, P, sizeof P);
    CHECK(hl_math_cloth_bendlink(5, P, data, cons, 0.7f, global, nullptr) == 0 && std::memcmp(P, Q, sizeof P) == 0);
}

void cloth_range() {
    // four particles kept near anchors under a transform, the four kinds (plain or weighted, scaled or not), against the
    // pass written out plainly; g50 = (0, 0) (the pull's ceiling), a bias of (0.01, 0, -0.02, 0)
    float P0[16], anchors[12];
    for (int i = 0; i < 4; i++) {
        P0[4 * i] = 0.5f * i;
        P0[4 * i + 1] = (i & 1) ? 0.7f : -0.3f;
        P0[4 * i + 2] = 0.1f * i * i;
        P0[4 * i + 3] = std::numeric_limits<float>::quiet_NaN();
    }
    for (int i = 0; i < 3; i++) {
        anchors[4 * i] = 0.1f * i;
        anchors[4 * i + 1] = 0.2f;
        anchors[4 * i + 2] = -0.1f * i;
        anchors[4 * i + 3] = 1.0f;
    }
    const float m[16] = {0.9f, 0.1f, 0.0f, 0.0f, -0.1f, 0.9f, 0.05f, 0.0f, 0.0f, -0.05f, 1.0f, 0.0f, 0.2f, 0.1f, -0.3f, 1.0f};
    uint8_t cons[100] = {};
    const uint16_t pairs[5][2] = {{0, 1}, {1, 0}, {2, 2}, {3, 1}, {1, 2}};
    for (int n = 0; n < 5; n++) {
        const float r[4] = {0.05f + 0.3f * n, 0.0f, 0.0f, 0.6f};   // radius at +4, weight at +16 (20-byte kind)
        std::memcpy(cons + 20 * n, pairs[n], 4);
        std::memcpy(cons + 20 * n + 4, r, 4);
        std::memcpy(cons + 20 * n + 16, r + 3, 4);
    }
    uint8_t global[0x280] = {};
    const float bias[4] = {0.01f, 0.0f, -0.02f, 0.0f};
    std::memcpy(global + 0x270, bias, 16);
    auto f = [](const uint8_t* p, size_t off) { float v; std::memcpy(&v, p + off, 4); return v; };
    for (int kind = 0; kind < 4; kind++) {
        const bool weighted = kind & 1, scaled = kind & 2;
        float P[16], Q[16];
        std::memcpy(P, P0, sizeof P);
        std::memcpy(Q, P0, sizeof Q);
        const float s = 0.8f, k0 = 0.9f, k1 = 0.5f;
        // (the 16-byte kind reads the same records at a 16-byte stride: rebuild them so)
        uint8_t c16[80] = {};
        for (int n = 0; n < 5; n++) std::memcpy(c16 + 16 * n, cons + 20 * n, 8);
        const uint8_t* cs = weighted ? cons : c16;
        const size_t size = weighted ? 20 : 16;
        hl_math_range r = {5, weighted, P, cs, anchors, 16, m, scaled, s, k0, k1, global};
        CHECK(hl_math_cloth_range(&r, nullptr) == 1);
        const float k = k0 * k1;
        for (int n = 0; n < 5; n++) {
            const uint8_t* c = cs + size * n;
            float* p = Q + 4 * pairs[n][0];
            const float* an = anchors + 4 * pairs[n][1];
            float d[4];
            for (int l = 0; l < 4; l++) {
                const float w = ((m[12 + l] + m[l] * an[0]) + m[4 + l] * an[1]) + m[8 + l] * an[2];
                d[l] = bias[l] + (p[l] - w);
            }
            const float l2 = (d[0] * d[0] + d[1] * d[1]) + d[2] * d[2];
            const float e = math::f32(math::rsqrte_bits(math::bits(l2)));
            const float inv = e * (float)((3.0 - (double)l2 * (double)(e * e)) / 2.0);
            const float len = l2 * inv;
            const float rad = scaled ? s * f(c, 4) : f(c, 4);
            const float kk = weighted ? k * f(c, 16) : k;
            const float t = math::fmin((rad - len) * kk, 0.0f);
            for (int l = 0; l < 4; l++) p[l] = p[l] + (d[l] * inv) * t;
        }
        for (int i = 0; i < 4; i++) CHECK(std::memcmp(P + 4 * i, Q + 4 * i, 12) == 0 && P[4 * i + 3] != P[4 * i + 3]);
    }
    // an infinity in the transform: declined, every particle put back
    {
        float P[16], mm[16];
        std::memcpy(P, P0, sizeof P);
        std::memcpy(mm, m, sizeof mm);
        mm[12] = std::numeric_limits<float>::infinity();
        hl_math_range r = {5, 1, P, cons, anchors, 16, mm, 0, 0.0f, 1.0f, 1.0f, global};
        CHECK(hl_math_cloth_range(&r, nullptr) == 0 && std::memcmp(P, P0, sizeof P) == 0);
    }
}

void cloth_stretch() {
    // five particles, five stretch links (one repeated, some slack), against the pass written out plainly
    float P[20], Q[20];
    uint8_t cons[60] = {};
    for (int i = 0; i < 5; i++) {
        P[4 * i] = 0.4f * i;
        P[4 * i + 1] = (i & 1) ? 0.3f : -0.2f;
        P[4 * i + 2] = 0.05f * i * i;
        P[4 * i + 3] = std::numeric_limits<float>::quiet_NaN();
    }
    const uint16_t pairs[5][2] = {{0, 1}, {1, 2}, {2, 3}, {0, 4}, {1, 2}};
    for (int n = 0; n < 5; n++) {
        const float r[2] = {0.2f + 0.15f * n, 0.9f};
        std::memcpy(cons + 12 * n, pairs[n], 4);
        std::memcpy(cons + 12 * n + 4, r, 8);
    }
    std::memcpy(Q, P, sizeof P);
    CHECK(hl_math_cloth_stretch(5, P, cons, 0.7f, nullptr) == 1);
    auto f = [](const uint8_t* p, size_t off) { float v; std::memcpy(&v, p + off, 4); return v; };
    for (int n = 0; n < 5; n++) {
        const float* a = Q + 4 * pairs[n][0];
        float* b = Q + 4 * pairs[n][1];
        float d[3];
        for (int l = 0; l < 3; l++) d[l] = b[l] - a[l];
        const float l2 = (d[0] * d[0] + d[1] * d[1]) + d[2] * d[2];
        const float r = math::f32(math::rsqrte_bits(math::bits(l2)));
        const float inv = r * (float)((3.0 - (double)l2 * (double)(r * r)) / 2.0);
        const float t = (f(cons, 12 * n + 8) * math::fmin(f(cons, 12 * n + 4) - l2 * inv, 0.0f)) * 0.7f;
        for (int l = 0; l < 3; l++) b[l] = b[l] + (d[l] * inv) * t;
    }
    for (int i = 0; i < 5; i++) CHECK(std::memcmp(P + 4 * i, Q + 4 * i, 12) == 0 && P[4 * i + 3] != P[4 * i + 3]);
    // an infinity: declined, every particle put back
    P[4 * 2] = std::numeric_limits<float>::infinity();
    std::memcpy(Q, P, sizeof P);
    CHECK(hl_math_cloth_stretch(5, P, cons, 0.7f, nullptr) == 0 && std::memcmp(P, Q, sizeof P) == 0);
}

void cloth_bone() {
    // two triangles of five particles, two entries writing two frames, against the frames written out plainly
    float P[20];
    for (int i = 0; i < 5; i++) {
        P[4 * i] = 0.3f * i + 0.1f;
        P[4 * i + 1] = (i & 1) ? 0.5f : -0.4f;
        P[4 * i + 2] = 0.07f * i * i - 0.2f;
        P[4 * i + 3] = std::numeric_limits<float>::quiet_NaN();
    }
    uint8_t tri[16] = {};
    const uint16_t t[6] = {0, 1, 2, 4, 3, 1};
    std::memcpy(tri + 2, t, 12);   // (triangles at byte offsets 2 and 8)
    const uint32_t entries[2] = {(2u << 16) | 64u, (8u << 16) | 0u};
    float rec[32];
    for (int k = 0; k < 32; k++) rec[k] = 0.1f * (float)((k * 7) % 11) - 0.45f;
    uint8_t global[0x170] = {};
    const float third[4] = {1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f}, one = 1.0f;
    std::memcpy(global + 0x160, third, 16);
    std::memcpy(global + 0x60, &one, 4);
    uint8_t out[128];
    std::memset(out, 0xcd, sizeof out);
    hl_math_bone b = {2, entries, rec, P, tri, out, global};
    CHECK(hl_math_bone_deform(&b, nullptr) == 1);
    auto inv = [](float l2) {
        if (!(l2 > math::f32(0x007fffffu))) return 0.0f;
        const float r = math::f32(math::rsqrte_bits(math::bits(l2)));
        return r * (float)((3.0 - (double)l2 * (double)(r * r)) / 2.0);
    };
    for (int e = 0; e < 2; e++) {
        const uint16_t* ix = t + 3 * e;
        const float* p0 = P + 4 * ix[0];
        const float* p1 = P + 4 * ix[1];
        const float* p2 = P + 4 * ix[2];
        float c[3], a[3], bb[3], n[3], U[3], V[3], X[3], Y[3], pos[3];
        for (int l = 0; l < 3; l++) {
            c[l] = ((p0[l] + p1[l]) + p2[l]) * third[l];
            a[l] = p0[l] - c[l];
            bb[l] = p1[l] - c[l];
        }
        auto cross = [](const float* x, const float* y, float* o) {
            float r[3];
            for (int l = 0; l < 3; l++) r[l] = x[l] * y[(l + 1) % 3] - y[l] * x[(l + 1) % 3];
            o[0] = r[1], o[1] = r[2], o[2] = r[0];
        };
        cross(a, bb, n);
        const float* R = rec + 16 * e;
        auto apply = [&](const float* r, float* o) {
            for (int l = 0; l < 3; l++) o[l] = c[l] * r[3] + ((a[l] * r[0] + bb[l] * r[1]) + n[l] * r[2]);
        };
        apply(R, U);
        apply(R + 8, V);
        cross(V, U, X);
        cross(X, V, Y);
        apply(R + 12, pos);
        const float iV = inv((V[0] * V[0] + V[1] * V[1]) + V[2] * V[2]);
        const float iX = inv(X[2] * X[2] + (X[0] * X[0] + X[1] * X[1]));
        const float iY = inv(Y[2] * Y[2] + (Y[0] * Y[0] + Y[1] * Y[1]));
        float col[16] = {};
        for (int l = 0; l < 3; l++) {
            col[l] = Y[l] * iY;
            col[4 + l] = X[l] * iX;
            col[8 + l] = V[l] * iV;
            col[12 + l] = pos[l];
        }
        col[15] = one;
        CHECK(std::memcmp(out + (entries[e] & 0xffffu), col, 64) == 0);
    }
    // an infinity in a record: declined, the frames put back
    std::memset(out, 0xcd, sizeof out);
    rec[28] = std::numeric_limits<float>::infinity();
    uint8_t before[128];
    std::memcpy(before, out, sizeof out);
    CHECK(hl_math_bone_deform(&b, nullptr) == 0 && std::memcmp(out, before, sizeof out) == 0);
}

void cloth_box() {
    // five particles: weights 0 / non-zero, words 0 / set / sign bit; a quiet NaN in some fourth lanes
    float P[20], Q[20];
    uint8_t data[80] = {};
    const uint32_t words[5] = {0, 0, 1, 0x80000000u, 0x80000001u};
    const float wt[5] = {0, 2, 0, 0, 1};
    for (int i = 0; i < 5; i++) {
        for (int l = 0; l < 4; l++) {
            P[4 * i + l] = 0.5f * i - 0.25f * l + 0.125f;
            Q[4 * i + l] = P[4 * i + l] - 0.1f * (l + 1) + 0.03f * i;
        }
        std::memcpy(data + 16 * i + 4, &wt[i], 4);
    }
    math::ClothBoxArgs a;
    a.count = 5, a.p = P, a.q = Q, a.words = words, a.data = data, a.r = 0.25f;
    for (int l = 0; l < 4; l++) a.big[l] = 1e30f;
    float out[6][4];
    CHECK(math::cloth_box(a, out));
    float want[6][4];
    for (int l = 0; l < 4; l++) {
        float b[6] = {1e30f, -1e30f, 1e30f, -1e30f, 1e30f, -1e30f};
        for (int i = 0; i < 5; i++) {
            const float pp = P[4 * i + l], qq = Q[4 * i + l];
            if (words[i] || wt[i] != 0) {
                const float h = qq + (pp - qq) * 0.5f, t = qq + (pp - qq) * 1.5f;
                b[2] = std::fmin(std::fmin(b[2], h), t), b[3] = std::fmax(std::fmax(b[3], h), t);
                if (words[i] >> 31) b[4] = std::fmin(std::fmin(b[4], h), t), b[5] = std::fmax(std::fmax(b[5], h), t);
            }
            b[0] = std::fmin(b[0], pp), b[1] = std::fmax(b[1], pp);
        }
        want[0][l] = b[0], want[1][l] = b[1], want[2][l] = b[2] - 0.25f, want[3][l] = b[3] + 0.25f;
        want[4][l] = b[4] - 0.25f, want[5][l] = b[5] + 0.25f;
    }
    CHECK(std::memcmp(out, want, sizeof want) == 0);
    // a quiet NaN in the fourth lane of particle 1: the fast path carries it (Arm's FMIN / FMAX return it), the other
    // lanes are unchanged
    P[7] = std::numeric_limits<float>::quiet_NaN();
    float nan_out[6][4];
    CHECK(math::cloth_box(a, nan_out));
    for (int k = 0; k < 6; k++)
        CHECK(std::memcmp(nan_out[k], out[k], 12) == 0 && (k < 4 ? nan_out[k][3] != nan_out[k][3] : nan_out[k][3] == out[k][3]));
    // an infinity through an arithmetic operation is outside the rules (particle 1 counts for the second box): without an
    // exact host, declined; in a box's FMIN / FMAX alone it is not (particle 0 counts for the first box only)
    P[0] = std::numeric_limits<float>::infinity();
    CHECK(math::cloth_box(a, nan_out) && nan_out[1][0] == std::numeric_limits<float>::infinity());
    P[4] = std::numeric_limits<float>::infinity();
    CHECK(!math::cloth_box(a, nan_out));
    // the NaN rule itself: the first signalling NaN quieted, else the first quiet NaN
    CHECK(math::bits(math::arm_nan(math::f32(0x7fc00001u), math::f32(0x7f800002u))) == 0x7fc00002u);
    CHECK(math::bits(math::arm_nan(math::f32(0xffc00001u), math::f32(0x7fc00002u))) == 0xffc00001u);
    CHECK(math::bits(math::arm_nan(1.0f, math::f32(0x7f800003u))) == 0x7fc00003u);
}

void vector_blocks() {
    using math::F4;
    auto lanes_of = [](F4 x, float out[4]) { _mm_storeu_ps(out, x); };
    // ordinary values: the block's results are the scalar operations', the block passes
    uint32_t seed = 12345;
    auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        return math::f32(0x3c000000u + (seed >> 9) % 0x07000000u) * ((seed & 1) ? -1.0f : 1.0f);
    };
    for (int round = 0; round < 2000; round++) {
        float a[4], b[4], r[4];
        for (int k = 0; k < 4; k++) a[k] = rnd(), b[k] = rnd();
        math::Block blk(round & 1);
        const F4 va = math::load4(a), vb = math::load4(b);
        lanes_of(blk.add(va, vb), r);
        for (int k = 0; k < 4; k++) CHECK(r[k] == a[k] + b[k]);
        lanes_of(blk.mul(va, vb), r);
        for (int k = 0; k < 4; k++) CHECK(r[k] == a[k] * b[k]);
        lanes_of(blk.div(va, vb), r);
        for (int k = 0; k < 4; k++) CHECK(r[k] == a[k] / b[k]);
        lanes_of(blk.min(va, vb), r);
        for (int k = 0; k < 4; k++) CHECK(r[k] == math::fmin(a[k], b[k]));
        // the step against the scalar Guard's (fused through binary64, its midpoint rule)
        float pa[4];
        for (int k = 0; k < 4; k++) pa[k] = std::fabs(a[k]);
        math::Block step(round & 1);
        lanes_of(step.rsqrts(math::load4(pa), _mm_mul_ps(math::load4(pa), math::load4(pa)), math::lanes(15)), r);
        for (int k = 0; k < 4; k++) {
            math::Guard g;
            const float want = g.rsqrts(pa[k], pa[k] * pa[k]);
            CHECK(!g.ok || !step.ok() || r[k] == want);
        }
        CHECK(blk.ok());
    }
    // a subnormal operand: fine without FZ, a give-up with it
    {
        const F4 x = math::splat(1e-40f), y = math::splat(1.0f);
        math::Block plain(false), fz(true);
        plain.add(x, y);
        fz.add(x, y);
        CHECK(plain.ok() && !fz.ok());
    }
    // an infinite result gives up; an unused lane does not count
    {
        math::Block blk(false);
        const F4 x = _mm_setr_ps(1.0f, 2.0f, 3.0f, 3e38f);
        blk.mul(x, math::splat(10.0f), math::lanes(7));
        CHECK(blk.ok());
        blk.mul(x, math::splat(10.0f));
        CHECK(!blk.ok());
    }
    // NaN lanes: carried as Arm (the first signalling NaN quieted, else the first quiet NaN), or a give-up
    {
        const F4 qa = math::fb(_mm_set1_epi32(0x7fc00001)), sb = math::fb(_mm_set1_epi32(0x7f800002));
        math::Block carry(true, true), strict(true);
        float r[4];
        lanes_of(carry.add(qa, sb), r);
        CHECK(math::bits(r[0]) == 0x7fc00002u && carry.ok());
        lanes_of(carry.mul(qa, math::splat(2.0f)), r);
        CHECK(math::bits(r[0]) == 0x7fc00001u && carry.ok());
        lanes_of(carry.min(math::splat(1.0f), qa), r);
        CHECK(math::bits(r[0]) == 0x7fc00001u && carry.ok());
        strict.add(qa, math::splat(1.0f));
        CHECK(!strict.ok());
    }
    // FMIN / FMAX of zeros of both signs, either order
    {
        math::Block blk(false);
        float r[4];
        lanes_of(blk.min(math::splat(0.0f), math::splat(-0.0f)), r);
        CHECK(math::bits(r[0]) == 0x80000000u);
        lanes_of(blk.max(math::splat(-0.0f), math::splat(0.0f)), r);
        CHECK(math::bits(r[0]) == 0);
    }
    // the estimate by lanes, and a non-positive lane gives up
    {
        math::Block blk(false);
        float r[4];
        lanes_of(blk.rsqrte(_mm_setr_ps(1.0f, 4.0f, 0.25f, -1.0f), math::lanes(7)), r);
        CHECK(math::bits(r[0]) == 0x3f7f8000u && math::bits(r[1]) == 0x3eff8000u && math::bits(r[2]) == 0x3fff8000u && blk.ok());
        blk.rsqrte(math::splat(-1.0f), math::lanes(1));
        CHECK(!blk.ok());
    }
}

void motion_fast_matches_the_step() {
    // the block path against the scalar step, on motions at rest and moving, turning or not
    uint32_t seed = 777;
    auto rnd = [&](float lo, float hi) {
        seed = seed * 1664525u + 1013904223u;
        return lo + (hi - lo) * (float)(seed >> 8) / 16777216.0f;
    };
    int moving = 0;
    for (int round = 0; round < 500; round++) {
        math::MotionStepIn in = motion_in();
        for (int k = 0; k < 6; k++) {
            in.a[k] = (round % 5 == 0) ? 0.0f : rnd(-3, 3);
            in.b[k] = (round % 7 == 0) ? 0.0f : rnd(-3, 3);
        }
        const float q[4] = {rnd(-0.5f, 0.5f), rnd(-0.5f, 0.5f), rnd(-0.5f, 0.5f), 0.7f};
        std::memcpy(in.motion, q, 16);
        const double com[3] = {rnd(-500, 500), rnd(-50, 50), rnd(-500, 500)};
        std::memcpy(in.motion + 16, com, 24);
        for (int k = 0; k < 4; k++) in.q0[k] = rnd(0.5f, 1.5f), in.q1[k] = rnd(0.5f, 1.5f);
        in.d136 = rnd(0.5f, 1.0f);
        in.d96[0] = rnd(0.01f, 0.02f), in.d96[1] = rnd(0.01f, 0.02f);
        const uint16_t damp[4] = {0x3c00, 0x3c20, 0x3d00, 0x3c80};
        std::memcpy(in.motion + 112, damp, 8);
        for (int k = 40; k < 64; k += 4) {
            const float v = (round % 3 == 0) ? 0.0f : rnd(-2, 2);
            std::memcpy(in.motion + k, &v, 4);
        }
        math::MotionStepOut want;
        math::MotionDecline why;
        if (!math::motion_step(in, want, why)) continue;
        // the same inputs laid out as the guest's
        uint8_t m[128], data[224] = {}, global[1056] = {};
        float a[8] = {}, b[8] = {};
        std::memcpy(m, in.motion, 128);
        std::memcpy(a, in.a, 24);
        std::memcpy(b, in.b, 24);
        std::memcpy(data + 32, &in.d32, 4);
        std::memcpy(data + 96, in.d96, 8);
        std::memcpy(data + 104, in.d104, 8);
        std::memcpy(data + 136, &in.d136, 4);
        std::memcpy(data + 144, in.d144, 8);
        std::memcpy(data + 192, in.q0, 16);
        std::memcpy(data + 208, in.q1, 16);
        std::memcpy(global + 80, in.g50, 8);
        std::memcpy(global + 96, in.c, 16);
        std::memcpy(global + 336, in.h, 8);
        std::memcpy(global + 1008, in.c1, 8);
        std::memcpy(global + 1024, in.c2, 8);
        std::memcpy(global + 1040, in.c3, 8);
        math::MotionFastOut got;
        CHECK(math::motion_fast(m, a, b, data, global, round & 1, got));
        CHECK(std::memcmp(m, want.motion, 128) == 0);
        CHECK(got.moving == want.moving && got.still_record == want.still_record);
        CHECK(std::memcmp(got.cell_pos, want.cell_pos, 16) == 0);
        moving += got.moving;
    }
    CHECK(moving > 100);
    // a subnormal velocity under FZ: the block gives up and writes nothing
    math::MotionStepIn in = motion_in();
    uint8_t m[128], data[224] = {}, global[1056] = {};
    float a[8] = {1e-40f}, b[8] = {};
    std::memcpy(m, in.motion, 128);
    std::memcpy(global + 96, in.c, 16);
    math::MotionFastOut got;
    CHECK(!math::motion_fast(m, a, b, data, global, true, got) && std::memcmp(m, in.motion, 128) == 0);
}

// 0x8182d2c0's slot step against a reference written lane by lane from the guest's registers (physics-loops.md 17.2),
// with FZ clear and ordinary values: the scalar step, the block, the exact path and the C surface
struct V4 { float v[4]; };
V4 vadd(V4 a, V4 b) { for (int k = 0; k < 4; k++) a.v[k] = a.v[k] + b.v[k]; return a; }
V4 vsub(V4 a, V4 b) { for (int k = 0; k < 4; k++) a.v[k] = a.v[k] - b.v[k]; return a; }
V4 vmul(V4 a, V4 b) { for (int k = 0; k < 4; k++) a.v[k] = a.v[k] * b.v[k]; return a; }
V4 vdup(float x) { return V4{{x, x, x, x}}; }
V4 vpair(float x, float y) { return V4{{x, y, x, y}}; }
float rs_ref(float x) {
    const uint32_t b = bits(x);
    return (b & 0x7f800000u) ? f32(0x5f375a86u - (uint32_t)((int32_t)b >> 1)) : 0.0f;
}
float fl_at(const uint8_t* p, int off) {
    float x;
    std::memcpy(&x, p + off, 4);
    return x;
}
// a, b: the entries' 32 bytes; d: the solver step data; returns A's and B's first 24 bytes
void sub_ref(const uint8_t* a, const uint8_t* b, const uint8_t* d, const float g50[2], const float one[2], uint16_t half,
             bool a30, float ao[6], float bo[6]) {
    uint64_t a24;
    std::memcpy(&a24, a + 24, 8);
    uint32_t b28;
    std::memcpy(&b28, b + 28, 4);
    uint16_t mx[2];
    std::memcpy(mx, b + 24, 4);
    const V4 av{{fl_at(a, 0), fl_at(a, 4), fl_at(a, 8), fl_at(a, 12)}};
    const V4 aw{{fl_at(a, 16), fl_at(a, 20), fl_at(a, 12), fl_at(a, 12)}};
    const V4 bv{{fl_at(b, 0), fl_at(b, 4), fl_at(b, 8), fl_at(b, 12)}};
    const V4 bw{{fl_at(b, 16), fl_at(b, 20), fl_at(b, 12), fl_at(b, 12)}};
    V4 v2 = vsub(av, bv), v3 = vsub(aw, bw);   // dV, dW
    V4 v7 = v3, cv = v2;
    const V4 q0{{fl_at(d, 0xc0), fl_at(d, 0xc4), fl_at(d, 0xc8), fl_at(d, 0xcc)}};
    V4 extra = vdup(0.0f);
    if (a24) {
        const V4 sqw = vmul(v3, v3), sqv = vmul(v2, v2);
        const float lw = sqw.v[2] + (sqw.v[0] + sqw.v[1]), lv = sqv.v[2] + (sqv.v[0] + sqv.v[1]);
        if (const uint32_t n = b28 & 31) {
            const float e = ((float)n * f32(0x3a800000u)) * (float)n;
            const float s3 = e * fl_at(d, 0x20);
            float t0 = s3, t1 = s3, test = s3 * s3;
            const float hs = f32((uint32_t)half << 16);
            if ((b28 & 0x40) && hs != 1.0f) {
                if (hs == 0.0f) {
                    t0 = g50[0], t1 = g50[1], test = t0 * t0;
                } else {
                    const float m = std::fabs(hs), ms = m * s3;
                    t0 = t1 = ms * rs_ref(m);
                    test = ms * ms;
                }
            }
            if (!(lw >= test)) {
                const float u0 = fl_at(d, 0x90) * t0, u1 = fl_at(d, 0x94) * t1, e2 = e * (e * 0.75f) + 0.25f;
                if (lw * e2 > u0 * u0) {
                    const float r = rs_ref(lw);
                    v3 = vmul(v3, vpair(math::fmax(g50[0], one[0] - r * u0), math::fmax(g50[1], one[1] - r * u1)));
                } else {
                    if (u0 * u0 > lv * e2) v2 = vdup(0.0f);
                    v3 = vdup(0.0f);
                }
            }
        }
        const float mw = f32((uint32_t)mx[0] << 15), mv = f32((uint32_t)mx[1] << 15);
        v7 = v3;
        if (lw > mw * mw) v7 = vmul(vdup(mw / std::sqrt(lw)), v3);
        cv = v2;
        if (lv > mv * mv) cv = vmul(vdup(mv / std::sqrt(lv)), v2);
        const V4 r{{fl_at(d, 0xb0), fl_at(d, 0xb4), fl_at(d, 0xb8), fl_at(d, 0xbc)}};
        if (!(b28 & 0x40)) extra = r;
        else if (a30) extra = vmul(r, vdup(f32((uint32_t)half << 16)));
    }
    const V4 nw = vadd(bw, vmul(v7, q0)), nv = vadd(bv, vmul(cv, q0));
    const V4 sv = vadd(cv, nv);
    V4 sw = vadd(v7, nw);
    if (a24 && ((b28 & 0x40) == 0 || a30)) sw = vadd(sw, extra);
    const float b6[6] = {nv.v[0], nv.v[1], nv.v[2], nw.v[2], nw.v[0], nw.v[1]};
    const float a6[6] = {sv.v[0], sv.v[1], sv.v[2], sw.v[2], sw.v[0], sw.v[1]};
    std::memcpy(ao, a6, 24);
    std::memcpy(bo, b6, 24);
}

void sub_step_matches_the_registers() {
    const math::ExactHost host{nullptr, test_f32, test_add64, false};
    const hl_math_exact cex{nullptr, test_f32, test_add64, 0};
    uint32_t seed = 4242;
    auto rnd = [&](float lo, float hi) {
        seed = seed * 1664525u + 1013904223u;
        return lo + (hi - lo) * (float)(seed >> 8) / 16777216.0f;
    };
    auto put = [](uint8_t* p, int off, float x) { std::memcpy(p + off, &x, 4); };
    const float g50[2] = {0.1f, 0.2f}, one[2] = {1.0f, 1.0f};
    int classes[8] = {};
    for (int round = 0; round < 4000; round++) {
        uint8_t a[32] = {}, b[32] = {}, d[224] = {};
        for (int k = 0; k < 24; k += 4) put(a, k, rnd(-4, 4)), put(b, k, rnd(-4, 4));
        // (A's half at +30 is the top of its word at +24: a set half makes the word set)
        const uint16_t a30 = (uint16_t)((round / 4) % 2);
        const uint64_t a24 = (round % 4) ? 1 : (uint64_t)a30 << 48;
        std::memcpy(a + 24, &a24, 8);
        // (the maxima: 0x7f00 << 15 is 1.0, 0x8000 << 15 is 2.0, 0x7f80 << 15 is 1.5; differences up to 8 clamp often)
        const uint16_t mx[2] = {(uint16_t)((round % 3) ? 0x7f00 : 0x8000), (uint16_t)((round % 5) ? 0x7f00 : 0x7f80)};
        std::memcpy(b + 24, mx, 4);
        const uint32_t b28 = ((uint32_t)(round % 7) * 5 % 32) | ((round / 8) % 2 ? 0x40u : 0u) | (123u << 8);
        std::memcpy(b + 28, &b28, 4);
        put(d, 0x20, rnd(0.5f, 8));
        put(d, 0x90, rnd(0.5f, 2)), put(d, 0x94, rnd(0.5f, 2));
        for (int k = 0; k < 16; k += 4) put(d, 0xb0 + k, rnd(-1, 1)), put(d, 0xc0 + k, rnd(0.2f, 1));
        const uint16_t halves[4] = {0x3f80, 0, 0x4000, 0xbf40};
        const uint16_t half = halves[(round / 16) % 4];
        float wa[6], wb[6];
        sub_ref(a, b, d, g50, one, half, a30 != 0, wa, wb);
        const int extra = !a24 ? 0 : !(b28 & 0x40) ? 1 : a30 ? 2 : 0;
        hl_math_sub_out o;
        CHECK(hl_math_sub_step(a, b, d, g50, one, half, extra, nullptr, &o) == 1);
        CHECK(std::memcmp(o.a, wa, 24) == 0 && std::memcmp(o.b, wb, 24) == 0);
        classes[o.n_path] += 1;
        classes[5] += o.clamp_w;
        classes[6] += o.clamp_v;
        // with the callbacks: x for them, then A's W lanes from x as they left it
        if (extra == 2) {
            put(d, 0x98, rnd(0.5f, 2)), put(d, 0x9c, rnd(0.5f, 2));
            hl_math_sub_out oc;
            CHECK(hl_math_sub_step(a, b, d, g50, one, half, 3, nullptr, &oc) == 1);
            const float pk = f32((uint32_t)half << 16);
            float pa[6], pb[6];
            sub_ref(a, b, d, g50, one, half, false, pa, pb);   // (A before R's vector)
            CHECK(std::memcmp(oc.a, pa, 24) == 0 && std::memcmp(oc.b, wb, 24) == 0);
            for (int j = 0; j < 4; j++) CHECK(bits(oc.x[j]) == bits(fl_at(d, 0xb0 + 4 * j) * pk * fl_at(d, 0x98 + 4 * (j & 1))));
            const float xs[4] = {0.5f, -0.25f, 2.0f, 9.0f};
            float fa[6];
            CHECK(hl_math_sub_after(oc.a, xs, d, nullptr, fa) == 1);
            CHECK(bits(fa[4]) == bits(pa[4] + fl_at(d, 0x90) * xs[0]) && bits(fa[5]) == bits(pa[5] + fl_at(d, 0x94) * xs[1]));
            CHECK(bits(fa[3]) == bits(pa[3] + fl_at(d, 0x90) * xs[2]) && std::memcmp(fa, pa, 12) == 0);
        }
        // the exact path gives the same
        CHECK(hl_math_sub_step(a, b, d, g50, one, half, extra, &cex, &o) == 1);
        math::SubStepIn in;
        std::memcpy(in.a, a, 24), std::memcpy(in.b, b, 24), std::memcpy(&in.a24, a + 24, 8);
        std::memcpy(&in.max_w, b + 24, 2), std::memcpy(&in.max_v, b + 26, 2), std::memcpy(&in.b28, b + 28, 4);
        in.half120 = half, in.extra = (math::SubExtra)extra;
        std::memcpy(&in.d32, d + 0x20, 4), std::memcpy(in.d144, d + 0x90, 8), std::memcpy(in.r, d + 0xb0, 16);
        std::memcpy(in.q0, d + 0xc0, 16), std::memcpy(in.g50, g50, 8), std::memcpy(in.c, one, 8);
        math::SubStepOut so;
        bool exact = false;
        CHECK(math::sub_step(in, so, &host, &exact) && !exact);
        CHECK(std::memcmp(so.a, wa, 24) == 0 && std::memcmp(so.b, wb, 24) == 0);
        // the block, in place, when A's word is clear
        if (!a24) {
            uint8_t a2[32], b2[32];
            std::memcpy(a2, a, 32), std::memcpy(b2, b, 32);
            CHECK(hl_math_sub_step_fast(a2, b2, d, round & 1) == 1);
            CHECK(std::memcmp(a2, wa, 24) == 0 && std::memcmp(b2, wb, 24) == 0);
            CHECK(std::memcmp(a2 + 24, a + 24, 8) == 0 && std::memcmp(b2 + 24, b + 24, 8) == 0);
        }
    }
    CHECK(classes[1] > 50 && classes[2] > 10 && classes[3] + classes[4] > 50 && classes[5] > 50 && classes[6] > 50);
    // a NaN difference with a clamp: the Guard gives up, the exact path zeroes the clamped vectors (as the guest)
    uint8_t a[32] = {}, b[32] = {}, d[224] = {};
    const float nan = f32(0x7fc00000u), x = 3.0f;
    std::memcpy(a + 12, &nan, 4);
    std::memcpy(a + 0, &x, 4);
    const uint64_t one64 = 1;
    std::memcpy(a + 24, &one64, 8);
    const uint16_t mx[2] = {0x7e00, 0x7e00};
    std::memcpy(b + 24, mx, 4);
    hl_math_sub_out o;
    CHECK(hl_math_sub_step(a, b, d, g50, one, 0, 1, nullptr, &o) == 0);
    CHECK(hl_math_sub_step(a, b, d, g50, one, 0, 1, &cex, &o) == 2);
    CHECK(bits(o.a[0]) == 0 && bits(o.a[4]) == 0 && bits(o.b[0]) == 0);   // (V and W clamped to zero, B unchanged)
    // a subnormal under FZ: the block gives up and writes nothing
    uint8_t a2[32] = {}, b2[32] = {};
    const float sub = 1e-40f;
    std::memcpy(a2, &sub, 4);
    CHECK(hl_math_sub_step_fast(a2, b2, d, 1) == 0 && bits(fl_at(a2, 0)) == bits(sub));
}


// the contact solver's normal rows of a form 0x100 record (docs/native-engine/physics-loops.md 20): the kernel against the
// same rows written as plain scalar code, over random ordinary records, and the cases it gives up on
// The kernels as they were before the clean operations (the plain Block operations testing every operand): the reference of the
// fuzz test below, which gives them the values the game never gives (NaN, infinity, subnormals, huge values).
namespace refold {
using namespace hl::math;
namespace {
inline F4 ld(const uint8_t* p) { return load4(reinterpret_cast<const float*>(p)); }
inline F4 pair_of(const uint8_t* p) {
    float f[2];
    std::memcpy(f, p, 8);
    return _mm_setr_ps(f[0], f[1], 0.0f, 0.0f);
}
inline void st4(uint8_t* p, F4 x) { std::memcpy(p, &x, 16); }
inline void st8(uint8_t* p, F4 x) { std::memcpy(p, &x, 8); }
inline void st_f(uint8_t* p, float x) { std::memcpy(p, &x, 4); }
inline void st_u(uint8_t* p, uint32_t x) { std::memcpy(p, &x, 4); }
}   // namespace
bool ref_rows_100(uint8_t* frame, const uint8_t* rec, float* imp, const float v9[2], uint32_t mask_sum, bool fz,
                      uint32_t* last_w14, RowsWhy* why) {
    if (why) *why = RowsWhy::none;
    uint16_t flags;
    std::memcpy(&flags, rec, 2);
    const uint32_t n = rec[4];
    if ((flags & 0x370) != 0x100) {
        if (why) *why = RowsWhy::form;
        return false;
    }
    if (n > kRowsMaxPoints) {
        if (why) *why = RowsWhy::points;
        return false;
    }
    Block k(fz);
    const M4 L1 = lanes(1), L2 = lanes(3), L4 = lanes(15);
    const F4 N = ld(rec + 0x10);
    const float nw = lane<3>(N);
    const F4 nwv = splat(nw);
    // the rows' set-up: the factors of the impulse (v9 times the record's byte +7, times the normal's w), and the pair
    // that limits it (chosen by the record's flag bit 2)
    const F4 pw = k.mul(k.mul(_mm_setr_ps(v9[0], v9[1], 0.0f, 0.0f), splat((float)rec[7]), L2), nwv, L2);
    const uint8_t* const sel = frame + ((flags & 4) ? 0xd0 : 0xe0);
    const F4 P = pair_of(sel);
    // the cached velocities and the offsets, as the guest holds them in registers for the points
    F4 c30 = ld(frame + 0x3860), c40 = ld(frame + 0x3870), c50 = ld(frame + 0x3880), c60 = ld(frame + 0x3890);
    const F4 cb0 = ld(frame + 0x38e0), cc0 = ld(frame + 0x38f0);
    const F4 R = ld(frame + 0x3830);
    alignas(16) float rhs[4];
    store4(rhs, R);
    F4 t3910 = pair_of(frame + 0x3910);
    float sum0 = 0.0f, sum1 = 0.0f;
    uint32_t flag = 0, w14 = 0;
    float acc[kRowsMaxPoints];
    bool touched = false;
    for (uint32_t i = 0; i < n; i++) acc[i] = imp[i];
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* pt = rec + 0x40 + 32 * i;
        const F4 J0 = ld(pt), J1 = ld(pt + 16);
        // the relative velocity along the point: (V0 J0 + V1 J1) + n (W0 - W1), summed z + (x + y)
        const F4 dw = k.sub(c50, c60, L4);
        const F4 nd = k.mul(N, dw, L4);
        const F4 s = k.add(nd, k.add(k.mul(c30, J0, L4), k.mul(c40, J1, L4), L4), L4);
        const F4 xy = k.add(s, bcast<1>(s), L1);
        const F4 dot = k.add(xy, bcast<2>(s), L1);
        const F4 vel = k.add(splat(rhs[i & 3]), dot, L1);
        const F4 tgt = bcast<3>(J1);
        k.give_up(k.fz_operands(ib(vel), ib(tgt)), L1);
        const bool reached = lane0(vel) >= lane0(tgt);   // (the guest's FCMGE of the two, a NaN being false: none here)
        w14 = reached ? mask_sum : 0u;
        const float a = acc[i];
        k.give_up(k.fz_operands(ib(splat(a)), ib(splat(a))), L1);
        if (w14 != 0 && a == 0.0f) continue;   // (a separating point with no impulse yet: nothing to do)
        touched = true;
        const F4 diff = bcast<0>(k.sub(tgt, vel, L1));
        const F4 e = k.mul(diff, bcast<3>(J0), L2);
        const F4 pa = k.mul(P, splat(a), L2);
        const F4 dr = k.max(pa, e, L2);
        k.give_up(k.fz_operands(ib(dr), ib(nwv)), L2);
        const M4 over = ib(_mm_cmpgt_ps(dr, nwv));
        if (lane0(dr) > nw) flag = 0xffffffffu;
        w14 = flag;
        const F4 dc = select(over, pw, dr);
        const float nsum0 = lane0(k.add(dr, splat(sum0), L1));
        const float nsum1 = lane0(k.add(dc, splat(sum1), L1));
        const float nacc = lane0(k.add(splat(a), dc, L1));
        sum0 = nsum0;
        sum1 = nsum1;
        acc[i] = nacc;
        const F4 v31 = _mm_shuffle_ps(dc, dc, _MM_SHUFFLE(1, 0, 1, 0));
        const F4 m0 = k.mul(v31, cb0, L4), m1 = k.mul(v31, cc0, L4);
        const F4 j0m = k.mul(J0, m0, L4), j1m = k.mul(J1, m1, L4);
        const F4 nm0 = k.mul(N, bcast<3>(m0), L4), nm1 = k.mul(N, bcast<3>(m1), L4);
        c30 = k.add(j0m, c30, L4);
        c40 = k.add(j1m, c40, L4);
        c50 = k.add(c50, nm0, L4);
        c60 = k.sub(c60, nm1, L4);
        t3910 = k.add(dc, t3910, L2);
    }
    if (!k.ok()) {
        if (why) *why = RowsWhy::values;
        return false;
    }
    // every value passed: the stores, as the guest makes them
    st8(frame + 0x37d8, nwv);
    st8(frame + 0x37e0, pw);
    st_f(frame + 0x37e8, sum0);
    st_f(frame + 0x37ec, sum1);
    st_u(frame + 0x37f0, flag);
    st_u(frame + 0x37f4, (uint32_t)rec[5] & 0x40u);
    std::memcpy(frame + 0x37f8, sel, 8);
    if (touched) {
        st4(frame + 0x3860, c30);
        st4(frame + 0x3870, c40);
        st4(frame + 0x3880, c50);
        st4(frame + 0x3890, c60);
        st8(frame + 0x3910, t3910);
        for (uint32_t i = 0; i < n; i++) imp[i] = acc[i];
    }
    if (last_w14) *last_w14 = w14;
    return true;
}

bool ref_rows_f0(uint8_t* frame, const uint8_t* rec, const uint8_t* obj, float* imp, uint32_t mask_sum, bool fz,
                     uint32_t* last_w14, RowsWhy* why) {
    if (why) *why = RowsWhy::none;
    uint16_t flags;
    std::memcpy(&flags, rec, 2);
    const uint32_t n = rec[4];
    if ((flags & 0x330) != 0) {
        if (why) *why = RowsWhy::form;
        return false;
    }
    if (n > kRowsMaxPoints) {
        if (why) *why = RowsWhy::points;
        return false;
    }
    const bool two = (flags & 0x40) != 0;
    Block k(fz);
    const M4 L1 = lanes(1), L2 = lanes(3), L4 = lanes(15);
    const uint8_t* const sel = frame + ((flags & 4) ? 0xd0 : 0xe0);
    const F4 P = pair_of(sel);
    const F4 N = ld(rec + 0x10);
    F4 V = ld(frame + 0x3860), W = ld(frame + 0x3880);
    const F4 m0 = ld(frame + 0x38e0);
    alignas(16) float rhs[4];
    store4(rhs, ld(frame + 0x3830));
    F4 t3910 = pair_of(frame + 0x3910);
    F4 WB = _mm_setzero_ps(), VB = _mm_setzero_ps(), WBN = _mm_setzero_ps();
    float f0 = 0.0f, fd = 0.0f;
    if (n && two) {
        WB = ld(frame + 0x38a0);
        VB = ld(frame + 0x38c0);
        WBN = k.mul(WB, N, L4);
        std::memcpy(&f0, obj, 4);
        std::memcpy(&fd, obj + 0xd0, 4);
    }
    uint32_t w14 = 0;
    float acc[kRowsMaxPoints];
    bool touched = false;
    for (uint32_t i = 0; i < n; i++) acc[i] = imp[i];
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* pt = rec + 0x40 + 32 * i;
        const F4 J = ld(pt);
        float tg;
        std::memcpy(&tg, pt + 0x1c, 4);
        const F4 tgt = splat(tg);
        const F4 r = splat(rhs[i & 3]);
        F4 cmp;   // what vel is compared with
        F4 vel;
        if (!two) {
            const F4 s = k.add(k.mul(N, W, L4), k.mul(V, J, L4), L4);
            const F4 xy = k.add(s, bcast<1>(s), L1);
            const F4 dot = k.add(xy, bcast<2>(s), L1);
            vel = k.add(r, dot, L1);
            cmp = tgt;
        } else {
            const F4 s = k.add(k.mul(N, k.sub(W, WB, L4), L4), k.mul(k.sub(V, VB, L4), J, L4), L4);
            const F4 xy = k.add(s, bcast<1>(s), L1);
            const F4 dot = k.add(xy, bcast<2>(s), L1);
            vel = k.add(r, dot, L1);
            const F4 s2 = k.add(WBN, k.mul(VB, J, L4), L4);
            const F4 xy2 = k.add(s2, bcast<1>(s2), L1);
            const F4 dB = k.add(bcast<2>(s2), xy2, L1);
            const F4 e = k.mul(k.sub(tgt, dB, L1), splat(fd), L1);
            const F4 g = k.mul(e, splat(f0), L1);
            cmp = k.min(e, g, L1);
        }
        k.give_up(k.fz_operands(ib(vel), ib(cmp)), L1);
        const bool reached = lane0(vel) >= lane0(cmp);   // (the guest's FCMGE, a NaN being false: none here)
        w14 = reached ? mask_sum : 0u;
        const float a = acc[i];
        k.give_up(k.fz_operands(ib(splat(a)), ib(splat(a))), L1);
        if (w14 != 0 && a == 0.0f) continue;
        touched = true;
        const F4 diff = bcast<0>(k.sub(cmp, vel, L1));
        const F4 e = k.mul(diff, bcast<3>(J), L2);
        const F4 pa = k.mul(P, splat(a), L2);
        const F4 dr = k.max(pa, e, L2);
        acc[i] = lane0(k.add(splat(a), dr, L1));
        t3910 = k.add(dr, t3910, L2);
        const F4 q = _mm_shuffle_ps(dr, dr, _MM_SHUFFLE(1, 0, 1, 0));
        const F4 mm = k.mul(m0, q, L4);
        const F4 jm = k.mul(J, mm, L4);
        const F4 nm = k.mul(N, bcast<3>(mm), L4);
        V = k.add(V, jm, L4);
        W = k.add(W, nm, L4);
    }
    if (!k.ok()) {
        if (why) *why = RowsWhy::values;
        return false;
    }
    st_u(frame + 0x37f0, 0);
    st8(frame + 0x37e8, _mm_setzero_ps());
    st_u(frame + 0x37f4, (uint32_t)rec[5] & 0x40u);
    std::memcpy(frame + 0x37f8, sel, 8);
    if (touched) {
        st4(frame + 0x3860, V);
        st4(frame + 0x3880, W);
        st8(frame + 0x3910, t3910);
        for (uint32_t i = 0; i < n; i++) imp[i] = acc[i];
    }
    if (last_w14) *last_w14 = w14;
    return true;
}

bool ref_deferred_scan(const float v0[4], float w, float thr, const uint8_t* items, uint64_t n, bool fz, uint64_t* found) {
    const F4 X0 = splat(v0[0]), Y0 = splat(v0[1]), Z0 = splat(v0[2]), Wv = splat(w), T = splat(thr);
    for (uint64_t j = 0; j < n; j += 4) {
        const uint32_t m = (uint32_t)(n - j < 4 ? n - j : 4);
        alignas(16) float x[4], y[4], z[4];
        for (uint32_t t = 0; t < 4; t++) {   // (the lanes past the last point repeat it: read nothing beyond the list)
            const uint8_t* q = items + 12 * (j + (t < m ? t : m - 1));
            std::memcpy(&x[t], q, 4);
            std::memcpy(&y[t], q + 4, 4);
            std::memcpy(&z[t], q + 8, 4);
        }
        Block k(fz);
        const M4 L = lanes((int)((1u << m) - 1));
        const F4 a = k.add(k.mul(X0, load4(x), L), k.mul(Y0, load4(y), L), L);
        const F4 b = k.add(k.mul(Z0, load4(z), L), Wv, L);
        const F4 d = k.add(a, b, L);
        k.give_up(k.fz_operands(ib(T), ib(d)), L);
        const uint32_t hit = (uint32_t)_mm_movemask_ps(_mm_cmpgt_ps(T, d)) & ((1u << m) - 1);
        const uint32_t bad = (uint32_t)_mm_movemask_ps(fb(k.bad));
        // (only the points up to the first hit are ones the guest tests)
        const uint32_t seen = hit ? ((2u << __builtin_ctz(hit)) - 1) : ((1u << m) - 1);
        if (bad & seen) return false;
        if (hit) {
            *found = j + (uint64_t)__builtin_ctz(hit);
            return true;
        }
    }
    *found = n;
    return true;
}

}   // namespace refold

// the clean operations against the plain ones: on every input where the new kernel does not give up its results are the old
// kernel's, bit for bit (it may give up where the old one does not: counted, and rare on ordinary values)
uint32_t fz_seed = 4242;
float fz_pick(bool wild) {
    fz_seed = fz_seed * 1664525u + 1013904223u;
    const uint32_t r = fz_seed >> 8;
    if (wild && (r & 15) == 0) {
        static const uint32_t sp[] = {0x7fc00000u, 0x7f800000u, 0xff800000u, 0x00000001u, 0x007fffffu, 0x80000001u, 0x00800000u, 0x7f7fffffu,
                                      0x00000000u, 0x80000000u, 0x00800001u, 0x7f000000u, 0x7f800001u, 0x1f000000u, 0x5f7f0000u};
        fz_seed = fz_seed * 1664525u + 1013904223u;
        return f32(sp[(fz_seed >> 8) % (sizeof sp / sizeof sp[0])]);
    }
    return -2.0f + 4.0f * (float)(r & 0xffff) / 65536.0f;
}
void clean_ops_match_plain_ones() {
    int ran_new = 0, ran_old = 0, total = 0, mism = 0;
    for (int round = 0; round < 60000; round++) {
        const bool wild = round % 4 != 0;
        const bool fz = (round >> 1) & 1;
        alignas(16) uint8_t frame[math::kRowsFrame] = {}, f_new[math::kRowsFrame], f_old[math::kRowsFrame];
        alignas(16) uint8_t rec[0x40 + 32 * 6] = {};
        alignas(16) uint8_t obj[0x100] = {};
        float imp[6] = {}, imp_new[6], imp_old[6];
        const bool f0 = round & 1;
        const unsigned n = round % 7 > 5 ? 0 : 1 + round % 5;
        uint16_t flags = (f0 ? 0x000 : 0x100) | ((round & 4) ? 4 : 0) | ((round & 8) ? 0x40 : 0);
        std::memcpy(rec, &flags, 2);
        rec[4] = (uint8_t)n, rec[5] = (round & 16) ? 0x40 : 0, rec[7] = (uint8_t)(round % 7);
        auto F = [&](uint8_t* b, unsigned off, int j, float v) { std::memcpy(b + off + 4 * j, &v, 4); };
        for (int j = 0; j < 4; j++) F(rec, 0x10, j, fz_pick(wild));
        if (!wild || (round & 3) == 1) F(rec, 0x10, 3, 0.5f + (float)(round % 5));
        for (unsigned i = 0; i < n; i++) {
            for (int j = 0; j < 8; j++) F(rec, 0x40 + 32 * i, j, fz_pick(wild));
            imp[i] = (round % 3 == 0 && i == 0) ? 0.0f : fz_pick(wild);
        }
        for (unsigned off : {0x3830u, 0x3860u, 0x3870u, 0x3880u, 0x3890u, 0x38a0u, 0x38c0u, 0x38e0u, 0x38f0u})
            for (int j = 0; j < 4; j++) F(frame, off, j, fz_pick(wild));
        for (int j = 0; j < 2; j++) F(frame, 0xd0, j, fz_pick(wild)), F(frame, 0xe0, j, fz_pick(wild));
        F(frame, 0x3910, 0, fz_pick(wild)), F(frame, 0x3910, 1, fz_pick(wild));
        F(obj, 0, 0, fz_pick(wild)), F(obj, 0xd0, 0, fz_pick(wild));
        const float v9[2] = {fz_pick(wild), fz_pick(wild)};
        const uint32_t mask_sum = (round & 32) ? 0xfffffffeu : 0u;
        std::memcpy(f_new, frame, sizeof frame), std::memcpy(f_old, frame, sizeof frame);
        std::memcpy(imp_new, imp, sizeof imp), std::memcpy(imp_old, imp, sizeof imp);
        uint32_t l_new = 0, l_old = 0;
        math::RowsWhy w;
        const bool a = f0 ? math::contact_rows_f0(f_new, rec, obj, imp_new, mask_sum, fz, &l_new, &w)
                          : math::contact_rows_100(f_new, rec, imp_new, v9, mask_sum, fz, &l_new, &w);
        const bool b = f0 ? refold::ref_rows_f0(f_old, rec, obj, imp_old, mask_sum, fz, &l_old, &w)
                          : refold::ref_rows_100(f_old, rec, imp_old, v9, mask_sum, fz, &l_old, &w);
        total++, ran_new += a, ran_old += b;
        if (a) {
            CHECK(b);   // (it never takes what the plain kernel gives up on)
            if (std::memcmp(f_new, f_old, sizeof frame) != 0 || std::memcmp(imp_new, imp_old, sizeof imp) != 0 || l_new != l_old) mism++;
        }
        CHECK(a || std::memcmp(f_new, frame, sizeof frame) == 0);   // (a give-up writes nothing)
    }
    CHECK(mism == 0);
    CHECK(ran_old > 5000 && ran_new + ran_old / 50 >= ran_old);   // (and gives up where the plain one does not on at most 2 % of the cases)
    // the deferred rows' search
    int sc_new = 0, sc_old = 0, sc_total = 0;
    for (int round = 0; round < 40000; round++) {
        const bool wild = round % 3 != 0, fz = (round >> 1) & 1;
        const unsigned n = round % 11;
        alignas(16) float pts[12 * 3];
        for (unsigned i = 0; i < 3 * n; i++) pts[i] = fz_pick(wild);
        const float v0[4] = {fz_pick(wild), fz_pick(wild), fz_pick(wild), 0};
        const float w = fz_pick(wild), thr = fz_pick(wild);
        uint64_t g_new = 99, g_old = 98;
        const bool a = math::deferred_scan(v0, w, thr, reinterpret_cast<const uint8_t*>(pts), n, fz, &g_new);
        const bool b = refold::ref_deferred_scan(v0, w, thr, reinterpret_cast<const uint8_t*>(pts), n, fz, &g_old);
        sc_total++, sc_new += a, sc_old += b;
        if (a) CHECK(b && g_new == g_old);
    }
    CHECK(sc_old > 1000 && sc_new + sc_old / 50 >= sc_old);
    std::fprintf(stderr, "clean operations: rows %d of %d taken by the plain kernels, %d by the new; scan %d of %d, %d\n", ran_old, total, ran_new, sc_old, sc_total, sc_new);
}

void contact_rows() {
    uint32_t seed = 777;
    auto rnd = [&](float lo, float hi) {
        seed = seed * 1664525u + 1013904223u;
        return lo + (hi - lo) * (float)(seed >> 8) / 16777216.0f;
    };
    int skipped_points = 0, updated_points = 0, clamped = 0;
    for (int round = 0; round < 3000; round++) {
        alignas(16) uint8_t frame[math::kRowsFrame] = {}, ref[math::kRowsFrame];
        alignas(16) uint8_t rec[0x40 + 32 * 5 + 16] = {};
        float imp[5] = {}, imp_ref[5] = {};
        auto F = [&](uint8_t* b, unsigned off) { return reinterpret_cast<float*>(b + off); };
        const unsigned n = round % 6 > 4 ? 0 : 1 + round % 5;
        uint16_t flags = 0x500 | ((round & 4) ? 4 : 0);
        std::memcpy(rec, &flags, 2);
        rec[4] = (uint8_t)n;
        rec[5] = (round & 8) ? 0x40 : 0;
        rec[7] = (uint8_t)(round % 7);
        for (int j = 0; j < 4; j++) F(rec, 0x10)[j] = rnd(-1, 1);
        F(rec, 0x10)[3] = rnd(0.5f, 4);
        for (unsigned i = 0; i < n; i++) {
            for (int j = 0; j < 8; j++) F(rec, 0x40 + 32 * i)[j] = rnd(-2, 2);
            F(rec, 0x40 + 32 * i)[3] = rnd(0.1f, 3);   // the effective mass
            F(rec, 0x40 + 32 * i)[7] = rnd(-2, 2);     // the target
            imp[i] = (round % 3 == 0 && i == 0) ? 0.0f : rnd(0, 2);
        }
        for (unsigned off : {0x3830u, 0x3860u, 0x3870u, 0x3880u, 0x3890u, 0x38e0u, 0x38f0u})
            for (int j = 0; j < 4; j++) F(frame, off)[j] = rnd(-3, 3);
        for (int j = 0; j < 2; j++) F(frame, 0xd0)[j] = rnd(-2, 0), F(frame, 0xe0)[j] = rnd(-4, -1);
        F(frame, 0x3910)[0] = rnd(-1, 1), F(frame, 0x3910)[1] = rnd(-1, 1);
        const float v9[2] = {rnd(0.5f, 2), rnd(0.5f, 2)};
        const uint32_t mask_sum = 0xfffffffeu;   // (as the guest's constant sums)
        std::memcpy(ref, frame, sizeof ref);
        std::memcpy(imp_ref, imp, sizeof imp);
        // the rows as plain scalar code
        float c30[4], c40[4], c50[4], c60[4];
        std::memcpy(c30, frame + 0x3860, 16), std::memcpy(c40, frame + 0x3870, 16);
        std::memcpy(c50, frame + 0x3880, 16), std::memcpy(c60, frame + 0x3890, 16);
        const float* N = F(rec, 0x10);
        const float* cb0 = F(frame, 0x38e0);
        const float* cc0 = F(frame, 0x38f0);
        const float* pr = F(frame, (flags & 4) ? 0xd0 : 0xe0);
        float pw[2] = {v9[0] * (float)rec[7] * N[3], v9[1] * (float)rec[7] * N[3]};
        float sum0 = 0, sum1 = 0;
        uint32_t flag = 0, w14 = 0;
        for (unsigned i = 0; i < n; i++) {
            const float* J0 = F(rec, 0x40 + 32 * i);
            const float* J1 = J0 + 4;
            float s[4];
            for (int j = 0; j < 4; j++) s[j] = N[j] * (c50[j] - c60[j]) + (c30[j] * J0[j] + c40[j] * J1[j]);
            const float dot = (s[0] + s[1]) + s[2];
            const float vel = F(frame, 0x3830)[i & 3] + dot, tgt = J1[3];
            w14 = vel >= tgt ? mask_sum : 0;
            const float a = imp_ref[i];
            if (w14 != 0 && a == 0.0f) { skipped_points++; continue; }
            updated_points++;
            const float diff = tgt - vel;
            float dr[2], dc[2];
            for (int j = 0; j < 2; j++) {
                const float e = diff * J0[3], pa = pr[j] * a;
                dr[j] = pa > e ? pa : e;
            }
            if (dr[0] > N[3]) flag = 0xffffffffu, clamped++;
            w14 = flag;
            for (int j = 0; j < 2; j++) dc[j] = dr[j] > N[3] ? pw[j] : dr[j];
            sum0 = dr[0] + sum0, sum1 = dc[0] + sum1;
            imp_ref[i] = a + dc[0];
            const float v31[4] = {dc[0], dc[1], dc[0], dc[1]};
            float m0[4], m1[4];
            for (int j = 0; j < 4; j++) m0[j] = v31[j] * cb0[j], m1[j] = v31[j] * cc0[j];
            float n0[4], n1[4];
            for (int j = 0; j < 4; j++) n0[j] = N[j] * m0[3], n1[j] = N[j] * m1[3];
            for (int j = 0; j < 4; j++) {
                c30[j] = J0[j] * m0[j] + c30[j];
                c40[j] = J1[j] * m1[j] + c40[j];
                c50[j] = c50[j] + n0[j];
                c60[j] = c60[j] - n1[j];
            }
        }
        const float nw2[2] = {N[3], N[3]};
        std::memcpy(ref + 0x37d8, nw2, 8), std::memcpy(ref + 0x37e0, pw, 8);
        std::memcpy(ref + 0x37e8, &sum0, 4), std::memcpy(ref + 0x37ec, &sum1, 4), std::memcpy(ref + 0x37f0, &flag, 4);
        const uint32_t b5 = rec[5] & 0x40u;
        std::memcpy(ref + 0x37f4, &b5, 4), std::memcpy(ref + 0x37f8, pr, 8);
        uint32_t last = 0;
        int why = 0;
        CHECK(hl_math_contact_rows(frame, rec, imp, v9, mask_sum, round & 1, &last, &why) == 1);
        for (unsigned i = 0; i < n; i++) CHECK(bits(imp[i]) == bits(imp_ref[i]));
        CHECK(std::memcmp(frame + 0x37d8, ref + 0x37d8, 0x28) == 0);
        float cc[4][4] = {};
        std::memcpy(cc[0], frame + 0x3860, 16), std::memcpy(cc[1], frame + 0x3870, 16);
        std::memcpy(cc[2], frame + 0x3880, 16), std::memcpy(cc[3], frame + 0x3890, 16);
        for (int j = 0; j < 4; j++)
            CHECK(bits(cc[0][j]) == bits(c30[j]) && bits(cc[1][j]) == bits(c40[j]) && bits(cc[2][j]) == bits(c50[j]) &&
                  bits(cc[3][j]) == bits(c60[j]));
        if (n) CHECK(last == w14);
    }
    CHECK(skipped_points > 50 && updated_points > 1000 && clamped > 50);
    // a record of another form, a NaN and a subnormal under FZ: it gives up having written nothing
    alignas(16) uint8_t frame[math::kRowsFrame] = {}, copy[math::kRowsFrame];
    alignas(16) uint8_t rec[0x40 + 32] = {};
    float imp[1] = {0.5f};
    const float v9[2] = {1, 1};
    uint16_t flags = 0x500;
    std::memcpy(rec, &flags, 2);
    rec[4] = 1;
    const float one = 1.0f;
    for (int j = 0; j < 12; j++) std::memcpy(rec + 0x10 + 4 * j, &one, 4);
    uint32_t last = 0;
    int why = 0;
    std::memcpy(copy, frame, sizeof frame);
    flags = 0x600;
    std::memcpy(rec, &flags, 2);
    CHECK(hl_math_contact_rows(frame, rec, imp, v9, 1, 0, &last, &why) == 0 && why == 1);
    flags = 0x540;
    std::memcpy(rec, &flags, 2);
    CHECK(hl_math_contact_rows(frame, rec, imp, v9, 1, 0, &last, &why) == 0 && why == 1);
    flags = 0x500;
    std::memcpy(rec, &flags, 2);
    const float nan = f32(0x7fc00000u);
    std::memcpy(frame + 0x3860, &nan, 4);
    CHECK(hl_math_contact_rows(frame, rec, imp, v9, 1, 0, &last, &why) == 0 && why == 3);
    std::memcpy(frame + 0x3860, &one, 4);
    const float sub = 1e-40f;
    std::memcpy(frame + 0x3830, &sub, 4);
    std::memcpy(copy, frame, sizeof frame);
    CHECK(hl_math_contact_rows(frame, rec, imp, v9, 1, 1, &last, &why) == 0 && why == 3);
    CHECK(std::memcmp(copy, frame, sizeof frame) == 0 && imp[0] == 0.5f);
}
// the contact solver's inline rows of a first-form record, bit 7 path (physics-loops.md 21): the kernel against plain scalar code
void contact_rows_f0() {
    uint32_t seed = 4242;
    auto rnd = [&](float lo, float hi) {
        seed = seed * 1664525u + 1013904223u;
        return lo + (hi - lo) * (float)(seed >> 8) / 16777216.0f;
    };
    int skipped = 0, updated = 0, two_bodies = 0;
    for (int round = 0; round < 3000; round++) {
        alignas(16) uint8_t frame[math::kRowsFrame] = {}, ref[math::kRowsFrame];
        alignas(16) uint8_t rec[0x40 + 32 * 5 + 16] = {};
        alignas(16) uint8_t obj[0xe0] = {};
        float imp[5] = {}, imp_ref[5] = {};
        auto F = [&](uint8_t* b, unsigned off) { return reinterpret_cast<float*>(b + off); };
        const unsigned n = round % 6 > 4 ? 0 : 1 + round % 5;
        const bool two = (round & 2) != 0;
        uint16_t flags = (uint16_t)(0x80 | ((round & 4) ? 4 : 0) | (two ? 0x40 : 0));
        std::memcpy(rec, &flags, 2);
        rec[4] = (uint8_t)n;
        rec[5] = (round & 8) ? 0x40 : 0;
        for (int j = 0; j < 4; j++) F(rec, 0x10)[j] = rnd(-1, 1);
        for (unsigned i = 0; i < n; i++) {
            for (int j = 0; j < 8; j++) F(rec, 0x40 + 32 * i)[j] = rnd(-2, 2);
            F(rec, 0x40 + 32 * i)[3] = rnd(0.1f, 3);
            F(rec, 0x40 + 32 * i)[7] = rnd(-2, 2);
            imp[i] = (round % 3 == 0 && i == 0) ? 0.0f : rnd(0, 2);
        }
        for (unsigned off : {0x3830u, 0x3860u, 0x3880u, 0x38a0u, 0x38c0u, 0x38e0u})
            for (int j = 0; j < 4; j++) F(frame, off)[j] = rnd(-3, 3);
        for (int j = 0; j < 2; j++) F(frame, 0xd0)[j] = rnd(-2, 0), F(frame, 0xe0)[j] = rnd(-4, -1);
        F(frame, 0x3910)[0] = rnd(-1, 1), F(frame, 0x3910)[1] = rnd(-1, 1);
        F(obj, 0)[0] = rnd(0.5f, 1.5f), F(obj, 0xd0)[0] = rnd(0.5f, 1.5f);
        const uint32_t mask_sum = 0xfffffffeu;
        std::memcpy(ref, frame, sizeof ref);
        std::memcpy(imp_ref, imp, sizeof imp);
        float V[4], W[4];
        std::memcpy(V, frame + 0x3860, 16), std::memcpy(W, frame + 0x3880, 16);
        const float* WB = F(frame, 0x38a0);
        const float* VB = F(frame, 0x38c0);
        const float* N = F(rec, 0x10);
        const float* m0 = F(frame, 0x38e0);
        const float* pr = F(frame, (flags & 4) ? 0xd0 : 0xe0);
        float t3910[2] = {F(frame, 0x3910)[0], F(frame, 0x3910)[1]};
        uint32_t w14 = 0;
        for (unsigned i = 0; i < n; i++) {
            const float* J = F(rec, 0x40 + 32 * i);
            const float tg = J[7];
            float s[4], vel, cmp;
            if (!two) {
                for (int j = 0; j < 4; j++) s[j] = N[j] * W[j] + V[j] * J[j];
                vel = F(frame, 0x3830)[i & 3] + ((s[0] + s[1]) + s[2]);
                cmp = tg;
            } else {
                for (int j = 0; j < 4; j++) s[j] = N[j] * (W[j] - WB[j]) + (V[j] - VB[j]) * J[j];
                vel = F(frame, 0x3830)[i & 3] + ((s[0] + s[1]) + s[2]);
                float s2[4];
                for (int j = 0; j < 4; j++) s2[j] = WB[j] * N[j] + VB[j] * J[j];
                const float dB = s2[2] + (s2[0] + s2[1]);
                const float e = (tg - dB) * F(obj, 0xd0)[0];
                const float g = e * F(obj, 0)[0];
                cmp = e < g ? e : g;
            }
            w14 = vel >= cmp ? mask_sum : 0;
            const float a = imp_ref[i];
            if (w14 != 0 && a == 0.0f) { skipped++; continue; }
            updated++;
            two_bodies += two;
            float dr[2];
            for (int j = 0; j < 2; j++) {
                const float e = (cmp - vel) * J[3], pa = pr[j] * a;
                dr[j] = pa > e ? pa : e;
            }
            imp_ref[i] = a + dr[0];
            t3910[0] = dr[0] + t3910[0], t3910[1] = dr[1] + t3910[1];
            const float q[4] = {dr[0], dr[1], dr[0], dr[1]};
            float mm[4];
            for (int j = 0; j < 4; j++) mm[j] = m0[j] * q[j];
            for (int j = 0; j < 4; j++) {
                V[j] = V[j] + J[j] * mm[j];
                W[j] = W[j] + N[j] * mm[3];
            }
        }
        const uint32_t zero = 0, b5 = rec[5] & 0x40u;
        std::memcpy(ref + 0x37f0, &zero, 4), std::memcpy(ref + 0x37e8, &zero, 4), std::memcpy(ref + 0x37ec, &zero, 4);
        std::memcpy(ref + 0x37f4, &b5, 4), std::memcpy(ref + 0x37f8, pr, 8);
        std::memcpy(ref + 0x3860, V, 16), std::memcpy(ref + 0x3880, W, 16), std::memcpy(ref + 0x3910, t3910, 8);
        uint32_t last = 0;
        int why = 0;
        CHECK(hl_math_contact_rows_f0(frame, rec, obj, imp, mask_sum, round & 1, &last, &why) == 1);
        for (unsigned i = 0; i < n; i++) CHECK(bits(imp[i]) == bits(imp_ref[i]));
        CHECK(std::memcmp(frame, ref, sizeof frame) == 0);
        if (n) CHECK(last == w14);
    }
    CHECK(skipped > 50 && updated > 1000 && two_bodies > 300);
    // a form with a friction kind, a NaN: it gives up having written nothing
    alignas(16) uint8_t frame[math::kRowsFrame] = {}, copy[math::kRowsFrame];
    alignas(16) uint8_t rec[0x40 + 32] = {}, obj[0xe0] = {};
    float imp[1] = {0.5f};
    uint16_t flags = 0x90;
    std::memcpy(rec, &flags, 2);
    rec[4] = 1;
    uint32_t last = 0;
    int why = 0;
    CHECK(hl_math_contact_rows_f0(frame, rec, obj, imp, 1, 0, &last, &why) == 0 && why == 1);
    flags = 0x80;
    std::memcpy(rec, &flags, 2);
    const float nan = f32(0x7fc00000u);
    std::memcpy(frame + 0x3860, &nan, 4);
    std::memcpy(copy, frame, sizeof frame);
    CHECK(hl_math_contact_rows_f0(frame, rec, obj, imp, 1, 0, &last, &why) == 0 && why == 3);
    CHECK(std::memcmp(copy, frame, sizeof frame) == 0 && imp[0] == 0.5f);
}
// the deferred rows' search loop (physics-loops.md 22): the kernel against a plain scan
void deferred_scan() {
    uint32_t seed = 99;
    auto rnd = [&](float lo, float hi) {
        seed = seed * 1664525u + 1013904223u;
        return lo + (hi - lo) * (float)(seed >> 8) / 16777216.0f;
    };
    int hits = 0, nones = 0;
    for (int round = 0; round < 3000; round++) {
        const uint64_t n = 1 + (uint64_t)(round % 11);
        float pts[11 * 3];
        for (auto& f : pts) f = rnd(-4, 4);
        const float v0[4] = {rnd(-1, 1), rnd(-1, 1), rnd(-1, 1), rnd(-1, 1)};
        const float w = rnd(-1, 1), thr = (round % 5 == 0) ? -100.0f : rnd(-3, 1);
        uint64_t ref = n;
        for (uint64_t j = 0; j < n; j++) {
            const float d = (v0[0] * pts[3 * j] + v0[1] * pts[3 * j + 1]) + (v0[2] * pts[3 * j + 2] + w);
            if (thr > d) { ref = j; break; }
        }
        uint64_t got = 12345;
        CHECK(hl_math_deferred_scan(v0, w, thr, pts, n, round & 1, &got) == 1);
        CHECK(got == ref);
        hits += ref < n, nones += ref == n;
    }
    CHECK(hits > 500 && nones > 300);
    // a NaN in a point the guest tests gives up; one past the first hit does not matter
    float pts[8 * 3] = {};
    for (auto& f : pts) f = 1.0f;
    const float v0[4] = {1, 1, 1, 1};
    uint64_t got = 0;
    pts[3 * 5] = f32(0x7fc00000u);
    CHECK(hl_math_deferred_scan(v0, 0.0f, 0.0f, pts, 8, 0, &got) == 0);
    pts[3 * 1 + 1] = -9.0f;   // (a point that hits before the NaN one)
    CHECK(hl_math_deferred_scan(v0, 0.0f, 0.0f, pts, 8, 0, &got) == 1 && got == 1);
}
}   // namespace


// ---- the body box's block form against its scalar one (physics-loops.md 31) ----
// body_box_update (blocks where the lanes allow) and body_box_update_scalar (every operation through the Guard) are given
// the same random inputs, ordinary, special (NaN, infinity, subnormal, zero, extreme) in a few lanes, on every path (moving or
// still, the three native shapes and the inline box, the growth branches, the stream records, the full block, the swept cast):
// the answers, the reasons of the declines and every byte of the results must be equal.
uint64_t bb_state = 0x853c49e6748fea9bull;
uint32_t bb_rnd() {
    bb_state = bb_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(bb_state >> 33);
}
float bb_unit() { return (float)(bb_rnd() & 0xffffff) / 16777216.0f; }
float bb_val(bool wild, float lo, float hi) {
    if (wild && bb_rnd() % 48 == 0) {
        static const uint32_t sp[] = {0x7fc00000u, 0x7f800000u, 0xff800000u, 0x00000001u, 0x007fffffu, 0x80000001u, 0x00800000u,
                                      0x7f7fffffu, 0x00000000u, 0x80000000u, 0x00800001u, 0x7f000000u, 0x7f800001u, 0x1f000000u,
                                      0x5f7f0000u, 0x1e000000u, 0x3f800000u, 0xbf800000u};
        return f32(sp[bb_rnd() % (sizeof sp / sizeof sp[0])]);
    }
    const uint32_t r = bb_rnd() % 40;
    if (r == 0) return 0.0f;
    if (r == 1) return -0.0f;
    return lo + (hi - lo) * bb_unit();
}

void body_box_fast_matches_scalar() {
    int total = 0, answered = 0, declined[(int)math::BodyDecline::count] = {}, moving_answered = 0, mism = 0;
    std::vector<float> verts(3 * 40);
    for (int round = 0; round < 400000; round++) {
        const bool wild = round % 3 != 0;
        math::BodyUpdateIn in;
        std::memset(&in, 0, sizeof in);
        math::Body& b = in.body;
        for (auto& row : b.xf.row)
            for (float& f : row) f = bb_val(wild, -1, 1);
        for (float& f : b.xf.hi) f = bb_val(wild, -300, 300);
        for (float& f : b.xf.lo) f = bb_val(wild, -1e-4f, 1e-4f);
        b.xf.hi[3] = bb_val(wild, 0.0f, 0.6f);
        for (float& f : b.orient) f = bb_val(wild, -1, 1);
        const int kind = round % 5;   // 0 other, 1 convex, 2 oriented box, 3 segment, 4 inline
        b.flags = (bb_rnd() % 4 == 0) ? 0 : 0x400;
        b.flags |= (uint16_t)((bb_rnd() % 3) ? 0 : 0x10);
        b.flags140 = kind == 4 ? 8 : 0;
        b.id = bb_rnd();
        b.at176 = ((uint64_t)bb_rnd() << 32) | bb_rnd();
        b.scale154 = (uint16_t)(wild && bb_rnd() % 30 == 0 ? bb_rnd() : 0x3c00 + bb_rnd() % 0x800);
        b.b156 = (uint8_t)bb_rnd();
        for (uint8_t& e : b.ext157) e = (uint8_t)bb_rnd();
        for (int k = 0; k < 3; k++) b.box_hi[k] = b.xf.hi[k] + (bb_rnd() % 4 ? 3.0f : -0.01f) + bb_val(wild, -1, 1);
        b.box_hi[3] = b.xf.hi[2] - 3.0f;
        b.box_lo[0] = b.xf.hi[0] - 3.0f, b.box_lo[1] = b.xf.hi[1] - 3.0f;
        if (bb_rnd() % 6 == 0)
            for (int k = 0; k < 3; k++) b.box_hi[k] = b.xf.hi[k] + 1;
        for (float& f : in.m48) f = bb_val(wild, 0, 2);
        for (float& f : in.m64) f = bb_val(wild, 0, 60);
        in.m80 = bb_val(wild, bb_rnd() % 4 ? 0.0f : -1.0f, 0.2f);
        for (float& f : in.m96) f = bb_val(wild, 0, 2);
        for (float& f : in.m104) f = bb_val(wild, 0, 2);
        for (float& f : in.m120) f = bb_val(wild, 0, 0.1f);
        in.r76 = bb_val(wild, 0, 0.1f);
        in.r32 = (bb_rnd() % 3 == 0 ? 0x80u : 0u) | (bb_rnd() % 3 == 0 ? 0x20000u : 0u) | (bb_rnd() % 5 == 0 ? 0x300u : 0u);
        for (int k = 0; k < 8; k++) in.prev[k] = bb_rnd() % 3 ? (k < 4 ? -500.0f : 500.0f) : bb_val(wild, -400, 400);
        for (float& f : in.orient) f = bb_val(wild, -1, 1);
        for (int k = 0; k < 3; k++) in.com[k] = bb_rnd() % 4 ? (double)bb_val(wild, -300, 300) : (double)b.xf.hi[k];
        const bool still = bb_rnd() % 5 == 0;
        for (float& f : in.s40) f = still ? 0.0f : bb_val(wild, -4, 4);
        if (!still && bb_rnd() % 4 == 0) in.s40[6] = in.s40[7] = in.s40[8] = 0.0f;   // (linear still, angular not)
        if (!still && bb_rnd() % 5 == 0) in.s40[9] = in.s40[10] = in.s40[11] = 0.0f;
        for (float& f : in.g80) f = bb_val(wild, 0, 0.1f);
        for (float& f : in.g96) f = bb_val(wild, 1, 20);
        for (float& f : in.g336) f = bb_val(wild, 0, 0.5f);
        for (float& f : in.g512) f = bb_val(wild, 0, 0.2f);
        for (float& f : in.g640) f = bb_val(wild, 0, 1);
        in.swept_on = bb_rnd() % 2 != 0;   // the swept cast: answered or declined, the fast and scalar forms must agree
        for (float& f : in.g1008) f = bb_val(wild, -1, 1);
        for (float& f : in.g1024) f = bb_val(wild, -1, 1);
        for (float& f : in.g1040) f = bb_val(wild, -1, 1);
        for (auto& tb : in.swept_tbl)
            for (uint8_t& v : tb) v = (uint8_t)(bb_rnd() % 18);
        in.shape_kind = kind == 4 ? 0 : kind;
        const int n = kind == 3 ? 2 : (int)(bb_rnd() % 41);
        for (int i = 0; i < 3 * 40; i++) verts[i] = bb_val(wild, -2, 2);
        in.vertices = verts.data();
        in.vertex_count = kind == 3 ? 2 : n;
        in.convex_radius = bb_val(wild, 0, 0.2f);
        in.radius_scale = (uint16_t)(0x3c00 + bb_rnd() % 0x400);
        alignas(16) float frame[4][4];
        for (auto& row : frame)
            for (float& f : row) f = bb_val(wild, 0, 3);
        in.box_frame = &frame[0][0];
        in.box_radius = bb_val(wild, 0, 0.2f);
        alignas(16) float start[4] = {f32(0x7f7fffeeu), f32(0x7f7fffeeu), f32(0x7f7fffeeu), f32(0x7f7fffeeu)};
        if (wild && bb_rnd() % 40 == 0) start[bb_rnd() % 4] = bb_val(true, -1, 1);
        in.vertex_start = start;
        in.has_ctx = bb_rnd() % 12 != 0;
        in.header1 = bb_rnd() % 25 == 0 ? 0x00fd0fd0u + (bb_rnd() % 3) * 16 : ((bb_rnd() % 100) << 16) | (32 + 16 * (bb_rnd() % 200));
        in.has_stream2 = bb_rnd() % 4 != 0;
        in.header2 = bb_rnd() % 25 == 0 ? 0x00fd0fd0u : ((bb_rnd() % 100) << 16) | (32 + 16 * (bb_rnd() % 200));
        in.same_block = bb_rnd() % 4 == 0;
        math::BodyUpdateOut oa, ob;
        std::memset(&oa, 0xa5, sizeof oa), std::memset(&ob, 0xa5, sizeof ob);
        math::BodyDecline wa = math::BodyDecline::count, wb = math::BodyDecline::count;
        const bool ra = math::body_box_update(in, oa, wa), rb = math::body_box_update_scalar(in, ob, wb);
        total++;
        bool same = ra == rb && wa == wb;
        if (ra && rb) {
            same = same && std::memcmp(&oa.body, &ob.body, sizeof oa.body) == 0 && std::memcmp(oa.written, ob.written, 192) == 0 &&
                   oa.append1 == ob.append1 && oa.append2 == ob.append2;
            if (same && oa.append1)
                same = oa.add1.at == ob.add1.at && oa.add1.header == ob.add1.header && oa.add1.len == ob.add1.len &&
                       std::memcmp(oa.add1.rec, ob.add1.rec, oa.add1.len) == 0;
            if (same && oa.append2)
                same = oa.add2.at == ob.add2.at && oa.add2.header == ob.add2.header && oa.add2.len == ob.add2.len &&
                       std::memcmp(oa.add2.rec, ob.add2.rec, oa.add2.len) == 0;
            answered++;
            if (b.flags & 0x400) moving_answered++;
        } else if (!ra && !rb) {
            declined[(int)wb]++;
        }
        if (!same) mism++;
        if (!same && mism < 4)
            std::printf("body box fast/scalar differ: round %d, kind %d, answers %d %d, why %d %d\n", round, kind, ra, rb, (int)wa, (int)wb);
    }
    std::printf("body box fast/scalar: %d inputs, %d answered (%d moving), declined: values %d shape %d cast %d no_ctx %d block_full %d, differences %d\n",
                total, answered, moving_answered, declined[(int)math::BodyDecline::values], declined[(int)math::BodyDecline::shape],
                declined[(int)math::BodyDecline::cast], declined[(int)math::BodyDecline::no_ctx],
                declined[(int)math::BodyDecline::block_full], mism);
    CHECK(mism == 0);
    CHECK(answered > 20000 && moving_answered > 15000 && declined[(int)math::BodyDecline::values] > 5000);
}

// the three shape kernels' blocks against their own scalar form (`blocks` false): the same answer and the same bytes
void shape_blocks_match_scalar() {
    int taken[3] = {}, total = 0, mism = 0;
    std::vector<float> verts(3 * 40);
    for (int round = 0; round < 300000; round++) {
        const bool wild = round % 3 != 0;
        math::PreciseTransform t;
        for (auto& row : t.row)
            for (float& f : row) f = bb_val(wild, -1, 1);
        for (float& f : t.hi) f = bb_val(wild, -300, 300);
        for (float& f : t.lo) f = bb_val(wild, -1e-4f, 1e-4f);
        for (float& f : verts) f = bb_val(wild, -2, 2);
        alignas(16) float start[4] = {math::f32(0x7f7fffeeu), math::f32(0x7f7fffeeu), math::f32(0x7f7fffeeu), math::f32(0x7f7fffeeu)};
        if (wild && bb_rnd() % 30 == 0) start[bb_rnd() % 4] = bb_val(true, -1, 1);
        alignas(16) float q[4][4];
        for (auto& row : q)
            for (float& f : row) f = bb_val(wild, -2, 2);
        const float gx[2] = {bb_val(wild, 0, 0.1f), bb_val(wild, 0, 0.1f)};
        const float radius = bb_val(wild, 0, 0.3f);
        const int kind = round % 3;
        math::Box x, y;
        std::memset(&x, 0x5a, sizeof x), std::memset(&y, 0x5a, sizeof y);
        bool ra, rb;
        if (kind == 0) {
            const int n = (int)(bb_rnd() % 41);
            ra = math::vertex_set_box(verts.data(), n, t, start, x, true);
            rb = math::vertex_set_box(verts.data(), n, t, start, y, false);
        } else if (kind == 1) {
            ra = math::segment_box(verts.data(), t, radius, x, true);
            rb = math::segment_box(verts.data(), t, radius, y, false);
        } else {
            ra = math::oriented_box_box(t, q, radius, gx, x, true);
            rb = math::oriented_box_box(t, q, radius, gx, y, false);
        }
        total++;
        taken[kind] += rb;
        if (ra != rb || std::memcmp(&x, &y, sizeof x) != 0) {
            if (++mism < 4) std::printf("shape blocks differ: round %d kind %d answers %d %d\n", round, kind, ra, rb);
        }
    }
    std::printf("shape blocks/scalar: %d inputs, answered vertex set %d segment %d oriented box %d, differences %d\n", total, taken[0],
                taken[1], taken[2], mism);
    CHECK(mism == 0 && taken[0] > 5000 && taken[1] > 5000 && taken[2] > 5000);
}

// ---- the two shape boxes that end in 0x80825860, against a register-for-register twin (PHYS-L) ----
// The twin follows the guest's sequence on four-lane registers (as the helper uses them, shuffles written out), every
// operation through the Guard; the production functions are written lane-wise. Both must agree on the answer and every byte.
namespace twin {
struct V {
    float f[4];
};
V vop(math::Guard& g, int op, V a, V b, int lanes = 4) {   // 0 add, 1 sub, 2 mul
    V r = {{0, 0, 0, 0}};
    for (int i = 0; i < lanes; i++) r.f[i] = op == 0 ? g.add(a.f[i], b.f[i]) : op == 1 ? g.sub(a.f[i], b.f[i]) : g.mul(a.f[i], b.f[i]);
    return r;
}
V dupe(float x) { return {{x, x, x, x}}; }
V babs(V a) {
    for (float& f : a.f) f = math::f32(math::bits(f) & 0x7fffffffu);
    return a;
}
V row(const math::PreciseTransform& B, int r) { return {{B.row[r][0], B.row[r][1], B.row[r][2], B.row[r][3]}}; }
// 0x80825860 on the registers v0 = min, v1 = max
bool helper(math::Guard& g, const math::PreciseTransform& B, V v0, V v1, const float g80[2], const float g336[2], math::Box& out) {
    V v2 = {{0, 0, 0, 0}};   // the guest's compare: lane i all ones where the minimum is above the maximum
    for (int i = 0; i < 4; i++) v2.f[i] = v0.f[i] > v1.f[i] ? math::f32(0xffffffffu) : 0.0f;
    if ((math::bits(v2.f[0]) | math::bits(v2.f[1]) | math::bits(v2.f[2])) != 0) {
        std::memcpy(out.min, v0.f, 16), std::memcpy(out.max, v1.f, 16);
        return true;
    }
    for (int r = 0; r < 3; r++)
        for (float f : B.row[r]) g.in(f);
    for (float f : B.hi) g.in(f);
    for (float f : B.lo) g.in(f);
    g.in(g80[0]), g.in(g80[1]), g.in(g336[0]), g.in(g336[1]);
    const V pair336 = {{g336[0], g336[1], g336[0], g336[1]}}, pair80 = {{g80[0], g80[1], g80[0], g80[1]}};
    V s = vop(g, 0, v0, v1);
    V d = vop(g, 1, v1, v0);
    s = vop(g, 2, s, pair336);
    d = vop(g, 2, d, pair336);
    V r0 = row(B, 0), r1 = row(B, 1), r2 = row(B, 2);
    V v5 = babs(vop(g, 2, r1, dupe(d.f[1])));
    V v4 = babs(vop(g, 2, r0, dupe(d.f[0])));
    V v0n = babs(vop(g, 2, r2, dupe(d.f[2])));
    V c1 = vop(g, 2, r0, dupe(s.f[0]));
    V c3 = vop(g, 2, r1, dupe(s.f[1]));
    V c2 = vop(g, 2, r2, dupe(s.f[2]));
    c1 = vop(g, 0, c1, c3);
    v4 = vop(g, 0, pair80, v4);
    v0n = vop(g, 0, v5, v0n);
    c1 = vop(g, 0, c2, c1);     // the rotated centre
    v0n = vop(g, 0, v4, v0n);   // the extents
    const double hi[4] = {(double)B.hi[0], (double)B.hi[1], (double)B.hi[2], (double)B.hi[3]};
    const double lo[4] = {(double)B.lo[0], (double)B.lo[1], (double)B.lo[2], (double)B.lo[2]};
    double P[4], L[4], H[4];
    for (int k = 0; k < 4; k++) {
        const double p = g.add(hi[k], lo[k]);
        P[k] = g.add(p, (double)c1.f[k]);
        L[k] = g.sub(P[k], (double)v0n.f[k]);
        H[k] = g.add(P[k], (double)v0n.f[k]);
    }
    for (int k = 0; k < 4; k++) {
        out.min[k] = g.narrow(math::outward_min_bits(L[k]));
        out.max[k] = g.narrow(math::outward_max_bits(H[k]));
    }
    return g.ok;
}
bool table(const float e[24], const math::PreciseTransform& B, const float g80[2], const float g336[2], math::Box& out) {
    math::Guard g;
    for (int i = 0; i < 24; i++) g.in(e[i]);
    if (!g.ok) return false;
    auto pass = [&](int base, bool mx, V& r) {   // three float4 at entry + base, + 32, + 64: x, y, z, w rows then max / min
        const float* q[3] = {e + base / 4, e + base / 4 + 8, e + base / 4 + 16};
        V x = {{q[0][0], q[1][0], q[2][0], 0}}, y = {{q[0][1], q[1][1], q[2][1], 0}}, z = {{q[0][2], q[1][2], q[2][2], 0}},
          w = {{q[0][3], q[1][3], q[2][3], 0}};
        for (int i = 0; i < 4; i++) {
            const float a = mx ? math::fmax(x.f[i], y.f[i]) : math::fmin(x.f[i], y.f[i]);
            const float b = mx ? math::fmax(z.f[i], w.f[i]) : math::fmin(z.f[i], w.f[i]);
            r.f[i] = mx ? math::fmax(a, b) : math::fmin(a, b);
        }
    };
    V vmax, vmin;
    pass(16, true, vmax);
    pass(0, false, vmin);
    return helper(g, B, vmin, vmax, g80, g336, out);
}
bool scaled(const float s[6], uint16_t sc, const math::PreciseTransform& B, const float g80[2], const float g96[3], const float g336[2],
            math::Box& out) {
    math::Guard g;
    for (int i = 0; i < 6; i++) g.in(s[i]);
    for (int i = 0; i < 3; i++) g.in(g96[i]);
    const float h = math::f32((uint32_t)sc << 16);
    g.in(h);
    if (!g.ok) return false;
    const V v0 = {{s[0], s[1], s[2], s[3]}}, v1 = {{s[4], s[5], s[3], s[3]}};
    math::Box r;
    if (!helper(g, B, v1, v0, g80, g336, r)) return false;
    V mn = row(B, 0), mx = row(B, 1), r2 = row(B, 2);
    const V box1 = {{r.min[0], r.min[1], r.min[2], r.min[3]}}, box2 = {{r.max[0], r.max[1], r.max[2], r.max[3]}};
    mx = vop(g, 2, mx, mx), r2 = vop(g, 2, r2, r2), mn = vop(g, 2, mn, mn);
    const V a = {{mn.f[0], mx.f[0], mn.f[2], mx.f[2]}};
    V lo2 = {{mn.f[1], mx.f[1], 0, 0}};
    lo2 = vop(g, 0, lo2, a, 2);
    const V hi2 = {{a.f[2], a.f[3], a.f[0], a.f[1]}};
    lo2 = vop(g, 0, hi2, lo2, 2);
    V f1 = {{g.add(r2.f[0], r2.f[1]), g.add(r2.f[0], r2.f[1]), 0, 0}};
    f1 = vop(g, 0, f1, V{{r2.f[2], r2.f[2], 0, 0}}, 2);
    const V v = {{lo2.f[0], lo2.f[1], f1.f[0], f1.f[1]}};
    const float gap = math::f32(0x38d1b717u);
    bool ok = true;
    for (int k = 0; k < 3; k++) ok = ok && gap >= math::fabs_bits(g.sub(v.f[k], g96[k]));
    if (!g.ok) return false;
    if (ok) {
        g.in(g336[0]), g.in(g336[1]);
        const V sum = vop(g, 0, box1, box2);
        const V c = vop(g, 2, sum, V{{g336[0], g336[1], g336[0], g336[1]}});
        const V lo = vop(g, 1, c, dupe(h)), hi = vop(g, 0, c, dupe(h));
        for (int k = 0; k < 4; k++) {
            r.min[k] = math::fmax(box1.f[k], lo.f[k]);
            r.max[k] = math::fmin(box2.f[k], hi.f[k]);
        }
        if (!g.ok) return false;
    }
    out = r;
    return true;
}
}   // namespace twin

void shape_boxes_match_the_register_twin() {
    int answered[2] = {}, passed[2] = {}, clipped = 0, total = 0, mism = 0;
    for (int round = 0; round < 400000; round++) {
        const bool wild = round % 3 != 0;
        math::PreciseTransform t;
        for (auto& row : t.row)
            for (float& f : row) f = bb_val(wild, -1, 1);
        for (float& f : t.hi) f = bb_val(wild, -300, 300);
        for (float& f : t.lo) f = bb_val(wild, -1e-4f, 1e-4f);
        const float g80[2] = {bb_val(wild, 0, 0.1f), bb_val(wild, 0, 0.1f)};
        const float g336[2] = {wild && bb_rnd() % 4 == 0 ? bb_val(true, 0, 1) : 0.5f, 0.5f};
        const float g96[3] = {1.0f, 1.0f, 1.0f};
        math::Box x, y;
        std::memset(&x, 0x5a, sizeof x), std::memset(&y, 0x5a, sizeof y);
        bool ra, rb;
        const int kind = round & 1;
        if (kind == 0) {
            float e[24];
            for (float& f : e) f = bb_val(wild, -5, 5);
            ra = math::table_shape_box(e, t, g80, g336, x);
            rb = twin::table(e, t, g80, g336, y);
            passed[0] += ra && (x.min[0] > x.max[0] || x.min[1] > x.max[1] || x.min[2] > x.max[2]);
        } else {
            float s[6];
            for (float& f : s) f = bb_val(wild, -5, 5);
            const uint16_t sc = (uint16_t)(bb_rnd() % 4 ? 0x3f80 + (bb_rnd() % 0x300) : bb_rnd());
            if (round % 4 == 1) {   // unit rows and corners make the clip's condition true
                t.row[2][0] = 1.0f, t.row[2][1] = 0.0f, t.row[2][2] = 0.0f;
                s[0] = 1, s[1] = 0, s[2] = 0, s[4] = -1, s[5] = 0;
            }
            ra = math::scaled_shape_box(s, sc, t, g80, g96, g336, x);
            rb = twin::scaled(s, sc, t, g80, g96, g336, y);
            passed[1] += ra && (s[4] > s[0] || s[5] > s[1] || s[3] > s[2]);
            clipped += ra && round % 4 == 1;
        }
        total++;
        answered[kind] += rb;
        if (ra != rb || (ra && std::memcmp(&x, &y, sizeof x) != 0)) {
            if (++mism < 4) std::printf("shape box differs from the twin: round %d kind %d answers %d %d\n", round, kind, ra, rb);
        }
    }
    std::printf("shape boxes/twin: %d inputs, answered table %d scaled %d (passed through %d, %d; clip tried %d), differences %d\n", total,
                answered[0], answered[1], passed[0], passed[1], clipped, mism);
    CHECK(mism == 0 && answered[0] > 20000 && answered[1] > 20000);
}

void cloth_collide1() {
    // Collide mode 1's two push loops (docs physics-loops.md 36) against a plain scalar twin written from the specification:
    // for every candidate, every edge (or segment) and every weight sample, the sample point's closest point on the capsule's
    // segment, the penetration, and the push along the triangle's unit normal (edge family) or the direction from the closest
    // point (segment family); each operation one rounding in the guest's order, each push seen by the next.
    Rng r;
    int pushes = 0, answered = 0;
    auto inv_sqrt = [](float l) {
        const float r0 = math::f32(math::rsqrte_bits(math::bits(l)));
        auto step = [&](float x) { return (float)((3.0 - (double)l * (double)x) / 2.0); };   // (one rounding of a fused sum)
        const float r1 = r0 * step(r0 * r0);
        return r1 * step(r1 * r1);
    };
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (int trial = 0; trial < 300; trial++) {
        const int np = 24;
        std::vector<float> P(4 * np), data(4 * np);
        for (int i = 0; i < np; i++) {
            for (int l = 0; l < 3; l++) P[4 * i + l] = r.uniform(-1.0f, 1.0f);
            P[4 * i + 3] = nan;
            data[4 * i + 2] = r.uniform(0.0f, 0.2f);
        }
        const int nrec = 8;
        std::vector<uint8_t> t310(2 * np), t2b0(6 * nrec), t2a0(6 * 16), t270(4 * 8), t260(8 * 32), t300(2 * np), t290(6 * nrec),
            t280(4 * 16), t250(4 * 8), t240(4 * 32);
        auto put16 = [](std::vector<uint8_t>& v, size_t at, uint32_t x) { v[at] = (uint8_t)x; v[at + 1] = (uint8_t)(x >> 8); };
        auto putf = [](std::vector<uint8_t>& v, size_t at, float x) { std::memcpy(v.data() + at, &x, 4); };
        for (int i = 0; i < np; i++) {
            put16(t310, 2 * i, r.next() % 4 == 0 ? 0xffff : r.next() % nrec);
            put16(t300, 2 * i, r.next() % 4 == 0 ? 0xffff : r.next() % nrec);
        }
        for (int k = 0; k < nrec; k++) {
            put16(t2b0, 6 * k + 2, r.next() % 14);
            t2b0[6 * k + 4] = (uint8_t)(r.next() % 4);
            put16(t290, 6 * k + 2, r.next() % 14);
            t290[6 * k + 4] = (uint8_t)(r.next() % 4);
        }
        for (int k = 0; k < 16; k++) {
            put16(t2a0, 6 * k, r.next() % np);
            put16(t2a0, 6 * k + 2, r.next() % np);
            put16(t2a0, 6 * k + 4, r.next() % 8);
            put16(t280, 4 * k, r.next() % np);
            put16(t280, 4 * k + 2, r.next() % 8);
        }
        for (int k = 0; k < 8; k++) {
            put16(t270, 4 * k, r.next() % 28);
            t270[4 * k + 2] = (uint8_t)(r.next() % 4);
            put16(t250, 4 * k, r.next() % 28);
            t250[4 * k + 2] = (uint8_t)(r.next() % 4);
        }
        for (int k = 0; k < 32; k++) {
            putf(t260, 8 * k, r.uniform(0.0f, 1.0f));
            putf(t260, 8 * k + 4, r.uniform(0.0f, 1.0f));
            putf(t240, 4 * k, r.uniform(0.0f, 1.0f));
        }
        std::vector<uint16_t> list;
        for (int i = 0; i < np; i++)
            if (r.next() % 3) list.push_back((uint16_t)i);
        hl_math_collide1 cp = {};
        cp.count = (int32_t)list.size();
        cp.list = list.data();
        cp.particles = P.data();
        cp.data = data.data();
        cp.margin_scale = r.uniform(0.5f, 1.5f);
        for (int l = 0; l < 3; l++) {
            cp.a[l] = r.uniform(-0.6f, 0.0f);
            cp.b[l] = r.uniform(0.0f, 0.6f);
        }
        cp.a[3] = 1.0f;
        cp.b[3] = 1.0f;
        float dd[3];
        for (int l = 0; l < 3; l++) dd[l] = cp.b[l] - cp.a[l];
        const float l2d = (dd[0] * dd[0] + dd[1] * dd[1]) + dd[2] * dd[2];
        cp.inv_l2 = 1.0f / l2d;
        cp.radius = r.uniform(0.05f, 0.4f);
        cp.t310 = t310.data(), cp.t2b0 = t2b0.data(), cp.t2a0 = t2a0.data(), cp.t270 = t270.data(), cp.t260 = t260.data();
        cp.t300 = t300.data(), cp.t290 = t290.data(), cp.t280 = t280.data(), cp.t250 = t250.data(), cp.t240 = t240.data();
        cp.segments = trial % 4 != 0;
        cp.fz = 1;
        std::vector<float> Q = P;
        auto rd16 = [](const std::vector<uint8_t>& v, size_t at) { return (uint32_t)v[at] | ((uint32_t)v[at + 1] << 8); };
        auto rdf = [](const std::vector<uint8_t>& v, size_t at) { float x; std::memcpy(&x, v.data() + at, 4); return x; };
        int twin_pushes = 0;
        bool twin_degenerate = false;
        auto probe = [&](const float* x, float th, float* g, float& inv, float& pen) {
            float m[3], t, c[3];
            for (int l = 0; l < 3; l++) m[l] = (cp.b[l] - cp.a[l]) * (x[l] - cp.a[l]);
            t = ((m[0] + m[1]) + m[2]) * cp.inv_l2;
            if (t > 1.0f) t = 1.0f;
            else if (t < 0.0f) t = 0.0f;
            for (int l = 0; l < 3; l++) {
                c[l] = cp.a[l] + (cp.b[l] - cp.a[l]) * t;
                g[l] = x[l] - c[l];
            }
            const float l2 = (g[0] * g[0] + g[1] * g[1]) + g[2] * g[2];
            inv = l2 > math::f32(0x007fffffu) ? inv_sqrt(l2) : 0.0f;
            pen = (l2 * inv - cp.radius) - th;
            return pen < 0.0f;
        };
        for (int k = 0; k < cp.count; k++) {   // the edge family
            const uint32_t i = list[k];
            const uint32_t t0 = rd16(t310, 2 * i);
            if (t0 == 0xffff || !t2b0[6 * t0 + 4]) continue;
            const float th = cp.margin_scale * data[4 * i + 2];
            for (uint32_t j = 0; j < t2b0[6 * t0 + 4]; j++) {
                const uint32_t e = (rd16(t2b0, 6 * t0 + 2) + j) & 0xffff;
                const uint32_t ia = rd16(t2a0, 6 * e), ib = rd16(t2a0, 6 * e + 2), ks = rd16(t2a0, 6 * e + 4);
                const uint32_t ns = t270[4 * ks + 2];
                if (!ns) continue;
                float u[3], w[3];
                for (int l = 0; l < 3; l++) {
                    u[l] = Q[4 * ia + l] - Q[4 * i + l];
                    w[l] = Q[4 * ib + l] - Q[4 * i + l];
                }
                const float cz = u[0] * w[1] - w[0] * u[1], cx = u[1] * w[2] - w[1] * u[2], cy = u[2] * w[0] - w[2] * u[0];
                for (uint32_t s = 0; s < ns; s++) {
                    const uint32_t wi = (rd16(t270, 4 * ks) + s) & 0xffff;
                    const float a0 = rdf(t260, 8 * wi), a1 = rdf(t260, 8 * wi + 4);
                    float x[3], g[3], inv, pen;
                    for (int l = 0; l < 3; l++) x[l] = (Q[4 * i + l] + u[l] * a0) + w[l] * a1;
                    if (!probe(x, th, g, inv, pen)) continue;
                    const float nn2 = cz * cz + (cx * cx + cy * cy);
                    if (!(nn2 > math::f32(0x007fffffu))) {
                        twin_degenerate = true;
                        continue;
                    }
                    const float in = inv_sqrt(nn2);
                    const float nrm[3] = {cx * in, cy * in, cz * in};
                    const float dot = ((g[0] * inv) * nrm[0] + (g[1] * inv) * nrm[1]) + (g[2] * inv) * nrm[2];
                    for (int l = 0; l < 3; l++) Q[4 * i + l] = Q[4 * i + l] - pen * (dot < 0.0f ? -nrm[l] : nrm[l]);
                    twin_pushes++;
                }
            }
        }
        if (cp.segments)
            for (int k = 0; k < cp.count; k++) {   // the segment family
                const uint32_t i = list[k];
                const uint32_t t0 = rd16(t300, 2 * i);
                if (t0 == 0xffff || !t290[6 * t0 + 4]) continue;
                const float th = cp.margin_scale * data[4 * i + 2];
                for (uint32_t j = 0; j < t290[6 * t0 + 4]; j++) {
                    const uint32_t e = (rd16(t290, 6 * t0 + 2) + j) & 0xffff;
                    const uint32_t ia = rd16(t280, 4 * e), ks = rd16(t280, 4 * e + 2);
                    const uint32_t ns = t250[4 * ks + 2];
                    if (!ns) continue;
                    float u[3];
                    for (int l = 0; l < 3; l++) u[l] = Q[4 * ia + l] - Q[4 * i + l];
                    for (uint32_t s = 0; s < ns; s++) {
                        const float a0 = rdf(t240, 4 * ((rd16(t250, 4 * ks) + s) & 0xffff));
                        float x[3], g[3], inv, pen;
                        for (int l = 0; l < 3; l++) x[l] = Q[4 * i + l] + u[l] * a0;
                        if (!probe(x, th, g, inv, pen)) continue;
                        for (int l = 0; l < 3; l++) Q[4 * i + l] = Q[4 * i + l] - (g[l] * inv) * pen;
                        twin_pushes++;
                    }
                }
            }
        const std::vector<float> P0 = P;
        const int why = hl_math_collide1_apply(&cp);
        if (why == 2) {   // (a degenerate triangle at a push: nothing written)
            CHECK(twin_degenerate && std::memcmp(P.data(), P0.data(), 4 * np * 4) == 0);
            continue;
        }
        if (why) {   // (a value outside the rules: nothing written)
            CHECK(std::memcmp(P.data(), P0.data(), 4 * np * 4) == 0);
            continue;
        }
        CHECK(!twin_degenerate);
        answered++;
        pushes += cp.pushed;
        CHECK(cp.pushed == twin_pushes);
        for (int i = 0; i < np; i++) {
            CHECK(std::memcmp(P.data() + 4 * i, Q.data() + 4 * i, 12) == 0);
            CHECK(P[4 * i + 3] != P[4 * i + 3]);   // (the fourth lane's NaN carried)
        }
    }
    CHECK(pushes > 200 && answered > 150);
    // a value outside the rules (an infinite particle) is declined and nothing is written
    {
        std::vector<float> P(8, 0.0f), data(8, 0.0f);
        P[3] = P[7] = nan;
        P[0] = std::numeric_limits<float>::infinity();
        std::vector<uint16_t> list = {0};
        uint8_t t310[2] = {0, 0}, t2b0[6] = {0, 0, 0, 0, 1, 0}, t2a0[6] = {1, 0, 1, 0, 0, 0}, t270[4] = {0, 0, 1, 0}, t260[8] = {};
        const float t260f[2] = {0.5f, 0.5f};
        std::memcpy(t260, t260f, 8);
        hl_math_collide1 cp = {};
        cp.count = 1, cp.list = list.data(), cp.particles = P.data(), cp.data = data.data(), cp.margin_scale = 1.0f;
        cp.b[0] = 1.0f, cp.radius = 0.3f, cp.inv_l2 = 1.0f, cp.fz = 1;
        cp.t310 = t310, cp.t2b0 = t2b0, cp.t2a0 = t2a0, cp.t270 = t270, cp.t260 = t260;
        const uint8_t none[16] = {};
        cp.t300 = cp.t290 = cp.t280 = cp.t250 = cp.t240 = none;
        const std::vector<float> P0 = P;
        CHECK(hl_math_collide1_apply(&cp) != 0 && std::memcmp(P.data(), P0.data(), 32) == 0);
    }
}

bool quiet_nan_word(uint32_t w) { return (w & 0x7fc00000u) == 0x7fc00000u; }

void cloth_collide1_clean_form() {
    // Collide mode 1's clean-operation form (docs physics-loops.md 40) against the plain form (every operation NaN-carrying, the
    // form the replay check validated against the guest's instruction stream): for random tables and particles whose fourth
    // lane takes every kind of value (quiet NaNs of other signs and payloads, signalling NaNs, finite numbers, infinities),
    // whose other lanes and weights now and then hold a special value, and whose capsule's fourth lanes now and then differ,
    // the two forms must answer the same cases with the same bytes, FPSR bits, push counts and changed lists. When the clean
    // form answers, every particle's fourth lane is the very word it had (its payload and sign as they were).
    Rng r;
    const uint32_t lane3_kinds[] = {0x7fc00000u, 0xffc00000u, 0x7fc12345u, 0xffdeadbeu, 0x7fffffffu, 0x7f800001u, 0xff800123u,
                                    0x3f800000u, 0x00000000u, 0x7f800000u, 0x80000001u};
    const uint32_t odd_values[] = {0x7fc00000u, 0x7f800000u, 0xff800000u, 0x00000001u, 0x807fffffu, 0x00800000u, 0x7f7fffffu,
                                   0x80000000u, 0x00000000u, 0x7f800001u, 0x1e000000u, 0x5f000000u};
    auto l_special = [](Rng& rr) { return (int)(rr.next() % 3); };
    int by_mode[9] = {};
    int answered_fast = 0, answered_plain_only = 0, declined = 0, pushes = 0, mismatches = 0;
    for (int trial = 0; trial < 9000; trial++) {
        const int np = 20;
        std::vector<uint32_t> Pw(4 * np);
        std::vector<float> data(4 * np);
        const int mode = trial % 9;   // 0..2: every fourth lane quiet; 3: mixed kinds; 4: special values in lanes 0..2; 5: both; 6..8: mostly live fourth lanes (1.0 or another finite value) with some quiet NaNs, special values in 7 and 8
        for (int i = 0; i < np; i++) {
            for (int l = 0; l < 3; l++) {
                const float v = r.uniform(-1.0f, 1.0f);
                std::memcpy(&Pw[4 * i + l], &v, 4);
                if ((mode == 4 || mode == 5 || mode == 8) && r.next() % 40 == 0) Pw[4 * i + l] = odd_values[r.next() % 12];
            }
            const uint32_t quiet[] = {0x7fc00000u, 0xffc00000u, 0x7fc12345u, 0xffdeadbeu, 0x7fffffffu};
            Pw[4 * i + 3] = mode < 3 ? (mode == 0 ? 0x7fc00000u : quiet[r.next() % 5]) : lane3_kinds[r.next() % 11];
            if (mode == 5 && r.next() % 8 == 0) Pw[4 * i + 3] = quiet[r.next() % 5];
            if (mode >= 6) {
                const float live = r.next() % 4 ? 1.0f : r.uniform(-3.0f, 3.0f);
                std::memcpy(&Pw[4 * i + 3], &live, 4);
                if (r.next() % 10 == 0) Pw[4 * i + 3] = quiet[r.next() % 5];
                if (mode >= 7 && r.next() % 80 == 0) Pw[4 * i + 3] = lane3_kinds[r.next() % 11];
                if (mode >= 7 && r.next() % 60 == 0) Pw[4 * i + l_special(r)] = odd_values[r.next() % 12];
            }
            data[4 * i + 2] = r.uniform(0.0f, 0.2f);
        }
        const int nrec = 8;
        std::vector<uint8_t> t310(2 * np), t2b0(6 * nrec), t2a0(6 * 16), t270(4 * 8), t260(8 * 32), t300(2 * np), t290(6 * nrec),
            t280(4 * 16), t250(4 * 8), t240(4 * 32);
        auto put16 = [](std::vector<uint8_t>& v, size_t at, uint32_t x) { v[at] = (uint8_t)x; v[at + 1] = (uint8_t)(x >> 8); };
        auto putw = [](std::vector<uint8_t>& v, size_t at, uint32_t x) { std::memcpy(v.data() + at, &x, 4); };
        auto putf = [&](std::vector<uint8_t>& v, size_t at, float x) { uint32_t b; std::memcpy(&b, &x, 4); putw(v, at, b); };
        for (int i = 0; i < np; i++) {
            put16(t310, 2 * i, r.next() % 4 == 0 ? 0xffff : r.next() % nrec);
            put16(t300, 2 * i, r.next() % 4 == 0 ? 0xffff : r.next() % nrec);
        }
        for (int k = 0; k < nrec; k++) {
            put16(t2b0, 6 * k + 2, r.next() % 14);
            t2b0[6 * k + 4] = (uint8_t)(r.next() % 4);
            put16(t290, 6 * k + 2, r.next() % 14);
            t290[6 * k + 4] = (uint8_t)(r.next() % 4);
        }
        for (int k = 0; k < 16; k++) {
            put16(t2a0, 6 * k, r.next() % np);
            put16(t2a0, 6 * k + 2, r.next() % np);
            put16(t2a0, 6 * k + 4, r.next() % 8);
            put16(t280, 4 * k, r.next() % np);
            put16(t280, 4 * k + 2, r.next() % 8);
        }
        for (int k = 0; k < 8; k++) {
            put16(t270, 4 * k, r.next() % 28);
            t270[4 * k + 2] = (uint8_t)(r.next() % 4);
            put16(t250, 4 * k, r.next() % 28);
            t250[4 * k + 2] = (uint8_t)(r.next() % 4);
        }
        for (int k = 0; k < 32; k++) {
            putf(t260, 8 * k, r.uniform(0.0f, 1.0f));
            putf(t260, 8 * k + 4, r.uniform(0.0f, 1.0f));
            putf(t240, 4 * k, r.uniform(0.0f, 1.0f));
            if (mode >= 4 && r.next() % 60 == 0) putw(t260, 8 * k + 4 * (r.next() & 1), odd_values[r.next() % 12]);
            if (mode >= 4 && r.next() % 60 == 0) putw(t240, 4 * k, odd_values[r.next() % 12]);
        }
        std::vector<uint16_t> list;
        for (int i = 0; i < np; i++)
            if (r.next() % 3) list.push_back((uint16_t)i);
        hl_math_collide1 cp = {};
        cp.count = (int32_t)list.size();
        cp.list = list.data();
        cp.data = data.data();
        cp.margin_scale = r.uniform(0.5f, 1.5f);
        for (int l = 0; l < 3; l++) {
            cp.a[l] = r.uniform(-0.6f, 0.0f);
            cp.b[l] = r.uniform(0.0f, 0.6f);
        }
        cp.a[3] = r.next() % 8 == 0 ? 2.5f : 1.0f;
        cp.b[3] = r.next() % 16 == 0 ? -3.0f : cp.a[3];
        if (r.next() % 50 == 0) cp.b[3] = f32(0x7fc00000u);
        float dd[3];
        for (int l = 0; l < 3; l++) dd[l] = cp.b[l] - cp.a[l];
        cp.inv_l2 = 1.0f / ((dd[0] * dd[0] + dd[1] * dd[1]) + dd[2] * dd[2]);
        cp.radius = r.uniform(0.05f, 0.4f);
        if (mode >= 4 && r.next() % 30 == 0) std::memcpy(&cp.radius, &odd_values[r.next() % 12], 4);
        cp.t310 = t310.data(), cp.t2b0 = t2b0.data(), cp.t2a0 = t2a0.data(), cp.t270 = t270.data(), cp.t260 = t260.data();
        cp.t300 = t300.data(), cp.t290 = t290.data(), cp.t280 = t280.data(), cp.t250 = t250.data(), cp.t240 = t240.data();
        cp.segments = trial % 4 != 0;
        cp.fz = trial % 5 != 0;
        std::vector<uint32_t> Pa = Pw, Pb = Pw;
        hl_math_collide1 ca = cp, cb = cp;
        ca.particles = Pa.data(), ca.plain = 1;   // the plain form
        cb.particles = Pb.data(), cb.plain = 0;   // the default: the clean form first
        const int wa = hl_math_collide1_apply(&ca);
        int32_t na = 0, nb = 0;
        std::vector<uint32_t> la(hl_math_collide1_changed(&na), hl_math_collide1_changed(&na) + na);
        const int wb = hl_math_collide1_apply(&cb);
        std::vector<uint32_t> lb(hl_math_collide1_changed(&nb), hl_math_collide1_changed(&nb) + nb);
        bool same = wa == wb && Pa == Pb;
        if (!wa) same = same && ca.flags == cb.flags && ca.pushed == cb.pushed && ca.changed == cb.changed && la == lb;
        if (!same && ++mismatches < 4)
            std::printf("collide1 clean form differs from the plain one: trial %d mode %d why %d / %d flags %x / %x pushed %d / %d\n", trial,
                        mode, wa, wb, ca.flags, cb.flags, ca.pushed, cb.pushed);
        if (wa) {
            declined++;
            CHECK(!cb.fast && Pb == Pw);   // (declined: nothing written)
            continue;
        }
        if (cb.fast) {
            answered_fast++;
            by_mode[mode]++;
            pushes += cb.pushed;
            for (int i = 0; i < np; i++)   // (a quiet NaN fourth lane keeps its very word, payload and sign)
                if (quiet_nan_word(Pw[4 * i + 3])) CHECK(Pb[4 * i + 3] == Pw[4 * i + 3]);
        } else {
            answered_plain_only++;
        }
    }
    std::printf("collide1 clean form/plain: fast answered %d (%d pushes), plain only %d, declined %d, differences %d\n", answered_fast, pushes,
                answered_plain_only, declined, mismatches);
    std::printf("  fast answers by mode:");
    for (int m = 0; m < 9; m++) std::printf(" %d", by_mode[m]);
    std::puts("");
    for (int m : {0, 1, 2, 6, 7}) CHECK(by_mode[m] > 100);   // (quiet fourth lanes of every payload; live fourth lanes)
    CHECK(mismatches == 0 && answered_fast > 2000 && pushes > 5000 && answered_plain_only > 300 && declined > 50);
}

void cloth_capsule() {
    // The capsule contact against a plain scalar twin written from its specification (docs physics-loops.md 35): every
    // candidate in order, each operation one rounding in the guest's order; the groups of 16 take their clamp and bias
    // from the globals, the rest clamp to one; of the first two hits of a group of four the second one's friction goes
    // to the first one's previous position.
    Rng r;
    int total_hits = 0, multi_hits = 0, tail_hits = 0;
    auto sum3 = [](const float* v, bool z_first) { return z_first ? v[2] + (v[0] + v[1]) : (v[0] + v[1]) + v[2]; };
    auto inv_sqrt = [](float l) {
        const float r0 = math::f32(math::rsqrte_bits(math::bits(l)));
        auto step = [&](float x) { return (float)((3.0 - (double)l * (double)x) / 2.0); };   // (one rounding of a fused sum)
        const float r1 = r0 * step(r0 * r0);
        return r1 * step(r1 * r1);
    };
    for (int trial = 0; trial < 400; trial++) {
        const int n = trial % 5 == 0 ? 16 : 1 + (int)(r.next() % 40);
        const int np = 64;
        std::vector<float> P(4 * np), Q(4 * np), data(4 * np);
        const float nan = std::numeric_limits<float>::quiet_NaN();
        for (int i = 0; i < np; i++) {
            for (int l = 0; l < 3; l++) {
                P[4 * i + l] = r.uniform(-1.2f, 1.2f);
                Q[4 * i + l] = P[4 * i + l] + r.uniform(-0.05f, 0.05f);
            }
            P[4 * i + 3] = Q[4 * i + 3] = nan;
            data[4 * i + 2] = r.uniform(0.0f, 0.03f);
            data[4 * i + 3] = r.uniform(0.1f, 1.0f);
        }
        std::vector<uint16_t> list;
        for (int i = 0; i < np && (int)list.size() < n; i++)
            if (r.next() % 2 || np - i <= n - (int)list.size()) list.push_back((uint16_t)i);
        std::vector<float> first(n), second(n);
        for (int k = 0; k < n; k++) {
            first[k] = data[4 * list[k] + 2];
            second[k] = data[4 * list[k] + 3];
        }
        hl_math_capsule cp = {};
        cp.count = n;
        cp.list = list.data();
        cp.first = first.data();
        cp.second = second.data();
        cp.data = data.data();
        cp.particles = P.data();
        cp.previous = Q.data();
        for (int l = 0; l < 3; l++) {
            cp.a[l] = r.uniform(-0.6f, 0.6f);
            cp.b[l] = r.uniform(-0.6f, 0.6f);
            cp.pivot[l] = r.uniform(-1.0f, 1.0f);
            cp.vel[l] = r.uniform(-0.1f, 0.1f);
            cp.spin[l] = r.uniform(-0.1f, 0.1f);
        }
        cp.a[3] = cp.b[3] = 1.0f;
        cp.radius = r.uniform(0.15f, 0.7f);
        float len2 = 0.0f;
        {
            float d[3];
            for (int l = 0; l < 3; l++) d[l] = cp.b[l] - cp.a[l];
            len2 = (d[0] * d[0] + d[1] * d[1]) + d[2] * d[2];
        }
        cp.inv_l2 = 1.0f / len2;
        cp.factor = r.uniform(0.0f, 1.0f);
        float global[0x280 / 4] = {};
        for (int l = 0; l < 4; l++) {
            global[0x60 / 4 + l] = 1.0f;
            global[0x270 / 4 + l] = trial % 2 ? r.uniform(0.0f, 1e-4f) : 0.0f;
        }
        cp.global = global;
        cp.fz = 1;
        // the twin, on its own copies
        std::vector<float> P2 = P, Q2 = Q;
        const float* A = cp.a;
        float axis[4];
        for (int l = 0; l < 4; l++) axis[l] = cp.b[l] - A[l];
        struct Hit { int idx; float np[4], dq[4], q[4]; };
        auto contact = [&](int idx, const float* p, const float* q, const float* c, const float* d, float inv, float thick, float fric, Hit& h) {
            float nn[4], s[4], e[4], np_[4], sr[4], vs[4], rel[4], w[3], tang[4];
            for (int l = 0; l < 4; l++) nn[l] = d[l] * inv;
            for (int l = 0; l < 4; l++) s[l] = c[l] + nn[l] * cp.radius;
            for (int l = 0; l < 3; l++) e[l] = nn[l] * (p[l] - s[l]);
            const float pd = sum3(e, true);
            const float g = thick - pd;
            for (int l = 0; l < 4; l++) np_[l] = p[l] + nn[l] * g;
            for (int l = 0; l < 3; l++) sr[l] = s[l] - cp.pivot[l];
            sr[3] = 0.0f;
            const int ro[3] = {1, 2, 0};
            float raw[3];
            for (int l = 0; l < 3; l++) raw[l] = cp.spin[l] * sr[ro[l]] - sr[l] * cp.spin[ro[l]];
            const float cr[3] = {raw[1], raw[2], raw[0]};
            for (int l = 0; l < 3; l++) vs[l] = cp.vel[l] + cr[l];
            for (int l = 0; l < 3; l++) rel[l] = (np_[l] - q[l]) - vs[l] * cp.factor;
            rel[3] = nan;
            for (int l = 0; l < 3; l++) w[l] = nn[l] * rel[l];
            const float vn = sum3(w, false);
            for (int l = 0; l < 3; l++) tang[l] = rel[l] - nn[l] * vn;
            h.idx = idx;
            for (int l = 0; l < 3; l++) {
                h.np[l] = np_[l];
                h.dq[l] = tang[l] * fric;
                h.q[l] = q[l];
            }
        };
        const int groups = n >> 4;
        for (int gI = 0; gI < groups; gI++) {
            for (int quad = 0; quad < 4; quad++) {
                std::vector<Hit> hits;
                float dd[4][4], cc[4][4], pp[4][4], inv[4], l2[4], dot[4];
                for (int j = 0; j < 4; j++) {
                    const int k = 16 * gI + 4 * quad + j, idx = list[k];
                    for (int l = 0; l < 4; l++) pp[j][l] = P2[4 * idx + l];
                    float w[3];
                    for (int l = 0; l < 3; l++) w[l] = axis[l] * (pp[j][l] - A[l]);
                    dot[j] = sum3(w, true);
                }
                for (int j = 0; j < 4; j++) {
                    float t = dot[j] * cp.inv_l2;
                    t = math::fmax(t, 0.0f);
                    t = math::fmin(t, global[0x60 / 4 + j]);
                    float sq[3];
                    for (int l = 0; l < 4; l++) {
                        cc[j][l] = A[l] + axis[l] * t;
                        dd[j][l] = pp[j][l] - cc[j][l];
                    }
                    for (int l = 0; l < 3; l++) sq[l] = dd[j][l] * dd[j][l];
                    l2[j] = global[0x270 / 4 + j] + sum3(sq, true);
                    inv[j] = inv_sqrt(l2[j]);
                }
                for (int j = 0; j < 4; j++) {
                    const int k = 16 * gI + 4 * quad + j, idx = list[k];
                    const float dist = l2[j] * inv[j];
                    const float pen = (dist - cp.radius) - first[k];
                    if (pen < 0.0f) {
                        Hit h;
                        contact(idx, pp[j], &Q2[4 * idx], cc[j], dd[j], inv[j], first[k], second[k], h);
                        hits.push_back(h);
                    }
                }
                total_hits += (int)hits.size();
                multi_hits += hits.size() >= 2;
                for (size_t h = 0; h < hits.size(); h++) {
                    const Hit& x = hits[h];
                    for (int l = 0; l < 3; l++) P2[4 * x.idx + l] = x.np[l];
                    if (h == 1) continue;
                    for (int l = 0; l < 3; l++) {
                        float q = x.q[l] + x.dq[l];
                        if (h == 0 && hits.size() >= 2) q = hits[1].dq[l] + q;
                        Q2[4 * x.idx + l] = q;
                    }
                }
            }
        }
        for (int k = 16 * groups; k < n; k++) {
            const int idx = list[k];
            float pp[4], w[3], dd[4], cc[4], sq[3];
            for (int l = 0; l < 4; l++) pp[l] = P2[4 * idx + l];
            for (int l = 0; l < 3; l++) w[l] = axis[l] * (pp[l] - A[l]);
            float t = sum3(w, false) * cp.inv_l2;
            if (t < 0.0f) t = 0.0f;
            else if (t > 1.0f) t = 1.0f;
            for (int l = 0; l < 4; l++) {
                cc[l] = A[l] + axis[l] * t;
                dd[l] = pp[l] - cc[l];
            }
            for (int l = 0; l < 3; l++) sq[l] = dd[l] * dd[l];
            const float l2 = sum3(sq, false);
            const float inv = l2 > 0.0f ? inv_sqrt(l2) : 0.0f;   // (the largest subnormal is flushed to zero under FZ)
            const float dist = l2 * inv;
            const float thick = data[4 * idx + 2];
            if ((dist - cp.radius) - thick < 0.0f) {
                Hit h;
                contact(idx, pp, &Q2[4 * idx], cc, dd, inv, thick, data[4 * idx + 3], h);
                tail_hits++;
                for (int l = 0; l < 3; l++) {
                    P2[4 * idx + l] = h.np[l];
                    Q2[4 * idx + l] = h.q[l] + h.dq[l];
                }
            }
        }
        const int why = hl_math_cloth_capsule(&cp);
        CHECK(why == 0);
        for (int i = 0; i < np; i++) {
            CHECK(std::memcmp(P.data() + 4 * i, P2.data() + 4 * i, 12) == 0 && P[4 * i + 3] != P[4 * i + 3]);
            CHECK(std::memcmp(Q.data() + 4 * i, Q2.data() + 4 * i, 12) == 0 && Q[4 * i + 3] != Q[4 * i + 3]);
        }
    }
    CHECK(total_hits > 100 && multi_hits > 20 && tail_hits > 100);
    // declined, nothing written: a list that does not ascend, an infinite particle
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        float P[16], Q[16], data[16] = {}, global[0x280 / 4] = {};
        for (int i = 0; i < 4; i++) {
            P[4 * i] = 0.1f * i;
            P[4 * i + 1] = 0.05f;
            P[4 * i + 2] = 0.0f;
            P[4 * i + 3] = nan;
        }
        std::memcpy(Q, P, sizeof P);
        for (int l = 0; l < 4; l++) global[0x60 / 4 + l] = 1.0f;
        const uint16_t list[3] = {2, 1, 3};
        const float first[3] = {0, 0, 0}, second[3] = {0.5f, 0.5f, 0.5f};
        hl_math_capsule cp = {};
        cp.count = 3, cp.list = list, cp.first = first, cp.second = second, cp.data = data, cp.particles = P, cp.previous = Q;
        cp.b[0] = 1.0f, cp.radius = 0.3f, cp.inv_l2 = 1.0f, cp.factor = 0.5f, cp.global = global, cp.fz = 1;
        float P0[16];
        std::memcpy(P0, P, sizeof P);
        CHECK(hl_math_cloth_capsule(&cp) == 1 && std::memcmp(P, P0, sizeof P) == 0);
        const uint16_t asc[3] = {1, 2, 3};
        cp.list = asc;
        P[4 * 2] = std::numeric_limits<float>::infinity();
        std::memcpy(P0, P, sizeof P);
        CHECK(hl_math_cloth_capsule(&cp) == 2 && std::memcmp(P, P0, sizeof P) == 0);
    }
    // the end points: the twelve operations, against plain ones
    {
        float rec[16], tr[8], a[4], b[4];
        for (float& x : rec) x = r.uniform(-1.0f, 1.0f);
        for (float& x : tr) x = r.uniform(-1.0f, 1.0f);
        CHECK(hl_math_capsule_ends(rec, tr, 1, a, b) == 1);
        for (int l = 0; l < 4; l++) {
            const float pa = rec[12 + l] + (rec[8 + l] * tr[2] + (rec[l] * tr[0] + rec[4 + l] * tr[1]));
            const float pb = rec[12 + l] + (rec[8 + l] * tr[6] + (rec[l] * tr[4] + rec[4 + l] * tr[5]));
            CHECK(math::bits(a[l]) == math::bits(pa) && math::bits(b[l]) == math::bits(pb));
        }
        tr[0] = std::numeric_limits<float>::infinity();
        CHECK(hl_math_capsule_ends(rec, tr, 1, a, b) == 0);
    }
    // one over the squared length, the helper's arithmetic written out plainly (two refinements, squared, divided)
    for (int trial = 0; trial < 200; trial++) {
        float a[4], b[4], q = 0.0f;
        for (int l = 0; l < 3; l++) {
            a[l] = r.uniform(-1.0f, 1.0f);
            b[l] = a[l] + r.uniform(-1.0f, 1.0f);
        }
        a[3] = b[3] = 1.0f;
        float d[3];
        for (int l = 0; l < 3; l++) d[l] = b[l] - a[l];
        const float l2 = (d[0] * d[0] + d[1] * d[1]) + d[2] * d[2];
        const float r0 = math::f32(math::rsqrte_bits(math::bits(l2)));
        auto step = [&](float x) { return (float)((3.0 - (double)l2 * (double)x) / 2.0); };
        const float r1 = r0 * step(r0 * r0), r2 = r1 * step(r1 * r1);
        const float len = l2 * r2, want = 1.0f / (len * len);
        CHECK(hl_math_capsule_frame(a, b, 1, &q) == 1 && math::bits(q) == math::bits(want));
    }
    {
        float a[4] = {0, 0, 0, 1}, b[4] = {0, 0, 0, 1}, q;
        CHECK(hl_math_capsule_frame(a, b, 1, &q) == 0);   // (a zero length: the helper divides by zero)
    }
}

// ---- the collide step's candidate box (0x81b507e0, CLOTH-L1): the guest's register sequence written as named scalars against
// capsule_box. The twin is Arm's arithmetic lane by lane (a NaN operand returned quieted, the first operand's first; a signalling
// NaN, an infinity, a subnormal operand or tiny result under FZ: the twin gives up too); wherever the native box answers, every
// lane must be the twin's bits. No file of the game is needed: the start vector is random here ---
namespace box_twin {
struct Lane {
    bool ok = true;
};
uint32_t arm_bin(Lane& L, int op, uint32_t a, uint32_t b, bool fz) {   // 0 add, 1 sub, 2 mul
    const uint32_t qb = 0x00400000u;
    auto is_nan = [](uint32_t x) { return (x & 0x7fffffffu) > 0x7f800000u; };
    auto is_snan = [&](uint32_t x) { return is_nan(x) && !(x & qb); };
    auto is_sub = [](uint32_t x) { return (x & 0x7f800000u) == 0 && (x & 0x007fffffu); };
    if (is_snan(a) || is_snan(b)) {
        L.ok = false;
        return 0;
    }
    if (is_nan(a)) return a;
    if (is_nan(b)) return b;
    if (fz && (is_sub(a) || is_sub(b))) {
        L.ok = false;
        return 0;
    }
    const float x = math::f32(a), y = math::f32(b);
    const float r = op == 0 ? x + y : op == 1 ? x - y : x * y;
    const uint32_t rb = math::bits(r);
    if ((rb & 0x7f800000u) == 0x7f800000u) {   // an infinity made here (or an input one): the native rules give up
        L.ok = false;
        return 0;
    }
    if (fz && (rb & 0x7fffffffu) != 0 && (rb & 0x7fffffffu) <= 0x00800000u) {
        L.ok = false;
        return 0;
    }
    return rb;
}
uint32_t arm_minmax(Lane& L, bool lo, uint32_t a, uint32_t b, bool fz) {
    const uint32_t sign = 0x80000000u, qb = 0x00400000u;
    auto is_nan = [](uint32_t x) { return (x & 0x7fffffffu) > 0x7f800000u; };
    auto is_sub = [](uint32_t x) { return (x & 0x7f800000u) == 0 && (x & 0x007fffffu); };
    if ((is_nan(a) && !(a & qb)) || (is_nan(b) && !(b & qb))) {
        L.ok = false;
        return 0;
    }
    if (is_nan(a)) return a | qb;
    if (is_nan(b)) return b | qb;
    if (fz && (is_sub(a) || is_sub(b))) {
        L.ok = false;
        return 0;
    }
    if (!((a | b) & ~sign)) return lo ? (a | b) : (a & b);
    const bool less = ((a ^ b) & sign) ? !!(a & sign) : ((a & sign) ? a > b : a < b);
    return lo ? (less ? a : b) : (less ? b : a);
}
struct V {
    uint32_t w[4];
};
bool box(const float rec[16], const float tr[8], const float start[4], float radius, float margin, bool fz, float lo[4], float hi[4]) {
    Lane L;
    auto B = [&](const float* p) { V v; for (int i = 0; i < 4; i++) v.w[i] = math::bits(p[i]); return v; };
    const V r20 = B(rec), r30 = B(rec + 4), r40 = B(rec + 8), r50 = B(rec + 12), t20 = B(tr), t30 = B(tr + 4);
    auto vop = [&](int op, V a, V b) { V r{}; for (int i = 0; i < 4; i++) r.w[i] = arm_bin(L, op, a.w[i], b.w[i], fz); return r; };
    auto dup = [](V a, int k) { V r; for (int i = 0; i < 4; i++) r.w[i] = a.w[k]; return r; };
    V v6 = vop(2, r20, dup(t20, 0)), v7 = vop(2, r30, dup(t20, 1)), v2 = vop(2, r20, dup(t30, 0)), v3 = vop(2, r30, dup(t30, 1));
    v6 = vop(0, v6, v7);
    V v4 = vop(2, r40, dup(t20, 2)), v5 = vop(2, r40, dup(t30, 2));
    v2 = vop(0, v2, v3);
    v3 = vop(0, v4, v6);
    v2 = vop(0, v5, v2);
    v3 = vop(0, r50, v3);   // pa
    v2 = vop(0, r50, v2);   // pb
    V v0 = B(start), v1;
    for (int i = 0; i < 4; i++) v1.w[i] = v0.w[i] ^ 0x80000000u;
    for (int i = 0; i < 4; i++) v0.w[i] = arm_minmax(L, true, v0.w[i], v3.w[i], fz);
    for (int i = 0; i < 4; i++) v1.w[i] = arm_minmax(L, false, v1.w[i], v3.w[i], fz);
    for (int i = 0; i < 4; i++) v0.w[i] = arm_minmax(L, true, v0.w[i], v2.w[i], fz);
    for (int i = 0; i < 4; i++) v1.w[i] = arm_minmax(L, false, v1.w[i], v2.w[i], fz);
    const uint32_t m = arm_bin(L, 0, math::bits(radius), math::bits(margin), fz);
    for (int i = 0; i < 4; i++) v1.w[i] = arm_bin(L, 0, v1.w[i], m, fz);
    for (int i = 0; i < 4; i++) v0.w[i] = arm_bin(L, 1, v0.w[i], m, fz);
    for (int i = 0; i < 4; i++) {
        lo[i] = math::f32(v0.w[i]);
        hi[i] = math::f32(v1.w[i]);
    }
    return L.ok;
}
}   // namespace box_twin

void capsule_box_matches_the_register_twin() {
    Rng r;
    int total = 0, answered = 0, twin_answered = 0, diff = 0, nan_cases = 0, zero_cases = 0;
    for (int round = 0; round < 400000; round++) {
        float rec[16], tr[8], start[4];
        const int kind = round % 8;
        for (float& x : rec) x = r.pick(-50.0f, 50.0f);
        for (float& x : tr) x = r.pick(-2.0f, 2.0f);
        for (float& x : start) x = kind == 7 ? r.pick(-60.0f, 60.0f) : 3.0e38f;   // (the guest's is a huge float in every lane)
        float radius = r.pick(0.0f, 3.0f), margin = r.pick(-1.0f, 1.0f);
        if (kind == 1) rec[3] = rec[7] = rec[11] = rec[15] = tr[3] = tr[7] = std::numeric_limits<float>::quiet_NaN();   // the fourth lanes (particles hold a NaN there)
        if (kind == 2) rec[(size_t)(r.next() % 16)] = f32(kQNaN), nan_cases++;
        if (kind == 3) tr[(size_t)(r.next() % 8)] = f32(kSNaN);
        if (kind == 4) rec[(size_t)(r.next() % 16)] = (r.next() & 1) ? std::numeric_limits<float>::infinity() : 1.0e-40f;
        if (kind == 5) margin = (r.next() & 1) ? f32(kQNaN2) : 0.0f, zero_cases++;
        if (kind == 6) for (float& x : rec) x = r.next() % 3 == 0 ? 0.0f : (r.next() % 2 ? -0.0f : 1.0f);
        const bool fz = (round & 1) != 0;
        float lo[4], hi[4], lt[4], ht[4];
        for (int i = 0; i < 4; i++) lo[i] = hi[i] = f32(0xdeadbeefu);
        const int a = hl_math_capsule_box(rec, tr, start, radius, margin, fz ? 1 : 0, lo, hi);
        const bool b = box_twin::box(rec, tr, start, radius, margin, fz, lt, ht);
        total++;
        answered += a;
        twin_answered += b;
        if (a && !b) diff++;   // (the native answered something the twin gives up on)
        if (a && b)
            for (int i = 0; i < 4; i++)
                if (bits(lo[i]) != bits(lt[i]) || bits(hi[i]) != bits(ht[i])) diff++;
        if (!a)
            for (int i = 0; i < 4; i++) CHECK(bits(lo[i]) == 0xdeadbeefu && bits(hi[i]) == 0xdeadbeefu);   // (nothing written when declined)
    }
    std::printf("capsule box/twin: %d inputs, native answered %d, twin answered %d, differences %d (nan cases %d, zero cases %d)\n", total, answered,
                twin_answered, diff, nan_cases, zero_cases);
    CHECK(diff == 0);
    CHECK(answered > total / 4);
}

// ---- the guest's single-precision sine (0x85751760, CLOTH-L1): the optimised-routines sinf written from its source (a table
// of two coefficient sets, the quadrant by n & 3 and n & 2) against sinf_fast, which follows the guest's instruction stream.
// The 232 bytes of table are synthetic here (a sine-like polynomial with random low terms and our own layout of the guest's
// 112-byte sets); nothing of the game's is in the tree. Every float of the handled range of the sort that matters is tried:
// random bit patterns over all exponents, every boundary exponent, signed zeros and the special values ---
namespace sinf_twin {
struct Set {
    double sign[4], hpi_inv, hpi, c0, c1, c2, c3, c4, s1, s2, s3;
};
static_assert(sizeof(Set) == 112, "the guest's set is 112 bytes");
float poly(double x, double x2, const Set& p, int n, bool* inexact) {
    double r;
    if ((n & 1) == 0) {
        const double x3 = x * x2;
        const double s1 = std::fma(x2, p.s3, p.s2);   // p.s2 + x2 p.s3, fused as the guest's FMADD
        const double x7 = x3 * x2;
        const double s = std::fma(x3, p.s1, x);
        r = std::fma(x7, s1, s);
    } else {
        const double x4 = x2 * x2;
        const double c2 = std::fma(x2, p.c4, p.c3);
        const double c1 = std::fma(x2, p.c1, p.c0);
        const double x6 = x2 * x4;
        const double c = std::fma(x4, p.c2, c1);
        r = std::fma(x6, c2, c);
    }
    const float f = (float)r;
    *inexact = (double)f != r;
    return f;
}
// 0: declined (outside the handled range), 1: value, 2: unchanged
int sinf_source(const Set t[2], float y, float* out, bool* inexact) {
    const uint32_t b = math::bits(y), top = (b >> 20) & 0x7ff;
    const double x = (double)y;
    *inexact = false;
    if (top < 1012) {
        if (top < 920) {
            if (top > 7 || y == 0.0f) return 2;
            return 0;
        }
        *out = poly(x, x * x, t[0], 0, inexact);
    } else if (top < 1071) {
        const double q = x * t[0].hpi_inv;
        double rq = std::round(q);
        const long long n = (long long)rq;
        const double r = std::fma(-rq, t[0].hpi, x);
        const double sgn = t[0].sign[n & 3];
        const Set& p = (n & 2) ? t[1] : t[0];
        *out = poly(r * sgn, r * r, p, (int)n, inexact);
    } else {
        return 0;
    }
    const uint32_t ob = math::bits(*out);
    if ((ob & 0x7fffffffu) < 0x00800000u || (ob & 0x7f800000u) == 0x7f800000u) return 0;
    return 1;
}
}   // namespace sinf_twin

void sinf_matches_the_source() {
    Rng r;
    sinf_twin::Set t[2];
    for (int k = 0; k < 2; k++) {
        t[k] = {{1.0, 1.0, -1.0, -1.0}, 0.6366197723675814, 1.5707963267948966, 1.0 - 0.5 * k, -0.5 * (1 + 0.01 * k), 0.04166 + 0.001 * k,
                -0.0013888 - 0.0001 * k, 2.4801e-5 * (1 + k), -0.166666 + 0.0001 * k, 0.0083333 - 0.00001 * k, -0.000198 * (1 + 0.1 * k)};
    }
    uint8_t tab[232];
    std::memset(tab, 0, sizeof tab);
    std::memcpy(tab, &t[0], 112);
    std::memcpy(tab + 112, &t[1], 112);
    int total = 0, value = 0, unchanged = 0, declined = 0, diff = 0, inexact_diff = 0;
    auto one = [&](float y) {
        float a = 0, b = 0;
        bool ia = false, ib = false;
        const int ka = math::sinf_fast(tab, y, &a, &ia), kb = sinf_twin::sinf_source(t, y, &b, &ib);
        total++;
        if (ka != kb) {
            if (++diff < 4) std::printf("sinf kinds differ: y %08x native %d source %d\n", math::bits(y), ka, kb);
            return;
        }
        if (ka == 1) {
            value++;
            if (math::bits(a) != math::bits(b)) {
                if (++diff < 4) std::printf("sinf differs: y %08x native %08x source %08x\n", math::bits(y), math::bits(a), math::bits(b));
            }
            if (ia != ib) inexact_diff++;
        } else if (ka == 2) {
            unchanged++;
        } else {
            declined++;
        }
    };
    for (int round = 0; round < 3000000; round++) {
        uint32_t b;
        switch (round % 4) {
            case 0: b = (uint32_t)r.next(); break;                                  // any bit pattern
            case 1: b = ((uint32_t)r.next() & 0x807fffffu) | (((uint32_t)(r.next() % 20) + 1008) << 23); break;   // exponents 1008 .. 1027 /8 .. mostly the handled range
            case 2: b = f32(0x3f000000u + (uint32_t)(r.next() % 0x04000000u)) == 0.0f ? 0 : 0x3f000000u + (uint32_t)(r.next() % 0x04000000u); b |= (uint32_t)(r.next() & 1) << 31; break;   // 0.5 .. 2^13/..
            default: b = (uint32_t)(0x39000000u + (r.next() % 0x0a000000u)); b |= (uint32_t)(r.next() & 1) << 31; break;   // 2^-13 .. 2^8
        }
        one(f32(b));
    }
    // the boundaries of the range tests, and the quadrant edges, both signs
    for (uint32_t e = 0x3f400000u; e < 0x3f800000u; e += 0x1000u) one(f32(e)), one(-f32(e));
    for (uint32_t e = 0x42f00000u - 0x1000u; e < 0x42f00000u + 0x1000u; e += 7u) one(f32(e)), one(-f32(e));
    for (uint32_t e : {0u, 0x80000000u, 1u, 0x80000001u, 0x007fffffu, 0x00800000u, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u})
        one(f32(e));
    for (int k = 1; k < 90; k++) {   // multiples of pi / 2, and the floats next to them
        const float m = (float)(k * 1.5707963267948966);
        for (int d = -3; d <= 3; d++) one(f32(math::bits(m) + (uint32_t)d)), one(-f32(math::bits(m) + (uint32_t)d));
    }
    std::printf("sinf/source: %d inputs, value %d, unchanged %d, declined %d, differences %d (inexact flag %d)\n", total, value, unchanged,
                declined, diff, inexact_diff);
    CHECK(diff == 0 && inexact_diff == 0);
    CHECK(value > total / 4);
    float o;
    bool ix;
    CHECK(math::sinf_fast(tab, 200.0f, &o, &ix) == math::kSinfDecline);
    int ixi = 0;
    CHECK(hl_math_sinf(tab, 0.5f, &o, &ixi) == 1 && math::bits(o) != 0);
    CHECK(hl_math_sinf(tab, 0.0f, &o, &ixi) == 2);
}

// ---- the skinning matrix kernel (0x81cdff40, JOBS10): matrix times palette matrix times post matrix, against the same
// arithmetic written as named scalars one float at a time, with the rules of the translation's fast path for a value it
// does not take (physics-loops.md 39) ----
namespace skin_twin {
bool clean(float x, bool fz) {
    const uint32_t m = math::bits(x) & 0x7fffffffu;
    return m < 0x7f800000u && !(fz && m != 0 && m < 0x00800000u);
}
// the twin's product and sum: false when the translation's fast path would not take the result
bool mul(float a, float b, float* r) {
    const float t = a * b;
    const uint32_t m = math::bits(t) & 0x7fffffffu;
    *r = t;
    return m < 0x7f800000u && (m > 0x00800000u || (m == 0 && (a == 0.0f || b == 0.0f)));
}
bool add(float a, float b, bool fz, float* r) {
    const float t = a + b;
    *r = t;
    const uint32_t m = math::bits(t) & 0x7fffffffu;
    if (m >= 0x7f800000u) return false;
    return !fz || m == 0 || m > 0x00800000u;
}
// R = A B, rows of four: the left matrix's lane k of row i multiplies the right matrix's row k
bool product(const float A[16], const float B[16], bool fz, float R[16]) {
    for (int i = 0; i < 4; i++)
        for (int lane = 0; lane < 4; lane++) {
            float t[3], acc;
            for (int k = 0; k < 3; k++)
                if (!mul(B[4 * k + lane], A[4 * i + k], &t[k])) return false;
            if (i < 3) {
                if (!add(t[0], t[1], fz, &acc) || !add(acc, t[2], fz, &acc)) return false;
            } else {
                if (!add(B[12 + lane], t[0], fz, &acc) || !add(acc, t[1], fz, &acc) || !add(acc, t[2], fz, &acc)) return false;
            }
            R[4 * i + lane] = acc;
        }
    return true;
}
bool entry(const float A[16], const float B[16], const float C[16], bool fz, float S[16]) {
    for (int k = 0; k < 16; k++)
        if (!clean(A[k], fz) || !clean(B[k], fz) || !clean(C[k], fz)) return false;
    float R[16];
    return product(A, B, fz, R) && product(R, C, fz, S);
}
}   // namespace skin_twin

void skin_matches_the_twin() {
    Rng r;
    int calls = 0, done = 0, declined_value = 0, declined_alias = 0, diff = 0;
    for (int round = 0; round < 6000; round++) {
        const int n = 1 + (int)(r.next() % (round % 7 == 0 ? 130 : 40));
        const int pal_n = 1 + (int)(r.next() % 20);
        const bool fz = (r.next() & 1) != 0, inplace = (r.next() & 3) == 0;
        std::vector<float> in(16 * (size_t)n), pal(16 * (size_t)pal_n), post(16), out(16 * (size_t)n, 7.0f);
        std::vector<uint16_t> idx((size_t)n);
        const int kind = round % 6;   // 0 .. 2: ordinary values; 3: one odd value somewhere; 4: ordinary with exact zeros and a fourth column of 0, 0, 0, 1; 5: some tiny values (underflowing products: declined)
        for (float& f : in) f = r.pick(-50.0f, 50.0f);
        for (float& f : pal) f = r.pick(-50.0f, 50.0f);
        for (float& f : post) f = r.pick(-50.0f, 50.0f);
        if (kind == 5)
            for (auto* v : {&in, &pal, &post})
                for (float& f : *v)
                    if (r.next() % 6 == 0) f = r.uniform(-1.0f, 1.0f) * (r.next() % 2 ? 1e-15f : 1e-21f);
        if (kind == 4)
            for (auto* v : {&in, &pal, &post})
                for (size_t k = 0; k < v->size(); k += 4) (*v)[k + 3] = (k % 16) == 12 ? 1.0f : 0.0f;
        for (auto& i : idx) i = (uint16_t)(r.next() % (uint64_t)pal_n);
        if (kind == 3) {
            static const uint32_t odd[] = {0x7fc00000u, 0x7f800000u, 0xff800000u, 0x00000001u, 0x007fffffu, 0x80000003u, 0x00800000u, 0x0c000000u, 0x7e800000u};
            std::vector<float>& v = (r.next() & 1) ? in : ((r.next() & 1) ? pal : post);
            v[r.next() % v.size()] = f32(odd[r.next() % 9]);
        }
        std::vector<float> want(16 * (size_t)n);
        bool all = true;
        for (int k = 0; k < n && all; k++) all = skin_twin::entry(&in[16 * (size_t)k], &pal[16 * (size_t)idx[k]], post.data(), fz, &want[16 * (size_t)k]);
        math::SkinArgs a{n, idx.data(), in.data(), pal.data(), post.data(), inplace ? in.data() : out.data(), fz};
        const std::vector<float> in0 = in;
        const int rc = math::skin_apply(a);
        calls++;
        float* dst = inplace ? in.data() : out.data();
        if (rc == 0) {
            if (!all) { if (++diff < 4) std::printf("skin: native done, twin declines (round %d)\n", round); continue; }
            done++;
            if (std::memcmp(dst, want.data(), 64 * (size_t)n) != 0 && ++diff < 4) std::printf("skin differs (round %d, n %d)\n", round, n);
        } else if (rc == 2) {
            declined_value++;
            // nothing written
            if (inplace ? std::memcmp(in.data(), in0.data(), 64 * (size_t)n) != 0 : out != std::vector<float>(16 * (size_t)n, 7.0f)) { diff++; std::printf("skin: written on a decline\n"); }
            // the twin may take a value the native declines only at the smallest-normal edge: none in these inputs but kind 3's 0x00800000
            if (all && kind != 3 && ++diff < 4) std::printf("skin: native declines, twin takes (round %d)\n", round);
        } else {
            declined_alias++;
        }
    }
    std::printf("skin/twin: %d calls, %d done, %d declined for a value, %d for overlap, %d differences\n", calls, done, declined_value, declined_alias, diff);
    CHECK(diff == 0 && done > calls / 2 && declined_value > 100 && declined_alias == 0);
    // the buffers: the output over the palette, the post matrix or the indices is declined, over the input at an offset too, over
    // the input exactly is the in-place call
    {
        std::vector<float> in(16 * 4, 1.5f), pal(16 * 3, 0.5f), post(16, 2.0f);
        uint16_t idx[4] = {0, 1, 2, 1};
        math::SkinArgs a{4, idx, in.data(), pal.data(), post.data(), pal.data(), false};
        CHECK(math::skin_apply(a) == 1);
        a.out = post.data();
        CHECK(math::skin_apply(a) == 1);
        a.out = in.data() + 16;
        CHECK(math::skin_apply(a) == 1);
        a.out = in.data();
        CHECK(math::skin_apply(a) == 0);
        float o[64];
        CHECK(hl_math_skin(4, idx, in.data(), pal.data(), post.data(), o, 0) == 0);
    }
}

// ---- the swept cast's second transform (0x817d8c90, PHYS-L2): the register sequence of Bounds.cpp against the same
// arithmetic written as named scalars; with the guest's real index tables (a local dump, HL_SWEPT_TBL=<file>; the game's bytes
// are never in the tree) the result is also checked to be a rotation ---
namespace swept_twin {
float flip(float a) { return math::f32(math::bits(a) ^ 0x80000000u); }
void tbl(const float in[4], const uint8_t idx[16], float out[4]) {
    uint8_t d[16], o[16];
    std::memcpy(d, in, 16);
    for (int i = 0; i < 16; i++) o[i] = idx[i] < 16 ? d[idx[i]] : 0;
    std::memcpy(out, o, 16);
}
bool transform(const math::SweptIn& s, math::PreciseTransform& out) {
    math::Guard g;
    for (float f : s.m120) g.in(f);
    for (float f : s.g1040) g.in(f);
    for (float f : s.g1024) g.in(f);
    for (float f : s.g1008) g.in(f);
    for (float f : s.g96) g.in(f);
    for (float f : s.g336) g.in(f);
    for (float f : s.s64) g.in(f);
    for (float f : s.s72) g.in(f);
    for (float f : s.orient) g.in(f);
    for (float f : s.body_orient) g.in(f);
    for (float f : s.body_com) g.in(f);
    for (double d : s.com) g.in(d);
    if (!g.ok) return false;
    const float* q = s.orient;
    float A[4], sq[4];
    for (int i = 0; i < 4; i++) A[i] = g.mul(g.mul(s.s64[i], s.m120[i & 1]), s.g336[i & 1]);
    for (int i = 0; i < 4; i++) sq[i] = g.mul(A[i], A[i]);
    const float t = g.add(sq[2], g.add(sq[0], sq[1]));
    float K[2];
    for (int j = 0; j < 2; j++) {
        const float p = g.mul(s.g1040[j], t);
        const float r = g.mul(t, g.add(s.g1024[j], p));
        K[j] = g.add(s.g96[j], g.mul(t, g.add(r, s.g1008[j])));
    }
    const float D0 = g.sub(g.mul(A[1], q[0]), g.mul(A[0], q[1]));
    const float D1 = g.sub(g.mul(A[2], q[1]), g.mul(A[1], q[2]));
    const float D2 = g.sub(g.mul(A[0], q[2]), g.mul(A[2], q[0]));
    g.sub(g.mul(A[1], q[3]), g.mul(A[3], q[1]));   // (the fourth difference: computed, unused)
    float u[4];
    const float w[4] = {g.add(g.mul(A[0], q[3]), D1), g.add(g.mul(A[1], q[3]), D2), g.add(g.mul(A[2], q[3]), D0),
                        g.add(g.mul(A[3], q[3]), D1)};
    for (int i = 0; i < 3; i++) u[i] = g.add(w[i], g.mul(q[i], K[i & 1]));
    g.add(w[3], g.mul(q[3], K[1]));   // (lane 3 is replaced below)
    float aq[4];
    for (int i = 0; i < 4; i++) aq[i] = g.mul(A[i], q[i]);
    const float s5 = g.add(aq[0], aq[1]);
    const float z0 = g.add(s5, aq[2]), z1 = g.add(s5, aq[3]);
    u[3] = g.sub(g.mul(K[0], q[3]), z0);
    g.sub(g.mul(K[1], q[3]), z1);
    const float n2 = g.add(g.add(g.mul(u[0], u[0]), g.mul(u[1], u[1])), g.add(g.mul(u[2], u[2]), g.mul(u[3], u[3])));
    const float r = g.sqrt(n2);
    for (float& x : u) x = g.div(x, r);
    // the product with the conjugate of the body's orientation, through the tables
    const float vo[4] = {flip(s.body_orient[0]), flip(s.body_orient[1]), flip(s.body_orient[2]), s.body_orient[3]};
    float P5[4], P2[4], P3[4], P1[4];
    tbl(vo, s.tbl[2], P5);
    tbl(vo, s.tbl[3], P2);
    tbl(u, s.tbl[0], P3);
    tbl(u, s.tbl[1], P1);
    float Y3[4], Y1[4], Y3t[4], Qn[4];
    for (int i = 0; i < 4; i++) {
        const float x4 = g.mul(P1[i], P2[i]), x6 = g.mul(P3[i], P5[i]), x2 = g.mul(P3[i], P2[i]), x1 = g.mul(P1[i], P5[i]);
        Y3[i] = g.sub(x4, x6);
        Y1[i] = g.add(x1, x2);
    }
    tbl(Y3, s.tbl[4], Y3t);
    for (int i = 0; i < 4; i++) Qn[i] = g.sub(Y3t[i], Y1[i]);
    // rows from the quaternion
    const float nq[4] = {flip(Qn[0]), flip(Qn[1]), flip(Qn[2]), flip(Qn[3])};
    const float dd[4] = {nq[0], nq[1], nq[2], Qn[3]};
    float d[4], v4[4], e[4], f[4], h[4];
    for (int i = 0; i < 4; i++) d[i] = g.add(dd[i], dd[i]);
    for (int i = 0; i < 4; i++) {
        v4[i] = g.mul(nq[i], d[i]);
        e[i] = g.mul(d[i], nq[0]);
        f[i] = g.mul(d[i], nq[1]);
        h[i] = g.mul(d[i], Qn[3]);
    }
    const float one_zz = g.sub(1.0f, v4[2]);
    float rows[3][4];
    rows[0][0] = g.sub(one_zz, f[1]);
    rows[0][1] = g.add(e[1], h[2]);
    rows[0][2] = g.sub(e[2], h[1]);
    rows[0][3] = g.sub(f[2], h[0]);
    rows[1][0] = g.sub(e[1], h[2]);
    rows[1][1] = g.sub(one_zz, e[0]);
    rows[1][2] = g.add(f[2], h[0]);
    rows[1][3] = g.add(e[2], h[1]);
    rows[2][0] = rows[1][3];
    rows[2][1] = rows[0][3];
    rows[2][2] = g.sub(g.sub(1.0f, e[0]), f[1]);
    rows[2][3] = 0.0f;
    // the position: the state's centre of mass narrowed, plus the table-permuted velocity lanes times the motion's pair,
    // minus the rotated local centre of mass
    float lanes[4];
    tbl(s.s72, s.tbl[5], lanes);
    const float c[4] = {g.narrow(s.com[0]), g.narrow(s.com[1]), g.narrow(s.com[2]), 0.0f};
    for (int i = 0; i < 4; i++) {
        const float pos = g.add(c[i], g.mul(s.m120[i & 1], lanes[i]));
        const float rot = g.add(g.mul(rows[2][i], s.body_com[2]),
                                g.add(g.mul(rows[1][i], s.body_com[1]), g.mul(rows[0][i], s.body_com[0])));
        out.hi[i] = g.sub(pos, rot);
    }
    if (!g.ok) return false;
    std::memcpy(out.row, rows, sizeof rows);
    out.lo[0] = out.lo[1] = out.lo[2] = 0.0f;
    return true;
}
}   // namespace swept_twin

void swept_transform_matches_the_twin() {
    uint8_t real[6][16];
    bool have = false;
    if (const char* path = std::getenv("HL_SWEPT_TBL")) {
        if (std::FILE* fp = std::fopen(path, "rb")) {
            have = std::fread(real, 1, sizeof real, fp) == sizeof real;
            std::fclose(fp);
        }
    }
    int total = 0, answered = 0, mism = 0, rotations = 0, bad_rotations = 0;
    for (int round = 0; round < 400000; round++) {
        const bool wild = round % 3 == 2;
        math::SweptIn s;
        std::memset(&s, 0, sizeof s);
        auto unit = [&](float* v) {
            float n = 0;
            for (int i = 0; i < 4; i++) v[i] = bb_val(false, -1, 1), n += v[i] * v[i];
            n = std::sqrt(n) + 1e-6f;
            for (int i = 0; i < 4; i++) v[i] /= n;
        };
        if (wild) {
            for (float& f : s.orient) f = bb_val(true, -1, 1);
            for (float& f : s.body_orient) f = bb_val(true, -1, 1);
        } else {
            unit(s.orient);
            unit(s.body_orient);
        }
        for (float& f : s.m120) f = bb_val(wild, 0, 0.1f);
        for (double& d : s.com) d = (double)bb_val(wild, -300, 300);
        for (float& f : s.s64) f = bb_val(wild, -4, 4);
        for (float& f : s.s72) f = bb_val(wild, -4, 4);
        s.g96[0] = bb_val(wild, 0.5f, 1.5f), s.g96[1] = bb_val(wild, 0.5f, 1.5f);
        for (float& f : s.g336) f = bb_val(wild, 0, 0.5f);
        for (float& f : s.g1008) f = bb_val(wild, 0, 0.2f);
        for (float& f : s.g1024) f = bb_val(wild, -0.2f, 0.2f);
        for (float& f : s.g1040) f = bb_val(wild, -0.2f, 0.2f);
        for (float& f : s.body_com) f = bb_val(wild, -1, 1);
        const bool real_tables = have && round % 4 != 3;
        if (real_tables) std::memcpy(s.tbl, real, sizeof real);
        else
            for (auto& tb : s.tbl) {   // (our own index vectors of the shape the function takes: each float lane picks a whole lane)
                for (int lane = 0; lane < 4; lane++) {
                    const uint32_t k = bb_rnd() % 4;
                    for (int by = 0; by < 4; by++) tb[lane * 4 + by] = (uint8_t)(k * 4 + by);
                }
            }
        math::PreciseTransform a, b;
        std::memset(&a, 0x5a, sizeof a), std::memset(&b, 0x5a, sizeof b);
        const bool ra = math::swept_transform(s, a), rb = swept_twin::transform(s, b);
        total++;
        answered += rb;
        if (ra != rb || (ra && std::memcmp(&a, &b, sizeof a) != 0)) {
            if (++mism < 4) std::printf("swept transform differs from the twin: round %d answers %d %d\n", round, ra, rb);
        }
        if (real_tables && ra && !wild) {   // (unit quaternions in: the rows are a rotation)
            rotations++;
            float dot01 = 0, n0 = 0, n1 = 0, n2 = 0;
            for (int i = 0; i < 3; i++)
                dot01 += a.row[0][i] * a.row[1][i], n0 += a.row[0][i] * a.row[0][i], n1 += a.row[1][i] * a.row[1][i],
                    n2 += a.row[2][i] * a.row[2][i];
            if (std::fabs(n0 - 1) > 1e-3f || std::fabs(n1 - 1) > 1e-3f || std::fabs(n2 - 1) > 1e-3f || std::fabs(dot01) > 1e-3f)
                bad_rotations++;
        }
    }
    std::printf("swept transform/twin: %d inputs, answered %d, differences %d; real tables %s: %d rotations, %d not orthonormal\n",
                total, answered, mism, have ? "used" : "not available (HL_SWEPT_TBL)", rotations, bad_rotations);
    // (the game's tables are local only: without them our own lane permutations are used and only the twin comparison and the
    // answered share count; with them the rotations are checked too)
    CHECK(mism == 0 && answered > (have ? 50000 : 20000) && bad_rotations * 10000 <= rotations);   // (a very large step leaves the polynomial's range)
}

// ---- the deactivation check (0x81830268, PHYS-L3): the register sequence of Deact.cpp against the named-scalar twin ----
void deact_matches_the_twin() {
    int total = 0, answered = 0, mism = 0, heavy = 0, moved = 0, still = 0, accum = 0, zero_exit = 0, results = 0;
    for (int round = 0; round < 400000; round++) {
        const bool wild = round % 5 == 4;
        math::DeactIn in;
        std::memset(&in, 0, sizeof in);
        for (uint8_t& b : in.rec) b = (uint8_t)bb_rnd();
        in.rec[15] = bb_rnd() % 25 == 0 ? 1 : 0;
        in.rec[11] = bb_rnd() % 4 == 0 ? 0 : (uint8_t)(bb_rnd() % (bb_rnd() % 3 ? 24 : 250));
        in.rec[10] = bb_rnd() % 2 ? (uint8_t)(bb_rnd() % 256) : (uint8_t)(((bb_rnd() % 64) << 2) | 3);
        in.rec[12] = (uint8_t)(bb_rnd() % 300), in.rec[13] = (uint8_t)(bb_rnd() % 300), in.rec[14] = (uint8_t)(bb_rnd() % 300);
        const float mrange = bb_rnd() % 3 ? 1.0f : 6.0f;
        for (float& f : in.m0) f = bb_val(wild, -mrange, mrange);
        for (double& d : in.pos) d = (double)bb_val(wild, -300, 300);
        const bool still_body = bb_rnd() % 3 == 0;
        for (float& f : in.m40) f = still_body ? bb_val(wild, -1e-3f, 1e-3f) : bb_val(wild, -3, 3);
        for (float& f : in.m48) f = bb_rnd() % 6 == 0 ? 0.0f : still_body ? bb_val(wild, -1e-3f, 1e-3f) : bb_val(wild, -3, 3);
        in.p4 = bb_val(wild, 1e-6f, 1.0f), in.p8 = bb_val(wild, 1e-6f, 1.0f), in.p12 = bb_val(wild, 0.002f, 0.2f);
        in.p16 = (int16_t)bb_rnd(), in.p18 = (int16_t)bb_rnd();
        in.p20 = (uint8_t)(bb_rnd() % 3 ? bb_rnd() % 40 : bb_rnd() % 256);
        in.p21 = (uint8_t)(bb_rnd() % 256), in.p22 = (uint8_t)(bb_rnd() % 256);
        in.p23 = (uint8_t)(bb_rnd() % 60), in.p24 = (uint8_t)(bb_rnd() % 256);
        for (float& f : in.prev) f = bb_rnd() % 5 == 0 ? 0.0f : bb_val(wild, -2, 2);
        for (float& f : in.sq) f = bb_val(wild, 0, 0.5f);
        for (float& f : in.g96) f = bb_val(wild, 0.5f, 1.5f);
        for (float& f : in.g336) f = bb_val(wild, 0, 1.0f);
        for (uint8_t& v : in.idx) v = 255;
        if (bb_rnd() % 8) {   // (lanes of the vector picked whole, or zero)
            for (int lane = 0; lane < 4; lane++) {
                const uint32_t k = bb_rnd() % 5;
                for (int by = 0; by < 4; by++) in.idx[lane * 4 + by] = k == 4 ? 255 : (uint8_t)(k * 4 + by);
            }
        } else {
            for (uint8_t& v : in.idx) v = (uint8_t)(bb_rnd() % 18);
        }
        in.c1[0] = in.c1[1] = bb_val(false, 90, 140);
        in.c2[0] = in.c2[1] = bb_val(false, 0.004f, 0.02f);
        if (bb_rnd() % 7 == 0) in.c1[1] = bb_val(false, 90, 140), in.c2[1] = bb_val(false, 0.004f, 0.02f);
        in.guard1 = bb_rnd() % 20 != 0;
        in.guard2 = bb_rnd() % 20 != 0;
        if (bb_rnd() % 2) {   // a settled body: the record holds the position and speed bytes this call would store
            for (float& f : in.sq) f = bb_val(false, 0, 1e-5f);
            for (float& f : in.m48) f = bb_val(false, -1e-3f, 1e-3f);
            in.p4 = bb_val(false, 0.01f, 1.0f), in.p8 = bb_val(false, 0.01f, 1.0f);
            const float k1 = 1024.0f * in.p12;
            uint32_t packed = 0;
            for (int i = 0; i < 3; i++) packed |= ((uint32_t)(int32_t)(k1 * (float)(double)(float)in.pos[i]) & 1023u) << (10 * i);
            std::memcpy(in.rec, &packed, 4);
            for (int i = 0; i < 4; i++) in.rec[4 + i] = (uint8_t)((int32_t)(in.c1[i & 1] * in.m0[i]) + 128 + (int)(bb_rnd() % 7 == 0 ? bb_rnd() % 9 : 0) - (bb_rnd() % 7 == 0 ? 4 : 0));
            if (bb_rnd() % 2) in.rec[11] = (uint8_t)((bb_rnd() % 30) * 4);
            if (bb_rnd() % 2) in.rec[10] = (uint8_t)(((bb_rnd() % 64) << 2) | 3);
        }
        math::DeactOut a, b;
        std::memset(&a, 0x5a, sizeof a), std::memset(&b, 0x5a, sizeof b);
        math::DeactDecline wa, wb;
        const bool ra = math::deact_check(in, a, wa), rb = math::deact_check_twin(in, b, wb);
        total++;
        if (ra != rb || (ra && (std::memcmp(a.rec, b.rec, 16) != 0 || a.stored != b.stored || a.result != b.result))) {
            if (++mism < 6) std::printf("deact differs from the twin: round %d answers %d %d why %d %d result %x %x stored %x %x\n", round, ra, rb, (int)wa, (int)wb, a.result, b.result, a.stored, b.stored);
        }
        if (rb) {
            answered++;
            if (b.stored & 1) heavy++;
            if (b.stored & (1u << 8)) accum++;
            if (b.result) results++;
            if (b.rec[11] == 0) moved++;
            if (b.rec[10] == 0) zero_exit++;
            if (b.stored & 1 && b.rec[11] != 0) still++;
        }
    }
    std::printf("deact/twin: %d inputs, answered %d, differences %d; position stored %d, moved %d, still-reset %d, accumulator %d, resets %d, true %d\n",
                total, answered, mism, heavy, moved, still, accum, zero_exit, results);
    CHECK(mism == 0 && answered > 40000 && heavy > 5000 && accum > 5000 && results > 500);
}

int main() {
    fmin_fmax_are_arms();
    outward_steps_are_the_guests();
    the_guard_gives_up_where_x86_and_arm_may_differ();
    fma_is_rounded_once();
    vertex_set_box_matches_the_specification();
    oriented_box_box_matches_the_specification();
    affine_box_matches_the_specification();
    the_c_surface_reads_the_layouts();
    model_sphere_matches_the_specification();
    the_c_surface_reads_the_model_bounds();
    segment_box_matches_the_specification();
    outputs_over_inputs();
    body_box_still_box_shape();
    body_box_declines();
    body_box_moving();
    body_box_fast_matches_scalar();
    shape_blocks_match_scalar();
    shape_boxes_match_the_register_twin();
    swept_transform_matches_the_twin();
    deact_matches_the_twin();
    body_box_inline();
    motion_step_still();
    motion_step_moving();
    motion_step_declines();
    motion_stages();
    cloth_bend();
    cloth_link();
    cloth_bendlink();
    cloth_bone();
    cloth_stretch();
    cloth_range();
    cloth_box();
    cloth_capsule();
    cloth_collide1();
    cloth_collide1_clean_form();
    capsule_box_matches_the_register_twin();
    sinf_matches_the_source();
    skin_matches_the_twin();
    vector_blocks();
    motion_fast_matches_the_step();
    sub_step_matches_the_registers();
    contact_rows();
    clean_ops_match_plain_ones();
    contact_rows_f0();
    deferred_scan();
    std::puts("math: ok");
    return 0;
}
