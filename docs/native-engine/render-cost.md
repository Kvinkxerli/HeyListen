<!-- Copyright (C) 2026 Sacrappy -->
# Render cost: what the game's own passes and dispatches cost the PC 3050, and the cuts (RENDER1, 1-2 Dec 2026)

Question (owner, 1 Dec): the RTX 3050 is about three times the console's GPU, and its frame at 1440p / 100 % is GPU-bound, almost all of it the
game's own passes and compute dispatches as our translator and replay run them. Where does the card lose that margin, and what can be cut
without lowering the render resolution and with the picture identical?

Sources (no number here is new unless marked "run"): `gpu-pass-cost.md`, `gpu-cost-3050.md`, `shader-gpu-cost.md`, `shader-efficiency.md`,
`research/gpu11-fixed-gpu-cost.md`, `research/pass1-pass-map.md`, `research/occlusion.md`, the 3050 per-pass block of the GPU11 run (Market, 100 %,
`PASS_TIMING=2`, serialized: shares count, sums are ~8-15 % above an unprofiled frame), the CHAIN1 numbers (Market / Field, 8.9 / 8.5 ms of passes,
4.06 / 3.34 ms of dispatches), and one run on the main PC with the probe build (`rn-p`, `rn-g`, below).

## Findings that change the picture of the problem

