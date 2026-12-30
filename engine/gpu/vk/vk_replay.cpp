// Copyright (C) 2026 Sacrappy

// The NVN replay on Vulkan: the game's recorded command buffers (host/nvn_native.c, records in rx_nvn.h) at each
// submit, recorded into a Vulkan command buffer and submitted with the next value of a timeline semaphore (the NVN
// fences); and the window presents.
//
// Each recording has two command buffers: the replay's, and one submitted right before it that texture uploads and
// new images' layout changes go to (vk_texture.cpp), so no pass has to end for them. The stream's memory writes
// happen on the GPU timeline: guest memory is shared with the GPU, so a CPU write at replay time would reach draws
// recorded before it. Uniform updates (UPDATE_UB) are written at the end of their recording, and the draws after
// one bind a copy of the range with it in (ub_overlay), so a pass need not end for them either.
//
// Without a window (HOS_HEADLESS) presents render into an image of their own; RX_VK_SHOTS=<dir> writes every
// RX_VK_SHOT_EVERY-th one (default 300) there as a PNG.
#include <algorithm>
#include <sys/stat.h>
#ifndef _WIN32
#include <dlfcn.h>   // (jt_mark: hos_jt_mark_ext, looked up in the exe)
#endif
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <exception>
#include <thread>
#include <string>
#include <map>
#include <set>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

#include "vk_temporal.h"
#include "vk_fsr3_inputs.h"   // (the camera jitter while AMD FSR 3.1 upscales)
#include "status_line.h"
#include "vk_reflex.h"
#include "compat/hookshot_env.h"   // (env_value_off: RX_VK_UB_GAP8)
#include "vk_draw.h"
#include "mesh_conv.h"   // (RX_VK_MESH_CONV=2: the indirect mesh draws after a barrier of the game's, scanned there)
#include "vk_dump.h"
#include "vk_paths.h"   // (game_module_path: the frame trace beside the game)
#include "vk_gprof.h"
#include "profile_run.h"   // (the performance profile's pass timestamps: tprof_bind)
#include "vk_framegen.h"
#include "vk_menu.h"
#include "perf_report.h"
#include "vk_opt_ids.h"
#include "vk_perf.h"
#include "segment_plan.h"   // (TICK-050: the parallel replay's segment count)
#include "par_ideal_rule.h"   // (the recording workers' ideal processors, RX_VK_PARALLEL_IDEAL)
#include "completion_tracker.h"   // (stream ORDER2: the recordings' completion tracked off the order thread)
#include "present_pace_rule.h"   // (ARR1: the present pace, HL_PRESENT_PACE)
#include "feed_stats.h"           // (stream ORDER3: why the GPU sat idle between recordings)
#include "submit_seq.h"           // (stream DECOUPLE: the lanes' submit sequencer, RX_VK_LANES / RX_VK_LANES_CHECK)
#include "timeline_order.h"       // (DECOUPLE3: the timeline's signals never go back, a present held by the order thread)
#include "vk_jobs.h"
#include "storm_hold.h"
#include "vk_shader.h"
#include "vk_state.h"
#include "vk_texture.h"
#include "vk_xfer.h"
#include "vk_present_rect.h"
#include "vk_present_trace.h"

#include "vk_internal.h"
#include "draw_capture.h"
#include "vk_tl_clock.h"   // (RX_VK_TL: the timeline's host time domain)
#include "vk_lag.h"   // (RX_VK_LAG_LOG)
#include "readback_late.h"   // (RX_VK_READBACK_LATE)
#include "readback_wait.h"   // (the hitch rows' labels of a read's wait, RX_VK_STRICT_BOUND)
#include "exe_base.h"   // (RX_VK_RB_PROF's call sites: offsets in the exe)
#include "wait_own.h"   // (RX_VK_WAIT_OWN)
#include "perf_parts.h"   // (the frame's parts for the performance summary: submit/present scopes, the waits)
#include "vk_work.h"   // (after the others: counts the commands that do GPU work, for full_barrier)

namespace mkwvk {
// (FOOT3) The pipeline cache's count for the log line in log_frame_stats, defined in vk_draw.cpp (the cache's file, and the
// release's play file). Declared here and not in vk_draw.h: that header's text is part of the notes' state stamp
// (nx2/build.py HOOKSHOT_STATE_STAMP) and a change there starts every player's notes over; a log accessor is not worth that.
int64_t pcache_new_since_start();
int64_t pcache_new_since_save();
// (HeyListen, TICK-054) the host's frame-timeline marks (HOS_JOBTRACE, tools/bench/frameline.py): hos_jt_mark_ext, exported by
// the game's exe and looked up there (the host's headers are not included here; vk_api.h is a shader-stamp input). A call that
// returns at once while the trace window is closed. Kinds: 9/10 the replay thread waiting for its segments, 11/12 a submit's
// capture made, 13/14 a parallel replay's dry pass, 15/16 a submission's memory work (its capture taken), 17 the segments handed
// out to the workers, 18 the replay thread's own segment recorded (RX_VK_PARALLEL_SELF);
// 19, 20, 21 (points, diagnosis): the mirrors synced before the segments, what came before submitted, their recordings begun
void jt_mark(int kind, uint64_t v) {
#ifdef _WIN32
    static void (*const fn)(int, uint64_t) =
        reinterpret_cast<void (*)(int, uint64_t)>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(nullptr), "hos_jt_mark_ext")));
    if (fn) fn(kind, v);
#else
    // (Linux: the exe exports it by name, nx2/build.py's --export-dynamic-symbol list; GetModuleHandle(nullptr) is no handle there)
    static void (*const fn)(int, uint64_t) = reinterpret_cast<void (*)(int, uint64_t)>(dlsym(RTLD_DEFAULT, "hos_jt_mark_ext"));
    if (fn) fn(kind, v);
#endif
}
extern std::atomic<bool> movie_networks_slow;   // (vk_draw.cpp: the movie networks left out, issue 109)
int64_t presents_now;   // (the presents so far, for SlowWatch)
namespace {
const char* rb_thread_label() {
    thread_local char name[40];
    thread_local bool have = false;
    if (!have) {
        have = true;
        snprintf(name, sizeof name, "tid%lu", (unsigned long)GetCurrentThreadId());
        typedef HRESULT(WINAPI * GetDesc)(HANDLE, PWSTR*);
        const GetDesc gd = (GetDesc)(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
        PWSTR w = nullptr;
        if (gd && SUCCEEDED(gd(GetCurrentThread(), &w)) && w) {
            char u[40]{};
            WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof u - 1, nullptr, nullptr);
            if (u[0]) snprintf(name, sizeof name, "%s", u);
            LocalFree(w);
        }
    }
    return name;
}
// ---- (stream R3) RX_VK_WAIT_LOG=1: every wait of a thread inside the renderer, by site and thread, a line every 300 presents ----
// (the pipeline question: does a game thread ever wait on the slot ring (uploads), a mirror sync, a capture's write-back or the replay's
// lock, and for how long. Sites nest: a readback's wait_value sits inside its wait_recorded; each is its own total. Logging only)
enum WaitSite { WS_SLOT, WS_VALUE, WS_RECORDED, WS_LOCK_SUBMIT, WS_LOCK_PRESENT, WS_DRAIN, WS_TICKET, WS_CAPTURE_WB, WS_CAPTURE_COPY,
                WS_OT_DONE, WS_OT_SLOT, WS_OT_IDLE, WS_OT_JOB, WS_JOIN, WS_SIGNAL_LOCK, WS_LATE_FIX, WS_COUNT };
const char* const kWaitSite[WS_COUNT] = {"slot ring (recording_wait)", "wait_value", "wait_recorded", "replay lock (submit)", "replay lock (present)",
                                         "present drain", "readback ticket", "capture's write-back wait", "capture copy (not a wait)",
                                         "the order thread's done marks", "a present slot (RX_VK_ORDER_AHEAD)", "order thread: idle",
                                         "order thread: a job", "a group's segments (join)", "submit_order_mu (CPU signal or present)",
                                         "a late fix (TICK-060)"};
struct WaitAgg { int64_t n = 0, slow = 0, ns = 0, max = 0; };
bool wait_log_on() {
    static const bool v = getenv("RX_VK_WAIT_LOG") != nullptr;
    return v;
}
std::mutex wl_mu;
std::map<std::pair<std::string, int>, WaitAgg> wl_agg;
int64_t wl_from = 0, wl_next = 0;
void wait_note(int site, int64_t ns);
// (STUT3) every thread's time in each wait site since the last hitch-log read (wait_frame_take, perf_report.cpp): always kept, one
// relaxed add a scope; and the presents handed over and not shown when the presenting thread began its wait for a present slot
std::atomic<int64_t> ws_frame_ns[WS_COUNT];
std::atomic<int> ws_slot_ahead{-1};
// (DECOUPLE) where each thread is among these sites now, for the order thread's stall watch (ot_watch): a slot a thread, the innermost
// site and since when. Always kept (two relaxed stores a scope); read only when a stall is logged
struct WhereSlot {
    std::atomic<int> site{-1};
    std::atomic<int64_t> since{0};
    std::atomic<uint32_t> tid{0};
};
constexpr int kWhereSlots = 96;
WhereSlot where_slots[kWhereSlots];
std::atomic<int> where_n{0};
thread_local int tl_where = -1;
struct WaitScope {
    int site;
    int64_t t0 = 0;
    WhereSlot* w = nullptr;
    int prev_site = -1;
    int64_t prev_since = 0;
    explicit WaitScope(int s) : site(s) {
        const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
        t_in = now;
        if (wait_log_on()) t0 = now;
        if (tl_where < 0) {
            tl_where = where_n.fetch_add(1, std::memory_order_relaxed);
            if (tl_where < kWhereSlots) where_slots[tl_where].tid.store((uint32_t)GetCurrentThreadId(), std::memory_order_relaxed);
        }
        if (tl_where >= kWhereSlots) return;
        w = &where_slots[tl_where];
        prev_site = w->site.load(std::memory_order_relaxed), prev_since = w->since.load(std::memory_order_relaxed);
        w->since.store(now, std::memory_order_relaxed), w->site.store(s, std::memory_order_release);
    }
    int64_t t_in = 0;   // (STUT3: for ws_frame_ns, always)
    ~WaitScope() {
        const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
        if (site >= 0 && site < WS_COUNT && t_in) ws_frame_ns[site].fetch_add(now - t_in, std::memory_order_relaxed);
        if (t0) wait_note(site, now - t0);
        if (w) w->site.store(prev_site, std::memory_order_release), w->since.store(prev_since, std::memory_order_relaxed);
    }
    WaitScope(const WaitScope&) = delete;
    WaitScope& operator=(const WaitScope&) = delete;
};
void wait_note(int site, int64_t ns) {
    std::lock_guard lk(wl_mu);
    if (!wl_from) wl_from = presents_now, wl_next = presents_now + 300;
    WaitAgg& a = wl_agg[{rb_thread_label(), site}];
    a.n++, a.ns += ns, a.max = std::max(a.max, ns);
    if (ns > 50000) a.slow++;
    if (presents_now < wl_next) return;
    const double frames = (double)std::max<int64_t>(1, presents_now - wl_from);
    static int logged = 0;
    if (logged++ < 60)
        for (const auto& [k, v] : wl_agg)
            logf("vk: waitlog %lld presents: %-26s %-30s %.2f ms/frame, %.2f waits/frame (%.2f over 50 us), max %.2f ms", (long long)frames,
                 k.first.c_str(), kWaitSite[k.second], v.ns / 1e6 / frames, v.n / frames, v.slow / frames, v.max / 1e6);
    wl_agg.clear();
    wl_from = presents_now, wl_next = presents_now + 300;
}
// ---- (stream R2) RX_VK_TL=<present>: a timeline of what the renderer's threads do over 3 frames from that present on (threads by
// name, times in ms from the window's start): the submits and their replays, the CPU's event signals, the stops at event
// waits, the presents and their drains, the fence waits, the readbacks with their waits. Logging only ----
// (RX_VK_RB_PROF: what wait_recorded spent, by this thread since the readback began: the flush's wait (the pending late fix and the
// queue's lock), the recordings' timeline, and the readbacks whose recording was not known yet)
thread_local int64_t rb_wr_ns[2] = {0, 0}, rb_wr_miss = 0, rb_fl_ns[3] = {0, 0, 0};   // (queue_flush_for: the late fix's wait, the queue's lock, the flush)
struct TlEv {
    int64_t t;
    const char* what;
    uint64_t a, b, c;
    char thread[24];
};
constexpr uint32_t kTlMax = 1 << 15;
TlEv tl_ring[kTlMax];
std::atomic<uint32_t> tl_n{0};
std::atomic<int> tl_active{0};
int64_t tl_from = -2;
int64_t tl_t0 = 0;
inline int64_t tl_now() { return std::chrono::steady_clock::now().time_since_epoch().count(); }
// RX_VK_TL=<present>, or RX_VK_TL_S=<seconds after the first present> (the window opens at the first present after that)
int64_t tl_start_ns = 0;
bool tl_wanted() {
    static const int64_t from = getenv("RX_VK_TL") ? atoll(getenv("RX_VK_TL")) : -1;
    tl_from = from;
    if (getenv("RX_VK_TL_S")) tl_start_ns = tl_now() + (int64_t)(atof(getenv("RX_VK_TL_S")) * 1e9);
    return from >= 0 || tl_start_ns;
}
void tl_ev(const char* what, uint64_t a, uint64_t b, uint64_t c) {
    if (!tl_active.load(std::memory_order_relaxed)) return;
    const uint32_t i = tl_n.fetch_add(1);
    if (i >= kTlMax) return;
    TlEv& e = tl_ring[i];
    e.t = tl_now(), e.what = what, e.a = a, e.b = b, e.c = c;
    snprintf(e.thread, sizeof e.thread, "%s", rb_thread_label());
}
/// at the top of a present: opens the window at present `from`, writes it out 3 presents later
inline void tl_ev(const char* what, uint64_t a = 0, uint64_t b = 0) { tl_ev(what, a, b, 0); }
void tl_gpu_open();                  // (stream R2: the GPU side of the window, below with the recordings' timestamps)
void tl_gpu_close();
void tl_gpu_dump(int64_t t0_ns);
void tl_at_present(int64_t presents) {
    static const bool want = tl_wanted();
    if (!want) return;
    if (tl_start_ns && tl_now() >= tl_start_ns) tl_from = presents, tl_start_ns = 0;
    if (presents == tl_from && !tl_active.load()) tl_t0 = tl_now(), tl_n = 0, tl_active = 1, tl_gpu_open();
    static const int64_t frames = getenv("RX_VK_TL_FRAMES") ? std::max(1, atoi(getenv("RX_VK_TL_FRAMES"))) : 3;   // (the window's length in presents)
    if (presents == tl_from + frames + 11 && tl_from >= 0) tl_gpu_dump(tl_t0);   // (the recordings' times are read once their slots come round)
    if (presents == tl_from + frames && tl_active.load()) {
        tl_active = 0;
        tl_gpu_close();
        const uint32_t n = std::min<uint32_t>(tl_n.load(), kTlMax);
        std::vector<uint32_t> ord(n);
        for (uint32_t i = 0; i < n; i++) ord[i] = i;
        std::sort(ord.begin(), ord.end(), [](uint32_t a, uint32_t b) { return tl_ring[a].t < tl_ring[b].t; });
        logf("vk: tl begin (%u events from present %lld)", n, (long long)tl_from);
        for (uint32_t i : ord) {
            const TlEv& e = tl_ring[i];
            logf("vk: tl %9.3f %-22s %-14s %#llx %#llx %#llx", (e.t - tl_t0) / 1e6, e.thread, e.what, (unsigned long long)e.a,
                 (unsigned long long)e.b, (unsigned long long)e.c);
        }
        logf("vk: tl end");
    }
}
} // namespace
// (TICK-033, vk_draw.cpp: real occlusion counts, RX_VK_OCC_REAL) each draw and dispatch of the stream numbered in stream order: on
// the replay thread (serial and dry passes) and on a segment's thread from the dry pass's number at its start
extern thread_local int64_t occ_draw_slot;
extern thread_local int64_t occ_gate_draw;   // (OCC1, RX_VK_OCC_GATE: the proxy the draw in hand is gated on)
bool occ_gate_find(uint64_t addr, uint64_t& slot);
void occ_gate_segment(VkCommandBuffer cmd, uint64_t lo, uint64_t hi);
void occ_gate_segment_end();
int occ_mode();
void occ_advance(uint64_t serial, uint64_t value);
uint64_t occ_report(uint64_t addr, uint64_t lo, uint64_t hi, uint64_t value, uint64_t fixed, uint64_t prog);
void occ_cond(uint64_t addr, int mode, uint64_t x, uint64_t y, bool on, uint64_t serial);
void occ_present(int64_t presents, uint64_t serial, uint64_t done);
bool occ_cond_pending(uint64_t addr);
void occ_resolve_all();
void occ_give_up();
const uint8_t* occ_stop_at = nullptr;   // (RX_VK_OCC_REAL=4: where a dry pass stopped for a condition on a report not read yet)
uint64_t occ_serial = 0;              // (the replay thread's)
thread_local uint64_t occ_wserial = 0;   // (a segment's thread)
uint64_t occ_win_lo = 0;              // (the serial at the last samples-passed reset)
thread_local uint64_t gate_cur = 0;   // (OCC1: the render condition in force's proxy, its serial + 1; 0: none)
struct OccSlot {   // (the draw's serial for draw()'s query; mode 6: a query only for the first draw after a reset, the gate of the condition in force)
    OccSlot(uint64_t serial, bool first_since_reset) {
        const int m = occ_mode();
        if (!m) return;
        if (m != 6 || first_since_reset) occ_draw_slot = (int64_t)serial;
        if (m == 6 && gate_cur) occ_gate_draw = (int64_t)(gate_cur - 1);
    }
    ~OccSlot() { occ_draw_slot = -1, occ_gate_draw = -1; }
};
void hang_watch_start();   // (EvilOOT, vk_hangdump.cpp: RX_VK_HANG_DUMP)
void hang_stacks_to_log(const char* why);   // (HANG3, vk_hangdump.cpp: every thread's stack into the log)
struct CondNote { int64_t present; uint64_t addr, x, y; int mode; bool on; };   // (the last render conditions, for a dark frame)
CondNote cond_ring[1 << 15];
uint32_t cond_ring_at = 0;
namespace {

// ---- submissions: a timeline semaphore; value n = the n-th submit done ----
VkSemaphore timeline = VK_NULL_HANDLE;
// ---- (hookshot) recordings by number: a second timeline, signalled at the end of every recording with its number, and the
// recording each submission was finished in. The timeline above is signalled only as far as no older submission is stopped
// at a wait, and every NVN queue's submissions share its numbers: a fence taken on one queue waited for the other queues'
// stopped work too, and a wait for it forced that work past the waits it stopped at (OoT's presentation work run ahead of
// the scene work it waits for: a frame of the fog, haze and sun shafts of the frame before). NVN's fences are per queue: a
// wait for one is a wait for that queue's work, here for the recordings it was finished in. RX_VK_PER_QUEUE_FENCES=0: as
// before ----
VkSemaphore rec_timeline = VK_NULL_HANDLE;
uint64_t rec_seq = 0;                       // (the recordings submitted so far; replay_mu)
std::vector<uint64_t> rec_open_values;      // (the submissions finished in the recording being made; replay_mu)
std::vector<uint64_t> rec_open_qvalues;     // (TICK-058: those of them submitted on a queue, value_queue's; replay_mu)
std::mutex rec_map_mu;
// (HeyListen, TICK-058) RX_VK_FENCE_POLL_FAST=1: the submissions finished whole (not stopped at a wait) on a queue, by value
// (slot = value & 16383 holds the value), marked once value_rec has their recording: a fence poll (a wait of timeout 0) on one of
// them answers from the recordings' timeline without sync_order_mu, which submit_q and present hold for whole replays (the main
// thread's two nvnSyncWait looks a frame, f_8042cd20, waited 1.4 ms a frame for it behind the Presentation Thread's replay).
// See wait_inner and invalidate. Off: with the wait moved to the readbacks that need it, the readbacks (~12 a frame on the main
// thread, 2-12 on each module worker) waited 0.5-1.9 ms a frame each thread (TICK-058).
constexpr uint64_t kWholeSlots = 16384;
std::atomic<uint64_t> whole_val[kWholeSlots];
// (HeyListen, TICK-059) RX_VK_READBACK_TICKET=1: the fast poll above, and the readbacks' order it skipped kept by a ticket: the
// poll notes the sync_order_mu section in progress, and a CPU readback (invalidate) waits until that section has left, the order
// the poll's lock gave it, instead of the poll waiting (see invalidate). =2 (a diagnostic, not the locked path's order): only
// the readbacks of ranges with write-backs wait. Off: RX_VK_FENCE_POLL_FAST=1 alone is TICK-058's v3
int readback_ticket() {
    static const int v = getenv("RX_VK_READBACK_TICKET") ? atoi(getenv("RX_VK_READBACK_TICKET")) : 0;
    return v;
}
bool fence_poll_fast_on() {
    static const bool v = (getenv("RX_VK_FENCE_POLL_FAST") && atoi(getenv("RX_VK_FENCE_POLL_FAST")) != 0) || readback_ticket();
    return v;
}
std::map<uint64_t, uint64_t> value_rec;     // submission value (or a recording's own) -> the recording that finished it
std::map<uint64_t, uint64_t> value_own;     // a recording's own value -> that recording (Erfboom: vk_timeline_wait's rec_timeline wait)
// (HeyListen, RX_VK_SYNC_HONEST=1, default off) value_rec keeps the FIRST recording a value was put in (emplace): a submission stopped at an
// event wait is mapped to the recording of its piece before the wait, and a game fence for it was answered as soon as that one was
// done, while the rest of its work (after the wait) was still on the GPU (RX_VK_LAG_LOG: 96% of the answers the game gets, 8 ms early).
// With the switch a fence waits for the recording its last piece went into (value_end), or for the timeline while none is known.
std::map<uint64_t, uint64_t> value_end;
bool sync_honest_on() {
    static const bool v = [] {
        const bool on = getenv("RX_VK_SYNC_HONEST") && atoi(getenv("RX_VK_SYNC_HONEST")) != 0;
        if (on) logf("vk: fence waits honest (RX_VK_SYNC_HONEST): a fence waits for the recording its work ended in");
        return on;
    }();
    return v;
}
std::unordered_map<uint64_t, uint64_t> q_last;   // queue -> its last submission's value (sync_order_mu)
std::map<uint64_t, uint64_t> value_queue;   // a submission's value -> its queue (sync_order_mu)
std::atomic<uint64_t> pushed{0};
std::atomic<uint64_t> q_values{0};   // the fence values handed out (a submit or a present takes one each)
std::mutex replay_mu;   // one replay at a time (the game submits from several threads)
// (stream SUB1, RX_VK_SUB_OVERLAP) a submission whose end waits for its group's last segment returns from run_submit with its group pending
// (defer_group, sub_pend); whoever takes replay_mu for anything that submits or waits completes it first (ReplayLock), and the replay thread's own
// first submit after it does (submit_recording). tl_replay_depth: this thread holds replay_mu (the hooks complete the pending one directly)
thread_local int tl_replay_depth = 0;
std::atomic<bool> sub_pend_flag{false};
bool sub_pend = false;           // (replay_mu: a submission's end is pending: defer_group is its group)
uint64_t sub_pend_value = 0;     // (its value: `pushed` moves to it when its end is in the queue)
std::atomic<uint64_t> sub_pend_value_a{0};   // (DECOUPLE: the same, for the order thread's done marks after its job: ot_main)
void ot_end_sent(uint64_t v);    // (DECOUPLE: a pending submission's end is in the queue: the order thread's done marks may pass it)
int64_t sub_pend_t0 = 0;         // (when it was handed off, steady clock ns)
void sub_complete_now();   // (replay_mu held: the pending submission's group joined, its end sent)
struct ReplayLock {
    std::unique_lock<std::mutex> lk;
    explicit ReplayLock(bool complete = true) : lk(replay_mu) {
        tl_replay_depth++;
        if (complete && sub_pend_flag.load(std::memory_order_relaxed)) sub_complete_now();
    }
    ~ReplayLock() { tl_replay_depth--; }
    ReplayLock(const ReplayLock&) = delete;
    ReplayLock& operator=(const ReplayLock&) = delete;
};
// (RX_VK_BATCH: see queue_flush_locked)
VkSemaphore batch_tl = VK_NULL_HANDLE;
uint64_t batch_next = 0, batch_flushed = 0;
std::atomic<int64_t> batch_sent_ns[64];   // (stream ORDER3: when each batch's flush went out, by batch number, for RX_VK_FEED_LOG)
struct { std::vector<VkCommandBufferSubmitInfo> cbs; uint64_t signal = 0; bool any_signal = false; uint64_t rec = 0; } pend;   // (rec: the recordings' timeline value the held ones reach)

int64_t st_flushes, st_batched_cbs;
enum { FR_OTHER, FR_POLL, FR_WAIT, FR_SLOT, FR_PRESENT, FR_CAP, FR_VALUE, FR_COUNT };
int64_t st_reason[FR_COUNT];
int flush_reason = FR_OTHER;
std::chrono::steady_clock::time_point pend_since;

struct Recording {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPool upload_pool = VK_NULL_HANDLE;   // (its own: a parallel replay's threads record uploads into it while the
                                                  // replay thread records cmd, and a pool is one thread's at a time)
    VkCommandBuffer cmd = VK_NULL_HANDLE, upload = VK_NULL_HANDLE;
    VkCommandBuffer tail = VK_NULL_HANDLE;   // (stream SUB1, RX_VK_SUB_OVERLAP: the write-backs of a submission that ends after the next began, recorded by the thread that sends it, from upload_pool)
    // (a parallel replay's segment: new images' first layout changes, submitted before its uploads. Its own pool: any
    // segment's worker records into the earliest open segment's, while that segment's worker records cmd and upload)
    VkCommandPool init_pool = VK_NULL_HANDLE;
    VkCommandBuffer init = VK_NULL_HANDLE;
    uint64_t value = 0;   // the timeline value its submit signals (reusable once reached)
    int slot = 0;         // its index: the draw path keeps a descriptor pool and stream per recording
    // (its slot comes round again once its own submit is done: a fence of its own. The timeline is signalled as far
    // as no older submission is unfinished (submit_job), and a slot waiting on its value could wait on the replay)
    VkFence fence = VK_NULL_HANDLE;
    bool submitted = false;
    int grp_owner = -1;   // (stream ORDER1, RX_VK_SEG_MERGE: the slot whose fence this recording's submit signals, with others' in one submit; -1: its own)
    uint64_t batch = 0;   // (RX_VK_BATCH: the batch it went out in, waited for on batch_tl; 0: its own fence)
    mkwvk::completion::Slot comp;   // (stream ORDER2, RX_VK_COMPLETION_THREAD: the submit numbers; see comp_submit)
    bool comp_tracked = false;      // (its last submit was handed to the completion thread: its fence is waited for and reset there)
    uint64_t chk_seq = 0;           // (RX_VK_COMPLETION_CHECK: the recordings' timeline value its submit signals, 0: none known)
    uint64_t lane_ticket = 0;       // (stream DECOUPLE, RX_VK_LANES / RX_VK_LANES_CHECK: its submit sequencer ticket, taken when begun; 0: none)
};
// (24: the event waits cut a frame's command buffers into pieces, each with recordings of its own, and with 16 the
// replay waited ~1.5 ms a frame for a slot the GPU still had)
constexpr int kRecordings = 48;   // (test: 24 before; with RX_VK_BATCH the ring came round to held submits once a frame)
Recording recordings[kRecordings];
static_assert(kRecordings == 48, "fence_groups has one a slot");
int recording_index = 0;

// ---- (stream ORDER1) the order thread's driver calls: counted (RX_VK_PROF_FINE), and two ways to make them fewer ----
// RX_VK_FENCE_POLL=0: a slot's fence waited for with vkWaitForFences at once, as before; else its status is looked at first and the
// wait (a system call on the NVIDIA driver, whatever the fence's state) left out when it is signalled: ~15 recordings a frame
// RX_VK_SEG_MERGE=0: each segment of a parallel replay submitted alone, as before; else the segments already recorded when the replay
// thread gets to submit one go in the same vkQueueSubmit2 (one fence for the group: FenceGroup)
bool wall_fine_on();
struct DrvWall {
    std::atomic<int64_t> qs_ns{0}, qs_n{0}, rw_ns{0}, rw_n{0}, seg_n{0}, seg_cbs{0};
};
DrvWall drvwall;
bool fence_poll_on() {
    static const bool v = !getenv("RX_VK_FENCE_POLL") || atoi(getenv("RX_VK_FENCE_POLL")) != 0;
    return v;
}
bool seg_merge_on() {
    static const bool v = !getenv("RX_VK_SEG_MERGE") || atoi(getenv("RX_VK_SEG_MERGE")) != 0;
    return v;
}
struct DrvTime {   // (adds its scope's wall time to a pair of counters when RX_VK_PROF_FINE is on)
    std::atomic<int64_t>& ns;
    std::atomic<int64_t>& n;
    int64_t t0;
    static int64_t now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    DrvTime(std::atomic<int64_t>& a, std::atomic<int64_t>& b) : ns(a), n(b), t0(wall_fine_on() ? now() : 0) {}
    ~DrvTime() {
        if (!t0) return;
        ns.fetch_add(now() - t0, std::memory_order_relaxed);
        n.fetch_add(1, std::memory_order_relaxed);
    }
    DrvTime(const DrvTime&) = delete;
    DrvTime& operator=(const DrvTime&) = delete;
};
struct Recording;
// ---- (stream ORDER2, step 1) RX_VK_COMPLETION_THREAD=1 (off until measured): the order thread never waits on the GPU's completion ----
// The order thread (the replay thread under sync_order_mu) spent 5.1% of its time in recording_wait (vkGetFenceStatus, vkResetFences, or a
// vkWaitForFences when the GPU was behind: ~15 recordings a frame, driver calls on a thread that is 37% of the Market's critical path on
// a 6-core CPU). With the switch each submit's fence is handed to a thread of its own (comp_submit, under dev.present_mu: in the queue's
// order), which waits for it and resets it; recording_wait then only reads an atomic, and blocks (on a condition variable, not in the
// driver) only when the slot is wanted again before the GPU is done with it, as before. Nothing the game sees changes: the same fences,
// the same slots, the same submits in the same order; `submitted` is still cleared by the order thread, in recording_wait.
// RX_VK_COMPLETION_CHECK=1 (a diagnostic): each retired slot's recordings-timeline value is checked to have been reached, and the fence
// to be reset; a violation is logged and counted. RX_VK_COMPLETION_THREAD=0: as before. Not with RX_VK_BATCH (its recordings wait on batch_tl).
bool comp_on() {
    static const bool v = [] {
        const bool on = getenv("RX_VK_COMPLETION_THREAD") && atoi(getenv("RX_VK_COMPLETION_THREAD")) != 0;
        if (on) logf("vk: recordings' completion tracked by a thread of its own (RX_VK_COMPLETION_THREAD)");
        return on;
    }();
    return v;
}
bool comp_check_on() {
    static const bool v = getenv("RX_VK_COMPLETION_CHECK") && atoi(getenv("RX_VK_COMPLETION_CHECK")) != 0;
    return v;
}
struct CompStats {
    std::atomic<int64_t> waited{0}, waited_ns{0}, fast{0}, violations{0};
};
CompStats comp_stats;
mkwvk::completion::Tracker* comp_tracker();   // (below, once dev and Recording are known)
struct FenceGroup {
    static constexpr int kMax = 8;
    Recording* m[kMax];
    int n = 0;
};
FenceGroup fence_groups[48];   // (by the owner's slot: kRecordings, static_assert below)
/// (a fence waited for and reset: the status first, unless RX_VK_FENCE_POLL=0)
void fence_done(VkFence f) {
    if (!(fence_poll_on() && vkGetFenceStatus(dev.device, f) == VK_SUCCESS)) vkWaitForFences(dev.device, 1, &f, VK_TRUE, UINT64_MAX);
    vkResetFences(dev.device, 1, &f);
}
mkwvk::completion::Tracker* comp_tracker() {
    static mkwvk::completion::Tracker* t = new mkwvk::completion::Tracker([](uint64_t token) {   // (never destroyed: it runs to the process's end)
        static std::once_flag named;
        std::call_once(named, [] { SetThreadDescription(GetCurrentThread(), L"mkw_vk completion"); });
        VkFence f = reinterpret_cast<VkFence>(token);
        const VkResult w = vkWaitForFences(dev.device, 1, &f, VK_TRUE, UINT64_MAX);
        if (w == VK_ERROR_DEVICE_LOST) device_lost();
        if (comp_check_on() && w == VK_SUCCESS && vkGetFenceStatus(dev.device, f) != VK_SUCCESS) {
            static int failures;
            if (failures++ < 8) logf("vk: completion check: a fence waited for is not signalled");
            comp_stats.violations.fetch_add(1, std::memory_order_relaxed);
        }
        if (vkResetFences(dev.device, 1, &f) == VK_ERROR_DEVICE_LOST) device_lost();
    });
    return t;
}
/// (stream ORDER2) The submit just made, `owner`'s fence signalled by it, with the `n` recordings in it (the owner among them, last):
/// handed to the completion thread. Called with dev.present_mu held, right after a successful vkQueueSubmit2: the queue's order.
/// A recording the batch holds (r.batch) is not handed over: it has no fence of its own in flight
void comp_submit(Recording& owner, Recording* const* members, int n) {
    mkwvk::completion::Slot* s[mkwvk::completion::Tracker::kMax];
    if (n > mkwvk::completion::Tracker::kMax) n = mkwvk::completion::Tracker::kMax;
    for (int i = 0; i < n; i++) s[i] = &members[i]->comp, members[i]->comp_tracked = true;
    comp_tracker()->submit(reinterpret_cast<uint64_t>(owner.fence), s, n);
}
void comp_submit(Recording& r) {
    Recording* m = &r;
    comp_submit(r, &m, 1);
}
/// (a recording slot's last submit done: before it is used again)
void recording_wait(Recording& r) {
    if (!r.submitted) return;
    WaitScope wait_scope(WS_SLOT);
    DrvTime drv_time(drvwall.rw_ns, drvwall.rw_n);
    if (r.comp_tracked) {   // (stream ORDER2: the completion thread has the fence; here only its answer is read)
        if (mkwvk::completion::Tracker::done(r.comp)) {
            comp_stats.fast.fetch_add(1, std::memory_order_relaxed);
        } else {
            const int64_t t0 = DrvTime::now();
            comp_tracker()->wait(r.comp);
            comp_stats.waited.fetch_add(1, std::memory_order_relaxed);
            comp_stats.waited_ns.fetch_add(DrvTime::now() - t0, std::memory_order_relaxed);
        }
        if (comp_check_on()) {
            uint64_t tl = 0;
            if (r.chk_seq && rec_timeline && vkGetSemaphoreCounterValue(dev.device, rec_timeline, &tl) == VK_SUCCESS && tl < r.chk_seq) {
                static int failures;
                if (failures++ < 8)
                    logf("vk: completion check: slot %d retired at recordings value %llu, its submit signals %llu", r.slot,
                         (unsigned long long)tl, (unsigned long long)r.chk_seq);
                comp_stats.violations.fetch_add(1, std::memory_order_relaxed);
            }
            if (vkGetFenceStatus(dev.device, r.fence) == VK_SUCCESS) {
                static int failures;
                if (failures++ < 8) logf("vk: completion check: slot %d retired with its fence still signalled", r.slot);
                comp_stats.violations.fetch_add(1, std::memory_order_relaxed);
            }
        }
        r.comp_tracked = false, r.chk_seq = 0;
        r.submitted = false;
        static std::atomic<uint32_t> n{0};
        if ((n.fetch_add(1, std::memory_order_relaxed) + 1) % 7200 == 0)
            logf("vk: completion thread: %lld slots found done, %lld waited for (%.2f ms in all), %lld check violations",
                 (long long)comp_stats.fast.load(), (long long)comp_stats.waited.load(), comp_stats.waited_ns.load() / 1e6,
                 (long long)comp_stats.violations.load());
        return;
    }
    if (r.grp_owner >= 0) {   // (one of a group submitted together: the owner's fence is for all of them, and they are all done with it)
        FenceGroup& g = fence_groups[r.grp_owner];
        Recording& owner = *g.m[g.n - 1];
        fence_done(owner.fence);
        for (int i = 0; i < g.n; i++) g.m[i]->submitted = false, g.m[i]->grp_owner = -1;
        g.n = 0;
        return;
    }
    if (r.batch) {
        if (batch_flushed < r.batch) late_fix_wait_unlocked();   // (TICK-060; a stale read only waits or not for a fix)
        {
            std::lock_guard lk(dev.present_mu);
            if (batch_flushed < r.batch) flush_reason = FR_SLOT, queue_flush_locked();
        }
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &batch_tl;
        wi.pValues = &r.batch;
        vkWaitSemaphores(dev.device, &wi, UINT64_MAX);
        r.batch = 0;
        r.submitted = false;
        return;
    }
    fence_done(r.fence);
    r.submitted = false;
}

uint64_t completed() {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(dev.device, timeline, &v);
    memory_staged_apply(v);   // (RX_VK_POOL_MIRROR: the write-backs staged up to v in guest memory before anyone is told v is done)
    return v;
}
// ---- (test) RX_VK_BATCH=1: the replay's submits held and sent as one vkQueueSubmit2 ----
// On amdgpu every command submission pays for all imported host memory (userptr) again; the replay made ~6 a frame.
// Held submits go out at the next point that needs the GPU's results or the queue's order: a wait, a readback, a
// present, a sparse bind, another submit (queue_flush_locked under dev.present_mu).
// (hookshot) on by default with Mesa's RADV, where it was measured (issue 413: a Radeon 8060S on Bazzite, ~10 -> 30-50 fps, the
// replay's queue submit ~70 -> ~6 ms a frame); elsewhere as before. RX_VK_BATCH=0 / 1: off / on on any driver
bool batch_on() {
    static const bool on = [] {
        bool radv = false;
        VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &dp;
        if (dev.physical) vkGetPhysicalDeviceProperties2(dev.physical, &p2), radv = dp.driverID == VK_DRIVER_ID_MESA_RADV;
        const char* e = getenv("RX_VK_BATCH");
        const bool v = e ? atoi(e) != 0 : radv;
        logf("vk: batched submits %s (RX_VK_BATCH%s)", v ? "on" : "off", !e && radv ? ", on with RADV" : "");
        return v;
    }();
    return on && batch_tl != VK_NULL_HANDLE;
}
// RX_VK_READBACK_STRICT: a readback of results with write-backs waits for the write-back's own value, not only the
// recordings' timeline. On RADV that timeline is signalled before the write-back at the end of the submission has landed,
// and a read in the gap took the light meter's sums from an earlier submission: OoT's auto-exposure jumped, the whole picture
// 8-15% brighter for ~16 frames (an RX 9070 XT in Kokiri: up to 99 pulses in 2 minutes with the CPU busy, 0 with the wait,
// at no measurable cost). On NVIDIA's driver the pulses were not seen and the wait cost ~18% (an RTX 5070 in Kokiri, pull
// request 6). So on by default with RADV only (for the meter's sizes, below); RX_VK_READBACK_STRICT=0 / 1: off / all on any driver.
// RX_VK_READBACK_STRICT=<hex size>[,<hex size>...] (any value but 0 and 1): only the ranges of exactly those sizes wait, the
// others as with 0. The light meter's are 1040 and c0 (stream R2: 0x1040 x3 and 0xc0 a frame, from the ring helper f_80357060);
// a stale meter is the pulse, the other rings (0x2000, 0x40) read a frame late gave a right picture (RX_VK_READBACK_LATE).
// Unset on RADV the default is that list, not all: 1040,c0 stopped the pulses as 1 did (stream R2), and under 1 nearly all the
// strict wait was on two 0x1b580 ranges of the slot scan f_80364080 (RX 9070 XT, Kokiri: 80.8 fps with 1040,c0, 69.1 with 1)
bool readback_strict_wanted(uint64_t size) {
    struct Strict { bool all = false; readback_late::Rules sizes; };
    static const Strict s = [] {
        bool radv = false;
        VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &dp;
        if (dev.physical) vkGetPhysicalDeviceProperties2(dev.physical, &p2), radv = dp.driverID == VK_DRIVER_ID_MESA_RADV;
        const char* e = getenv("RX_VK_READBACK_STRICT");
        Strict r;
        if (!e && radv) {
            r.sizes = readback_late::parse("1040,c0");
            logf("vk: readback waits for the write-back for the light meter's sizes 1040,c0 (RX_VK_READBACK_STRICT unset, RADV)");
        } else if (e && strcmp(e, "0") && strcmp(e, "1")) {
            r.sizes = readback_late::parse(e);
            r.sizes.newest = false;   // (sizes only)
            logf("vk: readback waits for the write-back for %d sizes (RX_VK_READBACK_STRICT=%s)", (int)r.sizes.sizes.size(), e);
        } else {
            r.all = e && atoi(e) != 0;
            logf("vk: readback waits for the write-back %s (RX_VK_READBACK_STRICT%s)", r.all ? "on" : "off", e ? "" : " unset");
        }
        return r;
    }();
    return s.all || readback_late::wanted(s.sizes, size, false);
}
// (TICK-060, RX_VK_LATE_DEFER) the highest timeline value a submit sent to the queue signals: a capture's late value at or below it
// is reached with nothing more submitted, so its wait can move to the queue (vk_memory.cpp take_capture)
std::atomic<uint64_t> tl_signal_sent{0};
// (w1, white flashes under load) RX_VK_STRICT_SLOW_MS (default 22, 0: off): while the presents run slower than that (the machine is
// loaded: other games, a busy CPU), the light meter's ranges wait for their write-back whatever RX_VK_READBACK_STRICT says. The
// recordings' timeline a read waits for is signalled by the heavy submission's FIRST recording; with the GPU or the replay late
// the meter's write-back (its last piece) lands after it and the CPU reads the stale or reset sums: the exposure pulses, the
// picture goes white for ~16 frames. At full speed the pulse is 1 in 10,000 frames and the wait costs ~10-18%, so it is not
// always on
std::atomic<double> present_ms_ema{0.0};
std::atomic<int64_t> present_last_ns{0};
bool readback_strict_slow(uint64_t size) {
    static const double limit = getenv("RX_VK_STRICT_SLOW_MS") ? atof(getenv("RX_VK_STRICT_SLOW_MS")) : 22.0;
    static const readback_late::Rules meter = readback_late::parse("1040,c0");
    return limit > 0 && present_ms_ema.load(std::memory_order_relaxed) > limit && readback_late::wanted(meter, size, false);
}
// (DECOUPLE3) the value of a present handed over to the order thread and not recorded yet (0: none): the recordings behind it signal
// below it (timeline_order::signal_at), so its own signal still rises (section 4.9: the load hang)
std::atomic<uint64_t> ot_held_present{0};
std::atomic<int64_t> st_signal_back{0};   // (signals that would have gone back on the timeline: must read 0)
void note_signal_sent(uint64_t v) {
    uint64_t cur = tl_signal_sent.load(std::memory_order_relaxed);
    if (v < cur && st_signal_back.fetch_add(1, std::memory_order_relaxed) < 8)
        logf("vk: a timeline signal %llu below one already sent (%llu): the timeline went back", (unsigned long long)v, (unsigned long long)cur);
    while (v > cur && !tl_signal_sent.compare_exchange_weak(cur, v, std::memory_order_release, std::memory_order_relaxed)) {}
}
int64_t st_lf_thread, st_lf_blocked, st_lf_held_cbs;   // (dev.present_mu: fixes applied by the fix thread, by a flush that waited)
double st_lf_blocked_ms;
std::atomic<int64_t> st_lf_wait_ns{0};   // (the frame trace's late_fix_ms: any thread's waits for a pending fix, the fix thread's not)
/// (TICK-060) The pending late fixes applied before anything goes to the queue: a wait for their value (sent already: no flush
/// needed, and none may be made here), then their copies. dev.present_mu held
void late_fix_flush_locked() {
    const uint64_t v = memory_late_fix_pending();
    if (!v) return;
    if (completed() < v) {
        const auto t0 = std::chrono::steady_clock::now();
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &timeline;
        wi.pValues = &v;
        for (int i = 0; i < 8 && vkWaitSemaphores(dev.device, &wi, 250000000ull) == VK_TIMEOUT; i++) {
            static int logged;
            if (logged++ < 8) logf("vk: a late fix's wait for write-back %llu timed out (done %llu)", (unsigned long long)v, (unsigned long long)completed());
        }
        const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        st_lf_blocked++, st_lf_blocked_ms += ns / 1e6;
        st_lf_wait_ns.fetch_add(ns, std::memory_order_relaxed);
    }
    memory_late_fix_apply(std::max(completed(), v));   // (v: past the timeouts, as the take's wait went on after 250 ms)
}
} // namespace
void vk_tl_note(const char* what, uint64_t a, uint64_t b) { tl_ev(what, a, b); }
uint64_t vk_timeline_signal_sent() { return tl_signal_sent.load(std::memory_order_acquire); }
uint64_t vk_timeline_held_present() { return ot_held_present.load(std::memory_order_acquire); }   // (DECOUPLE3: timeline_order.h)
void vk_timeline_wait_sent(uint64_t v) {
    if (!timeline || completed() >= v) return;
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    for (int i = 0; i < 8 && vkWaitSemaphores(dev.device, &wi, 250000000ull) == VK_TIMEOUT; i++) {}
    (void)completed();   // (RX_VK_POOL_MIRROR: its staged write-backs applied)
}
// (TICK-060) Before taking the queue's lock to send something: a pending late fix's value waited for here, outside the lock, so the
// flush under it does not wait there and hold up the threads that only hold their recordings back meanwhile (the Presentation
// Thread's submits; a poll of the main thread's waited 7.5 ms under it in the first try). A poll does not wait at all
thread_local bool tl_poll = false;
namespace {
bool order_thread_on();   // (PIPE2: RX_VK_ORDER_THREAD; FLASH1: the late fix's last resort is the order thread's alone)
int late_fix_watch_ms();   // (JOBS1: RX_VK_LATE_FIX_WATCH, below with the order thread's watch)
void late_fix_watch_note(const char* who, uint64_t lv, int64_t waited_ns);
}
bool late_fix_wait_unlocked() {
    WaitScope wait_scope(WS_LATE_FIX);   // (DECOUPLE: the stall watch's site)
    auto w0 = std::chrono::steady_clock::now();
    const auto watch0 = w0;   // (JOBS1: RX_VK_LATE_FIX_WATCH)
    uint64_t done0 = completed();
    for (uint64_t lv; (lv = memory_late_fix_pending()) && completed() < lv;) {
        if (tl_poll) return false;   // (a poll: what is held is not done anyway; the fix thread sends it)
        if (const int wm = late_fix_watch_ms()) {
            const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - watch0).count();
            if (ns >= (int64_t)wm * 1000000) late_fix_watch_note("a sender's wait", lv, ns);
        }
        // (DECOUPLE3, a last resort: the cause of the load hang is fixed in timeline_order.h) a fix whose value the timeline has not
        // reached is applied as it is, as late_fix_flush_locked does after its own 2 s, and said: a value nothing will reach
        // again (the timeline gone back) held every recording behind it for good. (FLASH1) Only with the order thread, and only once
        // the GPU has made no progress for 2 s (timeline_order::late_fix_gives_up): the laptop's 10 fps inline replay applied fixes
        // "as it is" 3-8 times a run while its GPU was still working towards them
        const uint64_t done_now = completed();
        if (done_now != done0) done0 = done_now, w0 = std::chrono::steady_clock::now();
        if (timeline_order::late_fix_gives_up(order_thread_on(), std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                     std::chrono::steady_clock::now() - w0).count(), 2000000000ll)) {
            static std::atomic<int> logged{0};
            if (logged++ < 8)
                logf("vk: a late fix's value %llu not reached, no GPU progress in 2 s (done %llu, the highest signal sent %llu): applied as it is",
                     (unsigned long long)lv, (unsigned long long)completed(), (unsigned long long)tl_signal_sent.load());
            memory_late_fix_apply(lv);
            break;
        }
        const auto t0 = std::chrono::steady_clock::now();
        vk_timeline_wait_sent(lv);
        st_lf_wait_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(),
                                std::memory_order_relaxed);
        memory_late_fix_apply(completed());   // (TICK-060m: at once, as the fix thread: whichever wakes first copies)
    }
    return true;
}
void queue_flush_locked() {   // (dev.present_mu held)
    late_fix_flush_locked();   // (TICK-060: before anything that may read a capture's late slots)
    if (pend.cbs.empty()) return;
    VkSemaphoreSubmitInfo sig[3]{{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO},
                                 {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    uint32_t n = 0;
    if (pend.any_signal) {
        sig[n].semaphore = timeline, sig[n].value = pend.signal, sig[n].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        n++;
    }
    if (pend.rec) {   // (the recordings' timeline too: wait_recorded waits on it, and held submits carried no signal of it)
        sig[n].semaphore = rec_timeline, sig[n].value = pend.rec, sig[n].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        n++;
    }
    sig[n].semaphore = batch_tl, sig[n].value = batch_next, sig[n].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    n++;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = (uint32_t)pend.cbs.size();
    si.pCommandBufferInfos = pend.cbs.data();
    si.signalSemaphoreInfoCount = n;
    si.pSignalSemaphoreInfos = sig;
    PROF(PROF_QSUBMIT);
    tl_ev("flush-submit", pend.cbs.size(), pend.signal, pend.rec);
    batch_sent_ns[batch_next & 63].store(tl_now(), std::memory_order_relaxed);
    const VkResult res = vkQueueSubmit2(dev.queue, 1, &si, VK_NULL_HANDLE);
    if (res == VK_SUCCESS && pend.any_signal) note_signal_sent(pend.signal);
    static int failures;
    if (res != VK_SUCCESS && failures++ < 8) logf("vk: batched submit %llu failed (%d)", (unsigned long long)batch_next, (int)res);
    if (res == VK_ERROR_DEVICE_LOST) device_lost();
    batch_flushed = batch_next;
    st_flushes++, st_batched_cbs += (int64_t)pend.cbs.size();
    st_reason[flush_reason]++;
    flush_reason = FR_OTHER;
    pend.cbs.clear(), pend.any_signal = false, pend.signal = 0, pend.rec = 0;
}
void queue_flush() {
    std::lock_guard lk(dev.present_mu);
    queue_flush_locked();
}
// (TICK-060, RX_VK_LATE_DEFER) The fix thread: waits for a pending late fix's value, then applies the fixes reached and sends
// the recordings held behind them, so the GPU has the new frame's work as soon as it is done with the old one (a held recording
// otherwise went out at the next submit that could not be held: a parallel segment's, or a present)
namespace {
std::mutex lf_mu;
std::condition_variable lf_cv;
uint64_t lf_want = 0;   // (lf_mu: the highest value a fix was noted for; 0: nothing to wait for)
void late_fix_main() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk late fix");
    for (;;) {
        uint64_t v;
        {
            std::unique_lock l(lf_mu);
            lf_cv.wait(l, [] { return lf_want != 0; });
            v = lf_want;
        }
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &timeline;
        wi.pValues = &v;
        tl_ev("fix-wait+", v);
        vkWaitSemaphores(dev.device, &wi, 250000000ull);   // (a flush elsewhere may have applied it meanwhile)
        tl_ev("fix-wait-", v);
        jt_mark(38, v);
        {   // (JOBS1, RX_VK_LATE_FIX_WATCH: the same value waited for since)
            static uint64_t watch_v = 0;
            static auto watch_t0 = std::chrono::steady_clock::now();
            if (v != watch_v) watch_v = v, watch_t0 = std::chrono::steady_clock::now();
            const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - watch_t0).count();
            if (late_fix_watch_ms() && ns >= (int64_t)late_fix_watch_ms() * 1000000 && completed() < v) late_fix_watch_note("the fix thread", v, ns);
        }
        // (TICK-060m) the copies as soon as the value is reached, before the queue's lock (another thread's submit may hold it):
        // the take's wait made them at once, and the game's CPU may write such a page again soon after the write-back (OoT's
        // exposure page). Every fix reached, whatever the others' values; late_fix_mu orders this with any other apply
        bool applied = false;
        if (memory_late_fix_pending()) memory_late_fix_apply(completed()), applied = !memory_late_fix_pending();
        {
            std::lock_guard lk(dev.present_mu);
            if (memory_late_fix_pending()) memory_late_fix_apply(completed()), applied |= !memory_late_fix_pending();
            if (applied) st_lf_thread++;
            if (!memory_late_fix_pending() && !pend.cbs.empty()) flush_reason = FR_VALUE, queue_flush_locked();
            static int64_t n;
            if (++n % 600 == 0) {
                logf("vk: late fixes (RX_VK_LATE_DEFER): %lld applied by the fix thread, %lld by a submit or wait that needed the queue "
                     "(%.2f ms each), %.1f command buffers held a fix", (long long)st_lf_thread, (long long)st_lf_blocked,
                     st_lf_blocked ? st_lf_blocked_ms / (double)st_lf_blocked : 0.0, (double)st_lf_held_cbs / 600.0);
                st_lf_thread = st_lf_blocked = st_lf_held_cbs = 0, st_lf_blocked_ms = 0;
            }
        }
        jt_mark(39, v);
        // (TICK-060m: idle only when nothing is pending. Every registration wakes with its value after it is pending, so lf_want is at
        // least every pending value; a fix registered while this pass applied (its value reached) was lost before: lf_want reset
        // under it, its held recordings left to the next submit or flush)
        std::lock_guard l(lf_mu);
        if (!memory_late_fix_pending()) lf_want = 0;
    }
}
} // namespace
void late_fix_wake(uint64_t v) {
    tl_ev("fix-pending", v);
    static std::once_flag started;
    std::call_once(started, [] { std::thread(late_fix_main).detach(); });
    {
        std::lock_guard l(lf_mu);
        lf_want = std::max(lf_want, v);
    }
    lf_cv.notify_one();
}
void device_wait_idle_locked() {   // (dev.present_mu held)
    queue_flush_locked();
    std::lock_guard pq(dev.present_queue_mu);
    vkDeviceWaitIdle(dev.device);
}
namespace {
void queue_flush_for(int why) {
    const int64_t f0 = std::chrono::steady_clock::now().time_since_epoch().count();
    if (!late_fix_wait_unlocked()) return;   // (TICK-060: a poll while a fix waits: nothing to send yet)
    const int64_t f1 = std::chrono::steady_clock::now().time_since_epoch().count();
    if (why == FR_WAIT) jt_mark(34, 0);   // (TICK-058: 34/35 a wait taking dev.present_mu)
    std::lock_guard lk(dev.present_mu);
    const int64_t f2 = std::chrono::steady_clock::now().time_since_epoch().count();
    if (why == FR_WAIT) jt_mark(35, 0);
    struct Acc { int64_t a, b, c; ~Acc() { rb_fl_ns[0] += b - a; rb_fl_ns[1] += c - b; rb_fl_ns[2] += std::chrono::steady_clock::now().time_since_epoch().count() - c; } } acc{f0, f1, f2};
    if (pend.cbs.empty()) return;
    flush_reason = why;
    queue_flush_locked();
}
// (RX_VK_BATCH_POLL_US=<us>: a progress poll sends held submits only once the oldest has waited that long; 0: always.
// Default 2000: the game polls many times a frame, and each poll that flushed was a whole command submission, the cost
// batching is there to avoid. RX 7800 XT, RADV, Kokiri: 525 -> 67 poll flushes per 120 presents, 38 -> 42.5 fps; issues
// 413, 528)
void queue_flush_poll() {
    static const int64_t us = getenv("RX_VK_BATCH_POLL_US") ? atoll(getenv("RX_VK_BATCH_POLL_US")) : 2000;
    std::lock_guard lk(dev.present_mu);
    if (pend.cbs.empty()) return;
    if (const uint64_t lv = memory_late_fix_pending(); lv && completed() < lv) return;   // (TICK-060: the fix thread sends them)
    if (us > 0 && std::chrono::steady_clock::now() - pend_since < std::chrono::microseconds(us)) return;
    flush_reason = FR_POLL;
    queue_flush_locked();
}
} // namespace
namespace {
// ---- (HANG2, RX_VK_WAIT_NET=0: off) the wait for a timeline value in slices, and the net under it ----
// The recordings the order thread runs behind a present it holds signal below that present (timeline_order::signal_at), while `pushed`
// and done_max rise to their own values; the present then signals its own value, and what lies between is signalled by the NEXT
// recording only. With none coming (a load whose last jobs ran behind a held present: the main PC, 28 Nov, MovieOperateThread in
// wait_value for 35 s, the order thread idle) the timeline stays below `pushed` for ever. A wait that is not served after a slice
// (250 ms) asks wait_net_catch (below, with the order thread): when the order thread is idle with nothing queued or held, no queue is
// stopped, the GPU has reached every signal sent, and the value asked is one recorded whole (done_max), the missing signal is sent
// from the CPU, once, and the wait goes on. Otherwise it waits as before
// (RX_VK_TEST_CAP_SIGNAL=<n>, a test, default 0: off) makes the defect on purpose: from the n-th present on, the recordings signals
// are not sent (as if the capped path had left them out and nothing came after), until the net catch-up has been sent or 10 s have
// passed; the log says when it began and when it ended. The game goes on only if the net works
std::atomic<int64_t> tc_began_ns{0};
std::atomic<bool> tc_active{false}, tc_done{false};
int64_t test_cap_n() {
    static const int64_t n = getenv("RX_VK_TEST_CAP_SIGNAL") ? std::max<int64_t>(0, atoll(getenv("RX_VK_TEST_CAP_SIGNAL"))) : 0;
    return n;
}
void test_cap_present() {
    const int64_t n = test_cap_n();
    if (!n || tc_done.load(std::memory_order_relaxed) || tc_active.load(std::memory_order_relaxed) || presents_now < n) return;
    tc_began_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    tc_active.store(true, std::memory_order_release);
    logf("vk: RX_VK_TEST_CAP_SIGNAL: from present %lld on the recordings timeline signals are left out (the defect, on purpose), until the net sends one or 10 s", (long long)presents_now);
}
bool test_cap_suppress() {
    if (!test_cap_n() || !tc_active.load(std::memory_order_acquire)) return false;
    if (std::chrono::steady_clock::now().time_since_epoch().count() - tc_began_ns.load(std::memory_order_relaxed) > 10000000000ll) {
        tc_active.store(false), tc_done.store(true);
        logf("vk: RX_VK_TEST_CAP_SIGNAL: 10 s passed without the net: the signals go on again (the net did NOT catch it)");
        return false;
    }
    return true;
}
bool wait_net_on() {
    static const bool v = !getenv("RX_VK_WAIT_NET") || atoi(getenv("RX_VK_WAIT_NET")) != 0;
    return v;
}
struct WaitNetSlot {
    std::atomic<uint64_t> v{0};
    std::atomic<int64_t> since{0};
    std::atomic<uint32_t> tid{0};
    std::atomic<const char*> who{nullptr};
};
constexpr int kWaitNetSlots = 16;
WaitNetSlot wn_slots[kWaitNetSlots];
std::atomic<int64_t> st_net_slices{0}, st_net_catches{0};
bool wait_net_catch(uint64_t v, const char* who);   // (with the order thread, below)
void wait_value(uint64_t v, const char* who = "wait_value") {
    WaitScope wait_scope(WS_VALUE);
    queue_flush_for(FR_VALUE);
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    int slot = -1;   // (the watch lists the waiters, with the net on or off)
    for (int i = 0; i < kWaitNetSlots && slot < 0; i++) {
        uint64_t zero = 0;
        if (wn_slots[i].v.compare_exchange_strong(zero, v ? v : 1, std::memory_order_acq_rel)) slot = i;
    }
    if (slot >= 0) {
        wn_slots[slot].since.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        wn_slots[slot].tid.store((uint32_t)GetCurrentThreadId(), std::memory_order_relaxed);
        wn_slots[slot].who.store(who, std::memory_order_release);
    }
    if (!wait_net_on()) {
        vkWaitSemaphores(dev.device, &wi, UINT64_MAX);
    } else {
        for (;;) {
            const VkResult res = vkWaitSemaphores(dev.device, &wi, 250000000ull);
            if (res != VK_TIMEOUT) break;
            st_net_slices.fetch_add(1, std::memory_order_relaxed);
            wait_net_catch(v, who);
        }
    }
    if (slot >= 0) wn_slots[slot].v.store(0, std::memory_order_release);
    (void)completed();   // (RX_VK_POOL_MIRROR: its staged write-backs applied)
}
bool wait_recorded_own(uint64_t f, uint64_t timeout_ns, int* ok);
/// (ported from Erfboom, Hookshot #2458; RX_VK_REC_WAIT=0 turns it off) A wait for a value that is a recording's own (the burst value
/// a write-back stamped its pages with) waits on the recordings' timeline, where that recording signalled, instead of on `timeline`:
/// while an older queue submission is stopped at an event wait `timeline` does not reach the value, and the wait ran out its whole
/// bound (a capture's 250 ms, a stall of the thread that waited). The same bound, the same pages; only a value that is the
/// recording's own takes it, so the wait ends when its work is done and not when the first piece of a split submission was
bool rec_wait_on() {
    static const bool v = !getenv("RX_VK_REC_WAIT") || atoi(getenv("RX_VK_REC_WAIT")) != 0;
    return v;
}
/// (longshot #670) A timeline wait that came back VK_ERROR_DEVICE_LOST, said as a lost device (8 times at most): some drivers mark the
/// device lost, signal every timeline waited on and leave the counter unwritten, so completed() read 0 and the log showed a wait that
/// "timed out (done 0)" where the GPU was gone. Only the line: the next submit or the GPU hang watch ends the game, as before
void wait_lost(const char* what, uint64_t v) {
    static std::atomic<int> logged{0};
    if (logged++ >= 8) return;
    logf("vk: %s %llu came back VK_ERROR_DEVICE_LOST: the GPU device is lost", what, (unsigned long long)v);
}
} // namespace
uint64_t vk_timeline_completed() { return timeline ? completed() : 0; }
uint64_t vk_timeline_reached() {
    uint64_t v = 0;
    if (timeline) vkGetSemaphoreCounterValue(dev.device, timeline, &v);
    return v;
}
int64_t vk_value_submitted_ns(uint64_t v);
// (ported from Hookshot 54530a0d) the wait's bound: the capture's late pages name their own (its cap follows the GPU, with
// RX_VK_CAPTURE_WAIT_ADAPT=0 the 250 ms of vk_timeline_wait, as before)
bool vk_timeline_wait_for(uint64_t v, uint32_t timeout_ms) {
    if (!timeline || completed() >= v) return true;
    if (rec_wait_on()) {   // (Erfboom, #2458: see rec_wait_on)
        int ok = 0;
        if (wait_recorded_own(v, (uint64_t)timeout_ms * 1000000ull, &ok)) {
            if (!ok) {
                static std::atomic<int> logged{0};
                if (logged++ < 8)
                    logf("vk: a capture's wait for write-back %llu timed out on its recording (done %llu)", (unsigned long long)v,
                         (unsigned long long)completed());
            }
            return ok != 0;
        }
    }
    queue_flush_for(FR_VALUE);
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    const uint64_t done0 = completed();
    const int64_t t0 = std::chrono::steady_clock::now().time_since_epoch().count(), sub = vk_value_submitted_ns(v);
    const VkResult wres = vkWaitSemaphores(dev.device, &wi, (uint64_t)timeout_ms * 1000000ull);
    if (wres == VK_TIMEOUT) {
        static std::atomic<int> logged{0};
        if (logged++ < 8) logf("vk: a capture's wait for write-back %llu timed out (done %llu)", (unsigned long long)v, (unsigned long long)completed());
    }
    const bool lost = wres == VK_ERROR_DEVICE_LOST;
    if (lost) wait_lost("a capture's wait for write-back", v);
    (void)completed();   // (RX_VK_POOL_MIRROR: its staged write-backs applied)
    {   // (TICK-010) what the capture waits for: how long, how far ahead of the GPU, and how long the GPU had it by then
        static std::mutex mu;
        static int64_t n, unsub, wait_ns, max_ns, gpu_had_ns, ahead, n_traced;
        static const bool trace = getenv("RX_VK_CAPWAIT_TRACE") != nullptr;   // (TICK-010 diagnostic: each wait, 400 of them after 3000)
        const int64_t t1 = std::chrono::steady_clock::now().time_since_epoch().count();
        const uint64_t q = q_values.load();
        std::lock_guard lk(mu);
        n++, wait_ns += t1 - t0, max_ns = std::max(max_ns, t1 - t0), ahead += (int64_t)(v - done0);
        if (trace && n > 3000 && n_traced < 400)
            n_traced++, logf("vk: capture wait for %llu: done %llu, handed out %llu; %.2f ms, submitted %.2f ms before it",
                             (unsigned long long)v, (unsigned long long)done0, (unsigned long long)q, (t1 - t0) / 1e6,
                             sub ? (t0 - sub) / 1e6 : -1.0);
        if (sub) gpu_had_ns += t1 - sub; else unsub++;
        if (n % 600 == 0) {
            logf("vk: capture waits: %lld, %.2f ms each (max %.2f), %.1f values ahead of the GPU, %lld not yet submitted, the GPU "
                 "had the value %.2f ms when it came; v - handed out now %lld", (long long)n, wait_ns / 600 / 1e6, max_ns / 1e6,
                 ahead / 600.0, (long long)unsub, gpu_had_ns / std::max<int64_t>(1, 600 - unsub) / 1e6, (long long)(v - q));
            unsub = wait_ns = max_ns = gpu_had_ns = ahead = 0;
        }
    }
    return wres == VK_SUCCESS;
}
void vk_timeline_wait(uint64_t v) {   // (at most 250 ms: a submission held back behind the caller's thread goes on without it)
    (void)vk_timeline_wait_for(v, 250);
}
namespace {

int64_t st_wait_ns;   // (time the replay waited for a recording slot: the GPU behind)

// GPU time: a timestamp at the start and the end of each recording's command buffer, read when its slot comes
// round again (the work done by then)
VkQueryPool ts_pool = VK_NULL_HANDLE;
bool ts_pending[kRecordings], ts_up_pending[kRecordings];
int64_t st_gpu_ns, st_gpu_max_ns;
// (TICK-053) the upload command buffer's time too, and the gaps on the queue between one recording's command buffers and the
// next's (the GPU idle, or held in something of the driver's: a semaphore, paging): absolute timestamps, 4 a slot (the
// upload's start and end, the recording's). The frame trace has them as gpu_up_ms and gpu_gap_ms
int64_t st_gpu_up_ns, st_gpu_gap_ns, st_gpu_gap_max_ns;
uint64_t ts_last_end;   // (the last collected command buffer's end, GPU ticks)
// (TICK-053) the recordings' starts and ends by submission order, and the blits' places among them (blit_ts_mark at each
// present's submit): ts_last_end_seen gives, for the oldest blit not yet matched, the last recording end before it and the
// first start after it
struct TsRec { uint64_t seq, start, end, value = 0; };
std::mutex ts_mu;
std::deque<TsRec> ts_recs;
// (stream R2, RX_VK_TL) each collected recording's timestamps in GPU ticks (the upload's start and end, the command buffer's), with its
// number on the recordings' timeline: tl_gpu_dump puts them on the host clock beside the timeline's events
struct TlGpuRec { uint64_t recseq, value, us, ue, cs, ce; };
std::deque<TlGpuRec> tl_gpu_recs;   // (ts_mu)
uint64_t ts_recseq[kRecordings];    // (the recordings' timeline value each slot's last submit signals)
uint64_t tl_rec_lo = 0, tl_rec_hi = 0;
// (TICK-057) the GPU's busy tail before each late-page wait ended: the timeline value the capture waited for (gpu_tail_note_late),
// and once its recordings are collected, the GPU time it ran without a gap up to that value's end. GPU work cut inside that tail
// shortens the wait (the frame on PC 3050 is serial: the CPU waits there); work cut before a gap does not. Logged every 120
// presents with the 'GPU time' line; with RX_VK_PASS_TIMING its spans by label (gprof_tail)
uint64_t ts_sig[kRecordings];   // (the value each slot's submission signals)
std::deque<uint64_t> late_values;
int64_t st_tail_ns, st_tail_n, st_tail_recs;
void gpu_tail_compute(uint64_t v, double period) {   // (ts_mu held)
    std::vector<TsRec> s(ts_recs.begin(), ts_recs.end());
    std::sort(s.begin(), s.end(), [](const TsRec& a, const TsRec& b) { return a.start < b.start; });
    int at = -1;
    uint64_t end = 0;
    for (int i = 0; i < (int)s.size(); i++)
        if (s[i].value == v && s[i].end >= end) end = s[i].end, at = i;
    if (at < 0) return;
    const uint64_t thr = (uint64_t)(20000.0 / std::max(period, 1e-3));   // (a gap of 20 us or more: the GPU waited for the CPU)
    uint64_t lo = s[at].start;
    int n = 1;
    for (int j = at - 1; j >= 0; j--) {
        if (s[j].end + thr < lo) break;
        lo = std::min(lo, s[j].start), n++;
    }
    if (end <= lo) return;
    st_tail_ns += (int64_t)((end - lo) * period), st_tail_n++, st_tail_recs += n;
    if (gprof_on()) gprof_tail(lo, end);
}
// ---- (stream ORDER3, RX_VK_FEED_LOG=1) why the GPU sat idle between recordings: the host's times for each recording (ready: recorded
// and its place in the queue's order reached; sent: the vkQueueSubmit2 that carries it, a held recording's the flush's) against the GPU's
// own timestamps, calibrated to the host clock; feed_stats.h splits each gap. Logged every 600 presents. (Stream REPLAY2: the time the replay
// was not ready is split again by what the submitting thread was doing, from the game's call to submit_q on: the capture, the submission's
// setup, a command buffer recorded whole, the dry pass, the pre-sync, the segments' setup, its own segment, its wait for the segments; the
// time before that call is the game's.) Logging only ----
bool feed_on() {
    static const bool v = getenv("RX_VK_FEED_LOG") && atoi(getenv("RX_VK_FEED_LOG")) != 0 && dev.calibrated_ts;
    return v;
}
int64_t ts_ready_ns[kRecordings], ts_sent_ns[kRecordings];
uint64_t ts_batch_of[kRecordings];            // (a held recording's batch number, 0: sent by its own submit)
int ts_kind[kRecordings];
std::vector<mkwvk::feed::Rec> feed_recs;      // (ts_mu)
std::mutex feed_pass_mu;
std::vector<mkwvk::feed::Span> feed_spans;    // (feed_pass_mu: the replay's passes, run_submit with replay_mu held, in order)
std::vector<mkwvk::feed::Mark> feed_marks;    // (feed_pass_mu: what the replay thread did inside the passes, stream REPLAY2)
thread_local bool feed_in_pass = false;       // (this thread holds the replay lock in a run_submit pass)
thread_local int feed_phase_now = 0;
std::atomic<int64_t> feed_lockwait_ns{0}, feed_lockwait_n{0};   // (submit_q's wait for sync_order_mu)
std::atomic<int64_t> feed_hand_ns{0};         // (the entry of the run_submit in progress: when the game's submission reached the replay)
int64_t ts_hand_ns[kRecordings];
/// The replay thread starts doing `id` (a mkwvk::feed::Phase), until its next mark. Logging only, in a pass only
void feed_set(int id) {
    if (!feed_in_pass) return;
    feed_phase_now = id;
    const int64_t t = tl_now();
    std::lock_guard l(feed_pass_mu);
    feed_marks.push_back({(double)t, id});
}
/// feed_set for a scope: the phase before it comes back at its end
struct FeedPhase {
    int prev = -1;
    explicit FeedPhase(int id) {
        if (!feed_in_pass) return;
        prev = feed_phase_now;
        feed_set(id);
    }
    ~FeedPhase() { if (prev >= 0) feed_set(prev); }
    FeedPhase(const FeedPhase&) = delete;
    FeedPhase& operator=(const FeedPhase&) = delete;
};
/// run_submit's pass with the replay lock held, for the split of "not ready" (the replay in a pass, or not); enter: its entry, before
/// the lock (when the game handed the submission over)
struct FeedPass {
    int64_t t0 = 0;
    explicit FeedPass(int64_t enter) {
        if (!feed_on() || feed_in_pass) return;   // (a pass of submit_q has begun: run_submit is inside it)
        t0 = tl_now();
        feed_in_pass = true;
        feed_hand_ns.store(enter, std::memory_order_relaxed);
        feed_set(mkwvk::feed::kSetup);
    }
    ~FeedPass() {
        if (!t0) return;
        feed_set(mkwvk::feed::kOut);
        feed_in_pass = false;
        std::lock_guard l(feed_pass_mu);
        feed_spans.push_back({(double)t0, (double)tl_now()});
        if (feed_spans.size() > 12000) feed_spans.erase(feed_spans.begin(), feed_spans.begin() + 4000);
        if (feed_marks.size() > 60000) feed_marks.erase(feed_marks.begin(), feed_marks.begin() + 20000);
    }
};
mkwvk::feed::Totals feed_acc;
int64_t feed_acc_frames = 0;
void feed_note_ready(int slot, int kind, int64_t t = 0) {
    if (!feed_on()) return;
    ts_ready_ns[slot] = t ? t : tl_now(), ts_sent_ns[slot] = 0, ts_batch_of[slot] = 0, ts_kind[slot] = kind;
    ts_hand_ns[slot] = feed_hand_ns.load(std::memory_order_relaxed);   // (stream REPLAY2)
}
void feed_note_sent(int slot) {
    if (!feed_on()) return;
    ts_sent_ns[slot] = tl_now();
}
/// GPU ticks on the host's steady clock (ns): one calibration of the device and host clocks, refreshed every 50 ms
double feed_host_ns(uint64_t ticks) {
    static PFN_vkGetCalibratedTimestampsEXT get = (PFN_vkGetCalibratedTimestampsEXT)vkGetDeviceProcAddr(dev.device, "vkGetCalibratedTimestampsEXT");
    static double host_at_stamp = 0;
    static uint64_t stamp0 = 0;
    static int64_t at = 0;
    const int64_t now = tl_now();
    if (get && (!at || now - at > 50000000)) {
        VkCalibratedTimestampInfoEXT info[2]{{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, nullptr, VK_TIME_DOMAIN_DEVICE_EXT},
                                             {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, nullptr, tl_host_time_domain()}};
        uint64_t stamp[2] = {0, 0}, dev_dev = 0;
        LARGE_INTEGER freq, qpc;
        QueryPerformanceFrequency(&freq);
        const int64_t s0 = tl_now();
        if (get(dev.device, 2, info, stamp, &dev_dev) == VK_SUCCESS) {
            QueryPerformanceCounter(&qpc);
            const int64_t s1 = tl_now();
            const double qpc_ns_now = (double)qpc.QuadPart * 1e9 / (double)freq.QuadPart, stamp_ns = (double)stamp[1] * 1e9 / (double)freq.QuadPart;
            host_at_stamp = (double)(s0 + s1) * 0.5 - (qpc_ns_now - stamp_ns), stamp0 = stamp[0], at = now;
        }
    }
    return host_at_stamp + ((double)ticks - (double)stamp0) * (double)dev.props.limits.timestampPeriod;
}
std::deque<uint64_t> ts_blit_seqs;   // (the submission count at each blit)
uint64_t ts_seq_submitted, ts_seq_collected;
void gpu_time_collect(Recording& r) {
    if (!ts_pool || !ts_pending[r.slot]) return;
    ts_pending[r.slot] = false;
    const bool up = ts_up_pending[r.slot];
    ts_up_pending[r.slot] = false;
    uint64_t t[4] = {0, 0, 0, 0};
    if (vkGetQueryPoolResults(dev.device, ts_pool, 4 * r.slot + 2, 2, sizeof t[0] * 2, t + 2, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    if (up && vkGetQueryPoolResults(dev.device, ts_pool, 4 * r.slot, 2, sizeof t[0] * 2, t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        t[0] = t[1] = 0;
    if (t[3] <= t[2]) return;
    const double period = (double)dev.props.limits.timestampPeriod;
    const int64_t ns = (int64_t)((t[3] - t[2]) * period);
    st_gpu_ns += ns;
    st_gpu_max_ns = std::max(st_gpu_max_ns, ns);
    if (t[1] > t[0]) st_gpu_up_ns += (int64_t)((t[1] - t[0]) * period);
    const uint64_t start = t[0] && t[0] < t[2] ? t[0] : t[2], end = std::max(t[1], t[3]);
    if (ts_last_end && start > ts_last_end && (start - ts_last_end) * period < 2e9) {   // (in order on the one queue; a gap)
        const int64_t gap = (int64_t)((start - ts_last_end) * period);
        st_gpu_gap_ns += gap;
        st_gpu_gap_max_ns = std::max(st_gpu_gap_max_ns, gap);
    }
    if (end > ts_last_end) ts_last_end = end;
    std::lock_guard lk(ts_mu);
    if (dev.calibrated_ts) {   // (RX_VK_TL: the recording's own times, for the timeline's GPU side)
        tl_gpu_recs.push_back({ts_recseq[r.slot], ts_sig[r.slot], up && t[1] > t[0] ? t[0] : 0, up && t[1] > t[0] ? t[1] : 0, t[2], t[3]});
        while (tl_gpu_recs.size() > 512) tl_gpu_recs.pop_front();
    }
    if (feed_on() && ts_ready_ns[r.slot]) {   // (stream ORDER3)
        mkwvk::feed::Rec f;
        f.ready = (double)ts_ready_ns[r.slot];
        f.sent = ts_batch_of[r.slot] ? (double)batch_sent_ns[ts_batch_of[r.slot] & 63].load(std::memory_order_relaxed) : (double)ts_sent_ns[r.slot];
        f.start = feed_host_ns(start), f.end = feed_host_ns(end), f.kind = ts_kind[r.slot], f.handed = (double)ts_hand_ns[r.slot];
        feed_recs.push_back(f);
        ts_ready_ns[r.slot] = 0;
        if (feed_recs.size() > 20000) feed_recs.erase(feed_recs.begin(), feed_recs.begin() + 10000);
    }
    ts_recs.push_back({++ts_seq_collected, start, end, ts_sig[r.slot]});
    while (ts_recs.size() > 256) ts_recs.pop_front();
    while (!late_values.empty() && late_values.front() < ts_sig[r.slot]) {   // (its recordings collected: the tail before it)
        gpu_tail_compute(late_values.front(), period);
        late_values.pop_front();
    }
}
} // namespace
void gpu_tail_note_late(uint64_t v) {
    std::lock_guard lk(ts_mu);
    if (!late_values.empty() && late_values.back() >= v) return;
    late_values.push_back(v);
    while (late_values.size() > 64) late_values.pop_front();
}
namespace {
void blit_ts_mark() {
    std::lock_guard lk(ts_mu);
    ts_blit_seqs.push_back(ts_seq_submitted);
    while (ts_blit_seqs.size() > 8) ts_blit_seqs.pop_front();
}
uint64_t ts_last_end_seen(uint64_t* after_start) {
    std::lock_guard lk(ts_mu);
    *after_start = 0;
    if (ts_blit_seqs.empty()) return 0;
    const uint64_t at = ts_blit_seqs.front();
    ts_blit_seqs.pop_front();
    uint64_t before = 0;
    for (const TsRec& r : ts_recs) {
        if (r.seq <= at) before = std::max(before, r.end);
        else if (!*after_start) *after_start = r.start;
    }
    return before;
}
// ---- (stream R2, RX_VK_TL_PROBE=1, with RX_VK_TL / RX_VK_TL_S) is the GPU's late start of a piece the queue's or the piece's? Before each
// recording's queue submit (and, with RX_VK_PRESENT_QUEUE=1, right after it on the presents' own compute queue) a one-timestamp command
// buffer is submitted; where each one's timestamp falls against the piece's own start says whether a new submit reaches the GPU at once
// while the piece waits (the piece's own content or dependencies) or not (the queue, the driver or the OS). Logging only ----
constexpr uint32_t kProbes = 512;
struct ProbeRec { uint64_t seq; uint32_t slot; int kind; int64_t host_ns; };   // (kind: 0 the replay's queue, 1 the presents' queue, 2 a second queue of the replay's family, 3 the replay's queue from the monitor thread)
struct {
    bool tried = false, ok = false;
    VkQueryPool qp = VK_NULL_HANDLE;
    VkCommandPool pool[4] = {};
    VkCommandBuffer cb[4][kProbes];
    std::mutex mu;   // (probe.n, recs and the buffers of kind 3, which the monitor thread submits)
    int job_every = 32;   // (RX_VK_PROBE_JOB_EVERY: monitor iterations of 0.2 ms between jobs)
    int job_fills = 0;                // (RX_VK_PROBE_JOB=<n>: a synthetic job of n fills of a 256 MB buffer, ~0.4 ms each, every 6.4 ms)
    VkBuffer job_buf = VK_NULL_HANDLE;
    VmaAllocation job_alloc = nullptr;
    VkCommandBuffer job_cb[64];
    int64_t job_host[64];
    uint32_t job_n = 0;
    uint32_t n = 0;
    std::deque<ProbeRec> recs;
} probe;
bool probe_wanted() {
    static const bool v = getenv("RX_VK_TL_PROBE") && atoi(getenv("RX_VK_TL_PROBE")) != 0;
    return v && dev.calibrated_ts;
}
void probe_init() {
    probe.tried = true;
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = 4 * kProbes + 128;
    if (vkCreateQueryPool(dev.device, &qi, nullptr, &probe.qp) != VK_SUCCESS) return;
    for (int k = 0; k < 4; k++) {
        if ((k == 1 && !dev.present_queue) || (k == 2 && !dev.probe_queue)) continue;
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        ci.queueFamilyIndex = k == 1 ? dev.present_family : dev.queue_family;
        if (vkCreateCommandPool(dev.device, &ci, nullptr, &probe.pool[k]) != VK_SUCCESS) return;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = probe.pool[k];
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = kProbes;
        if (vkAllocateCommandBuffers(dev.device, &ai, probe.cb[k]) != VK_SUCCESS) return;
        for (uint32_t i = 0; i < kProbes; i++) {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            vkBeginCommandBuffer(probe.cb[k][i], &bi);
            vkCmdWriteTimestamp2(probe.cb[k][i], VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, probe.qp, k * kProbes + i);
            vkEndCommandBuffer(probe.cb[k][i]);
        }
    }
    if (getenv("RX_VK_PROBE_JOB")) {
        probe.job_fills = std::max(1, atoi(getenv("RX_VK_PROBE_JOB")));
        if (getenv("RX_VK_PROBE_JOB_EVERY")) probe.job_every = std::max(1, atoi(getenv("RX_VK_PROBE_JOB_EVERY")));
        if (!create_device_buffer(256ull << 20, VK_BUFFER_USAGE_TRANSFER_DST_BIT, probe.job_buf, probe.job_alloc)) probe.job_fills = 0;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = probe.pool[0];
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 64;
        if (probe.job_fills && vkAllocateCommandBuffers(dev.device, &ai, probe.job_cb) != VK_SUCCESS) probe.job_fills = 0;
        for (uint32_t i = 0; probe.job_fills && i < 64; i++) {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            vkBeginCommandBuffer(probe.job_cb[i], &bi);
            vkCmdWriteTimestamp2(probe.job_cb[i], VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, probe.qp, 4 * kProbes + 2 * i);
            for (int k = 0; k < probe.job_fills; k++) vkCmdFillBuffer(probe.job_cb[i], probe.job_buf, 0, VK_WHOLE_SIZE, 0x01010101u * (k + 1));
            vkCmdWriteTimestamp2(probe.job_cb[i], VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, probe.qp, 4 * kProbes + 2 * i + 1);
            vkEndCommandBuffer(probe.job_cb[i]);
        }
    }
    probe.ok = true;
}
/// one probe on the replay's queue (dev.present_mu held) or on the presents' queue; seq: the recording it belongs to
void probe_monitor_start();
void probe_job_submit();
void probe_submit(uint64_t seq, int kind) {
    if (!tl_active.load(std::memory_order_relaxed) || !probe_wanted()) return;
    if (!probe.tried) probe_init();
    if (kind == 0) {
        static const bool mon = getenv("RX_VK_TL_PROBE") && atoi(getenv("RX_VK_TL_PROBE")) >= 3;
        if (mon) probe_monitor_start();
    }
    if (!probe.ok || (kind == 1 && !dev.present_queue) || (kind == 2 && !dev.probe_queue)) return;
    std::lock_guard pl(probe.mu);
    const uint32_t slot = probe.n++ % kProbes;
    vkResetQueryPool(dev.device, probe.qp, kind * kProbes + slot, 1);
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = probe.cb[kind][slot];
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    probe.recs.push_back({seq, slot, kind, tl_now()});
    while (probe.recs.size() > 8 * kProbes) probe.recs.pop_front();
    if (kind == 1) {
        std::lock_guard pq(dev.present_queue_mu);
        vkQueueSubmit2(dev.present_queue, 1, &si, VK_NULL_HANDLE);
    } else {
        vkQueueSubmit2(kind == 2 ? dev.probe_queue : dev.queue, 1, &si, VK_NULL_HANDLE);
    }
}
/// RX_VK_TL_PROBE=3: a probe on the replay's queue every ~0.2 ms while the window is open, whatever the replay is doing: where in the frame
/// does a new submit wait, and until when
void probe_job_submit() {   // (dev.present_mu held by the monitor)
    std::lock_guard pl(probe.mu);
    const uint32_t i = probe.job_n++ % 64;
    vkResetQueryPool(dev.device, probe.qp, 4 * kProbes + 2 * i, 2);
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = probe.job_cb[i];
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    probe.job_host[i] = tl_now();
    tl_ev("job-sub", i);
    const VkQueue replay_queue = dev.queue;   // (a probe, not a replay submit: nothing held for a late fix is involved)
    vkQueueSubmit2(replay_queue, 1, &si, VK_NULL_HANDLE);
}
void probe_monitor_start() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            SetThreadDescription(GetCurrentThread(), L"mkw_vk probe monitor");
            for (uint64_t n = 1;; n++) {
                if (!tl_active.load(std::memory_order_relaxed)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    continue;
                }
                {
                    std::unique_lock lk(dev.present_mu, std::try_to_lock);
                    if (lk.owns_lock()) {
                        tl_ev("probe-sub", n);
                        probe_submit(n | (1ull << 40), 3);
                        if (probe.job_fills && n % (uint64_t)probe.job_every == 0) probe_job_submit();
                    }
                }
                const int64_t until = tl_now() + 200000;
                while (tl_now() < until) std::this_thread::yield();
            }
        }).detach();
    });
}
/// the probes' times on the host clock, as timeline lines (tl_gpu_dump's own mapping: host_ms)
template <class F> void probe_dump(F host_ms, uint64_t lo, uint64_t hi) {
    if (!probe.ok) return;
    std::lock_guard pl(probe.mu);
    for (uint32_t i = 0; probe.job_fills && i < 64; i++) {
        uint64_t t[2] = {0, 0};
        if (vkGetQueryPoolResults(dev.device, probe.qp, 4 * kProbes + 2 * i, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || !t[0] || !t[1]) continue;
        logf("vk: tl %9.3f GPU                    %-14s %#llx %#llx %#llx", host_ms(t[0]), "gpu-job+", (unsigned long long)i, 0ull, 0ull);
        logf("vk: tl %9.3f GPU                    %-14s %#llx %#llx %#llx", host_ms(t[1]), "gpu-job-", (unsigned long long)i, 0ull, 0ull);
    }
    for (const ProbeRec& p : probe.recs) {
        if (p.kind != 3 && (p.seq + 8 < lo || p.seq > hi)) continue;
        uint64_t t = 0;
        if (vkGetQueryPoolResults(dev.device, probe.qp, p.kind * kProbes + p.slot, 1, sizeof t, &t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || !t) continue;
        logf("vk: tl %9.3f GPU                    %-14s %#llx %#llx %#llx", host_ms(t), p.kind == 1 ? "gpu-probe2" : p.kind == 2 ? "gpu-probe3" : p.kind == 3 ? "gpu-probe4" : "gpu-probe1", (unsigned long long)p.seq,
             (unsigned long long)p.slot, 0ull);
    }
}

void gpu_time_begin(Recording& r) {
    if (!ts_pool) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 4 * kRecordings;
        if (vkCreateQueryPool(dev.device, &qi, nullptr, &ts_pool) != VK_SUCCESS) ts_pool = VK_NULL_HANDLE;
        if (!ts_pool) return;
    }
    ts_sig[r.slot] = r.value;   // (TICK-057: a segment's, which signals nothing; submit_recording sets the value signalled)
    vkCmdResetQueryPool(r.upload, ts_pool, 4 * r.slot, 2);   // (each command buffer resets its own: the upload one is not always sent)
    vkCmdWriteTimestamp2(r.upload, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, ts_pool, 4 * r.slot);
    vkCmdResetQueryPool(r.cmd, ts_pool, 4 * r.slot + 2, 2);
    vkCmdWriteTimestamp2(r.cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, ts_pool, 4 * r.slot + 2);
}
void tl_gpu_open() { tl_rec_lo = rec_seq; }
void tl_gpu_close() { tl_rec_hi = rec_seq; }
/// (stream R2, RX_VK_TL) the GPU's own side of the window, ~11 presents after it closed (a recording's times are read when its slot comes
/// round): per recording of the window, its upload's and its command buffer's start and end on the host's clock (the same as the timeline's
/// events), as "gpu-up" / "gpu-cmd" lines of the form tlshow.py reads (what, recording number, value, duration in us)
void tl_gpu_dump(int64_t t0_ns) {
    static PFN_vkGetCalibratedTimestampsEXT get = (PFN_vkGetCalibratedTimestampsEXT)vkGetDeviceProcAddr(dev.device, "vkGetCalibratedTimestampsEXT");
    if (!dev.calibrated_ts || !get) return;
    VkCalibratedTimestampInfoEXT info[2]{{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, nullptr, VK_TIME_DOMAIN_DEVICE_EXT},
                                         {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, nullptr, tl_host_time_domain()}};   // (QPC; Linux: CLOCK_MONOTONIC, vk_tl_clock.h)
    uint64_t stamp[2] = {0, 0}, dev_dev = 0;
    LARGE_INTEGER freq, qpc;
    QueryPerformanceFrequency(&freq);
    const int64_t steady0 = tl_now();
    if (get(dev.device, 2, info, stamp, &dev_dev) != VK_SUCCESS) return;
    QueryPerformanceCounter(&qpc);
    const int64_t steady1 = tl_now();
    // (the host stamp was taken inside the call: its steady-clock time is between the two reads, taken as their middle)
    const double qpc_ns_now = (double)qpc.QuadPart * 1e9 / (double)freq.QuadPart, stamp_ns = (double)stamp[1] * 1e9 / (double)freq.QuadPart;
    const double host_at_stamp = (double)(steady0 + steady1) * 0.5 - (qpc_ns_now - stamp_ns);
    const double period = (double)dev.props.limits.timestampPeriod;
    auto host_ms = [&](uint64_t ticks) { return (host_at_stamp + ((double)ticks - (double)stamp[0]) * period - (double)t0_ns) / 1e6; };
    std::vector<TlGpuRec> v;
    {
        std::lock_guard lk(ts_mu);
        for (const TlGpuRec& g : tl_gpu_recs)
            if (g.recseq + 8 >= tl_rec_lo && g.recseq <= tl_rec_hi) v.push_back(g);
    }
    logf("vk: tl gpu begin (%zu recordings %llu..%llu)", v.size(), (unsigned long long)tl_rec_lo, (unsigned long long)tl_rec_hi);
    for (const TlGpuRec& g : v) {
        if (g.ue > g.us && g.us) {
            logf("vk: tl %9.3f GPU                    gpu-up+        %#llx %#llx %#llx", host_ms(g.us), (unsigned long long)g.recseq, (unsigned long long)g.value, 0ull);
            logf("vk: tl %9.3f GPU                    gpu-up-        %#llx %#llx %#llx", host_ms(g.ue), (unsigned long long)g.recseq, (unsigned long long)g.value,
                 (unsigned long long)((g.ue - g.us) * period / 1000));
        }
        logf("vk: tl %9.3f GPU                    gpu-cmd+       %#llx %#llx %#llx", host_ms(g.cs), (unsigned long long)g.recseq, (unsigned long long)g.value, 0ull);
        logf("vk: tl %9.3f GPU                    gpu-cmd-       %#llx %#llx %#llx", host_ms(g.ce), (unsigned long long)g.recseq, (unsigned long long)g.value,
             (unsigned long long)((g.ce - g.cs) * period / 1000));
    }
    probe_dump(host_ms, tl_rec_lo, tl_rec_hi);
    logf("vk: tl gpu end");
}
void gpu_time_end(Recording& r, bool uploads) {
    if (!ts_pool) return;
    vkCmdWriteTimestamp2(r.upload, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, ts_pool, 4 * r.slot + 1);
    vkCmdWriteTimestamp2(r.cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, ts_pool, 4 * r.slot + 3);
    ts_pending[r.slot] = true;
    ts_up_pending[r.slot] = uploads;
}
/// A segment's submission (its own vkQueueSubmit2, dev.present_mu held), counted with submit_recording's when it carries timestamps:
/// gpu_time_collect numbers every timed slot it collects, segments too, and a blit's place among them (blit_ts_mark,
/// ts_last_end_seen) is this count. Without it the count fell behind by every segment, and the blit's gaps read 0 after a few frames
void gpu_time_segment_submitted(const Recording& r) {
    if (!ts_pool || !ts_pending[r.slot]) return;
    std::lock_guard lk(ts_mu);
    ts_seq_submitted++;
}

uint64_t lane_take();                            // (stream DECOUPLE: the submit sequencer's, below)
void lane_finish(uint64_t t, bool sent = true);
/// The next recording slot, begun, for the submission that will signal value
Recording& begin_recording(uint64_t value) {
    Recording& r = recordings[recording_index];
    recording_index = (recording_index + 1) % kRecordings;
    if (r.value) {
        PROF(PROF_SLOTWAIT);
        const auto t0 = std::chrono::steady_clock::now();
        {   // (a wait for the GPU behind: the summary's gpu_wait part, on this thread)
            perf_parts::Scope perf_wait(perf_parts::t_wait);
            recording_wait(r);
        }
        st_wait_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        gpu_time_collect(r);
        gprof_collect(r.slot);
    }
    vkResetCommandPool(dev.device, r.pool, 0);
    vkResetCommandPool(dev.device, r.upload_pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(r.cmd, &bi);
    vkBeginCommandBuffer(r.upload, &bi);
    diag_cb_role(r.cmd, 'M'), diag_cb_role(r.upload, 'U');
    gpu_time_begin(r);
    gprof_begin_recording(r.slot, r.cmd, r.upload);
    r.value = value;
    r.lane_ticket = lane_take();   // (stream DECOUPLE: its place in the stream, the spine's order)
    const uint64_t done = completed();
    memory_recording_value(value, done);
    {   // (longshot 7daafa7a, #1553; RX_VK_WRITE_HISTORY) loads submit for many seconds between presents: the writes the GPU has finished are published every 32 recordings too
        static std::atomic<uint32_t> recordings{0};
        if ((recordings.fetch_add(1, std::memory_order_relaxed) & 31) == 31) texture_complete_writes(done);
    }
    texture_begin_recording(r.upload, value);
    draw_begin_recording(r.slot, r.cmd, value);
    return r;
}
// (TICK-010) when each timeline value's recording went to the queue (host steady clock, ns): a capture's wait reports how
// long the GPU had it (vk_timeline_wait)
std::atomic<int64_t> value_submit_ns[1024];
std::atomic<uint64_t> value_submit_v[1024];
/// The game reads what the GPU wrote into its memory once the timeline reaches the submission; waiting on the host makes
/// it visible to the device only (a fence's or a semaphore's access scope is device access), so each recording ends with
/// a memory dependency into the host's reads
void host_read_barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, b.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.memoryBarrierCount = 1, d.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}
/// (stream SUB1) a recording's submit made ready: what vkQueueSubmit2 takes (submit_send). RX_VK_SUB_OVERLAP makes it at a submission's end, on the replay
/// thread, and sends it when the group's last segment is in the queue
struct SubmitPrep {
    VkCommandBufferSubmitInfo cb[3]{{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO},
                                    {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
    uint32_t n = 0;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    VkSemaphoreSubmitInfo signals[2]{{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    uint32_t nsig = 0;
    uint64_t seq = 0;
    bool signal_value = true;
    Recording* r = nullptr;
};
void submit_send(SubmitPrep& P);
void sub_complete_before_submit();   // (below: a pending submission's end goes to the queue before this recording)
void submit_recording(Recording& r, bool signal_value = true, uint64_t signal_at = 0, SubmitPrep* defer = nullptr) {
    if (!defer) sub_complete_before_submit();
    DrvTime drv_time(drvwall.qs_ns, drvwall.qs_n);
    FeedPhase feed_phase(mkwvk::feed::kSubmit);   // (stream REPLAY2)
    {
        const uint64_t v = signal_at ? signal_at : r.value;
        ts_sig[r.slot] = v;   // (TICK-057)
        value_submit_ns[v & 1023].store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        value_submit_v[v & 1023].store(v, std::memory_order_relaxed);
    }
    feed_note_ready(r.slot, 0);   // (stream ORDER3)
    const bool uploads = texture_uploads_recorded();
    gprof_submitted(r.slot, uploads);
    gpu_time_end(r, uploads);
    host_read_barrier(r.cmd);
    {
        std::lock_guard lk(ts_mu);
        ts_seq_submitted++;
    }
    vkEndCommandBuffer(r.upload);
    vkEndCommandBuffer(r.cmd);
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = timeline;
    signal.value = signal_at ? signal_at : r.value;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    SubmitPrep P;
    VkCommandBufferSubmitInfo* const cb = P.cb;
    uint32_t& n = P.n;
    if (uploads) cb[n++].commandBuffer = r.upload;
    cb[n++].commandBuffer = r.cmd;
    VkSemaphoreSubmitInfo* const signals = P.signals;
    signals[0] = signal;
    uint32_t& nsig = P.nsig;
    nsig = signal_value ? 1 : 0;
    uint64_t& seq = P.seq;
    if (rec_timeline) {   // (and its number on the recordings' timeline; every caller holds replay_mu: in order)
        seq = ++rec_seq;
        ts_recseq[r.slot] = seq;   // (RX_VK_TL's GPU side)
        lag_recording_submitted(seq);   // (RX_VK_LAG_LOG)
        signals[nsig].semaphore = rec_timeline;
        signals[nsig].value = seq;
        signals[nsig].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        nsig++;
        std::lock_guard mk(rec_map_mu);
        for (uint64_t v : rec_open_values) value_rec.emplace(v, seq);
        if (sync_honest_on())   // (RX_VK_SYNC_HONEST: the recording the last piece of each went into)
            for (uint64_t v : rec_open_values) value_end[v] = seq;
        if (r.value) value_rec.emplace(r.value, seq), value_own[r.value] = seq;
        rec_open_values.clear();
        while (value_rec.size() > 8192) value_rec.erase(value_rec.begin());
        while (value_own.size() > 8192) value_own.erase(value_own.begin());
        while (value_end.size() > 8192) value_end.erase(value_end.begin());
        // (TICK-058: after value_rec has them, so a poll that sees the mark finds the recording; see wait_inner)
        for (uint64_t v : rec_open_qvalues) whole_val[v & (kWholeSlots - 1)].store(v, std::memory_order_release);
        rec_open_qvalues.clear();
    }
    P.signal = signal, P.signal_value = signal_value, P.r = &r;
    if (defer) {   // (stream SUB1: sent later, with the write-backs behind it)
        *defer = P;
        return;
    }
    submit_send(P);
}
void submit_send(SubmitPrep& P) {
    Recording& r = *P.r;
    VkCommandBufferSubmitInfo* const cb = P.cb;
    const uint32_t n = P.n;
    VkSemaphoreSubmitInfo* const signals = P.signals;
    const uint32_t nsig = P.nsig;
    const VkSemaphoreSubmitInfo signal = P.signal;
    const uint64_t seq = P.seq;
    const bool signal_value = P.signal_value;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = n;
    si.pCommandBufferInfos = cb;
    si.signalSemaphoreInfoCount = nsig;
    si.pSignalSemaphoreInfos = nsig ? signals : nullptr;
    if (batch_tl == VK_NULL_HANDLE) late_fix_wait_unlocked();   // (TICK-060: nothing can be held without the batch semaphore)
    std::lock_guard lk(dev.present_mu);   // (one queue: submits and presents take turns)
    lane_finish(r.lane_ticket), r.lane_ticket = 0;   // (stream DECOUPLE: its place in the queue is taken here)
    // (TICK-060, RX_VK_LATE_DEFER) a late fix pending: held with the batched ones until its value is reached (the fix thread
    // sends them then); one already reached is applied here
    bool late_hold = false;
    if (memory_late_fix_pending()) {
        memory_late_fix_apply(completed());   // (TICK-060m: the ones reached, whatever the others' values)
        late_hold = memory_late_fix_pending() && batch_tl != VK_NULL_HANDLE;
        if (late_hold) st_lf_held_cbs += n;
    }
    {
        uint64_t rc = 0, tc = 0;
        if (tl_active.load(std::memory_order_relaxed)) vkGetSemaphoreCounterValue(dev.device, rec_timeline, &rc), vkGetSemaphoreCounterValue(dev.device, timeline, &tc);
        tl_ev("rec-submit", seq, r.value, (uint64_t)(batch_on() || late_hold) | (uint64_t)late_hold << 1 | (uint64_t)signal_value << 2 | rc << 8 | tc << 40);
    }
    if (batch_on() || late_hold) {
        if (pend.cbs.empty()) batch_next++, pend_since = std::chrono::steady_clock::now();
        for (uint32_t i = 0; i < n; i++) pend.cbs.push_back(cb[i]);
        if (signal_value) pend.signal = std::max(pend.signal, signal.value), pend.any_signal = true;
        if (seq) pend.rec = std::max(pend.rec, seq);
        r.batch = batch_next;
        ts_batch_of[r.slot] = feed_on() ? batch_next : 0;   // (stream ORDER3)
        r.submitted = true;
        // (RX_VK_BATCH_MAX=<command buffers>: held at most this many, default 32)
        static const size_t cap = getenv("RX_VK_BATCH_MAX") ? (size_t)std::max(1, atoi(getenv("RX_VK_BATCH_MAX"))) : 32;
        if (pend.cbs.size() >= cap) flush_reason = FR_CAP, queue_flush_locked();
        // (hookshot, #1993 by mrdev023) Sent at once while the GPU has done every batch sent so far: a held batch waited for
        // the next wait or present and the GPU sat idle meanwhile, and with serial replay the game waits for it mid-frame
        // (take_capture's late pages), so the GPU started cold just as it was waited for. RX 9070 XT, RADV, Kokiri Forest:
        // 33-41 fps -> 46-61, no flashes in 5230 frames; ~10 flushes a frame of ~3.7 command buffers each, so batching still
        // groups the submits while the GPU is busy. RX_VK_BATCH_IDLE=0: held until a wait, a present or the cap, as before.
        // (HeyListen, stream Q1) Not while the recordings are held for a late fix (late_hold): batch_tl does not see the
        // submission the fix's value is in (sent before the hold began, outside the batches), so "idle" was true while the
        // GPU still ran it, and the flush then waited for that value under the queue's lock (late_fix_flush_locked): once a
        // frame, 8.8 ms on the replay thread (PC 3050, castle-move: "600 by a submit or wait that needed the queue (8.83 ms
        // each)" against 0 without the flush), the 2-4% main lost to v0.3.2. Those recordings go out when the fix thread
        // sees the value reached (FR_VALUE), as TICK-060 has it
        static const bool idle_flush = !getenv("RX_VK_BATCH_IDLE") || atoi(getenv("RX_VK_BATCH_IDLE")) != 0;
        if (idle_flush && !late_hold && !pend.cbs.empty()) {
            uint64_t done = 0;
            if (vkGetSemaphoreCounterValue(dev.device, batch_tl, &done) == VK_SUCCESS && done >= batch_flushed)
                flush_reason = FR_OTHER, queue_flush_locked();
        }
        return;
    }
    tl_ev("rec-locked", seq, r.value);
    queue_flush_locked();   // (TICK-060: recordings held for a fix go first, the fix applied (waited for here without a batch semaphore))
    PROF(PROF_QSUBMIT);
    probe_submit(seq, 0);   // (RX_VK_TL_PROBE)
    probe_submit(seq, 2);
    tl_ev("rec-qsubmit+", seq);
    feed_note_sent(r.slot);
    const VkResult res = vkQueueSubmit2(dev.queue, 1, &si, r.fence);
    tl_ev("rec-qsubmit-", seq);
    probe_submit(seq, 1);
    r.submitted = res == VK_SUCCESS;
    if (r.submitted && comp_on()) r.chk_seq = seq, comp_submit(r);   // (stream ORDER2)
    if (r.submitted && signal_value) note_signal_sent(signal.value);
    static int failures;
    if (res != VK_SUCCESS && failures++ < 8) logf("vk: submit %llu failed (%d)", (unsigned long long)r.value, (int)res);
    if (res == VK_ERROR_DEVICE_LOST) device_lost();
}

// ---- NVN state (the draw path's, vk_state.h) ----
NvnState state;
// (each of the game's queues has one of its own, as the console's channels do: their command buffers are replayed in
// turns at their event waits (submit_job), and one's draws went on with what another's had set. A queue seen first
// starts from the state the replay was at, as all of them did before. The queue-less replays (RX_VK_ASYNC=0, the
// bench) keep the one above. RX_VK_QUEUE_STATE=0: one for all of them, as before.)
std::unordered_map<uint64_t, NvnState> qstates;
NvnState* cur_state = &state;
bool queue_state_on() {
    static const bool v = !getenv("RX_VK_QUEUE_STATE") || atoi(getenv("RX_VK_QUEUE_STATE")) != 0;
    return v;
}
/// The state the replay goes on with: its queue's. (The draw path's caches made afresh: they are keyed on the state's
/// counters, which the queues' states share no order of.)
void use_queue_state(uint64_t queue) {
    NvnState* s = &state;
    if (queue && queue_state_on()) {
        auto it = qstates.find(queue);
        if (it == qstates.end()) it = qstates.emplace(queue, *cur_state).first;
        s = &it->second;
    }
    if (s == cur_state) return;
    cur_state = s;
    static uint64_t gen_base = 0;
    gen_base += 1ull << 32;
    s->bind_gen = gen_base, s->rt_serial = gen_base;
    for (int k = 0; k < kNvnStages; k++) s->tex_gen[k] = gen_base, s->ssbo_gen[k] = gen_base;
}

/// (hookshot) payload's copy of a payload shorter than its type, rare: a function of its own, so that the compiler can't merge it
/// with the copy at the type's size into one call of memcpy with a chosen size (clang 23 does, at -O2)
[[gnu::noinline, gnu::cold]] void payload_short(void* v, const uint8_t* a, uint32_t bytes) { std::memcpy(v, a, bytes); }

template <class T>
T payload(const uint8_t* a, uint32_t bytes) {
    // (hookshot: a payload at least as long as T, nearly every one, is copied at T's size: a copy the compiler makes inline. A
    // variable size was a call of the C library's memcpy for every op replayed, a few percent of the Steam Deck's render thread,
    // where it shows as __memmove_avx_unaligned_erms)
    T v{};
    if (bytes >= sizeof v) [[likely]]
        std::memcpy(&v, a, sizeof v);
    else
        payload_short(&v, a, bytes);
    return v;
}

int64_t st_barriers, st_ub_updates, st_ub_overlays, st_submits;
std::map<int32_t, int64_t> st_barrier_flags;   // (the game's nvnCommandBufferBarrier bits: how many of each combination, the frame log)
std::mutex st_barrier_flags_mu;   // (a parallel replay's threads count their barriers too)
// ---- events in replay order: the values the stream's signals and the CPU's set, for the GPU's waits on them. The
// game's three queues order their work with events (a command buffer waits for another queue's to reach a stage);
// replayed on one queue in the order they were submitted, a waiter submitted before its signaller ran first ----
std::unordered_map<uint64_t, uint32_t> ev_values;
// (hookshot) The CPU's signals, while a replay holds replay_mu: the main thread stopped for it in nvnEventSignal, ~1.7 ms
// a frame of the critical path. They wait here for the replay's next look at the events (ev_cpu_apply).
std::mutex ev_cpu_mu;
std::vector<std::pair<uint64_t, uint32_t>> ev_cpu_pending;
std::atomic<bool> ev_cpu_any{false};
// (stream R2) RX_VK_WATCH_KICK=1: the CPU's event signal wakes the order thread (sync_watch) at once, instead of its Sleep(1)
// finding the signal up to ~1-2 ms later (timer resolution 1 ms). On by default after the second session's validation (castle-move 10
// runs against 10, 97.5 -> 104.5 fps, +7.1%; the three scenes ran clean, shots and frame-log luma right; docs/native-engine/readback.md).
// RX_VK_WATCH_KICK=0: as before
HANDLE watch_kick_event() {
    static HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return h;
}
bool watch_kick_on() {
    static const bool v = !getenv("RX_VK_WATCH_KICK") || atoi(getenv("RX_VK_WATCH_KICK")) != 0;
    return v;
}
std::unordered_set<uint64_t> cpu_events;   // (events the CPU has signalled, nvnEventSignal; ev_cpu_mu)
// (stream R3, RX_VK_FRAMES_IN_FLIGHT) With the game's CPU a frame ahead of the replay, a capture taken when a stopped queue goes on
// holds the next frame's writes. So the CPU's event signals go into the capture sequence (vk_memory.cpp: `captures`) at the moment
// the CPU makes them, in the CPU's order with the submits' captures, a signal that meets a wait a submission is stopped at with its
// capture; the replay takes them in that order and applies the event then (consume_signals), never later than the next replay.
// RX_VK_SIGNAL_CAPTURE=0: off (the signals go the way they did)
bool order_thread_on();   // (PIPE2: RX_VK_ORDER_THREAD, below submit_q)
std::mutex& submit_order_mu_ref();
bool signal_capture_on() {
    static const bool v = ((getenv("RX_VK_FRAMES_IN_FLIGHT") && atoi(getenv("RX_VK_FRAMES_IN_FLIGHT")) > 1) || order_thread_on()) &&
                          (!getenv("RX_VK_SIGNAL_CAPTURE") || atoi(getenv("RX_VK_SIGNAL_CAPTURE")) != 0);
    return v;
}
std::unordered_set<uint64_t> captured_events;   // (events whose signal's capture the replay has just taken: sync_order_mu)
void ev_cpu_apply() {
    if (!ev_cpu_any.load(std::memory_order_acquire)) return;
    std::lock_guard lk(ev_cpu_mu);
    for (const auto& e : ev_cpu_pending) ev_values[e.first] = e.second, cpu_events.insert(e.first);
    ev_cpu_pending.clear();
    ev_cpu_any.store(false, std::memory_order_release);
}
int64_t st_waits_met, st_waits_unmet;
bool event_wait_met(uint32_t have, uint32_t mode, uint32_t want) {
    return mode == 0 ? have == want : (int32_t)(have - want) >= 0;   // (NVN: EQUAL, GEQUAL_WRAP)
}
using EvMap = std::unordered_map<uint64_t, uint32_t>;
uint32_t event_value_in(const EvMap& ev, uint64_t gpu) {   // (one the stream never set: as the CPU has it)
    auto it = ev.find(gpu);
    if (it != ev.end()) return it->second;
    uint32_t v = 0;
    host->gpu_read(gpu, &v, 4);
    return v;
}
thread_local bool suspend_ok = false;               // (a serial replay that stops at a wait not met: submit_job)
thread_local const uint8_t* suspend_at = nullptr;   // (the wait it stopped at)
uint64_t ts_anchor_ns = 0;   // (the last present's time: counter timestamps are scaled from it)

/// A GPU-timeline write of guest memory (the stream's own writes: they reach memory in command order)
void gpu_write(VkCommandBuffer cmd, uint64_t gpu, const void* data, uint64_t n) {
    const uint8_t* d = (const uint8_t*)data;
    while (n) {   // (vkCmdUpdateBuffer: up to 64 KB, 4-byte aligned)
        const uint64_t k = std::min<uint64_t>(n, 65536);
        BufferRef b = gpu_buffer_bind(gpu, k, true);
        if (!b || (b.offset & 3) || (k & 3)) {   // (unaligned or outside the pools: on the CPU, as before)
            host->gpu_write(gpu, d, k);
        } else {
            full_barrier(cmd);   // overlapping inline writes must reach memory in stream order
            vkCmdUpdateBuffer(cmd, b.buffer, b.offset, k, d);
        }
        gpu += k, d += k, n -= k;
    }
}

// ---- uniform updates (UPDATE_UB): written at the end of their recording; ub_overlay applies them to copies ----
struct UbUpdate {
    uint64_t value;   // the submission that writes it
    uint64_t dst;
    std::vector<uint8_t> bytes;
};
std::deque<UbUpdate> ub_updates;   // in stream order, oldest first
std::atomic<uint64_t> ub_list_epoch{1};   // (bumped when that deque gains or loses an update)
// (stream REC1, docs/native-engine/recording-state.md) the recording state that segments still on the workers read, and what changes it from the
// replay thread: the steps below note themselves here, and the check (RX_VK_DEFER_JOIN_CHECK, RX_VK_REC_OVERLAP_CHECK) counts those that ran while a
// group's join was pending. Each must stay zero until the state is per-recording (the note's rule in the doc)
enum RecShared { kRsUbPrune, kRsCondsReset, kRsBeginSubmission, kRsEndSubmission, kRsCount };
void rec_shared_note(RecShared what);
thread_local uint64_t ub_gen = 0;   // (each recording thread's: its draws' overlays change with what it passed)

// ---- parallel replay (RX_VK_PARALLEL=<threads>): MKW hands over nearly a frame's draws in one command buffer with
// its present, and waits for the last frame's GPU work before it submits the next: the replay of that command buffer
// (6-10 ms) was on the frame's critical path. A pass over its ops on the replay thread keeps only the state, and
// what has to happen in stream order (counter reports and the render conditions that read them, uniform updates);
// segments of it are then recorded on several threads from the state there, each into a command buffer of its own,
// submitted in order. ----
enum class Mode { Serial, Dry, Worker };
thread_local Mode rmode = Mode::Serial;
thread_local size_t ub_limit = SIZE_MAX;   // (a worker: the uniform updates before its place in the stream)
thread_local size_t cond_at = 0;           // (a worker: the next render condition's result)
// (OCC1) a render condition's result: whether it holds, and with RX_VK_OCC_GATE the proxy draw whose count the GPU tests (its serial + 1)
// for the draws it covers, with the stream's place it was made at. With the gate, a SetRenderEnable is an entry too (it ends the gate)
struct CondRes {
    uint64_t gate, at;
    uint8_t on;
};
// (the render conditions' results, in stream order: the dry pass's; v below). (HeyListen) n: how many of v are written, for the
// workers' reads: the dry pass appends while early segments read (RX_VK_SEG_EARLY), and a worker reads this count, never the
// vector's own size, which an append changes as it reads
struct CondList {
    std::vector<CondRes> v;
    std::atomic<size_t> n{0};
};
// (stream DECOUPLE, RX_VK_LANES / RX_VK_LANES_CHECK: the render conditions per group) a big command buffer's group reads the list
// its dry pass wrote (EarlyGroup::conds, set into tl_conds by its workers); a dry pass that begins while a group still holds the
// writer's list takes the next free one of the ring. With both switches off the writer's list is always the first: as before
constexpr int kCondLists = 1 + (int)submit_seq::kMaxLanes;
CondList cond_lists[kCondLists];
std::atomic<int> cond_list_held[kCondLists];   // (the groups holding each list, from their creation to their join)
CondList* conds_w = &cond_lists[0];            // (the dry pass's: the replay thread's)
thread_local CondList* tl_conds = nullptr;     // (a segment's worker: its group's list; null: the writer's)
inline CondList& conds_r() { return tl_conds ? *tl_conds : *conds_w; }
#define par_conds (conds_w->v)
#define par_conds_n (conds_w->n)
/// (stream DECOUPLE) RX_VK_LANES=<K>: a group of segments left pending while the spine goes on (built for one group, any K: lane_prev). RX_VK_LANES_CHECK=1: every group joined as today, but the submit sequencer's
/// tickets taken and the render conditions' lists rotated as if groups were pending, with the counters logged (all must read 0)
unsigned lanes_k() {
    static const unsigned v = [] {
        const unsigned k = submit_seq::parse_lanes(getenv("RX_VK_LANES"));
        if (k) logf("vk: RX_VK_LANES=%u: a pending group goes on recording beside the next big command buffer's pre-sync and dry pass "
                    "(one group: the end of a submission is still joined at the next one's memory work)", k);
        return k;
    }();
    return v;
}
bool lanes_check_on() {
    static const bool v = [] {
        const bool on = getenv("RX_VK_LANES_CHECK") && atoi(getenv("RX_VK_LANES_CHECK")) != 0;
        if (on) logf("vk: the lanes' check is on (RX_VK_LANES_CHECK): submit tickets and per-group condition lists as if pending");
        return on;
    }();
    return v;
}
bool lanes_seq_on() { return lanes_k() != 0 || lanes_check_on(); }
struct LaneCheck {   // (RX_VK_LANES / RX_VK_LANES_CHECK: the sequencer and the check's counters; seq under mu)
    std::mutex mu;
    submit_seq::Sequencer seq;
    std::atomic<int64_t> cond_rotations{0}, cond_held{0}, groups{0}, groups_dropped{0}, ready_left{0};
} lane_chk;
uint64_t lane_take() {
    if (!lanes_seq_on()) return 0;
    std::lock_guard lk(lane_chk.mu);
    return lane_chk.seq.take();
}
/// The unit's ticket finished (sent: counted out of order when one before it is open) or dropped; 0: none taken
void lane_finish(uint64_t t, bool sent) {
    if (!t) return;
    std::lock_guard lk(lane_chk.mu);
    if (sent) lane_chk.seq.finish(t);
    else lane_chk.seq.drop(t);
}
/// A dry pass's list: with the lanes or their check, the next one of the ring that no group holds (a group pending keeps its own)
void conds_rotate() {
    if (!lanes_seq_on()) return;
    const int at = (int)(conds_w - cond_lists);
    for (int i = 1; i <= kCondLists; i++) {
        const int k = (at + i) % kCondLists;
        if (cond_list_held[k].load(std::memory_order_acquire) == 0) {
            conds_w = &cond_lists[k];
            lane_chk.cond_rotations.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    lane_chk.cond_held.fetch_add(1, std::memory_order_relaxed);   // (every list held: the check's "list lost"; this one is cleared under its readers)
}
// (HeyListen) RX_VK_GROW_LOCK_PLAIN=1: the dry pass's appends while segments are out as before: every render condition's
// result takes ub_grow_mu, and an append waits for the lock among the workers' reads (UbGrowGuard). Off (the default): a
// condition's result takes it only when it moves par_conds' buffer (par_conds_reset reserves room: never in play), and a
// uniform update's append is let in ahead of the reads that come after it
bool grow_lock_plain() {
    static const bool v = getenv("RX_VK_GROW_LOCK_PLAIN") && atoi(getenv("RX_VK_GROW_LOCK_PLAIN")) != 0;
    return v;
}
/// par_conds emptied for a dry pass, with room for kCondRoom results kept (no segment reads it now: none is out)
constexpr size_t kCondRoom = 8192;
void par_conds_reset() {
    rec_shared_note(kRsCondsReset);
    conds_rotate();   // (RX_VK_LANES / RX_VK_LANES_CHECK: a list of its own for each group; off: the same one)
    par_conds.clear();
    if (par_conds.capacity() < kCondRoom) par_conds.reserve(kCondRoom);
    par_conds_n.store(0, std::memory_order_release);
}
struct ParPoint {
    const uint8_t* p;
    NvnState s;
    size_t ub, cond;
    int64_t work;
};
std::vector<ParPoint> par_points;   // (every 64 draws and dispatches of the dry pass)
int64_t dry_work = 0;
// (D4, issue 3: the one-frame black world in Zora's Domain) The dry pass marked the targets a draw writes (dry_mark_written) but not
// those a clear writes. A pass that only clears its targets (two colour targets cleared and sampled by a later segment: the
// 1280 x 720 scene targets) was marked as the GPU's only when the segment that holds the clear recorded it, and a later segment
// that recorded first found the targets never written and uploaded stale guest memory over them, an upload that runs after the
// clear: the targets black for the frame. The log's "written (a pass's colour target) in segment N, uploaded by the later segment M"
// lines counted them (40 and more in a 4-minute run; none with RX_VK_PARALLEL=0). RX_VK_NO_DRY_CLEAR_MARKS=1: as before
bool dry_clear_marks() {
    static const bool on = !getenv("RX_VK_NO_DRY_CLEAR_MARKS");
    return on;
}
// (TICK-061, D2/D3, RX_VK_DRY_LEAN=1) the points whose state the dry pass keeps: only those the boundaries can be at (see
// lean_candidates in replay_handle); null: every point, as before
struct LeanPoints {
    int n = 0;
    int64_t work[2 * 8] = {};
    bool has(int64_t w) const {
        for (int i = 0; i < n; i++)
            if (work[i] == w) return true;
        return false;
    }
};
const LeanPoints* lean_points = nullptr;
int64_t st_lean_kept = 0, st_lean_left = 0;   // (TICK-061: the dry passes' states kept and not, RX_VK_DRY_LEAN)
// (TICK-050, RX_VK_PARALLEL_POINT=<n>: a point every n instead of 64, for finer boundaries; TICK-054: 32 by default, =0: 64)
int64_t par_point_every() {
    static const int64_t v = getenv("RX_VK_PARALLEL_POINT")
        ? (atoi(getenv("RX_VK_PARALLEL_POINT")) <= 0 ? 64 : std::clamp(atoi(getenv("RX_VK_PARALLEL_POINT")), 8, 256)) : 32;
    return v;
}
// (TICK-056, RX_VK_SEG_EARLY) segments handed out while the dry pass still runs: the dry pass appends to ub_updates and par_conds
// while the workers read them (a deque's map and a vector's buffer may move as they grow). While ub_growing, the replay thread's
// appends hold ub_grow_mu exclusively and the workers' reads (ub_overlay, ub_read, a render condition) hold it shared; the
// workers read only entries appended before their segment was handed out (its end was passed), the lock is for the containers
uint64_t par_seq = 0;   // (the segments' order, across submissions: a recording's uploads precede it; texture_set_segment)
std::shared_mutex ub_grow_mu;
std::atomic<bool> ub_growing{false};
// (stream SUB1) a group of segments is pending (defer_group is set: workers may be recording): reads of the uniform updates' list take ub_grow_mu
// shared as in a dry pass, so that ub_prune (a pop at the deque's front: its start moves) holds it exclusively. Set before the group's last
// segment is posted, cleared after its join: never set unless RX_VK_DEFER_JOIN is on
std::atomic<bool> ub_group_pending{false};
thread_local int ub_read_depth = 0;   // (a read inside a read holds the lock once)
// (HeyListen) an append waiting for ub_grow_mu: reads not begun yet hold back until it has it (grow_lock_plain() off). The lock
// lets new shared holders in while a writer waits (glibc's rwlock prefers readers), and four or more workers each read the list
// at every draw, so an append waited until their reads happened to leave a gap: 7 us an update in Zora's Domain. Now it waits
// only for the reads already under way
std::atomic<bool> ub_grow_waiting{false};
struct UbReadGuard {
    std::shared_lock<std::shared_mutex> lk;
    UbReadGuard() {
        if (ub_read_depth++ == 0 && rmode == Mode::Worker &&
            (ub_growing.load(std::memory_order_acquire) || ub_group_pending.load(std::memory_order_acquire))) {
            for (int spin = 0; ub_grow_waiting.load(std::memory_order_acquire); spin++)
                if (spin >= 64) std::this_thread::yield();
            lk = std::shared_lock<std::shared_mutex>(ub_grow_mu);
        }
    }
    ~UbReadGuard() { ub_read_depth--; }
    UbReadGuard(const UbReadGuard&) = delete;
    UbReadGuard& operator=(const UbReadGuard&) = delete;
};
struct UbGrowGuard {
    std::unique_lock<std::shared_mutex> lk;
    UbGrowGuard() {
        if (!ub_growing.load(std::memory_order_relaxed) && !ub_group_pending.load(std::memory_order_relaxed)) return;   // (stream SUB1: appends beside a pending group's workers hold it too)
        if (grow_lock_plain()) {
            lk = std::unique_lock<std::shared_mutex>(ub_grow_mu);
            return;
        }
        ub_grow_waiting.store(true, std::memory_order_release);
        lk = std::unique_lock<std::shared_mutex>(ub_grow_mu);
        ub_grow_waiting.store(false, std::memory_order_release);
    }
};
/// (OCC1, RX_VK_OCC_GATE) a SetRenderEnable ends the gate of the condition before it: an entry of its own in par_conds, so the workers
/// count the same entries as the dry pass and a segment starting after it finds no gate in force
void cond_enable_gate_end(bool dry, bool worker, bool on) {
    gate_cur = 0;
    if (worker) {
        cond_at++;
    } else if (dry) {
        const CondRes cr{0, occ_serial, (uint8_t)(on ? 1 : 0)};
        if (grow_lock_plain() || par_conds.size() == par_conds.capacity()) {
            UbGrowGuard ug;
            par_conds.push_back(cr);
        } else {
            par_conds.push_back(cr);
        }
        par_conds_n.store(par_conds.size(), std::memory_order_release);
    }
}
// (the dry pass calls on_point at each point it keeps while an early replay_handle runs; the replay thread's only)
struct SegEarlyHook {
    std::function<void(const ParPoint&)> on_point;
    /// (stream R5) whether on_point would take the point at this work count and place: the point's state (NvnState, ~27 KB) is copied
    /// only for those (RX_VK_DRY_WANTED, default on, =0: every point's, as before)
    std::function<bool(int64_t, const uint8_t*)> wants;
};
bool dry_wanted_only() {
    static const bool on = !getenv("RX_VK_DRY_WANTED") || atoi(getenv("RX_VK_DRY_WANTED")) != 0;
    return on;
}
SegEarlyHook* seg_early_hook = nullptr;
// (stream REC1) The positions in the uniform updates' list are absolute: ub_base is how many entries ub_prune has popped from its front, an
// entry's position is ub_base + its place in the deque, and every position kept elsewhere (ub_limit, a segment's `ub`, a dry-pass point's,
// ub_first_of_recording) is one of these. A prune then moves nothing a recording that has begun holds: before, each of them was a place in
// the deque that a pop_front shifted, which is why nothing could be pruned while workers read the list
size_t ub_base = 0;
size_t ub_end() { return ub_base + ub_updates.size(); }   // (the position the next update will take)
const UbUpdate& ub_at(size_t pos) { return ub_updates[pos - ub_base]; }
size_t ub_first_of_recording = 0;  // (the current recording's first entry: a position)
uint64_t rec_value_now = 0;

bool deferred_late() {   // (RX_VK_DEFERRED_LATE=1: deferred binds read from the game's arrays at the replay)
    static const bool v = getenv("RX_VK_DEFERRED_LATE") != nullptr;
    return v;
}

void ub_prune(uint64_t done) {
    rec_shared_note(kRsUbPrune);
    if (ub_updates.empty() || ub_updates.front().value > done) return;
    // (stream SUB1: with a group pending, the workers read the list under ub_grow_mu shared: the pop waits for the reads under way)
    std::unique_lock<std::shared_mutex> prune_lk;
    if (ub_group_pending.load(std::memory_order_acquire)) {
        ub_grow_waiting.store(true, std::memory_order_release);
        prune_lk = std::unique_lock<std::shared_mutex>(ub_grow_mu);
        ub_grow_waiting.store(false, std::memory_order_release);
    }
    while (!ub_updates.empty() && ub_updates.front().value <= done) {
        ub_updates.pop_front();
        ub_base++;
    }
    ub_list_epoch.fetch_add(1, std::memory_order_relaxed);
}

} // namespace
int64_t vk_value_submitted_ns(uint64_t v) {   // (0: not submitted yet, or the ring came round)
    return value_submit_v[v & 1023].load(std::memory_order_relaxed) == v ? value_submit_ns[v & 1023].load(std::memory_order_relaxed) : 0;
}

uint64_t ub_generation() {
    return ub_gen;
}
uint64_t ub_view(uint64_t* limit) {
    // (every append and prune moves the epoch, so the epoch and this thread's limit fix the list as ub_overlay reads it: its size and, with
    // RX_VK_UB_CUR_ONLY, which the memo leaves off, where it begins)
    *limit = ub_limit;
    return ub_list_epoch.load(std::memory_order_relaxed);
}
void ub_thread_off() {
    ub_limit = 0;
}
/// The open gap around [addr, addr+bytes) that no update covers. False when one does. [lo, hi) is that gap.
bool ub_gap(const uint64_t* dst, const uint64_t* end, int n, uint64_t addr, uint64_t bytes, uint64_t* lo, uint64_t* hi) {
    if (!bytes || addr + bytes < addr) return false;
    uint64_t left = 0, right = ~uint64_t{0};
    const uint64_t stop = addr + bytes;
    for (int i = 0; i < n; i++) {
        if (dst[i] < stop && addr < end[i]) return false;
        if (end[i] <= addr && end[i] > left) left = end[i];
        if (dst[i] >= stop && dst[i] < right) right = dst[i];
    }
    *lo = left;
    *hi = right;
    return true;
}
struct UbGapCache {
    uint64_t epoch = 0, lo = 0, hi = 0;
    size_t first = 0, lim = 0;
    bool on = false;
};
// (RX_VK_UB_GAP8, Longshot 018dd2ef4 by siantm "8-slot ub_gap_cache", rewritten for this tree; off by default, =1 on) The gaps
// of the last eight ranges looked up, not one: draws that alternate between user uniform buffers each found the other's gap in the way and
// walked the update list again. A gap is as good as it was found, whatever came between (the epoch and the list's window are compared)
constexpr int kUbGaps = 8;
thread_local UbGapCache ub_gap_cache[kUbGaps];
thread_local uint32_t ub_gap_next = 0;
bool ub_gap8_on() {
    static const bool on = getenv("RX_VK_UB_GAP8") && !env_value_off(getenv("RX_VK_UB_GAP8"));   // (off by default: measured 32.3 -> 31.9 list walks a frame, the 8 compares cost more)
    return on;
}
bool ub_gap_holds(uint64_t addr, uint64_t n, size_t first, size_t lim) {
    if (!n || addr + n < addr) return false;
    const uint64_t epoch = ub_list_epoch.load(std::memory_order_relaxed);
    const int cnt = ub_gap8_on() ? kUbGaps : 1;
    for (int i = 0; i < cnt; i++) {
        const UbGapCache& g = ub_gap_cache[i];
        if (g.on && g.epoch == epoch && g.first == first && g.lim == lim && addr >= g.lo && addr + n <= g.hi) return true;
    }
    return false;
}
bool ub_try_gap(size_t first, size_t lim, uint64_t addr, uint64_t n) {
    if (first > lim) return false;
    const uint64_t epoch = ub_list_epoch.load(std::memory_order_relaxed);
    static std::atomic<int64_t> tries{0};
    if ((tries.fetch_add(1, std::memory_order_relaxed) & 0x3FFFF) == 0x3FFFF)
        logf("vk: uniform update gaps: %lld lists walked so far (frame %llu; RX_VK_UB_GAP8)", (long long)tries.load(std::memory_order_relaxed),
             (unsigned long long)texture_frame_no());
    static thread_local std::vector<uint64_t> dst, end;
    dst.clear();
    end.clear();
    dst.reserve(lim - first);
    end.reserve(lim - first);
    for (size_t i = first; i < lim; i++) {
        dst.push_back(ub_at(i).dst);
        end.push_back(ub_at(i).dst + ub_at(i).bytes.size());
    }
    uint64_t lo = 0, hi = 0;
    if (!ub_gap(dst.data(), end.data(), (int)dst.size(), addr, n, &lo, &hi)) return false;
    if (ub_list_epoch.load(std::memory_order_relaxed) != epoch) return false;   // (the list changed: do not keep the gap)
    const int cnt = ub_gap8_on() ? kUbGaps : 1;
    ub_gap_cache[cnt == 1 ? 0 : ub_gap_next++ % kUbGaps] = {epoch, lo, hi, first, lim, true};
    return true;
}
// (a draw reads the same uniform words as the draw before it. The gap is what says later updates missed the word:
// it is kept while that gap covers it and its page is unstamped)
struct UbWord {
    uint64_t addr = 0, rec = 0;
    uint32_t page = 0, v = 0;
    bool on = false;
};
thread_local UbWord ub_words[128];
uint32_t ub_word_index(uint64_t addr) {
    // Words 512 bytes or a page apart share the low seven word bits. Add higher bits to separate those strides
    // while keeping runs of up to 64 words collision-free. Hits still compare the full address in ub_word_hit.
    static const bool linear = getenv("RX_VK_UB_WORD_HASH") && atoi(getenv("RX_VK_UB_WORD_HASH")) == 0;
    const uint64_t word = addr >> 2;
    return (uint32_t)((linear ? word : word + (word >> 7) + (word >> 14)) & 127);
}
bool ub_word_hit(uint64_t addr, size_t lim, uint32_t* out) {
    UbWord& w = ub_words[ub_word_index(addr)];
    if (!w.on || w.addr != addr || w.rec != rec_value_now || w.page != memory_page_stamp(addr)) return false;
    if (!ub_gap_holds(addr, 4, ub_base, lim)) return false;
    *out = w.v;
    return true;
}
// (a range an update does overlap: the stream copy stays while the gap's update list is unchanged and the copy is
// still in the recording's stream. A range in the gap has no copy)
struct UbCopy {
    const uint8_t* base = nullptr;
    uint64_t addr = 0, n = 0, at = 0, rec = 0, view = 0, epoch = 0;
    size_t lim = 0, first = 0;
    bool on = false;
};
thread_local UbCopy ub_copies[8];
bool ub_copy_hit(uint64_t addr, uint64_t n, const uint8_t* base, size_t first, size_t lim, uint64_t* at) {
    UbCopy& c = ub_copies[((addr >> 4) ^ n) & 7];
    if (!c.on || c.base != base || c.addr != addr || c.n != n || c.first != first || c.lim != lim ||
        c.rec != rec_value_now || c.epoch != ub_list_epoch.load(std::memory_order_relaxed) ||
        c.view != memory_capture_view())
        return false;
    if (!stream_holds(base, c.at, n)) return false;
    *at = c.at;
    return true;
}
void ub_copy_keep(uint64_t addr, uint64_t n, const uint8_t* base, size_t first, size_t lim, uint64_t at,
                  uint64_t view, uint64_t epoch) {
    if (view != memory_capture_view()) return;
    if (epoch != ub_list_epoch.load(std::memory_order_relaxed)) return;
    UbCopy& c = ub_copies[((addr >> 4) ^ n) & 7];
    c = {};
    c.on = true, c.base = base, c.addr = addr, c.n = n, c.at = at, c.first = first, c.lim = lim;
    c.rec = rec_value_now, c.view = view, c.epoch = epoch;
}
uint64_t ub_overlay(uint64_t addr, uint64_t n, uint8_t* base, const std::function<uint64_t(uint64_t)>& alloc) {
    UbReadGuard ug;   // (TICK-056: the list may grow meanwhile, RX_VK_SEG_EARLY)
    // (a worker: those before its place in the stream; a background thread: none, not even the list's size)
    const size_t lim = ub_limit ? std::min(ub_limit, ub_end()) : 0;
    static const bool cur_only = getenv("RX_VK_UB_CUR_ONLY") != nullptr;   // (A/B: this submission's updates only)
    const size_t first = cur_only ? std::min(ub_first_of_recording, lim) : ub_base;
    if (first >= lim && ub_gap8_on()) return UINT64_MAX;   // (RX_VK_UB_GAP8, Longshot 1ce8f5899: no update in the window, so none overlaps: what the walk below would find)
    if (ub_gap_holds(addr, n, first, lim)) return UINT64_MAX;
    const uint64_t view = memory_capture_view();
    uint64_t kept = 0;
    if (ub_copy_hit(addr, n, base, first, lim, &kept)) return kept;
    if (ub_try_gap(first, lim, addr, n)) return UINT64_MAX;
    const uint64_t epoch = ub_list_epoch.load(std::memory_order_relaxed);
    bool any = false;
    for (size_t i = first; i < lim; i++) {
        const UbUpdate& u = ub_at(i);
        if (u.dst < addr + n && addr < u.dst + u.bytes.size()) {
            any = true;
            break;
        }
    }
    if (!any) return UINT64_MAX;
    const uint64_t at = alloc(n);
    if (at == UINT64_MAX) return UINT64_MAX;
    uint8_t* p = base + at;
    if (!memory_read_as_submitted(addr, p, n)) std::memset(p, 0, n);
    for (size_t i = first; i < lim; i++) {
        const UbUpdate& u = ub_at(i);
        const uint64_t lo = std::max(addr, u.dst), hi = std::min(addr + n, u.dst + u.bytes.size());
        if (lo < hi) std::memcpy(p + (lo - addr), u.bytes.data() + (lo - u.dst), hi - lo);
    }
    st_ub_overlays++;
    ub_copy_keep(addr, n, base, first, lim, at, view, epoch);
    return at;
}

/// (HL_UBO_INLINE) the stream's uniform updates before this place over [addr, addr + n), copied onto p (an inline block's
/// bytes): what ub_overlay puts over the bytes as submitted
void ub_overlay_onto(uint64_t addr, uint64_t n, uint8_t* p) {
    UbReadGuard ug;
    const size_t lim = ub_limit ? std::min(ub_limit, ub_end()) : 0;
    static const bool cur_only = getenv("RX_VK_UB_CUR_ONLY") != nullptr;
    const size_t first = cur_only ? std::min(ub_first_of_recording, lim) : ub_base;
    if (ub_gap_holds(addr, n, first, lim) || ub_try_gap(first, lim, addr, n)) return;
    for (size_t i = first; i < lim; i++) {
        const UbUpdate& u = ub_at(i);
        const uint64_t lo = std::max(addr, u.dst), hi = std::min(addr + n, u.dst + u.bytes.size());
        if (lo < hi) std::memcpy(p + (lo - addr), u.bytes.data() + (lo - u.dst), hi - lo);
    }
}

/// Guest memory as the stream's place sees it: as it was at the submission (the capture), with the uniform updates
/// the stream made before this place (a worker: before its segment) over it. For what the replay reads on the CPU for
/// the GPU's sake (handles in uniform and storage buffers): the game's memory now may be its next frames'.
bool ub_read(uint64_t addr, void* dst, uint64_t n) {
    UbReadGuard ug;   // (TICK-056: the list may grow meanwhile, RX_VK_SEG_EARLY)
    const size_t lim = ub_limit ? std::min(ub_limit, ub_end()) : 0;
    if (n == 4) {
        uint32_t v = 0;
        if (ub_word_hit(addr, lim, &v)) {
            std::memcpy(dst, &v, 4);
            return true;
        }
    }
    const uint32_t page = n == 4 ? memory_page_stamp(addr) : 0;
    if (!memory_read_as_submitted(addr, dst, n)) return false;
    // (most words are not inside an inline update: the scan that finds that is kept for the gap, and the next words
    // in the gap do not walk the list. A word kept from that gap is the capture's own bytes)
    if (ub_gap_holds(addr, n, ub_base, lim) || ub_try_gap(ub_base, lim, addr, n)) {
        if (n == 4 && page == memory_page_stamp(addr)) {
            UbWord& w = ub_words[ub_word_index(addr)];
            uint32_t v = 0;
            std::memcpy(&v, dst, 4);
            w = {};
            w.on = true, w.addr = addr, w.v = v, w.rec = rec_value_now, w.page = page;
        }
        return true;
    }
    for (size_t i = ub_base; i < lim; i++) {
        const UbUpdate& u = ub_at(i);
        const uint64_t lo = std::max(addr, u.dst), hi = std::min(addr + n, u.dst + u.bytes.size());
        if (lo < hi) std::memcpy((uint8_t*)dst + (lo - addr), u.bytes.data() + (lo - u.dst), hi - lo);
    }
    return true;
}

namespace {

/// The recording's uniform updates into guest memory (after its draws: the ones that came after an update read
/// their overlay copies)
/// The updates [first, end) of `ups` as writes that do not overlap, each given to write(dst, bytes, size): sorted by address, the
/// ones whose bytes overlap are composed here in stream order into one write over their union (every byte of it is some update's:
/// overlapping ranges chain), and the others are written as they are. Two vkCmdUpdateBuffer of the same bytes with no barrier
/// between them may land in either order (the validation layer's sync check: SYNC-HAZARD-WRITE-AFTER-WRITE, ~70 a frame in Kokiri
/// Forest: the game updates one uniform block many times a recording); disjoint writes need no order, and no barrier is added
template <class Updates, class Write>
void ub_disjoint_writes(const Updates& ups, size_t first, size_t end, Write&& write) {
    thread_local std::vector<size_t> order;
    thread_local std::vector<uint8_t> merged;
    order.clear();
    for (size_t i = first; i < end; i++)
        if (!ups[i].bytes.empty()) order.push_back(i);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return ups[a].dst != ups[b].dst ? ups[a].dst < ups[b].dst : a < b; });
    for (size_t g = 0; g < order.size();) {
        const uint64_t lo = ups[order[g]].dst;
        uint64_t hi = lo + ups[order[g]].bytes.size();
        size_t e = g + 1;
        while (e < order.size() && ups[order[e]].dst < hi) hi = std::max<uint64_t>(hi, ups[order[e]].dst + ups[order[e]].bytes.size()), e++;
        if (e == g + 1) {
            write(lo, ups[order[g]].bytes.data(), (uint64_t)ups[order[g]].bytes.size());
        } else {
            std::sort(order.begin() + g, order.begin() + e);   // (stream order: the later bytes win)
            merged.assign(hi - lo, 0);
            for (size_t k = g; k < e; k++) std::memcpy(merged.data() + (ups[order[k]].dst - lo), ups[order[k]].bytes.data(), ups[order[k]].bytes.size());
            write(lo, merged.data(), hi - lo);
        }
        g = e;
    }
}

void flush_ub_updates(VkCommandBuffer cmd) {
    const size_t first = std::max(ub_first_of_recording, ub_base);   // (a position: ub_updates' index is first - ub_base)
    if (first >= ub_end()) return;
    GprofSpan gp(cmd, "ubupd (the stream's uniform updates -> guest memory, with its barriers)");
    gp.items = (int)(ub_end() - first);
    full_barrier(cmd);
    ub_disjoint_writes(ub_updates, first - ub_base, ub_updates.size(), [&](uint64_t dst, const uint8_t* bytes, uint64_t n) {
        gpu_write(cmd, dst, bytes, n), gp.bytes += n;
    });
    full_barrier(cmd);
}

/// (mesh shading: the stages its resources are bound to, beyond NVN's six)
void log_stage_bind(uint32_t op, int stage) {
    static int logged[64];
    if (stage >= 0 && stage < 64 && logged[stage]++ < 3) logf("vk: record %u binds to stage %d", op, stage);
}

void maybe_split(VkCommandBuffer& cmd);
bool part_ends_before_draw();   // (below; ORDER2 asks for a part's end too)
// (longshot #443) A part's end that waits for the next plain draw (maybe_split, split_part): see part_ends_before_draw
void split_part(VkCommandBuffer& cmd);
bool part_end_wanted = false;
bool occ_sync(VkCommandBuffer& cmd);
// (TICK-056, RX_VK_PRESYNC_EARLY) the dry pass's draw-and-dispatch count at which the mirrors' pre-sync goes to a worker (0: none)
int64_t presync_kick_at = 0;
void presync_early_start();

/// The handles already stored, so a rebind of the same ones does not rebuild descriptors
bool handles_unchanged(const uint64_t* have, const uint64_t* next, int n) {
    if (n < 0) return false;
    for (int i = 0; i < n; i++)
        if (have[i] != next[i]) return false;
    return true;
}
/// A uniform or storage binding already stored
bool buf_unchanged(int32_t stage, int32_t index, uint64_t addr, uint64_t size, int32_t nstage, int32_t nindex,
                   uint64_t naddr, uint64_t nsize) {
    return stage == nstage && index == nindex && addr == naddr && size == nsize;
}

// ---- (stream R4) RX_VK_PROF_FINE=1: what the replay thread's own time inside submissions is made of ----
// "a frame (fine)" (vk_draw.cpp) sums the draw's sections over every recording thread; the parallel replay spreads them over up to five.
// These are the wall clock of the thread that holds the replay lock, per frame (every 120): the submissions (and those with 300 draws
// or more, the frame's heavy one in its pieces), the command buffers' replay_handle (its dry pass, its segments' wait, the command
// buffers recorded whole on this thread), the memory work before a submission, the recording's end
struct ReplayWall {
    int64_t submit_ns = 0, submits = 0, draws = 0;
    int64_t heavy_ns = 0, heavy_n = 0, heavy_draws = 0;
    int64_t handle_ns = 0, handles = 0;
    int64_t dry_ns = 0, seg_ns = 0, big = 0, whole_ns = 0, whole = 0;
    int64_t mem_ns = 0, finish_ns = 0;
    int64_t early_ns[10] = {};   // (replay_handle_early's steps, EarlyWall)
};
ReplayWall rwall;
// (stream ORDER1, RX_VK_PROF_FINE=1) what the order thread (sync_watch) spent in its locked passes: wall, its own CPU time (GetThreadTimes) and
// the part of rwall that went to the replay thread's counters during them
struct OrderWall {
    int64_t wall_ns = 0, cpu_ns = 0, passes = 0, active = 0;
    int64_t submit_ns = 0, dry_ns = 0, seg_ns = 0, whole_ns = 0, mem_ns = 0, finish_ns = 0;
};
OrderWall owall;
bool wall_fine_on() {
    static const bool v = getenv("RX_VK_PROF_FINE") != nullptr;
    return v;
}
thread_local bool small_phase_on = false;   // (RX_VK_SMALL_LOG: set around a command buffer recorded whole, on the replay thread only)
std::atomic<int64_t> small_pre_mismatch{0}, small_pre_recorded{0};   // (RX_VK_SMALL_PREFIX: recordings made by a prefix job; those whose draws and dispatches differ from the dry pass's)
int64_t small_pend_n = 0, small_pend_flushed = 0, small_pend_used = 0, small_pend_jobs = 0;   // (replay_mu)
int64_t small_phase_ns[3];   // (replay thread, under replay_mu: setup + first barrier, the ops, end of pass + last barrier)
inline int64_t wall_now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
struct WallAdd {   // (adds its scope's wall time to a counter; nothing when the switch is off)
    int64_t& acc;
    int64_t t0;
    explicit WallAdd(int64_t& a) : acc(a), t0(wall_fine_on() ? wall_now() : 0) {}
    ~WallAdd() { if (t0) acc += wall_now() - t0; }
    WallAdd(const WallAdd&) = delete;
    WallAdd& operator=(const WallAdd&) = delete;
};
/// replay_handle_early's steps, each timed to the mark at its end (marks 1 to 8 in the order they come; the destructor, mark 9, adds
/// each gap to the step of the mark that closes it, the marks a path does not reach left out)
struct EarlyWall {
    int64_t at[10] = {};
    EarlyWall() { if (wall_fine_on()) at[0] = wall_now(); }
    void mark(int i) { if (at[0]) at[i] = wall_now(); }
    ~EarlyWall() {
        if (!at[0]) return;
        at[9] = wall_now();
        int64_t prev = at[0];
        for (int i = 1; i < 10; i++)
            if (at[i]) rwall.early_ns[i] += at[i] - prev, prev = at[i];
    }
};// (and the ops of the stream by kind: how many and how long each took in the dry pass, in a segment's recording and in a command buffer
// recorded whole on one thread; an op's time runs to the start of the next, so a draw's includes the loop's own turn)
constexpr int kOpKinds = 64;
std::atomic<int64_t> op_cost_ns[3][kOpKinds], op_cost_n[3][kOpKinds];   // ([0] the dry pass, [1] a segment's worker, [2] the whole thread)
const char* const kOpNames[kOpKinds] = {
    "end", "jump", "begin", "call", "signal event", "report counter", "copy b2b", "update ub", "set rt", "clear color", "clear ds", "viewports",
    "scissor", "depth range", "bind program", "bind state", "bind vattr", "bind vstream", "bind vbuf", "bind ubo", "bind ssbo", "bind tex",
    "bind samp", "stencil", "poly offset", "draw", "draw idx", "dispatch", "barrier", "set tex pool", "set samp pool", "copy b2t",
    "copy stride", "blend color", "copy t2b", "bind img", "copy t2t", "reset counter", "clear tex", "depth clamp", "render enable",
    "raster discard", "render cond", "primitive restart", "bind bufs", "draw indirect", "dispatch indirect", "draw mesh", "wait event",
    "push const", "clear buf", "ubo check", "ubo inline"};
struct OpTimer {   // (one replay() call's: the sums go to the shared counters when it returns)
    bool on;
    int mode;
    int64_t t_prev = 0;
    uint32_t prev = 0;
    int64_t ns[kOpKinds] = {}, n[kOpKinds] = {};
    OpTimer(bool dry, bool worker) : on(wall_fine_on()), mode(dry ? 0 : worker ? 1 : 2) {}
    void at(uint32_t op) {   // (the next op begins)
        const int64_t now = prof_now();
        if (t_prev && prev < kOpKinds) ns[prev] += now - t_prev, n[prev]++;
        t_prev = now, prev = op;
    }
    ~OpTimer() {
        if (!on) return;
        at(0);
        for (int i = 0; i < kOpKinds; i++)
            if (n[i]) op_cost_ns[mode][i].fetch_add(ns[i], std::memory_order_relaxed), op_cost_n[mode][i].fetch_add(n[i], std::memory_order_relaxed);
    }
};
void op_cost_report(double frames) {
    static int64_t last_ns[3][kOpKinds], last_n[3][kOpKinds];
    static const char* const where[3] = {"dry pass", "segment workers", "whole on one thread"};
    for (int m = 0; m < 3; m++) {
        struct Row { int op; double ms, n, us; };
        std::vector<Row> rows;
        double all = 0;
        for (int i = 0; i < kOpKinds; i++) {
            const int64_t ns = op_cost_ns[m][i].load(std::memory_order_relaxed), n = op_cost_n[m][i].load(std::memory_order_relaxed);
            const int64_t dn = ns - last_ns[m][i], dc = n - last_n[m][i];
            last_ns[m][i] = ns, last_n[m][i] = n;
            if (dc <= 0) continue;
            rows.push_back({i, dn / frames / 1e6, dc / frames, dn / 1e3 / (double)dc});
            all += dn / frames / 1e6;
        }
        if (rows.empty()) continue;
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ms > b.ms; });
        char line[900];
        int k = snprintf(line, sizeof line, "vk: a frame (fine, ops of the %s): %.2f ms in all:", where[m], all);
        for (size_t i = 0; i < rows.size() && i < 9 && k < (int)sizeof line - 90; i++)
            k += snprintf(line + k, sizeof line - k, " %s %.2f ms (%.0f, %.2f us)%s", kOpNames[rows[i].op], rows[i].ms, rows[i].n, rows[i].us,
                          i + 1 < rows.size() && i < 8 ? "," : "");
        logf("%s", line);
    }
}void replay_wall_report(double frames) {
    if (!wall_fine_on()) return;
    static int64_t last_early[10];
    {
        static const char* const step[10] = {"", "memory sync before", "readback refresh", "segment recordings begun", "init buffers begun",
                                             "dry loop", "what came before submitted", "its own segment", "waits and submits", "the end"};
        char line[500];
        int k = snprintf(line, sizeof line, "vk: a frame (fine, replay_handle_early's steps, ms):");
        for (int i = 1; i < 10; i++)
            k += snprintf(line + k, sizeof line - k, " %s %.2f%s", step[i], (rwall.early_ns[i] - last_early[i]) / frames / 1e6, i < 9 ? "," : "");
        for (int i = 0; i < 10; i++) last_early[i] = rwall.early_ns[i];
        logf("%s", line);
    }
    static ReplayWall last;
    const ReplayWall& n = rwall;
    const auto ms = [&](int64_t a, int64_t b) { return (a - b) / frames / 1e6; };
    const auto per = [&](int64_t a, int64_t b) { return (a - b) / frames; };
    logf("vk: a frame (fine, replay thread, wall): submissions %.2f ms (%.1f, %.0f draws); of them with 300 draws or more %.2f ms (%.2f, "
         "%.0f draws); replay_handle %.2f ms (%.1f): dry pass %.2f, segments' recording and wait %.2f (%.2f big), recorded whole here %.2f "
         "(%.1f); memory work %.2f, recordings ended %.2f",
         ms(n.submit_ns, last.submit_ns), per(n.submits, last.submits), per(n.draws, last.draws), ms(n.heavy_ns, last.heavy_ns),
         per(n.heavy_n, last.heavy_n), per(n.heavy_draws, last.heavy_draws), ms(n.handle_ns, last.handle_ns), per(n.handles, last.handles),
         ms(n.dry_ns, last.dry_ns), ms(n.seg_ns, last.seg_ns), per(n.big, last.big), ms(n.whole_ns, last.whole_ns), per(n.whole, last.whole),
         ms(n.mem_ns, last.mem_ns), ms(n.finish_ns, last.finish_ns));
    {
        static OrderWall ol;
        const OrderWall& o = owall;
        logf("vk: a frame (fine, order thread, locked passes): wall %.2f ms, cpu %.2f ms (%.1f passes, %.1f with work); of the replay "
             "thread's counters: submissions %.2f, dry pass %.2f, segments %.2f, whole here %.2f, memory work %.2f, recordings ended %.2f",
             ms(o.wall_ns, ol.wall_ns), ms(o.cpu_ns, ol.cpu_ns), per(o.passes, ol.passes), per(o.active, ol.active),
             ms(o.submit_ns, ol.submit_ns), ms(o.dry_ns, ol.dry_ns), ms(o.seg_ns, ol.seg_ns), ms(o.whole_ns, ol.whole_ns),
             ms(o.mem_ns, ol.mem_ns), ms(o.finish_ns, ol.finish_ns));
        ol = o;
        static int64_t l_qs_ns, l_qs_n, l_rw_ns, l_rw_n, l_seg_n, l_seg_cbs;
        const int64_t qs_ns = drvwall.qs_ns.load(), qs_n = drvwall.qs_n.load(), rw_ns = drvwall.rw_ns.load(), rw_n = drvwall.rw_n.load();
        const int64_t seg_n = drvwall.seg_n.load(), seg_cbs = drvwall.seg_cbs.load();
        logf("vk: a frame (fine, driver calls, all threads): queue submits %.1f (%.2f ms; of them %.1f segment submits for %.1f segments), slot waits "
             "%.1f (%.2f ms)", per(qs_n, l_qs_n), ms(qs_ns, l_qs_ns), per(seg_n, l_seg_n), per(seg_cbs, l_seg_cbs), per(rw_n, l_rw_n), ms(rw_ns, l_rw_ns));
        l_qs_ns = qs_ns, l_qs_n = qs_n, l_rw_ns = rw_ns, l_rw_n = rw_n, l_seg_n = seg_n, l_seg_cbs = seg_cbs;
    }
    last = n;
    op_cost_report(frames);
}

// ---- (stream SMALL1, RX_VK_SMALL_LOG=1) the command buffers recorded whole on the replay thread: how big, what in them, what they cost ----
// Logging only. Each command buffer that is one segment (under two segments' worth of draws and dispatches) is counted by its work
// (draws + dispatches): 0, 1-2, 3-7, 8-31, 32-127, 128 and over; with its ops (the stream's headers), the time of its dry pass and of its
// recording (wall), whether it ended at a wait; and the op kinds over all of them. Every 120 presents (replay_wall_report's turn).
bool small_log_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_SMALL_LOG");
        return e && atoi(e) != 0;
    }();
    return v;
}
struct SmallBucket {
    int64_t n = 0, work = 0, ops = 0, dry_ns = 0, rec_ns = 0, stops = 0;
};
SmallBucket small_b[6];
int64_t small_kinds[kOpKinds];
int64_t small_subs = 0, small_cbs_all = 0, small_cb_max = 0;
void small_count(const uint8_t* p, const uint8_t* stop, int64_t work, int64_t dry_ns, int64_t rec_ns) {
    const int b = work == 0 ? 0 : work <= 2 ? 1 : work <= 7 ? 2 : work <= 31 ? 3 : work <= 127 ? 4 : 5;
    SmallBucket& s = small_b[b];
    s.n++, s.work += work, s.dry_ns += dry_ns, s.rec_ns += rec_ns, s.stops += stop != nullptr;
    for (;;) {
        if (stop && p >= stop) break;
        nvn_op_hdr h;
        std::memcpy(&h, p, sizeof h);
        if (h.op == NOP_END || h.size < sizeof h) break;
        s.ops++;
        if (h.op < kOpKinds) small_kinds[h.op]++;
        p += h.size;
    }
}
std::string small_seq;   // (the command buffers' work in order: "12" a command buffer, "w" stopped at a wait, "|" a submission's end, "#" a new frame)
uint64_t small_seq_frame = ~0ull;
void small_seq_note(int64_t work, bool stopped) {
    if (texture_frame_no() != small_seq_frame) small_seq_frame = texture_frame_no(), small_seq += "# ";
    if (work < 0) {
        small_seq += "| ";
    } else {
        small_seq += std::to_string(work);
        if (stopped) small_seq += "w";
        small_seq += " ";
    }
    if (small_seq.size() > 4000) small_seq.erase(0, small_seq.size() - 2000);
}
bool small_prefix_on();   // (below: RX_VK_SMALL_PREFIX)
void small_log_report(double frames) {
    if (!small_log_on() && !small_prefix_on()) return;
    static SmallBucket last[6];
    static int64_t last_kinds[kOpKinds], l_subs, l_cbs;
    static const char* const nm[6] = {"0", "1-2", "3-7", "8-31", "32-127", "128+"};
    char line[700];
    int k = snprintf(line, sizeof line, "vk: a frame (small cbs, recorded whole; work = draws + dispatches):");
    double all_n = 0, all_ms = 0, all_dry = 0;
    for (int i = 0; i < 6; i++) {
        const SmallBucket d{small_b[i].n - last[i].n, small_b[i].work - last[i].work, small_b[i].ops - last[i].ops,
                            small_b[i].dry_ns - last[i].dry_ns, small_b[i].rec_ns - last[i].rec_ns, small_b[i].stops - last[i].stops};
        last[i] = small_b[i];
        all_n += d.n / frames, all_ms += d.rec_ns / frames / 1e6, all_dry += d.dry_ns / frames / 1e6;
        if (!d.n) continue;
        k += snprintf(line + k, sizeof line - k, " [work %s: %.1f cbs, %.1f work each, %.1f ops each, dry %.1f us, record %.1f us each, %.0f%% stopped]",
                      nm[i], d.n / frames, (double)d.work / d.n, (double)d.ops / d.n, d.dry_ns / 1e3 / d.n, d.rec_ns / 1e3 / d.n, 100.0 * d.stops / d.n);
    }
    logf("%s total %.1f cbs a frame, dry %.2f ms, record %.2f ms; submissions %.1f with %.1f command buffers each", line, all_n, all_dry,
         all_ms, (small_subs - l_subs) / frames, (small_subs - l_subs) ? (double)(small_cbs_all - l_cbs) / (small_subs - l_subs) : 0.0);
    l_subs = small_subs, l_cbs = small_cbs_all;
    if (small_prefix_on()) {
        static int64_t l_pn, l_pf, l_pu, l_pj, l_pm, l_pr;
        const int64_t pm = small_pre_mismatch.load(), pr = small_pre_recorded.load();
        logf("vk: a frame (RX_VK_SMALL_PREFIX): %.1f small command buffers left pending, %.1f recorded whole after all, %.1f given to a worker in %.1f jobs; "
             "%lld of the worker's recordings (%lld in all) had other draws and dispatches than their dry pass counted",
             (small_pend_n - l_pn) / frames, (small_pend_flushed - l_pf) / frames, (small_pend_used - l_pu) / frames, (small_pend_jobs - l_pj) / frames,
             (long long)(pm - l_pm), (long long)pr);
        l_pn = small_pend_n, l_pf = small_pend_flushed, l_pu = small_pend_used, l_pj = small_pend_jobs, l_pm = pm, l_pr = pr;
    }
    static int64_t l_ph[3];
    logf("vk: a frame (small cbs recorded whole, phases): setup + barrier %.3f ms, ops %.3f ms, end of pass + barrier %.3f ms",
         (small_phase_ns[0] - l_ph[0]) / frames / 1e6, (small_phase_ns[1] - l_ph[1]) / frames / 1e6, (small_phase_ns[2] - l_ph[2]) / frames / 1e6);
    for (int i = 0; i < 3; i++) l_ph[i] = small_phase_ns[i];
    struct Row { int op; int64_t n; };
    std::vector<Row> rows;
    for (int i = 0; i < kOpKinds; i++) {
        const int64_t n = small_kinds[i] - last_kinds[i];
        last_kinds[i] = small_kinds[i];
        if (n > 0) rows.push_back({i, n});
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.n > b.n; });
    char l2[700];
    int j = snprintf(l2, sizeof l2, "vk: a frame (small cbs' ops by kind):");
    for (size_t i = 0; i < rows.size() && i < 16 && j < (int)sizeof l2 - 60; i++)
        j += snprintf(l2 + j, sizeof l2 - j, " %s %.1f", kOpNames[rows[i].op], rows[i].n / frames);
    logf("%s", l2);
    logf("vk: small cbs, the command buffers of the last frames in order (work each; w: stopped at a wait; |: a submission's end; #: a new frame): %s",
         small_seq.size() > 900 ? small_seq.c_str() + (small_seq.size() - 900) : small_seq.c_str());
}

void ubo_check_refs(uint32_t op, const uint8_t* a, uint32_t avail);   // (HL_UBO_CHECK: below)

// (longshot 9027e7374) RX_VK_MESH_CONV=2: the scans after the game's barriers, by why each ended (mesh_conv.h Stop), and the ops that ended
// them (kStopOp), for the log's line every 120 frames
std::atomic<int64_t> st_mc_stops[mesh_conv::kStops];
std::atomic<int64_t> st_mc_stop_ops[64];
thread_local const uint8_t* mesh_rescan_at = nullptr;   // (the op the last scan ended at, with mesh draws after it: replay())
/// Right after a barrier of the game's (the pass ended, a full barrier recorded), or right after the op that ended the scan
/// before with indirect mesh draws after it (a counter's report, an event's wait, a dispatch, a copy: replay() once the op is
/// recorded): the indirect mesh draws from next up to the next barrier, the first op that may write buffer memory or the
/// stream's end, converted here at once (vk_draw.cpp mesh_conv_batch: after a full barrier, which leaves out itself after the
/// game's)
void mesh_conv_at_barrier(VkCommandBuffer cmd, const uint8_t* next, const uint8_t* end, bool after_op = false) {
    mesh_rescan_at = nullptr;
    if (!mesh_conv_batching()) return mesh_conv_batch(cmd, nullptr, 0);
    // (records no GPU write to buffer memory in stream order: state, binds, draws (one whose program writes memory drops the
    // batch as it is drawn: vk_draw.cpp), attachment clears (images), uniform updates (kept in the replay's list, written to
    // memory at the recording's end), counters' resets, render conditions (read on the CPU))
    static const uint32_t pass_ops[] = {NOP_BEGIN, NOP_JUMP, NOP_CALL, NOP_UPDATE_UB, NOP_SET_RT, NOP_CLEAR_COLOR, NOP_CLEAR_DS,
                                        NOP_VIEWPORTS, NOP_SCISSOR, NOP_DEPTH_RANGE, NOP_BIND_PROGRAM, NOP_BIND_STATE,
                                        NOP_BIND_VATTR, NOP_BIND_VSTREAM, NOP_BIND_VBUF, NOP_BIND_UBO, NOP_BIND_SSBO, NOP_BIND_TEX,
                                        NOP_BIND_SAMP, NOP_STENCIL, NOP_POLY_OFFSET, NOP_DRAW, NOP_DRAW_IDX, NOP_SET_TEX_POOL,
                                        NOP_SET_SAMP_POOL, NOP_COPY_STRIDE, NOP_BLEND_COLOR, NOP_BIND_IMG, NOP_RESET_COUNTER,
                                        NOP_DEPTH_CLAMP, NOP_RENDER_ENABLE, NOP_RASTER_DISCARD, NOP_RENDER_COND,
                                        NOP_PRIMITIVE_RESTART, NOP_BIND_BUFS, NOP_DRAW_INDIRECT, NOP_PUSH_CONST,
                                        NOP_UBO_CHECK, NOP_UBO_INLINE};
    static const mesh_conv::Ops ops{NOP_END, NOP_BARRIER, NOP_DRAW_MESH, pass_ops, sizeof pass_ops / sizeof pass_ops[0]};
    thread_local std::vector<mesh_conv::Item> items;
    thread_local uint32_t cut_by = 0;   // (the op the scan before this one ended at, for the log)
    uint32_t stop_op = 0;
    const uint8_t* at = nullptr;
    // (at most 1 MB of slots and 256 draws a batch: a quarter of the ring, so the batch never comes round onto itself)
    const mesh_conv::Stop why = mesh_conv::scan(ops, next, end, items, 1ull << 20, 256, &stop_op, &at);
    st_mc_stops[why].fetch_add(1, std::memory_order_relaxed);
    if (after_op && !items.empty()) st_mc_stop_ops[cut_by & 63].fetch_add((int64_t)items.size(), std::memory_order_relaxed);
    // (an op that may write memory ended it: scanned again once the op is recorded, from the op after it. Each op of the
    // stretch is walked once, however many such ops it has: the occlusion pass's counter reports, ~200 a frame)
    if (why == mesh_conv::kStopOp) mesh_rescan_at = at, cut_by = stop_op;
    mesh_conv_batch(cmd, items.data(), items.size());
}

// ---- (HeyListen, refactor WP3 step 1, RX_VK_DRAW_CAPTURE=1; off by default) the flat draw list and its comparison with the draws the
// existing path executes (gpu/vk/draw_capture.h has what is compared). The flat record of a draw is made where the stream is walked
// in order without recording (the dry pass, or the serial walk), by decoding the draw's payload here; the executed record is made from
// the arguments the path hands draw(). Both go to one store; the present compares them. Nothing else reads or changes anything ----
bool drawcap_on() {   // (RX_VK_DRAW_CAPTURE_KEY=1, step 2, also turns the capture on)
    static const bool on = [] {
        const char* e = getenv("RX_VK_DRAW_CAPTURE");
        return (e && atoi(e) != 0) || drawcap_key_on() || drawcap_lists_on() || drawcap_markset_on() || drawcap_front_unlocked_on() || drawcap_lookup_time_on() || drawcap_desccmp_on() || drawcap_progcache_on();
    }();
    return on;
}
drawcap::Store drawcap_store;
// ---- (HeyListen, refactor WP3 step 5, RX_VK_DRAW_CAPTURE_DRYREBUILD=1; off by default; compare only) what the dry pass makes, made again
// from the stream's record headers alone and compared: the stream positions of its points, its uniform updates (and their bytes) and
// the render conditions' places. What it cannot make that way is counted and logged (docs/draw-capture.md) ----
bool dryrb_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_DRAW_CAPTURE_DRYREBUILD");
        return e && atoi(e) != 0;
    }();
    return on;
}
std::atomic<int64_t> dryrb_passes{0}, dryrb_stopped{0}, dryrb_ops{0}, dryrb_work{0}, dryrb_points{0}, dryrb_point_bad{0}, dryrb_point_ub_bad{0},
    dryrb_point_cond_bad{0}, dryrb_ub{0}, dryrb_ub_bad{0}, dryrb_count_bad{0}, dryrb_cond{0}, dryrb_cond_bad{0}, dryrb_scan_ns{0},
    dryrb_dry_ns{0}, dryrb_copy_ns{0}, dryrb_copies{0}, dryrb_shown{0}, dryrb_cond_unrebuilt{0}, dryrb_part_ns[4], dryrb_part_n[4];   // (step 6: the dry pass's work ops by part: the occlusion counter, the written marks, the point section, all of the walk's ops of these kinds)
bool drawcap_is_draw(uint32_t op) { return op == NOP_DRAW || op == NOP_DRAW_IDX || op == NOP_DRAW_INDIRECT || op == NOP_DRAW_MESH; }
uint64_t drawcap_prog(const NvnState& s) {
    uint64_t h = drawcap::mix(1469598103934665603ull, s.has_prog);
    if (!s.has_prog) return h;
    h = drawcap::mix(h, s.prog.nstage), h = drawcap::mix(h, s.prog.serial);
    for (uint32_t i = 0; i < s.prog.nstage && i < 6; i++) h = drawcap::mix(h, s.prog.sd[i].data), h = drawcap::mix(h, s.prog.sd[i].control);
    return h;
}
uint64_t drawcap_pass(const NvnState& s) {
    uint64_t h = drawcap::mix(1469598103934665603ull, (uint64_t)(uint32_t)s.rt.n);
    for (int i = 0; i < s.rt.n && i < 8; i++) h = drawcap::mix(h, (uint64_t)(uintptr_t)s.rt.color[i]);
    return drawcap::mix(h, (uint64_t)(uintptr_t)s.rt.depth);
}
drawcap::Rec drawcap_rec(uint32_t op, const DrawArgs& d, const NvnState& s, uint64_t serial) {
    drawcap::Rec r;
    r.serial = serial, r.op = (int32_t)op, r.prog = drawcap_prog(s), r.pass = drawcap_pass(s);
    r.prim = d.prim, r.itype = d.itype, r.count = d.count, r.first = d.first, r.base_vertex = d.base_vertex;
    r.base_instance = d.base_instance, r.instances = d.instances, r.ibuf = d.ibuf, r.indirect = d.indirect, r.count_addr = d.count_addr;
    r.max = d.max, r.stride = d.stride, r.groups[0] = d.groups[0], r.groups[1] = d.groups[1], r.groups[2] = d.groups[2];
    r.first_task = d.first_task, r.indexed = d.indexed, r.mesh = d.mesh;
    r.enabled = s.render_enabled && !s.raster_discard;
    return r;
}
/// The walk without recording passes a draw: its flat record (its own decode of the payload)
std::atomic<int64_t> drawcap_resolves{0}, drawcap_memo_hits{0}, drawcap_resolve_ns{0};
// (step 3) why a kept answer did not stand, in the order the checks are made: 0 nothing kept, 1 the program object, 2 the targets, 3 the
// registrations, 4 the vertex inputs, 5 the textures of a stage the answer is read from, 6 a mesh draw after a plain one or the reverse
std::atomic<int64_t> drawcap_miss[7], drawcap_tex_stage[kNvnStages], drawcap_mask_kept{0};
/// (step 2) the program key at the draw's state: asked of program_for once, then kept while the program, the targets, the textures'
/// generations, the registrations and the vertex inputs stay (the bind: what draw() would look up again and again). (Step 3,
/// RX_VK_DRAW_CAPTURE_KEY_MASK=1) only the texture generations of the stages the program's answers are read from count
uint64_t drawcap_key_for(NvnState& s, bool mesh) {
    struct Memo {
        uint64_t prog = 0, pass = 0, reg = 0, key = 0;
        uint64_t tex_gen[kNvnStages] = {};
        uint32_t vattr[16] = {};
        uint32_t amask = ~0u;
        int nvattr = -1;
        bool mesh = false, on = false;
    };
    static thread_local Memo m;
    static const bool masked = drawcap_key_mask_on();
    const uint64_t prog = drawcap_prog(s), pass = drawcap_pass(s), reg = registrations_generation();
    int why = 0;
    bool tex_other = false;
    if (!m.on) why = 0;
    else if (m.mesh != mesh) why = 6;
    else if (m.prog != prog) why = 1;
    else if (m.pass != pass) why = 2;
    else if (m.reg != reg) why = 3;
    else if (m.nvattr != s.nvattr || std::memcmp(m.vattr, s.vattr, sizeof m.vattr)) why = 4;
    else {
        for (int k = 0; k < kNvnStages; k++)
            if (m.tex_gen[k] != s.tex_gen[k]) {
                const bool counts = !masked || (m.amask >> k & 1);
                drawcap_tex_stage[k].fetch_add(1, std::memory_order_relaxed);
                if (counts) why = 5;
                else tex_other = true;
            }
        if (!why && tex_other) drawcap_mask_kept.fetch_add(1, std::memory_order_relaxed);
    }
    if (m.on && !why) {
        drawcap_memo_hits.fetch_add(1, std::memory_order_relaxed);
        if (tex_other) std::memcpy(m.tex_gen, s.tex_gen, sizeof m.tex_gen);   // (the other stages' generations: kept up to date, they do not count)
        return m.key;
    }
    drawcap_miss[why].fetch_add(1, std::memory_order_relaxed);
    const auto t0 = std::chrono::steady_clock::now();
    uint32_t amask = ~0u;
    const uint64_t key = drawcap_resolve_key(s, mesh, &amask);
    drawcap_resolve_ns.fetch_add((int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(),
                                 std::memory_order_relaxed);
    drawcap_resolves.fetch_add(1, std::memory_order_relaxed);
    m.on = true, m.prog = prog, m.pass = pass, m.reg = reg, m.nvattr = s.nvattr, m.mesh = mesh, m.key = key, m.amask = amask;
    std::memcpy(m.tex_gen, s.tex_gen, sizeof m.tex_gen);
    std::memcpy(m.vattr, s.vattr, sizeof m.vattr);
    return key;
}
void drawcap_flat(uint32_t op, const uint8_t* a, uint32_t avail, NvnState& s, uint64_t serial) {
    DrawArgs da;
    switch (op) {
    case NOP_DRAW: {
        const auto d = payload<nvn_p_draw>(a, avail);
        da.prim = d.prim, da.first = d.first, da.count = d.count, da.base_instance = d.base_instance, da.instances = d.instances;
        break;
    }
    case NOP_DRAW_IDX: {
        const auto d = payload<nvn_p_draw_idx>(a, avail);
        da.prim = d.prim, da.indexed = true, da.itype = d.itype, da.count = d.count, da.base_vertex = d.base_vertex;
        da.base_instance = d.base_instance, da.instances = d.instances, da.ibuf = d.ibuf;
        break;
    }
    case NOP_DRAW_INDIRECT: {
        const auto d = payload<nvn_p_draw_indirect>(a, avail);
        da.prim = d.prim, da.indexed = d.indexed != 0, da.itype = d.itype, da.indirect = d.indirect, da.count_addr = d.count_addr;
        da.max = d.max, da.stride = d.stride, da.ibuf = d.ibuf;
        break;
    }
    default: {   // NOP_DRAW_MESH
        const auto d = payload<nvn_p_draw_mesh>(a, avail);
        da.mesh = true, da.groups[0] = d.y, da.groups[1] = 1, da.groups[2] = 1;
        if (d.kind == 0) da.first_task = d.x;
        da.indirect = d.indirect, da.count_addr = d.count_addr, da.max = d.max, da.stride = d.stride;
        break;
    }
    }
    drawcap::Rec rec = drawcap_rec(op, da, s, serial);
    if (drawcap_key_on() && rec.enabled) rec.key = drawcap_key_for(s, da.mesh);
    drawcap_store.add_flat(rec);
}
/// The existing path hands a draw to draw(): its executed record
void drawcap_exec(uint32_t op, const DrawArgs& da, const NvnState& s, uint64_t serial) {
    drawcap::Rec rec = drawcap_rec(op, da, s, serial);
    if (drawcap_key_on()) rec.key = drawcap_draw_key;   // (what draw() just found)
    if (drawcap_lists_on()) drawcap_observe(s, &rec.st, &rec.uni, rec.stc);   // (step 4)
    drawcap_store.add_exec(rec);
}
// ---- (step 4) the lists called into the stream: the walk without recording (not a worker) sees the host's marker before each copy and
// follows the copy's extent; the outermost list's draws are the stream numbers from its marker to its end ----
drawcap::ListMemory drawcap_list_mem;
drawcap::ListStats drawcap_list_stats;
struct DrawcapListWalk {
    struct Open {
        const uint8_t* end;
        bool outer;
        drawcap::ListExec l;
    };
    std::vector<Open> open;
    void enter(const uint8_t* at, uint32_t size, const uint8_t* a, uint32_t avail, uint64_t serial) {
        if (avail < sizeof(nvn_p_call_mark)) return;
        const auto k = payload<nvn_p_call_mark>(a, avail);
        Open o;
        o.end = at + size + k.bytes, o.outer = open.empty();
        o.l.id = drawcap::hash_bytes(at + size, (size_t)k.bytes, drawcap::mix(1469598103934665603ull, k.bytes)), o.l.s0 = serial;   // (by content: a list recorded again each frame is the same list; k.handle: not part of it)
        open.push_back(o);
    }
    void tick(const uint8_t* p, uint64_t serial) {
        while (!open.empty() && p >= open.back().end) {
            Open o = open.back();
            open.pop_back();
            if (o.outer) o.l.s1 = serial, drawcap_store.add_list(o.l);
        }
    }
    ~DrawcapListWalk() {
        tick((const uint8_t*)~(uintptr_t)0, occ_serial);   // (a list that reached the end of the walk)
    }
};
/// At a present: the frame's two lists compared, logged
void drawcap_frame_end(int64_t present) {
    static int64_t frames = 0, equal = 0, bad = 0, draws = 0, passes = 0, missing = 0, extra = 0, different = 0, pass_diff = 0, shown = 0;
    drawcap::Store::Frame fr = drawcap_store.take();
    if (drawcap_lists_on()) drawcap_list_mem.analyse(fr.lists, fr.exec, drawcap_list_stats);
    const drawcap::Result r = drawcap::compare(std::move(fr.flat), std::move(fr.exec));
    if (!r.flat_draws && !r.exec_draws && !r.missing && !r.extra && !r.disabled) return;
    frames++, draws += (int64_t)r.exec_draws, passes += (int64_t)r.exec_passes;
    if (r.equal()) equal++;
    else bad++, missing += (int64_t)r.missing, extra += (int64_t)r.extra, different += (int64_t)r.different, pass_diff += (int64_t)r.pass_diff;
    if (frames <= 6 || (!r.equal() && shown < 24) || frames % 120 == 0) {
        if (!r.equal()) shown++;
        logf("vk: drawcap: present %lld: flat %llu draws in %llu passes hash %016llx, executed %llu draws in %llu passes hash %016llx "
             "(%llu left out as disabled): %s%s%s",
             (long long)present, (unsigned long long)r.flat_draws, (unsigned long long)r.flat_passes, (unsigned long long)r.flat_hash,
             (unsigned long long)r.exec_draws, (unsigned long long)r.exec_passes, (unsigned long long)r.exec_hash,
             (unsigned long long)r.disabled, r.equal() ? "EQUAL" : "DIFFERENT (missing ", r.equal() ? "" : std::to_string(r.missing).c_str(),
             r.equal() ? "" : (std::string(", extra ") + std::to_string(r.extra) + ", different " + std::to_string(r.different) +
                               ", passes differing " + std::to_string(r.pass_diff) + "; first " + r.first + ")").c_str());
    }
    if (frames % 120 == 0 && drawcap_key_on()) {
        const double dn = (double)drawcap_draw_ns.load(), rn = (double)drawcap_resolve_ns.load();
        logf("vk: drawcap: program lookups: draw() %lld calls, %.1f ms (%.2f us each); the dry pass %lld resolves (%.2f us each, %.1f ms) and %lld kept answers: %.1f ms of %.1f ms (%.0f %%)",
             (long long)drawcap_draw_calls.load(), dn / 1e6, dn / 1e3 / std::max<int64_t>(1, drawcap_draw_calls.load()), (long long)drawcap_resolves.load(),
             rn / 1e3 / std::max<int64_t>(1, drawcap_resolves.load()), rn / 1e6, (long long)drawcap_memo_hits.load(), rn / 1e6, dn / 1e6, dn > 0 ? 100.0 * rn / dn : 0.0);
        {
            std::string pf;
            for (int b = 0; b < 5; b++) pf += " " + std::to_string((long long)drawcap_pf_n[b].load()) + "/" + std::to_string((long long)(drawcap_pf_ns[b].load() / 1000000)) + "ms";
            logf("vk: drawcap: draw()'s lookup taken apart: the lock %.1f ms; program_for calls by duration (<1us, <4, <16, <64, more) count/time:%s", (double)drawcap_lock_ns.load() / 1e6, pf.c_str());
        }
        std::string ts;
        for (int k = 0; k < kNvnStages; k++) ts += " " + std::to_string((long long)drawcap_tex_stage[k].load());
        logf("vk: drawcap: kept answers%s: %lld of %lld draws; why not (none kept, program, targets, registrations, vertex inputs, textures, a mesh draw after a plain one or the reverse): %lld %lld %lld %lld %lld %lld %lld; "
             "stage texture changes by stage:%s; kept through other stages' changes %lld", drawcap_key_mask_on() ? " (stage mask)" : "",
             (long long)drawcap_memo_hits.load(), (long long)(drawcap_memo_hits.load() + drawcap_resolves.load()), (long long)drawcap_miss[0].load(),
             (long long)drawcap_miss[1].load(), (long long)drawcap_miss[2].load(), (long long)drawcap_miss[3].load(), (long long)drawcap_miss[4].load(),
             (long long)drawcap_miss[5].load(), (long long)drawcap_miss[6].load(), ts.c_str(), (long long)drawcap_mask_kept.load());
    }
    if (frames % 120 == 0 && drawcap_progcache_on()) logf("vk: drawcap: dry-pass marks: %s", drawcap_markskip_report().c_str());
    if (frames % 120 == 0 && drawcap_desccmp_on()) logf("vk: drawcap: %s", drawcap_desc_report().c_str());
    if (frames % 120 == 0 && (drawcap_markset_on() || drawcap_front_unlocked_on() || drawcap_lookup_time_on())) {
        if (drawcap_markset_on() || drawcap_front_unlocked_on() || drawcap_lookup_time_on())
            logf("vk: drawcap: program lookups of draw(): %lld calls, %.1f ms (%.2f us each), the lock %.1f ms", (long long)drawcap_draw_calls.load(), drawcap_draw_ns.load() / 1e6,
                 drawcap_draw_ns.load() / 1e3 / (double)std::max<int64_t>(1, drawcap_draw_calls.load()), drawcap_lock_ns.load() / 1e6);
        logf("vk: drawcap: dry-pass marks: %s", drawcap_markset_report().c_str());
        logf("vk: drawcap: dry-pass marks: %s", drawcap_markskip_report().c_str());
    }
    if (frames % 120 == 0 && drawcap_lists_on()) {
        const drawcap::ListStats& l = drawcap_list_stats;
        const double dr = (double)std::max<uint64_t>(1, l.draws), in = (double)std::max<uint64_t>(1, l.in_lists);
        logf("vk: drawcap: lists (the last %llu frames): %.1f lists and %.0f of %.0f draws (%.0f %%) a frame came from lists called into the stream; "
             "against the list's last execution, by draws: first time %.1f %%, unchanged %.1f %%, only its uniform data changed %.1f %%, other state changed %.1f %%; "
             "by lists: first %llu, unchanged %llu, uniform only %llu, state %llu",
             (unsigned long long)l.frames, (double)l.lists / l.frames, (double)l.in_lists / l.frames, (double)l.draws / l.frames, 100.0 * l.in_lists / dr,
             100.0 * l.first_d / in, 100.0 * l.same_d / in, 100.0 * l.uni_d / in, 100.0 * l.state_d / in,
             (unsigned long long)l.first_l, (unsigned long long)l.same_l, (unsigned long long)l.uni_l, (unsigned long long)l.state_l);
        logf("vk: drawcap: of the %.1f %% of draws in lists whose state changed, the draws in lists where changed: textures and samplers %.1f %%, vertex inputs %.1f %%, "
             "fixed-function and targets %.1f %%, storage buffers %.1f %%, texture registrations %.1f %%, uniform sizes %.1f %% (of all draws in lists)",
             100.0 * l.state_d / in, 100.0 * l.part_d[0] / in, 100.0 * l.part_d[1] / in, 100.0 * l.part_d[2] / in, 100.0 * l.part_d[3] / in,
             100.0 * l.part_d[4] / in, 100.0 * l.part_d[5] / in);
        drawcap_list_stats = drawcap::ListStats{};   // (each line is the last 120 frames)
    }
    if (frames % 120 == 0)
        logf("vk: drawcap: %lld frames compared, %lld equal, %lld not; %.0f draws and %.1f passes a frame; missing %lld, extra %lld, different %lld, "
             "passes differing %lld", (long long)frames, (long long)equal, (long long)bad, (double)draws / frames, (double)passes / frames,
             (long long)missing, (long long)extra, (long long)different, (long long)pass_diff);
}

void replay(VkCommandBuffer& cmd, NvnState& s, const uint8_t* p, const uint8_t* end = nullptr) {
    const Mode mode = rmode;
    const bool dry = mode == Mode::Dry, worker = mode == Mode::Worker;
    OpTimer op_timer(dry, worker);
    DrawcapListWalk list_walk;   // (WP3 step 4: unused unless RX_VK_DRAW_CAPTURE_LISTS=1)
    if (!dry) mesh_rescan_at = nullptr, mesh_conv_batch(cmd, nullptr, 0);   // (RX_VK_MESH_CONV=2: no batch or rescan carries over from another stretch)
    for (;;) {
        if (p == end) return;
        nvn_op_hdr h;
        std::memcpy(&h, p, sizeof h);
        if (op_timer.on) op_timer.at(h.op);
        const uint8_t* a = p + 8;
        const uint32_t avail = h.size - 8;
        if (!worker && drawcap_lists_on()) {   // (WP3 step 4)
            list_walk.tick(p, occ_serial);
            if (h.op == NOP_CALL) list_walk.enter(p, h.size, a, avail, occ_serial);
        }
        // (the part's end maybe_split asked for: here, right before a draw with a vertex stage that will be recorded, so that the next
        // part begins with it and not with a mesh draw or a dispatch)
        if (!dry && !worker && part_end_wanted && (h.op == NOP_DRAW || h.op == NOP_DRAW_IDX || h.op == NOP_DRAW_INDIRECT) &&
            s.render_enabled && !s.raster_discard)
            split_part(cmd);
        if (!worker && ubo_check_on()) ubo_check_refs(h.op, a, avail);
        switch (h.op) {
        case NOP_END: return;
        case NOP_BEGIN:
            if (!worker && ubo_check_on()) ubo_check_begin_cmd();
            // (HL_UBO_INLINE: an inline slot's bytes live in the recording that bound them, which may be freed once its
            // submission is replayed; a later recording that draws without binding the slot again reads it by address,
            // as before. Every mode: a worker's segment may cross into the next recording)
            for (int st = 0; st < kNvnStages; st++)
                for (int i = 0; i < 16; i++)
                    if (s.ubo_bytes[st][i]) s.ubo_bytes[st][i] = nullptr, s.ubo_bytes_n[st][i] = 0, s.bind_gen++;
            break;
        case NOP_JUMP: case NOP_CALL: break;
        case NOP_UBO_CHECK: {   // (HL_UBO_CHECK: vk_ubo_check.cpp; the replay thread's pass only, each record once)
            if (worker || !ubo_check_on()) break;
            const auto k = payload<nvn_p_ubo_check>(a, avail);
            bool updated = false;
            for (const UbUpdate& u : ub_updates)
                if (u.dst < k.addr + k.size && k.addr < u.dst + u.bytes.size()) { updated = true; break; }
            ubo_check_bind(k, updated);
            break;
        }
        // ---- memory the stream writes: on the GPU timeline ----
        case NOP_SIGNAL_EVENT: {
            if (!worker) {   // (in stream order: the replay thread's pass)
                const auto e = payload<nvn_p_signal>(a, avail);
                ev_cpu_apply();
                auto it = ev_values.find(e.gpu);
                uint32_t old = it != ev_values.end() ? it->second : 0;
                if (it == ev_values.end()) host->gpu_read(e.gpu, &old, 4);
                ev_values[e.gpu] = e.mode == NVN_EVENT_SIGNAL_MODE_ADD ? old + e.value : e.value;
            }
            if (dry) break;
            const auto e = payload<nvn_p_signal>(a, avail);
            uint32_t v = e.value;
            if (e.mode == NVN_EVENT_SIGNAL_MODE_ADD) {   // (the add on the CPU's view: events are few and in order)
                uint32_t old = 0;
                host->gpu_read(e.gpu, &old, 4);
                v = old + e.value;
            }
            end_pass(cmd);
            GprofSpan gp(cmd, "event signal (barrier, write, barrier)");
            full_barrier(cmd);
            gpu_write(cmd, e.gpu, &v, 4);
            break;
        }
        case NOP_WAIT_EVENT: {   // (a wait for an event another queue's work signals: submit_job orders them)
            if (worker) break;
            const auto w = payload<nvn_p_wait_event>(a, avail);
            ev_cpu_apply();
            const uint32_t have = event_value_in(ev_values, w.gpu);
            if (event_wait_met(have, w.mode, w.value)) {
                st_waits_met++;
            } else if (suspend_ok) {   // (on once that work is replayed; a dry pass: its part up to here)
                suspend_at = p;
                return;
            } else {
                st_waits_unmet++;
                static int logged;
                if (logged++ < 20 || st_waits_unmet % 5000 == 0)
                    logf("vk: a wait not met in replay order: event %#llx wants %s %u, has %u (submit %llu; %lld met, %lld "
                         "not)", (unsigned long long)w.gpu, w.mode == 0 ? "==" : ">=", w.value, have,
                         (unsigned long long)st_submits, (long long)st_waits_met, (long long)st_waits_unmet);
            }
            break;
        }
        case NOP_REPORT_COUNTER: {
            if (worker) break;   // (written by the dry pass, in stream order)
            const auto c = payload<nvn_p_counter>(a, avail);
            const bool flag_written = (c.type & NVN_COUNTER_WRITTEN) != 0;   // (a clear flag: nvn_native.c wrote it as it was recorded)
            const bool samples = (uint32_t)c.type == NVN_COUNTER_TYPE_SAMPLES_PASSED;
            // (timestamps on the guest tick clock in counter ticks (19.2 MHz, nvnDeviceGetTimestampInNanoseconds
            // converts), the replay's time; occlusion counts grow with every draw, as in the WebGPU renderer)
            // (the GPU's time as the game measures it: from the frame's present on, at RX_VK_TS_SCALE (default 0.1)
            // times the real clock. The reports are written as the replay records them, so the real clock gave the
            // replay's time and its lag, not the GPU's: MKW's dynamic resolution moved every frame (each new size a
            // new set of ~20 render targets, re-registered textures, 20-25 ms of replay a frame) and kept low. The
            // GPU takes 6-7 ms a frame at the resolution it then holds. RX_VK_TS_SCALE=1: the real clock;
            // RX_VK_TS_GLOBAL=1: scaled from the start, not from each present.)
            static const double ts_scale = getenv("RX_VK_TS_SCALE") ? atof(getenv("RX_VK_TS_SCALE")) : 0.1;
            static const bool ts_global = getenv("RX_VK_TS_GLOBAL") != nullptr;
            static uint64_t ts_base = 0;
            uint64_t ns = host->ticks() * 32;
            if (ts_scale != 1.0) {
                const uint64_t base = ts_global ? (ts_base ? ts_base : (ts_base = ns)) : std::min(ns, ts_anchor_ns ? ts_anchor_ns : ns);
                ns = base + (uint64_t)((double)(ns - base) * ts_scale);
            }
            // (hookshot) Every samples-passed report reads 4096: everything visible. The count of 16 a draw since the reset went
            // up and down from frame to frame, and OoT's sun visibility followed it: for one frame in ~70 the sunlight left the
            // ground and the haze brightened over the whole picture (one-frame flicker, most of it at load-in; 30-52 per 2,700
            // frames in Kokiri, 4-6 with this, RX 7900 GRE). RX_VK_OCC_FIXED=<n>: that value; -1: the per-draw count as before
            static const int64_t occ_fixed = getenv("RX_VK_OCC_FIXED") ? atoll(getenv("RX_VK_OCC_FIXED")) : 4096;
            uint64_t count = samples ? (occ_fixed >= 0 ? (uint64_t)occ_fixed : s.samples_passed) : 0;
            // (TICK-033, RX_VK_OCC_REAL: measured beside it, and with modes 2 and 3 the last measured count of this address)
            if (samples && !flag_written && occ_mode()) count = occ_report(c.addr, occ_win_lo, occ_serial, rec_value_now, count, s.has_prog ? s.prog.serial : 0);
            const uint64_t rec[2] = {count, ns * 12 / 625};
            if (dump_on())
                logf("vk: dump-op %03d REPORT_COUNTER type %d at %#llx: %llu", dump_seq(), (int)c.type,
                     (unsigned long long)c.addr, (unsigned long long)rec[0]);
            // (written now, in stream order, not on the GPU timeline: SetRenderEnableConditional reads these words at
            // replay time, and MKW gates clears with them as TOTK does (the CPU writes 1 to ask for a clear, the report
            // after the clear resets it). A GPU-timeline write left the 1 in place for the stream's later conditions on
            // the same words, depending on how far the GPU was: extra clears of the HDR target, black frames at random;
            // and its late write could undo the game's next request. No pass ends for it either.)
            if (flag_written) host->gpu_write(c.addr + 8, rec + 1, 8);
            else host->gpu_write(c.addr, rec, sizeof rec);
            memory_cpu_owned(host->gpu_guest(c.addr), sizeof rec);   // (vk_memory.cpp: kept out of the mirrors' write-backs)
            break;
        }
        case NOP_RESET_COUNTER: {
            const auto c = payload<nvn_p_counter>(a, avail);
            if (c.type == NVN_COUNTER_TYPE_SAMPLES_PASSED) {
                s.samples_passed = 0;
                if (!worker) occ_win_lo = occ_serial;
            }
            break;
        }
        case NOP_COPY_B2B: {
            if (dry) break;
            ParLock lk;
            const auto c = payload<nvn_p_copy_bb>(a, avail);
            BufferRef src = gpu_buffer_bind(c.src, c.size, false), dst = gpu_buffer_bind(c.dst, c.size, true);
            {   // (RX_VK_WATCH_RANGE=<lo>:<hi>: buffer copies into it or out of it, 400 lines)
                static const std::pair<uint64_t, uint64_t> range = [] {
                    unsigned long long lo = 0, hi = 0;
                    if (const char* e = getenv("RX_VK_WATCH_RANGE")) sscanf(e, "%llx:%llx", &lo, &hi);
                    return std::pair<uint64_t, uint64_t>{lo, hi};
                }();
                static int logged;
                const bool hit = range.second && ((c.dst < range.second && c.dst + c.size > range.first) ||
                                                  (c.src < range.second && c.src + c.size > range.first));
                if (hit && logged++ < 400)
                    logf("vk: watch range buffer copy %#llx -> %#llx (%#llx bytes): source %s, destination %s", (unsigned long long)c.src,
                         (unsigned long long)c.dst, (unsigned long long)c.size, src ? "bound" : "NOT bound",
                         dst ? "bound" : "NOT bound (on the CPU)");
            }
            end_pass(cmd);
            GprofSpan gp(cmd, "copy buffer->buffer (with its barriers)");
            gp.bytes = c.size;
            full_barrier(cmd);
            if (src && dst) {
                const VkBufferCopy r{src.offset, dst.offset, c.size};
                vkCmdCopyBuffer(cmd, src.buffer, dst.buffer, 1, &r);
                const uint64_t guest = host->gpu_guest(c.dst);
                if (guest) memory_stamp_gpu(guest, c.size);
            } else {   // (outside the pools: on the CPU)
                for (uint64_t done = 0; done < c.size;) {
                    uint8_t buf[65536];
                    const uint64_t k = std::min<uint64_t>(sizeof buf, c.size - done);
                    if (!host->gpu_read(c.src + done, buf, k) || !host->gpu_write(c.dst + done, buf, k)) break;
                    done += k;
                }
            }
            full_barrier(cmd);
            break;
        }
        case NOP_CLEAR_BUF: {   // (hookshot) nvnCommandBufferClearBuffer: on the GPU in order, as a buffer copy
            const auto c0 = payload<nvn_p_clear_buf>(a, avail);
            // (the small ones are the counters the reports and conditions use, which happen here on the CPU in stream order. Left
            // to the GPU, a clear earlier in the stream reached guest memory after a later report and wiped it, as far as the GPU
            // was behind: lights and whole rooms switched off by their conditions for a frame. RX_VK_CLEAR_CPU_MAX=0: on the GPU)
            static const uint64_t cpu_max = getenv("RX_VK_CLEAR_CPU_MAX") ? (uint64_t)atoll(getenv("RX_VK_CLEAR_CPU_MAX")) : 256;
            const bool in_stream = c0.size && c0.size <= cpu_max;
            if (in_stream && !worker) {
                uint32_t words[64];
                for (auto& w : words) w = c0.value;
                host->gpu_write(c0.dst, words, std::min<uint64_t>(c0.size, sizeof words));   // (hookshot: not past words)
            }
            if (dry) break;
            ParLock lk;
            const auto c = c0;
            if (!c.size) break;
            BufferRef dst = gpu_buffer_bind(c.dst, c.size, true);
            {   // (EvilOOT: RX_VK_WATCH_RANGE, the clears into it too)
                unsigned long long lo = 0, hi = 0;
                static const char* e = getenv("RX_VK_WATCH_RANGE");
                if (e) sscanf(e, "%llx:%llx", &lo, &hi);
                static int logged;
                if (hi && c.dst < hi && c.dst + c.size > lo && logged++ < 400)
                    logf("vk: watch range buffer clear %#llx (%#llx bytes) to %#x: %s", (unsigned long long)c.dst,
                         (unsigned long long)c.size, (unsigned)c.value, dst ? "on the GPU" : "NOT bound");
            }
            end_pass(cmd);
            GprofSpan gp(cmd, "clear buffer (with its barriers)");
            gp.bytes = c.size;
            full_barrier(cmd);
            if (dst && !(dst.offset & 3) && !(c.size & 3)) {
                vkCmdFillBuffer(cmd, dst.buffer, dst.offset, c.size, c.value);
                const uint64_t guest = host->gpu_guest(c.dst);
                if (guest && !in_stream) memory_stamp_gpu(guest, c.size);
            } else if (!in_stream) {   // (outside the pools or unaligned: on the CPU)
                uint32_t buf[1024];
                for (auto& w : buf) w = c.value;
                for (uint64_t done = 0; done < c.size;) {
                    const uint64_t k = std::min<uint64_t>(sizeof buf, c.size - done);
                    if (!host->gpu_write(c.dst + done, buf, k)) break;
                    done += k;
                }
            }
            full_barrier(cmd);
            break;
        }
        case NOP_COPY_B2T: if (!dry) { ParLock lk; copy_b2t(cmd, s, payload<nvn_p_copy_bt>(a, avail), true); } break;
        case NOP_COPY_T2B: if (!dry) { ParLock lk; copy_b2t(cmd, s, payload<nvn_p_copy_bt>(a, avail), false); } break;
        case NOP_COPY_T2T: {
            ParLock lk;
            if (dry) dry_mark_copy_target(payload<nvn_p_copy_tt>(a, avail));
            else copy_t2t(cmd, s, payload<nvn_p_copy_tt>(a, avail));
            break;
        }
        case NOP_CLEAR_TEX: if (!dry) { ParLock lk; clear_tex(cmd, s, payload<nvn_p_clear_tex>(a, avail)); } break;
        case NOP_UPDATE_UB: {
            if (worker) {   // (appended by the dry pass: the draws after it read it from here on)
                ub_limit++, ub_gen++;
                break;
            }
            const auto u = payload<nvn_p_update_ub>(a, avail);
            if (dump_on() && u.size && u.size <= avail - sizeof u) {   // (in a dump: each update, its first words)
                float f[12] = {};
                std::memcpy(f, a + sizeof u, std::min<size_t>(sizeof f, u.size));
                logf("vk: dump-op %03d UPDATE_UB %#llx +%#x: %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g", dump_seq(),
                     (unsigned long long)u.dst, (unsigned)u.size, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11]);
            }
            if (u.size && u.size <= avail - sizeof u) {
                UbUpdate up{rec_value_now, u.dst, std::vector<uint8_t>(a + sizeof u, a + sizeof u + u.size)};
                UbGrowGuard ug;   // (TICK-056: segments read the list meanwhile, RX_VK_SEG_EARLY)
                ub_updates.push_back(std::move(up));
                ub_list_epoch.fetch_add(1, std::memory_order_relaxed);
                ub_gen++;
                st_ub_updates++;
                if (ubo_check_on()) {   // (HL_UBO_CHECK: an update into a range bound already, which a copy at the bind misses)
                    bool hit = false;
                    for (int st = 0; st < kNvnStages && !hit; st++)
                        for (int i = 0; i < 16 && !hit; i++)
                            hit = s.ubo[st][i].addr && u.dst < s.ubo[st][i].addr + s.ubo[st][i].size && s.ubo[st][i].addr < u.dst + u.size;
                    if (hit) ubo_check_update_into_bound();
                }
            }
            break;
        }
        // ---- state ----
        case NOP_SET_RT: s.rt = payload<nvn_p_set_rt>(a, avail), s.rt_serial++; break;
        case NOP_VIEWPORTS: {
            const auto v = payload<nvn_p_viewports>(a, avail);
            for (int i = 0; i < v.n && v.first + i < 16; i++) std::memcpy(s.viewport[v.first + i], v.v[i], 16);
            break;
        }
        case NOP_SCISSOR: {
            const auto c = payload<nvn_p_scissor>(a, avail);
            s.scissor[0] = c.x, s.scissor[1] = c.y, s.scissor[2] = c.w, s.scissor[3] = c.h;
            break;
        }
        case NOP_DEPTH_RANGE: {
            const auto d = payload<nvn_p_depth_range>(a, avail);
            s.depth_near = d.n, s.depth_far = d.f;
            break;
        }
        case NOP_BIND_PROGRAM: {
            const auto b = payload<nvn_p_bind_program>(a, avail);
            // (the same program bound again: its descriptors already stand)
            const bool same = b.prog && s.has_prog ? std::memcmp(&s.prog, b.prog, sizeof s.prog) == 0 : !b.prog && !s.has_prog;
            if (!same) s.bind_gen++;
            if (b.prog) s.prog = *b.prog;
            s.has_prog = b.prog != nullptr && b.prog->nstage > 0;
            break;
        }
        case NOP_BIND_STATE: {
            const auto b = payload<nvn_p_bind_state>(a, avail);
            switch (b.kind) {
            case 0: {
                nvn_blend_st st;
                std::memcpy(&st, b.bytes, sizeof st);
                s.blend[st.target & 7] = st;
                break;
            }
            case 1: std::memcpy(&s.color, b.bytes, sizeof s.color); break;
            case 2: std::memcpy(&s.chmask, b.bytes, sizeof s.chmask); break;
            case 3: std::memcpy(&s.ms, b.bytes, sizeof s.ms); break;
            case 4: std::memcpy(&s.poly, b.bytes, sizeof s.poly); break;
            case 5: std::memcpy(&s.ds, b.bytes, sizeof s.ds); break;
            default: break;
            }
            break;
        }
        case NOP_BIND_VATTR: {
            const auto v = payload<nvn_p_bind_vattr>(a, avail);
            std::memset(s.vattr, 0, sizeof s.vattr);
            for (int i = 0; i < v.n && i < 16; i++) s.vattr[i] = v.st[i];
            s.nvattr = std::min(v.n, 16);
            break;
        }
        case NOP_BIND_VSTREAM: {
            const auto v = payload<nvn_p_bind_vstream>(a, avail);
            for (int i = 0; i < v.n && i < 16; i++) s.vstream[i] = v.st[i];
            break;
        }
        case NOP_BIND_VBUF: {
            const auto v = payload<nvn_p_bind_vbuf>(a, avail);
            for (int i = 0; i < v.n && v.first + i < 16; i++) s.vbuf[v.first + i] = v.r[i];
            break;
        }
        case NOP_BIND_BUFS: {
            auto b = payload<nvn_p_bind_bufs>(a, avail);
            // (deferred binds: the ranges as the game's array held them at the submit, which the host copied into
            // the recording then (nvn_native.c resolve_deferred). Read again here, at the replay, the array was
            // often the next frame's already (MKW refills it as soon as the submit returns): the terrain patches
            // took other patches' placements (holes in the far terrain, the minimap's triangles). RX_VK_DEFERRED_LATE=1:
            // read at the replay, as before.)
            {   // (EvilOOT, RX_VK_LOG_DEFERRED=1: compute's deferred binds, as at the submit and as the array holds them now)
                static const bool on = getenv("RX_VK_LOG_DEFERRED") != nullptr;
                static std::atomic<int> told{0};
                if (on && b.src && b.stage == 5 && told < 400) {
                    NVNbufferRange now[16]{};
                    const int n = std::clamp(b.n, 0, 16);
                    host->gpu_read(b.src, now, (uint64_t)n * sizeof(NVNbufferRange));
                    for (int i = 0; i < n && told < 400; i++, told++)
                        logf("vk: deferred %s stage 5 slot %d (array %#llx): submit %#llx+%#llx, now %#llx+%#llx%s", b.ssbo ? "ssbo" : "ubo",
                             b.first + i, (unsigned long long)b.src, (unsigned long long)b.r[i].address, (unsigned long long)b.r[i].size,
                             (unsigned long long)now[i].address, (unsigned long long)now[i].size,
                             now[i].address != b.r[i].address || now[i].size != b.r[i].size ? "  DIFFERS" : "");
                }
            }
            if (b.src && deferred_late()) {
                const int n = std::clamp(b.n, 0, 16);
                std::memset(b.r, 0, sizeof b.r);
                host->gpu_read(b.src, b.r, (uint64_t)n * sizeof(NVNbufferRange));
            }
            for (int i = 0; i < b.n && i < 16; i++) {
                const int index = b.first + i;
                if (b.stage < 0 || b.stage >= kNvnStages || index < 0 || index >= 16) continue;
                {
                    static const bool on = getenv("RX_VK_LOG_MESH_BINDS") != nullptr;
                    static std::atomic<int> told{0};
                    if (on && b.stage >= 6 && b.r[i].size != 0x100 && told++ < 300)
                        logf("vk: bind (many) %s stage %d index %d addr %#llx size %#llx", b.ssbo ? "ssbo" : "ubo", b.stage, index,
                             (unsigned long long)b.r[i].address, (unsigned long long)b.r[i].size);
                }
                nvn_p_bind_buf& u = (b.ssbo ? s.ssbo : s.ubo)[b.stage][index];
                if (!buf_unchanged(u.stage, u.index, u.addr, u.size, b.stage, index, b.r[i].address, b.r[i].size)) {
                    s.bind_gen++;
                    if (b.ssbo) s.ssbo_gen[b.stage] = s.bind_gen;
                }
                u.stage = b.stage, u.index = index, u.addr = b.r[i].address, u.size = b.r[i].size;
                if (!b.ssbo && s.ubo_bytes[b.stage][index])   // (by address again: HL_UBO_INLINE's bytes go)
                    s.ubo_bytes[b.stage][index] = nullptr, s.ubo_bytes_n[b.stage][index] = 0, s.bind_gen++;
            }
            break;
        }
        case NOP_BIND_UBO: case NOP_BIND_SSBO: {
            const auto b = payload<nvn_p_bind_buf>(a, avail);
            if (b.stage >= kNvnStages) log_stage_bind(h.op, b.stage);
            {   // (hookshot) RX_VK_LOG_MESH_BINDS=1: what the game binds to the task and mesh stages, 80 lines
                static const bool on = getenv("RX_VK_LOG_MESH_BINDS") != nullptr;
                static std::atomic<int> told{0};
                if (on && b.stage >= 6 && b.size != 0x100 && told++ < 300)
                    logf("vk: bind %s stage %d index %d addr %#llx size %#llx", h.op == NOP_BIND_UBO ? "ubo" : "ssbo", b.stage, b.index,
                         (unsigned long long)b.addr, (unsigned long long)b.size);
            }
            if (b.stage >= 0 && b.stage < kNvnStages && b.index >= 0 && b.index < 16) {
                nvn_p_bind_buf& u = (h.op == NOP_BIND_UBO ? s.ubo : s.ssbo)[b.stage][b.index];
                if (!buf_unchanged(u.stage, u.index, u.addr, u.size, b.stage, b.index, b.addr, b.size)) {
                    s.bind_gen++;
                    if (h.op == NOP_BIND_SSBO) s.ssbo_gen[b.stage] = s.bind_gen;
                }
                u = b;
                if (h.op == NOP_BIND_UBO && s.ubo_bytes[b.stage][b.index]) {   // (by address again: HL_UBO_INLINE's bytes go)
                    s.ubo_bytes[b.stage][b.index] = nullptr, s.ubo_bytes_n[b.stage][b.index] = 0;
                    s.bind_gen++;
                }
            }
            break;
        }
        case NOP_UBO_INLINE: {   // (HL_UBO_INLINE: the bind, and its block's bytes for the descriptor; every mode, as a state record)
            const auto b = payload<nvn_p_ubo_inline>(a, avail);
            if (b.stage < 0 || b.stage >= kNvnStages || b.index < 0 || b.index >= 16 || b.n > avail - sizeof b) break;
            const uint8_t* bytes = a + sizeof b;
            nvn_p_bind_buf& u = s.ubo[b.stage][b.index];
            const uint8_t* had = s.ubo_bytes[b.stage][b.index];
            const bool same = buf_unchanged(u.stage, u.index, u.addr, u.size, b.stage, b.index, b.addr, b.size) && had &&
                              s.ubo_bytes_n[b.stage][b.index] == b.n && (had == bytes || std::memcmp(had, bytes, b.n) == 0);
            if (!same) s.bind_gen++;   // (other bytes: the descriptors are built again)
            u.stage = b.stage, u.index = b.index, u.addr = b.addr, u.size = b.size;
            s.ubo_bytes[b.stage][b.index] = bytes, s.ubo_bytes_n[b.stage][b.index] = b.n;
            break;
        }
        case NOP_BIND_TEX: case NOP_BIND_SAMP: case NOP_BIND_IMG: {
            nvn_p_bind_handles b;
            std::memset(&b, 0, sizeof b);
            std::memcpy(&b, a, std::min<size_t>(sizeof b, h.size - 8));
            if (b.src && deferred_late()) {   // (deferred: the handles as of the submit, as the ranges above)
                const int n = std::clamp(b.n, 0, 32);
                std::memset(b.h, 0, sizeof b.h);
                host->gpu_read(b.src, b.h, (uint64_t)n * 8);
            }
            if (b.stage >= kNvnStages) log_stage_bind(h.op, b.stage);
            if (b.stage < 0 || b.stage >= kNvnStages || b.first < 0) break;
            uint64_t* to = h.op == NOP_BIND_TEX ? s.tex[b.stage] : h.op == NOP_BIND_SAMP ? s.samp[b.stage] : s.img[b.stage];
            const int lim = h.op == NOP_BIND_IMG ? 32 : 128;
            int n = 0;
            while (n < b.n && b.first + n < lim) n++;
            if (!handles_unchanged(to + b.first, b.h, n)) {   // (the same handles: the draw keeps its descriptors)
                s.bind_gen++;
                s.tex_gen[b.stage] = s.bind_gen;
            }
            for (int k = 0; k < n; k++) to[b.first + k] = b.h[k];
            break;
        }
        case NOP_STENCIL: {
            const auto st = payload<nvn_p_stencil>(a, avail);
            for (int f = 0; f < 2; f++) {
                if (!(st.face & (1 << f))) continue;
                if (st.which == 0) s.stencil_value_mask[f] = (uint32_t)st.value_mask;
                else if (st.which == 1) s.stencil_mask[f] = (uint32_t)st.mask;
                else s.stencil_ref[f] = (uint32_t)st.ref;
            }
            break;
        }
        case NOP_POLY_OFFSET: {
            const auto o = payload<nvn_p_poly_offset>(a, avail);
            s.poly_offset[0] = o.factor, s.poly_offset[1] = o.units, s.poly_offset[2] = o.clamp;
            break;
        }
        case NOP_BLEND_COLOR: std::memcpy(s.blend_color, payload<nvn_p_blend_color>(a, avail).rgba, 16); break;
        case NOP_PRIMITIVE_RESTART: {
            const auto r = payload<nvn_p_restart>(a, avail);
            s.restart = r.enable != 0, s.restart_index = (uint32_t)r.index;
            break;
        }
        case NOP_DEPTH_CLAMP: s.depth_clamp = payload<nvn_p_flag>(a, avail).value != 0; break;
        case NOP_RASTER_DISCARD: s.raster_discard = payload<nvn_p_flag>(a, avail).value != 0; break;
        case NOP_RENDER_ENABLE:
            s.render_enabled = payload<nvn_p_flag>(a, avail).value != 0;
            if (occ_mode() == 6) cond_enable_gate_end(dry, worker, s.render_enabled);
            if (dump_on()) logf("vk: dump-op %03d RENDER_ENABLE %d", dump_seq(), (int)s.render_enabled);
            break;
        case NOP_RENDER_COND: {   // (read on the CPU for now; VK_EXT_conditional_rendering later)
            if (worker) {   // (as the dry pass found it, with the reports before it written and none after)
                UbReadGuard ug;   // (TICK-056: par_conds may grow meanwhile, RX_VK_SEG_EARLY)
                CondList& cl = conds_r();   // (DECOUPLE: its group's list)
                if (cond_at < cl.n.load(std::memory_order_acquire)) {
                    const CondRes& c = cl.v[cond_at];
                    s.render_enabled = c.on != 0;
                    gate_cur = c.gate;
                } else {
                    s.render_enabled = true;
                    gate_cur = 0;
                }
                cond_at++;
                break;
            }
            const auto r = payload<nvn_p_render_cond>(a, avail);
            // (TICK-033, RX_VK_OCC_REAL=4: a report of this stream not read yet: what is recorded goes to the GPU and is waited for)
            if (occ_cond_pending(r.addr)) {
                if (dry) {   // (a dry pass ends here: replay_handle records and submits its segments, waits, and goes on from here)
                    occ_stop_at = p;
                    return;
                }
                if (occ_sync(cmd)) occ_resolve_all();
                else occ_give_up();
            }
            uint64_t x = r.x, y = r.y;
            if (!r.snapped) {
                host->gpu_read(r.addr, &x, 8);
                host->gpu_read(r.addr + 16, &y, 8);
            }
            s.render_enabled = r.mode == 0 ? x == y : x != y;
            // (OCC1, RX_VK_OCC_GATE) a condition "render if the proxy's count is not 0" on a report of one draw, whose count the game's
            // CPU read as the fixed value: the objects it covers are drawn inside a GPU conditional block on that proxy's count
            gate_cur = 0;
            if (occ_mode() == 6 && s.render_enabled && r.mode == 1 && y == 0 && !r.snapped) {
                uint64_t slot = 0;
                if (occ_gate_find(r.addr, slot)) gate_cur = slot + 1;
            }
            {   // (RX_VK_COND_ALWAYS=1 (test): every condition holds. The frame log's dark frames dump the last ones)
                static const bool always = getenv("RX_VK_COND_ALWAYS") != nullptr;
                const uint32_t at = cond_ring_at++ % (1 << 15);
                cond_ring[at] = {presents_now, r.addr, x, y, (int)r.mode, s.render_enabled};
                if (always) s.render_enabled = true;
            }
            if (dry) {
                // (HeyListen) the append takes ub_grow_mu only when it moves the buffer (TICK-056: the segments out read it
                // meanwhile, holding the lock shared, RX_VK_SEG_EARLY). Taken at every append, it waited for the workers' shared
                // holds (their uniform buffer reads at every draw): 3.9 us a condition in the dry pass (0.1 us in Kokiri Forest's
                // ~210), 3.1 ms of the replay thread's ~11 ms a frame in Zora's Domain (~790 conditions a frame). Without a move a
                // worker's read of an earlier entry is not disturbed by it, and the count it reads (par_conds_n) is published after
                // the entry
                const CondRes cr{gate_cur, occ_serial, (uint8_t)(s.render_enabled ? 1 : 0)};
                if (grow_lock_plain() || par_conds.size() == par_conds.capacity()) {
                    UbGrowGuard ug;
                    par_conds.push_back(cr);
                } else {
                    par_conds.push_back(cr);
                }
                par_conds_n.store(par_conds.size(), std::memory_order_release);
            }
            if (occ_mode()) occ_cond(r.addr, (int)r.mode, x, y, s.render_enabled, occ_serial);
            if (dump_on())
                logf("vk: dump-op %03d RENDER_COND mode %d at %#llx: %llu vs %llu: %s", dump_seq(), r.mode,
                     (unsigned long long)r.addr, (unsigned long long)x, (unsigned long long)y,
                     s.render_enabled ? "on" : "off");
            break;
        }
        case NOP_SET_TEX_POOL: case NOP_SET_SAMP_POOL:
            s.bind_gen++;
            for (int k = 0; k < kNvnStages; k++) s.tex_gen[k] = s.bind_gen;
            break;
        case NOP_COPY_STRIDE: s.copy_stride = payload<nvn_p_copy_stride>(a, avail).stride; break;
        case NOP_PUSH_CONST: {   // (hookshot) compute push constants, kept in the state (vk_bank.cpp serves them from c0)
            const auto u = payload<nvn_p_push_const>(a, avail);
            if (u.size && u.size <= avail - sizeof u && (uint64_t)u.offset + u.size <= sizeof s.cs_push) {
                const uint8_t* src = a + sizeof u;
                const bool same = (uint64_t)u.offset + u.size <= s.cs_push_n && std::memcmp(s.cs_push + u.offset, src, u.size) == 0;
                std::memcpy(s.cs_push + u.offset, src, u.size);
                s.cs_push_n = std::max<uint32_t>(s.cs_push_n, u.offset + u.size);
                if (!same) s.bind_gen++;
            }
            break;
        }
        case NOP_BARRIER:
            if (dry) break;
            {
                const int32_t bits = payload<int32_t>(a, avail);
                std::lock_guard lk(st_barrier_flags_mu);
                st_barrier_flags[bits]++;
            }
            end_pass(cmd);
            {
                const int32_t bits = payload<int32_t>(a, avail);   // (TICK-057: ORDER_FRAGMENTS(_TILED) and INVALIDATE_TEXTURE only)
                if (game_barrier_narrow_on() && (bits & 0x6) && !(bits & ~0x16)) game_fragment_barrier(cmd);
                else {
                    // (GPUPOV, RX_VK_BARRIER_HAZARD=1, off by default) the barrier the game asks for here is left out when what
                    // it would order is named (no dispatch, copy or storage-writing draw since the last recorded barrier):
                    // the next barrier of this command buffer (a pass start, a dispatch's, the recording's end) is recorded
                    // with no work in between and orders the same. end_pass closed the pass above, and mesh_conv's batch has a
                    // barrier of its own (vk_draw.cpp), so nothing this barrier would order is recorded in between
                    if (!hazard_fold_game_barrier(cmd)) full_barrier(cmd, "barrier (the game's nvnCommandBufferBarrier)");
                    mesh_conv_at_barrier(cmd, p + h.size, end);   // (RX_VK_MESH_CONV=2)
                }
            }
            st_barriers++;
            break;
        // ---- work ----
        case NOP_CLEAR_COLOR:
            if (s.render_enabled && !dry) {
                const auto c = payload<nvn_p_clear_color>(a, avail);
                clear_color_target(cmd, s, c.index, c.rgba, (uint32_t)c.mask);
            } else if (s.render_enabled && dry_clear_marks()) {
                dry_mark_written(s, false, dry_work == 0);   // (D4: a clear writes its targets too: see dry_clear_marks)
            }
            break;
        case NOP_CLEAR_DS:
            if (s.render_enabled && !dry) {
                const auto c = payload<nvn_p_clear_ds>(a, avail);
                clear_depth_stencil(cmd, s, c.depth, c.depth_mask != 0, (uint32_t)c.stencil, (uint32_t)c.stencil_mask);
            } else if (s.render_enabled && dry_clear_marks()) {
                dry_mark_written(s, false, dry_work == 0);
            }
            break;
        case NOP_DRAW: {
            const auto d = payload<nvn_p_draw>(a, avail);
            if (s.render_enabled && !s.raster_discard && !dry) {
                DrawArgs da;
                da.prim = d.prim, da.first = d.first, da.count = d.count;
                da.base_instance = d.base_instance, da.instances = d.instances;
                OccSlot os(worker ? occ_wserial : occ_serial, s.samples_passed == 0);
                if (drawcap_on()) drawcap_draw_key = 0;   // (WP3 step 2)
                draw(cmd, s, da);
                if (drawcap_on()) drawcap_exec(NOP_DRAW, da, s, worker ? occ_wserial : occ_serial);   // (WP3 step 1: after draw(): its program key, step 2)
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DRAW_IDX: {
            const auto d = payload<nvn_p_draw_idx>(a, avail);
            if (s.render_enabled && !s.raster_discard && !dry) {
                DrawArgs da;
                da.prim = d.prim, da.indexed = true, da.itype = d.itype, da.count = d.count;
                da.base_vertex = d.base_vertex, da.base_instance = d.base_instance, da.instances = d.instances;
                da.ibuf = d.ibuf;
                OccSlot os(worker ? occ_wserial : occ_serial, s.samples_passed == 0);
                if (drawcap_on()) drawcap_draw_key = 0;   // (WP3 step 2)
                draw(cmd, s, da);
                if (drawcap_on()) drawcap_exec(NOP_DRAW_IDX, da, s, worker ? occ_wserial : occ_serial);   // (WP3 step 1: after draw(): its program key, step 2)
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DRAW_INDIRECT: {
            const auto d = payload<nvn_p_draw_indirect>(a, avail);
            if (s.render_enabled && !s.raster_discard && !dry) {
                DrawArgs da;
                da.prim = d.prim, da.indexed = d.indexed != 0, da.itype = d.itype;
                da.indirect = d.indirect, da.count_addr = d.count_addr, da.max = d.max, da.stride = d.stride;
                da.ibuf = d.ibuf;
                OccSlot os(worker ? occ_wserial : occ_serial, s.samples_passed == 0);
                if (drawcap_on()) drawcap_draw_key = 0;   // (WP3 step 2)
                draw(cmd, s, da);
                if (drawcap_on()) drawcap_exec(NOP_DRAW_INDIRECT, da, s, worker ? occ_wserial : occ_serial);   // (WP3 step 1: after draw(): its program key, step 2)
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DRAW_MESH: {
            const auto d = payload<nvn_p_draw_mesh>(a, avail);
            static int logged_mesh;
            if (logged_mesh++ < 8)
                logf("vk: mesh draw kind %d: %d %d %d, indirect %#llx count %#llx max %d stride %d", d.kind, d.x, d.y,
                     d.z, (unsigned long long)d.indirect, (unsigned long long)d.count_addr, d.max, d.stride);
            if (s.render_enabled && !s.raster_discard && !dry) {
                DrawArgs da;
                da.mesh = true;
                // (DrawMeshTasks(first, count): the count of task workgroups, as Eden draws NVN2's mesh draws; a
                // first task other than 0 has no Vulkan counterpart)
                da.groups[0] = d.y, da.groups[1] = 1, da.groups[2] = 1;
                if (d.kind == 0) da.first_task = d.x;   // (hookshot: the task programs add it, vk_draw.cpp's mesh_args)
                da.indirect = d.indirect, da.count_addr = d.count_addr, da.max = d.max, da.stride = d.stride;
                da.op = p;   // (RX_VK_MESH_CONV=2: mesh_conv_at_barrier's scan named it by this)
                OccSlot os(worker ? occ_wserial : occ_serial, s.samples_passed == 0);
                if (drawcap_on()) drawcap_draw_key = 0;   // (WP3 step 2)
                draw(cmd, s, da);
                if (drawcap_on()) drawcap_exec(NOP_DRAW_MESH, da, s, worker ? occ_wserial : occ_serial);   // (WP3 step 1: after draw(): its program key, step 2)
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DISPATCH: {
            const auto d = payload<nvn_p_dispatch>(a, avail);
            if (s.render_enabled && !dry) dispatch(cmd, s, (uint32_t)d.x, (uint32_t)d.y, (uint32_t)d.z, 0);
            break;
        }
        case NOP_DISPATCH_INDIRECT: {
            const auto d = payload<nvn_p_dispatch_indirect>(a, avail);
            if (s.render_enabled && !dry) dispatch(cmd, s, 1, 1, 1, d.addr);
            break;
        }
        default: break;
        }
        if (!worker && drawcap_is_draw(h.op) && drawcap_on()) drawcap_flat(h.op, a, avail, s, occ_serial);   // (WP3 step 1: the flat record, before the counter moves)
        if (h.op == NOP_DRAW || h.op == NOP_DRAW_IDX || h.op == NOP_DRAW_INDIRECT || h.op == NOP_DRAW_MESH ||
            h.op == NOP_DISPATCH || h.op == NOP_DISPATCH_INDIRECT) {
            const bool dryrb_t = dry && dryrb_on();
            auto dryrb_t0 = dryrb_t ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const auto dryrb_part = [&](int k) {
                if (!dryrb_t) return;
                const auto now = std::chrono::steady_clock::now();
                dryrb_part_ns[k].fetch_add((int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(now - dryrb_t0).count(), std::memory_order_relaxed);
                dryrb_part_n[k].fetch_add(1, std::memory_order_relaxed);
                dryrb_t0 = now;
            };
            if (worker) occ_wserial++;
            else if (occ_mode()) occ_advance(++occ_serial, rec_value_now);
            else ++occ_serial;
            dryrb_part(0);
            if (dry) {
                const bool compute = h.op == NOP_DISPATCH || h.op == NOP_DISPATCH_INDIRECT;
                if (s.render_enabled && (compute || !s.raster_discard)) dry_mark_written(s, compute, dry_work == 0);
                dryrb_part(compute ? 2 : 1);
                static const int64_t point_every = par_point_every();
                if (++dry_work % point_every == 0 && lean_points && !lean_points->has(dry_work)) {
                    st_lean_left++;   // (TICK-061: a point no boundary can be at, RX_VK_DRY_LEAN: its state not copied)
                } else if (dry_work % point_every == 0) {
                    if (lean_points) st_lean_kept++;
                    // (the early path takes one point a boundary, the first at or after its planned place: a point none takes was a
                    // copy of the whole state, 58 of them a big command buffer, the vector growing by moves of the same)
                    if (seg_early_hook && dry_wanted_only() && !seg_early_hook->wants(dry_work, p + h.size)) {
                        // (not a boundary)
                    } else {
                        const auto dryrb_c0 = dryrb_on() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};   // (WP3 step 5: the copy's time)
                        par_points.push_back({p + h.size, s, ub_end(), par_conds.size(), dry_work});
                        if (seg_early_hook) seg_early_hook->on_point(par_points.back());   // (TICK-056, RX_VK_SEG_EARLY)
                        if (dryrb_on()) {   // (WP3 step 5; the copy's time is the push_back's, the hook's own is in it)
                            dryrb_copy_ns.fetch_add((int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - dryrb_c0).count(), std::memory_order_relaxed);
                            dryrb_copies.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
                if (dry_work == presync_kick_at) presync_early_start();   // (TICK-056: a command buffer big enough to be cut, likely)
                dryrb_part(3);
            } else if (!worker) {
                if (rbearly_split_take()) {   // (ORDER2, RX_VK_RB_EARLY: the culling results' last copy goes to the GPU now)
                    if (part_ends_before_draw()) part_end_wanted = true;
                    else split_part(cmd);
                } else {
                    maybe_split(cmd);
                }
            }
        }
        // (RX_VK_MESH_CONV=2: the op that ended the last scan, with indirect mesh draws after it before the next barrier, is
        // recorded, and the part's end if any: those draws converted here at once, after a full barrier of their own)
        if (p == mesh_rescan_at) mesh_conv_at_barrier(cmd, p + h.size, end, true);
        p += h.size;
    }
}

/// (HL_UBO_CHECK) the guest ranges a record reads through an address, by kind (uniform binds: ubo_check_bind). An indexed
/// indirect draw's index count is in GPU memory: its index buffer's first 64 KB stand for it
void ubo_check_refs(uint32_t op, const uint8_t* a, uint32_t avail) {
    switch (op) {
    case NOP_BIND_SSBO: {
        const auto b = payload<nvn_p_bind_buf>(a, avail);
        ubo_check_ref(b.addr, b.size, kRefStorage);
        break;
    }
    case NOP_BIND_BUFS: {
        const auto b = payload<nvn_p_bind_bufs>(a, avail);
        for (int i = 0; i < b.n && i < 16; i++) ubo_check_ref(b.r[i].address, b.r[i].size, b.ssbo ? kRefStorage : kRefUboOther);
        break;
    }
    case NOP_BIND_VBUF: {
        const auto v = payload<nvn_p_bind_vbuf>(a, avail);
        for (int i = 0; i < v.n && i < 16; i++) ubo_check_ref(v.r[i].address, v.r[i].size, kRefVertex);
        break;
    }
    case NOP_DRAW_IDX: {
        const auto d = payload<nvn_p_draw_idx>(a, avail);
        ubo_check_ref(d.ibuf, (uint64_t)std::max(d.count, 0) * (d.itype == 0 ? 1 : d.itype == 1 ? 2 : 4), kRefIndex);
        break;
    }
    case NOP_DRAW_INDIRECT: {
        const auto d = payload<nvn_p_draw_indirect>(a, avail);
        ubo_check_ref(d.indirect, (uint64_t)std::max(d.max, 1) * (uint64_t)std::max(d.stride, 20), kRefIndirect);
        ubo_check_ref(d.count_addr, 4, kRefIndirect);
        if (d.indexed) ubo_check_ref(d.ibuf, 65536, kRefIndex);
        break;
    }
    case NOP_DRAW_MESH: {
        const auto d = payload<nvn_p_draw_mesh>(a, avail);
        ubo_check_ref(d.indirect, (uint64_t)std::max(d.max, 1) * (uint64_t)std::max(d.stride, 12), kRefIndirect);
        ubo_check_ref(d.count_addr, 4, kRefIndirect);
        break;
    }
    case NOP_DISPATCH_INDIRECT: ubo_check_ref(payload<nvn_p_dispatch_indirect>(a, avail).addr, 12, kRefIndirect); break;
    case NOP_COPY_B2B: {
        const auto c = payload<nvn_p_copy_bb>(a, avail);
        ubo_check_ref(c.src, c.size, kRefOther);
        break;
    }
    case NOP_RENDER_COND: ubo_check_ref(payload<nvn_p_render_cond>(a, avail).addr, 24, kRefOther); break;
    default: break;
    }
}

// ---- chunks: a long submission goes to the GPU in parts (RX_VK_CHUNK=<draws and dispatches a part>, default 120;
// 0: whole), so the GPU starts on its first part while the rest is recorded. The game waits for its fences within
// the frame: with the whole submission recorded before the GPU saw any of it, its wait was the replay's time plus
// the GPU's. Only the last part signals the submission's timeline value; the parts' slots free with it. ----
Recording* rec_cur = nullptr;
uint64_t rec_cur_value = 0;
int rec_parts = 0;
int64_t part_work = 0;
// (a slot is used again once its own submit is done (recording_wait): a submission's parts may outnumber the slots,
// which a wait on the timeline value it signals at its end kept them from. A parallel replay's segments are recorded
// at once, kMaxBatch of them at most: fewer than the slots)
constexpr int kMaxParts = 32;
constexpr int kMaxBatch = 12;   // (the arrays' size; seg_cap() is the number a command buffer is cut into at most)
/// (stream R6, RX_VK_FINE_SEGMENTS, default on under 16 hardware threads, 0: off) a big command buffer cut into more segments than there
/// are recorders: the last ones are short, and a recorder that is done takes the next, so the replay thread's own (last) segment, which
/// starts when the dry pass is over, is a smaller share (PC 3050, castle-move: 4.7 -> 3.6 ms, the frame 36.0 -> 37.7 fps). Up to 10
/// segments of ~128 draws and dispatches, not one round of at most one a recorder (as set by RX_VK_SEG_MAX, RX_VK_PARALLEL_SEG,
/// RX_VK_PARALLEL_ROUNDS, each alone). 16 or more hardware threads (six recorders) keep 6 and 160: not measured there
bool fine_segments() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_FINE_SEGMENTS");
        const bool on = e ? atoi(e) != 0 : std::thread::hardware_concurrency() < 16;
        logf("vk: a big command buffer's segments: %s (RX_VK_FINE_SEGMENTS)", on ? "up to 10 of ~128 draws, more than recorders" : "one round, up to 6 of ~160 draws");
        return on;
    }();
    return v;
}
/// (RX_VK_SEG_MAX=<n>) at most that many segments a command buffer: 10 with fine_segments, else 6 (three recording threads, more
/// segments only took slots and submits)
int seg_cap() {
    static const int v = [] {
        const char* e = getenv("RX_VK_SEG_MAX");
        return e ? std::clamp(atoi(e), 2, kMaxBatch) : fine_segments() ? 10 : 6;
    }();
    return v;
}

/// (longshot #443) Whether a part ends only right before a plain draw (one with a vertex stage), so that no cut leaves a part
/// beginning with a mesh draw or a dispatch. On an Intel Arc B580 (Windows, driver 32.0.101.9154, native mesh shaders) a command buffer
/// whose first draws are mesh draws drew every plain draw after them as exploded triangles: white shards over the scene in Kokiri
/// Forest while moving, in about 2% of the frames (whenever the 120th draw or dispatch fell among the depth pre-pass's mesh draws or
/// on the culling dispatch before them): 0 of 1,101 frames with it against 40 of 1,121 without, at the same frame rate. A run of
/// mesh draws or dispatches with no plain draw in it is no longer cut. On by default on Intel, where it was measured;
/// RX_VK_SPLIT_BEFORE_DRAW=1 turns it on elsewhere, =0 off (a part ends after its 120th draw or dispatch, as before)
bool part_ends_before_draw() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_SPLIT_BEFORE_DRAW");
        return e ? atoi(e) != 0 : dev.props.vendorID == 0x8086;
    }();
    return on;
}

void maybe_split(VkCommandBuffer& cmd) {
    static const int64_t every = getenv("RX_VK_CHUNK") ? atoll(getenv("RX_VK_CHUNK")) : 120;
    if (!rec_cur || every <= 0 || ++part_work < every || rec_parts + 1 >= kMaxParts || dump_on()) return;
    if (part_ends_before_draw()) {   // (at the next plain draw: replay(). The submission's end comes first when none follows)
        part_end_wanted = true;
        return;
    }
    split_part(cmd);
}

/// The recording's part ends here and the submission goes on in a new one (maybe_split says when)
void split_part(VkCommandBuffer& cmd) {
    part_end_wanted = false;
    // (asked for in another command buffer of the submission: what maybe_split refuses is refused here too, and it asks again at the
    // next draw it would cut after)
    if (!rec_cur || rec_parts + 1 >= kMaxParts || dump_on()) return;
    end_pass(cmd);
    // (longshot #189) a part's end does not write the stream's uniform updates recorded so far into guest memory, nor start a new
    // window of them: the submission's last part writes them all, as an unsplit submission does (finish_recording). A uniform
    // binding is not what changes: one overlapping an update gets an overlay copy built from the whole list (ub_overlay), the
    // same bytes either way. What changes is everything else that reads guest memory after a part's end: a later part's storage,
    // vertex, index or texture reads of an updated range, and, on a GPU whose buffer pools have no VRAM mirror, the game's own
    // CPU reads, since the GPU then writes the memory the game sees partway through its frame. Written at each part's end, on
    // Intel iGPUs: white blocks and flashes in Kokiri Forest (an Arc B390 among them), and a whole-screen white flash every 8
    // frames on the Arc 140V. Measured on an Intel iGPU only (no mirrors), so the default there; with mirrors (Arc discrete) the
    // write goes to the mirror and it was not tested: left as before. RX_VK_SPLIT_UBFLUSH=1: written at each part's end, as
    // before, =0: at the last part's on any GPU
    static const bool part_flush = [] {
        const char* e = getenv("RX_VK_SPLIT_UBFLUSH");
        return e ? atoi(e) != 0 : dev.props.vendorID != 0x8086 || pools_mirrored();
    }();
    if (part_flush) flush_ub_updates(cmd);
    rec_shared_note(kRsEndSubmission);
    memory_end_submission(cmd);
    full_barrier(cmd, "barrier (recording end)");
    submit_recording(*rec_cur, false);
    if (part_flush) ub_first_of_recording = ub_end();
    Recording& r = begin_recording(rec_cur_value);
    rec_shared_note(kRsBeginSubmission);
    memory_begin_submission();
    full_barrier(r.cmd, "barrier (recording start)");
    rec_cur = &r;
    cmd = r.cmd;
    part_work = 0;
    rec_parts++;
}

/// (TICK-033, RX_VK_OCC_REAL=4) what is recorded so far submitted and waited for; recording goes on in a new part
bool occ_sync(VkCommandBuffer& cmd) {
    if (!rec_cur || rec_parts + 1 >= kMaxParts || dump_on()) return false;
    end_pass(cmd);
    flush_ub_updates(cmd);
    rec_shared_note(kRsEndSubmission);
    memory_end_submission(cmd);
    full_barrier(cmd, "barrier (recording end)");
    Recording* old = rec_cur;
    submit_recording(*rec_cur, false);
    ub_first_of_recording = ub_end();
    Recording& r = begin_recording(rec_cur_value);
    rec_shared_note(kRsBeginSubmission);
    memory_begin_submission();
    full_barrier(r.cmd, "barrier (recording start)");
    rec_cur = &r;
    cmd = r.cmd;
    part_work = 0;
    rec_parts++;
    recording_wait(*old);
    return true;
}

// ---- parallel replay: the threads and a command buffer's segments ----
// (RX_VK_PARALLEL=<threads recording a command buffer, the replay thread one of them>; 0, 1: off, the default. Segments
// recorded out of order left one-frame black scenes in play, 48-93 in a walk through Kakariko against none on the
// replay thread alone, at about the same frame rate here: 36-40 fps against 38-41)
// (2026-11-08, this fork: with HOOKSHOT_OCCLUSION_OFF=1 the flashes of out-of-order segments did not come back in six Kokiri walks (five in one
// walk without it), and the replay fell from 12.6 to 8.5 ms (54 -> 58 fps, the game's 60 Hz pacing then the limit). But the picture is wrong
// with segments of 160 or 320 draws: the fog is washed out and the ground has no shadows, from the first frame, with or without
// Occlusion Off. Segments of 640 and one big one are right, and so are two threads on segments of 1000; no boundary placement alone does it
// (RX_VK_PARALLEL_BOUNDARY=<k>, RX_VK_PARALLEL_MINWORK=<n> tried). TICK-006: not a race (the segments recorded in order on one thread
// were as wrong): Kokiri's command buffers are ~750 draws, so 640 and 1000 never split them. Each segment's recording refreshed the
// exposure meter's readback page from guest memory (memory_rb_refresh), wiping what the segments before it had added: now once a part)
int par_threads() {
    // (HeyListen, TICK-006) on by default since the fix: 4 threads with 8+ hardware threads (Kokiri 54->65 fps, Hyrule Field 49->62,
    // p99 26->20 and 66->19 ms, same picture). RX_VK_PARALLEL=0 turns it off
    // (TICK-054) 5 with 16+ hardware threads: with the Presentation Thread recording too (RX_VK_PARALLEL_SELF), six segments a
    // command buffer (kMaxBatch) instead of five; 4 below 16 (a 6-core PC's cores are the game's job threads')
    static const unsigned hc = std::thread::hardware_concurrency();
    static const int dflt = hc >= 16 ? 5 : hc >= 8 ? 4 : 0;
    static const int n = std::clamp(getenv("RX_VK_PARALLEL") ? atoi(getenv("RX_VK_PARALLEL")) : dflt, 0, 8);
    return n;
}
struct ParPool {
    std::mutex mu;
    std::condition_variable cv, done;
    std::deque<std::function<void()>> jobs;
    std::deque<std::function<void()>> own[8];   // (TICK-052, RX_VK_PARALLEL_AFFINITY: a worker's own jobs)
    int pending = 0;
    bool started = false;
    std::atomic<uint64_t> posted{0};   // (stream ORDER3: counts the jobs pushed, for the workers' spin before they sleep)
};
ParPool par_pool;
/// (stream ORDER3, RX_VK_POOL_SPIN=<us>, default 0: off) The wake of a sleeping thread costs ~0.1-0.2 ms on a 6-core CPU (WPR on the PC 3050: the
/// order thread blocked ~220 us on each of its replay workers): the order thread's wait for the last segment of a big command buffer
/// is on the critical path, and so is the start of the first segment. A worker that has just finished a job looks for the next one
/// this long before it sleeps, and the replay thread looks this long for the segment it waits for before it sleeps; the pool's own
/// mutex and condition variable carry the hand-over either way (nothing is taken from them), so only the wake is skipped
int64_t pool_spin_ns() {
    static const int64_t v = [] {
        const int64_t us = getenv("RX_VK_POOL_SPIN") ? std::clamp<int64_t>(atoll(getenv("RX_VK_POOL_SPIN")), 0, 5000) : 0;
        if (us) logf("vk: parallel replay: workers and the replay thread look %lld us for work before they sleep (RX_VK_POOL_SPIN)", (long long)us);
        return us * 1000;
    }();
    return v;
}
template <class F>
inline void spin_before_sleep(F&& ready) {
    const int64_t ns = pool_spin_ns();
    if (ns <= 0) return;
    const int64_t t0 = tl_now();
    for (int i = 1;; i++) {
        if (ready()) return;
#if defined(__x86_64__) || defined(_M_X64)
        __builtin_ia32_pause();
#else
        std::this_thread::yield();
#endif
        if ((i & 15) == 0 && tl_now() - t0 >= ns) return;
    }
}
/// (TICK-052; on by default since 27 Nov 2026) RX_VK_PARALLEL_IDEAL (default 1; 0: off): each recording worker's ideal processor
/// is a physical core of its own (its first logical processor): two recorders on one core's two hardware threads share its
/// caches and units. A hint to the scheduler, not an affinity. The cores of the fastest kind, without the first (the game's main
/// thread's) and the one the host keeps for the replay thread; by default only where every worker gets its own (par_ideal_rule.h;
/// an i5-10400F at the 60 limit in Hyrule Field: 0.1 % low 8.5 -> 18.0 fps, 1 % low 25.2 -> 29.7, the Market unchanged). 1: the
/// cores are shared out in turn even when there are fewer than workers
void par_worker_ideal(int index, int workers) {
    static std::once_flag once;
    static std::vector<int> cpus;
    static int ncores = 0;
    std::call_once(once, [workers] {
        const char* e = getenv("RX_VK_PARALLEL_IDEAL");
        const int mode = e ? (atoi(e) != 0 ? 1 : 0) : -1;
        if (mode == 0) return;
        std::vector<par_ideal_rule::Core> cores;   // (the calling thread's processor group's cores: the ideal processor is one of its group's)
#ifdef _WIN32
        GROUP_AFFINITY ga;
        const WORD group = GetThreadGroupAffinity(GetCurrentThread(), &ga) ? ga.Group : 0;
        DWORD len = 0;
        if (GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len) || GetLastError() != ERROR_INSUFFICIENT_BUFFER) return;
        std::vector<char> buf(len);
        if (!GetLogicalProcessorInformationEx(RelationProcessorCore, (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)buf.data(), &len)) return;
        for (DWORD at = 0; at < len;) {
            const auto* p = (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)(buf.data() + at);
            if (!p->Size) break;
            if (p->Relationship == RelationProcessorCore && p->Processor.GroupCount && p->Processor.GroupMask[0].Group == group &&
                p->Processor.GroupMask[0].Mask)
                cores.push_back({__builtin_ctzll((unsigned long long)p->Processor.GroupMask[0].Mask), (int)p->Processor.EfficiencyClass});
            at += p->Size;
        }
#else   // (the Linux build's Windows layer has the older call only: every core counts as one kind)
        DWORD len = 0;
        GetLogicalProcessorInformation(nullptr, &len);
        std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info(len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION) + 1);
        if (!GetLogicalProcessorInformation(info.data(), &len)) return;
        for (size_t i = 0; i < len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION); i++)
            if (info[i].Relationship == RelationProcessorCore && info[i].ProcessorMask)
                cores.push_back({__builtin_ctzll((unsigned long long)info[i].ProcessorMask), 0});
#endif
        ncores = (int)cores.size();
        cpus = par_ideal_rule::ideal_cpus(cores, host && host->reserved_cpus ? host->reserved_cpus() : 0, workers, mode);
        if (cpus.empty())
            logf("vk: parallel replay: the %d workers keep the scheduler's choice of cores (%d cores; RX_VK_PARALLEL_IDEAL%s)", workers,
                 ncores, mode < 0 ? ": not a core of its own for each" : "");
    });
    if (index < 0 || index >= (int)cpus.size()) return;
    const DWORD prev = SetThreadIdealProcessor(GetCurrentThread(), (DWORD)cpus[index]);
    logf("vk: parallel replay worker %d: ideal processor %d (was %d; %d cores) (RX_VK_PARALLEL_IDEAL)", index, cpus[index], (int)prev,
         ncores);
}
void par_worker_main(int index, int workers) {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk replay worker");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    par_worker_ideal(index, workers);
    std::deque<std::function<void()>>& own = par_pool.own[index & 7];
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock lk(par_pool.mu);
            par_pool.cv.wait(lk, [&own] { return !own.empty() || !par_pool.jobs.empty(); });
            std::deque<std::function<void()>>& q = !own.empty() ? own : par_pool.jobs;
            fn = std::move(q.front());
            q.pop_front();
        }
        fn();
        {
            std::lock_guard lk(par_pool.mu);
            if (--par_pool.pending == 0) par_pool.done.notify_all();
        }
        const uint64_t seen = par_pool.posted.load(std::memory_order_acquire);
        spin_before_sleep([seen] { return par_pool.posted.load(std::memory_order_acquire) != seen; });   // (RX_VK_POOL_SPIN)
    }
}

/// A recording slot for a segment a worker records (its command buffer only: uploads go to the shared one)
Recording& begin_segment_recording(uint64_t value) {
    Recording& r = recordings[recording_index];
    recording_index = (recording_index + 1) % kRecordings;
    if (r.value) {
        PROF(PROF_SLOTWAIT);
        recording_wait(r);
        gpu_time_collect(r);
        gprof_collect(r.slot);
    }
    vkResetCommandPool(dev.device, r.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(r.cmd, &bi);
    diag_cb_role(r.cmd, 'M');
    tprof_bind(r.slot, r.cmd);   // (the performance profile)
    r.value = value;
    return r;
}
// ---- (TICK-061, D7) RX_VK_SEG_SETUP_PAR=1 (off by default): a segment's command buffers begun by the thread that records it ----
// Before releasing any segment, the replay thread took each segment's slot, reset its two command pools, began its command buffer
// and its upload one and wrote their start timestamps (gpu_time_begin): 5-6 segments, two big command buffers a frame, part of
// the ~0.2 ms "setup" on the frame's loop (TICK-054). Here it only takes the slots, in order (begin_segment_slot: the wait for the
// slot's last use, its GPU times collected, its value); the resets, the begins and the timestamps move to the start of record_job,
// on the recording thread, before anything is recorded into them.
// Same commands in the same command buffers: each pool and command buffer belongs to one slot, and only the job's thread touches
// them from its start to its end (Vulkan's external synchronisation holds); the job is submitted only after its end (seg_mu), so
// the queue sees the same command buffers. The timestamp writes and resets use the slot's own four queries, as before; the query
// pool exists by then (begin_recording made it before any segment; without one the old path runs). The init command buffers stay
// on the replay thread: texture_segments_begin hands them out before any job starts. A segment whose init could not be begun
// (the fallback below) leaves its slot unsubmitted and its command buffers not begun: begin_recording resets the pools when the
// slot comes round, as for a begun one.
bool seg_setup_par_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_SEG_SETUP_PAR");
        const bool v = e && atoi(e) != 0;
        logf("vk: a segment's command buffers: %s (RX_VK_SEG_SETUP_PAR)", v ? "begun by the thread recording it" : "begun by the replay thread, as before");
        return v;
    }();
    return on;
}
Recording& begin_segment_slot(uint64_t value) {   // (begin_segment_recording without the pool reset and the begin)
    Recording& r = recordings[recording_index];
    recording_index = (recording_index + 1) % kRecordings;
    if (r.value) {
        PROF(PROF_SLOTWAIT);
        recording_wait(r);
        gpu_time_collect(r);
        gprof_collect(r.slot);
    }
    tprof_bind(r.slot, r.cmd);   // (the performance profile)
    r.value = value;
    return r;
}
void segment_begin_here(Recording& r) {   // (the rest of it and of the upload's setup, on the recording thread)
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkResetCommandPool(dev.device, r.pool, 0);
    vkBeginCommandBuffer(r.cmd, &bi);
    vkResetCommandPool(dev.device, r.upload_pool, 0);
    vkBeginCommandBuffer(r.upload, &bi);
    diag_cb_role(r.cmd, 'M'), diag_cb_role(r.upload, 'U');
    gpu_time_begin(r);
}

struct Segment {
    const uint8_t *p, *end;
    const NvnState* s;
    size_t ub, cond;
    uint64_t serial = 0;   // (TICK-033: the stream number of its first draw or dispatch)
    uint64_t serial_end = UINT64_MAX;   // (OCC1: the stream number its next segment starts at; the end of the command buffer: none)
};
/// One segment recorded into cmd from the state at its start (any thread: the replay thread's own included)

/// (OCC1, RX_VK_OCC_GATE; a segment's start, outside a pass) the gate in force where the segment starts, and the predicate words of
/// the proxies the segment's conditions test, made current on the GPU
void gate_segment_begin(VkCommandBuffer cmd, const Segment& g) {
    gate_cur = 0;
    uint64_t lo = UINT64_MAX, hi = 0;
    {
        UbReadGuard ug;
        const CondList& cl = conds_r();   // (DECOUPLE: the segment's group's list)
        const size_t n = cl.n.load(std::memory_order_acquire);
        const auto take = [&](uint64_t gate) {
            if (!gate || gate - 1 >= g.serial) return;   // (a proxy of this segment: no copy before it can hold it; drawn)
            lo = std::min(lo, gate - 1), hi = std::max(hi, gate);
        };
        if (g.cond > 0 && g.cond - 1 < n) gate_cur = cl.v[g.cond - 1].gate;
        take(gate_cur);
        for (size_t i = g.cond; i < n && cl.v[i].at < g.serial_end; i++) take(cl.v[i].gate);
    }
    if (hi > lo) occ_gate_segment(cmd, lo, hi);
}
void record_segment(VkCommandBuffer& cmd, const Segment& g) {
    const bool sm = small_phase_on;
    const int64_t sm0 = sm ? wall_now() : 0;
    rmode = Mode::Worker;
    par_stats_segment(true);
    NvnState s = *g.s;
    ub_limit = g.ub, cond_at = g.cond;
    occ_wserial = g.serial;
    ub_gen++;
    full_barrier(cmd);   // (after what the command buffers before it did)
    if (occ_mode() == 6) gate_segment_begin(cmd, g);
    const int64_t sm1 = sm ? wall_now() : 0;
    replay(cmd, s, g.p, g.end);
    const int64_t sm2 = sm ? wall_now() : 0;
    if (occ_mode() == 6) occ_gate_segment_end(), gate_cur = 0;
    end_pass(cmd);
    full_barrier(cmd);
    if (sm) small_phase_ns[0] += sm1 - sm0, small_phase_ns[1] += sm2 - sm1, small_phase_ns[2] += wall_now() - sm2;
    par_stats_segment(false);
    rmode = Mode::Serial;
    ub_limit = SIZE_MAX;
}

/// The replay cannot go on: logged, the host's queued log written out (as hos_fatal does: a device lost's report is many
/// lines, and the queue went with the process), written to stderr and the process ended (exit code 3). For a parallel
/// replay's init command buffer that could not be ended: images already made and published lost their first layout
/// change, and any later submission may use them
[[noreturn]] void replay_fatal(const char* why) {
    logf("vk: FATAL: %s", why);
    if (host && host->log_flush) host->log_flush();
    std::fprintf(stderr, "vk: FATAL: %s\n", why);
    std::fflush(stderr);
    std::_Exit(3);
}
std::recursive_mutex par_mu;

// ---- (TICK-056) RX_VK_PRESYNC_EARLY=1: the mirrors' pre-sync off the replay thread's path ----
// The pre-sync (memory_sync_mirrors_before_segments: every mirrored pool not synced in this submission part, its CPU pages copied
// in) ran on the replay thread between the dry pass and the segments, ~0.39 ms a big command buffer (TICK-054: 0.78 ms of the
// frame's serial loop). Here a replay worker runs it while the replay thread runs the dry pass, into a command buffer of its own
// (a recording slot's cmd: the replay thread's upload command buffer is its own while it runs the dry pass, which may make
// textures), submitted right after the dry pass and before the recording that holds what came before (rec_cur), so its copies
// run where they ran in rec_cur's uploads: after the work submitted before, before rec_cur's work and the segments. Each pool
// is synced once, under pools_mu, whichever thread gets there first: the dry pass binds no buffer (its copies and clears are
// left to the segments), and memory_begin_submission (mirror_epoch) runs only between recordings. The job starts at the dry
// pass's start when the replay thread's command buffer of the same order was cut into segments in the last frame, else when the
// dry pass reaches its RX_VK_PRESYNC_EARLY-th draw or dispatch (1: 64); a dry pass that stops sooner (a wait not met, a small
// command buffer: the held submits' are) is not cut and wants no pre-sync. When the dry pass ends: segments follow and no worker
// has started it: the replay thread runs it; no segments: dropped if not started. The pre-sync on the replay thread stays after
// it, finding nothing left to sync (a safety net).
struct PresyncEarly {
    std::mutex mu;
    std::condition_variable cv;
    uint64_t gen = 0;   // (the job's number: a job the replay thread took back is left a no-op in the pool's queue)
    bool taken = false, done = false, used = false;
    Recording* r = nullptr;
} presync_early;
int64_t presync_early_at() {
    static const int64_t v = getenv("RX_VK_PRESYNC_EARLY") ? std::max(0, atoi(getenv("RX_VK_PRESYNC_EARLY"))) : 0;
    return v == 1 ? 64 : v;
}
/// The pre-sync into e.r's command buffer on this thread (marks 22/23)
void presync_early_run(PresyncEarly& e) {
    jt_mark(22, 0);
    const UploadTarget was = texture_upload_swap({e.r->cmd, false});
    memory_sync_mirrors_before_segments();
    const UploadTarget mine = texture_upload_swap(was);
    if (mine.used) full_barrier(e.r->cmd);   // (before what reads the mirrors: rec_cur's work and the segments)
    e.used = mine.used;
    jt_mark(23, 0);
}
/// Before the dry pass (the replay thread): a slot for the pre-sync's commands, and the job to a worker
void presync_early_start() {
    PresyncEarly& e = presync_early;
    Recording& r = begin_segment_recording(rec_cur_value);
    uint64_t gen;
    {
        std::lock_guard l(e.mu);
        gen = ++e.gen;
        e.taken = e.done = e.used = false;
        e.r = &r;
    }
    {
        std::lock_guard lk(par_pool.mu);
        par_pool.jobs.push_back([gen] {
            PresyncEarly& e = presync_early;
            {
                std::lock_guard l(e.mu);
                if (e.gen != gen || e.taken) return;
                e.taken = true;
            }
            presync_early_run(e);
            {
                std::lock_guard l(e.mu);
                e.done = true;
            }
            e.cv.notify_all();
        });
        par_pool.pending++;
    }
    par_pool.posted.fetch_add(1, std::memory_order_release);
    par_pool.cv.notify_one();
}
/// After the dry pass (the replay thread): the job done (here, if no worker took it and segments follow; not at all if none
/// does), its command buffer ended and submitted ahead of rec_cur (marks 24/25)
void presync_early_finish(bool segments) {
    PresyncEarly& e = presync_early;
    jt_mark(24, 0);
    bool here = false;
    {
        std::unique_lock l(e.mu);
        if (!e.taken) e.taken = here = true;
        else e.cv.wait(l, [&e] { return e.done; });
    }
    if (here && segments) presync_early_run(e);
    Recording& r = *e.r;
    host_read_barrier(r.cmd);
    vkEndCommandBuffer(r.cmd);
    feed_note_ready(r.slot, 2);   // (stream ORDER3)
    if (e.used) {
        VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cb.commandBuffer = r.cmd;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &cb;
        late_fix_wait_unlocked();   // (TICK-060)
        std::lock_guard lk(dev.present_mu);
        queue_flush_locked();
        feed_note_sent(r.slot);
        const VkResult res = vkQueueSubmit2(dev.queue, 1, &si, r.fence);
        r.submitted = res == VK_SUCCESS;
        if (r.submitted && comp_on()) comp_submit(r);   // (stream ORDER2)
        if (res != VK_SUCCESS) logf("vk: early pre-sync submit %llu failed (%d)", (unsigned long long)r.value, (int)res);
        if (res == VK_ERROR_DEVICE_LOST) device_lost();
    }
    static int64_t n, used, stolen, dropped;
    n++, used += e.used, stolen += here && segments, dropped += here && !segments;
    if (n == 1 || n % 1200 == 0)
        logf("vk: mirror pre-sync on a worker during the dry pass (RX_VK_PRESYNC_EARLY, from draw %lld): %lld so far, %lld with copies, "
             "%lld taken back by the replay thread, %lld dropped (one segment)", (long long)presync_early_at(), (long long)n,
             (long long)used, (long long)stolen, (long long)dropped);
    e.r = nullptr;
    jt_mark(25, here);
}

/// A command buffer of the submission from h (its start, or where it stopped at a wait): on the replay thread alone
/// (RX_VK_PARALLEL off, a small one, dumps and profiles), or its dry pass there and its segments on the threads.
/// may_stop: up to a wait not met, which it returns (null: the command buffer done)
const uint8_t* occ_go_on(VkCommandBuffer& cmd, const uint8_t* at, bool may_stop, Recording* last);

// ---- (TICK-056) RX_VK_SEG_EARLY=1: a big command buffer's segments handed out as the dry pass passes their boundaries ----
// TICK-054's loop: the Presentation Thread's dry pass (~0.25-0.5 ms a big command buffer) ran before any segment started. Here
// the boundaries are planned from the command buffer of the same order in the last frame (its draw count and time profile,
// RX_VK_PARALLEL_BALANCE's), and segment k goes to a worker as soon as the dry pass passes the point after its planned end (the
// first kept point at or past it): what a segment takes from the dry pass (its starting state, the uniform updates and render
// conditions before its end, the written-image marks of the draws before its end) is there by then. The replay thread records
// the last segment itself once the dry pass ends (its end is where the dry pass stopped). Before the dry pass, in rec_cur:
// its pass ended, the mirrors synced (the pre-sync, ahead of every segment as before) and the part's readback refresh made
// (memory_rb_refresh: a worker ending its recording first would have made it in a segment's uploads, after rec_cur's work);
// the recording slots, the segments' order (par_seq) and their init command buffers for the planned count, par_active on.
// While the dry pass runs with segments out: its appends to ub_updates and par_conds hold ub_grow_mu (UbGrowGuard), its marks
// ParLock (dry_mark_written), and the texture paths it shares with the draws take ParLock as in a segment. Points it never
// reaches (a shorter command buffer) leave their slots unused (their init command buffers ended). No boundary reached: the
// whole command buffer is recorded here, into rec_cur, as a one-segment one is.
bool seg_early_on() {
    static const bool v = getenv("RX_VK_SEG_EARLY") && atoi(getenv("RX_VK_SEG_EARLY")) != 0;
    return v;
}
// ---- (stream C1) RX_VK_EARLY_GPU: the GPU given a big command buffer's work as it is recorded, not once its dry pass is over ----
// At the bench's settings on the PC 3050 (17 zones, 2560x1440, 3D at 100%) the GPU works 18.8 ms of a 24.4 ms frame and sits idle
// 5.2: the game's readback of the previous frame's light meter waits for the GPU's whole frame, the CPU's signal follows it by
// ~0.05 ms, and from the signal on nothing reaches the GPU before the pre-sync, the first big command buffer's whole dry pass and
// the replay thread's own last segment are done (~5 ms, R6's trace). =1: rec_cur (the work before it, the pre-sync's copies, the
// part's readback refresh) is submitted before the dry pass, the dry pass's own uploads go to a recording of their own, and each
// segment is submitted in order by the thread that finishes it. =2: also the first segment cut short (RX_VK_EARLY_GPU_FIRST draws
// and dispatches, 48 by default), so the GPU starts sooner. On (1) by default since 2026-11-16 (PC 3050, interleaved A/B, same
// pictures: kokiri-forest 36.45 -> 38.05 fps, market 42.05 -> 42.85, the GPU's idle a frame ~1 ms shorter); =0: exactly as before.
int early_gpu_mode() {
    static const int v = [] {
        const char* e = getenv("RX_VK_EARLY_GPU");
        const int m = e ? std::clamp(atoi(e), 0, 2) : 1;
        logf("vk: a big command buffer's work to the GPU: %s (RX_VK_EARLY_GPU=%d)",
             m == 0 ? "after its dry pass and the replay thread's own segment, as before"
                    : m == 1 ? "as recorded: the work before it first, each segment in order as it is done"
                             : "as recorded, the first segment short",
             m);
        return m;
    }();
    return v;
}
/// (stream ORDER2, RX_VK_SEG_TAIL=<percent>, default 100: off) the replay thread's own (last) segment's share of the time against each other
/// segment's: it starts once the dry pass is over (3.5 ms on the PC 3050's Market) while the others started as the dry pass passed their
/// ends, and the order thread is the critical path on 6-core CPUs: 50 gives it half a segment's time, the rest goes to the idle workers
double seg_tail() {
    static const double v = [] {
        const char* e = getenv("RX_VK_SEG_TAIL");
        const double t = e ? std::clamp(atoi(e), 5, 100) / 100.0 : 1.0;
        if (t < 1.0) logf("vk: the replay thread's own segment %.0f%% of the others' (RX_VK_SEG_TAIL)", t * 100);
        return t;
    }();
    return v;
}
int64_t early_gpu_first() {
    static const int64_t v = getenv("RX_VK_EARLY_GPU_FIRST") ? std::max<int64_t>(8, atoll(getenv("RX_VK_EARLY_GPU_FIRST"))) : 48;
    return v;
}
/// (the plans: 0 used (segments cut early), 1 used but no boundary reached (recorded whole), 2 rejected before the dry pass (the last
/// count too small: the old path). Logged every 2400 big command buffers predicted, and the first time each kind happens)
void seg_early_count(int kind) {
    static int64_t n[3], all;
    const bool first = n[kind]++ == 0;
    if (first || ++all % 2400 == 0)
        logf("vk: early segments (RX_VK_SEG_EARLY): plans used %lld, used but no boundary reached (recorded whole) %lld, rejected "
             "(the old path) %lld", (long long)n[0], (long long)n[1], (long long)n[2]);
}
// ---- (stream JOIN1) RX_VK_DEFER_JOIN: the replay thread does not wait for a big command buffer's segments ----
// 0 (default): as before: the replay thread records the last segment itself and waits for the others before replay_handle_early returns.
// 1 / 2 (a diagnosis for the PC's measurements, NOT for play): the workers record every segment, the last one included, and the join
// (the wait, the in-order submits, par_active off, the init command buffers' table reset, the profile) is made later, by the replay
// thread, at the first of: the next command buffer's dry pass ended (1; its serial recording follows), the next big command buffer's
// start, an occlusion stop, the end of run_submit's command buffer loop (the join never outlives replay_mu's hold). 2: only the last
// three. Between the return and the join the replay thread begins the recording that follows (begin_recording: memory_table_begin,
// memory_rb_recording_begun, texture_begin_recording) and, with 2, replays the next small command buffers serially: both beside
// workers that are recording. That is state shared with them that has no protection yet (docs/native-engine/replay-cost.md, JOIN1);
// RX_VK_DEFER_JOIN_CHECK=1 counts the steps that ran beside them and compares each segment's recorded work with the dry pass's plan.
bool sub_overlap_on() {   // (stream SUB1) RX_VK_SUB_OVERLAP=1: a submission whose last command buffer has segments pending returns without joining them
    static const bool v = [] {
        const char* e = getenv("RX_VK_SUB_OVERLAP");
        const bool asked = e && atoi(e) != 0;
        // (DECOUPLE) with the order thread too: the pending end is sent by whoever puts the group's last segment in the queue, and the
        // order thread's done marks (ot_value_done, ot_seq_done) stop before the submission until it is (ot_main, submit_seq::DoneHold)
        const bool on = asked;
        if (on) logf("vk: a submission's end waits for its last segments' workers, the next one begins meanwhile (RX_VK_SUB_OVERLAP%s)",
                     order_thread_on() ? ", on the order thread" : "");
        return on;
    }();
    return v;
}
int defer_join_mode() {
    static const int v = [] {
        const char* e = getenv("RX_VK_DEFER_JOIN");
        const int m = e ? std::clamp(atoi(e), 0, 2) : (sub_overlap_on() || lanes_k() ? 2 : 0);   // (DECOUPLE: the lanes keep groups pending)
        if (m) logf("vk: the join of a big command buffer's segments deferred (RX_VK_DEFER_JOIN=%d): a diagnosis, not for play", m);
        return m;
    }();
    return v;
}
// (stream REC1) RX_VK_REC_OVERLAP_CHECK=1 (or RX_VK_DEFER_JOIN_CHECK=1): at each join of a big command buffer's segments, each segment's recorded draws and
// dispatches are compared with the dry pass's plan, and the steps that changed shared recording state beside pending segments are counted (logged every 600 joins)
bool defer_check_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_DEFER_JOIN_CHECK");
        const char* e2 = getenv("RX_VK_REC_OVERLAP_CHECK");   // (stream REC1: the same check, named for the overlap)
        const char* e3 = getenv("RX_VK_SUB_OVERLAP_CHECK");   // (stream SUB1: the same check, and the submission overlap's counters)
        const char* e4 = getenv("RX_VK_LANES_CHECK");         // (stream DECOUPLE: the same check, and the lanes' counters)
        const bool on = (e && atoi(e) != 0) || (e2 && atoi(e2) != 0) || (e3 && atoi(e3) != 0) || (e4 && atoi(e4) != 0);
        if (on) logf("vk: the recording-overlap check is on (RX_VK_DEFER_JOIN_CHECK / RX_VK_REC_OVERLAP_CHECK)");
        return on;
    }();
    return v;
}
/// (stream SMALL1, RX_VK_SMALL_PREFIX) a small command buffer whose dry pass is done and whose recording is left for a worker: its
/// segment (the state at its start on the heap), and the draws and dispatches its dry pass counted (the check of the recording's)
struct PendingSmall {
    std::unique_ptr<NvnState> start;
    Segment g;
    int64_t work = 0;
};
struct EarlyJob {
    Recording* r;
    Segment g;
    std::vector<PendingSmall> pre;   // (RX_VK_SMALL_PREFIX: not empty: the small command buffers this job records one after the other, in order, instead of g)
    NvnState s;   // (its starting state: the dry pass's points move as it goes on)
    uint64_t order;
    int index = 0;
    std::atomic<bool> done{false};
    bool uploads = false;
    int inits = 0;
    int64_t t0 = 0, t1 = 0;
    int64_t recorded = -1;   // (RX_VK_DEFER_JOIN_CHECK: the draws and dispatches its worker recorded)
};
// ---- (stream SMALL1) RX_VK_SMALL_PREFIX=1 (default off): small command buffers off the replay thread's serial chain ----
// A command buffer under two segments' worth of draws and dispatches is recorded whole on the replay thread (replay_handle): its dry pass, then
// its recording, one after the other. With the switch on, the ones of a burst (the pieces of the queues that wait for each other go into one
// recording; a small piece ends at a wait for the big piece after it, in the next run_submit) with RX_VK_SMALL_PREFIX_MIN draws and dispatches
// or more, and every one after a pending one, are only dry-passed (~4 us: the state, the render conditions, the uniform updates, the events and
// counters in stream order, up to a wait) and left pending, each with the state at its start. The next big command buffer that the early path
// cuts (RX_VK_SEG_EARLY) gives them to one job of its group, the first, which a worker records in order into a recording of its own while
// the replay thread runs the big one's dry pass; its submit goes ahead of the big one's segments, in order, as any segment's. Pending ones that
// no such big command buffer follows (the recording ends, a serial replay, a big one that is not cut) are recorded whole right then, as before,
// in the recording they would have been (small_pend_flush).
bool small_prefix_on() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_SMALL_PREFIX");
        const bool on = e && atoi(e) != 0;
        if (on) logf("vk: small command buffers before a big one recorded by a worker beside its dry pass (RX_VK_SMALL_PREFIX)");
        return on;
    }();
    return v;
}
std::vector<PendingSmall> small_pend;   // (replay_mu, or sync_order_mu for the span of a burst)
bool burst_open = false;                // (a burst: the pieces replayed one after the other go into one recording, below)
int64_t small_prefix_min() {            // (RX_VK_SMALL_PREFIX_MIN: the work from which a command buffer is left pending by itself, 8 by default; the ones after a pending one always are)
    static const int64_t v = getenv("RX_VK_SMALL_PREFIX_MIN") ? std::max<int64_t>(1, atoll(getenv("RX_VK_SMALL_PREFIX_MIN"))) : 8;
    return v;
}
/// The pending small command buffers recorded now, whole, into the recording that is open, in order
void small_pend_flush() {
    if (small_pend.empty()) return;
    std::vector<PendingSmall> v = std::move(small_pend);
    small_pend.clear();
    for (PendingSmall& e : v) {
        const int64_t t0 = small_log_on() ? wall_now() : 0;
        small_phase_on = t0 != 0;
        {
            WallAdd wall_whole(rwall.whole_ns);
            rwall.whole++;
            record_segment(rec_cur->cmd, e.g);
        }
        small_phase_on = false;
        if (t0) small_count(e.g.p, nullptr, e.work, 0, wall_now() - t0);
        small_pend_flushed++;
    }
}
/// One big command buffer's segments, on the heap: the pool's jobs and the join hold it, and the join may come after replay_handle_early
struct EarlyGroup {
    std::vector<std::unique_ptr<EarlyJob>> jobs;
    int egpu = 0;
    std::mutex sub_mu;   // (RX_VK_EARLY_GPU: the segments done go out in order, by whichever thread finishes one)
    size_t next_sub = 0;
    bool sub_after_rd = false;
    std::atomic<bool> dry_uploaded{false};
    SegTableRef seg_table;   // (stream REC1: this group's init command buffers; the workers hold it while they record a segment)
    MemView view;   // (streams REC1, SUB1: memory_view() when the group began: the submission's epoch, capture limit and lists, which its workers read)
    std::condition_variable seg_cv;
    std::mutex seg_mu;
    bool init_lost = false;
    // (what the join needs)
    size_t used = 0, first = 0;   // (first: the jobs before the big command buffer's own segments, RX_VK_SMALL_PREFIX's)
    bool self_help = false, deferred = false;
    uint64_t serial0 = 0;
    int64_t total = 0;
    mkwvk::segment_plan::Profile* profile = nullptr;
    std::chrono::steady_clock::time_point t_seg0;
    // (stream SUB1, RX_VK_SUB_OVERLAP) the end of the submission this group is the last of: its last recording made ready by the replay thread at the
    // submission's end (tail_prep), and sent by whichever thread puts the group's last segment in the queue, after the write-backs are recorded
    SubmitPrep tail_prep;
    MemView tail_view;
    uint64_t tail_value = 0;
    uint64_t sub_value = 0;   // (DECOUPLE: the submission's value, sub_pend_value: the order thread's done marks wait for its end)
    std::atomic<bool> tail_set{false};
    bool tail_sent = false;   // (sub_mu)
    // (stream DECOUPLE, RX_VK_LANES / RX_VK_LANES_CHECK) the render conditions its segments read (its dry pass's list, held from the
    // group's creation to its join: group_conds_hold), and its submit sequencer ticket (finished when its last segment is in the queue; sub_mu)
    CondList* conds = nullptr;
    uint64_t lane_ticket = 0;
};
void group_conds_hold(EarlyGroup& G) {
    G.conds = conds_w;
    if (lanes_seq_on()) cond_list_held[G.conds - cond_lists].fetch_add(1, std::memory_order_acq_rel);
}
void group_conds_release(EarlyGroup& G) {
    if (G.conds && lanes_seq_on()) cond_list_held[G.conds - cond_lists].fetch_sub(1, std::memory_order_acq_rel);
    G.conds = nullptr;
}
/// (sub_mu held) the group's ticket finished once every segment it uses is in the queue
void group_lane_close(EarlyGroup& G) {
    if (G.lane_ticket && G.used && G.next_sub >= G.used) lane_finish(G.lane_ticket), G.lane_ticket = 0;
}
std::shared_ptr<EarlyGroup> defer_group;   // (replay_mu: the group whose join is pending; null: none)
// (stream DECOUPLE, RX_VK_LANES) the group that was pending when the next big command buffer began: it goes on recording beside that
// one's pre-sync and dry pass, and is joined at the dry pass's end, before anything of the next one goes to the queue (or by any
// join made meanwhile: defer_join_now). lane_next: the group whose segments are out meanwhile (its par_active is kept). replay_mu
std::shared_ptr<EarlyGroup> lane_prev;
EarlyGroup* lane_next = nullptr;
struct LaneStats {   // (replay_mu; logged with the early path's counters)
    int64_t kept = 0, joined_end = 0, joined_other = 0, wait_ns = 0, none_done = 0;
} lane_stats;
enum DeferWhat { kDeferBegin, kDeferSerialRecord, kDeferDry, kDeferFinish, kDeferOther, kDeferWhats };
// (stream REC1) what made the pending join be made: the places defer_join_now is called from
enum DeferJoinWhy { kJoinEarlyStart, kJoinSerialPath, kJoinPresyncKick, kJoinMultiSeg, kJoinOcc, kJoinLoopEnd, kJoinSubPend, kJoinWhys };
const char* const kJoinWhyName[kJoinWhys] = {"next big command buffer", "serial replay", "early pre-sync", "multi-segment path", "occlusion stop",
                                             "end of the command buffers' loop", "pending submission's completion"};
struct DeferStats {   // (RX_VK_DEFER_JOIN_CHECK, replay_mu)
    int64_t joins = 0, mismatches = 0, beside[kDeferWhats] = {}, shared[kRsCount] = {}, why[kJoinWhys] = {};
} defer_stats;
/// (stream REC1) a step that changes recording state the pending segments read, run while a join is pending: counted
void rec_shared_note(RecShared what) {
    if ((defer_group || lane_prev) && defer_check_on()) defer_stats.shared[what]++;
}
/// A step of the replay thread that runs while a join is pending (RX_VK_DEFER_JOIN_CHECK counts them)
void defer_check_beside(DeferWhat what) {
    if ((defer_group || lane_prev) && defer_check_on()) defer_stats.beside[what]++;
}
void early_submit_job(EarlyGroup& G, EarlyJob* j) {   // (a segment, in the queue's order: the caller's)
    if (j->inits < 0) G.init_lost = true;   // (its init command buffer could not be ended: the replay stops, at the join)
    if (G.init_lost) return;                // (nothing from it on is submitted)
    VkCommandBufferSubmitInfo cb[3]{{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO},
                                    {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
    uint32_t n = 0;
    if (j->inits > 0) cb[n++].commandBuffer = j->r->init;
    if (j->uploads) cb[n++].commandBuffer = j->r->upload;
    cb[n++].commandBuffer = j->r->cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = n;
    si.pCommandBufferInfos = cb;
    late_fix_wait_unlocked();   // (TICK-060)
    std::lock_guard lk(dev.present_mu);
    queue_flush_locked();
    gpu_time_segment_submitted(*j->r);   // (the blits' places among the timed recordings)
    feed_note_sent(j->r->slot);
    tl_ev("seg-submit", (uint64_t)j->index);
    const VkResult res = vkQueueSubmit2(dev.queue, 1, &si, j->r->fence);
    j->r->submitted = res == VK_SUCCESS;
    if (j->r->submitted && comp_on()) comp_submit(*j->r);   // (stream ORDER2)
    if (res != VK_SUCCESS) logf("vk: segment submit %llu failed (%d)", (unsigned long long)j->r->value, (int)res);
    if (res == VK_ERROR_DEVICE_LOST) device_lost();
}
/// (RX_VK_EARLY_GPU) the segments that are done go out in order, by whichever thread finishes one; held while the dry pass runs
/// once it has recorded an upload (rd must go first), until the replay thread submits rd at the dry pass's end (sub_after_rd). sub_mu held
void group_tail_send(EarlyGroup& G);
void early_submit_ready(EarlyGroup& G) {
    while (G.next_sub < G.jobs.size() && G.jobs[G.next_sub]->done.load()) {
        if (!G.sub_after_rd && G.dry_uploaded.load(std::memory_order_acquire)) return;
        early_submit_job(G, G.jobs[G.next_sub++].get());
    }
    group_lane_close(G);   // (stream DECOUPLE: before the submission's end, whose recording's ticket follows the group's)
    group_tail_send(G);   // (stream SUB1: the submission's end goes right behind the group's last segment, from the thread that sent it)
}
/// (stream SUB1, RX_VK_SUB_OVERLAP; G.sub_mu held) The end of the submission this group is the last of, once every segment is in the queue: its write-backs
/// recorded into a command buffer of its own (memory_end_submission_of, as the submission's own: its value, epoch, lists), then its last recording
/// and that one sent in one vkQueueSubmit2 with the timeline signals made ready at its end
struct SubStats {
    std::atomic<int64_t> handoffs{0}, by_worker{0}, by_replay{0}, window_ns{0}, joined[kJoinWhys + 1] = {}, not_ok[8] = {};
} sub_stats;
void group_tail_send(EarlyGroup& G) {
    if (!G.tail_set.load(std::memory_order_acquire) || G.tail_sent || G.next_sub < G.used) return;
    G.tail_sent = true;
    Recording& r = *G.tail_prep.r;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(r.tail, &bi);
    diag_cb_role(r.tail, 'T');
    memory_end_submission_of(r.tail, G.tail_value, G.tail_view);
    {   // (what full_barrier("barrier (recording end)") records, with none of its bookkeeping: the replay thread's)
        VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.memoryBarrierCount = 1, d.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(r.tail, &d);
    }
    host_read_barrier(r.tail);
    vkEndCommandBuffer(r.tail);
    G.tail_prep.cb[G.tail_prep.n++].commandBuffer = r.tail;
    submit_send(G.tail_prep);
    ot_end_sent(G.sub_value);   // (DECOUPLE: RX_VK_ORDER_THREAD: the waits for its value may go on)
    (tl_replay_depth ? sub_stats.by_replay : sub_stats.by_worker).fetch_add(1, std::memory_order_relaxed);
}
/// One segment recorded (a pool worker's, or the replay thread's own last one), as replay_handle's
void early_record_job(EarlyGroup& G, EarlyJob* j) {
    const auto now_ns = [] { return (int64_t)std::chrono::steady_clock::now().time_since_epoch().count(); };
    j->t0 = now_ns();
    tl_ev("seg+", (uint64_t)j->index);   // (stream ORDER3)
    work_seg_begin();   // (TICK-061, D6: par_active is on while these segments record)
    texture_set_segment(j->order);
    texture_segment_worker(G.seg_table, j->index);
    memory_recording_thread(j->r->value, G.view);   // (stream REC1)
    CondList* const conds_before = tl_conds;
    tl_conds = G.conds;   // (stream DECOUPLE: its group's render conditions)
    texture_begin_recording(j->r->upload, j->r->value);
    draw_begin_recording(j->r->slot, j->r->cmd, j->r->value);
    VkCommandBuffer c = j->r->cmd;
    const int64_t ta = par_stats_on ? now_ns() : 0;
    if (j->pre.empty()) {
        record_segment(c, j->g);
    } else {
        for (PendingSmall& e : j->pre) {   // (RX_VK_SMALL_PREFIX)
            record_segment(c, e.g);
            if (occ_wserial - e.g.serial != (uint64_t)e.work) small_pre_mismatch.fetch_add(1, std::memory_order_relaxed);
            small_pre_recorded.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const int64_t tc = par_stats_on ? now_ns() : 0;
    if (defer_check_on()) j->recorded = (int64_t)(occ_wserial - j->g.serial);   // (this thread's count: record_segment's draws and dispatches)
    j->uploads = texture_uploads_recorded();
    j->inits = texture_segment_end(*G.seg_table, j->index);
    texture_segment_worker(nullptr, -1);
    memory_recording_thread_end();
    tl_conds = conds_before;
    gpu_time_end(*j->r, j->uploads);   // (as replay_handle's)
    host_read_barrier(c);
    vkEndCommandBuffer(j->r->upload);
    vkEndCommandBuffer(j->r->cmd);
    work_seg_end();   // (TICK-061, D6)
    j->t1 = now_ns();
    feed_note_ready(j->r->slot, 1, j->t1);   // (stream ORDER3)
    tl_ev("seg-", (uint64_t)j->index);
    par_stats_segment_parts(j->t0, ta, tc, j->t1);
    {
        std::lock_guard l(G.seg_mu);
        j->done = true;
    }
    G.seg_cv.notify_all();
    if (G.egpu) {
        std::lock_guard sl(G.sub_mu);
        early_submit_ready(G);
    }
}
double es_dry_ms, es_seg_ms, es_segs_n, es_slow_ms, es_wait_ms, es_self_ms, es_early_n, es_join_ms;   // (the early path's counters, per 240 command buffers)
int64_t es_timed, es_whole_n;
/// The wait for a big command buffer's segments, their submits in order, and what follows from it (par_active off, the init table reset, the
/// profile, the counters): replay_handle_early's end, or later with RX_VK_DEFER_JOIN. Replay thread, replay_mu held
void early_join(EarlyGroup& G) {
    const auto now_ns = [] { return (int64_t)std::chrono::steady_clock::now().time_since_epoch().count(); };
    const auto t_join0 = std::chrono::steady_clock::now();
    const size_t used = G.used;
    std::vector<std::unique_ptr<EarlyJob>>& jobs = G.jobs;
    int64_t pt_wait_ns = 0;
    for (size_t k = 0; k < used; k++) {   // (in order, each as soon as it is done)
        EarlyJob* j = jobs[k].get();
        while (G.self_help && !j->done.load()) {   // (RX_VK_PARALLEL_SELF=2: one no worker has started yet)
            std::function<void()> fn;
            {
                std::lock_guard lk(par_pool.mu);
                if (par_pool.jobs.empty()) break;
                fn = std::move(par_pool.jobs.front());
                par_pool.jobs.pop_front();
            }
            fn();
            std::lock_guard lk(par_pool.mu);
            if (--par_pool.pending == 0) par_pool.done.notify_all();
        }
        {
            const int64_t w0 = now_ns();
            jt_mark(9, (uint64_t)j->index);
            WaitScope wait_scope(WS_JOIN);   // (DECOUPLE: the stall watch's site)
            spin_before_sleep([j] { return j->done.load(std::memory_order_acquire); });   // (stream ORDER3, RX_VK_POOL_SPIN)
            std::unique_lock l(G.seg_mu);
            G.seg_cv.wait(l, [j] { return j->done.load(); });
            pt_wait_ns += now_ns() - w0;
            jt_mark(10, (uint64_t)j->index);
        }
        if (G.egpu) {   // (this one and those before it, when no other thread has: all of them are done)
            std::lock_guard sl(G.sub_mu);
            early_submit_ready(G);
        } else {
            early_submit_job(G, j);
        }
    }
    {
        std::unique_lock lk(par_pool.mu);
        par_pool.done.wait(lk, [] { return par_pool.pending == 0; });
    }
    if (G.egpu) {   // (stream SUB1: nothing is left to wait for: the submission's end, if no worker has sent it)
        std::lock_guard sl(G.sub_mu);
        early_submit_ready(G);
    }
    if (G.lane_ticket) {   // (stream DECOUPLE: every segment is in the queue: sent in order above, or one by one without RX_VK_EARLY_GPU)
        std::lock_guard sl(G.sub_mu);
        lane_finish(G.lane_ticket), G.lane_ticket = 0;
    }
    group_conds_release(G);
    if (G.init_lost)
        replay_fatal("a parallel replay segment's init command buffer could not be ended: new images lost their first layout "
                     "change, and the work after it may use them");
    tl_ev("early-", used);
    if (lane_next == nullptr || lane_next == &G) par_active = false;   // (DECOUPLE: not under the next group's segments, RX_VK_LANES)
    es_seg_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - G.t_seg0).count();
    es_join_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_join0).count();
    if (wall_fine_on()) rwall.seg_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - G.t_seg0).count(), rwall.big++;
    es_segs_n += (double)used, es_early_n += (double)(used - 1);
    EarlyJob* const last = jobs[used - 1].get();
    {
        int64_t hi = 0;
        for (size_t k = 0; k < used; k++) hi = std::max(hi, jobs[k]->t1 - jobs[k]->t0);
        es_slow_ms += hi / 1e6, es_wait_ms += pt_wait_ns / 1e6, es_self_ms += (last->t1 - last->t0) / 1e6;
    }
    if (defer_check_on()) {   // (each segment recorded the draws and dispatches the dry pass planned for it)
        defer_stats.joins++;
        for (size_t k = 0; k < used; k++) {
            const uint64_t end = k + 1 < used ? jobs[k + 1]->g.serial : G.serial0 + (uint64_t)G.total;
            if (jobs[k]->recorded != (int64_t)(end - jobs[k]->g.serial) || !jobs[k]->done.load()) {
                if (defer_stats.mismatches++ < 20)
                    logf("vk: DEFER_JOIN_CHECK: segment %zu of %zu recorded %lld draws and dispatches, the dry pass planned %lld",
                         k, used, (long long)jobs[k]->recorded, (long long)(end - jobs[k]->g.serial));
            }
        }
        if (defer_stats.joins % 600 == 0) {
            logf("vk: DEFER_JOIN_CHECK: %lld joins, %lld segments differ from the plan; steps that ran beside pending segments, a join: "
                 "recording begun %.2f, small command buffer recorded serially %.2f, dry pass %.2f, finish %.2f, other %.2f",
                 (long long)defer_stats.joins, (long long)defer_stats.mismatches, defer_stats.beside[kDeferBegin] / 600.0,
                 defer_stats.beside[kDeferSerialRecord] / 600.0, defer_stats.beside[kDeferDry] / 600.0,
                 defer_stats.beside[kDeferFinish] / 600.0, defer_stats.beside[kDeferOther] / 600.0);
            logf("vk: DEFER_JOIN_CHECK: shared recording state changed beside pending segments, a join: ub_prune %.2f, par_conds_reset %.2f, "
                 "memory_begin_submission %.2f, memory_end_submission %.2f; joins made by: %s %.2f, %s %.2f, %s %.2f, %s %.2f, %s %.2f, %s %.2f",
                 defer_stats.shared[kRsUbPrune] / 600.0, defer_stats.shared[kRsCondsReset] / 600.0, defer_stats.shared[kRsBeginSubmission] / 600.0,
                 defer_stats.shared[kRsEndSubmission] / 600.0, kJoinWhyName[0], defer_stats.why[0] / 600.0, kJoinWhyName[1], defer_stats.why[1] / 600.0,
                 kJoinWhyName[2], defer_stats.why[2] / 600.0, kJoinWhyName[3], defer_stats.why[3] / 600.0, kJoinWhyName[4], defer_stats.why[4] / 600.0,
                 kJoinWhyName[5], defer_stats.why[5] / 600.0);
            int64_t rd = 0, vd = 0, ed = 0;
            memory_recording_check(&rd, &vd, &ed);
            logf("vk: DEFER_JOIN_CHECK: reads of the submission's value and epoch by segment workers: %lld, where the worker's differed from the replay thread's: "
                 "value %lld, epoch %lld", (long long)rd, (long long)vd, (long long)ed);
            const MemSubCheck sc = memory_sub_check();   // (stream SUB1)
            logf("vk: DEFER_JOIN_CHECK: per submission (SUB1): capture entries read by segment workers %lld, of them newer than the worker's submission %lld; "
                 "pool sync checks %lld, of them a pool synced by a later submission %lld; list additions %lld, to a list that is not the current one %lld; "
                 "views deeper than the capture history kept (RX_VK_CAP_DEPTH) %lld",
                 (long long)sc.cap_reads, (long long)sc.cap_newer, (long long)sc.pool_checks, (long long)sc.pool_newer, (long long)sc.list_adds,
                 (long long)sc.list_other, (long long)sc.cap_lost);
            if (lanes_seq_on()) {   // (stream DECOUPLE, RX_VK_LANES_CHECK: every count but the first three and the rotations must read 0)
                int64_t tk, fi, dr, oo, un;
                uint64_t mp;
                {
                    std::lock_guard lk(lane_chk.mu);
                    tk = lane_chk.seq.taken(), fi = lane_chk.seq.finished(), dr = lane_chk.seq.dropped(), oo = lane_chk.seq.out_of_order();
                    un = lane_chk.seq.unknown(), mp = lane_chk.seq.max_pending();
                }
                logf("vk: LANES_CHECK: submit tickets taken %lld, sent %lld, dropped %lld; sent out of order %lld, unknown %lld; most open at once %llu; "
                     "condition lists rotated %lld, a dry pass found every list held %lld; capture views lost %lld; pool sync pairs lost %lld",
                     (long long)tk, (long long)fi, (long long)dr, (long long)oo, (long long)un, (unsigned long long)mp,
                     (long long)lane_chk.cond_rotations.load(), (long long)lane_chk.cond_held.load(), (long long)sc.cap_lost, (long long)sc.pool_lost);
            }
            if (sub_overlap_on()) {
                const int64_t h = sub_stats.handoffs.load();
                logf("vk: SUB_OVERLAP_CHECK: %lld submissions handed off with their last segments pending; their ends sent by a worker %lld, by the replay thread %lld; "
                     "the pending submission was completed by: %s %lld, %s %lld, %s %lld, %s %lld, %s %lld, %s %lld, %s %lld; mean window %.3f ms",
                     (long long)h, (long long)sub_stats.by_worker.load(), (long long)sub_stats.by_replay.load(), kJoinWhyName[0],
                     (long long)sub_stats.joined[0].load(), kJoinWhyName[1], (long long)sub_stats.joined[1].load(), kJoinWhyName[2],
                     (long long)sub_stats.joined[2].load(), kJoinWhyName[3], (long long)sub_stats.joined[3].load(), kJoinWhyName[4],
                     (long long)sub_stats.joined[4].load(), kJoinWhyName[5], (long long)sub_stats.joined[5].load(), kJoinWhyName[6],
                     (long long)sub_stats.joined[6].load(), h ? sub_stats.window_ns.load() / 1e6 / (double)h : 0.0);
                logf("vk: SUB_OVERLAP_CHECK: submissions that could not be left pending, by why: stop %lld, no group %lld, group not deferred %lld, not early-GPU %lld, no recording %lld, dump %lld, batch %lld",
                     (long long)sub_stats.not_ok[0].load(), (long long)sub_stats.not_ok[1].load(), (long long)sub_stats.not_ok[2].load(), (long long)sub_stats.not_ok[3].load(),
                     (long long)sub_stats.not_ok[4].load(), (long long)sub_stats.not_ok[5].load(), (long long)sub_stats.not_ok[6].load());
            }
            std::fill(std::begin(defer_stats.shared), std::end(defer_stats.shared), 0);
            std::fill(std::begin(defer_stats.why), std::end(defer_stats.why), 0);
            std::fill(std::begin(defer_stats.beside), std::end(defer_stats.beside), 0);
        }
    }
    {   // (the profile, as replay_handle keeps it)
        double from[kMaxBatch], to[kMaxBatch], ms[kMaxBatch];
        size_t m = 0;
        for (size_t k = G.first; k < used && k < (size_t)kMaxBatch && G.total > 0; k++, m++) {
            const uint64_t end = k + 1 < used ? jobs[k + 1]->g.serial : G.serial0 + (uint64_t)G.total;
            from[m] = (double)(jobs[k]->g.serial - G.serial0) / (double)G.total, to[m] = (double)(end - G.serial0) / (double)G.total;
            ms[m] = (jobs[k]->t1 - jobs[k]->t0) / 1e6;
        }
        mkwvk::segment_plan::profile_add(*G.profile, from, to, ms, m, 0.25);
    }
    if (++es_timed % 240 == 0) {
        logf("vk: parallel replay, early segments (RX_VK_SEG_EARLY), a command buffer: dry pass %.2f ms (segments out during it "
             "%.1f), segments after it %.2f ms (%.1f of them), slowest %.2f ms, the replay thread recorded %.2f ms and waited %.2f ms, "
             "the join itself %.2f ms; %lld recorded whole (no boundary reached)", es_dry_ms / 240, es_early_n / 240, es_seg_ms / 240,
             es_segs_n / 240, es_slow_ms / 240, es_self_ms / 240, es_wait_ms / 240, es_join_ms / 240, (long long)es_whole_n);
        if (lanes_k()) {   // (DECOUPLE, RX_VK_LANES)
            logf("vk: lanes (RX_VK_LANES=%u): groups kept pending past the next one's start %lld, joined at its dry pass's end %lld (all recorded by "
                 "then %lld), by another join %lld; the join at the dry pass's end %.3f ms on average",
                 lanes_k(), (long long)lane_stats.kept, (long long)lane_stats.joined_end, (long long)lane_stats.none_done,
                 (long long)lane_stats.joined_other, lane_stats.joined_end + lane_stats.joined_other ? lane_stats.wait_ns / 1e6 / (double)(lane_stats.joined_end + lane_stats.joined_other) : 0.0);
            lane_stats = LaneStats{};
        }
        es_dry_ms = es_seg_ms = es_segs_n = es_slow_ms = es_wait_ms = es_self_ms = es_early_n = es_join_ms = 0;
        par_stats_log();
    }
}
/// The pending join made now (a no-op when none is pending)
void lane_prev_join(bool at_end);
void defer_join_now(DeferJoinWhy why) {
    if (lane_prev) lane_prev_join(false);   // (DECOUPLE: the older group first, in the queue's order)
    if (!defer_group) return;
    if (defer_check_on()) defer_stats.why[why]++;
    const std::shared_ptr<EarlyGroup> g = std::move(defer_group);
    defer_group = nullptr;
    feed_set(mkwvk::feed::kJoin);
    early_join(*g);
    ub_group_pending.store(false, std::memory_order_release);   // (stream SUB1: the workers are done)
    if (sub_pend) {   // (the group was the last of a submission that returned without it: its end is in the queue now)
        sub_pend = false;
        sub_pend_flag.store(false, std::memory_order_release);
        if (pushed.load() < sub_pend_value) pushed = sub_pend_value;
        ot_end_sent(sub_pend_value);   // (DECOUPLE: joined, its end in the queue)
        sub_stats.joined[why].fetch_add(1, std::memory_order_relaxed);
        sub_stats.window_ns.fetch_add(std::chrono::steady_clock::now().time_since_epoch().count() - sub_pend_t0, std::memory_order_relaxed);
    }
}
/// (DECOUPLE, RX_VK_LANES) the older pending group joined: its segments and nothing after them in the queue
void lane_prev_join(bool at_end) {
    if (!lane_prev) return;
    const std::shared_ptr<EarlyGroup> g = std::move(lane_prev);
    lane_prev = nullptr;
    size_t done = 0;
    for (size_t k = 0; k < g->used; k++) done += g->jobs[k]->done.load(std::memory_order_acquire) ? 1 : 0;
    if (done == g->used) lane_stats.none_done++;   // (everything recorded already: the join only sends)
    const int64_t t0 = std::chrono::steady_clock::now().time_since_epoch().count();
    early_join(*g);
    lane_stats.wait_ns += std::chrono::steady_clock::now().time_since_epoch().count() - t0;
    (at_end ? lane_stats.joined_end : lane_stats.joined_other)++;
    lane_next = nullptr;
}
void sub_complete_now() {
    if (sub_pend) defer_join_now(kJoinSubPend);
    else sub_pend_flag.store(false, std::memory_order_release);
}
void sub_complete_before_submit() {   // (stream SUB1: before a recording of the next submission goes to the queue: the order)
    if (sub_pend) defer_join_now(kJoinSubPend);
}
/// (stream SUB1) the memory code on the replay thread, about to wait for a late fix's value that a pending submission may hold: the end goes first
void sub_complete_if_pending_impl() {
    if (sub_pend_flag.load(std::memory_order_acquire) && tl_replay_depth > 0 && rmode != Mode::Worker) sub_complete_now();
}
const uint8_t* replay_handle_early(VkCommandBuffer& cmd, const uint8_t* h, bool may_stop, int nplan, const int64_t* plan,
                                   bool self_help, mkwvk::segment_plan::Profile& profile, int64_t* total_out, bool* cut,
                                   std::vector<PendingSmall> pre) {
    NvnState& state = *cur_state;
    // (stream JOIN1: the pre-sync and the segments' tables are not shared with segments still recording.) (DECOUPLE, RX_VK_LANES: they are
    // now, for one group: the pending one, not the end of a submission, goes on beside this one's pre-sync and dry pass, joined at its end)
    if (lanes_k() && defer_group && !sub_pend && !lane_prev && defer_group->egpu) {
        lane_prev = std::move(defer_group);
        defer_group = nullptr;
        lane_stats.kept++;
    } else {
        defer_join_now(kJoinEarlyStart);
    }
    presync_kick_at = 0;   // (the pre-sync is made here, before the dry pass)
    occ_stop_at = nullptr;
    EarlyWall early_wall;
    const auto t_dry0 = std::chrono::steady_clock::now();
    const size_t ub0 = ub_end();
    // (RX_VK_SMALL_PREFIX: the small command buffers before this one, their dry passes done: their render conditions stay, this one's follow)
    const size_t P = pre.empty() ? 0 : 1;   // (the prefix is one job, the first)
    par_points.clear(), dry_work = 0;
    if (!P) par_conds_reset();
    const size_t cond0 = par_conds_n.load(std::memory_order_acquire);
    const uint64_t serial0 = occ_serial;
    Recording& r = *rec_cur;
    feed_set(mkwvk::feed::kPresync);   // (stream REPLAY2)
    end_pass(r.cmd);
    full_barrier(r.cmd);
    memory_sync_mirrors_before_segments();   // (rec_cur's uploads, before the dry pass: ahead of every segment)
    early_wall.mark(1);
    texture_rb_refresh_now();                // (the part's readback refresh, in r: before any segment's)
    early_wall.mark(2);
    jt_mark(19, 0);
    tl_ev("early+", (uint64_t)nplan, rec_cur_value);   // (stream ORDER3: the timeline's marks of a big command buffer's replay)
    feed_set(mkwvk::feed::kJobs);   // (stream REPLAY2)
    const uint64_t base = ++par_seq;
    par_seq += (uint64_t)nplan + P;
    memory_rb_segments_begin(base, (uint64_t)nplan + P);
    const auto group = std::make_shared<EarlyGroup>();   // (heap: the join may come after this function has returned, RX_VK_DEFER_JOIN)
    EarlyGroup& G = *group;
    G.first = P;
    G.view = memory_view();
    group_conds_hold(G);   // (stream DECOUPLE: the list this dry pass writes, its segments' own)
    std::vector<std::unique_ptr<EarlyJob>>& jobs = G.jobs;
    for (int k = 0; k < nplan + (int)P; k++) {
        auto j = std::make_unique<EarlyJob>();
        j->r = &begin_segment_recording(rec_cur_value);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkResetCommandPool(dev.device, j->r->upload_pool, 0);
        vkBeginCommandBuffer(j->r->upload, &bi);
        diag_cb_role(j->r->upload, 'U');
        // (the segments' GPU time too, as replay_handle's (TICK-057). Without it these segments were in no GPU-time count: the log's
        // "GPU time" ~3.8 ms a frame instead of ~6.3 on an RX 9070 XT in Kokiri, and its gaps and RX_VK_TL's GPU side showed the GPU
        // idle 3-5 ms before each present while it ran them. A slot never used (a boundary not reached) is never ended: not collected)
        gpu_time_begin(*j->r);
        j->order = base + (uint64_t)k;
        j->index = k;
        jobs.push_back(std::move(j));
    }
    early_wall.mark(3);
    std::vector<VkCommandBuffer> inits;
    {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        for (auto& jp : jobs)
            if (jp->r->init && vkResetCommandPool(dev.device, jp->r->init_pool, 0) == VK_SUCCESS &&
                vkBeginCommandBuffer(jp->r->init, &bi) == VK_SUCCESS)
                { diag_cb_role(jp->r->init, 'I'); inits.push_back(jp->r->init); }
            else
                break;
    }
    const bool early = inits.size() == jobs.size();   // (else: no segment, the dry pass then the whole here, below)
    if (early) G.seg_table = texture_segments_begin(inits.data(), inits.size());
    early_wall.mark(4);
    jt_mark(21, 0);
    // (stream C1, RX_VK_EARLY_GPU) rec_cur goes to the GPU now, with the pre-sync's copies: the dry pass records nothing into it
    // but uploads (images it makes or marks), which go to rd, a recording of its own submitted where rec_cur was (after the dry
    // pass, ahead of every segment not submitted by then). A segment is submitted early only while the dry pass has recorded no
    // upload (dry_uploaded): an image the dry pass makes is made under ParLock, as the segments' lookups are, and the watch is set
    // before its first command is recorded, so no segment that could see it goes ahead of rd
    const int egpu = early ? early_gpu_mode() : 0;
    G.egpu = egpu;
    std::atomic<bool>& dry_uploaded = G.dry_uploaded;
    Recording* rd = nullptr;
    if (lane_prev && early) lane_next = &G;   // (DECOUPLE: its par_active is kept when the older group is joined)
    if (egpu && lane_prev) {   // (DECOUPLE, RX_VK_LANES: r waits for the older group: it goes at the dry pass's end, in rd's place, and holds every segment till then)
        G.lane_ticket = lane_take();
        dry_uploaded.store(true, std::memory_order_release);
    } else if (egpu) {
        submit_recording(r, false);   // (what came before, its uploads with the pre-sync: ahead of every segment in the queue)
        for (auto& jp : jobs) ts_recseq[jp->r->slot] = rec_seq;   // (RX_VK_TL: shown with r, the recording they follow)
        G.lane_ticket = lane_take();   // (stream DECOUPLE: the group's place, after r and before rd, which follows it unless it goes inside it)
        rd = &begin_recording(rec_cur_value);
        full_barrier(rd->cmd);
        rec_cur = rd;
        cmd = rd->cmd;   // (no boundary reached: the whole command buffer is recorded into rd, below)
        texture_upload_watch(&dry_uploaded);
    } else {
        G.lane_ticket = lane_take();   // (stream DECOUPLE: after r, which is sent at the dry pass's end, ahead of the segments)
    }
    const auto now_ns = [] { return (int64_t)std::chrono::steady_clock::now().time_since_epoch().count(); };
    (void)now_ns;
    // the dry pass, handing segments out as it passes their ends
    size_t open = P;   // (the segment whose end is looked for)
    if (P) {   // (the prefix job: the small command buffers' segments, in order)
        jobs[0]->g = pre[0].g;
        jobs[0]->pre = std::move(pre);
    }
    jobs[P]->s = state;
    jobs[P]->g = {h, nullptr, &jobs[P]->s, ub0, cond0, serial0};
    SegEarlyHook hook;
    hook.wants = [&](int64_t work, const uint8_t* at) { return (int)open + 1 < nplan + (int)P && work >= plan[open - P] && at != jobs[open]->g.p; };
    hook.on_point = [&](const ParPoint& q) {
        if (!hook.wants(q.work, q.p)) return;
        EarlyJob* j = jobs[open].get();
        j->g.end = q.p;
        j->g.serial_end = serial0 + (uint64_t)q.work;
        {
            std::lock_guard lk(par_pool.mu);
            par_pool.jobs.push_back([group, j] { early_record_job(*group, j); });
            par_pool.pending++;
        }
        par_pool.posted.fetch_add(1, std::memory_order_release);
        par_pool.cv.notify_one();
        jt_mark(26, open);
        tl_ev("seg-out", open, (uint64_t)q.work);
        EarlyJob* n = jobs[++open].get();
        n->s = q.s;
        n->g = {q.p, nullptr, &n->s, q.ub, q.cond, serial0 + (uint64_t)q.work};
    };
    if (early) {
        par_active = true;   // (the dry pass's texture paths and marks take ParLock from here on)
        ub_growing.store(true, std::memory_order_relaxed);
        if (defer_join_mode() != 0) ub_group_pending.store(true, std::memory_order_release);   // (stream SUB1: until this group is joined)
        seg_early_hook = &hook;
        if (P) {   // (RX_VK_SMALL_PREFIX: the small command buffers' job goes out now, to record beside the dry pass)
            EarlyJob* j = jobs[0].get();
            {
                std::lock_guard lk(par_pool.mu);
                par_pool.jobs.push_back([group, j] { early_record_job(*group, j); });
                par_pool.pending++;
            }
            par_pool.posted.fetch_add(1, std::memory_order_release);
            par_pool.cv.notify_one();
            tl_ev("pre-out", (uint64_t)j->pre.size());
            small_pend_used += (int64_t)j->pre.size(), small_pend_jobs++;
        }
    }
    rmode = Mode::Dry;
    drawcap_dry_epoch++;   // (WP3 step 7: a new dry pass: the marks' sets seen are forgotten)
    VkCommandBuffer none = cmd;
    suspend_ok = may_stop;
    jt_mark(13, 0);
    tl_ev("dry+", dry_work);
    feed_set(mkwvk::feed::kDry);   // (stream REPLAY2)
    replay(none, state, h);
    feed_set(mkwvk::feed::kJobs);
    tl_ev("dry-", (uint64_t)dry_work, open + 1);
    jt_mark(14, 0);
    if (egpu) texture_upload_watch(nullptr);
    suspend_ok = false;
    rmode = Mode::Serial;
    seg_early_hook = nullptr;
    if (lane_prev) lane_prev_join(true);   // (DECOUPLE, RX_VK_LANES: the older group's segments to the queue now, before this one's)
    early_wall.mark(5);
    ub_growing.store(false, std::memory_order_release);   // (nothing is appended from here on)
    const uint8_t* const occ_stop = suspend_at ? nullptr : occ_stop_at;
    const uint8_t* const stop = suspend_at ? suspend_at : occ_stop;
    const int64_t total = dry_work;
    *total_out = total;
    es_dry_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_dry0).count();
    if (wall_fine_on()) rwall.dry_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_dry0).count();
    const size_t used = open + 1;
    if (early)
        for (size_t k = used; k < jobs.size(); k++) texture_segment_end(*G.seg_table, (int)k);   // (never reached: their init command buffers ended)
    if (used < 2 + P || !early) {   // (no boundary reached, or no init command buffer: the whole command buffer here, into rec_cur)
        if (early) {
            texture_segment_end(*G.seg_table, (int)P);
            if (P) {   // (RX_VK_SMALL_PREFIX: its job is waited for and submitted, ahead of what is recorded here)
                EarlyJob* pj = jobs[0].get();
                spin_before_sleep([pj] { return pj->done.load(std::memory_order_acquire); });
                {
                    std::unique_lock l(G.seg_mu);
                    G.seg_cv.wait(l, [pj] { return pj->done.load(); });
                }
                {
                    std::lock_guard sl(G.sub_mu);
                    while (G.next_sub < P) early_submit_job(G, jobs[G.next_sub++].get());
                    lane_finish(G.lane_ticket), G.lane_ticket = 0;   // (stream DECOUPLE: the group's one job is in the queue)
                }
                {
                    std::unique_lock lk(par_pool.mu);
                    par_pool.done.wait(lk, [] { return par_pool.pending == 0; });
                }
                rec_parts += (int)P;
            }
            par_active = false;
        } else if (P) {   // (no init command buffers: its small command buffers are recorded here, in order, before this one)
            for (PendingSmall& e : jobs[0]->pre) record_segment(cmd, e.g);
        }
        es_whole_n++;
        lane_finish(G.lane_ticket, false), G.lane_ticket = 0;   // (stream DECOUPLE: nothing of the group goes on its own; its prefix, if any, finished it above)
        group_conds_release(G);   // (this thread's whole recording reads the writer's list, the same)
        Segment whole = jobs[P]->g;
        whole.end = stop;
        whole.serial_end = UINT64_MAX;
        {
            WallAdd wall_whole(rwall.whole_ns);
            rwall.whole++;
            record_segment(cmd, whole);
        }
        *cut = false;
        return occ_stop ? occ_go_on(cmd, occ_stop, may_stop, nullptr) : stop;
    }
    *cut = true;
    EarlyJob* last = jobs[open].get();
    last->g.end = stop;
    if (egpu && !rd) {   // (DECOUPLE, RX_VK_LANES: r held for the older group, which is in the queue now: r, then the held segments)
        std::lock_guard sl(G.sub_mu);
        submit_recording(r, false);
        G.sub_after_rd = true;
        early_submit_ready(G);
    } else if (egpu) {   // (rd, the dry pass's uploads, ahead of every segment not submitted yet; those submitted before it never saw them)
        std::lock_guard sl(G.sub_mu);
        lane_finish(rd->lane_ticket, false), rd->lane_ticket = 0;   // (stream DECOUPLE: rd goes inside the group, its place kept by sub_after_rd)
        submit_recording(*rd, false);
        G.sub_after_rd = true;
        early_submit_ready(G);
        rec_parts++;
    } else {
        submit_recording(r, false);   // (what came before, its uploads with the pre-sync: ahead of every segment in the queue)
        for (size_t k = 0; k < used; k++) ts_recseq[jobs[k]->r->slot] = rec_seq;   // (RX_VK_TL: shown with r, the recording they follow)
    }
    jt_mark(20, 0);
    early_wall.mark(6);
    G.used = used, G.self_help = self_help, G.serial0 = serial0, G.total = total, G.profile = &profile;
    G.t_seg0 = std::chrono::steady_clock::now();
    jt_mark(17, used);
    // (stream JOIN1, RX_VK_DEFER_JOIN) the last segment goes to the pool like the others and the join is left for later (EARLY_GPU's in-order
    // submits by the finishing threads keep the GPU fed meanwhile)
    const bool defer = egpu && !occ_stop && defer_join_mode() != 0;
    if (defer) {
        G.deferred = true;
        tl_ev("own-out", used - 1);
        {
            std::lock_guard lk(par_pool.mu);
            par_pool.jobs.push_back([group, last] { early_record_job(*group, last); });
            par_pool.pending++;
        }
        par_pool.posted.fetch_add(1, std::memory_order_release);
        par_pool.cv.notify_one();
        defer_group = group;
    } else {
        tl_ev("own+", used - 1);
        feed_set(mkwvk::feed::kOwn);   // (stream REPLAY2)
        early_record_job(G, last);   // (the replay thread's: the last one)
        feed_set(mkwvk::feed::kJoin);
        tl_ev("own-", used - 1);
        jt_mark(18, 0);
        early_wall.mark(7);
        early_join(G);
        if (!defer_group) ub_group_pending.store(false, std::memory_order_release);   // (stream SUB1: no group is left pending)
        early_wall.mark(8);
    }
    feed_set(mkwvk::feed::kAfter);   // (stream REPLAY2)
    texture_set_segment(++par_seq);
    defer_check_beside(kDeferBegin);
    Recording& nr = begin_recording(rec_cur_value);
    full_barrier(nr.cmd);
    rec_cur = &nr;
    cmd = nr.cmd;
    rec_parts += (int)used + 1;
    return occ_stop ? occ_go_on(cmd, occ_stop, may_stop, jobs[used - 1]->r) : stop;
}
// (TICK-061) RX_VK_DRY_LEAN: see replay_handle
bool dry_lean_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_DRY_LEAN");
        const bool v = e && atoi(e) != 0;
        logf("vk: the dry pass's states: %s (RX_VK_DRY_LEAN)", v ? "kept only where a boundary can be" : "every point, as before");
        return v;
    }();
    return on;
}
/// (stream SMALL1) RX_VK_MID_SEG=<work> (default 128; 0: off): a command buffer of at least that many draws and dispatches is cut into two segments
/// even when it has under two segments' worth (256 with the fine segments: the market's 105 and the castle's 159 and 201 are recorded whole
/// on the replay thread, 0.35 and 0.7 ms each on the RTX 5070), so that a second thread records half of it
int64_t mid_seg_min() {
    static const int64_t v = [] {
        const char* e = getenv("RX_VK_MID_SEG");
        // (128 by default since 2026-11-23: RTX 5070, 3 rounds: castle-move 111.0 -> 125.5 fps, p99 13.8 -> 11.5 ms, frames over 50 ms
        // 15 -> 3; kokiri-idle 104.7 -> 113.7; the Market within its spread. =0 off)
        const int64_t n = e ? std::max<int64_t>(0, atoll(e)) : 128;
        if (n) logf("vk: command buffers of %lld draws and dispatches and more cut in two at least (RX_VK_MID_SEG)", (long long)n);
        return n;
    }();
    return v;
}
/// The draws and dispatches one segment is cut at (replay_handle's `per`)
int64_t par_seg_per() {
    static const int64_t v = getenv("RX_VK_PARALLEL_SEG") ? std::max(32, atoi(getenv("RX_VK_PARALLEL_SEG"))) : fine_segments() ? 128 : 160;
    return v;
}
/// The draws and dispatches of a command buffer's stream from h to its end, by the ops' headers alone (the ops replay() counts in
/// dry_work, walked as replay() walks them: one after another to NOP_END)
int64_t count_work(const uint8_t* p) {
    int64_t n = 0;
    for (;;) {
        nvn_op_hdr h;
        std::memcpy(&h, p, sizeof h);
        if (h.op == NOP_END || h.size < sizeof h) return n;
        n += h.op == NOP_DRAW || h.op == NOP_DRAW_IDX || h.op == NOP_DRAW_INDIRECT || h.op == NOP_DRAW_MESH || h.op == NOP_DISPATCH ||
             h.op == NOP_DISPATCH_INDIRECT;
        p += h.size;
    }
}
/// (step 5) the dry pass's points, uniform updates and condition places, made again from the headers of the stream h..stop (stop: where
/// the dry pass ended, or null: the stream's end) and compared with what it made; dry_ns: its time
void dryrb_compare(const uint8_t* h, const uint8_t* stop, size_t ub0, size_t cond0, uint64_t serial0, int64_t total, int64_t dry_ns) {
    const auto t0 = std::chrono::steady_clock::now();
    struct U {
        const uint8_t* bytes;
        uint64_t dst, n;
        int64_t at;
    };
    std::vector<const uint8_t*> ends;
    std::vector<U> us;
    struct C {
        int64_t at;
        bool enable;
        uint8_t on;
    };
    std::vector<C> conds;   // (a render condition op, and with occ_mode 6 a render enable op too: each makes one entry)
    const bool enable_makes = occ_mode() == 6;
    ends.reserve((size_t)total + 8);
    int64_t ops = 0, work = 0;
    for (const uint8_t* p = h;;) {
        if (stop && p >= stop) break;
        nvn_op_hdr o;
        std::memcpy(&o, p, sizeof o);
        if (o.op == NOP_END || o.size < sizeof o) break;
        ops++;
        if (o.op == NOP_UPDATE_UB && o.size - 8 >= sizeof(nvn_p_update_ub)) {
            const auto u = payload<nvn_p_update_ub>(p + 8, o.size - 8);
            if (u.size && u.size <= o.size - 8 - sizeof u) us.push_back({p + 8 + sizeof u, u.dst, u.size, work});
        } else if (o.op == NOP_RENDER_COND) {
            conds.push_back({work, false, 0});
        } else if (o.op == NOP_RENDER_ENABLE && enable_makes && o.size - 8 >= sizeof(nvn_p_flag)) {
            conds.push_back({work, true, (uint8_t)(payload<nvn_p_flag>(p + 8, o.size - 8).value != 0)});
        }
        if (o.op == NOP_DRAW || o.op == NOP_DRAW_IDX || o.op == NOP_DRAW_INDIRECT || o.op == NOP_DRAW_MESH || o.op == NOP_DISPATCH ||
            o.op == NOP_DISPATCH_INDIRECT) {
            work++;
            ends.push_back(p + o.size);
        }
        p += o.size;
    }
    int64_t bad_count = work != total, bad_pt = 0, bad_pt_ub = 0, bad_pt_cond = 0, bad_ub = 0, bad_cond = 0;
    std::string first;
    for (const ParPoint& q : par_points) {
        if (q.work < 1 || q.work > work || q.p != ends[(size_t)q.work - 1]) {
            bad_pt++;
            if (first.empty()) first = "point at work " + std::to_string((long long)q.work) + " of " + std::to_string((long long)work) + " is not the header walk's";
            continue;
        }
        int64_t nu = 0, nc = 0;
        for (const U& u : us) nu += u.at < q.work;
        for (const C& c : conds) nc += c.at < q.work;
        if ((int64_t)(q.ub - ub0) != nu) bad_pt_ub++;
        if ((int64_t)(q.cond - cond0) != nc) bad_pt_cond++;
    }
    const size_t made_ub = ub_end() - ub0;
    if (made_ub != us.size()) {
        bad_ub += (int64_t)(made_ub > us.size() ? made_ub - us.size() : us.size() - made_ub);
        if (first.empty()) first = "uniform updates: the dry pass made " + std::to_string((long long)made_ub) + ", the headers show " + std::to_string((long long)us.size());
    }
    for (size_t i = 0; i < us.size() && ub0 + i < ub_end(); i++) {
        const UbUpdate& d = ub_at(ub0 + i);
        if (d.dst != us[i].dst || d.bytes.size() != us[i].n || std::memcmp(d.bytes.data(), us[i].bytes, (size_t)us[i].n)) {
            bad_ub++;
            if (first.empty()) first = "uniform update " + std::to_string((long long)i) + " differs";
        }
    }
    // (the conditions: one entry for each render condition op (and render enable op with occ_mode 6) the dry pass reached: its place in the
    // stream is rebuilt, and an enable's value, which is its payload; a condition's value is what the dry pass read from the GPU's report
    // memory at that moment, which the stream does not hold: it is not compared, and counted)
    const int64_t made = (int64_t)par_conds.size() - (int64_t)cond0;
    if (made != (int64_t)conds.size()) {
        bad_cond = made > (int64_t)conds.size() ? made - (int64_t)conds.size() : (int64_t)conds.size() - made;
        if (first.empty()) first = "render conditions: the dry pass made " + std::to_string((long long)made) + " results, the headers show " + std::to_string((long long)conds.size()) + " ops";
    }
    int64_t cond_values = 0;
    for (size_t i = 0; i < conds.size() && (int64_t)i < made; i++) {
        const CondRes& d = par_conds[cond0 + i];
        if (d.at != serial0 + (uint64_t)conds[i].at || (conds[i].enable && (d.on != conds[i].on || d.gate != 0))) {
            bad_cond++;
            if (first.empty()) first = "render condition entry " + std::to_string((long long)i) + " differs";
        }
        cond_values += !conds[i].enable;
    }
    dryrb_cond_unrebuilt += cond_values;
    dryrb_passes++, dryrb_stopped += stop != nullptr, dryrb_ops += ops, dryrb_work += work, dryrb_points += (int64_t)par_points.size();
    dryrb_point_bad += bad_pt, dryrb_point_ub_bad += bad_pt_ub, dryrb_point_cond_bad += bad_pt_cond, dryrb_ub += (int64_t)us.size(), dryrb_ub_bad += bad_ub;
    dryrb_count_bad += bad_count, dryrb_cond += (int64_t)conds.size(), dryrb_cond_bad += bad_cond;
    dryrb_dry_ns += dry_ns;
    dryrb_scan_ns += (int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    if ((bad_count || bad_pt || bad_pt_ub || bad_pt_cond || bad_ub || bad_cond) && dryrb_shown++ < 12)
        logf("vk: dry rebuild: DIFFERENT: %lld work (dry pass %lld), points off %lld (updates %lld, conditions %lld), updates off %lld, conditions off %lld%s%s",
             (long long)work, (long long)total, (long long)bad_pt, (long long)bad_pt_ub, (long long)bad_pt_cond, (long long)bad_ub, (long long)bad_cond,
             first.empty() ? "" : "; ", first.c_str());
    if (dryrb_passes % 500 == 0) {
        const double n = (double)std::max<int64_t>(1, dryrb_passes);
        logf("vk: dry rebuild: %lld dry passes (%lld stopped early): %.1f ops, %.1f draws and dispatches, %.1f points, %.2f uniform updates, %.2f conditions a pass; "
             "off by pass: work count %lld, points %lld (of %lld; their update counts %lld, condition counts %lld), updates %lld (of %lld), conditions' places and enables %lld (of %lld; %lld values read from report memory not rebuilt); "
             "time a pass: the dry pass %.1f us, the header walk %.1f us (%.0f %%), the points' copies %.1f us (%.0f %%, %.2f us each)",
             (long long)dryrb_passes, (long long)dryrb_stopped, dryrb_ops / n, dryrb_work / n, dryrb_points / n, dryrb_ub / n, dryrb_cond / n,
             (long long)dryrb_count_bad, (long long)dryrb_point_bad, (long long)dryrb_points, (long long)dryrb_point_ub_bad, (long long)dryrb_point_cond_bad,
             (long long)dryrb_ub_bad, (long long)dryrb_ub, (long long)dryrb_cond_bad, (long long)dryrb_cond, (long long)dryrb_cond_unrebuilt.load(), dryrb_dry_ns / 1e3 / n, dryrb_scan_ns / 1e3 / n,
             dryrb_dry_ns ? 100.0 * dryrb_scan_ns / dryrb_dry_ns : 0.0, dryrb_copy_ns / 1e3 / n, dryrb_dry_ns ? 100.0 * dryrb_copy_ns / dryrb_dry_ns : 0.0,
             dryrb_copies ? dryrb_copy_ns / 1e3 / dryrb_copies : 0.0);
        logf("vk: dry rebuild: a pass's work ops (draws and dispatches) by part, us a pass (ns an op): the occlusion counter %.1f (%.0f), the written marks of a draw %.1f (%.0f), "
             "of a dispatch %.1f (%.0f), the point section (the state's copy) %.1f (%.0f)",
             dryrb_part_ns[0] / 1e3 / n, (double)dryrb_part_ns[0] / std::max<int64_t>(1, dryrb_part_n[0]), dryrb_part_ns[1] / 1e3 / n,
             (double)dryrb_part_ns[1] / std::max<int64_t>(1, dryrb_part_n[1]), dryrb_part_ns[2] / 1e3 / n,
             (double)dryrb_part_ns[2] / std::max<int64_t>(1, dryrb_part_n[2]), dryrb_part_ns[3] / 1e3 / n,
             (double)dryrb_part_ns[3] / std::max<int64_t>(1, dryrb_part_n[3]));
    }
}
const uint8_t* replay_handle(VkCommandBuffer& cmd, const uint8_t* h, bool may_stop) {
    const int threads = par_threads();
    NvnState& state = *cur_state;
    suspend_at = nullptr;
    if (threads < 2 || !rec_cur || dump_on() || gprof_on() || probe_serial()) {
        if (rec_cur) small_pend_flush();   // (stream SMALL1)
        defer_join_now(kJoinSerialPath);   // (stream JOIN1)
        suspend_ok = may_stop;
        {
            WallAdd wall_whole(rwall.whole_ns);
            rwall.whole++;
            replay(cmd, state, h);
        }
        suspend_ok = false;
        return suspend_at;
    }
    // the dry pass: the state at every 64 draws and dispatches, the render conditions, the uniform updates
    occ_stop_at = nullptr;
    const auto t_dry0 = std::chrono::steady_clock::now();
    const NvnState start = state;
    const size_t ub0 = ub_end();
    // (stream JOIN1) a join pending (RX_VK_DEFER_JOIN): its segments read par_conds and the uniform updates, so this dry pass appends to
    // them (par_conds is not reset: this command buffer's conditions follow, from cond0) and holds ub_grow_mu as an early dry pass does
    const bool pend_before = !small_pend.empty();   // (stream SMALL1: their render conditions stay: this one's follow)
    const size_t cond0 = defer_group || pend_before ? par_conds_n.load(std::memory_order_acquire) : 0;
    if (defer_group) {
        par_points.clear(), dry_work = 0;
        ub_growing.store(true, std::memory_order_relaxed);
    } else if (pend_before) {
        par_points.clear(), dry_work = 0;
    } else {
        par_points.clear(), par_conds_reset(), dry_work = 0;
    }
    const uint64_t serial0 = occ_serial;   // (TICK-033: the segments' draws numbered from here)
    // (TICK-056, RX_VK_PRESYNC_EARLY) the mirrors' pre-sync on a worker while the dry pass runs (once the workers are started): see
    // PresyncEarly
    presync_kick_at = par_pool.started ? presync_early_at() : 0;
    if (presync_kick_at) defer_join_now(kJoinPresyncKick);   // (stream JOIN1: its copies are made on a worker, ahead of rec_cur: not beside segments)
    presync_early.r = nullptr;
    // (and at the dry pass's start when this thread's command buffer of the same order in the last frame was cut into segments:
    // the frame's big ones come in the same places frame after frame)
    thread_local uint64_t pk_frame = ~0ull, pk_big_last = 0, pk_big_now = 0;
    thread_local int pk_ord = 0;
    if (texture_frame_no() != pk_frame) pk_frame = texture_frame_no(), pk_big_last = pk_big_now, pk_big_now = 0, pk_ord = 0;
    const int pk_this = std::min(pk_ord++, 63);
    if (presync_kick_at && !seg_early_on() && (pk_big_last >> pk_this & 1)) presync_early_start(), presync_kick_at = 0;
    // (segments of ~RX_VK_PARALLEL_SEG draws and dispatches (default 160), taken in order by the threads and submitted
    // as each is done with those before it: the GPU starts on the first while the rest are recorded)
    static const int64_t per = getenv("RX_VK_PARALLEL_SEG") ? std::max(32, atoi(getenv("RX_VK_PARALLEL_SEG"))) : fine_segments() ? 128 : 160;
    // (TICK-050) RX_VK_PARALLEL_ROUNDS=1: no more segments than recorders, so that they are all recorded in one round (TICK-049:
    // ~830 draws gave 5 segments on 4 workers, the fifth recorded alone after the others). RX_VK_PARALLEL_SELF=1 (with it): the
    // replay thread records the first segment itself instead of only waiting, one recorder more; =2: it also takes segments
    // no worker has started yet before it waits for one (the pool's queue, in order). (TICK-054) ROUNDS on and SELF=2 by default
    // (=0: off): the frame is one serial loop through the Presentation Thread's replay, and its own segment was the slowest
    static const bool one_round = getenv("RX_VK_PARALLEL_ROUNDS") ? atoi(getenv("RX_VK_PARALLEL_ROUNDS")) != 0 : !fine_segments();
    static const int self_mode = getenv("RX_VK_PARALLEL_SELF") ? std::clamp(atoi(getenv("RX_VK_PARALLEL_SELF")), 0, 2) : 2;
    static const bool self_rec = self_mode >= 1, self_help = self_mode >= 2;
    const int recorders = mkwvk::segment_plan::recorders(threads, self_rec);
    // (TICK-050, RX_VK_PARALLEL_BALANCE=1) the boundaries placed by recording time, not by count: the first draws of a command
    // buffer cost ~2-3 times the last ones a draw (castle-move: 5.9 against 1.8 us), so equal counts left the first segment the
    // slowest. Each large command buffer of a frame (by its order in the frame) keeps the time its segments took over its length
    // (segment_plan::Profile, an average over frames); the boundaries cut that into equal parts, at the nearest point
    static const bool balance = !getenv("RX_VK_PARALLEL_BALANCE") || atoi(getenv("RX_VK_PARALLEL_BALANCE")) != 0;   // (TICK-054: on by default)
    static mkwvk::segment_plan::Profile profiles[4];
    // (TICK-056, RX_VK_SEG_EARLY: by this thread's command buffer order in the frame, pk_this, up to 64: each one's draws and
    // dispatches the last time and its time profile. The profiles above are by the order among the dry passes, the fourth and
    // later ones sharing one)
    thread_local int64_t pk_total[64];
    thread_local mkwvk::segment_plan::Profile pk_profile[64];
    static uint64_t prof_frame = ~0ull;
    static int prof_ord = 0;
    if (texture_frame_no() != prof_frame) prof_frame = texture_frame_no(), prof_ord = 0;
    const int prof_at = std::min(prof_ord++, 3);
    mkwvk::segment_plan::Profile& profile = profiles[prof_at];
    static const int only_boundary = getenv("RX_VK_PARALLEL_BOUNDARY") ? atoi(getenv("RX_VK_PARALLEL_BOUNDARY")) : 0;
    // (TICK-056, RX_VK_SEG_EARLY=1) the segments handed out as the dry pass passes their boundaries, planned from this command
    // buffer's last frame (its draw count and time profile) when it was cut then: replay_handle_early
    if (seg_early_on() && par_pool.started && !presync_early.r && !only_boundary && balance && (pk_big_last >> pk_this & 1)) {
        // (the plan comes from the last frame's command buffer of this order: its draw count and time profile. It only says where
        // to look for boundaries: every boundary is a point this dry pass keeps in this command buffer's own stream, and a segment
        // is handed out only once the dry pass is past its end. A buffer that differs (a scene change, a menu, a cutscene, a new
        // size, another draw count) moves the boundaries or leaves planned ones unreached (those slots unused, the last segment
        // the rest); none reached: the whole buffer recorded on this thread. Too small a last count: the old path)
        const int64_t last_total = pk_total[pk_this];
        int nplan = mkwvk::segment_plan::segment_count(last_total, per, recorders, seg_cap(), one_round);
        nplan = mkwvk::segment_plan::with_mid(nplan, last_total, seg_cap(), mid_seg_min());   // (stream SMALL1)
        if (nplan >= 2) {
            int64_t plan[kMaxBatch] = {};
            mkwvk::segment_plan::balanced_targets(pk_profile[pk_this], nplan, last_total, plan, seg_tail());
            if (early_gpu_mode() >= 2) plan[0] = std::min(plan[0], early_gpu_first());   // (stream C1: the GPU's first work sooner)
            int64_t total_now = 0;
            bool cut = false;
            std::vector<PendingSmall> pre;   // (stream SMALL1: the small command buffers before this one, for the first job of its group)
            if (!small_pend.empty() && nplan + 1 <= kMaxBatch) pre = std::move(small_pend), small_pend.clear();
            small_pend_flush();   // (none left, or too many segments for a job more)
            const uint8_t* const ret = replay_handle_early(cmd, h, may_stop, nplan, plan, self_help, pk_profile[pk_this], &total_now, &cut, std::move(pre));
            pk_total[pk_this] = total_now;
            if (cut) pk_big_now |= 1ull << pk_this;
            seg_early_count(cut ? 0 : 1);
            return ret;
        }
        seg_early_count(2);
    }
    // (TICK-061, D2/D3) RX_VK_DRY_LEAN=1 (off by default): the dry pass copies the state (NvnState, ~27 KB: 8 stages' texture,
    // sampler and image handles, the buffers, 1 KB of push constants) at every point (each 32 draws and dispatches): ~26 copies
    // in a big command buffer, of which the segments use at most kMaxBatch - 1; and up to ten in a small one that is never cut.
    // Here a header-only walk of the stream (count_work: the same ops the dry pass counts, up to NOP_END) gives the count T first,
    // and the dry pass keeps only the points the boundaries below can be at:
    // - T under two segments' worth (segment_count(T) == 1, D2): none. dry_work <= T (the dry pass counts the same ops and may
    //   stop sooner, at a wait or a report), and segment_count is monotonic in its count, so the command buffer is one segment
    //   whatever the dry pass finds, and one segment needs no point (record_segment starts from `start`).
    // - Else, only with RX_VK_DRY_LEAN=2 (D3; =1 keeps every point here): for each planned boundary k, the multiples of the point interval on either side of its target want_k, computed
    //   as below from T and the same profile (nothing changes the profile in between). The boundary search takes, among the kept
    //   points, the nearest to want_k (balance; ties to the first, the lower) or the first at or after it: both are one of those
    //   two multiples of all the points there are, so when the dry pass ends at T (no stop) the chosen points, and so the segments,
    //   are the ones it chose with every point kept. When it stops sooner the boundaries come from the kept points it reached:
    //   other boundaries, or fewer, and any point is a valid boundary (the segments replay the stream from the state there), which
    //   is what RX_VK_PARALLEL_BOUNDARY / MINWORK already rely on. Measured in play (TICK-061), =2 gave other segments than every
    //   point did (the replay thread's own segment ~280 draws against ~180, +0.8 ms): the dry pass's count and the header count
    //   differ there (not found why yet), so =2 stays a diagnosis.
    // The dry pass's other products (reports, conditions, uniform updates, events, written marks) are made as before; nothing but
    // the copies is left out. (RX_VK_SEG_EARLY's path keeps every point: it does not come here.)
    LeanPoints lean;
    if (dry_lean_on() && !only_boundary) {
        const int64_t pe = par_point_every();
        const int64_t T = count_work(h);
        int nplan = mkwvk::segment_plan::segment_count(T, per, recorders, seg_cap(), one_round);
        nplan = mkwvk::segment_plan::with_mid(nplan, T, seg_cap(), mid_seg_min());   // (stream SMALL1)
        // (RX_VK_DRY_LEAN=1: the one-segment case only, exact whatever the dry pass finds. =2: the planned boundaries too, which
        // is exact only when the dry pass reaches the counted end; measured (TICK-061 screen 2) the segments came out other than
        // with every point (the first ~280 draws against ~180), the replay thread's own segment +0.8 ms: so =2 is not for play)
        static const int lean_mode = getenv("RX_VK_DRY_LEAN") ? atoi(getenv("RX_VK_DRY_LEAN")) : 0;
        if (nplan >= 2 && lean_mode >= 2) {
            int64_t want[kMaxBatch] = {};
            if (balance) mkwvk::segment_plan::balanced_targets(profile, nplan, T, want, seg_tail());
            for (int k = 1; k < nplan; k++) {
                const int64_t w = balance ? want[k - 1] : T * k / nplan;
                const int64_t lo = w / pe * pe;
                lean.work[lean.n++] = lo, lean.work[lean.n++] = lo + pe;
            }
        }
        if (nplan < 2 || lean_mode >= 2) lean_points = &lean;
    }
    rmode = Mode::Dry;
    drawcap_dry_epoch++;   // (WP3 step 7: a new dry pass: the marks' sets seen are forgotten)
    VkCommandBuffer none = cmd;
    suspend_ok = may_stop;
    jt_mark(13, 0);
    feed_set(mkwvk::feed::kDry);   // (stream REPLAY2)
    replay(none, state, h);
    feed_set(mkwvk::feed::kWhole);
    jt_mark(14, 0);
    if (lean_points) {
        lean_points = nullptr;
        static int64_t passes;
        if (++passes % 2000 == 0) {
            logf("vk: the dry pass's states (RX_VK_DRY_LEAN): %.2f kept and %.2f not copied a dry pass (2000 dry passes)",
                 st_lean_kept / 2000.0, st_lean_left / 2000.0);
            st_lean_kept = st_lean_left = 0;
        }
    }
    suspend_ok = false;
    rmode = Mode::Serial;
    if (defer_group) {   // (stream JOIN1: this dry pass ran beside the segments of the command buffer before it; nothing is appended from here on)
        defer_check_beside(kDeferDry);
        ub_growing.store(false, std::memory_order_release);
        if (defer_join_mode() == 1) defer_join_now(kJoinSerialPath);   // (1: its serial recording below is not beside them)
    }
    const uint8_t* const occ_stop = suspend_at ? nullptr : occ_stop_at;   // (TICK-033: stopped for a report's count)
    const uint8_t* const stop = suspend_at ? suspend_at : occ_stop;     // (the segments end there)
    const int64_t total = dry_work;
    pk_total[pk_this] = total;
    if (dryrb_on())   // (WP3 step 5: compare only; nothing it makes is used)
        dryrb_compare(h, stop, ub0, cond0, serial0, total, (int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_dry0).count());
    static double dry_ms, seg_ms, segs_n;
    static int64_t timed;
    dry_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_dry0).count();
    if (wall_fine_on()) rwall.dry_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_dry0).count();
    int nseg = mkwvk::segment_plan::segment_count(total, per, recorders, seg_cap(), one_round);
    nseg = mkwvk::segment_plan::with_mid(nseg, total, seg_cap(), mid_seg_min());   // (stream SMALL1)
    int64_t wants[kMaxBatch] = {};
    if (balance) mkwvk::segment_plan::balanced_targets(profile, nseg, total, wants, seg_tail());
    std::vector<Segment> seg;
    seg.push_back({h, nullptr, &start, ub0, cond0, serial0});
    // (RX_VK_PARALLEL_BOUNDARY=<k>, diagnosis: only the k-th boundary of each command buffer splits it, and its program's code keys are logged,
    // to find which boundary a wrong picture comes from)
    for (int k = 1; k < nseg; k++) {
        if (only_boundary && k != only_boundary) continue;
        const int64_t want = balance ? wants[k - 1] : total * k / nseg;
        const ParPoint* at = nullptr;
        if (balance) {   // (the nearest point: the first at or after it leaned every segment long)
            for (const ParPoint& q : par_points)
                if (!at || std::llabs(q.work - want) < std::llabs(at->work - want)) at = &q;
            if (at && (at->work <= (int64_t)(seg.back().serial - serial0) || at->work >= total)) at = nullptr;
        } else {
            for (const ParPoint& q : par_points)
                if (q.work >= want) { at = &q; break; }
        }
        if (!at || at->p == seg.back().p) continue;
        // (RX_VK_PARALLEL_MINWORK=<n>, diagnosis: no boundary before that many draws and dispatches of the command buffer)
        static const int64_t min_work = getenv("RX_VK_PARALLEL_MINWORK") ? atoll(getenv("RX_VK_PARALLEL_MINWORK")) : 0;
        if (at->work < min_work) continue;
        if (only_boundary) {
            static std::set<std::string> seen;
            const std::string keys = program_code_keys(at->s);
            if (seen.insert(keys).second && seen.size() < 40) logf("vk: parallel boundary %d at work %lld of %lld: program%s", k, (long long)at->work, (long long)total, keys.c_str());
        }
        seg.back().end = at->p;
        seg.back().serial_end = serial0 + (uint64_t)at->work;
        seg.push_back({at->p, nullptr, &at->s, at->ub, at->cond, serial0 + (uint64_t)at->work});
    }
    seg.back().end = stop;
    presync_kick_at = 0;
    if (seg.size() > 1) pk_big_now |= 1ull << pk_this;
    if (presync_early.r) presync_early_finish(seg.size() > 1);   // (TICK-056: its copies ahead of rec_cur, on every path below)
    if (seg.size() == 1 && small_prefix_on() && burst_open && !occ_stop && !defer_group && small_pend.size() < 24 &&
        (!small_pend.empty() || total >= small_prefix_min())) {
        // (stream SMALL1) in a burst (the pieces of the queues that wait for each other go into one recording): only the dry pass is
        // made here, up to a wait it stopped at; the recording is left to the first job of the next big command buffer's group
        // (replay_handle_early), or, if no such comes before the recording ends, to small_pend_flush
        PendingSmall e;
        e.start = std::make_unique<NvnState>(start);
        e.g = {h, stop, e.start.get(), ub0, cond0, serial0};
        e.work = total;
        small_pend.push_back(std::move(e));
        small_pend_n++;
        return stop;
    }
    if (seg.size() == 1) {   // (one segment: here, as the dry pass left the reports and conditions)
        small_pend_flush();   // (stream SMALL1: the ones before it first, in order)
        defer_check_beside(kDeferSerialRecord);   // (stream JOIN1: pending only with RX_VK_DEFER_JOIN=2)
        const int64_t sm_t0 = small_log_on() ? wall_now() : 0;
        small_phase_on = sm_t0 != 0;
        {
            WallAdd wall_whole(rwall.whole_ns);
            rwall.whole++;
            record_segment(cmd, seg[0]);
        }
        small_phase_on = false;
        if (sm_t0) small_count(h, stop, total, (int64_t)(std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t_dry0).count()) - (wall_now() - sm_t0), wall_now() - sm_t0);
        return occ_stop ? occ_go_on(cmd, occ_stop, may_stop, nullptr) : stop;
    }
    small_pend_flush();   // (stream SMALL1: the small command buffers before it, recorded here as before)
    defer_join_now(kJoinMultiSeg);   // (stream JOIN1: its own segments' tables and slots)
    if (!par_pool.started) {
        par_pool.started = true;
        // (TICK-052) RX_VK_PARLOCK_SPIN=<n> (TICK-054: default 4000; 0: no spin): ParLock spins that many times before it sleeps. It is held ~0.1-0.6 us a
        // taking, but a taker that found it held slept in the kernel and woke ~9 us later (castle-move: 70 such waits a command buffer,
        // 0.6 ms of the recording threads'). 0: no spin, as before
        {
            static const int spin = getenv("RX_VK_PARLOCK_SPIN") ? std::max(0, atoi(getenv("RX_VK_PARLOCK_SPIN"))) : 4000;   // (TICK-054: 4000 by default)
#ifdef _WIN32   // (libc++'s recursive_mutex is a CRITICAL_SECTION there)
            static_assert(sizeof(std::recursive_mutex) >= sizeof(CRITICAL_SECTION));
            if (spin) SetCriticalSectionSpinCount(reinterpret_cast<CRITICAL_SECTION*>(par_mu.native_handle()), (DWORD)spin);
#endif
            logf("vk: parallel replay: ParLock spins %d times before it waits (RX_VK_PARLOCK_SPIN); destroyed textures in a ring "
                 "(RX_VK_GONE_RING) %s; wide pool table (RX_VK_TL_POOLS_WIDE) %s; a point every %d draws (RX_VK_PARALLEL_POINT)", spin,
                 texture_gone_ring_on() ? "on" : "off", getenv("RX_VK_TL_POOLS_WIDE") && atoi(getenv("RX_VK_TL_POOLS_WIDE")) == 0 ? "off" : "on",
                 getenv("RX_VK_PARALLEL_POINT") ? (atoi(getenv("RX_VK_PARALLEL_POINT")) <= 0 ? 64 : std::clamp(atoi(getenv("RX_VK_PARALLEL_POINT")), 8, 256)) : 32);
        }
        for (int i = 0; i < threads; i++) std::thread(par_worker_main, i, threads).detach();
        logf("vk: parallel replay: big command buffers recorded on %d threads in segments of ~%lld draws and dispatches%s%s",
             threads, (long long)per, one_round ? ", in one round (RX_VK_PARALLEL_ROUNDS)" : "",
             self_rec ? (self_help ? ", the replay thread recording the first and helping (RX_VK_PARALLEL_SELF=2)"
                                   : ", the replay thread recording the first (RX_VK_PARALLEL_SELF)") : "");
    }
    // what came before, to the GPU now (its uploads included); then each segment into a recording of its own (its
    // command buffer and uploads), recorded in order by the threads and submitted in order as they are done
    Recording& r = *rec_cur;
    feed_set(mkwvk::feed::kPresync);   // (stream REPLAY2)
    end_pass(r.cmd);
    full_barrier(r.cmd);
    memory_sync_mirrors_before_segments();   // (in r's uploads, ahead of every segment)
    jt_mark(19, 0);
    submit_recording(r, false);
    jt_mark(20, 0);
    uint64_t& seq = par_seq;   // (the segments' order, across submissions: a recording's uploads precede it)
    const uint64_t base = ++seq;
    seq += seg.size();
    memory_rb_segments_begin(base, seg.size());   // (their order in the queue: memory_rb_refresh)
    struct Job {
        Recording* r;
        Segment g;
        uint64_t order;
        int index = 0;
        std::atomic<bool> done{false};
        bool uploads = false;
        int inits = 0;   // (texture_segment_end's)
        int64_t t0 = 0, t1 = 0;   // (TICK-050: its recording's start and end, steady clock ns)
    };
    std::vector<std::unique_ptr<Job>> jobs;
    const bool setup_here = seg_setup_par_on() && ts_pool;   // (TICK-061, D7: see begin_segment_slot)
    feed_set(mkwvk::feed::kJobs);   // (stream REPLAY2)
    for (size_t k = 0; k < seg.size(); k++) {
        auto j = std::make_unique<Job>();
        if (setup_here) {
            j->r = &begin_segment_slot(rec_cur_value);
        } else {
            j->r = &begin_segment_recording(rec_cur_value);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkResetCommandPool(dev.device, j->r->upload_pool, 0);
            vkBeginCommandBuffer(j->r->upload, &bi);
            diag_cb_role(j->r->upload, 'U');
            gpu_time_begin(*j->r);   // (TICK-057: the segments' GPU time too, in the trace's gpu_ms and gaps and the late waits' tail)
        }
        ts_recseq[j->r->slot] = rec_seq;   // (RX_VK_TL: shown with r, the recording they follow, submitted above)
        j->g = seg[k];
        j->order = base + k;
        j->index = (int)k;
        jobs.push_back(std::move(j));
    }
    jt_mark(21, 0);
    std::vector<VkCommandBuffer> inits;   // (each one's init command buffer, begun)
    {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        for (auto& jp : jobs)
            if (jp->r->init && vkResetCommandPool(dev.device, jp->r->init_pool, 0) == VK_SUCCESS &&
                vkBeginCommandBuffer(jp->r->init, &bi) == VK_SUCCESS)
                { diag_cb_role(jp->r->init, 'I'); inits.push_back(jp->r->init); }
            else
                break;
    }
    if (inits.size() != jobs.size()) {
        // (one could not be begun: no worker has started, and the segments are not recorded. The whole command buffer is
        // recorded here as one segment, as a short one is, into what follows (the post-part as below): its new images are
        // made in queue order. The segments' recordings go unsubmitted; their slots come round again as unused ones)
        static int told;
        if (told++ < 8) logf("vk: parallel replay: a segment's init command buffer could not be begun: recorded on the replay thread");
        texture_set_segment(++seq);
        Recording& rest = begin_recording(rec_cur_value);
        full_barrier(rest.cmd);
        rec_cur = &rest;
        cmd = rest.cmd;
        rec_parts++;
        Segment whole = seg[0];
        whole.end = stop;
        whole.serial_end = UINT64_MAX;
        {
            WallAdd wall_whole(rwall.whole_ns);
            rwall.whole++;
            record_segment(cmd, whole);
        }
        return occ_stop ? occ_go_on(cmd, occ_stop, may_stop, nullptr) : stop;
    }
    const SegTableRef seg_table = texture_segments_begin(inits.data(), inits.size());
    const MemView seg_view = memory_view();   // (stream REC1)
    const auto t_seg0 = std::chrono::steady_clock::now();
    int64_t locks0, wait0;
    par_counts_sum(&locks0, &wait0);
    par_active = true;
    std::condition_variable seg_cv;
    std::mutex seg_mu;
    const auto now_ns = [] { return (int64_t)std::chrono::steady_clock::now().time_since_epoch().count(); };
    // (one segment recorded into its own recording, on any recording thread: a worker, or with RX_VK_PARALLEL_SELF the replay
    // thread for the first. The thread's per-recording state (draw_begin_recording, texture_begin_recording) is set for it here;
    // the replay thread's is set again by begin_recording for what follows the segments, below)
    const auto record_job = [&seg_cv, &seg_mu, &now_ns, &seg_table, seg_view, setup_here](Job* j) {
        j->t0 = now_ns();
        work_seg_begin();   // (TICK-061, D6: RX_VK_WORK_LOCAL, vk_work.h; par_active is on until every job is done)
        if (setup_here) segment_begin_here(*j->r);   // (TICK-061, D7)
        texture_set_segment(j->order);
        texture_segment_worker(seg_table, j->index);
        memory_recording_thread(j->r->value, seg_view);   // (stream REC1)
        texture_begin_recording(j->r->upload, j->r->value);
        draw_begin_recording(j->r->slot, j->r->cmd, j->r->value);
        VkCommandBuffer c = j->r->cmd;
        const int64_t ta = par_stats_on ? now_ns() : 0;
        record_segment(c, j->g);
        const int64_t tc = par_stats_on ? now_ns() : 0;
        j->uploads = texture_uploads_recorded();
        j->inits = texture_segment_end(*seg_table, j->index);   // (after its last new image)
        texture_segment_worker(nullptr, -1);
        memory_recording_thread_end();
        gpu_time_end(*j->r, j->uploads);   // (TICK-057)
        host_read_barrier(c);
        vkEndCommandBuffer(j->r->upload);
        vkEndCommandBuffer(j->r->cmd);
        work_seg_end();   // (TICK-061, D6)
        j->t1 = now_ns();
        feed_note_ready(j->r->slot, 1, j->t1);   // (stream ORDER3)
        par_stats_segment_parts(j->t0, ta, tc, j->t1);
        {
            std::lock_guard l(seg_mu);
            j->done = true;
        }
        seg_cv.notify_all();
    };
    const size_t first_pooled = self_rec ? 1 : 0;   // (the replay thread's own: jobs[0])
    // (TICK-052) RX_VK_PARALLEL_AFFINITY=1: a segment's place goes to the same worker in every command buffer (place k to worker
    // k mod workers, after the replay thread's own), so a worker records about the same draws frame after frame: its own caches
    // (views by handle, the programs' texture slots, picks, pipelines, buffer binds) and its core's hold them. Off: the first idle
    // worker takes the next segment, and a segment's first draws cost ~2x its later ones (castle-move: 7 against 3.8 us)
    static const bool affinity = getenv("RX_VK_PARALLEL_AFFINITY") && atoi(getenv("RX_VK_PARALLEL_AFFINITY")) != 0;
    {
        std::lock_guard lk(par_pool.mu);
        for (size_t k = first_pooled; k < jobs.size(); k++) {
            Job* j = jobs[k].get();
            (affinity ? par_pool.own[(k - first_pooled) % (size_t)std::min(threads, 8)] : par_pool.jobs)
                .push_back([j, &record_job] { record_job(j); });
            par_pool.pending++;
        }
    }
    par_pool.posted.fetch_add(1, std::memory_order_release);
    par_pool.cv.notify_all();
    jt_mark(17, jobs.size());   // (TICK-054: the segments handed out: the setup since the dry pass's end)
    feed_set(mkwvk::feed::kOwn);   // (stream REPLAY2)
    if (self_rec) record_job(jobs[0].get());
    feed_set(mkwvk::feed::kJoin);
    jt_mark(18, 0);
    bool init_lost = false;
    int64_t pt_wait_ns = 0;   // (TICK-050: the replay thread waiting for segments, in seg_cv)
    for (size_t ji = 0; ji < jobs.size(); ji++) {   // (in order, each as soon as it is done)
        Job* j = jobs[ji].get();
        // (RX_VK_PARALLEL_SELF=2) before waiting: a segment no worker has taken yet, recorded here as a worker would
        while (self_help && !j->done.load()) {
            std::function<void()> fn;
            {
                std::lock_guard lk(par_pool.mu);
                if (par_pool.jobs.empty()) break;
                fn = std::move(par_pool.jobs.front());
                par_pool.jobs.pop_front();
            }
            fn();
            std::lock_guard lk(par_pool.mu);
            if (--par_pool.pending == 0) par_pool.done.notify_all();
        }
        {
            const int64_t w0 = now_ns();
            jt_mark(9, (uint64_t)j->index);
            spin_before_sleep([j] { return j->done.load(std::memory_order_acquire); });   // (stream ORDER3, RX_VK_POOL_SPIN)
            std::unique_lock l(seg_mu);
            seg_cv.wait(l, [j] { return j->done.load(); });
            pt_wait_ns += now_ns() - w0;
            jt_mark(10, (uint64_t)j->index);
        }
        if (j->inits < 0) init_lost = true;   // (its init command buffer could not be ended: the replay stops, below)
        if (init_lost) continue;              // (nothing from it on is submitted)
        // (stream ORDER1, RX_VK_SEG_MERGE) the segments after it that are already recorded go in the same submit, in order: their
        // command buffers one after the other as separate submits would have them. One fence for the group (the last one's)
        constexpr size_t kMerge = FenceGroup::kMax;
        VkCommandBufferSubmitInfo cb[kMerge * 3];
        for (auto& c : cb) c = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        Job* member[kMerge];
        uint32_t n = 0;
        size_t gn = 0;
        const auto add = [&](Job* q) {
            if (q->inits > 0) cb[n++].commandBuffer = q->r->init;   // (new images made in it or after it: first in the queue)
            if (q->uploads) cb[n++].commandBuffer = q->r->upload;
            cb[n++].commandBuffer = q->r->cmd;
            member[gn++] = q;
        };
        add(j);
        if (seg_merge_on())
            while (gn < kMerge && ji + 1 < jobs.size() && jobs[ji + 1]->done.load(std::memory_order_acquire) && jobs[ji + 1]->inits >= 0)
                add(jobs[++ji].get());
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = n;
        si.pCommandBufferInfos = cb;
        late_fix_wait_unlocked();   // (TICK-060)
        DrvTime drv_time(drvwall.qs_ns, drvwall.qs_n);
        std::lock_guard lk(dev.present_mu);
        queue_flush_locked();
        for (size_t q = 0; q < gn; q++) gpu_time_segment_submitted(*member[q]->r);   // (the blits' places among the timed recordings)
        for (size_t q = 0; q < gn; q++) feed_note_sent(member[q]->r->slot);   // (stream ORDER3)
        Recording& owner = *member[gn - 1]->r;
        const VkResult res = vkQueueSubmit2(dev.queue, 1, &si, owner.fence);
        if (wall_fine_on()) drvwall.seg_n.fetch_add(1, std::memory_order_relaxed), drvwall.seg_cbs.fetch_add((int64_t)gn, std::memory_order_relaxed);
        for (size_t q = 0; q < gn; q++) member[q]->r->submitted = res == VK_SUCCESS;
        if (res == VK_SUCCESS && comp_on()) {   // (stream ORDER2: the completion thread has the group's fence; no FenceGroup)
            Recording* ms[kMerge];
            for (size_t q = 0; q < gn; q++) ms[q] = member[q]->r;
            comp_submit(owner, ms, (int)gn);
        } else if (gn > 1 && res == VK_SUCCESS) {
            FenceGroup& g = fence_groups[owner.slot];
            g.n = (int)gn;
            for (size_t q = 0; q < gn; q++) g.m[q] = member[q]->r, member[q]->r->grp_owner = owner.slot;
        }
        if (res != VK_SUCCESS) logf("vk: segment submit %llu failed (%d)", (unsigned long long)j->r->value, (int)res);
        if (res == VK_ERROR_DEVICE_LOST) device_lost();
    }
    {
        std::unique_lock lk(par_pool.mu);
        par_pool.done.wait(lk, [] { return par_pool.pending == 0; });
    }
    if (init_lost)   // (every worker done: none is left with a job)
        replay_fatal("a parallel replay segment's init command buffer could not be ended: new images lost their first layout "
                     "change, and the work after it may use them");
    par_active = false;
    seg_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_seg0).count();
    if (wall_fine_on()) rwall.seg_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_seg0).count(), rwall.big++;
    segs_n += (double)seg.size();
    static double wait_ms, locks_n;
    {
        int64_t locks1, wait1;
        par_counts_sum(&locks1, &wait1);
        wait_ms += (wait1 - wait0) / 1e6, locks_n += (double)(locks1 - locks0);
    }
    // (TICK-050) the slowest and fastest segment's recording, the rounds, the replay thread's wait for its segments and its own
    // segment's recording (RX_VK_PARALLEL_SELF), and the slowest's worst over the window (a tail)
    static double slow_ms, fast_ms, rounds_n, ptwait_ms, self_ms, slow_max;
    {
        int64_t lo = INT64_MAX, hi = 0;
        for (auto& jp : jobs) lo = std::min(lo, jp->t1 - jp->t0), hi = std::max(hi, jp->t1 - jp->t0);
        slow_ms += hi / 1e6, fast_ms += lo / 1e6, slow_max = std::max(slow_max, hi / 1e6);
        rounds_n += mkwvk::segment_plan::rounds((int)jobs.size(), recorders);
        ptwait_ms += pt_wait_ns / 1e6;
        if (self_rec) self_ms += (jobs[0]->t1 - jobs[0]->t0) / 1e6;
    }
    if (balance) {   // (what each segment took, over its part of the command buffer)
        double from[kMaxBatch], to[kMaxBatch], ms[kMaxBatch];
        size_t m = 0;
        for (size_t k = 0; k < jobs.size() && k < (size_t)kMaxBatch && total > 0; k++, m++) {
            const uint64_t end = k + 1 < jobs.size() ? jobs[k + 1]->g.serial : serial0 + (uint64_t)total;
            from[m] = (double)(jobs[k]->g.serial - serial0) / (double)total, to[m] = (double)(end - serial0) / (double)total;
            ms[m] = (jobs[k]->t1 - jobs[k]->t0) / 1e6;
        }
        mkwvk::segment_plan::profile_add(profile, from, to, ms, m, 0.25);
        if (seg_early_on()) mkwvk::segment_plan::profile_add(pk_profile[pk_this], from, to, ms, m, 0.25);   // (TICK-056)
    }
    // (TICK-050) each place's recording time and its draws and dispatches: whether some places are always the slow ones
    static double place_ms[kMaxBatch], place_work[kMaxBatch], place_n[kMaxBatch];
    for (size_t k = 0; k < jobs.size() && k < (size_t)kMaxBatch; k++) {
        const uint64_t end = k + 1 < jobs.size() ? jobs[k + 1]->g.serial : serial0 + (uint64_t)total;
        place_ms[k] += (jobs[k]->t1 - jobs[k]->t0) / 1e6, place_work[k] += (double)(end - jobs[k]->g.serial), place_n[k]++;
    }
    if (++timed % 240 == 0) {
        logf("vk: parallel replay, a command buffer: dry pass %.2f ms, segments %.2f ms (%.1f of them), lock taken %.0f "
             "times, waited for %.2f ms (all threads); slowest segment %.2f ms (worst %.2f), fastest %.2f ms, %.2f rounds, the "
             "replay thread waited %.2f ms and recorded %.2f ms",
             dry_ms / 240, seg_ms / 240, segs_n / 240, locks_n / 240, wait_ms / 240, slow_ms / 240, slow_max, fast_ms / 240,
             rounds_n / 240, ptwait_ms / 240, self_ms / 240);
        dry_ms = seg_ms = segs_n = wait_ms = locks_n = 0;
        slow_ms = fast_ms = rounds_n = ptwait_ms = self_ms = slow_max = 0;
        char pl[400];
        int n = 0;
        for (int k = 0; k < kMaxBatch && place_n[k] > 0; k++)
            n += snprintf(pl + n, sizeof pl - n, "%s %d: %.2f ms (%.0f draws and dispatches, %.0f%% of them)", k ? "," : "", k,
                          place_ms[k] / place_n[k], place_work[k] / place_n[k], 100.0 * place_n[k] / 240);
        logf("vk: parallel replay, a segment by its place:%s", pl);
        par_stats_log();
        for (int k = 0; k < kMaxBatch; k++) place_ms[k] = place_work[k] = place_n[k] = 0;
    }
    // what follows, after them all (the uniform updates are written to guest memory at the submission's end)
    feed_set(mkwvk::feed::kAfter);   // (stream REPLAY2)
    texture_set_segment(++seq);
    Recording& nr = begin_recording(rec_cur_value);
    full_barrier(nr.cmd);
    rec_cur = &nr;
    cmd = nr.cmd;
    rec_parts += (int)seg.size() + 1;
    return occ_stop ? occ_go_on(cmd, occ_stop, may_stop, jobs.back()->r) : stop;
}

/// (TICK-033, RX_VK_OCC_REAL=4) a dry pass stopped at a condition on a report not read yet: what it covered is recorded (and
/// submitted when last is its last segment's recording, else submitted here); the GPU waited for, the reports read, and the
/// command buffer replayed on from the condition
const uint8_t* occ_go_on(VkCommandBuffer& cmd, const uint8_t* at, bool may_stop, Recording* last) {
    defer_join_now(kJoinOcc);   // (stream JOIN1)
    if (last) recording_wait(*last);
    if (last || occ_sync(cmd)) occ_resolve_all();
    else occ_give_up();
    return replay_handle(cmd, at, may_stop);
}

// ---- the rx_* functions ----

// ---- a benchmark (RX_VK_BENCH=<present>[,<times>], default 50 times): the frame before that present replayed again and
// again, the game held (its next present waits) and the recordings kept (the replayed value the host frees them by
// is held at the frame's start); the replay's CPU time each time, logged. The same frame every time: what a change to
// the replay costs or saves, without the title scenes' differences. ----
std::vector<std::vector<uint64_t>> frame_submits;   // (this frame's submits' handles)
uint64_t frame_first_value = 0;
std::atomic<uint64_t> replayed_hold{0};             // (0: none)

void bench_replay(const std::vector<uint64_t>& handles) {
    const uint64_t value = pushed.load();   // (reached already: no slot waits on it)
    rec_value_now = value;
    ub_first_of_recording = ub_end();
    Recording& first = begin_recording(value);
    rec_shared_note(kRsBeginSubmission);
    memory_begin_submission();
    full_barrier(first.cmd);
    rec_cur = &first, rec_cur_value = value, rec_parts = 0, part_work = 0, part_end_wanted = false;
    VkCommandBuffer cmd = first.cmd;
    for (uint64_t h : handles)
        if (h) replay(cmd, *cur_state, reinterpret_cast<const uint8_t*>(h));
    Recording& r = *rec_cur;
    rec_cur = nullptr;
    end_pass(r.cmd);
    flush_ub_updates(r.cmd);
    rec_shared_note(kRsEndSubmission);
    memory_end_submission(r.cmd);
    full_barrier(r.cmd);
    submit_recording(r, false);
}

void bench_frame(int64_t presents) {
    static int64_t at = -2;
    static int times = 50;
    if (at == -2) {
        at = -1;
        if (const char* e = getenv("RX_VK_BENCH")) {
            at = atoll(e);
            if (const char* c = strchr(e, ',')) times = std::max(1, atoi(c + 1));
        }
    }
    if (at < 0 || presents + 1 != at || frame_submits.empty()) return;
    replayed_hold = std::max<uint64_t>(1, frame_first_value - 1);
    int64_t draws0 = 0, sk = 0, di = 0, pl = 0;
    draw_stats(&draws0, &sk, &di, &pl);
    std::vector<double> ms;
    int64_t prof0[PROF_COUNT];
    prof_full++;   // (every phase timed, not one draw in eight: the A/B differences are small)
    for (int i = 0; i < PROF_COUNT; i++) prof0[i] = prof_ns[i];
    const size_t ub_before = ub_updates.size();
    queue_flush();
    for (int i = 0; i < times; i++) {
        vkDeviceWaitIdle(dev.device);
        ub_updates.resize(ub_before);   // (the last time's uniform updates are written: as if pruned)
        const auto t0 = std::chrono::steady_clock::now();
        for (const auto& h : frame_submits) bench_replay(h);
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    vkDeviceWaitIdle(dev.device);
    prof_full--;
    int64_t draws1 = 0;
    draw_stats(&draws1, &sk, &di, &pl);
    replayed_hold = 0;
    std::vector<double> sorted = ms;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (double v : ms) sum += v;
    logf("vk: bench: the frame before present %lld (%zu submits, %lld draws) replayed %d times: median %.2f ms, min %.2f, "
         "mean %.2f, max %.2f", (long long)at, frame_submits.size(), (long long)((draws1 - draws0) / times), times,
         sorted[sorted.size() / 2], sorted.front(), sum / times, sorted.back());
    static const char* names[PROF_COUNT] = {"submit", "present", "draw", "descriptors", "texture lookups", "uploads",
                                            "pipelines", "programs", "commands", "dispatch", "memory sync",
                                            "queue submit", "slot wait"};
    char line[600];
    int n = snprintf(line, sizeof line, "vk: bench: a replay's time (ms):");
    for (int i = 2; i < PROF_COUNT; i++)
        n += snprintf(line + n, sizeof line - n, " %s %.2f%s", names[i], (prof_ns[i] - prof0[i]) / (double)times / 1e6,
                      i + 1 < PROF_COUNT ? "," : "");
    logf("%s", line);
}

/// A slow submit (over 15 ms): what took its time, logged (60 of them). The stalls in it are exact (PROF, PROF_EXACT); the
/// per-draw phases' cheap part is sampled, one draw in eight (PROF_HOT): an estimate, exact with RX_VK_PROF_ALL=1
struct SlowWatch {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    int64_t prof0[PROF_COUNT];
    const char* what;
    explicit SlowWatch(const char* w) : what(w) { for (int i = 0; i < PROF_COUNT; i++) prof0[i] = prof_ns[i]; }
    ~SlowWatch() {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        static int logged;
        if (ms < 15.0 || logged >= 80 || presents_now < 600) return;   // (after the first load)
        logged++;
        static const char* names[PROF_COUNT] = {"submit", "present", "draw", "descriptors", "texture lookups",
                                                "uploads", "pipelines", "programs", "commands", "dispatch",
                                                "memory sync", "queue submit", "slot wait"};
        char line[600];
        int k = snprintf(line, sizeof line, "vk: slow %s: %.1f ms:", what, ms);
        for (int i = 2; i < PROF_COUNT; i++) {
            const double d = (prof_ns[i] - prof0[i]) / 1e6;
            if (d >= 1.0) k += snprintf(line + k, sizeof line - k, " %s %.1f", names[i], d);
        }
        logf("%s", line);
    }
};

/// The memory work before a submission's recording: the pools mapped, its capture taken, the other writes collected
/// (replay_mu held). In the order of the submits: one behind its queue's stopped one (submit_job) has it done as it comes.
void submit_memory_work(uint64_t value) {
    WallAdd wall_mem(rwall.mem_ns);
    PROF(PROF_MEMSYNC);
    jt_mark(15, value);
    struct JtEnd { ~JtEnd() { jt_mark(16, 0); } } jt_end;
    const auto m0 = std::chrono::steady_clock::now();
    sub_complete_before_submit();   // (stream SUB1: the capture waits for write-backs of the submission before, whose end is sent first)
    memory_sync();
    // (the capture takes only the mirrored pools' pages, the collection the rest: skipping it whenever a capture was
    // taken, which with the replay thread is at every submit, left every other CPU write uncollected. Textures never
    // saw them: MK World's font cache kept its first glyphs (the menus lost letters), CPU-streamed terrain went stale)
    const auto m1 = std::chrono::steady_clock::now();
    memory_take_capture(value, completed());
    const auto m2 = std::chrono::steady_clock::now();
    memory_collect_written();
    const auto m3 = std::chrono::steady_clock::now();
    {   // (every 600 submits: what the memory work before a submit's recording cost)
        static double a, b, c;
        static int64_t k;
        a += std::chrono::duration<double, std::milli>(m1 - m0).count();
        b += std::chrono::duration<double, std::milli>(m2 - m1).count();
        c += std::chrono::duration<double, std::milli>(m3 - m2).count();
        if (++k % 600 == 0) {
            logf("vk: a submit's memory work (ms): maps %.2f, capture taken %.2f, writes collected %.2f", a / 600, b / 600, c / 600);
            a = b = c = 0;
        }
    }
}

// ---- the game's queues ordered by their events (RX_VK_EVENT_WAITS=0: every submit in the order it came, as before) ----
// MK World's two worker queues pass stages back and forth with events: a command buffer waits (nvnCommandBufferWaitEvent)
// for the other queue's to reach a stage, several times a frame, and the two are submitted one after the other.
// Replayed one after the other on the one Vulkan queue, the first went past waits for work the second had not done
// yet: what that work writes was read before it was written (55% of the waits). Now a submission is replayed as it
// comes as far as its waits allow, and what it recorded goes to the GPU; at a wait not met it stops, and its queue's
// later submits wait behind it (their memory work done in turn). Once another queue's work has signalled the event
// it goes on from there, as on the console, where it would have waited on the GPU. A present, a released texture or
// program, a wait from another thread for the replay, or RX_VK_HOLD_MS (default 3) with one stopped, and the stopped
// ones go on as their waits allow, the oldest past its wait whenever all of them wait. The timeline is signalled as
// far as no older submission is unfinished. (Holding a whole submission until the other queue's came, as this did
// first, had the registrations made meanwhile reach its draws before it: the menus' scenes in rectangles of fog.)
struct LaterSubmit {
    std::vector<uint64_t> handles;
    uint64_t value = 0;
};
struct QueueRun {   // (a queue stopped at a wait)
    bool waiting = false;
    std::vector<uint64_t> handles;   // (the submission it stopped in)
    int cb = 0;                      // (its command buffer, and the wait there)
    const uint8_t* p = nullptr;
    uint64_t value = 0;
    std::deque<LaterSubmit> later;   // (its queue's submits since)
    bool blocked() const { return waiting || !later.empty(); }
    uint64_t oldest() const { return waiting ? value : later.front().value; }
};
std::unordered_map<uint64_t, QueueRun> qruns;
std::atomic<int> blocked_n{0}, drain_waiters{0};    // (queues stopped, for the other threads; those in wait_queue_empty)
std::chrono::steady_clock::time_point blocked_since;
uint64_t done_max = 0, signaled = 0;                // (the newest value recorded whole; the timeline's last signal)
int64_t st_stops, st_resumed, st_forced_waits, st_forced[4], st_resume_captures;   // (made to go by: presents, releases, waits, time)
double st_stopped_max_ms;
bool event_waits_on() {
    static const bool v = !getenv("RX_VK_EVENT_WAITS") || atoi(getenv("RX_VK_EVENT_WAITS")) != 0;
    return v;
}
int hold_ms() {
    // (50: with the replay caught up, the worker queue's submission came up to 16 ms before the one that lets it on;
    // at 3 ms it went past its waits ~80 times a race. The game never waits for it before that submit)
    static const int v = getenv("RX_VK_HOLD_MS") ? std::max(0, atoi(getenv("RX_VK_HOLD_MS"))) : 50;
    return v;
}
const uint8_t* op_next(const uint8_t* p) {
    nvn_op_hdr h;
    std::memcpy(&h, p, sizeof h);
    return p + h.size;
}
nvn_p_wait_event wait_at(const uint8_t* p) {   // (p: a wait op)
    nvn_op_hdr h;
    std::memcpy(&h, p, sizeof h);
    return payload<nvn_p_wait_event>(p + 8, h.size - 8);
}
bool wait_met_at(const uint8_t* p) {
    const nvn_p_wait_event w = wait_at(p);
    ev_cpu_apply();
    return event_wait_met(event_value_in(ev_values, w.gpu), w.mode, w.value);
}
uint64_t oldest_unfinished() {
    uint64_t m = UINT64_MAX;
    for (const auto& [queue, q] : qruns)
        if (q.blocked()) m = std::min(m, q.oldest());
    return m;
}
// ---- (from PR 430, YunaraDebugs) Releases while queues are stopped: kept until the stopped work has gone on, instead of making it
// go at once (drain 1). Made to go early, a queue's work ran before the work it waits for, and about every 13th frame in Kokiri a
// pass read what was not there yet: the ground fog thinner for that frame, the light dimmed. The stopped work runs as before, at
// its wait, a present or hold_ms; the release follows it. RX_VK_RELEASE_DRAIN=1: as before ----
void do_texture_released(const nvn_tex* t);
void do_program_released(const nvn_prog* p);
std::mutex held_mu;   // (its own: sync_order_mu is held while whole submissions replay, and every release waited for them)
std::vector<nvn_tex> held_tex_releases;    // (held_mu)
std::vector<nvn_prog> held_prog_releases;  // (held_mu)
std::atomic<int64_t> st_held_releases{0};
bool hold_releases() {
    static const bool v = !getenv("RX_VK_RELEASE_DRAIN") || atoi(getenv("RX_VK_RELEASE_DRAIN")) == 0;
    return v;
}
void update_blocked() {
    int n = 0;
    for (const auto& [queue, q] : qruns) n += q.blocked();
    if (n && !blocked_n.load()) blocked_since = std::chrono::steady_clock::now();
    blocked_n = n;
    if (!n) {   // (the stopped work has gone on: its releases now)
        std::vector<nvn_tex> ts;
        std::vector<nvn_prog> ps;
        {
            std::lock_guard hl(held_mu);
            ts.swap(held_tex_releases);
            ps.swap(held_prog_releases);
        }
        for (const nvn_tex& t : ts) do_texture_released(&t);
        for (const nvn_prog& p : ps) do_program_released(&p);
    }
}
void log_order_stats() {
    logf("vk: queues ordered by their events: %lld submissions stopped at a wait, %lld went on once it was reached, %lld "
         "waits gone past; made to go by presents %lld, releases %lld, waits for the replay %lld, %d ms %lld (stopped "
         "%.2f ms at most); waits met %lld, not met %lld; captures at a CPU event's wait %lld", (long long)st_stops, (long long)st_resumed,
         (long long)st_forced_waits, (long long)st_forced[0], (long long)st_forced[1], (long long)st_forced[2], hold_ms(),
         (long long)st_forced[3], st_stopped_max_ms, (long long)st_waits_met, (long long)st_waits_unmet,
         (long long)st_resume_captures);
}

// ---- a burst: the pieces replayed one after the other with no memory work between them (a submit's job: its own
// piece and those of the stopped queues it lets on, then theirs again: MK World's two queues pass five or six stages
// back and forth a frame) go into one recording. Each piece had its own, and its memory sync, write-backs and submit:
// ~8 a frame. The burst's recording is tagged with the newest value among them (what is used in it is kept until
// that one is done; the timeline is signalled at its end as far as allowed, as for any). ----
uint64_t burst_value = 0;
void burst_begin(uint64_t value) {
    burst_open = event_waits_on() && !dump_on();
    burst_value = value;
    for (const auto& [queue, q] : qruns) {
        if (q.waiting) burst_value = std::max(burst_value, q.value);
        if (!q.later.empty()) burst_value = std::max(burst_value, q.later.back().value);
    }
}
void finish_recording(uint64_t value);
/// (stream SUB1, RX_VK_SUB_OVERLAP) finish_recording for a submission whose last command buffer's group still has segments recording (defer_group): everything
/// on this thread that finish_recording does before the queue (the recording ended, its uploads and timeline numbers made ready, the memory end's
/// generation fixed), and the rest, the write-backs and the send, left to the thread that puts the group's last segment in the queue
void finish_recording_deferred(uint64_t value) {
    Recording& r = *rec_cur;
    rec_cur = nullptr;
    end_pass(r.cmd);
    flush_ub_updates(r.cmd);
    rec_shared_note(kRsEndSubmission);
    const MemView view = memory_view();
    memory_submission_handoff(view);
    const uint64_t at = timeline_order::signal_at(done_max, oldest_unfinished(), ot_held_present.load(std::memory_order_acquire));
    const bool signal = timeline_order::signal_moves(at, std::max(signaled, tl_signal_sent.load(std::memory_order_acquire))) && !test_cap_suppress();   // (DECOUPLE3: below a present the order thread holds; HANG2: and the CPU catch-up)
    if (signal) signaled = at;
    EarlyGroup& G = *defer_group;
    SubmitPrep P;
    submit_recording(r, signal, at, &P);
    sub_pend = true, sub_pend_value = value, sub_pend_flag.store(true, std::memory_order_release);
    sub_pend_value_a.store(value, std::memory_order_release);
    sub_pend_t0 = std::chrono::steady_clock::now().time_since_epoch().count();
    sub_stats.handoffs.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard sl(G.sub_mu);
    G.tail_prep = P, G.tail_view = view, G.tail_value = r.value, G.sub_value = value;
    G.tail_set.store(true, std::memory_order_release);
    group_tail_send(G);   // (every segment is in the queue already: sent here)
}
void burst_end() {
    if (!burst_open) return;
    burst_open = false;
    ReplayLock lk(false);   // (stream SUB1: a pending group is handed off with the burst's last recording, or completed first)
    if (!rec_cur) {
        sub_complete_now();
        return;
    }
    if (sub_overlap_on() && defer_group && defer_group->deferred && defer_group->egpu && !dump_pending() && !batch_on()) {
        finish_recording_deferred(burst_value);
        return;
    }
    sub_complete_now();
    finish_recording(burst_value);
}

/// The recording being made: ended and submitted, the timeline signalled as far as no older submission is unfinished
void finish_recording(uint64_t value) {
    (void)value;
    small_pend_flush();   // (stream SMALL1: the small command buffers left pending, recorded whole before the recording ends)
    Recording& r = *rec_cur;
    rec_cur = nullptr;
    end_pass(r.cmd);
    flush_ub_updates(r.cmd);
    rec_shared_note(kRsEndSubmission);
    memory_end_submission(r.cmd);
    full_barrier(r.cmd, "barrier (recording end)");
    const uint64_t at = timeline_order::signal_at(done_max, oldest_unfinished(), ot_held_present.load(std::memory_order_acquire));
    const bool signal = timeline_order::signal_moves(at, std::max(signaled, tl_signal_sent.load(std::memory_order_acquire))) && !test_cap_suppress();   // (DECOUPLE3: below a present the order thread holds; HANG2: and the CPU catch-up)
    if (signal) signaled = at;
    submit_recording(r, signal, at);
}

// ---- (hookshot) the synchronous replay on the core kept for the replay ----
// With RX_VK_ASYNC off (the default) a submission is replayed on the thread that submits it, or on whichever thread goes on
// with a queue stopped at an event wait, and the core the host keeps free of the game's threads for the replay thread
// (host->reserved_cpus: hos_reserved_cpus, the last core of the fastest kind) had nothing on it. Now a thread runs there
// while it replays and takes a submission's capture, and goes back to its own processors after: every thread that replays,
// none by name; with RX_VK_ASYNC=1 the replay thread is there already. Ryzen 9 3900X, Kokiri Forest: see the PR.
// RX_VK_REPLAY_PIN=0: off. (Only preferring the core, as the thread's ideal processor with every processor allowed, gained
// nothing there: the pin is what helps)
bool async_on();
// (Windows only: on Linux a thread inherits the affinity of the one that makes it, and the back end's threads made on
// first use inside a replay (the capture's copy helpers, the shader workers, the pool imports...) would all have stayed on
// the reserved core. Windows gives a new thread the process's)
uint64_t replay_pin_mask() {
#if defined(_WIN32)
    static const uint64_t m = [] {
        const char* e = getenv("RX_VK_REPLAY_PIN");
        const uint64_t r = !(e && atoi(e) == 0) && host->reserved_cpus ? host->reserved_cpus() : 0;
        if (r) logf("vk: replays run on logical processors %#llx while they replay (RX_VK_REPLAY_PIN=0: off)", (unsigned long long)r);
        return r;
    }();
    return m;
#else
    return 0;
#endif
}
thread_local int replay_pin_depth = 0;
thread_local DWORD_PTR replay_pin_prev = 0;
struct ReplayPin {
    bool counted = false;
    ReplayPin() {
        if (async_on()) return;
        counted = true;
        if (replay_pin_depth++) return;   // (the outermost one: a submit's replay inside its capture's)
        if (const uint64_t m = replay_pin_mask()) replay_pin_prev = SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)m);
    }
    ~ReplayPin() {
        if (!counted || --replay_pin_depth) return;
        if (replay_pin_prev) SetThreadAffinityMask(GetCurrentThread(), replay_pin_prev), replay_pin_prev = 0;
    }
    ReplayPin(const ReplayPin&) = delete;
    ReplayPin& operator=(const ReplayPin&) = delete;
};

/// A submission's command buffers from command buffer cb (op p; null: its start) on, into recordings of its own,
/// submitted: true when it finished; false when it stopped at a wait not met (may_stop), its place kept in qruns.
/// memory_work: its memory work first (else done as it came)
bool run_submit(const uint64_t* handles, int n, uint64_t value, uint64_t queue, bool memory_work, int cb = 0,
                const uint8_t* p = nullptr, bool may_stop = false) {
    tl_ev("run+", value, queue, cb);
    const int64_t feed_enter = feed_on() ? tl_now() : 0;   // (stream REPLAY2)
    ReplayLock lk(false);   // (stream SUB1: a pending submission is completed where this one first submits or waits)
    FeedPass feed_pass(feed_enter);   // (stream ORDER3)
    feed_set(mkwvk::feed::kSetup);    // (stream REPLAY2)
    tl_ev("run-locked", value);
    struct TlRun { uint64_t v; ~TlRun() { tl_ev("run-", v); } } tl_run{value};
    ReplayPin pin;
    SlowWatch slow("submit");
    PROF(PROF_SUBMIT);
    struct WallSubmit {   // (RX_VK_PROF_FINE: this submission's wall time and draws, in the frame's counters)
        int64_t t0 = 0, d0 = 0;
        WallSubmit() {
            if (!wall_fine_on()) return;
            int64_t sk, di, pl;
            draw_stats(&d0, &sk, &di, &pl);
            t0 = wall_now();
        }
        ~WallSubmit() {
            if (!t0) return;
            const int64_t dt = wall_now() - t0;
            int64_t d1, sk, di, pl;
            draw_stats(&d1, &sk, &di, &pl);
            rwall.submit_ns += dt, rwall.submits++, rwall.draws += d1 - d0;
            if (d1 - d0 >= 300) rwall.heavy_ns += dt, rwall.heavy_n++, rwall.heavy_draws += d1 - d0;
        }
    } wall_submit;
    if (lag_on()) lag_poll_late(), lag_run_start(value);   // (RX_VK_LAG_LOG)
    if (memory_work) {
        if (frame_submits.empty()) frame_first_value = value;
        frame_submits.emplace_back(handles, handles + std::max(n, 0));
        submit_memory_work(value);
    }
    if (burst_open && rec_cur) {   // (the burst's recording goes on: what the piece before did, done first)
        end_pass(rec_cur->cmd);
        full_barrier(rec_cur->cmd, "barrier (a burst's next submit start)");
        use_queue_state(queue);
    } else {
        const uint64_t tag = burst_open ? std::max(burst_value, value) : value;
        use_queue_state(queue);
        ub_prune(completed());
        rec_value_now = tag;
        ub_first_of_recording = ub_end();
        Recording& first = begin_recording(tag);
        rec_shared_note(kRsBeginSubmission);
        memory_begin_submission();
        full_barrier(first.cmd, "barrier (recording start)");
        rec_cur = &first, rec_cur_value = tag, rec_parts = 0, part_work = 0, part_end_wanted = false;
    }
    VkCommandBuffer cmd = rec_cur->cmd;
    const uint8_t* stop = nullptr;
    if (small_log_on() && cb == 0) small_subs++, small_cbs_all += n;
    for (; cb < n; cb++, p = nullptr) {
        if (!handles[cb]) continue;
        feed_set(mkwvk::feed::kWhole);   // (stream REPLAY2)
        int64_t sq_d0 = 0, sq_di0 = 0;
        if (small_log_on()) {
            int64_t sk, pl;
            draw_stats(&sq_d0, &sk, &sq_di0, &pl);
        }
        {
            WallAdd wall_handle(rwall.handle_ns);
            rwall.handles++;
            stop = replay_handle(cmd, p ? p : reinterpret_cast<const uint8_t*>(handles[cb]), may_stop);
        }
        if (small_log_on()) {
            int64_t d1, sk, di1, pl;
            draw_stats(&d1, &sk, &di1, &pl);
            small_seq_note(d1 - sq_d0 + di1 - sq_di0, stop != nullptr);
        }
        if (stop) break;
    }
    if (!burst_open) small_pend_flush();   // (stream SMALL1: in a burst they go on to the next piece; else recorded whole before the recording's end)
    if (small_log_on()) small_seq_note(-1, false);   // (the submission's end)
    // (stream SUB1, RX_VK_SUB_OVERLAP) the join that ends the loop is left to the next submission's first need of the queue (or any thread's wait) when the
    // submission's last group is deferred and nothing here needs it done: no stop, no burst, no dump, no held batch
    const bool pend_ok = sub_overlap_on() && !stop && defer_group && defer_group->deferred && defer_group->egpu && rec_cur && !dump_pending() && !batch_on();
    const bool overlap = pend_ok && !burst_open;   // (in a burst the recording goes on: its end is made at the burst's end, burst_end)
    if (!pend_ok && sub_overlap_on() && defer_check_on()) {   // (why not: stop, no group, not deferred, not early-GPU, no recording, a dump, a held batch)
        const int why = stop ? 0 : !defer_group ? 1 : !defer_group->deferred ? 2 : !defer_group->egpu ? 3 : !rec_cur ? 4 : dump_pending() ? 5 : 6;
        sub_stats.not_ok[why].fetch_add(1, std::memory_order_relaxed);
    }
    if (!pend_ok) defer_join_now(kJoinLoopEnd);
    else if (burst_open) {   // (the group stays pending past this piece: whatever takes replay_mu or submits completes it first)
        sub_pend = true, sub_pend_value = value, sub_pend_flag.store(true, std::memory_order_release);
        sub_pend_value_a.store(value, std::memory_order_release);
        sub_pend_t0 = std::chrono::steady_clock::now().time_since_epoch().count();
    }   // (stream JOIN1: a join never outlives the command buffers' loop: the recording's end below needs every segment)
    if (stop) {
        tl_ev("stop", value, queue, wait_at(stop).gpu);
        QueueRun& q = qruns[queue];
        q.waiting = true;
        q.handles.assign(handles, handles + n);
        q.cb = cb, q.p = stop, q.value = value;
        lag_note_stop(value, 1);   // (RX_VK_LAG_LOG)
        if (st_stops++ < 12) {
            const nvn_p_wait_event w = wait_at(stop);
            logf("vk: submission %llu (queue %#llx) stopped at command buffer %d's wait for event %#llx %s %u (has %u)",
                 (unsigned long long)value, (unsigned long long)queue, cb, (unsigned long long)w.gpu,
                 w.mode == 0 ? "==" : ">=", w.value, event_value_in(ev_values, w.gpu));
        }
        if (st_stops % 6000 == 0) log_order_stats();
    } else {
        done_max = std::max(done_max, value);
        rec_open_values.push_back(value);
        if (queue && rec_timeline) rec_open_qvalues.push_back(value);   // (TICK-058: value_queue has it: submit_q)
    }
    if (!burst_open) {   // (a burst's: at its end)
        feed_set(mkwvk::feed::kFinish);   // (stream REPLAY2)
        WallAdd wall_finish(rwall.finish_ns);
        if (overlap) finish_recording_deferred(value);
        else finish_recording(value);
    }
    if (stop) return false;
    if (overlap) {   // (its end goes to the queue behind its last segment, by the thread that sends it: a wait on its value waits for that)
        if (pushed.load() < value) pushed = value;
        st_submits++;
        return true;
    }
    if (pushed.load() < value) pushed = value;
    st_submits++;
    if (!burst_open && dump_pending()) wait_value(value), dump_write();
    lag_run_end(value, rec_seq, burst_open);   // (RX_VK_LAG_LOG: the recording is whole)
    return true;
}
void do_submit(const uint64_t* handles, int n) {   // (RX_VK_ASYNC=0: on the submitting thread, in its order)
    run_submit(handles, n, ++q_values, 0, true);
}

/// A stopped queue on (forced: past the wait it stopped at), then its later submits, as far as their waits allow
void resume_queue(uint64_t queue, bool forced) {
    QueueRun& q = qruns[queue];
    for (;;) {
        if (q.waiting) {
            // (hookshot) a wait for an event the CPU signals, met: the game wrote what this work reads after it submitted it,
            // up to the signal (OoT's presentation queue waits for its frame's data this way, 1 frame in 12 here). The
            // console's GPU reads memory after its wait; the capture taken at the submit had the frame before's: the fog and
            // exposure of the frame before, for a frame. A capture now, for what follows the wait. RX_VK_RESUME_CAPTURE=0: none
            static const bool resume_capture = !getenv("RX_VK_RESUME_CAPTURE") || atoi(getenv("RX_VK_RESUME_CAPTURE")) != 0;
            bool cpu_event = false, taken = false;
            if (resume_capture && !forced) {
                std::lock_guard ek(ev_cpu_mu);
                const uint64_t ev = wait_at(q.p).gpu;
                cpu_event = cpu_events.count(ev) != 0;
                taken = captured_events.count(ev) != 0;   // (its capture was taken at the signal's place in the sequence)
            }
            if (cpu_event) {
                ReplayLock lk;
                if (rec_cur) finish_recording(burst_open ? burst_value : q.value);   // (its mirrors synced again after)
                if (!taken) {
                    // (PIPE2: with the order thread the submitting threads take their captures meanwhile; one capture at a time)
                    std::unique_lock so(submit_order_mu_ref(), std::defer_lock);
                    if (order_thread_on()) so.lock();
                    memory_capture_now(q.value, completed());
                }
                st_resume_captures++;
            }
            q.waiting = false;
            std::vector<uint64_t> handles = std::move(q.handles);
            q.handles.clear();
            const uint8_t* from = forced ? op_next(q.p) : q.p;
            (forced ? st_forced_waits : st_resumed)++;
            if (!run_submit(handles.data(), (int)handles.size(), q.value, queue, false, q.cb, from, true)) return;
            continue;
        }
        if (q.later.empty()) return;
        LaterSubmit s = std::move(q.later.front());
        q.later.pop_front();
        if (!run_submit(s.handles.data(), (int)s.handles.size(), s.value, queue, false, 0, nullptr, true)) return;
    }
}
/// (stream R3) The CPU's signals the capture sequence has at its front: each one's capture taken, its event set, in the CPU's
/// order; the recording open is ended first (the mirrors sync again for what follows, as at a resume). True: any (sync_order_mu)
bool consume_signals(uint64_t value) {
    if (!signal_capture_on() || !memory_signals_pending()) return false;
    static std::vector<std::pair<uint64_t, uint32_t>> got;
    got.clear();
    {
        std::lock_guard lk(replay_mu);
        if (rec_cur) finish_recording(burst_open ? burst_value : value);
        memory_take_signals(value, completed(), got);
    }
    if (got.empty()) return false;
    std::lock_guard ek(ev_cpu_mu);
    for (const auto& [gpu, v] : got) {
        ev_values[gpu] = v;
        cpu_events.insert(gpu);
        captured_events.insert(gpu);
    }
    return true;
}
/// The stopped queues whose events are reached go on, until none can
void schedule() {
    for (bool moved = true; moved;) {
        moved = false;
        consume_signals(q_values.load());
        for (auto& [queue, q] : qruns)
            if (q.waiting && wait_met_at(q.p)) {
                resume_queue(queue, false);
                moved = true;
            }
    }
    captured_events.clear();   // (taken for the queues that went on above; none is kept for a later stop)
}
/// Every stopped queue on now (why: an index of st_forced): in turn as their waits allow; when all of them wait, the
/// oldest past its wait
void drain(int why, uint64_t limit = UINT64_MAX) {   // (limit, stream R3: only queues stopped at a submission up to this value are forced)
    if (oldest_unfinished() == UINT64_MAX) return;
    st_forced[why]++;
    st_stopped_max_ms = std::max(st_stopped_max_ms,
                                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - blocked_since).count());
    burst_begin(0);
    for (;;) {
        schedule();
        uint64_t best = UINT64_MAX, bq = 0;
        for (const auto& [queue, q] : qruns)
            if (q.blocked() && q.oldest() < best && q.oldest() <= limit) best = q.oldest(), bq = queue;
        if (best == UINT64_MAX) break;
        if (qruns[bq].waiting) {   // (PIPE4: each wait gone past, by who made it go, for the flashes' correlation)
            static int64_t logged = 0;
            if (logged++ < 400) {
                const nvn_p_wait_event w = wait_at(qruns[bq].p);
                logf("vk: wait gone past (%s, present %lld): submission %llu (queue %#llx) waited for event %#llx %s %u, has %u",
                     why == 0 ? "a present" : why == 1 ? "a release" : why == 2 ? "a wait for the replay" : "time", (long long)presents_now,
                     (unsigned long long)qruns[bq].value, (unsigned long long)bq, (unsigned long long)w.gpu,
                     w.mode == 0 ? "==" : ">=", w.value, event_value_in(ev_values, w.gpu));
            }
        }
        resume_queue(bq, qruns[bq].waiting);
    }
    burst_end();
    update_blocked();
}

// ---- (hookshot) the same on the submitting thread, the default. do_submit replayed each queue's submission as it came and went
// past every wait: 2 of 3 were not met. A lit pass waiting for another queue's work that had not been submitted yet read what
// that work makes before it was made, and for a frame lit surfaces came out black (a race with the game's threads: 3-9% of
// frames with frame generation off, less the less they overlapped). The stopped work goes on from whichever thread's submit or
// signal lets it, or a present, a wait for it, or hold_ms (sync_watch: nothing else may come while the game polls).
// RX_VK_SYNC_WAITS=0: as before ----
bool async_on();
bool order_thread_on();
/// RX_VK_PER_QUEUE_FENCES=0: a fence waits for every queue's work up to it, stopped work forced on, as before. NOT with the
/// order thread (RX_VK_ORDER_THREAD): its present holds a frame's stopped work until the CPU's signal, and a fence that waits
/// for every queue's work waits for that held work too, so each side waits for the other until RX_VK_ORDER_SIGNAL_MS (2 s)
/// lets the frame go (a player's v0.4.4 with this old test line left in hookshot_env.txt: 2 s freezes, over and over). With
/// the order thread on the switch is ignored, and the log says so once.
/// RX_VK_PER_QUEUE_FENCES_FORCE=1 (diagnostic, for a developer): RX_VK_PER_QUEUE_FENCES=0 counts with the order thread on
/// too (to study the two together; the 2 s freezes are expected), and the log says that instead.
bool per_queue_fences_off() {
    static const bool v = [] {
        const char* e = getenv("RX_VK_PER_QUEUE_FENCES");
        if (!e || atoi(e) != 0) return false;
        if (order_thread_on()) {
            const char* force = getenv("RX_VK_PER_QUEUE_FENCES_FORCE");
            if (force && atoi(force) != 0) {
                logf("vk: RX_VK_PER_QUEUE_FENCES=0 kept with the order thread on (RX_VK_PER_QUEUE_FENCES_FORCE=1): "
                     "freezes of 2 s at a time are expected");
                return true;
            }
            logf("vk: RX_VK_PER_QUEUE_FENCES=0 is ignored: the order thread is on (RX_VK_ORDER_THREAD) and the two together "
                 "freeze the game 2 s at a time; take the line out of hookshot_env.txt, or set RX_VK_ORDER_THREAD=0 to test it "
                 "(a developer who wants both: RX_VK_PER_QUEUE_FENCES_FORCE=1)");
            return false;
        }
        return true;
    }();
    return v;
}
// (HeyListen, TICK-059) sync_order_mu counts its sections: `entered` once a holder has it, `left` as it lets it go (both only
// ever changed by the holder, so entered - left is 1 while one is held, else 0). Every recording of the sync-waits replay (and so
// every write-back registration: wb_pages_note, at a binding written in place and at a submission's write-back) is made inside
// such a section: submit_q, present, sync_drain / sync_settle / sync_watch, wait_queue_empty. A fast fence poll keeps the number
// of the section in progress as a ticket (order_ticket_take); a readback waits only until that section has left
// (order_ticket_wait), not for whichever replay holds the lock when it reads. See invalidate for why that is the order it needs.
struct OrderMutex {
    std::mutex mu;
    std::atomic<uint64_t> entered{0}, left{0};
    void lock() {
        mu.lock();
        entered.fetch_add(1, std::memory_order_seq_cst);
    }
    bool try_lock() {
        if (!mu.try_lock()) return false;
        entered.fetch_add(1, std::memory_order_seq_cst);
        return true;
    }
    void unlock();
};
OrderMutex sync_order_mu;   // (before replay_mu, always; all of the order's state: qruns, burst_*)
std::atomic<uint64_t> order_ticket{0};   // (TICK-059: the newest section a fast poll answered during; see order_ticket_take)
std::atomic<int> order_waiters{0};
std::mutex order_wait_mu;
std::condition_variable order_wait_cv;
void OrderMutex::unlock() {
    left.fetch_add(1, std::memory_order_seq_cst);   // (after the section's registrations: release)
    mu.unlock();
    // (a readback waiting for this section: woken. Its waiters++ and this load are both seq_cst, as are this left++ and its
    // check, so either it sees left or this sees it waiting and the notify comes after it is in the wait: no lost wake-up)
    if (order_waiters.load(std::memory_order_seq_cst)) {
        { std::lock_guard lk(order_wait_mu); }
        order_wait_cv.notify_all();
    }
}
/// (TICK-059) a fast poll: the section in progress now (0 or the one past the last that left: none to wait for), kept as the
/// newest ticket (a maximum: tickets of polls on other threads only make a readback wait longer, never shorter)
void order_ticket_take() {
    const uint64_t t = sync_order_mu.entered.load(std::memory_order_seq_cst);
    uint64_t cur = order_ticket.load(std::memory_order_relaxed);
    while (cur < t && !order_ticket.compare_exchange_weak(cur, t, std::memory_order_seq_cst, std::memory_order_relaxed)) {}
}
/// (TICK-059) until the section of the newest ticket has left (at once when it has: two loads)
void order_ticket_wait() {
    const uint64_t t = order_ticket.load(std::memory_order_seq_cst);
    if (sync_order_mu.left.load(std::memory_order_acquire) >= t) return;
    WaitScope wait_scope(WS_TICKET);
    jt_mark(36, 1);   // (36/37 with 1: the readback waiting for its ticket's section)
    {
        std::unique_lock lk(order_wait_mu);
        order_waiters.fetch_add(1, std::memory_order_seq_cst);
        order_wait_cv.wait(lk, [t] { return sync_order_mu.left.load(std::memory_order_seq_cst) >= t; });
        order_waiters.fetch_sub(1, std::memory_order_seq_cst);
    }
    jt_mark(37, 1);
}
bool sync_waits_on() {
    static const bool v = !getenv("RX_VK_SYNC_WAITS") || atoi(getenv("RX_VK_SYNC_WAITS")) != 0;
    return v && event_waits_on() && !async_on() && !dump_on();
}
void sync_drain(int why) {
    if (!blocked_n.load()) return;
    std::lock_guard lk(sync_order_mu);
    drain(why);
    update_blocked();
}
/// (hookshot) The stopped queues whose waits are met go on; none is forced past its wait
void sync_settle() {
    if (!blocked_n.load()) return;
    std::lock_guard lk(sync_order_mu);
    burst_begin(0);
    schedule();
    burst_end();
    update_blocked();
}
/// this thread's CPU time (kernel and user), 100 ns units: summed over a window it is exact to a timer tick
int64_t thread_cpu_100ns() {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return 0;
    return (int64_t)((((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime));
}
bool order_thread_on();
bool ot_pending();   // (PIPE4: jobs handed over to the order thread and not yet run; below)
uint64_t ot_progress();   // (PIPE4: the order thread's last finished job; below)
void sync_watch() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk order");
    for (;;) {
        if (watch_kick_on()) WaitForSingleObject(watch_kick_event(), 1);
        else Sleep(1);
        if (!blocked_n.load()) continue;
        std::unique_lock lk(sync_order_mu, std::try_to_lock);
        if (!lk) continue;
        tl_ev("watch+");
        const ReplayWall w0 = rwall;
        const int64_t t0 = wall_fine_on() ? wall_now() : 0, c0 = wall_fine_on() ? thread_cpu_100ns() : 0;
        burst_begin(0);   // (a signal from the CPU the thread that made it could not act on)
        schedule();
        burst_end();
        update_blocked();
        if (t0) {
            owall.wall_ns += wall_now() - t0, owall.cpu_ns += (thread_cpu_100ns() - c0) * 100, owall.passes++;
            if (rwall.submits != w0.submits) {
                owall.active++;
                owall.submit_ns += rwall.submit_ns - w0.submit_ns, owall.dry_ns += rwall.dry_ns - w0.dry_ns;
                owall.seg_ns += rwall.seg_ns - w0.seg_ns, owall.whole_ns += rwall.whole_ns - w0.whole_ns;
                owall.mem_ns += rwall.mem_ns - w0.mem_ns, owall.finish_ns += rwall.finish_ns - w0.finish_ns;
            }
        }
        tl_ev("watch-");
        const double held = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - blocked_since).count();
        // (PIPE4) with the order thread, a queue stopped for hold_ms is not let past its wait while submissions handed over are
        // still to be replayed or a present is held for them (ot_main forces it at its time): the work that sets its event may be one of them (inline it had not been submitted yet). Forced
        // anyway, the lit passes ran before the lighting work they wait for and the scene came out black for a frame (the dark
        // frames of the warp tour). RX_VK_ORDER_WATCH_PENDING=1: forced as before
        static const bool watch_pending = getenv("RX_VK_ORDER_WATCH_PENDING") && atoi(getenv("RX_VK_ORDER_WATCH_PENDING")) != 0;
        // (pipe4f hung at a load: an order-thread job waited for work of the stopped queue itself, and nothing forced it. Spared
        // only while the order thread goes on: a job finished within the last 250 ms)
        static uint64_t last_seq = 0;
        static auto last_move = std::chrono::steady_clock::now();
        const auto now_w = std::chrono::steady_clock::now();
        if (const uint64_t sq = ot_progress(); sq != last_seq) last_seq = sq, last_move = now_w;
        const bool moving = std::chrono::duration<double, std::milli>(now_w - last_move).count() < 250;
        if (blocked_n.load() && held > hold_ms() && order_thread_on() && !watch_pending && moving && ot_pending()) {
            static std::atomic<int64_t> spared{0};
            if (const int64_t k = ++spared; k <= 8 || k % 1000 == 0)
                logf("vk: order thread: a queue stopped %.0f ms not let past its wait, submissions handed over are still to be replayed (%lld so far)",
                     held, (long long)k);
            continue;
        }
        if (blocked_n.load() && held > hold_ms()) {
            drain(3);
            update_blocked();
        }
    }
}

/// A submit on the replay thread: replayed as far as its waits allow, or (its queue stopped) after its queue's
void submit_job(std::vector<uint64_t>& handles, uint64_t value, uint64_t queue) {
    const bool may_stop = event_waits_on() && !dump_on();
    if (consume_signals(value)) {   // (the CPU's signals made before this submit: the stopped ones they let on go first)
        burst_begin(0);
        schedule();
        burst_end();
    }
    if (!may_stop) drain(2);
    auto it = qruns.find(queue);
    if (it != qruns.end() && it->second.blocked()) {   // (its memory work now, in the order of the submits)
        ReplayLock lk;
        if (frame_submits.empty()) frame_first_value = value;
        frame_submits.emplace_back(handles);
        submit_memory_work(value);
        lag_note_stop(value, 2);   // (RX_VK_LAG_LOG: behind a stopped submission of its queue)
        it->second.later.push_back({std::move(handles), value});
        return;
    }
    if (may_stop) burst_begin(value);   // (its piece and what it lets on: one recording)
    run_submit(handles.data(), (int)handles.size(), value, queue, true, 0, nullptr, may_stop);
    schedule();   // (what it signalled may let the stopped ones on)
    burst_end();
}
uint64_t get_replayed() {
    queue_flush_poll();
    const uint64_t hold = replayed_hold.load();
    return hold ? std::min(hold, completed()) : completed();
}
/// (hookshot) Waits for the recording submission value f (or the recording of value f) was finished in, on the recordings'
/// timeline: true when that recording is known (the result in *ok), false when it is not (f not finished yet)
bool wait_recorded_seq(uint64_t f, uint64_t seq, uint64_t timeout_ns, int* ok);
bool wait_recorded(uint64_t f, uint64_t timeout_ns, int* ok) {
    if (!rec_timeline || per_queue_fences_off()) return false;
    uint64_t seq = 0;
    {
        std::lock_guard mk(rec_map_mu);
        const bool honest = sync_honest_on();
        auto it = honest ? value_end.find(f) : value_rec.find(f);
        if (honest ? it == value_end.end() : it == value_rec.end()) return rb_wr_miss++, false;
        seq = it->second;
    }
    return wait_recorded_seq(f, seq, timeout_ns, ok);
}
/// (Erfboom, #2458) as wait_recorded, for a value that is a recording's own only: false for any other (the caller waits on `timeline`)
bool wait_recorded_own(uint64_t f, uint64_t timeout_ns, int* ok) {
    if (!rec_timeline || per_queue_fences_off()) return false;
    uint64_t seq = 0;
    {
        std::lock_guard mk(rec_map_mu);
        const auto it = value_own.find(f);
        if (it == value_own.end()) return false;
        seq = it->second;
    }
    return wait_recorded_seq(f, seq, timeout_ns, ok);
}
bool wait_recorded_seq(uint64_t f, uint64_t seq, uint64_t timeout_ns, int* ok) {
    WaitScope wait_scope(WS_RECORDED);
    const int64_t wr0 = std::chrono::steady_clock::now().time_since_epoch().count();
    // (a batched submit holds its recordings' signal until the batch goes out: the readback wait in invalidate came here
    // without a flush, and the job that waited held up the main thread, so nothing flushed it: the load hang on RADV)
    {
        uint64_t rc = 0;
        if (tl_active.load(std::memory_order_relaxed)) vkGetSemaphoreCounterValue(dev.device, rec_timeline, &rc);
        tl_ev("wait-rec+", f, seq, rc);
    }
    queue_flush_for(FR_WAIT);
    const int64_t wr1 = std::chrono::steady_clock::now().time_since_epoch().count();
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &rec_timeline;
    wi.pValues = &seq;
    *ok = vkWaitSemaphores(dev.device, &wi, timeout_ns) == VK_SUCCESS;
    rb_wr_ns[0] += wr1 - wr0, rb_wr_ns[1] += std::chrono::steady_clock::now().time_since_epoch().count() - wr1;
    tl_ev("wait-rec-", f, seq, 0);
    (void)completed();   // (RX_VK_POOL_MIRROR: the staged write-backs of what is done applied)
    return true;
}
uint64_t fence();
/// (hookshot) A fence of one queue (nvnQueueFenceSync): the value of that queue's last submission
uint64_t ot_fence_q(uint64_t queue);   // (PIPE2)
uint64_t fence_q(uint64_t queue) {
    if (async_on() || !sync_waits_on() || per_queue_fences_off() || !queue) return fence();
    if (order_thread_on()) return ot_fence_q(queue);   // (PIPE2: the queue's last submission handed over, not yet replayed maybe)
    std::lock_guard lk(sync_order_mu);
    auto it = q_last.find(queue);
    return it != q_last.end() ? it->second : fence();
}
thread_local int wait_path;   // (TICK-017: how a fence wait ended: 1 recorded whole, 2 stopped work held, 3 the timeline)
int wait_inner(uint64_t f, uint64_t timeout_ns);
uint64_t fence();
/// (TICK-017) the game's fence waits that block (nvnSyncWait, nvnQueueFinish): how long, how far ahead of the GPU, by path.
/// RX_VK_FENCE_WAIT_LOG=1: also the first 60 over 5 ms, one by one
bool ot_wait_for(uint64_t f, uint64_t* timeout_ns);   // (PIPE2)
int wait_core(uint64_t f, uint64_t timeout_ns) {
    if (completed() >= f) return 1;
    if (order_thread_on() && !ot_wait_for(f, &timeout_ns)) return 0;   // (PIPE2: its submission handed over, not replayed yet)
    const uint64_t done0 = completed(), latest = fence();
    bool recorded;
    {
        std::lock_guard mk(rec_map_mu);
        recorded = value_rec.count(f) != 0;
    }
    const int blocked0 = (int)blocked_n.load();
    const auto t0 = std::chrono::steady_clock::now();
    wait_path = 0;
    tl_ev("fence-wait+", f, timeout_ns);
    const int r = wait_inner(f, timeout_ns);
    tl_ev("fence-wait-", f, (uint64_t)wait_path);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    static std::mutex mu;
    static int64_t n, n_long, by_path[4], unrec, logged;
    static double sum_ms, max_ms, ahead;
    static const bool each = getenv("RX_VK_FENCE_WAIT_LOG") != nullptr;
    std::lock_guard lk(mu);
    if (!timeout_ns) return r;
    n++, sum_ms += ms, max_ms = std::max(max_ms, ms), ahead += (double)(f - done0), by_path[wait_path & 3]++, unrec += !recorded;
    if (ms > 5) n_long++;
    if (each && ms > 5 && logged < 60)
        logged++, logf("vk: fence wait %llu: %.2f ms, path %d, done %llu, latest %llu, %srecorded, %d queues stopped",
                       (unsigned long long)f, ms, wait_path, (unsigned long long)done0, (unsigned long long)latest,
                       recorded ? "" : "not ", blocked0);
    if (n % 300 == 0) {
        logf("vk: fence waits: %lld, %.2f ms each (max %.2f, %lld over 5 ms), %.1f values ahead of the GPU, %lld not recorded yet; "
             "path recorded %lld, stopped %lld, timeline %lld", (long long)n, sum_ms / 300, max_ms, (long long)n_long, ahead / 300,
             (long long)unrec, (long long)by_path[1], (long long)by_path[2], (long long)by_path[3]);
        sum_ms = max_ms = ahead = 0, n_long = unrec = 0, by_path[0] = by_path[1] = by_path[2] = by_path[3] = 0;
    }
    return r;
}
/// (RX_VK_LAG_LOG: each answer the game gets to a fence wait or poll, with the clock and the GPU's state at the answer)
int wait(uint64_t f, uint64_t timeout_ns) {
    if (!lag_on()) return wait_core(f, timeout_ns);
    const int64_t t0 = host->now_ns();
    wait_path = 0;
    const int r = wait_core(f, timeout_ns);
    const int64_t t1 = host->now_ns();
    uint64_t seq = 0;
    {
        std::lock_guard mk(rec_map_mu);
        const auto it = value_rec.find(f);
        if (it != value_rec.end()) seq = it->second;
    }
    lag_wait(f, timeout_ns, r, t0, t1, seq, wait_path, completed());
    return r;
}
int wait_inner(uint64_t f, uint64_t timeout_ns) {
    if (completed() >= f) return 1;
    struct PollFlag {   // (TICK-060: a poll does not wait for a pending late fix in its flushes)
        bool prev;
        explicit PollFlag(bool poll) : prev(tl_poll) { tl_poll = poll; }
        ~PollFlag() { tl_poll = prev; }
    } poll_flag(timeout_ns == 0);
    queue_flush_for(FR_WAIT);
    // (HeyListen, TICK-058) RX_VK_FENCE_POLL_FAST=1: a poll (timeout 0) of a fence whose submission was finished whole on its
    // queue skips sync_order_mu below, held by submit_q / present for whole replays (1.4 ms a frame on the main thread). The
    // answer is the locked path's: (1) "mine" is true for such a value: a queue's submissions run in order, so one finished
    // whole has no unfinished one of its queue at or below it (qruns' oldest() > f or not blocked), and value_queue has it (it
    // was submitted on a queue, and fewer than 8000 values came since: value_queue keeps the last 8192); being finished never
    // reverts, so the lock would only have made the same decision later; (2) then wait_recorded(f) as there, under rec_map_mu,
    // which the mark is set under (after value_rec has f). Only a poll: a wait with a timeout keeps the locked path (with
    // batched submits, a wait right after the mark could miss the flush of its recording: RADV's load hang). Any other case
    // (not marked, an older value, a slot reused by a newer one) takes the locked path. The lock also ordered the poll after the
    // replay in progress, which the CPU's readbacks of GPU results need (their write-back registrations): invalidate waits for it
    // there instead, with this switch on (without that wait the Market's exposure blew the scene out to white).
    if (!timeout_ns && fence_poll_fast_on() && !async_on() && sync_waits_on() && !per_queue_fences_off() &&
        whole_val[f & (kWholeSlots - 1)].load(std::memory_order_acquire) == f && f + 8000 > q_values.load()) {
        int ok = 0;
        wait_path = 1;
        if (readback_ticket()) order_ticket_take();   // (TICK-059: the section the lock would have waited for; see invalidate)
        if (wait_recorded(f, 0, &ok)) return ok;
    }
    // (hookshot) a fence of one queue whose work up to it is recorded whole (none of it stopped): that work, not the other
    // queues' stopped work the timeline above waits for (which a wait for it forced past its waits after RX_VK_WAIT_HOLD_US)
    if (!async_on() && sync_waits_on() && !per_queue_fences_off()) {
        bool mine = false;
        {
            jt_mark(32, 0);   // (TICK-058: 32/33 the wait taking sync_order_mu)
            std::lock_guard lk(sync_order_mu);
            jt_mark(33, 0);
            auto it = value_queue.find(f);
            if (it != value_queue.end()) {
                auto q = qruns.find(it->second);
                mine = q == qruns.end() || !q->second.blocked() || q->second.oldest() > f;
            }
        }
        int ok = 0;
        wait_path = 1;
        if (mine && wait_recorded(f, timeout_ns, &ok)) return ok;
    }
    // (a wait that needs stopped work: another queue's submit usually lets that on in a moment. Forced at once, as the main thread
    // waits ~15 times a second, 69000 waits went past in five minutes, and each one that mattered was a black frame.
    // RX_VK_WAIT_HOLD_US: how long the waiter gives it. A wait for older work than the stopped ones needs nothing of them)
    wait_path = 3;
    if (timeout_ns && !async_on() && blocked_n.load()) {
        wait_path = 2;
        static const int64_t hold_ns = (getenv("RX_VK_WAIT_HOLD_US") ? atoll(getenv("RX_VK_WAIT_HOLD_US")) : 3000) * 1000;
        const auto t0 = std::chrono::steady_clock::now();
        for (;;) {
            queue_flush_for(FR_WAIT);
            if (completed() >= f) return 1;
            bool needs;
            {
                std::lock_guard lk(sync_order_mu);
                needs = oldest_unfinished() <= f;
            }
            if (!needs) break;
            const int64_t waited = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            if ((uint64_t)waited >= timeout_ns) break;   // (sync_watch's, past hold_ms)
            if (waited >= hold_ns) {
                sync_drain(2);
                break;
            }
            std::this_thread::yield();
        }
    }
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &f;
    queue_flush_for(FR_WAIT);
    const VkResult res = vkWaitSemaphores(dev.device, &wi, timeout_ns);
    if (res == VK_SUCCESS) (void)completed();   // (RX_VK_POOL_MIRROR: its staged write-backs applied)
    static int logged;
    if (res != VK_SUCCESS && timeout_ns > 1000000000ull && logged++ < 8)
        logf("vk: wait for fence %llu (done %llu, pushed %llu): %d", (unsigned long long)f,
             (unsigned long long)completed(), (unsigned long long)pushed.load(), (int)res);
    if (res == VK_ERROR_DEVICE_LOST) device_lost();
    return res == VK_SUCCESS;
}
void wait_queue_empty();
bool replay_behind();
void finish() {
    wait_queue_empty();
    wait_value(pushed.load(), "finish");
}
/// (the game's nvnQueueFinish; RX_VK_LAG_LOG: what the GPU and the order's stopped queues have left when it returns)
void finish_game() {
    const int64_t t0 = lag_on() ? host->now_ns() : 0;
    finish();
    if (lag_on()) lag_finish(t0, host->now_ns(), q_values.load(), completed(), pushed.load(), blocked_n.load());
}
void wait_writebacks_reading(const void*, uint64_t) {}   // (nothing to write back: the GPU writes guest memory)
/// (host: the CPU is about to read [gpu, gpu + size), nvnMemoryPoolInvalidateMappedRange / nvnBufferInvalidateMappedRange)
/// RX_VK_LOG_INVALIDATE=1: the ranges, 400 lines, and the textures the GPU wrote there (their texels are not in memory)
// ---- live textures' storage, by 4 KB page (as the host made and finalized them, ahead of the replay) ----
// For invalidate: the CPU reads a range back; texels the GPU wrote into a texture there are not in memory until a
// write-back, and a texture the replay has not listed yet (it runs behind) needs it to catch up first. Ranges no live
// texture's storage touches hold buffers only, which the submissions write back themselves: no catch-up for them.
// (Counts per page: storage shared by several textures; two levels, chunks of 1M pages made when first touched.)
constexpr uint64_t kTexPageChunk = 1u << 20;
std::unique_ptr<std::atomic<uint16_t>[]> tex_pages[(1ull << 39 >> 12) / kTexPageChunk];
std::mutex tex_pages_mu;
void tex_pages_add(const nvn_tex* t, int d) {
    if (!t || !t->gpu || t->gpu >= (1ull << 39) || !t->L.size) return;   // (the guest window: virtual pools are not read)
    const uint64_t p0 = t->gpu >> 12, p1 = std::min((t->gpu + t->L.size - 1) >> 12, uint64_t((1ull << 39 >> 12) - 1));
    {   // (sprint 5, RX_VK_TEX_PAGE_WATCH=<hex address>: the textures whose storage has that page)
        static const uint64_t watch = getenv("RX_VK_TEX_PAGE_WATCH") ? strtoull(getenv("RX_VK_TEX_PAGE_WATCH"), nullptr, 16) >> 12 : 0;
        static std::atomic<int> logged{0};
        if (watch && watch >= p0 && watch <= p1 && logged++ < 60)
            logf("vk: tex page watch: %+d texture %#llx +%#llx target %d format %d flags %#x %ux%ux%u levels %u serial %llu", d,
                 (unsigned long long)t->gpu, (unsigned long long)t->L.size, t->d.target, t->d.format, (unsigned)t->d.flags, t->d.width,
                 t->d.height, t->d.depth, t->d.levels, (unsigned long long)t->serial);
    }
    for (uint64_t p = p0; p <= p1; p++) {
        auto& c = tex_pages[p / kTexPageChunk];
        if (!c) {
            std::lock_guard lk(tex_pages_mu);
            if (!c) {
                auto n = std::make_unique<std::atomic<uint16_t>[]>(kTexPageChunk);
                for (uint64_t i = 0; i < kTexPageChunk; i++) n[i].store(0, std::memory_order_relaxed);
                c = std::move(n);
            }
        }
        std::atomic<uint16_t>& v = c[p % kTexPageChunk];
        if (d > 0) v.fetch_add(1, std::memory_order_relaxed);
        else if (v.load(std::memory_order_relaxed)) v.fetch_sub(1, std::memory_order_relaxed);
    }
}
bool tex_pages_any(uint64_t gpu, uint64_t size) {
    if (gpu >= (1ull << 39)) return true;   // (not tracked: as before)
    const uint64_t p0 = gpu >> 12, p1 = std::min((gpu + size - 1) >> 12, uint64_t((1ull << 39 >> 12) - 1));
    for (uint64_t p = p0; p <= p1; p++) {
        const auto& c = tex_pages[p / kTexPageChunk];
        if (!c) { p = (p / kTexPageChunk + 1) * kTexPageChunk - 1; continue; }
        if (c[p % kTexPageChunk].load(std::memory_order_relaxed)) return true;
    }
    return false;
}
void texture_created_of(const nvn_tex* t) {
    tex_pages_add(t, +1);
    // (WBL1, RX_VK_WB_LAZY) the texture's texels are read from guest memory when it is first used: pages of its storage that a GPU
    // write put off are written back now, ahead of that read, and not put off again (the guard found the texture upload reading them)
    if (t && t->gpu && t->gpu < (1ull << 39) && t->L.size) memory_wb_texture(t->gpu, t->L.size);
}
uint64_t fence();
// ---- (stream R2) RX_VK_RB_PROF=1: every CPU read of GPU results (invalidate) timed by phase, and what it waited for, by the
// thread that read and by range; a line every 300 presents. Phases: 0 the ticket's wait for the replay section in progress
// (or the order lock), 1 the catch-up of a replay behind, 2 the wait for the recording the write-back's submission is in
// (the replay reaching it), 3 the wait on the GPU's timeline, 4 the strict wait, 5 the catch-up for textures the GPU wrote
// and their texels into memory. Logging only
/// (stream R2, RX_VK_READBACK_LATE, readback_late.h) whether a readback of that size, written by the newest submission handed
/// out or not, is read without its wait. Off unless the switch names a rule
bool readback_late_wanted(uint64_t size, bool newest) {
    static const readback_late::Rules rules = [] {
        const char* e = getenv("RX_VK_READBACK_LATE");
        const readback_late::Rules r = readback_late::parse(e);
        if (r.any()) logf("vk: readbacks read without their wait: RX_VK_READBACK_LATE=%s (newest %d, %d sizes, %d never)", e, (int)r.newest, (int)r.sizes.size(), (int)r.never.size());
        return r;
    }();
    return readback_late::wanted(rules, size, newest);
}
struct RbScope {
    bool on;
    uint64_t gpu, size;
    int64_t t0 = 0, ph[6] = {0, 0, 0, 0, 0, 0}, pt = 0;
    bool ever = false, pending = false, newest = false, late = false;
    uint64_t value = 0, fence_at = 0;
    char site[80] = "";   // (the exe's frames above the renderer: the guest function that asked, by its address in the exe's map)
    explicit RbScope(bool o, uint64_t g, uint64_t s) : on(o), gpu(g), size(s) {
        if (!on) return;
        void* bt[14];
        const USHORT n = CaptureStackBackTrace(1, 14, bt, nullptr);
        static const uintptr_t base = exe_base();
        int w = 0, seen = 0;
        for (USHORT i = 0; i < n && seen < 5; i++) {
            const uintptr_t a = (uintptr_t)bt[i];
            if (a < base || a >= base + 0x30000000) continue;
            if (seen++ >= 2) w += snprintf(site + w, sizeof site - w, "%s%x", w ? "," : "", (unsigned)(a - base));
        }
        rb_wr_ns[0] = rb_wr_ns[1] = 0, rb_wr_miss = 0, rb_fl_ns[0] = rb_fl_ns[1] = rb_fl_ns[2] = 0;
        t0 = pt = now_ns();
    }
    static int64_t now_ns() { return std::chrono::steady_clock::now().time_since_epoch().count(); }
    void mark(int p) { if (!on) return; const int64_t t = now_ns(); ph[p] += t - pt; pt = t; }
    void skip() { if (on) pt = now_ns(); }   // (time not charged to a phase)
    ~RbScope();
};
struct RbAgg {
    int64_t calls = 0, ever = 0, pending = 0, newest = 0, late = 0, ns_total = 0, ph[6] = {0, 0, 0, 0, 0, 0}, ns_max = 0, wr[2] = {0, 0}, miss = 0, fl[3] = {0, 0, 0};
    void add(const RbScope& s, int64_t total) {
        wr[0] += rb_wr_ns[0], wr[1] += rb_wr_ns[1], miss += rb_wr_miss, fl[0] += rb_fl_ns[0], fl[1] += rb_fl_ns[1], fl[2] += rb_fl_ns[2];
        calls++, ever += s.ever, pending += s.pending, newest += s.newest, late += s.late, ns_total += total;
        for (int i = 0; i < 6; i++) ph[i] += s.ph[i];
        ns_max = std::max(ns_max, total);
    }
};
std::mutex rb_prof_mu;
std::map<std::pair<uint64_t, uint64_t>, RbAgg> rb_prof_ranges;
std::map<std::string, RbAgg> rb_prof_threads, rb_prof_sites;
RbAgg rb_prof_all;
int64_t rb_prof_next = 300, rb_prof_from = 0;
RbScope::~RbScope() {
    if (!on) return;
    const int64_t total = now_ns() - t0;
    if (tl_active.load(std::memory_order_relaxed)) {
        if (pending) tl_ev("rb-val", value, fence_at, completed());
        tl_ev("rb-end", gpu, size, (uint64_t)(total / 1000) | (uint64_t)(ph[2] / 1000) << 24 | (uint64_t)(ph[3] / 1000) << 40 | (uint64_t)late << 63);
    }
    static const bool aggregate = getenv("RX_VK_RB_PROF") != nullptr;
    if (!aggregate) return;
    std::lock_guard lk(rb_prof_mu);
    if (!rb_prof_from) rb_prof_from = presents_now, rb_prof_next = presents_now + 300;   // (the first window starts here)
    rb_prof_all.add(*this, total);
    rb_prof_threads[rb_thread_label()].add(*this, total);
    if (rb_prof_sites.size() < 256 || rb_prof_sites.count(site)) {
        char k[120];
        snprintf(k, sizeof k, "%s %#llx+%#llx", site, (unsigned long long)gpu, (unsigned long long)size);
        rb_prof_sites[k].add(*this, total);
    }
    if (rb_prof_ranges.size() < 512 || rb_prof_ranges.count({gpu, size})) rb_prof_ranges[{gpu, size}].add(*this, total);
    if (presents_now < rb_prof_next) return;
    const int64_t frames = std::max<int64_t>(1, presents_now - rb_prof_from);
    static int logged = 0;
    if (logged++ < 200) {
        auto line = [&](const char* what, const RbAgg& a) {
            logf("vk: rbprof %lld presents %s: %.1f calls/frame (%.1f with write-backs, %.1f pending, %.1f newest, %.1f late), %.2f ms/frame "
                 "[ticket %.2f, catchup %.2f, recorded %.2f (flush %.2f = late fix %.2f + lock %.2f + sending %.2f, timeline %.2f, unknown %.1f/frame), gpu %.2f, strict %.2f, textures %.2f], max %.2f ms",
                 (long long)frames, what, a.calls / (double)frames, a.ever / (double)frames, a.pending / (double)frames,
                 a.newest / (double)frames, a.late / (double)frames, a.ns_total / 1e6 / frames, a.ph[0] / 1e6 / frames, a.ph[1] / 1e6 / frames,
                 a.ph[2] / 1e6 / frames, a.wr[0] / 1e6 / frames, a.fl[0] / 1e6 / frames, a.fl[1] / 1e6 / frames, a.fl[2] / 1e6 / frames, a.wr[1] / 1e6 / frames, a.miss / (double)frames, a.ph[3] / 1e6 / frames,
                 a.ph[4] / 1e6 / frames, a.ph[5] / 1e6 / frames, a.ns_max / 1e6);
        };
        line("all", rb_prof_all);
        for (const auto& t : rb_prof_threads) line(t.first.c_str(), t.second);
        {
            std::vector<std::pair<std::string, RbAgg>> sv(rb_prof_sites.begin(), rb_prof_sites.end());
            std::sort(sv.begin(), sv.end(), [](const auto& a, const auto& b) { return a.second.ns_total > b.second.ns_total; });
            for (size_t i = 0; i < sv.size() && i < 10; i++) line(("site " + sv[i].first).c_str(), sv[i].second);
        }
        std::vector<std::pair<std::pair<uint64_t, uint64_t>, RbAgg>> v(rb_prof_ranges.begin(), rb_prof_ranges.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.ns_total > b.second.ns_total; });
        for (size_t i = 0; i < v.size() && i < 12; i++) {
            char nm[64];
            snprintf(nm, sizeof nm, "range %#llx +%#llx", (unsigned long long)v[i].first.first, (unsigned long long)v[i].first.second);
            line(nm, v[i].second);
        }
    }
    rb_prof_all = RbAgg();
    rb_prof_threads.clear();
    rb_prof_sites.clear();
    rb_prof_ranges.clear();
    rb_prof_from = presents_now;
    rb_prof_next = presents_now + 300;
}
// (heylisten) the read-backs' waits for the GPU, all threads, since the game started (perf_report.cpp reads the delta a
// frame: the summary's readback cause and its gpu_wait part). The wait the CPU pays for its reads of GPU results — the
// exposure meter's page is the one a frame always waits for — was measured only into the log's counters before
std::atomic<int64_t> st_rb_wait_ns{0};
// (v0.4.4) the longest single read's wait since the performance summary last asked, and its label (readback_wait.h): the hitch rows
// of the readback cause say which read it was. Only waits of 1 ms or more are noted, so the lock is taken a few times a second
std::mutex rb_worst_mu;
int64_t rb_worst_ns = 0;
char rb_worst_label[64] = "";
void rb_worst_note(int64_t ns, const char* label) {
    std::lock_guard lk(rb_worst_mu);
    if (ns <= rb_worst_ns) return;
    rb_worst_ns = ns;
    snprintf(rb_worst_label, sizeof rb_worst_label, "%s", label);
}
/// (the exe's function that asked for the read: the first frame in the exe past the renderer's own two, as RbScope's site; 0: none)
unsigned rb_caller_site() {
    void* bt[14];
    const USHORT n = CaptureStackBackTrace(1, 14, bt, nullptr);
    static const uintptr_t base = exe_base();
    int seen = 0;
    for (USHORT i = 0; i < n; i++) {
        const uintptr_t a = (uintptr_t)bt[i];
        if (a < base || a >= base + 0x30000000) continue;
        if (seen++ >= 2) return (unsigned)(a - base);
    }
    return 0;
}
// (v0.4.4, RX_VK_STRICT_BOUND=0 off, 2 the 0xc0 ranges too; RX_VK_STRICT_BOUND_MS, 4) the strict wait on a light meter page that the
// exposure meter's own zeroing and hold cover (RX_VK_METER_ZERO / RX_VK_METER_HOLD, vk_internal.h) goes on for at most that long: the read of a
// GPU far behind (the RX 6600's 885 ms and 1.34 s readback hitches, v0.4.3 telemetry) no longer stops the frame for the whole wait.
// What a read that gave up sees is the frame before's sums (the GPU clears them before each program) or zeros, which the hold answers
// with the last result: no doubled sum, no white flash
bool strict_bounded_for(uint64_t size, uint64_t gpu) {
    static const int mode = readback_wait::bound_mode(getenv("RX_VK_STRICT_BOUND"));
    static const double ms = readback_wait::bound_limit_ms(getenv("RX_VK_STRICT_BOUND_MS"));
    if (mode <= 0 || ms <= 0) return false;
    const bool known = size == 0x1040 && memory_is_meter(host->gpu_guest(gpu));
    return readback_wait::strict_bounded(mode, ms, meter_zero_on(), meter_hold_on(), size, known);
}
/// True: the value was reached within the bound
bool wait_value_bounded(uint64_t v) {
    static const double ms = readback_wait::bound_limit_ms(getenv("RX_VK_STRICT_BOUND_MS"));
    queue_flush_for(FR_VALUE);
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    const VkResult r = vkWaitSemaphores(dev.device, &wi, (uint64_t)(ms * 1e6));
    (void)completed();   // (RX_VK_POOL_MIRROR: its staged write-backs applied)
    return r == VK_SUCCESS;
}
void ot_join_all(int site);   // (PIPE2)
void ot_join_readback(uint64_t gpu, uint64_t size);
bool ot_audit_on();
uint64_t ot_audit_begin(uint64_t gpu, uint64_t size, uint64_t* v0);
void ot_audit_end(uint64_t want, uint64_t v0, uint64_t gpu, uint64_t size);
void invalidate(uint64_t gpu, uint64_t size) {
    static const bool rb_prof = getenv("RX_VK_RB_PROF") != nullptr || getenv("RX_VK_TL") != nullptr || getenv("RX_VK_TL_S") != nullptr;
    RbScope rbs(rb_prof, gpu, size);
    struct RbWhoPost { uint64_t g, n; ~RbWhoPost() { if (n && rbwho_on()) rbwho_content(g, n); } } rbwho_post{gpu, size};
    struct R4MapPost {   // (ORDER2, RX_VK_ORDER_R4_MAP: the read logged after the waits; declared after rbwho_post, so it runs first)
        uint64_t g, n;
        int64_t t;
        ~R4MapPost() { if (n) r4map_read(g, n, t); }
    } r4map_post{gpu, size, std::chrono::steady_clock::now().time_since_epoch().count()};
    // (READB2, HL_RB_R2 / HL_RB_R3, readbacks-r2-r3.md) the class of this read, whether it is read late (no wait: what guest memory holds),
    // and for the CHECK switch the value it holds at entry, compared with the value after the waits when the read is done
    // (STEP1, HL_RB_LAG) the range is learned as one to stage; one already staged is answered by the ring below and waits for nothing
    if (size) rbring_note_read(host->gpu_guest(gpu), size);
    const bool ring_serve = size && rbring_serves(host->gpu_guest(gpu), size);
    // (ORDER2, RX_VK_RB_EARLY=1) a served range (the 0x3980 culling results) answered from the copy behind its last writer in the frame's last
    // submission, before any of the old path's waits; then it waits for nothing else (as a ring-served read)
    if (size) rbearly_note_read(host->gpu_guest(gpu), size);
    const bool early_served = size && !ring_serve && order_thread_on() && rbearly_answer(gpu, size);
    const bool skip_old = ring_serve || early_served;
    struct RbQuietPost {   // (HL_RB_LAG_CHECK=1: a range no program writes, read before and after the old path's waits)
        uint64_t gpu = 0, size = 0;
        std::vector<uint8_t> early;
        RbQuietPost(uint64_t g, uint64_t n) {
            if (n && rbring_check_on() && rbring_quiet(host->gpu_guest(g), n)) {
                gpu = g, size = n;
                early.resize((size_t)n);
                host->gpu_read(g, early.data(), n);
            }
        }
        ~RbQuietPost() {
            if (early.empty()) return;
            std::vector<uint8_t> late(early.size());
            host->gpu_read(gpu, late.data(), late.size());
            rbring_quiet_result(size, late != early);
        }
    } rb_quiet_post{gpu, size};
    const int rb_cls = size ? rbclass_of(size) : 0;
    const bool rb_late = rb_cls && !rbclass_check(rb_cls) && (rbclass_mode(rb_cls) & 2);
    // (PIPE2, RX_VK_ORDER_THREAD) a read the ring does not answer: the submissions this thread handed over before it replayed first,
    // as the submitting thread's own replay had them by now (their write-back registrations are made as they replay): ot_join_readback
    if (size && !skip_old && !rb_late && order_thread_on() && !(size == 0x1040 && expo_mode() == 1 && expo_serves(host->gpu_guest(gpu))))
        ot_join_readback(gpu, size);
    // (FLASH2, RX_VK_ORDER_RB_AUDIT=1, logging only) when the read is done, the order thread caught up with every job handed over
    // before it: did the range's write-back value move? Then this read saw the range before a writer of another thread had replayed
    struct RbAuditPost {
        uint64_t gpu = 0, size = 0, want = 0, v0 = 0;
        bool on = false;
        RbAuditPost(uint64_t g, uint64_t n, bool go) {
            if (go) on = true, gpu = g, size = n, want = ot_audit_begin(g, n, &v0);
        }
        ~RbAuditPost() {
            if (on) ot_audit_end(want, v0, gpu, size);
        }
    } rb_audit_post{gpu, size, size && !skip_old && !rb_late && order_thread_on() && ot_audit_on() &&
                    !(size == 0x1040 && expo_mode() == 1 && expo_serves(host->gpu_guest(gpu)))};
    struct RbClassPost {
        int cls;
        uint64_t gpu, size;
        std::vector<uint32_t> early;
        RbClassPost(int c, uint64_t g, uint64_t n) : cls(c), gpu(g), size(n) {
            if (cls && rbclass_check(cls)) {
                early.resize((size_t)(size / 4));
                host->gpu_read(gpu, early.data(), early.size() * 4);
            }
        }
        ~RbClassPost() {
            if (early.empty()) return;
            std::vector<uint32_t> late(early.size());
            host->gpu_read(gpu, late.data(), late.size() * 4);
            uint64_t diff = 0, z2v = 0, v2z = 0;
            for (size_t i = 0; i < late.size(); i++)
                if (late[i] != early[i]) diff++, z2v += early[i] == 0, v2z += late[i] == 0;
            rbclass_check_late(cls, late.size(), diff, z2v, v2z);
        }
    } rb_class_post{rb_cls, gpu, size};
    // (HeyListen, TICK-059) RX_VK_READBACK_TICKET=1: the fast fence poll (wait_inner) no longer waits for the sync_order_mu
    // section in progress (a submit_q / present replay); it notes that section's number t (order_ticket_take) and the CPU's
    // readback here waits until section t has left, before anything else it does. Why that is all the locked path gave it:
    // - The locked poll took sync_order_mu after every section that held it when the poll came; the readback after the poll then
    //   saw every write-back registration (wb_pages_note) those sections made, and none they had not. Every registration is made
    //   inside a section (all recording of the sync-waits replay is: submit_q, present, sync_drain / sync_settle / sync_watch,
    //   wait_queue_empty; the condition of the fast path is that replay's), so the order to keep is "after sections 1..t".
    // - t is `entered` read at the poll: the sections numbered up to t took the lock before that read; section t+1 increments
    //   `entered` only after the read, at once after taking the lock and before it records anything, so none of its
    //   registrations can be one the poll was ordered after (the locked poll could have taken the lock just before it).
    // - Section t's registrations are sequenced before its `left` increment (seq_cst, a release); the wait here reads `left` >= t
    //   (seq_cst / acquire) and so sees them all, and the earlier sections' (they left before t entered: the same mutex). The
    //   write-back value below is then read under wb_pages_mu as before: the same registrations as after the locked poll, or
    //   more (of sections after t, as a locked poll that came later would have seen).
    // - The ticket is taken before the poll returns, so this thread's next readback sees it; any thread whose readback comes
    //   after the poll (the game hands work on through its own synchronization, which orders it after the ticket) sees it or a
    //   newer one: a newer ticket only makes it wait for a later section, which a later locked poll would have done too.
    // - The wait is before memory_cpu_reads and the write-back check (`ever`), so a range written back for the first time by
    //   section t is seen as the locked path saw it. Readbacks with no fast poll before them wait for nothing (ticket <= left).
    // What it saves: the poll's wait (1.4 ms a frame on the main thread, TICK-058) becomes a wait at the first readback after
    // it, only for what is left of that one section by then, and later readbacks wait for nothing until the next poll's ticket
    // (TICK-058's v3 waited at every readback with write-backs for whichever replay was in progress then: castle-move -6 fps)
    const int ticket = readback_ticket();
    if (size && ticket == 1 && !rb_late && !skip_old) order_ticket_wait();
    rbs.mark(0);
    if (size && rbwho_on()) rbwho_read(host->gpu_guest(gpu), size);
    if (size) memory_cpu_reads(host->gpu_guest(gpu), size);   // (TICK-015: its pool's write-backs made from now on)
    rbs.skip();
    static const bool log_inv = getenv("RX_VK_LOG_INVALIDATE") != nullptr;
    static std::atomic<int> logged{0};
    if (log_inv && logged++ < 400) {
        std::string hits;
        {
            ReplayLock lk;
            texture_describe_written(gpu, size, hits);
        }
        logf("vk: invalidate %#llx +%#llx:%s", (unsigned long long)gpu, (unsigned long long)size,
             hits.empty() ? " no texture the GPU wrote" : hits.c_str());
    }
    {   // (EvilBoyce, diagnostics) RX_VK_LOG_READBACK=<present>: from that present on, 300 invalidates with the fence handed
        // out, the GPU's completed value, whether the replay is behind, and the first words the CPU is about to read
        static const int64_t from = getenv("RX_VK_LOG_READBACK") ? atoll(getenv("RX_VK_LOG_READBACK")) : -1;
        static std::atomic<int> n{0};
        if (from >= 0 && presents_now >= from && n++ < 300) {
            uint32_t w[8]{};
            host->gpu_read(gpu, w, sizeof w);
            logf("vk: readback %lld %#llx +%#llx: fence %llu done %llu behind %d | %08x %08x %08x %08x %08x %08x %08x %08x",
                 (long long)presents_now, (unsigned long long)gpu, (unsigned long long)size, (unsigned long long)fence(),
                 (unsigned long long)completed(), (int)replay_behind(), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
    }
    // (EvilBoyce) GPU results in buffers: the CPU reads them once the submission that writes them back is done. The game
    // reads them when its own pacing says the GPU has finished that frame, which on the console's coherent memory means the
    // values are there; here they reach guest memory only with the write-back at the end of the submission that the replay
    // may not have recorded or the GPU not finished yet. OoT reads its exposure meter (a sum the GPU adds to each frame and
    // the CPU reads and sets to 0) this way: it read 0 one frame, then the old sum came back over the CPU's 0 and the next
    // frame added to it (2x): the exposure stepped 0.2 EV up and down several times a second (the white flashes).
    // RX_VK_NO_READBACK_WAIT=1: as before
    // (EXPO1, HL_EXPO_GPU=1) a meter block the engine's ring is fed from: no wait for any write-back, the sums come from the ring below
    const bool expo_skip = size == 0x1040 && expo_mode() == 1 && expo_serves(host->gpu_guest(gpu));
    if (size && !expo_skip && !skip_old) {
        static const bool off = getenv("RX_VK_NO_READBACK_WAIT") != nullptr;
        bool ever = false;
        if (!off && (memory_writeback_value(host->gpu_guest(gpu), size, &ever), ever)) {
            // (TICK-058) RX_VK_FENCE_POLL_FAST: the fence poll no longer waits for a replay in progress (submit_q / present hold
            // sync_order_mu for it), and that wait was what kept this readback right: OoT's exposure readback after its fence
            // poll read the write-back state of before that replay (the scene blown out to white, standing). The wait moves
            // here, to the CPU's read of GPU results that have write-backs: their write-back value below then has that replay's
            // registrations, the order the poll's lock gave. (Every invalidate waiting cost the main thread and the module
            // workers 1.2-1.8 ms a frame each: most ranges have no write-backs.)
            // (TICK-059) with RX_VK_READBACK_TICKET the ticket's wait above replaces this one (=2: here, a diagnostic)
            rbs.ever = true;
            rbs.skip();
            if (rb_late) {}   // (READB2: no wait for the replay in progress either)
            else if (ticket == 2) order_ticket_wait();
            else if (!ticket && fence_poll_fast_on() && !async_on() && sync_waits_on() && !per_queue_fences_off()) {
                jt_mark(36, 0);   // (36/37: the readback waiting for the replay in progress)
                { std::lock_guard lk(sync_order_mu); }
                jt_mark(37, 0);
            }
            rbs.mark(0);
            memory_note_readback(host->gpu_guest(gpu), size);   // (PR 430: the CPU may write it back: memory_rb_refresh)
            static std::atomic<int64_t> calls{0}, waited{0}, ns{0};
            const auto w0 = std::chrono::steady_clock::now();
            bool w = false;
            const uint64_t f0 = fence(), c0 = completed();
            const bool behind0 = replay_behind();
            static const bool no_catchup = getenv("RX_VK_READBACK_NO_CATCHUP") != nullptr;   // (A/B: recorded work only)
            // (hookshot) not on the submitting thread's replay (the default): there what is handed over is recorded at once, and
            // the work not recorded yet is stopped at an event wait. Catching up forced it past that wait, ahead of the work it
            // waits for (OoT's presentation work before the scene's: the fog of the frame before, for a frame, at 1 in 20 of the
            // exposure readbacks). The write-back is waited for on the recordings' timeline instead, which a stopped queue
            // does not hold back
            const bool unforced = !async_on() && sync_waits_on() && !per_queue_fences_off();
            rbs.skip();
            if (behind0 && !no_catchup && !unforced && !rb_late) wait_queue_empty(), w = true;   // (work handed over may write it back too)
            rbs.mark(1);
            const auto w1 = std::chrono::steady_clock::now();
            const uint64_t v = memory_writeback_value(host->gpu_guest(gpu), size, nullptr);
            if (rb_audit_post.on) rb_audit_post.v0 = v;   // (FLASH2: the value this read waits for)
            rbs.value = v, rbs.fence_at = f0;
            rbs.skip();
            // (RX_VK_READBACK_LATE: a range a rule names is read as guest memory holds it, with no wait at all)
            const bool pend = v > completed();
            const bool late = pend && (rb_late || readback_late_wanted(size, v >= f0));
            if (pend) rbs.pending = true, rbs.newest = v >= f0, rbs.late = late;
            rbs.skip();
            int64_t phase_ns[readback_wait::kPhases] = {};   // (v0.4.4: where this read waited, for the hitch rows' label)
            bool cut = false;
            const auto steady = [] { return std::chrono::steady_clock::now(); };
            const auto ns_since = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
                return (int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count();
            };
            if (pend && !late) {
                int ok = 0;
                const auto p0 = steady();
                if (!(unforced && wait_recorded(v, UINT64_MAX, &ok))) {
                    rbs.mark(2);
                    if (unforced && replay_behind()) wait_queue_empty();   // (not recorded whole: as before)
                    rbs.mark(1);
                    const auto p1 = steady();
                    wait_value(v, "invalidate");
                    rbs.mark(3);
                    phase_ns[readback_wait::kRecorded] += ns_since(p0, p1), phase_ns[readback_wait::kGpu] += ns_since(p1, steady());
                } else {
                    rbs.mark(2);
                    phase_ns[readback_wait::kRecorded] += ns_since(p0, steady());
                }
                // (sprint 5, RX_VK_READBACK_STRICT: the value itself reached on the GPU's timeline before the CPU reads)
                static std::atomic<int64_t> st_strict{0}, st_cut{0};
                if ((readback_strict_wanted(size) || readback_strict_slow(size)) && v > completed()) {
                    const auto s0 = steady();
                    if (strict_bounded_for(size, gpu)) {   // (v0.4.4: the light meter's page, zeroed and held on the GPU's side: a bounded wait)
                        if (!wait_value_bounded(v)) {
                            cut = true;
                            if (st_cut.fetch_add(1) % 500 == 0)
                                logf("vk: readback strict: %lld waits on the light meter ran out of RX_VK_STRICT_BOUND_MS and read on", (long long)st_cut.load());
                        }
                    } else {
                        wait_value(v, "invalidate (strict)");
                    }
                    phase_ns[readback_wait::kStrict] += ns_since(s0, steady());
                    rbs.mark(4);
                    if (st_strict.fetch_add(1) % 500 == 0) logf("vk: readback strict: %lld waits for the value past the recordings' timeline", (long long)st_strict.load());
                }
                w = true;
            }
            if (w) {
                waited++;
                const int64_t d = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
                ns += d;
                st_rb_wait_ns.fetch_add(d, std::memory_order_relaxed);
                if (d >= 1000000) {   // (v0.4.4: a wait of 1 ms or more: its label for the frame's hitch row)
                    char lab[64];
                    const int ph = readback_wait::longest(phase_ns, cut);
                    uint64_t plo = 0, phi = 0;
                    uint32_t pflags = 0;
                    if (!memory_nvn_pool_of(host->gpu_guest(gpu), &plo, &phi, &pflags)) plo = 0;
                    readback_wait::label(lab, sizeof lab, ph, size, size == 0x1040 && memory_is_meter(host->gpu_guest(gpu)),
                                         d >= 4000000 ? rb_caller_site() : 0, plo);
                    rb_worst_note(d, lab);
                }
                static const bool log_each = getenv("RX_VK_LOG_READBACK_WAITS") != nullptr;
                static std::atomic<int> logged{0};
                if (log_each && presents_now > 4000 && logged++ < 300)
                    logf("vk: readback wait %lld %#llx +%#llx: %.2f ms (catch-up %.2f) value %llu, fence %llu, done %llu, behind %d",
                         (long long)presents_now, (unsigned long long)gpu, (unsigned long long)size, d / 1e6,
                         std::chrono::duration_cast<std::chrono::nanoseconds>(w1 - w0).count() / 1e6, (unsigned long long)v,
                         (unsigned long long)f0, (unsigned long long)c0, (int)behind0);
            }
            if (++calls % 3000 == 0) {
                const int64_t n = waited.exchange(0);
                logf("vk: readbacks of GPU results: %lld of 3000 waited for their write-back, %.2f ms each", (long long)n,
                     n ? ns.exchange(0) / (double)n / 1e6 : 0.0);
            }
        }
    }
    if (ring_serve) rbring_apply(gpu, size);   // (STEP1, HL_RB_LAG: after everything else the invalidate does, nothing lands over it)
    else if (size) rbring_check(gpu, size);    // (HL_RB_LAG_CHECK=1: the ring's candidate against what the waits left)
    if (size && !skip_old) rbearly_check(gpu, size);   // (ORDER2, RX_VK_RB_EARLY=2: the copy the rule picks against what the waits left)
    {   // (ported from hookshot 53eb0441, pixl27, RX_VK_METER_HOLD=0 turns it off) OoT's exposure sums read before a new result
        // has landed are the zeros the game wrote after its last read: it is given the last result again
        if (expo_skip) {
            expo_answer(gpu);
        } else if (meter_hold_on() && size == 0x1040 && memory_is_meter(host->gpu_guest(gpu))) {
            static std::mutex mu;
            static std::unordered_map<uint64_t, std::array<uint32_t, 4>> last;
            static std::atomic<int64_t> st_reads{0}, st_given{0};
            std::array<uint32_t, 4> w{};
            host->gpu_read(gpu, w.data(), 16);
            std::lock_guard lk(mu);
            bool held = false;
            static std::unordered_map<uint64_t, int64_t> in_a_row;   // (EXPO1: reads given the last result one after another, a block)
            if (w[0] | w[1] | w[2] | w[3]) {
                last[gpu] = w;
                in_a_row.erase(gpu);
            } else if (auto it = last.find(gpu); it != last.end()) {
                host->gpu_write(gpu, it->second.data(), 16);
                st_given++;
                held = true;
                // (EXPO1) a block given the last result for long is one whose GPU results no longer reach the game (the exposure frozen):
                // said once a streak, at 600 reads, and every 20000 after
                const int64_t k = ++in_a_row[gpu];
                if (k == 600 || k % 20000 == 0)
                    logf("vk: exposure sums: block %#llx read zero %lld times in a row, given the last result each time: its GPU results do "
                         "not reach the game (RX_VK_METER_HOLD; docs/research/expo1-stuck-meter.md)", (unsigned long long)host->gpu_guest(gpu),
                         (long long)k);
            }
            if (const int cap = meter_log_rows(); cap > 0) {   // (EXPO1, HL_METER_LOG: a row when a block's held / fresh state changes, and every 300 reads)
                struct Seen { bool held = false; int64_t reads = 0; };
                static std::unordered_map<uint64_t, Seen> seen;
                static int rows = 0;
                Seen& s = seen[gpu];
                if ((s.held != held || s.reads < 3 || s.reads % 300 == 0) && rows < cap) {
                    rows++;
                    char ring[1400];
                    rbring_describe(host->gpu_guest(gpu), size, ring, sizeof ring);
                    logf("vk: meter read frame %lld %#llx: %08x %08x %08x %08x%s (read %lld of it; ring %s): %s", (long long)rb_frame_now(),
                         (unsigned long long)host->gpu_guest(gpu), w[0], w[1], w[2], w[3], held ? " zero, HELD" : "", (long long)s.reads,
                         ring_serve ? "serves" : "does not serve", ring);
                }
                s.held = held, s.reads++;
            }
            if (meter_trace_on()) {   // (FLASH1, HL_METER_TRACE=1: every read; the words the game is handed, where they came from)
                const RbApplyNote rn = rbring_take_note();
                const std::array<uint32_t, 4> g = held ? last[gpu] : w;
                logf("vk: mtrace read f %lld p %lld %#llx: %08x %08x%s ring %d t %lld v %llu done %llu", (long long)rb_frame_now(),
                     (long long)presents_now, (unsigned long long)host->gpu_guest(gpu), g[0], g[3], held ? " HELD" : "",
                     ring_serve ? rn.kind : -1, (long long)rn.tag, (unsigned long long)rn.value,
                     (unsigned long long)vk_timeline_reached());
            }
            if (++st_reads % 2000 == 0)
                logf("vk: exposure sums: 2000 reads, %lld of them given the last result again (RX_VK_METER_HOLD)", (long long)st_given.exchange(0));
        }
    }
    if (size == 0x1040 && expo_mode() == 2) expo_check(gpu);   // (EXPO1, HL_EXPO_GPU=2: what the old path read against the ring)
    {   // (sprint 5, RX_VK_LOG_READBACK2=<present>: what the CPU is about to read, after the waits: 400 ranges of 0x1000 bytes or more)
        static const int64_t from = getenv("RX_VK_LOG_READBACK2") ? atoll(getenv("RX_VK_LOG_READBACK2")) : -1;
        static std::atomic<int> n{0};
        // (EXPO1) RX_VK_LOG_READBACK2_SIZE=<hex>: only ranges of that size; RX_VK_LOG_READBACK2_ROWS=<n>: the cap (default 400)
        static const uint64_t only = getenv("RX_VK_LOG_READBACK2_SIZE") ? strtoull(getenv("RX_VK_LOG_READBACK2_SIZE"), nullptr, 16) : 0;
        static const int cap = getenv("RX_VK_LOG_READBACK2_ROWS") ? atoi(getenv("RX_VK_LOG_READBACK2_ROWS")) : 400;
        if (from >= 0 && presents_now >= from && size >= 0x20 && (!only || size == only) && n++ < cap) {
            std::vector<uint32_t> w(size / 4);
            host->gpu_read(gpu, w.data(), w.size() * 4);
            size_t nz = 0, first = 0;
            uint64_t sum = 0;
            for (size_t i = 0; i < w.size(); i++)
                if (w[i]) { if (!nz) first = i; nz++, sum += w[i]; }
            logf("vk: readback2 %lld %#llx +%#llx: %zu non-zero words (first at %zu: %08x %08x %08x %08x), words 0-3 %08x %08x %08x %08x, sum %llx; value %llu done %llu fence %llu",
                 (long long)presents_now, (unsigned long long)gpu, (unsigned long long)size, nz, first, w[first], first + 1 < w.size() ? w[first + 1] : 0,
                 first + 2 < w.size() ? w[first + 2] : 0, first + 3 < w.size() ? w[first + 3] : 0, w[0], w[1], w[2], w[3], (unsigned long long)sum,
                 (unsigned long long)memory_writeback_value(host->gpu_guest(gpu), size, nullptr), (unsigned long long)completed(), (unsigned long long)fence());
        }
    }
    // (textures the GPU wrote there: their texels into memory before the CPU reads it, as vmap_changing does. The game
    // waited for the work that wrote them; the replay is caught up first)
    {   // (RX_VK_READBACK_OFF_FILE=<path> (A/B): while that file exists, not)
        static const char* off_file = getenv("RX_VK_READBACK_OFF_FILE");
        if (off_file && GetFileAttributesA(off_file) != INVALID_FILE_ATTRIBUTES) return;
    }
    // (the replay caught up first only for ranges a texture the GPU wrote may be in: MKW invalidates a few buffer
    // ranges every frame (GPU results it reads back, written back with their submission; one of them a ring of
    // slots at a new address each time), and the catch-up for each held its main thread until the replay had
    // recorded everything queued: ~10% of the main thread's time. A 1 MB region caught up for kProbe times without a
    // texture found holds buffers only from then on; one a texture was ever found in keeps the catch-up.
    // RX_VK_INVALIDATE_WAIT=1: every range, as before)
    // (decided by the live textures' storage, not by what the replay has listed: a region guessed to hold buffers
    // only, after probes that found no texture, left MKW's Grand Prix waiting at its map for a texture's texels)
    static const bool always = getenv("RX_VK_INVALIDATE_WAIT") != nullptr;
    if (!size) return;
    // (hookshot) and on the submitting thread's replay, the catch-up lets on what may go without forcing anything past its wait
    // (once the exposure readback above no longer did, this one forced OoT's presentation work on, every frame or two)
    const bool unforced = !async_on() && sync_waits_on() && !per_queue_fences_off();
    rbs.skip();
    struct Tex5 { RbScope& r; ~Tex5() { r.mark(5); } } tex5{rbs};
    if (!texture_gpu_written_in(gpu, size)) {
        if (!replay_behind()) return;
        if (!always && !tex_pages_any(gpu, size)) return;   // (no texture's storage there: buffers only)
        unforced ? sync_settle() : wait_queue_empty();
        if (!texture_gpu_written_in(gpu, size)) return;
    }
    {   // (what the catch-ups for a texture cost the game's thread, every 300 calls)
        static std::atomic<int64_t> calls{0}, ns{0};
        const auto w0 = std::chrono::steady_clock::now();
        unforced ? sync_settle() : wait_queue_empty();
        ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
        if (++calls % 300 == 0)
            logf("vk: invalidate %#llx +%#llx: textures there; the catch-ups waited %.2f ms each (300 calls)",
                 (unsigned long long)gpu, (unsigned long long)size, ns.exchange(0) / 300.0 / 1e6);
    }
    ReplayLock lk;
    texture_flush_to_guest(gpu, size);
}
void do_texture_released(const nvn_tex* t) {
    ReplayLock lk;
    if (t) {
        mkwvk::texture_released(t->serial);   // (vk_bank.cpp: the registrations of it)
        mkwvk::texture_released(t);           // (vk_texture.cpp: its image may take CPU writes again)
    }
}

// ---- presents ----
struct Frame {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkFence acq = VK_NULL_HANDLE;   // (TICK-053, RX_VK_ACQUIRE_FENCE: the acquire's fence, waited for here instead of the semaphore on the queue)
};
// (HeyListen TICK-053) The blit's submit waits on the queue for the acquired image's semaphore: the only wait the GPU is ever
// given. With the game's thread let run ahead of the GPU (RX_VK_LATE_MERGE) the GPU sat in that wait 30-50 ms a frame on PC 3050
// (the gaps between recordings, gpu_time_collect), every later submission behind it: 66 ms frames at "99% busy". With
// RX_VK_ACQUIRE_FENCE=1 the acquire signals a fence instead, waited for on this thread before the blit is submitted without a wait:
// the queue never stops, the presentation thread waits for the image. Timed: "vk: acquire waits"
bool acquire_fence_on() {
    static const bool v = getenv("RX_VK_ACQUIRE_FENCE") && atoi(getenv("RX_VK_ACQUIRE_FENCE")) != 0;
    return v;
}
double st_acq_wait_ms, st_acq_wait_max_ms;
int64_t st_acq_waits;
// (TICK-053) the blit's own GPU time and the queue's gaps around it: a timestamp at the blit's start and end, read 3 presents
// later (the slot's fence waited for). With the recordings' absolute timestamps (gpu_time_collect) the gap before the blit
// (the last recording's end to the blit's start) and after it (to the next recording's start) tell where the queue stops
VkQueryPool blit_ts_pool = VK_NULL_HANDLE;
bool blit_ts_pending[3];
double st_blit_ms, st_blit_before_ms, st_blit_after_ms, st_blit_before_max_ms, st_blit_after_max_ms;
int64_t st_blit_n;
uint64_t blit_last_end;
Frame frames[3];
uint32_t frame_index = 0;
int64_t presents = 0;

// offscreen (no window): the picture, and the readback of a screenshot
VkImage off_image = VK_NULL_HANDLE;
VmaAllocation off_alloc = nullptr;
// (two readbacks, by the present's parity: a shot is read at a later present, after that one's own copy was submitted,
// and with one buffer the CPU read it while the GPU wrote the next frame over it: torn shots, and flashes counted)
VkBuffer shot_bufs[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
VmaAllocation shot_allocs[2] = {nullptr, nullptr};
void* shot_maps[2] = {nullptr, nullptr};
// (RX_VK_SHOT_W / RX_VK_SHOT_H: another size, e.g. the game's output size for its own pixels)
uint32_t shot_dimension(const char* text, uint32_t fallback) {
    if (!text) return fallback;
    if (!*text) return 0;
    uint32_t value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9') return 0;
        const uint32_t digit = (uint32_t)(*text - '0');
        if (value > (UINT32_MAX - digit) / 10) return 0;
        value = value * 10 + digit;
    }
    return value;
}
const uint32_t kShotW = shot_dimension(getenv("RX_VK_SHOT_W"), 1280),
               kShotH = shot_dimension(getenv("RX_VK_SHOT_H"), 720);
VkImage shot_image = VK_NULL_HANDLE;
VkImageView shot_view = VK_NULL_HANDLE;   // (hookshot: RX_VK_SHOT_MENU's menu draws through it)
VkBuffer made_buf = VK_NULL_HANDLE;   // (RX_VK_SHOT_MADE: a made frame's readback)
VmaAllocation made_buf_alloc = nullptr;
void* made_map = nullptr;
VkImage made_image = VK_NULL_HANDLE;
VmaAllocation made_image_alloc = nullptr;
VmaAllocation shot_image_alloc = nullptr;

bool shot_dimensions_ready() {
    static int state = 0;
    if (state) return state > 0;
    state = -1;
    const uint32_t limit = dev.props.limits.maxImageDimension2D;
    const uint64_t pixels = (uint64_t)kShotW * kShotH, row = (uint64_t)kShotW * 3 + 1;
    bool valid = false;
    if (kShotW && kShotH && kShotW <= limit && kShotH <= limit && pixels <= SIZE_MAX / 4) {
        const uint64_t raw = row * kShotH;
        // write_png emits one IDAT: zlib header, stored blocks (5 bytes per65535), and Adler32.
        // PNG chunks are limited to2^31-1 bytes. This is an encoder limit, not a memory budget.
        constexpr uint64_t max_chunk = 0x7fffffffu;
        if (raw <= max_chunk) {
            const uint64_t encoded = 2 + raw + 5 * ((raw + 65534) / 65535) + 4;
            valid = encoded <= max_chunk && encoded <= SIZE_MAX - 4;
        }
    }
    if (!valid) {
        logf("vk: screenshots disabled: RX_VK_SHOT_W/H must be positive decimal dimensions within the device limit "
             "(%u) and the PNG/readback size limits (got %ux%u)", limit, kShotW, kShotH);
        return false;
    }
    state = 1;
    return true;
}

bool made_shot_init() {
    if (made_image) return true;
    VkImage next_image = VK_NULL_HANDLE;
    VmaAllocation next_alloc = nullptr, next_buf_alloc = nullptr;
    VkBuffer next_buf = VK_NULL_HANDLE;
    void* next_map = nullptr;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {kShotW, kShotH, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!create_image(ci, next_image, next_alloc)) return false;
    if (!create_buffer((uint64_t)kShotW * kShotH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true,
                       next_buf, next_buf_alloc, &next_map)) {
        destroy_image(next_image, next_alloc);
        return false;
    }
    made_image = next_image, made_image_alloc = next_alloc;
    made_buf = next_buf, made_buf_alloc = next_buf_alloc, made_map = next_map;
    return true;
}

bool offscreen_init() {
    if (!shot_dimensions_ready()) return false;
    if (off_image) return true;
    VkImage next_off = VK_NULL_HANDLE, next_shot = VK_NULL_HANDLE;
    VkImageView next_view = VK_NULL_HANDLE;
    VmaAllocation next_off_alloc = nullptr, next_shot_alloc = nullptr, next_allocs[2]{};
    VkBuffer next_bufs[2]{};
    void* next_maps[2]{};
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {dev.swap_extent.width, dev.swap_extent.height, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    bool ok = create_image(ci, next_off, next_off_alloc);
    ci.extent = {kShotW, kShotH, 1};
    ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;   // (hookshot: RX_VK_SHOT_MENU draws the menu over it, vk_menu.cpp)
    ok = ok && create_image(ci, next_shot, next_shot_alloc);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = next_shot;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ci.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    ok = ok && vkCreateImageView(dev.device, &vi, nullptr, &next_view) == VK_SUCCESS;
    for (int i = 0; i < 2; i++)
        ok = ok && create_buffer((uint64_t)kShotW * kShotH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true,
                                 next_bufs[i], next_allocs[i], &next_maps[i]);
    if (!ok) {
        for (int i = 0; i < 2; i++)
            if (next_bufs[i]) destroy_buffer(next_bufs[i], next_allocs[i]);
        if (next_view) vkDestroyImageView(dev.device, next_view, nullptr);
        if (next_shot) destroy_image(next_shot, next_shot_alloc);
        if (next_off) destroy_image(next_off, next_off_alloc);
        return false;
    }
    // Publish the ready marker only after both images, the menu view and both mapped readbacks exist.
    off_image = next_off, off_alloc = next_off_alloc;
    shot_image = next_shot, shot_image_alloc = next_shot_alloc;
    shot_view = next_view;
    for (int i = 0; i < 2; i++)
        shot_bufs[i] = next_bufs[i], shot_allocs[i] = next_allocs[i], shot_maps[i] = next_maps[i];
    return true;
}

void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}

/// The crop of src (x, y, w, h; w 0: all of it) scaled into a rectangle of dst.
void blit_crop_to_rect(VkCommandBuffer cmd, VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImage dst,
                       VkImageLayout dst_layout, PresentRect rect) {
    int x0 = 0, y0 = 0, x1 = (int)sw, y1 = (int)sh;
    if (crop && crop[2] > 0 && crop[3] > 0) x0 = crop[0], y0 = crop[1], x1 = crop[0] + crop[2], y1 = crop[1] + crop[3];
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[0] = {x0, y0, 0};
    b.srcOffsets[1] = {std::min(x1, (int)sw), std::min(y1, (int)sh), 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstOffsets[0] = {(int)rect.x, (int)rect.y, 0};
    b.dstOffsets[1] = {(int)(rect.x + rect.w), (int)(rect.y + rect.h), 1};
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_GENERAL, dst, dst_layout, 1, &b, VK_FILTER_LINEAR);
}

/// The crop of src scaled to the whole destination (captures keep their existing dimensions).
void blit_crop(VkCommandBuffer cmd, VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImage dst,
               VkImageLayout dst_layout, uint32_t dw, uint32_t dh) {
    blit_crop_to_rect(cmd, src, sw, sh, crop, dst, dst_layout, {0, 0, dw, dh});
}

// ---- PNG (stored deflate blocks: no compression library needed) ----
uint32_t crc32(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFFu) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> out{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t k = i;
            for (int j = 0; j < 8; j++) k = k & 1 ? 0xEDB88320u ^ (k >> 1) : k >> 1;
            out[i] = k;
        }
        return out;
    }();
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c;
}
} // namespace
void replay_sub_complete_if_pending() { sub_complete_if_pending_impl(); }   // (stream SUB1: vk_memory.cpp's)
/// (STEP1, HL_RB_LAG) the timeline reaching v within ms, the held submits sent first
bool rbring_wait_value(uint64_t v, double ms) {
    queue_flush_for(FR_VALUE);
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    const VkResult r = vkWaitSemaphores(dev.device, &wi, (uint64_t)(ms * 1e6));
    (void)completed();
    return r == VK_SUCCESS;
}


// (vk_internal.h) Called while replaying, including workers joined before the next signal is issued. The current logical value may
// already have completed before a stopped queue resumes. A new signal instead follows every recording using the resources being
// retired, batched work and the unsignalled post-present interpolation recording included. Zero retains forever.
uint64_t vk_retirement_value() {
    return timeline && signaled != UINT64_MAX ? signaled + 1 : 0;
}

/// A submission or a wait came back VK_ERROR_DEVICE_LOST. Nothing sent from here on runs, and the replay kept going: no
/// submission completed again, so no capture or staging arena was let go, and system memory filled until the window was
/// closed (issue 1275: captures kept 25 -> 6527, staging 256 -> 1408 MB). Now the report once (a thread that sees the loss
/// too waits for it, instead of ending the process before it is written), then the process ends as replay_fatal does
[[noreturn]] void device_lost() {
    static std::once_flag once;
    std::call_once(once, [] {
        perf_report_final(perf_report::kDeviceLost);   // (the performance summary's last, once, before the process ends)
        checkpoints_report();
    });
    replay_fatal("the GPU device was lost (VK_ERROR_DEVICE_LOST): the driver stopped or reset the GPU, and nothing sent "
                 "to it runs any more (on Linux, dmesg or journalctl -k around this time names the reset)");
}

bool write_png(const char* path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    auto failed = [path](const char* phase, unsigned error = 0) {
        static std::atomic<unsigned> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) < 8)
            logf("vk: PNG %s failed (error %u): %s", phase, error, path ? path : "(null)");
        return false;
    };
    if (!path || !*path || !rgba || !w || !h || w > 0x7fffffffu || h > 0x7fffffffu)
        return failed("dimensions/path");
    const uint64_t pixels = (uint64_t)w * h;
    if (pixels > SIZE_MAX / 4) return failed("size");
    const uint64_t raw_size = ((uint64_t)w * 3 + 1) * h;
    constexpr uint64_t max_chunk = 0x7fffffffu;
    if (raw_size > max_chunk || 6 + raw_size + 5 * ((raw_size + 65534) / 65535) > max_chunk)
        return failed("size");
    try {
        std::vector<uint8_t> raw;
        raw.reserve((size_t)(w * 3 + 1) * h);
        for (uint32_t y = 0; y < h; y++) {
            raw.push_back(0);
            for (uint32_t x = 0; x < w; x++) {
                const uint8_t* q = rgba + ((size_t)y * w + x) * 4;
                raw.insert(raw.end(), q, q + 3);
            }
        }
        std::vector<uint8_t> z = {0x78, 0x01};
        uint32_t a = 1, b = 0;
        for (uint8_t c : raw) a = (a + c) % 65521, b = (b + a) % 65521;
        for (size_t at = 0; at < raw.size();) {
            const size_t n = std::min<size_t>(65535, raw.size() - at);
            z.push_back(at + n == raw.size() ? 1 : 0);
            z.push_back((uint8_t)n), z.push_back((uint8_t)(n >> 8));
            z.push_back((uint8_t)~n), z.push_back((uint8_t)(~n >> 8));
            z.insert(z.end(), raw.begin() + (long)at, raw.begin() + (long)(at + n));
            at += n;
        }
        const uint32_t adler = b << 16 | a;
        for (int i = 3; i >= 0; i--) z.push_back((uint8_t)(adler >> (i * 8)));

        // Encode before opening a file; only a completed private temporary replaces the destination.
        static std::atomic<uint64_t> next{0};
        std::string temporary;
        FILE* f = nullptr;
        for (int attempt = 0; attempt < 128; attempt++) {
            temporary = std::string(path) + ".part." + std::to_string(next.fetch_add(1, std::memory_order_relaxed));
            f = fopen(temporary.c_str(), "wbx");
            if (f || errno != EEXIST) break;
        }
        if (!f) return failed("open", errno);
        bool ok = true;
        unsigned error = 0;
        const char* phase = "write";
        auto put = [&](const void* bytes, size_t n) {
            if (ok && n && fwrite(bytes, 1, n, f) != n) {
                error = errno ? errno : EIO;
                ok = false;
            }
        };
        auto be32 = [&](uint32_t v) {
            const uint8_t q[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
            put(q, sizeof q);
        };
        auto chunk = [&](const char* type, const uint8_t* d, size_t n) {
            be32((uint32_t)n);
            put(type, 4);
            put(d, n);
            be32(crc32(d, n, crc32((const uint8_t*)type, 4)) ^ 0xFFFFFFFFu);
        };
        static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
        put(sig, sizeof sig);
        const uint8_t ihdr[13] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                                 (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0};
        chunk("IHDR", ihdr, sizeof ihdr);
        chunk("IDAT", z.data(), z.size());
        chunk("IEND", nullptr, 0);
        if (fclose(f) != 0) {
            if (ok) phase = "close", error = errno ? errno : EIO;
            ok = false;
        }
        if (ok) {
            phase = "publish";
#ifdef _WIN32
            ok = MoveFileExA(temporary.c_str(), path, MOVEFILE_REPLACE_EXISTING) != 0;
            if (!ok) error = GetLastError();
#else
            ok = rename(temporary.c_str(), path) == 0;
            if (!ok) error = errno;
#endif
        }
        if (!ok) {
            if (remove(temporary.c_str()) != 0) failed("temporary cleanup", errno);
            return failed(phase, error);
        }
        return true;
    } catch (const std::exception&) {
        return failed("encoding allocation");
    }
}

// (do_present: the game's picture is already HDR10, Native HDR taken. Read by present_image, and by vk_fsr4.cpp and vk_dlss.cpp,
// whose context and feature are made for HDR colour while it is)
std::atomic<bool> present_native_pq{false};
/// (RX_VK_HDR_FORCE=1, for a PC with no HDR display: the game is told its display is HDR10 although the swapchain is SDR, so its
/// own HDR path runs and can be looked at in the dumps and the shots; what the window shows is then not meant to look right)
bool hdr_forced() {
    static const bool on = getenv("RX_VK_HDR_FORCE") && atoi(getenv("RX_VK_HDR_FORCE")) != 0;
    return on;
}
/// Whether the game is told it has an HDR10 display and its PQ picture is taken as it is (the HDR row on Native; out of the
/// unnamed namespace for vk_menu.cpp's scene_tonemap_on)
bool hdr_game_native() { return (dev.hdr || hdr_forced()) && opts.hdr == 2; }

namespace {

int64_t fps_n = 0;
std::chrono::steady_clock::time_point fps_t = std::chrono::steady_clock::now();

/// RX_VK_SLOW_LOG=<ms>: a frame that long after the last: its replay's times, for what the stutters are
void log_slow_frame() {
    static const int limit = getenv("RX_VK_SLOW_LOG") ? atoi(getenv("RX_VK_SLOW_LOG")) : 0;
    if (!limit) return;
    static auto last_t = std::chrono::steady_clock::now();
    static int64_t last[PROF_COUNT];
    static int64_t last_pl, last_tr, last_d, last_up;
    static int logged;
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - last_t).count();
    last_t = now;
    int64_t d = 0, sk = 0, di = 0, pl = 0, tr = 0, fl = 0, up = 0, astc = 0, upb = 0;
    draw_stats(&d, &sk, &di, &pl);
    shader_stats(&tr, &fl);
    texture_stats(&up, &astc, &upb);
    if (ms >= limit && d - last_d >= 500 && logged < 800) {
        logged++;
        const auto dp = [](int i) { return (prof_ns[i] - last[i]) / 1e6; };
        logf("vk: slow frame at present %lld: %.1f ms; submit %.1f, draw %.1f, descriptors %.1f, pipelines %.1f, programs %.1f, "
             "commands %.1f, memory sync %.1f, queue submit %.1f, slot wait %.1f; %lld draws, %lld new pipelines, %lld new programs, "
             "%lld uploads", (long long)presents, ms, dp(PROF_SUBMIT), dp(PROF_DRAW), dp(PROF_DESC), dp(PROF_PIPE), dp(PROF_PROGRAM),
             dp(PROF_CMDS), dp(PROF_MEMSYNC), dp(PROF_QSUBMIT), dp(PROF_SLOTWAIT), (long long)(d - last_d), (long long)(pl - last_pl),
             (long long)(tr - last_tr), (long long)(up - last_up));
    }
    for (int i = 0; i < PROF_COUNT; i++) last[i] = prof_ns[i];
    last_pl = pl, last_tr = tr, last_d = d, last_up = up;
}

uint64_t made_ring[32];
int64_t made_ring_present = 0;
void log_frame_stats() {
    log_slow_frame();
    // (FOOT3) the pipeline cache's count, every five seconds of presents: what play built that its file did not hold
    if (presents && presents % 600 == 0)
        logf("vk: pipeline cache: %lld pipelines new to the file since the start, %lld since its last save",
             (long long)pcache_new_since_start(), (long long)pcache_new_since_save());
    made_ring[presents % 32] = texture_made();
    made_ring_present = presents;
    if (++fps_n == 120) {
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - fps_t).count();
        int64_t d = 0, sk = 0, di = 0, pl = 0, tr = 0, fl = 0, passes = 0, mesh = 0, up = 0, astc = 0, upb = 0;
        int64_t st_clears = 0, masked = 0;
        clear_stats(&st_clears, &masked);
        double pms = 0;
        draw_stats(&d, &sk, &di, &pl);
        draw_stats2(&passes, &mesh, &pms);
        shader_stats(&tr, &fl);
        texture_stats(&up, &astc, &upb);
        int64_t pskip = 0, pwaits = 0;
        double pwait_ms = 0;
        draw_stats3(&pskip, &pwaits, &pwait_ms);
        static int64_t l_pskip, l_pwaits;
        static double l_pwait_ms;
        static int64_t l_reused, l_saves;
        int64_t links = 0, lib_hits = 0, lib_cold = 0, lib_built = 0;
        double link_ms = 0, lib_build_ms = 0;
        static int64_t l_links;
        static double l_link_ms;
        char libs[256] = "";   // (the stage libraries' part of the line, with RX_VK_GPL only: other logs keep the line they had)
        if (draw_stats4(&links, &link_ms, &lib_hits, &lib_cold, &lib_built, &lib_build_ms))
            snprintf(libs, sizeof libs, "; %.2f library links tried (%.2f ms), %lld libraries the driver had and %lld cold in all; "
                     "%lld of the cold built by workers (%.0f ms)", (links - l_links) / 120.0, (link_ms - l_link_ms) / 120.0,
                     (long long)lib_hits, (long long)lib_cold, (long long)lib_built, lib_build_ms);
        static int64_t l_partial;
        logf("vk: a frame: %.0f draws kept their neighbour's descriptors (%.0f of them through other slots' registrations), %.0f made only their uniform buffer slots again (RX_VK_DESC_PARTIAL)",
             (draw_desc_reused() - l_reused) / 120.0, (draw_slotgen_saves() - l_saves) / 120.0, (draw_desc_partial() - l_partial) / 120.0);
        l_reused = draw_desc_reused(), l_saves = draw_slotgen_saves(), l_partial = draw_desc_partial();
        static int64_t l_fresh;
        const int64_t fresh = draw_pipe_fresh_skips();
        logf("vk: a frame: %.1f draws left out (not ready; %.2f of them for a pipeline, into targets made that frame), %.2f waits for "
             "shaders or pipelines (%.1f ms); translation %.0f ms in all, %d jobs queued%s",
             (pskip - l_pskip) / 120.0, (fresh - l_fresh) / 120.0, (pwaits - l_pwaits) / 120.0, (pwait_ms - l_pwait_ms) / 120.0,
             shader_translate_ms(), jobs_pending(), libs);
        l_fresh = fresh;
        const double overlay_wait_ms = (pwait_ms - l_pwait_ms) / 120.0;   // (the overlay's lines: vk_overlay.cpp)
        static double l_swait_ms;
        const double swait_ms = draw_shader_wait_ms(), overlay_shader_wait_ms = (swait_ms - l_swait_ms) / 120.0;
        l_swait_ms = swait_ms;
        double overlay_replay_ms = -1;
        l_pskip = pskip, l_pwaits = pwaits, l_pwait_ms = pwait_ms, l_links = links, l_link_ms = link_ms;
        {
            static const char* names[PROF_COUNT] = {"submit", "present", "draw", "descriptors", "texture lookups",
                                                    "uploads", "pipelines", "programs", "commands", "dispatch",
                                                    "memory sync", "queue submit", "slot wait"};
            static int64_t last[PROF_COUNT];
            char line[600];
            int n = snprintf(line, sizeof line, "vk: a frame's replay time (ms):");
            for (int i = 0; i < PROF_COUNT; i++) {
                if (i == PROF_SUBMIT) overlay_replay_ms = (prof_ns[i] - last[i]) / 120.0 / 1e6;
                n += snprintf(line + n, sizeof line - n, " %s %.2f%s", names[i], (prof_ns[i] - last[i]) / 120.0 / 1e6,
                              i + 1 < PROF_COUNT ? "," : "");
                last[i] = prof_ns[i];
            }
            logf("%s", line);
        }
        int64_t mirrors = 0, sync_b = 0, sync_c = 0, wb_b = 0;
        uint64_t mirror_mb = 0;
        memory_stats(&mirrors, &mirror_mb, &sync_b, &sync_c, &wb_b);
        static int64_t l_sync_b, l_sync_c, l_wb_b;
        logf("vk: a frame: mirrors %lld (%llu MB): %.2f MB synced in %.1f copies, %.2f MB written back",
             (long long)mirrors, (unsigned long long)mirror_mb, (sync_b - l_sync_b) / 120.0 / 1048576.0,
             (sync_c - l_sync_c) / 120.0, (wb_b - l_wb_b) / 120.0 / 1048576.0);
        l_sync_b = sync_b, l_sync_c = sync_c, l_wb_b = wb_b;
        static int64_t l_d, l_sk, l_di, l_pass, l_sub, l_up, l_upb, l_bar, l_ubu, l_ubo, l_wait;
        logf("vk: %lld presents, %.1f fps; a frame: %.0f draws (%.0f skipped), %.0f dispatches, %.0f passes, %.0f "
             "barriers, %.0f submits, %.1f uploads (%.1f MB), %.0f ub updates (%.0f overlays), GPU-bound wait %.1f ms; "
             "%lld pipelines (%.0f ms), %lld programs (%lld failed), %zu textures (%llu MB)",
             (long long)presents, 120.0 / secs, (d - l_d) / 120.0, (sk - l_sk) / 120.0, (di - l_di) / 120.0,
             (passes - l_pass) / 120.0, (st_barriers - l_bar) / 120.0, (st_submits - l_sub) / 120.0,
             (up - l_up) / 120.0, (upb - l_upb) / 120.0 / 1048576.0, (st_ub_updates - l_ubu) / 120.0,
             (st_ub_overlays - l_ubo) / 120.0, (st_wait_ns - l_wait) / 120.0 / 1e6, (long long)pl, pms,
             (long long)tr, (long long)fl, texture_count(), (unsigned long long)(texture_bytes() >> 20));
        draw_skip_report(120.0);
        replay_wall_report(120.0);
        small_log_report(120.0);
        {   // (hookshot: the full barriers recorded and the ones left out as the second of two in a row, RX_VK_BARRIER_DEDUPE_OFF=1)
            static int64_t l_made, l_left;
            int64_t made = 0, left = 0;
            barrier_stats(&made, &left);
            static int64_t l_relaxed;
            const int64_t relaxed = pass_barriers_relaxed();
            static int64_t l_lpar;
            const int64_t lpar = barriers_left_out_par();
            logf("vk: a frame: %.1f full barriers recorded, %.1f left out (nothing recorded since the one before; %.1f of them inside a "
                 "parallel replay), %.1f pass starts ordered in their fragment stages only (RX_VK_PASS_BARRIER=game)",
                 (made - l_made) / 120.0, (left - l_left) / 120.0, (lpar - l_lpar) / 120.0, (relaxed - l_relaxed) / 120.0);
            l_lpar = lpar;
            {   // (TICK-057: RX_VK_BARRIER_TRUST, RX_VK_GAME_BARRIER_NARROW)
                static int64_t l_pl, l_pa, l_dl, l_gn;
                int64_t pl = 0, pa = 0, dl = 0, gn = 0;
                trust_stats(&pl, &pa, &dl, &gn);
                if (pl + pa + dl + gn)
                    logf("vk: a frame: pass starts trusted %.1f (left out) + %.1f (attachments only), dispatch barriers left out %.1f, "
                         "the game's barriers in the fragment stages only %.1f", (pl - l_pl) / 120.0, (pa - l_pa) / 120.0,
                         (dl - l_dl) / 120.0, (gn - l_gn) / 120.0);
                l_pl = pl, l_pa = pa, l_dl = dl, l_gn = gn;
            }
            l_made = made, l_left = left, l_relaxed = relaxed;
            std::string fl;   // (NVN's barrier bits: ORDER_PRIMITIVES 1, ORDER_FRAGMENTS 2, ORDER_FRAGMENTS_TILED 4, ORDER_INDIRECT_DATA 8, INVALIDATE_TEXTURE 0x10, _SHADER 0x20, _TEXTURE_DESCRIPTOR 0x40, _ZCULL 0x80)
            std::lock_guard lk(st_barrier_flags_mu);
            for (const auto& [bits, n] : st_barrier_flags) {
                char b[48];
                snprintf(b, sizeof b, " %#x: %.1f;", (unsigned)bits, n / 120.0);
                fl += b;
            }
            logf("vk: a frame: the game's barriers by their NVN flags:%s", fl.c_str());
            st_barrier_flags.clear();
        }
        if (hazard_audit_on() || hazard_mode() != 0) {   // (GPUPOV) the barriers that separate no hazard, and the ones left out
            static int64_t l[4][5], lf, lk;
            int64_t c[4][5];
            int64_t folded = 0, kept = 0;
            hazard_stats(c, &folded, &kept);
            static const char* const who[4] = {"the game's", "pass starts", "dispatches", "others"};
            if (c[0][0] != l[0][0] || c[1][0] != l[1][0] || c[2][0] != l[2][0] || c[3][0] != l[3][0] || folded != lf)
                logf("vk: a frame: barriers with no hazard (RX_VK_BARRIER_AUDIT, RX_VK_BARRIER_HAZARD=%d): the game's folded %.1f "
                     "(%.1f of them two in a row)", hazard_mode(), (folded - lf) / 120.0, (kept - lk) / 120.0);
            for (int k = 0; k < 4; k++) {
                if (c[k][0] == l[k][0]) continue;
                logf("vk: a frame:   %s: %.1f checked, %.1f named windows (no dispatch, copy or storage write since), %.1f unknown "
                     "windows, %.1f read-after-write hits, %.1f left out", who[k], (c[k][0] - l[k][0]) / 120.0,
                     (c[k][1] - l[k][1]) / 120.0, (c[k][2] - l[k][2]) / 120.0, (c[k][3] - l[k][3]) / 120.0, (c[k][4] - l[k][4]) / 120.0);
                for (int j = 0; j < 5; j++) l[k][j] = c[k][j];
            }
            lf = folded, lk = kept;
        }
        {   // (longshot 9027e7374, RX_VK_MESH_CONV: the indirect mesh draws' arguments, vk_draw.cpp mesh_indirect_convert and mesh_conv_batch)
            int64_t mc[7];
            mesh_conv_stats(mc);
            int64_t stops[mesh_conv::kStops];
            for (int i = 0; i < mesh_conv::kStops; i++) stops[i] = st_mc_stops[i].exchange(0, std::memory_order_relaxed);
            std::string cut;
            for (int o = 0; o < 64; o++)
                if (const int64_t n = st_mc_stop_ops[o].exchange(0, std::memory_order_relaxed)) {
                    char b[32];
                    snprintf(b, sizeof b, " %d: %.1f;", o, n / 120.0);
                    cut += b;
                }
            logf("vk: a frame: indirect mesh draws' arguments (RX_VK_MESH_CONV=%d): %.1f converted one by one, %.1f from %.1f batches "
                 "at the game's barriers (%.1f converted in them; %.1f dropped after a write, %.1f the ring came round); scans ended at "
                 "a barrier %.1f, an op %.1f, the end %.1f, full %.1f; the draws batched by a scan right after an op that ended the one "
                 "before, by op:%s",
                 mesh_conv_mode(), mc[0] / 120.0, mc[1] / 120.0, mc[2] / 120.0, mc[3] / 120.0, mc[4] / 120.0, mc[5] / 120.0,
                 stops[mesh_conv::kStopBarrier] / 120.0, stops[mesh_conv::kStopOp] / 120.0, stops[mesh_conv::kStopEnd] / 120.0,
                 stops[mesh_conv::kStopFull] / 120.0, cut.empty() ? " none" : cut.c_str());
        }
        static int64_t l_gpu;
        static uint64_t l_made;
        static int64_t l_gpu_up, l_gpu_gap;
        logf("vk: GPU time %.1f ms a frame (the longest submission %.1f ms), uploads %.1f ms, gaps between recordings %.1f ms "
             "(the longest %.1f); %.1f textures made a frame",
             (st_gpu_ns - l_gpu) / 120.0 / 1e6, st_gpu_max_ns / 1e6, (st_gpu_up_ns - l_gpu_up) / 120.0 / 1e6,
             (st_gpu_gap_ns - l_gpu_gap) / 120.0 / 1e6, st_gpu_gap_max_ns / 1e6, (texture_made() - l_made) / 120.0);
        l_gpu_up = st_gpu_up_ns, l_gpu_gap = st_gpu_gap_ns, st_gpu_gap_max_ns = 0;
        if (feed_on()) {   // (stream ORDER3, RX_VK_FEED_LOG)
            std::vector<mkwvk::feed::Rec> v;
            {
                std::lock_guard tl(ts_mu);
                v.swap(feed_recs);
            }
            std::vector<mkwvk::feed::Span> spans;
            std::vector<mkwvk::feed::Mark> marks;
            {
                std::lock_guard l(feed_pass_mu);
                spans = feed_spans;
                marks = feed_marks;
            }
            mkwvk::feed::accumulate(feed_acc, mkwvk::feed::attribute(std::move(v), spans, 50e3, marks));
            feed_acc_frames += 120;
            if (feed_acc_frames >= 600) {
                const mkwvk::feed::Totals& t = feed_acc;
                const double f = (double)feed_acc_frames, ms = 1e6;
                logf("vk: GPU feed (RX_VK_FEED_LOG), %lld presents, ms a frame: window %.2f = GPU busy %.2f + idle between recordings %.2f; "
                     "idle = replay not ready %.2f (of it the replay in a pass %.2f; whole recordings %.2f, segments %.2f, pre-sync %.2f) + ready, not sent (in-order submit, "
                     "late fix, batch) %.2f + sent, GPU not started (driver, start latency) %.2f + sent before the GPU went idle %.2f; "
                     "%.1f recordings, %.1f gaps (%.1f of 0.5 ms and over, %.2f ms of the idle; the longest %.2f ms)",
                     (long long)feed_acc_frames, t.window / f / ms, t.busy / f / ms, t.idle / f / ms, t.not_ready / f / ms,
                     t.not_ready_busy / f / ms, t.not_ready_kind[0] / f / ms, t.not_ready_kind[1] / f / ms, t.not_ready_kind[2] / f / ms, t.held / f / ms,
                     t.after_send / f / ms, t.queued / f / ms, t.recs / f, t.gaps / f, t.big_gaps / f, t.big_idle / f / ms,
                     t.longest / ms);
                static const char* const kn[3] = {"whole recordings", "segments", "pre-sync's"};
                for (int k = 0; k < 3; k++) {   // (stream REPLAY2: what the replay thread did while the GPU waited, by the recording it waited for)
                    if (t.not_ready_kind[k] <= 0) continue;
                    char b[600];
                    int n = snprintf(b, sizeof b, "before the hand-over %.2f", t.before_hand[k] / f / ms);
                    for (int p = 0; p < mkwvk::feed::kPhases; p++)
                        if (t.phase[k][p] > 0 && n < (int)sizeof b - 60)
                            n += snprintf(b + n, sizeof b - n, ", %s %.2f", mkwvk::feed::phase_name(p), t.phase[k][p] / f / ms);
                    logf("vk: GPU feed, the replay not ready for %s (%.2f ms a frame, %.1f gaps a frame): %s", kn[k], t.not_ready_kind[k] / f / ms,
                         t.kind_gaps[k] / f, b);
                }
                logf("vk: GPU feed, submit_q waited %.2f ms a frame for sync_order_mu (%.1f times a frame)",
                     feed_lockwait_ns.exchange(0) / f / ms, feed_lockwait_n.exchange(0) / f);
                feed_acc = {};
                feed_acc_frames = 0;
            }
        }
        {   // (TICK-057) the GPU's busy tail before the late-page waits ended
            std::lock_guard tl(ts_mu);
            static int64_t l_tail_ns, l_tail_n, l_tail_recs;
            const int64_t n = st_tail_n - l_tail_n;
            if (n > 0)
                logf("vk: GPU tail before the late waits: %.2f ms busy with no gap before the waited value's end (%lld waits, %.1f "
                     "recordings each): GPU time cut inside it shortens the wait", (st_tail_ns - l_tail_ns) / (double)n / 1e6,
                     (long long)n, (st_tail_recs - l_tail_recs) / (double)n);
            l_tail_ns = st_tail_ns, l_tail_n = st_tail_n, l_tail_recs = st_tail_recs;
        }
        {   // (issue 109: the movie networks too slow on this card: left out from now on, vk_draw.cpp movie_networks_slow)
            static const bool keep_all = getenv("RX_VK_NETWORK_KEEP") && !strcmp(getenv("RX_VK_NETWORK_KEEP"), "all");
            const double gpu_ms = (st_gpu_ns - l_gpu) / 120.0 / 1e6, draws = (d - l_d) / 120.0;
            if (!keep_all && gpu_ms > 40.0 && draws < 40.0 && !movie_networks_slow.exchange(true)) {
                perf_event(perf_report::kMovieUpscalerDropped);
                logf("vk: %.0f ms of GPU time a frame for %.0f draws (a movie): its upscaler networks are left out from now on "
                     "(a linear upscale; RX_VK_NETWORK_KEEP=all keeps them)", gpu_ms, draws);
            }
        }
        l_made = texture_made();
        {
            static int64_t l_ub, l_un;
            int64_t ub = 0, un = 0;
            texture_unswizzle_stats(&ub, &un);
            logf("vk: a frame: %.2f MB unswizzled on the CPU in %.2f ms", (ub - l_ub) / 120.0 / 1048576.0,
                 (un - l_un) / 120.0 / 1e6);
            l_ub = ub, l_un = un;
        }
        {
            PerfWaits w;
            w.replay_ms = (float)overlay_replay_ms;
            w.gpu_ms = (float)((st_gpu_ns - l_gpu) / 120.0 / 1e6);
            // (the waits for a program's translation, and the rest of them, for its pipeline's build)
            w.pipe_wait_ms = (float)std::max(0.0, overlay_wait_ms - overlay_shader_wait_ms);
            w.shader_wait_ms = (float)overlay_shader_wait_ms;
            w.tex_uploads = (float)((up - l_up) / 120.0);
            perf_set_waits(w);
        }
        l_gpu = st_gpu_ns, st_gpu_max_ns = 0;
        gprof_report(120);
        l_d = d, l_sk = sk, l_di = di, l_pass = passes, l_sub = st_submits, l_up = up, l_upb = upb, l_bar = st_barriers;
        l_ubu = st_ub_updates, l_ubo = st_ub_overlays, l_wait = st_wait_ns;
        fps_t = now, fps_n = 0;
    }
}

/// (hookshot) Once a game frame: every 600 a status line (the video memory, DLSS's details while it draws), and every 60
/// a look at the driver's allowance, warned of once when the use passes it (again only after it was back under)
void status_tick() {
    namespace sl = status_line;
    static uint64_t frames = 0;
    // (the slowest frame since the last line, present to present: a stall shows here, to be matched with what the log says
    // around it, such as DLSS's feature made again)
    static int64_t last_ns = 0, slowest_ns = 0;
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (last_ns) slowest_ns = std::max(slowest_ns, now_ns - last_ns);
    // (RX_VK_FRAME_TRACE=1: every frame a line of hookshot_frames.csv beside the game, present to present and what the frame did,
    // so that each stutter can be matched to its cause: waits for shaders or pipelines, translation, uploads, the memory sync,
    // pipeline compiles, the GPU behind. RX_VK_FRAME_LOG has the frame times alone)
    static FILE* trace = [] {
        if (!getenv("RX_VK_FRAME_TRACE") || !atoi(getenv("RX_VK_FRAME_TRACE"))) return (FILE*)nullptr;
        char exe[MAX_PATH];
        const DWORD n = game_module_path(exe, MAX_PATH);
        std::string dir(exe, n);
        FILE* f = fopen((dir.substr(0, dir.find_last_of("\\/") + 1) + "hookshot_frames.csv").c_str(), "w");
        if (f) fprintf(f, "frame,ms,pipe_waits,pipe_wait_ms,left_out,translate_ms,uploads,upload_mb,textures,memsync_ms,pipelines_ms,"
                          "uploads_ms,programs_ms,slot_wait_ms,gpu_behind_ms,draw_ms,desc_ms,cmds_ms,tex_lookup_ms,textures_gone,"
                          // (TICK-051: the time since launch, the GPU's time, the captures' waits for late pages, the submits'
                          // and presents' own time, the driver's submit, ASTC transcodes, textures made, the scatter's bytes, VRAM)
                          "t_s,gpu_ms,late_wait_ms,late_waits,submit_ms,present_ms,qsubmit_ms,dispatch_ms,astc,tex_made,scatter_mb,"
                          "vram_mb,astc_again,astc_mtexels,"
                          // (TICK-053: the upload command buffers' GPU time, the gaps between recordings on the queue)
                          "gpu_up_ms,gpu_gap_ms,late_fix_ms\n");
        return f;
    }();
    // (TICK-051) seconds since the process started, for the bench's 66 s cut: the steady clock's offset from the creation time
    static const int64_t launch_offset_ns = [&] {
        if (!trace) return (int64_t)0;
        FILETIME c, e, k, u, now;
        if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return (int64_t)0;
        GetSystemTimePreciseAsFileTime(&now);
        const auto ft = [](const FILETIME& f) { return (int64_t)(((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime); };
        return (ft(now) - ft(c)) * 100 - now_ns;
    }();
    if (trace && last_ns) {
        static int64_t l_ps, l_pw, l_up, l_upb, l_wait, l_prof[PROF_COUNT];
        static double l_pwms, l_tr;
        int64_t ps = 0, pw = 0, up = 0, astc = 0, upb = 0;
        double pwms = 0;
        draw_stats3(&ps, &pw, &pwms);
        texture_stats(&up, &astc, &upb);
        const double tr = shader_translate_ms();
        const auto dp = [](int i) { return (prof_ns[i] - l_prof[i]) / 1e6; };
        static uint64_t l_gone;
        const uint64_t gone = texture_destroy_generation();
        static int64_t l_gpu_t, l_late_ns, l_late_n, l_sc, l_astc, l_gpu_up, l_gpu_gap, l_lf_wait;
        static uint64_t l_made_t;
        int64_t late_ns = 0, late_n = 0, sc = 0;
        memory_trace_counts(&late_ns, &late_n, &sc);
        static int64_t l_again, l_texels;
        int64_t again = 0, texels = 0;
        texture_trace_counts(&again, &texels);
        const uint64_t made = texture_made();
        uint64_t vused = 0, vallowed = 0;
        vram_usage_now(&vused, &vallowed);
        fprintf(trace, "%llu,%.2f,%lld,%.2f,%lld,%.1f,%lld,%.2f,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%llu,"
                       "%.3f,%.2f,%.2f,%lld,%.2f,%.2f,%.2f,%.2f,%lld,%llu,%.2f,%llu,%lld,%.2f,%.2f,%.2f,%.2f\n",
                (unsigned long long)frames, (now_ns - last_ns) / 1e6, (long long)(pw - l_pw), pwms - l_pwms, (long long)(ps - l_ps),
                tr - l_tr, (long long)(up - l_up), (upb - l_upb) / 1048576.0, texture_count(), dp(PROF_MEMSYNC), dp(PROF_PIPE),
                dp(PROF_UPLOAD), dp(PROF_PROGRAM), dp(PROF_SLOTWAIT), (st_wait_ns - l_wait) / 1e6, dp(PROF_DRAW), dp(PROF_DESC),
                dp(PROF_CMDS), dp(PROF_TEXGET), (unsigned long long)(gone - l_gone),
                (now_ns + launch_offset_ns) / 1e9, (st_gpu_ns - l_gpu_t) / 1e6, (late_ns - l_late_ns) / 1e6, (long long)(late_n - l_late_n),
                dp(PROF_SUBMIT), dp(PROF_PRESENT), dp(PROF_QSUBMIT), dp(PROF_DISPATCH), (long long)(astc - l_astc),
                (unsigned long long)(made - l_made_t), (sc - l_sc) / 1048576.0, (unsigned long long)(vused >> 20),
                (long long)(again - l_again), (texels - l_texels) / 1e6, (st_gpu_up_ns - l_gpu_up) / 1e6, (st_gpu_gap_ns - l_gpu_gap) / 1e6,
                (st_lf_wait_ns.load(std::memory_order_relaxed) - l_lf_wait) / 1e6);
        l_gpu_t = st_gpu_ns, l_late_ns = late_ns, l_late_n = late_n, l_sc = sc, l_astc = astc, l_made_t = made; l_again = again, l_texels = texels;
        l_gpu_up = st_gpu_up_ns, l_gpu_gap = st_gpu_gap_ns, l_lf_wait = st_lf_wait_ns.load(std::memory_order_relaxed);
        l_gone = gone;
        if (frames % 60 == 0) fflush(trace);
        l_ps = ps, l_pw = pw, l_pwms = pwms, l_up = up, l_upb = upb, l_tr = tr, l_wait = st_wait_ns;
        for (int i = 0; i < PROF_COUNT; i++) l_prof[i] = prof_ns[i];
    }
    last_ns = now_ns;
    if (++frames % sl::kCheckEvery) return;
    uint64_t used = 0, allowed = 0;
    const bool known = vram_usage_now(&used, &allowed);
    static bool told_unknown = false;
    if (!known && !told_unknown) {
        told_unknown = true;
        logf("vk: status: the driver gives no video-memory budget (VK_EXT_memory_budget): only the game's own allocations are known");
    }
    char dlss[320] = "";
    const bool line = frames % sl::kEvery == 0;
    const int mode = line ? temporal_status(dlss, sizeof dlss) : temporal_mode();   // (temporal_status: since the last line, so only for one)
    static bool over = false;
    if (known && sl::crossed(over, used, allowed)) {
        if (over) perf_event(perf_report::kVramOverBudget);
        char w[200];
        sl::over_text(w, sizeof w, used, allowed, mode);
        logf("%s", w);
    }
    if (!line) return;
    char v[128];
    sl::vram_text(v, sizeof v, used, allowed, known);
    logf("vk: status: %d frames, the slowest %.1f ms; %s%s", sl::kEvery, slowest_ns / 1e6, v, dlss);
    slowest_ns = 0;
}

void frame_log_note() {
    {   // (RX_VK_FRAME_LOG=<file>: one CSV line a present: frame, seconds since the first, frame time in ms. Frame
        // pacing on the Steam Deck, where MangoHud's log stays empty under gamescope)
        static FILE* fl = getenv("RX_VK_FRAME_LOG") ? std::fopen(getenv("RX_VK_FRAME_LOG"), "w") : nullptr;
        static std::chrono::steady_clock::time_point first, prev;
        static uint64_t frames;
        // (HeyListen) and the QueryPerformanceCounter value of the present, PresentMon's TimeInQPC clock and HOS_LOG_QPC's:
        // a long frame then falls next to the log lines around it (0 where there is no such counter)
        if (fl) {
            const auto t = std::chrono::steady_clock::now();
            long long qpc = 0;
#ifdef _WIN32
            LARGE_INTEGER q;
            if (QueryPerformanceCounter(&q)) qpc = (long long)q.QuadPart;
#endif
            if (!frames) first = prev = t, std::fputs("frame,time_s,frametime_ms,qpc\n", fl);
            std::fprintf(fl, "%llu,%.4f,%.3f,%lld\n", (unsigned long long)frames, std::chrono::duration<double>(t - first).count(),
                         std::chrono::duration<double, std::milli>(t - prev).count(), qpc);
            prev = t;
            if (++frames % 60 == 0) std::fflush(fl);
        }
    }
}

/// (ARR1, 27 Nov) The present pace (present_pace_rule.h): at a frame rate limit each frame is handed over on an even line, one
/// period after the line's last point, the game's presenting thread waiting here when it is early, before the order lock and the
/// replay's drain (no lock held, nothing of the replay waits). The limit itself waits at the game's window acquire (host/nn_vi.c),
/// at the START of the game's frame: the present came one period after the one before plus the difference of the two frames'
/// work, and a mailbox swapchain (V-Sync off) showed that difference. In the owner's Kakariko (main PC, 60 limit) 12 % of the
/// frames were 20-33 ms, 70 % of them followed by one under 14 ms, with about 11 ms of work a frame: the hitch log named the
/// pacing sleep in 365 of 428 such frames. HL_PRESENT_PACE=0: off; 1: the hold; 2: the hold, and after the present the game's
/// next frame waits so that its work (the 4th longest of the last 64) ends HL_PRESENT_PACE_MARGIN_US (1500) before its point:
/// the input is read later, and the hold's delay is not added to its age. Not with frame generation (its own pacer, opts.pace),
/// a FIFO swapchain (V-Sync on: the display paces), Unlimited or Per frame. HL_PRESENT_PACE_EARLY_US (200): the hold ends that
/// much early, for the timer's wake-up. 3: the pacer thread (below). 4 (THE DEFAULT since 27 Nov 2026: on the main PC at a 60
/// limit 99 % of the presents within 0.75 ms of the period against 39-49 % without, the game's time step exactly the period, 8 ms
/// from ready to shown; smoother by the owner's eye): the pacer thread on the slot line, the pacing of
/// MacNativeGames' nvn_pace.h and of Rekarina written again here (present_pace_rule.h slot): the frame's slot is given when it is
/// handed over, a frame late by less than a period is shown at once and the line keeps its phase, the game's window acquire
/// waits on the same slots (HL_PRESENT_PACE_AHEAD=<1-3>, 1: the frames the game may run ahead of the display) and its time step
/// follows the frames as they are shown (host/nn_vi.c; HL_PRESENT_PACE_STEP=0: the step from the present calls' times as before)
namespace pace {
int mode() {
    static const int m = [] {
        const char* e = getenv("HL_PRESENT_PACE");
        return e && *e ? std::clamp(atoi(e), 0, 4) : 4;   // (the slot line by default since 27 Nov 2026; =0: off)
    }();
    return m;
}
int64_t env_us(const char* name, int otherwise) {
    const char* e = getenv(name);
    return (int64_t)(e && *e ? std::max(0, atoi(e)) : otherwise) * 1000;
}
present_pace_rule::Line line;
int64_t last_exit = 0, ring[64];
int ring_n = 0, ring_at = 0;
int64_t n = 0, holds = 0, hold_ns = 0, lates = 0, starts = 0, start_ns = 0, hist[8];
int64_t now_ns() {
    return (int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void sleep_until_ns(int64_t want) {
    const int64_t now = now_ns();
    if (want <= now) return;
#ifdef _WIN32
    static thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    LARGE_INTEGER d;
    d.QuadPart = -std::max<int64_t>(1, (want - now) / 100);
    if (timer && SetWaitableTimerEx(timer, &d, 0, nullptr, nullptr, nullptr, 0)) {
        WaitForSingleObject(timer, INFINITE);
        return;
    }
#endif
    std::this_thread::sleep_for(std::chrono::nanoseconds(want - now));
}
/// the period, 0 where the pace does not apply now
int64_t period_now() {
    if (!mode()) return 0;
    const int limit = menu_fps_limit();
    if (limit <= 0 || framegen_on()) return 0;
    if (dev.present_mode_name && dev.present_mode_name[0] == 'f') return 0;   // (FIFO: V-Sync on, the display paces)
    return 1000000000LL / limit;
}
}  // namespace pace
/// (present(), on the game's presenting thread, first) the hold
void present_pace_begin() {
    using namespace pace;
    const int64_t period = mode() >= 3 ? 0 : period_now();   // (modes 3 and 4: the pacer thread holds, not the game's)
    int64_t now = now_ns();
    if (last_exit && period) {   // (the frame's work since the last present: the game's, and the replays at its submits)
        ring[ring_at] = now - last_exit, ring_at = (ring_at + 1) % 64, ring_n = std::min(ring_n + 1, 64);
    }
    if (!period) {
        line = {}, last_exit = 0, ring_n = 0;
        return;
    }
    const present_pace_rule::Hold h = present_pace_rule::hold(line, now, period, env_us("HL_PRESENT_PACE_EARLY_US", 200));
    if (h.until) {
        sleep_until_ns(h.until);
        const int64_t held = now_ns() - now;
        holds++, hold_ns += held, hist[std::min<int64_t>(7, held / 1000000)]++;
        perf_parts::pace_us.fetch_add(held / 1000, std::memory_order_relaxed);   // (the hitch log's pace part)
    } else {
        hist[0]++;
    }
    if (h.late) lates++;
    if (++n % 1200 == 0) {
        int64_t c = 0, p90 = 0;
        for (int i = 0; i < 8; i++)
            if ((c += hist[i]) * 10 >= 9 * 1200 && !p90) p90 = i + 1;
        logf("vk: present pace (HL_PRESENT_PACE=%d): over 1200 presents %lld held, %.2f ms a present (p90 under %lld ms), %lld late; "
             "start waits %lld, %.2f ms a present", mode(), (long long)holds, hold_ns / 1e6 / 1200, (long long)p90, (long long)lates,
             (long long)starts, start_ns / 1e6 / 1200);
        holds = hold_ns = lates = starts = start_ns = 0;
        for (int64_t& v : hist) v = 0;
    }
}
/// (present(), last) form 2: the game's next frame starts later
void present_pace_end() {
    using namespace pace;
    const int64_t period = mode() >= 3 ? 0 : period_now();
    int64_t now = now_ns();
    if (period && mode() == 2 && ring_n >= 16) {
        const int64_t work = present_pace_rule::high_mark(ring, ring_n, 4);
        const int64_t w = present_pace_rule::start_wait(line, now, period, work, env_us("HL_PRESENT_PACE_MARGIN_US", 1500));
        if (w > 0) {
            sleep_until_ns(now + w);
            now = now_ns();
            starts++, start_ns += w;
        }
    }
    last_exit = period ? now : 0;
}

/// (HL_PRESENT_PACE=3) The pacer thread: do_present hands it the image to show and goes back to the game (the hand-over takes only
/// the pacer's own lock); the thread shows it at the line's next point (present_pace_rule.h). The game keeps its run-ahead (its
/// window textures, host/nn_vi.c): holding its own thread for the line (=1, =2) left it no room. Two frames wait here at most
/// (kQueueMost): a third hand-over waits for room, a period at most, so no frame is dropped and none is shown early; never two
/// presents closer than a period less 0.45 ms (not_before: the wake's allowance and the slew's step). The line moves earlier
/// slowly (slew) to keep the wait about the frames' own spread: one clock, the game's (its window acquire), the line following
/// its phase. The wake: the high-resolution timer to 1.5 ms before the point, then a spin to it (about 9 % of one core at 60 fps).
/// The present under dev.present_mu (on the presents' own queue when there is one, RX_VK_PRESENT_QUEUE), the swapchain checked:
/// one made again since is not shown into
namespace pace {
struct PJob {
    VkSwapchainKHR sc;
    uint32_t index;
    int64_t at, period;
    int64_t slot;   // (mode 4: when to show it, given at the hand-over; 0 in mode 3)
    bool late;      // (mode 4: handed over after its slot)
    bool pass;      // (mode 4, the line stopped: the game does not hold its limit, the frame goes out as it comes)
};
// (HL_PRESENT_PACE=4, the slot line: present_pace_rule.h slot / free_wait / Step) under t_mu: the line, the slots of the last
// hand-overs (the game's window acquire waits on them: pace_free_ns) and the game's time step (pace_step_ns)
present_pace_rule::Line s_line;
present_pace_rule::Step s_step;
present_pace_rule::Able s_able;   // (whether the line paces: not where the game cannot hold its limit)
int64_t s_slots[16], s_period = 0, s_kept = 0, s_restarts = 0, s_passed = 0, s_stops = 0;
uint64_t s_n = 0;
std::atomic<int> s_step_ns{0};
std::mutex t_mu;
std::condition_variable t_cv;
std::deque<PJob> t_q;
std::atomic<int> t_res{VK_SUCCESS};
bool t_started = false;
present_pace_rule::Line t_line;
int64_t t_last = 0;   // (the last present's time)
// (the periodic line's counts: the pacer thread's own, but t_full / t_blocked / t_block_ns, the hand-over's under t_mu)
int64_t t_n = 0, t_lates = 0, t_hold_sum = 0, t_hold_hist[81], t_wake_hist[101], t_wake_sum = 0, t_wake_max = 0, t_wakes = 0;
int64_t t_slewed = 0, t_shortest = INT64_MAX, t_full = 0, t_blocked = 0, t_block_ns = 0;
int64_t t_ring[64];
int t_ring_n = 0, t_ring_at = 0;
// (HANG3) where the pacer thread is, for the order thread's stall watch: 1 idle (waits for a frame), 2 sleeping or spinning to its slot,
// 3 waiting for dev.present_mu, 4 inside vkQueuePresentKHR (dev.present_mu held), and since when; and since when the hand-over (the
// order thread's present job) waits for room in the queue (0: not)
std::atomic<int> t_phase{0};
std::atomic<int64_t> t_phase_since{0}, t_push_wait_since{0};
void set_phase(int p) {
    t_phase_since.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    t_phase.store(p, std::memory_order_release);
}
/// the high-resolution timer to 1.5 ms before `want`, then a spin to it
void spin_until_ns(int64_t want) {
    if (want - now_ns() > 1500000) sleep_until_ns(want - 1500000);
    while (now_ns() < want) {
#ifdef _WIN32
        YieldProcessor();
#else
        std::this_thread::yield();
#endif
    }
}
/// a histogram's percentile: the upper edge of the bucket that reaches it
int64_t pct(const int64_t* h, int n, int64_t total, int per100, int64_t step_us) {
    int64_t c = 0;
    for (int i = 0; i < n; i++)
        if ((c += h[i]) * 100 >= per100 * std::max<int64_t>(1, total)) return (i + 1) * step_us;
    return n * step_us;
}
void thread_main() {
#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), L"hl present pacer");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#endif
    const int64_t early = env_us("HL_PRESENT_PACE_EARLY_US", 200);
    const int64_t target = env_us("HL_PRESENT_PACE_TARGET_US", 500);
    for (;;) {
        PJob j;
        {
            std::unique_lock lk(t_mu);
            set_phase(1);
            t_cv.wait(lk, [] { return !t_q.empty(); });
            j = t_q.front();
        }
        set_phase(2);
        // (mode 4: the slot was given at the hand-over and the wake is to the slot itself; mode 3: this thread's own line)
        present_pace_rule::Hold h;
        if (j.pass) h = {};   // (the line stopped: as it comes)
        else if (j.slot) h.until = j.late ? 0 : j.slot - early, h.late = j.late;
        else h = present_pace_rule::hold(t_line, j.at, j.period, early);
        // (mode 3: never closer than a period, less the wake's allowance and the slew's step: the line can come earlier, 0.25 ms a
        // frame. Mode 4 keeps the phase: the frame after a late one comes sooner than a period, by the lateness)
        const int64_t until = j.slot || j.pass ? h.until : std::max(h.until, present_pace_rule::not_before(t_last, j.period, early + 250000));
        if (until > now_ns()) spin_until_ns(until);
        if (h.late) t_lates++;
        VkResult r = VK_SUCCESS;
        int64_t shown = 0;
        set_phase(3);
        {
            std::lock_guard qk(dev.present_mu);
            set_phase(4);
            if (j.sc == dev.swapchain && dev.swapchain) {
                VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
                pi.waitSemaphoreCount = 1;
                pi.pWaitSemaphores = &dev.swap_rendered[j.index];
                pi.swapchainCount = 1;
                pi.pSwapchains = &j.sc;
                pi.pImageIndices = &j.index;
                shown = now_ns();
                if (dev.present_queue) {   // (the presents' own queue: its lock too; else the replay's queue, under dev.present_mu as here)
                    std::lock_guard pq(dev.present_queue_mu);
                    r = vkQueuePresentKHR(dev.present_queue, &pi);
                } else {
                    r = vkQueuePresentKHR(dev.queue, &pi);
                }
            }
        }
        if (shown) {
            if (until) {   // (the wake's precision: how far after its point the present went out)
                const int64_t err = std::max<int64_t>(0, shown - (until + early));
                t_wake_hist[std::min<int64_t>(100, err / 10000)]++, t_wake_sum += err, t_wake_max = std::max(t_wake_max, err), t_wakes++;
            }
            if (t_last) t_shortest = std::min(t_shortest, shown - t_last);
            t_last = shown;
            const int64_t held = std::max<int64_t>(0, shown - j.at);   // (ready to its present: the delay the pace adds)
            t_hold_sum += held, t_hold_hist[std::min<int64_t>(80, held / 250000)]++;
            // (the slew's signal: how early the frame came before its own point, 0 for a late one. Not the wait itself, which also
            // holds the present lock's wait and the wake's lateness: under load those kept the line moving earlier for nothing)
            const int64_t slack = h.until ? std::max<int64_t>(0, h.until + early - j.at) : 0;
            t_ring[t_ring_at] = slack, t_ring_at = (t_ring_at + 1) % 64, t_ring_n = std::min(t_ring_n + 1, 64);
            if (t_ring_n >= 16 && t_line.at) {   // (one clock: the line comes earlier while every recent frame came more than the target early)
                const int64_t d = present_pace_rule::slew(present_pace_rule::low_mark(t_ring, t_ring_n, 4), target, 250000);   // (0.25 ms a frame)
                t_line.at -= d, t_slewed += d;
            }
        }
        if (shown) frame_log_note();   // (RX_VK_FRAME_LOG: a frame not shown (its swapchain made again) is no line)
        if (shown) menu_note_paced_present();   // (the overlay's frame times and its lows: where the picture goes out)
        if (r != VK_SUCCESS) {
            int expected = VK_SUCCESS;
            t_res.compare_exchange_strong(expected, (int)r);
        }
        int64_t full = 0, blocked = 0, block_ns = 0, kept = 0, restarts = 0, passed = 0, stops = 0;
        {
            std::lock_guard lk(t_mu);
            t_q.pop_front();
            if (++t_n % 1200 == 0) {
                full = t_full, blocked = t_blocked, block_ns = t_block_ns, t_full = t_blocked = t_block_ns = 0;
                kept = s_kept, restarts = s_restarts, passed = s_passed, stops = s_stops, s_kept = s_restarts = s_passed = s_stops = 0;
            }
        }
        t_cv.notify_all();
        if (t_n % 1200 == 0) {
            logf("vk: present pacer (HL_PRESENT_PACE=%d) over 1200 presents: the wait from ready to present %.2f ms on average, p90 under "
                 "%.2f ms; %lld late (the frame after its point: the game too slow); %lld hand-overs found a frame waiting, %lld found "
                 "the queue full (%.1f ms waiting for room), 0 dropped; the wake after its point %.0f us on average, p99 under %lld us, "
                 "the longest %.0f us; the line moved earlier by %.1f ms; the shortest interval %.2f ms",
                 mode(), t_hold_sum / 1e6 / 1200, pct(t_hold_hist, 81, 1200, 90, 250) / 1000.0, (long long)t_lates, (long long)full,
                 (long long)blocked, block_ns / 1e6, t_wakes ? t_wake_sum / 1e3 / t_wakes : 0.0,
                 (long long)pct(t_wake_hist, 101, t_wakes, 99, 10), t_wake_max / 1e3, t_slewed / 1e6,
                 t_shortest == INT64_MAX ? 0.0 : t_shortest / 1e6);
            if (mode() == 4)
                logf("vk: present pacer's slot line: of the late frames %lld kept the line's phase (late by less than a period) and "
                     "%lld started it again; the game's time step follows the slots: %.3f ms now; %lld frames went out as they came "
                     "(the game under its limit: the line stopped %lld times)",
                     (long long)kept, (long long)restarts, s_step_ns.load(std::memory_order_relaxed) / 1e6, (long long)passed,
                     (long long)stops);
            t_lates = t_hold_sum = t_wake_sum = t_wake_max = t_wakes = t_slewed = 0, t_shortest = INT64_MAX;
            for (int64_t& v : t_hold_hist) v = 0;
            for (int64_t& v : t_wake_hist) v = 0;
        }
    }
}
}  // namespace pace
/// (do_present, mode 3) whether this present goes to the pacer thread now; once it does not, the thread is waited for to be empty
bool pace_thread_wanted() {
    using namespace pace;
    if (mode() < 3) return false;
    if (period_now()) {
        menu_pacer_presents(true);   // (the overlay's frame times: at this thread's presents, not at the hand-overs)
        return true;
    }
    std::unique_lock lk(t_mu);   // (the pace stops (a menu row, frame generation): what the thread holds goes out first, in order)
    t_cv.wait(lk, [] { return t_q.empty(); });
    menu_pacer_presents(false);
    t_line = {}, t_last = 0, t_ring_n = 0;
    s_line = {}, s_step = {}, s_able = {}, s_period = 0, s_n = 0, s_step_ns.store(0, std::memory_order_relaxed);   // (the host: its own pacing and step again)
    return false;
}
/// (do_present, mode 3) the image to the pacer thread; an earlier paced present's result back (VK_SUCCESS when none failed)
VkResult pace_thread_push(VkSwapchainKHR sc, uint32_t index) {
    using namespace pace;
    {
        std::unique_lock lk(t_mu);
        if (!t_started) t_started = true, std::thread(thread_main).detach();
        if (!t_q.empty()) t_full++;   // (a frame still waiting: the pacer holding long, saturation)
        if (present_pace_rule::must_wait_for_room((int)t_q.size())) {   // (the game two frames ahead: it waits for room, a period at most)
            const int64_t t0 = now_ns();
            t_push_wait_since.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
            t_cv.wait(lk, [] { return !present_pace_rule::must_wait_for_room((int)t_q.size()); });
            t_push_wait_since.store(0, std::memory_order_relaxed);
            t_blocked++, t_block_ns += now_ns() - t0;
        }
        const int64_t now = now_ns(), period = period_now();
        PJob j{sc, index, now, period, 0, false, false};
        if (mode() == 4 && period && !s_able.on) {   // (the line stopped: the game under its limit; as it comes, the host's own wait and step)
            j.pass = true, s_passed++;
            if (present_pace_rule::passed(s_able, now, period)) s_line = {}, s_step = {};   // (it holds the limit again: the line from the next frame)
        } else if (mode() == 4 && period) {   // (the slot line: the frame's slot now, at the hand-over)
            const present_pace_rule::Slot s = present_pace_rule::slot(s_line, now, period);
            j.slot = s.at, j.late = s.late;
            if (s.late) (s.restarted ? s_restarts : s_kept)++;
            s_slots[s_n++ & 15] = s.at, s_period = period;
            s_step_ns.store((int)std::min<int64_t>(present_pace_rule::step(s_step, s.at, 250000000), INT32_MAX), std::memory_order_relaxed);
            if (!present_pace_rule::paced(s_able, s.late)) {   // (a quarter of the last 32 late: stop)
                s_stops++, s_period = 0, s_n = 0;
                s_step_ns.store(0, std::memory_order_relaxed);
            }
        }
        t_q.push_back(j);
    }
    t_cv.notify_all();
    return (VkResult)t_res.exchange(VK_SUCCESS);
}
/// (mode 4, the host's window acquire: HL_OPT_PACE_FREE_NS) how long the game waits before its next frame: until one period
/// after the slot of the frame `back` hand-overs ago (the host's run-ahead + 1, HL_PRESENT_PACE_AHEAD; the window's textures at
/// most). -1: the slot line is not pacing (the host's own wait holds)
int pace_free_ns(int back) {
    using namespace pace;
    if (mode() != 4 || !period_now()) return -1;
    std::lock_guard lk(t_mu);
    if (!s_period) return -1;   // (no frame handed over on the line yet)
    const int64_t slot_back = s_n >= (uint64_t)back ? s_slots[(s_n - (uint64_t)back) & 15] : 0;
    return (int)std::min<int64_t>(present_pace_rule::free_wait(slot_back, now_ns(), s_period), 250000000);
}
/// (mode 4, the host's time step: HL_OPT_PACE_STEP_NS) the mean of the last intervals between the frames' show times, ns; 0: none
int pace_step_ns() {
    using namespace pace;
    return mode() == 4 ? s_step_ns.load(std::memory_order_relaxed) : 0;
}
/// (mode 3) before the swapchain is made again or the image acquired: nothing of the old one left in the pacer thread
void pace_thread_drain() {
    using namespace pace;
    if (mode() < 3) return;
    std::unique_lock lk(t_mu);
    t_cv.wait(lk, [] { return t_q.empty(); });
}

/// (HANG3) the pacer thread's state for the order thread's stall watch: its phase and how long, the frames waiting in its queue, and
/// whether a hand-over waits for room (HL_PRESENT_PACE=3, 4)
std::string pace_state_text() {
    using namespace pace;
    static const char* const kPhase[] = {"not started", "idle", "waiting for its slot", "waiting for the queue's lock (dev.present_mu)",
                                         "inside vkQueuePresentKHR (dev.present_mu held)"};
    const int ph = t_phase.load(std::memory_order_acquire);
    const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
    char b[300];
    size_t qn = 0;
    {
        std::unique_lock lk(t_mu, std::try_to_lock);
        qn = lk.owns_lock() ? t_q.size() : (size_t)-1;
    }
    const int64_t pw = t_push_wait_since.load(std::memory_order_relaxed);
    snprintf(b, sizeof b, "pacer mode %d: %s %.1f s, %lld frames queued, hand-over %s", mode(), kPhase[ph >= 0 && ph <= 4 ? ph : 0],
             ph ? (now - t_phase_since.load(std::memory_order_relaxed)) / 1e9 : 0.0, (long long)(qn == (size_t)-1 ? -1 : (long long)qn),
             pw ? "waiting for room" : "not waiting");
    return b;
}

uint64_t present_value = 0;   // (the present job's value, handed out as it came; 0: the next one)
struct PendingShot {
    bool on = false;
    uint64_t value = 0;
    int64_t presents = 0;
    std::shared_ptr<std::vector<uint8_t>> pixels;
};
std::shared_ptr<std::vector<uint8_t>> shot_pixels(uint64_t at_value, int64_t at_present) {
    wait_value(at_value);
    // The completed transfer may target non-coherent host memory.
    invalidate_mapped(shot_allocs[at_present & 1], (uint64_t)kShotW * kShotH * 4);
    const uint8_t* const sm = (const uint8_t*)shot_maps[at_present & 1];
    return std::make_shared<std::vector<uint8_t>>(sm, sm + (size_t)kShotW * kShotH * 4);
}
void do_present(const nvn_tex* t, const int crop[4]) {
    static PendingShot pending;
    // (hookshot) The storm hold's one tick a present (storm_hold.h), before this frame is drawn or shown: the present's
    // number is the game's frame clock (texture_frame_no, one a present), and noting it here keeps the jobs' quiet clock
    // running whether the frames are drawn or their draws are held out. present_held: the hold latches and it is the
    // presents that it withholds (the default; RX_VK_STORM_HOLD_PRESENT=0 holds the draws instead).
    const uint64_t storm_frame = texture_frame_no();
    jobs_frame_note(storm_frame);
    // (the draws and dispatches left out since the last present, the frame just drawn's: a hold ends on whole frames)
    static int64_t storm_skips_was = 0;
    int64_t storm_skips_now = 0, storm_w = 0;
    double storm_wms = 0;
    draw_stats3(&storm_skips_now, &storm_w, &storm_wms);
    const int64_t storm_skips = storm_skips_now - storm_skips_was;
    storm_skips_was = storm_skips_now;
    storm_hold_tick(jobs_pending(), (int64_t)jobs_last_push_age_frames(), storm_frame, storm_skips,
                    storm_hold_rules().live_frames > 0 ? jobs_pending_live(storm_hold_rules().live_frames) : -1);
    const bool present_held = storm_hold_presents_held();

    // (hookshot) NVIDIA Reflex (vk_reflex.cpp): this frame's simulation ended, its submission starts; on the way out (after the
    // present) the driver's sleep until the next frame should begin
    temporal_idle();   // (DLSS, FSR: their video memory let go once not used for a while)
    status_tick();   // (the status line, and the video-memory warning)
    reflex_present_begins();
    struct ReflexSleep { ~ReflexSleep() { reflex_sleep(); } } reflex_sleep_after;
    {   // (hookshot, RX_VK_PASS_TRACE_AT=<frames>: the passes of the frames around these frame numbers, for finding what a frame is made of)
        static std::atomic<int64_t> seen{0};
        static const int64_t at = getenv("RX_VK_PASS_TRACE_AT") ? atoll(getenv("RX_VK_PASS_TRACE_AT")) : 0;
        if (at && ++seen % at == 0) pass_traces_log(texture_frame_no() - 1, texture_frame_no());
    }
    static const char* shots = getenv("RX_VK_SHOTS");
    static const int shot_every = getenv("RX_VK_SHOT_EVERY") ? std::max(1, atoi(getenv("RX_VK_SHOT_EVERY"))) : 300;
    VkImage src = VK_NULL_HANDLE;
    VkImageView direct_view = VK_NULL_HANDLE;
    uint32_t sw = 0, sh = 0;
    bool shot = false, interpolated = false;
    VkImage made_src = VK_NULL_HANDLE;
    {
        ReplayLock lk;
        bench_frame(presents);
        SlowWatch slow("present");
        frame_submits.clear();
        PROF(PROF_PRESENT);
        const uint64_t value = present_value ? present_value : ++q_values;
        present_value = 0;
        rec_value_now = value;
        ub_first_of_recording = ub_end();
        Recording& r = begin_recording(value);
        rec_shared_note(kRsBeginSubmission);
        memory_begin_submission();
        Texture* tex = t ? texture_for_present(t) : nullptr;
        static int logged_p;
        if (logged_p++ < 4)
            logf("vk: present texture %#llx %ux%u format %#x: %s", (unsigned long long)(t ? t->gpu : 0),
                 t ? t->d.width : 0, t ? t->d.height : 0, t ? t->d.format : 0,
                 tex ? (tex->gpu_written ? "rendered" : "never rendered") : "no image");
        if (tex) src = tex->image, sw = tex->width, sh = tex->height;
        // (the Insert menu's HDR set to Native: the game, told its display is HDR10, presents PQ codes in RGB10A2 (vk
        // A2B10G10R10); that picture goes to the HDR10 swapchain as PQ, not through the SDR-to-HDR expansion. Told by the format
        // the game presents, the one its view is made in (direct_view below), not by the cached image's: images are shared by
        // format class (vk_texture.cpp format_class), and while RGBA8 and RGB10A2 shared one (#2038) the window's RGB10A2 picture
        // was a view of an RGBA8 image and took the SDR expansion, a flat, grey picture. The image's format is not asked as well:
        // an image first made as RGB10A2 under an RGBA8 picture would take an SDR picture for PQ)
        const VkFormat shown_format = t ? vk_format(t->d.format).format : VK_FORMAT_UNDEFINED;
        present_native_pq.store(tex && hdr_game_native() && shown_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                std::memory_order_relaxed);
        {   // (the presented picture's format, the game's and its image's, and the HDR path it takes, said when any of them
            // changes: what an HDR report needs)
            static int64_t said = -1;
            const int64_t now =
                tex ? ((int64_t)tex->format * 4096 + (int64_t)shown_format) * 8 + (dev.hdr ? 4 : 0) + opts.hdr : -2;
            if (now != said) {
                said = now;
                logf("vk: present: %ux%u, format %d (its image's %d); the Insert menu's HDR %d, HDR10 swapchain %s: %s",
                     tex ? tex->width : 0, tex ? tex->height : 0, (int)shown_format, tex ? (int)tex->format : 0, opts.hdr,
                     dev.hdr ? "yes" : "no",
                     !dev.hdr ? "SDR" : present_native_pq.load(std::memory_order_relaxed) ? "the game's PQ picture (Native)"
                                                                                        : "the SDR picture expanded to HDR10");
            }
        }
        if (tex && !dev.offscreen && (opts.upscale || opts.sharpness || dev.hdr)) {
            // Keep the sampled view with the same cached image as the direct present, before advancing its age.
            direct_view = texture_view(tex, t, nullptr, VK_IMAGE_VIEW_TYPE_2D, ViewUse::Sample);
            tex->last_frame = texture_frame_no();
            tex->last_value = std::max(tex->last_value, value);
        }
        // (frame interpolation: made frames and this one shown by the display thread, vk_framegen.cpp. Recorded
        // after the submit that signals the present's value, in a submit of its own: the game waits for that value
        // before it submits its next frame, and the interpolation's GPU work (~1 ms) held it back. The display
        // thread's present follows it on the one queue. RX_VK_SHOT_MADE shots need it in this recording.)
        static const bool fg_inline = getenv("RX_VK_SHOT_MADE") != nullptr;
        const bool fg_after = framegen_on() && tex && !fg_inline;
        interpolated = framegen_on() && tex && fg_inline &&
                       framegen_record(r.cmd, texture_view(tex, t, nullptr, VK_IMAGE_VIEW_TYPE_2D, ViewUse::Sample), sw,
                                       sh, crop, present_native_pq.load(std::memory_order_relaxed));
        texture_frame(completed());
        full_barrier(r.cmd);
        presents++;
        presents_now = presents;
        {   // (w1, white flashes under load) the smoothed interval of the presents, for readback_strict_slow
            const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
            const int64_t before = present_last_ns.exchange(now, std::memory_order_relaxed);
            if (before) {
                const double ms = (double)(now - before) / 1e6;
                present_ms_ema.store(present_ms_ema.load(std::memory_order_relaxed) * 0.9 + std::min(ms, 500.0) * 0.1,
                                     std::memory_order_relaxed);
            }
        }
        if (drawcap_on()) drawcap_frame_end((int64_t)presents);   // (WP3 step 1, RX_VK_DRAW_CAPTURE)
        occ_present(presents, occ_serial, completed());
        if (presents == 1) hang_watch_start();
        {   // (EvilBoyce, diagnostics) RX_VK_WATCH_CPU=<present>:<gpu address>[,...] (hex addresses): from that present on, the
            // CPU's writes to those 4 KB pages logged with the writer's stack (host page watch: 12 reports)
            static bool armed = false;
            static const char* e = getenv("RX_VK_WATCH_CPU");
            if (e && !armed && host->watch_guest_writes && presents >= atoll(e)) {
                armed = true;
                for (const char* q = strchr(e, ':'); q && *q;) {
                    char* end;
                    const uint64_t a = strtoull(q + 1, &end, 16);
                    if (end == q + 1) break;
                    if (const uint64_t g = host->gpu_guest(a)) host->watch_guest_writes(g & ~4095ull, 4096);
                    q = *end ? end : nullptr;
                }
            }
        }
        ts_anchor_ns = host->ticks() * 32;
        dump_present(presents);
        if (src && (dev.offscreen || shots) && offscreen_init()) {
            if (dev.offscreen) {
                image_barrier(r.cmd, off_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                blit_crop(r.cmd, src, sw, sh, crop, off_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          dev.swap_extent.width, dev.swap_extent.height);
            }
            // (RX_VK_SHOT_FROM / _TO: every present in that range too)
            static const int64_t shot_from = getenv("RX_VK_SHOT_FROM") ? atoll(getenv("RX_VK_SHOT_FROM")) : -1;
            static const int64_t shot_to = getenv("RX_VK_SHOT_TO") ? atoll(getenv("RX_VK_SHOT_TO")) : -1;
            shot = shots && (presents % shot_every == 0 || (presents >= shot_from && presents <= shot_to));
            // (RX_VK_SHOT_GO=<file>: every present while that file is there too, a test's run of frames)
            static const char* shot_go = getenv("RX_VK_SHOT_GO");
            if (shots && shot_go && !shot) {
                struct stat sb;
                shot = stat(shot_go, &sb) == 0;
            }
            // (the storm hold's present: this frame is drawn but not shown — present_image() shows nothing and the
            // compositor keeps the last picture — so it is not written as a shot. The shots stay what went to the screen,
            // and an acceptance counts only what a player saw)
            if (present_held) shot = false;
            // (RX_VK_SHOT_MENU=1, a debug aid: without a window the Insert menu is neither ticked nor drawn; this ticks it
            // at each present and draws it into the shots, for pictures of it from a headless run)
            static const bool shot_menu = getenv("RX_VK_SHOT_MENU") != nullptr;
            if (shot_menu && dev.offscreen) menu_tick();
            // (RX_VK_SHOT_MADE=1: the frame interpolation made before it too, written beside it as vk_N_made.png)
            static const bool shot_made = getenv("RX_VK_SHOT_MADE") != nullptr;
            uint32_t mw = 0, mh = 0;
            made_src = shot && shot_made && interpolated ? framegen_made_image(&mw, &mh) : VK_NULL_HANDLE;
            if (made_src && !made_shot_init()) made_src = VK_NULL_HANDLE;
            if (made_src) {
                image_barrier(r.cmd, made_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                blit_crop(r.cmd, made_src, mw, mh, nullptr, made_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kShotW, kShotH);
                image_barrier(r.cmd, made_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kShotW, kShotH, 1}};
                vkCmdCopyImageToBuffer(r.cmd, made_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, made_buf, 1, &c);
            }
            if (shot) {
                // A pending shot may be two (or more) presents old. Own its pixels before this slot is written again.
                if (pending.on && (pending.presents & 1) == (presents & 1) && !pending.pixels)
                    pending.pixels = shot_pixels(pending.value, pending.presents);
                image_barrier(r.cmd, shot_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                blit_crop(r.cmd, src, sw, sh, crop, shot_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kShotW, kShotH);
                if (shot_menu && dev.offscreen) menu_record_image(r.cmd, shot_image, shot_view, kShotW, kShotH);   // (headless: the menu over the shot)
                image_barrier(r.cmd, shot_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kShotW, kShotH, 1}};
                vkCmdCopyImageToBuffer(r.cmd, shot_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot_bufs[presents & 1], 1, &c);
            }
        }
        rec_shared_note(kRsEndSubmission);
        // (WBL1, RX_VK_WB_LAZY; ProjectReLink, pixl27) this frame's share of the write-backs that were put off: with this recording's
        // own (a thirtieth of the pages), or RX_VK_WB_LAZY_OWN=1: in a recording of its own after it, below
        const bool wb_flush = memory_wb_pending();
        if (wb_flush && !memory_wb_flush_own()) memory_wb_flush_queue();
        memory_end_submission(r.cmd);
        full_barrier(r.cmd);
        {   // (DECOUPLE3) its own value, never below a signal already sent: the recordings behind a present the order thread held
            // signal below it (timeline_order::signal_at). Were one above it, the timeline would go back (the load hang, 4.9)
            test_cap_present();   // (HANG2: RX_VK_TEST_CAP_SIGNAL counts this present)
            const bool rises = timeline_order::signal_moves(value, std::max(signaled, tl_signal_sent.load(std::memory_order_acquire))) && !test_cap_suppress();
            static int64_t back = 0;
            if (!rises && back++ < 8)
                logf("vk: a present's value %llu is not above the timeline's last signal %llu: not signalled", (unsigned long long)value,
                     (unsigned long long)signaled);
            submit_recording(r, rises);   // (nothing is stopped at a present: drain)
        }
        if (pushed.load() < value) pushed = value;
        done_max = std::max(done_max, value), signaled = std::max(signaled, value);
        if (wb_flush && memory_wb_flush_own()) {
            // (after the recording that signals the present's value, as the frame interpolation's below: the game waits for that value)
            Recording& w = begin_recording(value + 1);
            memory_begin_submission();
            memory_wb_flush_queue();
            memory_end_submission(w.cmd);
            full_barrier(w.cmd);
            submit_recording(w, false);
        }
        if (fg_after) {
            // (its slot is free again once the next submit's value is reached: that one comes after it)
            Recording& g = begin_recording(value + 1);
            interpolated = framegen_record(g.cmd, texture_view(tex, t, nullptr, VK_IMAGE_VIEW_TYPE_2D, ViewUse::Sample),
                                           sw, sh, crop, present_native_pq.load(std::memory_order_relaxed));
            submit_recording(g, false);
        }
        if (interpolated) framegen_queue(value, present_held);
        else menu_note_frame(true);   // (the FPS counter's, as frame generation's thread counts what it shows)
        // (and the built-in interpolation's and FSR 3.1's images, off for a while: after the queue, so a set this present recorded
        // is the display thread's to show and free before any drain waits for it; and counted as on, whatever the row says now)
        framegen_idle(interpolated);
        {   // (RX_VK_WAIT_GPU=<frames>: the replay no further ahead of the GPU than that)
            static uint64_t values[8];
            static const int ahead = [] {
                const char* e = getenv("RX_VK_WAIT_GPU");
                const long count = e ? std::strtol(e, nullptr, 10) : 0;
                constexpr long capacity = sizeof(values) / sizeof(values[0]);
                if (count > capacity) logf("vk: RX_VK_WAIT_GPU=%ld exceeds the ring capacity; using %ld", count, capacity);
                return (int)std::clamp<long>(count, 0, capacity);
            }();
            if (ahead > 0) {
                const uint64_t old = values[presents % ahead];
                values[presents % ahead] = value;
                if (old) wait_value(old);
            }
        }
        {   // (ported from hookshot 737a0975, bubblesnout) On an AMD integrated GPU each present waits for its own frame's GPU work: the
            // GPU reads guest memory where it is, and a Radeon 890M (ROG Xbox Ally X) ran far enough behind that the game had rewritten
            // its HUD's records before a pass read them: icons flashing mid-screen, the minimap drawn with another texture whenever the
            // camera moved, gone with the wait (48-56 fps there). RX_VK_WAIT_OWN=1 / 0 turns the wait on / off on any GPU; setting
            // RX_VK_WAIT_GPU (a ring of frames, above) leaves the default off
            // (v0.4.4: RX_VK_WAIT_OWN=3: the frame before's work, the frame's own when it uploaded
            // textures: the game one frame ahead as the console's two frames in flight, the GPU busy while it builds the next; =2 the
            // frame before's always; =1: the rule of v0.4.3, the frame's own; =0 off. wait_own.h)
            // (24 Nov: the default is 1 again. On a Ryzen 7 5700U's graphics 3, 2 and 0 flicker the HUD while the camera turns, 1 does not)
            static const int own = [] {
                const int m = wait_own::mode(getenv("RX_VK_WAIT_OWN"), getenv("RX_VK_WAIT_GPU") != nullptr,
                                             dev.props.vendorID == 0x1002 && dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
                                                 !lowend_mirror_not_wait());   // (LAPTOP1: the mirror in its place there)
                if (m && !getenv("RX_VK_WAIT_OWN"))
                    logf("vk: an AMD integrated GPU: each present waits for the GPU's work of its own frame (RX_VK_WAIT_OWN=2: of the frame before, =3: of the frame before, its own when textures were uploaded, =0: not)");
                else if (m)
                    logf("vk: RX_VK_WAIT_OWN=%d: each present waits for the GPU's work of %s", m, m == 1 ? "its own frame" : m == 2 ? "the frame before" : "the frame before (its own when textures were uploaded)");
                return m;
            }();
            static uint64_t own_prev = 0;
            static int64_t own_uploads = 0;
            if (own) {
                int64_t uploads = 0, astc = 0, bytes = 0;
                texture_stats(&uploads, &astc, &bytes);   // (mode 3: did this frame upload textures)
                const bool uploaded = uploads != own_uploads;
                own_uploads = uploads;
                const uint64_t t = wait_own::target(own, value, own_prev, uploaded);
                if (t) wait_value(t);
            }
        }
        if (presents % 300 == 0) pipeline_cache_save(false), shader_key_commit();
        {   // (RX_VK_DUMP_KEY: F9 dumps the next frame, 8 times at most)
            static const bool dump_key = getenv("RX_VK_DUMP_KEY") != nullptr;
            static bool was_down;
            static int key_left = 8;
            const bool down = dump_key && (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
            if (down && !was_down && key_left > 0) {
                key_left--;
                static const int n = getenv("RX_VK_DUMP_KEY_N") ? std::max(1, atoi(getenv("RX_VK_DUMP_KEY_N"))) : 1;
                logf("vk: F9 at present %lld: the next %d frame(s) are dumped", (long long)presents, n);
                dump_request(presents + 1, n);
            }
            was_down = down;
        }
        {   // (RX_VK_DUMP_FILE=<path>: that file appearing dumps the next frame, and is deleted: a test that steers the
            // game live (HOS_INPUT_LIVE) dumps where it stands)
            // (RX_VK_DUMP_MOD=<m>,<r>[,<n>]: the file arms the next n frames (default 2) whose present is r mod m
            // instead: a glitch that comes back every m frames, dumped in its own frame (the flash detector names it))
            static const char* dump_file = getenv("RX_VK_DUMP_FILE");
            static int mod_m = -1, mod_r = 0, mod_n = 2, mod_left = 0;
            if (mod_m < 0) {
                mod_m = 0;
                if (const char* e = getenv("RX_VK_DUMP_MOD")) sscanf(e, "%d,%d,%d", &mod_m, &mod_r, &mod_n);
            }
            if (dump_file && presents % 10 == 0 && GetFileAttributesA(dump_file) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileA(dump_file);
                if (mod_m > 0) {
                    mod_left = std::max(1, mod_n);
                    logf("vk: dump file at present %lld: the next %d frames at %d mod %d are dumped", (long long)presents,
                         mod_left, mod_r, mod_m);
                } else {
                    logf("vk: dump file at present %lld: the next frame is dumped", (long long)presents);
                    dump_request(presents + 1, 1);
                }
            }
            if (mod_left > 0 && (presents + 2) % mod_m == mod_r) {   // (armed at the present before the frame's own)
                mod_left--;
                dump_request(presents + 1, 1);
            }
        }
        // (a shot is read once the GPU reached its frame, at a later present, and written on a thread of its own:
        // waiting for the GPU and encoding the PNG there took the replay ~570 ms a shot, and frequent shots
        // halved the frame rate test runs measured. RX_VK_SHOT_MADE shots are taken at once, as before.)
        auto take = [&](uint64_t at_value, int64_t at_present) {
            auto px = pending.on && pending.presents == at_present && pending.pixels
                          ? std::move(pending.pixels) : shot_pixels(at_value, at_present);
            // (RX_VK_DUMP_BLACK=<n>: a shot with 12-90% pure black pixels in a lit picture, or a green cast over it,
            // dumps the next frame, n times at most: the glitches some scenes show now and then)
            static int black_left = getenv("RX_VK_DUMP_BLACK") ? atoi(getenv("RX_VK_DUMP_BLACK")) : 0;
            if (black_left > 0) {
                const uint8_t* q0 = px->data();
                uint64_t black = 0, white = 0, sum = 0, ch[3] = {};
                const uint64_t n = (uint64_t)kShotW * kShotH;
                for (uint64_t i = 0; i < n; i++) {
                    const uint8_t* q = q0 + i * 4;
                    black += q[0] < 3 && q[1] < 3 && q[2] < 3;
                    white += q[0] > 235 && q[1] > 235 && q[2] > 235;
                    sum += q[0] + q[1] + q[2];
                    ch[0] += q[0], ch[1] += q[1], ch[2] += q[2];
                }
                // (hookshot: a picture blown out to white, the HUD on it: written as white_<present>.png, 40 of them)
                static int white_left = 40;
                if (at_present > 600 && white * 100 > n * 40 && white_left > 0) {
                    white_left--;
                    logf("vk: present %lld: %.1f%% white pixels, mean %llu %llu %llu", (long long)at_present, 100.0 * white / n,
                         (unsigned long long)(ch[0] / n), (unsigned long long)(ch[1] / n), (unsigned long long)(ch[2] / n));
                    auto w0 = px;
                    const std::string name = std::string(shots) + "/white_" + std::to_string(at_present) + ".png";
                    std::thread([w0, name] { write_png(name.c_str(), w0->data(), kShotW, kShotH); }).detach();
                }
                const bool green = ch[1] * 10 > ch[0] * 12 && ch[1] * 10 > ch[2] * 14 && ch[1] / n > 120;
                if (at_present > 600 && ((black * 8 > n && black * 100 < n * 97 && sum / (n * 3) > 4) || green)) {
                    black_left--;
                    logf("vk: present %lld: %.1f%% black pixels, mean %llu %llu %llu: the next frame is dumped",
                         (long long)at_present, 100.0 * black / n, (unsigned long long)(ch[0] / n),
                         (unsigned long long)(ch[1] / n), (unsigned long long)(ch[2] / n));
                    dump_request(presents + 1);
                }
            }
            if (meter_trace_on()) {   // (FLASH1, HL_METER_TRACE=1 with RX_VK_SHOT_EVERY=1: every shown frame's mean luminance, 0-255)
                const uint8_t* q0 = px->data();
                uint64_t sum = 0, n = 0;
                for (uint32_t y = 0; y < kShotH; y += 2)
                    for (uint32_t x = 0; x < kShotW; x += 2, n++) {
                        const uint8_t* q = q0 + ((size_t)y * kShotW + x) * 4;
                        sum += 54u * q[0] + 183u * q[1] + 19u * q[2];
                    }
                logf("vk: mtrace luma p %lld f %lld: %.2f (now p %lld, held present %llu)", (long long)at_present, (long long)rb_frame_now(),
                     n ? sum / 256.0 / n : 0.0, (long long)presents_now, (unsigned long long)vk_timeline_held_present());
            }
            // (RX_VK_FLASH=1, with RX_VK_SHOT_EVERY=1: a frame that differs from both its neighbours in a part of the
            // picture where they agree is a one-frame flash: the three are written as flash_<present>_{a,b,c}.png and
            // the next frame is dumped (a few times). The other shots are written every 300th present only.)
            static const bool flash = getenv("RX_VK_FLASH") && atoi(getenv("RX_VK_FLASH")) != 0;
            if (flash) {
                constexpr uint32_t W = 64, H = 36;
                auto small = std::make_shared<std::vector<uint8_t>>(W * H * 3);
                for (uint32_t y = 0; y < H; y++) {
                    const uint32_t y0 = (uint64_t)y * kShotH / H;
                    const uint32_t y1 = std::max(y0 + 1, (uint32_t)((uint64_t)(y + 1) * kShotH / H));
                    for (uint32_t x = 0; x < W; x++) {
                        const uint32_t x0 = (uint64_t)x * kShotW / W;
                        const uint32_t x1 = std::max(x0 + 1, (uint32_t)((uint64_t)(x + 1) * kShotW / W));
                        for (int ch = 0; ch < 3; ch++) {
                            uint64_t sum = 0, samples = 0;
                            // Partition the full image and count the samples actually visited. A partial
                            // stride must not brighten the cell or wrap its mean back through uint8.
                            for (uint32_t yy = y0; yy < y1; yy += 4)
                                for (uint32_t xx = x0; xx < x1; xx += 4) {
                                    sum += (*px)[((size_t)yy * kShotW + xx) * 4 + ch];
                                    samples++;
                                }
                            (*small)[(y * W + x) * 3 + ch] = (uint8_t)(sum / samples);
                        }
                    }
                }
                static std::shared_ptr<std::vector<uint8_t>> sa, sb, pa, pb;
                static int64_t present_b = -1;
                static int flashes_left = 400, dumps_left = getenv("RX_VK_FLASH_DUMPS") ? atoi(getenv("RX_VK_FLASH_DUMPS")) : 6;
                if (sa && sb && present_b == at_present - 1) {
                    // (RX_VK_FLASH_DIFF, RX_VK_FLASH_CELLS: a subtler flash; logged with how many cells went up, and where)
                    static const int fl_diff = getenv("RX_VK_FLASH_DIFF") ? atoi(getenv("RX_VK_FLASH_DIFF")) : 48;
                    static const int fl_cells = getenv("RX_VK_FLASH_CELLS") ? atoi(getenv("RX_VK_FLASH_CELLS")) : 40;
                    int hits = 0, up = 0, minx = W, maxx = -1, miny = H, maxy = -1, peak = 0;
                    uint64_t tab = 0, tac = 0;   // (camera motion: a and c differ as much as either from b; a flash: a ~ c)
                    for (uint32_t i = 0; i < W * H * 3; i++)
                        tab += std::abs((*sa)[i] - (*sb)[i]), tac += std::abs((*sa)[i] - (*small)[i]);
                    for (uint32_t i = 0; i < W * H; i++) {
                        int dab = 0, dbc = 0, dac = 0;
                        for (int ch = 0; ch < 3; ch++) {
                            dab = std::max(dab, std::abs((*sa)[i * 3 + ch] - (*sb)[i * 3 + ch]));
                            dbc = std::max(dbc, std::abs((*sb)[i * 3 + ch] - (*small)[i * 3 + ch]));
                            dac = std::max(dac, std::abs((*sa)[i * 3 + ch] - (*small)[i * 3 + ch]));
                        }
                        if (dab > fl_diff && dbc > fl_diff && dac < fl_diff / 3) {
                            hits++;
                            up += (*sb)[i * 3 + 1] > (*sa)[i * 3 + 1];
                            peak = std::max(peak, dab);
                            const int cx = (int)(i % W), cy = (int)(i / W);
                            minx = std::min(minx, cx), maxx = std::max(maxx, cx);
                            miny = std::min(miny, cy), maxy = std::max(maxy, cy);
                        }
                    }
                    // (RX_VK_FLASH_REGION=<level>: also while the picture moves, when the cells' test cannot hold: a 16x9 block of
                    // the picture whose mean brightness jumps by the level and comes back the next frame)
                    static const int fl_region = getenv("RX_VK_FLASH_REGION") ? atoi(getenv("RX_VK_FLASH_REGION")) : 0;
                    int region_hits = 0, region_peak = 0, region_at = -1;
                    if (fl_region)
                        for (uint32_t ry = 0; ry < 9; ry++)
                            for (uint32_t rx = 0; rx < 16; rx++) {
                                int m[3] = {0, 0, 0};
                                for (uint32_t y = ry * 4; y < ry * 4 + 4; y++)
                                    for (uint32_t x = rx * 4; x < rx * 4 + 4; x++) {
                                        const size_t o = (y * W + x) * 3 + 1;
                                        m[0] += (*sa)[o], m[1] += (*sb)[o], m[2] += (*small)[o];
                                    }
                                const int ab = (m[1] - m[0]) / 16, cb = (m[1] - m[2]) / 16, ac = std::abs(m[0] - m[2]) / 16;
                                if (((ab > fl_region && cb > fl_region) || (ab < -fl_region && cb < -fl_region)) &&
                                    ac * 2 < std::min(std::abs(ab), std::abs(cb))) {
                                    region_hits++;
                                    if (std::abs(ab) > std::abs(region_peak)) region_peak = ab, region_at = (int)(ry * 16 + rx);
                                }
                            }
                    if (region_hits && flashes_left > 0)
                        logf("vk: region flash at present %lld: %d regions, peak %+d at region %d,%d", (long long)present_b, region_hits,
                             region_peak, region_at % 16, region_at / 16);
                    if (((hits >= fl_cells && tac * 2 < tab) || region_hits) && flashes_left > 0) {
                        flashes_left--;
                        logf("vk: flash at present %lld: %d of %u cells differ from both neighbours, %d brighter, peak %d, "
                             "cells %d,%d-%d,%d (now present %lld, texture frame %llu)", (long long)present_b, hits, W * H, up,
                             peak, minx, miny, maxx, maxy, (long long)presents, (unsigned long long)texture_frame_no());
                        const std::string base = std::string(shots) + "/flash_" + std::to_string(present_b);
                        auto a0 = pa, b0 = pb, c0 = px;
                        std::thread([a0, b0, c0, base] {
                            write_png((base + "_a.png").c_str(), a0->data(), kShotW, kShotH);
                            write_png((base + "_b.png").c_str(), b0->data(), kShotW, kShotH);
                            write_png((base + "_c.png").c_str(), c0->data(), kShotW, kShotH);
                        }).detach();
                        if (dumps_left > 0) dumps_left--, dump_request(presents + 1);
                        static int records_left = 12;   // (RX_VK_FLASH_RECORD: the draws around it)
                        const uint64_t tf = (uint64_t)(present_b + (int64_t)texture_frame_no() - presents);
                        probe_log(tf);
                        if (records_left > 0) records_left--, draw_records_log(tf - 1, tf + 1), pass_traces_log(tf - 1, tf + 1);
                    }
                }
                sa = sb, pa = pb, sb = small, pb = px, present_b = at_present;
                if (at_present % 300) return;
            }
            std::string path = std::string(shots) + "/vk_" + std::to_string(1000000 + at_present).substr(1) + ".png";
            std::thread([px, path, at_present] {
                if (write_png(path.c_str(), px->data(), kShotW, kShotH))
                    logf("vk: present %lld written to %s", (long long)at_present, path.c_str());
            }).detach();
        };
        if (pending.on && (shot || completed() >= pending.value)) take(pending.value, pending.presents), pending.on = false;
        if (shot && made_src && made_map) {
            take(value, presents);
            invalidate_mapped(made_buf_alloc, (uint64_t)kShotW * kShotH * 4);
            char path[1024];
            snprintf(path, sizeof path, "%s/vk_%06lld_made.png", shots, (long long)presents);
            write_png(path, (const uint8_t*)made_map, kShotW, kShotH);
        } else if (shot) {
            pending = {true, value, presents, {}};
        }
        log_frame_stats();
    }
    if (dev.offscreen || interpolated) return;
    present_image(src, sw, sh, crop, direct_view, present_native_pq.load(std::memory_order_relaxed));
}

} // namespace

// (hookshot) The storm hold (storm_hold.h): one latch, ticked once a present here — the present path is where the
// game's frame clock is, and where its queue's quiet is measured (jobs_frame_note, jobs_last_push_age_frames) — and read
// by the draw path (vk_draw.cpp, draws held) and present_image() (presents held). One atomic mirror for the readers on
// the replay, the present and the display threads.
namespace {

StormHold storm_hold_state;
std::atomic<bool> storm_held{false};

} // namespace

const StormHoldRules& storm_hold_rules() {
    static const StormHoldRules rules = [] {
        StormHoldRules r;
        if (const char* e = getenv("RX_VK_STORM_HOLD")) r.deep = atoi(e);
        if (const char* e = getenv("RX_VK_STORM_MIN_FRAMES")) r.min_frames = atoll(e);
        if (const char* e = getenv("RX_VK_STORM_QUIET_FRAMES")) r.quiet_frames = atoll(e);
        if (const char* e = getenv("RX_VK_STORM_OFF_DEPTH")) r.off_depth = std::max<int64_t>(1, atoll(e));
        if (const char* e = getenv("RX_VK_STORM_WHOLE")) r.whole_frames = atoi(e) != 0;
        if (const char* e = getenv("RX_VK_STORM_SETTLE")) r.settle = std::max<int64_t>(1, atoll(e));
        if (const char* e = getenv("RX_VK_STORM_LIVE")) r.live_frames = std::max<int64_t>(0, atoll(e));
        if (const char* e = getenv("RX_VK_STORM_LIVE_DEPTH")) r.live_off_depth = std::max<int64_t>(1, atoll(e));
        r.hold_present = !getenv("RX_VK_STORM_HOLD_PRESENT") || atoi(getenv("RX_VK_STORM_HOLD_PRESENT")) != 0;
        return r;
    }();
    return rules;
}

bool storm_hold_on() {
    return storm_held.load(std::memory_order_relaxed);
}

bool storm_hold_draws_held() {
    return storm_hold_on() && !storm_hold_rules().hold_present;
}

bool storm_hold_presents_held() {
    return storm_hold_on() && storm_hold_rules().hold_present;
}

StormHoldEvent storm_hold_tick(int64_t pending, int64_t push_age, uint64_t frame, int64_t skips, int64_t live) {
    const StormHoldRules& r = storm_hold_rules();
    static std::chrono::steady_clock::time_point engaged_at;
    const StormHoldEvent ev = storm_hold_state.tick(r, pending, push_age, frame, skips, live);
    storm_held.store(storm_hold_state.on, std::memory_order_relaxed);
    if (ev == StormHoldEvent::Engaged) jobs_set_boost(true);
    else if (ev == StormHoldEvent::Released) jobs_set_boost(false);
    if (ev == StormHoldEvent::Engaged) {
        engaged_at = std::chrono::steady_clock::now();
        logf("vk: a translation storm: %d jobs queued, the %s held until it drains (from present %llu)",
             (int)pending, r.hold_present ? "presents" : "frame's draws", (unsigned long long)frame);
    } else if (ev == StormHoldEvent::Released) {
        const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - engaged_at).count();
        logf("vk: the storm drained: held %.1f s, %lld presents, %d jobs left (%d asked for lately), none pushed for %lld presents",
             sec, (long long)(frame - storm_hold_state.since_frame), (int)pending, (int)live, (long long)push_age);
    }
    // (hookshot, a test) RX_VK_STORM_TRACE=1: while held, the queue's depth and its quiet clock every 2 s, to see the
    // band the churn rides and what the release waited out. Tick-driven, so the present hold traces as the draw hold does
    static const bool trace = getenv("RX_VK_STORM_TRACE") && atoi(getenv("RX_VK_STORM_TRACE")) != 0;
    if (trace && storm_hold_state.on) {
        static std::chrono::steady_clock::time_point last;
        const auto now = std::chrono::steady_clock::now();
        if (ev == StormHoldEvent::Engaged || now - last >= std::chrono::seconds(2)) {
            last = now;
            logf("vk: storm trace: %d jobs queued (%d asked for lately), quiet for %lld presents, held %lld presents", (int)pending,
                 (int)live, (long long)push_age, (long long)(frame - storm_hold_state.since_frame));
        }
    }
    return ev;
}

// (hookshot) RX_VK_FRAMELOG=<file>: every frame shown, the game's and the made ones, as they go to the screen, 320x180, while
// <file>.go exists (scripts/framelog.py finds the flashes). Taken at the last step and written on a thread of its own, so
// that the game keeps its speed: a shot of every frame at 1280x720 held it at 30 fps, where the flashes may not show.
// A record: u64 time (ns), u32 sequence, u32 kind (0 the game's, 1 made), 320x180 RGBA.
void exposure_log_dump(const char* why);   // (vk_draw.cpp)
void probe_dump_all(const char* why);
bool probe_serial();
namespace {
constexpr uint32_t kLogW = 320, kLogH = 180;
const char* framelog_path() {
    static const char* p = getenv("RX_VK_FRAMELOG");
    return p;
}
struct LogSlot {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    bool used = false;
    int64_t at = 0;
    uint32_t seq = 0, kind = 0;
};
LogSlot log_slots[3];
VkImage log_image = VK_NULL_HANDLE;
VmaAllocation log_image_alloc = nullptr;
std::mutex log_mu;
std::condition_variable log_cv;
std::deque<std::vector<uint8_t>> log_queue;
std::atomic<int> log_state{0};   // 0: not tried; 1: complete sink; -1: disabled after a failure
void framelog_resources_drop() {
    for (LogSlot& l : log_slots) {
        if (l.buf) destroy_buffer(l.buf, l.alloc);
        l = LogSlot{};
    }
    if (log_image) destroy_image(log_image, log_image_alloc);
    log_image = VK_NULL_HANDLE;
    log_image_alloc = nullptr;
}
void framelog_write(FILE* f) {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk frame log");
    for (;;) {
        std::vector<uint8_t> rec;
        {
            std::unique_lock lk(log_mu);
            log_cv.wait(lk, [] { return !log_queue.empty(); });
            rec = std::move(log_queue.front());
            log_queue.pop_front();
        }
        const size_t written = fwrite(rec.data(), 1, rec.size(), f);
        if (written != rec.size() || fflush(f) != 0) {
            {
                std::lock_guard lk(log_mu);
                log_state.store(-1, std::memory_order_release);
                log_queue.clear();   // (no worker remains to consume these; don't retain the queued CPU pictures)
            }
            logf("vk: frame log stopped: %s failed (wrote %zu of %zu bytes)", written == rec.size() ? "flush" : "write",
                 written, rec.size());
            fclose(f);
            return;
        }
    }
}
void framelog_enqueue(std::vector<uint8_t> rec) {
    std::lock_guard lk(log_mu);
    if (log_state.load(std::memory_order_acquire) > 0 && log_queue.size() < 512) {
        log_queue.push_back(std::move(rec));
        log_cv.notify_one();
    }
}
bool framelog_ready() {
    const int state = log_state.load(std::memory_order_acquire);
    if (state) return state > 0;
    log_state.store(-1, std::memory_order_release);
    if (!framelog_path()) return false;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {kLogW, kLogH, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!create_image(ci, log_image, log_image_alloc)) {
        framelog_resources_drop();
        logf("vk: frame log disabled: the readback image could not be made");
        return false;
    }
    for (LogSlot& l : log_slots) {
        if (!create_buffer_cached((uint64_t)kLogW * kLogH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, l.buf, l.alloc, &l.map) || !l.map) {
            framelog_resources_drop();
            logf("vk: frame log disabled: the complete mapped readback set could not be made");
            return false;
        }
    }
    FILE* f = fopen(framelog_path(), "wb");
    if (!f) {
        framelog_resources_drop();
        logf("vk: frame log disabled: cannot open %s", framelog_path());
        return false;
    }
    // Other presenters are serialized by present_image_mu. Publish before the worker can report a failure.
    log_state.store(1, std::memory_order_release);
    try {
        std::thread([f] { framelog_write(f); }).detach();
    } catch (const std::exception& e) {
        log_state.store(-1, std::memory_order_release);
        fclose(f);
        framelog_resources_drop();
        logf("vk: frame log disabled: writer thread could not start (%s)", e.what());
        return false;
    }
    logf("vk: the frame log writes every frame shown to %s", framelog_path());
    return true;
}
bool framelog_on() {
    static bool on = false;
    static int64_t next = 0;
    if (!framelog_path()) return false;
    const int64_t now = prof_now();
    if (now >= next) {
        next = now + 250000000;
        const std::string go = std::string(framelog_path()) + ".go";
        on = GetFileAttributesA(go.c_str()) != INVALID_FILE_ATTRIBUTES;
    }
    return on && framelog_ready();
}
void framelog_collect(int slot) {
    LogSlot& l = log_slots[slot];
    if (!l.used) return;
    l.used = false;
    // present_image waited for this slot's fence; expose its GPU writes before the CPU copy.
    invalidate_mapped(l.alloc, (uint64_t)kLogW * kLogH * 4);
    std::vector<uint8_t> rec(16 + (size_t)kLogW * kLogH * 4);
    std::memcpy(rec.data(), &l.at, 8);
    std::memcpy(rec.data() + 8, &l.seq, 4);
    std::memcpy(rec.data() + 12, &l.kind, 4);
    std::memcpy(rec.data() + 16, l.map, (size_t)kLogW * kLogH * 4);
    {   // (a picture blown out to white: what the exposure was)
        const uint8_t* q = rec.data() + 16;
        uint64_t sum = 0;
        const size_t n = (size_t)kLogW * kLogH;
        for (size_t i = 0; i < n; i += 7) sum += q[i * 4 + 1];
        const uint64_t mean = sum / (n / 7 + 1);
        static uint64_t last_mean;
        if (mean > 225 && last_mean < 215 && l.kind == 0) {
            logf("vk: white frame: frame log sequence %u, present %lld, brightness %llu after %llu", l.seq, (long long)presents,
                 (unsigned long long)mean, (unsigned long long)last_mean);
            char line[700];
            int n2 = snprintf(line, sizeof line, "vk: white detail: textures made by present (now %lld):", (long long)made_ring_present);
            for (int k = 30; k >= 0 && n2 < 660; k--) {
                const int64_t at = made_ring_present - k;
                const uint64_t a = made_ring[(at - 1) & 31], b = made_ring[at & 31];
                if (b > a) n2 += snprintf(line + n2, sizeof line - n2, " -%d:%llu", k, (unsigned long long)(b - a));
            }
            logf("%s", line);
            exposure_log_dump("white frame");
            probe_dump_all("white frame");
        }
        if (l.kind == 0 && mean * 2 < last_mean && last_mean > 40) {   // (a picture gone dark for a frame, the HUD on it)
            static int dark_left = 6;
            if (dark_left > 0) {
                dark_left--;
                logf("vk: dark frame: frame log sequence %u, present %lld, brightness %llu after %llu", l.seq, (long long)presents,
                     (unsigned long long)mean, (unsigned long long)last_mean);
                char name[32];
                snprintf(name, sizeof name, "cond_%d.txt", dark_left);
                if (FILE* o = fopen(name, "w")) {
                    for (uint32_t i = 0; i < (1 << 15); i++) {
                        const CondNote& c = cond_ring[(cond_ring_at + i) % (1 << 15)];
                        if (c.addr)
                            fprintf(o, "%lld %#llx %d %llu %llu %d%c", (long long)c.present, (unsigned long long)c.addr, c.mode,
                                    (unsigned long long)c.x, (unsigned long long)c.y, c.on ? 1 : 0, 10);
                    }
                    fclose(o);
                }
                exposure_log_dump("dark frame");
                probe_dump_all("dark frame");
                pass_traces_log(texture_frame_no() - 7, texture_frame_no());
            }
        }
        if (l.kind == 0) last_mean = mean;
    }
    static const bool drop = getenv("RX_VK_FRAMELOG_DROP") != nullptr;
    if (drop) return;
    framelog_enqueue(std::move(rec));
}
} // namespace
std::atomic<uint32_t> present_kind{0};   // (vk_framegen.cpp: 1 while a made frame goes out)

// (hookshot) One thread in here at a time; the queue's own lock (dev.present_mu, the replay's submits take it too) is held only
// for the submit and the present. Held over vkAcquireNextImageKHR and the fence, it stopped the replay's submits for as long as
// the swapchain had no image free, twice a frame with frame interpolation.
std::mutex present_image_mu;
// ---- RX_VK_SHOT_FINAL=<folder> (a test aid, beside RX_VK_SHOTS, which does not show the Insert menu): the window's own picture, the menu and the
// overlays on it, as the swapchain image holds it just before the present. A picture is made when the file <folder>/go.txt exists (looked for
// every 4th present): the file's first word names the picture (letters, digits, - and _), the file is removed, <folder>/<name>.png is written once
// the frame's GPU work is done (the presenting thread waits for it: a test aid, a few ms). SDR swapchains of 8 bits only (HDR10: said, not written)
namespace final_shot {
struct State {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    uint64_t bytes = 0;
    bool armed = false, bgra = false;
    uint32_t w = 0, h = 0;
    std::string path;
};
State st;
bool record(VkCommandBuffer cmd, VkImage image, uint32_t w, uint32_t h) {
    static const char* dir = getenv("RX_VK_SHOT_FINAL");
    if (!dir || !*dir || !w || !h) return false;
    static uint64_t seen = 0;
    if (++seen % 4) return false;
    const std::string request = std::string(dir) + "/go.txt";
    FILE* f = fopen(request.c_str(), "rb");
    if (!f) return false;
    char label[80] = {};
    const size_t got = fread(label, 1, sizeof label - 1, f);
    fclose(f);
    remove(request.c_str());
    std::string name;
    for (size_t i = 0; i < got && ((label[i] >= 'a' && label[i] <= 'z') || (label[i] >= 'A' && label[i] <= 'Z') || (label[i] >= '0' && label[i] <= '9') || label[i] == '-' || label[i] == '_'); i++) name += label[i];
    if (name.empty()) name = "shot";
    const VkFormat fmt = dev.swap_format;
    const bool bgra = fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (!bgra && fmt != VK_FORMAT_R8G8B8A8_UNORM && fmt != VK_FORMAT_R8G8B8A8_SRGB) {
        logf("vk: RX_VK_SHOT_FINAL: the window's images are format %d: not written", (int)fmt);
        return false;
    }
    const uint64_t bytes = (uint64_t)w * h * 4;
    if (st.bytes != bytes) {
        if (st.buf) destroy_buffer(st.buf, st.alloc);
        st = State();
        if (!create_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, st.buf, st.alloc, &st.map)) return st = State(), false;
        st.bytes = bytes;
    }
    image_barrier(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, st.buf, 1, &c);
    image_barrier(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    st.armed = true, st.bgra = bgra, st.w = w, st.h = h, st.path = std::string(dir) + "/" + name + ".png";
    return true;
}
/// After the submit: the copy is done when the frame's fence is; the picture goes to its file
void write(VkFence fence) {
    if (!st.armed) return;
    st.armed = false;
    if (vkWaitForFences(dev.device, 1, &fence, VK_TRUE, 5000000000ull) != VK_SUCCESS) return;
    invalidate_mapped(st.alloc, st.bytes);
    std::vector<uint8_t> px((size_t)st.bytes);
    memcpy(px.data(), st.map, px.size());
    for (size_t i = 0; i < px.size(); i += 4) {
        if (st.bgra) std::swap(px[i], px[i + 2]);
        px[i + 3] = 255;
    }
    if (write_png(st.path.c_str(), px.data(), st.w, st.h)) logf("vk: RX_VK_SHOT_FINAL: wrote %s", st.path.c_str());
}
}  // namespace final_shot

void present_image(VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImageView view, bool pq) {
    std::lock_guard lk(present_image_mu);
    static int hdr_was = -1;   // (the Insert menu's HDR, on or off, as the swapchain was made for it; -1: not yet looked at)
    // (only on or off is the swapchain's format: Expanded to Native keeps it, and the picture does not go
    // through a new swapchain for it)
    const bool hdr_changed = hdr_was >= 0 && hdr_was != (opts.hdr != 0);
    if (hdr_was < 0) hdr_was = opts.hdr != 0;
    static int present_was = -1;   // (the V-Sync, V-Sync mode and VRR rows as the swapchain was made for them: present_choice_key)
    const int present_now = present_choice_key();
    const bool present_changed = present_was >= 0 && present_was != present_now;
    if (present_was < 0) present_was = present_now;
    const uint64_t want = dev.swap_resize.exchange(0, std::memory_order_acquire);
    if (want || !dev.swapchain || reflex_swapchain_stale() || hdr_changed || present_changed) {   // (resized, gone, Reflex, HDR, V-Sync or VRR changed)
        std::lock_guard qk(dev.present_mu);
        const uint32_t width = want ? (uint32_t)(want >> 32) : dev.swap_extent.width;
        const uint32_t height = want ? (uint32_t)want : dev.swap_extent.height;
        if (!create_swapchain(width, height)) {
            static int64_t failed;   // (HeyListen: a frame not shown for want of a swapchain, said as the acquire's are)
            if (++failed <= 4 || failed % 600 == 0)
                logf("vk: a frame not shown: no swapchain of %ux%u (%lld frames so far)", width, height, (long long)failed);
            // Retry without replacing a newer resize published while recreation was in progress.
            uint64_t empty = 0;
            dev.swap_resize.compare_exchange_strong(empty, ((uint64_t)width << 32) | height,
                                                   std::memory_order_release, std::memory_order_relaxed);
            return;   // (the old swapchain may already be retired; do not acquire or reset a frame fence)
        }
        hdr_was = opts.hdr != 0;
        present_was = present_now;
    }
    if (src) {   // (the Window scaling filter's row: whether the window is the picture's size. Only the game's frames and the
                 // made ones: the start-up screen (no src) is drawn at the window's own size, which made the row read "Not
                 // needed" while the game's output was another size; until the first frame the size is not known: needed)
        const bool cropped = crop && crop[2] > 0 && crop[3] > 0;
        menu_note_present_sizes(cropped ? (uint32_t)crop[2] : sw, cropped ? (uint32_t)crop[3] : sh, dev.swap_extent.width,
                                dev.swap_extent.height);
    }
    menu_tick();
    // (hookshot, the storm hold's present: RX_VK_STORM_HOLD_PRESENT, on by default; storm_hold.h, ticked in do_present) A
    // cold area's arrival is still translating: this frame was drawn, its submits and its frame log all ran, but its
    // picture is one of the churn's — so the swapchain is not touched, and the last image the compositor was given keeps
    // the screen. Nothing is acquired, so no image's semaphore (f.acquired) or fence (f.acq) is waited for, reset or left
    // in flight; the frame slots' fences stay signalled, as the last present left them, so the first present past the
    // release waits on f.done exactly as any present does and acquires whichever image the swapchain offers next. Frame
    // pacing is not this blit's: the game's own frame clock and the present queue's presents_ahead set it, and presents and
    // texture_frame_no (the hold's clock, the frame log, the shots' numbering) ran in do_present before this. A resize or
    // HDR change above still made the swapchain again, so the window can be resized while the picture is held.
    if (storm_hold_presents_held()) return;
    Frame& f = frames[frame_index];
    const int log_slot = frame_index;
    frame_index = (frame_index + 1) % 3;
    {   // (the previous present's blit, waited for: the swapchain's block, the summary's present cause)
        perf_parts::Scope perf_wait(perf_parts::t_present);
        vkWaitForFences(dev.device, 1, &f.done, VK_TRUE, UINT64_MAX);
    }
    framelog_collect(log_slot);
    uint32_t index = 0;
#ifdef _WIN32
    const uint64_t acquire_timeout = UINT64_MAX;
#else
    // (linux: a Wayland compositor gives no image back while the window cannot be seen: its screen asleep, another workspace. A wait
    // without end there held the presentation thread, and with it the game, until the screen came back. 100 ms, then the window is
    // taken as not shown: frames are not waited for and not shown, and the game goes on at its speed, as on Windows, until an image
    // comes back)
    static bool unseen = false;
    const uint64_t acquire_timeout = unseen ? 0 : 100000000ull;
#endif
    const bool acq_fence = acquire_fence_on() && f.acq;
    VkResult res;
    {   // (an image free from the swapchain: the display queue's wait, the summary's present cause)
        perf_parts::Scope perf_wait(perf_parts::t_present);
        res = vkAcquireNextImageKHR(dev.device, dev.swapchain, acquire_timeout, acq_fence ? VK_NULL_HANDLE : f.acquired,
                                    acq_fence ? f.acq : VK_NULL_HANDLE, &index);
    }
    if (acq_fence && (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)) {   // (the image free: waited for here, not on the queue)
        const auto t0 = std::chrono::steady_clock::now();
        perf_parts::Scope perf_wait(perf_parts::t_present);
        vkWaitForFences(dev.device, 1, &f.acq, VK_TRUE, UINT64_MAX);
        vkResetFences(dev.device, 1, &f.acq);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        st_acq_wait_ms += ms, st_acq_wait_max_ms = std::max(st_acq_wait_max_ms, ms);
        if (++st_acq_waits % 600 == 0) {
            logf("vk: acquire waits (RX_VK_ACQUIRE_FENCE): %.2f ms each over 600 presents, the longest %.2f", st_acq_wait_ms / 600, st_acq_wait_max_ms);
            st_acq_wait_ms = st_acq_wait_max_ms = 0;
        }
    }
#ifndef _WIN32
    if (res == VK_TIMEOUT || res == VK_NOT_READY) {
        if (!unseen) logf("vk: the window is not shown (no image back in 100 ms): frames are not shown until it is");
        unseen = true;
        return;
    }
    if (unseen && (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)) {
        unseen = false;
        logf("vk: the window is shown again");
    }
#endif
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        // (HeyListen) a frame not shown, said: in two of the S8 runs on the main PC the game went on at 90 fps for 30 s with
        // nothing presented after a swapchain was made again, and nothing in the log said so
        static int64_t unshown;
        if (++unshown <= 4 || unshown % 600 == 0)
            logf("vk: a frame not shown: the image acquire gave %d (%lld frames so far)", (int)res, (long long)unshown);
    }
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        std::lock_guard qk(dev.present_mu);
        create_swapchain(dev.swap_extent.width, dev.swap_extent.height);
        return;
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) return;
    vkResetFences(dev.device, 1, &f.done);
    if (!blit_ts_pool) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 6;
        if (vkCreateQueryPool(dev.device, &qi, nullptr, &blit_ts_pool) != VK_SUCCESS) blit_ts_pool = VK_NULL_HANDLE;
    }
    if (blit_ts_pool && blit_ts_pending[log_slot]) {   // (this slot's last blit: its fence is waited for above)
        blit_ts_pending[log_slot] = false;
        uint64_t t[2] = {0, 0};
        if (vkGetQueryPoolResults(dev.device, blit_ts_pool, 2 * log_slot, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0]) {
            const double period = (double)dev.props.limits.timestampPeriod;
            st_blit_ms += (t[1] - t[0]) * period / 1e6;
            uint64_t after_start = 0;
            const uint64_t rec_end = ts_last_end_seen(&after_start);   // (the recordings' last end before this blit, the first start after)
            if (rec_end && t[0] > rec_end) {
                const double b = (t[0] - rec_end) * period / 1e6;
                st_blit_before_ms += b, st_blit_before_max_ms = std::max(st_blit_before_max_ms, b);
            }
            if (after_start && after_start > t[1]) {
                const double a = (after_start - t[1]) * period / 1e6;
                st_blit_after_ms += a, st_blit_after_max_ms = std::max(st_blit_after_max_ms, a);
            }
            if (++st_blit_n % 120 == 0) {
                logf("vk: the blit on the GPU: %.2f ms a present; the queue's gap before it %.2f ms (the longest %.2f), after it to the next "
                     "recording %.2f ms (the longest %.2f)", st_blit_ms / 120, st_blit_before_ms / 120, st_blit_before_max_ms,
                     st_blit_after_ms / 120, st_blit_after_max_ms);
                st_blit_ms = st_blit_before_ms = st_blit_after_ms = st_blit_before_max_ms = st_blit_after_max_ms = 0;
            }
        }
    }
    vkResetCommandPool(dev.device, f.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f.cmd, &bi);
    diag_cb_role(f.cmd, 'B');
    VkImage dst = dev.swap_images[index];
    if (blit_ts_pool) {
        vkCmdResetQueryPool(f.cmd, blit_ts_pool, 2 * log_slot, 2);
        vkCmdWriteTimestamp2(f.cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, blit_ts_pool, 2 * log_slot);
        blit_ts_pending[log_slot] = true;
        blit_ts_mark();   // (the recordings' timeline: which recording ends before this blit, which starts after)
    }
    full_barrier(f.cmd);   // (after the game's work for the frame: earlier submits on this queue)
    image_barrier(f.cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const PresentAspect aspect{src && host && host->aspect_ratio ? host->aspect_ratio() : 0.0f};
    const PresentRect rect = present_rect(sw, sh, crop, dev.swap_extent.width, dev.swap_extent.height, aspect);
    [[maybe_unused]] uint32_t trace_route = 0; // direct; 1 scaled, 2 clear, 3 HDR conversion
    const bool has_bars = rect.x || rect.y || rect.w != dev.swap_extent.width || rect.h != dev.swap_extent.height;
    if (has_bars) {
        const VkClearColorValue black{0.0f, 0.0f, 0.0f, 1.0f};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        // The following blit overlaps the clear in the content rectangle.
        image_barrier(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    // (Native HDR: scaled in 10 bits (framegen_scale's pq), and read by the HDR pass in every case, through the view in the
    // format the game presents (do_present): at 100% contrast it writes the game's PQ codes as they are. Never blitted from its
    // image: a blit converts from the image's own format, not the picture's)
    const bool native_pq = pq;   // (the image's own, as present_image is given it: the display thread shows frames a game frame late)
    const VkImage scaled = src && view ? framegen_scale(f.cmd, view, src, sw, sh, crop, rect.w, rect.h, native_pq) : VK_NULL_HANDLE;
    // (hookshot) the Insert menu's HDR: the picture (scaled, or the game's own with its crop) to HDR10, copied in as the SDR one is
    const VkImage hdr_image = dev.hdr && src && view
        ? (scaled ? framegen_hdr(f.cmd, framegen_scaled_view(), rect.w, rect.h, nullptr, rect.w, rect.h, native_pq)
                  : framegen_hdr(f.cmd, view, sw, sh, crop, rect.w, rect.h, native_pq))
        : VK_NULL_HANDLE;
    if (hdr_image) {
        trace_route = 3;
        full_barrier(f.cmd);
        blit_crop_to_rect(f.cmd, hdr_image, rect.w, rect.h, nullptr, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, rect);
    } else if (scaled) {
        trace_route = 1;
        blit_crop_to_rect(f.cmd, scaled, rect.w, rect.h, nullptr, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, rect);
    } else if (src && (!native_pq || !dev.hdr)) {   // (RX_VK_HDR_FORCE: an SDR swapchain, nothing to encode for)
        blit_crop_to_rect(f.cmd, src, sw, sh, crop, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, rect);
    } else {
        if (src) {   // (Native, unscaled, and the HDR pass not made: black, said once, rather than the picture converted)
            static bool told;
            if (!told) told = true, logf("vk: HDR: Native's picture could not go through the HDR pass: shown black");
        }
        trace_route = 2;
        const VkClearColorValue black{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    }
    if (src && framelog_on()) {
        static uint32_t seq;
        LogSlot& l = log_slots[log_slot];
        image_barrier(f.cmd, log_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        blit_crop(f.cmd, src, sw, sh, crop, log_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kLogW, kLogH);
        image_barrier(f.cmd, log_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kLogW, kLogH, 1}};
        vkCmdCopyImageToBuffer(f.cmd, log_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, l.buf, 1, &c);
        l.used = true, l.at = prof_now(), l.seq = seq++, l.kind = present_kind.load();
    }
    overlay_note_image((int)sw, (int)sh);   // (HeyListen: the performance overlay's picture lines)
    // Geometry trace: after choosing the actual presentation route, without frame-log pixel readback.
    static const bool trace_geometry = getenv("RX_VK_PRESENT_LOG") && atoi(getenv("RX_VK_PRESENT_LOG")) != 0;
    if (trace_geometry) {
        static PresentGeometryTrace trace;
        PresentGeometrySample sample;
        const PresentContentSize content = present_content_size(sw, sh, crop);
        sample.source = {sw, sh};
        sample.content = {content.w, content.h};
        sample.output = {dev.swap_extent.width, dev.swap_extent.height};
        sample.destination = {rect.x, rect.y, rect.w, rect.h};
        sample.crop_supplied = crop != nullptr;
        if (crop) std::copy_n(crop, 4, sample.crop.begin());
        sample.sampled_view = view != VK_NULL_HANDLE;
        sample.host_aspect(src && host && host->aspect_ratio, aspect.ratio);
        sample.kind = src ? std::min(present_kind.load(), 1u) : 2;
        sample.route = trace_route;
        sample.filter = opts.upscale;
        sample.sharpness = opts.sharpness;
        sample.framegen = opts.framegen;
        const PresentTraceDecision decision = trace.note(sample);
        if (decision == PresentTraceDecision::Emit) {
            const char* kinds[] = {"game", "made", "startup"};
            const char* routes[] = {"direct", "scaled", "clear", "hdr"};
            const char* aspects[] = {"unavailable", "invalid", "valid"};
            logf("vk: present geometry: kind=%s source=%ux%u crop=%s:%d,%d %dx%d content=%ux%u output=%ux%u "
                 "destination=%u,%u %ux%u host-aspect=%s:%.9g route=%s view=%d filter-request=%d sharpness-request=%d framegen-request=%d",
                 kinds[sample.kind], sw, sh, crop ? "supplied" : "none", sample.crop[0], sample.crop[1], sample.crop[2], sample.crop[3],
                 content.w, content.h, sample.output[0], sample.output[1], rect.x, rect.y, rect.w, rect.h,
                 aspects[sample.aspect_state], sample.aspect, routes[sample.route], int(sample.sampled_view), sample.filter,
                 sample.sharpness, sample.framegen);
        } else if (decision == PresentTraceDecision::Limit) {
            logf("vk: present geometry: limit of %u changes reached; further geometry messages suppressed", PresentGeometryTrace::kLimit);
        }
    }
    menu_record(f.cmd, index, dev.swap_extent.width, dev.swap_extent.height);   // (hookshot) Dear ImGui's overlays, over all of it
    const bool final_now = final_shot::record(f.cmd, dst, dev.swap_extent.width, dev.swap_extent.height);   // (RX_VK_SHOT_FINAL)
    image_barrier(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    if (blit_ts_pool) vkCmdWriteTimestamp2(f.cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, blit_ts_pool, 2 * log_slot + 1);
    vkEndCommandBuffer(f.cmd);
    // after the image's acquisition. (Not on the timeline: one queue runs submits in order, and a wait for a value
    // another thread had counted but not yet submitted blocked the queue for good)
    VkSemaphoreSubmitInfo waits[1] = {{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    waits[0].semaphore = f.acquired;
    waits[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = dev.swap_rendered[index];
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cb.commandBuffer = f.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = acq_fence ? 0 : 1;   // (TICK-053: with the acquire's fence waited for above, no wait on the queue)
    si.pWaitSemaphoreInfos = waits;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cb;
    si.signalSemaphoreInfoCount = 1;
    si.pSignalSemaphoreInfos = &signal;
    late_fix_wait_unlocked();   // (TICK-060)
    std::unique_lock qk(dev.present_mu);
    if (!pend.cbs.empty()) flush_reason = FR_PRESENT;
    queue_flush_locked();
    static int64_t presents_counted, st_flushes0, st_cbs0, r0[FR_COUNT];
    if (st_flushes && ++presents_counted % 120 == 0) {
        logf("vk: batched submits: %lld flushes, %.1f command buffers each, over 120 presents; by reason: poll %lld, wait %lld, "
             "slot %lld, present %lld, cap %lld, value %lld, other %lld", (long long)(st_flushes - st_flushes0),
             (double)(st_batched_cbs - st_cbs0) / std::max<int64_t>(1, st_flushes - st_flushes0),
             (long long)(st_reason[FR_POLL] - r0[FR_POLL]), (long long)(st_reason[FR_WAIT] - r0[FR_WAIT]),
             (long long)(st_reason[FR_SLOT] - r0[FR_SLOT]), (long long)(st_reason[FR_PRESENT] - r0[FR_PRESENT]),
             (long long)(st_reason[FR_CAP] - r0[FR_CAP]), (long long)(st_reason[FR_VALUE] - r0[FR_VALUE]),
             (long long)(st_reason[FR_OTHER] - r0[FR_OTHER]));
        st_flushes0 = st_flushes, st_cbs0 = st_batched_cbs;
        std::memcpy(r0, st_reason, sizeof r0);
    }
    reflex_submit_ends();
    tl_ev("blit-submit+");
    const VkResult blit_res = vkQueueSubmit2(dev.queue, 1, &si, f.done);
    tl_ev("blit-submit-");
    if (blit_res != VK_SUCCESS) {
        // (the present below waits for the semaphore this submit signals: with the submit refused it would wait for good, on the
        // presents' own queue unseen by anything that waits on the replay's queue)
        if (blit_res == VK_ERROR_DEVICE_LOST) device_lost();
        static int logged;
        if (logged++ < 8) logf("vk: the present's blit submit failed (VkResult %d): this frame is not shown", (int)blit_res);
        return;
    }
    if (final_now) final_shot::write(f.done);
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.pNext = reflex_present_id(nullptr);   // (NVIDIA Reflex: the frame's present id, and its present's markers)
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &dev.swap_rendered[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &dev.swapchain;
    pi.pImageIndices = &index;
    // (hookshot) vkQueuePresentKHR blocked a quarter of the display thread's time with frame interpolation at 4x (a 14700K and an
    // RTX 5070 Ti), and with the queue's lock held there the game's main thread waited ~9% of its time and the presentation thread
    // ~15% to submit. With a queue of their own (dev.present_queue, a compute family's: vk_main.cpp create_device) the presents go
    // out with the submits' lock let go: the blit above signals swap_rendered on the replay's queue (submitted already, as a binary
    // semaphore's wait needs). (Waiting for the blit's fence before the present, with the lock let go, was worse.)
    hdr_metadata_refresh();   // (the HDR peak row changed in the menu: no new swapchain for it)
    const bool paced = !pi.pNext && pace_thread_wanted();   // (ARR1: HL_PRESENT_PACE=3, the pacer thread)
    if (paced) {   // (the pacer thread presents it on the line; the result here is an earlier paced present's, for the checks below)
        qk.unlock();
        res = pace_thread_push(dev.swapchain, index);
    } else {   // (the present call itself, which can hold the presenting thread: the summary's present cause)
        perf_parts::Scope perf_wait(perf_parts::t_present);
        if (dev.present_queue) {
            qk.unlock();
            std::lock_guard pq(dev.present_queue_mu);
            res = vkQueuePresentKHR(dev.present_queue, &pi);
        } else {
            res = vkQueuePresentKHR(dev.queue, &pi);
        }
    }
    reflex_presented();
    if (res == VK_ERROR_DEVICE_LOST) device_lost();   // (on the presents' own queue this is the first place a lost device shows)
    if (res < 0 && res != VK_ERROR_OUT_OF_DATE_KHR) {   // (a present that failed: said, a few times)
        static int logged;
        if (logged++ < 8) logf("vk: present failed (VkResult %d%s)", (int)res, dev.present_queue ? ", on the presents' own queue" : "");
    }
    if (!paced) frame_log_note();
    {   // (every 600 presents: how they ended; a window shot is taken before the present, so a black window shows only here)
        static int64_t n_ok, n_subopt, n_old, n_other;
        (res == VK_SUCCESS ? n_ok : res == VK_SUBOPTIMAL_KHR ? n_subopt : res == VK_ERROR_OUT_OF_DATE_KHR ? n_old : n_other)++;
        if ((n_ok + n_subopt + n_old + n_other) % 600 == 0)
            logf("vk: presents%s: %lld shown, %lld suboptimal, %lld out of date, %lld failed", dev.present_queue ? " (own queue)" : "",
                 (long long)n_ok, (long long)n_subopt, (long long)n_old, (long long)n_other);
    }
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
        logf("vk: present result %d: the swapchain is made again", (int)res);
        if (!qk.owns_lock()) qk.lock();
        create_swapchain(dev.swap_extent.width, dev.swap_extent.height);
    }
}


void memory_precopy_present();   // (vk_memory.cpp, sprint 5: RX_VK_PRECOPY_KICK=2)
namespace {

void set_texture_pool_size(int) {}
void read_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, uint8_t* dst, uint64_t row,
                 uint64_t img) {
    finish();   // (what the submits before it wrote)
    ReplayLock lk;
    {   // (RX_VK_LOG_READ_TEXELS=1: the CPU reading textures back, 200 lines: are they ones the GPU wrote?)
        static const bool log_reads = getenv("RX_VK_LOG_READ_TEXELS") != nullptr;
        static int logged;
        if (log_reads && t && logged < 200) {
            logged++;
            Texture* tex = texture_get(t, false);
            logf("vk: ReadTexels %#llx %ux%ux%u NVN %#x level %u layer %u region (%d,%d,%d %dx%dx%d) row %llu: %s", (unsigned long long)t->gpu,
                 t->d.width, t->d.height, t->d.depth, t->d.format, level, layer0, r ? r->xoffset : 0, r ? r->yoffset : 0,
                 r ? r->zoffset : 0, r ? r->width : 0, r ? r->height : 0, r ? r->depth : 0, (unsigned long long)row,
                 !tex ? "no image" : tex->gpu_written ? (tex->released ? "rendered, finalized" : "RENDERED (guest memory is stale)")
                                                     : "uploaded");
        }
    }
    texture_read_texels(t, level, layer0, r, dst, row, img, false);
}
/// (host: virtual pages [gpu, gpu + size) are about to be unmapped or remapped) what the GPU wrote into textures there
/// goes into their memory first, as on the console, where it is there all along (vk_texture.cpp, texture_flush_to_guest)
bool replay_behind();
void vmap_changing(uint64_t gpu, uint64_t size) {
    if (!size) return;
    static const bool log_calls = getenv("RX_VK_LOG_VMAP_CHANGING") != nullptr;   // (each call, 300 lines)
    static std::atomic<int> logged{0};
    // (the list of GPU-written textures is complete only once the replay has caught up: MK World unmaps a tile's pool
    // a frame or two after it submitted the drawing, which the replay may not have recorded yet)
    const bool listed = texture_gpu_written_in(gpu, size);
    bool behind = false, listed_after = listed;
    if (!listed) {
        behind = replay_behind();
        if (behind) {
            wait_queue_empty();
            listed_after = texture_gpu_written_in(gpu, size);
        }
    }
    if (log_calls && logged++ < 300)
        logf("vk: vmap changing %#llx..%#llx: listed %d, replay behind %d, listed after %d", (unsigned long long)gpu,
             (unsigned long long)(gpu + size), (int)listed, (int)behind, (int)listed_after);
    if (!listed_after) return;
    wait_queue_empty();   // (the work the game recorded before: submitted)
    ReplayLock lk;
    const int n = texture_flush_to_guest(gpu, size);
    if (log_calls && logged < 300) logf("vk: vmap changing %#llx: %d written back", (unsigned long long)gpu, n);
}
void write_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, const uint8_t* src,
                  uint64_t row, uint64_t img) {
    finish();   // (after the submits before it read the texture)
    ReplayLock lk;
    texture_read_texels(t, level, layer0, r, const_cast<uint8_t*>(src), row, img, true);
}
void stats(int64_t* draws, int64_t* skipped, int64_t* pipelines) {
    int64_t v[4] = {0, 0, 0, 0};
    draw_stats(&v[0], &v[1], &v[2], &v[3]);
    if (draws) *draws = v[0];
    if (skipped) *skipped = v[1];
    if (pipelines) *pipelines = v[3];
}
void register_texture_locked(int id, const nvn_tex* t, const nvn_view* v) { register_texture(id, t, v); }
void do_program_released(const nvn_prog* p) {
    ReplayLock lk;   // (the replay may be translating it)
    program_released(p);
}

// ---- the replay thread (RX_VK_ASYNC=0: none) ----
// The game's submits and presents are queued and replayed by a thread of the back end's own, so the game's thread
// (MKW's Presentation Thread, 70% busy replaying before) goes on with its frame while the last one is recorded. As on
// the console, where the GPU reads the commands and the memory they name after the submit: the host resolves the
// deferred bindings at the submit and keeps the recordings until rx_nvn_replayed() passes them (nvn_native.c), and
// a fence value is handed out at the submit, signalled when the replay's submission completes. At most two presents
// wait: the game is held at that when the replay falls behind. Finalized textures and programs are queued too, in
// order with the work that may still use them.
enum JobKind { JOB_SUBMIT, JOB_PRESENT, JOB_TEXTURE_RELEASED, JOB_PROGRAM_RELEASED, JOB_REGISTER_TEXTURE, JOB_REGISTER_SAMPLER,
               JOB_EVENT_SIGNAL };
struct Job {
    JobKind kind;
    std::vector<uint64_t> handles;
    nvn_tex tex;
    bool has_tex = false;
    int id = 0;                 // (a registration's slot, its view and sampler)
    nvn_view view{};
    bool has_view = false;
    nvn_samp_par samp{};
    uint64_t ev_gpu = 0;        // (a CPU signal: the event and its value)
    uint32_t ev_value = 0;
    uint64_t value = 0;         // (a submit's or present's timeline value: its fence, handed out as it came)
    uint64_t queue = 0;         // (a submit's queue)
    int crop[4] = {0, 0, 0, 0};
    bool has_crop = false;
    nvn_prog prog;
    std::chrono::steady_clock::time_point queued;
    uint64_t seq = 0;           // (PIPE2: its place among the order thread's jobs)
    uint64_t since = 0;         // (FLASH2: its seq minus the newest present's before it: its place in its frame)
};
std::mutex q_mu;
std::condition_variable q_cv, q_space, q_idle;
std::deque<Job> q_jobs;
int q_presents = 0;
bool q_busy = false;
int presents_ahead() {   // (RX_VK_PRESENTS_AHEAD=<n>: how many presents the game may hand over ahead of the replay)
    static const int n = std::clamp(getenv("RX_VK_PRESENTS_AHEAD") ? atoi(getenv("RX_VK_PRESENTS_AHEAD")) : 2, 1, 8);
    return n;
}

bool async_on() {
    // (hookshot: off by default. OoT rewrites double-buffered data right after a submit with no fence, which lands
    // inside a replay running behind (TotK Recomp's reason to replay on the submitting thread): whole-screen white or
    // black frames, 28 per 1000 gameplay frames, against 1.3 synchronous, at the same frame rate. RX_VK_ASYNC=1: on)
    static const bool on = getenv("RX_VK_ASYNC") && atoi(getenv("RX_VK_ASYNC")) != 0;
    return on;
}

void replay_thread_main() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk replay");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    // (on the core the host keeps free of the game's threads, hos_reserved_cpus: its last physical one)
    if (host->reserved_cpus) {
        if (const uint64_t m = host->reserved_cpus()) {
            SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)m);
            logf("vk: the replay thread runs on logical processors %#llx, kept from the game's threads", (unsigned long long)m);
        }
    }
    for (;;) {
        Job j;
        bool have = false;
        {
            std::unique_lock lk(q_mu);
            if (blocked_n.load())   // (a queue stopped at a wait: the next job, or on without it after a while)
                q_cv.wait_until(lk, blocked_since + std::chrono::milliseconds(hold_ms()),
                                [] { return !q_jobs.empty() || drain_waiters.load() > 0; });
            else
                q_cv.wait(lk, [] { return !q_jobs.empty(); });
            if (!q_jobs.empty()) j = std::move(q_jobs.front()), q_jobs.pop_front(), have = true;
            q_busy = true;
        }
        if (blocked_n.load()) {   // (stopped ones: on now when another thread waits for the replay, or stopped too long)
            if (!have && drain_waiters.load() > 0) drain(2);   // (the jobs before its wait done)
            else if (std::chrono::steady_clock::now() >= blocked_since + std::chrono::milliseconds(hold_ms())) drain(3);
        }
        if (!have) {
            update_blocked();
            std::lock_guard lk(q_mu);
            q_busy = false;
            if (q_jobs.empty() && !blocked_n.load()) q_idle.notify_all();
            continue;
        }
        // (RX_VK_TIMELINE: one frame's jobs every 240 presents: when the game handed each over, how long it waited
        // for the replay thread, how long it took, its draws; the present's time is 0)
        static const bool timeline = getenv("RX_VK_TIMELINE") != nullptr;
        static const bool timeline_late = timeline && atoi(getenv("RX_VK_TIMELINE")) >= 2;
        const auto t_start = std::chrono::steady_clock::now();
        int64_t d0 = 0, x;
        if (timeline) draw_stats(&d0, &x, &x, &x);
        switch (j.kind) {
        case JOB_SUBMIT:   // (RX_VK_ASYNC=1: the replay thread's work is its own render part)
            { perf_parts::Scope perf_entry(perf_parts::t_render); submit_job(j.handles, j.value, j.queue); } break;
        case JOB_PRESENT:   // (the frame's work whole before it is shown)
        {
            perf_parts::Scope perf_entry(perf_parts::t_render);
            drain(0);
            present_value = j.value;
            do_present(j.has_tex ? &j.tex : nullptr, j.has_crop ? j.crop : nullptr);
        } break;
        case JOB_TEXTURE_RELEASED:   // (after the stopped work that may use it)
            drain(1);
            do_texture_released(&j.tex);
            break;
        case JOB_PROGRAM_RELEASED:
            drain(1);
            do_program_released(&j.prog);
            break;
        case JOB_REGISTER_TEXTURE: register_texture_copy(j.id, j.tex, j.has_view ? &j.view : nullptr); break;
        case JOB_REGISTER_SAMPLER: register_sampler_copy(j.id, j.samp); break;
        case JOB_EVENT_SIGNAL:   // (the CPU set an event: the stopped ones may go on)
            ev_values[j.ev_gpu] = j.ev_value;
            burst_begin(0);
            schedule();
            burst_end();
            break;
        }
        update_blocked();
        if (j.kind == JOB_PRESENT && presents % 3600 == 0) log_order_stats();
        if (timeline && (j.kind == JOB_SUBMIT || j.kind == JOB_PRESENT)) {
            struct T { char k; double q, s, e; int64_t d; size_t h; };
            static std::vector<T> frame;
            const auto t_end = std::chrono::steady_clock::now();
            int64_t d1 = 0;
            draw_stats(&d1, &x, &x, &x);
            auto ms = [](auto a) { return std::chrono::duration<double, std::milli>(a.time_since_epoch()).count(); };
            frame.push_back({j.kind == JOB_SUBMIT ? 's' : 'p', ms(j.queued), ms(t_start), ms(t_end), d1 - d0, j.handles.size()});
            if (j.kind == JOB_PRESENT) {
                // (RX_VK_TIMELINE=2: also every frame handed over 20 ms or more after the last one, 200 of them)
                static double last_q = 0;
                static int late_logged = 0;
                const double q_now = frame.back().q;
                const bool late = timeline_late && last_q && q_now - last_q >= 20.0 && late_logged < 200;
                if (late) late_logged++;
                last_q = q_now;
                if (presents % 240 == 0 || late) {
                    const double base = frame.back().q;
                    char line[2048];
                    int n = snprintf(line, sizeof line, "vk: timeline%s (ms from the present's hand-over):",
                                     late ? " of a late frame" : "");
                    for (const T& t : frame)
                        if (n < 1900)
                            n += snprintf(line + n, sizeof line - n, " %c q%+.1f s%+.1f e%+.1f %lldd %zuh;", t.k, t.q - base,
                                          t.s - base, t.e - base, (long long)t.d, t.h);
                    logf("%s", line);
                }
                frame.clear();
            }
        }
        std::lock_guard lk(q_mu);
        if (j.kind == JOB_PRESENT) q_presents--, q_space.notify_all();
        q_busy = false;
        if (q_jobs.empty() && !blocked_n.load()) q_idle.notify_all();
    }
}

void enqueue(Job&& j) {
    j.queued = std::chrono::steady_clock::now();
    std::unique_lock lk(q_mu);
    static bool started;
    if (!started) {
        started = true;
        std::thread(replay_thread_main).detach();
        logf("vk: the replay runs on a thread of its own (RX_VK_ASYNC=0: on the submitting thread)");
    }
    if (j.kind == JOB_PRESENT) {
        q_space.wait(lk, [] { return q_presents < presents_ahead(); });
        q_presents++;
    }
    if (j.kind == JOB_SUBMIT || j.kind == JOB_PRESENT) j.value = ++q_values;
    q_jobs.push_back(std::move(j));
    q_cv.notify_one();
}

void ot_join_all(int site);   // (PIPE2)
bool ot_behind();
void wait_queue_empty() {
    if (!async_on()) {
        if (order_thread_on()) ot_join_all(2);   // (PIPE2: the work handed to the order thread first, as the submitting thread's replay had it)
        // A catch-up (a queue finish, a CPU read back of what the GPU wrote, a pool remapped) used to force every queue
        // stopped at an event wait past it. The work those waits are for is mostly not submitted yet (the waiting thread is the one
        // that submits it), so the stopped submission went on without it and its lit passes read what that work makes before it
        // was made: the scene black, or grey, or blown out for a frame, every other frame for seconds at a time in Kokiri Forest
        // once the game ran at 60 fps (at 4-8 fps the work had always come first). Measured over 70 s of Kokiri gameplay: 10000-
        // 40000 waits gone past and 250-1100 flashing frames before, ~300 and ~65 now, 60 fps either way. A catch-up now lets on the
        // waits that are met; what stays stopped goes on with its own queue's work, a present, or sync_watch's hold_ms as before.
        // RX_VK_CATCHUP_FORCE=1: forced, as before.
        static const bool force = getenv("RX_VK_CATCHUP_FORCE") != nullptr;
        if (force) return sync_drain(2);
        if (!blocked_n.load()) return;
        std::lock_guard lk(sync_order_mu);
        burst_begin(0);
        schedule();
        burst_end();
        update_blocked();
        return;
    }
    std::unique_lock lk(q_mu);
    drain_waiters++;   // (stopped submissions go on now: replay_thread_main)
    q_cv.notify_all();
    q_idle.wait(lk, [] { return q_jobs.empty() && !q_busy && blocked_n.load() == 0; });
    drain_waiters--;
}
/// (work handed to the replay thread and not yet recorded)
bool replay_behind() {
    if (!async_on()) return blocked_n.load() > 0 || (order_thread_on() && ot_behind());
    std::lock_guard lk(q_mu);
    return !q_jobs.empty() || q_busy || blocked_n.load() > 0;
}

int frames_in_flight() {
    static const int n = std::clamp(getenv("RX_VK_FRAMES_IN_FLIGHT") ? atoi(getenv("RX_VK_FRAMES_IN_FLIGHT")) : 1, 1, 3);
    return n;
}
// ---- (FIF1) the frame count of the readback ring (vk_rbring.cpp) with the CPU a frame ahead of the replay ----
// The ring tags an entry with the frame count and serves one `lag` frames old. With the present handed over, the replay's own count
// (presents_now, the presents shown) depends on how far the present thread has got when a thread looks, and a submission's replay
// (the heavy one, stopped at the CPU's signal) runs after the CPU has begun the next frame: the same read would see different entries
// from run to run. So with frames in flight both ends use the GAME's frame count: `rb_clock`, counted at each present call; an entry's tag
// is the clock at its submission's submit (rb_value_tag), a read's frame is the clock at the read; and a read first waits (bounded)
// for the replay to have shown the presents whose entries it may be handed (the replay stages them before it shows the frame), which
// costs nothing when lag >= frames in flight + 1. Without frames in flight: presents_now for both, as before, bit for bit.
std::atomic<int64_t> rb_clock{0};
struct RbValueTag {
    std::atomic<uint64_t> value{0};
    std::atomic<int64_t> tag{0};
};
RbValueTag rb_value_tags[1024];
std::atomic<int64_t> st_rb_staged_waits{0}, st_rb_staged_wait_ns{0}, st_rb_staged_late{0};
bool rb_fif_on() {
    static const bool v = (frames_in_flight() > 1 || order_thread_on()) && !async_on() && sync_waits_on();
    return v;
}
void rb_note_value(uint64_t value) {
    if (!rb_fif_on()) return;
    RbValueTag& s = rb_value_tags[value & 1023];
    s.tag.store(rb_clock.load(std::memory_order_relaxed), std::memory_order_relaxed);
    s.value.store(value, std::memory_order_release);
}
std::mutex submit_order_mu;   // (the captures of submits and of the CPU's signals queued in the order the CPU made them)
// ---- (stream R3) the waits a submission is stopped at that the CPU's signal will meet, noted when it is submitted (as Longshot's
// render thread does, 82886e89): a signal that meets one is captured, any other only queued. The last 256 waits (~14 a frame).
// submit_order_mu
struct NotedWait {
    uint64_t gpu = 0;
    uint32_t mode = 0, value = 0;
    bool open = false;
    uint64_t sub = 0;   // (PIPE2: the submission's value, 0 unknown)
};
NotedWait noted_waits[256];
size_t noted_n = 0;
std::unordered_map<uint64_t, uint32_t> cpu_signal_value;   // (the events the CPU has signalled, and their last value)
std::condition_variable signal_cv;
int64_t st_sig_caps = 0;
void note_waits(const uint64_t* handles, int n, uint64_t sub = 0) {
    for (int cb = 0; cb < n; cb++) {
        if (!handles[cb]) continue;
        for (const uint8_t* o = reinterpret_cast<const uint8_t*>(handles[cb]);; o = op_next(o)) {
            nvn_op_hdr h;
            std::memcpy(&h, o, sizeof h);
            if (h.op == NOP_END || h.size < sizeof h) break;
            if (h.op != NOP_WAIT_EVENT) continue;
            const nvn_p_wait_event w = wait_at(o);
            const auto it = cpu_signal_value.find(w.gpu);
            if (it != cpu_signal_value.end() && event_wait_met(it->second, w.mode, w.value)) continue;   // (met: its submit's capture)
            noted_waits[noted_n++ % 256] = {w.gpu, w.mode, w.value, true, sub};
        }
    }
}
bool signal_meets(uint64_t gpu, uint32_t value) {
    cpu_signal_value[gpu] = value;
    bool any = false;
    for (NotedWait& w : noted_waits)
        if (w.open && w.gpu == gpu && event_wait_met(value, w.mode, w.value)) w.open = false, any = true;
    return any;
}
/// Whether a submission waits for an event the CPU signals that it has not brought to the value yet: its frame is not all written
bool cpu_wait_open(uint64_t below = UINT64_MAX) {   // (PIPE2, below: only submissions before that value)
    for (const NotedWait& w : noted_waits) {
        if (!w.open || (w.sub && w.sub >= below)) continue;
        const auto it = cpu_signal_value.find(w.gpu);
        if (it != cpu_signal_value.end() && !event_wait_met(it->second, w.mode, w.value)) return true;
    }
    return false;
}
void texture_released_sync(const nvn_tex* t);   // (PIPE2: the release's body, on the order thread; below)
void program_released_sync(const nvn_prog* p);
std::mutex& submit_order_mu_ref() { return submit_order_mu; }
// ---- (PIPE2, stage 1) RX_VK_ORDER_THREAD=1: the sync-waits replay on an order thread (docs/research/pipe2-order-thread.md) ----
// The submitting thread (OoT's Presentation Thread above all, and the main thread's held submits it flushes) takes the submission's
// capture and notes its waits, as with frames in flight, then hands the submission to the order thread, which replays it as submit_q
// did inline (sync_order_mu, qruns, the bursts: submit_job); the present is a job of the same thread (the frame's stopped work
// drained, then shown). The game goes on with its next frame meanwhile. What the game asks of the replay is answered once the
// order thread has reached what it asks about: a fence wait waits for its submission's job (a poll is told "not yet" before that,
// which is true: nothing of it has reached the GPU), nvnQueueFinish, the catch-ups (wait_queue_empty), the CPU's readbacks the ring
// does not serve, the texel copies, and the host's event polls (mkwvk_order_join) wait for every job handed over before them;
// registrations and releases are jobs, in order with the submits. The game's present poll is answered at once (the host's
// HOS_PRESENT_NOWAIT, on with this switch) and the readback ring serves entries 3 frames old (vk_rbring.cpp, as FIF1's).
// RX_VK_ORDER_AHEAD=<n> (2): presents handed over and not yet shown before the present call waits; RX_VK_ORDER_POLL_JOIN=1: a
// poll waits for its submission's job too; RX_VK_ORDER_SIGNAL_MS=<ms> (2000): how long a present waits for the CPU's signal its
// frame's stopped work waits for (PIPE4: and for no queue stopped before it; the next present forces it); RX_VK_ORDER_PRIO=<0|1|2> (1): the thread's priority. On by default where the host keeps a core for the replay (host/hos_main.c order_thread_default).
bool order_thread_on() {
    // (PIPE2) RX_VK_ORDER_THREAD=1 (on by default where the host keeps a core for the replay: hos_main.c; =0 off): the replay on an order thread, the submitting threads return after the capture
    static const bool v = getenv("RX_VK_ORDER_THREAD") && atoi(getenv("RX_VK_ORDER_THREAD")) != 0 && sync_waits_on();
    return v;
}
int ot_ahead() {
    // (PIPE2) RX_VK_ORDER_AHEAD=<n> (2, 1..4): with the order thread, how many presents the game may hand over not yet shown
    static const int n = std::clamp(getenv("RX_VK_ORDER_AHEAD") ? atoi(getenv("RX_VK_ORDER_AHEAD")) : 2, 1, 4);
    return n;
}
thread_local bool ot_self = false;
thread_local uint64_t ot_my_seq = 0;   // (the last submission this thread handed over)
std::mutex ot_mu;
std::condition_variable ot_cv, ot_done_cv;
std::deque<Job> ot_jobs;               // (ot_mu)
uint64_t ot_seq_pushed = 0;            // (ot_mu)
uint64_t ot_present_seq = 0;           // (ot_mu: the sequence number of the newest present handed over: the end of the game's last whole frame)
uint64_t ot_present_seq_prev = 0;      // (ot_mu: the one before it: the end of the frame before the last whole one)
uint64_t ot_last_submit_seq = 0;       // (ot_mu: the newest submission handed over)
uint64_t ot_present_sub = 0;           // (ot_mu: the last submission before the newest present: what the frame's work ends with; the present's own job is not waited
                                       // for, it is held until the game signals its event, and the game may be in the wait)
std::atomic<uint64_t> ot_cur_since{0}; // (FLASH2: the place in its frame of the job the order thread is on)
std::atomic<uint64_t> ot_r4_since[16]; // (FLASH2: the places in their frames of the jobs that wrote the 0x3980 culling results, the last 16 frames')
std::atomic<uint64_t> ot_r4_n{0};
int ot_presents = 0;                   // (handed over, not yet shown: ot_mu)
int ot_waiters = 0;                    // (threads in ot_done_cv: ot_mu)
std::atomic<uint64_t> ot_seq_done{0}, ot_value_done{0};
std::atomic<int64_t> ot_last_present_push{0};   // (DECOUPLE: when the game last handed a present over, for the stall watch)
std::atomic<int> ot_cur_kind{-1};          // (DECOUPLE: the job the order thread is on, for its stall watch)
std::atomic<uint64_t> ot_cur_value{0};
submit_seq::DoneHold ot_hold;   // (DECOUPLE, ot_mu: the done marks held while a submission's end is pending, RX_VK_SUB_OVERLAP)
void ot_publish_locked() {      // (ot_mu)
    if (ot_hold.pub_value > ot_value_done.load(std::memory_order_relaxed)) ot_value_done.store(ot_hold.pub_value, std::memory_order_release);
    if (ot_hold.pub_seq > ot_seq_done.load(std::memory_order_relaxed)) ot_seq_done.store(ot_hold.pub_seq, std::memory_order_release);
}
void ot_end_sent(uint64_t v) {
    if (!order_thread_on() || !v) return;
    bool wake;
    {
        std::lock_guard lk(ot_mu);
        if (!ot_hold.end_sent(v)) return;
        ot_publish_locked();
        wake = ot_waiters > 0;
    }
    if (wake) ot_done_cv.notify_all();
}
std::atomic<bool> ot_holding{false};   // (PIPE4: ot_main holds a present not ready yet; it forces it itself at its time)
std::unordered_map<uint64_t, uint64_t> ot_q_last;   // (queue -> its last submission handed over: submit_order_mu)
// (the joins by site, the order thread's idle time and its queue, logged every 600 presents)
enum { OT_FENCE, OT_POLL, OT_CATCHUP, OT_READBACK, OT_EVENT, OT_PRESENT_SLOT, OT_SITES };
const char* const kOtSite[OT_SITES] = {"fence waits", "polls told not yet", "catch-ups", "readbacks", "event polls", "present slot"};
std::atomic<int64_t> ot_join_n[OT_SITES], ot_join_ns[OT_SITES], ot_join_waited[OT_SITES];
int64_t ot_idle_ns = 0, ot_sig_waits = 0, ot_sig_late = 0, ot_depth_sum = 0, ot_depth_max = 0, ot_jobs_n = 0;   // (the order thread's)
int64_t ot_now() { return std::chrono::steady_clock::now().time_since_epoch().count(); }
void ot_note(int site, int64_t ns, bool waited) {
    ot_join_n[site].fetch_add(1, std::memory_order_relaxed);
    if (waited) ot_join_waited[site].fetch_add(1, std::memory_order_relaxed), ot_join_ns[site].fetch_add(ns, std::memory_order_relaxed);
}
void ot_log() {   // (the order thread, at a present)
    static int64_t t0 = ot_now(), frames = 0;
    if (++frames < 600) return;
    const int64_t now = ot_now();
    const double f = (double)frames;
    char line[1024];
    int n = snprintf(line, sizeof line, "vk: order thread (%lld frames, %.2f ms a frame): idle %.2f ms a frame, %.1f jobs queued on average (%lld at most); "
                     "the present waited for the CPU's signal %lld times (%lld let go); joins, waited / asked, ms a frame:",
                     (long long)frames, (now - t0) / 1e6 / f, ot_idle_ns / 1e6 / f, ot_jobs_n ? (double)ot_depth_sum / ot_jobs_n : 0.0,
                     (long long)ot_depth_max, (long long)ot_sig_waits, (long long)ot_sig_late);
    for (int k = 0; k < OT_SITES && n < (int)sizeof line - 80; k++)
        n += snprintf(line + n, sizeof line - n, " %s %lld/%lld %.2f;", kOtSite[k], (long long)ot_join_waited[k].exchange(0),
                      (long long)ot_join_n[k].exchange(0), ot_join_ns[k].exchange(0) / 1e6 / f);
    logf("%s", line);
    if (sub_overlap_on()) {   // (DECOUPLE: the done marks held behind a pending submission's end)
        int64_t h, r;
        {
            std::lock_guard lk(ot_mu);
            h = ot_hold.holds, r = ot_hold.released_late;
            ot_hold.holds = ot_hold.released_late = 0;
        }
        logf("vk: order thread: %lld submit jobs returned with their end pending (done marks held), %lld released by the end's send or join",
             (long long)h, (long long)r);
    }
    frames = 0, t0 = now, ot_idle_ns = ot_sig_waits = ot_sig_late = ot_depth_sum = ot_depth_max = ot_jobs_n = 0;
}
// (PIPE4) The present job: the frame's stopped work drained, then shown. Not forced (force false) it is shown only when it is
// ready - the CPU's signal its frame's stopped work waits for has come and, the stopped queues that can go on gone on, no queue is
// stopped at a submission before it - and false is returned otherwise: ot_main runs the jobs behind it meanwhile (up to the next
// present), since the work that sets the events the stopped queues wait for can be one of them. Forced at once before, the lit
// passes ran before the lighting work they wait for whenever the game was slow to hand the frame's last submissions over (a zone's
// loading frames): the scene black for a frame, sometimes several (the warp tour's dark frames)
bool ot_stopped_before(uint64_t value) {   // (sync_order_mu held)
    for (const auto& [queue, q] : qruns)
        if (q.blocked() && q.oldest() <= value) return true;
    return false;
}
bool ot_present_run(Job& j, bool force) {
    perf_parts::Scope perf_entry(perf_parts::t_render);
    if (!force && signal_capture_on()) {   // (the CPU's signal this frame's stopped work waits for, made by the main thread: FIF's rule)
        WaitScope wait_scope(WS_SIGNAL_LOCK);
        std::lock_guard lk(submit_order_mu);
        if (cpu_wait_open(j.value)) return false;
    }
    std::lock_guard order(sync_order_mu);
    ReplayPin pin;
    if (!force) {
        burst_begin(0);
        schedule();
        burst_end();
        update_blocked();
        if (ot_stopped_before(j.value)) return false;
    }
    {
        WaitScope wait_scope(WS_DRAIN);
        drain(0);
    }
    update_blocked();
    present_value = j.value;
    if (ubo_check_on()) ubo_check_frame();
    do_present(j.has_tex ? &j.tex : nullptr, j.has_crop ? j.crop : nullptr);
    ot_log();
    return true;
}
/// (HANG3, RX_VK_OT_STALL_TEST=<seconds>, a developer test of the stall watch, default 0: off) one submit job of the order thread, 20 s
/// after the order thread started, sleeps that long once (inside the job, no wait scope: as the report's stall looked), so the watch's
/// lines and stack dump (ot_watch) can be seen at work. Never for play
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void ot_stall_test_sleep() {
    static const int secs = getenv("RX_VK_OT_STALL_TEST") ? std::max(0, atoi(getenv("RX_VK_OT_STALL_TEST"))) : 0;
    static const int64_t t0 = ot_now();
    static bool done = false;
    if (!secs || done || ot_now() - t0 < 20000000000ll) return;
    done = true;
    logf("vk: RX_VK_OT_STALL_TEST: the order thread sleeps %d s inside a submit job", secs);
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    logf("vk: RX_VK_OT_STALL_TEST: the order thread's job goes on");
}
void ot_run(Job& j) {
    switch (j.kind) {
    case JOB_SUBMIT: {   // (submit_q's sync-waits replay, as it was inline)
        perf_parts::Scope perf_entry(perf_parts::t_render);
        ot_stall_test_sleep();
        std::unique_lock order(sync_order_mu, std::defer_lock);
        {
            WaitScope wait_scope(WS_LOCK_SUBMIT);
            order.lock();
        }
        ReplayPin pin;
        if (j.queue) {
            q_last[j.queue] = j.value;
            value_queue[j.value] = j.queue;
            while (value_queue.size() > 8192) value_queue.erase(value_queue.begin());
        }
        submit_job(j.handles, j.value, j.queue);
        update_blocked();
    } break;
    case JOB_PRESENT: ot_present_run(j, true); break;   // (ot_main defers it: ot_present_run)
    case JOB_TEXTURE_RELEASED: texture_released_sync(&j.tex); break;
    case JOB_PROGRAM_RELEASED: program_released_sync(&j.prog); break;
    case JOB_REGISTER_TEXTURE: register_texture_copy(j.id, j.tex, j.has_view ? &j.view : nullptr); break;
    case JOB_REGISTER_SAMPLER: register_sampler_copy(j.id, j.samp); break;
    default: break;
    }
}
void ot_main() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk order thread");
    // (PIPE2) RX_VK_ORDER_PRIO=<0|1|2> (1): the order thread's priority, normal, above normal or highest
    static const int prio = getenv("RX_VK_ORDER_PRIO") ? atoi(getenv("RX_VK_ORDER_PRIO")) : 1;
    SetThreadPriority(GetCurrentThread(), prio >= 2 ? THREAD_PRIORITY_HIGHEST : prio == 1 ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL);
    ot_self = true;
    // (PIPE2) RX_VK_ORDER_PIN=1 (default; 0: each replay pins and unpins itself, ReplayPin): the order thread kept on the core the host
    // keeps for the replay (hos_reserved_cpus) for its whole life, as the old replay thread was: no affinity change at every job
    static const bool pin_life = !getenv("RX_VK_ORDER_PIN") || atoi(getenv("RX_VK_ORDER_PIN")) != 0;
    if (pin_life)
        if (const uint64_t m = replay_pin_mask()) {
            SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)m);
            replay_pin_depth = 1;   // (the ReplayPins inside its jobs then change nothing)
        }
    // (PIPE2) RX_VK_ORDER_SIGNAL_MS=<ms> (2000; 0: no wait): how long the order thread's present waits for the CPU's signal its
    // frame's stopped work waits for and for the work its stopped queues wait for (PIPE4), running the jobs behind it meanwhile
    // (PIPE4: 2000. Inline the Presentation Thread cannot present before the main thread has handed the frame over, which comes
    // after its signal; a present let go after 200 ms, no next present behind it yet, showed the frame without the CPU's writes up
    // to the signal, darker for a few frames on a zone's first frames)
    static const int ms = getenv("RX_VK_ORDER_SIGNAL_MS") ? std::max(0, atoi(getenv("RX_VK_ORDER_SIGNAL_MS"))) : 2000;
    auto finish = [](const Job& j) {
        // (DECOUPLE, RX_VK_SUB_OVERLAP) a submit that returned with its end pending is done when that end is in the queue (ot_end_sent)
        const uint64_t pend = j.kind == JOB_SUBMIT && sub_pend_flag.load(std::memory_order_acquire) ? sub_pend_value_a.load(std::memory_order_acquire) : 0;
        bool wake;
        {
            std::lock_guard lk(ot_mu);
            if (j.kind == JOB_PRESENT) ot_presents--;
            ot_hold.finish(j.seq, j.value, pend);
            ot_publish_locked();
            wake = ot_waiters > 0;
        }
        if (wake) ot_done_cv.notify_all();
    };
    Job held;              // (a present not ready yet: PIPE4)
    bool holding = false;
    int64_t held_jobs = 0, held_since = 0;   // (FLASH1, HL_METER_TRACE: the jobs run behind a held present)
    uint64_t held_first = 0, held_last = 0;
    int64_t held_until = 0;
    for (;;) {
        Job j;
        bool got = false, next_present = false;
        {
            std::unique_lock lk(ot_mu);
            if (!holding) {
                if (ot_jobs.empty()) {
                    const int64_t t0 = ot_now();
                    WaitScope wait_scope(WS_OT_IDLE);
                    ot_cv.wait(lk, [] { return !ot_jobs.empty(); });
                    ot_idle_ns += ot_now() - t0;
                }
            } else if (ot_jobs.empty()) {   // (a short wait: the CPU's signal comes by no job)
                const int64_t t0 = ot_now();
                WaitScope wait_scope(WS_OT_IDLE);
                ot_cv.wait_for(lk, std::chrono::milliseconds(1), [] { return !ot_jobs.empty(); });
                ot_idle_ns += ot_now() - t0;
            }
            if (!ot_jobs.empty()) {
                if (holding && ot_jobs.front().kind == JOB_PRESENT) {
                    // (presents in order: the held one first, forced. Not waited behind: the game's threads join the jobs behind it
                    // (the event polls, the catch-ups) before the main thread signals, so the held one would wait out its time at
                    // every frame - pipe4e froze in the Market and in Zora's River)
                    next_present = true;
                } else {
                    ot_depth_sum += (int64_t)ot_jobs.size(), ot_jobs_n++, ot_depth_max = std::max<int64_t>(ot_depth_max, (int64_t)ot_jobs.size());
                    j = std::move(ot_jobs.front());
                    ot_jobs.pop_front();
                    got = true;
                }
            }
        }
        WaitScope job_scope(WS_OT_JOB);   // (DECOUPLE: the stall watch's site; the waits inside it nest)
        if (got) ot_cur_kind.store((int)j.kind, std::memory_order_relaxed), ot_cur_value.store(j.value, std::memory_order_relaxed), ot_cur_since.store(j.since, std::memory_order_relaxed);
        else if (holding) ot_cur_kind.store(-2, std::memory_order_relaxed), ot_cur_value.store(held.value, std::memory_order_relaxed);
        if (got && j.kind == JOB_PRESENT) {
            // (DECOUPLE3) its value, until it is recorded: the recordings of the jobs run behind it while it is held signal below it
            // (finish_recording: timeline_order::signal_at), so its own signal rises; before, it went back on the timeline (4.9)
            ot_held_present.store(j.value, std::memory_order_release);
            const int64_t map_p0 = ot_now();
            if (ot_present_run(j, ms == 0)) {
                ot_held_present.store(0, std::memory_order_release);
                finish(j);
                r4map_job((int)j.kind, j.value, j.queue, j.seq, j.since,
                          std::chrono::duration_cast<std::chrono::nanoseconds>(j.queued.time_since_epoch()).count(), map_p0, ot_now());   // (ORDER2)
            } else {
                ot_sig_waits++;
                held = std::move(j), holding = true, held_until = ot_now() + (int64_t)ms * 1000000;
                held_jobs = 0, held_first = held_last = 0, held_since = ot_now();
                ot_holding.store(true, std::memory_order_release);
            }
            continue;
        }
        if (got) {
            const int64_t map_t0 = ot_now();
            r4map_job_t0.store(map_t0, std::memory_order_relaxed);   // (ORDER2, RX_VK_ORDER_R4_MAP)
            ot_cur_job.store(j.seq, std::memory_order_relaxed);      // (ORDER2, RX_VK_RB_EARLY)
            ot_run(j);
            finish(j);
            r4map_job((int)j.kind, j.value, j.queue, j.seq, j.since,
                      std::chrono::duration_cast<std::chrono::nanoseconds>(j.queued.time_since_epoch()).count(), map_t0, ot_now());
            if (holding && j.kind == JOB_SUBMIT) {
                held_jobs++, held_last = j.value;
                if (!held_first) held_first = j.value;
            }
        }
        if (holding) {
            const bool force = next_present || ot_now() >= held_until;
            if (ot_present_run(held, force)) {
                if (force) {
                    ot_sig_late++;
                    static int64_t logged = 0;
                    if (logged++ < 40)
                        logf("vk: order thread: the present after %lld forced (%s; value %llu)", (long long)presents_now,
                             next_present ? "the next present came" : "waited its time", (unsigned long long)held.value);
                }
                if (meter_trace_on())   // (FLASH1: which presents were held, and what ran on the GPU's queue before them)
                    logf("vk: mtrace hold present p %lld value %llu: %.2f ms, %lld submits run behind it (values %llu-%llu)%s",
                         (long long)presents_now, (unsigned long long)held.value, (ot_now() - held_since) / 1e6, (long long)held_jobs,
                         (unsigned long long)held_first, (unsigned long long)held_last, force ? ", forced" : "");
                ot_held_present.store(0, std::memory_order_release);
                finish(held);
                r4map_job(100 + (int)held.kind, held.value, held.queue, held.seq, held.since,   // (ORDER2: kind + 100 = a held present let go)
                          std::chrono::duration_cast<std::chrono::nanoseconds>(held.queued.time_since_epoch()).count(), held_since, ot_now());
                holding = false;
                ot_holding.store(false, std::memory_order_release);
            }
        }
    }
}
/// (HANG2) the net under wait_value: called by a wait whose slice (250 ms) ended without its value. True if it sent the missing signal.
/// The condition, all of it: the order thread on, idle (nothing queued, nothing held or handed over and not done), no queue stopped at an
/// event wait, nothing held back in a batch, the timeline's value below the one asked, every signal sent reached by the GPU (so none is
/// pending: a host signal above a pending one would put the timeline back), and the value asked recorded whole (done_max). Then the
/// timeline is signalled to v from the CPU, once; dev.present_mu is taken (try) so no submit slips in between the check and the signal
bool wait_net_catch(uint64_t v, const char* who) {
    timeline_order::NetState ns;
    ns.order_thread = order_thread_on();
    if (!ns.order_thread || !v) return false;
    ns.holding = ot_holding.load(std::memory_order_acquire), ns.held_present = ot_held_present.load(std::memory_order_acquire) != 0;
    ns.stopped_queues = blocked_n.load(std::memory_order_acquire) != 0;
    if (ns.holding || ns.held_present || ns.stopped_queues) return false;
    {
        std::lock_guard lk(ot_mu);
        ns.ot_idle = ot_jobs.empty() && ot_seq_done.load(std::memory_order_acquire) >= ot_seq_pushed;
    }
    if (!ns.ot_idle) return false;
    std::unique_lock pl(dev.present_mu, std::try_to_lock);
    if (!pl.owns_lock()) return false;
    ns.batch_held = !pend.cbs.empty();
    ns.completed = completed();
    const uint64_t c = ns.completed;
    const uint64_t sent = ns.last_signal_sent = tl_signal_sent.load(std::memory_order_acquire);
    const uint64_t dm = ns.done_max = done_max;   // (replay_mu's; read as it stands: a value below v means a recording is still to come)
    if (!timeline_order::wait_net_catches(ns, v)) return false;
    // The recordings whose signal was capped or left out were submitted all the same, and no signal says when the GPU is done with
    // them: the queue is waited idle first (its lock is held: nothing else is submitted meanwhile), so the value sent from the CPU is
    // true and a read-back that waited for it reads finished work
    vkQueueWaitIdle(dev.queue);
    VkSemaphoreSignalInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
    si.semaphore = timeline;
    si.value = v;
    const VkResult res = vkSignalSemaphore(dev.device, &si);
    if (res != VK_SUCCESS) {
        logf("vk: wait net: signalling the timeline to %llu failed (%d)", (unsigned long long)v, (int)res);
        return false;
    }
    note_signal_sent(v);
    const int64_t n = st_net_catches.fetch_add(1, std::memory_order_relaxed) + 1;
    if (tc_active.load(std::memory_order_acquire)) {
        tc_active.store(false), tc_done.store(true);
        logf("vk: RX_VK_TEST_CAP_SIGNAL: the net caught it");
    }
    if (n <= 16)
        logf("vk: wait net (RX_VK_WAIT_NET): %s waited 250 ms for value %llu, the timeline at %llu, last signal sent %llu, recorded whole up to %llu, the order thread "
             "idle (%llu jobs handed over, all done), nothing held or stopped: the missing signal sent from the CPU (catch %lld)", who, (unsigned long long)v,
             (unsigned long long)c, (unsigned long long)sent, (unsigned long long)dm, (unsigned long long)ot_seq_done.load(), (long long)n);
    return true;
}
uint64_t ot_progress() { return ot_seq_done.load(std::memory_order_acquire); }
/// (DECOUPLE) the order thread's stall watch: when its done mark has not moved for 3 s with jobs handed over and not done (a load that never
/// ends: PC 3050 matrix82 kO1 and mO3, presents stopped 4 s after "play: began"), a line says which job it is on and where every thread that
/// passed one of the renderer's wait sites is now, with how long (WaitScope's table), then again every 10 s while it lasts (40 lines at most)
std::string thread_name_of(uint32_t tid) {
    std::string name;
    if (HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid)) {
        PWSTR d = nullptr;
        if (SUCCEEDED(GetThreadDescription(h, &d)) && d) {
            char b[128];
            const int n = WideCharToMultiByte(CP_UTF8, 0, d, -1, b, sizeof b, nullptr, nullptr);
            if (n > 1) name.assign(b, (size_t)n - 1);
            LocalFree(d);
        }
        CloseHandle(h);
    }
    return name.empty() ? "thread " + std::to_string(tid) : name;
}
void ot_watch() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk order watch");
    uint64_t last_done = 0;
    int64_t last_move = ot_now(), last_log = 0;
    int logged = 0, stack_dumps = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const uint64_t done = ot_seq_done.load(std::memory_order_acquire);
        uint64_t pushed;
        size_t queued;
        int presents, waiters;
        {
            std::lock_guard lk(ot_mu);
            pushed = ot_seq_pushed, queued = ot_jobs.size(), presents = ot_presents, waiters = ot_waiters;
        }
        const int64_t now = ot_now();
        const int64_t lp = ot_last_present_push.load(std::memory_order_relaxed);
        const bool no_present = lp && now - lp > 5000000000ll;   // (the game handed no present over for 5 s: stuck before the renderer, or in it)
        if (done != last_done || done >= pushed) last_done = done, last_move = now;
        const bool stalled = now - last_move >= 3000000000ll;
        if (stalled && timeline_order::stall_stacks_due(now - last_move, stack_dumps)) {   // (HANG3: every thread's stack, twice at most)
            stack_dumps++;
            hang_stacks_to_log(stack_dumps == 1 ? "the order thread's done mark stopped 3 s" : "still stopped after 30 s");
        }
        if ((!stalled && !no_present) || now - last_log < 10000000000ll || logged >= 40) continue;
        last_log = now, logged++;
        std::string where;
        const int n = std::min(where_n.load(std::memory_order_relaxed), kWhereSlots);
        for (int k = 0; k < n; k++) {
            const int site = where_slots[k].site.load(std::memory_order_acquire);
            if (site < 0 || site >= WS_COUNT) continue;
            const double for_s = (now - where_slots[k].since.load(std::memory_order_relaxed)) / 1e9;
            char b[256];
            snprintf(b, sizeof b, " %s: %s %.1f s;", thread_name_of(where_slots[k].tid.load(std::memory_order_relaxed)).c_str(), kWaitSite[site], for_s);
            where += b;
        }
        std::string waiters_s;
        for (int k = 0; k < kWaitNetSlots; k++) {   // (HANG2: each wait_value now: the value, the timeline, the last signal sent, who, how long)
            const uint64_t wv = wn_slots[k].v.load(std::memory_order_acquire);
            if (!wv) continue;
            char b[256];
            const char* wh = wn_slots[k].who.load(std::memory_order_acquire);
            snprintf(b, sizeof b, " [%s: %s waits for %llu (timeline %llu, last signal sent %llu) %.1f s]", thread_name_of(wn_slots[k].tid.load(std::memory_order_relaxed)).c_str(),
                     wh ? wh : "?", (unsigned long long)wv, (unsigned long long)completed(), (unsigned long long)tl_signal_sent.load(),
                     (now - wn_slots[k].since.load(std::memory_order_relaxed)) / 1e9);
            waiters_s += b;
        }
        logf("vk: order thread watch: wait net: %lld slices ended unserved, %lld catches; value waiters:%s", (long long)st_net_slices.load(), (long long)st_net_catches.load(),
             waiters_s.empty() ? " none" : waiters_s.c_str());
        logf("vk: order thread watch (HANG3): %s; dev.present_mu try-lock %s; present job's held value %llu", pace_state_text().c_str(),
             [] { std::unique_lock l(dev.present_mu, std::try_to_lock); return l.owns_lock() ? "free" : "held by another thread"; }(),
             (unsigned long long)ot_held_present.load());
        logf("vk: order thread watch: %s; done mark still %.1f s: job %llu not done (%llu handed over, %zu queued; on job kind %d value %llu, -2: a held present), "
             "presents handed over and not shown %d, threads waiting for it %d, its done value %llu, holding %d, stopped queues %d; where:%s",
             no_present ? "no present handed over for 5 s or more" : "its done mark stopped", (now - last_move) / 1e9, (unsigned long long)(done + 1), (unsigned long long)pushed, queued, ot_cur_kind.load(),
             (unsigned long long)ot_cur_value.load(), presents, waiters, (unsigned long long)ot_value_done.load(), (int)ot_holding.load(),
             (int)blocked_n.load(), where.empty() ? " none" : where.c_str());
    }
}
bool ot_pending() {
    if (ot_holding.load(std::memory_order_acquire)) return true;
    std::lock_guard lk(ot_mu);
    return !ot_jobs.empty();
}
/// (JOBS1, RX_VK_LATE_FIX_WATCH=<ms>, diagnostic, default 0: off) a wait for a pending late fix's value that has lasted <ms> (then
/// every 2 s while it lasts, 40 lines at most): the value, how far the GPU's timeline is, the highest signal sent to the queue, the
/// held batch (its command buffers and signals: the recordings held behind the fix), the stopped queues and the oldest of them, the
/// recordings' timeline, and where the threads that passed the renderer's wait sites are (WaitScope's table). Logging only
int late_fix_watch_ms() {
    static const int v = getenv("RX_VK_LATE_FIX_WATCH") ? std::max(0, atoi(getenv("RX_VK_LATE_FIX_WATCH"))) : 0;
    return v;
}
void late_fix_watch_note(const char* who, uint64_t lv, int64_t waited_ns) {
    static std::atomic<int> logged{0};
    static std::atomic<int64_t> last_ns{0};
    const int64_t now = ot_now();
    if (logged.load(std::memory_order_relaxed) >= 40 || now - last_ns.load(std::memory_order_relaxed) < 2000000000ll) return;
    last_ns.store(now, std::memory_order_relaxed);
    logged.fetch_add(1, std::memory_order_relaxed);
    uint64_t rc = 0, bc = 0;
    if (rec_timeline) vkGetSemaphoreCounterValue(dev.device, rec_timeline, &rc);
    if (batch_tl) vkGetSemaphoreCounterValue(dev.device, batch_tl, &bc);
    char held[160] = "queue lock busy";
    {
        std::unique_lock pl(dev.present_mu, std::try_to_lock);
        if (pl) snprintf(held, sizeof held, "%zu command buffers held (batch %llu, flushed %llu, batch done %llu), their signal %llu%s, recordings %llu",
                         pend.cbs.size(), (unsigned long long)batch_next, (unsigned long long)batch_flushed, (unsigned long long)bc,
                         (unsigned long long)pend.signal, pend.any_signal ? "" : " (none)", (unsigned long long)pend.rec);
    }
    char stopped[256] = "order lock busy";
    {
        std::unique_lock ol(sync_order_mu.mu, std::try_to_lock);
        if (ol) {
            int n = snprintf(stopped, sizeof stopped, "%d stopped, oldest %llu, done_max %llu, signaled %llu:", (int)blocked_n.load(),
                             (unsigned long long)oldest_unfinished(), (unsigned long long)done_max, (unsigned long long)signaled);
            for (const auto& [queue, q] : qruns) {
                if (!q.blocked() || n < 0 || n >= (int)sizeof stopped - 48) continue;
                n += snprintf(stopped + n, sizeof stopped - (size_t)n, " q%llx at %llu%s +%zu", (unsigned long long)(queue & 0xfffff),
                              (unsigned long long)q.oldest(), q.waiting ? " (wait)" : "", q.later.size());
            }
        }
    }
    std::string where;
    const int n = std::min(where_n.load(std::memory_order_relaxed), kWhereSlots);
    for (int k = 0; k < n; k++) {
        const int site = where_slots[k].site.load(std::memory_order_acquire);
        if (site < 0 || site >= WS_COUNT) continue;
        char b[200];
        snprintf(b, sizeof b, " %s: %s %.1f s;", thread_name_of(where_slots[k].tid.load(std::memory_order_relaxed)).c_str(), kWaitSite[site],
                 (now - where_slots[k].since.load(std::memory_order_relaxed)) / 1e9);
        where += b;
    }
    logf("vk: late fix watch (%s): waited %.1f s for value %llu; timeline done %llu, highest signal sent %llu, recordings' timeline %llu, "
         "submissions so far %llu; %s; queues %s; where:%s",
         who, waited_ns / 1e9, (unsigned long long)lv, (unsigned long long)completed(), (unsigned long long)tl_signal_sent.load(),
         (unsigned long long)rc, (unsigned long long)q_values.load(), held, stopped, where.empty() ? " none" : where.c_str());
}
/// a job to the order thread, in order (the caller holds submit_order_mu for submits and presents: their values in the same order)
void ot_push(Job&& j) {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread(ot_main).detach();
        std::thread(ot_watch).detach();   // (DECOUPLE: a stall logged, never acted on)
        logf("vk: the replay runs on an order thread, the submitting threads return after the capture (RX_VK_ORDER_THREAD=1; "
             "%d presents ahead at most)", ot_ahead());
    });
    j.queued = std::chrono::steady_clock::now();
    {
        std::lock_guard lk(ot_mu);
        j.seq = ++ot_seq_pushed;
        j.since = j.seq - ot_present_seq;
        if (j.kind == JOB_SUBMIT) ot_my_seq = j.seq, ot_last_submit_seq = j.seq;   // (its submits: what it replayed itself inline; registrations never waited)
        if (j.kind == JOB_PRESENT) ot_presents++, ot_present_seq_prev = ot_present_seq, ot_present_seq = j.seq, ot_present_sub = ot_last_submit_seq, ot_last_present_push.store(ot_now(), std::memory_order_relaxed);
        ot_jobs.push_back(std::move(j));
    }
    ot_cv.notify_one();
}
/// until the order thread has done what pred says; false: timed out
template <class P>
bool ot_wait_until(P pred, uint64_t timeout_ns) {
    std::unique_lock lk(ot_mu);
    ot_waiters++;
    bool ok = true;
    WaitScope wait_scope(WS_OT_DONE);   // (DECOUPLE: the stall watch's site)
    if (timeout_ns >= (1ull << 50)) ot_done_cv.wait(lk, pred);
    else ok = ot_done_cv.wait_for(lk, std::chrono::nanoseconds((int64_t)timeout_ns), pred);
    ot_waiters--;
    return ok;
}
bool ot_behind() {
    uint64_t pushed_seq;
    {
        std::lock_guard lk(ot_mu);
        pushed_seq = ot_seq_pushed;
    }
    return ot_seq_done.load(std::memory_order_acquire) < pushed_seq;
}
/// every job handed over before this call done (not on the order thread itself)
void ot_join_all(int site) {
    if (!order_thread_on() || ot_self) return;
    uint64_t want;
    {
        std::lock_guard lk(ot_mu);
        want = ot_seq_pushed;
    }
    if (ot_seq_done.load(std::memory_order_acquire) >= want) return ot_note(site, 0, false);
    const int64_t t0 = ot_now();
    ot_wait_until([want] { return ot_seq_done.load(std::memory_order_acquire) >= want; }, UINT64_MAX);
    const int64_t d = ot_now() - t0;
    ot_note(site, d, true);
    static const bool log_each = getenv("RX_VK_ORDER_LOG") && atoi(getenv("RX_VK_ORDER_LOG")) != 0;
    static std::atomic<int> logged{0};
    if (log_each && logged++ < 60) logf("vk: order thread: %s waited %.2f ms for every job handed over", kOtSite[site], d / 1e6);
}
/// (PIPE2) a CPU readback the ring does not serve. In the replay inline, the reading thread's own submits had been replayed by now
/// (on it), while the other threads' were being replayed beside it (OoT's main thread reads while the PT replays the frame before):
/// so it waits for the submissions this thread handed over (RX_VK_ORDER_RB_JOIN=1; the default 5 is that, and the last whole frame's jobs for the 0x3980 culling results); =2: every job handed over (all threads'),
/// =0: none. RX_VK_ORDER_LOG=1: the first 60 reads that waited, by range
void ot_join_readback(uint64_t gpu, uint64_t size) {
    // (PIPE2) RX_VK_ORDER_RB_JOIN=<0..5> (5): what a CPU readback waits for with the order thread: nothing, this thread's jobs, all jobs, all jobs for a range with write-backs (3), this thread's jobs and all jobs for the 0x3980 culling results (4), this thread's jobs and the last whole frame's jobs for them (5)
    static const int mode = getenv("RX_VK_ORDER_RB_JOIN") ? atoi(getenv("RX_VK_ORDER_RB_JOIN")) : 5;
    // (PIPE2) RX_VK_ORDER_LOG=1: the order thread's joins one by one (the first 60 readbacks that waited)
    static const bool log_each = getenv("RX_VK_ORDER_LOG") && atoi(getenv("RX_VK_ORDER_LOG")) != 0;
    if (ot_self || !mode) return;
    if (mode == 2) return ot_join_all(OT_READBACK);
    // (FLASH2) =3: a range the GPU's write-backs have covered before (any page of it) waits for every job handed over, as =2: its
    // writer may be a submission of another thread, whose write-back is registered only when the order thread replays it. The ranges
    // no write-back ever covered wait for this thread's jobs only, as =1
    // (FLASH2) =4 (the default): only the 0x3980 culling results (R4, the lights and the ground fog), when the ring does not serve them, wait for every
    // job handed over: the audit named them as the one range read before a writer of another thread's submission was replayed
    if (mode == 4 && size == 0x3980) return ot_join_all(OT_READBACK);
    // (FLASH2) =5 (the default): the 0x3980 culling results wait for what the inline replay had at this read and no more: the game alternates
    // two buffers, so the one read in frame f was written in frame f-1 and all of f-1's jobs end with its present. The read waits until the order
    // thread has done up to the newest present handed over (and this thread's own jobs), not for the frame in progress's submissions as =4 does
    // (it cost the 3050 10-14 fps). The ring's R4 class (RX_VK_RB_R4=1) gave these values at a fixed lag of 3 and made the plants pop: off
    if (mode == 5 && size == 0x3980) {
        // (FLASH2, RX_VK_ORDER_R4_LEARN=0 off) the writer is not the end of the frame but its place in it: the order thread notes where in its
        // frame (jobs since the frame's start) the job that binds a 0x3980 range for writing is (ot_note_r4_writer, at the binding), and the
        // read waits for that place in the last whole frame (the largest of the last 16 frames', and 2 more for a registration between); the end of
        // the frame (the present's job) as long as none is learned
        static const bool learn = !getenv("RX_VK_ORDER_R4_LEARN") || atoi(getenv("RX_VK_ORDER_R4_LEARN")) != 0;
        uint64_t want, prev;
        {
            std::lock_guard lk(ot_mu);
            want = ot_present_sub, prev = ot_present_seq_prev;
        }
        const uint64_t n = ot_r4_n.load(std::memory_order_acquire);
        bool placed = false;
        if (learn && n && prev) {
            uint64_t d = 0;
            for (uint64_t i = 0; i < std::min<uint64_t>(n, 16); i++) d = std::max(d, ot_r4_since[i].load(std::memory_order_relaxed));
            if (d && prev + d + 2 < want) want = prev + d + 2, placed = true;
        }
        static std::atomic<int64_t> st_placed{0};
        st_placed += placed;
        // (RX_VK_ORDER_R4_OWN=1: also this thread's own jobs, as flash2c did: the main thread's submissions of the frame in progress, which the
        // buffer read was not written by: it made a quarter of the reads wait 3.6 ms)
        static const bool own = getenv("RX_VK_ORDER_R4_OWN") && atoi(getenv("RX_VK_ORDER_R4_OWN")) != 0;
        if (own) want = std::max(want, ot_my_seq);
        static std::atomic<int64_t> reads{0}, waits{0}, wait_ns{0}, worst_ns{0};
        int64_t d = 0;
        if (ot_seq_done.load(std::memory_order_acquire) < want) {
            const int64_t t0 = ot_now();
            ot_wait_until([want] { return ot_seq_done.load(std::memory_order_acquire) >= want; }, UINT64_MAX);
            d = ot_now() - t0;
            ot_note(OT_READBACK, d, true);
            waits++, wait_ns += d;
            int64_t w = worst_ns.load();
            while (d > w && !worst_ns.compare_exchange_weak(w, d)) {}
        } else {
            ot_note(OT_READBACK, 0, false);
        }
        if (++reads % 1200 == 0) {   // (about every 600 frames: two reads a frame)
            const int64_t n = waits.exchange(0), ns = wait_ns.exchange(0);
            logf("vk: order thread: the 0x3980 culling results' reads wait for the last whole frame's jobs: %lld of 1200 waited, %.2f ms each, worst %.2f ms; "
                 "%lld of 1200 only up to the writer's place in the frame",
                 (long long)n, n ? ns / (double)n / 1e6 : 0.0, worst_ns.exchange(0) / 1e6, (long long)st_placed.exchange(0));
        }
        return;
    }
    if (mode == 3) {
        bool ever = false;
        memory_writeback_value(host->gpu_guest(gpu), size, &ever);
        if (ever) return ot_join_all(OT_READBACK);
    }
    const uint64_t want = ot_my_seq;
    if (ot_seq_done.load(std::memory_order_acquire) >= want) return ot_note(OT_READBACK, 0, false);
    const int64_t t0 = ot_now();
    ot_wait_until([want] { return ot_seq_done.load(std::memory_order_acquire) >= want; }, UINT64_MAX);
    const int64_t d = ot_now() - t0;
    ot_note(OT_READBACK, d, true);
    static std::atomic<int> logged{0};
    if (log_each && logged++ < 60) logf("vk: order thread: readback %#llx +%#llx waited %.2f ms for this thread's jobs", (unsigned long long)gpu, (unsigned long long)size, d / 1e6);
}
/// (FLASH2) the order thread, replaying a job, binds a 0x3980 range for writing (vk_memory.cpp gpu_buffer_bind): the job's place in its frame is noted
}   // namespace
// (declared in vk_internal.h: vk_memory.cpp calls it, so it lives outside the file-local namespace)
void ot_note_r4_writer() {
    if (!ot_self) return;
    const uint64_t i = ot_r4_n.fetch_add(1, std::memory_order_acq_rel);
    ot_r4_since[i % 16].store(ot_cur_since.load(std::memory_order_relaxed), std::memory_order_relaxed);
}
// ---- (ORDER2) RX_VK_ORDER_R4_MAP=<first game frame>:<frames> (logging only, default off): where the readbacks' writers sit in the
// order thread's work and when the game reads them, for a window of game frames (rb_clock): each order-thread job (kind, value, queue,
// place in its frame, when it was handed over and run), each written binding of an R4/R5/R6-sized range (the program, the job it was
// recorded in, the thread, how far into the job), each CPU read of those ranges (the order thread's progress, the first words). With
// RX_VK_ORDER_R4_DUMP=<dir>: every R4 read's 0x3980 bytes in the window to <dir>/r4_<frame>_<guest>_<n>.bin
std::atomic<int64_t> r4map_job_t0{0};
std::atomic<uint64_t> ot_cur_job{0};   // (ORDER2: the job the order thread is replaying, its sequence number; RX_VK_RB_EARLY's slots are tagged with it)
uint64_t ot_current_job() { return ot_cur_job.load(std::memory_order_relaxed); }
uint64_t ot_rb_target() {
    std::lock_guard lk(ot_mu);
    return ot_present_sub;
}
uint64_t ot_rb_done() { return ot_seq_done.load(std::memory_order_acquire); }
bool ot_on() { return order_thread_on(); }
/// (ORDER2) what the order thread is on now, for a read that waits long: the job (kind, value, queue place in its frame, ms in it), the jobs queued
void ot_describe_now(char* out, size_t cap) {
    size_t queued;
    uint64_t pushed;
    {
        std::lock_guard lk(ot_mu);
        queued = ot_jobs.size(), pushed = ot_seq_pushed;
    }
    const int64_t t0 = r4map_job_t0.load(std::memory_order_relaxed);
    snprintf(out, cap, "the order thread on job %llu (kind %d, value %llu, place %llu in its frame) for %.1f ms, done %llu, %zu jobs queued behind (pushed %llu)",
             (unsigned long long)ot_cur_job.load(), ot_cur_kind.load(), (unsigned long long)ot_cur_value.load(), (unsigned long long)ot_cur_since.load(),
             t0 ? (ot_now() - t0) / 1e6 : -1.0, (unsigned long long)ot_seq_done.load(), queued, (unsigned long long)pushed);
}
static bool r4map_window(int64_t* lo, int64_t* hi) {
    static int64_t a = -1, b = -1;
    static const bool on = [] {
        // (ORDER2) RX_VK_ORDER_R4_MAP=<first game frame>:<frames> (off; frames 30): logging only, the readbacks' writers in the order thread's jobs and the CPU's reads of them, for that window
        const char* e = getenv("RX_VK_ORDER_R4_MAP");
        if (!e || !*e) return false;
        long long x = 0, y = 30;
        if (sscanf(e, "%lld:%lld", &x, &y) < 1) return false;
        a = x, b = x + y;
        logf("vk: RX_VK_ORDER_R4_MAP: the readbacks' writers and reads logged for game frames %lld-%lld", (long long)a, (long long)b);
        return true;
    }();
    if (lo) *lo = a;
    if (hi) *hi = b;
    return on;
}
static bool r4map_now() {
    int64_t lo, hi;
    if (!r4map_window(&lo, &hi)) return false;
    const int64_t c = rb_clock.load(std::memory_order_relaxed);
    return c >= lo && c < hi;
}
void r4map_note_write(uint64_t guest, uint64_t size) {
    if (!r4map_now()) return;
    const int64_t t0 = r4map_job_t0.load(std::memory_order_relaxed);
    logf("vk: r4map write %#llx +%#llx prog %016llx clk %lld p %lld job v %llu since %llu %s at %.3f ms into the job (t %.3f)",
         (unsigned long long)guest, (unsigned long long)size, (unsigned long long)rbwho_prog, (long long)rb_clock.load(),
         (long long)presents_now, (unsigned long long)ot_cur_value.load(), (unsigned long long)ot_cur_since.load(),
         ot_self ? "order thread" : "other thread", t0 ? (ot_now() - t0) / 1e6 : -1.0, ot_now() / 1e6);
}
void r4map_job(int kind, uint64_t value, uint64_t queue, uint64_t seq, uint64_t since, int64_t queued_ns, int64_t t0, int64_t t1) {
    if (!r4map_now()) return;
    logf("vk: r4map job kind %d v %llu q %#llx seq %llu since %llu clk %lld p %lld: handed over t %.3f, run %.3f-%.3f (%.3f ms)", kind,
         (unsigned long long)value, (unsigned long long)queue, (unsigned long long)seq, (unsigned long long)since,
         (long long)rb_clock.load(), (long long)presents_now, queued_ns / 1e6, t0 / 1e6, t1 / 1e6, (t1 - t0) / 1e6);
}
void r4map_read(uint64_t gpu, uint64_t size, int64_t t_enter) {
    if (!r4map_now()) return;
    if (size != 0x3980 && size != 0x9b040 && size != 0x8b040 && size != 0x44b040 && size != 0x1b580) return;
    uint32_t w[8] = {};
    host->gpu_read(gpu, w, sizeof w);
    uint64_t pushed, psub;
    {
        std::lock_guard lk(ot_mu);
        pushed = ot_seq_pushed, psub = ot_present_sub;
    }
    const int64_t c = rb_clock.load();
    logf("vk: r4map read %#llx +%#llx clk %lld p %lld: done %llu pushed %llu present_sub %llu, %.3f ms in invalidate (t %.3f): %08x %08x %08x %08x %08x %08x %08x %08x",
         (unsigned long long)host->gpu_guest(gpu), (unsigned long long)size, (long long)c, (long long)presents_now,
         (unsigned long long)ot_seq_done.load(), (unsigned long long)pushed, (unsigned long long)psub, (ot_now() - t_enter) / 1e6, ot_now() / 1e6,
         w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    // (ORDER2) RX_VK_ORDER_R4_DUMP=<dir> (off): with RX_VK_ORDER_R4_MAP, every 0x3980 read's bytes in the window written to <dir>/r4_<frame>_<guest>_<n>.bin
    static const char* dir = getenv("RX_VK_ORDER_R4_DUMP");
    if (dir && *dir && size == 0x3980) {
        static std::atomic<int> n{0};
        std::vector<uint8_t> b(size);
        host->gpu_read(gpu, b.data(), size);
        char path[512];
        snprintf(path, sizeof path, "%s/r4_%lld_%llx_%d.bin", dir, (long long)c, (unsigned long long)host->gpu_guest(gpu), n++);
        if (FILE* f = fopen(path, "wb")) fwrite(b.data(), 1, b.size(), f), fclose(f);
    }
}
namespace {
bool ot_audit_on() {
    // (FLASH2) RX_VK_ORDER_RB_AUDIT=1 (logging only): after each CPU readback the ring does not serve, the game thread waits for every
    // job handed over before it and notes whether the range's write-back value moved (a "stale" read: the writer was another thread's
    // submission, not replayed when the read took its value). A line per stale read (200), a summary by guest range
    static const bool on = getenv("RX_VK_ORDER_RB_AUDIT") && atoi(getenv("RX_VK_ORDER_RB_AUDIT")) != 0;
    return on;
}
uint64_t ot_audit_begin(uint64_t gpu, uint64_t size, uint64_t* v0) {
    uint64_t want;
    {
        std::lock_guard lk(ot_mu);
        want = ot_seq_pushed;
    }
    *v0 = memory_writeback_value(host->gpu_guest(gpu), size, nullptr);
    return want;
}
void ot_audit_end(uint64_t want, uint64_t v0, uint64_t gpu, uint64_t size) {
    if (ot_self) return;
    const bool behind = ot_seq_done.load(std::memory_order_acquire) < want;
    if (behind) ot_wait_until([want] { return ot_seq_done.load(std::memory_order_acquire) >= want; }, UINT64_MAX);
    const uint64_t v1 = memory_writeback_value(host->gpu_guest(gpu), size, nullptr);
    struct Row { int64_t reads = 0, behind = 0, stale = 0; };
    static std::mutex mu;
    static std::map<std::pair<uint64_t, uint64_t>, Row> rows;   // (guest address, size)
    static int lines = 0;
    static int64_t total = 0;
    std::lock_guard lk(mu);
    Row& r = rows[{host->gpu_guest(gpu), size}];
    r.reads++, r.behind += behind;
    const bool stale = v1 != v0;
    r.stale += stale;
    if (stale && lines++ < 200)
        logf("vk: rb audit: STALE read present %lld guest %#llx +%#llx: write-back value %llu -> %llu after the order thread caught up (done %llu, fence %llu)",
             (long long)presents_now, (unsigned long long)host->gpu_guest(gpu), (unsigned long long)size, (unsigned long long)v0,
             (unsigned long long)v1, (unsigned long long)completed(), (unsigned long long)fence());
    if (++total % 3000 == 0) {
        for (const auto& [k, row] : rows)
            if (row.stale || row.reads >= 100)
                logf("vk: rb audit: guest %#llx +%#llx: %lld reads, %lld with the order thread behind, %lld stale", (unsigned long long)k.first,
                     (unsigned long long)k.second, (long long)row.reads, (long long)row.behind, (long long)row.stale);
    }
}
/// a fence wait (nvnSyncWait, nvnQueueFinish's) for value f: false when the game is to be told "not yet" (a poll, or the timeout
/// ran out while its submission waited for the order thread); *timeout_ns is what is left of the wait
bool ot_wait_for(uint64_t f, uint64_t* timeout_ns) {
    if (ot_self || ot_value_done.load(std::memory_order_acquire) >= f) return true;
    // (PIPE2) RX_VK_ORDER_POLL_JOIN=1: with the order thread, a fence poll waits for its submission's job (default: told not yet)
    static const bool poll_join = getenv("RX_VK_ORDER_POLL_JOIN") && atoi(getenv("RX_VK_ORDER_POLL_JOIN")) != 0;
    if (!*timeout_ns && !poll_join) return ot_note(OT_POLL, 0, false), false;
    const int64_t t0 = ot_now();
    const bool ok = ot_wait_until([f] { return ot_value_done.load(std::memory_order_acquire) >= f; }, *timeout_ns ? *timeout_ns : UINT64_MAX);
    const int64_t d = ot_now() - t0;
    ot_note(OT_FENCE, d, true);
    if (*timeout_ns && *timeout_ns < (1ull << 50)) *timeout_ns = (uint64_t)d >= *timeout_ns ? 0 : *timeout_ns - (uint64_t)d;
    return ok;
}
uint64_t ot_fence_q(uint64_t queue) {
    std::lock_guard so(submit_order_mu);
    const auto it = ot_q_last.find(queue);
    return it != ot_q_last.end() ? it->second : q_values.load();
}
void ot_submit(const uint64_t* handles, int n, uint64_t queue) {
    static std::once_flag watch;   // (stopped queues after hold_ms: as with the replay inline)
    std::call_once(watch, [] { std::thread(sync_watch).detach(); });
    static const bool capture = !getenv("RX_VK_SYNC_CAPTURE") || atoi(getenv("RX_VK_SYNC_CAPTURE")) != 0;
    Job j{JOB_SUBMIT};
    j.handles.assign(handles, handles + std::max(n, 0));
    j.queue = queue;
    jt_mark(11, 0);
    lag_bq_enter();   // (RX_VK_LAG_LOG)
    tl_ev("capture+");
    {
        WaitScope wait_scope(WS_CAPTURE_COPY);
        std::lock_guard so(submit_order_mu);   // (the capture, the noted waits and the value in the CPU's order, the job too)
        if (capture) memory_capture_submit();
        j.value = ++q_values;
        note_waits(handles, n, j.value);
        rb_note_value(j.value);
        lag_submit(j.value);
        if (queue) ot_q_last[queue] = j.value;
        ot_push(std::move(j));
    }
    tl_ev("capture-");
    jt_mark(12, 0);
}
void ot_present(const nvn_tex* t, const int crop[4]) {
    Job j{JOB_PRESENT};
    if (t) j.tex = *t, j.has_tex = true;
    if (crop) std::memcpy(j.crop, crop, sizeof j.crop), j.has_crop = true;
    {   // (at most RX_VK_ORDER_AHEAD presents handed over and not shown yet)
        std::unique_lock lk(ot_mu);
        if (ot_presents >= ot_ahead()) {
            const int64_t t0 = ot_now();
            ws_slot_ahead.store(ot_presents, std::memory_order_relaxed);   // (STUT3: the hitch line's "ahead")
            ot_waiters++;
            WaitScope wait_scope(WS_OT_SLOT);   // (DECOUPLE: the stall watch's site)
            ot_done_cv.wait(lk, [] { return ot_presents < ot_ahead(); });
            ot_waiters--;
            ot_note(OT_PRESENT_SLOT, ot_now() - t0, true);
        } else {
            ot_note(OT_PRESENT_SLOT, 0, false);
        }
    }
    std::lock_guard so(submit_order_mu);
    j.value = ++q_values;
    ot_push(std::move(j));
}
void ot_release_texture(const nvn_tex* t) {
    Job j{JOB_TEXTURE_RELEASED};
    j.tex = *t, j.has_tex = true;
    ot_push(std::move(j));
}
void ot_release_program(const nvn_prog* p) {
    Job j{JOB_PROGRAM_RELEASED};
    j.prog = *p;
    ot_push(std::move(j));
}
void submit_q(const uint64_t* handles, int n, uint64_t queue) {
    perf_parts::Scope perf_entry(perf_parts::t_render);   // (the renderer's entry on this thread: the summary's render part)
    tl_ev("submit+", queue, n);
    struct TlSub { ~TlSub() { tl_ev("submit-"); } } tl_sub;
    const int64_t feed_enter = feed_on() ? tl_now() : 0;   // (stream REPLAY2: the game's call reaches the replay)
    if (order_thread_on()) return ot_submit(handles, n, queue);   // (PIPE2: the capture here, the replay on the order thread)
    if (!async_on()) {
        std::unique_lock order(sync_order_mu, std::defer_lock);
        {
            WaitScope wait_scope(WS_LOCK_SUBMIT);
            order.lock();
        }
        tl_ev("submit-locked");
        FeedPass feed_submit(feed_enter);   // (stream REPLAY2: the capture and the queue's bookkeeping are part of the pass, run_submit's inside it)
        if (feed_enter) feed_lockwait_ns += tl_now() - feed_enter, feed_lockwait_n++;
        feed_set(mkwvk::feed::kCapture);
        ReplayPin pin;   // (the capture and the replay on the replay's core)
        // (the replay here is on the submitting thread, but the game's other threads go on writing their next frames: a pool
        // synced from guest memory later in the frame read those. The capture is taken here too)
        // (EvilOOT) on by default: without it every mirror sync read guest memory as it was at the replay, the game's later
        // frames. OoT's GPU culling alternates two list sets: every other frame its setup read the next frame's records,
        // counted into the other set, and the foliage, grass, characters and particles of that frame were never drawn.
        // With it the syncs take the submits' captures, as the console's GPU sees its memory. RX_VK_SYNC_CAPTURE=0: off.
        static const bool capture = !getenv("RX_VK_SYNC_CAPTURE") || atoi(getenv("RX_VK_SYNC_CAPTURE")) != 0;
        jt_mark(11, 0);
        lag_bq_enter();   // (RX_VK_LAG_LOG)
        tl_ev("capture+");
        if (capture) {
            WaitScope wait_scope(WS_CAPTURE_COPY);
            if (signal_capture_on()) {   // (stream R3: in the sequence with the CPU's signals' captures, and its waits noted)
                std::lock_guard so(submit_order_mu);
                memory_capture_submit();
                note_waits(handles, n);
            } else {
                memory_capture_submit();
            }
        }
        tl_ev("capture-");
        feed_set(mkwvk::feed::kQueue);   // (stream REPLAY2)
        jt_mark(12, 0);
        // (RX_VK_SUBMIT_DELAY_US=<us> (a test): a console's GPU starts later than this replay does. Does what a submission reads
        // arrive just after it, from the game's other threads?)
        static const int delay_us = getenv("RX_VK_SUBMIT_DELAY_US") ? atoi(getenv("RX_VK_SUBMIT_DELAY_US")) : 0;
        if (delay_us) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(delay_us);
            while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
        }
        if (sync_waits_on()) {
            static std::once_flag watch;
            std::call_once(watch, [] { std::thread(sync_watch).detach(); });
            std::vector<uint64_t> h(handles, handles + std::max(n, 0));
            const uint64_t value = ++q_values;
            rb_note_value(value);
            lag_submit(value);
            if (queue) {
                q_last[queue] = value;
                value_queue[value] = queue;
                while (value_queue.size() > 8192) value_queue.erase(value_queue.begin());
            }
            submit_job(h, value, queue);
            update_blocked();
            return;
        }
        return do_submit(handles, n);
    }
    std::lock_guard lk(submit_order_mu);
    memory_capture_submit();   // (the pages as they are now, on the game's thread: vk_memory.cpp)
    Job j{JOB_SUBMIT};
    j.handles.assign(handles, handles + std::max(n, 0));
    j.queue = queue;
    enqueue(std::move(j));
}
void submit(const uint64_t* handles, int n) {
    submit_q(handles, n, 0);
}
// ---- (stream R3) RX_VK_FRAMES_IN_FLIGHT=<k> (default 1: the present returns when the frame is replayed and shown, as before) ----
// With k > 1 the present is handed to a thread of its own (the frame's work whole, then the blit and the present, as present()
// does inline) and returns at once while fewer than k-1 earlier presents are still being replayed: the game's CPU phase of frame
// N+1 runs while frame N's heavy submission replays and the GPU draws it. The replay still starts frame N's stopped work only
// when the main thread has signalled it (that is where the heavy queue waits), so the frame is whole before it replays (Longshot
// 82886e89 found the lit scene drawn black for a frame without that, and gates its render thread so); the capture of its pages is
// taken at the submit, on the game's thread, before this hand-over. Needs HOS_PRESENT_NOWAIT=1 in the host (set with it) or the
// game's present poll holds the game for the frame's event
struct PresentJob {
    uint64_t upto = 0;   // (the newest submission handed over when the game presented: the frame's, the next frame's are not forced)
    nvn_tex tex;
    bool has_tex = false, has_crop = false;
    int crop[4] = {0, 0, 0, 0};
};
std::mutex pj_mu;
std::condition_variable pj_cv, pj_space;
std::deque<PresentJob> pj_jobs;
int pj_pending = 0;   // (handed over and not yet shown, the one in progress included)
int64_t pj_held_ns = 0, pj_held_n = 0;
void present_job_main() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk present");
    for (;;) {
        PresentJob j;
        {
            std::unique_lock lk(pj_mu);
            pj_cv.wait(lk, [] { return !pj_jobs.empty(); });
            j = std::move(pj_jobs.front());
            pj_jobs.pop_front();
        }
        if (signal_capture_on()) {   // (the frame whole before it is shown: the CPU's signal its work waits for, made by the main thread)
            static int64_t n_waited = 0, n_late = 0, n = 0;
            std::unique_lock lk(submit_order_mu);
            if (cpu_wait_open()) {
                n_waited++;
                if (!signal_cv.wait_for(lk, std::chrono::milliseconds(200), [] { return !cpu_wait_open(); })) n_late++;
            }
            if (++n % 600 == 0)
                logf("vk: presents after the CPU's signal (600): %lld waited for it, %lld let go after 200 ms; %lld signal captures so far",
                     (long long)n_waited, (long long)n_late, (long long)st_sig_caps), n_waited = n_late = 0;
        }
        {
            tl_ev("present-wait-lock");
            std::lock_guard order(sync_order_mu);
            tl_ev("present-locked");
            ReplayPin pin;
            drain(0, j.upto);   // (the frame's work whole before it is shown)
            tl_ev("present-drained");
            update_blocked();
            present_value = ++q_values;
            if (ubo_check_on()) ubo_check_frame();
            do_present(j.has_tex ? &j.tex : nullptr, j.has_crop ? j.crop : nullptr);
        }
        {
            std::lock_guard lk(pj_mu);
            pj_pending--;
        }
        pj_space.notify_all();
    }
}
/// hands the present over; false: not in this mode (the caller presents inline)
bool present_handed_over(const nvn_tex* t, const int crop[4]) {
    const int k = frames_in_flight();
    if (k <= 1 || async_on() || !sync_waits_on()) return false;
    static std::once_flag once;
    std::call_once(once, [k] {
        std::thread(present_job_main).detach();
        logf("vk: the present is handed to a thread of its own, %d frames in flight (RX_VK_FRAMES_IN_FLIGHT)", k);
    });
    PresentJob j;
    j.upto = q_values.load();
    if (t) j.tex = *t, j.has_tex = true;
    if (crop) std::memcpy(j.crop, crop, sizeof j.crop), j.has_crop = true;
    {
        std::unique_lock lk(pj_mu);
        const int64_t t0 = std::chrono::steady_clock::now().time_since_epoch().count();
        pj_space.wait(lk, [k] { return pj_pending < k; });
        pj_held_ns += std::chrono::steady_clock::now().time_since_epoch().count() - t0, pj_held_n++;
        pj_pending++;
        pj_jobs.push_back(std::move(j));
        if (pj_held_n % 600 == 0)
            logf("vk: presents handed over (600): the game's thread waited %.2f ms a present for a free slot; readback ring: %lld reads waited for "
                 "the replay to stage their frame (%.2f ms in all), %lld let go after 200 ms (totals)",
                 pj_held_ns / 1e6 / 600, (long long)st_rb_staged_waits.load(), st_rb_staged_wait_ns.load() / 1e6, (long long)st_rb_staged_late.load()),
                pj_held_ns = 0;
    }
    pj_cv.notify_one();
    return true;
}
void present(const nvn_tex* t, const int crop[4]) {
    present_pace_begin();   // (ARR1: the frame handed over on an even line at the limit; before the renderer's own part)
    struct PaceEnd { ~PaceEnd() { present_pace_end(); } } pace_end;
    perf_parts::Scope perf_entry(perf_parts::t_render);   // (the renderer's entry on this thread: the summary's render part)
    tl_at_present(presents_now);
    tl_ev("present+");
    struct TlPres { ~TlPres() { tl_ev("present-"); } } tl_pres;
    lag_present();   // (RX_VK_LAG_LOG)
    if (lag_on() && presents % 600 == 0) log_order_stats();
    memory_precopy_present();
    memory_cap_present();
    if (order_thread_on() && rb_fif_on()) rbring_meter_pace(rb_clock.load(std::memory_order_acquire));   // (FLICK1: the frame's meter reads first)
    if (rb_fif_on()) rb_clock.fetch_add(1, std::memory_order_release);   // (FIF1: the game's frame count)
    if (order_thread_on()) return ot_present(t, crop);   // (PIPE2: a job of the order thread)
    if (present_handed_over(t, crop)) return;
    if (!async_on()) {
        tl_ev("present-wait-lock");
        std::unique_lock order(sync_order_mu, std::defer_lock);
        {
            WaitScope wait_scope(WS_LOCK_PRESENT);
            order.lock();
        }
        tl_ev("present-locked");
        ReplayPin pin;   // (the frame's last replays and the present on the replay's core)
        if (sync_waits_on()) {
            {
                WaitScope wait_scope(WS_DRAIN);
                drain(0);   // (the frame's work whole before it is shown)
            }
            tl_ev("present-drained");
            update_blocked();
            present_value = ++q_values;
            if (ubo_check_on()) ubo_check_frame();
            return do_present(t, crop);
        }
        if (ubo_check_on()) ubo_check_frame();
        return do_present(t, crop);
    }
    Job j{JOB_PRESENT};
    if (t) j.tex = *t, j.has_tex = true;
    if (crop) std::memcpy(j.crop, crop, sizeof j.crop), j.has_crop = true;
    enqueue(std::move(j));
}
void ot_release_texture(const nvn_tex* t);   // (PIPE2)
void ot_release_program(const nvn_prog* p);
void texture_released_of(const nvn_tex* t) {
    if (!t) return;
    tex_pages_add(t, -1);
    if (order_thread_on()) return ot_release_texture(t);   // (PIPE2: in order with the submits handed over, the body below on that thread)
    texture_released_sync(t);
}
void texture_released_sync(const nvn_tex* t) {
    if (!async_on()) {
        // (PR 430: after the stopped work that may use it, when it goes on. The lock is held_mu, only while queues are
        // stopped: sync_order_mu, taken on every release, made the thread finalizing textures (OptimizeChangeBank) wait for whole
        // submissions being replayed under it, 45% of its time in Kokiri. A release just after the stopped work went on waits
        // for the next update_blocked: the next submit or present)
        if (hold_releases() && sync_waits_on() && blocked_n.load()) {
            {
                std::lock_guard hl(held_mu);
                held_tex_releases.push_back(*t);
            }
            if (++st_held_releases % 2000 == 1) logf("vk: releases kept for stopped work: %lld", (long long)st_held_releases.load());
            return;
        }
        sync_drain(1);   // (after the stopped work that may use it)
        return do_texture_released(t);
    }
    Job j{JOB_TEXTURE_RELEASED};
    j.tex = *t, j.has_tex = true;
    enqueue(std::move(j));
}
void program_released_locked(const nvn_prog* p) {
    if (!p) return;
    if (order_thread_on()) return ot_release_program(p);   // (PIPE2)
    program_released_sync(p);
}
void program_released_sync(const nvn_prog* p) {
    if (!async_on()) {
        if (hold_releases() && sync_waits_on() && blocked_n.load()) {   // (PR 430: as texture releases, on held_mu)
            {
                std::lock_guard hl(held_mu);
                held_prog_releases.push_back(*p);
            }
            st_held_releases++;
            return;
        }
        sync_drain(1);
        return do_program_released(p);
    }
    Job j{JOB_PROGRAM_RELEASED};
    j.prog = *p;
    enqueue(std::move(j));
}
// ---- texture and sampler registrations: in order with the submits ----
// A registration took effect at once, on the game's thread, while the replay recorded submits up to two presents
// older: the game, which registers the slots of its next frames as it builds them (sets of render targets at each
// dynamic-resolution step), had the frame being recorded sample the next ones' textures, of another size: its
// picture went to pieces below or above a line (edges clamped into stripes, the sky's or fog's colour, the shadows
// dark) for a frame, with the size changes (every few frames when the resolution swung). Now they are jobs, applied
// where the game made them among its submits, as finalized textures already were. RX_VK_REGISTER_AT_ONCE=1: as before.
bool register_at_once() {
    static const bool v = getenv("RX_VK_REGISTER_AT_ONCE") != nullptr;
    return v;
}
void ot_push(Job&& j);   // (PIPE2)
void register_texture_queued(int id, const nvn_tex* t, const nvn_view* v) {
    if ((!async_on() && !order_thread_on()) || register_at_once()) return register_texture_locked(id, t, v);
    if (id < 0 || id >= (1 << 20) || !t) return;
    t = (const nvn_tex*)descriptor_ok(t, sizeof(nvn_tex));
    if (!t) return;
    v = (const nvn_view*)descriptor_ok(v, sizeof(nvn_view));
    Job j{JOB_REGISTER_TEXTURE};
    j.id = id, j.tex = *t;
    if (v) j.view = *v, j.has_view = true;
    if (order_thread_on()) return ot_push(std::move(j));
    enqueue(std::move(j));
}
void event_signal_queued(uint64_t gpu, uint32_t value) {
    tl_ev("cpu-signal", gpu, value);
    if (!async_on()) {
        if (signal_capture_on()) {   // (stream R3: its place in the capture sequence, and its capture where a queue waits for it)
            std::lock_guard so(submit_order_mu);
            const bool meets = signal_meets(gpu, value);
            if (memory_capture_signal(gpu, value, meets)) {
                if (meets) st_sig_caps++;
                if (watch_kick_on()) SetEvent(watch_kick_event());
                signal_cv.notify_all();
                return;
            }
        }
        std::lock_guard lk(ev_cpu_mu);
        ev_cpu_pending.emplace_back(gpu, value);
        ev_cpu_any.store(true, std::memory_order_release);
        if (watch_kick_on()) SetEvent(watch_kick_event());
        return;   // (sync_watch or the next submit lets the stopped ones on: not this thread, ~1.7 ms a frame of the critical path)
    }
    Job j{JOB_EVENT_SIGNAL};
    j.ev_gpu = gpu, j.ev_value = value;
    enqueue(std::move(j));
}
void register_sampler_queued(int id, const nvn_samp_par* p) {
    if ((!async_on() && !order_thread_on()) || register_at_once()) return register_sampler(id, p);
    if (id < 0 || id >= (1 << 12) || !p) return;
    p = (const nvn_samp_par*)descriptor_ok(p, sizeof(nvn_samp_par));
    if (!p) return;
    Job j{JOB_REGISTER_SAMPLER};
    j.id = id, j.samp = *p;
    if (order_thread_on()) return ot_push(std::move(j));
    enqueue(std::move(j));
}
uint64_t fence() { return async_on() || sync_waits_on() ? q_values.load() : pushed.load(); }
uint64_t get_pushed() { return fence(); }

// (a parallel replay's segments) each recording's init command pool and buffer: made with RX_VK_PARALLEL only (par_threads
// is the process's), last in replay_start, which runs once a process. All or none: a failure gives back what was made and
// the start fails, as with the recordings' other pools. Kept as long as the device, like those
void init_pools_destroy() {
    for (Recording& r : recordings) {
        if (r.init_pool) vkDestroyCommandPool(dev.device, r.init_pool, nullptr);   // (its command buffer with it)
        r.init_pool = VK_NULL_HANDLE, r.init = VK_NULL_HANDLE;
    }
}
bool init_pools_make(const VkCommandPoolCreateInfo& pi) {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    for (Recording& r : recordings) {
        VkCommandPool pool = VK_NULL_HANDLE;   // (the outputs are kept only on success)
        VkCommandBuffer cb = VK_NULL_HANDLE;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &pool) != VK_SUCCESS) {
            init_pools_destroy();
            return false;
        }
        r.init_pool = ai.commandPool = pool;
        if (vkAllocateCommandBuffers(dev.device, &ai, &cb) != VK_SUCCESS) {
            init_pools_destroy();
            return false;
        }
        r.init = cb;
    }
    return true;
}

} // namespace
int64_t rb_frame_now() { return rb_fif_on() ? rb_clock.load(std::memory_order_acquire) : presents_now; }
int64_t rb_tag_for(uint64_t value) {
    if (!rb_fif_on()) return presents_now;
    const RbValueTag& s = rb_value_tags[value & 1023];
    const int64_t tag = s.tag.load(std::memory_order_relaxed);
    return s.value.load(std::memory_order_acquire) == value ? tag : rb_clock.load(std::memory_order_acquire);
}
/// A read at game frame c may be handed entries up to tag c - lag: they are all staged once the replay has shown present number
/// (c - lag + 1) (tag t belongs to the frame ended by present t + 1). Waits for that, 200 ms at most; counted
void rb_wait_staged(int64_t c, unsigned lag) {
    if (!rb_fif_on()) return;
    const int64_t need = c - (int64_t)lag + 1;
    if (presents_now >= need) return;
    const int64_t t0 = std::chrono::steady_clock::now().time_since_epoch().count();
    bool ok = false;
    while (std::chrono::steady_clock::now().time_since_epoch().count() - t0 < 200000000ll) {
        if (presents_now >= need) {
            ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    st_rb_staged_waits.fetch_add(1), st_rb_staged_wait_ns.fetch_add(std::chrono::steady_clock::now().time_since_epoch().count() - t0);
    if (!ok) st_rb_staged_late.fetch_add(1);
}


/// (longshot d12ddf69b, Jer9, #1833) A recording's upload command buffer ended, submitted, waited for and begun again in place (vk_texture.cpp
/// upload_chunk_flush, RX_VK_ASTC_CHUNK_MPX): a big ASTC upload goes to the GPU in bounded submissions, none of them past Windows' 2 s TDR.
/// false: cur is not the upload buffer of a recording not yet submitted (a segment's init, say): nothing was done. The submit takes the
/// queue as the early pre-sync one does (held submits first); it signals nothing, and the recording's own fence, reset after the wait,
/// is its. The pool is the recording's own upload pool, which only this recording's recording thread uses
bool replay_flush_upload(VkCommandBuffer cur) {
    if (!cur) return false;
    Recording* r = nullptr;
    if (rec_cur && rec_cur->upload == cur && !rec_cur->submitted) {
        r = rec_cur;
    } else {
        for (Recording& slot : recordings) {
            if (slot.upload == cur && !slot.submitted) {
                r = &slot;
                break;
            }
        }
    }
    if (!r) return false;
    full_barrier(cur, "barrier (upload chunk)");
    const VkResult end_res = vkEndCommandBuffer(cur);
    if (end_res != VK_SUCCESS) {
        static int failures;
        if (failures++ < 8) logf("vk: upload chunk end failed (%d)", (int)end_res);
        if (end_res == VK_ERROR_DEVICE_LOST) device_lost();
    } else {
        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = cur;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &cbi;
        late_fix_wait_unlocked();   // (TICK-060: as the other senders)
        VkResult sub_res = VK_SUCCESS;
        {
            std::lock_guard lk(dev.present_mu);
            queue_flush_locked();
            PROF(PROF_QSUBMIT);
            sub_res = vkQueueSubmit2(dev.queue, 1, &si, r->fence);
        }
        if (sub_res != VK_SUCCESS) {
            static int failures;
            if (failures++ < 8) logf("vk: upload chunk submit failed (%d)", (int)sub_res);
            if (sub_res == VK_ERROR_DEVICE_LOST) device_lost();
        } else {
            const VkResult w = vkWaitForFences(dev.device, 1, &r->fence, VK_TRUE, UINT64_MAX);
            if (w != VK_SUCCESS) {
                static int failures;
                if (failures++ < 8) logf("vk: upload chunk wait failed (%d)", (int)w);
                if (w == VK_ERROR_DEVICE_LOST) device_lost();
                std::lock_guard lk(dev.present_mu);
                vkQueueWaitIdle(dev.queue);
            }
            if (vkResetFences(dev.device, 1, &r->fence) == VK_ERROR_DEVICE_LOST) device_lost();
        }
    }
    if (vkResetCommandPool(dev.device, r->upload_pool, 0) == VK_ERROR_DEVICE_LOST) device_lost();
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(r->upload, &bi) == VK_ERROR_DEVICE_LOST) device_lost();
    diag_cb_role(r->upload, 'U');
    return true;
}

bool replay_start() {
    menu_init();
    if (!memory_init() || !vma_init(instance_proc())) return false;
    VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo tsi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    tsi.pNext = &ti;
    if (vkCreateSemaphore(dev.device, &tsi, nullptr, &timeline) != VK_SUCCESS) return false;
    if (vkCreateSemaphore(dev.device, &tsi, nullptr, &batch_tl) != VK_SUCCESS) batch_tl = VK_NULL_HANDLE;
    if (vkCreateSemaphore(dev.device, &tsi, nullptr, &rec_timeline) != VK_SUCCESS) rec_timeline = VK_NULL_HANDLE;
    lag_set_timelines([]() -> uint64_t { return completed(); },   // (RX_VK_LAG_LOG: the thread that stamps the GPU's completions)
                      []() -> uint64_t {
                          uint64_t v = 0;
                          if (rec_timeline) vkGetSemaphoreCounterValue(dev.device, rec_timeline, &v);
                          return v;
                      },
                      [](uint64_t value) -> uint64_t {
                          std::lock_guard mk(rec_map_mu);
                          const auto it = value_rec.find(value);
                          return it != value_rec.end() ? it->second : 0;
                      },
                      [](uint64_t tl_next, uint64_t rec_next, uint64_t timeout_ns) {
                          VkSemaphore s[2] = {timeline, rec_timeline};
                          uint64_t v[2] = {tl_next, rec_next};
                          VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                          wi.flags = VK_SEMAPHORE_WAIT_ANY_BIT;
                          wi.semaphoreCount = rec_timeline ? 2 : 1;
                          wi.pSemaphores = s;
                          wi.pValues = v;
                          vkWaitSemaphores(dev.device, &wi, timeout_ns);
                      });
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = dev.queue_family;
    pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    int slot = 0;
    for (Recording& r : recordings) {
        r.slot = slot++;
        VkFenceCreateInfo rfi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(dev.device, &rfi, nullptr, &r.fence) != VK_SUCCESS) return false;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &r.pool) != VK_SUCCESS) return false;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &r.upload_pool) != VK_SUCCESS) return false;
        ai.commandPool = r.pool;
        ai.commandBufferCount = 1;
        vkAllocateCommandBuffers(dev.device, &ai, &r.cmd);
        ai.commandPool = r.upload_pool;
        vkAllocateCommandBuffers(dev.device, &ai, &r.upload);
        vkAllocateCommandBuffers(dev.device, &ai, &r.tail);
    }
    ai.commandBufferCount = 1;
    for (Frame& f : frames) {
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &f.pool) != VK_SUCCESS) return false;
        ai.commandPool = f.pool;
        vkAllocateCommandBuffers(dev.device, &ai, &f.cmd);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(dev.device, &fi, nullptr, &f.done);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(dev.device, &si, nullptr, &f.acquired);
        VkFenceCreateInfo fa{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};   // (TICK-053: the acquire's fence, unsignalled)
        if (vkCreateFence(dev.device, &fa, nullptr, &f.acq) != VK_SUCCESS) f.acq = VK_NULL_HANDLE;
    }
    if (par_threads() >= 2 && !init_pools_make(pi)) return false;   // (last: nothing after it fails and leaves them made)
    logf("vk: replay ready (%s; push descriptors %s (%u), extended dynamic state 3 %s, custom border colours %s)",
         dev.offscreen ? "offscreen" : "window", dev.push_descriptor ? "yes" : "no", dev.max_push_descriptors,
         dev.eds3_blend ? "yes" : "no", dev.custom_border_color ? "yes" : "no");
    return true;
}

/// (hookshot) The host's camera jitter (nx2/oot_jitter.py, host/rx_backend.c): the scene's size while a temporal upscaler
/// draws, NVIDIA DLSS or AMD FSR 4 (vk_temporal.cpp) or AMD FSR 3.1 (vk_fsr3_inputs.cpp), whichever it is (one at a time: the
/// Upscaler row); 0, no jitter, otherwise
int jitter_option(int id) {
    const int axis = id - HOS_OPT_DLSS_JITTER_W;
    const uint32_t d = temporal_jitter_size(axis);
    return (int)(d ? d : fsr3_inputs::jitter_size(axis));
}

/// (HeyListen, v0.4.4, RX_VK_RELEASE_HINT=0 turns the hint off: the host gives its core up for every release) Whether a texture's or a
/// program's release called now would wait: the replay not asynchronous (its release drains the stopped queues under sync_order_mu
/// and takes replay_mu, behind a whole submission being replayed) and one of the two locks held at this moment. The host
/// (host/rx_backend.c release_gives_core) gives its thread's virtual core up around the call only then: with an RX 580's slow pipeline
/// compiles OptimizeChangeBanc held a core for 2-2.5 s inside these (issue 67), and releases are thousands a load, so a call
/// with the locks free must not pay a give-up. A best-effort look: a lock taken just after it is waited for with the core held
static int release_may_wait() {
    static const bool hint = !getenv("RX_VK_RELEASE_HINT") || atoi(getenv("RX_VK_RELEASE_HINT")) != 0;
    if (!hint) return 1;
    if (async_on()) return 0;   // (a job queued: nothing waited for here)
    if (order_thread_on()) return 0;   // (PIPE2: a job of the order thread too)
    if (!sync_order_mu.mu.try_lock()) return 1;
    sync_order_mu.mu.unlock();
    if (!replay_mu.try_lock()) return 1;
    replay_mu.unlock();
    return 0;
}
int caches_save_at_exit(uint32_t budget_ms);   // (vk_draw.cpp, STUT3)
void fill_replay_table(MkwVkRenderer& t) {
    t.save_caches = caches_save_at_exit;
    t.nvn_release_may_wait = release_may_wait;
    t.stats = stats;
    t.nvn_submit = submit;
    t.nvn_submit_q = submit_q;
    t.nvn_fence_q = fence_q;
    t.nvn_fence = fence;
    t.nvn_pushed = get_pushed;
    t.nvn_replayed = get_replayed;
    t.nvn_wait = wait;
    t.wait_writebacks_reading = wait_writebacks_reading;
    t.nvn_finish = finish_game;
    t.nvn_present = present;
    t.nvn_register_texture = register_texture_queued;
    t.nvn_event_signal = event_signal_queued;
    t.option = [](int id) -> int {   // (3: the fixed path's scale in 1/10000, vk_menu.cpp; DLAA: full scale, vk_dlss.cpp)
        if (id == 11) return opts.stick_dead_zone;
        if (id == HOS_OPT_CHEAT_HEARTS) return menu_heart_protection();
        if (id == HOS_OPT_CHEAT_FLIGHT) return menu_player_flight();
        if (id == HOS_OPT_CHEAT_ACTION) return menu_take_cheat_action();
        if (id == HOS_OPT_CHEAT_CAMERA) return menu_free_camera();
        if (id == HOS_OPT_HDR_NATIVE) return hdr_game_native();
        if (id == HL_OPT_HDR_TONEMAP) return scene_tonemap_on();   // (HeyListen, after Longshot ddb156df: vk_opt_ids.h)
        if (id == HOS_OPT_HDR_PEAK) return std::clamp(opts.hdr_peak, 400, 10000);
        if (id == HOS_OPT_HDR_WHITE) return std::clamp(opts.hdr_white, 80, 500);
        if (id == HOS_OPT_DISCORD) return opts.discord != 0;
        if (id == HL_OPT_SKIP_TITLE) return opts.skip_title != 0;
        if (id == HL_OPT_PROMPTS) return opts.prompts;   // (host/prompts.c: the Button prompts row, live)
        if (id == HL_OPT_HANDHELD) return menu_handheld_now();   // (host/nn_applet.c: a dock or an undock while the game runs)
        if (id == HL_OPT_SPRINT) return opts.sprint;   // (host/nn_hid.c, host/oot_sprint.c)
        if (id == HL_OPT_VOLUME) return std::clamp(opts.volume, 0, 200);   // (after Hookshot 2c87e357: host/nn_audio.c; 200, issue #146)
        if (id == HL_OPT_HUD_LAYOUT) return opts.hud_layout;
        if (id == HL_OPT_VSYNC_MODE) return opts.vsync_mode;
        if (id == HL_OPT_FIRST_PERSON) return opts.first_person != 0;   // (host/hos_main.c, host/nn_hid.c)
        if (id == HL_OPT_PACE_STEP_NS) return pace_step_ns();   // (host/nn_vi.c realtime_step: HL_PRESENT_PACE=4)
        if (id >= HL_OPT_PACE_FREE_NS && id < HL_OPT_PACE_FREE_NS + 4) return pace_free_ns(id - HL_OPT_PACE_FREE_NS + 1);   // (host/nn_vi.c, the window acquire)
        return id == 0 ? opts.realtime : id == 1 ? menu_is_open() : id == 2 ? resolution_auto() && !temporal_full_scale() : id == 3 ? (temporal_full_scale() ? 10000 : resolution_scale()) : id == 4 ? opts.pad_background : id == 5 ? opts.text_speed : id == 6 ? opts.mouse_native :
               id == 7 ? opts.mouse_sens : id == 8 ? opts.mouse_invert : id == 9 ? opts.rumble : id == 16 ? opts.invert_cam_x : id == 17 ? opts.invert_cam_y : id == HOS_OPT_GYRO ? opts.gyro : id == HOS_OPT_GYRO_SENS_X ? opts.gyro_sens_x : id == HOS_OPT_GYRO_SENS_Y ? opts.gyro_sens_y : id == HOS_OPT_GYRO_INV_X ? opts.gyro_inv_x : id == HOS_OPT_GYRO_INV_Y ? opts.gyro_inv_y : id == HOS_OPT_GYRO_DEADZONE ? opts.gyro_deadzone :
               id == HOS_OPT_DLSS_JITTER_W || id == HOS_OPT_DLSS_JITTER_H || id == HOS_OPT_DLSS_JITTER_PHASES ? jitter_option(id) :
               id == HL_OPT_FPS_LIMIT ? menu_fps_limit() : id == HL_OPT_BASE_LIMIT ? menu_base_fps() : id == HL_OPT_FRAMEGEN_MULT ? (framegen_on() && framegen_now() >= 2 ? framegen_now() : 1) : id == HL_OPT_VRR_CAP ? vrr_fps_cap() : 0;   // (HeyListen: the frame rate limit, the multiplier it is shared with and the VRR row's cap, host/nn_vi.c; vk_opt_ids.h)
    };
    t.option_set = menu_option_set;
    t.nvn_register_sampler = register_sampler_queued;
    t.nvn_set_texture_pool_size = set_texture_pool_size;
    t.nvn_texture_released = texture_released_of;
    t.nvn_program_released = program_released_locked;
    t.nvn_read_texels = read_texels;
    t.nvn_write_texels = write_texels;
    t.nvn_invalidate = invalidate;
    t.nvn_pool_created = memory_pool_created;
    t.guest_imported = memory_guest_imported;
    t.nvn_vmap_changing = vmap_changing;
    t.nvn_texture_created = texture_created_of;
}

std::atomic<bool> par_active{false};
namespace {
struct alignas(64) ParCounts {   // (TICK-052: one cache line a thread)
    std::atomic<int64_t> locks{0}, wait_ns{0};
};
constexpr int kParCountSlots = 32;
ParCounts par_counts[kParCountSlots];
std::atomic<int> par_count_next{0};
int par_count_slot() {
    static thread_local int slot = par_count_next.fetch_add(1, std::memory_order_relaxed) % kParCountSlots;
    return slot;
}
} // namespace
void par_counts_add(int64_t locks, int64_t wait_ns) {
    ParCounts& c = par_counts[par_count_slot()];
    // (only this thread writes its slot, so a load and a store: no locked add. Two threads sharing a slot past 32 lose a count)
    c.locks.store(c.locks.load(std::memory_order_relaxed) + locks, std::memory_order_relaxed);
    if (wait_ns) c.wait_ns.store(c.wait_ns.load(std::memory_order_relaxed) + wait_ns, std::memory_order_relaxed);
}
void par_counts_sum(int64_t* locks, int64_t* wait_ns) {
    int64_t l = 0, w = 0;
    for (const ParCounts& c : par_counts) l += c.locks.load(std::memory_order_relaxed), w += c.wait_ns.load(std::memory_order_relaxed);
    *locks = l, *wait_ns = w;
}

// ---- (TICK-052) RX_VK_PARLOCK_STATS=1: where the recording threads take ParLock, how long they wait for it and hold it, and
// what a segment's draws cost by their place in it (blocks of 32), logged every 240 parallel command buffers. A diagnostic: it
// adds two clock reads to every taking ----
bool par_stats_on = [] { const char* e = getenv("RX_VK_PARLOCK_STATS"); return e && atoi(e) != 0; }();
namespace {
constexpr int kParSites = 128, kParBlocks = 10;
struct ParSite {
    std::atomic<uint64_t> key{0};
    const char* file = nullptr;
    unsigned line = 0;
    std::atomic<int64_t> n{0}, wait_ns{0}, waited{0}, hold_ns{0};
};
ParSite par_sites[kParSites];
struct ParBlock {
    std::atomic<int64_t> draws{0}, ns{0}, locks{0};
};
ParBlock par_blocks[kParBlocks];
thread_local int par_seg_draw = -1;     // (draws begun in the thread's segment; -1: not in one)
thread_local int64_t par_block_t0 = 0, par_block_locks = 0;
thread_local int64_t par_first_draw = 0, par_last_draw = 0;
std::atomic<int64_t> par_parts[6];   // (setup, lead, draws, tail, finish ns; segments)
void par_block_close(int draws) {
    if (par_seg_draw <= 0 || draws <= 0) return;
    const int b = std::min((par_seg_draw - 1) / 32, kParBlocks - 1);
    par_blocks[b].draws.fetch_add(draws, std::memory_order_relaxed);
    par_blocks[b].ns.fetch_add(par_now_ns() - par_block_t0, std::memory_order_relaxed);
    par_blocks[b].locks.fetch_add(par_block_locks, std::memory_order_relaxed);
}
} // namespace
int par_stats_site(const char* file, unsigned line) {
    par_block_locks++;
    const uint64_t key = ((uint64_t)(uintptr_t)file ^ (uint64_t)line << 48) | 1;
    for (uint32_t i = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 57), n = 0; n < (uint32_t)kParSites; n++, i = (i + 1) % kParSites) {
        uint64_t k = par_sites[i].key.load(std::memory_order_acquire);
        if (k == key) return (int)i;
        if (!k) {
            static std::mutex mu;
            std::lock_guard lk(mu);
            k = par_sites[i].key.load(std::memory_order_acquire);
            if (k && k != key) continue;
            if (!k) {
                par_sites[i].file = file, par_sites[i].line = line;
                par_sites[i].key.store(key, std::memory_order_release);
            }
            return (int)i;
        }
    }
    return -1;
}
void par_stats_note(int site, int64_t wait_ns, int64_t hold_ns, bool released) {
    if (site < 0) return;
    ParSite& s = par_sites[site];
    if (released) s.n.fetch_add(1, std::memory_order_relaxed), s.hold_ns.fetch_add(hold_ns, std::memory_order_relaxed);
    if (wait_ns) s.waited.fetch_add(1, std::memory_order_relaxed), s.wait_ns.fetch_add(wait_ns, std::memory_order_relaxed);
}
void par_stats_segment(bool begin) {
    if (!par_stats_on) return;
    if (!begin) {
        if (par_seg_draw > 0) par_block_close((par_seg_draw - 1) % 32 + 1);
        par_seg_draw = -1;
        return;
    }
    par_seg_draw = 0;
    par_block_t0 = par_now_ns(), par_block_locks = 0;
}
void par_stats_segment_parts(int64_t t0, int64_t ta, int64_t tc, int64_t t1) {
    if (!par_stats_on) return;
    const int64_t fd = par_first_draw ? par_first_draw : tc, ld = par_last_draw ? par_last_draw : tc;
    par_parts[0].fetch_add(ta - t0), par_parts[1].fetch_add(fd - ta), par_parts[2].fetch_add(ld - fd);
    par_parts[3].fetch_add(tc - ld), par_parts[4].fetch_add(t1 - tc), par_parts[5].fetch_add(1);
    par_first_draw = par_last_draw = 0;
}
void par_stats_draw() {
    if (!par_stats_on || par_seg_draw < 0) return;
    par_last_draw = par_now_ns();
    if (!par_first_draw) par_first_draw = par_last_draw;
    if (par_seg_draw > 0 && par_seg_draw % 32 == 0) {
        par_block_close(32);
        par_block_t0 = par_now_ns(), par_block_locks = 0;
    }
    par_seg_draw++;
}
namespace {
std::atomic<int64_t> par_why_n[PW_COUNT];
}
void par_why(int kind) {
    if (kind >= 0 && kind < PW_COUNT && par_stats_on && par_active.load(std::memory_order_relaxed)) par_why_n[kind].fetch_add(1, std::memory_order_relaxed);
}
void par_stats_log() {
    if (!par_stats_on) return;
    {
        static const char* names[PW_COUNT] = {"bind written", "bind no page", "bind page stale", "bind page range", "bind mirror state",
                                              "bind sync epoch", "bind sync segment", "bind past the pool's end", "view new", "view version", "view destroyed",
                                              "touch by view", "touch by slot", "slot new", "slot other handle", "slot version",
                                              "slot destroyed", "touch: not uploaded", "touch: a later segment's upload",
                                              "touch: not checked this submission"};
        char w[1400];
        int n = 0;
        for (int k = 0; k < PW_COUNT; k++)
            n += snprintf(w + n, sizeof w - n, "%s %s %.1f", k ? "," : "", names[k], par_why_n[k].exchange(0) / 240.0);
        logf("vk: parallel replay, why the lookups went to the lock, a command buffer:%s", w);
    }
    struct Row { int64_t n, waited, wait, hold; const char* file; unsigned line; };
    std::vector<Row> rows;
    for (ParSite& s : par_sites)
        if (s.key.load(std::memory_order_acquire)) {
            Row r{s.n.exchange(0), s.waited.exchange(0), s.wait_ns.exchange(0), s.hold_ns.exchange(0), s.file, s.line};
            if (r.n) rows.push_back(r);
        }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.wait + a.hold > b.wait + b.hold; });
    char line[1600];
    int n = 0;
    for (size_t i = 0; i < rows.size() && i < 14 && n < (int)sizeof line - 140; i++) {
        const char* f = rows[i].file;
        for (const char* q = f; *q; q++)
            if (*q == '/' || *q == 92) f = q + 1;
        n += snprintf(line + n, sizeof line - n, "%s %s:%u %.1f (waited %.1f, %.3f ms; held %.3f ms)", i ? "," : "", f, rows[i].line,
                      rows[i].n / 240.0, rows[i].waited / 240.0, rows[i].wait / 240e6, rows[i].hold / 240e6);
    }
    logf("vk: parallel replay, the lock by place, a command buffer: taken (waited, waiting ms; held ms):%s", n ? line : " none");
    n = 0;
    for (int b = 0; b < kParBlocks && n < (int)sizeof line - 80; b++) {
        const int64_t d = par_blocks[b].draws.exchange(0), ns = par_blocks[b].ns.exchange(0), lk = par_blocks[b].locks.exchange(0);
        if (d)
            n += snprintf(line + n, sizeof line - n, "%s %d-%d: %.2f us (%.2f locks)", n ? "," : "", b * 32,
                          b == kParBlocks - 1 ? 9999 : b * 32 + 31, ns / 1e3 / (double)d, (double)lk / (double)d);
    }
    logf("vk: parallel replay, a draw by its place in its segment:%s", n ? line : " none");
    {
        int64_t v[6];
        for (int k = 0; k < 6; k++) v[k] = par_parts[k].exchange(0);
        const double segs = v[5] ? (double)v[5] : 1.0;
        logf("vk: parallel replay, a segment in parts (ms): set up %.3f, before its first draw %.3f, its draws %.3f, from its last "
             "draw on %.3f, ended %.3f (%.0f segments)", v[0] / segs / 1e6, v[1] / segs / 1e6, v[2] / segs / 1e6, v[3] / segs / 1e6,
             v[4] / segs / 1e6, (double)v[5]);
    }
}
std::recursive_mutex& par_mutex() {
    return par_mu;
}
int64_t par_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool replay_tex_storage_in(uint64_t gpu, uint64_t size) { return tex_pages_any(gpu, size); }

/// (PIPE2) the host's event polls (nvnEventGetValue): the jobs handed to the order thread done first; 1: there were some to wait for
int order_join_ext() {
    if (!order_thread_on() || !ot_behind()) return 0;
    ot_join_all(OT_EVENT);
    return 1;
}
int order_behind_ext() { return order_thread_on() && ot_behind() ? 1 : 0; }

/// (heylisten) the GPU's own time so far, ns (the performance summary's per-frame GPU time, perf_report.cpp)
int64_t gpu_time_ns() { return st_gpu_ns; }

/// (heylisten) the read-backs' waits for the GPU so far, ns (the summary's readback cause and its gpu_wait part,
/// perf_report.cpp): the CPU reads of GPU results waiting for their write-back, invalidate above
int64_t readback_wait_ns() { return st_rb_wait_ns.load(std::memory_order_relaxed); }
/// (STUT3, the hitch log) since the call before: every thread's ms in a present slot's wait (RX_VK_ORDER_AHEAD), for the order thread's
/// done marks, for a recording slot (the slot ring: the GPU giving a recording back), on the GPU timeline (wait_value) and in the
/// order thread's idle wait; and the presents ahead when the last present-slot wait began (-1: no such wait)
void wait_frame_take(double* slot, double* done, double* ring, double* value, double* idle, int* ahead) {
    const auto take = [](int s) { return ws_frame_ns[s].exchange(0, std::memory_order_relaxed) / 1e6; };
    *slot = take(WS_OT_SLOT), *done = take(WS_OT_DONE), *ring = take(WS_SLOT), *value = take(WS_VALUE), *idle = take(WS_OT_IDLE);
    *ahead = ws_slot_ahead.exchange(-1, std::memory_order_relaxed);
}
int64_t readback_worst_take(char* label, size_t cap) {
    std::lock_guard lk(rb_worst_mu);
    const int64_t ns = rb_worst_ns;
    if (label && cap) snprintf(label, cap, "%s", ns ? rb_worst_label : "");
    rb_worst_ns = 0;
    return ns;
}

} // namespace mkwvk

// (PIPE2) resolved by host/rx_backend.c if present (outside MkwVkRenderer, whose header is in the shader caches' stamp): the host's
// event polls wait for the order thread's jobs handed over before them (RX_VK_ORDER_THREAD); behind: whether there are any
extern "C"
#ifdef _WIN32
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
int mkwvk_order_join(void) {
    return mkwvk::order_join_ext();
}
extern "C"
#ifdef _WIN32
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
int mkwvk_order_behind(void) {
    return mkwvk::order_behind_ext();
}
