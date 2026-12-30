// Copyright (C) 2026 Sacrappy

// tests/test_staging_burst.py puts vk_texture.cpp's staging() and texture_frame's give-back loop where ACTUAL is and
// runs the cases below: frames that stage, then present, on a clock the fixture moves.
#include <vulkan/vulkan.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace fixture {
void require(bool ok, const char* why) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", why);
        std::exit(1);
    }
}
int64_t now_ns = 1'000'000'000;
struct Clock {   // (std::chrono::steady_clock in the code cut out)
    using duration = std::chrono::nanoseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<Clock, duration>;
    static constexpr bool is_steady = true;
    static time_point now() { return time_point(duration(now_ns)); }
};
struct VmaAllocation_T {};
using VmaAllocation = VmaAllocation_T*;
unsigned makes = 0, destroys = 0;
uint8_t mapped_stand_in;   // (never written: the cases only count arenas)
uint64_t rec_value = 1, completed_value = 0;
struct { VkPhysicalDeviceProperties props{}; } dev;
bool create_buffer(uint64_t, VkBufferUsageFlags, bool, VkBuffer& b, VmaAllocation& a, void** map) {
    a = new VmaAllocation_T;
    b = reinterpret_cast<VkBuffer>(a);
    *map = &mapped_stand_in;
    makes++;
    return true;
}
void destroy_buffer(VkBuffer b, VmaAllocation a) {
    require(a && b == reinterpret_cast<VkBuffer>(a), "an arena is destroyed with its own allocation");
    delete a;
    destroys++;
}
void logf(const char*, ...) {}
enum LogLevel : int { log_error, log_warn, log_info, log_debug, log_trace };
void logf_at(LogLevel, const char*, ...) {}
// (texture_frame's: Linux memory pressure is on, and it has just begun; VRAM is near what the driver allows. The cases
// set them)
unsigned char pool_pressure = 0;
enum class MemKind { Staging };
struct MemKindScope { explicit MemKindScope(MemKind) {} };
// (staging()'s count of every arena it makes, and their time: the log's "staging ... made so far")
std::atomic<uint64_t> st_arena_makes{0};
std::atomic<int64_t> st_arena_make_ns{0};

// (staging()'s RX_VK_STAGING_HOST placement and texture_frame's give-back of the arenas in it: the fixture's device-local
// host-visible heap. bar_heap 0: there is none, and every arena is made as before. The bar_* cases make it 256 MB (a card
// without resizable BAR), say whether the driver tells its budget, and set what the rest of the game uses of it)
uint64_t bar_heap = 0, bar_budget = 0, bar_other = 0;
bool bar_budget_told = true;
unsigned host_makes = 0, fits_asked = 0;
uint64_t bar_used();   // (bar_other and the arenas placed in the heap: after ACTUAL, where Arena is)
uint64_t bar_heap_size() { return bar_heap; }
bool bar_heap_budgeted() { return bar_heap && bar_budget_told; }
bool bar_heap_fits(uint64_t n) {   // (vk_vma.cpp's rule: room for n more with 32 MB to spare)
    fits_asked++;
    return bar_used() + n + (32ull << 20) <= bar_budget;
}
bool bar_heap_over() { return bar_used() > bar_budget; }
bool create_buffer_host(uint64_t n, VkBufferUsageFlags u, VkBuffer& b, VmaAllocation& a, void** map) {
    host_makes++;
    return create_buffer(n, u, true, b, a, map);
}

/* ACTUAL */

constexpr uint64_t MB = 1ull << 20;
uint64_t keep = 64 * MB;   // (what a card of 6.5 GB or less keeps between loads; 256 MB above)
// One frame: a submission that stages the pieces, then the present. The GPU finishes a frame's submission between that
// frame's present and the next one (one frame in flight)
void frame(const std::vector<uint64_t>& pieces, int64_t ms = 33) {
    rec_value++;
    for (uint64_t n : pieces) require(staging(n).buffer != VK_NULL_HANDLE, "a piece is staged");
    completed_value = rec_value - 1;
    give_back(completed_value, keep);
    now_ns += ms * 1'000'000;
}
uint64_t bar_used() {
    uint64_t n = bar_other;
    for (const Arena& a : arenas) n += a.in_bar ? a.size : 0;
    return n;
}
uint64_t held() {
    uint64_t n = 0;
    for (const Arena& a : arenas) n += a.size;
    return n;
}

