// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the frame builder kernel (hl/math/Basis.h) with no game. The reference is written from the header's
// description with plain float operations (std::fmaf for the fused ones, in the same order); a call the kernel answers must
// give the reference's bytes exactly, a call it declines must leave the output untouched. The translated code's replay check
// (HL_MATH_CHECK, host/hl_b1c.c) proves the kernel against the guest.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "hl/c/hl_b1c.h"
#include "hl/math/Basis.h"
#include "hl/math/Exact.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

using namespace hl::math;

#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); std::exit(1); } } while (0)

namespace {

uint64_t rng_state = 0x243f6a8885a308d3ull;
uint32_t rnd() {
    rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(rng_state >> 33);
}
float frnd(float lo, float hi) { return lo + (hi - lo) * ((float)(rnd() & 0xffffff) / 16777216.0f); }

float ld(const uint8_t* p) { float f; std::memcpy(&f, p, 4); return f; }
void st4(uint8_t* p, float a, float b, float c, float d) { float v[4] = {a, b, c, d}; std::memcpy(p, v, 16); }

// the reference: one record
void ref_record(const uint8_t* r, uint8_t* d, bool quat) {
    if (std::fabs(ld(r + 0x44)) < f32(0x3727c5acu)) return;
    uint32_t w0, w40;
    std::memcpy(&w0, d, 4);
    std::memcpy(&w40, r + 0x40, 4);
    w0 = ((w0 & ~0x0f800000u) | (w40 & 0x0f800000u)) ^ 0x0f800000u;
    std::memcpy(d, &w0, 4);
    std::memcpy(d + 0x10, r, 16);
    std::memcpy(d + 0x50, r + 0x10, 16);
    if (quat) {
        const float x = ld(r + 0x20), y = ld(r + 0x24), z = ld(r + 0x28), w = ld(r + 0x2c);
        const float xy2 = (y * x) + (y * x), yz2 = (z * y) + (z * y), zx2 = (x * z) + (x * z);
        const float d0 = 1.0f - (((z * z) + (z * z)) + ((y * y) + (y * y)));
        const float d1 = 1.0f - (((z * z) + (z * z)) + ((x * x) + (x * x)));
        const float d2 = 1.0f - (((y * y) + (y * y)) + ((x * x) + (x * x)));
        const float zw = (z * w) + (z * w), xw = (x * w) + (x * w), yw = (y * w) + (y * w);
        const float A0 = xy2 + zw, A1 = yz2 + xw, A2 = zx2 + yw, B0 = xy2 - zw, B1 = yz2 - xw, B2 = zx2 - yw;
        st4(d + 0x20, d0, A0, B2, 0.0f);
        st4(d + 0x30, B0, d1, A1, 0.0f);
        st4(d + 0x40, A2, B1, d2, 0.0f);
        return;
    }
    float a[4], b[4];
    for (int k = 0; k < 4; k++) a[k] = ld(r + 0x30 + 4 * k), b[k] = ld(r + 0x20 + 4 * k);
    auto sq = [](const float v[4]) { return ((v[2] * v[2]) + (v[0] * v[0])) + ((v[3] * v[3]) + (v[1] * v[1])); };
    const float na = sq(a);
    if (na == 0.0f) return;
    const float c[4] = {std::fmaf(-a[1], b[2], b[1] * a[2]), std::fmaf(-a[2], b[0], b[2] * a[0]),
                        std::fmaf(-a[0], b[1], b[0] * a[1]), std::fmaf(-a[3], b[3], b[3] * a[3])};
    const float nc = sq(c);
    if (nc == 0.0f) return;
    const float ra = 1.0f / std::sqrt(na), rc = 1.0f / std::sqrt(nc);
    float u[4], w[4];
    for (int k = 0; k < 4; k++) u[k] = a[k] * ra, w[k] = c[k] * rc;
    const float t0 = std::fmaf(-w[1], u[2], u[1] * w[2]), t1 = std::fmaf(-w[2], u[0], u[2] * w[0]),
                t2 = std::fmaf(-w[0], u[1], u[0] * w[1]);
    st4(d + 0x20, t0, u[0], w[0], 0.0f);
    st4(d + 0x30, t1, u[1], w[1], 0.0f);
    st4(d + 0x40, t2, u[2], w[2], 0.0f);
    st4(d + 0x50, ld(r + 0x10), ld(r + 0x14), ld(r + 0x18), 0.0f);
}

void put(uint8_t* r, int off, float f) { std::memcpy(r + off, &f, 4); }

// a random record: mostly ordinary values, some special ones
void make_record(uint8_t* r, bool quat) {
    for (int i = 0; i < 0x50; i++) r[i] = (uint8_t)rnd();
    const int mode = (int)(rnd() % 16);
    const float scale = (mode & 1) ? 1.0f : (mode & 2) ? 100.0f : (mode & 4) ? 0.01f : 1.0f;
    for (int off = 0x20; off < 0x40; off += 4) put(r, off, frnd(-1, 1) * scale);
    put(r, 0x44, (rnd() % 5 == 0) ? frnd(-1e-5f, 1e-5f) : frnd(-2, 2));
    if (mode == 0) { for (int k = 0; k < 3; k++) put(r, 0x30 + 4 * k, 0.0f); put(r, 0x3c, 0.0f); }                     // |a| = 0
    if (mode == 3) { for (int k = 0; k < 4; k++) put(r, 0x20 + 4 * k, ld(r + 0x30 + 4 * k)); }                          // b = a: c = 0
    if (mode == 5) { put(r, 0x2c, 0.0f); put(r, 0x3c, 0.0f); }                                                           // w lanes zero (the usual)
    if (mode == 6) { for (int k = 0; k < 4; k++) put(r, 0x30 + 4 * k, 2.0f * ld(r + 0x20 + 4 * k)); }                    // a parallel to b
    (void)quat;
}

}   // namespace

