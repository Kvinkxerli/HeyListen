// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the game's software occlusion rasterizer (hl/math/OccRaster.h). Each floating-point line is one
// guest operation in the guest's order under the Guard's rules (hl/math/Exact.h). The idea of the bit-parallel tile fill and
// of reading this loop as a kernel is siantm's (Longshot a5cae004d, GPL-3); the code is written against this tree's own
// disassembly reading and rules.
#include "hl/math/OccRaster.h"

#include <cfloat>
#include <cstddef>
#include <cstring>
#include <vector>

#include "hl/math/Exact.h"

#if defined(__FMA__)
#include <immintrin.h>
#endif

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace hl::math {

namespace {

// The guest's fused multiply-add, w + a * b rounded once. With the host's FMA instruction (x86-64-v3, which the game build
// targets) that is the instruction itself: the same single rounding as the guest's, and the Guard's range rule on the result
// (operands are ordinary by construction); without it, the Guard's binary64 path.
inline float gf(Guard& g, float w, float a, float b) {
#if defined(__FMA__)
    const float t = _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(w)));
    if (!(big(t) || (is_zero(t) && (is_zero(a) || is_zero(b)) && is_zero(w)))) g.fail(Why::fma_range, bits(a), bits(b), bits(w));
    return t;
#else
    return g.fma(w, a, b);
#endif
}

struct Cell {
    int32_t x0, x1, y0, y1;
    float depth;
    uint32_t flag;
};
thread_local std::vector<Cell> plan;

struct Bounds {
    float b0, b1, d0, d1;   // the pair at the low end, and each pair's difference (high - low)
};

inline float ld(const uint8_t* p) {
    float f;
    std::memcpy(&f, p, 4);
    return f;
}
inline uint16_t ld16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}
inline void st(uint8_t* p, float f) { std::memcpy(p, &f, 4); }
inline void st16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }
inline float neg(float f) { return f32(bits(f) ^ 0x80000000u); }

// The bounds' entries a row (or column) of cells reads: an index past the count reads the first entry.
bool read_bounds(Guard& g, const uint8_t* base, uint32_t count, int32_t n, std::vector<Bounds>& out) {
    out.resize((size_t)n);
    for (int32_t i = 0; i < n; i++) {
        const uint8_t* e = base + ((uint32_t)i < count ? (size_t)i * 48u : 0u);
        const float b0 = g.in(ld(e)), b1 = g.in(ld(e + 4)), c0 = g.in(ld(e + 8)), c1 = g.in(ld(e + 12));
        out[(size_t)i] = {b0, b1, g.sub(c0, b0), g.sub(c1, b1)};
    }
    return g.ok;
}

struct Rows {
    float wy, xy, yy, zy;
};
// the part of a corner's transform that depends on the y only: row[3] - row[2] * y
inline Rows rows_at(Guard& g, const OccArgs& a, float y, bool z) {
    Rows r;
    r.wy = gf(g, a.vw[3], neg(a.vw[2]), y);
    r.xy = gf(g, a.vx[3], neg(a.vx[2]), y);
    r.yy = gf(g, a.vy[3], neg(a.vy[2]), y);
    r.zy = z ? gf(g, a.vz[3], neg(a.vz[2]), y) : 0.0f;
    return r;
}

// One corner at (px, pz): the screen x and y (the x and y rows over w: 1 / w, then the products) and, when asked, the z
// (minus the sum, then minus the z row's last term)
inline void corner(Guard& g, const OccArgs& a, const Rows& r, float px, float pz, bool z, float& nx, float& ny, float& nz) {
    const float wxy = gf(g, r.wy, a.vw[0], px), xxy = gf(g, r.xy, a.vx[0], px), yxy = gf(g, r.yy, a.vy[0], px);
    const float w = gf(g, wxy, a.vw[1], pz), x = gf(g, xxy, a.vx[1], pz), y = gf(g, yxy, a.vy[1], pz);
    const float inv = g.div(1.0f, w);
    nx = g.mul(x, inv);
    ny = g.mul(y, inv);
    if (z) {
        const float zxy = gf(g, r.zy, a.vz[0], px);
        nz = gf(g, neg(zxy), neg(a.vz[1]), pz);
    }
}

// The guest's clamp of a screen coordinate: above the limit it is the limit, below zero it is zero; then truncated
inline int32_t clamp_coord(float v, float limit) {
    float c = v;
    if (c > limit) c = limit;
    if (v < 0.0f) c = 0.0f;
    return cvtzs(c);
}

