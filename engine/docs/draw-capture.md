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
