// Copyright (C) 2026 neotoxic (Longshot de091ae29, the ASTC blocks' kinds read from their endpoints)
// Ported from Longshot (GPL-3.0-or-later) for HeyListen: its texdecode tables and steps, as far as the colour endpoints.
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
// (longshot de091ae29, ported) What an ASTC block's colour endpoints say about it without decoding its texels
// (vk_texture.cpp reads them at a texture's creation and at its uploads; tests/test_astc_opaque.py). The steps are Longshot's
// texdecode/astc.cpp's decode_block's, as far as the colour endpoints (the weights are not read); this tree keeps them in one
// header of their own, because it has no texdecode folder (its ASTC decoder is suyu's, engine/gpu/third_party/suyu).
//
// A block counts as opaque only when every texel's alpha decodes to 255 whatever its weights: an LDR void extent of alpha 255,
// or every partition's two endpoint alphas at 255; as gray when every texel's red, green and blue are one, whatever its
// weights. An error block and an HDR mode count as neither.
#pragma once
#include <cstdint>
#include <cstring>

namespace astc_block_kinds {

inline constexpr uint32_t kAstcOpaque = 1, kAstcGray = 2;

// Quantization levels QUANT_2 .. QUANT_256 (index 0..20): bits / trits / quints per level.
static const uint8_t q_bits[21]   = {1, 0, 2, 0, 1, 3, 1, 2, 4, 2, 3, 5, 3, 4, 6, 4, 5, 7, 5, 6, 8};
static const uint8_t q_trits[21]  = {0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0};
static const uint8_t q_quints[21] = {0, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0};
enum { QUANT_6 = 4, QUANT_256 = 20 };

// Unquantization tables indexed by the raw ISE value (trit/quint << bits | bits), generated from the spec's formulas.
// Colours: QUANT_6..QUANT_256 -> 0..255. (Longshot's texdecode/astc.cpp)
static const uint8_t cunq_data[] = {
    /* 6 */
    0,255,51,204,102,153,
    /* 8 */
    0,36,73,109,146,182,219,255,
    /* 10 */
    0,255,28,227,56,199,84,171,113,142,
    /* 12 */
    0,255,69,186,23,232,92,163,46,209,116,139,
    /* 16 */
    0,17,34,51,68,85,102,119,136,153,170,187,204,221,238,255,
    /* 20 */
    0,255,67,188,13,242,80,175,27,228,94,161,40,215,107,148,54,201,121,134,
    /* 24 */
    0,255,33,222,66,189,99,156,11,244,44,211,77,178,110,145,22,233,55,200,88,167,121,134,
    /* 32 */
    0,8,16,24,33,41,49,57,66,74,82,90,99,107,115,123,132,140,148,156,165,173,181,189,198,206,214,222,
    231,239,247,255,
    /* 40 */
    0,255,32,223,65,190,97,158,6,249,39,216,71,184,104,151,13,242,45,210,78,177,110,145,19,236,52,203,
    84,171,117,138,26,229,58,197,91,164,123,132,
    /* 48 */
    0,255,16,239,32,223,48,207,65,190,81,174,97,158,113,142,5,250,21,234,38,217,54,201,70,185,86,169,
    103,152,119,136,11,244,27,228,43,212,59,196,76,179,92,163,108,147,124,131,
    /* 64 */
    0,4,8,12,16,20,24,28,32,36,40,44,48,52,56,60,65,69,73,77,81,85,89,93,97,101,105,109,113,117,121,125,
    130,134,138,142,146,150,154,158,162,166,170,174,178,182,186,190,195,199,203,207,211,215,219,223,227,
    231,235,239,243,247,251,255,
    /* 80 */
    0,255,16,239,32,223,48,207,64,191,80,175,96,159,112,143,3,252,19,236,35,220,51,204,67,188,83,172,
    100,155,116,139,6,249,22,233,38,217,54,201,71,184,87,168,103,152,119,136,9,246,25,230,42,213,58,197,
    74,181,90,165,106,149,122,133,13,242,29,226,45,210,61,194,77,178,93,162,109,146,125,130,
    /* 96 */
    0,255,8,247,16,239,24,231,32,223,40,215,48,207,56,199,64,191,72,183,80,175,88,167,96,159,104,151,
    112,143,120,135,2,253,10,245,18,237,26,229,35,220,43,212,51,204,59,196,67,188,75,180,83,172,91,164,
    99,156,107,148,115,140,123,132,5,250,13,242,21,234,29,226,37,218,45,210,53,202,61,194,70,185,78,177,
    86,169,94,161,102,153,110,145,118,137,126,129,
    /* 128 */
    0,2,4,6,8,10,12,14,16,18,20,22,24,26,28,30,32,34,36,38,40,42,44,46,48,50,52,54,56,58,60,62,64,66,68,
    70,72,74,76,78,80,82,84,86,88,90,92,94,96,98,100,102,104,106,108,110,112,114,116,118,120,122,124,
    126,129,131,133,135,137,139,141,143,145,147,149,151,153,155,157,159,161,163,165,167,169,171,173,175,
    177,179,181,183,185,187,189,191,193,195,197,199,201,203,205,207,209,211,213,215,217,219,221,223,225,
    227,229,231,233,235,237,239,241,243,245,247,249,251,253,255,
    /* 160 */
    0,255,8,247,16,239,24,231,32,223,40,215,48,207,56,199,64,191,72,183,80,175,88,167,96,159,104,151,
    112,143,120,135,1,254,9,246,17,238,25,230,33,222,41,214,49,206,57,198,65,190,73,182,81,174,89,166,
    97,158,105,150,113,142,121,134,3,252,11,244,19,236,27,228,35,220,43,212,51,204,59,196,67,188,75,180,
    83,172,91,164,99,156,107,148,115,140,123,132,4,251,12,243,20,235,28,227,36,219,44,211,52,203,60,195,
    68,187,76,179,84,171,92,163,100,155,108,147,116,139,124,131,6,249,14,241,22,233,30,225,38,217,46,
    209,54,201,62,193,70,185,78,177,86,169,94,161,102,153,110,145,118,137,126,129,
    /* 192 */
    0,255,4,251,8,247,12,243,16,239,20,235,24,231,28,227,32,223,36,219,40,215,44,211,48,207,52,203,56,
    199,60,195,64,191,68,187,72,183,76,179,80,175,84,171,88,167,92,163,96,159,100,155,104,151,108,147,
    112,143,116,139,120,135,124,131,1,254,5,250,9,246,13,242,17,238,21,234,25,230,29,226,33,222,37,218,
    41,214,45,210,49,206,53,202,57,198,61,194,65,190,69,186,73,182,77,178,81,174,85,170,89,166,93,162,
    97,158,101,154,105,150,109,146,113,142,117,138,121,134,125,130,2,253,6,249,10,245,14,241,18,237,22,
    233,26,229,30,225,34,221,38,217,42,213,46,209,50,205,54,201,58,197,62,193,66,189,70,185,74,181,78,
    177,82,173,86,169,90,165,94,161,98,157,102,153,106,149,110,145,114,141,118,137,122,133,126,129,
};
static const uint16_t cunq_off[16] = {0,6,14,24,36,52,72,96,128,168,216,280,360,456,584,744};  // QUANT_256: identity

// ---- bits ----

typedef struct { uint64_t lo, hi; } Bits128;

inline uint64_t load64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
    return v;
}

