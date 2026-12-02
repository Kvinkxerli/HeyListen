<!-- Copyright (C) 2026 Sacrappy -->
<!-- Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md -->

# RX_VK_DRAW_CAPTURE: the flat draw list and its comparison (refactor WP3, step 1)

Off by default (`RX_VK_DRAW_CAPTURE=1` turns it on). With it unset nothing is read, stored or logged beyond one cached switch read per
draw. It is a proof tool for the refactor's flat draw array; it does not change what is drawn.

## What it does

Two lists of draw records are made for each frame (code: `gpu/vk/draw_capture.h`, the hooks in `gpu/vk/vk_replay.cpp`, search for
`drawcap`):

* the FLAT list: one record per draw, made where the replay walks the stream in order without recording it (the dry pass of a
  parallel replay, or the serial walk), by a decode of the draw's payload written for the list. This is the record the flat array
  will carry: stream number, op, draw arguments, the identity of the bound program object and of the render-target set.
* the EXECUTED list: one record per draw at the point where the existing path hands it to `draw()` (a helper recorder's segment, or
  the serial walk), made from the `DrawArgs` it hands over.

At the present both lists are put in stream-number order, cut into passes (a pass is a run of draws on one render-target set) and
compared: the draw count, the pass count, each pass's count and sequence hash, and draw by draw (missing from the executed list,
executed but not in the flat list, different). The log gets `vk: drawcap:` lines: the first six frames, every 120th, every
mismatch (24 at most, the first one described), and a summary every 120 frames.

## What it proves, and what it does not

* Proves: the flat record's decode sees the same draws, with the same arguments, program and targets, in the same stream order, as
  the path that draws them, on every thread that records, in the frames that were logged.
* Does not prove: pixels (the pictures stay the proof for that); order beyond the stream numbers (both lists use the replay's own
  counter); anything on a machine or a scene that was not run; resolved pipeline or texture identities (the record has none yet).

## Cost while on

One mutex and a copy of a 112-byte record per draw on each side, and a sort of the frame's records at the present. Off: none.

## Step 2: RX_VK_DRAW_CAPTURE_KEY=1, the program key in the record

Off by default; it turns the capture on too. The flat record gets the program key that a draw in that state resolves to. The dry pass
(or the serial walk) asks `program_for` for it, once per state: the answer is kept while the program object, the render targets, the
texture generations, the registrations and the vertex inputs stay (`drawcap_key_for` in `vk_replay.cpp`, `drawcap_resolve_key` in
`vk_draw.cpp`, which makes the colour types and takes the same lock as `draw()`). The executed record gets the key `draw()` itself
found (0 when the draw is left out before its lookup). The key is part of the record's hash, so a frame is EQUAL only if every draw's
resolved key is the same on both sides.

The log also says what the lookups cost: `draw()`'s calls and time, and the dry pass's resolves, kept answers and time (a relative
figure: the ratio of the two). The extra cost while on is the dry pass's resolves and two clock reads per draw.

Reading of the first runs (laptop, Field and Market, 2,760 and 4,560 frames): every key equal, so a draw's program is a function of
the state the dry pass sees. But a kept answer served only 47 % (Field) and 41 % (Market) of the draws, and the dry pass's resolves
cost as much as the draws' own lookups (Field 100 %, Market 79 % of their time): resolving by state change as defined here does not
make the lookup cheaper by itself; the state it is keyed on changes too often (the texture generations).

## Step 3: RX_VK_DRAW_CAPTURE_KEY_MASK=1, what changes the kept answer, and the lookup taken apart (a measuring tool)

Off by default; it turns step 2 on. The log adds: why a kept answer did not stand (nothing kept, program, targets, registrations,
vertex inputs, textures), the texture changes by stage, and draw()'s lookup taken apart (the ParLock wait; program_for's calls by
duration). With the mask on, only the texture generations of the stages the program's answers are read from (`prog_front_mask`)
decide.

