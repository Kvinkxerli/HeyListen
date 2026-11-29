# Radeon test sheet (diagnostic test build)

This test build is for the Radeon RX 7000 card that loses the graphics card (VK_ERROR_DEVICE_LOST) a few minutes into a new game, in Kokiri Forest. It plays like the normal build when you change nothing. You change things by lines in `hookshot_env.txt`, one run per step. Nothing in this sheet is needed for normal play.

## Set up once

1. Download the Builder from this test release's page and build the game with it into a NEW folder (not over your old one), as you did before.
2. The first start with a new line makes the game prepare its shaders again (a few minutes with a black or loading screen). That is normal.
3. `hookshot_env.txt` goes in the game folder, next to `image.bin` and `HeyListen.exe` (create it as a plain text file if it is not there). Replace its whole content with the lines of the step you run. One name=value per line.
4. Each run: start a NEW game and play until you reach Link's house (the first minutes in Kokiri Forest, where it used to reset). Then quit.
5. If the game resets or the window closes, keep the files. Send `hookshot_log.txt` (the whole file) and the report the crash window offers, for EVERY crash. Say the step number.

Every step below that names a group or an old line makes the log longer and the crash report long (up to 3000 lines of the log). Your user name and folder are hidden in it as before.

Every step's file has the line `RX_VK_CHECKPOINTS=0`: the game's own "markers" (small notes the game leaves in the graphics card's work, to say where it was when it stopped) are OFF in those steps, on purpose. They slow the card's work down in a way that can hide the very problem we look for, so no step may have them on by accident, whatever a later version does by default. Only step 0 and step M turn them on, and say so.

## What the groups are (one line each)

- `mesh`: how the grass, ferns and leaves (the indirect mesh draws) are fed to the card, and one memory rule for freed objects.
- `translate`: how the game's shader programs are translated: one mesh shader memory read, the texture handle tables, and the 32-lane limit.
- `cull`: the culling results (what is visible) the game reads back, and the way they are handed over.
- `order`: the order and the threads the work is recorded in (the order thread, split command buffers, the history of GPU writes).
- `upload`: how textures are uploaded (ASTC textures, write-backs).
- `native-draw`: the game's own draw loop that this version runs natively.
- `barriers`: two barrier rules (not old behaviour: v0.4.3 had them as well). Only when named.
- `extra`: tests that were never old behaviour: a scratch buffer for the compute programs that write to nothing, the driver's optimizer for the mesh programs, and the task and mesh draws run as compute. Only when named.

## Step 0: the markers alone (the known pass)

`hookshot_env.txt`:

```
RX_VK_CHECKPOINTS=2
```

- It plays: as seen before, the markers alone stop the reset: they hide it. Go to step 1 anyway (it has them OFF), then step M.
- It resets: send the log and the report; then go to step 1.

## Step 1: everything old at once

`hookshot_env.txt`:

```
RX_VK_CHECKPOINTS=0
RX_VK_V043=1
```

- Reaches Link's house and plays on: the cause is in the old behaviours. Go to step 2.
- Still resets: go to step X.

## Step 2: halves

Step 2a, `hookshot_env.txt`:

```
RX_VK_CHECKPOINTS=0
RX_VK_V043_GROUPS=mesh,translate
```

- It plays: the cause is in `mesh` or `translate`. Go to step 3a.
- It resets: step 2b.

Step 2b, `hookshot_env.txt`:

```
RX_VK_CHECKPOINTS=0
RX_VK_V043_GROUPS=cull,order,upload,native-draw
```

- It plays: the cause is in `cull`, `order`, `upload` or `native-draw`. Go to step 3b.
- It resets too: two causes at once. Send both logs; then run step 3a and 3b anyway.

## Step 3

Step 3a (after 2a played), `hookshot_env.txt`:

```
RX_VK_CHECKPOINTS=0
RX_VK_V043_GROUPS=translate
```

- It plays: the cause is in `translate`. Go to step 4, translate lines.
- It resets: it is `mesh`. Go to step 4, mesh lines.

Step 3b (after 2b played), `hookshot_env.txt`:

```
RX_VK_CHECKPOINTS=0
RX_VK_V043_GROUPS=cull,order
```

- It plays: `cull` or `order`. Step 4, the lines of those two groups.
- It resets: `upload` or `native-draw`. Step 4, the lines of those two groups.

## Step 4: one line

Put ONE of these lines (plus `RX_VK_CHECKPOINTS=0`) in `hookshot_env.txt`, the lines of the group found above, one per run, until the game plays:

- translate: `RX_VK_OLD_MESH_LOAD=1`, then `RX_VK_HANDLE_TABLE_COUNT=0`, then `RX_VK_OLD_PIN_LIMIT=1`.
- mesh: `RX_VK_MESH_CONV=0`, then `RX_VK_STALE_HEAD_GUARD=0`.
- cull: `RX_VK_RB_EARLY=0`, then `HL_RB_LAG=0`.
- order: `RX_VK_ORDER_THREAD=0`, then `RX_VK_MID_SEG=0`, then `RX_VK_WRITE_HISTORY=0`.
- upload: `RX_VK_ASTC_BLOCKS=0`, then `RX_VK_ASTC_ZERO_FILL=0`, then `RX_VK_ASTC_CHUNK_MPX=0`, then `RX_VK_WB_GUESS_GPU=0`.
- native-draw: `HL_GFX_VAR=0`.

The line that makes it play is the answer. Send its name.

## Step X: the old behaviours do not help

Run each of these alone (one run each), with `RX_VK_CHECKPOINTS=0` in the file as well:

```
RX_VK_V043_GROUPS=extra
```

```
RX_VK_TASK_MESH_FALLBACK=1
```

```
RX_VK_MESH_SHADERS=compute
```

The last one is known to play on your card (the mesh shaders run as compute programs). The crash logs of all the runs are what matters: send each one.

## Step M: the markers' mask halves (only after step 0 played)

The markers have kinds: `d` plain draws, `c` compute dispatches, `m` mesh and task draws, `u` uploads and copies of our own (mirror syncs, write-backs, textures), `[` `]` start and end of a command buffer, `R` `r` start and end of a pass, `B` barriers, `k` copies, `l` clears, `x` blits. `RX_VK_CHECKPOINTS_MASK` writes only the kinds named; `RX_VK_CHECKPOINTS_STAGE=top|bottom|both` writes only one of a marker's two notes (default both). We halve the kinds to find the ONE kind that is enough to stop the reset. The log's start says which kinds and stage are written ("kinds written").

Step M1, `hookshot_env.txt`:

```
RX_VK_CHECKPOINTS=2
RX_VK_CHECKPOINTS_MASK=dcmu
```

- It plays: the kinds are in `dcmu` (draws, compute, mesh, uploads). Next M2 with `dc`, then `mu` (and then single letters).
- It resets: the kinds are in `[]RrBklx`. Next `[]Rr`, then `Bklx`.

Then the same with `RX_VK_CHECKPOINTS_STAGE=bottom`, then `top`, on the kind found: the stage that is enough. Send the one kind and stage (and the logs of the resets).