// n (<= 32) bits at pos; bits past 127 read as zero.
inline uint32_t rbits(const Bits128 *b, int pos, int n) {
    if (n == 0 || pos >= 128) return 0;
    uint64_t v;
    if (pos >= 64) v = b->hi >> (pos - 64);
    else if (pos == 0) v = b->lo;
    else v = b->lo >> pos | b->hi << (64 - pos);
    return (uint32_t)(v & ((1ull << n) - 1));
}

inline int ise_bitcount(int count, int q) {
    int n = count * q_bits[q];
    if (q_trits[q]) n += (8 * count + 4) / 5;
    if (q_quints[q]) n += (7 * count + 2) / 3;
    return n;
}

inline void trits_of(uint32_t T, int t[5]) {
    uint32_t C;
    if ((T >> 2 & 7) == 7) {
        C = (T >> 5 & 7) << 2 | (T & 3);
        t[4] = t[3] = 2;
    } else {
        C = T & 0x1F;
        if ((T >> 5 & 3) == 3) { t[4] = 2; t[3] = T >> 7 & 1; }
        else { t[4] = T >> 7 & 1; t[3] = T >> 5 & 3; }
    }
    if ((C & 3) == 3) {
        t[2] = 2; t[1] = C >> 4 & 1;
        t[0] = (C >> 3 & 1) << 1 | ((C >> 2 & 1) & ~(C >> 3) & 1);
    } else if ((C >> 2 & 3) == 3) {
        t[2] = 2; t[1] = 2; t[0] = C & 3;
    } else {
        t[2] = C >> 4 & 1; t[1] = C >> 2 & 3;
        t[0] = (C >> 1 & 1) << 1 | ((C & 1) & ~(C >> 1) & 1);
    }
}