Measurements (laptop, 1 Dec 2026, build wp3e, Field 2,640 and 3,360 frames, Market 4,560 frames, every frame EQUAL in the exact and in
the mask mode, 0 save differences). An earlier build had a bug in the kept answer (a mesh draw after a plain one took the plain one's
key); its "different" counts are not results.
* The stage mask is sound but gains nothing: 8 draws in 2,000,000 were kept through another stage's texture change. The texture
  changes are all in two stage slots (about 77,000 and 145,000 in Field), both of which the answers are read from.
* Why a kept answer did not stand (Field, exact mode): the program changed 52 %, the textures 38 %, a plain/mesh switch 2 %, the
  vertex inputs and targets almost never. About half the draws change the program from the draw before; a better key cannot keep
  those.
* draw()'s lookup is 4.1 to 4.5 us a draw (summed thread time): the global ParLock around it is 25 % (Field) to 36 % (Market) of
  that (one earlier Market run: 75 %); program_for's 63 % of calls under 1 us are 3 % of the time, the 19 % that take 4 us or more
  are about half of it. The dry pass's resolves cost 66 to 85 % of draw()'s own lookup time: resolving by state change does not pay.

## Step 4: RX_VK_DRAW_CAPTURE_LISTS=1, are the lists called into the stream the same as when they last ran? (lever (b), a measurement)

Off by default; it turns the capture on. `nvnCommandBufferCallCommands` copies the called recording into the caller, so the replay's
stream has no list boundaries. With this switch the host writes an uncounted `NOP_CALL` marker (`nvn_p_call_mark`: the handle and the
bytes that follow) before each copy, in the same way `HL_UBO_CHECK` leaves its records; the replay ignores `NOP_CALL` as before, and
the counted sizes the game reads are those of a run without the marker. The replay's walk without recording (not a worker) follows
each outermost list's extent and its draws' stream numbers; the executed record of each draw gets the Vulkan-visible state without
the uniform data (in six parts: textures and samplers, vertex inputs, fixed-function and target state, storage buffers, texture
registrations, uniform sizes) and the bytes of the uniform buffers its program reads (up to 4 KB each, read as the draw reads
them). At the present each list is known by what it draws (the draws' arguments, programs and targets, in order: the bytes of its
records carry per-frame addresses and never repeat) and is compared with the last time that sequence ran: first time, unchanged,
only its uniform data changed, other state changed. A line every 120 frames, for those frames.

Measurements (laptop, build wp3i, Field 3,000 and Market 3,960 frames, every frame EQUAL, saves 0 differences):
* 81 to 85 % of the draws in a Field scene (about 1,700 of 2,100) and 83 to 96 % in the Market come from called lists.
* By draw sequence 83 % (Field) of the draws in lists are a sequence not seen before in that window, 15 to 19 % repeat one, and in the
  Market scene 27 to 47 % are new and the rest repeat.
* UNCHANGED since the last execution: 0.0 % of the draws in every window of both scenes. Uniform data the only change: 0.0 to 0.6 %.
  Every repeated list had other state changed, always the textures and samplers and the texture registrations (100 % of them), and
  in most the storage buffers.
* So a recorded segment kept for a list that runs again unchanged would serve none of the frame's draws. Lever (b) does not pay on
  these runs; the changing part is the texture bindings, which the list's own records set.

## Step 5: RX_VK_DRAW_CAPTURE_DRYREBUILD=1, what the dry pass makes, made again from the record headers (compare only)

