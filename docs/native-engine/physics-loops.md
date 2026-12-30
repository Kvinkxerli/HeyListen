# The physics loops: map and specification (castle-move, 2026-11-13)

What one physics step of the game is, as a graph of tasks; what loops each task runs, as code; what bit-exactness asks of
a native x64 loop and how the translated C answers it today; and the first native units to build, specified. Static
reading of the user's local translation (`%LOCALAPPDATA%\HookshotBuilder\sa\gen`) and re-aggregation of the three sampled
runs of `hot-functions.md` / `critical-jobs.md` (`build/hotfn/r1..r3`, pooled as in `critical-jobs.md`). Nothing was run.
No translated code is quoted (`README.md`, rule 4): addresses, offsets, sizes, call relations and plain-words algorithms
only.

Status of this document: **sections 1, 2 (solver and narrow phase) and 4 are written; in section 6, U1 and U2 are
specified completely, and U3 too (second session); the cloth loops, the ranked list of every unit and the scheduling
study are partly written. What is left is listed in section 7. Section 8 says what is native now (U1, U2 and two
kernels of the actor stage, checked bit for bit in the game); sections 9.6 and 14 add subIntegrateLastStep whole and
two Havok Cloth loops (stream PHYS1).**

Conventions, as in `critical-jobs.md`: **read** (established from the lifted code or the data), **likely** (shape plus
strong context), **guess**. "J" is the sampled job-group chain in ms a frame (mean of three runs, 5.80 ms in all),
"CPU" the same samples on every job thread, "alone" the part of J during which no other executor or module worker ran.
"insns" are guest instructions (`functions.json`). Function names in quotes are Havok's own signature strings that the
function forms (assert and profiler strings kept in the binary), so they name the function with high confidence.

Scratch scripts of this study (untracked; session scratchpad `s5/`): `agg.py` (per job root and per function: self and
inclusive J / CPU / alone, call edges), `roottab.py` (one table a root), `census.py` (per function: insns, loops,
indirect calls, FP idioms), `sk.py` / `ops.py` (reading views), `dref.py` (where an address is stored in the image),
`upper.py` (what runs a job).

## 1. The step as a graph

### 1.1 Who runs it

- **Every Havok Physics task runs on the six BaseProcExecutor threads, as a job of the game's own dispatcher**
  `0x8004ab40` (read: every sample of every hknp task has the dispatcher, then `0x8004aae0 / 0x80df2680 / 0x80df25c0 /
  0x834a2e50`, above the task's `process`; no Havok thread pool runs in these scenes). Havok's own queue
  (`hkDefaultTaskQueueEx`, `0x816f8fc0` and its three processing loops) is present in the binary but never sampled.
  The dispatcher itself contains the call of `hkTask::processTask` (`0x8004fee0`, "void hkTask::processTask(const
  hkTask::Input &)"; called from `0x8004ab40` and `0x8007fe60`), which calls the task's virtual `process` (vtable slot 3,
  +24). So an hkTask is one kind of job of the game's scheduler (read), and a native job system that answers the
  dispatcher answers the Havok tasks too.
- **phive (Nintendo's layer over hknp) drives the step through a job graph of its own**: 64-byte job nodes allocated
  from a pool by `0x8349a510` (read: pool +0 capacity, +8 node array, +304 allocation counter (atomic), +32 / +40 the list
  of created nodes, +312 its counter; node +0 the callable, +8 index, +12 16-bit priority, +14 byte, +16 / +20 two
  words, +24 zero, +32 a self-linked list head of successors (pushed with a compare-and-swap at +40), +56 16-bit 1, +60
  the count of predecessors still running, incremented atomically). The graph is built every frame by
  `0x806a48f0` ("DynamicsFramework::updateWorldSingleThreadExt"; phases "[Phive] updateWorldPreImplExtCallPhase1..3_",
  "...PostImplExtCallPhase1..3_", "phive::JP::AfterUpdateWorldPostImplExtCallPha..."), which forms the address of the
  world-step job `0x803749e0` and pushes it (read, `critical-jobs.md`).
- The Havok tasks are created as hkTask objects in an `hknpTaskGraph` (`hkTaskGraph::addTask` `0x817009dc`, 72 call
  sites; dependencies through `0x8170160c`, likely `addDependency`), then handed to the scheduler as jobs. Which function
  turns an `hknpTaskGraph` into the game's jobs is **not established** (candidates: the phive node functions above,
  `0x80372400`, `0x839febe0` "[Phive] hkTask").

### 1.2 The world step `0x803749e0` (phive, one instance, 0.478 J, 0.795 CPU)

Read (control flow and calls; the field offsets are of the phive world object in x0):

1. Runs the world's pre-step listeners (a list at +496..+504, virtual slot +32 or +16 of each, under the lock at +520,
   `0x851047f0` / `0x851048a0` are the SDK mutex lock / unlock).
2. Walks a second listener list under the lock at global `+112` (slot +48 callbacks; filters by a body table at
   +1120).
3. `0x80374d80` on the world's +136 object (per-step bookkeeping), then **`0x803799c0`** ("next_center_of_mass_local":
   the per-body **write-back** of the previous step's results into phive's bodies; it calls `0x8037adc0`, below).
4. By the step mode in the 64-bit word at +100 / +108 (bit 0: simulate; bit 2: copy a per-substep value from +216
   +1832; bit 3: run `0x80374ec0` on +232) it calls **`0x803776c0`** (pre-collide jobs: 653 lines, creates phive nodes
   with `0x8349a510`) and **`0x80372000`** (the collide and solve phase, below) with the time step from +36, the task
   queue from +1128 and the body manager from +1120 / +1184; or, when not simulating, it bumps the step counter through
   the 16-byte ring at the queue's +24 (an atomic increment of +308 and a compare-and-swap push at +40).

`0x80372000` ("[Phive] post collide", "post collide 1 / 2 / 3", "post solve"): allocates two phive job nodes (pool in
x1 +0 / +8, counters +304 / +312), wires them as successors of the current node (compare-and-swap on +40, counter +60),
then calls **`0x80372ad4`** ("hknpWorld::generateCollideTasks(const hknpStepInput &, hknpTaskGraph &)", phive's
override of the hknp lambda) which calls **`0x817ee880`** ("hknpWorldEx::preCollide": add bodies, pre-collide
signal, update caches of mutated shapes, prepare the simulation context) and **`0x819923b8`** (forms every collide task
name: hknpPrepareNarrowPhaseTask, hknpPrepareNarrowPhasePairsTask, hknpProcessNarrowPhasePairsTask,
hknpNarrowPhasePairsPrepareGatherTask, hknpNarrowPhasePairsGatherThreadOutputsTask, hknpProcessNarrowPhaseGridTask,
hknpBroadphaseOptimizeTask, hknpPrepareConstraintsTask, hknpBuildConstraintJacobiansTask; 1,261 insns, 37 indirect
calls, 88 calls: it builds the collide task graph). Then `0x80372400` (437 insns, 23 atomics, no FP: likely the hand-off
of the graph to the job nodes). The solve tasks are generated by tasks themselves (below).

`0x803799c0` -> `0x8037adc0` (801 insns) is two loops (read): first over phive's motion records (iterator
`0x838d8920`), with virtual calls per record (+256, +968 of a body's controller: callbacks into actor code); then over
phive's rigid bodies (iterator `0x838d8b30`): for each body record whose +240 body has a +120 Havok body, it locks,
calls **`0x804f5030`** (3,467 insns, 48 indirect calls, 102 calls; "next_position", "next_rot": the per-body
write-back of hknp's motion into phive's next position / rotation and velocities), stores the result at record +256,
and unlinks finished records with atomic list operations. **0x804f5030 is the largest single physics leaf on the chain
(0.341 J inclusive, 0.132 self)**, but it is phive code with 48 virtual calls: class B.

### 1.3 The tasks of one step, in order

Task classes read from their `process` strings and vtables (`dref.py`: the address stored in a vtable whose slot -1 is
the offset-to-top 0xffffffffffffffe0, so all are `hkTask` overrides):

| order | task (`process`) | vtable slot | what (from its strings and calls) | J | CPU | alone | instances seen |
|---:|---|---|---|---:|---:|---:|---|
| 0 | `0x803749e0` phive world step (not a task: a phive job) | data, pushed by `0x806a48f0` | listeners, write-back of the previous step, generation of the collide graph | 0.478 | 0.795 | 0.019 | 1 |
| 1 | `0x8199f7c0` hknpPrepareNarrowPhaseTask | - | prepares the pair streams | 0.024 | 0.049 | 0 | 1 |
| 2 | broad phase: `0x81a14200` CopyAabbsAndMarkActiveBodiesRecollide, `0x81a42cd8` -> `0x81a363c0` hkcdBuildRangesTask (SimdTree build), `0x81a191a0` CollideTrees, `0x81a19f80` Finalize, `0x8199d5b8` hknpBroadphaseOptimizeTask | `0x848da9f8` (CollideTrees), `0x848db208` | tree rebuild of moved bodies' AABBs, tree-versus-tree pair collection (`0x81a33440`, integer) | 0.073 + 0.058 + 0.024 + 0.015 | 0.12 + 0.08 + 0.05 + 0.12 | 0.024 + 0.024 + 0.010 + 0 | up to 3 |
| 3 | `0x8191ee00` hknpProcessNarrowPhasePairsTask | `0x848d7bb8` | the narrow phase over body pairs (section 2.2) | 0.365 (+0.219 deep stacks) | 2.19 (+~1.5 deep) | 0.034 (+0.06) | **6** (72% of rounds with 2+) |
| 4 | `0x819ab300` PrepareGather, `0x819ad000` GatherThreadOutputs, `0x819affa0` SortThreadOutputs | - | merge the per-thread output streams | < 0.01 each | | | 1 |
| 5 | `0x819aeae8` hknpNarrowPhasePairsBuildJacobians | `0x848d9d20` | second-round results, deferred manifolds -> contact Jacobians | 0.112 | 0.225 | 0.107 | **1** |
| 6 | `0x819b25e0` hknpNarrowPhasePairsFinalize; `0x819a9348` PrepareConstraints, `0x819aa220` BuildConstraintJacobians | - | constraint (joint) Jacobians | small | | | |
| 7 | `0x81997f00` hknpGenSolverTasksTask -> `0x819b657c` "BuildTaskGraphHelper::buildTaskGraphDependencies" ("CreateSolverTask", "BuildGraph") -> `0x819b7700` | - | creates the solver tasks of this step and their dependencies (4 `addTask`, 7 dependency calls, 6 virtual calls) | small | | | 1 |
| 8 | `0x819b8e20` the solver task ("gatherSolverVelocities", "hknpStepConstraintJacobianProcess", subIntegrate / subIntegrateLastStep) | `0x848d9e80` | section 2.1 | 0.399 | 0.550 | **0.375** | **1** |
| 9 | phive post-solve in `0x80372000`'s second node, `0x817f4aa0` "hknpWorldEx::postSolve" | | events, deactivation | 0.02 | | 0.02 | 1 |
| 10 | `0x82bcfae0` point queries (a phive delegate job, record `0x84b37ed0`: hknpWorld::queryPoint / getClosestPoints through `0x803aa320`) | data | gameplay queries against the stepped world | 0.112 | 0.298 | 0.098 | up to 3 |

The order is read from the creation code (1-8: `0x819923b8`, `0x819b7700`) and confirmed by the sample positions in the
job-group wait (`critical-jobs.md`, tenths 0-1 and 5-8). The step appears **twice in a frame's wait** (tenths 0-1 and
5-8, each with narrow phase, solver and write-back): whether these are two worlds or two steps of one world is **not
established** (the step-mode word at +100 / +108 and the per-substep table at +216 +1832 suggest a world stepped in
two halves; likely, not read).

### 1.4 Why the solver and the Jacobian build run alone

- `0x819b8e20` is a **32-byte task object** (read: `0x819b73a0`, an `hkArray` reserve with 32-byte elements, called by
  the graph builder; the task's own reads stop at +31): +0 vtable, +8 the solver context, +16 mode byte (0: solve
  pass; 1: a path guarded by an assert loop; other values trap), +17 / +20 / +21 bytes (passed as solver flags), +18
  16-bit (substep index into a table of 4-byte entries), +22 flags (bit 0 / bit 1: call subIntegrate for the first /
  second half, bits 2 / 3: call subIntegrateLastStep for the first / second half), +24 and +28 32-bit counters
  (iterations done, incremented at the end of a pass).
- The builder makes **several such tasks, chained**, one per solver pass (likely: each is "one Gauss-Seidel pass of
  substep s, then optionally integrate"), and each depends on the previous one: the sampled task never had a second
  instance, and it runs with no other job thread working in 77 of 82 chain samples. **The serialisation is a data
  dependency, not an artefact of how the list is built**: Gauss-Seidel passes over shared body velocities must run in
  order within an island. Two islands could run side by side; whether this scene's solver works on one merged island
  set, or the builder chains independent islands anyway, is **not established** (it decides the scheduling gain in 5.2).
- `0x819aeae8` (BuildJacobians) has one instance and runs right before the solver: it consumes every narrow-phase
  thread's output (read: it is after the gather / sort tasks), so it waits for the whole narrow phase.

### 1.5 Havok Cloth (summary; details are a later section)

- A cloth world's step `0x8016b320` -> `0x8016b620` ("hclWorld::stepSingleThreaded") is a job whose address is stored at
  `0x84c70b28` (a delegate record formed by `0x8016cb20`, which builds the cloth world: hclWorld, hclTransformSet,
  collidables). It is started and waited for by `0x80168320` from the player's actor stage job `0x800b3ce0`
  (`jobs-boundary.md`, rule 5): the player's job waits 0.289 ms for it; it runs alone 0.147 of its 0.245 J (tenth 4).
- The other cloth worlds `0x80166100` (record `0x84b46418`) run in parallel bulk (2.38 ms CPU, 0.08 J).
- Inside: `0x81b47080` hclSimulateOperator::_execute -> `0x81b56de0` solve (constraint sets' `apply`: standard link
  `0x81c86720`, local range `0x81c67fa0` -> `0x81c7bd00`, bend stiffness `0x81c7ecc0` -> `0x81c7f880`), collide and solve
  `0x81b58720` -> `0x81b57a80` "_iterateCollidables" -> `0x81b5a3c0` (4,803 insns) -> `0x81b8c000` (17,427 insns),
  integrate `0x81c66a60`, skinning `0x81db9a40` -> `0x81cdff40`.

## 2. The loops, as code

Columns: inclusive / self J and CPU, alone (inclusive), insns, indirect calls ("ic"), back edges ("loops"), FP idioms
from `census.py` (counts of guest operations in the lifted body, fast and fallback paths together, so read them as
proportions: vmul / vadd = 4-wide float multiply / add-sub, unfused; sfma = scalar fused multiply-add; smul / sadd =
scalar; d64 = double; minmax = FMIN / FMAX lanes; rsqrte / steps = estimate and Newton step; cvt = integer conversions).

### 2.1 The solver task `0x819b8e20` (0.399 J, 0.550 CPU, 0.375 alone; one instance)

Loop structure (read from its control flow; offsets of the task object in 1.4):

- Entry: x0 = task, x1 = hkTask::Input (+8 a thread context or zero; when zero the thread-local Havok context at
  tpidr+0x20 is used, created on first use by `0x816e1700`). `0x819212c0(task+8)` returns the simulation thread
  context; its +1880 holds the solver step info, +1216 the per-thread solver data.
- Mode 0 (the only one sampled): **for each pass** (counter at task +28 against the count at +24 of the step info):
  `0x819ba420` "hknpStepConstraintJacobianProcess(threadCtx, int, int, bool, int, ...)" with the task's flags, then by
  flag bits 2 / 3 `0x8182f860` -> `0x8182dc20` "hknpSolverIntegrator::subIntegrateLastStep", by bits 0 / 1 `0x8182f520`
  -> `0x8182d2c0` "subIntegrate", then the per-substep counter update. The monitor-stream writes around each part
  (`0x816e09e0` timer reads, "Tt..." records into the thread's stream when the global flag at a fixed address +944 is
  set) are Havok's profiler: they cost little but are part of the translated body.
- Mode 0 tail: `0x817d8300` (542 insns) over the step info's +64 / +80 / +104 / +128 arrays indexed by the substep:
  the velocity gather ("gatherSolverVelocities" is inlined in the task: its string is formed by `0x819b8e20`).

| function | role | incl J | self J | incl CPU | alone | insns | ic | loops | FP |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| `0x819ba420` | hknpStepConstraintJacobianProcess: walks the Jacobian ranges of the pass | 0.180 | 0 | 0.243 | 0.165 | 1,254 | 2 | 62 | none of its own |
| `0x8177b2a0` | "hknpStreamContactSolver::solveJacobians": the **contact solver kernel**, over contact Jacobian blocks of 4 | 0.175 | 0.097 | 0.238 | 0.165 | 3,969 | 7 | 84 | vmul 689, vadd 675, minmax 82, smul 61, sadd 82, cvt 6, div 2, sqrt 1; **no fused op** |
| `0x81785c60` | under solveJacobians: a second Jacobian type (likely friction / angular, 23 ic) | 0.044 | 0.010 | 0.068 | 0.039 | 3,522 | 23 | 50 | vmul 320, vadd 330, d64 90, div 10, sqrt 10 |
| `0x81775a00` -> `0x80171a90` | under it: modifier callbacks (7 ic in 0x8177b2a0 are "FireModifiers") | 0.019 | | | | 602 | 14 | | |
| `0x8182dc20` | subIntegrateLastStep: **for each active motion**: integrate, then update the body (below) | 0.175 | 0.020 | 0.229 | 0.175 | 1,591 | 7 | 44 | vmul 64, vadd 56, smul 30, sadd 27, minmax 8, div 3, sqrt 3, d64 3 |
| `0x817d9d80` | per body after the last substep: new world AABB (shape AABB under the new transform, expanded by the motion) | 0.141 | 0.068 | 0.170 | 0.141 | 736 | 1 | 6 | vmul 47, vadd 72, d64 30, minmax 32, sqrt 4, cvt 8 |
| `0x8173e2ac` -> `0x81746440` | convex shape AABB (unit U1, section 6) | 0.024 | 0.024 | 0.024 | 0.024 | 21 + 124 | 0 | 1 | |
| `0x81a040bc` -> `0x8170341c` | world AABB of a body's oriented box (unit U2; data-only, reached through `0x84cbfcc8`) | 0.024 | 0.020 | 0.029 | 0.024 | 128 + 44 | 0 | 0 | d64 12 |
| `0x80168130`, `0x8174bb00`, `0x818556f0` -> `0x80825860` | small vector helpers of the body update | 0.025 | | | | 38, 33, 64, 143 | | | |
| `0x8182d2c0` | subIntegrate (non-last substeps): per motion, velocity -> transform | 0.029 | 0.024 | 0.059 | 0.029 | 599 | 1 | 26 | vmul 24, vadd 32, smul 21 |
| `0x817d8300` | velocity gather / scatter | 0.010 | 0.010 | 0.015 | 0 | 542 | 3 | 16 | vmul 62, vadd 54, sqrt 7 |

Shares of the 0.399 J: contact solving 0.18 (of which pure kernel self time 0.10), the last-substep integration and body
update 0.18 (of which the AABB part 0.14), the other substeps 0.03. All of it runs alone.

**Pure numeric kernels on plain arrays** (no virtual calls, no Havok container calls): `0x81746440`, `0x8170341c`,
`0x81a040bc`, `0x8174bb00`, `0x80168130`, `0x80825860`. **Kernels with callbacks**: `0x8177b2a0` (7 indirect calls:
modifier hooks, taken only for Jacobians flagged for them), `0x817d9d80` (1: the shape's virtual AABB for non-convex
shapes). **Havok structure walkers**: `0x819ba420`, `0x8182dc20`, the task itself.

### 2.2 The narrow-phase task `0x8191ee00` (0.365 J + 0.219 deep, 2.19 CPU + ~1.5 deep; six instances)

Structure (read from the call tree of the samples and the functions' strings; the loop itself not read line by line):
`0x8191ee00` "hknpProcessNarrowPhasePairsTask::process" takes a range of body-pair work items and calls
`0x81928de0` "mergeAndCollide2StreamsIntern ... collide_bodyPairs" (3,457 insns, 110 loops): **for each body pair** of
its range, merging the active and inactive cache streams, it dispatches on the pair's collision-detector type and
writes manifolds and caches to its thread's output streams ("ThreadOutput::m_activeCacheStreams",
"m_inactiveCacheStreams", "m_deferredManifoldsOut", "m_perPairOutput"). Each instance owns its output streams: the
instances are independent (read from the strings: per-thread outputs, merged later by the gather tasks).

Dispatch targets on the chain:

| path | what | incl J | incl CPU | notes |
|---|---|---:|---:|---|
| `0x8197a620` -> `0x81855ca0` -> `0x8197af20` -> `0x8197a168` -> `0x81979e40` -> `0x819783e0` -> `0x8176c980` -> `0x81730760` | convex-convex: GSK (`0x8176c980` 3,386 insns, minmax 167, d64 54; `0x81730760` 2,040 insns, vmul 464, vadd 563: the GSK iteration, likely) | 0.132 (+0.22 deep) | 0.88 (+1.5 deep) | the largest CPU of the whole step |
| -> `0x81738700` -> `0x8173b340` -> `0x81738fa0` / `0x8173a5c0` / `0x8173a830` / `0x8173ae00` -> `0x8173ab70` | penetration depth (expanding polytope: `0x8173a830` one face of the polytope, `0x8173ab70` double geometry) | 0.019 (+0.21 deep) | 0.29 (+1.45 deep) | d64 everywhere |
| `0x8197a22c` -> `0x81979e40` / `0x81979780` -> `0x8197be18` -> `0x8173e2ac` -> `0x81746440` | convex vs composite (child AABBs of a compound or mesh, then the same convex routines) | 0.112 | 0.43 | `0x81746440` here 0.049 J |
| `0x81902240` -> `0x81782ca8` -> `0x8177b020` -> `0x81779980` | contact Jacobian setup for new manifolds (`0x81779980` 1,413 insns, vmul 269, d64 59), with phive's modifier `0x80042950` ("LinearCastVsTriggerVolumeModifier::postContactJacobianSetup") | 0.064 | 0.46 | 52 indirect calls in 0x81902240 |
| `0x817472e0` | support of a 1-4 vertex convex (jump table on the count) | 0.029 | 0.08 (+0.23 deep) | |

The task runs with 3.9 other job threads busy on average: shortening it shortens the chain only where it is the last
instance to finish (the "strict" columns of `critical-jobs.md`).

### 2.3 The other physics loops (summary)

- `0x819aeae8` BuildJacobians -> `0x819ae440` -> `0x8192f8a0` (1,652 insns, 19 ic) -> `0x81973300` (2,107 insns) ->
  `0x817738e0`, `0x8176a780` (2,172 insns, minmax 163, div 13): the second narrow-phase round for deferred manifolds,
  then their contact Jacobians. One instance; 0.107 alone.
- `0x82bcfae0` point queries -> `0x803aa320` (phive, sfma 102: scalar fused FP is phive's compiler, not Havok's) ->
  `0x803aaef0` / `0x803a9020` -> hknpWorld::queryPoint `0x818f5998` -> `0x804ed080` / `0x81a44f80` (shape point
  queries), `0x805621c0` (phive filter, cvt 39).
- Write-back `0x804f5030` (2.1 above): FP is scalar and **fused** (sfma 140, and fma64 60: double FMAs), unlike Havok's
  vector code.
- Broad phase: integer tree code (`0x81a33440`, `0x81a363c0`), no FP of note.

## 3. The data (as far as section 6 needs it)

- **Transforms passed to the AABB kernels** (`0x81746440`'s x1): three float4 rows at +0, +16, +32 (the rotation,
  applied as row0 * x + row1 * y + row2 * z, so the rows are the rotated basis vectors), then seven floats: a
  translation high part at +48, +52, +56, +60 (four lanes) and a low part at +64, +68, +72 (three lanes; the w lane
  reuses +72). Position = high + low computed in double: Havok's "precise transform" (likely; the field use is read).
- **Convex shape** (x0 of `0x8173e2ac`): +56 a relative array of vertices (32-bit signed offset from +56, then a 32-bit
  count; offset 0 means "no array"), vertices packed as three floats (12 bytes); +104 a float and +108 a 16-bit value
  that, placed in the high half of a float, gives a second float: their product is the shape's convex radius.
- **AABB out**: 32 bytes, min float4 at +0, max float4 at +16; w lanes are computed, not cleared.
- Alignment: the 4-wide float code assumes nothing beyond 4-byte alignment of the vertex array (loads are 8 + 4 bytes);
  transforms and outputs are 16-byte aligned (pair loads of 16 bytes).
- Temporary buffers of the solver (Jacobian and temp streams, "hknpSolverData::ThreadData::m_jac*Stream",
  "m_solverTempsStream") come from Havok's block stream allocator (strings in `0x817f3ce0` "PdBlock stream allocator"),
  per thread, per step (likely). Their layouts are **not read** in this session.

## 4. Exactness

### 4.1 How the translated C computes floating point today (read: `a64_suyu.h`, `a64_fpx.h` in the lifted folder)

- **Every guest FP operation keeps its own rounding.** Single-precision add / sub / mul / div / sqrt run natively in SSE
  when a fast-path test says the native result equals Arm's (finite, normal, and the sticky FPSR flags it could raise
  already set); otherwise they fall back to exact soft-float bodies (`recomp_fpe_*`) that also keep FPSR. Vector
  operations do the same per lane (`a64_vfpx_*`), and straight-line runs are grouped into speculative blocks
  (`A64_BK`: the whole block in SSE, then one test; a failed test re-runs the block's ops one by one).
- **The fast path is taken only when FPCR is plain** (round to nearest, DN clear, no other control bit but FZ) **and
  FPSR.IXC is already set** (`RECOMP_FPX_OPEN`); the host runs with MXCSR round-to-nearest, DAZ and FTZ clear.
  Flush-to-zero (FPCR.FZ, bit 24) is emulated by the tests: a subnormal operand or result sends the op to the exact body.
- **Fused multiply-add** (FMADD / FMLA): single precision in double then one rounding to single, falling back when the
  double is a single-precision midpoint; double precision with the hardware FMA (built with `-mfma`, x86-64-v3) or the
  exact body. A guest FMUL is computed through the same helper with a zero addend (`mul32_fma32`): it is **not** a fusion.
- **FMIN / FMAX**: inline per lane, Arm's rules (a signalling NaN gives the quieted NaN and IOC; a quiet NaN operand is
  returned (quiet); min of +0 and -0 is -0, max is +0; under FZ subnormal operands are flushed first, with IDC; under DN
  a NaN result becomes the default NaN).
- **FRECPE / FRSQRTE**: `recomp_fp_estimate(c, bits, width, rsqrt)` (runtime, `a64_rtgen.py`: Arm's tables, exact);
  **FRECPS / FRSQRTS**: fused (2 - a*b) and (3 - a*b) / 2 with one rounding (helpers `recps32` / `rsqrts32`).
- **Conversions**: FCVT single <-> double inline (exact, with the FZ flag rules), integer conversions through
  `recomp_fp_to_int` / `recomp_fixed_to_fp` (toward zero for FCVTZS, Arm's saturation on overflow and NaN -> 0).
- **FPCR at run time.** Havok's per-thread init (`0x816e1700` -> `0x816e1944`) sets or clears FZ by a mode argument
  (`0x8169d350`: FZ = bit 0 of its argument; `0x816e1944` passes "mode == 2"); `0x80ec0ea0` sets FZ unconditionally on
  the thread that runs it. Which value the executors carry while they run Havok tasks is **not established** statically
  (it is one log line: read `c->fpcr` at a task's entry in the bridge). The lift has seven FPCR writes in all (read):
  **Settled at run time (stream 7, section 8): every call of the Havok units (u1, u2) in the three scenes had FPCR =
  0x1000000 exactly (FZ set, nothing else); the actor stage's units (affine, sphere) saw both 0 and 0x1000000 (FZ set
  on some threads or at some times, never another bit).** The lift has seven FPCR writes in all (read):
  the two FZ setters above, three in the SDK's context save / restore (`0x851109b8` and its neighbours), and two in
  `0x8575d1bc` / `0x8575d228` that replace the rounding-mode and FZ bits with an argument (a C library `fesetround`-like
  helper, likely; its callers `0x8338d510`, `0x83c62290`, `0x85739e50`, `0x8581d2f0` are not physics). Default NaN
  (bit 25) is set by none of them except through the saved context: likely never set.
- FPSR is read back by the game only in the SDK's context save / restore (read: no `mrs fpsr` in the physics
  functions censused). A native loop need not produce FPSR flags, but **it must leave the guest's FPSR as the translated
  code would** if the fast path's "IXC already set" test is to stay true afterwards: setting IXC is harmless (it is
  sticky and set almost always); clearing nothing is required.

### 4.2 What each loop relies on

| loop | fused ops | FMIN / FMAX | estimates | double | conversions | FZ sensitivity |
|---|---|---|---|---|---|---|
| contact solver `0x8177b2a0`, `0x81785c60` | **none** (Havok's 4-wide code is FMUL then FADD: the vector multiply-add of hkVector4 is not fused on this build) | yes (82 lanes: impulse clamping, likely) | none | `0x81785c60` yes | 6 (int) | yes if FZ is on (impulses near zero) |
| integration `0x8182dc20`, `0x8182d2c0` | none | 8 | none | 3 | 2 | idem |
| body AABB `0x817d9d80`, `0x81746440`, `0x81a040bc`, `0x8170341c` | none | yes | none | yes: positions in double, outward rounding by bit adjustment (6.1) | single <-> double | double -> single of tiny values |
| narrow phase GSK / EPA (`0x8176c980`, `0x81730760`, `0x8173a830`, `0x8173ab70`) | none | many (167 lanes in `0x8176c980`) | none | yes | 7 | yes |
| phive write-back `0x804f5030`, `0x8014aad0`, point queries `0x803aa320` | **yes, scalar single and double** | | | yes | | |
| cloth `0x81b8c000`, `0x81b5a3c0`, `0x81c7bd00`, `0x81c86720`, `0x81c7f880`, `0x81db9a40` | none in vectors | some | **FRSQRTE + FRSQRTS** (36 in `0x81b5a3c0`, 15 + 30 steps in `0x81b8c000`, 4 in `0x81c7bd00`) | little | `0x81db9a40` 308 | yes |

So for **Havok Physics' own loops the x86 rules are simple**: plain AVX (`_mm256_mul_ps`, `_mm256_add_ps`) with **no
FMA**, in the guest's order; min / max must be Arm's (x86 `minps` returns the second operand when either is NaN and does
not order -0 / +0: emulate with a compare and blend, or check lanes and fall back); no estimates; doubles where the
guest uses doubles. Cloth needs Arm's FRSQRTE table (call `recomp_fp_estimate` or a 256-entry table lookup
reproducing it) and a single-rounded step (with FMA: `fnmadd(a, b, 3) * 0.5` is exact for normal results, the same
argument as the runtime's helper). Phive's write-back needs FMA exactly where the guest fused.

**FZ.** If the executors run Havok with FZ set, a native loop under MXCSR FTZ+DAZ is not the same as Arm FZ in every
case: Arm flushes a result to zero when it is tiny *after* rounding, x86 FTZ *before* rounding (results just below the
smallest normal that round up to it differ), and Arm's FZ also flushes inputs (DAZ does). The safe rule for a native
unit: run in the host's default MXCSR (no FTZ / DAZ) and detect, per block of lanes, any subnormal input or result (one
compare on the exponent field); such lanes go to the translated helpers. This is what the runtime's fast path does, and
it keeps the native loop exact whatever FPCR.FZ is.

## 5. Replaceable units and scheduling (partial: physics, this session)

Chain effect = J x (1 - 1/s), "upper" counting all chain samples, "strict" only the alone ones (as `critical-jobs.md`).