inline void quints_of(uint32_t Q, int q[3]) {
    if ((Q >> 1 & 3) == 3 && (Q >> 5 & 3) == 0) {
        uint32_t q0 = Q & 1;
        q[2] = (int)(q0 << 2 | ((Q >> 4 & 1) & ~q0 & 1) << 1 | ((Q >> 3 & 1) & ~q0 & 1));
        q[1] = q[0] = 4;
        return;
    }
    uint32_t C;
    if ((Q >> 1 & 3) == 3) { q[2] = 4; C = (Q >> 3 & 3) << 3 | (~(Q >> 5) & 3) << 1 | (Q & 1); }
    else { q[2] = Q >> 5 & 3; C = Q & 0x1F; }
    if ((C & 7) == 5) { q[1] = 4; q[0] = C >> 3 & 3; }
    else { q[1] = C >> 3 & 3; q[0] = C & 7; }
}

// Decodes count raw ISE values (tq << bits | bits) starting at bit pos.
inline void ise_decode(const Bits128 *b, int pos, int count, int q, uint8_t *out) {
    int nb = q_bits[q];
    if (q_trits[q]) {
        static const uint8_t tb[5] = {2, 2, 1, 2, 1}, ts[5] = {0, 2, 4, 5, 7};
        for (int i = 0; i < count; i += 5) {
            uint32_t m[5], T = 0;
            int k = 0, t[5];
            for (; k < 5 && i + k < count; k++) {
                m[k] = rbits(b, pos, nb); pos += nb;
                T |= rbits(b, pos, tb[k]) << ts[k]; pos += tb[k];
            }
            trits_of(T, t);
            for (int j = 0; j < k; j++) out[i + j] = (uint8_t)((uint32_t)t[j] << nb | m[j]);
        }
    } else if (q_quints[q]) {
        static const uint8_t qb[3] = {3, 2, 2}, qs[3] = {0, 3, 5};
        for (int i = 0; i < count; i += 3) {
            uint32_t m[3], Q = 0;
            int k = 0, v[3];
            for (; k < 3 && i + k < count; k++) {
                m[k] = rbits(b, pos, nb); pos += nb;
                Q |= rbits(b, pos, qb[k]) << qs[k]; pos += qb[k];
            }
            quints_of(Q, v);
            for (int j = 0; j < k; j++) out[i + j] = (uint8_t)((uint32_t)v[j] << nb | m[j]);
        }
    } else {
        for (int i = 0; i < count; i++, pos += nb) out[i] = (uint8_t)rbits(b, pos, nb);
    }
}

// ---- block mode ----

typedef struct { int wx, wy, dual, quant, wbits; } BlockMode;

