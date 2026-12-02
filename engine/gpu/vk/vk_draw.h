// Copyright (C) 2026 Sacrappy

// Draws and dispatches (vk_draw.cpp).
#pragma once
#include <string>
#include <atomic>

#include <memory>
#include <vector>

#include "vk_internal.h"
#include "vk_state.h"

namespace mkwvk {
/// Something other than the draw path pushed or bound descriptors in the recording (its next push is whole)
void descriptors_disturbed();

/// A graphics pipeline as hookshot_pipelines.bin keeps it (the precompile's notes): what built it
struct PipeNote {
    uint64_t key, prog, variant;
    uint32_t topo, n, samples, depth_format, has_depth;
    uint32_t color_format[8];
    NvnState s;
};
/// (vk_predict.cpp) The pipelines the notes predict for the kept graphics program variants no note names (key 0: not made yet)
std::vector<std::unique_ptr<PipeNote>> predict_pipelines(const std::vector<std::unique_ptr<PipeNote>>& notes, size_t* programs);
}

#include <functional>

#include "vk_internal.h"
#include "vk_state.h"

namespace mesh_conv {
struct Item;   // (mesh_conv.h)
}

namespace mkwvk {

struct DrawArgs {
    int prim = 0;
    bool indexed = false;
    int itype = 0;            // NVNindexType: byte, short, int
    int count = 0, first = 0, base_vertex = 0, base_instance = 0, instances = 1;
    uint64_t ibuf = 0;
    // indirect: arguments at indirect (stride, up to max), their count at count_addr (or 0)
    uint64_t indirect = 0, count_addr = 0;
    int max = 0, stride = 0;
    // mesh shading (NVN2 task / mesh programs): workgroups, or indirect as above
    bool mesh = false;
    int groups[3] = {0, 1, 1};
    int first_task = 0;   // (hookshot: a direct mesh draw's first task workgroup, NVN's DrawMeshTasks(first, count))
    // (longshot) its op in the stream (a mesh draw's: RX_VK_MESH_CONV=2 finds its arguments converted at the barrier before it)
    const void* op = nullptr;
};

/// A recording starts (its slot's descriptor pool and upload stream are reset); value: the timeline value it signals
void draw_begin_recording(int slot, VkCommandBuffer cmd, uint64_t value);
/// The recording's stream still holds [at, at + n) in the mapping at base (a reset starts used over)
bool stream_holds(const uint8_t* base, uint64_t at, uint64_t n);
/// The open render pass ends (before transfers, clears, barriers and the recording's end)
void end_pass(VkCommandBuffer cmd);
void draw(VkCommandBuffer cmd, NvnState& s, const DrawArgs& d);
/// (WP3 step 2, RX_VK_DRAW_CAPTURE_KEY=1) the program key a draw in this state resolves to, as draw() finds it (0: none, or the draw is left
/// out before its program is looked for). draw() leaves its own answer in drawcap_draw_key and its lookups' time in drawcap_draw_ns
bool drawcap_key_on();
uint64_t drawcap_resolve_key(NvnState& s, bool mesh, uint32_t* amask = nullptr);   // (amask: the stages whose textures the answer is read from, ~0u: all)
bool drawcap_lists_on();   // (WP3 step 4, RX_VK_DRAW_CAPTURE_LISTS=1, turns the capture on)
/// The draw just made, as the lists' measurement sees it: its state without the uniform data, and the uniform data it reads (draw() must have run)
void drawcap_observe(const NvnState& s, uint64_t* state, uint64_t* uniform, uint64_t* parts);   // (parts: kStateParts values, draw_capture.h)
/// (WP3 step 7, RX_VK_DRAW_CAPTURE_MARKSET=1, compare only) the dry pass's marks of the written targets checked against marking once per set
bool drawcap_markset_on();
bool drawcap_markskip_on();
bool drawcap_progcache_on();   // (WP3 step 10, RX_VK_DRY_PROGRAM_CACHE=1)
bool drawcap_desccmp_on();   // (WP3 step 9, RX_VK_DRAW_DESCCMP=1, compare only)
std::string drawcap_desc_report();
bool drawcap_front_unlocked_on();   // (WP3 step 8, RX_VK_DRAW_FRONT_UNLOCKED=1)
bool drawcap_lookup_time_on();   // (WP3 step 8, RX_VK_DRAW_LOOKUP_TIME=1)   // (WP3 step 7, RX_VK_DRY_MARK_SKIP=1: a dispatch whose program is known ready with no written image is not looked up in the dry pass)
extern uint64_t drawcap_dry_epoch;   // (a dry pass begins: replay_handle bumps it)
std::string drawcap_markset_report();
std::string drawcap_markskip_report();
bool drawcap_key_mask_on();   // (WP3 step 3, RX_VK_DRAW_CAPTURE_KEY_MASK=1, also turns step 2 on)
extern thread_local uint64_t drawcap_draw_key;
extern std::atomic<int64_t> drawcap_draw_ns, drawcap_draw_calls;
// (step 3) draw()'s lookups taken apart: the lock, and program_for's calls by duration (< 1 us, < 4, < 16, < 64, more): count and time
extern std::atomic<int64_t> drawcap_lock_ns, drawcap_pf_n[5], drawcap_pf_ns[5], drawcap_front_n;
/// Clears of the bound targets, inside the open pass (NOP_CLEAR_COLOR, NOP_CLEAR_DS)
void clear_color_target(VkCommandBuffer cmd, NvnState& s, int index, const float rgba[4], uint32_t mask);
void clear_depth_stencil(VkCommandBuffer cmd, NvnState& s, float depth, bool depth_mask, uint32_t stencil,
                         uint32_t stencil_mask);
void clear_stats(int64_t* clears, int64_t* masked);
/// (longshot, RX_VK_MESH_CONV: mesh_conv.h) Whether this recording converts the indirect mesh draws after each barrier of the game's
/// at once (2, with mesh shaders); its value; the batch's conversion right after such a barrier, of the draws scanned
/// after it (none: the last batch let go); and the counts since the last call (vk_draw.cpp mesh_conv_stats)
bool mesh_conv_batching();
int mesh_conv_mode();
void mesh_conv_batch(VkCommandBuffer cmd, const mesh_conv::Item* items, size_t n);
void mesh_conv_stats(int64_t out[7]);
/// indirect: the workgroup counts' GPU address (x, y, z unused)
void dispatch(VkCommandBuffer cmd, NvnState& s, uint32_t x, uint32_t y, uint32_t z, uint64_t indirect);
void dry_mark_written(NvnState& s, bool compute, bool first);   // (hookshot: the parallel replay's dry pass)
void draw_stats(int64_t* draws, int64_t* skipped, int64_t* dispatches, int64_t* pipelines);
void draw_stats2(int64_t* passes, int64_t* mesh, double* pipeline_ms);
void draw_stats3(int64_t* pending_skips, int64_t* waits, double* wait_ms);
double draw_shader_wait_ms();   // (the part of draw_stats3's wait_ms spent on programs still being translated, not pipelines)
/// HOOKSHOT_STATE_STAMP (nx2/build.py: the hash of the renderer's state headers), 0 in a build that does not say; the pipeline state
/// telemetry (state_report.h) sends it with the records
uint64_t pipeline_state_stamp();
int64_t draw_pipe_fresh_skips();   // (TICK-008) draws left out for a pipeline in the building, into targets made this frame
/// (hookshot) pipelines linked from stage libraries in the draw, and the libraries asked of the driver for them: had, and cold;
/// of the cold, those a worker has built since, and the workers' time in them. False: no stage libraries (RX_VK_GPL)
bool draw_stats4(int64_t* links, double* link_ms, int64_t* lib_hits, int64_t* lib_cold, int64_t* lib_built, double* lib_build_ms);
void draw_skip_report(double frames);   // (hookshot) skips by the line that made them
int64_t draw_desc_reused();
int64_t draw_desc_partial();   // (RENDER2: draws that made only their uniform buffer slots again)
/// (RX_VK_DESC_SLOTGEN) Of those, the reuses the global registrations' generation check would have rebuilt for
int64_t draw_slotgen_saves();
/// RX_VK_FLASH_RECORD=<key>,...: the last frames' draws of those programs, written to the log for frames around a flash
void draw_records_log(uint64_t frame_lo, uint64_t frame_hi);
void pass_traces_log(uint64_t frame_lo, uint64_t frame_hi);   // (RX_VK_PASS_TRACE=1)
/// Changes with every uniform update the stream makes (vk_replay.cpp): descriptors bound before may be stale
uint64_t ub_generation();
/// (HL_UBO_MEMO) the update list as this thread sees it: its epoch (returned) and this thread's place in it. Whether an update overlaps
/// a range is a function of these two, and of the range
uint64_t ub_view(uint64_t* limit);
/// A background thread (shader translation, pipeline builds) reads guest memory from the captures only, never the stream's
/// uniform updates: that list is the replay's, which grows and is pruned while such a thread runs
void ub_thread_off();
/// The pipeline cache to disk (force: whatever was built since the last save; else only after a few new ones)
void pipeline_cache_save(bool force);
void pipeline_cache_save_within(uint32_t budget_ms);   // (the menu's restart: a forced save waited for at most budget_ms)
void shader_key_commit();   // (RX_VK_SHADER_KEY: what the driver built so far goes to hookshot_compiled.bin)
/// (longshot #404) the serial builds' thread between two builds: a save put off for builds under way, run there (vk_jobs.cpp)
void pipeline_cache_between_builds();

/// The stream's uniform updates (UPDATE_UB, vk_replay.cpp) that overlap [addr, addr + n) and may not be in guest
/// memory yet when the GPU reads it: a copy of the range with them applied, at the offset alloc returns in the
/// recording's stream (mapped at base), or UINT64_MAX when none overlaps
uint64_t ub_overlay(uint64_t addr, uint64_t n, uint8_t* base, const std::function<uint64_t(uint64_t)>& alloc);
/// (HL_UBO_INLINE) those updates copied onto p, the bytes an inline bind carried for [addr, addr + n)
void ub_overlay_onto(uint64_t addr, uint64_t n, uint8_t* p);
/// Guest memory as the stream's place sees it: as submitted, the stream's uniform updates before it over it
bool ub_read(uint64_t addr, void* dst, uint64_t n);

/// (longshot #252) vkCreate* that a driver's compiler can fault inside. A fault leaves that one out (result -77) instead of ending
/// the process. On Windows, Intel's compiler is entered by one thread (IntelDriverGate, vk_internal.h): the caller holds it. The
/// calls themselves live in vk_draw.cpp's unnamed namespace; these are the ones the other files link to
VkResult extern_guarded_graphics(VkPipelineCache cache, const VkGraphicsPipelineCreateInfo* ci, VkPipeline* pl);
VkResult extern_guarded_compute(VkPipelineCache cache, const VkComputePipelineCreateInfo* ci, VkPipeline* pl);
VkResult extern_guarded_shader_module(const VkShaderModuleCreateInfo* ci, VkShaderModule* m);

} // namespace mkwvk
