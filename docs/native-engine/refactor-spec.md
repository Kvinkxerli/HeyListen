# Refactor specification, sixth version (30 November 2026)

Copyright (C) 2026 Sacrappy. Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

## One-page summary for the owner

Where the 19 ms go (RTX 3050, 1440p). Three things run side by side and the slowest sets the pace. The graphics card, measured on the 3050 itself in three scenes: at full resolution 14.5 ms (Market), 15.0 ms (Hyrule Field), 10.8 ms (Kokiri Forest); at half resolution 10.9, 11.0 and about 8.7; a part of 9.7, 9.7 and 7.9 ms does not shrink with resolution. Our layer that turns the game's drawing orders into real graphics calls is the ceiling: about 17.3 ms in the Market, 16.3 in the Field, 15.6 in Kokiri. A first measurement on the 3050 shows what that time is: not the graphics driver's submit calls (about 0.9 ms) and not waiting for the card, but a serial first pass (4.3 ms), then recording work that waits for helper threads (8.6 ms for about 26 ms of work), small buffers recorded alone (1.9 ms) and memory work (1.0 ms). The game's own code takes about 9.5 ms on the main PC; not yet measured on the 3050.

What rewriting the game's code can give. It is the smallest of the three: 2 to 3.5 ms on the game's side and 1 to 3 ms of processor time spread over the threads, which also frees cores for the replay layer. Alone it moves the 3050's frame rate little.

Is 120 fps possible, scene by scene? Kokiri Forest: the card already reaches the budget (8.3 ms once, 9.0 ms once at half resolution) and has room with fog off; only the replay layer (15.6 ms to 8.33) stands in the way. Market and Hyrule Field: the card is at the edge only at the lowest levels with fog off and our emulation layer removed (about 8.2 ms in the Market at the lowest level; about 8.8 ms in the Field at half resolution, no lower level measured there). In every scene the replay layer is the larger job.

Three decisions asked of you. (1) What "120 fps" means: rendered frames, or presented frames with frame generation, and at which resolution. (2) May graphics options be lowered for the 120 profile (fog off, shadow size, grass)? (3) Which scenes count: the Market and Hyrule Field only (the hard ones), or every area?

Work order proposed: the replay layer and draw submission first, the small safe items beside them, the scheduler next, the card's own work (fog, emulation layer, the compute dispatches) in parallel.

---

Purpose: what a full x86_64 engine side must do, piece by piece, to reach at least 120 fps (8.33 ms a frame, end to end) on the RTX 3050 / i5-10400F PC, written so that the owner can choose the order and so that an agent can be given one work package at a time. Written in our own words from the map of the lifted code and from run counters. It holds no lifted code, no decompiled text and no game data. Function names are ours; addresses are guest addresses (module base 0x80000000).

Tags: MEASURED-3050 (recorded on the RTX 3050 PC), MEASURED-MAIN (recorded on the main PC, Ryzen 7 7800X3D / RTX 5070), READ (seen in the lifted code), INFERRED (deduced, basis given), NOT MEASURED (no record: the counter that would give it is named). Sources: "count6" = RESULTS.md of the count6 run on the 3050 itself (its G6 replay-thread breakdown is ONE run so far: the 8-run table is pending; PROF_FINE lowers the frame rate to about 48, so only shares are used)  (30 November: build main 21db877b5, shipped default, order thread on, uncapped, camera turning, 147 s of play, 2 runs a cell, machine clean); "map counters" = the run-time counter files of the map (COUNT1 to COUNT4, 29 November, main PC at a 60 fps limit; COUNT5, 30 November, main PC, shared with other agents, probe builds that ran at 25 to 40 fps: its absolute times are inflated and are used only for counts, structure and shares); "measures-27" = docs/research/measures-2026-11-27.md; "perf-plan" = docs/research/perf-plan-2026-11.md; "replay-cost" = docs/research/replay-cost.md; "gpu-pass" = docs/native-engine/gpu-pass-cost.md; "gpu-3050" = docs/native-engine/gpu-cost-3050.md; "engine-map" = docs/native-engine/engine-map.md; "refactor-design" = the design note of the map (section 9, v2).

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
| RTX 3050, Market, GPU-time runs at 1440p 100 % on 22 Nov builds | about 50 fps, GPU 16.1 to 16.3 ms (older build; count6 today: 14.5 ms, 53.5 fps) | MEASURED-3050, gpu-3050 lists A to E |
| RTX 3050, 1 % low in Market | 39 to 43 fps | MEASURED-3050, measures-27 s.1 |
| RTX 3050, Hyrule Field, count6: 100 % 52.2; 50 % 61.5. Kokiri Forest, count6: 100 % 59.2; 50 % 64.2 | as listed | MEASURED-3050, count6 (the Hyrule 50 % and Kokiri 50 % runs: one each flagged not clean, machine idle 82 to 86 %) |
| RTX 3050, Market, count6 (shipped default, uncapped, camera turning): 100 % 53.7 and 53.4; 75 % 57.2 and 57.1; 67 % 57.2 and 57.5; level 5 (58 % asked, drawn at 50 %) 57.8 and 57.9; 50 % 57.5 and 57.8; 33 % 58.0 and 58.0 | as listed | MEASURED-3050, count6 |

The 120 fps target is already met on the main PC and is about a factor two away on the 3050 (Market 17 to 19.5 ms against 8.33 ms). The resolution of the list r4 runs is not stated in the cited lines (NOT RECORDED there); the GPU-time runs (gpu-3050, gpu-pass) are 1440p, 100 % render.

