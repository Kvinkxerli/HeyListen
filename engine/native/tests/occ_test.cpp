// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the occlusion rasterizer kernel (hl/math/OccRaster.h) with no game. The reference is written
// pixel by pixel, straight from the description in the header (a rectangle's pixels set bits tile by tile, one at a time),
// so it shares nothing of the kernel's bit-parallel fill; the cells' rectangles come from the same floating-point steps, which
// the translated code's replay check (HL_MATH_CHECK) proves against the guest. Shape of the differential test after siantm's
// Longshot a5cae004d (GPL-3).
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "hl/c/hl_math.h"
#include "hl/math/Exact.h"
#include "hl/math/OccRaster.h"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

using namespace hl::math;

#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); std::exit(1); } } while (0)

namespace {

uint64_t rng_state = 0x9e3779b97f4a7c15ull;
uint32_t rnd() {
    rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(rng_state >> 33);
}
float frnd(float lo, float hi) { return lo + (hi - lo) * ((float)(rnd() & 0xffffff) / 16777216.0f); }

struct Case {
    OccArgs a{};
    std::vector<float> heights;
    std::vector<uint8_t> flags, xb, zb, descs, tiles, mips;
};

float ldf(const uint8_t* p) {
    float f;
    std::memcpy(&f, p, 4);
    return f;
}
void stf(uint8_t* p, float f) { std::memcpy(p, &f, 4); }

void make(Case& c) {
    OccArgs& a = c.a;
    a = OccArgs{};
    const int td = 1 + (int)(rnd() % 4);
    a.tile_dim = (uint8_t)td;
    a.tile_w = 2 + (int)(rnd() % 6);
    a.tile_h = 2 + (int)(rnd() % 6);
    a.screen_h = a.tile_h * td;
    a.grid_w = 1 + (int)(rnd() % 6);
    a.grid_h = 1 + (int)(rnd() % 6);
    a.full_mask = (1u << (td * td)) - 1u;
    a.interior = (rnd() & 1) != 0;
    a.flag_mask = 0x3c;
    a.flag_hi_bit = 0x80;
    a.sw = (float)(a.tile_w * td);
    a.sw_m1 = a.sw - 1.0f;
    a.sh = (float)(a.tile_h * td);
    a.sh_m1 = a.sh - 1.0f;
    a.y_min = frnd(-0.5f, 0.0f);
    a.y_max = frnd(0.5f, 1.0f);
    a.height_step = frnd(0.01f, 0.3f);
    a.far_depth = 1.0f;
    a.far_scale = 0.9f;
    a.cull_min_z = frnd(-0.2f, 0.1f);
    a.clamp_depth_min = frnd(0.0f, 0.2f);
    a.flag_depth_thresh = frnd(0.2f, 0.8f);
    a.bias = frnd(0.4f, 0.6f);
    for (int i = 0; i < 4; i++) {
        a.vx[i] = frnd(-0.8f, 0.8f);
        a.vy[i] = frnd(-0.8f, 0.8f);
        a.vz[i] = frnd(0.1f, 0.6f);
        a.vw[i] = frnd(-0.2f, 0.2f);
    }
    a.vw[1] = frnd(0.7f, 1.3f);   // keep w away from zero most of the time
    a.vw[3] = 0.0f;
    const size_t cells = (size_t)a.grid_w * (size_t)a.grid_h;
    c.heights.resize(cells);
    c.flags.resize(cells);
    for (size_t i = 0; i < cells; i++) {
        c.heights[i] = (rnd() % 4 == 0) ? frnd(1.0f, 1.5f) : frnd(0.0f, 1.0f);
        c.flags[i] = (uint8_t)rnd();
    }
    a.x_cnt = (uint32_t)(1 + rnd() % (uint32_t)a.grid_w);
    a.z_cnt = (uint32_t)(1 + rnd() % (uint32_t)a.grid_h);
    c.xb.assign((size_t)(a.grid_w + 1) * 48, 0);
    c.zb.assign((size_t)(a.grid_h + 1) * 48, 0);
    for (size_t i = 0; i < c.xb.size(); i += 48)
        for (int k = 0; k < 4; k++) stf(&c.xb[i + 4 * k], frnd(-1.0f, 1.0f));
    for (size_t i = 0; i < c.zb.size(); i += 48)
        for (int k = 0; k < 4; k++) stf(&c.zb[i + 4 * k], frnd(-1.0f, 1.0f));
    // the pyramid: n levels, each half the last's size, level 0 the tiles halved
    a.n_mips = (uint8_t)(rnd() % 4);
    a.max_mip_cfg = (uint8_t)(1 + rnd() % 4);
    a.mip_desc_cnt = a.n_mips;
    uint32_t w = (uint32_t)(a.tile_w + 1) / 2, h = (uint32_t)(a.tile_h + 1) / 2, off = 0;
    c.descs.assign(6 * 4, 0);
    for (uint32_t k = 0; k < a.n_mips; k++) {
        const uint16_t v[3] = {(uint16_t)w, (uint16_t)h, (uint16_t)off};
        std::memcpy(&c.descs[6 * k], v, 6);
        off += w * h;
        w = (w + 1) / 2;
        h = (h + 1) / 2;
    }
    a.mip_cap = off;
    c.mips.assign((size_t)(off ? off : 1) * 12, 0);
    for (uint32_t i = 0; i < off; i++) {
        const bool inv = (rnd() & 3) == 0;
        stf(&c.mips[12 * i], inv ? -1.0f : frnd(0.0f, 0.5f));
        stf(&c.mips[12 * i + 4], inv ? -1.0f : frnd(0.5f, 1.0f));
        c.mips[12 * i + 8] = (uint8_t)(rnd() & 7);
    }
    c.tiles.assign((size_t)a.tile_w * (size_t)a.tile_h * 8, 0);
    for (size_t t = 0; t < c.tiles.size(); t += 8) {
        stf(&c.tiles[t], frnd(0.0f, 0.3f));
        const uint16_t m = (rnd() & 7) == 0 ? (uint16_t)(rnd() & a.full_mask) : 0;
        std::memcpy(&c.tiles[t + 4], &m, 2);
        c.tiles[t + 6] = 0;
        c.tiles[t + 7] = (uint8_t)(rnd() & 3);
    }
    a.heights = c.heights.data();
    a.cell_flags = c.flags.data();
    a.x_bounds = c.xb.data();
    a.z_bounds = c.zb.data();
    a.mip_descs = c.descs.data();
    a.tiles = c.tiles.data();
    a.mips = c.mips.data();
}

// ---- the reference: the cells' rectangles through the same Guard steps, then everything else pixel by pixel
struct Rect {
    int x0, x1, y0, y1;
    float depth;
    uint32_t flag;
};

bool ref_cells(const OccArgs& a, std::vector<Rect>& out) {
    Guard g;
    const float y_range = g.sub(a.y_max, a.y_min);
    auto nz = [](float f) { return f32(bits(f) ^ 0x80000000u); };
    auto bnd = [&](const uint8_t* base, uint32_t cnt, int i, float& b0, float& b1, float& d0, float& d1) {
        const uint8_t* e = base + ((uint32_t)i < cnt ? (size_t)i * 48 : 0);
        b0 = ldf(e), b1 = ldf(e + 4);
        d0 = g.sub(ldf(e + 8), b0), d1 = g.sub(ldf(e + 12), b1);
    };
    for (int iy = 0; iy < a.grid_h; iy++)
        for (int ix = 0; ix < a.grid_w; ix++) {
            const size_t idx = (size_t)iy * a.grid_w + ix;
            const float h = a.heights[idx];
            const bool zneed = !(h >= 1.0f);
            float xb0, xb1, xd0, xd1, zb0, zb1, zd0, zd1;
            bnd(a.x_bounds, a.x_cnt, ix, xb0, xb1, xd0, xd1);
            bnd(a.z_bounds, a.z_cnt, iy, zb0, zb1, zd0, zd1);
            const float h2 = g.add(a.height_step, h);
            float mnx = FLT_MAX, mxx = -FLT_MAX, mny = FLT_MAX, mxy = -FLT_MAX, mnz = FLT_MAX, mxz = -FLT_MAX;
            for (int k = 0; k < 2; k++) {
                const float th = k ? h2 : h;
                const float ty = g.fma(a.y_min, y_range, th);
                const float wy = g.fma(a.vw[3], nz(a.vw[2]), ty), xy = g.fma(a.vx[3], nz(a.vx[2]), ty);
                const float yy = g.fma(a.vy[3], nz(a.vy[2]), ty), zy = zneed ? g.fma(a.vz[3], nz(a.vz[2]), ty) : 0.0f;
                const float px[2] = {g.fma(xb0, xd0, th), g.fma(xb1, xd1, th)};
                const float pz[2] = {g.fma(zb0, zd0, th), g.fma(zb1, zd1, th)};
                for (int i = 0; i < 2; i++)
                    for (int j = 0; j < 2; j++) {
                        const float w = g.fma(g.fma(wy, a.vw[0], px[i]), a.vw[1], pz[j]);
                        const float x = g.fma(g.fma(xy, a.vx[0], px[i]), a.vx[1], pz[j]);
                        const float y = g.fma(g.fma(yy, a.vy[0], px[i]), a.vy[1], pz[j]);
                        const float inv = g.div(1.0f, w);
                        const float sx = g.mul(x, inv), sy = g.mul(y, inv);
                        if (mnx > sx) mnx = sx;
                        if (mxx < sx) mxx = sx;
                        if (mny > sy) mny = sy;
                        if (mxy < sy) mxy = sy;
                        if (zneed) {
                            const float z = g.fma(nz(g.fma(zy, a.vz[0], px[i])), nz(a.vz[1]), pz[j]);
                            if (mnz > z) mnz = z;
                            if (mxz < z) mxz = z;
                        }
                    }
            }
            if (!zneed) mnz = mxz = a.far_depth;
            if (!g.ok) return false;
            if (mnz < a.cull_min_z) continue;
            auto half = [&](float v) { return g.mul(g.add(v, 1.0f), 0.5f); };
            const float sx0 = g.fma(a.bias, half(mnx), a.sw), sy0 = g.fma(nz(a.bias), half(mxy), a.sh);
            const float sx1 = g.fma(nz(a.bias), half(mxx), a.sw), sy1 = g.fma(a.bias, half(mny), a.sh);
            if (!g.ok) return false;
            auto cl = [](float v, float lim) {
                float c = v;
                if (c > lim) c = lim;
                if (v < 0.0f) c = 0.0f;
                return (int)c;
            };
            Rect r;
            r.x0 = cl(sx0, a.sw_m1), r.x1 = cl(sx1, a.sw_m1);
            r.y0 = a.screen_h - 1 - cl(sy0, a.sh_m1), r.y1 = a.screen_h - 1 - cl(sy1, a.sh_m1);
            r.depth = a.clamp_depth_min > mxz ? a.clamp_depth_min : mxz;
            r.flag = ((mnz > a.flag_depth_thresh ? 0u : a.flag_hi_bit) | (a.flag_mask & a.cell_flags[idx])) & 0xffu;
            if (r.x0 > r.x1 || r.y0 > r.y1) continue;
            out.push_back(r);
        }
    return g.ok;
}

// the rest, pixel by pixel
struct Ref {
    std::vector<uint8_t> tiles, mips;
    uint32_t pixels = 0;
    float stats[4] = {};
    float gmin = -1.0f, gmax = -1.0f;
    uint8_t gflags = 0, max_mip = 0;
};

bool valid(float lo, float hi) { return lo >= 0.0f && hi >= 0.0f; }
void merge(uint8_t* m, float nlo, float nhi) {
    float lo = ldf(m), hi = ldf(m + 4);
    const bool v = valid(lo, hi);
    stf(m, (v && lo < nlo) ? lo : nlo);
    stf(m + 4, (v && hi > nhi) ? hi : nhi);
}

void ref_run(const Case& c, const std::vector<Rect>& rects, Ref& r) {
    const OccArgs& a = c.a;
    const int td = a.tile_dim;
    r.tiles = c.tiles;
    r.mips = c.mips;
    for (const Rect& q : rects) {
        for (int y = q.y0; y <= q.y1; y++)
            for (int x = q.x0; x <= q.x1; x++) {
                uint8_t* t = &r.tiles[((size_t)(y / td) * a.tile_w + (size_t)(x / td)) * 8];
                const uint16_t bit = (uint16_t)(1u << ((y % td) * td + (x % td)));
                uint16_t m;
                std::memcpy(&m, t + 4, 2);
                m = (uint16_t)(m | bit);
                std::memcpy(t + 4, &m, 2);
                t[7] = (uint8_t)(t[7] | q.flag);
                if (ldf(t) < q.depth) stf(t, q.depth);
            }
        uint32_t n = (uint32_t)(q.x1 - q.x0 + 1) * (uint32_t)(q.y1 - q.y0 + 1);
        if (a.interior)
            for (int ty = 0; ty < a.tile_h; ty++)
                for (int tx = 0; tx < a.tile_w; tx++)
                    if (tx * td >= q.x0 && tx * td + td - 1 <= q.x1 && ty * td >= q.y0 && ty * td + td - 1 <= q.y1)
                        n -= (uint32_t)(td * td - 1);
        r.pixels += n;
    }
    const float inv_total = 1.0f / (float)(a.tile_w * a.tile_h);
    const float far_thresh = a.far_depth * a.far_scale;
    int far_n = 0, unf = 0, unfl = 0;
    for (int ty = 0; ty < a.tile_h; ty++)
        for (int tx = 0; tx < a.tile_w; tx++) {
            uint8_t* t = &r.tiles[((size_t)ty * a.tile_w + tx) * 8];
            uint16_t m;
            std::memcpy(&m, t + 4, 2);
            if (m != a.full_mask) {
                t[6] |= 2;
                stf(t, a.far_depth);
                unf++;
            } else {
                if (far_thresh <= ldf(t)) {
                    t[6] |= 1;
                    far_n++;
                }
                if ((t[7] & 3) == 0) unfl++;
            }
            const float d = ldf(t);
            float lo = r.gmin, hi = r.gmax;
            const bool v = valid(lo, hi);
            r.gmin = (v && lo < d) ? lo : d;
            r.gmax = (v && hi > d) ? hi : d;
            r.gflags |= t[7];
            if (a.n_mips) {
                uint16_t w0;
                std::memcpy(&w0, a.mip_descs, 2);
                uint32_t mi = (uint32_t)(ty >> 1) * w0 + (uint32_t)(tx >> 1);
                if (mi >= a.mip_cap) mi = 0;
                merge(&r.mips[12 * mi], d, d);
                r.mips[12 * mi + 8] |= t[7];
            }
        }
    r.stats[0] = (float)far_n * inv_total;
    r.stats[1] = (float)unf * inv_total;
    r.stats[2] = 0.0f;
    r.stats[3] = (float)unfl * inv_total;
    for (uint32_t k = 0; k + 1 < a.n_mips; k++) {
        uint16_t s[3], d[3];
        std::memcpy(s, &c.descs[6 * k], 6);
        std::memcpy(d, &c.descs[6 * (k + 1)], 6);
        for (uint32_t sy = 0; sy < s[1]; sy++)
            for (uint32_t sx = 0; sx < s[0]; sx++) {
                uint32_t so = sy * s[0] + sx + s[2], dof = (sy >> 1) * d[0] + (sx >> 1) + d[2];
                if (so >= a.mip_cap) so = 0;
                if (dof >= a.mip_cap) dof = 0;
                uint8_t* dm = &r.mips[12 * dof];
                if (((sy | sx) & 1) == 0) {
                    stf(dm, -1.0f);
                    stf(dm + 4, -1.0f);
                    dm[8] = 0;
                }
                const uint8_t* sm = &r.mips[12 * so];
                if (!valid(ldf(sm), ldf(sm + 4))) continue;
                merge(dm, ldf(sm), ldf(sm + 4));
                dm[8] |= sm[8];
            }
    }
    const uint8_t lim = a.max_mip_cfg < a.n_mips ? a.max_mip_cfg : a.n_mips;
    r.max_mip = (uint8_t)(lim - 1u);
}

bool same(const void* x, const void* y, size_t n) { return std::memcmp(x, y, n) == 0; }

}   // namespace

