// Copyright (C) 2026 Sacrappy

// astc_block_kind.h and astc_opaque (gpu/vk/): which ASTC blocks are opaque or gray, read from their endpoints (port of
// Longshot de091ae29's tests/test_astc_opaque.cpp). The rule that matters: a block said opaque decodes to alpha 255 in every
// texel, and one said gray to red, green and blue one value (checked against suyu's full decode over the hand-built blocks of
// every footprint; tests/test_astc_opaque.py)
#include "../gpu/vk/astc_block_kind.h"
#include "astc_hand_blocks.h"
#include <cstdint>
#include <span>
#include "video_core/textures/astc.h"

#include <cstdio>
#include <vector>

static int failures = 0;
static void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

/// Every texel of the block decodes to alpha 255 (suyu's decoder: an error block decodes to transparent black)
static bool decodes_opaque(const uint8_t* b, uint32_t bw, uint32_t bh) {
    uint8_t out[12 * 12 * 4];
    Tegra::Texture::ASTC::DecompressSerial({b, 16}, bw, bh, 1, bw, bh, std::span<uint8_t>(out, bw * bh * 4));
    for (uint32_t i = 0; i < bw * bh; i++)
        if (out[4 * i + 3] != 255) return false;
    return true;
}

int main() {
    using namespace astc_block_kinds;
    expect(astc_block_opaque(hand::make_void_extent(10, 200, 30, 0xFFFF).b, 6, 6), "an LDR void extent of alpha 0xFFFF");
    expect(astc_block_opaque(hand::make_void_extent(10, 200, 30, 0xFF00).b, 6, 6), "a void extent whose alpha decodes to 255");
    expect(!astc_block_opaque(hand::make_void_extent(10, 200, 30, 0xFE00).b, 6, 6), "a void extent of alpha 254");
    {
        hand::Block hdr = hand::make_void_extent(10, 200, 30, 0xFFFF);
        hand::set_bits(hdr, 9, 1, 1);
        expect(!astc_block_opaque(hdr.b, 6, 6), "an HDR void extent");
    }
    expect(!astc_block_opaque(hand::make_error_block(0).b, 6, 6), "a reserved block mode");
    expect(!astc_block_opaque(hand::make_error_block(1).b, 6, 6), "four partitions and two planes");
    for (uint32_t cem : {0u, 1u, 6u, 8u, 9u})
        for (uint32_t parts = 1; parts <= 4; parts++) {
            // (a legal block: some of these combinations leave too few bits for the colour values, an error block)
            const hand::Block blk = hand::make_ldr_block(6, 6, parts, 37, false, 0, cem, true, 99 + cem);
            expect(astc_block_opaque(blk.b, 6, 6) == decodes_opaque(blk.b, 6, 6), "a mode without alpha: as its decode");
        }
    expect(astc_block_opaque(hand::make_ldr_block(6, 6, 1, 0, true, 3, 8, false, 5).b, 6, 6),
           "two planes, the second alpha, an RGB mode");
    expect(!astc_block_opaque(hand::make_void_extent(0, 0, 0, 0xFFFF).b, 3, 6), "a footprint outside 4..12");

    // (the rule, over the fixture's blocks of every footprint: all its kinds, modes with and without alpha)
    static const uint32_t fp[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8}, {10, 5}, {10, 6},
                                       {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    int said = 0, checked = 0;
    for (const auto& f : fp)
        for (uint32_t c = 0; c < 6; c++) {
            const std::vector<uint8_t> img = hand::image_blocks(f[0], f[1], 8, 8, c);
            for (size_t at = 0; at + 16 <= img.size(); at += 16) {
                const uint8_t* b = img.data() + at;
                checked++;
                if (!astc_block_opaque(b, f[0], f[1])) continue;
                said++;
                if (!decodes_opaque(b, f[0], f[1])) {
                    std::printf("FAIL: a block said opaque decodes with alpha under 255 (%ux%u, case %u, block %zu)\n", f[0], f[1],
                                c, at / 16);
                    failures++;
                }
            }
        }
    std::printf("astc_opaque: %d of %d fixture blocks said opaque, each decoding so\n", said, checked);

    // (gray: a block said gray decodes with red, green and blue one value in every texel; opaque and gray asked together give
    // what each gives alone)
    int grays = 0;
    for (const auto& f : fp)
        for (uint32_t c = 0; c < 6; c++) {
            const std::vector<uint8_t> img = hand::image_blocks(f[0], f[1], 8, 8, c);
            for (size_t at = 0; at + 16 <= img.size(); at += 16) {
                const uint8_t* b = img.data() + at;
                const uint32_t both = astc_block_kind(b, f[0], f[1], 3);
                expect((both & 1) == (astc_block_kind(b, f[0], f[1], 1) & 1), "opaque asked alone or with gray");
                expect((both & 2) == (astc_block_kind(b, f[0], f[1], 2) & 2), "gray asked alone or with opaque");
                if (!(both & 2)) continue;
                grays++;
                uint8_t out[12 * 12 * 4];
                Tegra::Texture::ASTC::DecompressSerial({b, 16}, f[0], f[1], 1, f[0], f[1],
                                                       std::span<uint8_t>(out, f[0] * f[1] * 4));
                bool gray = true;
                for (uint32_t i = 0; i < f[0] * f[1]; i++)
                    gray = gray && out[4 * i] == out[4 * i + 1] && out[4 * i + 1] == out[4 * i + 2];
                expect(gray, "a block said gray decodes gray");
            }
        }
    std::printf("astc_opaque: %d fixture blocks said gray, each decoding so\n", grays);
    for (uint32_t cem : {0u, 4u}) {   // (luminance, and luminance with alpha: gray whatever their values)
        const hand::Block blk = hand::make_ldr_block(6, 6, 1, 0, false, 0, cem, true, 7 + cem);
        expect(astc_block_kind(blk.b, 6, 6, 2) == 2, "a luminance mode is gray");
    }
    expect(astc_block_kind(hand::make_void_extent(0x1010, 0x1010, 0x1010, 0x8000).b, 6, 6, 3) == 2,
           "a gray void extent with alpha: gray, not opaque");
    expect(astc_block_kind(hand::make_void_extent(0x1010, 0x2010, 0x1010, 0xFFFF).b, 6, 6, 3) == 1,
           "a coloured opaque void extent: opaque, not gray");
    expect(said > 0 && said < checked, "the fixture has both");

    {
        const hand::Block rgb = hand::make_ldr_block(6, 6, 1, 0, false, 0, 8, true, 1);
        const hand::Block rgba = hand::make_void_extent(10, 20, 30, 0x8000);
        std::vector<uint8_t> img;
        auto add = [&](const hand::Block& b) { img.insert(img.end(), b.b, b.b + 16); };
        expect(!blocks_opaque(img.data(), img.size(), 6, 6), "no block");
        add(rgb), add(rgb);
        img.resize(img.size() + 48);   // (zero padding between levels)
        add(rgb);
        expect(blocks_opaque(img.data(), img.size(), 6, 6), "opaque blocks and zero padding");
        add(rgba);
        expect(!blocks_opaque(img.data(), img.size(), 6, 6), "one block with alpha among them");
        std::vector<uint8_t> zeros(64);
        expect(!blocks_opaque(zeros.data(), zeros.size(), 6, 6), "only padding");
        std::vector<uint8_t> part(img.begin(), img.begin() + 40);   // (a part block at the end: not read)
        expect(blocks_opaque(part.data(), part.size(), 6, 6), "two whole blocks and a part one");

        // (a storage read in parts, as vk_texture.cpp's helper threads do: the parts' answers and their `any` make the whole's)
        const auto in_parts = [&](const std::vector<uint8_t>& s, size_t cut) {
            bool any = false;
            const bool ok = blocks_scan(s.data(), cut, 6, 6, any) && blocks_scan(s.data() + cut, s.size() - cut, 6, 6, any);
            return ok && any;
        };
        std::vector<uint8_t> opaque(img.begin(), img.end() - 16);   // (the blocks and padding before the one with alpha)
        for (size_t cut = 0; cut <= opaque.size(); cut += 16)
            expect(in_parts(opaque, cut) == blocks_opaque(opaque.data(), opaque.size(), 6, 6), "parts of an opaque storage");
        for (size_t cut = 0; cut <= img.size(); cut += 16)
            expect(in_parts(img, cut) == blocks_opaque(img.data(), img.size(), 6, 6), "parts of a storage with alpha");
        bool any = false;
        expect(blocks_scan(zeros.data(), zeros.size(), 6, 6, any) && !any, "padding alone: nothing against, nothing seen");
    }

    // (Sacrappy's PR 168 review, the remake loop: an RGBA-mode block (colour mode 12) whose alpha endpoints are both 255
    // is opaque to the endpoint rule, and the old alpha-mode rule (astc_block_alpha's alpha_cem) said "alpha" whatever
    // the endpoints - the two disagreed at every upload, and the texture was made again, made again, across runs too.
    // The renderer reads the endpoint rule at both places now (test_astc_opaque.py checks the sources); this pins the
    // rule's answer on such a block: opaque, and it decodes so.)
    {
        hand::Block blk = hand::make_ldr_block(4, 4, 1, 0, false, 0, 12, true, 77);
        // (cem 12, one partition, a 4x4 direct grid: 26 weight bits, so the colour values get QUANT_256 and eight bits
        // each; the alpha endpoints are colour values 6 and 7, at bits 65..80)
        hand::set_bits(blk, 65, 8, 0xFF);
        hand::set_bits(blk, 73, 8, 0xFF);
        expect(decodes_opaque(blk.b, 4, 4), "an RGBA-mode block with alpha endpoints 255 decodes opaque");
        expect(astc_block_opaque(blk.b, 4, 4), "the endpoint rule says such a block opaque (no remake at its uploads)");
        blk.b[65 >> 3] &= (uint8_t)~(1u << (65 & 7));   // (one alpha endpoint 254: not opaque)
        expect(!astc_block_opaque(blk.b, 4, 4), "an alpha endpoint below 255 is not opaque");
    }

    if (failures) return 1;
    std::printf("astc_opaque: ok\n");
    return 0;
}