inline bool block_mode_2d(uint32_t m, uint32_t bw, uint32_t bh, BlockMode *bm) {
    uint32_t r = m >> 4 & 1, h = m >> 9 & 1, d = m >> 10 & 1, a = m >> 5 & 3;
    int wx, wy;
    if (m & 3) {
        r |= (m & 3) << 1;
        uint32_t b = m >> 7 & 3;
        switch (m >> 2 & 3) {
        case 0: wx = b + 4; wy = a + 2; break;
        case 1: wx = b + 8; wy = a + 2; break;
        case 2: wx = a + 2; wy = b + 8; break;
        default:
            b &= 1;
            if (m & 0x100) { wx = b + 2; wy = a + 2; }
            else { wx = a + 2; wy = b + 6; }
            break;
        }
    } else {
        r |= (m >> 2 & 3) << 1;
        if ((m >> 2 & 3) == 0) return false;
        uint32_t b = m >> 9 & 3;
        switch (m >> 7 & 3) {
        case 0: wx = 12; wy = a + 2; break;
        case 1: wx = a + 2; wy = 12; break;
        case 2: wx = a + 6; wy = b + 6; d = 0; h = 0; break;
        default:
            if (a == 0) { wx = 6; wy = 10; }
            else if (a == 1) { wx = 10; wy = 6; }
            else return false;
            break;
        }
    }
    int count = wx * wy * (int)(d + 1);
    bm->wx = wx; bm->wy = wy; bm->dual = (int)d;
    bm->quant = (int)(r - 2 + 6 * h);
    bm->wbits = ise_bitcount(count, bm->quant);
    return count <= 64 && bm->wbits >= 24 && bm->wbits <= 96 && wx <= (int)bw && wy <= (int)bh;
}

// ---- partitions ----

inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

// e[0..3] endpoint 0, e[4..7] endpoint 1 (8-bit). Returns false for an HDR mode.
inline bool unpack_endpoints(int cem, const uint8_t *v, int e0[4], int e1[4]) {
    switch (cem) {
    case 0:  // L direct
        e0[0] = e0[1] = e0[2] = v[0]; e1[0] = e1[1] = e1[2] = v[1];
        e0[3] = e1[3] = 255;
        return true;
    case 1: {  // L delta
        int l0 = v[0] >> 2 | (v[1] & 0xC0);
        int l1 = l0 + (v[1] & 0x3F);
        if (l1 > 255) l1 = 255;
        e0[0] = e0[1] = e0[2] = l0; e1[0] = e1[1] = e1[2] = l1;
        e0[3] = e1[3] = 255;
        return true;
    }
    case 4:  // LA direct
        e0[0] = e0[1] = e0[2] = v[0]; e1[0] = e1[1] = e1[2] = v[1];
        e0[3] = v[2]; e1[3] = v[3];
        return true;
    case 5: {  // LA delta
        int l0 = v[0], l1 = v[1], a0 = v[2], a1 = v[3];
        l0 |= (l1 & 0x80) << 1; a0 |= (a1 & 0x80) << 1;
        l1 &= 0x7F; a1 &= 0x7F;
        if (l1 & 0x40) l1 -= 0x80;
        if (a1 & 0x40) a1 -= 0x80;
        l0 >>= 1; a0 >>= 1; l1 >>= 1; a1 >>= 1;  // arithmetic shift of the signed deltas
        l1 = clamp255(l1 + l0); a1 = clamp255(a1 + a0);
        e0[0] = e0[1] = e0[2] = l0; e1[0] = e1[1] = e1[2] = l1;
        e0[3] = a0; e1[3] = a1;
        return true;
    }
    case 6:  // RGB scale
    case 10: {  // RGB scale + two alphas
        int s = v[3];
        for (int c = 0; c < 3; c++) { e1[c] = v[c]; e0[c] = v[c] * s >> 8; }
        if (cem == 6) e0[3] = e1[3] = 255;
        else { e0[3] = v[4]; e1[3] = v[5]; }
        return true;
    }
    case 8:  // RGB(A) direct
    case 12: {
        int a[4] = {v[0], v[2], v[4], cem == 12 ? v[6] : 0};
        int b[4] = {v[1], v[3], v[5], cem == 12 ? v[7] : 0};
        if (a[0] + a[1] + a[2] > b[0] + b[1] + b[2]) {  // blue contraction: swap + uncontract
            for (int c = 0; c < 4; c++) { e0[c] = b[c]; e1[c] = a[c]; }
            e0[0] = (e0[0] + e0[2]) >> 1; e0[1] = (e0[1] + e0[2]) >> 1;
            e1[0] = (e1[0] + e1[2]) >> 1; e1[1] = (e1[1] + e1[2]) >> 1;
        } else {
            for (int c = 0; c < 4; c++) { e0[c] = a[c]; e1[c] = b[c]; }
        }
        if (cem == 8) e0[3] = e1[3] = 255;
        return true;
    }
    case 9:  // RGB(A) base + delta
    case 13: {
        int n = cem == 13 ? 4 : 3;
        int a[4] = {0, 0, 0, 0}, b[4] = {0, 0, 0, 0};
        for (int c = 0; c < n; c++) {
            int base = v[2 * c], delta = v[2 * c + 1];
            a[c] = base >> 1 | (delta & 0x80);
            b[c] = delta >> 1 & 0x3F;
            if (b[c] & 0x20) b[c] -= 0x40;
        }
        int sum = b[0] + b[1] + b[2];
        for (int c = 0; c < 4; c++) b[c] += a[c];
        if (sum < 0) {  // swap + uncontract
            for (int c = 0; c < 4; c++) { e0[c] = b[c]; e1[c] = a[c]; }
            e0[0] = (e0[0] + e0[2]) >> 1; e0[1] = (e0[1] + e0[2]) >> 1;
            e1[0] = (e1[0] + e1[2]) >> 1; e1[1] = (e1[1] + e1[2]) >> 1;
        } else {
            for (int c = 0; c < 4; c++) { e0[c] = a[c]; e1[c] = b[c]; }
        }
        for (int c = 0; c < 4; c++) { e0[c] = clamp255(e0[c]); e1[c] = clamp255(e1[c]); }
        if (cem == 9) e0[3] = e1[3] = 255;
        return true;
    }
    default:  // 2, 3, 7, 11, 14, 15: HDR
        return false;
    }
}