| rank | unit | reached | J (alone) | 2x upper / strict | 4x upper / strict | work (days) |
|---:|---|---|---:|---|---|---:|
| 1 | U1 `0x81746440` convex vertex AABB (+ `0x8173e2ac` radius) | direct call (2 sites: `0x8173e24c`, `0x8173e2ac`): HL_GATE | 0.112 (0.029) | 0.056 / 0.015 | 0.084 / 0.022 | 2 |
| 2 | U2 `0x81a040bc` + `0x8170341c` oriented-box AABB | **pointer** (`0x84cbfcc8`): HL_ANSWER | 0.029 (0.024) | 0.015 / 0.012 | 0.022 / 0.018 | 2 |
| 3 | U3 `0x817d9d80` body AABB update (U1 and U2 inside) | direct (1 site in `0x8182dc20`): HL_GATE | 0.141 (0.141) | 0.071 / 0.071 | 0.106 / 0.106 | 4-6 |
| 4 | `0x8177b2a0` contact solveJacobians (+ `0x81785c60`) | virtual (stream contact solver's vtable): HL_ANSWER | 0.175 (0.165) | 0.09 / 0.08 | 0.13 / 0.12 | 10-15 |
| 5 | `0x8182dc20` subIntegrateLastStep whole (contains U3) | direct from `0x8182f860` | 0.175 (0.175) | 0.09 / 0.09 | 0.13 / 0.13 | +5 after U3 |
| 6 | the solver task `0x819b8e20` whole (4 + 5 + `0x8182d2c0` + gather) | vtable `0x848d9e80`: HL_ANSWER | 0.399 (0.375) | 0.20 / 0.19 | 0.30 / 0.28 | 20-30 |
| 7 | narrow-phase convex-convex (GSK `0x8176c980` / `0x81730760`, EPA `0x8173b340` and leaves) | direct | ~0.35 with deep stacks (0.04) | six-wide: ~0.1 upper, ~0.02 strict | | 20+ |
| 8 | BuildJacobians `0x819aeae8` | vtable `0x848d9d20` | 0.112 (0.107) | 0.056 / 0.054 | 0.084 / 0.080 | 15 |
| 9 | phive write-back `0x804f5030` | direct | 0.341 (0.019) | 0.17 / 0.01 | 0.26 / 0.014 | 10 (48 virtual calls to keep) |
| 10 | cloth `0x81b5a3c0` + `0x81b8c000` (collide and solve) | direct | 0.108 (0.108) | 0.054 / 0.054 | 0.081 / 0.081 | 10-15 |

Scheduling (partial):

- **Solver islands across threads.** The solver's 0.375 ms alone is the largest serial stretch of the step. If the
  builder's chain of passes covers several independent islands, a native solver could run islands on separate threads
  (native work is not held to six lanes) with each island's Gauss-Seidel order unchanged: bit-exact, since islands
  share no body. Needed first: read `0x819b7700` (which bodies and Jacobian ranges each pass covers) and count islands
  in the scene at run time.
- **Point queries `0x82bcfae0` beside the solver**: they read the world after the step (they run at tenth 8, after the
  second solve); moving them earlier would change their results. Not available without changing gameplay timing.
- **Write-back `0x804f5030` per body in parallel**: each body's write-back looks independent (per-record lock), but it
  calls 48 virtual functions of phive and actor code: not safe to split without reading every callee.

## 6. The first three units

Common to all three:

- **Bridge**: a C function in `engine/host/hl_physics.c` registered with `HL_GATE(addr, hash)` (direct calls) or
  `HL_ANSWER(addr, fn, on, ...)` (pointer-reached), reading the arguments from the guest context (x0.., v registers)
  and guest memory in place through `A64_PTR`; the native kernel in `engine/native` (`hl::phys`), plain C++20 with no
  `-ffp-contract` (the build forbids contraction) and **no FMA** in these three.
- **Switch** `HL_PHYS_AABB` (0 off; 1 native; 2 differential). In mode 2 the gate runs the translated body first on the
  real state, then the native kernel on the same inputs into a scratch buffer, and compares the 32 output bytes (and x0,
  which none of these return); counts mismatches, logs the first ten with their inputs, and logs once the FPCR value seen
  (`c->fpcr`, which settles section 4.1's FZ question). Zero mismatches in castle-move, kokiri-idle and hyrule-walk before
  1 becomes the default.
- **Exact rules**: per lane, in the guest's order; FMUL and FADD separately rounded (single); FMIN / FMAX with Arm's NaN
  and signed-zero rules; single -> double conversions exact; double -> single in round-to-nearest-even; **fallback**: if
  any input or intermediate lane is NaN, infinite or subnormal (single or double), or if `c->fpcr` has any bit other
  than FZ set, call the translated body instead (the gate keeps it). This keeps the native path to the cases where IEEE
  on x86 and Arm agree bit for bit, and makes FZ irrelevant (no subnormal ever enters or leaves the native path).

### 6.1 U1: `0x81746440`, AABB of a convex vertex set under a precise transform (and `0x8173e2ac`)

- **Reached**: directly, from `0x8173e2ac` (the convex shape's AABB function: also the slot reached from the shape's
  vtable) and from `0x8173e24c`. Gate `0x81746440` itself (124 insns, leaf, no calls); `0x8173e2ac` (21 insns) can stay
  translated, or be gated in the same unit (below).
- **Arguments**: x0 = address of a relative array header: int32 `off` at +0, int32 `n` at +4; the vertices start at
  x0 + off (when off == 0 the base is 0 and n must be 0). x1 = transform (layout in section 3). x2 = output (32 bytes).
- **Constants**: one float4 `BIG` loaded from guest address `0x83eb0c20` (read from the image: bits 0x7f7fffee in each
  lane, Havok's "large float", 17 units of the last place below FLT_MAX). `min = BIG`, `max = -BIG` (sign bit flipped in
  each lane).
- **Loop** (i = 0 .. n-1, vertex p = (x, y, z) three floats at base + 12 i):
  `t = R0 * x` (4 lanes, R0 = transform +0..+15), `u = R1 * y`, `w = R2 * z` (each a separately rounded multiply), then
  `v = (t + u) + w` (two separately rounded adds, in that order), then `min = FMIN(min, v)`, `max = FMAX(max, v)` per
  lane (FMIN(a, b) with a = the running min, b = v; FMAX likewise).
- **After the loop** (all in double, each operation separately rounded):
  `Hx, Hy, Hz, Hw` = floats at transform +48, +52, +56, +60; `Lx, Ly, Lz` = floats at +64, +68, +72.
  `Px = Hx + Lx`, `Py = Hy + Ly`, `Pz = Hz + Lz`, `Pw = Hw + Lz` (the w lane adds +72 too: read).
  For each lane k: `a = P_k + (double)min_k`; then **outward rounding**: take the 64-bit pattern of `a`; if `a > 0`
  (or unordered: the guest's compare-and-select takes NaN this way too, read again by stream 7) subtract 0x10000000
  from it, otherwise (a <= 0, either zero) add 0x10000000; convert the adjusted double to
  float (round to nearest) -> out.min_k. For max: `b = P_k + (double)max_k`; if `b >= 0` add 0x10000000 to its bit
  pattern, otherwise (b < 0 or NaN) subtract it; convert -> out.max_k. (2^28 units of a double's last place is half a
  float's last place: the nudge turns round-to-nearest into rounding away from the box's inside. Note the asymmetry at
  zero: for min, +0 and -0 both get +0x10000000 added; for max, +0 gets +0x10000000, -0 compares >= 0 too and gets it.)
- **Output**: out +0 = (min_x, min_y, min_z, min_w), +16 = (max_x .. max_w). Nothing else is written; no return value.
- **`0x8173e2ac`** (if gated with it): x0 = shape, x1 = transform, x2 = out. Calls U1 with x0 + 56. Then `r = f104 *
  g`, where f104 is the float at shape +104 and g is the float whose bits are (the 16-bit value at shape +108) << 16;
  one rounded multiply. Then out.max = out.max + r and out.min = out.min - r, each lane (r broadcast to the 4 lanes),
  separately rounded.
- **Native form**: each v is computed exactly as above (per vertex, no reordering inside it); the min / max reduction
  may be reordered, because Arm's FMIN / FMAX are associative and commutative on non-NaN values, signed zeros included
  (min(+0, -0) = -0 and max(+0, -0) = +0 whatever the order). So two vertices per 256-bit register, reduced at the end,
  is **bit-exact under the fallback rule** (no NaN input; a NaN vertex sends the call to the translated body).
- **Check**: mode 2 as above, every call for the first 600 frames then 1 in 64. Expected volume: ~0.38 ms CPU a frame in
  the translated form; called from the solver (alone) and the narrow phase (six-wide).
- **Expected chain effect**: J 0.112 (0.029 alone): 2x -0.056 / -0.015, 4x -0.084 / -0.022 (as `critical-jobs.md`).

### 6.2 U2: `0x81a040bc` (with `0x8170341c`), a body's world AABB from its oriented box

Read whole (128 + 44 insns, no indirect call, no loop). `0x81a040bc` is stored in data at `0x84cbfcc8` (the shape-type
table that `0x817d9d80` calls through, slot +24: see 6.3) and has no direct caller in the samples: answer it with
HL_ANSWER, no new lift.

- **Arguments**: x0 = body B, x1 = a precise transform A (layout of section 3: rows +0, +16, +32; high translation +48
  .. +60; low translation +64, +68, +72), x2 = out (32 bytes). Uses 64 bytes of stack for a temporary transform T.
- **Step 1, `0x8170341c(T, A, B + 128)`: compose A with the body's transform.** Let `Q0, Q1, Q2, Q3` be the four float4
  at B +128, +144, +160, +176. For each `q` of `Q3, Q2, Q1, Q0` (in that order, results to T +48, +32, +16, +0):
  `T_q = (A0 * q.x + A1 * q.y) + A2 * q.z`, 4 lanes, each multiply and add separately rounded, single precision
  (A0, A1, A2 = A +0, +16, +32; q.x etc. = lanes 0, 1, 2 of q broadcast). Then the precise translation: `L = (A64,
  A68, A72, A72)`, `H = A +48 .. +60`, `s = T48 + L`, `hi = H + s` -> T +48; `lo = s - (hi - H)` (two operations, in
  that order) -> lanes 0, 1 to T +64, lane 2 to T +72. All single, unfused.
- **Step 2, half extents.** `r` = float at B +104 (broadcast); `e = (B140 + r, B156 + r, B172 + r, G80 + r)` (B140 =
  float at B +140, the w lane of Q0; B156, B172 likewise; G80 = float at G +80 where G is the pointer stored at guest address
  `0x84ca4680` (page `0x84ca4000` +1664); read it at run time; e.w is computed but not
  used). `C = (G80, G84, G80, G84)` (the 8 bytes at G +80 repeated).
  `a0 = |T0 * e.x|`, `a1 = |T16 * e.y|`, `a2 = |T32 * e.z|` (multiply rounded, then the sign bit cleared), then
  `E = (C + a0) + (a1 + a2)`, 4 lanes, single, in that order of operations (the two inner sums first: `C + a0` and
  `a1 + a2`, then their sum).
- **Step 3, centre in double**: `P = (d(T48) + d(T64), d(T52) + d(T68), d(T56) + d(T72), d(T60) + d(T72))` (the w lane
  again adds +72), double adds. For each lane k: `mn = P_k - d(E_k)`, `mx = P_k + d(E_k)` (double), then the outward
  nudge of U1 (min: bits - 0x10000000 if mn > 0, else bits + 0x10000000; max: bits + 0x10000000 if mx >= 0, else
  bits - 0x10000000), convert to single (nearest). Out +0 = (mn_x .. mn_w), +16 = (mx_x .. mx_w). Nothing else is
  written but the 64 bytes of stack (not visible to callers).
- **Exactness**: no FMA; abs is exact; the only rule beyond plain IEEE is the nudge, done on the integer bits as the
  guest does. Fallback as in the common rules.
- **Check**: the 32 output bytes. **Expected chain effect**: J 0.029 (0.024 alone): 2x -0.015 / -0.012, 4x -0.022 /
  -0.018. Work: 2 days.

### 6.3 U3: `0x817d9d80`, the per-body AABB update of the last substep

**Read whole (stream 7, second session; native as `u3`, section 8).** 736 insns, called once per body by `0x8182dc20`
(subIntegrateLastStep, one site, `0x8182ecb4`). Arguments: x0 = simulation thread context (or 0), x1 = motion M, x2 =
solver record R (104-byte entries: +32 flags, +76 a float), x3 = a box P (min 4 floats, max 4 floats), x4 = the body B
(192 bytes, written), x5 = motion state S (+0 orientation quaternion x, y, z, w; +16, +24, +32 the centre of mass in
binary64; +40 .. +84 floats: +64 .. +72 linear and +76 .. +84 angular velocity). G = the object at `*0x84ca4680` (+80
four floats, +96, +336, +512, +640 float pairs). All single precision unless said, each operation separately rounded,
no fused operation anywhere. Lanes the function computes and never uses are left out below.

1. **Speeds.** If B +92 (16-bit flags) bit 10 is clear: B +94 (16 bits) and B +76 .. +79 are zeroed; go to 3.
   Otherwise, with a, b = M +96, +100: `q = s56² + s60²`; `l = ((s40 a)² + (s44 b)²) + (s48 a)²`; `w = (s52² + q) +
   G640`; `mn = FMIN(sqrt l, G96)`; `aw = a · sqrt w`; `sc = ((u8 B156 · k255) + 0) · h(B154)` (k255 = bits
   0x3b808081; h(x) = the float whose high half is the 16-bit x); `v4 = mn · sc`; then with m = M +64:
   B +78 = signed-min(trunc(m · v4 + k), 0xffff), B +94 = unsigned-min(trunc(K · mn + k), 0xffff), B +76 =
   unsigned-min(trunc(m · (v4 + aw) + k), 0xffff) (k = bits 0x3f7fbe77, K = bits 0x4722f8e0; trunc = FCVTZS, Arm's
   saturation; the low 16 bits stored).
2. **Transform (moving bodies).** The rotation is S's quaternion times the conjugate of B's own (B +160), a Hamilton
   product computed by lanes: with m1 = m[0,2,3,1], m2 = m[3,1,0,2], c1 = c[0,3,1,2], c2 = c[3,0,2,1] (c the
   conjugate), `d = m2 c2 - m1 c1`, `e = m2 c1 + m1 c2`, then `d` reversed (lanes 3,2,1,0) minus `e`, lanes 0 .. 2
   negated. Rows by `0x80168130`: with t = q + q, xx = t0 q0, yx = t1 q0, zx = t2 q0, yy = t1 q1, zy = t2 q1, xw = t0 q3,
   yw = t1 q3, zw = t2 q3, zz = q2 t2: row0 = ((1 - zz) - yy, yx + zw, zx - yw), row1 = (yx - zw, (1 - zz) - xx, zy +
   xw), row2 = (zx + yw, zy - xw, (1 - xx) - yy). The rows' w lanes (B +12, +28, +44) are the local centre of mass c;
   `cm = row2 c.z + (row0 c.x + row1 c.y)` per lane; position: `p = S.com - (double)cm` (binary64), high = (float)p,
   low = (float)(p - high). Stored: three rows of 12 bytes at B +0, +16, +32; high x, y, z at +48 .. +59; low at +64 ..
   +75. B +60 (the high w) is not written.
3. **Margin.** `t = M48 · G336` (two lanes), `f = FMAX(FMAX(B60 - t, t), R76)`.
4. **The shape's box** under B's transform (B +0 .. +75 is a precise transform, section 3): unless B +140 bit 3, the
   shape at B +120 through the shape-type table (`*(*0x84ca78c8)` + (shape +24 byte) · 512, function at +24), called
   with (shape, B, a stack box). Seen in the three scenes: `0x8173e2ac` (convex vertex set: U1, then the radius
   shape+104 · h(shape+108) subtracted from the min and added to the max), `0x81a040bc` (U2), `0x8174bb00` (a two-vertex
   convex: each end rotated, `e0 = row2 z0 + (row0 x0 + row1 y0)` and `e1 = (row0 x1 + row1 y1) + row2 z1`, then
   `high + (e0 + low)` and `high + (low + e1)`, FMIN / FMAX of the two minus / plus shape +104; single precision, no
   outward step), and `0x81a011b0`, `0x818556f0` (they call further helpers: not native). With bit 3, inline: half extents
   `e_k = (G512_(k&1) · h(B154)) · u8 B(157+k)`; per lane `E = |row2 e2| + (|row0 e0| + |row1 e1|)`, clamped to h(B154)
   by a signed integer minimum of the bit patterns; centre `cl = row2 B44 + (row0 B12 + row1 B28)`; `P = ((double)high +
   (double)low) + (double)cl` (w lane: low z); min = outward(P + (double)(-E)), max = outward(P + (double)E) (section
   6.1's step).
5. **Growth.** `up = (f0, f1, f0, f1) + max`, `dn = min - (f0, f1, f0, f1)`. "Still" when the three linear and three
   angular velocity components are all zero. If not still: `lin2 = s72² + (s64² + s68²)`, `ang2 = s76² + (s80² + s84²)`.
   If lin2 > 0: `pad = FMIN(M120 · sqrt lin2, G96) · sc` (two lanes), `reach = f0 + h(B154)`; the box `com ∓ reach` in
   binary64 (w lane 0), rounded outward; `up = FMIN(up + pad, that max)`, `dn = FMAX(dn - pad, that min)`; then f += pad;
   else f += G80 (two lanes). With `v6 = (M120 a)` lane-wise times the angular velocity in lanes (s80, s84, s76): if R
   +32 & 0x380 == 0x80, `s = sqrt(v6z² + (v6x² + v6y²))`, `up += G336 v6 + G336 s`, `dn += G336 v6 - G336 s`; else if
   R +32 bit 17 and `lin2 > k_c · M104²` (k_c = bits 0x3c33abb1): the swept cast `0x817d8c90` (not native: declined,
   0.1% of calls); else `up = FMAX(up, v6 + up)`, `dn = FMIN(dn, dn + v6)`.
6. **Stores.** B +148 = sat16(trunc((M120 a · sqrt ang2 + f0) · M64)) (0 + f0 when still), B +150 = sat16(trunc(f0 ·
   M64)) (signed to unsigned 16-bit saturation). Then, if not still and M +80 > 0, and the threshold `M104 · M80` is
   above both |S +56, +60, +52| and |angular velocity| lane-wise: if the new box lies in B's stored box (B +96: max x,
   y, z and min z; +112: min x, y) and in P, return; otherwise grow both by M80. Then (thread context needed: 0 runs
   a Havok context lookup, declined natively) unless the stored box holds the shape's box, append a 16-byte record
   (tag 0x0000000403000010, then B +88) to the block at context +1568; unless the grown box overlaps P, append (tag
   0x0000000d04000010, then B +176) to the second stream's block (context +1888 +677: a signed index, -1 none; entry
   context +1896 + 80 · index, its writer at +32, the block its first word). A block's first word: bytes used (low half,
   records from +32) and records (high half); a full block (used >= 4048) calls the allocator `0x816ef7bc` (declined
   natively). Finally, still bodies whose box equals the stored one return; otherwise B +92 |= 0x10 and the box is
   stored (max with min z in its w lane at +96, min x, y at +112).

**Callers' registers.** The only caller sets every general and vector register it reads after the call, and the flags
(`cmp` before its branches): a native answer that leaves the caller-saved registers as they were on entry is not
visible.

Expected after the three, at 4x: about -0.13 ms of the chain in the strict reading (U1's solver share and U2 counted
once inside U3), -0.19 in the upper one. Small: their value is that they build the gate, the bridge, the exactness
rules and the differential check that units 4-6 (the contact solver, the integration, the whole solver task: 0.30 ms
strict at 4x) need.

## 7. Not established

- The function that turns an `hknpTaskGraph` into the game's jobs, and how task dependencies are expressed to the
  game's scheduler (the phive node layout is read; the bridge from hkTaskGraph to nodes is not).
- Why the step appears twice in a frame's wait (two worlds or two half-steps).
- The number of solver tasks a step creates, what each covers (`0x819b7700` not read), and the number of islands: so
  the scheduling gain of running islands in parallel is not a number.
- (Settled, section 8: FZ is set, and only FZ, whenever the Havok units ran.)
- U3's swept cast `0x817d8c90` and the shape box functions `0x81a011b0`, `0x818556f0` are not read (6.3).
- The meaning of U2's inputs (which transform x1 is, what the w lanes of the body's rows and G +80 hold) is inferred;
  the specification does not depend on it.
- The contact solver's Jacobian stream layout (`0x8177b2a0`), the body / motion layouts (offsets beyond those named
  above), the block-stream allocator's buffers.
- Section 2 for cloth (only summarised in 1.5 and 4.2), the broad phase and the point queries in loop detail; the full
  ranking of section 5 beyond physics (cloth units, kernels of the actor jobs).
- "Calls a frame" for each loop body: the samples give time, not call counts; no counts were taken.
- One scene, one machine (castle-move, main PC), as in `critical-jobs.md`.

## 8. What is native (stream 7, `hl::math`)

Four kernels answer their guest functions natively, bit for bit, in the game (`engine/native/include/hl/math`,
`engine/native/src/math`, the layouts in `hl/bridge/MathBridge.h`, the OS layer's side and the check in
`engine/host/hl_math.c`). Section 6's plan is kept with two changes: the file and switch are `hl_math.c` / `HL_MATH` (not
`hl_physics.c` / `HL_PHYS_AABB`), and the check computes the native answer first, into scratch, then runs the translated
function for real.

| unit | guest | reached | what (specification) |
|---|---|---|---|
| u2 | `0x81a040bc` (+ `0x8170341c`) | pointer (`HL_ANSWER`) | 6.2 (read again: right, but for NaN in the outward step, 6.1) |
| affine | `0x80ba6d80` | direct calls (`HL_GATE`, hash `fc814e67d0dad1eb`) | `critical-jobs.md` #3 (read again: right; the two multiply-adds are fused, the first product is not) |
| u1 | `0x81746440` | direct calls (`HL_GATE`, hash `851bc99bf31be697`) | 6.1 (read again: right, the NaN case corrected) |
| sphere | `0x800a8400` | direct calls (`HL_GATE`, hash `42b7877d24ec9c57`) | `critical-jobs.md` #1, completed below |

**The exactness rules as code** (`hl/math/Exact.h`, tested by `engine/native/tests/math_test.cpp`): every guest operation
is one call of a `Guard`, in the guest's order, which computes it in SSE (binary32 / binary64, round to nearest, host
MXCSR untouched) and records whether operands and result are ones on which x86 and the translation agree: inputs finite
and not subnormal; sums finite and above the smallest normal or exactly zero; products likewise, a zero only from a zero
operand; quotients and square roots likewise; narrowing to binary32 above the smallest normal or zero. These are the
translated code's own fast-path tests (`a64_fpx.h`), so the native path is exact under FPCR.FZ set or clear. The guest's
fused multiply-adds go through binary64 (the product is exact there) and are given up on a binary32 midpoint (the only
case where rounding twice differs; a test builds one). FMIN / FMAX are Arm's (truth table tested, NaN propagation
included); the outward step on the double's bits is the guest's, unordered compares included. A call whose FPCR has a bit
other than FZ, or any value outside the rules, is **declined**: the translated function runs.

**The sphere, completed from the code**: x0 = bounds object (+0 descriptor D, +56 the 32-byte record, none when 0), x1
+32 = the bone palette (64-byte matrices, four float4 columns). D +90 byte: 0 = one sphere under the bone at D +84; else
the bone list at D +32 (16-bit), the count at D +88 (the first sphere is used whatever the count). Spheres at D +64 (16
bytes: centre, radius). Per sphere: centre' = fma(fma(m0 cx, m1, cy), m2, cz) + m3 (4 lanes), the column lengths
sqrt((z^2 + x^2) + (w^2 + y^2)), their largest by compares (first, then a larger second, then a larger third), radius' =
r times it. The first sphere is the record. Each next one: d = centre' - C (4 lanes), d2 = (dz^2 + dx^2) + (dw^2 + dy^2),
g = (r' - R)^2 raised to 1e-4 (bits 0x38d1b717); if d2 < g, the record is replaced by the new sphere unless R > r' (the
copy is 32 bytes from the function's frame: centre, radius, then **12 bytes it never wrote**, the caller's stack at
sp - 28 .. sp - 17, which the native unit copies from the same place); otherwise dist = sqrt(d2) (a NaN goes through a libm
call: declined natively), q = d2 * (1 / dist), R' = (q + (r' + R)) * 0.5, C' = C + d * ((R' - R) / q), R' stored first.

**The differential check** (`HL_MATH_CHECK=1`): every call of every unit (or those of `HL_MATH_UNITS`) computes the native
record into scratch (holding the guest's 32 bytes on entry), runs the translated function for real (a gate calls the
lifted function again under a per-thread bypass; the pointer-reached unit calls `hl_translated`), and compares the 32
bytes. The game gets the translated results only. Counts every 10 s; the first ten mismatches of a unit are logged with
their inputs and both outputs. Results, PC 3050, build of `410f88b`, full 110 s runs (the last report of each run,
about 100 s in):

| scene | u2 compared | affine compared (declined) | u1 compared | sphere compared (declined) | mismatches |
|---|---:|---:|---:|---:|---:|
| castle-move (Kokiri entrance) | 295,625 | 8,713,228 (263,681) | 708,345 | 622,563 (24,931) | 0 |
| kokiri-idle (Kokiri entrance) | 318,018 | 8,740,444 (293,034) | 639,105 | 595,751 (23,317) | 0 |
| hyrule-walk (Kokiri entrance) | 338,678 | 9,549,889 (314,698) | 702,411 | 645,939 (25,238) | 0 |

The same check on the main PC (build of `324e7ce`, with every unit native by default otherwise), full runs:

| scene | u2 compared | affine compared (declined) | u1 compared | sphere compared (declined) | mismatches |
|---|---:|---:|---:|---:|---:|
| kokiri-idle (Kokiri entrance) | 744,408 | 24,046,249 (788,081) | 1,779,489 | 1,644,222 (62,858) | 0 |
| castle-move (Kokiri entrance) | 723,673 | 21,360,215 (668,154) | 1,696,723 | 1,522,972 (60,819) | 0 |
| hyrule-walk (Kokiri entrance) | 711,221 | 21,395,643 (666,650) | 1,681,693 | 1,513,747 (58,136) | 0 |

No call was declined for its FPCR. u1 and u2 decline nothing (u1: 348 calls in one native run); about 3% of affine and 4% of sphere calls are declined by
the value rules (which value was not looked into: they run translated, as before). FPSR: in about 19 u1 calls a run the
translated code raised a flag beyond IXC (the outward step of an exact zero gives a subnormal double, whose narrowing
raises IDC under FZ); the native path sets only IXC. FPSR is read back only by the SDK's context save / restore (4.1):
not a difference the game sees.

**Switches**: `HL_MATH` (0: nothing native; 1, the default: the validated units native), `HL_MATH_UNITS=u1,u2,affine,
sphere` (choose units, validated or not), `HL_MATH_CHECK=1`, `HL_MATH_LOG=1`. All four units are validated (the check
above) and native by default.

**Validation with the four units native** (main PC, `build/s5/valid.sh`, tag `s7v`): the three scenes ran to the end
(112 s), no crash, game speed ratio 59.7 (kokiri-idle), 59.9 (castle-move), 59.9 (hyrule-walk); calls answered natively
in the run, e.g. castle-move: u2 384,334, affine 11,894,740, u1 904,874, sphere 820,467. The last shots of each scene
look right (no black, missing geometry or tint); what they show differs from the reference shots as the reference runs
differ among themselves (the scenes' timing moves the characters). Memory: game RAM 2.8 / 3.2 / 3.3 GB, process RAM
7.1 / 8.2 / 7.7 GB (kokiri-idle / castle-move / hyrule-walk): these kernels allocate nothing.

### 8.1 Second session: u3, the fused-sum midpoint, what is declined

**u3, `0x817d9d80`** (the per-body box update, specification 6.3; `hl/math/BodyBox.h`, `src/math/BodyBox.cpp`, the body
and the other layouts in `hl/bridge/MathBridge.h`, the C surface `hl_math_body_box`, the OS layer's `run_body` in
`engine/host/hl_math.c`). Reached by a gate on the lifted function (`HL_GATE(817d9d80, ...)`, its one caller
`0x8182dc20`). The native side reads copies of everything the function reads and returns a plan: the body's 192 bytes
as the function leaves them with the bytes it stores, and the records it appends to the thread's stream blocks (block,
offset, record, the header word afterwards). The native run writes the stored bytes and the records (and marks them
for the write watch); the check runs the translation for real and compares the whole 192-byte body, the moved-bodies
block's header word, and each planned record and header. The shape's box is answered for the four functions that make
96% of the calls: the convex vertex set (`0x8173e2ac` -> u1), the oriented box (u2), and a segment's box `0x8174bb00`
(two vertices plus the radius, single precision: `segment_box` in `Bounds.cpp`); declined, the translated function
runs: the shapes `0x81a011b0` and `0x818556f0` (3.5%), the swept cast `0x817d8c90` (0.1%), no thread context, a full
stream block, and values outside the rules (0.2%: squares of velocities near 1e-20 that underflow, which Arm flushes
under FZ). Its only caller sets every register and the flags it reads after the call (read at `0x8182ecb8` .. and
both branch targets), so what a native answer leaves in caller-saved registers is not seen.

