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
