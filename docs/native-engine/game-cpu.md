<!-- Copyright (C) 2026 Sacrappy -->
<!-- Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md -->

# The game's own CPU frame outside physics: where it goes, and what was cut (GAMECPU1, 2 December 2026)

Worktree `HeyListen-wt\gamecpu`, branch `refactor/game-cpu` (from `refactor/wp3-main`), scratch `E:\OOT\scratch-gamecpu`.
Physics (`engine/native/src/math`, `hl_math.c`, the Havok functions) belongs to the PHYS branch and is only named here to be
left out. No translated code is quoted; functions are named by their guest address and described in words.

## Evidence

- **One all-thread sample of the Market on this PC** (build rf1f, `market-mid` save, scene `market-spin`, map line
  `Market_Child` confirmed, 102 fps, `HOS_SAMPLE_ALL`, 4,277 rounds of every game thread): `gc-s1-mkt.samples.txt`. The three older
  samples of the same build (`rf-s2..s4-mkt`) agree within a point on every figure below; they are pooled where a figure needs
  many samples (the hot-function list). Tools (scratch, not in the repository): `an.py` (reader), `mainsplit.py`, `leaf.py`,
  `hotlist.py`, `order.py`.
- **Times in ms come from the 3050's records** (`chain-gpu-3050.md`: Market, 17.9 ms a frame under the job trace): the main
  thread waits 7.86 ms for the staged fan-outs, 2.66 for the 84-job run, 1.10 for the 8-job pass, sleeps 1.59 in the culling
  loop, runs 4.72 itself. This PC is much faster, so only **shares** of samples are transferable; a share is not a ms on
  the 3050 and the table says which is which.
