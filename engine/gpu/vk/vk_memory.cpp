// Copyright (C) 2026 Sacrappy

// Guest memory for the GPU: each NVN memory pool imported as host memory (VK_EXT_external_memory_host) with one
// buffer over it. The GPU reads the game's memory where it is and its writes land there: no mirrored copies, no
// write-backs, no upload streams. A GPU address (a guest address for the native pools) maps to (buffer, offset).
//
// Pools are imported the first time something on the GPU touches them, not all at once: MKW has ~2,400 pools at the
// title and importing each is a buffer, a memory object and a device address (tens of seconds taken at one submit,
// on the render thread, in the first frame). The table of pools is cheap to keep current (host->gpu_pools: two
// numbers each) and is refreshed when its generation changes, at a submit.
#include <cstring>
#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <vector>
#include <condition_variable>
#include "vk_menu.h"
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#if defined(__AVX2__)
#include <immintrin.h>   // (TICK-037: the capture's streaming copy)
#endif

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "vk_internal.h"
#include "vk_texture.h"   // (upload_command_buffer)
#include "vk_draw.h"      // (extern_guarded_shader_module, extern_guarded_compute)
#include "vk_ledger.h"    // (RX_VK_LEDGER)
#include "log_every.h"    // (a counted line logged the first few times, then once a minute)
#include "vk_lag.h"       // (RX_VK_LAG_LOG)
#include "vk_gprof.h"      // (RX_VK_PASS_TIMING)
#include "import_hold.h"
#include "import_reach.h"
#include "sparse_queue.h"    // (Linux, issue 14: the pools' sparse binds, udmabuf's limit)
#include "capture_merge.h"    // (TICK-043: the capture copied ahead)
#include "cap_view.h"         // (DECOUPLE: the capture view of a submission, several captures deep, RX_VK_CAP_DEPTH)
#include "mirror_inherit.h"   // (TICK-036 / #1127: what a new mirror takes from the retired pools' mirrors)
#include "retired_bound.h"    // (issues 131, 121: which retired imports go back once they pass a bound)
#include "msync_diff.h"       // (TICK-048: the mirror syncs' diff)
#include "wb_pool_eager.h"
#include "wb_cpu_words_set.h"   // (RX_VK_WB_CPU_WORDS_FAST)
#include "wb_guess.h"   // (issue 50: a CPU write makes a lazy pool eager, RX_VK_WB_POOL_EAGER)
#include "wb_defer.h"        // (WBL1: the write-back put off to the frame's end, RX_VK_WB_LAZY; ProjectReLink, pixl27)
#include "gone_ring.h"        // (TICK-052: the recording threads' pool table)
#include "shaders/msync_scatter_comp_spv.h"   // (TICK-021: the mirror syncs' scatter copy)
#ifdef __linux__
#include "pcie_link.h"        // (TICK-048: the link speed from sysfs)
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include "shaders/wb_diff_comp_spv.h"
#include "shaders/wb_guess_comp_spv.h"   // (FOLIAGE2: the guessed heads' checked write-back on the GPU)
#include "vk_work.h"   // (after the others: counts the commands that do GPU work, for full_barrier)
#include "linux_pressure.h"   // (Longshot f1b17d59: the idle imports under Linux memory pressure)

namespace mkwvk {
// (RX_VK_POOL_FINALIZE: the captures of the game's submits queued, and those the replay took: a finalize waits for the ones before it)
std::atomic<uint64_t> submits_queued{0}, submits_taken{0};
namespace { struct Pool; struct WriteBack { Pool* pool; uint64_t lo, hi; /* offsets in the pool */ bool guess = false; /* (CRASH3: a guessed range, a bare table entry's head: staged and checked, memory_staged_apply) */ }; }
// (stream SUB1, docs/native-engine/recording-state.md, piece 10) What a submission collects as it records, and its end consumes: the mirrors
// it synced (their synced_gen moves at its end) and the ranges its shaders wrote (copied back at its end). One per submission:
// memory_begin_submission makes a fresh one, a group takes the current one with memory_view(), a worker adds to its group's
// (lists()), memory_end_submission reads the current one. Under pools_mu, like the vectors they were.
struct MemSub {
    std::vector<Pool*> synced;
    std::vector<WriteBack> writebacks;
    RbPending rb;          // (the readback ring's staged ranges)
    // (CRASH3's guessed ranges' snapshots, (pool, offset) -> guest memory's bytes at the first binding. DECOUPLE: this submission's own.
    // One map cleared at each submission's start lost a pending submission's snapshots when the next one began before its end
    // (RX_VK_SUB_OVERLAP): its guessed write-backs were then never checked and never landed)
    std::map<std::pair<Pool*, uint64_t>, std::vector<uint8_t>> guess_snaps;
    uint32_t gen_end = 0;  // (RX_VK_SUB_OVERLAP: the generation its pools are current as of, taken at its handoff; 0: gen_now at its end, as before)
};
namespace {

// Every raw imported-buffer destruction goes through here, including unpublished allocation rollback.
// Published imports reach it only at the existing completion/eviction gates; no additional GPU wait.
void destroy_import_buffer(VkBuffer buffer) {
    release_texel_buffer_views(buffer);
    vkDestroyBuffer(dev.device, buffer, nullptr);
}

struct Pool {
    uint64_t lo = 0, hi = 0;   // guest range imported (aligned outwards)
    uint64_t range_lo = 0, range_hi = 0;   // (the game's pool range it was found for: pool_of's last hit)
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::vector<VkDeviceMemory> pieces;   // (a pool imported as several dma-bufs: the ones after `memory`)
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceAddress address = 0;
    // its VRAM mirror (see "the VRAM mirror" below)
    enum : uint8_t { MIRROR_NONE, MIRROR_WANTED, MIRROR_ON, MIRROR_REFUSED } mstate = MIRROR_NONE;
    VkBuffer mirror = VK_NULL_HANDLE;
    VmaAllocation mirror_alloc = nullptr;
    uint32_t synced_gen = 0;     // every page stamped up to this generation is in the mirror
    uint64_t synced_epoch = 0;   // the submission that last brought it up to date
    uint64_t sync_seg = 0;       // (and the parallel replay's segment whose uploads did)
    uint64_t prev_epoch = 0, prev_seg = 0;   // (stream SUB1: the pair before the last one: a recording of that submission still finds the pool synced for it, see pool_sync_note)
    uint64_t made_epoch = 0, made_seg = 0;   // (TICK-036: the submission and segment whose uploads filled its mirror)
    uint64_t last_value = 0;     // (the newest submission that bound it: its mirror is in use until that one is done)
    uint64_t direct_write_epoch = 0;   // (the part that last wrote it in guest memory, before it had a mirror)
    uint64_t retired_value = 0;  // (retired: the submission that may still use it)
    bool was_mirrored = false;   // (its mirror was given back: its pages stay in the captures, for the next one)
    // (EvilOOT) retired with its mirror on: the pool that took it in copies the GPU's contents from it when its own mirror is
    // made (mirror_make), and until then the mirror stays (mirrors_give_back)
    bool inherit_pending = false;
    uint64_t retired_epoch = 0;
    uint64_t retired_seq = 0;    // (the submission count when it was retired: retired_bound.h's age)
    bool prefetched = false;     // (amd-fix) imported ahead by the background thread, not bound yet
    bool lazy_held = false;      // (TICK-015) its mirror holds GPU writes not written back: kept (see "write-backs left out")
    // (hookshot) the write-back's diff: what guest memory holds of the pool, in VRAM, and the pages of it known to be so
    VkBuffer shadow = VK_NULL_HANDLE;
    VmaAllocation shadow_alloc = nullptr;
    VkDeviceAddress shadow_address = 0;
    std::vector<uint64_t> shadow_known;   // (a bit a page)
    // (WBL1, ProjectReLink's RX_VK_WB_LAZY by pixl27: "the write-back put off to the frame's end", below) the pages whose GPU writes are
    // in the mirror alone until the frame's flush, and the pages of such runs the CPU was seen to write as well (not put off again);
    // a bit a page
    std::vector<uint64_t> wbl_pending, wbl_mixed;
    std::vector<uint32_t> wbl_gen;         // (a page put off: its generation when it was, the GPU's own stamp of its write)
    std::vector<uint32_t> wbl_cpu_frame;   // (a page: the frame of the last sync that found it written by the CPU; see wbl_put_off)
    std::vector<uint32_t> wbl_seen;        // (a page: the frame a run of a written binding last covered it)
    std::vector<uint8_t> wbl_streak;       // (and in how many frames running; saturates at 255)
    std::vector<uint64_t> wbl_flushing;    // (a bit a page: in this recording's flush, memory_wb_flush_queue: not put off again by it)
    std::vector<uint32_t> wbl_flush_words; // (the words of wbl_flushing that are not zero)
    uint32_t wbl_pending_n = 0;
    uint32_t mirror_id = 0;      // (TICK-048: a new number at each mirror_make; the sync diff's page hashes name their mirror)
    uint64_t idle_freed_epoch = 0;   // (TICK-057: its mirror last given back as idle, at this submission; 0: never)
    uint32_t remade = 0;             // (TICK-057: its mirror made again within kLongIdle of being given back as idle)
    // (HeyListen, RX_VK_NO_HOST_IMPORT: see "imports given back once the mirror holds the pool")
    bool gpu_written = false;        // a written binding of it was seen: its write-backs go through the import, kept
    uint64_t fill_value = 0;         // the recording whose uploads filled its mirror
    uint64_t again_epoch = 0;        // the submission that last imported it again
    uint32_t again = 0;              // times imported again after its import was given back
    // (HeyListen, RX_VK_POOL_MIRROR: made with no import: its mirror filled and synced from guest memory through staging; false
    // once anything imported it after all (import_again, counted by why))
    bool never_imported = false;
    bool held_told = false;   // (B4: the drop told its mirror holds it, hos_mirror_held)
    // (longshot) the bytes bound from it, at most 1 MB a binding (RX_VK_MIRROR_HEAT_CAP_KB), decayed every 16 submissions: which
    // pools the GPU reads most, for mirrors_by_heat. Added to without the lock (__atomic), read under it. Neither the whole bound
    // ranges nor the bindings alone: on a 4 GB RTX 3050 Ti a 160 MB pool bound ~0.6 times a submission, 57 MB a binding (21 GB of
    // ranges every 600 submissions), and a 132 MB one bound ~7 times, 1.1 MB a binding (4.7 GB); with the 132 MB one's mirror the
    // frame ran at 59-60 fps against 55 with the 160 MB one's (the GPU 12.3-13.6 ms against 15.0: a wide binding is not read
    // whole), and small pools bound a thousand times a frame for a few bytes each held the room by their count
    uint64_t heat = 0;
    // (longshot) its mirror's VRAM refused by the driver (a full or cut-up 4 GB card): tried again from this submission on, as the
    // texture cache gives VRAM back, instead of never (RX_VK_MIRROR_HEAT=0: never, as before)
    uint64_t retry_epoch = 0;
    uint8_t refusals = 0;
    static uint64_t heat_of(uint64_t size) {
        static const uint64_t cap = [] {
            const char* e = getenv("RX_VK_MIRROR_HEAT_CAP_KB");
            return e && atoll(e) > 0 ? (uint64_t)atoll(e) << 10 : (16ull << 20);
        }();
        return std::min(size, cap);
    }
};
void diff_gpu_wrote(uint64_t guest, uint64_t size);   // (TICK-048, below: the GPU may have written there)
uint64_t mem_rec_value = 0, mem_completed = 0;   // (the recording being made, and the GPU's progress)
// (stream REC1, docs/native-engine/recording-state.md) The submission's value and epoch as a recording thread sees them. A segment's worker sets
// its own for the time it records (memory_recording_thread), from what its group saw when it began; every other thread, and a worker outside a
// segment, reads the globals (mem_rec_value here, mirror_epoch below), which the replay thread moves as it begins the next recording. With no
// recording beside another they are equal at every read: RX_VK_REC_OVERLAP_CHECK counts the reads where they are not
thread_local bool tl_rec_set = false;
thread_local uint64_t tl_rec_value = 0, tl_rec_epoch = 0;
std::atomic<int64_t> st_rec_value_diff{0}, st_rec_epoch_diff{0}, st_rec_reads{0};
// (stream SUB1) the rest of a recording thread's view of its submission: the newest capture it may read (0: the newest there is, the
// replay thread's and every thread outside a segment), and the submission's lists (below, MemSub). RX_VK_REC_OVERLAP_CHECK counts, for a
// segment's worker, the reads of a capture entry newer than its limit, the pool sync checks that found a pool synced by a later
// submission, and the additions to a list that is not the current one: each 0 with no recording beside another
thread_local uint32_t tl_cap_limit = 0;
thread_local MemSub* tl_sub = nullptr;
std::atomic<uint32_t> cap_latest{0};   // (the newest capture kept: what memory_view() gives a group, and what a worker with a lower limit is behind)
std::atomic<int64_t> st_sub_cap_lost{0};   // (DECOUPLE: a worker's view deeper than the history kept, cap_view.h)
std::atomic<int64_t> st_sub_pool_lost{0};   // (DECOUPLE: a pool synced twice past a worker's submission: its pair fell out)
std::atomic<int64_t> st_sub_cap_reads{0}, st_sub_cap_newer{0}, st_sub_pool_checks{0}, st_sub_pool_newer{0}, st_sub_list_adds{0}, st_sub_list_other{0};
bool rec_check_on() {   // (DECOUPLE: RX_VK_LANES_CHECK=1 counts the same)
    static const bool v = (getenv("RX_VK_REC_OVERLAP_CHECK") && atoi(getenv("RX_VK_REC_OVERLAP_CHECK")) != 0) ||
                          (getenv("RX_VK_LANES_CHECK") && atoi(getenv("RX_VK_LANES_CHECK")) != 0);
    return v;
}
bool cap_prev_on() {   // (stream SUB1: the capture table keeps the entry each capture replaced; see cap_entry_view)
    static const bool v = rec_check_on() || (getenv("RX_VK_SUB_OVERLAP") && atoi(getenv("RX_VK_SUB_OVERLAP")) != 0);
    return v;
}
inline uint64_t rec_value_of() {
    if (!tl_rec_set) return mem_rec_value;
    if (rec_check_on()) {
        st_rec_reads.fetch_add(1, std::memory_order_relaxed);
        if (tl_rec_value != mem_rec_value) st_rec_value_diff.fetch_add(1, std::memory_order_relaxed);
    }
    return tl_rec_value;
}

struct GuestPool {
    uint64_t lo = 0, hi = 0;   // (aligned outwards the same way, so an import covers what the lookup found)
};

std::vector<GuestPool> guest_pools;   // by lo, from the host
std::atomic<uint64_t> guest_pools_gen{1};   // (bumped when that table is replaced: a span cached without the lock goes stale)
std::map<uint64_t, Pool> imported;    // by lo, made on first use
// (Longshot 903549ee, #431) The spans of the imports in `imported`, for the scans down the table by start (import_reach.h): how far
// below an address one that reaches it may start. Kept by imported_add and imported_take, the only ways in and out (pools_mu held)
import_reach::Reach live_reach;
/// An import into the table, counted in live_reach (pools_mu held)
std::map<uint64_t, Pool>::iterator imported_add(const Pool& p) {
    const auto [it, added] = imported.emplace(p.lo, p);
    if (added) live_reach.add(p.hi - p.lo);
    return it;
}
/// An import out of the table, its node (and the Pool in it) kept where it is, no longer counted (pools_mu held)
std::map<uint64_t, Pool>::node_type imported_take(std::map<uint64_t, Pool>::iterator it) {
    live_reach.remove(it->second.hi - it->second.lo);
    return imported.extract(it);
}
Pool* last_pool = nullptr;            // (the last pool_of hit: draws in a row bind buffers of the same pools)
extern Pool* pool_cache[4096];
void retire_pool(std::map<uint64_t, Pool>::iterator it);
size_t retired_pools_count();   // (import diagnostics, RX_VK_IMPORT_DIAG)
uint64_t retired_emergency_free(uint64_t need);   // (a refused import: idle retired ones given back first, below)
int64_t st_bound_freed = 0, st_emergency_runs = 0, st_emergency_freed = 0, st_emergency_ok = 0;   // (retired_bound.h's counters)
uint64_t st_bound_bytes = 0, st_emergency_bytes = 0;
void import_forget_failure(uint64_t lo, uint64_t hi);
Pool* pool_lookup(uint64_t guest, uint64_t size);
// (RX_VK_NO_HOST_IMPORT: a pool whose import was given back, imported again where guest memory is needed through it; below)
enum { kAgainBind, kAgainWrite, kAgainSync, kAgainMake, kAgainRb, kAgainTexture, kAgainFree, kAgainWb, kAgainKinds };
bool import_again(Pool& p, int why);
// (RX_VK_POOL_MIRROR: pools made with no import; see "a mirror per pool, never imported" below)
bool pool_mirror_on();
int64_t st_pm_made = 0, st_pm_fills = 0, st_pm_fill_bytes = 0, st_pm_live_bytes = 0, st_pm_again[kAgainKinds] = {};
int64_t st_pm_held = 0, st_pm_held_bytes = 0;   // (B4: pools the drop was told about)
int64_t st_pm_why[6] = {};   // (a binding imported: no recording, refused, parallel segment, deferred, written here, the mirror not made)
bool staging_into_mirror(Pool& p, std::vector<VkBufferCopy>& runs, VkCommandBuffer cmd = VK_NULL_HANDLE);
struct SrwMutex {   // (a slim reader/writer lock: half std::mutex's cost, taken for every buffer a draw binds)
    SRWLOCK l = SRWLOCK_INIT;
    void lock() { AcquireSRWLockExclusive(&l); }
    void unlock() { ReleaseSRWLockExclusive(&l); }
    bool try_lock() { return TryAcquireSRWLockExclusive(&l) != 0; }   // (WBL1: the guard's fault handler)
};
SrwMutex pools_mu;
uint32_t generation = ~0u;
uint64_t align = 4096;
uint64_t max_import_size = UINT64_MAX;
int failures = 0;
ImportHolds import_holds;          // (issue 218: a failed import is not tried again for ImportHolds::kGapMs)
std::mutex import_holds_mu;
thread_local bool import_cooling = false;
thread_local VkResult import_result = VK_SUCCESS;
// (issues 131, 121, test hook) RX_VK_IMPORT_REFUSE_MB=<n>: an import that would take what is imported past n MB is refused as the
// driver refuses it (VK_ERROR_INVALID_EXTERNAL_HANDLE), so that the give-back of a refused import (retired_emergency_free) runs
// where the driver's own limit is out of reach. st_pinned counts the bytes of the imports made and not yet freed
std::atomic<int64_t> st_pinned{0};
inline void pinned_sub(uint64_t bytes) { st_pinned.fetch_sub((int64_t)bytes); }

int64_t import_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool import_on_hold(uint64_t lo, uint64_t hi) {
    std::lock_guard lk(import_holds_mu);
    import_cooling = !import_holds.allow(lo, hi, import_now_ms());
    return import_cooling;
}
void import_remember_failure(uint64_t lo, uint64_t hi) {
    std::lock_guard lk(import_holds_mu);
    import_holds.deny_for(lo, hi, import_now_ms());
}
void import_forget_failure(uint64_t lo, uint64_t hi) {
    std::lock_guard lk(import_holds_mu);
    import_holds.forget(lo, hi);
}

constexpr VkBufferUsageFlags kUsage =
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
    VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;

#ifdef __linux__
// Guest memory handed to the GPU as a dma-buf over the game's own pages: the window is a memfd's (host/hos_main.c),
// and /dev/udmabuf makes a dma-buf of a range of it, which the device imports like any other. The pages are the same ones
// the game reads and writes (nothing is copied), pinned once when it is made. A host-pointer import (VK_EXT_external_memory_host)
// is a userptr buffer object to amdgpu, whose pages the kernel looks up again at every command submission, and RADV puts every
// buffer object in every submission: with ~1.5 GB of pools imported that was 15-45 ms a submission in Kokiri Forest,
// 3-8 fps with 11 ms of GPU work. A pool larger than udmabuf's size limit (/sys/module/udmabuf/parameters/size_limit_mb,
// 64 MB unless raised) is made of several dma-bufs of at most that size, bound one after another into a sparse buffer, so the
// pool is still one buffer with one device address and nobody has to raise the limit. RX_VK_NO_DMABUF=1: host pointers only,
// as before; RX_VK_DMABUF_PIECE_MB=<n>: pieces of at most n MB (to try the sparse path with the limit raised)
struct UdmabufCreate { uint32_t memfd, flags; uint64_t offset, size; };
constexpr unsigned long kUdmabufCreate = (1ul << 30) | (sizeof(UdmabufCreate) << 16) | ('u' << 8) | 0x42;   // (_IOW('u', 0x42, ...))
int dmabuf_memfd = -2, dmabuf_dev = -1, dmabuf_failures = 0;
uint64_t dmabuf_limit = 0;

/// The memory of guest [lo, lo + size) as an imported dma-buf; VK_NULL_HANDLE when udmabuf or the import refused it
VkDeviceMemory dma_buf_memory(uint64_t lo, uint64_t size) {
    UdmabufCreate c{(uint32_t)dmabuf_memfd, 1 /* UDMABUF_FLAGS_CLOEXEC */, lo, size};
    const int fd = ioctl(dmabuf_dev, kUdmabufCreate, &c);
    if (fd < 0) {
        if (dmabuf_failures++ < 8)
            logf("vk: guest %#llx..%#llx: no udmabuf (errno %d)", (unsigned long long)lo, (unsigned long long)(lo + size), errno);
        return VK_NULL_HANDLE;
    }
    static uint32_t type = UINT32_MAX;   // (the same for every dma-buf of the window: asked once)
    if (type == UINT32_MAX) {
        VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        if (vkGetMemoryFdPropertiesKHR(dev.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp) == VK_SUCCESS) {
            for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == UINT32_MAX; i++)   // (host visible, coherent, first)
                if ((fp.memoryTypeBits >> i & 1) &&
                    (dev.memory.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                    type = i;
            for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == UINT32_MAX; i++)
                if (fp.memoryTypeBits >> i & 1) type = i;
        }
        if (type == UINT32_MAX) {
            close(fd);
            if (dmabuf_failures++ < 8) logf("vk: a dma-buf of guest memory has no memory type");
            return VK_NULL_HANDLE;
        }
    }
    VkImportMemoryFdInfoKHR im{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    im.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    im.fd = fd;
    VkMemoryAllocateFlagsInfo fl{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    fl.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    im.pNext = &fl;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &im;
    ai.allocationSize = size;
    ai.memoryTypeIndex = type;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    const VkResult r = vkAllocateMemory(dev.device, &ai, nullptr, &memory);
    if (r != VK_SUCCESS) {   // (the fd is the caller's again when the import fails)
        close(fd);
        if (dmabuf_failures++ < 8)
            logf("vk: guest %#llx..%#llx: its dma-buf not imported (VkResult %d)", (unsigned long long)lo,
                 (unsigned long long)(lo + size), (int)r);
        return VK_NULL_HANDLE;
    }
    return memory;
}

/// A pool larger than a dma-buf may be: a sparse buffer, each `piece` bytes of it bound to its own dma-buf
bool import_dma_buf_pieces(uint64_t lo, uint64_t hi, uint64_t piece, Pool& p) {
    VkExternalMemoryBufferCreateInfo eb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &eb;
    bi.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT;
    bi.size = hi - lo;
    bi.usage = kUsage;
    VkBuffer buffer = VK_NULL_HANDLE;
    if (vkCreateBuffer(dev.device, &bi, nullptr, &buffer) != VK_SUCCESS) {
        if (dmabuf_failures++ < 8) logf("vk: pool %#llx..%#llx: no sparse buffer for its dma-bufs", (unsigned long long)lo, (unsigned long long)hi);
        return false;
    }
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(dev.device, buffer, &req);
    // (each piece starts at a multiple of the sparse block size; the last runs to the end of what the buffer needs, past hi
    // when the size rounds up: the window's next pages, which the buffer never reaches)
    const uint64_t align = std::max<uint64_t>(req.alignment, 4096);
    piece = piece / align * align;
    const uint64_t end = lo + req.size;
    if (!piece || (req.size & 4095) || end > host->guest_size()) {
        destroy_import_buffer(buffer);
        if (dmabuf_failures++ < 8)
            logf("vk: pool %#llx..%#llx: sparse block %llu, size %llu: not in dma-bufs of %llu", (unsigned long long)lo,
                 (unsigned long long)hi, (unsigned long long)req.alignment, (unsigned long long)req.size, (unsigned long long)piece);
        return false;
    }
    std::vector<VkDeviceMemory> memories;
    std::vector<VkSparseMemoryBind> binds;
    using clk = std::chrono::steady_clock;   // (where the import's time goes, logged below: issue 14's 975 ms was the fence wait)
    const clk::time_point t0 = clk::now();
    clk::time_point t1 = t0, t2 = t0;
    for (uint64_t off = 0; off < req.size; off += piece) {
        const uint64_t n = std::min(piece, req.size - off);
        const VkDeviceMemory m = dma_buf_memory(lo + off, n);
        if (!m) break;
        memories.push_back(m);
        binds.push_back({off, n, m, 0, 0});
    }
    VkResult res = VK_ERROR_UNKNOWN;
    t1 = clk::now();
    if (binds.size() == (req.size + piece - 1) / piece) {
        VkSparseBufferMemoryBindInfo bb{buffer, (uint32_t)binds.size(), binds.data()};
        VkBindSparseInfo si{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
        si.bufferBindCount = 1;
        si.pBufferBinds = &bb;
        static VkFence fence = VK_NULL_HANDLE;   // (the background importer and the recording thread can both import)
        static std::mutex fence_mu;
        std::lock_guard fk(fence_mu);
        if (!fence) {
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            vkCreateFence(dev.device, &fi, nullptr, &fence);
        }
        if (dev.sparse_queue) {   // (RX_VK_SPARSE_QUEUE=1, sparse_queue.h: a queue nothing else uses, under fence_mu, so the fence
            // waits for these binds alone, not for the frames queued on the replay's. The buffer is used only after the wait)
            vk_tl_note("bind-sparse-pool+");
            res = vkQueueBindSparse(dev.sparse_queue, 1, &si, fence);
            vk_tl_note("bind-sparse-pool-");
        } else {   // (on the queue, as the sparse textures' binds: nothing uses the new buffer yet, so no wait for earlier work.
            // But the fence signals after all the queue's earlier work: the wait below is for the frames queued, issue 14)
            late_fix_wait_unlocked();   // (TICK-060m: a pending late fix waited for outside the queue's lock, as the other senders)
            std::lock_guard qk(dev.present_mu);
            queue_flush_locked();
            vk_tl_note("bind-sparse-pool+");
            res = vkQueueBindSparse(dev.queue, 1, &si, fence);
            vk_tl_note("bind-sparse-pool-");
        }
        t2 = clk::now();
        if (res == VK_SUCCESS) {
            res = vkWaitForFences(dev.device, 1, &fence, VK_TRUE, UINT64_MAX);
            vkResetFences(dev.device, 1, &fence);
        }
    }
    {
        const clk::time_point t3 = clk::now();
        auto ms = [](clk::time_point a, clk::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        static int logged;
        if (logged++ < 16)
            logf("vk: pool %#llx..%#llx: %zu dma-bufs bound in %.1f ms (udmabuf and imports %.1f, the bind %.1f, its fence %.1f) on %s",
                 (unsigned long long)lo, (unsigned long long)hi, memories.size(), ms(t0, t3), ms(t0, t1), ms(t1, t2), ms(t2, t3),
                 dev.sparse_queue ? "a queue of its own" : "the replay's queue");
    }
    if (res != VK_SUCCESS) {
        destroy_import_buffer(buffer);
        for (VkDeviceMemory m : memories) vkFreeMemory(dev.device, m, nullptr);
        if (dmabuf_failures++ < 8)
            logf("vk: pool %#llx..%#llx: its %zu dma-bufs not bound (VkResult %d)", (unsigned long long)lo, (unsigned long long)hi,
                 memories.size(), (int)res);
        return false;
    }
    p.lo = lo, p.hi = hi, p.buffer = buffer, p.memory = memories[0];
    p.pieces.assign(memories.begin() + 1, memories.end());
    return true;
}

bool import_dma_buf(uint64_t lo, uint64_t hi, Pool& p) {
    static uint64_t piece = 0;
    if (dmabuf_memfd == -2) {
        dmabuf_memfd = -1;
        typedef int (*MemfdFn)(void);
        const MemfdFn fn = getenv("RX_VK_NO_DMABUF") ? nullptr : (MemfdFn)dlsym(RTLD_DEFAULT, "hos_posix_guest_memfd");
        const int fd = fn ? fn() : -1;
        int open_errno = 0;
        if (fd >= 0 && dev.dma_buf_import && vkGetMemoryFdPropertiesKHR) {
            dmabuf_dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
            if (dmabuf_dev < 0) open_errno = errno;
        }
        if (fd >= 0 && dmabuf_dev >= 0) {
            dmabuf_memfd = fd;
            dmabuf_limit = 64ull << 20;
            if (FILE* f = fopen("/sys/module/udmabuf/parameters/size_limit_mb", "r")) {
                unsigned long long mb = 0;
                if (fscanf(f, "%llu", &mb) == 1 && mb) dmabuf_limit = mb << 20;
                fclose(f);
            }
            piece = dmabuf_limit;
            if (const char* e = getenv("RX_VK_DMABUF_PIECE_MB"))
                if (atoll(e) > 0) piece = std::min<uint64_t>(piece, (uint64_t)atoll(e) << 20);
        }
        logf("vk: guest memory as dma-bufs: %s", dmabuf_memfd >= 0 ? "yes" : !fn ? "no (no memfd window, or RX_VK_NO_DMABUF)"
                 : fd < 0 ? "no (the window is anonymous memory)" : !dev.dma_buf_import ? "no (VK_EXT_external_memory_dma_buf)"
                 : open_errno == ENOENT ? "no (/dev/udmabuf is missing: the udmabuf kernel module is not loaded)"
                 : open_errno == EACCES || open_errno == EPERM ? "no (/dev/udmabuf is not open to this user)"
                 : "no (/dev/udmabuf cannot be opened)");
        // (without it every pool is a host-pointer import, which amdgpu looks up again at every submission: 3-8 fps in Kokiri.
        // Distributions differ: systemd's uaccess rule gives the logged-in user the device on some, others leave it to the kvm
        // group, root's alone. Said plainly, since this is the difference between playable and not)
        if (dmabuf_memfd < 0 && (open_errno == EACCES || open_errno == EPERM))
            logf("vk: WARNING: the game will run very slowly. Give your user /dev/udmabuf: sudo usermod -aG kvm $USER, then log "
                 "out and back in (docs/USER_GUIDE.md, Linux)");
        else if (dmabuf_memfd < 0 && open_errno == ENOENT)
            logf("vk: WARNING: the game will run very slowly. Load the udmabuf kernel module: sudo modprobe udmabuf "
                 "(docs/USER_GUIDE.md, Linux)");
        if (dmabuf_memfd >= 0)
            logf("vk: dma-bufs of at most %llu MB (udmabuf's limit %llu MB); larger pools %s", (unsigned long long)(piece >> 20),
                 (unsigned long long)(dmabuf_limit >> 20),
                 dev.sparse_buffers ? "are several, in a sparse buffer" : "are host-pointer imports (no sparse binding)");
        // (issue 14: the kernel's default is 64 MB, and a pool in pieces can hold up the frame that first uses it, ~1 s on a
        // Steam Deck, while its binds wait for the GPU. With the limit at 1 GB or more every pool is one dma-buf: no binds)
        if (dmabuf_memfd >= 0 && sparse_queue::limit_hint(dmabuf_limit))
            logf("vk: hint: udmabuf's limit is %llu MB. Raising it can avoid hitches when a large memory pool is first used: "
                 "echo 1024 | sudo tee /sys/module/udmabuf/parameters/size_limit_mb (until a reboot), or a line "
                 "'options udmabuf size_limit_mb=1024' in /etc/modprobe.d/udmabuf.conf (docs/USER_GUIDE.md, Linux)",
                 (unsigned long long)(dmabuf_limit >> 20));
    }
    if (dmabuf_memfd < 0 || (lo & 4095) || (hi & 4095)) return false;
    if (hi - lo > piece) {
        if (!dev.sparse_buffers || !import_dma_buf_pieces(lo, hi, piece, p)) return false;
    } else {
        VkExternalMemoryBufferCreateInfo eb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.pNext = &eb;
        bi.size = hi - lo;
        bi.usage = kUsage;
        VkBuffer buffer = VK_NULL_HANDLE;
        if (vkCreateBuffer(dev.device, &bi, nullptr, &buffer) != VK_SUCCESS) return false;
        const VkDeviceMemory memory = dma_buf_memory(lo, hi - lo);
        if (!memory) {
            destroy_import_buffer(buffer);
            return false;
        }
        vkBindBufferMemory(dev.device, buffer, memory, 0);
        p.lo = lo, p.hi = hi, p.buffer = buffer, p.memory = memory;
    }
    VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    da.buffer = p.buffer;
    p.address = vkGetBufferDeviceAddress(dev.device, &da);
    if (getenv("RX_VK_LOG_ADDR"))   // (as import_pool's: which buffer a device fault's address is in)
        logf("vk: addr dma-buf %#llx..%#llx at gpu %#llx..%#llx", (unsigned long long)lo, (unsigned long long)hi,
             (unsigned long long)p.address, (unsigned long long)(p.address + (hi - lo)));
    static int64_t n = 0, bytes = 0, sparse = 0;
    n++, bytes += (int64_t)(hi - lo), sparse += !p.pieces.empty();
    if (n <= 4 || n % 64 == 0 || (!p.pieces.empty() && sparse <= 4))
        logf("vk: pool %#llx..%#llx a dma-buf%s (%lld so, %lld in pieces, %lld MB)", (unsigned long long)lo, (unsigned long long)hi,
             p.pieces.empty() ? "" : "s in a sparse buffer", (long long)n, (long long)sparse, (long long)(bytes >> 20));
    return true;
}
#endif

int64_t st_imports_asked = 0;   // (every import asked for, whatever its path: RX_VK_POOL_MIRROR's must stay 0)
bool import_pool(uint64_t lo, uint64_t hi, Pool& p) {
    st_imports_asked++;
    import_cooling = false;
    import_result = VK_SUCCESS;
    if (import_on_hold(lo, hi)) return false;   // (tried recently and failed: not again until the hold ends)
    if (hi <= lo || hi - lo > max_import_size) {
        logf("vk: import %#llx..%#llx exceeds the device's allocation/buffer limit", (unsigned long long)lo,
             (unsigned long long)hi);
        import_remember_failure(lo, hi);
        return false;
    }
    p.lo = lo;
    p.hi = hi;
    uint8_t* ptr = host->guest_base() + lo;
    const uint64_t bytes = hi - lo;
    {
        static const uint64_t refuse = getenv("RX_VK_IMPORT_REFUSE_MB") ? strtoull(getenv("RX_VK_IMPORT_REFUSE_MB"), nullptr, 10) << 20 : 0;
        if (refuse && (uint64_t)st_pinned.load() + bytes > refuse) {
            import_result = VK_ERROR_INVALID_EXTERNAL_HANDLE;
            import_remember_failure(lo, hi);
            return false;
        }
    }
    using clk = std::chrono::steady_clock;
    const auto t0 = clk::now();
    clk::time_point t1, t2, t3, t4;
    struct Report {   // (where an import's time goes: logged for slow ones, 12 times)
        const clk::time_point &a, &b, &c, &d, &e;
        ~Report() {
            if (e.time_since_epoch().count() == 0) return;
            const double total = std::chrono::duration<double, std::milli>(e - a).count();
            static int logged;
            if (total < 2.0 || logged++ >= 12) return;
            auto ms = [](clk::time_point x, clk::time_point y) { return std::chrono::duration<double, std::milli>(y - x).count(); };
            logf("vk: import %.1f ms: commit+properties %.1f, buffer %.1f, allocate %.1f, bind+address %.1f", total, ms(a, b),
                 ms(b, c), ms(c, d), ms(d, e));
        }
    } report{t0, t1, t2, t3, t4};
    {   // (HOS_POOL_TRAP, host/hos_memsplit.c: pages a measurement made NOACCESS get their access back before the driver
        // locks them, which does not come through the host's handler. An exe without the export: nothing)
        using Release = void (*)(uint64_t, uint64_t, const char*);
        static const Release release = (Release)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_pool_trap_release");
        if (release) release(lo, hi - lo, "import");
        // (HOS_NOACCESS_RAM: the host never gives back pages of a range imported, from before the commit below on: the driver
        // locks them, and a page decommitted under the import would leave the GPU on another page than the CPU)
        using Note = void (*)(uint64_t, uint64_t);
        static const Note note = (Note)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_noaccess_import");
        if (note) note(lo, hi);
    }
    // (pages the game has not touched yet may be only reserved: committed now, as the pool's memory is usable)
    // (hookshot) One commit avoids the slow query walk, but resets protection on committed pages too. Keep the walk
    // for CPU write watches: commit only reserved pages, leaving the watched pages read-only.
    // ponytail: add new watch switches here; query the host if watches stop requiring a startup switch.
    static const bool page_watches = getenv("RX_NVN_WATCH_TEX") || getenv("RX_NVN_WATCH_TEXELS_SRC") ||
                                     getenv("RX_VK_WATCH_CPU") || getenv("RX_VK_VERIFY_DIM");
    // (HOS_GUEST_PAGES, host/hos_guestpages.c: not while a drop splits the window's reservation, which fails commits in it
    // meanwhile. An exe without the export, or the switch off: nothing)
    {   // (RX_VK_IMPORT_VQ=1, diagnostic; ReLink's HOS_COMMIT_MARK_MB asks for it: Windows answers VirtualQuery with the run of pages after
        // the address that share its state, found by walking them, ~2.3 ms a GB on ReLink's PC, and the heap is one committed run of
        // many GB.) What a VirtualQuery of this pool's first page costs here, and the run it answers with; the first 40 imports, then
        // any over 1 ms. The host's commit marks (HOS_COMMIT_MARK_MB) are worth taking only when this is slow
        static const bool vq_probe = getenv("RX_VK_IMPORT_VQ") && atoi(getenv("RX_VK_IMPORT_VQ")) != 0;
        if (vq_probe) {
            static std::atomic<int> n{0}, slow{0};
            static std::atomic<int64_t> total_ns{0};
            MEMORY_BASIC_INFORMATION mi{};
            const auto q0 = clk::now();
            const SIZE_T got = VirtualQuery(ptr, &mi, sizeof mi);
            const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(clk::now() - q0).count();
            const int k = n++;
            total_ns += ns;
            if (ns > 1000000) slow++;
            if (k < 40 || ns > 1000000)
                logf("vk: import VirtualQuery probe: %#llx (%llu MB pool) answered in %.3f ms with a run of %llu MB (state %#lx, protect %#lx); "
                     "%d probes, %d over 1 ms, %.2f ms in all",
                     (unsigned long long)lo, (unsigned long long)(bytes >> 20), ns / 1e6,
                     (unsigned long long)(got ? ((mi.RegionSize + (uintptr_t)mi.BaseAddress - (uintptr_t)ptr) >> 20) : 0),
                     (unsigned long)mi.State, (unsigned long)mi.Protect, k + 1, slow.load(), total_ns.load() / 1e6);
        }
    }
    using Hold = void (*)(int);
    static const Hold hold = (Hold)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_gp_hold");
    if (hold) hold(1);
    if (page_watches || VirtualAlloc(ptr, (SIZE_T)bytes, MEM_COMMIT, PAGE_READWRITE) != ptr)
        for (uint8_t* q = ptr; q < ptr + bytes;) {
            MEMORY_BASIC_INFORMATION mi{};
            if (VirtualQuery(q, &mi, sizeof mi) != sizeof mi) break;
            uint8_t* end = std::min((uint8_t*)mi.BaseAddress + mi.RegionSize, ptr + bytes);
            if (mi.State == MEM_RESERVE) VirtualAlloc(q, (size_t)(end - q), MEM_COMMIT, PAGE_READWRITE);
            q = end;
        }
    if (hold) hold(0);
#ifdef __linux__
    if (import_dma_buf(lo, hi, p)) {
        t1 = t2 = t3 = t4 = clk::now();
        return true;
    }
#endif
    // (Longshot a48592e3, jcabarca) the memory types this pointer can be imported as: asked for each pointer, the driver answers
    // per pointer (VUID-VkMemoryAllocateInfo-memoryTypeIndex-01744). Before, the first pointer's answer was kept for all
    VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (vkGetMemoryHostPointerPropertiesEXT(dev.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hp) !=
        VK_SUCCESS) {
        import_remember_failure(lo, hi);
        return false;
    }
    t1 = clk::now();
    VkExternalMemoryBufferCreateInfo eb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &eb;
    bi.size = bytes;
    bi.usage = kUsage;
    if (vkCreateBuffer(dev.device, &bi, nullptr, &p.buffer) != VK_SUCCESS) {
        import_remember_failure(lo, hi);
        return false;
    }
    // (the type must also be one the buffer allows, and the buffer must fit in the imported bytes: VUID-vkBindBufferMemory-memory-01035
    // and VUID-vkBindBufferMemory-memory-10741)
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(dev.device, p.buffer, &req);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == UINT32_MAX; i++)   // (host visible, coherent)
        if ((hp.memoryTypeBits & req.memoryTypeBits) >> i & 1 &&
            (dev.memory.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            type = i;
    if (type == UINT32_MAX || req.size > bytes) {
        logf("vk: import %#llx..%#llx not possible: %s", (unsigned long long)lo, (unsigned long long)hi,
             type == UINT32_MAX ? "no host-visible coherent memory type this pointer and its buffer both allow"
                                : "the buffer needs more than the imported bytes");
        destroy_import_buffer(p.buffer);
        p.buffer = VK_NULL_HANDLE;
        import_remember_failure(lo, hi);
        return false;
    }
    t2 = clk::now();
    VkImportMemoryHostPointerInfoEXT im{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    im.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    im.pHostPointer = ptr;
    VkMemoryAllocateFlagsInfo fl{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    fl.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    im.pNext = &fl;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &im;
    ai.allocationSize = bytes;
    ai.memoryTypeIndex = type;
    const VkResult allocated = vkAllocateMemory(dev.device, &ai, nullptr, &p.memory);
    if (allocated != VK_SUCCESS && getenv("RX_VK_IMPORT_DIAG")) {
        // (diagnostics, RX_VK_IMPORT_DIAG=1, after Hookshot c4ec14b263: every refused import, with the live imports it
        // overlaps, the live and retired counts and the pages' state as VirtualQuery gives it; the first 16 refusals are
        // logged without it by the caller)
        size_t live_over = 0;
        uint64_t live_bytes = 0;
        for (const auto& [k, q] : imported) {
            live_bytes += q.hi - q.lo;
            if (q.lo < hi && q.hi > lo) live_over++;
        }
        char regions[400];
        int rn = 0, nreg = 0;
        regions[0] = 0;
        for (uint8_t* q = ptr; q < ptr + bytes && nreg < 64;) {
            MEMORY_BASIC_INFORMATION mi{};
            if (VirtualQuery(q, &mi, sizeof mi) != sizeof mi) break;
            uint8_t* end = std::min((uint8_t*)mi.BaseAddress + mi.RegionSize, ptr + bytes);
            if (end <= q) break;
            if (nreg < 6 && rn < (int)sizeof regions - 80)
                rn += snprintf(regions + rn, sizeof regions - rn, " [%llu KB state %#lx prot %#lx type %#lx]",
                               (unsigned long long)((end - q) >> 10), (unsigned long)mi.State, (unsigned long)mi.Protect,
                               (unsigned long)mi.Type);
            nreg++;
            q = end;
        }
        logf("vk: import diag: %#llx..%#llx (%llu KB, ptr %% 64K = %#llx) refused (%d); %zu live imports overlap it, %zu live "
             "(%llu MB), %zu retired; %d regions:%s", (unsigned long long)lo, (unsigned long long)hi,
             (unsigned long long)(bytes >> 10), (unsigned long long)((uintptr_t)ptr & 0xFFFF), (int)allocated, live_over,
             imported.size(), (unsigned long long)(live_bytes >> 20), retired_pools_count(), nreg, regions);
    }
    if (allocated != VK_SUCCESS) {
        import_result = allocated;
        destroy_import_buffer(p.buffer);
        p.buffer = VK_NULL_HANDLE;
        import_remember_failure(lo, hi);
        return false;
    }
    t3 = clk::now();
    vkBindBufferMemory(dev.device, p.buffer, p.memory, 0);
    VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    da.buffer = p.buffer;
    p.address = vkGetBufferDeviceAddress(dev.device, &da);
    if (getenv("RX_VK_LOG_ADDR"))   // (diagnostics: which buffer a device fault's address is in)
        logf("vk: addr import %#llx..%#llx at gpu %#llx..%#llx", (unsigned long long)lo, (unsigned long long)hi,
             (unsigned long long)p.address, (unsigned long long)(p.address + (hi - lo)));
    t4 = clk::now();
    st_pinned.fetch_add((int64_t)bytes);
    return true;
}

} // namespace

// (hookshot) guest memory's page table, for the pointers shaders follow (spirv_emit_context.cpp): a page's device address, 0 for none. Written as
// pools come and go, before the submissions that can reach them
uint64_t* guest_pages = nullptr;
uint64_t guest_pages_address = 0;
VkBuffer guest_pages_buffer = VK_NULL_HANDLE;
// (hookshot, 11-07) A change to the table made while a submission is recorded goes into that submission's upload commands, after
// the mirror copies it records there, instead of into the table at once: the table is read by the GPU, and work submitted
// before (still running, or queued) read the new entries early. A pool's range zeroed at its merge read as unmapped (zero
// counts: the culling's foliage gone for a frame), and a mirror made but not yet filled read as garbage: the foliage
// culling 53caac5f looped on a count from it until Windows reset the driver (the device lost of ~1 start in 5, always
// after pool merges, 2 s after the GPU stopped)
struct TableRun { uint64_t first, count, address; };
thread_local std::vector<TableRun> table_pending;
thread_local bool table_defer = false;
void guest_pages_set(uint64_t lo, uint64_t hi, uint64_t address) {
    if (!guest_pages) return;
    // (on by default since 11-08: 14 of 14 starts without the device lost, against ~1 in 7 written at once; one-frame flashes
    // 0-1 bright / 4 dark in two 40 s Kokiri runs, as many as without it, and the same fps. One earlier run with 21 dark ones was
    // the runs' spread, not this. RX_VK_TABLE_NOW=1: written at once, as before)
    static const bool now = getenv("RX_VK_TABLE_NOW") != nullptr;
    // (two windows, as spirv_emit_context.cpp reads them: 8 GB from 0x1000000000, then 4 GB from 0x7f00000000)
    const struct { uint64_t base, bytes, first; } windows[] = {{0x1000000000ull, 8ull << 30, 0}, {0x7f00000000ull, 4ull << 30, (8ull << 30) >> 12}};
    for (const auto& w : windows) {
        const uint64_t a0 = std::max(lo, w.base) & ~0xFFFull, a1 = std::min(hi, w.base + w.bytes);
        if (a0 >= a1) continue;
        const uint64_t first = w.first + ((a0 - w.base) >> 12), count = (a1 - a0 + 0xFFF) >> 12;
        const uint64_t at = address ? address + (a0 - lo) : 0;
        if (table_defer && !now) {
            table_pending.push_back({first, count, at});
            continue;
        }
        for (uint64_t i = 0; i < count; i++) guest_pages[first + i] = at ? at + (i << 12) : 0;
    }
}
void memory_table_begin() {
    if (!table_pending.empty()) {   // (left by a recording that never ended: written now)
        table_defer = false;
        for (const TableRun& r : table_pending)
            for (uint64_t i = 0; i < r.count; i++) guest_pages[r.first + i] = r.address ? r.address + (i << 12) : 0;
        table_pending.clear();
    }
    table_defer = guest_pages != nullptr;
}
// (at the end of the recording's uploads: the changes, the last one for each page, as transfers into the table; the
// upload command buffer's barriers order them after the work submitted before and before this submission's)
bool memory_table_flush() {
    table_defer = false;
    if (table_pending.empty()) return false;
    std::vector<std::pair<uint64_t, uint64_t>> pages;   // (page, value), in the order they were set
    for (const TableRun& r : table_pending)
        for (uint64_t i = 0; i < r.count; i++) pages.push_back({r.first + i, r.address ? r.address + (i << 12) : 0});
    table_pending.clear();
    std::stable_sort(pages.begin(), pages.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<uint64_t> run;
    VkCommandBuffer cmd = upload_command_buffer();
    GprofSpan gp(cmd, "ptable update (guest page table)");
    gp.items = 0;
    uint64_t run_first = 0;
    const auto emit = [&] {
        if (!run.empty()) vkCmdUpdateBuffer(cmd, guest_pages_buffer, run_first * 8, run.size() * 8, run.data()), gp.items++, gp.bytes += run.size() * 8;
        run.clear();
    };
    for (size_t i = 0; i < pages.size(); i++) {
        if (i + 1 < pages.size() && pages[i + 1].first == pages[i].first) continue;   // (a later change of the same page wins)
        if (!run.empty() && (pages[i].first != run_first + run.size() || run.size() == 8192)) emit();
        if (run.empty()) run_first = pages[i].first;
        run.push_back(pages[i].second);
    }
    emit();
    return true;
}

uint64_t memory_guest_pages() {
    static std::mutex mu;
    std::lock_guard lk(mu);
    static bool tried = false;
    if (tried) return guest_pages_address;
    tried = true;
    if (getenv("RX_VK_NO_FOLLOW")) return 0;   // (on: Kokiri's lighting. The menus' blank text was the rule in graphics stages, now compute only)
    VkBuffer b = VK_NULL_HANDLE;
    VmaAllocation a = nullptr;
    void* mapped = nullptr;
    const uint64_t bytes = ((8ull << 30 >> 12) + (4ull << 30 >> 12)) * 8;
    if (!create_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       true, b, a, &mapped, true) || !mapped) {
        logf("vk: no page table of guest memory: pointers in no bound buffer read as 0");
        return 0;
    }
    std::memset(mapped, 0, bytes);
    log_alloc_where("page table of guest memory (read by shaders following pointers)", a);
    VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    da.buffer = b;
    guest_pages_address = vkGetBufferDeviceAddress(dev.device, &da);
    guest_pages_buffer = b;
    std::lock_guard pk(pools_mu);
    guest_pages = (uint64_t*)mapped;
    for (auto& kv : imported) guest_pages_set(kv.second.lo, kv.second.hi, kv.second.address);
    logf("vk: page table of guest memory at %#llx (%zu pools)", (unsigned long long)guest_pages_address, imported.size());
    return guest_pages_address;
}

// ---- (relink, pixl27, 0.7.9.2; ported by hand) The PCIe link, measured at start: each frame the replay copies tens of MB between the
// game's memory and VRAM (at Hyrule Castle, ReLink counted 12 MB synced into the mirrors and 64 MB written back a frame). On a PC whose
// link is a PCIe 3.0 x16 that is a few ms of copies; on an x8 card in a PCIe 3.0 board (RTX 3050, 4060, RX 6600, 7600) or a laptop's x4
// it is two to four times that, on the GPU's timeline. Rather than ask each vendor's driver for the link, 32 MB are copied each way
// three times on the device's queue and timed by its timestamps (the fastest of each kind kept, the first may run at idle clocks), and
// the line says GB/s to VRAM and from VRAM. The write-back put off to the frame's end (RX_VK_WB_LAZY, wbl_on below; ReLink's, WBL1)
// is on by itself where that speed from VRAM is under the line. pcie_link.h reads the link from sysfs (Linux) and NVML gives its width and generation (diff_mode, below); this is the
// link as the copies find it, whatever the vendor. RX_VK_SLOW_LINK_GBPS=<GB/s> (default 9) is the line below which link_slow is set.
// RX_VK_LINK_PROBE=0: not measured ----
double link_h2d_gbps = 0, link_d2h_gbps = 0;
bool link_slow = false;
namespace {
uint32_t link_memory_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(dev.physical, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits >> i & 1u) && (mp.memoryTypes[i].propertyFlags & want) == want && !(mp.memoryTypes[i].propertyFlags & avoid)) return i;
    return UINT32_MAX;
}
}   // namespace
void link_probe() {
    if (const char* e = getenv("RX_VK_LINK_PROBE"); e && atoi(e) == 0) return;
    constexpr VkDeviceSize kBytes = 32ull << 20;
    constexpr int kRounds = 3;
    VkBuffer hb = VK_NULL_HANDLE, db = VK_NULL_HANDLE;
    VkDeviceMemory hm = VK_NULL_HANDLE, dm = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkQueryPool qp = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    const auto done = [&] {
        if (fence) vkDestroyFence(dev.device, fence, nullptr);
        if (qp) vkDestroyQueryPool(dev.device, qp, nullptr);
        if (pool) vkDestroyCommandPool(dev.device, pool, nullptr);
        if (hb) vkDestroyBuffer(dev.device, hb, nullptr);
        if (db) vkDestroyBuffer(dev.device, db, nullptr);
        if (hm) vkFreeMemory(dev.device, hm, nullptr);
        if (dm) vkFreeMemory(dev.device, dm, nullptr);
    };
    const auto fail = [&](const char* what) {
        logf("vk: PCIe link not measured (%s): taken as fast", what);
        done();
    };
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = kBytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(dev.device, &bi, nullptr, &hb) != VK_SUCCESS || vkCreateBuffer(dev.device, &bi, nullptr, &db) != VK_SUCCESS)
        return fail("buffers");
    for (int side = 0; side < 2; side++) {
        VkBuffer b = side ? db : hb;
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(dev.device, b, &mr);
        uint32_t type = side ? link_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
                             : link_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX)
            type = side ? link_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)
                        : link_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX) return fail("memory type");
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = type;
        VkDeviceMemory& m = side ? dm : hm;
        if (vkAllocateMemory(dev.device, &ai, nullptr, &m) != VK_SUCCESS || vkBindBufferMemory(dev.device, b, m, 0) != VK_SUCCESS)
            return fail("memory");
    }
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = dev.queue_family;
    pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = 4 * kRounds;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateCommandPool(dev.device, &pi, nullptr, &pool) != VK_SUCCESS || vkCreateQueryPool(dev.device, &qi, nullptr, &qp) != VK_SUCCESS ||
        vkCreateFence(dev.device, &fi, nullptr, &fence) != VK_SUCCESS)
        return fail("pool");
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(dev.device, &cai, &cb) != VK_SUCCESS) return fail("command buffer");
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &cbi);
    vkCmdResetQueryPool(cb, qp, 0, 4 * kRounds);
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1, di.pMemoryBarriers = &mb;
    const VkBufferCopy all{0, 0, kBytes};
    for (int r = 0; r < kRounds; r++) {
        for (int dir = 0; dir < 2; dir++) {   // (0: system memory -> VRAM, 1: VRAM -> system memory)
            vkCmdPipelineBarrier2(cb, &di);
            vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, qp, 4 * r + 2 * dir);
            vkCmdCopyBuffer(cb, dir ? db : hb, dir ? hb : db, 1, &all);
            vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, qp, 4 * r + 2 * dir + 1);
        }
    }
    vkEndCommandBuffer(cb);
    VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbs.commandBuffer = cb;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbs;
    if (vkQueueSubmit2(dev.queue, 1, &si, fence) != VK_SUCCESS) return fail("submit");
    if (vkWaitForFences(dev.device, 1, &fence, VK_TRUE, 3000000000ull) != VK_SUCCESS) return fail("timed out");
    uint64_t t[4 * kRounds] = {};
    if (vkGetQueryPoolResults(dev.device, qp, 0, 4 * kRounds, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return fail("timestamps");
    double best[2] = {0, 0};
    for (int r = 0; r < kRounds; r++)
        for (int dir = 0; dir < 2; dir++) {
            const uint64_t a = t[4 * r + 2 * dir], b = t[4 * r + 2 * dir + 1];
            if (b <= a) continue;
            const double ns = (double)(b - a) * (double)dev.props.limits.timestampPeriod;
            best[dir] = std::max(best[dir], (double)kBytes / ns);   // (bytes a ns = GB/s)
        }
    done();
    if (best[0] <= 0 || best[1] <= 0) {
        logf("vk: PCIe link not measured (no timing): taken as fast");
        return;
    }
    link_h2d_gbps = best[0], link_d2h_gbps = best[1];
    const double line = getenv("RX_VK_SLOW_LINK_GBPS") ? atof(getenv("RX_VK_SLOW_LINK_GBPS")) : 9.0;
    link_slow = link_d2h_gbps < line;
    logf("vk: PCIe link measured: %.1f GB/s to VRAM, %.1f GB/s from VRAM: %s (RX_VK_SLOW_LINK_GBPS=%.1f; RX_VK_LINK_PROBE=0: not measured)",
         link_h2d_gbps, link_d2h_gbps, link_slow ? "slow" : "fast", line);
}

bool memory_init() {
    if (!dev.external_memory_host) {
        logf("vk: no VK_EXT_external_memory_host: the guest memory cannot be imported (needed for now)");
        return false;
    }
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    VkPhysicalDeviceVulkan11Properties p11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
    VkPhysicalDeviceVulkan13Properties p13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
    hp.pNext = &p11;
    p11.pNext = &p13;
    p2.pNext = &hp;
    vkGetPhysicalDeviceProperties2(dev.physical, &p2);
    align = std::max<uint64_t>(hp.minImportedHostPointerAlignment, 4096);
    max_import_size = std::min(p11.maxMemoryAllocationSize, p13.maxBufferSize);
    logf("vk: guest memory imported in place (alignment %llu)", (unsigned long long)align);
    link_probe();
    return true;
}

/// Refresh the guest's pool table (no Vulkan work: pools are imported as they are used)
void memory_sync() {
    static std::mutex sync_mu;   // (called from every thread that touches memory)
    std::lock_guard<std::mutex> sync_lk(sync_mu);
    const uint32_t g = host->maps_generation();
    if (g == generation) return;
    generation = g;
    static thread_local std::vector<std::array<uint64_t, 2>> list(8192);
    const int n = host->gpu_pools(reinterpret_cast<uint64_t(*)[2]>(list.data()), (int)list.size());
    std::vector<GuestPool> next;
    next.reserve(n > 0 ? (size_t)n : 0);
    for (int i = 0; i < n; i++) {
        if (!list[i][1]) continue;
        GuestPool p;
        p.lo = list[i][0] & ~(align - 1);
        p.hi = (list[i][0] + list[i][1] + align - 1) & ~(align - 1);
        next.push_back(p);
    }
    std::sort(next.begin(), next.end(), [](const GuestPool& a, const GuestPool& b) { return a.lo < b.lo; });
    std::lock_guard lk(pools_mu);
    guest_pools.swap(next);
    guest_pools_gen.fetch_add(1, std::memory_order_relaxed);
    last_pool = nullptr;
    std::fill(std::begin(pool_cache), std::end(pool_cache), nullptr);
    static int logged;
    if (logged++ < 8) logf("vk: %zu pools mapped", guest_pools.size());
}

// ---- page write generations ----
// Two levels over the guest's 512 GB (2^27 pages of 4 KB): chunks of 64K page generations made when a page of the
// chunk is first stamped, and the newest generation of each 2 MB region (512 pages), which lets a check skip a big
// texture's clean regions without looking at their pages. 0: never written.
namespace {
constexpr uint64_t kPageShift = 12, kChunkPages = 1u << 16, kRegionPages = 512;
constexpr uint64_t kPages = 1ull << 27;
std::vector<std::unique_ptr<uint32_t[]>> gen_chunks(kPages / kChunkPages);
std::vector<uint32_t> region_gen(kPages / kRegionPages);
// (and the generation every page of a region was written at, at least: a large stamp (a storage buffer a dispatch may
// write, hundreds of MB) marks whole regions, not 512 pages each; it took dispatches 8-150 ms)
std::vector<uint32_t> region_full(kPages / kRegionPages);
inline uint32_t load_u32(uint32_t& x) {
    return std::atomic_ref<uint32_t>(x).load(std::memory_order_acquire);
}
inline void store_u32(uint32_t& x, uint32_t v) {
    std::atomic_ref<uint32_t>(x).store(v, std::memory_order_release);
}
inline uint32_t page_gen(uint64_t p) {
    const auto& c = gen_chunks[p / kChunkPages];
    return std::max(c ? load_u32(c[p % kChunkPages]) : 0u, load_u32(region_full[p / kRegionPages]));
}
uint32_t gen_now = 1;
// (DECOUPLE) the newest generation taken for the CPU's writes (a collection, a capture's take, the lazy write-back's flush stamps): a
// submission ended after its handoff (RX_VK_SUB_OVERLAP) is current as of gen_now, its own GPU writes stamped meanwhile included,
// unless one of these came between (see end_submission_impl)
uint32_t gen_cpu_last = 0;
uint64_t pages_collected = 0;
// (ported from Longshot 95475b67, #1083) memory_collect_written takes every page's write mark, then marks the pages in the captured
// ranges again for the next capture. A submit's capture made on the game's thread in between (capture_make's scan) found those
// pages unmarked and left them out, and the work it was taken for read an older capture's copy of them: Kokiri Forest's ground
// mist gone for a frame. The collection holds collect_mu over the window and the capture's scan takes it: a capture that comes
// then waits for the collection. Lock order: collect_mu, then cap_ranges_mu (capture_ranges_merged), cap_excl_mu and the host's map
// lock (collect_written's ranges, gpu_ptr). capture_make takes collect_mu with none of those held, and nothing is taken under it
// but the copy helpers' parts of the scan (they take no lock of ours). The precopy thread's scans are not held: they only take
// marks earlier, and a page they miss in the window is still marked for the capture
std::mutex collect_mu;

// (TICK-036, RX_VK_LOG_INHERIT=<hex guest address>: that page's stamps and the retired mirrors a new mirror takes over it)
uint64_t inherit_watch_page() {
    static const uint64_t v = getenv("RX_VK_LOG_INHERIT") ? strtoull(getenv("RX_VK_LOG_INHERIT"), nullptr, 16) >> kPageShift : ~0ull;
    return v;
}
void stamp_page(uint64_t p, uint32_t g) {
    if (p >= kPages) return;
    if (p == inherit_watch_page()) logf("vk: inherit watch: page %#llx stamped, gen %u", (unsigned long long)(p << kPageShift), g);
    auto& c = gen_chunks[p / kChunkPages];
    if (!c) {
        c.reset(new uint32_t[kChunkPages]);
        std::fill(c.get(), c.get() + kChunkPages, 0u);
    }
    store_u32(c[p % kChunkPages], g);
    region_gen[p / kRegionPages] = g;
}
} // namespace

namespace { void cap_view_bump(); }   // (defined with cap_view_gen below, in this file's anonymous namespace)
namespace { int cap_only_gpu(); bool cap_excl_hit(uint64_t lo, uint64_t hi); void cap_born_take(std::vector<std::pair<uint64_t, uint64_t>>& out); }   // (RX_VK_CAP_ONLY_GPU: below)
// (DEGRADE4, RX_VK_MEM_DIAG=1, log only: timers and counts inside the memory work of a submit, a line every 600; defined below)
namespace {
bool mem_diag_on();
size_t nvn_pool_count();
extern std::atomic<int64_t> dg_wb_pools, dg_wb_runs;
extern std::atomic<int64_t> dg_excl_copies, dg_excl_copy_ns, dg_excl_copy_entries;
extern std::atomic<int64_t> dg_cr_calls, dg_cr_ns, dg_ref_runs, dg_ref_ns, dg_ref_pools, dg_reb_runs, dg_reb_ns, dg_reb_rec_ns, dg_reb_merge_ns,
    dg_reb_clip_ns, dg_reb_rec_n, dg_reb_gpu_n, dg_reb_imp_n, dg_reb_out_n;
extern std::atomic<int64_t> dg_ver_expire, dg_ver_all, dg_ver_poolcap, dg_ver_tex, dg_ver_born, dg_ver_pub, dg_pub_same, dg_born_covered, dg_fin, dg_made;   // (DEGRADE5: what moves cap_ranges_ver)
extern bool dg_refresh_ran;
void mem_diag_report(double born_ms, double take_ms, double owned_ms, double loop_ms, double bump_ms, double free_ms, int64_t calls,
                     int64_t with_pages, int64_t pages, int64_t excl_skipped, int64_t in_capture, int64_t stamped, int64_t owned_sum);
}
// (RX_VK_CAP_ONLY_GPU's report of a read into a left-out range: the back end's record of the game's pool at g, below)
bool nvn_pool_record_at(uint64_t g, uint64_t* lo, uint64_t* hi, uint32_t* flags, uint64_t* made_ns);
// (RX_VK_CAP_ONLY_GPU: every pool the back end has a record of, page-aligned, appended to out; below)
void nvn_pool_record_ranges(std::vector<std::pair<uint64_t, uint64_t>>& out);
// (DEGRADE5: records of finalized pools whose last submission is replayed leave the list: true when some did; below)
bool nvn_records_expire();
void nvn_rec_counts(int64_t* fin, int64_t* drop, int64_t* rev, int64_t* use);
void nvn_record_finalized(uint64_t gpu, uint64_t size);
void cap_dead_touch(uint64_t g);
bool cap_records_drop();
bool cap_dead_diag();
void cap_dead_note(uint64_t g, uint64_t n, bool written);
const std::vector<std::pair<uint64_t, uint64_t>>& capture_ranges_merged();
bool collect_gaps_on() {   // (REFONTE: memory_collect_written reads only the marks outside the captures' ranges; RX_VK_COLLECT_GAPS=0: all of them, as before)
    // (on by default since 1 Dec 2026, the owner's rule: work removed counts even where the frame rate does not show it. Exact by
    // construction; measured: 0 pages a call against ~1,440 on the 5070 and ~90 on the 3050, memory sync 0.49 -> 0.27 ms a frame
    // on the 5070, submit 13.41 -> 13.21 ms on the 3050; pictures right in the Market and Kokiri Forest)
    static const bool v = !getenv("RX_VK_COLLECT_GAPS") || atoi(getenv("RX_VK_COLLECT_GAPS")) != 0;
    return v;
}
/// (REFONTE, RX_VK_COLLECT_GAPS) memory_collect_written's read of the marks outside the captures' ranges (its comment there); false: not
/// made (the switch off, a host without the ranges, no capture yet), the caller reads them all. Called with collect_mu held
/// (REFONTE, RECRUN4) the ranges of the GPU's reach outside the captures' ranges, as a flat list of {lo, hi}, for the collection's
/// thread (made again when the mappings or the captures' ranges change); null when not to be had (the switch off, a host without the
/// ranges, no capture yet). One list for the take (collect_by_gaps) and the peek (collect_peek_clean)
const std::vector<uint64_t>* collect_gaps_list(uint64_t* all_bytes_out, uint64_t* gap_bytes_out) {
    if (collect_gaps_on() && host->gpu_ranges_exact && host->collect_written_in && host->maps_generation) {
        const auto& owned0 = capture_ranges_merged();
        if (!owned0.empty()) {
            static thread_local std::vector<uint64_t>* all = nullptr;
            static thread_local std::vector<uint64_t>* gaps = nullptr;
            static thread_local uint64_t key = 0, all_bytes = 0, gap_bytes = 0;
            static thread_local bool usable = false;
            if (!all) all = new std::vector<uint64_t>(2 * 16384), gaps = new std::vector<uint64_t>();
            uint64_t h = 1469598103934665603ull ^ host->maps_generation();
            for (const auto& [lo, hi] : owned0) h = (h ^ lo) * 1099511628211ull, h = (h ^ hi) * 1099511628211ull;
            if (h != key || gaps->empty()) {
                key = h, usable = false, all_bytes = gap_bytes = 0;
                gaps->clear();
                const int m = host->gpu_ranges_exact(reinterpret_cast<uint64_t(*)[2]>(all->data()), (int)(all->size() / 2));
                if (m >= 0) {
                    size_t k = 0;
                    for (int i = 0; i < m; i++) {
                        uint64_t lo = (*all)[2 * i];
                        const uint64_t hi = (*all)[2 * i + 1];
                        all_bytes += hi - lo;
                        while (k < owned0.size() && owned0[k].second <= lo) k++;
                        for (size_t q = k; lo < hi; q++) {
                            // (the captures' ranges are byte ranges: a page they cover only in part stays in the gaps, whole)
                            const uint64_t olo = q < owned0.size() ? std::max(lo, (uint64_t)((owned0[q].first + 4095) & ~4095ull)) : hi;
                            const uint64_t ohi = q < owned0.size() ? owned0[q].second & ~4095ull : hi;
                            const uint64_t cut = std::min(olo, hi);
                            if (cut > lo) gaps->push_back(lo), gaps->push_back(cut), gap_bytes += cut - lo;
                            if (q >= owned0.size() || olo >= hi) break;
                            lo = std::max(lo, std::max(ohi, cut));
                        }
                    }
                    usable = true;
                    if (gaps->empty()) gaps->push_back(0), gaps->push_back(0);   // (nothing outside the captures: an empty range)
                }
            }
            if (usable) {
                *all_bytes_out = all_bytes, *gap_bytes_out = gap_bytes;
                return gaps;
            }
        }
    }
    return nullptr;
}
bool collect_peek_on() {   // (RECRUN4: RX_VK_COLLECT_PEEK=0: the collection always takes collect_mu, as before)
    static const bool v = !getenv("RX_VK_COLLECT_PEEK") || atoi(getenv("RX_VK_COLLECT_PEEK")) != 0;
    return v;
}
/// (RECRUN4, RX_VK_COLLECT_PEEK) true when no write mark is set in the ranges the collection reads (the same gaps as collect_by_gaps):
/// read only, outside collect_mu. A collection that takes nothing is the same with or without its lock: it clears no mark, stamps no
/// page and has none to mark again, so there is no window for a capture to fall into (collect_mu's comment); the marks it would
/// have taken are set after this read and are the next collection's, as a write after a take always was. false: not told (take as before)
bool collect_peek_clean() {
    if (!collect_peek_on() || !host->collect_peek_in) return false;
    uint64_t all_bytes = 0, gap_bytes = 0;
    const std::vector<uint64_t>* gaps = collect_gaps_list(&all_bytes, &gap_bytes);
    if (!gaps) return false;
    const bool clean = host->collect_peek_in(reinterpret_cast<const uint64_t(*)[2]>(gaps->data()), (int)(gaps->size() / 2)) == 0;
    static std::atomic<int64_t> st_calls{0}, st_clean{0};
    st_clean.fetch_add(clean, std::memory_order_relaxed);
    if (st_calls.fetch_add(1, std::memory_order_relaxed) % 6000 == 5999)
        logf("vk: collection peek (RX_VK_COLLECT_PEEK): %lld of 6000 collections found no mark outside the captures' ranges and took no lock",
             (long long)st_clean.exchange(0, std::memory_order_relaxed));
    return clean;
}
bool collect_by_gaps(uint32_t** pages_out, int64_t* n_out) {
    uint64_t all_bytes = 0, gap_bytes = 0;
    const std::vector<uint64_t>* gaps = collect_gaps_list(&all_bytes, &gap_bytes);
    if (!gaps) return false;
    *n_out = host->collect_written_in(reinterpret_cast<const uint64_t(*)[2]>(gaps->data()), (int)(gaps->size() / 2), pages_out);
    static std::atomic<int64_t> st_calls{0}, st_pages{0};
    st_pages.fetch_add(*n_out > 0 ? *n_out : 0, std::memory_order_relaxed);
    if (st_calls.fetch_add(1, std::memory_order_relaxed) % 6000 == 5999)
        logf("vk: collection by gaps (RX_VK_COLLECT_GAPS): the marks read are of %llu MB in %zu ranges outside the captures' ranges, of %llu MB "
             "the GPU can reach; %.1f pages a call over 6000 calls",
             (unsigned long long)(gap_bytes >> 20), gaps->size() / 2, (unsigned long long)(all_bytes >> 20),
             st_pages.exchange(0, std::memory_order_relaxed) / 6000.0);
    return true;
}
void memory_collect_written() {
    // (DEGRADE4, RX_VK_MEM_DIAG=1: log only, the parts of this call timed and counted; about 8 clock reads a call, ~0.3 us)
    const bool dg = mem_diag_on();
    using DgClock = std::chrono::steady_clock;
    static double dg_born = 0, dg_take = 0, dg_owned = 0, dg_loop = 0, dg_bump = 0, dg_free = 0;
    static int64_t dg_calls = 0, dg_with = 0, dg_pages = 0, dg_skip = 0, dg_incap = 0, dg_stamped = 0, dg_owned_n = 0;
    const auto dms = [](DgClock::time_point a, DgClock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    DgClock::time_point t0{}, t1{}, t2{}, t3{}, t4{}, t5{};
    if (dg) t0 = DgClock::now();
    if (cap_only_gpu() == 1) {   // (pools made since: their pages' earlier writes were dropped as heap memory's, see below)
        static thread_local std::vector<std::pair<uint64_t, uint64_t>> born;
        cap_born_take(born);
        for (const auto& [lo, hi] : born) memory_stamp(lo, hi - lo);
        born.clear();
    }
    if (dg) t1 = DgClock::now();
    uint32_t* pages = nullptr;
    int64_t n = 0;
    // (RECRUN4, RX_VK_COLLECT_PEEK) nothing marked outside the captures' ranges: nothing to take, so no window and no lock (collect_peek_clean)
    const bool peeked_clean = collect_peek_clean();
    if (peeked_clean && dg) t2 = DgClock::now();
    if (!peeked_clean) {   // (from taking the marks to marking the captured pages again: no capture scans in between, collect_mu)
        std::lock_guard lk(collect_mu);
        // (REFONTE, 1 Dec 2026; RX_VK_COLLECT_GAPS=0: off) The host's collection reads the marks of every
        // range the GPU can reach, made one when less than 16 MB apart (4.8 GB of pools in the Market: 1.2 M mark bytes read at each
        // submit for about 90 pages, 0.063 of the collection's 0.07 ms on an i5-10400F, RX_VK_MEM_DIAG). A page of the captures'
        // ranges found marked here is only marked again for the next capture (the loop below), so those ranges' marks need not be
        // read at all: here the marks of the GPU's ranges OUTSIDE the captures' ranges are read, and a captured range's marks stay
        // as they are for its next capture. The gaps are made again when the mappings or the captures' ranges change. A page of a
        // captured range that still comes out (the ranges moved between the two reads) is marked again by the loop, as before
        const bool by_gaps = collect_by_gaps(&pages, &n);
        if (!by_gaps) n = host->collect_written(&pages);
        if (dg) t2 = DgClock::now();
        if (n > 0) {
            const uint32_t g = ++gen_now;
            gen_cpu_last = g;
            // (the captured ranges once a call: a lock, a pool-list refresh and three searches for every dirty page cost the
            // replay thousands of lock cycles a submit, the cost that retired gpu_pages' lock below)
            const auto& owned = capture_ranges_merged();
            if (dg) t3 = DgClock::now(), dg_owned_n += (int64_t)owned.size();
            const auto in_capture = [&owned](uint64_t guest) {
                auto it = std::upper_bound(owned.begin(), owned.end(), std::make_pair(guest, ~uint64_t(0)));
                return it != owned.begin() && guest < std::prev(it)->second;
            };
            const bool only_gpu = cap_only_gpu() == 1;
            for (int64_t i = 0; i < n; i++) {
                const uint64_t guest = (uint64_t)pages[i] << kPageShift;
                // (RX_VK_CAP_ONLY_GPU=1: heap memory between the pools of an imported chunk, which no GPU address reaches: not
                // stamped, so no mirror sync copies it either)
                if (only_gpu && cap_excl_hit(guest, guest + 4096)) { dg_skip++; continue; }
                if (!owned.empty() && in_capture(guest)) {   // (written after its submit's capture: the next capture takes it, as it is then)
                    uint64_t avail = 0;
                    if (const uint8_t* q = host->gpu_ptr(guest, &avail)) host->mark_written(q, 4096);
                    dg_incap++;
                    continue;
                }
                stamp_page(pages[i], g);
                dg_stamped++;
            }
            dg_pages += n;
            if (dg) t4 = DgClock::now();
        }
    }
    if (n > 0) {
        pages_collected += (uint64_t)n;
        cap_view_bump();
    }
    if (dg) t5 = DgClock::now();
    if (pages) host->free_pages(pages);
    if (dg) {
        const auto t6 = DgClock::now();
        dg_born += dms(t0, t1), dg_take += dms(t1, t2), dg_free += dms(t5, t6);
        if (n > 0) dg_owned += dms(t2, t3), dg_loop += dms(t3, t4), dg_bump += dms(t4, t5), dg_with++;
        if (++dg_calls % 600 == 0) {
            mem_diag_report(dg_born, dg_take, dg_owned, dg_loop, dg_bump, dg_free, 600, dg_with, dg_pages, dg_skip, dg_incap, dg_stamped, dg_owned_n);
            dg_born = dg_take = dg_owned = dg_loop = dg_bump = dg_free = 0;
            dg_with = dg_pages = dg_skip = dg_incap = dg_stamped = dg_owned_n = 0;
        }
    }
}
uint32_t memory_generation() {
    return gen_now;
}
bool memory_written_since(uint64_t guest, uint64_t size, uint32_t gen) {
    if (!size) return false;
    const uint64_t p0 = guest >> kPageShift, p1 = std::min((guest + size - 1) >> kPageShift, kPages - 1);
    for (uint64_t r = p0 / kRegionPages; r <= p1 / kRegionPages; r++) {
        if (region_gen[r] <= gen) continue;
        if (load_u32(region_full[r]) > gen) return true;
        const uint64_t a = std::max(p0, r * kRegionPages), b = std::min(p1, r * kRegionPages + kRegionPages - 1);
        for (uint64_t p = a; p <= b; p++)
            if (page_gen(p) > gen) return true;
    }
    return false;
}
void memory_written_runs(uint64_t guest, uint64_t size, uint32_t gen, std::vector<std::pair<uint64_t, uint64_t>>& out) {
    if (!size) return;
    const uint64_t p0 = guest >> kPageShift, p1 = std::min((guest + size - 1) >> kPageShift, kPages - 1);
    for (uint64_t r = p0 / kRegionPages; r <= p1 / kRegionPages; r++) {
        if (region_gen[r] <= gen) continue;
        const uint64_t a = std::max(p0, r * kRegionPages), b = std::min(p1, r * kRegionPages + kRegionPages - 1);
        for (uint64_t p = a; p <= b; p++) {
            if (page_gen(p) <= gen) continue;
            const uint64_t lo = std::max(p << kPageShift, guest) - guest;
            const uint64_t hi = std::min((p + 1) << kPageShift, guest + size) - guest;
            if (!out.empty() && out.back().second == lo) out.back().second = hi;
            else out.push_back({lo, hi});
        }
    }
}
void memory_drop_shadow(uint64_t guest, uint64_t size);
// (a GPU write: RX_VK_GPU_PAGES=1 notes the pages, and the mirror syncs that copy the CPU's version of one over the
// mirror are counted (the GPU's bytes in that page replaced by what guest memory or a capture held: a page the CPU
// and the GPU both write). ~1M a race, no effect seen; off by default: its lock on every dirty page cost the replay)
std::mutex gpu_pages_mu;
std::unordered_map<uint32_t, uint32_t> gpu_pages;   // page -> the generation of the GPU's last write
int64_t st_sync_gpu_pages, st_sync_gpu_live;
bool gpu_pages_on() {
    static const bool v = getenv("RX_VK_GPU_PAGES") != nullptr;
    return v;
}
void memory_stamp_gpu(uint64_t guest, uint64_t size) {
    if (!size) return;
    diff_gpu_wrote(guest, size);
    memory_stamp(guest, size);
    if (!gpu_pages_on()) return;
    std::lock_guard lk(gpu_pages_mu);
    const uint64_t p0 = guest >> kPageShift, p1 = (guest + size - 1) >> kPageShift;
    if (p1 - p0 > 4096) return;   // (big copies: not tracked)
    for (uint64_t p = p0; p <= p1; p++) gpu_pages[(uint32_t)p] = gen_now;
    if (gpu_pages.size() > 2000000) gpu_pages.clear();
}
bool gpu_page(uint64_t page) {
    if (!gpu_pages_on()) return false;
    std::lock_guard lk(gpu_pages_mu);
    return gpu_pages.count((uint32_t)page) != 0;
}

// (RX_VK_PROTECT_BARE=1, an experiment for the one-frame foliage flicker and the floating trees) The ranges a shader writes
// through a table pointer (vk_draw.cpp: a bare entry, only its first 64 bytes marked written) are GPU-written pages the
// mirror syncs know nothing of: a CPU write anywhere on such a page copied the CPU's whole page over the GPU's records
// (NX2navi found the same: "trees drawn from records lost that way stretched into columns reaching the sky", and culled
// foliage drew garbage for a frame). Pages noted here keep the GPU's version when the CPU also wrote them since the
// pool's last sync. Nothing is copied back to guest memory (that overwrote the CPU's own data beside them once).
std::mutex prot_mu;
std::unordered_map<uint32_t, uint32_t> prot_pages;   // page -> gen_now when a shader last wrote through it
std::atomic<int64_t> st_prot_kept{0};
bool protect_bare_on() {
    static const bool v = getenv("RX_VK_PROTECT_BARE") && getenv("RX_VK_PROTECT_BARE")[0] == '1';
    return v;
}
bool prot_page_since(uint64_t page, uint32_t synced) {
    std::lock_guard lk(prot_mu);
    const auto it = prot_pages.find((uint32_t)page);
    return it != prot_pages.end() && it->second >= synced;
}
void memory_protect_gpu(uint64_t guest, uint64_t size) {
    diff_gpu_wrote(guest, size);   // (TICK-048: a bare entry's guessed range)
    if (!size || !protect_bare_on()) return;
    const uint64_t p0 = guest >> kPageShift, p1 = (guest + size - 1) >> kPageShift;
    if (p1 - p0 > 16384) return;   // (64 MB at most: a guess past that is not the GPU's records)
    std::lock_guard lk(prot_mu);
    for (uint64_t p = p0; p <= p1; p++) prot_pages[(uint32_t)p] = gen_now;
    if (prot_pages.size() > 4000000) prot_pages.clear();
}

void memory_stamp(uint64_t guest, uint64_t size) {
    if (!size) return;
    {   // (RX_VK_LOG_STAMP=<lo>:<hi> (hex guest addresses): the stamps there, 300 lines, with their callers)
        static const std::pair<uint64_t, uint64_t> range = [] {
            unsigned long long a = 0, b = 0;
            if (const char* e = getenv("RX_VK_LOG_STAMP")) sscanf(e, "%llx:%llx", &a, &b);
            return std::pair<uint64_t, uint64_t>{a, b};
        }();
        static int logged;
        if (range.second && guest < range.second && guest + size > range.first && logged++ < 300)
            logf("vk: stamp %#llx +%#llx (gen %u) from %p", (unsigned long long)guest, (unsigned long long)size, gen_now + 1,
                 __builtin_return_address(0));
    }
    memory_drop_shadow(guest, size);   // (a write the capture did not take: guest memory is newer than its copy)
    const uint32_t g = ++gen_now;
    const uint64_t p0 = guest >> kPageShift, p1 = std::min((guest + size - 1) >> kPageShift, kPages - 1);
    for (uint64_t p = p0; p <= p1;) {
        if (p % kRegionPages == 0 && p + kRegionPages - 1 <= p1) {   // (a whole region)
            if (inherit_watch_page() / kRegionPages == p / kRegionPages)
                logf("vk: inherit watch: region of page %#llx stamped whole, gen %u", (unsigned long long)(inherit_watch_page() << kPageShift), g);
            store_u32(region_full[p / kRegionPages], g);
            region_gen[p / kRegionPages] = g;
            p += kRegionPages;
            continue;
        }
        stamp_page(p++, g);
    }
    cap_view_bump();   // (a replay read's cached page is this generation's answer, not the one from before the write)
}
uint64_t memory_pages_collected() {
    return pages_collected;
}

// ---- submit-time capture ----
// MKW writes some of a frame's data in place right after its submit (the console's GPU has read it by then). The
// replay records a submit later, and the mirrors were filled from guest memory as it was then: a frame's terrain
// tiles read the next one's constants and flashed as walls. The pages are now copied as they are at the submit.
namespace {
struct Capture {
    std::vector<uint32_t> pages;     // (written since the last submit)
    std::vector<uint32_t> copied;    // (those copied, in order)
    std::vector<uint32_t> slots;     // (and where each is in the buffer: 4 KB a slot, the page's index in pages)
    // (copied by the submitting thread straight into the buffer the GPU copies the mirrors' pages from, in cached host
    // memory: the replay's own copy of them into one was ~0.6 ms a submit once the game's small pools were captured)
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    uint64_t bsize = 0;
    size_t nbytes = 0;
    std::vector<uint32_t> deferred;   // (TICK-017: pages left to the GPU's copy from guest memory, capture_make)
    std::vector<uint32_t> late;      // (indices into pages: copied again by the replay once late_value is done)
    uint64_t late_value = 0;
    // (TICK-060, RX_VK_CAPTURE_HASH) the chunk hashes of each slot's bytes, made by the copy itself (16 a slot), and which slots have
    // them (0: none, the mirror sync hashes the slot as before)
    std::vector<uint64_t> hashes;
    std::vector<uint8_t> hok;
    // (sprint 5, RX_VK_CAPTURE_GRAN) slot i's written granules, bit k = its k-th 512 bytes hold the page's (0xff: all of it);
    // empty: every slot whole
    std::vector<uint8_t> gmask;
};
std::mutex cap_mu;
// (stream R3, RX_VK_FRAMES_IN_FLIGHT) the captures in the order the CPU made them: a submit's, and a CPU event signal's (`sig`: the
// event and its value, a capture only where a queue is stopped at a wait the signal meets). The replay takes them from the front
// in this order, whichever thread it runs on, so a signal's capture holds the writes up to the signal and no later ones
struct CapItem {
    std::unique_ptr<Capture> c;
    bool sig = false;
    uint64_t gpu = 0;
    uint32_t value = 0;
};
std::deque<CapItem> captures;
std::atomic<int> signals_queued{0};   // (the signal items in `captures`, for the replay's quick look)
std::vector<std::unique_ptr<Capture>> spare;   // (taken ones, their buffers kept)
// ---- the captures' pages, for the mirror syncs ----
// A capture takes the pages written since the last submit; a pool its submission does not bind is synced at a later
// one, whose capture does not have those pages: copied from guest memory as it was at that replay, by when MKW had
// rewritten them for a later frame (it writes several submits ahead of the replay), a frame's objects drew with
// another one's transforms and instance data (the one-frame flashes). Each page a capture took is in a table by page:
// the capture (the generation its take stamped the pages with) and the page's slot in that capture's buffer. The
// entry holds while the page's generation is still that one (a later capture re-takes the page, a write the captures
// did not take (memory_stamp) makes guest memory newer) and the capture's buffer is kept (the last kKeep captures, and
// until the work that copies from it is done); a sync copies a dirty page from there, else from guest memory.
// (A flat table and generations: the hash maps' node allocations took ~0.7 ms a submit, the replay's.)
// (RX_VK_SYNC_LIVE=1: dirty pages not in their submission's capture read from guest memory, as before)
struct CapEntry { uint32_t gen, slot; };
constexpr uint64_t kCapChunkPages = 1u << 16;   // (a chunk of the table: 256 MB of guest memory, made when first used)
// (TICK-053) the slot's top bit: a late page (a write-back still on the GPU when the capture copied it) merged at its sync,
// see "the late pages merged" below; cap_entry gives the slot without it, cap_entry_late the bit
constexpr uint32_t kCapLateBit = 0x80000000u;   // (a slot is an index into a capture's pages: under 65536)
std::vector<std::unique_ptr<CapEntry[]>> cap_table;
inline CapEntry cap_entry(uint64_t page) {
    const uint64_t c = page / kCapChunkPages;
    if (c >= cap_table.size() || !cap_table[c]) return {0, 0};
    CapEntry e = cap_table[c][page % kCapChunkPages];
    e.slot &= ~kCapLateBit;
    return e;
}
inline bool cap_entry_late(uint64_t page) {
    const uint64_t c = page / kCapChunkPages;
    if (c >= cap_table.size() || !cap_table[c]) return false;
    return (cap_table[c][page % kCapChunkPages].slot & kCapLateBit) != 0;
}
// (stream SUB1, piece 9 of recording-state.md) The capture view of a submission. A capture replaces a page's entry; a worker still recording
// the submission before reads "guest memory as it was at the submission": the entry its capture left, which the next capture has just
// replaced. cap_prev keeps that one entry a page (the entry the newest capture replaced, whatever its validity then), made only
// where a recording may begin beside the workers of the one before (RX_VK_SUB_OVERLAP) or the check runs; a worker whose limit (the newest
// capture its group saw at its begin, tl_cap_limit) is below the entry reads the previous one, or guest memory where there is none.
// A page taken by two captures past a worker's limit has lost its entry: Stage B joins a submission before the capture after the next
// (DECOUPLE, RX_VK_CAP_DEPTH=<1..4>, default 1: as SUB1) the replaced entries are kept that many deep, newest first (cap_view.h): with the
// segments of several submissions recording at once a page may be taken by more than one capture past a worker's limit
bool cap_prev_on();
unsigned cap_depth() {
    static const unsigned v = cap_view::parse_depth(getenv("RX_VK_CAP_DEPTH"));
    return v;
}
std::vector<std::unique_ptr<cap_view::Entry[]>> cap_prev;   // (cap_depth() entries a page)
inline void cap_prev_chunk(uint64_t c) {
    if (c >= cap_prev.size()) cap_prev.resize(c + 1);
    if (!cap_prev[c]) cap_prev[c].reset(new cap_view::Entry[kCapChunkPages * cap_depth()]());
}
/// The page's entry is about to be replaced: it joins the page's history (cap_prev_chunk(page / kCapChunkPages) made)
inline void cap_prev_push(uint64_t page) {
    const CapEntry was = cap_table[page / kCapChunkPages][page % kCapChunkPages];
    cap_view::push(&cap_prev[page / kCapChunkPages][(page % kCapChunkPages) * cap_depth()], cap_depth(), cap_view::Entry{was.gen, was.slot});
}
inline void cap_entry_set(uint64_t page, CapEntry e) {
    const uint64_t c = page / kCapChunkPages;
    if (c >= cap_table.size()) cap_table.resize(c + 1);
    if (!cap_table[c]) {
        cap_table[c].reset(new CapEntry[kCapChunkPages]);
        std::memset(cap_table[c].get(), 0, kCapChunkPages * sizeof(CapEntry));
    }
    if (cap_prev_on()) {
        cap_prev_chunk(c);
        cap_prev_push(page);
    }
    cap_table[c][page % kCapChunkPages] = e;
}
/// The page's entry as the submission the calling thread records saw it: the newest, or (a worker whose limit is below it) the one before
/// it, or none. *old: the entry is the one before, whose validity is not the page's current generation's (it was valid when it was replaced)
inline CapEntry cap_entry_view(uint64_t page, bool* old) {
    *old = false;
    const CapEntry e = cap_entry(page);
    if (!tl_rec_set) return e;
    if (rec_check_on()) st_sub_cap_reads.fetch_add(1, std::memory_order_relaxed);
    if (!tl_cap_limit || e.gen <= tl_cap_limit) return e;
    if (rec_check_on()) st_sub_cap_newer.fetch_add(1, std::memory_order_relaxed);
    const uint64_t c = page / kCapChunkPages;
    if (c >= cap_prev.size() || !cap_prev[c]) return {0, 0};
    bool lost = false;
    const cap_view::Entry p = cap_view::pick(cap_view::Entry{e.gen, e.slot}, &cap_prev[c][(page % kCapChunkPages) * cap_depth()], cap_depth(), tl_cap_limit, old, &lost);
    if (lost && rec_check_on()) st_sub_cap_lost.fetch_add(1, std::memory_order_relaxed);
    return {p.gen, p.slot & ~kCapLateBit};
}
// (each kept capture's copy on the GPU, by its generation)
struct CapHash { std::vector<uint64_t> h; std::vector<uint8_t> ok; };   // (TICK-060: a kept capture's slot hashes, see Capture)
struct CapBuf { uint64_t value; VkBuffer buffer; VmaAllocation alloc; uint64_t size; void* map; uint64_t last_use = 0;
                std::shared_ptr<CapHash> hash = {};
                std::shared_ptr<std::vector<uint8_t>> gmask = {};   // (sprint 5: see Capture::gmask; null: every slot whole)
                uint64_t used = 0; };   // (the bytes its capture filled, for RX_VK_RES_LOG)
// ---- (HeyListen, sprint 5) RX_VK_CAPTURE_GRAN=1, with a game built with A64_GRAN=1 (off): the capture by written granules ----
// A capture copied every page the game wrote since the last submit, whole: ~11,900 pages a frame at the Market (46 MB, at the
// memory bus's speed: 1.3-1.9 ms on the frame's loop), of which ~1 MB of words differs from their last copy. The lifted stores
// now mark the 512 bytes they write too (nx2/rtgen.py A64_MARK, host/hos_mem.c hos_gran_take), and a capture copies only the
// granules written, into the page's slot at their place: the rest of the slot is not the page's. What reads a slot follows:
// - a mirror sync copies the slot's granules only (the chunk mask TICK-048's diff already has);
// - a granule set holds what was written since the page's last capture THAT A SYNC COPIED: a pool synced later than the next
//   capture of the page would miss the first one's granules, so a capture adds the granules of the page's entry while no sync
//   has copied that entry (PageX::syn < the entry's generation), read from guest memory, where they are unchanged since (no
//   mark came). That is what the whole page gave, for those granules;
// - a read of guest memory as submitted takes the slot's granules over what guest memory holds; a page read that way is
//   captured whole from then on (PageX::full), as are the pages of a texture's storage (their shadow is a whole page), a page
//   whose mark came without granules (given back by the host), and every page when the chunk diff, the pre-copy or the
//   replay's own thread is on;
// - a late page's copies (the take's wait, the late fix) stay whole pages: more than the mask says is the page's, never less.
struct PageX { uint32_t syn; uint8_t gm; uint8_t full; uint16_t pad; };   // (the generation a sync copied it at; its entry's mask)
std::atomic<PageX*> pagex_chunks[(1ull << 27) / 65536];
inline PageX* pagex(uint64_t page, bool make) {
    if (page >= (1ull << 27)) return nullptr;
    std::atomic<PageX*>& c = pagex_chunks[page >> 16];
    PageX* p = c.load(std::memory_order_acquire);
    if (!p) {
        if (!make) return nullptr;
        PageX* n = (PageX*)calloc(65536, sizeof(PageX));
        if (c.compare_exchange_strong(p, n, std::memory_order_acq_rel)) p = n;
        else free(n);
    }
    return p + (page & 65535);
}
typedef void (*GranTakeFn)(const uint32_t*, int64_t, uint8_t*);
GranTakeFn gran_take_fn();
bool capture_gran_on();
std::atomic<int64_t> st_gran_pages{0}, st_gran_bytes{0}, st_gran_full{0}, st_gran_union{0}, st_gran_made_full{0};
inline uint32_t gran_chunk_mask(uint8_t m8) {   // (a granule is two of the diff's 256-byte chunks)
    uint32_t m = 0;
    for (int k = 0; k < 8; k++)
        if (m8 >> k & 1) m |= 3u << (2 * k);
    return m;
}
std::vector<std::shared_ptr<CapHash>> cap_hash_free;   // (pools_mu: retired captures' hash arrays, their capacity kept)
std::map<uint32_t, CapBuf> cap_bufs;
uint64_t cap_bytes = 0, cap_used = 0;   // (pools_mu: the kept buffers' sizes, and what their captures filled of them)
constexpr size_t kKeep = 24;
constexpr uint64_t kCapBytesMax = 768ull << 20;   // (and no more than this in them: loads capture hundreds of MB)
// (retired buffers, for the next captures: making and freeing a 5 MB buffer every submit cost the replay too)
struct FreeBuf { VkBuffer buffer; VmaAllocation alloc; void* map; uint64_t size; uint64_t at = 0; uint64_t ms = 0; };
std::vector<FreeBuf> cap_free;
uint64_t cur_cap_value = 0;   // (the submission being recorded: what its syncs' copies wait for)
uint32_t cur_cap_gen = 0;     // (its capture's generation)
bool sync_live() {
    static const bool v = getenv("RX_VK_SYNC_LIVE") != nullptr;
    return v;
}
std::mutex cap_free_mu;   // (the submitting threads take buffers from cap_free, the replay gives them back)
uint64_t cap_free_bytes = 0;   // (cap_free_mu)
// (the spare buffers: 12 and, on a card of 6 GB or less, 32 MB of them; RX_VK_CAP_SPARE_MB=<n>: that many, 0: as before.
// After a load the retired ones, 40-60 MB each, stayed as spares for good)
uint64_t cap_spare_max() {
    static const uint64_t v = [] {
        if (const char* e = getenv("RX_VK_CAP_SPARE_MB")) return e[0] && atoll(e) ? (uint64_t)atoll(e) << 20 : ~0ull;
        uint64_t used = 0, allowed = 0;
        return vram_usage(&used, &allowed) && allowed <= (6ull << 30) + (512ull << 20) ? 32ull << 20 : ~0ull;
    }();
    return v;
}
// (TICK-038, off by default) RX_VK_CAP_SPARE_AGE=<n>: a spare no capture took for n captures is freed. The 12 spares held 195-385 MB of
// host memory in the Market; with 600 they held 89-411 MB and the submits made 1.5-2x as many buffers (each on the game's thread):
// the spares are taken again, not left over from the load. 0 (default): kept, as before
uint64_t cap_gets = 0;   // (cap_free_mu: buffers asked for)
uint64_t cap_spare_age() {
    static const uint64_t v = getenv("RX_VK_CAP_SPARE_AGE") ? (uint64_t)atoll(getenv("RX_VK_CAP_SPARE_AGE")) : 0;
    return v;
}
uint64_t cap_spares_aged = 0;   // (cap_free_mu)
// (HeyListen, 2026-11-14) RX_VK_CAP_SPARE_SECS=<s> (20 by default; 0: kept, as before): a spare no capture took for that long is
// freed. The spares are what a load's captures left (40-64 MB each): after the scene had loaded, 10 of the 11 were never taken
// again (the fewest spares left after a take, RX_VK_RES_LOG), 276-400 MB of host-cached memory in the three scenes on the RTX
// 5070. Unlike RX_VK_CAP_SPARE_AGE (counted in takes, ~1000 a second: 600 freed spares the next frames took again) it is time:
// a spare left unused for 20 s is not part of the scene's steady need
uint64_t cap_spare_ms() {
    static const uint64_t v = (getenv("RX_VK_CAP_SPARE_SECS") ? (uint64_t)std::max(0, atoi(getenv("RX_VK_CAP_SPARE_SECS"))) : 20) * 1000;
    return v;
}
// (HeyListen, 2026-11-14) RX_VK_CAP_FIT=1 (default; 0: as before): a capture takes a spare at most twice its need's size class
// (cap_buf_size), else a buffer of its size is made; and a spare returned when 12 are kept takes the largest one's place if it is
// smaller. Best fit alone gave the load's 40-64 MB spares to captures of a few MB: 68-886 such takes per 600 frames on the RTX
// 5070, and the 25 kept buffers (each held for 24 captures, for the mirror syncs) were 283-309 MB of which their captures filled
// 150-171 MB
bool cap_fit() {
    static const bool v = !getenv("RX_VK_CAP_FIT") || atoi(getenv("RX_VK_CAP_FIT")) != 0;
    return v;
}
uint64_t cap_now_ms() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// (longshot 8f462db52, SadTransGirl; RX_VK_CAP_FREE_ASYNC, on; =0: as before) A capture buffer let go past the spares is destroyed on a
// thread of its own, not on the thread that retired it (the replay's take, holding pools_mu): freeing a 64-256 MB host-cached memory
// object is the driver unmapping and releasing every page of it. Only buffers the GPU is done with get here (a retire waits for that),
// and nothing else holds them; the memory goes back a moment later. At the process's exit (an atexit hook) what is queued is left.
// (Longshot's second half, RX_VK_LATE_STAMPS_AHEAD, needs its stamp blocks, which this fork's late fix does not have: not taken)
bool cap_free_async_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_CAP_FREE_ASYNC");
        const bool v = !e || atoi(e) != 0;
        if (!v) logf("vk: capture buffers past the spares destroyed on the replay's thread, as before (RX_VK_CAP_FREE_ASYNC=0)");
        return v;
    }();
    return on;
}
// (never destroyed: the thread waits on them for the life of the process)
struct CapGone {
    std::mutex mu;                  // (a leaf: the queue alone)
    std::condition_variable cv;
    std::vector<std::pair<VkBuffer, VmaAllocation>> queue;
    bool started = false;
    std::mutex destroying;          // (held while the thread destroys a batch: the exit hook waits for it)
    std::atomic<bool> exiting{false};
};
CapGone& cap_gone() {
    static CapGone* g = new CapGone;
    return *g;
}
void destroy_buffer_later(VkBuffer buffer, VmaAllocation alloc) {
    CapGone& g = cap_gone();
    {
        std::lock_guard lk(g.mu);
        g.queue.push_back({buffer, alloc});
        if (!g.started) {
            g.started = true;
            try {
                std::thread([] {
                    CapGone& g = cap_gone();
                    std::vector<std::pair<VkBuffer, VmaAllocation>> batch;
                    for (;;) {
                        {
                            std::unique_lock lk(g.mu);
                            g.cv.wait(lk, [&g] { return !g.queue.empty(); });
                            batch.swap(g.queue);
                        }
                        {
                            std::lock_guard dk(g.destroying);
                            for (const auto& [b, a] : batch)
                                if (!g.exiting.load()) destroy_buffer(b, a);
                        }
                        batch.clear();
                    }
                }).detach();
                // (registered after the renderer's own statics exist: it runs before they are destroyed)
                std::atexit([] {
                    CapGone& g = cap_gone();
                    g.exiting = true;
                    std::lock_guard dk(g.destroying);
                });
            } catch (...) {   // (no thread: destroyed here, as before)
                g.started = false;
                g.queue.pop_back();
                destroy_buffer(buffer, alloc);
                return;
            }
        }
    }
    g.cv.notify_one();
}
void cap_destroy(VkBuffer buffer, VmaAllocation alloc) {
    if (cap_free_async_on() && !cap_gone().exiting.load()) return destroy_buffer_later(buffer, alloc);
    destroy_buffer(buffer, alloc);
}
void cap_buf_free(VkBuffer buffer, VmaAllocation alloc, void* map, uint64_t size) {
    FreeBuf old[12];
    int n_old = 0;
    const uint64_t now = cap_now_ms();
    {
        std::lock_guard lk(cap_free_mu);
        if (const uint64_t ms = cap_spare_ms())
            for (size_t i = 0; i < cap_free.size();)
                if (now - cap_free[i].ms > ms && n_old < 12) {
                    old[n_old++] = cap_free[i];
                    cap_free_bytes -= cap_free[i].size;
                    cap_free.erase(cap_free.begin() + (ptrdiff_t)i);
                    cap_spares_aged++;
                } else {
                    i++;
                }
        if (const uint64_t age = cap_spare_age())
            for (size_t i = 0; i < cap_free.size();)
                if (cap_gets - cap_free[i].at > age && n_old < 12) {
                    old[n_old++] = cap_free[i];
                    cap_free_bytes -= cap_free[i].size;
                    cap_free.erase(cap_free.begin() + (ptrdiff_t)i);
                    cap_spares_aged++;
                } else {
                    i++;
                }
        // (RX_VK_CAP_FIT: a smaller one takes the place of the largest spare left untaken for 2 s. Not any largest: a castle walk's
        // ~50 MB capture a frame lost its spare to the small ones and made a buffer every frame, ~1000 in a run)
        if (cap_fit() && cap_free.size() >= 12 && size <= (64ull << 20)) {
            size_t big = cap_free.size();
            for (size_t i = 0; i < cap_free.size(); i++)
                if (now - cap_free[i].ms > 2000 && (big == cap_free.size() || cap_free[i].size > cap_free[big].size)) big = i;
            if (big < cap_free.size() && cap_free[big].size > size && n_old < 12) {
                old[n_old++] = cap_free[big];
                cap_free_bytes -= cap_free[big].size;
                cap_free.erase(cap_free.begin() + (ptrdiff_t)big);
            }
        }
        if (cap_free.size() < 12 && size <= (64ull << 20) && cap_free_bytes + size <= cap_spare_max()) {
            cap_free.push_back({buffer, alloc, map, size, cap_gets, now});
            cap_free_bytes += size;
            buffer = VK_NULL_HANDLE;
        }
    }
    if (buffer) cap_destroy(buffer, alloc);   // (after the spare list was offered it: a spare is never destroyed)
    for (int i = 0; i < n_old; i++) cap_destroy(old[i].buffer, old[i].alloc);
}
void cap_buf_retire(std::map<uint32_t, CapBuf>::iterator it) {
    if (it->second.hash && cap_hash_free.size() < 32) cap_hash_free.push_back(std::move(it->second.hash));
    cap_bytes -= it->second.size;
    cap_used -= it->second.used;
    cap_buf_free(it->second.buffer, it->second.alloc, it->second.map, it->second.size);
    cap_bufs.erase(it);
}
// (Longshot f1b17d59) Under Linux memory pressure the spare capture buffers go back to the system, oldest first, keeping
// keep_bytes: they are host-cached pages of the PC's RAM (276-400 MB left after a load on the RTX 5070), and a free chunk's
// pages stay the process's until they are unmapped. Called once per /proc/meminfo sample (imports_give_back), not per frame
void cap_free_trim(uint64_t keep_bytes) {
    std::lock_guard lk(cap_free_mu);
    while (!cap_free.empty() && cap_free_bytes > keep_bytes) {
        const FreeBuf f = cap_free.back();
        cap_free.pop_back();
        cap_free_bytes -= std::min(cap_free_bytes, f.size);
        destroy_buffer(f.buffer, f.alloc);
    }
}
// (a capture's buffer by its size class: 2, 4, 8, then 16 MB and up to the MB. It was never under 16 MB, for captures of ~1 MB:
// 25 kept ones were 413 MB of host-cached system memory, all resident, and three to a 64 MB block left 14 MB of each unused.
// RX_VK_CAP_MIN_MB=<n>: the smallest (2), 16: as before. From 16 MB each has a memory object of its own: RX_VK_CAP_BLOCKS=1: not)
uint64_t cap_buf_size(uint64_t need) {
    static const uint64_t min = (getenv("RX_VK_CAP_MIN_MB") ? (uint64_t)std::max(1, atoi(getenv("RX_VK_CAP_MIN_MB"))) : 2u) << 20;
    uint64_t s = min;
    while (s < need && s < (16ull << 20)) s <<= 1;
    return s >= need ? s : (need + (1u << 20) - 1) & ~((1ull << 20) - 1);
}
uint64_t cap_bufs_made = 0;   // (TICK-038: capture buffers made, for the log: a spare that was missed)
// (cap_free_mu; RX_VK_RES_LOG, since its last line) the largest need, the takes of a spare over twice the need's size class,
// and the fewest spares left after a take
uint64_t cap_need_max = 0, cap_taken_over = 0, cap_free_low = ~0ull;
bool cap_buf_get(uint64_t need, VkBuffer& buffer, VmaAllocation& alloc, void*& map, uint64_t& size) {
    // (longshot 7daafa7a, #1553, 4ef972c6 and d87dd600; RX_VK_CAP_GET_FALLBACK=0: the lock is held through the driver's allocation
    // and a refused buffer fails the capture, as before) The driver's allocation can block for ~100 ms (AMD's vkAllocateMemory), and
    // a replay retiring its capture buffers (cap_buf_free) must be able to give a spare back meanwhile: the lock is let go before it.
    // A refused size class then takes any spare that fits, however large (one may have been given back while the driver refused),
    // and last the need's exact size, without the class's round-up and without a memory object of its own
    static const bool fallback = !getenv("RX_VK_CAP_GET_FALLBACK") || atoi(getenv("RX_VK_CAP_GET_FALLBACK")) != 0;
    std::unique_lock lk(cap_free_mu);
    cap_gets++;
    cap_need_max = std::max(cap_need_max, need);
    size_t best = cap_free.size();
    for (size_t i = 0; i < cap_free.size(); i++)
        if (cap_free[i].size >= need && (best == cap_free.size() || cap_free[i].size < cap_free[best].size)) best = i;
    if (best < cap_free.size() && cap_fit() && cap_free[best].size > 2 * cap_buf_size(need))   // (RX_VK_CAP_FIT: counted as over)
        best = cap_free.size(), cap_taken_over++;
    if (best < cap_free.size()) {
        buffer = cap_free[best].buffer, alloc = cap_free[best].alloc, map = cap_free[best].map, size = cap_free[best].size;
        cap_free_bytes -= size;
        cap_free.erase(cap_free.begin() + (ptrdiff_t)best);
        if (size > 2 * cap_buf_size(need)) cap_taken_over++;
        cap_free_low = std::min<uint64_t>(cap_free_low, cap_free.size());
        return map != nullptr;
    }
    cap_free_low = 0;
    size = cap_buf_size(need);
    map = nullptr;
    cap_bufs_made++;
    MemKindScope mem_kind_(MemKind::Capture);   // (TICK-038: RX_VK_RES_LOG)
    if (fallback) lk.unlock();
    constexpr VkBufferUsageFlags kUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    bool ok = create_buffer_cached(size, kUsage, buffer, alloc, &map, size >= (16ull << 20) && !getenv("RX_VK_CAP_BLOCKS")) && map;
    if (!ok && fallback) {
        map = nullptr;
        size_t best = 0;
        {
            std::lock_guard lk2(cap_free_mu);
            for (size_t i = 0; i < cap_free.size(); i++)
                if (cap_free[i].size >= need && cap_free[i].map && (!best || cap_free[i].size < cap_free[best - 1].size)) best = i + 1;
            if (best) {
                const FreeBuf f = cap_free[best - 1];
                buffer = f.buffer, alloc = f.alloc, map = f.map, size = f.size;
                cap_free_bytes -= size;
                cap_free.erase(cap_free.begin() + (ptrdiff_t)(best - 1));
                cap_free_low = std::min<uint64_t>(cap_free_low, cap_free.size());
                ok = true;
            }
        }
        if (!ok && size != need) {
            size = need;
            map = nullptr;
            ok = create_buffer_cached(size, kUsage, buffer, alloc, &map, false) && map;
        }
        static int told;
        if (told++ < 6) logf("vk: a capture buffer of %llu MB was refused: %s (RX_VK_CAP_GET_FALLBACK)", (unsigned long long)(cap_buf_size(need) >> 20),
                             ok ? "a spare or the exact size took its place" : "none to take, the capture goes without");
    }
    static int logged;   // (TICK-019: the mirror syncs copy from these)
    if (ok && logged++ < 1) log_alloc_where("a capture buffer (the mirror syncs' source)", alloc);
    if (ok) log_alloc_uncached("a capture buffer", alloc);   // (issue 135: the later ones may not be cached either)
    return ok;
}
std::vector<std::pair<uint64_t, uint64_t>> cap_ranges;   // (the mirrored pools the captures take, as of the last one)
std::mutex cap_ranges_mu;
uint64_t cap_ranges_ver = 1;   // (any of the captures' range lists changed: cap_ranges_mu)
// (and the game's pools up to RX_VK_CAPTURE_POOL_MB (default 64; 0: none) from when they are made, mirrored or not:
// pools are imported, and mirrored, at the replay's first binding of them, two presents behind the game, and the
// captures taken before that left them out. MK World moves its per-frame data to a new pool every so many frames:
// the new pool's mirror was filled and synced from the game's memory as it was at the replay, its next frames' data
// in it already, until a mirror made the slow way published the list again (seconds): shadows dark below a line,
// the picture cyan below one, in bursts every 30 or 60 frames. The bigger pools hold textures, whose storage the
// capture takes anyway.)
// (RX_VK_CAPTURE_EAGER=<n>: only for their first n captures. Off: pools made at the load are bound by the menus much
// later, and they flashed (30 in the main menu); and the pages the captures copy are almost all the mirrored pools'
// anyway)
std::vector<std::pair<uint64_t, uint64_t>> pool_cap_ranges;   // (merged; cap_ranges_mu)
uint32_t pool_cap_gen = 0;
uint64_t captures_made = 0, pool_cap_built = 0;              // (cap_ranges_mu)
// (the pools' starts are 64 KB aligned, and std::hash<uint64_t> is the identity in libc++ and libstdc++. With the list full,
// seen.reserve(8192) asks for a power of two, which libc++ keeps and masks: every start fell in bucket 0, and each find and
// insert walked the whole chain. ~20 ms a refresh in the Market, on the replay thread and on the game's main thread waiting
// for cap_ranges_mu at its submits (the slow submits' "memory sync". tests/test_pool_start_hash.py). Their bits mixed first)
struct PoolStartHash {
    size_t operator()(uint64_t k) const {
        k *= 0x9E3779B97F4A7C15ull;
        return (size_t)(k ^ (k >> 32));
    }
};
std::unordered_map<uint64_t, uint64_t, PoolStartHash> pool_first_seen;     // (a pool's start -> the capture it was first seen at)
uint64_t capture_pool_max() {
    static const uint64_t v = (getenv("RX_VK_CAPTURE_POOL_MB") ? (uint64_t)atoll(getenv("RX_VK_CAPTURE_POOL_MB")) : 64) << 20;
    return v;
}
uint64_t eager_captures() {
    static const uint64_t v = getenv("RX_VK_CAPTURE_EAGER") ? (uint64_t)atoll(getenv("RX_VK_CAPTURE_EAGER")) : 0;
    return v;
}
// ---- (HeyListen, RX_VK_CAP_ONLY_GPU; docs/native-engine/direct-emission.md section 10) ----
// The mirrored pools of cap_ranges are the back end's imports: 16 MB chunks around what was bound (import_chunk), not the
// game's pools. Where the game makes small pools inside its heap (OoT: 8 KB pools of flags 0x24 scattered through the heap at
// 0x1050000000-0x1060000000), a chunk spans heap memory no pool covers, which the game writes every frame and the capture
// copied (85-95% of its pages, section 9). A GPU address below 1 TB is valid only inside a memory pool (NVN), so those pages
// cannot be read by the GPU. 1: the import ranges are clipped to the game's pools before the capture scans them. 2 (a check):
// captured as before, and the pages 1 would leave out counted. With 1 or 2 every replay read and buffer binding that reaches
// into the left-out ranges is counted and the first ones logged (0 expected). Default 1 since 2026-11-17 (PC 3050, castle-move x3:
// 20.2 -> 22.8 fps, p50 -2.5 ms, 0 reads into left-out ranges, pictures right); RX_VK_CAP_ONLY_GPU=0 captures as before.
int cap_only_gpu() {
    static const int v = [] {
        const char* e = getenv("RX_VK_CAP_ONLY_GPU");
        const int m = e ? std::clamp(atoi(e), 0, 2) : 1;
        if (m) logf("vk: the capture's imported chunks %s the game's pools (RX_VK_CAP_ONLY_GPU=%d)",
                    m == 1 ? "clipped to" : "checked against", m);
        return m;
    }();
    return v;
}
std::vector<std::pair<uint64_t, uint64_t>> all_pool_ranges;   // (every game pool below 1 TB, merged; cap_ranges_mu)
std::mutex cap_excl_mu;
std::vector<std::pair<uint64_t, uint64_t>> cap_excl;          // (the import ranges outside every pool and texture storage)
std::atomic<uint64_t> cap_excl_gen{0};                        // (stream DRAW1: bumped, under cap_excl_mu, at each change of cap_excl)
std::atomic<int64_t> st_excl_pages{0}, st_excl_reads{0}, st_cap_pages{0}, st_cap_presents{0}, st_cap_takes{0};
std::vector<std::pair<uint64_t, uint64_t>> ranges_merged(std::vector<std::pair<uint64_t, uint64_t>> v) {
    std::sort(v.begin(), v.end());
    std::vector<std::pair<uint64_t, uint64_t>> m;
    for (const auto& r : v) {
        if (!m.empty() && r.first <= m.back().second) m.back().second = std::max(m.back().second, r.second);
        else m.push_back(r);
    }
    return m;
}
/// a and b sorted and merged: a's parts inside b (in = true) or outside it
std::vector<std::pair<uint64_t, uint64_t>> ranges_clip(const std::vector<std::pair<uint64_t, uint64_t>>& a,
                                                       const std::vector<std::pair<uint64_t, uint64_t>>& b, bool in) {
    std::vector<std::pair<uint64_t, uint64_t>> out;
    size_t j = 0;
    for (const auto& r : a) {
        uint64_t at = r.first;
        while (j < b.size() && b[j].second <= at) j++;
        for (size_t k = j; k < b.size() && b[k].first < r.second; k++) {
            const uint64_t lo = std::max(at, b[k].first), hi = std::min(r.second, b[k].second);
            if (!in && lo > at) out.push_back({at, lo});
            if (in && lo < hi) out.push_back({lo, hi});
            at = std::max(at, hi);
        }
        if (!in && at < r.second) out.push_back({at, r.second});
    }
    return out;
}
// (longshot 7daafa7a, #1553, 6156d57b) RX_VK_CAP_RANGES_REUSE=0: every refresh bumps the range lists' version and keeps the
// pools' first-seen table, as before. By default the version (cap_ranges_ver: each consumer rebuilds its union of the three
// range lists when it moves, under cap_ranges_mu, on the submitting threads) moves only when a list changed, the first-seen
// table is kept only when RX_VK_CAPTURE_EAGER can expire a pool by it, and without RX_VK_CAP_ONLY_GPU (whose list the periodic
// rebuild also reconciles with the live pools) and without expiry the periodic rebuild is not made: the lists change only
// with the mappings' generation
bool cap_ranges_reuse() {
    static const bool v = !getenv("RX_VK_CAP_RANGES_REUSE") || atoi(getenv("RX_VK_CAP_RANGES_REUSE")) != 0;
    return v;
}
void refresh_pool_ranges_locked() {   // (cap_ranges_mu held)
    if (!capture_pool_max() && !cap_only_gpu()) return;
    const uint32_t g = host->maps_generation();
    const bool reuse = cap_ranges_reuse();
    const uint64_t expiry = eager_captures();
    static bool built_once = false;
    const bool periodic = !reuse || expiry || cap_only_gpu();
    if (g == pool_cap_gen && (!reuse || built_once) && (!periodic || captures_made - pool_cap_built < 64)) return;   // (and every 64: the old ones out)
    built_once = true;
    dg_refresh_ran = true;
    pool_cap_gen = g, pool_cap_built = captures_made;
    static std::vector<std::array<uint64_t, 2>> list(8192);
    const int n = host->gpu_pools(reinterpret_cast<uint64_t(*)[2]>(list.data()), (int)list.size());
    std::vector<std::pair<uint64_t, uint64_t>> v, every;
    std::unordered_map<uint64_t, uint64_t, PoolStartHash> seen;
    const bool track = !reuse || expiry;
    if (track) seen.reserve((size_t)std::max(n, 0));
    v.reserve((size_t)std::max(n, 0));
    for (int i = 0; i < n; i++) {
        if (list[i][1] && list[i][0] < (1ull << 40))
            every.push_back({list[i][0] & ~4095ull, (list[i][0] + list[i][1] + 4095) & ~4095ull});
        if (!list[i][1] || list[i][1] > capture_pool_max() || list[i][0] >= (1ull << 40)) continue;
        if (track) {
            auto it = pool_first_seen.find(list[i][0]);
            const uint64_t first = it != pool_first_seen.end() ? it->second : captures_made;
            seen[list[i][0]] = first;
            if (expiry && captures_made - first >= expiry) continue;
        }
        v.push_back({list[i][0] & ~4095ull, (list[i][0] + list[i][1] + 4095) & ~4095ull});
    }
    if (track) pool_first_seen.swap(seen);
    {   // (RX_VK_CAP_ONLY_GPU: the host's live pools, which hos_gpu_pools' mapping list can lose: see cap_pool_born)
        using LivePools = int (*)(uint64_t (*)[2], int);
        static const LivePools live = (LivePools)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_gpu_live_pools");
        if (live && cap_only_gpu()) {
            static std::vector<std::array<uint64_t, 2>> lp(16384);
            const int k = live(reinterpret_cast<uint64_t(*)[2]>(lp.data()), (int)lp.size());
            for (int i = 0; i < k; i++)
                if (lp[i][1] > lp[i][0] && lp[i][0] < (1ull << 40)) every.push_back({lp[i][0] & ~4095ull, (lp[i][1] + 4095) & ~4095ull});
        }
    }
    bool changed = !reuse;
    const bool dgv = mem_diag_on();
    if (cap_only_gpu() && nvn_records_expire()) changed = true, dgv && ++dg_ver_expire;   // (DEGRADE5: records of pools whose last submission is replayed)
    {
        auto all = ranges_merged(std::move(every));
        if (all != all_pool_ranges) all_pool_ranges = std::move(all), changed = true, dgv && ++dg_ver_all;
    }
    std::sort(v.begin(), v.end());
    std::vector<std::pair<uint64_t, uint64_t>> m;
    for (const auto& r : v) {
        if (!m.empty() && r.first <= m.back().second) m.back().second = std::max(m.back().second, r.second);
        else m.push_back(r);
    }
    if (!reuse || m != pool_cap_ranges) {
        pool_cap_ranges.swap(m);
        changed = true, dgv && ++dg_ver_poolcap;
    }
    if (changed) cap_ranges_ver++;
}
bool capture_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_CAPTURE");
        const bool v = e ? atoi(e) != 0 : true;
        logf("vk: submit-time capture of written pages %s", v ? "on" : "off");
        return v;
    }();
    return on;
}
std::atomic<bool> captures_seen{false};
std::atomic<uint64_t> cap_view_gen{1};   // (bumped when a capture is published or a page is stamped: cached reads go stale)
void cap_view_bump() { cap_view_gen.fetch_add(1, std::memory_order_release); }
double st_tk_all, st_tk_stamp, st_tk_copy, st_tk_late, st_tk_lock;   // (memory_take_capture's parts, ms)
double st_tk_stamps, st_tk_shadow, st_tk_entries;   // (TICK-061: inside "retires and stamps": the page stamps, the texture shadow, the table entries)
int64_t st_tk_shadow_fast;   // (TICK-061: takes whose shadow block took RX_VK_SHADOW_FAST's path)
std::atomic<int64_t> st_tr_late_ns{0}, st_tr_late_n{0};   // (TICK-051: the same, never reset, for the frame trace)
int64_t st_tk_late_n;   // (the takes that waited for the GPU for their late pages)   // (a capture was ever made: the replay thread's; without it nothing owns pages)

// ---- reads of the capture buffers with streaming loads ----
// The CPU reads the capture buffers back (the texture shadow's 4 KB copies, the uploads' reads of a page as submitted, a
// pre-copy grown into a larger buffer). Those buffers are host-visible system memory that VMA puts in a cached type when the
// driver takes it, else (NVIDIA 620.73 on Linux refused most of them in play, VK_ERROR_OUT_OF_DEVICE_MEMORY, though a process
// of its own got 23 GB) in the uncached, write-combined one, where ordinary loads read a line at a time: 15.8 us a 4 KB page
// (259 MB/s) on an RTX 5070 Ti laptop's Core Ultra 9 275HX, 20-70 ms stalls of the replay thread in Hyrule Field. VMOVNTDQA
// reads a whole line into the streaming-load buffers: 0.40 us a page (10 GB/s) there, and on cached memory it is an ordinary
// load (0.23 against memcpy's 0.35 us). The fence first: the buffer was written by other threads (streaming stores among
// them), and loads from write-combined memory are weakly ordered. RX_VK_CAP_READ_STREAM=0: memcpy, as before.
bool cap_read_stream_on() {
    static const bool v = !getenv("RX_VK_CAP_READ_STREAM") || atoi(getenv("RX_VK_CAP_READ_STREAM")) != 0;
    return v;
}
#if defined(__AVX2__)
__attribute__((noinline)) void cap_read_copy(void* dst, const void* src, size_t n, bool stream_store = false) {
    if (!cap_read_stream_on() || ((uintptr_t)src & 31) || (stream_store && ((uintptr_t)dst & 31))) {
        std::memcpy(dst, src, n);
        return;
    }
    _mm_mfence();
    uint8_t* d = static_cast<uint8_t*>(dst);
    const uint8_t* s = static_cast<const uint8_t*>(src);
    size_t o = 0;
    for (; o + 128 <= n; o += 128) {
        const __m256i a = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(s + o));
        const __m256i b = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(s + o + 32));
        const __m256i c = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(s + o + 64));
        const __m256i e = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(s + o + 96));
        if (stream_store) {
            _mm256_stream_si256(reinterpret_cast<__m256i*>(d + o), a);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(d + o + 32), b);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(d + o + 64), c);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(d + o + 96), e);
        } else {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + o), a);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + o + 32), b);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + o + 64), c);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + o + 96), e);
        }
    }
    if (o < n) std::memcpy(d + o, s + o, n - o);
}
#else
void cap_read_copy(void* dst, const void* src, size_t n, bool = false) { std::memcpy(dst, src, n); }
#endif

// ---- texture storage in the capture ----
// The textures' storage the replay uploads from joins the capture, and what the capture took of it is kept (the
// shadow) for the uploads to read instead of guest memory: the storage as it was at its submit. MKW writes its terrain's
// height tiles (68 x 68 RGBA16, at new addresses every frame) for a frame and then rewrites them right after the
// submit; uploaded when the replay recorded the submit, from guest memory as it was by then, a frame's tiles could take
// another's heights. Measured at a snowy spot it is rare: of 107,000 pages the uploads read from the copies, 13 had
// been rewritten since their submit. In a Grand Prix it is what flashed: ~100 one-frame flashes a minute (giant
// stretched shapes over most of the picture, black or fog-coloured bands, a 30-frame rhythm), 9-18 rewritten pages of
// 800,000, and none with it on. On by default now that the guarded copy holds (a call, not inlined). (A page the game
// wrote and then freed is still marked: the copy commits it again, zeros, on first touch (commit_on_touch), which is
// what the mirrors must see of it; clearing the marks at the free lost that, and a Grand Prix loaded to a black
// screen.) RX_VK_TEX_CAPTURE=0: off.
bool tex_capture_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_TEX_CAPTURE");
        const bool v = (e ? atoi(e) != 0 : true) && capture_on();
        logf("vk: texture storage in the submit-time capture %s", v ? "on" : "off");
        return v;
    }();
    return on;
}
std::vector<std::pair<uint64_t, uint64_t>> tex_cap_ranges;   // (texture storage the capture takes, merged; cap_ranges_mu)
std::mutex shadow_mu;   // (after pools_mu, before cap_ranges_mu)
struct ShadowPage {
    std::unique_ptr<uint8_t[]> b;
    uint64_t seq = 0;   // (the capture that took it)
};
std::unordered_map<uint32_t, ShadowPage> shadow;   // guest page -> its 4 KB as the last capture taken had it
std::unordered_map<uint32_t, uint32_t> shadow_regions;   // (2 MB region -> its pages in the shadow)
std::atomic<size_t> shadow_n{0};
uint64_t shadow_seq = 0;   // (captures taken)
// (issue 66) the capture taken for the submission being recorded: its copies' seq (0: it took none). Captures are taken on the
// replay thread just before their submission's recording (vk_replay.cpp submit_memory_work), so while one records this is its own
std::atomic<uint64_t> shadow_seq_own{0};
// (256 MB: past it the pages no capture took in the last 64 go, the oldest first: those the game rewrites every frame
// stay; if none can go, a page is read from guest memory as before)
constexpr size_t kShadowMax = 65536;
std::map<uint64_t, std::pair<uint64_t, uint64_t>> tex_spans;   // lo -> (hi, the present a texture was last uploaded from it)
std::vector<std::pair<uint64_t, uint64_t>> tex_merged;          // (tex_spans merged; shadow_mu)
bool tex_spans_changed = false;
uint64_t tex_merged_bytes = 0;

bool in_tex_merged(uint64_t guest) {   // (shadow_mu held)
    auto it = std::upper_bound(tex_merged.begin(), tex_merged.end(), std::make_pair(guest, ~uint64_t(0)));
    return it != tex_merged.begin() && guest < std::prev(it)->second;
}
void shadow_erase(uint32_t page) {   // (shadow_mu held)
    if (!shadow.erase(page)) return;
    auto r = shadow_regions.find(page >> 9);
    if (r != shadow_regions.end() && --r->second == 0) shadow_regions.erase(r);
    shadow_n--;
}
void shadow_drop_range(uint64_t lo, uint64_t hi) {   // (shadow_mu held)
    if (hi <= lo) return;
    for (uint64_t r = lo >> 21; r <= (hi - 1) >> 21; r++) {
        if (!shadow_regions.count((uint32_t)r)) continue;
        const uint64_t p0 = std::max(lo >> 12, r << 9), p1 = std::min((hi + 4095) >> 12, (r + 1) << 9);
        for (uint64_t p = p0; p < p1; p++) shadow_erase((uint32_t)p);
    }
}
// ---- (TICK-061, C3 = E2) RX_VK_SHADOW_FAST=1 (off by default): take_capture's texture-shadow block with less work a page ----
// The block (shadow_mu and pools_mu held, on the replay thread or the held flush) did for every page of a capture two binary
// searches of tex_merged (one in the erase pass, one in the insert pass), a hash erase, then for every copied texture page a hash
// insert, a fresh `new uint8_t[4096]` and a 4 KB copy: each page the capture just copied was first erased and then made again.
// Here (shadow_take_fast):
// - whether a page is texture storage comes from one merge walk of the sorted page list against the sorted, disjoint tex_merged
//   (the same answer as in_tex_merged); a page list not in ascending order (the TICK-043 pre-copy's merged list) takes the old code;
// - a copied texture page keeps its entry and its 4 KB block, which the copy overwrites; only texture pages written but not copied
//   (a failed copy, a deferred page) are erased, as before;
// - a page new to the shadow takes a block left by an erased one when there is one (shadow_slab, up to 1024 blocks), else new[].
// The shadow after the block is the same: the old code erased every texture page of c->pages and then inserted each copied one,
// so a copied page ends with an entry holding the capture's bytes and seq = shadow_seq, a written but not copied one with none,
// every other entry as it was; shadow_n and shadow_regions (each region's count of entries; a region at 0 leaves the map) follow
// from that membership alone, whichever way the counts moved on the way. The sweeps decide per entry by seq (no early stop), so
// the map's iteration order does not change what they keep. The only path where the order of the old code mattered is the cap
// (kShadowMax reached inside the insert loop, a sweep or a stop part way): the fast path runs only when it cannot be reached,
// shadow_n + (copied texture pages) <= kShadowMax before anything is erased (the old count after its erase pass is at most
// shadow_n, and each insert adds one), else the old code runs as it was. The readers (memory_as_submitted, memory_has_shadow)
// take shadow_mu, held throughout, so none sees a state in between.
bool shadow_fast_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_SHADOW_FAST");
        const bool v = e && atoi(e) != 0;
        logf("vk: a capture's texture shadow: %s (RX_VK_SHADOW_FAST)", v ? "one walk, blocks kept" : "searched, made again, as before");
        return v;
    }();
    return on;
}
std::vector<std::unique_ptr<uint8_t[]>> shadow_slab;   // (4 KB blocks of pages that left the shadow, for new ones; shadow_mu)
constexpr size_t kShadowSlab = 1024;
void shadow_erase_keep(uint32_t page) {   // (shadow_mu held: shadow_erase, the block kept for the next page)
    auto it = shadow.find(page);
    if (it == shadow.end()) return;
    if (it->second.b && shadow_slab.size() < kShadowSlab) shadow_slab.push_back(std::move(it->second.b));
    shadow.erase(it);
    auto r = shadow_regions.find(page >> 9);
    if (r != shadow_regions.end() && --r->second == 0) shadow_regions.erase(r);
    shadow_n--;
}
/// The block for a capture: pages (c->pages), the copied ones and their slots (c->copied, c->slots: slot = index in pages), the
/// capture's mapped copy. False: not taken (the old code runs). shadow_mu held, shadow_seq already advanced
bool shadow_take_fast(const uint32_t* pages, size_t n, const uint32_t* copied, const uint32_t* slots, size_t m, const uint8_t* map) {
    if (!map || !std::is_sorted(pages, pages + n)) return false;
    static thread_local std::vector<uint8_t> flag;   // (bit 0: texture storage, bit 1: copied)
    flag.assign(n, 0);
    size_t r = 0;
    for (size_t i = 0; i < n; i++) {
        const uint64_t g = (uint64_t)pages[i] << 12;
        while (r < tex_merged.size() && tex_merged[r].second <= g) r++;
        if (r < tex_merged.size() && g >= tex_merged[r].first) flag[i] = 1;
    }
    size_t copied_tex = 0;
    for (size_t j = 0; j < m; j++) {
        if (slots[j] >= n || pages[slots[j]] != copied[j]) return false;   // (not the layout described: the old code)
        if (flag[slots[j]] & 1) flag[slots[j]] |= 2, copied_tex++;
    }
    if (shadow_n.load(std::memory_order_relaxed) + copied_tex > kShadowMax) return false;   // (the cap could be reached: the old code)
    for (size_t i = 0; i < n; i++)
        if (flag[i] == 1) shadow_erase_keep(pages[i]);   // (written, not copied: its old copy is stale)
    for (size_t j = 0; j < m; j++) {
        if (flag[slots[j]] != 3) continue;
        const uint32_t p = copied[j];
        auto [it, made] = shadow.try_emplace(p);
        ShadowPage& slot = it->second;
        if (!slot.b) {
            if (!shadow_slab.empty()) slot.b = std::move(shadow_slab.back()), shadow_slab.pop_back();
            else slot.b.reset(new uint8_t[4096]);
        }
        if (made) {
            shadow_regions[p >> 9]++;
            shadow_n++;
        }
        slot.seq = shadow_seq;
        cap_read_copy(slot.b.get(), map + (uint64_t)slots[j] * 4096, 4096);
    }
    return true;
}
/// (the spans unused for 1800 presents dropped with their shadow pages; the rest published for the capture)
void publish_tex_spans(uint64_t frame) {
    std::lock_guard lk(shadow_mu);
    // (a span ages by the present: looked over once a present, not at each of its ~20 submissions, which walked
    // the ~300 spans every time, 1 ms a frame on a Steam Deck)
    static uint64_t swept = ~0ull;
    if (frame != swept) {
        swept = frame;
        for (auto it = tex_spans.begin(); it != tex_spans.end();) {
            if (frame > it->second.second + 1800) {
                shadow_drop_range(it->first, it->second.first);
                it = tex_spans.erase(it);
                tex_spans_changed = true;
            } else {
                ++it;
            }
        }
    }
    if (!tex_spans_changed) return;
    tex_spans_changed = false;
    std::vector<std::pair<uint64_t, uint64_t>> v;
    for (const auto& [lo, e] : tex_spans) {
        if (!v.empty() && lo <= v.back().second) v.back().second = std::max(v.back().second, e.first);
        else v.push_back({lo, e.first});
    }
    tex_merged = v;
    tex_merged_bytes = 0;
    for (const auto& r : v) tex_merged_bytes += r.second - r.first;
    std::lock_guard lk2(cap_ranges_mu);
    tex_cap_ranges.swap(v);
    cap_ranges_ver++;
    if (mem_diag_on()) dg_ver_tex++;
}
/// the captures' ranges: the mirrored imports (clipped to the pools with RX_VK_CAP_ONLY_GPU=1), the texture storage, the small
/// pools; their union, sorted and merged (cap_ranges_mu held). The left-out ranges published for the check
std::vector<std::pair<uint64_t, uint64_t>> capture_union_build_locked() {
    std::vector<std::pair<uint64_t, uint64_t>> imp = cap_ranges;
    if (cap_only_gpu()) {
        imp = ranges_merged(imp);
        // (2026-11-14, play9) the GPU-visible memory: the host's pools and every pool the back end has a record of since the game
        // made it (until another pool is made over it). The host's counted list lost live pools: one bound for 46 s was in no
        // pool of it (a pool object finalized twice untracked a newer pool's entry: nvn_native.c), and a pool finalized after a
        // submission's capture may still be bound by its replay. A record stays: never left out while it can be bound
        const bool dg = mem_diag_on();   // (DEGRADE4, RX_VK_MEM_DIAG: the parts of the rebuild timed)
        const auto dg_a = dg ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        std::vector<std::pair<uint64_t, uint64_t>> gpu = all_pool_ranges;
        const size_t live_n = gpu.size();
        nvn_pool_record_ranges(gpu);
        const auto dg_b = dg ? std::chrono::steady_clock::now() : dg_a;
        if (dg) dg_reb_rec_n.fetch_add((int64_t)gpu.size() - (int64_t)live_n, std::memory_order_relaxed), dg_reb_imp_n.fetch_add((int64_t)imp.size(), std::memory_order_relaxed);
        gpu = ranges_merged(std::move(gpu));
        if (dg) dg_reb_gpu_n.fetch_add((int64_t)gpu.size(), std::memory_order_relaxed);
        std::vector<std::pair<uint64_t, uint64_t>> keep = gpu;
        keep.insert(keep.end(), tex_cap_ranges.begin(), tex_cap_ranges.end());
        keep = ranges_merged(keep);
        const auto dg_c = dg ? std::chrono::steady_clock::now() : dg_a;
        std::vector<std::pair<uint64_t, uint64_t>> excl = ranges_clip(imp, keep, false);
        if (dg) {
            const auto dg_d = std::chrono::steady_clock::now();
            dg_reb_rec_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(dg_b - dg_a).count(), std::memory_order_relaxed);
            dg_reb_merge_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(dg_c - dg_b).count(), std::memory_order_relaxed);
            dg_reb_clip_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(dg_d - dg_c).count(), std::memory_order_relaxed);
        }
        {
            std::lock_guard lk(cap_excl_mu);
            cap_excl.swap(excl);
            cap_excl_gen.fetch_add(1, std::memory_order_acq_rel);
        }
        if (cap_only_gpu() == 1) imp = ranges_clip(imp, gpu, true);
    }
    imp.insert(imp.end(), tex_cap_ranges.begin(), tex_cap_ranges.end());
    imp.insert(imp.end(), pool_cap_ranges.begin(), pool_cap_ranges.end());
    return ranges_merged(std::move(imp));
}
/// (DEGRADE5) the union, built once for each version of the three lists and handed to every thread that asks (the replay's collection,
/// the submitting threads' captures, each kept its own and rebuilt it at every version: 100-200 rebuilds in 600 submits late in a tour,
/// 0.5 ms each). Its side effects (the left-out list published) are the build's, once a version (cap_ranges_mu held)
bool cap_union_share() {   // (RX_VK_CAP_UNION_SHARE=0: each thread builds its own, a mirrored-import list republished unchanged still moves the version, as before)
    static const bool v = !getenv("RX_VK_CAP_UNION_SHARE") || atoi(getenv("RX_VK_CAP_UNION_SHARE")) != 0;
    return v;
}
std::vector<std::pair<uint64_t, uint64_t>> capture_union_locked() {
    static uint64_t cached_ver = ~uint64_t(0);
    static std::vector<std::pair<uint64_t, uint64_t>> cached;
    if (!cap_union_share()) return capture_union_build_locked();
    if (cached_ver != cap_ranges_ver) {
        cached = capture_union_build_locked();
        cached_ver = cap_ranges_ver;
    }
    return cached;
}
/// whether [lo, hi) reaches into one of the ranges of v (sorted, merged)
bool ranges_hit(const std::vector<std::pair<uint64_t, uint64_t>>& v, uint64_t lo, uint64_t hi) {
    auto it = std::upper_bound(v.begin(), v.end(), std::make_pair(lo, ~uint64_t(0)));
    if (it != v.begin() && lo < std::prev(it)->second) return true;
    return it != v.end() && it->first < hi;
}
/// (RX_VK_CAP_ONLY_GPU) whether [lo, hi) of guest memory reaches into the left-out ranges. (2026-11-22) On this thread's copy
/// of them, taken again under the lock only when they changed: every buffer binding asks (gpu_buffer_bind, before its
/// memo), ~10 a draw on each recording thread, and the one mutex each of those took was shared by all of them
bool cap_excl_hit(uint64_t lo, uint64_t hi) {
    // (stream DRAW1, RX_VK_DRAW_EXCL=0: under the lock at each call, as before) Every buffer binding asks, from every recording thread
    // (about 10 a draw): the lock was taken ~25,000 times a frame to read a list that changes when a pool is made or the import list is
    // scanned again. Each thread now searches its own copy, taken again when cap_excl_gen says the list moved
    static const bool snap_on = !getenv("RX_VK_DRAW_EXCL") || strcmp(getenv("RX_VK_DRAW_EXCL"), "0") != 0;
    if (snap_on) {
        // (a plain thread_local pointer, kept for the thread's life: a thread_local vector costs the library's TLS init call at each use)
        thread_local std::vector<std::pair<uint64_t, uint64_t>>* snap = nullptr;
        thread_local uint64_t seen = ~0ull;
        if (!snap) snap = new std::vector<std::pair<uint64_t, uint64_t>>();
        if (cap_excl_gen.load(std::memory_order_acquire) != seen) {
            const bool dgc = mem_diag_on();
            const auto dg_t0 = dgc ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            std::lock_guard lk(cap_excl_mu);
            *snap = cap_excl;
            seen = cap_excl_gen.load(std::memory_order_relaxed);
            if (dgc) {   // (DEGRADE4, RX_VK_MEM_DIAG: this thread's copy of the left-out ranges taken again)
                dg_excl_copies.fetch_add(1, std::memory_order_relaxed);
                dg_excl_copy_entries.fetch_add((int64_t)snap->size(), std::memory_order_relaxed);
                dg_excl_copy_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - dg_t0).count(), std::memory_order_relaxed);
            }
        }
        const bool hit = ranges_hit(*snap, lo, hi);
        // (RX_VK_DRAW_CHECK=1: and under the lock, as before; a pool made at that very moment may differ, a steady state does not)
        static const bool check = getenv("RX_VK_DRAW_CHECK") && strcmp(getenv("RX_VK_DRAW_CHECK"), "0") != 0;
        if (check) {
            std::lock_guard lk(cap_excl_mu);
            static std::atomic<int64_t> calls{0}, bad{0};
            const bool locked = ranges_hit(cap_excl, lo, hi);
            if (locked != hit && bad.fetch_add(1) < 8)
                logf("vk: draw check: the kept left-out ranges answer %d, the locked list %d (%#llx +%#llx)", (int)hit, (int)locked,
                     (unsigned long long)lo, (unsigned long long)(hi - lo));
            if (calls.fetch_add(1) % 2000000 == 0)
                logf("vk: draw check: left-out range lookups %lld, differing %lld", (long long)calls.load(), (long long)bad.load());
        }
        return hit;
    }
    std::lock_guard lk(cap_excl_mu);
    return ranges_hit(cap_excl, lo, hi);
}
// ---- (DEGRADE4, RX_VK_MEM_DIAG=1, default off, log only) what the memory work of a submit is made of, and with what counts ----
// The frame's "memory sync" figure (PROF_MEMSYNC) is submit_memory_work: the pools mapped, the capture taken, memory_collect_written.
// Every 600 collections, one line of the collection's parts (ms a call, over all the calls) and of its counts, one of the game's live
// pools (hos_gpu_live_pools: count, MB, by size) and of the back end's tables, one of the write-backs' copy runs
bool mem_diag_on() {
    static const bool v = getenv("RX_VK_MEM_DIAG") && atoi(getenv("RX_VK_MEM_DIAG")) != 0;
    return v;
}
std::atomic<int64_t> dg_wb_pools{0}, dg_wb_runs{0};
std::atomic<int64_t> dg_excl_copies{0}, dg_excl_copy_ns{0}, dg_excl_copy_entries{0};
std::atomic<int64_t> dg_cr_calls{0}, dg_cr_ns{0}, dg_ref_runs{0}, dg_ref_ns{0}, dg_ref_pools{0}, dg_reb_runs{0}, dg_reb_ns{0}, dg_reb_rec_ns{0},
    dg_reb_merge_ns{0}, dg_reb_clip_ns{0}, dg_reb_rec_n{0}, dg_reb_gpu_n{0}, dg_reb_imp_n{0}, dg_reb_out_n{0};
std::atomic<int64_t> dg_ver_expire{0}, dg_ver_all{0}, dg_ver_poolcap{0}, dg_ver_tex{0}, dg_ver_born{0}, dg_ver_pub{0}, dg_pub_same{0}, dg_born_covered{0}, dg_fin{0}, dg_made{0};
bool dg_refresh_ran = false;
void mem_diag_report(double born_ms, double take_ms, double owned_ms, double loop_ms, double bump_ms, double free_ms, int64_t calls,
                     int64_t with_pages, int64_t pages, int64_t excl_skipped, int64_t in_capture, int64_t stamped, int64_t owned_sum) {
    const double k = 1.0 / (double)std::max<int64_t>(1, calls);
    size_t excl_n = 0;
    {
        std::lock_guard lk(cap_excl_mu);
        excl_n = cap_excl.size();
    }
    const size_t rec_n = nvn_pool_count();
    logf("vk: mem diag (RX_VK_MEM_DIAG) collection, ms a call over %lld calls: born pools %.4f, host collect_written (with collect_mu) %.4f, "
         "capture_ranges_merged %.4f, page loop %.4f, cap_view_bump %.4f, free_pages %.4f; sum %.4f; calls with pages %lld; pages a call %.1f "
         "(left out by the excl list %.1f, in the capture %.1f, stamped %.1f); capture ranges %.0f a call; left-out list %zu, records %zu",
         (long long)calls, born_ms * k, take_ms * k, owned_ms * k, loop_ms * k, bump_ms * k, free_ms * k,
         (born_ms + take_ms + owned_ms + loop_ms + bump_ms + free_ms) * k, (long long)with_pages, pages * k, excl_skipped * k, in_capture * k,
         stamped * k, with_pages ? (double)owned_sum / with_pages : 0.0, excl_n, rec_n);
    static int64_t l_c, l_e, l_ns, l_p, l_r;
    const int64_t c = dg_excl_copies.load(), e = dg_excl_copy_entries.load(), ns = dg_excl_copy_ns.load(), wp = dg_wb_pools.load(), wr = dg_wb_runs.load();
    logf("vk: mem diag: threads' left-out list copies in these %lld calls: %lld (%.0f entries each, %.3f ms in all); write-back pools %.2f and copy runs %.2f a call "
         "(a call is a submit)", (long long)calls, (long long)(c - l_c), c > l_c ? (double)(e - l_e) / (double)(c - l_c) : 0.0, (ns - l_ns) / 1e6,
         (wp - l_p) * k, (wr - l_r) * k);
    l_c = c, l_e = e, l_ns = ns, l_p = wp, l_r = wr;
    {   // (the capture range list: calls, refreshes of the pool list, rebuilds of the union; ms a call = total / 600 calls of the window)
        static int64_t q[16];
        const int64_t v[14] = {dg_cr_calls.load(), dg_cr_ns.load(), dg_ref_runs.load(), dg_ref_ns.load(), dg_ref_pools.load(), dg_reb_runs.load(),
                               dg_reb_ns.load(), dg_reb_rec_ns.load(), dg_reb_merge_ns.load(), dg_reb_clip_ns.load(), dg_reb_rec_n.load(),
                               dg_reb_gpu_n.load(), dg_reb_imp_n.load(), dg_reb_out_n.load()};
        int64_t d[14];
        for (int i = 0; i < 14; i++) d[i] = v[i] - q[i], q[i] = v[i];
        const double rr = (double)std::max<int64_t>(1, d[2]), br = (double)std::max<int64_t>(1, d[5]);
        logf("vk: mem diag: capture_ranges_merged in this window: %lld calls, %.4f ms a call (lock wait included); pool-list refreshes %lld "
             "(%.3f ms each, %.0f merged pool ranges); union rebuilds %lld (%.3f ms each: records appended %.0f, gpu list %.0f, imports %.0f, out %.0f; "
             "records %.3f ms, merges %.3f ms, clip %.3f ms)", (long long)d[0], d[1] / 1e6 / (double)std::max<int64_t>(1, d[0]), (long long)d[2],
             d[3] / 1e6 / rr, d[4] / rr, (long long)d[5], d[6] / 1e6 / br, d[10] / br, d[11] / br, d[12] / br, d[13] / br, d[7] / 1e6 / br,
             d[8] / 1e6 / br, d[9] / 1e6 / br);
    }
    {   // (DEGRADE5: what moved the union's version in this window, and the pools made and finalized)
        static int64_t w[10];
        const int64_t u[10] = {dg_ver_expire.load(), dg_ver_all.load(), dg_ver_poolcap.load(), dg_ver_tex.load(), dg_ver_born.load(), dg_ver_pub.load(),
                              dg_fin.load(), dg_made.load(), dg_born_covered.load(), dg_pub_same.load()};
        int64_t d[10];
        for (int i = 0; i < 10; i++) d[i] = u[i] - w[i], w[i] = u[i];
        logf("vk: mem diag: version bumps of the capture's list in this window (600 submits): records dropped %lld, pool list changed %lld, small-pool list "
             "changed %lld, texture storage %lld, a pool made %lld, mirrored imports %lld; pools finalized %lld, made %lld (of those made over a listed range %lld); mirrored-import lists published unchanged %lld",
             (long long)d[0], (long long)d[1], (long long)d[2], (long long)d[3], (long long)d[4], (long long)d[5], (long long)d[6], (long long)d[7], (long long)d[8], (long long)d[9]);
    }
    {   // the game's live pools (the host's counted list): count, MB, by size
        using LivePools = int (*)(uint64_t (*)[2], int);
        static const LivePools live_fn = (LivePools)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_gpu_live_pools");
        if (!live_fn) return;
        static std::vector<std::array<uint64_t, 2>> lp(16384);
        const int n = live_fn(reinterpret_cast<uint64_t(*)[2]>(lp.data()), (int)lp.size());
        int64_t cnt[4] = {0, 0, 0, 0};
        uint64_t mb[4] = {0, 0, 0, 0}, all = 0;
        for (int i = 0; i < n; i++) {
            if (lp[i][1] <= lp[i][0]) continue;
            const uint64_t sz = lp[i][1] - lp[i][0];
            const int cls = sz < (64u << 10) ? 0 : sz <= (1u << 20) ? 1 : sz <= (16u << 20) ? 2 : 3;
            cnt[cls]++, mb[cls] += sz, all += sz;
        }
        logf("vk: mem diag: the game's live pools %d, %llu MB (sum of their own sizes); by size: under 64 KB %lld (%llu MB), to 1 MB %lld (%llu MB), "
             "to 16 MB %lld (%llu MB), over %lld (%llu MB)", n, (unsigned long long)(all >> 20), (long long)cnt[0], (unsigned long long)(mb[0] >> 20),
             (long long)cnt[1], (unsigned long long)(mb[1] >> 20), (long long)cnt[2], (unsigned long long)(mb[2] >> 20), (long long)cnt[3],
             (unsigned long long)(mb[3] >> 20));
    }
}
/// (2026-11-14) a pool just made, [lo, hi): one of the pools at once, and out of the left-out ranges at once, so no binding
/// of it can come before (the play session's reads into left-out ranges came after zone changes: pools made since the last
/// pool-list refresh, and pools the host's mapping list had lost (hos_gpu_pools: a pool made over an older one's memory
/// lost its entry at the older one's finalize), were left out while bound)
void cap_pool_born(std::vector<std::pair<uint64_t, uint64_t>>& pools, std::vector<std::pair<uint64_t, uint64_t>>& excl,
                   uint64_t lo, uint64_t hi) {
    pools.push_back({lo & ~4095ull, (hi + 4095) & ~4095ull});
    pools = ranges_merged(std::move(pools));
    excl = ranges_clip(excl, {{lo & ~4095ull, (hi + 4095) & ~4095ull}}, false);
}
std::mutex born_mu;
std::vector<std::pair<uint64_t, uint64_t>> born_stamp;   // (pools made since the replay's last collection: stamped there; born_mu)
/// (RX_VK_CAP_ONLY_GPU) nvnMemoryPoolInitialize, on the game's thread (memory_pool_flags): the pool joins the pools and leaves
/// the left-out ranges before the call returns. With 1 its pages, whose writes before the pool existed were dropped as heap
/// memory's (memory_collect_written), are stamped at the replay's next collection: a mirror over them copies them again
void cap_pool_born_now(uint64_t gpu, uint64_t size) {
    if (!cap_only_gpu() || !size || gpu >= (1ull << 40)) return;
    {
        std::lock_guard lk(cap_ranges_mu);
        std::lock_guard ek(cap_excl_mu);
        cap_pool_born(all_pool_ranges, cap_excl, gpu, gpu + size);
        cap_excl_gen.fetch_add(1, std::memory_order_acq_rel);
        cap_ranges_ver++;
        if (mem_diag_on()) dg_ver_born++;
    }
    if (cap_only_gpu() == 1) {
        std::lock_guard bk(born_mu);
        born_stamp.push_back({gpu, gpu + size});
    }
}
void cap_born_take(std::vector<std::pair<uint64_t, uint64_t>>& out) {
    std::lock_guard bk(born_mu);
    out.swap(born_stamp);
    born_stamp.clear();
}
/// (RX_VK_CAP_ONLY_GPU) a replay read or a buffer binding of [gpu, gpu + n): counted, and the first 20 logged, when it reaches
/// into the left-out ranges
void cap_excl_note(uint64_t gpu, uint64_t n, const char* who, const void* caller = nullptr) {
    if (!n) return;
    const uint64_t g = gpu < (1ull << 40) ? gpu : host->gpu_guest(gpu);
    if (!g || !cap_excl_hit(g, g + n)) return;
    const int64_t k = st_excl_reads.fetch_add(1, std::memory_order_relaxed);
    // (2026-11-14) the first 40 in full, and then one in 1000: the left-out range met, the game's pool there now (the host's live
    // list, the back end's record: flags, when it was made), and whether the binding runs past its pool's end
    if (k >= 40 && k % 1000) return;
    uint64_t elo = 0, ehi = 0;
    {
        std::lock_guard lk(cap_excl_mu);
        auto it = std::upper_bound(cap_excl.begin(), cap_excl.end(), std::make_pair(g, ~uint64_t(0)));
        if (it != cap_excl.begin() && g < std::prev(it)->second) --it;
        if (it != cap_excl.end()) elo = it->first, ehi = it->second;
    }
    uint64_t llo = 0, lhi = 0;
    {
        using LivePools = int (*)(uint64_t (*)[2], int);
        static const LivePools live = (LivePools)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_gpu_live_pools");
        static thread_local std::vector<std::array<uint64_t, 2>> lp(16384);
        const int m = live ? live(reinterpret_cast<uint64_t(*)[2]>(lp.data()), (int)lp.size()) : 0;
        for (int i = 0; i < m; i++)
            if (g >= lp[i][0] && g < lp[i][1]) llo = lp[i][0], lhi = lp[i][1];
    }
    uint64_t rlo = 0, rhi = 0, rmade = 0;
    uint32_t rflags = 0;
    nvn_pool_record_at(g, &rlo, &rhi, &rflags, &rmade);
    static const uintptr_t dll = (uintptr_t)GetModuleHandleA("hookshot_vk.dll");
    logf("vk: RX_VK_CAP_ONLY_GPU: %s of %#llx +%#llx (guest %#llx, from v+%#llx) reaches memory the capture leaves out (#%lld): "
         "left-out range %#llx..%#llx; live pool there %#llx..%#llx%s; the back end's pool record %#llx..%#llx flags %#x made %.3f s ago",
         who, (unsigned long long)gpu, (unsigned long long)n, (unsigned long long)g,
         (unsigned long long)(caller && dll ? (uintptr_t)caller - dll : 0), (long long)k + 1, (unsigned long long)elo,
         (unsigned long long)ehi, (unsigned long long)llo, (unsigned long long)lhi,
         llo && g + n > lhi ? " (the binding runs past its end)" : llo ? "" : " (none)", (unsigned long long)rlo,
         (unsigned long long)rhi, rflags, rmade ? (host->now_ns() - (int64_t)rmade) / 1e9 : -1.0);
}
} // namespace

void memory_note_texture_upload(uint64_t guest, uint64_t size) {
    if (cap_only_gpu() && guest < (1ull << 40)) cap_excl_note(guest, size, "a texture upload");
    if (!size || guest >= (1ull << 40) || size > (1ull << 40) || !tex_capture_on()) return;   // (hookshot: no wrap below)
    uint64_t lo, hi;
    {   // (the pool it is in, when that is at most 256 MB; else the 2 MB regions it spans)
        std::lock_guard lk(pools_mu);
        auto it = std::upper_bound(guest_pools.begin(), guest_pools.end(), guest,
                                   [](uint64_t g, const GuestPool& p) { return g < p.lo; });
        if (it != guest_pools.begin() && guest >= std::prev(it)->lo && guest + size <= std::prev(it)->hi &&
            std::prev(it)->hi - std::prev(it)->lo <= (256ull << 20)) {
            lo = std::prev(it)->lo, hi = std::prev(it)->hi;
        } else {
            lo = guest & ~((2ull << 20) - 1), hi = (guest + size + (2ull << 20) - 1) & ~((2ull << 20) - 1);
        }
    }
    const uint64_t frame = texture_frame_no();
    std::lock_guard lk(shadow_mu);
    auto [it, fresh] = tex_spans.try_emplace(lo, hi, frame);
    if (!fresh) {
        it->second.second = frame;
        if (it->second.first >= hi) return;
        it->second.first = hi;
    }
    tex_spans_changed = true;
}

/// A replay read of one page can reuse what the last read of that page decided, while the page's write generation and
/// the capture table are the ones that decision was made from.
bool submitted_page_reuse(uint64_t page, uint32_t page_gen, uint64_t view, uint64_t cached_page, uint32_t cached_gen,
                          uint64_t cached_view) {
    return cached_view != 0 && page == cached_page && page_gen == cached_gen && view == cached_view;
}
struct SubmittedPage {   // (a page no capture holds, as of pgen and view: the read from guest memory stands)
    uint64_t page = ~0ull;
    uint32_t pgen = 0;
    uint64_t view = 0;
};
// (hookshot, 11-09/10) 32 of them a thread, by page: a handle program reads a uniform word on one page and a storage buffer
// word on another, and with one page kept nearly every read missed and took pools_mu (program_for's answer handles). A page a
// capture holds is not kept: its words are copied from the capture under pools_mu at each read, not the whole 4 KB page into
// a copy of the thread's own (that copy was a third of the replay's thread in Kokiri Forest on NVIDIA Linux)
constexpr int kSubmittedPages = 32;
thread_local SubmittedPage submitted_pages[kSubmittedPages];
// (RX_VK_SUBMITTED_PAGES=1: one slot, every page in it, as before)
inline SubmittedPage& submitted_page_for(uint64_t page) {   // (a page and its neighbours, and pages 32 apart, in different slots)
    static const bool one = getenv("RX_VK_SUBMITTED_PAGES") && atoi(getenv("RX_VK_SUBMITTED_PAGES")) == 1;
    return submitted_pages[one ? 0 : (page + (page >> 5) * 13) & (kSubmittedPages - 1)];
}
inline bool submitted_known(uint64_t page, uint32_t pgen, uint64_t view) {
    const SubmittedPage& sp = submitted_page_for(page);
    return submitted_page_reuse(page, pgen, view, sp.page, sp.pgen, sp.view);
}
bool late_fix_slot_pending(uint32_t gen, uint32_t slot, uint64_t* value);   // (TICK-060, below)
bool guarded_copy(void* dst, const void* src, size_t n);   // (below)
std::atomic<int64_t> st_late_def_full{0}, st_late_reads{0}, st_late_syncs{0};   // (TICK-060)
// (PIPE3) reads that took guest memory for a page whose capture entry was taken before a write since (the capture's copy is not
// what the submission was given): with the order thread the game has written the next frame's bytes by the time the replay reads,
// so this is the read outside the submission's capture view. Counted per read, published in batches of 256 (it is on the
// replay's hot path).
std::atomic<int64_t> st_read_late{0};

bool memory_read_as_submitted(uint64_t gpu, void* dst, uint64_t n) {
    if (cap_only_gpu()) cap_excl_note(gpu, n, "a replay read as submitted");
    // (once a capture exists, every uniform word took pools_mu to ask whether its page was in one. A page in none keeps that
    // answer until a stamp or a new capture)
    if (!host->gpu_read(gpu, dst, n)) return false;
    if (!n || !capture_on() || !captures_seen.load(std::memory_order_relaxed)) return true;
    const uint64_t guest = gpu < (1ull << 40) ? gpu : host->gpu_guest(gpu);
    if (!guest) return true;
    const uint64_t page0 = guest >> kPageShift, page1 = (guest + n - 1) >> kPageShift;
    const uint64_t view = cap_view_gen.load(std::memory_order_acquire);
    if (page0 == page1 && submitted_known(page0, page_gen(page0), view)) return true;
    if (memory_late_fix_pending()) replay_sub_complete_if_pending();   // (stream SUB1: a late slot's wait below may be for a submission whose end is not sent yet: sent first, outside pools_mu)
    static std::atomic<int64_t> reads{0}, pages_from{0};
    int64_t from = 0;
    // (RX_VK_LATE_WAIT_OUT, on by default (=0: as before): the wait for a late slot's value below ran under pools_mu, 0.1-0.6 s at a time
    // in the zone tour, while every thread that needs pools_mu (and the ParLock each took before it) stood behind it: ParLock holds of
    // 100-2000 ms at gpu_buffer_bind_main. Now the read is given up where it finds one pending: pools_mu released, the value waited for and its
    // fixes applied (memory_late_fix_apply: late_fix_mu alone orders it), the guest bytes read again, and the read starts over under the
    // lock, as many as three times; a fourth waits under the lock as before. The same checks run under the lock on the state after the wait)
    static const bool late_out = [] { const char* e = getenv("RX_VK_LATE_WAIT_OUT"); return !e || atoi(e) != 0; }();
    {
        std::unique_lock<SrwMutex> lk(pools_mu);
        bool late_read = false;
        bool out_wait = false;
        uint64_t out_lv = 0;
        int out_tries = 0;
        auto overlay = [&](const uint64_t guest, uint8_t* const dst, const uint64_t n) {   // (the capture's pages over [guest, guest + n) of guest memory, into dst)
        bool stale = false;
        for (uint64_t page = guest >> kPageShift; page < (guest + n + 4095) >> kPageShift; page++) {
            bool old_entry = false;
            const CapEntry e = cap_entry_view(page, &old_entry);   // (stream SUB1: the entry of the submission the thread records)
            if (!e.gen) continue;
            if (!old_entry && e.gen != page_gen(page)) { stale = true; continue; }
            auto b = cap_bufs.find(e.gen);
            if (b == cap_bufs.end() || !b->second.map) continue;
            const uint64_t a = std::max(page << kPageShift, guest), z = std::min((page + 1) << kPageShift, guest + n);
            // (TICK-060, RX_VK_LATE_DEFER) a late slot whose fix is pending: its value waited for and the fixes reached made here
            // (TICK-060m), so this read and the GPU take the same bytes, the slot's, as with the take's wait. Only past the wait's
            // timeouts (the value not reached in 2 s) guest memory as it is, not kept for the next reads
            if (uint64_t lv = 0; late_fix_slot_pending(e.gen, e.slot, &lv)) {
                if (late_out && out_tries < 3) {
                    out_wait = true, out_lv = lv;
                    return;
                }
                vk_timeline_wait_sent(lv);
                memory_late_fix_apply(vk_timeline_completed());
                st_late_reads.fetch_add(1, std::memory_order_relaxed);
                if (late_fix_slot_pending(e.gen, e.slot, nullptr)) {
                    guarded_copy((uint8_t*)dst + (a - guest), (const uint8_t*)host->guest_base() + a, z - a);
                    late_read = true;
                    from++;
                    continue;
                }
            }
            if (const uint8_t gm = b->second.gmask && e.slot < b->second.gmask->size() ? (*b->second.gmask)[e.slot] : 0xff; gm != 0xff) {
                // (sprint 5: its granules only, over what guest memory holds; the page whole from its next capture on)
                for (unsigned k = 0; k < 8; k++) {
                    if (!(gm >> k & 1)) continue;
                    const uint64_t g0 = (page << kPageShift) + (uint64_t)k * 512, a2 = std::max(a, g0), z2 = std::min(z, g0 + 512);
                    if (a2 < z2)
                        cap_read_copy((uint8_t*)dst + (a2 - guest), (const uint8_t*)b->second.map + (uint64_t)e.slot * 4096 + (a2 - (page << kPageShift)), z2 - a2);
                }
                if (PageX* x = pagex(page, true); x && !x->full) x->full = 1, st_gran_made_full.fetch_add(1, std::memory_order_relaxed);
                late_read = true;   // (not kept as the page's whole copy below)
                from++;
                continue;
            }
            cap_read_copy((uint8_t*)dst + (a - guest), (const uint8_t*)b->second.map + (uint64_t)e.slot * 4096 + (a - (page << kPageShift)), z - a);
            from++;
        }
        if (stale) {   // (PIPE3: a page of it was written after the copy the read took: guest memory as it is now)
            static thread_local int64_t tl = 0;
            if (++tl >= 256) st_read_late.fetch_add(tl, std::memory_order_relaxed), tl = 0;
        }
        };
        // (longshot 7daafa7a, #1553, d87dd600; RX_VK_READ_MAPPED=0: as before) A read of a virtual GPU address (1 TB and up: a
        // sparse mapping) across a page boundary takes the page after the first from wherever that page maps, not from the
        // guest page after the first one: neighbours in a virtual range can be unrelated physical pages, and the capture's copy
        // of the wrong one was laid over the live bytes the read had already made
        static const bool mapped_on = !getenv("RX_VK_READ_MAPPED") || atoi(getenv("RX_VK_READ_MAPPED")) != 0;
        const bool segmented = mapped_on && gpu >= (1ull << 40) && n > 4096 - (gpu & 4095);
        for (;;) {
            if (segmented) {
                const uint64_t limit = host->guest_size();
                for (uint64_t at = 0; at < n && !out_wait;) {
                    const uint64_t bytes = std::min<uint64_t>(n - at, 4096 - ((gpu + at) & 4095));
                    const uint64_t physical = at ? host->gpu_guest(gpu + at) : guest;
                    if (physical && physical < limit && bytes <= limit - physical) overlay(physical, (uint8_t*)dst + at, bytes);
                    at += bytes;
                }
            } else {
                overlay(guest, (uint8_t*)dst, n);
            }
            if (!out_wait) break;
            lk.unlock();   // (the wait outside pools_mu, then everything read again under it)
            vk_timeline_wait_sent(out_lv);
            memory_late_fix_apply(vk_timeline_completed());
            st_late_reads.fetch_add(1, std::memory_order_relaxed);
            host->gpu_read(gpu, dst, n);
            lk.lock();
            out_wait = false, late_read = false, from = 0;
            out_tries++;
        }
        // (stream SUB1: not for a worker whose capture limit is behind the newest: its answer is for its submission's view only)
        const bool behind = tl_rec_set && tl_cap_limit && tl_cap_limit != cap_latest.load(std::memory_order_relaxed);
        if (!segmented && page0 == page1 && !late_read && from == 0 && !behind) {   // (in no capture: guest memory stands for its next words too)
            SubmittedPage& submitted_page = submitted_page_for(page0);
            submitted_page.page = page0;
            submitted_page.pgen = page_gen(page0);
            submitted_page.view = cap_view_gen.load(std::memory_order_relaxed);
        }
    }
    pages_from += from;
    if (++reads % 20000 == 0)
        logf("vk: replay reads of guest memory as submitted: %lld (%lld pages from the captures); of them %lld took guest memory for a "
             "page written after its capture's copy (at least: counted in batches)",
             (long long)reads.load(), (long long)pages_from.load(), (long long)st_read_late.load());
    return true;
}

uint64_t memory_capture_view() {
    const uint64_t v = cap_view_gen.load(std::memory_order_acquire);
    // (stream SUB1: a worker behind the newest capture has a view of its own: what it reads is not what the replay thread reads at the same number)
    if (tl_rec_set && tl_cap_limit && tl_cap_limit != cap_latest.load(std::memory_order_relaxed))
        return (1ull << 63) | ((uint64_t)tl_cap_limit << 32) | (v & 0xffffffffu);
    return v;
}
uint32_t memory_page_stamp(uint64_t gpu) {
    const uint64_t guest = gpu < (1ull << 40) ? gpu : host->gpu_guest(gpu);
    const uint64_t page = guest >> kPageShift;
    if (!guest || page >= kPages || guest >= host->guest_size()) return 0;   // (longshot 7daafa7a, #1553: not past the generation table)
    return page_gen(page);
}

bool memory_has_shadow(uint64_t guest, uint64_t n) {
    if (!n || !shadow_n.load(std::memory_order_relaxed)) return false;
    std::lock_guard lk(shadow_mu);
    for (uint64_t r = guest >> 21; r <= (guest + n - 1) >> 21; r++) {
        if (!shadow_regions.count((uint32_t)r)) continue;
        const uint64_t p0 = std::max(guest >> 12, r << 9), p1 = std::min((guest + n + 4095) >> 12, (r + 1) << 9);
        for (uint64_t p = p0; p < p1; p++)
            if (shadow.count((uint32_t)p)) return true;
    }
    return false;
}

/// (RX_VK_TEX_CAPTURE_OFF_FILE=<path> (A/B): while that file exists the uploads read guest memory as before)
bool overlay_off() {
    static const char* path = getenv("RX_VK_TEX_CAPTURE_OFF_FILE");
    if (!path) return false;
    static std::atomic<int64_t> next{0};
    static std::atomic<bool> off{false};
    const int64_t now = GetTickCount64();
    if (now >= next.load(std::memory_order_relaxed)) {
        next.store(now + 200, std::memory_order_relaxed);
        const bool v = GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
        if (v != off.exchange(v)) logf("vk: texture storage as submitted: %s (A/B file)", v ? "OFF" : "on");
    }
    return off.load(std::memory_order_relaxed);
}
std::atomic<int64_t> st_overlaid{0}, st_differed{0};   // (pages read from the shadow; of them, ones guest memory had changed)
std::atomic<int64_t> st_first_live{0};   // (pages a first upload read from guest memory: their copy was an older capture's)
std::atomic<int64_t> st_again_live{0};   // (the same for re-uploads, RX_VK_REUPLOAD_OWN)
// (PIPE3) with the order thread the replay runs a frame or more after its submission: a page the game wrote after that submit
// and a later capture took is in the shadow as the *next* frame's bytes, and a read of it here takes them (guest memory holds
// them too). Counted and logged: it is a read of the replay outside its submission's capture view, one frame of picture.
std::atomic<int64_t> st_after_submit{0};   // (pages read from guest memory whose shadow copy is a later capture's than a non-empty own one)
std::atomic<int64_t> st_no_own{0};         // (pages read from guest memory where the submission's capture took no page of its own)
std::atomic<int64_t> st_earlier_used{0};   // (re-upload pages served from an earlier capture's copy: the page as of the submit)
/// (PIPE3) the replay on an order thread (RX_VK_ORDER_THREAD): its reads run a frame or more after the submission they belong to
bool ot_late_reads() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_ORDER_THREAD");
        return e && atoi(e) != 0;
    }();
    return v;
}

// ---- (issue 66) a texture's first upload: only the copies its own submission's capture took ----
// OoT reuses a texture's storage for a new one (the Market's lightmaps, BC6H/BC7 atlases, and its ASTC materials, streamed in
// after arrival) and fills it after submitting the draws that sample it: the console's GPU, running that work later, reads the
// new bytes. The copies the capture kept of those pages were the old texture's, taken 27-267 captures (7-70 frames) earlier
// and never taken again, since the game had not written them before the submit; the first upload read them, and the next
// frame's upload of the pages written since put the right bytes in: one frame of lighting blown out to magenta and white,
// or a roof, a timber frame or a banner in another material's colours (RX 9070 XT, RADV). A first upload now takes a page's
// copy only when the submission being recorded took it (written before that submit and again since: what the copies are for,
// MK World's terrain tiles, which the game rewrites right after the submit that draws them); a copy from an earlier capture
// is the page as it was before the texture existed, and guest memory is read instead. A re-upload: reupload_own_on, below.
// RX_VK_FIRST_UPLOAD_OWN=0: as before
bool first_upload_own_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_FIRST_UPLOAD_OWN");
        const bool v = !e || atoi(e) != 0;
        logf("vk: a texture's first upload takes %s (RX_VK_FIRST_UPLOAD_OWN)",
             v ? "only its own submission's copies of its storage" : "every copy of its storage, as before");
        return v;
    }();
    return on;
}

// ---- (issue 66) a texture's re-upload: the same, only the copies its own submission's capture took ----
// With the first uploads fixed, the Market still flashed now and then: bursts of 10-15 one-frame flashes over ~10 s, 20-35 s
// after an arrival (the picture blown out to white and magenta, a bloom, walls and ground in lighter colours, or both blue
// banners white). OoT rewrites the scene's lightmaps (BC6H 1528x920x3 and 1120x1516x3, BC5 2240x3032) and ASTC materials in
// place in that time, every ~9 frames, writing a page more than once. A re-upload in such a frame took 350-7,000 pages from
// earlier captures' copies (none of them the recorded submission's) that differed from guest memory: a capture had taken
// the page between two of those writes, and the next frame's re-upload, from copies equal to guest memory, put the right
// bytes back. Of 28 flashes in two runs, 27 fell within two frames of such a re-upload; the other was a first upload. A
// re-upload now takes a page's copy only when the submission being recorded took it, and guest memory for a page whose copy
// is an earlier capture's, as a first upload does (a copy equal to guest memory gives the same bytes either way).
// RX_VK_REUPLOAD_OWN=0: every copy, as before
bool reupload_own_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_REUPLOAD_OWN");
        const bool v = !e || atoi(e) != 0;
        logf("vk: a texture's re-upload takes %s (RX_VK_REUPLOAD_OWN)",
             v ? "only its own submission's copies of its storage" : "every copy of its storage, as before");
        return v;
    }();
    return on;
}

const uint8_t* memory_as_submitted(uint64_t guest, const uint8_t* live, uint64_t n, std::vector<uint8_t>& scratch, bool first,
                                   bool again) {
    if (!n || !shadow_n.load(std::memory_order_relaxed) || overlay_off()) return live;
    const bool own_only = first ? first_upload_own_on() : again && reupload_own_on();
    const uint64_t own = shadow_seq_own.load(std::memory_order_relaxed);
    // (PIPE3) a re-upload with the order thread: the page's newest copy up to the submission's own is the page as it was at the
    // submit (a write before that submit would have been copied by its capture), and it is taken rather than guest memory, which
    // by now holds the frame after the submission's. What no copy up to it holds (the game wrote the page after the submit and a
    // later capture took it, or none ever did) is still read from guest memory and counted: that needs a view per submission.
    static const bool earlier_on = ot_late_reads();
    std::lock_guard lk(shadow_mu);
    bool any = false;
    for (uint64_t r = guest >> 21; r <= (guest + n - 1) >> 21; r++) {
        if (!shadow_regions.count((uint32_t)r)) continue;
        const uint64_t p0 = std::max(guest >> 12, r << 9), p1 = std::min((guest + n + 4095) >> 12, (r + 1) << 9);
        for (uint64_t p = p0; p < p1; p++) {
            auto it = shadow.find((uint32_t)p);
            if (it == shadow.end()) continue;
            if (own_only && it->second.seq != own) {
                if (earlier_on && again && own && it->second.seq && it->second.seq < own) {
                    st_earlier_used.fetch_add(1, std::memory_order_relaxed);   // (the page as of the submit: taken below)
                } else {
                    if (earlier_on) {
                        if (!own) {   // (the submission's capture took no page: no copy of it is that submission's)
                            const int64_t seen = st_no_own.fetch_add(1, std::memory_order_relaxed) + 1;
                            // (counted a page at a time: 3000 a second in the Market on an RTX 4060, 11 million in an hour, and the line
                            // was logged every 1024th: 570 to 690 lines in a 6-minute log. The first 4, then one a minute)
                            static LogEvery no_own_log(4, 60000);
                            if (no_own_log.due(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::steady_clock::now().time_since_epoch()).count()))
                                logf("vk: texture read with no capture of its own submission (%lld so far, texture frame %llu): page %#llx, the "
                                     "shadow's copy %llu (the game wrote it after the submit, or long before it; this line: the first 4, then one a minute)",
                                     (long long)seen, (unsigned long long)texture_frame_no(), (unsigned long long)(p << 12),
                                     (unsigned long long)it->second.seq);
                        } else if (it->second.seq > own) {   // (a later capture's copy: the page was written after the submit)
                            const int64_t seen = st_after_submit.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (seen <= 12 || seen % 64 == 0)
                                logf("vk: texture read outside its submission's capture (%lld so far, texture frame %llu): page %#llx, the "
                                     "submission's own capture %llu, the copy %llu (the game wrote it after the submit)",
                                     (long long)seen, (unsigned long long)texture_frame_no(), (unsigned long long)(p << 12),
                                     (unsigned long long)own, (unsigned long long)it->second.seq);
                        }
                    }
                    (first ? st_first_live : st_again_live).fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }
            if (!any) {
                any = true;
                if (scratch.data() != live) scratch.assign(live, live + n);
            }
            const uint64_t a = std::max(p << 12, guest), b = std::min((p + 1) << 12, guest + n);
            st_overlaid++;
            if (std::memcmp(scratch.data() + (a - guest), it->second.b.get() + (a - (p << 12)), b - a)) st_differed++;
            std::memcpy(scratch.data() + (a - guest), it->second.b.get() + (a - (p << 12)), b - a);
        }
    }
    static std::atomic<int64_t> served{0};
    if (any && served.fetch_add(1) % 2000 == 0)
        logf("vk: texture storage read as submitted (%lld times; %lld pages from the copies, %lld of them rewritten in "
             "guest memory since their submit; %zu pages kept, %zu spans, %llu MB; %lld pages of first uploads read from guest "
             "memory over an earlier capture's copy, %lld of re-uploads; %lld of the reads took a page a later capture had "
             "taken (own capture not empty), %lld had no page of their own submission's capture, %lld of re-uploads took an earlier copy)",
             (long long)served.load(), (long long)st_overlaid.load(), (long long)st_differed.load(), shadow.size(), tex_spans.size(),
             (unsigned long long)(tex_merged_bytes >> 20), (long long)st_first_live.load(), (long long)st_again_live.load(),
             (long long)st_after_submit.load(), (long long)st_no_own.load(), (long long)st_earlier_used.load());
    return any ? scratch.data() : live;
}

void memory_drop_shadow(uint64_t guest, uint64_t size) {
    if (!size || !shadow_n.load(std::memory_order_relaxed)) return;
    std::lock_guard lk(shadow_mu);
    shadow_drop_range(guest, guest + size);
}

// ---- (EvilBoyce) GPU results by page: the submission that last wrote a page into guest memory ----
// For invalidate (vk_replay.cpp): a CPU read of GPU results waits until the submission that writes them there is done, as
// the console's coherent memory has them once that work is. Guest page number -> the recording's timeline value (write-backs
// from a mirror, and small bindings written in place). RX_VK_NO_READBACK_WAIT=1: none
namespace {
std::mutex wb_pages_mu;
// (each page's value: the timeline value of its last write-back, 0 for never, in chunks of kChunkPages made when a page of
// the chunk is first written back, as the page generations above. Write-backs are of imported pools only, which lie in the
// GPU's windows, so few chunks are ever made. Values are never lowered or dropped: the readers (memory_writeback_value's
// "ever written back" and its value against the GPU's progress, and the capture's wait, the same compare) read one the GPU
// is past as "written back, nothing to wait for", whatever it is. tests/test_wb_pages.py)
struct WbPages {
    std::vector<std::unique_ptr<uint64_t[]>> chunks = std::vector<std::unique_ptr<uint64_t[]>>(kPages / kChunkPages);
    bool any = false;
    void set(uint64_t page, uint64_t value) {
        if (page >= kPages) return;
        auto& c = chunks[page / kChunkPages];
        if (!c) {
            c.reset(new uint64_t[kChunkPages]);
            std::fill(c.get(), c.get() + kChunkPages, 0ull);
        }
        c[page % kChunkPages] = value;
        any = true;
    }
    uint64_t get(uint64_t page) const {
        if (page >= kPages) return 0;
        const auto& c = chunks[page / kChunkPages];
        return c ? c[page % kChunkPages] : 0;
    }
    /// the largest value of pages first..last (0: none), and whether any had one; a chunk never made is skipped whole
    uint64_t max_in(uint64_t first, uint64_t last, bool* ever) const {
        uint64_t v = 0;
        for (uint64_t p = first; p <= last && p < kPages;) {
            const uint64_t end = (p / kChunkPages + 1) * kChunkPages;   // (the first page past p's chunk)
            const auto& c = chunks[p / kChunkPages];
            if (!c) {
                p = end;
                continue;
            }
            for (; p <= last && p < end; p++)
                if (const uint64_t pv = c[p % kChunkPages]) {
                    if (ever) *ever = true;
                    v = std::max(v, pv);
                }
        }
        return v;
    }
    bool empty() const { return !any; }
} wb_pages;
void wb_pages_note(uint64_t guest_lo, uint64_t guest_hi, uint64_t value, bool trace = true) {
    static const bool off = getenv("RX_VK_NO_READBACK_WAIT") != nullptr;
    // (trace false: a checked staged write-back, traced where it lands, memory_staged_apply)
    if (trace && guest_hi > guest_lo) trace_gpu(MKWVK_TRACE_WRITEBACK, guest_lo, guest_hi - guest_lo, 0, value);
    if (off || !value || guest_hi <= guest_lo) return;
    std::lock_guard lk(wb_pages_mu);
    for (uint64_t p = guest_lo >> kPageShift; p <= (guest_hi - 1) >> kPageShift; p++) wb_pages.set(p, value);
}
} // namespace
uint64_t memory_writeback_value(uint64_t guest, uint64_t size, bool* ever) {
    uint64_t v = 0;
    if (ever) *ever = false;
    if (!size) return 0;
    std::lock_guard lk(wb_pages_mu);
    if (wb_pages.empty()) return 0;
    v = wb_pages.max_in(guest >> kPageShift, (guest + size - 1) >> kPageShift, ever);
    return v;
}

/// A copy that fails instead of faulting on a page unmapped meanwhile (structured exception handling: the common case
/// costs a memcpy; ReadProcessMemory per page was ~2.3 us each). Not inlined, and the copy a call: without
/// -fasync-exceptions clang catches a fault in a __try block only across a call, and a 4 KB memcpy inlined into the
/// block (the per-page retry) faulted past the handler: the crash that kept the texture storage out of the capture.
void* (*volatile guarded_memcpy)(void*, const void*, size_t) = std::memcpy;
#ifdef _WIN32
__declspec(noinline) bool guarded_copy(void* dst, const void* src, size_t n) {
    __try {
        guarded_memcpy(dst, src, n);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
    return true;
}
#else
// (linux: the guest window is one mapping that stays readable, decommitted pages read as zero: nothing to fault on)
bool guarded_copy(void* dst, const void* src, size_t n) {
    guarded_memcpy(dst, src, n);
    return true;
}
#endif
// (TICK-037) The capture's copies with streaming stores. The capture buffers (25 kept and the spares, 5-10 MB each) are never in
// the CPU's cache when a capture fills them, so a plain copy read every line of them from DRAM before writing it (~40 MB a frame of
// it, on the game's main thread, the other game threads mostly idle meanwhile): bandwidth, not threads, held the copy (four helpers
// or eight, the same time). Streaming stores skip that read: ~0.43 -> ~0.31 ms for a 10 MB capture on this machine (5 threads,
// the source just written by 6 others). What the buffers hold is the same; the stores are fenced before the capture is handed on.
// RX_VK_CAPTURE_STREAM=0: memcpy, as before
#if defined(__AVX2__)
__attribute__((noinline)) void* stream_memcpy(void* dst, const void* src, size_t n) {
    if (((uintptr_t)dst & 31) || (n & 127)) return std::memcpy(dst, src, n);
    uint8_t* d = static_cast<uint8_t*>(dst);
    const uint8_t* s = static_cast<const uint8_t*>(src);
    for (size_t o = 0; o < n; o += 128) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + o));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + o + 32));
        const __m256i c = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + o + 64));
        const __m256i e = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + o + 96));
        _mm256_stream_si256(reinterpret_cast<__m256i*>(d + o), a);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(d + o + 32), b);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(d + o + 64), c);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(d + o + 96), e);
    }
    return dst;
}
void stream_fence() { _mm_sfence(); }
bool stream_on() {
    static const bool v = !getenv("RX_VK_CAPTURE_STREAM") || atoi(getenv("RX_VK_CAPTURE_STREAM")) != 0;
    return v;
}
#else
void* stream_memcpy(void* dst, const void* src, size_t n) { return std::memcpy(dst, src, n); }
void stream_fence() {}
bool stream_on() { return false; }
#endif
void* (*volatile guarded_stream_memcpy)(void*, const void*, size_t) = stream_memcpy;
#ifdef _WIN32
__declspec(noinline) bool guarded_copy_stream(void* dst, const void* src, size_t n) {   // (as guarded_copy)
    __try {
        guarded_stream_memcpy(dst, src, n);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
    return true;
}
#else
bool guarded_copy_stream(void* dst, const void* src, size_t n) {
    guarded_stream_memcpy(dst, src, n);
    return true;
}
#endif
// ---- a capture's copies: on the submitting thread and two helpers, four from 12 CPU threads (RX_VK_CAPTURE_THREADS=<n>, 0-4): ~9 MB of the
// game's dynamic data a submit, four submits a frame, ~1.4 ms on the game's thread each with one ----
// (a page written and then unmapped before the submit faulted a plain copy: ReadProcessMemory fails on it instead.
// VirtualQuery per page took ~1 ms each in this address space: 22 ms a submit for 18 pages) (runs of adjacent pages
// in one copy each, page by page only where a run fails; page i into slot i)
struct ClaimJob;
struct CopyPart {
    const uint32_t* pages; int64_t i0, i1; uint8_t* out; uint8_t* ok;
    // (TICK-043, RX_VK_CAPTURE_SCAN_SPLIT: a part of the submit's scan of the write marks instead: these ranges, the pages into *res)
    const uint64_t (*ranges)[2] = nullptr; int nr = 0; uint32_t** res = nullptr; int64_t* res_n = nullptr;
    ClaimJob* claim = nullptr;   // (TICK-061, RX_VK_CAPTURE_CLAIM: a token for a copy whose chunks are claimed, see copy_pages)
    uint64_t* hash = nullptr; uint8_t* hok = nullptr;   // (TICK-060, RX_VK_CAPTURE_HASH: page i's 16 chunk hashes at hash + 16 i)
};
// (HeyListen TICK-060) RX_VK_CAPTURE_HASH: the capture's copy also makes the mirror syncs' chunk hashes (TICK-048's diff) of the
// bytes it copies, page by page in one pass (msync_diff::copy_hash_page: each 32-byte load stored and hashed from one register,
// so the hashes are those of the slot's bytes even with the game writing the page meanwhile). The diff hashed each synced page
// again on the Presentation Thread from the capture buffer, which the streaming stores had left in DRAM: on PC 3050 (i5-10400F)
// ~4 ms of the frame's ~5.6 ms mirror pre-sync, on the thread the frame waits for once RX_VK_LATE_DEFER takes the late-page wait
// off it (RX_VK_MSYNC_DIFF=0 there: 1.5 ms, with 30 MB more over the x4 link). The sync takes a slot's hashes when the copy made
// them (hok) and hashes it as before otherwise: a page the copy could not read whole, the pre-copy's (RX_VK_CAPTURE_PRECOPY), a
// late page copied again after the take (its slot's hashes dropped). Same hashes, same copies, same mirror. Only with the diff on
// (RX_VK_MSYNC_DIFF, by default on links of 8 GB/s or less) and AVX2 builds. On by default since the PC 3050 confirm (TICK-060; =0: off). tests/test_msync_diff.cpp
namespace { int diff_mode(); }   // (below, in this file's anonymous namespace)
bool capture_hash_on() {
#if defined(__AVX2__)
    static const bool v = [] {
        // (TICK-060: on by default after the PC 3050 confirm, wherever the diff is on; =0 off)
        const bool on = (!getenv("RX_VK_CAPTURE_HASH") || atoi(getenv("RX_VK_CAPTURE_HASH")) != 0) && diff_mode() != 0;
        if (on) logf("vk: the capture's copy makes the mirror syncs' chunk hashes (RX_VK_CAPTURE_HASH)");
        return on;
    }();
    return v;
#else
    return false;
#endif
}
#ifdef _WIN32
__declspec(noinline) bool guarded_copy_hash(uint8_t* dst, const uint8_t* src, uint64_t* h, bool nt) {   // (as guarded_copy)
    __try {
        msync_diff::copy_hash_page(dst, src, h, nt);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
    return true;
}
#else
bool guarded_copy_hash(uint8_t* dst, const uint8_t* src, uint64_t* h, bool nt) {
    msync_diff::copy_hash_page(dst, src, h, nt);
    return true;
}
#endif
std::atomic<int64_t> st_hash_made{0}, st_hash_used{0}, st_hash_again{0};   // (TICK-060: slots hashed by the copy; syncs that used them, that hashed)
void copy_part(const CopyPart& w) {
    uint8_t* const base = (uint8_t*)host->guest_base();   // (guest addresses: no GPU translation per page)
    const uint64_t gsize = host->guest_size();
    const bool stream = stream_on();   // (TICK-037: streaming stores, fenced below)
    if (w.hash) {   // (TICK-060: page by page, each copied and hashed in one pass)
        int64_t made = 0;
        for (int64_t i = w.i0; i < w.i1; i++) {
            const uint64_t ga = (uint64_t)w.pages[i] << kPageShift;
            if (ga + 4096 > gsize) continue;
            if (guarded_copy_hash(w.out + (uint64_t)i * 4096, base + ga, w.hash + (uint64_t)i * msync_diff::kChunks, stream))
                w.ok[i] = 1, w.hok[i] = 1, made++;
            else
                w.ok[i] = guarded_copy(w.out + (uint64_t)i * 4096, base + ga, 4096);
        }
        if (stream) stream_fence();
        st_hash_made.fetch_add(made, std::memory_order_relaxed);
        return;
    }
    for (int64_t i = w.i0; i < w.i1;) {
        const uint64_t ga = (uint64_t)w.pages[i] << kPageShift;
        if (ga + 4096 > gsize) { i++; continue; }
        int64_t j = i + 1;
        while (j < w.i1 && w.pages[j] == w.pages[j - 1] + 1 && ((uint64_t)w.pages[j] << kPageShift) + 4096 <= gsize) j++;
        if (stream ? guarded_copy_stream(w.out + (uint64_t)i * 4096, base + ga, (SIZE_T)(j - i) * 4096)
                   : guarded_copy(w.out + (uint64_t)i * 4096, base + ga, (SIZE_T)(j - i) * 4096)) {
            std::memset(w.ok + i, 1, (size_t)(j - i));
        } else {
            for (int64_t q = i; q < j; q++)
                w.ok[q] = guarded_copy(w.out + (uint64_t)q * 4096, base + ((uint64_t)w.pages[q] << kPageShift), 4096);
        }
        i = j;
    }
    if (stream) stream_fence();   // (the streaming stores visible before the part is counted done)
}
struct CopyHelpers {
    std::mutex mu;
    std::condition_variable cv, done;
    std::deque<CopyPart> parts;
    int pending = 0;
    bool started = false;
} copy_helpers;
// ---- (TICK-061, C1) RX_VK_CAPTURE_CLAIM=1 (off by default): the capture's copy in chunks claimed by whoever is free ----
// The copy was cut into k = helpers + 1 equal parts; the submitter copied part 0 and then slept until the slowest helper was
// through. With the game's job group on every core (HOS_NVN_HOLD=2's held flush runs beside it) a helper was often scheduled
// late, and the copy ended with the last part to start (1.36 ms held against 0.6 ms on an idle machine, TICK-054). Here the
// pages are cut into chunks of `chunk` pages, claimed from one atomic counter by the submitter and every helper that wakes in
// time; the submitter claims until none is left, so a helper that never got a core leaves nothing undone.
// Same output, by construction: chunk [i0, i1) is copied by exactly one thread with copy_part, which writes page i into slot i
// (out + i * 4096) and ok[i], as before; a run of adjacent pages cut at a chunk's edge is two copies of the same bytes into the
// same slots (and a failing run falls back page by page within each chunk, so ok[] gets the same per-page answer). The copy reads
// guest memory as before: the order the threads read pages in changes, and the capture always allowed any order (it ran on 5
// threads already). Visibility: copy_part fences its streaming stores; a helper drops its use count under copy_helpers.mu after
// its last chunk, and the submitter waits on that mutex for the count to reach 0, so every store is visible to it when
// copy_pages returns, as with the pending count before.
// Lifetime: the job lives on the submitter's stack. A token not popped yet is removed by the submitter (under the mutex) before
// it waits; a token popped holds `users`, which the submitter waits for. No helper touches the job after copy_pages returns.
struct ClaimJob {
    const uint32_t* pages;
    int64_t n;
    uint8_t* out;
    uint8_t* ok;
    int64_t chunk;
    std::atomic<int64_t> next{0};
    int users = 0;   // (helpers that popped a token and have not finished: copy_helpers.mu)
    // (TICK-061, E3: other work cut the same way: fn(ctx, i0, i1) for each chunk instead of copy_part; null: the copy)
    void (*fn)(void* ctx, int64_t i0, int64_t i1) = nullptr;
    void* ctx = nullptr;
    // (stream R4, RX_VK_CLAIM_HASH: the copy's chunk hashes, as CopyPart's. A claimed copy made none (RX_VK_CAPTURE_CLAIM went on by default
    // after TICK-060's hashing copy), and the mirror syncs' chunk diff hashed every page again on the replay thread: 3.7 ms of a
    // frame's 5.4 ms pre-sync on the PC 3050, whose link is slow enough for the diff to be on)
    uint64_t* hash = nullptr;
    uint8_t* hok = nullptr;
};
bool claim_hash_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_CLAIM_HASH");
        const bool v = !e || atoi(e) != 0;   // (on by default: PC 3050, castle-move, 3 against 3: 31.6 -> 36.1 fps; =0: as before)
        if (v) logf("vk: a claimed capture copy makes the chunk hashes too (RX_VK_CLAIM_HASH)");
        return v;
    }();
    return on;
}
bool capture_claim_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_CAPTURE_CLAIM");
        const bool v = e && atoi(e) != 0;
        logf("vk: the capture's copy: %s (RX_VK_CAPTURE_CLAIM)", v ? "chunks claimed by the submitter and the helpers" : "equal parts, as before");
        return v;
    }();
    return on;
}
int64_t claim_chunk_pages(int64_t n, int participants) {
    // (RX_VK_CAPTURE_CLAIM=<n> >= 8: n pages a chunk; 1: about four chunks a participant, 16 to 256 pages (64 KB to 1 MB))
    static const int64_t fixed = getenv("RX_VK_CAPTURE_CLAIM") ? atoll(getenv("RX_VK_CAPTURE_CLAIM")) : 0;
    if (fixed >= 8) return fixed;
    return std::clamp<int64_t>(n / (4 * std::max(participants, 1)), 16, 256);
}
void claim_run(ClaimJob& j) {
    for (;;) {
        const int64_t i0 = j.next.fetch_add(j.chunk, std::memory_order_relaxed);
        if (i0 >= j.n) return;
        if (j.fn) j.fn(j.ctx, i0, std::min(i0 + j.chunk, j.n));
        else {
            CopyPart w{j.pages, i0, std::min(i0 + j.chunk, j.n), j.out, j.ok};
            w.hash = j.hash, w.hok = j.hok;
            copy_part(w);
        }
    }
}
void copy_helpers_start_locked();
/// The job's chunks on this thread and `helpers` copy helpers (those that wake in time), until every chunk is done (see ClaimJob:
/// the tokens no helper took are removed, the ones taken waited for). One at a time: the captures' submit_order_mu, or pools_mu
void claim_all(ClaimJob& job, int helpers) {
    {
        std::lock_guard lk(copy_helpers.mu);
        copy_helpers_start_locked();
        for (int i = 0; i < helpers; i++) {
            CopyPart t{job.pages, 0, 0, job.out, job.ok};
            t.claim = &job;
            copy_helpers.parts.push_back(t);
        }
        copy_helpers.pending += helpers;
    }
    copy_helpers.cv.notify_all();
    claim_run(job);   // (returns once every chunk is claimed: by it or by a helper still on one)
    std::unique_lock lk(copy_helpers.mu);
    int left = 0;   // (tokens no helper took in time: nobody will, they go)
    for (auto it = copy_helpers.parts.begin(); it != copy_helpers.parts.end();)
        if (it->claim == &job) it = copy_helpers.parts.erase(it), left++;
        else ++it;
    copy_helpers.pending -= left;
    if (copy_helpers.pending == 0) copy_helpers.done.notify_all();
    copy_helpers.done.wait(lk, [&job] { return job.users == 0; });
}
std::atomic<int64_t> st_claim_copies{0}, st_claim_helped{0};   // (copies made with claiming; tokens a helper took in time)
void copy_helper_main() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk capture copy");
    // (TICK-054) RX_VK_CAPTURE_PRIO=1: above normal, as the replay's workers (a capture made while the game's job threads run)
    if (getenv("RX_VK_CAPTURE_PRIO") && atoi(getenv("RX_VK_CAPTURE_PRIO")) != 0) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    for (;;) {
        CopyPart w;
        {
            std::unique_lock lk(copy_helpers.mu);
            copy_helpers.cv.wait(lk, [] { return !copy_helpers.parts.empty(); });
            w = copy_helpers.parts.front();
            copy_helpers.parts.pop_front();
            if (w.claim) w.claim->users++;   // (TICK-061: the job stays alive until this helper is through)
        }
        if (w.claim) {
            st_claim_helped.fetch_add(1, std::memory_order_relaxed);
            claim_run(*w.claim);
        } else if (w.ranges) {
            *w.res_n = host->collect_written_in(w.ranges, w.nr, w.res);
        } else {
            copy_part(w);
        }
        std::lock_guard lk(copy_helpers.mu);
        if (w.claim && --w.claim->users == 0) copy_helpers.done.notify_all();
        if (--copy_helpers.pending == 0) copy_helpers.done.notify_all();
    }
}
int copy_helper_count() {
    static const int helpers = getenv("RX_VK_CAPTURE_THREADS")
        ? std::clamp(atoi(getenv("RX_VK_CAPTURE_THREADS")), 0, 4)
        : (getenv("RX_VK_LOW_SPEC") ? 0 : std::thread::hardware_concurrency() >= 12 ? 4 : 2);   // (four where the threads are spare)
    return helpers;
}
void copy_helpers_start_locked() {   // (copy_helpers.mu held)
    if (copy_helpers.started) return;
    copy_helpers.started = true;
    for (int i = 0; i < copy_helper_count(); i++) std::thread(copy_helper_main).detach();
}
void copy_pages(const uint32_t* pages, int64_t n, uint8_t* out, uint8_t* ok, uint64_t* hash = nullptr, uint8_t* hok = nullptr) {   // (one capture at a time: submit_order_mu)
    const auto part = [&](int64_t i0, int64_t i1) {
        CopyPart w{pages, i0, i1, out, ok};
        w.hash = hash, w.hok = hok;
        return w;
    };
    const int helpers = copy_helper_count();
    if (!helpers || n < 128) return copy_part(part(0, n));
    const int k = helpers + 1;
    if (capture_claim_on()) {   // (TICK-061, C1: see ClaimJob)
        ClaimJob job{pages, n, out, ok, claim_chunk_pages(n, k)};
        if (claim_hash_on()) job.hash = hash, job.hok = hok;
        claim_all(job, helpers);
        st_claim_copies.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    {
        std::lock_guard lk(copy_helpers.mu);
        copy_helpers_start_locked();
        for (int i = 1; i < k; i++) copy_helpers.parts.push_back(part(n * i / k, n * (i + 1) / k));
        copy_helpers.pending += k - 1;
    }
    copy_helpers.cv.notify_all();
    copy_part(part(0, n / k));
    std::unique_lock lk(copy_helpers.mu);
    copy_helpers.done.wait(lk, [] { return copy_helpers.pending == 0; });
}

// (sprint 5, RX_VK_CAPTURE_GRAN) pages [i0, i1) copied by their granule masks: whole pages in runs as copy_part, the others
// run of granules by run, each into its place in the page's slot
struct GranCopy { const uint32_t* pages; uint8_t* masks; uint8_t* out; uint8_t* ok; };
void gran_copy_chunk(void* ctx, int64_t i0, int64_t i1) {
    const GranCopy& w = *(const GranCopy*)ctx;
    {   // (the chunk's granule marks taken and made the slots' masks here, on whichever thread copies it: ~9,000 cold marks a frame)
        gran_take_fn()(w.pages + i0, i1 - i0, w.masks + i0);
        int64_t full = 0, uni = 0;
        for (int64_t i = i0; i < i1; i++) {
            uint8_t m = w.masks[i];
            PageX* x = pagex(w.pages[i], true);
            if (!m || !x || x->full) m = 0xff;
            else if (const CapEntry e = cap_entry(w.pages[i]); e.gen && x->syn < e.gen) {   // (its last capture not yet synced)
                if ((m | x->gm) != m) uni++;
                m |= x->gm;
            }
            w.masks[i] = m, full += m == 0xff;
        }
        st_gran_pages.fetch_add(i1 - i0, std::memory_order_relaxed), st_gran_full.fetch_add(full, std::memory_order_relaxed);
        st_gran_union.fetch_add(uni, std::memory_order_relaxed);
    }
    uint8_t* const base = (uint8_t*)host->guest_base();
    const uint64_t gsize = host->guest_size();
    const bool stream = stream_on();
    int64_t bytes = 0;
    for (int64_t i = i0; i < i1;) {
        const uint64_t ga = (uint64_t)w.pages[i] << kPageShift;
        if (ga + 4096 > gsize) { i++; continue; }
        if (w.masks[i] == 0xff) {
            int64_t j = i + 1;
            while (j < i1 && w.masks[j] == 0xff && w.pages[j] == w.pages[j - 1] + 1 && ((uint64_t)w.pages[j] << kPageShift) + 4096 <= gsize) j++;
            if (stream ? guarded_copy_stream(w.out + (uint64_t)i * 4096, base + ga, (SIZE_T)(j - i) * 4096)
                       : guarded_copy(w.out + (uint64_t)i * 4096, base + ga, (SIZE_T)(j - i) * 4096)) {
                std::memset(w.ok + i, 1, (size_t)(j - i));
            } else {
                for (int64_t q = i; q < j; q++)
                    w.ok[q] = guarded_copy(w.out + (uint64_t)q * 4096, base + ((uint64_t)w.pages[q] << kPageShift), 4096);
            }
            bytes += (j - i) * 4096;
            i = j;
            continue;
        }
        bool ok = true;
        const unsigned m = w.masks[i];
        for (unsigned k = 0; k < 8;) {
            if (!(m >> k & 1)) { k++; continue; }
            unsigned e = k + 1;
            while (e < 8 && (m >> e & 1)) e++;
            const uint64_t off = (uint64_t)k * 512, len = (uint64_t)(e - k) * 512;
            ok &= stream ? guarded_copy_stream(w.out + (uint64_t)i * 4096 + off, base + ga + off, (SIZE_T)len)
                         : guarded_copy(w.out + (uint64_t)i * 4096 + off, base + ga + off, (SIZE_T)len);
            bytes += (int64_t)len;
            k = e;
        }
        w.ok[i] = ok ? 1 : 0;
        i++;
    }
    if (stream) stream_fence();
    st_gran_bytes.fetch_add(bytes, std::memory_order_relaxed);
}
std::unique_ptr<Capture> capture_make();
void shadow_written(const uint32_t* pages, int64_t n);   // (the write-back's diff, below: pages the CPU wrote)
void shadow_free(Pool& p);
void memory_capture_submit() {
    std::unique_ptr<Capture> c = capture_make();
    if (!c) return;
    std::lock_guard lk(cap_mu);
    captures.push_back(CapItem{std::move(c)});
    submits_queued.fetch_add(1, std::memory_order_release);
}
/// (stream R3) A CPU event signal into the capture sequence: its capture made now (`with_capture`: the CPU's writes up to the
/// signal) or none. The caller holds the lock that orders it with the submits' captures (vk_replay.cpp submit_order_mu). False:
/// capture is off, the signal is not queued here
bool memory_capture_signal(uint64_t gpu, uint32_t value, bool with_capture) {
    if (!capture_on()) return false;
    std::unique_ptr<Capture> c;
    if (with_capture) c = capture_make();
    std::lock_guard lk(cap_mu);
    captures.push_back(CapItem{std::move(c), true, gpu, value});
    signals_queued.fetch_add(1, std::memory_order_release);
    submits_queued.fetch_add(1, std::memory_order_release);
    return true;
}
bool memory_signals_pending() { return signals_queued.load(std::memory_order_acquire) > 0; }
// ---- (TICK-043) the submit's scan of the write marks on the copy helpers: RX_VK_CAPTURE_SCAN_SPLIT=1 ----
// The scan (collect_in over ~1,500 ranges, ~3.4 GB of guest memory: ~830 KB of marks) is ~0.07 ms a submit on the submitting
// thread, six submits a frame. Split by pages between it and the copy helpers; the parts' pages joined in range order (the
// same list, in the same order, as one scan).
bool scan_split_on() {
    static const bool v = getenv("RX_VK_CAPTURE_SCAN_SPLIT") && atoi(getenv("RX_VK_CAPTURE_SCAN_SPLIT")) != 0;
    return v;
}
std::vector<uint32_t>& collect_split(const std::vector<std::pair<uint64_t, uint64_t>>& r) {
    static thread_local std::vector<uint32_t> all;
    all.clear();
    const int helpers = copy_helper_count();
    const auto* rr = reinterpret_cast<const uint64_t(*)[2]>(r.data());
    if (!helpers || r.size() < 32) {
        uint32_t* p = nullptr;
        const int64_t n = host->collect_written_in(rr, (int)r.size(), &p);
        if (n > 0) all.assign(p, p + n);
        if (p) host->free_pages(p);
        return all;
    }
    const int k = std::min(helpers + 1, 16);
    uint64_t total = 0;
    for (const auto& x : r) total += x.second - x.first;
    int cut[17];
    cut[0] = 0, cut[k] = (int)r.size();
    {
        uint64_t acc = 0;
        int part = 1;
        for (int i = 0; i < (int)r.size() && part < k; i++) {
            acc += r[i].second - r[i].first;
            while (part < k && acc >= total * (uint64_t)part / (uint64_t)k) cut[part++] = i + 1;
        }
        while (part < k) cut[part++] = (int)r.size();
    }
    uint32_t* res[16] = {};
    int64_t res_n[16] = {};
    {
        std::lock_guard lk(copy_helpers.mu);
        copy_helpers_start_locked();
        for (int i = 1; i < k; i++) {
            CopyPart w{nullptr, 0, 0, nullptr, nullptr};
            w.ranges = rr + cut[i], w.nr = cut[i + 1] - cut[i], w.res = &res[i], w.res_n = &res_n[i];
            copy_helpers.parts.push_back(w);
        }
        copy_helpers.pending += k - 1;
    }
    copy_helpers.cv.notify_all();
    res_n[0] = host->collect_written_in(rr, cut[1], &res[0]);
    {
        std::unique_lock lk(copy_helpers.mu);
        copy_helpers.done.wait(lk, [] { return copy_helpers.pending == 0; });
    }
    for (int i = 0; i < k; i++) {
        if (res_n[i] > 0) all.insert(all.end(), res[i], res[i] + res_n[i]);
        if (res[i]) host->free_pages(res[i]);
    }
    return all;
}
// ---- (TICK-043) the capture copied ahead: RX_VK_CAPTURE_PRECOPY=1 ----
// The capture copies the pages the game wrote since the last submit, on the submitting thread (the game's main thread, alone
// then: TICK-042). Most of them are written well before the submit, while the main thread waits for the game's job threads.
// A thread of its own (every RX_VK_PRECOPY_US, default 250) takes the pages written so far in the last capture's ranges (it
// clears their marks: collect_in) and copies them into the next capture's buffer, while the game runs. The submit then copies
// only what was written since, and again what was written again (capture_merge.h has the rule and why the result is the
// pages as they are at the submit). The thread stops at its next page when a capture is made.
bool precopy_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_CAPTURE_PRECOPY");
        // (sprint 5: on by default from the host's environment, host/hos_main.c; not where the mirror syncs' chunk diff is on (slow
        // links: PC 3050), whose hashes the capture's own copy makes: the pre-copy's slots have none)
        const bool on = e && atoi(e) != 0 && capture_on() && !(getenv("RX_VK_CAPTURE_DEFER") && atoi(getenv("RX_VK_CAPTURE_DEFER")) != 0) &&
                        !diff_mode();
        if (on) logf("vk: the submit-time capture is copied ahead on a thread of its own (RX_VK_CAPTURE_PRECOPY)");
        else if (e && atoi(e) != 0 && diff_mode()) logf("vk: the capture is not copied ahead: the mirror syncs' chunk diff is on (RX_VK_CAPTURE_PRECOPY)");
        return on;
    }();
    return v;
}
int precopy_period_us() {
    static const int v = getenv("RX_VK_PRECOPY_US") ? std::clamp(atoi(getenv("RX_VK_PRECOPY_US")), 50, 100000) : 250;
    return v;
}
struct PreCopy {
    std::mutex mu;                   // (the copy below; the thread holds it while it copies, a capture takes it)
    std::atomic<bool> stop{false};   // (a capture is waiting for mu: the thread stops at its next page)
    std::vector<uint32_t> pages;     // (copied, page i in slot i)
    std::vector<uint64_t> done;      // (what the GPU had done when each one's copy began)
    std::vector<uint8_t> ok;
    std::unordered_map<uint32_t, uint32_t> slot_of;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    uint64_t bsize = 0;
    uint64_t want = 4ull << 20;      // (the next buffer's size: the recent captures', and room)
    bool full = false;
    int64_t st_again = 0, st_left = 0, st_runs = 0;   // (pages copied again by the thread, given back as the buffer was full; its rounds)
    std::mutex ranges_mu;            // (the last capture's ranges, for the thread)
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    uint64_t ranges_ver = 0;
    bool started = false;            // (mu)
    uint64_t gen = 0;                // (mu: the captures that took the copies)
    int64_t st_grown = 0;
} pre;
struct PreTaken {
    std::vector<uint32_t> pages;
    std::vector<uint64_t> done;
    std::vector<uint8_t> ok;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    uint64_t bsize = 0;
};
/// (mu held, the thread's) The buffer twice as large, what it holds copied over: false when it cannot be, or a capture took the
/// copies while the new one was made (mu let go meanwhile)
bool precopy_grow(std::unique_lock<std::mutex>& lk) {
    const uint64_t gen = pre.gen, want = std::min<uint64_t>(pre.bsize * 2, 64ull << 20);
    if (want <= pre.bsize) return false;
    lk.unlock();
    VkBuffer b = VK_NULL_HANDLE;
    VmaAllocation a = nullptr;
    void* m = nullptr;
    uint64_t sz = 0;
    const bool got = cap_buf_get(want, b, a, m, sz);
    lk.lock();
    if (!got) {
        if (b) destroy_buffer(b, a);
        return false;
    }
    if (pre.gen != gen || !pre.map || sz <= pre.bsize) {
        cap_buf_free(b, a, m, sz);
        return false;
    }
    for (size_t o = 0; o < pre.pages.size(); o += 256) {   // (a capture waiting: given up)
        if (pre.stop.load(std::memory_order_relaxed)) {
            cap_buf_free(b, a, m, sz);
            return false;
        }
        const size_t k = std::min<size_t>(256, pre.pages.size() - o);
        if (stream_on()) cap_read_copy((uint8_t*)m + o * 4096, (const uint8_t*)pre.map + o * 4096, k * 4096, true);
        else stream_memcpy((uint8_t*)m + o * 4096, (const uint8_t*)pre.map + o * 4096, k * 4096);
    }
    stream_fence();
    cap_buf_free(pre.buffer, pre.alloc, pre.map, pre.bsize);
    pre.buffer = b, pre.alloc = a, pre.map = m, pre.bsize = sz;
    pre.st_grown++;
    return true;
}
// (HeyListen, TICK-054) RX_VK_PRECOPY_KICK=1 (with RX_VK_CAPTURE_PRECOPY=1): the thread copies once per kick from the host
// (mkwvk_precopy_kick, called when the game's main thread leaves its end-of-frame wait: the job threads' writes of the
// frame are final then and the main thread's draw code and submits are still 2-4 ms away), not on the 250 us timer whose
// rounds during the job threads' work cost more than they saved (TICK-043). The copies then run while the job threads idle.
bool precopy_kick_on() {
    static const bool v = getenv("RX_VK_PRECOPY_KICK") && atoi(getenv("RX_VK_PRECOPY_KICK")) != 0;
    return v;
}
// (HeyListen, sprint 5) RX_VK_PRECOPY_KICK=2 (with RX_VK_CAPTURE_PRECOPY=1): one round a frame, kicked by the renderer when a
// present begins (memory_precopy_present), copied by the capture's own helpers (copy_pages: runs of pages, every helper), into a
// buffer sized for what was collected. Why there: with the held flush early (HOS_NVN_HOLD_LINGER_US) the frame's first capture
// (the pages the game wrote during the whole frame: 30-40 MB, 1.6-2 ms) is made on the Presentation Thread at the start of the
// render chain, which the frame waits for; when the previous present begins, the game's job group and module phase of that next
// frame are nearly over, the replay's workers and the copy helpers idle, and the present takes 0.6-1.5 ms. The capture at the
// submit then copies what was written since and what was written again (capture_merge.h: the same pages as at the submit).
// kick 1's single-thread page-by-page rounds copied 100-300 pages ahead of ~7,500 (TICK-054).
int precopy_kick_mode() {
    static const int v = getenv("RX_VK_PRECOPY_KICK") ? atoi(getenv("RX_VK_PRECOPY_KICK")) : 0;
    return v;
}
std::atomic<int64_t> st_pre2_rounds{0}, st_pre2_pages{0}, st_pre2_skipped{0}, st_pre2_ns{0};
HANDLE precopy_kick_event = nullptr;
std::atomic<int64_t> st_precopy_kicks{0};
void precopy_main() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk capture pre-copy");
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#endif
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    uint64_t ver = 0;
    uint8_t* const base = (uint8_t*)host->guest_base();
    const uint64_t gsize = host->guest_size();
    for (;;) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)precopy_period_us() * 10;
        if (precopy_kick_on() && precopy_kick_event) WaitForSingleObject(precopy_kick_event, INFINITE);   // (TICK-054: a kick a frame)
        else if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
        else Sleep(1);
        if (pre.stop.load(std::memory_order_relaxed)) continue;
        {
            std::lock_guard rk(pre.ranges_mu);
            if (pre.ranges_ver != ver) ranges = pre.ranges, ver = pre.ranges_ver;
        }
        if (ranges.empty()) continue;
        std::unique_lock lk(pre.mu);
        if (pre.full || pre.stop.load(std::memory_order_relaxed)) continue;
        if (precopy_kick_mode() >= 2) {   // (sprint 5: one round on the capture's helpers; see precopy_kick_mode)
            if (!pre.pages.empty()) { st_pre2_skipped++; continue; }   // (the last round's copies not taken yet)
            const auto r0 = std::chrono::steady_clock::now();
            const uint64_t done = vk_timeline_completed();   // (before the marks are cleared, as below)
            uint32_t* pages = nullptr;
            const int64_t n = host->collect_written_in(reinterpret_cast<const uint64_t(*)[2]>(ranges.data()), (int)ranges.size(), &pages);
            bool taken = false;
            if (n > 0 && (uint64_t)n * 4096 <= (96ull << 20)) {
                const uint64_t need = (uint64_t)n * 4096 * 5 / 4 + (4ull << 20);   // (room for the pages written after)
                if (pre.map && pre.bsize < need) cap_buf_free(pre.buffer, pre.alloc, pre.map, pre.bsize), pre.buffer = VK_NULL_HANDLE, pre.map = nullptr, pre.bsize = 0;
                if (!pre.map && !cap_buf_get(need, pre.buffer, pre.alloc, pre.map, pre.bsize)) {
                    if (pre.buffer) destroy_buffer(pre.buffer, pre.alloc);
                    pre.buffer = VK_NULL_HANDLE, pre.map = nullptr, pre.bsize = 0;
                }
                if (pre.map) {
                    pre.ok.assign((size_t)n, 0);
                    copy_pages(pages, n, (uint8_t*)pre.map, pre.ok.data(), nullptr, nullptr);
                    pre.pages.assign(pages, pages + n);
                    pre.done.assign((size_t)n, done);
                    taken = true;
                    st_pre2_rounds++, st_pre2_pages += n;
                }
            }
            if (!taken)
                for (int64_t i = 0; i < n; i++) host->mark_written(base + ((uint64_t)pages[i] << kPageShift), 4096), pre.st_left++;
            if (pages) host->free_pages(pages);
            st_pre2_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - r0).count();
            continue;
        }
        if (!pre.map) {   // (the next capture's buffer, made here: not on the submitting thread)
            const uint64_t want = pre.want;
            lk.unlock();
            VkBuffer b = VK_NULL_HANDLE;
            VmaAllocation a = nullptr;
            void* m = nullptr;
            uint64_t sz = 0;
            const bool got = cap_buf_get(want, b, a, m, sz);
            lk.lock();
            if (!got) {
                if (b) destroy_buffer(b, a);
                continue;
            }
            pre.buffer = b, pre.alloc = a, pre.map = m, pre.bsize = sz;
            if (pre.stop.load(std::memory_order_relaxed)) continue;
        }
        const uint64_t done = vk_timeline_completed();   // (before the marks are cleared: a write-back after it is copied again)
        uint32_t* pages = nullptr;
        const int64_t n = host->collect_written_in(reinterpret_cast<const uint64_t(*)[2]>(ranges.data()), (int)ranges.size(), &pages);
        pre.st_runs++;
        uint64_t slots = pre.bsize / 4096 * 3 / 4;   // (a quarter left for the pages written after, at the submit)
        const bool stream = stream_on();
        int64_t i = 0;
        for (; i < n; i++) {
            if (pre.stop.load(std::memory_order_relaxed)) break;
            const uint32_t p = pages[i];
            uint32_t slot;
            if (const auto it = pre.slot_of.find(p); it != pre.slot_of.end()) {
                slot = it->second;
                pre.st_again++;
            } else {
                if (pre.pages.size() >= slots) {
                    const uint64_t gen = pre.gen;
                    if (!precopy_grow(lk)) {   // (the rest given back below, this page with them)
                        if (pre.gen == gen) pre.full = true;
                        break;
                    }
                    slots = pre.bsize / 4096 * 3 / 4;
                }
                slot = (uint32_t)pre.pages.size();
                pre.pages.push_back(p), pre.done.push_back(0), pre.ok.push_back(0);
                pre.slot_of.emplace(p, slot);
            }
            const uint64_t ga = (uint64_t)p << kPageShift;
            uint8_t* dst = (uint8_t*)pre.map + (uint64_t)slot * 4096;
            bool ok = false;
            if (ga + 4096 <= gsize) {
                ok = stream ? guarded_copy_stream(dst, base + ga, 4096) : guarded_copy(dst, base + ga, 4096);
                if (!ok && stream) ok = guarded_copy(dst, base + ga, 4096);
            }
            pre.done[slot] = done, pre.ok[slot] = ok ? 1 : 0;
        }
        for (; i < n; i++) {   // (not copied: given back to the marks, for the submit's scan)
            host->mark_written(base + ((uint64_t)pages[i] << kPageShift), 4096);
            pre.st_left++;
        }
        if (stream) stream_fence();   // (the copies visible before the capture that takes them)
        if (pages) host->free_pages(pages);
    }
}
/// The pages copied so far and their buffer, for the capture being made (the thread stopped at its next page)
void precopy_take(PreTaken& t) {
    pre.stop.store(true, std::memory_order_relaxed);
    std::lock_guard lk(pre.mu);
    if (!pre.started) {
        pre.started = true;
        if (precopy_kick_on()) precopy_kick_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        std::thread(precopy_main).detach();
    }
    t.pages.swap(pre.pages), t.done.swap(pre.done), t.ok.swap(pre.ok);
    pre.pages.clear(), pre.done.clear(), pre.ok.clear(), pre.slot_of.clear();
    t.buffer = pre.buffer, t.alloc = pre.alloc, t.map = pre.map, t.bsize = pre.bsize;
    pre.buffer = VK_NULL_HANDLE, pre.alloc = nullptr, pre.map = nullptr, pre.bsize = 0;
    pre.full = false;
    pre.gen++;
    pre.stop.store(false, std::memory_order_relaxed);
}
/// (the next buffer: 1.5x the mean of the last 16 captures, 2-32 MB. Not their largest: one large capture in 16 made every buffer
/// 40-60 MB, and the 25 kept ones went past the captures' byte budget (821 MB in 17). A capture larger than the room is copied at
/// its submit, as without the thread)
void precopy_size(int64_t n) {
    static int64_t last[16];
    static int at;
    last[at++ & 15] = n;
    int64_t m = 0;
    for (int64_t x : last) m += x;
    m /= 16;
    const uint64_t want = std::min<uint64_t>(std::max<uint64_t>(2ull << 20, (uint64_t)m * 4096 * 3 / 2), 32ull << 20);
    std::lock_guard lk(pre.mu);
    pre.want = want;
}
void precopy_ranges(const std::vector<std::pair<uint64_t, uint64_t>>& r) {
    std::lock_guard lk(pre.ranges_mu);
    pre.ranges = r;
    pre.ranges_ver++;
}
/// (the copied-ahead and the collected pages into one list, each once, in the order of the pages: the capture as without the thread)
void precopy_union(const PreTaken& t, const uint32_t* fresh, int64_t n, std::vector<uint32_t>& out) {
    out.assign(t.pages.begin(), t.pages.end());
    out.insert(out.end(), fresh, fresh + std::max<int64_t>(n, 0));
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}
/// Copies pages[i] into slot slots[i] of out, ok[slots[i]] set (runs of adjacent pages and slots in one copy)
void copy_slots(const uint32_t* pages, const uint32_t* slots, size_t n, uint8_t* out, uint8_t* ok) {
    uint8_t* const base = (uint8_t*)host->guest_base();
    const uint64_t gsize = host->guest_size();
    const bool stream = stream_on();
    for (size_t i = 0; i < n;) {
        const uint64_t ga = (uint64_t)pages[i] << kPageShift;
        if (ga + 4096 > gsize) { ok[slots[i]] = 0; i++; continue; }
        size_t j = i + 1;
        while (j < n && pages[j] == pages[j - 1] + 1 && slots[j] == slots[j - 1] + 1 && ((uint64_t)pages[j] << kPageShift) + 4096 <= gsize) j++;
        uint8_t* dst = out + (uint64_t)slots[i] * 4096;
        if (stream ? guarded_copy_stream(dst, base + ga, (SIZE_T)(j - i) * 4096) : guarded_copy(dst, base + ga, (SIZE_T)(j - i) * 4096)) {
            for (size_t q = i; q < j; q++) ok[slots[q]] = 1;
        } else {
            for (size_t q = i; q < j; q++)
                ok[slots[q]] = guarded_copy(out + (uint64_t)slots[q] * 4096, base + ((uint64_t)pages[q] << kPageShift), 4096);
        }
        i = j;
    }
    if (stream) stream_fence();
}
/// (capture_make, the game's thread) The pages the CPU wrote in the captured ranges since they were last taken, their marks cleared:
/// *pages is the list, and *host_pages the host's own, to be freed with host->free_pages when it is not null. Not while the
/// replay's collection is marking some of those pages again (collect_mu, memory_collect_written; Longshot 95475b67, #1083)
int64_t capture_scan(const std::vector<std::pair<uint64_t, uint64_t>>& ranges, const uint32_t** pages, uint32_t** host_pages) {
    if (ranges.empty() || !host->collect_written_in) return 0;
    std::lock_guard lk(collect_mu);
    if (scan_split_on()) {
        const std::vector<uint32_t>& v = collect_split(ranges);
        *pages = v.data();
        return (int64_t)v.size();
    }
    const int64_t n = host->collect_written_in(reinterpret_cast<const uint64_t(*)[2]>(ranges.data()), (int)ranges.size(), host_pages);
    *pages = *host_pages;
    return n;
}
/// (the pages the CPU wrote since the last capture, copied now: a submit's capture, or memory_capture_now's)
std::unique_ptr<Capture> capture_make() {
    if (!capture_on()) return nullptr;
    const auto t0 = std::chrono::steady_clock::now();
    static thread_local PreTaken pt;   // (TICK-043: the pages copied ahead, taken first)
    const bool pre_on = precopy_on();
    if (pre_on) precopy_take(pt);
    std::unique_ptr<Capture> c;
    {
        std::lock_guard lk(cap_mu);
        if (!spare.empty()) c = std::move(spare.back()), spare.pop_back();
    }
    if (!c) c = std::make_unique<Capture>();
    c->pages.clear(), c->copied.clear(), c->slots.clear(), c->nbytes = 0, c->deferred.clear(), c->late.clear(), c->late_value = 0;
    c->hok.clear();   // (TICK-060: no slot hashes unless the copy below makes them)
    if (c->map) cap_buf_free(c->buffer, c->alloc, c->map, c->bsize), c->buffer = VK_NULL_HANDLE, c->map = nullptr;
    // (only the pools mirrored in VRAM, the ones the mirrors are filled from, and only their part of the write marks:
    // every written page was taken at first (hundreds of MB a submit where the game streams its world), and the whole
    // collection, over every GPU range, is ~20 ms: 4 of them a frame on the game's thread made it crawl. The replay's
    // collection takes the rest, as before)
    // (the list the replay publishes when it makes mirrors: pools_mu here waited ~40 ms a submit for the replay)
    static thread_local std::vector<std::pair<uint64_t, uint64_t>> mirrored;
    bool ranges_new = false;
    {   // (and the texture storage the replay uploads from: see "texture storage in the capture"; and the small pools)
        std::lock_guard lk(cap_ranges_mu);
        captures_made++;
        refresh_pool_ranges_locked();
        static thread_local uint64_t ver = 0;
        if (ver != cap_ranges_ver) {   // (the three lists overlap: their union, sorted, once each time one changes)
            ver = cap_ranges_ver;
            ranges_new = true;
            mirrored = capture_union_locked();
        }
    }
    if (pre_on && ranges_new) precopy_ranges(mirrored);
    captures_seen.store(true, std::memory_order_relaxed);
    const auto t_lock = std::chrono::steady_clock::now();
    uint32_t* host_pages = nullptr;   // (the host's list, freed below)
    const uint32_t* pages = nullptr;
    int64_t n = capture_scan(mirrored, &pages, &host_pages);
    const auto t_scan = std::chrono::steady_clock::now();
    // (TICK-043) the copied-ahead pages and these into one list (capture_merge.h): the new ones after the copied ones; or, when a
    // copied page is outside the ranges now or the buffer has no room, every page copied now as without the thread
    static thread_local capture_merge::Merged mg;
    static thread_local std::vector<uint32_t> all_pages;
    static int64_t st_pre_k, st_pre_new, st_pre_again, st_pre_fallback, st_pre_out;
    bool use_pre = false;
    if (pre_on) {
        if (!pt.pages.empty()) {
            const auto inside = [](uint64_t ga) {
                auto it = std::upper_bound(mirrored.begin(), mirrored.end(), std::make_pair(ga, ~uint64_t(0)));
                return it != mirrored.begin() && ga < std::prev(it)->second;
            };
            bool all_inside = true;
            for (uint32_t p : pt.pages)
                if (!inside((uint64_t)p << kPageShift)) { all_inside = false; break; }
            if (all_inside) {
                {
                    std::lock_guard lk(wb_pages_mu);
                    capture_merge::merge(pt.pages.data(), pt.done.data(), pt.pages.size(), pages, (size_t)std::max<int64_t>(n, 0),
                                         [](uint32_t p) { return wb_pages.get(p); }, mg);
                }
                use_pre = pt.map && (uint64_t)mg.pages.size() * 4096 <= pt.bsize;
            }
            if (!use_pre) {
                st_pre_fallback++, st_pre_out += !all_inside;
                std::vector<uint32_t> keep;   // (a copied page outside the ranges now: back to the marks, as if never taken)
                for (uint32_t p : pt.pages) {
                    const uint64_t ga = (uint64_t)p << kPageShift;
                    if (!inside(ga)) host->mark_written((uint8_t*)host->guest_base() + ga, 4096);
                    else keep.push_back(p);
                }
                pt.pages.swap(keep);
                precopy_union(pt, pages, n, all_pages);
                pages = all_pages.data(), n = (int64_t)all_pages.size();
            } else {
                pages = mg.pages.data(), n = (int64_t)mg.pages.size();
                st_pre_k += (int64_t)mg.first_new, st_pre_new += n - (int64_t)mg.first_new, st_pre_again += (int64_t)mg.recopy.size();
            }
        }
        if (!use_pre && pt.map) cap_buf_free(pt.buffer, pt.alloc, pt.map, pt.bsize), pt.buffer = VK_NULL_HANDLE, pt.map = nullptr, pt.bsize = 0;
    }
    // (hookshot) A page the CPU wrote that a submission still on the GPU writes back: the copy waits for that write-back.
    // OoT's exposure meter page is written by both: the GPU adds the frame's light into it and the CPU sets the sums back to
    // 0 and fills in the rest. The CPU runs a frame ahead, and a copy taken before the write-back had landed had the GPU's
    // words from the frame before; the mirror sync of the page put them back over the GPU's newer ones, and the exposure
    // stepped for a frame (one-frame flashes, 40-120 a minute in Kokiri Forest). Only the copies of such pages wait, for the
    // last submission writing them back: not every frame's present. That wait held the game's thread (~8% of its time at a
    // ~2150-draw scene), so those pages are copied again by the replay, before it uses this capture, once the submission is
    // done: the replay waits instead, while the game goes on. RX_VK_CAPTURE_WAIT=1: the game's thread waits, 0: no wait
    // (HeyListen, TICK-017) RX_VK_CAPTURE_DEFER=1: such a page is left out of the capture and copied by the submission's mirror
    // sync from guest memory on the GPU instead (an experiment, off by default: slower, TICK-017 in docs/perf-audit.md);
    // RX_VK_CAPTURE_SLACK=<k>: with it, the game's thread still waits for the submission k before (pacing only)
    std::vector<uint32_t>& deferred = c->deferred;
    if (n > 0) {
        static const int cap_wait = getenv("RX_VK_CAPTURE_WAIT") ? atoi(getenv("RX_VK_CAPTURE_WAIT")) : 2;
        static const bool defer = getenv("RX_VK_CAPTURE_DEFER") && atoi(getenv("RX_VK_CAPTURE_DEFER")) != 0;   // (off: see TICK-017)
        uint64_t v = 0;
        if (cap_wait) {
            const uint64_t done = vk_timeline_completed();
            std::lock_guard lk(wb_pages_mu);
            if (!wb_pages.empty())
                for (int64_t i = 0; i < n; i++) {
                    const uint64_t pv = wb_pages.get(pages[i]);
                    if (pv > done) {
                        v = std::max(v, pv);
                        if (defer) deferred.push_back(pages[i]);
                        else if (cap_wait == 2) c->late.push_back((uint32_t)i);
                    }
                }
        }
        static const uint64_t slack = getenv("RX_VK_CAPTURE_SLACK") ? atoll(getenv("RX_VK_CAPTURE_SLACK")) : 2;
        if (v && defer) {
            if (v > slack) vk_timeline_wait(v - slack);   // (pacing only: see TICK-017 in docs/perf-audit.md)
        } else if (v && cap_wait == 2) c->late_value = v;
        else if (v) vk_timeline_wait(v);
    }
    if (n > 0) shadow_written(pages, n);
    {   // (sprint 5, RX_VK_GRAN_DIAG=1, with a game built with A64_GRAN=1: the 512-byte granules written of each captured page)
        static const bool on = getenv("RX_VK_GRAN_DIAG") != nullptr;
        typedef void (*GranTake)(const uint32_t*, int64_t, uint8_t*);
        static const GranTake take = on ? (GranTake)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_gran_take") : nullptr;
        if (take && n > 0) {
            static std::mutex mu;
            static int64_t caps, pages_n, gran_n, hist[9];
            static std::vector<uint8_t> masks;
            std::lock_guard lk(mu);
            masks.assign((size_t)n, 0);
            take(pages, n, masks.data());
            for (int64_t i = 0; i < n; i++) {
                const int k = __builtin_popcount(masks[i]);
                hist[k]++, pages_n++, gran_n += k ? k : 8;
            }
            if (++caps % 600 == 0) {
                char line[256];
                int m = 0;
                for (int k = 0; k <= 8; k++) m += snprintf(line + m, sizeof line - m, " %d:%.0f", k, hist[k] / 100.0), hist[k] = 0;
                logf("vk: granules (a frame of 6 captures): %.0f pages, %.0f granules written of %.0f (%.1f%%; a page with none counts whole); "
                     "pages by granules written:%s", pages_n / 100.0, gran_n / 100.0, pages_n * 8 / 100.0, 100.0 * gran_n / (pages_n * 8.0), line);
                pages_n = gran_n = 0;
            }
        }
    }
    {   // (sprint 5, RX_VK_CAPTURE_WHERE=1: the captures' pages by 16 MB of guest addresses, every 600 captures)
        static const bool on = getenv("RX_VK_CAPTURE_WHERE") != nullptr;
        if (on) {
            static std::mutex mu;
            static std::unordered_map<uint64_t, int64_t> by;
            static int64_t caps, total;
            std::lock_guard lk(mu);
            for (int64_t i = 0; i < n; i++) by[(uint64_t)pages[i] >> 12]++;
            total += n;
            if (++caps % 600 == 0) {
                std::vector<std::pair<int64_t, uint64_t>> v;
                for (const auto& kv : by) v.push_back({kv.second, kv.first});
                std::sort(v.rbegin(), v.rend());
                std::string line;
                char t[64];
                for (size_t k = 0; k < v.size() && k < 24; k++)
                    snprintf(t, sizeof t, " %#llx:%.0f", (unsigned long long)v[k].second << 24, v[k].first / 100.0), line += t;
                logf("vk: capture where (pages a frame of 6 captures, by 16 MB; %.0f in all, %zu chunks):%s", total / 100.0, v.size(), line.c_str());
                by.clear(), total = 0;
            }
        }
    }
    if (n > 0 && ubo_check_on()) ubo_check_captured(pages, n);   // (HL_UBO_CHECK: the frame's captured pages, by what reads them)
    if (cap_only_gpu()) {   // (RX_VK_CAP_ONLY_GPU: the pages taken, and with 2 those 1 would leave out)
        st_cap_takes.fetch_add(1, std::memory_order_relaxed);
        st_cap_pages.fetch_add(std::max<int64_t>(n, 0), std::memory_order_relaxed);
        if (cap_only_gpu() == 2 && n > 0) {
            std::lock_guard lk(cap_excl_mu);
            int64_t k = 0;
            for (int64_t i = 0; i < n; i++) {
                const uint64_t g = (uint64_t)pages[i] << kPageShift;
                auto it = std::upper_bound(cap_excl.begin(), cap_excl.end(), std::make_pair(g, ~uint64_t(0)));
                k += it != cap_excl.begin() && g < std::prev(it)->second;
            }
            st_excl_pages.fetch_add(k, std::memory_order_relaxed);
        }
    }
    const auto t_copy = std::chrono::steady_clock::now();
    if (use_pre) {   // (TICK-043: the buffer copied ahead; the new pages after its pages, the ones written again into their slots)
        c->pages.assign(pages, pages + n);
        c->buffer = pt.buffer, c->alloc = pt.alloc, c->map = pt.map, c->bsize = pt.bsize;
        pt.buffer = VK_NULL_HANDLE, pt.alloc = nullptr, pt.map = nullptr, pt.bsize = 0;
        static thread_local std::vector<uint8_t> ok;
        ok.assign((size_t)n, 0);
        std::memcpy(ok.data(), pt.ok.data(), mg.first_new);
        const int64_t fresh_n = n - (int64_t)mg.first_new;
        if (fresh_n > 0) copy_pages(pages + mg.first_new, fresh_n, (uint8_t*)c->map + (uint64_t)mg.first_new * 4096, ok.data() + mg.first_new);
        if (!mg.recopy.empty()) {
            static thread_local std::vector<uint32_t> rp;
            rp.clear();
            for (uint32_t s : mg.recopy) rp.push_back(pages[s]);
            copy_slots(rp.data(), mg.recopy.data(), rp.size(), (uint8_t*)c->map, ok.data());
        }
        for (int64_t i = 0; i < n; i++)
            if (ok[i]) c->copied.push_back(pages[i]), c->slots.push_back((uint32_t)i);
        c->nbytes = (size_t)n * 4096;
        flush_mapped(c->alloc, c->nbytes);
    } else if (n > 0) {
        c->pages.assign(pages, pages + n);
        c->gmask.clear();
        const bool gran = capture_gran_on();
        if (gran) c->gmask.assign((size_t)n, 0);   // (sprint 5: made by the copy's chunks, gran_copy_chunk)
        if (gran && (uint64_t)n * 4096 <= (256ull << 20) && cap_buf_get((uint64_t)n * 4096, c->buffer, c->alloc, c->map, c->bsize)) {
            static thread_local std::vector<uint8_t> ok;
            ok.assign((size_t)n, 0);
            GranCopy w{pages, c->gmask.data(), (uint8_t*)c->map, ok.data()};
            const int helpers = copy_helper_count();
            if (!helpers || n < 128) gran_copy_chunk(&w, 0, n);
            else {
                ClaimJob job{nullptr, n, nullptr, nullptr, claim_chunk_pages(n, helpers + 1)};
                job.fn = gran_copy_chunk, job.ctx = &w;
                claim_all(job, helpers);
            }
            for (int64_t i = 0; i < n; i++)
                if (ok[i] && (deferred.empty() || std::find(deferred.begin(), deferred.end(), pages[i]) == deferred.end()))
                    c->copied.push_back(pages[i]), c->slots.push_back((uint32_t)i);
            c->nbytes = (size_t)n * 4096;
            flush_mapped(c->alloc, c->nbytes);
        } else if (gran) {
            c->gmask.clear();   // (no buffer: no slots)
        } else if ((uint64_t)n * 4096 <= (256ull << 20) &&   // (a load writes more: those are read later, as before)
            cap_buf_get((uint64_t)n * 4096, c->buffer, c->alloc, c->map, c->bsize)) {
            static thread_local std::vector<uint8_t> ok;
            ok.assign((size_t)n, 0);
            if (capture_hash_on()) {   // (TICK-060)
                c->hashes.resize((size_t)n * msync_diff::kChunks);
                c->hok.assign((size_t)n, 0);
                copy_pages(pages, n, (uint8_t*)c->map, ok.data(), c->hashes.data(), c->hok.data());
            } else {
                copy_pages(pages, n, (uint8_t*)c->map, ok.data());
            }
            for (int64_t i = 0; i < n; i++)
                if (ok[i] && (deferred.empty() || std::find(deferred.begin(), deferred.end(), pages[i]) == deferred.end()))
                    c->copied.push_back(pages[i]), c->slots.push_back((uint32_t)i);
            c->nbytes = (size_t)n * 4096;
            flush_mapped(c->alloc, c->nbytes);
        }
    }
    {   // (sprint 5, RX_VK_CAPTURE_DIFF=1, a diagnostic: of each copied page, the 256-byte chunks that differ from its last copy)
        static const bool on = getenv("RX_VK_CAPTURE_DIFF") != nullptr;
        if (on && c->map) {
            static std::mutex mu;
            static std::unordered_map<uint32_t, std::unique_ptr<uint8_t[]>> last;
            static int64_t caps, pages_n, first_n, same_n, hist[17], bytes_changed;
            std::lock_guard lk(mu);
            for (size_t i = 0; i < c->copied.size(); i++) {
                const uint8_t* cur = (const uint8_t*)c->map + (uint64_t)c->slots[i] * 4096;
                auto& old = last[c->copied[i]];
                pages_n++;
                if (!old) {
                    old.reset(new uint8_t[4096]);
                    first_n++;
                } else {
                    int ch = 0;
                    for (int k = 0; k < 16; k++) ch += std::memcmp(cur + k * 256, old.get() + k * 256, 256) != 0;
                    hist[ch]++, same_n += ch == 0;
                    for (int b8 = 0; b8 < 512; b8++) bytes_changed += std::memcmp(cur + b8 * 8, old.get() + b8 * 8, 8) != 0 ? 8 : 0;
                }
                std::memcpy(old.get(), cur, 4096);
            }
            if (++caps % 600 == 0) {
                char line[512];
                int m = 0;
                for (int k = 0; k <= 16; k++) m += snprintf(line + m, sizeof line - m, " %d:%.0f", k, hist[k] / 100.0), hist[k] = 0;
                logf("vk: capture diff (a frame of 6 captures): %.0f pages copied, %.0f first seen, %.0f identical to their last copy, "
                     "%.0f KB of 8-byte words changed; pages by changed 256-byte chunks:%s", pages_n / 100.0, first_n / 100.0, same_n / 100.0,
                     bytes_changed / 100.0 / 1024, line);
                pages_n = first_n = same_n = bytes_changed = 0;
            }
        }
    }
    if (pre_on) precopy_size(n);
    if (host_pages) host->free_pages(host_pages);
    {   // (what it cost, every 600 submits)
        static int64_t subs, written, copied;
        static double ms, ms_lock, ms_scan, ms_copy;
        static uint64_t span;
        subs++, written += n > 0 ? n : 0, copied += (int64_t)c->copied.size();
        const auto now = std::chrono::steady_clock::now();
        ms += std::chrono::duration<double, std::milli>(now - t0).count();
        ms_lock += std::chrono::duration<double, std::milli>(t_lock - t0).count();
        ms_scan += std::chrono::duration<double, std::milli>(t_scan - t_lock).count();
        ms_copy += std::chrono::duration<double, std::milli>(now - t_copy).count();
        if (subs % 600 == 0) {
            span = 0;
            for (const auto& r : mirrored) span += r.second - r.first;
            logf("vk: capture: a submit %.2f ms (lock %.2f, scan %.2f over %zu ranges, %llu MB, copy %.2f), %.0f pages written, %.0f "
                 "copied (%.1f MB)", ms / 600, ms_lock / 600, ms_scan / 600, mirrored.size(),
                 (unsigned long long)(span >> 20), ms_copy / 600, written / 600.0, copied / 600.0, copied * 4096.0 / 600 / 1048576);
            ms = ms_lock = ms_scan = ms_copy = 0, written = copied = 0;
            {   // (DEGRADE3, diagnostic: what the capture's range list is made of, to name what grows in a long session)
                size_t n_cap, n_capm, n_tex, n_pool, n_all;
                {
                    std::lock_guard lk(cap_ranges_mu);
                    n_cap = cap_ranges.size(), n_capm = ranges_merged(cap_ranges).size(), n_tex = tex_cap_ranges.size(), n_pool = pool_cap_ranges.size(), n_all = all_pool_ranges.size();
                }
                std::vector<std::pair<uint64_t, uint64_t>> rec;
                nvn_pool_record_ranges(rec);
                int64_t r_fin, r_drop, r_rev, r_use;
                nvn_rec_counts(&r_fin, &r_drop, &r_rev, &r_use);
                if (cap_records_drop())
                    logf("vk: RX_VK_CAP_RECORDS_DROP: records finalized %lld, dropped %lld, revived %lld (a binding began in a dropped one: 0 expected), "
                         "marked in use %lld", (long long)r_fin, (long long)r_drop, (long long)r_rev, (long long)r_use);
                size_t n_spans;
                {
                    std::lock_guard lk(shadow_mu);
                    n_spans = tex_spans.size();
                }
                logf("vk: capture ranges by source: imports of mirrored pools %zu (merged %zu), texture storage %zu (spans %zu), game pools "
                     "up to 64 MB %zu, every game pool %zu, the back end's pool records %zu", n_cap, n_capm,
                     n_tex, n_spans, n_pool, n_all, rec.size());
            }
            if (capture_gran_on()) {
                const int64_t pg = st_gran_pages.exchange(0), by = st_gran_bytes.exchange(0), fu = st_gran_full.exchange(0),
                              un = st_gran_union.exchange(0);
                logf("vk: capture by granules (RX_VK_CAPTURE_GRAN): a submit %.0f pages, %.2f MB copied (%.0f%% of their bytes), %.0f whole, "
                     "%.0f with granules of an entry no sync had copied; %lld pages made whole so far (read as submitted, a texture's storage)",
                     pg / 600.0, by / 600.0 / 1048576, pg ? 100.0 * by / (pg * 4096.0) : 0.0, fu / 600.0, un / 600.0,
                     (long long)st_gran_made_full.load());
            }
            if (pre_on) {
                int64_t again, left, runs, grown;
                {
                    std::lock_guard lk(pre.mu);
                    again = pre.st_again, left = pre.st_left, runs = pre.st_runs, grown = pre.st_grown;
                    pre.st_again = pre.st_left = pre.st_runs = pre.st_grown = 0;
                }
                logf("vk: capture copied ahead (TICK-043): a submit %.0f pages copied ahead, %.0f new at the submit, %.0f copied again "
                     "there (written again or written back since), %lld of 600 every page at the submit (%lld: ranges changed); the thread: %.1f rounds, "
                     "%.0f pages copied again, %.0f given back (no room) a submit, %lld buffers grown",
                     st_pre_k / 600.0, st_pre_new / 600.0, st_pre_again / 600.0, (long long)st_pre_fallback, (long long)st_pre_out, runs / 600.0,
                     again / 600.0, left / 600.0, (long long)grown);
                st_pre_k = st_pre_new = st_pre_again = st_pre_fallback = st_pre_out = 0;
                if (precopy_kick_mode() >= 2) {
                    const int64_t r = st_pre2_rounds.exchange(0), pg = st_pre2_pages.exchange(0), sk = st_pre2_skipped.exchange(0), ns = st_pre2_ns.exchange(0);
                    logf("vk: capture copied ahead at the presents (RX_VK_PRECOPY_KICK=2): %lld rounds, %.0f pages and %.2f ms each, %lld kicks "
                         "skipped (the copies before not taken)", (long long)r, r ? (double)pg / (double)r : 0.0, r ? ns / 1e6 / (double)r : 0.0, (long long)sk);
                }
            }
        }
    }
    return c;
}

/// (RX_VK_CAP_ONLY_GPU) a present: every 10 s, the capture's pages a frame (and with 2 those it would leave out), the reads
/// into the left-out ranges, and the largest of those ranges
void memory_cap_present() {
    if (!cap_only_gpu()) return;
    st_cap_presents.fetch_add(1, std::memory_order_relaxed);
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(10)) return;
    last = now;
    const double f = (double)std::max<int64_t>(st_cap_presents.exchange(0), 1);
    const int64_t pages = st_cap_pages.exchange(0), excl = st_excl_pages.exchange(0), takes = st_cap_takes.exchange(0);
    std::vector<std::pair<uint64_t, uint64_t>> ex;
    {
        std::lock_guard lk(cap_excl_mu);
        ex = cap_excl;
    }
    uint64_t total = 0;
    for (const auto& r : ex) total += r.second - r.first;
    std::sort(ex.begin(), ex.end(), [](const auto& a, const auto& b) { return a.second - a.first > b.second - b.first; });
    std::string top;
    for (size_t k = 0; k < ex.size() && k < 6; k++) {
        char t[64];
        snprintf(t, sizeof t, " %#llx+%lluK", (unsigned long long)ex[k].first, (unsigned long long)((ex[k].second - ex[k].first) >> 10));
        top += t;
    }
    logf("vk: capture (RX_VK_CAP_ONLY_GPU=%d), a frame over the last 10 s (%.0f frames, %.1f captures a frame): %.0f pages taken "
         "(%.1f MB), of them in the left-out ranges %.0f (counted with 2 only); reads and bindings into the left-out ranges %lld in "
         "all; left-out ranges %zu, %.0f MB, the largest:%s",
         cap_only_gpu(), f, takes / f, pages / f, pages * 4096.0 / 1048576.0 / f, excl / f, (long long)st_excl_reads.load(),
         ex.size(), total / 1048576.0, top.c_str());
}
/// (HL_UBO_CHECK) the texture storage the captures take, as of now (sorted, merged)
std::vector<std::pair<uint64_t, uint64_t>> memory_tex_capture_ranges() {
    std::lock_guard lk(cap_ranges_mu);
    return tex_cap_ranges;
}
/// The ranges the captures take (the mirrored pools, the texture storage, the small pools): their union, sorted and
/// merged, as of now; empty while no capture was made (memory_collect_written: a page in them written after its
/// submit's capture is left for the next capture). Built again only when one of the three lists changed, as
/// capture_make keeps its own union; the reference is the calling thread's until its next call
const std::vector<std::pair<uint64_t, uint64_t>>& capture_ranges_merged() {
    static const std::vector<std::pair<uint64_t, uint64_t>> none;
    static thread_local std::vector<std::pair<uint64_t, uint64_t>> merged;
    static thread_local uint64_t ver = ~uint64_t(0);
    // (no capture is ever made without the replay thread (RX_VK_ASYNC=0): the mirrored pools' writes were left for one
    // that never came, and the pools kept their first contents: a grey world)
    if (!capture_on() || !captures_seen.load(std::memory_order_relaxed)) return none;
    const bool dg = mem_diag_on();   // (DEGRADE4, RX_VK_MEM_DIAG: the lock, the pool-list refresh and the union rebuild timed and counted)
    const auto dg_t0 = dg ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::lock_guard lk(cap_ranges_mu);
    const auto dg_t1 = dg ? std::chrono::steady_clock::now() : dg_t0;
    dg_refresh_ran = false;
    refresh_pool_ranges_locked();   // (a pool made since the last capture: the next one takes its pages, not this)
    const auto dg_t2 = dg ? std::chrono::steady_clock::now() : dg_t0;
    if (dg && dg_refresh_ran) dg_ref_runs.fetch_add(1, std::memory_order_relaxed), dg_ref_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(dg_t2 - dg_t1).count(), std::memory_order_relaxed), dg_ref_pools.fetch_add((int64_t)all_pool_ranges.size(), std::memory_order_relaxed);
    if (ver != cap_ranges_ver) {
        ver = cap_ranges_ver;
        merged = capture_union_locked();
        if (dg) {
            dg_reb_runs.fetch_add(1, std::memory_order_relaxed);
            dg_reb_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - dg_t2).count(), std::memory_order_relaxed);
            dg_reb_out_n.fetch_add((int64_t)merged.size(), std::memory_order_relaxed);
        }
    }
    if (dg) dg_cr_calls.fetch_add(1, std::memory_order_relaxed), dg_cr_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - dg_t0).count(), std::memory_order_relaxed);
    return merged;
}
// (TICK-036, RX_VK_LOG_INHERIT) 64 bytes at the watched address: the retired mirror, guest memory and the new mirror, read back
VkBuffer iw_buf = VK_NULL_HANDLE;
VmaAllocation iw_alloc = nullptr;
void* iw_map = nullptr;
uint64_t iw_value = 0;   // (the submission whose uploads copied them: printed once it is done)
void inherit_watch_print() {
    if (!iw_value || mem_completed < iw_value || !iw_map) return;
    iw_value = 0;
    for (int k = 0; k < 3; k++) {
        const uint32_t* w = (const uint32_t*)iw_map + k * 16;
        logf("vk: inherit watch: %s: %08x %08x %08x %08x %08x %08x %08x %08x", k == 0 ? "retired mirror" : k == 1 ? "guest memory  " : "new mirror    ",
             w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
}
/// (stream REC1) A segment's worker: the value and epoch of the recording this segment belongs to, read at every use of them below until
/// memory_recording_thread_end. memory_epoch() (below, with memory_begin_submission) is what the replay thread's group takes when it begins
void memory_recording_thread(uint64_t value, const MemView& view) {
    tl_rec_set = true, tl_rec_value = value, tl_rec_epoch = view.epoch;
    tl_cap_limit = view.cap, tl_sub = view.sub.get();   // (stream SUB1)
}
void memory_recording_thread_end() {
    tl_rec_set = false, tl_cap_limit = 0, tl_sub = nullptr;
}
MemSubCheck memory_sub_check() {
    MemSubCheck c;
    c.cap_reads = st_sub_cap_reads.load(), c.cap_newer = st_sub_cap_newer.load(), c.cap_lost = st_sub_cap_lost.load(); c.pool_lost = st_sub_pool_lost.load();
    c.pool_checks = st_sub_pool_checks.load(), c.pool_newer = st_sub_pool_newer.load();
    c.list_adds = st_sub_list_adds.load(), c.list_other = st_sub_list_other.load();
    return c;
}
/// (RX_VK_REC_OVERLAP_CHECK) the reads of a segment's worker where its value or epoch differed from the globals: 0 with no recording beside another
void memory_recording_check(int64_t* reads, int64_t* value_diff, int64_t* epoch_diff) {
    *reads = st_rec_reads.load(), *value_diff = st_rec_value_diff.load(), *epoch_diff = st_rec_epoch_diff.load();
}
void memory_recording_value(uint64_t value, uint64_t completed) {
    mem_rec_value = value;
    if (completed > mem_completed) mem_completed = completed;
    inherit_watch_print();
}
// ---- (HeyListen TICK-053) the late pages merged: the capture's wait for the GPU ended ----
// A late page is one a submission still on the GPU writes back when the capture copies it (capture_make): its copy has the
// GPU's words as they were a frame before, and synced whole over the mirror it would put them back over the GPU's newer ones
// (hookshot's reason for the wait: one-frame flashes of OoT's exposure). The wait is for the previous frame's last write-back,
// i.e. for the GPU to finish the previous frame, once a frame on the game's thread: ~9 ms of a 35 ms frame on PC 3050 (RTX
// 3050, i5-10400F), the GPU idle meanwhile (63% busy). Copying the page live from guest memory on the GPU instead (TICK-017's
// RX_VK_CAPTURE_DEFER) reads the CPU's words of a later frame (the capture is there to stop that) and read the imported pages the
// CPU is writing: 15 fps plateaus on PC 3050.
// Here the page's copy from the capture is merged into the mirror word by word: only the words the CPU changed since the page
// was last synced to this mirror are copied; the GPU's words stay the mirror's. For that the bytes the mirror was last synced
// with are kept by page (a shadow, 4 KB in system memory), set at every sync of the page from a capture, and void when the
// mirror takes the page another way (live from guest memory, a readback refresh, a parallel segment's sync, a new mirror).
// A late page with no shadow yet is waited for as before (once; then it has one). The words the GPU wrote and the write-back
// landed in guest memory since the shadow was taken read as changed: copied again with the mirror's own value, harmless.
// RX_VK_LATE_MERGE=1: on; off by default: without the wait the game's thread runs ahead of the GPU, and on PC 3050 (over SSH, in
// session 0) the queue then idles 25-50 ms a frame between our own command buffers while both game threads wait for the GPU
// (TICK-053 in docs/perf-audit.md: not placed; the presentation, VRAM headroom and clocks ruled out), 23 fps against 28.5. The
// late bit rides in the capture table's slot (kCapLateBit, above).
bool late_merge_on() {
    static const bool v = getenv("RX_VK_LATE_MERGE") && atoi(getenv("RX_VK_LATE_MERGE")) != 0;
    return v;
}
struct LateShadow {
    uint32_t mid = 0;                   // (the mirror whose page holds these bytes; 0: none, void)
    uint64_t used = 0;                  // (gen_now at the last sync: the oldest go past kLateShadowMax)
    std::unique_ptr<uint8_t[]> bytes;   // (4 KB)
};
constexpr size_t kLateShadowMax = 4096;   // (16 MB)
std::unordered_map<uint32_t, LateShadow> late_shadows;   // (guest page -> its shadow; pools_mu)
std::atomic<int64_t> st_late_merged{0}, st_late_merged_bytes{0}, st_late_waited{0}, st_late_no_shadow{0}, st_late_seg{0};
void late_shadow_void(uint64_t page) {   // (pools_mu held: the mirror's page no longer holds what the shadow says)
    if (late_shadows.empty()) return;
    if (auto it = late_shadows.find((uint32_t)page); it != late_shadows.end()) it->second.mid = 0;
}
void late_shadow_void_range(uint64_t lo, uint64_t hi) {   // (pools_mu held)
    if (late_shadows.empty() || hi <= lo) return;
    for (uint64_t p = lo >> kPageShift; p <= (hi - 1) >> kPageShift; p++) late_shadow_void(p);
}
/// A shadow wanted for the page: an entry with no bytes yet, filled at the page's next sync from a capture (pools_mu held)
void late_shadow_want(uint64_t page) {
    if (late_shadows.size() >= kLateShadowMax && !late_shadows.count((uint32_t)page)) return;   // (full: the page waits as before)
    late_shadows.try_emplace((uint32_t)page);
}
/// Whether the page's shadow holds what its pool's mirror has for the page now (pools_mu held)
std::atomic<int64_t> st_late_why[4];   // (why a late page had no shadow: no entry, bytes not yet taken, void, another mirror)
bool late_shadow_valid_locked(uint64_t page) {
    const auto it = late_shadows.find((uint32_t)page);
    if (it == late_shadows.end()) return st_late_why[0]++, false;
    if (!it->second.bytes) return st_late_why[1]++, false;
    if (!it->second.mid) return st_late_why[2]++, false;
    const uint64_t g = page << kPageShift;
    auto pit = imported.upper_bound(g);
    if (pit == imported.begin()) return false;
    --pit;
    const Pool& p = pit->second;
    if (g >= p.lo && g < p.hi && p.mstate == Pool::MIRROR_ON && p.mirror && p.mirror_id == it->second.mid) return true;
    return st_late_why[3]++, false;
}
/// The page's shadow made or refreshed with the capture's bytes: the mirror holds them from this sync on (pools_mu held)
void late_shadow_set(uint64_t page, uint32_t mid, const uint8_t* bytes) {
    if (late_shadows.size() >= kLateShadowMax && !late_shadows.count((uint32_t)page)) {   // (the least recently synced go)
        uint64_t oldest = ~0ull;
        for (const auto& [p, s] : late_shadows) oldest = std::min(oldest, s.used);
        for (auto it = late_shadows.begin(); it != late_shadows.end();)
            it = it->second.used <= oldest + 64 ? late_shadows.erase(it) : std::next(it);
    }
    LateShadow& s = late_shadows[(uint32_t)page];
    if (!s.bytes) s.bytes.reset(new uint8_t[4096]);
    std::memcpy(s.bytes.get(), bytes, 4096);
    s.mid = mid, s.used = gen_now;
}
/// The words of now (the capture's page) that differ from the shadow, as runs of bytes (offset, length), 4-byte granular,
/// into out; the count. tests/test_late_merge.py
int late_diff_runs(const uint8_t* now, const uint8_t* shadow, uint32_t* off, uint32_t* len, int max_runs) {
    const uint64_t* a = (const uint64_t*)now;
    const uint64_t* b = (const uint64_t*)shadow;
    int n = 0;
    uint32_t run_lo = 0, run_hi = 0;
    for (uint32_t i = 0; i < 512; i++) {
        if (a[i] == b[i]) continue;
        const uint32_t* a4 = (const uint32_t*)(a + i);
        const uint32_t* b4 = (const uint32_t*)(b + i);
        for (uint32_t w = 0; w < 2; w++) {
            if (a4[w] == b4[w]) continue;
            const uint32_t at = i * 8 + w * 4;
            if (run_hi == at && run_hi) { run_hi += 4; continue; }
            if (run_hi) {
                if (n == max_runs) return -1;   // (cannot happen with 512: a page's words alternating is 512 runs)
                off[n] = run_lo, len[n] = run_hi - run_lo, n++;
            }
            run_lo = at, run_hi = at + 4;
        }
    }
    if (run_hi) {
        if (n == max_runs) return -1;
        off[n] = run_lo, len[n] = run_hi - run_lo, n++;
    }
    return n;
}

// ---- (HeyListen TICK-060) RX_VK_LATE_DEFER: the late pages' wait moved from the capture's take to the queue ----
// On PC 3050 (RTX 3050 on PCIe 3.0 x4, i5-10400F) the late-page wait above is ~8 ms of every ~36 ms frame: the held submits'
// thread waits there for the previous frame's last write-back while holding the replay, the Presentation Thread waits behind
// it, and the GPU, done with that frame's tail, then idles until the next recording arrives. With the switch on, a capture
// whose late value the queue already has (a signal of it or of a later value went out: the GPU reaches it with nothing more
// submitted) is taken without the wait: its late slots are noted (a LateFix: the capture buffer, the slots and their pages)
// and the replay goes on recording. Nothing that reads the capture buffer reaches the GPU before the fix: until it is applied
// every recording is held back (vk_replay.cpp submit_recording, the batched path), and every submit and flush applies the
// pending fixes first (queue_flush_locked: a wait for the value, then the same copies the take made after its wait: the late
// pages from guest memory into their slots); a thread that has to send something waits for the value before it takes the
// queue's lock (late_fix_wait_unlocked), and a poll of a fence neither waits nor flushes (what is held is not done anyway: a
// poll of the main thread's that waited under the lock held up the Presentation Thread 7.5 ms a frame in the first try). The
// CPU's own readers of a capture buffer (a replay read as submitted, the mirror sync's chunk hashes) ask late_fix_slot_pending:
// a read waits for the value and reads guest memory, a sync copies the page whole and keeps no hash of it. A thread of its own
// (vk_replay.cpp late_fix_main) waits for the value and applies
// the fix and sends the held recordings as soon as it is reached, so the GPU gets the new frame when the old one ends, as it
// did, with the CPU's recording done meanwhile. What the GPU reads is what the take's copies after the wait gave: the same
// bytes, copied at the same moment (the value's end), by another thread. Not deferred, as before: a late value not yet sent
// (held recordings, a queue stopped at an event), RX_VK_LATE_MERGE, a late page in a live texture's storage (uploads read it as
// submitted from the shadow the take copies: the take waits as before); a deferred late page in a pool with textures gets no
// shadow copy (an upload over it would read guest memory). At most kLateFixMax pending. On by default since the PC 3050 confirm (=0: off).
// tests/test_late_defer.py
bool late_defer_on() {   // (TICK-060: on by default after the PC 3050 confirm; =0 off)
    static const bool v = [] {
        const bool on = !getenv("RX_VK_LATE_DEFER") || atoi(getenv("RX_VK_LATE_DEFER")) != 0;
        if (on) logf("vk: late pages' wait deferred to the queue (RX_VK_LATE_DEFER)");
        return on;
    }();
    return v;
}
struct LateFix {
    uint64_t value = 0;                                  // (the late pages' write-back: their slots copied again once it is done)
    uint32_t gen = 0;                                    // (the capture's generation: its slots in the capture table)
    uint8_t* map = nullptr;                              // (the capture's buffer, kept in cap_bufs until its submission is done)
    VmaAllocation alloc = nullptr;
    size_t nbytes = 0;
    std::vector<std::pair<uint32_t, uint32_t>> slots;    // (slot, guest page)
};
std::mutex late_fix_mu;
std::deque<LateFix> late_fixes;          // (late_fix_mu; in take order, values NOT always rising: see memory_late_fix_apply)
std::atomic<uint64_t> late_fix_top{0};   // (the highest value a pending fix waits for; 0: none pending)
constexpr int kLateFixMax = 4;           // (pending at once; a take past it waits as before)
std::atomic<uint32_t> late_fix_gens[kLateFixMax];   // (the pending fixes' generations, 0: free: the readers' quick test)
/// Whether a capture's slot is a late one whose fix is pending (its bytes not yet the write-back's): *value, the value to wait for.
/// The CPU's readers of the capture buffers ask it: a replay read as submitted (memory_read_as_submitted) and the mirror sync's
/// chunk hashes (msync_diff), which must not take the slot's bytes before the fix
bool late_fix_slot_pending(uint32_t gen, uint32_t slot, uint64_t* value) {
    if (!gen || !late_fix_top.load(std::memory_order_acquire)) return false;
    bool any = false;
    for (int k = 0; k < kLateFixMax; k++) any |= late_fix_gens[k].load(std::memory_order_acquire) == gen;
    if (!any) return false;
    std::lock_guard lk(late_fix_mu);
    for (const LateFix& f : late_fixes) {
        if (f.gen != gen) continue;
        const auto it = std::lower_bound(f.slots.begin(), f.slots.end(), std::make_pair(slot, 0u));
        if (it != f.slots.end() && it->first == slot) {
            if (value) *value = f.value;
            return true;
        }
    }
    return false;
}
std::atomic<int64_t> st_late_deferred{0}, st_late_def_pages{0}, st_late_def_tex{0}, st_late_def_unsent{0};
std::atomic<int64_t> st_late_held{0};   // (DECOUPLE3: takes whose late value is behind a present the order thread holds: not waited for)
uint64_t memory_late_fix_pending() { return late_fix_top.load(std::memory_order_acquire); }
size_t late_fix_count() {
    std::lock_guard lk(late_fix_mu);
    return late_fixes.size();
}
/// The pending fixes whose value done has reached: their late pages copied again from guest memory into their slots (as the
/// take did after its wait). Called before anything goes to the queue (vk_replay.cpp, the queue's lock held), and by the CPU's
/// readers of a pending slot once its value is reached (late_fix_mu alone orders them: late_fix_top drops only after the copies).
/// (TICK-060m) Any fix whose value is reached, not only the front ones, and late_fix_top the highest pending value: the values are
/// not rising in take order (a capture's late value is the newest write-back of its own late pages: the next capture's late pages
/// can be older submissions' write-backs). With the front-only loop and the back's value as the top, a fix behind a lower one
/// left the top below its own value: a flush waited for the lower value and sent the recordings reading the unfixed slots, and
/// its buffer could be retired and reused before its fix
void memory_late_fix_apply(uint64_t done) {
    std::lock_guard lk(late_fix_mu);
    if (late_fixes.empty()) return;
    uint8_t* const base = (uint8_t*)host->guest_base();
    uint64_t top = 0;
    for (auto it = late_fixes.begin(); it != late_fixes.end();) {
        LateFix& f = *it;
        if (f.value > done) {
            top = std::max(top, f.value);
            ++it;
            continue;
        }
        for (const auto& [slot, page] : f.slots)
            guarded_copy(f.map + (uint64_t)slot * 4096, base + ((uint64_t)page << kPageShift), 4096);
        flush_mapped(f.alloc, f.nbytes);
        for (int k = 0; k < kLateFixMax; k++)
            if (late_fix_gens[k].load(std::memory_order_relaxed) == f.gen) {
                late_fix_gens[k].store(0, std::memory_order_release);
                break;
            }
        it = late_fixes.erase(it);
    }
    late_fix_top.store(top, std::memory_order_release);
}
std::atomic<int64_t> st_late_def_lower{0};   // (TICK-060m: fixes registered with a value below a pending one's)
/// (TICK-060m) A deferred take's fix registered: its generation for the readers' quick test, late_fix_top raised to its value
/// if higher (never lowered: see memory_late_fix_apply), the fix thread woken. late_fix_count() < kLateFixMax (one taker)
void late_fix_push(LateFix&& f) {
    const uint64_t v = f.value;
    {
        std::lock_guard fl(late_fix_mu);
        for (int k = 0; k < kLateFixMax; k++)
            if (!late_fix_gens[k].load(std::memory_order_relaxed)) {
                late_fix_gens[k].store(f.gen, std::memory_order_release);
                break;
            }
        const uint64_t top = late_fix_top.load(std::memory_order_relaxed);
        if (top > v) st_late_def_lower.fetch_add(1, std::memory_order_relaxed);
        late_fixes.push_back(std::move(f));
        late_fix_top.store(std::max(top, v), std::memory_order_release);
    }
    late_fix_wake(v);
}
/// (TICK-060m) The highest value of the pending fixes with a late page in [guest, guest + n) (0: none): a reader of guest memory
/// as submitted that has no capture slot to read (a texture's storage the CPU uploads from) waits for it
uint64_t late_fix_range_value(uint64_t guest, uint64_t n) {
    if (!n || !late_fix_top.load(std::memory_order_acquire)) return 0;
    const uint64_t p0 = guest >> kPageShift, p1 = (guest + n - 1) >> kPageShift;
    uint64_t v = 0;
    std::lock_guard lk(late_fix_mu);
    for (const LateFix& f : late_fixes)
        for (const auto& sp : f.slots)
            if (sp.second >= p0 && sp.second <= p1) {
                v = std::max(v, f.value);
                break;
            }
    return v;
}
std::atomic<int64_t> st_late_tex_waits{0};   // (TICK-060m: texture storage reads that waited for a pending late page's value)
/// (TICK-060m) Before the CPU reads [guest, guest + n) of guest memory for an upload (vk_texture.cpp guest_bytes): a late page
/// there whose fix is pending is not the write-back's yet in guest memory (the take did not wait, and gave it no shadow): its
/// value waited for (it is sent: no flush needed) and the fixes reached applied, as the take's wait had it before the upload
void memory_late_fix_wait_range(uint64_t guest, uint64_t n) {
    const uint64_t v = late_fix_range_value(guest, n);
    if (!v) return;
    st_late_tex_waits.fetch_add(1, std::memory_order_relaxed);
    vk_timeline_wait_sent(v);
    memory_late_fix_apply(vk_timeline_completed());
}
bool memory_is_rb_page_locked(uint32_t page);
// ---- (TICK-061, E3) RX_VK_STAMP_SPLIT=1 (off by default): a take's page stamps and table entries on the copy helpers ----
// take_capture stamps each page of the capture with its generation (stamp_page) and points each copied page's table entry at its
// slot (cap_entry_set), ~1,000-2,000 pages a take, serially under pools_mu. Here the two loops become one job of chunks claimed by
// the taking thread and the copy helpers (claim_all, as RX_VK_CAPTURE_CLAIM's copy), for takes of 1,024 pages or more.
// The same stores, at the same point of the critical section: the job runs and ends while the taking thread holds pools_mu (and
// waits for every chunk, claim_all), so no thread that reads the stamps or the table under that lock sees the take half done.
// The tables' chunks are made first, on the taking thread (the only allocation either store makes: stamp_page and cap_entry_set
// allocate a chunk on its first use, which two helpers must not race on); then each store is to its own page's word, by one
// thread. region_gen[r] = g is stored by every page of the region: the same value from each thread (g is the newest generation,
// so the result is g whichever store lands last), done with an atomic store so the threads do not race on the plain word.
// The stamps move after the texture-shadow block, which reads no stamp (both under the same locks).
bool stamp_split_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_STAMP_SPLIT");
        const bool v = e && atoi(e) != 0;
        logf("vk: a capture's page stamps: %s (RX_VK_STAMP_SPLIT)", v ? "on the copy helpers from 1,024 pages" : "on the taking thread, as before");
        return v;
    }();
    return on;
}
struct StampSplit {
    const uint32_t *pages, *copied, *slots;
    size_t n, m;
    uint32_t g;
    const uint8_t* late;
};
void stamp_split_chunk(void* ctx, int64_t i0, int64_t i1) {
    const StampSplit& w = *(const StampSplit*)ctx;
    for (int64_t i = i0; i < i1; i++) {
        if ((size_t)i < w.n) {
            const uint64_t p = w.pages[i];
            if (p >= kPages) continue;
            if (p == inherit_watch_page()) logf("vk: inherit watch: page %#llx stamped, gen %u", (unsigned long long)(p << kPageShift), w.g);
            store_u32(gen_chunks[p / kChunkPages][p % kChunkPages], w.g);
            std::atomic_ref<uint32_t>(region_gen[p / kRegionPages]).store(w.g, std::memory_order_relaxed);
        } else {
            const size_t j = (size_t)i - w.n;
            const uint64_t page = w.copied[j];
            if (cap_prev_on()) cap_prev_push(page);
            cap_table[page / kCapChunkPages][page % kCapChunkPages] = CapEntry{w.g, w.slots[j] | (w.late[w.slots[j]] ? kCapLateBit : 0u)};
        }
    }
}
void stamp_split_run(const uint32_t* pages, size_t n, const uint32_t* copied, const uint32_t* slots, size_t m, uint32_t g,
                     const uint8_t* late) {
    for (size_t i = 0; i < n; i++) {   // (the chunks first: see above)
        const uint64_t p = pages[i];
        if (p >= kPages) continue;
        auto& c = gen_chunks[p / kChunkPages];
        if (!c) {
            c.reset(new uint32_t[kChunkPages]);
            std::fill(c.get(), c.get() + kChunkPages, 0u);
        }
    }
    for (size_t j = 0; j < m; j++) {
        const uint64_t c = copied[j] / kCapChunkPages;
        if (c >= cap_table.size()) cap_table.resize(c + 1);
        if (!cap_table[c]) {
            cap_table[c].reset(new CapEntry[kCapChunkPages]);
            std::memset(cap_table[c].get(), 0, kCapChunkPages * sizeof(CapEntry));
        }
        if (cap_prev_on()) cap_prev_chunk(c);
    }
    StampSplit w{pages, copied, slots, n, m, g, late};
    ClaimJob job{nullptr, (int64_t)(n + m), nullptr, nullptr, 256};
    job.fn = stamp_split_chunk, job.ctx = &w;
    claim_all(job, copy_helper_count());
}
bool take_capture(std::unique_ptr<Capture> c, uint64_t value, uint64_t completed) {
    const auto tk0 = std::chrono::steady_clock::now();
    // (TICK-053) the late pages merged at their syncs instead (RX_VK_LATE_MERGE): no wait when every one of them has a shadow
    // of what its mirror holds; else the wait below, and a shadow wanted for each, made at its sync from this fresh copy
    bool late_merge = false, late_defer = false;
    if (c->late_value && c->map) {   // (the pages a submission still on the GPU writes back: see capture_make)
        if (late_merge_on()) {
            std::lock_guard sl(pools_mu);
            late_merge = true;
            for (uint32_t i : c->late)
                if (!late_shadow_valid_locked(c->pages[i])) {
                    late_merge = false;
                    break;
                }
            if (late_merge) st_late_merged.fetch_add(1, std::memory_order_relaxed);
            else {
                st_late_no_shadow.fetch_add(1, std::memory_order_relaxed);
                for (uint32_t i : c->late) late_shadow_want(c->pages[i]);
            }
        }
        // (TICK-060) RX_VK_LATE_DEFER: no wait here when the queue has the late value already and no late page is a live texture's
        // storage (the uploads read such pages as submitted, from the shadow the take copies below)
        if (!late_merge_on() && late_defer_on() && c->late_value > vk_timeline_completed()) {
            // (HeyListen, sprint 5) RX_VK_LATE_DEFER_TEX (on; =0: such a take waits, as before): a late page in a live texture's
            // storage no longer keeps the take waiting. In OoT it is one page, 0x11371e7000: two 1x1 textures of 128 bytes made at
            // boot (0x...d80, 0x...e00) beside bytes the CPU writes and a submission writes back every frame; that page alone made
            // 59-89 of ~106 takes wait for the GPU (~1.3 ms a frame once the held flush comes early). What an upload reads of such
            // a page is the texture's own bytes, which a write-back does not write (write-backs are of buffers: "texture storage
            // 0.00" in the write-backs' log): they are in the slot as copied at the submit, so the page's shadow is made from that
            // copy below, at the take, as for any other page of a texture's storage; the write-back's bytes reach the slot with
            // the fix, as for the other late pages. An upload over the page while its fix is pending still waits for the value
            // first (memory_late_fix_wait_range).
            static const bool defer_tex = !getenv("RX_VK_LATE_DEFER_TEX") || atoi(getenv("RX_VK_LATE_DEFER_TEX")) != 0;
            bool tex = false;
            if (!defer_tex)
                for (uint32_t i : c->late)
                    if (replay_tex_storage_in((uint64_t)c->pages[i] << kPageShift, 4096)) { tex = true; break; }
            {   // (sprint 5, RX_VK_LATE_TEX_LOG=1: which late pages lie in a live texture's storage, 40 takes)
                static const bool lg = getenv("RX_VK_LATE_TEX_LOG") != nullptr;
                static int logged;
                if (lg && tex && logged < 40) {
                    logged++;
                    char line[1024];
                    int n = 0, k = 0;
                    for (uint32_t i : c->late)
                        if (replay_tex_storage_in((uint64_t)c->pages[i] << kPageShift, 4096)) {
                            k++;
                            if (n < 900) n += snprintf(line + n, sizeof line - n, " %#llx", (unsigned long long)c->pages[i] << kPageShift);
                        }
                    logf("vk: late tex: %d of %zu late pages in a live texture's storage:%s", k, c->late.size(), line);
                }
            }
            if (tex) st_late_def_tex.fetch_add(1, std::memory_order_relaxed);
            else if (c->late_value > vk_timeline_signal_sent()) st_late_def_unsent.fetch_add(1, std::memory_order_relaxed);
            else if (late_fix_count() >= kLateFixMax) st_late_def_full.fetch_add(1, std::memory_order_relaxed);
            else late_defer = true, gpu_tail_note_late(c->late_value);   // (TICK-057's tail: the value the queue now waits for)
        }
        if (!late_merge && !late_defer) {
            st_late_waited.fetch_add(1, std::memory_order_relaxed);
            // (timed apart: the replay thread waits here for the GPU, the more often the fewer pools have a mirror. With
            // RX_VK_MIRROR_MB=1024 on an 8 GB card it was most of a capture's 2.4-3 ms, six submits a frame: Hyrule Field at
            // 35-45 fps instead of 55, issue 995)
            // (ported from Hookshot 54530a0d, pixl27: "The captures' wait for late pages follows the GPU: no white flashes on
            // slower cards") Upstream cut this wait at a fixed 20 ms, and a card whose frames take longer than that on the GPU
            // had nearly every wait the exposure needs cut: the page's copy, made before the write-back landed, was what the
            // mirror sync put back (the CPU's reset sums over the GPU's light) and the picture flashed white. Here the fixed
            // cut was 250 ms, which already covers ordinary slow frames; this port makes the cap follow the GPU as upstream
            // does: the larger of RX_VK_CAPTURE_WAIT_MAX_MS (20 by default; the floor upstream measured) and four times a
            // running estimate of the long waits (RX_VK_CAPTURE_WAIT_K, 4; from the waits that had to wait: up 0.9 ms when one
            // takes longer than the estimate, 2 ms when one is cut, down 0.1 ms otherwise), at most 250 ms. So a fast card no
            // longer blocks up to 250 ms for a few-ms wait, and a slow one raises the cap to what its frames need.
            // RX_VK_CAPTURE_WAIT_ADAPT=0: the fixed 250 ms this port found (or RX_VK_CAPTURE_WAIT_MAX_MS, when set), as
            // before this port. A wait that is cut leaves the submit's copy of its late pages in place (and their hashes), as
            // upstream: re-copying guest memory then is what takes the CPU's reset sums over the GPU's newest light. With
            // LATE_DEFER on (the default) these waits are
            // the takes it keeps: a value not yet sent, a late page in a texture's storage, kLateFixMax fixes pending; the
            // deferred ones already follow the GPU on the fix thread, up to 2 s, with the readers that need them waiting.
            static const int wait_max_ms = getenv("RX_VK_CAPTURE_WAIT_MAX_MS") ? std::max(0, atoi(getenv("RX_VK_CAPTURE_WAIT_MAX_MS"))) : 20;
            static const bool adapt = !getenv("RX_VK_CAPTURE_WAIT_ADAPT") || atoi(getenv("RX_VK_CAPTURE_WAIT_ADAPT")) != 0;
            static const int wait_fixed_ms = getenv("RX_VK_CAPTURE_WAIT_MAX_MS") ? wait_max_ms : 250;   // (this port's fixed cap)
            static const int64_t k = getenv("RX_VK_CAPTURE_WAIT_K") ? std::clamp<int64_t>(atoi(getenv("RX_VK_CAPTURE_WAIT_K")), 1, 16) : 4;
            static std::atomic<int64_t> p90_us{(int64_t)wait_max_ms * 500};
            static std::atomic<int64_t> st_waits{0}, st_cut{0};
            const int64_t p90 = p90_us.load(std::memory_order_relaxed);
            const int cap_ms = adapt ? (int)std::clamp<int64_t>(k * p90 / 1000, wait_max_ms, std::max(wait_max_ms, 250)) : wait_fixed_ms;
            const uint64_t done0 = vk_timeline_completed();
            // (DECOUPLE3) a late value behind a present the order thread holds is not signalled before that present is recorded
            // (timeline_order.h): no wait can reach it now, so the take goes on at once as a wait that ran out would (the submit's
            // copy of its late pages kept), and the cap does not learn from it
            const uint64_t held = vk_timeline_held_present();
            const bool behind_held = held && c->late_value >= held && c->late_value > vk_timeline_signal_sent();
            if (behind_held && st_late_held.fetch_add(1, std::memory_order_relaxed) % 600 == 0)
                logf("vk: captures' late pages behind a present the order thread holds, not waited for: %lld",
                     (long long)st_late_held.load(std::memory_order_relaxed));
            const bool must_wait = adapt && done0 < c->late_value && !behind_held;
            const auto tw = std::chrono::steady_clock::now();
            if (done0 < c->late_value && !behind_held) gpu_tail_note_late(c->late_value);   // (TICK-057: a real wait)
            bool done = true;
            if (behind_held) done = false;
            else if (cap_ms > 0) done = vk_timeline_wait_for(c->late_value, (uint32_t)cap_ms);
            else vk_timeline_wait(c->late_value);   // (RX_VK_CAPTURE_WAIT_MAX_MS=0: no cap of its own, the wait's 250 ms)
            if (must_wait) {
                const int64_t took = done ? std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tw).count()
                                          : (int64_t)cap_ms * 1000;
                if (!done) p90_us.fetch_add(2000, std::memory_order_relaxed);
                else if (took > p90) p90_us.fetch_add(900, std::memory_order_relaxed);
                else if (p90_us.fetch_sub(100, std::memory_order_relaxed) < 100) p90_us.store(0, std::memory_order_relaxed);
                static std::atomic<bool> told{false};   // (once: a card slower than the cap, for the players' logs)
                if (cap_ms >= 2 * wait_max_ms && !told.exchange(true))
                    logf("vk: captures' waits for late pages: the cap follows a slower GPU, now %d ms (RX_VK_CAPTURE_WAIT_MAX_MS %d)",
                         cap_ms, wait_max_ms);
            }
            st_cut += !done;
            if (++st_waits % 1200 == 0)
                logf("vk: captures' waits for late pages: %lld, %lld of them cut; the cap now %d ms (RX_VK_CAPTURE_WAIT_MAX_MS %d%s, "
                     "the waits' 90th percentile %.1f ms)", (long long)st_waits.load(), (long long)st_cut.load(), cap_ms,
                     wait_max_ms, adapt ? "" : ", fixed", p90_us.load() / 1000.0);
            st_tk_late += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tw).count();
            st_tk_late_n++;
            st_tr_late_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tw).count(),
                                    std::memory_order_relaxed);
            st_tr_late_n.fetch_add(1, std::memory_order_relaxed);
            uint8_t* const base = (uint8_t*)host->guest_base();
            for (uint32_t i : c->late) {
                if (!done) continue;   // (a cut wait: the submit's copy and its hashes stay, not guest memory's reset words)
                guarded_copy((uint8_t*)c->map + (uint64_t)i * 4096, base + ((uint64_t)c->pages[i] << kPageShift), 4096);
                if (i < c->hok.size()) c->hok[i] = 0;   // (TICK-060: other bytes than the copy hashed)
            }
            if (done) flush_mapped(c->alloc, c->nbytes);
        }
    }
    const auto tl = std::chrono::steady_clock::now();
    std::lock_guard lk(pools_mu);
    const auto tk_locked = std::chrono::steady_clock::now();
    st_tk_lock += std::chrono::duration<double, std::milli>(tk_locked - tl).count();
    cur_cap_value = value;
    cur_cap_gen = 0;
    // (captures past the last kKeep, or past the byte budget, retired once the work that read them is done)
    while (!cap_bufs.empty()) {
        auto oldest = cap_bufs.begin();
        const bool over = cap_bufs.size() > kKeep || cap_bytes > kCapBytesMax;
        if (!over || std::max(oldest->second.value, oldest->second.last_use) > completed) break;
        cap_buf_retire(oldest);
    }
    uint32_t g = 0;
    // (TICK-061, E3: RX_VK_STAMP_SPLIT=1 stamps the pages and sets the table entries on the copy helpers, below)
    const bool split = stamp_split_on() && copy_helper_count() > 0 && c->pages.size() >= 1024;
    if (!c->pages.empty()) {
        g = ++gen_now;
        gen_cpu_last = g;
        if (!split) {
            const auto ts0 = std::chrono::steady_clock::now();
            for (uint32_t p : c->pages) stamp_page(p, g);
            st_tk_stamps += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
        }
        pages_collected += c->pages.size();
    }
    if (!c->gmask.empty() && c->map && tex_capture_on()) {   // (sprint 5, RX_VK_CAPTURE_GRAN: a texture's storage is taken whole)
        // (a page of it copied by granules: the rest of its slot from guest memory now, a few microseconds after the capture's
        // copy (a late page's copy does the same later), and the page whole from its next capture on: the shadow below is a page)
        std::lock_guard sk(shadow_mu);
        if (!tex_merged.empty()) {
            uint8_t* const base = (uint8_t*)host->guest_base();
            for (size_t i = 0; i < c->copied.size(); i++) {
                const uint32_t s = c->slots[i];
                if (c->gmask[s] == 0xff || !in_tex_merged((uint64_t)c->copied[i] << 12)) continue;
                for (unsigned k = 0; k < 8; k++)
                    if (!(c->gmask[s] >> k & 1))
                        guarded_copy((uint8_t*)c->map + (uint64_t)s * 4096 + k * 512, base + ((uint64_t)c->copied[i] << kPageShift) + k * 512, 512);
                c->gmask[s] = 0xff;
                if (PageX* x = pagex(c->copied[i], true)) x->full = 1;
                st_gran_made_full.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    shadow_seq_own.store(0, std::memory_order_relaxed);   // (no copy is this submission's until its capture's block below)
    if (!c->pages.empty() && tex_capture_on()) {   // (the texture storage it took: the shadow, as of this submit)
        std::lock_guard sk(shadow_mu);
        shadow_seq++;
        shadow_seq_own.store(shadow_seq, std::memory_order_relaxed);
        // (the copies of pages no capture took in the last 256 submits go, over 32 MB of them, every 256 captures: such a page is what guest
        // memory holds (a write drops its copy), and the cap's sweep below came only at 256 MB. RX_VK_SHADOW_SWEEP_OFF=1: the cap's alone)
        static const bool sweep_off = getenv("RX_VK_SHADOW_SWEEP_OFF") != nullptr;
        if (!sweep_off && shadow_seq % 256 == 0 && shadow_n.load(std::memory_order_relaxed) > 8192)
            for (auto it = shadow.begin(); it != shadow.end();) {
                if (it->second.seq + 256 >= shadow_seq) { ++it; continue; }
                auto r = shadow_regions.find(it->first >> 9);
                if (r != shadow_regions.end() && --r->second == 0) shadow_regions.erase(r);
                it = shadow.erase(it);
                shadow_n--;
            }
        const auto tsh0 = std::chrono::steady_clock::now();
        if (!tex_merged.empty() && shadow_fast_on() &&   // (TICK-061: see shadow_take_fast; not with deferred late slots, TICK-060)
            shadow_take_fast(c->pages.data(), c->pages.size(), c->copied.data(), c->slots.data(), c->copied.size(),
                             (const uint8_t*)c->map)) {
            st_tk_shadow_fast++;
        } else if (!tex_merged.empty()) {
            // (every page written since the last capture: its old copy is stale; the ones copied now replace it)
            for (uint32_t p : c->pages)
                if (in_tex_merged((uint64_t)p << 12)) shadow_erase(p);
            bool swept = false;
            for (size_t i = 0; i < c->copied.size(); i++) {
                const uint32_t p = c->copied[i];
                if (!in_tex_merged((uint64_t)p << 12)) continue;
                // (TICK-060: a deferred late page's slot is not the write-back's yet. Sprint 5: its shadow is made all the same,
                // from the slot as copied at the submit: a texture's own bytes there are not what the write-back writes; see
                // RX_VK_LATE_DEFER_TEX in take_capture. Pages with no texture's storage never come here: in_tex_merged above)
                if (shadow_n.load(std::memory_order_relaxed) >= kShadowMax) {
                    if (swept) break;
                    swept = true;
                    for (auto it = shadow.begin(); it != shadow.end();) {
                        if (it->second.seq + 64 >= shadow_seq) { ++it; continue; }
                        auto r = shadow_regions.find(it->first >> 9);
                        if (r != shadow_regions.end() && --r->second == 0) shadow_regions.erase(r);
                        it = shadow.erase(it);
                        shadow_n--;
                    }
                    if (shadow_n.load(std::memory_order_relaxed) >= kShadowMax) break;
                }
                ShadowPage& slot = shadow[p];
                if (!slot.b) {
                    slot.b.reset(new uint8_t[4096]);
                    shadow_regions[p >> 9]++;
                    shadow_n++;
                }
                slot.seq = shadow_seq;
                cap_read_copy(slot.b.get(), (const uint8_t*)c->map + (uint64_t)c->slots[i] * 4096, 4096);
            }
        }
        st_tk_shadow += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tsh0).count();
    }
    if (!c->deferred.empty()) {   // (TICK-017: the pages the wait was for, logged: the evidence of which reads need the GPU's results)
        static int64_t caps, pages_n, logged;
        caps++, pages_n += (int64_t)c->deferred.size();
        for (uint32_t p : c->deferred)
            if (logged < 24) {
                logged++;
                const uint64_t ga = (uint64_t)p << kPageShift;
                auto pit = imported.upper_bound(ga);
                const Pool* pool = pit != imported.begin() && ga < std::prev(pit)->second.hi ? &std::prev(pit)->second : nullptr;
                logf("vk: capture defer: page %#llx (pool %#llx+%#llx, readback page %d) left to the GPU's copy at %llu",
                     (unsigned long long)ga, (unsigned long long)(pool ? pool->lo : 0), (unsigned long long)(pool ? ga - pool->lo : 0),
                     memory_is_rb_page_locked(p) ? 1 : 0, (unsigned long long)value);
            }
        if (caps % 600 == 0)
            logf("vk: capture defer: %lld captures had pages a write-back in flight writes (%.2f pages each)", (long long)caps,
                 pages_n / 600.0), pages_n = 0;
    }
    const auto tk1 = std::chrono::steady_clock::now();
    bool split_done = false;
    if (!c->copied.empty() && g && c->map) {   // (its buffer kept with the captures, for the mirror syncs)
        CapBuf b{value, c->buffer, c->alloc, c->bsize, c->map};
        b.used = std::min<uint64_t>(c->nbytes, c->bsize);
        if (c->hok.size() == c->pages.size() && !c->hok.empty()) {   // (TICK-060: the copy's slot hashes kept with it)
            if (late_defer)
                for (uint32_t i : c->late) c->hok[i] = 0;   // (copied again at its fix: hashed by the sync as before)
            std::shared_ptr<CapHash> ch;
            if (!cap_hash_free.empty()) ch = std::move(cap_hash_free.back()), cap_hash_free.pop_back();
            else ch = std::make_shared<CapHash>();
            ch->h.swap(c->hashes);
            ch->ok.swap(c->hok);
            b.hash = std::move(ch);
        }
        if (!c->gmask.empty()) {   // (sprint 5: the slots' granules kept with the buffer, and each page's with its entry)
            for (size_t i = 0; i < c->copied.size(); i++)
                if (PageX* x = pagex(c->copied[i], true)) x->gm = c->gmask[c->slots[i]];
            b.gmask = std::make_shared<std::vector<uint8_t>>();
            b.gmask->swap(c->gmask);
        }
        c->buffer = VK_NULL_HANDLE, c->alloc = nullptr, c->map = nullptr, c->bsize = 0;
        cap_bufs.emplace(g, b);
        cap_bytes += b.size, cap_used += b.used;
        cur_cap_gen = g;
        cap_latest.store(g, std::memory_order_relaxed);   // (stream SUB1)
        // (TICK-053: a late page merged at its sync carries kCapLateBit; a slot is the page's index in c->pages, as c->late)
        static thread_local std::vector<uint8_t> late_mark;
        late_mark.assign(c->pages.size(), 0);
        if (late_merge)
            for (uint32_t i : c->late) late_mark[i] = 1;
        if (lag_on()) {   // (RX_VK_LAG_LOG: this capture's pages, to compare when the recording is whole and when the GPU is done)
            static thread_local std::vector<uint8_t> lm;
            lm.assign(c->pages.size(), 0);
            if (late_merge || late_defer)
                for (uint32_t i : c->late) lm[i] = 1;
            lag_cap_taken(value, g, c->copied.data(), c->slots.data(), c->copied.size(), lm.data());
        }
        const auto te0 = std::chrono::steady_clock::now();
        if (split) {
            stamp_split_run(c->pages.data(), c->pages.size(), c->copied.data(), c->slots.data(), c->copied.size(), g, late_mark.data());
            split_done = true;
        } else {
            for (size_t i = 0; i < c->copied.size(); i++)
                cap_entry_set(c->copied[i], CapEntry{g, c->slots[i] | (late_mark[c->slots[i]] ? kCapLateBit : 0u)});
        }
        st_tk_entries += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - te0).count();
        if (late_defer) {   // (TICK-060: the late slots copied again once their write-back is done, before anything reads them)
            LateFix f;
            f.value = c->late_value, f.gen = g, f.map = (uint8_t*)b.map, f.alloc = b.alloc, f.nbytes = c->nbytes;
            for (uint32_t i : c->late) f.slots.push_back({i, c->pages[i]});
            static int logged;
            for (uint32_t i : c->late)
                if (logged < 24) {
                    logged++;
                    const uint64_t ga = (uint64_t)c->pages[i] << kPageShift;
                    auto pit = imported.upper_bound(ga);
                    const Pool* pool = pit != imported.begin() && ga < std::prev(pit)->second.hi ? &std::prev(pit)->second : nullptr;
                    logf("vk: late page deferred: %#llx (pool %#llx+%#llx, readback page %d), write-back %llu, submission %llu",
                         (unsigned long long)ga, (unsigned long long)(pool ? pool->lo : 0), (unsigned long long)(pool ? ga - pool->lo : 0),
                         memory_is_rb_page_locked(c->pages[i]) ? 1 : 0, (unsigned long long)c->late_value, (unsigned long long)value);
                }
            st_late_deferred.fetch_add(1, std::memory_order_relaxed);
            st_late_def_pages.fetch_add((int64_t)c->late.size(), std::memory_order_relaxed);
            late_fix_push(std::move(f));   // (slots in rising order: late_fix_slot_pending's lower_bound)
        }
    }
    if (split && !split_done) {   // (no buffer kept: the stamps alone)
        const auto te0 = std::chrono::steady_clock::now();
        stamp_split_run(c->pages.data(), c->pages.size(), nullptr, nullptr, 0, g, nullptr);
        st_tk_entries += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - te0).count();
    }
    cap_view_bump();
    if (c->map) cap_buf_free(c->buffer, c->alloc, c->map, c->bsize), c->buffer = VK_NULL_HANDLE, c->map = nullptr;
    {
        std::lock_guard lk(cap_mu);
        if (spare.size() < 8) spare.push_back(std::move(c));
    }
    {   // (every 600 takes: where a take's time went)
        const auto tk2 = std::chrono::steady_clock::now();
        static int64_t n;
        st_tk_stamp += std::chrono::duration<double, std::milli>(tk1 - tk_locked).count();
        st_tk_all += std::chrono::duration<double, std::milli>(tk2 - tk0).count();
        if (++n % 600 == 0) {
            logf("vk: a capture taken (ms): all %.3f; GPU wait for late pages %.3f (%lld of 600 takes), pools lock %.3f, retires "
                 "and stamps %.3f, bytes copied %.3f; %zu kept (%llu MB), %zu spare buffers, %zu texture pages copied (%llu MB)",
                 st_tk_all / 600, st_tk_late / 600, (long long)st_tk_late_n, st_tk_lock / 600, st_tk_stamp / 600, st_tk_copy / 600,
                 cap_bufs.size(), (unsigned long long)(cap_bytes >> 20), cap_free.size(), shadow_n.load(std::memory_order_relaxed),
                 (unsigned long long)(shadow_n.load(std::memory_order_relaxed) >> 8));
            st_tk_all = st_tk_stamp = st_tk_copy = st_tk_late = st_tk_lock = 0, st_tk_late_n = 0;
            // (TICK-061) inside it: the page stamps, the texture shadow block, the table entries (with RX_VK_STAMP_SPLIT the stamps
            // are in the entries' part); and the capture copies made by claiming (RX_VK_CAPTURE_CLAIM) and the helpers' tokens taken
            logf("vk: a capture taken, in parts (ms): page stamps %.3f, texture shadow %.3f (%lld of 600 by RX_VK_SHADOW_FAST), table "
                 "entries %.3f; copies by claiming %lld, helpers in time %lld", st_tk_stamps / 600, st_tk_shadow / 600,
                 (long long)st_tk_shadow_fast, st_tk_entries / 600, (long long)st_claim_copies.exchange(0),
                 (long long)st_claim_helped.exchange(0));
            st_tk_stamps = st_tk_shadow = st_tk_entries = 0, st_tk_shadow_fast = 0;
            if (capture_hash_on()) {   // (TICK-060)
                static int64_t l_m, l_u, l_a;
                const int64_t m = st_hash_made.load(), u = st_hash_used.load(), a = st_hash_again.load();
                logf("vk: capture hashes (RX_VK_CAPTURE_HASH): %.0f slots hashed by the copy a submit; the syncs took %.0f, hashed %.0f again",
                     (m - l_m) / 600.0, (u - l_u) / 600.0, (a - l_a) / 600.0);
                l_m = m, l_u = u, l_a = a;
            }
            if (late_defer_on()) {   // (TICK-060)
                static int64_t l_d, l_p, l_t, l_u, l_f, l_r, l_s, l_x, l_lo;
                const int64_t d = st_late_deferred.load(), pg = st_late_def_pages.load(), t = st_late_def_tex.load(), u = st_late_def_unsent.load();
                logf("vk: late pages deferred (RX_VK_LATE_DEFER): %lld takes not waited (%.1f late pages each), waited as before: %lld "
                     "(a late page in a live texture's storage), %lld (the value not sent yet), %lld (%d fixes pending); before their fix, %lld replay "
                     "reads of a late slot (waited), %lld syncs of one (copied whole), %lld texture storage reads (waited); %lld fixes below a "
                     "pending one's value", (long long)(d - l_d),
                     d - l_d ? (double)(pg - l_p) / (double)(d - l_d) : 0.0, (long long)(t - l_t), (long long)(u - l_u),
                     (long long)(st_late_def_full.load() - l_f), kLateFixMax, (long long)(st_late_reads.load() - l_r),
                     (long long)(st_late_syncs.load() - l_s), (long long)(st_late_tex_waits.load() - l_x),
                     (long long)(st_late_def_lower.load() - l_lo));
                l_d = d, l_p = pg, l_t = t, l_u = u, l_f = st_late_def_full.load(), l_r = st_late_reads.load(), l_s = st_late_syncs.load();
                l_x = st_late_tex_waits.load(), l_lo = st_late_def_lower.load();
            }
            if (late_merge_on()) {   // (TICK-053)
                static int64_t l_m, l_w, l_ns, l_b, l_seg;
                const int64_t m = st_late_merged.load(), w = st_late_waited.load(), ns = st_late_no_shadow.load();
                const int64_t b = st_late_merged_bytes.load(), seg = st_late_seg.load();
                static int64_t l_why[4];
                int64_t why[4];
                for (int k = 0; k < 4; k++) why[k] = st_late_why[k].load();
                logf("vk: late pages merged (RX_VK_LATE_MERGE): %lld takes merged (no wait), %lld waited (%lld for a page with no "
                     "shadow yet: %lld never late, %lld not synced since, %lld void, %lld another mirror), %.1f KB of changed words a "
                     "take, %lld pages in a segment; %zu shadows", (long long)(m - l_m), (long long)(w - l_w), (long long)(ns - l_ns),
                     (long long)(why[0] - l_why[0]), (long long)(why[1] - l_why[1]), (long long)(why[2] - l_why[2]), (long long)(why[3] - l_why[3]),
                     m - l_m ? (b - l_b) / 1024.0 / (m - l_m) : 0.0, (long long)(seg - l_seg), late_shadows.size());
                l_m = m, l_w = w, l_ns = ns, l_b = b, l_seg = seg;
                std::memcpy(l_why, why, sizeof why);
            }
        }
    }
    return true;
}
/// (stream R3) The CPU's signals at the front of the sequence, taken in order (each one's capture, if it has one) and handed back
/// with their events and values; the first submit's capture stops it. The replay applies them and lets the stopped queues go on
void memory_take_signals(uint64_t value, uint64_t completed, std::vector<std::pair<uint64_t, uint32_t>>& out) {
    if (completed > mem_completed) mem_completed = completed;
    for (;;) {
        CapItem it;
        {
            std::lock_guard lk(cap_mu);
            if (captures.empty() || !captures.front().sig) return;
            it = std::move(captures.front());
            captures.pop_front();
            signals_queued.fetch_sub(1, std::memory_order_release);
            submits_taken.fetch_add(1, std::memory_order_release);
        }
        out.emplace_back(it.gpu, it.value);
        if (it.c) take_capture(std::move(it.c), value, completed);
    }
}
bool memory_take_capture(uint64_t value, uint64_t completed) {
    if (completed > mem_completed) mem_completed = completed;
    if (!capture_on()) return false;
    std::unique_ptr<Capture> c;
    {
        std::lock_guard lk(cap_mu);
        if (captures.empty() || captures.front().sig) return false;   // (a signal in front: the replay takes those first)
        c = std::move(captures.front().c);
        captures.pop_front();
        submits_taken.fetch_add(1, std::memory_order_release);
    }
    return take_capture(std::move(c), value, completed);
}
/// (hookshot) A capture made and taken at once, for a submission going on from a wait the CPU's signal met
/// (vk_replay.cpp resume_queue): the CPU's writes up to that signal, which the console's GPU reads after its wait
bool memory_capture_now(uint64_t value, uint64_t completed) {
    if (completed > mem_completed) mem_completed = completed;
    std::unique_ptr<Capture> c = capture_make();
    return c && take_capture(std::move(c), value, completed);
}

/// (RX_VK_LAG_LOG, vk_lag.cpp) The sampled pages of one capture against guest memory now: the pages the game has written other
/// bytes into since the capture copied them, by what the GPU has bound the page for. Kinds: 0 uniform, 1 vertex or index, 2
/// storage, indirect, GPU-written or another binding, 3 never bound by a record. A buffer already retired: all skipped.
void memory_lag_compare(uint32_t gen, const uint32_t* pages, const uint32_t* slots, size_t n, LagCmp& out) {
    const auto t0 = std::chrono::steady_clock::now();
    static thread_local uint8_t cur[4096];
    std::lock_guard lk(pools_mu);
    auto it = cap_bufs.find(gen);
    if (it == cap_bufs.end() || !it->second.map) {
        out.skipped += (int64_t)n;
        return;
    }
    const uint8_t* const map = static_cast<const uint8_t*>(it->second.map);
    const uint64_t used = it->second.used;
    const uint8_t* const base = host->guest_base();
    for (size_t i = 0; i < n; i++) {
        if ((uint64_t)slots[i] * 4096 + 4096 > used) { out.skipped++; continue; }
        if (!guarded_copy(cur, base + ((uint64_t)pages[i] << kPageShift), 4096)) { out.skipped++; continue; }
        out.sampled++;
        if (!std::memcmp(cur, map + (uint64_t)slots[i] * 4096, 4096)) continue;
        const uint16_t u = ledger_use_of(pages[i]);
        out.differ[u & kUseUniform ? 0 : u & (kUseVertex | kUseIndex) ? 1 : u ? 2 : 3]++;
    }
    out.ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}

namespace {

/// The imported pool holding [guest, guest + size) (imported now if it was not yet); null outside the pools.
/// pools_mu held.
Pool* pool_cache[4096];   // (by 64 KB page: the pools buffer bindings hit lately)
std::atomic<uint64_t> pools_gen{1};   // (bumped when a pool leaves the table: the recording threads' caches go stale)
struct TlPool {
    Pool* p;
    uint64_t gen;
};
thread_local TlPool tl_pools[1024];   // (a parallel replay thread's: by 64 KB page, read without the lock)
// (TICK-052) RX_VK_TL_POOLS_WIDE (on by default since TICK-054; =0: off): 16384 entries (1 GB before two pages share one) instead of 1024 (64 MB): the game's
// pools lie further apart than that, and pages 64 MB apart took turns in one entry (a third of a command buffer's buffer binds went
// to the lock, "bind page range")
constexpr uint64_t kTlWide = 16384;
thread_local TlPool* tl_pools_wide = nullptr;
bool tl_wide_on() {
    static const bool on = !getenv("RX_VK_TL_POOLS_WIDE") || atoi(getenv("RX_VK_TL_POOLS_WIDE")) != 0;   // (TICK-054: on by default)
    return on;
}
TlPool& tl_pool_entry(uint64_t guest) {
    if (!tl_wide_on()) return tl_pools[(guest >> 16) & 1023];
    if (!tl_pools_wide) tl_pools_wide = new TlPool[kTlWide]();   // (once a thread; kept for its life)
    return tl_pools_wide[gone_ring::page_slot(guest, kTlWide)];
}

Pool* pool_of(uint64_t guest, uint64_t size) {
    if (!size || size > UINT64_MAX - guest) return nullptr;
    if (last_pool && guest >= last_pool->lo && guest + size <= last_pool->hi) return last_pool;
    Pool*& slot = pool_cache[(guest >> 16) & 4095];
    if (slot && guest >= slot->lo && guest + size <= slot->hi) return last_pool = slot;
    Pool* found = pool_lookup(guest, size);
    if (found) slot = found;
    return found;
}

// ---- pools imported in the background: an import took 5-45 ms (the driver locks the pages; the game's threads keep
// the address space busy committing theirs), and the game makes ~13 pools a second. The host says when the game makes
// one (memory_pool_created), a thread of ours imports it, and a lookup that finds one under way waits for it rather
// than importing it again. Imports made are handed over in a list (the lookup holds pools_mu, the thread never). ----
std::mutex bg_mu;
std::condition_variable bg_cv, bg_done_cv;
std::deque<std::pair<uint64_t, uint64_t>> bg_queue;
std::map<uint64_t, uint64_t> bg_inflight;   // [lo, hi) queued or being imported, under bg_mu (Longshot 839a8cc4, #468)
std::vector<std::pair<uint64_t, Pool>> bg_ready;
int64_t st_bg_imports, st_bg_waits, st_prefetch_sent, st_prefetch_used, st_prefetch_dropped;
void bg_main();
void bg_start() {   // (bg_mu held)
    static bool started;
    if (!started) {
        started = true;
        std::thread(bg_main).detach();
    }
}

void bg_main() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk imports");
    for (;;) {
        std::pair<uint64_t, uint64_t> r;
        {
            std::unique_lock lk(bg_mu);
            bg_cv.wait(lk, [] { return !bg_queue.empty(); });
            r = bg_queue.front();
            bg_queue.pop_front();
        }
        Pool p;
        const bool ok = import_pool(r.first, r.second, p);
        std::lock_guard lk(bg_mu);
        p.prefetched = true;
        if (ok) bg_ready.push_back({r.first, p}), st_bg_imports++;
        bg_inflight.erase(r.first);
        bg_done_cv.notify_all();
    }
}

/// The imports the thread made, into the table (pools_mu held); one already there makes the new one redundant
void bg_drain() {
    std::vector<std::pair<uint64_t, Pool>> ready;
    {
        std::lock_guard lk(bg_mu);
        if (bg_ready.empty()) return;
        ready.swap(bg_ready);
    }
    for (auto& [lo, p] : ready) {
        auto imp = imported.find(lo);
        if (imp != imported.end() && imp->second.hi >= p.hi) {
            destroy_import_buffer(p.buffer);
            vkFreeMemory(dev.device, p.memory, nullptr);
            pinned_sub(p.hi - p.lo);
            for (VkDeviceMemory m : p.pieces) vkFreeMemory(dev.device, m, nullptr);
            continue;
        }
        bool overlap = false;   // (amd-fix: a chunk imported ahead that an import made since covers in part: the pools stay disjoint)
        for (auto o = imported.lower_bound(p.hi); o != imported.begin();) {
            --o;
            if (o == imp) continue;
            if (o->second.hi <= p.lo) {
                if (import_reach::beyond(live_reach, o->second.lo, p.lo)) break;   // (none further down reaches p.lo)
                continue;
            }
            overlap = true;
            break;
        }
        if (overlap) {
            st_prefetch_dropped++;
            destroy_import_buffer(p.buffer);
            vkFreeMemory(dev.device, p.memory, nullptr);
            pinned_sub(p.hi - p.lo);
            for (VkDeviceMemory m : p.pieces) vkFreeMemory(dev.device, m, nullptr);
            continue;
        }
        if (imp != imported.end()) retire_pool(imp);
        imported_add(p);
        trace_gpu(MKWVK_TRACE_IMPORT_MADE, p.lo, p.hi - p.lo, p.lo, rec_value_of());
        guest_pages_set(p.lo, p.hi, p.address);
    }
}

/// (amd-fix) An import on the replay thread stalled it 20-75 ms on an RX 9060 XT (the driver locks the chunk's pages, the
/// commit of fresh ones), a tiny uniform buffer's binding as long, ~40 times entering Kokiri: hitches. The chunks next to
/// one imported on demand, inside the game's pools, are imported ahead by the background thread; a lookup that needs one
/// still under way waits for it (less than importing it), and a chunk imported ahead and first bound sends for its own
/// neighbours. RX_VK_PREFETCH_CHUNKS: how many on each side (default 0: off, the background imports slowed the replay thread's own to 80-127 ms on AMD). (pools_mu held)
void prefetch_chunks(uint64_t lo, uint64_t hi, uint64_t chunk) {
    static const int n = getenv("RX_VK_PREFETCH_CHUNKS") ? std::max(0, atoi(getenv("RX_VK_PREFETCH_CHUNKS"))) : 0;
    if (n <= 0 || !chunk || !dev.external_memory_host || hi <= lo) return;
    auto in_game_pool = [](uint64_t a, uint64_t b) {
        auto g = std::lower_bound(guest_pools.begin(), guest_pools.end(), b, [](const GuestPool& p, uint64_t v) { return p.lo < v; });
        return g != guest_pools.begin() && std::prev(g)->hi > a;
    };
    auto imported_over = [](uint64_t a, uint64_t b) {
        for (auto o = imported.lower_bound(b); o != imported.begin();) {
            --o;
            if (o->second.hi > a) return true;
            if (import_reach::beyond(live_reach, o->second.lo, a)) break;
        }
        return false;
    };
    std::vector<std::pair<uint64_t, uint64_t>> want;
    for (int k = 0; k < n; k++) {
        const uint64_t up = hi + (uint64_t)k * chunk;
        if (up < UINT64_MAX - chunk) want.push_back({up, up + chunk});
        const uint64_t down = (uint64_t)(k + 1) * chunk;
        if (lo >= down) want.push_back({lo - down, lo - down + chunk});
    }
    std::lock_guard lk(bg_mu);
    for (const auto& [a, b] : want) {
        if (b > (1ull << 40) || !in_game_pool(a, b) || imported_over(a, b)) continue;
        if (bg_inflight.contains(a)) continue;
        if (bg_inflight.size() >= 16) break;
        bg_start();
        bg_inflight.emplace(a, b);
        bg_queue.push_back({a, b});
        st_prefetch_sent++;
    }
    bg_cv.notify_one();
}

/// (imports by 16 MB chunk (RX_VK_IMPORT_CHUNK_MB), not by pool: each import cost 5-45 ms in the driver, more as their
/// number grew, and the game makes ~13 pools a second; a chunk covers the pools after it at no cost)
uint64_t import_chunk() {
    static const uint64_t chunk = (uint64_t)(getenv("RX_VK_IMPORT_CHUNK_MB") ? std::max(0, atoi(getenv("RX_VK_IMPORT_CHUNK_MB"))) : 16) << 20;
    return chunk;
}
/// (hookshot) A game pool across a chunk's end had each chunk imported on its own, at the first binding in it, and a later
/// binding across the end imported the two again as one, on the replay thread: OoT's 16 MB pool at 0x1021745000 bound at
/// 0x1021ffff00+0x160 across 0x1022000000, 130-147 ms, the one hitch of a panning run in Kokiri. Up to this size an import
/// takes the chunks of the game pools across its ends too (RX_VK_IMPORT_SPAN_MB, default 64; 0: not)
uint64_t import_span() {
    static const uint64_t span = (uint64_t)(getenv("RX_VK_IMPORT_SPAN_MB") ? std::max(0, atoi(getenv("RX_VK_IMPORT_SPAN_MB"))) : 64) << 20;
    return span;
}
/// [lo, hi), chunk-aligned, grown over the game pools that run across its ends, while it stays within import_span (pools_mu held)
void span_game_pools(uint64_t& lo, uint64_t& hi, uint64_t chunk) {
    const uint64_t span = import_span();
    if (!chunk || hi - lo >= span) return;
    for (bool grew = true; grew;) {
        grew = false;
        for (const uint64_t e : {lo, hi}) {
            // (a pool across e that fits starts above e - span: the pools from there to e, as the host's may overlap)
            auto g = std::upper_bound(guest_pools.begin(), guest_pools.end(), e, [](uint64_t v, const GuestPool& p) { return v < p.lo; });
            while (g != guest_pools.begin()) {
                --g;
                if (g->lo + span <= e) break;
                if (g->lo >= e || g->hi <= e) continue;
                const uint64_t nlo = std::min(lo, g->lo / chunk * chunk), nhi = std::max(hi, (g->hi + chunk - 1) / chunk * chunk);
                if (nhi - nlo > span || (nlo == lo && nhi == hi)) continue;
                lo = nlo, hi = nhi, grew = true;
            }
        }
    }
}

void noaccess_import_note(uint64_t bound_lo, uint64_t bound_hi, uint64_t lo, uint64_t hi);   // (below)
void clip_noaccess(uint64_t& lo, uint64_t& hi, uint64_t blo, uint64_t bhi);                  // (below)
Pool* pool_lookup(uint64_t guest, uint64_t size) {
    if (guest_pools.empty()) return nullptr;
    bg_drain();
    auto it = std::upper_bound(guest_pools.begin(), guest_pools.end(), guest,
                               [](uint64_t a, const GuestPool& p) { return a < p.lo; });
    if (it == guest_pools.begin()) return nullptr;
    --it;
    if (guest < it->lo || guest >= it->hi || !size || size > it->hi - guest) return nullptr;
    const uint64_t chunk = import_chunk();
    const GuestPool range = chunk ? GuestPool{guest, guest + size} : *it;
    auto covering = [&]() {   // (the import holding the whole range: the last one starting at or below it, or one further down)
        for (auto c = imported.upper_bound(range.lo); c != imported.begin();) {
            --c;
            if (c->second.hi >= range.hi) return c;
            if (import_reach::beyond(live_reach, c->second.lo, range.hi)) break;   // (none further down reaches range.hi)
        }
        return imported.end();
    };
    auto imp = chunk ? covering() : imported.find(range.lo);
    if (chunk && range.hi > UINT64_MAX - (chunk - 1)) return nullptr;
    const uint64_t want_lo = chunk ? range.lo / chunk * chunk : range.lo;
    const uint64_t want_hi = chunk ? (range.hi + chunk - 1) / chunk * chunk : range.hi;
    if (chunk && imp == imported.end()) imp = imported.find(want_lo);   // (a smaller one there: made again, larger)
    if (imp == imported.end() || imp->second.hi < range.hi) {   // (under way in the background: waited for)
        bool waited = false;
        {
            std::unique_lock lk(bg_mu);
            auto under_way = [&] {   // (the pool's own import, or a chunk of the range imported ahead)
                for (const auto& [x, end] : bg_inflight)
                    if (x == range.lo || (chunk && x >= want_lo && x < want_hi)) return true;
                return false;
            };
            if (under_way()) {
                bg_done_cv.wait(lk, [&] { return !under_way(); });
                waited = true;
                st_bg_waits++;
            }
        }
        if (waited) {
            bg_drain();
            imp = chunk ? covering() : imported.find(range.lo);
            if (chunk && imp == imported.end()) imp = imported.find(want_lo);
        }
    }
    if (imp == imported.end() || imp->second.hi < range.hi || imp->second.lo > range.lo) {
        // (the new pool takes in every imported pool its range overlaps, and they are retired: the imported pools stay
        // disjoint. A range crossing a chunk's end made the chunk's pool again, larger, over the next chunk, whose own
        // pool stayed: two mirrors of the same memory. MKW's GPU culling wrote its instance data (a 2.4 MB storage
        // buffer) through one, the draws read it through the other, synced from guest memory before the submission's
        // write-back: the instances of a frame before or older, objects popping in and out, one-frame flashes.)
        uint64_t lo = 0, hi = 0;
        std::vector<uint64_t> overlapped;
        // (longshot 7daafa7a, #1553, 02db5963 and b2a33789; RX_VK_IMPORT_NEIGHBOUR=0: as before) plan answers whether a live
        // import was reached by the span's padding alone: it lies wholly outside what this binding needs. A larger span
        // anticipates later bindings; when only that padding reaches a live import, the neighbour is kept and the range
        // planned is the chunks this binding needs. A real crossing still merges the imports and inherits what the GPU
        // wrote into them. If the driver refuses the range first tried, the other one (narrow or spanned) is tried
        static const bool neighbour_on = !getenv("RX_VK_IMPORT_NEIGHBOUR") || atoi(getenv("RX_VK_IMPORT_NEIGHBOUR")) != 0;
        auto plan = [&](bool spanned) {   // (the range, the imported pools it takes in; spanned: span_game_pools's chunks too)
            bool touches_neighbour = false;
            lo = want_lo, hi = std::max(want_hi, imp != imported.end() ? imp->second.hi : 0);
            if (spanned && chunk) span_game_pools(lo, hi, chunk);
            if (chunk) clip_noaccess(lo, hi, range.lo, range.hi);   // (HOS_NOACCESS_RAM)
            // (RX_VK_POOL_MIRROR: no import, so no reason for the chunk's reach: the game's pool's part of it, no memory outside it.
            // A pool larger than a chunk keeps its chunks, cut to the pool)
            if (chunk && pool_mirror_on()) lo = std::max(lo, it->lo), hi = std::min(hi, it->hi);
            for (bool grew = true; grew;) {
                grew = false;
                overlapped.clear();
                auto it = imported.lower_bound(hi);   // (the pools starting below hi, the last ones first)
                while (it != imported.begin()) {
                    --it;
                    if (it->second.hi <= lo) {
                        if (import_reach::beyond(live_reach, it->second.lo, lo)) break;   // (none further down reaches lo)
                        continue;
                    }
                    if (neighbour_on && spanned && (it->second.hi <= want_lo || it->second.lo >= want_hi)) touches_neighbour = true;
                    overlapped.push_back(it->first);
                    if (it->second.lo < lo) lo = it->second.lo, grew = true;
                    if (it->second.hi > hi) hi = it->second.hi, grew = true;
                }
            }
            if (hi - lo > (1ull << 30)) {   // (no larger than 1 GB: then as before, the chunk's pool alone, overlaps logged)
                static int logged_big;
                if (logged_big++ < 8)
                    logf("vk: pool %#llx..%#llx would take in %zu pools, %llu MB: left overlapping", (unsigned long long)lo,
                         (unsigned long long)hi, overlapped.size(), (unsigned long long)((hi - lo) >> 20));
                lo = want_lo, hi = std::max(want_hi, imp != imported.end() ? imp->second.hi : 0);
                overlapped.clear();
                if (imp != imported.end()) overlapped.push_back(imp->first);
                touches_neighbour = false;
            }
            return touches_neighbour;
        };
        const bool prefer_narrow = plan(true);
        if (prefer_narrow) plan(false);
        const uint64_t first_lo = lo, first_hi = hi;
        Pool p;
        bool ok = false;
        for (int pass = 0; pass < 2 && !ok; pass++) {
            if (pass) {   // (an import that failed: the other range: without the span as before, or the spanned one when the narrow one failed)
                plan(prefer_narrow);
                if (lo == first_lo && hi == first_hi) break;
            }
            const auto t0 = std::chrono::steady_clock::now();
            if (pool_mirror_on()) {   // (a table entry with no import: its mirror is made at the binding, filled through staging)
                p = Pool{};
                p.lo = lo, p.hi = hi, p.never_imported = true;
                ok = true;
                st_pm_made++;
                break;
            }
            ok = import_pool(lo, hi, p);
            if (!ok && (import_result == VK_ERROR_INVALID_EXTERNAL_HANDLE || import_result == VK_ERROR_OUT_OF_HOST_MEMORY ||
                        import_result == VK_ERROR_OUT_OF_DEVICE_MEMORY) && retired_emergency_free(hi - lo)) {
                // (issues 131, 121: the driver's limit on what is imported: the idle retired imports go back at once and the import is
                // tried again, instead of the draws being left out. RX_VK_IMPORT_EMERGENCY=0: not)
                import_forget_failure(lo, hi);
                ok = import_pool(lo, hi, p);
                if (ok) st_emergency_ok++;
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            static double total_ms;
            static int n, logged;
            total_ms += ms, n++;
            if ((ms >= 2.0 && logged++ < 200) || n % 256 == 0)
                logf("vk: pool %#llx+%#llx imported in %.1f ms as %#llx..%#llx (%d imports, %.0f ms in all)",
                     (unsigned long long)range.lo, (unsigned long long)(range.hi - range.lo), ms, (unsigned long long)lo,
                     (unsigned long long)hi, n, total_ms);
        }
        if (!ok) {
            if (!import_cooling && failures++ < 16) {
                if (import_result != VK_SUCCESS)
                    logf("vk: pool %#llx+%#llx not imported (VkResult %d)", (unsigned long long)range.lo,
                         (unsigned long long)(range.hi - range.lo), (int)import_result);
                else
                    logf("vk: pool %#llx+%#llx not imported", (unsigned long long)range.lo,
                         (unsigned long long)(range.hi - range.lo));
            }
            return nullptr;
        }
        for (uint64_t k : overlapped) {   // (the pools it took in)
            auto o = imported.find(k);
            if (o != imported.end()) retire_pool(o);
        }
        imp = imported_add(p);
        trace_gpu(MKWVK_TRACE_IMPORT_MADE, p.lo, p.hi - p.lo, p.lo, rec_value_of());
        guest_pages_set(p.lo, p.hi, p.address);
        noaccess_import_note(range.lo, range.hi, p.lo, p.hi);
        if (chunk) prefetch_chunks(p.lo, p.hi, chunk);
        if (overlapped.size() > 1) {
            static int logged_merge;
            if (logged_merge++ < 16)
                logf("vk: pool %#llx..%#llx took in %zu pools", (unsigned long long)p.lo, (unsigned long long)p.hi,
                     overlapped.size());
        }
        static int logged;
        if (logged++ < 8 || imported.size() % 256 == 0) logf("vk: %zu pools imported", imported.size());
    }
    if (imp->second.prefetched) {   // (first bound: its neighbours ahead in turn)
        imp->second.prefetched = false;
        st_prefetch_used++;
        prefetch_chunks(imp->second.lo, imp->second.hi, chunk);
        static int64_t logged_at;
        if (st_prefetch_used / 16 != logged_at) {
            logged_at = st_prefetch_used / 16;
            logf("vk: chunks imported ahead: %lld sent, %lld bound, %lld dropped; %lld waits", (long long)st_prefetch_sent,
                 (long long)st_prefetch_used, (long long)st_prefetch_dropped, (long long)st_bg_waits);
        }
    }
    imp->second.range_lo = range.lo, imp->second.range_hi = range.hi;
    return last_pool = &imp->second;
}

// ---- the VRAM mirror (after totk-pc-recomp's vk_memory.c) ----
// An imported pool keeps vertices, indices, constants and storage buffers in system memory, so a discrete GPU reads
// them over PCIe on every draw (TOTK measured ~110 ms of GPU time a frame on a 3090 Ti). A pool bound as a buffer
// gets a device-local copy, made at the start of the next submission, and from then on its bindings use the copy at
// the same offsets:
// - CPU -> mirror: at a submission's first use of a mirror, the pages the CPU wrote since its last sync (the page
//   write generations) are copied in, in the recording's upload command buffer (submitted right before it).
// - GPU -> guest: what the submission's shaders and copies may write into a mirror is copied back into the imported
//   pool at the submission's end, so the CPU (and everything that reads guest memory) sees it.
// RX_VK_MIRROR=0: no mirrors; RX_VK_MIRROR_MB: their budget (default 3072).
bool mirror_on() {
    static const int on = [] {
        const char* e = getenv("RX_VK_MIRROR");
        const bool discrete = dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        // (LAPTOP1: and on an AMD integrated GPU without mesh shaders, in place of the present's wait: lowend_rule.h mirror_not_wait)
        const int v = e ? atoi(e) != 0 : discrete || lowend_mirror_not_wait();
        logf("vk: VRAM mirror of buffer pools %s%s", v ? "on" : "off",
             !e && !discrete && v ? " (an AMD integrated GPU without mesh shaders: in place of the present's wait)" : "");
        return v;
    }();
    return on != 0;
}

/// (hookshot, smoothness) A read binding in a chunk not imported yet: its import goes to the background thread and the binding is
/// served from a copy in the recording's stream, rather than the replay waiting for the import. Imports on the replay thread were
/// the main hitch left in play (54-61 a run of the verification walks, 5-380 ms each, 2026-11-09). True: an import of the range is
/// under way (sent now or before) and nothing covers it yet; false: the synchronous path as before (covered, outside the game's
/// pools, or next to an import that would have to grow). RX_VK_ASYNC_IMPORT=1 (opt-in: background imports slowed AMD before) (pools_mu held)
int64_t st_async_sent, st_async_copies;
bool import_in_background(uint64_t guest, uint64_t size) {
    if (guest_pools.empty() || !size || !dev.external_memory_host || pool_mirror_on()) return false;   // (RX_VK_POOL_MIRROR: no imports)
    bg_drain();
    auto it = std::upper_bound(guest_pools.begin(), guest_pools.end(), guest, [](uint64_t a, const GuestPool& p) { return a < p.lo; });
    if (it == guest_pools.begin()) return false;
    --it;
    if (guest < it->lo || guest >= it->hi || size > it->hi - guest) return false;
    const uint64_t chunk = import_chunk();
    if (!chunk || guest + size > UINT64_MAX - chunk) return false;
    for (auto c = imported.upper_bound(guest); c != imported.begin();) {   // (covered: by the last one at or below it, or further down)
        --c;
        if (c->second.hi >= guest + size) return false;
        if (import_reach::beyond(live_reach, c->second.lo, guest + size)) break;
    }
    const uint64_t lo = guest / chunk * chunk, hi = (guest + size + chunk - 1) / chunk * chunk;
    for (auto o = imported.lower_bound(hi); o != imported.begin();) {   // (an import there: the synchronous path grows it)
        --o;
        if (o->second.hi <= lo) {
            if (import_reach::beyond(live_reach, o->second.lo, lo)) break;
            continue;
        }
        return false;
    }
    std::lock_guard lk(bg_mu);
    for (const auto& [x, end] : bg_inflight)
        if (x >= lo && x < hi) return true;   // (under way)
    if (bg_inflight.size() >= 16) return false;
    bg_start();
    bg_inflight.emplace(lo, hi);
    bg_queue.push_back({lo, hi});
    bg_cv.notify_one();
    if (st_async_sent++ % 32 == 0)
        logf("vk: imports in the background: %lld sent, %lld bindings served from a copy meanwhile", (long long)st_async_sent,
             (long long)st_async_copies);
    return true;
}
} // namespace
uint64_t test_vram_bytes(uint64_t heap) {
    static const uint64_t cap = getenv("RX_VK_TEST_VRAM_MB") ? (uint64_t)std::max(0, atoi(getenv("RX_VK_TEST_VRAM_MB"))) << 20 : 0;
    // (HeyListen: RX_VK_VRAM_BUDGET_MB=<n>, vk_vma.cpp: a card whose driver allows n MB holds a fifth more)
    const uint64_t budget = forced_budget_bytes() ? forced_budget_bytes() + forced_budget_bytes() / 5 : 0;
    const uint64_t c = cap && budget ? std::min(cap, budget) : cap ? cap : budget;
    return c && heap > c ? c : heap;
}
uint64_t device_vram_bytes() {
    uint64_t vram = 0;
    for (uint32_t h = 0; h < dev.memory.memoryHeapCount; h++)
        if (dev.memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) vram = std::max(vram, (uint64_t)dev.memory.memoryHeaps[h].size);
    return test_vram_bytes(vram);
}
bool preset_caps_memory() {
    static const uint64_t nominal_gb[] = {0, 4, 4, 6, 8, 12, 16};   // (Custom, Lowest, Minimum, Low, Balanced, High, Ultra)
    if (opts.preset <= 0 || opts.preset > 6) return true;   // (Custom: what the file says)
    const uint64_t vram = device_vram_bytes();
    return !vram || vram <= ((nominal_gb[opts.preset] << 30) + (768ull << 20));
}
namespace {
uint64_t mirror_budget() {
    // (a quarter of the card, at most the 3 GB it was for all: on a 6 GB laptop those and the textures were past what the card has)
    static const uint64_t b = [] {
        if (const char* e = getenv("RX_VK_MIRROR_MB")) return (uint64_t)atoi(e) << 20;
        const uint64_t vram = device_vram_bytes();
        // (cards of 6 GB or less only: on 8 GB ones, a 3070 or a 4060, the game's memory read over PCIe instead left the GPU at a few
        // percent and the frame stuttering)
        if (vram && vram <= (4ull << 30) + (768ull << 20)) return 640ull << 20;
        if (vram && vram <= (6ull << 30) + (512ull << 20)) return std::min<uint64_t>(vram / 5, 640ull << 20);
        return vram ? std::min<uint64_t>(vram / 4, 3072ull << 20) : (uint64_t)(3072ull << 20);
    }();
    // (the Insert menu's quality preset sets one, 256 MB at Minimum (4GB): it was never read, and an 8 GB card kept ~2 GB of
    // mirrors with the 4GB preset on, 2026-11-08)
    // (only on a card the preset is for: preset_caps_memory)
    if (opts.mirror_mb > 0 && !getenv("RX_VK_MIRROR_MB") && preset_caps_memory()) return (uint64_t)opts.mirror_mb << 20;
    return b;
}
uint64_t mirror_bytes = 0, mirror_epoch = 0;
inline uint64_t rec_epoch() {
    if (!tl_rec_set) return mirror_epoch;
    if (rec_check_on() && tl_rec_epoch != mirror_epoch) st_rec_epoch_diff.fetch_add(1, std::memory_order_relaxed);
    return tl_rec_epoch;
}
bool mirror_upload = false;   // (a submission is being recorded: its upload command buffer takes the syncs)
std::vector<Pool*> mirror_wanted;
std::shared_ptr<MemSub> sub_cur = std::make_shared<MemSub>();   // (the submission being recorded: its lists, pools_mu)
/// The lists a recording thread adds to: a segment's worker its group's submission's, every other thread the current one. The check
/// counts the additions to a list that is not the current one (a recording beside the next submission's)
inline MemSub& lists() {
    if (rec_check_on()) {
        st_sub_list_adds.fetch_add(1, std::memory_order_relaxed);
        if (tl_sub && tl_sub != sub_cur.get()) st_sub_list_other.fetch_add(1, std::memory_order_relaxed);
    }
    return tl_sub ? *tl_sub : *sub_cur;
}
/// A pool brought up to date at (epoch, seg): the pair it had before is kept as the one before, so a recording of the submission before
/// still finds the pool synced for it once a later submission has synced it again (see pool_synced_for)
inline void pool_sync_note(Pool& p, uint64_t epoch, uint64_t seg) {
    if (p.synced_epoch != epoch) p.prev_epoch = p.synced_epoch, p.prev_seg = p.sync_seg;
    p.synced_epoch = epoch, p.sync_seg = seg;
}
/// Is the pool's mirror up to date for a recording of this epoch from segment `seg` on: synced by that submission at or before the
/// segment, or (a later submission synced it since) by the pair before. With no recording beside another the second never holds and the
/// answer is the one the pair gave: synced_epoch == epoch && sync_seg <= seg
inline bool pool_synced_for(const Pool& p, uint64_t epoch, uint64_t seg) {
    if (rec_check_on() && tl_rec_set) {
        st_sub_pool_checks.fetch_add(1, std::memory_order_relaxed);
        if (p.synced_epoch > epoch) st_sub_pool_newer.fetch_add(1, std::memory_order_relaxed);
        if (p.synced_epoch > epoch && p.prev_epoch > epoch) st_sub_pool_lost.fetch_add(1, std::memory_order_relaxed);   // (DECOUPLE: two pairs are kept)
    }
    if (p.synced_epoch == epoch) return p.sync_seg <= seg;
    return p.synced_epoch > epoch && p.prev_epoch == epoch && p.prev_seg <= seg;
}

// ---- (TICK-015) Write-backs left out: the game's pools the CPU does not read. Every range a submission's shaders write is
// copied from the mirror back to guest memory (69 MB a frame in Hyrule Field, 1.6 ms of GPU time), almost all of it into
// CPU_CACHED pools (NVN flags 0x24) the CPU never reads back: on the console a CPU read of GPU results in a cached pool needs
// nvnMemoryPoolInvalidateMappedRange first, and CPU_NO_ACCESS pools cannot be read at all. So a game pool's write-backs are
// left in the mirror once it has been written back for kLazyWarm submissions with neither an invalidate of it (the CPU reads
// it: memory_cpu_reads) nor a CPU write to it (a mirror sync's dirty page: a stale page from guest memory would go over the
// GPU's words). Either makes the pool eager for good. Not left out: CPU_UNCACHED pools (read without an invalidate), ranges
// outside any game pool, ranges where a live texture's storage lies (re-uploaded from guest memory). A mirror holding such
// writes is kept (not given back: the GPU would read stale guest memory). The counters (every 600 submissions) say how often
// a read or a write came after a range was left out (once each per pool at most: then eager). RX_VK_WB_EAGER=1: all, as before
struct NvnPool {
    uint64_t hi = 0;
    uint32_t flags = 0;
    uint64_t first_wb = 0;   // (mirror_epoch + 1 of its first write-back)
    uint64_t made_ns = 0;    // (host->now_ns() when the game made it)
    uint64_t fin_ns = 0;     // (DEGRADE5: host->now_ns() at the game's finalize of it, 0 while live)
    uint64_t fin_sub = 0;    // (DEGRADE5: submits_queued at that finalize: the submissions recorded before it are the ones below this count)
    bool dropped = false;    // (DEGRADE5: out of the capture's range list; the record stays for the flags' lookups)
    uint64_t dead_hits = 0;  // (DEGRADE5, RX_VK_CAP_DEAD_DIAG: buffer bindings that began in it after its finalize)
    uint64_t drop_ns = 0;    // (DEGRADE5: when it left the capture's list)
    uint32_t revived = 0;    // (DEGRADE5: how many times a binding brought it back)
    bool in_use = false;     // (DEGRADE5: a binding began in it after its finalize: never dropped)
    bool eager = false, skipped = false;
    uint8_t why = 0;   // (eager: 1 read by the CPU, 2 written by it)
};
std::mutex nvn_pools_mu;   // (after pools_mu when both)
std::map<uint64_t, NvnPool> nvn_pools;   // by guest lo
std::vector<std::pair<uint64_t, uint64_t>> nvn_fin_pending;   // (DEGRADE5: lo and fin_sub of the finalized records still in the list; nvn_pools_mu)
int64_t st_rec_finalized = 0, st_rec_dropped = 0;   // (nvn_pools_mu)
std::atomic<int64_t> st_dead_distinct{0};
// (DEGRADE5) the exact bounds of the records dropped from the capture's list, sorted (disjoint: a record is replaced by the pool made
// over it), for the buffer bindings' lock-free test: a binding that begins in one brings it back (nvn_record_revive). Each thread
// searches its own copy, taken again when dead_gen moved
std::mutex dead_mu;
std::vector<std::pair<uint64_t, uint64_t>> dead_rng;
std::atomic<uint64_t> dead_gen{1};
// (DEGRADE5) the records the capture's list takes (lo -> hi): every record, less the ones dropped. The list's rebuild walks this, not
// all the records (14,000 after twenty minutes of zone changes, a walk of the whole map at each of the ~100 rebuilds in 600 submits)
std::map<uint64_t, uint64_t> nvn_listed;   // (nvn_pools_mu)
int64_t st_rec_revived = 0, st_rec_inuse = 0;   // (nvn_pools_mu)
void dead_rebuild_locked() {   // (nvn_pools_mu held)
    std::vector<std::pair<uint64_t, uint64_t>> v;
    for (const auto& [lo, np] : nvn_pools)
        if (np.fin_ns && !np.in_use) v.push_back({lo, np.hi});   // (finalized and not seen bound since: watched, dropped or not)
    std::lock_guard lk(dead_mu);
    dead_rng.swap(v);
    dead_gen.fetch_add(1, std::memory_order_release);
}
size_t nvn_pool_count() { std::lock_guard lk(nvn_pools_mu); return nvn_pools.size(); }   // (DEGRADE4's diag line)
std::unordered_set<uint32_t> cpu_pages, skipped_pages;   // (guest pages the CPU writes, and the ones whose GPU writes were left out; nvn_pools_mu held)
constexpr uint64_t kLazyWarm = 600;
std::atomic<uint64_t> nvn_pools_gen{1};   // (bumped when a pool is made: lazy_cpu_page's cache)
int64_t st_lazy_bytes = 0, st_lazy_late = 0, st_lazy_cpu = 0, st_lazy_pools = 0;
std::atomic<int64_t> st_lazy_direct{0};
std::atomic<int64_t> st_direct_fast{0}, st_direct_fast_bytes{0};   // (TICK-019: guest-memory binds on the lock-free path, not in direct_by_pool)
int64_t st_kept_by[6];   // (bytes written back, by why: 0 no game pool, 1 read, 2 written by the CPU, 3 uncached, 4 warming, 5 texture)   // (bindings without the lock too)
bool wb_lazy_on() {
    static const bool v = !getenv("RX_VK_WB_EAGER") || getenv("RX_VK_WB_EAGER")[0] == '0';
    return v;
}
// (issue 50, RX_VK_WB_POOL_EAGER, on by default; =0 off) The comment above says a CPU write makes the whole game pool eager for
// good, but the code only wrote that page back: a pool whose GPU words are left out (a particle effect's state, issue 50's cut
// grass) and whose other pages the CPU writes later (a batch appended on each cut) had the CPU's page copied from guest memory
// over the GPU's words in the mirror, the effect's state back at its first values: debris drawn at the first cut's place,
// batches piling up. Now the first CPU write to a page of a game pool makes the pool eager, as the comment says.
// (issue 50, RX_VK_WB_SMALL_EAGER_KB, default 4096; 0 off) Leaving a pool's GPU writes in the mirror pays only for big pools (the
// 69 MB a frame of Hyrule Field). A small pool both sides write (the cut-grass debris' state in pools of 8 KB, a vegetation's
// culling counts) lost its GPU words the first time the CPU wrote a page of it: the sync copied the page from guest memory over
// them, the effect's state at its first values (leaves at the first cut's place), the counts at zero (every plant gone for a few
// frames after a cut). Pools under this size are written back always, as the console's cache does for the CPU.
uint64_t wb_small_eager_bytes() {
    static const uint64_t v = [] {
        const char* e = getenv("RX_VK_WB_SMALL_EAGER_KB");
        return (e ? (uint64_t)strtoull(e, nullptr, 10) : 4096ull) << 10;
    }();
    return v;
}
bool wb_pool_eager_on() {
    static const bool v = !getenv("RX_VK_WB_POOL_EAGER") || atoi(getenv("RX_VK_WB_POOL_EAGER")) != 0;
    return v;
}
NvnPool* nvn_pool_at(uint64_t g, uint64_t* lo) {   // (nvn_pools_mu held)
    auto it = nvn_pools.upper_bound(g);
    if (it == nvn_pools.begin()) return nullptr;
    --it;
    if (g >= it->second.hi) return nullptr;
    if (lo) *lo = it->first;
    return &it->second;
}
void nvn_pools_eager(uint64_t lo, uint64_t hi, bool cpu_write) {   // (nvn_pools_mu held)
    auto it = nvn_pools.upper_bound(lo);
    if (it != nvn_pools.begin()) --it;
    for (; it != nvn_pools.end() && it->first < hi; ++it) {
        NvnPool& np = it->second;
        if (np.hi <= lo || np.eager) continue;
        np.eager = true;
        np.why = cpu_write ? 2 : 1;
        if (np.skipped) (cpu_write ? st_lazy_cpu : st_lazy_late)++;
        for (uint64_t q = std::max(lo, it->first) >> kPageShift; q < (std::min(hi, np.hi) + 4095) >> kPageShift; q++)
            skipped_pages.erase((uint32_t)q);
        static int logged;
        if (logged++ < 40 || np.skipped)
            logf("vk: write-backs: pool %#llx (+%#llx, flags %#x) %s%s: written back from now on",
                 (unsigned long long)it->first, (unsigned long long)(np.hi - it->first), np.flags,
                 cpu_write ? "written by the CPU" : "read by the CPU (invalidate)",
                 np.skipped ? " AFTER its write-backs were left out" : "");
    }
}
// (HOS_NOACCESS_RAM) An import [lo, hi) made for a binding [blo, bhi) leaves out the game's CPU_NO_ACCESS pools the binding is not
// in: the 16 MB chunks (and the spans over pools across their ends) took in 173 MB of them around bindings of neighbouring pools on
// a castle walk, and the driver locks an import's pages into RAM (zero pages, as the game never writes there). Cut at the import
// alignment, never into the binding. A binding inside such a pool imports it as before. (pools_mu held)
void clip_noaccess(uint64_t& lo, uint64_t& hi, uint64_t blo, uint64_t bhi) {
    if (!noaccess_ram_on() || hi <= lo) return;
    const uint64_t a = align ? align : 4096;
    auto down = [a](uint64_t v) { return v / a * a; };
    auto up = [a](uint64_t v) { return (v + a - 1) / a * a; };
    std::lock_guard lk(nvn_pools_mu);
    auto it = nvn_pools.upper_bound(lo);
    if (it != nvn_pools.begin()) --it;
    for (; it != nvn_pools.end() && it->first < hi; ++it) {
        const uint64_t plo = it->first, phi = it->second.hi;
        if (!(it->second.flags & 0x1) || phi <= lo) continue;
        if (phi <= blo) lo = std::max(lo, std::min(up(phi), down(blo)));        // (below the binding)
        else if (plo >= bhi) hi = std::min(hi, std::max(down(plo), up(bhi)));   // (above it)
    }
}
// (RX_VK_LOG_NOACCESS_IMPORT=1, diagnostic: an import that takes in pages of CPU_NO_ACCESS pools, the driver locking them into
// RAM, and the binding that asked for it, with its pool's flags. pools_mu held)
void noaccess_import_note(uint64_t bound_lo, uint64_t bound_hi, uint64_t lo, uint64_t hi) {
    static const bool on = getenv("RX_VK_LOG_NOACCESS_IMPORT") != nullptr;
    if (!on) return;
    std::lock_guard lk(nvn_pools_mu);
    uint64_t na = 0;
    auto it = nvn_pools.upper_bound(lo);
    if (it != nvn_pools.begin()) --it;
    for (; it != nvn_pools.end() && it->first < hi; ++it)
        if ((it->second.flags & 1) && it->second.hi > lo) na += std::min(hi, it->second.hi) - std::max(lo, it->first);
    if (!na) return;
    const NvnPool* bp = nvn_pool_at(bound_lo, nullptr);
    static int64_t total;
    total += (int64_t)na;
    logf("vk: noaccess import: %#llx..%#llx (%llu MB) for a binding %#llx+%#llx in a pool of flags %#x: %llu MB of CPU_NO_ACCESS "
         "pools in it (%lld MB so far)", (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)((hi - lo) >> 20),
         (unsigned long long)bound_lo, (unsigned long long)(bound_hi - bound_lo), bp ? bp->flags : 0u, (unsigned long long)(na >> 20),
         (long long)(total >> 20));
}
// (a mirror sync copies a page the CPU wrote: that page is written back from now on; if its GPU writes were left out, the
// copy from guest memory goes over them (counted). pools_mu held)

void lazy_cpu_page(uint64_t page) {
    std::lock_guard lk(nvn_pools_mu);
    NvnPool* np = nvn_pool_at(page << kPageShift, nullptr);
    if (!np || np->eager) return;
    cpu_pages.insert((uint32_t)page);
    if (skipped_pages.erase((uint32_t)page)) {
        st_lazy_cpu++;
        static int logged;
        if (logged++ < 16)
            logf("vk: write-backs: page %#llx (pool flags %#x) written by the CPU after its GPU writes were left out: written back "
                 "from now on", (unsigned long long)(page << kPageShift), np->flags);
    }
    if (wb_pool_eager::cpu_write_makes_eager(np->eager, wb_pool_eager_on())) nvn_pools_eager(page << kPageShift, (page + 1) << kPageShift, true);   // (issue 50: the whole pool)
}
// (TICK-056, RX_VK_MSYNC_FAST) lazy_cpu_page for a mirror sync's dirty pages at once, in their order: the lock taken once, and the
// game pool looked up only when a page leaves the last one found (a sync's pages are in address order). The same sets result.
// A page already put in cpu_pages here is marked in a bitmap (by chunks of 64K pages) and skipped: cpu_pages never loses a page,
// and skipped_pages takes only pages cpu_pages does not hold (lazy_filter), so for such a page both calls below change nothing
// (the castle-move pre-sync's ~8,600 dirty pages a frame were each a hash insert and erase)
std::vector<std::unique_ptr<uint64_t[]>> cpu_page_bits;   // (nvn_pools_mu held)
void lazy_cpu_pages(const std::vector<uint32_t>& pages) {
    if (pages.empty()) return;
    std::lock_guard lk(nvn_pools_mu);
    if (cpu_page_bits.empty()) cpu_page_bits.resize((size_t)(kPages / 65536));
    uint64_t lo = 1, hi = 0;   // (the last pool found, or the gap between two: [lo, hi))
    NvnPool* np = nullptr;
    for (const uint32_t page : pages) {
        const uint64_t g = (uint64_t)page << kPageShift;
        if (!(g >= lo && g < hi)) {
            np = nvn_pool_at(g, &lo);
            if (np) {
                hi = np->hi;
            } else {   // (no pool here: none up to the next one's start)
                const auto nx = nvn_pools.upper_bound(g);
                lo = g, hi = nx == nvn_pools.end() ? UINT64_MAX : nx->first;
            }
        }
        if (!np || np->eager) continue;
        std::unique_ptr<uint64_t[]>& bits = cpu_page_bits[page >> 16];
        if (!bits) bits.reset(new uint64_t[65536 / 64]());   // (zeroed)
        uint64_t& word = bits[(page & 65535) >> 6];
        const uint64_t bit = 1ull << (page & 63);
        if (word & bit) continue;   // (in cpu_pages already, and so not in skipped_pages)
        word |= bit;
        cpu_pages.insert(page);
        if (skipped_pages.erase(page)) {
            st_lazy_cpu++;
            static int logged;
            if (logged++ < 16)
                logf("vk: write-backs: page %#llx (pool flags %#x) written by the CPU after its GPU writes were left out: written back "
                     "from now on", (unsigned long long)g, np->flags);
        }
        if (wb_pool_eager::cpu_write_makes_eager(np->eager, wb_pool_eager_on())) nvn_pools_eager(g, g + 4096, true);   // (issue 50: the whole pool; np->eager now: its next pages skip)
    }
}
// (the runs of p to copy back: the parts left out removed)
void lazy_filter(Pool& p, std::vector<VkBufferCopy>& runs) {
    std::lock_guard lk(nvn_pools_mu);
    if (nvn_pools.empty()) return;
    std::vector<VkBufferCopy> out;
    for (const VkBufferCopy& r : runs) {
        uint64_t g = p.lo + r.srcOffset;
        const uint64_t end = g + r.size;
        while (g < end) {
            uint64_t lo = 0;
            NvnPool* np = nvn_pool_at(g, &lo);
            uint64_t seg_end;
            bool keep = true;
            int why = 0;
            if (!np) {
                auto nx = nvn_pools.upper_bound(g);
                seg_end = nx == nvn_pools.end() ? end : std::min(end, nx->first);
            } else {
                why = np->eager ? np->why : 3;
                seg_end = std::min(end, np->hi);
                // (CPU_NO_ACCESS 0x1 or CPU_CACHED 0x4, not CPU_UNCACHED 0x2)
                const bool may_defer = (np->flags & (0x1u | 0x4u)) &&
                                      !(np->flags & 0x2u) && wb_pool_eager::may_defer_size(np->hi - lo, wb_small_eager_bytes());   // (issue 50: not a small pool)
                if (!np->eager && may_defer) {
                    if (!np->first_wb) np->first_wb = rec_epoch() + 1;
                    why = rec_epoch() + 1 - np->first_wb < kLazyWarm ? 4 : 5;
                    if (why == 5 && !replay_tex_storage_in(g, seg_end - g)) {
                        // (page by page: the pages the CPU writes are written back)
                        const uint64_t pg_end = std::min(seg_end, ((g >> kPageShift) + 1) << kPageShift);
                        if (cpu_pages.count((uint32_t)(g >> kPageShift))) {
                            why = 2, seg_end = pg_end;
                        } else {
                            uint64_t e = pg_end;
                            while (e < seg_end && !cpu_pages.count((uint32_t)(e >> kPageShift))) e = std::min(seg_end, e + 4096);
                            seg_end = e;
                            keep = false;
                            if (!np->skipped) st_lazy_pools++;
                            np->skipped = true;
                            for (uint64_t q = g >> kPageShift; q <= (seg_end - 1) >> kPageShift; q++) skipped_pages.insert((uint32_t)q);
                        }
                    }
                }
            }
            if (keep) {
                st_kept_by[why] += (int64_t)(seg_end - g);
                const uint64_t a = g - p.lo;
                if (!out.empty() && out.back().srcOffset + out.back().size == a) out.back().size += seg_end - g;
                else out.push_back({a, a, seg_end - g});
            } else {
                st_lazy_bytes += (int64_t)(seg_end - g);
                p.lazy_held = true;
            }
            g = seg_end;
        }
    }
    runs.swap(out);
}
// ---- (WBL1; ProjectReLink's RX_VK_WB_LAZY, by pixl27, GPL-3.0-or-later; adapted) the write-back put off to the frame's end ----
// Not TICK-015 above (wb_lazy_on: whole game pools the CPU does not read, left out for good): this works by page, in the pools
// TICK-015 writes back. Each submission compares, at its end, every range it bound for writing with the pool's shadow and writes
// what differs back to guest memory (the write-back's diff, below). In OoT one 144 MB pool has 6-15 MB of such ranges bound for
// writing by most of a frame's submissions: ~58 MB compared a frame, written into the pool the CPU writes about ten pages of a
// frame (so TICK-015's pool rule has made it eager: castle-move 5.2 of 7.9 MB a submit are "pools the CPU writes"). Over a PCIe
// link that moves 6.6 GB/s out of the GPU (an RTX 3050 on 3.0 x8) that is 8-9 ms of bus a frame. Here the whole pages inside a
// big run that the shadow knows, that no one has read back (rb_pages), that the CPU has not written for a while and that hold no
// texture's storage are only noted (wbl_pending): their words stay in the mirror, which is where the GPU reads them. They are
// written back a share a frame, in the present's own recording (memory_wb_flush_queue, vk_replay.cpp do_present), by the same pass.
// Before that:
//  - a mirror sync that finds such a page written by the CPU runs the pass for it first, ahead of its copy from guest memory
//    (wbl_sync_flush): the GPU's words reach guest memory, the CPU's stay, and the copy brings both into the mirror. The page is
//    then one the CPU and the GPU share (wbl_mixed) and is written back at once from then on;
//  - the CPU's first read of such a page (an invalidate: memory_note_readback) writes it back at the submission's end and it is
//    written back at once from then on (WBL1: ProjectReLink leaves that first read to chance, its guard counted none);
//  - a pool whose shadow goes (retired, VRAM short, its mirror given back) has its pages copied whole at the next write-back
//    (wbl_orphans), except the ones the CPU wrote since; a mirror with pages put off is not given back while they wait.
// Guest memory then holds those pages' GPU words up to RX_VK_WB_LAZY_FRAMES frames late: what the CPU reads of them without
// saying so lags by that much (RX_VK_WB_GUARD=1 counts those reads and writes).
// ON: by itself where the measured GPU-to-system link speed is under RX_VK_SLOW_LINK_GBPS (link_probe, default 9 GB/s);
// RX_VK_WB_LAZY=1 forces it on, =0 off. Needs the write-back's diff (RX_VK_WB_DIFF, on by default).
bool wbl_on() {
    static const char* const env = getenv("RX_VK_WB_LAZY");
    static const double line = wb_defer::line(getenv("RX_VK_SLOW_LINK_GBPS"));
    const bool v = wb_defer::on(env, link_d2h_gbps, line);
    static int told = -1;
    if (told != (int)v) {
        told = v;
        logf("vk: write-back put off to the frame's end (RX_VK_WB_LAZY): %s (%s; link %.1f GB/s from VRAM, line %.1f)", v ? "on" : "off",
             env && *env ? "forced by RX_VK_WB_LAZY" : "by the measured link", link_d2h_gbps, line);
    }
    return v;
}
std::vector<Pool*> wbl_pending_pools;   // (pools with pages put off; a pool may be in it twice: wbl_pending_n says)
bool wbl_no_defer = false;              // (this submission's write-backs are the frame's flush: nothing is put off)
struct WbOrphan {
    Pool* p;
    VkBuffer mirror, guest;   // (as the pool had them: the mirror may be given back with the pool's shadow)
    uint64_t lo, hi;          // (offsets in the pool)
};
std::vector<WbOrphan> wbl_orphans;
constexpr uint64_t kWblHold = ~0ull >> 1;   // (a dead mirror's value while its orphans wait for the recording that copies them)
int64_t st_wbl_put_off, st_wbl_flushed, st_wbl_at_sync, st_wbl_orphaned, st_wbl_no_table, st_wbl_cpu_recent, st_wbl_at_read,
    st_wbl_orphan_skipped, st_wbl_frames;
int64_t st_wbl_orphan_runs = 0;
uint64_t wbl_period() {   // (RX_VK_WB_LAZY_FRAMES=<n>: a page put off is written back within n presents; see memory_wb_pending)
    static const uint64_t v = wb_defer::period(getenv("RX_VK_WB_LAZY_FRAMES"));
    return v;
}
uint32_t wbl_frame_now = 1;   // (presents so far: memory_wb_pending)
uint32_t wbl_quiet_frames() {   // (RX_VK_WB_LAZY_QUIET=<frames>: a page the CPU wrote that recently is not put off)
    static const uint32_t v = (uint32_t)wb_defer::quiet(getenv("RX_VK_WB_LAZY_QUIET"));
    return v;
}
bool wbl_flush_own() {   // (RX_VK_WB_LAZY_OWN=1: see memory_wb_flush_own)
    static const bool on = getenv("RX_VK_WB_LAZY_OWN") && atoi(getenv("RX_VK_WB_LAZY_OWN")) != 0;
    return on;
}
// ---- (ProjectReLink, a diagnostic for RX_VK_WB_LAZY) RX_VK_WB_GUARD=1: who touches a page put off before its write-back ----
// A page put off is made PAGE_NOACCESS in the game's address space (the GPU's import has its own view of the pages) until it
// is written back or no longer put off. The first touch of it faults: counted as a read or a write, with the code that did it,
// and the page is given back until it is put off again. A READ is the case the write-back put off gets wrong: the CPU saw
// guest memory without the GPU's words. Not for playing: a system call handed such a page fails instead of faulting.
// WBL1: the guard is also the mechanism (RX_VK_WB_LAZY_PROTECT, on with RX_VK_WB_LAZY; =0 off): a read of a page put off that nothing
// announced (no invalidate: OoT's f_812f0fc0 reads GPU results of the 144 MB pools, ProjectReLink's guard found none in its scenes, the
// 3050's Hyrule Field found 262 pages) faults, the page is given back at once and queued (wbl_fault_pages); the next recording's end
// writes it back and never puts it off again (wbl_note_read). That first read sees the page as guest memory has it, once a page; every
// later one the GPU's words. RX_VK_WB_GUARD=1 adds the log lines (the first reads and who made them)
bool wbl_guard_diag() {
    static const bool on = getenv("RX_VK_WB_GUARD") && atoi(getenv("RX_VK_WB_GUARD")) != 0;
    return on;
}
bool wbl_guard_on() {
#ifdef _WIN32
    static const bool protect = !getenv("RX_VK_WB_LAZY_PROTECT") || atoi(getenv("RX_VK_WB_LAZY_PROTECT")) != 0;
    return (protect || wbl_guard_diag()) && wbl_on();
#else
    return false;
#endif
}
#ifdef _WIN32
struct WbGuardPool {
    std::atomic<uint64_t> lo{0}, hi{0};
    std::atomic<std::atomic<uint64_t>*> bits{nullptr};   // (a bit a page: armed)
};
WbGuardPool wbl_guard_pools[32];   // (never taken out: the handler reads it without a lock)
std::atomic<int> wbl_guard_n{0};
std::atomic<uint8_t*> wbl_guard_base{nullptr};
std::atomic<int64_t> st_wbg_reads{0}, st_wbg_writes{0}, st_wbg_armed{0};
std::mutex wbl_guard_mu;   // (the tallies by code address, and the pages read)
std::vector<uint64_t> wbl_fault_pages;   // (guest pages a game thread read while they were put off; wbl_guard_mu)
std::map<uint64_t, int64_t> wbl_guard_read_pcs, wbl_guard_write_pcs;
std::string wbl_guard_where(uint64_t pc) {   // (a code address as module+offset)
    HMODULE m = nullptr;
    char path[MAX_PATH] = "?", out[96];
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)pc, &m) && m)
        GetModuleFileNameA(m, path, sizeof path);
    const char* name = strrchr(path, '\\');
    snprintf(out, sizeof out, "%s+%#llx", name ? name + 1 : path, (unsigned long long)(pc - (uint64_t)(uintptr_t)m));
    return out;
}
LONG CALLBACK wbl_guard_handler(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t a = (uintptr_t)r->ExceptionInformation[1], base = (uintptr_t)wbl_guard_base.load(std::memory_order_acquire);
    if (!base || a < base) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t g = a - base;
    void* const host_page = (void*)(a & ~(uintptr_t)4095);
    bool inside = false;
    const int n = wbl_guard_n.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++) {
        WbGuardPool& gp = wbl_guard_pools[i];
        const uint64_t lo = gp.lo.load(std::memory_order_relaxed);
        if (g < lo || g >= gp.hi.load(std::memory_order_relaxed)) continue;
        inside = true;
        std::atomic<uint64_t>* bits = gp.bits.load(std::memory_order_acquire);
        const uint64_t pg = (g - lo) >> kPageShift, bit = 1ull << (pg & 63);
        if (!(bits[pg >> 6].load(std::memory_order_acquire) & bit)) continue;
        DWORD old;
        VirtualProtect(host_page, 4096, PAGE_READWRITE, &old);   // (before the bit goes: no access means the bit is set)
        if (bits[pg >> 6].fetch_and(~bit, std::memory_order_acq_rel) & bit) {
            const bool write = r->ExceptionInformation[0] == 1;
            const uint64_t pc = (uint64_t)(uintptr_t)r->ExceptionAddress;
            const int64_t k = (write ? st_wbg_writes : st_wbg_reads).fetch_add(1) + 1;
            {
                std::lock_guard lk(wbl_guard_mu);
                (write ? wbl_guard_write_pcs : wbl_guard_read_pcs)[pc]++;
                if (!write && wbl_fault_pages.size() < (1u << 20)) wbl_fault_pages.push_back(g >> kPageShift);
            }
            if (!write && k <= 24 && wbl_guard_diag())
                logf("vk: write-back guard: READ of a page put off, guest %#llx (pool %#llx), by %s", (unsigned long long)g,
                     (unsigned long long)lo, wbl_guard_where(pc).c_str());
            // (WBL1) whatever thread read it: the region's pending pages are settled before the read goes on (the pages are accessible
            // now, and the settle takes none of the locks it would have to wait for: if one is busy the read sees guest memory as it is)
            static const bool settle = !getenv("RX_VK_WB_LAZY_SETTLE") || atoi(getenv("RX_VK_WB_LAZY_SETTLE")) != 0;
            static thread_local bool inside = false;
            if (!write && settle && !inside) {
                static const uint64_t region = wb_defer::region_bytes(getenv("RX_VK_WB_LAZY_REGION_KB"));
                inside = true;
                memory_wbl_settle_try(wb_defer::region_base(g, region), region);
                inside = false;
            }
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (inside) {   // (given back by another thread between the fault and here)
        MEMORY_BASIC_INFORMATION mi;
        if (VirtualQuery(host_page, &mi, sizeof mi) && mi.Protect == PAGE_READWRITE) return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
WbGuardPool* wbl_guard_pool(const Pool& p, bool make) {   // (pools_mu held)
    const int n = wbl_guard_n.load(std::memory_order_relaxed);
    for (int i = 0; i < n; i++)
        if (wbl_guard_pools[i].lo.load(std::memory_order_relaxed) == p.lo && wbl_guard_pools[i].hi.load(std::memory_order_relaxed) == p.hi)
            return &wbl_guard_pools[i];
    if (!make || n >= (int)(sizeof wbl_guard_pools / sizeof wbl_guard_pools[0])) return nullptr;
    if (!n) {
        wbl_guard_base.store((uint8_t*)host->guest_base(), std::memory_order_release);
        AddVectoredExceptionHandler(1, wbl_guard_handler);
        logf("vk: write-back guard on (RX_VK_WB_GUARD): pages put off are no-access until written back");
    }
    const size_t words = (size_t)((((p.hi - p.lo) + 4095) >> kPageShift) + 63) / 64;
    WbGuardPool& gp = wbl_guard_pools[n];
    gp.bits.store(new std::atomic<uint64_t>[words](), std::memory_order_release);
    gp.lo.store(p.lo, std::memory_order_relaxed);
    gp.hi.store(p.hi, std::memory_order_relaxed);
    wbl_guard_n.store(n + 1, std::memory_order_release);
    return &gp;
}
/// (pools_mu held) the pages [first, last) of p, just put off: no access from now on
void wbl_guard_arm(Pool& p, uint64_t first, uint64_t last) {
    {   // (HOS_GUEST_LARGE: large pages cannot be reprotected by 4 KB; as a refused VirtualProtect below: the pages are not guarded)
        static const auto overlap = (int (*)(uint64_t, uint64_t))(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_gl_overlap");
        if (overlap && last > first && overlap(p.lo + (first << kPageShift), p.lo + (last << kPageShift))) return;
    }
    WbGuardPool* gp = last > first ? wbl_guard_pool(p, true) : nullptr;
    if (!gp) return;
    std::atomic<uint64_t>* bits = gp->bits.load(std::memory_order_relaxed);
    for (uint64_t pg = first; pg < last; pg++) bits[pg >> 6].fetch_or(1ull << (pg & 63), std::memory_order_acq_rel);
    DWORD old;
    if (!VirtualProtect(wbl_guard_base.load() + p.lo + (first << kPageShift), (size_t)((last - first) << kPageShift), PAGE_NOACCESS, &old)) {
        static int logged;
        if (logged++ < 4) logf("vk: write-back guard: VirtualProtect failed (%lu)", GetLastError());
        for (uint64_t pg = first; pg < last; pg++) bits[pg >> 6].fetch_and(~(1ull << (pg & 63)), std::memory_order_acq_rel);
        return;
    }
    st_wbg_armed += (int64_t)(last - first);
}
/// (pools_mu held) the pages of [lo, hi) (offsets in p) are no longer put off: given back
void wbl_guard_disarm(Pool& p, uint64_t lo, uint64_t hi) {
    WbGuardPool* gp = hi > lo ? wbl_guard_pool(p, false) : nullptr;
    if (!gp) return;
    std::atomic<uint64_t>* bits = gp->bits.load(std::memory_order_relaxed);
    const uint64_t first = lo >> kPageShift, last = (hi + 4095) >> kPageShift;
    bool any = false;
    for (uint64_t pg = first; pg < last && !any; pg++) any = bits[pg >> 6].load(std::memory_order_relaxed) >> (pg & 63) & 1;
    if (!any) return;
    DWORD old;
    VirtualProtect(wbl_guard_base.load() + p.lo + (first << kPageShift), (size_t)((last - first) << kPageShift), PAGE_READWRITE, &old);
    for (uint64_t pg = first; pg < last; pg++) bits[pg >> 6].fetch_and(~(1ull << (pg & 63)), std::memory_order_acq_rel);
}
void wbl_guard_report(int64_t frames) {
    std::lock_guard lk(wbl_guard_mu);
    auto top = [](std::map<uint64_t, int64_t>& m) {
        std::vector<std::pair<int64_t, uint64_t>> v;
        for (const auto& [pc, k] : m) v.push_back({k, pc});
        std::sort(v.rbegin(), v.rend());
        std::string s;
        char w[32];
        for (size_t i = 0; i < v.size() && i < 8; i++) {
            snprintf(w, sizeof w, ": %lld;", (long long)v[i].first);
            s += " " + wbl_guard_where(v[i].second) + w;
        }
        m.clear();
        return s;
    };
    logf("vk: write-back guard (%lld frames): %lld pages armed, %lld first touched by a READ, %lld by a write", (long long)frames,
         (long long)st_wbg_armed.exchange(0), (long long)st_wbg_reads.exchange(0), (long long)st_wbg_writes.exchange(0));
    const std::string rd = top(wbl_guard_read_pcs), wr = top(wbl_guard_write_pcs);
    if (!rd.empty()) logf("vk:   reads by:%s", rd.c_str());
    if (!wr.empty()) logf("vk:   writes by:%s", wr.c_str());
}
#else
void wbl_guard_arm(Pool&, uint64_t, uint64_t) {}
void wbl_guard_disarm(Pool&, uint64_t, uint64_t) {}
void wbl_guard_report(int64_t) {}
#endif
/// (pools_mu held) the pool's tables of pages, made the first time one of its runs could be put off. Every page starts as
/// written by the CPU just now: nothing of the pool is put off before its syncs have had wbl_quiet_frames to show which
/// pages the CPU writes (see wbl_put_off)
void wbl_tables(Pool& p) {
    const uint64_t pool_pages = ((p.hi - p.lo) + 4095) >> kPageShift;
    if (p.wbl_pending.size() >= (pool_pages + 63) / 64 && p.wbl_cpu_frame.size() >= pool_pages) return;
    p.wbl_pending.resize((size_t)(pool_pages + 63) / 64, 0);
    p.wbl_mixed.resize((size_t)(pool_pages + 63) / 64, 0);
    p.wbl_flushing.resize((size_t)(pool_pages + 63) / 64, 0);
    p.wbl_gen.resize((size_t)pool_pages, 0);
    p.wbl_cpu_frame.resize((size_t)pool_pages, wbl_frame_now);
    p.wbl_seen.resize((size_t)pool_pages, 0);
    p.wbl_streak.resize((size_t)pool_pages, 0);
}
std::vector<Pool*> wbl_flushing_pools;   // (pools with pages in this recording's flush)
/// (pools_mu held) the pool's pages put off, as runs of offsets, and none put off any more. period > 1: only those of the
/// 64-page words whose index is phase modulo period (the flush spread over that many frames). mark: those pages are noted as
/// in this recording's flush (wbl_flushing)
void wbl_pending_take(Pool& p, std::vector<std::pair<uint64_t, uint64_t>>& out, uint64_t period = 1, uint64_t phase = 0,
                      bool mark = false) {
    if (!p.wbl_pending_n) return;
    const uint64_t pool_n = p.hi - p.lo;
    const size_t out0 = out.size();
    struct Disarm {   // (RX_VK_WB_GUARD: its runs are given back when this returns)
        Pool& p;
        std::vector<std::pair<uint64_t, uint64_t>>& out;
        size_t from;
        ~Disarm() {
            if (wbl_guard_on())
                for (size_t i = from; i < out.size(); i++) wbl_guard_disarm(p, out[i].first, out[i].second);
        }
    } disarm{p, out, out0};
    uint64_t run_lo = 0, run_hi = 0;
    uint32_t taken = 0;
    for (size_t w = 0; w < p.wbl_pending.size(); w++) {
        uint64_t bits = p.wbl_pending[w];
        if (!bits || !wb_defer::word_in_share(w, period, phase)) continue;
        p.wbl_pending[w] = 0;
        taken += (uint32_t)__builtin_popcountll(bits);
        if (mark && w < p.wbl_flushing.size()) {
            if (!p.wbl_flushing[w]) {
                if (p.wbl_flush_words.empty()) wbl_flushing_pools.push_back(&p);
                p.wbl_flush_words.push_back((uint32_t)w);
            }
            p.wbl_flushing[w] |= bits;
        }
        for (; bits; bits &= bits - 1) {
            const uint64_t pg = (uint64_t)w * 64 + (uint64_t)__builtin_ctzll(bits);
            const uint64_t a = pg << kPageShift, b = std::min<uint64_t>(a + 4096, pool_n);
            if (a >= pool_n) continue;
            if (run_hi && run_hi == a) {
                run_hi = b;
            } else {
                if (run_hi) out.push_back({run_lo, run_hi});
                run_lo = a, run_hi = b;
            }
        }
    }
    if (run_hi) out.push_back({run_lo, run_hi});
    p.wbl_pending_n = period > 1 ? p.wbl_pending_n - std::min(taken, p.wbl_pending_n) : 0;
}
/// (pools_mu held; a recording's end) the pages a thread read while they were put off: written back, never put off again
void wbl_note_read(uint64_t guest, uint64_t size);
void wbl_faults_drain() {
#ifdef _WIN32
    static thread_local std::vector<uint64_t> got;
    got.clear();
    {
        std::lock_guard lk(wbl_guard_mu);
        if (wbl_fault_pages.empty()) return;
        got.swap(wbl_fault_pages);
    }
    static const uint64_t region = wb_defer::region_bytes(getenv("RX_VK_WB_LAZY_REGION_KB"));
    uint64_t last = ~0ull;
    std::sort(got.begin(), got.end());
    for (const uint64_t pg : got) {   // (the region around each page, once)
        const uint64_t base = wb_defer::region_base(pg << kPageShift, region);
        if (base == last) continue;
        last = base;
        wbl_note_read(base, region);
    }
#endif
}
/// (pools_mu held) The pool's pages put off go to wbl_orphans, to be copied whole into guest memory at the next recording's end, and
/// its tables go: its shadow is going (retired, VRAM short, the mirror given back), and with it the diff the flush would run. A page
/// the CPU has written since it was put off stays as the CPU has it
void wbl_orphan_pool(Pool& p) {
    if (p.wbl_pending_n && p.mirror && p.buffer) {
        static thread_local std::vector<std::pair<uint64_t, uint64_t>> runs;
        runs.clear();
        wbl_pending_take(p, runs);
        const uint64_t page0 = p.lo >> kPageShift;
        for (const auto& [lo, hi] : runs) {
            for (uint64_t a = lo; a < hi;) {
                const uint64_t pg = a >> kPageShift, e = std::min(hi, (pg + 1) << kPageShift);
                if (pg < p.wbl_gen.size() && page_gen(page0 + pg) != p.wbl_gen[pg]) {
                    st_wbl_orphan_skipped++;
                } else if (!wbl_orphans.empty() && wbl_orphans.back().p == &p && wbl_orphans.back().mirror == p.mirror &&
                           wbl_orphans.back().hi == a) {
                    wbl_orphans.back().hi = e;
                } else {
                    wbl_orphans.push_back({&p, p.mirror, p.buffer, a, e});
                    st_wbl_orphan_runs++;
                }
                a = e;
            }
        }
        st_wbl_orphaned += (int64_t)runs.size();
    }
    p.wbl_pending_n = 0;
    std::erase(wbl_pending_pools, &p);   // (a retired pool is destroyed later: not left in these lists)
    std::erase(wbl_flushing_pools, &p);
    p.wbl_pending.clear(), p.wbl_mixed.clear(), p.wbl_gen.clear(), p.wbl_cpu_frame.clear(), p.wbl_flushing.clear(), p.wbl_flush_words.clear();
    p.wbl_seen.clear(), p.wbl_streak.clear();
}
// (2026-11-13) What the release of a mirror holding left-out write-backs does with one left-out page (TICK-023): copy the mirror's
// bytes back into guest memory only while they are still the newest bytes of a live pool's page.
enum { kRelCopy, kRelDead, kRelWritten, kRelCpuPage, kRelTexture, kRelNoStage, kRelKinds };
int64_t st_release_by[kRelKinds];   // (pages, by verdict at the release; nvn_pools_mu held)
int64_t st_apply_by[kRelKinds];     // (page pieces, by verdict at the copy into guest memory; pools_mu held)
/// (2026-11-14) a release's staged bytes: the host buffer the GPU copies the mirror's left-out pages into, and where each
/// piece (one page at most) goes in guest memory; written there by the CPU once the submission value is done (lazy_apply)
struct LazyStage {
    struct Piece { uint64_t guest, off; uint32_t n; };
    uint64_t value = 0;
    uint32_t synced = 0;   // (the mirror's synced_gen: a page written since is newer in guest memory)
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    std::vector<Piece> pieces;
};
std::vector<LazyStage> lazy_stages;   // (pools_mu held)
int64_t st_lazy_staged = 0;
/// the last check of a staged page before the CPU writes it (the host then checks its pool is live and the page not written
/// since the last collection, under the lock pool Finalize takes: hos_gpu_write_live): gen and synced as at the release;
/// cpu_page: a mirror sync saw the CPU write it since
int lazy_apply_verdict(uint32_t gen, uint32_t synced, bool cpu_page) {
    if (gen > synced) return kRelWritten;
    if (cpu_page) return kRelCpuPage;
    return kRelCopy;
}
/// the host's answer for a page it was asked to write (hos_gpu_write_live: 1 written, 2 written by the CPU since, else no live
/// pool), as a verdict; no host function: nothing is written
int lazy_host_verdict(int host_result) {
    return host_result == 1 ? kRelCopy : host_result == 2 ? kRelWritten : kRelDead;
}
/// [lo, hi) inside one of the game's live pools (pools: by lo, disjoint, as memory_sync builds them from the host's list)
bool in_live_pool(const std::vector<GuestPool>& pools, uint64_t lo, uint64_t hi) {
    auto it = std::upper_bound(pools.begin(), pools.end(), lo, [](uint64_t a, const GuestPool& p) { return a < p.lo; });
    if (it == pools.begin()) return false;
    --it;
    return lo >= it->lo && hi <= it->hi;
}
/// live: the page's pool record is a pool the game still has (not finalized: its memory may be the game's heap again);
/// gen: the page's write generation, synced: its mirror's (a newer one is a write since the mirror's last sync: guest
/// memory is newer than the GPU's bytes); cpu_page: a mirror sync saw the CPU write it; texture: a live texture's storage
int lazy_release_verdict(bool live, uint32_t gen, uint32_t synced, bool cpu_page, bool texture) {
    if (!live) return kRelDead;
    if (gen > synced) return kRelWritten;
    if (cpu_page) return kRelCpuPage;
    if (texture) return kRelTexture;
    return kRelCopy;
}
// (hookshot, 11-07) The counter reports the replay writes into guest memory on the CPU (vk_replay.cpp NOP_REPORT_COUNTER), by
// guest address: a mirrored pool's write-back copied the GPU's mirror over them at the end of the submission, the mirror's
// stale words over the replay's newer ones, and the next render condition read those: a lighting pass left out, the whole lit
// scene black for a frame (the one-frame dark flashes, every 15-30 frames; 17 in 40 s of Kokiri, 0 with mirrors off). They are
// left out of the write-back now. RX_VK_WB_REPORTS=1: written back with the rest, as before
std::mutex cpu_words_mu;
// (two sorted sets with no word in both, and the words noted since the last merge: those go into the recent set, which
// goes into the big one only once it is an eighth of its size. A std::set took a node a word and freed 65536 of them at
// once when it filled, ~4% of the replay thread in a Kokiri profile; one sorted vector with every write-back's new words
// merged in moved the whole of it each time, ~2.4% on a 3900X there (11-08): report words come at new addresses all the time)
std::vector<uint64_t> cpu_words, cpu_words_recent, cpu_words_new;
// (RX_VK_WB_CPU_WORDS_FAST, Longshot 54877b1a4's idea: the words as a page-keyed bitset, wb_cpu_words_set.h. 0: the sorted vectors above; 1: the
// bitset; check or 2: both, the sorted answer used, every cut compared. The bitset keeps the forgetting rule of the vectors: merged_n is the
// words there were at the last merge (a cut, or a full set), pending_n the words noted since, duplicates counted, as cpu_words_new does)
constexpr int kCpuwFastDefault = 1;
int cpuw_fast_mode() {
    static const int m = [] {
        const char* v = getenv("RX_VK_WB_CPU_WORDS_FAST");
        if (!v) return kCpuwFastDefault;
        if (!strcmp(v, "check") || !strcmp(v, "2")) return 2;
        return (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false") || !strcmp(v, "no")) ? 0 : 1;
    }();
    return m;
}
mkwvk::CpuWordsSet cpu_set;
size_t cpuw_merged_n = 0, cpuw_pending_n = 0;
std::atomic<int64_t> cpuw_checks{0}, cpuw_bad{0};
void sorted_merge(std::vector<uint64_t>& into, const uint64_t* b, const uint64_t* e) {
    const size_t mid = into.size();
    into.insert(into.end(), b, e);
    std::inplace_merge(into.begin(), into.begin() + (ptrdiff_t)mid, into.end());
}
void cpu_words_merge() {   // (holding cpu_words_mu)
    if (cpu_words_new.empty()) return;
    std::sort(cpu_words_new.begin(), cpu_words_new.end());
    cpu_words_new.erase(std::unique(cpu_words_new.begin(), cpu_words_new.end()), cpu_words_new.end());
    // (only the words not kept already: the same report words come every frame)
    size_t fresh = 0;
    for (const uint64_t w : cpu_words_new)
        if (!std::binary_search(cpu_words.begin(), cpu_words.end(), w) &&
            !std::binary_search(cpu_words_recent.begin(), cpu_words_recent.end(), w))
            cpu_words_new[fresh++] = w;
    if (fresh) sorted_merge(cpu_words_recent, cpu_words_new.data(), cpu_words_new.data() + fresh);
    if (cpu_words_recent.size() > std::max<size_t>(4096, cpu_words.size() / 8)) {
        sorted_merge(cpu_words, cpu_words_recent.data(), cpu_words_recent.data() + cpu_words_recent.size());
        cpu_words_recent.clear();
    }
    cpu_words_new.clear();
}
} // namespace
// (HeyListen, 2026-11-13) HOS_NOACCESS_RAM (on; =0 off; host/hos_memsplit.c has the whole of it): the pools the game made with
// NVN's CPU_NO_ACCESS flag keep no zero pages in RAM. The back end's part: no import of such a pool's pages for another pool's
// binding (clip_noaccess below), and no upload of a texture whose storage lies in such a pool and is all reserved
// (texture_touch: the image is made cleared to zero, which is what the storage reads as)
// (DEGRADE5, on by default; RX_VK_CAP_RECORDS_DROP=0: every record stays, as it did. On the RTX 5070 over a 19-minute tour the
// Market at its fourth visit: 90.7 fps with it, 78.5 with the shared union alone, 74.4 with neither; 0 revives at the default lag;
// the "capture leaves out" count 287K with it against 292K without) The records of pools the game freed stayed until their
// memory was made a pool again, and the capture's range list took them all: 2170 records in the Market at the start of a tour, 13596
// after twenty minutes of zone changes, the imports' clipped pieces and the capture's scan with them (3000 -> 6600 ranges, the
// replay's memory work 0.6 -> 3.0 ms a frame). A record was kept because a pool finalized between a submission's capture and its
// replay may still be bound by that replay (b9eb47c7b). So a record leaves the list once the submissions the game recorded before
// the finalize have all been taken by the replay, and RX_VK_CAP_RECORDS_LAG more (default 20000, about 35 s of play: the first bindings after a finalize came 2-13 s later, a record the
// game keeps binding is seen bound, and kept for good, long before). The record itself stays, for the flags' lookups and the report of a binding there
bool cap_records_drop() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_CAP_RECORDS_DROP");
        const bool on = e ? atoi(e) != 0 : true;   // (on by default since 28 Nov: proof in the comment above)
        logf("vk: the capture's list drops the records of finalized pools once their submissions are replayed: %s (RX_VK_CAP_RECORDS_DROP)", on ? "on" : "off");
        return on;
    }();
    return v;
}
uint64_t cap_records_lag() {
    static const uint64_t v = getenv("RX_VK_CAP_RECORDS_LAG") ? (uint64_t)std::max(0, atoi(getenv("RX_VK_CAP_RECORDS_LAG"))) : 20000;
    return v;
}
void nvn_pool_record_ranges(std::vector<std::pair<uint64_t, uint64_t>>& out) {
    std::lock_guard lk(nvn_pools_mu);
    out.reserve(out.size() + nvn_listed.size());
    for (const auto& [lo, hi] : nvn_listed) out.push_back({lo & ~4095ull, (hi + 4095) & ~4095ull});
}
void nvn_rec_counts(int64_t* fin, int64_t* drop, int64_t* rev, int64_t* use) {
    std::lock_guard lk(nvn_pools_mu);
    *fin = st_rec_finalized, *drop = st_rec_dropped, *rev = st_rec_revived, *use = st_rec_inuse;
}
bool nvn_records_expire() {   // (cap_ranges_mu held, nvn_pools_mu taken here: the order nvn_pool_record_ranges has)
    if (!cap_records_drop()) return false;
    std::lock_guard lk(nvn_pools_mu);
    if (nvn_fin_pending.empty()) return false;
    const uint64_t taken = submits_taken.load(std::memory_order_acquire), lag = cap_records_lag();
    bool any = false;
    for (size_t i = 0; i < nvn_fin_pending.size();) {
        const auto [lo, sub] = nvn_fin_pending[i];
        auto it = nvn_pools.find(lo);
        if (it == nvn_pools.end() || it->second.fin_sub != sub) {   // (made a pool again over it, or gone: nothing to drop)
            nvn_fin_pending[i] = nvn_fin_pending.back(), nvn_fin_pending.pop_back();
        } else if (it->second.in_use) {   // (bound after its finalize: stays for good)
            nvn_fin_pending[i] = nvn_fin_pending.back(), nvn_fin_pending.pop_back();
        } else if (taken >= sub + 1 + lag) {
            it->second.dropped = true, it->second.drop_ns = (uint64_t)host->now_ns(), any = true, st_rec_dropped++;
            nvn_listed.erase(lo);
            nvn_fin_pending[i] = nvn_fin_pending.back(), nvn_fin_pending.pop_back();
        } else i++;
    }
    if (any) dead_rebuild_locked();
    return any;
}
void nvn_record_finalized(uint64_t gpu, uint64_t size) {   // (the game's thread, at the finalize of a live pool)
    std::lock_guard lk(nvn_pools_mu);
    auto it = nvn_pools.find(gpu);
    if (it == nvn_pools.end() || it->second.hi != gpu + size || it->second.fin_ns) return;
    it->second.fin_ns = (uint64_t)host->now_ns();
    it->second.fin_sub = submits_queued.load(std::memory_order_acquire);
    if (cap_records_drop()) nvn_fin_pending.push_back({gpu, it->second.fin_sub});
    st_rec_finalized++;
    if (cap_records_drop()) dead_rebuild_locked();
}
/// (DEGRADE5) a buffer binding of [g, ...) (a guest address): when it begins in a record dropped from the capture's list, the game
/// still uses that memory (8 records in 1000 s of the Market's tour, bound again and again, seconds after
/// their finalize): the record comes back into the list now, its pages stamped for the mirrors' next copy (cap_pool_born_now)
void cap_dead_touch(uint64_t g) {
    thread_local std::vector<std::pair<uint64_t, uint64_t>>* snap = nullptr;
    thread_local uint64_t seen = ~0ull;
    if (!snap) snap = new std::vector<std::pair<uint64_t, uint64_t>>();
    if (dead_gen.load(std::memory_order_acquire) != seen) {
        std::lock_guard lk(dead_mu);
        *snap = dead_rng;
        seen = dead_gen.load(std::memory_order_relaxed);
    }
    if (snap->empty()) return;
    auto it = std::upper_bound(snap->begin(), snap->end(), std::make_pair(g, ~uint64_t(0)));
    if (it == snap->begin() || g >= std::prev(it)->second) return;
    uint64_t lo = 0, hi = 0, since_fin_sub = 0;
    double dropped_s = 0, fin_s = 0;
    int64_t n_rev = 0;
    bool was_dropped = false;
    {
        std::lock_guard lk(nvn_pools_mu);
        NvnPool* np = nvn_pool_at(g, &lo);
        if (!np || !np->fin_ns || np->in_use || g >= np->hi) return;   // (another thread marked it first, or a pool is there now)
        np->in_use = true;
        st_rec_inuse++;
        was_dropped = np->dropped;
        hi = np->hi;
        if (was_dropped) np->dropped = false, np->revived++, n_rev = ++st_rec_revived, nvn_listed[lo] = np->hi;
        dropped_s = ((int64_t)host->now_ns() - (int64_t)np->drop_ns) / 1e9;
        fin_s = ((int64_t)host->now_ns() - (int64_t)np->fin_ns) / 1e9;
        since_fin_sub = submits_taken.load(std::memory_order_acquire) - np->fin_sub;
        dead_rebuild_locked();
    }
    if (!was_dropped) return;
    cap_pool_born_now(lo, hi - lo);
    if (n_rev <= 20)
        logf("vk: RX_VK_CAP_RECORDS_DROP: a binding of %#llx began in the dropped record %#llx..%#llx (finalized %.2f s and %llu submissions ago, "
             "out of the list %.2f s): back in the list, a revive (#%lld)", (unsigned long long)g, (unsigned long long)lo, (unsigned long long)hi, fin_s,
             (unsigned long long)since_fin_sub, dropped_s, (long long)n_rev);
}
// (DEGRADE5, RX_VK_CAP_DEAD_DIAG=1, a measurement: it takes a lock at each binding) where a buffer binding begins: in no record, in a
// live pool's record, or in the record of a finalized pool: how many submissions and seconds after the finalize, whether the record
// was dropped from the list by then, and how many different dead records are bound
bool cap_dead_diag() {
    static const bool v = getenv("RX_VK_CAP_DEAD_DIAG") && atoi(getenv("RX_VK_CAP_DEAD_DIAG")) != 0;
    return v;
}
void cap_dead_note(uint64_t g, uint64_t n, bool written) {
    if (!cap_dead_diag() || g >= (1ull << 40)) return;
    static std::atomic<int64_t> none{0}, live{0}, dead{0}, dead_dropped{0}, dead_written{0}, runs_past{0};
    static std::atomic<int64_t> sub_h[9], sec_h[8];   // (submissions since the finalize: <0 not replayed yet, 0, 1-7, 8-15, 16-63, 64-255, 256-1023, 1024-4095, more; seconds: <0.1, <0.5, <1, <5, <10, <30, <120, more)
    static std::atomic<int64_t> next_log_ns{0};
    int kind = 0;   // (0 none, 1 live record, 2 finalized record)
    bool was_dropped = false, fresh = false, past = false;
    int64_t sub_since = 0;
    double sec_since = 0;
    {
        std::lock_guard lk(nvn_pools_mu);
        NvnPool* np = nvn_pool_at(g, nullptr);
        if (np && g < np->hi) {
            if (!np->fin_ns) kind = 1;
            else {
                kind = 2;
                was_dropped = np->dropped;
                fresh = !np->dead_hits++;
                past = g + n > np->hi;
                sub_since = (int64_t)submits_taken.load(std::memory_order_acquire) - (int64_t)np->fin_sub;
                sec_since = ((int64_t)host->now_ns() - (int64_t)np->fin_ns) / 1e9;
            }
        }
    }
    if (kind == 0) none++;
    else if (kind == 1) live++;
    else {
        if (fresh && st_dead_distinct.load() < 40)
            logf("vk: RX_VK_CAP_DEAD_DIAG: first binding of %#llx +%#llx%s in a finalized pool's record: %lld submissions and %.2f s after the finalize%s",
                 (unsigned long long)g, (unsigned long long)n, written ? " (written)" : "", (long long)sub_since, sec_since,
                 was_dropped ? " (record already out of the list)" : "");
        dead++;
        if (written) dead_written++;
        if (was_dropped) dead_dropped++;
        if (past) runs_past++;
        if (fresh) st_dead_distinct++;
        sub_h[sub_since < 0 ? 0 : sub_since == 0 ? 1 : sub_since < 8 ? 2 : sub_since < 16 ? 3 : sub_since < 64 ? 4 : sub_since < 256 ? 5 : sub_since < 1024 ? 6 : sub_since < 4096 ? 7 : 8]++;
        sec_h[sec_since < 0.1 ? 0 : sec_since < 0.5 ? 1 : sec_since < 1 ? 2 : sec_since < 5 ? 3 : sec_since < 10 ? 4 : sec_since < 30 ? 5 : sec_since < 120 ? 6 : 7]++;
    }
    const int64_t now = host->now_ns();
    int64_t due = next_log_ns.load(std::memory_order_relaxed);
    if (now >= due && next_log_ns.compare_exchange_strong(due, now + 10'000'000'000ll)) {
        int64_t fin, drp, rev, inu;
        {
            std::lock_guard lk(nvn_pools_mu);
            fin = st_rec_finalized, drp = st_rec_dropped, rev = st_rec_revived, inu = st_rec_inuse;
        }
        logf("vk: RX_VK_CAP_DEAD_DIAG: bindings in no record %lld, in a live pool's record %lld, in a finalized pool's record %lld (written %lld, "
             "record already dropped from the list %lld, running past its end %lld; %lld different records); by submissions since the finalize "
             "[not replayed yet %lld, 0: %lld, 1-7: %lld, 8-15: %lld, 16-63: %lld, 64-255: %lld, 256-1023: %lld, 1024-4095: %lld, more: %lld]; "
             "by seconds [<0.1: %lld, <0.5: %lld, <1: %lld, <5: %lld, <10: %lld, <30: %lld, <120: %lld, more: %lld]; records finalized %lld, dropped %lld, revived %lld, marked in use %lld",
             (long long)none.load(), (long long)live.load(), (long long)dead.load(), (long long)dead_written.load(), (long long)dead_dropped.load(),
             (long long)runs_past.load(), (long long)st_dead_distinct.load(),
             (long long)sub_h[0].load(), (long long)sub_h[1].load(), (long long)sub_h[2].load(), (long long)sub_h[3].load(), (long long)sub_h[4].load(),
             (long long)sub_h[5].load(), (long long)sub_h[6].load(), (long long)sub_h[7].load(), (long long)sub_h[8].load(),
             (long long)sec_h[0].load(), (long long)sec_h[1].load(), (long long)sec_h[2].load(), (long long)sec_h[3].load(), (long long)sec_h[4].load(),
             (long long)sec_h[5].load(), (long long)sec_h[6].load(), (long long)sec_h[7].load(), (long long)fin, (long long)drp, (long long)rev, (long long)inu);
    }
}
bool nvn_pool_record_at(uint64_t g, uint64_t* lo, uint64_t* hi, uint32_t* flags, uint64_t* made_ns) {
    std::lock_guard lk(nvn_pools_mu);
    const NvnPool* np = nvn_pool_at(g, lo);
    if (!np) return false;
    *hi = np->hi, *flags = np->flags, *made_ns = np->made_ns;
    return true;
}
bool memory_nvn_pool_of(uint64_t guest, uint64_t* lo, uint64_t* hi, uint32_t* flags) {
    std::lock_guard lk(nvn_pools_mu);
    const NvnPool* np = nvn_pool_at(guest, lo);
    if (!np) return false;
    *hi = np->hi, *flags = np->flags;
    return true;
}
bool noaccess_ram_on() {
    static const bool on = [] {
        const char* e = getenv("HOS_NOACCESS_RAM");
        const char* lazy = getenv("HOS_LAZY_COMMIT");
        return !(e && e[0] == '0') && !(lazy && lazy[0] == '0') && !getenv("HOS_LARGE_PAGES");
    }();
    return on;
}
bool memory_in_noaccess_pool(uint64_t guest, uint64_t size) {
    if (!size || guest >= (1ull << 40)) return false;
    std::lock_guard lk(nvn_pools_mu);
    uint64_t lo = 0;
    const NvnPool* np = nvn_pool_at(guest, &lo);
    return np && (np->flags & 0x1) && guest + size <= np->hi;
}
bool memory_all_reserved(uint64_t guest, uint64_t size) {
#ifdef _WIN32
    if (!size || guest >= (1ull << 40) || guest + size > host->guest_size()) return false;
    const uint8_t* p = host->guest_base() + guest;
    const uint8_t* const end = p + size;
    // (HOS_GUEST_PAGES, host/hos_guestpages.c: a dropped granule is reserved to VirtualQuery but holds bytes, given back on
    // the next touch: not "all reserved". An exe without the export: nothing)
    using Dropped = int (*)(const void*, size_t);
    static const Dropped dropped = (Dropped)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_gp_dropped_in");
    if (dropped && dropped(p, size)) return false;
    while (p < end) {
        MEMORY_BASIC_INFORMATION mi{};
        if (VirtualQuery(p, &mi, sizeof mi) != sizeof mi || mi.State != MEM_RESERVE) return false;
        p = (const uint8_t*)mi.BaseAddress + mi.RegionSize;
    }
    return true;
#else
    (void)guest, (void)size;
    return false;   // (linux: the window is one mapping, decommitted pages read as zero but are not told apart)
#endif
}
namespace { void wbl_note_read(uint64_t guest, uint64_t size); }   // (WBL1: below)
void memory_cpu_reads(uint64_t guest, uint64_t size) {
    if (guest && size && wbl_on()) {   // (WBL1: pages put off that the CPU reads are written back, and not put off again)
        std::lock_guard lk(pools_mu);
        wbl_note_read(guest, size);
    }
    if (!guest || !size || !wb_lazy_on()) return;
    std::lock_guard lk(nvn_pools_mu);
    nvn_pools_eager(guest, guest + size, false);
}
// (RX_VK_CPUW_STATS=1, Longshot 54877b1a4's question: what the sorted cpu_words cost here. Time, calls and words of memory_cpu_owned and of
// cut_cpu_words, logged every 2000 frames' worth of calls)
struct CpuwStats {
    std::atomic<int64_t> own_ns{0}, own_n{0}, own_words{0}, cut_ns{0}, cut_n{0}, cut_runs{0}, merge_ns{0}, merge_n{0}, merge_words{0};
};
CpuwStats cpuw_st;
bool cpuw_stats_on() {
    static const bool on = getenv("RX_VK_CPUW_STATS") != nullptr;
    return on;
}
void cpuw_stats_log() {
    static std::atomic<int64_t> last{0};
    const int64_t n = cpuw_st.own_n.load(std::memory_order_relaxed);
    if (n - last.load(std::memory_order_relaxed) < 100000) return;
    last.store(n, std::memory_order_relaxed);
    logf("vk: cpu words: memory_cpu_owned %lld calls %.1f ms (%lld words); cut_cpu_words %lld calls %.1f ms (%lld runs); merges %lld %.1f ms (%lld words) (frame %llu)",
         (long long)n, cpuw_st.own_ns.load() / 1e6, (long long)cpuw_st.own_words.load(), (long long)cpuw_st.cut_n.load(), cpuw_st.cut_ns.load() / 1e6,
         (long long)cpuw_st.cut_runs.load(), (long long)cpuw_st.merge_n.load(), cpuw_st.merge_ns.load() / 1e6, (long long)cpuw_st.merge_words.load(),
         (unsigned long long)texture_frame_no());
}
void memory_cpu_owned(uint64_t guest, uint64_t size) {
    static const bool off = getenv("RX_VK_WB_REPORTS") != nullptr;
    if (off || !guest) return;
    struct Timed {
        std::chrono::steady_clock::time_point t0;
        uint64_t size;
        bool on = cpuw_stats_on();
        Timed(uint64_t sz) : size(sz) { if (on) t0 = std::chrono::steady_clock::now(); }
        ~Timed() {
            if (!on) return;
            cpuw_st.own_ns.fetch_add((int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(), std::memory_order_relaxed);
            cpuw_st.own_words.fetch_add((int64_t)((size + 7) / 8), std::memory_order_relaxed);
            cpuw_st.own_n.fetch_add(1, std::memory_order_relaxed);
            cpuw_stats_log();
        }
    } timed(size);
    std::lock_guard lk(cpu_words_mu);
    const int fast = cpuw_fast_mode();
    if (fast != 1 && cpu_words.size() + cpu_words_recent.size() + cpu_words_new.size() > 65536) {   // (as before: forgotten when it gets this big)
        cpu_words_merge();   // (which leaves cpu_words_new empty)
        if (cpu_words.size() + cpu_words_recent.size() > 65536) cpu_words.clear(), cpu_words_recent.clear();
    }
    if (fast && cpuw_merged_n + cpuw_pending_n > 65536) {   // (the same rule on the bitset)
        cpuw_merged_n = cpu_set.size(), cpuw_pending_n = 0;
        if (cpu_set.size() > 65536) cpu_set.clear(), cpuw_merged_n = 0;
    }
    for (uint64_t a = guest & ~7ull; a < guest + size; a += 8) {
        if (fast != 1) cpu_words_new.push_back(a);
        if (fast) cpu_set.insert(a), cpuw_pending_n++;
    }
    // (written on the CPU: their pages unknown to the write-back diff's shadows)
    for (uint64_t pg = guest >> kPageShift; pg <= (guest + std::max<uint64_t>(size, 1) - 1) >> kPageShift; pg++) {
        const uint32_t page = (uint32_t)pg;
        shadow_written(&page, 1);
    }
}
namespace {
// (a write-back's runs with the replay's own words cut out of them: runs of p, offsets in the pool)
void cut_cpu_words_set(const Pool& p, const std::vector<VkBufferCopy>& runs, std::vector<VkBufferCopy>& out) {   // (cpu_words_mu held)
    for (const VkBufferCopy& r : runs) {
        uint64_t at = r.srcOffset;
        const uint64_t end = r.srcOffset + r.size;
        cpu_set.for_each((p.lo + at) & ~7ull, p.lo + end, [&](uint64_t wa) {
            const uint64_t w = wa - p.lo;
            if (w > at) out.push_back({at, at, w - at});
            at = std::max(at, w + 8);
        });
        if (end > at) out.push_back({at, at, end - at});
    }
}
void cut_cpu_words(const Pool& p, std::vector<VkBufferCopy>& runs) {
    const bool stats = cpuw_stats_on();
    const auto t0 = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct End {
        bool on; std::chrono::steady_clock::time_point t0; size_t n;
        ~End() { if (on) cpuw_st.cut_ns.fetch_add((int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(), std::memory_order_relaxed), cpuw_st.cut_n.fetch_add(1, std::memory_order_relaxed), cpuw_st.cut_runs.fetch_add((int64_t)n, std::memory_order_relaxed); }
    } end_{stats, t0, runs.size()};
    std::lock_guard lk(cpu_words_mu);
    const int fast = cpuw_fast_mode();
    std::vector<VkBufferCopy> mine;
    if (fast) {
        cpuw_merged_n = cpu_set.size(), cpuw_pending_n = 0;
        if (fast == 1) {
            if (cpu_set.empty()) return;
            cut_cpu_words_set(p, runs, mine);
            runs.swap(mine);
            return;
        }
        cut_cpu_words_set(p, runs, mine);   // (check: compared with the vectors' answer below, which is the one used)
    }
    cpu_words_merge();
    std::vector<VkBufferCopy> out;
    if (cpu_words.empty() && cpu_words_recent.empty()) {
        if (fast == 2) {
            const bool same = mine.size() == runs.size() && (mine.empty() || !memcmp(mine.data(), runs.data(), mine.size() * sizeof(VkBufferCopy)));
            const int64_t n = cpuw_checks.fetch_add(1) + 1;
            if (!same || !cpu_set.empty()) cpuw_bad.fetch_add(1);
            if (!(n & 0x3FFF)) logf("vk: cpu words check: %lld cuts compared, %lld differing", (long long)n, (long long)cpuw_bad.load());
        }
        return;
    }
    for (const VkBufferCopy& r : runs) {
        uint64_t at = r.srcOffset;
        const uint64_t end = r.srcOffset + r.size;
        // A run can start inside an owned word: include that word when cutting the overlap.
        const uint64_t first = (p.lo + at) & ~7ull, last = p.lo + end;
        auto a = std::lower_bound(cpu_words.begin(), cpu_words.end(), first);
        auto b = std::lower_bound(cpu_words_recent.begin(), cpu_words_recent.end(), first);
        for (;;) {   // (both sets' words in the run, in order)
            const bool in_a = a != cpu_words.end() && *a < last, in_b = b != cpu_words_recent.end() && *b < last;
            if (!in_a && !in_b) break;
            const uint64_t w = (in_a && (!in_b || *a < *b) ? *a++ : *b++) - p.lo;
            if (w > at) out.push_back({at, at, w - at});
            at = std::max(at, w + 8);
        }
        if (end > at) out.push_back({at, at, end - at});
    }
    if (fast == 2) {
        const bool same = mine.size() == out.size() && (mine.empty() || !memcmp(mine.data(), out.data(), mine.size() * sizeof(VkBufferCopy)));
        const int64_t n = cpuw_checks.fetch_add(1) + 1;
        if (!same) cpuw_bad.fetch_add(1);
        if (!(n & 0x3FFF)) logf("vk: cpu words check: %lld cuts compared, %lld differing", (long long)n, (long long)cpuw_bad.load());
    }
    runs.swap(out);
}

// ---- a pool remade larger (a 16 MB chunk the game's next pool runs past): the old one leaves the table but stays
// alive, as this submission's bindings, its mirror syncs and its write-backs still use it. Erasing it left those
// lists pointing into a freed map node: the write-back copied with garbage handles and the device was lost (the
// daytime title scene, whose pools cross chunk ends). Retired pools are kept (a few, never reused). ----
// (Extracted from the table, not erased: the node, and the Pool in it, stay where they were, so the mirror's lists and
// a parallel replay thread's pool cache still point at a live one.)
std::deque<std::map<uint64_t, Pool>::node_type> retired_pools;
// (hookshot 20352f9c, ported by hand) The retired pools nothing needs any more: their import given back, no mirror, no shadow, nothing
// pending, the GPU past them. Each area change retires ~30 pools (798 in a 10-minute tour of six places) and each stayed in
// retired_pools for the whole session, walked at every submission (retired_imports_give_back), for every range the game frees
// (release_uncovered), at each of the game threads' frees (memory_guest_imported) and at every mirror made: the longer the game
// ran, the longer each of those walks. Such a node moves here, alive at the same address (pointers to it may be kept elsewhere:
// the pool cache, the mirror lists), and its per-page vector is let go. RX_VK_RETIRED_COMPACT=0: as before
std::deque<std::map<uint64_t, Pool>::node_type> retired_done;
size_t retired_pools_count() { return retired_pools.size() + retired_done.size(); }
std::atomic<int64_t> st_retired_walk_ns{0};   // (time in the walks over retired_pools, for the imports line)
uint64_t st_retired_vec_bytes = 0;            // (the per-page vector let go with the nodes moved to retired_done)
bool retired_idle(const Pool& p) {
    return !p.memory && p.pieces.empty() && !p.buffer && p.mstate == Pool::MIRROR_NONE && !p.mirror && !p.mirror_alloc && !p.shadow &&
           !p.shadow_alloc && !p.inherit_pending && !p.lazy_held && !p.wbl_pending_n && !p.held_told && p.retired_value <= mem_completed &&
           p.last_value <= mem_completed;
}
void retired_compact() {   // (pools_mu held)
    static const bool on = !getenv("RX_VK_RETIRED_COMPACT") || atoi(getenv("RX_VK_RETIRED_COMPACT")) != 0;
    if (!on) return;
    {   // (nothing should bring a node back to use: none is reachable from the pools' table or the caches emptied at its
        // retirement. Checked anyway, on the newest 256 moved, every 600 submissions: one in use goes back to the walked list)
        static uint64_t checked_at;
        if (rec_epoch() - checked_at >= 600 && !retired_done.empty()) {
            checked_at = rec_epoch();
            const size_t from = retired_done.size() > 256 ? retired_done.size() - 256 : 0;
            for (size_t i = from; i < retired_done.size();) {
                if (retired_idle(retired_done[i].mapped())) { i++; continue; }
                static int told;
                if (told++ < 4) logf("vk: a retired pool %#llx in use again: walked again", (unsigned long long)retired_done[i].mapped().lo);
                retired_pools.push_back(std::move(retired_done[i]));
                retired_done.erase(retired_done.begin() + (ptrdiff_t)i);
            }
        }
    }
    bool any = false;
    for (const auto& nh : retired_pools)
        if (retired_idle(nh.mapped())) { any = true; break; }
    if (!any) return;
    std::deque<std::map<uint64_t, Pool>::node_type> keep;
    for (auto& nh : retired_pools) {
        Pool& p = nh.mapped();
        if (!retired_idle(p)) { keep.push_back(std::move(nh)); continue; }
        const uint64_t b = p.shadow_known.capacity() * sizeof(uint64_t);
        std::vector<uint64_t>().swap(p.shadow_known);
        st_retired_vec_bytes += b;
        retired_done.push_back(std::move(nh));
    }
    retired_pools.swap(keep);
}
/// (PR 85, AMD on Windows: retired and idle imports given back as on NVIDIA) off by default since 2026-11-19: an RX 6750 XT
/// (driver 26.11.2) lost the device on area changes and in cutscenes with it and played clean with RX_VK_KEEP_RETIRED=1.
/// RX_VK_AMD_GIVE_BACK=1 turns PR 85's AMD rule back on (retired imports given back, idle ones past 70% down to 60%)
[[maybe_unused]] static bool amd_give_back_on() {
    static const bool on = getenv("RX_VK_AMD_GIVE_BACK") && atoi(getenv("RX_VK_AMD_GIVE_BACK")) != 0;
    return on;
}

bool retiring_finalized = false;   // (RX_VK_POOL_FINALIZE: the retirement is finalize_retire's, for the log)
void retire_pool(std::map<uint64_t, Pool>::iterator it) {
    Pool* old = &it->second;
    if (inherit_watch_page() != ~0ull && (inherit_watch_page() << kPageShift) >= old->lo && (inherit_watch_page() << kPageShift) < old->hi)
        logf("vk: inherit watch: pool %#llx..%#llx retired (mirror state %d, synced gen %u, gen now %u)", (unsigned long long)old->lo,
             (unsigned long long)old->hi, (int)old->mstate, (unsigned)old->synced_gen, gen_now);
    shadow_free(*old);   // (its write-backs in this submission, if any, copied whole)
    guest_pages_set(old->lo, old->hi, 0);
    old->retired_value = std::max(old->last_value, rec_value_of());
    old->retired_seq = rec_epoch();
    std::erase(mirror_wanted, old);   // (the new pool gets the mirror)
    if (old->mstate == Pool::MIRROR_WANTED) old->mstate = Pool::MIRROR_NONE;
    // (EvilOOT, 11-07) what the GPU wrote into its mirror and nowhere else (the culling's bare table entries past their first
    // 64 bytes, stores through the page table) was lost here: the new pool's mirror is filled from guest memory. Kokiri's
    // foliage records, written by the GPU while the scene loaded and its pools were remade larger, came out zero: every
    // count 0, the trees' leaf clusters never drawn. RX_VK_NO_INHERIT=1: as before
    static const bool no_inherit = getenv("RX_VK_NO_INHERIT") != nullptr;
    if (old->mstate == Pool::MIRROR_ON && !no_inherit) old->inherit_pending = true, old->retired_epoch = rec_epoch();
    pools_gen++;
    retired_pools.push_back(imported_take(it));
    last_pool = nullptr;
    std::fill(std::begin(pool_cache), std::end(pool_cache), nullptr);
    static int logged;
    if (logged++ < 8 || retired_pools.size() % 64 == 0)
        logf("vk: pool %#llx %s (%zu retired)", (unsigned long long)old->lo, retiring_finalized ? "retired: its game pools ended" : "remade larger",
             retired_pools.size());
}
int64_t st_sync_bytes, st_sync_copies, st_wb_bytes, st_mirrors;
int64_t st_inherit_kept, st_inherit_newer, st_inherit_unfilled;   // (TICK-036: bytes a new mirror took from retired mirrors / from guest memory instead)
int64_t st_sync_live_lost;   // (RX_VK_NO_HOST_IMPORT: live pages of a pool not imported again: left out of a sync)
int64_t st_sync_live_pages, st_sync_cap_pages, st_sync_old_pages;   // (mirror syncs' dirty pages: live / this submit's capture / an earlier one's)
std::unordered_map<uint64_t, int64_t> live_by_pool;
std::unordered_map<uint64_t, std::pair<int64_t, int>> direct_by_pool;   // (bindings the GPU reads in guest memory: count, state)
std::unordered_map<uint64_t, uint64_t> direct_bytes_by_pool;           // (and the bytes of those bindings: what the GPU may read over PCIe, a binding's whole range)
int64_t live_seen = 0;   // (pool -> pages its syncs read live, since the last report)

void transfer_barrier(VkCommandBuffer cmd) {
    full_barrier(cmd, "barrier (write-back or sync)");   // (the same barrier; one right after another is left out)
}

// ---- (TICK-021) the mirror syncs' scatter copy ----
// The syncs copied ~1570 regions a frame of 4-8 KB each (dirty pages, scattered) with vkCmdCopyBuffer: 1.3 ms of GPU time for
// ~11 MB, ~0.8 us a region whatever its size. Here the regions are cut into entries of at most 4 KB, listed in a host-visible
// ring, and one compute dispatch (shaders/msync_scatter.comp, buffer device addresses) copies them all: a workgroup an entry.
// The presync (memory_sync_mirrors_before_segments) batches every pool's into one dispatch; a sync at a binding is one of its
// own. A full barrier before and after (the upload command buffer's copies, the mirrors' readers). Regions not 16-byte aligned
// go to vkCmdCopyBuffer as before. RX_VK_MSYNC_SCATTER=0: all of them as before
struct ScatterEntry { uint64_t src, dst; uint32_t size, pad[3]; };
static_assert(sizeof(ScatterEntry) == 32);
struct Scatter {
    bool tried = false, ok = false;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkBuffer ring = VK_NULL_HANDLE;
    VmaAllocation ring_alloc = nullptr;
    ScatterEntry* map = nullptr;
    VkDeviceAddress ring_addr = 0;
    size_t pos = 0;
    uint64_t lap_value = 0, prev_lap_value = 0;   // (the newest recording that listed entries in this lap, and in the last one)
} scatter;
constexpr size_t kScatterEntries = 1u << 17;   // (4 MB of entries: ~45 frames of Hyrule Field's)
std::mutex scatter_mu;
thread_local std::vector<ScatterEntry> scatter_pending;
thread_local bool scatter_batch = false;
std::atomic<int64_t> st_scatter_entries{0}, st_scatter_dispatches{0}, st_scatter_bytes{0};
bool scatter_on() {
    static const bool v = !getenv("RX_VK_MSYNC_SCATTER") || getenv("RX_VK_MSYNC_SCATTER")[0] != '0';
    return v;
}
bool scatter_ready() {   // (scatter_mu held)
    if (scatter.tried) return scatter.ok;
    scatter.tried = true;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof(MSYNC_SCATTER_COMP_SPV), mi.pCode = MSYNC_SCATTER_COMP_SPV;
    VkShaderModule module = VK_NULL_HANDLE;
    IntelDriverGate gate;
    if (extern_guarded_shader_module(&mi, &module) != VK_SUCCESS) return false;
    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.pushConstantRangeCount = 1, li.pPushConstantRanges = &pr;
    bool ok = vkCreatePipelineLayout(dev.device, &li, nullptr, &scatter.layout) == VK_SUCCESS;
    if (ok) {
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT, ci.stage.module = module, ci.stage.pName = "main";
        ci.layout = scatter.layout;
        ok = extern_guarded_compute(VK_NULL_HANDLE, &ci, &scatter.pipeline) == VK_SUCCESS;
    }
    vkDestroyShaderModule(dev.device, module, nullptr);
    void* m = nullptr;
    MemKindScope mem_kind_(MemKind::Staging);   // (TICK-038: RX_VK_RES_LOG)
    ok = ok && create_buffer(kScatterEntries * sizeof(ScatterEntry), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                             true, scatter.ring, scatter.ring_alloc, &m, false) && m;
    if (ok) {
        scatter.map = (ScatterEntry*)m;
        VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        da.buffer = scatter.ring;
        scatter.ring_addr = vkGetBufferDeviceAddress(dev.device, &da);
        ok = scatter.ring_addr != 0;
    }
    scatter.ok = ok;
    logf("vk: mirror syncs: scatter copy %s", ok ? "on" : "NOT available (copies as before)");
    return ok;
}
VkDeviceAddress buffer_address(VkBuffer b) {
    VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    da.buffer = b;
    return vkGetBufferDeviceAddress(dev.device, &da);
}
/// (regions of src -> dst queued for the scatter, cut into 4 KB entries; false: not possible, copy them as before)
bool scatter_add(VkDeviceAddress src, VkDeviceAddress dst, const std::vector<VkBufferCopy>& rs) {
    if (!scatter_on() || !src || !dst) return false;
    {
        std::lock_guard lk(scatter_mu);
        if (!scatter_ready()) return false;
    }
    uint64_t entries = 0;
    for (const VkBufferCopy& r : rs) entries += (r.size + 4095) / 4096;
    if (scatter_pending.size() + entries > kScatterEntries / 2) return false;   // (a load's hundreds of MB: plain copies)
    for (const VkBufferCopy& r : rs)
        if (((src + r.srcOffset) | (dst + r.dstOffset) | r.size) & 15) return false;
    for (const VkBufferCopy& r : rs)
        for (uint64_t o = 0; o < r.size; o += 4096)
            scatter_pending.push_back({src + r.srcOffset + o, dst + r.dstOffset + o, (uint32_t)std::min<uint64_t>(4096, r.size - o), {}});
    return true;
}
/// The queued entries, one dispatch into cmd, between two full barriers
bool scatter_flush(VkCommandBuffer cmd, const char* label) {
    if (scatter_pending.empty()) return false;
    const size_t n = scatter_pending.size();
    size_t at;
    {
        std::lock_guard lk(scatter_mu);
        if (scatter.pos + n > kScatterEntries) {   // (a new lap: what the lap before the last one listed must be done; it is, ~90 frames ago)
            if (scatter.prev_lap_value > vk_timeline_completed()) vk_timeline_wait(scatter.prev_lap_value);
            scatter.prev_lap_value = scatter.lap_value;
            scatter.pos = 0;
        }
        at = scatter.pos;
        scatter.pos += n;
        scatter.lap_value = std::max(scatter.lap_value, rec_value_of());
    }
    std::memcpy(scatter.map + at, scatter_pending.data(), n * sizeof(ScatterEntry));
    flush_mapped(scatter.ring_alloc, (at + n) * sizeof(ScatterEntry));
    full_barrier(cmd, "barrier (write-back or sync)");
    {
        GprofSpan gp(cmd, label);
        gp.items = (int)n;
        for (size_t i = 0; i < n; i++) gp.bytes += scatter_pending[i].size;
        st_scatter_bytes += (int64_t)gp.bytes;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, scatter.pipeline);
        for (size_t done = 0; done < n;) {   // (65535 workgroups a dispatch at most)
            const uint32_t k = (uint32_t)std::min<size_t>(n - done, 65535);
            struct { uint64_t list; uint32_t count, pad; } pc{scatter.ring_addr + (at + done) * sizeof(ScatterEntry), k, 0};
            vkCmdPushConstants(cmd, scatter.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, &pc);
            vkCmdDispatch(cmd, k, 1, 1);
            done += k;
        }
    }
    full_barrier(cmd, "barrier (write-back or sync)");
    st_scatter_entries += (int64_t)n, st_scatter_dispatches++;
    scatter_pending.clear();
    return true;
}
// Captured pages in a run are copied from one buffer to one mirror. Combining only contiguous source and
// destination bytes leaves gaps, overlaps and the order of the remaining regions unchanged.
void append_capture_copy(std::vector<VkBufferCopy>& runs, const VkBufferCopy& next) {
    if (!runs.empty()) {
        VkBufferCopy& last = runs.back();
        if (last.size && next.size && last.size <= UINT64_MAX - last.srcOffset &&
            last.size <= UINT64_MAX - last.dstOffset && next.size <= UINT64_MAX - last.size &&
            next.size <= UINT64_MAX - next.srcOffset && next.size <= UINT64_MAX - next.dstOffset &&
            last.srcOffset + last.size == next.srcOffset && last.dstOffset + last.size == next.dstOffset) {
            last.size += next.size;
            return;
        }
    }
    runs.push_back(next);
}

// ---- (TICK-048) the mirror syncs' diff: chunks of a dirty page that its mirror already holds, left out of the upload ----
// The syncs copy whole 4 KB pages: every page the CPU wrote since the pool's last sync. On a PCIe 3.0 x4 card (RTX 3050 on an
// i5-10400F board) that was 22-34 MB a frame and 8-12 ms of GPU time (the scatter reads host memory at ~2.8 GB/s). The game
// rewrites many pages with the bytes they held: its per-frame data comes round in rings, and a static object's constants land
// where they were. So each page a sync copies from a capture is hashed by 256-byte chunk (msync_diff.h) and the hashes kept by
// guest page; at the page's next sync only the chunks whose hash changed are copied.
// When the mirror holds the hashed bytes: the hashes are recorded only by a sync outside a parallel replay's segments (those
// syncs' uploads run in the queue's segment order, not in the order the workers record them, so a later record could describe
// an earlier copy); they name the mirror (mirror_id, new at each mirror_make: a new mirror is filled from guest memory and
// retired mirrors) and the submission (rec, the mirror epoch) whose uploads copied them. Anything else that may write the mirror
// there notes the page's gw (the epoch it was recorded in): a written binding (the write-backs' list), a stamp of GPU writes
// (storage writes, copies, transfers), a bare entry's or a wide binding's guessed range, a readback refresh. A submission's
// uploads run before its work, and its GPU writes after them, so the hashes hold while rec > gw. Pages a sync copies another
// way (from guest memory as it is at the replay, a segment's sync, kept for the GPU by RX_VK_PROTECT_BARE) lose theirs.
// Not seen: shader stores through the guest page table past what a binding or a bare entry's guess covers (the syncs already
// copy the CPU's whole page over those today). RX_VK_MSYNC_DIFF=0: off (whole pages, as before), 1: hashed and counted but
// whole pages copied (the measure), 2: changed chunks only (the default on a PCIe link of <= 8 GB/s, see pcie_link_gbps) The cost: hashing the synced pages on the replay
// thread, ~0.13 ms a submission part on an i5-10400F (~30 parts a frame at the Market). RX_VK_MSYNC_DIFF_GROUP=<chunks> (1, 2, 4, 8): copy granularity
// (default 1, 256 bytes). RX_VK_MSYNC_STATS=1: the syncs' bytes by pool and kind every 600 submits, without the diff
struct DiffPage { uint32_t rec, gw, mid, pad; uint64_t h[msync_diff::kChunks]; };
constexpr uint64_t kDiffChunkPages = 1u << 13;   // (32 MB of guest memory a table chunk, 1.1 MB of entries)
std::mutex diff_mu;   // (after pools_mu when both)
std::vector<std::unique_ptr<DiffPage[]>> diff_table;
uint32_t diff_gw_all = 0;   // (a GPU write too large to note by page: every hash older than this epoch is void)
uint32_t diff_mirror_ids = 0;
uint64_t diff_table_bytes = 0;
// (HeyListen TICK-048 verify) The default depends on the card's PCIe link: the diff gained 10-16% on a PCIe 3.0 x4 link (PC 3050,
// ~3.9 GB/s) and lost ~10% on a full Gen4/5 x16 link (RTX 5070: the bytes cost 1 ms of GPU, the hashing ~3 ms of replay thread).
// NVML (nvml.dll of the NVIDIA driver) gives the link's maximum generation and width; the link is throttled at idle, so the
// maximum is read, not the current state. On when the maximum is <= 8 GB/s (Gen3 x8, Gen4 x4 and narrower); off when it is
// wider, or when NVML is missing (other vendors, integrated GPUs: no known slow link). On Linux NVML never loads (nvml.dll), and
// the link is read from sysfs instead, for every vendor: pcie_link_gbps_sysfs.
double pcie_link_gbps() {
    HMODULE h = LoadLibraryA("nvml.dll");
    if (!h) return -1;
    typedef int (*fn_init)();
    typedef int (*fn_idx)(unsigned, void**);
    typedef int (*fn_u)(void*, unsigned*);
    auto init = (fn_init)GetProcAddress(h, "nvmlInit_v2");
    auto byidx = (fn_idx)GetProcAddress(h, "nvmlDeviceGetHandleByIndex_v2");
    auto mgen = (fn_u)GetProcAddress(h, "nvmlDeviceGetMaxPcieLinkGeneration");
    // (the width is the slot's, the current one: the maximum width is the card's, x16 for an RTX 3050 in an x4 slot. The
    // width does not drop at idle as the generation does, so the generation stays the maximum)
    auto mw = (fn_u)GetProcAddress(h, "nvmlDeviceGetCurrPcieLinkWidth");
    auto mwmax = (fn_u)GetProcAddress(h, "nvmlDeviceGetMaxPcieLinkWidth");
    double gbps = -1;
    if (init && byidx && mgen && mw && init() == 0) {
        void* dev = nullptr;
        unsigned gen = 0, w = 0, wmax = 0;
        if (byidx(0, &dev) == 0 && mgen(dev, &gen) == 0 && mw(dev, &w) == 0 && gen >= 1 && gen <= 6 && w) {
            if (mwmax && mwmax(dev, &wmax) == 0 && wmax && wmax < w) w = wmax;
            static const double per_lane[] = {0, 0.25, 0.5, 0.985, 1.969, 3.938, 7.563};   // GB/s a lane a direction
            gbps = per_lane[gen] * w;
            logf("vk: mirror syncs: PCIe link Gen%u (maximum) x%u (current; card maximum x%u) (%.1f GB/s)", gen, w, wmax, gbps);
        }
        if (auto sd = (int (*)())GetProcAddress(h, "nvmlShutdown")) sd();
    }
    FreeLibrary(h);
    return gbps;
}
#ifdef __linux__
// (Linux, any vendor) The card's PCI address from VK_EXT_pci_bus_info, its link and every bridge's above it from sysfs: the
// narrowest one (pcie_link.h). The same maximum-speed, current-width reading as NVML's.
double pcie_link_gbps_sysfs() {
    if (!dev.pci_bus_info || dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) return -1;
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    p2.pNext = &pci;
    vkGetPhysicalDeviceProperties2(dev.physical, &p2);
    const auto l = mkwvk::pcie_link::sysfs_link("/sys", pci.pciDomain, pci.pciBus, pci.pciDevice, pci.pciFunction);
    if (l.gbps > 0)
        logf("vk: mirror syncs: PCIe link Gen%d x%u (%.1f GB/s; sysfs, the narrowest of %d links, at %s)", l.gen, l.width, l.gbps,
             l.hops, l.limited_by.c_str());
    else logf("vk: mirror syncs: no PCIe link in sysfs for %04x:%02x:%02x.%x", pci.pciDomain, pci.pciBus, pci.pciDevice, pci.pciFunction);
    return l.gbps;
}
#endif
int diff_mode() {
    static const int v = [] {
        const char* e = getenv("RX_VK_MSYNC_DIFF");
        int m;
        if (e) m = std::clamp(atoi(e), 0, 2);
        else {
            double g = pcie_link_gbps();
#ifdef __linux__
            if (g <= 0) g = pcie_link_gbps_sysfs();
#endif
            m = (g > 0 && g <= 8.0) ? 2 : 0;   // (on by default only on a slow link: PC 3050, Gen3 x4, +10..16%; off on x16 Gen4/5: -10%)
            logf("vk: mirror syncs: chunk diff %s by default (RX_VK_MSYNC_DIFF unset)", m ? "on" : "off");
        }
        if (m) logf("vk: mirror syncs: chunk diff %s (RX_VK_MSYNC_DIFF=%d)", m == 2 ? "on: changed 256-byte chunks only" : "measured only", m);
        return m;
    }();
    return v;
}
GranTakeFn gran_take_fn() {
    static const GranTakeFn f = (GranTakeFn)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_gran_take");
    return f;
}
bool capture_gran_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_CAPTURE_GRAN");
        const bool want = e && atoi(e) != 0;
        const bool on = want && gran_take_fn() && !diff_mode() && !precopy_on() && !(getenv("RX_VK_ASYNC") && atoi(getenv("RX_VK_ASYNC")) != 0);
        if (want) logf("vk: the capture by written granules: %s (RX_VK_CAPTURE_GRAN)", on ? "on" : !gran_take_fn() ? "off: the game was not built with A64_GRAN" : "off: the chunk diff, the pre-copy or RX_VK_ASYNC is on");
        return on;
    }();
    return v;
}

unsigned diff_group() {
    static const unsigned v = getenv("RX_VK_MSYNC_DIFF_GROUP") ? std::clamp(atoi(getenv("RX_VK_MSYNC_DIFF_GROUP")), 1, 16) : 1;
    return v;
}
bool msync_stats_on() {
    static const bool v = (getenv("RX_VK_MSYNC_STATS") && atoi(getenv("RX_VK_MSYNC_STATS")) != 0) || diff_mode() != 0;
    return v;
}
DiffPage* diff_page(uint64_t page, bool make) {   // (diff_mu held)
    const uint64_t c = page / kDiffChunkPages;
    if (c >= diff_table.size()) {
        if (!make) return nullptr;
        diff_table.resize(c + 1);
    }
    if (!diff_table[c]) {
        if (!make) return nullptr;
        diff_table[c].reset(new DiffPage[kDiffChunkPages]);
        std::memset(diff_table[c].get(), 0, kDiffChunkPages * sizeof(DiffPage));
        diff_table_bytes += kDiffChunkPages * sizeof(DiffPage);
    }
    return &diff_table[c][page % kDiffChunkPages];
}
void diff_gpu_wrote(uint64_t guest, uint64_t size) {
    if (!size || !diff_mode() || guest >= (1ull << 40)) return;
    const uint32_t e = (uint32_t)rec_epoch();
    const uint64_t p0 = guest >> kPageShift, p1 = (guest + size - 1) >> kPageShift;
    std::lock_guard lk(diff_mu);
    if (p1 - p0 > 65536) {   // (256 MB and more: all of them)
        diff_gw_all = e;
        return;
    }
    for (uint64_t p = p0; p <= p1; p++)   // (only where hashes are: a page with none has nothing to void)
        if (DiffPage* d = diff_page(p, false)) d->gw = e;
}
// (the counters: bytes a sync copied, by where from and when; and the diff's)
struct SyncStats {
    int64_t pre = 0, bind = 0, seg = 0;          // (bytes copied: the presync, a binding outside segments, a segment's)
    int64_t cap = 0, old = 0, live = 0;          // (from this submit's capture, an earlier one's, guest memory)
    int64_t pre_unbound = 0;                     // (the presync's bytes of pools no binding of their submission used)
    int64_t d_pages = 0, d_valid = 0;            // (pages hashed; of them with hashes that held)
    int64_t d_same[5] = {};                      // (bytes unchanged at 256, 512, 1K, 2K, 4K granularity)
    int64_t d_skipped = 0, d_inval = 0;          // (bytes left out; pages whose hashes were voided by another copy)
    int64_t d_ns = 0;                            // (time hashing and comparing)
    int64_t d_gw = 0, d_mid = 0, d_new = 0;      // (pages with hashes not holding: written by the GPU, another mirror, none yet)
} sst;
struct PoolSync { int64_t bytes = 0, same = 0, skipped = 0, pages = 0; uint64_t size = 0; };
std::unordered_map<uint64_t, PoolSync> sync_by_pool;
struct PresyncNote { Pool* p; uint64_t key, bound_before; int64_t bytes; };
std::vector<PresyncNote> presync_notes;   // (this submission's presync, checked against its bindings at its end)
thread_local bool in_presync = false;
// (TICK-056, RX_VK_PRESYNC_STATS=1, diagnosis) the pre-syncs' work: pages looked at and dirty ones, pools synced, time, logged
// every 600 pre-syncs that copied anything
struct PresyncScan { int64_t pages = 0, dirty = 0, loop_ns = 0, lazy_ns = 0, cap_pages = 0, live_pages = 0, scan_ns = 0, diff_ns = 0, gpu_ns = 0; };
thread_local PresyncScan presync_scan;
bool presync_stats_on() {
    static const bool v = getenv("RX_VK_PRESYNC_STATS") && atoi(getenv("RX_VK_PRESYNC_STATS")) != 0;
    return v;
}

/// (TICK-056) RX_VK_MSYNC_FAST=1: a mirror sync's per-page work cut, the same copies made. Per dirty page the sync took the game
/// pools' lock and looked its pool up (lazy_cpu_page), found its capture's buffer in cap_bufs and its runs in cap_runs (two map
/// lookups): ~0.13 us a page, ~1 ms for the frame's big pre-sync (castle-move). Now the dirty pages go to lazy_cpu_pages once, in
/// order, and the last capture buffer and run list found are kept while the next pages have the same ones
bool msync_fast_on() {
    // (TICK-060) on by default where the chunk diff is on (links of 8 GB/s or less: PC 3050's confirm, with RX_VK_LATE_DEFER and
    // RX_VK_CAPTURE_HASH); elsewhere off as TICK-056 left it. RX_VK_MSYNC_FAST=0 / 1: off / on anywhere
    static const bool v = getenv("RX_VK_MSYNC_FAST") ? atoi(getenv("RX_VK_MSYNC_FAST")) != 0 : diff_mode() != 0;
    return v;
}

/// (TICK-056, RX_VK_MSYNC_FAST) the first page in [page, end) written after generation `synced` (page_gen > synced), or end: a region
/// whose newest generation is not past it is skipped whole wherever the range starts in it, and a region's pages are read from
/// its chunk directly (the castle-move pre-sync looked at ~105,000 pages a frame for ~9,000 dirty ones)
uint64_t next_dirty_page(uint64_t page, uint64_t end, uint32_t synced) {
    while (page < end) {
        const uint64_t r = page / kRegionPages;
        const uint64_t rend = std::min(end, (r + 1) * kRegionPages);
        if (region_gen[r] <= synced) {   // (page_gen <= region_gen: every stamp of the region's pages set it)
            page = rend;
            continue;
        }
        if (load_u32(region_full[r]) > synced) return page;   // (every page of the region is at least that new)
        const auto& c = gen_chunks[page / kChunkPages];   // (a region lies in one chunk)
        if (c)
            for (uint64_t i = page; i < rend; i++)
                if (load_u32(c[i % kChunkPages]) > synced) return i;
        page = rend;
    }
    return end;
}

bool wbl_sync_flush(Pool& p, const std::vector<uint64_t>& offs);   // (WBL1: with the write-back's diff, below)
}   // namespace
bool wb_shadow_sync_on();   // (issue 89: the write-back's diff, below)
void shadow_sync_copies(Pool& p, const std::map<VkBuffer, std::vector<VkBufferCopy>>& cap_runs, const std::vector<VkBufferCopy>& live,
                        const std::map<VkBuffer, std::vector<VkBufferCopy>>& late_runs);
namespace {

/// The pages of the pool the CPU wrote since its mirror's sync, copied in (the upload command buffer)
int64_t mirror_sync(Pool& p) {
    const bool fast = msync_fast_on();
    static thread_local std::vector<uint32_t> lazy_pages;   // (fast: the dirty pages for lazy_cpu_pages)
    lazy_pages.clear();
    uint32_t last_gen = 0;   // (fast: the last capture generation looked up, its buffer and its runs)
    auto last_buf = cap_bufs.end();
    std::vector<VkBufferCopy>* last_runs = nullptr;
    VkBuffer last_runs_buf = VK_NULL_HANDLE;
    pool_sync_note(p, rec_epoch(), texture_segment());
    lists().synced.push_back(&p);
    std::vector<VkBufferCopy> runs;   // (from guest memory)
    std::map<VkBuffer, std::vector<VkBufferCopy>> cap_runs;   // (from the captures' copies)
    std::map<VkBuffer, std::vector<VkBufferCopy>> late_runs;  // (TICK-053: the late pages' changed words, 4-byte granular copies)
    uint64_t run_lo = 0, run_hi = 0;
    // (TICK-048: the diff, and the counters)
    const int dmode = diff_mode();
    const bool stats = msync_stats_on();
    const bool d_ok = dmode && p.mirror_id && !par_active.load(std::memory_order_relaxed);   // (hashes recorded outside segments only)
    const uint32_t d_epoch = (uint32_t)rec_epoch();
    std::unique_lock<std::mutex> dlk(diff_mu, std::defer_lock);
    if (dmode) dlk.lock();
    const auto d_t0 = dmode ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    int64_t b_cap = 0, b_old = 0, b_live = 0, b_same = 0, b_skip = 0;
    auto d_void = [&](uint64_t page) {   // (copied another way: its hashes no longer say what the mirror holds)
        if (!dmode) return;
        if (DiffPage* d = diff_page(page, false); d && d->rec) d->rec = 0, sst.d_inval++;
    };
    const bool pstats = in_presync && presync_stats_on();
    const auto lt0 = pstats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint64_t page_end = (p.hi + 4095) >> kPageShift;
    static thread_local std::vector<uint64_t> wbl_sync_pages;   // (WBL1: pages put off that the CPU wrote, as pool offsets)
    wbl_sync_pages.clear();
    for (uint64_t page = p.lo >> kPageShift; page < page_end;) {
        if (fast) {   // (TICK-056: straight to the next dirty page; the pages skipped are those the loop leaves alone)
            const auto sc0 = pstats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            page = next_dirty_page(page, page_end, p.synced_gen);
            if (pstats) presync_scan.scan_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - sc0).count();
            if (page >= page_end) break;
        } else if (page % kRegionPages == 0 && region_gen[page / kRegionPages] <= p.synced_gen) {
            page += kRegionPages;   // (a clean 2 MB region)
            continue;
        }
        const uint32_t pg = page_gen(page);
        const bool dirty = pg > p.synced_gen;
        presync_scan.pages++, presync_scan.dirty += dirty;
        if (dirty && wb_lazy_on()) {   // (TICK-015: the CPU writes this pool: written back)
            if (fast) lazy_pages.push_back((uint32_t)page);
            else lazy_cpu_page(page);
        }
        if (dirty && gpu_page(page)) {   // (diagnostic: see memory_stamp_gpu)
            st_sync_gpu_pages++;
            const CapEntry e0 = cap_entry(page);
            const bool live = !(e0.gen && e0.gen == pg && cap_bufs.count(e0.gen));
            st_sync_gpu_live += live;
            static int logged;
            if (logged++ < 40)
                logf("vk: a mirror sync copies the CPU's version of page %#llx over the GPU's (pool %#llx, %s, page gen %u, "
                     "pool synced at %u, gen now %u)", (unsigned long long)(page << kPageShift), (unsigned long long)p.lo,
                     live ? "live" : "from a capture", pg, (unsigned)p.synced_gen, gen_now);
        }
        if (dirty && protect_bare_on() && prot_page_since(page, p.synced_gen)) {   // (the GPU's records kept: see prot_pages)
            st_prot_kept++;
            d_void(page);
            late_shadow_void(page);
            page++;
            continue;
        }
        // (WBL1, RX_VK_WB_LAZY) a page whose GPU words are still in the mirror alone: written back first (wbl_sync_flush, below, ahead
        // of the copies), then copied from guest memory as it is now, not from a capture (taken before those words were there)
        bool wbl_page = false;
        if (dirty && p.wbl_pending_n) {
            const uint64_t pi = page - (p.lo >> kPageShift);
            if ((pi >> 6) < p.wbl_pending.size() && (p.wbl_pending[pi >> 6] >> (pi & 63) & 1)) {
                // (a written binding stamps its pages (vk_draw.cpp memory_stamp_gpu), which is all that makes this one look
                // written: nothing came from the CPU since, and guest memory does not have the GPU's words yet. The mirror
                // keeps what it has: the copy from guest memory would put the old words back)
                if (pi < p.wbl_gen.size() && pg == p.wbl_gen[pi]) {
                    page++;
                    continue;
                }
                p.wbl_pending[pi >> 6] &= ~(1ull << (pi & 63));
                p.wbl_pending_n--;
                if (wbl_guard_on()) wbl_guard_disarm(p, pi << kPageShift, (pi + 1) << kPageShift);
                if ((pi >> 6) < p.wbl_mixed.size()) p.wbl_mixed[pi >> 6] |= 1ull << (pi & 63);
                wbl_sync_pages.push_back(pi << kPageShift);
                wbl_page = true;
            }
        }
        if (dirty && !p.wbl_cpu_frame.empty()) {   // (WBL1: the CPU wrote this page: not put off for a while, wbl_put_off)
            const uint64_t pi = page - (p.lo >> kPageShift);
            if (pi < p.wbl_cpu_frame.size()) p.wbl_cpu_frame[pi] = wbl_frame_now;
        }
        if (dirty && !sync_live() && !wbl_page) {   // (as a capture took it, if the page was not written since)
            const CapEntry e = cap_entry(page);
            if (e.gen && e.gen == pg) {
                auto b = fast && e.gen == last_gen ? last_buf : cap_bufs.find(e.gen);
                if (fast) last_gen = e.gen, last_buf = b;
                // (sprint 5) the slot's granules; a page the pool cuts with a partial slot is copied from guest memory below
                const uint8_t gm8 = b != cap_bufs.end() && b->second.gmask && e.slot < b->second.gmask->size() ? (*b->second.gmask)[e.slot] : 0xff;
                const bool gcut = gm8 != 0xff && (std::min((page + 1) << kPageShift, p.hi) - std::max(page << kPageShift, p.lo)) != 4096;
                if (b != cap_bufs.end() && !gcut) {
                    if (PageX* x = pagex(page, false)) x->syn = pg;
                    const uint64_t ga = std::max(page << kPageShift, p.lo), gb = std::min((page + 1) << kPageShift, p.hi);
                    const uint64_t src0 = (uint64_t)e.slot * 4096 + (ga - (page << kPageShift));
                    // (TICK-053) a late page, merged: the words the CPU changed since the mirror's last sync of the page, from
                    // the capture; the GPU's words stay. The shadow then holds the capture's page. In a parallel segment
                    // (the uploads' order is not the records'), or with the page cut by the pool's end, the whole page as
                    // before and the shadow void (the next late capture of it waits once)
                    auto lsh = late_merge_on() && !late_shadows.empty() ? late_shadows.find((uint32_t)page) : late_shadows.end();
                    const bool seg = par_active.load(std::memory_order_relaxed);
                    if (lsh != late_shadows.end() && cap_entry_late(page) && b->second.map) {
                        LateShadow& s = lsh->second;
                        if (!seg && gb - ga == 4096 && s.mid == p.mirror_id && s.bytes) {
                            const uint8_t* now = (const uint8_t*)b->second.map + (uint64_t)e.slot * 4096;
                            uint32_t off[512], len[512];   // (512: a page's words alternating, the most runs there can be)
                            const int nr = late_diff_runs(now, s.bytes.get(), off, len, 512);
                            int64_t copied = 0;
                            for (int k = 0; k < nr; k++) late_runs[b->second.buffer].push_back({src0 + off[k], ga - p.lo + off[k], len[k]});
                            for (int k = 0; k < nr; k++) copied += len[k];
                            late_shadow_set(page, p.mirror_id, now);
                            d_void(page);   // (the GPU's words in the mirror are not the capture's: the hashes do not describe it)
                            st_late_merged_bytes.fetch_add(copied, std::memory_order_relaxed);
                            (e.gen == cur_cap_gen ? b_cap : b_old) += copied;
                            b->second.last_use = std::max(b->second.last_use, cur_cap_value);
                            (e.gen == cur_cap_gen ? st_sync_cap_pages : st_sync_old_pages)++;
                            page++;
                            continue;
                        }
                        if (seg) st_late_seg.fetch_add(1, std::memory_order_relaxed);
                        s.mid = 0;   // (copied whole below, in a segment or cut: the shadow does not say what the mirror holds)
                    }
                    uint32_t mask = gm8 != 0xff ? gran_chunk_mask(gm8) : 0xffff;   // (TICK-048: the chunks to copy; sprint 5: the granules)
                    const auto df0 = pstats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                    if (dmode) {
                        // (TICK-060) a late slot whose fix is pending: its bytes are not yet the ones the GPU will copy: whole, no hash
                        const bool late_pending = late_fix_slot_pending(e.gen, e.slot, nullptr);
                        if (late_pending) st_late_syncs.fetch_add(1, std::memory_order_relaxed);
                        if (!late_pending && d_ok && gb - ga == 4096 && b->second.map) {
                            DiffPage* d = diff_page(page, true);
                            uint64_t h[msync_diff::kChunks];
                            const CapHash* ch = b->second.hash.get();   // (TICK-060: the capture's copy made them)
                            if (ch && e.slot < ch->ok.size() && ch->ok[e.slot]) {
                                std::memcpy(h, ch->h.data() + (uint64_t)e.slot * msync_diff::kChunks, sizeof h);
                                st_hash_used.fetch_add(1, std::memory_order_relaxed);
                            } else {
                                msync_diff::page_hash((const uint8_t*)b->second.map + (uint64_t)e.slot * 4096, h);
                                if (capture_hash_on()) st_hash_again.fetch_add(1, std::memory_order_relaxed);
                            }
                            sst.d_pages++;
                            if (d->rec && d->mid == p.mirror_id && d->rec > d->gw && d->rec > diff_gw_all) {
                                sst.d_valid++;
                                uint32_t m = 0;
                                for (unsigned c = 0; c < msync_diff::kChunks; c++)
                                    if (h[c] != d->h[c]) m |= 1u << c;
                                static const unsigned groups[5] = {1, 2, 4, 8, 16};
                                for (int k = 0; k < 5; k++)
                                    sst.d_same[k] += 256 * (16 - __builtin_popcount(msync_diff::group_mask(m, groups[k])));
                                b_same += 256 * (16 - __builtin_popcount(msync_diff::group_mask(m, diff_group())));
                                if (dmode >= 2) mask = msync_diff::group_mask(m, diff_group());
                            } else {
                                (!d->rec ? sst.d_new : d->mid != p.mirror_id ? sst.d_mid : sst.d_gw)++;
                            }
                            std::memcpy(d->h, h, sizeof h);
                            d->rec = d_epoch, d->mid = p.mirror_id;
                        } else {
                            d_void(page);
                        }
                    }
                    if (pstats) presync_scan.diff_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - df0).count();
                    int64_t copied = 0;
                    std::vector<VkBufferCopy>& cr = fast && last_runs && last_runs_buf == b->second.buffer ? *last_runs : cap_runs[b->second.buffer];
                    if (fast) last_runs = &cr, last_runs_buf = b->second.buffer;
                    if (mask == 0xffff) {
                        append_capture_copy(cr, {src0, ga - p.lo, gb - ga});
                        copied = (int64_t)(gb - ga);
                    } else if (mask) {
                        uint32_t off[8], len[8];
                        const int nr = msync_diff::mask_runs(mask, off, len);
                        for (int k = 0; k < nr; k++) {
                            append_capture_copy(cr, {src0 + off[k], ga - p.lo + off[k], len[k]});
                            copied += len[k];
                        }
                    }
                    b_skip += (int64_t)(gb - ga) - copied;
                    // (TICK-053) a page with a shadow, synced whole or by chunks: the mirror holds the capture's page now
                    if (lsh != late_shadows.end()) {
                        if (!seg && gb - ga == 4096 && b->second.map)
                            late_shadow_set(page, p.mirror_id, (const uint8_t*)b->second.map + (uint64_t)e.slot * 4096);
                        else
                            lsh->second.mid = 0;
                    }
                    (e.gen == cur_cap_gen ? b_cap : b_old) += copied;
                    b->second.last_use = std::max(b->second.last_use, cur_cap_value);
                    (e.gen == cur_cap_gen ? st_sync_cap_pages : st_sync_old_pages)++;
                    page++;
                    continue;
                }
            }
        }
        if (dirty) {
            if (PageX* x = pagex(page, false)) x->syn = pg;   // (sprint 5: the whole page as it is now: its entry's granules are in)
            st_sync_live_pages++;   // (dirty, not in this submit's capture: guest memory as it is now)
            live_by_pool[p.lo]++;
            d_void(page);
            late_shadow_void(page);   // (TICK-053: the mirror takes guest memory as it is at the replay, not a capture's page)
            {   // (RX_VK_LOG_LIVE=1: why, 300 lines: the page's generation, its entry's, the newest capture's)
                static const bool log_live = getenv("RX_VK_LOG_LIVE") != nullptr;
                static int logged;
                if (log_live && logged < 300 && (++live_seen % 97) == 0) {
                    logged++;
                    const CapEntry e = cap_entry(page);
                    logf("vk: live page %#llx: gen %u, entry gen %u (buffer %s), current capture %u, pool synced at %u, gen now %u",
                         (unsigned long long)(page << kPageShift), pg, e.gen,
                         e.gen ? (cap_bufs.count(e.gen) ? "kept" : "gone") : "-", cur_cap_gen, (unsigned)p.synced_gen, gen_now);
                }
            }
            const uint64_t a = std::max(page << kPageShift, p.lo) - p.lo, b = std::min((page + 1) << kPageShift, p.hi) - p.lo;
            b_live += (int64_t)(b - a);
            if (run_hi == a && run_hi) run_hi = b;
            else {
                if (run_hi) runs.push_back({run_lo, run_lo, run_hi - run_lo});
                run_lo = a, run_hi = b;
            }
        }
        page++;
    }
    if (run_hi) runs.push_back({run_lo, run_lo, run_hi - run_lo});
    if (!wbl_sync_pages.empty()) wbl_sync_flush(p, wbl_sync_pages);   // (WBL1: ahead of the copies below)
    const auto lt1 = pstats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (fast) lazy_cpu_pages(lazy_pages);
    if (pstats) {
        presync_scan.loop_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(lt1 - lt0).count();
        presync_scan.lazy_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - lt1).count();
        presync_scan.cap_pages += b_cap + b_old, presync_scan.live_pages += b_live;
    }
    if (dmode) {
        sst.d_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - d_t0).count();
        dlk.unlock();
    }
    const int64_t b_all = b_cap + b_old + b_live;
    if (stats) {
        sst.cap += b_cap, sst.old += b_old, sst.live += b_live, sst.d_skipped += b_skip;
        (in_presync ? sst.pre : par_active.load(std::memory_order_relaxed) ? sst.seg : sst.bind) += b_all;
        PoolSync& ps = sync_by_pool[p.lo];
        ps.bytes += b_all, ps.same += b_same, ps.skipped += b_skip, ps.size = p.hi - p.lo;
    }
    if (p.shadow && wb_shadow_sync_on()) shadow_sync_copies(p, cap_runs, runs, late_runs);   // (issue 89: the shadow takes what the mirror takes)
    const VkDeviceAddress maddr = scatter_on() && (!cap_runs.empty() || !runs.empty()) ? buffer_address(p.mirror) : 0;
    for (const auto& [buf, rs] : cap_runs) {
        if (maddr && scatter_add(buffer_address(buf), maddr, rs)) {
            for (const VkBufferCopy& r : rs) st_sync_bytes += (int64_t)r.size;
            st_sync_copies += (int64_t)rs.size();
            continue;
        }
        GprofSpan gp(upload_command_buffer(), "msync copies (CPU pages from a capture -> mirror)");
        gp.items = (int)rs.size();
        vkCmdCopyBuffer(upload_command_buffer(), buf, p.mirror, (uint32_t)rs.size(), rs.data());
        for (const VkBufferCopy& r : rs) st_sync_bytes += (int64_t)r.size, gp.bytes += r.size;
        st_sync_copies += (int64_t)rs.size();
    }
    if (!runs.empty() && !p.memory && p.never_imported && staging_into_mirror(p, runs)) runs.clear();   // (RX_VK_POOL_MIRROR)
    if (!runs.empty() && !p.memory && !import_again(p, kAgainSync)) {   // (RX_VK_NO_HOST_IMPORT: not imported again: left out)
        runs.clear();
        st_sync_live_lost++;
    }
    if (!runs.empty() && maddr && scatter_add(p.address, maddr, runs)) {
        for (const VkBufferCopy& r : runs) st_sync_bytes += (int64_t)r.size;
        st_sync_copies += (int64_t)runs.size();
        runs.clear();
    }
    if (!scatter_batch) scatter_flush(upload_command_buffer(), "msync scatter (CPU pages -> mirrors, one dispatch)");
    if (!late_runs.empty()) {   // (TICK-053: the late pages' changed words, between two full barriers as the scatter's are)
        full_barrier(upload_command_buffer(), "barrier (write-back or sync)");
        for (const auto& [buf, rs] : late_runs) {
            GprofSpan gp(upload_command_buffer(), "late merge copies (a late page's changed words -> mirror)");
            gp.items = (int)rs.size();
            vkCmdCopyBuffer(upload_command_buffer(), buf, p.mirror, (uint32_t)rs.size(), rs.data());
            for (const VkBufferCopy& r : rs) st_sync_bytes += (int64_t)r.size, gp.bytes += r.size;
            st_sync_copies += (int64_t)rs.size();
        }
        full_barrier(upload_command_buffer(), "barrier (write-back or sync)");
    }
    if (runs.empty()) return b_all;
    checkpoint_mark(upload_command_buffer(), p.lo, 'm');
    GprofSpan gp(upload_command_buffer(), "msync copies (CPU pages live from guest memory -> mirror)");
    gp.items = (int)runs.size();
    vkCmdCopyBuffer(upload_command_buffer(), p.buffer, p.mirror, (uint32_t)runs.size(), runs.data());
    for (const VkBufferCopy& r : runs) st_sync_bytes += (int64_t)r.size, gp.bytes += r.size;
    st_sync_copies += (int64_t)runs.size();
    return b_all;
}

} // namespace
std::atomic<int64_t> st_import_texel_views{0}, st_import_texel_bytes{0}, st_import_unswizzle_bytes{0};

// (ported from hookshot 53eb0441, pixl27: RX_VK_METER_ZERO / RX_VK_METER_HOLD) the starts of the exposure meter's blocks
namespace {
std::mutex meter_mu;
std::unordered_map<uint64_t, uint32_t> meter_bases;
}
bool memory_is_meter(uint64_t guest) {
    std::lock_guard lk(meter_mu);
    return meter_bases.count(guest) != 0;
}
void memory_meter_range(uint64_t guest, uint64_t size) {
    if (!size || !guest || !(meter_hold_on() || meter_zero_on())) return;
    std::lock_guard lk(meter_mu);
    if (meter_bases.size() > 64) meter_bases.clear();
    meter_bases.emplace(guest, 1);
}
// ---- (from PR 430, YunaraDebugs) Readback pages: GPU results the CPU reads (invalidate) and then writes, as OoT's exposure meter (a
// sum the GPU adds into each frame; the CPU reads it and stores 0 back). On the console the GPU adds into that memory as it is when
// its work runs, the CPU's 0 included. Here it adds into the pool's mirror, which takes the CPU's 0 only at a mirror sync of a submit
// made after it: one made just before (the game's threads overlap) added onto the old sum, the CPU read 2x the next frame and 0 the
// one after, and the exposure stepped (the light dimming or flaring for a frame in Kokiri). So each submission first copies those
// pages from guest memory into the mirror, on the GPU as its work starts, last of the uploads: what the CPU wrote by then is what the
// GPU adds to. RX_VK_NO_RB_REFRESH=1: off ----
// (hookshot, 11-09) A parallel replay's recordings share one submission (mirror_epoch) and its one write-back at its end: the part
// before the segments, each segment and the recording after them (vk_replay.cpp replay_handle). A refresh in a later one copied the
// guest's page, which has none of the submission's GPU writes, over what the recordings ahead of it had written in the mirror: OoT's
// exposure sum came back ~0 and every frame was too bright (RX_VK_PARALLEL=4). So a recording that joined an open submission
// refreshes a page only when every recording ahead of it in the queue is made and none of them may have written the page: the copy
// then brings the CPU's writes and wipes nothing (and a page first read in the middle of a submission is refreshed ahead of its first
// use, unless the recordings up to that use were all made before it was read). What they may have written are the GPU write
// hazards: every range bound for writing in the mirror, and the ranges a program may write that are not copied back (a bare table
// entry's guessed range past its first 64 bytes, the pointer table's, a wide binding: vk_draw.cpp, memory_note_gpu_write). A
// recording that opens its submission, or comes after its write-back (frame generation's), refreshes every page as before: serial
// replay records the same copies. With RX_VK_FOLLOW_STORES (stores through the page table, bound nowhere) a joining one refreshes
// none. RX_VK_RB_REFRESH_EACH=1: in every recording, as before
namespace {
std::unordered_map<uint32_t, uint64_t> rb_pages;   // (guest page -> mirror_epoch it was last read at)
// (READB2) the pages the classes R2 / R3 read (page -> epoch | class << 62), and their ranges (CHECK only): kept out of rb_pages when the
// class's refresh part is on, in it as before otherwise
std::unordered_map<uint32_t, uint64_t> rb_class_pages;
std::map<uint64_t, std::pair<uint64_t, int>> rb_class_ranges;   // (guest -> size, class; the ranges read in the last 600 epochs)
std::map<uint64_t, std::pair<uint64_t, uint64_t>> rb_exact;     // (READB2, class R2's refresh part: guest -> size, epoch it was last read at)
std::atomic<int64_t> st_rb_refresh{0}, st_rb_held{0};
// (TICK-048) RX_VK_RB_RANGES=1: a readback page's refresh copies only the bytes the CPU's invalidates of it covered (their union,
// 16-byte aligned outwards), not the whole 4 KB page. The results are small (meters, counters: 0x4000 at most), and the refresh is
// there for the CPU's writes into them (OoT's exposure meter: read, then 0 stored). On a PCIe 3.0 x4 card the ~540 whole pages a
// frame were ~2 MB and ~2 ms of GPU time. Off by default
std::unordered_map<uint32_t, uint32_t> rb_spans;   // (guest page -> lo | hi << 16, bytes in the page)
std::atomic<int64_t> st_rb_bytes{0};
bool rb_ranges_on() {
    static const bool v = getenv("RX_VK_RB_RANGES") && atoi(getenv("RX_VK_RB_RANGES")) != 0;
    return v;
}
// (the open submission the recording this thread is making joined; 0: none: it opens one, or comes after one's end)
thread_local uint64_t rb_joined = 0;
// (the GPU write hazards of submission rb_hazards_epoch, by guest address, with their recording's place in the queue
// (texture_segment); kept past its write-back, for the recording that ends it)
struct RbHazard {
    uint64_t lo, hi, seg;
};
std::vector<RbHazard> rb_hazards;
uint64_t rb_hazards_epoch = 0;
// (a parallel replay's segments: the submission, the first one's order (texture_segment) and how many; the ones made, by order)
struct RbSegments {
    uint64_t epoch = 0, base = 0, n = 0, made = 0;
} rb_segs;
void rb_hazard_locked(uint64_t lo, uint64_t hi) {   // (pools_mu held)
    if (rb_hazards_epoch != rec_epoch()) rb_hazards.clear(), rb_hazards_epoch = rec_epoch();
    rb_hazards.push_back({lo, hi, texture_segment()});
}
}
void memory_note_readback(uint64_t guest, uint64_t size) {
    static const bool off = getenv("RX_VK_NO_RB_REFRESH") != nullptr;
    if (off || !size || size > 0x4000) return;   // (small results only: meters and counters)
    trace_gpu(MKWVK_TRACE_READBACK, guest, size, 0, 0);
    const int cls = rbclass_of(size);
    const bool chk = cls && rbclass_check(cls);
    const bool cut = cls && !chk && (rbclass_mode(cls) & 1);   // (READB2: the class's pages are not refreshed)
    std::lock_guard lk(pools_mu);
    if (cut) {   // (READB2: R2 refreshes its own ranges and not their pages, R3 not at all: readbacks-r2-r3.md)
        if (cls == 2) {
            rb_exact[guest] = {size, rec_epoch()};
            if (rb_exact.size() > 4096) rb_exact.clear();
        }
        return;
    }
    if (chk) {
        rb_class_ranges[guest] = {size, cls};
        if (rb_class_ranges.size() > 4096) rb_class_ranges.clear();
    }
    for (uint64_t pg = guest >> kPageShift; pg <= (guest + size - 1) >> kPageShift; pg++) {
        if (chk) rb_class_pages[(uint32_t)pg] = rec_epoch() | (uint64_t)cls << 62;
        rb_pages[(uint32_t)pg] = rec_epoch();
        if (rb_ranges_on()) {   // (TICK-048: the bytes of it read)
            const uint64_t base = pg << kPageShift;
            const uint32_t a = (uint32_t)((std::max(guest, base) - base) & ~15ull);
            const uint32_t b = (uint32_t)std::min<uint64_t>(4096, (std::min(guest + size, base + 4096) - base + 15) & ~15ull);
            auto [it, fresh] = rb_spans.try_emplace((uint32_t)pg, a | b << 16);
            if (!fresh) it->second = std::min(it->second & 0xffff, a) | std::max(it->second >> 16, b) << 16;
        }
    }
}
// ---- (READB2) the readback classes R2 (size 0x40) and R3 (size 0x2000): HL_RB_R2 / HL_RB_R3, HL_RB_R2_CHECK / HL_RB_R3_CHECK ----
// HL_RB_Rn=1: both parts; =2: the refresh part only (the class's pages are not copied from guest memory into the mirror at each
// submission); =3: the late part only (the class's reads do not wait for the GPU: they read what guest memory holds). The
// CHECK switch leaves the game's behaviour as it is whatever HL_RB_Rn says and measures what the parts would change
// (rbclass_check_late, rbck_record). docs/native-engine/readbacks-r2-r3.md
int rbclass_of(uint64_t size) { return size == 0x40 ? 2 : size == 0x2000 ? 3 : 0; }
int rbclass_mode(int cls) {
    static const int mode[4] = {0, 0, [] {
        const char* e = getenv("HL_RB_R2");
        const int v = e ? atoi(e) : 0;
        const int m = v == 1 ? 3 : v == 2 ? 1 : v == 3 ? 2 : 0;
        if (m) logf("vk: readback class R2 (the 0x40 ring): %s%s (HL_RB_R2=%d)", m & 1 ? "pages out of the refresh " : "", m & 2 ? "reads do not wait" : "", v);
        return m;
    }(), [] {
        const char* e = getenv("HL_RB_R3");
        const int v = e ? atoi(e) : 0;
        const int m = v == 1 ? 3 : v == 2 ? 1 : v == 3 ? 2 : 0;
        if (m) logf("vk: readback class R3 (the 0x2000 pair): %s%s (HL_RB_R3=%d)", m & 1 ? "pages out of the refresh " : "", m & 2 ? "reads do not wait" : "", v);
        return m;
    }()};
    return cls >= 2 && cls <= 3 ? mode[cls] : 0;
}
bool rbclass_check(int cls) {
    static const bool on[4] = {false, false, getenv("HL_RB_R2_CHECK") && atoi(getenv("HL_RB_R2_CHECK")) != 0,
                               getenv("HL_RB_R3_CHECK") && atoi(getenv("HL_RB_R3_CHECK")) != 0};
    return cls >= 2 && cls <= 3 && on[cls];
}
namespace {
struct RbClassLate {
    std::atomic<int64_t> reads{0}, differ{0}, words{0}, diff_words{0}, zero_to_value{0}, value_to_zero{0}, report{0};
} rbc_late[4];
}
void rbclass_check_late(int cls, uint64_t words, uint64_t diff, uint64_t z2v, uint64_t v2z) {
    RbClassLate& c = rbc_late[cls];
    c.reads++, c.differ += diff != 0, c.words += (int64_t)words, c.diff_words += (int64_t)diff, c.zero_to_value += (int64_t)z2v, c.value_to_zero += (int64_t)v2z;
    if (++c.report % 3000 == 0)
        logf("vk: readback class R%d late check: %lld reads, %lld differ from the value after the waits (%.2f%%), %lld of %lld words differ "
             "(%lld zero then a value, %lld a value then zero)",
             cls, (long long)c.reads.load(), (long long)c.differ.load(), 100.0 * (double)c.differ.load() / (double)std::max<int64_t>(1, c.reads.load()),
             (long long)c.diff_words.load(), (long long)c.words.load(), (long long)c.zero_to_value.load(), (long long)c.value_to_zero.load());
}

// ---- (READB2, RX_VK_RB_WHO=1, logging only) who wrote what the CPU reads back ----
// Every GPU-written binding (gpu_buffer_bind, written) is kept with the program being bound on its thread (build_descriptors; 0:
// a copy or a clear); every CPU read of GPU results (invalidate) is matched against the writers of this window and the one before
// it, and counted by read size, writer program and writer size. A line per read size every 300 frames: reads a frame, then each
// writer with its overlaps a frame and its binding's size. "bare" writers (1 MB guesses) match more than they write: look at the
// writer's size. A read with no writer is data the CPU or an earlier frame wrote
thread_local uint64_t rbwho_prog = 0;
namespace {
struct RbWhoW {
    uint64_t key, lo, hi;
};
struct RbWhoStat {
    int64_t reads = 0, none = 0;
    std::map<std::pair<uint64_t, uint64_t>, int64_t> by_writer;   // (program, writer's size) -> overlaps
    std::map<uint64_t, int64_t> sample;                           // read addresses seen (first 6)
    std::set<uint64_t> ranges, pages;                             // distinct read addresses and the pages they lie in
};
std::mutex rbwho_mu;
std::vector<RbWhoW> rbwho_cur, rbwho_prev;
std::map<uint64_t, RbWhoStat> rbwho_stats;   // by read size
uint64_t rbwho_window = ~0ull, rbwho_frames0 = 0;
void rbwho_roll_locked() {
    const uint64_t w = texture_frame_no() / 300;
    if (w == rbwho_window) return;
    if (rbwho_window != ~0ull) {
        const double frames = 300.0;
        for (const auto& [size, st] : rbwho_stats) {
            if (st.reads < 30) continue;
            std::string line;
            char b[160];
            for (const auto& [pw, n] : st.by_writer) {
                if (n < 30) continue;
                snprintf(b, sizeof b, " [%016llx wsize %#llx %.2f/frame]", (unsigned long long)pw.first, (unsigned long long)pw.second, n / frames);
                line += b;
            }
            std::string where;
            int k = 0;
            for (const auto& [a, n] : st.sample) {
                if (k++ >= 4) break;
                snprintf(b, sizeof b, " %#llx", (unsigned long long)a);
                where += b;
            }
            logf("vk: rbwho: read size %#llx: %.2f a frame, %.2f with no writer, %zu distinct ranges in %zu pages;%s | at%s",
                 (unsigned long long)size, st.reads / frames, st.none / frames, st.ranges.size(), st.pages.size(),
                 line.empty() ? " no writer overlaps 30 times" : line.c_str(), where.c_str());
        }
        rbwho_stats.clear();
    }
    rbwho_window = w;
    rbwho_prev.swap(rbwho_cur);
    rbwho_cur.clear();
}
}
bool rbwho_on() {
    static const bool on = getenv("RX_VK_RB_WHO") != nullptr;
    return on;
}
void rbwho_write(uint64_t guest, uint64_t size) {
    if (!size) return;
    std::lock_guard lk(rbwho_mu);
    rbwho_roll_locked();
    if (rbwho_cur.size() > 200000) return;
    rbwho_cur.push_back({rbwho_prog, guest, guest + size});
}
void rbwho_read(uint64_t guest, uint64_t size) {
    std::lock_guard lk(rbwho_mu);
    rbwho_roll_locked();
    RbWhoStat& st = rbwho_stats[size];
    st.reads++;
    if (st.sample.size() < 6) st.sample.emplace(guest, 0);
    st.ranges.insert(guest);
    for (uint64_t pg = guest >> kPageShift; pg <= (guest + size - 1) >> kPageShift; pg++) st.pages.insert(pg);
    std::set<std::pair<uint64_t, uint64_t>> seen;   // (a writer counts once per read)
    for (const auto* v : {&rbwho_cur, &rbwho_prev})
        for (const RbWhoW& w : *v)
            if (w.lo < guest + size && guest < w.hi) seen.emplace(w.key, w.hi - w.lo);
    if (seen.empty()) st.none++;
    for (const auto& k : seen) st.by_writer[k]++;
}
void rbwho_content(uint64_t gpu, uint64_t size) {
    static std::mutex mu;
    struct Cls {
        int64_t reads = 0, nonzero = 0, told_zero = 0, told_nz = 0;
        std::set<uint64_t> hashes;
        std::map<uint64_t, std::pair<int64_t, int64_t>> by_addr;   // address -> (reads, non-zero reads)
    };
    static std::map<uint64_t, Cls> cls;
    static int64_t last_sum = 0;
    if (texture_frame_no() < 1500) return;
    std::vector<uint32_t> w((size_t)std::min<uint64_t>(size, 0x4000) / 4);
    if (w.empty()) return;
    host->gpu_read(gpu, w.data(), w.size() * 4);
    uint64_t h = 1469598103934665603ull;
    size_t nz = 0;
    for (uint32_t x : w) h = (h ^ x) * 1099511628211ull, nz += x != 0;
    std::lock_guard lk(mu);
    Cls& c = cls[size];
    c.reads++, c.nonzero += nz != 0;
    if (c.hashes.size() < 100000) c.hashes.insert(h);
    auto& ba = c.by_addr[gpu];
    ba.first++, ba.second += nz != 0;
    int64_t& told = nz ? c.told_nz : c.told_zero;
    if (told < (nz ? 24 : 4) && (c.reads % 11) == 0) {
        told++;
        char b[400];
        int n = snprintf(b, sizeof b, "vk: rbwho: content size %#llx at %#llx frame %llu: %zu of %zu words not zero, hash %016llx:", (unsigned long long)size,
                         (unsigned long long)gpu, (unsigned long long)texture_frame_no(), nz, w.size(), (unsigned long long)h);
        for (size_t i = 0; i < w.size() && i < 16 && n < (int)sizeof b - 12; i++) n += snprintf(b + n, sizeof b - n, " %08x", w[i]);
        logf("%s", b);
    }
    const int64_t total = [&] { int64_t t = 0; for (auto& [k, v] : cls) t += v.reads; return t; }();
    if (total - last_sum >= 20000) {
        last_sum = total;
        for (auto& [k, v] : cls) {
            int addrs_nz = 0;
            for (auto& [a, r] : v.by_addr) addrs_nz += r.second != 0;
            logf("vk: rbwho: totals size %#llx: %lld reads, %lld not all zero, %zu distinct contents, %zu addresses (%d ever not zero)",
                 (unsigned long long)k, (long long)v.reads, (long long)v.nonzero, v.hashes.size(), v.by_addr.size(), addrs_nz);
        }
    }
}
bool memory_is_rb_page_locked(uint32_t page) {   // (TICK-017's log; pools_mu held)
    return rb_pages.count(page) != 0;
}
void memory_note_gpu_write(uint64_t gpu, uint64_t size) {
    if (!size) return;
    uint64_t guest = gpu;
    if (gpu >= (1ull << 40)) {   // (as gpu_buffer_bind)
        uint64_t avail = 0;
        if (!host->gpu_ptr(gpu, &avail) || avail < size) return;
        guest = host->gpu_guest(gpu);
    }
    diff_gpu_wrote(guest, size);   // (TICK-048)
    std::lock_guard lk(pools_mu);
    rb_hazard_locked(guest, guest + size);
}
void memory_rb_recording_begun() {
    std::lock_guard lk(pools_mu);
    rb_joined = mirror_upload ? rec_epoch() : 0;
}
void memory_rb_segments_begin(uint64_t base, uint64_t n) {
    std::lock_guard lk(pools_mu);
    rb_segs = {rec_epoch(), base, n, 0};
}
// ---- (READB2, HL_RB_R2_CHECK / HL_RB_R3_CHECK) what the refresh of a class's pages changes ----
// At each refresh that includes class pages, the same ranges are copied twice more into a host buffer, before the refresh copy: the
// mirror as the GPU holds it then, and guest memory as the refresh is about to copy it. When the submission is done they are
// compared word by word: a word that differs is one the refresh changes in the mirror. The ones inside the ranges the CPU read
// (rb_class_ranges) are the class's own data; "guest 0 over a mirror value" is the CPU's reset (read, store 0) reaching the
// mirror, "guest value over mirror 0" an older result put back over a newer one
namespace {
struct RbCheck {
    uint64_t value = 0;
    int cls = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    uint64_t cap = 0, half = 0;
    std::vector<std::array<uint64_t, 3>> runs;                // (guest address, offset in a half, size)
    std::vector<std::pair<uint64_t, uint64_t>> ranges;        // (the class's ranges at the time, sorted: guest, end)
};
std::mutex rbck_mu;
std::deque<RbCheck> rbck_pending;
std::vector<RbCheck> rbck_free;
std::atomic<uint64_t> rbck_min{~0ull};
struct RbCheckStat {
    int64_t refreshes = 0, words = 0, differ = 0, in_class = 0, zero_over_value = 0, value_over_zero = 0, other_over = 0;
} rbck_stat[4];
void rbck_record(VkCommandBuffer up, int cls, const std::map<Pool*, std::vector<VkBufferCopy>>& by_pool) {
    uint64_t bytes = 0;
    for (const auto& [pp, rs] : by_pool) {
        if (!pp->mirror || !pp->buffer) continue;
        for (const VkBufferCopy& r : rs) bytes += (r.size + 3) & ~3ull;
    }
    if (!bytes) return;
    RbCheck c;
    {
        std::lock_guard lk(rbck_mu);
        for (size_t k = 0; k < rbck_free.size(); k++)
            if (rbck_free[k].cap >= 2 * bytes) {
                c = std::move(rbck_free[k]);
                rbck_free.erase(rbck_free.begin() + (std::ptrdiff_t)k);
                break;
            }
    }
    if (!c.buffer) {
        c.cap = std::max<uint64_t>(2 * bytes, 1u << 20);
        if (!create_buffer_cached(c.cap, VK_BUFFER_USAGE_TRANSFER_DST_BIT, c.buffer, c.alloc, &c.map)) return;
    }
    c.value = rec_value_of(), c.cls = cls, c.half = bytes, c.runs.clear(), c.ranges.clear();
    uint64_t off = 0;
    for (const auto& [pp, rs] : by_pool) {
        if (!pp->mirror || !pp->buffer) continue;
        std::vector<VkBufferCopy> m, g;
        for (const VkBufferCopy& r : rs) {
            const uint64_t n = (r.size + 3) & ~3ull;
            m.push_back({r.srcOffset, off, n});
            g.push_back({r.srcOffset, bytes + off, n});
            c.runs.push_back({pp->lo + r.srcOffset, off, n});
            off += n;
        }
        vkCmdCopyBuffer(up, pp->mirror, c.buffer, (uint32_t)m.size(), m.data());
        vkCmdCopyBuffer(up, pp->buffer, c.buffer, (uint32_t)g.size(), g.data());
    }
    for (const auto& [a, v] : rb_class_ranges)
        if (v.second == cls) c.ranges.push_back({a, a + v.first});
    full_barrier(up, "barrier (readback refresh check)");
    std::lock_guard lk(rbck_mu);
    rbck_pending.push_back(std::move(c));
    rbck_min.store(rbck_pending.front().value, std::memory_order_release);
}
void rbck_poll(uint64_t done) {
    std::lock_guard lk(rbck_mu);
    while (!rbck_pending.empty() && rbck_pending.front().value <= done) {
        RbCheck& c = rbck_pending.front();
        invalidate_mapped(c.alloc, c.half * 2);
        RbCheckStat& st = rbck_stat[c.cls];
        st.refreshes++;
        for (const auto& [guest, off, size] : c.runs) {
            const uint32_t* m = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(c.map) + off);
            const uint32_t* g = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(c.map) + c.half + off);
            for (uint64_t i = 0; i < size / 4; i++) {
                st.words++;
                if (m[i] == g[i]) continue;
                st.differ++;
                const uint64_t a = guest + i * 4;
                // (the key's type is the ranges' own: on Linux uint64_t is unsigned long, and a pair with ~0ull's unsigned
                // long long did not compare with them under libstdc++)
                auto it = std::upper_bound(c.ranges.begin(), c.ranges.end(), std::pair<uint64_t, uint64_t>{a, ~uint64_t(0)});
                const bool inside = it != c.ranges.begin() && a < std::prev(it)->second;
                if (!inside) continue;
                st.in_class++;
                if (g[i] == 0) st.zero_over_value++;
                else if (m[i] == 0) st.value_over_zero++;
                else st.other_over++;
            }
        }
        if (st.refreshes % 600 == 1)
            logf("vk: readback class R%d refresh check: %lld refreshes, %lld words compared, %lld differ, %lld of them inside the class's ranges "
                 "(%lld guest 0 over a mirror value, %lld guest value over mirror 0, %lld other)",
                 c.cls, (long long)st.refreshes, (long long)st.words, (long long)st.differ, (long long)st.in_class, (long long)st.zero_over_value,
                 (long long)st.value_over_zero, (long long)st.other_over);
        rbck_free.push_back(std::move(c));
        rbck_pending.pop_front();
        if (rbck_free.size() > 8) {
            destroy_buffer(rbck_free.front().buffer, rbck_free.front().alloc);
            rbck_free.erase(rbck_free.begin());
        }
    }
    rbck_min.store(rbck_pending.empty() ? ~0ull : rbck_pending.front().value, std::memory_order_release);
}
}
void memory_rb_check_poll(uint64_t done) {
    if (rbck_min.load(std::memory_order_acquire) <= done) rbck_poll(done);
}
/// Records the refresh copies into the submission's upload command buffer; true when it recorded any
bool memory_rb_refresh(VkCommandBuffer up) {
    std::lock_guard lk(pools_mu);
    static const bool each = getenv("RX_VK_RB_REFRESH_EACH") != nullptr;
    static const bool follow_stores = getenv("RX_VK_FOLLOW_STORES") != nullptr;
    const bool joined = !each && rb_joined && rb_joined == rec_epoch();
    const uint64_t seg = texture_segment();
    bool ahead_made = !follow_stores;   // (every recording ahead of this one in the queue made, and what they may write known)
    if (joined && rb_segs.epoch == rec_epoch() && seg >= rb_segs.base && seg - rb_segs.base < rb_segs.n) {
        const uint64_t k = seg - rb_segs.base;   // (a segment's: the ones before it made, and this one now)
        const uint64_t below = k < 64 ? (1ull << k) - 1 : ~0ull;
        ahead_made = ahead_made && k < 64 && (rb_segs.made & below) == below;
        if (k < 64) rb_segs.made |= 1ull << k;
    }
    if ((rb_pages.empty() && rb_exact.empty()) || !up) return false;
    // (hookshot, TICK-006) once a submission part (mirror_epoch), in its first recording. A parallel replay records a part's
    // segments, and what follows them, into recordings of their own in the same epoch, with no write-back between them: each
    // one's refresh copied the CPU's 0 over the sum the segments before it had added on the GPU. The meter read only the last
    // recording's share, the exposure rose to its maximum: fog washed out, the ground's shadows gone, in every frame
    static uint64_t done_epoch = ~0ull;   // (not 0: mirror_epoch starts at 0)
    if (done_epoch == rec_epoch()) return false;
    done_epoch = rec_epoch();
    auto written_ahead = [&](uint64_t lo, uint64_t hi) {   // (may be, by a recording ahead of this one in its submission)
        if (rb_hazards_epoch != rec_epoch()) return false;
        for (const RbHazard& h : rb_hazards)
            if (h.seg < seg && h.lo < hi && lo < h.hi) return true;
        return false;
    };
    std::map<Pool*, std::vector<VkBufferCopy>> by_pool;
    std::map<Pool*, std::vector<VkBufferCopy>> ck_by_pool[4];   // (READB2 CHECK: by class)
    for (auto it = rb_pages.begin(); it != rb_pages.end();) {
        if (it->second + 600 < rec_epoch()) { rb_spans.erase(it->first); it = rb_pages.erase(it); continue; }   // (not read for a while)
        const uint64_t g = (uint64_t)it->first << kPageShift;
        const uint32_t pgkey = it->first;
        uint32_t span_lo = 0, span_hi = 4096;   // (TICK-048, RX_VK_RB_RANGES: the bytes read of it)
        if (rb_ranges_on())
            if (const auto sp = rb_spans.find(it->first); sp != rb_spans.end()) span_lo = sp->second & 0xffff, span_hi = sp->second >> 16;
        ++it;
        auto pit = imported.upper_bound(g);
        if (pit == imported.begin()) continue;
        --pit;
        Pool& p = pit->second;
        if (g < p.lo || g >= p.hi || p.mstate != Pool::MIRROR_ON || !p.mirror) continue;
        if (!p.memory && !p.never_imported && !import_again(p, kAgainRb)) continue;   // (RX_VK_NO_HOST_IMPORT)
        const uint64_t a = std::max(g + span_lo, p.lo) - p.lo, b = std::min(g + span_hi, p.hi) - p.lo;
        if (b <= a) continue;
        if (joined && (!ahead_made || written_ahead(p.lo + a, p.lo + b))) {   // (not here: see above)
            st_rb_held++;
            continue;
        }
        by_pool[&p].push_back({a, a, b - a});
        if (!rb_class_ranges.empty())   // (READB2 CHECK: the class's pages among them)
            if (const auto cp = rb_class_pages.find(pgkey); cp != rb_class_pages.end())
                ck_by_pool[(int)(cp->second >> 62)][&p].push_back({a, a, b - a});
    }
    for (auto it = rb_class_pages.begin(); it != rb_class_pages.end();)   // (READB2 CHECK: the pages not read for a while)
        it = (it->second & ((1ull << 62) - 1)) + 600 < rec_epoch() ? rb_class_pages.erase(it) : std::next(it);
    for (auto it = rb_exact.begin(); it != rb_exact.end();) {   // (READB2, R2: the ranges themselves, as the page loop above does a page)
        if (it->second.second + 600 < rec_epoch()) { it = rb_exact.erase(it); continue; }
        const uint64_t g = it->first, n = it->second.first;
        ++it;
        auto pit = imported.upper_bound(g);
        if (pit == imported.begin()) continue;
        --pit;
        Pool& p = pit->second;
        if (g < p.lo || g >= p.hi || p.mstate != Pool::MIRROR_ON || !p.mirror) continue;
        if (!p.memory && !p.never_imported && !import_again(p, kAgainRb)) continue;
        const uint64_t a = g - p.lo, b = std::min(g + n, p.hi) - p.lo;
        if (b <= a) continue;
        if (joined && (!ahead_made || written_ahead(p.lo + a, p.lo + b))) {
            st_rb_held++;
            continue;
        }
        by_pool[&p].push_back({a, a, b - a});
    }
    if (by_pool.empty()) return false;
    for (auto& [pp, rs] : by_pool)   // (TICK-048: the mirror written there from guest memory)
        for (const VkBufferCopy& r : rs) {
            diff_gpu_wrote(pp->lo + r.dstOffset, r.size), st_rb_bytes += (int64_t)r.size;
            late_shadow_void_range(pp->lo + r.dstOffset, pp->lo + r.dstOffset + r.size);   // (TICK-053: guest memory, not a capture)
        }
    full_barrier(up);   // (after the older submissions' write-backs into guest memory and this one's other uploads)
    for (int cls = 2; cls <= 3; cls++)   // (READB2 CHECK: what this refresh is about to change in the class's pages)
        if (!ck_by_pool[cls].empty()) rbck_record(up, cls, ck_by_pool[cls]);
    {   // (TICK-021: one dispatch rather than a copy region each; RX_VK_MSYNC_SCATTER=0: copies)
        GprofSpan gp(up, "rbrefresh copies (readback pages guest -> mirror)");
        gp.items = 0;
        for (auto& [pp, rs] : by_pool) {
            st_rb_refresh += (int64_t)rs.size();
            // (hookshot) pages next to each other as one copy (~530 a frame in Hyrule Field, a copy a page)
            std::sort(rs.begin(), rs.end(), [](const VkBufferCopy& x, const VkBufferCopy& y) { return x.srcOffset < y.srcOffset; });
            size_t k = 0;
            for (size_t i = 1; i < rs.size(); i++)
                if (rs[i].srcOffset <= rs[k].srcOffset + rs[k].size)   // (adjacent, or overlapping: a range inside a page that is copied too, READB2)
                    rs[k].size = std::max(rs[k].srcOffset + rs[k].size, rs[i].srcOffset + rs[i].size) - rs[k].srcOffset;
                else rs[++k] = rs[i];
            rs.resize(k + 1);
            if (!pp->memory && pp->never_imported) {   // (RX_VK_POOL_MIRROR: guest memory through staging, into this same command buffer)
                staging_into_mirror(*pp, rs, up);
                continue;
            }
            if (scatter_add(pp->address, buffer_address(pp->mirror), rs)) continue;
            vkCmdCopyBuffer(up, pp->buffer, pp->mirror, (uint32_t)rs.size(), rs.data());
            gp.items += (int)rs.size();
            for (const VkBufferCopy& r : rs) gp.bytes += r.size;
        }
    }
    scatter_flush(up, "rbrefresh scatter (readback pages guest -> mirror, one dispatch)");
    static std::atomic<int64_t> n{0};
    if (++n % 3000 == 1)
        logf("vk: readback pages refreshed from guest memory: %lld pages so far (%lld held: may be written ahead in their submission)",
             (long long)st_rb_refresh.load(), (long long)st_rb_held.load());
    return true;
}

bool memory_pool_mirror_on() { return pool_mirror_on(); }
bool pools_mirrored() { return mirror_on(); }
BufferRef gpu_buffer(uint64_t gpu, uint64_t size, int use) {
    uint64_t avail = 0;
    if (!host->gpu_ptr(gpu, &avail) || avail < size) return {};
    const uint64_t guest = host->gpu_guest(gpu);
    if (pool_mirror_on()) {   // (RX_VK_POOL_MIRROR: a never-imported pool is read through its mirror, bound as any buffer; the GPU
        bool never = false;   // unswizzle has its CPU path instead)
        {
            std::lock_guard lk(pools_mu);
            const Pool* p = pool_of(guest, size);
            never = p && p->never_imported && !p->memory;
        }
        if (never) {
            if (use == kGpuBufferUnswizzle) return {};
            BufferRef r = gpu_buffer_bind(gpu, size, use == kGpuBufferWritten);
            if (r) {
                VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
                da.buffer = r.buffer;
                r.address = vkGetBufferDeviceAddress(dev.device, &da) + r.offset;
            }
            return r;
        }
    }
    std::lock_guard lk(pools_mu);
    Pool* p = pool_of(guest, size);
    if (!p || (!p->memory && !import_again(*p, kAgainTexture))) return {};
    if (p->last_value < rec_value_of()) p->last_value = rec_value_of();   // (in use: not given back under it, imports_give_back)
    return {p->buffer, guest - p->lo, size, p->address + (guest - p->lo)};
}

void memory_pool_flags(uint64_t gpu, uint64_t size, uint32_t flags) {
    if (mem_diag_on()) dg_made++;   // (TICK-015: the game's pools and their flags, for the write-backs left out)
    if (!size || gpu >= (1ull << 40)) return;
    cap_pool_born_now(gpu, size);   // (RX_VK_CAP_ONLY_GPU: a pool from the moment it is made)
    if (ledger_on()) ledger_pool_made(gpu, size);
    std::lock_guard lk(nvn_pools_mu);
    auto it = nvn_pools.upper_bound(gpu);
    if (it != nvn_pools.begin() && std::prev(it)->second.hi > gpu) --it;
    bool had_dropped = false, over_old = false;
    while (it != nvn_pools.end() && it->first < gpu + size) {   // (memory reused)
        had_dropped |= it->second.fin_ns != 0;
        over_old = true;
        nvn_listed.erase(it->first);
        it = nvn_pools.erase(it);
    }
    if (had_dropped) dead_rebuild_locked();   // (DEGRADE5)
    if (over_old && mem_diag_on()) dg_born_covered++;
    // (a new pool over memory an older one left out write-backs of: those GPU bytes are no one's now)
    if (!skipped_pages.empty())
        for (uint64_t q = gpu >> kPageShift; q < (gpu + size + 4095) >> kPageShift; q++) skipped_pages.erase((uint32_t)q);
    NvnPool np;
    np.hi = gpu + size, np.flags = flags;
    np.made_ns = (uint64_t)host->now_ns();
    nvn_pools[gpu] = np;
    nvn_listed[gpu] = np.hi;
    nvn_pools_gen.fetch_add(1, std::memory_order_relaxed);
}
void memory_pool_created(uint64_t gpu, uint64_t size) {
    // (RX_VK_BG_IMPORT=1 only: imported eagerly, every pool the game made, most never used by the GPU, the thread's
    // page locking stalled the game's threads (3-7 fps); chunked imports at first use are the default)
    static const bool on = getenv("RX_VK_BG_IMPORT") != nullptr;
    if (!on || !size || gpu >= (1ull << 40) || !dev.external_memory_host) return;   // (virtual pools are not imported)
    const uint64_t lo = gpu & ~(align - 1), hi = (gpu + size + align - 1) & ~(align - 1);
    std::lock_guard lk(bg_mu);
    bg_start();
    if (bg_inflight.contains(lo)) return;
    bg_inflight.emplace(lo, hi);
    bg_queue.push_back({lo, hi});
    bg_cv.notify_one();
}

// (Longshot 839a8cc4, #468) An import the GPU may still map stays "imported" until it is freed, whichever way it is on its way
// out: queued, being made, made and not yet in the table (bg_inflight, bg_ready), or given back and waiting for the GPU to be past
// it (dead_imports, evicted_pools). The host decommits pages the answer says nobody imports (FreeMemoryPages): pages under a
// buffer the GPU still reads faulted the device
struct DeadImport {
    VkBuffer buffer; VkDeviceMemory memory; uint64_t value; uint64_t bytes; std::vector<VkDeviceMemory> pieces;
    uint64_t lo = 0, hi = 0;   // (lo: where it was, for memory_guest_imported; hi, RX_VK_NO_HOST_IMPORT: a live pool's import given back: the host is told once it is freed)
    uint64_t not_before = 0;   // (retired_bound.h: freed no sooner than this submission count, a few frames after the GPU is done)
};
std::deque<DeadImport> dead_imports;
extern std::deque<std::map<uint64_t, Pool>::node_type> evicted_pools;   // (imports_give_back's, below)
int memory_guest_imported(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return 0;
    std::lock_guard lk(pools_mu);
    auto it = imported.lower_bound(hi);   // (pools by lo: those starting below hi, the last ones checked first)
    while (it != imported.begin()) {
        --it;
        if (it->second.hi > lo && it->second.memory) return 1;   // (RX_VK_NO_HOST_IMPORT: one given back is not)
        if (import_reach::beyond(live_reach, it->second.lo, lo)) break;   // (none further down reaches lo: import_reach.h)
    }
    {
        const auto walk_t0 = std::chrono::steady_clock::now();
        int found = 0;
        for (const auto& nh : retired_pools)
            if (nh.mapped().memory && nh.mapped().lo < hi && lo < nh.mapped().hi) { found = 1; break; }
        st_retired_walk_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - walk_t0).count();
        if (found) return 1;
    }
    for (const auto& nh : evicted_pools)
        if (nh.mapped().memory && nh.mapped().lo < hi && lo < nh.mapped().hi) return 1;
    for (const auto& pending : dead_imports)
        if (pending.lo < hi && lo < pending.lo + pending.bytes) return 1;

    // The worker imports outside pools_mu. It moves a range from inflight to ready under bg_mu;
    // bg_drain moves it from ready to the active map while holding pools_mu.
    std::lock_guard bg_lock(bg_mu);
    for (const auto& [start, end] : bg_inflight)
        if (start < hi && lo < end) return 1;
    for (const auto& [start, p] : bg_ready)
        if (start < hi && lo < p.hi) return 1;
    return 0;
}

bool mirror_make(Pool& pool);   // (below)
/// The mirrored pools, for the submit-time capture (memory_capture_submit) (pools_mu held)
void publish_cap_ranges() {
    std::vector<std::pair<uint64_t, uint64_t>> v;
    for (const auto& [lo, pool] : imported)
        if (pool.mstate == Pool::MIRROR_ON || pool.was_mirrored) v.push_back({pool.lo, pool.hi});
    std::lock_guard lk(cap_ranges_mu);
    if (cap_union_share() && v == cap_ranges) {   // (DEGRADE5: the same list again: no new version)
        if (mem_diag_on()) dg_pub_same++;
        return;
    }
    cap_ranges.swap(v);
    cap_ranges_ver++;
    if (mem_diag_on()) dg_ver_pub++;
}
// (EvilOOT, 11-07) the game's own memory pool holding a GPU address (below 1 TB, where the address is the guest's), not the
// import that happens to cover it: imports are 16 MB chunks around what was bound, and since upstream 1c7c9c7 only around
// the bound range, so the pool's end was a chunk's end: the pointer tables of the task and mesh stages (whole pools) and the
// bare entries stopped there, the grass's programs read their records 12-18 MB further on as 0 and culled every blade
static bool game_pool_of(uint64_t gpu, uint64_t& lo, uint64_t& hi) {   // (pools_mu held)
    if (gpu >= (1ull << 40) || guest_pools.empty()) return false;
    auto it = std::upper_bound(guest_pools.begin(), guest_pools.end(), gpu, [](uint64_t a, const GuestPool& p) { return a < p.lo; });
    if (it == guest_pools.begin()) return false;
    --it;
    if (gpu < it->lo || gpu >= it->hi) return false;
    lo = it->lo, hi = it->hi;
    return true;
}
/// True when gpu sits in [lo, hi) and that span was cached from the guest-pool table this generation still is.
bool guest_span_covers(uint64_t gpu, uint64_t lo, uint64_t hi, uint64_t cached_gen, uint64_t gen) {
    return cached_gen == gen && lo < hi && gpu >= lo && gpu < hi;
}
struct GuestSpan { uint64_t lo = 1, hi = 0, gen = 0; };
thread_local GuestSpan guest_span;
bool guest_span_cached(uint64_t gpu, uint64_t* lo, uint64_t* hi) {
    static const bool imported_only = getenv("RX_VK_POOL_END_IMPORTED") != nullptr;   // (A/B: the import's end, as before)
    if (imported_only || gpu >= (1ull << 40)) return false;
    const uint64_t gen = guest_pools_gen.load(std::memory_order_relaxed);
    if (!guest_span_covers(gpu, guest_span.lo, guest_span.hi, guest_span.gen, gen)) return false;
    *lo = guest_span.lo;
    *hi = guest_span.hi;
    return true;
}
void guest_span_store(uint64_t lo, uint64_t hi) {   // (pools_mu held: the generation matches the table just read)
    guest_span = {lo, hi, guest_pools_gen.load(std::memory_order_relaxed)};
}
uint64_t gpu_pool_end(uint64_t gpu) {
    uint64_t lo, hi;
    // (storage-buffer tables ask this per entry, and the entries of one table sit in one pool: the locked lookup of a
    // pool was ~8% of replay time before buffer binds cached it)
    if (guest_span_cached(gpu, &lo, &hi)) return hi;
    ParLock plk;   // (before pools_mu, always)
    std::lock_guard lk(pools_mu);
    static const bool imported_only = getenv("RX_VK_POOL_END_IMPORTED") != nullptr;   // (A/B: the import's end, as before)
    if (!imported_only && game_pool_of(gpu, lo, hi)) {
        guest_span_store(lo, hi);
        return hi;
    }
    const Pool* p = pool_of(gpu, 1);
    return p ? p->hi : 0;
}
uint64_t gpu_pool_start(uint64_t gpu) {   // (EvilOOT) where it begins
    uint64_t lo, hi;
    if (guest_span_cached(gpu, &lo, &hi)) return lo;
    ParLock plk;
    std::lock_guard lk(pools_mu);
    static const bool imported_only = getenv("RX_VK_POOL_END_IMPORTED") != nullptr;
    if (!imported_only && game_pool_of(gpu, lo, hi)) {
        guest_span_store(lo, hi);
        return lo;
    }
    const Pool* p = pool_of(gpu, 1);
    return p ? p->lo : 0;
}

// (pools leaving, a mirror made, or the next submission: a remembered read binding is looked up again)
uint64_t gpu_bind_stamp() {
    return pools_gen.load(std::memory_order_relaxed) ^ (rec_epoch() * 0x9E3779B97F4A7C15ull);
}

uint32_t bind_slot(uint64_t guest, uint64_t size) {
    // (a page-aligned range's low bits are zero: fold the rest in, or every one of them lands in one slot)
    uint64_t h = guest ^ (size * 0x9E3779B97F4A7C15ull);
    h *= 0x9E3779B97F4A7C15ull;
    h ^= h >> 32;
    h ^= h >> 16;
    return (uint32_t)(h & 255u);
}

bool bind_memo_hit(uint64_t guest, uint64_t size, uint64_t stamp, uint64_t cached_guest, uint64_t cached_size,
                   uint64_t cached_stamp, int has_buffer) {
    return has_buffer && size && guest == cached_guest && size == cached_size && stamp == cached_stamp;
}

struct BindMemo {
    uint64_t guest = 0, size = 0, stamp = 0;
    BufferRef ref{};
};
thread_local BindMemo bind_memo[256];

// ---- (CRASH3) a guessed written range: a bare storage-table entry's first 64 bytes (vk_draw.cpp) ----
// The v0.4.3 crash family in the module jobs' destroy path (docs/research/crash2-module-worker-family.md): such a head was
// copied whole from the mirror into guest memory after every submission that bound it, whether the GPU wrote it or not. A
// table entry can be a stale pointer into memory the game's heap has since given to CPU objects (the programs do not write
// through it): the copy put the bytes as the mirror's sync had read them back over the CPU's newer writes (heap chunk
// headers, object fields), and a later free or destroy read the bad pointer. Now such ranges go through staging and are
// written by the CPU once the submission is done: guest memory is read at the binding (the snapshot, what the mirror's sync
// took), and only the words the GPU changed (the mirror's differ from the snapshot) that the CPU did not (guest memory still
// equals it) are written: never over a CPU write. (A first form, left out whenever the CPU had written the page since the
// mirror's sync, wrote none in a 480 s run: the heap's pages are written all the time.) RX_VK_WB_GUESS_CHECKED=0: copied whole
// on the GPU, as before
bool wb_guess_checked_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_WB_GUESS_CHECKED");
        const bool v = !e || atoi(e) != 0;
        logf("vk: a bare storage entry's guessed written head is written back %s (RX_VK_WB_GUESS_CHECKED)",
             v ? "checked, once its submission is done, never over a CPU write" : "whole on the GPU, as before");
        return v;
    }();
    return on;
}
thread_local bool tl_bind_guess = false;
// (the guessed ranges' snapshots, this submission's (MemSub::guess_snaps, through lists()): taken at the first binding, right after the
// mirror's sync; pools_mu held, emptied with the write-backs)
void guess_snap_take(Pool* p, uint64_t lo, uint64_t hi) {
    static uint8_t* const base = host->guest_base ? host->guest_base() : nullptr;
    if (!base || hi <= lo) return;
    auto [it, made] = lists().guess_snaps.try_emplace({p, lo});
    if (!made && it->second.size() >= hi - lo) return;   // (the first binding's: the closest to the sync)
    it->second.assign(base + p->lo + lo, base + p->lo + hi);
}
BufferRef gpu_buffer_bind_guess(uint64_t gpu, uint64_t size) {
    tl_bind_guess = true;
    const BufferRef r = gpu_buffer_bind(gpu, size, true);
    tl_bind_guess = false;
    return r;
}

bool cap_excl_note_all() {   // (RX_VK_CAP_EXCL_NOTE_ALL=1: the left-out ranges' note at every binding, as before 1 Dec 2026)
    static const bool v = getenv("RX_VK_CAP_EXCL_NOTE_ALL") && atoi(getenv("RX_VK_CAP_EXCL_NOTE_ALL")) != 0;
    return v;
}
BufferRef gpu_buffer_bind_main(uint64_t gpu, uint64_t size, bool written);   // (below)
namespace {
thread_local uint64_t tl_probe_key = 0;
const char* probe_prefix() {
    static const char* v = getenv("RX_VK_BIND_PROBE");
    return v && *v ? v : nullptr;
}
}   // namespace
bool bind_probe_begin(uint64_t key) {
    const char* pre = probe_prefix();
    if (!pre) return false;
    char hex[20];
    snprintf(hex, sizeof hex, "%016llx", (unsigned long long)key);
    if (strncmp(hex, pre, strlen(pre)) != 0) return false;
    tl_probe_key = key;
    return true;
}
void bind_probe_end() { tl_probe_key = 0; }
// (the probe's line: once for each distinct pool, kind and direction, then again at the 1000th and the 100000th time)
static void bind_probe_log(uint64_t gpu, uint64_t size, bool written, const BufferRef& r) {
    const uint64_t guest = gpu >= (1ull << 40) ? host->gpu_guest(gpu) : gpu;
    static std::mutex mu;
    static std::map<std::tuple<uint64_t, int, bool, bool>, int64_t> seen;
    const Pool* p = nullptr;
    {
        std::lock_guard lk(pools_mu);
        p = pool_of(guest, size);
    }
    int kind = 3;   // other: a stream copy, staging, a capture buffer
    if (p && r.buffer && r.buffer == p->mirror) kind = 1;
    else if (p && r.buffer && r.buffer == p->buffer) kind = 0;
    else if (!r.buffer) kind = 4;
    std::lock_guard lk(mu);
    const int64_t n = ++seen[{p ? p->lo : 0, kind, written, p ? p->mstate == Pool::MIRROR_ON : false}];
    if (n != 1 && n != 1000 && n != 100000) return;
    static const char* const kn[] = {"IMPORT of guest memory (host memory, reached over the bus)", "MIRROR (device buffer)", "?", "OTHER (stream copy, staging or capture buffer)", "NOT BOUND"};
    uint32_t flags = 0;
    if (kind == 1) flags = vma_alloc_flags(p->mirror_alloc);
    logf("vk: bind-probe prog %016llx: %s %#llx+%#llx (%llu bytes) -> %s%s; pool %#llx..%#llx (%llu MB) mirror-state %d lazy-held %d gpu-written %d; memory flags %#x (device-local %d, host-visible %d), seen %lld",
         (unsigned long long)tl_probe_key, written ? "WRITTEN" : "read", (unsigned long long)guest, (unsigned long long)size, (unsigned long long)size,
         kn[kind], r.buffer ? "" : "", p ? (unsigned long long)p->lo : 0ull, p ? (unsigned long long)p->hi : 0ull,
         p ? (unsigned long long)((p->hi - p->lo) >> 20) : 0ull, p ? (int)p->mstate : -1, p ? (int)p->lazy_held : -1,
         p ? (int)p->gpu_written : -1, flags, (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0, (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0,
         (long long)n);
}
BufferRef gpu_buffer_bind(uint64_t gpu, uint64_t size, bool written) {
    const BufferRef r = gpu_buffer_bind_main(gpu, size, written);
    if (__builtin_expect(tl_probe_key != 0, 0)) bind_probe_log(gpu, size, written, r);
    return r;
}
BufferRef gpu_buffer_bind_main(uint64_t gpu, uint64_t size, bool written) {
    if (written) texture_gpu_wrote(gpu, size);
    if (written) rbring_note_written(gpu >= (1ull << 40) ? host->gpu_guest(gpu) : gpu, size);   // (STEP1, HL_RB_LAG)
    if (written && size == 0x3980) ot_note_r4_writer();   // (FLASH2: the culling results' writer's place in its frame, for the order thread's precise wait)
    if (written && (size == 0x3980 || size == 0x9b040 || size == 0x8b040 || size == 0x44b040 || size == 0x1b580))
        r4map_note_write(gpu >= (1ull << 40) ? host->gpu_guest(gpu) : gpu, size);   // (ORDER2, RX_VK_ORDER_R4_MAP: logging only)
    if (written) rbearly_note_written(gpu >= (1ull << 40) ? host->gpu_guest(gpu) : gpu, size);   // (ORDER2, RX_VK_RB_EARLY: an overlap taints a served range)
    if (written && rbwho_on()) rbwho_write(gpu >= (1ull << 40) ? host->gpu_guest(gpu) : gpu, size);
    if (cap_records_drop()) cap_dead_touch(gpu >= (1ull << 40) ? host->gpu_guest(gpu) : gpu);   // (DEGRADE5)
    if (cap_dead_diag()) cap_dead_note(gpu >= (1ull << 40) ? host->gpu_guest(gpu) : gpu, size, written);   // (DEGRADE5)
    // (below 1 TB a GPU address is the guest address itself, and a pool holds the whole range or nothing: the host's
    // two translations are for the virtual pools above)
    uint64_t guest = gpu;
    if (gpu >= (1ull << 40)) {
        uint64_t avail = 0;
        if (!host->gpu_ptr(gpu, &avail) || avail < size) return {};
        guest = host->gpu_guest(gpu);
    }
    ledger_mark(guest, size, (uint16_t)(ledger_use | (written ? kUseGpuWrite : 0)));   // (RX_VK_LEDGER: what this memory is used for)
    // (the same read, while that stamp still stands: the buffer and the offset are the ones found before. a miss
    // runs the lookup below, including a mirror sync, and remembers what it returned. a write is not remembered)
    auto remember = [&](BufferRef ref) {
        if (!written && ref.buffer != VK_NULL_HANDLE && size)
            bind_memo[bind_slot(guest, size)] = BindMemo{guest, size, gpu_bind_stamp(), ref};
        return ref;
    };
    if (!written) {
        const BindMemo& m = bind_memo[bind_slot(guest, size)];
        if (cap_excl_note_all() && cap_only_gpu()) cap_excl_note(gpu, size, "a buffer binding", __builtin_return_address(0));
        if (bind_memo_hit(guest, size, gpu_bind_stamp(), m.guest, m.size, m.stamp, m.ref.buffer != VK_NULL_HANDLE))
            return m.ref;
    }
    // (REFONTE, 1 Dec 2026) the left-out ranges' note is a diagnosis (a count, and the first forty logged): it ran before the memo, at
    // every binding, about ten a draw on every recording thread, two searches of the left-out list each (cap_excl_hit and
    // cap_excl_note: 5.3 % of the renderer threads' running samples in the Market on an RTX 3050 / i5-10400F). A binding the memo
    // answers is the same range under the same stamp as the one that was noted when it was remembered, so it is noted once a stamp
    // (a submission), not once a binding; the count in the capture's line is of those. RX_VK_CAP_EXCL_NOTE_ALL=1: at every binding
    if (cap_only_gpu() && !(cap_excl_note_all() && !written)) cap_excl_note(gpu, size, written ? "a buffer binding (written)" : "a buffer binding", __builtin_return_address(0));
    // (a read binding of a pool this thread found before and whose mirror is in use this submission or that has none,
    // without the lock: every thread's, the replay thread's too (each draw binds several uniform buffers: the pool's
    // lookup under the lock was ~8% of the replay's time in a race); the rest under it, as below)
    const bool par = par_active.load(std::memory_order_relaxed);
    TlPool& tl = tl_pool_entry(guest);
    if (par_stats_on && par)
        par_why(written ? PW_BIND_WRITTEN : !tl.p ? PW_BIND_NO_TL : tl.gen != pools_gen.load(std::memory_order_relaxed) ? PW_BIND_TL_GEN
                : !(guest >= tl.p->lo && guest <= tl.p->hi) ? PW_BIND_TL_RANGE
                : !(size <= tl.p->hi - guest) ? PW_BIND_SIZE
                : (!mirror_on() || !mirror_upload || tl.p->mstate == Pool::MIRROR_REFUSED || tl.p->mstate == Pool::MIRROR_WANTED) ? PW_COUNT
                : tl.p->mstate != Pool::MIRROR_ON ? PW_BIND_MIRROR_STATE : tl.p->synced_epoch != rec_epoch() ? PW_BIND_SYNC_EPOCH
                : tl.p->sync_seg > texture_segment() ? PW_BIND_SYNC_SEG : PW_COUNT);
    if (!written && tl.p && tl.gen == pools_gen.load(std::memory_order_relaxed) && guest >= tl.p->lo &&
        guest <= tl.p->hi && size <= tl.p->hi - guest) {   // (hookshot: no wrap-around for a huge size, as pool_of)
        Pool* p = tl.p;
        const uint64_t off = guest - p->lo;
        if (p->last_value < rec_value_of()) p->last_value = rec_value_of();
        __atomic_fetch_add(&p->heat, Pool::heat_of(size), __ATOMIC_RELAXED);   // (longshot: mirrors_by_heat)
        if ((!mirror_on() || !mirror_upload || p->mstate == Pool::MIRROR_REFUSED || p->mstate == Pool::MIRROR_WANTED) &&
            p->buffer) {   // (RX_VK_NO_HOST_IMPORT: a pool without its import goes the locked way, to be imported again)
            if (p->lazy_held) st_lazy_direct.fetch_add(1, std::memory_order_relaxed);   // (a diagnostic: guest memory without the GPU writes left in the mirror)
            if (mirror_on()) st_direct_fast.fetch_add(1, std::memory_order_relaxed), st_direct_fast_bytes.fetch_add((int64_t)size, std::memory_order_relaxed);
            return remember({p->buffer, off, size, 0});
        }
        if (p->mstate == Pool::MIRROR_ON && pool_synced_for(*p, rec_epoch(), texture_segment()))
            return remember({p->mirror, off, size, 0});
    }
    ParLock plk;   // (before pools_mu, always: a mirror sync records into the shared upload command buffer)
    std::lock_guard lk(pools_mu);
    {   // (hookshot, smoothness: import_in_background above. Reads up to 4 MB; not in a parallel replay's segment)
        static const bool async_import = [] { const char* e = getenv("RX_VK_ASYNC_IMPORT"); return e && atoi(e) != 0; }();
        if (async_import && !written && !par && size <= (4u << 20) && guest < (1ull << 40) &&
            !(last_pool && guest >= last_pool->lo && guest + size <= last_pool->hi) && import_in_background(guest, size)) {
            uint64_t avail = 0;
            const uint8_t* src = host->gpu_ptr(gpu, &avail);
            if (src && avail >= size)
                if (const BufferRef r = stream_copy(src, size)) {
                    st_async_copies++;
                    return r;
                }
        }
    }
    Pool* p = pool_of(guest, size);
    if (!p) return {};
    tl = {p, pools_gen.load(std::memory_order_relaxed)};
    if (p->last_value < rec_value_of()) p->last_value = rec_value_of();
    __atomic_fetch_add(&p->heat, Pool::heat_of(size), __ATOMIC_RELAXED);   // (longshot: mirrors_by_heat)
    const uint64_t off = guest - p->lo;
    if (!mirror_on() || !mirror_upload || p->mstate == Pool::MIRROR_REFUSED) {
        if (p->never_imported && !p->memory) st_pm_why[!mirror_upload ? 0 : 1]++;   // (RX_VK_POOL_MIRROR: why imported)
        if (!p->memory && !import_again(*p, kAgainBind)) return {};   // (RX_VK_NO_HOST_IMPORT)
        if (p->lazy_held) st_lazy_direct.fetch_add(1, std::memory_order_relaxed);
        if (mirror_on()) { auto& e = direct_by_pool[p->lo]; e.first++, e.second = mirror_upload ? (int)p->mstate : 9; direct_bytes_by_pool[p->lo] += size; }
        return remember({p->buffer, off, size, 0});
    }
    // (a pool's mirror is made at its first binding, in this part's uploads: bound in guest memory until the next
    // submission, the GPU read it there while the game's threads wrote it for their next frames, and a pass that drew
    // over the moment a write landed came out in two (shadows dark below a line for a frame, the line moving; a new
    // pool every so many frames as the per-frame data moves on). Not when this part already wrote it in guest memory:
    // the copy at the part's start would miss that. Not in a parallel replay's segment either: its copy goes into the
    // uploads of the segment whose worker bound the pool first, which need not be the first in the queue. A segment
    // before it found the mirror in the page table and read it unfilled (houses, rocks and bushes missing, geometry
    // torn, the more the segments the worse; #994 with RX_VK_PARALLEL). RX_VK_MIRROR_DEFER=1: at the next submission, as before)
    static const bool defer = getenv("RX_VK_MIRROR_DEFER") != nullptr;
    // (RX_VK_POOL_MIRROR: a never-imported pool has nothing else the GPU can read, so in a parallel segment too, recorded into the
    // earliest open segment's init command buffer: no segment has bound it yet (a binding without a mirror imports it), and every
    // segment's init is submitted before its uploads)
    const bool pm_par = par && p->never_imported && !p->memory;
    bool made = false;
    if (p->mstate == Pool::MIRROR_NONE && !defer && (!par || pm_par) && p->direct_write_epoch != rec_epoch()) {
        void* redirect = pm_par ? upload_to_earliest_begin() : nullptr;
        made = mirror_make(*p);
        if (redirect) upload_to_earliest_end(redirect);
    }
    if (made) {
        publish_cap_ranges();
        static int64_t made_now;
        if (++made_now % 200 == 1)
            logf("vk: pool %#llx (%llu MB): mirror made at its first binding (%lld so)", (unsigned long long)p->lo,
                 (unsigned long long)((p->hi - p->lo) >> 20), (long long)made_now);
    }
    if (p->mstate == Pool::MIRROR_NONE) {   // (made at the next submission's start)
        p->mstate = Pool::MIRROR_WANTED;
        mirror_wanted.push_back(p);
    }
    if (p->mstate != Pool::MIRROR_ON) {
        if (written) p->gpu_written = true;
        if (p->never_imported && !p->memory)   // (RX_VK_POOL_MIRROR: why no mirror now: a parallel segment, deferred, written here, refused)
            st_pm_why[par ? 2 : defer ? 3 : p->direct_write_epoch == rec_epoch() ? 4 : 5]++;
        if (!p->memory && !import_again(*p, written ? kAgainWrite : kAgainBind)) return {};   // (RX_VK_NO_HOST_IMPORT)
        auto& e = direct_by_pool[p->lo];
        e.first++, e.second = (int)p->mstate;
        direct_bytes_by_pool[p->lo] += size;
        if (written) p->direct_write_epoch = rec_epoch();
        if (written && size <= (1u << 20))   // (EvilBoyce: GPU results written in place; small ones: the readbacks are)
            wb_pages_note(p->lo + off, p->lo + std::min(off + size, p->hi - p->lo), rec_value_of());
        return remember({p->buffer, off, size, 0});
    }
    if (written) {   // (RX_VK_NO_HOST_IMPORT: its write-backs go through the import: kept from now on)
        p->gpu_written = true;
        // (RX_VK_POOL_MIRROR: a never-imported pool's go through staging, memory_end_submission)
        if (!p->memory && !p->never_imported && !import_again(*p, kAgainWrite)) return {};
    }
    if (!pool_synced_for(*p, rec_epoch(), texture_segment())) mirror_sync(*p);
    if (written) {
        // (hookshot, 11-10) RX_VK_WB_MAX_KB=<KB>: bindings larger than that do not queue a write-back. OoT writes
        // tens of MB of culling lists and per-frame buffers through the GPU that the CPU never reads; copying them
        // back was most of a submit's memory sync (issue 384: 68 MB a frame, 7 ms of the GPU's time, and
        // RX_VK_NO_WRITEBACK took an RTX 4080 from 45 to 57 fps). Small results the CPU does read (the exposure
        // meter and the like) stay copied. 0 or unset: every written binding, as before.
        static const uint64_t wb_max = [] {
            const char* e = getenv("RX_VK_WB_MAX_KB");
            const uint64_t kb = e ? (uint64_t)std::max(0, atoi(e)) : 0;
            if (kb) logf("vk: write-backs only of written bindings up to %llu KB (RX_VK_WB_MAX_KB)", (unsigned long long)kb);
            return kb << 10;
        }();
        // (EXPO1, a test: HL_RB_TEST_DIRECT, vk_rbring.cpp) one binding of an exposure-meter block goes to guest memory directly, as a
        // binding of a pool with no mirror does (the direct path above): what made the meter freeze, on purpose
        if (p->buffer && p->memory && size == 0x1040 && rbring_test_direct(guest, size)) {
            p->direct_write_epoch = rec_epoch();
            wb_pages_note(p->lo + off, p->lo + std::min(off + size, p->hi - p->lo), rec_value_of());
            return {p->buffer, off, size, 0};
        }
        // (CRASH3) a guessed range: guest memory as the mirror's sync just took it, for its checked write-back
        if (tl_bind_guess && wb_guess_checked_on()) guess_snap_take(p, off, std::min(off + size, p->hi - p->lo));
        // (STEP1, HL_RB_LAG) a range the CPU reads back that the readback ring stages: no write-back, the submission's end copies it
        // (ORDER2, RX_VK_RB_EARLY) a served range's copy behind this binding's dispatch: its write-back is left out (the reads write it)
        const bool early = rbearly_bind(guest, size, p->mirror, off);
        if (!early && (!wb_max || size <= wb_max) && !rbring_stage_bind(guest, size, p->mirror, off, lists().rb))
            lists().writebacks.push_back({p, off, std::min(off + size, p->hi - p->lo), tl_bind_guess && wb_guess_checked_on()});
        diff_gpu_wrote(p->lo + off, std::min(off + size, p->hi - p->lo) - off);   // (TICK-048)
        rb_hazard_locked(p->lo + off, p->lo + std::min(off + size, p->hi - p->lo));   // (memory_rb_refresh)
    }
    return remember({p->mirror, off, size, 0});
}

// ---- mirrors given back ----
// A mirror was never freed: the retired pools' stayed (every pool remade larger, or taken in by a larger one, kept
// its VRAM), and pools the game no longer used kept theirs until the mirrors' budget was full; the pools after that
// stayed in system memory for good (the GPU read them over PCIe). Now a retired pool's mirror goes once the GPU is done
// with the submissions that bound it; a mirror not bound for kIdleEpochs submissions goes when a wanted one does not
// fit, or after kLongIdle; and a pool refused for the budget is tried again when it is next bound.
constexpr uint64_t kIdleEpochs = 600, kLongIdle = 6000;
// (TICK-057) the idle mirrors given back by why, the ones made again soon after, and RX_VK_MIRROR_STICKY (mirrors_give_back)
int64_t st_freed_tight = 0, st_freed_budget = 0, st_freed_long = 0, st_remade = 0, st_sticky_kept = 0;
uint64_t st_remade_bytes = 0;
bool mirror_sticky_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_MIRROR_STICKY");
        const bool v = !e || atoi(e) != 0;
        logf("vk: mirrors made again soon after going: %s (RX_VK_MIRROR_STICKY)", v ? "kept against the VRAM rule" : "given back as before");
        return v;
    }();
    return on;
}
int64_t st_mirrors_freed = 0;
uint64_t st_mirror_bytes_freed = 0;
// (hookshot) A freed mirror's buffer is destroyed only once the GPU is past everything recorded until then. Its pool's
// last_value counts the draws and dispatches that bound it, not the shaders that reach it through the guest page table:
// a culling or fog compute pass already running read a mirror destroyed under it (device lost in 53caac5f and ee7764a6,
// issues 132 and 195, AMD after a scene change). The table goes back to guest memory at once, as before
struct DeadMirror { VkBuffer buffer; VmaAllocation alloc; uint64_t value; };
std::atomic<int> mirror_reads{0};   // (HL_MEM_DROP_POOLS: copies out of a mirror under way, memory_mirror_read)
std::deque<DeadMirror> dead_mirrors;
// A retired pool's import, given back the same way. Each import is a userptr buffer object to amdgpu, and RADV lists every
// buffer object in every submission (buffer device addresses): the kernel checks every page of every userptr object at each
// DRM_IOCTL_AMDGPU_CS. Retired pools were never given back, so the pages it checked only grew with each pool merge: in Kokiri
// Forest ~1.3 GB of imports, 15-45 ms a submission (3-4 fps on an RX 7800 XT with 11 ms of GPU time; issues 312, 413). Its
// table entries went at its retirement, and its mirror goes before (mstate), so once the GPU is past retired_value nothing
// reaches it. The node stays (pointers to it are kept elsewhere); only its buffer and memory go. RX_VK_KEEP_RETIRED=1: kept
uint64_t st_retired_imports_freed = 0, st_retired_import_bytes_freed = 0;
void import_unpinned(uint64_t lo, uint64_t hi);   // (below)
void reap_mirrors() {   // (pools_mu held)
    // (a mirror read back for the drop policy (memory_mirror_read) is not destroyed under its copy)
    while (!dead_mirrors.empty() && dead_mirrors.front().value <= mem_completed && !mirror_reads.load()) {
        if (getenv("RX_VK_LOG_ADDR")) {
            VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            da.buffer = dead_mirrors.front().buffer;
            logf("vk: addr mirror freed at gpu %#llx (value %llu, completed %llu)", (unsigned long long)vkGetBufferDeviceAddress(dev.device, &da),
                 (unsigned long long)dead_mirrors.front().value, (unsigned long long)mem_completed);
        }
        release_texel_buffer_views(dead_mirrors.front().buffer);   // (RX_VK_POOL_MIRROR: texel views are made over mirrors too)
        destroy_buffer(dead_mirrors.front().buffer, dead_mirrors.front().alloc);
        dead_mirrors.pop_front();
    }
    while (!dead_imports.empty() && dead_imports.front().value <= mem_completed && rec_epoch() >= dead_imports.front().not_before) {
        destroy_import_buffer(dead_imports.front().buffer);
        vkFreeMemory(dev.device, dead_imports.front().memory, nullptr);
        pinned_sub(dead_imports.front().bytes);
        for (VkDeviceMemory m : dead_imports.front().pieces) vkFreeMemory(dev.device, m, nullptr);
        if (dead_imports.front().hi) import_unpinned(dead_imports.front().lo, dead_imports.front().hi);
        else st_retired_imports_freed++, st_retired_import_bytes_freed += dead_imports.front().bytes;
        dead_imports.pop_front();
    }
}
// ---- (HeyListen, 2026-11-14) RX_VK_POOL_MIRROR=1 (default 0): a mirror per pool, the pool never imported ----
// The import (VK_EXT_external_memory_host) pins the game's pages: in the owner's play10 session 3.85 GB of imports held the live
// pools in RAM (2.62 GB) and 1.13 GB of memory no pool covers (the 16 MB chunks' reach), which neither cold pages nor the drop can
// take (the substrate refuses a granule ever imported). Here a pool the GPU reads as a buffer gets a table entry with no import, cut
// to the game's pool; its mirror is made at its first binding and filled from guest memory through a host-visible staging buffer
// (a CPU copy on the replay's thread, then a GPU copy into the mirror, in the uploads of the recording); the pages the CPU writes
// later come from the captures as before, and the "live" ones (no kept capture holds them) through staging too. What still
// imports (counted by why, the pool then marked imported for good): a binding while the pool has no mirror and none can be made
// now (the mirrors' budget, a parallel segment, RX_VK_MIRROR_DEFER), a binding for writing (its write-backs go through the import;
// the staged write-back is the next step), readback refreshes and texel views over the pool. Never-imported mirrors are not given
// back as idle (the GPU would have nothing to read there). RX_VK_POOL_MIRROR_CHECK=1 compares mirrors with guest memory (below).
void pool_mirror_check_start();   // (RX_VK_POOL_MIRROR_CHECK: at the end of this file)
extern int64_t st_sw_runs, st_sw_bytes, st_sw_pages_written, st_sw_pages_cpu, st_sw_pages_dead, st_sw_pages_same;   // (the staged write-backs: below)
namespace {   // (with their declarations at the top)
bool pool_mirror_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_POOL_MIRROR");
        const bool on = e && atoi(e) != 0 && mirror_on();
        if (on) logf("vk: a mirror per pool, the pool never imported (RX_VK_POOL_MIRROR=1)");
        return on;
    }();
    return v;
}
/// The runs [srcOffset, +size) of p's guest memory copied into its mirror at dstOffset, through a staging buffer freed once the
/// GPU is past this recording (pools_mu held). False when no staging buffer could be made
bool staging_into_mirror(Pool& p, std::vector<VkBufferCopy>& runs, VkCommandBuffer cmd) {
    if (!cmd) cmd = upload_command_buffer();
    uint64_t total = 0;
    for (const VkBufferCopy& r : runs) total += r.size;
    if (!total || !p.mirror) return false;
    // (the buffers are kept and taken again once the GPU is past their copies: a fill or a sync made one and freed it every time,
    // ~200 a second with the live pages and the readback refreshes; up to 32 spares and 128 MB)
    struct UpStage { VkBuffer buf; VmaAllocation alloc; void* map; uint64_t cap, value; };
    static std::mutex up_mu;
    static std::deque<UpStage> in_flight;
    static std::vector<UpStage> spare;
    VkBuffer sb = VK_NULL_HANDLE;
    VmaAllocation sa = nullptr;
    void* map = nullptr;
    uint64_t cap = 0;
    {
        std::lock_guard uk(up_mu);
        while (!in_flight.empty() && in_flight.front().value <= mem_completed) spare.push_back(in_flight.front()), in_flight.pop_front();
        uint64_t held = 0;
        for (const UpStage& u : spare) held += u.cap;
        while (!spare.empty() && (spare.size() > 32 || held > (128ull << 20))) held -= spare.front().cap, destroy_buffer(spare.front().buf, spare.front().alloc), spare.erase(spare.begin());
        size_t best = spare.size();
        for (size_t k = 0; k < spare.size(); k++)
            if (spare[k].cap >= total && (best == spare.size() || spare[k].cap < spare[best].cap)) best = k;
        if (best < spare.size()) {
            sb = spare[best].buf, sa = spare[best].alloc, map = spare[best].map, cap = spare[best].cap;
            spare.erase(spare.begin() + (std::ptrdiff_t)best);
        }
    }
    if (!sb) {
        MemKindScope mem_kind_(MemKind::Staging);
        cap = std::max<uint64_t>(total, 1ull << 20);
        if (!create_buffer(cap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, sb, sa, &map) || !map) {
            if (sb) destroy_buffer(sb, sa);
            return false;
        }
    }
    std::vector<VkBufferCopy> out;
    out.reserve(runs.size());
    uint64_t at = 0;
    for (const VkBufferCopy& r : runs) {
        if (!host->gpu_read(p.lo + r.srcOffset, static_cast<uint8_t*>(map) + at, r.size))
            std::memset(static_cast<uint8_t*>(map) + at, 0, r.size);
        out.push_back({at, r.dstOffset, r.size});
        at += r.size;
    }
    flush_mapped(sa, total);
    {
        GprofSpan gp(cmd, "pool mirror copies (guest memory through staging -> mirror)");
        gp.items = (int)out.size(), gp.bytes = total;
        vkCmdCopyBuffer(cmd, sb, p.mirror, (uint32_t)out.size(), out.data());
    }
    {
        std::lock_guard uk(up_mu);
        in_flight.push_back({sb, sa, map, cap, rec_value_of()});   // (taken again once the GPU is past this recording)
    }
    st_pm_live_bytes += (int64_t)total;
    return true;
}
void pool_mirror_log() {   // (pools_mu held; every 1200 mirror epochs)
    static uint64_t at;
    if (!pool_mirror_on()) return;
    pool_mirror_check_start();
    {   // (B4, HL_MEM_DROP_POOLS, host/hl_drop.c: a never-imported pool whose mirror's fill is done and that the GPU never wrote is a
        // candidate for the drop: its cold granules compared with the mirror read back, dropped into the spill if equal. Nothing pins
        // them: no import. Told once a mirror; an exe without the export: nothing)
        using Held = void (*)(uint64_t, uint64_t);
        static const Held held = (Held)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_mirror_held");
        if (held)
            for (auto& [lo, p] : imported)
                if (p.never_imported && !p.memory && p.mstate == Pool::MIRROR_ON && !p.gpu_written && !p.held_told &&
                    p.fill_value <= mem_completed) {
                    held(p.lo, p.hi);
                    p.held_told = true, st_pm_held++, st_pm_held_bytes += (int64_t)(p.hi - p.lo);
                }
    }
    if (rec_epoch() - at < 1200) return;
    at = rec_epoch();
    size_t never = 0, imported_n = 0;
    uint64_t never_b = 0, imp_b = 0;
    for (const auto& [lo, p] : imported) {
        if (p.never_imported) never++, never_b += p.hi - p.lo;
        if (p.memory) imported_n++, imp_b += p.hi - p.lo;
    }
    logf("vk: pools mirrored, never imported (RX_VK_POOL_MIRROR): %zu now (%llu MB), %lld made; fills %lld (%lld MB), live pages %lld MB, "
         "through staging; imported after all, by why: bind %lld, written %lld, sync %lld, mirror made %lld, readback %lld, texture %lld, "
         "mirror freed %lld, write-back %lld; imports live %zu (%llu MB); bindings imported as: no recording %lld, refused %lld, a "
         "parallel segment %lld, deferred %lld, written in guest memory this part %lld, the mirror not made %lld", never, (unsigned long long)(never_b >> 20), (long long)st_pm_made,
         (long long)st_pm_fills, (long long)(st_pm_fill_bytes >> 20), (long long)(st_pm_live_bytes >> 20), (long long)st_pm_again[kAgainBind],
         (long long)st_pm_again[kAgainWrite], (long long)st_pm_again[kAgainSync], (long long)st_pm_again[kAgainMake], (long long)st_pm_again[kAgainRb],
         (long long)st_pm_again[kAgainTexture], (long long)st_pm_again[kAgainFree], (long long)st_pm_again[kAgainWb], imported_n,
         (unsigned long long)(imp_b >> 20), (long long)st_pm_why[0], (long long)st_pm_why[1], (long long)st_pm_why[2], (long long)st_pm_why[3],
         (long long)st_pm_why[4], (long long)st_pm_why[5]);
    logf("vk: write-backs of never-imported pools through staging (RX_VK_POOL_MIRROR): %lld runs, %lld MB; pages written into guest "
         "memory %lld (left alone as already equal %lld), left as the CPU wrote them since %lld, no live pool there %lld; IMPORTS ASKED FOR %lld; "
         "pools the drop was told a mirror holds (HL_MEM_DROP_POOLS) %lld (%lld MB)", (long long)st_sw_runs,
         (long long)(st_sw_bytes >> 20), (long long)st_sw_pages_written, (long long)st_sw_pages_same, (long long)st_sw_pages_cpu, (long long)st_sw_pages_dead,
         (long long)st_imports_asked, (long long)st_pm_held, (long long)(st_pm_held_bytes >> 20));
}
}  // namespace

namespace {   // (declarations at the top)
struct retired_bound_cfg {
    bool on = false;
    retired_bound::Cfg cfg;
    uint64_t flight = 8;   // (submissions the free waits after the GPU is done with the import: RX_VK_RETIRED_BOUND_FLIGHT)
};
static uint64_t env_u64(const char* name, uint64_t dflt) {
    const char* e = getenv(name);
    return e && *e ? strtoull(e, nullptr, 10) : dflt;
}
/// (issues 131, 121) how retired imports are bounded; `keep`: the vendor rule says kept for good. Read once
const retired_bound_cfg& retired_bound_settings(bool keep) {
    static const retired_bound_cfg c = [keep] {
        retired_bound_cfg r;
        const char* kr = getenv("RX_VK_KEEP_RETIRED");
        const bool explicit_keep = kr && kr[0] != '0';
        const char* mb = getenv("RX_VK_RETIRED_BOUND_MB");
        uint64_t limit_mb = 1024;
        bool want = keep;   // (the vendors that keep their retired imports bound them; the others give them back at once)
        if (mb && *mb) limit_mb = strtoull(mb, nullptr, 10), want = limit_mb > 0 ? true : keep;
        if (explicit_keep) want = false;
        r.on = want;
        r.cfg.limit = limit_mb << 20;
        const uint64_t ov = env_u64("RX_VK_RETIRED_BOUND_OVERLAP_MB", 0);   // (past this many MB the ones a live pool took in go too; 0: twice the bound)
        r.cfg.overlap_over = ov ? ov << 20 : r.cfg.limit * 2;
        r.cfg.max_n = (size_t)env_u64("RX_VK_RETIRED_BOUND_STEP", 2);
        r.cfg.age = env_u64("RX_VK_RETIRED_BOUND_AGE", 600);
        r.flight = env_u64("RX_VK_RETIRED_BOUND_FLIGHT", 8);
        if (r.on)
            logf("vk: retired imports bounded to %llu MB, oldest first, %zu a submission, none younger than %llu submissions, "
                 "the ones a live pool took in only past %llu MB (RX_VK_RETIRED_BOUND_MB, _OVERLAP_MB, _STEP, _AGE, _FLIGHT)",
                 (unsigned long long)limit_mb, r.cfg.max_n, (unsigned long long)r.cfg.age, (unsigned long long)(r.cfg.overlap_over >> 20));
        else
            logf("vk: retired imports %s", explicit_keep ? "kept for good (RX_VK_KEEP_RETIRED=1)" : keep ? "kept for good (RX_VK_RETIRED_BOUND_MB=0)" : "given back at once");
        return r;
    }();
    return c;
}

/// (issues 131, 121; pools_mu held) An import was refused (the driver's limit on what is imported): the retired imports nothing needs
/// (no mirror, the GPU past them) go back now, oldest first, until `need` bytes are free or none is left; the free imports waiting
/// for their frames too. Returns the bytes freed. RX_VK_IMPORT_EMERGENCY=0: nothing; RX_VK_KEEP_RETIRED=1: nothing
uint64_t retired_emergency_free(uint64_t need) {
    static const bool on = [] {
        const char* e = getenv("RX_VK_IMPORT_EMERGENCY");
        const char* k = getenv("RX_VK_KEEP_RETIRED");
        return (!e || atoi(e) != 0) && !(k && k[0] != '0');
    }();
    if (!on) return 0;
    uint64_t freed = 0;
    int n = 0;
    for (DeadImport& d : dead_imports)
        if (d.value <= mem_completed) freed += d.bytes, d.not_before = 0;
    reap_mirrors();   // (the dead imports the GPU is past, now)
    for (auto& nh : retired_pools) {
        Pool& p = nh.mapped();
        if (!p.memory || p.mstate != Pool::MIRROR_NONE || p.inherit_pending || p.lazy_held || p.retired_value > mem_completed ||
            p.last_value > mem_completed)
            continue;
        if (freed >= need + (256ull << 20)) break;
        destroy_import_buffer(p.buffer);
        vkFreeMemory(dev.device, p.memory, nullptr);
        pinned_sub(p.hi - p.lo);
        for (VkDeviceMemory m : p.pieces) vkFreeMemory(dev.device, m, nullptr);
        p.pieces.clear();
        p.buffer = VK_NULL_HANDLE, p.memory = VK_NULL_HANDLE, p.address = 0;
        freed += p.hi - p.lo, n++;
        st_emergency_freed++, st_emergency_bytes += p.hi - p.lo;
        pools_gen++;
    }
    st_emergency_runs++;
    static int logged;
    if (logged++ < 16)
        logf("vk: an import of %llu MB was refused: %d idle retired imports given back at once (%llu MB with the ones waiting), "
             "%zu retired still imported", (unsigned long long)(need >> 20), n, (unsigned long long)(freed >> 20), retired_pools.size());
    return freed;
}

}  // namespace

void retired_imports_give_back() {   // (pools_mu held)
    // (hookshot) Kept by default on Windows (not on NVIDIA and AMD, below): giving them back is for the Linux amdgpu submit
    // above, and on Windows an Intel Arc B390 lost the device entering Kokiri every time with it and 1 run in 5 without (issue 17, fuxau); the AMD device losses
    // on the Ally X (309) and RX 6600 (571) came right after retired pools went back. RX_VK_KEEP_RETIRED=0 or 1 chooses
#ifdef _WIN32
    // (not on NVIDIA: kept there, ~20 areas of play left 6.8 GB of retired pools imported on an RTX 3070 (8 GB), and the next area
    // lost the device, twice; given back, the same tour finished every area (issue 1057). The losses above were Intel's and AMD's)
    // (after Hookshot c4ec14b263, 11-17: on AMD too. Kept, the retired pools of a few area changes stayed pinned beside the
    // live ones, 3.1 GB retired and 3.8 GB live on an RX 6600 XT (16 GB) after Kokiri, Kakariko and the Market, 7.3 GB on an
    // RX 9070 XT; past that the driver refused every new import (VK_ERROR_INVALID_EXTERNAL_HANDLE, even a plain 16 MB chunk
    // overlapping nothing), the terrain's index buffers could not be bound and ~1,100 draws a frame were left out: Hyrule
    // Field's ground gone until a restart. Given back, the same trip from the Market to the field: no import refused, 157
    // retired imports (3.7 GB) back, no device lost. Intel keeps them, as before)
    static const bool keep = getenv("RX_VK_KEEP_RETIRED") ? getenv("RX_VK_KEEP_RETIRED")[0] != '0'
                                                          : dev.props.vendorID != 0x10DE && !(dev.props.vendorID == 0x1002 && amd_give_back_on());
#else
    static const bool keep = getenv("RX_VK_KEEP_RETIRED") && getenv("RX_VK_KEEP_RETIRED")[0] != '0';
#endif
    // (issues 131, 121) Kept for good, a session's retired imports only grew: 5.6 GB (94 imports) beside 7.2 GB of live ones after
    // 4 hours on an RX 9060 XT, then the driver refused every import (VK_ERROR_INVALID_EXTERNAL_HANDLE) and the draws were left
    // out. Where they are kept by default (AMD, Intel on Windows) they now go back once the retired ones pass a bound,
    // oldest first, a few a call (retired_bound.h). RX_VK_RETIRED_BOUND_MB=<n>: the bound (default 1024; 0: kept as before; set,
    // it also replaces the give-back at once on NVIDIA and Linux, for tests); RX_VK_KEEP_RETIRED=1 keeps them all
    const retired_bound_cfg& bnd = retired_bound_settings(keep);
    uint64_t live_bytes = 0, retired_bytes = 0;
    size_t retired_alive = 0, live = 0;
    for (auto& [lo, p] : imported)
        if (p.memory) live_bytes += p.hi - p.lo, live++;   // (RX_VK_NO_HOST_IMPORT: a pool whose import was given back is not)
    const auto walk_t0 = std::chrono::steady_clock::now();
    std::vector<retired_bound::Cand> bcands;
    std::vector<Pool*> bpools;
    for (auto& nh : retired_pools) {
        Pool& p = nh.mapped();
        if (!p.memory) continue;
        if (bnd.on) {
            retired_bytes += p.hi - p.lo, retired_alive++;
            retired_bound::Cand c;
            c.lo = p.lo, c.hi = p.hi, c.retired_seq = p.retired_seq;
            c.idle = p.mstate == Pool::MIRROR_NONE && !p.inherit_pending && !p.lazy_held && p.retired_value <= mem_completed &&
                     p.last_value <= mem_completed;
            bcands.push_back(c), bpools.push_back(&p);
            continue;
        }
        if (!keep && p.mstate == Pool::MIRROR_NONE && !p.inherit_pending && p.retired_value <= mem_completed &&
            p.last_value <= mem_completed) {
            DeadImport d{p.buffer, p.memory, std::max(rec_value_of(), p.last_value), p.hi - p.lo, std::move(p.pieces)};
            d.lo = p.lo;
            dead_imports.push_back(std::move(d));
            p.pieces.clear();
            p.buffer = VK_NULL_HANDLE, p.memory = VK_NULL_HANDLE, p.address = 0;
            pools_gen++;
            continue;
        }
        retired_alive++, retired_bytes += p.hi - p.lo;
    }
    if (bnd.on && retired_bytes > bnd.cfg.limit) {
        std::vector<retired_bound::Range> lr;
        for (auto& [lo, p] : imported)
            if (p.memory) lr.push_back({p.lo, p.hi});
        for (size_t i : retired_bound::plan(bcands, lr, retired_bytes, rec_epoch(), bnd.cfg)) {
            Pool& p = *bpools[i];
            DeadImport d{p.buffer, p.memory, std::max(rec_value_of(), p.last_value), p.hi - p.lo, std::move(p.pieces)};
            d.lo = p.lo;
            d.not_before = rec_epoch() + bnd.flight;   // (a few frames after the GPU is done with it, whatever mem_completed says)
            dead_imports.push_back(std::move(d));
            p.pieces.clear();
            p.buffer = VK_NULL_HANDLE, p.memory = VK_NULL_HANDLE, p.address = 0;
            retired_bytes -= p.hi - p.lo, retired_alive--;
            st_bound_freed++, st_bound_bytes += p.hi - p.lo;
            pools_gen++;
        }
    }
    st_retired_walk_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - walk_t0).count();
    retired_compact();
    static uint64_t logged_epoch;
    if (rec_epoch() - logged_epoch >= 1200) {
        logged_epoch = rec_epoch();
        logf("vk: imports: %zu live (%llu MB), %zu retired still imported (%llu MB), %llu retired given back (%llu MB)",
             live, (unsigned long long)(live_bytes >> 20), retired_alive, (unsigned long long)(retired_bytes >> 20),
             (unsigned long long)st_retired_imports_freed, (unsigned long long)(st_retired_import_bytes_freed >> 20));
        if (bnd.on || st_emergency_runs)
            logf("vk: retired imports bounded (RX_VK_RETIRED_BOUND_MB=%llu): %lld given back past the bound (%llu MB); refused imports "
                 "helped by giving idle retired ones back first: %lld times, %lld imports (%llu MB), %lld retried and made",
                 (unsigned long long)(bnd.cfg.limit >> 20), (long long)st_bound_freed, (unsigned long long)(st_bound_bytes >> 20),
                 (long long)st_emergency_runs, (long long)st_emergency_freed, (unsigned long long)(st_emergency_bytes >> 20),
                 (long long)st_emergency_ok);
        // (hookshot) the retired pools walked and set aside (retired_compact), and the time their walks took since the last line
        logf("vk: retired pools: %zu walked, %zu set aside (%llu KB of their vectors let go); %.2f ms in their walks over the "
             "last 1200 submissions; page generation %u", retired_pools.size(), retired_done.size(),
             (unsigned long long)(st_retired_vec_bytes >> 10), st_retired_walk_ns.exchange(0) / 1e6, gen_now);
    }
}
// ---- (HeyListen) imports given back once the mirror holds the pool: RX_VK_NO_HOST_IMPORT=1 (default 0) ----
// The driver locks every page of an import (VK_EXT_external_memory_host): 1.4-1.8 GB of the game's memory pinned in RAM, which
// cold pages cannot take out of the working set and the guest-pages substrate cannot give back (memory-boundary.md 11.3, 14).
// Once a pool has its VRAM mirror the import is read only for: the mirror's fill (done), syncs of pages the CPU wrote that no
// kept capture holds ("live" pages), the write-backs of what the GPU wrote (pools bound for writing), readback pages (written
// by the GPU too), and bindings while the pool has no usable mirror (made later, given back as idle, a parallel segment). The
// GPU's texture paths read no import here (the counters "GPU reads of imported guest memory": texel views and unswizzles 0 MB).
// So a mirrored pool never bound for writing, whose mirror's fill is done, gives its import back (freed once the GPU is past
// everything that used it; the host is told then, so its pages are no longer counted pinned), and any of the uses above
// imports it again first (import_again: counted by why). A pool imported again is kept 600 submissions before its import may
// go again, and for good after its third time: a pool whose live pages come every frame keeps its import, as before.
namespace {   // (with import_again's declaration above)
bool no_host_import_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_NO_HOST_IMPORT");
        const bool v = e && atoi(e) != 0 && dev.external_memory_host;
        logf("vk: imports of mirrored pools %s (RX_VK_NO_HOST_IMPORT)", v ? "given back once the mirror holds the pool" : "kept, as before");
        return v;
    }();
    return on;
}
constexpr uint64_t kAgainHoldEpochs = 600;
constexpr uint32_t kAgainGiveUp = 3;
int64_t st_released = 0, st_released_bytes = 0, st_again[kAgainKinds] = {}, st_again_failed = 0, st_unpinned_bytes = 0;
double st_again_ms = 0, st_again_max_ms = 0;

bool import_again(Pool& p, int why) {   // (pools_mu held)
    if (p.memory) return true;
    if (p.never_imported) st_pm_again[why]++, p.never_imported = false;   // (RX_VK_POOL_MIRROR: imported after all, by why)
    const auto t0 = std::chrono::steady_clock::now();
    Pool q;
    if (!import_pool(p.lo, p.hi, q)) {
        if (st_again_failed++ < 16)
            logf("vk: pool %#llx..%#llx not imported again (why %d, VkResult %d)", (unsigned long long)p.lo, (unsigned long long)p.hi,
                 why, (int)import_result);
        return false;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    st_again_ms += ms, st_again_max_ms = std::max(st_again_max_ms, ms);
    p.memory = q.memory, p.buffer = q.buffer, p.address = q.address, p.pieces = std::move(q.pieces);
    if (p.mstate != Pool::MIRROR_ON) guest_pages_set(p.lo, p.hi, p.address);
    p.again++, p.again_epoch = rec_epoch();
    st_again[why]++;
    pools_gen++;   // (bindings remembered with the pool's old state are looked up again)
    return true;
}

}   // namespace

/// At a submission's start: the mirrored pools' imports that may go, given back (pools_mu held)
void imports_release() {
    if (!no_host_import_on()) return;
    for (auto& [lo, p] : imported) {
        if (!p.memory || p.mstate != Pool::MIRROR_ON || p.gpu_written || p.lazy_held || p.shadow || p.inherit_pending ||
            p.fill_value > mem_completed || p.pieces.size() || p.again >= kAgainGiveUp ||
            (p.again && rec_epoch() - p.again_epoch < kAgainHoldEpochs))
            continue;
        DeadImport d{p.buffer, p.memory, std::max(rec_value_of(), p.last_value), p.hi - p.lo, {}};
        d.lo = p.lo, d.hi = p.hi;
        dead_imports.push_back(std::move(d));
        p.buffer = VK_NULL_HANDLE, p.memory = VK_NULL_HANDLE, p.address = 0;
        st_released++, st_released_bytes += (int64_t)(p.hi - p.lo);
        {   // (HL_MEM_DROP_POOLS, host/hl_drop.c: its storage's bytes are in the mirror now, a candidate to drop. An exe
            // without the export: nothing)
            using Held = void (*)(uint64_t, uint64_t);
            static const Held held = (Held)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_mirror_held");
            if (held) held(p.lo, p.hi);
        }
        pools_gen++;
    }
    static int64_t logged_at = -1;
    int64_t again = 0;
    for (int64_t a : st_again) again += a;
    if ((st_released + again) / 32 != logged_at) {
        logged_at = (st_released + again) / 32;
        logf("vk: imports given back as their mirror holds the pool: %lld (%llu MB), %llu MB unpinned; imported again %lld (bind %lld, "
             "written %lld, live sync %lld, mirror made %lld, readback %lld, texture %lld, mirror freed %lld, write-back %lld; failed %lld; live pages "
             "left out %lld), %.1f ms in all, %.1f ms at most", (long long)st_released, (unsigned long long)(st_released_bytes >> 20),
             (unsigned long long)(st_unpinned_bytes >> 20), (long long)again, (long long)st_again[kAgainBind],
             (long long)st_again[kAgainWrite], (long long)st_again[kAgainSync], (long long)st_again[kAgainMake], (long long)st_again[kAgainRb],
             (long long)st_again[kAgainTexture], (long long)st_again[kAgainFree], (long long)st_again[kAgainWb], (long long)st_again_failed,
             (long long)st_sync_live_lost, st_again_ms, st_again_max_ms);
    }
}

void mirror_free(Pool& p) {
    {   // (RX_VK_NO_HOST_IMPORT: a live pool without its import takes it again: the table goes back to guest memory below)
        const auto live = imported.find(p.lo);
        if (live != imported.end() && &live->second == &p && !p.memory) import_again(p, kAgainFree);
    }
    p.was_mirrored = true;
    {   // (the table back to guest memory, for a pool still in use only: a retired one's range is another pool's now, and its
        // address there sent the foliage culling into freed memory, a device lost)
        const auto live = imported.find(p.lo);
        if (live != imported.end() && &live->second == &p) guest_pages_set(p.lo, p.hi, p.address);
    }
    trace_gpu(MKWVK_TRACE_MIRROR_FREED, p.lo, p.hi - p.lo, p.lo, std::max(rec_value_of(), p.last_value));
    dead_mirrors.push_back({p.mirror, p.mirror_alloc, std::max(rec_value_of(), p.last_value)});
    {   // (WBL1: its pages put off are copied from this mirror at the next recording's end: destroyed only after that)
        const int64_t orphans_before = st_wbl_orphan_runs;
        shadow_free(p);
        if (st_wbl_orphan_runs != orphans_before) dead_mirrors.back().value = kWblHold;
    }
    p.mirror = VK_NULL_HANDLE, p.mirror_alloc = nullptr;
    mirror_bytes -= p.hi - p.lo;
    st_mirror_bytes_freed += p.hi - p.lo;
    st_mirrors_freed++;
    p.mstate = Pool::MIRROR_NONE;
    pools_gen++;   // (a parallel replay thread's pool cache: looked up again)
}
// (TICK-023) A live pool's mirror holding GPU writes left out of the write-back (TICK-015) was never given back. One idle as
// long as the others that go (kLongIdle, or kIdleEpochs when the mirrors' budget is short) is listed here; the next submission's
// end copies its left-out pages (the CPU's pages and words, and texture storage, cut out, as the write-backs do) from the mirror
// into guest memory and then frees the mirror: the buffer is destroyed once the GPU is past that copy (mirror_free's value), so
// a pool bound later is synced from guest memory holding the GPU's words. RX_VK_KEEP_LAZY_MIRRORS=1: kept, as before
std::vector<Pool*> lazy_release;
int64_t st_lazy_released = 0;
uint64_t st_lazy_released_bytes = 0, st_lazy_written_back = 0;
void mirrors_give_back(uint64_t want_bytes) {   // (pools_mu held)
    static const bool keep = getenv("RX_VK_MIRROR_KEEP") != nullptr;   // (A/B: mirrors kept, as before)
    if (keep) return;
    for (auto& nh : retired_pools) {
        Pool& p = nh.mapped();
        // (EvilOOT: kept while the pool that took it in has not made its mirror, for 600 submissions at most)
        if (p.inherit_pending && !p.lazy_held && rec_epoch() - p.retired_epoch > kIdleEpochs) p.inherit_pending = false;
        if (p.mstate == Pool::MIRROR_ON && p.retired_value <= mem_completed && !p.inherit_pending && !p.wbl_pending_n) mirror_free(p);
    }
    // (TICK-023) the process past 80% of the VRAM the driver allows (VK_EXT_memory_budget): the mirrors idle for kIdleEpochs go as
    // when their own budget is short (1.3-1.4 GB of mirrors held through a walk with the heaps at 83-89%)
    bool vram_tight = false;
    {
        // (TICK-057, RX_VK_MIRROR_VRAM_FREE=1) what the process holds less the free space in VMA's blocks, as the textures'
        // budget counts it (texture_evict): measured by the blocks alone, castle-move on PC 3050 read 84-87% with ~0.7 GB of
        // the blocks free, and the mirrors went and came back ~3 times a second
        static const bool count_free = [] {
            const char* e = getenv("RX_VK_MIRROR_VRAM_FREE");
            const bool v = !e || atoi(e) != 0;
            logf("vk: the mirrors' VRAM rule: %s (RX_VK_MIRROR_VRAM_FREE)", v ? "the free space in VMA's blocks counted as free" : "by the blocks, as before");
            return v;
        }();
        uint64_t used = 0, allowed = 0, block_free = 0;
        const bool known = vram_usage(&used, &allowed, &block_free);
        if (count_free) used -= std::min(used, block_free / 2);
        vram_tight = known && allowed && used > allowed / 100 * 85;
    }
    const uint64_t want_own = want_bytes;   // (TICK-057: what the mirrors' own budget needs, without the VRAM rule)
    if (vram_tight) want_bytes = std::max(want_bytes, mirror_budget());
    std::vector<Pool*> idle;
    for (auto& [lo, p] : imported)
        if (p.mstate == Pool::MIRROR_ON && !p.lazy_held && !p.wbl_pending_n && rec_epoch() - p.synced_epoch > kIdleEpochs && p.last_value <= mem_completed &&
            !(p.never_imported && !p.memory))   // (RX_VK_POOL_MIRROR: its mirror is all the GPU has of it)
            idle.push_back(&p);
    std::sort(idle.begin(), idle.end(), [](const Pool* a, const Pool* b) { return a->synced_epoch < b->synced_epoch; });
    for (Pool* p : idle) {
        const bool long_idle = rec_epoch() - p->synced_epoch > kLongIdle;
        if (!long_idle && mirror_bytes + want_bytes <= mirror_budget()) continue;
        // (TICK-057, RX_VK_MIRROR_STICKY=1) a pool whose mirror came back within kLongIdle of being given back is not given back
        // for the VRAM rule alone: castle-move on an 8 GB card sat at 84-87% of the allowance, every mirror idle 600 submissions
        // went, and ~3 a second were made again (a 16 MB copy from guest memory over PCIe each, ~5.6 ms of GPU on PC 3050)
        if (!long_idle && p->remade && mirror_sticky_on() && mirror_bytes + want_own <= mirror_budget()) {
            st_sticky_kept++;
            continue;
        }
        (long_idle ? st_freed_long : vram_tight && mirror_bytes + want_own <= mirror_budget() ? st_freed_tight : st_freed_budget)++;
        p->idle_freed_epoch = rec_epoch();
        mirror_free(*p);
    }
    static const bool keep_lazy = getenv("RX_VK_KEEP_LAZY_MIRRORS") != nullptr;
    if (!keep_lazy)
        for (auto& [lo, p] : imported)
            if (p.mstate == Pool::MIRROR_ON && p.lazy_held && !(p.never_imported && !p.memory) &&   // (RX_VK_POOL_MIRROR: kept)
                rec_epoch() - p.synced_epoch > kIdleEpochs && p.last_value <= mem_completed &&
                (rec_epoch() - p.synced_epoch > kLongIdle || mirror_bytes + want_bytes > mirror_budget()) &&
                std::find(lazy_release.begin(), lazy_release.end(), &p) == lazy_release.end())
                lazy_release.push_back(&p);
    static int64_t logged_at;
    if (st_mirrors_freed / 16 != logged_at) {
        logged_at = st_mirrors_freed / 16;
        logf("vk: %lld mirrors given back (%llu MB in all); %llu MB of mirrors now; idle ones by why: the VRAM rule %lld, the "
             "mirrors' budget %lld, long idle %lld; made again within %llu submissions of going %lld (%llu MB); kept as made again "
             "(RX_VK_MIRROR_STICKY) %lld", (long long)st_mirrors_freed, (unsigned long long)(st_mirror_bytes_freed >> 20),
             (unsigned long long)(mirror_bytes >> 20), (long long)st_freed_tight, (long long)st_freed_budget, (long long)st_freed_long,
             (unsigned long long)kLongIdle, (long long)st_remade, (unsigned long long)(st_remade_bytes >> 20), (long long)st_sticky_kept);
    }
}

// ---- imports given back under pressure (16 GB PCs). The driver pins every imported pool and counts it in the system heap
// the GPU reaches, whose budget is about half the PC's RAM (7.5 GB of 16): imports were kept for the session, the heap
// went past its budget (7758 of 7503 MB on an RTX 3060 with 16 GB) and new imports failed with VK_ERROR_OUT_OF_DEVICE_MEMORY:
// terrain left out, load zones stuck. Past RX_VK_IMPORT_HIGH percent of the budget (85) the pools bound least lately give
// their imports back down to RX_VK_IMPORT_LOW percent (75): only pools without a mirror, not bound for kImportIdle
// submissions and done on the GPU. They leave the table as a retired pool does (the page table's entries 0, the caches
// emptied) and are imported again at their next binding; their memory is freed once everything recorded until now is
// done. On Linux, on by default only where that heap's budget is under 12 GB (where it ran out); on Windows the same, on AMD
// alone (70 / 60 there).
// RX_VK_IMPORT_HIGH=0: off, =85: on anywhere. (Caveat: last_value counts bindings, not shaders reaching a pool through the
// page table; a pool only reached that way would read zeros until it is bound again. Not seen in play: the pools given back
// were long unbound.) ----
bool system_heap_usage(uint64_t* used, uint64_t* budget);   // (vk_vma.cpp)
std::deque<std::map<uint64_t, Pool>::node_type> evicted_pools;
int64_t st_imports_evicted = 0;
uint64_t st_import_bytes_evicted = 0;
constexpr uint64_t kImportIdle = 600;

/// (the host) the pages of [lo, hi) are no longer pinned by an import of ours, unless another one still holds them
void import_unpinned(uint64_t lo, uint64_t hi) {   // (pools_mu held)
    for (const auto& [k, p] : imported)
        if (p.memory && p.lo < hi && lo < p.hi) return;
    for (const auto& nh : retired_pools)
        if (nh.mapped().memory && nh.mapped().lo < hi && lo < nh.mapped().hi) return;
    for (const auto& nh : evicted_pools)
        if (nh.mapped().memory && nh.mapped().lo < hi && lo < nh.mapped().hi) return;
    using Note = void (*)(uint64_t, uint64_t);
    static const Note note = (Note)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_noaccess_unimport");
    if (note) note(lo, hi);
    trace_gpu(MKWVK_TRACE_IMPORT_GONE, lo, hi - lo, lo, rec_value_of());
    st_unpinned_bytes += (int64_t)(hi - lo);
}


void imports_give_back() {   // (pools_mu held)
    while (!evicted_pools.empty() && evicted_pools.front().mapped().retired_value <= mem_completed) {
        Pool& p = evicted_pools.front().mapped();
        destroy_import_buffer(p.buffer);
        vkFreeMemory(dev.device, p.memory, nullptr);
        pinned_sub(p.hi - p.lo);
        for (VkDeviceMemory m : p.pieces) vkFreeMemory(dev.device, m, nullptr);   // (a pool imported as several dma-bufs)
        evicted_pools.pop_front();
    }
    // (hookshot) Off by default on Windows but on AMD (below), as giving retired imports back is (RX_VK_KEEP_RETIRED,
    // retired_imports_give_back: device losses on Intel Arc and AMD right after imports went back): RX_VK_IMPORT_HIGH=85 turns
    // it on there
    static const char* env_high = getenv("RX_VK_IMPORT_HIGH");
#ifdef _WIN32
    // (after Hookshot c4ec14b263, 11-17: on AMD, past 70% down to 60% as Hookshot does on NVIDIA, with the retired imports
    // given back above: the pinned imports of a session had no bound there, and past ~7 GB the driver refused new ones, the
    // terrain left out. RX_VK_IMPORT_HIGH=0 and RX_VK_KEEP_RETIRED=1: as before)
    static const bool amd = dev.props.vendorID == 0x1002 && amd_give_back_on();
    static const int high = env_high ? atoi(env_high) : amd ? 70 : 0;
    static const int low = getenv("RX_VK_IMPORT_LOW") ? std::clamp(atoi(getenv("RX_VK_IMPORT_LOW")), 10, 95) : amd ? 60 : 75;
#else
    static const int high = env_high ? atoi(env_high) : 85;
    static const int low = getenv("RX_VK_IMPORT_LOW") ? std::clamp(atoi(getenv("RX_VK_IMPORT_LOW")), 10, 95) : 75;
#endif
    static uint64_t calls = 0;
    // (Longshot f1b17d59) and under Linux memory pressure, once per /proc/meminfo sample (vk_texture.cpp texture_frame, every
    // linux_pressure::kSampleEveryPresents presents): the shortfall less what is already on its way back, and over one episode of
    // pressure no more in all than its deepest shortfall (linux_pressure.h episode_want), so a lasting episode does not unpin the
    // same idle imports at every sample. vk_texture.h linux_pressure_shortfall: no file is read here, under pools_mu
    uint64_t linux_want = 0, over_seq = 0, pending = 0;
    static uint64_t last_over_seq = 0, episode_deepest = 0, episode_given = 0;
    if (const uint64_t over = linux_pressure_shortfall(&over_seq)) {
        if (over_seq != last_over_seq) {
            last_over_seq = over_seq;
            for (const DeadImport& d : dead_imports) pending += d.bytes;
            for (const auto& nh : evicted_pools) pending += nh.mapped().hi - nh.mapped().lo;
            cap_free_trim(32ull << 20);
            episode_deepest = std::max(episode_deepest, over);
            linux_want = linux_pressure::episode_want(linux_pressure::import_want(over, pending), episode_deepest, episode_given);
        }
    } else {
        episode_deepest = episode_given = 0;   // (out of pressure: the next episode starts afresh)
    }
    if (!linux_want) {
        if (high <= 0 || ++calls % 16) return;   // (the driver asked every 16 submissions)
    }
    uint64_t used = 0, budget = 0;
    const bool heap_known = system_heap_usage(&used, &budget);
    static bool small_known = false, small = false;
    if (heap_known && !small_known) {   // (on by default where the budget is small: 16 GB of RAM and less)
        small_known = true;
        small = env_high || budget < (12ull << 30);
        logf("vk: imports given back past %d%% of a %llu MB system heap budget: %s", high, (unsigned long long)(budget >> 20),
             small ? "on" : "off (RX_VK_IMPORT_HIGH=85 turns it on)");
    }
    uint64_t want = 0;
    if (heap_known && small && used > budget / 100 * (uint64_t)high)
        want = used - std::min(used, budget / 100 * (uint64_t)low);
    const bool for_linux = linux_want > want;
    const uint64_t want_bytes = std::max(want, linux_want);
    if (!want_bytes) return;
    std::vector<std::map<uint64_t, Pool>::iterator> idle;
    for (auto it = imported.begin(); it != imported.end(); ++it) {
        const Pool& p = it->second;
        if ((p.mstate == Pool::MIRROR_NONE || p.mstate == Pool::MIRROR_REFUSED) && p.last_value <= mem_completed &&
            rec_value_of() > p.last_value + kImportIdle)
            idle.push_back(it);
    }
    std::sort(idle.begin(), idle.end(), [](auto a, auto b) { return a->second.last_value < b->second.last_value; });
    uint64_t freed = 0;
    int n = 0;
    for (auto it : idle) {
        if (freed >= want_bytes) break;
        Pool& p = it->second;
        guest_pages_set(p.lo, p.hi, 0);
        p.retired_value = rec_value_of();   // (this submission's recording is being made: freed once it is done)
        freed += p.hi - p.lo;
        n++;
        evicted_pools.push_back(imported_take(it));
    }
    if (for_linux) episode_given += freed - std::min(freed, want);
    if (!n) {
        static int logged_none;
        if (logged_none++ < 8) {
            if (for_linux)
                logf("vk: memory pressure on Linux: no idle import to give back for %llu MB (%zu imported)",
                     (unsigned long long)(linux_want >> 20), imported.size());
            else
                logf("vk: system heap %llu of %llu MB: no idle import to give back (%zu imported)",
                     (unsigned long long)(used >> 20), (unsigned long long)(budget >> 20), imported.size());
        }
        return;
    }
    pools_gen++;
    last_pool = nullptr;
    std::fill(std::begin(pool_cache), std::end(pool_cache), nullptr);
    if (mirror_on()) publish_cap_ranges();
    st_imports_evicted += n, st_import_bytes_evicted += freed;
    if (for_linux) {
        static int logged_linux;
        if (logged_linux++ < 8 || logged_linux % 16 == 0)
            logf("vk: memory pressure on Linux: %d idle imports given back (%llu MB of %llu MB asked; %llu MB in this episode, "
                 "deepest shortfall %llu MB); %lld (%llu MB) in all (RX_VK_AVAIL_RESERVE_MB, RX_VK_COMMIT_RESERVE_MB)",
                 n, (unsigned long long)(freed >> 20), (unsigned long long)(linux_want >> 20),
                 (unsigned long long)(episode_given >> 20), (unsigned long long)(episode_deepest >> 20),
                 (long long)st_imports_evicted, (unsigned long long)(st_import_bytes_evicted >> 20));
    } else {
        static int logged;
        if (logged++ < 40 || logged % 64 == 0)
            logf("vk: system heap %llu of %llu MB: %d idle imports given back (%llu MB); %lld (%llu MB) in all",
                 (unsigned long long)(used >> 20), (unsigned long long)(budget >> 20), n, (unsigned long long)(freed >> 20),
                 (long long)st_imports_evicted, (unsigned long long)(st_import_bytes_evicted >> 20));
    }
}

// ---- (HeyListen, 2026-11-14) RX_VK_POOL_FINALIZE=1 (default 0): a chunk of the pool table retires once no live game pool is left in it ----
// The back end heard of a pool's birth (memory_pool_flags) but never of its end: a chunk (an import of 16 MB around a binding, with
// its VRAM mirror) left the table only when a larger import took it in (retire_pool), under the import-pressure rule (off on
// Windows), or gave back its mirror under the idle and VRAM rules; its table entry, its import (unless RX_VK_NO_HOST_IMPORT gave it
// back) and the pinning stayed. Over a 45-minute session of 17 zones the live imports grew 0.16 -> 6.6 GB with the zones and never came
// back (play8). Now the host tells the back end at a live pool's nvnMemoryPoolFinalize (host/nvn_native.c: only an object that is
// still a live pool), and once every submission the game made before that finalize has been taken by the replay, each chunk over
// its range in which no live pool is left (the host's counted list, hos_gpu_live_pools: a newer pool made at the same address since
// keeps the chunk) is retired as a pool taken in by a larger one is: its table entries gone, its mirror freed once the GPU is past
// its last use (mirrors_give_back's retired pools), its import given back the same way (retired_imports_give_back: on NVIDIA by
// default), its pages unpinned. Its mirror is not inherited (the pool ended: a pool made there later is filled from guest memory),
// and write-backs its mirror left out (lazy_held) are dropped: their pool is gone, as the staged lazy release decides. A chunk the
// recording under way has bound waits for the next submission (counted: it should stay 0).
bool pool_finalize_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_POOL_FINALIZE");
        const bool on = e && atoi(e) != 0;
        if (on) logf("vk: chunks whose game pools all ended retired at their finalize (RX_VK_POOL_FINALIZE=1)");
        return on;
    }();
    return v;
}
// The game's live memory pools (the host's counted list, hos_gpu_live_pools), sorted by start, with the furthest end below each entry,
// so "does any live pool reach into [lo, hi)" is a binary search, not a walk down the list
struct LivePoolIndex {
    std::vector<std::pair<uint64_t, uint64_t>> pools;
    std::vector<uint64_t> furthest_end;   // (furthest_end[i]: the largest end among pools[0..i])
    bool fetch() {
        using LivePools = int (*)(uint64_t (*)[2], int);
        static const LivePools live_fn = (LivePools)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_gpu_live_pools");
        if (!live_fn) return false;
        static std::vector<std::array<uint64_t, 2>> lp(16384);
        const int n = live_fn(reinterpret_cast<uint64_t(*)[2]>(lp.data()), (int)lp.size());
        pools.clear(), furthest_end.clear();
        for (int i = 0; i < n; i++)
            if (lp[i][1] > lp[i][0]) pools.push_back({lp[i][0], lp[i][1]});
        std::sort(pools.begin(), pools.end());
        uint64_t reach_end = 0;
        for (const auto& pr : pools) furthest_end.push_back(reach_end = std::max(reach_end, pr.second));
        return true;
    }
    bool reaches(uint64_t lo, uint64_t hi) const {   // (a live pool with some of [lo, hi))
        const size_t k = (size_t)(std::lower_bound(pools.begin(), pools.end(), std::make_pair(hi, uint64_t(0))) - pools.begin());   // (those starting below hi)
        return k && furthest_end[k - 1] > lo;
    }
};
struct FinNote { uint64_t lo, hi, after; };
std::mutex fin_mu;
std::vector<FinNote> fin_notes;   // (fin_mu)
int64_t st_fin_notes = 0, st_fin_retired = 0, st_fin_kept_live = 0, st_fin_waited_bound = 0;
uint64_t st_fin_bytes = 0, st_fin_mirror_bytes = 0, st_fin_import_bytes = 0;
void finalize_retire() {   // (pools_mu held, at a submission's start)
    std::vector<FinNote> ready;
    {
        std::lock_guard lk(fin_mu);
        if (fin_notes.empty()) return;
        const uint64_t taken = submits_taken.load(std::memory_order_acquire);
        for (size_t i = 0; i < fin_notes.size();)
            if (taken >= fin_notes[i].after + 1) ready.push_back(fin_notes[i]), fin_notes[i] = fin_notes.back(), fin_notes.pop_back();
            else i++;
    }
    if (ready.empty()) return;
    LivePoolIndex live;
    if (!live.fetch()) return;
    auto has_live = [&](uint64_t lo, uint64_t hi) { return live.reaches(lo, hi); };
    std::vector<FinNote> again;
    for (const FinNote& f : ready) {
        auto it = imported.upper_bound(f.lo);
        if (it != imported.begin() && std::prev(it)->second.hi > f.lo) --it;
        while (it != imported.end() && it->second.lo < f.hi) {
            Pool& p = it->second;
            if (has_live(p.lo, p.hi)) {
                st_fin_kept_live++;
                ++it;
                continue;
            }
            if (p.last_value >= rec_value_of() && rec_value_of()) {   // (bound by the recording under way: next submission)
                st_fin_waited_bound++;
                again.push_back(f);
                ++it;
                continue;
            }
            const auto next = std::next(it);
            st_fin_retired++, st_fin_bytes += p.hi - p.lo;
            if (p.mstate == Pool::MIRROR_ON && p.mirror) st_fin_mirror_bytes += p.hi - p.lo;
            if (p.memory) st_fin_import_bytes += p.hi - p.lo;
            std::erase(lazy_release, &p);
            p.lazy_held = false;
            retiring_finalized = true;
            retire_pool(it);
            retiring_finalized = false;
            p.inherit_pending = false;   // (the node lives on in retired_pools: p is still it)
            it = next;
        }
    }
    if (!again.empty()) {
        std::lock_guard lk(fin_mu);
        fin_notes.insert(fin_notes.end(), again.begin(), again.end());
    }
    static int64_t logged_at = -1;
    if (st_fin_retired / 16 != logged_at) {
        logged_at = st_fin_retired / 16;
        logf("vk: chunks retired as their game pools all ended (RX_VK_POOL_FINALIZE): %lld (%llu MB; mirrors %llu MB, imports held %llu MB) "
             "of %lld finalizes; chunks kept for a live pool in them %lld; waited a submission as the recording bound them %lld",
             (long long)st_fin_retired, (unsigned long long)(st_fin_bytes >> 20), (unsigned long long)(st_fin_mirror_bytes >> 20),
             (unsigned long long)(st_fin_import_bytes >> 20), (long long)st_fin_notes, (long long)st_fin_kept_live,
             (long long)st_fin_waited_bound);
    }
}
void memory_pool_finalized(uint64_t gpu, uint64_t size) {   // (the game's thread, at nvnMemoryPoolFinalize of a live pool)
    if (mem_diag_on()) dg_fin++;
    if (size && gpu < (1ull << 40) && cap_only_gpu() && (cap_records_drop() || cap_dead_diag())) nvn_record_finalized(gpu, size);   // (DEGRADE5)
    if (!pool_finalize_on() || !size || gpu >= (1ull << 40) || !capture_on()) return;
    std::lock_guard lk(fin_mu);
    fin_notes.push_back({gpu, gpu + size, submits_queued.load(std::memory_order_acquire)});
    st_fin_notes++;
}

// ---- (HeyListen, 2026-11-22, #121) pools of zones left behind: RX_VK_ACCUM_RETIRE (default 1; =0 off), RX_VK_ACCUM_DIAG=1 ----
// Players' logs after an hour of play: the replay's and the GPU's time per frame grew with the session and a restart brought them
// back. What grows is the pool table: a chunk (an import of 16 MB around a binding, with its VRAM mirror) left it only when a larger
// import took it in, and the game's end of a pool (RX_VK_POOL_FINALIZE, off by default) was the only other way out. Every zone
// visited left its chunks for good: 59 imports (1.7 GB) after the first 10,000 frames, 233 (6.8 GB) at 155,000, all pinned, and
// the mirrors given back as idle were made again at the next binding ("mirrors N" in the frame line counts the mirrors ever made).
// Every kAccumEvery submissions the chunks in which no live game pool is left (the host's list, as finalize_retire reads it) and that
// no recording has bound for RX_VK_ACCUM_IDLE recordings are retired as finalize_retire retires them: table entries gone, the mirror
// and the import given back once the GPU is past them (retired_imports_give_back, mirrors_give_back), no inheritance. A pool made
// there later is imported at its first binding. Nothing a game pool holds is touched: a chunk with a live pool in it stays.
bool accum_retire_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_ACCUM_RETIRE");
        const bool on = !e || atoi(e) != 0;   // (on by default since the owner's 55-minute session gave back 843 MB with no picture problem)
        logf("vk: chunks with no live game pool left, idle, retired by a sweep: %s (RX_VK_ACCUM_RETIRE)", on ? "on" : "off");
        return on;
    }();
    return v;
}
bool accum_diag_on() {
    static const bool v = getenv("RX_VK_ACCUM_DIAG") && atoi(getenv("RX_VK_ACCUM_DIAG")) != 0;
    return v;
}
constexpr uint64_t kAccumEvery = 1200;   // (submissions between two sweeps)
int64_t st_acc_retired = 0, st_acc_swept = 0;
uint64_t st_acc_bytes = 0, st_acc_mirror_bytes = 0, st_acc_import_bytes = 0;
// (RX_VK_ACCUM_DIAG: ns in the memory work of a submission's start, its presync and its end, since the last line)
int64_t st_acc_begin_ns = 0, st_acc_presync_ns = 0, st_acc_end_ns = 0, st_acc_calls = 0, st_acc_presync_calls = 0, st_acc_presync_pools = 0;
struct AccumTimer {
    int64_t& into;
    std::chrono::steady_clock::time_point t0;
    explicit AccumTimer(int64_t& n) : into(n) { if (accum_diag_on()) t0 = std::chrono::steady_clock::now(); }
    ~AccumTimer() { if (accum_diag_on()) into += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(); }
};
void accum_sweep() {   // (pools_mu held, at a submission's start)
    static uint64_t at = 0;
    if (rec_epoch() - at < kAccumEvery) return;
    at = rec_epoch();
    const bool retire = accum_retire_on(), diag = accum_diag_on();
    if (!retire && !diag) return;
    LivePoolIndex live;
    if (!live.fetch()) return;
    static const uint64_t idle_for = getenv("RX_VK_ACCUM_IDLE") ? strtoull(getenv("RX_VK_ACCUM_IDLE"), nullptr, 10) : 1200;
    struct Row { size_t n = 0; uint64_t bytes = 0; };
    Row all, with_live, no_live, imp, mirrored, idle_live, idle_dead, idle_dead_imp;
    std::vector<std::map<uint64_t, Pool>::iterator> dead;
    for (auto it = imported.begin(); it != imported.end(); ++it) {
        const Pool& p = it->second;
        const uint64_t b = p.hi - p.lo;
        const bool has_live = live.reaches(p.lo, p.hi);
        const bool idle = rec_value_of() > p.last_value + idle_for;
        all.n++, all.bytes += b;
        Row& side = has_live ? with_live : no_live;
        side.n++, side.bytes += b;
        if (p.memory) imp.n++, imp.bytes += b;
        if (p.mstate == Pool::MIRROR_ON) mirrored.n++, mirrored.bytes += b;
        if (idle) {
            Row& r = has_live ? idle_live : idle_dead;
            r.n++, r.bytes += b;
        }
        if (idle && !has_live && p.memory) idle_dead_imp.n++, idle_dead_imp.bytes += b;
        // (not bound by the recording under way or one the GPU still runs: the next sweep; the same rule as finalize_retire's)
        if (retire && !has_live && idle && p.last_value <= mem_completed && !p.lazy_held && !p.prefetched) dead.push_back(it);
    }
    for (auto it : dead) {
        Pool& p = it->second;
        st_acc_retired++, st_acc_bytes += p.hi - p.lo;
        if (p.mstate == Pool::MIRROR_ON && p.mirror) st_acc_mirror_bytes += p.hi - p.lo;
        if (p.memory) st_acc_import_bytes += p.hi - p.lo;
        std::erase(lazy_release, &p);
        retiring_finalized = true;
        retire_pool(it);
        retiring_finalized = false;
        p.inherit_pending = false;   // (the node lives on in retired_pools: p is still it; the pool ended, nothing inherits it)
    }
    st_acc_swept++;
    if (diag) {
        const double k = 1e-6 / (double)std::max<int64_t>(1, st_acc_calls);
        logf("vk: accum (RX_VK_ACCUM_DIAG): the table %zu chunks (%llu MB): with a live game pool %zu (%llu MB), none %zu (%llu MB); "
             "imported %zu (%llu MB); mirrored %zu (%llu MB); not bound for %llu recordings: with a live pool %zu (%llu MB), none "
             "%zu (%llu MB, of them imported %zu, %llu MB); retired by sweeps %lld (%llu MB: mirrors %llu, imports %llu), this one %zu; "
             "retired pools kept %zu, set aside %zu; dead mirrors %zu, dead imports %zu",
             all.n, (unsigned long long)(all.bytes >> 20), with_live.n, (unsigned long long)(with_live.bytes >> 20), no_live.n,
             (unsigned long long)(no_live.bytes >> 20), imp.n, (unsigned long long)(imp.bytes >> 20), mirrored.n,
             (unsigned long long)(mirrored.bytes >> 20), (unsigned long long)idle_for, idle_live.n, (unsigned long long)(idle_live.bytes >> 20),
             idle_dead.n, (unsigned long long)(idle_dead.bytes >> 20), idle_dead_imp.n, (unsigned long long)(idle_dead_imp.bytes >> 20),
             (long long)st_acc_retired, (unsigned long long)(st_acc_bytes >> 20), (unsigned long long)(st_acc_mirror_bytes >> 20),
             (unsigned long long)(st_acc_import_bytes >> 20), dead.size(), retired_pools.size(), retired_done.size(), dead_mirrors.size(),
             dead_imports.size());
        logf("vk: accum (RX_VK_ACCUM_DIAG): memory work a submission, ms: start %.3f, presync %.3f (%.1f calls, %.1f pools walked), end %.3f; "
             "%lld submissions", st_acc_begin_ns * k, st_acc_presync_ns * k, st_acc_presync_calls / (double)std::max<int64_t>(1, st_acc_calls),
             st_acc_presync_pools / (double)std::max<int64_t>(1, st_acc_presync_calls), st_acc_end_ns * k, (long long)st_acc_calls);
        st_acc_begin_ns = st_acc_presync_ns = st_acc_end_ns = st_acc_calls = st_acc_presync_calls = st_acc_presync_pools = 0;
    }
}
/// (stream REC1, SUB1) the submission being recorded as a group of segments takes it when it begins: its epoch, the newest capture
/// there is, its lists. What the group's workers read, whatever the replay thread has begun since
MemView memory_view() {
    MemView v;
    v.epoch = mirror_epoch, v.cap = cap_latest.load(std::memory_order_relaxed), v.sub = sub_cur;
    return v;
}

// ---- (HeyListen, issues 131, 121) RX_VK_RETIRE_STRESS=<n>: a test hook, off by default ----
// Every <n> submissions the RX_VK_RETIRE_STRESS_N (default 2) imported pools the GPU is done with and bound last are retired as a
// larger import takes a pool in: the node leaves the table, its mirror is inherited, the next binding imports the range again
// (overlapping the retired import until that is given back). Hundreds of retirements, imports and give-backs in a short run, where
// a field retires a dozen: for the bounded give-back (retired_bound.h) on a driver that lost the device with the old one.
void retire_stress() {   // (pools_mu held)
    static const uint64_t every = getenv("RX_VK_RETIRE_STRESS") ? strtoull(getenv("RX_VK_RETIRE_STRESS"), nullptr, 10) : 0;
    static const size_t per = getenv("RX_VK_RETIRE_STRESS_N") ? (size_t)strtoull(getenv("RX_VK_RETIRE_STRESS_N"), nullptr, 10) : 2;
    static int64_t total = 0;
    if (!every || rec_epoch() % every) return;
    std::vector<std::map<uint64_t, Pool>::iterator> cand;
    for (auto it = imported.begin(); it != imported.end(); ++it) {
        const Pool& p = it->second;
        if (p.memory && p.last_value && p.last_value <= mem_completed && !p.lazy_held && !p.prefetched && !p.never_imported) cand.push_back(it);
    }
    std::sort(cand.begin(), cand.end(), [](auto a, auto b) { return a->second.last_value > b->second.last_value; });
    if (cand.size() > per) cand.resize(per);
    for (auto it : cand) {
        std::erase(lazy_release, &it->second);
        retire_pool(it);
        total++;
    }
    static int logged;
    if (!cand.empty() && (logged++ < 4 || logged % 64 == 0))
        logf("vk: retire stress (RX_VK_RETIRE_STRESS=%llu): %zu pools retired now, %lld in all, %zu retired still held", (unsigned long long)every,
             cand.size(), (long long)total, retired_pools_count());
}

// (longshot, cards of 4-6 GB) The mirrors by heat. A pool gets its mirror at its first binding while the budget has room, so the
// pools bound first took it all: on a 4 GB RTX 3050 Ti (256-512 MB of mirrors) 23 small pools held the mirrors, read ~0.4 GB
// over 600 submissions, while two pools of 160 and 132 MB, 96% of the 21.9 GB the GPU read over PCIe in those submissions,
// stayed WANTED for good: mirrors_give_back only frees mirrors idle for kIdleEpochs, and the small ones are bound every frame.
// Here a wanted pool that does not fit takes the room of mirrored pools bound at least four times less (heat), freed as the
// idle ones are: done on the GPU, not GPU-only or GPU-written data, no inheritance pending (read in system memory after, slower,
// not wrong). Every 64 submissions, the hottest wanted pool first. On by default (see mirror_heat_on); RX_VK_MIRROR_HEAT=0 turns
// it off, on any card
uint64_t mirror_hot_bytes() {   // (RX_VK_MIRROR_HOT_MB, 64 (4 on <=4.5GB): a pool's heat, bound bytes decayed, from which it is hot)
    static const uint64_t hot = [] {
        if (const char* e = getenv("RX_VK_MIRROR_HOT_MB")) return (uint64_t)std::max(1, atoi(e)) << 20;
        const uint64_t vram = device_vram_bytes();
        return (vram && vram <= (4ull << 30) + (768ull << 20) ? 4ull : 64ull) << 20;
    }();
    return hot;
}
uint64_t mirror_small_cap() {   // (RX_VK_MIRROR_SMALL_PCT, 70 (55 on <=4.5GB, 40 on <=6.5GB): the share of the budget pools that are not hot may fill)
    static const uint64_t pct = [] {
        const char* e = getenv("RX_VK_MIRROR_SMALL_PCT");
        const uint64_t vram = device_vram_bytes();
        const int def_pct = (vram && vram <= (4ull << 30) + (768ull << 20)) ? 55 :
                            (vram && vram <= (6ull << 30) + (512ull << 20)) ? 40 : 70;
        const int v = e ? atoi(e) : def_pct;
        return (uint64_t)(v > 0 && v < 100 ? v : 100);
    }();
    return pct >= 100 ? UINT64_MAX : mirror_budget() / 100 * pct;
}
bool mirror_heat_on() {
    static const bool on = [] {
        if (const char* e = getenv("RX_VK_MIRROR_HEAT")) return atoi(e) != 0;
        return true;   // (on by default, the owner's call: 4 GB Kokiri Forest 45 against 32 fps; Market's first seconds stalled in 2 of 4 starts; 12 GB level)
    }();
    return on;
}
void mirrors_by_heat() {   // (pools_mu held)
    std::vector<Pool*> wanted(mirror_wanted.begin(), mirror_wanted.end());
    // Rank by heat density (binds/bytes per MB of VRAM) so tiny ultra-hot pools beat bloated cold mirrors.
    std::sort(wanted.begin(), wanted.end(), [](const Pool* a, const Pool* b) {
        const double da = (double)__atomic_load_n(&a->heat, __ATOMIC_RELAXED) / (double)std::max<uint64_t>(1ull << 20, a->hi - a->lo);
        const double db = (double)__atomic_load_n(&b->heat, __ATOMIC_RELAXED) / (double)std::max<uint64_t>(1ull << 20, b->hi - b->lo);
        return da > db;
    });
    static int64_t logged, freed, made_room;
    for (Pool* w : wanted) {
        const uint64_t n = w->hi - w->lo, budget = mirror_budget(), wh = __atomic_load_n(&w->heat, __ATOMIC_RELAXED);
        if (!wh || n > budget || n > (1ull << 30) || mirror_bytes + n <= budget) continue;   // (fits already: mirror_make makes it)
        const bool dense_small = n <= (32ull << 20) && wh >= (1ull << 20);
        if (wh < mirror_hot_bytes() && !dense_small && mirror_small_cap() < budget) continue;
        const double w_dens = (double)wh / (double)std::max<uint64_t>(1ull << 20, n);
        std::vector<Pool*> cold;
        for (auto& [lo, p] : imported) {
            if (p.mstate != Pool::MIRROR_ON || p.gpu_written || p.lazy_held || p.inherit_pending) continue;
            // Only skip mirrors already bound inside the currently recording submission; dead_mirrors defers destruction until p.last_value completes.
            if (p.last_value >= rec_value_of() && p.last_value > mem_completed) continue;
            const uint64_t ph = __atomic_load_n(&p.heat, __ATOMIC_RELAXED);
            const uint64_t pn = std::max<uint64_t>(1ull << 20, p.hi - p.lo);
            const double p_dens = (double)ph / (double)pn;
            if (p_dens < w_dens * 0.4) cold.push_back(&p);
        }
        std::sort(cold.begin(), cold.end(), [](const Pool* a, const Pool* b) {   // (heat per MB of mirror given back)
            return (double)__atomic_load_n(&a->heat, __ATOMIC_RELAXED) / (double)std::max<uint64_t>(1ull << 20, a->hi - a->lo) <
                   (double)__atomic_load_n(&b->heat, __ATOMIC_RELAXED) / (double)std::max<uint64_t>(1ull << 20, b->hi - b->lo);
        });
        uint64_t room = 0, cost = 0;
        size_t take = 0;
        while (take < cold.size() && mirror_bytes - std::min(room, mirror_bytes) + n > budget)
            room += cold[take]->hi - cold[take]->lo, cost += __atomic_load_n(&cold[take]->heat, __ATOMIC_RELAXED), take++;
        const double taken_dens = room ? (double)cost / (double)std::max<uint64_t>(1ull << 20, room) : 1e30;
        if (mirror_bytes - std::min(room, mirror_bytes) + n > budget || taken_dens >= w_dens * 0.5) {   // (not enough colder room)
            static int told;
            if (n >= (32ull << 20) && told++ < 24)
                logf("vk: mirrors by heat: pool %#llx (%llu MB, heat %llu KB) given no room: %zu colder mirrors, %llu MB of them taken "
                     "(heat %llu KB), the mirrors at %llu MB of %llu", (unsigned long long)w->lo, (unsigned long long)(n >> 20),
                     (unsigned long long)(wh >> 10), cold.size(), (unsigned long long)(room >> 20), (unsigned long long)(cost >> 10),
                     (unsigned long long)(mirror_bytes >> 20), (unsigned long long)(budget >> 20));
            continue;
        }
        for (size_t i = 0; i < take; i++) {
            Pool* p = cold[i];
            if (logged++ < 40)
                logf("vk: mirror of pool %#llx (%llu MB, heat %llu KB) given back for pool %#llx (%llu MB, heat %llu KB): the GPU reads "
                     "that one more (RX_VK_MIRROR_HEAT=0: off)", (unsigned long long)p->lo, (unsigned long long)((p->hi - p->lo) >> 20),
                     (unsigned long long)(p->heat >> 10), (unsigned long long)w->lo, (unsigned long long)(n >> 20),
                     (unsigned long long)(wh >> 10));
            mirror_free(*p);
            freed++;
        }
        made_room++;
    }
    if (made_room && made_room % 16 == 1)
        logf("vk: mirrors by heat: room made %lld times, %lld colder mirrors given back", (long long)made_room, (long long)freed);
}

void memory_begin_submission() {
    std::lock_guard lk(pools_mu);
    AccumTimer acc_timer_(st_acc_begin_ns);
    st_acc_calls++;
    reap_mirrors();
    if (pool_finalize_on()) finalize_retire();
    accum_sweep();
    retire_stress();
    pool_mirror_log();
    retired_imports_give_back();
    imports_release();   // (RX_VK_NO_HOST_IMPORT)
    mirror_epoch++;
    mirror_upload = true;
    sub_cur = std::make_shared<MemSub>();   // (stream SUB1: a fresh pair of lists; a group of the submission before keeps its own)
    imports_give_back();
    if (tex_capture_on()) publish_tex_spans(texture_frame_no());
    if (!mirror_on()) return;
    {
        uint64_t want = 0;
        for (Pool* p : mirror_wanted) want += p->hi - p->lo;
        if (rec_epoch() % 64 == 0 || mirror_bytes + want > mirror_budget()) mirrors_give_back(want);
    }
    if (mirror_heat_on()) {   // (longshot: mirrors_by_heat; the heat decays by a quarter every 16 submissions)
        if (rec_epoch() % 16 == 0)
            for (auto& [lo, p] : imported) __atomic_store_n(&p.heat, __atomic_load_n(&p.heat, __ATOMIC_RELAXED) / 4 * 3, __ATOMIC_RELAXED);
        if (rec_epoch() % 64 == 0 && !mirror_wanted.empty()) mirrors_by_heat();
    }
    if (mirror_wanted.empty()) return;
    // (longshot: the hottest first. Unsorted, the small pools mirrors_by_heat had just given back were made again first, in the room
    // it made for the hot one, and a 132 MB pool bound 7 times a submission stayed in system memory beside 353 small mirrors)
    if (mirror_heat_on())
        std::stable_sort(mirror_wanted.begin(), mirror_wanted.end(), [](const Pool* a, const Pool* b) {
            return __atomic_load_n(&a->heat, __ATOMIC_RELAXED) > __atomic_load_n(&b->heat, __ATOMIC_RELAXED);
        });
    for (Pool* p : mirror_wanted) mirror_make(*p);
    mirror_wanted.clear();
    publish_cap_ranges();
    static uint64_t logged_at;
    if (mirror_bytes >> 28 != logged_at) {
        logged_at = mirror_bytes >> 28;
        logf("vk: %lld pools mirrored in VRAM (%llu MB)", (long long)st_mirrors, (unsigned long long)(mirror_bytes >> 20));
    }
}

/// (hookshot) Before a command buffer's parallel segments: every mirrored pool synced once, into the replay thread's
/// recording, ahead of all of them. Workers record out of order, so a pool a later segment bound first was synced in
/// that segment's upload, which runs after the earlier segments' work, and put the CPU's pages back over what the GPU
/// had just written in them (one frame of wrong lighting or exposure: 5x the flashes of serial replay). A segment
/// finds its pools synced now (synced_epoch, sync_seg 0). RX_VK_NO_PRESYNC=1: as before
void memory_sync_mirrors_before_segments() {
    static const bool off = getenv("RX_VK_NO_PRESYNC") != nullptr;
    if (off || !mirror_on() || !mirror_upload) return;
    const bool stats = presync_stats_on();
    const auto t0 = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::lock_guard lk(pools_mu);
    AccumTimer acc_timer_(st_acc_presync_ns);
    st_acc_presync_calls++;
    const auto t1 = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    presync_scan = {};
    int64_t pools = 0, synced = 0, bytes_all = 0;
    scatter_batch = true;   // (TICK-021: every pool's in one dispatch)
    in_presync = true;
    for (auto& kv : imported) {
        Pool& p = kv.second;
        pools++;
        if (p.mstate != Pool::MIRROR_ON || p.synced_epoch == rec_epoch()) continue;
        const uint64_t bound_before = p.last_value;
        const int64_t bytes = mirror_sync(p);
        synced++, bytes_all += bytes;
        if (bytes && msync_stats_on()) presync_notes.push_back({&p, kv.first, bound_before, bytes});
        p.sync_seg = 0;
    }
    in_presync = false;
    scatter_batch = false;
    st_acc_presync_pools += pools;
    const size_t entries = scatter_pending.size();
    const auto t2 = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    scatter_flush(upload_command_buffer(), "msync scatter (CPU pages -> mirrors, one dispatch)");
    if (stats && bytes_all) {
        const auto t3 = std::chrono::steady_clock::now();
        static int64_t n, s_pools, s_synced, s_pages, s_dirty, s_bytes, s_entries, s_loop, s_lazy, s_capb, s_liveb, s_scanns, s_diffns;
        static double s_lock, s_scan, s_flush, s_max;
        s_loop += presync_scan.loop_ns, s_lazy += presync_scan.lazy_ns, s_capb += presync_scan.cap_pages, s_liveb += presync_scan.live_pages;
        s_scanns += presync_scan.scan_ns, s_diffns += presync_scan.diff_ns;
        using ms = std::chrono::duration<double, std::milli>;
        n++, s_pools += pools, s_synced += synced, s_pages += presync_scan.pages, s_dirty += presync_scan.dirty, s_bytes += bytes_all;
        s_entries += (int64_t)entries, s_lock += ms(t1 - t0).count(), s_scan += ms(t2 - t1).count(), s_flush += ms(t3 - t2).count();
        s_max = std::max(s_max, ms(t3 - t0).count());
        if (n == 600) {
            logf("vk: pre-sync (RX_VK_PRESYNC_STATS), a pre-sync with copies: pools %.1f (synced %.1f), pages looked at %.0f, dirty %.0f, "
                 "%.2f MB (%.2f from captures, %.2f live), %.0f scatter entries; ms: lock %.3f, pools %.3f (their page loops %.3f, the "
                 "write-back notes %.3f; the dirty-page scan %.3f, the chunk diff %.3f), scatter %.3f, worst %.2f", s_pools / 600.0, s_synced / 600.0,
                 s_pages / 600.0, s_dirty / 600.0, s_bytes / 600.0 / 1048576.0, s_capb / 600.0 / 1048576.0, s_liveb / 600.0 / 1048576.0,
                 s_entries / 600.0, s_lock / 600, s_scan / 600, s_loop / 600e6, s_lazy / 600e6, s_scanns / 600e6, s_diffns / 600e6, s_flush / 600, s_max);
            n = s_pools = s_synced = s_pages = s_dirty = s_bytes = s_entries = s_loop = s_lazy = s_capb = s_liveb = s_scanns = s_diffns = 0;
            s_lock = s_scan = s_flush = s_max = 0;
        }
    }
}

/// A pool's mirror made, filled in the recording's upload command buffer: all of it, then the pages a capture holds
/// as they were at their submit (pools_mu held). False over the budget (tried again when next bound, as mirrors are
/// given back) or over 1 GB (never)
bool mirror_make(Pool& pool) {
    Pool* p = &pool;
    if (rec_epoch() < p->retry_epoch) {   // (longshot: its VRAM refused not long ago; wanted again at a later binding)
        if (p->mstate == Pool::MIRROR_WANTED) p->mstate = Pool::MIRROR_NONE;
        return false;
    }
    if (inherit_watch_page() != ~0ull && (inherit_watch_page() << kPageShift) >= p->lo && (inherit_watch_page() << kPageShift) < p->hi)
        logf("vk: inherit watch: mirror of %#llx..%#llx made, gen now %u, watched page gen %u", (unsigned long long)p->lo,
             (unsigned long long)p->hi, gen_now, page_gen(inherit_watch_page()));
    {
        const uint64_t n = p->hi - p->lo;
        // (hookshot: RX_VK_MIRROR_TIGHT=1, none while VRAM is 90% full. Off: 8 GB cards sit there all the time, and without their mirrors
        // the GPU read game memory over PCIe)
        static const bool tight_rule = getenv("RX_VK_MIRROR_TIGHT") != nullptr;
        uint64_t used = 0, allowed = 0;
        const bool tight = tight_rule && vram_usage(&used, &allowed) && allowed && used > allowed / 100 * 90;
        // (longshot) the last RX_VK_MIRROR_SMALL_PCT (70) % of the budget only for a pool the GPU binds much (its heat, at least
        // RX_VK_MIRROR_HOT_MB (64) MB of bound bytes, decayed: mirror_hot_bytes). Holding only the pools under 32 MB to 70 %, pools of
        // 44 to 68 MB took the rest before the 132 MB one
        const uint64_t wh = __atomic_load_n(&p->heat, __ATOMIC_RELAXED);
        const bool dense_small = n <= (32ull << 20) && wh >= (1ull << 20);
        const bool small_full = mirror_heat_on() && wh < mirror_hot_bytes() && !dense_small &&
                                mirror_bytes + n > mirror_small_cap();
        if (mirror_bytes + n > mirror_budget() || n > (1ull << 30) || tight || small_full) {
            p->mstate = n > (1ull << 30) ? Pool::MIRROR_REFUSED : Pool::MIRROR_NONE;
            static int logged;
            if (logged++ < 8)
                logf("vk: pool %#llx (%llu MB) stays in system memory: the mirrors have %llu MB of %llu", (unsigned long long)p->lo,
                     (unsigned long long)(n >> 20), (unsigned long long)(mirror_bytes >> 20),
                     (unsigned long long)(mirror_budget() >> 20));
            return false;
        }
        if (!p->memory && !p->never_imported && !import_again(*p, kAgainMake)) {   // (RX_VK_NO_HOST_IMPORT: the fill reads the import)
            p->mstate = Pool::MIRROR_NONE;
            return false;
        }
        MemKindScope mem_kind_(MemKind::Mirror);   // (TICK-038: RX_VK_RES_LOG)
        if (!create_device_buffer(n, kUsage, p->mirror, p->mirror_alloc)) {
            // (longshot: again after 256, 512, ... submissions, eight times at most)
            const bool again = mirror_heat_on() && p->refusals < 8;
            p->mstate = again ? Pool::MIRROR_NONE : Pool::MIRROR_REFUSED;
            if (again) p->retry_epoch = rec_epoch() + (256ull << p->refusals), p->refusals++;
            static int logged_refused;
            if (logged_refused++ < 16)
                logf("vk: pool %#llx (%llu MB): its mirror's VRAM refused by the driver (%s)", (unsigned long long)p->lo,
                     (unsigned long long)(n >> 20), again ? "tried again later" : "never again");
            return false;
        }
        if (p->idle_freed_epoch && rec_epoch() - p->idle_freed_epoch <= kLongIdle) {   // (TICK-057: given back as idle, wanted again)
            st_remade++, st_remade_bytes += n;
            p->remade++;
            p->idle_freed_epoch = 0;
        }
        {   // (hookshot) the page table points at the mirror: what the GPU wrote is there, and guest memory has it only after the write-back
            VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            da.buffer = p->mirror;
            const uint64_t ma = vkGetBufferDeviceAddress(dev.device, &da);
            guest_pages_set(p->lo, p->hi, ma);
            if (getenv("RX_VK_LOG_ADDR"))
                logf("vk: addr mirror %#llx..%#llx at gpu %#llx..%#llx", (unsigned long long)p->lo, (unsigned long long)p->hi,
                     (unsigned long long)ma, (unsigned long long)(ma + n));
        }
        const VkBufferCopy all{0, 0, n};
        if (!p->memory) {   // (RX_VK_POOL_MIRROR: guest memory through staging; failing that, imported after all)
            std::vector<VkBufferCopy> whole{all};
            if (staging_into_mirror(*p, whole)) st_pm_fills++, st_pm_fill_bytes += (int64_t)n, st_pm_live_bytes -= (int64_t)n;
            else if (!import_again(*p, kAgainMake)) {
                dead_mirrors.push_back({p->mirror, p->mirror_alloc, rec_value_of()});
                p->mirror = VK_NULL_HANDLE, p->mirror_alloc = nullptr;
                p->mstate = Pool::MIRROR_NONE;
                guest_pages_set(p->lo, p->hi, 0);
                return false;
            }
        }
        if (p->memory) {
            GprofSpan gp(upload_command_buffer(), "mmake copy (a whole pool -> its new mirror)");
            gp.bytes = n;
            vkCmdCopyBuffer(upload_command_buffer(), p->buffer, p->mirror, 1, &all);   // (all of it, at this generation)
        }
        {   // (EvilOOT) then the mirrors of the pools it took in, over their part: what the GPU wrote there and only there
            // (retire_pool). The captures' pages go over it after, as before: the CPU's newer writes win
            bool barrier_done = false;
            int inherited = 0;
            for (auto& nh : retired_pools) {
                Pool& r = nh.mapped();
                if (!r.inherit_pending || r.mstate != Pool::MIRROR_ON || !r.mirror || r.hi <= p->lo || r.lo >= p->hi) continue;
                // (TICK-036) a mirror made in this submission by a later segment of the parallel replay is filled by that
                // segment's uploads, which the queue runs after this one's: copied now it is still empty, and its zeros went
                // over the new mirror (Castle Town Market's ground and fountain: the vertices and indices of two pools taken
                // in at the scene load, 0 in VRAM, every triangle clipped). It holds guest memory as of this submission and
                // nothing the GPU wrote before this segment: the new mirror's own copy has all of it
                if (r.made_epoch == rec_epoch() && r.made_seg > texture_segment()) {
                    r.inherit_pending = false;
                    r.retired_value = std::max(r.retired_value, rec_value_of());
                    st_inherit_unfilled++;
                    if (inherit_watch_page() != ~0ull)
                        logf("vk: inherit watch: retired %#llx..%#llx left out: its mirror is filled by a later segment (%llu > %llu)",
                             (unsigned long long)r.lo, (unsigned long long)r.hi, (unsigned long long)r.made_seg,
                             (unsigned long long)texture_segment());
                    continue;
                }
                if (!barrier_done) {   // (after the full copy, and after the shaders of earlier submissions wrote the old mirror)
                    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                    mb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                    mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
                    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                    di.memoryBarrierCount = 1, di.pMemoryBarriers = &mb;
                    vkCmdPipelineBarrier2(upload_command_buffer(), &di);
                    barrier_done = true;
                }
                const uint64_t a = std::max(r.lo, p->lo), b = std::min(r.hi, p->hi);
                // (TICK-036 / upstream #1127) only the pages not stamped since its last sync: one the CPU wrote after it has the
                // game's newer data in the copy of guest memory above (and the captures below), and the old mirror's over it
                // counted as synced, stale for good (mirror_inherit.h): Castle Town Market's ground and fountain (a scene's
                // vertices and indices in a pool remade larger while it loaded) came back as zeros; OoT's light probes stale
                // in the fog. As mirror_sync, a page a shader wrote through a bare entry keeps the mirror's copy
                // (RX_VK_PROTECT_BARE=1). Synced in this submission: the whole part. Its synced_gen is raised only at the
                // submission's end (memory_end_submission), so what the GPU wrote in this submission's earlier segments
                // (RX_VK_PARALLEL) is stamped above it, and guest memory has that only after the write-back; the CPU's writes
                // were collected before the sync. RX_VK_INHERIT_ALL=1: the whole part always, as before
                static const bool inherit_all = getenv("RX_VK_INHERIT_ALL") != nullptr;
                static thread_local std::vector<VkBufferCopy> parts;
                parts.clear();
                uint64_t from_guest = 0;
                const uint32_t synced = r.synced_gen;
                if (inherit_all || r.synced_epoch == rec_epoch())
                    parts.push_back({a - r.lo, a - p->lo, b - a});
                else
                    from_guest = mirror_inherit::runs(a, b, r.lo, p->lo, kPageShift, kRegionPages,
                                                      [&](uint64_t region) { return region_gen[region] <= synced; },
                                                      [&](uint64_t page) {
                                                          return page_gen(page) <= synced ||
                                                                 (protect_bare_on() && prot_page_since(page, synced));
                                                      },
                                                      [&](uint64_t src, uint64_t dst, uint64_t size) { parts.push_back({src, dst, size}); });
                const uint64_t kept = (b - a) - from_guest;
                st_inherit_kept += (int64_t)kept, st_inherit_newer += (int64_t)from_guest;
                if (inherit_watch_page() != ~0ull)
                    logf("vk: inherit watch: pool %#llx..%#llx takes retired %#llx..%#llx (synced gen %u epoch %llu; now gen %u epoch %llu): "
                         "%#llx kept, %#llx newer; watched page gen %u%s", (unsigned long long)p->lo, (unsigned long long)p->hi,
                         (unsigned long long)r.lo, (unsigned long long)r.hi, (unsigned)r.synced_gen, (unsigned long long)r.synced_epoch,
                         gen_now, (unsigned long long)rec_epoch(), (unsigned long long)kept, (unsigned long long)from_guest,
                         page_gen(inherit_watch_page()), (inherit_watch_page() << kPageShift) >= a && (inherit_watch_page() << kPageShift) < b ? " (in it)" : "");
                if (!parts.empty())
                    vkCmdCopyBuffer(upload_command_buffer(), r.mirror, p->mirror, (uint32_t)parts.size(), parts.data());
                if (const uint64_t wa = inherit_watch_page() << kPageShift; inherit_watch_page() != ~0ull && wa >= a && wa < b) {
                    static const uint64_t at = getenv("RX_VK_LOG_INHERIT") ? strtoull(getenv("RX_VK_LOG_INHERIT"), nullptr, 16) & ~15ull : 0;
                    if (!iw_buf) create_buffer(4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, iw_buf, iw_alloc, &iw_map);
                    if (iw_buf && p->buffer && at >= a && at + 64 <= b) {
                        const VkBufferCopy c0{at - r.lo, 0, 64}, c1{at - p->lo, 64, 64}, c2{at - p->lo, 128, 64};
                        vkCmdCopyBuffer(upload_command_buffer(), r.mirror, iw_buf, 1, &c0);
                        vkCmdCopyBuffer(upload_command_buffer(), p->buffer, iw_buf, 1, &c1);
                        full_barrier(upload_command_buffer());
                        vkCmdCopyBuffer(upload_command_buffer(), p->mirror, iw_buf, 1, &c2);
                        iw_value = rec_value_of();
                    }
                }
                r.inherit_pending = false;
                if (r.lazy_held) p->lazy_held = true, r.lazy_held = false;   // (TICK-015: its GPU writes are in the new mirror now)
                r.retired_value = std::max(r.retired_value, rec_value_of());   // (in use by this upload until it is done)
                inherited++;
            }
            if (inherited) {
                static int logged;
                if (logged++ < 16)
                    logf("vk: pool %#llx..%#llx: mirror made with the GPU's contents of %d retired pool(s) (so far %.1f MB of "
                         "theirs kept, %.1f MB the CPU wrote since taken from guest memory; %lld retired mirrors left out, filled by a later "
                         "segment)", (unsigned long long)p->lo, (unsigned long long)p->hi, inherited, st_inherit_kept / 1048576.0,
                         st_inherit_newer / 1048576.0, (long long)st_inherit_unfilled);
            }
        }
        {   // (then the pages a capture holds as they were at their submit: guest memory is the game's frame ahead)
            std::map<VkBuffer, std::vector<VkBufferCopy>> over;
            for (uint64_t page = p->lo >> kPageShift; page < (p->hi + 4095) >> kPageShift; page++) {
                const CapEntry e = cap_entry(page);
                if (!e.gen || e.gen != page_gen(page)) continue;
                auto b = cap_bufs.find(e.gen);
                if (b == cap_bufs.end()) continue;
                const uint64_t ga = std::max(page << kPageShift, p->lo), gb = std::min((page + 1) << kPageShift, p->hi);
                if (const uint8_t gm = b->second.gmask && e.slot < b->second.gmask->size() ? (*b->second.gmask)[e.slot] : 0xff; gm != 0xff) {
                    for (unsigned k = 0; k < 8; k++) {   // (sprint 5: the slot's granules only)
                        if (!(gm >> k & 1)) continue;
                        const uint64_t g0 = (page << kPageShift) + (uint64_t)k * 512, a2 = std::max(ga, g0), z2 = std::min(gb, g0 + 512);
                        if (a2 < z2) over[b->second.buffer].push_back({(uint64_t)e.slot * 4096 + (a2 - (page << kPageShift)), a2 - p->lo, z2 - a2});
                    }
                    b->second.last_use = std::max(b->second.last_use, rec_value_of());
                    continue;
                }
                over[b->second.buffer].push_back({(uint64_t)e.slot * 4096 + (ga - (page << kPageShift)), ga - p->lo, gb - ga});
                b->second.last_use = std::max(b->second.last_use, rec_value_of());
            }
            if (!over.empty()) {
                VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (after the full copy)
                mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di.memoryBarrierCount = 1;
                di.pMemoryBarriers = &mb;
                vkCmdPipelineBarrier2(upload_command_buffer(), &di);
                for (const auto& [buf, rs] : over)
                    vkCmdCopyBuffer(upload_command_buffer(), buf, p->mirror, (uint32_t)rs.size(), rs.data());
            }
        }
        trace_gpu(MKWVK_TRACE_MIRROR_MADE, p->lo, p->hi - p->lo, p->lo, rec_value_of());
        p->mstate = Pool::MIRROR_ON;
        p->mirror_id = ++diff_mirror_ids;   // (TICK-048: the diff's hashes of another mirror do not hold for this one)
        if (!p->mirror_id) p->mirror_id = ++diff_mirror_ids;
        pools_gen.fetch_add(1, std::memory_order_relaxed);   // (the binding's buffer changes: guest memory, then this mirror)
        if (p->shadow && wb_shadow_sync_on()) std::fill(p->shadow_known.begin(), p->shadow_known.end(), 0ull);   // (issue 89: a new mirror)
        p->fill_value = rec_value_of();   // (RX_VK_NO_HOST_IMPORT: its import may go once this recording is done)
        p->synced_gen = gen_now;
        pool_sync_note(*p, rec_epoch(), texture_segment());
        p->made_epoch = rec_epoch(), p->made_seg = texture_segment();
        lists().synced.push_back(p);
        mirror_bytes += n;
        st_mirrors++;
        st_sync_bytes += (int64_t)n;
    }
    return true;
}

// ---- the write-back's diff (hookshot, 2026-11-09) ----
// A mirrored pool's write-back copied every written run whole from the mirror to guest memory: ~69 MB a frame in Hyrule Field
// (an i7-14700K and an RTX 5070 Ti), 4.4 ms of the GPU's ~13, at the end of the frame's last submission, which the pages of the
// next capture wait for (the capture's write-back wait above). The runs are the written bindings' whole ranges: ~82% of what
// they copied was zeros, and of the rest little changed from one frame to the next. Now a pool written back keeps a shadow in
// VRAM, what guest memory holds there as far as it is known, page by page. A compute pass (shaders/wb_diff.comp) copies the
// words of a run that differ from the shadow, into guest memory and the shadow both; a page the CPU wrote since (the captures'
// pages and the replay's own words, shadow_written) is read from guest memory into the shadow first. Guest memory comes out as
// with the whole copy, or, for words the GPU left as they were and the CPU wrote since, with the CPU's words, as on the console:
// the pass only ever writes fewer words than the copy did. The pass takes ~0.7 ms there, the GPU's frame went from ~13.1 to
// ~9.2 ms, and running there the game went from ~53.9 to ~57.9 fps with 4x frame interpolation (from ~55.2 to ~58.7 without).
// (Word by word it was far slower than the copies: the GPU's writes to system memory went at ~1 GB/s; a subgroup's whole span
// written at once goes at the copies' speed or better.)
// RX_VK_WB_DIFF=0: the whole copies, as before. RX_VK_WB_SHADOW_MB: the shadows' VRAM at most (default 1/8 of it)
std::mutex shadow_written_mu;
std::vector<uint32_t> shadow_written_pages;   // (guest pages the CPU wrote: unknown to the shadows at the next write-back)
bool shadow_written_all = false;              // (more than that list holds: every page unknown at the next write-back)
struct DeadShadow {
    VkBuffer buffer;
    VmaAllocation alloc;
    uint64_t value;
};
std::deque<DeadShadow> dead_shadows;
uint64_t shadow_bytes = 0;
int64_t st_wbd_runs = 0, st_wbd_bytes = 0, st_wbd_fill_pages = 0;
bool wb_diff_on() {
    // (hookshot) On by default again (v2.0.11). v2.0.9 turned it off with the presents' own queue after the device lost on an RTX 4090
    // with NVIDIA's 621 driver (issue 1161); the reporter's A/B then put that on the present queue (black screen with it alone), and the
    // write-back diff alone ran there and on drivers 615 and 621 for others: ~20% fps (an RTX 3080 laptop went 40 -> 25 fps without
    // it). RX_VK_WB_DIFF=0: off
    // (integrated GPUs too: an Ally X's hard reboots stopped with v2.0.8 and came back with v2.0.9's off, issue 997: the whole copies
    // are long submissions there. Its shadows are the system's RAM on them, so at most 512 MB: shadow_room)
    static const bool on = !getenv("RX_VK_WB_DIFF") || atoi(getenv("RX_VK_WB_DIFF")) != 0;
    return on;
}
void shadow_free(Pool& p) {   // (pools_mu held: destroyed once the submissions so far are done)
    if (p.wbl_pending_n || !p.wbl_pending.empty()) wbl_orphan_pool(p);   // (WBL1: its pages put off are copied whole at the next write-back)
    if (!p.shadow) return;
    dead_shadows.push_back({p.shadow, p.shadow_alloc, std::max(rec_value_of(), p.last_value)});
    shadow_bytes -= p.hi - p.lo;
    p.shadow = VK_NULL_HANDLE, p.shadow_alloc = nullptr, p.shadow_address = 0;
    p.shadow_known.clear();
}
void shadows_reap() {
    while (!dead_shadows.empty() && dead_shadows.front().value <= mem_completed) {
        destroy_buffer(dead_shadows.front().buffer, dead_shadows.front().alloc);
        dead_shadows.pop_front();
    }
}
bool shadow_room(uint64_t n) {   // (the shadows' budget, and VRAM 85% full at most: the textures and the mirrors come first)
    static const uint64_t cap = [] {
        if (const char* e = getenv("RX_VK_WB_SHADOW_MB")) return (uint64_t)atoll(e) << 20;
        uint64_t used = 0, allowed = 0;
        if (vram_usage(&used, &allowed) && allowed && allowed <= (4ull << 30) + (512ull << 20)) return (uint64_t)96 << 20;
        const uint64_t eighth = vram_usage(&used, &allowed) && allowed ? allowed / 8 : (uint64_t)512 << 20;   // (unsigned long on Linux)
        // (an integrated GPU's VRAM is the system's RAM: 512 MB at most there)
        return dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? std::min<uint64_t>(eighth, (uint64_t)512 << 20) : eighth;
    }();
    if (shadow_bytes + n > cap) return false;
    uint64_t used = 0, allowed = 0;
    if (!(vram_usage(&used, &allowed) && allowed)) return true;
    const uint64_t pct = allowed <= (4ull << 30) + (512ull << 20) ? 90 : 85;
    return used + n <= allowed / 100 * pct;
}
bool shadow_make(Pool& p) {
    const uint64_t n = p.hi - p.lo;
    if (!p.mirror || !shadow_room(n)) return false;
    MemKindScope mem_kind_(MemKind::WbShadow);   // (TICK-038: RX_VK_RES_LOG)
    if (!create_device_buffer(n, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, p.shadow, p.shadow_alloc))
        return false;
    VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    da.buffer = p.shadow;
    p.shadow_address = vkGetBufferDeviceAddress(dev.device, &da);
    p.shadow_known.assign((size_t)((n >> kPageShift) + 63) / 64, 0);
    shadow_bytes += n;
    static int logged;
    if (logged++ < 16)
        logf("vk: write-back diff: a shadow for pool %#llx (%llu MB; %llu MB of shadows)", (unsigned long long)p.lo,
             (unsigned long long)(n >> 20), (unsigned long long)(shadow_bytes >> 20));
    return true;
}
// (pools_mu held) every shadow given back while VRAM is 95% full (every 120 write-back submissions): made again when there is room
void shadows_check_room() {
    static int64_t n;
    if (!shadow_bytes || ++n % 120) return;
    uint64_t used = 0, allowed = 0;
    const uint64_t line = (vram_usage(&used, &allowed) && allowed && allowed <= (4ull << 30) + (512ull << 20)) ? 94 : 95;
    if (!allowed || used <= allowed / 100 * line) return;
    const uint64_t had = shadow_bytes;
    for (auto& [lo, p] : imported) shadow_free(p);
    for (auto& nh : retired_pools) shadow_free(nh.mapped());
    static int logged;
    if (logged++ < 8)
        logf("vk: write-back diff: VRAM %llu of %llu MB: the shadows given back (%llu MB)", (unsigned long long)(used >> 20),
             (unsigned long long)(allowed >> 20), (unsigned long long)(had >> 20));
}
// (pools_mu held) a range of the pool (offsets) unknown to its shadow again
void shadow_forget(Pool& p, uint64_t at, uint64_t len) {
    if (!p.shadow || !len) return;
    for (uint64_t pg = at >> kPageShift; pg <= (at + len - 1) >> kPageShift; pg++) p.shadow_known[pg >> 6] &= ~(1ull << (pg & 63));
}
// (pools_mu held) the pages written since: unknown to their pools' shadows
void shadows_forget_written() {
    std::vector<uint32_t> pages;
    bool all;
    {
        std::lock_guard lk(shadow_written_mu);
        pages.swap(shadow_written_pages);
        all = shadow_written_all, shadow_written_all = false;
    }
    if (all)   // (written for a long while with no write-back to read the list: nothing of guest memory is known)
        for (auto& [lo, pool] : imported)
            if (pool.shadow) std::fill(pool.shadow_known.begin(), pool.shadow_known.end(), 0ull);
    if (pages.empty() || !shadow_bytes) return;
    const bool sync_keeps = wb_shadow_sync_on();
    std::sort(pages.begin(), pages.end());
    Pool* p = nullptr;
    for (uint32_t pg : pages) {
        const uint64_t a = (uint64_t)pg << kPageShift;
        if (!p || a < p->lo || a >= p->hi) {
            p = nullptr;
            auto it = imported.upper_bound(a);
            if (it == imported.begin()) continue;
            --it;
            if (a < it->second.hi) p = &it->second;
            if (!p) continue;
        }
        if (!p->shadow) continue;
        if (sync_keeps && p->mirror && p->mstate == Pool::MIRROR_ON) continue;   // (issue 89: its syncs keep the shadow: shadow_sync_copies)
        const uint64_t i = (a - p->lo) >> kPageShift;
        p->shadow_known[i >> 6] &= ~(1ull << (i & 63));
    }
}
// (the pass's pipeline: 16 bytes of push constants and no descriptors, its buffers by address; made once)
struct WbdPipe {
    bool tried = false;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
} wbd_pipe;
bool wbd_pipe_ready() {
    if (wbd_pipe.tried) return wbd_pipe.pipe != VK_NULL_HANDLE;
    wbd_pipe.tried = true;
    // (issue 89: the pass no longer votes across a subgroup (shaders/wb_diff.comp), it writes the vectors that differ and no others)
    const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pr;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreatePipelineLayout(dev.device, &li, nullptr, &wbd_pipe.layout) == VK_SUCCESS) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof WB_DIFF_COMP_SPV;
        mi.pCode = WB_DIFF_COMP_SPV;
        IntelDriverGate gate;
        if (extern_guarded_shader_module(&mi, &m) == VK_SUCCESS) {
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = m;
            ci.stage.pName = "main";
            ci.layout = wbd_pipe.layout;
            if (extern_guarded_compute(VK_NULL_HANDLE, &ci, &wbd_pipe.pipe) != VK_SUCCESS)
                wbd_pipe.pipe = VK_NULL_HANDLE;
            vkDestroyShaderModule(dev.device, m, nullptr);
        }
    }
    const bool ok = wbd_pipe.pipe != VK_NULL_HANDLE;
    logf("vk: write-back diff %s", ok ? "on (RX_VK_WB_DIFF=0: off)" : "off: its pipeline was not made");
    return ok;
}
void shadow_written(const uint32_t* pages, int64_t n) {
    if (n <= 0 || !wb_diff_on()) return;
    std::lock_guard lk(shadow_written_mu);
    if (shadow_written_pages.size() > (8u << 20)) {   // (no write-back has read them for a long while: all of them, then)
        shadow_written_all = true;
        shadow_written_pages.clear();
        return;
    }
    shadow_written_pages.insert(shadow_written_pages.end(), pages, pages + n);
}
// (issue 89, RX_VK_WB_SHADOW_SYNC, on by default; =0 off) The write-back's diff writes back the words of a written run in which the
// mirror differs from the shadow, and the shadow is to hold what the mirror held before the GPU wrote. A page the CPU wrote was made
// unknown to the shadow (shadows_forget_written) and read again from guest memory by the write-back, on the GPU, after the
// submission's work: the CPU's stores made after the mirror's sync (the game's threads run a frame ahead of the replay) were then
// in the shadow and not in the mirror, so they differed, and the mirror's older words went back over them. The lock-on ring's
// pointers (issue 89): f_812f0fc0 stores an element's fields into a 16 KB pool a compute program updates in place; elements 1..3
// went back to the game's 0x6f fill and only one or two of the four pointers were drawn. Now a mirror sync copies the pages it
// copies into the mirror into the shadow too, from the same sources, and a mirrored pool's pages are not made unknown by the CPU's
// writes: the shadow is the mirror as the GPU found it, and only the GPU's own words differ. (A page the sync takes live from guest
// memory is read twice, by the mirror's copy and the shadow's, a few microseconds apart in the same command buffer.)
bool wb_shadow_sync_on() {
    static const bool on = wb_diff_on() && (!getenv("RX_VK_WB_SHADOW_SYNC") || atoi(getenv("RX_VK_WB_SHADOW_SYNC")) != 0);
    return on;
}
// (pools_mu held; a mirror sync of p, its copies into the mirror as the three lists say, pool offsets as destinations) The same copies
// into p's shadow, in the upload command buffer; the pages they cover whole are known to the shadow, a page partly covered keeps
// what it was (known: the shadow had the mirror's other words; unknown: the write-back reads it whole as before). Live pages of a
// pool not imported now (no guest memory buffer) are made unknown instead
void shadow_sync_copies(Pool& p, const std::map<VkBuffer, std::vector<VkBufferCopy>>& cap_runs, const std::vector<VkBufferCopy>& live,
                        const std::map<VkBuffer, std::vector<VkBufferCopy>>& late_runs) {
    if (!p.shadow || p.shadow_known.empty()) return;
    VkCommandBuffer up = VK_NULL_HANDLE;
    static thread_local std::vector<std::pair<uint64_t, uint64_t>> cover;   // (pool offset, bytes)
    cover.clear();
    auto copy = [&](VkBuffer src, const std::vector<VkBufferCopy>& rs) {
        if (rs.empty()) return;
        if (!up) up = upload_command_buffer();
        vkCmdCopyBuffer(up, src, p.shadow, (uint32_t)rs.size(), rs.data());
        for (const VkBufferCopy& r : rs) cover.push_back({r.dstOffset, r.size});
    };
    for (const auto& [buf, rs] : cap_runs) copy(buf, rs);
    for (const auto& [buf, rs] : late_runs) copy(buf, rs);
    if (p.memory && p.buffer)
        copy(p.buffer, live);
    else
        for (const VkBufferCopy& r : live) shadow_forget(p, r.dstOffset, r.size);
    if (cover.empty()) return;
    std::sort(cover.begin(), cover.end());
    const uint64_t pool_n = p.hi - p.lo;
    // (the pages covered whole by the union of the copies)
    uint64_t run_lo = cover[0].first, run_hi = cover[0].first + cover[0].second;
    auto mark = [&](uint64_t lo, uint64_t hi) {
        for (uint64_t pg = (lo + 4095) >> kPageShift; pg < ((hi >> kPageShift) + (hi == pool_n && (hi & 4095) ? 1 : 0)); pg++)
            if ((pg >> 6) < p.shadow_known.size()) p.shadow_known[pg >> 6] |= 1ull << (pg & 63);
    };
    for (size_t k = 1; k < cover.size(); k++) {
        if (cover[k].first <= run_hi) {
            run_hi = std::max(run_hi, cover[k].first + cover[k].second);
            continue;
        }
        mark(run_lo, run_hi);
        run_lo = cover[k].first, run_hi = cover[k].first + cover[k].second;
    }
    mark(run_lo, run_hi);
}
// A run of a pool (offsets, in whole words) as the pass's chunks, in order: the words before its first 16-byte vector, the
// vectors 64 KB at most at a time, the words after the last; emit(offset, bytes, vectors). (tests/test_wb_diff_split.py)
template <class F> void wbd_split(uint64_t at, uint64_t size, F&& emit) {
    const uint64_t end = at + size;
    const uint64_t body = std::min<uint64_t>(end, (at + 15) & ~(uint64_t)15), body_end = std::max<uint64_t>(body, end & ~(uint64_t)15);
    if (body > at) emit(at, body - at, false);
    for (uint64_t a = body; a < body_end;) {
        const uint64_t len = std::min<uint64_t>(body_end - a, 64u << 10);
        emit(a, len, true);
        a += len;
    }
    if (end > body_end) emit(body_end, end - body_end, false);
}
struct WbdChunk {   // (shaders/wb_diff.comp's Chunk)
    uint64_t mirror, shadow, guest;
    uint32_t count, vecs;   // (16-byte vectors when vecs is 1, else words)
};
// (the pass's tables, mapped, a ring: one is taken again once the submission that read it is done)
struct WbdTable {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    uint8_t* map = nullptr;
    VkDeviceAddress address = 0;
    uint64_t bytes = 0, value = 0;
};
WbdTable wbd_tables[64];
int wbd_table_next = 0;
WbdTable* wbd_table_get(uint64_t bytes) {
    WbdTable& t = wbd_tables[wbd_table_next];
    if (t.value > mem_completed) return nullptr;   // (still read by a submission the GPU has not done)
    if (t.bytes < bytes) {
        if (t.buf) destroy_buffer(t.buf, t.alloc);
        t = {};
        const uint64_t n = std::max<uint64_t>(128u << 10, (bytes + 65535) & ~65535ull);
        void* map = nullptr;
        MemKindScope mem_kind_(MemKind::Staging);   // (TICK-038: RX_VK_RES_LOG)
        if (!create_buffer(n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, t.buf, t.alloc, &map) ||
            !map) {
            if (t.buf) destroy_buffer(t.buf, t.alloc);
            t = {};
            return nullptr;
        }
        VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        da.buffer = t.buf;
        t.address = vkGetBufferDeviceAddress(dev.device, &da);
        t.map = (uint8_t*)map;
        t.bytes = n;
    }
    wbd_table_next = (wbd_table_next + 1) % 64;
    t.value = rec_value_of();
    return &t;
}

// ---- (FOLIAGE2) the guessed heads' checked write-back on the GPU, at the part's end (shaders/wb_guess.comp) ----
// CRASH3's checked write-back (RX_VK_WB_GUESS_CHECKED) staged a bare entry's head and wrote its words from the CPU at a later
// memory_end_submission (guess_apply), while wb_pages_note promised them done at the part's own timeline value. The culling
// chains' counts and records there (OoT's foliage) then reached guest memory one part or more late: the next part's mirror
// sync (the head's page is always stamped written, vk_draw.cpp memory_stamp_gpu) and the captures' late fix read the import
// without them and put the older words back over the GPU's in the mirror; the next pass read old counts and plants vanished
// for a frame while the camera moved (owner, 25 Nov; RX_VK_WB_GUESS_CHECKED=0 showed none). And the next binding's snapshot,
// taken before that late write, then took it for a CPU write: the following part's words were left out. Here, for a pool with
// an import, the check runs on the GPU in the part's own command buffer, where the whole copy was (the old timing): a word goes
// into guest memory only when the mirror's differs from the snapshot at the binding (the GPU changed it) and guest memory still
// holds the snapshot or the value this pass wrote there last (the "ours" table, keyed by the word's guest address): never over
// a CPU write but for the pass's own read-then-write window, and only for words the GPU changed, which a stale entry's never are
// (CRASH3's heap blocks). The CPU-staged path stays for pools without an import. RX_VK_WB_GUESS_GPU=0: CRASH3's staged form.
bool wb_guess_gpu_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_WB_GUESS_GPU");
        const bool on = !e || atoi(e) != 0;
        logf("vk: a guessed head's checked write-back %s (RX_VK_WB_GUESS_GPU)",
             on ? "runs on the GPU at its part's end (pools with an import)" : "is staged and written by the CPU later, as CRASH3's");
        return on;
    }();
    return v;
}
struct GgChunk {   // (shaders/wb_guess.comp's Chunk)
    uint64_t mirror, snap, guest, gaddr;
    uint32_t count, pad;
};
static_assert(sizeof(GgChunk) == 40);
constexpr uint32_t kGgOursEntries = 1u << 18;   // (16 bytes each: 4 MB)
struct GgPipe {
    bool tried = false, ours_filled = false;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkBuffer ours = VK_NULL_HANDLE;
    VmaAllocation ours_alloc = nullptr;
    VkDeviceAddress ours_address = 0;
} gg_pipe;
bool gg_pipe_ready() {
    if (gg_pipe.tried) return gg_pipe.pipe != VK_NULL_HANDLE;
    gg_pipe.tried = true;
    if (!create_buffer((uint64_t)kGgOursEntries * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                       VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, gg_pipe.ours, gg_pipe.ours_alloc, nullptr)) {
        logf("vk: guessed heads on the GPU: off, no buffer for its table");
        return false;
    }
    VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    da.buffer = gg_pipe.ours;
    gg_pipe.ours_address = vkGetBufferDeviceAddress(dev.device, &da);
    const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 40};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pr;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreatePipelineLayout(dev.device, &li, nullptr, &gg_pipe.layout) == VK_SUCCESS) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof WB_GUESS_COMP_SPV;
        mi.pCode = WB_GUESS_COMP_SPV;
        IntelDriverGate gate;
        if (extern_guarded_shader_module(&mi, &m) == VK_SUCCESS) {
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = m;
            ci.stage.pName = "main";
            ci.layout = gg_pipe.layout;
            if (extern_guarded_compute(VK_NULL_HANDLE, &ci, &gg_pipe.pipe) != VK_SUCCESS) gg_pipe.pipe = VK_NULL_HANDLE;
            vkDestroyShaderModule(dev.device, m, nullptr);
        }
    }
    const bool ok = gg_pipe.pipe != VK_NULL_HANDLE;
    logf("vk: guessed heads on the GPU: %s", ok ? "pipeline made" : "off, its pipeline was not made (CRASH3's staged form)");
    return ok;
}
// (a part's table, host-visible, a ring as wbd_tables: the chunks, the snapshots' bytes, then the log the pass writes)
struct GgTable {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    uint8_t* map = nullptr;
    VkDeviceAddress address = 0;
    uint64_t bytes = 0, value = 0, log_at = 0;
    uint32_t log_cap = 0;
    bool pending = false;   // (its log not read yet)
};
GgTable gg_tables[64];
int gg_table_next = 0;
int64_t st_gg_runs = 0, st_gg_words = 0, st_gg_written = 0, st_gg_cpu = 0, st_gg_ours = 0, st_gg_staged = 0;
uint32_t gg_log_cap() {
    static const uint32_t v = [] { const char* e = getenv("HL_TRACE_WB"); return e && atoi(e) != 0 ? 16384u : 0u; }();
    return v;
}
/// The logs of the parts the GPU has done: counts, and (HL_TRACE_WB) the words written, traced where they landed. pools_mu held
void gg_logs_read(uint64_t done) {
    for (GgTable& t : gg_tables) {
        if (!t.pending || t.value > done) continue;
        t.pending = false;
        invalidate_mapped(t.alloc, t.bytes);
        uint32_t head[4];
        std::memcpy(head, t.map + t.log_at, sizeof head);
        st_gg_written += head[0], st_gg_cpu += head[1], st_gg_ours += head[2];
        const uint32_t n = std::min(head[3], t.log_cap);
        if (n) {   // (sorted and merged into spans, as the trace's watch reads write-backs)
            static thread_local std::vector<uint64_t> at;
            at.resize(n);
            for (uint32_t k = 0; k < n; k++) {
                uint32_t w[2];
                std::memcpy(w, t.map + t.log_at + 16 + 8ull * k, 8);
                at[k] = (uint64_t)w[1] << 32 | w[0];
            }
            std::sort(at.begin(), at.end());
            for (uint32_t k = 0; k < n;) {
                uint32_t e = k + 1;
                while (e < n && at[e] <= at[e - 1] + 4) e++;
                trace_gpu(MKWVK_TRACE_WRITEBACK, at[k], at[e - 1] + 4 - at[k], 0, t.value);
                k = e;
            }
        }
    }
    static int64_t told_at;
    if (st_gg_runs - told_at >= 20000) {
        told_at = st_gg_runs;
        logf("vk: guessed write-backs on the GPU (bare storage entries' heads): %lld runs, %lld words checked; %lld words written "
             "(%lld of them over this pass's own last write), %lld left to the CPU; %lld runs staged (no import)",
             (long long)st_gg_runs, (long long)st_gg_words, (long long)st_gg_written, (long long)st_gg_ours, (long long)st_gg_cpu,
             (long long)st_gg_staged);
    }
}
GgTable* gg_table_get(uint64_t bytes) {
    GgTable& t = gg_tables[gg_table_next];
    if (t.value > mem_completed) return nullptr;   // (still read by a part the GPU has not done)
    if (t.pending) gg_logs_read(mem_completed);
    if (t.bytes < bytes) {
        if (t.buf) destroy_buffer(t.buf, t.alloc);
        t = {};
        const uint64_t n = std::max<uint64_t>(64u << 10, (bytes + 65535) & ~65535ull);
        void* map = nullptr;
        MemKindScope mem_kind_(MemKind::Staging);
        if (!create_buffer(n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, t.buf, t.alloc, &map) ||
            !map) {
            if (t.buf) destroy_buffer(t.buf, t.alloc);
            t = {};
            return nullptr;
        }
        VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        da.buffer = t.buf;
        t.address = vkGetBufferDeviceAddress(dev.device, &da);
        t.map = (uint8_t*)map;
        t.bytes = n;
    }
    gg_table_next = (gg_table_next + 1) % 64;
    t.value = rec_value_of();
    return &t;
}

// ---- (WBL1, ProjectReLink's RX_VK_WB_LAZY by pixl27) the write-back put off to the frame's end: see wbl_on, above ----
namespace {   // (with wbl_sync_flush's declaration before mirror_sync)
/// (pools_mu held; memory_note_readback) The CPU reads [guest, guest + size) of GPU results (invalidate): its pages are shared from now
/// on, never put off, and a page that is put off now is copied whole at the next recording's end (the CPU wrote none of it since). This
/// first read of a page not read before sees guest memory as it is (counted); ProjectReLink's version leaves it at that
void wbl_note_read(uint64_t guest, uint64_t size) {
    if (!size || !wbl_on()) return;
    const uint64_t end = guest + size;
    auto it = imported.upper_bound(guest);
    if (it != imported.begin()) --it;
    for (; it != imported.end() && it->second.lo < end; ++it) {
        Pool& p = it->second;
        if (p.hi <= guest || !p.shadow) continue;
        wbl_tables(p);
        const uint64_t a = std::max(guest, p.lo), b = std::min(end, p.hi);
        for (uint64_t pi = (a - p.lo) >> kPageShift; pi <= (b - 1 - p.lo) >> kPageShift && (pi >> 6) < p.wbl_mixed.size(); pi++) {
            const uint64_t bit = 1ull << (pi & 63);
            p.wbl_mixed[pi >> 6] |= bit;
            if (!(p.wbl_pending[pi >> 6] & bit)) continue;
            // (a page the CPU wrote since it was put off is written back by its pool's next sync, before its copy from guest memory)
            if (page_gen((p.lo >> kPageShift) + pi) != p.wbl_gen[pi] || !p.mirror || !p.buffer) continue;
            p.wbl_pending[pi >> 6] &= ~bit;
            p.wbl_pending_n--;
            if (wbl_guard_on()) wbl_guard_disarm(p, pi << kPageShift, (pi + 1) << kPageShift);
            wbl_orphans.push_back({&p, p.mirror, p.buffer, pi << kPageShift, std::min<uint64_t>((pi + 1) << kPageShift, p.hi - p.lo)});
            shadow_forget(p, pi << kPageShift, 4096);   // (the copy is whole: the next write-back reads the page into the shadow first)
            st_wbl_at_read++;
        }
    }
}
/// (pools_mu held) The runs of p this submission wrote, less the whole pages that can wait for the frame's flush: those are
/// noted in p.wbl_pending and left out
void wbl_put_off(Pool& p, std::vector<VkBufferCopy>& runs) {
    static const uint64_t min_run = wb_defer::min_run_bytes(getenv("RX_VK_WB_LAZY_MIN_KB"));
    const uint64_t pool_n = p.hi - p.lo, pool_pages = (pool_n + 4095) >> kPageShift, page0 = p.lo >> kPageShift;
    const uint32_t quiet = wbl_quiet_frames();
    static const uint32_t hot_need = wb_defer::hot_frames(getenv("RX_VK_WB_LAZY_HOT"));
    static thread_local std::vector<VkBufferCopy> out;
    out.clear();
    bool any = false;
    for (const VkBufferCopy& r : runs) {
        const uint64_t lo = r.dstOffset, hi = r.dstOffset + r.size;
        const uint64_t first = (lo + 4095) >> kPageShift, last = std::min(hi >> kPageShift, pool_pages);   // (its whole pages)
        if (!wb_defer::run_eligible(r.dstOffset, r.size, min_run, first, last, false) || replay_tex_storage_in(p.lo + lo, r.size)) {
            out.push_back(r);
            continue;
        }
        wbl_tables(p);
        uint64_t kept_from = lo;           // (where the piece written back now starts)
        uint64_t arm_lo = 0, arm_hi = 0;   // (RX_VK_WB_GUARD: the pages newly put off, a run at a time)
        for (uint64_t pg = first; pg < last; pg++) {
            const uint64_t bit = 1ull << (pg & 63), a = pg << kPageShift;
            const bool known = (pg >> 6) < p.shadow_known.size() && (p.shadow_known[pg >> 6] & bit);
            const bool mixed = (p.wbl_mixed[pg >> 6] & bit) != 0;
            const bool flushing = (p.wbl_flushing[pg >> 6] & bit) != 0;   // (its turn in the flush is this recording: written back now)
            const bool read = !rb_pages.empty() && rb_pages.count((uint32_t)(page0 + pg)) != 0;
            const uint64_t age = wbl_frame_now - p.wbl_cpu_frame[pg];
            // (the frames running the GPU has written this page, counted once a frame)
            if (p.wbl_seen[pg] != wbl_frame_now) {
                p.wbl_streak[pg] = p.wbl_seen[pg] + 1 == wbl_frame_now ? (uint8_t)std::min<unsigned>(255u, p.wbl_streak[pg] + 1u) : 1;
                p.wbl_seen[pg] = wbl_frame_now;
            }
            if (!wb_defer::hot_enough(p.wbl_streak[pg], hot_need)) continue;
            if (!wb_defer::page_may_wait(known, mixed, read, flushing, age, quiet)) {
                // (a page the CPU wrote lately is one it may read as well: OoT's f_80361c80 reads the counters the GPU left at the
                // head of 18 buffers of the 144 MB pool and clears them, every frame (ProjectReLink's guard, hs1040). Such a page is
                // written back at once; a pool's pages all start that way: wbl_tables)
                if (known && !mixed && !read && !flushing) st_wbl_cpu_recent++;
                continue;
            }
            if (a > kept_from) out.push_back({kept_from, kept_from, a - kept_from});
            kept_from = a + 4096;
            if (!(p.wbl_pending[pg >> 6] & bit)) {
                p.wbl_pending[pg >> 6] |= bit;
                if (!p.wbl_pending_n++) wbl_pending_pools.push_back(&p);
                if (wbl_guard_on()) {
                    if (arm_hi != pg) {
                        wbl_guard_arm(p, arm_lo, arm_hi);
                        arm_lo = pg;
                    }
                    arm_hi = pg + 1;
                }
            }
            p.wbl_gen[pg] = page_gen(page0 + pg);
            st_wbl_put_off++;
            any = true;
        }
        if (arm_hi > arm_lo) wbl_guard_arm(p, arm_lo, arm_hi);
        if (hi > kept_from) out.push_back({kept_from, kept_from, hi - kept_from});
    }
    if (any) runs.assign(out.begin(), out.end());
}
/// (pools_mu held; a mirror sync) The pages of p put off that the CPU has written since (offsets): the pass for them, into the
/// upload command buffer, ahead of the sync's copies. false: not done (the copies then bring guest memory's older words)
bool wbl_sync_flush(Pool& p, const std::vector<uint64_t>& offs) {
    if (offs.empty()) return true;
    WbdTable* t = p.shadow && p.address && p.mirror && wbd_pipe_ready() ? wbd_table_get(offs.size() * sizeof(WbdChunk)) : nullptr;
    if (!t) {
        st_wbl_no_table += (int64_t)offs.size();
        static int logged;
        if (logged++ < 8)
            logf("vk: write-back put off: %zu pages of pool %#llx the CPU wrote could not be written back before their sync",
                 offs.size(), (unsigned long long)p.lo);
        return false;
    }
    VkBufferDeviceAddressInfo mda{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    mda.buffer = p.mirror;
    const VkDeviceAddress mirror_address = vkGetBufferDeviceAddress(dev.device, &mda);
    const uint64_t pool_n = p.hi - p.lo;
    static thread_local std::vector<WbdChunk> chunks;
    chunks.clear();
    for (const uint64_t at : offs) {
        const uint64_t len = std::min<uint64_t>(4096, pool_n - at) & ~(uint64_t)15;
        if (len) chunks.push_back({mirror_address + at, p.shadow_address + at, p.address + at, (uint32_t)(len / 16), 1u});
    }
    if (chunks.empty()) return true;
    memcpy(t->map, chunks.data(), chunks.size() * sizeof(WbdChunk));
    flush_mapped(t->alloc, chunks.size() * sizeof(WbdChunk));
    VkCommandBuffer up = upload_command_buffer();
    transfer_barrier(up);   // (the mirror as the work before left it)
    vkCmdBindPipeline(up, VK_PIPELINE_BIND_POINT_COMPUTE, wbd_pipe.pipe);
    const struct { uint64_t table; uint32_t count, pad; } pc{t->address, (uint32_t)chunks.size(), 0};
    vkCmdPushConstants(up, wbd_pipe.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    const uint32_t n = (uint32_t)chunks.size();
    checkpoint_mark(up, n, 'w');   // (its own marker: a fault in the diff pass reads as the diff, not the last pool's copy)
    vkCmdDispatch(up, std::min<uint32_t>(n, 65535u), (n + 65534u) / 65535u, 1);
    transfer_barrier(up);   // (guest memory with those words, before the copies read it)
    // (the shadow of those pages now holds the GPU's words and the CPU's old ones: not what guest memory will hold once the sync
    // has copied it into the mirror. Unknown again: the next write-back reads them from guest memory first)
    for (const uint64_t at : offs) shadow_forget(p, at, 4096);
    st_wbl_at_sync += (int64_t)offs.size();
    return true;
}
}   // namespace
/// (the frame's end, vk_replay.cpp do_present) true when pages wait for the frame's flush
bool memory_wb_pending() {
    {   // (WBL1: what the write-backs compare, a frame, with the put off on or off: the A/B's number)
        static int64_t presents, l_wb;
        if (++presents % 600 == 0) {
            logf("vk: write-back runs (600 frames): %.1f MB a frame in the runs the write-back's diff compares or copies "
                 "(RX_VK_WB_LAZY %s)", (double)(st_wb_bytes - l_wb) / 600.0 / 1048576.0, wbl_on() ? "on" : "off");
            l_wb = st_wb_bytes;
        }
    }
    if (!wbl_on()) return false;
    // (RX_VK_WB_LAZY_FRAMES=<n>: a page put off is written back within n presents. ProjectReLink MEASURED with 1, all of them every
    // frame: no gain, the ~13600 pages put off a frame are other pages each frame (53 MB), not the same ranges compared nine times, so
    // once a frame compares as much. With 30, all of them every 30th frame: 8 times less compared. The flush is spread: each frame
    // the 64-page words whose index is the frame's number modulo n, so no frame has the whole of it to copy)
    std::lock_guard lk(pools_mu);
    wbl_frame_now++;
    if (wbl_frame_now % 600 == 0) {
        logf("vk: write-back put off (600 frames): %.1f pages a frame put off, %.1f written back at the flush, %.2f at a "
             "sync (the CPU wrote them), %.2f at a CPU read of them, %.1f not put off (the CPU wrote them lately), %lld left to a pool "
             "without its shadow (%lld pages the CPU wrote since stayed), %lld not written back before a sync",
             st_wbl_put_off / 600.0, st_wbl_flushed / 600.0, st_wbl_at_sync / 600.0, st_wbl_at_read / 600.0, st_wbl_cpu_recent / 600.0,
             (long long)st_wbl_orphaned, (long long)st_wbl_orphan_skipped, (long long)st_wbl_no_table);
        st_wbl_put_off = st_wbl_flushed = st_wbl_at_sync = st_wbl_at_read = st_wbl_cpu_recent = 0;
        if (wbl_guard_on()) wbl_guard_report(600);   // (the pages armed, and the reads and writes that found them armed)
    }
    const uint64_t period = wbl_period(), phase = wbl_frame_now % period;
    // (RX_VK_WB_LAZY_OWN=1: all of them every n-th frame, in a recording of their own)
    const uint64_t step = wbl_flush_own() ? 1 : period;
    if (wbl_flush_own() && phase) return false;
    bool any = false, left = false;
    for (const Pool* p : wbl_pending_pools) {
        if (!p->wbl_pending_n) continue;
        left = true;
        for (size_t w = step > 1 ? (size_t)phase : 0; w < p->wbl_pending.size() && !any; w += (size_t)step) any = p->wbl_pending[w] != 0;
        if (any) return true;
    }
    if (!left) wbl_pending_pools.clear();
    return false;
}
/// (between a recording's memory_begin_submission and memory_end_submission) this frame's share of the pages put off, into
/// that recording's write-back, none of it put off again
void memory_wb_flush_queue() {
    std::lock_guard lk(pools_mu);
    static thread_local std::vector<std::pair<uint64_t, uint64_t>> runs;
    static thread_local std::vector<Pool*> keep;
    keep.clear();
    const uint64_t period = wbl_flush_own() ? 1 : wbl_period(), phase = wbl_frame_now % period;
    for (Pool* p : wbl_pending_pools) {
        if (!p->wbl_pending_n || std::find(keep.begin(), keep.end(), p) != keep.end()) continue;
        runs.clear();
        wbl_pending_take(*p, runs, period, phase, !wbl_flush_own());
        if (p->wbl_pending_n) keep.push_back(p);
        if (!p->mirror || !p->buffer || p->mstate != Pool::MIRROR_ON) continue;   // (its mirror went: nothing to write back from)
        uint32_t g = 0;
        for (const auto& [lo, hi] : runs) {
            lists().writebacks.push_back({p, lo, hi});
            st_wbl_flushed += (int64_t)((hi - lo + 4095) >> kPageShift);
            // (a page of it a capture took since: that copy has the words from before the GPU's. Stamped, so that the next
            // sync reads the page in guest memory, where the flush will have put them, and not in the capture)
            for (uint64_t page = (p->lo + lo) >> kPageShift; page < (p->lo + hi + 4095) >> kPageShift; page++) {
                const CapEntry e = cap_entry(page);
                if (!e.gen || e.gen != page_gen(page)) continue;
                if (!g) g = ++gen_now, gen_cpu_last = g;
                stamp_page(page, g);
            }
        }
        if (g) cap_view_bump();
    }
    wbl_pending_pools.assign(keep.begin(), keep.end());
    if (wbl_flush_own()) wbl_no_defer = true;
}
/// (vk_replay.cpp do_present) RX_VK_WB_LAZY_OWN=1: the flush as it was first made, every page put off once every
/// RX_VK_WB_LAZY_FRAMES presents in a recording of its own after the present's. By default it is part of the present's
/// recording, a share of the pages each frame. (ProjectReLink MEASURED that share in a recording of its own every frame as worse
/// than no put off at all: a submission more a frame)
bool memory_wb_flush_own() {
    return wbl_flush_own();
}
void memory_wb_texture(uint64_t gpu, uint64_t size) {
    if (!size || !wbl_on()) return;
    std::lock_guard lk(pools_mu);
    wbl_note_read(gpu, size);
}
namespace {
/// (pools_mu held; a recording's end) The orphans' copies, whole pages from the mirrors the pools had into the guest memory buffers
/// they had; a dead mirror that waited for them may then be destroyed once this recording is done
void wbl_orphans_record(VkCommandBuffer cmd) {
    if (wbl_orphans.empty()) return;
    transfer_barrier(cmd);
    static thread_local std::vector<VkBufferCopy> rs;
    for (size_t i = 0; i < wbl_orphans.size();) {
        const VkBuffer m = wbl_orphans[i].mirror, g = wbl_orphans[i].guest;
        rs.clear();
        for (; i < wbl_orphans.size() && wbl_orphans[i].mirror == m && wbl_orphans[i].guest == g; i++)
            rs.push_back({wbl_orphans[i].lo, wbl_orphans[i].lo, wbl_orphans[i].hi - wbl_orphans[i].lo});
        vkCmdCopyBuffer(cmd, m, g, (uint32_t)rs.size(), rs.data());
    }
    for (const WbOrphan& o : wbl_orphans) {
        wb_pages_note(o.p->lo + o.lo, o.p->lo + o.hi, rec_value_of());   // (EvilBoyce: a CPU read of them waits for this copy)
        st_wb_bytes += (int64_t)(o.hi - o.lo);
    }
    transfer_barrier(cmd);
    wbl_orphans.clear();
    for (DeadMirror& d : dead_mirrors)
        if (d.value == kWblHold) d.value = rec_value_of();
}
}   // namespace

/// (2026-11-19) the host's checked write of a GPU result into guest memory (host/nvdrv.c hos_gpu_write_live: only inside a live
/// NVN pool, not over a page the CPU wrote since its last collection), found by name in the exe. The Linux exe exports it since
/// nx2/build.py's HOST_EXPORTS lists it; before, it had none there: lazy_apply dropped every staged page of the lazy release as
/// "no live pool" (kRelDead), and memory_staged_apply wrote the never-imported pools' write-backs unchecked (host->gpu_write).
/// RX_VK_WRITE_LIVE=0: not looked up, as then (said once in the log either way)
using WriteLive = int (*)(uint64_t, const void*, uint64_t);
WriteLive write_live_fn() {
    static const WriteLive f = [] {
        const char* e = getenv("RX_VK_WRITE_LIVE");
        const bool want = !e || atoi(e) != 0;
        const WriteLive fn = want ? (WriteLive)(void*)GetProcAddress(GetModuleHandleA(nullptr), "hos_gpu_write_live") : nullptr;
        logf("vk: the host's checked write of left-out write-backs (hos_gpu_write_live): %s",
             fn ? "found" : !want ? "not looked up (RX_VK_WRITE_LIVE=0)" : "not in the exe");
        return fn;
    }();
    return f;
}

/// (2026-11-14) the staged left-out write-backs whose submission is done, into guest memory page by page: each one checked
/// again here (its write generation against the mirror's sync, cpu_pages), then by the host under the lock pool Finalize takes
/// (a live pool, no CPU write since the last collection). The pages written are stamped (a mirror or a read of them takes
/// guest memory from now on); every piece leaves the left-out set. pools_mu held
void lazy_apply() {
    if (lazy_stages.empty()) return;
    const WriteLive write_live = write_live_fn();
    const uint64_t done = vk_timeline_completed();
    for (auto it = lazy_stages.begin(); it != lazy_stages.end();) {
        if (it->value > done) {
            ++it;
            continue;
        }
        uint64_t bytes = 0;
        for (const auto& pc : it->pieces) bytes = std::max<uint64_t>(bytes, pc.off + pc.n);
        invalidate_mapped(it->alloc, bytes);
        for (const auto& pc : it->pieces) {
            const uint32_t page = (uint32_t)(pc.guest >> kPageShift);
            bool cpu = false;
            {
                std::lock_guard nk(nvn_pools_mu);
                cpu = cpu_pages.count(page) != 0;
                skipped_pages.erase(page);
            }
            int verdict = lazy_apply_verdict(page_gen(page), it->synced, cpu);
            if (verdict == kRelCopy)
                verdict = lazy_host_verdict(write_live ? write_live(pc.guest, (const uint8_t*)it->map + pc.off, pc.n) : 0);
            st_apply_by[verdict]++;
            if (verdict == kRelCopy) {
                st_lazy_written_back += pc.n;
                trace_gpu(MKWVK_TRACE_LAZY, pc.guest, pc.n, 0, it->value);   // (HL_TRACE: the staged release's write, as it lands)
                memory_stamp(pc.guest, pc.n);
            }
        }
        destroy_buffer(it->buf, it->alloc);
        it = lazy_stages.erase(it);
    }
}
// ---- (RX_VK_POOL_MIRROR) the write-backs of never-imported pools, through staging ----
// The GPU's writes into a mirror reached guest memory by a GPU copy into the pool's import, done when the submission's timeline
// value is. Without an import the submission copies the written runs into a host-cached staging buffer instead, and the first
// thread to see that value done (memory_staged_apply: vk_replay.cpp's completed() and its waits, before they report it) writes them
// into guest memory, page by page through the host's hos_gpu_write_live (only inside a live NVN pool, and not over a page the CPU
// wrote since its last collection: the staged lazy release's rules), so whoever then reads guest memory finds them there, as it did
// through the import.
struct StagedWb {
    uint64_t value = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    uint64_t bytes = 0, cap = 0;   // (what it holds, and the buffer's size)
    // (guest address, offset in the staging buffer, size, checked: kStagedChecked | the run's offset in snaps, or 0)
    std::vector<std::array<uint64_t, 4>> runs;
    std::vector<uint8_t> snaps;   // (CRASH3: a checked run's snapshot, size bytes, then size bytes of 1 known / 0 not)
};
std::mutex staged_mu;
std::deque<StagedWb> staged_wbs;   // (by value; staged_mu)
// (applied: kept for the next submissions' write-backs, up to 16 buffers and 256 MB; staged_mu. A buffer made and freed every
// submission, ~200 a second, cost the replay more than the copies)
std::vector<StagedWb> staged_free;
std::atomic<uint64_t> staged_min{~0ull};
int64_t st_sw_runs = 0, st_sw_bytes = 0, st_sw_pages_written = 0, st_sw_pages_cpu = 0, st_sw_pages_dead = 0, st_sw_pages_same = 0;
// (CRASH3: the guessed ranges' checked write-back, by page piece; staged_mu)
constexpr uint64_t kStagedChecked = 1ull << 63;
int64_t st_gw_runs = 0, st_gw_same = 0, st_gw_written = 0, st_gw_words = 0, st_gw_cpu_words = 0, st_gw_host_cpu = 0, st_gw_dead = 0;
// (a checked piece whose submission is done: guest address, the mirror's bytes, the snapshot, the known mask (n bytes each).
// memory_staged_apply runs in completed(), which a host path may call holding the host's lock, and the host's write takes that
// lock: the pieces are written at the next memory_end_submission instead (guess_apply), as lazy_apply writes its own; staged_mu)
struct GuessPiece {
    uint64_t guest, value;
    std::vector<uint8_t> bytes;
};
std::vector<GuessPiece> guess_pieces;
}  // namespace mkwvk
namespace mkwvk {
/// (CRASH3) one page piece [a, e) of a guessed range: src the mirror's bytes after the submission, snap and known its snapshot
/// (guest memory at the binding, as the mirror's sync took it): only the words the GPU changed and the CPU did not, through the
/// host's checked write (a live pool; on a page written since the host's last collection, the plain write: each word was just
/// found as the snapshot has it). memory_end_submission (guess_apply), pools_mu held
void staged_checked_piece(uint64_t a, uint64_t e, const uint8_t* src, const uint8_t* snap, const uint8_t* known, uint64_t value,
                          WriteLive write_live, uint8_t* base) {
    if (!base) {
        st_gw_dead++;
        return;
    }
    bool any = false;
    st_gw_cpu_words += (int64_t)wb_guess::gpu_words(base + a, src, snap, known, e - a, [&](uint64_t at, uint64_t n) {
        int r = write_live ? write_live(a + at, src + at, n) : 2;
        if (r == 2) st_gw_host_cpu++, r = host->gpu_write(a + at, src + at, n) ? 1 : 0;
        if (r == 1) {
            any = true;
            st_gw_words += (int64_t)((n + 3) / 4);
            trace_gpu(MKWVK_TRACE_WRITEBACK, a + at, n, 0, value);   // (HL_TRACE: where it lands)
        } else {
            st_gw_dead++;
        }
    });
    (any ? st_gw_written : st_gw_same)++;
}
}  // namespace mkwvk
namespace mkwvk {
/// (CRASH3; memory_end_submission, pools_mu held) the checked pieces of the submissions done, into guest memory
void guess_apply() {
    static thread_local std::vector<GuessPiece> todo;
    {
        std::lock_guard sk(staged_mu);
        if (guess_pieces.empty()) return;
        todo.swap(guess_pieces);
    }
    const WriteLive write_live = write_live_fn();
    static uint8_t* const base = host->guest_base ? host->guest_base() : nullptr;
    for (const GuessPiece& g : todo) {
        const uint64_t n = g.bytes.size() / 3;
        staged_checked_piece(g.guest, g.guest + n, g.bytes.data(), g.bytes.data() + n, g.bytes.data() + 2 * n, g.value, write_live, base);
    }
    todo.clear();
}
}  // namespace mkwvk
void mkwvk::memory_staged_apply(uint64_t done) {
    memory_rb_check_poll(done);   // (READB2 CHECK: the refresh comparisons of the submissions done)
    if (staged_min.load(std::memory_order_acquire) > done) return;
    const WriteLive write_live = write_live_fn();
    static uint8_t* const base = host->guest_base ? host->guest_base() : nullptr;
    std::lock_guard lk(staged_mu);
    while (!staged_wbs.empty() && staged_wbs.front().value <= done) {
        StagedWb& s = staged_wbs.front();
        invalidate_mapped(s.alloc, s.bytes);
        for (const auto& [guest, off, size, check] : s.runs)
            for (uint64_t a = guest; a < guest + size;) {
                const uint64_t e = std::min(guest + size, ((a >> 12) + 1) << 12);
                const uint8_t* src = static_cast<const uint8_t*>(s.map) + off + (a - guest);
                if (check & kStagedChecked) {   // (CRASH3: a guessed range: its bytes kept for memory_end_submission, guess_apply)
                    const uint8_t* snap = s.snaps.data() + (check & ~kStagedChecked) + (a - guest);
                    GuessPiece g{a, s.value, std::vector<uint8_t>(3 * (e - a))};
                    std::memcpy(g.bytes.data(), src, e - a);
                    std::memcpy(g.bytes.data() + (e - a), snap, e - a);
                    std::memcpy(g.bytes.data() + 2 * (e - a), snap + size, e - a);
                    guess_pieces.push_back(std::move(g));
                    a = e;
                    continue;
                }
                // (most of what a write-back copies is what guest memory already holds: the same bytes left alone, no host call.
                // The import's GPU copy wrote them all, for free on the CPU; here each page written costs a call under the host's lock)
                if (base && !std::memcmp(base + a, src, e - a)) {
                    st_sw_pages_same++;
                    a = e;
                    continue;
                }
                const int r = write_live ? write_live(a, src, e - a) : (host->gpu_write(a, src, e - a) ? 1 : 0);
                (r == 1 ? st_sw_pages_written : r == 2 ? st_sw_pages_cpu : st_sw_pages_dead)++;
                a = e;
            }
        s.runs.clear(), s.snaps.clear(), s.bytes = 0;
        staged_free.push_back(std::move(s));
        {   // (CRASH3: the guessed ranges' checked write-back, every 20000 runs staged)
            static int64_t told_at;
            if (st_gw_runs - told_at >= 20000) {
                told_at = st_gw_runs;
                logf("vk: guessed write-backs (bare storage entries' heads): %lld runs staged; pieces: %lld with words the GPU wrote "
                     "(%lld words written), %lld with none; %lld words the GPU and the CPU both wrote left to the CPU; %lld spans on a page "
                     "written since the host's collection; %lld not written (no live pool)", (long long)st_gw_runs,
                     (long long)st_gw_written, (long long)st_gw_words, (long long)st_gw_same, (long long)st_gw_cpu_words,
                     (long long)st_gw_host_cpu, (long long)st_gw_dead);
            }
        }
        staged_wbs.pop_front();
    }
    staged_min.store(staged_wbs.empty() ? ~0ull : staged_wbs.front().value, std::memory_order_release);
}
namespace mkwvk {

namespace { void end_submission_impl(VkCommandBuffer cmd, MemSub& sub); }
void memory_end_submission(VkCommandBuffer cmd) {
    end_submission_impl(cmd, *sub_cur);
}
/// (stream SUB1, RX_VK_SUB_OVERLAP) the generation a submission's pools are current as of, and its synced pools marked so at once: the next submission's
/// syncs (before this one ends) take the pages written since
void memory_submission_handoff(const MemView& view) {
    std::lock_guard lk(pools_mu);
    MemSub& sub = *view.sub;
    sub.gen_end = gen_now;
    for (Pool* p : sub.synced) p->synced_gen = sub.gen_end;
}
/// A submission's end after the next one began: its value, epoch, lists and capture view are the thread's own for the time (as a segment's worker's)
void memory_end_submission_of(VkCommandBuffer cmd, uint64_t value, const MemView& view) {
    memory_recording_thread(value, view);
    end_submission_impl(cmd, *view.sub);
    memory_recording_thread_end();
}
namespace {
void end_submission_impl(VkCommandBuffer cmd, MemSub& sub) {
    std::lock_guard lk(pools_mu);
    AccumTimer acc_timer_(st_acc_end_ns);
    lazy_apply();
    guess_apply();   // (CRASH3: the guessed heads' checked pieces of the submissions done)
    {   // (RX_VK_POOL_MIRROR: beyond 16 spare staging buffers or 256 MB of them, the oldest given back)
        std::lock_guard sk(staged_mu);
        uint64_t held = 0;
        for (const StagedWb& s : staged_free) held += s.cap;
        while (!staged_free.empty() && (staged_free.size() > 16 || held > (256ull << 20))) {
            held -= staged_free.front().cap;
            destroy_buffer(staged_free.front().buffer, staged_free.front().alloc);
            staged_free.erase(staged_free.begin());
        }
    }
    StagedWb staged;   // (this submission's write-backs of never-imported pools, below)
    for (const PresyncNote& n : presync_notes) {   // (TICK-048: a pool the presync synced that no binding used after it)
        const auto it = imported.find(n.key);
        if (it != imported.end() && &it->second == n.p && n.p->last_value == n.bound_before) sst.pre_unbound += n.bytes;
    }
    presync_notes.clear();
    {   // (every 600 submissions: how the mirror syncs' dirty pages were read)
        static int64_t n, l_live, l_cap;
        if (++n % 600 == 0) {
            static int64_t l_old;
            logf("vk: mirror syncs (600 submits): %lld dirty pages from their submits' captures, %lld from earlier ones', "
                 "%lld from guest memory as it was at the replay; %zu captures kept; %lld pages the GPU wrote copied over "
                 "(%lld live); %lld kept for the GPU (RX_VK_PROTECT_BARE)", (long long)(st_sync_cap_pages - l_cap),
                 (long long)(st_sync_old_pages - l_old), (long long)(st_sync_live_pages - l_live), cap_bufs.size(),
                 (long long)st_sync_gpu_pages, (long long)st_sync_gpu_live, (long long)st_prot_kept.load());
            l_cap = st_sync_cap_pages, l_live = st_sync_live_pages, l_old = st_sync_old_pages;
            if (msync_stats_on()) {   // (TICK-048: the syncs' bytes a submit, by kind and pool, and the diff's)
                const double k = 1.0 / 600 / 1048576;
                const int64_t all = sst.pre + sst.bind + sst.seg;
                logf("vk: msync bytes (600 submits, MB a submit): %.3f copied: presync %.3f (of pools no binding of the submission used "
                     "after it: %.3f), at a binding %.3f, in a segment %.3f; from this submit's capture %.3f, an earlier one's %.3f, "
                     "guest memory %.3f; readback refresh %.3f", all * k, sst.pre * k, sst.pre_unbound * k, sst.bind * k, sst.seg * k, sst.cap * k,
                     sst.old * k, sst.live * k, st_rb_bytes.exchange(0) * k);
                if (diff_mode()) {
                    logf("vk: msync diff (600 submits, a submit): %.0f pages hashed, %.0f with hashes that held (others: %.0f new, "
                         "%.0f another mirror, %.0f written by the GPU since; %.0f voided by other copies); unchanged MB a submit at "
                         "256 B %.3f, 512 B %.3f, 1 KB %.3f, 2 KB %.3f, 4 KB %.3f; left out %.3f MB; hashing %.3f ms a submit; "
                         "table %llu MB", sst.d_pages / 600.0, sst.d_valid / 600.0, sst.d_new / 600.0, sst.d_mid / 600.0,
                         sst.d_gw / 600.0, sst.d_inval / 600.0, sst.d_same[0] * k, sst.d_same[1] * k, sst.d_same[2] * k,
                         sst.d_same[3] * k, sst.d_same[4] * k, sst.d_skipped * k, sst.d_ns / 600.0 / 1e6,
                         (unsigned long long)(diff_table_bytes >> 20));
                }
                std::vector<std::pair<int64_t, uint64_t>> top;
                for (const auto& [lo, ps] : sync_by_pool) top.push_back({ps.bytes + ps.skipped, lo});
                std::sort(top.rbegin(), top.rend());
                std::string s;
                for (size_t i = 0; i < top.size() && i < 10; i++) {
                    const PoolSync& ps = sync_by_pool[top[i].second];
                    uint32_t flags = 0;
                    {
                        std::lock_guard nk(nvn_pools_mu);
                        if (const NvnPool* np = nvn_pool_at(top[i].second, nullptr)) flags = np->flags;
                    }
                    char b[200];
                    snprintf(b, sizeof b, " %#llx (%llu MB, flags %#x): %.3f copied, %.3f unchanged, %.3f left out;",
                             (unsigned long long)top[i].second, (unsigned long long)(ps.size >> 20), flags, ps.bytes * k,
                             ps.same * k, ps.skipped * k);
                    s += b;
                }
                logf("vk:   msync by pool (MB a submit):%s", s.c_str());
                sync_by_pool.clear();
                sst = SyncStats{};
            }
            {   // (TICK-021: the scatter copy's share)
                static int64_t l_se, l_sd, l_sb, l_sc, l_sy;
                const int64_t se = st_scatter_entries.load(), sd = st_scatter_dispatches.load(), sb = st_scatter_bytes.load();
                logf("vk: mirror syncs (600 submits, a submit): %.1f regions, %.2f MB; scatter %.1f dispatches, %.1f entries, %.2f MB "
                     "(rbrefresh included)", (st_sync_copies - l_sc) / 600.0, (st_sync_bytes - l_sy) / 600.0 / 1048576, (sd - l_sd) / 600.0,
                     (se - l_se) / 600.0, (sb - l_sb) / 600.0 / 1048576);
                l_se = se, l_sd = sd, l_sb = sb, l_sc = st_sync_copies, l_sy = st_sync_bytes;
            }
            if (shadow_bytes || st_wbd_runs)
                logf("vk: write-back diff (600 submits): %lld runs, %.1f MB compared; %lld pages read into the shadows; %llu MB of shadows",
                     (long long)st_wbd_runs, st_wbd_bytes / 1048576.0, (long long)st_wbd_fill_pages, (unsigned long long)(shadow_bytes >> 20));
            st_wbd_runs = st_wbd_bytes = st_wbd_fill_pages = 0;
            std::vector<std::pair<int64_t, uint64_t>> top;
            for (const auto& [lo, k] : live_by_pool) top.push_back({k, lo});
            std::sort(top.rbegin(), top.rend());
            std::string s;
            for (size_t i = 0; i < top.size() && i < 8; i++) {
                const auto it = imported.find(top[i].second);
                char b[160];
                bool captured = false;
                {
                    std::lock_guard ck(cap_ranges_mu);
                    for (const auto& r : cap_ranges) captured |= top[i].second >= r.first && top[i].second < r.second;
                }
                snprintf(b, sizeof b, " %#llx (%llu MB%s, state %d): %lld;", (unsigned long long)top[i].second,
                         it != imported.end() ? (unsigned long long)((it->second.hi - it->second.lo) >> 20) : 0ull,
                         captured ? ", captured" : ", NOT captured", it != imported.end() ? (int)it->second.mstate : -1,
                         (long long)top[i].first);
                s += b;
            }
            logf("vk:   read live, by pool:%s", s.c_str());
            live_by_pool.clear();
            // (and the bindings the GPU read in guest memory itself: pools with no mirror yet, or none (state 9: bound
            // outside a recording))
            std::vector<std::pair<int64_t, uint64_t>> dtop;
            for (const auto& [lo, e] : direct_by_pool) dtop.push_back({e.first, lo});
            std::sort(dtop.rbegin(), dtop.rend());
            std::string ds;
            for (size_t i = 0; i < dtop.size() && i < 8; i++) {
                const auto it = imported.find(dtop[i].second);
                char b[160];
                snprintf(b, sizeof b, " %#llx (%llu MB, state %d): %lld binds, %.0f MB;", (unsigned long long)dtop[i].second,
                         it != imported.end() ? (unsigned long long)((it->second.hi - it->second.lo) >> 20) : 0ull,
                         direct_by_pool[dtop[i].second].second, (long long)dtop[i].first,
                         direct_bytes_by_pool[dtop[i].second] / 1048576.0);
                ds += b;
            }
            if (!dtop.empty()) {
                double all = 0;
                for (const auto& [lo, bytes] : direct_bytes_by_pool) all += (double)bytes;
                logf("vk:   bound in guest memory, by pool (the GPU reads these over PCIe; binds and the bytes of their ranges over these 600 submits, "
                     "%.1f MB in all, a range counted once a submit): %s", all / 1048576.0, ds.c_str());
            }
            direct_by_pool.clear(), direct_bytes_by_pool.clear();
            {   // (TICK-019) what else the GPU reads in imported guest memory, not through a mirror
                static int64_t l_fast, l_fastb, l_tv, l_tvb, l_un;
                const int64_t f = st_direct_fast.load(), fb = st_direct_fast_bytes.load(), tv = st_import_texel_views.load(),
                              tvb = st_import_texel_bytes.load(), un = st_import_unswizzle_bytes.load();
                logf("vk: GPU reads of imported guest memory (600 submits, a submit): binds on the lock-free path %.1f (%.2f MB), texel buffer "
                     "views %.1f (%.2f MB; %lld in these 600 submits, %lld so far), GPU unswizzles %.2f MB; mirrors %llu MB",
                     (f - l_fast) / 600.0, (fb - l_fastb) / 600.0 / 1048576, (tv - l_tv) / 600.0, (tvb - l_tvb) / 600.0 / 1048576,
                     (long long)(tv - l_tv), (long long)tv, (un - l_un) / 600.0 / 1048576, (unsigned long long)(mirror_bytes >> 20));
                l_fast = f, l_fastb = fb, l_tv = tv, l_tvb = tvb, l_un = un;
            }
            if (wb_lazy_on()) {
                static int64_t l_lazy, l_wb;
                logf("vk: write-backs (600 submits): %.1f MB a submit copied, %.1f MB left in the mirrors (pools the CPU does not "
                     "read); %lld pools left out so far, of them read later %lld, written later %lld; bound in guest memory while "
                     "holding such writes %lld", (st_wb_bytes - l_wb) / 600.0 / 1048576, (st_lazy_bytes - l_lazy) / 600.0 / 1048576,
                     (long long)st_lazy_pools, (long long)st_lazy_late, (long long)st_lazy_cpu, (long long)st_lazy_direct.load());
                l_lazy = st_lazy_bytes, l_wb = st_wb_bytes;
                logf("vk:   written back, MB a submit: outside the game's pools %.2f, pools the CPU reads %.2f, writes %.2f, "
                     "uncached %.2f, not left out yet %.2f, texture storage %.2f", st_kept_by[0] / 600.0 / 1048576,
                     st_kept_by[1] / 600.0 / 1048576, st_kept_by[2] / 600.0 / 1048576, st_kept_by[3] / 600.0 / 1048576,
                     st_kept_by[4] / 600.0 / 1048576, st_kept_by[5] / 600.0 / 1048576);
                for (int64_t& k : st_kept_by) k = 0;
            }
        }
    }
    rbring_flush(cmd, rec_value_of(), sub.rb);   // (STEP1, HL_RB_LAG: the staged ranges into the readback ring)
    wbl_faults_drain();   // (WBL1: pages a thread read while they were put off)
    wbl_orphans_record(cmd);   // (WBL1: the pages put off of pools whose shadow went, copied whole)
    static const bool no_writeback = getenv("RX_VK_NO_WRITEBACK") != nullptr;   // (an experiment: none)
    std::vector<WriteBack>& writebacks = sub.writebacks;   // (stream SUB1: this submission's lists)
    if (no_writeback) writebacks.clear();
    // (CRASH3) the guessed ranges (a bare storage entry's head) apart: staged and checked below, never copied whole
    static thread_local std::vector<WriteBack> guesses;
    guesses.clear();
    {
        const auto mid = std::stable_partition(writebacks.begin(), writebacks.end(), [](const WriteBack& w) { return !w.guess; });
        guesses.assign(mid, writebacks.end());
        writebacks.erase(mid, writebacks.end());
    }
    if (!writebacks.empty() || !guesses.empty()) {
        // per pool, the ranges merged, one copy each (mirror -> the guest's pool)
        std::sort(writebacks.begin(), writebacks.end(), [](const WriteBack& a, const WriteBack& b) {
            return a.pool != b.pool ? a.pool < b.pool : a.lo < b.lo;
        });
        GprofSpan gp(cmd, "wb copies (mirror -> guest memory, with its two barriers)");   // (RX_VK_PASS_TIMING)
        gp.items = 0;
        transfer_barrier(cmd);
        std::vector<VkBufferCopy> runs;
        // (the write-back's diff: the runs of pools with a shadow, as chunks of 64 KB at most, for one pass after the loop)
        const bool diff = wb_diff_on() && wbd_pipe_ready();
        if (diff) shadows_forget_written(), shadows_reap(), shadows_check_room();
        static thread_local std::vector<WbdChunk> chunks;
        static thread_local std::vector<GgChunk> gg_chunks;   // (FOLIAGE2: the guessed heads checked on the GPU; snap: offset in gg_snap)
        static thread_local std::vector<uint8_t> gg_snap;
        gg_chunks.clear(), gg_snap.clear();
        struct ChunkSrc { Pool* p; uint64_t at, len; };
        static thread_local std::vector<ChunkSrc> chunk_src;   // (for the whole copy, when no table is free)
        static thread_local std::vector<VkBufferCopy> fills, odd;
        chunks.clear(), chunk_src.clear();
        bool filled = false;
        std::vector<std::pair<Pool*, std::vector<VkBufferCopy>>> staged_pools;   // (RX_VK_POOL_MIRROR)
        for (size_t i = 0; i < writebacks.size();) {
            Pool* p = writebacks[i].pool;
            runs.clear();
            for (; i < writebacks.size() && writebacks[i].pool == p; i++) {
                const WriteBack& w = writebacks[i];
                if (!runs.empty() && w.lo <= runs.back().srcOffset + runs.back().size)
                    runs.back().size = std::max(runs.back().size, w.hi - runs.back().srcOffset);
                else
                    runs.push_back({w.lo, w.lo, w.hi - w.lo});
            }
            cut_cpu_words(*p, runs);
            if (wb_lazy_on()) lazy_filter(*p, runs);   // (TICK-015)
            if (runs.empty()) continue;
            if (mem_diag_on()) dg_wb_pools.fetch_add(1, std::memory_order_relaxed), dg_wb_runs.fetch_add((int64_t)runs.size(), std::memory_order_relaxed);
            if (!p->memory && p->never_imported) {   // (RX_VK_POOL_MIRROR: into this submission's staging, written at its value)
                for (const VkBufferCopy& r : runs) {
                    staged.runs.push_back({p->lo + r.dstOffset, staged.bytes, r.size});
                    staged.bytes += r.size;
                    wb_pages_note(p->lo + r.dstOffset, p->lo + r.dstOffset + r.size, rec_value_of());
                    st_wb_bytes += (int64_t)r.size, gp.bytes += r.size;
                }
                staged_pools.push_back({p, runs});
                continue;
            }
            if (!p->memory && !import_again(*p, kAgainWb)) continue;   // (RX_VK_NO_HOST_IMPORT: never so: written pools keep theirs)
            checkpoint_mark(cmd, p->lo, 'b');
            uint64_t run_bytes = 0;
            for (const VkBufferCopy& r : runs) run_bytes += r.size;
            if (diff && !p->shadow && run_bytes >= (256u << 10)) shadow_make(*p);   // (a pool whose write-back is worth one, as VRAM allows)
            if (diff && p->shadow && p->address && p->mirror && !wbl_no_defer && p->mstate == Pool::MIRROR_ON && wbl_on()) {
                // (WBL1, RX_VK_WB_LAZY) the whole pages that can wait for the frame's flush are left out of the runs
                wbl_put_off(*p, runs);
                run_bytes = 0;
                for (const VkBufferCopy& r : runs) run_bytes += r.size;
                if (runs.empty()) continue;
            }
            if (diff && p->shadow && p->address && p->mirror) {
                VkBufferDeviceAddressInfo mda{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
                mda.buffer = p->mirror;
                const VkDeviceAddress mirror_address = vkGetBufferDeviceAddress(dev.device, &mda);
                // (a run not in whole words, as a copy of the game's may be: copied whole, its pages then unknown to the shadow)
                odd.clear();
                for (const VkBufferCopy& r : runs)
                    if ((r.dstOffset | r.size) & 3) odd.push_back(r);
                // the pages of the runs the shadow does not know: from guest memory, whole, first
                fills.clear();
                const uint64_t pool_n = p->hi - p->lo;
                for (const VkBufferCopy& r : runs)
                    for (uint64_t pg = r.dstOffset >> kPageShift; !((r.dstOffset | r.size) & 3) && pg <= (r.dstOffset + r.size - 1) >> kPageShift; pg++) {
                        uint64_t& bits = p->shadow_known[pg >> 6];
                        if (bits & (1ull << (pg & 63))) continue;
                        // (WBL1, the frame's flush: a page put off that the CPU wrote since is compared with the shadow as it was
                        // when it was put off, the GPU's words alone then differ. Read from guest memory first, the CPU's newer
                        // words would differ too and the mirror's older ones go back over them. It stays unknown)
                        if (wbl_no_defer || ((pg >> 6) < p->wbl_flushing.size() && (p->wbl_flushing[pg >> 6] >> (pg & 63) & 1))) continue;
                        bits |= 1ull << (pg & 63);
                        const uint64_t at = pg << kPageShift, len = std::min<uint64_t>(4096, pool_n - at);
                        if (!fills.empty() && fills.back().srcOffset + fills.back().size == at)
                            fills.back().size += len;
                        else
                            fills.push_back({at, at, len});
                        st_wbd_fill_pages++;
                    }
                if (!fills.empty()) {
                    vkCmdCopyBuffer(cmd, p->buffer, p->shadow, (uint32_t)fills.size(), fills.data());
                    filled = true;
                }
                if (!odd.empty()) {
                    vkCmdCopyBuffer(cmd, p->mirror, p->buffer, (uint32_t)odd.size(), odd.data());
                    for (const VkBufferCopy& r : odd) shadow_forget(*p, r.dstOffset, r.size);
                }
                for (const VkBufferCopy& r : runs) {
                    if ((r.dstOffset | r.size) & 3) continue;
                    wbd_split(r.dstOffset, r.size, [&](uint64_t at, uint64_t len, bool vecs) {
                        chunks.push_back({mirror_address + at, p->shadow_address + at, p->address + at,
                                          (uint32_t)(len / (vecs ? 16 : 4)), vecs ? 1u : 0u});
                        chunk_src.push_back({p, at, len});
                    });
                }
                st_wbd_runs += (int64_t)runs.size(), st_wbd_bytes += (int64_t)run_bytes;
            } else {
                vkCmdCopyBuffer(cmd, p->mirror, p->buffer, (uint32_t)runs.size(), runs.data());
            }
            for (const VkBufferCopy& r : runs) st_wb_bytes += (int64_t)r.size, gp.bytes += r.size;
            gp.items += (int)runs.size();
            for (const VkBufferCopy& r : runs) wb_pages_note(p->lo + r.dstOffset, p->lo + r.dstOffset + r.size, rec_value_of());   // (EvilBoyce)
            {   // (hookshot) RX_VK_LOG_WRITEBACK=1: the pools written back the most, every 600 write-back submissions
                static const bool log_wb = getenv("RX_VK_LOG_WRITEBACK") != nullptr;
                if (log_wb) {
                    static std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> by_pool;   // lo -> bytes, runs
                    static int64_t subs;
                    auto& e = by_pool[p->lo];
                    for (const VkBufferCopy& r : runs) e.first += r.size;
                    e.second += runs.size();
                    if (i == writebacks.size() && ++subs % 600 == 0) {
                        std::vector<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> v(by_pool.begin(), by_pool.end());
                        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
                        std::string s;
                        for (size_t k = 0; k < v.size() && k < 8; k++) {
                            char b[120];
                            const auto it = imported.find(v[k].first);
                            snprintf(b, sizeof b, " %#llx (%llu MB pool): %.1f MB in %.0f runs;", (unsigned long long)v[k].first,
                                     it != imported.end() ? (unsigned long long)((it->second.hi - it->second.lo) >> 20) : 0ull,
                                     v[k].second.first / 600.0 / 1048576.0, v[k].second.second / 600.0);
                            s += b;
                        }
                        logf("vk: write-back a submission, by pool:%s", s.c_str());
                        by_pool.clear();
                    }
                }
            }
        }
        if (!guesses.empty()) {   // (CRASH3: into this submission's staging with the mirror's sync generation, memory_staged_apply)
            std::sort(guesses.begin(), guesses.end(), [](const WriteBack& a, const WriteBack& b) {
                return a.pool != b.pool ? a.pool < b.pool : a.lo < b.lo;
            });
            for (size_t i = 0; i < guesses.size();) {
                Pool* p = guesses[i].pool;
                runs.clear();
                for (; i < guesses.size() && guesses[i].pool == p; i++) {
                    const WriteBack& w = guesses[i];
                    if (!runs.empty() && w.lo <= runs.back().srcOffset + runs.back().size)
                        runs.back().size = std::max(runs.back().size, w.hi - runs.back().srcOffset);
                    else
                        runs.push_back({w.lo, w.lo, w.hi - w.lo});
                }
                cut_cpu_words(*p, runs);
                if (runs.empty() || !p->mirror || p->mstate != Pool::MIRROR_ON) continue;
                // (FOLIAGE2) a pool with an import: checked on the GPU in this part (wb_guess.comp), as the whole copy was timed
                const bool on_gpu = wb_guess_gpu_on() && gg_pipe_ready() &&
                                    (p->memory || (!p->never_imported && import_again(*p, kAgainWb))) && p->address;
                VkDeviceAddress gg_mirror = 0;
                if (on_gpu) {
                    VkBufferDeviceAddressInfo mda{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
                    mda.buffer = p->mirror;
                    gg_mirror = vkGetBufferDeviceAddress(dev.device, &mda);
                }
                bool any_staged = false;
                for (const VkBufferCopy& r : runs) {
                    // (the run's snapshot from its bindings' ones; a byte none of them took is not known: never written)
                    const uint64_t so = staged.snaps.size();
                    staged.snaps.resize(so + 2 * r.size, 0);
                    for (auto it = sub.guess_snaps.lower_bound({p, 0}); it != sub.guess_snaps.end() && it->first.first == p; ++it) {
                        const uint64_t lo = it->first.second, hi = lo + it->second.size();
                        const uint64_t x = std::max<uint64_t>(lo, r.dstOffset), y = std::min<uint64_t>(hi, r.dstOffset + r.size);
                        if (x >= y) continue;
                        std::memcpy(staged.snaps.data() + so + (x - r.dstOffset), it->second.data() + (x - lo), y - x);
                        std::memset(staged.snaps.data() + so + r.size + (x - r.dstOffset), 1, y - x);
                    }
                    if (on_gpu && !(r.dstOffset & 3)) {   // (FOLIAGE2: the known whole words as chunks, the snapshot into the part's table)
                        const uint8_t* snap = staged.snaps.data() + so;
                        const uint8_t* known = snap + r.size;
                        for (uint64_t w = 0; w + 4 <= r.size;) {
                            if (!(known[w] && known[w + 1] && known[w + 2] && known[w + 3])) {
                                w += 4;
                                continue;
                            }
                            uint64_t e = w + 4;
                            while (e + 4 <= r.size && e - w < (16u << 10) && known[e] && known[e + 1] && known[e + 2] && known[e + 3]) e += 4;
                            const uint64_t at = r.dstOffset + w;
                            gg_chunks.push_back({gg_mirror + at, gg_snap.size(), p->address + at, p->lo + at, (uint32_t)((e - w) / 4), 0});
                            gg_snap.insert(gg_snap.end(), snap + w, snap + e);
                            st_gg_words += (int64_t)((e - w) / 4);
                            wb_pages_note(p->lo + at, p->lo + r.dstOffset + e, rec_value_of(), false);   // (traced where it lands)
                            w = e;
                        }
                        staged.snaps.resize(so);
                        st_gg_runs++;
                        continue;
                    }
                    any_staged = true;
                    st_gg_staged++;
                    staged.runs.push_back({p->lo + r.dstOffset, staged.bytes, r.size, kStagedChecked | so});
                    staged.bytes += r.size;
                    wb_pages_note(p->lo + r.dstOffset, p->lo + r.dstOffset + r.size, rec_value_of(), false);   // (EvilBoyce)
                    std::lock_guard sk(staged_mu);
                    st_gw_runs++;
                }
                if (any_staged) {   // (the staged runs only: the copy into staging takes them in this order)
                    std::vector<VkBufferCopy> rs;
                    for (const VkBufferCopy& r : runs)
                        if (!on_gpu || (r.dstOffset & 3)) rs.push_back(r);
                    staged_pools.push_back({p, std::move(rs)});
                }
            }
        }
        if (!chunks.empty()) {
            WbdTable* t = wbd_table_get(chunks.size() * sizeof(WbdChunk));
            if (!t) {   // (no table free: the whole copies, the shadows forgotten for those pages)
                for (const ChunkSrc& c : chunk_src) {
                    const VkBufferCopy r{c.at, c.at, c.len};
                    vkCmdCopyBuffer(cmd, c.p->mirror, c.p->buffer, 1, &r);
                    shadow_forget(*c.p, c.at, c.len);
                }
                static int logged;
                if (logged++ < 8) logf("vk: write-back diff: no chunk table free (%zu chunks): this one copied whole", chunks.size());
            }
            if (filled) transfer_barrier(cmd);   // (the shadows' pages from guest memory before the pass reads them)
            if (t) {
                memcpy(t->map, chunks.data(), chunks.size() * sizeof(WbdChunk));
                flush_mapped(t->alloc, chunks.size() * sizeof(WbdChunk));
                GprofSpan gd(cmd, "wb diff (mirror -> guest memory where it differs from the shadow)");
                gd.items = (int)chunks.size();
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, wbd_pipe.pipe);
                const struct { uint64_t table; uint32_t count, pad; } pc{t->address, (uint32_t)chunks.size(), 0};
                vkCmdPushConstants(cmd, wbd_pipe.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
                const uint32_t n = (uint32_t)chunks.size();
                // (its own marker: without one a fault in it read as the last pool's copy, "write-back of pool", in the
                // device-lost logs of an RTX 5060 and a GTX 1660 Ti, issues 899 and 1008)
                checkpoint_mark(cmd, n, 'w');
                vkCmdDispatch(cmd, std::min<uint32_t>(n, 65535u), (n + 65534u) / 65535u, 1);
            }
        }
        if (!gg_chunks.empty()) {   // (FOLIAGE2: the guessed heads' checked write-back, one dispatch, in this part)
            gg_logs_read(mem_completed);
            const uint64_t snap_at = (gg_chunks.size() * sizeof(GgChunk) + 15) & ~15ull;
            const uint64_t log_at = (snap_at + gg_snap.size() + 15) & ~15ull;
            const uint32_t cap = gg_log_cap();
            GgTable* t = gg_table_get(log_at + 16 + 8ull * cap);
            if (!t) {   // (no table free: left out this time, the mirror keeps the GPU's words; counted)
                static int logged;
                if (logged++ < 8) logf("vk: guessed heads on the GPU: no table free (%zu chunks): left out this part", gg_chunks.size());
            } else {
                for (GgChunk& c : gg_chunks) c.snap += t->address + snap_at;
                std::memcpy(t->map, gg_chunks.data(), gg_chunks.size() * sizeof(GgChunk));
                std::memcpy(t->map + snap_at, gg_snap.data(), gg_snap.size());
                std::memset(t->map + log_at, 0, 16);
                flush_mapped(t->alloc, log_at + 16);
                t->log_at = log_at, t->log_cap = cap, t->pending = true;
                if (!gg_pipe.ours_filled) {   // (the "ours" table empty: nothing written by the pass yet)
                    vkCmdFillBuffer(cmd, gg_pipe.ours, 0, VK_WHOLE_SIZE, 0);
                    gg_pipe.ours_filled = true;
                }
                full_barrier(cmd, "barrier (write-back or sync)");   // (after the copies and the diff pass over the same memory)
                GprofSpan gg(cmd, "wb guessed heads (mirror -> guest memory, the GPU's words the CPU did not write)");
                gg.items = (int)gg_chunks.size();
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gg_pipe.pipe);
                const struct { uint64_t table, ours, log; uint32_t count, mask, cap, pad; } pc{
                    t->address, gg_pipe.ours_address, t->address + log_at, (uint32_t)gg_chunks.size(), kGgOursEntries - 1, cap, 0};
                static_assert(sizeof pc == 40);
                vkCmdPushConstants(cmd, gg_pipe.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
                const uint32_t n = (uint32_t)gg_chunks.size();
                checkpoint_mark(cmd, n, 'h');
                vkCmdDispatch(cmd, std::min<uint32_t>(n, 65535u), (n + 65534u) / 65535u, 1);
                VkMemoryBarrier2 hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (the pass's writes before the host reads guest memory and the log)
                hb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, hb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
                hb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, hb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
                VkDependencyInfo hd{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                hd.memoryBarrierCount = 1, hd.pMemoryBarriers = &hb;
                vkCmdPipelineBarrier2(cmd, &hd);
            }
        }
        if (staged.bytes) {   // (RX_VK_POOL_MIRROR: the never-imported pools' runs into one host-cached staging buffer)
            bool ok = false;
            {   // (a spare that fits, the smallest; else one made, 4 MB at least)
                std::lock_guard sk(staged_mu);
                size_t best = staged_free.size();
                for (size_t k = 0; k < staged_free.size(); k++)
                    if (staged_free[k].cap >= staged.bytes && (best == staged_free.size() || staged_free[k].cap < staged_free[best].cap)) best = k;
                if (best < staged_free.size()) {
                    StagedWb& f = staged_free[best];
                    staged.buffer = f.buffer, staged.alloc = f.alloc, staged.map = f.map, staged.cap = f.cap;
                    staged_free.erase(staged_free.begin() + (std::ptrdiff_t)best);
                    ok = true;
                }
            }
            if (!ok) {
                MemKindScope mem_kind_(MemKind::Readback);
                staged.cap = std::max<uint64_t>(staged.bytes, 4ull << 20);
                ok = create_buffer_cached(staged.cap, VK_BUFFER_USAGE_TRANSFER_DST_BIT, staged.buffer, staged.alloc, &staged.map);
            }
            if (ok && staged.map) {
                uint64_t at = 0;
                for (auto& [p, rs] : staged_pools) {
                    std::vector<VkBufferCopy> to;
                    for (const VkBufferCopy& r : rs) to.push_back({r.dstOffset, at, r.size}), at += r.size;
                    vkCmdCopyBuffer(cmd, p->mirror, staged.buffer, (uint32_t)to.size(), to.data());
                    st_sw_runs += (int64_t)to.size();
                }
                VkMemoryBarrier2 hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (the copies before the host reads the buffer)
                hb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, hb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                hb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, hb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
                VkDependencyInfo hd{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                hd.memoryBarrierCount = 1, hd.pMemoryBarriers = &hb;
                vkCmdPipelineBarrier2(cmd, &hd);
                st_sw_bytes += (int64_t)staged.bytes;
                staged.value = rec_value_of();
                std::lock_guard sk(staged_mu);
                staged_wbs.push_back(std::move(staged));
                staged_min.store(staged_wbs.front().value, std::memory_order_release);
            } else {
                if (ok) destroy_buffer(staged.buffer, staged.alloc);
                static int logged;
                if (logged++ < 8) logf("vk: a staged write-back of %llu KB found no staging buffer: left out", (unsigned long long)(staged.bytes >> 10));
            }
        }
        transfer_barrier(cmd);
        writebacks.clear();
        sub.guess_snaps.clear();
    }
    wbl_no_defer = false;   // (WBL1: the frame's flush, if this was it, is recorded)
    for (Pool* p : wbl_flushing_pools) {
        for (const uint32_t w : p->wbl_flush_words)
            if (w < p->wbl_flushing.size()) p->wbl_flushing[w] = 0;
        p->wbl_flush_words.clear();
    }
    wbl_flushing_pools.clear();
    if (!lazy_release.empty()) {   // (TICK-023, above: the left-out pages written back, then the mirror freed)
        std::vector<VkBufferCopy> runs;
        bool barrier = false;
        for (Pool* p : lazy_release) {
            const auto live = imported.find(p->lo);
            // (still a live pool, mirrored, idle: one bound again since the listing keeps its mirror)
            if (live == imported.end() || &live->second != p || p->mstate != Pool::MIRROR_ON || !p->lazy_held ||
                p->synced_epoch + kIdleEpochs >= rec_epoch())
                continue;
            runs.clear();
            {
                std::lock_guard nk(nvn_pools_mu);
                for (uint64_t q = p->lo >> kPageShift; q <= (p->hi - 1) >> kPageShift; q++) {
                    if (!skipped_pages.count((uint32_t)q)) continue;
                    const uint64_t a = std::max(p->lo, q << kPageShift), b = std::min(p->hi, (q + 1) << kPageShift);
                    // (2026-11-13, the play sessions' crashes: a skipped page is checked again now, not only against
                    // cpu_pages, which only a mirror sync of this pool feeds, and an idle pool has none. The game may have
                    // finalized the pool since (zone changes) and given its memory back to its heap, or written the page
                    // since the pool's last sync: the mirror's old GPU bytes then went over live game objects)
                    uint64_t rlo = 0;
                    const NvnPool* np = nvn_pool_at(a, &rlo);
                    const int verdict = lazy_release_verdict(np && in_live_pool(guest_pools, rlo, np->hi), page_gen(q), p->synced_gen,
                                                             cpu_pages.count((uint32_t)q) != 0, a < b && replay_tex_storage_in(a, b - a));
                    st_release_by[verdict]++;
                    if (verdict == kRelDead || verdict == kRelWritten) skipped_pages.erase((uint32_t)q);
                    if (verdict != kRelCopy || a >= b) continue;
                    if (!runs.empty() && runs.back().srcOffset + runs.back().size == a - p->lo) runs.back().size += b - a;
                    else runs.push_back({a - p->lo, a - p->lo, b - a});
                }
            }
            cut_cpu_words(*p, runs);
            // (2026-11-14) staged: the mirror's bytes into a host buffer on the GPU; the CPU writes them into guest memory
            // once this submission is done, page by page after a last check (lazy_apply). A copy into the pool's import
            // landed milliseconds after this check, by when the game could have finalized the pool or written the page)
            if (!runs.empty()) {
                LazyStage st;
                st.value = rec_value_of(), st.synced = p->synced_gen;
                uint64_t total = 0;
                for (const VkBufferCopy& r : runs) total += r.size;
                if (create_buffer_cached(total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, st.buf, st.alloc, &st.map)) {
                    std::vector<VkBufferCopy> to;
                    uint64_t off = 0;
                    for (const VkBufferCopy& r : runs) {
                        to.push_back({r.srcOffset, off, r.size});
                        for (uint64_t g = p->lo + r.srcOffset, e = g + r.size; g < e;) {   // (one piece a page: the check is by page)
                            const uint64_t n = std::min(e, ((g >> kPageShift) + 1) << kPageShift) - g;
                            st.pieces.push_back({g, off + (g - (p->lo + r.srcOffset)), (uint32_t)n});
                            g += n;
                        }
                        off += r.size;
                    }
                    if (!barrier) transfer_barrier(cmd), barrier = true;
                    vkCmdCopyBuffer(cmd, p->mirror, st.buf, (uint32_t)to.size(), to.data());
                    st_lazy_staged += total;
                    lazy_stages.push_back(std::move(st));
                } else {
                    st_release_by[kRelNoStage] += (int64_t)runs.size();
                }
            }
            p->lazy_held = false;
            if (p->last_value < rec_value_of()) p->last_value = rec_value_of();   // (the copy reads the mirror: freed after it)
            st_lazy_released++, st_lazy_released_bytes += p->hi - p->lo;
            mirror_free(*p);
        }
        if (barrier) {   // (the staged bytes visible to the host once the submission is done)
            VkMemoryBarrier2 hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            hb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            hb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            hb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            hb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            VkDependencyInfo hd{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            hd.memoryBarrierCount = 1, hd.pMemoryBarriers = &hb;
            vkCmdPipelineBarrier2(cmd, &hd);
            transfer_barrier(cmd);
        }
        lazy_release.clear();
        static int64_t logged_at = -1;
        if (st_lazy_released != logged_at) {
            logged_at = st_lazy_released;   // (every release: they are few, and each is worth a line)
            logf("vk: mirrors holding left-out write-backs given back: %lld (%llu MB), %.2f MB staged, %.2f MB written back into guest "
                 "memory; %llu MB of mirrors now; left-out pages at the release: %lld staged, not as the pool is gone (finalized) %lld, "
                 "written since the mirror's sync %lld, written by the CPU %lld, texture storage %lld, no staging buffer %lld; at the "
                 "copy into guest memory: %lld written, not as the pool is gone %lld, written since %lld, written by the CPU %lld",
                 (long long)st_lazy_released, (unsigned long long)(st_lazy_released_bytes >> 20), st_lazy_staged / 1048576.0,
                 st_lazy_written_back / 1048576.0, (unsigned long long)(mirror_bytes >> 20), (long long)st_release_by[kRelCopy],
                 (long long)st_release_by[kRelDead], (long long)st_release_by[kRelWritten], (long long)st_release_by[kRelCpuPage],
                 (long long)st_release_by[kRelTexture], (long long)st_release_by[kRelNoStage], (long long)st_apply_by[kRelCopy],
                 (long long)st_apply_by[kRelDead], (long long)st_apply_by[kRelWritten], (long long)st_apply_by[kRelCpuPage]);
        }
    }
    wbl_orphans_record(cmd);   // (WBL1: pools whose mirror was given back above held pages put off)
    // (what this submission synced is current as of now: the GPU's own writes, stamped while it was recorded, are
    // in the mirror and written back; CPU writes collected at the next submission get a newer generation)
    // (DECOUPLE: a submission ended after its handoff is current as of gen_now too when no CPU write was taken since the handoff: the
    // pages its own segments' GPU writes stamped after it are in the mirror. With gen_end alone the next submission's syncs copied them
    // all again from guest memory: 10.4 MB a submission instead of 0.13, PC 3050 Kokiri 58 -> 30 fps, matrix81 kA/kB)
    const uint32_t end_gen = sub.gen_end && gen_cpu_last > sub.gen_end ? sub.gen_end : gen_now;
    for (Pool* p : sub.synced) p->synced_gen = end_gen;
    sub.synced.clear();
    if (&sub == sub_cur.get()) mirror_upload = false;   // (a submission that ends after the next began leaves its recording state)
}
} // namespace

/// (TICK-038, RX_VK_RES_LOG=1) one line of the process's memory: commit, working set, the C heaps, and what this file keeps in
/// system memory (the captures' buffers, the texture-storage shadow, the capture table)
void memory_res_log() {
    if (!res_log_on()) return;
    struct Counters {
        DWORD cb, PageFaultCount;
        SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage, QuotaPeakNonPagedPoolUsage,
            QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage, PrivateUsage;
    };
    using MemInfo = BOOL(WINAPI*)(HANDLE, Counters*, DWORD);
    struct Summary { DWORD cb; SIZE_T allocated, committed, reserved, max_reserve; };
    using HeapSum = BOOL(WINAPI*)(HANDLE, DWORD, Summary*);
    static const MemInfo mem_info = (MemInfo)(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "K32GetProcessMemoryInfo");
    static const HeapSum heap_sum = (HeapSum)(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "HeapSummary");
    Counters m{};
    m.cb = sizeof m;
    if (mem_info) mem_info(GetCurrentProcess(), &m, sizeof m);
    uint64_t h_alloc = 0, h_commit = 0;
    HANDLE heaps[64];
    const DWORD nh = GetProcessHeaps(64, heaps);
    for (DWORD i = 0; i < nh && i < 64 && heap_sum; i++) {
        Summary su{};
        su.cb = sizeof su;
        if (heap_sum(heaps[i], 0, &su)) h_alloc += su.allocated, h_commit += su.committed;
    }
    size_t kept = 0, spares = 0;
    {
        std::lock_guard lk(cap_mu);
        kept = captures.size(), spares = spare.size();
    }
    size_t chunks = 0;   // (the capture table's chunks made: the replay's, read racily, for the count only)
    for (const auto& c : cap_table) chunks += c != nullptr;
    uint64_t free_n = 0, free_b = 0, made = 0, aged = 0, gets = 0, need_max = 0, taken_over = 0, free_low = 0, used_b = 0;
    char spare_sizes[160] = "";
    {
        std::lock_guard lk(cap_free_mu);
        free_n = cap_free.size(), free_b = cap_free_bytes, made = cap_bufs_made, aged = cap_spares_aged, gets = cap_gets;
        need_max = cap_need_max, taken_over = cap_taken_over, free_low = cap_free_low == ~0ull ? cap_free.size() : cap_free_low;
        cap_need_max = 0, cap_taken_over = 0, cap_free_low = ~0ull;
        int n = 0;
        for (const FreeBuf& f : cap_free)
            if (n < 150) n += snprintf(spare_sizes + n, sizeof spare_sizes - n, " %llu", (unsigned long long)(f.size >> 20));
    }
    used_b = cap_used;   // (the replay's, read racily, for the count only)
    logf("vk: capture buffers since the last line: largest need %llu KB, %llu spares over twice the need's size class (refused with "
         "RX_VK_CAP_FIT, else taken), fewest "
         "spares left after a take %llu; kept buffers filled %llu MB of %llu; spare sizes (MB):%s",
         (unsigned long long)(need_max >> 10), (unsigned long long)taken_over, (unsigned long long)free_low,
         (unsigned long long)(used_b >> 20), (unsigned long long)(cap_bytes >> 20), spare_sizes);
    logf("vk: process memory: private %llu MB, working set %llu MB (peak %llu); C heaps (%lu) %llu MB in use of %llu committed; "
         "captures: %zu queued, %zu buffers kept %llu MB, %llu spare buffers %llu MB (%llu made, %llu spares aged out of %llu asked), "
         "%zu spare records; texture shadow %zu pages "
         "(%llu MB); capture table %zu chunks (%llu MB)",
         (unsigned long long)(m.PrivateUsage >> 20), (unsigned long long)(m.WorkingSetSize >> 20),
         (unsigned long long)(m.PeakWorkingSetSize >> 20), (unsigned long)nh, (unsigned long long)(h_alloc >> 20),
         (unsigned long long)(h_commit >> 20), kept, cap_bufs.size(), (unsigned long long)(cap_bytes >> 20),
         (unsigned long long)free_n, (unsigned long long)(free_b >> 20), (unsigned long long)made,
         (unsigned long long)aged, (unsigned long long)gets, spares, shadow_n.load(),
         (unsigned long long)((uint64_t)shadow_n.load() * 4096 >> 20), chunks,
         (unsigned long long)((uint64_t)chunks * kCapChunkPages * sizeof(CapEntry) >> 20));
    size_t g = 0, used = 0;
    int64_t dropped = 0;
    res_pipeline_counts(&g, &used, &dropped);
    logf("vk: pipelines: %zu graphics made, %zu pipelines bound so far; %lld compute shader modules let go", g, used,
         (long long)dropped);
    mem_kinds_log();
}
/// (TICK-051, RX_VK_FRAME_TRACE) running totals for the frame trace: the captures' GPU waits for their late pages, and the
/// mirror syncs' scatter bytes
void memory_trace_counts(int64_t* late_ns, int64_t* late_n, int64_t* scatter_bytes) {
    *late_ns = st_tr_late_ns.load(std::memory_order_relaxed), *late_n = st_tr_late_n.load(std::memory_order_relaxed);
    *scatter_bytes = st_scatter_bytes.load(std::memory_order_relaxed);
}
/// (RX_VK_LEDGER) the pools' part of a ledger snapshot: the game's pool flags, the live mirrors and imports, the retired mirrors
void memory_ledger_snapshot(LedgerSnap& s) {
    {
        std::lock_guard lk(nvn_pools_mu);
        s.pool_flags.reserve(nvn_pools.size());
        for (const auto& [lo, np] : nvn_pools) s.pool_flags.push_back({lo, np.hi, np.flags});
    }
    std::lock_guard lk(pools_mu);
    for (const auto& [lo, p] : imported) {
        const bool imp = p.memory != VK_NULL_HANDLE, mir = p.mstate == Pool::MIRROR_ON && p.mirror != VK_NULL_HANDLE;
        if (imp) s.imports.push_back({p.lo, p.hi});
        if (mir) s.mirrors.push_back({p.lo, p.hi});
        LedgerChunk c;
        c.lo = p.lo, c.hi = p.hi, c.import = imp, c.mirror = mir, c.gpu_written = p.gpu_written;
        c.bound_ago = rec_value_of() > p.last_value ? rec_value_of() - p.last_value : 0;
        c.synced_ago = rec_epoch() > p.synced_epoch ? rec_epoch() - p.synced_epoch : 0;
        s.chunks.push_back(c);
    }
    for (const auto& nh : retired_pools) s.retired_chunks++, s.retired_chunk_bytes += nh.mapped().hi - nh.mapped().lo;
    for (const auto& nh : retired_done) s.retired_chunks++, s.retired_chunk_bytes += nh.mapped().hi - nh.mapped().lo;
    s.evicted_chunks = evicted_pools.size();
    for (const DeadMirror& d : dead_mirrors) s.retired_mirror_bytes += allocation_size(d.alloc);
}
void memory_stats(int64_t* mirrors, uint64_t* mirror_mb, int64_t* sync_bytes, int64_t* sync_copies, int64_t* wb_bytes) {
    *mirrors = st_mirrors, *mirror_mb = mirror_bytes >> 20, *sync_bytes = st_sync_bytes, *sync_copies = st_sync_copies;
    *wb_bytes = st_wb_bytes;
}
void memory_precopy_present() {   // (sprint 5, RX_VK_PRECOPY_KICK=2: a present begins)
    if (precopy_kick_mode() == 3 && precopy_on() && precopy_kick_event) SetEvent(precopy_kick_event), st_precopy_kicks.fetch_add(1, std::memory_order_relaxed);
}
} // namespace mkwvk

// (TICK-015) a second export, resolved by host/rx_backend.c if present: a game pool made, with its NVNmemoryPoolFlags (outside
// MkwVkRenderer, whose header (vk_api.h) is in the shader caches' stamp)
/// (TICK-054) the host's kick of the pre-copy thread (RX_VK_PRECOPY_KICK=1): host/rx_backend.c rx_precopy_kick
extern "C"
#ifdef _WIN32
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
void mkwvk_precopy_kick(void) {
    using namespace mkwvk;
    if (precopy_kick_event) SetEvent(precopy_kick_event), st_precopy_kicks.fetch_add(1, std::memory_order_relaxed);
}
#ifdef _WIN32
extern "C" __declspec(dllexport) void mkwvk_pool_flags(uint64_t gpu, uint64_t size, uint32_t flags) {
#else
extern "C" __attribute__((visibility("default"))) void mkwvk_pool_flags(uint64_t gpu, uint64_t size, uint32_t flags) {
#endif
    mkwvk::memory_pool_flags(gpu, size, flags);
}
// (RX_VK_POOL_FINALIZE) a third, resolved the same way: a live game pool finalized
#ifdef _WIN32
extern "C" __declspec(dllexport) void mkwvk_pool_finalized(uint64_t gpu, uint64_t size) {
#else
extern "C" __attribute__((visibility("default"))) void mkwvk_pool_finalized(uint64_t gpu, uint64_t size) {
#endif
    mkwvk::memory_pool_finalized(gpu, size);
}

namespace mkwvk {
// ---- (HeyListen, HL_MEM_DROP_POOLS: host/hl_drop.c) a mirrored pool's bytes read back from its VRAM mirror ----
// The drop policy compares a cold granule of a pool's storage with what the mirror holds, and drops it (into its spill)
// only if equal. Only the simplest exact class: a pool with its mirror on, never bound for writing, whose import was given
// back (RX_VK_NO_HOST_IMPORT): nothing but the CPU's syncs writes that mirror, and a page the CPU wrote and that is not
// synced yet differs from guest memory and is refused by the comparison. The copy goes in a command buffer of its own,
// submitted on the queue after everything submitted before (the queue's order: the syncs already recorded land first),
// waited for on the calling thread (the drop thread). pools_mu is held only while the copy is recorded; the mirror is not
// destroyed meanwhile (reap_mirrors waits on mirror_reads). 1: [guest, guest + size) is in out.
int memory_mirror_read(uint64_t guest, uint64_t size, void* out) {
    static std::mutex one;   // (one read at a time: its command buffer, fence and staging are shared)
    std::lock_guard ok_one(one);
    static VkCommandPool cpool = VK_NULL_HANDLE;
    static VkCommandBuffer cmd = VK_NULL_HANDLE;
    static VkFence fence = VK_NULL_HANDLE;
    static VkBuffer stage = VK_NULL_HANDLE;
    static VmaAllocation stage_alloc = nullptr;
    static void* stage_map = nullptr;
    static uint64_t stage_size = 0;
    if (!cpool) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = dev.queue_family;
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &cpool) != VK_SUCCESS) return cpool = VK_NULL_HANDLE, 0;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = cpool, ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, ai.commandBufferCount = 1;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkAllocateCommandBuffers(dev.device, &ai, &cmd) != VK_SUCCESS || vkCreateFence(dev.device, &fi, nullptr, &fence) != VK_SUCCESS)
            return 0;
    }
    if (size > stage_size) {
        if (stage) destroy_buffer(stage, stage_alloc), stage = VK_NULL_HANDLE, stage_size = 0;
        const uint64_t want = std::max<uint64_t>(size, 16ull << 20);
        if (!create_buffer(want, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, stage, stage_alloc, &stage_map)) return 0;
        stage_size = want;
    }
    vkResetCommandPool(dev.device, cpool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return 0;
    {
        std::lock_guard lk(pools_mu);
        auto it = imported.upper_bound(guest);
        if (it == imported.begin()) return vkEndCommandBuffer(cmd), 0;
        Pool& p = (--it)->second;
        if (guest < p.lo || guest + size > p.hi || p.mstate != Pool::MIRROR_ON || !p.mirror || p.memory || p.gpu_written ||
            p.lazy_held)
            return vkEndCommandBuffer(cmd), 0;
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (after every write submitted before: the syncs)
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1, di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
        const VkBufferCopy r{guest - p.lo, 0, size};
        vkCmdCopyBuffer(cmd, p.mirror, stage, 1, &r);
        mirror_reads.fetch_add(1);
    }
    VkMemoryBarrier2 hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    hb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    hb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    hb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    hb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo hd{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    hd.memoryBarrierCount = 1, hd.pMemoryBarriers = &hb;
    vkCmdPipelineBarrier2(cmd, &hd);
    bool done = vkEndCommandBuffer(cmd) == VK_SUCCESS;
    if (done) {
        VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cb.commandBuffer = cmd;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = 1, si.pCommandBufferInfos = &cb;
        vkResetFences(dev.device, 1, &fence);
        {
            late_fix_wait_unlocked();
            std::lock_guard qk(dev.present_mu);   // (one queue: submits and presents take turns)
            queue_flush_locked();
            vk_tl_note("mem-submit+");
            done = vkQueueSubmit2(dev.queue, 1, &si, fence) == VK_SUCCESS;
            vk_tl_note("mem-submit-");
        }
        done = done && vkWaitForFences(dev.device, 1, &fence, VK_TRUE, 5000000000ull) == VK_SUCCESS;
    }
    mirror_reads.fetch_sub(1);
    if (!done) return 0;
    invalidate_mapped(stage_alloc, size);
    std::memcpy(out, stage_map, size);
    return 1;
}
// ---- (WBL1) a texture upload reads guest pages that hold put-off write-backs: settled first ----
// The CPU unswizzle of a texture's texels (vk_texture.cpp guest_bytes) reads guest memory as it is, once: texels a compute pass wrote
// there (the guard of RX_VK_WB_GUARD found the upload reading pages put off, 200-450 a run). Before the read, exactly the pending pages in
// [guest, guest + size) that the CPU has not written since are copied from their mirrors into a host buffer by a command buffer of their
// own, submitted after everything submitted before (the queue's order puts the shaders' writes first), waited for with a fence of its own,
// and written into guest memory; they are shared from then on (never put off again). One wait a call, however many pages and pools, and
// none when no page of the range is pending (the check is a lock and a few words). RX_VK_WB_LAZY_SETTLE=0: off. Returns the pages settled
std::atomic<int64_t> st_wbl_settled_pages{0}, st_wbl_settles{0}, st_wbl_settle_us{0};
// try_only (the guard's fault handler, on the thread that read the page: it may hold any of these locks): no lock is waited for, a
// pending late fix is not waited for; if one is busy the pages stay as they are and the read sees guest memory as it is (the region is
// then written back at the next recording's end, as without the settle)
static int64_t wbl_settle_impl(uint64_t guest, uint64_t size, bool try_only) {
    static const bool on = !getenv("RX_VK_WB_LAZY_SETTLE") || atoi(getenv("RX_VK_WB_LAZY_SETTLE")) != 0;
    if (!on || !size || guest >= (1ull << 40)) return 0;
    struct Piece {
        VkBuffer mirror;
        uint64_t src, guest, stage, n;   // (offset in the mirror, guest address, offset in the stage, bytes)
    };
    static thread_local std::vector<Piece> pieces;
    static std::mutex one;   // (one settle at a time: its command buffer, fence and staging are shared)
    static VkCommandPool cpool = VK_NULL_HANDLE;
    static VkCommandBuffer cmd = VK_NULL_HANDLE;
    static VkFence fence = VK_NULL_HANDLE;
    static VkBuffer stage = VK_NULL_HANDLE;
    static VmaAllocation stage_alloc = nullptr;
    static void* stage_map = nullptr;
    static uint64_t stage_size = 0;
    pieces.clear();
    std::unique_lock<std::mutex> ok_one(one, std::defer_lock);
    if (try_only ? !ok_one.try_lock() : (ok_one.lock(), false)) return 0;
    uint64_t total = 0;
    bool recording = false;
    const auto abandon = [&] {   // (the pages are shared and not pending, the copy was not made: guest memory keeps what it has)
        if (recording) vkEndCommandBuffer(cmd);
        recording = false;
        return (int64_t)0;
    };
    {
        std::unique_lock lk(pools_mu, std::defer_lock);
        if (try_only ? !lk.try_lock() : (lk.lock(), false)) return 0;
        if (!wbl_on() || wbl_pending_pools.empty()) return 0;
        const uint64_t end = guest + size;
        auto it = imported.upper_bound(guest);
        if (it != imported.begin()) --it;
        for (; it != imported.end() && it->second.lo < end; ++it) {
            Pool& p = it->second;
            if (p.hi <= guest || !p.wbl_pending_n || !p.mirror || !p.buffer || p.mstate != Pool::MIRROR_ON) continue;
            const uint64_t a = std::max(guest, p.lo), b = std::min(end, p.hi);
            for (uint64_t pi = (a - p.lo) >> kPageShift; pi <= (b - 1 - p.lo) >> kPageShift && (pi >> 6) < p.wbl_pending.size(); pi++) {
                const uint64_t bit = 1ull << (pi & 63);
                if (!(p.wbl_pending[pi >> 6] & bit)) continue;
                // (a page the CPU wrote since it was put off keeps the CPU's words: its pool's next sync writes the GPU's back first)
                if (page_gen((p.lo >> kPageShift) + pi) != p.wbl_gen[pi]) continue;
                p.wbl_pending[pi >> 6] &= ~bit;
                p.wbl_pending_n--;
                p.wbl_mixed[pi >> 6] |= bit;
                if (wbl_guard_on()) wbl_guard_disarm(p, pi << kPageShift, (pi + 1) << kPageShift);
                shadow_forget(p, pi << kPageShift, 4096);   // (guest memory takes the page whole: the shadow reads it again)
                const uint64_t off = pi << kPageShift, n = std::min<uint64_t>(4096, p.hi - p.lo - off);
                if (!pieces.empty() && pieces.back().mirror == p.mirror && pieces.back().src + pieces.back().n == off) {
                    pieces.back().n += n;
                } else {
                    pieces.push_back({p.mirror, off, p.lo + off, total, n});
                }
                total += n;
            }
        }
        if (pieces.empty()) return 0;
        if (!cpool) {
            VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pi.queueFamilyIndex = dev.queue_family;
            pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            if (vkCreateCommandPool(dev.device, &pi, nullptr, &cpool) != VK_SUCCESS) return cpool = VK_NULL_HANDLE, 0;
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = cpool, ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, ai.commandBufferCount = 1;
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vkAllocateCommandBuffers(dev.device, &ai, &cmd) != VK_SUCCESS || vkCreateFence(dev.device, &fi, nullptr, &fence) != VK_SUCCESS)
                return 0;
        }
        if (total > stage_size) {
            if (stage) destroy_buffer(stage, stage_alloc), stage = VK_NULL_HANDLE, stage_size = 0;
            const uint64_t want = std::max<uint64_t>(total, 8ull << 20);
            if (!create_buffer(want, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, stage, stage_alloc, &stage_map)) return 0;
            stage_size = want;
        }
        vkResetCommandPool(dev.device, cpool, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return 0;
        recording = true;
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (after every write submitted before)
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1, di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
        for (const Piece& pc : pieces) {
            const VkBufferCopy r{pc.src, pc.stage, pc.n};
            vkCmdCopyBuffer(cmd, pc.mirror, stage, 1, &r);
        }
        mirror_reads.fetch_add(1);   // (no mirror is destroyed under the copy: reap_mirrors waits)
    }
    VkMemoryBarrier2 hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    hb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    hb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    hb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    hb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo hd{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    hd.memoryBarrierCount = 1, hd.pMemoryBarriers = &hb;
    vkCmdPipelineBarrier2(cmd, &hd);
    const auto t0 = std::chrono::steady_clock::now();
    bool done = vkEndCommandBuffer(cmd) == VK_SUCCESS;
    recording = false;
    if (done) {
        VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cb.commandBuffer = cmd;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = 1, si.pCommandBufferInfos = &cb;
        vkResetFences(dev.device, 1, &fence);
        {
            if (!try_only) late_fix_wait_unlocked();
            std::unique_lock qk(dev.present_mu, std::defer_lock);   // (one queue: submits and presents take turns)
            if (try_only ? qk.try_lock() : (qk.lock(), true)) {
                queue_flush_locked();
                done = vkQueueSubmit2(dev.queue, 1, &si, fence) == VK_SUCCESS;
            } else {
                done = false;
            }
        }
        done = done && vkWaitForFences(dev.device, 1, &fence, VK_TRUE, 5000000000ull) == VK_SUCCESS;
    }
    mirror_reads.fetch_sub(1);
    if (!done) return abandon();
    invalidate_mapped(stage_alloc, total);
    int64_t pages = 0;
    for (const Piece& pc : pieces) {
        host->gpu_write(pc.guest, (const uint8_t*)stage_map + pc.stage, pc.n);
        pages += (int64_t)((pc.n + 4095) >> kPageShift);
    }
    st_wbl_settled_pages += pages, st_wbl_settles++;
    st_wbl_settle_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    static std::atomic<int> logged{0};
    if (logged++ < 12)
        logf("vk: write-back put off: %lld pages settled for a texture upload (%llu bytes at %#llx, %lld ms; %lld settles, %lld pages so far)",
             (long long)pages, (unsigned long long)size, (unsigned long long)guest,
             (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(),
             (long long)st_wbl_settles.load(), (long long)st_wbl_settled_pages.load());
    return pages;
}
int64_t memory_wbl_settle(uint64_t guest, uint64_t size) { return wbl_settle_impl(guest, size, false); }
int64_t memory_wbl_settle_try(uint64_t guest, uint64_t size) { return wbl_settle_impl(guest, size, true); }
// ---- (RX_VK_POOL_MIRROR_CHECK=1) the never-imported mirrors compared with guest memory ----
// Every 2 s a thread of its own takes the next never-imported pool with its mirror on, never written by the GPU, synced in a
// submission before the one being recorded, reads its mirror back (memory_mirror_read: after everything submitted) and compares it
// with guest memory page by page. A page the CPU wrote after the mirror's last sync (its generation newer than synced_gen, checked
// after the comparison) may differ and is not counted; any other difference is a mismatch: the mirror does not hold the pool's bytes.
// Counted, the first 20 logged with the pool, the page and its flags. Zero is the bar.
namespace {
std::atomic<int64_t> st_pmc_pools{0}, st_pmc_pages{0}, st_pmc_skipped{0}, st_pmc_bad{0}, st_pmc_written{0}, st_pmc_busy{0}, st_pmc_unsettled{0};
void pool_mirror_check_main() {
    std::vector<uint8_t> mir(4ull << 20), mem(4ull << 20);
    uint64_t next = 0;
    for (;;) {
        Sleep(2000);
        uint64_t lo = 0, hi = 0, bound = 0;
        uint32_t synced = 0;
        bool written = false;
        {
            // (a pool the GPU writes too, its write-backs staged (B3), once its last binding's work is done: then guest memory must
            // hold what the mirror holds, the staged write-backs applied at that value; checked again after: bound since, left out)
            std::lock_guard lk(pools_mu);
            auto it = imported.upper_bound(next);
            for (int tries = 0; tries < 2 && !hi; tries++, it = imported.begin())
                for (; it != imported.end(); ++it) {
                    const Pool& p = it->second;
                    if (p.never_imported && !p.memory && p.mstate == Pool::MIRROR_ON && p.mirror && !p.lazy_held &&
                        p.synced_epoch < rec_epoch() && (!p.gpu_written || p.last_value <= mem_completed)) {
                        lo = p.lo, hi = p.hi, synced = p.synced_gen, bound = p.last_value, written = p.gpu_written;
                        break;
                    }
                }
        }
        if (!hi) continue;
        if (written) (void)vk_timeline_completed();   // (the staged write-backs up to now applied)
        next = lo;
        st_pmc_pools++;
        std::vector<uint64_t> differ;
        for (uint64_t a = lo; a < hi; a += mir.size()) {
            const uint64_t n = std::min<uint64_t>(mir.size(), hi - a);
            if (!memory_mirror_read(a, n, mir.data())) break;
            if (!host->gpu_read(a, mem.data(), n)) break;
            for (uint64_t o = 0; o < n; o += 4096) {
                st_pmc_pages++;
                if (std::memcmp(mir.data() + o, mem.data() + o, std::min<uint64_t>(4096, n - o))) differ.push_back(a + o);
            }
        }
        // (a CPU write is stamped with a generation when the next submits collect the write marks: given time, a page the CPU
        // wrote after the mirror's sync shows as written since it; one that still does not differs for another reason)
        // (the write marks are collected at the game's submits: 500 ms was not always two submits during a load, and a page written
        // before the read showed as a mismatch, twice in a market run (CPU-uncached 0x22 pools): now two submits are waited for,
        // 5 s at most; a page whose generation still says nothing then is counted unsettled, not a mismatch)
        bool settled = true;
        if (!differ.empty()) {
            const uint64_t q0 = submits_queued.load(std::memory_order_acquire);
            Sleep(500);
            for (int w = 0; w < 90 && submits_queued.load(std::memory_order_acquire) < q0 + 2; w++) Sleep(50);
            settled = submits_queued.load(std::memory_order_acquire) >= q0 + 2;
        }
        if (written) {   // (bound again meanwhile: the GPU may have written it since; this round says nothing)
            std::lock_guard lk(pools_mu);
            const auto it = imported.find(lo);
            if (it == imported.end() || it->second.last_value != bound || it->second.lazy_held) {
                st_pmc_busy++;
                continue;
            }
            st_pmc_written++;
        }
        for (const uint64_t pg : differ) {
            if (memory_written_since(pg, 4096, synced)) { st_pmc_skipped++; continue; }   // (the CPU wrote it since the sync)
            if (!settled) { st_pmc_unsettled++; continue; }
            const int64_t bad = ++st_pmc_bad;
            if (bad <= 20) {
                uint64_t plo = 0;
                uint32_t flags = 0;
                {
                    std::lock_guard lk(nvn_pools_mu);
                    if (const NvnPool* np = nvn_pool_at(pg, &plo)) flags = np->flags;
                }
                logf("vk: pool mirror check: MISMATCH at %#llx (mirror %#llx..%#llx, game pool at %#llx flags %#x, synced gen %u)",
                     (unsigned long long)pg, (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)plo, flags, synced);
            }
        }
        static int64_t logged_at = -1;
        if (st_pmc_pools / 16 != logged_at) {
            logged_at = st_pmc_pools / 16;
            logf("vk: pool mirror check (RX_VK_POOL_MIRROR_CHECK): %lld pools (%lld written by the GPU, their write-backs staged; %lld "
                 "more bound again during the check, not counted), %lld pages compared, %lld written since their sync, %lld unsettled (no submit to collect the marks), MISMATCHES %lld",
                 (long long)st_pmc_pools.load(), (long long)st_pmc_written.load(), (long long)st_pmc_busy.load(),
                 (long long)st_pmc_pages.load(), (long long)st_pmc_skipped.load(), (long long)st_pmc_unsettled.load(), (long long)st_pmc_bad.load());
        }
    }
}
}  // namespace
void pool_mirror_check_start() {
    static bool started = false;
    if (started || !getenv("RX_VK_POOL_MIRROR_CHECK") || !atoi(getenv("RX_VK_POOL_MIRROR_CHECK"))) return;
    started = true;
    logf("vk: the never-imported mirrors compared with guest memory every 2 s (RX_VK_POOL_MIRROR_CHECK=1)");
    std::thread(pool_mirror_check_main).detach();
}
}   // namespace mkwvk

extern "C"
#ifdef _WIN32
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
int mkwvk_mirror_read(uint64_t guest, uint64_t size, void* out) {
    return mkwvk::memory_mirror_read(guest, size, out);
}