// Bits of the rows ly0 .. ly1 of a tile td wide, one bit at each row's first column: the product with a row's column
// mask spreads it over the rows
struct YSpread {
    uint16_t v[5][4][4];
    YSpread() {
        std::memset(v, 0, sizeof v);
        for (int td = 1; td <= 4; td++)
            for (int a = 0; a < td; a++)
                for (int b = a; b < td; b++) {
                    uint32_t s = 0;
                    for (int ly = a; ly <= b; ly++) s |= 1u << (ly * td);
                    v[td][a][b] = (uint16_t)s;
                }
    }
};
const YSpread& yspread() {
    static const YSpread t;
    return t;
}

inline void tile_hit(uint8_t* t, uint16_t bits_, uint8_t flag, float depth) {
    st16(t + 4, (uint16_t)(ld16(t + 4) | bits_));
    t[7] = (uint8_t)(t[7] | flag);
    if (ld(t) < depth) st(t, depth);
}

// A cell's rectangle (x0 <= x1, y0 <= y1, inside the screen) into the tiles it touches
void fill(const OccArgs& a, const Cell& c, const YSpread& ys) {
    const int32_t td = a.tile_dim, tw = a.tile_w;
    const int32_t tx0 = c.x0 / td, tx1 = c.x1 / td, ty0 = c.y0 / td, ty1 = c.y1 / td;
    const uint8_t flag = (uint8_t)c.flag;
    for (int32_t ty = ty0; ty <= ty1; ty++) {
        const int32_t ly0 = ty == ty0 ? c.y0 - ty * td : 0, ly1 = ty == ty1 ? c.y1 - ty * td : td - 1;
        const uint32_t spread = ys.v[td][ly0][ly1];
        uint8_t* row = a.tiles + 8 * (size_t)ty * (size_t)tw;
        if (tx0 == tx1) {
            const uint32_t lx = (1u << (c.x1 - tx0 * td + 1)) - (1u << (c.x0 - tx0 * td));
            tile_hit(row + 8 * (size_t)tx0, (uint16_t)(lx * spread), flag, c.depth);
            continue;
        }
        const uint32_t left = (1u << td) - (1u << (c.x0 - tx0 * td));
        tile_hit(row + 8 * (size_t)tx0, (uint16_t)(left * spread), flag, c.depth);
        const uint16_t mid = (uint16_t)(((1u << td) - 1u) * spread);
        for (int32_t tx = tx0 + 1; tx < tx1; tx++) tile_hit(row + 8 * (size_t)tx, mid, flag, c.depth);
        const uint32_t right = (1u << (c.x1 - tx1 * td + 1)) - 1u;
        tile_hit(row + 8 * (size_t)tx1, (uint16_t)(right * spread), flag, c.depth);
    }
}

inline uint8_t* mip_at(const OccArgs& a, uint64_t i) { return a.mips + 12 * (size_t)i; }

inline bool nonneg(float f) { return f >= 0.0f; }

// the guest's update of a pyramid entry (or the global range) with a depth range: valid = both ends non-negative; a valid
// entry keeps its minimum when it is below the new minimum, its maximum when above the new maximum
inline void merge(float& lo, float& hi, float nlo, float nhi) {
    const bool valid = nonneg(lo) && nonneg(hi);
    const float olo = lo, ohi = hi;
    lo = (valid && olo < nlo) ? olo : nlo;
    hi = (valid && ohi > nhi) ? ohi : nhi;
}

}   // namespace

