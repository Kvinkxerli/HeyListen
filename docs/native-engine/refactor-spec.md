# Refactor specification, first draft (30 November 2026)

Copyright (C) 2026 Sacrappy. Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

Purpose: what a full x86_64 engine side must do, piece by piece, to reach at least 120 fps (8.33 ms a frame, end to end) on the RTX 3050 / i5-10400F PC, written so that the owner can choose the order and so that an agent can be given one work package at a time. Written in our own words from the map of the lifted code and from run counters. It holds no lifted code, no decompiled text and no game data. Function names are ours; addresses are guest addresses (module base 0x80000000).

Tags: MEASURED (a counter or a recorded run; the source is named), READ (seen in the lifted code), INFERRED (deduced, basis given), NOT MEASURED (no record: the counter that would give it is named). Sources: "map counters" = the run-time counter files of the map (COUNT1 to COUNT4, 29 November; the machine is the main PC unless said); "measures-26" / "measures-27" = docs/research/measures-2026-11-26.md and measures-2026-11-27.md; "perf-plan" = docs/research/perf-plan-2026-11.md; "replay-cost" = docs/research/replay-cost.md; "engine-map" = docs/native-engine/engine-map.md; "refactor-design" = the design note of the map (section 9, v2).

## 1. The target and today's numbers

### 1.1 Today's frame rates (what is on record)

| Machine and scene | fps | Source |
|---|---|---|
| RTX 5070 / Ryzen 7 7800X3D, Hyrule Field | 124 to 126 | perf-plan, baselines (integ4, 22 Nov) |
| RTX 5070 / 7800X3D, owner's 22-minute session | 130.4 | perf-plan, baselines |
| RTX 3050 / i5-10400F, Market, camera turning, order thread on | 59.2 and 59.9 (two rounds); off: 57.1 and 55.6 | measures-27, section 1, list r4 |
| RTX 3050, Hyrule Field, same conditions | 65.9 and 66.0 (on); 65.4 (off) | measures-27, section 1 |
| RTX 3050, Kokiri Forest | 73.68 | perf-plan, 25 Nov table (night1b) |
| RTX 3050, Market, profiled frame | 19.45 ms (about 51 fps) | perf-plan, LIFT3 row |
| RTX 3050, 1 % low in Market | 39 to 43 fps | measures-27, section 1 |

So the 120 fps target is already met on the main PC and is about a factor two away on the 3050 (Market 17 to 19.5 ms against 8.33 ms). Resolution of the list r4 runs is not stated in the cited lines (NOT RECORDED there); the 24 Nov comparison (perf-plan, CUM1) reports default settings and 1440p native as two separate cases.

### 1.2 Where a 3050 frame goes (three chains that overlap)

