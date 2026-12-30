// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// HeyListen native engine: the game's software occlusion rasterizer (f_808226e0, the heightfield cells' rasterization into
// tiles and the Hi-Z pyramid built from them: the guest code from 0x80822b6c to 0x8082385c).
//
// Credit: the idea of moving this loop onto a host kernel, the reading of what it computes (the cell's eight-corner box, the
// bit-parallel tile fill that replaces the per-pixel loop, the pyramid reduction) and the shape of the differential test come
// from siantm's Longshot commit a5cae004d ("native host AVX2/bit-parallel software occlusion rasterizer (f_808226e0)",
// GPL-3 like this tree). This is a new implementation under this tree's rules (hl/math/Exact.h): every floating-point
// operation is one call of the Guard, in the guest's order; a call that meets a value outside the Guard's rules, or a layout
// it does not know, is declined before the first write and the translation runs.
//
// What the guest does, cell by cell (iy over rows, ix over columns, h the cell's height, h2 = step + h):
//   the box of the cell's eight corners (x and z interpolated between the bounds' two pairs at h and at h2, y = ymin + range * h,
//   each corner a 4-row transform, its x and y divided by w: two roundings, 1/w then the product); z only when h < 1 (else the
//   far depth); the cell is dropped when the box's nearest z is below the cull limit; else its flag, depth, and the pixel
//   rectangle [x0, x1] x [y0, y1] (the box scaled to the screen and clamped) are made, and every tile the rectangle touches gets
//   its mask bits ORed, its status ORed with the flag and its depth raised to the cell's. Then every tile is classified (filled
//   or not, far, flagged), the statistics and the global depth range are made, the pyramid's first level is reduced from the
//   tiles and each next level from the last.
#ifndef HL_MATH_OCC_RASTER_H
#define HL_MATH_OCC_RASTER_H

#include <cstdint>

namespace hl::math {

struct OccArgs {
    int32_t grid_w, grid_h;       // the heightfield's cells
    int32_t tile_w, tile_h;       // the tiles (8 bytes each: depth float, mask u16, pad u8, status u8)
    uint32_t x_cnt, z_cnt;        // the bounds' entries (48 bytes each, the first four floats read); an index past the count reads entry 0
    uint32_t mip_cap;             // the pyramid's entries (12 bytes each: min float, max float, flags u8)
    uint32_t mip_desc_cnt;        // the level descriptors (6 bytes each: width u16, height u16, offset u16)
    uint32_t full_mask;           // the guest's mask of a full tile
    uint32_t flag_mask, flag_hi_bit;
    uint8_t tile_dim;             // a tile's side in pixels, 1 to 4
    uint8_t n_mips, max_mip_cfg;
    bool interior;                // the guest's interior-tile fast path (only the pixel count depends on it)

    float y_min, y_max, height_step, far_depth, far_scale, cull_min_z, clamp_depth_min, flag_depth_thresh, bias;
    float sw, sw_m1, sh, sh_m1;   // the screen's size and size - 1 as the guest holds them
    float vx[4], vy[4], vz[4], vw[4];   // the transform's four rows, x, y, z, w (lane 3 the constant, 2 the y factor, 0 and 1 x and z)
    int32_t screen_h;

    const float* heights;         // grid_w * grid_h
    const uint8_t* cell_flags;    // grid_w * grid_h
    const uint8_t* x_bounds;      // the first entry's 16 bytes at least, entries 48 bytes apart
    const uint8_t* z_bounds;
    const uint8_t* mip_descs;     // max(1, min(n_mips, mip_desc_cnt)) entries
    uint8_t* tiles;               // tile_w * tile_h entries, read and written
    uint8_t* mips;                // mip_cap entries, read and written (n_mips > 0)

    // out
    uint32_t pixel_count;         // the guest's w8
    float stats[4];               // what goes to the object's +0x690 .. +0x69c
    float global_min, global_max; // +0x6a0, +0x6a4
    uint8_t global_flags;         // +0x6a8
    uint8_t max_mip_out;          // +0x6da
    uint32_t cells_kept;          // cells that made a rectangle (a statistic)
};

// 0: answered (tiles, mips and the out fields written); else the reason nothing was written
enum OccWhy : int {
    kOccOk = 0,
    kOccState = 1,    // a layout or a constant the kernel does not know (sizes, tile dimension, a mask, the screen's size)
    kOccValue = 2,    // a value outside the rules of hl/math/Exact.h
};
int occ_apply(OccArgs& a);

}   // namespace hl::math

#endif
