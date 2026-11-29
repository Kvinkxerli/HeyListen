# Native engine map: the frame, the render path and the exchanges (29 Nov 2026)

Copyright (C) 2026 Sacrappy. Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

Status: a first pass, written on 29 Nov 2026; it will be corrected as the open items are measured. It feeds the engine refactor (`refactor-plan.md`).

Scope: where the recompiled game spends its frame, how the CPU and the GPU exchange data, and what a native x86_64 engine side would do instead. Written in our own words from reading the lifted C and from run counters. It contains no lifted code, no decompiled text and no game data. Function names are ours; addresses are guest addresses (module base 0x80000000). Every statement carries one tag: READ (seen in the lifted code), MEASURED (a run counter; Market scene unless stated), INFERRED (deduced, not confirmed).

## 1. The frame's order

- A frame goes through a top-level frame function (f_809667b0 -> f_83b6ea90 -> f_8348c680), a calc step (f_802eabd0 -> delegate runner f_802eacc0) and a module frame (f_80706be0). READ.
- Work is split into job groups. Builder f_80070ea0 turns a job description (a table of jobs with ordering edges) into a group; runner f_80070b20 / f_8007fe60 hands the jobs to the main thread and five module workers with an atomic counter. READ.
- Four group runs per steady frame, in order:
  1. the calc step's own group: about 40 job calls, 8.7 ms of job time (8 executor gates f_83b001c0 at about 0.7 ms each, 2 graphics recording jobs f_80083580 at about 1.1 ms each, sound jobs, the culling job f_800998a0 six times);
  2. the 54-job description: 49 module wrapper jobs (run method f_83b78d80), the actor stage f_83aff1f0 (4.2 ms), three f_805591e0 jobs, two small ones; 6.6 ms of job time;
  3. the 18-job description: all wrappers, 53 microseconds;
  4. the present step's 8-job description, whose run method f_80083960 is the render item runner (culling, recording, GPU result readers, graphics jobs).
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
- The batch job f_8009bb80 (one per draw list) is a producer: it walks the list, builds instance records (112 bytes each, f_8009ba60, f_814e86b0), writes uniform blocks, and records per-draw command lists through f_806002e0 (begin, end, commit via f_834bf260, f_834bb6b0, f_8007de00). It does not emit the draw calls itself. READ (an earlier reading that it did was refuted by counters).
- Draw calls are emitted in the recording items: f_80084de0 with three inlined key loops emits about 60 percent of the draws; the rest come from the other emitter groups (2.5). 1,144 draws per frame in Market, 984 in Field. READ for structure, MEASURED for counts.
- The commit f_8007de00 stores a finished list into a slot of a command-memory manager under a mutex pair; the host replays the lists later. READ.
- Native: replace per-draw recorded lists by a flat draw array per pass (sorted by the existing key), built by jobs and consumed by one native submit loop.

### 2.4 PrepareDraw and state diffing
- f_8008fc00 PrepareDraw compares the draw's state with the previous one and emits only changed bindings, through a per-variant table at 0x84c29878. READ.
- Many small memory moves per frame (about 6,100, mostly one-byte text-builder copies, not render) are visible beside it. MEASURED.
- Native: a state hash per draw; diff inside the native submit loop. INFERRED.

### 2.5 The four draw-emitter groups
- (a) the recording item key loops (f_80084de0); (b) the model path (display lists built by f_804566e0; mesh draw through a virtual method at vtable offset 488; the concrete classes are not recovered); (c) a family of direct-draw functions in the 0x815xxxxx range; (d) the post pass (f_80299510). READ for the groups, INFERRED for how the draws split between them.
- Native: one emitter interface (mesh, direct, post), each filling the flat draw array.

### 2.6 The UI stage
- The UI module's overlay method (f_83428ec0, 1,285 lines) draws the 2D layer; text boxes are rendered on their own thread (one function per box, f_80e6e0e0); movies are decoded on the host side (movie threads f_83b7cec0, f_83b809d0, renderer f_83b82250). READ.
- Native: UI as a separate 2D pass over the same flat draw array; keep the text texture thread.