// ---- what a block's header says ----

enum : uint32_t {
    kHeadValid = 1, kHeadNoAlpha = 2, kHeadLuminance = 4, kHeadDual = 8,   // (then ccount << 4, cq << 10, `below` << 15:
};                                                                            // (ccount needs 6 bits here, 32 at most)

/// What a block's header says (its mode, partitions and colour modes; the footprint given): 0 an error block (or four
/// partitions and two planes), else kHeadValid, kHeadNoAlpha where no mode of it has alpha (luminance 0 and 1, RGB 6, 8 and 9:
/// alpha 255 whatever their values), kHeadLuminance where all are luminance ones (0, 1, 4, 5: red, green and blue one value),
/// kHeadDual, and the colour values' count and quantization and where the bits below the weights start. cem: each partition's
/// colour mode, filled in
inline uint32_t block_head(const Bits128& b, uint32_t mode, uint32_t bw, uint32_t bh, int pcount, int cem[4]) {
    BlockMode bm;
    if (!block_mode_2d(mode, bw, bh, &bm)) return 0;
    if (bm.dual && pcount == 4) return 0;
    int below = 128 - bm.wbits, high = 0;
    if (pcount == 1) {
        cem[0] = (int)(b.lo >> 13 & 0xF);
    } else {
        high = 3 * pcount - 4;
        below -= high;
        const uint32_t enc = (uint32_t)(b.lo >> 23 & 0x3F) | rbits(&b, below, high) << 6;
        uint32_t base = enc & 3;
        if (base == 0) {
            for (int i = 0; i < pcount; i++) cem[i] = (int)(enc >> 2 & 0xF);
            below += high;
            high = 0;
        } else {
            base--;
            for (int i = 0; i < pcount; i++) cem[i] = (int)(((enc >> (2 + i) & 1) + base) << 2);
            for (int i = 0; i < pcount; i++) cem[i] |= (int)(enc >> (2 + pcount + 2 * i) & 3);
        }
    }
    int ccount = 0;
    for (int i = 0; i < pcount; i++) ccount += ((cem[i] >> 2) + 1) * 2;
    // (HeyListen adaptation: 32, not Longshot texdecode's 18: four partitions of an RGBA mode carry 8 colour values each, and
    // this tree's decoders take them - suyu's DecodeColorValues computes them per mode, and its GPU decoder's phase 1 holds
    // <=32 decoded colour values)
    if (ccount > 32) return 0;
    int cbits = (pcount == 1 ? 111 : 99) - bm.wbits - high - (bm.dual ? 2 : 0);
    if (cbits < 0) cbits = 0;
    int cq = -1;
    for (int q = 20; q >= 0; q--)
        if (ise_bitcount(ccount, q) <= cbits) {
            cq = q;
            break;
        }
    if (cq < QUANT_6) return 0;
    bool no_alpha = true, luminance = true;   // (no alpha: 84% of the game's blocks)
    for (int p = 0; p < pcount; p++) {
        no_alpha = no_alpha && (cem[p] == 0 || cem[p] == 1 || cem[p] == 6 || cem[p] == 8 || cem[p] == 9);
        luminance = luminance && (cem[p] == 0 || cem[p] == 1 || cem[p] == 4 || cem[p] == 5);
    }
    return kHeadValid | (no_alpha ? (uint32_t)kHeadNoAlpha : 0u) | (luminance ? (uint32_t)kHeadLuminance : 0u) |
           (bm.dual ? (uint32_t)kHeadDual : 0u) |
           (uint32_t)ccount << 4 | (uint32_t)cq << 10 | (uint32_t)below << 15;
}