int run(int argc, char** argv) {
    require(argc == 2, "a case");
    const std::string test = argv[1];
    const bool off = getenv("RX_VK_STAGING_BURST_S") && atoll(getenv("RX_VK_STAGING_BURST_S")) == 0;
    dev.props.limits.nonCoherentAtomSize = 64;
    if (test == "consecutive") {
        // a little staged in each of 20 frames in a row: the frame before's arena is not the GPU's to give yet, so two take
        // turns. Kept to 64 MB, the idle one of the two went at every second present and was made again a frame later
        for (int i = 0; i < 20; i++) frame({1 * MB});
        if (off) require(makes >= 8, "RX_VK_STAGING_BURST_S=0: an arena made every second frame, as before");
        else require(makes == 2 && destroys == 0, "two arenas made for 20 frames in a row, none given back between");
        require(st_arena_makes.load() == makes, "every arena made is counted, for the log's line");
    } else if (test == "settles") {
        for (int i = 0; i < 20; i++) frame({1 * MB});
        for (int i = 0; i < 70; i++) frame({});   // (2.3 s with nothing staged)
        require(arenas.size() == 1 && held() == 64 * MB, "the load over, what is kept between loads is left");
        for (int i = 0; i < 31; i++) frame({}, 1000);
        require(arenas.empty() && destroys == makes, "nothing staged for 30 s: none kept");
    } else if (test == "cap") {
        frame({60 * MB, 60 * MB, 60 * MB, 60 * MB, 60 * MB, 60 * MB});   // (60 + 60 MB do not fit one arena: six)
        require(arenas.size() == 6, "six arenas for six pieces of 60 MB");
        frame({});
        if (off) require(held() == 64 * MB, "RX_VK_STAGING_BURST_S=0: 64 MB kept, as before");
        else require(held() == 256 * MB, "at most 256 MB of the arenas just used are kept");
    } else if (test == "big") {
        frame({100 * MB});
        require(arenas.size() == 1 && arenas[0].size == 100 * MB, "a piece over 64 MB has an arena of its size");
        frame({});
        require(arenas.empty(), "an arena over 64 MB goes once the GPU is done with it, used a moment ago or not");
    } else if (test == "keep256") {
        keep = 256 * MB;   // (a card over 6.5 GB: the rule adds nothing to what it keeps)
        for (int i = 0; i < 20; i++) frame({1 * MB});
        require(makes == 2 && destroys == 0, "256 MB kept between loads: two arenas for 20 frames, as before");
        frame({60 * MB, 60 * MB, 60 * MB, 60 * MB, 60 * MB, 60 * MB});
        frame({});
        require(held() == 256 * MB, "256 MB kept between loads: no more than that after a load");
    } else if (test == "short") {
        // VRAM near what the driver allows (over 90% of it, or Linux memory pressure on an integrated GPU): the rule is off,
        // and what stays is what the card keeps between loads, as before the rule. On a card of 6.5 GB or less the arenas are
        // VRAM behind the BAR: the 192 MB more would come off what a load's textures need
        pool_pressure = 1;
        frame({60 * MB, 60 * MB, 60 * MB, 60 * MB, 60 * MB, 60 * MB});
        require(arenas.size() == 6, "six arenas for six pieces of 60 MB");
        frame({});
        require(held() == 64 * MB, "VRAM short: 64 MB kept, not a burst's 256 MB");
        for (int i = 0; i < 20; i++) frame({1 * MB});
        require(makes >= 14, "VRAM short: an arena made every second frame, as before the rule");
        pool_pressure = 0;   // (room again: the rule is back)
        const unsigned before = makes;
        for (int i = 0; i < 20; i++) frame({1 * MB});
        require(makes <= before + 1, "room again: two arenas take turns, none made every second frame");
        frame({60 * MB, 60 * MB, 60 * MB, 60 * MB, 60 * MB, 60 * MB});
        frame({});
        require(held() == 256 * MB, "room again: at most 256 MB of the arenas just used are kept");
    } else if (test == "bar_room") {
        // a 256 MB heap with 100 MB of it in use: a 64 MB arena fits with 32 MB to spare, and goes there
        bar_heap = bar_budget = 256 * MB, bar_other = 100 * MB;
        frame({1 * MB});
        require(arenas.size() == 1 && arenas[0].in_bar && !host_makes, "an arena that fits is placed in the small heap");
    } else if (test == "bar_full") {
        // 200 MB of it in use: 64 MB more and 32 MB to spare do not fit, so the arena is made in system memory
        bar_heap = bar_budget = 256 * MB, bar_other = 200 * MB;
        frame({1 * MB});
        require(arenas.size() == 1 && !arenas[0].in_bar && host_makes == 1, "an arena with no room goes to system memory");
    } else if (test == "bar_flip") {
        // the first arena fits; the second, made while the GPU still reads the first, does not (100 + 64 + 64 + 32 > 256)
        bar_heap = bar_budget = 256 * MB, bar_other = 100 * MB;
        frame({1 * MB});
        frame({1 * MB});
        require(arenas.size() == 2 && arenas[0].in_bar && !arenas[1].in_bar && host_makes == 1,
                "the first arena in the small heap, the second in system memory");
        // then the rest of the game's use grows past the budget (the Market's recording streams and page table): the idle
        // arena in the heap is given back at the next present, though it was used a moment ago; the one in system memory stays
        bar_other = 200 * MB;
        frame({});
        require(arenas.size() == 1 && !arenas[0].in_bar && destroys == 1, "over the budget: the idle arena in the small heap is given back");
        // room again, and a burst needs a second arena: it goes back to the heap
        bar_other = 100 * MB;
        frame({1 * MB});
        frame({1 * MB});
        require(arenas.size() == 2 && !arenas[0].in_bar && arenas[1].in_bar && host_makes == 1, "room again: a new arena in the small heap");
    } else if (test == "bar_untold") {
        // the driver has no VK_EXT_memory_budget: nothing says when the heap is full, so every arena is placed as before
        // (in it), not all in system memory
        bar_heap = bar_budget = 256 * MB, bar_other = 200 * MB, bar_budget_told = false;
        for (int i = 0; i < 4; i++) frame({60 * MB, 60 * MB});
        require(makes >= 2 && !host_makes && !fits_asked, "no budget told: every arena made as before");
        for (const Arena& a : arenas) require(!a.in_bar, "no budget told: no arena marked as in the small heap, none given back for it");
    } else if (test == "bar_switch") {
        // RX_VK_STAGING_HOST=1: always system memory, room or not; =0: always as before, no room or not
        const bool on = getenv("RX_VK_STAGING_HOST") && atoi(getenv("RX_VK_STAGING_HOST")) != 0;
        bar_heap = bar_budget = 256 * MB, bar_other = on ? 0 : 200 * MB;
        frame({1 * MB});
        require(host_makes == (on ? 1u : 0u) && !arenas[0].in_bar && !fits_asked, "the switch decides, not the heap's room");
    } else {
        require(false, "a known case");
    }
    return 0;
}
} // namespace fixture
int main(int argc, char** argv) { return fixture::run(argc, argv); }
