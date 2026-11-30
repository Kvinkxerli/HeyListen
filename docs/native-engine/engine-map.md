# Native engine map: the frame, the render path and the exchanges (29 Nov 2026)

Copyright (C) 2026 Sacrappy. Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

Status: a first pass, written on 29 Nov 2026, corrected on 30 Nov and again the same day with the fifth batch of run counters; it will be corrected again as the open items are measured. It feeds the engine refactor (`refactor-plan.md`, `refactor-spec.md`).

Scope: where the recompiled game spends its frame, how the CPU and the GPU exchange data, and what a native x86_64 engine side would do instead. Written in our own words from reading the lifted C and from run counters. It contains no lifted code, no decompiled text and no game data. Function names are ours; addresses are guest addresses (module base 0x80000000). Every statement carries one tag: READ (seen in the lifted code), MEASURED (a run counter; Market scene unless stated), INFERRED (deduced, not confirmed).

## 1. The frame's order

- A frame goes through a top-level frame function (f_809667b0 -> f_83b6ea90 -> f_8348c680), a calc step (f_802eabd0 -> delegate runner f_802eacc0) and a module frame (f_80706be0). READ.
- Work is split into job groups. Builder f_80070ea0 turns a job description (a table of jobs with ordering edges) into a group; runner f_80070b20 / f_8007fe60 hands the jobs to the main thread and five module workers with an atomic counter. READ.
- Four group runs per steady frame (the order of the first one against the second is NOT settled: the calc step's group is started by a delegate callback of f_802eacc0; list order below is by role):
  1. the calc step's own group, which is the 84-job description of item 4 below (about 40 job calls, 8.7 ms of job time in the earlier counters: 8 executor gates f_83b001c0 at about 0.7 ms each, 2 graphics recording jobs f_80083580 at about 1.1 ms each, sound jobs, the culling job f_800998a0 six times);
  2. the 54-job description: 49 module wrapper jobs (run method f_83b78d80), the actor stage f_83aff1f0 (4.2 to 5.3 ms a call, measured: almost all of it waiting in the stage bracket for the other executors; see section 4), three f_805591e0 jobs, two small ones; 6.6 ms of job time;
  3. the 18-job description: all wrappers, 53 microseconds;
  4. the calc step's own 84-job description (run site 0x802ead44; it holds the culling job, the batch jobs and ALL the frame's draw issue: 420 draws a frame in the Market, 679 in Hyrule Field, about four fifths of them on the module workers; 11.5 ms of wall time under heavy probes; a chain of six fork/join groups, twelve stages deep) and, last, the present step's 8-job description (render items, 0.2 ms).
  Two more passes run only in the first frames. READ for the order and classes, MEASURED for the times.
- The module system registers six named stages (moduleCalc_, draw3DOpa_, draw3DXlu_, draw2D_, drawTool2D_, drawTool2DSuper_) in f_83b797e0. Which group is which stage is INFERRED: group 2 is the calc stage; the render item runner carries the 3D stages, and the key masks of the recording items are the pass kinds.
- Dependency chain across groups: calc, then view setup, then culling and batch jobs, then recording, then submit. INFERRED from data flow (camera written in calc and read by culling; culling lists read by recording).
- Native: keep the job-group model but run it on an engine thread pool with real dependency edges instead of atomic counters. The edge tables of the three descriptions are not yet dumped (open).

## 2. The render path

### 2.1 View setup
- Each view has a descriptor (array stride 0x53d8) and a pass item (stride 0x5548). f_804e61f0 copies the frame's camera block into the view (projection and view rows, history matrices); f_80822260 prepares culling for the pass item. READ.
- Two views exist in play, the second empty. MEASURED.
- Native: one view struct filled from the native camera. This is the single place a second eye for VR would be added; no other per-view uniform writer was found. INFERRED.

### 2.2 Culling
- The culling job f_800998a0 runs once per thread per frame (six calls) inside the calc group. MEASURED. It fetches the GPU-side visibility block (f_80365f00, the R4 result) and sets up the view. READ.
- Native: CPU frustum culling plus GPU occlusion results consumed one frame late with a version stamp (the game already does this for R4). READ for the stamp rule.