1. **A float atomic add is a compare-exchange loop on NVIDIA here.** `RX_VK_NATIVE_FADD` (Longshot's default on NVIDIA: 0.4-0.6 ms, 7 %, in Kakariko
   on an RTX 4090) is off on NVIDIA in this renderer "until measured" (`vk_main.cpp`, `native_fadd_wanted`). The SPIR-V of the slow single-group
   program (the writer of the 0x40 result slots, 16-18 dispatches a frame, 48 us each on the 3050 against 6 us on the 5070) ends with 128 invocations
   (one workgroup of 128) each adding one float to the SAME word through a loop of compare-exchange (up to 1024 tries): the invocations queue on one
   address. That is the whole 0.78 ms (Market). The buffers it binds are device-local mirrors (`RX_VK_BIND_PROBE`, run `rn-p`), so memory type is not
   the cause (the CHAIN1 hypothesis is closed). The same loop appears once in the exposure meter's sum program (0.20 ms, one workgroup of 256), in the
   two fog programs, the temporal network and others (one `OpAtomicCompareExchange` each in the SPIR-V of the Market's top programs).
2. **The occlusion gate (OCC1) is already on by default and works** (run `rn-g`, plain run, Market: 614 render conditions a frame, 491 gated draws,
   42-44 % of the gated draws and 24-25 % of their indices skipped by the GPU). `decouple-cross-frame.md` D7 ("not produced, every report 4096") is the
   state before OCC1. **The serialized `PASS_TIMING` tables of every document above are taken with the gate OFF** (a `PASS_TIMING=2` run shows
   "0 draws gated": the timing path replays serially and the gate needs the parallel replay), so the pass shares overstate the scene passes by the
   hidden objects' draws. Unserialized "GPU time" lines are right.
3. **The scene passes are 2560x1440 because the game sizes its frame from the output** (`output_res` 1: 2560x1440 against the console's docked
   2048x1152, +56 % pixels on every full-frame target; `memory-boundary.md`). That is the render resolution, not a hidden extra: not a cut.
   The 1280x720 targets are half of it. The 12288x12288 D16 shadow atlas (288 MB) is the game's request, but only ~6 small 384x384 depth passes a
   frame draw into it (0.08 ms): its size costs VRAM, not GPU time. Shadow resolution as a quality row is below.

## Ranked table, RTX 3050, Market 100 % (Field in brackets where it differs), ms a frame serialized

| # | Pass or program | ms | What it is | What our translation / replay adds | Cut | Exact? | Effort | Switch |
|---|---|---:|---|---|---|---|---|---|
| 1 | single-group writer of the 0x40 result slots (16 dispatches) | 0.78 | per-object shadow / sample fraction: samples a depth map and a texture, adds one float per invocation into one word | the float add as a compare-exchange loop, 128 invocations contend on one address | native `OpAtomicFAddEXT` (exists, off on NVIDIA) | same class of result (float sum order is racy in both); picture to compare | none (flip a default) | `RX_VK_NATIVE_FADD=1` |
| 2 | exposure meter sum (1x1x1, 256 threads) | 0.20 | luminance sum | same loop (one CAS in the program) | same switch | as above | none | same |
| 3 | the full-screen fog/light pass full-screen pass, 11 sampled | 1.04 | fog / light, pixel bound (4x at 50 %) | none found (1.8 k instructions, 16 texture ops) | not exact (VRS, tried: blocks visible) | no | - | not worth |
| 4 | foliage / grass one-draw mesh passes (the foliage and grass passes) | 0.57 (Market) to 1.5 (Kokiri) | the game's mesh stage; 81 % mesh | workgroup copy 0.05 ms, helper hoisted already | `MESH_DIRECT` -0.05, left off; density / distance is a picture change: quality row 3 | no | - | `RX_VK_MESH_DIRECT` (off) |
| 5 | volumetric fog compute (the near fog volume 0.45, the far fog volume 0.37, the fog's resolve pass 0.07) | 0.89 | the game's fog volumes (48x36x48 and 96x72x88, the game's own sizes) | the near fog volume has 112 global-memory helper sites x 6 candidates (each ~29 instructions, 24 k effective); one CAS | hoist the candidates' ranges once per invocation in compute programs with many accesses (G5 hoisted every compute program: +2.4 ms, because most are one-access programs) | yes | S, written | `RX_VK_MESH_CS_HOIST_MIN=<n>` |
| 6 | other compute with a CAS (culling program A 0.26, culling program B 0.16, culling program C 0.08, culling program D, culling program E...) | ~0.6 | culling, skinning, particles | 16-219 CAS in the SPIR-V (narrow stores and atomics, not all float) | not studied one by one | - | M | - |
| 7 | the game's network (the temporal network mma 64x36) | 0.42 | temporal anti-aliasing network on the tensor path | none | replaced by our upscaler when on | - | - | not worth |
| 8 | 1x1x1 chains (the meter's sum program, the 1x1x1 chains, the 1x1x1 chains...) | ~1.2 | latency, a full barrier after each | no barrier of ours between them | overlap with graphics: ASYNC1 found the game's barriers forbid it | - | L | not worth |
| 9 | negation / empty-if forms in big fragment programs | 0 to 0.2 | 2.9 % of instructions are sign flips on bits, 12 % of blocks empty `if`s | the Maxwell lowering | `RX_VK_POLISH=fneg2,emptyif` (exact by construction; none measurable on the 5070) | yes | built (cherry-picked) | `RX_VK_POLISH` |
| 10 | hidden-object draws | (done) | OCC1 | - | on by default; residual: ~120 conditions a frame on windows of several draws, lights and clears | - | M | - |
| 11 | shadow atlas, bloom, fog, AO, reflection targets | 0 | game's sizes; follow the output where the game scales them | none | cannot cut without lowering resolution | - | - | closed |
| 12 | ours: write-back 0.40, msync 0.23, barriers 0.37, meshconv 0.12, rbrefresh 0.10 | ~1.2 (inflated by the timer) | readback protocol | - | the memory-layer plan's | - | - | not mine |

Not worth, with reason: the compute path for mesh stages (+0.5 ms, GPU11 matrix63); shared depth/colour geometry stage (depth twin is 5 % of the colour
pass); fog at half rate (ping-pong history: haze lost or white-out; only "fog off" is clean, and is a picture change); LOAD_CLEAR / SHADOW_SHIFT
(within noise on the 3050, matrix47); VRS (visible 2x2 blocks); barrier removal (bounded 1.4-1.9 ms, no hazard the engine can see allows it);
hoisting in fragment programs (+6.5 ms).

## The block (one build, `rn1a`), each behind its own switch, all off by default

| Switch | What | Arms for the 3050 |
|---|---|---|
| `RX_VK_NATIVE_FADD=1` (existing) | native float atomic add on NVIDIA | cut 1 and 2 |
| `RX_VK_MESH_CS_HOIST_MIN=n` (new, translator, stamp moves) | hoisted candidate ranges in compute programs with at least n global loads and stores | n = 40 |
| `RX_VK_POLISH=fneg2,emptyif` (cherry-picked from `refactor/shaderq`) | exact SPIR-V rewrites | cut 9 |
| `RX_VK_BIND_PROBE` (cherry-picked from `refactor/chain-gpu`) | log only | |

Each translator arm (`NATIVE_FADD`, `CS_HOIST_MIN`) changes the shader stamp: the 3050 runs `--prepare-shaders` once per arm before timing.

## Added 2 Dec on the pilot's reading of the 3050's resolution runs (chain request 04)

Market 100 % / 67 % / 50 %: 55.5 / 58.2 / 59.7 fps, GPU time 14.25 / 12.15 / 10.82 ms, submit 14.79 / 13.51 / 13.18 ms (Field 56.1 / 66.8 / 69.2 fps, GPU 14.97 /
12.05 / 11.18, submit 14.35 / 11.96 / 11.48). A quarter of the pixels takes only 3.4-3.8 ms of GPU time away: about 11 ms of the GPU frame does not depend on the
resolution. So the table above is to be read with the per-pixel rows (1, 3, 11) last: the resolution-independent GPU work is geometry (mesh and task stages, ~2,200
draws), fixed-size targets and compute (141 dispatches a frame), and the two top lines of the table (the float-add loops) sit in exactly that block. Below 100 % the
frame is held by the replay's own CPU time (submit 11.5-13.5 ms on an i5-10400F against 5.4-6 on a 7800X3D).

### The replay's CPU cost per draw (the second wall, entirely ours; sources `draw-cost.md`, `replay-cost.md`, `gpu-pass-cost.md` B2, `memory-classes.md`)

Main PC (5070 / 7800X3D), Market, `RX_VK_PROF_FINE`, 2,540 draws, 14.1 ms of recording-thread time a frame (5.6 us a draw): descriptor build 6.75 ms (textures 3.64,
user uniform buffers 1.39, storage buffers 0.81, banks 0.52), program lookup 1.86, vertex and index binds 0.96, descriptor bind 0.92 (the push call 0.60), pipeline bind
0.67, push constants 0.35 (the NV checkpoint marker 0.26 of it), hazards and pass 0.34, pipeline lookup 0.30, dynamic state 0.29, vkCmdDraw 0.14. 31 % of the draws are 78 %
of the time (5 us and over: texture-heavy programs with 2-10 slot misses a draw and a descriptor build at every draw because the per-draw uniform buffers change the bind
generation). On the 3050 (i5-10400F): draw index 9.63 us a draw x 2,112 = 20.3 ms of 25.8 ms of worker time; the dry pass 3.25-3.5 ms serial; the order thread 9.0 ms
of a 24.3 ms frame (37 % of the critical path); queue submits 14 a frame, 0.57 ms; the presenter 4.2 ms plus 2.4 ms woken from timers.

| # | What a draw pays | ms a frame (5070) | ms a frame (3050, scaled by 9.63 / 5.6) | Cut | State |
|---|---|---:|---:|---|---|
| a | texture slots in the descriptor build (slot misses, view and sampler lookups) | 3.64 | ~6.3 | keep the descriptor set of a draw whose texture slots did not change (a bind-generation that ignores per-draw uniform buffers); DESC1's `HL_DESC_PATCH` gave nothing | closed once, reopen with the uniform-buffer generation split |
| b | user uniform buffers, storage buffers, banks | 2.72 | ~4.7 | the uniform writer and the bank cache are in (`uniform-writer.md`); the per-draw buffers are the generation breakers of (a) | open |
| c | program lookup | 1.86 | ~3.2 | a memo is on (`RX_VK_PROG_MEMO`); 1.4 ms left | small |
| d | vertex and index binds, pipeline bind, descriptor bind | 2.55 | ~4.4 | dynamic-state caching exists; direct emission (`direct-emission.md`) would remove the per-draw path for the scene passes | the refactor's step 2 |
| e | the NV checkpoint marker on every draw and dispatch | 0.26 | ~0.45 | kept on purpose: the device was lost every run without it | not a cut |
| f | the dry pass (serial) | 2.2 | 3.25-3.5 | it also writes guest memory (report counters, clears, render conditions); the OCC1 gate keeps the conditions off the CPU | step 2 |

None of these is cut in this block (they are the refactor's own steps, by other streams); they are listed because on the 3050 they and the GPU block are the two
walls. The first code on that side that a single build can carry is (a): split the bind generation so that a per-draw uniform buffer change does not force a descriptor
rebuild of the unchanged texture slots. It is not started: it needs the descriptor reuse rules of `RX_VK_DESC_REUSE` read first (`replay-cost.md` DESC1), and a
picture-neutral proof by `RX_VK_DRAW_CHECK=1`.

## RENDER2 (2 Dec 2026): the descriptor partial rebuild, `RX_VK_DESC_PARTIAL=1` (off by default, build `rn2a`)

The per-draw table above says 88 % of the draws rebuild their descriptors, 70 % of those because `bind_gen` moved (a rebind), and that the built content equals the
last draw's in 0.1 % (`RX_VK_DRAW_DESCCMP`, WP3 step 9): a draw's set is not reusable whole, since each has its own uniform buffer range. What is reusable is the part
that did not move. The push already sends only changed writes; what stayed was the build: the texture slots' lookups (handle from the banks, slot cache, view and sampler)
for every draw. `RX_VK_DESC_PARTIAL=1`: a draw of the same program as the draw before, with no texture, sampler or image bind since (`tex_gen`, `ssbo_gen` of its stages not
past the last build's `bind_gen`), no registration or destroyed texture, whose program has no storage buffer, no handle table or program and every texture handle read
from the driver banks only (`program_partial_ok`), keeps the writer's texture writes and makes only its uniform buffer slots again (`rebuild_uniform_slots`, in place).
Exact by construction; `RX_VK_DRAW_CHECK=1` makes a whole build into the same writer for one in sixteen of those draws and compares the texture, sampler and view writes:
Market, main PC, 130,000 compared, 0 differed; 540-790 of about 2,300 draws a frame take the path (log line "made only their uniform buffer slots again").
Programs with storage buffers (the mesh and compute programs, whose addresses are read from uniform words) are out of it by rule, not by measurement.
Not measured on the 3050 yet: request 02 (B against D, Market and Field, 3 rounds, the replay time line).

Notes on request 01's translator arms: `--prepare-shaders` alone translated nothing on the 3050 ("0 programs ... from N notes carried over"); an arm that changes the stamp needs one full
game run before its timed rounds and a second one that logs "translation 0 ms in all". Check each arm's log for that (and for F the line "float atomic add on storage buffers:
native") before using its number.

## RENDER3 (2 Dec 2026): the Grass distance row, two defaults, the branch gate-ready (build `rn3a`, main PC 5070)

**The 3050's verdict that decided the defaults** (2 Dec, Market | Field, 100 %): base 58.5 fps, GPU 12.2 ms | 64.0, 12.7; `RX_VK_NATIVE_FADD=1` -0.4 ms of GPU, no fps change, picture
fine; `RX_VK_DESC_PARTIAL=1` submit 13.95 -> 13.80 ms, no fps change, `RX_VK_DRAW_CHECK=1` 120,001 compared, 0 differed. The frame there is held by the game's own CPU loop, so neither shows
as fps; the owner's rule is that an exact change that cuts work stays. Both are now the default.

1. **Native float atomic add on NVIDIA's driver by default** (`native_fadd_wanted`, `vk_main.cpp`): `VK_DRIVER_ID_NVIDIA_PROPRIETARY` returns true whatever the card; the extension is still asked
   for only where the device lists it, so a card without `shaderBufferFloat32AtomicAdd` keeps the loop. `RX_VK_NATIVE_FADD=0` is the old path. The translator's stamp moves for NVIDIA players
   (the programs made with the native add are another cache); the log's line now names the rule. `tests/test_native_float_atomic_add.py` has the new case table (NVIDIA on any card:
   native; every other non-Intel driver: the loop; the switch's own values unchanged) and passes in WSL with the SPIR-V validator.
2. **The descriptor partial rebuild by default** (`desc_partial_on`, `vk_draw.cpp`): `RX_VK_DESC_PARTIAL=0` gives the old whole build. Smoke on the main PC (default run, no switch): Hyrule Field 500-940 of
   about 2,300 draws a frame made only their uniform buffer slots again, the Market 690, no device lost; the proof by `RX_VK_DRAW_CHECK=1` stands from RENDER2 (no code of the path changed).
3. **The Grass distance row** (ported from Longshot #1382, winterelfeas; `engine/gpu/vk/grass_distance.h` keeps the authors' copyright lines, the README credits both authors). The game draws the short
   decorative blades (Kokiri Forest's tufts, the moss on its stones) from three programs: one picks the patches around Link (its scene buffer's word 75 is the radius, 22 m) and the two that draw
   them cut each blade by its distance (words 46 and 47, the two ends of a fade). The row changes only those words, in the copy of the scene buffer the GPU reads (`uniform_range`, scene buffer
   index 3 of the three programs' keys), only where the word is positive, never the game's memory. The keys are the owner's lifted rule's case: our program keys are the same hashes as
   Longshot's (the log line "Grass distance ...: program 383a566958350efe word 75 22 -> 5.5" proves it on this tree). Reach table: 1/4, 1/2, 3/4, **Game's (the default, index 3)**, 2x, 3x, 4x
   (Longshot's has 1x to 4x); radius multiplied, both fades divided; at the game's reach nothing at all is patched (not even a copy: the path is not taken). It applies at once (the row is
   read through `menu_grass_distance`, an atomic read), is saved as `grass_distance=` (0 to 6) in `hookshot_options.ini` and `RX_VK_GRASS_DISTANCE=<factor>` (0.25 to 8) wins for one run.
   *The memo bypass RENDER2 asked about:* the uniform slot memo (`HL_UBO_MEMO`) answers a slot with the pool's own buffer, so a patched slot must never reach it: `uniform_range` decides `grass`
   (program key, slot 3, reach other than 1) before the memo, skips both its lookup and its store, and makes a stream copy by the same three sources the normal path has (the bind's own
   bytes, the stream's overlays, the guest's memory as submitted) before patching; `build_descriptors` and `rebuild_uniform_slots` (the partial path) both name the program first.
   `tests/test_grass_distance.py` (+ `.cpp`) compiles the patch against factors above and below 1 (only the three keys, only slot 3, only positive words, the game's reach bit for bit), and checks
   that the row, its labels and the reach table agree, that the default is the game's, the memo bypass and the two build sites.
   Pictures (looked at, main PC): Kokiri village at 1/4, Game's and 4x (RX_VK_GRASS_DISTANCE; the first and last also from the options file: `grass_distance=0` logged the 0.25x lines, `=6` the
   4x ones): at 1/4 the blades that grow beside Link's feet and on the rock path are gone and the moss textures and the ground are unchanged; at the game's reach and at 4x the blades are there
   (4x shows no more nearby: it extends the distance, which only shows farther away). Hyrule Field at 1/4, Game's and 4x: no difference in the turf and no fault; its grass is the large-scale
   simulated turf, which this row does not touch by design (Longshot's note). The walk scenes are not frame-exact between runs, so these are compared by eye, not by pixel.
   Market, Kokiri and Field with the new defaults (the Market's run: native add and partial build on): the pictures are right, no device lost.
4. **Linux**: `engine/gpu/vk/vk_memory.cpp` had a `std::max(uint64_t, unsigned long long)` (the RENDER1 gap collection) that `linux_syntax.sh` refused (uint64_t is `unsigned long` there): cast.
5. **Not done: the second per-draw cut** (draws that repeat the previous draw's whole state recorded with no lookup). It needs the pipeline, vertex bind and dynamic-state caches
   of `draw()` (about 1,000 lines) read as a whole and a `RX_VK_DRAW_CHECK` arm of its own; started nowhere. The next step is the table of RENDER2's per-draw costs: the program lookup (1.4 ms
   left behind the memo), the pipeline lookup (0.30) and the dynamic state (0.29) are the three a "same as the previous draw" key could skip.

Request 03 for the 3050 (D new defaults, O old paths, three grass factors) is written in `E:\OOT\scratch-render\requests\03.md`, not sent (the session was unreachable).
