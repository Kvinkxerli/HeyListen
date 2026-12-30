# NATIVE batch 1, group C (5 Dec 2026): hot game functions as exact native units

Group C of the NATIVE batch (brief `BRIEF-NATIVE-B1C.md`, ranks 6, 11, 12, 16 and 18 of `HOT40.md`). The guest addresses are named;
no game text is quoted. Switches: `HL_MATH=0` (nothing native), `HL_MATH_UNITS=basis` (the unit native), `HL_MATH_CHECK=1` (the
replay check), `HL_MATH_TIME=1` (every call timed), `HL_B1C_BASIS=0|1` (the one unit), all read by `host/hl_b1c.c`.

## basis: 0x814f9460 (rank 18), native unit

What it is: a leaf over an array of 0x50-byte records into an array of 0x60-byte ones (descriptor in x0: the records' address at +0,
the 16-bit count at +0xa, a flags byte at +0xc; x1 the output). A record whose float at +0x44 is below 1e-5 in magnitude is skipped;
the others get the +0x40 word's bits 23 to 27 into the output's first word (then flipped), two doublewords and one vector copied,
and three 4-float rows at +0x20, +0x30 and +0x40: the rotation matrix of the quaternion at +0x20 (flags bit 1 or 2), or an
orthonormal frame from the vectors at +0x30 and +0x20 (a normalised, then b x a normalised, then their cross product; the
cross products are fused multiply-subtracts, one rounding). A record whose sum of squares is zero stops where the guest stops, its
copies already written.

Native: `engine/native/src/math/Basis.cpp` (header `hl/math/Basis.h`, C surface `hl/c/hl_b1c.h`), each record the guest's vector
operations in its lane order on the blocks of `hl/math/Vec.h` (tested once at the end of the call by the translation's own fast-path
rules); the fused multiply-subtracts are the hardware's (`_mm_fnmadd_ps`, one rounding as the guest's, a zero sum from cancelling values
is +0 on both). The whole array is computed first and stored after, so a call that gives up writes nothing. Declined (the translation
runs): an FPCR with a bit but FZ, a count of 0, the descriptor inside the output, buffers overlapping, any NaN, infinity or subnormal
input and any result outside the rules (a tiny result, an overflow). The fourth lanes are zeros the guest computes from zero operands and
the unit stores. The cumulative FPSR gets IXC, as the other units do.

Test: `engine/native/tests/basis_test.cpp` (a reference written from the description, 4,000 random and special-value calls, overlap
and decline cases). Replay check (the game's translated function run on the same input, every byte of the output range and the
FPSR compared): see the table in the report of the session (`build/s5` logs `b1c-ck*`).

### Result (main PC, 5 Dec 2026, build b1c2, `HL_MATH_CHECK=1 HL_MATH_UNITS=basis`, 110 s runs, each scene with its save)

| scene | calls compared | declined (value rule) | mismatches | FPSR differs |
|---|---:|---:|---:|---:|
| Market (market-mid, market-spin; map Market_Child) | 156,181 | 2,796 (1.8 %) | 0 | 0 |
| Kakariko (kakariko-village, castle-move) | 48,400 | 505 | 0 | 0 |
| Kokiri (kokiri-village, kokiri-idle; map KokiriForest_Child) | 41,548 | 0 | 0 | 0 |
| Field (hyrule-field, hyrule-walk; map HyruleField_Child) | 631 | 3 | 0 | 0 |

A call has about 150 records in Market (23.9 M records in 159 k calls). Cost a call, Market, `HL_MATH_TIME=1`, whole call timed from the
gate: native 14,900 ticks (declined calls, 1.1 %, 79,000 translated), translated 62,400 and 53,000 (two runs): 3.6 to 4.2 times cheaper,
about 47,000 ticks a call saved, 17 calls a frame at 105 fps: about 0.27 ms of CPU a frame summed over the executors (HOT40: 0.25 ms).
On by default (`HL_B1C_BASIS=0` or `HL_MATH_UNITS` without `basis` turns it off). The first version of the kernel (scalar Guard, 287 / 142
ticks a record offline) was checked too (Market 182 k, Kakariko 18.8 k calls, 0 mismatches) and replaced by the lane version (86 / 59).

## The other four functions of the group

- **0x808226e0 (rank 11), skipped: already covered.** The occlusion rasterizer's cell loop and Hi-Z pyramid are the native unit `occ`
  (`engine/native/src/math/OccRaster.cpp`, hook inside the translation, native by default, `HL_MATH_OCC=0` turns it off); HOT40's rank is
  from build `mw1d`, before it. What stays translated in the function is its setup around the hook.
- **0x8003dac0 (rank 6), skipped.** Not one loop: 2,899 reachable instructions, about 300 branches, a 12-way jump table on a type word,
  32 indirect calls and 27 pairs of calls to two tiny functions interleaved, 125 stores through game pointers (the integrate operator's
  general routine, `game-cpu.md` section 3). A native form is a port of the whole routine with the callees left translated, and no profile
  says which part of its 73 % own time to take (the lift's PGO counters would). Its only gate is the timer one (`cl_timer`).
- **0x81779980 (rank 16), skipped.** The contact Jacobian set-up (`physics-loops.md` section 13): 1,413 instructions, 480 of them
  floating point in binary32 and binary64, a record of 0x40 + 0x20 per point written into the thread's stream block, an indirect call
  of the modifier, flags built from about twenty fields of two bodies and a manifold, divisions by zero that raise DZC and OFC
  (`perf-audit.md`: 0.33 M a second, here and in 0x820e2520). Only partly read in section 13; a unit needs the whole specification first.
- **0x820e2520 (rank 12), not started beyond reading.** 455 instructions, four 32-iteration loops (eight bytes of a game table turned into
  eight floats, scaled, then compared against two running vectors, one 16-byte result updated by a select a step) under about ten
  branch variants, with the ordered compares and selects (`fcmgt`, `fcmle`, `bsl`, `bif`) that make NaN lanes matter, divisions whose zero
  divisors give infinities that a mask then drops (DZC to raise), one callee `0x820e1ae0` (the other branch's twin, 200 instructions) and a
  result in w0 (1 or 0). Called from `0x820e2350` (its one caller found in the lift) with seven arguments. A unit
  needs its own sheet of the ten variants first; the lane helpers of `hl/math/Vec.h` (gt, eqz, div, sqrt, fused through `_mm_fnmadd_ps`)
  cover every operation it uses.
