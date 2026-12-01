<!-- Copyright (C) 2026 Sacrappy -->
# Render cost: what the game's own passes and dispatches cost the PC 3050, and the cuts (RENDER1, 1-2 Dec 2026)

Question (owner, 1 Dec): the RTX 3050 is about three times the console's GPU, and its frame at 1440p / 100 % is GPU-bound, almost all of it the
game's own passes and compute dispatches as our translator and replay run them. Where does the card lose that margin, and what can be cut
without lowering the render resolution and with the picture identical?

Sources (no number here is new unless marked "run"): `gpu-pass-cost.md`, `gpu-cost-3050.md`, `shader-gpu-cost.md`, `shader-efficiency.md`,
`research/gpu11-fixed-gpu-cost.md`, `research/pass1-pass-map.md`, `research/occlusion.md`, the 3050 per-pass block of the GPU11 run (Market, 100 %,
`PASS_TIMING=2`, serialized: shares count, sums are ~8-15 % above an unprofiled frame), the CHAIN1 numbers (Market / Field, 8.9 / 8.5 ms of passes,
4.06 / 3.34 ms of dispatches), and one run on the main PC with the probe build (`rn-p`, `rn-g`, below).

## Findings that change the picture of the problem

1. **A float atomic add is a compare-exchange loop on NVIDIA here.** `RX_VK_NATIVE_FADD` (Longshot's default on NVIDIA: 0.4-0.6 ms, 7 %, in Kakariko
   on an RTX 4090) is off on NVIDIA in this renderer "until measured" (`vk_main.cpp`, `native_fadd_wanted`). The SPIR-V of the slow single-group
   program (the writer of the 0x40 result slots, 16-18 dispatches a frame, 48 us each on the 3050 against 6 us on the 5070) ends with 128 invocations
   (one workgroup of 128) each adding one float to the SAME word through a loop of compare-exchange (up to 1024 tries): the invocations queue on one
   address. That is the whole 0.78 ms (Market). The buffers it binds are device-local mirrors (`RX_VK_BIND_PROBE`, run `rn-p`), so memory type is not
   the cause (the CHAIN1 hypothesis is closed). The same loop appears once in the exposure meter's sum program (0.20 ms, one workgroup of 256), in the
   two fog programs, the temporal network and others (one `OpAtomicCompareExchange` each in the SPIR-V of the Market's top programs).
2. **The occlusion gate (OCC1) is already on by default and works** (run `rn-g`, plain run, Market: 614 render conditions a frame, 491 gated draws,
   42-44 % of the gated draws and 24-25 % of their indices skipped by the GPU). `decouple-cross-frame.md` D7 ("not produced, every report 4096") is the
   state before OCC1. **The serialized `PASS_TIMING` tables of every document above are taken with the gate OFF** (a `PASS_TIMING=2` run shows
   "0 draws gated": the timing path replays serially and the gate needs the parallel replay), so the pass shares overstate the scene passes by the
   hidden objects' draws. Unserialized "GPU time" lines are right.
3. **The scene passes are 2560x1440 because the game sizes its frame from the output** (`output_res` 1: 2560x1440 against the console's docked
   2048x1152, +56 % pixels on every full-frame target; `memory-boundary.md`). That is the render resolution, not a hidden extra: not a cut.
   The 1280x720 targets are half of it. The 12288x12288 D16 shadow atlas (288 MB) is the game's request, but only ~6 small 384x384 depth passes a
   frame draw into it (0.08 ms): its size costs VRAM, not GPU time. Shadow resolution as a quality row is below.

## Ranked table, RTX 3050, Market 100 % (Field in brackets where it differs), ms a frame serialized

| # | Pass or program | ms | What it is | What our translation / replay adds | Cut | Exact? | Effort | Switch |
|---|---|---:|---|---|---|---|---|---|
| 1 | single-group writer of the 0x40 result slots (16 dispatches) | 0.78 | per-object shadow / sample fraction: samples a depth map and a texture, adds one float per invocation into one word | the float add as a compare-exchange loop, 128 invocations contend on one address | native `OpAtomicFAddEXT` (exists, off on NVIDIA) | same class of result (float sum order is racy in both); picture to compare | none (flip a default) | `RX_VK_NATIVE_FADD=1` |
| 2 | exposure meter sum (1x1x1, 256 threads) | 0.20 | luminance sum | same loop (one CAS in the program) | same switch | as above | none | same |
| 3 | the full-screen fog/light pass full-screen pass, 11 sampled | 1.04 | fog / light, pixel bound (4x at 50 %) | none found (1.8 k instructions, 16 texture ops) | not exact (VRS, tried: blocks visible) | no | - | not worth |
| 4 | foliage / grass one-draw mesh passes (the foliage and grass passes) | 0.57 (Market) to 1.5 (Kokiri) | the game's mesh stage; 81 % mesh | workgroup copy 0.05 ms, helper hoisted already | `MESH_DIRECT` -0.05, left off; density / distance is a picture change: quality row 3 | no | - | `RX_VK_MESH_DIRECT` (off) |
| 5 | volumetric fog compute (the near fog volume 0.45, the far fog volume 0.37, the fog's resolve pass 0.07) | 0.89 | the game's fog volumes (48x36x48 and 96x72x88, the game's own sizes) | the near fog volume has 112 global-memory helper sites x 6 candidates (each ~29 instructions, 24 k effective); one CAS | hoist the candidates' ranges once per invocation in compute programs with many accesses (G5 hoisted every compute program: +2.4 ms, because most are one-access programs) | yes | S, written | `RX_VK_MESH_CS_HOIST_MIN=<n>` |
| 6 | other compute with a CAS (culling program A 0.26, culling program B 0.16, culling program C 0.08, culling program D, culling program E...) | ~0.6 | culling, skinning, particles | 16-219 CAS in the SPIR-V (narrow stores and atomics, not all float) | not studied one by one | - | M | - |
| 7 | the game's network (the temporal network mma 64x36) | 0.42 | temporal anti-aliasing network on the tensor path | none | replaced by our upscaler when on | - | - | not worth |
| 8 | 1x1x1 chains (the meter's sum program, the 1x1x1 chains, the 1x1x1 chains...) | ~1.2 | latency, a full barrier after each | no barrier of ours between them | overlap with graphics: ASYNC1 found the game's barriers forbid it | - | L | not worth |
| 9 | negation / empty-if forms in big fragment programs | 0 to 0.2 | 2.9 % of instructions are sign flips on bits, 12 % of blocks empty `if`s | the Maxwell lowering | `RX_VK_POLISH=fneg2,emptyif` (exact by construction; none measurable on the 5070) | yes | built (cherry-picked) | `RX_VK_POLISH` |
| 10 | hidden-object draws | (done) | OCC1 | - | on by default; residual: ~120 conditions a frame on windows of several draws, lights and clears | - | M | - |
| 11 | shadow atlas, bloom, fog, AO, reflection targets | 0 | game's sizes; follow the output where the game scales them | none | cannot cut without lowering resolution | - | - | closed |
| 12 | ours: write-back 0.40, msync 0.23, barriers 0.37, meshconv 0.12, rbrefresh 0.10 | ~1.2 (inflated by the timer) | readback protocol | - | the memory-layer plan's | - | - | not mine |

Not worth, with reason: the compute path for mesh stages (+0.5 ms, GPU11 matrix63); shared depth/colour geometry stage (depth twin is 5 % of the colour
pass); fog at half rate (ping-pong history: haze lost or white-out; only "fog off" is clean, and is a picture change); LOAD_CLEAR / SHADOW_SHIFT
(within noise on the 3050, matrix47); VRS (visible 2x2 blocks); barrier removal (bounded 1.4-1.9 ms, no hazard the engine can see allows it);
hoisting in fragment programs (+6.5 ms).

## The block (one build, `rn1a`), each behind its own switch, all off by default

| Switch | What | Arms for the 3050 |
|---|---|---|
| `RX_VK_NATIVE_FADD=1` (existing) | native float atomic add on NVIDIA | cut 1 and 2 |
| `RX_VK_MESH_CS_HOIST_MIN=n` (new, translator, stamp moves) | hoisted candidate ranges in compute programs with at least n global loads and stores | n = 40 |
| `RX_VK_POLISH=fneg2,emptyif` (cherry-picked from `refactor/shaderq`) | exact SPIR-V rewrites | cut 9 |
| `RX_VK_BIND_PROBE` (cherry-picked from `refactor/chain-gpu`) | log only | |

Each translator arm (`NATIVE_FADD`, `CS_HOIST_MIN`) changes the shader stamp: the 3050 runs `--prepare-shaders` once per arm before timing.
