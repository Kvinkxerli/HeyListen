<!-- Copyright (C) 2026 Sacrappy -->
<!-- Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md -->

# Memory by class: the renderer's memory layer made native (1 December 2026 -)

The owner's order of 1 December: replace the generic emulation of the console's shared memory (page marks read at every
submit, captures, VRAM mirrors, write-backs) by handling that knows what each range is. This note is the plan and the
log of its steps. Worktree `HeyListen-wt\refonte`, branch `refactor/wp3-main`, scratch `E:\OOT\scratch-refonte`.

## What the layer costs today (RTX 3050 / i5-10400F, Market, camera turning, 60 fps, sample `rf-3050-mkt`)

- The order thread is the serial stage: its submit work is 13.5 ms of a 16.6 ms frame. No thread is at 100 %; the four
  replay workers run 20 % each.
- Memory work is 35 to 40 % of the renderer threads' running samples: `gpu_buffer_bind` 9.1 %, `copy_hash_page` 6.0 %,
  the left-out ranges' note 5.3 % (a diagnosis: moved behind the bind memo, step M1), `submit_memory_work` 3.2 %, the
  collection 3.0 %, `burst_end` 2.2 %, `end_submission` 2.1 %, the mirrors' syncs 3.2 %, `diff_gpu_wrote` 1.5 %.
- On the order thread alone it is about a third of the running time: about 3.5 ms a frame.
- The written-page collection (`RX_VK_MEM_DIAG`, run d9-f17): 0.07 ms a submit, 0.063 of it the host's read of the
  marks of every range the GPU can reach (4.8 GB of pools, 1.2 M mark bytes) to find about 90 pages. About 16 submits
  a frame: 1.1 ms a frame, and its cost follows the size of the pools, not what was written.

## What is known about the classes (memory-boundary.md section 7, measured 13 November with the pool trap)

| Pool flags | What | Size | Written by the game in 35 s of play |
|---|---|---|---|
| `0x024` | static resource data, CPU cached (textures, geometry) | 3.35 GB | under 1 MB (the decoder at load, a memory move) |
| `0x064` | shader code | 316 MB | none |
| `0x022` | per-frame data, CPU uncached (uniforms, instances) | 104 MB | 25 MB: the game's write traffic |
| `0x021`, `0xa1` | no CPU access: the GPU's own | (not in the trap) | cannot be |

So nearly all the writes land in about 100 MB, and nearly all the marks read at each submit are of 3.7 GB that is not
written in steady play.

## The plan, each step behind a switch, proven by pictures and an A/B on the 3050

1. **M1 (done, on by default)**: the diagnosis note off the per-binding path.
2. **M2 (built, `RX_VK_COLLECT_GAPS=1`, off)**: the order thread's collection reads only the marks outside the
   captures' ranges (a captured range's marks were read and written back for nothing). Exact by construction.
3. **M3: the collection and the captures by class.** The per-frame pools (`0x022`) are read at every submit; a static
   pool (`0x024`, `0x064`) is read only while it is *hot*. Exactness comes from the processor, not from a guess: a
   static pool's pages are made read-only once it has been quiet; the first write faults, the handler gives the region
   back its write access and marks it hot, and a hot region is read at every submit until it has been quiet again. The
   pieces exist: the pool trap (`host/hos_memsplit.c`), the touch handler (`commit_on_touch`), the cold-page work
   (`host/hl_mem.c`). To settle before building: host and kernel writes into a protected page (a file read into a game
   buffer fails on a read-only page instead of faulting: every `HOS_WRITTEN` site and every OS call given a guest
   buffer must open the region first), the imports that pin pages, Linux (mprotect and the signal handler).
4. **M4: the GPU's own pools** (`0x021`, `0xa1`, and written ranges nothing reads back): VRAM only: no mirror sync
   from guest memory, no write-back, no stamp. The readbacks the game does make (the 12 functions that call
   InvalidateMappedRange, classes R1 to R6) stay explicit, through the readback ring.
5. **M5: per-frame data uploaded by range**: what a draw binds from a `0x022` pool is copied for that draw (the stream
   copy that exists for small reads), so those pools need no capture, no mirror and no marks at all.
