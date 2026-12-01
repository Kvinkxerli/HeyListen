// Copyright (C) 2026 Sacrappy
// The replay's timeline signals (stream DECOUPLE, docs/research/decouple-cross-frame.md section 4.9). The timeline's value V means:
// every submission up to V is recorded whole and its GPU work done. A recording's end signals the highest value it can say that of:
// the newest value recorded whole (done_max), below the oldest submission stopped at an event wait, and (with RX_VK_ORDER_THREAD)
// below a present handed over and not recorded yet. The order thread runs the jobs behind a present it holds for the CPU's signal
// (PIPE4); their values are higher than the present's, so without the last bound they signalled past it, and the present's own
// signal then went BACK on the timeline (a timeline signal must rise: the driver took the lower value). A late fix deferred
// meanwhile (RX_VK_LATE_DEFER: its value at or below the highest signal sent) then waited for a value the timeline had gone back
// below, with every recording held behind the fix: the PC 3050's load hang (matrix82 kO1, mO3; matrix97, 5 starts in 20).
// The pure rule, with no Vulkan: tests/test_timeline_order.py.
#pragma once
#include <algorithm>
#include <cstdint>

namespace timeline_order {

/// The value a recording's end may signal: done_max, below oldest_stopped (UINT64_MAX: none stopped) and below held_present
/// (0: none; a present handed over to the order thread and not recorded yet)
inline uint64_t signal_at(uint64_t done_max, uint64_t oldest_stopped, uint64_t held_present) {
    uint64_t at = oldest_stopped == UINT64_MAX ? done_max : std::min(done_max, oldest_stopped - 1);
    if (held_present) at = std::min(at, held_present - 1);
    return at;
}
/// Whether a signal of `at` moves the timeline on: only a value above the last one sent (a timeline never goes back)
inline bool signal_moves(uint64_t at, uint64_t signaled) { return at > signaled; }
/// (FLASH1) The last resort of a late fix's wait (vk_replay.cpp late_fix_wait_unlocked): apply the fix as it is, its value not reached.
/// Only with the order thread (the only replay whose timeline could stop below a value already sent: section 4.9) and only once the
/// GPU's progress (the timeline's completed value) has stood still for `limit_ns`: a slow GPU that is still working through the
/// values before it (the 5700U at 10 fps: 2 s is 20 frames) keeps waiting, as before the net, and its fix lands whole. Inline the
/// wait goes on as it did before DECOUPLE3 (applied "as it is", the fix's late slots kept the submit's copy: a wrong frame)
inline bool late_fix_gives_up(bool order_thread, int64_t ns_without_progress, int64_t limit_ns) {
    return order_thread && ns_without_progress > limit_ns;
}

/// (HANG2, RX_VK_WAIT_NET) Whether a wait for the timeline value `v` that ran 250 ms without it may be served by a signal sent from the CPU:
/// the order thread on and idle (nothing queued, nothing held or handed over and not done), no queue stopped at an event wait, nothing
/// held back in a batch, the timeline below v, every signal sent already reached (none pending: a host signal above a pending one would
/// put the timeline back) and v recorded whole (done_max). The recordings behind a present the order thread held signal below it while
/// pushed and done_max rise to their own values; with no recording after, nothing sends the rest: the main PC's load that never ended
struct NetState {
    bool order_thread = false, ot_idle = false, holding = false, held_present = false, stopped_queues = false, batch_held = false;
    uint64_t completed = 0, last_signal_sent = 0, done_max = 0;
};
inline bool wait_net_catches(const NetState& n, uint64_t v) {
    if (!v || !n.order_thread || !n.ot_idle || n.holding || n.held_present || n.stopped_queues || n.batch_held) return false;
    if (n.completed >= v || n.last_signal_sent > n.completed || n.last_signal_sent >= v) return false;
    return n.done_max >= v;
}

/// (HANG3) The order thread's stall watch writes every thread's stack into the log (hang_stacks_to_log) twice at most in a run: when the
/// stall has lasted 3 s (the watch's first line) and once more when it has lasted 30 s, so a stall that recovers (4 s in the report's
/// first one) and one that does not both leave their stacks, with no flood
inline bool stall_stacks_due(int64_t stalled_ns, int dumps_done) {
    return (dumps_done == 0 && stalled_ns >= 3000000000ll) || (dumps_done == 1 && stalled_ns >= 30000000000ll);
}

}   // namespace timeline_order