/// One partition's header is its block's low 17 bits: what they say, remembered for the thread (a texture's blocks share a few)
struct HeadMemo {
    uint32_t key[1024], val[1024];
};

/// What every texel of one block is, read from its endpoints alone (the weights are not decoded), of the kinds in `want`:
/// kAstcOpaque (alpha 255), kAstcGray (red, green and blue one value). 0 for an error block or an HDR mode
inline uint32_t astc_block_kind(const uint8_t block[16], uint32_t bw, uint32_t bh, uint32_t want) {
    if (bw < 4 || bh < 4 || bw > 12 || bh > 12 || !want) return 0;
    Bits128 b = {load64(block), load64(block + 8)};
    const uint32_t mode = (uint32_t)(b.lo & 0x7FF);
    if ((mode & 0x1FF) == 0x1FC) {   // (a void extent: LDR, the colour's top 8 bits; decode_block's checks of its extent)
        if (mode & 0x200) return 0;
        if ((b.lo >> 10 & 3) != 3) return 0;
        const uint32_t s0 = rbits(&b, 12, 13), s1 = rbits(&b, 25, 13), t0 = rbits(&b, 38, 13), t1 = rbits(&b, 51, 13);
        const bool all_ones = s0 == 0x1FFF && s1 == 0x1FFF && t0 == 0x1FFF && t1 == 0x1FFF;
        if ((s0 >= s1 || t0 >= t1) && !all_ones) return 0;
        return want & ((block[15] == 0xFF ? kAstcOpaque : 0) | (block[9] == block[11] && block[11] == block[13] ? kAstcGray : 0));
    }
    const int pcount = (int)(b.lo >> 11 & 3) + 1;
    int cem[4];
    uint32_t head;
    // (one partition: its header is the block's low 17 bits; several with one colour mode for all (its 6 bits at 23 say so,
    // their low 2 bits 0): the mode, the count and those 6 bits, the partition index between them not part of it)
    const bool same_cem = pcount > 1 && (b.lo >> 23 & 3) == 0;
    if (pcount == 1 || same_cem) {
        thread_local HeadMemo memo{};
        const uint32_t key = pcount == 1 ? (uint32_t)(b.lo & 0x1FFFF) | bw << 17 | bh << 21 | 1u << 31
                                         : (uint32_t)(b.lo & 0x1FFF) | (uint32_t)(b.lo >> 23 & 0x3F) << 13 | bw << 19 | bh << 23 | 3u << 30;
        const uint32_t slot = (key * 0x9E3779B1u) >> 22;
        if (memo.key[slot] == key) {
            head = memo.val[slot];
        } else {
            head = block_head(b, mode, bw, bh, pcount, cem);
            memo.key[slot] = key, memo.val[slot] = head;
        }
        const int c = pcount == 1 ? (int)(b.lo >> 13 & 0xF) : (int)(b.lo >> 25 & 0xF);
        for (int i = 0; i < pcount; i++) cem[i] = c;
    } else {
        head = block_head(b, mode, bw, bh, pcount, cem);
    }
    if (!head) return 0;
    uint32_t kind = want, known = 0;
    if (head & kHeadNoAlpha) known |= kAstcOpaque;
    if (want & kAstcGray) {
        // (two planes, the second weighing red, green or blue apart: not gray. ccs: the two bits under the weights and the modes')
        const int ccs = head & kHeadDual ? (int)rbits(&b, (int)(head >> 15 & 0xFF) - 2, 2) : 3;
        if (ccs != 3) kind &= ~kAstcGray;
        else if (head & kHeadLuminance) known |= kAstcGray;
    }
    if (!(kind & ~known)) return kind;   // (all it is asked known from its header)
    const int ccount = (int)(head >> 4 & 63), cq = (int)(head >> 10 & 31);
    uint8_t cv[32];
    ise_decode(&b, pcount == 1 ? 17 : 29, ccount, cq, cv);
    if (cq != QUANT_256) {
        const uint8_t* ct = cunq_data + cunq_off[cq - QUANT_6];
        for (int i = 0; i < ccount; i++) cv[i] = ct[cv[i]];
    }
    for (int p = 0, k = 0; p < pcount; p++) {
        int e0[4], e1[4];
        if (!unpack_endpoints(cem[p], cv + k, e0, e1)) return 0;   // (HDR: magenta, but an error block)
        if (!(known & kAstcOpaque) && (e0[3] != 255 || e1[3] != 255)) kind &= ~kAstcOpaque;
        if (!(known & kAstcGray) && (e0[0] != e0[1] || e0[1] != e0[2] || e1[0] != e1[1] || e1[1] != e1[2])) kind &= ~kAstcGray;
        k += ((cem[p] >> 2) + 1) * 2;
    }
    return kind;
}