**The fused sum's midpoint rule, widened exactly.** The decline histogram (`hl math: <unit>: declined by rule: ...` in
the log, from the `Guard`'s first failure, `hl::math::Why`) showed that every declined affine call (3%) and all but
13 of 1.5 M sphere calls declined (4%) were on the binary32-midpoint rule of the fused multiply-add, with operands of
short mantissas whose binary64 sum is exact (e.g. a product of -1.5 units of the addend's last place). Rounding twice
differs from rounding once only when the binary64 sum was inexact; the `Guard` now gives up only then (exactness
tested by Knuth's two-sum: a zero error). After it: affine declines 0 to 2 calls a run, sphere 13 to 25 (products
that underflow, which Arm flushes under FZ: not widened, rare).

Check, main PC, build of `2f924ae` (`HL_MATH_CHECK=1`, every unit checked), full runs, the last report of each run:

| scene | u3 compared (declined) | u2 | affine (declined) | u1 | sphere (declined) | mismatches |
|---|---:|---:|---:|---:|---:|---:|
| castle-move (Kokiri entrance) | 246,611 (9,994) | 401,414 | 12,484,265 (0) | 976,964 | 912,770 (13) | 0 |
| kokiri-idle (Kokiri entrance) | 404,355 (33,863) | 761,782 | 23,947,254 (2) | 1,634,748 | 1,647,810 (25) | 0 |
| hyrule-walk (Kokiri entrance) | 360,135 (15,742) | 648,559 | 21,404,529 (0) | 1,525,367 | 1,524,230 (13) | 0 |

The same check on the PC 3050 (build of `8b2bf47`, u3 native by default otherwise), full runs:

| scene | u3 compared (declined) | u2 | affine (declined) | u1 | sphere (declined) | mismatches |
|---|---:|---:|---:|---:|---:|---:|
| castle-move (Kokiri entrance) | 147,621 (8,035) | 215,680 | 7,297,090 (0) | 507,015 | 513,282 (13) | 0 |
| kokiri-idle (Kokiri entrance) | 138,276 (6,121) | 219,947 | 7,958,830 (0) | 530,411 | 545,122 (13) | 0 |
| hyrule-walk (Kokiri entrance) | 167,551 (15,558) | 279,215 | 9,036,233 (0) | 606,182 | 619,576 (13) | 0 |

u3's declines by reason on the main PC (castle-move / kokiri-idle / hyrule-walk): shape 8,673 / 32,957 / 14,728, cast 338 / 250 /
317, values 983 / 656 / 697; none for FPCR (every u3 call ran with FZ set and nothing else). An earlier check build
(before the segment shape) compared 150,959 u3 calls in castle-move with no mismatch. FPSR: in 3 to 5 u3 calls a run
the translation raised a flag beyond IXC (as u1's, 8: not read back by the game).

Calls whose output overlaps their inputs: every C surface reads all it needs before writing (tested in
`math_test.cpp`, `outputs_over_inputs`: the same box with the output written over the inputs); u3 works on copies.
Whether the translated functions are ever called that way in the game is what the check covers: no mismatch.

**Switches**: as before (`HL_MATH`, `HL_MATH_UNITS`, `HL_MATH_CHECK`, `HL_MATH_LOG`); `u3` is a unit name, validated,
native by default with the four others.

**Validation with the five units native** (main PC, `build/s5/valid.sh`, tag `s7bv`, build of `fa783dc`): the three
scenes ran to the end (112 s), no crash, game speed ratio 60.17 (kokiri-idle), 59.76 (castle-move), 59.99
(hyrule-walk); u3 answered 365,279 / 395,701 / 360,936 calls natively (95%). The last shots of each scene look right
(complete geometry, no black, tint or flicker), differing from the reference shots only as the reference runs differ
among themselves. Memory: game RAM 2.4 / 3.2 / 3.1 GB, process RAM 6.9 / 7.7 / 7.7 GB (kokiri-idle / castle-move /
hyrule-walk): u3 allocates nothing (its plan is a per-thread buffer).

**Not done in this session**: `subIntegrateLastStep` `0x8182dc20` (1,591 insns, 7 indirect calls, Havok's block
allocator and profiler calls) and `solveJacobians` `0x8177b2a0` (3,969 insns, 48 calls, 7 indirect) were not read
beyond their call lists; no specification of them is written yet, and `BuildJacobians` was not started.

## 9. `subIntegrateLastStep` `0x8182dc20` (stream 7, third session)

Read whole from the image's instructions (1,591, every path). Names of fields say what the function does with them;
the guesses about their meaning are marked. Section 6.3's names for U3's inputs are kept where they meet: what 6.3
calls the motion M (x1) is the solver step data D below, and its motion state S (x5) is the motion.

### 9.1 Calls and arguments

Three callers: `0x8182f860` (from the solver task `0x819b8e20`, three sites: the one sampled), `0x8182fc40` (a 22-insn
forwarder) and `0x8182b0a0` (from `0x819bf460`). `0x8182f860` calls it with:

| arg | value |
|---|---|
| x0 | the simulation thread context T |
| x1 | the solver step info I (`0x819b8e20`'s +1880 object) |
| w2 | the substep (a byte) |
| w3 | `first` = (I +64)[substep].lo + 1: the first motion slot of the range |
| w4 | `count` = (I +64)[substep].hi - 1 |
| w5 | 0 |
| x6 | a work-range object on the caller's frame, made by `0x81708ba0(obj, 1, count, 1)` |
| x7 | 0 (with another caller: an array of 48-byte stream-range records, below) |
| [sp] | a profiler holder P (9th argument) or 0 |

Nothing is returned (the caller reads no register it did not set again: read at `0x8182f958`).

### 9.2 What it walks

- **The motions of the range, in the order a work-range object deals them.** `i` runs from 0 up to the end of the
  current chunk (object +12); at the end of a chunk `0x8170901c(obj, &chunk)` deals the next one (an atomic add on the
  object's counter, `0x81708ea0` when it runs dry); it returns a negative value when the range is done. With the
  caller's own object (`0x8182f860`) one thread takes every chunk in increasing order, so `i` = 0 .. count-1 (likely:
  `0x81708bc0` was not read; the check of 9.6 verifies it in the game).
- For each `i`, two 32-byte solver velocity entries: **A** = (I +104)->[first + i] and **B** = (I +128)->[first + i]
  (pointers at I +0x68 and I +0x80). An entry holds two vectors: **V** in floats +0, +4, +8 and **W** in floats +16,
  +20, +12 (lanes x, y, z; the vector registers carry `(+0, +4, +8, +12)` and `(+16, +20, +12, +12)`). V turns the
  orientation (angular velocity), W moves the centre of mass (linear velocity): read from what each integrates. A +24 is
  a 64-bit value used only as zero / not zero ("A has a modifier", below). B +24 and +26 are two 16-bit packed floats
  (the half shifted left by 15: `(h << 15)` as a float's bits), **maxW** and **maxV**; B +28 is a word: bits 0-4 a count
  n, bit 5 and bit 6 flags, bits 8-31 the **motion id**.
- The motion: 128 bytes at `(*(I +0x50))->+16 [id >> 6] + (id & 63) * 128` (pages of 64). Fields used: +0 orientation
  quaternion (x, y, z, w), +16, +24, +32 the centre of mass in binary64, +40 .. +60 (V x, y, z, then W z) and +56, +60 (W
  x, y): the velocities of the previous substep; +64 .. +84 the same layout for the "integration velocities"; +92 a byte,
  the motion's cell (0xff: none); +93 a byte, a weight; +94 a 16-bit packed float written 0x3f80 (1.0); +96 the first
  body's id (24 bits); +100 a 16-bit word (bits 0-14: "has integration modifiers"); +102 a half (the high half of a
  float); +112 four halves (damping, likely); +120 a half; +123 a byte, the motion-properties index; +124 a word, flags
  tested against the callback lists' masks.
- D = I +0x10 (pointer): the solver step data. Read: +32 a float, +96 / +100 the step pair t = (t0, t1), +104 a pair,
  +136 a float s, +144 a pair, +192 and +208 two float4 Q0, Q1.
- G = `*0x84ca4680` (as in 6.3): +0x50 a pair g50, +0x60 a float4 C (the constant "one", likely 1.0 in every lane: read
  at run time), +0x150 a pair h, +0x3f0, +0x400, +0x410 three pairs c1, c2, c3 (a polynomial's coefficients).
- The bodies of each motion: a ring from the motion's first body id through body +0x84 (next id) back to the first;
  body address `(*(I +0x48))->+32 [id / 42] + (id % 42) * 192`.

### 9.3 Per motion, in the guest's order (single precision, each operation separately rounded, no fused operation)

Notation: `|x|²` of a 3-vector is `z² + (x² + y²)` (the pair sum first; lane order of the guest), `pk(h)` the float whose
bits are `h << 16`, `rs(x)` the integer step `0x5f375a86 - (bits(x) >> 1)` taken as a float (0 when x's exponent field is
0): an exact integer operation, not an estimate instruction.

1. `dV = A.V - B.V`, `dW = A.W - B.W` (lane by lane). **Steps 2 to 4 run only when A +24 is not zero** (`0x8182e2e0`:
   otherwise `cV = dV`, `cW = dW`, `r = C.lo`, straight to step 5). `mV = maxV²`, `mW = maxW²` (the game's maxima are
   often `0x7f7f0000`, whose square is +inf: harmless, the squares are only compared). `LV = |dV|²`.
2. **Clamp V.** If `mV >= LV`: `cV = dV`, `k = C.lo`. Otherwise: if any lane of `(dV, A.s12 - B.s12)` is NaN, `cV = 0`,
   `k = C.lo`; else `k = (LV's exponent field 0 ? 0 : C.lo / sqrt(LV))` (two lanes, the pair C.x, C.y), `cV = dV · (k ·
   maxV)` (lanes x, z by the first lane of the pair, y by the second); then a **clamp record** is appended (9.4, kind 0),
   and `r = FMIN(C.lo, k · (D104 · pk(M102)))` (used only by the modifier call).
3. `LW = |dW|²`. **The n path** (n = B28 & 31 not zero): `n = float(n)`, `e = (n · 2^-10) · n`, `s3 = e · D32`. The
   threshold pair T: if B28 bit 6 is set and `pk(M120)` is neither 1.0 nor 0: `m = |pk(M120)|`, `T = (m · s3) · rs(m)`
   with the test value `(m · s3)²`; if it is 0: `T = g50`, test `g50²`; else `T = (s3, s3)`, test `s3²`. If `LW >= test`
   nothing happens; otherwise `u = D144 · T`, `e2 = (e · (e · 0.75)) + 0.25`, and: if `LW · e2 > u²`: `dW = dW · FMAX(g50,
   C.lo - rs(LW) · u)` (pair broadcast as above); else `dW = 0`, and `cV = 0` too when `u² > |cV|² · e2` (with `|cV|²` in
   the order `z² + (x² + y²)`).
4. **Clamp W** as V, against `mW >= LW` (LW from before step 3), with maxW, on dW as step 3 left it (the NaN test on its
   four lanes, the factor `C.lo / sqrt(LW)` from the unscaled LW); record kind 1, no `r`. `cW` is the result.
5. **New velocities.** `nW = (B.W + cW · Q0) · (Q1 · s)`, `nV = (cV · Q0 + B.V) · (Q1 · s)` (4 lanes; the order of each
   sum as written). If A has a modifier and `M100 & 0x7fff`: the virtual call (9.5, #2) with `r · nW` (r times the NEW W: the register that held Q0 holds the new W by then; read as `r · Q0` until issue 156, which made settled bodies spin) and the two new
   velocities on the stack (it may change them).
6. **Damping.** `f = C - FMIN(t · pk4(M112), C)` (lanes: t0 · d0, t1 · d1, t0 · d2, t1 · d3); `iW = cW · f2`, `iV = cV ·
   f3`. If B28 bit 5 (byte) is set: `iW` is kept where `|nW|² > |iW|²`, else `nW` replaces it (the same for V), and the
   per-body flag value gets 0x1000.
7. **Callbacks** (9.5, #3, #4) when `(M124 | 2)` meets the masks of the context's two callback lists; they may change
   `iW, iV, nW, nV` and the moving flag.
8. **Stores** (always): M +64 = (iV.x, iV.y, iV.z, iW.z), M +80 = (iW.x, iW.y), M +40 = (nV.x, nV.y, nV.z, nW.z), M +56 =
   (nW.x, nW.y), M +94 = 0x3f80. **Moving** = any of lanes 0-2 of iW, iV, nW, nV not equal to zero (a NaN counts).
9. **Integration** (moving only): `a = (nV · t) · h` (lanes by t0, t1, t0 and h0, h1, h0), `x = nW · t`. `s = (a.x² + a.y²) +
   a.z²`; `kq = C.lo + s · (c1 + s · (c2 + s · c3))` (a pair). With q the orientation: `w' = kq0 · q.w - ((a.x q.x + a.y q.y)
   + a.z q.z)`; for each lane j of x, y, z: `q'_j = (a_j · q.w + c_j) + q_j · kq_(j&1)` where c = (a.z q.y - a.y q.z, a.x q.z -
   a.z q.x, a.y q.x - a.x q.y) (each the difference of two products). `N = (q'x² + q'y²) + (q'z² + w'²)`, `q'' = q' /
   sqrt(N)` (4 lanes). Centre of mass: `com_k += (double)x_k` (binary64 add of the widened float), stored +16, +24, +32;
   then the orientation +0.
10. **Deactivation** (when the context's +8 object +0xdb8 is set: the bit field at `*(*(T +0x4b8))`): when A +24 is zero
    and the motion moves, the byte +11 of the motion's 16-byte deactivation record (`(*(I +0x88))[id >> 6] + (id & 63) ·
    16`) is cleared if the motion's previous V and W (M +40, +44, +48 and +56, +60, +52, read before step 8; the
    compares flush subnormals under FZ) are all zero, and nothing happens otherwise; in every other case (A +24 set, or
    the motion still) `0x81830268(record, motion, properties (T +0x30 -> + M123 · 68), &previous W (x, y, z, z on the
    frame), the squared step pair (fp - 0x58))` runs (a leaf of 850 lifted lines: reads the motion, writes the record)
    and, when it returns non-zero, bit `first + i` of the bit field is set (plain read, or, write). (Read again in the
    third stream: the first reading had the zero test on dW and the call in the other branch.)
11. **Cell.** `P = ((float)com.x, (float)com.y, (float)com.z, 0)`; `cell = (I +0x18)->vtable[+0x28](obj, &P, cache)` (9.5,
    #5; the cache is a 0x130-byte block on the frame, set up on the first motion by vtable[+0x20](obj, substep, count,
    cache) when its first word is 0xff). If M92 != 0xff and differs from `cell`: a **cell record** (9.4). If `*(T +0x4d8)`
    (a table of 32-byte cells) is set: the cell's four int64 accumulators get `FCVTZS(lane) · w` (32-bit) sign-extended,
    lane by lane, for the lanes `(P.x · 128, P.y · 128, P.z · 128, C.x)` (the last not scaled); w = M93 · the byte at I +
    (A +24 not zero ? 0x98 : 0x99).
12. **Bodies** of the motion's ring, in ring order: if body +0x8c bit 0 is clear and the listeners' count `(I +0x48) +0x500`
    is not zero, an atomic OR of `1 << (id & 63)` into word `id >> 6` of each listener bit field; then body +0x5c (16 bits)
    = (moving << 10 | the 0x1000 of step 6) | ((body +0x5c >> 9) & 0x20); then U3 (`0x817d9d80`, section 6.3) with (T, D,
    `*(T +0x10)` + body +0x8d · 104, I + 0x20, body, motion); then the body's 32-byte cache entry (`(*(T +0x4e8))[id >> 8] +
    (id & 255) · 32`) gets +12 (4 bytes) and +16 (8 bytes) zeroed.

### 9.4 Its stream records

All go to the thread's block-stream writer at T +0x520 (its current block's first word: bytes used in the low half,
records in the high half; records from block +32; a block holds 4,096 bytes). Before each record, while the used bytes
are 0xfc0 or more, `0x816ef7bc(T +0x520, *(T +0x4e0))` (the block allocator) gives a new block. Each record adds 0x10020
to the header (one record, 32 bytes) and writes:

| record | +0 | +4 | +8 | +12 | +16 | +17 | not written |
|---|---|---|---|---|---|---|---|
| clamp (V: kind 0, W: kind 1) | 0x03000020 | 6 | 0x00ffffff | motion id | kind (32 bits) | | +20 .. +31 |
| cell | 0x03000020 | 0 | first body id (M96, 32 bits) | motion id | old cell (byte) | new cell (byte) | +18 .. +31 |

The bytes a record leaves unwritten keep what the block held. The writer's own fields (T +0x520 .. +0x538) change only
through the allocator.

### 9.5 Its calls

| # | call | when | class |
|---|---|---|---|
| 1 | `0x800430a0(P, name, name + 0x12)` / `0x800431c8(P, ...)` | P not zero, at entry / exit | profiler (phive timer) |
| | `0x816e09e0` + monitor-stream records, `0x816e23f0` / `0x816e2558` (string id, stream grow), `0x83c61ca0` / `0x83c61cb0` (static-init guard) | the global profiler byte `*(*0x84cb83b0)` set and P +0x70 not zero | Havok profiler |
| | `0x8170901c` | end of a chunk | work-range dealer (atomic) |
| 2 | `(*(T +8) +0xd70)->vtable[+0x28]` | A +24 not zero and M100 & 0x7fff | integration modifier (indirect) |
| 3, 4 | list 1 at `*(T +0x40)` +0x1210 (mask), entries (mask, object) from +0x1220, count +0x1218: vtable[+0xb8]; list 2 +0x1320 / +0x1330 / +0x1328: vtable[+0xc0] | `(M124 \| 2)` meets the list's mask | motion callbacks (indirect) |
| 5 | `(I +0x18)->vtable[+0x20]`, `[+0x28]` | first motion; every motion | cell set-up and cell lookup (indirect) |
| | `0x81830268` | deactivation on and not the zero case | deactivation check (direct, leaf) |
| | `0x816ef7bc` | a block full | block allocator |
| | `0x817d9d80` | every body | U3 (native) |
| 6, 7 | `(*0x84cb8168)->vtable[+0x20]` | the cache's two arrays, when allocated | heap free |
| | `0x8182fddc`, `0x8182ff20`, `0x8182fc94` | x7 not zero | stream-range records (another caller's path) |

With x7 not zero (not `0x8182f860`'s calls) the function also closes and reopens the writer's current range (T +0x730
.. +0x73c, the stream array T +0x768 / +0x770 of 80-byte entries) around each chunk and appends a 48-byte record per
chunk to the x7 array. No lock is taken by the function itself (the listener bits are atomic ORs; "locks" in 2.1's
summary were these and the dealer's atomic add).

### 9.6 Native: the whole function (unit `sil`, stream PHYS1)

`subIntegrateLastStep` is native for the solver task's calls (`0x8182f860`'s: return address `0x8182f958`, x7 = 0):
`run_sil` / `sil_native` in `engine/host/hl_math.c`, the motion's arithmetic in `hl/math/MotionStep.h` (now two stages,
below). Nothing is left to the translation inside such a call: the driver follows the function's order and calls every
callee as the guest does, from a frame laid out as the guest's (0x530 bytes below the caller's stack pointer: the cell
cache at +0x1c0 with its two inline arrays, the work-range chunk at +0x1a0, the modifier's three vectors at +0x130 /
+0x180 / +0x190, the previous W at +0x170, the squared step pair at fp - 0x58), with the guest's return addresses:

1. entry: the phive timer `0x800430a0` when P is not zero; the deactivation bit field; the step pair squared (stored
   for the deactivation check); the cache and chunk set up as the guest's;
2. for each chunk the dealer `0x8170901c` gives, for each motion: the cell set-up (cache word still 0xff), stage one
   of the step (`motion_first`: steps 1 to 5), the clamp records (the allocator `0x816ef7bc` while the block is full),
   the integration modifier (its three vectors on the frame, read back), stage two (`motion_second`: steps 6 to 9 and
   the cell position, from the motion as read after the modifier but the damping halves from before it, as the guest
   loads them), the motion's stores (+40 .. +87 and +94 always, +0 .. +39 when it moves), the deactivation (9.3 step
   10), the cell lookup, the cell record, the accumulators (from the position read back from the frame), then each body
   of the ring: listener bits (atomic ORs), the body's flags at +0x5c, u3 (`0x817d9d80` through its gate: native
   itself), the body's cache entry;
3. exit: the cell cache's arrays freed to `*0x84cb8168` when the set-up or lookup allocated them, the timer's exit
   `0x800431c8`. Registers: x29, x30, sp as on entry; the callee-saved ones are never touched (the callees keep them).

**Exactness without declines.** Each stage computes with the Guard first; when a value falls outside its rules the
stage is computed again with the translation's own operations: the runtime's soft-float bodies (`recomp_fpe_add32`,
`_sub32`, `_fma32` with a signed-zero addend for FMUL, `_div32`, `_sqrt32`, `_add64`, on the calling thread's FPCR and
FPSR), and, for what the native side does itself, Arm's flush-to-zero rules (FMIN / FMAX, compares and the widening
flush subnormal inputs under FZ; a narrowing below 2^-126 before rounding gives a signed zero; FCVTZS of NaN is 0).
Every operand order is the guest's, so NaN payloads propagate as Arm's. A call therefore never gives up after it
started writing; it is declined (the translation runs) only before anything is written: the other callers and the
stream-range path (x7), an FPCR with a bit other than FZ, Havok's profiler switched on (`*(*0x84cb83b0)`), a motion
callback list with a non-zero mask (none in the scenes), a count outside 1 .. 4096.

**Corrections to 9.3 found on the way**: the deactivation's zero case (step 10, rewritten); the n path is taken in the
game (with A +24 set: every motion with the modifier also has n bits); lane 3 of the V-shaped vectors (the float at +12)
reaches the modifier and is computed for it.

### 9.7 The check and its results

`HL_MATH_CHECK=1 HL_MATH_UNITS=sil` replays each call: the bytes it may write are copied (the range's motions, each
motion's deactivation record, every body of every ring and its cache entry, the deactivation bit words of the range,
the thread's three stream blocks, the writer's fields, the caller's work-range object); the native driver runs (the
timer hooks left out); its results are kept and the entry state put back; the translation runs for real on it; both
results are compared byte for byte, and the translation's stay. The accumulators are compared per cell the native run
added to (logged, and the additions taken off before the translation runs): the table of one thread sits beside the
other threads' (1 KB apart), so copying and putting back a fixed span raced with them (the first check build's only
mismatches, 31 of 1,983 calls, were that). The listener bits are atomic ORs of the same bits on both sides and are not
put back. A call that takes a new stream block is not compared (counted: none in the runs).

Results, main PC, build `ph1c` (`HL_MATH_CHECK=1 HL_MATH_UNITS=sil,bend`), full 100 s runs, the last report of each run
(calls and comparisons from the unit's counters, the motions' classes from the histogram line of about the same moment):

| scene | calls | x7 path (left to the translation) | calls compared | motions | exact path (stage one / two) | with the modifier | cell records | mismatches |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| castle-move (Kokiri entrance) | 13,173 | 144 | 13,029 | 116,641 | 26 / 712 | 30,902 | 169 | 0 |
| kokiri-idle (Kokiri entrance) | 14,504 | 144 | 14,360 | 106,970 | 5 / 0 | 50,249 | 157 | 0 |
| hyrule-walk (Kokiri entrance) | 14,085 | 144 | 13,941 | 211,867 | 16 / 7 | 58,083 | 171 | 0 |
| Market (market-spin, save market-mid) | 14,927 | 2,543 | 12,384 | 699,087 | 83 / 613 | 65,148 | 601 | 0 |

An earlier castle-move run of the same check (build `ph1b`) compared 15,315 calls with no mismatch. No call was declined
for its FPCR (FZ alone in every call), the profiler or a callback mask; no call took a new stream block. The clamps were
never taken (the maxima are large); the n path runs on every motion with the modifier. `sil` is validated: native by
default (`HL_MATH=1`), with u3 inside it native too.

## 10. The contact solver's `solveJacobians` `0x8177b2a0` (stream 7, third session: partial)

Read: the entry, the walk over the Jacobian stream, the record header, the cache of the two bodies' velocities, the
three forms of the normal rows' loop (0x8177b9e0 .. 0x8177c634); not read: the friction and angular parts after the
normal rows (0x8177c634 .. 0x8177e0ec), the modifier and "fire modifiers" paths, the tail. Reached through the stream
contact solver's vtable only (no direct caller).

- **Arguments**: x1 the solver thread context (kept at sp +0x7b8), x2 the step info I (the same object as 9.1's x1:
  its +0x68 and +0x80 velocity arrays), x3 the solver parameters P (+0 an int, +8 a pair, +16 a flags byte: bit 1, 2, 3
  choose paths), x4 the first range of the Jacobian stream, x5 a pointer to the impulses' output (the accumulated
  impulse of each contact point is stored there, 4 bytes a point, in record order), x6 and x7 pointers to two ints,
  the first slots of the two velocity sets (`(I +0x68) + 32 · *x6` and `+ 32 · *x7`, the same for +0x80): a record's
  flag bit 0 chooses the set of its first body, the set after it holds its second.
- **The walk**: a range is (+0 block, +8 16-bit offset of the first record from block +32, +12 record count, +16 the next
  range, +24 a byte, the stream id, which must stay the one of the first range); records follow one another in the block
  (their size from their header and point count, not read).
- **The record header** (read): +0 16-bit flags (bit 0 the velocity set, 0x30 the friction kind, bit 6 "two bodies
  move" (the rows subtract the second body's velocity), bit 7 a record handled by `0x81785c00` (the "second Jacobian type"
  of 2.1), 0x300 the form of the normal rows (0, 0x100, 0x200; another value traps), bit 10, 11, 13, bit 14: set bit 5 of
  both bodies' entry flags word at +28); +2 a byte (bits 0-2: the record and its impulse pointer are appended to one, two or three of
  the frame's deferred lists, solved later through `0x81785c00`; bit 0 also a path at `0x8177c968`); +4 the number of contact points; +5 a byte (bits 1-3 material scaling of the rows from tables at
  `*0x84cc1a80` / `*0x84cc1a88`, bit 4 a path at `0x8177ce38`, bit 6 kept); +6 a byte (0xe0 = 0x60 with flag bit 10: a
  separate path); +7 a byte (a count scaled by I's pair at +0x200); +8 and +12 the two bodies' ids (compared with the
  previous record's); +16 a float4 (the normal, and in w a factor); +40 and +44 the two velocity slots; +64 on, 32 bytes a
  point (two float4: the point's angular Jacobians, the w lanes the right-hand side and the effective mass); after the
  points, the friction rows (+0x9c + 32 · points: a factor; +0xc0 + 32 · points: a float4).
- **The velocities' cache**: the two bodies' entries (A: V, W as in 9.2, and their packed maxima as floats) are loaded
  into a frame block at the start of each record (the second body's only with flag bit 6) and written back at its end
  (V and W.z at +0, W.x, W.y at +16; `0x8177cbd0`). The comparison of a record's body ids (+8, +12) with the previous
  record's decides only whether the deferred lists are solved (`0x81785c00`, on the previous pair) before the new record:
  so the deferred records of a pair are solved after all its direct records, and their order is part of the result.
- **After the normal rows**, with friction (flags 0x30) and P +16 bit 3 clear: the friction rows use integer "magic"
  steps (`0x7ef504f3`, `0x5f2fed52`, with `0xbf0e425b`, `0x3fc6fa83`: reciprocal and reciprocal square-root
  approximations by an integer subtraction and a polynomial refinement, exact operations a native version can
  reproduce), and FMIN / FMAX clamps against the globals' +0x1c0 and +0x260 pairs; not read further.
- **The normal rows** (each point in record order, Gauss-Seidel: each point's impulse changes the cached velocities
  before the next point is solved): the relative velocity along the point's Jacobians, `(J.ang0 · V0 + J.ang1 · W0) +
  n · (W0 - W1)` summed as `z + (x + y)`, plus the point's right-hand side; the impulse `Δ = max(-acc, eff · (rhs - v))` (a
  pair through FMAX against the accumulated impulse, the guest's operands in that order), the accumulated impulse at
  `*x5` updated, the velocities changed by `Δ` times the Jacobians and the inverse masses (4-lane products, then sums in
  the guest's order). The three forms differ in which body moves and in a clamp of the target velocity (`FMIN` with the
  solver step data's +0 and +0xd0 factors in the 0x100 and 0x200 forms).
- **Calls** (48 sites): `0x81775920` (set-up of the frame's modifier lists), `0x8169ed90` / `0x8169e414` / `0x8169d98c` /
  `0x8169e0cc` / `0x8169e1ec` (Havok's monitor / timer helpers, likely: not read), `0x81785c00` (5 sites: the records with
  bit 7 and the deferred lists, with the frame's cached velocities), `0x8178413c` (6: an array's reserve, when a deferred
  list is full), `0x81784840`, `0x81784a80`,
  `0x81784260`, `0x81784460`, `0x81784620` (row kinds of the paths not read), `0x8178d820` / `0x8178d870`, `0x816ef7bc`
  (the block allocator: an output stream), the profiler set (`0x816e09e0`, `0x800430a0`, `0x800431c8`, `0x816e23f0`,
  `0x816e2558`, the static-init guards), `0x8017188c` (phive), and 7 indirect calls (the modifiers' callbacks, "fire
  modifiers": 2.1).

Not yet: the friction and rolling rows' arithmetic, the paths by P's flags, what the output stream receives, the
records' size rule, the histogram of paths in the game. No native code for it.

## 11. Where the physics time is now, by leaf (stream N4, static re-aggregation; no run)

Source: the three sampled castle-move runs of `hot-functions.md` (`build/hotfn/r1..r3.recs.json`), taken on a build
**before** U1, U2, U3 and the affine and sphere kernels were native, so those leaves (`0x81746440` 5.3%, `0x81a040bc`,
`0x8174bb00`, `0x80168130`) are already gone from the real profile. The 5,678 samples are the chain-flagged samples
whose stack holds a physics root (narrow phase `0x8191ee00`, solver `0x819b8e20`, BuildJacobians `0x819aeae8`, world step
`0x803749e0`, point queries `0x82bcfae0`, cloth `0x8016b320`); shares below are of those samples, as innermost `f_`
(self). The chain flag counts every thread's work inside a chain window, so the six-wide narrow phase is
over-represented against its effect on the chain (only the last instance to finish counts, `critical-jobs.md`).

| self rank | leaf | insns | share | kind | notes |
|---:|---|---:|---:|---|---|
| 1 | `0x8173b340` (EPA, penetration depth; children `0x8173a830`, `0x8173ae00`, `0x81738fa0`, `0x8173a5c0`) | 800 | 10.5% | doubles and floats, 3 indirect calls | no fused op (add/mul/sub 32 and 64 only): bit-exactness is plain IEEE |
| 2 | `0x81779980` (contact Jacobian set-up for new manifolds, 2 callers `0x8177b020`, `0x8177f720`) | 1,413 | 6.9% | floats and doubles, 2 indirect calls, one callee `0x81707300` | no fused op |
| 3 | `0x81730760` (GSK iteration) | 2,040 | 5.8% | 4-wide float, 6 indirect calls | no fused op; 10 callers |
| 4 | `0x81746440` (U1) | 124 | 5.3% | already native | |
| 5 | `0x81c86720` (cloth link constraints) | 401 | 3.6% | uses the reciprocal square root estimate | cloth, off the narrow phase |
| 6-7 | `0x81b8c000`, `0x81b5a3c0` (cloth collide and solve) | 17,427 / 4,803 | 3.4%, 3.3% | | |
| 8 | `0x817472e0` (support point of a 1 to 4 vertex convex: jump table on the count, a direction in x1, 16-byte result in x2) | 186 | 3.1% | 4-wide float with FMIN/FMAX and compare-select; no calls | smallest, self-contained leaf of the top ten |
| 9 | `0x8003dac0` (phive, fma32 105) | 3,026 | 2.9% | fused | |
| 10-11 | `0x819783e0`, `0x817036a0` | 1,042 / 111 | 2.4%, 2.3% | `0x817036a0` is doubles only, no calls, 4 callers | second smallest leaf |
| 12 | `0x8176c980` (GSK driver) | 3,386 | 2.0% | | |
| 13-14 | `0x81855f40`, `0x817da900` | 252 / 498 | 1.7%, 1.5% | | |

Per root, the samples are: narrow phase 3,100, cloth 1,398, world step 479, BuildJacobians 280, point queries 224,
solver 197 (the solver is one thread, the narrow phase six: the samples measure CPU, not chain time; the solver's
chain share stays the largest serial one, section 5).

Reading of it: after the five native units the next compute leaves by measured cost are the penetration-depth routine
`0x8173b340`, the contact set-up `0x81779980` and the GSK iteration `0x81730760`, none with a fused instruction (so the
exactness machinery of `Exact.h` covers them without the binary64 detour), and, much cheaper to write, the support
function `0x817472e0` and the doubles-only `0x817036a0`. Both big three run inside the six-wide narrow phase, so their
effect on the chain is below their share; the solver's own `solveJacobians` (section 10) and `subIntegrateLastStep`
(section 9) stay the serial ones. A fresh sampled profile of a build with U1 to U3 native was not taken in this
session (the machine was reserved for a release check): the table is re-aggregated from the old samples and must be
redone with `build/hotfn/drive.py` before the order is relied on.

## 12. Two narrow-phase leaves, native and unchecked (stream N4; written without the game running)

Written from the image's instructions (`0x817472e0`: 186, `0x817036a0`: 111), tested without the game
(`engine/native/tests/support_test.cpp`: a brute-force argmax over sets of 1 to 40 vertices, ties, the give-ups, the
relative placement against the identity and a plain formula, the C surface). **Not yet compared with the translation in
the game**: both units are `validated` 0, off by default, and have never been run in the game or built into it; they
come on only after `HL_MATH_CHECK=1` shows zero mismatches in the three scenes and a heavy one.

**Support point `0x817472e0`** (unit `support`, reached through a pointer: `HL_ANSWER`; `hl/math/Support.h`). x0 = a
vertex set header (a relative 32-bit offset, 0 meaning none, then the count n), x1 = a direction (float4: x, y, z used),
x2 = a 16-byte output. Vertices are 12 bytes (x y z). It jumps on n & 3 through a four-byte table: 1 vertex (n = 1 mod 4),
2 (n = 2 mod 4: the other two lanes padded with a module constant, a large negative, and the lane indices), exactly 3
(n = 3: three dot products, the lane at the maximum found by a compare mask and a 8-byte table giving the index: the
highest lane at the maximum), or the first four (n = 0 mod 4, and any n = 3 mod 4 but 3). Each case fills four lane
maxima and four lane indices; then rounds of four vertices each from the vertex `start` (1, 2 or 3) by fours while the
count allows: dots are `(x dx + y dy) + z dz`, each product rounded; a lane takes the new vertex only when strictly
greater; the rounds read up to three vertices past the end (Havok's padding). The end picks per pair the first of a tie
(lane 0 against 1, lane 2 against 3), then the pair with the greater maximum, ties to the first pair. The output is the
chosen vertex's 12 bytes and, in the fourth word, its index or-ed with 0x3f000000. The tables are read from guest memory
at each call by the OS layer (jump bytes `0x83eb4560`, mask table `0x83eb09b0`, the padding float at +0x30 of the block
the pointer at `0x84ca4680` holds, the step and lane indices at +0x40 and +0x50 of the block the pointer at `0x84cb8120`
holds), so the native code assumes none of them. Declines: n < 1, no array, an unknown jump byte, and any dot-product
operand or result outside the exactness rules (a vertex the rounds read past the end that is not an ordinary float
included). Callers: through a pointer only (no direct caller in the lifted code).

**Relative placement `0x817036a0`** (unit `relxf`, direct callers `0x819855f8` (2), `0x8197943c`, `0x8197be18`,
`0x819836c0`: `HL_GATE`, hash `b55701fae919e72f`). x1 = transform a, x2 = transform b (precise transforms of 76 bytes:
three float4 rows, high translation at +48, low at +64 and +72), x0 = an 80-byte result: the rows `out_r = c2 b_rz + (c0
b_rx + c1 b_ry)` per lane with c0, c1, c2 the columns of a's rows (the fourth lanes of the columns are the second and last
float of a's third row), then the translation `((b high + b low) - (a high + a low))` in binary64, rotated by a's rows
(`z + (x + y)` per row, in binary64), stored as a float high part (x, y, z, z) and the float low part (what the float left,
three floats), and a zero word at +76. Reads all before it writes. Declines on any used input or result outside the rules
(inputs that nothing reads are not looked at).

Switches: unit names `support` and `relxf` in `HL_MATH_UNITS` (`HL_MATH_CHECK=1` to compare; the check compares the
function's whole output, 16 and 80 bytes: `Unit.out_len`). Gates: the hash above is of the lifted text on this PC; the gate
goes in only when the hash matches, and another tree's build takes it out again (the lift's work folder is shared),
which is the existing rule of `nx2/hl_gates.py`.

## 13. Contact Jacobian set-up `0x81779980` (stream N4: first reading, partial)

Read from the image's instructions (1,413; the first 300 and the structure of the rest: calls, branches, loops, the FP
census). Not a complete specification: what is established, and what a complete one still needs.

**Where it sits.** Two callers: `0x8177b020` (the direct path the narrow phase takes for new manifolds, through
`0x81902240` -> `0x81782ca8`) and `0x8177f720`. `0x8177b020` (153 instructions) is the record writer's wrapper: it takes
the thread's Jacobian stream block (`*(args +0)`, a block whose first 16-bit word is the used byte count, records start
32 bytes after the block's start plus that count; when fewer than `0xfe0 - size` bytes remain it calls the block
allocator `0x816ef7bc` in a loop), computes the record's size from the manifold (`0x40 + 0x20 * points`, `0xc0` in the
other case, plus bits for friction rows, plus a byte from a table at `*0x84cc0818` indexed by a flag byte it builds),
builds the record's flag byte (`w26`: from body flag masks at the world object's `+0xbb0` and `+0xcc0`, the pair's `+0x99`
bits, `+0x94 == 2`, a world setting at `+0x758` +0x18), and calls `0x81779980` with: w0 = bit 0 "the second body's
manifold word at +0x58 is zero" (the two-body form), x1 = the first object (its `+0x58` float, a friction or restitution
scale), x2 = the pair's body data (offsets used: `+0x40..+0x6f` the two bodies' positions in double and float parts, `+0x94`
a byte (2 = a special pair), `+0x99`, `+0x9a`, `+0xa0` a pointer copied to the record's `+0x20`, `+0xd8` a float, `+0xe8`
filter bits, `+0xf0` a 16-bit mask, `+0xf8` the world, `+0x10a` a byte), x3 = the manifold (`+0x10..+0x3f` the transform
and the two bodies' double translations, `+0x40..+0x5f` four float pairs of translation, `+0x60`, `+0x80` the two bodies'
inertia rows, `+0xd0` a float tested against `0x5f7f0000` (a huge-value test), `+0xd4` a byte, `+0xf0` a mask, `+0x108` a
byte), x4 = a float4 of per-axis scales, w5 = a byte from the caller's stack, and on the stack the record's pointer, its
size and four flag bytes. After the call the wrapper adds a small count to the stream's counter (`+0x10`) and the record's
size to the block's used count.

**What it writes**: the record of `physics-loops.md` section 10's header table: +0 the 16-bit flags word (built from
bits: a huge-value test of `+0xd0`, the pair masks `0x3f` of `+0xf0`, `0x1000` from the stack flag, bit 10 from `+0x94 !=
0`, bit 11 from `+0x108`, bit 13 and `0x80` from a "second body moves" test whose operands are a dot of the relative
position with a row and its square), +2 a flag byte of the deferred lists (from the caller's flags and `+0x9a`), +3 a
byte, +4 the point count (`+0x58` of the first object), +5 and +6 bytes (+6 from the two-body form), +7 the manifold's
`+0xd4`, +8 and +12 the two bodies' ids (their `+0x58` words), +16 a float4 (the normal, with its w lane a factor), +0x20 a
pointer, +0x28 and +0x2c the two bodies' velocity slots (a body whose slot is `0x7fffffff` gives 0), +0x30, +0x32, +0x34 and
+0x38 sixteen-bit values: the high halves of four floats (the position quantised by dropping the low 16 bits: `shrn #16`),
then from +0x40 the points, 32 bytes each (two float4: the point's two angular Jacobians, with the right-hand side and the
effective mass in the w lanes), and the friction rows after them. The deferred lists (flag byte +2 bits 0 to 3) are
appended through the tables at `*0x84cc1a78 .. 0x84cc1a90`: zeros or copies of the manifold's `+0xd0..+0x10f` words into
the slots the tables name, in the record, for each point count up to 0x20.

**What it is made of**: no fused operation, no reciprocal or reciprocal-square-root estimate, 4 divisions, 1 square
root, 4 FMIN and 5 FMAX, one FCVTZS (float4 scaled by a table at `*0x84ca4680 + 0x350` and added to a base vector at
`*0x84cb8120`... the quantisation of the offset), one SCVTF (the point count), 3 table lookups (TBL: lane shuffles with a
constant at `0x83e41000 + 0x1a0`), 2 bit-selects. Doubles are used for the translations (the bodies' double parts summed
and differenced, then narrowed), floats for the rest: the exactness rules of `Exact.h` cover every operation kind present
(this function needs no `fma` and no estimate). One direct call (`0x81707300`, with two negated pairs of doubles: a small
numeric helper, 124 instructions' worth not read), and **one indirect call**: a loop over the world's list of contact
modifiers (the count at the world object's `+0x998`, 16-byte entries of a mask and an object, filtered by the pair's filter
bits `+0xe8`), each called through its vtable slot `+0x68` with eight arguments (the record among them). That call is the
function's one callback into actor and phive code: a native version has to decline whenever the list holds an entry whose
mask meets the pair's bits (or run the translated function whole), because the modifier may write the record the native
code is building.

**Loops** (back edges): the point copy at `0x8177a188` (16 bytes a step), the sum of the points' inertia terms
`0x8177a200..a250` (four float4 a round, then singly: a sum of `count - 1` rows in order: the order of the sum is part of
the result), a per-point loop `0x8177a2e0..a304` and `0x8177a9f0..aa98` (the deferred-list zeroing, up to `0x20`
points), the modifier loop `0x8177ade0..ae28` and a last per-point loop `0x8177af40..af70`.

**Not yet read** (a native version needs them): `0x8177a260 .. 0x8177a9b8` (the per-point arithmetic itself: about 600
instructions), `0x8177ab70 .. 0x8177ac04` (the two-body branch and the call's set-up), `0x8177ae4c .. 0x8177af84` (the tail:
the clamp of the stored right-hand sides, the `0x100` flag on a huge value) and the helper `0x81707300`. Estimate for the
unit: 6 to 8 days with its check (a plan-then-apply form like U3's: the native side computes the 64 + 32 n bytes of the
record and the list entries it appends; the OS layer writes or compares them; declined whenever the modifier list matches).
The wrapper `0x8177b020` could be taken whole instead (153 instructions, one allocator call), which avoids reproducing its
size rule twice.

## 14. Havok Cloth (stream PHYS1)

**The scenes, corrected (stream PHYS2, 1 Dec).** A scene name is only an input script: run without a save it starts
from the slot's own save, the Kokiri Forest entrance. Every check and measure of sections 9.7, 14 and 15 before this
note that names castle-move, hyrule-walk or kokiri-idle without a save ran there (the game log's "map:" line says
KokiriForest_Child), the scripted moves walking Link into a wall: those runs are "Kokiri three times plus the Market",
valid as checks but less varied than their tables said, and their rows are labelled "(Kokiri entrance)". From here on
the four scenes are `castle-move:kakariko-village`, `kokiri-idle:kokiri-village`, `hyrule-walk:hyrule-field` and
`market-spin:market-mid`, each run's "map:" line confirmed (Kakariko, KokiriForest, HyruleField, Market); the units
native before the correction were checked again on them (14.9).

The pilot's sample of the Market (build rf1f, 20 s, all threads) puts cloth at 65 % of the physics time, so the cloth
leaves come before the contact solver: `0x81c7f880` 8.9 % of physics, `0x81c86720` 7.5 %, `0x81b5a3c0` 7.3 %,
`0x81b38800` 6.3 %, `0x81b8c000` 4.4 %, `0x81c7d2e0` 4.2 %, `0x81c7bd00` 2.7 %. Their arithmetic is plain binary32 with
Arm's reciprocal square-root estimate and step (`Guard::rsqrte`, `Guard::rsqrts` in `hl/math/Exact.h`): FRSQRTE of a
positive normal is read from the significand's top bits (a 1,024-entry table built at first use by the architecture's
search for the largest b with a b^2 < 2^28, and the exponent halved toward minus infinity), as the runtime's
`recomp_fp_estimate`; FRSQRTS is the fused 3 - a b halved, through the Guard's fused rule (exact but on a binary32
midpoint of an inexact binary64 sum).

### 14.1 Bend constraints `0x81c7f880` (unit `bend`)

A leaf of 167 instructions, called directly (`0x81c7ecc0`): one pass over a cloth's bend constraints, each moving four
particles in place, in order (the next constraint reads them moved). w0 = the count, x1 = the particles (float4), x2 =
16 bytes a particle (the float at +4 its weight), x3 = the constraints (32 bytes: six floats r0 .. r5, then the 16-bit
indices a, b, c, d), x4 = a threshold pair, x5 = the stiffness k; G +0x60 and +0x50 two pairs C and g50.

Per constraint, from the four particles (each operation separately rounded; vectors lane by lane):
`e1 = a - c`, `e2 = d - c`, `e3 = b - c`; two triangle normals as lane-rotated cross products, `n_l = e2_l e1_r(l) - e1_l
e2_r(l)` and `m_l = e3_l e2_r(l) - e2_l e3_r(l)` with r = (1, 2, 0); their square lengths `(n1² + n2²) + n0²` and `m0² + (m1²
+ m2²)` and inverse lengths (`r · step(L, r²)` with r = FRSQRTE(L), 0 when L is not above the largest subnormal); the
normals scaled and summed lane-rotated (`s_l = n_r(l) i1 + m_r(l) i2`), made unit by the same inverse length; the shared
edge's square length `e2z² + (e2x² + e2y²)`; per pair lane j: `q2_j = (len1 len2) (C_j / Le)` (0 when Le's exponent field
is 0), `t = q2_j r5`, the gain `sel_j = t² > thr_j ? g50_j : r4 k`; the bend vector `D = ((nh q2) r5) + (((a r0 + b r1) +
c r2) + d r3)` (q2 and the gains by pair lanes (0, 1, 0, 1)); then `a += ((r0 sel) w_a) D`, `b += D ((sel r1) w_b)`, `c
+= D ((sel r2) w_c)`, `d = D ((sel r3) w_d) + d`, each particle read again before its move (indices may repeat).

Native: `hl::math::bend_apply` (`hl/math/Cloth.h`), in place, with an undo log: when a value falls outside the Guard's
rules every particle written is put back and the pass is made again with the translation's exact operations
(`hl/math/Ops.h`, as `sil`'s stages; FRSQRTE and FRSQRTS through the runtime's `recomp_fp_estimate` and
`recomp_fpe_rsqrts32`). The game's cloths hold a quiet NaN (0x7fc00000) in some particles' fourth lane: the first check
build, Guard only, declined 10 to 20 % of the passes for it (`input-nan-inf`). Taking those passes on the exact path
(build `ph1e`) made bend native eight times dearer than its translation (section 15); since `ph1g` the fast path carries
NaN operands as Arm does (`FastNaN` in `hl/math/Ops.h`: an operation with a NaN operand gives the first signalling NaN
quieted, else the first quiet NaN, decided in code rather than left to x86's operand order), and the exact path is left
for the Guard's other refusals. Check (`HL_MATH_CHECK=1`, unit `bend`): the native pass runs,
its results for the touched particles are kept, the particles put back, the translation runs for real, and each touched
particle's 16 bytes are compared.


### 14.2 Link constraints `0x81c86720` (unit `link`)

401 instructions, reached through the constraint set's virtual "apply" only (answered: `HL_ANSWER`). s0 = the stiffness k
(nothing is done unless k is above zero, NaN included in "above"); x0 = the constraint set (+0x28 the constraints, 12
bytes each: the particles' 16-bit indices a, b, the rest length at +4, a weight at +8; +0x30 their count); x1 = the
simulation data (+0x20 the particles, +0x18 -> +0x40 the particles' data, the weight at +4 as for bend). Around the loop
the function takes the thread's Havok context (`tpidr +0x20`, made by `0x816e1700` on first use), times itself with its
phive timer (context +0x3e0: `0x800430a0` at entry, `0x800431c8` by a tail call at exit) and, with Havok's profiler on,
writes monitor records.

Per constraint, in order: `d = b - a` (four lanes), `L = (dx² + dy²) + dz²`, `i = r · step(L, r²)` with r = FRSQRTE(L) (0
when L is not above the largest subnormal), `len = L i`, `t = ((len - rest) w) k`, `n = (d i) t`, then `a += n w_a` and
`b = b - n w_b` (b read again after a's move).

Native: `hl::math::link_apply`, in place with the undo log and the exact fallback as bend; the OS layer (`run_link`)
runs the loop first and then the timer's two calls with the guest's arguments and return addresses (so the phive timer
measures an empty interval: it is profiling data, nothing the game's state depends on); declined before anything: no
Havok context on the thread yet, the profiler on, an FPCR with a bit other than FZ. Check: as bend (the touched
particles compared after the translation ran whole).

Results (main PC, build `ph1d`, `HL_MATH_CHECK=1 HL_MATH_UNITS=bend,link`, full 100 s runs, the last report of each run):

| scene | bend calls compared | link calls (compared) | mismatches |
|---|---:|---:|---:|
| castle-move (Kokiri entrance) | 58,397 | 128,923 (128,921) | 0 |
| kokiri-idle (Kokiri entrance) | 90,470 | 202,305 (202,303) | 0 |
| hyrule-walk (Kokiri entrance) | 125,057 | 268,795 (268,794) | 0 |
| Market (market-spin, save market-mid) | 157,322 | 346,031 (346,029) | 0 |

(The link calls not compared are those whose stiffness is not above zero: the function returns at once and the
translation is left to do so.) No call was declined, for its FPCR (FZ alone in every call) or anything else. An earlier
build (`ph1c`, the Guard alone) compared 87,598 / 89,228 / 109,478 / 158,132 bend calls in the four scenes with no
mismatch. Two castle-move runs of the `ph1d` check never reached play (one held at the title, one stopped by the
harness's watchdog with an empty log); the castle-move runs before and after them, checked and native, played normally;
it is noted here, not explained. Both units are validated: native by default.

Validation with every validated unit native (main PC, build `ph1d`, `HL_MATH_UNITS=u2,affine,u1,sphere,u3,sil,support,
relxf,bend,link`, tag `ph-v2`): the three scenes ran to the end (101 s), no crash, game speed ratio 60.1 / 60.0 / 59.8 in
their last seconds; in castle-move sil answered 12,426 calls natively (the x7 ones left), bend 92,895 and link 204,111
(all); the last shots look right (Link's cloth, the forest, the HUD; nothing black, missing or torn). The same with
`sil` alone among the new units (tag `ph-v1`, defaults of `ph1d`) in the three scenes and the Market: no crash, the
Market's last shot right.

### 14.3 Particle boxes `0x81b38800` (unit `clothbox`)

385 instructions, called directly. x0 = the cloth object: +0x18 the simulation data (+0x40 the particles' data, the
weight at +4; +0xe8 a 32-bit word a particle; +0x194 a default radius record), +0x20 the particles, +0x28 their count,
+0x30 their previous positions, +0x2d8 a radius record (zero: the default), the radius at the record's +0x14; the global
object's +0x250 is the starting bound. Around its loop the same Havok context, phive timer and monitor records as link.

Three boxes, each started at (bound, -bound) by lanes: A over every particle's position p; for a particle whose word is
not zero or whose weight is not zero, with q its previous position, the points `h = q + (p - q) 0.5` and `t = q + (p - q)
1.5` go into box B (`min(min(B, h), t)`, the same for the maximum) and, when the word's sign bit is set, into box C too; A
takes p after them. Then B and C are grown by the radius (maximum + r, minimum - r) and the six vectors are stored at +0x60
(A min), +0x70, +0x80 (B min), +0x90, +0xb0 (C min), +0xc0. FMIN / FMAX are Arm's (a quiet NaN lane stays NaN).

Native: `hl::math::cloth_box` with `FastNaN`, then the exact operations; nothing is written before the boxes are known, so
the OS layer (`run_clothbox`) calls the timer's entry, stores the boxes, calls the timer's exit, in the guest's order.
Check: the boxes computed natively, the translation run for real, the 96 bytes compared.

Results (main PC, build `ph1g`, `HL_MATH_CHECK=1 HL_MATH_UNITS=bend,link,clothbox`, full runs, the last report):

| scene | clothbox compared | bend compared | link calls (compared) | mismatches |
|---|---:|---:|---:|---:|
| castle-move (Kokiri entrance) | 121,250 | 72,329 | 159,621 (159,618) | 0 |
| kokiri-idle (Kokiri entrance) | 139,963 | 83,910 | 187,530 (187,527) | 0 |
| hyrule-walk (Kokiri entrance) | 217,850 | 130,609 | 280,609 (280,607) | 0 |
| Market | 350,144 | 187,188 | 411,182 (411,181) | 0 |

(bend and link checked again with the NaN-carrying fast path: no mismatch, no decline.) Validation with clothbox native beside every validated unit (build `ph1g`, tag `ph-v4`): the
three scenes ran to the end, no crash, game speed ratio 60.2 / 60.0 / 59.9 in their last seconds, every clothbox call
answered natively (189,472 / 136,207 / 216,231); the last shots look right. Native by default.

### 14.4 Collide and solve `0x81b5a3c0`: its structure (mode 0 native since PHYS3: 16.4)

4,803 instructions, one function: Havok Cloth's collision of a cloth's particles with its collidables
("_iterateCollidables" and its callers' strings), called directly and only by `0x81b57a80`. Arguments: w0 an index (the collidable set: a
176-byte record of the simulation's array at x2 +0x200), w1 / w3 / w4 flags (bit 0 of each chooses paths), x2 the cloth
simulation object, w5 a mode (compared with 2: the second family of loops), s0 a factor. What it is made of:

- **set-up** (0x81b5a3c0 .. 0x81b5adc0): `0x81b507e0` (a frame record from the set's +0x98), `0x81b37f00` (a key, looked
  up in the simulation's list at +0x1b8 / +0x1c0, then `0x816d8540`: a map's byte), the thread's Havok context (made by
  `0x816e1700` on first use), scratch arrays of two entries a particle (the count at the simulation's +0x48) from the
  context's stack allocator (`0x80ab8e00`, a heap's virtual allocation when it is full; freed by `0x816ae208` /
  `0x816ae060` at the end), and 21 indirect calls (BLR) in the image's instructions (the lifted text holds 25 indirect call sites; allocators and the collidables' own queries);
- **two families of per-shape loops**, about sixteen loops of 150 to 250 instructions each (0x81b5ade0 .. 0x81b5c944 and
  0x81b5cfec .. 0x81b5ed04: one template written out per collidable kind, by the mode and the flags): for each particle of
  an index list, for each collidable entry of its cell, for each segment or triangle of the entry, a push: edge vectors,
  cross products, square lengths, an inverse length by **FRSQRTE then two FRSQRTS steps** (108 estimate and step
  instructions in the function), a projection clamped by compares and selects, and the particle moved in place;
- **two calls of `0x81b8c000`** (17,427 instructions: the next unit) and two of `0x81b50724`, between the families.

What can be native end to end: the per-shape loops are leaves of plain binary32 arithmetic on the particles and the
collidables' arrays, the same operations the block kernels of `hl/math/Vec.h` cover (four-lane SSE, Arm's estimate and
step, FMIN / FMAX and compare-selects, NaN lanes carried). But they are not functions: a gate exists only at a function's
entry, so the loops can be native only inside a native driver of the whole of `0x81b5a3c0` that calls the rest as the
guest calls it (set-up, allocations, virtual calls, `0x81b8c000`, `0x81b50724`, frees), from a frame laid out as the
guest's, as `sil` does. A loop cannot be left to the translation inside a native call
(there is no entry into the middle of a lifted function), so the order of work is: (1) count, in the game, the calls by
mode and flags and the loops each takes, to pick the family that carries most of the time; (2) the native driver with
that family only, declining before anything is written every call whose mode or flags select another family; (3) the
check by replay as `sil` (the particles, the scratch arrays and everything the callees write, compared); (4) the other
families one at a time.

Step (1), measured (build `ph1j`, `HL_MATH_PROBE_CLOTH=1`: gates on `0x81b5a3c0` and `0x81b8c000` that only count): only
two combinations of mode and flags occur, every flag clear, mode 0 for 81 to 86 % of the calls and mode 1 for the rest
(Market 553,352 / 87,990; hyrule-walk 296,233 / 58,884; castle-move 280,224 / 65,079); the w5 == 2 family is never
taken. Calls a second: 21,400 in the Market (about 356 a 60 Hz step), 11,800 in hyrule-walk, 6,900 in castle-move;
`0x81b8c000` 13,000 / 8,300 / 4,700. The particle count the candidate scan runs up to: 41.6 a call in the Market (at
most 216), 36.5 and 33.8 in the two others. So the first native driver needs the mode 0 and mode 1 paths with every flag
clear, and is called a few hundred times a step on short particle lists: the per-call overhead of a driver (the guest
calls, the frame) matters as much as the loops. `0x81b8c000`, `0x81c7d2e0`, `0x81c7bd00` follow; the contact solver (section 10) after them.

Step (a), the loops each call runs (stream PHYS2, build `ph2f`, `HL_MATH_PROBE_CLOTH=1`, the four corrected scenes, full
runs). A new lift hook kind (`HL_PROBE_HOOK` in `nx2/hl_gates.py`: a call after the head of each listed loop label,
hash-checked as every lift hook) puts `hl_math_probe_hit` after the 40 loop heads of the function (the outermost
back-edge target of each run of loops in the image's instructions); the probe counts, per mode, the calls that entered
each head and its iterations. Every flag was clear in every call. The last report of each run:

| scene | calls (mode 0 / 1) | `0x81b8c000` calls | mode 0: heads entered | mode 1: heads entered (calls / iterations) |
|---|---:|---:|---|---|
| Kakariko | 530,525 / 151,404 | 412,366 | `a508` (all), `caa8`, `cc54` (412,367 each, once a call) | `a508`, `ac38` (all, once); `ace4` 6,316,839 it.; `b5c0` 151,404 / 6,316,812; `c380` 83,759 / 1,005,108; `c99c` 151,403 |
| Kokiri village | 523,449 / 162,561 | 425,487 | the same three (`caa8`, `cc54`: 425,490) | `ace4` 6,254,728; `b5c0` 162,561 / 6,254,728; `c380` 100,633 / 1,207,596 |
| Hyrule Field | 610,591 / 163,302 | 475,048 | the same (475,048) | `ace4` 6,257,392; `b5c0` 163,302 / 6,257,392; `c380` 100,438 / 1,205,256 |
| Market | 1,438,165 / 231,721 | 1,025,446 | the same (1,025,453) | `ace4` 8,382,656; `b5c0` 231,721 / 8,382,656; `c380` 88,231 / 1,058,772 |

(Heads by their address's low 16 bits, 0x81b5....) What it says:
- **Mode 0 (75 to 86 % of the calls) runs none of the per-shape families.** It runs the set-up, the candidate scan
  (`0x81b5a508`, entered once a call: its inner loops have their own heads inside the run) and, in about 70 % of its
  calls, the two short loops at `0x81b5caa8` and `0x81b5cc54` once each, around its call of `0x81b8c000` (every call of
  `0x81b8c000` in the game is from a mode 0 call: their counts match). A mode 0 driver is therefore the set-up, the scan,
  the allocations and frees, and `0x81b8c000` called as the guest calls it: no collision arithmetic at all.
- **Mode 1 runs one family of the first half and one of the second**: `0x81b5b5c0` (the fourth of the first twelve;
  one iteration a particle: 37 to 42 a call) in every mode 1 call, after `0x81b5ac38` / `0x81b5ace4` (one iteration a
  particle as well: a per-particle set-up), and `0x81b5c380` (the tenth; 12 iterations a call when entered) in 50 to
  62 % of them, then `0x81b5c99c` once. The other 22 family loops and the w5 == 2 family never ran.
So step (b) is: the driver with mode 0 whole (it has no family) and mode 1 with the families `b5c0` and `c380`, every
other path declined before the first write; the arithmetic to make native is in those two loops and `ace4`.

### 14.5 Bend link constraints `0x81c7d2e0` (unit `bendlink`, stream PHYS2)

About 220 instructions of loop and set-up (the rest is Havok's monitor records, taken only with its profiler on), reached
through the constraint set's virtual "apply" only (no direct call in the lifted code: `HL_ANSWER`). The phive timer's
name is "Bend Link Constraints". The same frame of work as link (14.2): s0 the stiffness k (nothing done unless above
zero, NaN counted as above), x0 the constraint set (+0x28 the constraints, +0x30 their count), x1 the simulation data
(+0x20 the particles, +0x18 -> +0x40 the particles' data, the weight at +4), the thread's Havok context and its phive
timer around the loop (entry from the function's frame, 0x60 below the caller's stack pointer, the exit by a tail call).

A constraint is 20 bytes: the particles' 16-bit indices a, b, the shortest length lo at +4 and the longest hi at +8, their
weights wlo at +12 and whi at +16. Per constraint, in order: `d = b - a` (four lanes), `L = (dx² + dy²) + dz²`, `i` the
inverse length as link's (FRSQRTE and one FRSQRTS step, 0 when L is not above the largest subnormal), `len = L i`; by
pair lane j (the globals' pair g50 at +0x50): `under_j = FMAX(g50_j, lo - len)`, `over_j = FMAX(g50_j, len - hi)`, `t_j =
((over_j whi) - (under_j wlo)) k`; `n = (d i) t` (t by pair lanes 0, 1, 0, 1); `a += n w_a`, then `b = b - n w_b` (b read
again after a's move).

Native: `hl::math::bendlink_apply` (`hl/math/Cloth.h`): link's blocks, undo log and exact fallback; the OS layer shares
link's driver (`run_linkset` in `engine/host/hl_math.c`: a table of what differs, the constraint's size, the timer's name,
the frame and the return address), with its declines (no Havok context yet, the profiler on, an FPCR with a bit but FZ)
and its check (the touched particles compared after the translation ran whole).

Results (main PC, build `ph2a`, `HL_MATH_CHECK=1 HL_MATH_UNITS=bendlink`, full runs, the last report of each run). From
this stream on the Kokiri scene runs with the village-centre save (`kokiri-idle:kokiri-village`): without it the scene
starts at the forest entrance and ends facing a wall, with few cloths on screen; the first Kokiri run below is that
older form, kept for the record, and the unit counts with the save:

| scene | bendlink calls (compared) | mismatches |
|---|---:|---:|
| castle-move (Kokiri entrance) | 152,100 (152,099) | 0 |
| kokiri-idle (forest entrance, not counted) | 129,828 (129,827) | 0 |
| kokiri-idle, save kokiri-village | 86,686 (86,685) | 0 |
| hyrule-walk (Kokiri entrance) | 214,835 (214,834) | 0 |
| Market (market-spin, save market-mid) | 353,835 (353,833) | 0 |

(The calls not compared are those whose stiffness is not above zero, left to the translation as link's.) No call was
declined. Cost (`HL_MATH_TIME=1`, the Market, one run a side, build `ph2a`): native 10,499 ticks a call (330,001 calls),
translated 18,216 (335,616 calls): **0.58**. Validation with bendlink native beside every validated unit (tag `p2an`, and
`p2av` for Kokiri with the save): the scenes ran to the end, no crash, game speed ratio 60.2 / 60.0 / 59.7 (castle-move and
hyrule-walk at the Kokiri entrance, the Market), 59.6 in Kokiri. Native by default.

### 14.6 Local range constraints `0x81c7bd00` (unit `range`, stream PHYS2)

253 instructions, a leaf (no call, no timer), called directly by `0x81c67fa0` (`HL_GATE`). The map's "eight loops" are
four (each loop has two heads in the lifted text): one per kind of constraint. x0 the constraint set (+0x6c its
stiffness; +0x28 the 16-byte constraints and +0x30 their count; +0x38 the 20-byte weighted ones and +0x40 their count:
the second array is walked only when the first count is 0), x1 the particles, x3 the anchors' object (+0x18 the
anchors, +0x24 a byte, the bytes an anchor takes; +0x90 .. +0xcf a transform's four columns M0 .. M3), x4 a pointer to
the caller's factor f, x5 a scale object or 0. The radius is scaled when x5 is not 0 and its three floats at +0x18,
+0x1c, +0x20 are not all 1.0 (by the first, s, taken as +0 when below zero).

`k = stiffness f`. Per constraint, in order (16 bytes: the particle's index i, the anchor's index j, the radius r at +4;
the weighted kind adds a weight at +16): the anchor A at `anchors + stride j`, `w = ((M3 + M0 A.x) + M1 A.y) + M2 A.z`
(four lanes), `d = bias + (p_i - w)` (bias: the globals' float4 at +0x270), `L = (dx² + dy²) + dz²`, `i` the inverse
length (FRSQRTE and one step, 0 when L is not above the largest subnormal), `len = L i`; `r' = s' r` when scaled;
`K = k` or, weighted, `k · weight`; by pair lane `t_j = FMIN((r' - len) K, g50_j)` (a pull, never a push); then `p_i =
p_i + (d i) t` (pair lanes 0, 1, 0, 1). The particle's fourth lane is carried (a NaN stays a NaN).

Native: `hl::math::range_apply` (`hl/math/Cloth.h`), the cloth's blocks, undo log and exact fallback; `run_range` in
`engine/host/hl_math.c`: declined before anything for an FPCR with a bit but FZ or a negative count; the check is
bend's (the touched particles compared after the translation ran whole).

Results (main PC, build `ph2c`, `HL_MATH_CHECK=1 HL_MATH_UNITS=range`, full runs, the last report; Kokiri with the
village-centre save):

| scene | range calls (compared) | mismatches |
|---|---:|---:|
| castle-move (Kokiri entrance) | 171,280 (171,279) | 0 |
| kokiri-idle, save kokiri-village | 156,421 (156,420) | 0 |
| hyrule-walk (Kokiri entrance) | 229,717 (229,716) | 0 |
| Market (market-spin, save market-mid) | 241,867 (241,864) | 0 |

(The calls not compared have no constraint in either array: the translation returns at once.) No call was declined.
Cost (`HL_MATH_TIME=1`, the Market, one run a side): native 8,112 ticks a call (257,536 calls), translated 19,678
(283,197 calls): **0.41**. Validation with range native beside every validated unit and bendlink (tag `p2cn`,
castle-move and hyrule-walk at the Kokiri entrance, Kokiri and the Market with their saves): no crash, game speed ratio 60.1 / 60.1 / 60.2 / 60.0. Native by default.

A note on the gate: the lifted text of `f_81c7bd00` in this build's lift hashes `f1d6033f419bd56d`, not what the frozen
copy `gamemap/gen-snapshot` gives (`5f3942528236acda`); the first build (`ph2b`) was left ungated by
`hl_gates.py` and the gate went in with the hash of the build's own lift (`ph2c`).

### 14.7 Stretch link constraints `0x81c88940` (unit `stretch`, stream PHYS2)

Link's frame of work again (14.2: the same arguments, stiffness test, Havok context, phive timer named "Stretch Link
Constraints", entry from the function's frame 0x60 below the caller's stack pointer with x29 0x40 below it, the exit by a
tail call), reached through a pointer only (`HL_ANSWER`). It does not read the particles' data (x1 +0x18).

A constraint is 12 bytes: the particles' 16-bit indices a, b, the rest length at +4, a weight w at +8. Per constraint, in
order: `d = b - a`, `L = (dx² + dy²) + dz²`, `i` the inverse length as link's, `len = L i`, `t = (w FMIN(rest - len, +0))
k`, then `b = b + (d i) t` (b as read at the constraint's start). Only b moves, toward a, and only while the link is
longer than its rest length (a constraint that never pushes).

Native: `hl::math::stretch_apply`, link's blocks, undo log and exact fallback; the OS layer is link's driver
(`run_linkset`, its table entry `stretch_kind`) with its declines and its check.

Results (main PC, build `ph2d`, `HL_MATH_CHECK=1 HL_MATH_UNITS=stretch`, the four corrected scenes, full runs, the last
report, each run's map confirmed):

| scene | stretch calls (compared) | mismatches |
|---|---:|---:|
| castle-move, save kakariko-village (KakarikoVillage) | 173,619 (173,618) | 0 |
| kokiri-idle, save kokiri-village (KokiriForest) | 150,819 (150,818) | 0 |
| hyrule-walk, save hyrule-field (HyruleField) | 160,321 (160,320) | 0 |
| Market (market-spin, save market-mid) | 338,208 (338,207) | 0 |

No call was declined. Cost (`HL_MATH_TIME=1`, the Market, one run a side): native 5,565 ticks a call, translated 9,104:
**0.61**. Validation with stretch native beside every validated unit, bendlink and range (tag `p2dn`, the four scenes):
no crash, game speed ratio 60.2 / 60.2 / 60.2 / 59.6. Native by default.

### 14.8 Mesh bone deform `0x81ce6500` (unit `bonedeform`, stream PHYS2)

About 230 instructions of loop and set-up (the rest Havok's monitor records), reached through a pointer only
(`HL_ANSWER`); the phive timer's name is "Mesh Bone Deform" (entry from the function's frame, 0x50 below the caller's
stack pointer with x29 0x40 below it; the exit by a tail call). Unlike the link family it tests Havok's profiler switch
first and has no stiffness. x0 the deformer (+0x50 its 32-bit entries, +0x58 their count, +0x60 a 64-byte record an
entry), x1 the mesh (+0x18 the particles, +0x30 the triangles' index bytes, +0x38 a word), x2 the output (+0x18 the
frames). When the mesh's word is 0 the function returns right after the timer's entry, without its exit (kept as is).

Per entry e, in order: the triangle's three 16-bit particle indices at the index bytes + (e >> 16), particles p0, p1, p2;
`c = ((p0 + p1) + p2) third` (the globals' float4 at +0x160), `a = p0 - c`, `b = p1 - c`, `n = a × b`, each cross product
as the guest takes it (`raw_l = x_l y_(l+1) - y_l x_(l+1)` by lane, lanes rotated so that lane l holds raw_(l+1), the
fourth lane 0); with a, b, n given a fourth lane 0 and c the globals' float at +0x60 ("one"): for a record column R,
`R(a, b, n, c) = c R.w + ((a R.x + b R.y) + n R.z)`; `U` from the record's column 0, `V` from column 2, `X = V × U`, `Y =
X × V` (its first products taken `V_(l+1) X_l`), the inverse lengths of V (`(x² + y²) + z²`), X and Y (`z² + (x² + y²)`) by
FRSQRTE and one step (0 when not above the largest subnormal); the frame stored at the output + (e & 0xffff): `Y iY`,
`X iX`, `V iV` each with fourth lane +0, then column 3 applied, fourth lane "one".

Native: `hl::math::bone_deform` (`hl/math/Cloth.h`): four-lane blocks (lanes 0 to 2 tested; the fourth lanes are
constants), frames written in order with an undo log, the exact pass when a block gives up; `run_bone` in
`engine/host/hl_math.c` calls the timer as the guest does; declined before anything: the profiler on, no Havok context
on the thread yet, an FPCR with a bit but FZ. The check computes the frames natively, puts the outputs back, runs the
translation for real and compares each frame's 64 bytes.

**Not reached in the four scenes.** Build `ph2e`, `HL_MATH_CHECK=1 HL_MATH_UNITS=bonedeform` (tag `p2ec`) and the cost
run with it native (`HL_MATH_TIME=1`, tag `p2en`), Kakariko, Kokiri village, Hyrule Field and the Market (maps
confirmed): **no call at all** (the unit's counters never appeared; every other unit's did). The image holds no literal
pointer to 0x81ce6500 (bend link's and stretch's sit in a table at 0x848f8538 and 0x848f8858), and an all-thread sample
of the Market on build rf1f shows no sample in it either; the 1.1 % quoted for it in the brief is not borne out by these
runs. So the unit is written and unit-tested (`math_test` `cloth_bone`: the frames against the same arithmetic written
out plainly, and a decline that puts the frames back) but **not checked in the game and off by default** (`validated =
0`; `HL_MATH_UNITS=bonedeform` switches it on). The next step for it is a scene that reaches it (a mesh-deformed cloth:
to find), then the check.

### 14.9 The native units checked again on the corrected scenes (stream PHYS2)

One check run of every native unit of this document's sections 9, 14 at once (build `ph2d`, `HL_MATH_CHECK=1
HL_MATH_UNITS=sil,bend,link,clothbox,bendlink,range,stretch`, tag `p2r`), on the four corrected scenes, full runs, each
run's map confirmed; calls (compared), the last report of each run:

| unit | Kakariko (castle-move) | Kokiri village (kokiri-idle) | Hyrule Field (hyrule-walk) | Market (market-spin) | mismatches |
|---|---:|---:|---:|---:|---:|
| sil | 4,504 (4,376) | 9,706 (9,554) | 13,365 (13,222) | 9,707 (8,331) | 0 |
| bend | 29,822 (29,822) | 58,824 (58,824) | 91,740 (91,740) | 129,859 (129,859) | 0 |
| link | 80,840 (80,840) | 132,360 (132,359) | 190,545 (190,545) | 282,612 (282,612) | 0 |
| clothbox | 63,344 (63,344) | 97,401 (97,401) | 144,605 (144,605) | 240,983 (240,983) | 0 |
| bendlink | 53,716 (53,716) | 87,470 (87,470) | 131,262 (131,262) | 238,712 (238,712) | 0 |
| range | 63,161 (63,160) | 97,022 (97,020) | 144,437 (144,436) | 234,283 (234,282) | 0 |
| stretch | 63,160 (63,160) | 97,016 (97,016) | 144,436 (144,436) | 240,592 (240,591) | 0 |

(sil's calls not compared are the stream-range calls, x7 not zero, left to the translation as in 9.6; the cloth units'
are calls with nothing to do.) No mismatch, no decline, no crash. u3 runs inside sil (native in both of sil's runs) and
was not listed separately.

## 15. What the native units save (measure, stream PHYS1)

Two measures of the Market (save market-mid, scene market-spin, main PC), each one run a side; no fps table.

**All-thread samples** (`samp.sh`: 20 s in play, every thread; read with `physroots.py` and a per-unit count of the
samples whose stack holds the unit's guest function or its native code). The two sides' captures differ in length (the
main thread's samples: 1,400 against 514), so compare shares, not counts:

| build, units | physics, share of the game threads' running samples | under `0x8182dc20` (sil) | under `0x81c7f880` (bend) | under `0x81c86720` (link; native: `run_link`) |
|---|---:|---:|---:|---:|
| `ph1e`, sil, bend, link translated (`HL_MATH_UNITS` without them; clothbox translated) | 17.6 % (1,353 of 7,698) | 19 (0.25 % of running) | 244 (3.2 %) | 120 (1.6 %) |
| `ph1e`, the three native (bend's NaN passes on the exact path) | 25.7 % (4,663 of 18,110) | 70 (0.39 %) | 1,982 (10.9 %) | 880 (4.9 %) |
| `ph1g`, the three and clothbox native (NaN carried on the fast path) | 14.1 % (2,733 of 19,377) | 74 (0.38 %) | 216 (1.1 %) | 136 (0.7 %) |

The first native build made the cloth dearer, not cheaper: under bend, 1,276 of its 1,980 samples were in the runtime's
soft-float multiply (`recomp_fpe_fma32`) and most of the rest in its other soft-float bodies: every pass of a cloth whose
particles hold a NaN lane went to the exact path, a soft-float call per operation, where the translation's own
fallback is per lane. Carrying NaN operands natively (`FastNaN`, 14.1) fixed it.

**Each call timed** (`HL_MATH_TIME=1`, build `ph1g`: every unit's gate up, a call timed from the gate's entry to its
return with the time stamp counter, native or translated; one run with the units native, one with them translated;
ticks of the main PC's counter, the run's whole length):

| unit | translated: ticks a call | native: ticks a call | native / translated |
|---|---:|---:|---:|
| bend `0x81c7f880` | 136,147 | 65,568 | 0.48 |
| link `0x81c86720` | 27,558 | 19,230 | 0.70 |
| clothbox `0x81b38800` | 24,431 | 7,710 | 0.32 |
| sil `0x8182dc20`, the solver task's calls | about 351,000 (all calls 326,306, of them the stream-range calls 195,635) | 335,678 | 0.96 |
| u3 `0x817d9d80` (inside sil, native in both runs) | | 3,256 | |

**sil is not cheaper than its translation** (4 % at most, inside the noise of one run a side). Why: two thirds of a sil
call is u3 alone, the same on both sides (native in both runs: about 70 bodies a call at 3,256 ticks: some
230,000 ticks), and more goes to the guest callees (the deactivation check `0x81830268`, 850 lifted lines a motion; the
cell lookup; the modifier). What is native in sil itself, the motions' arithmetic and the driver, is a part of the last third, and
there the native code gains little: the Guard tests every scalar operation with its own compare and branch and computes
the guest's four-lane vectors as three or four scalar operations, where the lifter's speculative blocks (`A64_BK`) run a
whole run of four-lane SSE operations and test them once; the driver also copies each motion and its inputs into the
step's structures twice. The cloth leaves gain because their loops are long and their translation goes per lane through
the exact helpers on the NaN lanes. Before more units are written the same way: native code is a gain where the loop is
long and the translation's blocks fail (NaN lanes, per-lane fallbacks) or calls stay native end to end; for short
arithmetic the Guard's per-operation tests have to become block tests (four lanes at once, one test at the end of a
run of operations, as `A64_BK`), and a unit like sil gains only once its callees (the deactivation check, the cell
lookup) are native too.

### 15.1 Block-tested kernels (`hl/math/Vec.h`)

Following that conclusion, the cloth units and sil's common motion now run in four-lane blocks: `hl::math::Block` holds
the lifter's own fast-path rules per operation (sums, products, quotients, square roots, FMIN / FMAX, compares, the
estimate and the step: with FPCR.FZ clear only a non-finite result, or a product or quotient neither above the smallest
normal nor an exact zero of a zero operand, gives up; with FZ set, also any subnormal operand and any sum neither above
the smallest normal nor zero), gathers the failing lanes into one mask and is tested once, at the end of a pass (the
cloths: every particle written is put back and the pass made again on the exact path) or of a motion (sil: nothing is
written before the test). A lane mask leaves out the lanes a guest operation computes and nothing reads. NaN lanes are
carried as Arm carries them when the kernel asks (the cloths). FRSQRTS is the hardware's fused 3 - a b, halved
(exact while the half is a normal). The scalar paths stay as the fallback (sil's clamps, modifier and bit-5 motions, and
any block that gives up).

sil's common motion (A +24 clear, B bit 5 clear: 53 to 90 % of the motions in the four scenes) is read and written in
place by `hl_math_motion_fast` (the motion and the velocity entries read where they lie, the stores made after the
block's test); the driver no longer copies the motion for it (the copy stays for the other motions, which go through
the two scalar stages).

Check (main PC, build `ph1h`, `HL_MATH_CHECK=1 HL_MATH_UNITS=sil,bend,link,clothbox`, full runs, the last reports):

| scene | sil calls compared (motions on the block path) | bend compared | link compared | clothbox compared | mismatches |
|---|---:|---:|---:|---:|---:|
| castle-move (Kokiri entrance) | 7,727 (50,087 of 66,609) | 52,028 | 114,868 | 87,377 | 0 |
| kokiri-idle (Kokiri entrance) | 14,084 (57,025 of 106,953) | 85,052 | 190,013 | 141,868 | 0 |
| hyrule-walk (Kokiri entrance) | 13,463 (148,765 of 205,351) | 128,106 | 275,283 | 213,743 | 0 |
| Market | 12,266 (617,871 of 682,967) | 178,001 | 391,071 | 333,172 | 0 |

Ticks a call (`HL_MATH_TIME=1`, build `ph1h`, the Market, one run a side), beside the scalar kernels' of `ph1g`:

| unit | translated | native, scalar Guard (`ph1g`) | native, blocks (`ph1h`) | ratio then | ratio now |
|---|---:|---:|---:|---:|---:|
| bend | 147,273 | 65,568 | 48,403 | 0.48 | 0.33 |
| link | 25,583 | 19,230 | 16,443 | 0.70 | 0.64 |
| clothbox | 24,863 | 7,710 | 3,927 | 0.32 | 0.16 |
| sil (solver-task calls) | about 356,000 | 335,678 | 294,199 | 0.96 | 0.83 |

(sil's translated figure: all calls 336,770 a call, of them the stream-range calls, left to the translation in both runs,
226,385.) sil's remaining cost is its callees (u3, native, 3,190 ticks a body; the deactivation check, the cell lookup and
the modifier, translated).

Validation of `ph1h` with its defaults (every validated unit native: u2, affine, u1, sphere, u3, sil, support, relxf,
bend, link, clothbox; tag `ph-v5`): the three scenes ran to the end, no crash, game speed ratio 60.0 / 60.5 / 60.0 in their
last seconds; the last shots look right.

## 16. The physics leaves again, seven units native (stream PHYS3)

### 16.1 The ranking

All-thread sample of the Market (build `ph2f`, the branch's tip a33917070 with its defaults: u2, affine, u1, sphere, u3,
sil, support, relxf, bend, link, clothbox, bendlink, range, stretch native; save market-mid, scene market-spin, map line
Market_Child; 20 s in play, 4,526 rounds of every thread; read with `physroots.py`). Physics is 15.1 % of the game threads'
running samples (3,011 of 19,917), none of it on the main thread: cloth (root `0x80166100`) 50.5 % of physics, the narrow
phase 22.2 %, cloth (`0x8016b320`) 9.1 %, the world step 8.1 %, the solver task 5.4 %, point queries 2.5 %, the Jacobian
build 2.1 %. The innermost guest function of each sample (its own code and the host code it calls: a native unit
counts under its guest function), share of physics:

| leaf | share | state |
|---|---:|---|
| `0x81b5a3c0` collide and solve (14.4) | 8.7 % | translated (this stream: 16.4) |
| `0x81b8c000` (called by mode 0 calls of `0x81b5a3c0`) | 8.1 % | translated |
| `0x81b56de0` (the cloth solve's per-cloth step: it calls the constraint sets) | 7.7 % | translated, not read |
| `0x81c7f880` bend | 7.0 % | native (6.2 % in its kernel) |
| `0x8003dac0` | 3.5 % | translated |
| `0x8173b340` EPA, `0x81730760` GSK (narrow phase) | 2.5 %, 2.5 % | translated |
| `0x81779980` contact set-up | 2.3 % | translated |
| `0x81b47080`, `0x81c7bd00` range, `0x804f5030` | 1.8 % each | range native |
| `0x817d9d80` u3, `0x81ce6500` (16.2), `0x81928de0` | 1.7 %, 1.6 %, 1.6 % | u3 native |
| `0x80168320`, `0x80162aa0`, `0x81b38800` clothbox, `0x81db9a40`, `0x85751760`, `0x8176c980`, `0x81746440` u1 | 1.2 to 1.3 % each | clothbox, u1 native |

The native kernels' own share (host leaves): bend 6.2 %, link 3.2 %, bendlink 2.4 %, the block estimate 2.2 %, range
1.5 %, u1's box 1.3 %, clothbox 1.1 %, stretch 0.8 %. The order of the next units is unchanged by it: `0x81b5a3c0` and
`0x81b8c000` lead, `0x81b56de0` is new in the list (not read yet).

### 16.2 What runs alone under the Havok task runner `0x8004fe90`

A job trace of the PC 3050 (another stream, 1 Dec) names `0x8004fe90` as the largest job that runs alone in the frame's
serial stretch (0.82 ms a frame in the Market). It is the generic Havok task runner: in the sample every Havok task runs
under it (narrow phase 32 %, a navigation-mesh task `0x820da77c` on its own thread 31 %, the solver task 10 %, ...). The
rounds of the sample in which exactly one executor thread (`BaseProcExecutor*`) runs under it and no other executor runs
(143 rounds, 3.2 %; the main thread waiting in 131 of them) say what the serial stretch holds:

- the solver task `0x819b8e20`, 63 %: sil (`0x8182f860` -> `0x8182dc20`, 37 %; inside it u3 `0x817d9d80` 23 % of the
  rounds, both native), the contact solver `0x8177b2a0` under the walker `0x819ba420` (20 %; 7,568 instructions, section
  10), `0x8182d2c0` (6 %, 1,020 instructions);
- the Jacobian build `0x819aeae8` (22 %: `0x819ae440` -> `0x8192f8a0` -> `0x81973300`, the last 3,341 lifted lines);
- the narrow phase's tail 3.5 %, the rest scattered.

(The navigation-mesh task runs alone on its own thread `NavMeshCAStepDepWorker` in another 320 rounds, beside idle
executors: not the physics' serial stretch.) No function of a few hundred instructions runs alone there: the stretch is
the solver task (whose motion integration is native already) and the Jacobian build, so 0x81b5a3c0 stays next.

### 16.3 A note on `0x81ce6500`

The sample holds 54 samples in `f_81ce6500`, every one called indirectly from `0x8016b620`, at offsets spread over the
lifted function: the function is reached in the Market, although the unit `bonedeform`'s answer counted no call in
PHYS2's runs (14.8). Either the indirect call does not pass through the answer, or the symbol covers a folded twin of
the function; to settle before that unit is checked.

### 16.4 Collide and solve `0x81b5a3c0`, its mode 0 calls (unit `collide`, stream PHYS3)

Mode 0 with every flag clear (14.4: 75 to 86 % of the calls) was read whole from the image's instructions. It runs no
arithmetic but compares. x0 the set's index i, x2 the cloth simulation S (+0x18 its data D, +0x20 the particles, 16 bytes
each; D +0x48 the particle count, +0xe8 a 32-bit word a particle, +0x40 the particles' data, 16 bytes each, +0xe0 a float),
s0 a factor. In order:

1. the set's 176-byte record R = (S +0x200) + 176 i; its candidate box by `0x81b507e0` (33 instructions: two corners of
   the record at R +0x20 under the transform at (R +0x98), FMIN / FMAX, grown by a radius; the box lands on the frame);
2. the set's key by `0x81b37f00(S, i)`; when the key is found in the list at S +0x1b8 (count S +0x1c0) at a position
   below 2^31, a byte from the map at S +0x1a8 (`0x816d8540`, a default of 0 passed); else the byte is 0;
3. the thread's Havok context (TPIDR +0x20) and its stack allocator (context +0x3d0 -> +0x10; when its +8 is not zero,
   the heap's function table at `*0x84ca78c0` instead); an index list of 2 bytes a particle from it (the fast path: the
   allocator's top +0x38 moved by the size rounded up to 64 while it stays within +0x40 and the size within +0x28;
   `0x80ab8e00` otherwise);
4. the scan: particle k (0 .. count - 1) is a candidate when lanes 0, 1, 2 of the particle are inside the box (Arm's
   FCMGE both ways on all four lanes: a NaN lane fails and raises IOC, a subnormal lane under FZ is compared as a signed
   zero and raises IDC; the game's particles hold a quiet NaN in their fourth lane, so most scans raise IOC) and its word
   holds the set's bit `1 << min(i, 30)`;
5. with no candidate the list is freed and the call ends; else two float arrays of 4 bytes a candidate (the same
   allocator), filled with the floats at +8 and +12 of each candidate's data, and `0x81b8c000(R, &list, &first array,
   &second array, S, byte, factor)`: each array passed as Havok's array record (pointer, count, capacity with bit 31 "not
   owned");
6. the frees, last array first: the allocator's top put back when the array is its top (`0x816ae060` when that empties
   the allocator's current block), `0x816ae208` otherwise; then, for an array whose capacity word lost bit 31 (grown by
   the callee), its virtual free (`0x84cf1458` for the float arrays, `*0x84cb8168` for the list).

Native: `run_collide` / `col_native` in `engine/host/hl_math.c`: the frame laid out as the guest's (0x370 bytes below the
caller's stack pointer, x29 0x60 below it; every slot the guest writes on this path written in its order), the callees
called as the guest calls them with its return addresses, the key search, the allocator's fast paths, the scan (four-lane
SSE compares, the flags raised as the translation raises them), the copies and the frees native. Declined before anything
(the translation runs): another caller than `0x81b57a80`, mode not 0 or a flag set (mode 1: the next step), an FPCR with
a bit but FZ, no Havok context on the thread yet or no stack allocator, a particle count outside 0 .. 65535.

Check (`HL_MATH_CHECK=1 HL_MATH_UNITS=collide`): the driver runs up to its call of `0x81b8c000` (only the allocator's fast
paths: a call that would leave them is counted "not compared" and left to the translation), captures what it would pass
(the registers, the factor, FPSR, the three records and the arrays they point to, the 0x300 bytes of its frame) instead of
calling, puts the allocator's top and the registers back; the translation runs for real, the gate of `0x81b8c000` capturing
the same at its call; both captures are compared (with no candidate: no call on either side, the frame and FPSR
compared). The frees after the call are not replayed (the allocator's top is put back by both sides; the validation runs
exercise them).

Results (build `ph3b`, the four scenes, full runs, maps confirmed, the last report of each run; the calls not compared
are the mode 1 calls, left to the translation):

| scene | calls | mode 0 calls compared | mismatches | FPSR differs |
|---|---:|---:|---:|---:|
| Kakariko (castle-move, save kakariko-village) | 500,206 | 391,838 | 0 | 0 |
| Kokiri village (kokiri-idle, save kokiri-village) | 203,017 | 154,569 | 0 | 0 |
| Hyrule Field (hyrule-walk, save hyrule-field) | 609,661 | 481,034 | 0 | 0 |
| Market (market-spin, save market-mid) | 938,501 | 809,673 | 0 | 0 |

No call was declined for its FPCR (FZ alone in every call) or anything else, none left the allocator's fast path.

Cost (`HL_MATH_TIME=1`, the Market, one run a side, build `ph3b`; the gate times each call whole and, separately, its
call of `0x81b8c000`, which the gate of `0x81b8c000` times and runs translated in both runs):

| mode 0 calls | calls | ticks a call | without `0x81b8c000` |
|---|---:|---:|---:|
| translated | 668,463 | 24,436 | 7,729 |
| native | 746,497 | 14,317 | 1,977 |

**0.26** for what is native (the call without `0x81b8c000`): some 5,750 ticks saved a mode 0 call, about 7,000 such calls
a second in the Market. (The mode 1 calls, translated in both runs: 20,679 and 19,994 ticks.)

Validation with collide native beside every validated unit (build `ph3b`, `HL_MATH_UNITS=u2,affine,u1,sphere,u3,sil,
support,relxf,bend,link,clothbox,bendlink,range,stretch,collide`, tag `p3v`, the four scenes, maps confirmed): no crash,
game speed ratio 60.4 / 60.2 / 60.0 / 60.2 (Kakariko, Kokiri village, Hyrule Field, the Market) in their last seconds;
collide answered 452,405 / 294,396 / 337,393 / 729,599 calls natively; the last shots (`RX_VK_SHOTS`, every 600
frames) look right (Link's cap and tunic, the Market's dresses and awnings, the HUD; nothing black, missing or torn).
**Native by default** (`validated = 1`).

Next for this function: mode 1 (14 to 25 % of the calls, and most of the function's own time: 20,000 ticks a call
against 7,700 for a mode 0 call without its callee). Read so far: after the scan (in mode 1 no box test: every particle
whose word holds the set's bit), the float arrays are filled as in mode 0 (the loop at `0x81b5ace4`, the arrays from the
allocator at `0x81b5aa8c` and `0x81b5ac38`), then two points made from the set's record (R +0x20 .. +0x5f) under the
transform at (R +0x98) are put on the frame and `0x81b50724` is called with them (and the transform's float at +0x50); the map's byte then chooses the family (`0x81b5ad84`: 2 ->
`0x81b5b044`, 1 -> `0x81b5b2e4`, 0 -> by the mode to `0x81b5b584`, the family `0x81b5b5c0` the probe saw in every mode 1
call; another byte -> `0x81b5c948`). To read: `0x81b50724`, the family `0x81b5b5c0` (one iteration a candidate), the
loop `0x81b5c380` and `0x81b5c99c`, then the same driver pattern with the arithmetic in four-lane blocks.

## 17. `subIntegrate` `0x8182d2c0`, the solver's non-last substeps (unit `subint`, stream PHYS4)

Read whole from the image's instructions (600, every path). The sibling of `subIntegrateLastStep` (section 9) for the
substeps before the last: it touches no motion, no body and no stream; it only moves the solver velocities.

### 17.1 Calls and arguments

Three callers (`0x8182f520`, the solver task's, return address `0x8182f5e0`; `0x8182b0a0`; `0x818fe120`). x0 the
simulation thread context T, x1 the solver step info I, w2 `first` = (I +0x40)[substep].lo + 1, w3 `count` =
(I +0x40)[substep].hi - 1, x5 a profiler holder P or 0 (x4 is not read). Nothing is returned.

### 17.2 Per slot, in the guest's order

For i = 0 .. count - 1, the two 32-byte entries A = (I +0x68)[first + i] and B = (I +0x80)[first + i] (V in floats +0,
+4, +8, W in +16, +20, +12, as 9.2; A's 64-bit word at +24, whose top half is the 16-bit word at +30; B's packed maxima
at +24 (maxW) and +26 (maxV), its word at +28: n in bits 0-4, bit 6, the motion id above bit 8). D = I +0x10 (pointer):
+0x20 a float, +0x90 a pair u, +0xb0 a float4 R, +0xc0 a float4 Q0. The constants are the module's own, at `0x83eb0a20`
(the pair g50) and `0x83eb0a30` (the pair C, 1.0 in the image).

1. `dV = A.V - B.V`, `dW = A.W - B.W` (lane by lane, lane 3 of the V vector is the float at +12, W's lane 3 repeats it).
2. Only when A +24 is not zero: `LW = |dW|²`, `LV = |dV|²` (`z² + (x² + y²)`); the n path exactly as 9.3 step 3 (the
   motion's half at +120 read through the motion pages at the context's `(T +8) +0x708` when B's bit 6 is set; the
   zeroing branch compares with this LV); then **W clamped first**: when not `maxW² >= LW` (NaN: clamped), `cW = 0` if a
   lane of dW (four lanes) is NaN, else `cW = (maxW / sqrt(LW)) · dW`; then **V** the same with maxV and LV on dV (as the
   n path left it). No record is written, and the factor is the maximum over the length (not 9.3's C over it).
3. `nW = B.W + cW · Q0`, `nV = B.V + cV · Q0` (with c = d when A +24 is zero), `sV = cV + nV`, `sW = cW + nW` (operands in
   that order).
4. Only when A +24 is not zero: R's vector is added to sW: R itself when B's bit 6 is clear; nothing when it is set and A's
   half at +30 is zero; otherwise `X = R · pk(M120)` and, unless the motion callbacks apply, `sW += X`. The callbacks
   apply when the list at `(T +0x40)` (+0xff0 mask, +0xff8 count, 16-byte entries from +0x1000: mask, object) has an entry
   whose mask meets the motion's +124 word | 2: then `X · (D +0x98 pair)` (four lanes) is put on the frame at sp +0x50,
   each such entry's `vtable[+0xa8](object, T, motion id, &X)` is called (the entries walked as a do-while on the count,
   which is read again after each), and `sW += (D +0x90 pair) · X` as they left it. In the four scenes the one target is
   `0x83a51c00`, which scales X by a float of its object (`(object +8) +0x60`) and does nothing else.
5. Stores: B +0 = (nV.x, nV.y, nV.z, nW.z), B +16 = (nW.x, nW.y); then A +0 = (sV.x, sV.y, sV.z, sW.z), A +16 = (sW.x,
   sW.y). Nothing else is written (the phive timer `0x800430a0` / `0x800431c8` at entry and exit when P is set, Havok's
   monitor records when its profiler is on).

### 17.3 Native (unit `subint`)

`run_subint` / `sub_native` in `engine/host/hl_math.c`, the slot's arithmetic in `hl/math/SubStep.h`: a slot whose A word
is clear goes through one four-lane block (`sub_step_fast`, tested once, written in place); the others through
`sub_step` (the Guard, else the translation's exact operations, so a call never gives up half-way) and, with callbacks,
`sub_step_after` once they have run. The driver calls the phive timer and the callbacks as the guest does, from a frame
laid out as the guest's (0x100 bytes below the caller's stack pointer, x29 0x60 below it, the guest's return addresses).
Declined (the translation runs), before anything is written: an FPCR with a bit but FZ, Havok's profiler on, a count above
65,536. No call was declined in the runs below.

### 17.4 The check, the cost

`HL_MATH_CHECK=1 HL_MATH_UNITS=subint`: the two arrays' entries of the range are copied, the native driver runs (timer
left out), its result kept, the entries put back, the translation runs for real, and both are compared byte for byte. In a
call with callbacks they run twice (native, then translated): harmless for the one target the scenes have (it only scales
the vector it is given). Build `ph4c`, full runs, maps confirmed, the last report of each run:

| scene | calls compared | of them with callbacks | slots | block path | Guard | exact path | n path (scaled / zeroed) | mismatches |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Kakariko (castle-move, kakariko-village) | 51,328 | 15,572 | 1,341,808 | 1,281,054 | 60,081 | 673 | 60,514 (89 / 151) | 0 |
| Kokiri village (kokiri-idle, kokiri-village) | 61,721 | 19,819 | 352,139 | 326,156 | 25,941 | 42 | 25,712 (102 / 169) | 0 |
| Hyrule Field (hyrule-walk, hyrule-field) | 23,769 | 7,949 | 939,722 | 912,079 | 27,456 | 187 | 27,412 (80 / 151) | 0 |
| Market (market-spin, market-mid) | 58,363 | 22,156 | 4,025,646 | 3,807,355 | 197,181 | 21,110 | 216,217 (1,839 / 235) | 0 |

Every slot with A's word set took B's bit 6 and the callbacks (no slot added R alone or R times the half); the clamps were
never taken (the maxima are large). Every call came from the solver task (`0x8182f520`), FPCR FZ alone.

Ticks a call (`HL_MATH_TIME=1`, the Market, build `ph4c`, one run a side, every other validated unit native in both):
translated 11,817 (48,362 calls), native 8,790 (50,530 calls): **0.74**. The rest is the phive timer's two guest calls and
the callbacks, the same on both sides. **Native by default** (`validated = 1`).

Time alone in the serial stretch (16.2's method: one all-thread sample of the Market a side, build `ph4c`, the rounds in
which one executor runs under the task runner `0x8004fe90` and no other worker runs): with subint translated 2 of 1,642
rounds hold `0x8182d2c0` (0.12 % of all rounds), with it native 5 of 3,489 (0.14 %): below what one sample resolves (the
stretch itself: 15.0 % and 14.3 % of the rounds; sil 1.64 % / 1.38 %, the contact solver 1.64 % / 0.75 %, the Jacobian
build 0.55 % / 1.00 %). The gain the frame sees is the call's 3,000 ticks, some 0.1 ms a second on the main PC.

## 18. The contact solver `0x8177b2a0`: what the game gives it (probe, stream PHYS4)

`HL_MATH_PROBE_SOLVER=1` (a measurement): an answer on `0x8177b2a0` walks the Jacobian stream before each call, as the
function does, and counts the records by their header; a lift hook (`HL_PROBE_HOOK` with a base of 64, so that it and the
cloth's share `hl_math_probe_hit`) counts the calls entering each of the function's 50 loop heads and their iterations.

**The walk, read from the code**: ranges from x4 (+0 the block, +8 the first record's offset from block +32, +12 the
record count, +16 the next range, +24 the stream id: the walk stops at a range of another id); a record's size is its byte
+3 times 16; a block's used bytes are its first 16 bits, its next block at +8 (taken when the next record would start at
or past the used bytes). The impulse pointer x5 moves by 4 bytes a point (byte +4 & 7).

**The record's first test, read from the code** (`0x8177b744`, P = x3): with P +16 bit 3 set, a record without flag bit 13
is skipped; with flag bit 10 set, P +16 bit 1 clear (or byte +6 & 0xe0 = 0x60) sends the record to `0x8177e0ec`; byte +5 bit
4 sends it to `0x8177ce38`; flag bit 7 to `0x8177d2c8`; the rest to the normal rows (`0x8177b790`).

Build `ph4c`, full runs of the four scenes (maps confirmed), the last report of each:

| | Kakariko | Kokiri village | Hyrule Field | Market |
|---|---:|---:|---:|---:|
| calls (a second) | 107,273 (2,680) | 74,195 (1,483) | 73,363 (1,833) | 113,877 (2,277) |
| calls with P +16 = 2 (bit 2) / = 3 (bits 1, 2) | 90,632 / 16,641 | 62,149 / 12,046 | 62,034 / 11,329 | 97,530 / 16,347 |
| records | 1,281,793 | 311,964 | 3,040,873 | 8,956,416 |
| form 0x100, one point, 128 bytes, flags bits 8 and 10 | 828,840 | 59,120 | 2,962,592 | 8,468,960 |
| form 0, flags bits 6 and 7 ("two bodies", second Jacobian type), 240 bytes and more | 442,650 | 251,851 (+993 friction 0x10) | 78,281 | 487,456 |
| form 0, other | 10,303 | 0 | 0 | 0 |
| form 0x200 | 0 | 0 | 0 | 0 |

No record has a friction kind but 993 in the Kokiri village (0x10); none has byte +6 = 0xe0; byte +5 is 0 or 2 (bit 1:
the material scaling: 144,450 / 61,339 / 48,772 / 308,074 records), 6 in 1,347 records of the Market; the deferred lists (byte
+2) are 1 or 6 on the bit 7 records.

Loops (calls entering / iterations, the Market): the record loop `0x8177b480` 84,777 / 6,067,126; the normal rows
`0x8177b790` 14,423 / 1,062,148 (the form 0x100 records of the calls with P bit 1 set); the bit 7 path `0x8177d484` 27,095
/ 482,305 and its deferred-list loops `0x8177d4a8` .. `0x8177d4b0`, `0x8177dcc8` 26,435 / 948,792; the bit 10 path
`0x8177e0e8` 41,518 / 1,544,453, then `0x8177e460` 15,499 / 1,181,317 and the "fire modifiers" loop `0x8177e6ac` 15,867 /
2,297,498 (vtable +0x78 of the list at `x23 +0xbc8`); `0x8177eedc` once per call with P bit 1 set.

What this says for the driver: three paths carry every record in every scene: (1) the form 0x100 records with flag bit 10
(one point each): in the P bit 1 clear calls (85 % of the calls) they go to `0x8177e0ec`, in the others to the normal rows;
(2) the bit 7 records (two bodies, form 0) through `0x8177d2c8` and `0x81785c00` (the second Jacobian type, the deferred
lists); (3) the per-call tail (`0x8177e460`, `0x8177e6ac`, `0x8177eedc`). The friction rows, the form 0x200 and the
byte +5 bit 4 path (`0x8177ce38`) carry nothing in these scenes and can be declined before the first write.

## 19. The contact solver `0x8177b2a0`: the calls that only walk the stream, and where its time is (unit `solver`, unit `solskip`, stream PHYS5)

### 19.1 What a "report only" record does

Read from the image's instructions (`0x8177b2a0 .. 0x8177b788`, `0x8177e0ec .. 0x8177e748`, the epilogue `0x8177ed44 ..`).
A record with flag bit 10, in a call whose parameters' flag bits 1 and 3 are clear, goes `0x8177b768` -> `0x8177e0ec` ->
`0x8177e718`: it advances the impulse pointer by `(byte +6 & 7) * 4` and the walk to the next record (size byte +3 times 16;
the next block through the block's +8 when the record would start at or past the block's used bytes; the range ends when
its remaining count is below 2) and does nothing else: no velocity entry, no record, no list, no floating-point operation.
(The path of section 18's "bit 10" with the parameters' bit 1 set and byte +6 `0x60` is another one: `0x8177e0f4`, the
contact-point output and the modifiers; byte +6 other than `0x60` goes to the normal rows.) When every record of a call is of
that kind, the call's frame is dead: the modifier lists' set-up `0x81775920` only fills it, `0x8017188c` is a bare return, the
three deferred lists stay empty (their counts and the "do not free" flag of their capacities), so nothing is freed. What the
call leaves is the impulse pointer stored through x5 (the function reads `*x5` at its start and stores the advanced value at
its end) and the last range's address in x0 (0, or the range whose stream id differs from the first range's).

### 19.2 Unit `solver`: the whole call, when it is all such records

`run_solver` in `engine/host/hl_math.c`, reached through the stream contact solver's vtable (HL_ANSWER, as `link`): walks
the ranges and records as the guest does and stores x22 / x0. Declined (the translation runs), before anything is written: the
parameters' bit 3 or bit 1 set, a record that is not flag-bit-10 (counted apart when it is a bit-7 record), a null block
link, a walk past 4 M steps. FPCR and FPSR are not read or written (no floating-point operation runs).

**Check** (`HL_MATH_CHECK=1 HL_MATH_UNITS=solver`): the record headers (64 bytes) and the four velocity entries every record
names (both arrays, both bodies, through x6 / x7 as the function builds its cache) are copied, the native answer is taken
back, the translation runs, and the stored pointer, x0, the callee-saved registers, sp, fp, lr, FPSR and every copied span
are compared. Build `ph5c`, the four scenes, maps confirmed (KakarikoVillage_Child, KokiriForest_Child, HyruleField_Child,
Market_Child), the last report of each run:

| scene | calls | compared (all-record-only) | declined: parameters' bit 1 / bit-7 record / other record | mismatches |
|---|---:|---:|---|---:|
| Kakariko (castle-move, kakariko-village) | 97,319 | 60,753 | 14,593 / 21,972 / 0 | 0 |
| Kokiri forest (kokiri-idle, kokiri-village) | 44,405 | 25,368 | 7,195 / 11,841 / 0 | 0 |
| Hyrule Field (hyrule-walk, hyrule-field) | 43,126 | 20,643 | 5,181 / 16,236 / 1,065 | 0 |
| Market (market-spin, market-mid) | 110,674 | 69,671 | 15,750 / 21,955 / 3,297 | 0 |

About 60 % of the calls are of that kind in every scene (the brief's "85 %" is the parameters' bit 1 clear: the calls with a
bit-7 record are in it).

**Cost** (`HL_MATH_TIME=1`, the Market, build `ph5c`, every other validated unit native, ticks a call): native 1,751 (52,529
calls), translated 4,158 (64,260 calls): **0.42**. But those calls are 8 % of the function's time.

### 19.3 Where the function's time is (Market, translated, `ph5c`, one run each)

Ticks by the class of call (the translation's, a call's whole time): record-only calls 4,158 a call, 267 M ticks in all;
calls with the parameters' bit 1 set 112,188 a call, 1,635 M; calls with a bit-7 record 62,609 a call, 1,189 M; the others 28,365
a call, 86 M. So **92 % of the function's time is in calls with the parameters' bit 1 set (46 %) or a bit-7 record (34 %)**.
Callees timed whole (gates on the callees, `HL_MATH_TIME`): `0x81785c60` (the deferred rows) 4,609 ticks a call, 203,000 calls,
936 M ticks = **29 % of the function**; `0x817893a0` 2 %; `0x81775920` (frame set-up) 2 %. The function's own code is the other
two thirds.

Ticks from each loop-head hit of the lift hook to the next hit (`HL_MATH_PROBE_SOLVER=1`, the Market, 3,582 M ticks in all, the
callees included): the record loop's head `0x8177b480` 1,053 M (29 %: the records, the report-only ones above all), the range
loop `0x8177b428` 390 M, the normal rows `0x8177b9d0` 344 M, the fire-modifiers loop `0x8177e6ac` 279 M, the bit-10 entry
`0x8177e0e8` 200 M, `0x8177e728` (the advance after a record) 163 M, `0x8177e460` (the float copy of a contact point) 160 M,
the bit-7 deferred loop `0x8177dcc8` 171 M. (A head's ticks include all the code up to the next hit, so these do not say what the report-only records alone cost: 19.4.)

### 19.4 Unit `solskip`: the same records inside the other calls

`sk_hook` (a hook of the probe's lift hook at the record loop's head `0x8177b480`, id 65): a run of report-only records is taken at
once (registers x21, x22, x24, x26, x27 and the two frame slots `[sp+0x7b0]`, `[sp+0x148]` as the guest leaves them),
stopping before any other record, before the last record of a range and before a null block link; only while the frame's
three deferred lists are empty. The check plans the run and lets the translation walk it, comparing registers, slots and the
whole 14,624-byte frame where it arrives.

**Check, build `ph5d`** (`HL_MATH_CHECK=1 HL_MATH_UNITS=solskip`, maps confirmed): runs compared, no mismatch and no run left
unresolved: Kakariko 42 runs (203 records; with the solver unit also on), Kokiri forest 336 (826), Hyrule Field 0 (its record-only
calls are all whole-call ones), Market 571,102 runs / 2,917,964 records (longest 28). **Cost: none measurable.** The Market with
solskip alone (1,971,510 hook hits, 4,064,606 records skipped, longest run 48): calls with a bit-7 record 68,024 ticks a call
against 62,609 without it, record-only 4,194 against 4,158: run-to-run noise (the same call class moved by 40 % between two
runs of the same build) is larger than the gain, which the record count bounds at about 3 % of the function (about 40 ticks
saved a record, runs of 5 on average, and the hook's own work on every one of the 2 M hits). The tick table of 19.3 attributed to
`0x8177b480` also the code of every record up to the next hook hit, not the report-only records alone: they are not half of the
function's own time. So solskip stays **off** (`validated = 0`); `solver` is **native by default** (exact, 0.42 of the translation's
ticks, but 8 % of the function's time).

### 19.5 What remains, in order of the time it holds

1. (Section 20 does the form 0x100 normal rows.) Calls with the parameters' bit 1 set (46 % of the function): the normal rows `0x8177b790 ..` (forms 0x100 / 0 / 0x200; the
   0x100 row loop is `0x8177bdb0 .. 0x8177bfdc`, read above), the contact-point output `0x8177e0f4 ..` for byte +6 `0x60`
   (copies the impulses into the contact point at `[record +0x20]`, then the "fire modifiers" loop `0x8177e6ac`: indirect calls
   through vtable +0x78 / +0x80 of the lists at `*(T +0x40) +0xbc8 / +0xcd8`, unread targets).
2. Calls with a bit-7 record (34 %): the inline rows `0x8177d2c8 .. 0x8177d6ac`, friction `0x8177d6ac ..`, the deferred-list appends
   (`0x8177d8d8 ..`, the array reserve `0x8178413c` through the heap at `*0x84cb8168`), and the deferred solve through
   `0x81785c00` -> `0x81785c60` (29 % of the whole function, 4,609 ticks a call, 7,059 lifted lines, 23 indirect calls, 90 double
   operations: a native driver can call it translated, as `sil` calls its callees, once the frame it reads is laid out as the
   guest's).
3. The Jacobian build (`0x819aeae8`) was not started.


## 20. The contact solver `0x8177b2a0`: the normal rows of the second form, native from a hook inside the translation (unit `rows`, stream PHYS6)

Section 19.5 put 46 % of the function in the calls with the parameters' bit 1 set, and the normal rows `0x8177b790 ..` are what
those calls spend their arithmetic on. Every normal-row record the four scenes give the function has the form `0x100` (flags
`0x500`: bit 10 set), one to a few points, one body moving, no friction kind and flag bit 1 clear; the Market's 8.5 M records
are of it. This section is that loop, native.

### 20.1 What the rows do (read from `0x8177b9d0 .. 0x8177bfdc`, `0x8177cb58`, `0x8177cbc8`)

At `0x8177b9d0` the two bodies' velocity entries are already in the frame's cache (frame offsets from the stack pointer: the
first body's linear velocity at `0x3860`, the second's at `0x3870`, their angular velocities (W's z repeated in the fourth lane)
at `0x3880` and `0x3890`, their inverse-mass lanes at `0x38e0` and `0x38f0`, the points' right-hand-side offsets (four floats,
taken in turn) at `0x3830`). The rows' set-up stores the normal's w twice (`0x37d8`), the pair
`v9 * (byte +7) * (normal's w)` (`0x37e0`, `v9` the guest's callee-saved pair), the sums `0x37e8` and `0x37ec` and the "clamped"
word `0x37f0` (all zero), byte +5 `& 0x40` (`0x37f4`) and the pair that limits the impulse (`0x37f8`: the one at frame `+0xe0`
when the record's flag bit 2 is clear, else the one at `+0xd0`). Then, for each point in order (Gauss-Seidel):

1. `s = n * (W0 - W1) + (V0 * J0 + V1 * J1)` in four lanes, `dot = (s.x + s.y) + s.z`, `vel = rhs + dot`, the target `J1.w`;
2. the point is **skipped** when `vel >= target` (a compare of the pair, masked with a constant in the module's data page and
   summed: non-zero) and the accumulated impulse already in the output is exactly zero;
3. else `raw = max(limit * acc, (target - vel) * J0.w)` (two lanes; `limit` the pair above), the "clamped" word is set to all ones
   when lane 0 is above the normal's w, and the applied impulse `dc` is the pair `v9 * ..` of the set-up where `raw` is above
   the normal's w, else `raw`; `acc += dc.x`, the sums `0x37e8 += raw.x` and `0x37ec += dc.x`, `0x3910 += dc` (a pair), the four
   cached vectors change by `J * (dc * inverse-mass lanes)` and by the normal times that product's fourth lane (V0 and W0 added,
   V1 and W1 subtracted as the guest does: `V0 = J0*m0 + V0`, `V1 = J1*m1 + V1`, `W0 += n*m0.w`, `W1 -= n*m1.w`).

After the last point the guest goes to `0x8177cb58` -> `0x8177cbc8` (the write-back of the velocities, then the contact-point
output and the tail, which stay translated).

### 20.2 The hook and the kernel

`nx2/hl_gates.py`: a probe label written `A>B` makes the lift call `hl_math_probe_jump(c, id)` after the head of label A and
`goto` label B when it returns non-zero (the old `A` form is unchanged). The contact solver's probe hook now lists
`8177b9d0>8177cbc8` (id 70); `hl_math_probe_hit` sends id 81 (`0x8177cbc8`) to the check. `rows_hook` (`engine/host/hl_math.c`)
takes the record when its flags `& 0x370` are `0x100` (no friction kind, no "two bodies" bit), flag bit 1 is clear, FPCR has
no bit but FZ, the frame is as expected (`x20 = sp + 0x3830`) and it has at most 32 points; it runs
`hl::math::contact_rows_100` (`hl/math/Solver.h`, four-lane `Block`s in the guest's order, the Guard's rules, nothing written
before every value passed), then sets the registers the guest holds at the label (`x0`, `x8` .. `x15`, `x23`, `x26`; the vector
registers and the flags are the loop's scratch, dead there: the code from `0x8177cbc8` loads what it reads) and takes the jump.
A record it declines runs translated, as before.

FPSR: the guest's rows also make, before the first point, an operation on two stale vectors of the second body's cache that
nobody reads (a difference and a product); on the stack's garbage it now and then sets the sticky underflow flag (UFC). The native
rows do not make it. FPSR is counted by the check (`flags-differ`), not a mismatch: the sticky flags IOC, DZC, OFC, IXC and IDC are
set in the translated code's FPSR from the first frames, and no guest code reads it.

### 20.3 The check, by replay

Build `ph6d`, `HL_MATH_CHECK=1 HL_MATH_UNITS=rows`, the four scenes, maps confirmed (KakarikoVillage_Child, KokiriForest_Child,
HyruleField_Child, Market_Child), the last report of each run (records compared: each is a record the native rows computed on
copies of the frame and the impulses, the translation then ran for real and the frame (0x3920 bytes), the impulses, x0 .. x30,
sp were compared where it reached `0x8177cbc8`):

| scene | records of the form | compared | declined by a value rule | mismatches | unresolved |
|---|---:|---:|---:|---:|---:|
| Kakariko (castle-move, kakariko-village) | 98,138 | 98,137 | 0 | 0 | 0 |
| Kokiri forest (kokiri-idle, kokiri-village) | 6,052 | 6,051 | 0 | 0 | 0 |
| Hyrule Field (hyrule-walk, hyrule-field) | 371,737 | 371,736 | 0 | 0 | 0 |
| Market (market-spin, market-mid) | 737,176 | 737,172 | 3 | 0 | 0 |

(The one record a run does not compare is the one the run ended in.) The first build (`ph6a`) found the one thing the kernel
had wrong: FPSR (20.2), one record in 122,000 in Kakariko. A second try that made the dead operations under the Guard
(`ph6b`) declined every record (the stale vectors are stack garbage: NaN and subnormal patterns), which is why FPSR is only
counted. The kernel is also tested without the game (`math_test` `contact_rows`: 3,000 random records against the same rows
written as plain scalar code, the skip, the clamp and the declines).

### 20.4 Cost

`HL_MATH_TIME=1`, the Market, build `ph6d`, every other validated unit native, the rows timed from the hook's entry to its
return (native) or from the hook to the label `0x8177cbc8` (the unit off: the translation, the label's hit included), ticks a
record, three runs a side (a run on this machine is noisy by about 40 %, and two of the native runs were slowed to 6 to 10
frames a second by another job on the machine: their ticks are the high ones):

| native (rows on) | 286 | 374 | 566 (loaded) | median **374** |
|---|---:|---:|---:|---|
| translated (unit off) | 1,069 | 852 | 1,050 | median **1,050** |

**Native 0.36 of the translation's ticks a record**, exact (20.3): the unit is **native by default** (`validated = 1`). The
whole-call classes of 19.3 move less than the noise: calls with the parameters' bit 1 set (the rows are a small share of what such a
call does; its tail, the contact-point output and the modifiers, is untouched) 109,063 / 139,148 ticks a call native against
200,689 / 172,054 translated in the two runs of each side that were not loaded. A first build (`ph6c`) counted every record with
atomic counters shared by the six threads and marked three stack spans as written: 437 ticks a record; the counters now run
only under `HL_MATH_LOG`, `HL_MATH_TIME` or the check, and the stack (not marked by the guest's own stores) is not marked.

### 20.5 What remains, in order of the time it holds

1. (Sections 21 to 24 do the rows of the bit 7 path, the search loop of the deferred rows, the impulse copy and a profile of what is left.) The deferred rows `0x81785c60` (29 % of the function; 3,535 instructions, `0x81785c60 .. 0x81789398`; 27 indirect calls). An
   all-thread sample of the Market (build `ph6a`, 20 s): of the 31 samples that have it on the stack 23 are its own code; the
   functions it calls are `0x81a012e0`, `0x81775a00`, `0x81855f40` (2 each), `0x81855ca0` and `0x80171a90` (1 each): its time is
   its own arithmetic, not its callbacks. It opens with a long set-up (a 0x5e0-byte frame, three tables read through
   `*0x84ca7000 + 0x8c8`, the body-pair cache `0x360` .. `0x410` of the object in x5), so the next step is a probe of its paths
   (a lift hook on its loop heads, as the contact solver's) before any driver.
2. The bit-7 inline rows `0x8177d4b0 .. 0x8177d6ac` (form 0x100), `0x8177dba0` / `0x8177dc80` (form 0, one body, two bodies),
   the same Gauss-Seidel loop with another Jacobian layout (one float4 a point and the target at +0x18): the hook form `A>B`
   serves (`8177d4b0>8177dd64` for form 0, after the deferred-list appends).
3. The per-record tail the rows leave: the contact-point output `0x8177e0f4` (the profiler call `0x8169d98c`, the float copy
   `0x8177e460`, the fire-modifiers loop `0x8177e6ac`, 2.3 M iterations in the Market).
4. The Jacobian build (`0x819aeae8`): not started.


## 21. The contact solver `0x8177b2a0`: the inline rows of the bit 7 path (unit `rows7`, stream PHYS7)

The records of the second Jacobian type (flag bit 7: 487 K of the Market's 8.9 M, 443 K of Kakariko's 1.3 M) take the inline rows
`0x8177d2c8 ..`: the guest copies the first body's entry (and, for flag bit 6, a second body's) into its frame, sets up the rows
and runs one of three loops. In the four scenes every such record is of the **first form** (flags `& 0x300` = 0, section 18's
"form 0"); the loop for the form `0x100` (`0x8177d568 .. 0x8177d6ac`, which also has the clamp and the sums of section 20) is
never entered, so it is not written (no scene could check it). This section is the other two loops.

### 21.1 What the loops do (read from `0x8177db2c .. 0x8177dd64`)

Frame places (from the stack pointer; the register x20 is `sp + 0x3830`): `0x3830` the four right-hand-side offsets (taken in
turn), `0x3860` the moving body's linear velocity V, `0x3880` its angular velocity W, `0x38e0` its inverse-mass lanes, for flag
bit 6 `0x38a0` a second body's angular velocity and `0x38c0` its linear velocity (both read only), `0x3910` the sum of the
impulses (a pair). The set-up stores zero at `0x37e8` / `0x37ec` / `0x37f0`, byte +5 `& 0x40` at `0x37f4` and the pair that
limits the impulse at `0x37f8` (the one at frame `+0xd0` when flag bit 2 is set, else `+0xe0`). Then, for each point in order
(Gauss-Seidel: each point changes V and W before the next reads them), with N the record's normal (at `+0x10`) and J the point's
first float4 (`+0x40 + 32 i`), its target the float at `+0x5c + 32 i`:

- one body (bit 6 clear): `vel = rhs + ((N W + V J).x + .y) + .z)` and the point's target is its own;
- two bodies (bit 6 set): `vel` the same with `N (W - WB) + (V - VB) J`; the target is `min(e, e f0)` with
  `e = (target - ((WB N + VB J).z + (.x + .y))) f1`, where `f0` and `f1` are the floats at `+0` and `+0xd0` of the object the guest
  holds in x0 (`[[sp + 0x118] + 0x10]`);
- the point is skipped when `vel >= target` (the compare masked and summed as in section 20.1) and the impulse already stored for
  it is exactly zero; else `dr = max(limit * acc, (target - vel) J.w)` (two lanes), `acc += dr.x`, the pair at `0x3910` gains
  `dr`, and `V += J (m0 * dr)`, `W += N (m0 * dr).w` with `dr` repeated in four lanes (no clamp, no sums).

At the loop's end the guest goes to `0x8177dd64` (the friction test, the write-back of the velocities, the contact-point output).

### 21.2 The hook, the kernel

`hl::math::contact_rows_f0` (`hl/math/Solver.h`, four-lane `Block`s in the guest's order as `contact_rows_100`). The contact solver's
lift hook has the label `8177db2c>8177dd64` (id 114; the label has no poll, so `nx2/hl_gates.py` now takes an anchor `L_x:;` where
`L_x:; A64_POLL(c);` is absent) and `8177dd64` (id 115, the arrival). `rows7_hook` (`engine/host/hl_math.c`) takes a record whose flags
`& 0x330` are clear (the friction kinds stay translated: the friction code after `0x8177dd64` reads the loop's vector registers), FPCR
with no bit but FZ and the frame as expected (`x20 = sp + 0x3830`), at most 32 points; it runs the kernel, sets x8 (the flags), x9
(byte +5), x10 (the point count) and, for a record with points, x11 (`record + 0x40 + 32 n`), x12 (the impulse pointer past the
last), x13 (zero) and x14 (the last compare's mask word), and takes the jump. The vector registers and the flags are the loop's
scratch (dead at the label for the records taken). Kernel test without the game: `math_test` `contact_rows_f0` (3,000 random records
against plain scalar code, both bodies, the skip, the declines).

### 21.3 The check, by replay

`HL_MATH_CHECK=1 HL_MATH_UNITS=rows7,tailcopy`, build `ph7c`, the four scenes, every "map:" line confirmed (KakarikoVillage_Child,
KokiriForest_Child, HyruleField_Child, Market_Child), the last report of each: records compared (the native plan against the
translation's frame of 0x3920 bytes, the impulses, x0 .. x30, sp at `0x8177dd64`):

| scene | hits | compared | declined by a value rule | mismatches | unresolved |
|---|---:|---:|---:|---:|---:|
| Kakariko (castle-move, kakariko-village) | 136,334 | 126,513 | 9,820 | 0 | 0 |
| Kokiri forest (kokiri-idle, kokiri-village) | 48,706 | 48,688 | 17 | 0 | 0 |
| Hyrule Field (hyrule-walk, hyrule-field) | 64,457 | 62,462 | 1,994 | 0 | 0 |
| Market (market-spin, market-mid) | 137,020 | 136,683 | 336 | 0 | 0 |

### 21.4 Cost

`HL_MATH_TIME=1`, the Market, ticks a record from the hook to its return (native) or to the label (translated), the other validated
units native: native 624 and 633 (a third run, 652 / 767, ran at 6.9 frames a second and is discarded), translated 800, 810, 835 (and
1,207 in a run at 51 frames a second, loaded): **about 0.78** of the translation (the six runs of build `ph7e`: native 628 .. 701 with `defscan` on, 534 .. 760 without it, translated rows the same 800 .. 835). The kernel is dearer per point than the one-body rows
of section 20 (two bodies: about thirty `Block` operations a point, each with its own checks); the native unit is **default** (exact and
cheaper), but the gain is small, and the next step for it is cheaper checks (21.6).

### 21.5 What is declined

A form `0x100` or `0x200` record (none occurs), a friction kind (993 records in the Kokiri village), flag bit 1 is not looked at (the
exit handles it), more than 32 points, FPCR bits other than FZ, a value outside the rules (NaN or subnormal lanes of the stale
vectors of an unused lane: the masks of the products feeding the dot product could use lanes 0 .. 2 instead of 0 .. 3).

### 21.6 What remains

Cheaper checks (a result test only: finite and zero or above the smallest normal, for a product a zero result only from a zero operand,
with the inputs tested once) would cut the dearest part of every `Block` operation; the same for `rows` (section 20). **Done in section 28** (rows, rows7,
defscan: 0.69 to 0.73 of their cost). The form `0x100`
loop of the bit 7 path has no scene.

## 22. The deferred rows `0x81785c60`: where its time is, and its search loop native (unit `defscan`, stream PHYS7)

### 22.1 The profile (Market, build `ph7d`, `HL_MATH_PROBE_SOLVER=1`, every other validated unit native, the translation of this function)

A lift hook (`HL_PROBE_HOOK(81785c60 ...)`, ids from 128) counts each loop head's entries and iterations and the ticks from a head's
hit to the next hit of any probed label (a contact solver label closes the interval), so a head's ticks are its own code plus
everything it calls up to the next hit. 1,211 M ticks in all (91,061 entries of the deferred list in the run):

| head | what it is (read from the image) | calls / iterations | M ticks | share |
|---|---|---:|---:|---:|
| `0x81786544` | the first pass over the 16-byte entries of the list (`x20`): each entry's transform (`0x81698d10`), a float test, the call `0x8177fe40` | 236,115 / 310,176 | 429 | 35 % |
| `0x81787ea0` | the search loop of an entry: a run of 12-byte points tested against a plane (22.2) | 91,059 / 2,609,356 | 169 | 14 % |
| `0x81787a90` | an entry's set-up: the body's matrix (`+0x410`), `0x81775a00`, the callee-saved doubles | 91,061 / 91,061 | 202 | 17 % |
| `0x817892b8` | an entry's exit (`0x816ae208`, `0x816ae060`, indirect calls through the heap's vtable) | 91,061 / 91,061 | 167 | 14 % |
| `0x81787bdc` | the thread-local allocator and the array reserve (`0x80ab8e00`) | 91,060 / 91,060 | 161 | 13 % |
| `0x81787d54` | the per-entry loop over `[x25 +0x17c0]` items (doubles) | 91,059 / 151,928 | 42 | 3 % |
| the rest | `0x81787ee4` / `0x81787f60` (after the search loop), the friction and fire loops that the scenes hardly enter | | 21 | 2 % |

So the function's time is **not** one arithmetic loop: 44 % is the per-entry set-up, allocator and exit blocks with their callees
(`0x81775a00`, `0x80ab8e00`, `0x816ae208`, `0x816ae060`) and 35 % the first pass with `0x8177fe40`. The only plain loop that carries
a share on its own is the search loop (14 %, the iterations' own code up to the next hit included).

### 22.2 The search loop (`0x81787ea0 .. 0x81787ee0`) and its native form (unit `defscan`)

Read from the image: for each entry of the list, the guest tests the entry's run of points (12 bytes each: three floats; `x10` the
pointer to the z of the current point, `x9` its index, `x8` the count, `w11` = 1) against a plane held in the vector registers
v0 (x, y, z), v1 (w) and v2 (threshold): `d = (v0.x x + v0.y y) + (v0.z z + w)`, and stops at the first point where `threshold > d`
(a compare that is false for a NaN). It writes nothing; it leaves x9 (the index), x10 (the pointer), w11 (1 while the index is
below the count, else 0), w12 (the last compare's mask word) and the flags. Of the 2.6 M iterations, about 29 an entry.

`hl::math::deferred_scan` (`hl/math/Solver.h`) runs it in blocks of four points (the Guard's rules per lane, the lanes past the last
point repeat it, only the points up to the first hit count for the rules), `dl_hook` (`engine/host/hl_math.c`) is its lift hook
`81787ea0>81787ee4` (id 136; the exit label is id 160): it reads v0, v1, v2 from the context, sets x9 .. x12 and takes the jump.
Declined, the translation runs the loop and the hook stays out of it until the exit: FPCR other than FZ, `w11` not 1, the index at
or past the count, a value outside the rules. Test without the game: `math_test` `deferred_scan` (3,000 random runs against a plain scan).

**Check by replay** (`HL_MATH_CHECK=1 HL_MATH_UNITS=rows7,tailcopy,defscan`, build `ph7e`, the four scenes, maps confirmed: x0 .. x30 at the exit
label against the plan, the last report of each):

| scene | loops compared | declined (value / state) | mismatches |
|---|---:|---:|---:|
| Kokiri forest | 151,918 | 0 / 0 | 0 |
| Kakariko | 300,203 | 0 / 0 | 0 |
| Hyrule Field | 39,999 | 0 / 0 | 0 |
| Market | 152,046 | 0 / 0 | 0 |

**Cost**: `HL_MATH_TIME=1`, the Market, build `ph7e`, ticks a loop run from the hook to its return (native) or to the exit label (the unit
off: the translation), three runs a side, every other validated unit native (the native side also had `tailscan` on, which does not touch
this loop): native **389, 420, 425** (110 K .. 144 K loop runs each), translated **2,409, 2,199, 2,092**: medians 420 against 2,199, **0.19**
of the translation's ticks, exact (the table above): **native by default** (`validated = 1`). The calls with a bit 7 record (section 19.3's
class) fell from 86 .. 99 K ticks a call (translated search loop) to 71 .. 78 K.

### 22.3 What remains of this function, in order

1. The first pass `0x81786544` (35 %): its callees `0x8177fe40` (11 arguments, called from `0x81786528`) and `0x81698d10`: a profile of
   them (a hook on their loop heads, and the ticks between) comes before any kernel.
2. The per-entry blocks `0x81787a90`, `0x81787bdc`, `0x817892b8` (44 %): mostly calls (`0x81775a00`, the thread-local array reserve,
   `0x816ae208`, `0x816ae060`, vtable calls): the callees' own time is the question, not these blocks' code.

## 23. The contact solver's per-record tail: the impulse copy (unit `tailcopy`) and the fire-modifier loops' look-ahead (unit `tailscan`, off) (stream PHYS7)

After a record's contact-point output (`0x8177e0f4 ..`: the profiler call `0x8169d98c`, the clamps and the stores to the contact point at
`[record +0x20]`) the guest copies the record's impulses (byte +4 floats, from x22) into the contact point (`+0x40`), then runs the
two "fire modifier" loops (`0x8177e4ec`: the list at `*(T +0x40) +0xcc8` with its vtable +0x80, `0x8177e6ac`: the list at `+0xbb8`
with its vtable +0x78), each walking 16-byte entries (a mask, an object) and calling the object only for an entry whose mask shares a
bit with the record's. The Market's 2.3 M iterations of the second loop are almost all entries whose mask does not match.

### 23.1 `tailcopy`

The copy is a four-wide move (4 points), an unrolled loop of eight and a loop of one (`0x8177e39c .. 0x8177e480`). Lift hook
`8177e39c>8177e480` (id 116, the arrival id 117): memcpy of `4 n` bytes (words move bit for bit), the registers the loops leave (x9 the
counter, x10 / x11 the pointers or, for a multiple of eight, the loop index and its negative, x12 / x13 the unrolled loop's pointers),
the jump. Declined: flag bit 0 of `w11` (the guest skips the copy), no points, source and destination overlapping. The check replays
(registers x0 .. x30 and the destination's bytes at the arrival label).

Check, build `ph7e`, the four scenes, maps confirmed, the last report of each: Kokiri forest 8,652 copies compared, Kakariko 57,916,
Hyrule Field 236,589, Market 825,297; **0 mismatches**. Cost (`HL_MATH_TIME=1`, the Market, build `ph7c`): native 37 .. 41 ticks a
copy, translated 52 .. 55: **0.72**, native by default (a copy of 5 floats is 15 ticks cheaper; 825 K copies are in the Market's run).

### 23.2 `tailscan` (off)

The look-ahead hook sits at the loop-back labels (`0x8177e6ac` id 106, `0x8177e4ec` id 103): it finds the next entry of the list whose
mask shares a bit with the record's (at `x24 + x28`) and sets x25 (the index) and x26 (the entry's slot) one entry before it, so
the guest's own increment and test land on it; with none left it leaves them where the guest's exit has them. The test reads memory
nothing writes between the hook and the guest's test, so there is no replay that sees more than the two end states: the unit is
exact by construction and has no check. Cost: **not measurable**. Market, build `ph7e`, three runs a side
with `tailscan` on or off (`defscan` on in both): the calls with the parameters' bit 1 set (the class that holds the loops) 118,330 and
124,301 ticks a call with it against 121,363 and 120,707 without; the whole function 31.7 K and 33.5 K against 32.8 K and 33.6 K (one more run
of each side was lost to another job on the machine). The loops' share is about 3 % of those calls (145 iterations of about 25 ticks), under the
noise; with no replay possible and no gain to show, the unit stays **off** (`validated = 0`): it is a switch for the next session to judge
(`HL_MATH_UNITS=tailscan`), and a note for the owner's rule on invisible gains: it is exact by construction, so turning it on costs nothing but
the lack of a check.

## 24. The Jacobian build `0x819aeae8` .. `0x81973300`: a first profile (stream PHYS7, measurement only)

`HL_MATH_PROBE_SOLVER=1` also profiles the four functions of the build (lift hooks, ids from 192; the labels are the back-edge targets
of each function's image that exist in the lifted text: 1 in `0x819aeae8`, 7 in `0x819ae440`, 41 in `0x8192f8a0`, 34 in `0x81973300`).
Market, build `ph7e`, one run, 20 s; a head's ticks run from its hit to the next hit of any probed label, **so the last head of a
chain absorbs everything up to the next frame's first hit**: `0x819ae4c0`'s 344 G ticks are that, not its loop. Calls entering / M ticks:

- `0x81973300` (1,818 calls, 1,229 M ticks in all): the loop at **`0x819745d0`** 1,786 calls / 34,211 iterations / **881 M** (72 %): per
  iteration (a constraint group) about 25,800 ticks. The loop's body is the group's set-up: `0x81775a00` (the solver frame), the
  fire-modifier calls through a vtable (+0x38), `0x817738e0`, the Jacobian write: callee time. Next: `0x81973a70` 121 M, `0x8197432c` 72 M,
  `0x81973ae4` 57 M, `0x81974248` 33 M; the other 29 heads are each under 13 M.
- `0x8192f8a0` (719 M in the run's share): **`0x81930150`** 514 M over 23,475 iterations (about 21,900 ticks each), `0x8192fef8` 48 M,
  `0x81930b24` 41 M, `0x8192fe80` 21 M, the rest small.
- `0x819ae440`, `0x819aeae8`: one loop each in the profile, no share that this measurement can tell from the chain's tail.

The three loops (`0x819745d0`, `0x81930150`, and the first pass of the deferred rows `0x81786544`, section 22.1) cost thousands of ticks an
iteration: they are calls, so the profile's next step is the callees (`0x81775a00`, `0x817738e0`, `0x81779980` and what `0x81930150`
calls), not a kernel on these loops. No kernel was written for this chain this session.

The probe's hook lines for the four functions are in `engine/host/hl_math.c` next to the contact solver's (remove them from a build whose
frame time matters: every label is a call).

## 25. State at the end of stream PHYS7, and the next step

Native by default and checked by replay with zero mismatches on the four scenes: `rows7` (21), `tailcopy` (23.1), `defscan` (22.2), on top
of the earlier units. Off: `tailscan` (23.2: exact by construction, no replay, no measurable gain). Not written: the form `0x100` loop of the
bit 7 path (`0x8177d568 .. 0x8177d6ac`: no scene enters it), the friction rows (993 records in the four scenes). Measured, not touched:
the Jacobian build (24).

The numbers that decide what is next (Market, one executor's share; the contact solver's calls cost 31 .. 34 K ticks on average, the calls
with the parameters' bit 1 set 120 K): the deferred rows' first pass `0x81786544` and its per-entry set-up are 35 % and 44 % of that function
and are **callee time**; the Jacobian build's loops `0x819745d0` (81973300) and `0x81930150` (8192f8a0) cost 20 .. 26 K ticks an iteration,
again callees.

**Next step**: a profile one level down. Put probe labels on the callees `0x81775a00` (the solver frame set-up: called from `0x81787b30`,
`0x81786e40`, `0x81787f30`, `0x817880c8`... and from `0x819746a0` in the Jacobian build), `0x8177fe40`, `0x81698d10`, `0x817738e0` and
`0x81779980` (section 13), with the loop heads' own `HL_PROBE_HOOK` lines (ids above 400), read their hashes from a build's own lift,
and let `HL_MATH_PROBE_SOLVER=1` print them as it does the heads of section 22 and 24. Then write kernels (hook and jump, as `rows`) for
the plain loops that carry the time there. Cheaper `Block` checks (21.6) would cut `rows` and `rows7` by another large share and are a
self-contained task.

Final check of the whole default set at once (build `ph7f`, `HL_MATH_CHECK=1`, every validated unit replayed, the four scenes, maps confirmed:
KokiriForest_Child, KakarikoVillage_Child, HyruleField_Child, Market_Child): zero mismatches in every unit; compared (Kokiri / Kakariko /
Hyrule / Market): `rows7` 47,909 / 180,618 / 53,212 / 236,177, `defscan` 89,590 / 267,401 / 30,322 / 151,602, `tailcopy` 12,530 / 132,210 /
427,842 / 666,329, `rows` 5,940 / 91,913 / 377,682 / 593,697. Runs with no switch (the defaults) on the four scenes: no crash, 129 / 70 / 108
frames a second in Kokiri / Kakariko / Market under the scripted run.

## 26. The number the frame sees: one executor alone under the Havok task runner, translated against the defaults (stream PHYS8)

Two all-thread samples of the Market on build `ph7f` (the tip 943220dfe: fifteen units native by default), save `market-mid`, scene
`market-spin`, map line `Market_Child` in both, 20 s in play, read with `p3/alone.py` (the method of 16.2) and `physroots.py`:
`p8s0` with `HL_MATH=0` (every unit translated) and `p8s1` with the defaults. The PC was in use by its owner during the runs and its frame
rate wandered between 9 and 88 frames a second inside one run in both arms (two earlier attempts of the defaults, 9 to 10 frames a second
over the whole run, held half the physics samples of this one and were thrown away: a slow stretch is not a measure), so the figures are
shares of the sample, not frames; a window holds 3,727 rounds of every thread (translated) and 3,623 (defaults), about 5.4 ms a round.

| | translated (`HL_MATH=0`) | defaults |
|---|---:|---:|
| running samples of the game threads | 14,555 | 13,831 |
| under a physics root | 2,171 = 14.9 % | 1,009 = 7.3 % |
| cloth (`0x80166100`) | 1,122 | 436 |
| cloth (`0x8016b320`) | 243 | 98 |
| narrow phase | 401 | 237 |
| solver task | 152 | 82 |
| world step | 138 | 92 |
| Jacobian build | 53 | 32 |
| point queries | 62 | 32 |
| rounds with exactly one executor under `0x8004fe90`, no other worker running | 467 = 12.5 % | 390 = 10.8 % |
| of them the navigation-mesh task `0x820da77c` (not physics) | 357 | 302 |
| of them the solver task `0x819b8e20` | 52 | 52 |
| of them the Jacobian build `0x819aeae8` | 29 | 20 |
| of them the narrow phase's tail | 4 | 1 |

What it says. The units that are native since PHYS1 take **physics' share of the game threads' running time from 14.9 % to 7.3 %** (cloth
2.6 times fewer samples, the narrow phase 1.7 times, the solver task 1.9 times, the Jacobian build 1.7 times). The time one executor runs
alone under the task runner **in the frame's serial stretch (the solver task and the Jacobian build, the navigation-mesh task left
aside) went from about 85 rounds to about 73 of the 3,700 (2.3 % to 2.0 %, 460 ms to 400 ms over the 20 s window)**: the solver task's
share of it did not move (52 rounds in both: a difference of 7 rounds is about one standard deviation of a count of this size), the
Jacobian build's went from 29 to 20 with no unit of the build native. The solver task's alone time is carried by the same guest
functions in both arms (the innermost lifted function of those rounds: the contact solver `0x8177b2a0` 13 / 11 rounds, `0x817d9d80` 12 / 17,
`0x8182dc20` 7 / 4, the deferred rows `0x81785c60` 3 / 5, `0x8176a780` 8 / 5; a native unit counts under its guest function): what is left of
the stretch is the contact solver's own body, the deferred rows and the Jacobian build's callees (27), not the integration that is native.
The PC 3050's frame rate and job trace of the same two arms are the pilot's.

## 27. One level down in the contact solver and the Jacobian build: a probe and the samples (stream PHYS8)

Build `ph8b` (the tip's units, `HL_MATH_PROBE_SOLVER=1`, the defaults native): `HL_PROBE_HOOK` lines (ids from 400, one block of 64 to a
function, hashes of this build's own lift) on fourteen more functions: the loop heads (every back-edge target of the lifted text, and its
first label) of `0x81775a00`, `0x817738e0`, `0x81779980`, `0x8176a780`, `0x8177fe40`, `0x81a012e0`, `0x81931760`, `0x81931300`, `0x81855ca0`,
`0x81775280`, `0x81782ca8`, `0x817893a0`, `0x81785360`, `0x8177f720`. Market, executor 0, one run, the loops' calls entering / iterations:

| function | calls | its loops (head: iterations) |
|---|---:|---|
| `0x81779980` contact set-up | 6,606 | the modifier loop `0x8177ade0` 5,682,971 (860 a call); the point copies `0x8177a188` 902,593 (137 a call); `0x8177a9dc .. 0x8177a9f4` about 810,000 each |
| `0x817738e0` | 2,272 | `0x81773d74` 33,561 (15 a call), `0x81773e40` 74,391 |
| `0x8176a780` | 2,272 | 36 heads; `0x8176b484`, `0x8176b540`, `0x8176b620` 97,324 each (43 a call), `0x8176b900` 366,274 (161 a call), `0x8176c448` 38,414 |
| `0x8192f8a0` | 2,296 | `0x81930150` 30,246 (13 a call), `0x81930608`, `0x81930620` 66,077 |
| `0x81973300` | 2,296 | `0x819745d0` 43,137 (19 a call), `0x81973ae4` 66,077, `0x8197432c` 51,255 |
| `0x81a012e0` (a compressed shape's decode) | 91,666 | `0x81a013a0` 777,166 (8.5 a call) |
| `0x81855ca0` | 6,407 | `0x81855d30` 500,863 (78 a call), `0x81855ddc` 227,181 |
| `0x81782ca8` | 6,599 | `0x81782d34`, `0x8178307c` 811,846 (123 a call) |
| `0x81775a00` (the solver frame set-up) | | **no hit in any of its five labels**: its time is straight-line code |

Two things the numbers say and one they cannot. (1) A hit costs a call into the probe, a time-stamp read and three interlocked updates: about
250 ticks an iteration of the modifier loop, whose translated body is about ten (its entries are tested against a mask, 860 of them a call,
and a callback runs for the few that match). The loop's real share is then 5.7 M iterations of some 10 ticks, about 57 M ticks of the
executor's 3 x 10^11 in a 100 s run: 0.02 %. The probe measures itself where the loop is short. (2) The last head of a chain absorbs
everything up to the next hit anywhere (`0x81a012e0`'s 1,289 G ticks, `0x81782ca8`'s 546 G, `0x81855ca0`'s 18 G are chains' tails, not their
loops). (3) What the probe cannot say is the time of a callee that has no label of its own that the loop reaches (`0x8177795c`, `0x81777bb0`,
`0x8178e908` under `0x817738e0`'s loop `0x81773d74`, 366 M of that function's 558 M ticks): they are straight-line, long, floating point.

The samples say it at the right scale. All three Market samples of this session pooled (builds `ph7f`, 92 samples under the Jacobian build, 159
under the contact solver, 61 under the deferred rows): the Jacobian build's innermost guest function is `0x8176a780` 24 %, `0x81779980` 14 %,
`0x80244b20` 10 % (a shape registry lookup under `0x8023fd40`), `0x81973300` 8 %, `0x817738e0` 5 %, the rest under 5 % each. The contact
solver: its own body 49 %, the deferred rows `0x81785c60` 28 % (own) of 38 % (with callees), `0x81775a00` 7.5 %, `0x81a012e0` 4.4 %,
`0x817893a0` 3.8 %. The whole solver root is 0.6 % of the game threads' running samples and the Jacobian build 0.2 % (the defaults, section
26): the most any one leaf can give is a few hundredths of a percent of the executors' time. **No plain loop carries enough to write a hook-and-
jump kernel for it**: the modifier loop of `0x81779980` (a scan of 16-byte entries for a mask hit, in the shape of `defscan`) would save an
estimated 13,000 ticks a call of about 80,000, 0.02 % of an executor, and was not written; the other loops are floating-point bodies of
hundreds of instructions (`0x8176a780` is 4,834 lifted lines, 416 floating-point operations: a unit of days with its check) or callee time.
The probe's hook lines stay in `engine/host/hl_math.c` next to the others (remove them from a build whose frame time matters).

## 28. Cheaper block checks: the clean operations (stream PHYS8; units `rows`, `rows7`, `defscan` re-checked)

Section 21.6 asked for result-only tests and the inputs tested once. `hl::math::Block` (`hl/math/Vec.h`) now has them: `Block::chk(x, lanes)`
tests a value that comes in (finite, and under FZ not subnormal: one `nonfin`, one `subn`), and the **clean operations** `addc`, `subc`, `mulc`
(`sumc` is their test), `minc`, `maxc` take operands that are clean on the lanes tested, either by `chk` or because they are the results of a
clean operation on those lanes, and test only the result. For clean operands each gives up on exactly the lanes its plain twin does: the NaN test
goes (a clean operand is not a NaN, and without `carry_nan` a NaN result was given up anyway), so does the operand's subnormal test, and a
product's test is "above the smallest normal, or an operand is an exact zero" (a clean operand is finite, so a zero operand gives an exact
zero). FMIN and FMAX of clean operands have nothing left to test. The plain operations stay for the cloth kernels, which carry NaN lanes.

`contact_rows_100` (the unit `rows`' form `0x100`, also `rows7`'s kernel) and `contact_rows_f0` are rewritten on them (the lane of every
operand argued in the source's comments: every vector read is `chk`ed on the lanes used, at the point the plain kernel first tested it, the
ones used only once a point is touched at the first touch, so the cases the kernels decline are the same). `deferred_scan` (`defscan`) tests its
five constants once before the loop and each block's three loads once. The two compares that flush a subnormal under FZ (the compare of an
impulse with zero, of a target with the velocity) keep their operand test; the velocity and the limit, results of clean operations, lose it.

**Checks.** `native/tests/math_test.cpp`: the old kernels are kept in the test (namespace `refold`) and 60,000 rows records and 40,000 scans
with a quarter to three quarters of their values NaN, infinite, subnormal, the smallest normal, the largest finite value, plus and minus zero,
in both FZ modes, are given to both: **the new kernel takes exactly the cases the old one takes (18,713 of 60,000 rows records, 32,997 of
40,000 scans), with bit-identical results**, and writes nothing when it gives up (`clean_ops_match_plain_ones`). In the game (build `ph8a`,
`HL_MATH_CHECK=1`, every unit replayed, the four scenes, maps KokiriForest_Child, KakarikoVillage_Child, HyruleField_Child, Market_Child
confirmed, no crash): zero mismatches. Compared, all executor threads summed (Kokiri / Kakariko / Hyrule / Market): `rows7` 159,166 / 458,706 /
135,190 / 599,871; `rows` 11,205 / 174,768 / 779,130 / 1,082,782; `defscan` 806,581 / 1,252,440 / 132,316 / 432,692; `tailcopy` 38,241 /
549,032 / 1,423,370 / 1,576,854 (declined by a value: `rows7` 316 / 607 / 3,238 / 1,143, `rows` 0 / 32 / 0 / 0).

**Cost** (`HL_MATH_TIME=1`, Market, medians of the runs, ticks of the main PC's counter; ph7f two runs, ph8b three: one of the ph7f runs wrote
no timing lines):

| unit | before (`ph7f`) | now (`ph8b`) | now / before |
|---|---:|---:|---:|
| `rows` (a call) | 294 | 214 | 0.73 |
| `rows7` | 574 | 395 | 0.69 |
| `defscan` | 351 | 248 | 0.71 |
| `tailcopy` | 36 | 37 | 1.0 (no block operation) |

(The translation's costs, from the same lines in earlier sessions: `rows` 682, `rows7` 815, `defscan` 2,130: they are now 0.31, 0.48 and 0.12 of
it.) Native by default as before. The cloth kernels (`Cloth.cpp`, `MotionStep.cpp`, `SubStep.cpp`) still use the plain operations: their lanes
carry NaNs by design (cloth) or were not argued yet (motions); the same conversion is a self-contained task for each.

## 29. The mesh bone deform `0x81ce6500`: the answer is never asked (stream PHYS8, open question of 14.8 and 16.3)

Section 16.3 and the sample of this session (`p8s0`, `p8s1`): 34 samples in `f_81ce6500`, all with the stack `f_80168320` or `f_8016b320` or
`f_8016b150` -> `f_8016b620` -> `a64_icall_site` -> `f_81ce6500`: the function runs in the Market, beyond doubt, at offsets spread over its
20 KB of host code (0.2 % of the game threads' running samples). Yet `HL_MATH_UNITS=bonedeform` with `HL_MATH_CHECK=1` counts no call, and
a build with a log line in `bone_on` (the unit's `on` callback, which `a64_lookup_replaced` asks once, `hl_host.c`) and one in
`a64_lookup_replaced` itself for this address (build `ph8d`, Market, map confirmed, `HL_MATH_LOG=1`) shows neither: **the runtime never asks
the answer list for `0x81ce6500`**, though the call site is a plain `A64_ICALL` (`f_8016b620`'s one site, line 491 of its lifted text) and
`a64_lookup` asks the list before its table. The image has one table entry for it and the lift one `a64_table.c` line. So the site's first
lookup of this target reached the lifted function by another way than `a64_lookup`'s miss path: a lookup cache filled before the answers were
asked, or a target that is not `0x81ce6500` itself but a different address mapped to the same function body. What was ruled out: an overflow of
the 256 answers (there are fewer than twenty), an exeFS patch (no such line in the log), the build check (`hl_supported_build`). **Next step**:
a counter in `a64_lookup` (third_party/a64-kit/rt/a64_rt.c, a build of the kit's own) for any address in `0x81ce6500 .. 0x81ce6c8c`, logging
the first address and who called, to see whether the target is an address inside the function. Until then `bonedeform` stays written, unit-
tested and off (0.2 % of the running samples is also the most it could ever give).

## 30. State at the end of stream PHYS8, and the next step

Native by default and checked bit for bit on the four scenes: the fifteen units of section 25, `rows`, `rows7`, `defscan` now on the clean block
operations (section 28: 0.69 to 0.73 of their former cost). Off: `bonedeform`, `solskip`, `tailscan`. Measured, not written: no kernel for the
callees of the contact solver and of the Jacobian build (section 27: no plain loop above 0.1 % of an executor; the modifier loop of `0x81779980`
is 0.02 %). Not done this session: collide's mode 1 and the cloth leaves `0x81b8c000`, `0x81b56de0` (60 % of physics' processor time, in the parallel pass: no
frame time; the sample of section 26 puts `0x81b8c000` at 8.8 %, `0x81b56de0` 7.8 %, `0x81c7f880` 7.0 %, `0x81b5a3c0` 3.0 % of what is left of physics).

**What the serial stretch still holds** (section 26: 73 of 3,623 rounds, 2.0 %): the solver task 52 rounds, of them `sil` -> `u3` the largest single leaf (17 rounds),
the contact solver's own body (11), the Jacobian build's callees (20). The one unit that moves it most is **a block form of `u3`** (`0x817d9d80`,
`hl::math::body_box_update`, section 6.3 and `BodyBox.cpp`): measured on the Market (`HL_MATH_TIME=1`, build `ph8d`, executor threads) u3 costs
**4,666 .. 4,747 ticks a call translated (all calls of a run with u3 off) and 3,362 .. 3,384 native** (an executor's 454,033 native calls; about 70 bodies in a `sil` call: 235,000 of its 303,000 .. 309,000 ticks), written on the scalar
`Guard` (one test and branch per operation) where the translation's own blocks test four lanes at once. The plan: keep the scalar function as
the exact path (it is the reference of the check), add a fast path on `hl::math::Block` with the clean operations of section 28 for the arithmetic
that is single precision and lane-shaped (the speeds' quantisation, the quaternion product, the rows, the box's growth: sections 6.3 steps 1, 2, 3,
5 and 6), the binary64 parts (the precise position, the outward rounding) staying scalar; give up to the scalar function on any lane the block
does not take. Check: the unit's replay (`HL_MATH_CHECK=1 HL_MATH_UNITS=u3`) and the fuzz of section 28's pattern (the old function kept in the test).
The calls u3 declines (3.9 %: 18,305 of 472,338 on one executor; 17,663 for a shape function it does not cover, `0x81a011b0` 9,851 and `0x818556f0`
7,812, 428 by a value, 214 the swept cast) run translated at 13,000 ticks each, **14 % of u3's time**: native versions of those two shape boxes are the second lever.
The glue around it (the bridge's input structure of about 400 bytes, the plan's per-byte `written` marks) is not measured: a micro-benchmark of
`body_box_update` alone on the test's inputs tells how much of the 3,256 ticks is arithmetic before anything is rewritten.

Builds made: `ph8a` .. `ph8d` (the clean operations; the probes with their hashes; the bone diagnostics; the lookup log). Runs: every scene's map line confirmed (a scripted run that missed it was repeated). Nothing left running.

## 31. A block form of `u3` (`0x817d9d80`): the micro-benchmark, the fast path, the check (stream PHYS9)

**Micro-benchmark** (`engine/native/tests/body_bench.cpp`, not part of the suite: built by hand at -O2 with the game's flags; 64 bodies of random values, warm caches, one thread). `body_box_update` alone, nanoseconds a call, before / after:

| body | scalar (`body_box_update_scalar`) | blocks (`body_box_update`) | blocks / scalar |
|---|---:|---:|---:|
| convex, 8 vertices, moving | 404 | 221 | 0.55 |
| convex, 16 vertices, moving | 617 | 230 | 0.37 |
| convex, 32 vertices, moving | 1,048 | 338 | 0.32 |
| convex, 8 vertices, still | 204 | 112 | 0.55 |
| oriented box, moving | 281 | 214 | 0.76 |
| segment, moving | 238 | 160 | 0.67 |
| inline path, moving | 242 | 162 | 0.67 |

(Same inputs and the same run for both columns; the PC was shared with other sessions' games, so read the ratios: an earlier run of the vertex-set only, quieter, gave 196 ns for 8 vertices scalar and 70 to 80 blocks, 713 and 190 for 32.) The vertex set's box alone (the `vertex_set_box` call inside the convex rows): 196 to 80 ns (8 vertices), 713 to 190 (32).

What it says. In the warm benchmark the arithmetic is about 400 ns of a moving convex body of eight vertices (about 1,400 ticks of the main PC's counter) against the 3,370 ticks the game measured (section 30) for the whole call (section 30): **the rest of the measured call is not arithmetic** (the guest memory's cache misses on the body, the motion, the shape and its vertices; the unit's counters; the shape table's four dependent loads; the writes), and the C surface around the function (copies in and out of about 400 bytes, the plan) costs 20 to 35 ns, 5 to 8 % of it. Of the arithmetic, the vertex set's box (`vertex_set_box`, u1's kernel, called by u3 for the convex shapes) was half or more (196 ns for 8 vertices, 713 ns for 32): 20 guarded operations a vertex, each with its own test and branch.

**The fast path.** `body_box_update` is now `update_impl<true>`, `body_box_update_scalar` (the old function, every operation through the `Guard`) is `update_impl<false>`: the same text, with `if constexpr (Fast)` blocks that try a part with `hl::math::Block` (`hl/math/Vec.h`) and fall back to the part's scalar lines when the block gives up. A block is built with FZ set: it gives up on every subnormal operand and result the `Guard` gives up on, and on nothing else (`Guard::in`, `add`, `mul` and the block's `chk`, `addc`, `mulc` have the same rules: finite, not subnormal; a sum finite and above the smallest normal or zero; a product above the smallest normal or an exact zero of a zero operand). Four parts are in blocks:
1. the vertex set's box (`vertex_set_box`, so u1 too): a vertex's four lanes are one block (three products, two sums, FMIN, FMAX of clean operands), the whole loop is tested once; a give-up runs the scalar loop;
2. the orientation: the quaternion product (four products and two sums on lane shuffles, the conjugate by a sign flip), the rows of `0x80168130` (the nine products on `t * q0`, `t * q1`, `t * q3` and `q2 * t2`, the three diagonal differences and the six off-diagonal sums as three vector operations, masks on the lanes the guest uses) and the rotated centre of mass (`r2 cz + (r0 cx + r1 cy)`);
3. the growth by the margin (`up = f + max`, `dn = min - f`);
4. the growth by the motion: the clamp by the reachable box (`FMIN(up + pad, hi)`, `FMAX(dn - pad, lo)` with the binary64 corners of the guest computed scalar as before), and the three final branches (the bit-7 spread, the cast's decline stays scalar, the default `FMAX(up, v6 + up)`).
The binary64 parts (the precise position, the outward rounding), the speeds' quantisation and the stream records stay scalar.

**Fuzz** (`math_test.cpp`, `body_box_fast_matches_scalar`): 400,000 inputs on every path (moving or still, the convex, oriented-box and segment shapes, the inline path, a shape that is declined, the three growth branches, the swept cast, no context, a full block, one stream or two), a third of them with ordinary values only and the rest with NaN, infinities, subnormals, zeros and extremes in a few lanes; the fast function and the scalar one must agree on the answer, on the reason of a decline, and on every byte of the body, the written marks and the records. Result: **0 differences in 400,000 inputs** (159,365 answered, 117,945 of them moving; declined: values 113,363, shape 69,936, cast 33,077, no context 15,486, block full 8,773). A second fuzz (`shape_blocks_match_scalar`) gives the three shape kernels (`vertex_set_box`, `segment_box`, `oriented_box_box`, each with a `blocks` argument that false runs the Guard only) 300,000 inputs with the same mix: 0 differences (answered 100,000, 77,369 and 66,277).

Two more blocks, added after the first check: the segment's box (`segment_box`: six products, four sums and the min / max for the four lanes at once) and the oriented box's composition and extents (`oriented_box_box`: the 16 products of the frame's composition, the translation and the extents, in lanes), under the same rules and the same twin.

**Glue, as found.** `hl_math.c`'s `run_body` kept four locked operations a call on lines every executor thread writes (calls, answered, the FPCR masks): the counts are now the thread's own and added to the unit's every 256 calls, the masks only when the thread sees a new bit (with `HL_MATH_LOG` or the check on, the exact per-call counts are kept). `HL_MATH_TIME=1` adds the line "hl math time: u3 phases" (per thread slot, no shared line): the shape lookup and the arguments, the native function with its copies, the writes into the guest. `HL_MATH_BODY_SCALAR=1` makes u3 answer through the scalar function only (A/B in one build).

**Check by replay** (`HL_MATH_CHECK=1 HL_MATH_LOG=1`, every unit, the four scenes, maps KokiriForest_Child, KakarikoVillage_Child, HyruleField_Child, Market_Child confirmed, no crash, **0 mismatches** in any unit). Build `ph9a` (the vertex set, the orientation and the growth in blocks), u3 compared (declined): Kokiri 46,246 (694), Kakariko 170,736 (19,138), Hyrule 268,074 (36,589), Market 375,983 (18,889). Build `ph9b` (all the blocks; the runs were shorter, the PC was shared): u3 19,215 (657) / 71,325 (5,798) / 57,966 (9,043) / 85,312 (4,715), u1 178,924 / 382,580 / 203,756 / 184,543, u2 1,717 / 10,577 / 2,160 / 82,194, sil, rows7, rows, defscan and tailcopy as before, 0 mismatches. (The first scripted Market run after a fresh build spent its 100 s in the Vulkan pipeline compile and never reached the map; repeated warm, map line confirmed.)

**Cost in the game** (`HL_MATH_TIME=1`, Market, build `ph9b`, three runs a side interleaved, ticks a call of the main PC's counter; the PC was shared with two other sessions' games, so the absolute ticks are higher than section 30's 3,362 .. 3,384): scalar 4,278 / 4,339 / 4,112 (median 4,278), blocks 2,866 / 2,973 / 3,063 (median 2,973): **0.70 of the scalar function**. Phases of those calls: shape lookup and arguments 123 .. 167, the native function with its copies 3,279 .. 3,527 scalar and 2,076 .. 2,124 blocks, writes 555 .. 765 (the same in both). So the blocks cut the function by 36 %, and **what is left is mostly not arithmetic**: the warm benchmark puts the arithmetic of a moving convex body at 220 ns (about 750 ticks) against about 2,100 ticks measured in the game for the same part: the rest is the guest memory read on first touch (body, motion, state, the shape and its vertices, the stream blocks) and the plan's copies. Native by default (the block form is what `body_box_update` is), `HL_MATH_BODY_SCALAR=1` for the old function.

**Declined, as before**: the shapes of `0x81a011b0` and `0x818556f0` (only started this session: both call the helper `0x80825860`; the first runs two FMIN / FMAX passes over a table entry of eight float4 and builds its box on the stack, the second works from a 16-bit scale at the shape's +118; neither was read to the end, so no specification yet), the swept cast, no context, a full block, values outside the rules.

**What remains, in order**: (1) the two shape boxes, 14 % of u3's time when they run translated; (2) the writes (555 .. 765 ticks): one `HOS_WRITTEN` over the span from the first to the last stored byte instead of one per run (over-marking is conservative), and prefetching the body, motion and state lines at the gate; (3) the speeds' quantisation and the binary64 position stay scalar (about 60 guarded operations); (4) sil's remaining callees (`0x81830268`, `0x8190ac00`, `0x8190ad60`) were not timed this session; (5) the two quiet all-thread samples of the alone time were not taken: other sessions' games ran on the main PC throughout, and a sample that wanders is no measure; (6) bonedeform's counter in `a64_lookup` (section 29) is untouched.

Builds made: `ph9a`, `ph9b`. Nothing left running.

## 32. The two shape boxes u3 declined, native (stream PHYS-L, laptop: Ryzen 7 5700U, Vega 8)

**What the two functions do** (read from the lift, in our own words; nothing of their text is kept). Both end in the helper `0x80825860` (a box under the body's precise transform), called with the stack box and the body's transform, and write their answer into u3's stack box.

- **The helper `0x80825860`** (box min, max; transform B). If the minimum is above the maximum in lane 0, 1 or 2 (the guest's own compare, true lanes ORed: an empty box) the box is returned as it is. Otherwise the centre is `c = (min + max) * G336p` and the half extent `h = (max - min) * G336p` (`G336p`: G's pair at +336 repeated as x, y, x, y), the rotated centre `cl = row2 c.z + (row0 c.x + row1 c.y)`, the extents `E = (G80p + |row0 h.x|) + (|row1 h.y| + |row2 h.z|)` lane by lane (`G80p`: G's pair at +80 repeated; h.x, h.y, h.z the lanes 0, 1, 2), the binary64 position `(hi + lo) + cl` (the w lane adds the low z, as the other kernels), and the box is that minus / plus `E`, rounded outward, w lanes computed like the others. It is the second half of `oriented_box_box` (u2) with a different centre and extents.
- **`0x81a011b0`** (shape, body, out): the shape's table entry is at `(shape + 104) + the 64-bit offset stored there + 128 * int32 (shape + 120)` (a relative array: the first reading took the stored word for an absolute pointer and crashed the first run, a null read at guest 0xc8), six float4 in use: for axis i the four lanes at entry `+ 32 i` are the candidates for the minimum and those at `+ 32 i + 16` for the maximum, padded with +/- 3.4e38 (0x7f7fffee) so that FMIN / FMAX over four lanes ignores the padding. The box is the lane-wise Arm FMIN / FMAX over each float4, w lanes zero; then the helper. The guest tests the six lanes for NaN / infinity first and replaces a bad box by -/+ G's pair at +80 (native: declined, a non-finite input is outside the rules).
- **`0x818556f0`** (shape, body, out): the box is stored compressed in the shape (+120: max x, y, z and min z, +136: min x, y); expanded to min = (min x, min y, min z, min z), max = (max x, max y, max z, min z), then the helper, then a clip when the body's three rows have squared length within 1e-4 of G's floats at +96, +100, +104 (`gap >= |x - G|` on each of the three): min = FMAX(min, c - h), max = FMIN(max, c + h) with c the new box's centre (`(min + max) * G336p`) and h the float whose high half is the 16-bit scale at shape +118. (The first reading took the clip's squares from the new box instead of the body's rows and the helper's early-out from a left-over register; the check found both: 624 mismatches in 13,000 calls, then 23, then 0.)

**Native.** `hl::math::table_shape_box` and `scaled_shape_box` (Bounds.h / Bounds.cpp), every operation through the `Guard` (no blocks: the cost below says it is not needed), the shared helper `box_under_transform`. u3 takes shape kinds 4 and 5 (`BodyBox.cpp`), the C surface reads the shape (`hl_math.cpp`), the OS layer's `shape_kind` recognises the two functions (`hl_math.c`). Switch `HL_MATH_SHAPE_BOXES=0` gives them back to the translation (default on).

**Fuzz** (`math_test.cpp`, `shape_boxes_match_the_register_twin`): a register-for-register twin (four-lane registers, the guest's sequence, the compare of the helper written out, every operation through the Guard) against the lane-wise production functions, 400,000 inputs (a third ordinary, the rest with NaN, infinities, subnormals, zeros, extremes; unit rows and corners to make the clip's condition true): 0 differences, 154,543 / 173,614 answered.

**Check by replay** (`HL_MATH_CHECK=1 HL_MATH_LOG=1`, every unit, build `pl5` = commit a7d46fc1 plus a debug print, scenes from the main PC's saves copied into a copy of the laptop's slot user folder; the "map:" line of each log): castle-move / kakariko-village KakarikoVillage_Child, kokiri-idle / kokiri-village KokiriForest_Child, hyrule-walk / hyrule-field HyruleField_Child, market-spin / market-mid Market_Child; 100 s of play each, no crash, the save check 28 files 0 differences before and after every run.

| scene | u3 compared (declined) | u3 mismatches | other units' mismatches |
|---|---:|---:|---:|
| kokiri-idle | 18,473 (147: cast) | 0 | 0 |
| castle-move | 33,459 (2,345: values, cast) | 0 | 0 |
| hyrule-walk | 63,395 (1,300) | 0 | 0 |
| market-spin | 108,501 (723) | 0 | 0 |

The "declined by shape" column of the earlier sections is gone: every shape function of these scenes is native now.

**Cost** (`HL_MATH_TIME=1`, Market, build `pl6` = commit a7d46fc1, three runs a side interleaved, `HL_MATH_SHAPE_BOXES=0` against the default, ticks of the laptop's counter; the laptop was otherwise idle). u3 over all its calls, native plus translated, ticks a call:

| | run 1 | run 2 | run 3 | median |
|---|---:|---:|---:|---:|
| shapes translated (`=0`) | 6,230 | 5,941 | 6,584 | 6,230 |
| shapes native (default) | 4,942 | 5,111 | 5,351 | 5,111 |

The translated shape boxes cost about 23,200 to 25,300 ticks each here (11,440 to 14,411 calls a run, 12 to 13 % of u3's calls: more than the 3.9 % of the main PC's Kokiri/Hyrule scenes, the Market has many of them); native, u3's mean over its answered calls moves from 3,675 .. 3,930 to 3,815 .. 3,949 with the shapes included. **0.82 of the translated u3 per call, exact: native by default.** What is left translated in u3 is the cast and the values (1,250 to 1,550 calls a run at 84,000 to 100,000 ticks: the swept cast `0x817d8c90` is the next u3 cost).

## 33. sil's translated callees: what they cost inside a native `sil` call (stream PHYS-L, measurement only)

`HL_MATH_TIME=1` now also times every function the native drivers call through `sil_call` (sil's callees, collide's), by address, whole (calls, ticks a call; "hl math time: driver callee"). Market, build `pl7` (commit 92617bc9), three runs (the default build, shapes native), laptop, ticks of its counter, per native `sil` call (1,367 / 1,381 / 2,485 calls; 461,000 to 504,000 ticks a call, about 44 bodies a call):

| callee | calls per sil call | ticks a call | ticks per sil call | share of a sil call (3 runs) |
|---|---:|---:|---:|---:|
| `0x81830268` deactivation check | 30 .. 34 | 1,077 / 1,107 / 1,089 | 33,000 .. 37,000 | 7.5 / 6.6 / 8.1 % |
| `0x8190ac00` cell set-up | 1 | 10,253 / 8,547 / 7,001 | 7,000 .. 10,000 | 2.1 / 1.7 / 1.5 % |
| `0x8190ad60` cell lookup | 41 .. 47 | 428 / 580 / 353 | 16,500 .. 23,800 | 4.0 / 4.7 / 3.6 % |
| `0x817d9d80` u3, answered natively | 41 .. 46 | 3,671 / 4,344 / 3,635 | about 160,000 | about 33 % |
| `0x817d9d80` u3, declined (translated) | 0.56 .. 0.67 | 92,000 .. 107,000 | 59,000 .. 62,000 | 11.8 .. 13.4 % |
| the motion callback `0x83a51c00` | many | 80 .. 120 | small | |

So the three callees named in the order hold together about 13 % of a native `sil` call (the deactivation check alone about 7.5 %: 851 lifted lines, about 1,100 ticks, 30 to 34 calls a sil call). **The largest translated cost inside sil is not one of them: it is the 0.6 calls a sil call that u3 declines (the swept cast `0x817d8c90` and values outside the rules), 12 to 13 % of a sil call at 92,000 to 107,000 ticks each**, and the deactivation check comes after it. Not done in this stream: the native deactivation check (a second 850-line function whose reading, kernel, fuzz and check is a unit of its own) and the cast; for the frame: sil is carried by u3 (33 % answered plus 12 % declined), the callees of this section are another 13 %, the rest is the stream records and the motion steps.

## 34. u3's swept cast (0x817d8c90), the shape-table half, native (stream PHYS-L2)

The declined calls of u3 were mostly the swept cast: a body whose record has flag 0x20000 and whose linear speed squared exceeds the cast threshold gets, besides its box under the body's transform, the shape's box under a second precise transform (the body moved by the motion's angular and linear step), grown by the same margin and joined to the first. `swept_transform` (`Bounds.cpp`) is the lines of 0x817d8c90 up to its test of the body's flag +140 bit 3, as a lane-register port (one Guard operation per guest operation, in the guest's order): the angular step per lane (the state's +64 lanes times the motion's +120 pair times G +336), the sum of its three squares, the polynomial in it from G +1008, +1024, +1040 and +96, the quaternion built from it, normalised (a square root and a four-lane division), multiplied with the conjugate of the body's orientation through five TBL lookups, the rows of the result (the sequence of 0x80168130) and the position (the state's centre of mass narrowed, plus a TBL-permuted lane vector times the pair, minus the rotated local centre of mass), `lo` zero. The six 16-byte index vectors of the TBL lookups are the game's constants: they are read from guest memory at every call (`hl_math.cpp`) and are not in the tree; `HL_MATH_SWEPT_DUMP=<file>` writes them once to a local file, which the fuzz test reads (`HL_SWEPT_TBL=<file>`). The bit-3-set half (the quantised-extent box) stays with the translation (declined as `cast`), as does a body whose shape is none of the five native boxes. In `BodyBox.cpp` the shape dispatch became a lambda used for both transforms; the join is `up = max(up0, box2.max + margin)`, `dn = min(dn0, box2.min - margin)` with up0 / dn0 the box grown by the margin alone (before the motion's padding).

**Tests.** `math_test.cpp` `swept_transform_matches_the_twin`: 400,000 inputs (a third wild: NaN, infinities, subnormals, zeros) against a scalar twin written as named values (not as registers): 0 differences, 265,707 answered; with the real tables (three quarters of the inputs) the rows are orthonormal on 199,986 unit-quaternion inputs but 2 (a very large step), which also confirms the table assignment. `body_box_fast_matches_scalar` now has the cast on half of its inputs: fast and scalar agree.

**Replay check** (`HL_MATH_CHECK=1`, 100 s of play, build pl8, maps confirmed): castle-move Kakariko 26,522 / 30,662 compared, kokiri-idle 15,335 / 15,821, hyrule-walk 55,366 / 64,417, market-spin 76,149 / 90,795 (per thread, last report): **0 mismatches** in every scene; saves: 28 files, 0 differences before and after every run.

**Cost** (Market, `HL_MATH_TIME`, 3 runs a side interleaved, u3's ticks a call over all its calls): translated cast (`HL_MATH_SWEPT_CAST=0`) 5,282 / 5,565 / 4,999 (median 5,282; cast declines 389 to 446 on the last report of a thread, the translated calls 832 to 1,423 a run at 89,000 to 132,000 ticks each); native 5,377 / 4,383 / 4,252 (median 4,383, no cast declines): 0.83, exact. Native by default; `HL_MATH_SWEPT_CAST=0` gives it back to the translation.

## 35. The collide step's solver leaf `0x81b8c000` for a capsule (unit `capsule`, stream JOBS4)

`0x81b8c000` is what collide and solve (`0x81b5a3c0`, 16.4) calls once per collidable that has candidates: x0 the
collidable's 176-byte record R, x1 the candidate list (16-bit particle indices, ascending: the scan makes them in
particle order), x2 and x3 the two float arrays the caller filled (the +8 and the +12 floats of each candidate's 16-byte
record in the particle data), x4 the simulation S (+0x18 its data, +0x20 and +0x30 the particles and their previous
positions, 16 bytes each, the fourth lane a quiet NaN), w5 the collidable's kind byte, s0 a factor. Its translation costs
about 14,300 ticks a call (game-cpu.md, sixth session). The kind byte takes one of three bodies; **only kind 0 has ever
been seen** (1.0 million calls a run, none of 1 or 2), and kind 0 is a **capsule**: a segment with a radius. This section
describes what kind 0 does, as the instructions of the image read; the native form is `hl/math/Capsule.h`.

### 35.1 What it does

*The set-up (every kind).* Two of the record's points are put through the collidable's transform (R +0x98: its columns at
+0x20 and +0x30 and a float at +0x50): with the record's four vectors r20, r30, r40, r50 and the transform's columns
t20, t30, the two ends are `r50 + (r40 t20.z + (r20 t20.x + r30 t20.y))` and the same with t30 (twelve vector
operations). The helper `0x81b50724` is called with them and the transform's float: it builds, in a 0x58-byte block on the
caller's frame, the segment's two ends (at +0x20 and +0x30), the radius (+0x50) and one over the squared length of the
segment (+0x54); it calls nothing and the translation keeps calling it.

*One candidate, as a particle p moves.* Let A and B be the two ends, d = B - A, r the radius, k = 1 / |d|^2. The point of the
segment nearest to p is c = A + d t with t = ((d_x (p-A)_x + d_y (p-A)_y) + d_z (p-A)_z) k kept in [0, 1]; the distance is
|p - c|, from the squared length by the reciprocal square root (the estimate refined by two steps) times the squared
length. The particle penetrates when distance - r - w1 is below zero, w1 the candidate's +8 float. It then moves to the
surface point's side: with n = (p - c) / |p - c| and s = c + n r, p moves along n by w1 - n.(p - s) (to w1 above the surface);
the surface point s has a velocity vel + spin x (s - pivot) (R +0x70, +0x80, +0x50), and the particle's previous position q
takes the friction: rel = (p' - q) - velocity * factor, its part along n taken away, and q' = q + w2 * that part (w2 the +12
float). So a particle pushed out of the capsule slides: the previous position follows the tangential motion.

*The two ways the loop runs.* The candidates are taken **sixteen at a time** while 16 remain (four groups of four, with the
arithmetic of the four across the lanes of a vector: the clamp of t is FMAX with zero then FMIN with the physics globals'
float4 at +0x60 lane by lane, and the squared distance is biased by the float4 at +0x270 before its reciprocal square root);
the n mod 16 that remain are taken **one at a time** (t clamped to one then to zero by compares, no bias). Both read
the two floats from the arrays (the groups) or from the particle data (the rest): the same numbers. The groups compute every
lane's distance before anything is written; each hit is then handled by one of 15 unrolled routines chosen by the group's
hit mask. **What the groups do with two hits or more is not what the single path does**: the second hit's friction is added to
the *first* hit's previous position (after the first's own) and the second hit's previous position is left as it was;
the third and fourth hits are handled as alone. (Found by running the instruction stream on synthetic data, all 55 masks of
the four groups agree; the single path and the first hit alone are as the specification above.) Whether the game's own code
means this or not, the native form does what the translation does.

### 35.2 The native form

`hl::math::capsule_apply` (`engine/native/src/math/Capsule.cpp`), the arithmetic on `Block` operations in the guest's order,
the groups four candidates across the lanes (the dot products and the squared lengths transposed so one block operation
serves four), one candidate at a time for the rest, the fourth lane's NaN carried as the other cloth kernels carry it. The
particles and previous positions are written after every candidate was done (a plan), so a call that must be declined writes
nothing. Declined (the translation then runs): a list that is not strictly ascending (no particle twice: the groups read
before they write), a block whose mask is not empty (a non-finite value, a subnormal under FZ, a squared length that is not a
positive normal in any lane of a group, since the guest's FRSQRTE runs on all sixteen lanes and raises flags there).

The driver (`hl_math.c`, `cap_go`, in the gate of `0x81b8c000`): declined before anything is written for another kind, a
count outside 1 to 65535, an FPCR with a bit but FZ; the twelve operations native (`hl_math_capsule_ends`), the helper's
arithmetic native too (`hl_math_capsule_frame`: build jb4a called `0x81b50724` from the guest's frame, 485 ticks a call, and
had the same results; the block it fills on the caller's frame is read by nothing else, and the translated helper
runs for the declined calls), then the kernel on the pushed-out candidates. FPSR: IXC is set, as the translation does on any
inexact operation (the check compares it).

### 35.3 The check, the cost

**Check** (`HL_MATH_CHECK=1 HL_MATH_UNITS=capsule`: the native pass runs on the entry state, the candidates' particles and
previous positions are put back, the translation runs for real, both are compared with the FPSR; build jb4b, the four scenes
with their saves, `map:` lines confirmed, runs of 100 s; the last report of each run):

| scene (map) | calls | compared | mismatches | FPSR differs | declined |
|---|---:|---:|---:|---:|---:|
| Kakariko (castle-move, kakariko-village: KakarikoVillage_Child) | 345,382 | 345,380 | 0 | 0 | 1 (a value outside the rules) |
| Kokiri village (kokiri-idle, kokiri-village: KokiriForest_Child) | 286,627 | 286,624 | 0 | 0 | 0 |
| Hyrule Field (hyrule-walk, hyrule-field: HyruleField_Child) | 483,831 | 483,830 | 0 | 0 | 0 |
| Market (market-spin, market-mid: Market_Child) | 1,011,681 | 1,011,677 | 0 | 0 | 0 |

2.13 million calls, **0 mismatches**, kind 0 every time (no call of another kind), no call declined for its count, its list or
its FPCR. (Build jb4a, which ran the frame and the helper as the translation does, gave the same: Market 459,932 calls,
Kakariko 407,480, Hyrule Field 397,715, 0 mismatches; its Kokiri run did not start: the slot's executable was busy.)
Offline, the instruction stream itself was run on synthetic cases by a small interpreter of the subset (local tools, not in
the repository) against the native kernel: 3,000 cases of 1 to 70 candidates (the groups of 16 and the rest, nonuniform
clamp and bias, fourth lanes NaN or not, particles on the segment's ends), 38,000 hits, 0 differences; the hit masks of the
four groups were enumerated (35.1).

**Candidates a call** (HL_MATH_TIME, Market, translated, 1.01 M calls, mean 11.5): n 1 to 3: 319,801 calls; 4 to 7: 250,690;
8 to 11: 142,941; 12 to 15: 80,270 (**78 % of the calls have n < 16**); 16 to 31: 127,764; 32 to 47: 49,183; 48 to 63: 25,042; 64
to 127: 16,553; 128 and more: none. Translated ticks a call by bucket: 2,921 / 4,950 / 7,988 / 12,791 / 27,946 / 56,738 /
69,166 / 82,289; **the calls with n >= 16 hold 69 % of the ticks**: a tail-only native form (n < 16) would have covered 31 % of
the time; both paths are native here.

**Cost** (HL_MATH_TIME=1, Market, build jb4b, three runs a side interleaved A B A B A B on one slot lease; ticks a call of the
kernel's leaf 0x81b8c000 kind 0, native side including the driver, the transform and the helper):

| candidates a call (calls a run) | translated, ticks a call | native, ticks a call | ratio |
|---|---:|---:|---:|
| 1 to 3 (320,000) | 2,909 | 1,664 | 0.57 |
| 4 to 7 (256,000) | 5,127 | 2,342 | 0.46 |
| 8 to 11 (155,000) | 8,347 | 3,767 | 0.45 |
| 12 to 15 (84,000) | 11,605 | 4,598 | 0.40 |
| 16 to 31 (124,000) | 27,350 | 5,729 | 0.21 |
| 32 to 47 (50,000) | 57,284 | 8,870 | 0.155 |
| 48 to 63 (25,000) | 68,211 | 11,184 | 0.164 |
| 64 to 127 (17,000) | 81,080 | 13,154 | 0.162 |
| **all, kind 0 (1.03 M calls, 11.4 to 11.5 candidates a call)** | **13,412** (13,406 .. 13,417) | **3,660** (3,628 .. 3,673) | **0.273** |

Median of three runs a side (the spread inside a side is under 1.4 %); the whole mode 0 call of collide and solve, with this leaf native
or translated: 11,895 against 4,857 ticks a call (0.41). Build jb4a, whose driver called the translated helper from a frame of its
own and saved the registers around it, read 13,568 against 4,324 (0.319): doing the helper's arithmetic natively saved 660 ticks a
call, 485 of them the helper's. What is left is mostly a fixed cost of about 1,200 ticks a call (the gate, the transform, the
helper's arithmetic, the plan's setup, and the timers' own atomic counters under HL_MATH_TIME), which is why the small calls
gain least; once that is taken away the leaf costs about 170 to 200 ticks a candidate against about 1,150 translated (the calls of 32 candidates and more, most of them groups of sixteen).
**Native by default** (`validated = 1`): exact on 2.13 M calls and 0.27 of the translation's ticks.

**Defaults** (build jb4c, no environment variable: `capsule native` in the first `hl math:` line, every other validated unit native too): the four scenes with their saves, 100 s each, maps confirmed (Market_Child, KakarikoVillage_Child, KokiriForest_Child, HyruleField_Child), no crash, steady fps 96.5 / 143.3 / 136.1 / 136.4 (Market, Kakariko, Kokiri village, Hyrule Field; a rate that this PC's other games and the sampler's habits move: not a verdict). The pictures of these runs were not taken (the run wrapper did not honour `RX_VK_SHOTS`); what vouches for the arithmetic is the replay check above, not a picture.

## 36. sil's deactivation check (0x81830268): exact, checked, not cheaper, off by default (stream PHYS-L3)

**What it is.** Called once per motion by the driver `0x8182dc20` (30 to 34 calls a sil call, about 1,050 ticks each translated), with x0 the motion's 16-byte deactivation record, x1 the motion, x2 the parameter record (68 bytes a property), x3 the 16 bytes of previous speeds the driver copies to its frame, x4 the squared step pair. It keeps a call count (+10) and a still count (+11), and for a nonzero squared speed adds a 16-bit accumulator at +8 (an inverse-square-root estimate by the magic-number integer trick, a reciprocal by the same trick); it keeps exponent maxima at +12 / +13 / +14; every 4 << k th call it compares the position (three 10-bit fields at +0) and four quantised speed bytes (+4) with the current ones, resets the still count when the body moved and returns non-zero when the still count is above four times the parameters' byte at +20.

**Which paths are common** (a temporary counter in the lifted function, hashing the labels and taken branches of each call, not committed; Market, 49,152 calls): 12 distinct paths cover the calls, the six largest 31 %, 23 %, 20 %, 7.4 %, 7.2 %, 3.7 %; the lifted function's static-initialisation paths (a guard byte tested before each of two function-local statics) never occur after the first call. So all the paths are ported (`Deact.cpp`, the guest's register names and order, one Guard operation per guest operation, lanes the function never reads not computed); the one path left to the translation is a static not yet initialised (decline "guard"), plus a value outside the Guard's rules ("values") and a saturating 16 / 8-bit narrow ("saturate": its FPSR.QC bit is not kept). The index vector (guest constant table) and the two statics' values are read from guest memory at every call; nothing of the game is in the tree. The FPSR cumulative flags the translation sets (inexact, QC) are not kept, as in the other units; nothing reads them.

**Two defects the check found, both mine:** the 16 bytes of previous speeds are loaded whole (lane 2 is not zero: 66 of 28,638 compared calls differed by a constant 10 in the accumulator, then 0).

**Tests.** `math_test.cpp` `deact_matches_the_twin`: 400,000 inputs (a fifth wild; half of them a settled body whose record holds the position and bytes it would store) against a twin written as named scalars with the exactness rules written again: 0 differences, 311,790 answered (position stored 36,033, accumulator 239,702, result true 37,871). The swept cast's fuzz uses lane permutations of its own when `HL_SWEPT_TBL` is absent (354,349 of 400,000 answered, 0 differences); the whole native suite was run with no local-only file or variable present (as CI does): ok.

**Replay check** (`HL_MATH_CHECK=1 HL_MATH_DEACT=1`, 100 s of play, build pl12; the translation runs after every native answer and the record and result are compared; sil's own whole-call check as before): Kokiri (KokiriForest_Child) 5,438 compared of 5,439, Kakariko (KakarikoVillage_Child) 14,932 of 14,934, HyruleField_Child 39,222 of 39,312 (89 values declines), Market_Child 27,181 of 27,195 (last report of a thread; 27,696 / 28,659 in an earlier run): **0 mismatches** in every scene, sil mismatches 0; saves: 28 files, 0 differences before and after every run.

**Cost** (Market, `HL_MATH_TIME`, 3 runs a side interleaved, `HL_MATH_DEACT=0` / `=1`): the callee, ticks a call: translated 1,053 / 1,047 / 1,102 (median 1,053), native 1,322 / 1,305 / 1,234 (median 1,305): **native is 1.24 times dearer**. sil's ticks a call (native sil calls): 407,206 / 456,460 / 532,832 (median 456,460) against 438,466 / 437,929 / 411,772 (median 437,929), not separable from the run-to-run spread; u3: 3,914 / 4,209 / 4,270 against 3,890 / 4,080 / 3,743. Not kept as default: `HL_MATH_DEACT` is 0 unless set to 1 (2: the twin). Where the ticks go was not measured; the glue reads about a dozen guest regions and the statics' pointers every call and the port goes through the scalar Guard, for a function that is mostly a short path of integer work and 20 to 60 floating-point operations; lazy reads (the position check's inputs only when it is reached) are the first thing to try.

## 37. The contact solver's body and the Jacobian build's callees: measured, no unit that pays (stream PHYS-L4, laptop, measurement only)

Method: a temporary gate on 58 functions of the two trees (not committed) timing each call inclusive and exclusive (a per-thread stack takes the callees out of the caller), in three buckets (inside the solver `0x8177b2a0`, inside the Jacobian build `0x819aeae8`, outside both); defaults native; Market (`Market_Child`) and Field (`HyruleField_Child`), 90 s of play each, one run, all executor threads, ticks of the 1.8 GHz counter, 24 frames a second in these runs. Indirect calls are not gated (their time stays in the caller's own).

| root, scene | M ticks | a frame | leaves by own ticks (share of the root) |
|---|---:|---:|---|
| solver, Market | 2,601 | 0.38 ms | deferred rows `0x81785c60` 41.4 % (6,517 a call); solver body 33.5 % (24,788 a call); `0x817893a0` 4.2 %; `0x81775a00` 3.6 % |
| solver, Field | 805 | 0.13 ms | solver body 47.5 %; `0x81785c60` 35.1 % |
| Jacobian build, Market | 1,007 | 0.15 ms | `0x8176a780` 21.8 %; `0x817738e0` 11.0 %; `0x81779980` 10.0 %; `0x81973300` 9.0 %; `0x8023fd40` 7.7 % |
| Jacobian build, Field | 843 | 0.13 ms | `0x8176a780` 20.1 %; `0x81779980` 12.6 %; `0x8023fd40` 12.0 %; `0x817738e0` 10.3 % |

The largest leaf is the deferred rows' own code (0.16 ms a frame in the Market), then the solver body's own (0.13 ms), then `0x8176a780` (0.03 ms). Their lifted text is 4,800 to 7,600 lines with float and compare tokens on 8 to 11 % of the lines, loads and stores 25 to 30 %, and the rest address arithmetic, flags and branches over pointer-rich records and indirect calls (23 in the deferred rows): neither arithmetic nor loads alone, no kernel. The one tight loop (`0x8176a780`'s `0x8176b900`, 161 iterations a call of four loads and eight float compares) is under a third of one leaf. A native form is a whole-function port with the glue of unit B's kind, for the 0.7 to 0.8 the block units reached: 0.04 ms a frame at best, 0.1 % of a 42 ms frame. **No unit of item 3 pays; nothing was written.** Outside the item and unread: `0x81855ca0` (187 lines, a stream writer with written marks) holds 3.5 G ticks in the Market outside both roots, in the narrow phase's parallel pass.

## 37. Collide and solve `0x81b5a3c0`, its mode 1 calls (unit `collide1`, stream JOBS5)

Mode 1 with every flag clear (14 to 25 % of the calls of 16.4; 230,000 a Market run, about 20,300 translated ticks a call) was read from the image's instructions. Its set-up is mode 0's (the candidate box call, the set's key and map byte, the index list), with two differences: the candidate scan has no box test (every particle whose word holds the set's bit is a candidate: the list does not depend on the particles' positions), and the map's byte must be 0 (the other bytes select other families of loops; never seen, declined). With no candidate the call is mode 0's: the list is freed. With candidates:

1. two float arrays of 4 bytes a candidate are allocated from the thread's stack allocator and filled with the candidates' +8 and +12 floats; nothing reads them afterwards (the loops below take the same floats from the data);
2. the capsule's two ends are made from the set's record and transform and the helper `0x81b50724` builds the block (ends, radius, one over the squared length) exactly as for the capsule leaf (35.1);
3. **the edge family** (loop head `0x81b5b5c0`; one iteration a candidate): for candidate i, a per-particle record (table at data +0x310 gives its index, or 0xffff for none; records of six bytes in the table at +0x2b0: first entry at +2, count at +4) lists entries (table +0x2a0, six bytes: two particle indices a, b and an index into the sample table +0x270, four bytes: first sample at +0, count at +2); a sample is a weight pair (table +0x260, eight bytes). With p the particle, u = P[a] - p and w = P[b] - p (taken once per entry, from the particles as they are then), the sample point is X = (p + u w0) + w w1 (a point of the triangle p, a, b). X is pushed against the capsule as in 35.1 for the single path (t clamped to 1 then 0 by compares, g = X - C, the squared length, the reciprocal root refined twice, none when the squared length is not above the largest subnormal; penetration = ((|g|) - radius) - thickness) with thickness = the float at S +0x270 times the particle's +8 float. A penetrating sample moves p along the unit normal of the triangle (the cross product u x w, normalised by the same estimate and two steps), its sign chosen by the sign of the dot product of g / |g| with that normal, by the penetration depth; the new p is written back at once, but u and w are not recomputed for the entry's remaining samples. Later candidates read the particles as they then stand;
4. **the segment family**, only when the data's count at +0x298 is not zero, after the whole edge family: the same with tables +0x300, +0x290, +0x280 (four bytes: particle index a, sample index), +0x250, +0x240 (single floats): X = p + u w, u = P[a] - p, and a penetrating sample moves p along g / |g| by the depth;
5. the arrays and the list are freed (second array, first array, list).

The native form (`hl::math::collide1_apply`, `engine/native/src/math/Collide1.cpp`): the arithmetic on `Block` operations in the guest's order, the particles changed in place with an undo log (a value outside the rules of Exact.h, a squared normal not above the largest subnormal at a push, a NaN or an FZ-subnormal clamp value: the particles are put back and the translation runs). FPSR: IXC for a call that reached the first multiplication; IOC when the second lane of the dot product holds a NaN (the guest's four-lane compare sees the particles' NaN fourth lane); the check compares it exactly. The driver (`col1_native`, `hl_math.c`) finds the candidates and runs the loops first, then does the guest's allocations, fills and frees from the guest's frame in its order, from the same primitives as mode 0. Particles are not marked written (as the other cloth units).

**Proof.** (a) a scalar twin in `math_test.cpp` (`cloth_collide1`, 300 random tables, no local file); (b) the instruction stream 0x81b5b584 .. 0x81b5c948 run on synthetic data by the local interpreter against the kernel: 4,800 cases (about 36,000 pushes) with 0 differences, including samples exactly on the capsule's axis (the not-above-subnormal branch); (c) the replay check (`HL_MATH_CHECK=1 HL_MATH_UNITS=collide1`: native pass, particles put back, translation run, particles, FPSR and the allocator's top compared), build jb5a, the four scenes with their saves, maps confirmed: Market 86,246, Kakariko 69,235, Kokiri village 67,263, Hyrule Field 128,143 calls compared, **0 mismatches, 0 FPSR differences, nothing declined** (byte, ends, value, degenerate, uncompared all 0). The check does not exercise the slow allocator paths (it counts a call that would take one as not compared: none did); the default runs below do.

**Cost** (HL_MATH_TIME=1, Market, jb5a, three runs a side interleaved): mode 1 calls **20,300 translated (21,284 / 20,293 / 19,510 over the runs) against 9,900 native (10,162 / 9,955 / 9,705): 0.49**. **Native by default** (`validated = 1`).

## 38. The collide step's prologue callees and the libm sine (units `cprolog` and `sinf`, stream CLOTH-L1, laptop)

Order from the owner: measure first, a unit only where it pays, native by default only if exact and cheaper, each behind its own switch. The measurements are in `out/cloth-native-laptop.md` of the laptop kit (local); the figures below are this laptop's (Ryzen 7 5700U), Market, builds cl4 and cl7, ticks of the 1.8 GHz counter.

**38.1 Mode 1's remaining ticks (measured).** Part timers in the mode 1 driver under HL_MATH_TIME (69,000 calls, 36.2 candidates a call, every call has candidates; the timers inflate a call to 12,100): the native loops 9,360 (77 %), guest allocations 685, the candidate box 0x81b507e0 576 (4.7 %), the candidate scan 489, the end points 379, the key 0x81b37f00 239 (2.0 %), map look-up 219, set-up 182. The two translated callees are 7 % of a call; the loops are the lever and are not touched here (they run every operation through the NaN- and subnormal-checked `Block` operations; the clean operations of 26 exist).

**38.2 Unit `cprolog`.** 0x81b37f00 is two array look-ups (`col_key`: bounds as signed 32-bit values, a miss gives 0; exact by construction). 0x81b507e0 is the capsule's two end points (the same twelve operations as 35.1, `capsule_ends`), then per lane an Arm FMIN and FMAX of them started from a constant vector of the image and its sign-flipped copy, then the radius plus the margin added to the maximum and taken from the minimum: 32 bytes into the caller's frame (mode 0 reads them for its scan, mode 1 never). `hl::math::capsule_box` (Capsule.cpp) is that sequence on `Block` operations with NaN lanes carried as Arm carries them; a signalling NaN (the translation would raise IOC), an infinity or a value outside the rules of Exact.h declines before anything is written and the translation runs. Proof: a register-for-register scalar twin with Arm's rules (math_test.cpp `capsule_box_matches_the_register_twin`, 400,000 inputs with NaN / signalling NaN / infinity / subnormal / signed-zero cases, FZ on and off, 0 differences, no local file); the replay check (`HL_MATH_CHECK=1`, builds cl4 and cl6, the four scenes with their saves, maps confirmed): box compared 157,601 (Market), 84,524 (Hyrule Field), 92,492 (Kakariko), 31,592 (Kokiri village) in the first chain and 146,728 / 80,828 / 81,450 / 51,656 or more in the second, **0 mismatches, 0 FPSR differences, 0 declined**. Cost (three runs a side interleaved, whole collide calls): mode 0 **6,596 -> 6,149 ticks a call (0.93, lower in every pair)**, mode 1 11,530 -> 11,535 (inside the noise). The native box on warm data costs 137 ticks (a standalone loop) but about 530 in the game against the translation's 576: its time is the first touch of the collidable's record and the transform, which the next step then finds warm; the saving that is real is the key (220 -> 46) and a little of the box. Native by default (`validated = 1`); `HL_MATH_UNITS` without `cprolog` gives the translated callees back.

**38.3 The integrate operator's hot inner part.** An instruction-level profile of 0x8003dac0 (a local script that puts counters and rdtsc at its 351 labels and 130 call sites, build cl5; the lifted text restored byte for byte): 665 block entries and 17,500 lifted lines a call; one loop (0x8003fe00 .. 0x80040400, 38 blocks, 25 entries a call, 800 lifted lines an iteration, scalar single-precision code) holds 91 % of the lines, with five calls an iteration: 0x80021a20, 0x80040a30 (three), and **0x85751760 (371 ticks, 22 % of the function's time)**. That one is the game's libm single-precision sine: pure double-precision arithmetic, called from about 1,000 sites (44.7 times a player's cloth root call, 5 to 6 million times in a 100 s run of any scene). The rest of the loop has no lane structure and four more calls: a port of it is not a candidate (about 1.25 ticks a lifted line translated).

**38.4 Unit `sinf` (0x85751760, gate).** The function is the optimised-routines sinf: |y| below pi/4 a three-term polynomial (the tiny arguments are returned as they are), up to |y| < 120 a rounded quadrant (FRINTA) and a sine or cosine polynomial from two coefficient sets chosen by n & 2 and the sign by n & 3; larger arguments go to two other routines (declined). `hl::math::sinf_fast` (Sinf.cpp) is the instruction stream on doubles, operation for operation (the widening, the plain products, the FMADDs fused, the one narrowing), the 232 bytes of table read from the guest's memory at every call (`SINF_TAB`; nothing of them in the tree); the driver (`run_sinf`) writes v0 = {answer, 0, 0, 0}, zeroes the upper halves of d8 and d9 as the function's epilogue does and raises IXC when the narrowing lost a bit; declined before anything is written for |y| >= 120, NaN, infinity, a denormal or a tiny result (the translation runs). Proof: math_test.cpp `sinf_matches_the_source` (the sinf written from its source, a synthetic table of our own, 3,005,646 inputs over every exponent, the range boundaries, multiples of pi/2 and their neighbours, 0 differences); the replay check on the four scenes (build cl6, `HL_MATH_CHECK=1`, every call compared: v0, the upper halves of d8 and d9, FPSR): **5,177,911 (Kokiri village), 5,404,458 (Kakariko), 5,330,943 (Hyrule Field), 6,187,270 (Market) calls compared, 0 mismatches, 0 FPSR differences**; 2,595 / 5,150 / 7,436 / 2,471 declined (large arguments). Cost: **183 ticks a call translated (173 / 183 / 190) against 117 native (114 / 117 / 122): 0.64, lower in every pair** (three runs a side interleaved, build cl7, Market, HL_MATH_TIME, 45 M calls a run; both sides inside the same timing wrapper, whose two time-stamp reads are about 55 of those ticks, so the call itself goes from about 128 to about 62). Inside the player's cloth root the same call reads 371 ticks (cold caches, 44.7 calls a root): the saving there is about 14,000 ticks a root call of 982,000 (1.4 %). Native by default (`validated = 1`); `HL_MATH_UNITS` without `sinf` gives the translation back. `HL_MATH_SINF=0` keeps the gate and declines every call (for A / B under HL_MATH_TIME).

## 39. The skinning step's matrix kernel `0x81cdff40` (unit `skin`, stream JOBS10)

`0x81cdff40` is the one call of the skinning operator `0x81db9a40` (game-cpu.md, eleventh session: 4.1 % of the player's cloth root, one
call a skinning, 3.3 skinnings a root) that carries half of its time: **a batch of 4x4 matrix products**. Arguments: x0 a post matrix
(64 bytes: four rows of four floats), x1 a palette of 64-byte matrices, x2 an array of 16-bit palette indices, x3 the matrices to skin
(64 bytes each), w4 the count (bits 4 to 19 the groups of sixteen, bits 0 to 3 the rest), x5 the output (64 bytes a matrix).

### 39.1 What it does

For each matrix M (rows M0 .. M3) with palette index k: R = M * P_k, then S = R * Post, and S is stored. The product of two matrices
here is the affine one: the left matrix's fourth column is not read (taken as 0, 0, 0, 1), so with the right matrix's rows B0 .. B3 a
row `a` of the left gives, lane by lane (every lane of the row is computed, the fourth included):

- rows 0 to 2: `(B0 a.x + B1 a.y) + B2 a.z`;
- row 3: `((B3 + B0 a.x) + B1 a.y) + B2 a.z`.

Every operation is a single-precision product or sum with its own rounding (no fused multiply-add); the sums are the translation's
own, in this order. **Both bodies compute this**: the sixteen-matrix body (an unrolled group of sixteen whose input loads all come
before any of its stores, the intermediate rows spilled to a 3 KB frame) and the one-at-a-time tail for the count mod 16. This was
established by evaluating the lifted text of the group body symbolically (a local script, not in the repository: every output
row of the sixteen matrices reduced to the formula above, commutativity of the sums aside, 64 rows of 64 equal) and by reading the
tail, and the replay check (39.3) is the proof against the instruction stream itself. The function restores d8 .. d15 from its
frame (their upper halves come back zero) and leaves every other register scratch.

### 39.2 The native form

`hl::math::skin_apply` (`hl/math/Skin.h`, `engine/native/src/math/Skin.cpp`): the inputs checked clean once per matrix
(`Block::chk`: finite and, under FZ, not subnormal), the products and sums on the clean operations (`mulc`, `addc`: a result must be
a normal number above the smallest normal or an exact zero of a zero operand; the sums finite and, under FZ, normal or zero), one
mask tested at the end. The products go to a thread-local plan and are copied to the output after the mask is tested, so a declined
call writes nothing and the call in place (the output is the input, as the guest's order allows) is the same. Declined for an output
that overlaps the palette's used part, the post matrix, the index array or the input at an offset (the guest's order would show it),
and for any value the fast path does not take; the translation then runs. The driver (`hl_math.c`, `run_skin`, gate of `0x81cdff40`)
declines an FPCR with a bit but FZ and a count of zero, marks the output written (`HOS_WRITTEN`: the matrices go to the GPU), sets the
upper halves of d8 .. d15 and the inexact flag. `HL_MATH_SKIN=0` makes the gate decline every call (A / B inside one build).

### 39.3 The check

`HL_MATH_CHECK=1 HL_MATH_UNITS=skin`: the native kernel runs on the entry state, the input matrices are put back (the call may be in place), the translation runs for real, both outputs are compared byte for byte, with the FPSR (the check ORs the inexact flag in on both sides). Build jb10a (the kernel as committed) and jb10d (the same kernel plus diagnostics), the four scenes with their saves, runs of 100 s, `map:` lines confirmed, draws a frame those of play:

| scene (map) | calls | compared | mismatches | FPSR differs |
|---|---:|---:|---:|---:|
| Market (market-spin, market-mid: Market_Child), jb10a | 292,738 | 285,305 | 0 | 0 |
| Kakariko (castle-move, kakariko-village: KakarikoVillage_Child), jb10a | 186,363 | 177,940 | 0 | 0 |
| Kokiri village (kokiri-idle, kokiri-village: KokiriForest_Child), jb10a | 161,255 | 153,373 | 0 | 0 |
| Hyrule Field (hyrule-walk, hyrule-field: HyruleField_Child), jb10a | 172,294 | 164,946 | 0 | 0 |

812,650 calls, 781,564 compared, **0 mismatches, 0 FPSR differences**. The calls not compared (4 %) are those the kernel declines (39.4); the groups of sixteen and the tail were both exercised (calls of 1 to 63 matrices, 9 a call on average, none above 63). The gate is installed: the mkg log of build jb10a says `f_81cdff40 in code_hot_7.c: gated` (the hash is the one of a build made here, with the repository's hot list and profile and `-Lift`), and counts 48 `NOT gated` lines, the number the brief expects (they name other functions' gates, among them the cloth timers' and several units' copies in `code_hot.c`; this session added none).

### 39.4 The cost, the declined calls, what was tried

**Cost** (HL_MATH_TIME, Market, build jb10a, three runs a side interleaved A B A B A B on one slot lease; A is `HL_MATH_SKIN=0`, the gate declines every call, B the default; ticks a call of the whole gate including the translation for what is declined): A **6,352 / 6,044 / 6,209** (median 6,209; 9.2 matrices a call, 674 ticks a matrix), B **3,268 / 3,182 / 3,081** (median 3,182): **0.51**. The calls the unit answers cost 2,911 / 2,793 / 2,726 (about 300 a matrix: 196 a matrix for the calls of 32 to 63); by size (run 1): 1 to 3 matrices 1,908 against 2,194 translated, 4 to 7 2,164 against 3,141, 8 to 15 3,082 against 4,178, 16 to 31 5,698 against 38,615, 32 to 63 8,011 against 28,827. A small call is dominated by the first touch of memory, which both sides pay.

**What it declines** (4.9 % of the calls, 16,400 a run of 335,000, at about 10,000 ticks each: the attempt then the translation): the first values the diagnostic names are a rotation whose row 0 holds a result near 1e-15 (a cosine that did not come out as zero); its products with the palette's small entries fall below the smallest normal number, which the kernel does not take (the translation flushes them to zero under FZ and raises UFC, on its slow path, hence the 10,000). **Tried and not kept, measured**: the flush done natively on the SIMD form (build jb10c: every call exact on 873,507 replayed calls of the four scenes, 0 declined, 0 mismatches, 0 FPSR differences with UFC) costs **10,170 ticks a call** (1,104 a matrix: a micro-benchmark gives 247 ns a matrix against 33 ns for the form without the flush, the selects and flags of every operation), and the same rule as scalar code is no cheaper than the translation (346 ns a matrix on the tiny calls): so the unit declines those calls as the committed form does; the 5 % of calls cost what they cost translated. Taking them natively and cheaply would need the flush to be decided once per block (declare the tiny operands, not each result), a different kernel.

Native by default (`validated = 1`): exact on 0.81 M compared calls and 0.51 of the translation's ticks.

## 40. Collide mode 1's push loops on the clean operations (unit `collide1`, stream JOBS11)

Section 37's two push loops (the edge family and the segment family) ran every operation as a plain `Block` operation that carries NaN
lanes. They now run, first, on the **clean operations** of section 26 (`addc`, `subc`, `mulc`, and a new `rsqrtsc` in `hl/math/Vec.h`
for the reciprocal square root step), the plain form staying as the exact fallback (`collide1_apply`, `Collide1.cpp`: `fast_apply`
first, then the plain form when it is not taken; `HL_MATH_COLLIDE1_PLAIN=1` takes only the plain form, for A / B).

**40.1 What the fourth lane is (measured, and a correction).** The particle's fourth lane is **not** always a quiet NaN: on the four
scenes it is the number 1.0 for most particles (in Kokiri village every candidate of a 60-second run: word `3f800000`) and a quiet NaN for
a few. Section 37's wording ("the particles' NaN fourth lane") was true of some particles only. The plain form's lane masks were
chosen so that both kinds are right. The clean form takes the candidate by its fourth lane's class, one candidate at a time:

* **W (live)**: the candidate's and its neighbours' fourth lanes are finite. Every operation is tested on all four lanes where the plain
  form tests four (the guest computes the fourth lane for real, and in the segment family it changes with each push), on lanes 0 to 2 elsewhere,
  with the same masks as the plain form's; the operands are checked clean once when they come in (`chk`: finite, not subnormal under FZ).
  The dot product's second compare lane (the guest's FCMGT on lanes 0 and 1) holds a finite value: it is tested like the first, and no
  invalid-operation flag is raised.
* **N (NaN)**: the candidate's fourth lane is a quiet NaN, whatever its payload and sign, and its neighbours' are not signalling NaNs
  (finite, infinite or quiet). Every operation on that lane returns the candidate's own NaN: Arm gives the first operand's NaN when it
  is quiet (and nothing is raised by a quiet NaN), and the candidate's value is the first operand of every operation that makes its new
  value (`u = P[a] - p`, `X = p + ...`, `X - C`, `p - ...`), so the lane is the candidate's own word after any number of pushes, bit for
  bit. The lane is therefore not computed at all (the lane mask of its operations drops it, the capsule's closest point keeps its four lanes tested: they
  are finite numbers the guest rounds like the others), and the edge family's second compare lane, which holds that NaN, raises the
  invalid-operation flag at every push (as the plain form's lane test did).
* Any other mix (a NaN or an infinity among the neighbours of a live candidate: its lane would take the neighbour's payload in the segment family;
  a signalling NaN anywhere, which the guest would raise the invalid-operation flag for; an infinite lane) ends the attempt, the particles are put
  back and the plain form runs, which then decides as before. The same for any value a clean operation gives up on. A call's candidate loop is
  also cheaper: the undo log keeps one entry a candidate and family instead of one a push, and the changed list is made with a bit set.

**40.2 Proof.** (a) The committed test (`math_test.cpp`, `cloth_collide1_clean_form`, no local file): 9,000 random calls whose fourth lanes
take every class (quiet NaNs of other payloads and signs, signalling NaNs, finite numbers, infinities), whose other lanes, weights, radius
and capsule fourth lanes now and then hold a special value, in both FZ modes: **the clean form and the plain form answer the same cases with
the same bytes, FPSR bits, push counts and changed lists (0 differences; clean form answered 2,876 calls, 11,837 pushes, by the kind of fourth
lanes 755 / 770 / 760 quiet-NaN calls and 261 / 219 / 106 live ones); a quiet NaN's word is unchanged, payload and sign included**. The plain form is the one the replay check validated
against the guest's instruction stream (section 37) and the existing `cloth_collide1` scalar twin still passes. (b) The replay check
(`HL_MATH_CHECK=1 HL_MATH_UNITS=collide1`, build jb11c: the native pass first on the entry state, the particles put back, the translation
run, particles, FPSR and the allocator compared), the four scenes with their saves, maps confirmed, draws a frame those of play (2,300 / 3,700 / 1,630 /
1,590): Market (`market-spin`, `market-mid`: Market_Child) **121,889** calls compared, Kakariko (`castle-move`, `kakariko-village`: KakarikoVillage_Child)
**207,642**, Kokiri village (`kokiri-idle`, `kokiri-village`: KokiriForest_Child) **331,107**, Hyrule Field (`hyrule-walk`, `hyrule-field`: HyruleField_Child)
**308,964**: **0 mismatches, 0 FPSR differences, nothing declined**; the clean form answered 121,859 / 207,630 / 331,089 / 308,960 of them (the rest: a
live candidate with a NaN neighbour, 30 / 12 / 18 / 4, taken by the plain form).

**40.3 Cost** (HL_MATH_TIME=1, Market, build jb11c, three runs a side interleaved A B A B A B on one slot lease, 2,227 to 2,338 draws a frame: play; A
`HL_MATH_COLLIDE1_PLAIN=1`, B the default): a mode 1 call **9,611 / 9,807 / 9,769 -> 6,433 / 6,402 / 6,505 ticks (medians 9,769 -> 6,433: 0.66, lower in every pair)**;
the driver's loops part **7,959 / 8,146 / 8,030 -> 4,794 / 4,770 / 4,874 (0.60)**; the other parts did not move (candidate scan about 200, end points 327,
set-up 81, candidate box 375, key 38, map look-up and argument block 90, guest allocations and frees 395 ticks, 36.2 candidates a call). Where the 8,000 went (measured in a standalone
loop on warm data, the same sources): the undo log (a vector push a push) is under 3 % of the plain loops; the guest's allocations are the driver's own 395 ticks, outside
the loops; the rest is the per-sample arithmetic, a dependent chain of about twenty block operations each with its NaN, subnormal and finite tests: on the clean operations the standalone loop
costs 0.48 of the plain form's ticks, in the game 0.60 of the loops (the data is cold there). About 232,000 such calls a Market run: 3,300 ticks saved each, about 0.77 G ticks a run.
**Native by default** (the clean form is the default path; `HL_MATH_COLLIDE1_PLAIN=1` gives the plain form back).
