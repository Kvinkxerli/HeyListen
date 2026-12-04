// Copyright (C) 2026 Sacrappy

// Vulkan Memory Allocator (v3.3.0, from Eglantine's CPM cache: nx2/build.py adds its include path): images and
// device buffers are sub-allocated from large blocks (NVIDIA allows ~4096 allocations, and the imported pools
// already take about 2400 of them). Its Vulkan functions come from vkGetInstanceProcAddr / vkGetDeviceProcAddr.
#define VMA_IMPLEMENTATION
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include "vk_internal.h"
#include "vk_ledger.h"
#include "vram_allowance.h"
#include <vk_mem_alloc.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <map>
#include <unordered_map>
#ifdef _WIN32
#include <windows.h>
#endif

namespace mkwvk {

VmaAllocator vma;
uint32_t vma_alloc_flags(VmaAllocation a) {
    VkMemoryPropertyFlags f = 0;
    if (a && vma) vmaGetAllocationMemoryProperties(vma, a, &f);
    return (uint32_t)f;
}

// ---- (TICK-038) allocations by kind and memory class, RX_VK_RES_LOG=1 ----
thread_local MemKind mem_kind_tag = MemKind::Other;
bool res_log_on() {   // (RX_VK_LEDGER counts the allocations by kind too: vk_ledger.cpp)
    static const bool v = (getenv("RX_VK_RES_LOG") && atoi(getenv("RX_VK_RES_LOG")) != 0) || ledger_on();
    return v;
}
namespace {
constexpr int kClasses = 4;   // (0 VRAM, 1 VRAM the CPU maps (BAR), 2 system cached, 3 system uncached)
std::mutex acct_mu;
struct AcctEntry { uint8_t kind, cls; uint64_t size; };
std::unordered_map<VmaAllocation, AcctEntry> acct;
uint64_t acct_bytes[(int)MemKind::Count][kClasses];
uint64_t acct_count[(int)MemKind::Count][kClasses];
void note_alloc(VmaAllocation a, MemKind kind) {
    if (!res_log_on() || !a) return;
    VmaAllocationInfo info{};
    vmaGetAllocationInfo(vma, a, &info);
    const VkMemoryPropertyFlags f = dev.memory.memoryTypes[info.memoryType].propertyFlags;
    const uint8_t cls = (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? ((f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? 1 : 0)
                                                                    : ((f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? 2 : 3);
    std::lock_guard lk(acct_mu);
    acct[a] = {(uint8_t)kind, cls, info.size};
    acct_bytes[(int)kind][cls] += info.size, acct_count[(int)kind][cls]++;
}
void note_free(VmaAllocation a) {
    if (!res_log_on() || !a) return;
    std::lock_guard lk(acct_mu);
    auto it = acct.find(a);
    if (it == acct.end()) return;
    acct_bytes[it->second.kind][it->second.cls] -= it->second.size, acct_count[it->second.kind][it->second.cls]--;
    acct.erase(it);
}
MemKind image_kind(const VkImageCreateInfo& ci) {
    if (mem_kind_tag != MemKind::Other) return mem_kind_tag;
    return (ci.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) ? MemKind::Target
                                                                                                           : MemKind::Texture;
}
}  // namespace
void mem_kinds_log() {
    if (!res_log_on()) return;
    static const char* const names[] = {"other", "textures", "render targets", "mirrors", "write-back shadows", "captures",
                                        "streams", "staging", "readback", "scratch", "BC cache"};
    char line[1600];
    int n = snprintf(line, sizeof line, "vk: allocations by kind, MB (VRAM / VRAM mapped / system cached / system uncached, count):");
    std::lock_guard lk(acct_mu);
    uint64_t tot[kClasses]{};
    for (int k = 0; k < (int)MemKind::Count && n < (int)sizeof line - 160; k++) {
        uint64_t c = 0;
        for (int j = 0; j < kClasses; j++) c += acct_count[k][j], tot[j] += acct_bytes[k][j];
        if (!c) continue;
        n += snprintf(line + n, sizeof line - n, " %s %llu / %llu / %llu / %llu (%llu);", names[k],
                      (unsigned long long)(acct_bytes[k][0] >> 20), (unsigned long long)(acct_bytes[k][1] >> 20),
                      (unsigned long long)(acct_bytes[k][2] >> 20), (unsigned long long)(acct_bytes[k][3] >> 20),
                      (unsigned long long)c);
    }
    snprintf(line + n, sizeof line - n, " all %llu / %llu / %llu / %llu", (unsigned long long)(tot[0] >> 20),
             (unsigned long long)(tot[1] >> 20), (unsigned long long)(tot[2] >> 20), (unsigned long long)(tot[3] >> 20));
    logf("%s", line);
}

void mem_kind_totals(uint64_t bytes[][4], uint64_t count[][4]) {
    std::lock_guard lk(acct_mu);
    for (int k = 0; k < (int)MemKind::Count; k++)
        for (int j = 0; j < kClasses; j++) bytes[k][j] = acct_bytes[k][j], count[k][j] = acct_count[k][j];
}

// ---- (HOS_HOST_SPLIT, host/hos_hostsplit.c) the census of the process's memory outside the game's: host-visible buffers named ----
// A buffer the back end maps (the captures, the BC cache, staging, readbacks) is a range of this process's address space that the
// driver made: tagged with its kind and memory class, it is told apart there from the driver's own memory. Only an executable with
// the export (and the switch on) counts them.
void host_tag(const void* ptr, uint64_t size, const char* name) {
#ifdef _WIN32
    using Tag = void (*)(const void*, uint64_t, const char*);
    static const Tag tag = (Tag)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_mem_tag");
    if (tag) tag(ptr, size, name);
#else
    (void)ptr, (void)size, (void)name;
#endif
}
void host_untag(const void* ptr) {
#ifdef _WIN32
    using Untag = void (*)(const void*);
    static const Untag untag = (Untag)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_mem_untag");
    if (untag) untag(ptr);
#else
    (void)ptr;
#endif
}
namespace {
void tag_mapped(const VmaAllocationInfo& info, MemKind kind) {
    static const bool named = getenv("HOS_HOST_SPLIT") != nullptr || ledger_on();
    if (!named || !info.pMappedData) return;
    static const char* const names[] = {"other", "textures", "render targets", "mirrors", "write-back shadows", "captures",
                                        "streams", "staging", "readback", "scratch", "BC cache"};
    const VkMemoryPropertyFlags f = dev.memory.memoryTypes[info.memoryType].propertyFlags;
    const char* where = (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? "BAR" : (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? "cached" : "uncached";
    char name[40];
    snprintf(name, sizeof name, "vk %s, %s", names[(int)kind], where);
    host_tag(info.pMappedData, info.size, name);
}
}  // namespace

// (hookshot 8cb5a334, ported by hand; issue 136) VMA gives an emptied block (and a dedicated allocation) back to the driver with
// vkFreeMemory on the thread that emptied it, here the render thread when the image generations' pools go (vmaDestroyPool) or a
// dedicated image/buffer is destroyed: 4 to 7 ms a block on an RTX 3060 Ti, about 250 ms on a player's RTX 4080 SUPER (83 in a row
// at the Market: 5 frames a second for half a minute). VMA is done with the handle when it calls (its own accounting is updated
// before), so the call goes to a thread of its own, in the order given: the images and buffers destroyed before are gone before the
// memory is. (Upstream's defragmentation step limit does not exist here: no image defragmentation. The images' own reaper is RX_VK_REAP, below.)
// RX_VK_FREE_LATER=0: on the caller's thread, as before
namespace {
std::mutex free_mu;
std::condition_variable free_cv;
std::deque<std::function<void()>> free_queue;
std::atomic<int64_t> st_free_queued{0}, st_free_done{0}, st_free_now{0}, st_free_ns{0}, st_free_max_ns{0};
thread_local bool on_free_thread = false;
bool free_later_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_FREE_LATER");
        const bool v = !e || atoi(e) != 0;
        logf("vk: emptied memory blocks given back to the driver %s (RX_VK_FREE_LATER)", v ? "on a thread of their own" : "on the caller's thread, as before");
        if (v)
            std::thread([] {
                on_free_thread = true;
                std::deque<std::function<void()>> batch;
                for (;;) {
                    {
                        std::unique_lock lk(free_mu);
                        free_cv.wait(lk, [] { return !free_queue.empty(); });
                        batch.swap(free_queue);
                    }
                    for (auto& fn : batch) fn();
                    batch.clear();
                }
            }).detach();
        return v;
    }();
    return on;
}
void free_memory_timed(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* cb, bool queued) {
    const auto t0 = std::chrono::steady_clock::now();
    vkFreeMemory(device, memory, cb);
    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    st_free_ns += ns;
    int64_t m = st_free_max_ns.load();
    while (ns > m && !st_free_max_ns.compare_exchange_weak(m, ns)) {}
    const int64_t n = ++st_free_done;
    static std::atomic<int> logged{0};
    if ((ns > 20000000 || n <= 4 || n % 64 == 0) && logged++ < 40)
        logf("vk: a memory block given back to the driver in %.2f ms%s (%lld queued, %lld on the caller's thread, %.1f ms in all, %.2f ms the longest)",
             ns / 1e6, queued ? ", off the thread that emptied it" : "", (long long)st_free_queued.load(), (long long)st_free_now.load(),
             st_free_ns.load() / 1e6, st_free_max_ns.load() / 1e6);
}
VKAPI_ATTR void VKAPI_CALL free_memory_later(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* cb) {
    if (!memory) return;
    if (!free_later_on() || on_free_thread) {
        st_free_now++;
        return free_memory_timed(device, memory, cb, false);
    }
    st_free_queued++;
    {
        std::lock_guard lk(free_mu);
        free_queue.push_back([device, memory, cb] { free_memory_timed(device, memory, cb, true); });
    }
    free_cv.notify_one();
}
}  // namespace

bool vma_up() { return vma != VK_NULL_HANDLE; }   // (vk_ram_guard.cpp: the allocator is made)
bool vma_init(PFN_vkGetInstanceProcAddr gipa) {
    VmaVulkanFunctions f{};
    f.vkGetInstanceProcAddr = gipa;
    f.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    f.vkFreeMemory = free_memory_later;   // (the others are fetched: VMA keeps the pointers it is given)
    if (getenv("HOS_VK_TRACE") || ram_guard_on()) {   // (LAP2: VMA's own allocations, images, buffers and binds go through the wrapped functions too)
        f.vkAllocateMemory = vkAllocateMemory, f.vkCreateImage = vkCreateImage, f.vkCreateBuffer = vkCreateBuffer;
        f.vkBindImageMemory = vkBindImageMemory, f.vkBindBufferMemory = vkBindBufferMemory, f.vkMapMemory = vkMapMemory;
        f.vkDestroyImage = vkDestroyImage, f.vkDestroyBuffer = vkDestroyBuffer;
    }
    VmaAllocatorCreateInfo ci{};
    ci.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT |
               (dev.memory_budget ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT : 0);
    ci.physicalDevice = dev.physical;
    ci.device = dev.device;
    ci.instance = dev.instance;
    ci.vulkanApiVersion = VK_API_VERSION_1_3;
    ci.pVulkanFunctions = &f;
    const uint64_t vram = device_vram_bytes();
    const bool small_vram = vram != 0 && vram <= (4ull << 30) + (768ull << 20);
    ci.preferredLargeHeapBlockSize = small_vram ? (32ull << 20) : (64ull << 20);   // (32 MB blocks on <=4.5 GB: halves 64 MB buffer slack without tiny-block alloc stalls)
    const bool made = vmaCreateAllocator(&ci, &vma) == VK_SUCCESS;
    if (made) vk_trace_sampler();
    return made;
}

// Images come from a pool of 128 MB blocks: on their own, VMA gave most of them dedicated memory (the driver prefers it
// for render targets, and anything over half a default block), a vkAllocateMemory and a kernel call for each, and
// the dynamic resolution makes a new set of render targets every few frames. Images too large for a block, or of a
// memory type the pool's is not, are allocated as before.
VmaPool image_pool = VK_NULL_HANDLE;
bool image_pool_tried = false;
uint32_t image_type = UINT32_MAX;   // (the pools' memory type, once images_pool found it)
// (RX_VK_IMAGE_BLOCK_MB=<n>, 16 and up: the block's size. VMA keeps one block empty for the next image, 128 MB of VRAM that a 64 MB block
// would halve, at twice the memory objects: the driver allows ~4096, the imported pools take ~2400)
uint64_t image_block_bytes() {
    static const uint64_t sz = [] {
        if (const char* e = getenv("RX_VK_IMAGE_BLOCK_MB")) return (uint64_t)std::max(16, atoi(e)) << 20;
        const uint64_t vram = device_vram_bytes();
        return (vram && vram <= (4ull << 30) + (768ull << 20) ? 32ull : 128ull) << 20;
    }();
    return sz;
}
uint64_t target_image_block_bytes() {
    static const uint64_t sz = [] {
        if (const char* e = getenv("RX_VK_IMAGE_BLOCK_MB")) return (uint64_t)std::max(8, atoi(e)) << 20;
        const uint64_t vram = device_vram_bytes();
        return (vram && vram <= (4ull << 30) + (768ull << 20) ? 16ull : image_block_bytes() >> 20) << 20;
    }();
    return sz;
}

// (hookshot) and the render targets' images in blocks of their own (texture_get's for a target: OoT's transient ones, made and let go
// all the time). In the same blocks as the textures that stay, each one gone left a hole beside a texture that kept its block: the
// pool's 47-54 blocks (6-6.9 GB) held 1.9-3.6 GB of images in Kokiri Forest, VRAM sat at 93-98% of what the driver allows, and an
// image made there then took 30-70 ms (RTX 5070). RX_VK_TARGET_BLOCKS=0: in the textures' blocks, as before
VmaPool target_image_pool = VK_NULL_HANDLE;
bool target_pool_tried = false;
VmaPool images_pool();
VmaPool target_images_pool() {
    if (target_pool_tried) return target_image_pool;
    target_pool_tried = true;
    static const bool off = getenv("RX_VK_TARGET_BLOCKS") && !atoi(getenv("RX_VK_TARGET_BLOCKS"));
    if (off || !images_pool()) return VK_NULL_HANDLE;
    VkImageCreateInfo rep{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};   // (the image pool's representative image: the same memory type)
    rep.imageType = VK_IMAGE_TYPE_2D;
    rep.format = VK_FORMAT_R8G8B8A8_UNORM;
    rep.extent = {256, 256, 1};
    rep.mipLevels = rep.arrayLayers = 1;
    rep.samples = VK_SAMPLE_COUNT_1_BIT;
    rep.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    ai.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    uint32_t type = 0;
    if (vmaFindMemoryTypeIndexForImageInfo(vma, &rep, &ai, &type) != VK_SUCCESS) return VK_NULL_HANDLE;
    VmaPoolCreateInfo pi{};
    pi.memoryTypeIndex = type;
    const uint64_t block_sz = target_image_block_bytes();
    pi.blockSize = block_sz;
    if (vmaCreatePool(vma, &pi, &target_image_pool) != VK_SUCCESS) target_image_pool = VK_NULL_HANDLE;
    logf("vk: render targets' images from blocks of their own (%llu MB, memory type %u)%s", (unsigned long long)(block_sz >> 20),
         type, target_image_pool ? "" : ": not made");
    return target_image_pool;
}

VmaPool images_pool() {
    if (image_pool_tried) return image_pool;
    image_pool_tried = true;
    VkImageCreateInfo rep{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};   // (a representative image: the pool's memory type)
    rep.imageType = VK_IMAGE_TYPE_2D;
    rep.format = VK_FORMAT_R8G8B8A8_UNORM;
    rep.extent = {256, 256, 1};
    rep.mipLevels = rep.arrayLayers = 1;
    rep.samples = VK_SAMPLE_COUNT_1_BIT;
    rep.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    ai.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    uint32_t type = 0;
    if (vmaFindMemoryTypeIndexForImageInfo(vma, &rep, &ai, &type) != VK_SUCCESS) return VK_NULL_HANDLE;
    VmaPoolCreateInfo pi{};
    pi.memoryTypeIndex = type;
    const uint64_t block_sz = image_block_bytes();
    pi.blockSize = block_sz;
    image_type = type;
    if (vmaCreatePool(vma, &pi, &image_pool) != VK_SUCCESS) image_pool = VK_NULL_HANDLE;
    logf("vk: images from a pool of %llu MB blocks (memory type %u)%s", (unsigned long long)(block_sz >> 20), type,
         image_pool ? "" : ": not made");
    return image_pool;
}

// ---- (HeyListen, 2026-11-14) RX_VK_IMAGE_GENERATIONS=1: images in pools by generation, an empty generation given back whole ----
// The image pools' blocks did not empty: after a zone change the game finalizes most of its textures, but the few that stay
// (made at any time before) sit in every block. The play sessions at 2560x1440 showed 33 blocks of 4224 MB holding 835 images of
// 652 MB right after one (3.5 GB free inside the blocks, the heaps at 84%), so the mirrors' VRAM rule gave mirrors back for
// nothing. Here images go to the current generation's pool, a new generation starts once one has had RX_VK_IMAGE_GEN_MB
// (default 512) of images made in it, and a generation that is not the current one is destroyed with its blocks when its last
// image goes. Images made together (a zone's) mostly go together, and those that stay keep their own generation's blocks only.
// Blocks of RX_VK_IMAGE_GEN_BLOCK_MB (default 64). Textures only: render targets in generations (tried, PC 3050 castle-move)
// spread over 10-14 live generations of 3.4-4 GB holding 0.9-1.1 GB, as the dynamic resolution makes new ones all the time
// and a few of each generation stay (the heaps at 97-109%, images refused); they keep their own pool as before. 0: as before.
bool image_generations_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_IMAGE_GENERATIONS");
        const bool on = e && atoi(e) != 0;
        if (on) logf("vk: images in pools by generation, an empty generation given back with its blocks (RX_VK_IMAGE_GENERATIONS=1)");
        return on;
    }();
    return v;
}
namespace {
struct ImageGen {
    VmaPool pool = VK_NULL_HANDLE;
    uint64_t made_bytes = 0;   // (images made in it in all)
    int64_t live = 0;          // (its images now)
};
std::mutex gen_mu;
std::map<uint64_t, ImageGen> gens[2];   // [textures, render targets]: by number, the last one the current
uint64_t gen_next = 1;
std::unordered_map<VmaAllocation, std::pair<int, uint64_t>> gen_of;   // (an image's family and generation)
int64_t st_gens_made = 0, st_gens_freed = 0;
uint64_t gen_bytes() {
    static const uint64_t v = [] {
        if (const char* e = getenv("RX_VK_IMAGE_GEN_MB")) return (uint64_t)std::max(64, atoi(e)) << 20;
        const uint64_t vram = device_vram_bytes();
        return (vram && vram <= (4ull << 30) + (768ull << 20) ? 256ull : 512ull) << 20;
    }();
    return v;
}
uint64_t gen_block() {
    static const uint64_t v = [] {
        if (const char* e = getenv("RX_VK_IMAGE_GEN_BLOCK_MB")) return (uint64_t)std::max(16, atoi(e)) << 20;
        const uint64_t vram = device_vram_bytes();
        return (vram && vram <= (4ull << 30) + (768ull << 20) ? 32ull : 64ull) << 20;
    }();
    return v;
}
/// the pool images of that family go to now: the current generation's, a new one when it is full (gen_mu held)
VmaPool gen_current(int family, uint32_t type, uint64_t* number) {
    auto& g = gens[family];
    if (g.empty() || std::prev(g.end())->second.made_bytes >= gen_bytes()) {
        VmaPoolCreateInfo pi{};
        pi.memoryTypeIndex = type;
        pi.blockSize = gen_block();
        ImageGen ng;
        if (vmaCreatePool(vma, &pi, &ng.pool) != VK_SUCCESS) return VK_NULL_HANDLE;
        const uint64_t n = gen_next++;
        g[n] = ng;
        st_gens_made++;
        // (the generation before, now not the current one, goes at once if its images went meanwhile)
        if (g.size() > 1) {
            auto before = std::prev(std::prev(g.end()));
            if (before->second.live == 0) {
                vmaDestroyPool(vma, before->second.pool);
                g.erase(before);
                st_gens_freed++;
            }
        }
    }
    auto cur = std::prev(g.end());
    *number = cur->first;
    return cur->second.pool;
}
}  // namespace

// ---- (HeyListen, RX_VK_BLOCK_RECLAIM, vk_texture.cpp) the blocks of the textures' image pool and how many images each holds ----
// VMA gives back a block only when its last allocation goes; the texture eviction needs to know which evictions empty one. Kept
// only while the switch is on: an image made in the textures' pool (or a generation's) is noted with its block, and forgotten
// when destroyed
namespace {
std::mutex blk_mu;
std::unordered_map<VmaAllocation, VkDeviceMemory> blk_of;   // (blk_mu)
std::unordered_map<VkDeviceMemory, uint32_t> blk_images;    // (blk_mu: no entry for a block with none)
void blk_note(VmaAllocation a) {
    if (!block_reclaim_on() || !a) return;
    VmaAllocationInfo info{};
    vmaGetAllocationInfo(vma, a, &info);
    std::lock_guard lk(blk_mu);
    blk_of[a] = info.deviceMemory;
    blk_images[info.deviceMemory]++;
}
void blk_forget(VmaAllocation a) {
    if (!block_reclaim_on() || !a) return;
    std::lock_guard lk(blk_mu);
    const auto it = blk_of.find(a);
    if (it == blk_of.end()) return;
    const auto b = blk_images.find(it->second);
    if (b != blk_images.end() && --b->second == 0) blk_images.erase(b);
    blk_of.erase(it);
}
}  // namespace
VkDeviceMemory image_block_of(VmaAllocation allocation) {
    std::lock_guard lk(blk_mu);
    const auto it = blk_of.find(allocation);
    return it == blk_of.end() ? VK_NULL_HANDLE : it->second;
}
void image_blocks_now(std::unordered_map<VkDeviceMemory, uint32_t>& images, uint64_t* block_bytes, uint64_t* alloc_bytes) {
    {
        std::lock_guard lk(blk_mu);
        images = blk_images;
    }
    uint64_t b = 0, a = 0;
    if (image_pool) {
        VmaDetailedStatistics d{};
        vmaCalculatePoolStatistics(vma, image_pool, &d);
        b += d.statistics.blockBytes, a += d.statistics.allocationBytes;
    }
    std::lock_guard lk(gen_mu);
    for (const auto& [n, g] : gens[0]) {
        VmaDetailedStatistics d{};
        vmaCalculatePoolStatistics(vma, g.pool, &d);
        b += d.statistics.blockBytes, a += d.statistics.allocationBytes;
    }
    *block_bytes = b, *alloc_bytes = a;
}

uint64_t big_image_bytes() {   // (TICK-023: RX_VK_BIG_IMAGE_MB, 16 by default (8 on <=4.5GB); 0: none forced dedicated)
    static const uint64_t big = [] {
        if (const char* e = getenv("RX_VK_BIG_IMAGE_MB")) return (uint64_t)std::max(0, atoi(e)) << 20;
        const uint64_t vram = device_vram_bytes();
        return (vram && vram <= (4ull << 30) + (768ull << 20) ? 8ull : 16ull) << 20;
    }();
    return big;
}
std::atomic<int> vram_alloc_failures{0};   // (TICK-023: images VRAM refused, read by the texture budget)
// (HeyListen, 2026-11-22, a measurement) RX_VK_VRAM_BUDGET_MB=<n>: this card has n MB of video memory the driver lets the process
// use, as a small card does (a 4 GB RX 580 is allowed 3.4 GB at the start and 2.9 later, issue 124). The reported allowance is n
// (vram_usage), the card's size n + n/5 where the renderer sizes by it (test_vram_bytes), and an image made while the process's
// device-local use is at n or more is refused as a full card refuses it: counted in vram_alloc_failures (the budget answers it and
// the VRAM breakdown prints it) and made in system memory, as below. Unset: nothing changes
uint64_t forced_budget_bytes() {
    static const uint64_t v = getenv("RX_VK_VRAM_BUDGET_MB") ? (uint64_t)std::max(0, atoi(getenv("RX_VK_VRAM_BUDGET_MB"))) << 20 : 0;
    return v;
}
static bool forced_budget_full() {
    const uint64_t cap = forced_budget_bytes();
    if (!cap) return false;
    VmaBudget b[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(vma, b);
    uint64_t used = 0;
    for (uint32_t h = 0; h < dev.memory.memoryHeapCount; h++)
        if (dev.memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) used += b[h].usage;
    return used >= cap;
}
static bool create_image_refused(const VkImageCreateInfo& ci, VkImage& image, VmaAllocation& allocation) {
    // (TICK-023) noted for the texture budget: the next check (texture_end_frame, every 10 presents) evicts the least recently
    // used before the next image is refused too, instead of waiting for the driver's count
    vram_alloc_failures.fetch_add(1, std::memory_order_relaxed);
    // (hookshot) VRAM is full (a 4 GB card at a high resolution, #96): an image left unmade is a black screen, so it goes
    // to system memory instead, slow but drawn
    if (getenv("RX_VK_IMAGES_VRAM_ONLY")) return false;
    VmaAllocationCreateInfo sai{};
    sai.usage = VMA_MEMORY_USAGE_AUTO;
    if (vmaCreateImage(vma, &ci, &sai, &image, &allocation, nullptr) != VK_SUCCESS) return false;
    static std::atomic<int> told{0};
    if (told++ < 4) logf("vk: VRAM full: a %ux%u image (format %d) in system memory", ci.extent.width, ci.extent.height, (int)ci.format);
    return true;
}
static bool create_image_(const VkImageCreateInfo& ci, VkImage& image, VmaAllocation& allocation, bool dedicated, bool target) {
    if (forced_budget_full()) return create_image_refused(ci, image, allocation);   // (RX_VK_VRAM_BUDGET_MB, above)
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    // (in VRAM or not at all: an image VMA puts in system memory when VRAM is full is read over PCIe every frame,
    // and takes the RAM the game and everything else on the machine need)
    ai.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    if (dev.memory_budget) ai.flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
    // (TICK-023) a large image (16 MB and up at 4 bytes a texel: the 4096 x 4096 render targets, the terrain's arrays) gets a memory
    // object of its own: in the 128 MB blocks, the ones evicted left their space free in blocks still holding others (4 GB free in
    // the blocks after a walk in Kokiri, the driver's count unchanged), so evicting them gave nothing back. RX_VK_BIG_IMAGE_MB=<n>
    // (0: in the pool, as before)
    // (TICK-030) not a block-compressed image (BLOCK_TEXEL_VIEW_COMPATIBLE: the game's BC textures, which shaders write
    // through raw R32G32(B32A32)_UINT block views): Castle Town's ground (BC5/BC6H/BC7, 3064 x 2656, 2288 x 6112,
    // 1144 x 3056 x 3, 8-14 MB but 32-56 MB by the 4-bytes estimate) in memory of their own rendered flat teal from its
    // first frame, the same images in the pool right (bisected by RX_VK_BIG_IMAGE_MB: 16 and 32 teal, 64 and 0 right).
    // The re-encoded BC3 arrays (written by buffer copies) are asked for by vk_texture.cpp by their real size
    const uint64_t big = big_image_bytes();
    if (big && !(ci.flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT) &&
        (uint64_t)ci.extent.width * ci.extent.height * ci.extent.depth * ci.arrayLayers * 4 >= big)
        dedicated = true;
    if (dedicated) {   // (a memory object of its own, which freeing gives back whole: a pool's block is kept by VMA when it empties)
        VmaAllocationCreateInfo dai = ai;
        dai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        if (vmaCreateImage(vma, &ci, &dai, &image, &allocation, nullptr) == VK_SUCCESS) {
            static std::atomic<int> told{0};
            if (getenv("RX_VK_LOG_DEDICATED") && told++ < 200)
                logf("vk: dedicated image %ux%ux%u x%u levels %u format %d usage %#x flags %#x tiling %d", ci.extent.width,
                     ci.extent.height, ci.extent.depth, ci.arrayLayers, ci.mipLevels, (int)ci.format, ci.usage, ci.flags, (int)ci.tiling);
            return true;
        }
    }
    static const bool no_pool = getenv("RX_VK_NO_IMAGE_POOL") != nullptr;
    if (!no_pool && !target && image_generations_on() && images_pool() && image_type != UINT32_MAX) {   // (RX_VK_IMAGE_GENERATIONS, above)
        const int family = 0;
        std::lock_guard lk(gen_mu);   // (held through the make: a generation is never destroyed under it)
        uint64_t number = 0;
        if (VmaPool gp = gen_current(family, image_type, &number)) {
            VmaAllocationCreateInfo gai = ai;
            gai.pool = gp;
            gai.usage = VMA_MEMORY_USAGE_UNKNOWN;
            if (vmaCreateImage(vma, &ci, &gai, &image, &allocation, nullptr) == VK_SUCCESS) {
                VmaAllocationInfo info{};
                vmaGetAllocationInfo(vma, allocation, &info);
                ImageGen& g = gens[family][number];
                g.live++, g.made_bytes += info.size;
                gen_of[allocation] = {family, number};
                blk_note(allocation);
                return true;
            }
        }
    }
    if (VmaPool pool = no_pool ? VK_NULL_HANDLE : target && target_images_pool() ? target_images_pool() : images_pool()) {
        VmaAllocationCreateInfo pai = ai;
        pai.pool = pool;
        pai.usage = VMA_MEMORY_USAGE_UNKNOWN;
        if (vmaCreateImage(vma, &ci, &pai, &image, &allocation, nullptr) == VK_SUCCESS) {
            if (pool == image_pool) blk_note(allocation);
            return true;
        }
    }
    if (vmaCreateImage(vma, &ci, &ai, &image, &allocation, nullptr) == VK_SUCCESS) return true;
    if (reap_drain() && vmaCreateImage(vma, &ci, &ai, &image, &allocation, nullptr) == VK_SUCCESS) return true;   // (RX_VK_REAP: what was queued is freed now)
    return create_image_refused(ci, image, allocation);
}
bool create_image(const VkImageCreateInfo& ci, VkImage& image, VmaAllocation& allocation, bool dedicated, bool target) {
    if (!create_image_(ci, image, allocation, dedicated, target)) return false;
    note_alloc(allocation, image_kind(ci));
    return true;
}
// ---- (longshot RX_VK_REAP, relink, pixl27) The images, their views and the buffers destroyed on a thread of their own. On NVIDIA's
// Windows driver a vmaDestroyImage is a kernel call of a millisecond or more, and the render thread destroyed the dead textures one
// after the other as it presented: ReLink counted 2.4 ms of each frame over 25 ms against 0.1 ms of a normal one while the camera
// turned in the Market. Every caller destroys an image the GPU is done with, so a later destruction changes nothing but when its
// memory goes back; one thread takes them in the order given (a texture's views before its image), and a creation the driver
// refuses waits for what is queued and tries again (reap_drain). RX_VK_REAP=0: on the caller's thread, as before ----
namespace {
std::mutex reap_mu;
std::condition_variable reap_cv, reap_idle_cv;
std::vector<std::function<void()>> reap_queue;
std::atomic<int64_t> reap_pending{0}, st_reaped{0}, st_reap_inline{0};
std::atomic<int64_t> st_reap_ns{0}, st_reap_max_ns{0};
thread_local bool on_reaper = false;
bool reap_enabled() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_REAP");
        if (!e || atoi(e) == 0) {   // (off by default since 2026-11-22: the 5070 A/B was noise, 2 of 3 Market pairs slower; the 3050 decides)
            logf("vk: images and buffers destroyed on the caller's thread, as before (RX_VK_REAP=1 moves them to a reaper thread)");
            return false;
        }
        std::thread([] {
            on_reaper = true;
            std::vector<std::function<void()>> batch;
            for (;;) {
                {
                    std::unique_lock lk(reap_mu);
                    reap_cv.wait(lk, [] { return !reap_queue.empty(); });
                    batch.swap(reap_queue);
                }
                for (auto& fn : batch) {
                    const auto t0 = std::chrono::steady_clock::now();
                    fn();
                    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
                    st_reap_ns += ns;
                    int64_t m = st_reap_max_ns.load();
                    while (ns > m && !st_reap_max_ns.compare_exchange_weak(m, ns)) {}
                    st_reaped++;
                    if (--reap_pending == 0) {
                        std::lock_guard lk(reap_mu);   // (so a waiter that has just checked the count does not miss this)
                        reap_idle_cv.notify_all();
                    }
                }
                batch.clear();
            }
        }).detach();
        logf("vk: images and buffers destroyed on a thread of their own (RX_VK_REAP=0: on the caller's)");
        return true;
    }();
    return on;
}
}  // namespace
void reap(std::function<void()> fn) {
    if (!fn) return;
    if (on_reaper || !reap_enabled()) {
        st_reap_inline++;
        return fn();
    }
    reap_pending++;
    {
        std::lock_guard lk(reap_mu);
        reap_queue.push_back(std::move(fn));
    }
    reap_cv.notify_one();
}
bool reap_drain() {
    if (reap_pending.load() <= 0 || on_reaper) return false;
    std::unique_lock lk(reap_mu);
    reap_idle_cv.wait_for(lk, std::chrono::seconds(5), [] { return reap_pending.load() <= 0; });
    return true;
}
int64_t reap_queued() { return reap_pending.load(std::memory_order_relaxed); }
void reap_report(char* out, size_t n) {
    snprintf(out, n, "reaper: %lld destroys off the thread (%.1f ms in all, %.2f ms the longest), %lld on the caller's, %lld queued",
             (long long)st_reaped.load(), st_reap_ns.load() / 1e6, st_reap_max_ns.load() / 1e6, (long long)st_reap_inline.load(),
             (long long)reap_pending.load());
}
namespace {
void destroy_image_now(VkImage image, VmaAllocation allocation);
}
void destroy_image(VkImage image, VmaAllocation allocation) {
    if (!image && !allocation) return;
    reap([image, allocation] { destroy_image_now(image, allocation); });
}
namespace {
void destroy_image_now(VkImage image, VmaAllocation allocation) {
    note_free(allocation);
    blk_forget(allocation);
    if (image_generations_on() && allocation) {
        std::lock_guard lk(gen_mu);
        const auto it = gen_of.find(allocation);
        if (it != gen_of.end()) {
            const auto [family, number] = it->second;
            gen_of.erase(it);
            vmaDestroyImage(vma, image, allocation);
            auto& g = gens[family];
            const auto gi = g.find(number);
            // (its last image gone and not the current generation: the pool and its blocks back to the driver)
            if (gi != g.end() && --gi->second.live == 0 && gi != std::prev(g.end())) {
                vmaDestroyPool(vma, gi->second.pool);
                g.erase(gi);
                st_gens_freed++;
            }
            return;
        }
    }
    vmaDestroyImage(vma, image, allocation);
}
}  // namespace
uint64_t allocation_size(VmaAllocation allocation) {
    VmaAllocationInfo info{};
    if (allocation) vmaGetAllocationInfo(vma, allocation, &info);
    return info.size;
}
bool create_buffer(uint64_t size, VkBufferUsageFlags usage, bool host_visible, VkBuffer& buffer,
                   VmaAllocation& allocation, void** mapped, bool dedicated) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    if (host_visible) ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    // (a buffer with VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT gets VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT from VMA:
    // vma_init sets VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT)
    static const bool blocks = getenv("RX_VK_BLOCK_BUFFERS") != nullptr;
    if (dedicated && !blocks) ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(vma, &bi, &ai, &buffer, &allocation, &info) != VK_SUCCESS) return false;
    if (mapped) *mapped = info.pMappedData;
    tag_mapped(info, mem_kind_tag);
    note_alloc(allocation, mem_kind_tag);
    return true;
}
bool create_buffer_host(uint64_t size, VkBufferUsageFlags usage, VkBuffer& buffer, VmaAllocation& allocation, void** mapped) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;   // (not DEVICE_LOCAL | HOST_VISIBLE: without resizable BAR that heap is 256 MB)
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(vma, &bi, &ai, &buffer, &allocation, &info) != VK_SUCCESS) return false;
    if (mapped) *mapped = info.pMappedData;
    tag_mapped(info, mem_kind_tag);
    note_alloc(allocation, mem_kind_tag);
    return true;
}
/// A buffer in cached host memory, mapped: written on one thread, read back on the CPU too (the captures: the game's
/// threads copy pages into it, the replay reads texture pages out of it and the GPU copies the rest from it)
bool create_buffer_cached(uint64_t size, VkBufferUsageFlags usage, VkBuffer& buffer, VmaAllocation& allocation,
                          void** mapped, bool dedicated) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    if (dedicated) ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;   // (its own memory object: no part of a 64 MB block left unused)
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(vma, &bi, &ai, &buffer, &allocation, &info) != VK_SUCCESS) return false;
    // (longshot 7daafa7a, #1553; RX_VK_MAP_CHECK=0: as before) A buffer made for a caller that asked for its mapping, and given
    // none, is not returned: the callers took false for failure and left the buffer made (a capture buffer, a staging one)
    static const bool check = !getenv("RX_VK_MAP_CHECK") || atoi(getenv("RX_VK_MAP_CHECK")) != 0;
    if (check && mapped && !info.pMappedData) {
        vmaDestroyBuffer(vma, buffer, allocation);
        buffer = VK_NULL_HANDLE;
        allocation = nullptr;
        *mapped = nullptr;
        return false;
    }
    if (mapped) *mapped = info.pMappedData;
    tag_mapped(info, mem_kind_tag);
    note_alloc(allocation, mem_kind_tag);
    return true;
}
void flush_mapped(VmaAllocation allocation, uint64_t size) {
    if (size) vmaFlushAllocation(vma, allocation, 0, size);
}
void flush_mapped_range(VmaAllocation allocation, uint64_t offset, uint64_t size) {
    if (size) vmaFlushAllocation(vma, allocation, offset, size);
}
void invalidate_mapped(VmaAllocation allocation, uint64_t size) {
    if (size) vmaInvalidateAllocation(vma, allocation, 0, size);
}
void destroy_buffer(VkBuffer buffer, VmaAllocation allocation) {
    static const bool named = getenv("HOS_HOST_SPLIT") != nullptr || ledger_on();
    if (named && allocation) {   // (HOS_HOST_SPLIT: its range is no longer named)
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(vma, allocation, &info);
        if (info.pMappedData) host_untag(info.pMappedData);
    }
    note_free(allocation);
    if (!buffer && !allocation) return;
    reap([buffer, allocation] { vmaDestroyBuffer(vma, buffer, allocation); });
}
bool create_device_buffer(uint64_t size, VkBufferUsageFlags usage, VkBuffer& buffer, VmaAllocation& allocation, bool dedicated) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    ai.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    if (dev.memory_budget) ai.flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
    if (dedicated) ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    if (vmaCreateBuffer(vma, &bi, &ai, &buffer, &allocation, nullptr) != VK_SUCCESS) return false;
    note_alloc(allocation, mem_kind_tag);
    return true;
}
void log_alloc_where(const char* what, VmaAllocation allocation) {
    if (!allocation) return;
    VmaAllocationInfo info{};
    vmaGetAllocationInfo(vma, allocation, &info);
    const VkMemoryType& t = dev.memory.memoryTypes[info.memoryType];
    const VkMemoryPropertyFlags f = t.propertyFlags;
    logf("vk: %s: %llu KB in memory type %u, heap %u (%s)%s%s%s", what, (unsigned long long)(info.size >> 10), info.memoryType,
         t.heapIndex, (dev.memory.memoryHeaps[t.heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "device" : "system",
         (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? " device-local" : "", (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? " host-visible" : "",
         (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? " cached" : "");
}
/// (issue 135) A buffer the CPU reads back that landed in a host-visible type without HOST_CACHED (write-combined system
/// memory: ordinary loads from it run at ~260 MB/s, 20-75 ms stalls of the replay thread on an RTX 5070 Ti laptop under Linux).
/// Logs it (the first 12, with the running count); false for a cached one. Cheap: once per buffer made.
bool log_alloc_uncached(const char* what, VmaAllocation allocation) {
    if (!allocation) return false;
    VmaAllocationInfo info{};
    vmaGetAllocationInfo(vma, allocation, &info);
    const VkMemoryType& t = dev.memory.memoryTypes[info.memoryType];
    const VkMemoryPropertyFlags f = t.propertyFlags;
    if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) || (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) return false;
    static std::atomic<int> n{0};
    const int k = n.fetch_add(1, std::memory_order_relaxed) + 1;
    if (k <= 12)
        logf("vk: %s landed in an uncached type: %llu KB in memory type %u, flags 0x%x (the CPU's reads of it are slow; RX_VK_CAP_READ_STREAM reads it with streaming loads), %d so far", what,
             (unsigned long long)(info.size >> 10), info.memoryType, (unsigned)f, k);
    return true;
}
/// The image pools: their blocks, the images in them, and the free ranges between them (every 600 presents, with the heaps)
void vma_log_image_blocks() {
    if (image_generations_on()) {   // (RX_VK_IMAGE_GENERATIONS: the live generations, their blocks and images)
        std::lock_guard lk(gen_mu);
        for (int family = 0; family < 2; family++) {
            VmaStatistics sum{};
            uint32_t ranges = 0;
            for (const auto& [n, g] : gens[family]) {
                VmaDetailedStatistics d{};
                vmaCalculatePoolStatistics(vma, g.pool, &d);
                sum.blockCount += d.statistics.blockCount, sum.blockBytes += d.statistics.blockBytes;
                sum.allocationCount += d.statistics.allocationCount, sum.allocationBytes += d.statistics.allocationBytes;
                ranges += d.unusedRangeCount;
            }
            logf("vk: image generations%s (RX_VK_IMAGE_GENERATIONS): %zu live, %lld made, %lld given back so far; %u blocks %llu MB, "
                 "%u images %llu MB; %u free ranges", family ? " (render targets)" : "", gens[family].size(), (long long)st_gens_made,
                 (long long)st_gens_freed, sum.blockCount, (unsigned long long)(sum.blockBytes >> 20), sum.allocationCount,
                 (unsigned long long)(sum.allocationBytes >> 20), ranges);
        }
    }
    for (VmaPool pool : {image_pool, target_image_pool}) {
        if (!pool) continue;
        VmaDetailedStatistics d{};
        vmaCalculatePoolStatistics(vma, pool, &d);
        logf("vk: image blocks%s: %u blocks %llu MB, %u images %llu MB; %u free ranges, the largest %llu MB",
             pool == target_image_pool ? " (render targets)" : "", d.statistics.blockCount,
             (unsigned long long)(d.statistics.blockBytes >> 20), d.statistics.allocationCount,
             (unsigned long long)(d.statistics.allocationBytes >> 20), d.unusedRangeCount,
             (unsigned long long)(d.unusedRangeSizeMax >> 20));
    }
}
/// (every heap: what VMA has in blocks and allocations there, what the process uses of it, its budget; one line)
void vma_log_heaps() {
    VmaBudget b[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(vma, b);
    char line[1024];
    int n = snprintf(line, sizeof line, "vk: memory heaps:");
    for (uint32_t h = 0; h < dev.memory.memoryHeapCount && n < 900; h++)
        n += snprintf(line + n, sizeof line - n, " heap %u%s: %u blocks %llu MB, %u allocations %llu MB; used %llu of %llu MB;", h,
                      (dev.memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? " (device)" : " (system)",
                      b[h].statistics.blockCount, (unsigned long long)(b[h].statistics.blockBytes >> 20),
                      b[h].statistics.allocationCount, (unsigned long long)(b[h].statistics.allocationBytes >> 20),
                      (unsigned long long)(b[h].usage >> 20), (unsigned long long)(b[h].budget >> 20));
    logf("%s", line);
}
bool vram_usage(uint64_t* used, uint64_t* budget, uint64_t* block_free) {
    VmaBudget b[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(vma, b);
    uint64_t u = 0, t = 0, f = 0;
    for (uint32_t h = 0; h < dev.memory.memoryHeapCount; h++)
        if (dev.memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            u += b[h].usage, t += b[h].budget;
            // (the free space in VMA's blocks: the driver counts it as the process's, new allocations take it first)
            f += b[h].statistics.blockBytes - std::min(b[h].statistics.blockBytes, b[h].statistics.allocationBytes);
        }
    // (a test: RX_VK_TEST_ALLOWED_MB=<n> reports what the driver allows as at most n MB, so a 16 GB card plays the eviction and
    // keep-rendered paths an 8 GB card takes when its VRAM fills (the rainbow textures of issue 993 were never seen here otherwise))
    static const uint64_t test_allowed = getenv("RX_VK_TEST_ALLOWED_MB") ? (uint64_t)atoi(getenv("RX_VK_TEST_ALLOWED_MB")) << 20 : 0;
    if (test_allowed && t > test_allowed) t = test_allowed;
    if (forced_budget_bytes() && t > forced_budget_bytes()) t = forced_budget_bytes();   // (RX_VK_VRAM_BUDGET_MB, above)
    // (longshot #1091) an allowance the driver gives as the count itself is past: AMD's Windows driver, once a process is over what it
    // allows, reports the allowance as what the process uses, so every rule saw the count within it while the driver paged (frames of
    // 1-15 s on 8 GB cards). vram_allowance::past_allowance makes it a tenth under the count: the rules give back until the driver
    // reports an allowance over the count again. RX_VK_ALLOWED_AT_COUNT=0: as the driver says
    static const bool at_count_rule = !getenv("RX_VK_ALLOWED_AT_COUNT") || atoi(getenv("RX_VK_ALLOWED_AT_COUNT")) != 0;
    if (at_count_rule) {
        const uint64_t was = t;
        t = vram_allowance::past_allowance(u, t);
        static std::atomic<int> told{0};
        if (t != was && told.fetch_add(1, std::memory_order_relaxed) < 8)
            logf("vk: the driver's allowance is the count itself (%llu MB used of %llu): past it, taken as %llu MB "
                 "(RX_VK_ALLOWED_AT_COUNT=0: as the driver says)", (unsigned long long)(u >> 20), (unsigned long long)(was >> 20),
                 (unsigned long long)(t >> 20));
    }
    *used = u, *budget = t;
    if (block_free) *block_free = f;
    return t != 0;
}

void vma_ledger_stats(uint64_t out[8]) {
    for (int i = 0; i < 8; i++) out[i] = 0;
    {
        std::lock_guard lk(gen_mu);
        for (const auto& [n, g] : gens[0]) {
            VmaDetailedStatistics d{};
            vmaCalculatePoolStatistics(vma, g.pool, &d);
            out[0] += d.statistics.blockBytes, out[1] += d.statistics.allocationBytes;
        }
    }
    for (int k = 0; k < 2; k++) {
        const VmaPool pool = k ? target_image_pool : image_pool;
        if (!pool) continue;
        VmaDetailedStatistics d{};
        vmaCalculatePoolStatistics(vma, pool, &d);
        out[2 * k] += d.statistics.blockBytes, out[2 * k + 1] += d.statistics.allocationBytes;
    }
    VmaBudget b[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(vma, b);
    for (uint32_t h = 0; h < dev.memory.memoryHeapCount; h++)
        if (dev.memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            out[4] += b[h].statistics.blockBytes, out[5] += b[h].statistics.allocationBytes, out[6] += b[h].usage, out[7] += b[h].budget;
}

/// The system-memory heaps the GPU reaches: what the process uses there (the imported guest memory too: pinned by the
/// driver) and what the driver allows it, asked now (a new frame index makes VMA ask the driver again); false when unknown
namespace {
std::atomic<uint32_t> budget_frame{0};   // (VMA's frame index: a new one makes it ask the driver for the budgets again)
}
bool vram_usage_now(uint64_t* used, uint64_t* budget) {
    vmaSetCurrentFrameIndex(vma, ++budget_frame);
    return vram_usage(used, budget) && dev.memory_budget;
}
bool system_heap_usage(uint64_t* used, uint64_t* budget) {
    vmaSetCurrentFrameIndex(vma, ++budget_frame);
    VmaBudget b[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(vma, b);
    uint64_t u = 0, t = 0;
    for (uint32_t h = 0; h < dev.memory.memoryHeapCount; h++)
        if (!(dev.memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) u += b[h].usage, t += b[h].budget;
    *used = u, *budget = t;
    return dev.memory_budget && t != 0;
}

static int bar_heap_index() {
    static const int h = [] {
        int best = -1;
        for (uint32_t i = 0; i < dev.memory.memoryTypeCount; i++) {
            const VkMemoryPropertyFlags f = dev.memory.memoryTypes[i].propertyFlags;
            const int hi = (int)dev.memory.memoryTypes[i].heapIndex;
            if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
                (best < 0 || dev.memory.memoryHeaps[hi].size > dev.memory.memoryHeaps[best].size))
                best = hi;
        }
        return best;
    }();
    return h;
}
uint64_t bar_heap_size() {
    const int h = bar_heap_index();
    return h < 0 ? 0 : dev.memory.memoryHeaps[h].size;
}
bool bar_heap_budgeted() {
    return bar_heap_index() >= 0 && dev.memory_budget;
}
bool bar_heap_fits(uint64_t bytes) {
    const int h = bar_heap_index();
    if (h < 0 || !dev.memory_budget) return false;
    vmaSetCurrentFrameIndex(vma, ++budget_frame);
    VmaBudget b[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(vma, b);
    return b[h].usage + bytes + (32ull << 20) <= b[h].budget;
}
bool bar_heap_over() {
    const int h = bar_heap_index();
    if (h < 0 || !dev.memory_budget) return false;
    vmaSetCurrentFrameIndex(vma, ++budget_frame);
    VmaBudget b[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(vma, b);
    return b[h].usage > b[h].budget;
}

} // namespace mkwvk