int main() {
    int answered = 0, declined = 0, nonempty = 0;
    for (int it = 0; it < 6000; it++) {
        Case c;
        make(c);
        std::vector<Rect> rects;
        const bool rok = ref_cells(c.a, rects);
        Ref r;
        if (rok) ref_run(c, rects, r);
        const std::vector<uint8_t> t0 = c.tiles, m0 = c.mips;
        OccArgs a = c.a;
        const int why = occ_apply(a);
        if (!rok) {
            CHECK(why == kOccValue);
            CHECK(c.tiles == t0 && c.mips == m0);   // a decline writes nothing
            declined++;
            continue;
        }
        CHECK(why == kOccOk);
        answered++;
        if (!rects.empty()) nonempty++;
        CHECK(same(c.tiles.data(), r.tiles.data(), r.tiles.size()));
        CHECK(same(c.mips.data(), r.mips.data(), r.mips.size()));
        CHECK(a.pixel_count == r.pixels);
        for (int i = 0; i < 4; i++) CHECK(bits(a.stats[i]) == bits(r.stats[i]));
        CHECK(bits(a.global_min) == bits(r.gmin) && bits(a.global_max) == bits(r.gmax));
        CHECK(a.global_flags == r.gflags);
        CHECK(a.cells_kept == rects.size());
        if (a.n_mips) CHECK(a.max_mip_out == r.max_mip);
    }
    CHECK(answered > 4000 && nonempty > 2000);

    // layouts the kernel does not know are declined with nothing written
    {
        Case c;
        make(c);
        const std::vector<uint8_t> t0 = c.tiles, m0 = c.mips;
        OccArgs a = c.a;
        a.tile_dim = 5;
        CHECK(occ_apply(a) == kOccState);
        a = c.a;
        a.full_mask ^= 1;
        CHECK(occ_apply(a) == kOccState);
        a = c.a;
        a.sw += 1.0f;
        CHECK(occ_apply(a) == kOccState);
        a = c.a;
        a.tiles = nullptr;
        CHECK(occ_apply(a) == kOccState);
        CHECK(c.tiles == t0 && c.mips == m0);
    }
    // a NaN, an infinity, a subnormal in the inputs: declined, nothing written
    {
        const uint32_t bad[3] = {0x7fc00000u, 0x7f800000u, 0x00000001u};
        for (uint32_t b : bad)
            for (int field = 0; field < 4; field++) {
                Case c;
                make(c);
                const std::vector<uint8_t> t0 = c.tiles, m0 = c.mips;
                OccArgs a = c.a;
                if (field == 0) a.bias = f32(b);
                if (field == 1) a.vx[1] = f32(b);
                if (field == 2) c.heights[0] = f32(b);
                if (field == 3) a.far_scale = f32(b);
                CHECK(occ_apply(a) == kOccValue);
                CHECK(c.tiles == t0 && c.mips == m0);
            }
    }
    // the C surface
    {
        Case c;
        make(c);
        hl_math_occ o;
        std::memset(&o, 0, sizeof o);
        const OccArgs& a = c.a;
        o.grid_w = a.grid_w, o.grid_h = a.grid_h, o.tile_w = a.tile_w, o.tile_h = a.tile_h;
        o.x_cnt = a.x_cnt, o.z_cnt = a.z_cnt, o.mip_cap = a.mip_cap, o.mip_desc_cnt = a.mip_desc_cnt;
        o.full_mask = a.full_mask, o.flag_mask = a.flag_mask, o.flag_hi_bit = a.flag_hi_bit;
        o.tile_dim = a.tile_dim, o.n_mips = a.n_mips, o.max_mip_cfg = a.max_mip_cfg, o.interior = a.interior;
        o.y_min = a.y_min, o.y_max = a.y_max, o.height_step = a.height_step, o.far_depth = a.far_depth;
        o.far_scale = a.far_scale, o.cull_min_z = a.cull_min_z, o.clamp_depth_min = a.clamp_depth_min;
        o.flag_depth_thresh = a.flag_depth_thresh, o.bias = a.bias, o.sw = a.sw, o.sw_m1 = a.sw_m1, o.sh = a.sh, o.sh_m1 = a.sh_m1;
        for (int i = 0; i < 4; i++) o.vx[i] = a.vx[i], o.vy[i] = a.vy[i], o.vz[i] = a.vz[i], o.vw[i] = a.vw[i];
        o.screen_h = a.screen_h;
        o.heights = a.heights, o.cell_flags = a.cell_flags, o.x_bounds = a.x_bounds, o.z_bounds = a.z_bounds;
        o.mip_descs = a.mip_descs, o.tiles = a.tiles, o.mips = a.mips;
        Case c2 = c;
        c2.a.heights = c2.heights.data(), c2.a.cell_flags = c2.flags.data(), c2.a.x_bounds = c2.xb.data();
        c2.a.z_bounds = c2.zb.data(), c2.a.mip_descs = c2.descs.data(), c2.a.tiles = c2.tiles.data(), c2.a.mips = c2.mips.data();
        OccArgs b = c2.a;
        const int w1 = occ_apply(b);
        const int w2 = hl_math_occ_raster(&o);
        CHECK(w1 == w2);
        if (w1 == 0) {
            CHECK(c.tiles == c2.tiles && c.mips == c2.mips);
            CHECK(o.pixel_count == b.pixel_count && o.cells_kept == b.cells_kept);
        }
    }
    std::printf("occ_test: %d answered (%d with rectangles), %d declined\n", answered, nonempty, declined);
    return 0;
}