int occ_apply(OccArgs& a) {
    const int32_t td = a.tile_dim;
    if (td < 1 || td > 4 || a.grid_w < 1 || a.grid_h < 1 || a.tile_w < 1 || a.tile_h < 1) return kOccState;
    const uint64_t grid_n = (uint64_t)(uint32_t)a.grid_w * (uint32_t)a.grid_h, tile_n = (uint64_t)(uint32_t)a.tile_w * (uint32_t)a.tile_h;
    if (grid_n > (1u << 20) || tile_n > (1u << 22) || a.mip_cap > (1u << 22)) return kOccState;
    if (a.full_mask != (1u << (td * td)) - 1u) return kOccState;
    if (a.n_mips > 0 && (a.mip_cap == 0 || !a.mips || !a.mip_descs)) return kOccState;
    if (!a.heights || !a.cell_flags || !a.x_bounds || !a.z_bounds || !a.tiles) return kOccState;
    // the screen is the tiles' size: every rectangle the clamps allow lies in the tile array
    const int64_t sw = (int64_t)a.tile_w * td, sh = (int64_t)a.tile_h * td;
    if (a.screen_h != sh || bits(a.sw) != bits((float)sw) || bits(a.sw_m1) != bits((float)(sw - 1)) ||
        bits(a.sh) != bits((float)sh) || bits(a.sh_m1) != bits((float)(sh - 1)))
        return kOccState;

    Guard g;
    g.in(a.y_min), g.in(a.y_max), g.in(a.height_step), g.in(a.far_depth), g.in(a.far_scale), g.in(a.cull_min_z);
    g.in(a.clamp_depth_min), g.in(a.flag_depth_thresh), g.in(a.bias);
    for (int i = 0; i < 4; i++) g.in(a.vx[i]), g.in(a.vy[i]), g.in(a.vz[i]), g.in(a.vw[i]);
    if (!g.ok) return kOccValue;
    const float y_range = g.sub(a.y_max, a.y_min);
    const float far_thresh = g.mul(a.far_depth, a.far_scale);

    thread_local std::vector<Bounds> xb, zb;
    if (!read_bounds(g, a.x_bounds, a.x_cnt, a.grid_w, xb) || !read_bounds(g, a.z_bounds, a.z_cnt, a.grid_h, zb)) return kOccValue;

    // ---- the cells: every value computed before the first write
    plan.clear();
    plan.reserve((size_t)grid_n);
    uint32_t pixel_count = 0;
    for (int32_t iy = 0; iy < a.grid_h; iy++) {
        const Bounds& z = zb[(size_t)iy];
        for (int32_t ix = 0; ix < a.grid_w; ix++) {
            const size_t idx = (size_t)iy * (size_t)a.grid_w + (size_t)ix;
            const float h = g.in(a.heights[idx]);
            const uint8_t raw = a.cell_flags[idx];
            const Bounds& x = xb[(size_t)ix];
            const bool zneed = !(h >= 1.0f);
            const float h2 = g.add(a.height_step, h);
            float min_x = FLT_MAX, max_x = -FLT_MAX, min_y = FLT_MAX, max_y = -FLT_MAX, min_z = FLT_MAX, max_z = -FLT_MAX;
            for (int k = 0; k < 2; k++) {
                const float th = k ? h2 : h;
                const float ty = gf(g, a.y_min, y_range, th);
                const Rows r = rows_at(g, a, ty, zneed);
                const float px[2] = {gf(g, x.b0, x.d0, th), gf(g, x.b1, x.d1, th)};
                const float pz[2] = {gf(g, z.b0, z.d0, th), gf(g, z.b1, z.d1, th)};
                for (int cx = 0; cx < 2; cx++)
                    for (int cz = 0; cz < 2; cz++) {
                        float nx, ny, nz = 0.0f;
                        corner(g, a, r, px[cx], pz[cz], zneed, nx, ny, nz);
                        if (min_x > nx) min_x = nx;
                        if (max_x < nx) max_x = nx;
                        if (min_y > ny) min_y = ny;
                        if (max_y < ny) max_y = ny;
                        if (zneed) {
                            if (min_z > nz) min_z = nz;
                            if (max_z < nz) max_z = nz;
                        }
                    }
            }
            if (!g.ok) return kOccValue;
            if (!zneed) min_z = max_z = a.far_depth;
            if (min_z < a.cull_min_z) continue;
            const uint32_t flag_hi = (min_z > a.flag_depth_thresh) ? 0u : a.flag_hi_bit;
            const uint32_t flag = (flag_hi | (a.flag_mask & raw)) & 0xffu;
            const float depth = (a.clamp_depth_min > max_z) ? a.clamp_depth_min : max_z;
            auto half = [&](float v) { return g.mul(g.add(v, 1.0f), 0.5f); };
            const float sx0 = gf(g, a.bias, half(min_x), a.sw);
            const float sy0 = gf(g, neg(a.bias), half(max_y), a.sh);
            const float sx1 = gf(g, neg(a.bias), half(max_x), a.sw);
            const float sy1 = gf(g, a.bias, half(min_y), a.sh);
            if (!g.ok) return kOccValue;
            Cell c;
            c.x0 = clamp_coord(sx0, a.sw_m1);
            c.x1 = clamp_coord(sx1, a.sw_m1);
            c.y0 = a.screen_h - 1 - clamp_coord(sy0, a.sh_m1);
            c.y1 = a.screen_h - 1 - clamp_coord(sy1, a.sh_m1);
            if (c.x0 > c.x1 || c.y0 > c.y1) continue;
            c.depth = depth;
            c.flag = flag;
            const uint32_t rect = (uint32_t)(c.x1 - c.x0 + 1) * (uint32_t)(c.y1 - c.y0 + 1);
            pixel_count += rect;
            if (a.interior) {
                const int32_t xl = (c.x0 + td - 1) / td, xh = (c.x1 + 1) / td, yl = (c.y0 + td - 1) / td, yh = (c.y1 + 1) / td;
                if (yl < yh && xl < xh) pixel_count -= (uint32_t)(xh - xl) * (uint32_t)(yh - yl) * ((uint32_t)(td * td) - 1u);
            }
            plan.push_back(c);
        }
    }
    const float inv_total = g.div(1.0f, (float)(int32_t)((uint32_t)a.tile_w * (uint32_t)a.tile_h));
    // the statistics: a count is below 2^22 and inv_total at least 2^-22, so every product is a normal number or zero
    if (!g.ok) return kOccValue;

    // ---- nothing can decline from here on: the writes
    const YSpread& ys = yspread();
    for (const Cell& c : plan) fill(a, c, ys);
    a.cells_kept = (uint32_t)plan.size();
    a.pixel_count = pixel_count;

    uint32_t far_cnt = 0, unfilled_cnt = 0, unflagged_cnt = 0;
    float g_min = -1.0f, g_max = -1.0f;
    uint8_t g_flags = 0;
    const uint32_t not_full = ~0u << (td * td);
    const uint16_t mip0_w = a.n_mips ? ld16(a.mip_descs) : 0;
    for (int32_t ty = 0; ty < a.tile_h; ty++) {
        uint8_t* row = a.tiles + 8 * (size_t)ty * (size_t)a.tile_w;
        for (int32_t tx = 0; tx < a.tile_w; tx++) {
            uint8_t* t = row + 8 * (size_t)tx;
            float d;
            if ((((uint32_t)ld16(t + 4)) ^ not_full) != 0xffffffffu) {
                t[6] = (uint8_t)(t[6] | 2u);
                d = a.far_depth;
                st(t, d);
                unfilled_cnt++;
            } else {
                d = ld(t);
                if (far_thresh <= d) {
                    t[6] = (uint8_t)(t[6] | 1u);
                    far_cnt++;
                }
                if ((t[7] & 3u) == 0) unflagged_cnt++;
            }
            const uint8_t tf = t[7];
            merge(g_min, g_max, d, d);
            g_flags = (uint8_t)(g_flags | tf);
            if (a.n_mips) {
                uint32_t mi = (uint32_t)(ty >> 1) * (uint32_t)mip0_w + (uint32_t)(tx >> 1);
                if (mi >= a.mip_cap) mi = 0;
                uint8_t* m = mip_at(a, mi);
                float lo = ld(m), hi = ld(m + 4);
                merge(lo, hi, d, d);
                st(m, lo);
                st(m + 4, hi);
                m[8] = (uint8_t)(m[8] | tf);
            }
        }
    }
    a.stats[0] = (float)far_cnt * inv_total;
    a.stats[1] = (float)unfilled_cnt * inv_total;
    a.stats[2] = inv_total * 0.0f;
    a.stats[3] = (float)unflagged_cnt * inv_total;
    a.global_min = g_min;
    a.global_max = g_max;
    a.global_flags = g_flags;

    if (a.n_mips >= 2) {
        for (uint32_t k = 0; k + 1 < a.n_mips; k++) {
            const uint8_t* sd = a.mip_descs + 6 * (size_t)(k < a.mip_desc_cnt ? k : 0u);
            const uint8_t* dd = a.mip_descs + 6 * (size_t)(k + 1 < a.mip_desc_cnt ? k + 1 : 0u);
            const uint16_t sw_ = ld16(sd), sh_ = ld16(sd + 2), so = ld16(sd + 4);
            const uint16_t dw = ld16(dd), doff = ld16(dd + 4);
            if (sh_ == 0 || sw_ == 0) continue;
            for (uint32_t sy = 0; sy < sh_; sy++) {
                const uint32_t drow = (sy >> 1) * (uint32_t)dw + (uint32_t)doff, srow = sy * (uint32_t)sw_ + (uint32_t)so;
                for (uint32_t sx = 0; sx < sw_; sx++) {
                    uint64_t s_off = (uint64_t)srow + sx;
                    if (s_off >= a.mip_cap) s_off = 0;
                    uint32_t d_off = drow + (sx >> 1);
                    if (d_off >= a.mip_cap) d_off = 0;
                    uint8_t* dm = mip_at(a, d_off);
                    if (((sy | sx) & 1u) == 0) {
                        st(dm, -1.0f);
                        st(dm + 4, -1.0f);
                        dm[8] = 0;
                    }
                    const uint8_t* sm = mip_at(a, s_off);
                    const float slo = ld(sm), shi = ld(sm + 4);
                    if (!(nonneg(slo) && nonneg(shi))) continue;
                    float lo = ld(dm), hi = ld(dm + 4);
                    merge(lo, hi, slo, shi);
                    st(dm, lo);
                    st(dm + 4, hi);
                    dm[8] = (uint8_t)(dm[8] | sm[8]);
                }
            }
        }
    }
    const uint8_t lim = a.max_mip_cfg < a.n_mips ? a.max_mip_cfg : a.n_mips;
    a.max_mip_out = (uint8_t)(lim - 1u);
    return kOccOk;
}

}   // namespace hl::math