A frame is the longest of three chains that run one behind the other (a pipeline): the game threads, the replay thread (which turns the game's recorded command buffers into the real graphics API and submits them), and the GPU. A frame time of about 17 to 19.5 ms means the longest chain is that long; the three numbers below are all on record and all close to it.

| Chain | Today, RTX 3050, Market | Source |
|---|---|---|
| Replay thread (Presentation Thread) | 18.08 ms of the 19.45 ms frame: 10.23 ms driver and system time under the queue submits, 6.89 ms renderer code, about 0.96 ms other | perf-plan, LIFT3 row |
| GPU, 1440p at 100 % scale | 18.90 ms; at 50 % scale 13.55 ms; the part that does not scale with resolution 11.7 ms | perf-plan, GPU11 row |
| Game threads, total CPU | 68 ms of CPU a frame (of 88 ms with the replay's 20 ms), 4.4 of the 6 cores at a 60 fps limit | replay-cpu path notes of the map (TRACE1 / LIFT3) |
| Game main-thread chain, wall time | calc group 4.3 ms, 54-job pass 4.9 ms, 8-job pass 0.19 ms, 18-job pass 0.09 ms (about 9.5 ms) in the Market, steady play, 60 fps limit, main PC, translated runner | map counters, COUNT1, section 1 |

The 3050's game chain on its own is NOT MEASURED (counter G3 below). The main-PC figures show the game chain at about 9.5 ms against a budget of 8.33: close, not far. The two other chains are far.

### 1.3 The decisive finding for the target

At 120 fps the GPU chain alone must fit 8.33 ms. On the 3050 the GPU frame measured in the Market is 18.90 ms at 1440p 100 % and 13.55 ms at 50 % render scale; the part that does not scale with resolution is 11.7 ms in the Market (10.1 in Kokiri, 10.6 in Hyrule Field). Even with infinitely fast CPU code, the 3050 cannot reach 120 fps in the Market at 1440p, nor at 50 % scale, with today's GPU work. The target therefore needs (a) the CPU packages (scheduler, loader, draw submission, kernels) AND (b) a GPU work package that removes at least 3.4 ms from the resolution-independent part (at 50 % scale) or that fixes the quality profile that carries the 120 fps promise (an owner decision, section 5). The scale of this is why a "GPU package" appears in section 2 and why the milestones of section 3 are given per quality profile.

### 1.4 Budget table (RTX 3050, Market, three overlapping chains; each chain has its own 8.33 ms and its stages sum to 8.33)

Stages in a chain run one after another; the chains overlap by pipelining, so the frame time is the longest chain. "Gap" = today minus budget; a negative gap means within budget. Budgets are proposals for the owner to confirm.

Game main-thread chain (wall time):

| Stage | Today (ms) | Source | Budget (ms) | Gap (ms) |
|---|---|---|---|---|
| Calc group (the calc step's group: executor gates, culling, graphics recording jobs, sound) | 4.3 (main PC) ; 3050 NOT MEASURED | map counters COUNT1 s.1 | 2.2 | +2.1 |
| 54-job pass (module jobs including the actor stage job, whose 5.3 ms a call is almost all waiting in its bracket) | 4.9 (stage job 4.6 to 5.3 a call) | COUNT1 s.1; COUNT4 counter 35 | 3.6 | +1.3 |
| 8-job and 18-job passes | 0.28 | COUNT1 s.1 | 0.3 | 0 |
| Culling (inside the calc group; 6 threads in lockstep, 1.2 ms each) | 1.2 wall | COUNT4 counter 36 | 0.6 (inside the 2.2) | +0.6 |
| Recording items (bit 8) and GPU readers (bits 12, 13) | 0.04 and 0.07 | COUNT4 counter 36 | 0.1 | 0 |
| Hand-over and slack | not measured | - | 2.13 | - |
| Sum | about 9.5 | | 8.33 | about +1.2 |

Replay chain (Presentation Thread, 3050, Market):

| Stage | Today (ms) | Source | Budget (ms) | Gap (ms) |
|---|---|---|---|---|
| Memory work, pre-sync, dry loop, small command buffers, own segment, join (the renderer's code) | 6.89 | perf-plan, LIFT3 row | 3.2 | +3.7 |
| Queue submits (driver and system time) | 10.23 | perf-plan, LIFT3 row | 4.3 | +5.9 |
| Present | about 0.4 on the 5070; 4.2 of 24.3 ms in an older 3050 trace; current 3050 NOT MEASURED | replay path notes of the map | 0.3 | unknown |
| Other | 0.96 | perf-plan | 0.53 | +0.4 |
| Sum | 18.08 (frame 19.45) | | 8.33 | +9.75 |

GPU chain (3050, 1440p):

| Stage | Today (ms) | Source | Budget (ms) | Gap (ms) |
|---|---|---|---|---|
| Graphics passes | 9.1 to 12.9 | perf-plan, 23 Nov row | 4.8 | +4.3 to +8.1 |
| Compute | 3.4 to 4.5 (0.02 to 0.08 runs beside graphics) | perf-plan, 23 Nov and ASYNC1 rows | 2.0 | +1.4 to +2.5 |
| Write-backs | 0.8 to 1.4 | perf-plan, 23 Nov row | 0.6 | +0.2 to +0.8 |
| Barriers and copies | about 0.9 | perf-plan | 0.5 | +0.4 |
| Idle waiting for work (empty queue, Market) | 5.4 unprofiled (4.2 of it "replay not ready") | perf-plan, SUBQ1 row | 0.43 | the replay chain's gap shows here |
| Sum (profiled GPU frame at 100 % scale) | 18.90 | perf-plan, GPU11 | 8.33 | +10.6 |

Reading: the three chains' gaps are +1.2 (game), +9.75 (replay) and +10.6 (GPU) milliseconds. The game chain is the smallest gap; the replay and GPU chains carry the whole distance. A refactor of the lifted game code alone, however complete, moves only the smallest of the three.

### 1.5 Total CPU (a second budget)

i5-10400F has 6 cores. At 120 fps each frame has 8.33 ms on each core: about 50 ms of CPU a frame in total at most, with nothing left for the system and the driver. Today the game threads alone use 68 ms of CPU a frame and the replay 20 ms (88 ms at a 60 fps limit: INFERRED to grow at 120 fps). The scheduler package matters here for a reason beyond latency: idle executors poll every 100 microseconds and, below 1 ms, the host turns the sleep into a yield loop, so waiting costs CPU (READ for the sleep, INFERRED for the cost; counter G1 measures it).

## 2. The work packages

Each package: replaces, native design, expected gain (with basis), risks, proof, dependencies, size (agent-days, INFERRED from the size of the code replaced), ships alone behind a switch (all of them do: the lifted path stays as the fallback; a package never removes it until it has run an area for a release).

### WP0 Measurement and equivalence harness
- Replaces: nothing. Provides: a fixed-input replay of 600 frames per scene (Market, Hyrule Field, Kokiri), a per-frame hash of the recorded draw sequence (pass, key, pipeline, draw arguments, uniform address), a per-frame checksum of the physics state of 50 actors, a pixel capture at fixed frames, and the counter set of section 5.
- Gain: none (a precondition). Size: 4 days. Ships alone: yes. Dependencies: none.

### WP1 Scheduler without the idle poll and without the executor bracket
- Replaces (addresses, roles): the actors' dispatcher f_8004ab40 (6,515 lines, a lock-free task graph over actor "procs": 51 compare-and-swap sites, 41 indirect job calls, 7 lock sites around the ready heap, one 100 microsecond sleep for idle executors, two blocking waits, six core-number lookups), the stage bracket (f_806afae0 begin, f_806afe70 end, f_806b0260 wait, lane release f_83acf9b0 / f_83acfa30), the executor gate f_83b001c0 and its forward f_83acfb90, the job-group runner f_8007fe60 and builder f_80070ea0 (its description is rebuilt every frame).
- Native design: a fixed pool of worker threads sized to the machine (not six fixed lanes); a task graph with explicit dependency counters per frame (edges read once from the three job descriptions, WP-dependency counter G4); one shared wake mechanism (futex or condition variable) instead of a 100 microsecond poll and one event per executor; the proc life-cycle words (+452, +1104, +1116) kept as atomics because lifted code reads them; the phase chain (four phases of f_806b0e80) kept as barriers; the deferred-commit step (f_83afbfb0) kept serial and locked; the delegate loop kept in order. The 41 actor update calls stay lifted.
- Contract with what stays lifted: same proc state words, same phase order, same commit order and lock, same stage flag word and re-entry guard, same step values published before any proc runs, same lane identity per thread.
- Expected gain: MEASURED cost removed: the stage job runs on one worker a frame and spends about 5.3 ms a call almost entirely waiting in its bracket (counter 35: begin 3.9 ms, end 1.1 ms); the 8 gates cost 0.685 ms each, 5.5 ms of thread time (counters 2 and 3); the calc group's 4.3 ms and the 54-job pass's 4.9 ms are main-thread wall time (COUNT1). The wait is bounded by the slowest executor, so the wall gain is NOT the whole 5.3 ms: INFERRED 2 to 3.5 ms of the game chain (upper bound = the measured bracket wait 5.0 ms), and a CPU saving (no polling) of NOT MEASURED size (counter G1).
- Risks: lost wake-ups (a stall of one frame or a deadlock); a changed order inside a list (physics and AI diverge); lifted code taking the old lock around structures now lock-free; priority inversion once idle executors stop burning a core.
- Proof: replay of 600 frames: the per-frame draw-sequence hash and the physics checksum equal to the lifted scheduler's; job-order log equal; idle-poll count per executor falls to zero; frame time and gate wall time not worse.
- Size: 15 to 20 days. Depends on WP0. Ships alone: yes (switch, lifted body kept).

### WP2 Loader into a pre-committed memory pool
- Replaces: the decode and load chain on the two loader threads (the decoder f_80108da0 and its caller chain 0x80524ff8 <- 0x836e6278 <- 0x801b7e6c, 3,804 calls in one warp: MEASURED, counter 4 of COUNT4), the pool-arena commit, the wait on file close; keeps the request contract (get-or-wait f_8002f220 with 61 callers; request side f_801bb8e0 and f_81213920 feeding f_836e0860; release f_836e5fe0).
- Native design: an I/O thread pool with a request queue that honours the same keys; the decompression (zstd with the game's four dictionaries) writes into an arena committed and touched before use; the graphics-object creation stays a native job writing the pool in place; dirty-page marks set for every page written (the host replays only marked pages).
- Gain: no steady-frame gain. MEASURED stalls removed: 40 of 53 stutters at Market entry (the rest of the perf-plan stutter work), page faults on first touch (measures-27: a 2.28 s frame was a 1.8 s read-back wait, 277 ms of upload and 306,000 page faults); NOT MEASURED who takes the faults (counter G5).
- Risks: commit size beyond free RAM on 16 GB machines; decoding into pages already captured by the host; a half-written texture read by a compose step; a wrong dictionary for a rare file kind (fall back to the lifted decoder).
- Proof: per-request hash of the decoded bytes, lifted against native, over a Market to Field warp and back; per-thread page-fault counts; the longest frame after a warp (measures-27 lists 122 to 1,725 ms today); pixel equality on the loaded zone.
- Size: 8 to 12 days. Depends on WP0. Ships alone: yes.

### WP3 Flat draw array and native submission
- Replaces: the per-draw recorded command lists (RecordDraw f_806002e0 with f_834bf260, f_834bb6b0 and the commit f_8007de00 into the command-memory manager) and the host's replay of them, for the draws emitted by the recording items (f_80084de0: about 60 % of 1,144 draws a frame in the Market, 984 in Field: MEASURED), then the model path, the direct-draw family (0x815xxxxx) and the post pass f_80299510 one group at a time; the per-variant state diff (PrepareDraw f_8008fc00, table 0x84c29878).
- Native design: one record per draw (pass, sort key, pipeline and state identifiers, vertex and index references, uniform-block addresses and ring slot, textures, counts) written by the jobs into per-thread arrays, merged by an explicit sequence number, consumed by one native submit loop that does the state diff itself; view data kept out of the record so that a second view (VR) reuses the array; the lifted recorders keep running during validation for A/B comparison.
- Contract with what stays lifted: draw order inside a pass (the key and the order of keys), the uniform blocks and their dirty marks written before the replay copies them, the one-frame-late reading of GPU results (culling stamp, big lists, exposure ring), the command-memory manager's slot flags until the last emitter is converted.
- Expected gain: the replay chain is 18.08 ms on the 3050. Per draw the replay spends about 3.6 microseconds of CPU (descriptors 1.26, driver commands 1.38, program pick 0.61, pipeline lookup 0.13, own code 0.22: replay-cost, 5070 Market), 1,144 draws a frame: about 4.1 ms of summed CPU (MEASURED); about 22 queue submits a frame at 22 microseconds each on the 5070 (0.47 to 0.57 ms summed) and 10.23 ms of driver and system time under the submits on the 3050 (perf-plan). Earlier attempts at per-draw savings gave 0.1 to 0.3 ms each (bindless 0.15 to 0.3 ms, descriptor patching 0.9 ms summed and no fps change: replay-cost, section 5). So the INFERRED gain of this package on the 3050 is 2 to 3 ms of the replay chain, and it grows only if fewer, larger submits cut the 10.23 ms of driver time (NOT MEASURED: counter G6).
- Risks: ordering across threads; indirect and instanced draws whose arguments are written by compute; the three other emitter groups still producing lists (both forms coexist in a defined order); VR second eye.
- Proof: the same frame rendered from the lifted lists and from the flat array in one session (A/B): pixel identical on fixed-camera captures and a 600-frame replay, per pass; per-pass draw counts and sequence hashes equal; host state changes and replay time per frame not higher.
- Size: 30 to 40 days (the largest package). Depends on WP0, WP1 helpful. Ships alone: yes (A/B switch, lifted lists kept).

### WP4 Skinning: palette in the pose task
- Replaces: the palette writer f_81500200 (one call per skinned draw list, reached through f_8002a5a0 from the batch job f_8009bb80; 0.08 ms a frame in the map's earlier ranking, not separated by a counter) and the guest-memory pose read; keeps the vendor animation library that fills the pose (chain f_8189b0e0 <- f_818a41e0 <- f_81890a80 <- f_81884800).
- Native design: write the 3x4 palette matrices (48 bytes per joint) directly into the upload buffer at the end of the pose task, using the skeleton's smooth-matrix table; a small SIMD loop.
- Gain: about 0.1 ms (basis: the measured cost removed). Low value; its real worth is VR (section 4) and removing a guest-memory copy. Risks: joint order and the parent table semantics; the palette must land before the buffer is captured. Proof: palette bytes equal to the lifted writer's for 100 skinned lists; pixel test. Size: 4 days. Depends on WP0. Ships alone: yes.

### WP5 Culling and view setup
- Replaces: the culling job f_800998a0 (once per thread per frame, 6 calls, 1.2 ms each in lockstep: MEASURED, counter 36), view setup f_804e61f0 and f_80822260, the batch job's instance and uniform building (f_8009bb80 family: not separated by a counter).
- Native design: frustum culling over flat object arrays in SIMD; GPU occlusion results consumed one frame late with a stamp (already the game's own rule for the culling result); instance records (112 bytes) written directly.
- Gain: up to 1.2 ms of game-chain wall time (the lockstep culling), INFERRED about 0.6 ms after native SIMD; the batch job's share is NOT MEASURED (counter G7). Risks: results must stay identical to the GPU culling stamps. Proof: culled-list equality against the lifted job per frame; pixel test. Size: 12 to 18 days. Depends on WP3 (the batch job feeds the draw array). Ships alone: partly (after WP3).

### WP6 Text-building appends
- Replaces: the one-byte append function f_85046500 (4,230 calls a frame, all one byte, through one wrapper; about 2,600 of them from the identifier builder at 0x80719a68 on the six executor threads: MEASURED, COUNT4 counter 37) and the guest memory move f_8575cdc0 around it (6,164 calls and 149 KB a frame: MEASURED).
- Native design: a native string builder (or a cache of the generated identifiers and resource paths). Gain: INFERRED 0.2 to 0.5 ms of thread time (6,100 calls through a page-marking move); NOT MEASURED in ms (counter G8). Risk: low. Size: 3 days. Ships alone: yes.

### WP7 The per-pass parameter family
- Replaces: the six listener variants of one family (f_80074b60, f_80076e60, f_8034dac0, f_80350b40, f_80352340, f_831f25a0, about 9,000 lifted lines with helpers f_8034c1b0, f_8034cea0, f_80350060) and the lock around their broadcast (f_80076cd0, mutex at 0x84eb5440).
- What the family does (READ): per pass, looks shader parameters up by name in the pass's parameter-set object and sets them (the dynamic resolution ratio is computed from two words of the view descriptor), and reads the GPU result rings (R1 exposure ring f_80357060, R2 small ring f_80354060 about 65 reads a frame, R3 f_8034f440).
- Native design: the named parameters supplied by the native renderer, the ring results consumed one frame late with a stamp, the listener list read without the lock (it only changes at start-up).
- Gain: MEASURED lock-held time 1.2 to 1.5 ms a frame summed over threads (10 holds of about 147 microseconds, never waiting): the thread-time saving is that, the wall gain is smaller (INFERRED 0.3 to 0.6 ms); also removes about 65 invalidate calls a frame (R2). Risks: exposure and dynamic resolution must give the same pictures. Proof: parameter value log equal; exposure test scenes; pixel test. Size: 10 to 15 days. Depends on WP3 for the result rings. Ships alone: yes.

### WP8 AI node walker
- Replaces: f_800e98c0 (about 5,270 distinct nodes a frame in the Market, 5,700 calls, 3.0 ms exclusive summed over the executors: MEASURED, counter 38) and its skip tests in callers.
- Native design: a native tick for the common node kinds, the rest through the lifted walker; the node tree data read in place.
- Gain: up to 3.0 ms of thread time (CPU total), INFERRED about 1 ms of game-chain wall time (the actor stage's slowest executor sets the wall). Risks: node semantics (blackboard reads, virtual calls). Proof: node result log equal per frame. Size: 20 days. Depends on WP1. Ships alone: yes.

### WP9 Animation node evaluator
- Replaces: f_801d99a0 (541 calls a frame, 2.0 ms: MEASURED, counter 39; generic, no dominant node kind) with callers f_801d7ac0, f_80c934b0, f_8030b390.
- Native design: SIMD evaluation of all node kinds (a leaf function; the game's clip entries stay in guest memory).
- Gain: 2.0 ms of thread time; INFERRED 3 to 5 times faster natively (an earlier estimate of the map, basis: floating-point emulation cost), so about 1.4 to 1.6 ms of thread time. Risks: bit-exact floating point (animation must not drift). Proof: pose matrices equal to the lifted ones on 50 actors over 600 frames. Size: 12 days. Depends on WP0. Ships alone: yes.

### WP10 Particle state scan
- Replaces: f_80364080 (about one call and 0.4 ms a frame in total, scanning 5,000 slots a call, one lock call per slot, about 5,000 lock calls a frame: MEASURED, COUNT2 and COUNT3) and its GPU invalidate wait.
- Native design: an array scan with the active list; no per-slot lock. Gain: about 0.2 ms of thread time (the lock cost 0.2 ms: MEASURED) plus one invalidate wait. Size: 3 days. Ships alone: yes.

### WP11 Effects library
- Replaces (only if measured): the loop bodies f_81337e80, f_8125b9c0, f_8125f0e0, f_8125ff80 (about 10,000 vector operations, each an emulated lane operation) inside the vendor effect library (about 2,500 functions, 213,000 lifted lines).
- Gain: NOT MEASURED (counter G9); decision rule: do nothing if the effect update costs under 0.5 ms in the Market and in Hyrule Field. Size if justified: 15 days.

### WP12 Physics stepping
- Replaces (only if the numbers ask): the dispatcher of the vendor physics library's tasks (f_8349a510 queue) and, later, hot kernels; keeps the library, the write-back and the listeners (they call actor code). The step runs twice a frame (two worlds) in six stages (listeners, hand-over gate, write-back, preparation, input build, library step).
- Gain: NOT MEASURED (counter G10: per-stage wall times). Size if justified: 15 days (dispatcher), 30 or more for kernels.

### WP-G GPU work (the large one, owner decision)
- What it covers: the resolution-independent GPU cost (passes 5.2 ms, dispatches 3.2 ms, barriers 0.5, upload buffer 0.5, write-back 0.4 ms in Kokiri) and the resolution-dependent part (about 6 ms between 100 % and 50 % scale: perf-plan, PASS1 and GPU11). Measured levers so far: volumetric fog off, +2.7 to +5.2 % fps; barriers with no hazard folded (0.37 to 0.25 ms); async compute: closed (0.02 to 0.08 ms of the compute runs beside graphics because every compute run depends on the graphics before it); shader optimisation: closed (no gain); variable-rate shading: slows the 5070, 1 ms candidate on the 3050; upscaler quality settings: DLSS at a fixed 67 % gave +1 to +8 % (CUM2).
- Expected gain: NOT MEASURED against the 8.33 ms goal. Without a decision here, 120 fps on the 3050 is out of reach in the Market whatever the CPU packages do (section 1.3). Candidate work: removing duplicated passes (foliage mesh pass drawn twice, 1.5 ms; grass 1.08 ms; fog 0.7 to 0.8 ms), a lower internal resolution profile with the upscaler, frame generation (three generators exist: the HUD must stay out of the interpolated picture: perf-plan, FG1). Size: not estimated. This package has its own measurement plan (counters G2, G11).

## 3. The order

### 3.1 Dependency graph

    WP0 (harness) --+--> WP1 (scheduler) --+--> WP8 (AI walker)
                    |                       \--> WP3 (flat draw array) --+--> WP5 (culling and batch)
                    |                                                    \--> WP7 (parameter family)
                    +--> WP2 (loader)
                    +--> WP4 (skinning palette)  (before the VR arm hook is finalised)
                    +--> WP6 (text appends), WP9 (animation), WP10 (particle scan)
                    +--> WP11, WP12 (only if measured)
    WP-G (GPU) is independent of all of them and must run in parallel from day 1.

### 3.2 Recommended sequence (the most milliseconds first, a playable game after every step)

1. WP0 (4 days), and the counters G1 to G11 of section 5.
2. WP-G measurement and the owner's profile decision (days 1 to 5): it decides what 120 fps means.
3. WP6, WP10 (6 days, small, safe: they warm up the harness).
4. WP1 (about 20 days): the largest proven game-chain gain.
5. WP3 first emitter (the recording items) (about 20 days), then the other emitters; WP7 and WP5 after.
6. WP2 in parallel with 4 and 5 (a second agent).
7. WP8 and WP9 after WP1.
8. WP11 and WP12 only on numbers.

### 3.3 Milestones on the 3050 (Market, 1440p profile unless stated)

| Milestone | Frame budget | Needs |
|---|---|---|
| 80 fps | 12.5 ms | all three chains at or under 12.5 ms: game chain (WP1), replay chain from 18.08 to 12.5 (WP3, about 5.6 ms to find; INFERRED reachable with fewer, larger submits plus WP3), GPU from 18.9 to 12.5 (render scale about 60 %: the 50 % figure is 13.55 ms, NOT MEASURED at other scales: counter G2) |
| 100 fps | 10 ms | the above plus the resolution-independent GPU part under 10 ms (today 10.1 to 11.7): WP-G removes at least 1.7 ms |
| 120 fps | 8.33 ms | everything above, the replay chain at 8.33 (about 9.75 ms to find: WP3 plus a submit-count reduction), and the resolution-independent GPU part at or below about 6 ms at 50 % scale (5 to 6 ms removed: WP-G) |

## 4. Constraints

- Nothing of the game in the repository or in releases: the packages replace engine-side code; they read the game's data only at run time from the player's own installation.
- Lifted gameplay code is never distributed: the hybrid keeps the lifted functions as the fallback built on the player's machine; a native package must never require shipping a lifted function.
- The hybrid must work in every area: a package that covers 95 % of cases keeps its lifted fallback for the rest (switch plus per-function hash gate).
- Windows and Linux: no Windows-only threading primitives in a package's core (use a wrapper); the wake mechanism uses futex-equivalent primitives on both.
- Cards without mesh shaders: the draw-array consumer must keep the no-mesh path (the mesh stages run as compute: about 11 ms on the low-end laptop test, perf-plan LAPTOP1).
- 8 GB of video memory: the pool arena of WP2 and any new GPU-side array (WP3, WP5) count against it; the texture cache is already capped at 4 GB.
- Mods: RomFS files and code patches change the game's functions. Every native replacement is gated by the hash of the function it replaces (the existing hash-checked gates); a patched function makes the package step aside for that function. Files read by WP2 are keyed by the game's own request keys, so replaced files work.
- VR and co-op hooks: they wrap game functions. Which packages would move them: WP3 (render-target binding helper f_802f3420 and the pass begin methods f_83795c90 / f_802f37b0: the HUD panel redirect; view setup f_804e61f0: the second eye), WP4 (the pose-to-palette point f_81500200: the arm override hook must stay before the palette is written; if the palette is made in the pose task, the hook moves to the end of that task), WP5 (view and culling: the second eye), WP9 (the pose writer chain: hooks at the pose array), WP1 (the create/delete handler f_83ad0bf0 and the actor stage: co-op body creation; the proc state words), WP7 (listener broadcast: none expected). Packages that leave the hook points alone: WP2, WP6, WP8, WP10, WP11, WP12. Each package's note must list the hook points it touches before it ships.

## 5. Open questions and counters

### 5.1 Questions for the owner (decisions only he can take)

1. What does "120 fps on the 3050" mean: which resolution and quality profile (1440p native; 1080p; an upscaler at 67 % or 50 %; frame generation counted or not)? The GPU measurements (section 1.3) show that native 1440p cannot reach 8.33 ms in the Market even at 50 % scale without GPU work.
2. Is losing a graphics option (volumetric fog off, lower shadow quality, foliage density) acceptable as part of the 120 fps profile?
3. Which scenes decide the target: every area, or the Market and Field only?
4. Is one frame more of latency acceptable if it helps (deeper pipelining)?
5. How much memory may the loader pre-commit on a 16 GB machine?
6. Priority between steady frame rate (WP1, WP3) and zone-change hitches (WP2).

### 5.2 Counters still wanted, by the package they unblock

| Id | What | Unblocks |
|---|---|---|
| G1 | idle-poll counts and thread CPU time of the six executors, per frame, on the 3050 (also the game main-thread chain: G3) | WP1 |
| G2 | GPU frame time at 100, 75, 67, 60, 50 % scale on the 3050, per scene | WP-G, milestones |
| G3 | the game chain's wall times (calc group, 54-job pass) on the 3050 | budget table |
| G4 | the three job descriptions' edge tables (predecessor ids per job) | WP1 |
| G5 | page-fault count by thread during pool writes at a warp | WP2 |
| G6 | submits per frame and driver time per submit on the 3050 | WP3 |
| G7 | time of the batch job's three parts (instance lists, uniform writes, record) | WP5 |
| G8 | time in the text-builder appends | WP6 |
| G9 | per-frame time and call count of the effect update and its four loop bodies | WP11 |
| G10 | per-stage wall time of the world step, both worlds | WP12 |
| G11 | the set parameter names and values of the parameter family, 600 frames, dynamic resolution on and off | WP7 |

Previously requested counters stay valid (map list: counters 40 to 87).

## 6. Status of this draft

First complete draft. Gaps are marked NOT MEASURED or OPEN. The fifth counter batch (main PC) will refine the budget table and the gains marked INFERRED.