/// Whether every texel of one block decodes to alpha 255, read from its endpoints alone
inline bool astc_block_opaque(const uint8_t block[16], uint32_t bw, uint32_t bh) {
    return astc_block_kind(block, bw, bh, kAstcOpaque) != 0;
}

/// All 16 bytes zero: no block an encoder writes (a reserved mode); the padding of a layout, or an error block
inline bool block_zero(const uint8_t* b) {
    uint64_t lo, hi;
    std::memcpy(&lo, b, 8);
    std::memcpy(&hi, b + 8, 8);
    return (lo | hi) == 0;
}

/// `bytes` of a texture's storage, whole blocks of footprint bw x bh (16 bytes each) and the zero padding between them: the
/// kinds of `want` every block is (`any` set where a block was seen). Stops once none is left
inline uint32_t blocks_kinds(const uint8_t* p, uint64_t bytes, uint32_t bw, uint32_t bh, uint32_t want, bool& any) {
    for (uint64_t at = 0; at + 16 <= bytes && want; at += 16) {
        if (block_zero(p + at)) continue;
        want = astc_block_kind(p + at, bw, bh, want);
        any = true;
    }
    return want;
}

/// No block that is not opaque (`any` set where an opaque one was seen)
inline bool blocks_scan(const uint8_t* p, uint64_t bytes, uint32_t bw, uint32_t bh, bool& any) {
    return blocks_kinds(p, bytes, bw, bh, kAstcOpaque, any) != 0;
}

/// The whole of a storage: every block opaque, and one at least
inline bool blocks_opaque(const uint8_t* p, uint64_t bytes, uint32_t bw, uint32_t bh) {
    bool any = false;
    return blocks_scan(p, bytes, bw, bh, any) && any;
}

} // namespace astc_block_kinds