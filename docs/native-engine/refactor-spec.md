# Refactor specification, third version (30 November 2026)

Copyright (C) 2026 Sacrappy. Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

## One-page summary for the owner

Where the 19 ms go (RTX 3050, Market). Three things run side by side and the slowest sets the pace. The graphics card needs about 18.9 ms at 1440p. Our layer that turns the game's drawing orders into real graphics calls and hands them to the driver takes about 18 ms, 10 of them inside the driver. The game's own code takes about 9.5 ms on the main PC; on the 3050 it is not measured yet and is probably higher (section 1.2). All the frame's draws (420 in the Market) are issued inside one stage of that code, mostly by worker threads.

What rewriting the game's code can give. It is the smallest of the three. A native scheduler and native kernels could save 2 to 3.5 ms on the game's side and 1 to 3 ms of processor time spread over the threads, which also frees cores for the other two. Alone it will not move the 3050's frame rate much, because the other two stay near 18 ms until they are reworked.

What it cannot give. 120 rendered frames a second. The graphics card alone needs 13.55 ms even at half resolution, and 11.7 ms of that does not shrink with resolution. Taking every lever measured so far (remove our emulation layer 1.2 ms, barrier work up to 1.9 ms, fog off 0.6 to 1.1 ms) still leaves 9.3 to 9.8 ms at half resolution: above 8.33.

Three decisions asked of you. (1) What "120 fps" means: rendered frames, or presented frames with frame generation, and at which resolution (half resolution with an upscaler?). (2) May graphics options be lowered for the 120 profile (fog, shadow size, grass)? (3) Which scenes count: the Market and Hyrule Field only, or every area?

Work order proposed: measure the graphics card at several resolutions first, then rewrite the draw submission, then the scheduler, with the small safe items beside them.

---

Purpose: what a full x86_64 engine side must do, piece by piece, to reach at least 120 fps (8.33 ms a frame, end to end) on the RTX 3050 / i5-10400F PC, written so that the owner can choose the order and so that an agent can be given one work package at a time. Written in our own words from the map of the lifted code and from run counters. It holds no lifted code, no decompiled text and no game data. Function names are ours; addresses are guest addresses (module base 0x80000000).

Tags: MEASURED-3050 (recorded on the RTX 3050 PC), MEASURED-MAIN (recorded on the main PC, Ryzen 7 7800X3D / RTX 5070), READ (seen in the lifted code), INFERRED (deduced, basis given), NOT MEASURED (no record: the counter that would give it is named). Sources: "map counters" = the run-time counter files of the map (COUNT1 to COUNT4, 29 November, main PC at a 60 fps limit; COUNT5, 30 November, main PC, shared with other agents, probe builds that ran at 25 to 40 fps: its absolute times are inflated and are used only for counts, structure and shares); "measures-27" = docs/research/measures-2026-11-27.md; "perf-plan" = docs/research/perf-plan-2026-11.md; "replay-cost" = docs/research/replay-cost.md; "gpu-pass" = docs/native-engine/gpu-pass-cost.md; "gpu-3050" = docs/native-engine/gpu-cost-3050.md; "engine-map" = docs/native-engine/engine-map.md; "refactor-design" = the design note of the map (section 9, v2).

## 1. The target and today's numbers

### 1.1 Today's frame rates (what is on record)

| Machine and scene | fps | Tag, source |
|---|---|---|
| RTX 5070 / 7800X3D, Hyrule Field | 124 to 126 | MEASURED-MAIN, perf-plan baselines (22 Nov) |
| RTX 5070 / 7800X3D, owner's 22-minute session | 130.4 | MEASURED-MAIN, perf-plan baselines |
| RTX 3050 / i5-10400F, Market, camera turning, order thread on | 59.2 and 59.9 (two rounds); off: 57.1 and 55.6 | MEASURED-3050, measures-27 s.1, list r4 |
| RTX 3050, Hyrule Field, same conditions | 65.9 and 66.0 (on); 65.4 (off) | MEASURED-3050, measures-27 s.1 |
| RTX 3050, Kokiri Forest | 73.68 | MEASURED-3050, perf-plan 25 Nov table |
| RTX 3050, Market, profiled frame | 19.45 ms (about 51 fps) | MEASURED-3050, perf-plan LIFT3 row |
| RTX 3050, Market, GPU-time runs at 1440p 100 % | about 50 fps, GPU 16.1 to 16.3 ms | MEASURED-3050, gpu-3050 lists A to E |
| RTX 3050, 1 % low in Market | 39 to 43 fps | MEASURED-3050, measures-27 s.1 |

The 120 fps target is already met on the main PC and is about a factor two away on the 3050 (Market 17 to 19.5 ms against 8.33 ms). The resolution of the list r4 runs is not stated in the cited lines (NOT RECORDED there); the GPU-time runs (gpu-3050, gpu-pass) are 1440p, 100 % render.

### 1.2 Where a 3050 frame goes: three chains that overlap

