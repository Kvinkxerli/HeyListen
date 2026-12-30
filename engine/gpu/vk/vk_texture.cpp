// Copyright (C) 2026 Sacrappy

// Textures: one VkImage per texture storage (vk_texture.h). After totk-pc-recomp's runtime/vk_texture.c (MIT,
// Copyright (c) 2026 the totk-pc-recomp authors): the cache keyed by storage address plus descriptor, uploads on first
// use and when page write generations show the storage written, the GPU-owned rule (an image the GPU wrote is the
// content), every image in GENERAL layout, deferred destruction. The GPU ASTC decode is Eden's
// (video_core/host_shaders/astc_decoder.comp and renderer_vulkan/vk_compute_pass.cpp ASTCDecoderPass, GPL), the CPU
// unswizzle suyu's (video_core/textures/decoders.cpp, with the Switch 2 GOB swizzle).
//
// Formats share images by class: an image is made in the format first asked for (sRGB as its UNORM twin), with
// MUTABLE_FORMAT, so that a texture rendered as RGBA8 and sampled as RGBA8_SRGB, or written as R32UI and read as
// RGBA8, is one image. A class is the bytes per block for uncompressed colour, the format family for BC and ASTC,
// the format itself for depth / stencil.
#include <algorithm>
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#if defined(__linux__)
#include <malloc.h>
#include <unistd.h>   // (sysconf: system_ram_bytes)
#endif
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <exception>
#include <map>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "vk_texture.h"
#include "evict_reason.h"
#include "vk_ledger.h"   // (RX_VK_LEDGER)
#include "vk_menu.h"
#include "vk_draw.h"
#include "commit_grow_rule.h"   // (COMMIT1: RX_VK_COMMIT_GROW's rule)
#include "linux_pressure.h"   // (Longshot f1b17d59: /proc/meminfo's reserves and the budget hold)
#include "vk_gprof.h"
#include "vk_dump.h"
#include "vk_jobs.h"
#include "gone_ring.h"   // (TICK-052)
#include "touch_fast.h"   // (stream PIPE1, RX_VK_TOUCH_FAST)

#include <span>

#include "video_core/textures/astc.h"
#include "video_core/textures/decoders.h"

#include "host_shaders/astc_decoder_comp_spv.h"
#include "host_shaders/bc_encoder_comp_spv.h"
#include "shaders/astc_bc_encode_comp_spv.h"
#include "bc_levels.h"
#include "vk_bc_disk.h"   // (TEXCACHE: the BC blocks on disk between sessions)
#include "bc_disk_sync.h"   // (JOBS1: RX_VK_BC_DISK_SYNC's rule)
#include "vk_paths.h"
#include "msync_diff.h"   // (TICK-051: the BC cache's content hash)
#include "astc_bc_policy.h"
#include "astc_kinds_file.h"   // (Longshot de091ae29 port: what the ASTC blocks of a content were found to be, between runs)
#include "astc_block_kind.h"   // (Longshot de091ae29 port: which ASTC blocks are opaque or gray, read from their endpoints)
#include "astc_cpu_policy.h"
#include "tex_low.h"   // (HeyListen: the Texture resolution option's Low)
#include "drawn_writeback.h"
#include "keep_rendered.h"
#include "target_overlap.h"
#include "target_pool.h"
#include "vram_allowance.h"   // (Longshot 8941d01b4: the budget's floor gives way past the allowance)
#include "dead_targets.h"
#include "gpu_write_history.h"
#include "host_shaders/block_linear_unswizzle_2d_comp_spv.h"
#include "vk_work.h"   // (after the others: counts the commands that do GPU work, for full_barrier)

namespace mkwvk {
extern std::atomic<int> vram_alloc_failures;   // (TICK-023, vk_vma.cpp)
namespace {

uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

// ---- formats ----
std::mutex fmt_mu;
std::unordered_map<int, VkFormatProperties> fmt_cache;
VkFormatProperties format_props(VkFormat f) {
    std::lock_guard lk(fmt_mu);
    auto it = fmt_cache.find((int)f);
    if (it != fmt_cache.end()) return it->second;
    VkFormatProperties p{};
    vkGetPhysicalDeviceFormatProperties(dev.physical, f, &p);
    fmt_cache[(int)f] = p;
    return p;
}
bool is_bc(VkFormat f) {
    return f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK;
}
bool is_astc(VkFormat f) {
    return f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
}
/// The UNORM twin of an sRGB format (the image's format: storage writes and every view format of the class)
VkFormat linear_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK;
    case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK;
    case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_BC7_UNORM_BLOCK;
    default:
        if (is_astc(f) && ((f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) & 1)) return (VkFormat)(f - 1);
        return f;
    }
}
/// 3-component formats are not image formats on NVIDIA: the image holds 4 (alpha one), the upload widens them
VkFormat widened(VkFormat f, int* from_bpb) {
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: *from_bpb = 3; return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: *from_bpb = 3; return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: *from_bpb = 3; return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: *from_bpb = 3; return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: *from_bpb = 6; return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: *from_bpb = 6; return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: *from_bpb = 6; return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: *from_bpb = 6; return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: *from_bpb = 6; return VK_FORMAT_R16G16B16A16_SINT;
    case VK_FORMAT_R32G32B32_SFLOAT: *from_bpb = 12; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case VK_FORMAT_R32G32B32_UINT: *from_bpb = 12; return VK_FORMAT_R32G32B32A32_UINT;
    case VK_FORMAT_R32G32B32_SINT: *from_bpb = 12; return VK_FORMAT_R32G32B32A32_SINT;
    default: *from_bpb = 0; return f;
    }
}
/// A storage-capable view format of the image's class (sRGB views cannot be storage)
VkFormat storage_view_format(VkFormat f) {
    f = linear_twin(f);
    if (format_props(f).optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) return f;
    switch (f) {   // (same class, a format storage can be)
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: case VK_FORMAT_R8G8B8A8_SNORM: return VK_FORMAT_R32_UINT;
    case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: return VK_FORMAT_R32G32_UINT;
    case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R16_SNORM: return VK_FORMAT_R16_UINT;
    case VK_FORMAT_R8_SNORM: return VK_FORMAT_R8_UINT;
    // (compressed: one block a texel, written raw by the game's encoders)
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC4_UNORM_BLOCK:
    case VK_FORMAT_BC4_SNORM_BLOCK: return VK_FORMAT_R32G32_UINT;
    case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC5_UNORM_BLOCK:
    case VK_FORMAT_BC5_SNORM_BLOCK: case VK_FORMAT_BC6H_UFLOAT_BLOCK: case VK_FORMAT_BC6H_SFLOAT_BLOCK:
    case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_R32G32B32A32_UINT;
    default: return f;
    }
}
/// The class an image format shares images by (see the top of the file)
uint32_t format_class(VkFormat vf, int nvn_format, int bpb, bool astc_decoded) {
    if (astc_decoded) return 0x30000u | (uint32_t)(nvn_format - 0x79) % 14;
    if (is_depth_format(vf)) return 0x10000u | (uint32_t)vf;
    if (is_bc(vf) || is_astc(vf)) return 0x20000u | (uint32_t)linear_twin(vf);
    int from = 0;
    widened(vf, &from);
    // (RGB10A2 a class of its own (#2038, moosky73): the game's window textures are RGBA8 until it is told its display is HDR10,
    // then RGB10A2 at the same addresses. Shared by class, a window texture first made as RGBA8 stayed RGBA8, the native-HDR present
    // (vk_replay.cpp: the image's format) took it for an SDR picture, and one frame in three was grey)
    return 0x40000u | (uint32_t)bpb | (from ? 0x100u : 0u) | (vf == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? 0x200u : 0u);
}

VkComponentSwizzle component(unsigned s) {
    switch (s) {
    case NVN_TEXTURE_SWIZZLE_ZERO: return VK_COMPONENT_SWIZZLE_ZERO;
    case NVN_TEXTURE_SWIZZLE_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    case NVN_TEXTURE_SWIZZLE_R: return VK_COMPONENT_SWIZZLE_R;
    case NVN_TEXTURE_SWIZZLE_G: return VK_COMPONENT_SWIZZLE_G;
    case NVN_TEXTURE_SWIZZLE_B: return VK_COMPONENT_SWIZZLE_B;
    case NVN_TEXTURE_SWIZZLE_A: return VK_COMPONENT_SWIZZLE_A;
    default: return VK_COMPONENT_SWIZZLE_IDENTITY;
    }
}

// ---- the cache ----
struct Key {
    uint64_t gpu;
    uint32_t target, width, height, depth, levels, samples, layout, cls;
    bool operator==(const Key& o) const {
        return gpu == o.gpu && target == o.target && width == o.width && height == o.height && depth == o.depth &&
               levels == o.levels && samples == o.samples && layout == o.layout && cls == o.cls;
    }
};
struct KeyHash {
    size_t operator()(const Key& k) const {
        uint64_t h = mix(k.gpu, k.target);
        h = mix(h, (uint64_t)k.width << 32 | k.height);
        h = mix(h, (uint64_t)k.depth << 32 | k.levels);
        h = mix(h, (uint64_t)k.samples << 40 | (uint64_t)k.layout << 20 | k.cls);
        return (size_t)h;
    }
};
std::unordered_map<Key, std::unique_ptr<Texture>, KeyHash> textures;
std::unordered_multimap<uint64_t, Texture*> by_gpu;
uint64_t frame_no = 1;
uint64_t total_bytes = 0;

// (RX_VK_LOG_REMADE=1) Textures evicted and made again within 600 frames, and those of them that were then sampled
// empty (storage the GPU rendered, not uploaded): what the eviction's minimum age below is measured by
struct Evicted {
    uint64_t frame;
    bool rendered;
};
std::mutex evicted_mu;
std::unordered_map<uint64_t, Evicted> evicted_at;   // (storage, size and format -> when it went)
std::unordered_map<const Texture*, uint64_t> remade;   // (made again: how many frames after it went)
uint64_t evicted_key(uint64_t gpu, uint32_t w, uint32_t h, uint32_t fmt) {
    return gpu ^ ((uint64_t)w << 48) ^ ((uint64_t)h << 32) ^ ((uint64_t)fmt << 20);
}
bool remade_log_on() {
    static const bool on = getenv("RX_VK_LOG_REMADE") && atoi(getenv("RX_VK_LOG_REMADE")) != 0;
    return on;
}
// (hookshot) Textures uploaded from the game's memory (never drawn by the GPU) that the budget evicted: storage, size and format.
// Made again, such a texture is uploaded from that memory whatever ranges render targets once took over it (upload's "storage
// the GPU rendered" skip below). Skipped, its new image was never filled: whatever the VRAM held before, random-colour blocks on
// characters, shop shelves, floors, which spread over play time on 4-8 GB cards (the ones that evict) and changed each time a
// menu was opened and closed (issue 993). RX_VK_REMADE_SKIP=1: as before
std::mutex from_memory_mu;
std::unordered_map<uint64_t, uint64_t> evicted_from_memory;   // (evicted_key -> guest size)
std::atomic<uint64_t> st_remade_uploaded{0};
bool remade_skip_old() {
    static const bool on = getenv("RX_VK_REMADE_SKIP") && atoi(getenv("RX_VK_REMADE_SKIP")) != 0;
    return on;
}
// (RX_VK_BLOCK_RECLAIM, block_reclaim below) the textures it evicted, by evicted_key, and when: one uploaded again later is counted,
// the cost of the blocks given back
std::mutex reclaimed_mu;
std::unordered_map<uint64_t, uint64_t> reclaimed_at;   // (evicted_key -> frame)
std::atomic<uint64_t> st_reclaim_remade{0}, st_reclaim_remade_soon{0};
void reclaim_note_upload(const Texture& tex) {   // (a texture's first upload)
    std::lock_guard lk(reclaimed_mu);
    if (reclaimed_at.empty()) return;
    const auto it = reclaimed_at.find(evicted_key(tex.gpu, tex.width, tex.height, tex.nvn_format));
    if (it == reclaimed_at.end()) return;
    st_reclaim_remade++;
    if (frame_no - it->second < 3600) st_reclaim_remade_soon++;
    reclaimed_at.erase(it);
}

// ---- (HeyListen, 2026-11-22) the Texture resolution option: Low leaves out the top level of large decoded ASTC textures ----
// A 4 GB card (an RX 580, issue 124) held 1.4-1.5 GB of decoded ASTC beside 650 MB of render targets and went over what the driver
// allows. Each top level left out is a quarter of the texture (tex_low.h). Applies from the start (a Graphics row that takes a
// restart; RX_VK_TEX_LOW=1 or 0 for one run), to the textures made after it; RX_VK_TEX_LOW_DIM=<texels> moves the size from which a
// texture is large (1024)
bool texture_low_on() {
    static const bool on = opts.tex_low != 0;
    return on;
}
uint32_t texture_low_min_dim() {
    static const uint32_t dim = [] {
        if (const char* e = getenv("RX_VK_TEX_LOW_DIM")) return (uint32_t)std::max(0, atoi(e));
        return tex_low::kDefaultMinDim;
    }();
    return dim;
}
std::atomic<uint64_t> st_low_textures{0}, st_low_saved{0};   // (textures that lost levels, the bytes their kept format would have taken)

struct Dead {
    uint64_t value;
    VkImage image;
    VmaAllocation allocation;
    std::vector<VkImageView> views;
    std::vector<VkDeviceMemory> memory;   // (a sparse image's)
    VkBuffer buffer = VK_NULL_HANDLE;     // (the BC3 scratch's output buffer: given back with its image)
    VmaAllocation buffer_alloc = nullptr;
    uint64_t ci_key = 0;                  // (TICK-031: its create info's, when it may be used again: a texture's image)
    uint64_t pool_key = 0;                // (a render target's image: to the pool below, with its views, not destroyed)
    std::unordered_map<uint64_t, VkImageView> view_map;
    uint64_t bytes = 0;
};
std::deque<Dead> dead;

// ---- (hookshot) Render target images, reused. OoT makes a frame's transient targets in a scratch heap whose offsets shift with
// what came before them in the frame (the dead targets, texture_frame): each shifted one was a texture of its own with a new image,
// and every 60 presents the sweep let go of the dead ones, 300-700 at once, destroyed in the next present: 20-50 ms on the thread
// replaying, once a second while the camera moves (RTX 5070, Kokiri Forest: 10,500 images made and destroyed in 4.5 minutes,
// 17 GB). Now a render target's image whose texture is gone waits in a pool by its create info, views and all, and a new texture
// of the same create info takes it; it is put into GENERAL from UNDEFINED and cleared as a new one is (create), so nothing it held
// shows. Only images made for a target (texture_get's !for_sampling) are pooled. The pool is bounded (RX_VK_TARGET_POOL_MB, by default a
// twelfth of what the driver allows, 256 to 768 MB (target_pool.h); 0: none, every image destroyed as before; and none while VRAM is near what the driver allows), and an image unused in it for
// 120 presents is destroyed, at most 16 a present ----
struct Pooled {
    VkImage image;
    VmaAllocation allocation;
    std::unordered_map<uint64_t, VkImageView> views;
    uint64_t bytes, since, key = 0;
};
std::mutex pool_mu;
std::unordered_map<uint64_t, std::vector<Pooled>> target_pool;   // by pool_key_of
uint64_t pool_bytes, pool_n, st_pool_reused, st_pool_made, st_pool_destroyed, pool_small_bytes;   // (pool_small_bytes: the images of target_pool::kSmallBytes and less held)
// (REFONTE, RX_VK_POOL_SHAPES=1, a diagnosis) the render target images made new, by shape: which shapes the pool does not hand back
struct PoolShape { uint32_t w, h, layers, format; uint64_t n; };
// (RX_VK_POOL_SHAPES=2) why a made-new target image missed the pool: per key, the images in the pool / dead and waiting for the GPU
struct PoolDiag { int64_t in_pool = 0, in_dead = 0; uint64_t last_destroy = 0, seen = 0; int last_reason = 0; };
std::unordered_map<uint64_t, PoolDiag> pool_diag;
uint64_t pd_miss_first, pd_miss_dead, pd_miss_destroyed[3], pd_miss_alive, pd_hist[3][7], pd_total_fixed;
bool pool_diag_on();
// (RX_VK_POOL_TRACE=<path>, a diagnosis) every need of a target image (N: taken from the pool or made new) and every release (R: into
// the pool, the GPU done) as "<letter> <present> <key> <bytes>", to simulate other pool bounds offline
std::mutex pool_trace_mu;
FILE* pool_trace_file() {
    static FILE* f = [] { const char* e = getenv("RX_VK_POOL_TRACE"); return e && *e ? fopen(e, "w") : nullptr; }();
    return f;
}
void pool_trace(char c, uint64_t key, uint64_t bytes, bool hit = false) {
    if (FILE* f = pool_trace_file()) {
        std::lock_guard lk(pool_trace_mu);
        fprintf(f, "%c%c %llu %llx %llu\n", c, hit ? 'h' : 'm', (unsigned long long)frame_no, (unsigned long long)key, (unsigned long long)bytes);
        if (frame_no % 200 == 0) fflush(f);
    }
}
std::mutex pool_shapes_mu;
std::unordered_map<uint64_t, PoolShape> pool_shapes;
bool pool_shapes_on() {
    static const bool v = getenv("RX_VK_POOL_SHAPES") && atoi(getenv("RX_VK_POOL_SHAPES")) != 0;
    return v;
}
bool pool_diag_on() {
    static const bool v = getenv("RX_VK_POOL_SHAPES") && atoi(getenv("RX_VK_POOL_SHAPES")) >= 2;
    return v;
}
void pool_made_note(uint64_t key, const Texture& x) {
    if (key) pool_trace('N', key, 0);
    if (!key || !pool_shapes_on()) return;
    std::lock_guard lk(pool_shapes_mu);
    PoolShape& p = pool_shapes[key];
    p.w = x.width, p.h = x.height, p.layers = x.layers, p.format = (uint32_t)x.format, p.n++;
    if (pool_diag_on()) {
        PoolDiag& d = pool_diag[key];
        if (!d.seen) pd_miss_first++;
        else if (d.in_dead > 0) pd_miss_dead++;
        else if (d.last_destroy) {
            pd_miss_destroyed[d.last_reason]++;
            const uint64_t dist = frame_no - d.last_destroy;
            pd_hist[d.last_reason][dist <= 8 ? 0 : dist <= 16 ? 1 : dist <= 32 ? 2 : dist <= 64 ? 3 : dist <= 128 ? 4 : dist <= 512 ? 5 : 6]++;
        } else pd_miss_alive++;
        d.seen++;
    }
}
void pool_diag_event(uint64_t key, int what, int reason = 0) {   // what: 0 dead (in flight), 1 put in pool, 2 taken, 3 destroyed from pool
    if (!key || !pool_diag_on()) return;
    std::lock_guard lk(pool_shapes_mu);
    PoolDiag& d = pool_diag[key];
    if (what == 0) d.in_dead++;
    else if (what == 1) d.in_dead--, d.in_pool++;
    else if (what == 2) d.in_pool--;
    else d.in_pool--, d.last_destroy = frame_no, d.last_reason = reason;
}
std::string pool_shapes_report() {
    std::lock_guard lk(pool_shapes_mu);
    std::vector<PoolShape> v;
    for (const auto& kv : pool_shapes) v.push_back(kv.second);
    std::sort(v.begin(), v.end(), [](const PoolShape& a, const PoolShape& b) { return a.n > b.n; });
    std::string s;
    char b[96];
    snprintf(b, sizeof b, "%zu shapes;", v.size());
    s += b;
    if (pool_diag_on()) {
        char d[600];
        snprintf(d, sizeof d, " MISS WHY: first-of-key %llu, key had dead in flight %llu, all alive %llu, destroyed idle %llu (dist<=8 %llu <=16 %llu <=32 %llu <=64 %llu <=128 %llu <=512 %llu more %llu), "
                 "destroyed cap %llu (<=8 %llu <=16 %llu <=32 %llu <=64 %llu <=128 %llu <=512 %llu more %llu);",
                 (unsigned long long)pd_miss_first, (unsigned long long)pd_miss_dead, (unsigned long long)pd_miss_alive,
                 (unsigned long long)pd_miss_destroyed[1], (unsigned long long)pd_hist[1][0], (unsigned long long)pd_hist[1][1], (unsigned long long)pd_hist[1][2],
                 (unsigned long long)pd_hist[1][3], (unsigned long long)pd_hist[1][4], (unsigned long long)pd_hist[1][5], (unsigned long long)pd_hist[1][6],
                 (unsigned long long)pd_miss_destroyed[2], (unsigned long long)pd_hist[2][0], (unsigned long long)pd_hist[2][1], (unsigned long long)pd_hist[2][2],
                 (unsigned long long)pd_hist[2][3], (unsigned long long)pd_hist[2][4], (unsigned long long)pd_hist[2][5], (unsigned long long)pd_hist[2][6]);
        s += d;
    }
    for (size_t i = 0; i < v.size() && i < 14; i++) {
        snprintf(b, sizeof b, " %ux%ux%u vk %u: %llu;", v[i].w, v[i].h, v[i].layers, v[i].format, (unsigned long long)v[i].n);
        s += b;
    }
    return s;
}
uint8_t pool_pressure = 0;   // (VRAM near what the driver allows: texture_frame's budget) 0 normal, 1 short (>90%: half the pool), 2 critical (>97%: all given back)
// (Hookshot 2972 by NotRexed, Longshot 91a1ae8b; issue 55 and 62) the commit the textures leave free for the rest of the system:
// texture_frame's commit rule. RX_VK_COMMIT_RESERVE_MB (default 2560, 0: off). Windows: RAM plus the page file. Linux
// (Longshot f1b17d59): MemAvailable plus SwapFree, the same value in the same field (host/posix/win32_posix.c
// GlobalMemoryStatusEx), because a Linux PC that runs out of RAM and swap is killed the same way its commit limit refuses an
// allocation, and issue 88's Arc run was killed with 31 GB. The physical reserve beside it (RX_VK_AVAIL_RESERVE_MB) is
// linux_pressure.h's.
static uint64_t commit_reserve() {
    static const uint64_t v = getenv("RX_VK_COMMIT_RESERVE_MB") ? (uint64_t)std::max(0, atoi(getenv("RX_VK_COMMIT_RESERVE_MB"))) << 20
                                                                : 2560ull << 20;
    return v;
}
// (what the process may still commit before the system's limit: Windows' RAM plus the page file in ullAvailPageFile; Linux'
// MemAvailable plus SwapFree in the same field. false where it cannot be read)
static bool commit_headroom(uint64_t* free_bytes) {
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    if (!GlobalMemoryStatusEx(&m)) return false;
    *free_bytes = m.ullAvailPageFile;
    return true;
}
// (COMMIT1, RX_VK_COMMIT_GROW, 0: off) Windows only. A system-managed page file grows when a commit request does not fit, but the
// reserve above keeps the charge under the limit, so none ever fails and the textures are cut for the whole session. Near the limit
// a detached helper thread (never the render thread: the commit may wait while Windows extends the file) commits a block, gives it
// back at once, and reads the limit again (commit_grow_rule.h: the size, one try every 10 s, none after 6 in a row that did not raise
// the limit). The textures' cut stays as it is: with more commit left it stops by itself.
#ifdef _WIN32
static std::atomic<bool> commit_grow_busy{false};
static commit_grow_rule::State commit_grow_state;
static bool commit_grow_on() {
    static const bool v = !getenv("RX_VK_COMMIT_GROW") || atoi(getenv("RX_VK_COMMIT_GROW")) != 0;
    return v;
}
static uint64_t commit_limit_now() {
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? (uint64_t)m.ullTotalPageFile : 0;
}
static void commit_grow_try(uint64_t size) {
    const uint64_t before = commit_limit_now();
    if (void* p = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS)) VirtualFree(p, 0, MEM_RELEASE);
    const uint64_t after = commit_limit_now();
    const int k = commit_grow_rule::finished(commit_grow_state, before, after);
    if (!k)
        logf("vk: commit limit near: asked Windows for %llu MB more commit: the limit went from %llu to %llu MB (the page file grew)",
             (unsigned long long)(size >> 20), (unsigned long long)(before >> 20), (unsigned long long)(after >> 20));
    else
        logf("vk: commit limit near: Windows gave no more commit (the limit stays %llu MB; try %d of %d)",
             (unsigned long long)(after >> 20), k, commit_grow_rule::kMaxFailed);
    commit_grow_busy.store(false);
}
#endif
// (Longshot f1b17d59) Linux's physical reserve (RX_VK_AVAIL_RESERVE_MB, 1536 MB by default, 0: off) and the sample that
// texture_frame takes of /proc/meminfo. The latest shortfall (bytes) and its sample number are published here for
// vk_memory.cpp's imports_give_back, which must not read a file under pools_mu: linux_pressure_shortfall below. Nothing off
// Linux: the reserve is 0 there, so none of it runs (and a Windows run behaves exactly as it did)
static uint64_t linux_avail_reserve() {
#if defined(__linux__)
    static const uint64_t v = linux_pressure::avail_reserve(getenv("RX_VK_AVAIL_RESERVE_MB"));
    return v;
#else
    return 0;
#endif
}
std::atomic<uint64_t> linux_shortfall_bytes{0};
std::atomic<uint64_t> linux_shortfall_seq{0};
uint64_t pool_cap() {
    // (Longshot 1db4c290, #994) RX_VK_TARGET_POOL_MB=<MB>, else a twelfth of what the driver allows, 256 to 768 MB (target_pool.h)
    static const uint64_t mb = [] {
        if (const char* e = getenv("RX_VK_TARGET_POOL_MB")) return (uint64_t)std::max(0, atoi(e));
        uint64_t used = 0, allowed = 0;
        const uint64_t v = target_pool::default_mb(vram_usage(&used, &allowed) ? allowed : 0);
        logf("vk: render target pool: up to %llu MB (RX_VK_TARGET_POOL_MB)", (unsigned long long)v);
        return v;
    }();
    return mb << 20;
}
// (RX_VK_POOL_SHAPES=2) what destroying a pooled target image costs the thread that does it, ns, by size class (MB: <=1 <=4 <=16 more)
std::atomic<uint64_t> pt_destroy_ns[4], pt_destroy_n[4];
int pt_class(uint64_t bytes) { return bytes <= (1u << 20) ? 0 : bytes <= (4u << 20) ? 1 : bytes <= (16u << 20) ? 2 : 3; }
std::string pool_time_report() {
    char b[300];
    snprintf(b, sizeof b, " DESTROY us per image (n): <=1MB %.0f (%llu) <=4MB %.0f (%llu) <=16MB %.0f (%llu) more %.0f (%llu);",
             pt_destroy_ns[0] / 1e3 / std::max<uint64_t>(pt_destroy_n[0], 1), (unsigned long long)pt_destroy_n[0], pt_destroy_ns[1] / 1e3 / std::max<uint64_t>(pt_destroy_n[1], 1), (unsigned long long)pt_destroy_n[1],
             pt_destroy_ns[2] / 1e3 / std::max<uint64_t>(pt_destroy_n[2], 1), (unsigned long long)pt_destroy_n[2], pt_destroy_ns[3] / 1e3 / std::max<uint64_t>(pt_destroy_n[3], 1), (unsigned long long)pt_destroy_n[3]);
    return b;
}
uint64_t pool_key_of(const VkImageCreateInfo& ci) {
    uint64_t k = mix((uint64_t)ci.flags, (uint64_t)ci.imageType << 32 | (uint64_t)ci.format);
    k = mix(k, (uint64_t)ci.extent.width << 32 | ci.extent.height);
    k = mix(k, (uint64_t)ci.extent.depth << 32 | ci.mipLevels);
    k = mix(k, (uint64_t)ci.arrayLayers << 32 | (uint64_t)ci.samples);
    k = mix(k, (uint64_t)ci.usage << 8 | (uint64_t)ci.tiling);
    return k | 1;   // (0: not pooled)
}
bool pool_take(uint64_t key, VkImage& image, VmaAllocation& allocation, std::unordered_map<uint64_t, VkImageView>& views) {
    std::lock_guard lk(pool_mu);
    auto it = target_pool.find(key);
    if (it == target_pool.end() || it->second.empty()) return false;
    Pooled& p = it->second.back();
    image = p.image, allocation = p.allocation, views = std::move(p.views);
    pool_bytes -= std::min(pool_bytes, p.bytes), pool_n--;
    if (p.bytes <= target_pool::kSmallBytes) pool_small_bytes -= std::min(pool_small_bytes, p.bytes);
    it->second.pop_back();
    if (it->second.empty()) target_pool.erase(it);
    st_pool_reused++;
    pool_diag_event(key, 2);
    pool_trace('N', key, 0, true);
    return true;
}
void pool_destroy(Pooled& p, int reason = 1) {
    pool_diag_event(p.key, 3, reason);
    if (!p.views.empty())   // (RX_VK_REAP: before the image on the reaper's thread, as here)
        reap([views = std::move(p.views)] { for (auto& kv : views) if (kv.second) vkDestroyImageView(dev.device, kv.second, nullptr); });
    const auto t0 = pool_diag_on() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    destroy_image(p.image, p.allocation);
    if (pool_diag_on()) { const int c = pt_class(p.bytes); pt_destroy_ns[c] += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(); pt_destroy_n[c]++; }
    st_pool_destroyed++;
}
/// (texture_frame) a dead render target's image the GPU is done with, into the pool
void pool_put(Dead& d) {
    std::lock_guard lk(pool_mu);
    target_pool[d.pool_key].push_back(Pooled{d.image, d.allocation, std::move(d.view_map), d.bytes, frame_no, d.pool_key});
    pool_bytes += d.bytes, pool_n++;
    if (d.bytes <= target_pool::kSmallBytes) pool_small_bytes += d.bytes;
    pool_diag_event(d.pool_key, 1);
    pool_trace('R', d.pool_key, d.bytes);
}
/// (texture_frame, each present) the pool over its bound, or half of it while VRAM is short and all of it while critical, and what waits in it unused for 120
/// presents: destroyed, at most 16 a present (64 while VRAM is short). Returns how many
size_t pool_trim() {
    // (longshot #1255) RX_VK_POOL_IDLE=<presents>, 8 (120 before): target_pool.h
    static const uint64_t idle =
        getenv("RX_VK_POOL_IDLE") ? (uint64_t)std::max(1, atoi(getenv("RX_VK_POOL_IDLE"))) : target_pool::kIdlePresents;
    // (REFONTE, RECRUN4) the small images' longer wait and its bound, target_pool.h (RX_VK_POOL_SMALL_MB=0: as before)
    static const uint64_t small_cap = (getenv("RX_VK_POOL_SMALL_MB") ? (uint64_t)std::max(0, atoi(getenv("RX_VK_POOL_SMALL_MB"))) : target_pool::kSmallMB) << 20;
    static const uint64_t small_idle =
        getenv("RX_VK_POOL_SMALL_IDLE") ? (uint64_t)std::max(1, atoi(getenv("RX_VK_POOL_SMALL_IDLE"))) : target_pool::kSmallIdlePresents;
    std::lock_guard lk(pool_mu);
    const uint64_t full_cap = pool_cap();
    const uint64_t cap = pool_pressure >= 2 ? 0 : pool_pressure == 1 ? std::max<uint64_t>(full_cap / 2, 96ull << 20) : full_cap;
    const size_t most = pool_pressure ? 64 : 16;
    size_t n = 0;
    for (; small_cap && pool_small_bytes > small_cap && n < most; n++) {   // (over the small images' bound: the oldest of those past the usual wait first)
        std::vector<Pooled>* from = nullptr;
        size_t at = 0;
        for (auto& kv : target_pool)
            for (size_t i = 0; i < kv.second.size(); i++) {
                const Pooled& q = kv.second[i];
                if (q.bytes <= target_pool::kSmallBytes && target_pool::idle_out(frame_no, q.since, idle) && (!from || q.since < (*from)[at].since))
                    from = &kv.second, at = i;
            }
        if (!from) break;
        pool_destroy((*from)[at], 1);
        pool_bytes -= std::min(pool_bytes, (*from)[at].bytes), pool_n--;
        pool_small_bytes -= std::min(pool_small_bytes, (*from)[at].bytes);
        from->erase(from->begin() + (ptrdiff_t)at);
    }
    for (auto it = target_pool.begin(); it != target_pool.end() && n < most;) {
        auto& v = it->second;
        for (size_t i = 0; i < v.size() && n < most;) {   // (the oldest of a shape first: the front)
            if (pool_bytes <= cap &&
                !target_pool::idle_out(frame_no, v[i].since,
                                       target_pool::idle_for(v[i].bytes, idle, small_idle, small_cap && pool_small_bytes <= small_cap))) {
                ++i;
                continue;
            }
            pool_destroy(v[i], pool_bytes > cap ? 2 : 1);
            pool_bytes -= std::min(pool_bytes, v[i].bytes), pool_n--, n++;
            if (v[i].bytes <= target_pool::kSmallBytes) pool_small_bytes -= std::min(pool_small_bytes, v[i].bytes);
            v.erase(v.begin() + (ptrdiff_t)i);
        }
        it = v.empty() ? target_pool.erase(it) : std::next(it);
    }
    return n;
}

// ---- (TICK-031) images let go, kept a few presents for a new texture of the same create info ----
// (Sync 11: a render target's image goes to upstream's target pool above; the others, compressed ones and those not made
// for a target, still wait here)
// OoT's transient render targets move through a pool: each frame ~12-25 new full-screen targets at new addresses
// (TICK-027), each one a vkCreateImage + bind, while targets of the same parameters were let go a few frames before.
// Images the GPU is done with wait here up to RX_VK_SPARE_FRAMES presents (6; 0: none kept) and RX_VK_SPARE_MB (256)
// in all; a new texture whose create info matches takes one (contents undefined: made the same way as a new image,
// layout and clear included). All are freed when the VRAM is past 85% of what the driver allows.
struct Spare {
    uint64_t key, frame, bytes;
    VkImage image;
    VmaAllocation allocation;
};
std::deque<Spare> spares;
uint64_t spare_bytes = 0;
struct SpareStats { uint64_t kept = 0, taken = 0, freed = 0; } spare_st;
uint32_t spare_frames() {
    static const uint32_t v = getenv("RX_VK_SPARE_FRAMES") ? (uint32_t)atoi(getenv("RX_VK_SPARE_FRAMES")) : 6;
    return v;
}
uint64_t image_key(const VkImageCreateInfo& ci) {
    uint64_t h = 0x5BA7E;
    for (const uint64_t v : {(uint64_t)ci.flags, (uint64_t)ci.imageType, (uint64_t)ci.format, (uint64_t)ci.extent.width,
                             (uint64_t)ci.extent.height, (uint64_t)ci.extent.depth, (uint64_t)ci.mipLevels,
                             (uint64_t)ci.arrayLayers, (uint64_t)ci.samples, (uint64_t)ci.tiling, (uint64_t)ci.usage})
        h = (h ^ v) * 0x100000001B3ull + (h >> 29);
    return h | 1;   // (0: not kept)
}
bool take_spare(const VkImageCreateInfo& ci, VkImage& image, VmaAllocation& allocation) {
    if (spares.empty() || (ci.flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT)) return false;
    const uint64_t key = image_key(ci);
    for (auto it = spares.rbegin(); it != spares.rend(); ++it)
        if (it->key == key) {
            image = it->image, allocation = it->allocation;
            spare_bytes -= std::min(spare_bytes, it->bytes);
            spares.erase(std::next(it).base());
            spare_st.taken++;
            return true;
        }
    return false;
}
void spares_free(uint64_t older_than_frame) {   // (the ones let go before that present; ~0: all)
    while (!spares.empty() && (older_than_frame == ~0ull || spares.front().frame < older_than_frame)) {
        destroy_image(spares.front().image, spares.front().allocation);
        spare_bytes -= std::min(spare_bytes, spares.front().bytes);
        spares.pop_front();
        spare_st.freed++;
    }
}

// ---- the recording's upload command buffer ----
thread_local VkCommandBuffer up_cmd = VK_NULL_HANDLE;   // (each recording thread's: a parallel replay's segments
uint64_t rec_value = 0;                                   // record their own uploads)
thread_local bool up_used = false;
thread_local uint64_t up_astc_texels = 0;   // (longshot d12ddf69b: the texels decoded into the upload command buffer since its last flush)
thread_local uint64_t tl_seg = 0;
uint32_t epoch = 0;
int64_t st_uploads, st_astc, st_bytes;
// (TICK-051, RX_VK_FRAME_TRACE=1) the ASTC transcodes of storage transcoded before (the same address, size, layers and
// format: a texture the game made again), and the texels transcoded, for the frame trace
std::atomic<int64_t> st_astc_again{0}, st_astc_texels{0};
void astc_trace_note(const Texture& tex) {
    static const bool on = getenv("RX_VK_FRAME_TRACE") && atoi(getenv("RX_VK_FRAME_TRACE")) != 0;
    if (!on) return;
    uint64_t texels = 0;
    for (uint32_t l = 0; l < tex.levels; l++)
        texels += (uint64_t)std::max(1u, tex.width >> l) * std::max(1u, tex.height >> l);
    st_astc_texels.fetch_add((int64_t)(texels * tex.layers), std::memory_order_relaxed);
    static std::mutex mu;
    static std::unordered_set<uint64_t> seen;
    const uint64_t key = tex.gpu * 0x9E3779B97F4A7C15ull ^ ((uint64_t)tex.width << 40 | (uint64_t)tex.height << 20 | tex.layers) * 0xBF58476D1CE4E5B9ull ^ tex.nvn_format;
    std::lock_guard lk(mu);
    if (!seen.insert(key).second) st_astc_again.fetch_add(1, std::memory_order_relaxed);
}

thread_local std::atomic<bool>* up_watch = nullptr;   // (stream C1, RX_VK_EARLY_GPU: texture_upload_watch)
VkCommandBuffer upload_cmd() {
    if (!up_used) {
        if (up_watch) up_watch->store(true, std::memory_order_release);
        up_used = true;
        full_barrier(up_cmd);   // (after the work submitted before: it may still read what is replaced)
    }
    return up_cmd;
}

// ---- (parallel replay) a new image's first layout change, in queue order ----
// The segments' workers record at once, and the one that makes an image first need not be the first in the queue to use
// it: a later segment's worker made it (its UNDEFINED -> GENERAL change in its own uploads, submitted after the earlier
// segment), the earlier one used it (a copy into it again, the BC3 encoder's dispatch: its uploads, at the start of its
// command buffers), and the queue reached that use with the image UNDEFINED (VUID-vkCmdDraw-None-09600, RX_VK_PARALLEL
// only). The change goes to the init command buffer of the earliest segment still being recorded instead: those before
// it were done before the image was made, so never used it, and each segment's init is submitted before its uploads.
}  // namespace
struct SegInit {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    bool used = false, open = false;
};
/// One big command buffer's segments' init command buffers (stream REC1). Made by texture_segments_begin for each group of segments and
/// held by the group (the jobs and the join) and by each worker while it records one of them: a later group's table is another object,
/// so a recording that begins while workers still record the last one does not replace what they index
struct SegTable {
    std::mutex mu;
    std::vector<SegInit> inits;   // (the group's segments, in queue order; mu)
};
namespace {
thread_local SegTable* tl_seg_table = nullptr;   // (the table of the group this thread records a segment of)
thread_local int tl_seg_index = -1;   // (the segment this thread records; -1: none)
/// While it lives, upload_cmd() is the earliest open segment's init command buffer (a segment's worker only)
struct InitRedirect {
    std::unique_lock<std::mutex> lk;
    SegInit* to = nullptr;
    VkCommandBuffer saved_cmd = VK_NULL_HANDLE;
    bool saved_used = false;
    explicit InitRedirect(bool want = true) {
        if (!want || tl_seg_index < 0 || !tl_seg_table) return;
        lk = std::unique_lock<std::mutex>(tl_seg_table->mu);
        const std::vector<SegInit>& inits = tl_seg_table->inits;
        for (int i = 0; i <= tl_seg_index && i < (int)inits.size(); i++)
            if (inits[i].open) { to = &tl_seg_table->inits[i]; break; }
        if (!to) { lk.unlock(); return; }   // (none open: its own is, while it records)
        saved_cmd = up_cmd, saved_used = up_used;
        up_cmd = to->cmd, up_used = to->used;
    }
    void done() {
        if (to) {
            to->used = up_used;
            up_cmd = saved_cmd, up_used = saved_used;
            to = nullptr;
        }
        if (lk.owns_lock()) lk.unlock();
    }
    ~InitRedirect() { done(); }
    InitRedirect(const InitRedirect&) = delete;
    InitRedirect& operator=(const InitRedirect&) = delete;
};
}  // namespace
// (Longshot f1b17d59) the latest Linux memory-pressure shortfall and its sample's number (vk_memory.cpp: the idle imports are
// given back under it). 0: none, or not Linux
uint64_t linux_pressure_shortfall(uint64_t* seq) {
    if (seq) *seq = linux_shortfall_seq.load(std::memory_order_acquire);
    return linux_shortfall_bytes.load(std::memory_order_relaxed);
}
// (RX_VK_POOL_MIRROR, vk_memory.cpp) a never-imported pool's mirror made by a segment's worker goes the same way
void* upload_to_earliest_begin() { return new InitRedirect(true); }
void upload_to_earliest_end(void* h) { delete static_cast<InitRedirect*>(h); }
namespace {

// ---- staging: host-visible arenas, reused once the submission that filled them completed ----
struct Arena {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    uint8_t* mapped = nullptr;
    uint64_t size = 0, used = 0, value = 0;   // value: the last submission that reads it
    std::chrono::steady_clock::time_point used_at;   // (when it last staged something)
    bool in_bar = false;   // (RX_VK_STAGING_HOST budget-aware: placed in the small device-local host-visible heap)
};
std::vector<Arena> arenas;
uint64_t staging_arena_bytes() {
    static const uint64_t sz = (device_vram_bytes() && device_vram_bytes() <= (4ull << 30) + (768ull << 20)) ? (32ull << 20) : (64ull << 20);
    return sz;
}
// (every arena staging() made, and the time making them took: the memory line's "made so far")
std::atomic<uint64_t> st_arena_makes{0};
std::atomic<int64_t> st_arena_make_ns{0};

struct Staging {
    VkBuffer buffer = VK_NULL_HANDLE;
    uint64_t offset = 0;
    uint8_t* data = nullptr;
    VmaAllocation allocation = nullptr;
};
uint64_t completed_value = 0;
// (GPU writes into guest memory by buffers: GPU address -> (end, the submission that wrote it last))
std::map<uint64_t, std::pair<uint64_t, uint64_t>> gpu_wrote;
// (longshot 7daafa7a, #1553, 4ef972c6 and its review fdee2857) RX_VK_WRITE_HISTORY=0: the map above, as before (it drops its
// lowest-addressed range past 65,536 of them, losing a write a texture should have been uploaded again for, and a texture the
// GPU drew counts any later write into its storage, wherever it lies in the submission, as one that replaces its pixels). By
// default the writes are kept in gpu_write_history.h: pending ones by their submission, published as completed ranges when the
// GPU is done (texture_complete_writes), at most 65,536 exact ranges of each, with a conservative floor beyond; and the images
// the GPU draws are watched, so that only a write ordered after the draw, to the bytes of the image, replaces its pixels, and an
// upload acknowledges the write only once it has succeeded (texture_touch)
GpuWriteHistory gpu_hist;
std::atomic<uint64_t> gpu_hist_records{0};   // (every record(): note_drawn_storage skips a draw already noted with none since)
std::mutex gpu_wrote_mu;
bool write_history_on() {
    static const bool v = !getenv("RX_VK_WRITE_HISTORY") || atoi(getenv("RX_VK_WRITE_HISTORY")) != 0;
    return v;
}
}  // namespace
uint64_t gpu_wrote_into(Texture& tex);
namespace {
Staging staging(uint64_t n, uint64_t align = 256) {
    // Separate slices may already be read by submitted parallel segments. A flush must not share their cache atom.
    align = std::max<uint64_t>(align, dev.props.limits.nonCoherentAtomSize);
    for (Arena& a : arenas) {   // the current one first, then any whose readers completed
        if (a.value == rec_value) {
            const uint64_t at = (a.used + align - 1) & ~(align - 1);
            if (at + n <= a.size) {
                a.used = at + n;
                a.used_at = std::chrono::steady_clock::now();
                return {a.buffer, at, a.mapped + at, a.allocation};
            }
        }
    }
    for (Arena& a : arenas) {
        if (a.value != rec_value && a.value <= completed_value && a.size >= n) {
            a.value = rec_value, a.used = n;
            a.used_at = std::chrono::steady_clock::now();
            return {a.buffer, 0, a.mapped, a.allocation};
        }
    }
    Arena a;
    a.size = std::max(staging_arena_bytes(), uint64_t((n + 0xFFFFF) & ~0xFFFFFull));
    void* m = nullptr;
    MemKindScope mem_kind_(MemKind::Staging);   // (TICK-038: RX_VK_RES_LOG)
    const auto t_make = std::chrono::steady_clock::now();
    // (RX_VK_STAGING_HOST) without resizable BAR the DEVICE_LOCAL | HOST_VISIBLE heap is 256 MB (RX 9070 XT, BAR0 256 MB), and two
    // 64 MB arenas kept through the Market took it to 347 of 256 MB with the recording streams and the page table: the GPU took
    // 9.1 ms a frame there, 8.1 once they were freed. When that heap is 512 MB or less, an arena goes there only while it fits
    // under the driver's budget with 32 MB to spare, else in system memory. Every arena in system memory cost Kokiri Forest
    // 3.6 fps (suite cl36), so it is only the fallback. RX_VK_STAGING_HOST=0 / 1: always as before / always in system memory
    static const int staging_mode = [] {   // (0 as before, 1 always system memory, 2 budget-aware)
        const char* e = getenv("RX_VK_STAGING_HOST");
        const uint64_t bar = bar_heap_size();
        const bool small_bar = bar && bar <= (512ull << 20);
        // (without VK_EXT_memory_budget the driver cannot say when that heap is full: the arenas stay there, as before, rather
        // than all going to system memory, the slower place in Kokiri Forest)
        const int m = e ? (atoi(e) != 0 ? 1 : 0) : (small_bar && bar_heap_budgeted() ? 2 : 0);
        if (!e && small_bar && !m)
            logf("vk: staging arenas: in the device-local host-visible heap, as before (it is %llu MB, but the driver has no "
                 "VK_EXT_memory_budget to say when it is full)", (unsigned long long)(bar >> 20));
        if (m) logf("vk: staging arenas: %s (RX_VK_STAGING_HOST; the device-local host-visible heap is %llu MB)",
                    m == 1 ? "in system memory" : "in system memory when the device-local host-visible heap has no room", (unsigned long long)(bar >> 20));
        return m;
    }();
    uint64_t v_used = 0, v_allowed = 0;
    const bool vram_tight = vram_usage(&v_used, &v_allowed) && v_allowed && v_allowed <= (4ull << 30) + (512ull << 20) &&
                            v_used + a.size > v_allowed / 10 * 9;
    const bool staging_host = staging_mode == 1 || (staging_mode == 2 && !bar_heap_fits(a.size)) || vram_tight;
    if (staging_mode == 2) {
        static std::atomic<int> placed_logged{0};
        if (placed_logged.fetch_add(1, std::memory_order_relaxed) < 16)
            logf("vk: staging arena of %llu MB placed in %s", (unsigned long long)(a.size >> 20), staging_host ? "system memory (no room)" : "the device-local host-visible heap");
    }
    const VkBufferUsageFlags su = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (!(staging_host ? create_buffer_host(a.size, su, a.buffer, a.allocation, &m) : create_buffer(a.size, su, true, a.buffer, a.allocation, &m)) || !m)
        return {};
    {   // (hookshot: what making a staging arena costs the replay thread: on a card with resizable BAR it is VRAM the driver hands
        // out, and a scene change made several right after the idle ones were freed)
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_make).count();
        st_arena_makes.fetch_add(1, std::memory_order_relaxed);
        st_arena_make_ns.fetch_add((int64_t)(ms * 1e6), std::memory_order_relaxed);
        static int slow_logged;
        if (ms > 5 && slow_logged++ < 24) logf("vk: a staging arena of %llu MB took %.1f ms to make", (unsigned long long)(a.size >> 20), ms);
    }
    a.mapped = (uint8_t*)m;
    a.in_bar = staging_mode == 2 && !staging_host;
    a.value = rec_value, a.used = n;
    a.used_at = std::chrono::steady_clock::now();
    arenas.push_back(a);
    static int logged;
    if (logged++ < 4 || arenas.size() % 16 == 0)
        logf("vk: staging arenas: %zu (%llu MB in this one)", arenas.size(), (unsigned long long)(a.size >> 20));
    return {a.buffer, 0, a.mapped, a.allocation};
}

// ---- the GPU ASTC decoder (Eden's) ----
struct AstcPush {
    uint32_t block_dims[2], layer_stride, block_size, x_shift, block_height, block_height_mask, native_tiling;
    uint32_t blocks_x, blocks_y;   // (the mip's size in blocks: the decoder's threads past it return)
};
/// (longshot 7daafa7a, #1553) The decoder's dispatch is rounded up to its 8x8 groups, and the shared BC scratch it writes (bc_scratch_view)
/// is much larger than the mip: a thread past the mip's blocks read ASTC bytes past the mip's own, or past the buffer's end (a read the
/// driver may fault on), and wrote a texel of the scratch outside the mip. The shader (host_shaders/astc_decoder.comp, headers regenerated
/// with glslang from the Longshot source) returns for a thread past blocks_x x blocks_y, and reads zero past the buffer's end.
/// RX_VK_ASTC_BLOCKS=0: the limit is everything, so no thread returns early, as before (the read past the buffer's end stays clamped)
uint32_t astc_blocks_limit(uint32_t blocks) {
    static const bool on = !getenv("RX_VK_ASTC_BLOCKS") || atoi(getenv("RX_VK_ASTC_BLOCKS")) != 0;
    return on ? blocks : UINT32_MAX;
}
VkDescriptorSetLayout astc_set = VK_NULL_HANDLE;
VkPipelineLayout astc_layout = VK_NULL_HANDLE;
VkPipeline astc_pipe = VK_NULL_HANDLE;
/// ASTC decoded on the CPU, not by the GPU decoder: RX_VK_ASTC_CPU=1 (or any value but 0, false, off, no, empty: 0 opts out);
/// unset, on Windows with AMD's integrated graphics (vendor 0x1002, device type INTEGRATED_GPU: the Ryzen desktop CPUs' 2-CU RDNA 2
/// part, PCI 0x164E and 0x13C0, and the APUs' larger iGPUs, 680M, 780M, 890M; astc_cpu_policy.h). Longshot's report (a Ryzen 9 7900X,
/// driver 26.10.1, the screen on another card): the device lost within seconds of Kokiri Forest loading in 7 runs of 8, the
/// terrain's two 1365 x 1365 x 90 ASTC arrays decoded and re-encoded as BC3 in one upload submission (some 2000 dispatches)
/// holding the GPU 4-6 s before Windows reset it. Decoded on the CPU, about 6 s an array on the replay thread (a pause as the
/// area loads), it loaded 4 times of 4. The textures are then RGBA8 (no BC3), in the system memory an integrated GPU draws from
/// anyway. Issue 127, an Xbox Ally X (Radeon 890M, driver 26.10.1): the driver reset the GPU while a save loaded, in a burst of
/// GPU ASTC decodes (491 ms of uploads in one frame); RX_VK_ASTC_CPU=1 fixed it, so the rule now covers every AMD integrated GPU.
/// But not the Vega-generation APUs (Ryzen 2000 to 5000 U/H/G; astc_cpu_policy::vega_apu): a Ryzen 7 5700U never reset on the GPU
/// decode and ran 1.3 fps with the CPU one while the camera turned, 14.2 with the GPU one.
/// (Ported from Longshot a4ead95c, #489)
/// (HeyListen: Longshot d12ddf69b (#1833) took this rule away once GPU ASTC uploads went in bounded submissions of
/// RX_VK_ASTC_CHUNK_MPX, upload_astc_gpu. Here they cannot while a parallel replay records the segments (upload_chunk_flush: an
/// image's first layout change is in a later segment's init command buffer, so a chunk submitted early would copy into an image
/// still UNDEFINED), and that is on by default from 8 threads: Ryzen 7000 and 9000 have 12 and more. So the rule stays until the
/// chunks are tried on that graphics)
bool astc_cpu_wanted(const char* e, uint32_t vendor_id, uint32_t device_id, bool integrated) {
#ifdef _WIN32
    const bool windows = true;
#else
    const bool windows = false;
#endif
    bool v = astc_cpu_policy::by_default(windows, vendor_id, device_id, integrated);
    if (e) v = !(!*e || !strcmp(e, "0") || !strcmp(e, "false") || !strcmp(e, "off") || !strcmp(e, "no"));
    return v;
}
bool astc_on_cpu() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_ASTC_CPU");
        const bool v = astc_cpu_wanted(e, dev.props.vendorID, dev.props.deviceID,
                                       dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
        if (v) logf("vk: ASTC decoded on the CPU (RX_VK_ASTC_CPU=0: by the GPU; on by default for AMD's integrated GPUs on Windows, "
                  "but the Vega-generation APUs)");
        return v;
    }();
    return on;
}
bool astc_ready() {
    static int state = 0;   // 0 untried, 1 ready, -1 unavailable
    if (state) return state > 0;
    state = -1;
    if (!dev.push_descriptor || !vkCmdPushDescriptorSetKHR || astc_on_cpu()) return false;
    const VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    li.bindingCount = 2;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev.device, &li, nullptr, &astc_set) != VK_SUCCESS) return false;
    const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(AstcPush)};
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &astc_set;
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(dev.device, &pi, nullptr, &astc_layout) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof ASTC_DECODER_COMP_SPV;
    mi.pCode = ASTC_DECODER_COMP_SPV;
    VkShaderModule m = VK_NULL_HANDLE;
    IntelDriverGate gate;
    if (extern_guarded_shader_module(&mi, &m) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.layout = astc_layout;
    const VkResult r = extern_guarded_compute(VK_NULL_HANDLE, &ci, &astc_pipe);
    vkDestroyShaderModule(dev.device, m, nullptr);
    if (r != VK_SUCCESS) return false;
    state = 1;
    logf("vk: ASTC is decoded on the GPU (Eden's decoder, Switch 2 tiling)");
    return true;
}

VkImageView make_view(Texture* tex, VkImageViewType type, VkFormat f, VkImageAspectFlags aspect, uint32_t level0,
                      uint32_t nlevels, uint32_t layer0, uint32_t nlayers, const VkComponentMapping& cm,
                      VkImageUsageFlags usage) {
    if (!usage || (usage & tex->usage) != usage) return VK_NULL_HANDLE;
    // (block-texel views of a compressed image: one level; several layers where the driver takes them)
    const bool block_view = is_bc(tex->format) && !is_bc(f);
    if (block_view && nlevels != 1) return VK_NULL_HANDLE;
    VkImageViewUsageCreateInfo uci{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    uci.usage = usage & tex->usage;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.pNext = &uci;
    vi.image = tex->image;
    vi.viewType = type;
    vi.format = f;
    vi.components = cm;
    vi.subresourceRange = {aspect, level0, nlevels, layer0, nlayers};
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(dev.device, &vi, nullptr, &v) == VK_SUCCESS) return v;
    if (!block_view || nlayers == 1) return VK_NULL_HANDLE;
    // (Vulkan 1.1 says a block-texel view is of a single layer; some drivers hold to it)
    vi.subresourceRange.layerCount = 1;
    if (vi.viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY) vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    if (vkCreateImageView(dev.device, &vi, nullptr, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    return v;
}

// ---- big ASTC textures kept as BC3 (8 bits a texel, a quarter of RGBA8): decoded into a scratch image a few
// layers at a time, re-encoded by Eden's encoder (host_shaders/bc_encoder.comp: bounding box along the colours'
// covariance, inset; GPL, as the decoder) into a buffer, copied into the image. Decoded RGBA8 took 6 GB of VRAM at
// the title (the terrain's material arrays, 2048 x 2048 x 68, 1.45 GB each): more than the driver allowed, which
// paged VRAM out and evicted textures that were made and uploaded again. RX_VK_ASTC_RGBA8=1: all as RGBA8.
struct BcPush {
    uint32_t blocks_x, blocks_y, width, height, bc3, out_offset;
};
VkDescriptorSetLayout bc_set = VK_NULL_HANDLE;
VkPipelineLayout bc_layout = VK_NULL_HANDLE;
VkPipeline bc_pipe = VK_NULL_HANDLE;
// (TICK-031) and this engine's BC1 / BC7 encoder (shaders/astc_bc_encode.comp), same layout: what decoded ASTC is kept as
VkPipeline bc17_pipe = VK_NULL_HANDLE;
bool bc1_ok = false, bc7_ok = false, bc5_ok = false;   // (the formats sample on this device and the encoder was made)
constexpr uint32_t kBcDim = 2048, kBcLayers = 8;   // the scratch: the largest level a BC3 texture may have
/// The scratch's layers (Longshot #384: it held 8 whatever a run used, 140 of its 160 MB never written on one-layer runs): 8
/// when the batched transcodes (TICK-051) can use them, 1 on a card with under 8 GB of video memory (20 MB, not 160: the batch
/// is a load-time speed-up, off there), RX_VK_BC_LAYERS=<n> (1 to 8) over both. Called once the device is made
/// The machine's RAM (0 when not known)
uint64_t system_ram_bytes() {
    uint64_t ram = 0;
#ifdef _WIN32
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms)) ram = ms.ullTotalPhys;
#elif defined(__linux__)
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGE_SIZE);
    if (pages > 0 && page > 0) ram = (uint64_t)pages * (uint64_t)page;
#endif
    return ram;
}
/// (MESH1) an integrated GPU without mesh shaders: the class texcache_pack.h's bc_layers_for and bc_cache_mb_for decide for
bool integrated_no_mesh() { return dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && !dev.mesh_shader; }
uint32_t bc_layers() {
    static const uint32_t n = [] {
        if (const char* e = getenv("RX_VK_BC_LAYERS")) return std::clamp<uint32_t>((uint32_t)atoi(e), 1u, kBcLayers);
        const uint32_t v = texcache::bc_layers_for(device_vram_bytes(), dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
                                                   dev.mesh_shader, system_ram_bytes());
        if (integrated_no_mesh())
            logf("vk: the BC3 scratch: %u layer%s (an integrated GPU without mesh shaders, %llu MB of RAM: 8 from 12 GB; RX_VK_BC_LAYERS)", v,
                 v == 1 ? "" : "s", (unsigned long long)(system_ram_bytes() >> 20));
        return std::min(v, kBcLayers);
    }();
    return n;
}
/// (longshot 65488813f, GrimVisage, #1843) The small scratch: levels no larger than kBcSmallDim (the terrain's material arrays from their
/// second level down) decode and encode bc_small_layers() layers a run through it, not one. A run is a decode, an encode, a copy and
/// three full barriers: an array of 90 layers and 11 levels made ~990 of them, and the GPU spent most of the time between them (Hyrule
/// Field's entry on an RX 9070 XT: 51 ms an array at one layer a run, 15 ms at 8). 32 MB for the image beside the 2048 x 2048 scratch's
/// 20 MB a layer; not made on a card of small VRAM (bc_layers() is 1 there) or where it would land in system memory.
/// RX_VK_BC_SMALL_LAYERS=<n>: its layers (1 by default: off, no small scratch, every run one layer; 8: the opt-in). One layer a run was
/// for grid lines on the far ground, layers after a run's first wrong at the small levels on an RX 6600; no cause was found. Multi-layer
/// runs showed no grid lines on RDNA4 RADV, but upstream warned of them on RX 6600-class GPUs, so the default is off here
constexpr uint32_t kBcSmallDim = 1024;
uint32_t bc_small_layers() {
    static const uint32_t n = getenv("RX_VK_BC_SMALL_LAYERS") ? std::clamp<uint32_t>((uint32_t)atoi(getenv("RX_VK_BC_SMALL_LAYERS")), 1u, kBcLayers) : 1u;
    return n;
}
VkImage bc_scratch = VK_NULL_HANDLE;
VmaAllocation bc_scratch_alloc = nullptr;
VkImageView bc_scratch_view = VK_NULL_HANDLE;
VkImageView bc_layer_views[8] = {};   // (TICK-051: one view a scratch layer, for the batched transcodes; kBcLayers of them)
VkBuffer bc_out = VK_NULL_HANDLE;
VmaAllocation bc_out_alloc = nullptr;
VkImage bc_small = VK_NULL_HANDLE;   // (the small scratch, made and given back with the first; none at RX_VK_BC_SMALL_LAYERS=1)
VmaAllocation bc_small_alloc = nullptr;
VkImageView bc_small_view = VK_NULL_HANDLE;
bool bc_scratch_fresh = false;   // (its layout still to be set, in the next upload command buffer)
// (hookshot-amd) a second scratch for textures re-encoded at another size (uneven block levels on AMD): the decoded level
// is blitted into it, filtered, at the image's size, and encoded from there. Made when an upload of such a texture first
// needs it, given back with the first scratch.
VkImage bc_scratch2 = VK_NULL_HANDLE;
VmaAllocation bc_scratch2_alloc = nullptr;
VkImageView bc_scratch2_view = VK_NULL_HANDLE;
bool bc_scratch2_fresh = false;
// (the scratch and its buffer, 160 MB, are made when an upload first needs them and given back after RX_VK_BC_IDLE_S seconds
// (20) without one: a title or a load decodes hundreds of textures through them, steady gameplay few (the "given back" line says
// whether it did).
// 0: kept for good once made. They have memory objects of their own, so that freeing gives the VRAM back: VMA keeps the empty
// block of its image pool for the next images. RX_VK_BC_POOL=1: from the pool as before)
std::mutex bc_mu;
std::chrono::steady_clock::time_point bc_used_at;
uint64_t bc_last_value = 0;   // (the recording that last used them: they go once it is done)
std::atomic<bool> bc_have{false};
uint32_t bc_idle_s() {
    // (hookshot) 0 by default again, kept once made: given back after 20 s, the garbled/rainbow textures of 4-8 GB cards followed
    // (issue 993): every such log has the "given back" line, an RTX 3050 4 GB player's went away with RX_VK_BC_IDLE_S=0 and not with
    // RX_VK_NO_EVICT=1, and they began with v2.0.3, which brought this give-back. Its cost: 160-288 MB of VRAM held after the first
    // decode. RX_VK_BC_IDLE_S=<seconds>: given back as before
    static const uint32_t v = getenv("RX_VK_BC_IDLE_S") ? (uint32_t)atoi(getenv("RX_VK_BC_IDLE_S")) : 0;
    return v;
}
bool bc_scratch_make() {   // (bc_mu held)
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {kBcDim, kBcDim, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = bc_layers();
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    static const bool pool = getenv("RX_VK_BC_POOL") != nullptr;
    MemKindScope mem_kind_(MemKind::Scratch);   // (TICK-038: RX_VK_RES_LOG)
    if (!create_image(ii, bc_scratch, bc_scratch_alloc, !pool)) return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = bc_scratch;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, bc_layers()};
    if (bc_small_layers() > 1 && bc_layers() > 1) {   // (not made: its levels go through the first scratch, one layer a run)
        VkImageCreateInfo si = ii;
        si.extent = {kBcSmallDim, kBcSmallDim, 1};
        si.arrayLayers = bc_small_layers();
        const char* why = nullptr;
        if (!create_image(si, bc_small, bc_small_alloc, !pool)) why = "could not be made";
        else {
            VkImageViewCreateInfo sv = vi;
            sv.image = bc_small;
            sv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, bc_small_layers()};
            if (vkCreateImageView(dev.device, &sv, nullptr, &bc_small_view) != VK_SUCCESS) why = "has no view";
        }
        if (why) {
            if (bc_small_view) vkDestroyImageView(dev.device, bc_small_view, nullptr);
            if (bc_small) destroy_image(bc_small, bc_small_alloc);
            bc_small = VK_NULL_HANDLE, bc_small_alloc = nullptr, bc_small_view = VK_NULL_HANDLE;
            static std::atomic<int> told{0};
            if (told++ < 2) logf("vk: the small BC3 scratch %s: its levels go one layer a run", why);
        }
    }
    // (the output buffer holds a run of either scratch: the 2048 x 2048 one's is the larger, bc_layers() >= bc_small_layers() when both exist)
    const uint64_t out = (uint64_t)(kBcDim / 4) * (kBcDim / 4) * bc_layers() * 16;
    if (vkCreateImageView(dev.device, &vi, nullptr, &bc_scratch_view) != VK_SUCCESS ||
        !create_device_buffer(out, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, bc_out, bc_out_alloc, !pool)) {
        if (bc_scratch_view) vkDestroyImageView(dev.device, bc_scratch_view, nullptr);
        destroy_image(bc_scratch, bc_scratch_alloc);
        bc_scratch = VK_NULL_HANDLE, bc_scratch_view = VK_NULL_HANDLE;
        if (bc_small_view) vkDestroyImageView(dev.device, bc_small_view, nullptr);
        if (bc_small) destroy_image(bc_small, bc_small_alloc);
        bc_small = VK_NULL_HANDLE, bc_small_alloc = nullptr, bc_small_view = VK_NULL_HANDLE;
        return false;
    }
    for (uint32_t j = 0; j < bc_layers(); j++) {   // (TICK-051: a view a layer; one that fails leaves the batched path off)
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, j, 1};
        if (vkCreateImageView(dev.device, &vi, nullptr, &bc_layer_views[j]) != VK_SUCCESS) bc_layer_views[j] = VK_NULL_HANDLE;
    }
    bc_scratch_fresh = true;
    bc_have = true;
    return true;
}

bool bc_ready() {
    static int state = 0;
    if (state) return state > 0;
    state = -1;
    if (!astc_ready() || getenv("RX_VK_ASTC_RGBA8") || !dev.features.textureCompressionBC) return false;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(dev.physical, VK_FORMAT_BC3_UNORM_BLOCK, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return false;
    const VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    li.bindingCount = 2;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev.device, &li, nullptr, &bc_set) != VK_SUCCESS) return false;
    const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(BcPush)};
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &bc_set;
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(dev.device, &pi, nullptr, &bc_layout) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof BC_ENCODER_COMP_SPV;
    mi.pCode = BC_ENCODER_COMP_SPV;
    VkShaderModule m = VK_NULL_HANDLE;
    IntelDriverGate gate;
    if (extern_guarded_shader_module(&mi, &m) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.layout = bc_layout;
    const VkResult r = extern_guarded_compute(VK_NULL_HANDLE, &ci, &bc_pipe);
    vkDestroyShaderModule(dev.device, m, nullptr);
    if (r != VK_SUCCESS) return false;
    state = 1;
    // (TICK-031) BC1 and BC7 (RX_VK_ASTC_BC3=1: BC3 as before, for big ones only)
    if (!getenv("RX_VK_ASTC_BC3")) {
        auto samples = [](VkFormat f) {
            VkFormatProperties p{};
            vkGetPhysicalDeviceFormatProperties(dev.physical, f, &p);
            return (p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
        };
        mi.codeSize = sizeof ASTC_BC_ENCODE_COMP_SPV;
        mi.pCode = ASTC_BC_ENCODE_COMP_SPV;
        if (extern_guarded_shader_module(&mi, &m) == VK_SUCCESS) {   // (bc_ready's gate is held)
            ci.stage.module = m;
            if (extern_guarded_compute(VK_NULL_HANDLE, &ci, &bc17_pipe) != VK_SUCCESS)
                bc17_pipe = VK_NULL_HANDLE;
            vkDestroyShaderModule(dev.device, m, nullptr);
        }
        bc1_ok = bc17_pipe && samples(VK_FORMAT_BC1_RGBA_UNORM_BLOCK) && samples(VK_FORMAT_BC1_RGBA_SRGB_BLOCK);
        bc7_ok = bc17_pipe && samples(VK_FORMAT_BC7_UNORM_BLOCK) && samples(VK_FORMAT_BC7_SRGB_BLOCK);
        bc5_ok = bc17_pipe && samples(VK_FORMAT_BC5_UNORM_BLOCK);   // (Longshot de091ae29 port: BC5 has no sRGB twin, so no second check)
    }
    if (bc7_ok)
        logf("vk: ASTC textures are kept as BC7, BC1 where their blocks have no alpha, BC5 where they are all gray "
             "(encoded on the GPU; RX_VK_ASTC_BC3=1: big ones as BC3; RX_VK_ASTC_RGBA8=1: all as RGBA8)");
    else
        logf("vk: big ASTC textures are kept as BC3 (re-encoded on the GPU; RX_VK_ASTC_RGBA8=1: as RGBA8)");
    return true;
}

/// (hookshot-amd) the second scratch (see bc_scratch2; bc_mu held)
bool bc_scratch2_make() {
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {kBcDim, kBcDim, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = bc_layers();
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    static const bool pool = getenv("RX_VK_BC_POOL") != nullptr;
    MemKindScope mem_kind_(MemKind::Scratch);   // (TICK-038: RX_VK_RES_LOG)
    if (!create_image(ii, bc_scratch2, bc_scratch2_alloc, !pool)) return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = bc_scratch2;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, bc_layers()};
    if (vkCreateImageView(dev.device, &vi, nullptr, &bc_scratch2_view) != VK_SUCCESS) {
        destroy_image(bc_scratch2, bc_scratch2_alloc);
        bc_scratch2 = VK_NULL_HANDLE, bc_scratch2_view = VK_NULL_HANDLE;
        return false;
    }
    bc_scratch2_fresh = true;
    return true;
}

/// (hookshot-amd) scratch [0, w) x [0, h), layers [0, n), blitted (linear) into scratch2 at ow x oh, then encoded from there
void bc_encode_resized(VkCommandBuffer cmd, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, uint32_t n, Texture& dst,
                       uint32_t level, uint32_t layer);

// ---- (TICK-031) whether ASTC blocks carry alpha: their colour endpoint modes, read from the blocks (no decode) ----
// A block may carry alpha when one of its partitions has an alpha mode (LA 4/5, RGB scale + alpha 10, RGBA 12/13, HDR
// 11/14/15), or it is a void extent of LDR alpha under one, or an HDR one. Conservative: a mode with alpha counts whatever
// alpha it encodes. All-zero and reserved blocks say nothing.
uint32_t ise_bits(uint32_t n, uint32_t quant) {   // (an ISE sequence of n values in weight range `quant`, 0..11)
    static const uint8_t bits[12] = {1, 0, 2, 0, 1, 3, 1, 2, 4, 2, 3, 5};
    static const uint8_t kind[12] = {0, 1, 0, 2, 1, 0, 2, 1, 0, 2, 1, 0};   // (1 trits, 2 quints)
    const uint32_t b = bits[quant] * n;
    return kind[quant] == 1 ? b + (8 * n + 4) / 5 : kind[quant] == 2 ? b + (7 * n + 2) / 3 : b;
}
/// -1 reserved / error / empty, else 1 when the block may carry alpha, 0 when it cannot
int astc_block_alpha(const uint8_t* blk) {
    uint64_t lo, hi;
    std::memcpy(&lo, blk, 8), std::memcpy(&hi, blk + 8, 8);
    if (!lo && !hi) return -1;
    const uint32_t mode = (uint32_t)(lo & 0x7FF);
    if ((mode & 0x1FF) == 0x1FC) {   // void extent: one colour, RGBA16 in bits 64..127
        if (mode & 0x200) return 1;  // (HDR)
        return (hi >> 48) != 0xFFFF ? 1 : 0;
    }
    uint32_t xw = 0, yw = 0, qbase = (mode >> 4) & 1, H = (mode >> 9) & 1, D = (mode >> 10) & 1;
    const uint32_t A = (mode >> 5) & 3;
    if (mode & 3) {
        qbase |= (mode & 3) << 1;
        uint32_t B = (mode >> 7) & 3;
        switch ((mode >> 2) & 3) {
        case 0: xw = B + 4, yw = A + 2; break;
        case 1: xw = B + 8, yw = A + 2; break;
        case 2: xw = A + 2, yw = B + 8; break;
        default:
            B &= 1;
            if (mode & 0x100) xw = B + 2, yw = A + 2;
            else xw = A + 2, yw = B + 6;
        }
    } else {
        qbase |= ((mode >> 2) & 3) << 1;
        if (((mode >> 2) & 3) == 0) return -1;
        const uint32_t B = (mode >> 9) & 3;
        switch ((mode >> 7) & 3) {
        case 0: xw = 12, yw = A + 2; break;
        case 1: xw = A + 2, yw = 12; break;
        case 2: xw = A + 6, yw = B + 6, D = 0, H = 0; break;
        default:
            if (((mode >> 5) & 3) == 0) xw = 6, yw = 10;
            else if (((mode >> 5) & 3) == 1) xw = 10, yw = 6;
            else return -1;
        }
    }
    const uint32_t count = xw * yw * (D + 1);
    if (qbase < 2) return -1;
    const uint32_t quant = qbase - 2 + 6 * H;
    if (quant > 11 || count > 64) return -1;
    const uint32_t wbits = ise_bits(count, quant);
    if (wbits < 24 || wbits > 96) return -1;
    const uint32_t parts = (uint32_t)((lo >> 11) & 3) + 1;
    if (parts == 4 && D) return -1;
    auto alpha_cem = [](uint32_t c) { return c == 4 || c == 5 || c >= 10; };   // (10, 11 HDR, 12..15)
    auto bits_at = [&](uint32_t pos, uint32_t n) -> uint32_t {   // (n <= 32 bits from bit pos)
        uint32_t v = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t b = pos + i;
            v |= (uint32_t)((b < 64 ? lo >> b : hi >> (b - 64)) & 1) << i;
        }
        return v;
    };
    if (parts == 1) return alpha_cem((uint32_t)((lo >> 13) & 15)) ? 1 : 0;
    const uint32_t cem = (uint32_t)((lo >> 23) & 63);
    if ((cem & 3) == 0) return alpha_cem(cem >> 2) ? 1 : 0;
    const uint32_t base = (cem & 3) - 1;
    const uint32_t extra = 3 * parts - 4;
    const uint32_t below = 128 - wbits;
    if (below < extra + 29) return -1;
    const uint32_t enc = (cem >> 2) | (bits_at(below - extra, extra) << 4);
    for (uint32_t i = 0; i < parts; i++) {
        const uint32_t c = (enc >> i) & 1, m = (enc >> (parts + 2 * i)) & 3;
        if (alpha_cem(((base + c) << 2) | m)) return 1;
    }
    return 0;
}
// (RX_VK_ASTC_ALPHA_FAST, on by default; =0: the reference scan alone) The same verdict as astc_block_alpha, from a table made once per
// 11-bit block mode: what the mode alone decides (reserved or not, the weight bits, a 3-D block) is looked up, and the endpoint-mode
// bits that follow are read with shifts instead of a bit loop. Exact by construction (the table is built by the reference's own
// steps) and checked: RX_VK_ASTC_ALPHA_CHECK=1 runs both on every block, counts the blocks they disagree on, and logs each one's time.
struct AlphaMode { uint8_t kind; uint8_t d; uint8_t wbits; };   // kind: 0 invalid, 1 valid, 2 void extent
const AlphaMode* alpha_modes() {
    static AlphaMode tab[2048];
    static bool made = false;
    if (made) return tab;
    for (uint32_t mode = 0; mode < 2048; mode++) {
        AlphaMode m{0, 0, 0};
        if ((mode & 0x1FF) == 0x1FC) { m.kind = 2; tab[mode] = m; continue; }
        uint32_t xw = 0, yw = 0, qbase = (mode >> 4) & 1, H = (mode >> 9) & 1, D = (mode >> 10) & 1;
        const uint32_t A = (mode >> 5) & 3;
        bool bad = false;
        if (mode & 3) {
            qbase |= (mode & 3) << 1;
            uint32_t B = (mode >> 7) & 3;
            switch ((mode >> 2) & 3) {
            case 0: xw = B + 4, yw = A + 2; break;
            case 1: xw = B + 8, yw = A + 2; break;
            case 2: xw = A + 2, yw = B + 8; break;
            default:
                B &= 1;
                if (mode & 0x100) xw = B + 2, yw = A + 2;
                else xw = A + 2, yw = B + 6;
            }
        } else {
            qbase |= ((mode >> 2) & 3) << 1;
            if (((mode >> 2) & 3) == 0) bad = true;
            const uint32_t B = (mode >> 9) & 3;
            switch ((mode >> 7) & 3) {
            case 0: xw = 12, yw = A + 2; break;
            case 1: xw = A + 2, yw = 12; break;
            case 2: xw = A + 6, yw = B + 6, D = 0, H = 0; break;
            default:
                if (((mode >> 5) & 3) == 0) xw = 6, yw = 10;
                else if (((mode >> 5) & 3) == 1) xw = 10, yw = 6;
                else bad = true;
            }
        }
        if (!bad) {
            const uint32_t count = xw * yw * (D + 1);
            if (qbase < 2) bad = true;
            const uint32_t quant = qbase - 2 + 6 * H;
            if (!bad && (quant > 11 || count > 64)) bad = true;
            if (!bad) {
                const uint32_t wbits = ise_bits(count, quant);
                if (wbits < 24 || wbits > 96) bad = true;
                else m.kind = 1, m.d = (uint8_t)D, m.wbits = (uint8_t)wbits;
            }
        }
        tab[mode] = m;
    }
    made = true;
    return tab;
}
int astc_block_alpha_fast(const AlphaMode* tab, const uint8_t* blk) {
    uint64_t lo, hi;
    std::memcpy(&lo, blk, 8), std::memcpy(&hi, blk + 8, 8);
    if (!lo && !hi) return -1;
    const uint32_t mode = (uint32_t)(lo & 0x7FF);
    const AlphaMode m = tab[mode];
    if (m.kind == 2) {
        if (mode & 0x200) return 1;
        return (hi >> 48) != 0xFFFF ? 1 : 0;
    }
    if (!m.kind) return -1;
    const uint32_t parts = (uint32_t)((lo >> 11) & 3) + 1;
    if (parts == 4 && m.d) return -1;
    auto alpha_cem = [](uint32_t c) { return c == 4 || c == 5 || c >= 10; };
    if (parts == 1) return alpha_cem((uint32_t)((lo >> 13) & 15)) ? 1 : 0;
    const uint32_t cem = (uint32_t)((lo >> 23) & 63);
    if ((cem & 3) == 0) return alpha_cem(cem >> 2) ? 1 : 0;
    const uint32_t base = (cem & 3) - 1;
    const uint32_t extra = 3 * parts - 4;
    const uint32_t below = 128 - m.wbits;
    if (below < extra + 29) return -1;
    const uint32_t pos = below - extra;
    uint32_t bits;   // (extra <= 8 bits from bit pos of the 128-bit block)
    if (pos >= 64) bits = (uint32_t)((hi >> (pos - 64)) & ((1u << extra) - 1));
    else if (pos + extra <= 64) bits = (uint32_t)((lo >> pos) & ((1u << extra) - 1));
    else bits = (uint32_t)(((lo >> pos) | (hi << (64 - pos))) & ((1u << extra) - 1));
    const uint32_t enc = (cem >> 2) | (bits << 4);
    for (uint32_t i = 0; i < parts; i++) {
        const uint32_t c = (enc >> i) & 1, mm = (enc >> (parts + 2 * i)) & 3;
        if (alpha_cem(((base + c) << 2) | mm)) return 1;
    }
    return 0;
}
struct AlphaScanStats { std::atomic<uint64_t> blocks{0}, ref_ns{0}, fast_ns{0}, differing{0}, calls{0}; } alpha_scan_st;
bool alpha_fast_on() {
    static const bool v = !getenv("RX_VK_ASTC_ALPHA_FAST") || atoi(getenv("RX_VK_ASTC_ALPHA_FAST")) != 0;
    return v;
}
bool alpha_check_on() {
    static const bool v = getenv("RX_VK_ASTC_ALPHA_CHECK") && atoi(getenv("RX_VK_ASTC_ALPHA_CHECK")) != 0;
    return v;
}
/// Over n bytes of ASTC blocks: 1 alpha seen (stops there), 0 none; *valid += the blocks that said either
int astc_bytes_alpha(const uint8_t* p, uint64_t n, uint64_t* valid) {
    const bool fast = alpha_fast_on(), check = alpha_check_on();
    const AlphaMode* tab = fast || check ? alpha_modes() : nullptr;
    if (check) {
        using clk = std::chrono::steady_clock;
        uint64_t v_ref = 0, v_fast = 0;
        int r_ref = 0, r_fast = 0;
        const auto t0 = clk::now();
        for (uint64_t at = 0; at + 16 <= n; at += 16) {
            const int a = astc_block_alpha(p + at);
            if (a >= 0) ++v_ref;
            if (a > 0) { r_ref = 1; break; }
        }
        const auto t1 = clk::now();
        for (uint64_t at = 0; at + 16 <= n; at += 16) {
            const int a = astc_block_alpha_fast(tab, p + at);
            if (a >= 0) ++v_fast;
            if (a > 0) { r_fast = 1; break; }
        }
        const auto t2 = clk::now();
        uint64_t diff = (r_ref != r_fast || v_ref != v_fast) ? 1 : 0, blocks = 0;
        for (uint64_t at = 0; at + 16 <= n; at += 16, blocks++)   // (every block, not only up to the first alpha)
            if (astc_block_alpha(p + at) != astc_block_alpha_fast(tab, p + at)) diff++;
        alpha_scan_st.blocks += blocks, alpha_scan_st.calls++;
        alpha_scan_st.ref_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        alpha_scan_st.fast_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count();
        alpha_scan_st.differing += diff;
        *valid += v_ref;
        return r_ref;
    }
    for (uint64_t at = 0; at + 16 <= n; at += 16) {
        const int a = fast ? astc_block_alpha_fast(tab, p + at) : astc_block_alpha(p + at);
        if (a >= 0) ++*valid;
        if (a > 0) return 1;
    }
    return 0;
}
/// The texture's storage, read where it is: 1 alpha, 0 none, -1 not readable or no valid block
int astc_storage_alpha(uint64_t gpu, uint64_t size) {
    uint64_t valid = 0;
    std::vector<uint8_t> tmp;
    for (uint64_t at = 0; at < size;) {
        uint64_t avail = 0;
        const uint8_t* p = host->gpu_ptr(gpu + at, &avail);
        uint64_t n = std::min<uint64_t>(size - at, 1ull << 20);
        if (p && avail >= 16) {
            n = std::min(n, avail) & ~15ull;
        } else {
            tmp.resize(n);
            if (!host->gpu_read(gpu + at, tmp.data(), n)) return -1;
            p = tmp.data();
        }
        if (!n) return -1;
        if (astc_bytes_alpha(p, n, &valid)) return 1;
        at += n;
    }
    return valid ? 0 : -1;
}
std::atomic<int> remake_pending{0};   // (BC1 textures an upload found alpha in: made again as BC7 by texture_frame)
/// 1 any block not gray (Longshot de091ae29 port, RX_VK_ASTC_BC5: a BC5 texture an upload found a block not gray in is made
/// again as BC7 by texture_frame, as a BC1 one with alpha is): whole blocks, the zero padding between them skipped
int astc_bytes_gray(const uint8_t* p, uint64_t n, uint32_t bw, uint32_t bh) {
    bool any = false;
    return astc_block_kinds::blocks_kinds(p, n, bw, bh, astc_block_kinds::kAstcGray, any) ? 0 : 1;
}
struct AstcBcStats { uint64_t bc1 = 0, bc5 = 0, bc7 = 0, bc3 = 0, scan_ns = 0, remade = 0; } astc_bc_st;

/// (TICK-031) formats of 8 bytes a 4x4 block (half a byte a texel)
bool half_byte_bc(VkFormat f) {
    f = linear_twin(f);
    return f == VK_FORMAT_BC1_RGB_UNORM_BLOCK || f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || f == VK_FORMAT_BC4_UNORM_BLOCK ||
           f == VK_FORMAT_BC4_SNORM_BLOCK;
}
/// (TICK-031) which encoder a BC image of decoded ASTC takes: 1 BC1, 2 BC5 (Longshot de091ae29 port), 7 BC7, 3 BC3 (Eden's)
uint32_t bc_mode(VkFormat f) {
    f = linear_twin(f);
    return f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK ? 1u : f == VK_FORMAT_BC5_UNORM_BLOCK ? 2u
         : f == VK_FORMAT_BC7_UNORM_BLOCK                                              ? 7u
                                                                                        : 3u;
}

/// Encodes scratch layers [0, n) (a w x h region at its corner) and copies the blocks into dst's level and layers
void bc_encode_into(VkCommandBuffer cmd, uint32_t w, uint32_t h, uint32_t n, Texture& dst, uint32_t level,
                    uint32_t layer, int dx, int dy, VkImageView from = VK_NULL_HANDLE) {
    full_barrier(cmd);
    const uint32_t mode = bc_mode(dst.format);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mode == 3 ? bc_pipe : bc17_pipe);
    VkDescriptorImageInfo ii{VK_NULL_HANDLE, from ? from : bc_scratch_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo bi{bc_out, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet wr[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    wr[0].dstBinding = 0, wr[0].descriptorCount = 1, wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    wr[0].pImageInfo = &ii;
    wr[1].dstBinding = 1, wr[1].descriptorCount = 1, wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr[1].pBufferInfo = &bi;
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bc_layout, 0, 2, wr);
    descriptors_disturbed();
    const BcPush pc{(w + 3) / 4, (h + 3) / 4, w, h, mode == 3 ? 1u : mode, 0};
    vkCmdPushConstants(cmd, bc_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cmd, (pc.blocks_x + 7) / 8, (pc.blocks_y + 7) / 8, n);
    full_barrier(cmd);
    const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, n}, {dx, dy, 0}, {w, h, 1}};
    vkCmdCopyBufferToImage(cmd, bc_out, dst.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    full_barrier(cmd);   // (the scratch and the buffer are the next part's)
}

void bc_encode_resized(VkCommandBuffer cmd, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, uint32_t n, Texture& dst,
                       uint32_t level, uint32_t layer) {
    full_barrier(cmd);
    VkImageBlit bl{};
    bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, n};
    bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, n};
    bl.srcOffsets[1] = {(int32_t)w, (int32_t)h, 1};
    bl.dstOffsets[1] = {(int32_t)ow, (int32_t)oh, 1};
    vkCmdBlitImage(cmd, bc_scratch, VK_IMAGE_LAYOUT_GENERAL, bc_scratch2, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    bc_encode_into(cmd, ow, oh, n, dst, level, layer, 0, 0, bc_scratch2_view);
}

/// The scratch for the upload recording now: made if it is not there, and its layout set (false: it could not be made).
/// resized: the second scratch too (hookshot-amd)
bool bc_scratch_layout(VkCommandBuffer cmd, bool resized = false) {
    {
        std::lock_guard lk(bc_mu);
        if (!bc_have && !bc_scratch_make()) return false;
        if (resized && !bc_scratch2 && !bc_scratch2_make()) return false;
        bc_used_at = std::chrono::steady_clock::now();
        bc_last_value = rec_value;
    }
    // (a segment's worker: a fresh scratch's layout change in queue order, as a new image's)
    InitRedirect redirect((bc_scratch2_fresh && bc_scratch2) || bc_scratch_fresh);
    if (redirect.to) cmd = upload_cmd();
    if (bc_scratch2_fresh && bc_scratch2) {   // (hookshot-amd: the second scratch, once made)
        bc_scratch2_fresh = false;
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = bc_scratch2;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, bc_layers()};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &di);
    }
    if (!bc_scratch_fresh) return true;
    bc_scratch_fresh = false;
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = bc_scratch;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, bc_layers()};
    VkImageMemoryBarrier2 bs = b;   // (the small scratch, made with it)
    bs.image = bc_small;
    bs.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, bc_small_layers()};
    const VkImageMemoryBarrier2 both[2] = {b, bs};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = bc_small ? 2 : 1;
    di.pImageMemoryBarriers = both;
    vkCmdPipelineBarrier2(cmd, &di);
    return true;
}
/// (every present: the scratch unused for RX_VK_BC_IDLE_S seconds goes with the images the GPU is done with)
void bc_scratch_idle() {
    if (!bc_have.load(std::memory_order_relaxed) || !bc_idle_s()) return;
    std::lock_guard lk(bc_mu);
    if (!bc_have || std::chrono::steady_clock::now() - bc_used_at < std::chrono::seconds(bc_idle_s())) return;
    Dead d{bc_last_value, bc_scratch, bc_scratch_alloc, {bc_scratch_view}, {}};
    for (VkImageView& v : bc_layer_views)
        if (v) d.views.push_back(v), v = VK_NULL_HANDLE;
    d.buffer = bc_out, d.buffer_alloc = bc_out_alloc;
    dead.push_back(std::move(d));
    bc_scratch = VK_NULL_HANDLE, bc_scratch_alloc = nullptr, bc_scratch_view = VK_NULL_HANDLE, bc_out = VK_NULL_HANDLE, bc_out_alloc = nullptr;
    bc_have = false, bc_scratch_fresh = false;
    if (bc_small) {
        dead.push_back(Dead{bc_last_value, bc_small, bc_small_alloc, {bc_small_view}, {}});
        bc_small = VK_NULL_HANDLE, bc_small_alloc = nullptr, bc_small_view = VK_NULL_HANDLE;
    }
    const bool second = bc_scratch2 != VK_NULL_HANDLE;
    if (second) {   // (hookshot-amd: the second scratch, 16 MB a layer, with it)
        dead.push_back(Dead{bc_last_value, bc_scratch2, bc_scratch2_alloc, {bc_scratch2_view}, {}});
        bc_scratch2 = VK_NULL_HANDLE, bc_scratch2_alloc = nullptr, bc_scratch2_view = VK_NULL_HANDLE, bc_scratch2_fresh = false;
    }
    logf("vk: the BC3 scratch (%u MB%s) unused for %u s: given back", (second ? 36 : 20) * bc_layers(), second ? ", both" : "", bc_idle_s());
}

/// The storage view of one level (every layer) the ASTC decoder writes
VkImageView astc_target_view(Texture* tex, uint32_t level) {
    const uint64_t key = mix(0xA57C, level);
    auto it = tex->views.find(key);
    if (it != tex->views.end()) return it->second;
    const VkImageView v = make_view(tex, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                                    level, 1, 0, tex->layers, {}, VK_IMAGE_USAGE_STORAGE_BIT);
    tex->views[key] = v;
    return v;
}

// ---- uploads ----
struct LevelGeo {
    uint64_t offset;            // from the storage's start
    uint32_t w, h, d;           // texels
    uint32_t tw, th, td;        // blocks
    unsigned tile_h, tile_d;    // block height / depth (log2 GOBs)
    uint64_t swizzled;          // bytes of one layer of it in the storage
};
LevelGeo level_geo(const Texture& tex, uint32_t level) {   // (level: the image's; the storage's is level + skip)
    LevelGeo g{};
    const uint32_t gl = level + tex.skip;
    g.offset = host->tex_level_offset(&tex.d, gl);
    const uint32_t w0 = std::max(1u, tex.d.width);
    const uint32_t h0 = tex.type == VK_IMAGE_TYPE_1D ? 1 : std::max(1u, tex.d.height);
    const uint32_t d0 = tex.type == VK_IMAGE_TYPE_3D ? std::max(1u, tex.d.depth) : 1;
    g.w = std::max(1u, w0 >> gl);
    g.h = std::max(1u, h0 >> gl);
    g.d = std::max(1u, d0 >> gl);
    g.tw = (g.w + tex.block_w - 1) / tex.block_w;
    g.th = (g.h + tex.block_h - 1) / tex.block_h;
    g.td = g.d;
    host->tex_level_tiles(&tex.d, gl, &g.tile_h, &g.tile_d);
    const uint64_t gobs_x = ((uint64_t)g.tw * tex.bpb + 63) / 64;
    const uint64_t rows_y = (g.th + (8ull << g.tile_h) - 1) >> (3 + g.tile_h);
    const uint64_t slices = (g.td + (1ull << g.tile_d) - 1) >> g.tile_d;
    g.swizzled = gobs_x * rows_y * slices * (512ull << (g.tile_h + g.tile_d));
    return g;
}

/// (issue 66) set by upload() around a texture's first upload: its storage as of the submit takes only the recorded
/// submission's own copies (vk_memory.cpp, first_upload_own_on)
thread_local bool tl_first_upload = false;
/// (issue 66) and around a re-upload: the same, RX_VK_REUPLOAD_OWN (vk_memory.cpp, reupload_own_on)
thread_local bool tl_reupload = false;
/// The guest bytes [gpu, gpu + n) in host memory: in place when contiguous, else copied into scratch
const uint8_t* guest_bytes(uint64_t gpu, uint64_t n, std::vector<uint8_t>& scratch) {
    uint64_t avail = 0;
    const uint8_t* p = host->gpu_ptr(gpu, &avail);
    // (TICK-060m, RX_VK_LATE_DEFER) a late page here whose fix is pending: guest memory has the write-back only once its value is done
    if (gpu < (1ull << 40)) memory_late_fix_wait_range(gpu, n);
    // (WBL1, RX_VK_WB_LAZY) pages of this range whose write-back was put off: copied from their mirrors into guest memory now
    if (gpu < (1ull << 40)) memory_wbl_settle(gpu, n);
    // (below 1 TB the GPU address is the guest's: the storage as it was at the submit being replayed, where the game has
    // rewritten it since (vk_memory.cpp, "texture storage in the capture"))
    if (p && avail >= n) return gpu < (1ull << 40) ? memory_as_submitted(gpu, p, n, scratch, tl_first_upload, tl_reupload) : p;
    if (n >= (32u << 20)) {   // (a big sparse texture's pages, gathered on several threads: the course maps' 349 MB)
        scratch.resize(n);
        const uint32_t nt = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 6u);
        const uint64_t per = ((n + nt - 1) / nt + 0xFFFF) & ~0xFFFFull;
        std::vector<std::thread> pool;
        auto part = [&](uint32_t t) {
            const uint64_t a = (uint64_t)t * per, b = std::min(n, a + per);
            for (uint64_t at = a; at < b; at += 0x10000)
                if (!host->gpu_read(gpu + at, scratch.data() + at, std::min<uint64_t>(0x10000, b - at)))
                    std::memset(scratch.data() + at, 0, std::min<uint64_t>(0x10000, b - at));
        };
        for (uint32_t t = 1; t < nt; t++) pool.emplace_back(part, t);
        part(0);
        for (std::thread& t : pool) t.join();
        return scratch.data();
    }
    scratch.assign(n, 0);
    if (!host->gpu_read(gpu, scratch.data(), n)) {
        for (uint64_t at = 0; at < n; at += 0x10000) host->gpu_read(gpu + at, scratch.data() + at, std::min<uint64_t>(0x10000, n - at));
    }
    return scratch.data();
}

/// The alpha an RGB format widened to RGBA gets: one in the format's own encoding (by component size alone, SNORM8 read
/// -0.008, UNORM16 0.23 and the integer formats 255, 15360 or 0x3F800000)
uint32_t widen_alpha(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8_SNORM: return 0x7F;
    case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R16G16B16_UINT:
    case VK_FORMAT_R16G16B16_SINT: case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32_SINT: return 1;
    case VK_FORMAT_R16G16B16_SFLOAT: return 0x3C00;
    case VK_FORMAT_R16G16B16_UNORM: return 0xFFFF;
    case VK_FORMAT_R16G16B16_SNORM: return 0x7FFF;
    case VK_FORMAT_R32G32B32_SFLOAT: return 0x3F800000;
    default: return 0xFF;
    }
}
void widen_rows(uint8_t* dst, const uint8_t* src, size_t texels, int from, int to, uint32_t alpha) {
    const int n = to - from;
    for (size_t i = 0; i < texels; i++) {
        std::memcpy(dst + i * to, src + i * from, from);
        std::memcpy(dst + i * to + from, &alpha, n);   // (little endian: the low n bytes)
    }
}

/// Byte ranges of a texture's storage, from its start (what the CPU wrote since its last upload)
using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;
bool overlaps(const Ranges* dirty, uint64_t a, uint64_t b) {
    if (!dirty) return true;
    for (const auto& r : *dirty)
        if (r.first < b && a < r.second) return true;
    return false;
}

/// The view of one level the ASTC decoder writes: every layer, or one (layer)
VkImageView astc_level_view(Texture* tex, uint32_t level, uint32_t layer) {
    if (layer == ~0u) return astc_target_view(tex, level);
    const uint64_t key = mix(mix(0xA57D, level), layer);
    auto it = tex->views.find(key);
    if (it != tex->views.end()) return it->second;
    const VkImageView v = make_view(tex, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                                    level, 1, layer, 1, {}, VK_IMAGE_USAGE_STORAGE_BIT);
    tex->views[key] = v;
    return v;
}

/// (TICK-051) RX_VK_ASTC_BATCH (on; =0: one piece at a time, as before): an ASTC texture kept as BC1 / BC7 is decoded, encoded and copied up to kBcLayers (level, layer)
/// pieces at a time, each piece in a scratch layer of its own and a part of the encoder's buffer of its own, with three full
/// barriers a group instead of three a piece. The same dispatches with the same inputs as one piece at a time (the decoder
/// writes layer 0 of a one-layer view, the encoder reads it there and writes at an offset): the same blocks. A 512 x 512
/// texture of 10 levels drained the GPU 30 times; walking in the Market, 30-60 of them a frame waited the game's next frame.
bool astc_batch_on() {
    static const bool v = getenv("RX_VK_ASTC_BATCH") ? atoi(getenv("RX_VK_ASTC_BATCH")) != 0 : true;
    return v;
}
/// A (level, layer) piece of a batched transcode: where its ASTC blocks are in the staged bytes, the decoder's constants, the
/// level's size
struct AstcPiece { uint32_t level, layer, iw, ih; uint64_t from; AstcPush pc; uint32_t gx, gy; };
std::vector<AstcPiece> astc_pieces(const Texture& tex, const std::vector<uint32_t>& layers, uint64_t tail, uint64_t tail0,
                                   uint64_t align);
struct BcCacheEntry;
void astc_bc_batched(VkCommandBuffer cmd, Texture& tex, const std::vector<AstcPiece>& pieces, uint64_t staged, const Staging& s,
                     BcCacheEntry* store);

// ---- (TICK-051) RX_VK_BC_CACHE_MB=<MB> (1024 by default; 0: off): the BC blocks of transcoded ASTC textures kept in system memory, by their ASTC bytes ----
// The textures over the budget are evicted once unused for 60 frames, and walking brings them back: 82% of the Market walk's
// ASTC transcodes were of storage transcoded before, 1.2-1.8 ms of GPU each on an RTX 3050. A transcode (batched path) also
// copies its blocks into a buffer in system memory (host-cached, not VRAM), kept under the key of the texture's shape and a hash
// of the ASTC bytes it read; a texture made again whose bytes hash the same has the blocks copied into its image from there,
// with no decode and no encode. The same blocks: the key holds everything the decoder and encoder read (the bytes, the pieces'
// constants and sizes, the format). Least recently used entries go past the cap. It needs the batched path (RX_VK_ASTC_BATCH).
// Its cost: up to the cap of system memory (the Market walk filled ~900 MB)
struct BcCacheEntry {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    uint64_t bytes = 0, last_value = 0, tick = 0;
    int64_t used_ns = 0;   // (FOOT2: when it last served or was stored, for RX_VK_BC_CACHE_IDLE_S)
    uint64_t made_value = 0;   // (the submission that writes its blocks: read only once the GPU is done with it. The parallel
                               // replay's segments are queued in their order, not in the order they record: a hit in an
                               // earlier segment of the same submission would copy blocks not yet written)
    void* mapped = nullptr;                    // (TEXCACHE: its blocks on the CPU, for the disk writer)
    std::shared_ptr<std::atomic<int>> pin;     // (TEXCACHE: not freed while the disk writer still reads it)
};
std::mutex bcc_mu;
std::unordered_map<uint64_t, BcCacheEntry> bcc;   // (bcc_mu)
std::vector<BcCacheEntry> bcc_dead;               // (bcc_mu; freed once the GPU is done with them)
uint64_t bcc_bytes = 0, bcc_tick = 0;
std::atomic<int64_t> st_bcc_hits{0}, st_bcc_stores{0}, st_bcc_hit_bytes{0};
uint64_t bcc_cap() {
    // (MESH1: 512 on an integrated GPU without mesh shaders with less than 16 GB of RAM; 384 on <=4.5 GB VRAM + <=18 GB RAM laptops
    // where Windows page trimming otherwise pauses playback)
    static const uint64_t v = [] {
        const uint64_t ram = system_ram_bytes();
        const uint64_t vram = device_vram_bytes();
        int def = (int)texcache::bc_cache_mb_for(dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, dev.mesh_shader, ram);
        if (vram && vram <= (4ull << 30) + (768ull << 20) && ram && ram <= (18ull << 30)) def = std::min(def, 384);
        return (uint64_t)(getenv("RX_VK_BC_CACHE_MB") ? std::max(0, atoi(getenv("RX_VK_BC_CACHE_MB"))) : def) << 20;
    }();
    return v;
}
// (HeyListen, 2026-11-14) RX_VK_BC_CACHE_LAZY=1 (the default on cards the driver allows more than 9.5 GB of; 0: every
// transcode stored, as before): blocks are stored only once
// the textures passed 3/4 of their budget or an ASTC texture uploaded from memory was evicted (bcc_evicting: from then on every
// transcode is stored, as before). On the RTX 5070 nothing of the kind is evicted: the three scenes stored 1016-1308 textures,
// 756-890 MB of host-cached memory, and served 0. The transcodes of bytes transcoded before (st_bcc_again, kept in bcc_seen) are
// counted with the switch on and off: 168-226 a scene there, which the cache did not serve when it stored all either (the same
// bytes made again before the GPU had written their first blocks). Storing those alone held 76-104 MB for no hit. Not by default where the driver allows 9.5 GB of VRAM or less: on the PC 3050 (8 GB, 7273 MB allowed) a
// castle walk evicts and makes again textures transcoded at the scene's load, before either trigger: storing all, 416 came from
// the cache and 274 were transcoded again; storing from the first eviction, 360 and 404; from 3/4 of the budget, 12 and 208 of
// 220 made again (one run each)
bool bcc_lazy() {
    static const bool v = [] {
        if (const char* e = getenv("RX_VK_BC_CACHE_LAZY")) return atoi(e) != 0;
        uint64_t used = 0, allowed = 0;
        return vram_usage(&used, &allowed) && allowed > (9ull << 30) + (512ull << 20);
    }();
    return v;
}
std::atomic<bool> bcc_evicting{false};
std::unordered_set<uint64_t> bcc_seen;   // (bcc_mu: the keys transcoded so far; cleared past 262,144, a bound)
std::atomic<int64_t> st_bcc_again{0}, st_bcc_skipped{0};
uint64_t bcc_fold(uint64_t h, uint64_t v) { return msync_diff::fmix64((h ^ v) + 0x9E3779B97F4A7C15ull); }
uint64_t bcc_bytes_hash(uint64_t h, const uint8_t* p, uint64_t n) {
    uint64_t i = 0;
    for (; i + 256 <= n; i += 256) h = bcc_fold(h, msync_diff::chunk_hash(p + i));
    if (i < n) {
        uint8_t t[256] = {};
        std::memcpy(t, p + i, (size_t)(n - i));
        h = bcc_fold(h, msync_diff::chunk_hash(t));
    }
    return bcc_fold(h, n);
}
/// The bytes of all the pieces' blocks, in their order
uint64_t bcc_size(const Texture& tex, const std::vector<AstcPiece>& pieces) {
    const uint64_t bb = bc_mode(tex.format) == 1 ? 8 : 16;
    uint64_t n = 0;
    for (const AstcPiece& p : pieces) n += (uint64_t)((p.iw + 3) / 4) * ((p.ih + 3) / 4) * bb;
    return n;
}
/// Entries past the cap go, least recently used first (bcc_mu held)
void bcc_trim_locked() {
    while (bcc_bytes > bcc_cap() && !bcc.empty()) {
        auto old = bcc.begin();
        for (auto it = bcc.begin(); it != bcc.end(); ++it)
            if (it->second.tick < old->second.tick) old = it;
        bcc_bytes -= old->second.bytes;
        bcc_dead.push_back(old->second);
        bcc.erase(old);
    }
}

// ---- (Longshot de091ae29 port, RX_VK_ASTC_BC1/BC5) what the storage's ASTC blocks are: all opaque, kept as BC1 (4 bits a
// texel); all gray (red, green and blue one value: the luminance modes, or gray endpoints), kept as BC5 (8 bits a texel, the
// gray in red and the alpha in green, its sampled views swizzled back). Read from the blocks' endpoints alone
// (astc_block_kind.h), remembered by the storage and the footprint with the memory generation they were read at, and by the
// contents' hash in a file of the last run's: the game makes the same textures every run ----
bool astc_bc5_on() {
    static const bool on = [] { const char* e = getenv("RX_VK_ASTC_BC5"); return !e || atoi(e) != 0; }();
    return on;
}
bool is_bc1(const Texture& t) { return t.bc && t.format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK; }
bool is_bc5(const Texture& t) { return t.bc && t.format == VK_FORMAT_BC5_UNORM_BLOCK; }
using astc_block_kinds::kAstcGray, astc_block_kinds::kAstcOpaque;

struct KindsMemo { uint8_t kinds, asked; uint64_t gen; };
std::mutex kinds_memo_mu;
std::unordered_map<uint64_t, KindsMemo> kinds_memo;   // (kinds_memo_mu)
std::atomic<int64_t> st_bc5_made{0}, st_bc5_saved_bytes{0}, st_kinds_content_hits{0}, st_kinds_memo_hits{0}, st_bc_remake{0};
/// The same blocks met again at another address or after their pages were written (an area loaded again): what they are,
/// by their bytes' hash, size and footprint (kinds_memo_mu)
std::unordered_map<uint64_t, KindsMemo> kinds_by_content;
/// kinds_by_content read from the last run's file at its first use, and written back when it has new entries
/// (astc_kinds_file.h says why; kinds_memo_mu)
bool kinds_file_read = false, kinds_file_dirty = false;
const char* kinds_file_path() {
    static std::string p;
    if (p.empty()) p = (game_dir_path() / "hookshot_astc_kinds.bin").string();
    return p.c_str();
}
void kinds_file_load() {   // (kinds_memo_mu held)
    if (kinds_file_read) return;
    kinds_file_read = true;
    astc_kinds_file::Map m;
    const bool ok = astc_kinds_file::load(kinds_file_path(), &m);
    for (const auto& [k, v] : m) kinds_by_content.emplace(k, KindsMemo{(uint8_t)v, (uint8_t)(v >> 8), 0});
    logf("vk: ASTC blocks' kinds: %zu contents known from the last run%s", m.size(), ok ? "" : " (no file yet: this run starts it)");
}
/// Every 300 frames: kinds_by_content written to its file, if it has new entries. The write goes to a thread of its
/// own (Sacrappy's PR 168 review: up to ~3 MB serialized and written on the replay thread could hitch), one at a
/// time; a failure leaves it dirty for the next check
std::atomic_bool kinds_file_saving{false};
void kinds_file_frame() {
    static uint64_t frames = 0;
    if (++frames % 300) return;
    astc_kinds_file::Map m;
    {
        std::lock_guard lk(kinds_memo_mu);
        if (!kinds_file_dirty || kinds_file_saving.load()) return;
        kinds_file_dirty = false;
        m.reserve(kinds_by_content.size());
        for (const auto& [k, v] : kinds_by_content) m.emplace(k, (uint16_t)(v.kinds | v.asked << 8));
        kinds_file_saving = true;
    }
    std::thread([m = std::move(m)] {
        const bool ok = astc_kinds_file::save(kinds_file_path(), m);
        if (!ok) {
            std::lock_guard lk(kinds_memo_mu);
            kinds_file_dirty = true;   // (tried again 300 frames on)
        }
        static bool told = false;
        if (!ok && !told) told = true, logf("vk: ASTC blocks' kinds: the file could not be written (the game folder)");
        kinds_file_saving = false;
    }).detach();   // (a cut-off run leaves the .tmp and the old file: the next run reads the old, complete one)
}
/// The hash of the storage's n bytes at gpu, from live memory or from the capture's copy, as range_kinds reads them
/// (bcc_bytes_hash's fold, 64 MB at a time)
uint64_t storage_hash(uint64_t gpu, uint64_t n) {
    const bool guest = gpu < (1ull << 40);
    uint64_t avail = 0;
    const uint8_t* p = guest && !memory_has_shadow(gpu, n) ? host->gpu_ptr(gpu, &avail) : nullptr;
    if (avail < n) p = nullptr;
    static thread_local std::vector<uint8_t> scratch;
    uint64_t h = 0;
    for (uint64_t at = 0; at < n; at += 64ull << 20) {
        const uint64_t k = std::min<uint64_t>(64ull << 20, n - at);
        h = bcc_bytes_hash(h, p ? p + at : guest_bytes(gpu + at, k, scratch), k);
    }
    return h;
}
/// [at, at + n) of the storage at gpu, n a multiple of 16 (whole blocks from the storage's start): the kinds of `want` every
/// block is, `any` set where a block was seen. Live memory on helper threads where it is large; where the capture kept the
/// storage as it was at its submit, that copy (guest_bytes), as the upload reads it
uint32_t range_kinds(uint64_t gpu, uint64_t at, uint64_t n, uint32_t bw, uint32_t bh, uint32_t want, bool& any) {
    std::atomic<uint32_t> kinds{want};
    std::atomic<bool> seen{false};
    uint64_t avail = 0;
    const uint8_t* p = gpu < (1ull << 40) && !memory_has_shadow(gpu + at, n) ? host->gpu_ptr(gpu + at, &avail) : nullptr;
    if (p && avail >= n) {
        // (a block takes ~7 ns: 1 MB, 65536 blocks, ~0.5 ms on one thread; more on helpers, whose start costs about as
        // much. Sacrappy's PR 168 review: up to 7 threads for a scan of 1 MB was more than the scan is worth - four at
        // most, and only where the scan is 4 MB or more)
        const uint32_t nthreads = n >= (4ull << 20) ? std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u) : 1u;
        auto part = [&](uint32_t t) {
            const uint64_t blocks = n / 16, lo = blocks * t / nthreads * 16, hi = blocks * (t + 1) / nthreads * 16;
            bool mine = false;
            for (uint64_t c = lo; c < hi;) {
                const uint32_t w = kinds.load(std::memory_order_relaxed);
                if (!w) break;
                const uint64_t k = std::min<uint64_t>(65536, hi - c);
                kinds.fetch_and(astc_block_kinds::blocks_kinds(p + c, k, bw, bh, w, mine), std::memory_order_relaxed);
                c += k;
            }
            if (mine) seen.store(true, std::memory_order_relaxed);
        };
        if (nthreads > 1) {
            std::vector<std::thread> ts;
            ts.reserve(nthreads - 1);
            for (uint32_t t = 1; t < nthreads; t++) ts.emplace_back(part, t);
            part(0);
            for (auto& th : ts) th.join();
        } else part(0);
    } else {
        static thread_local std::vector<uint8_t> scratch;
        bool mine = false;
        for (uint64_t c = 0; c < n && kinds.load(); c += 16ull << 20) {
            const uint64_t k = std::min<uint64_t>(16ull << 20, n - c);
            kinds.fetch_and(astc_block_kinds::blocks_kinds(guest_bytes(gpu + at + c, k, scratch), k, bw, bh, kinds.load(), mine));
        }
        if (mine) seen.store(true);
    }
    if (seen.load()) any = true;
    return kinds.load();
}
/// The storage of `size` bytes at gpu: the kinds of `want` (kAstcOpaque, kAstcGray) its ASTC blocks of footprint bw x bh all
/// are, one block at least. `written`: the parts of it written since it was last read (an upload's), the only ones read
/// again where the rest is known to be those kinds; the whole where it is not. Remembered by storage and footprint with the
/// memory generation it was read at, as the blocks' hash is: the texture's first upload, right after create() read it, reads
/// nothing again, and one made again over storage nothing wrote since neither
uint32_t storage_kinds(uint64_t gpu, uint64_t size, uint32_t bw, uint32_t bh, uint32_t want, const Ranges* written = nullptr) {
    const bool memo = gpu < (1ull << 40);
    const uint64_t key = gpu * 0x9E3779B97F4A7C15ull ^ size * 0xC2B2AE3D27D4EB4Full ^ ((uint64_t)bw << 56) ^ ((uint64_t)bh << 48);
    const uint64_t gen0 = memo ? memory_generation() : 0;
    if (memo) {
        std::lock_guard lk(kinds_memo_mu);
        const auto it = kinds_memo.find(key);
        const bool fresh = it != kinds_memo.end() && !memory_written_since(gpu, size, it->second.gen);
        if (fresh && (it->second.asked & want) == want) {
            st_kinds_memo_hits.fetch_add(1, std::memory_order_relaxed);
            return it->second.kinds & want;
        }
        if (it == kinds_memo.end() || (it->second.kinds & want) != want) written = nullptr;   // (the rest not known: all read)
        if (fresh) want |= it->second.asked;   // (asked again with what it was asked before: the memo stays whole)
    } else {
        written = nullptr;
    }
    uint32_t kinds = want;
    bool any = written != nullptr;
    uint64_t content = 0;
    if (!written) {   // (the whole read: what blocks of these bytes were found to be, if they were met before)
        content = storage_hash(gpu, size) ^ size * 0xC2B2AE3D27D4EB4Full ^ ((uint64_t)bw << 56) ^ ((uint64_t)bh << 48);
        std::lock_guard lk(kinds_memo_mu);
        kinds_file_load();
        const auto it = kinds_by_content.find(content);
        if (it != kinds_by_content.end() && (it->second.asked & want) == want) {
            st_kinds_content_hits.fetch_add(1, std::memory_order_relaxed);
            if (memo) kinds_memo[key] = {it->second.kinds, it->second.asked, gen0};
            return it->second.kinds & want;
        }
    }
    if (written) {
        for (const auto& r : *written) {
            const uint64_t a = std::min(r.first, size) & ~15ull, b = std::min((std::min(r.second, size) + 15) & ~15ull, size & ~15ull);
            if (kinds && a < b) kinds &= range_kinds(gpu, a, b - a, bw, bh, kinds, any);
        }
    } else {
        kinds = range_kinds(gpu, 0, size & ~15ull, bw, bh, want, any);
    }
    if (!any) kinds = 0;
    if (memo) {
        std::lock_guard lk(kinds_memo_mu);
        if (kinds_memo.size() > 200000) kinds_memo.clear();   // (a bound)
        kinds_memo[key] = {(uint8_t)kinds, (uint8_t)want, gen0};
    }
    // (kept for later runs only where nothing wrote the storage since before it was hashed: else the kinds read may not be the
    // hashed bytes')
    if (content && !(memo && memory_written_since(gpu, size, gen0))) {
        std::lock_guard lk(kinds_memo_mu);
        if (kinds_by_content.size() >= astc_kinds_file::kMax) kinds_by_content.clear();   // (a bound: all the file takes)
        kinds_by_content[content] = {(uint8_t)kinds, (uint8_t)want, 0};
        kinds_file_dirty = true;
    }
    return kinds;
}

int64_t bcc_now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
// (FOOT2) RX_VK_BC_CACHE_IDLE_S=<seconds> (0: off, the default): an entry not served for that long goes, so that the cache holds what
// the zone in play uses and not every zone's textures of the session (1 GB of host-cached RAM in the end, 28 blocks of 64 MB). FOOT2's
// ten-minute tour at 120 s: 50 MB saved for 6.8 GB more copied back from the transcoder (the tour comes back to its zones)
void bcc_trim_idle() {
    static const int64_t idle = (getenv("RX_VK_BC_CACHE_IDLE_S") ? std::max(0, atoi(getenv("RX_VK_BC_CACHE_IDLE_S"))) : 0) * 1000000000LL;
    if (!idle) return;
    const int64_t now = bcc_now_ns();
    std::lock_guard lk(bcc_mu);
    int n = 0;
    for (auto it = bcc.begin(); it != bcc.end();) {
        if (now - it->second.used_ns <= idle) { ++it; continue; }
        bcc_bytes -= it->second.bytes;
        bcc_dead.push_back(it->second);
        it = bcc.erase(it);
        n++;
    }
    if (n) logf("vk: BC cache: %d entries not served for %lld s let go, %zu left, %llu MB", n, (long long)(idle / 1000000000LL), bcc.size(), (unsigned long long)(bcc_bytes >> 20));
}
// ---- (TEXCACHE) the BC disk cache's side here (vk_bc_disk.h): the pool its reads ahead land in, the transcodes waiting to be written ----
// perf/bc7c ran 78 fps against 112 with its disk cache on (any arm, cold or warm) on the RTX 5070. What it did that this does not:
// a miss read the disk on the render thread (3 ms a read); a read put its blocks into the memory cache past RX_VK_BC_CACHE_LAZY,
// filling it (1 GB of host-cached buffers) and trimming it by a scan of every entry under bcc_mu, which every ASTC upload takes;
// every transcode made a host buffer for the writer, with no bound on the bytes waiting for a writer at background priority; and
// every ASTC upload folded the three encoder shaders' SPIR-V (180 KB) and asked the file system for the game folder (the start
// call's arguments). Here: the render thread only takes a buffer the thread already filled (bcd_take) or asks for a read ahead
// (bcdisk::probe); the pool and the writer's backlog are bounded; the encoder hash and the folder are worked out once. Its
// render-thread time is counted (st_bcd_rt_ns, the "BC disk cache" line)
struct BcdPending { uint64_t key; BcCacheEntry e; bool in_ram; };
std::mutex bcd_mu;
std::vector<BcdPending> bcd_pending;               // (bcd_mu) transcodes whose blocks go to the writer once the GPU wrote them
std::unordered_map<uint64_t, BcCacheEntry> bcd_pool;   // (bcd_mu) blocks read ahead, until a texture takes them
uint64_t bcd_pool_bytes = 0;                       // (bcd_mu)
std::atomic<int64_t> st_bcd_rt_ns{0}, st_bcd_rt_max_ns{0}, st_bcd_pool_dropped{0}, st_bcd_pool_peak{0}, st_bcd_pool_evicted{0};
thread_local bool tl_disk_hit = false;   // (this upload came from the disk cache: upload()'s route)
// (why a GPU ASTC upload was not one for the disk cache: a part of the texture (dirty layers), a BC3 or resized image (AMD's
// uneven levels), not BC (RGBA8: under the size floor, 3D, over 2048), or no batched pieces; count and guest MB)
enum { BCD_PART, BCD_BC3, BCD_NOT_BC, BCD_OTHER, BCD_WHY };
std::atomic<int64_t> st_bcd_why_n[BCD_WHY], st_bcd_why_b[BCD_WHY];
std::atomic<int64_t> st_bcd_key_ns{0};   // (hashing the ASTC bytes for the key, render thread)
std::atomic<int64_t> st_bcd_held{0}, st_bcd_held_in{0}, st_bcd_held_out{0}, st_bcd_hold_key_ns{0};
std::atomic<int64_t> st_bcd_hold_frames{0}, st_bcd_hold_max_ns{0};   // (presents with a texture held, the longest hold)
std::atomic<uint64_t> bcd_hold_last_frame{0};
uint64_t bcd_encoder() {   // (the shaders that make the blocks, with texcache_pack.h's key revision and format)
    static const uint64_t v = [] {
        uint64_t h = 0xBC7C000000000001ull;
        auto fold = [&](const uint32_t* p, size_t n) {
            for (size_t i = 0; i < n; i++) h = msync_diff::fmix64((h ^ p[i]) + 0x9E3779B97F4A7C15ull);
        };
        fold(ASTC_DECODER_COMP_SPV, sizeof ASTC_DECODER_COMP_SPV / 4);
        fold(BC_ENCODER_COMP_SPV, sizeof BC_ENCODER_COMP_SPV / 4);
        fold(ASTC_BC_ENCODE_COMP_SPV, sizeof ASTC_BC_ENCODE_COMP_SPV / 4);
        return texcache::encoder_version(h);
    }();
    return v;
}
uint64_t bcd_pool_cap() {
    // (TEXCACHE) RX_VK_BC_DISK_POOL_MB=<MB> (by default from the machine's RAM: 1024 with 24 GB or more, 512 with 14 GB, else 256):
    // host memory the BC disk cache's reads ahead may fill before textures take them. Laptop list 2 (15 GB, 10-11 GB free): 1024 served
    // 3502 of 3951 on-disk textures and was never full, 384 served 2732 of 3616, 128 served 718 of 1691. (texcache4 asked the RAM free
    // at the first read, after the game's own load: 512 on that laptop)
    static const uint64_t v = [] {
        int def = 256;
#ifdef _WIN32
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof ms;
        if (GlobalMemoryStatusEx(&ms)) {
            def = (int)texcache::pool_mb_for_ram(ms.ullTotalPhys);
            const uint64_t vram = device_vram_bytes();
            if (vram && vram <= (4ull << 30) + (768ull << 20) && ms.ullTotalPhys <= (18ull << 30)) def = std::min(def, 192);
        }
#else
        def = 512;
#endif
        const uint64_t mb = bcdisk::env_mb("RX_VK_BC_DISK_POOL_MB", def, 16);
        logf("vk: BC disk cache: read-ahead pool %llu MB%s", (unsigned long long)(mb >> 20),
             getenv("RX_VK_BC_DISK_POOL_MB") ? " (RX_VK_BC_DISK_POOL_MB)" : " (from the machine's RAM)");
        return mb;
    }();
    return v;
}
/// Whether the disk cache is on (its thread and scan begun at the first call): RX_VK_BC_DISK, or the device's class
/// (texcache_pack.h on_by_default); one log line says the choice and why
bool bcd_on() {
    static const bool v = [] {
        const int env = bcdisk::env_choice();
        const char* why = "RX_VK_BC_DISK";
        const bool integrated = dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        const uint64_t vram = device_vram_bytes();
        const bool on = env >= 0 ? env == 1 : texcache::on_by_default(integrated, astc_ready() && bc_ready(), vram, &why);
        const bool started = on && bcdisk::start(bcd_encoder(), game_dir_path());
        logf("vk: BC disk cache %s (%s%s; %s, %llu MB of VRAM)%s", started ? "on" : "off", env >= 0 ? "" : "by default: ", why,
             integrated ? "integrated GPU" : "discrete GPU", (unsigned long long)(vram >> 20),
             started ? ": the transcoded textures are kept in the game folder (hookshot_texcache_*), made on this PC from your game, never to share" : "");
        return started;
    }();
    return v;
}
/// (the disk thread) a pool buffer filled by fill; 1 put, 0 the pool is full, -1 failed
int bcd_sink(uint64_t key, uint32_t size, const std::function<bool(uint8_t*)>& fill) {
    const uint64_t now_ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count();
    std::vector<BcCacheEntry> evicted;
    {
        std::lock_guard lk(bcd_mu);
        if (bcd_pool.count(key)) return 1;
        // (TEXCACHE) RX_VK_BC_DISK_POOL_STALE_MS=<ms> (0 by default: never): a full pool lets go of blocks read ahead longer ago than
        // this, oldest first, for a run a texture just asked for. Off: at 5000 on the main PC's tour the pool let go of 3829-8416 blocks
        // that later runs read again (4.3-9.8 GB read for 543-2393 taken, against 3.1 GB for 1067 without it)
        static const uint64_t stale = getenv("RX_VK_BC_DISK_POOL_STALE_MS") ? (uint64_t)std::max(0, atoi(getenv("RX_VK_BC_DISK_POOL_STALE_MS"))) : 0;
        while (bcd_pool_bytes + size > bcd_pool_cap() && stale) {
            auto old = bcd_pool.end();
            for (auto it = bcd_pool.begin(); it != bcd_pool.end(); ++it)
                if (now_ms - it->second.tick > stale && (old == bcd_pool.end() || it->second.tick < old->second.tick)) old = it;
            if (old == bcd_pool.end()) break;
            evicted.push_back(old->second), bcd_pool_bytes -= old->second.bytes, bcd_pool.erase(old);
            st_bcd_pool_evicted++;
        }
        if (bcd_pool_bytes + size > bcd_pool_cap()) {
            if (!evicted.empty()) {
                std::lock_guard lk2(bcc_mu);
                for (BcCacheEntry& e : evicted) bcc_dead.push_back(e);
            }
            return 0;
        }
        bcd_pool_bytes += size;   // (held for it while it is read)
    }
    if (!evicted.empty()) {
        std::lock_guard lk(bcc_mu);
        for (BcCacheEntry& e : evicted) bcc_dead.push_back(e);
    }
    BcCacheEntry e;
    e.bytes = size;
    bool ok;
    {
        MemKindScope mem_kind_(MemKind::BcCache);
        ok = create_buffer_cached(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, e.buf, e.alloc, &e.mapped);
    }
    if (ok && !fill((uint8_t*)e.mapped)) destroy_buffer(e.buf, e.alloc), ok = false;
    if (ok) flush_mapped(e.alloc, size);
    std::lock_guard lk(bcd_mu);
    if (!ok) {
        bcd_pool_bytes -= size;
        return -1;
    }
    e.tick = now_ms;   // (when it was read: one not taken within RX_VK_BC_DISK_POOL_MS goes)
    bcd_pool.emplace(key, e);
    st_bcd_pool_peak.store(std::max<int64_t>(st_bcd_pool_peak.load(), (int64_t)bcd_pool_bytes), std::memory_order_relaxed);
    return 1;
}
/// (render thread) the blocks of key from the pool, taken out (the caller lets the buffer go once its copy is done)
BcCacheEntry bcd_take(uint64_t key, uint64_t size) {
    std::lock_guard lk(bcd_mu);
    auto it = bcd_pool.find(key);
    if (it == bcd_pool.end() || it->second.bytes != size) return {};
    BcCacheEntry e = it->second;
    bcd_pool.erase(it);
    bcd_pool_bytes -= e.bytes;
    return e;
}
// (JOBS1) RX_VK_BC_DISK_SYNC=1 / 0 (unset: on for an integrated GPU, off otherwise: a discrete GPU transcodes such a texture in
// milliseconds, and the read on the render thread could add a hitch there), RX_VK_BC_DISK_SYNC_MB=<MB> (16 by default): a texture of that many MB of
// blocks or more, whose whole record of blocks the disk cache has but has not read ahead into its pool, is read from the disk at once
// on the render thread instead of transcoded on the GPU. Anything else takes the old path, unchanged: a texture under the size, a key
// the disk does not have (a cold or missing cache), the disk cache off, a record whose read or hash check fails, a pack rotated during
// the read. The read-ahead pool is not used for it (a full pool, as here, does not stop it: the buffer is its own, let go once the
// GPU has copied it). Why: the laptop (Ryzen 7 5700U, Vega 8): Hyrule Field's two 1365 x 1365 x 90 terrain arrays are uploaded 3 to 7
// times as play begins (the game streams their layers in: each state a key the disk has, none read ahead in time: the pool full), and
// each GPU decode + BC encode of one (56.5 MB of ASTC) kept the GPU busy ~2.8 s: the CPU's reads of GPU results waited for that
// submission and the game froze 8-20 s, or the GPU was reset (VK_ERROR_DEVICE_LOST in 5 of 10 starts). A read of such a record is
// 0.09-0.4 s of the render thread (JOBS1, 10 starts a side: the long frame 1.4-1.8 s against 7.9-20.6 s or a lost device)
bool bcd_sync_wanted(uint64_t size) {
    static const char* const e = getenv("RX_VK_BC_DISK_SYNC");
    static const bool integrated = dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    static const uint64_t min_bytes = bc_disk_sync::min_bytes(getenv("RX_VK_BC_DISK_SYNC_MB"));
    static const bool logged = [] {
        const bool v = bc_disk_sync::on(e, integrated);
        logf("vk: BC disk cache: textures of %llu MB and up read from the disk at once, not transcoded on the GPU: %s", (unsigned long long)(min_bytes >> 20),
             e && *e ? (v ? "on (RX_VK_BC_DISK_SYNC=1)" : "off (RX_VK_BC_DISK_SYNC=0)")
                     : (v ? "on: integrated GPU" : "off: not an integrated GPU, RX_VK_BC_DISK_SYNC=1 turns it on"));
        return true;
    }();
    (void)logged;
    return bc_disk_sync::wanted(e, integrated, size, min_bytes);
}
std::atomic<int64_t> st_bcd_sync_n{0}, st_bcd_sync_fail{0}, st_bcd_sync_bytes{0}, st_bcd_sync_ns{0}, st_bcd_sync_max_ns{0};
/// (JOBS1) the blocks of key read from the disk now into a buffer of their own (the caller lets it go once its copy is done); empty
/// when the disk does not have them or the read failed (a transcode follows, as before)
BcCacheEntry bcd_read_now(uint64_t key, uint64_t size) {
    const auto steady_ns = [] {
        return (int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const int64_t t0 = steady_ns();
    BcCacheEntry e;
    e.bytes = size;
    bool ok;
    {
        MemKindScope mem_kind_(MemKind::BcCache);
        ok = create_buffer_cached(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, e.buf, e.alloc, &e.mapped);
    }
    if (ok && !bcdisk::read_now(key, (uint32_t)size, (uint8_t*)e.mapped)) destroy_buffer(e.buf, e.alloc), ok = false;
    if (ok) flush_mapped(e.alloc, size);
    const int64_t ns = steady_ns() - t0;
    if (!ok) {
        st_bcd_sync_fail.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    const int64_t n = st_bcd_sync_n.fetch_add(1, std::memory_order_relaxed) + 1;
    st_bcd_sync_bytes.fetch_add((int64_t)size, std::memory_order_relaxed), st_bcd_sync_ns.fetch_add(ns, std::memory_order_relaxed);
    if (ns > st_bcd_sync_max_ns.load(std::memory_order_relaxed)) st_bcd_sync_max_ns.store(ns, std::memory_order_relaxed);
    if (n <= 20 || n % 100 == 0)
        logf("vk: BC disk cache: %.1f MB read at once in %.1f ms, not transcoded (%lld so far, %.0f MB, %.0f ms in all, the longest %.1f ms; %lld failed)",
             size / 1048576.0, ns / 1e6, (long long)n, st_bcd_sync_bytes.load() / 1048576.0, st_bcd_sync_ns.load() / 1e6,
             st_bcd_sync_max_ns.load() / 1e6, (long long)st_bcd_sync_fail.load());
    return e;
}
void bcd_hooks() {
    static std::once_flag once;
    std::call_once(once, [] {
        bcdisk::Store& s = bcdisk::store();
        s.have = [](uint64_t k) {
            std::lock_guard lk(bcd_mu);
            return bcd_pool.count(k) != 0;
        };
        s.sink = bcd_sink;
    });
}

/// (texture_frame) the entries let go once the GPU is done with them
void bcc_free_done(uint64_t completed) {
    if (bcd_on()) {   // (TEXCACHE: the blocks the GPU has written go to the disk writer; pool buffers not taken in time go)
        std::vector<BcdPending> ready;
        std::vector<BcCacheEntry> old;
        {
            std::lock_guard lk(bcd_mu);
            for (size_t i = 0; i < bcd_pending.size();) {
                if (bcd_pending[i].e.made_value <= completed) {
                    ready.push_back(bcd_pending[i]);
                    bcd_pending[i] = bcd_pending.back(), bcd_pending.pop_back();
                } else {
                    i++;
                }
            }
            // (TEXCACHE) RX_VK_BC_DISK_POOL_MS=<ms> (60000 by default): blocks read ahead and not taken within it go
            static const uint64_t keep = getenv("RX_VK_BC_DISK_POOL_MS") ? (uint64_t)std::max(1000, atoi(getenv("RX_VK_BC_DISK_POOL_MS"))) : 60000;
            const uint64_t now_ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch()).count();
            if (frame_no % 60 == 0)
                for (auto it = bcd_pool.begin(); it != bcd_pool.end();) {
                    if (now_ms - it->second.tick > keep) {
                        old.push_back(it->second), bcd_pool_bytes -= it->second.bytes, it = bcd_pool.erase(it);
                        st_bcd_pool_dropped++;
                    } else {
                        ++it;
                    }
                }
        }
        for (BcdPending& p : ready) {
            invalidate_mapped(p.e.alloc, p.e.bytes);
            auto pin = p.e.pin;
            bcdisk::submit(p.key, (const uint8_t*)p.e.mapped, (uint32_t)p.e.bytes, [pin] { pin->fetch_sub(1); });
            if (!p.in_ram) old.push_back(p.e);
        }
        if (!old.empty()) {
            std::lock_guard lk(bcc_mu);
            for (BcCacheEntry& e : old) bcc_dead.push_back(e);
        }
    }
    std::lock_guard lk(bcc_mu);
    for (auto it = bcc_dead.begin(); it != bcc_dead.end();) {
        if (it->last_value > completed || (it->pin && it->pin->load() > 0)) { ++it; continue; }
        destroy_buffer(it->buf, it->alloc);
        it = bcc_dead.erase(it);
    }
}

/// ASTC decoded on the GPU (Eden's decoder): the layers dirty overlaps (all of them without dirty), each layer's
/// levels from the first one the image keeps (a texture that leaves out its top levels stages only the tail of
/// every layer's chain: Eden's AssembleInto does the same)
/// (longshot d12ddf69b, Jer9, #1833) Decoded texels per GPU ASTC upload submission (RX_VK_ASTC_CHUNK_MPX, in millions of texels; 16 by
/// default, 0: no split). Kokiri Forest's two 1365 x 1365 x 90 terrain arrays are ~223M decoded texels in ~1,980 dispatches: in one
/// submission they held an integrated GPU past Windows' 2 s TDR (VK_ERROR_DEVICE_LOST). Each chunk is submitted and waited for
/// (upload_chunk_flush) before the next is recorded
uint64_t astc_chunk_texels() {
    static const uint64_t v = []() -> uint64_t {
        constexpr uint64_t kDefault = 16ull * 1000000ull;
        const char* e = getenv("RX_VK_ASTC_CHUNK_MPX");
        if (!e || !*e) return kDefault;
        char* end = nullptr;
        const long long mpx = std::strtoll(e, &end, 10);
        if (end == e || *end != '\0' || mpx < 0) return kDefault;
        if (mpx == 0) return 0;
        const uint64_t u = (uint64_t)mpx;
        return u > UINT64_MAX / 1000000ull ? UINT64_MAX : u * 1000000ull;
    }();
    return v;
}
/// A step of step_texels decoded texels (with a 64K-texel floor, so that hundreds of tiny tail mips do not pack 1,500 dispatches into
/// one trailing chunk): the upload command buffer is flushed first when the step would take it past the chunk. cmd is the buffer in
/// use; it is re-begun in place (the same handle). Nothing is flushed on a buffer that is not a recording's own (a segment's init)
void astc_chunk_step(VkCommandBuffer cmd, uint64_t chunk_texels, uint64_t step_texels) {
    step_texels = std::max<uint64_t>(step_texels, 65536ull);
    if (chunk_texels && up_astc_texels && (step_texels > chunk_texels || up_astc_texels > chunk_texels - step_texels)) {
        if (upload_chunk_flush(cmd)) up_astc_texels = 0;
    }
    up_astc_texels += step_texels;
}

bool upload_astc_gpu(Texture& tex, uint64_t total, const Ranges* dirty) {
    if (tex.type != VK_IMAGE_TYPE_2D || tex.samples != VK_SAMPLE_COUNT_1_BIT || !astc_ready()) return false;
    const uint64_t layer_size = tex.layers > 1 ? tex.L.layer_size : std::max<uint64_t>(tex.L.layer_size, total);
    const uint64_t tail0 = level_geo(tex, 0).offset;
    if (!layer_size || tail0 >= layer_size || (tail0 & 15) || (layer_size & 15)) return false;
    const uint64_t tail = layer_size - tail0;
    std::vector<uint32_t> layers;
    for (uint32_t layer = 0; layer < tex.layers; layer++)
        if (overlaps(dirty, (uint64_t)layer * layer_size + tail0, (uint64_t)(layer + 1) * layer_size)) layers.push_back(layer);
    if (layers.empty()) return true;
    // (a level over the chunk bound takes one layer a dispatch, so a flush can fall between its layers: astc_level_view views one layer)
    const uint64_t chunk_texels = astc_chunk_texels();
    const bool all = layers.size() == tex.layers;
    // (TICK-051) the BC cache: a whole upload of a texture the batched path transcodes, looked up by its bytes
    const uint64_t align0 = std::max<uint64_t>(dev.props.limits.minStorageBufferOffsetAlignment, 4);
    // (TEXCACHE: the disk cache by the same key, RX_VK_BC_DISK)
    const bool disk = bcd_on();
    const bool cache_this = (bcc_cap() || disk) && astc_batch_on() && all && tex.bc && !tex.bc_resized && bc_mode(tex.format) != 3;
    uint64_t cache_key = 0, disk_key = 0;
    std::vector<AstcPiece> pieces;
    if (disk && !cache_this) {
        const int why = !all ? BCD_PART : !tex.bc ? BCD_NOT_BC : tex.bc_resized || bc_mode(tex.format) == 3 ? BCD_BC3 : BCD_OTHER;
        st_bcd_why_n[why].fetch_add(1, std::memory_order_relaxed), st_bcd_why_b[why].fetch_add((int64_t)total, std::memory_order_relaxed);
    }
    const auto key_t0 = std::chrono::steady_clock::now();
    if (cache_this) {
        pieces = astc_pieces(tex, layers, tail, tail0, align0);
        uint64_t h = bcc_fold(bcc_fold(bcc_fold(0x42434361636865ull, (uint64_t)tex.format), (uint64_t)tex.width << 32 | tex.height),
                              (uint64_t)tex.layers << 32 | tex.levels);
        for (const AstcPiece& pc : pieces) {
            h = bcc_fold(h, (uint64_t)pc.level << 32 | pc.layer);
            h = bcc_fold(h, pc.from);
            h = bcc_bytes_hash(h, (const uint8_t*)&pc.pc, sizeof pc.pc);
        }
        std::vector<uint8_t> hs;
        for (size_t k = 0; k < layers.size(); k++) {
            const uint64_t at = (uint64_t)layers[k] * layer_size + tail0;
            if (at >= total) { h = bcc_fold(h, ~0ull); continue; }
            const uint64_t n = std::min(tail, total - at);
            h = bcc_bytes_hash(h, guest_bytes(tex.gpu + at, n, hs), n);
        }
        cache_key = h | 1;
        if (disk) disk_key = cache_key, bcdisk::use(disk_key);   // (TEXCACHE: onto the map's list)
        st_bcd_key_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - key_t0).count(),
                                std::memory_order_relaxed);
        BcCacheEntry hit;
        bool from_disk = false;
        if (!bcc_cap()) {
            cache_key = 0;
        } else {
            std::lock_guard lk(bcc_mu);
            auto it = bcc.find(cache_key);
            if (it != bcc.end() && it->second.bytes == bcc_size(tex, pieces) && it->second.made_value <= completed_value) {
                it->second.tick = ++bcc_tick, it->second.used_ns = bcc_now_ns();
                it->second.last_value = std::max(it->second.last_value, rec_value);
                hit = it->second;
            } else {   // (a transcode follows: of bytes transcoded before, or not)
                if (bcc_seen.size() >= 262144) bcc_seen.clear();
                const bool again = !bcc_seen.insert(cache_key).second;
                if (again) st_bcc_again.fetch_add(1, std::memory_order_relaxed);
                if (bcc_lazy() && !bcc_evicting.load(std::memory_order_relaxed))
                    cache_key = 0, st_bcc_skipped.fetch_add(1, std::memory_order_relaxed);   // (not stored: RX_VK_BC_CACHE_LAZY)
            }
        }
        if (!hit.buf && disk_key) {   // (TEXCACHE: blocks read ahead from the disk, or a read ahead asked for: never a wait)
            const auto t0 = std::chrono::steady_clock::now();
            bcd_hooks();
            const uint64_t size = bcc_size(tex, pieces);
            hit = bcd_take(disk_key, size);
            if (!hit.buf && bcd_sync_wanted(size)) hit = bcd_read_now(disk_key, size);   // (JOBS1: read here, not transcoded)
            if (hit.buf) {
                from_disk = tl_disk_hit = true;
                hit.last_value = rec_value;
                bcdisk::took(disk_key, (uint32_t)size);
            } else {
                bcdisk::probe(disk_key, (uint32_t)size);
            }
            const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            st_bcd_rt_ns.fetch_add(ns, std::memory_order_relaxed);
            if (ns > st_bcd_rt_max_ns.load(std::memory_order_relaxed)) st_bcd_rt_max_ns.store(ns, std::memory_order_relaxed);
        }
        if (hit.buf) {
            VkCommandBuffer cmd = upload_cmd();
            GprofSpan gp_hit(cmd, "astc from the BC cache (copies)");
            gp_hit.bytes = hit.bytes;
            const uint64_t bb = bc_mode(tex.format) == 1 ? 8 : 16;
            std::vector<VkBufferImageCopy> regions;
            uint64_t at = 0;
            for (const AstcPiece& pc : pieces) {
                regions.push_back(VkBufferImageCopy{at, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, pc.level, pc.layer, 1}, {0, 0, 0}, {pc.iw, pc.ih, 1}});
                at += (uint64_t)((pc.iw + 3) / 4) * ((pc.ih + 3) / 4) * bb;
            }
            full_barrier(cmd);
            vkCmdCopyBufferToImage(cmd, hit.buf, tex.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)regions.size(), regions.data());
            full_barrier(cmd);
            if (from_disk) {   // (its buffer goes once the GPU has copied it)
                std::lock_guard lk(bcc_mu);
                bcc_dead.push_back(hit);
            } else {
                st_bcc_hits.fetch_add(1, std::memory_order_relaxed);
                st_bcc_hit_bytes.fetch_add((int64_t)hit.bytes, std::memory_order_relaxed);
            }
            return true;
        }
    }
    const Staging s = staging(tail * layers.size(), std::max<uint64_t>(256, dev.props.limits.minStorageBufferOffsetAlignment));
    if (!s.buffer) return false;
    std::vector<uint8_t> scratch;
    // (TICK-031: a texture kept as BC1 whose new blocks have alpha is made again as BC7. Read from the source: the staging
    // memory may be write-combined (VRAM behind the BAR), where reading 561 KB back took 40 ms.
    // Sacrappy's PR 168 review: the same rule as create() - the endpoint rule of astc_block_kind.h, not the alpha-mode
    // rule. An RGBA-mode block whose alpha endpoints are all 255 is opaque to create() and alpha to the mode rule, and
    // the two disagreed at every upload: made again, made again, across runs too, each with a full re-upload)
    const bool check_alpha = tex.bc && !tex.remake && (half_byte_bc(tex.format) || is_bc5(tex));   // (BC5: any block not gray)
    bool alpha = false;
    for (size_t k = 0; k < layers.size(); k++) {
        const uint64_t at = (uint64_t)layers[k] * layer_size + tail0;
        // (longshot 7daafa7a, #1553; RX_VK_ASTC_ZERO_FILL=0: left as it is) The staging memory is reused: what lies beyond the
        // storage's end (a layer wholly past it, or the rest of the last one) is decoded all the same, and was whatever an earlier
        // upload had left there. Now zero
        static const bool zero_fill = !getenv("RX_VK_ASTC_ZERO_FILL") || atoi(getenv("RX_VK_ASTC_ZERO_FILL")) != 0;
        if (at >= total) {
            if (zero_fill) std::memset(s.data + k * tail, 0, tail);
            continue;
        }
        const uint64_t n = std::min(tail, total - at);
        const uint8_t* src = guest_bytes(tex.gpu + at, n, scratch);
        if (check_alpha && !alpha) {
            bool any = false;
            const uint32_t want = is_bc5(tex) ? kAstcGray : kAstcOpaque;
            // (Sacrappy's PR 168 review, then measured: the scan read the whole tail of every dirty layer on every upload,
            // and the suite's Zora replay was 0.03 ms a frame worse with BC5 kept where main kept BC7 - the 233 gray
            // textures main never scanned. The rest of a dirty layer's tail was seen whole at create() or at the last
            // upload that wrote it and has not been written since, so its blocks are still those kinds (storage_kinds
            // says the same of an upload's `written`): only the written 16-byte spans are read again, a whole tail
            // where the upload's dirty ranges are not known)
            uint32_t got = want;
            if (!dirty || dirty->empty()) {
                got = astc_block_kinds::blocks_kinds(src, n, (uint32_t)tex.block_w, (uint32_t)tex.block_h, want, any);
            } else {
                for (const auto& r : *dirty) {
                    const uint64_t a = std::max<uint64_t>(r.first, at) & ~15ull,
                                  b = std::min<uint64_t>((r.second + 15ull) & ~15ull, at + n);
                    if (a < b)
                        got &= astc_block_kinds::blocks_kinds(src + (a - at), b - a, (uint32_t)tex.block_w,
                                                              (uint32_t)tex.block_h, got, any);
                    if (!got) break;
                }
            }
            alpha = any && !(got & want);   // (blocks seen, and not every one of them of the kind the texture was kept as)
        }
        std::memcpy(s.data + k * tail, src, n);
        if (zero_fill && n < tail) std::memset(s.data + k * tail + n, 0, tail - n);
    }
    const uint64_t staged = tail * layers.size();
    flush_mapped_range(s.allocation, s.offset, staged);   // (encoded blocks read by the GPU decoder, not necessarily coherent)
    st_bytes += (int64_t)staged;
    if (check_alpha) {
        if (alpha) {
            tex.remake = true;
            remake_pending++;
            // (Sacrappy's PR 168 review: write the upload's verdict back. The storage is no longer all of the kind this
            // texture was kept as: clear that kind from its memo entry, leaving what else is known of it, so the next
            // create() reads the corrected kind and does not pick this format again - the remake happens once, not with
            // every upload and across runs. The kinds file is keyed by the content's hash: the storage's bytes changed,
            // so its old entry no longer matches them, and the next whole read finds the corrected kinds and writes
            // them; an entry whose bytes come back is right again, so none is ever wrong.)
            {
                std::lock_guard lk(kinds_memo_mu);
                const uint64_t key = tex.gpu * 0x9E3779B97F4A7C15ull ^ tex.guest_size * 0xC2B2AE3D27D4EB4Full
                                   ^ ((uint64_t)tex.block_w << 56) ^ ((uint64_t)tex.block_h << 48);
                const auto it = kinds_memo.find(key);
                const uint32_t prev = it != kinds_memo.end() ? it->second.kinds : 0u;
                const uint32_t asked_prev = it != kinds_memo.end() ? it->second.asked : 0u;
                const uint32_t flagged = is_bc5(tex) ? kAstcGray : kAstcOpaque;
                kinds_memo[key] = {(uint8_t)(prev & ~flagged), (uint8_t)(asked_prev | kAstcOpaque | kAstcGray),
                                   memory_generation()};
            }
            static int logged;
            if (logged++ < 20)
                logf("vk: ASTC texture %#llx %ux%u x%u kept as %s: an upload brought %s; made again as BC7, its kind "
                     "corrected in the memo (%d so far)",
                     (unsigned long long)tex.gpu, tex.width, tex.height, tex.layers,
                     is_bc5(tex) ? "BC5" : "BC1", is_bc5(tex) ? "a block not gray" : "a block not opaque",
                     (int)st_bc_remake.load(std::memory_order_relaxed));
        }
    }
    VkCommandBuffer cmd = upload_cmd();
    GprofSpan gp_astc(cmd, "astc transcode (decode, BC encode, copies)");   // (TICK-051, RX_VK_PASS_TIMING: the whole of it, one span)
    gp_astc.bytes = staged;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_pipe);
    const uint64_t align = std::max<uint64_t>(dev.props.limits.minStorageBufferOffsetAlignment, 4);
    if (tex.bc) {   // (decoded into the scratch a run of consecutive layers at a time, re-encoded, copied in)
        if (!bc_scratch_layout(cmd, tex.bc_resized)) return false;
        if (astc_batch_on() && !tex.bc_resized && bc_mode(tex.format) != 3 && bc_layers() == kBcLayers && bc_layer_views[kBcLayers - 1]) {
            if (pieces.empty()) pieces = astc_pieces(tex, layers, tail, tail0, align);
            BcCacheEntry entry;   // (TICK-051: a whole one with no alpha found for a BC1 image: its blocks kept)
            // (TEXCACHE: and written to disk when it is not there, the writer's backlog bounded: bcdisk::wants reserves room)
            const uint64_t entry_bytes = bcc_size(tex, pieces);
            const bool to_disk = disk_key && !alpha && bcdisk::wants(disk_key, (uint32_t)entry_bytes);
            if ((cache_key || to_disk) && !alpha) {
                entry.bytes = entry_bytes;
                MemKindScope mem_kind_(MemKind::BcCache);
                if (!create_buffer_cached(entry.bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, entry.buf,
                                          entry.alloc, to_disk ? &entry.mapped : nullptr))
                    entry = BcCacheEntry{};
            }
            if (to_disk && !entry.buf) bcdisk::unreserve(disk_key, (uint32_t)entry_bytes);
            astc_bc_batched(cmd, tex, pieces, staged, s, entry.buf ? &entry : nullptr);
            if (entry.buf) {
                entry.last_value = entry.made_value = rec_value;
                if (to_disk) entry.pin = std::make_shared<std::atomic<int>>(1);
                bool kept = false;
                {
                    std::lock_guard lk(bcc_mu);
                    entry.tick = ++bcc_tick, entry.used_ns = bcc_now_ns();
                    if (cache_key) {
                        auto [it, fresh] = bcc.emplace(cache_key, entry);
                        if (fresh) {
                            kept = true;
                            bcc_bytes += entry.bytes;
                            st_bcc_stores.fetch_add(1, std::memory_order_relaxed);
                            bcc_trim_locked();
                        }
                    }
                    if (!kept && !to_disk) bcc_dead.push_back(entry);   // (another thread's of the same bytes meanwhile: one kept)
                }
                if (to_disk) {
                    std::lock_guard lk(bcd_mu);
                    bcd_pending.push_back({disk_key, entry, kept});
                }
            }
            st_astc++;
            astc_trace_note(tex);
            return true;
        }
        for (uint32_t level = 0; level < tex.levels; level++) {
            const LevelGeo g = level_geo(tex, level);
            const uint64_t off = g.offset - tail0;
            if (g.offset < tail0 || off >= tail || (off % align)) continue;
            const uint32_t iw = std::max(1u, tex.width >> level), ih = std::max(1u, tex.height >> level);
            // (hookshot-amd: a resized BC3 image: the level decodes at the game's size, g.w x g.h, and is encoded at iw x ih)
            AstcPush pc{};
            pc.block_dims[0] = (uint32_t)tex.block_w, pc.block_dims[1] = (uint32_t)tex.block_h;
            pc.layer_stride = (uint32_t)tail;
            const uint32_t gobs_x = (g.tw * 16 + 63) >> 6; pc.blocks_x = astc_blocks_limit(g.tw), pc.blocks_y = astc_blocks_limit(g.th);
            pc.x_shift = 9 + g.tile_h + g.tile_d;
            pc.block_size = gobs_x << pc.x_shift;
            pc.block_height = g.tile_h;
            pc.block_height_mask = (1u << g.tile_h) - 1;
            pc.native_tiling = 1;
            // (a level the small scratch holds: bc_small_layers() layers a run through it; a resized one has its own scratch)
            const bool small = bc_small && !tex.bc_resized && g.w <= kBcSmallDim && g.h <= kBcSmallDim;
            for (size_t k0 = 0; k0 < layers.size();) {
                size_t k1 = k0 + 1;
                // (one layer a run: with runs of up to kBcLayers, an array's layers past the run's first came out wrong in the
                // smaller levels, and Hyrule Field's ground, which samples the terrain's material arrays (1365 x 1365 x 90, ASTC
                // 8x8) at those levels from a distance, had its tiles outlined in dark lines (RX 6600: none with one layer a run,
                // nor with the arrays kept as RGBA8). RX_VK_BC_LAYERS=<n>: up to n a run)
                static const uint32_t run = getenv("RX_VK_BC_LAYERS") ? std::clamp<uint32_t>((uint32_t)atoi(getenv("RX_VK_BC_LAYERS")), 1u, kBcLayers) : 1u;
                const uint32_t most = small ? bc_small_layers() : std::min(run, bc_layers());
                while (k1 < layers.size() && k1 - k0 < most && layers[k1] == layers[k1 - 1] + 1) k1++;
                const uint32_t n = (uint32_t)(k1 - k0);
                astc_chunk_step(cmd, chunk_texels, (uint64_t)g.w * g.h * n);
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_pipe);
                const uint64_t from = k0 * tail + off;
                VkDescriptorBufferInfo bi{s.buffer, s.offset + from, staged - from};
                VkDescriptorImageInfo ii{VK_NULL_HANDLE, small ? bc_small_view : bc_scratch_view, VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
                w[0].dstBinding = 0, w[0].descriptorCount = 1, w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                w[0].pBufferInfo = &bi;
                w[1].dstBinding = 1, w[1].descriptorCount = 1, w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                w[1].pImageInfo = &ii;
                vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_layout, 0, 2, w);
                vkCmdPushConstants(cmd, astc_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
                vkCmdDispatch(cmd, (g.tw + 7) / 8, (g.th + 7) / 8, n);
                if (tex.bc_resized)
                    bc_encode_resized(cmd, g.w, g.h, iw, ih, n, tex, level, layers[k0]);
                else
                    bc_encode_into(cmd, iw, ih, n, tex, level, layers[k0], 0, 0, small ? bc_small_view : VK_NULL_HANDLE);
                k0 = k1;
            }
        }
        // (TEXCACHE) one layer a run (cards under 8 GB: bc_layers() 1, so not the batched path above, the PC 3050 and the
        // integrated GPUs): the blocks are copied back out of the image for the disk writer, the regions a hit copies in
        if (disk_key && !alpha && !pieces.empty()) {
            const uint64_t entry_bytes = bcc_size(tex, pieces);
            if (bcdisk::wants(disk_key, (uint32_t)entry_bytes)) {
                BcCacheEntry entry;
                entry.bytes = entry_bytes;
                bool ok;
                {
                    MemKindScope mem_kind_(MemKind::BcCache);
                    ok = create_buffer_cached(entry.bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, entry.buf, entry.alloc, &entry.mapped);
                }
                if (!ok) {
                    bcdisk::unreserve(disk_key, (uint32_t)entry_bytes);
                } else {
                    const uint64_t bb = bc_mode(tex.format) == 1 ? 8 : 16;
                    std::vector<VkBufferImageCopy> regions;
                    uint64_t at = 0;
                    for (const AstcPiece& pc : pieces) {
                        regions.push_back(VkBufferImageCopy{at, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, pc.level, pc.layer, 1}, {0, 0, 0}, {pc.iw, pc.ih, 1}});
                        at += (uint64_t)((pc.iw + 3) / 4) * ((pc.ih + 3) / 4) * bb;
                    }
                    full_barrier(cmd);
                    vkCmdCopyImageToBuffer(cmd, tex.image, VK_IMAGE_LAYOUT_GENERAL, entry.buf, (uint32_t)regions.size(), regions.data());
                    full_barrier(cmd);
                    entry.last_value = entry.made_value = rec_value;
                    entry.pin = std::make_shared<std::atomic<int>>(1);
                    std::lock_guard lk(bcd_mu);
                    bcd_pending.push_back({disk_key, entry, false});
                }
            }
        }
        st_astc++;
        astc_trace_note(tex);
        return true;
    }
    for (uint32_t level = 0; level < tex.levels; level++) {
        const LevelGeo g = level_geo(tex, level);
        const uint64_t off = g.offset - tail0;
        if (g.offset < tail0 || off >= tail || (off % align)) continue;
        AstcPush pc{};
        pc.block_dims[0] = (uint32_t)tex.block_w, pc.block_dims[1] = (uint32_t)tex.block_h;
        pc.layer_stride = (uint32_t)tail;
        const uint32_t gobs_x = (g.tw * 16 + 63) >> 6; pc.blocks_x = astc_blocks_limit(g.tw), pc.blocks_y = astc_blocks_limit(g.th);
        pc.x_shift = 9 + g.tile_h + g.tile_d;
        pc.block_size = gobs_x << pc.x_shift;
        pc.block_height = g.tile_h;
        pc.block_height_mask = (1u << g.tile_h) - 1;
        pc.native_tiling = 1;
        const bool all_lv = all && (!chunk_texels || (uint64_t)g.w * g.h * tex.layers <= chunk_texels);
        for (size_t k = 0; k < (all_lv ? 1 : layers.size()); k++) {
            const VkImageView view = astc_level_view(&tex, level, all_lv ? ~0u : layers[k]);
            if (!view) return false;
            astc_chunk_step(cmd, chunk_texels, (uint64_t)g.w * g.h * (all_lv ? tex.layers : 1));
            // (a chunk's flush ends the command buffer and begins it again in place: the pipeline bound before is gone, and a dispatch
            // with none bound made the NVIDIA driver read a null pipeline, 0xc0000005 at nvoglv64 +0xe1c65e, in the quest tab of the pause menu)
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_pipe);
            const uint64_t from = (all_lv ? 0 : k * tail) + off;
            VkDescriptorBufferInfo bi{s.buffer, s.offset + from, staged - from};
            VkDescriptorImageInfo ii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
            w[0].dstBinding = 0, w[0].descriptorCount = 1, w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w[0].pBufferInfo = &bi;
            w[1].dstBinding = 1, w[1].descriptorCount = 1, w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w[1].pImageInfo = &ii;
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_layout, 0, 2, w);
            vkCmdPushConstants(cmd, astc_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
            vkCmdDispatch(cmd, (g.tw + 7) / 8, (g.th + 7) / 8, all_lv ? tex.layers : 1);
        }
    }
    st_astc++;
    astc_trace_note(tex);
    return true;
}

std::vector<AstcPiece> astc_pieces(const Texture& tex, const std::vector<uint32_t>& layers, uint64_t tail, uint64_t tail0,
                                   uint64_t align) {
    std::vector<AstcPiece> pieces;
    for (uint32_t level = 0; level < tex.levels; level++) {
        const LevelGeo g = level_geo(tex, level);
        const uint64_t off = g.offset - tail0;
        if (g.offset < tail0 || off >= tail || (off % align)) continue;
        AstcPiece pc0{};
        pc0.level = level;
        pc0.iw = std::max(1u, tex.width >> level), pc0.ih = std::max(1u, tex.height >> level);
        AstcPush& pc = pc0.pc;
        pc.block_dims[0] = (uint32_t)tex.block_w, pc.block_dims[1] = (uint32_t)tex.block_h;
        pc.layer_stride = (uint32_t)tail;
        const uint32_t gobs_x = (g.tw * 16 + 63) >> 6; pc.blocks_x = astc_blocks_limit(g.tw), pc.blocks_y = astc_blocks_limit(g.th);
        pc.x_shift = 9 + g.tile_h + g.tile_d;
        pc.block_size = gobs_x << pc.x_shift;
        pc.block_height = g.tile_h;
        pc.block_height_mask = (1u << g.tile_h) - 1;
        pc.native_tiling = 1;
        pc0.gx = (g.tw + 7) / 8, pc0.gy = (g.th + 7) / 8;
        for (size_t k = 0; k < layers.size(); k++) {
            AstcPiece p = pc0;
            p.layer = layers[k];
            p.from = k * tail + off;
            pieces.push_back(p);
        }
    }
    return pieces;
}

void astc_bc_batched(VkCommandBuffer cmd, Texture& tex, const std::vector<AstcPiece>& pieces, uint64_t staged, const Staging& s,
                     BcCacheEntry* store) {
    const uint32_t mode = bc_mode(tex.format);
    const uint64_t block_bytes = mode == 1 ? 8 : 16;
    const uint64_t out_cap = (uint64_t)(kBcDim / 4) * (kBcDim / 4) * kBcLayers * 16;
    uint64_t stored = 0;   // (TICK-051: where the group's blocks go in the cache entry)
    for (size_t i0 = 0; i0 < pieces.size();) {
        // (a group: up to kBcLayers pieces whose blocks fit the encoder's buffer together)
        size_t i1 = i0;
        uint64_t used = 0;
        while (i1 < pieces.size() && i1 - i0 < kBcLayers) {
            const uint64_t b = (uint64_t)((pieces[i1].iw + 3) / 4) * ((pieces[i1].ih + 3) / 4) * block_bytes;
            if (i1 > i0 && used + b > out_cap) break;
            used += b, i1++;
        }
        {   // (longshot d12ddf69b: a group's decodes, re-encodes and copies are one step of the chunk)
            uint64_t group_texels = 0;
            for (size_t i = i0; i < i1; i++) group_texels += (uint64_t)pieces[i].iw * pieces[i].ih;
            astc_chunk_step(cmd, astc_chunk_texels(), group_texels);
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_pipe);
        for (size_t i = i0; i < i1; i++) {
            const AstcPiece& p = pieces[i];
            VkDescriptorBufferInfo bi{s.buffer, s.offset + p.from, staged - p.from};
            VkDescriptorImageInfo ii{VK_NULL_HANDLE, bc_layer_views[i - i0], VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
            w[0].dstBinding = 0, w[0].descriptorCount = 1, w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w[0].pBufferInfo = &bi;
            w[1].dstBinding = 1, w[1].descriptorCount = 1, w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w[1].pImageInfo = &ii;
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_layout, 0, 2, w);
            vkCmdPushConstants(cmd, astc_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p.pc, &p.pc);
            vkCmdDispatch(cmd, p.gx, p.gy, 1);
        }
        full_barrier(cmd);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bc17_pipe);
        descriptors_disturbed();
        std::vector<VkDeviceSize> at(i1 - i0);
        uint64_t blocks = 0;
        for (size_t i = i0; i < i1; i++) {
            const AstcPiece& p = pieces[i];
            VkDescriptorImageInfo ii{VK_NULL_HANDLE, bc_layer_views[i - i0], VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo bi{bc_out, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet wr[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
            wr[0].dstBinding = 0, wr[0].descriptorCount = 1, wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr[0].pImageInfo = &ii;
            wr[1].dstBinding = 1, wr[1].descriptorCount = 1, wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wr[1].pBufferInfo = &bi;
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bc_layout, 0, 2, wr);
            const BcPush pc{(p.iw + 3) / 4, (p.ih + 3) / 4, p.iw, p.ih, mode, (uint32_t)blocks};
            vkCmdPushConstants(cmd, bc_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
            vkCmdDispatch(cmd, (pc.blocks_x + 7) / 8, (pc.blocks_y + 7) / 8, 1);
            at[i - i0] = blocks * block_bytes;
            blocks += (uint64_t)pc.blocks_x * pc.blocks_y;
        }
        full_barrier(cmd);
        for (size_t i = i0; i < i1; i++) {
            const AstcPiece& p = pieces[i];
            const VkBufferImageCopy c{at[i - i0], 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, p.level, p.layer, 1}, {0, 0, 0}, {p.iw, p.ih, 1}};
            vkCmdCopyBufferToImage(cmd, bc_out, tex.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        }
        if (store && blocks) {   // (TICK-051: and into the cache entry, in the pieces' order)
            const VkBufferCopy bcp{0, stored, blocks * block_bytes};
            vkCmdCopyBuffer(cmd, bc_out, store->buf, 1, &bcp);
            stored += blocks * block_bytes;
        }
        full_barrier(cmd);   // (the scratch and the buffer are the next group's)
        i0 = i1;
    }
}

// ---- big block-linear textures unswizzled on the GPU (Eden's block_linear_unswizzle_2d.comp, GPL, with the Switch
// 2 tiling): the shader reads the storage where it is, in its imported pool, and writes the image. The course maps
// the title loads at each scene change (six of 349 MB) were copied into staging and unswizzled on the CPU: ~200 ms
// of the replay thread. RX_VK_GPU_UNSWIZZLE=0: on the CPU. ----
struct UnswizzlePush {
    uint32_t origin[3], pad0;
    int32_t destination[3];
    uint32_t bytes_per_block_log2, layer_stride, block_size, x_shift, block_height, block_height_mask, native_tiling;
};
VkDescriptorSetLayout unsw_set = VK_NULL_HANDLE;
VkPipelineLayout unsw_layout = VK_NULL_HANDLE;
VkPipeline unsw_pipe = VK_NULL_HANDLE;
bool unswizzle_ready() {
    static int state = 0;
    if (state) return state > 0;
    state = -1;
    if (!dev.push_descriptor || !vkCmdPushDescriptorSetKHR) return false;
    if (getenv("RX_VK_GPU_UNSWIZZLE") && !atoi(getenv("RX_VK_GPU_UNSWIZZLE"))) return false;
    const VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    li.bindingCount = 2;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev.device, &li, nullptr, &unsw_set) != VK_SUCCESS) return false;
    const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(UnswizzlePush)};
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &unsw_set;
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(dev.device, &pi, nullptr, &unsw_layout) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof BLOCK_LINEAR_UNSWIZZLE_2D_COMP_SPV;
    mi.pCode = BLOCK_LINEAR_UNSWIZZLE_2D_COMP_SPV;
    VkShaderModule m = VK_NULL_HANDLE;
    IntelDriverGate gate;
    if (extern_guarded_shader_module(&mi, &m) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.layout = unsw_layout;
    const VkResult r = extern_guarded_compute(VK_NULL_HANDLE, &ci, &unsw_pipe);
    vkDestroyShaderModule(dev.device, m, nullptr);
    if (r != VK_SUCCESS) return false;
    state = 1;
    logf("vk: big block-linear textures are unswizzled on the GPU from their pools (RX_VK_GPU_UNSWIZZLE=0: the CPU)");
    return true;
}

/// The whole texture (every level and layer dirty overlaps) unswizzled on the GPU; false: not a texture for it
bool upload_unswizzle_gpu(Texture& tex, uint64_t total, const Ranges* dirty) {
    if (tex.type != VK_IMAGE_TYPE_2D || tex.astc || tex.bc || !(tex.usage & VK_IMAGE_USAGE_STORAGE_BIT) ||
        is_bc(tex.format) || is_astc(tex.format) || is_depth_format(tex.format) || nvn_tex_is_linear(&tex.d))
        return false;
    if (total < (8u << 20) || tex.block_w != 1 || tex.block_h != 1) return false;
    int widen_from = 0;
    widened(tex.d.format ? vk_format(tex.nvn_format).format : tex.format, &widen_from);
    if (widen_from) return false;
    VkFormat vf;
    switch (tex.bpb) {
    case 1: vf = VK_FORMAT_R8_UINT; break;
    case 2: vf = VK_FORMAT_R16_UINT; break;
    case 4: vf = VK_FORMAT_R32_UINT; break;
    case 8: vf = VK_FORMAT_R32G32_UINT; break;
    case 16: vf = VK_FORMAT_R32G32B32A32_UINT; break;
    default: return false;
    }
    if (!unswizzle_ready()) return false;
    // (longshot de091ae29, RX_VK_UNSWIZZLE_IMPORT_MB) Below RX_VK_UNSWIZZLE_IMPORT_MB (64 unless set; 0: always), a texture
    // whose pool is not imported yet goes the CPU's way: gpu_buffer would import it first, which took 15-26 ms for 12-21 MB
    // terrain arrays at area loads (the driver locks the pages), where the CPU unswizzles them in about 2 ms
    static const uint64_t import_below = [] {
        const char* e = getenv("RX_VK_UNSWIZZLE_IMPORT_MB");
        return (uint64_t)(e ? std::max(0, atoi(e)) : 64) << 20;
    }();
    if (total < import_below && tex.gpu < (1ull << 40) && !memory_guest_imported(tex.gpu, tex.gpu + total)) {
        static std::atomic<int> logged{0};
        if (logged++ < 20)
            logf("vk: unswizzle on the CPU, pool not imported: %ux%u x%u NVN %#x, %.1f MB", tex.width, tex.height, tex.layers,
                 tex.nvn_format, total / 1048576.0);
        return false;
    }
    const BufferRef src = gpu_buffer(tex.gpu, total, kGpuBufferUnswizzle);
    const uint64_t align = std::max<uint64_t>(dev.props.limits.minStorageBufferOffsetAlignment, 16);
    if (!src || (src.offset % align)) return false;
    st_import_unswizzle_bytes.fetch_add((int64_t)total, std::memory_order_relaxed);   // (TICK-019: read in guest memory; an upper bound)
    for (uint32_t level = 0; level < tex.levels; level++) {   // (every level must be possible before any is done)
        const LevelGeo g = level_geo(tex, level);
        if (g.td != 1 || g.tile_d || (g.offset % align) || g.offset >= total) return false;
        // (the shader reads whole GOB-block rows: a level whose last one runs past the storage, which the CPU path
        // reads from a zero-padded copy, would read past the pool and fault the device)
        if (g.offset + (uint64_t)(tex.layers - 1) * tex.L.layer_size + g.swizzled > total) return false;
    }
    VkCommandBuffer cmd = upload_cmd();
    full_barrier(cmd);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, unsw_pipe);
    for (uint32_t level = 0; level < tex.levels; level++) {
        const LevelGeo g = level_geo(tex, level);
        bool any = false;
        for (uint32_t layer = 0; layer < tex.layers && !any; layer++)
            any = overlaps(dirty, g.offset + (uint64_t)layer * tex.L.layer_size,
                           g.offset + (uint64_t)layer * tex.L.layer_size + g.swizzled);
        if (!any) continue;
        const uint64_t key = mix(0x5B1Cu, mix(level, (uint64_t)vf));
        VkImageView view;
        if (auto it = tex.views.find(key); it != tex.views.end()) view = it->second;
        else view = tex.views[key] = make_view(&tex, VK_IMAGE_VIEW_TYPE_2D_ARRAY, vf, VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0,
                                               tex.layers, {}, VK_IMAGE_USAGE_STORAGE_BIT);
        if (!view) return false;
        UnswizzlePush pc{};
        pc.bytes_per_block_log2 = (uint32_t)std::countr_zero((uint32_t)tex.bpb);
        pc.layer_stride = (uint32_t)tex.L.layer_size;
        const uint32_t gobs_x = (uint32_t)(((uint64_t)g.tw * tex.bpb + 63) >> 6);
        pc.x_shift = 9 + g.tile_h;
        pc.block_size = gobs_x << pc.x_shift;
        pc.block_height = g.tile_h;
        pc.block_height_mask = (1u << g.tile_h) - 1;
        pc.native_tiling = 1;
        VkDescriptorBufferInfo bi{src.buffer, src.offset + g.offset, total - g.offset};
        VkDescriptorImageInfo ii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        w[0].dstBinding = 0, w[0].descriptorCount = 1, w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[0].pBufferInfo = &bi;
        w[1].dstBinding = 1, w[1].descriptorCount = 1, w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[1].pImageInfo = &ii;
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, unsw_layout, 0, 2, w);
        vkCmdPushConstants(cmd, unsw_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
        checkpoint_mark(cmd, tex.gpu, 'g');
        vkCmdDispatch(cmd, (g.tw + 31) / 32, (g.th + 31) / 32, tex.layers);
        st_bytes += (int64_t)g.swizzled * tex.layers;
    }
    full_barrier(cmd);
    descriptors_disturbed();
    return true;
}

/// The texture from guest memory into its image: all of it, or (dirty) the layers, levels and block rows the CPU
/// wrote. Block-linear levels are rows of blocks a GOB-block high, each self-contained: a written page re-uploads
/// the block rows it falls in.
uint64_t st_made;          // (textures made)
int64_t st_unswizzle_bytes, st_unswizzle_ns;   // (the CPU's unswizzling)
std::map<uint64_t, std::pair<uint64_t, uint32_t>> gpu_owned;   // GPU address -> (end, memory generation then)
thread_local uint64_t tl_watch_prog;
/// (RX_VK_VERIFY_DIM=WxH: the guest memory of textures that size, hashed when uploaded and every 300 frames: a change
/// the write tracking did not report is logged as a missed write)
std::pair<uint32_t, uint32_t> verify_dim() {
    static const std::pair<uint32_t, uint32_t> d = [] {
        unsigned w = 0, h = 0;
        if (const char* e = getenv("RX_VK_VERIFY_DIM")) sscanf(e, "%ux%u", &w, &h);
        return std::pair<uint32_t, uint32_t>{w, h};
    }();
    return d;
}
std::unordered_map<uint32_t, std::vector<uint8_t>> verify_snap;   // (each verified texture's memory when uploaded)
uint64_t guest_hash(const Texture& tex, bool snapshot = false) {
    std::vector<uint8_t> b(tex.guest_size);
    if (!host->gpu_read(tex.gpu, b.data(), b.size())) return 0;
    uint64_t h = 1469598103934665603ull;
    for (uint8_t c : b) h = (h ^ c) * 1099511628211ull;
    if (snapshot) verify_snap[tex.id] = std::move(b);
    return h;
}
/// (a missed write: which 4 KB pages changed since the upload, and the CPU's next writes to them watched)
void verify_report(const Texture& tex) {
    const auto it = verify_snap.find(tex.id);
    if (it == verify_snap.end()) return;
    std::vector<uint8_t> now(tex.guest_size);
    if (!host->gpu_read(tex.gpu, now.data(), now.size())) return;
    std::string runs;
    int nruns = 0, watched = 0;
    uint64_t changed = 0;
    for (uint64_t off = 0; off < tex.guest_size; off += 4096) {
        const uint64_t n = std::min<uint64_t>(4096, tex.guest_size - off);
        if (!std::memcmp(now.data() + off, it->second.data() + off, n)) continue;
        changed++;
        if (nruns < 12) {
            char b[48];
            snprintf(b, sizeof b, " +%#llx", (unsigned long long)off);
            runs += b, nruns++;
        }
        static int watches;
        if (host->watch_guest_writes && watches < 4 && watched < 2) {
            const uint64_t g = host->gpu_guest(tex.gpu + off);
            if (g) host->watch_guest_writes(g, 4096), watches++, watched++;
        }
    }
    logf("vk: verify: texture %#llx: %llu pages changed since the upload:%s%s", (unsigned long long)tex.gpu,
         (unsigned long long)changed, runs.c_str(), watched ? " (the next CPU writes to two of them watched)" : "");
    {   // (the first changed page as the write tracking has it: ever written, written since the upload, and when)
        for (uint64_t off = 0; off < tex.guest_size; off += 4096) {
            const uint64_t n = std::min<uint64_t>(4096, tex.guest_size - off);
            if (!std::memcmp(now.data() + off, it->second.data() + off, n)) continue;
            const uint64_t g = host->gpu_guest(tex.gpu + off);
            std::vector<std::pair<uint64_t, uint64_t>> ever, since;
            memory_written_runs(g, 4096, 0, ever);
            memory_written_runs(g, 4096, tex.upload_gen, since);
            logf("vk: verify: its page +%#llx (guest %#llx): stamped ever %d, since the upload (gen %u) %d; generation now %u",
                 (unsigned long long)off, (unsigned long long)g, (int)!ever.empty(), tex.upload_gen, (int)!since.empty(),
                 memory_generation());
            break;
        }
    }
    it->second = std::move(now);
}   // (the draw or dispatch the replay is at, for watch_tex)
/// (RX_VK_WATCH_TEX=addr[,addr...]: what happens to the textures over those GPU addresses, 600 lines)
void watch_tex(const Texture* tex, const char* what) {
    static std::vector<uint64_t> addrs = [] {
        std::vector<uint64_t> v;
        if (const char* e = getenv("RX_VK_WATCH_TEX"))
            for (const char* p = e; *p;) {
                char* end;
                const uint64_t a = strtoull(p, &end, 16);
                if (end == p) break;
                v.push_back(a);
                p = *end ? end + 1 : end;
            }
        return v;
    }();
    static const std::pair<uint32_t, uint32_t> dim = [] {
        unsigned w = 0, h = 0;
        if (const char* e = getenv("RX_VK_WATCH_DIM")) sscanf(e, "%ux%u", &w, &h);
        return std::pair<uint32_t, uint32_t>{w, h};
    }();
    static const std::pair<uint64_t, uint64_t> range = [] {   // (RX_VK_WATCH_RANGE=<lo>:<hi>: textures overlapping it)
        unsigned long long a = 0, b = 0;
        if (const char* e = getenv("RX_VK_WATCH_RANGE")) sscanf(e, "%llx:%llx", &a, &b);
        return std::pair<uint64_t, uint64_t>{a, b};
    }();
    if (tex && range.second && tex->gpu < range.second && tex->gpu + std::max<uint64_t>(tex->guest_size, 1) > range.first) {
        static int rlogged;
        if (rlogged++ < 600)
            logf("vk: watch range frame %llu prog %016llx %s #%u %#llx %ux%ux%u x%u levels %u NVN %#x target %d size %llu%s%s",
                 (unsigned long long)frame_no, (unsigned long long)tl_watch_prog, what, tex->id, (unsigned long long)tex->gpu,
                 tex->width, tex->height, tex->depth, tex->layers, tex->levels, tex->nvn_format, tex->d.target,
                 (unsigned long long)tex->guest_size, tex->gpu_written ? " rendered" : "", tex->uploaded ? " uploaded" : "");
    }
    if ((addrs.empty() && !dim.first) || !tex) return;
    {   // (RX_VK_DUMP_ON_WATCH=<frames>: a watched texture made after boot dumps the frames after it, once)
        static const int on_watch = getenv("RX_VK_DUMP_ON_WATCH") ? atoi(getenv("RX_VK_DUMP_ON_WATCH")) : 0;
        static bool requested = false;
        if (on_watch && !requested && frame_no > 1000 && !strcmp(what, "made")) {
            for (const uint64_t a : addrs)
                if (a == tex->gpu) {
                    requested = true;
                    dump_request((int64_t)frame_no + 1, on_watch);
                    logf("vk: watch: texture %#llx made at frame %llu: the next %d frames dumped", (unsigned long long)a,
                         (unsigned long long)frame_no, on_watch);
                }
        }
    }
    static int logged;
    static std::unordered_map<uint32_t, uint64_t> told;   // (a texture's events once a frame)
    const bool by_dim = dim.first && tex->width == dim.first && tex->height == dim.second;
    if (by_dim && !strcmp(what, "written")) {   // ("written" once a frame; the rest each time)
        uint64_t& f = told[tex->id];
        if (f == frame_no || logged >= 20000) return;
        f = frame_no;
    }
    const uint64_t hi = tex->gpu + std::max<uint64_t>(tex->guest_size, 1);
    for (const uint64_t a : by_dim ? std::vector<uint64_t>{tex->gpu} : addrs) {
        if (a < tex->gpu || a >= hi || logged >= (by_dim ? 20000 : 600)) continue;
        logged++;
        logf("vk: watch tex frame %llu prog %016llx %s #%u %#llx %ux%ux%u x%u levels %u NVN %#x layout %#x class %#x target %d "
             "size %llu%s%s", (unsigned long long)frame_no, (unsigned long long)tl_watch_prog, what, tex->id, (unsigned long long)tex->gpu, tex->width,
             tex->height, tex->depth, tex->layers, tex->levels, tex->nvn_format, tex->key_layout, tex->key_cls,
             tex->d.target, (unsigned long long)tex->guest_size, tex->gpu_written ? " rendered" : "",
             tex->uploaded ? " uploaded" : "");
        return;
    }
}
/// Whether [gpu, gpu + n) is storage the GPU's images rendered last (covered by ranges render targets took), and the
/// generation from which the CPU's writes would count (0: not the GPU's)
/// (hookshot, issue 10) The targets' ranges may overlap one another: what they cover is measured as a union, a byte counted once.
/// Added up range by range, an overlap counted twice could make up for a hole no target ever drew into, and the texture over
/// that hole was taken for the GPU's and never uploaded.
uint32_t gpu_owned_since(uint64_t gpu, uint64_t n) {
    const uint64_t lo = gpu, hi = gpu + n;
    uint64_t covered = 0, done_to = lo;   // (done_to: the bytes below it are counted; the map is in address order)
    uint32_t since = UINT32_MAX;
    auto it = gpu_owned.upper_bound(lo);
    if (it != gpu_owned.begin()) --it;
    for (; it != gpu_owned.end() && it->first < hi; ++it) {
        const uint64_t from = std::max({it->first, lo, done_to}), to = std::min(it->second.first, hi);
        if (it->second.first > lo && it->first < hi) since = std::min(since, it->second.second);
        if (to <= from) continue;
        covered += to - from;
        done_to = to;
    }
    return covered >= n && since != UINT32_MAX ? std::max(since, 1u) : 0;
}
/// (hookshot, issue 10) Whether the GPU can draw into a texture's format at all. A block-compressed one (BC, ETC, ASTC, and the
/// ASTC textures kept decoded or re-encoded) cannot be a render target, so storage targets used before tells nothing about it:
/// its texels are the game's, in memory. Taken for the GPU's, such a texture was left empty: the Kokiri Emerald drawn as its
/// sparkles alone, enemies without their texture on first sight.
static bool drawable_format(const Texture& t) {
    if (t.astc || t.bc) return false;
    const int f = (int)t.format;
    const bool block = (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) ||
                       (f >= VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK && f <= VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK);
    return !block;
}

// (hookshot, smoothness) What a frame's uploads cost by the way they went: when a frame's uploads take over 50 ms (the stutters at
// area loads and in walking, 180-360 ms frames of 250-450 MB: Discord and the frame trace, 2026-11-09), one log line of the routes
// (ASTC on the GPU, unswizzled on the GPU, on the CPU), their count, MB and ms, and the slowest textures
enum UpRoute { UP_ASTC, UP_GPU, UP_CPU, UP_DISK, UP_COUNT };
thread_local int up_route = UP_CPU;
struct UpStat { int64_t n = 0, bytes = 0, ns = 0; };
UpStat up_frame[UP_COUNT];
struct UpSlow { int64_t ns; uint32_t w, h, layers, nvn; int route; uint64_t bytes; };
std::vector<UpSlow> up_slowest;
std::mutex up_mu;   // (uploads may come from a parallel replay's threads)
std::atomic<int64_t> frame_upload_ns{0};   // (this frame's time in upload(), every thread's)
std::atomic<int64_t> st_deferred{0}, st_deferred_frame{0};
thread_local uint64_t tl_upload_frame = 0;   // (this thread's time in upload() in present tl_upload_frame: upload_defer's budget)
thread_local int64_t tl_upload_ns = 0;
// (the upload budget's deferral, measured: this frame's upload time by kind (a new ASTC texture, another new one, one uploaded
// again), the busiest thread's share of it, and the distinct textures held back. Read and cleared by texture_frame)
enum UpKind { UK_ASTC_NEW, UK_OTHER_NEW, UK_AGAIN, UK_COUNT };
std::atomic<int64_t> frame_kind_ns[UK_COUNT];
std::atomic<int64_t> frame_thread_max_ns{0}, st_deferred_tex_frame{0};
/// (the deferral's age) A run of presents that held new ASTC textures back, from the first until each of them arrived or went (or
/// 600 presents with neither): how long they waited, in presents and ms, and what took the budget in the presents that deferred.
/// One log line when it ends (defer_frame_end); nothing while nothing is deferred
struct DeferBurst {
    uint64_t first_frame = 0, last_frame = 0;   // (0: none open)
    int64_t first_ns = 0, deferred = 0, arrived = 0, gone = 0, frames = 0, asks = 0, most = 0, told = 0;
    int64_t kind_ns[UK_COUNT]{}, thread_ns = 0;
    std::vector<uint32_t> age_frames;
    std::vector<float> age_ms;
    struct Held { uint32_t w, h, layers; int nvn; };
    std::unordered_map<uint32_t, Held> held;   // (by texture id: those not in yet, for the line's examples)
};
DeferBurst burst;
std::mutex burst_mu;
int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
/// (the deferral's age) tex, held back since tex.defer_frame, is not any more: uploaded now (arrived) or destroyed (gone)
void defer_note_done(Texture& tex, bool arrived) {
    if (!tex.defer_frame) return;
    std::lock_guard lk(burst_mu);
    burst.held.erase(tex.id);
    // (a run opens at the end of its first present: one held back and in again within that present (another thread's lookup,
    // under the budget) is the run's; one from before the open run, or from a closed run, came in at last)
    if (burst.first_frame ? tex.defer_frame < burst.first_frame : tex.defer_frame != frame_no) {
        static int told;
        if (arrived && told++ < 40)
            logf("vk: deferral: texture #%u %ux%u x%u NVN %#x, held back at present %llu, in at last %llu presents and %.0f ms later",
                 tex.id, tex.width, tex.height, tex.layers, tex.nvn_format, (unsigned long long)tex.defer_frame,
                 (unsigned long long)(frame_no - tex.defer_frame), (steady_ns() - tex.defer_ns) / 1e6);
    } else {
        if (arrived) {
            burst.arrived++;
            burst.age_frames.push_back((uint32_t)(frame_no - tex.defer_frame));
            burst.age_ms.push_back((float)((steady_ns() - tex.defer_ns) / 1e6));
            burst.asks += tex.defer_asks;
        } else {
            burst.gone++;
        }
        burst.last_frame = frame_no;
    }
    tex.defer_frame = 0, tex.defer_asks = 0;
}
template <class T> T defer_pct(std::vector<T>& v, double q) {
    if (v.empty()) return T{};
    const size_t k = std::min(v.size() - 1, (size_t)(q * (double)(v.size() - 1) + 0.5));
    std::nth_element(v.begin(), v.begin() + (ptrdiff_t)k, v.end());
    return v[k];
}
/// (texture_frame) this present's deferral numbers into the open run, and the run's line once it is over
void defer_frame_end(int64_t asks_now) {
    int64_t kind[UK_COUNT];
    for (int k = 0; k < UK_COUNT; k++) kind[k] = frame_kind_ns[k].exchange(0, std::memory_order_relaxed);
    const int64_t thread_max = frame_thread_max_ns.exchange(0, std::memory_order_relaxed);
    const int64_t textures_now = st_deferred_tex_frame.exchange(0, std::memory_order_relaxed);
    std::lock_guard lk(burst_mu);
    if (asks_now) {
        if (!burst.first_frame) burst.first_frame = frame_no, burst.first_ns = steady_ns();
        burst.frames++, burst.last_frame = frame_no, burst.most = std::max(burst.most, textures_now);
        for (int k = 0; k < UK_COUNT; k++) burst.kind_ns[k] += kind[k];
        burst.thread_ns += thread_max;
        if (burst.told++ < 40)   // (the first 40 presents of a run)
            logf("vk: deferral: %lld new ASTC textures held back (%lld lookups) at present %llu, steady clock %.3f s; its uploads %.0f ms: "
                 "new ASTC %.0f, other new %.0f, again %.0f; the busiest thread's %.0f ms", (long long)textures_now, (long long)asks_now,
                 (unsigned long long)frame_no, steady_ns() / 1e9, (kind[0] + kind[1] + kind[2]) / 1e6, kind[UK_ASTC_NEW] / 1e6, kind[UK_OTHER_NEW] / 1e6,
                 kind[UK_AGAIN] / 1e6, thread_max / 1e6);
    }
    if (!burst.first_frame) return;
    const int64_t waiting = burst.deferred - burst.arrived - burst.gone;
    if (waiting > 0 && frame_no - burst.last_frame < 600) return;
    const int64_t all = burst.kind_ns[0] + burst.kind_ns[1] + burst.kind_ns[2];
    logf("vk: deferral done: %lld new ASTC textures held back over %lld presents (%llu to %llu, at most %lld in one), %.2f s from steady "
         "clock %.3f s; %lld "
         "arrived after presents p95 %u max %u, ms p95 %.0f max %.0f (%lld lookups found them held back); %lld gone first, %lld still "
         "waiting. The deferring presents' uploads %.0f ms: new ASTC %.0f, other new %.0f, again %.0f; the busiest threads' %.0f",
         (long long)burst.deferred, (long long)burst.frames, (unsigned long long)burst.first_frame, (unsigned long long)burst.last_frame,
         (long long)burst.most, (steady_ns() - burst.first_ns) / 1e9, burst.first_ns / 1e9, (long long)burst.arrived, defer_pct(burst.age_frames, 0.95),
         defer_pct(burst.age_frames, 1.0), (double)defer_pct(burst.age_ms, 0.95), (double)defer_pct(burst.age_ms, 1.0),
         (long long)burst.asks, (long long)burst.gone, (long long)waiting, all / 1e6, burst.kind_ns[UK_ASTC_NEW] / 1e6,
         burst.kind_ns[UK_OTHER_NEW] / 1e6, burst.kind_ns[UK_AGAIN] / 1e6, burst.thread_ns / 1e6);
    int n = 0;
    for (const auto& [id, h] : burst.held)
        if (n++ < 8) logf("vk: deferral: still held back: texture #%u %ux%u x%u NVN %#x", id, h.w, h.h, h.layers, h.nvn);
    burst = DeferBurst{};
}
void upload_frame_report() {
    std::lock_guard lk(up_mu);
    int64_t ns = 0;
    for (const UpStat& u : up_frame) ns += u.ns;
    static int logged;
    if (ns >= 50000000 && logged < 300) {
        logged++;
        static const char* names[UP_COUNT] = {"ASTC on the GPU", "unswizzled on the GPU", "on the CPU", "ASTC from the disk cache"};
        char line[900];
        int k = snprintf(line, sizeof line, "vk: a frame's uploads took %.0f ms:", ns / 1e6);
        for (int r = 0; r < UP_COUNT; r++)
            if (up_frame[r].n)
                k += snprintf(line + k, sizeof line - k, " %s %lld (%.1f MB, %.0f ms);", names[r], (long long)up_frame[r].n,
                              up_frame[r].bytes / 1048576.0, up_frame[r].ns / 1e6);
        std::sort(up_slowest.begin(), up_slowest.end(), [](const UpSlow& a, const UpSlow& b) { return a.ns > b.ns; });
        for (size_t i = 0; i < up_slowest.size() && i < 3 && k < (int)sizeof line - 80; i++)
            k += snprintf(line + k, sizeof line - k, " [%ux%u x%u NVN %#x %s %.1f MB %.0f ms]", up_slowest[i].w, up_slowest[i].h,
                          up_slowest[i].layers, up_slowest[i].nvn, names[up_slowest[i].route], up_slowest[i].bytes / 1048576.0,
                          up_slowest[i].ns / 1e6);
        logf("%s", line);
    }
    for (UpStat& u : up_frame) u = {};
    up_slowest.clear();
}
/// A big texture whose whole storage is zero: the image cleared to zero on the GPU, not unswizzled on the CPU. All-zero bits are
/// 0 in every format this path takes (not ASTC or BC, not one widened on the way), so the clear is what the unswizzle would have
/// made. The game's shadow map (12288 x 12288 D16, 288 MB, its storage fresh and zero) took 73 ms of the replay thread at a
/// scene change (the GPU unswizzle takes colour images only); the check reads the storage once, on several threads, and stops at
/// the first word that is not 0. Ported by hand from Longshot (NotRexed, #2175) and ProjectReLink (pixl27, RX_VK_ZERO_UPLOAD).
/// RX_VK_ZERO_UPLOAD=0: off, the storage is unswizzled as before
bool upload_all_zero(Texture& tex, uint64_t total, const Ranges* dirty, bool widened_format) {
    static const bool off = getenv("RX_VK_ZERO_UPLOAD") && atoi(getenv("RX_VK_ZERO_UPLOAD")) == 0;
    if (off || total < (32ull << 20) || tex.astc || tex.bc || tex.sparse || widened_format || !tex.image ||
        tex.type == VK_IMAGE_TYPE_3D || is_bc(tex.format) || is_astc(tex.format))
        return false;
    if (dirty) {   // (only an upload of the whole storage: a part of it says nothing of the rest)
        uint64_t covered = 0;
        for (const auto& r : *dirty) covered += std::min(r.second, total) - std::min(r.first, total);
        if (covered < total) return false;
    }
    // (live memory, as the GPU unswizzle reads it: not a storage the capture kept as it was at its submit, which the CPU path reads)
    if (tex.gpu >= (1ull << 40) || memory_has_shadow(tex.gpu, total)) return false;
    uint64_t avail = 0;
    const uint8_t* p = host->gpu_ptr(tex.gpu, &avail);
    if (!p || avail < total) return false;
    const auto t0 = std::chrono::steady_clock::now();
#if defined(_WIN32)
    // (longshot de091ae29, RX_VK_ZERO_UNTOUCHED) Windows has no holes to seek: a committed page nothing touched reads as
    // zero, but reading it gives it a physical page, zeroed (private memory has no shared zero page). The 12288 x 12288 D16
    // shadow map's check read 288 MB at the first Hyrule Field load (31-51 ms) and left ~284 MB of zeroed pages in the
    // working set. A page is skipped only when four things say it holds nothing: it is not in the working set
    // (QueryWorkingSetEx, Valid), no page stands behind its entry anywhere, no write was ever stamped on it (memory_written_runs
    // from generation 0), and it is in no GPU import. RX_VK_ZERO_UNTOUCHED=0 reads them all as before; =2 reads them all and
    // says how many of the ones it would skip were not zero.
    std::vector<uint8_t> page_keep;   // (per 4 KB page of total: 1 reads it, 0 skips; empty: read all)
    {
        static const int mode = [] { const char* e = getenv("RX_VK_ZERO_UNTOUCHED"); return e ? atoi(e) : 1; }();
        if (mode && tex.gpu < (1ull << 40) && total >= 4096) {
            /* (#169 review, Sacrappy): the final partial page is in the list too - total is almost always a
               multiple of 4 KB, but when it is not, total >> 12 dropped that page and a chunk made only of it
               was skipped without being checked (the chunk loop's q < page_keep.size() guard lets it through) */
            const uint64_t pages = (total + 4095) >> 12;
            std::vector<PSAPI_WORKING_SET_EX_INFORMATION> ws(pages);
            for (uint64_t i = 0; i < pages; i++) ws[i].VirtualAddress = (PVOID)(p + (i << 12));
            if (K32QueryWorkingSetEx(GetCurrentProcess(), ws.data(), (DWORD)(pages * sizeof ws[0]))) {
                page_keep.assign(pages, 0);
                for (uint64_t i = 0; i < pages; i++) {
                    const ULONG_PTR f = ws[i].VirtualAttributes.Flags;
                    if ((f & 1) || ((f >> 22) & 3) != 0) page_keep[i] = 1;
                }
                std::vector<std::pair<uint64_t, uint64_t>> ever;
                memory_written_runs(tex.gpu, total, 0, ever);
                for (const auto& [a, b] : ever)
                    for (uint64_t i = a >> 12; i < ((b + 4095) >> 12) && i < pages; i++) page_keep[i] = 1;
                for (uint64_t i = 0; i < pages;) {   // (a run of pages to skip inside an import: read)
                    if (page_keep[i]) { i++; continue; }
                    uint64_t j = i;
                    while (j < pages && !page_keep[j]) j++;
                    if (memory_guest_imported(tex.gpu + (i << 12), tex.gpu + (j << 12)))
                        std::fill(page_keep.begin() + i, page_keep.begin() + j, 1);
                    i = j;
                }
                if (mode == 2) {
                    const double asked_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                    uint64_t skipped = 0, dirty = 0;
                    for (uint64_t i = 0; i < pages; i++) {
                        if (page_keep[i]) continue;
                        skipped++;
                        uint64_t acc = 0, w;
                        for (uint64_t k = 0; k < 4096; k += 8) std::memcpy(&w, p + (i << 12) + k, 8), acc |= w;
                        dirty += acc != 0;
                    }
                    logf("vk: zero check (RX_VK_ZERO_UNTOUCHED=2): %llu MB it would skip of %llu, %llu pages of them not zero "
                         "(asked in %.2f ms)", (unsigned long long)(skipped * 4096 >> 20), (unsigned long long)(total >> 20),
                         (unsigned long long)dirty, asked_ms);
                    page_keep.assign(pages, 1);
                }
            }
        }
    }
#endif
    std::atomic<bool> found{false};
    const uint32_t nthreads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
    const uint64_t per = ((total / nthreads) + 4095) & ~4095ull;
    auto part = [&](uint32_t t) {
        const uint64_t a = std::min<uint64_t>(total, (uint64_t)t * per), b = std::min<uint64_t>(total, a + per);
        for (uint64_t at = a; at < b && !found.load(std::memory_order_relaxed); at += 65536) {
            const uint64_t end = std::min<uint64_t>(b, at + 65536);
#if defined(_WIN32)
            if (!page_keep.empty()) {   // (RX_VK_ZERO_UNTOUCHED: a chunk of pages nothing touched holds)
                bool all_untouched = true;
                for (uint64_t q = at >> 12; q < (end + 4095) >> 12; q++)
                    if (q < page_keep.size() && page_keep[q]) { all_untouched = false; break; }
                if (all_untouched) continue;
            }
#endif
            uint64_t acc = 0;
            uint64_t k = at;
            for (; k + 8 <= end; k += 8) {
                uint64_t w;
                std::memcpy(&w, p + k, 8);
                acc |= w;
            }
            for (; k < end; k++) acc |= p[k];
            if (acc) found.store(true, std::memory_order_relaxed);
        }
    };
    if (nthreads > 1) {
        std::vector<std::thread> th;
        for (uint32_t t = 1; t < nthreads; t++) th.emplace_back(part, t);
        part(0);
        for (auto& x : th) x.join();
    } else {
        part(0);
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    static std::atomic<int> told{0};
    if (found.load()) {
        if (told.fetch_add(1) < 4)
            logf("vk: upload: %ux%u NVN %#x (%llu MB) is not all zero (checked in %.1f ms): unswizzled as before", tex.width,
                 tex.height, tex.nvn_format, (unsigned long long)(total >> 20), ms);
        return false;
    }
    texture_resident_flush(&tex);
    checkpoint_mark(upload_cmd(), tex.gpu, 'u');
    const VkImageSubresourceRange range{tex.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (tex.aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        const VkClearDepthStencilValue z{0.0f, 0};
        vkCmdClearDepthStencilImage(upload_cmd(), tex.image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &range);
    } else {
        const VkClearColorValue z{};
        vkCmdClearColorImage(upload_cmd(), tex.image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &range);
    }
    if (told.fetch_add(1) < 4)
        logf("vk: upload: %ux%u NVN %#x (%llu MB) is all zero: cleared on the GPU (checked in %.1f ms)", tex.width, tex.height,
             tex.nvn_format, (unsigned long long)(total >> 20), ms);
    return true;
}
bool upload_inner(Texture& tex, const Ranges* dirty);
bool upload(Texture& tex, const Ranges* dirty) {
    const auto t0 = std::chrono::steady_clock::now();
    up_route = UP_CPU;
    const int kind = tex.uploaded ? UK_AGAIN : tex.astc ? UK_ASTC_NEW : UK_OTHER_NEW;
    tl_first_upload = !tex.uploaded;
    tl_reupload = tex.uploaded;
    const bool ok = upload_inner(tex, dirty);
    if (ok) tex.image_empty = false;   // (Longshot de091ae29 port, RX_VK_ASTC_BC1/BC5: one made again by bc_remake holds
                                       // content now; the next look need not upload it whole)
    tl_first_upload = tl_reupload = false;
    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    frame_upload_ns.fetch_add(ns, std::memory_order_relaxed);
    frame_kind_ns[kind].fetch_add(ns, std::memory_order_relaxed);
    {   // (this thread's share of the frame's upload time: upload_defer's budget)
        if (tl_upload_frame != frame_no) tl_upload_frame = frame_no, tl_upload_ns = 0;
        const int64_t tl_ns = tl_upload_ns += ns;
        int64_t m = frame_thread_max_ns.load(std::memory_order_relaxed);
        while (tl_ns > m && !frame_thread_max_ns.compare_exchange_weak(m, tl_ns, std::memory_order_relaxed)) {}
    }
    std::lock_guard lk(up_mu);
    UpStat& u = up_frame[up_route];
    u.n++, u.bytes += (int64_t)tex.guest_size, u.ns += ns;
    if (ns > 2000000) {
        up_slowest.push_back({ns, tex.width, tex.height, tex.layers, tex.nvn_format, up_route, tex.guest_size});
        if (up_slowest.size() > 64) {
            std::sort(up_slowest.begin(), up_slowest.end(), [](const UpSlow& a, const UpSlow& b) { return a.ns > b.ns; });
            up_slowest.resize(8);
        }
    }
    return ok;
}
bool upload_inner(Texture& tex, const Ranges* dirty) {
    PROF(PROF_UPLOAD);
    if (!tex.gpu || tex.samples != VK_SAMPLE_COUNT_1_BIT) return false;
    const uint64_t total = tex.guest_size;
    if (!total || (total > (1ull << 31) && !tex.sparse)) return false;   // (a sparse image: only what holds texels)
    // (depth-stencil: the depth aspect only; packed D24S8 storage is not copied into it as is: such targets are
    // rendered, not uploaded)
    if (tex.aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return false;
    if ((tex.shrink || tex.fit_w) && tex.image) {   // (RX_VK_SHADOW_SHIFT: its guest storage is another size's; the game clears the map before it draws it)
        texture_resident_flush(&tex);
        const VkImageSubresourceRange range{tex.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        const VkClearDepthStencilValue z{0.0f, 0};
        vkCmdClearDepthStencilImage(upload_cmd(), tex.image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &range);
        return true;
    }
    st_uploads++;
    {   // RX_VK_LOG_UPLOADS=<present>: the uploads from that present on (200 of them; what churns)
        static const int64_t from = getenv("RX_VK_LOG_UPLOADS") ? atoll(getenv("RX_VK_LOG_UPLOADS")) : -1;
        static int logged;
        if (from >= 0 && (int64_t)frame_no >= from && logged < 200) {
            logged++;
            uint64_t part = 0;
            if (dirty)
                for (const auto& r : *dirty) part += r.second - r.first;
            logf("vk: upload #%u %#llx %ux%ux%u x%u levels %u NVN %#x%s: %llu KB of %llu KB (%s), made at present %llu",
                 tex.id, (unsigned long long)tex.gpu, tex.width, tex.height, tex.depth, tex.layers, tex.levels,
                 tex.nvn_format, tex.astc ? " ASTC" : "", (unsigned long long)((dirty ? part : total) >> 10),
                 (unsigned long long)(total >> 10), !tex.uploaded ? "new" : dirty ? "written" : "whole",
                 (unsigned long long)tex.first_seen);
        }
    }
    if (tex.astc && (up_route = UP_ASTC, tl_disk_hit = false, upload_astc_gpu(tex, total, dirty))) {
        if (tl_disk_hit) up_route = UP_DISK;   // (TEXCACHE: its own route in the "a frame's uploads took" lines)
        return true;
    }
    up_route = UP_CPU;
    if (tex.bc) return false;   // (no CPU path into BC3)
    // (the GPU's unswizzle reads guest memory as it is: not where the capture kept the storage as it was at its submit)
    if (!(tex.gpu < (1ull << 40) && memory_has_shadow(tex.gpu, total)) && upload_unswizzle_gpu(tex, total, dirty))
        return up_route = UP_GPU, true;
    const bool linear = nvn_tex_is_linear(&tex.d);
    int widen_from = 0;
    const VkFormat src_vf = tex.d.format ? vk_format(tex.nvn_format).format : tex.format;
    widened(src_vf, &widen_from);
    if (upload_all_zero(tex, total, dirty, widen_from != 0)) return true;
    const int src_bpb = tex.bpb;
    const int out_bpb = tex.astc ? 4 : widen_from ? (widen_from == 3 ? 4 : widen_from == 6 ? 8 : 16) : src_bpb;
    const uint32_t copy_layers = tex.type == VK_IMAGE_TYPE_3D ? 1 : tex.layers;
    const VkImageAspectFlags aspect = tex.aspect;
    std::vector<VkBufferImageCopy> copies;
    std::vector<uint8_t> scratch, lin;
    VkBuffer buffer = VK_NULL_HANDLE;
    for (uint32_t level = 0; level < tex.levels; level++) {
        const LevelGeo g = level_geo(tex, level);
        for (uint32_t layer = 0; layer < copy_layers; layer++) {
            const uint64_t src_off = g.offset + (uint64_t)layer * tex.L.layer_size;
            if (src_off >= total) continue;
            const uint32_t stride = linear ? (tex.d.stride ? tex.d.stride : host->tex_linear_stride(&tex.d)) : 0;
            const uint64_t span = linear ? (uint64_t)stride * g.th : std::max<uint64_t>(g.swizzled, 1);
            if (!overlaps(dirty, src_off, src_off + span)) continue;
            // the block rows to upload: all of them, or those a written page falls in (2D block-linear levels)
            const uint32_t rows_per = 8u << g.tile_h;   // (block rows of a GOB block)
            const uint32_t nrows = (g.th + rows_per - 1) / rows_per;
            const uint64_t gobs_x = ((uint64_t)g.tw * src_bpb + 63) / 64;
            const uint64_t row_bytes = gobs_x * (512ull << (g.tile_h + g.tile_d));
            std::vector<std::pair<uint32_t, uint32_t>> runs;   // (first row, rows)
            if (!dirty || linear || tex.astc || widen_from || g.td > 1 || g.tile_d) {
                runs.push_back({0, nrows});
            } else {
                std::vector<uint8_t> mark(nrows, 0);
                for (const auto& r : *dirty) {
                    const uint64_t lo = std::max(r.first, src_off), hi = std::min(r.second, src_off + span);
                    if (lo >= hi) continue;
                    const uint64_t r0 = (lo - src_off) / row_bytes, r1 = std::min<uint64_t>((hi - 1 - src_off) / row_bytes, nrows - 1);
                    for (uint64_t k = r0; k <= r1; k++) mark[k] = 1;
                }
                for (uint32_t k = 0; k < nrows;) {
                    if (!mark[k]) { k++; continue; }
                    uint32_t e = k;
                    while (e < nrows && mark[e]) e++;
                    runs.push_back({k, e - k});
                    k = e;
                }
            }
            for (const auto& [row0, nrow] : runs) {
                const uint32_t y0 = row0 * rows_per;                       // (blocks)
                const uint32_t th = std::min(g.th - y0, nrow * rows_per);   // (blocks)
                const uint64_t block_bytes = (uint64_t)g.tw * th * g.td * src_bpb;
                const uint32_t px_h = std::min(g.h - y0 * (uint32_t)tex.block_h, th * (uint32_t)tex.block_h);
                const uint64_t out_bytes = tex.astc ? (uint64_t)g.w * px_h * g.d * 4 : (uint64_t)g.tw * th * g.td * out_bpb;
                const Staging st = staging((out_bytes + 15) & ~15ull, 16);
                if (!st.buffer) {
                    // (the sparse binds queued by the rows before are this image's: bound now, not left in sparse_binds
                    // for the next flush, which binds them into another texture's image)
                    texture_resident_flush(&tex);
                    return false;
                }
                if (buffer && st.buffer != buffer && !copies.empty()) {   // (a new arena: copy what the last one holds)
                    texture_resident_flush(&tex);
                    checkpoint_mark(upload_cmd(), tex.gpu, 'u');
                    vkCmdCopyBufferToImage(upload_cmd(), buffer, tex.image, VK_IMAGE_LAYOUT_GENERAL,
                                           (uint32_t)copies.size(), copies.data());
                    copies.clear();
                }
                buffer = st.buffer;
                uint8_t* out = st.data;
                uint8_t* blocks = (tex.astc || widen_from) ? (lin.resize(block_bytes), lin.data()) : out;
                if (linear) {
                    const uint64_t row = (uint64_t)g.tw * src_bpb;
                    const uint8_t* src = guest_bytes(tex.gpu + src_off, (uint64_t)stride * (g.th - 1) + row, scratch);
                    for (uint32_t y = 0; y < g.th; y++) std::memcpy(blocks + y * row, src + (uint64_t)y * stride, row);
                } else {
                    // (suyu's unswizzle reads the whole swizzled span without bounds checks: a span the storage
                    // ends in is read from a zero-padded copy)
                    const uint64_t from = src_off + (uint64_t)row0 * row_bytes;
                    const uint64_t need = runs.size() == 1 && row0 == 0 && nrow == nrows ? span : (uint64_t)nrow * row_bytes;
                    // (a big 2D level: its GOB-block rows unswizzled on several threads, each row on its own. The
                    // course maps the title loads at each scene change, 6 of 349 MB, took ~100 ms each on one. Their
                    // storage is sparse: each thread gathers its own rows, 8 MB at a time, rather than all of it
                    // being copied first (a 349 MB scratch beside the 349 MB staged))
                    const uint32_t nthreads = block_bytes >= (16u << 20) && g.td == 1 && !g.tile_d
                                                  ? std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u) : 1u;
                    uint64_t avail = 0;
                    const uint8_t* direct = host->gpu_ptr(tex.gpu + from, &avail);
                    const bool gather_parts = nthreads > 1 && !(direct && avail >= need) && from < total;
                    const uint8_t* src = nullptr;
                    if (gather_parts) {
                    } else if (from < total && total - from >= need) {
                        src = guest_bytes(tex.gpu + from, need, scratch);
                    } else {
                        scratch.assign(need, 0);
                        if (from < total) host->gpu_read(tex.gpu + from, scratch.data(), total - from);
                        src = scratch.data();
                    }
                    const auto u0 = std::chrono::steady_clock::now();
                    if (nthreads > 1) {
                        const uint64_t out_row = (uint64_t)g.tw * rows_per * src_bpb;   // (bytes per GOB-block row)
                        const uint32_t per = (nrow + nthreads - 1) / nthreads;
                        const uint32_t chunk = (uint32_t)std::max<uint64_t>(1, (8u << 20) / row_bytes);
                        auto part = [&](uint32_t t) {
                            const uint32_t a0 = t * per, b0 = std::min(nrow, a0 + per);
                            std::vector<uint8_t> mine;
                            for (uint32_t a = a0; a < b0; a += chunk) {
                                const uint32_t b = std::min(b0, a + chunk);
                                const uint32_t h = std::min(th - a * rows_per, (b - a) * rows_per);
                                const uint8_t* rows;
                                uint64_t rows_n;
                                if (gather_parts) {   // (its rows, zero past the storage's end)
                                    rows_n = (uint64_t)(b - a) * row_bytes;
                                    mine.assign(rows_n, 0);
                                    const uint64_t at = from + (uint64_t)a * row_bytes;
                                    for (uint64_t o = 0; o < rows_n && at + o < total; o += 0x10000) {
                                        const uint64_t k = std::min<uint64_t>({0x10000, rows_n - o, total - at - o});
                                        host->gpu_read(tex.gpu + at + o, mine.data() + o, k);
                                    }
                                    rows = mine.data();
                                } else {
                                    rows = src + (uint64_t)a * row_bytes, rows_n = need - (uint64_t)a * row_bytes;
                                }
                                Tegra::Texture::UnswizzleTexture(
                                    std::span<uint8_t>(blocks + a * out_row, (uint64_t)g.tw * h * src_bpb),
                                    std::span<const uint8_t>(rows, rows_n), (u32)src_bpb, g.tw, h, 1, g.tile_h, 0, 1);
                            }
                        };
                        std::vector<std::thread> pool;
                        for (uint32_t t = 1; t < nthreads; t++) pool.emplace_back(part, t);
                        part(0);
                        for (std::thread& t : pool) t.join();
                        static const bool check = getenv("RX_VK_UNSWIZZLE_CHECK") != nullptr;   // (against one thread)
                        if (check && src) {
                            std::vector<uint8_t> ref(block_bytes);
                            Tegra::Texture::UnswizzleTexture(std::span<uint8_t>(ref.data(), block_bytes),
                                                             std::span<const uint8_t>(src, need), (u32)src_bpb, g.tw,
                                                             th, g.td, g.tile_h, g.tile_d, 1);
                            const bool same = !std::memcmp(ref.data(), blocks, block_bytes);
                            logf("vk: unswizzle check %#llx level %u rows %u+%u: %s", (unsigned long long)tex.gpu,
                                 level, row0, nrow, same ? "same" : "DIFFERENT");
                        }
                    } else {
                        Tegra::Texture::UnswizzleTexture(std::span<uint8_t>(blocks, block_bytes),
                                                         std::span<const uint8_t>(src, need), (u32)src_bpb, g.tw, th,
                                                         g.td, g.tile_h, g.tile_d, 1);
                    }
                    st_unswizzle_bytes += (int64_t)block_bytes;
                    st_unswizzle_ns +=
                        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - u0).count();
                }
                if (tex.astc) {
                    Tegra::Texture::ASTC::DecompressSerial(std::span<const uint8_t>(blocks, block_bytes), g.w, px_h, g.d,
                                                           (u32)tex.block_w, (u32)tex.block_h,
                                                           std::span<uint8_t>(out, (size_t)g.w * px_h * g.d * 4));
                } else if (widen_from) {
                    widen_rows(out, blocks, (size_t)g.tw * th * g.td, src_bpb, out_bpb, widen_alpha(src_vf));
                }
                st_bytes += (int64_t)out_bytes;
                // (a sparse image: only its blocks this holds texels other than zero get memory; the others read
                // zero unbound, and what the copy writes into them is dropped)
                if (tex.sparse) {
                    const VkExtent3D gr = tex.sparse_req.formatProperties.imageGranularity;
                    const uint32_t bw = (uint32_t)tex.block_w, bh = (uint32_t)tex.block_h;
                    const uint64_t row = (uint64_t)g.tw * out_bpb;   // (bytes of a row of blocks)
                    const uint32_t tbw = std::max(1u, gr.width / bw);   // (blocks across a sparse block)
                    const uint32_t ntx = (g.tw + tbw - 1) / tbw;
                    std::vector<uint8_t> hit;   // (sparse block rows x columns this reaches)
                    const uint32_t ty0 = y0 * bh / gr.height, ty1 = ((y0 + th) * bh - 1) / gr.height;
                    hit.assign((size_t)(ty1 - ty0 + 1) * ntx, 0);
                    if (level < tex.sparse_req.imageMipTailFirstLod) {
                        for (uint32_t br = 0; br < th; br++) {
                            const uint8_t* p = out + br * row;
                            const uint32_t ty = (y0 + br) * bh / gr.height - ty0;
                            for (uint32_t tx = 0; tx < ntx; tx++) {
                                uint8_t& h = hit[(size_t)ty * ntx + tx];
                                if (h) continue;
                                const uint64_t a = (uint64_t)tx * tbw * out_bpb, e = std::min<uint64_t>(row, a + (uint64_t)tbw * out_bpb);
                                uint64_t any = 0;
                                for (uint64_t i = a; i + 8 <= e; i += 8) {
                                    uint64_t v;
                                    std::memcpy(&v, p + i, 8);
                                    any |= v;
                                }
                                h = any != 0;
                            }
                        }
                    } else {
                        uint64_t any = 0;
                        for (uint64_t i = 0; i + 8 <= out_bytes && !any; i += 8) {
                            uint64_t v;
                            std::memcpy(&v, out + i, 8);
                            any |= v;
                        }
                        if (any) hit.assign(hit.size(), 1);
                    }
                    bool some = false;
                    for (uint32_t ty = 0; ty < ty1 - ty0 + 1; ty++)
                        for (uint32_t tx = 0; tx < ntx; tx++)
                            if (hit[(size_t)ty * ntx + tx]) {
                                some = true;
                                texture_resident_queue(&tex, level, layer, tx * gr.width, (ty0 + ty) * gr.height,
                                                       gr.width, gr.height);
                            }
                    if (!some) continue;
                }
                flush_mapped_range(st.allocation, st.offset, out_bytes);   // (all CPU conversion workers joined before publication)
                VkBufferImageCopy c{};
                c.bufferOffset = st.offset;
                c.bufferRowLength = tex.astc ? g.w : g.tw * tex.block_w;
                c.bufferImageHeight = tex.astc ? px_h : th * tex.block_h;
                c.imageSubresource = {aspect, level, tex.type == VK_IMAGE_TYPE_3D ? 0 : layer, 1};
                c.imageOffset = {0, (int32_t)(y0 * (uint32_t)tex.block_h), 0};
                c.imageExtent = {g.w, px_h, g.d};
                copies.push_back(c);
            }
        }
    }
    if (!copies.empty()) {
        texture_resident_flush(&tex);
        checkpoint_mark(upload_cmd(), tex.gpu, 'u');
        vkCmdCopyBufferToImage(upload_cmd(), buffer, tex.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)copies.size(),
                               copies.data());
    }
    return true;
}

/// What the CPU wrote of a texture's storage since gen, as byte ranges from its start. A texture in a virtual
/// (sparse) pool is looked at page by page through its mapping, and is all dirty when its mapping changed.
bool texture_dirty(Texture& tex, uint32_t gen, Ranges& out) {
    out.clear();
    constexpr uint64_t kVirtual = 1ull << 40, kVPage = 1ull << 16;
    if (tex.gpu < kVirtual) {
        memory_written_runs(tex.guest, tex.guest_size, gen, out);
        return !out.empty();
    }
    // (the page walk only when the GPU mappings changed: the terrain's sparse arrays span over 1 GB, 64 KB pages,
    // and were walked every recording; between changes, runs of contiguous guest memory are checked)
    const uint32_t maps_gen = host->maps_generation() + host->vmap_generation();
    if (tex.runs_maps_gen != maps_gen) {
        tex.runs_maps_gen = maps_gen;
        tex.runs.clear();
        uint64_t sig = 0x5157;
        // (the pages whose mapping changed: only those are dirty. The course maps' sparse pools are remapped every
        // ~15 s at the title, a few pages at a time, and each remap re-uploaded all of six 349 MB maps)
        const size_t npages = (size_t)((tex.guest_size + kVPage - 1) / kVPage);
        const bool had_map = tex.page_map.size() == npages;
        if (!had_map) tex.page_map.assign(npages, 0);
        Ranges remapped;
        for (uint64_t off = 0; off < tex.guest_size; off += kVPage) {
            const uint64_t n = std::min(kVPage, tex.guest_size - off);
            const uint64_t g = host->gpu_guest(tex.gpu + off);
            sig = mix(sig, g);
            uint64_t& was = tex.page_map[(size_t)(off / kVPage)];
            if (had_map && was != g) {
                if (!remapped.empty() && remapped.back().second == off) remapped.back().second = off + n;
                else remapped.push_back({off, off + n});
            }
            was = g;
            if (!g) continue;
            Texture::Run& last = tex.runs.empty() ? tex.runs.emplace_back(Texture::Run{off, g, 0}) : tex.runs.back();
            if (last.off + last.n == off && last.guest + last.n == g) last.n += n;
            else tex.runs.push_back({off, g, n});
        }
        std::erase_if(tex.runs, [](const Texture::Run& r) { return r.n == 0; });
        {   // (RX_VK_LOG_REMAP=1: a big texture's pages mapped anew: to which guest memory, and what images are there)
            static const bool log_remap = getenv("RX_VK_LOG_REMAP") != nullptr;
            static int logged;
            if (log_remap && had_map && !remapped.empty() && tex.guest_size >= (32ull << 20) && logged < 120) {
                for (size_t i = 0; i < remapped.size() && i < 4 && logged < 120; i++, logged++) {
                    const uint64_t g = host->gpu_guest(tex.gpu + remapped[i].first);
                    std::string there;
                    for (const auto& kv : textures) {   // (images over that guest memory, by their storage)
                        const Texture* o = kv.second.get();
                        if (o == &tex || !g || o->gpu >= (1ull << 40) || g < o->gpu || g >= o->gpu + o->guest_size) continue;
                        char b[160];
                        snprintf(b, sizeof b, " #%u %#llx %ux%u x%u NVN %#x%s%s;", o->id, (unsigned long long)o->gpu, o->width,
                                 o->height, o->layers, o->nvn_format, o->gpu_written ? " rendered" : "",
                                 o->uploaded ? " uploaded" : "");
                        if (there.size() < 400) there += b;
                    }
                    logf("vk: remap of #%u %#llx %ux%u NVN %#x: +%#llx..+%#llx now at guest %#llx%s%s", tex.id,
                         (unsigned long long)tex.gpu, tex.width, tex.height, tex.nvn_format,
                         (unsigned long long)remapped[i].first, (unsigned long long)remapped[i].second, (unsigned long long)g,
                         g ? "" : " (unmapped)", there.empty() ? " (no image there)" : there.c_str());
                }
            }
        }
        if (sig != tex.map_sig) {   // (pages mapped or unmapped since; gen 0 asks what was ever written)
            tex.map_sig = sig;
            if (gen && !had_map) {
                out.assign(1, {0, tex.guest_size});
                return true;
            }
            if (gen) out = remapped;   // (and below, what the CPU wrote in the pages mapped all along)
        }
    }
    static thread_local Ranges in_run;
    const size_t remaps = out.size();
    for (const Texture::Run& r : tex.runs) {
        in_run.clear();
        memory_written_runs(r.guest, r.n, gen, in_run);
        for (const auto& [lo, hi] : in_run) {
            if (out.size() > remaps && out.back().second == r.off + lo) out.back().second = r.off + hi;
            else out.push_back({r.off + lo, r.off + hi});
        }
    }
    if (remaps && out.size() > remaps) {   // (the two lists in order, overlaps merged)
        std::sort(out.begin(), out.end());
        Ranges merged;
        for (const auto& r : out) {
            if (!merged.empty() && r.first <= merged.back().second) merged.back().second = std::max(merged.back().second, r.second);
            else merged.push_back(r);
        }
        out.swap(merged);
    }
    return !out.empty();
}

// (bumped when textures go: what was resolved to them goes stale. TICK-052: with which texture each bump was for, gone_ring.h: the
// recording threads' caches were all stale after any eviction (the Market walking evicts some texture nearly every frame), and each
// of their next lookups went to ParLock)
gone_ring::Ring<Texture> destroy_gens(1);
void destroy_gen_bump(const Texture* tex) { destroy_gens.bump(tex); }

void destroy_later(Texture& tex) {
    destroy_gen_bump(&tex);
    if (tex.defer_frame) defer_note_done(tex, false);   // (held back by the upload budget, and gone before it came in)
    Dead d{tex.last_value, tex.image, tex.allocation, {}, {}};
    if (tex.pool_key && tex.allocation && tex.sparse_chunks.empty() && pool_cap()) {   // (a render target's: to the pool, its views too)
        d.pool_key = tex.pool_key, d.view_map = std::move(tex.views), d.bytes = tex.bytes + tex.pad;
        pool_diag_event(d.pool_key, 0);
        tex.views.clear();
    } else {
        for (auto& kv : tex.views)
            if (kv.second) d.views.push_back(kv.second);
    }
    d.memory = tex.sparse_chunks;
    d.ci_key = tex.sparse ? 0 : tex.ci_key;
    dead.push_back(std::move(d));
    total_bytes -= std::min(total_bytes, tex.bytes + tex.pad);
}

void vw_forget(const Texture& t);   // (below: a destroyed texture leaves the list of GPU-written ones)
void forget_gpu(Texture* tex) {
    if (write_history_on()) {
        std::lock_guard lk(gpu_wrote_mu);
        gpu_hist.forget(tex->id, tex->gpu, tex->gpu + tex->guest_size);
    }
    vw_forget(*tex);
    auto [a, b] = by_gpu.equal_range(tex->gpu);
    for (auto it = a; it != b; ++it)
        if (it->second == tex) {
            by_gpu.erase(it);
            break;
        }
}

/// (QUICK1, RX_VK_COMPUTE_ONLY_IMAGES=1, off until measured; idea: Rekarina's notes, 2026-11, SIM_NO_ATTACH) A colour image the game
/// made with the shader-image flag and looked up first for sampling or storage is made without COLOR_ATTACHMENT usage: the driver
/// then keeps it in the layout compute likes best (a fluid pass of Rekarina's went from 9 ms to 0.2 ms, in 2 of 5 runs). The
/// game gives no "this is a render target" flag, so the first time one is bound as a target anyway (texture_get's need_attach), its
/// image is made again with the usage, its key is remembered (attach_seen: the next one of that shape is made with it from the start),
/// and its content up to then is lost: a rare, one-time event per shape, not a per-frame one.
bool compute_only_on() {
    static const bool on = getenv("RX_VK_COMPUTE_ONLY_IMAGES") && atoi(getenv("RX_VK_COMPUTE_ONLY_IMAGES")) != 0;
    return on;
}
std::mutex attach_mu;
std::unordered_set<uint64_t> attach_seen;
uint64_t attach_key(const nvn_tex* t) {
    return mix(mix(mix(t->gpu, t->d.width | (uint64_t)t->d.height << 32), (uint64_t)t->d.format), (uint64_t)t->d.target << 8 | std::max(1, t->d.samples));
}
bool attach_known(const nvn_tex* t) {
    std::lock_guard lk(attach_mu);
    return attach_seen.count(attach_key(t)) != 0;
}
std::atomic<int> st_no_attach_made{0}, st_no_attach_upgraded{0};

/// (as_target: texture_get's for a render target or a copy's destination, not for sampling: its image goes to the render targets'
/// blocks, and to the target pool when its texture goes)
/// (hookshot) a size and sample count Vulkan can make on this GPU: they come from the game's texture (its width a u32 it
/// reads from a file), and past the device's limits vkCreateImage is undefined, and the uploads' buffers grew with them
bool texture_size_ok(VkImageType type, uint32_t w, uint32_t h, uint32_t z, uint32_t layers, int samples) {
    const VkPhysicalDeviceLimits& lim = dev.props.limits;
    const uint32_t most = type == VK_IMAGE_TYPE_1D ? lim.maxImageDimension1D
                        : type == VK_IMAGE_TYPE_3D ? lim.maxImageDimension3D : lim.maxImageDimension2D;
    return w <= most && h <= most && z <= lim.maxImageDimension3D && layers <= lim.maxImageArrayLayers &&
           (samples <= 1 || samples == 2 || samples == 4 || samples == 8 || samples == 16);
}
Texture* create(const Key& key, const nvn_tex* t, VkFormat vf, bool astc, int bw, int bh, int bpb, bool as_target) {
    PROF_EXACT();   // (texture_get's slow path: PROF_TEXGET samples the rest)
    auto tex = std::make_unique<Texture>();
    Texture& x = *tex;
    x.gpu = t->gpu, x.d = t->d, x.L = t->L, x.nvn_format = t->d.format;
    x.guest = host->gpu_guest(t->gpu);
    x.guest_size = t->L.size;
    x.astc = astc, x.block_w = bw, x.block_h = bh, x.bpb = bpb;
    int from = 0;
    vf = widened(vf, &from);
    const bool depth = is_depth_format(vf);
    x.format = depth ? vf : astc ? VK_FORMAT_R8G8B8A8_UNORM : linear_twin(vf);
    x.aspect = !depth ? VK_IMAGE_ASPECT_COLOR_BIT
             : vf == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT
             : has_stencil(vf) ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
                               : VK_IMAGE_ASPECT_DEPTH_BIT;
    const nvn_texdesc& d = t->d;
    x.width = std::max(1u, d.width);
    x.height = std::max(1u, d.height);
    {   // (RX_VK_SHADOW_SHIFT=<1..3>, a quality option, off by default: the game's sun shadow map, a square depth-only 2D image of 8192
        // texels or more (12288 x 12288 D16, 288 MB), is made 2^n times smaller in each direction. The guest still addresses it
        // at its own size: draw.cpp's viewport, scissor and clears shrink with it, and no upload goes into it)
        // (issue 118, an RTX 3050 Ti Laptop: 4 GB, 3370 MB allowed, 3994 MB used, GPU 93 ms a frame: by default a card with 4.5 GB of VRAM
        // or less gets the map at half size each way (288 -> 72 MB; the shadows' edges a little softer); RX_VK_SHADOW_SHIFT=0 keeps it whole)
        static const uint32_t shift = [] {
            if (const char* e = getenv("RX_VK_SHADOW_SHIFT")) return (uint32_t)std::clamp(atoi(e), 0, 3);
            if (opts.shadow_res >= 1) return (uint32_t)std::clamp(opts.shadow_res - 1, 0, 3);   // (RENDER1: the Shadow resolution row; 0 is Auto, below)
            const uint64_t vram = device_vram_bytes();
            const bool small = dev.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && vram && vram <= (4608ull << 20);
            if (small) logf("vk: the sun's shadow map at half size each way by default (%llu MB of VRAM: 4.5 GB or less; RX_VK_SHADOW_SHIFT=0: whole)",
                            (unsigned long long)(vram >> 20));
            return small ? 1u : 0u;
        }();
        if (shift && depth && x.aspect == VK_IMAGE_ASPECT_DEPTH_BIT && d.target == NVN_TEXTURE_TARGET_2D && d.width == d.height &&
            d.width >= 8192 && d.samples <= 1 && d.depth <= 1) {
            x.shrink = shift;
            x.width = std::max(1u, x.width >> shift), x.height = std::max(1u, x.height >> shift);
            static int told;
            if (told++ < 4) logf("vk: shadow map %ux%u made %ux%u (RX_VK_SHADOW_SHIFT=%u)", d.width, d.height, x.width, x.height, shift);
        }
    }
    {   // (REFONTE R2, RX_VK_DEPTH_BUCKET=<texels>, off by default) The game's dynamic shadow maps are square depth-only targets whose
        // size slides a few percent from frame to frame (1920, 1876, 1822, 1765, 1705 ...): no two frames ask for the same image, so
        // the render target pool cannot hand one back, and each is a vkCreateImage and a bind in the driver, and a destroy a few
        // presents later (the 3050's Market: 8 to 10 a frame, 28,944 let go in a run; image creation and destruction were 4.4 % of
        // the order thread's frame, sample rf-3050-mkt). Here such a map is made at the nearest multiple of the bucket: a few
        // sizes that come back, taken from the pool. The guest still addresses it at its own size: its draws' viewport and scissor
        // and its clears are scaled to the image's (vk_draw.cpp), and nothing is uploaded into it. What reads it by normalized
        // coordinates sees the same map at up to bucket / 2 texels more or fewer a side
        static const uint32_t bucket = [] {
            const char* e = getenv("RX_VK_DEPTH_BUCKET");
            uint32_t v = 0u;
            if (e) {
                v = (uint32_t)std::clamp(atoi(e), 0, 1024);
            } else {
                const uint64_t vram = device_vram_bytes();
                if (dev.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && vram && vram <= (4608ull << 20))
                    v = 128u;
            }
            if (v) logf("vk: sliding depth-only targets made at multiples of %u texels (RX_VK_DEPTH_BUCKET)", v);
            return v;
        }();
        if (bucket && as_target && !x.shrink && depth && x.aspect == VK_IMAGE_ASPECT_DEPTH_BIT && d.target == NVN_TEXTURE_TARGET_2D &&
            d.width == d.height && d.width >= 512 && d.width < 8192 && d.samples <= 1 && d.depth <= 1 && d.levels <= 1 && d.width % bucket) {
            const uint32_t side = std::max(bucket, (d.width + bucket / 2) / bucket * bucket);
            x.fit_w = x.width, x.fit_h = x.height;
            x.width = x.height = side;
            static std::atomic<int64_t> st_fit{0};
            if (st_fit.fetch_add(1, std::memory_order_relaxed) < 6) logf("vk: depth target %ux%u made %ux%u (RX_VK_DEPTH_BUCKET)", d.width, d.height, side, side);
        }
    }
    switch (d.target) {
    case NVN_TEXTURE_TARGET_1D: x.type = VK_IMAGE_TYPE_1D, x.height = 1; break;
    case NVN_TEXTURE_TARGET_1D_ARRAY: x.type = VK_IMAGE_TYPE_1D, x.layers = std::max(1u, d.height), x.height = 1; break;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: x.layers = std::max(1u, d.depth); break;
    case NVN_TEXTURE_TARGET_CUBEMAP: x.layers = 6; break;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: x.layers = std::max(6u, d.depth); break;
    case NVN_TEXTURE_TARGET_3D: x.type = VK_IMAGE_TYPE_3D, x.depth = std::max(1u, d.depth); break;
    default: break;
    }
    const uint32_t max_dim = std::max({x.width, x.height, x.depth});
    const uint32_t max_levels = 1 + (uint32_t)std::floor(std::log2((double)max_dim));
    x.levels = nvn_tex_is_linear(&d) ? 1 : std::clamp<uint32_t>(d.levels, 1, max_levels);
    uint64_t low_px = 0;   // (the texels the Texture resolution option's Low left out, all layers: the bytes it saves)
    {   // huge textures leave out their top levels: wider than RX_VK_TEX_MAX_DIM (default 2048) once they would take
        // 64 MB, and down to RX_VK_TEX_MAX_MB (default 512) whatever their size (MKW's terrain material arrays are
        // 8192 x 8192 x 68 ASTC: 24 GB as RGBA8)
        static const uint32_t max_dim = getenv("RX_VK_TEX_MAX_DIM") ? (uint32_t)atoi(getenv("RX_VK_TEX_MAX_DIM")) : 2048;
        static const uint64_t max_bytes = (uint64_t)(getenv("RX_VK_TEX_MAX_MB") ? atoi(getenv("RX_VK_TEX_MAX_MB")) : 1536) << 20;
        const uint32_t texel = astc ? 4 : std::max(1, bpb / std::max(1, bw * bh));
        auto bytes_at = [&](uint32_t skip) {
            uint64_t px = 0;
            for (uint32_t l = skip; l < x.levels; l++)
                px += (uint64_t)std::max(1u, x.width >> l) * std::max(1u, x.height >> l) * std::max(1u, x.depth >> l);
            return px * x.layers * texel * std::max(1, d.samples);
        };
        // (decoded ASTC only by size: uncompressed maps may be read at exact texel coordinates, and the GPU may
        // render into them, where a level left out is wrong)
        // (a 2D array too big to keep whole, in a format with sparse residency: kept whole, as a sparse image)
        if (!astc && !depth && dev.sparse_images && x.type == VK_IMAGE_TYPE_2D && x.layers > 1 && d.samples <= 1 &&
            bytes_at(0) > max_bytes) {
            VkImageUsageFlags u = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            if (!is_bc(x.format)) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
            uint32_t np = 0;
            vkGetPhysicalDeviceSparseImageFormatProperties(dev.physical, x.format, VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT,
                                                           u, VK_IMAGE_TILING_OPTIMAL, &np, nullptr);
            x.sparse = np > 0;
        }
        // (RX_VK_TEX_SKIP_MB: from how many MB as RGBA8 a decoded ASTC texture wider than max_dim loses its top levels;
        // 64 by default. The Steam Deck's 16 GB are shared with the GPU: lower there, with RX_VK_TEX_MAX_DIM=1024)
        static const uint64_t skip_from = (uint64_t)(getenv("RX_VK_TEX_SKIP_MB") ? atoi(getenv("RX_VK_TEX_SKIP_MB")) : 64) << 20;
        while (!x.sparse && astc && x.skip + 1 < x.levels && bytes_at(x.skip) > skip_from &&
               (std::max(x.width, x.height) >> x.skip) > max_dim)
            x.skip++;
        // (longshot de091ae29, RX_VK_BC_NATIVE_MIPS) the game's own BC textures under the same rule, from 1 MB, sampled ones
        // only (not made as a render target or a copy's destination): wider than max_dim, RX_VK_TEX_MAX_DIM set - Longshot also
        // does it on cards of small VRAM (low_vram_texture_mips/six_gb_texture_mips), which is not ported here. Most of the wide
        // ones have a single level (2048 arrays, 649 MB on the PC; past 2048, 521 MB), which this leaves whole; the others gave
        // 116 MB less of textures on average in a five-zone tour at RX_VK_TEX_MAX_DIM=1024, frames as smooth, and no write view
        // of a native BC texture was made in it. RX_VK_BC_NATIVE_MIPS=0: they keep every level
        static const bool native_mips = [] { const char* e = getenv("RX_VK_BC_NATIVE_MIPS"); return !e || atoi(e) != 0; }();
        if (native_mips && is_bc(x.format) && !astc && !as_target && !depth && getenv("RX_VK_TEX_MAX_DIM") &&
            (d.target == NVN_TEXTURE_TARGET_2D || d.target == NVN_TEXTURE_TARGET_2D_ARRAY))
            while (!x.sparse && x.skip + 1 < x.levels && bytes_at(x.skip) > (1ull << 20) &&
                   (std::max(x.width, x.height) >> x.skip) > max_dim)
                x.skip++;
        while (!x.sparse && x.skip + 1 < x.levels && bytes_at(x.skip) > max_bytes) x.skip++;
        if (x.skip) {
            static int logged;
            if (logged++ < 40)
                logf("vk: texture %#llx %ux%ux%u x%u (NVN %#x, %llu MB): its %u top level(s) left out (%llu MB)",
                     (unsigned long long)t->gpu, x.width, x.height, x.depth, x.layers, d.format,
                     (unsigned long long)(bytes_at(0) >> 20), x.skip, (unsigned long long)(bytes_at(x.skip) >> 20));
            x.width = std::max(1u, x.width >> x.skip), x.height = std::max(1u, x.height >> x.skip);
            x.depth = std::max(1u, x.depth >> x.skip);
            x.levels -= x.skip;
        }
        // (HeyListen, the Texture resolution option: Low leaves out the top level of a large decoded ASTC texture that has a mip
        // chain (two from 4096 texels), tex_low.h. The upload, the views and the copies already follow `skip` as they do for the
        // huge ones above; what the GPU renders into, and any texture that is not ASTC, keeps every level)
        if (astc && !x.sparse && x.type == VK_IMAGE_TYPE_2D && d.samples <= 1 && texture_low_on()) {
            const uint32_t n = tex_low::levels_dropped(x.width, x.height, x.levels, 0, texture_low_min_dim());
            for (uint32_t l = 0; l < n; l++)
                low_px += (uint64_t)std::max(1u, x.width >> l) * std::max(1u, x.height >> l) * x.layers;
            if (n) {
                x.low_skip = n, x.skip += n;
                x.width = std::max(1u, x.width >> n), x.height = std::max(1u, x.height >> n);
                x.levels -= n;
            }
        }
    }
    if (!texture_size_ok(x.type, x.width, x.height, x.depth, x.layers, d.samples)) {
        static int logged;
        if (logged++ < 16)
            logf("vk: texture %#llx %ux%ux%u x%u samples %d (NVN %#x): larger than this GPU's images, not made",
                 (unsigned long long)t->gpu, x.width, x.height, x.depth, x.layers, d.samples, d.format);
        return nullptr;
    }
    x.samples = d.samples > 1 ? (VkSampleCountFlagBits)d.samples : VK_SAMPLE_COUNT_1_BIT;
    {   // (decoded ASTC as BC3: 2D, at most the scratch's size; from blocks of 6 x 6 texels up (2.25 bits a texel or
        // less: BC3's 8 keep what they have) from RX_VK_ASTC_BC_MB (0: every ASTC texture, Longshot de091ae29's VRAM
        // saving — the finer ones (UI, characters) as well; the 2 MB it was is one override away), the finer ones
        // only from 64 MB)
        static const uint64_t low = (uint64_t)(getenv("RX_VK_ASTC_BC_MB") ? atoi(getenv("RX_VK_ASTC_BC_MB")) : 0) << 20;
        // (issue 519: on a card the driver gives under 6 GB, the finer ones too. An RTX 3050 Laptop (4 GB, 3.3 allowed)
        // held 1.75 GB of decoded ASTC in Goron City, drawn every frame: 5.6 GB used of 3.3, paged, 4 fps. As BC3, a
        // quarter. Now 8 GB cards and integrated GPUs too: astc_bc_policy.h. RX_VK_ASTC_BC_ALL=1 or 0 says so on any card)
        static const bool all = [] {
            if (const char* e = getenv("RX_VK_ASTC_BC_ALL")) return e[0] == '1';
            uint64_t used = 0, allowed = 0;
            if (!vram_usage(&used, &allowed)) allowed = 0;
            const bool integrated = dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
            const bool small = astc_bc_policy::all(allowed, integrated);
            if (small)
                logf("vk: %llu MB of VRAM allowed%s: all large ASTC textures kept as BC3", (unsigned long long)(allowed >> 20),
                     integrated ? ", an integrated GPU" : "");
            return small;
        }();
        // (TICK-031: as BC7 / BC1 every one from 64 KB as RGBA8 (RX_VK_ASTC_BC_MIN_KB), whatever its blocks: no bigger than
        // ASTC 4x4's 8 bits a texel. RX_VK_ASTC_BC3=1: as before)
        static const uint64_t min_bc17 = (uint64_t)(getenv("RX_VK_ASTC_BC_MIN_KB") ? atoi(getenv("RX_VK_ASTC_BC_MIN_KB")) : 64) << 10;
        const bool bc17 = astc && bc_ready() && bc7_ok;
        const uint64_t min_bytes = bc17 ? min_bc17 : (bw * bh >= 36 || all) ? low : 64ull << 20;
        uint64_t px = 0;
        for (uint32_t l = 0; l < x.levels; l++)
            px += (uint64_t)std::max(1u, x.width >> l) * std::max(1u, x.height >> l);
        // (not one with its top levels left out and a single layer: copies into those levels are blitted into its
        // first, which BC3 cannot take; trimmed, it is small)
        // (hookshot-amd) AMD's drivers sample BC levels wrong when a level's block grid is not level 0's halved: 1365 texels
        // are 342 blocks, but level 2 (341 texels) is 86 blocks, not 342 >> 2 = 85. Ocarina's terrain material arrays
        // (1365 x 1365 x 90) then draw a grid of dark lines along the terrain's seams, worse in the distance (Lichii #448 found
        // it on an RX 6600 XT; an RX 6700 XT here). On AMD such a texture is encoded at the nearest size whose blocks halve
        // evenly down to its 16-texel levels (1365 -> 1536, 683 -> 768; 768 and 1536 stay) and keeps only the levels that
        // halve evenly: the game samples with normalized coordinates, so a resized level covers the same area. Where that
        // would grow it by more than a quarter, or past the scratch, it stays RGBA8. RX_VK_UNEVEN_RGBA8=1: RGBA8 instead of resizing.
        // OFF by default since v2.0.6: in v2.0.5 an RX 6700 XT's GPU time went from 10-13 ms to 70-100 ms a frame in play
        // with it (issue 823, logs of both versions), and AMD players saw rainbow ground (Discord). RX_VK_UNEVEN_BC=0: on
        // (every card); unset or 1: BC3 as in v2.0.4.
        using bc_levels::first_uneven;
        using bc_levels::even_size;
        const bool uneven = first_uneven(x.width, x.height, x.levels) < x.levels;
        static const bool amd_fix = [] {
            if (const char* e = getenv("RX_VK_UNEVEN_BC")) return e[0] == '0';
            return false;
        }();
        static const bool rgba8_instead = getenv("RX_VK_UNEVEN_RGBA8") != nullptr;
        const bool bc_candidate = astc && !(x.skip > x.low_skip && x.layers == 1) && x.type == VK_IMAGE_TYPE_2D &&
                                  x.samples == VK_SAMPLE_COUNT_1_BIT && x.width <= kBcDim && x.height <= kBcDim &&
                                  px * x.layers * 4 >= min_bytes;
        if (bc_candidate && uneven && amd_fix) {
            const uint32_t ew = even_size(x.width, x.levels), eh = even_size(x.height, x.levels);
            const uint32_t el = first_uneven(ew, eh, x.levels);
            const bool resize = ew != x.width || eh != x.height;
            static int n_resized, n_trimmed, n_rgba8;
            static uint64_t mb_saved;
            if (!rgba8_instead && ew <= kBcDim && eh <= kBcDim && ew * 4 <= x.width * 5 && eh * 4 <= x.height * 5 &&
                el >= 1 && bc_ready()) {
                uint64_t epx = 0;
                for (uint32_t l = 0; l < el; l++) epx += (uint64_t)std::max(1u, ew >> l) * std::max(1u, eh >> l);
                mb_saved += (px * x.layers * 4 - epx * x.layers) >> 20;
                int& n = resize ? n_resized : n_trimmed;
                n++;
                if (n <= 4 || (n & (n - 1)) == 0)
                    logf("vk: texture %#llx %ux%u x%u, %u levels: uneven BC block levels on AMD, as BC3 at %ux%u, %u levels "
                         "(%d resized, %d with fewer levels, %d as RGBA8; %llu MB less than RGBA8 so far)",
                         (unsigned long long)t->gpu, x.width, x.height, x.layers, x.levels, ew, eh, el, n_resized, n_trimmed,
                         n_rgba8, (unsigned long long)mb_saved);
                x.width = ew, x.height = eh, x.levels = el;
                x.bc = true, x.bc_resized = resize;
                x.format = VK_FORMAT_BC3_UNORM_BLOCK;
            } else {
                n_rgba8++;
                if (n_rgba8 <= 4 || (n_rgba8 & (n_rgba8 - 1)) == 0)
                    logf("vk: texture %#llx %ux%u x%u, %u levels: uneven BC block levels on AMD, kept as RGBA8 (%d so far)",
                         (unsigned long long)t->gpu, x.width, x.height, x.layers, x.levels, n_rgba8);
            }
        } else if (bc_candidate && bc_ready()) {
            x.bc = true;
            x.format = VK_FORMAT_BC3_UNORM_BLOCK;
            if (bc17) {
                // (TICK-031) BC1 (4 bits a texel) for blocks of 6x6 texels and more (3.6 bits a texel or less) none of whose
                // blocks has alpha, and also opaque 5x5 blocks on <=6.5 GB cards; else BC7 (8): ASTC 4x4's size, alpha kept. RX_VK_ASTC_NO_BC1=1: BC7 for all
                // (Longshot de091ae29 port, RX_VK_ASTC_BC5) blocks all gray (the luminance modes, or gray endpoints) as BC5
                // (8 bits a texel, a quarter of RGBA8: the gray in red, the alpha in green, its sampled views swizzled back),
                // never sRGB (BC5 has no sRGB twin). One read of the storage for both (storage_kinds: remembered by the
                // storage, and by the contents across runs, in the game folder's file)
                x.format = VK_FORMAT_BC7_UNORM_BLOCK;
                static const bool no_bc1 = getenv("RX_VK_ASTC_NO_BC1") != nullptr;
                static const int min_block_px = [] {
                    const uint64_t vram = device_vram_bytes();
                    return (vram && vram <= (6ull << 30) + (512ull << 20)) ? 25 : 36;
                }();
                const bool srgb_astc = d.format >= 0x87 && d.format <= 0x94;   // (texture_view's rule for the ASTC sRGB ones)
                const bool want_bc1 = bc1_ok && !no_bc1 && bw * bh >= min_block_px;
                const bool want_bc5 = bc5_ok && astc_bc5_on() && !srgb_astc;
                if (want_bc1 || want_bc5) {
                    const uint32_t want = (want_bc1 ? kAstcOpaque : 0u) | (want_bc5 ? kAstcGray : 0u);
                    const auto t0 = std::chrono::steady_clock::now();
                    const uint32_t kinds = storage_kinds(t->gpu, t->L.size, (uint32_t)bw, (uint32_t)bh, want);
                    astc_bc_st.scan_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - t0).count();
                    // (Sacrappy's PR 168 review: BC1 first. On a card with BC7, main keeps an opaque block as BC1 (8 bytes a
                    // block) and a non-opaque one as BC7 (16 bytes a block); BC5 is 16 bytes a block too, so testing gray
                    // first doubled the size of the gray opaque textures. BC5 is kept only where the blocks are gray and
                    // BC1 was not taken: it ties BC7 on size and is the smaller fit on quality (gray and alpha, two
                    // channels, no bits spent on blue).)
                    if (want_bc1 && (kinds & kAstcOpaque)) {
                        x.format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
                    } else if (want_bc5 && (kinds & kAstcGray)) {
                        x.format = VK_FORMAT_BC5_UNORM_BLOCK;
                        uint64_t bc5_bytes = 0, rgba8_bytes = 0;
                        for (uint32_t l = 0; l < x.levels; l++) {
                            const uint32_t mw = std::max(1u, x.width >> l), mh = std::max(1u, x.height >> l);
                            bc5_bytes += (uint64_t)((mw + 3) / 4) * ((mh + 3) / 4) * 16 * x.layers;
                            rgba8_bytes += (uint64_t)mw * mh * 4 * x.layers;
                        }
                        const uint64_t saved = rgba8_bytes - std::min(rgba8_bytes, bc5_bytes);
                        const int64_t n = ++st_bc5_made;
                        st_bc5_saved_bytes += (int64_t)saved;
                        if (n <= 4 || n % 200 == 0)
                            logf("vk: texture %#llx %ux%u x%u (ASTC %dx%d): its blocks all gray, BC1 not taken for them, kept as "
                                 "BC5 (%lld so far, %lld MB less than RGBA8, the same as BC7's bytes)",
                                 (unsigned long long)t->gpu, x.width, x.height, x.layers, bw, bh, (long long)n,
                                 (long long)(st_bc5_saved_bytes.load() >> 20));
                    }
                }
                if (x.format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK) astc_bc_st.bc1++;
                else if (x.format == VK_FORMAT_BC5_UNORM_BLOCK) astc_bc_st.bc5++;
                else astc_bc_st.bc7++;
            } else {
                astc_bc_st.bc3++;
            }
        }
    }
    const VkFormatProperties fp = format_props(x.format);
    x.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) x.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImageCreateFlags flags = 0;
    if (depth) {
        x.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    } else if (!is_bc(x.format) && !is_astc(x.format)) {
        // (any format of the class may be a view: attachments and storage where one of them can)
        flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        x.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        if (compute_only_on() && !as_target && !x.sparse && x.samples == VK_SAMPLE_COUNT_1_BIT && (d.flags & NVN_TEXTURE_FLAGS_IMAGE) &&
            !attach_known(t)) {
            x.no_attach = true;
            st_no_attach_made++;
        } else {
            x.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        }
        if (x.samples == VK_SAMPLE_COUNT_1_BIT) x.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    } else {
        // Raw storage views address one compressed block per texel (8 or 16 bytes).
        flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT |
                 VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        const int block_bytes = x.bc ? (half_byte_bc(x.format) ? 8 : 16) : bpb;   // (TICK-031: decoded ASTC as BC1: 8)
        const VkFormat raw = block_bytes == 8 ? VK_FORMAT_R32G32_UINT : VK_FORMAT_R32G32B32A32_UINT;
        VkImageFormatProperties limits{};
        // (asked without STORAGE: AMD's driver checks that against the compressed format and says no, though it makes
        // the image and its raw views (RX 6600 XT, amdvlk); without them the game's BC encoders wrote nowhere and
        // Link's clothes showed stale blocks. If the image is then refused, it is made again without)
        // (RX_VK_BC_STORAGE=0: compressed images without it, as before v2.0.8 on AMD: issue 1278, an RX 6700 XT's GPU time 6-12 ms
        // a frame on v2.0.6 and 60-100 ms on v2.0.11, the game's BC encoders running there since 04675cf being the lead)
        static const bool bc_storage = !getenv("RX_VK_BC_STORAGE") || atoi(getenv("RX_VK_BC_STORAGE")) != 0;
        if (bc_storage && (format_props(raw).optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) &&
            vkGetPhysicalDeviceImageFormatProperties(dev.physical, x.format, x.type, VK_IMAGE_TILING_OPTIMAL,
                x.usage, flags, &limits) == VK_SUCCESS)
            x.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        // (and colour attachment views, raw too: OoT renders the slices of two 64^3 BC4 noise volumes as RGBA16UI targets, one
        // texel a block (53509044401d78d2, while an area loads). Without the usage those views were not made, the volumes
        // stayed zero, and the foliage's dithered LOD crossfade, which reads them, left trees bare at mid distance, #1151.
        // 3D images take the usage on the driver's word for the 2D one: the query does not cover 2D_ARRAY_COMPATIBLE's
        // per-slice attachment views)
        // (issue 144, GTX 1060 3GB, NVIDIA driver 0x914fc000: the driver takes the usage and the views, and the first area's
        // load loses the device inside these draws, both runs, with the checkpoints on 53509044401d78d2; left out (no usage, so
        // no view: draw.cpp's default rule skips the pass) the game plays, with the known cost of #1151: trees bare at mid
        // distance. By default on NVIDIA GPUs without mesh shaders (Pascal and older); RX_VK_BC_RAW_TARGET=1 / 0 decides over it)
        static const bool raw_target = [] {
            const char* e = getenv("RX_VK_BC_RAW_TARGET");
            if (e) return atoi(e) != 0;
            const bool off = dev.props.vendorID == 0x10de && !dev.mesh_shader;
            if (off) logf("vk: BC images are not made raw colour attachments on this GPU (an NVIDIA GPU without mesh shaders: issue 144); "
                          "the noise volumes' pass is left out (RX_VK_BC_RAW_TARGET=1: made)");
            return !off;
        }();
        if (raw_target && (format_props(raw).optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            // (asked with the flags a 3D image is made with below; a refused image is made again without the usage)
            const VkImageCreateFlags asked = flags | (x.type != VK_IMAGE_TYPE_3D ? 0u
                : VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT | (dev.view_2d_of_3d ? VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT : 0u));
            const VkResult r = vkGetPhysicalDeviceImageFormatProperties(dev.physical, x.format, x.type, VK_IMAGE_TILING_OPTIMAL,
                x.usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, asked, &limits);
            if (r == VK_SUCCESS || x.type == VK_IMAGE_TYPE_3D) x.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            static int told;
            if (r != VK_SUCCESS && told++ < 4)
                logf("vk: BC image %ux%ux%u (vk %d) as a raw colour attachment: the driver says %d%s", x.width, x.height, x.depth,
                     (int)x.format, (int)r, x.type == VK_IMAGE_TYPE_3D ? " (3D: taken)" : "");
        }
    }
    if (x.type == VK_IMAGE_TYPE_2D && x.layers >= 6 && x.width == x.height && x.samples == VK_SAMPLE_COUNT_1_BIT)
        flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, x.cube = true;
    if (x.type == VK_IMAGE_TYPE_3D) {
        flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
        if (dev.view_2d_of_3d) flags |= VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT;
    }
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = flags;
    ci.imageType = x.type;
    ci.format = x.format;
    ci.extent = {x.width, x.height, x.depth};
    ci.mipLevels = x.levels;
    ci.arrayLayers = x.layers;
    ci.samples = x.samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = x.usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // (a render target's image, not compressed: from the pool when one of this create info waits there, above)
    const uint64_t pool_key = as_target && !x.sparse && pool_cap() && !is_bc(x.format) && !is_astc(x.format) &&
                                      (x.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
                                  ? pool_key_of(ci)
                                  : 0;
    x.pool_key = pool_key;
    x.ci_key = pool_key ? 0 : image_key(ci);   // (TICK-031: a spare image of the same create info may be taken; the retry below changes it)
    if (x.sparse) {
        ci.flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
        // (the sparse flags and usage within the device's limits for them: extent, levels, layers, samples)
        const auto fits = [&] {
            VkImageFormatProperties ifp{};
            return vkGetPhysicalDeviceImageFormatProperties(dev.physical, ci.format, ci.imageType, ci.tiling, ci.usage,
                                                            ci.flags, &ifp) == VK_SUCCESS &&
                   ci.extent.width <= ifp.maxExtent.width && ci.extent.height <= ifp.maxExtent.height &&
                   ci.extent.depth <= ifp.maxExtent.depth && ci.mipLevels <= ifp.maxMipLevels &&
                   ci.arrayLayers <= ifp.maxArrayLayers && (ci.samples & ifp.sampleCounts);
        };
        // (a compressed one the driver refuses sparse with its raw attachment usage, or then its raw storage usage, the
        // residency query above did not ask about: asked again without it, as a compressed image refused is made below;
        // its raw views are then not made)
        bool ok = fits() ||
                  ((ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && is_bc(x.format) &&
                   (ci.usage &= ~VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, x.usage = ci.usage, fits())) ||
                  ((ci.usage & VK_IMAGE_USAGE_STORAGE_BIT) && is_bc(x.format) &&
                   (ci.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT, x.usage = ci.usage, fits()));
        ok = ok && vkCreateImage(dev.device, &ci, nullptr, &x.image) == VK_SUCCESS;
        if (ok) {
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(dev.device, x.image, &mr);
            uint32_t n = 0;
            vkGetImageSparseMemoryRequirements(dev.device, x.image, &n, nullptr);
            std::vector<VkSparseImageMemoryRequirements> reqs(n);
            vkGetImageSparseMemoryRequirements(dev.device, x.image, &n, reqs.data());
            ok = false;
            for (const auto& r : reqs)
                if (r.formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) x.sparse_req = r, ok = true;
            x.sparse_align = mr.alignment;
            x.sparse_type = UINT32_MAX;
            for (uint32_t i = 0; i < dev.memory.memoryTypeCount && x.sparse_type == UINT32_MAX; i++)
                if ((mr.memoryTypeBits >> i & 1) && (dev.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                    x.sparse_type = i;
            ok = ok && x.sparse_type != UINT32_MAX && x.sparse_align;
            if (!ok) vkDestroyImage(dev.device, x.image, nullptr), x.image = VK_NULL_HANDLE;
        }
        if (!ok) {
            logf("vk: sparse image %ux%u x%u levels %u format %d not made", x.width, x.height, x.layers, x.levels,
                 (int)x.format);
            return nullptr;
        }
        x.tiles.resize((size_t)x.layers * x.levels);
        x.tail_bound.assign(x.layers, 0);
        logf("vk: texture %#llx %ux%u x%u levels %u (NVN %#x): sparse, layers made resident as they are written "
             "(blocks %ux%u, mip tail from level %u, %llu KB%s)",
             (unsigned long long)t->gpu, x.width, x.height, x.layers, x.levels, d.format,
             x.sparse_req.formatProperties.imageGranularity.width, x.sparse_req.formatProperties.imageGranularity.height,
             x.sparse_req.imageMipTailFirstLod, (unsigned long long)(x.sparse_req.imageMipTailSize >> 10),
             x.sparse_req.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT ? ", one for all layers" : " a layer");
    } else if (const bool big = x.bc && big_image_bytes() && [&] {
                   // (TICK-030: big ASTC re-encoded as BC3, written by buffer copies, by its real size: a byte a texel)
                   uint64_t px = 0;
                   for (uint32_t l = 0; l < x.levels; l++)
                       px += (uint64_t)std::max(1u, x.width >> l) * std::max(1u, x.height >> l) * std::max(1u, x.depth >> l);
                   return (half_byte_bc(x.format) ? px / 2 : px) * x.layers >= big_image_bytes();
               }();
               !(pool_key ? pool_take(pool_key, x.image, x.allocation, x.views) : take_spare(ci, x.image, x.allocation)) &&
               (st_pool_made += pool_key != 0, pool_made_note(pool_key, x), true) &&
               !create_image(ci, x.image, x.allocation, big, as_target && !is_bc(x.format) && !is_astc(x.format)) &&
               // (a compressed image refused: made again without its raw attachment usage, then without its raw storage
               // usage, as #1332 does; its raw views are then not made, as before)
               !((ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && is_bc(x.format) &&
                 (ci.usage &= ~VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, x.usage = ci.usage, create_image(ci, x.image, x.allocation, big))) &&
               !((ci.usage & VK_IMAGE_USAGE_STORAGE_BIT) && (is_bc(x.format) || is_astc(x.format)) &&
                 (ci.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT, x.usage = ci.usage, x.ci_key = image_key(ci), create_image(ci, x.image, x.allocation, big)))) {
        static int logged;
        if (logged++ < 16)
            logf("vk: image %ux%ux%u x%u levels %u format %d (NVN %#x) not made (the driver's last error on this thread: %d)", x.width,
                 x.height, x.depth, x.layers, x.levels, (int)x.format, d.format, (int)trace_last_error());
        trace_note(1500, ((uint64_t)x.width << 32) | x.height, ((uint64_t)x.format << 32) | (uint32_t)x.levels);
        return nullptr;
    }
    // what it costs: the level chain's texels
    uint64_t px = 0;
    for (uint32_t l = 0; l < x.levels; l++)
        px += (uint64_t)std::max(1u, x.width >> l) * std::max(1u, x.height >> l) * std::max(1u, x.depth >> l);
    const uint32_t texel = x.bc || is_bc(x.format) ? 1 : astc ? 4 : std::max(1, from ? (from == 3 ? 4 : from == 6 ? 8 : 16) : bpb);
    x.bytes = x.sparse ? 0 : px * x.layers * texel * x.samples;   // (a sparse image's: as its layers are bound)
    if (half_byte_bc(x.format)) x.bytes /= 2;   // (TICK-031: BC1 and BC4, 8 bytes a block)
    if (x.low_skip) {   // (Texture resolution Low: what the levels left out would have taken in this format)
        const uint64_t saved = low_px * texel / (half_byte_bc(x.format) ? 2 : 1);
        st_low_textures++, st_low_saved += saved;
    }
    // (the budget counts what the allocator gave it: the texels' 8% short of that over a scene's 2000 textures, 3228 MB counted for 3504
    // MB held, and a budget of 4035 MB took 4300. RX_VK_COUNT_BY_ESTIMATE=1: the texels)
    static const bool by_estimate = getenv("RX_VK_COUNT_BY_ESTIMATE") != nullptr;
    if (!x.sparse && !by_estimate) x.pad = std::max(x.bytes, allocation_size(x.allocation)) - x.bytes;
    total_bytes += x.bytes + x.pad;
    InitRedirect redirect;   // (a parallel replay's worker: into the earliest open segment's init command buffer)
    // into GENERAL, and cleared (a target the game renders into before writing it all reads zeros, not garbage)
    VkCommandBuffer cmd = upload_cmd();
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = x.image;
    b.subresourceRange = {x.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
    if (depth) {
        const VkClearDepthStencilValue z{0.0f, 0};
        vkCmdClearDepthStencilImage(cmd, x.image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &b.subresourceRange);
    } else if (!is_bc(x.format) && !is_astc(x.format)) {
        const VkClearColorValue z{};
        vkCmdClearColorImage(cmd, x.image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &b.subresourceRange);
    }
    if (!is_bc(x.format) && !is_astc(x.format)) {
        // (the clear finished before anything after it in this command buffer writes the image: the upload of its contents
        // comes right after, a copy into the same image. Two transfer writes with no barrier between them may run in either
        // order; NVIDIA's ran in order, AMD's (a fast clear) landed last, so a texture uploaded in the recording that made it
        // read zeros there. The menus' text is that case: the CPU writes each string's letters into a new R8 texture, which is
        // drawn once into the string's label, so every menu and title text was blank on AMD cards)
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier2(cmd, &di);
    }
    Texture* p = tex.get();
    redirect.done();
    static uint32_t ids;
    p->id = ++ids;
    p->first_seen = frame_no;
    st_made++;
    p->key_layout = key.layout, p->key_cls = key.cls;
    {   // (another image at this storage: what tells them apart; content one renders the other does not see)
        static int told;
        auto [a, e] = by_gpu.equal_range(p->gpu);
        for (auto it = a; it != e && told < 80; ++it) {
            const Texture* o = it->second;
            told++;
            logf("vk: texture #%u at %#llx beside #%u: %ux%ux%u x%u levels %u layout %#x class %#x NVN %#x target %d, "
                 "the other %ux%ux%u x%u levels %u layout %#x class %#x NVN %#x target %d%s",
                 p->id, (unsigned long long)p->gpu, o->id, p->width, p->height, p->depth, p->layers, p->levels,
                 key.layout, key.cls, d.format, d.target, o->width, o->height, o->depth, o->layers, o->levels,
                 o->key_layout, o->key_cls, o->nvn_format, o->d.target, o->gpu_written ? " (rendered)" : "");
        }
    }
    p->ci = ci;   // (Longshot de091ae29 port: its image's create info as made, so bc_remake can make it again of another BC format)
    textures.emplace(key, std::move(tex));
    by_gpu.emplace(p->gpu, p);
    if (write_history_on()) {
        std::lock_guard lk(gpu_wrote_mu);
        gpu_hist.watch(p->id, p->gpu, p->gpu + p->guest_size);
    }
    ledger_mark(p->gpu, p->guest_size, kUseSampled);   // (RX_VK_LEDGER: this storage held a texture)
    watch_tex(p, "made");
    if (remade_log_on()) {   // (one evicted not long ago, made again)
        std::lock_guard lk(evicted_mu);
        auto ev = evicted_at.find(evicted_key(p->gpu, p->width, p->height, p->nvn_format));
        if (ev != evicted_at.end()) {
            const uint64_t ago = frame_no - ev->second.frame;
            if (ago < 600) {
                remade[p] = ago;
                static int told;
                if (told++ < 300)
                    logf("vk: texture #%u %#llx %ux%u NVN %#x made again %llu frames after it was evicted (%s then)", p->id,
                         (unsigned long long)p->gpu, p->width, p->height, p->nvn_format, (unsigned long long)ago,
                         ev->second.rendered ? "rendered" : "not rendered");
            }
            evicted_at.erase(ev);
        }
    }
    static int logged;
    if (logged++ < 40 || textures.size() % 500 == 0 || p->bytes > (64ull << 20))
        logf("vk: texture %#llx %ux%ux%u x%u levels %u NVN %#x -> vk %d%s (%zu textures, %llu MB)",
             (unsigned long long)p->gpu, p->width, p->height, p->depth, p->layers, p->levels, d.format, (int)p->format,
             astc ? " (ASTC decoded)" : "", textures.size(), (unsigned long long)(total_bytes >> 20));
    return p;
}

} // namespace

std::atomic<uint64_t> work_epoch{0};
std::atomic<uint64_t> other_work_by_cmd[64]{};
std::atomic<uint64_t> xfer_work_by_cmd[64]{};
std::atomic<uint64_t> all_work_by_cmd[64]{};   // (TICK-057, vk_work.h)
std::atomic<uint64_t> foreign_work{0};
namespace {
thread_local uint64_t last_barrier_cmd_work = 0, last_barrier_foreign = 0;   // (TICK-057: the command buffer's count at this thread's last full barrier)
// (TICK-057, RX_VK_BARRIER_TRUST / RX_VK_GAME_BARRIER_NARROW) this thread's last barrier of any kind (a full one, or the game's
// narrowed one) and the command buffer's counts then: the trust point
thread_local VkCommandBuffer trust_cmd = VK_NULL_HANDLE;
thread_local uint64_t trust_other = 0, trust_xfer = 0, trust_all = 0, trust_foreign = 0;
std::atomic<int64_t> st_trust_pass_left{0}, st_trust_pass_attach{0}, st_trust_dispatch_left{0}, st_game_narrow{0};
std::atomic<int64_t> st_barriers_left_out_par{0};
// (each thread's own: the display thread's present records barriers too)
thread_local VkCommandBuffer last_barrier_cmd = VK_NULL_HANDLE;   // (the command buffer this thread's last full barrier went into, and the work count then)
thread_local uint64_t last_barrier_epoch = 0;
thread_local uint64_t last_barrier_other = 0, last_barrier_xfer = 0;   // (TICK-016: the command buffer's counts at that barrier)
std::atomic<int64_t> st_barriers_made{0}, st_barriers_left_out{0};
void hz_clear(VkCommandBuffer cmd);   // (GPUPOV: the work recorded since a full barrier, vk_texture.cpp below)
} // namespace
void barrier_stats(int64_t* made, int64_t* left_out) {
    *made = st_barriers_made.load(std::memory_order_relaxed), *left_out = st_barriers_left_out.load(std::memory_order_relaxed);
}

// (hookshot) A full barrier right after another one on the same command buffer, no command that does or orders GPU work in between
// (vk_work.h counts them), orders nothing the first did not: left out. The game's own barrier (end of a pass), then the next pass's
// start barrier, then a dispatch's, were two or three in a row. RX_VK_BARRIER_DEDUPE_OFF=1: all recorded, as before.
// (TICK-057) Inside a parallel replay work_epoch moves with every thread's work, so the dedupe was off there. RX_VK_BARRIER_DEDUPE_PAR=1:
// there the count of the command buffer's own work (vk_work.h all_work_slot: each draw, pass edge, copy, dispatch, barrier and begin
// recorded into it) decides instead. One command buffer is recorded by one thread at a time (Vulkan's rule), and any work another
// thread records into it, or into one sharing its slot, moves the count: the barrier is kept
bool barrier_dedupe_par_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_BARRIER_DEDUPE_PAR");
        const bool v = e && atoi(e) != 0;
        logf("vk: full barriers inside a parallel replay: %s (RX_VK_BARRIER_DEDUPE_PAR)",
             v ? "one right after another on the same command buffer left out" : "all recorded, as before");
        return v;
    }();
    return on;
}
int64_t barriers_left_out_par() { return st_barriers_left_out_par.load(std::memory_order_relaxed); }
bool barrier_trust_on();
// (TICK-061, D6: vk_work.h) a parallel segment's recording starts and ends on this thread
void work_seg_begin() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_WORK_LOCAL");
        const bool v = e && atoi(e) != 0;
        logf("vk: the work counts inside parallel segments: %s (RX_VK_WORK_LOCAL)", v ? "left alone where nothing reads them" : "bumped at every command, as before");
        return v;
    }();
    static const bool skip_all = on && !barrier_dedupe_par_on() && !barrier_trust_on();
    work_seg_local = on;
    work_seg_skip_all = skip_all;
}
void work_seg_end() {
    if (!work_seg_local) return;
    work_seg_local = false, work_seg_skip_all = false;
    work_epoch.fetch_add(1, std::memory_order_relaxed);   // (the segment's work, counted once: see vk_work.h)
}
namespace {
std::atomic<uint64_t>& xfer_slot(VkCommandBuffer c) {
    const uintptr_t v = (uintptr_t)c;
    return xfer_work_by_cmd[((v >> 4) ^ (v >> 10) ^ (v >> 16)) & 63];
}
void note_trust_point(VkCommandBuffer cmd) {
    trust_cmd = cmd;
    trust_other = other_work_slot(cmd).load(std::memory_order_relaxed);
    trust_xfer = xfer_slot(cmd).load(std::memory_order_relaxed);
    trust_all = all_work_slot(cmd).load(std::memory_order_relaxed);
    trust_foreign = foreign_work.load(std::memory_order_relaxed);
}
bool env_on(const char* name) {
    const char* e = getenv(name);
    return e && atoi(e) != 0;
}
} // namespace
// (TICK-057) RX_VK_BARRIER_TRUST=1, off by default: the engine's own pass-start and dispatch barriers trust the game's, inside a
// parallel replay too. Since this thread's last barrier on the command buffer (the trust point), with only draws and pass edges
// recorded there, a pass start orders the previous passes' attachment writes against its own attachment use (an attachment
// barrier, not a drain), or nothing when nothing at all was recorded since; with only draws and dispatches (no copy, clear, update
// or query), a dispatch takes no barrier. What one pass or dispatch writes and the next reads through a shader the game orders with
// its own nvnCommandBufferBarrier, which the console needs as much. Counts by command buffer (vk_work.h): another thread's work in
// one sharing the slot keeps the barrier. TICK-016's RX_VK_PASS_TRUST / RX_VK_DISPATCH_TRUST are the serial-only forerunners
bool barrier_trust_on() {
    static const bool on = [] {
        const bool v = env_on("RX_VK_BARRIER_TRUST");
        logf("vk: the engine's pass-start and dispatch barriers: %s (RX_VK_BARRIER_TRUST)",
             v ? "trust the game's barriers (attachment-only at a pass start after draws, none at a dispatch after draws and dispatches)"
               : "full, as before");
        return v;
    }();
    return on;
}
bool game_barrier_narrow_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_GAME_BARRIER_NARROW");
        const bool v = e ? atoi(e) != 0 : dev.props.vendorID == 0x10de;
        logf("vk: the game's barriers: %s (RX_VK_GAME_BARRIER_NARROW)",
             v ? "ORDER_FRAGMENTS (+ INVALIDATE_TEXTURE) ones wait in the fragment stages only" : "full, as before");
        return v;
    }();
    return on;
}
void trust_stats(int64_t* pass_left, int64_t* pass_attach, int64_t* dispatch_left, int64_t* game_narrow) {
    *pass_left = st_trust_pass_left.load(std::memory_order_relaxed), *pass_attach = st_trust_pass_attach.load(std::memory_order_relaxed);
    *dispatch_left = st_trust_dispatch_left.load(std::memory_order_relaxed), *game_narrow = st_game_narrow.load(std::memory_order_relaxed);
}
// (TICK-057, RX_VK_GAME_BARRIER_NARROW=1) the game's barrier with only ORDER_FRAGMENTS / ORDER_FRAGMENTS_TILED and
// INVALIDATE_TEXTURE (0x12 87 times a frame at the Market; 0x2, 0x4, 0x6, 0x14, 0x16): on the console the fragments after it wait
// for the work before it, and the rest of the pipeline goes on. All the work before, made visible to the fragment-side stages
// after (texture reads included); vertex, task, mesh and compute stages after it do not wait. ORDER_PRIMITIVES (0x1; 0x11 52 a
// frame) orders every stage of the work after it: a full barrier by its definition, kept
void game_fragment_barrier(VkCommandBuffer cmd) {
    st_game_narrow.fetch_add(1, std::memory_order_relaxed);
    GprofSpan gp(cmd, "barrier (the game's, fragments only)");
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
    note_trust_point(cmd);   // (not a full one: last_barrier_cmd stays, and the next full barrier is recorded: work_epoch moved)
}
// ---- (GPUPOV) the work recorded since a full barrier, by what it wrote, and the barriers that separate no hazard ----
// A barrier is needed only if work before it wrote something work after it reads (or writes). The engine records one before
// every pass start, every dispatch and at each of the game's own nvnCommandBufferBarrier: ~380 a frame, and TICK-057's
// RX_VK_TEST_BARRIER_DROP bound says their drains are the one engine-side GPU cost that shows (3050: gpu_ms 19.9 -> 16.8).
// This keeps, per command buffer, what has been WRITTEN into it since its last recorded full barrier:
//  - a pass's colour and depth targets (named: a Texture*);
//  - anything else that writes memory (a dispatch, a copy, a clear, a fill or update, a write-back, or a draw whose program
//    stores to a storage buffer or image): "unknown" here, and a barrier is kept, whatever the rest says.
// A barrier may then be left out when the work it would separate names nothing it writes: the pass about to begin writes
// neither a target written since the last barrier, and the draw about to be recorded samples none of them.
// The elision needs the reads of the work AFTER the barrier, which is why a barrier is decided at the point where they are
// known: at a pass start (the draw's descriptors are built before its pass begins, vk_draw.cpp begin_pass), and at the game's
// own barrier, which is FOLDED (not recorded) and decided by the next barrier of the command buffer, no work in between.
// Command buffers: one thread records a command buffer at a time (Vulkan's rule) and a recording's segments are command
// buffers of their own, submitted in order (vk_replay.cpp), so a thread's own window is the command buffer's window.
int hazard_mode() {
    static const int v = [] {
        const char* env = getenv("RX_VK_BARRIER_HAZARD");
        const int e = env ? atoi(env) : 3;
        const int m = e == 1 ? 1 : e;
        if (m & 1)
            logf("vk: barriers with no hazard (RX_VK_BARRIER_HAZARD=%d): the game's own barriers folded into the next barrier of "
                 "their command buffer", m);
        if (m & 2)
            logf("vk: barriers with no hazard: a pass start's barrier left out when the work since the last recorded one wrote "
                 "nothing it writes and nothing its draw samples");
        return m;
    }();
    return v;
}
bool hazard_mode_on() { return hazard_mode() != 0; }
namespace {
struct HazardWindow {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    struct Written { VkImage image; const Texture* tex; };
    Written written[32];
    int nw = 0;
    bool unknown = false;   // work that writes memory and is not named (see above)
    bool folded = false;    // the game's barrier was left out here: the next barrier decides, no work was recorded since
    // (GPUPOV) a pass start's barrier was left out: written[0, unsafe_bound) has no barrier before the work that follows, so a
    // draw of that pass that reads one of them ends the pass (the barrier is then recorded by the pass it begins):
    // hazard_draw_reads_unordered
    bool unsafe_on = false;
    int unsafe_bound = 0;
};
thread_local HazardWindow hz[4];   // (a recording's own command buffer, its upload buffer: the thread's last few)
thread_local int hz_last = 0;
// stats[kind][what]: kind 0 the game's, 1 pass starts, 2 dispatches, 3 others; what 0 checks, 1 named windows, 2 unknown
// windows, 3 read-after-write hits, 4 elided
std::atomic<int64_t> st_hz[4][5];
std::atomic<int64_t> st_hz_folded{0}, st_hz_kept_after_fold{0};
HazardWindow& hz_for(VkCommandBuffer cmd) {
    for (int i = 0; i < 4; i++)
        if (hz[i].cmd == cmd) return hz[i];
    HazardWindow& w = hz[hz_last];
    hz_last = (hz_last + 1) & 3;
    w.cmd = cmd, w.nw = 0, w.unknown = false, w.folded = false, w.unsafe_on = false, w.unsafe_bound = 0;
    return w;
}
/// A full barrier was recorded into cmd: what came before it is ordered, and the window starts again
void hz_clear(VkCommandBuffer cmd) {
    if (!hazard_mode_on()) return;
    HazardWindow& w = hz_for(cmd);
    w.nw = 0, w.unknown = false, w.folded = false, w.unsafe_on = false, w.unsafe_bound = 0;
}
bool hz_named(const HazardWindow& w, const Texture* t) {
    // (by the image, not the Texture: two textures of one format class share an image (vk_texture.cpp format_class), and a
    // mip or a layer of it is the same image too: a write to any of those is a write this one reads)
    if (!t) return false;
    for (int i = 0; i < w.nw; i++)
        if (w.written[i].tex == t || (t->image && w.written[i].image == t->image)) return true;
    return false;
}
} // namespace
bool hazard_audit_on() {
    static const bool v = getenv("RX_VK_BARRIER_AUDIT") && atoi(getenv("RX_VK_BARRIER_AUDIT")) != 0;
    return v;
}
void hazard_note_xfer(VkCommandBuffer cmd) {
    if (!hazard_mode_on() && !hazard_audit_on()) return;
    if (!cmd) return;
    hz_for(cmd).unknown = true;
}
/// Work that writes memory and is not named: a dispatch, a write-back, a draw whose program stores to memory
void hazard_note_unknown(VkCommandBuffer cmd) {
    if (!cmd) return;
    if (!hazard_mode_on() && !hazard_audit_on()) return;
    hz_for(cmd).unknown = true;
}
void hazard_note_pass(VkCommandBuffer cmd, const Texture* const* color, int n, const Texture* depth) {
    if (!hazard_mode_on() && !hazard_audit_on()) return;
    if (!cmd) return;
    HazardWindow& w = hz_for(cmd);
    for (int i = 0; i < n; i++)
        if (color[i] && !hz_named(w, color[i]) && w.nw < 32) w.written[w.nw++] = {color[i]->image, color[i]};
    if (depth && !hz_named(w, depth) && w.nw < 32) w.written[w.nw++] = {depth->image, depth};
}
/// Whether a barrier before this pass (and the draw it is about to record, which samples tex[0..ns)) may be left out.
/// The audit counts what it found either way (RX_VK_BARRIER_AUDIT=1), the elision is RX_VK_BARRIER_HAZARD's bit 2.
bool hazard_pass_barrier_elidable(VkCommandBuffer cmd, const Texture* const* color, int n, const Texture* depth,
                                  const Texture* const* tex, size_t ns, const char* why) {
    if (!hazard_mode_on() && !hazard_audit_on()) return false;
    HazardWindow& w = hz_for(cmd);
    const int kind = why && strstr(why, "pass start") ? 1 : 3;
    st_hz[kind][0].fetch_add(1, std::memory_order_relaxed);
    if (w.cmd != cmd || (w.nw == 0 && !w.unknown)) {
        // (nothing recorded since the last barrier on this command buffer: the dedupe's case, not this one's)
        return false;
    }
    if (w.unknown) {
        st_hz[kind][2].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    st_hz[kind][1].fetch_add(1, std::memory_order_relaxed);
    bool raw = false;
    for (int i = 0; i < n && !raw; i++)
        raw = color[i] && hz_named(w, color[i]);
    if (!raw && depth) raw = hz_named(w, depth);
    for (size_t i = 0; i < ns && !raw; i++)
        raw = tex[i] && hz_named(w, tex[i]);
    if (raw) {
        st_hz[kind][3].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!(hazard_mode() & 2)) return false;   // (the audit only: what would be left out)
    st_hz[kind][4].fetch_add(1, std::memory_order_relaxed);
    // (the barrier is gone: the images written before it have nothing ordering them against what this pass reads, so a later
    // draw of the pass that reads one of them ends the pass: hazard_draw_reads_unordered)
    w.unsafe_bound = w.nw, w.unsafe_on = true;
    return true;
}
/// A draw of a pass whose start barrier was left out samples one of the images written before it: the pass ends here, and the
/// pass begin that follows records the barrier (its own check now finds the read-after-write). Keeps the elision sound for the
/// reads of a pass's later draws, which the first draw the barrier was decided at does not show.
bool hazard_draw_reads_unordered(VkCommandBuffer cmd, const Texture* const* tex, size_t ns) {
    if (!cmd || (!hazard_mode_on() && !hazard_audit_on())) return false;
    HazardWindow& w = hz_for(cmd);
    if (!w.unsafe_on) return false;
    for (size_t i = 0; i < ns; i++) {
        if (!tex[i]) continue;
        for (int j = 0; j < w.unsafe_bound; j++)
            if (w.written[j].tex == tex[i] || (tex[i]->image && w.written[j].image == tex[i]->image)) {
                st_hz[1][3].fetch_add(1, std::memory_order_relaxed);
                w.unsafe_on = false;
                return true;
            }
    }
    return false;
}
/// The game's own barrier at cmd: left out (folded) when what it would order is named and the next barrier of this command
/// buffer decides instead, with no work in between (RX_VK_BARRIER_HAZARD bit 1). False: record it, as before.
bool hazard_fold_game_barrier(VkCommandBuffer cmd) {
    if (!hazard_mode_on() && !hazard_audit_on()) return false;
    if (!cmd) return false;
    HazardWindow& w = hz_for(cmd);
    st_hz[0][0].fetch_add(1, std::memory_order_relaxed);
    if (w.cmd != cmd) return false;
    if (w.unknown) {
        st_hz[0][2].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    st_hz[0][1].fetch_add(1, std::memory_order_relaxed);   // (a window this barrier could have been folded into)
    if (!(hazard_mode() & 1)) return false;                 // (the audit only: what would be folded)
    if (w.folded) st_hz_kept_after_fold.fetch_add(1, std::memory_order_relaxed);   // (two of the game's in a row: one barrier)
    w.folded = true;
    // (the next barrier of this command buffer takes this one's place: the dedupe must not leave THAT one out as a repeat, which
    // it would with nothing recorded in between. mesh_conv's batch records copies right after the game's barrier and has a
    // barrier of its own (vk_draw.cpp): it is recorded, not deduped)
    last_barrier_cmd = VK_NULL_HANDLE;
    st_hz_folded.fetch_add(1, std::memory_order_relaxed);
    return true;
}
/// The audit's counts, and the game's barriers folded so far
void hazard_stats(int64_t out[4][5], int64_t* folded, int64_t* kept) {
    for (int k = 0; k < 4; k++)
        for (int j = 0; j < 5; j++) out[k][j] = st_hz[k][j].load(std::memory_order_relaxed);
    *folded = st_hz_folded.load(std::memory_order_relaxed);
    *kept = st_hz_kept_after_fold.load(std::memory_order_relaxed);
}

void full_barrier(VkCommandBuffer cmd, const char* why) {
    // (TICK-057, a measurement, never for play: RX_VK_TEST_BARRIER_DROP=1 leaves out the recordings' pass-start, dispatch and the
    // game's own barriers (not the uploads', the write-backs' or a segment's edges). The picture may be wrong: it bounds what the
    // GPU loses to those drains, nothing else)
    // (sprint 5: =1 all three, or a mask: 2 pass starts, 4 dispatches, 8 the game's)
    static const int drop_test = [] {
        const int e = getenv("RX_VK_TEST_BARRIER_DROP") ? atoi(getenv("RX_VK_TEST_BARRIER_DROP")) : 0;
        const int v = e == 1 ? 14 : e;
        if (v) logf("vk: RX_VK_TEST_BARRIER_DROP=%d: %s%s%s barriers left out (a measurement: the picture may be wrong)", e, v & 2 ? "pass-start " : "",
                    v & 4 ? "dispatch " : "", v & 8 ? "the game's" : "");
        return v;
    }();
    if (drop_test && why && (((drop_test & 2) && !strcmp(why, "barrier (pass start)")) || ((drop_test & 4) && !strcmp(why, "barrier (dispatch)")) ||
                             ((drop_test & 8) && !strcmp(why, "barrier (the game's nvnCommandBufferBarrier)")))) {
        st_barriers_left_out.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // (GPUPOV, RX_VK_REC_END_DROP=<mask>, off by default) a barrier at a recording's edge orders nothing inside its command
    // buffer: nothing is recorded before the recording's start barrier or after its end barrier, so a narrower one would be a
    // barrier of the same kind with nothing to drain. What the next submission reads is ordered by the submit's semaphore
    // (device scope) and its fence (host scope), which every recording waits on (vk_replay.cpp submit_recording).
    // 1: the recording-end barriers, 2: the recording-start ones. The answer to "can they be narrowed": nothing is left after
    // them to narrow them FOR: either they go, or their cost is the drain of the write-backs before them.
    static const int rec_edge = [] {
        const int e = getenv("RX_VK_REC_END_DROP") ? atoi(getenv("RX_VK_REC_END_DROP")) : 0;
        if (e) logf("vk: RX_VK_REC_END_DROP=%d: %s%s barriers left out (a measurement: RX_VK_PASS_TIMING's spans say what they cost)",
                    e, e & 1 ? "recording-end " : "", e & 2 ? "recording-start" : "");
        return e;
    }();
    if (rec_edge && why && (((rec_edge & 1) && !strcmp(why, "barrier (recording end)")) ||
                            ((rec_edge & 2) && !strcmp(why, "barrier (recording start)")))) {
        st_barriers_left_out.fetch_add(1, std::memory_order_relaxed);
        hz_clear(cmd);
        return;
    }
    static const bool off = getenv("RX_VK_BARRIER_DEDUPE_OFF") != nullptr;
    const bool par = par_active.load(std::memory_order_relaxed);
    const bool dedupe = !off && !par;   // (a parallel replay's threads share command buffers and the count)
    if (dedupe && cmd == last_barrier_cmd && work_epoch.load(std::memory_order_relaxed) == last_barrier_epoch) {
        st_barriers_left_out.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!off && par && barrier_dedupe_par_on() && cmd == last_barrier_cmd &&
        all_work_slot(cmd).load(std::memory_order_relaxed) == last_barrier_cmd_work &&
        foreign_work.load(std::memory_order_relaxed) == last_barrier_foreign) {
        st_barriers_left_out.fetch_add(1, std::memory_order_relaxed);
        st_barriers_left_out_par.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    st_barriers_made.fetch_add(1, std::memory_order_relaxed);
    GprofSpan gp(cmd, why);   // (RX_VK_PASS_TIMING: what a barrier costs the GPU that has nothing left to wait for)
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
    hz_clear(cmd);   // (GPUPOV: what came before this one is ordered; the window starts again)
    last_barrier_cmd = cmd, last_barrier_epoch = work_epoch.load(std::memory_order_relaxed);
    last_barrier_cmd_work = all_work_slot(cmd).load(std::memory_order_relaxed);   // (TICK-057: with this barrier's own count)
    last_barrier_foreign = foreign_work.load(std::memory_order_relaxed);
    note_trust_point(cmd);   // (TICK-057)
    last_barrier_other = other_work_slot(cmd).load(std::memory_order_relaxed);
    {
        const uintptr_t v = (uintptr_t)cmd;
        last_barrier_xfer = xfer_work_by_cmd[((v >> 4) ^ (v >> 10) ^ (v >> 16)) & 63].load(std::memory_order_relaxed);
    }
}

// (TICK-016, experiments, off by default) The barriers the replay adds at a pass's start and before a dispatch, left out when only
// draws (and, for a dispatch, dispatches) were recorded on this command buffer since the last full barrier: no copy, clear, update or
// query into it (vk_work.h counts them by command buffer). What one pass or dispatch writes and the next reads the game orders itself
// with nvnCommandBufferBarrier, which stays a full barrier. Hyrule Field: RX_VK_PASS_TRUST=1 left out 8 of 74 pass-start barriers a
// frame, RX_VK_DISPATCH_TRUST=1 (with it) 87 of 87 dispatch barriers: 414 -> 325 full barriers a frame, 0.55 -> 0.42 ms of barrier
// spans, fps unchanged (72.6 / 72.6 against 72.6 / 73.9): the drains cost the GPU little, the frame is not limited by them. Left
// off: no gain for the ordering the game may rely on.
void pass_start_barrier(VkCommandBuffer cmd, const char* why) {
    static const bool trust = getenv("RX_VK_PASS_TRUST") != nullptr;
    if (trust && !par_active.load(std::memory_order_relaxed) && cmd == last_barrier_cmd &&
        other_work_slot(cmd).load(std::memory_order_relaxed) == last_barrier_other) {
        st_barriers_left_out.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    full_barrier(cmd, why);
}

void dispatch_barrier(VkCommandBuffer cmd, const char* why) {
    if (barrier_trust_on() && cmd == trust_cmd && xfer_slot(cmd).load(std::memory_order_relaxed) == trust_xfer &&
        foreign_work.load(std::memory_order_relaxed) == trust_foreign) {   // (TICK-057: only draws and dispatches since)
        st_trust_dispatch_left.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    static const bool trust = getenv("RX_VK_DISPATCH_TRUST") != nullptr;
    const uintptr_t v = (uintptr_t)cmd;
    if (trust && !par_active.load(std::memory_order_relaxed) && cmd == last_barrier_cmd &&
        xfer_work_by_cmd[((v >> 4) ^ (v >> 10) ^ (v >> 16)) & 63].load(std::memory_order_relaxed) == last_barrier_xfer) {
        st_barriers_left_out.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    full_barrier(cmd, why);
}

namespace {
thread_local VkCommandBuffer last_pass_end_cmd = VK_NULL_HANDLE;   // (the command buffer this thread's last draw pass ended on, and the work count then)
thread_local uint64_t last_pass_end_epoch = 0;
std::atomic<int64_t> st_pass_relaxed{0};
} // namespace
void note_pass_end(VkCommandBuffer cmd) {
    last_pass_end_cmd = cmd, last_pass_end_epoch = work_epoch.load(std::memory_order_relaxed);
}
int64_t pass_barriers_relaxed() { return st_pass_relaxed.load(std::memory_order_relaxed); }
// (hookshot) RX_VK_GAME_ORDER: a draw pass right after another (nothing recorded between) waits in its fragment stages only
// (pass_start_barrier), and a compute dispatch right after another gets no barrier (vk_draw.cpp dispatch): their order is the
// game's own barriers', as on the console, where the game records nvnCommandBufferBarrier wherever a pass samples what an
// earlier one drew or a dispatch reads what another wrote, and the replay keeps each as a full barrier. A switch between draws
// and compute, the replay's own copies, clears, fills and uniform updates, an indirect dispatch, and the game's barriers keep
// the full barrier. Every pass begin and every dispatch was a full barrier: 2.3 ms of a 9.7 ms GPU frame in Kokiri Forest
// elsewhere, measured. On NVIDIA by default (the game's barriers were placed for an NVIDIA GPU), off on others, where it has
// not run: RX_VK_GAME_ORDER=1 there to try it, 0 off everywhere. RX_VK_PASS_BARRIER=game / full still set the pass part.
bool game_order() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_GAME_ORDER");
        // (0, off, false, no in any case: off; anything else on. main has no shared reader for it, vk_coopmat.cpp's is file-local)
        std::string word = e ? e : "";
        for (char& c : word) c = (char)std::tolower((unsigned char)c);
        const bool off = e && (word.empty() || word == "0" || word == "off" || word == "false" || word == "no");
        const bool v = e ? !off : dev.props.vendorID == 0x10de;
        logf("vk: passes and dispatches right after others ordered by the game's barriers: %s (RX_VK_GAME_ORDER%s)",
             v ? "on" : "off", e ? " set" : v ? "=0: off" : "=1: on");
        return v;
    }();
    return on;
}
void pass_start_barrier(VkCommandBuffer cmd) {
    static const bool game = [] {
        const char* e = getenv("RX_VK_PASS_BARRIER");
        const bool on = e ? !strcmp(e, "game") : game_order();
        if (on) logf("vk: RX_VK_PASS_BARRIER=game: a draw pass right after another, no barrier of the game's between, waits in its fragment stages only");
        return on;
    }();
    if (barrier_trust_on() && cmd == trust_cmd && other_work_slot(cmd).load(std::memory_order_relaxed) == trust_other &&
        foreign_work.load(std::memory_order_relaxed) == trust_foreign) {   // (TICK-057: only draws and pass edges since)
        if (all_work_slot(cmd).load(std::memory_order_relaxed) == trust_all) {   // (nothing since: the barrier before stands)
            st_trust_pass_left.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // (the passes before: their attachment writes ordered before this pass's attachment reads and writes)
        st_trust_pass_attach.fetch_add(1, std::memory_order_relaxed);
        GprofSpan gp(cmd, "barrier (pass start, attachments only)");
        VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        b.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.memoryBarrierCount = 1;
        d.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &d);
        hz_clear(cmd);   // (GPUPOV: the work before waits here, in its attachment stages: the window starts again)
        return;
    }
    if (!game || par_active.load(std::memory_order_relaxed) || cmd != last_pass_end_cmd ||
        work_epoch.load(std::memory_order_relaxed) != last_pass_end_epoch) {
        full_barrier(cmd, "barrier (pass start)");
        return;
    }
    // (the previous pass's writes, all stages, made visible to this pass's fragment-side stages; its vertex, task and mesh stages run
    // as soon as they can, as on the console's GPU)
    st_pass_relaxed.fetch_add(1, std::memory_order_relaxed);
    GprofSpan gp(cmd, "barrier (pass start, fragments)");
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
    hz_clear(cmd);   // (GPUPOV)
    last_barrier_cmd = VK_NULL_HANDLE;   // (not a full one: the next full barrier is not left out after it)
}

/// (longshot d12ddf69b) The upload command buffer flushed (vk_replay.cpp replay_flush_upload) and begun again in place with the same handle: this
/// thread's barrier state names a command buffer that has been reset, so the next full barrier is recorded afresh, not left out as a repeat
bool upload_chunk_flush(VkCommandBuffer cmd) {
    // (not while the parallel replay records the segments: a new image's first layout change is in the init command buffer of the earliest
    // open segment, submitted after this chunk would be, and the chunk would copy into it UNDEFINED; and a segment's chunk would go to the
    // queue before the earlier segments' recordings. Upstream has no parallel replay)
    if (par_active.load(std::memory_order_relaxed) || tl_seg_index >= 0) return false;
    if (!replay_flush_upload(cmd)) return false;
    last_barrier_cmd = VK_NULL_HANDLE;
    trust_cmd = VK_NULL_HANDLE;
    last_pass_end_cmd = VK_NULL_HANDLE;
    descriptors_disturbed();
    full_barrier(cmd);
    return true;
}

void texture_begin_recording(VkCommandBuffer upload, uint64_t value) {
    last_barrier_cmd = VK_NULL_HANDLE;
    trust_cmd = VK_NULL_HANDLE;   // (TICK-057: a new recording trusts nothing before its first barrier)
    last_pass_end_cmd = VK_NULL_HANDLE;   // (a new recording: its command buffers start afresh, whatever their handles held)
    up_cmd = upload;
    if (value != rec_value) epoch++;   // (a submission's parts check a texture's memory once: nothing is collected between)
    rec_value = value;
    up_used = false;
    up_astc_texels = 0;
    memory_table_begin();
    memory_rb_recording_begun();   // (which readback pages its uploads may refresh: memory_rb_refresh)
}
VkCommandBuffer upload_command_buffer() {
    return upload_cmd();
}
void texture_upload_watch(std::atomic<bool>* flag) {
    up_watch = flag;
}
UploadTarget texture_upload_swap(UploadTarget to) {
    const UploadTarget was{up_cmd, up_used};
    up_cmd = to.cmd, up_used = to.used;
    last_barrier_cmd = VK_NULL_HANDLE;   // (a command buffer handle comes round again: its first full barrier is never left out)
    return was;
}
bool texture_rb_refresh_now() {
    if (memory_rb_refresh(up_cmd)) up_used = true;
    return up_used;
}
bool texture_uploads_recorded() {
    if (memory_rb_refresh(up_cmd)) up_used = true;   // (PR 430: readback pages from guest memory, last of the uploads)
    memory_table_flush();   // (vk_memory.cpp: the page table's changes, after this recording's mirror copies)
    if (up_used) full_barrier(up_cmd);   // (before the recording that reads them)
    return up_used;
}

int view_nvn_format(const nvn_tex* t, const nvn_view* v) {
    return v && v->set_format ? v->format : t->d.format;
}
unsigned view_level(const nvn_view* v) {
    return v && v->set_levels ? v->base_level : 0;
}
unsigned image_level(const Texture* tex, unsigned level) {
    return level > tex->skip ? std::min(level - tex->skip, tex->levels - 1) : 0;
}
unsigned view_layer(const nvn_view* v) {
    return v && v->set_layers ? v->min_layer : 0;
}

// (RX_VK_TEX_GET_MEMO, Longshot 4e762a4b2 by siantm "64x2 TexGetMemo", rewritten for this tree; off by default, =1 on, =check each hit is looked up
// the long way too and compared) The texture a descriptor's raw fields found last time, kept by this thread while no texture has gone since
// (texture_destroy_generation: every erase from `textures` is behind a destroy_later, which bumps it). The slow path below works the key from
// exactly these fields, so the same fields are the same key and the same texture
struct TexGetKey {
    uint64_t gpu;
    uint32_t width, height, depth, levels, stride, tiles;
    uint16_t format, target;
    uint8_t samples, linear;
    bool operator==(const TexGetKey& o) const {
        return gpu == o.gpu && width == o.width && height == o.height && depth == o.depth && levels == o.levels && stride == o.stride &&
               tiles == o.tiles && format == o.format && target == o.target && samples == o.samples && linear == o.linear;
    }
};
struct TexGetSlot {
    TexGetKey key;
    Texture* tex;
    uint64_t gen;
};
struct TexGetMemo {
    TexGetSlot slot[64][2];
    uint64_t victim_bits;
};
thread_local TexGetMemo tex_get_memo;
std::atomic<int64_t> st_tgm_hits{0}, st_tgm_checked{0}, st_tgm_bad{0};
int tex_get_memo_mode() {
    static const int m = [] {
        const char* e = getenv("RX_VK_TEX_GET_MEMO");
        if (!e) return 0;   // (off by default: the textures' slot section did not get cheaper, 2.98 -> 2.92 ms Market with it off)
        if (!strcmp(e, "check")) return 2;
        return atoi(e) != 0 ? 1 : 0;
    }();
    return m;
}
inline bool tex_get_key(const nvn_tex* t, TexGetKey& k) {
    const bool linear = nvn_tex_is_linear(&t->d) != 0;
    const int samples = std::max(1, t->d.samples);
    if ((uint32_t)t->d.format > 0xFFFFu || (uint32_t)t->d.target > 0xFFFFu || samples > 0xFF || t->L.tileH > 0xFFFFu || t->L.tileD > 0xFFFFu) return false;
    k.gpu = t->gpu, k.width = t->d.width, k.height = t->d.height, k.depth = t->d.depth, k.levels = t->d.levels;
    k.stride = linear ? t->d.stride : 0;
    k.tiles = linear ? 0 : (uint32_t)t->L.tileH << 16 | (uint32_t)t->L.tileD;
    k.format = (uint16_t)t->d.format, k.target = (uint16_t)t->d.target, k.samples = (uint8_t)samples, k.linear = linear;
    return true;
}
inline uint32_t tex_get_set(const TexGetKey& k) {
    uint64_t h = k.gpu ^ (k.gpu >> 17) ^ (k.gpu >> 33);
    h ^= (uint64_t)k.width * 0x9e3779b97f4a7c15ull;
    h ^= (uint64_t)k.height * 0xbf58476d1ce4e5b9ull;
    h ^= (uint64_t)k.format << 16 | k.target;
    h ^= h >> 30;
    return (uint32_t)h & 63;
}

Texture* texture_get(const nvn_tex* t, bool for_sampling, bool need_attach) {
    PROF_HOT(PROF_TEXGET);
    if (!t || !t->gpu || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return nullptr;
    const int memo_mode = tex_get_memo_mode();
    TexGetKey mk{};
    bool memo_ok = false;
    uint32_t memo_set = 0;
    Texture* memo_hit = nullptr;
    if (memo_mode && tex_get_key(t, mk)) {
        memo_ok = true;
        memo_set = tex_get_set(mk);
        const uint64_t gen = destroy_gens.generation();
        for (int w = 0; w < 2; w++) {
            const TexGetSlot& sl = tex_get_memo.slot[memo_set][w];
            if (sl.tex && sl.gen == gen && sl.key == mk) {
                memo_hit = sl.tex;
                break;
            }
        }
        if (memo_hit && memo_mode == 1 && !(need_attach && memo_hit->no_attach)) return texture_touch(memo_hit, for_sampling);
    }
    const VkFormatInfo fi = vk_format(t->d.format);
    if (fi.format == VK_FORMAT_UNDEFINED) {
        static int seen[256];
        if (t->d.format >= 0 && t->d.format < 256 && seen[t->d.format]++ < 2)
            logf("vk: NVN format %#x has no Vulkan format: its textures are left out", t->d.format);
        return nullptr;
    }
    int bw = 1, bh = 1;
    const int bpb = nvn_block_size(t->d.format, &bw, &bh);
    if (bpb <= 0) return nullptr;
    Key k{};
    k.gpu = t->gpu;
    k.target = (uint32_t)t->d.target;
    // (a cube map and a 2D array of 6 layers over the same storage are one image; MS targets stay apart)
    if (k.target == NVN_TEXTURE_TARGET_CUBEMAP) k.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    if (k.target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY) k.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    if (k.target == NVN_TEXTURE_TARGET_RECTANGLE) k.target = NVN_TEXTURE_TARGET_2D;
    k.width = t->d.width, k.height = t->d.height;
    k.depth = t->d.target == NVN_TEXTURE_TARGET_CUBEMAP ? 6 : t->d.depth;
    if (k.target == NVN_TEXTURE_TARGET_2D) k.depth = 1;
    k.levels = std::max(1u, t->d.levels);
    k.samples = std::max(1, t->d.samples);
    k.layout = nvn_tex_is_linear(&t->d) ? 0x80000000u | (t->d.stride ? t->d.stride : host->tex_linear_stride(&t->d))
                                        : t->L.tileH | t->L.tileD << 4;
    k.cls = format_class(fi.format, t->d.format, bpb, fi.astc);
    Texture* tex;
    auto it = textures.find(k);
    if (it != textures.end() && need_attach && it->second->no_attach) {
        // (QUICK1: a compute-only image bound as a target after all: made again with the usage, and its shape remembered)
        Texture* old = it->second.get();
        {
            std::lock_guard lk(attach_mu);
            attach_seen.insert(attach_key(t));
        }
        st_no_attach_upgraded++;
        static int told;
        if (told++ < 20)
            logf("vk: compute-only image #%u %#llx %ux%u NVN %#x bound as a target: made again with the attachment usage",
                 old->id, (unsigned long long)old->gpu, old->width, old->height, old->nvn_format);
        destroy_later(*old);
        forget_gpu(old);
        textures.erase(it);
        it = textures.end();
    }
    if (it == textures.end()) {
        tex = create(k, t, fi.format, fi.astc, bw, bh, bpb, !for_sampling);
        if (!tex) return nullptr;
        static const int64_t log_from = getenv("RX_VK_LOG_MADE") ? atoll(getenv("RX_VK_LOG_MADE")) : -1;
        static int made_logged;
        if (log_from >= 0 && (int64_t)frame_no >= log_from && made_logged++ < 300) {
            auto [a, e] = by_gpu.equal_range(tex->gpu);
            int others = 0;
            for (auto it = a; it != e; ++it) others += it->second != tex;
            logf("vk: made #%u %#llx %ux%ux%u x%u levels %u NVN %#x target %d tileH %u, first %s; %d other images at it",
                 tex->id, (unsigned long long)tex->gpu, t->d.width, t->d.height, t->d.depth, tex->layers, t->d.levels,
                 t->d.format, t->d.target, t->L.tileH, for_sampling ? "sampled" : "rendered", others);
        }
    } else {
        tex = it->second.get();
    }
    if (memo_ok) {
        if (memo_mode == 2 && memo_hit) {
            const int64_t nchk = st_tgm_checked.fetch_add(1, std::memory_order_relaxed) + 1;
            if (memo_hit != tex && st_tgm_bad.fetch_add(1, std::memory_order_relaxed) < 8)
                logf("vk: TEX_GET_MEMO check: gpu %#llx memo %p, the long way %p", (unsigned long long)t->gpu, (const void*)memo_hit, (const void*)tex);
            if (!(nchk & 0xFFFFF))
                logf("vk: TEX_GET_MEMO check: %lld memo hits compared, %lld differing", (long long)nchk, (long long)st_tgm_bad.load());
        }
        const uint64_t gen = destroy_gens.generation();
        TexGetMemo& m = tex_get_memo;
        int w = -1;
        for (int i = 0; i < 2; i++)
            if (m.slot[memo_set][i].tex && m.slot[memo_set][i].key == mk) w = i;
        if (w < 0) w = (m.victim_bits >> memo_set & 1) ? 1 : 0, m.victim_bits ^= 1ull << memo_set;
        m.slot[memo_set][w] = {mk, tex, gen};
    }
    return texture_touch(tex, for_sampling);
}

/// (ported from Longshot 597c5a4e0) Whether t, listed at gpu, is still that texture with that image: not destroyed since (t is only
/// compared until it is found, so a freed one is never read). Replay thread
bool texture_alive(uint64_t gpu, const Texture* t, VkImage image) {
    auto [a, b] = by_gpu.equal_range(gpu);
    for (auto it = a; it != b; ++it)
        if (it->second == t) return t->image == image;
    return false;
}

uint64_t texture_destroy_generation() {
    return destroy_gens.generation();
}
bool texture_gone_ring_on() {
    static const bool on = getenv("RX_VK_GONE_RING") && atoi(getenv("RX_VK_GONE_RING")) != 0;   // (off by default: TICK-052 not adopted)
    return on;
}
bool texture_kept_since(const Texture* tex, uint64_t from, uint64_t to) {
    return destroy_gens.kept(tex, from, to);
}

uint32_t texture_epoch() {
    return epoch;
}

thread_local bool upload_defer_ok = false;
namespace {
/// (TEXCACHE) The disk cache's key of a whole upload of tex, as upload_astc_gpu works it out (same pieces, same hash); false: not
/// a texture the cache takes
bool bcd_key_of(const Texture& tex, uint64_t& key, uint64_t& size) {
    if (tex.type != VK_IMAGE_TYPE_2D || tex.samples != VK_SAMPLE_COUNT_1_BIT || !astc_ready()) return false;
    if (!astc_batch_on() || !tex.bc || tex.bc_resized || bc_mode(tex.format) == 3) return false;
    const uint64_t total = tex.guest_size;
    const uint64_t layer_size = tex.layers > 1 ? tex.L.layer_size : std::max<uint64_t>(tex.L.layer_size, total);
    const uint64_t tail0 = level_geo(tex, 0).offset;
    if (!total || !layer_size || tail0 >= layer_size || (tail0 & 15) || (layer_size & 15)) return false;
    const uint64_t tail = layer_size - tail0;
    std::vector<uint32_t> layers(tex.layers);
    for (uint32_t i = 0; i < tex.layers; i++) layers[i] = i;
    const uint64_t align0 = std::max<uint64_t>(dev.props.limits.minStorageBufferOffsetAlignment, 4);
    const std::vector<AstcPiece> pieces = astc_pieces(tex, layers, tail, tail0, align0);
    uint64_t h = bcc_fold(bcc_fold(bcc_fold(0x42434361636865ull, (uint64_t)tex.format), (uint64_t)tex.width << 32 | tex.height),
                          (uint64_t)tex.layers << 32 | tex.levels);
    for (const AstcPiece& pc : pieces) {
        h = bcc_fold(h, (uint64_t)pc.level << 32 | pc.layer);
        h = bcc_fold(h, pc.from);
        h = bcc_bytes_hash(h, (const uint8_t*)&pc.pc, sizeof pc.pc);
    }
    std::vector<uint8_t> hs;
    for (size_t k = 0; k < layers.size(); k++) {
        const uint64_t at = (uint64_t)layers[k] * layer_size + tail0;
        if (at >= total) { h = bcc_fold(h, ~0ull); continue; }
        const uint64_t n = std::min(tail, total - at);
        h = bcc_bytes_hash(h, guest_bytes(tex.gpu + at, n, hs), n);
    }
    key = h | 1;
    size = bcc_size(tex, pieces);
    return true;
}
// (TEXCACHE) RX_VK_BC_DISK_HOLD_MS=<ms> (0 by default: never; an experiment): a new ASTC texture whose blocks the disk cache has,
// and not yet read, is held back like the upload budget's deferral (its draws left out) while its record is read before any other,
// up to this long; then it is transcoded. Off: at 400 ms on the main PC's tour it left draws out in 1044 presents, mid-play too (the
// flash detector caught Kakariko's ground and walls missing, flash_5601), and 1028 of 2446 holds timed out and were transcoded anyway
bool bcd_hold(Texture& tex) {
    static const int64_t hold_ns = (int64_t)((getenv("RX_VK_BC_DISK_HOLD_MS") ? atof(getenv("RX_VK_BC_DISK_HOLD_MS")) : 0.0) * 1e6);
    if (!hold_ns || !bcd_on()) return false;
    if (!tex.bcd_keyed) {
        tex.bcd_keyed = true;
        const int64_t t0 = steady_ns();
        uint64_t key = 0, size = 0;
        const bool ok = bcd_key_of(tex, key, size);
        st_bcd_hold_key_ns.fetch_add(steady_ns() - t0, std::memory_order_relaxed);
        if (!ok) return false;
        {
            std::lock_guard lk(bcd_mu);
            if (bcd_pool.count(key)) return false;   // (read already: the upload takes it)
        }
        if (!bcdisk::want_now(key, (uint32_t)size)) return false;   // (not on disk: transcoded as before)
        tex.bcd_key = key, tex.bcd_hold_ns = t0;
        st_bcd_held.fetch_add(1, std::memory_order_relaxed);
    }
    if (!tex.bcd_key) return false;
    {
        std::lock_guard lk(bcd_mu);
        if (bcd_pool.count(tex.bcd_key)) {   // (in: the upload takes it now)
            const int64_t held = steady_ns() - tex.bcd_hold_ns;
            if (held > st_bcd_hold_max_ns.load(std::memory_order_relaxed)) st_bcd_hold_max_ns.store(held, std::memory_order_relaxed);
            tex.bcd_key = 0;
            st_bcd_held_in.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    if (steady_ns() - tex.bcd_hold_ns > hold_ns) {   // (too long: transcoded)
        tex.bcd_key = 0;
        st_bcd_held_out.fetch_add(1, std::memory_order_relaxed);
        if (hold_ns > st_bcd_hold_max_ns.load(std::memory_order_relaxed)) st_bcd_hold_max_ns.store(hold_ns, std::memory_order_relaxed);
        return false;
    }
    if (bcd_hold_last_frame.exchange(frame_no, std::memory_order_relaxed) != frame_no) st_bcd_hold_frames.fetch_add(1, std::memory_order_relaxed);
    return true;
}
}  // namespace
/// (hookshot) Set when this thread's texture_touch held a sampled ASTC texture back (upload_defer): the draw whose
/// descriptor build looked it up is left out of the frame instead of sampling the placeholder (vk_draw.cpp). Only
/// ever set inside a draw's sampled-texture lookups — upload_defer_ok is false everywhere else — and cleared by that
/// draw once its descriptors are built (texture_sample_deferred_take)
thread_local bool tl_sample_deferred = false;
bool texture_sample_deferred() {
    return tl_sample_deferred;
}
bool texture_sample_deferred_take() {
    const bool v = tl_sample_deferred;
    tl_sample_deferred = false;
    return v;
}
namespace {
/// (hookshot) A new ASTC texture a draw samples, met after this frame's uploads took their budget: not uploaded now, the draw
/// samples the placeholder, and the next frame's first look at it uploads it. An area's load made 300-800 ASTC uploads in one
/// frame, 200-600 ms of the replay thread (the "a frame's uploads took" lines); now that is spread over several frames, the
/// textures coming in a few frames late. ASTC only: those are the materials' colour, normal and mask textures; uncompressed
/// ones can be data (height maps, look-up tables) that a frame without would get wrong. RX_VK_UPLOAD_BUDGET_MS=<n>: the
/// budget (40: only an area load's burst; at 8 the ground's streamed textures waited a frame in ordinary play and the ground
/// flickered, Discord 2026-11-09), 0: no deferral, as before.
/// (HeyListen) The budget is the looking-up thread's own upload time this present, not every thread's summed: the parallel replay's
/// segment workers upload side by side, and their sum reached 40 ms when the busiest of them had spent 11-31 ms (the Market's
/// arrival, RX 9070 XT, "vk: deferral:" lines): 300-450 new ASTC textures were held back in a present whose new ASTC uploads took
/// 13-36 ms, and a held one is sampled as the null descriptor (black) until a later present's draw looks it up again, 150-280 ms
/// presents apart while the map loads. RX_VK_UPLOAD_BUDGET_SUM=1: every thread's summed, as before
bool upload_defer(Texture& tex) {
    static const int64_t budget_ns = (int64_t)(getenv("RX_VK_UPLOAD_BUDGET_MS") ? atof(getenv("RX_VK_UPLOAD_BUDGET_MS")) : 40.0) * 1000000;
    static const bool summed = getenv("RX_VK_UPLOAD_BUDGET_SUM") && atoi(getenv("RX_VK_UPLOAD_BUDGET_SUM")) != 0;
    if (!upload_defer_ok || tex.uploaded || !tex.astc || tex.gpu_written) return false;
    if (!bcd_hold(tex)) {   // (TEXCACHE: held anyway while its blocks are read from the disk cache)
        if (!budget_ns) return false;
        const int64_t spent = summed ? frame_upload_ns.load(std::memory_order_relaxed) : tl_upload_frame == frame_no ? tl_upload_ns : 0;
        // (STUT1, RX_VK_UPLOAD_BUDGET_FRAME_MS=<ms>, 0 (off) by default: also once every thread's uploads this present summed reach this,
        // whichever thread looks up: the per-thread budget alone lets each of the parallel replay's workers spend its own 40 ms)
        static const int64_t frame_ns = (int64_t)((getenv("RX_VK_UPLOAD_BUDGET_FRAME_MS") ? atof(getenv("RX_VK_UPLOAD_BUDGET_FRAME_MS")) : 0.0) * 1e6);
        if (spent < budget_ns && (!frame_ns || frame_upload_ns.load(std::memory_order_relaxed) < frame_ns)) return false;
    }
    st_deferred.fetch_add(1, std::memory_order_relaxed), st_deferred_frame.fetch_add(1, std::memory_order_relaxed);
    tex.defer_asks++;
    if (tex.defer_seen != frame_no) {   // (the deferral's age: the distinct textures, and when each was first held back)
        tex.defer_seen = frame_no;
        st_deferred_tex_frame.fetch_add(1, std::memory_order_relaxed);
        if (!tex.defer_frame) {
            tex.defer_frame = frame_no, tex.defer_ns = steady_ns();
            std::lock_guard lk(burst_mu);
            burst.deferred++;
            burst.held[tex.id] = {tex.width, tex.height, tex.layers, tex.nvn_format};
        }
    }
    return true;
}
}  // namespace
Texture* texture_touch(Texture* tex, bool for_sampling) {
    tex->last_frame = frame_no;
    tex->last_value = rec_value;
    if (!for_sampling) return tex;
    if (upload_defer(*tex)) {
        tl_sample_deferred = true;   // (the draw whose build looked this up decides what to do with it)
        return nullptr;
    }
    if (tex->defer_frame) defer_note_done(*tex, true);   // (held back before: it comes in now)
    // contents: from guest memory unless the GPU wrote the image (then it is the content, unless the texture was
    // finalized since and the CPU writes its memory again). What the CPU writes into it after the GPU's write is taken
    // all the same, those ranges alone, the rest staying the GPU's: Eden's texture cache takes a CPU write over the
    // GPU's contents, and MKW's font cache is cleared on the GPU with its glyphs written by the CPU as text appears
    // (the menus were missing every letter added later). Only whole pages of its storage: a write to another variable
    // sharing an edge page once re-uploaded garbage over a drawn LUT (the rainbow sky). Opt-in (RX_VK_CPU_OVER_GPU=1): transient render targets share memory the CPU writes for other things, and took that over their texels, and the menus' letters stayed missing with it.
    if (tex->gpu_written && !tex->released) {
        // (hookshot) and a texture the GPU only cleared: the game's font cache, whose letters the CPU writes as text appears. Its menu text
        // went missing at random (Hookshot issues 40 and 44), whenever the clear reached the image first
        static const bool take = getenv("RX_VK_CPU_OVER_GPU") != nullptr;
        if ((!take && !tex->only_cleared) || tex->checked_epoch == epoch) return tex;
        tex->checked_epoch = epoch;
        static thread_local Ranges cpu, inner;
        if (!texture_dirty(*tex, std::max(tex->upload_gen, tex->gpu_gen), cpu)) return tex;
        const uint64_t first = (0x1000 - (tex->gpu & 0xFFF)) & 0xFFF;
        const uint64_t last = ((tex->gpu + tex->guest_size) & ~0xFFFull) - tex->gpu;
        inner.clear();
        uint64_t bytes = 0;
        for (const auto& r : cpu) {
            const uint64_t a = std::max<uint64_t>(r.first, first), b = std::min<uint64_t>(r.second, last);
            if (a < b) inner.push_back({a, b}), bytes += b - a;
        }
        const uint32_t gen = memory_generation();
        if (!inner.empty() && upload(*tex, &inner)) {
            tex->upload_value = rec_value, tex->upload_seg = tl_seg;
            static int logged;
            if (logged++ < 20)
                logf("vk: texture %#llx %ux%u x%u NVN %#x: %llu KB the CPU wrote after the GPU taken", (unsigned long long)tex->gpu,
                     tex->width, tex->height, tex->layers, tex->nvn_format, (unsigned long long)(bytes >> 10));
        }
        tex->upload_gen = gen;
        return tex;
    }
    {   // (RX_VK_REUPLOAD_DIM=<w>x<h> (debugging): textures that size uploaded whole again every frame: is what a
        // sampled texture misses in guest memory, unseen by the write tracking, or not there at all?)
        static uint32_t rw = 0, rh = 0;
        static const bool parsed = [] {
            if (const char* e = getenv("RX_VK_REUPLOAD_DIM")) sscanf(e, "%ux%u", &rw, &rh);
            return true;
        }();
        (void)parsed;
        static thread_local uint64_t last;
        if (rw && tex->width == rw && tex->height == rh && tex->uploaded && tex->checked_epoch != epoch &&
            last != frame_no) {
            last = frame_no;
            tex->checked_epoch = epoch;
            upload(*tex, nullptr);
            return tex;
        }
    }
    if (tex->uploaded && tex->upload_value == rec_value && tex->upload_seg > tl_seg) {
        // (a parallel replay: uploaded in this submission by a segment after this one, which reads it first in stream
        // order: uploaded again, the same data, in this segment's uploads)
        upload(*tex, nullptr);
        tex->upload_seg = tl_seg;
        return tex;
    }
    if (tex->uploaded && tex->checked_epoch == epoch) return tex;
    tex->checked_epoch = epoch;
    static thread_local Ranges dirty;
    static const bool no_partial = getenv("RX_VK_NO_PARTIAL") != nullptr;   // (A/B: whole re-uploads)
    // (a buffer the GPU wrote over its storage, done since: all of it again; the tiles of MKW's terrain are filled so
    // and stayed the flat placeholder they were made with)
    const uint64_t gpu_dirty = tex->uploaded ? gpu_wrote_into(*tex) : 0;   // (the newest such write's submission, 0: none)
    const bool partial = !no_partial && !gpu_dirty && !tex->image_empty && tex->uploaded && !tex->gpu_written && !tex->released;
    // (a texture the GPU drew and the game finalized: only what the CPU wrote since then. Its memory never got the
    // GPU's texels, and a write before (another variable in the same page) re-uploaded garbage over a drawn LUT:
    // the rainbow sky)
    const uint32_t since = tex->gpu_written && tex->released ? std::max(tex->upload_gen, tex->release_gen) : tex->upload_gen;
    if (tex->gpu_written && tex->released && frame_no > tex->last_written + 60) {
        // (hookshot: one the game finalized, sampled again well after it was drawn: what the eviction keeps them for)
        static std::unordered_set<uint32_t> told;
        if (told.size() < 200 && told.insert(tex->id).second)
            logf("vk: texture #%u %#llx %ux%u x%u NVN %#x the GPU drew, finalized by the game, sampled again at frame %llu (drawn at "
                 "%llu)", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->layers, tex->nvn_format,
                 (unsigned long long)frame_no, (unsigned long long)tex->last_written);
    }
    if (tex->uploaded && !gpu_dirty && !tex->image_empty && !texture_dirty(*tex, since, dirty)) return tex;
    const uint32_t gen = memory_generation();
    // (storage render targets took last, which the CPU has not written since: nothing to upload, the memory holds
    // nothing the GPU's images did not replace. The game's transient heaps move with the dynamic resolution, and a
    // render target sampled before it is rendered at its new address (the culling reads last frame's shadow map)
    // was unswizzled from that memory: 55 MB for the 3072 x 3072 x 3 shadow map, frame after frame. Not "storage
    // the write watch never saw written": the game fills memory before it makes a pool of it.)
    static const bool upload_all = getenv("RX_VK_UPLOAD_ALL") != nullptr;   // (A/B: such storage uploaded too)
    // (hookshot, issue 10) only for a format the GPU can draw into (drawable_format above); RX_VK_RT_SKIP_ANY_FORMAT=1: any, as before
    static const bool any_format = getenv("RX_VK_RT_SKIP_ANY_FORMAT") && atoi(getenv("RX_VK_RT_SKIP_ANY_FORMAT")) != 0;
    uint32_t owned = !tex->uploaded && !upload_all ? gpu_owned_since(tex->gpu, tex->guest_size) : 0;
    if (owned && !any_format && !drawable_format(*tex)) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 30)
            logf("vk: texture #%u %#llx %ux%u NVN %#x is block-compressed: uploaded from memory although render targets used its "
                 "storage", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->nvn_format);
        owned = 0;
    }
    if (owned && !remade_skip_old()) {   // (one evicted that came from memory: uploaded from it again. Above)
        std::lock_guard lk(from_memory_mu);
        auto e = evicted_from_memory.find(evicted_key(tex->gpu, tex->width, tex->height, tex->nvn_format));
        if (e != evicted_from_memory.end() && e->second == tex->guest_size) {
            evicted_from_memory.erase(e);
            owned = 0;
            const uint64_t n = ++st_remade_uploaded;
            if (n <= 20 || n % 100 == 0)
                logf("vk: texture #%u %#llx %ux%u NVN %#x evicted, made again over storage render targets took: uploaded from "
                     "the game's memory (%llu so far)", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height,
                     tex->nvn_format, (unsigned long long)n);
        }
    }
    if (!tex->uploaded && block_reclaim_on()) reclaim_note_upload(*tex);   // (RX_VK_BLOCK_RECLAIM: made again after it?)
    watch_tex(tex, owned ? "sampled, over rendered storage" : "sampled, uploaded");
    if (owned && !texture_dirty(*tex, owned, dirty)) {
        tex->uploaded = true;
        tex->upload_gen = gen;
        watch_tex(tex, "NOT uploaded (over storage the GPU rendered)");
        if (remade_log_on()) {   // (made again after its eviction, and sampled empty)
            std::lock_guard lk(evicted_mu);
            auto r = remade.find(tex);
            if (r != remade.end()) {
                static int told;
                if (told++ < 300)
                    logf("vk: texture #%u %#llx %ux%u NVN %#x, made again %llu frames after its eviction, sampled EMPTY "
                         "(storage the GPU rendered, not uploaded) at frame %llu", tex->id, (unsigned long long)tex->gpu,
                         tex->width, tex->height, tex->nvn_format, (unsigned long long)r->second,
                         (unsigned long long)frame_no);
                remade.erase(r);
            }
        }
        return tex;
    }
    // (HeyListen, HOS_NOACCESS_RAM: a first upload of storage in a pool the game made without CPU access, none of whose pages was
    // ever committed: nobody wrote it, it reads as zeros, and the image was made cleared to zero (non-block-compressed formats
    // stored as they are). Not read: reading it gave every such page a zero page in RAM, 289 MB of render-target storage on a
    // castle walk. Any write since commits its pages (the host's commit on touch, the back end's write-backs), and the storage
    // is then read as before)
    if (!tex->uploaded && !tex->gpu_written && !tex->sparse && !tex->astc && !tex->bc && !is_bc(tex->format) &&
        !is_astc(tex->format) && tex->gpu < (1ull << 40) && noaccess_ram_on()) {
        int widen = 0;
        widened(tex->d.format ? vk_format(tex->nvn_format).format : tex->format, &widen);
        if (!widen && memory_in_noaccess_pool(tex->gpu, tex->guest_size) && memory_all_reserved(tex->gpu, tex->guest_size)) {
            tex->uploaded = true;
            tex->upload_gen = gen;
            static std::atomic<int64_t> skipped{0}, skipped_bytes{0};
            const int64_t k = ++skipped, b = skipped_bytes += (int64_t)tex->guest_size;
            if (k <= 4 || k % 200 == 0)
                logf("vk: texture #%u %#llx %ux%u NVN %#x over reserved storage of a pool without CPU access: left cleared, not read "
                     "(%lld so, %lld MB)", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->nvn_format,
                     (long long)k, (long long)(b >> 20));
            return tex;
        }
    }
    if (partial && getenv("RX_VK_LOG_PARTIAL")) {
        static int logged;
        if (logged++ < 200) {
            char line[512];
            int n = snprintf(line, sizeof line, "vk: partial upload %#llx %ux%ux%u x%u levels %u NVN %#x size %llu flags %#x:",
                             (unsigned long long)tex->gpu, tex->width, tex->height, tex->depth, tex->layers, tex->levels,
                             tex->nvn_format, (unsigned long long)tex->guest_size, tex->d.flags);
            for (size_t i = 0; i < dirty.size() && i < 8 && n < 480; i++)
                n += snprintf(line + n, sizeof line - n, " [%#llx,%#llx)", (unsigned long long)dirty[i].first,
                              (unsigned long long)dirty[i].second);
            logf("%s", line);
        }
    }
    if (!tex->uploaded && tex->gpu >= (1ull << 40) && tex->page_map.empty()) {
        // (a sparse texture's mapping as it is uploaded first: its first check after does not take every page for
        // remapped, which uploaded the course maps twice)
        static thread_local Ranges first;
        texture_dirty(*tex, 0, first);
    }
    // (a sparse image, first or whole: only the storage ever written, not all of its gigabytes)
    const bool sparse_written = tex->sparse && !partial;
    if (sparse_written) texture_dirty(*tex, 0, dirty);
    if (tex->gpu_written) {   // (an image the GPU drew, finalized and sampled again: from guest memory, 400 lines)
        static int logged;
        static std::atomic<int64_t> total{0}, total_finalized{0};   // (the log stops at 400 lines: these count them all)
        uint64_t kb = 0;
        for (const auto& r : dirty) kb += (r.second - r.first) >> 10;
        const int64_t n_all = ++total, n_fin = tex->released ? ++total_finalized : total_finalized.load();
        if (logged >= 400 && n_all % 500 == 0)
            logf("vk: uploads over a drawn image: %lld so far, %lld of them finalized, at present %llu", (long long)n_all,
                 (long long)n_fin, (unsigned long long)(frame_no - 1));
        if (logged++ < 400)
            logf("vk: upload over a drawn image: #%u %#llx %ux%ux%u x%u NVN %#x at present %llu (texture frame %llu), %s, "
                 "%llu KB dirty in %zu ranges%s", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->depth,
                 tex->layers, tex->nvn_format, (unsigned long long)(frame_no - 1), (unsigned long long)frame_no,
                 tex->released ? "finalized" : "live", (unsigned long long)kb, dirty.size(), gpu_dirty ? ", a GPU buffer wrote it" : "");
    }
    if (tl_seg && tex->dry_value == rec_value) {   // (D4: uploaded in a segment although the dry pass marked it written)
        static std::atomic<int64_t> n{0};
        const int64_t k = ++n;
        if (k <= 60 || k % 500 == 0)
            logf("vk: parallel: #%u %#llx %ux%u x%u NVN %#x uploaded in segment %llu after the dry pass marked it written (gpu_written %d, "
                 "released %d, uploaded %d, partial %d; %lld so)", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height,
                 tex->layers, tex->nvn_format, (unsigned long long)tl_seg, (int)tex->gpu_written, (int)tex->released, (int)tex->uploaded,
                 (int)partial, (long long)k);
    }
    const auto up0 = std::chrono::steady_clock::now();
    const bool up_ok = upload(*tex, partial || sparse_written ? &dirty : nullptr);
    {   // (an upload over 15 ms: what it was, 60 of them)
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - up0).count();
        static int slow_logged;
        if (ms > 15.0 && slow_logged++ < 60) {
            uint64_t part = 0;
            if (partial) for (const auto& r : dirty) part += r.second - r.first;
            logf("vk: slow upload %.1f ms: #%u %#llx %ux%ux%u x%u levels %u NVN %#x%s%s, %llu of %llu KB%s", ms, tex->id,
                 (unsigned long long)tex->gpu, tex->width, tex->height, tex->depth, tex->layers, tex->levels,
                 tex->nvn_format, tex->astc ? " ASTC" : "", tex->bc ? (bc_mode(tex->format) == 1 ? " (BC1)" : bc_mode(tex->format) == 2 ? " (BC5)" : bc_mode(tex->format) == 7 ? " (BC7)" : " (BC3)") : "",
                 (unsigned long long)((partial ? part : tex->guest_size) >> 10), (unsigned long long)(tex->guest_size >> 10),
                 tex->uploaded ? " again" : "");
        }
    }
    if (up_ok) {
        if (gpu_dirty) tex->gpu_wrote_seen = gpu_dirty;   // (RX_VK_WRITE_HISTORY: seen once the upload took it; a failed one leaves it for the retry)
        tex->upload_value = rec_value, tex->upload_seg = tl_seg;
        // (its storage joins the submit-time capture: what the game writes into it after a submit is not taken for it)
        // (any size: the capture copies only the pages the CPU wrote, and the big CPU-streamed textures were read as the
        // game had rewritten them a frame or two later. RX_VK_TEX_CAPTURE_MAX_MB=<n>: only up to that, 8 before)
        static const uint64_t cap_max = getenv("RX_VK_TEX_CAPTURE_MAX_MB") ? (uint64_t)atoi(getenv("RX_VK_TEX_CAPTURE_MAX_MB")) << 20 : (2ull << 30);
        if (tex->gpu < (1ull << 40) && tex->guest_size < cap_max) memory_note_texture_upload(tex->gpu, tex->guest_size);
        if (verify_dim().first && tex->width == verify_dim().first && tex->height == verify_dim().second)
            tex->verify_hash = guest_hash(*tex, true);
        if (tex->uploaded) {
            static int logged;
            static std::unordered_map<uint64_t, int> big;
            if (logged++ < 20 || (tex->guest_size > (4u << 20) && big[tex->gpu]++ < 3)) {
                uint64_t part = 0, nz = 0, readable = 0;
                for (const auto& r : dirty) part += r.second - r.first;
                if (partial) {   // (what the CPU wrote: how much of it is not zero, and in which levels)
                    std::vector<uint8_t> b;
                    char lv[96] = "";
                    int lvn = 0;
                    for (const auto& r : dirty) {
                        b.resize((size_t)(r.second - r.first));
                        if (!host->gpu_read(tex->gpu + r.first, b.data(), b.size())) continue;
                        readable += b.size();
                        for (uint8_t c : b) nz += c != 0;
                        for (uint32_t l = 0; l < tex->levels && lvn < 90; l++) {
                            const uint64_t lo = host->tex_level_offset(&tex->d, l);
                            const uint64_t hi = l + 1 < tex->levels ? host->tex_level_offset(&tex->d, l + 1) : tex->guest_size;
                            if (r.first < hi && r.second > lo) lvn += snprintf(lv + lvn, sizeof lv - lvn, " L%u", l);
                        }
                    }
                    logf("vk:   (its written part: %llu of %llu KB readable, %llu bytes not zero; levels%s)",
                         (unsigned long long)(readable >> 10), (unsigned long long)(part >> 10), (unsigned long long)nz, lv);
                }
                logf("vk: texture %#llx %ux%ux%u x%u levels %u NVN %#x (%llu KB of storage) re-uploaded (its memory was "
                     "written; flags %#x): %s, %llu KB of it%s%s", (unsigned long long)tex->gpu, tex->width, tex->height,
                     tex->depth, tex->layers, tex->levels, tex->nvn_format, (unsigned long long)(tex->guest_size >> 10),
                     tex->d.flags, gpu_dirty ? "a GPU write into its storage" : partial ? "what the CPU wrote" : "whole",
                     (unsigned long long)((partial || sparse_written ? part : tex->guest_size) >> 10),
                     tex->gpu_written ? ", over what the GPU wrote" : "", tex->released ? " (finalized since)" : "");
            }
        }
        tex->uploaded = true;
        // (stream PIPE1, RX_VK_TOUCH_FAST: upload_value / upload_seg above are stored before upload_gen; texture_touch_unlocked reads
        // upload_gen first, so one that sees this upload's generation sees its segment too. A compiler barrier on x86)
        std::atomic_thread_fence(std::memory_order_release);
        tex->upload_gen = gen;
        tex->gpu_written = false;
        tex->released = false;
    } else {
        tex->uploaded = true;   // (not retried every draw; a write to its memory tries again)
        tex->upload_gen = gen;
    }
    return tex;
}

bool bc_remake(Texture& t);   // (defined below with texture_for_copy; texture_view's sRGB case calls it)

VkImageView texture_view(Texture* tex, const nvn_tex* t, const nvn_view* v, VkImageViewType type, ViewUse use,
                         VkFormat* format_out, VkFormat force_format) {
    if (!tex) return VK_NULL_HANDLE;
    const int nf = view_nvn_format(t, v);
    VkFormat f = vk_format(nf).format;
    int from = 0;
    f = widened(f, &from);
    const bool depth = is_depth_format(tex->format);
    if (depth || f == VK_FORMAT_UNDEFINED) f = tex->format;
    if (tex->astc) f = (nf >= 0x87 && nf <= 0x94) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    if (tex->bc) {
        if (use != ViewUse::Sample) return VK_NULL_HANDLE;
        if (tex->format == VK_FORMAT_BC5_UNORM_BLOCK) {
            if (f == VK_FORMAT_R8G8B8A8_SRGB && bc_remake(*tex)) {
                // (Sacrappy's PR 168 review: a linear ASTC texture sampled through an sRGB view lost the gamma decode
                // BC7's sRGB view gave, BC5 having no sRGB twin. Made BC7 (the same 16 bytes a block) it keeps it, and
                // its content is uploaded again: the made-again image holds nothing until it is.)
                upload(*tex, nullptr);
                f = (VkFormat)(linear_twin(tex->format) + 1);   // (TICK-031: BC7 UNORM; its sRGB twin is the next format)
            } else {
                f = VK_FORMAT_BC5_UNORM_BLOCK;   // (Longshot de091ae29 port, RX_VK_ASTC_BC5: BC5 has no sRGB twin; its sampled
                                                // views are swizzled below: the gray in red, the alpha in green)
            }
        } else {
            const VkFormat u = linear_twin(tex->format);   // (TICK-031: BC1 / BC3 / BC7 UNORM; its sRGB twin is the next format)
            f = f == VK_FORMAT_R8G8B8A8_SRGB ? (VkFormat)(u + 1) : u;
        }
    }
    if (use == ViewUse::Storage) f = force_format != VK_FORMAT_UNDEFINED ? force_format : storage_view_format(f);
    if (use == ViewUse::Attachment && is_astc(f)) return VK_NULL_HANDLE;
    const uint32_t vl = view_level(v);
    uint32_t level0 = image_level(tex, vl);
    uint32_t nlevels = v && v->set_levels && v->nlevels ? (vl + v->nlevels > tex->skip ? vl + v->nlevels - tex->skip - level0 : 1)
                                                       : tex->levels - level0;
    nlevels = std::clamp<uint32_t>(nlevels, 1, tex->levels - level0);
    const uint32_t total_layers = tex->type == VK_IMAGE_TYPE_3D ? 1 : tex->layers;
    uint32_t layer0 = std::min(view_layer(v), total_layers - 1);
    uint32_t nlayers = v && v->set_layers && v->nlayers ? v->nlayers : total_layers - layer0;
    nlayers = std::clamp<uint32_t>(nlayers, 1, total_layers - layer0);
    VkImageAspectFlags aspect = tex->aspect;
    if (use != ViewUse::Attachment && aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
        aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (use == ViewUse::Attachment) {
        nlevels = 1, nlayers = 1;
        type = tex->type == VK_IMAGE_TYPE_1D ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D;
        // (a slice of a 3D target: a 2D view of it, 2D_ARRAY_COMPATIBLE, the slice as its layer)
        if (tex->type == VK_IMAGE_TYPE_3D) layer0 = std::min(view_layer(v), std::max(1u, tex->depth >> level0) - 1);
    } else if (use == ViewUse::Storage) {
        nlevels = 1;
        if (tex->type == VK_IMAGE_TYPE_3D) type = VK_IMAGE_VIEW_TYPE_3D, layer0 = 0, nlayers = 1;
        else if (type == VK_IMAGE_VIEW_TYPE_2D && nlayers > 1) nlayers = 1;
        else if (type == VK_IMAGE_VIEW_TYPE_1D && nlayers > 1) nlayers = 1;
    }
    // the shader's type over the image's: what Vulkan allows of them
    switch (type) {
    case VK_IMAGE_VIEW_TYPE_1D: case VK_IMAGE_VIEW_TYPE_1D_ARRAY:
        if (tex->type != VK_IMAGE_TYPE_1D) return VK_NULL_HANDLE;
        if (type == VK_IMAGE_VIEW_TYPE_1D) nlayers = 1;
        break;
    case VK_IMAGE_VIEW_TYPE_2D: case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
        if (tex->type == VK_IMAGE_TYPE_1D) return VK_NULL_HANDLE;
        if (tex->type == VK_IMAGE_TYPE_3D) {
            // (a 2D sample instruction over a 3D texture, as Eden's recompiler keeps the instruction's type: its first
            // slice, one level (VK_EXT_image_2d_view_of_3d). MKW reads a 64 x 64 x 64 texture so, which was sampled
            // as the dummy)
            if (use == ViewUse::Sample && dev.view_2d_of_3d) {
                type = VK_IMAGE_VIEW_TYPE_2D, nlevels = 1, layer0 = 0, nlayers = 1;
                break;
            }
            if (use != ViewUse::Attachment) return VK_NULL_HANDLE;
        }
        if (type == VK_IMAGE_VIEW_TYPE_2D) nlayers = 1;
        break;
    case VK_IMAGE_VIEW_TYPE_3D:
        if (tex->type != VK_IMAGE_TYPE_3D) return VK_NULL_HANDLE;
        layer0 = 0, nlayers = 1;
        break;
    case VK_IMAGE_VIEW_TYPE_CUBE: case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
        if (!tex->cube) return VK_NULL_HANDLE;
        if (type == VK_IMAGE_VIEW_TYPE_CUBE) nlayers = 6;
        else nlayers = std::max(6u, nlayers / 6 * 6);
        if (layer0 + nlayers > tex->layers) return VK_NULL_HANDLE;
        break;
    default: break;
    }
    if (tex->type == VK_IMAGE_TYPE_3D && use == ViewUse::Attachment) type = VK_IMAGE_VIEW_TYPE_2D;
    VkComponentMapping cm{};
    if (use == ViewUse::Sample) {
        const nvn_texdesc& d = t->d;
        unsigned sw[4] = {d.swizzle_r, d.swizzle_g, d.swizzle_b, d.swizzle_a};
        if (v && v->set_swizzle)
            for (int i = 0; i < 4; i++) sw[i] = v->swz[i];
        // (X formats read alpha as one)
        switch (nf) {
        case NVN_FORMAT_RGBX8: case NVN_FORMAT_RGBX8SN: case NVN_FORMAT_RGBX8UI: case NVN_FORMAT_RGBX8I:
        case NVN_FORMAT_RGBX16F: case NVN_FORMAT_RGBX16: case NVN_FORMAT_RGBX16SN: case NVN_FORMAT_RGBX16UI:
        case NVN_FORMAT_RGBX16I: case NVN_FORMAT_RGBX32F: case NVN_FORMAT_RGBX32UI: case NVN_FORMAT_RGBX32I:
        case NVN_FORMAT_RGBX8_SRGB: case NVN_FORMAT_BGRX8: case NVN_FORMAT_BGRX8_SRGB:
            for (unsigned& s : sw)
                if (s == NVN_TEXTURE_SWIZZLE_A) s = NVN_TEXTURE_SWIZZLE_ONE;
            break;
        default: break;
        }
        static const bool swap_9e5 = getenv("RX_VK_9E5_SWAP") != nullptr;   // (hookshot, diagnosis: R and B swapped)
        if (swap_9e5 && nf == NVN_FORMAT_RGB9E5F) std::swap(sw[0], sw[2]);
        if (is_bc5(*tex))   // (Longshot de091ae29 port, RX_VK_ASTC_BC5: the image holds the gray in red and the alpha in
                            // green; the game's swizzles asked for its red, green and blue all the gray, and its alpha the
                            // green, so they come to it: any of G or B asked for reads the gray, A the alpha)
            for (unsigned& s : sw)
                s = s == NVN_TEXTURE_SWIZZLE_G || s == NVN_TEXTURE_SWIZZLE_B ? NVN_TEXTURE_SWIZZLE_R
                  : s == NVN_TEXTURE_SWIZZLE_A                               ? NVN_TEXTURE_SWIZZLE_G
                                                                             : s;
        cm = {component(sw[0]), component(sw[1]), component(sw[2]), component(sw[3])};
        static const bool log_swizzle = getenv("RX_VK_LOG_SWIZZLE") != nullptr;   // (hookshot: RGB9E5 and R11G11B10 views)
        static int swizzle_logged;
        if (log_swizzle && nf == NVN_FORMAT_RGB9E5F && swizzle_logged++ < 12)
            logf("vk: sampled view of #%u NVN %#x as vk %d: swizzle %u %u %u %u (descriptor %u %u %u %u, view %d)", tex->id,
                 nf, (int)f, sw[0], sw[1], sw[2], sw[3], d.swizzle_r, d.swizzle_g, d.swizzle_b, d.swizzle_a,
                 v && v->set_swizzle ? 1 : 0);
    }
    uint64_t key = mix((uint64_t)use, (uint64_t)type);
    key = mix(key, (uint64_t)f << 32 | aspect);
    key = mix(key, (uint64_t)level0 << 48 | (uint64_t)nlevels << 32 | (uint64_t)layer0 << 16 | nlayers);
    key = mix(key, (uint64_t)cm.r << 24 | (uint64_t)cm.g << 16 | (uint64_t)cm.b << 8 | cm.a);
    if (format_out) *format_out = f;
    auto it = tex->views.find(key);
    if (it != tex->views.end()) return it->second;
    const VkImageUsageFlags usage = use == ViewUse::Sample ? VK_IMAGE_USAGE_SAMPLED_BIT
                                  : use == ViewUse::Storage ? VK_IMAGE_USAGE_STORAGE_BIT
                                  : depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                          : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    const VkImageView view = make_view(tex, type, f, aspect, level0, nlevels, layer0, nlayers, cm, usage);
    if (!view) {
        static int logged;
        if (logged++ < 16)
            logf("vk: view of texture %#llx (vk %d) as vk %d type %d levels %u+%u layers %u+%u not made",
                 (unsigned long long)tex->gpu, (int)tex->format, (int)f, (int)type, level0, nlevels, layer0, nlayers);
    }
    tex->views[key] = view;
    return view;
}

/// (Longshot de091ae29 port, RX_VK_ASTC_BC1/BC5) A BC1 or BC5 texture the copy or a re-upload now needs another format of:
/// its image is made again of that (BC7: the blocks keep their alpha and colour whatever they are), the old one and its views
/// go once the GPU is done with them, and it is uploaded whole (image_empty, until an upload succeeds). false: no image
/// made, it stays as it was
bool bc_remake(Texture& t) {
    const bool bc1 = is_bc1(t);
    if (!(bc1 || is_bc5(t)) || !t.image || t.sparse) return false;
    if (!(t.ci.format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || t.ci.format == VK_FORMAT_BC5_UNORM_BLOCK)) return false;
    VkImageCreateInfo ci = t.ci;
    ci.format = VK_FORMAT_BC7_UNORM_BLOCK;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    if (!create_image(ci, image, allocation, false, false)) {
        static int told;
        if (told++ < 8)
            logf("vk: %s texture #%u %#llx: no BC7 image could be made of it: it stays so", bc1 ? "BC1" : "BC5", t.id,
                 (unsigned long long)t.gpu);
        return false;
    }
    Dead d{std::max(t.last_value, rec_value), t.image, t.allocation, {}, {}};
    d.memory = t.sparse_chunks;
    d.ci_key = t.ci_key;
    for (auto& kv : t.views)
        if (kv.second) d.views.push_back(kv.second);
    t.views.clear();   // (made again when next asked for)
    dead.push_back(std::move(d));
    destroy_gen_bump(&t);
    total_bytes -= std::min(total_bytes, t.bytes + t.pad);
    t.image = image, t.allocation = allocation, t.format = ci.format, t.ci = ci;
    t.ci_key = t.pool_key ? 0 : image_key(ci);
    t.image_empty = true;
    if (bc1) t.bytes *= 2;   // (BC1's 8 bytes a block become BC7's 16; BC5's were already 16)
    t.pad = std::max<uint64_t>(t.bytes, allocation_size(allocation)) - t.bytes;
    total_bytes += t.bytes + t.pad;
    VkCommandBuffer cmd = upload_cmd();
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {t.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
    const int64_t n = ++st_bc_remake;
    if (n <= 16 || n % 100 == 0)
        logf("vk: %s texture #%u %#llx %ux%u x%u: made BC7 and uploaded whole (its blocks no longer all %s, or a copy into "
             "it; %lld so far)",
             bc1 ? "BC1" : "BC5", t.id, (unsigned long long)t.gpu, t.width, t.height, t.layers, bc1 ? "opaque" : "gray",
             (long long)n);
    return true;
}
/// A BC-kept ASTC texture about to be written or read by a copy: ready to be, a BC1 one staying BC1 (Sacrappy's PR 168
/// review: the copy encodes into it as main did, at 8 bytes a block instead of BC7's 16), a BC5 one made BC7 (its raw
/// blocks give red and green, not its sampled views' gray, and a copy into it would spend the two channels on colour
/// it cannot keep) and uploaded whole
bool texture_for_copy(Texture* tex) {
    // (its content is what its storage holds: nothing but uploads wrote it, every copy into it coming through here first)
    if (is_bc5(*tex)) {
        if (!bc_remake(*tex)) return false;
    } else if (is_bc1(*tex)) {
        if (tex->image_empty && !upload(*tex, nullptr)) return false;   // (a made-again image holds nothing: filled before any copy)
        return true;
    } else if (!tex->image_empty) {   // (else one made again whose upload has failed so far: filled before any copy)
        return true;
    }
    return upload(*tex, nullptr);
}

bool texture_copy_into_bc(VkCommandBuffer cmd, Texture* src, uint32_t src_level, uint32_t src_layer, int sx, int sy,
                          Texture* dst, uint32_t dst_level, uint32_t dst_layer, int dx, int dy, uint32_t w, uint32_t h,
                          uint32_t layers) {
    if (!src || !dst || !dst->bc || !src->astc || !bc_ready() || w > kBcDim || h > kBcDim || (dx & 3) || (dy & 3))
        return false;
    if (is_bc5(*dst)) return false;   // (Longshot de091ae29 port: a BC5 destination is made BC7 by texture_for_copy first; a BC1 one is encoded into as main did, mode 1 of this tree's encoder)
    if (src->bc) {   // (TICK-031: from another BC format: decompressed by a blit into the scratch, encoded again)
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(dev.physical, src->format, &fp);
        if (src->bc_resized || !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) return false;
    }
    // (hookshot-amd) into a resized BC3 image only whole levels, resized as their upload is
    const uint32_t ow = std::max(1u, dst->width >> dst_level), oh = std::max(1u, dst->height >> dst_level);
    if (dst->bc_resized) {
        const uint32_t gl = dst_level + dst->skip;
        const uint32_t gw = std::max(1u, dst->d.width >> gl), gh = std::max(1u, dst->d.height >> gl);
        if (dx || dy || w != gw || h != gh) {
            static int logged;
            if (logged++ < 8)
                logf("vk: a copy into part of resized BC3 texture %#llx (level %u, %d,%d %ux%u of %ux%u) left out",
                     (unsigned long long)dst->gpu, dst_level, dx, dy, w, h, gw, gh);
            return false;
        }
    }
    // (the blocks are copied in with the region's extent: whole 4x4 blocks, or reaching the level's edge. A region of
    // another size, from an ASTC 6x6 or 10x10 source, is left to the copy's other paths)
    if (!dst->bc_resized && (((w & 3) && dx + w != ow) || ((h & 3) && dy + h != oh))) return false;
    if (!bc_scratch_layout(cmd, dst->bc_resized)) return false;
    for (uint32_t l0 = 0; l0 < layers; l0 += bc_layers()) {   // (a run is the scratch's layers)
        const uint32_t n = std::min(bc_layers(), layers - l0);
        full_barrier(cmd);
        const VkImageCopy cp{{VK_IMAGE_ASPECT_COLOR_BIT, src_level, src_layer + l0, n}, {sx, sy, 0},
                             {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, n}, {0, 0, 0}, {w, h, 1}};
        if (src->bc) {
            VkImageBlit bl{};
            bl.srcSubresource = cp.srcSubresource, bl.dstSubresource = cp.dstSubresource;
            bl.srcOffsets[0] = {sx, sy, 0}, bl.srcOffsets[1] = {sx + (int32_t)w, sy + (int32_t)h, 1};
            bl.dstOffsets[1] = {(int32_t)w, (int32_t)h, 1};
            vkCmdBlitImage(cmd, src->image, VK_IMAGE_LAYOUT_GENERAL, bc_scratch, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
        } else {
            vkCmdCopyImage(cmd, src->image, VK_IMAGE_LAYOUT_GENERAL, bc_scratch, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        }
        if (dst->bc_resized)
            bc_encode_resized(cmd, w, h, ow, oh, n, *dst, dst_level, dst_layer + l0);
        else
            bc_encode_into(cmd, w, h, n, *dst, dst_level, dst_layer + l0, dx, dy);
    }
    return true;
}

// ---- what the GPU wrote into textures of virtual pools, back into their memory ----
// MK World draws its course maps' tiles (the terrain's height and material maps, 16384 x 16384 R8, 8192 x 8192 R16
// and RG16, sparse in virtual pools) into small 512 x 512 render targets in virtual pools of their own, finalizes
// those, unmaps their pools and maps the physical pages into the course map: on the console the texels are in that
// memory. Here they were only in the small targets' images, the course maps read zeros, and the terrain they shape
// was missing in places (ground drawn nowhere, the sky through it, snow left floating). Before virtual pages are
// unmapped or remapped (nvnMemoryPoolMapVirtual, nvnMemoryPoolFinalize: host/nvn_native.c), the textures the GPU
// wrote there are read back and written into their memory, block linear: the course maps then upload the tiles as
// they are mapped. The same when the CPU is about to read memory the GPU may have written (nvnMemoryPoolInvalidate-
// MappedRange, nvnBufferInvalidateMappedRange): MK World reads back a 1 x 1 RGBA32F texture its GPU computes (the
// scene's luminance), which was never in memory. RX_VK_NO_VMAP_FLUSH=1: off.
namespace {
constexpr uint64_t kFlushMax = 16ull << 20;   // (the small ones: render targets that size and more are not)
std::mutex vw_mu;
std::map<uint64_t, uint64_t> vw;   // (storage start -> end of the GPU-written textures of virtual pools that may be flushed)
bool flushable(const Texture& t) {
    if (!t.guest_size || t.guest_size > kFlushMax || t.astc || t.bc || t.sparse || t.skip ||
        t.samples != VK_SAMPLE_COUNT_1_BIT || t.aspect != VK_IMAGE_ASPECT_COLOR_BIT || t.bpb <= 0 || !t.image ||
        (nvn_tex_is_linear(&t.d) && (t.levels != 1 || t.type == VK_IMAGE_TYPE_3D)))   // (linear: one level, rows)
        return false;
    int from = 0;
    widened(t.d.format ? vk_format(t.nvn_format).format : t.format, &from);
    return !from;   // (the image's texels as the storage's: no 3-byte formats kept as four)
}
void vw_note(Texture& t) {
    static const bool off = getenv("RX_VK_NO_VMAP_FLUSH") != nullptr;
    if (off || t.vw_listed || !flushable(t)) return;
    std::lock_guard lk(vw_mu);
    uint64_t& end = vw[t.gpu];
    end = std::max(end, t.gpu + t.guest_size);
    t.vw_listed = true;
}
void vw_forget(const Texture& t) {   // (the entry goes; other listed textures at that start stay listed)
    if (!t.vw_listed) return;
    std::lock_guard lk(vw_mu);
    vw.erase(t.gpu);
    auto [a, b] = by_gpu.equal_range(t.gpu);
    for (auto it = a; it != b; ++it)
        if (it->second != &t && it->second->vw_listed) {
            uint64_t& end = vw[t.gpu];
            end = std::max(end, t.gpu + it->second->guest_size);
        }
}
// (a command buffer of its own for the read-backs, submitted and waited for at once)
VkCommandPool rb_pool = VK_NULL_HANDLE;
VkCommandBuffer rb_cmd = VK_NULL_HANDLE;
VkFence rb_fence = VK_NULL_HANDLE;
// (a read-back whose wait timed out: still on the GPU, its command buffer and fence in use until rb_fence signals. rb_lost:
// a wait failed otherwise, the device lost: no read-back from then on, and none waited for. Ported from Longshot b8d2b04e, #553)
bool rb_pending = false, rb_lost = false;
bool readback_begin() {
    if (rb_lost) return false;
    if (rb_pending) {
        const VkResult r = vkWaitForFences(dev.device, 1, &rb_fence, VK_TRUE, 0);
        if (r == VK_TIMEOUT) return false;
        rb_pending = false, rb_lost = r != VK_SUCCESS;
        if (rb_lost) return false;
    }
    if (!rb_pool) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = dev.queue_family;
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &rb_pool) != VK_SUCCESS) return rb_pool = VK_NULL_HANDLE, false;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = rb_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkAllocateCommandBuffers(dev.device, &ai, &rb_cmd) != VK_SUCCESS ||
            vkCreateFence(dev.device, &fi, nullptr, &rb_fence) != VK_SUCCESS) {
            // (made again next time, not used half made: a null rb_cmd or rb_fence with rb_pool set)
            vkDestroyCommandPool(dev.device, rb_pool, nullptr);
            rb_pool = VK_NULL_HANDLE, rb_cmd = VK_NULL_HANDLE, rb_fence = VK_NULL_HANDLE;
            return false;
        }
    }
    vkResetCommandPool(dev.device, rb_pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return vkBeginCommandBuffer(rb_cmd, &bi) == VK_SUCCESS;
}
bool readback_submit_wait() {
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (the copies' writes, for the host)
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    b.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(rb_cmd, &d);
    if (vkEndCommandBuffer(rb_cmd) != VK_SUCCESS) return false;
    VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cb.commandBuffer = rb_cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cb;
    vkResetFences(dev.device, 1, &rb_fence);
    {
        late_fix_wait_unlocked();   // (TICK-060: a pending late fix waited for outside the queue's lock)
        std::lock_guard qk(dev.present_mu);   // (one queue: submits and presents take turns)
        queue_flush_locked();
        vk_tl_note("tex-rb-submit+");
        if (vkQueueSubmit2(dev.queue, 1, &si, rb_fence) != VK_SUCCESS) return false;
        vk_tl_note("tex-rb-submit-");
    }
    const VkResult r = vkWaitForFences(dev.device, 1, &rb_fence, VK_TRUE, 5000000000ull);
    rb_pending = r == VK_TIMEOUT, rb_lost = r != VK_SUCCESS && r != VK_TIMEOUT;
    return r == VK_SUCCESS;
}
/// A texture's write-back: its image's levels and layers read back, swizzled as the storage lays them out, and written into
/// its memory within [clip_lo, clip_hi). The GPU half (flush_record) goes into rb_cmd, the CPU half (flush_finish) runs once
/// the read-back completed: flush_textures does a batch of them with one submission and one wait. Each wait drains the
/// queue, and the retirement sweep wrote back hundreds one by one at a scene load (seconds of stall)
struct Flush {
    Texture* t;
    uint64_t clip_lo, clip_hi;
    struct Part { uint32_t level, layer; uint64_t at, n; LevelGeo g; };
    std::vector<Part> parts;
    uint64_t total = 0;
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    bool ok = false;
    bool busy = false;   // (not written back: a read-back is still on the GPU (rb_pending), to be tried again later)
    bool only_untouched = false;   // (drawn_writeback.h: only into memory still all zero, or holding its own last write-back)
    bool touched = false;          // (and it was neither, or a guest thread wrote it during the write: the CPU's, nothing written)
    uint64_t written_hash = 0;     // (and when written: the hash of its memory as the write left it)
};
// (cached host memory, which the CPU reads: the sequential-write kind is write-combined, or VRAM behind the BAR, and every read
// of it by the unswizzle goes over PCIe uncached. RX_VK_FLUSH_UNCACHED=1: as before)
bool flush_uncached() {
    static const bool uncached = getenv("RX_VK_FLUSH_UNCACHED") != nullptr;
    return uncached;
}
/// The copies of f's image into a staging buffer of its own, recorded into cmd (rb_cmd, begun by the caller, when none is
/// given); false: nothing recorded
bool flush_record(Flush& f, VkCommandBuffer cmd = VK_NULL_HANDLE) {
    if (!cmd) cmd = rb_cmd;
    Texture& t = *f.t;
    const uint32_t layers = t.type == VK_IMAGE_TYPE_3D ? 1 : t.layers;
    for (uint32_t level = 0; level < t.levels; level++) {
        const LevelGeo g = level_geo(t, level);
        for (uint32_t layer = 0; layer < layers; layer++) {
            const uint64_t n = (uint64_t)g.tw * g.th * g.td * (uint64_t)t.bpb;
            f.parts.push_back({level, layer, f.total, n, g});
            f.total += (n + 15) & ~15ull;
        }
    }
    if (!f.total) return f.ok = false;
    MemKindScope mem_kind_(MemKind::Readback);   // (TICK-038: RX_VK_RES_LOG)
    if (!(flush_uncached() ? create_buffer(f.total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, f.buf, f.alloc, &f.map)
                           : create_buffer_cached(f.total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, f.buf, f.alloc, &f.map)) || !f.map) {
        if (f.buf) destroy_buffer(f.buf, f.alloc);
        f.buf = VK_NULL_HANDLE, f.alloc = nullptr, f.map = nullptr;
        return f.ok = false;
    }
    std::vector<VkBufferImageCopy> c;
    for (const Flush::Part& p : f.parts) {
        VkBufferImageCopy r{};
        r.bufferOffset = p.at;
        r.bufferRowLength = p.g.tw * (uint32_t)t.block_w;
        r.bufferImageHeight = p.g.th * (uint32_t)t.block_h;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, p.level, t.type == VK_IMAGE_TYPE_3D ? 0 : p.layer, 1};
        r.imageExtent = {p.g.w, p.g.h, p.g.d};
        c.push_back(r);
    }
    vkCmdCopyImageToBuffer(cmd, t.image, VK_IMAGE_LAYOUT_GENERAL, f.buf, (uint32_t)c.size(), c.data());
    return f.ok = true;
}
/// [gpu, gpu + n) of guest memory from `from` to `to`, only where it still holds `from` (drawn_writeback::swap_words; went
/// and only as there, n bytes each): false when a guest thread wrote some of it meanwhile, or it is not mapped
bool guest_swap(uint64_t gpu, const uint8_t* from, const uint8_t* to, uint64_t n, uint8_t* went = nullptr,
                const uint8_t* only = nullptr) {
    bool all = true;
    for (uint64_t at = 0; at < n;) {
        uint64_t avail = 0;
        uint8_t* p = host->gpu_ptr(gpu + at, &avail);
        if (!p || !avail) {
            all = false;
            break;
        }
        const uint64_t k = std::min(avail, n - at);
        all &= drawn_writeback::swap_words(p, from + at, to + at, (size_t)k, went ? went + at : nullptr, only ? only + at : nullptr) == 0;
        host->mark_written(p, k);   // (as host->gpu_write does: the soft write watch)
        at += k;
    }
    return all;
}
/// The CPU half, once the batch's read-back completed (gpu_ok) or failed: the texels into the texture's memory, the buffer freed
bool flush_finish(Flush& f, bool gpu_ok) {
    using Part = Flush::Part;
    Texture& t = *f.t;
    const uint64_t clip_lo = f.clip_lo, clip_hi = f.clip_hi, total = f.total;
    const std::vector<Part>& parts = f.parts;
    void* map = f.map;
    bool ok = f.ok && gpu_ok;
    if (ok && !flush_uncached()) invalidate_mapped(f.alloc, total);
    // (only_untouched: the memory as it is now, whatever the page generations know of it yet. The texels are staged
    // against this snapshot and go in at the end, compared with it word by word: publish below)
    std::vector<uint8_t> was, staged;
    struct Piece { uint64_t gpu, at, n; };   // (staged[at, at + n) for guest memory at gpu)
    std::vector<Piece> pieces;
    if (ok && f.only_untouched) {
        was.resize((size_t)t.guest_size);
        if (!host->gpu_read(t.gpu, was.data(), was.size()) || !drawn_writeback::may_write(was.data(), was.size(), t.written_back_hash))
            ok = false, f.touched = true;
    }
    if (ok && total <= 64) {   // (RX_VK_LOG_TINY_FLUSH=1: the values of tiny ones, 400 lines: a 1 x 1 luminance)
        static const bool log_tiny = getenv("RX_VK_LOG_TINY_FLUSH") != nullptr;
        static int logged;
        if (log_tiny && logged++ < 400) {
            const float* f = (const float*)map;
            const uint32_t* u = (const uint32_t*)map;
            logf("vk: tiny write-back #%u %#llx NVN %#x: %g %g %g %g (%08x %08x %08x %08x)", t.id, (unsigned long long)t.gpu,
                 t.nvn_format, f[0], f[1], f[2], f[3], u[0], u[1], u[2], u[3]);
        }
    }
    // (hookshot) pages the CPU wrote after the GPU last wrote the texture keep the CPU's bytes: on the console the GPU's
    // writes are in memory as it renders, and a later CPU write is what is there. OoT reuses a render target's memory
    // for scene data and then invalidates a range of it: this wrote the whole texture back over that data, and its
    // SceneLowPriority thread read texels as pointers (an access violation at 0xffffffffffffffff)
    std::vector<std::pair<uint64_t, uint64_t>> cpu_runs;   // (offsets from t.gpu)
    if (ok && t.gpu < (1ull << 40)) memory_written_runs(t.gpu, t.guest_size, t.gpu_gen, cpu_runs);
    uint64_t kept_cpu = 0;
    // (and only into the pages being remapped: those are what the texture's content would be lost from. The rest of it stays where
    // the game may have put other things since. The watch above does not catch all of those: OoT's SceneLowPriority crash, walking
    // in Kokiri Forest, was texels landing right beside the remapped pages, on scene data)
    const auto write_back = [&](uint64_t whole_gpu, const uint8_t* whole_src, uint64_t whole_n) {
        const uint64_t from = std::max(whole_gpu, clip_lo), to = std::min(whole_gpu + whole_n, clip_hi);
        if (from >= to) return true;
        const uint64_t gpu = from, n = to - from;
        const uint8_t* src = whole_src + (from - whole_gpu);
        const uint64_t lo = gpu - t.gpu, hi = lo + n;
        bool w = true;
        const auto put = [&](uint64_t off, const uint8_t* bytes, uint64_t len) {
            if (!f.only_untouched) return host->gpu_write(t.gpu + off, bytes, len) != 0;
            pieces.push_back({t.gpu + off, staged.size(), len});
            staged.insert(staged.end(), bytes, bytes + len);
            return true;
        };
        uint64_t at = lo;
        for (const auto& [a, b] : cpu_runs) {
            if (b <= at) continue;
            if (a >= hi) break;
            if (a > at) w &= put(at, src + (at - lo), a - at);
            kept_cpu += std::min(b, hi) - std::max(a, at);
            at = std::max(at, b);
            if (at >= hi) break;
        }
        if (at < hi) w &= put(at, src + (at - lo), hi - at);
        return w;
    };
    // (only_untouched) the staged texels into memory: the snapshot once more, since the unswizzle took its time, then
    // each word only where it still is as the snapshot has it. A word a guest thread wrote meanwhile stays, and then
    // the words that did go in (those only) come out again: either all of the texture's texels are in its memory, or
    // the memory is as the guest has it
    const auto publish = [&] {
        if (!ok || !f.only_untouched) return;
        std::vector<uint8_t> again(was.size());
        bool same = host->gpu_read(t.gpu, again.data(), again.size()) && again == was;
        if (same) {
            std::vector<uint8_t> went(staged.size());   // (the bytes that went in: the undo takes out those only)
            for (const Piece& p : pieces)
                same &= guest_swap(p.gpu, was.data() + (p.gpu - t.gpu), staged.data() + p.at, p.n, went.data() + p.at);
            if (!same)
                for (const Piece& p : pieces)
                    guest_swap(p.gpu, staged.data() + p.at, was.data() + (p.gpu - t.gpu), p.n, nullptr, went.data() + p.at);
        }
        if (!same) {
            ok = false, f.touched = true;
            return;
        }
        for (const Piece& p : pieces) std::memcpy(again.data() + (p.gpu - t.gpu), staged.data() + p.at, (size_t)p.n);
        f.written_hash = drawn_writeback::hash(again.data(), again.size());
    };
    const auto log_kept = [&] {
        static int logged;
        if (kept_cpu && logged++ < 20)
            logf("vk: write-back of #%u %#llx: %llu KB the CPU wrote since the GPU kept", t.id, (unsigned long long)t.gpu,
                 (unsigned long long)(kept_cpu >> 10));
    };
    if (ok && nvn_tex_is_linear(&t.d)) {   // (a linear texture: its rows at the stride, one level)
        const uint64_t stride = t.d.stride ? t.d.stride : host->tex_linear_stride(&t.d);
        for (const Part& p : parts) {
            const uint64_t row = (uint64_t)p.g.tw * (uint64_t)t.bpb;
            const uint64_t base = (uint64_t)p.layer * t.L.layer_size;
            for (uint32_t y = 0; y < p.g.th; y++) {
                const uint64_t off = base + (uint64_t)y * stride;
                if (off + row > t.guest_size) break;
                if (!write_back(t.gpu + off, (const uint8_t*)map + p.at + (uint64_t)y * row, row)) ok = false;
            }
        }
        publish();
        log_kept();
        if (f.buf) destroy_buffer(f.buf, f.alloc);
        return ok;
    }
    if (ok) {
        std::vector<uint8_t> sw;
        for (const Part& p : parts) {
            const uint64_t at = t.gpu + p.g.offset + (uint64_t)p.layer * t.L.layer_size;
            if (p.g.offset + (uint64_t)p.layer * t.L.layer_size >= t.guest_size) continue;
            const uint64_t span = std::min<uint64_t>(p.g.swizzled, t.guest_size - p.g.offset - (uint64_t)p.layer * t.L.layer_size);
            sw.assign(std::max<uint64_t>(p.g.swizzled, span), 0);
            // (what is there: the padding between texels kept)
            if (f.only_untouched) std::memcpy(sw.data(), was.data() + (at - t.gpu), (size_t)span);
            else host->gpu_read(at, sw.data(), span);
            Tegra::Texture::SwizzleTexture(std::span<uint8_t>(sw.data(), sw.size()),
                                           std::span<const uint8_t>((const uint8_t*)map + p.at, p.n), (u32)t.bpb, p.g.tw,
                                           p.g.th, p.g.td, p.g.tile_h, p.g.tile_d, 1);
            if (!write_back(at, sw.data(), span)) ok = false;   // (marks the pages written: textures over them upload)
        }
        publish();
        log_kept();
    }
    if (f.buf) destroy_buffer(f.buf, f.alloc);
    return ok;
}
/// A batch of write-backs: one submission and one wait for all of them
void flush_textures(std::vector<Flush>& fs) {
    bool any = false;
    const bool begun = readback_begin();
    if (begun) {
        full_barrier(rb_cmd);   // (after what the submissions before wrote)
        for (Flush& f : fs) any |= flush_record(f);
    } else {
        for (Flush& f : fs) f.ok = false;
    }
    const bool gpu_ok = any && readback_submit_wait();
    if (any && !gpu_ok) {
        // (the read-back did not complete: its 5 s wait, which also covers what queue_flush_locked just submitted, or a submit
        // that failed. The copies may still be writing into the staging buffers, so they are not freed here: they go the way a
        // destroyed image does, once a submission made after this one is done. The batch's write-backs are lost, as a single
        // one's was before)
        static int logged;
        if (logged++ < 8)
            logf("vk: a batch of %zu texture write-backs did not complete in time: not written back, its staging buffers kept "
                 "until the GPU is past them", fs.size());
        for (Flush& f : fs) {
            // (and the images they copy from, by the same rule: evicted now, their end waits for the copy too (Longshot 08fffc2d, #554))
            f.t->last_value = std::max(f.t->last_value, rec_value + 1);
            if (f.buf) {
                Dead d{rec_value + 1, VK_NULL_HANDLE, nullptr, {}, {}};
                d.buffer = f.buf, d.buffer_alloc = f.alloc;
                dead.push_back(std::move(d));
                f.buf = VK_NULL_HANDLE, f.alloc = nullptr, f.map = nullptr;
            }
        }
    }
    const bool busy = rb_pending && (!begun || (any && !gpu_ok));   // (this batch's wait timed out, or one before it is still running)
    for (Flush& f : fs) f.ok = flush_finish(f, gpu_ok), f.busy = busy && !f.ok;
}
bool flush_texture(Texture& t, uint64_t clip_lo, uint64_t clip_hi) {
    std::vector<Flush> one;
    one.push_back(Flush{&t, clip_lo, clip_hi});
    flush_textures(one);
    return one[0].ok;
}
// (hookshot) Small mip-chained textures the GPU drew in one frame: their texels into their memory, from two frames later
// (drawn_writeback.h has the rule and why: OoT copies a drawn terrain tile's memory on the CPU, and the copy was all
// zero). Nothing waits for the GPU: a frame's batch has its copies recorded with the present's uploads, and a later
// frame writes the texels once the GPU is past that recording (a wait here took the frame 3 to 8 ms, and 232 ms behind
// an area load's uploads). RX_VK_NO_DRAWN_WRITEBACK=1: as before
std::mutex drawn_mu;
std::vector<std::pair<uint64_t, Texture*>> drawn_noted;   // (storage, texture: drawn_mu)
struct DrawnBatch {
    uint64_t value;   // (the recording its copies are in)
    uint64_t frame;
    std::vector<Flush> fs;
    struct Was { uint32_t id; uint64_t last_written; };   // (each texture as it was then: the same one, not drawn since)
    std::vector<Was> was;
};
std::deque<DrawnBatch> drawn_batches;
constexpr size_t kDrawnBatches = 4;   // (open at once: with the GPU that far behind, the textures due wait)
bool drawn_writeback_on() {
    static const bool on = !env_on("RX_VK_NO_DRAWN_WRITEBACK");
    return on;
}
void drawn_writeback_note(Texture* tex) {
    if (tex->writeback_noted || !drawn_writeback_on() || !drawn_writeback::noted(tex->gpu, tex->guest_size, tex->levels)) return;
    tex->writeback_noted = true;
    std::lock_guard lk(drawn_mu);
    drawn_noted.push_back({tex->gpu, tex});
}
bool drawn_alive(uint64_t gpu, const Texture* t) {   // (not destroyed since it was listed)
    auto [a, b] = by_gpu.equal_range(gpu);
    for (auto it = a; it != b; ++it)
        if (it->second == t) return true;
    return false;
}
/// For each texture (nullptr: skipped), the newest drawing into another image whose storage overlaps its own; 0 for none
/// (ported from Longshot 25ee6a83, #323; also used by the eviction write-back)
static std::vector<uint64_t> drawn_others(const std::vector<const Texture*>& ts) {
    std::vector<uint64_t> other(ts.size(), 0);
    for (const auto& kv : textures) {   // (from any start: a scratch heap's targets overlap at other offsets)
        const Texture* o = kv.second.get();
        if (!o->gpu_written || !o->guest_size) continue;
        for (size_t i = 0; i < ts.size(); i++) {
            const Texture* t = ts[i];
            if (t && o != t && o->gpu < t->gpu + t->guest_size && o->gpu + o->guest_size > t->gpu)
                other[i] = std::max(other[i], o->last_written);
        }
    }
    return other;
}
/// The batches the GPU is done copying: their texels into memory, where the texture is still as it was copied
void drawn_writeback_finish() {
    static int64_t batches, done, failed, left_cpu, dropped, bytes;
    static double all_ms;
    while (!drawn_batches.empty() && drawn_batches.front().value <= completed_value) {
        DrawnBatch batch = std::move(drawn_batches.front());
        drawn_batches.pop_front();
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<const Texture*> ts;
        for (size_t i = 0; i < batch.fs.size(); i++) {
            const Texture* t = batch.fs[i].t;   // (clip_lo is its storage: the pointer is looked at only once found there)
            ts.push_back(drawn_alive(batch.fs[i].clip_lo, t) && t->id == batch.was[i].id ? t : nullptr);
        }
        const std::vector<uint64_t> other = drawn_others(ts);
        int64_t wrote = 0;
        const Texture* first = nullptr;
        for (size_t i = 0; i < batch.fs.size(); i++) {
            Flush& f = batch.fs[i];
            // (drawn or uploaded over since the copy, or another image drawn over its storage: the copy is not its content)
            if (!ts[i] || !f.t->gpu_written || f.t->only_cleared || f.t->last_written != batch.was[i].last_written ||
                (other[i] && other[i] >= f.t->last_written)) {
                if (f.buf) destroy_buffer(f.buf, f.alloc);
                dropped++;
                continue;
            }
            f.ok = flush_finish(f, true);
            f.t->written_back_for = f.t->last_written;   // (written, or the CPU's memory now: not tried again for this drawing)
            if (!f.ok) {
                (f.touched ? left_cpu : failed)++;
                continue;
            }
            done++, wrote++, bytes += (int64_t)f.t->guest_size;
            f.t->written_back_hash = f.written_hash;   // (its own texels there, for the next drawing's write-back)
            if (!first) first = f.t;
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        all_ms += ms;
        if (batches++ < 12 || batches % 200 == 0)
            logf("vk: %lld of %zu small textures the GPU drew written into their memory in %.1f ms, %llu frames after their copies "
                 "were recorded, the first #%u %#llx %ux%u levels %u NVN %#x (%lld so far, %lld KB, %.0f ms; %lld left, the CPU wrote "
                 "their memory since; %lld dropped, drawn over or gone; %lld failed)", (long long)wrote, batch.fs.size(), ms,
                 (unsigned long long)(frame_no - batch.frame), first ? first->id : 0, (unsigned long long)(first ? first->gpu : 0),
                 first ? first->width : 0, first ? first->height : 0, first ? first->levels : 0, first ? first->nvn_format : 0,
                 (long long)done, (long long)(bytes >> 10), all_ms, (long long)left_cpu, (long long)dropped, (long long)failed);
    }
}
void drawn_writeback_frame() {
    drawn_writeback_finish();
    if (drawn_batches.size() >= kDrawnBatches) return;
    std::vector<std::pair<uint64_t, Texture*>> noted;
    {
        std::lock_guard lk(drawn_mu);
        noted.swap(drawn_noted);
    }
    if (noted.empty()) return;
    std::vector<std::pair<uint64_t, Texture*>> wait, cands;
    std::vector<const Texture*> ts;
    for (const auto& e : noted)
        if (drawn_alive(e.first, e.second)) cands.push_back(e), ts.push_back(e.second);
    const std::vector<uint64_t> other = drawn_others(ts);
    DrawnBatch batch{rec_value, frame_no, {}, {}};
    for (size_t i = 0; i < cands.size(); i++) {
        Texture* t = cands[i].second;
        const drawn_writeback::When when = drawn_writeback::due(frame_no, t->first_written, t->last_written, t->written_back_for,
                                                                t->gpu_written, t->only_cleared, other[i]);
        if (when == drawn_writeback::When::Wait) {
            wait.push_back(cands[i]);
            continue;
        }
        t->writeback_noted = false;
        if (when == drawn_writeback::When::Now && flushable(*t)) {
            Flush f{t, t->gpu, t->gpu + t->guest_size};
            f.only_untouched = true;
            batch.fs.push_back(std::move(f));
        }
    }
    if (!wait.empty()) {
        std::lock_guard lk(drawn_mu);
        drawn_noted.insert(drawn_noted.end(), wait.begin(), wait.end());
    }
    if (batch.fs.empty()) return;
    // (the copies, in this present's recording with its uploads, as the compaction's are: the drawings are two frames
    // back, in recordings before it)
    VkCommandBuffer cmd = upload_cmd();
    full_barrier(cmd, "drawn write-back: before the copies");
    std::vector<Flush> recorded;
    for (Flush& f : batch.fs) {
        if (!flush_record(f, cmd)) continue;   // (no staging memory: its texels stay out of memory, as before this)
        f.t->last_value = std::max(f.t->last_value, rec_value);   // (its end, if it goes now, waits for the copy too)
        batch.was.push_back({f.t->id, f.t->last_written});
        recorded.push_back(std::move(f));
    }
    batch.fs = std::move(recorded);
    if (batch.fs.empty()) return;
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (the copies' writes, for the host)
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    b.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
    drawn_batches.push_back(std::move(batch));
}
} // namespace

void texture_describe_written(uint64_t lo, uint64_t size, std::string& out) {
    const uint64_t hi = lo + size;
    int n = 0;
    for (auto& kv : textures) {
        const Texture* t = kv.second.get();
        if (t->gpu >= hi || t->gpu + t->guest_size <= lo || !t->gpu_written) continue;
        if (n++ < 6) {
            char b[160];
            snprintf(b, sizeof b, " #%u %#llx %ux%ux%u x%u NVN %#x %llu KB%s%s;", t->id, (unsigned long long)t->gpu, t->width,
                     t->height, t->depth, t->layers, t->nvn_format, (unsigned long long)(t->guest_size >> 10),
                     t->released ? " finalized" : "", flushable(*t) ? "" : " (not flushable)");
            out += b;
        }
    }
    if (n > 6) out += " (" + std::to_string(n) + " in all)";
}

bool texture_gpu_written_in(uint64_t lo, uint64_t size) {
    const uint64_t hi = lo + size;
    std::lock_guard lk(vw_mu);
    for (auto it = vw.lower_bound(lo > kFlushMax ? lo - kFlushMax : 0); it != vw.end() && it->first < hi; ++it)
        if (it->second > lo) return true;
    return false;
}

int texture_flush_to_guest(uint64_t lo, uint64_t size) {
    const uint64_t hi = lo + size;
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<Texture*> todo;
    for (auto& kv : textures) {
        Texture* t = kv.second.get();
        if (t->gpu >= hi || t->gpu + t->guest_size <= lo) continue;
        t->vw_listed = false;
        if (t->gpu_written && flushable(*t)) todo.push_back(t);
    }
    {
        std::lock_guard lk(vw_mu);
        for (auto it = vw.lower_bound(lo > kFlushMax ? lo - kFlushMax : 0); it != vw.end() && it->first < hi;)
            it = it->second > lo ? vw.erase(it) : std::next(it);
    }
    int done = 0;
    uint64_t bytes = 0;
    for (Texture* t : todo) {
        if (!flush_texture(*t, lo, hi)) continue;
        done++, bytes += t->guest_size;
        if (t->gpu < lo || t->gpu + t->guest_size > hi) continue;   // (a part of it: the rest is still only in the image)
        // (its memory is its content now: CPU writes to it count again, and an image made over it uploads it)
        t->gpu_written = false;
        t->uploaded = true;
        t->upload_gen = memory_generation();
        watch_tex(t, "written back into its memory");
    }
    static int64_t flushes, all_bytes;
    static double all_ms;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    flushes += done, all_bytes += (int64_t)bytes, all_ms += ms;
    static int logged;
    if (done && (logged++ < 12 || logged % 200 == 0))
        logf("vk: virtual pages %#llx..%#llx remapped: %d texture(s) the GPU wrote there written back into their memory "
             "(%llu KB, %.1f ms; %lld in all, %lld MB, %.0f ms)", (unsigned long long)lo, (unsigned long long)hi, done,
             (unsigned long long)(bytes >> 10), ms, (long long)flushes, (long long)(all_bytes >> 20), all_ms);
    return done;
}

// (RX_VK_WRITE_HISTORY) a draw into the texture's image: its storage's position in the submission, so that only a buffer write
// ordered after it replaces the pixels. Skipped for a draw of the same submission and segment as the last one noted with no
// buffer write recorded since
static void note_drawn_storage(Texture* tex) {
    if (!tex->id || !tex->guest_size || !write_history_on()) return;
    const uint64_t end = tex->gpu + tex->guest_size;
    const uint64_t records = gpu_hist_records.load(std::memory_order_relaxed);
    if (tex->gpu_written && !tex->released && tex->gpu_draw_value == rec_value && tex->gpu_draw_segment == tl_seg &&
        tex->gpu_draw_records == records)
        return;
    std::lock_guard lk(gpu_wrote_mu);
    gpu_hist.drew(tex->id, tex->gpu, end, rec_value, tl_seg);
    tex->gpu_draw_value = rec_value;
    tex->gpu_draw_segment = tl_seg;
    tex->gpu_draw_records = gpu_hist_records.load(std::memory_order_relaxed);
}
void texture_written(Texture* tex, const char* why) {
    if (!tex) return;
    ledger_mark(tex->gpu, tex->guest_size, kUseRendered);   // (RX_VK_LEDGER)
    static std::mutex dry_seen_mu;
    static std::unordered_map<uint64_t, std::pair<uint32_t, uint64_t>> dry_seen;   // (D4: gpu address -> the texture the dry pass marked there, and when)
    if (tex->upload_value == rec_value && tex->upload_seg > tl_seg) {   // (a parallel replay's order broken: see dry_mark_written)
        static int64_t n;
        if (n++ < 40 || n % 500 == 0) {
            std::pair<uint32_t, uint64_t> seen{0, 0};
            {
                std::lock_guard lk(dry_seen_mu);
                const auto it = dry_seen.find(tex->gpu);
                if (it != dry_seen.end()) seen = it->second;
            }
            logf("vk: parallel: #%u %#llx %ux%u x%u NVN %#x written (%s) in segment %llu, uploaded by the later segment %llu (dry-marked %d; "
                 "the dry pass last marked #%u there at value %llu, this one's value %llu; %lld so)",
                 tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->layers, tex->nvn_format, why ? why : "no reason",
                 (unsigned long long)tl_seg, (unsigned long long)tex->upload_seg, (int)(tex->dry_value == rec_value), seen.first,
                 (unsigned long long)seen.second, (unsigned long long)rec_value, (long long)n);
        }
    }
    if (why && !strncmp(why, "the dry pass", 12)) {
        tex->dry_value = rec_value;
        std::lock_guard lk(dry_seen_mu);
        if (dry_seen.size() > 4096) dry_seen.clear();
        dry_seen[tex->gpu] = {tex->id, rec_value};
    }
    vw_note(*tex);
    tex->only_cleared = false;
    if (tex->sparse && !tex->gpu_written) {
        static int logged;
        if (logged++ < 20) logf("vk: sparse texture %#llx written by the GPU (#%u)", (unsigned long long)tex->gpu, tex->id);
    }
    watch_tex(tex, "written");
    note_drawn_storage(tex);
    if (!tex->gpu_written || tex->released) tex->first_written = frame_no, drawn_writeback_note(tex);
    // (ported from Longshot 9fccd0fd, Hookshot #3004) A texture in a virtual pool that the GPU writes first is marked uploaded
    // below without the first upload, which notes its pages' mapping (texture_touch): its first check after the game finalized
    // it took all of its storage for remapped, and the whole image was uploaded from guest memory over the GPU's texels (OoT's
    // HUD button labels blank after a zone change; issue 3's black surfaces in Zora's Domain). Noted here instead, by the
    // writers that give a reason: each holds the ParLock a change to the map needs, or is the dry pass
    // (tests/test_drawn_page_map.py lists them). The upscaler's stand-ins give none and run without that lock. A texture clear
    // gives none: resolve() samples its texture first, which notes the map. RX_VK_NO_DRAWN_PAGE_MAP=1: as before
    static const bool note_map = !env_on("RX_VK_NO_DRAWN_PAGE_MAP");
    if (why && strcmp(why, "?") != 0 && note_map && tex->gpu >= (1ull << 40) && tex->page_map.empty() && tex->guest_size) {
        static thread_local Ranges mapped;
        texture_dirty(*tex, 0, mapped);
    }
    tex->last_written = frame_no;
    tex->gpu_written = true;
    tex->gpu_gen = memory_generation();
    tex->released = false;
    tex->uploaded = true;
}


bool texture_touch_quick(Texture* tex, bool for_sampling) {
    // (the same values whichever thread stores them. TICK-052: stored only when they differ, so that the recording threads touching
    // one texture in a submission do not take its line from each other's caches for the same values)
    if (tex->last_frame != frame_no) tex->last_frame = frame_no;
    if (tex->last_value != rec_value) tex->last_value = rec_value;
    if (!for_sampling) return true;
    if (tex->gpu_written && !tex->released && !tex->only_cleared) return true;
    if (tex->upload_value == rec_value && tex->upload_seg > tl_seg) return par_why(PW_QUICK_LATER_SEG), false;
    if (par_stats_on && !(tex->uploaded && tex->checked_epoch == epoch)) par_why(!tex->uploaded ? PW_QUICK_NOT_UPLOADED : PW_QUICK_EPOCH);
    return tex->uploaded && tex->checked_epoch == epoch;
}

// ---- (stream PIPE1) RX_VK_TOUCH_FAST (on by default, =0 off): the first look of a submission at an unchanged texture without ParLock ----
// texture_touch_quick answers a texture already looked at in this submission (checked_epoch). Its first look in a submission (380 a
// big command buffer in the Market, BIND1/TEXRES1) took ParLock for texture_touch, whose work for a texture uploaded from memory and not
// written since is only to note the look: 1.1 ms a frame of the recording threads' wait for the lock (vk_draw.cpp:2943 and :3960).
// Here the same questions are asked without it: uploaded, not the GPU's, not sparse or virtual (their page walks write the texture),
// not held back once, no CPU write into its storage since upload_gen (memory_written_runs: the page generations, stamped at the
// submit's capture), no GPU write into it not yet taken (gpu_wrote_pending, under its own small mutex), and not uploaded by a later
// segment of this submission (read after upload_gen: texture_touch stores that first). Then the look is noted (checked_epoch: the
// value the locked path would store; a concurrent locked look stores the same). Anything else: false, and the caller takes the lock.
// RX_VK_TOUCH_FAST_CHECK=1 (implies it): each look the unlocked path answered is asked again under ParLock the locked way (the memory,
// the GPU writes, the segment order); a disagreement is counted, logged and handed to texture_touch, so the check changes nothing seen.
// Logged every 1200 presents: looks answered without the lock, sent to it (and why), the check's comparisons and disagreements.
// On by default since PIPE1's A/B (5070, 3 rounds each: Market +0.2%, castle +0.8%, Kokiri +0.5%, all inside the spread; PC 3050 equal) and
// its checks (6.5 M unlocked looks asked again under the lock in the Market, the castle and Kokiri: 0 disagreed): leaner (ParLock's takes
// 610 -> 280 a big command buffer in the Market), the same answers. RX_VK_TOUCH_FAST=0: the locked look, as before
namespace {
int touch_fast_mode() {   // (0 off, 1 on, 2 on with the check)
    static const int v = [] {
        const bool check = env_on("RX_VK_TOUCH_FAST_CHECK");
        const char* e = getenv("RX_VK_TOUCH_FAST");
        const int m = check ? 2 : e && atoi(e) == 0 ? 0 : 1;
        logf("vk: a texture's first look of a submission: %s (RX_VK_TOUCH_FAST)",
             m == 2 ? "without ParLock when unchanged, checked under it (RX_VK_TOUCH_FAST_CHECK)" : m ? "without ParLock when unchanged" : "under ParLock, as before");
        return m;
    }();
    return v;
}
std::atomic<int64_t> st_tf_skip{0}, st_tf_locked{0}, st_tf_dirty{0}, st_tf_later{0}, st_tf_checked{0}, st_tf_differ{0};
std::atomic<uint64_t> st_tf_logged_at{0};
/// gpu_wrote_into's question without its answer's side effect (gpu_wrote_seen): a GPU write into the storage not taken yet
bool gpu_wrote_pending(const Texture& tex) {
    std::lock_guard lk(gpu_wrote_mu);
    const uint64_t lo = tex.gpu, hi = tex.gpu + std::max<uint64_t>(tex.guest_size, 1);
    if (write_history_on()) return gpu_hist.newest(lo, hi, tex.gpu_written ? tex.id : 0) > tex.gpu_wrote_seen;
    if (gpu_wrote.empty()) return false;
    auto it = gpu_wrote.upper_bound(lo);
    if (it != gpu_wrote.begin()) --it;
    for (; it != gpu_wrote.end() && it->first < hi; ++it)
        if (it->second.first > lo && it->second.second <= completed_value && it->second.second > tex.gpu_wrote_seen) return true;
    return false;
}
touch_fast::Verdict touch_fast_decide(Texture* tex, bool for_sampling, uint32_t& since) {
    static const bool debug_reupload = getenv("RX_VK_REUPLOAD_DIM") != nullptr;
    touch_fast::In in;
    in.for_sampling = for_sampling;
    in.uploaded = tex->uploaded;
    in.gpu_written = tex->gpu_written;
    in.sparse = tex->sparse;
    in.virtual_storage = tex->gpu >= (1ull << 40);
    in.deferred_before = tex->defer_frame != 0;
    in.debug_reupload = debug_reupload;
    in.rec_value = rec_value, in.seg = tl_seg;
    since = __atomic_load_n(&tex->upload_gen, __ATOMIC_ACQUIRE);
    return touch_fast::decide(
        in,
        [&] {
            static thread_local Ranges dirty;
            return texture_dirty(*tex, since, dirty);
        },
        [&] { return gpu_wrote_pending(*tex); },
        [&](touch_fast::In& o) {
            o.upload_value = __atomic_load_n(&tex->upload_value, __ATOMIC_ACQUIRE);
            o.upload_seg = __atomic_load_n(&tex->upload_seg, __ATOMIC_ACQUIRE);
        });
}
void touch_fast_log() {
    // (every 1200 presents counted from the first look: a run of 110 s at 50 fps has ~5,500 presents, and the first 3600-present version
    // logged its first line only after twice that, never in such a run: the PC 3050's check run, 23 Nov)
    const uint64_t f = frame_no;
    uint64_t at = st_tf_logged_at.load(std::memory_order_relaxed);
    if (!at) {   // (the first call starts the clock; f + 1 is never 0)
        st_tf_logged_at.compare_exchange_strong(at, f + 1);
        return;
    }
    if (f + 1 < at + 1200 || !st_tf_logged_at.compare_exchange_strong(at, f + 1)) return;
    logf("vk: a texture's first look of a submission (RX_VK_TOUCH_FAST, 1200 presents): %lld without ParLock, %lld under it (%lld written since, "
         "%lld uploaded by a later segment, %lld other cases); check: %lld asked again under the lock, %lld disagreed",
         (long long)st_tf_skip.exchange(0), (long long)(st_tf_dirty.load() + st_tf_later.load() + st_tf_locked.load()),
         (long long)st_tf_dirty.exchange(0), (long long)st_tf_later.exchange(0), (long long)st_tf_locked.exchange(0),
         (long long)st_tf_checked.exchange(0), (long long)st_tf_differ.exchange(0));
}
}  // namespace
bool texture_touch_unlocked(Texture* tex, bool for_sampling) {
    const int mode = touch_fast_mode();
    if (!mode || !tex || !par_active.load(std::memory_order_relaxed)) return false;   // (serial: no lock to save, the old path bit for bit)
    touch_fast_log();
    uint32_t since = 0;
    const touch_fast::Verdict v = touch_fast_decide(tex, for_sampling, since);
    if (v != touch_fast::Verdict::Skip) {
        (v == touch_fast::Verdict::LockedDirty ? st_tf_dirty : v == touch_fast::Verdict::LockedLaterSeg ? st_tf_later : st_tf_locked)
            .fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (mode == 2) {   // (the check: the same questions under the lock, the locked path's answer used)
        ParLock lk;
        st_tf_checked.fetch_add(1, std::memory_order_relaxed);
        static thread_local Ranges dirty;
        // (the memory since the generation the unlocked look read: the page generations do not move inside a submission's replay, so
        // a write it missed is still there, even if a locked look has uploaded it meanwhile; the GPU's and the order's as they are now.
        // A texture the GPU has written meanwhile is not a disagreement: its contents are the GPU's, nothing is uploaded for it)
        const bool later = tex->upload_value == rec_value && tex->upload_seg > tl_seg;
        const bool cpu = texture_dirty(*tex, since, dirty);
        const bool gpu = !tex->gpu_written && gpu_wrote_pending(*tex);
        if (cpu || gpu || later) {
            const int64_t n = st_tf_differ.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 12 || n % 1000 == 0)
                logf("vk: RX_VK_TOUCH_FAST_CHECK: texture #%u %#llx %ux%u NVN %#x looked unchanged without the lock, not under it (CPU write %d, "
                     "GPU write %d, later segment %d; %lld so)", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height,
                     tex->nvn_format, (int)cpu, (int)gpu, (int)later, (long long)n);
            tex->checked_epoch = epoch - 1;   // (the locked look below is a first look: it checks the memory and uploads)
            texture_touch(tex, for_sampling);
            return true;
        }
    }
    if (tex->checked_epoch != epoch) tex->checked_epoch = epoch;   // (as the locked path's first store; TICK-052: only when it differs)
    st_tf_skip.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void texture_gpu_wrote(uint64_t gpu, uint64_t size) {
    if (!gpu || !size) return;
    const uint64_t lo = gpu, hi = gpu + size;
    {   // (RX_VK_WATCH_GPU_WRITE=<lo hex>[:<hi hex>]: the GPU buffer writes reaching that range, by program, 60 lines)
        static uint64_t wlo = 0, whi = 0;
        static const bool parsed = [] {
            if (const char* e = getenv("RX_VK_WATCH_GPU_WRITE")) {
                unsigned long long a = 0, b = 0;
                if (sscanf(e, "%llx:%llx", &a, &b) < 2) b = a + 1;
                wlo = a, whi = b;
            }
            return true;
        }();
        (void)parsed;
        static int logged;
        if (wlo < hi && lo < whi && logged++ < 60)
            logf("vk: watch: GPU buffer write [%#llx, +%#llx) into [%#llx, %#llx), frame %llu, program %016llx",
                 (unsigned long long)lo, (unsigned long long)size, (unsigned long long)wlo, (unsigned long long)whi,
                 (unsigned long long)frame_no, (unsigned long long)tl_watch_prog);
    }
    std::lock_guard lk(gpu_wrote_mu);
    if (write_history_on()) {
        gpu_hist.record(lo, hi, rec_value, tl_seg);
        gpu_hist_records.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto it = gpu_wrote.find(lo);
    if (it != gpu_wrote.end() && it->second.first >= hi) {
        it->second.second = rec_value;
        return;
    }
    // (the records are kept apart, each part of the memory in one: gpu_wrote_into looks back at only the one record before a
    // texture, and an older write that a later, smaller one sat inside was missed. One this write lands in keeps what is left
    // of it before and after, with its own submission)
    auto e = gpu_wrote.lower_bound(lo);
    if (e != gpu_wrote.begin() && std::prev(e)->second.first > lo) {
        const auto [end, value] = std::prev(e)->second;
        std::prev(e)->second.first = lo;
        if (end > hi) gpu_wrote[hi] = {end, value};
    }
    while (e != gpu_wrote.end() && e->first < hi) {
        if (e->second.first > hi) gpu_wrote[hi] = e->second;
        e = gpu_wrote.erase(e);
    }
    gpu_wrote[lo] = {hi, rec_value};
    while (gpu_wrote.size() > 65536) gpu_wrote.erase(gpu_wrote.begin());   // (a write inside one adds two)
}
/// A finished GPU write into the texture's storage it was not uploaded after: its submission (0: none). The caller notes it as seen
/// once the upload took it (RX_VK_WRITE_HISTORY=0: noted here, as before)
uint64_t gpu_wrote_into(Texture& tex) {
    std::lock_guard lk(gpu_wrote_mu);
    const uint64_t lo = tex.gpu, hi = tex.gpu + std::max<uint64_t>(tex.guest_size, 1);
    if (write_history_on()) {
        // (a drawn image: only a write ordered after its draw to its own bytes; the others: any write since the last upload)
        const uint64_t newest = gpu_hist.newest(lo, hi, tex.gpu_written ? tex.id : 0);
        if (newest <= tex.gpu_wrote_seen) return 0;
        static int logged;
        if (logged++ < 40)
            logf("vk: texture #%u %#llx %ux%u NVN %#x: the GPU wrote its storage (submission %llu): uploaded again", tex.id,
                 (unsigned long long)tex.gpu, tex.width, tex.height, tex.nvn_format, (unsigned long long)newest);
        return newest;
    }
    if (gpu_wrote.empty()) return 0;
    uint64_t newest = 0;
    auto it = gpu_wrote.upper_bound(lo);
    if (it != gpu_wrote.begin()) --it;
    for (; it != gpu_wrote.end() && it->first < hi; ++it)
        if (it->second.first > lo && it->second.second <= completed_value && it->second.second > tex.gpu_wrote_seen)
            newest = std::max(newest, it->second.second);
    if (!newest) return 0;
    tex.gpu_wrote_seen = newest;
    static int logged;
    if (logged++ < 40)
        logf("vk: texture #%u %#llx %ux%u NVN %#x: the GPU wrote its storage (submission %llu): uploaded again", tex.id,
             (unsigned long long)tex.gpu, tex.width, tex.height, tex.nvn_format, (unsigned long long)newest);
    return newest;
}
void texture_watch_prog(uint64_t prog) {
    tl_watch_prog = prog;
}
void texture_set_segment(uint64_t seg) {
    tl_seg = seg;
}
uint64_t texture_segment() {
    return tl_seg;
}
SegTableRef texture_segments_begin(const VkCommandBuffer* init_cmds, size_t n) {
    auto t = std::make_shared<SegTable>();
    t->inits.assign(n, SegInit{});
    for (size_t i = 0; i < n; i++) t->inits[i].cmd = init_cmds[i], t->inits[i].open = true;
    return t;
}
void texture_segment_worker(const SegTableRef& table, int index) {
    tl_seg_table = table.get();
    tl_seg_index = index;
}
int texture_segment_end(SegTable& table, int index) {
    std::lock_guard lk(table.mu);
    if (index < 0 || index >= (int)table.inits.size()) return 0;
    SegInit& s = table.inits[index];
    s.open = false;   // (no new image's change goes to it from here: it is ended)
    if (s.used) full_barrier(s.cmd);   // (before its uploads and its commands)
    if (vkEndCommandBuffer(s.cmd) != VK_SUCCESS) return s.used ? -1 : 0;
    return s.used ? 1 : 0;
}
bool texture_marked(const Texture* tex) {
    return !tex || (tex->gpu_written && !tex->released && tex->uploaded && tex->owned_frame == frame_no &&
                    tex->first_render_frame);
}

namespace {
std::mutex sparse_mu;
std::vector<VkSparseImageMemoryBind> sparse_binds;   // (what the next flush binds, under sparse_mu)
std::vector<VkSparseMemoryBind> sparse_opaque;
VkDeviceSize sparse_added = 0;

/// One sparse block's memory (or n bytes) from the texture's chunks; false when none can be had
bool sparse_take(Texture* tex, VkDeviceSize n, VkDeviceMemory& mem, VkDeviceSize& off) {
    constexpr VkDeviceSize kChunk = 64ull << 20;
    n = (n + tex->sparse_align - 1) / tex->sparse_align * tex->sparse_align;
    for (size_t i = 0; i < tex->sparse_free.size(); i++) {   // (a failed bind's memory first: a bind that keeps failing takes no more)
        if (tex->sparse_free[i].size < n) continue;
        mem = tex->sparse_free[i].memory, off = tex->sparse_free[i].offset;
        tex->sparse_free.erase(tex->sparse_free.begin() + (std::ptrdiff_t)i);
        return true;
    }
    if (tex->sparse_chunks.empty() || tex->chunk_used + n > kChunk) {
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = std::max(kChunk, n);
        ai.memoryTypeIndex = tex->sparse_type;
        VkDeviceMemory m = VK_NULL_HANDLE;
        if (vkAllocateMemory(dev.device, &ai, nullptr, &m) != VK_SUCCESS) {
            static int logged;
            if (logged++ < 8) logf("vk: sparse texture %#llx: no device memory for its blocks", (unsigned long long)tex->gpu);
            return false;
        }
        tex->sparse_chunks.push_back(m);
        tex->chunk_used = 0;
        tex->bytes += ai.allocationSize;
        sparse_added += ai.allocationSize;
    }
    mem = tex->sparse_chunks.back();
    off = tex->chunk_used;
    tex->chunk_used += n;
    return true;
}

/// The queued binds that were not made: their blocks and mip tails marked unbound again, so the next write to them
/// queues them anew rather than writing into unbacked memory (their memory goes to the texture's free list, for the retry)
void sparse_unqueue(Texture* tex) {
    const VkSparseImageMemoryRequirements& r = tex->sparse_req;
    const VkExtent3D g = r.formatProperties.imageGranularity;
    for (const VkSparseImageMemoryBind& b : sparse_binds) {
        const uint32_t level = b.subresource.mipLevel, layer = b.subresource.arrayLayer;
        if (level >= tex->levels || layer >= tex->layers || !g.width || !g.height) continue;
        std::vector<uint8_t>& map = tex->tiles[(size_t)layer * tex->levels + level];
        const uint32_t lw = std::max(1u, tex->width >> level);
        const size_t i = (size_t)(b.offset.y / g.height) * ((lw + g.width - 1) / g.width) + b.offset.x / g.width;
        if (i < map.size()) map[i] = 0;
        tex->sparse_free.push_back({b.memory, b.memoryOffset, tex->sparse_align});
    }
    const bool single = r.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT;
    for (const VkSparseMemoryBind& b : sparse_opaque) {
        const VkDeviceSize layer = single || !r.imageMipTailStride ? 0 : (b.resourceOffset - r.imageMipTailOffset) / r.imageMipTailStride;
        if (layer < tex->tail_bound.size()) tex->tail_bound[layer] = 0;
        const VkDeviceSize a = tex->sparse_align ? tex->sparse_align : 1;
        tex->sparse_free.push_back({b.memory, b.memoryOffset, (b.size + a - 1) / a * a});
    }
    total_bytes += sparse_added;
    sparse_added = 0;
    sparse_binds.clear();
    sparse_opaque.clear();
}

bool sparse_flush(Texture* tex) {
    if (sparse_binds.empty() && sparse_opaque.empty()) return true;
    VkSparseImageMemoryBindInfo ib{tex->image, (uint32_t)sparse_binds.size(), sparse_binds.data()};
    VkSparseImageOpaqueMemoryBindInfo ob{tex->image, (uint32_t)sparse_opaque.size(), sparse_opaque.data()};
    VkBindSparseInfo bi{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
    bi.imageBindCount = sparse_binds.empty() ? 0 : 1;
    bi.pImageBinds = &ib;
    bi.imageOpaqueBindCount = sparse_opaque.empty() ? 0 : 1;
    bi.pImageOpaqueBinds = &ob;
    static VkFence fence = VK_NULL_HANDLE;
    if (!fence) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(dev.device, &fi, nullptr, &fence) != VK_SUCCESS) {   // (never a bind waited on through a null fence)
            fence = VK_NULL_HANDLE;
            static int logged;   // (retried on the next write: capped like the other sparse messages)
            if (logged++ < 8) logf("vk: sparse texture %#llx: no fence for its binds", (unsigned long long)tex->gpu);
            sparse_unqueue(tex);
            return false;
        }
    }
    VkResult res;
    {   // (bound before any work that writes the blocks is submitted: waited for here, on the recording thread. And
        // after the work submitted before is done: a sparse bind is not ordered with command buffers by their
        // barriers, and one that landed while a pass sampled the image changed what the pass read part-way through
        // its tiles. Opt-in, RX_VK_SPARSE_IDLE=1: MKW binds hundreds of blocks a race, and the replay's stalls at
        // each made its other races worse)
        static const bool no_idle = getenv("RX_VK_SPARSE_IDLE") == nullptr;
        static int64_t binds;
        late_fix_wait_unlocked();   // (TICK-060)
        std::lock_guard qk(dev.present_mu);
        queue_flush_locked();
        if (!no_idle) vkQueueWaitIdle(dev.queue);
        vk_tl_note("bind-sparse+", no_idle ? 0 : 1);
        res = vkQueueBindSparse(dev.queue, 1, &bi, fence);
        vk_tl_note("bind-sparse-");
        if (++binds % 200 == 0) logf("vk: %lld sparse binds", (long long)binds);
    }
    if (res == VK_SUCCESS) {
        vkWaitForFences(dev.device, 1, &fence, VK_TRUE, UINT64_MAX);
        vkResetFences(dev.device, 1, &fence);
    } else {
        static int failed;   // (retried on the next write: capped like the other sparse messages)
        if (failed++ < 8) logf("vk: sparse texture %#llx: binding failed (%d)", (unsigned long long)tex->gpu, (int)res);
        sparse_unqueue(tex);
        return false;
    }
    static int logged;
    static uint64_t next_mb = 0;
    if (logged < 20 || (tex->bytes >> 20) >= next_mb) {
        logged++;
        next_mb = (tex->bytes >> 20) + 256;
        logf("vk: sparse texture %#llx: %zu blocks bound (%llu MB of device memory)", (unsigned long long)tex->gpu,
             sparse_binds.size() + sparse_opaque.size(), (unsigned long long)(tex->bytes >> 20));
    }
    total_bytes += sparse_added;
    sparse_added = 0;
    sparse_binds.clear();
    sparse_opaque.clear();
    return res == VK_SUCCESS;
}

/// Queues the binds of what a rectangle reaches that is not bound yet (sparse_mu held)
bool sparse_queue(Texture* tex, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    const VkSparseImageMemoryRequirements& r = tex->sparse_req;
    if (level >= tex->levels || layer >= tex->layers) return true;
    if (level >= r.imageMipTailFirstLod) {   // (the mip tail: bound whole)
        const bool single = r.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT;
        uint8_t& bound = tex->tail_bound[single ? 0 : layer];
        if (bound || !r.imageMipTailSize) return true;
        VkDeviceMemory m;
        VkDeviceSize off;
        if (!sparse_take(tex, r.imageMipTailSize, m, off)) return false;
        sparse_opaque.push_back({r.imageMipTailOffset + (single ? 0 : layer * r.imageMipTailStride), r.imageMipTailSize,
                                 m, off, 0});
        bound = 1;
        return true;
    }
    const VkExtent3D g = r.formatProperties.imageGranularity;
    const uint32_t lw = std::max(1u, tex->width >> level), lh = std::max(1u, tex->height >> level);
    if (x >= lw || y >= lh || !w || !h) return true;
    w = std::min(w, lw - x), h = std::min(h, lh - y);
    const uint32_t ntx = (lw + g.width - 1) / g.width, nty = (lh + g.height - 1) / g.height;
    std::vector<uint8_t>& map = tex->tiles[(size_t)layer * tex->levels + level];
    if (map.empty()) map.assign((size_t)ntx * nty, 0);
    bool ok = true;
    for (uint32_t ty = y / g.height; ty <= (y + h - 1) / g.height; ty++)
        for (uint32_t tx = x / g.width; tx <= (x + w - 1) / g.width; tx++) {
            uint8_t& bound = map[(size_t)ty * ntx + tx];
            if (bound) continue;
            VkDeviceMemory m;
            VkDeviceSize off;
            if (!sparse_take(tex, tex->sparse_align, m, off)) {
                ok = false;
                continue;
            }
            VkSparseImageMemoryBind b{};
            b.subresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer};
            b.offset = {(int32_t)(tx * g.width), (int32_t)(ty * g.height), 0};
            b.extent = {std::min(g.width, lw - tx * g.width), std::min(g.height, lh - ty * g.height), 1};
            b.memory = m;
            b.memoryOffset = off;
            sparse_binds.push_back(b);
            bound = 1;
        }
    return ok;
}
} // namespace

/// (the upload's: queued, and bound together before its copies are recorded)
void texture_resident_queue(Texture* tex, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    std::lock_guard lk(sparse_mu);
    sparse_queue(tex, level, layer, x, y, w, h);
}
void texture_resident_flush(Texture* tex) {
    if (!tex || !tex->sparse) return;
    std::lock_guard lk(sparse_mu);
    sparse_flush(tex);
}

bool texture_resident(Texture* tex, uint32_t level, uint32_t first, uint32_t count, uint32_t x, uint32_t y, uint32_t w,
                      uint32_t h) {
    if (!tex || !tex->sparse) return true;
    std::lock_guard lk(sparse_mu);
    bool ok = true;
    for (uint32_t layer = first; layer < std::min(tex->layers, first + std::max(1u, count)); layer++)
        ok &= sparse_queue(tex, level, layer, x, y, w, h);
    return sparse_flush(tex) && ok;
}

bool texture_resident(Texture* tex, uint32_t first, uint32_t count) {
    if (!tex || !tex->sparse) return true;
    std::lock_guard lk(sparse_mu);
    bool ok = true;
    for (uint32_t layer = first; layer < std::min(tex->layers, first + std::max(1u, count)); layer++)
        for (uint32_t level = 0; level < tex->levels; level++)
            ok &= sparse_queue(tex, level, layer, 0, 0, ~0u, ~0u);
    return sparse_flush(tex) && ok;
}

void texture_rendered(Texture* tex) {
    if (!tex) return;
    if (tex->sparse && !tex->first_render_frame) texture_resident(tex, 0, tex->layers);   // (rendered into: all of it)
    if (!tex->first_render_frame) tex->first_render_frame = frame_no;
    // (its storage's range as the GPU's, once a frame: render targets only. Copies and storage writes registered it
    // too, and a texture made later over such storage (MKW's terrain tiles reuse the slots of a pool) was not uploaded
    // and kept the placeholder it was made with)
    if (tex->owned_frame != frame_no) {
        tex->owned_frame = frame_no;
        const uint64_t lo = tex->gpu, hi = tex->gpu + std::max<uint64_t>(tex->guest_size, 1);
        for (auto it = gpu_owned.lower_bound(lo); it != gpu_owned.end() && it->first < hi;)
            it = it->second.first <= hi ? gpu_owned.erase(it) : std::next(it);
        gpu_owned[lo] = {hi, memory_generation()};
        if (gpu_owned.size() > 65536) gpu_owned.erase(gpu_owned.begin());   // (bounded; the oldest addresses go)
    }
}
uint64_t texture_frame_no() {
    return frame_no;
}

namespace {
int texel_kind(VkFormat f) {   // 0 float, 1 unsigned integer, 2 signed integer (the numeric type a shader reads it as)
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_A8B8G8R8_UINT_PACK32: case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32A32_UINT: return 1;
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_A8B8G8R8_SINT_PACK32: case VK_FORMAT_A2B10G10R10_SINT_PACK32: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16_SINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32_SINT: case VK_FORMAT_R32G32B32A32_SINT: return 2;
    default: return 0;
    }
}

/// Without robustness2's nullDescriptor a texel buffer descriptor must not be VK_NULL_HANDLE
/// (VUID-VkWriteDescriptorSet-descriptorType-02995): a view of 16 zero bytes in R32_SFLOAT, R32_UINT or R32_SINT (the
/// numeric type of the format it stands for; uniform and storage texel buffers of all three are mandatory), made once
VkBufferView dummy_texel_view(VkFormat f) {
    static std::mutex mu;
    static VkBuffer buffer = VK_NULL_HANDLE;
    static VmaAllocation alloc = nullptr;
    static VkBufferView views[3]{};
    static bool tried = false;
    std::lock_guard lk(mu);
    if (!tried) {
        tried = true;
        void* mapped = nullptr;
        if (create_buffer(16, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT, true, buffer,
                          alloc, &mapped)) {
            if (mapped) std::memset(mapped, 0, 16);
            const VkFormat formats[3] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT};
            for (int i = 0; i < 3; i++) {
                VkBufferViewCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
                ci.buffer = buffer, ci.format = formats[i], ci.offset = 0, ci.range = 16;
                if (vkCreateBufferView(dev.device, &ci, nullptr, &views[i]) != VK_SUCCESS) views[i] = VK_NULL_HANDLE;
            }
        } else {
            buffer = VK_NULL_HANDLE, alloc = nullptr;
        }
    }
    return views[texel_kind(f)];
}
// A guest GPU address may resolve to another imported buffer later. Keep the views with the actual backing,
// and release them only where memory.cpp already destroys that backing after its recorded users complete.
using TexelViewKey = std::tuple<VkFormat, uint64_t, uint64_t>;   // (format, offset, range)
struct TexelViews {
    std::map<TexelViewKey, VkBufferView> views;
    uint64_t failed_frame = UINT64_MAX;
};
std::mutex texel_views_mu;
std::map<VkBuffer, TexelViews> texel_views;
uint64_t texel_registry_failed_frame = UINT64_MAX;
} // namespace

void release_texel_buffer_views(VkBuffer buffer) {
    // Unpublished imports may also be dropped by the import worker. Never take pools_mu under this lock:
    // the callers that retire a published buffer already hold pools_mu, and gpu_buffer takes it first.
    std::lock_guard lk(texel_views_mu);
    auto it = texel_views.find(buffer);
    if (it == texel_views.end()) return;
    for (const auto& [key, view] : it->second.views)
        if (view) vkDestroyBufferView(dev.device, view, nullptr);
    texel_views.erase(it);   // (a later import may receive the same numerical VkBuffer handle)
}

VkBufferView texel_buffer_view(const nvn_tex* t, const nvn_view* v, bool storage) {
    if (!t || !t->gpu) return VK_NULL_HANDLE;
    const int nf = view_nvn_format(t, v);
    VkFormat f = vk_format(nf).format;
    if (f == VK_FORMAT_UNDEFINED) return VK_NULL_HANDLE;
    {   // (a format the device has no texel buffers of, e.g. some 3-component ones: no view rather than an invalid one; a
        // dummy view where the device has no null descriptor)
        if (!(format_props(f).bufferFeatures & (storage ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT))) {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
                logf("vk: texel buffer of format %d (%s) not supported by the device: unbound", (int)f, storage ? "storage" : "uniform");
            return dev.null_descriptor ? VK_NULL_HANDLE : dummy_texel_view(f);
        }
    }
    int bw = 1, bh = 1;
    const int bpb = nvn_block_size(nf, &bw, &bh);
    if (bpb <= 0) return VK_NULL_HANDLE;
    const uint64_t size = (uint64_t)std::max(1u, t->d.width) * bpb;
    // (a formatted store into it: textures over that memory are uploaded again once the GPU is done)
    if (storage) texture_gpu_wrote(t->gpu, size);
    st_import_texel_views.fetch_add(1, std::memory_order_relaxed);   // (TICK-019: a view of the imported pool itself, never its mirror)
    st_import_texel_bytes.fetch_add((int64_t)size, std::memory_order_relaxed);
    // Resolve and stamp even a cache hit: the address can be remapped, and cached-only bindings are not idle.
    // (RX_VK_POOL_MIRROR: a pool never imported is read through its mirror, bound at every use as any buffer is: synced with the
    // CPU's writes, and written back when the view is a storage one)
    BufferRef b = gpu_buffer(t->gpu, size, memory_pool_mirror_on() && storage ? kGpuBufferWritten : kGpuBufferRead);
    if (!b || b.offset % std::max<uint64_t>(dev.props.limits.minTexelBufferOffsetAlignment, 1)) return VK_NULL_HANDLE;
    const uint64_t range = std::min<uint64_t>(size, (uint64_t)dev.props.limits.maxTexelBufferElements * bpb);
    if (!range) return VK_NULL_HANDLE;
    const TexelViewKey key{f, b.offset, range};
    std::lock_guard lk(texel_views_mu);
    auto owner = texel_views.find(b.buffer);
    if (owner == texel_views.end()) {
        if (texel_registry_failed_frame == frame_no) return VK_NULL_HANDLE;
        try {
            owner = texel_views.try_emplace(b.buffer).first;
        } catch (const std::exception&) {
            texel_registry_failed_frame = frame_no;
            return VK_NULL_HANDLE;
        }
    }
    TexelViews& cache = owner->second;
    auto it = cache.views.find(key);
    if (it != cache.views.end()) return it->second;
    if (cache.failed_frame == frame_no) return VK_NULL_HANDLE;   // (one failed allocation per backing and present)
    VkBufferViewCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
    ci.buffer = b.buffer;
    ci.format = f;
    ci.offset = b.offset;
    ci.range = range;
    VkBufferView view = VK_NULL_HANDLE;
    if (vkCreateBufferView(dev.device, &ci, nullptr, &view) != VK_SUCCESS) {
        cache.failed_frame = frame_no;   // (an error's output handle is undefined; never cache or destroy it)
        return VK_NULL_HANDLE;
    }
    try {
        cache.views.emplace(key, view);
    } catch (const std::exception&) {
        vkDestroyBufferView(dev.device, view, nullptr);   // (only the new, uncommitted view)
        cache.failed_frame = frame_no;
        return VK_NULL_HANDLE;
    }
    return view;
}

Texture* texture_for_present(const nvn_tex* t) {
    Texture* tex = texture_get(t, false);
    if (tex && tex->gpu_written) return tex;
    Texture* best = nullptr;   // (one rendered at its storage in another description)
    auto [a, b] = by_gpu.equal_range(t ? t->gpu : 0);
    for (auto it = a; it != b; ++it)
        if (it->second->gpu_written && (it->second->aspect & VK_IMAGE_ASPECT_COLOR_BIT) &&
            (!best || it->second->last_frame > best->last_frame))
            best = it->second;
    return best ? best : tex;
}

/// (RX_VK_LEDGER) the textures' part of a ledger snapshot (the replay's thread: the table is this thread's)
void texture_ledger_snapshot(LedgerSnap& s) {
    s.textures.reserve(textures.size());
    for (auto& kv : textures) {
        const Texture* t = kv.second.get();
        LedgerTex l;
        l.gpu = t->gpu, l.guest_size = t->guest_size, l.vk_bytes = t->bytes + t->pad, l.vk_format = (uint32_t)t->format;
        l.width = t->width, l.height = t->height, l.depth = t->depth, l.layers = t->layers, l.levels = t->levels;
        l.block_w = t->block_w, l.block_h = t->block_h;
        l.astc = t->astc, l.gpu_written = t->gpu_written, l.released = t->released;
        l.depth_aspect = (t->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
        s.textures.push_back(l);
    }
    s.spare_bytes = spare_bytes;
    {
        std::lock_guard lk(pool_mu);
        s.rt_pool_bytes = pool_bytes;
    }
    {
        std::lock_guard lk(bcc_mu);
        s.bcc_bytes = bcc_bytes, s.bcc_entries = bcc.size();
    }
    texture_stats(&s.uploads, &s.astc_gpu, &s.bytes_uploaded);
}

// (longshot #1255) The dead transient targets' switches (texture_frame's eviction reads them too). RX_VK_DEAD_TARGETS=0: none let go
// before the sweep of every 600 presents; RX_VK_DEAD_EVERY=<presents>: how often they are looked for; RX_VK_DEAD_MIN_UNUSED
bool dead_targets_on() {
    static const bool on = !getenv("RX_VK_DEAD_TARGETS") || atoi(getenv("RX_VK_DEAD_TARGETS")) != 0;
    return on;
}
uint64_t dead_every_presents() {
    static const uint64_t n = getenv("RX_VK_DEAD_EVERY") ? (uint64_t)std::max(1, atoi(getenv("RX_VK_DEAD_EVERY"))) : 1;
    return n;
}
uint64_t dead_min_unused_presents() {
    static const uint64_t n = getenv("RX_VK_DEAD_MIN_UNUSED") ? (uint64_t)std::max(1, atoi(getenv("RX_VK_DEAD_MIN_UNUSED"))) : 1;
    return n;
}
// (longshot de091ae29, #3259) The dead render targets' own switches. RX_VK_TARGET_LAYERS_OVER=0: a target of several layers
// goes only one of one layer does (an eighth of one layer drawn over); on, seven eighths of one let the whole go
bool target_layers_over_on() {
    static const bool on = !getenv("RX_VK_TARGET_LAYERS_OVER") || atoi(getenv("RX_VK_TARGET_LAYERS_OVER")) != 0;
    return on;
}
// (longshot de091ae29, #3259) RX_VK_STALE_ALIAS=0: a texture the GPU never drew stays while within the budget; on, a
// render target from the same start drawing over all of its storage after its last use lets it go (the game's 4096 x 4096
// R32F view of its D32F shadow target, 64 MB, uploaded once at the start and never used again)
bool stale_alias_on() {
    static const bool on = !getenv("RX_VK_STALE_ALIAS") || atoi(getenv("RX_VK_STALE_ALIAS")) != 0;
    return on;
}
uint64_t st_dead_swept, st_dead_swept_bytes;   // (let go by dead_targets_sweep so far)
/// (longshot #1255) Between the eviction's passes (dead_targets.h): the render targets another target was drawn over from another
/// start since their last use (target_overlap.h), unused for RX_VK_DEAD_MIN_UNUSED presents and done with by the GPU, let go as that
/// pass lets them go: nothing written back (their storage is another target's now), their images to the target pool
void dead_targets_sweep(uint64_t completed) {
    const uint64_t need = dead_min_unused_presents();
    std::vector<const Texture*> by_start;
    uint64_t longest = 0;
    for (auto& kv : textures) {
        const Texture* t = kv.second.get();
        if (!t->gpu_written || !t->first_render_frame || !t->guest_size) continue;
        by_start.push_back(t), longest = std::max(longest, t->guest_size);
    }
    if (by_start.empty()) return;
    std::sort(by_start.begin(), by_start.end(), [](const Texture* a, const Texture* b) { return a->gpu < b->gpu; });
    std::unordered_set<Texture*> gone;
    for (auto& kv : textures) {
        Texture* tex = kv.second.get();
        if (!tex->gpu_written || !tex->first_render_frame || !tex->guest_size ||
            !dead_targets::candidate(frame_no, tex->last_frame, need, tex->last_value, completed,
                                     tex->levels == 1 && (tex->layers == 1 || target_layers_over_on()) &&
                                     tex->depth <= 1))
            continue;
        const uint64_t lo = tex->gpu, hi = tex->gpu + tex->guest_size;
        auto it = std::lower_bound(by_start.begin(), by_start.end(), lo > longest ? lo - longest : 0,
                                   [](const Texture* t, uint64_t g) { return t->gpu < g; });
        for (; it != by_start.end() && (*it)->gpu < hi; ++it)
            if (*it != tex && target_overlap::shifted_over(lo, hi, tex->last_frame, (*it)->gpu, (*it)->gpu + (*it)->guest_size,
                                                           (*it)->last_written, target_layers_over_on() && tex->layers > 1)) {
                gone.insert(tex);
                break;
            }
    }
    if (gone.empty()) return;
    for (Texture* tex : gone) {   // (each one's end as the eviction's)
        st_dead_swept++, st_dead_swept_bytes += tex->bytes;
        watch_tex(tex, "evicted");
        if (remade_log_on()) {
            std::lock_guard lk(evicted_mu);
            if (evicted_at.size() > 20000) evicted_at.clear();   // (a bound: only the recent ones matter)
            evicted_at[evicted_key(tex->gpu, tex->width, tex->height, tex->nvn_format)] = {frame_no, tex->gpu_written};
            remade.erase(tex);
        }
        destroy_later(*tex);
        forget_gpu(tex);
    }
    for (auto it = textures.begin(); it != textures.end() && !gone.empty();) {
        if (gone.erase(it->second.get())) it = textures.erase(it);
        else ++it;
    }
}

/// The writes of submissions the GPU has finished become the completed ones a texture is asked about (RX_VK_WRITE_HISTORY). Also
/// from the replay, every 32 recordings: a load submits for many seconds between presents
void texture_complete_writes(uint64_t completed) {
    if (!write_history_on()) return;
    std::lock_guard lk(gpu_wrote_mu);
    gpu_hist.complete(completed);
}

// ---- (HeyListen, 2026-11-16) RX_VK_BLOCK_RECLAIM=1 (default 0): the textures' image blocks given back ----
// VMA gives a 128 MB block of the textures' pool back only when its last image goes, and the texture budget evicts by age, not by
// block: over the owner's 45-minute session (play8, 17 zones) the pool's blocks went 128 MB -> 4,096 MB while the images in them
// moved between 0.3 and 2.2 GB (676 MB in 32 blocks at the end), "free in VMA blocks" 0.2 -> 3.6 GB of the 9.6 GB the driver
// counted (89% of what it allows), and the driver's system-memory commit beside VRAM follows the blocks (memory-boundary.md 20 (b)).
// Here, every 60 presents while the pool's blocks hold RX_VK_BLOCK_RECLAIM_FREE_MB (512) or more free: a block every image of which
// is a texture uploaded from the game's memory (never drawn by the GPU, so made again from that memory if it is wanted again, as
// any evicted one is), unused for RX_VK_BLOCK_RECLAIM_UNUSED presents (1800) and done on the GPU, has those textures evicted, the
// least filled blocks first, RX_VK_BLOCK_RECLAIM_MB (256) of textures a pass at most. Their images are not kept as spares, and
// they do not start the BC cache's storing (bcc_evicting): they are not the budget's. A block holding any other image (one used
// lately, one the GPU drew, the upscaler's) stays. The line "vk: image blocks given back" says what is held and why
// (small cards, 2026-11-21, issue 118: on the cards the driver allows 6.5 GB or less of, a 3050 Ti Laptop allowed 3370 MB held
// 415 MB free in the blocks beside 1.8 GB of textures and was paged, so it is on by default there with RX_VK_BLOCK_RECLAIM_FREE_MB
// 128; RX_VK_BLOCK_RECLAIM=0 turns it off, =1 forces it on any card)
bool block_reclaim_small_card() {
    static const bool v = [] {
        uint64_t used = 0, allowed = 0;
        return vram_usage(&used, &allowed) && allowed && allowed <= (6ull << 30) + (512ull << 20);
    }();
    return v;
}
bool block_reclaim_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_BLOCK_RECLAIM");
        if (e && *e) return atoi(e) != 0;
        return block_reclaim_small_card();
    }();
    return v;
}
namespace {
int64_t st_reclaim_blocks = 0, st_reclaim_textures = 0;
uint64_t st_reclaim_bytes = 0;
void block_reclaim(uint64_t completed) {
    static const uint64_t min_unused = getenv("RX_VK_BLOCK_RECLAIM_UNUSED")
                                           ? (uint64_t)std::max(120, atoi(getenv("RX_VK_BLOCK_RECLAIM_UNUSED"))) : (block_reclaim_small_card() ? 600 : 1800);
    static const uint64_t free_min = (uint64_t)(getenv("RX_VK_BLOCK_RECLAIM_FREE_MB")
                                                    ? std::max(0, atoi(getenv("RX_VK_BLOCK_RECLAIM_FREE_MB"))) : block_reclaim_small_card() ? 96 : 512) << 20;
    static const uint64_t pass_max = (uint64_t)(getenv("RX_VK_BLOCK_RECLAIM_MB")
                                                    ? std::max(16, atoi(getenv("RX_VK_BLOCK_RECLAIM_MB"))) : 256) << 20;
    static bool told = false;
    if (!told) {
        told = true;
        logf("vk: the textures' image blocks given back (RX_VK_BLOCK_RECLAIM=1; off by default): a block whose images are all textures uploaded "
             "from memory, unused %llu presents, evicted while the blocks hold %llu MB free or more (%llu MB a pass at most)",
             (unsigned long long)min_unused, (unsigned long long)(free_min >> 20), (unsigned long long)(pass_max >> 20));
    }
    const bool report = frame_no % 600 == 0;
    static uint64_t next_look = 0;   // (after a look that found no block to give back: the next in 600 presents)
    if (frame_no < next_look && !report) return;
    std::unordered_map<VkDeviceMemory, uint32_t> images;
    uint64_t block_bytes = 0, alloc_bytes = 0;
    image_blocks_now(images, &block_bytes, &alloc_bytes);
    const uint64_t free_bytes = block_bytes - std::min(block_bytes, alloc_bytes);
    if (free_bytes < free_min && !report) return;
    // (each block's textures: those that may go, and how many images of the block are not such a texture)
    struct Block { uint32_t may = 0; uint64_t bytes = 0; std::vector<Texture*> texs; };
    std::unordered_map<VkDeviceMemory, Block> by;
    uint32_t used_lately = 0, drawn = 0;   // (images keeping a block: a texture used within min_unused, one the GPU drew)
    std::unordered_map<VkDeviceMemory, bool> held_by_use;
    for (auto& kv : textures) {
        Texture* t = kv.second.get();
        if (!t->allocation || t->sparse || t->pool_key) continue;
        const VkDeviceMemory m = image_block_of(t->allocation);
        if (!m) continue;
        const bool lately = frame_no - t->last_frame < min_unused || t->last_value > completed;
        if (t->gpu_written || lately || t->remake) {
            (t->gpu_written ? drawn : used_lately)++;
            held_by_use[m] = true;
            continue;
        }
        Block& b = by[m];
        b.may++, b.bytes += t->bytes + t->pad, b.texs.push_back(t);
    }
    std::vector<std::pair<uint64_t, VkDeviceMemory>> ready;   // (bytes, block): every image of it a texture that may go
    uint64_t ready_bytes = 0;
    for (auto& [m, b] : by) {
        const auto n = images.find(m);
        if (n == images.end() || n->second != b.may || held_by_use.count(m)) continue;
        ready.push_back({b.bytes, m});
        ready_bytes += b.bytes;
    }
    if (report) {
        uint32_t other = 0;   // (blocks held by images no texture owns: the upscaler's, scratch, spares)
        for (const auto& [m, n] : images) {
            const auto b = by.find(m);
            if (!held_by_use.count(m) && (b == by.end() || b->second.may != n)) other++;
        }
        logf("vk: image blocks given back (RX_VK_BLOCK_RECLAIM): the textures' blocks %llu MB, images in them %llu MB (%llu MB free); "
             "%zu blocks with images, %zu could go now (their textures %llu MB), held by a texture used lately or the GPU drew %zu "
             "(%u used lately, %u drawn), by other images %u; so far %lld blocks emptied, %lld textures (%llu MB) evicted, %llu of "
             "them made again (%llu within 3600 presents)", (unsigned long long)(block_bytes >> 20),
             (unsigned long long)(alloc_bytes >> 20), (unsigned long long)(free_bytes >> 20), images.size(), ready.size(),
             (unsigned long long)(ready_bytes >> 20), held_by_use.size(), used_lately, drawn, other, (long long)st_reclaim_blocks,
             (long long)st_reclaim_textures, (unsigned long long)(st_reclaim_bytes >> 20),
             (unsigned long long)st_reclaim_remade.load(), (unsigned long long)st_reclaim_remade_soon.load());
    }
    if (free_bytes < free_min) return;
    if (ready.empty()) {
        next_look = frame_no + 600;
        return;
    }
    std::sort(ready.begin(), ready.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::unordered_set<const Texture*> gone;
    uint64_t taken = 0;
    for (const auto& [bytes, m] : ready) {
        if (taken && taken + bytes > pass_max) break;
        taken += bytes;
        st_reclaim_blocks++;
        for (Texture* tex : by[m].texs) {
            st_reclaim_textures++, st_reclaim_bytes += tex->bytes + tex->pad;
            watch_tex(tex, "evicted (its image block given back)");
            if (tex->uploaded && !remade_skip_old()) {   // (made again, it is uploaded from memory: as the budget's eviction)
                std::lock_guard lk(from_memory_mu);
                if (evicted_from_memory.size() > 50000) evicted_from_memory.clear();   // (a bound)
                evicted_from_memory[evicted_key(tex->gpu, tex->width, tex->height, tex->nvn_format)] = tex->guest_size;
            }
            {
                std::lock_guard lk(reclaimed_mu);
                if (reclaimed_at.size() > 50000) reclaimed_at.clear();   // (a bound)
                reclaimed_at[evicted_key(tex->gpu, tex->width, tex->height, tex->nvn_format)] = frame_no;
            }
            if (remade_log_on()) {
                std::lock_guard lk(evicted_mu);
                remade.erase(tex);
            }
            tex->ci_key = 0;   // (not kept as a spare image: it would hold the block)
            destroy_later(*tex);
            forget_gpu(tex);
            gone.insert(tex);
        }
    }
    for (auto it = textures.begin(); it != textures.end();)
        it = gone.count(it->second.get()) ? textures.erase(it) : std::next(it);
}
}  // namespace

/// (longshot) A finalized texture the GPU drew whose storage the game has since written over (the CPU wrote three quarters of it or more
/// since it was finalized): its image holds nothing that memory holds on the console, and a draw that sampled it would take the
/// memory's contents over its texels (texture_touch). Only a texture of 32 KB or more: a small one shares its pages with what the game
/// keeps beside it, and a write there says nothing of it. The eviction pass lets such a texture go whatever the budget says
bool finalized_obsolete(const Texture& t) {
    if (!t.released || !t.gpu_written || t.gpu >= (1ull << 40) || t.guest_size < (32ull << 10)) return false;
    static thread_local Ranges written;
    written.clear();
    memory_written_runs(t.guest, t.guest_size, t.release_gen, written);
    uint64_t sum = 0;
    for (const auto& r : written) sum += r.second - r.first;
    return sum * 4 >= t.guest_size * 3;
}
void texture_frame(uint64_t completed) {
    kinds_file_frame();   // (Longshot de091ae29 port, RX_VK_ASTC_BC1/BC5: the kinds file's age, one frame a check)
    ledger_frame();   // (RX_VK_LEDGER)
    upload_frame_report();
    if (bcc_cap() || bcd_on()) {   // (TICK-051: the BC cache's entries let go, and every 600 frames what it did)
        bcc_free_done(completed);
        if (frame_no % 300 == 150) bcc_trim_idle();
        if (bcd_on() && frame_no % 15 == 0 && host && host->perf_info) {   // (TEXCACHE: the map now, for the maps' lists)
            char name[120] = "";
            int64_t movie[5] = {};
            host->perf_info(name, sizeof name, movie);
            bcdisk::set_map(name);
            if (frame_no % 1800 == 0) bcdisk::save_maps();
        }
        if (bcd_on()) {   // (TEXCACHE: writes stopped, said once)
            static bool told;
            if (!told && bcdisk::store().write_off.load(std::memory_order_relaxed)) {
                told = true;
                const char* w = bcdisk::store().write_off_why.load();
                logf("vk: BC disk cache: no more writes this session (%s); what is on disk is still read", w ? w : "?");
            }
        }
        if (bcd_on() && frame_no % 600 == 0) {   // (TEXCACHE)
            bcdisk::Store& d = bcdisk::store();
            size_t pool_n, pend_n;
            uint64_t pool_b;
            {
                std::lock_guard lk(bcd_mu);
                pool_n = bcd_pool.size(), pool_b = bcd_pool_bytes, pend_n = bcd_pending.size();
            }
            logf("vk: BC disk cache (RX_VK_BC_DISK): %lld textures from it (%llu MB), %lld found on disk, %lld not; render thread %.1f ms "
                 "in all (the longest %.3f ms); read ahead %lld (%llu MB, %lld ms on its thread, pool full %lld times), pool %zu "
                 "(%llu MB, peak %llu), %lld not taken in time; written %lld (%llu MB, %lld ms), %zu waiting for the GPU, %lld MB "
                 "for the writer, %lld not written (backlog full); copied forward %lld, rotations %lld, bad %lld; on disk %llu MB; "
                 "the index took %lld ms%s; maps: %lld changes, %lld keys listed, %lld read from the map's list (%lld MB, pool full %lld times); held back %lld (in %lld, timed out %lld; keys %.0f ms; presents with one held %lld, the longest hold %.0f ms); pool let go of %lld stale for newer runs; keys hashed %.0f ms; not for the cache: "
                 "part of a texture %lld (%lld MB), BC3/resized %lld (%lld MB), not BC %lld (%lld MB), other %lld (%lld MB)",
                 (long long)d.st_hits.load(), (unsigned long long)(d.st_hit_bytes.load() >> 20), (long long)d.st_probe_found.load(),
                 (long long)d.st_probe_missing.load(), (double)st_bcd_rt_ns.load() / 1e6, (double)st_bcd_rt_max_ns.load() / 1e6,
                 (long long)d.st_ahead.load(), (unsigned long long)(d.st_ahead_bytes.load() >> 20), (long long)d.st_read_ms.load(),
                 (long long)d.st_ahead_full.load(), pool_n, (unsigned long long)(pool_b >> 20),
                 (unsigned long long)(st_bcd_pool_peak.load() >> 20), (long long)st_bcd_pool_dropped.load(),
                 (long long)d.st_written.load(), (unsigned long long)(d.st_write_bytes.load() >> 20), (long long)d.st_write_ms.load(),
                 pend_n, (long long)(d.write_pending.load() >> 20), (long long)d.st_write_skipped.load(), (long long)d.st_forward.load(),
                 (long long)d.st_rotations.load(), (long long)d.st_bad.load(), (unsigned long long)(bcdisk::disk_bytes() >> 20),
                 (long long)d.st_scan_ms.load(), d.ready.load() ? "" : " (not done)", (long long)d.st_map_changes.load(),
                 (long long)d.st_map_listed.load(), (long long)d.st_map_read.load(), (long long)(d.st_map_read_bytes.load() >> 20),
                 (long long)d.st_map_full.load(), (long long)st_bcd_held.load(),
                 (long long)st_bcd_held_in.load(), (long long)st_bcd_held_out.load(), st_bcd_hold_key_ns.load() / 1e6,
                 (long long)st_bcd_hold_frames.load(), st_bcd_hold_max_ns.load() / 1e6,
                 (long long)st_bcd_pool_evicted.load(),
                 st_bcd_key_ns.load() / 1e6, (long long)st_bcd_why_n[BCD_PART].load(), (long long)(st_bcd_why_b[BCD_PART].load() >> 20),
                 (long long)st_bcd_why_n[BCD_BC3].load(), (long long)(st_bcd_why_b[BCD_BC3].load() >> 20),
                 (long long)st_bcd_why_n[BCD_NOT_BC].load(), (long long)(st_bcd_why_b[BCD_NOT_BC].load() >> 20),
                 (long long)st_bcd_why_n[BCD_OTHER].load(), (long long)(st_bcd_why_b[BCD_OTHER].load() >> 20));
        }
        if (frame_no % 600 == 0) {
            std::lock_guard lk(bcc_mu);
            logf("vk: BC cache (RX_VK_BC_CACHE_MB): %zu entries, %llu MB; %lld textures from it (%llu MB copied), %lld stored, so far; "
                 "transcodes of bytes transcoded before %lld; not stored %lld (RX_VK_BC_CACHE_LAZY %d, storing all: %s)",
                 bcc.size(), (unsigned long long)(bcc_bytes >> 20), (long long)st_bcc_hits.load(),
                 (unsigned long long)(st_bcc_hit_bytes.load() >> 20), (long long)st_bcc_stores.load(),
                 (long long)st_bcc_again.load(), (long long)st_bcc_skipped.load(), bcc_lazy() ? 1 : 0,
                 !bcc_lazy() || bcc_evicting.load() ? "yes" : "no");
        }
    }
    frame_upload_ns.store(0, std::memory_order_relaxed);
    defer_frame_end(st_deferred_frame.load(std::memory_order_relaxed));   // (the deferral's age)
    if (const int64_t d = st_deferred_frame.exchange(0, std::memory_order_relaxed)) {
        // (the views and descriptor sets resolved to the placeholder this frame go stale, as when textures go: the next frame
        // looks those textures up again, and uploads them)
        destroy_gen_bump(nullptr);
        static int told;
        if (told++ < 40 || st_deferred.load(std::memory_order_relaxed) % 2000 < d)
            logf("vk: %lld new ASTC textures left for a later frame (this frame's uploads took their budget; %lld so far)", (long long)d,
                 (long long)st_deferred.load(std::memory_order_relaxed));
    }
    completed_value = completed;
    texture_complete_writes(completed);
    frame_no++;
    drawn_writeback_frame();
    {   // (staging arenas the GPU is done with, beyond 256 MB of them, and any over 64 MB: freed. A scene change stages
        // hundreds of MB to over a GB (the course maps, the terrain's ASTC arrays), and that host memory was kept)
        // (hookshot: 64 on a card of 6 GB or less. On one with resizable BAR the arenas are VRAM: VMA puts a host-visible buffer the GPU
        // reads (STORAGE: the ASTC decoder) in DEVICE_LOCAL | HOST_VISIBLE. The RTX 4050 Laptop held 4 idle ones, 256 MB of 5.7 GB, through
        // all of Kokiri gameplay, which stages ~nothing. A scene change makes the ones it needs again. RX_VK_STAGING_KEEP_MB=256: as before)
        static const uint64_t keep = []() -> uint64_t {
            if (const char* e = getenv("RX_VK_STAGING_KEEP_MB")) return (uint64_t)atoi(e) << 20;
            uint64_t used = 0, allowed = 0;
            return (vram_usage(&used, &allowed) && allowed <= (6ull << 30) + (512ull << 20) ? 64ull : 256ull) << 20;
        }();
        uint64_t kept = 0;
        // (RX_VK_STAGING_HOST budget-aware) an idle arena in the small device-local host-visible heap is freed at once while that heap
        // is over the driver's budget: it had room when it was made, then the recording streams and the page table grew (Market:
        // one kept arena held it at 291 of 256 MB until its 30 s were up). The next one made goes to system memory
        bool bar_over = false;
        for (const Arena& x : arenas) if (x.in_bar) { bar_over = bar_heap_over(); break; }
        for (auto it = arenas.begin(); it != arenas.end();) {
            const bool idle = it->value <= completed && it->value != rec_value;
            // (and one nothing has staged into for 30 s: Kokiri Forest's gameplay stages next to nothing, and the 64 MB it kept are VRAM
            // behind the BAR. A load makes one again. RX_VK_STAGING_IDLE_S=<n>: that long, 0: kept)
            static const int64_t idle_s = getenv("RX_VK_STAGING_IDLE_S") ? atoll(getenv("RX_VK_STAGING_IDLE_S")) : 30;
            const bool stale = idle_s && std::chrono::steady_clock::now() - it->used_at > std::chrono::seconds(idle_s);
            // (and up to 256 MB of the ones staged into in the last 2 s stay whatever `keep` is. An arena is free for reuse once
            // the GPU finished the submission that read it, which is after the next frame staged, so frames that stage in a row
            // need two taking turns: with 64 MB kept, the idle one of the two went at every second present and the frame after
            // made a 64 MB arena again, 9 to 41 ms each on a Steam Deck. RX_VK_STAGING_BURST_S=<n>: that long, 0: as before)
            // (not while VRAM is near what the driver allows, pool_pressure as the frame before left it: on a card of 6.5 GB or
            // less the arenas are VRAM behind the BAR, and the 192 MB more would come off what the load's textures need)
            static const int64_t burst_s = getenv("RX_VK_STAGING_BURST_S") ? atoll(getenv("RX_VK_STAGING_BURST_S")) : 2;
            const bool recent = burst_s && !pool_pressure && std::chrono::steady_clock::now() - it->used_at < std::chrono::seconds(burst_s);
            const uint64_t allowed = recent ? std::max<uint64_t>(keep, 256ull << 20) : keep;
            if (idle && (it->size > staging_arena_bytes() || kept + it->size > allowed || stale || (it->in_bar && bar_over))) {
                destroy_buffer(it->buffer, it->allocation);
                it = arenas.erase(it);
                continue;
            }
            kept += it->size;
            ++it;
        }
        if (frame_no % 600 == 0) {   // (the process's memory now and then: what the host side holds)
            PROCESS_MEMORY_COUNTERS_EX pm{};
            pm.cb = sizeof pm;
            if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm))
                logf("vk: memory: working set %llu MB (peak %llu), private %llu MB, staging %llu MB in %zu arenas, %llu made "
                     "so far (%.0f ms)",
                     (unsigned long long)(pm.WorkingSetSize >> 20), (unsigned long long)(pm.PeakWorkingSetSize >> 20),
                     (unsigned long long)(pm.PrivateUsage >> 20), (unsigned long long)(kept >> 20), arenas.size(),
                     (unsigned long long)st_arena_makes.load(), st_arena_make_ns.load() / 1e6);
#if defined(__linux__) && defined(__GLIBC__)
            // (glibc's heap: what its arenas hold free. The shader translation and the loads' decoding leave their garbage spread through
            // the threads' arenas (26 of them, 1.2 GB resident in Kokiri Forest, the heap's growth in a scene change never going back),
            // and a free chunk's pages are the process's till malloc_trim gives them to the system. Asked on a worker, when 192 MB or
            // more are free: RX_VK_MALLOC_TRIM_MB=<n>: that many, 0: never; the "vk: malloc:" line says what the arenas hold)
            // (every 1800 presents: mallinfo2 walks every free chunk of every arena with its lock held)
            static std::atomic<bool> busy{false};
            if (frame_no % 1800 == 0 && !busy.exchange(true))
                jobs_push([] {
                    static const uint64_t trim_mb = getenv("RX_VK_MALLOC_TRIM_MB") ? (uint64_t)atoll(getenv("RX_VK_MALLOC_TRIM_MB")) : 192;
                    const struct mallinfo2 a = mallinfo2();
                    PROCESS_MEMORY_COUNTERS_EX pm0{};
                    pm0.cb = sizeof pm0;
                    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm0, sizeof pm0);
                    logf("vk: malloc: %llu MB in arenas (%llu MB in use, %llu MB free, %llu MB of it at the tops), %llu MB mapped",
                         (unsigned long long)(a.arena >> 20), (unsigned long long)(a.uordblks >> 20), (unsigned long long)(a.fordblks >> 20),
                         (unsigned long long)(a.keepcost >> 20), (unsigned long long)(a.hblkhd >> 20));
                    if (trim_mb && (a.fordblks >> 20) >= trim_mb) {
                        const auto t0 = std::chrono::steady_clock::now();
                        malloc_trim(0);
                        PROCESS_MEMORY_COUNTERS_EX pm1{};
                        pm1.cb = sizeof pm1;
                        K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm1, sizeof pm1);
                        logf("vk: malloc_trim: %llu MB free in the arenas now, the process's private memory %llu -> %llu MB (%.0f ms)",
                             (unsigned long long)(mallinfo2().fordblks >> 20), (unsigned long long)(pm0.PrivateUsage >> 20),
                             (unsigned long long)(pm1.PrivateUsage >> 20),
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                    }
                    busy = false;
                });
#endif
        }
    }
    bc_scratch_idle();
    if (remake_pending.load(std::memory_order_relaxed)) {   // (TICK-031: BC1 textures an upload found alpha in, once the GPU is
        // done with them: the next use makes them again, as BC7 (their storage has alpha now), and uploads them)
        for (auto it = textures.begin(); it != textures.end();) {
            Texture* tex = it->second.get();
            if (!tex->remake || tex->last_value > completed) {
                ++it;
                continue;
            }
            remake_pending--;
            astc_bc_st.remade++;
            watch_tex(tex, "made again as BC7");
            if (tex->uploaded && !remade_skip_old()) {
                std::lock_guard lk(from_memory_mu);
                evicted_from_memory[evicted_key(tex->gpu, tex->width, tex->height, tex->nvn_format)] = tex->guest_size;
            }
            if (remade_log_on()) {
                std::lock_guard lk(evicted_mu);
                remade.erase(tex);
            }
            destroy_later(*tex);
            forget_gpu(tex);
            it = textures.erase(it);
        }
    }
    // (relink, pixl27; RX_VK_DESTROY_PER_FRAME=<n>, default 24, 0: no cap) At most that many dead textures a frame go to the
    // reaper, the rest at the next frames: the sweep every 600 frames retired ~300 at once outdoors, and their destruction (kernel
    // calls each) was a 15-30 ms hitch every 10 s. A render target's image going to the pool, and a spare kept, do not count. A
    // backlog of over eight frames' worth is worked off in about half a second (dead / 30 a frame), and with VRAM within 5% of what
    // the driver allows (or past it) the cap is lifted: the dead textures' memory is what the next ones need
    static const int per_frame_cfg = getenv("RX_VK_DESTROY_PER_FRAME") ? std::max(0, atoi(getenv("RX_VK_DESTROY_PER_FRAME"))) : 0;   // (off by default since 2026-11-22: 24 was ReLink's; the 5070 A/B was noise; the 3050 decides)
    int per_frame = per_frame_cfg ? per_frame_cfg : INT_MAX;
    if (per_frame_cfg && dead.size() > (size_t)per_frame * 8) {
        uint64_t vu = 0, va = 0;
        if (vram_usage(&vu, &va, nullptr) && va && vu > va / 100 * 95) per_frame = INT_MAX;
        else per_frame = std::max(per_frame, (int)(dead.size() / 30));
    }
    int destroyed = 0;
    for (auto it = dead.begin(); it != dead.end() && destroyed < per_frame;) {
        if (it->value > completed) {
            ++it;
            continue;
        }
        if (it->pool_key) {   // (a render target's image: kept for the next of its shape, above)
            pool_put(*it);
            it = dead.erase(it);
            continue;
        }
        if (!it->views.empty())   // (on the reaper, before the image's own end: vk_vma.cpp)
            reap([views = std::move(it->views)] { for (VkImageView v : views) vkDestroyImageView(dev.device, v, nullptr); });
        static const uint64_t spare_max = (uint64_t)(getenv("RX_VK_SPARE_MB") ? atoi(getenv("RX_VK_SPARE_MB")) : 256) << 20;
        const uint64_t sz = it->ci_key && it->allocation ? allocation_size(it->allocation) : 0;
        if (sz && spare_frames() && it->memory.empty() && !it->buffer && spare_bytes + sz <= spare_max) {
            spares.push_back(Spare{it->ci_key, frame_no, sz, it->image, it->allocation});
            spare_bytes += sz;
            spare_st.kept++;
        } else {
            destroy_image(it->image, it->allocation);
            destroyed++;
        }
        if (it->buffer) destroy_buffer(it->buffer, it->buffer_alloc);
        if (!it->memory.empty()) reap([m = std::move(it->memory)] { for (VkDeviceMemory x : m) vkFreeMemory(dev.device, x, nullptr); });
        it = dead.erase(it);
    }
    pool_trim();
    if (frame_no > spare_frames()) spares_free(frame_no - spare_frames());   // (TICK-031: spare images kept that long)
    if (block_reclaim_on() && frame_no % 60 == 0) block_reclaim(completed);   // (RX_VK_BLOCK_RECLAIM, above)
    // A budget: RX_VK_VRAM_MB of textures (default 4096), and less when the driver says the process is near what it
    // may have (other programs use the GPU too). The least recently used go first, down to 7/8 of it; nothing the
    // last 8 presents used, nothing recorded work may still read.
    static uint64_t own = 0;
    if (!dead_targets::pass_due(frame_no)) {
        // (longshot #1255) the dead transient targets on the presents between the passes (dead_targets.h)
        static const bool evicting = !env_on("RX_VK_NO_EVICT");
        if (dead_targets::sweep_due(frame_no, dead_every_presents(), evicting && dead_targets_on())) dead_targets_sweep(completed);
        return;
    }
    uint64_t used = 0, allowed = 0, block_free = 0;
    const bool known = vram_usage(&used, &allowed, &block_free);
    if (known && allowed && used > allowed / 20 * 17) spares_free(~0ull);   // (TICK-031: no spare images near the limit)
    if (!own)   // (RX_VK_VRAM_MB, else 28% on <=4.5GB, 45% on <=8GB, 70% otherwise)
        own = getenv("RX_VK_VRAM_MB") ? (uint64_t)atoi(getenv("RX_VK_VRAM_MB")) << 20
              : known                ? std::min<uint64_t>(allowed / 100 * (allowed <= (4608ull << 20) ? 28 : allowed <= (8704ull << 20) ? 45 : 70), 6144ull << 20)
                                     : 4096ull << 20;
    // (hookshot: at most 6 GB: a 16 GB card's 10.8 GB filled up, read as a leak: 105, 106. On a card of 8 GB or less, 45% of what the
    // driver allows, not 70%: the game's other VRAM (render targets, the pools' mirrors and imports, buffers, pipelines) is ~3.5-3.8 GB
    // in Hyrule Field, so 70% (5.1 GB of an 8 GB card's 7.3) put the whole past what the card holds. The driver paged VRAM to system
    // memory and the GPU time went from ~13 to 55 ms a frame for good: an RTX 3060 Ti at 14 fps ten seconds into play, #1400's
    // RTX 4050 at 5 fps. RX_VK_VRAM_MB=<MB>: the old size, or any)
    {   // (hookshot) an integrated GPU's "VRAM" is the system's RAM, which the game's own ~10 GB also needs: 70% of what the driver allows
        // was 5.3 GB of textures on a 16 GB laptop with a Radeon 780M, and the PC ran out of memory in Hyrule Field within minutes
        // (Discord, 2026-11-09). At most 2.5 GB there unless RX_VK_VRAM_MB says otherwise
        static bool told;
        if (!getenv("RX_VK_VRAM_MB") && dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && own > (2560ull << 20)) {
            own = 2560ull << 20;
            if (!told) told = true, logf("vk: an integrated GPU shares the system's RAM: textures at most 2560 MB (RX_VK_VRAM_MB=<MB>: other)");
        }
    }
    const bool preset_budget = opts.vram_mb > 0 && preset_caps_memory();   // (a smaller preset on a bigger card: the card's own)
    uint64_t budget = preset_budget ? ((uint64_t)opts.vram_mb << 20) : own;
    if (preset_budget && known) {
        // Safety clamp: do not exceed 75% of driver-allowed memory on constrained VRAM (prevents VK_ERROR_DEVICE_LOST)
        budget = std::min(budget, (allowed / 4) * 3);
    }
    // (near what the driver allows, the budget shrinks by the excess. The excess of what the process holds less the
    // free space in VMA's blocks, which new images take before VMA makes a block: measured by the blocks alone, the
    // textures evicted freed space inside them that the driver still counted, so 10 frames later the budget shrank
    // again. A race kept ~3 GB free in the blocks and evicted and made again ~100 textures every 10 frames (1300 at
    // once), mostly the same ones: their uploads and decodes, and images made empty in the frame that drew them.
    // The driver's own count near its limit (97%) still squeezes, whatever the blocks hold free: then it pages VRAM
    // out. RX_VK_BUDGET_BY_BLOCKS=1: as before)
    static const bool by_blocks = getenv("RX_VK_BUDGET_BY_BLOCKS") != nullptr;
    const bool small_card = known && allowed <= (4608ull << 20);
    const uint64_t pressure = by_blocks ? used : used - std::min(used, small_card ? block_free / 2 : block_free);
    const uint64_t soft_line = small_card ? (allowed / 100 * 87) : (allowed / 10 * 9);
    pool_pressure = !known ? 0 : used > allowed / 100 * (small_card ? 95 : 97) ? 2 : pressure > soft_line ? 1 : 0;
    if (known && pressure > soft_line) {
        const uint64_t over = pressure - soft_line;
        budget = std::min(budget, total_bytes > over ? total_bytes - over : 0);
    }
    static const uint64_t line_pct = dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 90
                                     : (device_vram_bytes() && device_vram_bytes() <= (4608ull << 20) ? 91 : 97);
    const uint64_t count_line = allowed / 100 * line_pct;
    if (known && !by_blocks && used > count_line) {
        const uint64_t over = used - count_line;
        budget = std::min(budget, total_bytes > over ? total_bytes - over : 0);
    }
    // (longshot #404) and pipelines the driver refused for want of memory since the last look (guarded_graphics_held,
    // guarded_compute_held count them): the count's excess over its line, 256 MB at least, whatever the count said. The count is
    // read every 10 frames (3 s at an integrated GPU's 3.5 fps); the refusals say it sooner
    static int64_t refusals_seen = 0;
    const int64_t refusals = st_driver_out_of_memory.load(std::memory_order_relaxed);
    if (refusals != refusals_seen && known && !by_blocks) {
        const uint64_t over = std::max<uint64_t>(used > count_line ? used - count_line : 0, 256ull << 20);
        budget = std::min(budget, total_bytes > over ? total_bytes - over : 0);
        static int told;
        if (told++ < 8)
            logf("vk: the driver refused %lld pipeline(s) for want of memory (%llu MB used of %llu allowed): the textures give up %llu MB",
                 (long long)(refusals - refusals_seen), (unsigned long long)(used >> 20), (unsigned long long)(allowed >> 20),
                 (unsigned long long)(over >> 20));
    }
    refusals_seen = refusals;
    // (Longshot 91a1ae8b) and Windows' commit limit (RAM plus the page file): every VRAM block is charged to the process's commit, as
    // the guest's memory is. A run on an RTX 4060 Ti held private commit at the VRAM blocks plus ~21 GB the whole way (19.3 GB at the
    // start, 35.4 GB in Hyrule Field with 13.3 GB of blocks); a 16 GB PC with a fixed 32 GB page file reached its 47.9 GB limit
    // at 33.9 GB of its own, a guest commit failed while an area loaded, and the game's next write there crashed it. HeyListen
    // issues 55 and 62: the renderer's own C++ allocation was the one refused (0x20474343) on a 32 GB PC. Below the reserve the
    // shortfall comes off the textures' budget, as the driver's limit's excess does above; the eviction and the compaction then
    // give blocks back. RX_VK_COMMIT_RESERVE_MB=<MB> (default 2560; 0: off)
    {
        uint64_t commit_free = 0;
        const uint64_t reserve = commit_reserve();
        if (reserve && commit_headroom(&commit_free) && commit_free < reserve) {
#ifdef _WIN32
            const int64_t grow_now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            // (the busy flag first: while a try runs, its thread owns the rule's state; the flag is cleared after its last write)
            if (commit_grow_on() && !commit_grow_busy.load() &&
                commit_grow_rule::should_try(commit_grow_state, commit_free, reserve, grow_now) && !commit_grow_busy.exchange(true)) {
                const uint64_t ask = commit_grow_rule::ask_bytes(commit_free, reserve);
                commit_grow_rule::started(commit_grow_state, grow_now);
                try {
                    std::thread(commit_grow_try, ask).detach();
                } catch (...) {
                    commit_grow_busy.store(false);
                }
            }
#endif
            const uint64_t over = reserve - commit_free;
            budget = std::min(budget, total_bytes > over ? total_bytes - over : 0);
            static uint64_t said_at;
            if (!said_at || frame_no - said_at >= 600) {
                said_at = frame_no;
                logf("vk: commit limit near: %llu MB of commit left (reserve %llu MB); the textures' budget down to %llu MB of "
                     "their %llu MB (RX_VK_COMMIT_RESERVE_MB)", (unsigned long long)(commit_free >> 20),
                     (unsigned long long)(reserve >> 20), (unsigned long long)(budget >> 20),
                     (unsigned long long)(total_bytes >> 20));
            }
        }
    }
    // (LAP2, RX_VK_MEM_GUARD=1) and the PC's available physical RAM on an integrated GPU, whose memory it is: the commit limit above
    // does not see it (16 GB of commit were left when the PC had 3 MB of RAM and AMD's driver stopped the process, 0xc0000409). Under
    // 1536 MB the shortfall comes off the textures' budget (512 MB at least left), as Linux's pressure hold does below
    if (ram_guard_blocks() && dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
        {   // (the heaps the GPU reaches, the device heaps' use counted with the system heaps': past their size less the headroom the
            // textures give up the excess; the driver needs room of its own, vk_ram_guard.cpp)
            uint64_t du = 0, db = 0, su = 0, sb = 0;
            static const uint64_t head = getenv("RX_VK_MEM_GUARD_GTT_MB") ? (uint64_t)std::max(0, atoi(getenv("RX_VK_MEM_GUARD_GTT_MB"))) << 20 : 1024ull << 20;
            if (head && vram_usage_now(&du, &db) && system_heap_usage(&su, &sb) && sb && du + su + head > sb) {
                const uint64_t over = du + su + head - sb;
                budget = std::min(budget, std::max<uint64_t>(total_bytes > over ? total_bytes - over : 0, 256ull << 20));
                static uint64_t said_at;
                if (!said_at || frame_no - said_at >= 300) {
                    said_at = frame_no;
                    logf("vk: memory guard: the heaps the GPU reaches hold %llu MB of %llu MB (headroom %llu MB); the textures' budget down to %llu MB of their %llu MB",
                         (unsigned long long)((du + su) >> 20), (unsigned long long)(sb >> 20), (unsigned long long)(head >> 20),
                         (unsigned long long)(budget >> 20), (unsigned long long)(total_bytes >> 20));
                }
            }
        }
        const uint64_t avail = ram_avail_mb();
        const uint64_t reserve = ram_guard_reserve_mb() ? 1536 : 0;
        if (reserve && avail != UINT64_MAX && avail < reserve) {
            const uint64_t over = (reserve - avail) << 20;
            budget = std::min(budget, std::max<uint64_t>(total_bytes > over ? total_bytes - over : 0, 512ull << 20));
            static uint64_t said_at;
            if (!said_at || frame_no - said_at >= 300) {
                said_at = frame_no;
                logf("vk: RAM guard: %llu MB of RAM available (reserve %llu MB); the textures' budget down to %llu MB of their %llu MB",
                     (unsigned long long)avail, (unsigned long long)reserve, (unsigned long long)(budget >> 20),
                     (unsigned long long)(total_bytes >> 20));
            }
        }
    }
#if defined(__linux__)
    // (Longshot f1b17d59) and Linux's memory pressure (MemAvailable and SwapFree in /proc/meminfo, linux_pressure.h): the device
    // heap can report room while the PC has none left, because every VMA block, staging arena, spare capture buffer and imported
    // pool is kernel-pinned in physical RAM and cannot be swapped out. Sampled every 30 presents (and once at the start). Below
    // RX_VK_AVAIL_RESERVE_MB (1536) of MemAvailable or RX_VK_COMMIT_RESERVE_MB (2560) of MemAvailable + SwapFree, PressureHold
    // cuts the texture budget on an integrated GPU (where VRAM is system RAM) from the texture total at entry, with a 512 MB
    // floor, and steps it back up once both reserves clear by 256 MB. On a discrete card VRAM and RAM are different memories and
    // the budget is not cut (the RAM-side valves run on every GPU: malloc_trim, the staging arenas, the idle imports in
    // vk_memory.cpp, which read linux_pressure_shortfall). Issue 88's Arc B580 is one, with 31 GB: nothing here would have been
    // the death, and the driver's compiles are compile_gate.h's).
    {
        static linux_pressure::PressureHold hold;
        static uint64_t cached_avail = 0, cached_swap = 0, held_cached = UINT64_MAX;
        static bool cached_has_swap = true, have_meminfo = false;
        static const bool igpu = dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        const uint64_t avail_res = linux_avail_reserve(), commit_res = commit_reserve();
        if (!avail_res && !commit_res) {
            hold = linux_pressure::PressureHold{};
            held_cached = UINT64_MAX;
            have_meminfo = false;
            linux_shortfall_bytes.store(0, std::memory_order_relaxed);
        } else if (frame_no % linux_pressure::kSampleEveryPresents == 0) {   // (a file read: not every present)
            have_meminfo = linux_pressure::read_meminfo(&cached_avail, &cached_swap, nullptr, nullptr, &cached_has_swap);
            if (have_meminfo) {
                const bool was_active = hold.active;
                const uint64_t over = linux_pressure::shortfall(cached_avail, cached_swap, avail_res, commit_res, cached_has_swap);
                linux_shortfall_bytes.store(over, std::memory_order_relaxed);
                linux_shortfall_seq.fetch_add(1, std::memory_order_release);
                held_cached = hold.step(total_bytes, cached_avail, cached_swap, avail_res, commit_res,
                                        linux_pressure::kClearMargin, linux_pressure::kBudgetFloor, cached_has_swap);
                if (hold.active) {
                    if (igpu) budget = std::min(budget, held_cached);
                    static uint64_t said_at;
                    if (hold.active != was_active || !said_at || frame_no - said_at >= 600) {
                        said_at = frame_no;
                        if (igpu)
                            logf("vk: memory pressure on Linux: %llu MB available, %llu MB swap free (reserves %llu / %llu MB); the "
                                 "textures' budget %s %llu MB of their %llu MB (RX_VK_AVAIL_RESERVE_MB, RX_VK_COMMIT_RESERVE_MB)",
                                 (unsigned long long)(cached_avail >> 20), (unsigned long long)(cached_swap >> 20),
                                 (unsigned long long)(avail_res >> 20), (unsigned long long)(commit_res >> 20),
                                 budget < total_bytes ? "down to" : "held at", (unsigned long long)(budget >> 20),
                                 (unsigned long long)(total_bytes >> 20));
                        else
                            logf("vk: memory pressure on Linux: %llu MB available, %llu MB swap free (reserves %llu / %llu MB); the "
                                 "textures' budget is not cut on a discrete GPU (%llu MB, %llu MB in use) (RX_VK_AVAIL_RESERVE_MB, "
                                 "RX_VK_COMMIT_RESERVE_MB)", (unsigned long long)(cached_avail >> 20),
                                 (unsigned long long)(cached_swap >> 20), (unsigned long long)(avail_res >> 20),
                                 (unsigned long long)(commit_res >> 20), (unsigned long long)(budget >> 20),
                                 (unsigned long long)(total_bytes >> 20));
                    }
                }
            }
        }
    }
#endif
    // (TICK-023) from what the driver allows (VK_EXT_memory_budget), less a margin: the whole process held to
    // RX_VK_VRAM_TARGET_PCT of it (80), the textures getting what the rest (mirrors, pools, pipelines, streams, swapchain and the
    // free space VMA's blocks hold) leaves. A 12 GB card ran at 9.8 of 10.9 GB allowed with the textures at 5.6 GB under the
    // fixed 6 GB, and 11.6 GB in the overlay. Large images have memory of their own (vk_vma.cpp), so evicting them lowers `used`. Not below 1 GB
    static const uint64_t target_pct = getenv("RX_VK_VRAM_TARGET_PCT") ? (uint64_t)std::clamp(atoi(getenv("RX_VK_VRAM_TARGET_PCT")), 40, 95) : 80;
    if (known && !getenv("RX_VK_VRAM_MB")) {
        const uint64_t target = allowed / 100 * target_pct;
        // (the free space in VMA's blocks counted up to 512 MB: evicting a pooled texture moves its bytes there, and counted whole
        // the budget fell by what each eviction freed, down to 2.6 GB with 4 GB free in the blocks)
        // (TICK-030: counted whole as reusable, which it is: new images take it before VMA makes a block. Evicting a pooled
        // texture moves its bytes from the textures to the free space, so `rest` does not move and the budget does not ratchet)
        static const bool free_capped = getenv("RX_VK_BUDGET_FREE_CAPPED") != nullptr;   // (TICK-023's 512 MB cap)
        const uint64_t held = used - std::min(used, block_free) + (free_capped ? std::min<uint64_t>(block_free, 512ull << 20) : 0);
        const uint64_t rest = held > total_bytes ? held - total_bytes : 0;
        // (Longshot 8941d01b4, #2082) the 1 GB floor holds only within the allowance: past it the driver pages, and what stays is the
        // working set (the `recent` floor below). vram_allowance.h floor_within
        budget = std::min(budget, std::max<uint64_t>(target > rest ? target - rest : 0, vram_allowance::target_floor(used, allowed)));
    }
    // (TICK-023) an image VRAM refused since the last check (it went to system memory, read over PCIe): down to 7/8 of what
    // the textures hold now, the least recently used going before the next one is refused too
    static int failures_seen = 0;
    const int failures = vram_alloc_failures.load(std::memory_order_relaxed);
    if (failures != failures_seen) {
        failures_seen = failures;
        budget = std::min(budget, total_bytes / 8 * 7);
        static int logged;
        if (logged++ < 20) logf("vk: VRAM refused an image (%d so far): textures %llu MB, budget now %llu MB", failures,
                                (unsigned long long)(total_bytes >> 20), (unsigned long long)(budget >> 20));
    }
    // (TICK-030) never below what the last presents drew from, and an eighth more: under it every check evicted what the
    // next frames made again (the user's log: 5.2 GB budget, 6.2 GB of textures, 630 textures retired at once, every 10
    // presents). What goes then is only what has not been used for a while (min_unused below)
    {
        uint64_t recent = 0;
        for (auto& kv : textures)
            if (frame_no - kv.second->last_frame < 8) recent += kv.second->bytes + kv.second->pad;
        budget = std::max(budget, std::min(recent + recent / 8, total_bytes));
    }
    if (frame_no % 600 == 0) {
        vma_log_heaps();
        { char r[200]; reap_report(r, sizeof r); logf("vk: %s (RX_VK_REAP)", r); }
        vma_log_image_blocks();
        {
            std::lock_guard lk(pool_mu);
            if (pool_shapes_on()) logf("vk: render target images made new, by shape (RX_VK_POOL_SHAPES): %s%s", pool_shapes_report().c_str(), pool_diag_on() ? pool_time_report().c_str() : "");
            logf("vk: render target images: %llu reused from the pool, %llu made new, %llu destroyed from it; it holds %llu "
                 "(%llu MB, %llu MB of them small)%s", (unsigned long long)st_pool_reused, (unsigned long long)st_pool_made,
                 (unsigned long long)st_pool_destroyed, (unsigned long long)pool_n, (unsigned long long)(pool_bytes >> 20), (unsigned long long)(pool_small_bytes >> 20),
                 pool_cap() ? (pool_pressure >= 2 ? ", VRAM critical: given back" : pool_pressure == 1 ? ", VRAM short: halved" : "") : " (RX_VK_TARGET_POOL_MB=0)");
        }
        if (compute_only_on())
            logf("vk: compute-only images (RX_VK_COMPUTE_ONLY_IMAGES): %d made without the attachment usage, %d made again with it",
                 st_no_attach_made.load(), st_no_attach_upgraded.load());
        uint32_t samplers_made = 0, samplers_waiting = 0, samplers_limit = 0;   // (longshot #442: a count that grows without end shows)
        uint64_t samplers_retired = 0, samplers_destroyed = 0;
        sampler_counts(&samplers_made, &samplers_waiting, &samplers_retired, &samplers_destroyed, &samplers_limit);
        {   // (LAP2) the memory guard's refusals so far
            int64_t gp = 0, gd = 0, gb = 0;
            if (ram_guard_counts(&gp, &gd, &gb))
                logf("vk: memory guard: %lld descriptor pools refused, %lld draws left out for want of one, %lld memory blocks refused so far",
                     (long long)gp, (long long)gd, (long long)gb);
        }
        logf("vk: VRAM: %llu MB used of %llu MB allowed (%llu MB of it free in the blocks); textures %llu MB (budget %llu "
             "MB), %zu textures; samplers %u made (the device allows %u), %u retired waiting for the GPU, %llu retired and %llu destroyed "
             "so far", (unsigned long long)(used >> 20), (unsigned long long)(allowed >> 20),
             (unsigned long long)(block_free >> 20), (unsigned long long)(total_bytes >> 20),
             (unsigned long long)(budget >> 20), textures.size(), samplers_made, samplers_limit, samplers_waiting,
             (unsigned long long)samplers_retired, (unsigned long long)samplers_destroyed);
        {   // (TICK-023) by category: textures by kind, the mirrors, the rest (pools' staging, pipelines, streams, swapchain,
            // upscaler, VMA's free block space), against the heaps' budget
            uint64_t k_astc = 0, k_rt = 0, k_fin = 0, k_other = 0;
            for (auto& kv : textures) {
                const Texture* t = kv.second.get();
                (t->astc ? k_astc : t->gpu_written ? (t->released ? k_fin : k_rt) : k_other) += t->bytes + t->pad;
            }
            int64_t mn = 0, sb = 0, sc = 0, wb = 0;
            uint64_t mirror_mb = 0;
            memory_stats(&mn, &mirror_mb, &sb, &sc, &wb);
            const uint64_t tex_mb = (k_astc + k_rt + k_fin + k_other) >> 20;
            const uint64_t used_mb = used >> 20;
            const uint64_t accounted = tex_mb + mirror_mb + (block_free >> 20);
            logf("vk: VRAM breakdown: heaps %llu of %llu MB (%.0f%%); textures %llu MB (ASTC decoded %llu, rendered live %llu, "
                 "rendered finalized %llu, uploaded %llu); mirrors %llu MB; free in VMA blocks %llu MB; other (staging, pipelines, "
                 "streams, swapchain, upscaler) %llu MB; refused images %d", (unsigned long long)used_mb,
                 (unsigned long long)(allowed >> 20), allowed ? 100.0 * (double)used / (double)allowed : 0.0, (unsigned long long)tex_mb,
                 (unsigned long long)(k_astc >> 20), (unsigned long long)(k_rt >> 20), (unsigned long long)(k_fin >> 20),
                 (unsigned long long)(k_other >> 20), (unsigned long long)mirror_mb, (unsigned long long)(block_free >> 20),
                 (unsigned long long)(used_mb > accounted ? used_mb - accounted : 0), vram_alloc_failures.load());
        }
        {   // (TICK-031) decoded ASTC by block size, kept format and shape (2D / array / cube; mips), MB: and what all of it
            // would take as BC7 (8 bits a texel) and as BC1 for 6x6 blocks and up (4 bits), the bound a better target saves
            struct Agg { uint64_t n = 0, b = 0; };
            std::map<std::tuple<int, int, int, int>, Agg> by;   // (block w, block h, kept format 0 RGBA8 1 BC1 2 BC5 3 BC3 7 BC7, shape)
            uint64_t all = 0, as_bc7 = 0, as_bc17 = 0, rgba8_big = 0;
            std::vector<const Texture*> rgba8;
            for (auto& kv : textures) {
                const Texture* t = kv.second.get();
                if (!t->astc) continue;
                const int kept = t->bc ? (int)bc_mode(t->format) : 0;
                const int shape = (t->cube ? 2 : t->layers > 1 ? 1 : 0) | (t->levels > 1 ? 4 : 0);
                Agg& g = by[{t->block_w, t->block_h, kept, shape}];
                g.n++, g.b += t->bytes + t->pad;
                uint64_t px = 0;
                for (uint32_t l = 0; l < t->levels; l++)
                    px += (uint64_t)std::max(1u, t->width >> l) * std::max(1u, t->height >> l) * std::max(1u, t->depth >> l);
                px *= t->layers;
                all += t->bytes + t->pad, as_bc7 += px;
                as_bc17 += t->block_w * t->block_h >= 36 && kept != 7 ? px / 2 : px;
                if (!t->bc && t->bytes >= (1ull << 20)) rgba8_big += t->bytes, rgba8.push_back(t);
            }
            std::sort(rgba8.begin(), rgba8.end(), [](const Texture* a, const Texture* b) { return a->bytes > b->bytes; });
            std::string kept_rgba8;
            for (size_t i = 0; i < rgba8.size() && i < 4; i++) {   // (why: the largest, their shape)
                char r[128];
                snprintf(r, sizeof r, " %ux%ux%u x%u levels %u skip %u type %d (%llu KB);", rgba8[i]->width, rgba8[i]->height,
                         rgba8[i]->depth, rgba8[i]->layers, rgba8[i]->levels, rgba8[i]->skip, (int)rgba8[i]->type,
                         (unsigned long long)(rgba8[i]->bytes >> 10));
                kept_rgba8 += r;
            }
            std::vector<std::pair<uint64_t, std::string>> rows;
            for (auto& [k, g] : by) {
                const auto& [bw, bh, kept, shape] = k;
                char r[96];
                snprintf(r, sizeof r, " %dx%d %s %s%s: %llu (%llu MB);", bw, bh,
                         kept == 0 ? "RGBA8" : kept == 1 ? "BC1" : kept == 2 ? "BC5" : kept == 7 ? "BC7" : "BC3",
                         (shape & 3) == 2 ? "cube" : (shape & 3) == 1 ? "array" : "2D", shape & 4 ? "+mips" : "",
                         (unsigned long long)g.n, (unsigned long long)(g.b >> 20));
                rows.push_back({g.b, r});
            }
            std::sort(rows.rbegin(), rows.rend());
            std::string line;
            for (size_t i = 0; i < rows.size() && i < 14; i++) line += rows[i].second;
            logf("vk: ASTC kept: %llu MB (as BC7 it would be %llu, BC1 for 6x6 blocks and up %llu; RGBA8 ones of 1 MB and up %llu "
                 "MB); made as BC1 %llu, BC5 %llu, BC7 %llu, BC3 %llu, made again as BC7 %llu, alpha scans %.0f ms; by block, format, "
                 "shape:%s", (unsigned long long)(all >> 20), (unsigned long long)(as_bc7 >> 20),
                 (unsigned long long)(as_bc17 >> 20), (unsigned long long)(rgba8_big >> 20),
                 (unsigned long long)astc_bc_st.bc1, (unsigned long long)astc_bc_st.bc5, (unsigned long long)astc_bc_st.bc7,
                 (unsigned long long)astc_bc_st.bc3, (unsigned long long)astc_bc_st.remade, (double)astc_bc_st.scan_ns / 1e6,
                 line.c_str());
            if (alpha_check_on())
                logf("vk: ASTC alpha scan check (RX_VK_ASTC_ALPHA_CHECK): %llu scans, %llu blocks, reference %.1f ms, table %.1f ms, "
                     "differing %llu", (unsigned long long)alpha_scan_st.calls.load(), (unsigned long long)alpha_scan_st.blocks.load(),
                     (double)alpha_scan_st.ref_ns.load() / 1e6, (double)alpha_scan_st.fast_ns.load() / 1e6,
                     (unsigned long long)alpha_scan_st.differing.load());
            if (!kept_rgba8.empty()) logf("vk: ASTC kept as RGBA8, the largest:%s", kept_rgba8.c_str());
            logf("vk: spare images: %zu held (%llu MB); %llu kept, %llu taken by new textures, %llu freed unused so far",
                 spares.size(), (unsigned long long)(spare_bytes >> 20), (unsigned long long)spare_st.kept,
                 (unsigned long long)spare_st.taken, (unsigned long long)spare_st.freed);
            memory_res_log();   // (TICK-038: RX_VK_RES_LOG=1, the process and the allocations by kind)
        }
        // (what takes it: decoded ASTC, the GPU's images, the rest; the largest)
        uint64_t astc_b = 0, rt_b = 0, other_b = 0, recent_b = 0, baked_b = 0;
        size_t baked_n = 0;
        std::vector<const Texture*> big, baked;
        size_t bucket_n[4]{}, bucket_rel[4]{};
        uint64_t bucket_b[4]{};
        for (auto& kv : textures) {
            const Texture* t = kv.second.get();
            (t->astc ? astc_b : t->gpu_written ? rt_b : other_b) += t->bytes;
            if (frame_no - t->last_frame < 8) recent_b += t->bytes;
            if (t->gpu_written && t->first_written && t->first_written == t->last_written && t->bytes <= (4ull << 20)) {
                if (!t->released) baked_n++, baked_b += t->bytes;
                const int k = t->bytes <= (64u << 10) ? 0 : t->bytes <= (256u << 10) ? 1 : t->bytes <= (1u << 20) ? 2 : 3;
                bucket_n[k]++, bucket_b[k] += t->bytes, bucket_rel[k] += t->released;
                baked.push_back(t);
            }
            big.push_back(t);
        }
        if (getenv("RX_VK_LOG_BAKED")) {   // (what the textures drawn in one frame are: by size, finalized or not)
            logf("vk: drawn in one frame: <=64 KB %zu (%llu KB, %zu finalized), <=256 KB %zu (%llu KB, %zu), <=1 MB %zu "
                 "(%llu KB, %zu), <=4 MB %zu (%llu KB, %zu)", bucket_n[0], (unsigned long long)(bucket_b[0] >> 10),
                 bucket_rel[0], bucket_n[1], (unsigned long long)(bucket_b[1] >> 10), bucket_rel[1], bucket_n[2],
                 (unsigned long long)(bucket_b[2] >> 10), bucket_rel[2], bucket_n[3], (unsigned long long)(bucket_b[3] >> 10),
                 bucket_rel[3]);
            std::sort(baked.begin(), baked.end(), [](const Texture* a, const Texture* b) { return a->bytes > b->bytes; });
            for (size_t i = 0; i < baked.size() && i < 10; i++) {
                const Texture* t = baked[i];
                logf("vk:   one frame: #%u %#llx %ux%ux%u x%u levels %u NVN %#x %llu KB, written at %llu, made at %llu, last "
                     "used %llu%s%s", t->id, (unsigned long long)t->gpu, t->width, t->height, t->depth, t->layers, t->levels,
                     t->nvn_format, (unsigned long long)(t->bytes >> 10), (unsigned long long)t->first_written,
                     (unsigned long long)t->first_seen, (unsigned long long)t->last_frame, t->released ? " finalized" : "",
                     t->first_render_frame ? " rendered" : " copied or stored");
            }
        }
        std::sort(big.begin(), big.end(), [](const Texture* a, const Texture* b) { return a->bytes > b->bytes; });
        logf("vk: textures: decoded ASTC %llu MB, rendered %llu MB (%zu drawn in one frame, kept: %llu KB), other %llu MB; "
             "used in the last 8 presents %llu MB", (unsigned long long)(astc_b >> 20), (unsigned long long)(rt_b >> 20),
             baked_n, (unsigned long long)(baked_b >> 10), (unsigned long long)(other_b >> 20),
             (unsigned long long)(recent_b >> 20));
        {   // (HeyListen, issue 124) the largest rendered images, and whether they follow the Render resolution: the same list at 100%
            // and at 50% says which do (RX_VK_RENDER_RES=1 and 4 for a run). Sizes are the images' own, after any pool padding
            std::vector<const Texture*> rts;
            uint64_t rt_total = 0, rt_listed = 0;
            for (auto& kv : textures)
                if (kv.second->gpu_written) rts.push_back(kv.second.get()), rt_total += kv.second->bytes + kv.second->pad;
            std::sort(rts.begin(), rts.end(), [](const Texture* a, const Texture* b) { return a->bytes > b->bytes; });
            std::string row;
            for (size_t i = 0; i < rts.size() && i < 16; i++) {
                const Texture* t = rts[i];
                char r[128];
                snprintf(r, sizeof r, " %ux%ux%u%s vk %d %llu MB%s;", t->width, t->height, t->layers > 1 ? t->layers : t->depth,
                         t->levels > 1 ? "+mips" : "", (int)t->format, (unsigned long long)((t->bytes + t->pad) >> 20),
                         frame_no - t->last_frame >= 8 ? " idle" : "");
                row += r, rt_listed += t->bytes + t->pad;
            }
            logf("vk: render targets (Render resolution %s, drawn at %d of 10000 twelfths of the output): %zu images, %llu MB; the largest "
                 "%llu MB:%s", resolution_auto() ? "Auto" : "fixed", resolution_scale(), rts.size(),
                 (unsigned long long)(rt_total >> 20), (unsigned long long)(rt_listed >> 20), row.c_str());
            if (st_low_textures.load())
                logf("vk: Texture resolution Low: %llu textures lost their top level(s), %llu MB less than kept whole",
                     (unsigned long long)st_low_textures.load(), (unsigned long long)(st_low_saved.load() >> 20));
        }
        for (size_t i = 0; i < big.size() && i < 8; i++)
            logf("vk:   %llu MB: %#llx %ux%ux%u x%u levels %u NVN %#x%s%s, last used %llu presents ago",
                 (unsigned long long)(big[i]->bytes >> 20), (unsigned long long)big[i]->gpu, big[i]->width, big[i]->height,
                 big[i]->depth, big[i]->layers, big[i]->levels, big[i]->nvn_format, big[i]->astc ? " ASTC" : "",
                 big[i]->gpu_written ? " rendered" : "", (unsigned long long)(frame_no - big[i]->last_frame));
    }
    if (verify_dim().first && frame_no % 300 == 0) {
        int checked = 0, changed = 0, missed = 0;
        for (auto& kv : textures) {
            Texture* t = kv.second.get();
            if (t->width != verify_dim().first || t->height != verify_dim().second || !t->verify_hash || t->gpu_written) continue;
            checked++;
            const uint64_t h = guest_hash(*t);
            if (h == t->verify_hash) continue;
            changed++;
            static thread_local Ranges d;
            if (!texture_dirty(*t, t->upload_gen, d)) {
                missed++;
                static int logged;
                if (logged++ < 40) {
                    logf("vk: MISSED WRITE: texture #%u %#llx %ux%u NVN %#x: its memory changed since its upload, the write "
                         "tracking saw nothing", t->id, (unsigned long long)t->gpu, t->width, t->height, t->nvn_format);
                    verify_report(*t);
                }
            }
        }
        logf("vk: verify %ux%u: %d textures, %d changed since uploaded, %d of them unnoticed", verify_dim().first,
             verify_dim().second, checked, changed, missed);
    }
    static const bool no_evict = getenv("RX_VK_NO_EVICT") != nullptr;   // (an experiment: nothing evicted)
    // (hookshot) under the budget, every 600 presents: the render targets drawn over since (below), unused for 120
    const bool sweep = total_bytes <= budget;
    // (RX_VK_BC_CACHE_LAZY) the BC cache stores from when the textures pass 3/4 of their budget: the transcodes of a load that
    // evictions follow are kept (PC 3050, castle walk: storing from the first eviction only, 130 more transcodes than with the
    // cache always storing). The RTX 5070's three scenes stayed under 62% (3760 of 6137 MB at most)
    if (bcc_lazy() && !bcc_evicting.load(std::memory_order_relaxed) && total_bytes > budget / 4 * 3) {
        bcc_evicting.store(true, std::memory_order_relaxed);
        logf("vk: BC cache: textures %llu MB, over 3/4 of their budget (%llu MB): transcodes stored from now on",
             (unsigned long long)(total_bytes >> 20), (unsigned long long)(budget >> 20));
    }
    static const bool dead_targets = dead_targets_on();
    // (TICK-027) a render target another image has since been drawn over (drawn_over, overlapped_later below) holds nothing: it
    // goes once unused for RX_VK_EVICT_OVERWRITTEN_UNUSED frames (8; 0: off), at every call (every 10 frames), under the budget
    // too. Castle Town while walking and turning: ~25 targets a frame made over the same storage at new sizes, the old ones
    // kept 60+ frames: textures 6 -> 9 GB, VRAM 12.6 of 11 GB allowed, the driver paging, 63 -> 35 fps. (Upstream's dead
    // targets below cover single-level ones at another start; this stays on top of it)
    static const uint64_t overwritten_unused = [] {
        const char* e = getenv("RX_VK_EVICT_OVERWRITTEN_UNUSED");
        return e ? (atoi(e) <= 0 ? (uint64_t)0 : (uint64_t)std::max(3, atoi(e))) : (uint64_t)8;
    }();
    // (hookshot) every present (RX_VK_DEAD_EVERY; 10 before (Longshot 1db4c290, #994), 60 before that): the target pool gets the
    // dead ones as the game makes new ones. Every 10 presents a burst of ten frames' dead targets came back at once, went over the
    // pool's bound and were destroyed, and the next frames made new ones (target_pool.h). The choice is cheap: 1930 textures
    // ordered in 0.3 ms, 251 chosen in 0.2 (RTX 5070, Ryzen 7 9800X3D)
    static const uint64_t dead_every = dead_every_presents();
    const bool full_pass = !(sweep && frame_no % (dead_targets ? dead_every : 600));
    if (no_evict || (!full_pass && !overwritten_unused)) return;
        std::vector<std::pair<uint64_t, Texture*>> order;
    order.reserve(textures.size());
    for (auto& kv : textures) order.push_back({kv.second->last_frame, kv.second.get()});
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    // (the rendered textures by where their storage starts, for drawn_over_shifted)
    std::vector<const Texture*> by_start;
    if (dead_targets) {
        for (auto& [last, tex] : order)
            if (tex->gpu_written && tex->first_render_frame && tex->guest_size) by_start.push_back(tex);
        std::sort(by_start.begin(), by_start.end(), [](const Texture* a, const Texture* b) { return a->gpu < b->gpu; });
    }
    uint64_t longest = 0;
    for (const Texture* t : by_start) longest = std::max(longest, t->guest_size);
    std::vector<Texture*> gone;
    // (over the budget, what goes has gone unused for RX_VK_EVICT_MIN_UNUSED frames, 60 by default; it was 8. On an
    // 8 GB laptop card the VRAM sits at the driver's limit, the budget shrinks and this runs every 10 frames: with 8,
    // ~300 textures in a few minutes of Kokiri Forest were evicted and made again, all of them within 60 frames (200
    // within 10), uploaded and decoded again each time; and a 260 x 260 one the GPU renders and the game samples every
    // 40 frames came back empty each time (22 times; the lit ground black for a frame, a tiled pattern over the ground).
    // With 60: 2. The textures that are really done with still go, 52 frames later)
    static const uint64_t min_unused =
        getenv("RX_VK_EVICT_MIN_UNUSED") ? (uint64_t)std::max(3, atoi(getenv("RX_VK_EVICT_MIN_UNUSED"))) : 60;   // (TICK-030: never under 3)
    // (hookshot) a render target another image has since been drawn over (same storage, another size or format:
    // OoT's dynamic resolution makes a new set at each size in the same pool memory) holds nothing any more: it
    // goes like any other. Kept, they were 3.6 GB of 4.5 GB rendered, VRAM near the driver's limit, and the
    // driver's paging made submissions of seconds (5-9 fps for a minute)
    const auto drawn_over = [&](const Texture* tex) {
        if (!tex->gpu_written && !stale_alias_on()) return false;
        auto [a, e] = by_gpu.equal_range(tex->gpu);
        for (auto o = a; o != e; ++o)   // (one never drawn: by a target over all of its storage, RX_VK_STALE_ALIAS)
            if (o->second != tex && o->second->last_written > tex->last_frame &&
                (tex->gpu_written || (o->second->gpu_written && o->second->guest_size >= tex->guest_size)))
                return true;
        return false;
    };
    // (hookshot-amd) a render target of one level and layer whose storage another render target drew over from another start
    // after its last use (target_overlap.h): the transient targets above. Its texels are gone from that memory on the console too
    const auto drawn_over_shifted = [&](const Texture* tex) {
        if (!dead_targets || !tex->gpu_written || !tex->first_render_frame || !tex->guest_size || tex->levels != 1 ||
            (tex->layers != 1 && !target_layers_over_on()) || tex->depth > 1)
            return false;
        const uint64_t lo = tex->gpu, hi = tex->gpu + tex->guest_size;
        auto it = std::lower_bound(by_start.begin(), by_start.end(), lo > longest ? lo - longest : 0,
                                   [](const Texture* t, uint64_t g) { return t->gpu < g; });
        for (; it != by_start.end() && (*it)->gpu < hi; ++it)
            if (*it != tex && target_overlap::shifted_over(lo, hi, tex->last_frame, (*it)->gpu, (*it)->gpu + (*it)->guest_size,
                                                           (*it)->last_written, target_layers_over_on() && tex->layers > 1))
                return true;
        return false;
    };
    // (the transient targets: a frame's own, not sampled again, their storage drawn over by another since. 16 frames left
    // ~500 MB of them in Hyrule Castle Town's market at 20 fps (59 768 x 432 RGBA16F, 135 384 x 384, 41 1536 x 864 at a
    // time), VRAM at the driver's limit; the GPU's own use is checked below (last_value). RX_VK_DEAD_MIN_UNUSED=<frames>, 1 (3
    // before, Longshot 1db4c290, #994: with the GPU's own wait on top, a dead target came back to the pool four or five frames late,
    // and the game had made a new one of its shape every frame meanwhile; 80 % of the images made new had last frame's one of their
    // shape alive and unused)
    static const uint64_t dead_min_unused = dead_min_unused_presents();
    // (hookshot) a small texture the GPU drew in one frame that the game has finalized, with nothing drawn over its storage
    // since: the game may make a texture over that storage again and sample it without drawing it. OoT's terrain does that with its
    // tiles' 260 x 260 RG8 normal maps: drawn when a chunk comes in, finalized when it goes out of range, made again and sampled as
    // they are when it comes back. On the console the texels are still in that memory; here they were only in the image, and one
    // evicted came back empty (made again over storage the GPU rendered, not uploaded): streaks over the ground in square patches
    // after a while of play (issues 107 and 386). Kept, up to RX_VK_KEEP_FINALIZED_MB (512 by default; 0:
    // evicted as before), the least recently used beyond that going as before. (Not written back into the memory instead: the game
    // may have put other things there since, and a write-back over scene data once crashed it)
    static const uint64_t keep_finalized_max =
        (uint64_t)(getenv("RX_VK_KEEP_FINALIZED_MB") ? std::max(0, atoi(getenv("RX_VK_KEEP_FINALIZED_MB"))) : 512) << 20;
    const auto keep_finalized = [&](const Texture* tex) {
        if (!keep_finalized_max || !tex->gpu_written || !tex->released || !tex->first_written ||
            tex->first_written != tex->last_written || tex->bytes > (4ull << 20) || finalized_obsolete(*tex))
            return false;
        const auto g = gpu_owned.find(tex->gpu);   // (its storage's range still the one the GPU drew it in)
        if (g == gpu_owned.end() || g->second.first != tex->gpu + std::max<uint64_t>(tex->guest_size, 1)) return false;
        return !drawn_over(tex) && !drawn_over_shifted(tex);
    };
    uint64_t finalized_kept = 0;
    size_t finalized_kept_n = 0;
    if (keep_finalized_max)
        for (auto& [last, tex] : order)
            if (keep_finalized(tex)) finalized_kept += tex->bytes, finalized_kept_n++;
    if (finalized_kept && frame_no % 600 == 0) {
        std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, std::pair<size_t, uint64_t>> kinds;   // (w, h, layers, NVN format)
        for (auto& [last, tex] : order)
            if (keep_finalized(tex)) {
                auto& k = kinds[{tex->width, tex->height, tex->layers, tex->nvn_format}];
                k.first++, k.second += tex->bytes;
            }
        char line[512];
        int n = 0;
        for (const auto& [k, v] : kinds)
            if (n < 440)
                n += snprintf(line + n, sizeof line - n, " %ux%ux%u NVN %#x: %zu (%llu KB);", std::get<0>(k), std::get<1>(k),
                              std::get<2>(k), std::get<3>(k), v.first, (unsigned long long)(v.second >> 10));
        logf("vk: finalized textures the GPU drew once, kept for being made again: %zu (%llu KB):%s", finalized_kept_n,
             (unsigned long long)(finalized_kept >> 10), n ? line : "");
    }
    // (TICK-027) a render target over part of whose storage another one, not inside it, was drawn after its last use: its
    // texels are gone on the console too. OoT's transient targets move through a pool: each frame a full-screen set at
    // other addresses overlapping the last ones, never at the same address, so drawn_over missed them (4 GB in Castle
    // Town while walking, unused 8-59 frames). A target inside it (a layer or level of an array) does not count
    std::vector<std::tuple<uint64_t, uint64_t, uint64_t>> drawn;   // (start, end, last written) of the rendered ones
    uint64_t drawn_max = 0;
    if (overwritten_unused) {
        drawn.reserve(order.size());
        for (auto& [last, tex] : order)
            if (tex->gpu_written) {
                const uint64_t sz = std::max<uint64_t>(tex->guest_size, 1);
                drawn.emplace_back(tex->gpu, tex->gpu + sz, tex->last_written);
                drawn_max = std::max(drawn_max, sz);
            }
        std::sort(drawn.begin(), drawn.end());
    }
    const auto overlapped_later = [&](const Texture* tex) {
        if (!tex->gpu_written || drawn.empty()) return false;
        const uint64_t lo = tex->gpu, hi = tex->gpu + std::max<uint64_t>(tex->guest_size, 1);
        auto it = std::lower_bound(drawn.begin(), drawn.end(), std::make_tuple(hi, (uint64_t)0, (uint64_t)0));
        while (it != drawn.begin()) {
            --it;
            const auto& [a, e, w] = *it;
            if (a + drawn_max <= lo) break;   // (none further back reaches it)
            // (only one over its first byte: one that only reaches into its end may be a neighbour whose storage size
            // was counted generously, and one inside it is itself, a layer or a level)
            if (!(a <= lo && e > lo) || (a == lo && e == hi)) continue;
            if (w > tex->last_frame) return true;
        }
        return false;
    };
    if (frame_no % 600 == 0) {   // (TICK-027) what the textures are: by frames unused and kind, MB (count)
        uint64_t mb[3][4] = {}, cnt[3][4] = {};
        std::map<std::tuple<uint32_t, uint32_t, uint32_t, int>, std::pair<size_t, uint64_t>> mid;
        for (auto& [last, tex] : order) {
            const uint64_t u = frame_no - last;
            const int a = u < 8 ? 0 : u < 60 ? 1 : 2;
            const int k = drawn_over(tex) || overlapped_later(tex) ? 1 : tex->gpu_written ? (tex->released ? 3 : 2) : 0;
            mb[a][k] += tex->bytes, cnt[a][k]++;
            if (a == 1) { auto& m = mid[{tex->width, tex->height, tex->nvn_format, k}]; m.first++, m.second += tex->bytes; }
        }
        logf("vk: textures by frames unused <8 / 8-59 / 60+, MB (n): uploaded %llu (%llu) / %llu (%llu) / %llu (%llu); drawn over "
             "%llu (%llu) / %llu (%llu) / %llu (%llu); rendered %llu (%llu) / %llu (%llu) / %llu (%llu); rendered, released %llu "
             "(%llu) / %llu (%llu) / %llu (%llu)",
             (unsigned long long)(mb[0][0] >> 20), (unsigned long long)cnt[0][0], (unsigned long long)(mb[1][0] >> 20), (unsigned long long)cnt[1][0], (unsigned long long)(mb[2][0] >> 20), (unsigned long long)cnt[2][0],
             (unsigned long long)(mb[0][1] >> 20), (unsigned long long)cnt[0][1], (unsigned long long)(mb[1][1] >> 20), (unsigned long long)cnt[1][1], (unsigned long long)(mb[2][1] >> 20), (unsigned long long)cnt[2][1],
             (unsigned long long)(mb[0][2] >> 20), (unsigned long long)cnt[0][2], (unsigned long long)(mb[1][2] >> 20), (unsigned long long)cnt[1][2], (unsigned long long)(mb[2][2] >> 20), (unsigned long long)cnt[2][2],
             (unsigned long long)(mb[0][3] >> 20), (unsigned long long)cnt[0][3], (unsigned long long)(mb[1][3] >> 20), (unsigned long long)cnt[1][3], (unsigned long long)(mb[2][3] >> 20), (unsigned long long)cnt[2][3]);
        std::vector<std::pair<uint64_t, std::tuple<uint32_t, uint32_t, uint32_t, int>>> top;
        for (auto& [k, v] : mid) top.push_back({v.second, k});
        std::sort(top.rbegin(), top.rend());
        char line[700];
        int n = 0;
        for (size_t i = 0; i < top.size() && i < 12 && n < 600; i++) {
            const auto& [w, h, f, k] = top[i].second;
            n += snprintf(line + n, sizeof line - n, " %ux%u NVN %#x %s: %zu (%llu MB);", w, h, f, k == 0 ? "up" : k == 1 ? "over" : k == 2 ? "rend" : "rel",
                          mid[top[i].second].first, (unsigned long long)(top[i].first >> 20));
        }
        logf("vk: textures unused 8-59 frames, the largest kinds:%s", n ? line : "");
    }
    const uint64_t need_unused = sweep ? std::max<uint64_t>(120, min_unused) : min_unused;
    const uint64_t need_dead = dead_targets ? std::min(need_unused, dead_min_unused) : need_unused;
    static uint64_t n_dead, b_dead, dead_logged_at;
    const bool usual_on = full_pass && !(!sweep && total_bytes <= budget / 8 * 7);
    const uint64_t need_first = usual_on ? (overwritten_unused ? std::min(need_dead, overwritten_unused) : need_dead) : overwritten_unused;
    // (hookshot) the textures to go are chosen first and destroyed after; the write-backs among them go to the GPU in a few
    // batches (flush_textures), not one submission and one wait each: a sweep of 500 at a scene load stalled for seconds
    struct Evict { Texture* tex; bool flush, shifted; };
    std::vector<Evict> evict;
    // (HeyListen, 2026-11-14, RX_VK_FREE_FINALIZED=1, default 0) a render target the game finalized goes 3 presents after its last
    // use, once the GPU is past it, whatever the budget: under the budget nothing above took it (a finalized target is no longer kept
    // as "rendered", but the usual pass runs only past 7/8 of the budget and the transient sweep only for targets drawn over), and
    // the ledger saw 65 of them, 212 MB, in the market (2560x1440 R11G11B10 and D32 among them). Not one keep_finalized keeps (drawn
    // in one frame, 4 MB or less, not drawn over: made again over its storage and sampled undrawn, the terrain's normal maps).
    // Nothing samples it after: the game cannot sample a texture it finalized (a texture made again over the storage is a new one,
    // uploaded from guest memory, which is the risk this switch takes for targets over 4 MB); the BC cache holds ASTC transcodes only;
    // the write-back before eviction is for targets not finalized; the upscaler and the present read images of their own and the
    // frame's live target
    static const bool free_finalized = [] {
        const char* e = getenv("RX_VK_FREE_FINALIZED");
        const bool on = e && atoi(e) != 0;
        if (on) logf("vk: render targets the game finalized freed 3 presents after their last use (RX_VK_FREE_FINALIZED=1)");
        return on;
    }();
    static uint64_t st_fin_freed = 0, st_fin_freed_bytes = 0, fin_logged_at = 0;
    std::unordered_set<const Texture*> freed_fin;
    if (free_finalized) {
        for (auto& [last, tex] : order)
            if (tex->gpu_written && tex->released && frame_no - last >= 3 && tex->last_value <= completed && !keep_finalized(tex)) {
                evict.push_back({tex, false, false});
                freed_fin.insert(tex);
                st_fin_freed++, st_fin_freed_bytes += tex->bytes;
            }
        if (st_fin_freed && frame_no >= fin_logged_at + 600) {
            fin_logged_at = frame_no;
            logf("vk: finalized render targets freed (RX_VK_FREE_FINALIZED): %llu so far (%llu MB)", (unsigned long long)st_fin_freed,
                 (unsigned long long)(st_fin_freed_bytes >> 20));
        }
    }
    for (auto& [last, tex] : order) {
        if ((!usual_on && !overwritten_unused) || frame_no - last < need_first) break;
        if (!freed_fin.empty() && freed_fin.count(tex)) continue;
        // (TICK-027: a target drawn over, unused for overwritten_unused frames, goes in any pass)
        const bool ours_over = overwritten_unused && frame_no - last >= overwritten_unused && !keep_finalized(tex) &&
                               (drawn_over(tex) || overlapped_later(tex));
        const bool shifted = (usual_on && drawn_over_shifted(tex)) || ours_over;
        if ((!usual_on || frame_no - last < need_unused) && !shifted) continue;   // (younger: only a dead transient target goes)
        if (tex->last_value > completed) continue;
        // (nor what the GPU wrote and the game still has: the image is its only copy, and one made again over that
        // storage started empty or from stale memory: a sky or course texture drawn once, garbage from then on.
        // RX_VK_EVICT_RENDERED=1: as before)
        static const bool evict_rendered = getenv("RX_VK_EVICT_RENDERED") != nullptr;
        // (one unused for 3600 presents (a minute) goes: a course left behind; the game draws it again when it comes
        // back to that course. Without it a course change kept 1.4 GB arrays and VRAM ran over)
        // (600 presents near what the driver allows, at the budget's 97%: past it the driver pages VRAM to system memory.
        // AMD's driver reports the use at most at what it allows, so "over it" never held there: keep_rendered.h.
        // RX_VK_KEEP_RENDERED_OVER=1: only past what it allows, as before)
        // (TICK-023: and 600 over the texture budget, for one that can be written back: a course left behind 10 s ago goes,
        // written back first below, before the VRAM fills; with 3600 an area change kept the last area's 3 GB of render targets)
        static const bool keep_over_only = getenv("RX_VK_KEEP_RENDERED_OVER") != nullptr;
        const uint64_t keep_rendered = !sweep && flushable(*tex) ? (uint64_t)600 : keep_rendered::presents(known, used, allowed, keep_over_only);
        const bool overwritten = shifted || drawn_over(tex);   // (above; shifted includes TICK-027's overlapped_later)
        // (longshot, 93bc8a7f) a finalized texture whose storage the game has written over since goes, whatever the budget says: what its
        // image held is gone from that memory on the console too, and a draw that sampled it would take the memory's contents over its
        // texels (texture_touch). Within the budget the pass is a sweep that lets go of nothing the GPU did not draw over, and these
        // were never drawn over by a target: the game's own writes to the memory they stood in kept every one for good (Longshot 1443)
        const bool obsolete = !overwritten && finalized_obsolete(*tex);
        if (!obsolete && finalized_kept && keep_finalized(tex)) {   // (above. Oldest first: beyond the cap the least recently used go)
            if (finalized_kept <= keep_finalized_max) continue;
            finalized_kept -= tex->bytes;
            static int logged;
            if (logged++ < 100)
                logf("vk: kept finalized textures over %llu MB: #%u %#llx %ux%u NVN %#x goes (unused for %llu frames)",
                     (unsigned long long)(keep_finalized_max >> 20), tex->id, (unsigned long long)tex->gpu, tex->width,
                     tex->height, tex->nvn_format, (unsigned long long)(frame_no - last));
        }
        if (!overwritten && tex->gpu_written && !tex->released && !evict_rendered && frame_no - last < keep_rendered) continue;
        if (sweep && !overwritten && !obsolete) continue;
        // (hookshot) nor a live texture the GPU drew whose texels cannot be written back into its memory (ASTC kept as BC3, sparse,
        // past the write-back's size, ...): its image is the only copy, and one made again over that storage is not uploaded (the
        // memory counts as the GPU's), so it showed whatever its new memory held: the rainbow/garbled textures that spread over play
        // time on 4-8 GB cards (issue 993)? Up to 256 MB of such textures each stay; bigger ones (a whole area left behind) go as
        // before. On by default since 2026-11-09 (8 GB RTX 3070s still showed rainbow textures once VRAM filled, Discord): the VRAM it
        // costs is bounded (256 MB a texture) and a wrong texture is worse than a fuller budget. RX_VK_EVICT_UNFLUSHABLE=1: evicted, as before
        static const bool evict_unflushable = getenv("RX_VK_EVICT_UNFLUSHABLE") && atoi(getenv("RX_VK_EVICT_UNFLUSHABLE")) != 0;
        if (!overwritten && tex->gpu_written && !tex->released && !evict_unflushable && tex->bytes < (256ull << 20) && !flushable(*tex)) {
            static std::atomic<int> kept_logged{0};
            if (kept_logged.fetch_add(1) < 40)
                logf("vk: texture #%u %#llx %ux%u x%u NVN %#x the GPU drew kept, not evicted: its texels cannot be written back",
                     tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->layers, tex->nvn_format);
            continue;
        }
        // (and a small one never: its texels exist nowhere else, and it is made once and kept by the game. The sky's
        // 256 x 256 lookup table, unused while a menu was up, went and came back from memory as garbage: the rainbow
        // sky. The big ones that may go are a course left behind)
        // (a render target, drawn in the frames it was used in, goes: the dynamic resolution makes a new set of ~20 at
        // each size, and the old ones are not used again)
        const bool drawn_once = tex->last_written + 8 < tex->last_frame;
        if (!overwritten && tex->gpu_written && !tex->released && !evict_rendered && tex->bytes < (64ull << 20) && drawn_once) continue;
        // (nor a small one the GPU wrote in one frame alone: a table the game bakes once and samples now and then. The
        // pause screen's colour grading, 8 x 8 x 8, its slices drawn at boot and sampled next when the game is paused,
        // went after a minute unused, and the one made again over storage only the GPU had written stayed empty: the
        // pause blur black. Not a finalized one: the transient targets the game makes and finalizes every frame are
        // each "written in one frame", and kept so they added up, ~20 MB a minute)
        const bool baked = tex->first_written && tex->first_written == tex->last_written && tex->bytes <= (4ull << 20);
        if (!overwritten && tex->gpu_written && !tex->released && !evict_rendered && baked) continue;
        // (a texture the GPU drew that still holds the game's content goes into the game's memory first: made again later, it is
        // uploaded from there with what the GPU drew. Evicted without it, it came back empty or stale: a terrain chunk dark, a
        // tiled pattern over the Deku Tree's planks and Hyrule Field's path, with a 16 GB card's textures at the 6 GB budget
        // (issue 386). RX_VK_EVICT_NO_FLUSH=1: not written back, as before)
        static const bool no_flush = getenv("RX_VK_EVICT_NO_FLUSH") != nullptr;
        evict.push_back({tex, !no_flush && !overwritten && tex->gpu_written && !tex->released && flushable(*tex), shifted});
    }
    {   // (ported from Longshot 25ee6a83, #323) nor one whose storage another image was drawn into after its own last drawing
        // (evict_reason.h's write_back_stale): its write-back puts old texels over memory that is the other image's now, and marks
        // those pages written. OoT draws its HUD's labels inside the storage of a 1920 x 1080 target it has stopped using; that
        // target's eviction, ~600 frames later at a 6 GB budget, made the finalized labels upload from memory that never held their
        // texels: the d-pad and item prompts as noise until the pause menu redrew them
        std::vector<const Texture*> ts;
        for (const Evict& e : evict)
            if (e.flush) ts.push_back(e.tex);
        if (!ts.empty()) {
            const std::vector<uint64_t> other = drawn_others(ts);
            size_t i = 0;
            for (Evict& e : evict)
                if (e.flush) e.flush = !evict_reason::write_back_stale(e.tex->last_written, other[i++]);
        }
    }
    // (those that wait: a read-back still on the GPU, its wait timed out. They stay, their texels in their images, for a later pass
    // once rb_fence signals; evicted now, they went with no copy and were made again empty. Longshot b8d2b04e, #553)
    std::unordered_set<const Texture*> flush_later;
    {   // (the write-backs: batches of up to 64 textures or ~512 MB of staging memory, each one submission and one wait)
        std::vector<Flush> batch;
        uint64_t batch_bytes = 0;
        const auto run = [&] {
            if (batch.empty()) return;
            flush_textures(batch);
            for (const Flush& f : batch)
                if (f.busy) flush_later.insert(f.t);
                else if (f.ok) {
                    static std::atomic<int64_t> flushed{0};
                    if (++flushed % 50 == 1) logf("vk: textures the GPU drew, written back into their memory before eviction: %lld so far", (long long)flushed.load());
                }
            batch.clear();
            batch_bytes = 0;
        };
        for (const Evict& e : evict) {
            if (!e.flush) continue;
            batch.push_back(Flush{e.tex, e.tex->gpu, e.tex->gpu + e.tex->guest_size});
            batch_bytes += e.tex->guest_size;   // (what its staging buffer holds: the texels as the storage lays them out)
            if (batch.size() >= 64 || batch_bytes >= (512ull << 20)) run();
        }
        run();
    }
    for (const Evict& e : evict) {   // (and each one's bookkeeping and its end, as before)
        Texture* tex = e.tex;
        if (flush_later.count(tex)) continue;
        if (e.shifted) n_dead++, b_dead += tex->bytes;
        watch_tex(tex, "evicted");
        if (tex->bc && !tex->gpu_written && tex->uploaded && !bcc_evicting.load(std::memory_order_relaxed)) {
            bcc_evicting.store(true, std::memory_order_relaxed);   // (RX_VK_BC_CACHE_LAZY: the BC cache stores from now on)
            logf("vk: BC cache: an ASTC texture uploaded from memory evicted (#%u %ux%u): its transcodes stored from now on", tex->id,
                 tex->width, tex->height);
        }
        if (!tex->gpu_written && tex->uploaded && !remade_skip_old()) {   // (above: made again, it is uploaded from memory)
            std::lock_guard lk(from_memory_mu);
            if (evicted_from_memory.size() > 50000) evicted_from_memory.clear();   // (a bound)
            evicted_from_memory[evicted_key(tex->gpu, tex->width, tex->height, tex->nvn_format)] = tex->guest_size;
        }
        if (remade_log_on()) {
            std::lock_guard lk(evicted_mu);
            if (evicted_at.size() > 20000) evicted_at.clear();   // (a bound: only the recent ones matter)
            evicted_at[evicted_key(tex->gpu, tex->width, tex->height, tex->nvn_format)] = {frame_no, tex->gpu_written};
            remade.erase(tex);
        }
        destroy_later(*tex);
        forget_gpu(tex);
        gone.push_back(tex);
    }
    for (auto it = textures.begin(); it != textures.end() && !gone.empty();) {
        auto g = std::find(gone.begin(), gone.end(), it->second.get());
        if (g != gone.end()) {
            gone.erase(g);
            it = textures.erase(it);
        } else {
            ++it;
        }
    }
    if (n_dead && frame_no >= dead_logged_at + 600) {   // (the dead transient targets let go so far, every 600 presents)
        dead_logged_at = frame_no;
        logf("vk: render targets drawn over from another start, let go: %llu so far (%llu MB), %llu of them (%llu MB) between the "
             "passes", (unsigned long long)(n_dead + st_dead_swept), (unsigned long long)((b_dead + st_dead_swept_bytes) >> 20),
             (unsigned long long)st_dead_swept, (unsigned long long)(st_dead_swept_bytes >> 20));
    }
    const size_t n = order.size() - textures.size();
    if (n) logf("vk: %zu textures retired (%zu left, %llu MB)", n, textures.size(), (unsigned long long)(total_bytes >> 20));
}

void texture_log_guest(const Texture* t) {
    if (!t || !t->guest_size) return;
    std::vector<uint8_t> b(65536);
    char lv[512] = "";
    int k = 0;
    uint64_t all_nz = 0, all_unmapped = 0;
    for (uint32_t l = 0; l < std::max(1u, t->d.levels) && l < 16; l++) {
        const uint64_t lo = host->tex_level_offset(&t->d, l);
        const uint64_t hi = l + 1 < std::max(1u, t->d.levels) ? host->tex_level_offset(&t->d, l + 1) : t->guest_size;
        uint64_t nz = 0, unmapped = 0, pages = 0, empty_pages = 0;
        for (uint64_t off = lo; off < hi; off += 65536) {
            const uint64_t n = std::min<uint64_t>(65536, hi - off);
            if (!host->gpu_read(t->gpu + off, b.data(), n)) { unmapped += n; continue; }
            uint64_t page_nz = 0;
            for (uint64_t i = 0; i < n; i++) page_nz += b[i] != 0;
            nz += page_nz, pages++, empty_pages += !page_nz;
        }
        all_nz += nz, all_unmapped += unmapped;
        if (k < 480)
            k += snprintf(lv + k, sizeof lv - k, " L%u: %llu KB, %llu not zero, %llu of %llu mapped pages empty%s;", l,
                          (unsigned long long)((hi - lo) >> 10), (unsigned long long)nz, (unsigned long long)empty_pages,
                          (unsigned long long)pages, unmapped ? " (part unmapped)" : "");
    }
    const uint64_t g0 = host->gpu_guest(t->gpu);
    logf("vk: dump guest memory of #%u %#llx %ux%u NVN %#x (guest %#llx%s): %llu bytes not zero, %llu KB unmapped;%s", t->id,
         (unsigned long long)t->gpu, t->width, t->height, t->nvn_format, (unsigned long long)g0,
         t->gpu >= (1ull << 40) ? ", a virtual pool's" : "", (unsigned long long)all_nz,
         (unsigned long long)(all_unmapped >> 10), lv);
}

void texture_released(const nvn_tex* t) {
    if (!t) return;
    auto [a, b] = by_gpu.equal_range(t->gpu);
    for (auto it = a; it != b; ++it)
        if (it->second->gpu_written && !it->second->released) {
            it->second->released = true, it->second->release_gen = memory_generation();
            watch_tex(it->second, "finalized");
            static int logged;   // (a big one: the course maps' kind)
            if (it->second->bytes >= (32ull << 20) && logged++ < 40)
                logf("vk: texture #%u %#llx %ux%u x%u NVN %#x (%llu MB, rendered or copied into) finalized by the game",
                     it->second->id, (unsigned long long)it->second->gpu, it->second->width, it->second->height,
                     it->second->layers, it->second->nvn_format, (unsigned long long)(it->second->bytes >> 20));
        }
}

uint64_t texture_made() {
    return st_made;
}
void texture_unswizzle_stats(int64_t* bytes, int64_t* ns) {
    *bytes = st_unswizzle_bytes, *ns = st_unswizzle_ns;
}
size_t texture_count() {
    return textures.size();
}
uint64_t texture_bytes() {
    return total_bytes;
}
void texture_trace_counts(int64_t* astc_again, int64_t* astc_texels) {
    *astc_again = st_astc_again.load(std::memory_order_relaxed), *astc_texels = st_astc_texels.load(std::memory_order_relaxed);
}
void texture_stats(int64_t* uploads, int64_t* astc_gpu, int64_t* bytes_uploaded) {
    *uploads = st_uploads, *astc_gpu = st_astc, *bytes_uploaded = st_bytes;
}

bool texels_fit(const nvn_tex* t, const NVNcopyRegion* r, uint64_t row, uint64_t avail) {
    if (!t || !r) return false;
    int bw = 1, bh = 1;
    const int bpb = nvn_block_size(t->d.format, &bw, &bh);
    if (bpb <= 0) return true;   // (texture_read_texels copies nothing)
    const uint64_t w = (uint64_t)((std::max(0, r->width) + bw - 1) / bw), h = (uint64_t)((std::max(0, r->height) + bh - 1) / bh);
    const uint64_t dd = (uint64_t)std::max(1, r->depth);
    if (!w || !h) return true;
    const uint64_t pitch = row ? row : w * bpb;
    uint64_t image = 0, a = 0, b = 0, n = 0;
    return !__builtin_mul_overflow(pitch, h, &image) && !__builtin_mul_overflow(dd - 1, image, &a) &&
           !__builtin_mul_overflow(h - 1, pitch, &b) && !__builtin_add_overflow(a, b, &n) &&
           !__builtin_add_overflow(n, w * bpb, &n) && n <= avail;
}

/// ReadTexels / WriteTexels: the CPU's copy of a region in guest memory (block linear, the Switch 2 GOB swizzle).
/// A write also stamps the pages, so the image is uploaded again; a texture the GPU wrote is read from guest memory
/// as it is (its newest texels are in the image: not yet read back).
void texture_read_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, uint8_t* data,
                         uint64_t row, uint64_t img, bool write) {
    if (!t || !t->gpu || !r) return;
    {   // (RX_VK_WATCH_RANGE: ReadTexels / WriteTexels of textures overlapping it, 400 lines)
        static const std::pair<uint64_t, uint64_t> range = [] {
            unsigned long long a = 0, b = 0;
            if (const char* e = getenv("RX_VK_WATCH_RANGE")) sscanf(e, "%llx:%llx", &a, &b);
            return std::pair<uint64_t, uint64_t>{a, b};
        }();
        static int logged;
        if (range.second && t->gpu < range.second && t->gpu + std::max<uint64_t>(t->L.size, 1) > range.first && logged++ < 400)
            logf("vk: watch range %s %#llx %ux%u NVN %#x level %u layer %u region (%d,%d %dx%d) mapped %s", write ? "WriteTexels" : "ReadTexels",
                 (unsigned long long)t->gpu, t->d.width, t->d.height, t->d.format, level, layer0, r->xoffset, r->yoffset,
                 r->width, r->height, host->gpu_guest(t->gpu + host->tex_level_offset(&t->d, level)) ? "(level start yes)" : "(level start no)");
    }
    int bw = 1, bh = 1;
    const int bpb = nvn_block_size(t->d.format, &bw, &bh);
    if (bpb <= 0) return;
    const nvn_texdesc& d = t->d;
    const uint32_t lw = (std::max(1u, d.width >> level) + bw - 1) / bw;
    const uint32_t lh = d.target == NVN_TEXTURE_TARGET_1D || d.target == NVN_TEXTURE_TARGET_1D_ARRAY
                            ? 1 : (std::max(1u, d.height >> level) + bh - 1) / bh;
    const bool vol = d.target == NVN_TEXTURE_TARGET_3D;
    const uint64_t base = t->gpu + host->tex_level_offset(&d, level);
    unsigned th = 0, td = 0;
    host->tex_level_tiles(&d, level, &th, &td);
    const uint32_t x0 = (uint32_t)std::max(0, r->xoffset) / bw, y0 = (uint32_t)std::max(0, r->yoffset) / bh;
    const uint32_t w = (uint32_t)(std::max(0, r->width) + bw - 1) / bw, h = (uint32_t)(std::max(0, r->height) + bh - 1) / bh;
    const uint32_t z0 = (uint32_t)std::max(0, r->zoffset), dd = (uint32_t)std::max(1, r->depth);
    const uint64_t pitch = row ? row : (uint64_t)w * bpb, image = img ? img : pitch * h;
    const bool linear = nvn_tex_is_linear(&d);
    const uint32_t stride = linear ? (d.stride ? d.stride : host->tex_linear_stride(&d)) : 0;
    const uint64_t gobs_x = ((uint64_t)lw * bpb + 63) >> 6;
    const uint64_t rows_y = (lh + (8u << th) - 1) >> (3 + th);
    const uint64_t block = 512ull << (th + td);
    for (uint32_t k = 0; k < dd; k++) {
        const uint32_t z = vol ? z0 + k : 0;
        const uint64_t layer_base = base + (vol ? 0 : (uint64_t)(layer0 + z0 + k) * t->L.layer_size);
        for (uint32_t y = 0; y < h && y0 + y < lh; y++) {
            uint8_t* line = data + k * image + y * pitch;
            const uint32_t yy = y0 + y;
            for (uint32_t xb = 0; xb < (uint64_t)w * bpb;) {
                const uint32_t xbyte = x0 * bpb + xb;
                uint64_t off;
                uint32_t run;
                if (linear) {
                    off = (uint64_t)yy * stride + xbyte;
                    run = w * bpb - xb;
                } else {   // (16 bytes of a GOB row are contiguous)
                    const uint64_t gob = ((xbyte & 63) >> 5) << 8 | ((yy & 7) >> 2) << 7 | ((xbyte & 31) >> 4) << 6 |
                                         ((yy >> 1) & 1) << 5 | (yy & 1) << 4 | (xbyte & 15);
                    off = (uint64_t)(z >> td) * gobs_x * rows_y * block + (uint64_t)(yy >> (3 + th)) * gobs_x * block +
                          (uint64_t)(xbyte >> 6) * block + ((uint64_t)(z & ((1u << td) - 1)) << (9 + th)) +
                          ((uint64_t)((yy >> 3) & ((1u << th) - 1)) << 9) + gob;
                    run = std::min<uint32_t>(16 - (xbyte & 15), w * bpb - xb);
                }
                if (write) host->gpu_write(layer_base + off, line + xb, run);
                else host->gpu_read(layer_base + off, line + xb, run);
                xb += run;
            }
        }
    }
    if (write) {
        const uint64_t guest = host->gpu_guest(t->gpu);
        if (guest) memory_stamp(guest, t->L.size);
        auto [a, b] = by_gpu.equal_range(t->gpu);
        for (auto it = a; it != b; ++it) it->second->gpu_written = false, it->second->checked_epoch = 0;
    }
}

} // namespace mkwvk
