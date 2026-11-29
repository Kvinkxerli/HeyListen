# Copyright (C) 2026 Sacrappy

"""RX_VK_CHECKPOINTS's marker watch (issue 14): the AMD buffer markers scanned, and a GPU stuck for the stall time reported
once, before any reset, with no submission coming back. gpu/vk/vk_draw.cpp's MarkerScan, marker_scan and MarkerStall,
compiled alone against a marker buffer of the test's own."""
import argparse
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()

    draw = (ROOT / "gpu/vk/vk_draw.cpp").read_text(encoding="utf-8")
    start, end = draw.index("struct MarkerScan {"), draw.index("double marker_stall_seconds() {")
    ring = draw[draw.index("std::atomic<uint64_t> reach_seen[1 << 16];"):draw.index("// ---- end of the ring ----")]
    work = draw[draw.index("/// What a marker's work is, for the report"):draw.index("thread_local uint64_t fallback_payload_address")]
    flags = draw[draw.index("// (what kind of mesh draw the thread's latest marker is"):draw.index("/// What a marker's work is, for the report")]
    report = draw[draw.index("void buffer_markers_report() {"):draw.index("/// (issue 14) The markers read while")]
    shape = draw[draw.index("constexpr uint8_t kCpKnown"):draw.index("Checkpoint checkpoints[1 << 16];")]
    registry = draw[draw.index("// ---- RX_VK_CHECKPOINTS=2 (RADEON1): the command buffers"):draw.index("void set_checkpoint(VkCommandBuffer cmd")]
    report2 = draw[draw.index("// (RADEON1, RX_VK_CHECKPOINTS=2) The markers in the order the queue got them"):draw.index("// (the markers the GPU reached whose earlier work never finished")]
    stage = draw[draw.index("uint32_t checkpoint_mask_bits() {"):draw.index("// (RX_VK_CHECKPOINTS=ext: the extension on")]   # (RADEON2: the mask and stage helpers)
    fixture = r'''
#include "checkpoint_mask.h"
#include <cstdlib>
namespace cpmask = mkwvk::cpmask;
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <string>
#include <vector>
#include <cstdarg>
#include <mutex>
#include <tuple>
#include <unordered_map>
typedef void* VkCommandBuffer;
uint64_t texture_frame_no() { return 7; }
std::string logged;
void logf(const char* f, ...) {
    char t[1024];
    va_list a;
    va_start(a, f);
    vsnprintf(t, sizeof t, f, a);
    va_end(a);
    logged += t, logged += "\n";
}
std::atomic<uint32_t> checkpoint_n{0};
uint32_t words[2 << 16];
volatile uint32_t* marker_words = words;
''' + stage + shape + "Checkpoint checkpoints[1 << 16];\nthread_local uint32_t checkpoint_last = 0;\n" + ring + flags + work + draw[start:end] + "int checkpoint_level_value();\n" + registry + report2 + report + r'''
// (marker s reached: its top-of-pipe word; finished: its bottom-of-pipe word, all the work before it done)
void reach(uint32_t s) { words[2 * ((s - 1) & 0xFFFF)] = s; }
void finish(uint32_t s) { reach(s), words[2 * ((s - 1) & 0xFFFF) + 1] = s; }

int main() {
    putenv((char*)"RX_VK_CHECKPOINTS=2");
    MarkerStall w;
    w.stall_s = 2.0;
    // (no markers: nothing under way, never a stall)
    for (double t = 0; t < 10; t += 0.25) assert(!w.step(marker_scan(), t));

    // (ten recorded and sent, four finished, the fifth's work stuck)
    checkpoint_n = 10;
    for (uint32_t s = 1; s <= 10; s++) reach(s);
    for (uint32_t s = 1; s <= 4; s++) finish(s);
    MarkerScan m = marker_scan();
    assert(m.done == 4 && m.last_done == 4 && m.pending == 6 && m.n == 10);
    assert(!w.step(m, 10.0));   // (four more finished than before: progress, the clock starts)
    assert(!w.step(marker_scan(), 11.0) && !w.step(marker_scan(), 11.9));
    // (the CPU records twenty more the GPU never reaches: not progress)
    checkpoint_n = 30;
    assert(marker_scan().pending == 6);
    assert(w.step(marker_scan(), 12.1));   // (2.1 s: the stall, reported)
    assert(!w.step(marker_scan(), 12.5) && !w.step(marker_scan(), 20.0));   // (once a stall)

    // (marker 5 finishes: progress, and the watch is armed again)
    finish(5);
    assert(!w.step(marker_scan(), 21.0));
    assert(!w.step(marker_scan(), 22.9));
    assert(w.step(marker_scan(), 23.1));

    // (all of them finished: nothing under way, no stall however long)
    for (uint32_t s = 1; s <= 30; s++) finish(s);
    for (double t = 24; t < 40; t += 0.25) assert(!w.step(marker_scan(), t));

    // (the oldest finished ones pushed out of the 65535 as markers are recorded: fewer finished is not progress)
    MarkerStall v;
    v.stall_s = 2.0;
    MarkerScan a{100, 100, 1, 200}, b{90, 100, 1, 300};
    assert(!v.step(a, 0.0) && !v.step(b, 1.0) && v.step(b, 2.5));

    // (past the ring's wrap: marker 70000 in slot 70000 - 1 & 0xFFFF, a slot's older marker not taken for it)
    for (auto& x : words) x = 0;
    checkpoint_n = 70000;
    finish(70000 - 65536);   // (an old marker in the slot 70000 shares: not marker 70000)
    reach(70000);
    m = marker_scan();
    assert(m.done == 0 && m.pending == 1 && m.last_done == 0);

    // (when the watch first saw a marker reached: a look at 5000 ms stamps the ones reached then, and the report counts from it)
    for (auto& x : words) x = 0;
    checkpoint_n = 10;
    for (uint32_t s = 1; s <= 3; s++) reach(s);
    marker_scan(5000);
    reach(4);
    marker_scan(5300);                         // (4 first seen a look later)
    marker_scan(6000);                         // (a later look does not move a time already taken)
    assert(marker_seen_text(1, 8200) == "reached 3.2 s ago");
    assert(marker_seen_text(4, 8200) == "reached 2.9 s ago");
    assert(marker_seen_text(5, 8200) == "not seen reached");   // (never reached)
    assert(marker_seen_text(1 + 65536, 8200) == "not seen reached");   // (the slot holds marker 1, not its successor)
    assert(marker_seen_text(1, 5000 + 7) == "reached 0.0 s ago");
    {
        for (auto& c : reach_seen) c = 0;
        uint32_t wrapped = 0xFFFFFF00u;
        marker_scan(wrapped);
        assert(marker_seen_text(1, wrapped + 2500) == "reached 2.5 s ago");   // (across the 32-bit wrap)
    }

    // (what the work is, for the report)
    Checkpoint k{};
    assert(checkpoint_work_text(k).empty());   // (unknown: nothing printed)
    k.shape = 'x', k.a = 64, k.b = 2, k.c = 1;
    assert(checkpoint_work_text(k) == ", 64 x 2 x 1 groups");
    k.shape = 'n';
    assert(checkpoint_work_text(k) == ", groups read from GPU memory");
    k.shape = 'E', k.a = 36000, k.b = 3;
    assert(checkpoint_work_text(k) == ", 36000 indices x 3 instances");
    k.shape = 'V', k.a = 6, k.b = 1;
    assert(checkpoint_work_text(k) == ", 6 vertices x 1 instances");
    k.shape = 'M', k.a = 5, k.b = 1, k.c = 1;
    assert(checkpoint_work_text(k) == ", mesh 5 x 1 x 1 groups");
    k.shape = 'I', k.a = 12;
    assert(checkpoint_work_text(k) == ", indirect, up to 12 records");
    // (mesh draws: told apart by their flags, and labelled as mesh, not as a plain draw)
    Checkpoint md{};
    md.kind = 'd', md.shape = 'N', md.a = 40;
    assert(std::string(checkpoint_label(md)) == "INDIRECT MESH draw of program");
    assert(checkpoint_work_text(md) == ", mesh indirect, up to 40 records");   // (flags not noted: nothing claimed)
    md.flags = kCpKnown | kCpTask | kCpCount | kCpConverted;
    assert(checkpoint_work_text(md) == ", mesh indirect, up to 40 records (task+mesh), count read from GPU memory, records converted");
    md.flags = kCpKnown;
    assert(checkpoint_work_text(md) == ", mesh indirect, up to 40 records (mesh only)");
    md.shape = 'M', md.a = 3, md.b = 1, md.c = 1, md.flags = kCpKnown | kCpTask;
    assert(std::string(checkpoint_label(md)) == "MESH draw of program");
    assert(checkpoint_work_text(md) == ", mesh 3 x 1 x 1 groups (task+mesh)");
    md.shape = 'F';
    assert(std::string(checkpoint_label(md)) == "fallback MESH draw of program");
    md.shape = 'E';
    assert(std::string(checkpoint_label(md)) == "draw of program");
    Checkpoint cv{};
    cv.kind = 's', cv.shape = 'C', cv.a = 42, cv.b = 16;
    assert(std::string(checkpoint_label(cv)).find("CONVERSION fill") != std::string::npos);
    assert(checkpoint_work_text(cv) == ", 42 records, stride 16");
    cv.kind = 'y';
    assert(std::string(checkpoint_label(cv)).find("CONVERSION copy") != std::string::npos);
    Checkpoint dp{};
    dp.kind = 'c';
    assert(std::string(checkpoint_label(dp)) == "dispatch of program");
    dp.kind = 'i';
    assert(std::string(checkpoint_label(dp)) == "INDIRECT dispatch of program");

    // (checkpoint_flags: onto the thread's latest marker only, and not onto a slot the ring has since taken for another marker)
    for (auto& x : words) x = 0;
    checkpoint_n = 0;
    for (auto& c : checkpoints) c = Checkpoint{};
    checkpoints[0] = {1, 5, 1, 'd', 'N', 0, 40, 0, 0};
    checkpoint_last = 1;
    checkpoint_flags(true, true, false);
    assert(checkpoints[0].flags == (kCpKnown | kCpTask | kCpCount));
    checkpoint_last = 1 + 65536;   // (the ring went round: that entry is marker 1's)
    checkpoint_flags(false, false, true);
    assert(checkpoints[0].flags == (kCpKnown | kCpTask | kCpCount));
    checkpoint_last = 0;
    checkpoint_flags(false, false, true);   // (no marker: nothing)
    assert(checkpoints[0].flags == (kCpKnown | kCpTask | kCpCount));

    // (the report: a stuck GPU with a mesh draw, a conversion and a dispatch queued behind what it reached)
    for (auto& x : words) x = 0;
    for (auto& c : checkpoints) c = Checkpoint{};
    checkpoint_n = 20;
    const char kinds[] = {'d', 'd', 'd', 'd', 'd', 'd', 'd', 'd', 'd', 'd', 's', 'y', 'd', 'c', 'c', 'd', 'd', 'd', 'd', 'd'};
    for (uint32_t s = 1; s <= 20; s++) checkpoints[s - 1] = {0xABC0 + s, 7, s, kinds[s - 1], 'E', 0, 12, 3, 0};
    checkpoints[12] = {0xAAA, 7, 13, 'd', 'N', kCpKnown | kCpTask, 42, 0, 0};   // (marker 13: an indirect mesh draw)
    checkpoints[10].shape = 'C', checkpoints[11].shape = 'C';
    for (uint32_t s = 1; s <= 8; s++) finish(s);
    reach(9), reach(10);   // (reached, earlier work unfinished)
    logged.clear();
    buffer_markers_report();
    assert(logged.find("RUNNING after: marker 8") != std::string::npos);
    assert(logged.find("queued, never reached: markers 11..20 (10)") != std::string::npos);
    assert(logged.find("queued: marker 11 (indirect-mesh CONVERSION fill, arguments at") != std::string::npos);
    assert(logged.find("queued: marker 13 (INDIRECT MESH draw of program 0000000000000aaa, mesh indirect, up to 42 records (task+mesh)") != std::string::npos);
    assert(logged.find("queued: marker 14 (dispatch of program") != std::string::npos);
    assert(logged.find("work queued behind it (11..20): ") != std::string::npos);
    assert(logged.find("1 x INDIRECT MESH draw of program") != std::string::npos);
    assert(logged.find("2 x dispatch of program") != std::string::npos);
    assert(logged.find("work in the 600 markers before the stuck point (1..8)") != std::string::npos);
    // (nothing queued: said so)
    for (uint32_t s = 1; s <= 20; s++) reach(s);
    logged.clear();
    buffer_markers_report();
    assert(logged.find("queued, never reached: none") != std::string::npos);
    // (RX_VK_CHECKPOINTS=2: the markers in the order the queue got their command buffers in, not the order they were numbered in:
    // buffer 2 was recorded after buffer 1 but submitted before it; it finished, and buffer 1 stopped at its second marker)
    for (auto& x : words) x = 0;
    for (auto& k : checkpoints) k = Checkpoint{};
    {
        std::lock_guard<std::mutex> lk(diag_mu);
        diag_cb_n = 2;
        diag_cbs[1] = DiagCb{1, 'M', 7, 2, 2, true};
        diag_cbs[2] = DiagCb{2, 'U', 7, 1, 2, true};
    }
    checkpoints[0] = Checkpoint{0x1, 7, 1, 'd', 0, 0, 0, 0, 0, 1, 1};
    checkpoints[1] = Checkpoint{0x2, 7, 2, 'c', 0, 0, 0, 0, 0, 1, 2};
    checkpoints[2] = Checkpoint{0x3, 7, 3, 'B', 0, 0, 0, 0, 0, 2, 1};
    checkpoints[3] = Checkpoint{0x4, 7, 4, 'e', 0, 0, 0, 0, 0, 2, 2};
    checkpoint_n = 4;
    finish(3), finish(4), finish(1), reach(2);
    logged.clear();
    buffer_markers_report2(1, 4);
    assert(logged.find("-- command buffer #2, role U, submission 1") != std::string::npos);
    assert(logged.find("-- command buffer #1, role M, submission 2") != std::string::npos);
    assert(logged.find("vk:   >R- marker 2 cb #1 pos 2: dispatch of program") != std::string::npos);
    assert(logged.find("vk:    RD marker 3 cb #2 pos 1: BARRIER") != std::string::npos);
    assert(logged.find("marker 3 cb #2") < logged.find("marker 1 cb #1") && logged.find("marker 1 cb #1") < logged.find("marker 2 cb #1"));
    assert(logged.find("the last 2 submitted command buffers") != std::string::npos);
    assert(logged.find("submission 2: cb #1 role M frame 7: 2 markers, 2 reached, 1 finished") != std::string::npos);
    // (all finished: the GPU is past the last marker)
    finish(2);
    logged.clear();
    buffer_markers_report2(1, 4);
    assert(logged.find("every marker of a submitted command buffer finished") != std::string::npos);
    puts("ok");
}
'''
    with tempfile.TemporaryDirectory(prefix="marker-stall-") as tmp:
        work = Path(tmp)
        source, exe = work / "fixture.cpp", work / "fixture"
        source.write_text(fixture, encoding="utf-8")
        subprocess.run([args.cxx, "-std=c++17", "-I", str(ROOT / "gpu/vk"), str(source), "-o", str(exe)], check=True)
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
        assert out.strip() == "ok", out
    print("PASS: the buffer markers' scan, a stall reported once after its time, again after progress, none with nothing "
          "under way, and the ring's wrap")


if __name__ == "__main__":
    main()
