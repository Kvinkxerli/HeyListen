# Copyright (C) 2026 Sacrappy
"""The net under the replay's waits for a timeline value (HANG2, gpu/vk/timeline_order.h wait_net_catches, vk_replay.cpp wait_value).

The main PC, 28 Nov: with the order thread on, a load never ended: the game's MovieOperateThread sat in wait_value for ever (an
unbounded wait on the GPU timeline) with the order thread idle. The recordings run behind a held present signal below it while pushed
and done_max rise to their own values; the present signals its own value; the rest waits for the next recording, which never came.

A small program checks the decision with no GPU: the sequence (a present held, the jobs behind it recorded, the present, nothing after)
leaves the timeline below `pushed` and the net sends the missing value; it does not while work is queued, a present is held, a queue is
stopped, a batch is held, the GPU has signals to reach, the value is not recorded whole yet, or the timeline is there; sent once, the
wait is served and a second slice finds nothing to send. And, by the text, that wait_value waits in slices, counts, logs, names its caller
and prints its waiters in the order thread's watch, that RX_VK_WAIT_NET=0 is the old unbounded wait, that every later signal takes the
CPU's catch-up as its floor, and that RX_VK_TEST_CAP_SIGNAL makes the defect on purpose.

python -I -B tests/test_wait_net.py --cxx <compiler>
"""
import argparse
import subprocess
import tempfile
from pathlib import Path

RUN_ALL_ARGS = ["--cxx", "{cxx}"]
ROOT = Path(__file__).resolve().parents[1]

CPP = r'''
#include "timeline_order.h"
#include <cstdio>
#include <algorithm>
static int fails;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
using namespace timeline_order;
constexpr uint64_t kNone = UINT64_MAX;
int main() {
    // the sequence of the hang: submissions up to 9 whole, a present (10) taken and held, jobs 11..14 recorded behind it, the present
    uint64_t done_max = 9, signaled = 9, held = 10, timeline = 9;
    for (uint64_t value = 11; value <= 14; value++) {
        done_max = std::max(done_max, value);
        const uint64_t at = signal_at(done_max, kNone, held);
        if (signal_moves(at, signaled)) signaled = at, timeline = at;
    }
    CHECK(timeline == 9 && signaled == 9);   // capped below the held present
    held = 0;
    timeline = signaled = 10;                // the present's own value
    const uint64_t pushed = 14;
    CHECK(timeline < pushed && done_max == 14);   // the stuck state: nothing will signal 14
    NetState n;
    n.order_thread = n.ot_idle = true;
    n.completed = timeline, n.last_signal_sent = signaled, n.done_max = done_max;
    CHECK(wait_net_catches(n, pushed));
    // not while anything is in flight or unfinished
    { NetState m = n; m.order_thread = false; CHECK(!wait_net_catches(m, pushed)); }
    { NetState m = n; m.ot_idle = false; CHECK(!wait_net_catches(m, pushed)); }
    { NetState m = n; m.holding = true; CHECK(!wait_net_catches(m, pushed)); }
    { NetState m = n; m.held_present = true; CHECK(!wait_net_catches(m, pushed)); }
    { NetState m = n; m.stopped_queues = true; CHECK(!wait_net_catches(m, pushed)); }
    { NetState m = n; m.batch_held = true; CHECK(!wait_net_catches(m, pushed)); }
    { NetState m = n; m.last_signal_sent = 12; CHECK(!wait_net_catches(m, pushed)); }   // the GPU has signals to reach: working
    { NetState m = n; m.done_max = 13; CHECK(!wait_net_catches(m, pushed)); }          // 14 is not recorded whole yet
    { NetState m = n; m.completed = 14; m.last_signal_sent = 14; CHECK(!wait_net_catches(m, pushed)); }   // the timeline is there
    CHECK(!wait_net_catches(n, 0));
    // sent once: the wait is served, and the next recording's signal does not repeat the value (the floor is what was sent)
    uint64_t sent_by_net = 0;
    if (wait_net_catches(n, pushed)) sent_by_net = pushed, n.completed = pushed, n.last_signal_sent = pushed;
    CHECK(sent_by_net == 14 && !wait_net_catches(n, pushed));
    const uint64_t at = signal_at(done_max, kNone, 0);   // the next recording, nothing held
    CHECK(at == 14 && !signal_moves(at, std::max(signaled, sent_by_net)));   // 14 is not signalled twice
    CHECK(signal_moves(at, signaled));                                        // (it would have been, without the floor)
    std::printf("PASS\n");
    return fails;
}
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cxx", default="c++")
    args = parser.parse_args()
    fails = []
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "t.cpp"
        exe = Path(td) / "t.exe"
        src.write_text(CPP)
        r = subprocess.run([args.cxx, "-std=c++17", "-I", str(ROOT / "gpu/vk"), str(src), "-o", str(exe)], capture_output=True, text=True)
        if r.returncode:
            fails.append("compile: " + r.stderr[:600])
        else:
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            print(r.stdout.strip())
            if r.returncode or "PASS" not in r.stdout:
                fails.append("the decision's checks failed")
    text = (ROOT / "gpu/vk/vk_replay.cpp").read_text()
    for needle, why in [
        ("vkWaitSemaphores(dev.device, &wi, 250000000ull)", "wait_value waits in slices of 250 ms"),
        ("wait_net_catch(v, who);", "an unserved slice asks the net"),
        ('wait_value(pushed.load(), "finish")', "finish names itself"),
        ('wait_value(v, "invalidate")', "the invalidate read-back names itself"),
        ("vkSignalSemaphore(dev.device, &si)", "the missing signal is sent from the CPU"),
        ("note_signal_sent(v);", "the CPU's signal is noted among those sent"),
        ("tl_signal_sent.load(std::memory_order_acquire))) && !test_cap_suppress()", "a recording's signal takes the CPU's catch-up as its floor"),
        ("value waiters:", "the order thread's watch prints the waiters"),
        ('getenv("RX_VK_WAIT_NET")', "RX_VK_WAIT_NET is read"),
        ('getenv("RX_VK_TEST_CAP_SIGNAL")', "RX_VK_TEST_CAP_SIGNAL makes the defect on purpose"),
        ("vkWaitSemaphores(dev.device, &wi, UINT64_MAX);", "RX_VK_WAIT_NET=0 keeps the unbounded wait"),
        ("std::try_to_lock", "the net takes the present lock without waiting"),
    ]:
        if needle not in text:
            fails.append("vk_replay.cpp lacks: " + why)
    if fails:
        print("FAIL: " + "; ".join(fails))
        raise SystemExit(1)
    print("PASS: the net's decision, and the wiring")


if __name__ == "__main__":
    main()