### 2.3 Recorded draw lists and their replay
- The batch job f_8009bb80 (one per draw list) walks the list, builds instance records (112 bytes each, f_8009ba60, f_814e86b0), writes uniform blocks, and issues about 64 draws a frame itself through three draw stubs; it also reaches the per-draw list recorder f_806002e0, which runs only 0.4 to 1.9 times a frame, in bursts at zone start. READ and MEASURED (COUNT5).
- Draw calls: ALL of the frame's draws (420 in the Market, 679 in Hyrule Field at the host's draw entry points; the earlier counters gave 1,144 and 984 at another counting point, not reconciled) are issued inside the calc step's 84-job run, about four fifths of them on the module workers. The recording items (f_80084de0) run 0.00 to 0.02 items a frame: they are NOT the main source (an earlier reading of 60 percent is withdrawn). Which job classes issue the other draws is NOT YET ATTRIBUTED (counter 91). MEASURED.
- The commit f_8007de00 stores a finished list into a slot of a command-memory manager under a mutex pair; the host replays the lists later. READ.
- Native: replace the host's per-call recording of the draw stream by a flat draw array per pass, built by the jobs and consumed by one native submit loop; the lifted jobs keep issuing the draws at first.

### 2.4 PrepareDraw and state diffing
- f_8008fc00 PrepareDraw compares the draw's state with the previous one and emits only changed bindings, through a per-variant table at 0x84c29878. READ.
- Many small memory moves per frame (about 6,100, mostly one-byte appends of a text builder making identifier and path strings on the executor threads, not render data) are visible beside it. MEASURED.
- Native: a state hash per draw; diff inside the native submit loop. INFERRED.

### 2.5 The four draw-emitter groups
- The groups of draw emitters are NOT yet attributed: the measured sites are the batch job's draw stubs (about 64 draws a frame) and its other indirect calls (f_80517330 about 70 calls, f_800a8770 50, f_80ddcb00 7.5, f_814fb9a0 4); the remaining draws (about 350 of 420 in the Market) come from job items of the 84-job description that have not been attributed. OPEN.
- Native: one emitter interface (mesh, direct, post), each filling the flat draw array.

### 2.6 The UI stage
- Render targets are bound by one helper (f_802f3420) called only from the two pass-begin methods f_83795c90 and f_802f37b0, so every pass, including the 2D layer, begins there. READ. The UI module's overlay method (f_83428ec0, 1,285 lines) draws the 2D layer; text boxes are rendered on their own thread (one function per box, f_80e6e0e0); movies are decoded on the host side (movie threads f_83b7cec0, f_83b809d0, renderer f_83b82250). READ.
- Native: UI as a separate 2D pass over the same flat draw array; keep the text texture thread.

## 3. Skinning
- Animation evaluation (f_801d99a0, about 548 evaluations a frame, 1.57 ms in total) runs inside the actor update, inside the actor stage. READ for the call chain (f_801d7ac0, f_80c934b0, f_8030b390, the actor update bodies), MEASURED for count and time.
- The pose (world matrices, 64-byte stride) lives in guest RAM. Per draw list, the batch job calls the palette writer f_81500200, which multiplies each joint's bind matrix by its pose matrix and writes 3x4 matrices (48 bytes per joint) into the mapped uniform block of the current ring slot. READ.
- The pose is produced by the animation step f_801d7ac0 (14.6 calls a frame in the Market, on the executor threads, finishing 2 to 6 ms into the frame, 8 to 18 ms before the first palette write in steady frames; the vendor animation library chain that an earlier reading named never runs). The palette is written on the main thread (71 to 82 calls a frame). The skeleton the palette reads is the model file's own skeleton block loaded in place; pose entries are 64-byte records (3x4 row-major in the first 48 bytes) in the model's own space, indexed by bone index. READ and MEASURED. The store that fills an animated actor's pose entry is not identified. OPEN.
- Native: compute the palette in the pose job and write it straight into the upload buffer; the palette loop is a small AVX2 kernel.

## 4. The actor system
- Creation: a create function takes a name and parameters (f_80392a70); the instance is built by f_83afdf90 and inserted into a locked list (f_83b072b0). READ.
- A create and delete thread (handler f_83ad0bf0, polling with timed sleeps) serves a request queue; the actor system constructor is f_83afef50 and owns the instance heap; phase lists are managed by f_80ed5d00. READ.
- A new actor counts as complete when its group state is in an allowed state, the in-flight count (f_83ad0060) is zero, the compose-record idle check (f_83b151d0) holds and the queue (f_808e9240) is empty. READ.
- The per-frame update is NOT one serial job. The stage job f_83aff1f0 opens a bracket (begin, end, delegates, release) and itself runs the actors' dispatcher f_8004ab40 as one more participant; the eight executor gates f_83b001c0 (about 0.7 ms each) are eight more entries into the same dispatcher by other threads. Measured: the stage job runs on one worker a frame and spends nearly all of its time waiting in the bracket helpers. The dispatcher (6,515 lines, inlined) is a lock-free task-graph scheduler over actor procs (51 compare-and-swap sites, 41 indirect job calls, 7 mutex sites, one timed sleep for idle executors). The four phases of f_806b0e80 form a chain; the six per-lane lists inside a phase are the parallel candidates. READ for the structure, MEASURED for the gate times.
- Delete goes through the same queue; actors are not freed inside the frame. INFERRED.
- A character actor's body table is allocated by the physics component (f_83b8a040) from the actor definition: a single physics member points to a controller-set file whose entity arrays give the body count; with no controller entities the count is zero and the allocation is skipped, leaving the body table null (the co-op puppet case). READ for the allocation rule, INFERRED for the definition members (read from the game's own player definitions, names only).
- Native: an entity table with explicit create and destroy queues drained at a fixed point of the frame; this replaces the polling thread; the scheduler replaces the dispatcher and its bracket (the 41 actor update calls stay lifted at first).