6. Then the pieces 8 and 9 of recording-state.md (the pool's sync pair and the capture, per submission) are gone with
   the mirrors and captures, which is what blocked the overlap of consecutive command buffers.

## Log

- 1 Dec, A/B on the 3050 (Market, fps over the whole run, 3 rounds): `RX_VK_DRY_PROGRAM_CACHE=1` nothing (54.7 against
  54.2); `RX_VK_DEFER_JOIN=1` worse (55.8 against 53.8, 2 rounds). Both closed.
- 1 Dec, M1 (`rf1b`): first round 53.8 with the note at every binding, 55.6 without. Two more rounds running.
- 1 Dec, the steady metric (rfstat.py: the median of the log's fps lines and submit times over each run's second half; the
  whole-run fps moved by +-1.5 with nothing changed). 3050, Market unless said:
  | step | A | B | submit ms A -> B |
  |---|---|---|---|
  | M1, the note behind the memo (A: at every binding) | 60.5 | 60.3 | 13.58 -> 13.41 |
  | M2, `RX_VK_COLLECT_GAPS=1` | 61.0 | 61.0 | 13.41 -> 13.21 |
  | M2, Hyrule Field | 66.0 | 65.4 | 12.46 -> 12.54 |
  | M3, `HOS_COLD_WATCH=1` with M2 (first A run not steady, left out) | 60.2 | 60.4 | about 13.3 both |
  None moves the frame rate; the submit time falls by 0.2 ms at most. The collection was not where the order thread's time is.
- 1 Dec, where the order thread's 13.5 ms is (sample rf-3050-mkt, 2,923 instants): running 63 %; waiting 37 %: for a job
  from the game 6.5 % of the frame, for its workers at a big command buffer's join 7.4 %, in VkImage creation and destruction
  (vmaCreateImage's bind, destroy_image) 4 %, in queue submits 1.5 %, the rest locks. Of its running time: its own segment
  recording 53 %, draw() 32 %, the driver 24 %, build_descriptors 19 %, dispatch 14 %; memory work about a third:
  gpu_buffer_bind 8.1 %, submit_memory_work 7.7 %, burst_end 5.5 %, end_submission 5.1 %, finish_recording 4.9 %, the
  mirrors' syncs 7.7 %, diff_gpu_wrote 3.4 %.
- 1 Dec, M4 facts (3050 Market log): the GPU writes 9,738 pages a frame that are put off (RX_VK_WB_LAZY, on there by the
  measured link); 630 pages a frame are written back by the 30-present deadline; the CPU read NONE of the pages put off
  (0.00 a frame at a CPU read, 0.00 at a sync); 16 MB a frame go through the write-back's diff. A/B running:
  `RX_VK_WB_LAZY_FRAMES=3000` against the default 30.
- 1 Dec, M4a (`RX_VK_WB_LAZY_FRAMES=3000` against 30, on M2+M3): Market 61.1 against 60.8, Field 65.8 against 65.9: nothing.
- 1 Dec, R1 / R2 (render target images): `RX_VK_POOL_IDLE=120` on the main PC still makes 57 % of them new;
  `RX_VK_DEPTH_BUCKET=128` (rf1e) raises the reuse (5,977 against 977 in a Market run) but 9,147 are still made new:
  other shapes churn too. `RX_VK_POOL_SHAPES=1` (rf1f) counts them by shape.
- 1 Dec, THE QUESTION THE NULL RESULTS RAISE: nothing taken off the order thread moves the 3050's Market from 60 to 61 fps.
  Hypothesis: the frame is not bound by the order thread's CPU but by a loop through the GPU. The game's culling job polls
  for the previous frame's culling results (block R4), which the frame's LAST submission writes: the GPU must have run the
  whole frame's work before the next frame's culling can go on (the log's own line: "GPU tail before the late waits: 7.62 ms
  busy with no gap before the waited value's end"; 4.5 ms on the 5070). The period would then be the GPU's frame time
  (12.4 to 12.9 ms in the Market on the 3050) plus a serial CPU head of about 3 to 4 ms (culling, the first draws, their
  recording), and the order thread fills the time it is given. Same shape on the 5070: GPU 7.1 ms, frame 8.3 to 10 ms, the
  main thread blocked 72 % of the time. Test running on the 3050: render resolution 100 % against 33 %.
  If confirmed, the lever for both targets (120 fps on the 3050, 200 on the 5070, the owner's order of 12:45) is to take the
  GPU's frame out of that loop: the R4 writers run ahead of the frame's remaining GPU work, or their inputs are produced
  earlier; the memory steps stay as CPU relief.
- 1 Dec 13:10, WHAT BOUNDS EACH MACHINE (the owner's targets: 120 fps on the 3050, over 200 on the 5070; both machines used at once;
  the 3050's runs go through its own session from now on):
  - 5070, Market: render resolution 100 % against 33 %: 118.5 against 123 fps (GPU 7.2 against 5.5 ms): the GPU is hardly in the
    loop. The order thread runs 57 %. The main thread is blocked 72 % on its job groups: the GAME CHAIN (about 8.2 ms) bounds it.
  - 3050, Market: the first 33 % run gives 61.9 against 57 to 61 at 100 %: not GPU-bound either (two more runs pending, tag gp). Nothing
    taken off the order thread moved it. Its fps is half the 5070's, which is about the ratio of the two processors' single-thread
    speed on this code: the game chain is the likely bound there too (counter G3 of the spec was never measured).
  - The culling job's wait for the R4 result (rbearly's line): 5070: 15 reads waited 0.6 ms for the order thread's recording and 337
    waited 0.46 ms for the GPU's copy in 120 frames: about 1.4 ms a frame of an 8.2 ms frame. 3050: 68 at 1.66 ms and 200 at
    0.78 ms: about 2.2 ms a frame of 16.5.
  So the next work is on the game chain (the job groups' waits, the culling job's wait for R4, the scheduler: spec WP1), measured
  on both machines; the memory steps stay as CPU relief and as what the overlap of command buffers needs.
- 1 Dec, render target images on the 5070 (Market, one run each): made new 10,461 (default) -> 3,357 (`RX_VK_DEPTH_BUCKET=128
  RX_VK_POOL_IDLE=120`) -> 2,197 (`=256`, `=600`; reused 14,653); fps 117.4 / 121.0 / 123.4; VRAM +620 to +730 MB (the pool holds
  300 to 600 MB). Even fixed shapes (384x384, 1280x720) were made new hundreds of times with the 8-present idle rule.
- 1 Dec 14:00, 5070, the culling job's wait for R4 is NOT the bound either: `RX_VK_RB_EARLY_PREV=1` (the previous value, no wait)
  against the default, Market, camera turning, 3 interleaved rounds, medians of the second half, runs deaf to the keyboard
  (`scratch-refonte/ab.sh`; the owner's key presses had sent two earlier smoke runs into a menu): 111.2 / 115.8 / 116.1 with
  the wait, 111.2 / 115.0 / 116.0 without; about 2,270 draws a frame in all six; submit 6.0 to 6.4 ms. The +10 % of the single
  pair before it was noise.
  What is left as the bound on the 5070 (frame 8.6 ms): the game's own job chain: the calc group (4.3 ms) and the 54-job pass
  (4.9 ms) of the spec, measured on 29 Nov, with their waits in the stage bracket. Next: read docs/native-engine/critical-jobs.md,
  game-waits.md and jobs-boundary.md, take a job trace of one frame (HOS_JOBTRACE) on both machines, then code block 1.
- 1 Dec 14:20, the 3050's resolution test (its session ran it; rfstat medians): Market 100 % 56.6 fps (submit 14.85 ms) against
  33 % 62.1 (13.04); Hyrule Field 57.0 (14.50) against 73.9 (10.85). At 1440p native the 3050 IS GPU-bound (the Field by 30 %);
  at 33 % the CPU chain is left: about 16 ms in the Market, 13.5 in the Field. (The default there is Render resolution Auto,
  not 100 %: the 60-61 fps of the earlier A/Bs.)
- 1 Dec 14:25, JOB TRACE on the 5070 (HOS_JOBTRACE, Market, camera turning, build rf1f, 3 s = 321 frames, 9.35 ms a frame under the
  trace; file scratch-refonte/jt-5070-mkt.txt, report jt-5070-mkt.report.txt; give the path with forward slashes). The main
  thread's frame:
  | part | ms a frame |
  |---|---|
  | wait for the 54-job pass (lr 0x80706d40: the actor stage, physics, cloth on the six executors) | 4.17 |
  | wait for the 84-job run (lr 0x802ead44: the calc and render group) | 1.54 |
  | 20 us sleeps in the culling job (lr 0x8009a478: 36 a frame; the six culling jobs' lockstep, NOT the R4 wait: removing that wait changed nothing) | 0.72 |
  | its own work (the rest) | about 2.9 |
  The 54-job pass's wait is 95 % work of the executors (3.97 ms a frame), 4.3 % wake-ups, no unknown: 3.82 executors working on
  average; all six 50 % of that time, ONE alone 26 % of it (about 1.1 ms a frame of serial stretches). The module workers work
  21 to 26 % of the window and sleep-poll 0.8 ms a frame each. Wake latency is small (3 to 6 us mean).
  So on the 5070 the 200 fps target (5 ms) needs the 54-job pass about halved, the main thread's own 2.9 ms cut, and the
  lockstep sleeps gone: the game's own job code and its scheduling, which critical-jobs.md (13 Nov) already ranks: Havok
  Physics 39 % of the chain, the actor stage jobs, Havok Cloth, the graphics jobs; "under 3.2 ms is not reachable" without
  Havok native. All the lifter's options (A64_NATIVE_FP and _COLD, LOCAL_REGS, VECFP, FPXKEEP, SUB_V, FPX_EASY, LOCAL_VREGS) are
  already on by default.
- The 3050's trace: asked of its session (rf9.sh, files C:/OOT/pc3050s-out/refonte/jt-3050-mkt.txt and jt-3050-hf.txt).

## NEXT (the owner, 1 Dec 14:50: "continue sur le code du jeu et le rendu propre au jeu"; both machines at once; a whole block coded, pictures checked per piece, fps measured once per block)

Block G, the game's job chain (bounds the 5070 at 9.3 ms; about 16 ms on the 3050 once its GPU is relieved):
1. The native units still off: `HL_VIS=1` (the visibility job's box test, visibility-job.md) and `HL_MAINLOOP=1`: A/B running on
   the 5070 (scratch-refonte/ab-vis-ml.out), then the same on the 3050 through its session.
2. The culling job's 20 us sleeps (0.72 ms a frame on the main thread, 0.8 ms on each module worker): find what they wait for
   (visibility-job.md says the item is a small scheduler of its own, threads waiting for each other inside it; the R4 wait is
   ruled out) and answer it natively (an event instead of a poll).
3. The 54-job pass (4.17 ms): its serial stretches (one executor alone 26 % of the time): critical-jobs.md names them (the Havok
   solver task, the cloth child, the player's instance); the 3050's trace will say whether the shape is the same there.
4. The main thread's own 2.9 ms: not split yet (a sample of the main thread alone: scripts/vkprof.py with its name as prefix).

Block R, the game's own rendering (bounds the 3050 at 1440p native: GPU 14.5 ms in the Market, target 8.33):
1. What is ours in the GPU frame: the emulation layer (write-back, upload command buffers, mirror syncs: about 1.4 ms) and the
   barriers (up to 0.7 ms): the memory steps M4 / M5 of this note are the way to remove them.
2. The compute dispatches: 3.0 to 3.8 ms at every resolution, about 150 a frame, most of them tiny: the per-program profile on
   the current build (counter G15 of the spec) first, on the 3050.
3. The rest is the game's passes at the game's resolution (about 3.6 ms scale with the resolution between 100 % and 50 %): an
   honest floor to give the owner before any quality option is touched: about 14.5 - 1.4 - 0.7 - 2 = 10.4 ms (96 fps) at 1440p
   native without lowering anything, by the numbers on record.

- 1 Dec 15:40, JOB TRACE on the 3050 (Market, build rf1d, 168 frames in 3 s = 17.9 ms a frame under the trace; file
  scratch-refonte/3050/jt-3050-mkt.txt and its report), beside the 5070's:
  | main thread, ms a frame | 3050 | 5070 |
  |---|---|---|
  | wait for the 54-job pass (lr 0x80706d40) | 7.69 | 4.17 |
  | wait for the 84-job run (lr 0x802ead44) | 2.66 | 1.54 |
  | wait for the 8-job pass (lr 0x80070d5c) | 1.10 | 0.07 |
  | 20 us sleeps in the culling job (lr 0x8009a478) | 1.59 (74 a frame) | 0.72 (36 a frame) |
  | its own work | 4.72 | about 2.9 |
  | frame under the trace | 17.9 | 9.35 |
  The same shape at 1.9 times the time: the 54-job pass is 95 % executor work on both, 3.82 executors working on average, one
  alone 27 % of the pass. So block G is one block for both machines; on the 3050 it sits under the GPU's bound at native
  resolution and becomes the bound as soon as the GPU is relieved.
- 1 Dec 15:20, block G piece 1 on the 5070 (3 rounds each): `HL_VIS=1` 114.0 against 116.4 fps (noise); `HL_MAINLOOP=1` 111.3
  against 111.2. Neither is a gain. Piece 2 next: the culling job's sleeps.
- 1 Dec 16:00, block G piece 2, the culling job's sleeps: read at the site (lr 0x8009a478; our words, nothing quoted). The item is
  the small scheduler visibility-job.md describes: a thread that finds no part left to take, while the item's counter says the
  parts are not all done, sleeps 20 us and looks again; the main thread joins the item the same way. So the sleeps are the
  JOIN of the visibility item, not a wait for a result: the main thread cannot go on before the last worker's part is done
  whatever replaces the poll. An event instead of the poll would save the polling threads' CPU (0.7 to 1.6 ms of a thread a
  frame) and at most one 20 us step of wall time. NOT a lever for the frame time. Closed.
  What is left of block G is real work: the 54-job pass (executor work, one executor alone 27 % of it), the visibility item's
  own work (4.37 ms of CPU a frame over its threads, visibility-job.md) and the main thread's own 2.9 / 4.7 ms. The next piece
  is the serial stretches of the 54-job pass: critical-jobs.md's "first three replacements" (the Havok solver task 0x819b8e20
  and the Jacobian builder 0x819aeae8, bounded numeric code, as native kernels), then a sample of the main thread alone to
  split its own work.
- The 3050's session started the pool-idle A/B (rfchain6 / rf10.sh; NOTE its arms: A = RX_VK_POOL_IDLE=600, B = default).

## The owner's order of 1 Dec 16:10 and where the physics rewrite starts

"lance la réécriture native de toute la physique, optimise quand le sondage a signale; toute optimisation qui réduit le temps
d'attente / temps de travail est bonne à prendre même si elle ne donne pas de gains visible", and the work discarded earlier
for no visible gain is to be judged again (weaker machines).

Done at once: `RX_VK_COLLECT_GAPS` on by default (440f376de). To do, in order:
1. The visibility item's join by an event instead of 20 us polls (site lr 0x8009a478 in 0x800998a0; the SDK calls there are
   0x851063b0 then 0x85106220; the counter is the u32 at the item's +500 against a saved value; a global flag byte chooses the
   sleeping form). The game's own code decides when a part is done, so the event must be set where that counter moves: find its
   writers first (a native gate on the item, as hl::vis has).
2. Defaults after a gate (whole suite, pictures, both machines): `RX_VK_DRAW_FRONT_UNLOCKED` (0 wrong in 1.3 M checks),
   `RX_VK_DEPTH_BUCKET=128` with a pool idle that the VRAM rule bounds (the 3050's A/B of RX_VK_POOL_IDLE=600 is running: arms
   A = 600, B = default), `HOS_COLD_WATCH` once its 7 to 8 late marks in 150 s are explained, `HL_VIS=1` (no fault in 3 rounds).
3. Native physics. What exists: `hl::math` (engine/native/src/math: BodyBox, Bounds, MotionStep, Support; HL_MATH on by default),
   physics-loops.md sections 8 and 9 (units u1 to u3 and subIntegrateLastStep 0x8182dc20) and its exactness rules (section 4).
   Order from critical-jobs.md and physics-loops.md, each unit with the differential check of "The first three replacements":
   a. the solver task 0x819b8e20 whole (0.41 ms of the chain, 0.375 alone: the largest serial stretch): its `process` slot is
      answered by a64_lookup_replaced with no new lift; read its inputs and outputs first (physics-loops.md 2.1);
   b. the Jacobian builder 0x819aeae8;
   c. the step driver 0x803749e0 and its tasks in order (physics-loops.md 1.3), the narrow phase 0x8191ee00 (six instances),
      the broad phase, the point queries 0x82bcfae0;
   d. Havok Cloth (0x8016b320, 0x80166100).
   Start of the next session: read physics-loops.md 2.1, 4, 8 and 9, then the solver task's lifted body (local).

## 1 Dec, 15:30: what the reading after the order found

- **The 20 us polls of the visibility item are a help-while-waiting loop, not a plain join.** At the site (lr 0x8009a478) the
  code compares the item's counter (+500) with a saved value and, when they differ, sleeps one step and goes back to the top
  of the item's main loop, where it looks for work to take itself. A sleep under a millisecond is, on Windows, a yield loop
  until its time (`hos_thread.c`, `short_sleep_how`; the 0.5 ms timer would make the join late), so the main thread's 0.72 ms
  (5070) and 1.59 ms (3050) a frame there are processor time. An event needs a wake where the counter moves (the lifted
  workers' atomic stores) and one for new work; the lifted code calls no wake. Parked: it frees part of one thread on a
  PC of 4 cores and risks the join's latency. Worth doing only inside a native visibility item (below).
- **`HL_VIS` is not in this tree.** The native visibility unit lives on `perf/vis1` (10 commits, 660 behind main) and
  `refactor/vis3`; it was set aside on 22 Nov ("0.1 to 0.2 ms of the critical path"). The A/B of this morning with
  `HL_VIS=1` therefore compared the same build twice: its "nothing" says nothing. Under the owner's rule of 1 Dec the unit
  is to be judged again: rebase `perf/vis1`, check, native by default if exact.
- **The job trace's "work" share of idle threads was an accounting artefact**: the all-thread sample of the morning shows
  Porter, nn.npln.Shared, the six BaseProcCreateAndDelete threads and the PreActorModelCompose threads waiting 100 % of the
  time. Running shares (5070, Market): order thread 62.5 %, the six executors 37 to 42 %, main thread 31 %, the five module
  workers 26 to 29 %, the navigation worker 14 %, the four replay workers 17 % on average.
- **`RX_VK_DRAW_FRONT_UNLOCKED` is not a plain default flip**: the switch also turns the draw capture's bookkeeping on
  (`vk_replay.cpp`, the capture's own "on" test) and the kept answers serve only draws that are not mesh draws. A/B running
  on the main PC (tag `fu`); as a default it must first be cut loose from the capture.
- **Native physics**: given to an Opus agent (PHYS1, worktree `HeyListen-wt/phys`, branch `refactor/phys-native`, brief
  `scratch-kit/BRIEF-PHYS1.md`) with the owner's word: `sil` whole first, then the contact solver.
- **`RX_VK_DRAW_FRONT_UNLOCKED`, A/B on the 5070 (Market, tag `fu`, build rf1f)**: not a default. Round 1 (both arms
  in first person: slot b's options file had it on since 28 Nov, turned off during the run): submit 5.39 ms off against 6.07
  on. The one clean pair in the normal view: off 111.2 fps, submit 6.15 ms, programs 2.29 ms; on 109.6 fps, submit 6.45,
  programs 2.56. The time under "programs" does not fall and the submit is no shorter: as built, the switch brings the
  capture's bookkeeping with it. It stays off; cutting the kept answers loose from the capture is the only way it could pay.
- **All-thread sample, Market, 5070, build rf1f (`scratch-refonte/rf-s4-mkt.samples.txt`)**: physics is 15.6 % of the game
  threads' running time, none on the main thread: cloth 65 % of it, narrow phase 18 %, world step 6 %, solver 5.5 %, point
  queries 3 %, Jacobian build 2 %. PHYS1's order was changed to: `sil`, then the cloth leaves, then the contact solver.
- **`RX_VK_POOL_IDLE=600` on the 3050 (A/B of 1 Dec, tags `pl` and `plhf`)**: nothing within noise. Market, 3 rounds: 600 gives
  60.05 fps and 13.54 ms of submit, the default 60.63 and 13.36 (the default's rounds spread 58.2 to 62.0). Hyrule Field, 2
  rounds: 65.80 fps and 12.11 ms against 65.75 and 12.40. A longer pool idle alone does not pay; it stays at its default.