A frame is the longest of three chains that run one behind the other (a pipeline): the game threads, the replay thread (which turns the game's recorded command buffers into the real graphics API and submits them), and the GPU. On the 3050 in the Market the two chains that are measured are both close to the frame time.

| Chain | Today, RTX 3050, Market | Tag, source |
|---|---|---|
| Replay thread (Presentation Thread) | 18.08 ms of the 19.45 ms frame: 10.23 ms driver and system time under the queue submits, 6.89 ms renderer code, about 0.96 ms other | MEASURED-3050, perf-plan LIFT3 row |
| GPU, 1440p at 100 % scale | 17.5 to 18.9 ms (several runs: 18.90, 18.1, 16.1 to 16.3 in the lists of gpu-3050); at 50 % scale 12.6 to 13.55 ms; the part that does not scale with resolution 10.8 to 11.7 ms | MEASURED-3050, perf-plan GPU11 row, gpu-pass B3, gpu-3050 |
| CPU total | game threads 68 ms of CPU a frame plus the replay's 20 ms: 88 ms, 4.4 of the 6 cores, at a 60 fps limit | MEASURED-3050, replay-path notes of the map (TRACE1 / LIFT3) |
| Game main-thread chain, wall time | calc group (the 84-job description run) 4.3 ms, 54-job pass 4.9 ms, 8-job pass 0.19 ms, 18-job pass 0.09 ms: about 9.5 ms (Field: 5.1, 4.6, 0.27, 0.15), steady play, 60 fps limit, translated runner; under the COUNT5 probes (40 fps, shared PC) 11.5, 7.5, 0.23, 0.10 ms: not comparable, same order of structure | MEASURED-MAIN, map counters COUNT1 s.1 and COUNT5 counter 60 |

The 3050's game chain on its own is NOT MEASURED (counter G3 below). On the main PC it is about 9.5 ms against 8.33: close there. The earlier wording "close" does NOT carry over to the 3050: the i5-10400F has a slower core than the Ryzen 7 7800X3D, and the repository's docs hold NO record of the ratio of their single-thread speeds (no benchmark of either processor in docs/research or docs/native-engine). INFERRED, clearly an assumption: if the i5's single-thread speed is 1.4 to 1.6 times slower (a general-benchmark figure, not verified here), the main-thread chain would be about 13 to 15 ms on the 3050, that is 4.5 to 6.5 ms above the budget, and not "close". The measured fact that points the same way: the 3050's 6 cores are 4.4 busy at a 60 fps limit (88 ms of CPU a frame). On the 3050 the replay chain and the GPU chain are the two chains measured near the frame time; the game chain is probably a third critical one. Counter G3 replaces this assumption by a measurement.

### 1.3 The decisive finding for the target

At 120 fps the GPU chain alone must fit 8.33 ms. MEASURED-3050: the GPU frame in the Market is 17.5 to 18.9 ms at 1440p 100 % and 12.6 to 13.55 ms at 50 % render scale; 10.8 to 11.7 ms of it does not scale with resolution (Kokiri 10.1, Hyrule Field 10.6). Even with infinitely fast CPU code, the 3050 cannot reach 120 fps in the Market at 1440p, nor at 50 % scale, with today's GPU work. The target therefore needs the CPU packages AND the GPU work package (section 2, WP-G), or a quality profile that carries the 120 fps promise (an owner decision, section 5). The milestones of section 3 are given with that in mind.

### 1.4 Budget table (RTX 3050, Market; three chains, each budgeted at 8.33 ms; stages sum to 8.33 inside a chain)

Stages in a chain run one after another; the chains overlap by pipelining, so the frame time is the longest chain. "Gap" = today minus budget. Budgets are proposals for the owner to confirm. The "Basis" column says what kind of figure the "Today" column is.

Game main-thread chain (wall time):

| Stage | Today (ms) | Basis | Budget (ms) | Gap (ms) |
|---|---|---|---|---|
| Calc group = the 84-job description's run (culling, batch jobs, graphics jobs, executor gates, sound; ALL the frame's draws are issued here, 420 in the Market, 348 of them on workers) | 4.3 | MEASURED-MAIN (COUNT1 s.1; COUNT5 counter 60); 3050 NOT MEASURED | 2.2 | +2.1 |
| 54-job pass (module jobs including the actor stage job; the stage job's 4.6 to 5.3 ms a call is almost all waiting in its bracket) | 4.9 | MEASURED-MAIN (COUNT1 s.1, COUNT4 counter 35) | 3.6 | +1.3 |
| 8-job and 18-job passes | 0.28 | MEASURED-MAIN (COUNT1 s.1) | 0.3 | 0 |
| (inside the calc group) culling, six threads in lockstep | 1.2 | MEASURED-MAIN (COUNT4 counter 36) | 0.6 | +0.6 |
| (inside) recording items and GPU readers | 0.04 and 0.07 | MEASURED-MAIN (COUNT4 counter 36) | 0.1 | 0 |
| Hand-over and slack | not measured | NOT MEASURED | 2.23 | - |
| Sum (without the nested rows) | about 9.5 | MEASURED-MAIN | 8.33 | about +1.2 |

Replay chain (Presentation Thread):

| Stage | Today (ms) | Basis | Budget (ms) | Gap (ms) |
|---|---|---|---|---|
| Renderer code: memory work, pre-sync, dry loop, small command buffers, own segment, join | 6.89 | MEASURED-3050 (perf-plan LIFT3) | 3.2 | +3.7 |
| Queue submits (driver and system time) | 10.23 | MEASURED-3050 (perf-plan LIFT3) | 4.3 | +5.9 |
| Present | 0.39 on the main PC; 4.2 of 24.3 ms in an older 3050 trace; current 3050 NOT MEASURED | MEASURED-MAIN / old MEASURED-3050 | 0.3 | unknown |
| Other | 0.96 | MEASURED-3050 (perf-plan) | 0.53 | +0.43 |
| Sum | 18.08 | MEASURED-3050 | 8.33 | +9.75 |

GPU chain (1440p, 100 % scale):

| Stage | Today (ms) | Basis | Budget (ms) | Gap (ms) |
|---|---|---|---|---|
| Game's own graphics passes (180 spans, 2,220 draws, about 66 microseconds a pass) | 11.87 (serialised profile, shares right, sums about 8 % high) | MEASURED-3050 (gpu-pass B3) | 4.6 | +7.3 |
| Game's own compute (153 spans; about 100 of 168 spans on the main PC are 1x1x1 or tiny) | 4.02 | MEASURED-3050 (gpu-pass B3) | 1.8 | +2.2 |
| Game barriers | 0.42 | MEASURED-3050 (gpu-pass B3) | 0.3 | +0.1 |
| Our emulation: 21-22 Nov (readback refresh 1.02, write-back copies 0.93 for 52.7 MB, mirror sync 0.25, upload-buffer barriers 0.21, texture uploads 0.4, mesh argument conversion 0.12, events 0.06) 2.9 to 3.1; after the lazy write-back merge (write-back 0.41, upload buffer 0.65, mesh conversion 0.12, events 0.06) about 1.2 | MEASURED-3050 (gpu-pass B3; gpu11 rows; the 1.2 is INFERRED by adding rows) | 0.8 | +0.4 (today) |
| Present blit, untimed passes | 0.07 to 0.66 | MEASURED-3050 (gpu-pass) | 0.4 | up to +0.3 |
| Sum (serialised rows of 21-22 Nov, about 8 % high; the latest unprofiled total is 18.90 ms: gpu11) | 18.1 to 18.9 | MEASURED-3050 | 8.33 | +9.8 to +10.6 |

Reading: the gaps of the three chains are +1.2 ms (game, main PC), +9.75 ms (replay, 3050) and +9.8 ms (GPU, 3050). A refactor of the lifted game code alone, however complete, moves only the smallest of the three; and on the 3050 it moves the frame time only after the other two have come down.

### 1.5 Total CPU (a second budget)

The i5-10400F has 6 cores: at 120 fps each frame has 8.33 ms on each core, about 50 ms of CPU a frame in total at the very most, with nothing left for the system and the driver. Today the game threads alone use 68 ms of CPU a frame and the replay 20 ms (88 ms at a 60 fps limit; MEASURED-3050; INFERRED not to shrink by itself at 120 fps). Part of the game's 68 ms is waiting that costs CPU: idle executors poll every 100 microseconds and, below 1 ms, the host turns the sleep into a yield loop (READ for the sleep; the share of the 68 ms is NOT MEASURED: counter G1).

## 2. The work packages

Each package states: what it replaces, native design, expected gain with its basis and the CHAIN it acts on (game, replay, GPU or CPU total) and whether that chain is critical on the 3050, risks, proof, dependencies, size in agent-days (INFERRED from the size of the code replaced), and whether it ships alone behind a switch (all do: the lifted path stays as the fallback until a package has run an area for a release).

### WP0 Measurement and equivalence harness
- Replaces nothing. Provides: a fixed-input replay of 600 frames per scene (Market, Hyrule Field, Kokiri), a per-frame hash of the recorded draw sequence, a per-frame checksum of the physics state of 50 actors, pixel captures at fixed frames, and the counter set of section 5.
- Chain: none. Size: 4 days. Ships alone: yes. Depends on: nothing.

### WP1 Scheduler without the idle poll and without the executor bracket
- Replaces: the actors' dispatcher f_8004ab40 (6,515 lines; a lock-free task graph over actor "procs": 51 compare-and-swap sites, 41 indirect job calls, 7 lock sites around the ready heap, one 100 microsecond sleep for idle executors, two blocking waits, six core-number lookups), the stage bracket (f_806afae0, f_806afe70, f_806b0260, lane release f_83acf9b0 / f_83acfa30), the executor gate f_83b001c0 and its forward f_83acfb90, the job-group runner f_8007fe60 and builder f_80070ea0 (called five times a frame from the main thread, always with the same four descriptions).
- The real graph (MEASURED-MAIN, COUNT5 counter 62; the edge tables of G4 are answered): FOUR job descriptions: 8 jobs / 12 edges (run at 0x80070d5c; longest chain 3), 54 jobs / 93 edges (0x80706d40; 7 roots; longest chain 10), 18 jobs / 18 edges (0x80707318; longest chain 5), 84 jobs / 140 edges (0x802ead44, the calc step's group; 4 roots; longest chain 23, six fork/join groups twelve stages deep plus a side branch). The main thread runs them one after another each frame: the 54-job pass, then the 84-job run (the render stage: a sequential pipeline of parallel groups, containing all the draws). Wall times under the COUNT5 probes (shared PC, 40 fps): 7.5 ms and 11.5 ms in the Market (5.2 and 11.3 in the Field); unprobed (COUNT1): 4.9 and 4.3 ms. The critical path inside a frame is therefore the two runs in sequence; inside each, the longest job chain (10 and 23 jobs).
- Native design: a fixed pool of workers sized to the machine; a task graph with explicit dependency counters built once per description from the edge tables above (not rebuilt every frame); one shared wake mechanism instead of a poll and one event per executor; the proc life-cycle words (+452, +1104, +1116) kept as atomics because lifted code reads them; the four-phase chain (f_806b0e80) kept as barriers; the deferred-commit step (f_83afbfb0) kept serial and locked; the delegate loop kept in order. The 41 actor update calls stay lifted. With the graph known, the native scheduler can start the next group's jobs the moment their predecessors finish instead of at a group barrier (INFERRED: the largest scheduling gain beyond removing the wait).
- Contract: same proc state words, phase order, commit order and lock, stage flag word and re-entry guard, step values published before any proc runs, lane identity per thread.
- Chain: GAME chain, and CPU total. Not the critical chain on the 3050 today (the replay and GPU chains are). Expected gain: INFERRED 2 to 3.5 ms of the game chain (MEASURED-MAIN basis: the stage job waits about 5.0 ms of its 5.3 ms in the bracket; 8 gates at 0.685 ms each = 5.5 ms of thread time; the wall gain is bounded by the slowest executor). Locks are NOT a lever: COUNT5 counter 71 found no wait above 20 microseconds a frame and no hold above 50 microseconds a frame at the dispatcher, the deferred commit or the commit slot; the only large hold on the main thread is the lock around the whole 84-job run (19.7 ms, one a frame). CPU total: the polling cost is NOT MEASURED (counter G1).
- Risks: lost wake-ups (a stall of a frame or a deadlock); a changed order inside a list (physics and AI diverge); lifted code taking the old lock around structures now lock-free; priority inversion once idle executors stop burning a core.
- Proof: replay of 600 frames: per-frame draw-sequence hash and physics checksum equal to the lifted scheduler's; job-order log equal; idle polls per executor fall to zero; gate wall time (685 microseconds) falls; frame time not worse.
- Size: 15 to 20 days. Depends on WP0. Ships alone: yes.

### WP2 Loader into a pre-committed memory pool
- Replaces: the decode and load chain on the two loader threads (decoder f_80108da0; one caller chain 0x80524ff8 <- 0x836e6278 <- 0x801b7e6c; 3,804 calls in one warp: MEASURED-MAIN, COUNT4), the pool-arena commit, the wait on file close; keeps the request contract (get-or-wait f_8002f220, 61 callers; request side f_801bb8e0 and f_81213920 feeding f_836e0860; release f_836e5fe0).
- Native design: an I/O thread pool honouring the same keys; decompression (zstd with the game's four dictionaries) writing into an arena committed and touched before use; graphics-object creation as a native job writing the pool in place; dirty-page marks for every page written (the host replays only marked pages).
- Chain: none in steady play (no frame-rate gain); it acts on the zone-change hitches. Measured basis: 40 of 53 stutters at Market entry (perf-plan); a 2.28 s frame was a 1.8 s read-back wait, 277 ms of upload and 306,000 page faults (measures-27); longest frame after a warp 122 to 1,725 ms (measures-27). Who takes the faults: NOT MEASURED (counter G5).
- Risks: commit size beyond free RAM on 16 GB machines; decoding into pages already captured by the host; a half-written texture read by a compose step; a wrong dictionary for a rare file kind (fall back to the lifted decoder).
- Proof: per-request hash of decoded bytes, lifted against native, over a Market to Field warp and back; per-thread page-fault counts; the longest frame after a warp; pixel equality on the loaded zone.
- Size: 8 to 12 days. Depends on WP0. Ships alone: yes.

### WP3 Flat draw array and native submission
- What the measurements changed (COUNT5, MEASURED-MAIN): all the frame's draws are issued inside the 84-job run: 420 a frame in the Market (348 on the module workers, 72 on the main thread) and 679 in Hyrule Field (566 and 109), counted at the host's draw entry points; the other three runs issue 0 to 1.6. The per-draw recorded lists (the recorder f_806002e0, the commit f_8007de00) and the recording items (f_80084de0) are NOT the steady source: the recorder runs 0.4 to 1.9 times a frame, almost all in bursts at zone start, and the recording items 0.00 to 0.02 items a frame. The earlier counters' 1,144 and 984 draws were counted at another point and are not reconciled with these (counter 91). The earlier statement that about 60 % of the draws come from the recording items is withdrawn.
- Replaces: the host's per-call recording of the draw stream (the jobs write NVN calls through the host's draw entry points into host-side records) and the host's replay of it; the lifted jobs keep issuing the draws at first. The first emitter to convert is the one measured: the batch job f_8009bb80 (about 64 draws a frame through three draw stubs in the host's low code region, plus its other indirect calls: f_80517330 about 70 calls, f_800a8770 50, f_80ddcb00 7.5, f_814fb9a0 4 a frame). About 350 of the 420 draws come from job items of the 84-job description that are not yet attributed (56 jobs of class 0x84c36c88, 8 of classes 0x84c37100 / 28 / 50, about 13 of one tagged id, 7 of class 0x84c7c968): counter 91 (draws by job class and run method) must come first; the emitter list of this package is that table.
- Native design: one record per draw (pass, sort key, pipeline and state identifiers, vertex and index references, uniform-block addresses and ring slot, textures, counts) written by the jobs (or by the host's draw entry points on their behalf) into per-thread arrays, merged by an explicit sequence number, consumed by one native submit loop that does the state diff itself; view data kept out of the record so that a second view reuses the array; the old path kept running during validation for A/B comparison.
- Contract: draw order inside a pass, the uniform blocks and their dirty marks written before the replay copies them, the one-frame-late reading of GPU results (culling stamp, big lists, exposure ring), the pass-begin helper f_802f3420 (1.3 to 2.1 calls a frame, all from f_802f37b0: the 2D layer is a pass inside the 84-job run).
- Chain: REPLAY chain (critical on the 3050: 18.08 ms). Expected gain: INFERRED 1 to 3 ms of the 6.89 ms renderer part. Basis: per draw the replay spends about 3.6 microseconds of CPU (replay-cost, main PC Market); with 420 draws a frame that is about 1.5 ms of summed CPU (COUNT5 count) and with the earlier 1,144 about 4.1 ms (COUNT2 count): the range reflects the two counts. The 10.23 ms of driver and system time under the queue submits (MEASURED-3050) is not removed by a faster loop; it falls only with fewer and larger submits (about 14 to 22 a frame; counter G6). Earlier per-draw levers gave 0.1 to 0.3 ms each (replay-cost s.5).
- Risks: ordering across threads (the jobs run on the workers, 83 % of the draws); indirect and instanced draws whose arguments are written by compute; VR second eye.
- Proof: the same frame from the old path and from the flat array in one session (A/B): pixel identical on fixed-camera captures and a 600-frame replay, per pass; per-pass draw counts and sequence hashes equal; host state changes and replay time per frame not higher.
- Size: 30 to 40 days. Depends on WP0, counter 91; WP1 helpful. Ships alone: yes.

### WP4 Skinning: palette in the pose task
- Replaces: the palette writer f_81500200 (71 to 82 calls a frame on the main thread in the Market and Field, 29 to 88 in the forest: MEASURED-MAIN, COUNT5; reached through f_8002a5a0 from the batch job f_8009bb80; 0.08 ms a frame in the map's earlier ranking, not separated by a counter) and the guest-memory pose read. The pose is produced by the animation step f_801d7ac0 (14.6 calls a frame in the Market on the executor threads, finishing 2 to 6 ms into the frame, 8 to 18 ms before the first palette write in 4 of 5 captured steady frames; MEASURED-MAIN, COUNT5 counter 78): the vendor animation library chain that an earlier reading named (f_8189b0e0 and its callers) NEVER runs. The store that fills an animated actor's pose entry is not identified.
- Native design: write the 3x4 palette matrices (48 bytes per joint) straight into the upload buffer at the end of the animation step, using the skeleton's smooth-matrix table; a small SIMD loop.
- Chain: GAME chain (not critical on the 3050). Expected gain: about 0.1 ms (INFERRED from the earlier ranking); its worth is VR (section 4) and the removal of a guest-memory copy. The pose-before-palette order holds in steady frames, not proven in hitch frames. Risks: joint order; the palette must land before the buffer is captured. Proof: palette bytes equal to the lifted writer's for 100 lists; pixel test. Size: 4 days. Depends on WP0, WP9 helpful. Ships alone: yes.

### WP5 Culling and view setup
- Replaces: the culling job f_800998a0 (once per thread per frame, six calls, 1.2 ms each in lockstep: MEASURED-MAIN, COUNT4 counter 36), which also runs the camera module's view build f_8035a8c0 (once a frame: it writes all four fields of the camera block, MEASURED-MAIN COUNT5 counter 42), view setup f_804e61f0 and f_80822260 (which copy the camera block into the view object and the pass item), and the batch job's instance and uniform building (f_8009bb80 family: not separated by a counter). The camera build is also the late-latch point for a head pose (after f_8035a8c0, before the copy in f_804e61f0).
- Native design: frustum culling over flat object arrays in SIMD; GPU occlusion results consumed one frame late with a stamp (the game's own rule for the culling result); instance records (112 bytes) written directly.
- Chain: GAME chain (not critical on the 3050). Expected gain: up to 1.2 ms of game-chain wall time, INFERRED about 0.6 ms after SIMD; the batch job's share is NOT MEASURED (counter G7). Risks: results must stay identical to the GPU culling stamps. Proof: culled-list equality against the lifted job per frame; pixel test. Size: 12 to 18 days. Depends on WP3. Ships alone: after WP3.

### WP6 Text-building appends
- Replaces: the one-byte append function f_85046500 (4,230 calls a frame, each one byte, through one wrapper; about 2,600 from an identifier builder at 0x80719a68 on the six executor threads, building identifiers and resource paths: MEASURED-MAIN, COUNT4 counter 37) and the guest memory move f_8575cdc0 around it (6,164 calls and 149 KB a frame: MEASURED-MAIN, COUNT3).
- Native design: a native string builder, or a cache of the generated identifiers and paths.
- Chain: CPU TOTAL (threads that are mostly not on the game chain's critical path). Expected gain: INFERRED 0.2 to 0.5 ms of thread time (6,100 calls through a page-marking move); NOT MEASURED in ms (counter G8). Risk: low. Size: 3 days. Ships alone: yes.

### WP7 The per-pass parameter family
- Replaces: the six listener variants of one family (f_80074b60, f_80076e60, f_8034dac0, f_80350b40, f_80352340, f_831f25a0; about 9,000 lifted lines with helpers f_8034c1b0, f_8034cea0, f_80350060) and the lock around their broadcast (f_80076cd0, mutex at 0x84eb5440).
- What the family does (READ): per pass, it looks shader parameters up by name in the pass's parameter-set object and sets them (the dynamic resolution ratio is computed from two words of the view descriptor), and it reads the GPU result rings (exposure ring f_80357060, small ring f_80354060 with about 65 reads a frame, f_8034f440).
- Native design: the named parameters supplied by the native renderer, ring results consumed one frame late with a stamp, the listener list read without the lock (it only changes at start-up).
- Chain: GAME chain and, through the 65 invalidate waits, the REPLAY / GPU chains. Expected gain: MEASURED-MAIN lock-held time 1.2 to 1.5 ms a frame summed over threads (10 holds of about 147 microseconds, never waiting): thread-time saving, INFERRED 0.3 to 0.6 ms of wall time. The read-back waits: MEASURED-3050 that disabling them gives +3 % fps (42.0 to 43.4 fps: gpu-pass B3, a switch test), so the bound for removing the waiting part is about +3 % on the 3050. Risks: exposure and dynamic resolution must give the same pictures. Proof: parameter value log equal; exposure test scenes; pixel test. Size: 10 to 15 days. Depends on WP3. Ships alone: yes.

### WP8 AI node walker
- Replaces: f_800e98c0 (about 5,270 distinct nodes a frame in the Market, 5,700 calls, 3.0 ms exclusive summed over the executors: MEASURED-MAIN, COUNT4 counter 38) and its skip tests in callers.
- Native design: a native tick for the common node kinds, the rest through the lifted walker; node tree data read in place.
- Chain: CPU TOTAL and the GAME chain's slowest executor. Expected gain: up to 3.0 ms of thread time; INFERRED about 1 ms of game-chain wall time. Risks: node semantics (blackboard reads, virtual calls). Proof: node result log equal per frame. Size: 20 days. Depends on WP1. Ships alone: yes.

### WP9 Animation node evaluator
- Replaces: the animation step f_801d7ac0 (14.6 calls a frame in the Market: MEASURED-MAIN, COUNT5 counter 78; the actual per-frame pose producer) and the node evaluator f_801d99a0 under it (541 calls a frame, 2.0 ms, no dominant node kind: MEASURED-MAIN, COUNT4 counter 39); f_80c934b0 and f_8030b390 run only in the burst at actor creation (COUNT5).
- Native design: SIMD evaluation of all node kinds (a leaf function; clip entries stay in guest memory).
- Chain: CPU TOTAL / GAME chain. Expected gain: INFERRED 1.4 to 1.6 ms of thread time (basis: 2.0 ms measured, a native speed-up of 3 to 5 times estimated from floating-point emulation cost). Risks: bit-exact floating point. Proof: pose matrices equal to the lifted ones on 50 actors over 600 frames. Size: 12 days. Depends on WP0. Ships alone: yes.

### WP10 Particle state scan
- Replaces: f_80364080 (about one call and 0.4 ms a frame in total, 5,000 slots a call, one lock call per slot, about 5,000 lock calls a frame: MEASURED-MAIN, COUNT2 and COUNT3) and its GPU invalidate wait.
- Chain: CPU TOTAL. Expected gain: about 0.2 ms of thread time (the lock cost, MEASURED-MAIN) plus one invalidate wait. Size: 3 days. Ships alone: yes.

### WP11 Effects library
- What runs (MEASURED-MAIN, COUNT5 counter 66): the effect-set update f_81270540 is entered 37 times a frame in the Market (28 in the forest, 26 in the Field) and the renderer module f_8128e0c0 3.4 times; the setup function f_8126f660 and the two draw-side functions an earlier reading named (f_80ddd1b0, f_836d4500) are NEVER entered. The loop bodies named earlier (f_81337e80, f_8125b9c0, f_8125f0e0, f_8125ff80) were not counted. Time in the partial counts: below 0.2 ms a frame (a complete time was not obtained: counter G9 remains).
- Decision: leave the library lifted unless a complete measurement shows more than 0.5 ms a frame in the Market or the Field. No package until then. Size if justified: 15 days.

### WP12 Physics stepping
- What runs (MEASURED-MAIN, COUNT5 counter 69): the world-step driver f_803749e0 is called twice a frame, each time on a different executor, 2.0 ms a frame summed over threads in the Market (1.15 Field, 0.92 forest), of which 97 % is the call to f_803799c0 (the world step proper); the hand-over function f_80374d80 waits about 1 microsecond; the six other addresses an earlier reading used as stage markers are 6-line functions that return a constant and are never entered. Peaks: 19.8 ms (Market), 242 ms (Field), 11.6 ms (forest).
- Decision: not a steady-frame lever (about 2 ms of thread time spread over executors). Only the spikes matter (hitches): a spike log is the next step (counter G10 partly answered). No package.

### WP-G GPU work (the large one; owner decision)

#### What the 3050's GPU frame is made of (MEASURED-3050, Market, 1440p, 100 % scale unless said)

Sources: gpu-pass B3 (serialised profile of 4,228 frames: shares are right, sums about 8 % high against an unprofiled 17.5 to 18.1 ms), gpu-3050 (lists A to F), gpu11 (matrix 60 to 63), pass1 (pass map). "Scales" says whether the cost falls when the internal resolution falls (the lowest level the game offers is 50 %; "fixed" = does not scale with pixels). Pass and program names are not given here (they are identifiers of the game's own programs); each row is described by what it draws.

| # | Pass or span | What it draws | ms at 100 % (Market) | ms at 50 % | Scales with resolution | Basis |
|---|---|---|---|---|---|---|
| 1 | Full-screen colour pass, once a frame | a screen-sized lighting/colour pass, 11 samplers, about 1,800 fragment instructions | 1.06 | not recorded for Market | yes (pixel work) | gpu-pass per-pass ranking, rank 1 |
| 2 | Heavy scene pass (every second frame) | scene geometry through mesh pipelines | 0.91 (0.5 a frame) | not recorded | partly | gpu-pass rank 2 |
| 3 | Scene passes, ranks 3 to 16 and eleven heavy ones that run once every 5 to 50 frames | scene geometry, post effect, shadows | 0.18 to 0.47 each; the eleven together 1.5, with 2 to 3 ms frames | not recorded | mostly yes for the colour passes | gpu-pass per-pass ranking |
| 4 | Screen effect pass | a full-screen post effect | 0.47 | not recorded | yes | gpu-pass rank 4 |
| 5 | Foliage colour pass (one mesh draw, 81 % of it in the mesh stage) | the leaves and plants | 0.57 (Kokiri 1.50) | 0.55 (Kokiri 1.31) | NO (fixed) | gpu11 rank 1 |
| 6 | Other one-draw mesh passes | grass and ground cover (Field: 1.08 + 0.53) | 0.1 to 0.3 (Field 1.6 together) | nearly the same | NO (fixed) | gpu11 rank 2 |
| 7 | Volumetric fog, three compute programs | fog volume (two volumes, ping-ponged by frame parity) | 0.45 + 0.37 + 0.07 | 0.44 + 0.38 + 0.07 | NO (fixed) | gpu11 ranks 3, 4 |
| 8 | Small shadow passes (ten, 384 x 384) | local shadows | 0.13 together | not recorded | no | gpu-pass B3 |
| 9 | Sun shadow map pass | one shadow map of at least 8,192 texels per side | not separated in the records | not recorded | no | pass1 (switch exists; cost NOT MEASURED) |
| 10 | Upscaling / anti-aliasing network | the game's own network | 0.42 (the 50 % network 0.29) | 0.29 | replaced when our upscaler is on | gpu11 rank 8 and study 2 |
| 11 | Exposure meter sum (one 1x1x1 workgroup) | scene brightness | 0.21 | 0.21 | no | gpu11 rank 9 |
| 12 | Other compute (culling for mesh passes, about 150 spans) | GPU-driven culling and misc | rest of 4.02 total | same | no | gpu-pass B3, gpu11 rank 12 |
| 13 | Game barriers (149 a frame) | synchronisation | 0.40 | 0.40 | no | gpu11 rank 7 |
| 14 | Our emulation: write-back copies | mirror to guest memory, about 52 MB a frame | 0.41 (0.93 on 21-22 Nov, before the lazy write-back was merged) | 0.43 | no | gpu11 rank 5; gpu-pass B3 |
| 15 | Our emulation: readback refresh, mirror sync, upload-buffer barriers | the replay's own bookkeeping | 0.22 + 0.23 + 0.20 | same | no | gpu11 rank 11 |
| 16 | Our emulation: mesh argument conversion | indirect mesh draw arguments | 0.12 | 0.12 | no | gpu11 rank 13 |
| | Total (unprofiled GPU time) | | 18.90 | 13.55 | fixed part 11.7 | gpu11 totals |

Not every row sums to the total (the top rows are the 24 slowest spans of each batch, plus a long tail of small passes); the groups of section 1.4 are the sum.

#### Levers, expected ms and what changes in the picture

| Lever | Expected GPU ms (Market unless said) | Basis | What changes in the picture |
|---|---|---|---|
| Native renderer without the emulation layer (no write-back, refresh, mirror sync, upload-buffer barriers, mesh conversion) | -1.2 today (write-back 0.41 + upload buffer 0.65 + mesh conversion 0.12 + events 0.06: sum of rows, Market, gpu11); the 21-22 Nov figure of 2.9 to 3.1 ms is out of date | MEASURED-3050 (gpu11 rows, after the lazy write-back merge: the sum is INFERRED by adding the rows) | none expected |
| Barrier policy (hazard folding, then dropping unneeded ones) | folding: -0.12 (0.37 to 0.25); the bound with all three classes dropped: -1.9 | MEASURED-3050 (perf-plan GPUOV2; gpu-3050 lists A and B: GPU 16.2 to 14.3 ms, +7 % fps; the bound's picture may be wrong) | none for folding (pictures and meter clean); the bound is not shippable |
| Volumetric fog off | -0.6 to -1.1 (fps +2.7 % Hyrule, +3.2 % Kokiri, +4.0 % Market) | MEASURED-3050 (gpu11 matrix 62, one run a cell) | distant haze and ground mist gone; no black, undefined or flashing areas; the greens look darker and more saturated in the Lost Woods; a menu option (half-rate fog is impossible: the two volumes alternate by frame parity) |
| Foliage colour pass | none from a rewrite of the shader (mesh output copy removal -0.05 ms, -1 % of the passes); the depth twin costs only 5 % of the colour pass | MEASURED-3050 (gpu11 mesh study) | skipping it leaves the leaves as dark silhouettes: not a lever |
| Grass and ground cover | NOT MEASURED as a lever (1.1 to 1.6 ms in the Field); density is a size chosen by the game's own code | gpu11, pass1 (no replay-level handle except a texture-size remap) | fewer or smaller blades if remapped: a quality option, not tried |
| Sun shadow map smaller (2^n per side, n = 1 to 3) | NOT MEASURED in ms (the ten local shadow passes cost 0.13 ms; the sun pass is not separated) | pass1 (switch built; the 3050 A/B pictures equal to off) | softer or blockier sun shadows at larger n; a pixel-kernel shader may change the look (to check) |
| Compute dispatches: merge the tiny ones, take over the exposure meter | -0.2 (the meter) plus NOT MEASURED for the tiny dispatches; about 100 of 168 spans on the main PC are 1x1x1 or tiny | MEASURED-3050 / MEASURED-MAIN (gpu-pass B1, gpu11) | none expected |
| Async compute | about 0 | MEASURED-3050: 0.02 to 0.08 of 2.5 to 2.9 ms of compute runs beside graphics (ASYNC1: closed) | none |
| Render scale 100 -> 50 % | -5.35 ms (18.90 to 13.55) | MEASURED-3050 (gpu11 totals) | a softer image; with our upscaler the final image is rebuilt to the output size |
| Fixed 67 % with the upscaler | fps +1 to +8 % (the runs are not GPU-bound in every scene); GPU ms NOT MEASURED (counter G2) | MEASURED-3050 (perf-plan CUM2); the upscaler on the 3050 was never confirmed to start in the GPU11 matrix | a slightly softer image than native, reconstructed |
| Variable-rate shading on smooth full-screen passes | at most about 1 ms on the 3050 (the one full-screen pass of 1.06 ms is the candidate); NOT MEASURED on the 3050 | INFERRED from the pass cost; on the main PC it slowed the frame about twice (cause open) | blocky 2x2 areas on passes read later by texel; to check per pass |
| Frame generation (own 2x to 8x, FSR 3.1 2x, DLSS-G on 40/50 cards) | doubles or triples the presented frame rate without changing GPU time per rendered frame; NOT MEASURED on the 3050 (FG3050 running) | perf-plan FG1 (three generators exist), HUD1 running | an interpolated picture; the HUD inside it is the open problem; input latency of about one frame more; whether it counts as "120 fps" is owner decision 1 |

#### What the arithmetic says (INFERRED, basis the two tables above)

The latest Market figures (gpu11) are 18.90 ms at 100 % and 13.55 ms at 50 % (the pixel part scales 4 times; fixed = (4 x ms50 - ms100) / 3 = 11.7). Take the levers one by one from the 50 % figure: minus the emulation layer 1.2, minus the barrier bound 1.9 (a bound, not shippable as is), minus fog 0.6 to 1.1 gives 9.3 to 9.8 ms. That is still above 8.33. So, with every measured lever, 120 fps of RENDERED frames in the Market on the 3050 is not reached; the remaining 1 to 1.5 ms must come from the game's own fixed work (passes about 5 ms, compute about 3 ms, in Kokiri: gpu11) through renderer-level work that is NOT MEASURED (merging dispatches, pass merging, load/store operations, shadow map size, grass), or from frame generation (a rendered base near 60 fps would present 120). This is the finding the owner's profile decision must start from. Without WP-G, no CPU package reaches 120.

Chain: GPU (critical on the 3050). Parts inside WP-G: G-a pool handling that removes write-back, refresh and mirror sync (about 1.2 ms today; the end state of WP3 plus the pool work); G-b barrier policy (up to 1.9 ms, hazard-checked); G-c tiny-dispatch merging and the meter (about 0.2 plus NOT MEASURED); G-d quality profile and upscaler (owner decision); G-e game-side options (fog off, shadow map size, grass, with their picture checks). Size: not estimated; G-a largest. Counters: G2 first, then G12.

## 3. The order

### 3.1 Dependency graph

    WP0 (harness) --+--> WP1 (scheduler) --+--> WP8 (AI walker)
                    |                       \--> WP3 (flat draw array) --+--> WP5 (culling and batch)
                    |                                                    +--> WP7 (parameter family)
                    |                                                    \--> WP-G-a (pool handling)
                    +--> WP2 (loader)
                    +--> WP4 (skinning palette)  (before the VR arm hook is finalised)
                    +--> WP6 (text appends), WP9 (animation), WP10 (particle scan)
                    +--> WP11, WP12 (only if measured)
    WP-G (measurement, profile, G-b, G-c, G-d) is independent of the CPU packages and starts at day 1.

### 3.2 Recommended sequence (the most milliseconds first, a playable game after every step)

Because the replay and GPU chains are the critical ones on the 3050, the sequence puts them first, and uses the game-chain packages to free cores and to reach 120 on the main PC and on stronger cards.

1. WP0 (4 days) and counters G2, G6, G3, G1 (section 5).
2. WP-G measurement and the owner's profile decision (days 1 to 5): it decides what 120 fps means.
3. Counter G13 (draws by job class; one run), then WP3 first emitter (about 20 days), with WP6 and WP10 (6 days, small) as warm-up in parallel by a second agent: the replay chain is where the 3050's frame time is.
4. WP-G-b and G-c (barrier policy, tiny dispatches) in parallel: bounded gains on the GPU chain.
5. WP1 (about 20 days): the game-chain package and the CPU-total relief.
6. WP3 remaining emitters, then WP7, WP5, WP-G-a.
7. WP2 in parallel with 3 to 6 (a third agent): hitches.
8. WP8 and WP9 after WP1; WP11 and WP12 only on numbers.

### 3.3 Milestones on the 3050 (Market; frame budget per chain)

| Milestone | Frame budget | Needs |
|---|---|---|
| 80 fps | 12.5 ms | replay chain from 18.08 to 12.5 (WP3; fewer submits; INFERRED reachable), GPU from 18.1 to 12.5 (a resolution profile near 50 % already gives 12.6 to 13.55: MEASURED-3050; plus WP-G-b), game chain under 12.5 (already true on the main PC) |
| 100 fps | 10 ms | the above, GPU resolution-independent part under 10 ms (today 10.8 to 11.7: the emulation layer 1.2 ms and the barrier work up to 1.9 ms remove up to about 3 ms), replay chain under 10 ms |
| 120 fps | 8.33 ms | everything above, replay chain at 8.33 (about 9.75 ms to find: WP3 plus the submit reduction), GPU at 8.33 (at 50 % scale 13.55 ms today, 5.2 ms to find; the measured levers give 3.1 to 4.2 ms: the rest is NOT MEASURED, or frame generation: owner decision 1), game chain at 8.33 (WP1, WP5, WP8, WP9) |

## 4. Constraints

- Nothing of the game in the repository or in releases: the packages replace engine-side code; they read the game's data only at run time from the player's own installation.
- Lifted gameplay code is never distributed: the hybrid keeps the lifted functions as the fallback built on the player's machine; a native package must never require shipping a lifted function.
- The hybrid must work in every area: a package that covers 95 % of cases keeps its lifted fallback for the rest (switch plus per-function hash gate).
- Windows and Linux: no Windows-only threading primitives in a package's core (use a wrapper); the wake mechanism uses futex-equivalent primitives on both.
- Cards without mesh shaders: the draw-array consumer must keep the no-mesh path (the mesh stages run as compute: about 11 ms on the low-end laptop test, perf-plan LAPTOP1).
- 8 GB of video memory: the pool arena of WP2 and any new GPU-side array (WP3, WP5) count against it; the texture cache is already capped at 4 GB.
- Mods: RomFS files and code patches change the game's functions. Every native replacement is gated by the hash of the function it replaces (the existing hash-checked gates); a patched function makes the package step aside for that function. Files read by WP2 are keyed by the game's own request keys, so replaced files work.
- VR and co-op hooks wrap game functions. Packages that move hook points: WP3 (the render-target binding helper f_802f3420 and the pass-begin methods f_83795c90 / f_802f37b0 used for the HUD panel redirect; view setup f_804e61f0 and the camera build f_8035a8c0 used for the second eye and the late head-pose latch), WP4 (the pose-to-palette point f_81500200: the arm override must stay before the palette is written; if the palette is made in the pose task, the hook moves to the end of that task), WP5 (view and culling: the second eye), WP9 (the pose writer chain: hooks at the pose array), WP1 (the create/delete handler f_83ad0bf0 and the actor stage: co-op body creation; the proc state words). Packages that leave the hook points alone: WP2, WP6, WP7, WP8, WP10, WP11, WP12. Each package's notes must list the hook points it touches before it ships.

## 5. Open questions and counters

### 5.1 Questions for the owner

1. What does "120 fps on the 3050" mean: which resolution and quality profile (1440p native; 1080p; an upscaler at 67 % or 50 %; frame generation counted or not)? Section 1.3 shows that native 1440p cannot reach 8.33 ms in the Market even at 50 % scale without GPU work.
2. Is losing a graphics option (volumetric fog off, lower shadow quality, foliage density) acceptable as part of the 120 fps profile?
3. Which scenes decide the target: every area, or the Market and Field only?
4. Is one more frame of latency acceptable if it helps (deeper pipelining)?
5. How much memory may the loader pre-commit on a 16 GB machine?
6. Priority between steady frame rate (WP1, WP3, WP-G) and zone-change hitches (WP2).

### 5.2 Counters still wanted, ordered by value (what each unblocks)

| Rank | Id | What | Where | Unblocks |
|---|---|---|---|---|
| 1 | G2 | GPU frame time at 100, 75, 67, 60, 50 % scale per scene, serialised profile by group | 3050 | WP-G, all milestones (decides what 120 means) |
| 2 | G6 | submits per frame, driver time per submit, with the replay's segment count, on the 3050 | 3050 | WP3's gain (the 10.23 ms of driver time) |
| 3 | G3 | the game chain's wall times (calc group, 54-job pass) on the 3050 | 3050 | budget table; whether WP1 shows in the frame time |
| 4 | G1 | idle-poll counts and CPU time of the six executors per frame | main PC and 3050 | WP1 (CPU-total gain) |
| (done) | G4 | the job descriptions' edge tables | main PC | ANSWERED by COUNT5 counter 62: four descriptions (8/12, 54/93, 18/18, 84/140 jobs/edges); WP1 uses them |
| 6 | G12 | GPU time with the emulation copies disabled (write-back, refresh, mirror sync), a bound test | 3050 | WP-G-a |
| 7 | G7 | time of the batch job's three parts (instance lists, uniform writes, recording) | main PC | WP5 |
| 8 | G11 | the set parameter names and values of the parameter family, 600 frames, dynamic resolution on and off | main PC | WP7 |
| 9 | G5 | page-fault count by thread during pool writes at a warp | 3050 | WP2 |
| 10 | G8 | time inside the text-builder appends | main PC | WP6 |
| 11 | G9 | complete per-frame time of the effect update (entries counted by COUNT5: 37 and 3.4 a frame) | main PC | WP11 |
| (partly done) | G10 | world-step time: 2.0 ms a frame summed (Market), 97 % in one function; peaks 19.8 / 242 / 11.6 ms | main PC | WP12 closed for the steady frame; spike log wanted |

| new | G13 | draws by job class and run method inside the 84-job run; reconcile 420 (COUNT5) against 1,144 (COUNT2) | main PC | WP3's emitter list (first) |
| new | G14 | the store that fills an animated actor's pose entry; animation step time per frame | main PC | WP4, WP9 |

Previously requested counters stay valid (map list: counters 40 to 93; COUNT5 answered 41, 42, 48, 51, 52, 53, 55, 56, 57, 58, 60, 62, 63, 66, 69, 71, 73, 76, 77, 78 in whole or part).

### 5.3 Exact probes for the four counters the pilot will run on the 3050

All on the RTX 3050 / i5-10400F PC, player state, no other work on the machine (a build or a second game beside the run halves the frame rate: perf-plan VAR1). Each cell: 3 runs, interleaved with the other arms, the first third of play left out, fps and the counters taken from the steady windows (from 40 s of play on). Host switch names below are the repository's own.

G2, the GPU time against the render scale (unblocks WP-G and the milestones).
- What to time: the GPU frame time and its split by group (graphics passes, compute dispatches, barriers, write-back, refresh, mirror sync, upload-buffer barriers, texture uploads, mesh conversion), unprofiled and serialised.
- Probe: the host's per-pass timestamps. Run A (shares): RX_VK_PASS_TIMING=2 with RX_VK_PASS_TIMING_TOP=80, take the last 600-present block of the log. Run B (real total): HOS_PERF_REPORT=1 with RX_VK_PERF_INTERVAL=60 and no pass timing; take the median of the "GPU time ... ms a frame" lines, and with HL_PROFILE_LOCAL=1 HL_PROFILE_BATCH_S=10 RX_VK_PROF_FINE=1 the unserialised per-pass profile.
- Path: host side (no game function involved); the default build with the order thread on; options dlss=0 upscaling=0 hdr=0 vsync=0, no frame cap.
- Scenes: the Market camera turning (the market-spin input from market-mid), Hyrule Field walking, Kokiri Forest.
- Cells: resolution level 1 (100 %), 4 (50 %) and every level between that the options file offers; the log line "Render resolution: N % chosen, drawn at M %" records what was really drawn (level 6 asks 33 % and draws 50 %; the percentages of levels 2, 3 and 5 are NOT RECORDED: read them from that line); then the upscaler arms at the profiles the owner will ask for (DLSS and FSR at fixed 67 % and 50 %), and the same without the volumetric fog (RX_VK_SKIP_PROG on its three programs).
- Length: 150 s of play a run (14 profile batches of 10 s); about 4,000 frames a cell.
- Output: GPU ms by group per cell and the fixed part by the formula fixed = (4 x ms at 50 % - ms at 100 %) / 3.

G3, the game chain's wall times on the 3050 (unblocks the budget table and WP1).
- What to time: elapsed nanoseconds, entry to return, of the job-group run function f_80070b20 at each of its call sites, with the thread: return addresses 0x80706d40 (54-job pass), 0x802ead44 (calc group), 0x80070d5c (8-job pass), 0x80707318 (18-job pass); mean, worst and the count per second.
- Probe: the COUNT1 counter framework (HOS_COUNT1=1 in the probe build of branch probe/count1, host nanosecond clock, thread-local stack, table = mean of the steady 10 s windows). Add the stage job f_83aff1f0 (per call) and its two bracket helpers f_806afae0 and f_806afe70 as COUNT4 counter 35 does.
- Path: BOTH: the translated job-group runner (as COUNT1 was run: the native job-group gates off, so f_8007fe60 runs translated) AND the default shipped build with the native gates on; the two give the "today" figure and the figure the scheduler package must beat.
- Scenes: Market camera turning (right stick), Hyrule Field walking; each at a 60 fps limit and uncapped.
- Length: at least 6 windows of 10 s (at least 3,600 frames) a cell.
- Output: the budget table's game-chain rows measured on the 3050.

G6, the submits and the driver time on the 3050 (unblocks WP3's gain).
- What to time: per presented frame (a) the number of queue submits, (b) the wall time inside each queue-submit call (the repository's drvwall counter): sum and maximum, (c) command buffers per submit and segments per command buffer, (d) the Presentation Thread's total time in the replay's submit entry (PROF_SUBMIT) with its split from PROF_FINE (memory work, pre-sync, dry loop, segment recording and waits, own segment, small command buffers, end of submission).
- Probe: host side, in the replay's submit entry run_submit and around the queue-submit call; switches RX_VK_PROF_FINE=1 HOS_PERF_REPORT=1 and the frame trace (present_ms, memsync_ms, late_wait_ms); additionally log one line per submit (frame number, command-buffer count, segment count, call ns).
- Path: host side; default build (order thread on) and with the order thread off, and RX_VK_PARALLEL_IDEAL=1.
- Scenes: Market camera turning, Hyrule Field walking, uncapped; 600 frames a run, 3 runs.
- Output: driver ms per submit and submits per frame (today: about 14 to 22 and 10.23 ms of driver and system time a frame: perf-plan LIFT3 row); the slope of driver time against submit count decides how much WP3 can gain.

G1, the executors' waiting and the CPU it costs (unblocks WP1's CPU-total gain).
- What to time: in the actors' dispatcher f_8004ab40: calls and slept nanoseconds of the idle sleep at return address 0x8004ec24; calls and waited nanoseconds of the two blocking waits at 0x8004af4c and 0x8004e8fc; calls of the signal at 0x8004b178 and 0x8004bca8; per thread, per frame. On the host side: the number of sleeps shorter than 1 ms that the host turns into a yield loop, the yield iterations, and the time spent in them. Per thread: user plus kernel CPU time from the operating system for the six executor threads, the main thread and the replay workers, per 600-frame window.
- Probe: guest function entry/exit counters of the COUNT1 framework at the three return addresses; the host's sleep import; OS thread times read at the window boundaries.
- Path: the translated runner (as COUNT1) and the shipped build; the same two builds as G3.
- Scenes: Market camera turning, Hyrule Field walking, uncapped and at a 60 fps limit.
- Length: 6 windows of 10 s a cell.
- Output: the share of the game threads' 68 ms of CPU a frame spent waiting, which is the CPU the scheduler package returns to the replay recorders.


## 6. Status of this draft

Third version, after the fifth counter batch (COUNT5, main PC, shared, probe builds at 25 to 40 fps). What it changed: four job descriptions instead of three, with the edge tables (WP1 states the real graph); all the frame's draws are issued inside the 84-job run and the recording-item and recorded-list paths are not the steady source (WP3 rebased, its emitter list waits for counter 91); the pose producer is the animation step and the vendor animation library chain never runs (WP4, WP9); physics costs about 2 ms of thread time (WP12 closed for the steady frame); the effect-library chain named earlier is not the one that runs (WP11 held); the camera block has one writer, which is also the late-latch point for VR (WP5). Gaps are marked NOT MEASURED or OPEN.