## 5. The player's facing
- A chain from a module global leads to an aim-vector object that is NOT built in normal play (first person, Z-target, attacks, shield, items, zone change: the reader never ran and the chain stayed empty); it appears only in states not yet reached (aiming camera, ledge takeoff). MEASURED. The facing of the player is driven by the walking and lock-on actions; the body turn goes through the physics body setter.
- The writer of the aim object is not identified because the object was never built in the tested states. OPEN.
- Native: expose facing as an engine value written before f_830395d0 runs (VR can supply it from a head or hand pose). INFERRED.

## 6. Exchanges with the GPU
- CPU to GPU: game-side uploads are ordinary stores into mapped memory; the host tracks written pages (every lifted store marks its 4 KB page) and copies them at submit (about 6 submits a frame). Flush calls declare 71-83 MB per frame while the host flush itself is empty. READ and MEASURED.
- GPU to CPU (result rings, each read after an invalidate call through the procedure table): R1 exposure ring (f_80357060, read and reset), R2 small result ring (f_80354060, about 65 reads a frame), R3 pair ring (f_8034f440), R4 culling result (f_80365f00, about 1.7 per view), R5 big lists (f_80362ff0), R6 particle and debris state (f_80364080, a slot-table scan of 5,000 slots per call with a compute dispatch, about 1 call and 0.4 ms per frame in total; the u32 once read as its node count is not a count). READ for the functions, MEASURED for the call rate; counts of the other rings from an earlier ledger.
- R1 to R3 share seven callers, which belong to one per-frame parameter-update family (0x8034xxxx helpers, about 9,000 lines in six variants). The standard variant looks a shader parameter up by name in the pass's parameter-set object and sets it (one such parameter is the dynamic resolution ratio, computed from two words of the view descriptor); the other variants read the GPU result rings in the same functions, so the family is a per-pass shader-parameter updater fed by view data and the rings. READ for the name lookup and set, INFERRED for the rest (exposure and post values are the other parameters). One helper also walks a table of 736-byte entries and clamps a blended level to a fixed range: its role is not determined.
- Native: consume every result one frame late with a stamp; feed the lifted parameter family from native values until its object is read.

## 7. Effects (vfx)
- The effect engine is a vendor library linked into the module (about 2,500 functions, 213,000 lifted lines, in the 0x8120xxxx range). READ.
- Per-frame effect update: about 37 effect-set updates a frame (Market) and 3.4 renderer-module calls a frame, on the main thread and the workers; the setup function an earlier reading named never runs; time below 0.2 ms a frame in the partial counts (complete time not obtained). READ and MEASURED. The effect library writes its per-emitter constants through the uniform wrapper f_800a8df0.
- Effect resources load on two loader threads at zone change. READ.
- GPU particle state is the R6 block updated by a compute dispatch. READ.
- The per-frame cost of the effect update is not measured. OPEN.
- The per-particle work is CPU SIMD code in a few large loop bodies (about 10,000 vector operations in four functions) plus a very large unrolled expression evaluator; the other large functions run at emitter creation. READ for the code shape, per-frame cost not measured. OPEN.
- Native: keep the library lifted; move its uniform writes and the R6 compute to the native renderer first; rewrite the four loop bodies in SIMD only if the measured frame cost justifies it.

## 8. Loading
- The archive resource system is one linked region (0x836d0000-0x836e3000, 313 functions): request side f_801bb8e0 and f_81213920 feeding f_836e0860, get-and-wait side f_8002f220 (61 call sites), loader, compose and decompression threads. READ.
- Textures and models are created in place in the memory pool by the compose threads; the measured stalls are first-touch page faults on the pool and a loader stuck in file close on a loaded machine. MEASURED (earlier runs).
- Native: an engine IO queue with the same key contract, decompression on IO threads, a pool arena committed up front, and a compose job that hands GPU-ready data over without a copy. INFERRED.

## 9. Open items
The attribution of the draws to job classes (counter 91); the store that fills an animated actor's pose entry; the aim vector writer; the full list of parameters the 0x8034 family sets (section 6); per-frame effect cost; the concrete mesh draw classes; the request keys of the resource system; per-stage physics times.
