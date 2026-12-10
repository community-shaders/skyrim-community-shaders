# fly-crash: the Cell animations crash on the simulation lane's tail

Lead `flycrash`, 2026-12-10, branch `fix/fly-crash` (feat/render-camera 4707f5cd80, with the fp-arms and cell-flicker merges),
worktree `org-port-worktrees/cellfly`, stage `cellfly`. Ids are Address Library ids, SE / AE; addresses are AE 1.6.1170 image
addresses. Native Vulkan, decoupled lane (default), unless noted.

## The crash

Found by the cell-flicker lead on `cellfly` flights (cell-flicker.md, Stability): an access violation on a job thread in the
Cell animations job (AE 39067) on the tail. The stack, read with the AE executable and Address Library (Crash Logger's names
are wrong here):

| Frame | Id | What |
|---|---|---|
| 0 | AE 75852 +0x7A (or AE 75834 +0x3D) | an AABB overlap test on the water object's shape data (`[r15+rax*4]`, or `[rcx]` with rcx = -1) |
| 1 | AE 32120 +0x146 | one body in the water: reads the body's motion under the world's read lock, then tests it against the water |
| 2 | AE 32092 +0x18E | `BGSWaterCollisionManager::BGSWaterUpdateI`: walks the references in the water and their collidables |
| 3 | AE 32128 +0x1D5 | `BGSWaterCollisionManager::bshkAutoWater` update: takes the world lock for part of its work, lets it go before 32092 |
| 4 | AE 32089 +0xE9 | the water collision update: walks the manager's global object lists |
| 5 | AE 13291 +0x24C | the TES cell update, after the step and the managed nodes |
| 6 | AE 39067 +0xA7 | the Cell animations job, on the tail (CS's `TimedJob` and `Tail::CellAnimations` thunks) |

So the water collision update iterates arrays that the world owns (the water phantoms' overlap lists, the bodies in them)
outside the world's lock.

## Cause

Main::Update opens an add and remove batch at its entry (SE 35565 +0x73 / AE 36564 +0x8E, AE 77905) and ends it at +0x90 /
+0xAB (AE 77906). The end flushes the world's queued adds and removes (AE 77916-77920) under the world's write lock. In vanilla
that runs after the previous frame's frame-job wait, so never beside Cell animations. With the overlapped tail, every pass's
entry runs beside the tail, and the flush runs while the tail's Cell animations walks the water lists. Removing a body takes it
out of the water phantom's lists and frees what the walk holds; the walk reads freed memory.

Evidence (a diagnostic build, not committed, `FlyProbe`): detours on the water update (AE 32089), the writers of its global
list heads (AE 32084, 32087, 32091, 32109, 32110, 32115, 32123) and the flush (AE 77916), recording the thread running
Cell animations.

| Run | Water walks | List writes during a walk on another thread | World flushes on the main thread beside Cell animations |
|---|---|---|---|
| `flycrash-q1` | 9,769 | 0 | 51 |
| `flycrash-q2` | 9,666 | 0 | 70 |

Every flush beside Cell animations came from Main::Update's entry batch end (return address 0x140e88663, AE 77906 +0x33). The
list heads themselves are never written beside a walk; the flush changes what the listed water objects hold.

What was ruled out:

- The grid shift in `Main::UpdatePlayer` (SE 35578 +0x1BF / AE 36581 +0x201, the TES grid update on a cell change) beside the
  tail. A build that joined the tail before it counted 0 such joins over two flights: on these flights the player's cell change
  never met a running tail. That change was dropped.
- `cs.sim_lane=lockstep` was not run: the crash needs Cell animations beside a main pass, which only the overlapped tail
  (decoupled, native) gives; guest and d3d11 have no tail, and their flights passed (cell-flicker.md).

## Fix

`Lane::Tail::EntryBatchEnd` (`Simulation/LaneTail.cpp`): a call-site thunk on Main::Update's entry batch end. On the main
thread, while a tail is outstanding, the pass leaves the batch open and counts it owed; the join ends the owed batches
(`RunOwedBatchEnds`) after the deferred jobs, Sky, grass and Post reset, the place vanilla's flush has relative to the frame
jobs. While the batch is open the main thread's adds and removes queue (the engine's own batching, as during a grid attach).
The tail's step still flushes queued removes at its own start (AE 77851 +0x97), on the tail's thread, before Cell animations'
later work. The exit report's `[Lane] tail:` line counts `world batch ends put off` and `ended at a join`.

Decisions taken without the user:

- The batch is left open rather than the pass waiting for Cell animations: a wait at the pass entry is the hold havokasync
  reverted (588 of 600 passes waited). Leaving the batch open costs no wait.
- Adds the main thread makes beside a tail (Player3D's equips, attaches on a main-only pass) enter the world at the join, before
  the next lane step, instead of possibly in the running tail's step if it had not started yet. At most one lane step later.

## Evidence

Config `tools/cs-test/configs/flycrash.toml`: cellfly's seed-1 flight cut to three legs (through the crash region, cells (15,
11) to (18, 10) at about 52 s), no bursts, fade track on. Seed 2 is the same file with `random:2:3`. Runs `1210-*-flycrash-*`.

Before the fix (the base, plus the grid-shift join that never fired): `f1b` and `f1c` (native Vulkan) crashed at the same
place, the same stack as cell-flicker's (AE 75852 +0x7A, and 75834 +0x3D under 75852); `f1` hung (Left). Two flights of the
base build passed, so about half of these flights failed.

With the fix (lane in its default configuration, decoupled, async):

| Mode | Seed | Runs | Result | Batch ends put off / run | Join wait | Fade track flicker |
|---|---|---|---|---|---|---|
| native Vulkan | 1 | b1, b2, b3 (with the probe: 0 flushes beside Cell animations), v4 | 4 passed | 7,931-8,404 | 0.68-1.16 ms | 2, 0, 0, 1 (fade jumps) |
| native D3D12 | 1 | d1, d2 | 2 passed | 8,079-8,288 | 1.13-1.26 ms | 1, 0 (fade jumps) |
| native Vulkan | 2 | s2v | passed | 7,226 | 0.91 ms | 0 |
| native D3D12 | 2 | s2d | passed | 7,447 | 0.62 ms | 3 (fade jumps) |
| guest | 1 | g1 | passed | (no tail) | - | 0 |

The join wait is the base's (0.81 ms on the base flight). The fade track's only finds are fade jumps on actor skeletons, the
accepted listing lag (cell-flicker.md, Left); no state lost, drops or flashes, as before the fix. Several runs shared the CPUs
with up to five other games (the harness's saturation note).

## Left

- One fixed-candidate flight (`flycrash-f1`, the dropped grid-shift build) hung: the main thread in `ProcessQueuedLevelChecks`
  (Main::Update +0x7BE, AE 41294) held the queued level checks lock (0x14319c2a8) and spun on the player's cell lock (AE 19032),
  while the background loader (`BackgroundProcessThread`, a `QueuedReference` Load3D) spun on that level checks lock (AE 41343).
  No CS frame on either thread, and the lane pass had joined its tail. Not seen again in later runs. **Next:** on a repeat, check
  whether the loader holds the player's cell lock in vanilla's Load3D path too (an engine lock order).
- Other main-thread world changes beside Cell animations made with the batch closed (a pass whose tail is released later in it,
  e.g. Player3D after the lane pass's frame-job wait) still take the world's write lock directly. The probe saw only the entry
  flush beside the walk.