- The sampler sees a stack 16 frames deep, innermost first: the job of a deep stack is unknown (21 % of the executors' running
  samples), and a leaf in inlined code (write marks, polls, the context's loads) cannot be told from the function around it.

## What the threads do (shares of each thread group's samples, Market)

**Main thread** (all samples, waiting or not): 50.4 % blocked in the staged wait (`Stages::wait`, an event wait) - the 7.86 ms;
8.9 % blocked in the last stage's `await_done` - the 84-job run; 13.8 % running a module job itself while it waits (almost all of
it the graphics module's job 0x80083960: the invalidate / readback wait and the recording copies); 9.6 % in the guest's sleep
poll inside that job (the "culling sleeps"); 7.7 % running other job-group work; **6.0 % its own work outside the job group**
(the 4.7 ms: 2.5 % one frame-level function 0x81222ce0 and the callees under it, 1.1 % 0x809667b0, the rest small); 3.5 % blocked
outside. Of the main thread's own work 40 % is `memcpy` (ucrtbase) inside our command-recording copies
(`nvnCommandBufferEndRecording` flattens a recording, `CallCommands` copies it again into the caller): the main thread's own work is
flat game logic plus these copies; no function other than those holds more than 2.5 % of its samples.

**Executors** (six, 40 % of their samples running): 77 % of running time is translated game code, 5.2 % `spin_until_set`
(the 20 us spin before a queue or event sleep), 2.1 % the native dispatcher's own loop, 1.2 % `obj` (nn handle lookup), then
physics leaves. Jobs by share of running samples: Havok cloth worlds 0x80166100 16.5 %, cloth 0x8016b320 3.5 %, task runner
0x8004fe90 8.0 %, world step 0x803749e0 2.0 % (**physics: 30 %**); **outside physics**: the last stage's jobs 0x800b73d0 13.8 %,
actor stage job 0x800b3ce0 10.0 % (the player's is one instance), late actor stage job 0x83af59c0 6.5 %, 0x800aff80 5.4 %,
0x800c0920 2.7 %, 0x802ca820 2.5 %, the sub-runner 0x80049280 2.5 %, 0x8042b0c0 1.3 %; unknown 21 %.

**Module workers** (five): 72.7 % of their running samples are under the graphics module's job 0x80083960 (readback wait and recording
copies), of which **23 % is the guest's sleep poll** (`sleep_away`); the rest are 0x83b78d80 4.4 %, 0x80435300, 0x83b02960.

**Host leaves under all game threads, outside the physics math** (share of the executors' running samples; ms from the 3050 where
a record exists): floating-point helpers `a64_vfpx_*` and `recomp_fp_estimate` 4.3 % - **but 93 % of those samples are inside the
Havok functions** (callers 0x81c7f880, 0x81c86720, 0x81c7d2e0, 0x81b8c000...), so they are the physics agent's; the non-physics
remainder is 0.1 %. `a64_lookup` (indirect call lookups) 0.5 %, `site_call` 0.3 %, `hos_now_ns` 0.4 %, `mutex_lock` 0.3 %,
`___chkstk_ms` 0.2-0.4 %, vcore waits (`vc_acquire`) 0.5 % (the host counts 75,000 waits of 20-80 us in 5 s, spread over every
thread). Write marks and polls are inline in the translated code and do not show as leaves.

## The ranked table

"Chain" = on the main thread's critical path (ms a frame on the 3050). "Exact" = same results by construction or by check.

| # | What | Size | Cut | Exact | Effort | State |
|---|---|---|---|---|---|---|
| 1 | The staged fan-outs: a chain of barriers, six executors busy 3.82 on average (a stage's width, the dependent jobs), one executor alone for 1.71 ms of the 7.86 ms | 7.86 ms chain | none without changing the game's job graph; the pieces are physics (0.9 ms alone) and the player's job (0.36 ms) | - | large | list scheduling measured nothing (`HL_JOB_LPT`, CHAIN1); the barrier cannot be moved without game semantics. Not done |
| 2 | Translated game code of the non-physics jobs (0x800b73d0, 0x800b3ce0, 0x83af59c0, 0x800aff80, 0x800c0920, 0x802ca820...): 77 % of executor time, flat (no function over 3 %) | every job on the chain scales with it: 5 % faster code is about 0.3 ms of the 7.86 | cheaper code for all of it (table below) | yes | medium | **cuts 1-3 below** |
| 3 | 18.4 % of the running samples sit in functions outside the hot list (compiled at O1, no blocks, no profile); the list is from 10 Nov and the game's hot set moved | 11.5 % of samples are in functions that run often enough to add | hot list refreshed (+877 functions, none named by a patch or gate, none in the physics families) | yes (lifter choice proven by the block lift's own tests) | small | **cut 2** |
| 4 | The 4,500 hottest functions are not packed by the link order of 10 Nov | instruction cache and TLB, unmeasured | link order refreshed from the samples | yes (link order) | small | **cut 3** |
| 5 | The optimiser stops following the context pointer after 5,000 uses; the biggest hot functions use it 10,000-64,000 times (context loads 2,134 against 328 in one) | unmeasured on the chain | limit raised for the hot pieces (`RX_HOT_CAPTURE`, 100000) | yes (compile only) | tiny | **cut 1** |
| 6 | Graphics module job 0x80083960: readback/invalidate wait, 23 % of the module workers' running samples in a 100 us sleep poll, the main thread's culling sleeps 1.59 ms and 8-job pass 1.06 ms | 2.6 ms of the main thread's waits, but spent waiting for the replay | the renderer's pace, not game code | - | - | closed in `memory-classes.md` (1 Dec); not touched |
| 7 | memcpy in recordings: `EndRecording` flattens, `CallCommands` copies again (2.6 % of main thread samples, 3.6 % of module workers') | about 0.4 ms of the main thread's own 4.7 | pass called recordings by reference | exact by the ownership proof below (reference count, expansion at the submit) | medium | **done behind `HOS_NVN_CALL_REF`** (gc2a), 3050 not measured yet |
| 8 | `spin_until_set` 5.2 % of executor running time, `sleep_away` 23 % of module workers | processor time, not chain time | `HOS_SPIN_US` (existing switch) as an A/B arm | yes | none | arm of the 3050 request |
| 9 | Floating-point helpers `a64_vfpx_*`, slow paths | 4.3 % of executors | - | - | - | 93 % inside Havok: the physics agent's |
| 10 | Host overheads in translated code: `a64_lookup` 0.5 %, `hos_now_ns` 0.4 %, `obj` 1.2 %, `mutex_lock` 0.3 %, vcore waits 0.5 % | about 3 % of executor time together | none worth a switch | - | - | looked at, not worth it (below) |

## What was cut (build gc1a)

1. **`RX_HOT_CAPTURE`** (default 100000, was 5000): `nx2/build.py` replaces clang's capture-tracking limit for the hot pieces.
   Compile time only; the earlier experiment (`docs/research/codegen-experiments.patch`, 1) showed 2,134 -> 328 context loads in the
   biggest hot function and was never kept because the chain then was held by the replay. `RX_HOT_CAPTURE=5000` restores the old build.
2. **Hot list refreshed** (`profile/hot_funcs.txt`: 849 -> 1,726 functions): every translated function that is the innermost one of at
   least two running samples of the executors, module workers, main thread or nav-mesh workers, pooled over four Market samples, outside
   the physics roots and families, and not one a patch, gate or native unit names (32 removed). These are lifted as the hot
   functions are (floating-point runs as blocks, context kept) and compiled at O2 together; the profile has no data for them yet.
3. **Link order refreshed** (`profile/hot_order.txt`, `RX_HOT_ORDER` to point a build at another file): the sampled functions
   hottest first, then the old order.

None of the three changes what the game computes; a lift with a bigger hot list changes the text of the functions added, so the gate
hashes of units whose function is now hot would move: no gated function was added (the filter above); the mkg log of the build says which
gates were installed (see the report).

## Looked at and not worth it

- **Floating-point helpers**: outside Havok they are 0.1 % of the executors' running samples.
- **Indirect call lookups, `hos_now_ns`, nn handle lookups, vcore waits**: together about 3 % of executor processor time, spread, none on
  its own over 1.2 %; `obj` already has an index.
- **More virtual cores**: the guest keys per-core data on `GetCurrentCoreNumber` without locks, so two threads on one core number would
  race (#1929); and vcore waits are 0.5 % of executor time.
- **Write marks**: grouped already (155k shared marks for 689k stores), `RX_MARK_BITMAP` measured neutral on the main PC; the marks are inline
  and the sampler cannot see them; not retried without a way to count their cost on the 3050.
- **The recording copy (row 7)**: a recording called into another is copied because the game retires recordings before the caller is
  submitted; referencing it needs a reference count on the flattened copy and the sweep (`sweep_overwritten_copies`). A candidate for a next step,
  worth about 0.4 ms of the main thread's own work.
- **Preserve-none calling convention, polls without the context**: measured neutral in sprint 5 (the chain was held by the replay then); not
  re-measured here.

## Parallelism: why 3.82 of 6

Read from the 3050's trace and the code: the stage is a chain of nine barriers; a fan-out cannot start before the previous one ended
(the Havok stages, then the actor stage jobs, then the cloth worlds, then the late actor jobs), so the width of each fan-out and its longest
job set the time: 12 jobs of 0x800b3ce0 in parallel, then the player's alone with one other (1.3 ms), four cloth worlds of 1-2 ms, then 16 jobs of
0x83af59c0. The virtual cores are not the limit (six vcores for six executors, and a thread that blocks gives its core up; vcore waits are 0.5 %
of executor time). The jobs are not serialised by a lock the samples show (`mutex_lock` 0.3 %). More parallelism needs the game's own job
graph split (the cloth worlds, the player's job) or a stage overlapped with the next, which changes what the game computes in an order the game did not
write: not attempted.

## State at the end of the first session

- Builds: `gc1a` (the three cuts) and `gc0a` (control: the same tree with the old hot list, old order and `RX_HOT_CAPTURE=5000`), both on this PC, about 20 and 13 minutes. Gate lines of the two mkg logs and of the earlier build rf1f are identical (155 lines, 21 functions not gated in all three): no gate hash moved.
- Run on this PC in the Market (windowed, scripted, `Market_Child` map line): both builds play, 95 fps, no crash. A picture comparison could not be made: headless shots of this scene depend on timing, so frames of two runs differ whatever the build; the exactness rests on the cuts being compile-time and lifter-choice only (the block lift is the one already proven for the hot functions).
- Tests (`run_all`): only the known failures plus `tests/test_wb_stamp.py` (a `vk_api.h` / `rx_backend.c` member check in files this branch does not touch).
- Request 01 sent to the 3050 session (A/B gc0a against gc1a, `HOS_SPIN_US=0` third arm, traced rounds); result not read yet.
- Next step: read `C:\OOT\pc3050s-out\gamecpu\01\RESULT.txt`; if gc1a is not slower, keep the cuts; then the recording copy (row 7) or a profile refresh for the new hot functions (RX_PGO=gen build, Market + Field runs, merge).

# Second session (GAMECPU2, 2 December 2026)

## What the executors' samples say about the translated code itself

All figures from the same Market sample (rf1f build, 4,277 rounds), non-physics translated code only: the innermost frame of a running
sample of an executor, module worker or the main thread is in a translated function (8,694 samples of 51,324), and the instruction it
sits on is read in that build's disassembly (the instruction before the sampled address: a sample lands after the one that stalled).
Scripts (scratch): `ipclass.py`, `perjob.py`, `top.py`.

| class of the instruction | share of the samples |
|---|---|
| loads from guest memory (movq / movl / movzbl through the guest base) | **46.4 %** |
| other integer work, prologue pushes | 11.6 % |
| floating-point / vector work | 8.5 % |
| loads of the guest registers from the context (after calls, at entries) | 8.4 % |
| compares and tests | 7.3 % |
| stores to guest memory | 6.2 % |
| stores of guest registers to the context | 3.7 % |
| flag stores (`sete` into the context) | 2.3 % |
| write marks (the store of 1 to a64_dirty, and the shift before it) | 2.7 % |
| calls, jumps, conditional branches, vzeroupper, cmov | about 3 % |

The translated code of the game's CPU frame is **bound by loads from guest memory**: half of the samples wait on a load (the pointer chains of
actors, the job descriptions, the cloth and skeleton data), where everything our lifter adds around them (context stores 3.7 %, flag stores 2.3 %,
context loads 8.4 %, write marks 2.7 %) is 17 % of the samples at the very most, and not a part of it can be removed without a change of
meaning. A perfect elimination of the whole 17 % would be 5 % faster translated code at best: 0.3 ms of the 7.86 ms wait.
(The guest heap is in 4 KiB pages: the data-TLB reach is the obvious second suspect; large pages need the "Lock pages in memory" right, the
owner's decision. Third session: `HOS_GUEST_LARGE`, section "Large pages for the guest window" below; the old `HOS_LARGE_PAGES` of `memory-boundary.md` asks for the whole 512 GB window at once and cannot work any more.)

### The four jobs, from their samples (share of the job's running samples)

- **0x800b73d0** (13.8 % of executor running time; the last stage's job): a flat list of the game's own objects' update functions
  (0x814f9460 7.3 %, 0x802b9900 5.3 %, 0x814f0620 5.2 %, 0x814efe40 3.6 %, 0x80195aa0 3.0 %...), under a function 0x82c3d740 (96 %) and the
  group runner 0x80df2680 (53 %). No function over 7.3 %.
- **0x800b3ce0** (10.0 %; the actors' job, the player's is one instance): 29.4 % in 0x801d99a0 (the player's body update, with its 36 % inclusive),
  5.7 % in 0x801d7ac0, then a tail under 3.5 % each.
- **0x83af59c0** (6.5 %): 32 % of it is the native math of the physics branch (`model_sphere` 19.0 %, `affine_box` 12.9 %), 27.5 % the native
  dispatcher's loop, 11.9 % in 0x80ba37a0: not ours to cut.
- **0x800aff80** (5.4 %): 14.9 % in the function itself (a 2,228-line function), 6.9 % 0x800cdbe0, 5.7 % 0x800d43d0, 5.3 % 0x800bf7d0, 3.4 % `obj`
  (handle lookups), the rest under 3 %.

### Patterns the lifter could remove, counted in the hot pieces (52 of the hottest functions, 969,000 instructions, build gc1a)

| pattern | share of the instructions | share of the samples | verdict |
|---|---|---|---|
| guest registers stored to the context where the next instruction overwrites them or the ABI says they are dead (x9-x15, flags at a return) | 3.2 % (+ 0.4 % flags) | 3.7 % + 2.3 % | the removal rests on the Arm ABI (caller-saved temporaries are dead at a return), not on a proof: a hand-written helper could return a value in x9; the lifter's own LOCAL_VREGS already trusts it for v16-v31, but the hot functions are lifted with the context text on purpose (the block lift and the profile's shapes). Not done |
| write marks of stores through SP that the kit's rule misses (the pair stores of vector registers: `stp s/d/q` with an SP base, 2,597 sites of 22,000 marked sites in the hot pieces) | 0.8 % all marks | 2.7 % all marks, a tenth of them these | exact (SP is the stack, which the GPU never reads) but about 0.3 % of the time, and it changes the text of every function that has such a store, which moves their gate hashes. Not worth it |
| `vzeroupper` before every call | 0.7 % | 0.0 % | none seen in the samples |
| indirect call lookups (`a64_lookup`) | 2 % of the instructions are calls | 0.3 % | a lookup is a hash probe and a compare; not worth a change |
| the guest base added to every address, 64-bit operations in pieces, switch tables as lookups, tail calls as calls | read in the disassembly of the first job and the samples of the 52 functions: the guest base is folded into the addressing mode (`(%rdi,%rax)`), no sample sits on a piecewise operation or a lookup | - | nothing to remove that the samples show |

No lifter change was made: the table above is the reason, and the gate hashes did not move (the lift of this session is the lift of gc1a).

## The fresh profile (build gc2gen, runs, merge, build gc2a)

- `gc2gen`: `RX_PGO=gen` build of the lift of gc1a (hot list of 1,726 functions; 809 s, the lift 494 s). The gate lines of its mkg log are the 155 of gc1a
  and rf1f: no gate hash moved.
- Four scripted runs on slot leases, keyboard-deaf, each with its save and its map line confirmed: Market (`market-mid`, `market-spin`, Market_Child, 31 fps
  instrumented), Hyrule Field (`hyrule-field`, `hyrule-walk`, HyruleField_Child, 39 fps), Kokiri (`kokiri-village`, `kokiri-idle`, KokiriForest_Child, 51 fps),
  Kakariko (`kakariko-village`, `castle-move`, KakarikoVillage_Child, 42 fps). Counters reset 15 s after play began, written 150 s later (`HOS_PGO`).
- Merged with `llvm-profdata merge -weighted-input` Market 5, Field 4, Kokiri 3, Kakariko 3 (about as many frames each) and the old
  `hookshot_pieces.prof` at 1 (3 of its functions, `f_804f5030` and `f_804e48c0` among them, have another control flow now: their old counters are dropped, the new
  ones kept). Result `profile/hookshot_pieces_gc2.prof`: 4,635 functions (the old: 2,673); the old file is kept and stays the default: a build takes the new one
  with `mkg -Pgo <file>` (`RX_PGO=<file>`).
- gc2a: the same tree as gc1a with that profile.

## The recording copy (HOS_NVN_CALL_REF)

Where the bytes go today: a recording (the records between `BeginRecording` and `EndRecording`) is written into the command buffer's own segment;
`EndRecording` makes a flat copy of it (`flatten`, a prefix and the records; the prefix is 64 bytes now, it was 32) and hands its address to the game as the handle. A
`CallCommands` / `CopyCommands` of a handle copies that copy's records (all but its BEGIN and END) into the caller's segment (`inline_recording`), so the caller's
`EndRecording` copies them again into the caller's own flat copy, and a caller called from a third recording copies them a third time. The
submit (`QueueSubmitCommands`) resolves the deferred binds in the submitted copy in place and gives the handle to the replay, which reads the copy.
Sample of the Market: the memcpy under `CallCommands` is 77 samples of the main thread's 4,277 rounds and 174 of the module workers', under
`EndRecording` 99 and 261: with the rest of the main thread's own work this is the 0.4 ms of the 4.7 ms.

### Who can read or free a flat copy, and until when (the proof the switch rests on)

1. A copy is created only by `EndRecording` (and, with the switch, by the expansion at a submit, below). Its address is the handle; the set of live
   handles (`live_handles`) holds it from `EndRecording` until `release_copies` or the sweep let it go.
2. A copy is let go (`release_copies`: the game added the control memory it was recorded in again; `sweep_overwritten_copies`: the game reused that memory)
   by moving it to the dead list with `after` = the number of submits pushed or held at that time; `free_dead_copies` frees it once the replay has passed `after`.
   Before that point its memory is valid and unchanged for every reader: the replay (which reads copies named by a submit made before the release), the
   callers' `inline_recording` (which runs after `check_handle` found it live), the submit's `resolve_deferred`.
3. The only writer of a flat copy after its creation is `resolve_deferred` (the deferred binds' handle arrays and the UBO check records), at the submit of the
   copy itself. A copy the game only calls is never written; one it also submits has its deferred bind records rewritten at that submit, and those are the
   records the caller's own submit resolves again in its expansion (the old inline copy had them rewritten the same way by the caller's submit).
4. A recording called by reference is read at two moments: the caller's `EndRecording` (it is not read: the 32-byte record is copied, the called records are
   not) and each submit of the caller (the expansion). Between them the called copy can be retired by the game (the console's own rule: a recording may
   be retired before the recording that calls it is submitted; this is why the old code copied at the call).
   The reference count makes that safe: the caller's copy holds one reference per called copy (a table of handles at the end of its allocation); the called
   copy is not freed while its count is not zero, even when it was let go and `after` has passed; it waits in the dead list, outside the scan's first-`after`
   bookkeeping, and the free of the last caller copy that names it (`copy_refs_drop`, in the same pass, repeated until nothing more is freed) releases it.
   A recording begun again or finalised before its End drops the references it took (`refs_abandon`).
5. The expansion allocates its own flat copy (prefix with the bytes and class, the records of the caller with every reference replaced by the called copy's
   records, recursively), puts it on the dead list with `after` = pushed + held + 2 (the submit's own job and one more), and gives its address to the replay in
   place of the caller's handle (also for held submits, whose handle array holds it). Nobody else knows that copy: it is never in the live set.
6. What the replay sees is byte for byte what the old inline copies made (same records, same order, BEGIN, the caller's records with each called
   recording's records between its BEGIN and END, END), except that the called records are read at the submit instead of at the call. The only records
   that can differ between those two moments are the deferred binds, which the submit resolves again anyway (3).
7. The game's accounting (GetCommandMemoryUsed and the control memory used) is the same: the caller adds `pre->inl` of the called copy (its counted bytes,
   with its own references' counted bytes) where the old code added `n - extra`; the 32-byte reference is uncounted (as the draw capture's call marker is).
   `inl` = counted own bytes + the references' `inl`, which for a copy without references is `bytes - 16 - extra`, the old figure.

Held out of the switch (the copies carry records the reference would hide): `RX_VK_DRAW_CAPTURE_LISTS` (its markers sit before the copied records) and
`HL_UBO_CHECK`: with either on, `HOS_NVN_CALL_REF` does nothing.

### What is checked, and what that shows

- `tests/test_nvn_copy_lock.py` (new part): the copy tables' own functions, `flatten`, `expand_into` and `copy_refs_drop` cut out of the source and compiled with
  stubs: three nested recordings (a callee called twice, a caller of callers) made both ways; the expansion is the old stream byte for byte, `xlen` and the
  accounting equal the old figures; a callee kept by a reference outlives the replay's passing and goes with its last caller in the same pass.
- `HOS_NVN_CALL_REF_CHECK=1`: every copy carries a hash of its expanded records computed from its pieces' hashes (own records byte by byte, each
  reference by the called copy's hash and length), and each expansion at a submit is hashed byte by byte and compared. Market on this PC (`market-mid`,
  `market-spin`, `Market_Child` confirmed, gc2a, 80 s): 14,000 expansions made at the submit, 0 differ, no violation line, no crash.

## Request 01 (gc0a against gc1a), read from runs.txt of the 3050 on 2 Dec (RESULT.txt not written yet when this was read)

Market, 4 interleaved rounds, fps: gc0a 50.64 / 50.56 / 50.76 / 50.38, gc1a 51.62 / 51.89 / 51.38 / 51.02: gc1a is above gc0a in every pair (+0.9 on average). Field, 3
rounds: gc0a 42.8 (a cold first run) / 57.4 / 56.1, gc1a 57.8 / 57.7 / 56.1: equal. `HOS_SPIN_US=0` on gc1a, 3 Market rounds: 52.5 / 49.8 / 52.4 against 51.6 / 51.9 / 51.4 for
gc1a itself: inside the noise. gc1a is not slower, the three cuts stay. (The 3050 shows about 51 fps in the Market under this protocol, not the 58 of the earlier records.)

## State at the end of the second session

- Built: `gc2gen` (instrumented, 809 s), `gc2a` (profile `hookshot_pieces_gc2.prof` + the switch, 271 s, hot code only). Gate lines of gc2gen = gc1a = rf1f (155): no gate hash moved.
- Profile file not committed yet (23 MB, beside the old one in `profile/`): to commit if the 3050 finds gc2a not slower than gc1a.
- Run here with gc2a, Market and Field: `HOS_NVN_CALL_REF=1 HOS_NVN_CALL_REF_CHECK=1` 14,000 expansions each, 0 differ; Market fps off/on 105.9/107.0 and 102.8/90.4 (this PC shares its load: no conclusion).
- Request 02 (`E:\OOT\scratch-gamecpu
equests.md`, gc2a already copied to `C:\OOT\pc3050s-kitin\gc2a`) was NOT sent: the 3050 session was not reachable by name from this session.
- Next step: send request 02; if gc2a >= gc1a commit the profile and make it the default of `mkg`/builds; if the switch is not slower, default it on after a Field and a Kokiri check round.


# Third session (GAMECPU3, 2 Dec): large pages for the guest window, and the spin wait

The branch was merged with `origin/main` (render and physics branches; the generated switch documents were regenerated, not merged by hand). Build `gc3a` (the lease wait and the build
took 1,002 s; the lift was not redone by this session: no lifter change, so no gate hash can have moved by anything done here).

## Large pages for the guest window (`HOS_GUEST_LARGE`, off by default)

### How the window is reserved and committed today (read in `engine/host`)

- `reserve_guest` (`hos_main.c`): one reservation of 512 GB (`HOS_GUEST_SPACE`, `MEM_RESERVE`, `PAGE_NOACCESS`) at the fixed host address `A64_HOST_BASE` (16 TB); the default build
  tracks guest stores in software (`A64_WRITE_TRACK`), so the window is not write-watched by Windows. `HOS_GUEST_PAGES=1` (off) instead puts the heap and the address regions over a
  placeholder so that 64 KB granules can be dropped (`hos_guestpages.c`); it needs `HL_MEM_DROP` (off) to drop anything.
- Committed: the system region (`0x01000000`-`0x07000000`, 96 MB) whole at start (`hos_mem_init`, `hos_commit`); the image (`hos_image_base`..`hos_image_end`, 96 MB) at its load; the heap
  (`0x1000000000`, 6,894 MB) and the address regions only where first touched, 64 KB at a time (`HOS_LAZY_COMMIT`, on: `commit_on_touch`, `mkw_glue.c`); and `hos_commit` for what a system
  call is given (a file read, `MapPhysicalMemory`, `AllocateMemoryPages`).
- What reprotects, decommits or discards guest pages, and whether it is on by default. **On**: the cold-page passes of `hl_mem.c` (`HL_MEM_COLD`: `VirtualUnlock` of pages unseen for 10 s,
  pools of flags 24 and 64 and the heaps); the zero-page decommit of pools without CPU access (`hos_memsplit.c` `discard_main`, `HOS_NOACCESS_RAM`); the freed-page discard (`hos_mem.c`
  `discard_pages`, `DiscardVirtualMemory`) and the decommit of `FreeMemoryPages` / `UnmapPhysicalMemory` (the game's own frees); the write-back guard (`vk_memory.cpp` `wbl_guard_arm`,
  `VirtualProtect` `PAGE_NOACCESS` of pages put off, with the lazy write-back). **Off**: `HOS_COLD_WATCH` (1 MB regions read-only), `HL_MEM_DROP` / `HOS_GUEST_PAGES` (granules given
  back), `HL_REGION_KEEP`, `HOS_POOL_TRAP`, `HOS_HEAP_SPLIT_COLD`.
- The Vulkan back end imports guest pages as host-pointer memory: it commits the range first (`vk_memory.cpp`: a `MEM_COMMIT` of the whole range, else a loop over the `MEM_RESERVE` pieces
  only) and the driver then locks them. That a driver accepts a host-pointer import of memory that is already locked and non-pageable is *(inference: not run, see below)*.

### What large pages can and cannot do

Windows large pages (`MEM_LARGE_PAGES`, 2 MB here) are allocated and committed in one call on free address space (not inside an existing reservation), are physical memory at once (commit
charge and RAM, locked, never trimmed), need 2 MB-aligned addresses and sizes, cannot be decommitted, discarded or reprotected in part, and need the account right "Lock pages in memory"
(`SeLockMemoryPrivilege`), enabled in the process token. So the large parts are allocated first and the rest of the window is reserved around them in pieces (a commit, a decommit or a
protect that crosses a piece is refused by Windows); every mechanism above must leave them alone.

What carries the game's loads: the image (the game's globals, singletons, read-only data), the system region (stacks, thread-local blocks) and the heap, whose objects (actors, job
descriptions, skeleton and cloth data) the jobs read. The pools (NVN memory pools) are the GPU's data, written once by the decoder and read by the GPU: not what the translated code loads.
The heap is a mix. The Market at 140 s (`HOS_MEM_SPLIT=140 HOS_MEM_SPLIT_MAP=1`, the map is new in this session; main PC, gc3a, scripted, `market-mid`, `Market_Child` confirmed):
**4,959 MB of the game in RAM, 2,104 MB of it outside pools; of the heap's 2,623 MB resident, 1,789 MB inside pools.** Resident heap pages outside pools, cumulative from the bottom of the
heap: 0 MB in the first 128 MB, 149 MB by +1 GB, 371 MB by +1.5 GB, 608 MB by +2 GB, 749 MB by +2.4 GB, 833 MB by +6.3 GB. The game's own objects are spread over the first 2.4 GB,
interleaved with pools (in about half of the 2 MB chunks of that range there is a pool page), and 90 % of them are below +2.4 GB. So the first 1 GB of the heap holds a fifth of them
(1 GB: 149 MB), 2 GB three fifths to four fifths (608-712 MB). Most of what a large heap part pins is cold or pool memory (94 % of the heap outside pools was not touched in 20 s,
`memory-boundary.md` section 10): the objects the jobs read each frame are a small part of those 833 MB, scattered, which is what makes a 4 KB-page TLB miss.

### The option

`HOS_GUEST_LARGE=1` (off by default; `hos_guestlarge.c`). Parts (`HOS_GUEST_LARGE_PARTS`, default `sys,image,heap`): the system region (96 MB), the image (96 MB) and the first
`HOS_GUEST_LARGE_MB` (default 1024) of the heap. Without the right, or on any failure (no 2 MB frames: error 1450; a part that does not fit; a piece of the window refused) whatever was
done is given back, **one line** says why, and the window is reserved exactly as without the option. `HOS_GUEST_PAGES=1`, `HOS_COLD_WATCH` and `HOS_POOL_TRAP` refuse it with a line (they
reprotect or split by 4 KB pages). With the option off, nothing of it runs: every added test is one load of a zero.
What steps aside for a range that takes in a large part (`hos_gl_overlap`): commits go piece by piece around it (`hos_gl_commit`, from `hos_commit` and the retry of a commit at the limit); the
freed-page discard returns; a freed range is zeroed (`memset`) instead of decommitted (`FreeMemoryPages`, `UnmapPhysicalMemory`, `HL_REGION_KEEP`); `HL_MEM_COLD` does not look at it; the
no-access zero-page thread skips pools that overlap it; the write-back guard does not protect pages of it (as if `VirtualProtect` had refused: those pages are not guarded). Costs: the parts are
resident from the start (192 MB + `HOS_GUEST_LARGE_MB`, locked, in the commit charge), and the cold-page and zero-page savings do not apply to them.
**Not proven, for lack of the right to try: that the driver accepts a host-pointer import of large-page memory** (if it refuses, the back end logs an import failure), and the success path
itself (large pages actually allocated).

### What was proven here (gc3a, main PC; `whoami /priv` lists no `SeLockMemoryPrivilege`; nothing was granted, no policy edited)

- Option **on, right absent**: the log says `mem: HOS_GUEST_LARGE: this account does not hold SeLockMemoryPrivilege ("Lock pages in memory", error 1300): normal pages, as without the option`;
  Market (`market-mid`, `market-spin`, `Market_Child` confirmed) ran 68.5 fps against 67.3 with the option off, 2,338 against 2,281 draws, submit 8.93 against 8.89 ms (this PC shares its
  load: no conclusion on speed, none wanted): the game runs as without the option. `HOS_SPIN_AUTO=1` was on in that run too.

### Check and A/B to run once the owner has granted the right

The right is granted in Local Security Policy > Local Policies > User Rights Assignment > "Lock pages in memory" (add the account), then **log off and on again** (a restart is the sure way: the
token is read at logon). Then, from Git Bash in the machine repository (`E:\OOT\HeyListen`): `bash tools/bench/guest_large_check.sh gc3a` (whoami /priv, then one Market run with the option and 140 s
of play; PASS needs the line `HOS_GUEST_LARGE: on`, play, no commit failure, no access violation; otherwise the log line says why, for instance error 1450 when RAM is too fragmented: restart and
try early). If it passes, the A/B on this PC, then on the 3050 (the right must be granted there too):

1. `bash tools/bench/guest_large_ab.sh gc3a g3 market-mid market-spin 4 - "HOS_GUEST_LARGE=1"`, then the same with `hyrule-field hyrule-walk` (env `GL_RUN=190` while a build is new:
   warm-up). Arms interleaved, each run traced (`HOS_JOBTRACE` at 95 s, 3 s) with the main thread's lines printed; read its three waits (lr `0x80706d40`, `0x802ead44`, `0x80070d5c`) per
   frame, off and on. Variants: `HOS_GUEST_LARGE_PARTS=sys,image` (no heap), `HOS_GUEST_LARGE_MB=2048`, `4096` (RAM-heavy).
2. One all-thread sample per arm (`samp.sh`: `HOS_SAMPLE_ALL`, 20 s in play, same scene and save), read with `ipclass.py` (scratch): the gain should show as a smaller share of samples on loads
   from guest memory (46.4 % today), not as fps on a noisy PC. With 2 MB pages the 1,536-entry second-level TLB of this CPU family covers 3 GB instead of 6 MB.
3. Pictures of the same scene off and on (`shot.sh`), and `HL_DISPATCH_CHECK=1 HL_JOBGROUP_CHECK=1` once: nothing of the game's results can depend on the page size.

## The spin wait (`HOS_SPIN_US`)

### What it does (`nn_os_sync.c` `spin_until_set` / `spin_until_free`, `hos_svc.c` `spin_for_release`)

Before a thread blocks on an nn::os object it looks for up to `HOS_SPIN_US` (default 20 us) at the word it waits for: 16 `_mm_pause` between looks at the clock. Callers: an event wait (and
try-wait), a semaphore acquire, a queue receive with a timeout, a mutex lock (`spin_until_free`: the owner field) and the kernel's mutex hand-over (`svcArbitrateLock`: the mutex word).
Adaptive per object (`spin_misses`: after 4 spins that ended with no change, one wait in 32 spins; per mutex slot in the kernel path). The spinner keeps its virtual core (a guest thread gives
it up only when it blocks, `hos_vcore_away`) and a logical processor for the whole spin. The job dispatcher's polling lane is not one of these (it sleeps ~100 us in a yield loop, `game-waits.md`).
Weight on record: `spin_until_set` is 5.2 % of the executors' running samples (the sample of 1 Dec). Earlier A/Bs: 66.4 fps default against 64.4 for `=0` on the main PC (castle-move, 2-3 runs), 73.8 /
72.9 against 71.9-73.7 (perf-audit, inside the spread), 3050 request 01: 52.5 / 49.8 / 52.4 against 51.6 / 51.9 / 51.4; the lead of 2 Dec on the 3050: 57.2 against 56.4 fps with the GPU time
12.4 -> 10.3 ms, one series.

### Why not spinning could shorten the frame on a 6-core CPU

The 3050's i5-10400F has 6 cores and 12 logical processors, one core kept for the replay (`hos_reserved_cpus`): 5 physical cores for the game's threads. At the frame's fan-outs six executors,
the main thread, module workers, the presenting thread and the renderer's order thread are busy together: more busy threads than physical cores, so a spinner sits on the sibling of a thread that
works and takes issue slots and cache ports from it (`_mm_pause` waits ~140 cycles on this core family but the loop still runs); it also keeps one of the six virtual cores (a runnable guest thread
waits for it) and delays the driver's and the renderer's threads that want the same logical processors. On a CPU with a free physical core per busy thread the same spin lands on an idle sibling and
costs nothing, which would be why the earlier A/Bs on the main PC show nothing. This is a reading, not a measurement: the job trace's `spin` and `vcore` columns (`jobtrace.py`) give the time
spun per thread and the waits for a core.

### The rule, behind a switch (`HOS_SPIN_AUTO=<n>`, off by default; `hos_spin_default_us`, `hos_thread.c`)

When `HOS_SPIN_US` is not set the default spin is 20 us as before. With `HOS_SPIN_AUTO=1` (n = 8) or `=<n>` it is **0 when the PC has fewer than n physical cores for the game** (the PC's physical cores
less the one kept for the replay), else 20 us. n = 8 stands for the game's busy threads that must each have a physical core: the six guest cores, the presenting thread, the order thread. One line in
the log (`threads: HOS_SPIN_AUTO=...: N physical cores for the game, 8 wanted for spinning: waits spin X us`). Seen in the game on this PC (8 cores, one reserved: 7 for the game): 0 us, so the rule
would turn the spin off here too. The 3050 (5 cores for the game) gets 0 us. The default stays 20 us until the 3050 says so: request 03 (`E:\OOT\scratch-gamecpu\requests\03.md`) measures 20 / 0 / 5 / 10 us,
Market and Field, 4 rounds, traced. Adopt the rule as a default if 0 is not worse than 20 in every round pair there and not worse on this PC; if an intermediate value beats both, change the rule's
value instead of 0.


# Fourth session (JOBS1, 2 December 2026): the player's actor job starts late, and a rule that starts it first

## What was measured (job-marked trace, Market, this PC; build ch1b, 336 frames; then jb1a)

- **0x800b3ce0 is a cluster of about 26 jobs a frame** (55 job objects over the window); one object, the same every frame, is the long one (847 us mean here against 140-160 us for the next two): the player's.
  In all 336 frames it **starts at +178 us (median; p10 146, p90 224) after the first of its cluster, with 15 other instances started before it** (p10 12, p90 18), runs 834 us, and ends the cluster. A cluster spans 1,121 us. Started first it would end about 180 us earlier: on the 3050 (job lengths there about 2.2 times these) that is the 0.36-0.4 ms already recorded in `chain-gpu-3050.md`. This is a measurement of the order, not of the frame.
- The cloth worlds (0x80166100) show the same shape: 41 objects, the three longest 700 / 499 / 456 us, the first of them started at +160 us behind 7 others.
- **The wake-ups of the module workers' job 0x83b001c0** (measured here and on the 3050): 1,640 of its 2,014 ms in the window are event waits at the caller address 0x8007fe40 (not an event), each ended by a BaseProcExecutor after it finished a job; the job costs nothing itself.
- Where the player's job spends its samples (the Market sample of 1 Dec, all instances of 0x800b3ce0): 0x801d99a0 29.4 % self, 36.1 % inclusive (44.4 % with its caller 0x801d7ac0). Its samples are spread flat over a 1 MB lifted function (315 samples over 480 two-KB buckets, no bucket over 7 %): it is an interpreter of animation nodes, one path per call, not a loop. A native rewrite would be the whole of a 14,000-instruction function for a function bound by loads of the game's data: **not done, not worth it** against moving the job's start.

## The change (`HL_JOB_LPT`, off by default)

`HL_JOB_LPT` is now a bit field (the dispatcher's own clock keeps a running length for each job object, `JobLen.h`): bit 0 pushes the dependents a finished job readies longest first (the earlier lever, ch1c); **bit 1 pushes a job whose last runs took at least `HL_JOB_LPT_US` (250) us into its level's A ring**, which every executor looks at before the B ring, when it has one runner and may run on any executor (the take from an A ring skips the lane test, so tied jobs are never promoted). The game's rule is kept: a job is pushed only when ready; only which ready job an idle executor takes first changes. `HOS_JOBTRACE` now carries a mark (kind 40) for each job the native dispatcher makes ready, and the dispatcher's report line has `promoted`.

Result in build jb1a (Market, `market-mid`, `market-spin`, `Market_Child` confirmed, runs 2-3 of 4 per arm, 3-second traces): with `HL_JOB_LPT=3` the player's job starts at **+0 us, first of its cluster** in 170, 132 (and 15) frames, against +311 / +364 / +332 us and 14th in the control runs. The stage wait (lr 0x80706d40, ms a frame): control 6.97 / 7.95 / 9.54, `=3` 5.28 / 8.02: **inside this PC's noise** (it ran with other games and a build; fps of the arms 51 / 67 / 66 / 91 / 43: the load moved more than the arms), so the effect on the wait is **not proven here**; the change of the order is. Round 1 of each arm is a cold run, and run B4 never reached play (36 draws), both left out.

Not run: the whole Windows suite after this change (the native dispatch test, `engine/native/tests/dispatch_test.cpp`, was not built here), the four-scene replay check (nothing in this change touches what a job computes; the check that matters is the dispatcher's own `HL_DISPATCH_CHECK`, not run), the Field.
Request for the 3050: `E:\OOT\scratch-jobs\requests\01.md`.

# Fifth session (JOBS2, 3 December 2026): what holds the phases after the player's, and what the barriers cost

Tools: `tools/bench/jobphase.py <trace>` (hand-over stretches, the executors' wake-ups, a phase's span / work / executors busy / ready-to-start, the player's job and the job it waits for). Build jb2a (merge of origin/main 7a6871172 into this branch; the generated switch documents were taken from our side and regenerated). Market (`market-mid`, `market-spin`, `Market_Child` confirmed), this PC, 3-second job traces at 95 s, round 2 of each arm (round 1 is a cold run); the earlier traces of jb1a (`E:\OOT\scratch-jobs\jt-gl-j2-*`) are used where said.

## 1. The player's job and its cloth child (measured)

The job the player's actor job (0x800b3ce0, the longest object) waits for at the event wait of the cloth start (lr 0x80169ee0) is **job function 0x8007f6c0, an object run by 4 to 5 executors at once**; 0x8016b320 is the cloth step the runners execute (the earlier documents name the step, not the job function). Control runs (jb1a 134 runs; jb2a 256 runs, in brackets), medians:

| | us |
|---|---:|
| the player's job, start to end | 988 (776) |
| its cloth job's first runner starts after the player's start | 465 (421) |
| runners (the job's instances) | 4 (5) |
| longest runner / second longest / all together | 393 / 212 / 919 (277 / 161 / 751) |
| the player works after the start, then waits | 160, 247 (110, 168) |
| then works to its end | 105 (66) |

What it shows: **the cloth job does not start late.** All its runners begin within about 10 us of each other, the longest runner starts first or within a few us of it (3 us after the first, median), and the player spends 420-465 us of its own work before the job exists. The wait is, to within the runners' start spread, the longest runner (277-393 us, about 1.7 times the second) minus the 110-160 us the player works meanwhile: 168-247 us a frame. The push of this job is made by the translated code (the push of the job group inside the player's job), which writes no mark, so the exact push time is **not measured**; the start of five executors within 10 us says the push-to-start delay is small (inferred).
So no scheduling rule shortens it: an earlier start would need the player to reach the cloth start earlier (its first 420-465 us are the animation it computes first: inferred from the earlier sample), and the long runner is one world's operators in sequence (inferred, `critical-jobs.md`). Only a faster long runner (a native cloth step: the physics branch) or a different split of the world's work helps. Nothing implemented for this step.

## 2. The phases after it

- **0x80166100 (cloth worlds).** HL_JOB_LPT bit 1 covers it: the three longest objects start at +0 / +6 / +10 us (jb1a, `=3`) against +285 / +208 / +32 us in the control (median, 170 and 144 phases). That the phase ends earlier is **not proven**: the span of the phase per frame is 709-755 us (`=3`) against 802-825 us (control) and 859-868 us (`HL_JOB_HOT` alone) in jb2a, but one arm of two runs each, with the phases cut differently when the long job starts first. What else holds it: after the long worlds (700 / 584 / 529 us of work in the control) the phase has a tail of short dependents (the last-ending object of a phase has 222 us of work and starts at +821 us in the `=3` run).
- **0x8004fe90 (twice a frame, 42-44 pieces).** Measured with the new marks (hooked jobs are now marked when pushed): **a piece starts 3 us after it is made ready (median; p90 17 us)**. The phase spans 664 us for 1,295 us of work, the longest piece 272 us, 0.32 of the six executors busy: so it is not bound by the number of executors, nor by a slow wake-up, nor (as far as the marks show) by a producer: it is bound by the order of its pieces, a dependency chain of pieces 100-270 us long whose length I did not extract (inferred from the idle executors and the immediate starts).
- **0x800aff80 (the 84-job run).** 62,600 marked starts in 3 s; median ready-to-start 27 us, but 30 % wait over 300 us. At the ready time of those, the other executors are in a job (4 of 5 on average), 0.23 per job in the dispatcher's event wait and 0.20 in a queue wait: they wait behind other work, not behind a sleeping executor (measured). What orders them is the A / B rings' first-ready-first order; HL_JOB_LPT does not touch them (one-runner jobs of 30 us). A rule for them would need a length for each, which is in JobLen already; not tried.

## 3. Wake-up latency at the barriers (measured), and the switch `HL_JOB_HOT`

On the control trace: the stretches in which no executor ran a job, 3 to 400 us, total 40 ms of 3 s (1.34 % of the window; 20 a frame, median 5 us, p90 8-9 us, 0.127 ms a frame); the largest pair 0x806a4570 to 0x83ad04e0 (31 us median, 0.04 ms a frame). Longer stretches (the main thread's own work) are 1.26-1.49 s of the 3 s. **The hand-over between phases costs about 0.13 ms a frame here, not tens of us per barrier**; the executors that sleep return within 0.1-7 us of the signal (median). Executors do sleep a lot: 272 blocked event waits a frame.
`HL_JOB_HOT=<us>` (off by default, at most 1000): an executor that finds nothing to take looks at the rings that long (a `_mm_pause` loop, bounded, from its first empty look, again after each sleep) before it sleeps on its wake event; the polling lane is untouched. It changes only when an executor sleeps, not which job runs: the order of jobs is the same rule. Effect in the trace (Market, jb2a, 30 us): blocked event waits **272 a frame (control) to 62-66**, hand-over 0.117-0.123 ms a frame against 0.127-0.149 (control, `HL_JOB_LPT=3`), main thread's stage wait 4.17 (`=3` + HOT), 4.44 (HOT) against 4.23 and 4.26 ms a frame: **inside this PC's noise (305-318 frames in 3 s).** So here it does what it says and gains nothing visible; on the 3050 (5 physical cores for the game) the same spinning may cost, see "the spin wait": request `E:\OOT\scratch-jobs\requests\02.md` decides.

## What was not done

The Windows suite ran after the change (see the commit). Not run: the dispatcher's `HL_DISPATCH_CHECK`, the four-scene replay check (neither switch changes what a job computes: HOT only delays a sleep, the new mark is a trace record), the Field on this PC.
Next step: (1) the 3050's reading of request 02 (HOT, LPT, the hand-over on its traces); (2) for 0x8004fe90, extract the dependency chain (job objects readied by the end of which job) from the marks, now that hooked pushes are marked, and see whether its long pieces wait for a predecessor that could be started sooner; (3) for 0x800aff80, a length rule for its queue; (4) a faster cloth long runner belongs to the physics branch.


# Sixth session (JOBS3, 2 December 2026): what the cloth step is made of, and the first cut

Order: make the long cloth runners cheaper (the player's cloth job 0x8007f6c0 runs the cloth step 0x8016b320; the other worlds run under 0x80166100). Builds: jb3a (the tip plus timing gates and per-kind counters of 0x81b8c000), jb3b (jb3a plus change 1 below), jb3c (jb3b with the cloth timers' hashes fixed), jb3d (jb3c plus change 2). Market (`market-mid`, `market-spin`, `Market_Child` confirmed in every run), this PC (noisy: other games and builds ran beside), runs of 100 s.

## 1. The cloth step, mapped

One call of the player's job root 0x8016b320 steps about **3.3 cloth worlds** (Link's cloth: the world step 0x8016b620 runs 3.28 times a call; the other worlds' job 0x80166100 runs it 1.8 times a call). A world step is the simulate operator driver 0x81b47080, which runs the world's operators in order: the constraint solve 0x81b56de0 (it calls the constraint sets, then collide and solve), the integrate operator 0x81c66a60, skinning 0x81db9a40 and a few small ones.

**HL_MATH_TIME=1 now also times the cloth step's functions** (`cl_timer` in `engine/host/hl_math.c`: gates that call the translated function and count its ticks, inclusive of its callees, by the root that runs it; report lines `hl math time: cloth <root>: <function>: ...`; the gates are on only with HL_MATH_TIME=1 and add two time-stamp reads a call). Build jb3c, Market, one run (`E:\OOT\scratch-jobs\cltable.py` prints the table). Per root call (ticks of this PC's counter, timers included; shares are of the root's inclusive time, so rows nest):

| function (what it is) | calls per root call, player's root | ticks a call | share, player's root | share, other worlds' root |
|---|---:|---:|---:|---:|
| 0x8016b320, the player's cloth job step | 1 | 723,525 | 100 % | |
| world step 0x8016b620 | 3.29 | 216,498 | 98.3 % | 90.5 % |
| simulate operator driver 0x81b47080 | 3.28 | 173,040 | 78.6 % | 77.2 % |
| solve 0x81b56de0 (constraint sets and collide) | 3.28 | 97,895 | 44.4 % | 46.7 % |
| collide and solve 0x81b58720 (its 0x81b57a80 "iterate collidables" 27.3 %, its outer part 0x81b574bc 9.6 %) | 3.28 | 61,671 | 28.0 % | 21.1 % |
| integrate operator 0x81c66a60 | 3.28 | 45,284 | 20.6 % | 21.7 % |
| of it 0x8003d320 and **0x8003dac0** (one function of 3,026 instructions: 105 fused multiply-adds, 20 divisions, 120 compares, 33 indirect calls; 73 % of its samples are its own code) | 3.28 | 33,675 | **15.3 %** | 17.1 % |
| skinning 0x81db9a40 | 3.29 | 19,413 | 8.8 % | 6.6 % |
| 0x81b3a558 | 11.5 | 3,157 | 5.0 % | 3.3 % |
| 0x81cdff40 (under skinning) | 3.29 | 7,896 | 3.6 % | 1.7 % |
| the guard helper 0x85751760 | 44.7 | 384 | 2.4 % | 2.7 % |

(The other worlds' root also waits: 0x80168320, its start / wait of the world step, holds 99.6 % of it: a wait, not work.) The constraint sets (bend, link, bendlink, range, stretch: native since PHYS1 and PHYS2) are what is left of the solve's 44 % outside collide, about 16 % of the player's root.

**Samples** (all-thread, build jb2a, 20 s of play, `E:\OOT\scratch-jobs\clothleaf.py`; 193 samples under 0x8016b320 and 740 under 0x80166100: few, read the shares as plus or minus 4 points). Innermost guest function, share of the root's samples (player's root / other worlds): `0x81b8c000` 19.2 % / 14.5 %; the native constraint kernels (host leaves `run_pass` of bend, `link_apply`, `bendlink_apply`, `range_apply`, `stretch_apply`, the block estimate `Block::rsqrte`, which the sampler's frame walk charges to `0x81b56de0` and `0x81c7f880`) about 26 % / 36 %; `0x81b5a3c0` (collide, mode 1 and what stays translated) 13.0 % / 4.5 %; `0x8003dac0` 4.7 % / 7.2 %. The player's cloth leans on collision more than the other worlds (0x81b8c000 and 0x81b5a3c0 together 32 %), the other worlds on the constraint sets.

## 2. The leaves, ticks a call (HL_MATH_TIME=1, Market, builds jb3a / jb3d; calls of one run each)

| leaf | state | jb3a | jb3d |
|---|---|---:|---:|
| `0x81b8c000` (collide's kernel; **every call in every run is kind 0**, 11.4 candidates a call) | translated | 14,308 | 14,574 |
| bend `0x81c7f880` | native | 47,247 | 39,739 |
| link `0x81c86720` | native | 15,621 | 13,302 |
| bendlink `0x81c7d2e0` | native | 10,428 | 8,668 |
| range `0x81c7bd00` | native | 7,844 | 6,634 |
| stretch `0x81c88940` | native | 5,332 | 4,472 |
| clothbox `0x81b38800` | native, untouched | 3,799 | 4,143 |
| collide mode 0 `0x81b5a3c0`, whole / without `0x81b8c000` | native | 12,046 / 1,858 | 12,389 / 1,943 |
| collide mode 1 | translated | 20,667 | 20,583 |

Total ticks of the run by leaf (calls times ticks, jb3a): `0x81b8c000` 14.0 G, bend 8.7 G, link 6.3 G, collide mode 1 4.6 G, bendlink 3.6 G, collide mode 0 outside its kernel 2.6 G, range 2.6 G, stretch 1.8 G, clothbox 1.3 G. **`0x81b8c000` alone is 31 % of the identified cloth leaf time**, the five constraint kernels together 51 %.

## 3. The first cut: cheaper block checks for the cloth kernels (exact, native by default)

Two changes in what all five constraint units share (`hl/math/Vec.h`, `Cloth.cpp`); no unit is added or removed:

1. **`Block::nans` (NaN carried): Arm's NaN is built only for the lanes the operation uses, and only when there is one.** It used to build Arm's NaN result (about 20 SSE operations: the signalling test, the pick, the quieting) for every operation and select it in where a lane held a NaN; the cloths' particles hold a quiet NaN in their fourth lane, so every operation paid it. Now `n & l` (the lanes the operation is declared to use) is tested once and the work is skipped when it is empty. A NaN in a lane outside `l` keeps x86's result there: the kernels never read those lanes (their uses of the fourth lane are operations with the full mask, which still carry it); the replay check below is the proof. On a standalone benchmark of bend (600 constraints, a quiet NaN in every fourth lane): 202 ns a constraint to 164 ns, same output hash. In the game, ticks a call (jb3a against jb3b): bend 47,247 to 41,306, link 15,621 to 14,205, bendlink 10,428 to 9,186, range 7,844 to 6,889, stretch 5,332 to 4,781: **0.88 to 0.91**.
2. **`Block::rsqrte_b`: the broadcast estimate.** `vinv_sqrt` takes the reciprocal square root of a value broadcast to four equal lanes (every caller builds it from broadcast sums); the estimate used to be looked up four times (a scalar table read a lane, the function-local table's guard each time). Now one lookup, broadcast: exact by construction (the lanes are equal). A vectorised estimate (a gather) was measured and **rejected**: bit-exact over all 2,130,706,432 positive normal inputs, but 2.17 ns a four-lane call against 2.21 ns for the scalar loop (standalone): the lookup is not the cost, the repetition was.

Together (jb3a against jb3d; the untouched `0x81b8c000` reads 14,308 and 14,574 in the two runs, so this PC's speed did not move between them): bend **0.84**, link 0.85, bendlink 0.83, range 0.85, stretch 0.84 of their ticks a call.

**Exactness.** (a) `engine/native/tests/math_test.cpp` passes (the NaN, FZ and give-up cases of every cloth kernel and the fuzz of the block kernels against the scalar `Guard` ones; run with change 1, and again with change 2 before the commit). (b) The replay check (`HL_MATH_CHECK=1 HL_MATH_UNITS=bend,link,bendlink,range,stretch,clothbox`: the translation runs for real, the native result is compared with it, particles and FPSR) on the four scenes with their saves, maps confirmed. Counts below are calls compared, mismatches 0 and FPSR differences 0 and declined 0 everywhere:

| scene (map line) | build | bend | link | bendlink | range | stretch | clothbox |
|---|---|---:|---:|---:|---:|---:|---:|
| Kakariko (castle-move, kakariko-village) | jb3b | 95,152 | 254,855 | 166,070 | 199,270 | 199,270 | 199,457 |
| | jb3d | 21,754 | 58,424 | 39,918 | 45,776 | 45,773 | 45,949 |
| Kokiri village (kokiri-idle, kokiri-village) | jb3b | 90,390 | 203,070 | 134,695 | 149,465 | 149,462 | 149,815 |
| | jb3d | 24,180 | 54,480 | 35,532 | 39,318 | 39,316 | 39,669 |
| Hyrule Field (hyrule-walk, hyrule-field) | jb3b | 99,966 | 207,711 | 143,064 | 157,430 | 157,430 | 157,599 |
| | jb3d | 41,254 | 89,749 | 60,652 | 67,122 | 67,118 | 67,271 |
| Market (market-spin, market-mid) | jb3b | 166,339 | 364,801 | 308,289 | 302,299 | 310,456 | 310,848 |
| | jb3d | 163,936 | 360,469 | 304,346 | 298,870 | 306,868 | 307,261 |

(jb3b: change 1 only; jb3d: both changes. The last report of each run; the jb3d runs of the three first scenes were shorter, the checks' own cost slowing the game. Every call compared was equal: no particle, no FPSR bit differs; none declined.) Total over the eight runs: 0 mismatches in 4.8 million compared calls of the five constraint kernels and clothbox. The scenes' fps with the check on (it runs the translation too): 108 to 131 on this PC.

## 4. What is not done, and the next step

- **`0x81b8c000` (31 % of the leaf ticks, 14,300 ticks a call, translated) is the lever.** Read so far, in my own words: it is called by every mode 0 call of collide, with the collidable's 176-byte record, the candidate list (16-bit particle indices), the two float arrays and the byte the map gives for the collidable. Three bodies by that byte (0, 1, 2); **only 0 is ever taken** (counted: 0.98 to 1.03 million calls a run, none of kind 1, 2 or another), 11.4 candidates a call. A body does a short transform of the record (twelve vector operations), calls `0x81b50724` once, then works the candidates 16 at a time through an unrolled loop (a candidate index list, each index times 16 the particle's offset) and the remainder (n mod 16) through a 15-way jump table into the unrolled tail, one candidate after another. The first tail entry (one candidate) is two floating-point blocks of 22 and 18 operations: the particle minus a reference point, scaled by a vector, summed over the three lanes (a dot product), a difference with a scalar, the particle moved along the scale vector by that amount; then the particle's displacement against its position in the second array, a friction-like term with a factor kept on the frame (sp + 672) and the factor of the call, and the result stored back to the second array: that is a plane contact with friction, per candidate about 40 vector operations of multiply, add, subtract and lane shuffles, no square root, no division, no min / max, no compare. The 16-wide body does the same algebra on four-lane transposes (2,919 vector operations, 211 floating-point blocks in the whole kind 0 body). A native version should cost a few hundred ticks a candidate (the translation spends about 1,250: block entry and exit move 16 registers through the context each time). **Next step**: (1) read the prologue (the lifted lines 1 to 450 of the function in `E:\OOT\gamemap\gen-snapshot`, kind 0: the record transform, the frame slots it fills, `0x81b50724`) and the tail's first entry in full; (2) a driver, `sil`'s pattern (the frame laid out as the guest's, `0x81b50724` called as the guest calls it, declined before the first write for the 16-wide path when n >= 16 and for every kind but 0), the arithmetic on `Block` operations in the guest's order; (3) the replay check by the collide unit's capture (the arrays, the frame, FPSR) on the four scenes; (4) a histogram of n (candidates a call) first: it tells how much of the calls the tail-only version covers (the mean is 11.4, so most calls are below 16).
- **`0x8003dac0` (15 % of the player's root, inclusive; self 73 %)** is the second: one function, not a loop: a general routine under the integrate operator with divisions, conversions and 33 virtual calls: read it before judging (the timers say where, not what).
- Collide mode 1 (20,600 ticks a call, 6 % of the leaf ticks; the families `0x81b5b5c0`, `0x81b5c380`, the loop `0x81b5ace4`), written in `physics-loops.md` 14.4 and 16.4, is still the third.
- The lifter side: the 16-wide body spends 68 ticks a floating-point block, mostly the 16 vector registers each block loads from and stores back to the context (`a64_bk_ld` / `a64_bk_st`: 1,569 and 1,641 of them in the kind 0 body); hot functions keep their context by design (`keep_hot`: their blocks are made from the context's text and the PGO profile is recorded on it), so keeping vector registers in locals across blocks is a lifter project, not a unit. Not started.

## 5. The effect on the long runners (job-marked traces, Market, this PC)

Medians of 3-second job traces at 95 s (`tools/bench/jobphase.py`; `E:\OOT\scratch-jobs\sum.py`), no environment variable: jb3a 5 runs, jb3b 3 runs, jb3d 3 runs (runs that did not reach play, 105 draws a frame, were left out: two of jb3a's):

| | jb3a (control) | jb3b | jb3d |
|---|---:|---:|---:|
| the player's cloth job: longest runner, us | 346 (331 .. 407) | 321 (305 .. 358) | **322** (315 .. 329) |
| the player waits for it, us | 214 (196 .. 245) | 196 (190 .. 211) | **195** (188 .. 196) |
| the player's job, start to end, us | 895 | 851 | 852 |
| cloth phase 0x80166100: longest instance, us | 746 | 685 | 705 |
| cloth phase 0x80166100: span, us | 1,031 | 1,013 | 970 |

The direction is the one the ticks predict (the constraint kernels are about half of a cloth runner: 0.84 of half is 0.92), and the size too (about 7 % of the longest runner, 20 us of 340 on this PC), but **it is not proven**: the arms were not interleaved (the jb3a runs were made at three different times of the evening and the later two are the slowest), 3 against 5 runs, other games and a build ran beside. On the 3050 (request `E:\OOT\scratch-jobs\requests\03.md`, which interleaves A and B) the same ticks are a longer share of a longer runner.

Windows suite (`python -I -B tests/run_all.py`, llvm-mingw first in PATH): 602 passed, 3 failed (the three known: `nx2/test_nup_read_name`, `nx2/test_nup_paths`, `tests/test_renderer_new_handler`), 65 skipped.


# Seventh session (JOBS4, 2 December 2026): the collide step's capsule leaf `0x81b8c000` native

Order: make the cloth step's heaviest leaf native (JOBS3: 31 % of the identified cloth-leaf time, 14,300 ticks a call, a million calls a run, every call of kind 0), then read the integrate operator's `0x8003dac0`, then job-marked traces before and after. Builds: jb4a (the unit with the translated helper called from a frame of its own, switched off), jb4b (the helper's arithmetic native too, the version measured and checked below, switched off by default in that build), jb4c (the same with the unit native by default). Market (`market-mid`, `market-spin`, `Market_Child`), this PC (7800X3D), runs of 100 s; every game run through a slot lease, keyboard-deaf, with its save.

## 1. What the leaf is, and the histogram of its calls

`0x81b8c000` of kind 0 is the **capsule contact** of Havok Cloth's collide step: for each candidate particle in a list, push it out of a segment-with-radius and let its previous position follow the tangential motion with a friction factor (physics-loops.md 35.1 gives the whole specification, read from the instructions). JOBS3's reading ("about 40 vector operations a candidate, no square root, no compare, a jump table into an unrolled tail") was incomplete: the n mod 16 left run a plain loop with a compare and a reciprocal square root; the groups of sixteen compute all their distances first and then take each hit through one of 15 unrolled routines chosen by the hit mask.

Histogram of the candidates a call (the translated leaf, `HL_MATH_TIME=1`, Market, one run, 1.01 M calls, mean 11.5): 1 to 3: 319,801; 4 to 7: 250,690; 8 to 11: 142,941; 12 to 15: 80,270; 16 to 31: 127,764; 32 to 47: 49,183; 48 to 63: 25,042; 64 to 127: 16,553; none of 128 and more. **78 % of the calls have fewer than 16 candidates, but they hold only 31 % of the ticks**: the calls of 16 and more cost 27,900 / 56,700 / 69,200 / 82,300 ticks (by the buckets above) and hold 69 %. A version for n < 16 alone would have covered under a third of the time; the groups of sixteen are native as well.

## 2. The native unit `capsule` (exact, native by default)

`hl::math::capsule_apply` / `capsule_ends` / `capsule_frame` (`engine/native/src/math/Capsule.cpp`), the driver `cap_go` in the gate of `0x81b8c000` (`engine/host/hl_math.c`); the specification and the method are physics-loops.md 34. Bit for bit, by:

- a scalar twin written from the specification and a fuzz in `engine/native/tests/math_test.cpp` (`cloth_capsule`: 400 cases of 1 to 40 candidates, hits and multi-hit groups counted, declines, the end points and the helper's arithmetic);
- the instruction stream itself run on synthetic data by a small interpreter of the AArch64 subset the function uses (local tools in `E:\OOT\scratch-jobs`, not in the repository), against the kernel: about 3,000 cases, about 40,000 hits, no difference (this is how the 15 routines' behaviour for two hits or more was found: **the translated code adds the second hit's friction to the first hit's previous position and leaves the second's unchanged**; the native form does the same);
- the replay check on the four scenes with their saves (`HL_MATH_CHECK=1 HL_MATH_UNITS=capsule`, build jb4b): 345,380 (Kakariko), 286,624 (Kokiri village), 483,830 (Hyrule Field), 1,011,677 (Market) calls compared, **0 mismatches, 0 FPSR differences**, one call declined (a value outside the rules, Kakariko).

Cost (`HL_MATH_TIME=1`, Market, three runs a side interleaved, ticks a call of kind 0 inside the gate): **13,412 translated against 3,660 native, 0.273** (13,568 against 4,324 for jb4a). By size of call: 0.57 for 1 to 3 candidates, 0.40 for 12 to 15, 0.21 for 16 to 31, 0.16 for 32 and more. The whole mode 0 call of collide and solve: 11,895 against 4,857 ticks a call (0.41).

## 3. `0x8003dac0` (15 % of the player's cloth root): read, not rewritten

Scalar code, 3,000 instructions with the out-of-line blocks, called under the integrate operator `0x81c66a60` through `0x8003d320`. It starts with two class checks on its operands, walks an object's flag bytes, and then runs nested loops over a list whose entries it dispatches on a type word through a 12-way jump table: each case chooses one of three float components (negated or not), normalises the resulting vector (a square root, a compare with a threshold, a division, three multiplications) and stores three floats; 32 indirect calls and 27 pairs of calls to two tiny functions (a lock or reference pair) are interleaved. There is no lane structure, no tight loop to carry the time, and its calls are virtual: a native form would be a port of the whole routine with its callees left translated, for a function whose samples (73 % its own) are spread over about three hundred branches. **Not worth it as read**; the step before a decision is an instruction-level profile of where the 73 % sits (the all-thread sampler resolves guest functions, not blocks: it needs the lifted blocks' counters, which the lift's PGO instrumentation has). Not done.

## 4. The effect on the long runners (job-marked traces, interleaved, Market, this PC)

Medians of 3-second job traces at 95 s (`tools/bench/jobphase.py`, `E:\OOT\scratch-jobs\sum.py`), **interleaved A B A B A B on one slot lease** (build jb4b, same hour, Market in play at 2,200 to 2,600 draws a frame and 106 to 113 fps in all six runs, `map: Market_Child`; no `HL_MATH_TIME`, no check). A: every validated unit native except `capsule` (`HL_MATH_UNITS=u2,affine,u1,sphere,u3,sil,support,relxf,bend,link,clothbox,bendlink,range,stretch,collide,subint,solver,rows,rows7,tailcopy,defscan`: the tip before this session); B: the same list with `capsule`.

| | A, capsule translated (3 runs) | B, capsule native (3 runs) | change (medians) |
|---|---:|---:|---:|
| the player's cloth job: longest runner, us | 276.2 / 264.9 / 262.2 (**264.9**) | 212.0 / 210.2 / 210.2 (**210.2**) | **-54.7 us (-21 %)** |
| the player waits for it, us | 169.9 / 165.3 / 161.9 (**165.3**) | 118.4 / 121.6 / 112.4 (**118.4**) | **-46.9 us (-28 %)** |
| the player's job, start to end, us | 784 / 732 / 756 (**756**) | 692 / 654 / 701 (**692**) | -64 us (-8 %) |
| cloth phase 0x80166100: span, us | 748 / 777 / 770 (**770**) | 690 / 690 / 647 (**690**) | -80 us (-10 %) |
| cloth phase 0x80166100: longest instance, us | 584 / 542 / 583 (**583**) | 474 / 512 / 478 (**478**) | -105 us (-18 %) |
| cloth phase 0x80166100: work, us | 2,132 / 2,308 / 2,296 | 1,992 / 2,054 / 1,928 | about -250 us |

Every pair (A1 B1, A2 B2, A3 B3) goes the same way on every row, and no B value is above its A neighbours on the first two rows: the longest runner and the player's cloth wait fall by about a fifth and a quarter on this PC. That is more than the leaf's ticks alone predict (the leaf was about 19 % of the player's root samples: 0.73 of 19 % is 14 % of the root, and the runner is shorter than the root), an inference, not measured: the cache side. The translated leaf touches the guest's particle memory through the register file's loads and stores; the native one reads each particle once. JOBS3's earlier jb3a / jb3d comparison of the constraint kernels (not interleaved) read a 7 % cut of the longest runner; this one is interleaved. **Measured on this PC, 3 pairs, not yet on the PC 3050** (request `E:\OOT\scratch-jobs
equests.md`: one build, the unit off against on, interleaved).

## 5. What is not done, and the next step

- What is saved: (13,412 - 3,660) ticks a call times 1.03 M calls is about 10.0 G ticks of this PC's counter a Market run (the leaf was 14.0 G of JOBS3's 45 G of identified cloth-leaf ticks). Collide mode 1 (about 20,000 ticks a call, translated, 4.6 G a run) and the five constraint kernels (about 19 G a run after JOBS3's cut) are what is left of the cloth leaves, in that order of effort per unit.
- The fixed cost of the capsule leaf (about 1,200 ticks a call, a third of an average call): the gate's two probes and the timers' counters under `HL_MATH_TIME` are part of it; the helper `0x81b50724` is now native inside the driver.
- `0x8003dac0`: an instruction-level profile first.
- Request `E:\OOT\scratch-jobs\requests\04.md` is for the PC 3050 (one build, the unit off against on).

# Eighth session (JOBS6, 3 December 2026): the stage's structure, and a switch that overlaps two phases

Order: find what makes the barriers of the main thread's stage wait (lr 0x80706d40), which phases could run together, and a switch for it. Builds ph1a (edge marks in the job trace), ph1b to ph1e (the switch `HL_PHASE_OVERLAP`). Market (`market-mid`, `market-spin`, `Market_Child` confirmed), this PC, 100 s runs, 3-second job traces at 95 s, every run through a slot lease, keyboard-deaf. No game code is quoted; guest addresses are named and the structure is described.

## 1. Who makes the barriers (measured: 87 frames of edges, build ph1a; and the structures)

- The wait at 0x80706d40 is the module system's job group of the frame function (`0x80706be0`): graph made by `0x80070ea0` from the 54-job description, waited for by `0x80070b20`. One of its jobs runs the actors' stage job `0x83aff1f0` on a module worker; that job makes and runs a second graph (the actors' graph) on the six executors with the stage functions of jobs-boundary.md.
- **The game writes the barriers into the graph itself as sync jobs ("fences", job function `0x83ad04e0`, one job object each, 0x50 bytes apart).** A phase is the set of jobs between two fences: every job of the phase depends on the fence before it, the fence after it depends on every job of the phase, and each fence depends on the fence before it. The stage's order is a total chain of fences with a fan-out of work between each pair. Measured with the new edge records (`JT_EDGE`: the native dispatcher records a finished job's object and each dependent's object): the frame graph has 24 fences (one scheduler's record array, the same 24 records every time, 346 jobs in play); the edges are fence to fence, fence to phase job, phase job to fence, and a few job to job edges inside a phase (a piece readying a later piece).
- **There is no "may run with the previous stage" field.** A job record holds an object, a level, a kind, a lane, an identifier, a hook, a list of dependents, a runner word and a waiting count; a dependent node holds a job and a next. Nothing says a stage may overlap another (read from the structures, checked on the live records by `HL_PHASE_LOG`).

## 2. The stage table (frame graph; fences in address order = time order; counts a frame, Market)

| fences | phase (jobs between) | jobs | what |
|---|---|---|---|
| 1 | 0x800aff80 | 1 | a small helper job between most fence pairs |
| 2 to 3 | actors 0x800b3ce0 | 18, then 7 | two waves; the player's job is in the first |
| 5 to 6 | 0x8074bfc0, 0x82bcf340, 0x805b8be0, 0x80140700 | 6 each | per-lane list runners, short |
| 7 to 8 | cloth 0x80166100 (19), 0x82bcfae0 (6), 0x806a4140; the second physics graph's pieces (0x8004fe90, 0x80048090) run in the same stretch | 56 dependents of fence 7 | the cloth and Havok stretch, about 1.9 to 2 ms here |
| 10 to 12 | late actors 0x83af59c0 | 35, then 8 | 2.3 ms of work, 0.43 to 0.5 ms alone here |
| 13 to 14 | 0x80038b40, 0x82bd0090, 0x80117320 | 6 each | per-lane list runners |
| 18 to 20 | tail 0x83af6150 | 11, then 8 | |
| 23 | end | | |

Around it: the frame starts with a graph holding 0x802ca820 (127 tiny jobs) and the physics graph type A (0x80048090 / 0x8004fe90); a 9-fence graph holds 0x800b73d0 (36, then 7). The physics graphs chain through the 0x80048090 driver jobs on their own scheduler (edge counts in 3 s: 0x80048090 to itself 15,907, 0x8004fe90 to 0x80048090 5,070, 0x80048090 to 0x8004fe90 870), which agrees with the 3050's finding that the driver jobs post the first pieces. **The cloth jobs 0x80166100 are inside the 24-fence graph's 7 to 8 stretch, together with the second physics graph's pieces: they are not a phase of their own** (their spans interleave in the timelines).

## 3. The dependency table (what the game declares, and what the switch showed)

The game declares a total order. What is independent in fact is written nowhere, and I have no read / write set tool (see section 6).

| pair | what the switch does | result | verdict |
|---|---|---|---|
| late actors 0x83af59c0 (fence 10's 87 dependents) with the cloth and Havok stretch: `7>10` | those jobs start with the stretch instead of after it | 100 s of play in every run (7 runs), no crash, no hang; the late jobs start about 2.2 ms after the frame's start instead of 3.5 | not shown dependent, **not proven independent** |
| actors' second wave 0x800b3ce0 (7) with its first (18): `2>3` | wave 2 starts with wave 1 | **crash within 0.1 s of play**: a read through a null pointer (+0x270) in 0x8039b570 on an executor, 2 runs of 2 (alone and with `7>10`): wave 2 uses an object wave 1 makes | **depends** |
| `16>19` (tail) | | ran 100 s, not examined | unknown |

The other pairs (actors with the physics graph before them, cloth with the actors, the tail with the late actors, the helpers with anything) were not tried: unknown.

## 4. The switch `HL_PHASE_OVERLAP=a>b[,c>d]` (off by default; `HL_PHASE_LOG=1` prints the frame graph's fences)

In `Stages::register_workers` (native, before any worker of the stage is started), on graphs of exactly 24 fences: the jobs that depend on fence `b` (fences excepted) depend on fence `a` instead (their dependency node is unlinked from `b`'s list and appended to `a`'s). The fence chain, the waiting counts and the end job are untouched, so the stage still ends only when every job has run; only the start of the phase after `b` is earlier. It changes only the graph the game made. It is not a proof of anything: whether a pair is independent depends on the game's data, and this test shows only that the game did not fail.

## 5. Effect in the traces (build ph1e, Market, A B interleaved, `7>10`; wait at lr 0x80706d40, a frame counted by the fence 0x287480 job)

| run | stage wait, ms a frame | frames | cloth's first job to the tail's last end, ms |
|---|---:|---:|---:|
| A3 control | 4.44 | 283 | 2.05 |
| A4 control | 5.52 | 178 | 2.56 |
| B2 overlap | 4.77 | 160 | 1.63 |
| B3 overlap | 5.65 | 159 | 1.97 |
| B4 overlap | 4.56 | 288 | 1.65 |

(Traces of A1 and A2 were truncated or short; A2: 49 frames, 5.82.) The segment is 0.4 to 0.6 ms shorter in the overlap runs than in the nearest control, but the stage wait is **inside this PC's noise** (other agents' work ran beside: the runs' fps 47 to 114, the frame 9.5 to 18.5 ms; an earlier pair of runs read 4.0 / 4.5 against 7 to 8.5 only because the controls ran loaded). The gain is small by construction: the late jobs start earlier but then compete with the stretch's critical path for the executors (their span goes from 0.43 to about 1.8 ms), and that critical path (the physics driver, the cloth and 0x8004fe90 chain, about 1.9 ms) is unchanged. **Not proven to remove time. Exactness not proven. No picture was taken** (the screenshot variables produced no files in these runs). The four-scene replay check and the state hash were not run.

## 6. What is proven, what is inferred, next step

- Proven by a measurement: the fence structure and the stage table; no parallel flag in the records; wave 2 of 0x800b3ce0 depends on wave 1 (crash); `7>10` ran without failure in 100 s of play.
- Inferred: that `7>10` is independent; that the real lever is the physics driver (about 1.1 ms of serial work in front of the two physics graphs, the 3050's measure), since the stretch's critical path, not the executors, holds the time.
- Next: (1) a write-set check of a pair: arm page guards (the mechanism hos_coldwatch.c uses counts the first access of a page by a thread) on the pages the cloth stretch writes in one frame, see whether the late actors' jobs touch them, on the four scenes; (2) the overlap that matters is the physics graphs with the actors, chained through the 0x80048090 driver jobs on another scheduler: it needs the driver's read set (the 3050's agent profiles 0x804f5030); (3) A B A B with frame counts matched, on the PC 3050 (no request file written).

# Tenth session (JOBS9, 3 December 2026): which phases of the frame graph can overlap (the write-set tool)

Order: prove which phases of the 24-fence frame graph can run together, by the pages and bytes they write and read in a frame, and overlap what can. Builds ph2a to ph2c (this PC, every game run through a slot lease, keyboard-deaf, with its save; maps confirmed: Market_Child, KakarikoVillage_Child, KokiriForest_Child, HyruleField_Child). No game code is quoted.

## 1. The tool: `HL_PHASE_WSET=1` (off by default; engine/host/hos_wset.c)

From `HL_PHASE_WSET_AT` seconds (default 80) at the next frame graph, every committed read-write page of the guest window (but the guest threads' and fibers' stacks) is set to no access. The first access of a job to a page faults; a vectored handler records (group, job function, page, read or write), gives the page the access it needs (read-only for a read, read-write for a write) and goes on; **when the job ends (the dispatcher's job marks) the pages it opened are closed again**, so every job that touches a page is recorded, not only the first of the frame. Pages opened by code in no job are closed at the next fence; a file read's destination is opened first (hos_commit calls `hos_wset_release`). The group of a frame-graph job is the number of fences finished when it started (read from the fences' job objects, which `Stages::overlap_graph` hands over, so inline-completed fences do not shift it); other graphs' jobs (physics, module group) are group 100 with their job function; code in no job is 200. After `HL_PHASE_WSET_FRAMES` executions of the graph (default 4) **stage 2** (`HL_PHASE_WSET_FINE`, default on with the tool): the pages that two groups touch and one writes keep no access for good, and each access to them is recorded with its 16-byte cell (the handler opens the page, sets the trap flag, closes it again after the instruction) for as many executions; then the sets are written to `HL_PHASE_WSET_OUT`. Local analysis scripts (not in the repository): `wtab.py` (page sets), `wfine.py` (cells).

Limits, all measured or by construction: a page another thread has open (its job has not ended) is not seen when a second job touches it at once, so a physics job beside a phase can hide behind a long job of the phase; pages committed after a frame's scan are armed at the next; the table's frames run many times slower than the game's own (a fault costs several microseconds). The run is not play-speed but the game kept running: 100 s, 115 to 120 fps in Market before and after the window.

## 2. Stage 1 result: page level (4 executions each, four scenes)

Groups (fences finished) and what runs in them, the same in the four scenes: 3 actors 0x800b3ce0 first wave (with the 0x800c0920 helpers), 4 its second wave, 6 the four short list runners, 8 the cloth and Havok stretch (0x80166100, 0x82bcfae0, 0x80048090, 0x8004fe90), 11 and 12 the late actors 0x83af59c0, 14 the three list runners 0x80038b40 / 0x82bd0090 / 0x80117320, 19 and 20 the tail 0x83af6150, 24 the jobs after the last fence (0x800b73d0 and the helpers), 100 the other graphs (0x80083960, 0x83b78d80, 0x802ca820, 0x8011a450, the physics driver 0x80048090 and pieces 0x8004fe90 when outside the frame graph). A phase touches 1,000 to 7,000 pages a frame.

**No pair of phases has an empty page intersection in any of the four scenes** (pages one writes that the other reads or writes: Market / Field, smallest: 12 x 14 10 / 16, 6 x 12 11 / 15, 4 x 14 14 / 14, 14 x 20 10 / 9, 6 x 20 19 / 8, 12 x 19 12 / 16; 3 x 4 176 / 73, 8 x 11 599 / 315, 3 x 11 807 / 385). The first wave against the second (3 x 4) conflicts on 176 pages mostly written by the same job function on both sides (the helper 0x800c0920 and the actor job): it is the dependency that crashed `2>3`. The cloth and Havok stretch against the late actors (8 x 11, the pair `7>10` tried) conflicts on 599 pages in Market: the physics driver 0x80048090 writes pages the late actors' helper 0x800aff80 and 0x83af59c0 read, and the cloth jobs write pages 0x83af59c0 writes: **at page level they are not independent**. The physics graph's pieces 0x8004fe90 against the late phases (12, 14, 19, 20) touch almost nothing in common (26, 1, 4, 0 pages in Market; 13, 1, 3, 0 in Field), the driver 0x80048090 against 12, 14, 20: 3, 1, 1 (Market), 5, 5, 2 (Field).

## 3. Stage 2 result: 16-byte cells (the table that decides)

Stage 2 traces the pages that two to five groups touch and one of them writes (Market 5,530 pages; Kakariko 2,792; Kokiri 3,204; Field 2,855), 20 s of the game running under it (1.9 to 3.5 million accesses recorded a scene, 0 dropped, 1 to 61 single-steps lost and recovered). Pages that more than five groups touch (161 to 278 a scene: the job system's own records, rings and counters, the allocator) are **not traced**: the dispatcher writes them in every phase by design, and they are the same under any overlap. Cells touched a scene (Kakariko / Kokiri / Field / Market): actors' first wave (3) 37 k / 20 k / 44 k / 89 k, late actors' first wave (11) 22 k / 19 k / 16 k / 49 k, the cloth and Havok stretch (8) 10 k / 9 k / 16 k / 27 k, the actors' second wave (4) 3 k to 4 k, the late second wave (12) 1.5 k to 1.9 k, the list runners (6, 14) 1 k to 4.4 k, the tail (19, 20) 3 k to 12 k.

Conflict cells (a cell one group writes that the other reads or writes), Kakariko / Kokiri / Field / Market (groups 1, 2 and 18 are the helper 0x82bcee20 and the fences themselves and are left out):

| pair | cells | verdict |
|---|---|---|
| 3 x 4 (the actors' two waves) | 39 / 38 / 26 / 21 | depends (the crash of `2>3`) |
| 3 x 8, 3 x 11, 3 x 19 | 161 to 3,509; 252 to 13,718; 986 to 2,339 | depend |
| 4 x 8 | 78 / 63 / 41 / 34 | depends (actor 0x800b3ce0 with the physics driver 0x80048090, 0x82bcfae0, 0x8073a4a0) |
| 6 x 8, 6 x 14, 8 x 11, 8 x 14, 11 x 14 | 18 to 1,070 | depend |
| 8 x 12 | 10 / 9 / 8 / 7 | depends (cloth 0x82bcfae0 and 0x8073a4a0 write what the late second wave 0x83af59c0 reads) |
| 11 x 12, 14 x 19, 19 x 20 | 26; 34 to 55; 1 to 6 | depend (few cells) |
| **4 x 14, 4 x 19, 6 x 12, 6 x 20, 12 x 14, 12 x 19, 14 x 20** | **0 in all four scenes** | **independent in the four scenes** |
| 8 x 20, 11 x 20, 4 x 6, 3 x 12 | 3 / 1 / 1 / 0; 2 / 2 / 3 / 1; 2 / 2 / 0 / 1; 2 / 3 / 3 / 2 | one to three cells: the same helper on both sides, or the actor job and 0x83af59c0; not independent as shown, probably a counter or a list each side touches (not examined) |

What binds the pairs that are not independent: the two waves of the actors share what the first wave makes (21 to 39 cells); the cloth and Havok stretch writes what the late actors read (the driver 0x80048090's write-back and 0x82bcfae0 / 0x8073a4a0: 1,070 cells in Market against 0x83af59c0 and the helper 0x800aff80); the first wave of the actors reads what the physics driver writes (338 cells in Market, 121 pages).

## 4. The overlaps (step 2)

A phase can start with an earlier one only if it is independent of every group in between, so the table gives exactly one chain: **group 14 (0x80038b40, 0x82bd0090, 0x80117320) with group 12 (the late actors' second wave)**, group 13 being fences only: `HL_PHASE_OVERLAP=11>13`. Run in Market (build ph2e, A B A B, two pairs, `HL_PHASE_LOG=1`): 2 runs of 100 s in play with the switch, no crash, no hang; a picture of the scene with it on and one of the control looked at (Link, the two dancers' hair and clothes, the villagers, the plants and the water drawn the same way). **Exactness is not proven by a hash, and the 5 x 100 s on each scene were not run** (2 runs, Market only). The cell table is the argument: no cell of the overlapped pair is written by one and touched by the other in 4 scenes x 4 executions (the pages that more than five groups touch excepted); it holds for the frames sampled, not for frames that take other branches.

Why no state hash: a hash taken at the last fence over the pages the phases write needs the same page list in both arms, and the heap's layout is not the same from run to run (two Market runs of the same scene: the pages the first wave writes coincide for 246 of 1,835 pages); the game's own step also follows the wall clock, so a state at frame N is not comparable across runs. The comparison that fits is the one the tool makes: the cells the two phases touch, measured serially, are disjoint. A race check inside an overlapped run (the tool armed while the overlap is on) needs each job's phase from its object, not from the fences finished: not written.

What it removes: the list runners (about 0.1 to 0.3 ms of span) start with the late second wave, itself short: at most a few tenths of a millisecond a frame. **No ms is claimed**: the A B traces taken (Market, ph2e) are not usable (two are cut, the others hold 13 and 67 frames in their 3 s window: the machine was loaded by other builds and runs).

## 5. Where the time goes, and priorities (step 3): not done

Not measured. What the tables say: the phases that carry the wait (3 and 11, the actors' first waves; 8, the cloth and Havok stretch) are the ones that conflict with everything else; the independent pairs are between small phases (4, 6, 12, 14, 19, 20). Overlapping what is independent cannot reach 2 ms: the dependent big phases are the chain, and the lever is inside them (what makes 3 x 11 share 13,000 cells in Market).

## 6. The physics graphs against the actors (step 4)

The driver jobs 0x80048090 and the pieces 0x8004fe90 (group 100), cells in conflict with the frame-graph groups, Kakariko / Kokiri / Field / Market:

| | 3 (actors, wave 1) | 4 | 6 | 8 | 11 (late, wave 1) | 12 | 14 | 19 | 20 |
|---|---|---|---|---|---|---|---|---|---|
| 0x80048090 | 168 / 87 / 584 / 338 | 11 / 21 / 11 / 12 | 3 / 1 / 3 / 0 | 935 / 1,397 / 1,063 / 1,335 | 75 / 100 / 95 / 207 | **0** | **0** | 21 / 6 / 29 / 10 | **0** |
| 0x8004fe90 | 222 / 119 / 611 / 225 | 32 / 23 / 4 / 39 | **0** | 231 / 361 / 322 / 483 | 43 / 4 / 110 / 148 | **0** | **0** | **0** | **0** |

**The first physics graph cannot run under the actors' first wave (3), nor the second under the late actors' first wave (11)**: the driver's per-body write-back writes cells the actor job 0x800b3ce0 reads (337 of the 338 cells in Market are written by the driver) and 0x83af59c0 reads 206 cells the driver writes. That is a data flow, not false sharing: the actors read the physics results of the same frame; run beside them they would read last frame's (a one-frame lag, a different game). **They are independent of phases 12, 14 and 20** (the pieces also of 6 and 19) in the four scenes. Limit: only physics jobs that ran in the window are seen, and a physics job that runs beside a long job of a phase can hide behind it.

## 7. Proven, inferred, next

- **Proven by a measurement** (this PC, four scenes): the tool; the page sets of every phase (no pair empty at page level); the cell table of section 3 (zero pairs: 4 x 14, 4 x 19, 6 x 12, 6 x 20, 12 x 14, 12 x 19, 14 x 20; the dependency of the physics driver's write-back and the actors); `11>13` ran 2 x 100 s in Market without a crash and drew as the control.
- **Inferred**: that the zero pairs are independent in every frame; that the one-to-three-cell pairs are counters; that `11>13` gains a few tenths of a millisecond.
- **Not done**: the A B traces of the stage wait in play at the same load, 5 x 100 s on each scene, pictures of three scenes, the priorities (step 3), the state hash (and why).
- **Next**: (1) request `E:\OOT\scratch-phases\requests\01.md` on the PC 3050 (one build, `11>13` against nothing, job traces only); (2) what 3 x 11 shares (13,000 cells in Market) and 8 x 11: if the late actors' first wave read only part of what the first wave and the physics write, a split could make 11 independent of 3; (3) where the game posts the physics driver jobs, and whether the graph could start under phase 12.

# Eighth session (JOBS5, 2 December 2026): collide mode 1 native, the capsule leaf's fixed cost

Builds: jb5a (unit `collide1`, switched off by default there), jb5b (the same native by default, plus the capsule driver's part timers and its counters taken off the default path). Market (`market-mid`, `market-spin`, `Market_Child`), this PC, every game run through a slot lease, keyboard-deaf, with its save.

## 1. Collide mode 1 (unit `collide1`, exact, native by default)

What mode 1 does is physics-loops.md 37 (two push loops of the particles against the collidable's capsule, along triangle normals and along segments, between the mode's set-up and its frees). Proof and cost, **measured**: exact on 351,000 replay-checked calls of the four scenes (0 mismatches, 0 FPSR differences, nothing declined; the local interpreter of the instruction stream agrees on 4,800 synthetic cases); mode 1 calls cost **20,300 ticks translated against 9,900 native (0.49)**, three runs a side interleaved (HL_MATH_TIME, Market). About 230,000 such calls a Market run: about 2.4 G ticks saved. What stays in the 9,900: the callees the driver still calls translated (the candidate box function and the key lookup) and the loops themselves; not split further.

Job-marked traces, interleaved A B A B A B (collide1 off against on, every other validated unit native, one slot lease, Market): longest cloth runner A 262 / 280 / 276 us, B 232 / 265 / 239 us; the player's wait for its cloth A 137 / 143 / 143, B 122 / 133 / 110. The B3 run was not play (74 draws a frame, 190 fps) and its numbers must be discarded: the two valid pairs give runner -30 and -15 us (-11 %, -5 %), wait -16 and -10 us. Same direction in every pair, small, two valid pairs: **suggestive, not proven**; request `E:\OOT\scratch-jobs\requests\05.md` asks the 3050.

## 2. The capsule leaf's fixed cost (measured, nothing to cut)

Part timers in the driver (HL_MATH_TIME, thread-local sums, jb5b, Market, 0.9 M calls): per call counters 36, input reads 38, ends and frame 463, argument block 57, kernel 3,348, epilogue 36 ticks (the sum includes about 25 ticks a timer read). So the shared counters' atomic operations were not the cost (taking them off the default path saves about 30 ticks), and the "about 1,200 ticks" is mostly the two end-point blocks (463: the twelve operations, a reciprocal square root chain and a division, on a record and transform that are cold in the cache) and the kernel's own set-up for small calls. A standalone benchmark of the same functions on warm data reads 120 + 130 ticks: the rest of the 463 is memory. Not cut.

## 3. Pictures (jb5b defaults, one run a scene with RX_VK_SHOTS every 600 frames; the shots folder must exist before the run: that is why JOBS4's run wrote none)

Market (Market_Child, 23 shots, the last at frame 13,800), Kakariko (31), Kokiri village (24), Hyrule Field (26), maps confirmed. What I looked at (the last shot of Market, Kakariko and Kokiri): Link's cap, tunic and sheath hang and sit normally, the Market's characters' dresses and vests are whole and in place, the awnings and banners are not torn, nothing black or missing. No flag was in view in those frames and I did not pick one out: the claim is only that no cloth looks wrong; the arithmetic is vouched for by the replay check, not by pictures. Hyrule Field's shots were not opened.

## 4. Not done

`0x8003dac0`'s instruction-level profile (item 5), and a cheaper mode 1 (the two translated callees of its prologue, the candidate box function and the key lookup, are called as the guest calls them).

Windows suite: 602 passed, 3 failed (the three known), 65 skipped; Linux native test (`wsl`, g++ -Werror): ok.


# Ninth session (JOBS7, 2 December 2026): the player's job, profiled whole

Tool added (build jb7a, host only): `HOS_SAMPLE_JOBS=1` (with `HOS_SAMPLE_ALL`) appends to each sampled thread's line the job it runs, `;#<function>:<object>`, from the dispatcher's marks (`hos_sample_job_mark`, kept only while the switch is set); `HOS_SAMPLE_ONLY=<text>` samples only threads whose name holds the text; `HOS_SAMPLE_MS=<n>` sets the pause between rounds (2). It removes the need for a 3 s trace window: the stack (16 frames) never reached the job root, the mark does. Runs: executors only, 1 ms rounds, 60 s (Market, `market-spin` with `market-mid`) and 90 s (Field, `hyrule-walk` with `hyrule-field`) of sampling, maps confirmed, 2,354 / 1,978 draws a frame. **The sampler suspends the executors: the runs went at 24.7 and 49.4 fps, so read shares, not times.** The player's job is the one object of 0x800b3ce0 with an order of magnitude more samples than the 25 others (Market 1,626, Field 3,968).

## The table (shares of the player's object's running samples; idle = blocked in the host)

| | Market (1,374 running, idle 252 = 15.5 % of all) | Field (3,360 running, idle 608 = 15.3 %) |
|---|---:|---:|
| animation and state, `0x8030b390` | 42.4 % | 48.1 % |
| of it the animation evaluator `0x801d7ac0` > `0x801d99a0` (inclusive) | 25.5 % | 26.7 % + 2.3 |
| of it `0x8030c240` (queries: `0x803120f0` > `0x80312220`, `0x80337360`, `0x803196f0`) | 16.2 % | 15.3 % |
| cloth, `0x80186a00` > `0x80168320` (the player's own thread steps the cloth: `0x8016b150`) | 40.7 % (`0x8016b150` 24.6 %) | 35.5 % (19.5 %) |
| the rest of the actor update (`hos_oot_lift_player`, `0x802cf7f0`, ...) | about 4 % | about 3 % |
| the job's frame around the update (`0x82c3fab0`: 8 other callees) | 13 % | 12.6 % |
| idle: the wait for the cloth runners (event wait) | 228 of 252 | 567 of 608 |

Largest self times (innermost lifted function, native callees included), Market / Field: `0x801d99a0` 16.4 / 20.5 %; `0x80168320` 10.8 / 8.6 %; `0x80162aa0` 4.0 / 3.8 %; `0x8003dac0` 3.3 / 3.5 %; `0x81b56de0` 3.2 / 2.7 %; `0x801d7ac0` 2.4 / 2.3 %; `0x81a4a540` 2.4 / 2.5 %; `0x818623a0` 2.3 / 2.5 % (these two and `0x81a20b40` 2.6 % in the Field are the Havok ray cast under `0x8121d820`, 6.5 % of the job together); `0x81b5a3c0` 1.9 / 1.8 %; `0x81db9a40` 1.7 %. Then nothing above 1.8 %: the top ten hold 47 % (Market) and 51 % (Field).

Where the samples sit (instruction at the sampled address, `ipc.py`, local): in `0x801d99a0` 27 % loads and 32 % stores (the stores are the lifter's register file traffic around calls, not the game's data), 13 % compares, 7 % floating-point arithmetic; over the whole job 33 to 37 % stores, 20 % loads, 6 to 7 % arithmetic. The addresses are flat: `0x801d99a0` has 689 samples (Field) over about a thousand distinct addresses, the best five hold 6 %; `0x80168320` (208 KB of straight code, 5,000 lifted lines, run twice a frame) 289 samples, none above 3 %. In the cloth job's runners (`0x8007f6c0`, Market, 1,536 samples): `0x8003dac0` 13.6 %, native callees 25 % together, `0x81b47080` 6.1 %, `0x81db9a40` 5.7 %, `0x81cdff40` 5.3 %, `0x81b3a558` 4.9 %: also flat. Calls a frame: not measured for these functions (no counter exists outside the cloth gates; the map's figure for the evaluator is about 548 evaluations a frame over all actors).

## What it says

- **No function pays on its own.** One percent of the job's running samples is about 7 us here and perhaps 16 us on the 3050 (job 1.94 ms there). The largest candidate, the evaluator, is an interpreter of animation nodes with no loop and no arithmetic to port (one path a call, samples spread over a 1 MB function): a port would be the whole function for a 5 to 10 % gain on a 16 to 20 % share, i.e. 1 to 2 % of the job. `0x85751760` (an SDK sine/cosine style routine, 384 ticks a call, 0.9 % of the job) is the only short exact port in sight and is worth under 15 us on the 3050. I wrote no native unit: none clears "exact AND worth its cost".
- **The job is half cloth and half animation, and both halves are on the player's own thread in series.** Cloth (the player's thread steps part of it itself, then waits 15 % of the object's samples for the other runners) 40 to 50 % of the object; animation and queries 42 to 48 %. Per the call order in `0x82c415e0` the animation (line 685) comes before the cloth start (883), and inside `0x8030b390` the queries `0x8030c240` and the evaluator `0x801d7ac0` are called from one loop over the animation controller's entries, interleaved: so a split of the queries onto an idle executor needs the loop's data flow read first (not done: it would also need a second guest context with its own stack for the other thread, and the allocators' thread-local state is unknown). That is the one lever that could be large (16 % of the job, 15 % in the Field, the Havok ray casts alone 6.5 %), and it is not proven exact or even possible.
- The pilot's note of 3 Dec (3050: the capsule unit cut the player's wait for cloth 290 to 152 us in the Field, 325 to 244 in the Market, but the main thread's stage wait did not move in the Field): another phase then holds the frame; this profile says the player's job has little left that is cheap.

Not done: `0x8003dac0`, skinning and mode 1's prologue callees (the pilot gave them to another machine); the loop data-flow read of `0x8030b390`; the interleaved traces (nothing changed in the game's behaviour). Windows suite not re-run: the commit adds host code used only under `HOS_SAMPLE_JOBS`.


# Tenth session (JOBS8, 2 December 2026): the lifter's register-file traffic in the hot translated code

Order: say exactly how much of the translated code's time is the guest register file going to and from memory (JOBS7 read 33 to 37 % of the player's job on stores), read how the lifter keeps registers, and cut the largest class behind a lifter option. Builds: jb7a (the control: the tip, JOBS7's host-only change, no lifter change), jb8a (the tip plus a first version of `A64_HOT_LOCALS=1`: crashed at boot, see 3), jb8b (the second version, the one measured). Samples of JOBS7 (`j7-s1`, Market, `j7-s2`, Field: executors only, 1 ms rounds, `HOS_SAMPLE_JOBS`), read with `E:\OOT\scratch-jobs\j8\cls.py` (local tools: a classifier of the instruction under each sampled address, using the build's map and `llvm-objdump`). Before the first commit of this session the suites were run on the tip `3654015a7` (the previous session's host sampler code): the Windows suite gave 601 passed, 4 failed, 65 skipped: the three known failures plus `tests/test_stack_commit.py`, which passes alone (it fails under the suite's load, as written in the brief); the Linux native test (`wsl`, `g++ -Werror`): ok. That commit broke nothing.

## 1. What the samples sit on (measured)

### Which instruction a sample belongs to

A sample is taken by suspending the thread; the address it reads is the instruction **after** the one that has not finished. JOBS7 (and JOBS2's table) read the instruction AT the address; reading the samples' top addresses in `f_801d99a0` shows that is one too late: the sample sits on a compare or on a store to the context that follows a byte or word load from the game's memory, i.e. on the instruction that comes right after the load, which is the instruction that waited. So the stores JOBS7 counted (33 to 37 %) are mostly the instruction after a stalled load. Both readings are given below, "the instruction before the sampled address" first (the one that waited; the better reading, an inference from the pattern above, not proven) and "the instruction at it" second (JOBS7's, the upper bound for stores).

### The classes

Shares of the running samples of the selection, `before / at`. "job" is the player's object of the actors' job 0x800b3ce0 (Market 5.2 M, Field 3.5 M weight), "all" is every sample of every executor. The host leaves (the native units, `obj`, the dispatcher: not translated code) are 9 to 10 % of the job and 20 to 26 % of "all", so shares of the translated code alone are a quarter higher in "all". Classes come from the instruction text in the build's disassembly: a context access is a memory operand off the context pointer (no index register, displacement below 0x400, base not the stack), a guest access is one with an index register (the guest base), a write mark is the byte store of 1 into `a64_dirty` and the shift and mask before it, the host stack is `rsp`-based.

| class | Market job | Field job | Market all | Field all |
|---|---:|---:|---:|---:|
| loads from guest memory | 29.2 / 6.5 | 23.9 / 6.1 | 31.5 / 5.9 | 23.6 / 5.3 |
| stores to guest memory | 1.9 / 1.6 | 1.4 / 1.8 | 2.0 / 1.5 | 2.4 / 1.9 |
| write marks | 1.3 / 0.5 | 1.2 / 0.8 | 1.5 / 1.3 | 1.5 / 1.6 |
| context: general registers, load | 6.9 / 4.9 | 7.7 / 4.5 | 4.9 / 3.5 | 5.2 / 3.6 |
| context: general registers, store | 4.1 / 19.6 | 4.1 / 16.5 | 2.6 / 19.0 | 2.6 / 14.0 |
| context: vector registers (load + store) | 2.0 / 4.1 | 2.8 / 3.8 | 2.3 / 3.4 | 2.2 / 3.1 |
| context: flags, FPCR/FPSR, other | 3.1 / 0.9 | 3.0 / 1.6 | 1.7 / 1.1 | 1.6 / 1.0 |
| loop polls | 1.9 / 0.3 | 1.9 / 0.5 | 2.1 / 0.3 | 2.2 / 0.3 |
| host stack: spills, reloads, pushes, pops | 6.6 / 7.0 | 6.4 / 6.8 | 6.3 / 5.4 | 6.8 / 5.5 |
| host globals and other memory | 1.7 / 1.1 | 1.9 / 1.0 | 1.4 / 0.6 | 1.6 / 0.6 |
| call / return / indirect jump glue | 0.0 / 0.4 | 0.3 / 0.1 | 0.3 / 0.2 | 0.3 / 0.2 |
| floating point and vector compute | 14.5 / 13.3 | 15.3 / 14.7 | 8.4 / 8.2 | 8.3 / 8.1 |
| integer, compare, branch | 16.9 / 29.9 | 19.2 / 31.0 | 13.1 / 27.9 | 13.9 / 27.2 |
| host leaf: floating-point helpers | 0.3 / 0.3 | 0.8 / 0.8 | 0.5 / 0.5 | 0.7 / 0.7 |
| host leaf: indirect-call lookup | 0.1 / 0.1 | 0.4 / 0.4 | 1.0 / 1.0 | 0.8 / 0.8 |
| host leaf: other (native units, handles, runtime) | 9.4 / 9.4 | 9.7 / 9.7 | 20.2 / 20.2 | 26.1 / 26.1 |
| **context traffic, all** | **16.1 / 29.5** | **17.6 / 26.3** | **11.5 / 27.0** | **11.5 / 21.8** |

What it says:

- **The traffic is the lifter's, and it is 12 to 18 % of the samples, not a third.** Context loads and stores together are 16.1 % (Market job) and 17.6 % (Field job) of the samples, 11.5 % of all executor samples (Market and Field), with the instruction that waited, and 29.5 % / 26.3 % (job) and 27.0 % / 21.8 % (all) with the instruction after it. Add the host stack (the compiler's spills and reloads of its own values, 6 to 7 %: 28,700 reloads in the 207,000 instructions of `f_801d99a0`, 24 % of them of one slot, the context pointer itself) and the write marks, polls and glue: 22 to 26 % (job, before). The old estimate of GAMECPU2 (at most 17 % of the samples are our additions, 5 % faster code at best) stands; JOBS7's 33 to 37 % came from reading the instruction after the stalled load.
- **Guest loads are the bound**: 29 % (Market job) and 24 % (Field job) of the job's samples, 31 % in `f_801d99a0`, as GAMECPU2 found (46 % of its Market sample; the executors' leaves in native units dilute it here).
- **Where it sits, per function** (job, Market, before / at; the five functions of the order; `f_804f5030` has no samples in the player's job, its column is over all executors):

| class (before / at) | 801d99a0 | 80168320 | 80162aa0 | 8003dac0 | 804f5030 |
|---|---:|---:|---:|---:|---:|
| share of the job's (804f5030: all) samples | 16.7 % | 9.6 % | 3.9 % | 3.0 % | 0.5 % |
| loads from guest memory | 40.6 / 8.2 | 23.0 / 4.2 | 18.2 / 1.9 | 8.3 / 5.2 | 12.3 / 5.5 |
| context, all | 26.5 / 32.3 | 10.7 / 31.1 | 8.9 / 25.9 | 14.5 / 17.2 | 17.8 / 21.3 |
|   of it general registers | 20.3 / 28.8 | 5.1 / 27.7 | 4.3 / 14.3 | 14.5 / 15.2 | 5.0 / 8.1 |
|   of it vector registers | 1.8 / 2.0 | 0.6 / 1.5 | 0.8 / 10.7 | 0.0 / 2.0 | 8.3 / 10.8 |
|   of it flags and others | 4.4 / 1.5 | 5.0 / 2.0 | 3.8 / 0.8 | 0.0 / 0.0 | 4.5 / 2.5 |
| host stack | 5.5 / 16.7 | 4.8 / 4.8 | 7.1 / 4.8 | 4.6 / 2.4 | 5.6 / 7.6 |
| floating point and vector compute | 12.2 / 10.1 | 36.2 / 31.7 | 28.8 / 26.0 | 39.6 / 34.6 | 26.9 / 18.2 |
| integer, compare, branch | 12.6 / 31.9 | 17.2 / 19.9 | 20.1 / 36.8 | 32.3 / 37.6 | 34.1 / 45.5 |

- **Most of it is not around calls.** Of the context loads and stores sampled in the job, 30 % (Market) and 32 % (Field) lie within 16 instructions of a call (in code order, in the sample's function) and about 70 % further from any call; counted on the instructions of `f_801d99a0` (static): 20 % of its 24,700 context loads and stores of general registers are within 12 instructions of one of its 5,010 calls. JOBS7's guess that the stores are "the lifter's register file traffic around calls" is not what the samples show: the compiler keeps a guest register in memory across branch merges and loops (it promotes a context field to a host register inside one straight stretch of code and writes it back at the next label), not only around calls.
- **Which registers.** The context loads of general registers are 6.9 % of the job; **x0 alone is 3.9 % (Market) and 4.3 % (Field)** (the result of the call that just returned, written by the callee's epilogue and read back by the caller: a store-to-load forward on the critical path of the next dependent load), x29 1.2 % in the Market (0.35 % in the Field); the other 29 registers share the remaining 1.8 to 2.7 %. The stores: x0 1.4 %, x9-x13 about 1.3 % together, the rest spread. So the dead-register stores of x9-x15 (JOBS2's "3.2 % of the instructions") are worth at most about 1.3 % of the samples; **the largest single item is the return value through memory (x0 and x29), about 5 % of the job**.
- Polls are 1.9 to 2.2 % of the job (a load of `c->poll` at every loop head); compiling `f_801d99a0` with no polls at all changes its count of context accesses by 4 % (17,261 to 16,580 loads, 18,933 to 18,857 stores), so the polls are not what makes the registers live in memory.
- Floating-point helpers (`a64_vfpx_*`, `recomp_fp_*`) are 0.3 to 0.8 % of the samples outside the physics families, the indirect-call lookup 0.1 to 1.0 %: not the lever.

The samples and the scripts are in `E:\OOT\scratch-jobs` (`j7-s1.samples.txt`, `j7-s2.samples.txt`, `j8\cls.py`, `j8\tab.py`, `j8\mdtab.py`).

## 2. How the lifter keeps registers (read in `engine/nx2` and `third_party/a64-kit/lift`)

The guest context `Ctx` is one struct: x0-x30 and SP (`x[32]`, bytes 0-0xff, SP at 0xf8), pc, the four flags as bytes `n z c v` (0x108-0x10b), the vector registers as `vreg[32][2]` (0x110-0x30f), the thread pointers, FPCR and FPSR (0x320, 0x328), the exclusive monitor, the thread and the poll word (0x358). Every lifted function is `void f_<addr>(Ctx *__restrict A64_NOESC c)`: the context is the only place a value can pass from a caller to a callee (arguments in x0-x7, the result in x0, x30 set before each call), a callee reads and writes it through the same pointer, and returns nothing.

There are two ways a function is written, chosen per function:

1. **Locals** (the default for the other 99.9 % of the code; `nx2/guest_locals.py`, the kit's `localize_regs`). The function's six most used general registers and SP become C locals loaded from the context at entry (`x8_ = c->x[8]`), all the vector registers it names become `v<N>_[2]` locals, the four flags become `uint8_t` locals; the other general registers stay `c->x[N]` accesses. The lifter's marks decide where the locals meet the context: before a call the dirty registers other than x9-x15 and x30 are stored (the callee may read them: arguments, and x19-x28 which it saves on its stack), after the call x0-x18, x30 and v0-v15 are loaded again (x19-x29 and SP are trusted to come back as they were; v16-v31 and the flags are dead at calls and returns by the Arm ABI), before a return the dirty registers but x9-x15 and v16-v31 are stored, around tail calls, indirect jumps, SVCs and traps everything is. A dead flag store (a flag no path reads before the next call or return) is dropped by `dead_flags`. The compiler then holds the locals in host registers (the 6 is the kit's measured optimum, 8 spills on x86-64).
2. **The context** (`no_local`): the function reads and writes `c->x[N]`, `c->vreg[N]`, `c->n` ... for every instruction. Which functions: those with code spliced in after an instruction (widescreen, jitter...), those whose code starts below their entry, those the text edits and the gates name (they match the text), **the hot functions** (`keep_hot`: the FP runs lifted as blocks by the shapes of the context text, and the PGO profile recorded on their control flow), and the functions a play list does not name. Here the compiler may keep a context field in a host register between two accesses because `c` is `restrict` and `A64_NOESC` (`nocapture`: the lifted code and the runtime's entry points never keep the pointer), which the 100,000-use capture limit (`RX_HOT_CAPTURE`) now lets it prove in the biggest functions; but there is no promotion of memory to registers across merges and loops (LLVM does that for allocas, not for what a pointer argument points to), so a register written in one stretch is stored, and read back after the next label; and every call `f(c)` must find the registers stored and may have changed any of them (the compiler cannot know which: x0-x7 are read, x19-x28 are saved, nothing is read of x9-x15 or the flags, but it sees only `c` passed), so before a call all pending stores are made and after it nothing is trusted.
3. **The floating-point helpers.** A scalar or vector FP instruction becomes a call of `a64_fpx_*`/`a64_vfpx_*` (inline fast path in the default build: `RECOMP_FPX` gate reads FPSR and FPCR, runs the operation on the host, tests the result's bits for the cases the host does differently, falls to the software body otherwise). It takes `c` (for FPSR/FPCR) and the operand bits and returns the result bits, which the lifted code stores into `c->vreg[N]`. In the hot functions the FP runs of two or more arithmetic instructions are one **block**: the registers the run reads are loaded from `c->vreg` into XMM values, the gate is read once, every op's keep test is accumulated in one mask, and the registers the run writes are stored to `c->vreg` only at the end when the mask is clean; if any lane fails, nothing was written and the original per-op code runs from the same state (`nx2/a64_block.py`, exact fallback). A block therefore reads and writes the context for every run (JOBS3: 16 vector registers a block in the cloth kernel, 68 ticks a block).
4. **Flags**: the four bytes, as locals in locals mode (stored only before tail calls, indirect jumps, SVCs and traps), in the context in context mode (a byte store of the flag after each compare: 3 to 5 % of the samples of `f_801d99a0` and `f_80168320`).
5. **Calls**: a direct call is `c->x[30] = <return address>; f(c);`; an indirect one is `A64_ICALL(c, target)`, a hash probe `a64_lookup` (0.1 to 1 % of the samples) unless the site is devirtualised to one usual target; a return is a plain `return`, with the result left in `c->x[0]`.
6. **Write marks**: every store through the guest base is followed by `a64_dirty[addr >> 12] = 1` for the first and last byte (grouped per function where the stores' base register is the same: `mark_groups`); stores through SP are not marked.

What stays in memory and why: with the context passed to every call, the result of a call and every register a callee may read live in memory at the call boundary whatever the compiler does; with 31 guest registers on 16 host registers, whatever the function keeps in the context across a merge is a memory access; and the host spills of the compiler (the context pointer's own reloads, the addresses of context fields it computed once at entry) come on top in a 200,000-instruction function.

## 3. The option: `A64_HOT_LOCALS=1` (lift time, off by default)

### What the samples chose, and what they did not

The classes above, largest first, with what each would take: the **result of a call through memory** (x0: 3.9 to 4.3 % of the job's samples, x29 up to 1.2 %) needs a return value that is not in the context: every lifted function, every host definition of a `f_<address>` (the 200 hooks, gates and units in `host/`) and every table of function pointers would change signature: not attempted, written below as the next step. **General registers kept in memory between two calls** (stores 4 %, loads about 3 % besides x0, and the host's reloads of the context pointer and of field addresses, 4 to 6 %) is what the kit's locals already remove for every other function of the game, at the price of the lifter's marks at calls and returns (above): the hot functions were left out of it for two reasons that are not about registers (the FP blocks and the PGO profile), so the cut is to give them the locals while keeping the two reasons. The dead stores of x9-x15 (JOBS2's 3.2 % of the instructions) are worth about 1.3 % of the samples and were left. Flags (1.7 % of "all", 3 to 5 % in two of the five functions) and vector registers (2 to 3 %) were left in the context: see below.

### What it does

`nx2/guest_locals.py`: with `A64_HOT_LOCALS=1` `keep_hot` no longer puts the hot functions into `no_local`; they stay in `plain1` (the instruction texts written without `vecfp.py`'s `if`, flags in the context). The functions that a text edit, a gate, a hook, a splice or a code-below-the-entry names (`keep_mentioned`, `keep_spliced`, `keep_entered_below`: put into `no_local` before) keep the context as before, so the gated functions' text and hashes, the hooks and the debugger's view of them are the same. What is different for the other hot functions, in the order the lift does it:

1. the function's text is written as before (plain1);
2. `hot_text` (the FPX helper names, the FP blocks, the native names: every pass that wraps it, `install_hot` captures the whole chain) is applied to the text **before** the registers are renamed: their shapes read `c->vreg[N]`, `c->x[N]` and the helpers' own names, which the renaming would hide; the lift's own later call of `hot_text` on that function leaves it alone (`_pre_hot`);
3. `localize_regs` (the kit's, with `nx2/nativefp.py`'s vector part) renames the function's six most used general registers and SP to locals, with the vector registers and the flags **left in the context** (the vector part's regex is switched off for the call, `local_flags` is off): `a64_fcmp32` and the blocks' commit write `c->n`, `c->z`, ... themselves, and a vector register held as a two-word local that the next block reads whole is a store-forwarding stall (measured with `tools/bench/lifter_mb.py --locals`: a Q load read by the next op 0.62 to 0.80 ns, a scalar FNEG read whole 0.55 to 0.84 ns; with the vector registers in the context both stay level), and `nx2/fastvec.py`'s two passes are off for the call (they change the control flow the profile was recorded on);
4. the marks the lifter wrote expand as for every function with locals: before a call the dirty registers but x9-x15 and x30 are stored (the callee may read x0-x7 and save x19-x28), after it x0-x18 and x30 are read again (x19-x29 and SP are trusted to come back unchanged), before a return and a tail call, an indirect jump, an SVC, a trap everything dirty is written back.

A first version (jb8a) gave the hot functions all of it, flags and vector registers included, and **crashed at boot in `f_80578250`** (a read at a sign-extended garbage address): the flags as locals were not what `a64_fcmp32(c, ...)` of the plain text writes (it writes the context's flags, `fz_` stayed stale) and `hot_text` found no shape after the renaming. The crash was seen on the four scenes' first run, one boot each. The second version above is the one tested below.

### Exactness: what is argued, what is run

- The transformation is the kit's own for the 99.9 % of the code that is not hot (the marks, the dirty sets, the ABI assumptions of x9-x15, x19-x29 and SP, v16-v31 and the flags are the ones every other function of the game has been running with since the locals were switched on); what is new is the order of the passes (the hot passes first), the context kept for the flags and the vector registers, and the fastvec passes off.
- A game-free test (`tools/bench/lifter_mb/lifter_mb.py --locals`): ten synthetic kernels (the scalar FP chain, a dot product, divide and multiply, a vector FNEG, load and store through guest memory, a Q load, the NavMesh crowd-step opening, the vec3 leaf, a chain with an FCMP, a dot product with FMLA by element) are lifted through the pipeline, once as the hot context text and once as the hot text with general registers as locals written back at the end; both compiled with the hot pieces' flags, run on the same registers and memory 100 times: **the whole Ctx and the guest memory are equal in all ten** (the check of `lifter_mb`'s driver, `memcmp` of the context and 64 bytes of memory). The kernels hold FP blocks, a compare that writes the flags and loads and stores, not calls: the calls' marks are the kit's.
- `tests/test_guest_locals.py` has a case for the option (which sets, which functions stay in the context, a bad value is refused).
- **gates and hashes**: no gated or hooked function is hot (the filter of the hot list), and a function that holds an address a gate names keeps its context (`keep_mentioned`); the gate lines of the lift's log (263 lines, 45 "NOT gated" which are the same 45 as in jb5a's) are the same as the last full lift's but for the chunk each function sits in. **No hash moved.**
- the debugger's and the crash handler's view: a hot function's registers are in locals between two calls, as every other function's are (the crash record of a function in the middle of a loop shows the context as of the last call or return, the stall dump of a spinning thread too: `hos_thread.c`'s comment says so for polls already); at a fault the access violation is taken by the host's handler from a host instruction (the commit-on-touch restarts it with the host registers intact). Indirect calls: `A64_ICALL(c, target)` and the call marks are the same as for any function with locals (the registers are stored before, x0-x18 read after).

## 4. What the build shows (jb8b against jb7a, same tree but for the option)

### The code (static, measured on the two builds' disassembly, `E:\OOT\scratch-jobs\j8\bincount.py`, `bincount_all.py`)

All 1,726 hot functions together (the ones the option touches: 1,724 of them have locals now but the 164 that the text edits name and the 16 + 26 spliced or entered below; in fact 1,534 functions changed size):

| | jb7a (context) | jb8b (`A64_HOT_LOCALS=1`) | change |
|---|---:|---:|---:|
| code bytes | 55,894,832 | 56,964,278 | +1.9 % |
| instructions | 11,365,737 | 11,506,741 | +1.2 % |
| context loads of general registers | 471,882 | 379,410 | -19.6 % |
| context stores of general registers | 658,240 | 525,777 | -20.1 % |
| host stack reloads | 382,477 | 512,255 | **+33.9 %** |
| host stack spills | 109,413 | 133,986 | +22.5 % |
| context loads / stores of vector registers | 184,939 / 213,170 | 183,438 / 207,635 | -0.8 % / -2.6 % |
| calls | 214,667 | 214,868 | 0 |

`f_801d99a0` alone: context general loads 10,932 to 10,054, stores 13,811 to 12,500 (-8 %, -9 %), stack reloads 28,691 to 29,928 (+4 %), instructions 207,265 to 206,208. `f_801d7ac0`: ctx loads 486 to 386, stores 711 to 548, stack reloads 150 to 471. `f_81a4a540`: ctx loads 1,053 to 923, stores 1,363 to 1,284, stack reloads 2,627 to 3,848. `f_80168320`, `f_8003dac0`, `f_804f5030`, `f_80162aa0` are in the context lists (an edit or a gate names them: the hot callees inlined into them changed in a few bytes) and did not change.

So what the compiler did with the six locals is what the kit's authors found for the rest of the game ("the compiler spills them and the syncs stay"): **about a fifth of the general-register context traffic of the hot code is gone and about a third more host-stack traffic came in its place**, with 1.2 % more instructions; 92,000 fewer context loads and 132,000 fewer stores, 130,000 more reloads and 24,000 more spills over the whole hot code, i.e. about 70,000 context and stack accesses fewer of 2.3 million, which is 3 % of those and nothing a frame would show. This is static (a count over the code, not weighted by how often each instruction runs).

### Exactness (measured)

- Gate lines of the lift: the 263 lines of the last full lift's (jb5a) and of jb8b's are the same but for the chunk each function was put in (and one "gated already" / "gated" of the lift's second run). **No gate hash moved.**
- Replay checks (`HL_MATH_CHECK=1`, every validated unit: the native result of each call compared with the translated function run for real, particles, registers and FPSR), jb8b, one 100 s run a scene with its save, `map:` line confirmed, no crash line, scripted and keyboard-deaf:

| scene (map line) | calls compared | mismatches | units |
|---|---:|---:|---:|
| Market (market-spin, market-mid; `Market_Child`) | 22,507,789 | **0** | 23 |
| Kakariko (castle-move, kakariko-village; `KakarikoVillage_Child`) | 19,249,170 | **0** | 23 |
| Kokiri village (kokiri-idle, kokiri-village; `KokiriForest_Child`) | 7,929,840 | **0** | 23 |
| Hyrule Field (hyrule-walk, hyrule-field; `HyruleField_Child`) | 7,054,542 | **0** | 23 |

(the largest count of each unit's last report over the threads, summed: affine 13.4 M in the Market, capsule 358,000 and collide1 78,600 there; the translated twin of a unit runs the hot callees of the cloth and solver code with the new text, which is where the FP blocks and the locals meet).
- Pictures (`RX_VK_SHOTS`, the shots folder created before the run; 10 to 14 each; the last one of each scene looked at): the Market (Link's cap, tunic, quiver and sheath, the villagers' skirts and vests, the awning, the sign), Kakariko (the camera against a rock, the village and its bell tower behind), Kokiri village (Link, Navi, the pond), Hyrule Field (grass, Link, the far plateau) look as in the earlier sessions' shots, nothing black, torn or missing. The arithmetic is vouched for by the replay checks and the synthetic kernels, not by pictures.
- A state hash: none defined. Two runs of the game differ in their threads' order, so a hash of guest memory at a point of the script is not reproducible; the nearest thing is the replay check (translated against native, equal bit for bit on 55 million calls).

### Cost (measured on this PC, speed lease, nothing else running)

`build/s5/ab_two.sh`'s pattern with the owner name jobs8 (`E:\OOT\scratch-jobs\ab8two.sh`): jb7a in slot c, jb8b in slot b, one warm-up run each, then A B A B A B, 110 s runs, scripted and keyboard-deaf, each with its save, `map:` lines confirmed; fps from 10 s after "play: began" (`present_trace.csv`); a 3-second job trace at 100 s (`jobphase.py`, `jobtrace.py`). The first two Market A/B tries of this session (slot leases, other agents' games and builds running beside: 6 to 118 fps in the same arm) are thrown away.

| | A, jb7a (context) | B, jb8b (`A64_HOT_LOCALS=1`) |
|---|---|---|
| Market fps, 3 rounds | 118.5 / 113.8 / 115.4 (mean 115.9) | 119.5 / 112.6 / 118.5 (mean 116.9, +0.9 %) |
| Market, the player's job start to end, us | 690 / 775 / 663 (median 690) | 668 / 653 / 634 (median 653, -5 %) |
| Market, the player waits for its cloth, us | 121 / 126 / 120 | 121 / 125 / 124 |
| Market, cloth phase 0x80166100 span, us | 732 / 884 / 722 | 770 / 763 / 705 |
| Market, main thread's event waits in the 3 s window, ms | 1,853 / 1,854 / 1,888 | 1,860 / 1,817 / 1,816 |
| Field fps, 3 rounds | 133.0 / 132.7 / 130.9 (mean 132.2) | 135.1 / 129.7 / 131.0 (mean 132.0, -0.2 %) |
| Field, the player's job, us | 584 / 600 / 594 (median 594) | 613 / 568 / 606 (median 606) |
| Field, the player waits for its cloth, us | 114 / 117 / 115 | 114 / 116 / 114 |
| Field, main thread's event waits in the 3 s window, ms | 1,449 / 1,489 / 1,401 | 1,389 / 1,356 / 1,386 |

What this says: **no measurable gain.** The fps pairs go +0.8, -1.1, +2.7 % (Market) and +1.6, -2.3, +0.1 % (Field), i.e. the noise of this PC at these settings (the same arm spans 113.8 to 118.5); the player's job is 5 % shorter in the Market in all three pairs (one A value, 775 us, is an outlier; without that pair the medians are 676 and 651) and the same in the Field; the cloth wait does not move; the main thread's waits are 1 to 9 % shorter in B in five of six pairs, which a gain of that size in the jobs would show as more frames, and the fps do not. It is what the static counts predict (about 3 % fewer context and stack accesses in the hot code, 1.2 % more instructions). I do not call it a gain, and I did not measure ticks a call of the five functions (no timer exists for functions that are not gated, and a gate would put the function in the context list): the job's span above is the measure of the functions' sum.

**The option stays off.** It is exact as far as the checks above go and not cheaper.

## 5. What is inferred, and what is next

Proven by a number I measured: the class table (from JOBS7's samples; the attribution to the instruction before the sampled address is an inference from the pattern, both readings are given); that the context traffic is 11.5 to 17.6 % of the samples with the instruction that waited (22 to 28 % with the host's spills, the marks, the polls, the glue), and 22 to 30 % with the instruction after it; that 70 % of the context traffic sampled is not near a call; that x0 is 3.9 to 4.3 % of the job's samples as context loads; the static effect of the option on all 1,726 hot functions; that the option moves the traffic to the host stack and does not change the fps or the job spans beyond the noise; exactness on 55 million replay-checked calls, ten synthetic kernels, the unchanged gate lines.

Inferred: that the instruction before the sampled address is the one that waited (so JOBS7's 33 to 37 % on stores is an artefact of reading the next instruction); that the x0 loads are store-forwarding latency on the critical path after each call; that a return value in a host register would remove most of the 4 % (not tried); that the host stack's reloads (28,700 in `f_801d99a0`, a quarter of them the context pointer) come from register pressure in 200,000-instruction functions.

**Next step (the one that the numbers point at).** The largest single measured item is not the registers kept in the context but the **result of a call going through the context** (x0 load after the call, 4 % of the player's job, 1.2 % more for x29 in the Market): a value stored by the callee's last instructions and read back by the caller's first, on the critical path of the next dependent load. The way to cut it exactly: lift every function as `uint64_t f_<addr>(Ctx *)` returning `c->x[0]` at each return (and as the callee's value at each tail call), and a call site in a hot function write `{ uint64_t _r = f(c); c->x[0] = _r; }` so that the compiler forwards `_r` to the loads that follow instead of reading the context; the callers through function pointers (`A64Fn`) ignore the value. It touches every definition of a `f_<address>` that the host writes by hand (`a64_hooks.c`, the gates of `hl_gates.py`, the units' fall-throughs): they must return `c->x[0]` too, so the first piece is a census of them (`grep "void f_8" engine/host`, the generated hook and gate files) and a lift check that stops when one declared `uint64_t` is defined `void`. A cheaper test before that: in one hot function (`f_801d99a0`), generate the second entry by hand and count the x0 loads in the disassembly; then the player's job span, interleaved, as above (3 pairs a side, speed lease). Polls (1.9 to 2.2 % of the job: a load and a test at every loop head) are the other measured class that nothing yet cuts; the experiment that moved them to back-edges (`docs/tickets/SPRINT-4.md`) lost fps on a profile recorded on the other placement, so it needs a profile recorded on the new code first.


# Eleventh session (CLOTH-L1, 3 December 2026, laptop): what is left of the cloth step, measured; the prologue callees and the libm sine native

Order: measurement first, a unit only where it pays. Laptop (Ryzen 7 5700U), builds cl1 to cl7, Market (`market-mid`, `market-spin`, `Market_Child` confirmed), this laptop's own lift (the lifted text of the cloth step's functions, and so the hashes of their timer gates, differ from the ones JOBS3 recorded: the gates' hashes in `hl_math.c` are now this tip's lift's). The units and their proofs are physics-loops.md 38; the numbers and the method are summarised here.

1. **Mode 1's 9,900 ticks, split** (part timers in the driver, 69,000 calls, 36.2 candidates a call): the native loops 77 %, allocations 5.6 %, the candidate box 0x81b507e0 4.7 %, the candidate scan 4.0 %, the end points 3.1 %, the key 0x81b37f00 2.0 %, the rest 3.6 %. The callees do not carry it. Unit `cprolog` (the box on the capsule's end-point code and `Block` min / max, the key as two look-ups) is exact on 157,601 .. 31,592 replayed calls (0 mismatches) and makes mode 0 **0.93** (6,596 -> 6,149), mode 1 neutral (11,530 -> 11,535): a small unit, the box's time is the first touch of memory (137 ticks warm, 530 in the game). **The loops (9,000+ ticks, a candidate costs 255) are the lead**: the "clean" operations (26) skip the NaN and subnormal tests where the operands are known clean.
2. **Skinning 0x81db9a40** (9.3 % of the player's root, 27,100 ticks a call, 3.35 calls a root): measured, **not made native**. Half of it is one call, **0x81cdff40, a vertex-skinning kernel** (4.1 % of the root, 12,100 ticks; 4,780 lifted lines, 146 floating-point blocks, no call, sixteen vertices to the iteration through a 3 KB stack area: lanes, not loads), the rest is a per-bone matrix step in vector blocks (about twenty a call, 222 ticks each, 140 lifted lines each) and thread-local lookups. A native 0x81cdff40 at the capsule's ratio (0.2) would save about 3 % of the player's root; it is a whole session of reading (the capsule leaf's was) and is the next step.
3. **Integrate operator 0x8003dac0** (11.2 % of the root, 32,900 ticks a call): instruction-level profile (a local script puts counters and rdtsc at the labels and call sites of the lifted text, restored byte for byte): one loop of 800 lifted lines an iteration (25 entries a call) holds 91 % of the lines and has five calls an iteration; **the one call that is pure arithmetic is 0x85751760, the libm sine (22 % of the function's ticks)**. Unit `sinf`: exact on 5.2 to 6.2 million replayed calls a scene (0 mismatches, 0 FPSR differences), makes the call 0.64 of its ticks (183 -> 117 with the timer's own 55 on both sides), native by default. The loop itself is scalar code with four more calls: not a candidate.

Not done: the skinning kernel 0x81cdff40; mode 1's loops on the clean operations; the per-bone step of skinning.


# Twelfth session (JOBS10, 3 December 2026): the skinning kernel `0x81cdff40` native

Order: the cloth step's leftovers, the vertex-skinning kernel first. Builds: jb10a (the unit, lift made here with `-Lift`, the repository's hot list and profile), jb10b (diagnostics), jb10c (a variant that flushes tiny results natively, not kept), jb10d (the shipped form). Market (`market-mid`, `market-spin`, `Market_Child` confirmed in every run), this PC, every game run through a slot lease under the owner name `jobs10`, keyboard-deaf, with its save. The unit and its proofs are physics-loops.md 39; the numbers are summarised here.

1. **What the kernel is.** Not a vertex skinner: a batch of 4x4 matrix products. For each of n matrices (the count comes in the low 20 bits of w4: groups of sixteen and a tail) it multiplies the matrix by the palette matrix its 16-bit index names, then by one post matrix, and stores the result (64 bytes). The product is the affine one (the left matrix's fourth column is not read), every lane of a row is computed, each operation is a single-precision product or sum with its own rounding, no fused multiply-add. The sixteen-matrix body and the one-at-a-time tail compute the same formula: the lifted text of the body was evaluated symbolically (a local script; 64 output rows of 64 reduce to the formula) and the replay check is the proof against the instruction stream. The function is called 3.3 times a root of the player's cloth step, 9.2 matrices a call (calls of 1 to 63 matrices; the Market's mix: 4 to 7 matrices 55 % of the calls).
2. **The unit `skin`** (`hl/math/Skin.h`, `Skin.cpp`; driver `run_skin` in `hl_math.c`; `HL_MATH_SKIN=0` declines every call for A / B). Exact: **812,650 calls replayed on the four scenes with their saves, 781,564 compared, 0 mismatches, 0 FPSR differences** (39.3), the final form again in the four scenes (below). Cheaper: **6,209 -> 3,182 ticks a call (0.51)**, three runs a side interleaved, the calls it answers 2,793 (39.4). **Native by default.**
3. **What it declines, and what was measured and not kept.** 4.9 % of the calls (a rotation whose cosine is 1e-15 instead of zero: its products fall below the smallest normal number, which the guest flushes to zero under FZ on a slow path: about 10,000 ticks a call in the translation, the same after a declined native attempt). Doing the flush natively was exact on 873,507 replayed calls (build jb10c: 0 declined, 0 mismatches, 0 FPSR differences, UFC set as the guest does) but **10,170 ticks a call, dearer than the translation's 6,200**: the SIMD form with a select and a flag in every operation is 7 times slower than the plain form (247 against 33 ns a matrix in a micro-benchmark), and the scalar form is no cheaper than the translation. Not kept; the next version would decide the flush once per block.
4. **Job-marked traces** (jb10a, interleaved A B A B A B, A `HL_MATH_SKIN=0`, B default, Market, 2,280 to 2,336 draws a frame in all six runs, so play; `tools/bench/jobphase.py`, 3-second traces at 95 s): longest cloth runner A **211.5 / 225.2 / 229.2** us, B **221.2 / 212.3 / 210.0** (medians 225.2 and 212.3; the three pairs give +10, -13, -19 us); the player's wait for its cloth A 116.3 / 117.9 / 121.9, B 116.4 / 113.7 / 109.9 us (medians 117.9 and 113.7). **No effect proven**: what the unit saves is about 3,000 ticks a call, 3.3 calls a root, about 10,000 ticks (about 2 to 3 us at this PC's tick rate, 1.4 % of the player's root of 723,000 ticks), under the traces' own noise (the runs of one side differ by 18 us). The saving is real in ticks and a few microseconds in the runner.
5. **Pictures** (jb10a, one run a scene, `RX_VK_SHOTS` every 1,200 frames, the shots folder made before the run; `map:` lines confirmed Market_Child, KakarikoVillage_Child, KokiriForest_Child, HyruleField_Child; draws a frame 2,266 / 859 / 1,600 / 1,571): in the Market's last shot Link's cap hangs back over his shoulder with its point, the tunic's hem and the belt and sheath sit normally, the two women's blouses, vests and long skirts are whole and in place, the stall's awning is not torn; in Kokiri Link seen from behind, cap over the back, tunic hem and shield in place; nothing black, missing or stretched. Kakariko's and the Field's shots were taken and not opened.
6. **Gate hashes.** The mkg log of jb10a (lift made here, `-Lift`, the gamecpu worktree's hot list and profile): `f_81cdff40 in code_hot_7.c: gated`; **48** `NOT gated` lines, as before this session. The later builds (jb10b to jb10d) re-compiled the host and native code without lifting again: the lifted text and so every hash are those of jb10a.

**Not done**: mode 1's native loops (item 2 of the order: the 9,000 ticks of its two push loops; the lead stays the "clean" operations of physics-loops.md 26 on lanes 0 to 2 with the fourth lane's NaN handled apart; each of its operations is today a plain `Block` operation that carries NaN, about 25 of them to a sample point); the per-bone matrix step of skinning (about twenty vector blocks of 222 ticks a call).


# Thirteenth session (JOBS11, 3 December 2026): collide mode 1's push loops on the clean operations

Order: item 2 of the twelfth session's list, the 9,900 ticks of mode 1's native loops. Builds: jb11a (first form, fourth lane assumed a NaN), jb11b (counters for why the clean form is not taken), jb11c (the shipped form; host-only changes, no lift), jb11d (a lift made here for the gate lines). Market and the three other scenes, this PC, every game run through a slot lease under the owner name `jobs11`, keyboard-deaf, with its save, `map:` lines confirmed. The unit and its proofs are physics-loops.md 40.

1. **Where the loops' time goes (measured).** Of a mode 1 call's 9,700 ticks the driver's loops part is 8,000 (36.2 candidates a call, about 220 ticks a candidate); the guest allocations and frees 395, the candidate box 375, the end points 327, the candidate scan 200 stay as they were. In a standalone loop on warm data the undo log is under 3 % of the loops; the rest is the per-sample arithmetic (a dependent chain of about twenty operations, each a plain `Block` operation with NaN, subnormal and finite tests).
2. **A correction.** The particles' fourth lane is the number 1.0 for most particles and a quiet NaN for a few, not "a quiet NaN" for all (the first form of the clean path, jb11a, assumed the NaN and was taken on 14 % of the calls in the Market, 0 % in Kokiri; measured through a counter of the reason, jb11b). The clean form takes a candidate by the class of its fourth lane (live finite, or quiet NaN of any payload) and gives the rest to the plain form (physics-loops.md 40.1).
3. **The unit.** `collide1`'s two loops on the clean operations of physics-loops.md 26 with the plain form as the exact fallback. **Exact**: the committed twin test (clean against plain, 9,000 random calls with every kind of fourth lane and special value, 0 differences) and the replay check on the four scenes with their saves (jb11c): 121,889 (Market), 207,642 (Kakariko), 331,107 (Kokiri village), 308,964 (Hyrule Field) calls compared, **0 mismatches, 0 FPSR differences, nothing declined**, the clean form answering all but 30 / 12 / 18 / 4. **Cheaper**: a mode 1 call **9,769 -> 6,433 ticks (0.66)**, its loops 8,050 -> 4,800 (0.60), three runs a side interleaved, lower in every pair. **Native by default**; `HL_MATH_COLLIDE1_PLAIN=1` gives the plain form back for A / B.
4. **Not measured here**: job-marked traces and fps (the order: no fps; the saving is about 3,300 ticks on each of 232,000 calls a Market run, 0.77 G ticks, spread over the cloth runners: it is for the PC 3050's request to say what the frame sees).
5. **Gate hashes.** No lift change: jb11d is a build with a lift made here (`-Lift`, this worktree's hot list and profile) of the committed tree. Its mkg log: `f_81b5a3c0 in code_hot.c: gated` (and `code_hot_2.c: gated already`), `f_81b8c000 ... gated`, `f_81cdff40 in code_hot_7.c: gated`; **48** `NOT gated` lines, and that list of 48 is byte for byte the one of jb10a's log (same checksum). jb11a to jb11c were host-only builds without a lift (their logs hold no gate lines: the gates are idempotent).

**Not done**: the rest of the 6,400 ticks of a mode 1 call: the loops' dependent chain (4,800: four samples across the lanes was not tried; each sample depends on the particle the last push moved, so only the weights of one entry could share a block), the candidate box (375) and the end points (327), the guest allocations and frees (395), the scan (200).


# Fourteenth session (JOBS12, 3 December 2026): the physics driver job, profiled, and what is in its queue

Order: nobody had profiled the serial job that posts each of the two physics task graphs of a frame (job function `0x80048090`, running `0x803749e0` > `0x8037adc0` > `0x804f5030`); say what it does per body, what its time sits on, why the second costs more, and cut what is redundant, independent or arithmetic, exactly. **Result: the table below; nothing cut, nothing switched on.** The one measurement that points at a cut (about half the driven bodies are already at their target) cannot be proven exact with what exists here: the next step says what is needed. Builds: jb12a / jb12b (probe hooks with a wrong, then the right hash), jb12c to jb12f (the same tree, host changes only, no lift after jb12b; jb12b's lift is `-Block -Lift -Pgo profile/hookshot_pieces.prof` of this tree). Samples: jb11d (the tip), executors only, 1 ms rounds (`HOS_SAMPLE_JOBS`, `HOS_SAMPLE_ONLY=BaseProcExecutor`), 150 s (Market) and 60 s (Field) of sampling. Traces and the probe: this PC (7800X3D), scripted runs with their saves, `map:` lines checked (`Market_Child`, `HyruleField_Child`), draws a frame 2,300 to 2,500 and 1,700 to 1,900 (play).

## 0. What `0x80048090` is

It is not the driver: it is the job entry of many objects (the sampler's job mark `#80048090:<object>` has 40 or more objects, the generic runner `0x80049280` and its callees among them). The driver is the one object whose stack holds `0x803749e0`: 828 samples (Market) and 810 (Field), 39 % and 41 % of all samples of job function `0x80048090`, 1.9 % and 2.7 % of every running executor sample. The same object runs both graphs of a frame (two instances, about 1.0 to 1.5 ms apart).

## 1. The tree (measured: sampler, inclusive shares of the driver's samples)

| | Market (828) | Field (810) |
|---|---:|---:|
| `0x8037adc0`: drains the queues of controllers waiting for a body update | 72.5 % | 43.2 % |
| of it `0x804f5030` (one body's update, called once per controller popped) | 56.3 % | 31.9 % |
| `0x804f5030` itself (self) | 22.1 % | 14.4 % |
| its callee `0x817d0200` (a Havok routine; 119 / 81 samples; with its callee `0x817da900` 7.2 % in the Market) | 14.4 % | 10.0 % |
| its callee `0x8014aad0` (floating point with the exact 64-bit fused helpers, 5 callees, locks) | 7.0 % | 4.0 % |
| the SDK mutex lock / unlock under it (`0x851047f0` / `0x851048a0`, 14 pairs in the function) | 4.8 % | about 1 % |
| `0x803799c0` (the per-world write-back of the previous step: `next_center_of_mass_local`) | 11.7 % | 38.3 % |
| of it `0x803798c0` (a loop over every entry of a list, see 3) | 8.2 % | 6.9 % |
| `0x80372000` (the collide task generation: `0x80372ad4`, `0x817ee880`, `0x819923b8`) | 14.0 % | 16.4 % |

Where the samples sit (instruction at the sampled address, `ipc.py`, 808 classified in the Market): `0x804f5030` has 183 samples over 176 distinct addresses (the best ten hold 9 %), of which 23 % register moves, 13 % compares, 13 % branches, 13 % integer arithmetic, 10 % loads, 9 % stores, 5.5 % floating point or vector arithmetic: it is a flag-dispatching function (about fifteen paths chosen by the bits of the controller's word at +256), not an arithmetic one. The whole job: stores 21.5 %, integer arithmetic 20 %, register moves 14.5 %, loads 11 %, compares 11 %, floating point 4.6 % (the store share is the lifter's register-file traffic after a load: JOBS8's reading). The indirect calls under `0x804f5030` (48 sites) land in `0x817d0200` and the Havok routines below it, in `0x8014aad0`, `0x804f2620` (2.9 %), `0x804f8660` (1.8 %), `0x8574aad0`, `0x80159d80`: no one holds more than 15 %.

## 2. What it does, and how many bodies (measured: the probe `HL_DRV_PROBE`)

`0x8037adc0` pops controllers from queues in the world object (lists at +1032 and +896, popped by `0x838d8b30`), and for each one takes the owner's lock (+56), calls `0x804f5030(controller, owner)` and unlocks. A controller is a record with a word of request flags at +256 and, for a driven body, a target (three floats at +60) which the update drives the owner's body to; the owner's flags are at +112, its position at +0x8c, +0x9c, +0xac. The queue holds only the controllers the game asked an update of this step. The probe (host/hl_math.c, a lift hook on `0x8037adc0` and `0x803798c0`) stamps the heads of the loops (clock, thread) and the controller's words; 2.1 M records (20 s) in the Market, 1.3 M (25 s) in the Field, 2,100 and 3,470 frames; one burst of hits is one call.

| per frame, this PC | Market, first graph | Market, second | Field, first | Field, second |
|---|---:|---:|---:|---:|
| the job's span (trace, 343 / 415 frames), median (p10 to p90) | 131 us (111 to 169) | 276 us (241 to 384) | 109 us (97 to 132) | 123 us (104 to 166) |
| controllers popped (bodies), median | 39 | 117 | 17 | 27 |
| time between two bodies' loop heads, mean (median) | 1.77 us (1.3) | 1.97 us (1.7) | 1.79 us (1.2) | 2.46 us (2.1) |
| bodies' share of the span (bodies x mean / span) | 63 % | 81 % | 34 % | 62 % |
| entries walked by `0x803798c0` (0.09 us each) | 215 (21 us) | 466 (40 us) | 111 (10 us) | 168 (12 us) |
| gap between the two graphs of a frame | 1.49 ms | | 1.01 ms | |

- **Cost of a body**: 1.8 to 2.5 us on average here (about 8,000 cycles), 80 % under 5 us in the Market's second graph, 3 % over 20 us (59 of 323,000 over 50 us): no long tail, a cheap body repeated.
- **Why the second graph costs more** (Market, where it is 2.1 times the first on this PC, as on the 3050): it pops three times the bodies, 117 against 39; in the Field it pops 27 against 17 and costs 1.1 times. The second graph is a fixed set: 99.0 % (Market) and 94 % (Field) of its controllers were in the previous frame's second graph, 118 and 38 distinct controllers all along, and **none of them is in the first graph of the same frame**. Their request words are 0x380 (bits 7, 8, 9) in 96 % and 99 % of the pops: a body driven to a target every frame (kinematic bodies: the game moves them and Havok is told where). The first graph's mix: bit 7 alone 43 % (50 % Field), bits 7 to 9 39 % (30 %), bits 7 and 8 11 % (10 %).
- **The driven bodies' targets** (probe, the controller's target against the owner's position, raw bits, bit 7 pops: 325,608 in the Market, 121,923 in the Field): for the persistent set (0x380) the target equals the body's position bit for bit in **61 % (Market) and 60 % (Field)** of the pops, within 1e-3 in 70 % and 78 %; the target equals the same controller's previous target in 31 % and 22 %. For bit 7 alone (the first graph's other bodies) the target never equals the position. As a share of all bit 7 pops: 53 % (Market), 39 % (Field) already at their target when popped.

## 3. The three orders

- **(a) Redundant work: not cut; the candidate is found, the exactness proof is not possible with the tools that exist.** About half of the pops are of bodies already at their target (up to 53 % of the Market's, about 160 us of the 400 us a frame here, so up to 0.4 ms of the 1.1 ms on the 3050: an upper bound, inferred, and only if such an update writes nothing different). Skipping is exact only when every byte written is what is already there. `0x804f5030` on the driven path also locks, calls virtual functions on the Havok body and the world (which may append to lists or set a moved mark even for an equal pose: not read), and clears bits in the controller's word; nothing here records the bytes a translated call writes (`A64_MARK` marks a page, after the store, with no old value). So no skip was written and no check mode: a check would have nothing to compare. The entries of `0x803798c0` (215 + 466 a frame, 0.09 us each, 61 us a frame in the Market, 22 in the Field: 15 % of the job there) are a second candidate: per entry the loop reads two words, clears them when they are not zero, stores a byte (+197) and clears two words (+152, +156) when set (read from the lift, not run); how often an entry actually changes is not measured, and the same check would be needed (a store of an equal value is exact in memory, but its page mark would go). Not written.
- **(b) Parallel loop: not started, the table says it is not independent.** Every body takes its owner's lock (14 lock sites in `0x804f5030`), calls Havok virtuals on shared structures and is popped from one queue by a lock-free pop; the 118 persistent controllers are the game's own set but their updates write into the one Havok world. The job is 63 to 81 % bodies in the Market, and the two graphs are 1.0 to 1.5 ms apart with the actor jobs between them reading what the first wrote (the pilot's write-set study).
- **(c) A native form: not worth it.** The self time is 22 % of the job in a function of 5,938 lines whose samples are flat over 176 addresses and are control flow; the two arithmetic callees are 7 % (`0x8014aad0`) and 14 % (`0x817d0200` with `0x817da900`) of the Market's job, 28 and 58 us a frame here at most, and a native twin of either would save about half: 0.1 ms on the 3050 at best for two units with Havok internals not read. Not started.

## 4. Not measured / not proven

- Measured here: the sampler tree, the probe (counts, spacing of loop heads, the controllers' flags and targets), the job spans. Inferred: the 3050's figures (357 / 730 us there against 131 / 276 here, the same ratio of two in the Market), that a body at its target does nothing different, the bound on the saving.
- No fps and no interleaved A/B: nothing in the game's behaviour changed (the probe only reads; the hook is a call after a label, the records are written once at the end of the window). The Windows suite and the Linux native test ran on the commit (below).
- Gate hashes: no gate was added or moved. The probe hooks (`0x8037adc0` e8c180fb186fe302, `0x803798c0` d5fd6de39ba986ef) are the hashes of the lift of this tree with `-Block -Lift -Pgo profile/hookshot_pieces.prof` (the text of the whole hot file before it is split: `code_hot.c.whole`); jb12b's lift gave 48 `NOT gated` lines (the same as jb11d), jb12c and later reused it. A lift of another configuration finds them "not hooked" and the probe stays silent.

## 5. Next step

The exact cut needs a way to see what a body's update writes. The cheapest is a check build of the runtime: `A64_STORE_LOG=1` (a lift-independent change of `nx2/rtgen.py`'s store helpers, compiled in only for a check build, a thread-local list of (address, size, old bytes) kept while a host flag is set) and a check switch in the new host unit that, for a driven body already at its target, runs the translated update on the real state with the log on, and reports the bytes whose value changed, by body and by field (controller word, owner flags, Havok body and motion, world lists). If every byte is unchanged over the four scenes with their saves, the skip is exact (still to keep: the call's lock and flag clears); if bytes change, they name the writes to keep. The probe stays (`HL_DRV_PROBE=<file> HL_DRV_PROBE_FROM_S=70 HL_DRV_PROBE_LEN_S=25`; its readers are in the session's scratch, E:\OOT\scratch-jobs12: `drvprobe.py`, `flags.py`, `moved.py`, `drvspan.py`).


# Fifteenth session (JOBS13, 3 December 2026): what the physics driver's body update writes when the body is already at its target

Order: JOBS12's next step: a store log for a CHECK build, then say which bytes the update `0x804f5030(controller, owner)` changes for a driven body whose target equals its position bit for bit, and cut it if nothing but bookkeeping changes. **Result: the log and the check are written and measured on the four scenes; the update DOES change real state in 1 % to 46 % of those calls, so no skip is written.** Builds: jb13a (the check build with a lift made here: `-Block -Lift -Pgo profile/hookshot_pieces.prof`, `RX_STORE_LOG=1`), jb13b and jb13c (host-only changes of the same lift). Runs: this PC, scripted, keyboard-deaf, every run through a slot lease under the owner name `jobs13`, with its save, `map:` lines checked (Market_Child, KokiriForest_Child, HyruleField_Child, KakarikoVillage_Child), 120 s each, the check reports every 10 s (cumulative; the last report is read).

## 1. The store log (a check build only)

- `nx2/rtgen.py`: the eight store helpers of the runtime header (`recomp_store8/16/32/64` and their `_sp` forms; the pair stores call the `_sp` ones) call `A64_SLOG(address, size, value)` before they write. With `-DA64_STORE_LOG` (build.py, `RX_STORE_LOG=1`) it keeps (address, size, old bytes, new bytes) in a per-thread list while the thread's flag `a64_slog_on` is set (host/hl_storelog.c); without it the macro is `((void)0)`.
- **A normal build is unchanged.** The lifter is not touched (the lifted text does not contain the macro: it is in the helpers). The preprocessed runtime header of the old and the new `rtgen.py`, with the macro off, are identical once the `((void)0);` the macro leaves are removed (`clang -E -P` on a file that includes `a64.h`, same flags: diff empty). The gate on `0x804f5030` is a new `HL_CHECK_GATE`, which `nx2/hl_gates.py` asks for only when `RX_STORE_LOG=1`: a normal lift has no line for it. In jb13a's mkg log the `NOT gated` lines are the same 48 as jb12b's plus one line for `f_804f5030` in `code_hot.c`, which is the whole-file stage (its text hashes `4800f868b7ca20c0` before the file is split); in the split piece `code_hot_6.c` it is `gated` (hash `c502d681942b9169`, the one JOBS12 recorded for the drive hook of the same function, which is also `hooked`).
- Not logged: bytes the host writes itself (the SDK mutex lock and unlock the update calls, host natives) and atomic read-modify-write operations. The log keeps 16,384 stores a call (no call overflowed: 0 overflow calls in all four scenes).

## 2. The check (`HL_STORE_CHECK=1`, `HL_STORE_CHECK_EVERY=<n>`)

For a controller with bit 7 of its word (+256) whose three target floats (+60, +64, +68) equal the owner's position words (+0x8c, +0x9c, +0xac) bit for bit, the gate runs the translated update with the log on (the pop, the lock and the rest of the driver are untouched) and then takes every byte whose LAST value is not its FIRST (a net change; a lock taken and released, or a value changed and restored, nets nothing). Bytes are classed by where they lie: the controller record, the owner record (each 0x400 bytes), the objects those point to (words of the first 0x200 / 0x400 bytes that look like heap pointers, one more level down), the call's own stack frame, and "other" (reported by 64 KB block). Stores are counted by whether the value written was the one there.

## 3. The table (measured)

Calls with the target equal to the position, by the request word's bits 7 to 9; "no net change" means no byte outside the call's own stack has a last value different from its first. `owner != x1` was 0 everywhere (the owner is the second argument).

| scene | flags 0x380: calls | no net change | calls with a net change | net-changed bytes | bit 7 alone / other: calls | no net change |
|---|---:|---:|---:|---:|---:|---:|
| Market (market-spin) | 606,044 | 523,234 (86.3 %) | 82,810 (13.7 %) | 902,540 | 3,814 | 1,333 (35 %) |
| Kokiri (kokiri-idle) | 65,825 | 64,953 (98.7 %) | 872 (1.3 %) | 21,009 | 363 | 160 (44 %) |
| Hyrule Field (hyrule-walk) | 102,262 | 69,136 (67.6 %) | 33,126 (32.4 %) | 654,833 | 99 | 36 (36 %) |
| Kakariko (castle-move) | 181,129 | 98,453 (54.4 %) | 82,676 (45.6 %) | 1,101,390 | 1,950 | 1,233 (63 %) |

By field, over the four scenes:

- **The controller record: nothing changes.** Its only stores are same-value stores (+0xe0: 38 stores in the Market, 0 net). The controller's request word is not cleared by the update in these calls.
- **The owner's flags (+112): no store at all** in the rows reported.
- **The owner's pose (+0x80 to +0xd8: the matrix words and the position the target was compared with): rewritten in 3 stores a call, mostly with the same value, but changed in a small number of calls** (Market 1 to 2 calls each, Hyrule 2 to 4, Kakariko 3 to 6): the last bit of a float or a sign of zero (for example 0x3d377631 to 0x3d377632, 0x80000000bf49484e): a recomputed transform that differs from the stored one by an ulp. A skip would keep the older value: not exact.
- **The owner's +0xe8 / +0xf0 words** (44 to 312 stores a scene, almost all same value; net 3 to 58 calls: a flag word, for example 0 to 0x80000000) and **the list links at +0x188, +0x190, +0x1a0** (Market: 16 stores, all different, net in 64 to 68 calls, values pointer to 0): bookkeeping that does change, in a few calls.
- **Everything else (99.96 % of the net-changed bytes, 902,180 of 902,540 in the Market): objects that are not reachable within two pointer levels of the controller or the owner**, written in the same words call after call (for example one word changed in 38,399 calls of the Market, 5,800 stores of 8 bytes of float pairs of the order 1e-5 with sign flips, which read as velocities or corrections of the body's motion; one byte array of 0x02 / 0x03 values changed in 19,937 calls). They are the Havok body and motion, and world arrays: the log does not name them (the map was not read: nothing of the game is copied here), but they are real state that the next step of the world reads.

## 4. Verdict, and what is not known

- **No skip is written.** The condition "target equals position" does not make the update a no-op: it leaves the call with nothing to change in 86 % (Market), 99 % (Kokiri), 68 % (Hyrule) and 54 % (Kakariko) of its calls, and in the rest it writes state of the Havok body and motion. A skip would be exact only for a condition that separates the two groups; JOBS13 did not find one (not measured: whether the previous step's velocity words, or the owner's +0xe8 flag, predict it).
- **Not proven, only measured**: the log sees guest stores through the lifted helpers; native units called inside the update (the arithmetic gates of the physics work, off by default for this function) and host natives are not in it. The 14 % to 46 % of calls with a net change is therefore a lower bound of "calls that write something".
- **Smallest exact change that would remain**: a skip guarded by a second predicate read from the pre-state (for example the body's motion velocity words equal to zero, to be read from the Havok object the owner points to; the log's "other" rows give its address for each scene) with the same check run again; the saving of the 86 % case in the Market would be about 0.3 ms a frame on the 3050 at best (JOBS12's bound times the share).
- **Not done** (the rest of the order): the skip, its two-way check, the job-marked traces and the pictures: they only make sense after a skip is exact. Default of every switch: off (`HL_STORE_CHECK` needs the check build and the variable).
- Cost: the check build is slower (a log on every store of one call in 20 000, plus the classification); no figure is quoted. The normal build is the one that ships: no cost, see 1.

## 5. Next step

Find the predicate: in the check, also keep, before each call, the words the "other" rows lie in, and print the pre-state of the owner's motion (velocity words) for calls with and without a net change; if "velocity words all zero" (or the owner's +0xe8 flag) separates the groups in the four scenes with zero exceptions, write the skip behind a switch with the lock, the pop and the bookkeeping of section 3 reproduced, and the two-way check. Otherwise drop the idea: the update is not redundant.

# Sixteenth session (SCHED1, 4 December 2026): what the 9-fence graph's results are for, and a switch that detaches the last stage

Order: rebuild the frame's scheduling with dependencies per job, first the jobs nobody waits for: the 9-fence graph's `0x800b73d0` actor jobs (61 objects in the Market), which the main thread waits for at lr `0x802ead44`. Builds s1a, s1b (host and native bridge changes only: no lift). Four scenes with their saves (Market `market-spin`/`market-mid`, Kakariko `castle-move`/`kakariko-village`, Kokiri `kokiri-idle`/`kokiri-village`, Hyrule Field `hyrule-walk`/`hyrule-field`; `map:` lines confirmed in every run: Market_Child, KakarikoVillage_Child, KokiriForest_Child, HyruleField_Child), this PC, every run through a slot lease under the owner name sched1, keyboard-deaf, one warm-up pair per build (a new build name starts with a cold pipeline cache: its first runs draw 20 to 50 draws a frame and are not play: discarded). No game code is quoted. The merge of origin/main (34e532ec2) passed both suites (Windows 604 passed, the 3 expected failures; WSL 659 passed, the 4 known failures) and was pushed first.

## 1. Where the 9-fence graph stands in the frame (measured, job traces of earlier runs, Market, 12 cycles)

The order in time is: the 24-fence frame graph (actors, cloth, late actors, tail) of frame n, the module job `0x83b001c0` (the 9-fence graph, each thread that runs an instance starts its core's executor and waits for the graph's end: `Stages::last_stage`), the gfx recording jobs `0x80083960`, then frame n+1 (frame-start graph, physics graph A, the 24-fence graph again). From the end of the 9-fence graph to the first job of each later reader: `0x80083960` 0.5 ms (median, p10 0.40, p90 0.76), the physics driver `0x80048090` 1.08 ms, the actors `0x800b3ce0` 2.0 ms. The longest `0x83b001c0` job is 1.24 ms (median) and the main thread's own instance waited 1.20 ms (median; p10 0.02, p90 1.30: in some cycles a module worker holds the long one and the main thread's returns at once).

## 2. Step 1: who reads what the `0x800b73d0` jobs write (the readers' table)

Tool: `HL_PHASE_WSET_TARGET=800b73d0` (hex, comma separated) added to `HL_PHASE_WSET`: stage 2 traces every page a target job wrote (that fewer than `HL_PHASE_WSET_MAXFN`, 24, job functions touch), whoever touches it, cell by cell; the stream is kept **in order** with markers (begin / end of the target jobs and of `0x83b001c0`, the frame graph's registration, each fence's end, a detach, a join) and written raw to `<out>.bin` (+ `.thr`, the threads' names); an access identical to the cell's last recorded one within one marker interval is not recorded (the order of everything else is kept; 15 to 20 million repeats dropped a Market run). `HL_PHASE_WSET_FRAMES2` frames in stage 2 (default: as stage 1), `HL_PHASE_WSET_FINE_S` the limit. Analyser (local, scratch): `rd.py`: for every cell whose latest writer is a target job, each other job that reads it, by the number of frame-graph registrations between the write and the read (epoch 0: before the next frame graph is registered; epoch 1: after it, i.e. the next frame's actors), counted once per cell and reader. **About 11 frames a scene** (Market 5.3 M events in 25 s; the run is many times slower than the game's own).

| scene | cells written by `0x800b73d0` (cell-generations) | never read before overwritten | cell-readers before the next frame graph (epoch 0) | next frame graph (epoch 1) | later (epoch 2 and up) |
|---|---:|---:|---:|---:|---:|
| Market | 1,263,275 | 1,003,842 (79 %) | 4,215 | 192,607 | 1,415 |
| Kakariko | 223,294 | 176,694 (79 %) | 750 | 36,171 | 1,402 |
| Kokiri | 117,175 | 85,988 (73 %) | 1,239 | 25,158 | 45 |
| Hyrule Field | 207,006 | 171,495 (83 %) | 570 | 26,068 | 471 |

Readers, Market (cell-readers; the other scenes have the same order): epoch 1: the actors' first wave `0x800b3ce0` (group 3) **174,997 (91 %)**, its second wave 1,851, late actors `0x83af59c0` 9,283 + 88, the module jobs `0x83b78d80` 2,441 (+ 317 on the main thread), `0x8011a450` 842, the cloth `0x80166100` 767, the tail `0x83af6150` 456 + 278, `0x83b02960` 275 + 70; epoch 0: the physics driver `0x80048090` 1,513, `0x806b0540` 924, the frame-start jobs `0x802ca820` 848, `0x83b78d80` 508, `0x8004fe90` 210. During the graph itself (target jobs open): its own helper `0x800aff80` (115) and the recording jobs `0x80083960` (85; they run beside the graph in the game as it is: the culling and recording group spans the graph's time). **The recording jobs read 3 to 10 cells of the graph's results after it, nothing the join has to wait for.**

**What this decides.** The 9-fence graph's results are for the next frame: the actors' first wave reads them, and the frame-start and physics jobs just before it read a few. So the join point is "before the next frame's first stage / job group registers" (the frame-start graph, physics A and the actors all start after a registration), and everything the main thread does between the end of `0x83b001c0` and the next frame's registration (the recording) may overlap the graph. This differs from the earlier reading of the table (no reader at all in the frame): there is one, in 91 % of the cells, one frame later.

## 3. Step 2: the switch `HL_SCHED_DETACH=1` (off by default)

`Stages::last_stage` (the gate of `0x83acfb90`) starts the core's executor as before and then **returns without waiting**: the wait for the worker's done event, the lowering of the registered count and the end of the stage (the actor manager's state byte) are done by a **join**, by the same code that waited, later. The join is called (a) at the start of the next registration of any stage (`register_workers`, and `register_module` unless `HL_SCHED_JOIN_MODULE=0`), before anything of it runs, (b) at the begin of a job whose function is in `HL_SCHED_JOIN_FNS` (hex list) when it runs on any thread but not in the detached graph (the hook is in the dispatch loop's job begin: one relaxed load when nothing is detached). One joiner at a time (a mutex): the others wait for the first to finish. `HL_PHASE_WSET` shows the detach (`K_MDETACH`) and the join (begin / end) in its stream.

- **(a) only is safe: 20 of 20 runs.** `HL_SCHED_DETACH=1` alone: 5 runs of 100 s on each of the four scenes with their saves (maps and play confirmed: draws a frame Market 2,264 to 2,331, Kakariko 958 to 1,562, Kokiri 1,586 to 1,625, Field 1,548 to 1,590), no crash, no hang; the only "crash" word in the logs is the game's missing debug-preset file message that every run has.
- **(b) with module jobs in the list hangs**: `HL_SCHED_JOIN_MODULE=0 HL_SCHED_JOIN_FNS=83b78d80,83b78f50,8011a450,83b02960,83aff840,8007f6c0` (joins in the module jobs of the next frame instead of at the module registration): 3 of 4 runs stalled (a run stopped at 7,080 presents, one never reached play, one dropped to 17 fps for a second). Cause not examined: a module worker waits in the join while the module job that starts another core's executor (`0x83b001c0`) can still be queued behind it, so the graph cannot end. **Do not use a join list on a module worker.** (The jobs of an executor must not join either: its own core's worker may not have started.) The switch stays as a tool; the default of the switch is the registration join only.

## 4. Step 3: proof

(a) **Race check** (`HL_PHASE_WSET` with `HL_SCHED_DETACH=1`, Market, same tool, markers in order): a read of a cell whose latest writer is a target job, between the detach and the join, by any job that is not the target: 184 reads in all (with the registration join; 277 with the module-job join list), from **three readers only: the graph's own helper `0x800aff80` (109), the recording job `0x80083960` (75: it ran beside the graph in the unmodified game too, 85 reads in the unmodified run) and 5 reads by executor code in no job (list-join run only)**. None by the frame-start jobs, the physics graph, the actors or the other module jobs. Not proven: that those 75 reads are harmless (they are not new: the unmodified game does the same); what they read was not named.
(b) 5 x 100 s on each scene with the saves: 20 of 20 without a crash or a hang (section 3).
(c) Pictures (`RX_VK_SHOTS`, folder created before; 12 or 13 each, the last one of each scene looked at, detach on): Market (Link with sword and shield on his back, the two dancers, the villagers' vests and skirts, the dog and the chicken, the fountain's water, the clown-faced shop), Kakariko (the camera against a rock, the village, the bell and the tower behind it, a chicken, the minimap), Kokiri forest (Link and Navi, the mossy rocks, the fireflies, the water), Hyrule Field (Link in the grass, Navi, the rocks, the cliff and the waterfall): nothing missing, nothing flickering in these frames.
(d) **Replay checks** (`HL_MATH_CHECK=1` with `HL_SCHED_DETACH=1`, 26 units, one run a scene, maps confirmed): compared calls (the largest report of each unit summed) Market 56.0 M, Kakariko 36.2 M, Kokiri 23.2 M, Field 27.3 M; **0 mismatches in every report of every unit**. (The detach does not touch their code: the check shows the game's own physics and cloth results were not disturbed in those runs.)
(e) **Gain, here**: job traces of 3 s at 95 s, Market, interleaved A B A B (A: nothing, B: `HL_SCHED_DETACH=1`), runs that are not play discarded (one truncated trace, A1, discarded), three valid pairs; per frame (a frame = one run of the 9-fence graph, 323 to 339 in the window):

| | wait at lr `0x802ead44` | stage wait (lr `0x80706d40`) | all the main thread's event waits | frame (median interval) |
|---|---:|---:|---:|---:|
| A (control), 3 runs | 1.41 / 1.42 / 1.36 ms | 4.02 / 4.04 / 3.96 | 5.52 / 5.55 / 5.41 | 8.85 / 8.90 / 8.77 |
| B (detach) | 1.11 / 1.13 / 1.19 ms | 3.98 / 3.95 / 3.90 | 5.18 / 5.18 / 5.17 | 8.96 / 8.84 / 8.74 |

**The main thread's wait at `0x802ead44` falls by 0.28 ms (median 1.41 to 1.13), all its waits by 0.30 to 0.35 ms; the stage wait by 0.06 ms (inside the noise); the frame's length does not move (8.85 to 8.84 ms median of the three).** This PC's frame is not held by the main thread's wait here (the replay's submit is 5.9 ms, fps about 117). The detach cannot reach 1.2 ms: the join at the next registration finds the graph (1.2 ms) not yet finished when the recording (0.5 to 1.0 ms of work after it) has been done, and the graph's own span is untouched.

## 5. Step 4: the late actors `0x83af59c0` and the tail `0x83af6150`: not detachable (measured)

The same tool with `HL_PHASE_WSET_TARGET=83af59c0,83af6150` (Market): their results are read **in the same frame**, at once: the 9-fence graph's own jobs `0x800b73d0` 7,637 cells, the recording jobs `0x80083960` 6,032 (+ 1,186 on the main thread), `0x83b78d80` 1,467, `0x8011a450` 885, the list runners `0x80117320` 488 and `0x80038b40` 315 (the next phases of the same graph), and two host threads (the renderer's capture and held-submit threads, no job) about 200 each; the next frame's actors 3,561. Their readers are the graph that follows (`0x800b73d0`) and the recording jobs, which start 0.5 ms after the stage's late phases end and read thousands of their cells: a join in front of the recording leaves no overlap to win: no switch written for them. The renderer's threads reading guest cells of these jobs is a reader a page-guard join cannot see in a job; it is one more reason not to move them.

## 6. Proven, inferred, next

- **Proven by a number measured here**: the readers' table (four scenes, 11 frames each); the race check's 184 / 277 reads and their three readers; 20 of 20 runs without crash or hang; the replay checks at 0 mismatches over 142.7 M compared calls; the pictures; the main thread's wait at `0x802ead44` 1.41 to 1.13 ms (three pairs, Market); the frame length unchanged; the hang of the module-job join list (3 of 4 runs).
- **Inferred**: that the 75 reads of the recording jobs are harmless (they exist without the switch); that cells with no traced reader are dead (79 % of the target's cell-generations are never read before being overwritten: a reader outside the traced pages, on a thread outside the jobs, would not be in the table; the renderer's host threads are traced for the late actors but read none of the 9-fence graph's cells in the stream); that the frame is held elsewhere here; that the other three scenes gain the same 0.3 ms (not measured: the A B pairs were taken in the Market only).
- **Optimistic execution (order 5)**: not built. What it would need: the store log `A64_STORE_LOG` of the main thread gives old values (rollback data) but no read set; the tool above gives read sets per job function at page / cell level offline and costs 10 to 100 times the game's time, so it cannot run in play; a cheap online read set (a per-job bitmap of cells the job loaded from the actors' objects) does not exist. The 91 % reader (the actors' first wave) must see the graph's results of the previous frame: that is a data dependency, not false sharing; no rollback would remove it, only a different order (a one-frame lag) which is a different game.
- **Next**: (1) find why the recording is the only work between the graph's end and the next registration: if the module jobs of the frame after the recording (and the frame function's own work) could be made ready before the registration, the detach would hide up to 1.2 ms; read the frame function's order with the edges (`JT_EDGE`) of the module group, and the reader `0x80083960` (what are the 75 cells). (2) `HL_SCHED_DETACH` with a join list on **non-module** points only (the physics A registration is already covered by (a)). (3) A B pairs on the other three scenes, and on the PC 3050 (request file not written: the gain here is 0.3 ms of a wait the frame does not wait on).
- **Proven by numbers measured here**: the table of section 1; the placement table of section 2 (lane words); that the main thread's CPU is cut from 40 % to 6 % of a core with the frame unchanged (3 + 3 runs of 100 s of each arm, both scenes, interleaved); that the recording copy's cut changes neither the chain nor the CPU of the main thread; all runs played the map (Market_Child / HyruleField_Child, `translation 0 ms`), no crash, no hang.
- **Inferred**: that the 1.5 to 1.9 ms of the trace's own work above the thread's CPU time is not CPU (the sampler and the thread times agree on the CPU, the trace does not; what it is was not traced); that a 4-core PC would gain from `HL_MAIN_NOTAKE` (not tried).
- **Not done** (not proposed for default, no gain): the five runs of 100 s on each of the four scenes, the four pictures and the replay checks of `HL_MAIN_NOTAKE` (it changes no call's arguments or order within a job, only the thread that runs an any-lane job; the 6 runs here are the only runs of it); `RX_VK_DRAW_CHECK=1` on the four saves for `HOS_NVN_CALL_REF` (nothing of it was changed here); a cut of translated functions with the native-unit method (the top function `0x8009bb80` is the culling item, 6 to 8 % of the main thread's work, i.e. 0.15 ms of sampler time).
- **What the numbers say about the next lever**: the frame is the executors' critical path (stage wait 2.2 + 0.7 ms in the Market), not the main thread's CPU. The next step is the one WALLS-MAIN and SCHED1 name: the graph's chain itself. The main thread's idle capacity is large (6 % of a core is enough in the steady state).
- Switches: `HL_LANE_STAT=1` (diagnostic: the lane counts, a line per job function every 10 s, in the log), `HL_MAIN_NOTAKE=1`; both off by default.


# Nineteenth session (CRIT1, 4 December 2026): the frame's critical path, job by job and gap by gap

Build `mw1d` for the new runs (this branch's code before the session, `refactor/main-work` 2990993bf), the traces of WALLS-MAIN (build `lg1f`, 18 runs) re-read for the table, 7800X3D + RTX 5070, uncapped (`HL_FPS_LIMIT=360`, vsync 0), scripted keyboard-deaf runs on the scene saves (market-mid / hyrule-field; `map:` Market_Child / HyruleField_Child in every log). Tools: `tools/bench/crit2.py` (new), `tools/bench/critpath.py` (two fixes below). Scripts and outputs (local): `E:\OOT\scratch-crit`.

## 1. Two corrections to earlier measurements

- **The job traces are cut at 2^22 records.** `HOS_JOBTRACE_SECS=5` was asked, but the ring holds 4,194,304 records and the log says "full": the Market's trace ends 2.97 s into the window (330 hand-overs), the Field's 3.72 s (486), while `walls.py` divides by the 560 / 657 cycles of the lag log's whole window. Every per-cycle figure of WALLS-MAIN and MAINWORK1 that comes from the trace (stage wait 2.32, 9-fence wait 0.8, polls, "own work 5.3") is therefore short by the ratio of those counts. Per cycle over the cycles the trace does cover (Market, run A1): stage wait lr `0x80706d40` **3.98 ms**, 9-fence wait `0x802ead44` **1.40**, other event waits 0.12, polls 0.86, so **work is 2.6 ms**, not 5.3 (Field: waits 3.55, polls 1.51, work 2.6). **That is MAINWORK1's "1.5 to 1.9 ms that is neither CPU nor a traced wait": there is none.** The thread's CPU time (3.5 ms Market, 3.9 Field) is that work plus the spin inside the polls and waits; the main thread's own virtual-core waits are 0.02 ms a cycle. (The chain's lengths, taken per frame between hand-overs, are not affected.) New runs below use `HOS_JOBTRACE_SECS=2`, which fits.
- **`critpath.py`'s walk did not terminate on a zero-length wait** (it looped 100,000 steps on the same instant and lost the rest of the frame: half the frames summed to 3 ms of a 9 ms cycle). Fixed (such waits are not recorded as segments). And its guess for **who a SleepThread poll waits for** (the last signal or job end of any guest thread in the poll's last 5 us) picked bystanders: the culling group's six participants poll on the one that is still working, and the guess named the NavMesh workers, which made a "virtual-core wait of NavMeshCAStepDepWorker1 behind EX1 / MW1" of 0.82 ms (Market) and a physics share of 1.3 ms that **do not exist**. `crit2.py` passes `critpath.walk` a poll setter: a poll at lr `0x8009a478` goes to the other thread running the same job function that has the least poll time in the episode. With it the virtual-core row falls to 0.18 ms (Market) and 0.02 (Field), "setter not traced" to 0, the physics pieces to 1.0 (Market) / 0.45 (Field) ms. (`--no-psetter` gives the old reading.)

## 2. The critical path, ms a frame (`crit2.py`: from each hand-over to the next, walked back on the main thread through the signals and the job marks; each stretch of work split by the innermost job the thread was in; 3 runs a scene, 324 to 488 frames each, medians; the sum of the items is the cycle exactly)

| item | Market (cycle 8.86 ms) | frames | Field (cycle 7.66 ms) | frames |
|---|---:|---:|---:|---:|
| **module runner job `0x80083960`** (all its kinds) | **3.40** | 99 % | **4.32** | 100 % |
| of which: the six jobs of one module group, objects `0x1034665498`..`0x10346655b0` (the culling job `0x800998a0`, `0x8009bb80`: **the one participant that works while five poll**) | 1.18 | | 2.25 | |
| of which: all other objects of it (the recording jobs, `0x8006cd60`'s object `...5b28` 0.61 / 0.53, the particle-state kind, `0x80084de0`) | 2.2 | | 2.07 | |
| `0x8004fe90` (Havok physics pieces) | 0.98 | 100 % | 0.45 | 100 % |
| `0x800b3ce0` (actors: Link, townspeople) | 0.55 | 98 % | 0.21 | 99 % |
| `0x83b78d80` (small module job) | 0.45 | 98 % | 0.49 | 100 % |
| `0x80166100` (cloth) | 0.35 | 73 % | (0) | |
| the main thread outside any job (the frame loop) | 0.34 | 100 % | 0.22 | 100 % |
| `0x80048090` (physics driver) | 0.33 | 98 % | 0.30 | 100 % |
| `0x83af59c0` (late actors) | 0.30 | 96 % | 0.05 | |
| `0x8007f6c0` (module job) | 0.26 | 97 % | 0.28 | 100 % |
| GAP: wake-up hand-offs (signal to the waiter running; about 12 a frame at 3 to 6 us, 15 us for the module workers) | 0.22 | 100 % | 0.21 | 100 % |
| `0x83ad04e0` (the fences: sync jobs) | 0.21 | 99 % | 0.27 | 100 % |
| `0x800aff80` (helper of the 9-fence graph) | 0.20 | 99 % | 0.19 | 100 % |
| GAP: waiting for a virtual core, no hand-off | 0.18 | 76 % | 0.02 | |
| `0x800b73d0` (9-fence graph objects) | 0.14 | 12 % | 0.00 | |
| `0x82bcfae0`, `0x83af6150` | 0.09 + 0.09 | | 0.08 + 0.08 | |
| GAP: hand-off by a virtual core (the woken waiter's core taken) | 0.04 | 99 % | 0.06 | 96 % |
| the executors' loop outside jobs (6 threads) | 0.21 | | 0.22 | |
| GAP: poll lag (a participant's last 20 us sleep) | 0.02 | | 0.02 | |
| untraced (a block with no signaller) | 0.00 | | 0.01 | |
| by class: jobs / outside jobs / gaps | 7.87 / 0.63 / 0.47 | | 6.87 / 0.49 / 0.30 | |

What the table says. The path is a chain of **module steps and executor phases**; the module runner `0x80083960` alone is 38 % (Market) and 56 % (Field) of the cycle, split over a few dozen different objects (a step of the frame function's module list: six parallel jobs, or one serial job). The largest single stretch is the culling group's long participant (13 % of the Market cycle, 30 % of the Field's). No gap is large: all gaps together are 0.47 / 0.30 ms. Not separated by this walk: the delay from "ready" to "started" of a job that waited for a free executor (the walk then stays on the executor's previous job); `JT_MARK 40` has it, per job, in `jobphase.py` (JOBS6: 3 to 10 us).

## 3. The culling stretch is a wait on the renderer, in the Field

The group's six jobs (`0x800998a0` through `0x80083960`) start within 15 us of each other and end within 7 us; one participant (it rotates) works the whole span, the other five finish their share in 0.35 to 0.7 ms and poll. What the long one does: `0x8009bb80` (the per-view node loop), `0x80365f00` (the view's result fetch, which calls `rx_nvn_invalidate` on the 0x3980-byte culling-result block: **our** renderer code, the sampler's leaf in `hookshot_vk.dll`: 574 of 2,984 non-poll samples of the group in the Field, 19 %). `RX_VK_RB_PROF=1`: that read costs 0.19 ms a frame in the Market and **0.99 + 0.96 ms in the Field (two reads a frame, `ticket` part)**; the `rbearly` line of the log: Market 1,200 reads, 50 waited for the order thread's recording (0.76 ms each) and 197 for the GPU's copy (0.46 ms each); **Field 421 waited for the order thread's recording (1.23 ms each) and 571 for the GPU's copy (1.01 ms each): 83 % of the reads wait.** Timeline (`loop.py`, lag log + trace, group after each hand-over k, medians of 3 runs a scene): Field, ms after the hand-over of frame k: culling starts 2.5, **ends 4.8, the order thread is done recording frame k at 4.6: the group ends 0.17-0.24 ms after it (p10 -0.1, p90 0.4)**, the next hand-over at 6.6; Market: starts 4.2, ends 5.5, order thread done at 6.1: the group ends 0.7 ms before it (p10 -1.3, p90 +0.2: the 20 % of reads that wait). So the **Field's loop is: hand-over k, the order thread's recording of frame k (0.24 + 4.35 ms), the culling read of frame k+1 (+0.2), the game's tail after it (1.8 ms), hand-over k+1**; the game's own work before the culling (2.5 ms) is hidden under the order thread. The "game chain ends last in 99-100 % of frames" of WALLS-MAIN is true and contains the order thread's recording inside the culling read: it is not a game-side wall. The Market is not on that loop.

## 4. Upper bound of removing the culling read's wait (`RX_VK_RB_EARLY_PREV=1`, not exact)

The read answered with the previous frame's copy never waits (it is not exact: a frame-old culling result; used only to see what the wait is worth). Interleaved A B, uncapped, warm-up round discarded, rounds 2 to 4 (three pairs per scene), medians of the three runs, build `mw1d`:

| | frame period (present trace) | game chain | culling span / order thread recording start (trs0) | order thread done (O) |
|---|---:|---:|---:|---:|
| Market A (normal) | 8.48 ms | 8.90 | trs0 0.31 | 7.04 |
| Market B (PREV) | 8.42 ms | 8.64 | trs0 0.32 | 7.74 |
| Field A | 7.46 | 7.16 | 0.24 | 5.29 |
| Field B | 7.38 | 6.97 | 1.53 | 7.93 |

Removing the wait entirely moves the Field's game chain by -0.2 ms and the period by -0.08 ms (inside the run-to-run spread of 0.1 to 0.2 ms): the wait is not what holds the frame. The time goes to the order thread (its start of recording slips from 0.24 to 1.5 ms after the hand-over and it finishes 2.6 ms later), i.e. the renderer's walls bind, as WALLS-MAIN said: the three walls are coupled. The Market gains -0.06 ms of period. Inferred, not shown: the Field frame at its present length is bound by the order thread's replay of the frame (about 4.4 ms) plus the game's tail after the culling read.

## 5. An exact cut tried: the order thread polling for its next job (no gain, removed)

The lag log's `trs0` (hand-over to the order thread's recording start) is 0.24 ms (Field) to 0.30 (Market). A switch `RX_VK_ORDER_SPIN_US=<us>` made the order thread spin on the push counter instead of sleeping on its condition variable (same jobs, started earlier: exact by construction). Interleaved A C, warm-up discarded, three pairs a scene, build `crit1a` (A: switch off, C: 2500 us): `trs0` 0.30 / 0.30 (Market) and 0.24 / 0.23-0.24 (Field), game chain 8.74 / 8.72 and 7.19 / 7.08, frame period 8.45 / 8.42 and 7.40 / 7.41 (medians; the spread between runs of one arm is 0.1 to 0.3 ms). No change: the 0.24 to 0.30 ms is not a wake latency of the order thread but the time the game takes to push the frame's first job after the hand-over mark. The switch was removed from the code (the patch is kept in the scratch folder only).

## 6. What is proven, inferred, and the next step

- Proven (measured, job traces, 3 runs a scene, 324 to 488 frames each): the table of section 2; the trace cap and the two walker faults of section 1; the Field's culling read ends 0.2 ms after the order thread's recording of the same frame and 83 % of its reads wait (`rbearly` line).
- Not exact and not a gain: `RX_VK_RB_EARLY_PREV=1` (-0.2 ms chain, -0.08 ms period in the Field); the order-thread spin (0).
- Inferred: the loop pairing (hand-over k, order thread of frame k, culling read of frame k+1) comes from clusters in the lag log, not from a per-frame id; the ready-to-start delay of jobs is not in the path walk's gap items.
- No gap is large (0.47 / 0.30 ms of 8.86 / 7.66), so no scheduling cut of the exact kind exists on the path as walked. What is left is work: the module runner's recording jobs (`0x80083960`, 2.2 ms a frame in the Market, 2.1 in the Field outside the culling group; the project's `hl::gfx` native-brick domain, replay check 0 mismatches, gate hash) and, in the Field only, the order thread's replay up to the culling-result program (4.35 ms), which the game's chain waits for.


# Nineteenth session (CRIT1, 4 December 2026): the frame's critical path, job by job and gap by gap

Build `mw1d` for the new runs (this branch's code before the session, `refactor/main-work` 2990993bf), the traces of WALLS-MAIN (build `lg1f`, 18 runs) re-read for the table, 7800X3D + RTX 5070, uncapped (`HL_FPS_LIMIT=360`, vsync 0), scripted keyboard-deaf runs on the scene saves (market-mid / hyrule-field; `map:` Market_Child / HyruleField_Child in every log). Tools: `tools/bench/crit2.py` (new), `tools/bench/critpath.py` (two fixes below). Scripts and outputs (local): `E:\OOT\scratch-crit`.

## 1. Two corrections to earlier measurements

- **The job traces are cut at 2^22 records.** `HOS_JOBTRACE_SECS=5` was asked, but the ring holds 4,194,304 records and the log says "full": the Market's trace ends 2.97 s into the window (330 hand-overs), the Field's 3.72 s (486), while `walls.py` divides by the 560 / 657 cycles of the lag log's whole window. Every per-cycle figure of WALLS-MAIN and MAINWORK1 that comes from the trace (stage wait 2.32, 9-fence wait 0.8, polls, "own work 5.3") is therefore short by the ratio of those counts. Per cycle over the cycles the trace does cover (Market, run A1): stage wait lr `0x80706d40` **3.98 ms**, 9-fence wait `0x802ead44` **1.40**, other event waits 0.12, polls 0.86, so **work is 2.6 ms**, not 5.3 (Field: waits 3.55, polls 1.51, work 2.6). **That is MAINWORK1's "1.5 to 1.9 ms that is neither CPU nor a traced wait": there is none.** The thread's CPU time (3.5 ms Market, 3.9 Field) is that work plus the spin inside the polls and waits; the main thread's own virtual-core waits are 0.02 ms a cycle. (The chain's lengths, taken per frame between hand-overs, are not affected.) New runs below use `HOS_JOBTRACE_SECS=2`, which fits.
- **`critpath.py`'s walk did not terminate on a zero-length wait** (it looped 100,000 steps on the same instant and lost the rest of the frame: half the frames summed to 3 ms of a 9 ms cycle). Fixed (such waits are not recorded as segments). And its guess for **who a SleepThread poll waits for** (the last signal or job end of any guest thread in the poll's last 5 us) picked bystanders: the culling group's six participants poll on the one that is still working, and the guess named the NavMesh workers, which made a "virtual-core wait of NavMeshCAStepDepWorker1 behind EX1 / MW1" of 0.82 ms (Market) and a physics share of 1.3 ms that **do not exist**. `crit2.py` passes `critpath.walk` a poll setter: a poll at lr `0x8009a478` goes to the other thread running the same job function that has the least poll time in the episode. With it the virtual-core row falls to 0.18 ms (Market) and 0.02 (Field), "setter not traced" to 0, the physics pieces to 1.0 (Market) / 0.45 (Field) ms. (`--no-psetter` gives the old reading.)

## 2. The critical path, ms a frame (`crit2.py`: from each hand-over to the next, walked back on the main thread through the signals and the job marks; each stretch of work split by the innermost job the thread was in; 3 runs a scene, 324 to 488 frames each, medians; the sum of the items is the cycle exactly)

| item | Market (cycle 8.86 ms) | frames | Field (cycle 7.66 ms) | frames |
|---|---:|---:|---:|---:|
| **module runner job `0x80083960`** (all its kinds) | **3.40** | 99 % | **4.32** | 100 % |
| of which: the six jobs of one module group, objects `0x1034665498`..`0x10346655b0` (the culling job `0x800998a0`, `0x8009bb80`: **the one participant that works while five poll**) | 1.18 | | 2.25 | |
| of which: all other objects of it (the recording jobs, `0x8006cd60`'s object `...5b28` 0.61 / 0.53, the particle-state kind, `0x80084de0`) | 2.2 | | 2.07 | |
| `0x8004fe90` (Havok physics pieces) | 0.98 | 100 % | 0.45 | 100 % |
| `0x800b3ce0` (actors: Link, townspeople) | 0.55 | 98 % | 0.21 | 99 % |
| `0x83b78d80` (small module job) | 0.45 | 98 % | 0.49 | 100 % |
| `0x80166100` (cloth) | 0.35 | 73 % | (0) | |
| the main thread outside any job (the frame loop) | 0.34 | 100 % | 0.22 | 100 % |
| `0x80048090` (physics driver) | 0.33 | 98 % | 0.30 | 100 % |
| `0x83af59c0` (late actors) | 0.30 | 96 % | 0.05 | |
| `0x8007f6c0` (module job) | 0.26 | 97 % | 0.28 | 100 % |
| GAP: wake-up hand-offs (signal to the waiter running; about 12 a frame at 3 to 6 us, 15 us for the module workers) | 0.22 | 100 % | 0.21 | 100 % |
| `0x83ad04e0` (the fences: sync jobs) | 0.21 | 99 % | 0.27 | 100 % |
| `0x800aff80` (helper of the 9-fence graph) | 0.20 | 99 % | 0.19 | 100 % |
| GAP: waiting for a virtual core, no hand-off | 0.18 | 76 % | 0.02 | |
| `0x800b73d0` (9-fence graph objects) | 0.14 | 12 % | 0.00 | |
| `0x82bcfae0`, `0x83af6150` | 0.09 + 0.09 | | 0.08 + 0.08 | |
| GAP: hand-off by a virtual core (the woken waiter's core taken) | 0.04 | 99 % | 0.06 | 96 % |
| the executors' loop outside jobs (6 threads) | 0.21 | | 0.22 | |
| GAP: poll lag (a participant's last 20 us sleep) | 0.02 | | 0.02 | |
| untraced (a block with no signaller) | 0.00 | | 0.01 | |
| by class: jobs / outside jobs / gaps | 7.87 / 0.63 / 0.47 | | 6.87 / 0.49 / 0.30 | |

What the table says. The path is a chain of **module steps and executor phases**; the module runner `0x80083960` alone is 38 % (Market) and 56 % (Field) of the cycle, split over a few dozen different objects (a step of the frame function's module list: six parallel jobs, or one serial job). The largest single stretch is the culling group's long participant (13 % of the Market cycle, 30 % of the Field's). No gap is large: all gaps together are 0.47 / 0.30 ms. Not separated by this walk: the delay from "ready" to "started" of a job that waited for a free executor (the walk then stays on the executor's previous job); `JT_MARK 40` has it, per job, in `jobphase.py` (JOBS6: 3 to 10 us).

## 3. The culling stretch is a wait on the renderer, in the Field

The group's six jobs (`0x800998a0` through `0x80083960`) start within 15 us of each other and end within 7 us; one participant (it rotates) works the whole span, the other five finish their share in 0.35 to 0.7 ms and poll. What the long one does: `0x8009bb80` (the per-view node loop), `0x80365f00` (the view's result fetch, which calls `rx_nvn_invalidate` on the 0x3980-byte culling-result block: **our** renderer code, the sampler's leaf in `hookshot_vk.dll`: 574 of 2,984 non-poll samples of the group in the Field, 19 %). `RX_VK_RB_PROF=1`: that read costs 0.19 ms a frame in the Market and **0.99 + 0.96 ms in the Field (two reads a frame, `ticket` part)**; the `rbearly` line of the log: Market 1,200 reads, 50 waited for the order thread's recording (0.76 ms each) and 197 for the GPU's copy (0.46 ms each); **Field 421 waited for the order thread's recording (1.23 ms each) and 571 for the GPU's copy (1.01 ms each): 83 % of the reads wait.** Timeline (`loop.py`, lag log + trace, group after each hand-over k, medians of 3 runs a scene): Field, ms after the hand-over of frame k: culling starts 2.5, **ends 4.8, the order thread is done recording frame k at 4.6: the group ends 0.17-0.24 ms after it (p10 -0.1, p90 0.4)**, the next hand-over at 6.6; Market: starts 4.2, ends 5.5, order thread done at 6.1: the group ends 0.7 ms before it (p10 -1.3, p90 +0.2: the 20 % of reads that wait). So the **Field's loop is: hand-over k, the order thread's recording of frame k (0.24 + 4.35 ms), the culling read of frame k+1 (+0.2), the game's tail after it (1.8 ms), hand-over k+1**; the game's own work before the culling (2.5 ms) is hidden under the order thread. The "game chain ends last in 99-100 % of frames" of WALLS-MAIN is true and contains the order thread's recording inside the culling read: it is not a game-side wall. The Market is not on that loop.

## 4. Upper bound of removing the culling read's wait (`RX_VK_RB_EARLY_PREV=1`, not exact)

The read answered with the previous frame's copy never waits (it is not exact: a frame-old culling result; used only to see what the wait is worth). Interleaved A B, uncapped, warm-up round discarded, rounds 2 to 4 (three pairs per scene), medians of the three runs, build `mw1d`:

| | frame period (present trace) | game chain | culling span / order thread recording start (trs0) | order thread done (O) |
|---|---:|---:|---:|---:|
| Market A (normal) | 8.48 ms | 8.90 | trs0 0.31 | 7.04 |
| Market B (PREV) | 8.42 ms | 8.64 | trs0 0.32 | 7.74 |
| Field A | 7.46 | 7.16 | 0.24 | 5.29 |
| Field B | 7.38 | 6.97 | 1.53 | 7.93 |

Removing the wait entirely moves the Field's game chain by -0.2 ms and the period by -0.08 ms (inside the run-to-run spread of 0.1 to 0.2 ms): the wait is not what holds the frame. The time goes to the order thread (its start of recording slips from 0.24 to 1.5 ms after the hand-over and it finishes 2.6 ms later), i.e. the renderer's walls bind, as WALLS-MAIN said: the three walls are coupled. The Market gains -0.06 ms of period. Inferred, not shown: the Field frame at its present length is bound by the order thread's replay of the frame (about 4.4 ms) plus the game's tail after the culling read.

## 5. An exact cut tried: the order thread polling for its next job (no gain, removed)

The lag log's `trs0` (hand-over to the order thread's recording start) is 0.24 ms (Field) to 0.30 (Market). A switch `RX_VK_ORDER_SPIN_US=<us>` made the order thread spin on the push counter instead of sleeping on its condition variable (same jobs, started earlier: exact by construction). Interleaved A C, warm-up discarded, three pairs a scene, build `crit1a` (A: switch off, C: 2500 us): `trs0` 0.30 / 0.30 (Market) and 0.24 / 0.23-0.24 (Field), game chain 8.74 / 8.72 and 7.19 / 7.08, frame period 8.45 / 8.42 and 7.40 / 7.41 (medians; the spread between runs of one arm is 0.1 to 0.3 ms). No change: the 0.24 to 0.30 ms is not a wake latency of the order thread but the time the game takes to push the frame's first job after the hand-over mark. The switch was removed from the code (the patch is kept in the scratch folder only).

## 6. What is proven, inferred, and the next step

- Proven (measured, job traces, 3 runs a scene, 324 to 488 frames each): the table of section 2; the trace cap and the two walker faults of section 1; the Field's culling read ends 0.2 ms after the order thread's recording of the same frame and 83 % of its reads wait (`rbearly` line).
- Not exact and not a gain: `RX_VK_RB_EARLY_PREV=1` (-0.2 ms chain, -0.08 ms period in the Field); the order-thread spin (0).
- Inferred: the loop pairing (hand-over k, order thread of frame k, culling read of frame k+1) comes from clusters in the lag log, not from a per-frame id; the ready-to-start delay of jobs is not in the path walk's gap items.
- No gap is large (0.47 / 0.30 ms of 8.86 / 7.66), so no scheduling cut of the exact kind exists on the path as walked. What is left is work: the module runner's recording jobs (`0x80083960`, 2.2 ms a frame in the Market, 2.1 in the Field outside the culling group; the project's `hl::gfx` native-brick domain, replay check 0 mismatches, gate hash) and, in the Field only, the order thread's replay up to the culling-result program (4.35 ms), which the game's chain waits for.


# Twentieth session (RECJOB1, 4 December 2026): what the module runner's recording jobs are, and the recording layer's lock

Builds `rj1s` to `rj1g` (this branch, `refactor/rec-jobs` from `refactor/crit-path`), 7800X3D + RTX 5070, uncapped (`HL_FPS_LIMIT=360`), scripted keyboard-deaf runs on `market-mid` / `hyrule-field` (`map:` Market_Child / HyruleField_Child in every log). Sampler runs on `mw1d` (CRIT1's build, same code): `HOS_SAMPLE_ALL`, `HOS_SAMPLE_JOBS=1`, 1 ms rounds, 60 s windows, read per job object with local scripts in `E:\OOT\scratch-recjob` (maps from the local game map: local only). **The pilot's games and builds shared this PC for most runs (the same arm ranged 54 to 130 fps in the Field): the A/B period is not resolved, the per-call lock times and the path items below are the evidence. The sampled Market run went at 52 fps, so its lock shares are inflated.**

## 1. A fault of `crit2.py` corrected: a job that begins and ends in the same stamp

`split_work` took, when two marks have the same time stamp (a job `0x80083960` that begins and ends at once, object `0x1034665268`, 224 times in a run), the first of them for the whole stretch up to the next mark: it gave that dummy object 0.3 ms a frame that belongs to the serial recording job. Fixed (the last mark of a stamp holds). CRIT1's section 2 figures move: three runs a scene, medians, ms a frame on the path: **Market cycle 8.94 (8.85 to 8.97): the six culling-group objects 1.23, all other `0x80083960` objects 2.10 (CRIT1: 1.18 / 2.2); Field cycle 7.57: 2.51 / 1.81.** (the other items of the table are not re-derived.)

## 2. What the 2.1 ms (Market) / 1.8 ms (Field) are

| | Market ms a frame on the path | Field | what |
|---|---:|---:|---|
| objects `...5b28` (0.99), `...5c40` (0.26) and the small kinds: **`0x8006cd60`**, the serial command-buffer recording job | 1.38 | 1.18 | one command buffer, the scene pass `0x80660320` under the global listener mutex, the slot scan `0x80364080` |
| six objects `...5a10`..`...5af0`: **`0x80084de0`**, the render recording jobs (the prepare hook `0x8008fc00` inside) | 0.52 | 0.43 | 5 or 6 in parallel, one per list |
| the rest (`0x8007c120` invalidate, `0x8007b520`, tiny serial ones) | 0.21 | 0.21 | |

Sampler composition (leaf of each sample, by whose code it is; non-poll samples of the group's objects):

| | translated game code | our NVN layer + allocation + memcpy | our OS layer (guest mutexes) | our hl bridges |
|---|---:|---:|---:|---:|
| `0x8006cd60` jobs, Market / Field | 51 / 50 % | 28 / 30 % | 16 / 17 % | 5 / 3 % |
| `0x80084de0` jobs, Market / Field | 18 / 21 % | 55 / 65 % | 3 / 2 % | 25 / 11 % |

So **about half of the serial job and four fifths of the render recording jobs are our host code**, on the path about 1.1 ms of the 2.1 (Market). The items: in the `0x80084de0` jobs, `nvnCommandBufferAddControlMemory` and `EndRecording` end in ntdll (the wait on `copy_lock`, the recording copies' lock) in 30 % (Market) to 43 % (Field) of their samples, `free_dead_copies` 3 to 4 %, `check_handle` 3 to 5 %, the prepare hook's reads (`PrepareBridge::read` 8 % Market, `Prepare::decide`, `hl_gfx_prep_apply`) about 14 %, the guest body `0x80084de0` itself 7 to 9 %. In the `0x8006cd60` jobs: guest mutex lookup and lock around `0x80364080`'s slot scan (`obj` 8 %, `mutex_lock` 4 to 6 %, `LockMutex`, `mutex_give`: 14 to 17 % together, cache misses on scattered mutex objects: not cut), mem* 8 %, `free_dead_copies` / `EndRecording` / `AddControlMemory` / `inline_recording` about 10 %, the rest of the translated code flat over dozens of functions (`0x8005ed00` 5 %, `0x802737a0`, `0x8008b3e0`, ...).

## 3. The recording copies' lock: measured, two exact cuts (on by default)

`HL_REC_LOCK_STAT=1` (diagnostic, logs every 60,000 recordings): per call, Market: **`AddControlMemory` waited 3.7 to 4.1 us for `copy_lock` and held it 2.3 to 2.6, `EndRecording` waited 2.3 to 3.1 and held 0.45** (Field: 4.1 / 2.5, 3.3 / 0.46); about 95 `AddControlMemory` and as many `EndRecording` a frame. Of the 2.3 us held, **1.0 to 1.3 us was `free_dead_copies`**, and not the frees (a trial that let the frees go after the lock, `HL_REC_FREE_OUT`, changed nothing and was removed): the sampler's stack is `ntdll, hookshot_vk, free_dead_copies`, and the one call into the renderer is `rx_nvn_replayed()` = `get_replayed()`: the replay's `present_mu`, `vkGetSemaphoreCounterValue` and `memory_staged_apply`, called under `copy_lock` at every `AddControlMemory` and sweep, and then a walk of the whole dead list (about a thousand copies) at each pass.

- `HL_REC_REPLAYED_US=<us>` (default 1000; 0: as before): `AddControlMemory` asks the replay BEFORE it takes `copy_lock`, at most once in <us> across threads, and not while no dead copy waits; the sweep uses the last answer. The count only rises, so an older answer lets go of less, never of a copy the replay has not passed. Exact: the same copies are let go on the same condition, at most <us> later.
- `HL_REC_DEAD_HEAP` (default on; 0: the whole-list scan): the dead copies in a min-heap by `after` with a short list for the ones a reference holds: a pass looks only at the copies whose `after` the replay passed. Same copies on the same condition, order not kept.

Per call after (interleaved with the switches off, Market; Field alike): **`AddControlMemory` held 0.9 to 1.0 us (was 2.3 to 2.6; dead release 1.26 -> 0.08), `EndRecording` waited 1.0 (was 2.3 to 3.1), held 0.33 to 0.35.** What is left of `AddControlMemory`'s wait (about 3 us) is mostly the ask itself (11 us a ask, one in ten calls with 250 us; the default is now 1000) and the queue. `crit2.py --objs`, the six `0x80084de0` objects on the path, three valid pairs (both periods unspoilt by the pilot): Market 0.57 -> 0.49, 0.55 -> 0.47, Field 0.46 -> 0.38 ms a frame (**-0.08 ms each time**); the `0x8006cd60` objects 1.57 -> 1.60, 1.72 -> 1.36, 1.31 -> 1.29 (inside the spread). Cycle: 9.87 -> 9.50, 9.52 -> 9.78, 8.17 -> 8.34 ms (not resolved: spread 0.1 to 0.3, the machine shared). Not worse in any measure that is not noise; on by the owner's rule of 5 Dec (an exact cut that lowers work stays on).

Proof of exactness: `tests/test_nvn_copy_lock.py` (extended: the dead list as a list and as a heap, a copy held by a reference, the replay's answer cache never lowered), host code only, no record changes (no DRAW_CHECK needed). Soak: 4 runs of 100 s each of Market and Field with the cuts on and 4 with them off, no crash or hang (one boot of the control arm never reached play, the title skip: not a crash).

## 4. Measured and not kept, not done, next step

- Not kept: `HL_REC_FREE_OUT` (frees outside the lock: no change).
- Not done: the guest mutex lookup in the slot scan (a native `0x80364080` would be the way; cache misses, not cuttable in `obj`); `HOS_NVN_CALL_REF` (exists, exact by its reference proof, memcpy is 8 % of the serial job's samples) to be proved on the four saves and turned on; the prepare hook's bridge reads; a larger first segment for recordings (`cmd_reserve_rec` regrows from 64 KiB). Pictures of the four scenes, 5 x 100 s on the two other scenes and the replay checks were not made in this session (the cuts change no record and no job code; the pilot's gate covers them).
- Next step: the replay's ask without the lock (a `get_replayed_try`), then `HOS_NVN_CALL_REF` by default with its proof, then a native `0x80364080`.


# Seventeenth session (LIFT1, 4 December 2026): the TotK / SavageWind translation passes in our lifter

Order: port the ideas of two other recompilers' passes (flags fused with their reader; vector registers in host registers; a compiler barrier on backward branches) into this lifter, for the hot functions first. Sources, read only: totk-pc-recomp (MIT, valentderah and contributors: `recomp/flags.py`, `regs.py`, `vlocals.py`, `docs/architecture.md`) and SavageWindRecomp (MIT, Revivedx and contributors, built on LAS Recomp: `tools/flags.py`, `regs.py`, `docs/RECOMP-LOCALS.md`). No code is copied; the ideas are credited here and in the commit messages. Result: step 1 (flags) is built, exact by every check run, cheaper in static work, **neutral in the frame**, and **on by default** (`A64_HOT_FLAGS=0` turns it off); step 2 (V registers in host registers) is not done; step 3 needs no change.

## 1. What the lifter already does of the three ideas (read)

- **Flags**. Every function that is not hot already has the four flags as `uint8_t` locals (`A64_LOCAL_FLAGS`, default on), written back only at tail calls, indirect jumps, SVCs and traps (the kit's marks, the idea of SavageWind's `_entry_flags`), and `A64_SUB_V` (`nx2/cmpflags.py`) writes V of a subtraction as `N xor (a < b)` so that `cmp; b.lt` folds to one host compare: that is TotK's fused compare for the 99.9 % of the code that has locals. `dead_flags` drops flag stores nothing reads before the next call or return. What is **not** done is the hot functions (`keep_hot`): they keep the context, so every flag a branch reads is also a store of a byte to `c->n/z/c/v`, which the compiler cannot drop: the context is visible to the caller at the return, and the compiler does not know the ABI says flags are dead there. That is the 3 to 5 % of the samples of `f_801d99a0` and `f_80168320`.
- **Why the hot functions were left out** (JOBS8): two helpers write the flags through the context pointer, so renaming `c->n` to a local misses them: the scalar FCMP fast path `a64_fcmp32/64` (`a64_fcmp_set`) and the FP blocks' commit `a64_bk_fcmp_commit` (nx2 / `a64_block.py`); and the FP blocks' shapes read the context text.
- **Backward-branch barrier** (SavageWind's `asm volatile("" ::: "memory")`, added after a boot hang when locals let clang hoist a spin loop's load). Ours: `nx2/poll.py` puts `A64_POLL(c)` at every target of a backward branch (the label of every loop head), and in the game build (`nx2/build.py` passes `-DA64_POLLING` unless `--no-polls`) it is `if (relaxed load of c->poll) a64_poll(c)`, with `a64_poll` an external function that is not `readnone` (only `c` is `nocapture`): the compiler must assume that call, on the path where it is taken, rewrites guest memory, so a plain guest load inside the loop cannot be hoisted out of it, with or without locals. This holds for functions with and without locals alike (`poll.py` wraps `emit_function` for all) and for the hot ones. So the equivalent exists and **no extra barrier is added**; it holds only in builds with `A64_POLLING` (the game's; a build with `--no-polls`, or the tests that compile without it, have no such protection: not a case that ships). Not measured by a compile of a spin loop here (no build was allowed); inferred from the declarations.

## 2. The option `A64_HOT_FLAGS` (lift time, on by default; `=0` off)

`nx2/guest_locals.py`: `keep_hot` records `lifter.hotflags` = the hot functions that no edit, gate, splice or code-below-the-entry named (`keep_mentioned`, `keep_spliced`, `keep_entered_below` put those in `no_local` before it; they stay as they are, so **no gated or hooked function's text and no hash change**). For each function of the set `localize_regs` does, in this order:

1. the hot passes on the text (`hot_text`, the FP blocks, the native names) as `A64_HOT_LOCALS` does, so their shapes still read the context text (`_pre_hot` stops the lift's later call from applying them twice);
2. `fuse_flags`: the remaining `{ if (!a64_fcmp32(c,A,B)) <exact block> }` becomes the lift's own local-flags form (`a64_fcmp32k` returns a code, the flags are assigned as text, the exact block stays in the `else`: the same text `vectorize_fcmp` writes when flags are locals), and `a64_bk_fcmp_commit(c, x);` becomes the four assignments; if any flag helper (`a64_fcmp_set`, `a64_set_nzcv`, anything named `nzcv`) is still in the text the function is left as before (flags in the context): fail safe;
3. the kit's renaming of `c->n/z/c/v` to `fn_ fz_ fc_ fv_`, declared at entry from the context, stored back at the marks of tail calls, indirect jumps, SVCs and traps, and reloaded after an SVC; the general and vector registers as before (context, or locals when `A64_HOT_LOCALS=1` too: both options compose; the vector registers stay in the context in both).

Control flow is the same (no branch is added or moved: the PGO profile's function hash is unchanged by a rename of stores; this is argued, not checked, until a build shows the profile used). **Exactness argued**: the same assumption every other function of the game already runs on (a call and a return leave the flags undefined; nothing reads a callee's flags); the only text that changes is where a flag is stored. Check: `tests/test_guest_locals.py` `check_hot_flags` (the switch, the helpers' texts, nothing left that `FLAG_REF` does not rename); passes. The statement-expression form of the FCMP fast path (`({ ... _fk != 0; })` in place of the call) is used, not a match on the exact block: the dead-flag pass leaves different flag stores in the exact block of different sites, so a pattern on it missed most sites (the first build's differential run showed an FCMP function unfused).

## 3. What was run (builds lf1a = the option, lf1b = control, the same tree 71df2389e but for the variable; lift 14 minutes each)

- **Static, all 1,726 hot functions** (`E:\OOT\scratch-liftincount_all.py`, a copy of JOBS8's): context stores of the "other" fields (flag bytes, FPCR) 182,910 -> 43,554 (-76 %), loads of them 134,588 -> 136,754 (+1.6 %, the entry loads), instructions 11,377,793 -> 11,014,587 (-3.2 %), code 55.96 -> 54.19 MB (-3.2 %); general-register context stores 658,287 -> 628,369, loads 472,096 -> 478,058; vector traffic, host stack and calls within 1.5 %.
- **Gates**: the lift log's NOT-gated count is 48 in both builds, and the set of "not hooked" warnings of the first pass (97 lines with the NOT-gated ones) is identical, text for text, in both: the option moves no gate hash and unhooks nothing (no gated, hooked or edited function is touched: `keep_mentioned` and the others keep them in the context). "locals: 170 functions that hold an address the text edits name" (JOBS8: 164: the tree moved).
- **Replay checks** (`HL_MATH_CHECK=1`, lf1a, 100 s a scene, save, map line confirmed, scripted and keyboard-deaf, pictures every 1,200 presents, the last of each looked at: Market, Kakariko, Kokiri and Field look normal): Market_Child 43.3 M calls compared, Kakariko 25.2 M, Kokiri 16.4 M, Hyrule Field 11.3 M (the first Field run did not get into the world: the harness "failed", no map line: rerun, `HyruleField_Child`), **0 mismatches in all**; the fpsr-differs counters (14 for the first unit, 5 for another, etc.) are the same in the control build's Market run (lf1b), so they are not the option's.
- **Differential test** `engine/tests/test_hot_flags_diff.py` (game-free; random hand-assembled functions assembled by clang for aarch64, lifted by the lifter's own pipeline once per variant, compiled and run from 12 random states each; compared: x0-x8, x16-x30, sp, v0-v15, FPSR and the memory; flags dead at calls and returns, x9-x15 scrubbed as the ABI says): variants A context, B `A64_HOT_FLAGS`, C B + `A64_HOT_LOCALS`, D every function with locals, each with and without the FP blocks (`A64_FPX_BLOCK`): 8 programs x 12 states (and 12 programs on an earlier version of the test, whose C / D differences were its own generator keeping x9-x12 across calls, fixed): all equal. It skips itself where capstone, llvm-mingw's clang or Windows are missing (the suite's system python has no capstone: run it with the builder's python).
- **Windows suite**: 606 passed, 3 failed (the three known: `nx2/test_nup_read_name`, `nx2/test_nup_paths`, `tests/test_renderer_new_handler`), 65 skipped.
- **Cost** (speed lease, A B A B A B, one warm-up pair thrown away, `HL_FPS_LIMIT=360`, `HOS_THREAD_TIMES=30`, job trace at 100 s, `jobphase.py` and `tools/bench/crit2.py` of refactor/crit-path; CPU a frame = the threads over 5 % of a core of the last 30 s window, over the fps; medians of 3 pairs, control -> `A64_HOT_FLAGS`):

| | Market | Field |
|---|---|---|
| fps | 149.3 -> 148.8 (runs 179.7, 146.5, 149.3 / 146.9, 148.8, 152.0) | 161.5 -> 159.9 |
| process CPU a frame, ms | 42.2 -> 42.1 | 34.7 -> 34.8 |
| player's job, us | 614 -> 621 | 507 -> 491 |
| critical-path cycle, ms | 9.49 -> 9.45 | 7.29 -> 7.49 |

  Noise of this PC is larger than the effect (the control's Market runs span 146 to 180 fps). A pilot's build and another agent's game ran on the PC before the lease, one analysis script ran during the Field arm. **No measurable change in the frame, none worse.** Ticks a call of single functions were not taken (no timer exists for functions that are not gated).
- **Default**: on, by the owner's rule (an exact change that lowers work, with the frame not worse). Exact is: the checks above, and the same assumption every other function of the game already runs on (nothing reads a callee's flags). Inferred: that the PGO profile still applies to the hot functions (the branch structure is unchanged; the lift's text carries the same blocks; not verified by a compile warning count).

## 4. Next steps

1. **V registers in host registers** (TotK `vlocals.py`, `--v-locals 8`): a game-free microbench first (`tools/bench/lifter_mb --locals` with the K most used vector registers of a kernel as one 128-bit local, read whole by the next block), because JOBS8's two-word locals stalled; only if a 128-bit local does not stall, give the FP blocks' loads and stores (`a64_block.py`) local sources. Not started.
2. Not done: tick counts a call of f_801d99a0 / f_80168320 and two Havok leaves (no timers; would need a gate or the sampler's shares), the WSL suite (see the report).

## 5. Step 2 started (LIFT2): the microbench of 128-bit vector locals (game-free)

`tools/bench/lifter_mb/lifter_mb.py --vlocals [--vcalls]`: the hot text of ten synthetic kernels with every vector register it names held as one `__m128i` local (loaded at entry, FP-block loads read it whole, commits assign it, other uses through its address, written back at the end); with `--vcalls` v0-v15 are stored before and reloaded after an external call between the 8 repeats, in both variants. Speed lease, ns per guest instruction, context -> locals, state equal in all kernels. **No store-forwarding stall.** No calls: fpchain 1.69 -> 0.90, dot3 1.04 -> 0.55, divmul 2.76 -> 1.68, fnegvec 2.52 -> 0.90, ldst 1.72 -> 0.93, ldq 3.66 -> 1.73, schain 1.35 -> 0.94; FP-block kernels navmesh +12 %, vec3leaf -4 %, dotelem -2 %. With a call: fpchain -17 %, dot3 -36 %, fnegvec -45 %, ldst -45 %, schain -20 %, ldq 0, navmesh +15 %, vec3leaf +4 %, dotelem +4 %. Idea credited to totk-pc-recomp `vlocals.py` (MIT). Next: the lift-time pass in `nx2/guest_locals.py` for the hot list, then the static counts; the navmesh +12-15 % (block kernels with many live registers) to be understood first. Nothing in the lifter changed yet.

## 6. Step 2 built (LIFT2): `A64_HOT_VLOCALS=1`, static counts (build lf2a; control lf1a = the same tree without the option)

Option (lift time, **off**): `nx2/guest_locals.py` `hot_vlocals()`; `nx2/nativefp.py` `localize_regs` with `WIDE` (each vector register a function names is one `__m128i vN_` local loaded at entry with `a64_vl_ld`; an FP block's `a64_bk_ld(c->vreg[N])` is the local, its commit `a64_bk_st` becomes `a64_vl_st(&vN_, ..)` (A64_OPAQUE kept); any other use, a helper's pointer or a word, goes through `((uint64_t *)&vN_)`; at the lift's marks v0-v15 that may have changed are written back as one 16-byte `a64_vl_put` before calls, returns, tail calls, indirect jumps, SVCs and traps, and read again after calls and SVCs; v16-v31 dead at calls and returns as in every function with locals) and `NOGPR` (the general registers stay in the context unless `A64_HOT_LOCALS=1` too). The functions an edit, gate or splice names are left in the context as before (gate lines: NOT-gated 48 and the 49 "not hooked" lines identical to lf1a). Needs `A64_NATIVE_FP` and `A64_LOCAL_VREGS` (the helpers live in nativefp's header).

Exactness: `tests/test_guest_locals.py` (the switch and the text), `tests/test_hot_flags_diff.py` now with vector and scalar FP runs (v0-v7 live across calls and branches, v16-v19 temporaries, loads, stores, FMLA by element, DUP, EXT, FADDP, FCMP and its branch) and variants E (`A64_HOT_FLAGS` + `A64_HOT_VLOCALS`) and F (+ `A64_HOT_LOCALS`): 8 random programs x 16 states, blocks on and off: **all equal** to the context variant. (Variant D, every function with locals and no hot list, differs from A in these runs because its exact FP paths differ from the hot functions' native ones: with `A64_NATIVE_FP=0` it is equal; D is out of the default set.) Not yet run: the replay checks and the scenes.

Microbench (`lifter_mb --vlocals --native`): the exact FP helpers' cold fallback takes the local's address, so the earlier navmesh +12 % was the bench's own text; with the game's native helpers navmesh / vec3leaf have 16 / 10 % fewer instructions (timing to be redone).

**Static counts, all 1,726 hot functions** (`bincount_all.py`, lf1a -> lf2a): vector context stores 209,255 -> 148,193 (-29 %), vector loads 182,202 -> 177,054 (-3 %); general-register context loads 478,058 -> 446,021 (-7 %), stores 628,369 -> 576,344 (-8 %); flag/other loads 136,754 -> 114,011; **host stack loads 380,098 -> 524,464 (+38 %), stores 110,471 -> 250,092 (+126 %)**; instructions 11,014,587 -> 11,330,058 (+2.9 %); code 54.2 -> 56.1 MB (+3.6 %); calls unchanged. About 170,000 context accesses are gone and about 284,000 stack accesses came: 16 XMM registers cannot hold the locals of 100,000-instruction functions, as with JOBS8's general-register locals. **The static picture is not a win**: not turned on by default; per-function selection (small functions, or the K most used vector registers as TotK's `--v-locals 8`) is the next step to try, then the replay checks and the interleaved cost only for a variant that is not worse statically.

## 7. Step 2 restricted (LIFT2): K most used vector registers, then only the functions that win

Static counts, all 1,726 hot functions, against lf1a (`A64_HOT_VLOCALS=1`): all vector registers (lf2a) stack loads +38 % / stores +126 %; `A64_HOT_VLOCALS_K=8` (lf2k8) vector context stores -26 %, stack loads +18 %, stores +102 %, instructions +1 %; K=4 (lf2k4) vector stores -21 %, stack loads +15 %, stores +84 %, instructions +0.7 %: **none a static win for all functions**. Per function (`E:\OOT\scratch-lift\select.py`: context plus stack memory operations fall and instructions do not grow over 1 %): with K=8, 348 functions win (net 87,000 fewer memory operations; they carry 17.5 % of the executor samples of JOBS7's Market and Field traces; the hot list is 61.7 %), with all vectors 262 (14.1 %). `A64_HOT_VLOCALS_FUNCS=<file>` (`f_<address>` a line) applies the option to those only; the others are written as without it. Build lf2s (K=8 on the 348): vector context loads -16.7 %, stores -19.0 %, general-register context -2.8 / -3.0 %, flag and other loads -2.3 %, stack loads -1.8 %, stack stores +24 %, instructions -0.5 %, code -0.85 %, gates unchanged (NOT-gated 48). Replay checks (HL_MATH_CHECK=1, 100 s a scene, saves, maps confirmed): Market, Kakariko, Kokiri, Field 0 mismatches (summed report lines about 198 M, 134 M, 92 M, 94 M compared); the four scenes' last pictures look normal. The list is the selection of this tree's lift (it is a list of guest function addresses; a new lift re-derives it with select.py).

# Twenty-first session (RECRUN1, 5 December 2026): what the recording copies cost, measured

Build `rr1a` (main f56c6e339 + the diagnostic of `HL_REC_LOCK_STAT=1`, which now also logs the copies' own time: EndRecording's flatten, CallCommands' inline copy, `HOS_NVN_CALL_REF`'s expansion at the submit, `resolve_deferred`). Market, 70 s scripted runs, uncapped, one pair, totals since process start (about 15,000 presents each), all threads summed.

| | flatten | inline copy (CallCommands) | submit expansion | total | MB moved |
|---|---:|---:|---:|---:|---:|
| `HOS_NVN_CALL_REF` off | 0.95-0.98 s | 1.41-1.42 s (11.1 M calls) | 0 | 2.39 s | 13.5 + 10.5 |
| `HOS_NVN_CALL_REF=1` | 0.26 s | 0 | 1.34 s (15,080 expansions, 89 us each, on the submitting thread) | 1.59 s | 3.4 + 5.3 |
| `HOS_NVN_CALL_REF=1 HOS_NVN_CALL_REF_CHECK=1` | 0.22 s | 0 | 5.16 s (the check hashes every byte) | | |

Per frame (about 15,000 frames): all the recording copies together cost **0.16 ms of CPU a frame spread over six recording threads** (off), 0.11 ms with CALL_REF, of which 0.09 ms land on the thread that submits. So the copies are not a lever for the frame: the best exact cut, CALL_REF, saves 0.05 ms of CPU a frame in total, and moves the largest part from six parallel workers to the submit thread (the expansion is needed at all because `resolve_deferred` writes the game's handle arrays into the submitted copy, which a shared callee copy cannot take). It stays off. A bigger first segment is not a lever either: segments are per command buffer and kept between recordings (one regrowth per buffer). The `get_replayed` try-lock was not done: the ask is at most once a millisecond (11 us).


# RECRUN3 (5 December 2026): the physics probes, the culling poll, the order thread (main PC)

Order: cut the module runner's chain and the order thread together. RECRUN2's own numbers (chain -0.29 ms in the Market, cycle -0.14 ms, fps unresolved; the Field did not move because its chain waits on the order thread) are in E:\OOT\scratch-recrun\REPORT2.md, not in this file.

- Kept: the ~30 `HL_PROBE_HOOK`s of `host/hl_math.c`. 21 hooks that only count are `HL_PROBED_HOOK` (in the lift only with `HL_PROBES=1`); in the two mixed ones (`8177b2a0`, `81785c60`) a label written with a `~` suffix is left out unless `HL_PROBES=1`, while the labels the solver, rows, rows7, tail copy, `dl_arrive` and `dl_hook` checks use stay (ids do not move: the index counts skipped tokens). Cost sampled before: 0.013 to 0.014 ms a frame of CPU summed over threads (14 of 3451 Market and 14 of 6473 Field frames), the rest of `hl_math_probe_hit` was the culling heads already cut. Proof: `HL_MATH_CHECK=1`, Market and Field 100 s each, 0 mismatches, all kept counters still fire (rows 923,426 Market / 623,273 Field); `tests/test_scan_hook.py` has 2 new tests.
- Nothing to cut: the culling poll. `HL_CULL_WAKE` is already on; samples under `hl_cull_jump` are the five idle participants waiting; crit2 poll lag 0.022 ms Market, 0.023 Field.
- Measured, not kept: `RX_VK_REAP=1` (Market, -2 fps: 122.0 vs 119.9 fps50); `RX_VK_FINE_SEGMENTS=1` as default on a 16+ thread CPU (Field: order-thread submit -0.3 ms, 5.2 to 4.95, but fps50 135.6 vs 135.9, unresolved; Market draw +0.2 ms); `HL_SCAN_PEEK=0` vs on: +1.7 fps (+1.4%) for peek on, path of 0x80083960 -0.25 to -0.33 ms, borderline.
- The order thread, from the job timeline (RX_VK_TL): Market cycle 9.72 ms, order thread in replay runs 3.33 ms (big command buffer 2.60: dry pass 0.73, own segment 1.27); 0.8 render-target images made and destroyed a frame cost about 0.6 ms of it (vmaCreateImage / BindImageMemory, destroy_image). Field cycle 7.11 ms, order thread 1.90 ms (own segment 0.48, join 0.54), `collect_mu` waits behind capture scans 3.3%, and the chain waits 1.78 ms for the answer to the game's culling read because the big command buffer is replayed in pieces that stop at event waits. Next step: pool the Market's render-target images (kIdlePresents is 8; `RX_VK_DEPTH_BUCKET` / `POOL_IDLE` were not exact), and start the Field's second piece before the small command buffers.


# RECRUN4 (5 December 2026): the Market's render-target image churn, the Field's collect_mu wait (main PC)

- Why the Market makes ~0.8 render-target images a frame (`RX_VK_POOL_SHAPES=2`, a diagnosis added: why each made-new image missed the pool; `RX_VK_POOL_TRACE=<path>`: every need and release, to simulate other bounds offline with `scratch-recrun\poolsim*.py`). Market, 100 s, 20,932 made new (1,632 of them the first of a key; 1,632 shapes in all, the character depth maps' sides change every frame); 4,305 had an image of that key still waiting for the GPU (not usable without proving the old use ordered before the new one: not done); 14,826 had a key whose image the pool had given back for idleness (8 presents), 8,900 of those more than 128 presents after the last give-back; `destroyed by the bound`: 0. Cost on the thread: destroying a pooled image 90 to 170 us (1 MB and less, to 16 MB), creating 110 to 195 us (RX_VK_POOL_SHAPES=2 timings), about 0.3 ms a frame in all. Nothing on the sizes can be matched: the exact reuse is by the whole create info.
- Offline on the trace (Market, 6,621 present windows): idle 8 22,485 made new; 64 presents 14,534 but 698 MB mean held; 128 presents 13,025 and 1.2 GB; i.e. a longer idle for every image is what `RX_VK_POOL_IDLE` was, +620 MB. By size it is cheap only for the small ones: images of 1 MB or less kept 200 presents within 64 MB: 17,800 made new (-21 %) for about +46 MB held on average (simulated).
- Kept, on by default (the owner's rule: an exact cut that lowers work): `RX_VK_POOL_SMALL_MB=64` / `RX_VK_POOL_SMALL_IDLE=200` (`target_pool.h`, `pool_trim`): an image of 1 MB or less waits 200 presents instead of 8 while the small images held stay within 64 MB (the oldest of those past 8 presents go first when over), and the usual bound, the pressure rules and the reuse (the same full create info, put into GENERAL from UNDEFINED and cleared as a new one) are unchanged. `=0`: as before. Measured (same binary, switches off against on, rr4f, 3 interleaved pairs of 100 s, speed lease): Market made new 21,000 -> 16,800 a run (-20 %); the pool holds 61 -> 80 MB on average, the small part 4 -> 23 MB (cap 64); the VRAM used by the process 3,285 -> 3,336 MB on average over the samples; Field and the other scenes: the pool is empty there, no change.
- Kept, on by default: `RX_VK_COLLECT_PEEK` (host API 26, `collect_peek_in`): `memory_collect_written` reads the marks outside the captures' ranges first (the same gaps as `RX_VK_COLLECT_GAPS`) without taking `collect_mu` and without clearing anything, and when none is set it takes neither the marks nor the lock. Exact: a collection that takes nothing has no window (it clears no mark, stamps no page, has none to mark again, `collect_mu`'s own comment), and a mark set after the read is the next collection's, as a write after a take always was. When any mark is set (or the host cannot tell) the take is as before, with the lock. In the Market and the Field every collection found the gaps clean (6000 of 6000): the order thread no longer waits behind a capture scan there (the wait was 3.3 % of its samples in the Field).
- Proof: `RX_VK_DRAW_CHECK=1` differing 0 on Market, Field, Kokiri, Kakariko (68, 58, 66, 60 million lookups; partial-descriptor check 0 differed; rb-early check 0 mismatches); the replay check (`scratch-phys/check8.sh`, `HL_MATH_CHECK=1 HL_MATH_LOG=1`) 0 mismatches and 0 crashes on the four scenes; pictures of Market, Field, Kokiri, Kakariko looked at; `tests/test_vk_collect_window.py`, `test_capture_claim.py`, `test_collect_fast.py`, `test_wb_stamp.py` (API 26) and `test_target_image_pool.py` / `test_target_pool_cap.py` (idle_for) pass.
- A/B (one speed lease, same binary, 3 pairs each, uncapped, last 50 s): Market fps50 123.8 -> 125.6 (+1.8, +1.5 %; 3 of 3 pairs, +1.5 / +1.9 / +2.1), low 1 % 87.9 -> 94.0, submit 5.89 -> 5.63 ms, crit2 path (job 80083960) 3.15 -> 3.08 ms, cycle 8.59 -> 8.52 ms. Field fps50 136.6 -> 136.7 (pairs -1.4 / +0.3 / +1.2: unresolved), submit 5.13 -> 5.04 ms, crit2 path 3.55 -> 3.50 ms, cycle 7.15 -> 7.12 ms. Order thread in replay runs (RX_VK_TL, 5 cycles each: noisy): Market 2.82 -> 2.52 ms a cycle, Field 3.08 -> 2.50 ms.

# LIFTREG1 (5 December 2026): guest registers as locals, selected by static net (main PC)

Switch (nx2/guest_locals.py). A64_HOT_LOCALS is now a mode: unset = "listed" (default; only the functions in nx2/hot_locals_funcs.txt, 6 locals), `1`/`all` = every hot function (the old JOBS8 variant), `leaf` = hot functions without bl/blr (4 locals), 0/off = none. Companions: A64_HOT_LOCALS_N (3/4/6), A64_HOT_LOCALS_MAX (cap, 0 none), A64_HOT_LOCALS_FUNCS (a names file or `all`).

Static counts over the whole lift (ctx + host stack accesses, vs lo0):
- leaf-only (4 locals): about 1 % of the hot context traffic is in leaves; net +0.4k to +1.1k, a no-op.
- small-function caps: -1.7k at <= 200 insns, -8.9k at <= 600.
- all hot (6 locals): -26k net; huge functions lose (+17k to +29k each), the rest win.
- listed (297 functions with static net <= -50): -87k accesses (-6.8 % of ctx + stack), instructions +0.0 %. Confirmed on the real exe (lr1a vs lo0: -87.9k).

Build lr1a: gated/hooked counts equal to lo0, no "NOT gated"/"not found". Exactness: differential tests (20 variants equal), check8 replay 0 mismatches, DRAW_CHECK differing 0 on 4 scenes, pictures equal.

A/B (3 interleaved pairs, uncapped, last 50 s): Market fps50 121.4 -> 122.1, Field 137.2 -> 136.9 (-0.2 %); Field job 80083960 3.50 -> 3.65 ms (+4 % in 3 of 3 pairs, offset by a lower vcore wait). Sampler, Market: selected set self time -5.2 % per frame, other hot code -0.2 %. The Field sampler run of lr1a was cut short (133 rounds) and is not usable.

Register-file reading: the A/B cannot separate 24 % from 8.7 % (the predicted gain is at most about 1 %); the flat fps fits the 8.7 % reading (guest loads dominate) better.

Decision: exact and lowers work, so ON by default (owner rule, 5 Dec); A64_HOT_LOCALS=0 turns it off. Watch: the Field culling job 80083960 +4 %.