int main() {
    int done = 0, declined = 0, kinds[3] = {0, 0, 0};
    for (int iter = 0; iter < 4000; iter++) {
        const bool quat = (iter & 1) != 0;
        const unsigned n = 1 + rnd() % 9;
        std::vector<uint8_t> in(0x50 * n), out(0x60 * n), want;
        for (unsigned i = 0; i < n; i++) make_record(&in[0x50 * i], quat);
        // special values in some calls
        if (iter % 7 == 0) {
            const uint32_t specials[] = {0x7fc00000u, 0x7f800000u, 0xff800000u, 0x00000001u, 0x80000000u, 0x00800000u, 0x7f7fffffu, 0x00000000u};
            const unsigned i = rnd() % n;
            const int offs[] = {0x20, 0x24, 0x28, 0x2c, 0x30, 0x34, 0x38, 0x3c, 0x44};
            const uint32_t v = specials[rnd() % 8];
            std::memcpy(&in[0x50 * i + offs[rnd() % 9]], &v, 4);
        }
        for (auto& b : out) b = (uint8_t)rnd();
        want = out;
        const std::vector<uint8_t> before = out;
        const int why = hl_b1c_basis(in.data(), out.data(), n, quat);
        if (why) {
            CHECK(why == 2);
            CHECK(out == before);
            declined++;
            continue;
        }
        for (unsigned i = 0; i < n; i++) ref_record(&in[0x50 * i], &want[0x60 * i], quat);
        if (out != want) {
            for (size_t k = 0; k < out.size(); k++)
                if (out[k] != want[k]) { std::fprintf(stderr, "iter %d quat %d: record %zu byte %#zx: kernel %02x reference %02x\n", iter, (int)quat, k / 0x60, k % 0x60, out[k], want[k]); break; }
            std::exit(1);
        }
        done++;
    }
    std::printf("basis: %d calls answered, %d declined\n", done, declined);
    CHECK(done > 1500);
    // buffers overlapping: declined, nothing written
    {
        std::vector<uint8_t> buf(0x200, 0x11);
        CHECK(hl_b1c_basis(buf.data(), buf.data() + 0x20, 1, 0) == 1);
        CHECK(hl_b1c_basis(buf.data(), buf.data(), 0, 0) == 1);
        for (auto b : buf) CHECK(b == 0x11);
    }
    // a single call each way from known values
    {
        uint8_t in[0x50] = {}, out[0x60] = {};
        put(in, 0x44, 1.0f);
        put(in, 0x2c, 1.0f);   // the identity quaternion (0, 0, 0, 1)
        CHECK(hl_b1c_basis(in, out, 1, 1) == 0);
        CHECK(ld(out + 0x20) == 1.0f && ld(out + 0x34) == 1.0f && ld(out + 0x48) == 1.0f);
        CHECK(ld(out + 0x24) == 0.0f && ld(out + 0x28) == 0.0f);
    }
    (void)kinds;
    std::puts("basis_test: ok");
    return 0;
}