## 3. Skinning
- Animation evaluation (f_801d99a0, about 548 evaluations a frame, 1.57 ms in total) runs inside the actor update, inside the actor stage. READ for the call chain (f_801d7ac0, f_80c934b0, f_8030b390, the actor update bodies), MEASURED for count and time.
- The pose (world matrices, 64-byte stride) lives in guest RAM. Per draw list, the batch job calls the palette writer f_81500200, which multiplies each joint's bind matrix by its pose matrix and writes 3x4 matrices (48 bytes per joint) into the mapped uniform block of the current ring slot. READ.
- The function that fills the pose array is not identified. OPEN.
- Native: compute the palette in the pose job and write it straight into the upload buffer; the palette loop is a small AVX2 kernel.

## 4. The actor system
- Creation: a create function takes a name and parameters (f_80392a70); the instance is built by f_83afdf90 and inserted into a locked list (f_83b072b0). READ.
- A create and delete thread (handler f_83ad0bf0, polling with timed sleeps) serves a request queue; the actor system constructor is f_83afef50 and owns the instance heap; phase lists are managed by f_80ed5d00. READ.
- A new actor counts as complete when its group state is in an allowed state, the in-flight count (f_83ad0060) is zero, the compose-record idle check (f_83b151d0) holds and the queue (f_808e9240) is empty. READ.
- The per-frame update is the actor stage f_83aff1f0 plus eight executor gates f_83b001c0; visits are driven by phase lists and a slot-table scan (f_80364080 visits 5,000 slots and advances about 860 per call). READ and MEASURED.
- Delete goes through the same queue; actors are not freed inside the frame. INFERRED.
- Native: an entity table with explicit create and destroy queues drained at a fixed point of the frame; this replaces the polling thread.

## 5. The player's facing
- A chain from a module global (GOT slot 0x84c9e888) reaches the aim vector (three floats), read by the aim-to-angular-target function f_830395d0 and then by f_80950f40, f_8094fde0 and f_8014b790, which produce the next angular velocity. READ.
- Who writes the aim vector is not identified. OPEN.
- Native: expose facing as an engine value written before f_830395d0 runs (VR can supply it from a head or hand pose). INFERRED.

## 6. Exchanges with the GPU
- CPU to GPU: game-side uploads are ordinary stores into mapped memory; the host tracks written pages (every lifted store marks its 4 KB page) and copies them at submit (about 6 submits a frame). Flush calls declare 71-83 MB per frame while the host flush itself is empty. READ and MEASURED.
- GPU to CPU (result rings, each read after an invalidate call through the procedure table): R1 exposure ring (f_80357060, read and reset), R2 small result ring (f_80354060, about 65 reads a frame), R3 pair ring (f_8034f440), R4 culling result (f_80365f00, about 1.7 per view), R5 big lists (f_80362ff0), R6 particle and debris state (f_80364080, with a compute dispatch). READ for the functions; counts from an earlier ledger.
- R1 to R3 share seven callers, which belong to one per-frame parameter-update family (0x8034xxxx helpers, about 9,000 lines in six variants). The family updates a table of fade-level entries (736 bytes each). Which fields are dynamic resolution, exposure or post is not determined. INFERRED.
- Native: consume every result one frame late with a stamp; feed the lifted parameter family from native values until its object is read.

## 7. Effects (vfx)
- The effect engine is a vendor library linked into the module (about 2,500 functions, 213,000 lifted lines, in the 0x8120xxxx range). READ.
- Per-frame effect update runs as job items from the job runner (chain f_8126f660 <- f_81270540 <- f_8007f340 <- f_8007fe60) on module workers, and writes per-emitter constants through the uniform wrapper f_800a8df0. READ.
- Effect resources load on two loader threads at zone change. READ.
- GPU particle state is the R6 block updated by a compute dispatch. READ.
- The per-frame cost of the effect update is not measured. OPEN.
- Native: keep the library lifted; move its uniform writes and the R6 compute to the native renderer first.

## 8. Open items
Edge tables of the three job descriptions; the pose producer; the aim vector writer; the parameter-object layout of section 6; per-frame effect cost; the concrete mesh draw classes.