### 1.2 Where a 3050 frame goes: three chains that overlap

A frame is the longest of three chains that run one behind the other (a pipeline): the game threads, the replay thread (which turns the game's recorded command buffers into the real graphics API and submits them), and the GPU. On the 3050 in the Market the two chains that are measured are both close to the frame time.

| Chain | Today, RTX 3050, Market | Tag, source |
|---|---|---|
| Replay thread (Presentation Thread) | submissions 16.9 ms a frame (the thread's wall inside the replay's submit entry) of a frame of about 17.3 ms; split in the budget table below. An older sampling profile (LIFT3) gave 18.3 ms busy: renderer code 6.89 ms and 10.23 ms of leaf samples in the graphics driver, kernel and window-system modules; that 10.23 ms is a sampling share of the whole thread (the present path, command recording inside the driver, descriptor pushes, memory work), NOT the queue-submit calls (0.9 ms) | MEASURED-3050, count6 G6 (one run) and perf-plan LIFT3 (sampled, older build) |
| GPU, 1440p at 100 % scale | 14.5 ms (unprofiled median of two runs: 14.5 and 14.6); 12.4 at 75 %, 11.85 at 67 %, 10.9 at 50 %, 11.0 at level 5 (drawn at 50 %), 10.3 at 33 %; the part that does not scale with resolution 9.7 ms. SUPERSEDES the 21 to 24 Nov figures (18.90 ms at 100 %, 13.55 at 50 %, fixed 11.7: gpu11, older builds) | MEASURED-3050, count6 (the older ones: perf-plan GPU11 row, gpu-pass B3) |
| CPU total | game threads 68 ms of CPU a frame plus the replay's 20 ms: 88 ms, 4.4 of the 6 cores, at a 60 fps limit | MEASURED-3050, replay-path notes of the map (TRACE1 / LIFT3) |
| Game main-thread chain, wall time | calc group (the 84-job description run) 4.3 ms, 54-job pass 4.9 ms, 8-job pass 0.19 ms, 18-job pass 0.09 ms: about 9.5 ms (Field: 5.1, 4.6, 0.27, 0.15), steady play, 60 fps limit, translated runner; under the COUNT5 probes (40 fps, shared PC) 11.5, 7.5, 0.23, 0.10 ms: not comparable, same order of structure | MEASURED-MAIN, map counters COUNT1 s.1 and COUNT5 counter 60 |

The 3050's game chain on its own is NOT MEASURED (counter G3 below). On the main PC it is about 9.5 ms against 8.33: close there. The earlier wording "close" does NOT carry over to the 3050: the i5-10400F has a slower core than the Ryzen 7 7800X3D, and the repository's docs hold NO record of the ratio of their single-thread speeds (no benchmark of either processor in docs/research or docs/native-engine). INFERRED, clearly an assumption: if the i5's single-thread speed is 1.4 to 1.6 times slower (a general-benchmark figure, not verified here), the main-thread chain would be about 13 to 15 ms on the 3050, that is 4.5 to 6.5 ms above the budget, and not "close". The measured fact that points the same way: the 3050's 6 cores are 4.4 busy at a 60 fps limit (88 ms of CPU a frame). On the 3050 the replay chain is now the measured ceiling (fps 57 to 58 from 75 % scale down, that is about 17.3 ms: count6); the GPU chain is under it from 75 % down (12.4 ms and below); the game chain is probably a third critical one. Counter G3 replaces this assumption by a measurement.

### 1.3 The decisive finding for the target (revised with the 3050's own numbers, three scenes)

At 120 fps the GPU chain must fit 8.33 ms and so must the replay chain. MEASURED-3050 (count6, unprofiled GPU time a frame, median, 2 runs a cell):

| Scene | 100 % scale | 50 % scale | Fixed part (4 x ms50 - ms100) / 3 | fps at 100 % | fps at 50 % | Replay ceiling (1000 / fps at 50 %) |
|---|---|---|---|---|---|---|
| Market | 14.5 | 10.9 (also 12.4 at 75 %, 11.85 at 67 %, 10.3 at 33 %) | 9.7 | 53.5 | 57.7 | about 17.3 ms |
| Hyrule Field | 15.0 | 11.0 | 9.7 | 52.2 | 61.5 | about 16.3 ms |
| Kokiri Forest | 10.8 | 8.3 and 9.0 (the two runs differ by 0.7 ms; mean 8.65) | 7.9 | 59.2 | 64.2 | about 15.6 ms |

Three runs were flagged not clean (the machine was idle only 82 to 86 %): one Market FSR cell, one Hyrule 50 % run and one Kokiri 50 % run; the Kokiri 50 % spread may be that. The older figures (18.90 / 13.55 / 11.7) came from older builds and are superseded.
Reading: the GPU frame is under 12.5 ms from 75 % down in the Market; under 10 ms only in Kokiri at 50 %; under 8.33 ms reliably nowhere (Kokiri 50 %: 8.3 once, 9.0 once). In Hyrule the fps rises from 52.2 to 61.5 at 50 %: there the GPU limits at 100 % and the replay chain (about 16.3 ms) at 50 %; in the Market the fps flattens at 57 to 58 from 75 % down: the replay chain (about 17.3 ms) limits.

The 120 fps verdict, scene by scene (GPU side; INFERRED from the measured levers: fog off -0.7 ms, emulation layer about -1.4 ms, barrier work up to -0.7 ms):
- Kokiri Forest: the card is already at the budget at 50 % (8.3 to 9.0 ms) and reaches about 6.7 to 7.4 ms with fog off and the emulation layer removed. Reachable on the GPU side. The replay chain (about 15.6 ms) is the obstacle.
- Market: 10.3 ms at the lowest level; about 8.2 ms with fog off and the emulation layer removed; 7.5 to 8.0 with the barrier work: at the edge, only at the lowest level.
- Hyrule Field: 11.0 ms at 50 % (no lower level measured); about 8.8 ms with the two cuts; 8.1 to 8.6 with the barrier work: at the edge; a level below 50 % would be needed or the compute work cut (WP-G-c).
In every scene the replay chain (15.6 to 17.3 ms against 8.33) is the larger gap, and it comes first. FSR 3.1 as shipped costs 1.3 to 1.65 ms more than the game's own path (Market: 13.5 ms at 67 %, 12.2 at 50 %): the upscaler is not a GPU saving. The owner's profile decision (section 5) is still needed.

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

Replay chain (Presentation Thread; MEASURED-3050, count6 G6, Market, order thread on, ONE run with the fine profile on, shares used; sums to the 17.3 ms ceiling of the fps):

| Stage | Today (ms) | Basis | Budget (ms) | Gap (ms) |
|---|---|---|---|---|
| Dry pass (a serial walk of the whole command stream on the replay thread: it tracks the state, takes a state snapshot every 64 draws and dispatches so that helpers can record segments in parallel, evaluates render conditions and collects uniform updates; its loop alone 2.3 ms) | 4.3 | MEASURED-3050 (count6 G6) | 1.0 | +3.3 |
| Segments: recording and the wait for the helper workers (own segment 3.4 and waits and submits 1.6 inside; about 26 ms of thread time for 8.6 ms of wall: about three threads' worth) | 8.6 | MEASURED-3050 (count6 G6) | 4.5 | +4.1 |
| Small command buffers recorded whole on the replay thread | 1.9 | MEASURED-3050 (count6 G6) | 0.6 | +1.3 |
| Memory work (memory sync 0.38 inside) | 1.0 | MEASURED-3050 (count6 G6) | 0.9 | +0.1 |
| Present and the rest of the frame | about 1.5 (17.3 minus the 15.8 above) | INFERRED (difference) | 1.33 | +0.2 |
| Sum | about 17.3 (replay_handle 15.7 + other submission work; submissions 16.9) | MEASURED-3050 | 8.33 | about +9.0 |

Inside these rows (not extra time): queue-submit calls 15.7 a frame, 0.925 ms (0.059 ms each; Hyrule 13.3 a frame, 1.02 ms); waits for a recording slot 26.6 a frame, 0.12 ms; waiting for the GPU 0.1 ms. The replay thread does not wait for the GPU or for a present slot; the card's 14.5 ms runs beside it. Per-draw host work, summed over the recording threads (ms a frame): program lookup 3.6, textures 3.2, user uniform buffers 2.5, storage buffers 2.1, descriptor binds 1.8, vertex and index binds 1.8, pipeline bind 1.5, pipeline lookup 1.2, buffer banks 1.1, hazard checks 0.9, the draw call itself 0.5: total 20.4 ms; the draw() calls' thread time is 25.9 ms.

GPU chain (1440p, 100 % scale; MEASURED-3050, count6 serialised pass timing at 36 fps, rows scaled to the unprofiled 14.5 ms by a factor 0.87, an INFERRED scaling):

| Stage | Today, serialised (ms) | Today, scaled (ms) | Basis | Budget (ms) | Gap (ms) |
|---|---|---|---|---|---|
| Graphics passes (50 %: 7.7) | 10.83 | 9.43 | MEASURED-3050 count6 | 4.6 | +4.8 |
| Compute dispatches (50 %: 3.0) | 3.52 | 3.06 | MEASURED-3050 count6 | 1.8 | +1.3 |
| Barriers | 0.59 | 0.51 | MEASURED-3050 count6 | 0.3 | +0.2 |
| Our emulation: write-back 0.33, upload command buffers 0.91 (mirror creation 0.23, mirror sync 0.23, upload barriers 0.17), mesh conversion 0.12, texture-copy transfers 0.14, uniform updates 0.06, events 0.03 | 1.59 | 1.38 | MEASURED-3050 count6 (the sum is INFERRED) | 0.5 | +0.9 |
| Slack, present blit | not separated | not separated | NOT MEASURED | 1.13 | - |
| Sum | 16.65 | 14.4 (unprofiled median 14.5) | MEASURED-3050 | 8.33 | +6.1 to +6.2 |

At 50 % scale the serialised total is 12.88 ms (passes 7.7, dispatches 3.0), unprofiled 10.9 ms: the serialised fixed part is 11.6 ms against the unprofiled 9.7 ms. In the serialised run the queue window was 27.2 ms, busy 16.65 ms, empty between command buffers 10.56 ms (the replay layer not ready: the replay chain's gap shows here, not GPU work).

Per scene (MEASURED-3050 count6; serialised pass timing at about 36 fps; gaps are against 8.33 ms; the serialised numbers sum above the unprofiled GPU time by about 8 to 22 %):

| Scene and scale | Unprofiled GPU (ms) | Serialised total | Graphics passes | Compute dispatches | Barriers | Write-back | Other emulation and misc | GPU gap | Replay ceiling gap |
|---|---|---|---|---|---|---|---|---|---|
| Market 100 % | 14.5 | 16.65 | 10.83 | 3.52 | 0.59 | 0.33 | 1.38 (upload command buffers 0.91, transfers 0.14, mesh conversion 0.12, uniform updates and events 0.09, rest) | +6.2 | +9.0 |
| Market 50 % | 10.9 | 12.88 | 7.7 | 3.0 | not itemised | not itemised | not itemised | +2.6 | +9.0 |
| Hyrule 100 % | 15.0 | 16.21 | 10.34 | 3.78 | 0.50 | 0.43 | 1.16 | +6.7 | +8.0 |
| Hyrule 50 % | 11.0 | 12.23 | 6.94 | 3.13 | not itemised | not itemised | not itemised | +2.7 | +8.0 |
| Kokiri 100 % | 10.8 | 13.89 | 8.45 | 3.79 | 0.49 | 0.31 | 0.85 | +2.5 | +7.3 |
| Kokiri 50 % | 8.3 and 9.0 (mean 8.65) | not recorded | not recorded | not recorded | - | - | - | 0.0 to +0.7 | +7.3 |

The compute dispatches stay between 3.0 and 3.8 ms at every scale and in every scene: a fixed cost of their own (WP-G-c below).

Reading: the gaps of the three chains are +1.2 ms (game, main PC), about +9 ms (replay, 3050 Market: 17.3 against 8.33; +8.0 Hyrule, +7.3 Kokiri; 18.08 in the older LIFT3 profile) and +6.2 ms (GPU, 3050 Market; +6.7 Hyrule, +2.5 Kokiri at full scale). A refactor of the lifted game code alone moves only the smallest of the three; the replay chain is now the largest gap and the measured ceiling from 75 % scale down.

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
- Chain: GAME chain, and CPU total. Not the critical chain on the 3050 today (the replay and GPU chains are). Expected gain: INFERRED 2 to 3.5 ms of the game chain (MEASURED-MAIN basis: the stage job waits about 5.0 ms of its 5.3 ms in the bracket; 8 gates at 0.685 ms each = 5.5 ms of thread time; the wall gain is bounded by the slowest executor). Locks are NOT a lever: COUNT5 counter 71 found no wait above 20 microseconds a frame and no hold above 50 microseconds a frame at the dispatcher, the deferred commit or the commit slot; the only large hold on the main thread is the lock around the whole 84-job run (19.7 ms, one a frame). CPU total: the polling cost is NOT MEASURED (counter G1). Direct lever on the replay chain: the recorders' segment wall (8.6 ms for about 26 ms of work, about three threads' worth) is limited by the cores the game's threads use (4.4 of 6): freeing cores lets the replay width rise (INFERRED up to 2.7 ms of wall).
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
- What the measurements changed (COUNT5, MEASURED-MAIN): all the frame's draws are issued inside the 84-job run: 420 a frame in the Market (348 on the module workers, 72 on the main thread) and 679 in Hyrule Field (566 and 109), counted at the host's draw entry points; the other three runs issue 0 to 1.6. The per-draw recorded lists (the recorder f_806002e0, the commit f_8007de00) and the recording items (f_80084de0) are NOT the steady source (recorder 0.4 to 1.9 calls a frame, mostly in bursts at zone start; recording items 0.00 to 0.02 a frame). The earlier counters' 1,144 and 984 draws were counted at another point and are not reconciled (counter 91).
- Replaces: the host's per-call recording of the draw stream and the replay layer's handling of it; the lifted jobs keep issuing the draws at first. The first emitter to convert is the batch job f_8009bb80 (about 64 draws a frame through three draw stubs in the host's low code region, plus indirect calls f_80517330 about 70 a frame, f_800a8770 50, f_80ddcb00 7.5, f_814fb9a0 4); about 350 of the 420 draws come from job items of the 84-job description not yet attributed (counter 91 first).
- Native design: one record per draw (pass, sort key, RESOLVED program, pipeline and texture identifiers, vertex and index references, uniform-block addresses and ring slot, counts) written by the jobs (or by the host's draw entry points on their behalf) into per-thread arrays, merged by an explicit sequence number, with an explicit state-change marker only where the state really changes; consumed by one native submit loop that cuts the stream into segments by array index. View data kept out of the record so that a second view reuses the array. The old path stays during validation (A/B).
- Where the gain is (replay chain, MEASURED-3050 one run, count6 G6; the "fewer, larger submits" argument is DROPPED: the queue-submit calls cost 0.9 ms a frame in all, that is their whole ceiling):
  (1) The dry pass, 4.3 ms of serial wall (the largest single item). It exists so that helpers can start recording from the right state at each segment: it walks the stream once to find the state at every 64th draw. A flat array that carries each draw's resolved state (or an explicit state-change marker) makes the state at any array index known without a walk, so the dry pass becomes unnecessary; what it also does (render conditions, collecting uniform updates) must be supplied by the jobs. INFERRED gain up to 4.3 ms of wall (basis: its measured 4.3 ms and its documented purpose; part of it, the render conditions and uniform collection, may remain: a realistic range 2 to 4 ms).
  (2) The per-draw work, 20.4 ms summed over the recording threads: program lookup 3.6 and the texture path 3.2 are the two largest. A record with the program, pipeline and texture identifiers resolved once (when the state is set, not at every draw: the earlier counters found that 88 % of draws rebuild their descriptors and 31 % of program picks take the slow path) removes most of the program lookup (3.6) and pipeline lookup (1.2) and a large part of the texture work, for an INFERRED 4 to 6 ms of the summed thread time; the same record, with a state diff in the submit loop, removes redundant uniform, storage and descriptor binds (2.5 + 2.1 + 1.8 + 1.8 + 1.5 = 9.7 ms summed, INFERRED 30 to 50 % redundant). Because the segment wall is the summed work divided by the parallel width (26 ms over about 3 threads = 8.6 ms), 5 to 8 ms of summed work saved is about 1.7 to 2.7 ms of wall. CAUTION: earlier single-item levers (bindless textures, kept descriptors, texture resolution caching) measured only 0.05 to 0.3 ms on the critical path each (replay-cost s.5), so the INFERRED range is wide: 1 to 3 ms of wall.
  (3) The small command buffers recorded whole on the replay thread (1.9 ms): the flat array can cut every buffer into segments by index, so none needs to stay whole: INFERRED up to 1.9 ms (realistic 1 to 1.9).
  (4) The parallel width: 8.6 ms of wall for about 26 ms of thread time on a 6-core PC whose game threads use 4.4 cores. The recorders share the cores with the game's threads (68 ms of CPU a frame): freeing cores (WP1's idle polling, WP8 and WP9 kernels) is a direct lever on this chain: if the width rose from about 3 to the 4.4 measured on the main PC, the same work would take about 5.9 ms of wall (a gain of up to 2.7 ms, INFERRED).
  Total INFERRED for WP3 on the replay chain: 4 to 8 ms of the 17.3 ms (dry pass 2 to 4, per-draw 1 to 3, small buffers 1 to 1.9), plus up to 2.7 ms from the width (shared with WP1).
- Contract: draw order inside a pass, the uniform blocks and their dirty marks written before the replay copies them, the one-frame-late reading of GPU results, the pass-begin helper f_802f3420 (1.3 to 2.1 calls a frame, all from f_802f37b0; the 2D layer is a pass inside the 84-job run).
- Risks: ordering across threads (the jobs run on the workers, 83 % of the draws); indirect and instanced draws whose arguments are written by compute; ParLock contention (the recorders' shared lock) moving instead of vanishing; VR second eye; the gain range is wide because the earlier per-item levers gave little.
- Proof: the same frame from the old path and from the flat array in one session (A/B): pixel identical on fixed-camera captures and a 600-frame replay, per pass; per-pass draw counts and sequence hashes equal; the fine profile's split (dry pass, segments, small buffers) before and after; host state changes per frame not higher.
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

### WP-G GPU work (decision-dependent; smaller than first thought)

#### What the 3050's GPU frame is made of (MEASURED-3050, count6, Market, camera turning)

| Level (render scale) | Unprofiled GPU ms | fps |
|---|---|---|
| 1 (100 %) | 14.5 and 14.6 | 53.7 and 53.4 |
| 2 (75 %) | 12.4 and 12.5 | 57.2 and 57.1 |
| 3 (67 %) | 11.85 and 11.9 | 57.2 and 57.5 |
| 4 (50 %) | 10.9 and 10.9 | 57.5 and 57.8 |
| 5 (58 % asked, drawn at 50 %) | 11.0 and 10.9 | 57.8 and 57.9 |
| 6 (33 %) | 10.3 and 10.3 | 58.0 and 58.0 |
| 7 (native with DLSS or FSR 4) | not in this build (FSR 3.1 only) | - |

Fixed part by the formula: (4 x ms at 50 % - ms at 100 %) / 3 = 9.7 ms unprofiled (serialised 11.6 ms). Pending on the 3050: Hyrule Field and Kokiri at 100 % and 50 %.

What the passes are (the pass-by-pass table of the 21 to 24 Nov profiles stays the best description of WHAT each pass draws, with its older milliseconds; the fixed/scaling flags still hold, the totals do not): a full-screen colour pass of about 1 ms (scales), a heavy scene pass every second frame (about 0.9 ms), scene passes of 0.2 to 0.5 ms each, a full-screen post effect (about 0.5 ms; scales), the foliage colour pass (0.6 ms in the Market, fixed) and its depth twin (5 % of it), grass and ground-cover passes (up to 1.6 ms in the Field, fixed), the volumetric fog compute (about 0.9 ms; fixed; fog off saves 0.7 ms at both 100 % and 50 %), ten small local shadow passes (0.13 ms), the sun shadow pass (not separated), the game's upscaling network (0.4 ms at 100 %, 0.3 at 50 %, replaced when our upscaler is on), the exposure meter sum (0.2 ms), other compute (culling for mesh passes, about 150 spans), the game's barriers (0.4 to 0.6 ms) and our emulation layer. Per-pass milliseconds on the current build are NOT re-measured (counter G2b: the per-pass profile on count6's build).

#### Levers, expected ms and what changes in the picture (current numbers)

| Lever | Expected GPU ms (Market) | Basis | What changes in the picture |
|---|---|---|---|
| Render scale 100 % to 50 % | -3.6 (14.5 to 10.9); to 33 % -4.2 | MEASURED-3050 count6 | softer image; below 75 % the fps does not rise (replay chain limit) |
| Volumetric fog off | -0.7 at both 100 % (13.8) and 50 % (10.2); fps unchanged (replay-bound) | MEASURED-3050 count6 | distant haze and ground mist gone; no black or flashing areas seen before; a menu option |
| Native renderer without the emulation layer (write-back, upload command buffers, mesh conversion, transfers, uniform updates, events) | about -1.4 (serialised rows 1.59 scaled by 0.87) | MEASURED-3050 rows count6; scaling and sum INFERRED | none expected |
| Barrier policy | up to about -0.7 (the serialised barrier rows 0.59 + 0.17 upload barriers, scaled); the older bound test (all barrier classes dropped: -1.9 ms) was made on older builds and is NOT re-measured | MEASURED-3050 rows; bound INFERRED | none for hazard folding; the bound test is not shippable |
| Foliage colour pass | none from a shader rewrite (-0.05 ms measured on an older build; the depth twin costs 5 % of it) | MEASURED-3050 (gpu11, older build) | skipping it leaves leaves as dark silhouettes: not a lever |
| Grass and ground cover | NOT MEASURED as a lever (density is chosen by the game's own code) | pass1, gpu11 | fewer or smaller blades if remapped: a quality option |
| Sun shadow map smaller (2^n per side) | NOT MEASURED (switch built; the 3050 A/B pictures equal to off) | pass1 | softer sun shadows at larger n |
| Compute dispatches (3.0 to 3.8 ms serialised at every scale and scene): see the table below; merge the tiny ones, take over the exposure meter and the fog | the fog is 0.7 (already a lever above); the meter about 0.2; the rest NOT MEASURED per program on the current build | MEASURED-3050 (count6 totals), gpu11 (older build: rows) | none expected for merging; fog as above |
| FSR 3.1 upscaler | +1.3 to +1.65 ms (13.5 ms at 67 %, 12.2 at 50 %): it COSTS more than the game's own path | MEASURED-3050 count6 | reconstructed image; a quality choice, not a saving |
| Variable-rate shading on smooth full-screen passes | NOT MEASURED on the 3050 (about 1 ms candidate on an older build; slowed the main PC twice) | pass1 | blocky 2x2 areas on passes read later by texel |
| Frame generation | doubles or triples the presented rate without changing GPU time per rendered frame; NOT MEASURED on the 3050 | perf-plan FG1 | interpolated picture; the HUD inside it is the open problem; about one frame more latency; owner decision 1 |
| Async compute | about 0 (0.02 to 0.08 ms of 2.5 to 2.9 ms of compute runs beside graphics on an older build) | MEASURED-3050 (ASYNC1) | none |

#### The compute dispatches that cost 3.0 to 3.8 ms at every scale (WP-G-c)

MEASURED-3050 (count6, serialised): Market 3.52 ms at 100 % and 3.0 at 50 %; Hyrule 3.78 and 3.13; Kokiri 3.79 at 100 %. They barely scale with resolution, so they are a fixed cost of their own, about a fifth of the GPU frame. The per-program split on the current build is NOT MEASURED; from the older profiles (gpu11, gpu-pass B1 and B3: 147 to 162 dispatches a frame, 153 spans of about 26 microseconds each; on the main PC about 100 of 168 spans are 1x1x1 or tiny) the candidates, with their older measured costs, are:

| Candidate | Older measured cost (3050) | What it is | Lever and how the picture changes |
|---|---|---|---|
| Volumetric fog (three compute programs) | 0.9 to 1.0 ms of the dispatch total (fog off: -0.7 ms on the current build) | two fog volumes, ping-ponged by frame parity | fog off (option); no half-rate version possible |
| The game's upscaling network | 0.29 to 0.42 ms (a different program per resolution) | the game's own anti-aliasing network | replaced when our upscaler is on (our upscaler costs more: +1.3 to 1.65 ms) |
| Exposure meter sum | about 0.2 ms | one 1x1x1 workgroup | taken over natively with the exposure ring: no picture change |
| Serial-code dispatches (a few threads each, 60 microseconds each) | about 0.36 ms in Kokiri | 128 threads of serial code | merge or rewrite; no picture change expected |
| Many tiny dispatches (1x1x1 and similar, 11 to 59 a frame) | 0.2 to 0.24 ms each program family | latency-bound small jobs | merge into one dispatch; no picture change expected |
| GPU-driven culling for the mesh passes and indirect-argument builders | 0.05 to 0.16 ms each, about 1.5 to 2 ms together (rest of the total) | per-pass visibility and draw arguments | native culling on the CPU (WP5) could remove some; picture unchanged if identical |
| Particle and debris state update | part of the dispatches (one compute pass over 5,000 slots) | the GPU-updated state block | WP10 scan on the CPU removes the CPU wait; the GPU part stays |

Counter to confirm: G15, a serialised per-program dispatch profile on the current build (program, grid, count a frame, ms) at 100 % and 50 % for the three scenes, on the 3050; and G16 (host side), the number of dispatches per frame by the guest function that issues them (return address of each dispatch call), so that each dispatch family is tied to a producer and WP-G-c can be sized.

#### What the arithmetic says (INFERRED from the two tables above)

From the 50 % level (10.9 ms): minus fog 0.7 gives 10.2 (this is MEASURED: 10.2 at 50 %); minus the emulation layer 1.4 gives about 8.8; minus the barrier work (0.2 to 0.7) gives 8.1 to 8.6. From the 33 % level (10.3 ms): minus fog 9.6; minus the emulation layer about 8.2; minus the barrier work 7.5 to 8.0. So the GPU chain reaches the 8.33 ms budget only at the lowest level (a third of the pixels) AND with fog off AND with the emulation layer removed; at 50 % it ends at 8.1 to 8.8, on the edge. The replay chain must also reach 8.33 (today about 17.3 ms), and that is the larger gap.

Chain: GPU (critical on the 3050 at 100 % scale only; from 75 % down the replay chain is). Parts inside WP-G: G-a pool handling that removes write-back, upload command buffers and mirror sync (about 1.4 ms today; the end state of WP3 plus the pool work); G-b barrier policy (up to about 0.7 ms, hazard-checked); G-c the compute dispatches (3.0 to 3.8 ms serialised everywhere: a fixed cost of their own; see the next table); G-d quality profile (owner decision); G-e game-side options (fog off, shadow map size, grass), with picture checks. Size: not estimated; G-a is the largest. Counters: G2 answered for the Market (Hyrule and Kokiri pending), G2b next, then G12.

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

### 3.3 Milestones on the 3050 (frame budget per chain; scene by scene)

| Milestone | Frame budget | Market | Hyrule Field | Kokiri Forest |
|---|---|---|---|---|
| 80 fps | 12.5 ms | GPU under 12.5 at 75 % scale and below (12.4 at 75 %: edge); replay chain 17.3 to 12.5 ms (WP3: the dry pass, per-draw work and small buffers, and the cores freed by WP1: INFERRED reachable) | GPU 11.0 at 50 %: yes at 50 %; replay chain 16.3 to 12.5 | GPU 10.8 at 100 %: yes already; replay chain 15.6 to 12.5 |
| 100 fps | 10 ms | GPU under 10 ms at no level today (10.3 at 33 %); fog off gives 9.6 at 33 %, 10.2 at 50 %; with the emulation layer removed about 8.8 at 50 %; replay chain about 7.3 ms to find | GPU 11.0 at 50 %: needs fog off and the emulation layer (about 8.8) ; replay chain 6.3 ms to find | GPU 8.3 to 9.0 at 50 %: yes (at 100 % 10.8: 0.8 over); replay chain 5.6 ms to find |
| 120 fps | 8.33 ms | GPU: lowest level, fog off, emulation layer removed (about 8.2), barrier work (7.5 to 8.0): the edge; replay chain about 9 ms to find (about 4 to 8 ms from WP3 plus up to 2.7 ms of width: not yet enough alone) | GPU: 50 % with the two cuts about 8.8, barrier work 8.1 to 8.6: the edge, a level below 50 % or WP-G-c needed; replay chain about 8 ms to find | GPU: 50 % reaches 8.3 to 9.0, about 6.7 to 7.4 with the cuts: reachable; replay chain about 7.3 ms to find |

Quality profile for each milestone: 80 fps at 50 % scale or below in every scene; 100 fps at 50 % with fog off and WP-G-a; 120 fps at the lowest level with all cuts (Market and Hyrule), and at 50 % with the cuts (Kokiri) (owner decision 1). In every row the replay chain, not the card, decides the date.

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
| (done) | G2 | GPU frame time against the render scale, with the serialised split | 3050 | ANSWERED by count6 for the Market (levels 1 to 6), Hyrule Field and Kokiri (100 % and 50 %); G2b (per-pass profile on the current build) and G15 / G16 (the compute dispatches) wanted |
| (one run answered) | G6 | the replay thread's breakdown on the 3050 | 3050 | ONE RUN: submits 15.7 a frame (0.925 ms), dry pass 4.3, segments and waits 8.6, small buffers 1.9, memory work 1.0, per-draw work 20.4 ms summed; the 8-run table is pending; WP3's argument rebuilt on it |
| 3 (pending) | G3 | the game chain's wall times (calc group, 54-job pass) on the 3050 | 3050 | budget table; whether WP1 shows in the frame time |
| 4 (pending) | G1 | idle-poll counts and CPU time of the six executors per frame | main PC and 3050 | WP1 (CPU-total gain) |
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

| new | G15 | serialised per-program dispatch profile (program, grid, count a frame, ms), 100 % and 50 %, three scenes | 3050 | WP-G-c |
| new | G16 | dispatches per frame by issuing guest function (return address), host side | main PC | WP-G-c |

Previously requested counters stay valid (map list: counters 40 to 93; COUNT5 answered 41, 42, 48, 51, 52, 53, 55, 56, 57, 58, 60, 62, 63, 66, 69, 71, 73, 76, 77, 78 in whole or part).

### 5.3 Exact probes for the four counters the pilot will run on the 3050

All on the RTX 3050 / i5-10400F PC, player state, no other work on the machine (a build or a second game beside the run halves the frame rate: perf-plan VAR1). Each cell: 3 runs, interleaved with the other arms, the first third of play left out, fps and the counters taken from the steady windows (from 40 s of play on). Host switch names below are the repository's own.

G2, the GPU time against the render scale (unblocks WP-G and the milestones).
- What to time: the GPU frame time and its split by group (graphics passes, compute dispatches, barriers, write-back, refresh, mirror sync, upload-buffer barriers, texture uploads, mesh conversion), unprofiled and serialised.
- Probe: the host's per-pass timestamps. Run A (shares): RX_VK_PASS_TIMING=2 with RX_VK_PASS_TIMING_TOP=80, take the last 600-present block of the log. Run B (real total): HOS_PERF_REPORT=1 with RX_VK_PERF_INTERVAL=60 and no pass timing; take the median of the "GPU time ... ms a frame" lines, and with HL_PROFILE_LOCAL=1 HL_PROFILE_BATCH_S=10 RX_VK_PROF_FINE=1 the unserialised per-pass profile.
- Path: host side (no game function involved); the default build with the order thread on; options dlss=0 upscaling=0 hdr=0 vsync=0, no frame cap.
- Scenes: the Market camera turning (the market-spin input from market-mid), Hyrule Field walking, Kokiri Forest.
- Cells (Market DONE by count6; Hyrule Field and Kokiri at levels 1 and 4 PENDING): the options levels 1 to 6 are 100, 75, 67, 50, 58 and 33 % (level 5 asks 58 % and is drawn at 50 %), level 7 is native with DLSS or FSR 4 and is not in this build; the log line "Render resolution: N % chosen, drawn at M %" records what was really drawn; then the upscaler arms at the profiles the owner will ask for (DLSS and FSR at fixed 67 % and 50 %), and the same without the volumetric fog (RX_VK_SKIP_PROG on its three programs).
- Length: 150 s of play a run (14 profile batches of 10 s); about 4,000 frames a cell.
- Output: GPU ms by group per cell and the fixed part by the formula fixed = (4 x ms at 50 % - ms at 100 %) / 3.

G3, the game chain's wall times on the 3050 (unblocks the budget table and WP1).
- What to time: elapsed nanoseconds, entry to return, of the job-group run function f_80070b20 at each of its call sites, with the thread: return addresses 0x80706d40 (54-job pass), 0x802ead44 (calc group), 0x80070d5c (8-job pass), 0x80707318 (18-job pass); mean, worst and the count per second.
- Probe: the COUNT1 counter framework (HOS_COUNT1=1 in the probe build of branch probe/count1, host nanosecond clock, thread-local stack, table = mean of the steady 10 s windows). Add the stage job f_83aff1f0 (per call) and its two bracket helpers f_806afae0 and f_806afe70 as COUNT4 counter 35 does.
- Path: BOTH: the translated job-group runner (as COUNT1 was run: the native job-group gates off, so f_8007fe60 runs translated) AND the default shipped build with the native gates on; the two give the "today" figure and the figure the scheduler package must beat.
- Scenes: Market camera turning (right stick), Hyrule Field walking; each at a 60 fps limit and uncapped.
- Length: at least 6 windows of 10 s (at least 3,600 frames) a cell.
- Output: the budget table's game-chain rows measured on the 3050.

G6, the replay thread's breakdown on the 3050 (unblocks WP3's gain; ONE RUN ANSWERED, the 8-run table pending).
- What was timed (count6, Market, order thread on, the fine profile and the performance report on, uncapped): queue-submit calls (15.7 a frame, 0.925 ms), waits for a recording slot (26.6 a frame, 0.12 ms), waits for the GPU (0.1 ms), the replay thread's submissions (16.9 ms), replay_handle 15.7 = dry pass 4.3 + segment recording and wait for the helpers 8.6 + recorded whole 1.9 + memory work 1.0 (inside: memory sync 0.38, dry loop 2.3, own segment 3.4, waits and submits 1.6), and the per-draw host work summed over the recording threads.
- Still wanted (for the pilot's remaining runs): the same in Hyrule Field and Kokiri; order thread off; the per-draw table at the 8 runs; the sampled leaf time of the replay thread by function for the present call and the segment recording (counter 98), to relate the sampled 10.23 ms to these rows; the parallel width (recording threads busy over the segment wall) with and without the game threads loaded.
- Output: the decomposition of the replay chain used in section 1.4.

G1, the executors' waiting and the CPU it costs (unblocks WP1's CPU-total gain).
- What to time: in the actors' dispatcher f_8004ab40: calls and slept nanoseconds of the idle sleep at return address 0x8004ec24; calls and waited nanoseconds of the two blocking waits at 0x8004af4c and 0x8004e8fc; calls of the signal at 0x8004b178 and 0x8004bca8; per thread, per frame. On the host side: the number of sleeps shorter than 1 ms that the host turns into a yield loop, the yield iterations, and the time spent in them. Per thread: user plus kernel CPU time from the operating system for the six executor threads, the main thread and the replay workers, per 600-frame window.
- Probe: guest function entry/exit counters of the COUNT1 framework at the three return addresses; the host's sleep import; OS thread times read at the window boundaries.
- Path: the translated runner (as COUNT1) and the shipped build; the same two builds as G3.
- Scenes: Market camera turning, Hyrule Field walking, uncapped and at a 60 fps limit.
- Length: 6 windows of 10 s a cell.
- Output: the share of the game threads' 68 ms of CPU a frame spent waiting, which is the CPU the scheduler package returns to the replay recorders.


## 6. Status of this draft

Sixth version. The source check of the replay chain's "10.23 ms under the queue submits" (it was a sampled share of the replay thread's leaf time in the driver, kernel and window-system modules, not the submit calls) is folded in, together with the 3050's first G6 breakdown (ONE run: 8-run table pending): the replay thread's 16.9 ms is a serial dry pass (4.3), segment recording with the wait for helper workers (8.6 for about 26 ms of thread time), small command buffers recorded whole (1.9) and memory work (1.0); queue-submit calls cost 0.9 ms and the GPU is not waited for. The "fewer, larger submits" argument is dropped; WP3 is re-argued on the dry pass, the per-draw work and the small buffers, and WP1 gets a direct lever through the cores. Earlier versions' changes stand (COUNT5; count6 GPU numbers per scene). PENDING on the 3050: the G6 8-run table, G3, G1. Gaps are marked NOT MEASURED or pending.