Off by default. At the end of each dry pass (a big command buffer's walk before its segments) a walk over the record HEADERS of the
same stream (no payload decoded except a uniform update's bytes and an enable's flag) makes again: the stream position of every point
(each 32 draws and dispatches), the uniform updates (destination and bytes) and how many of them lie before each point, and the
places and numbers of the render conditions (an entry for each condition op, and with occ_mode 6 for each render enable op, whose
value is its payload), and compares them with what the dry pass made. Nothing it makes is used. The log gives, every 500 dry passes,
what was off and the time of the dry pass, of the header walk and of the points' copies of the state.

Measurements (laptop, build wp3k, Field 36,000 and Market 44,000 dry passes, every frame EQUAL, saves 0 differences):
* REBUILT EXACTLY, 0 differences: the draw and dispatch count, all 6,325 (Field) and 9,329 (Market) points' positions, all 14,641
  and 19,386 uniform updates with their bytes, the update count before each point, the condition entries' places and counts and the
  enables' values (102,249 and 151,870 entries), the number of conditions before each point. Also in the 35 % of dry passes that stop
  early.
* NOT REBUILT from the stream: (1) the state at each point (NvnState, about 27 KB: the texture, sampler and image handles, buffer
  bindings, vertex inputs, fixed-function state, targets, and the counters bind_gen, tex_gen, rt_serial that the walk makes by
  applying the ops in order and comparing with the value before); (2) the values of the render conditions (half of the entries,
  51,236 and 76,192): the dry pass reads the game's report memory at that moment; (3) what the walk does as it goes: the written
  marks of the targets, the events and reports it applies, the occlusion bookkeeping.
* Time (a dry pass, 127 to 136 us on average, about 10 draws and 130 ops): the header walk is 3 to 3.5 %, the points' copies of the
  state 3 to 4 % (13 to 16 us each, 0.1 to 0.2 a pass), so what is rebuildable is about 7 % of the dry pass's time and the rest,
  about 93 %, is the per-op decode and application the rebuild cannot replace without the state. No mode that uses the rebuild
  was made: it would save at most the copies' 3 to 4 % and could not skip the walk.

## Step 6: where the dry pass's time goes (a measurement under RX_VK_DRAW_CAPTURE_DRYREBUILD=1; no behaviour changed)

With the switch on the log also gives, for the draws and dispatches the dry pass passes, the time of three parts of each (the
occlusion counter's advance, `dry_mark_written` of a draw or of a dispatch, the point section with its copy of the state). With
`RX_VK_PROF_FINE=1` the existing per-op table (`a frame (fine, ops of the dry pass)`) gives every op kind's count and time.

Field, laptop, build wp3m (profiled runs; the profile's own clock reads add roughly 0.05 to 0.1 us an op, so the sums are about
twice the unprofiled dry pass of 3.0 to 3.7 ms for a big command buffer in the log's `dry pass` line):
* Per op, ns: a draw's `dry_mark_written` 875, a dispatch's 20,500, the occlusion counter's advance 129, the point section 274 averaged
  over all work ops (a copy of the state is 12 to 34 us, one in 32).
* Per frame (about 1,900 draws and 140 dispatches, from the op table's counts): the dispatches' marks 2.9 ms, the draws' marks 1.7 ms,
  the point copies 0.6 ms, the occlusion advance 0.3 ms, of a profiled 5.4 ms: the written-target marks are about 85 % of the
  dry pass, the dispatches' alone more than half. The other ops are small: report counter 0.8 ms (1,100 at 0.8 us), clear color and
  clear ds 0.3 to 0.7 ms each (their first mark of a new target, 8 to 20 us), binds 0.07 us each (6,000 a frame, 0.4 ms each kind).
* Why `dry_mark_written` is slow: for a dispatch it finds the program (`program_for`), the written images' handles and views
  (`texture_view_of`) and calls `texture_written` under ParLock for each; for a draw it resolves the targets (`targets`) and marks
  them when the targets changed. `texture_written` is not idempotent (it stores `memory_generation()` and the frame, notes the page
  map, the ledger and the write-back list), so repeating or skipping a mark is not byte-identical: no op was changed.

## Step 7: marking the written targets once per set (RX_VK_DRAW_CAPTURE_MARKSET=1, compare only; RX_VK_DRY_MARK_SKIP=1)

RX_VK_DRAW_CAPTURE_MARKSET=1 (off by default) does the dry pass's marks as before and, around each `texture_written`, takes the marked
state of the texture (the memory generation stamp, the frames written, the dry value, the flags, the page map's size) before and after.
A set (a draw's targets by its `s.rt`, a dispatch's program and the handles its written images read) seen before in the same dry pass
is a repeat: the mark that marking each set once would leave out. The ledger's and the dry-seen map's writes are idempotent by
their code (bits or'ed in; the same value stored); the page map is only added to when empty.

Measurements (laptop, build wp3n, Field 3,120 frames and Market 4,680 frames, every frame EQUAL, saves 0 differences):
* A draw's targets: 79,604 (Field) and 58,818 (Market) sets marked, 18 % and 17 % of them repeats. Of the repeated marks 98.0 % (22,437
  of 22,888 textures) and 98.6 % changed nothing; the others differed in ONE stamp, the memory generation (`gpu_gen`: 451 and 223
  textures), never in the frame stamps, flags or page map. So marking once is byte-identical except that the memory generation of
  a few percent of the repeats would stay at the first mark's value, older than the repeat's: a CPU write between the two marks
  would then count as after the GPU's write (`texture_dirty(..., max(upload_gen, gpu_gen), ...)`).
* The repeats are 22 % (Field) and 23 % to 30 % (Market) of the draws' mark time, which is 24 us a set in Field: about 0.14 ms a
  frame averaged over all frames of the run (0.62 ms a frame for all the draws' marks): below 0.5 ms, and not byte-identical in 2 %
  of the repeats. NO MODE that marks once per set was made.
* A dispatch's images: 111,473 sets, none of the repeated ones has a texture: the images are written by about one dispatch in five,
  and no image set repeats in a dry pass. The dispatch's time is its program's lookup: of 2,405 ms (Field) finding the
  program is 84 %, the images' views 14 %, the marks 2 %, at about 18 us a dispatch.
* The lookup was the thing to skip: RX_VK_DRY_MARK_SKIP=1 (off by default) does not look up a dispatch in the dry pass when the same
  bound program object (serial and code) was found ready and writing no image before. The compare mode checks that answer against the
  lookup: Field 123,027 dispatches answered, Market 48,363, 0 wrong. With it on every frame stays EQUAL (Field 3,000, Market 3,480) and
  the dry pass is not faster: a dispatch's part of the dry pass 19.1 us an op off, 18.4 us on (-4 %, inside the spread), the dry pass
  130 us against 126 us a pass. The cost is in the dispatches the answer cannot serve (programs not ready yet, or with images).

## Step 8: the program lookup of draw() (RX_VK_DRAW_FRONT_UNLOCKED=1; RX_VK_DRAW_LOOKUP_TIME=1)

Profile (laptop, Field, sampled with HOS_PROFILE=15 HOS_SAMPLE_ALL, 1,686 running samples of the renderer's threads, named from the
build's linker maps; the shares are of samples, so a share under 2 % is noise): `draw()` is 59 % of them and `program_for` 9.4 % (14 % of
`draw()`); `build_descriptors` is 36 % (11 % of the samples in its own code). Inside `program_for` (143 samples): reading the
answers' handles from the stage's constant-buffer words and their slot versions (`answer_handles_memo`) 41 %, `program_pick` 22 %, its
own code (the vertex-input hash, the compares) 13 %, the validity compares (`still_valid_from`, `still_valid`) 12 %, `codes_of` 4 %.
The structure is already this thread's flat table (`picks`, `FlatMap`) with a pair of kept answers; the 32 kept answers of
`RX_VK_DRAW_PROGFRONT` are the "direct cache" asked for, and it was inside ParLock. With RX_VK_DRAW_LOOKUP_TIME=1: a draw's lookup is
5.3 us, of which the lock is 25 % (2.5 s of 9.7 s over a run).

RX_VK_DRAW_FRONT_UNLOCKED=1 (off by default; it turns the kept answers on) looks for the kept answer before ParLock is taken. It is safe
without the lock: the table is the thread's own (thread_local), the program is immutable and read through its `ready` atomic, and
the generations it compares are atomics (`registrations_generation`) or the replay's plain counter that `program_for` reads the same
way. A kept answer stands under the rule `program_for` uses for its own pair (the program object, its stage code, the bindings'
generations or, where the answers are read from stage banks, the textures' generations of those stages, the registrations, the
uniform generation, the vertex inputs and the colour types) and is dropped when the tone map changes; nothing else invalidates it.
With RX_VK_DRAW_CHECK=1 a hit is still asked of `program_for` under the lock and the two compared.

Measured (build wp3t): compare mode, Field 617,321 and Market 751,518 kept answers checked, 0 wrong, every frame EQUAL (2,640 and 4,320),
saves 0 differences. Switch on: 41 % of the draws (798,975 of 1,953,337) are answered without the lock; the lookup 5.35 us a draw off,
4.98 us on (-7 %); the lock 2.55 s off, 2.20 s on; the kept answers inside the lock (RX_VK_DRAW_PROGFRONT=1 alone) 5.31 us (no change).
Frame time (no capture, Field, two runs each): 8.70 and 8.51 fps off, 8.86 and 8.61 on, +1.5 % against a spread of 2 % between the two runs
of one setting and 2.4 to 2.8 fps between a run's windows. The saving is 0.37 us on 1,95 M draws: about 0.2 ms a frame of thread time
averaged over the run, below 0.1 ms of wall (three recording threads): not a lever at this size. The 59 % of draws the kept answers
cannot serve change the program from the draw before (52 %) or its textures (38 %): the cost there is reading the answers' handles
again, which a kept answer cannot skip without knowing the words did not change.

## Step 9: what build_descriptors rebuilds although nothing changed (RX_VK_DRAW_DESCCMP=1, compare only)

Does the lock-free front of step 8 reach a dispatch? No: it is in `draw()` only (`!d.mesh && s.has_prog`); a dispatch looks its program up
through `program_for` directly, in the dry pass (`dry_mark_written`) and in `dispatch()`. Measured (step 7's run, Field, 111,473
dispatches): finding the program takes 18.2 us in the dry pass (84 % of the dispatch's part of it), the same with step 8 on or off
(that path does not use the front); step 7's cache of programs known to write no image answered 85 % of those lookups and the dispatch
part of the dry pass stayed at 19.1 / 18.4 us an op, so the time is in the dispatches the cache cannot answer, not in the repeated ones.

RX_VK_DRAW_DESCCMP=1 (off by default, compare only, nothing is reused): after each descriptor build the content of the writes (bindings,
types, buffers, views, samplers, layouts) is hashed and compared with the last draw's, the last 16 and those of the frame; a key of what the
build reads (the program, the bound texture, sampler and image handles and the buffer and storage bindings of its stages, the registration,
uniform-update and destroyed-texture generations) is looked up in what earlier draws of the thread built; and why the draw's own gate
(program, bind_gen, uniform updates, destroyed texture, registrations) did not reuse the last set is counted.

Measured (build wp3u, laptop; a run's draws include the loading at its start, so the times a build are inflated):
* Field: 1,229,461 draws, 10 % reused by the gate, 1,106,615 built (12.4 writes each). Built with the same content as the last draw's: 1,088
  (0.1 %); as one of the last 16: 10,815 (1.0 %); as one seen this frame: 40,716 (3.7 %). The key was seen before for 4,419 builds (0.4 %),
  0 gave another content.
* Market: 1,417,122 draws, 12 % reused by the gate, 1,245,619 built. Same as the last: 912 (0.1 %); the last 16: 12,567 (1.0 %); this frame: 29,153
  (2.3 %). The key was seen before for 8,220 builds (0.7 %) and 18 of them gave another content (0.2 %: the key leaves something out, the
  words the handle programs read from uniform memory or the textures' views made anew): a reuse by it would be wrong there.
* Why the gate did not reuse: another program than the draw before 27 %, `bind_gen` moved (a rebind of a buffer or a texture) 70 %,
  uniform updates 1 %. The builds that were the same as the last draw's content are 1,088 of 1,106,615: the draws' sets are different
  sets, each with its own uniform buffer range and textures. The 88 % that rebuild rebuild something new.
* So a reuse key would serve under 1 % of the builds, with a few wrong answers: no reuse was added, and the CPU levers of WP3 stop here.
