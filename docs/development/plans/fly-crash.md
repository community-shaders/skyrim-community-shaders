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

## Recurrence after 489: freed current zones (flycrash2)

Lead `flycrash2`, 2026-12-10, branch `fix/flycrash2` (feat/render-camera 4005599438), worktree `org-port-worktrees/cellfly`,
stage `flycrash2`. memflight's native Vulkan flight `1210-123217-mfprobe-...-mf-vkp3` crashed with the same stack about 50 s in.
The fault reads the water phantom's zones (`75852`'s first argument): that pointer held a `BSXFlags` (its vtable, `R14`), so the
memory had been freed and reused. The zones are an `ExtraWaterData`'s current array (`BSCurrent::ActionArray`, 0x18 bytes,
`ExtraWaterData +0x20`), which the water phantom's node in BGSWaterCollisionManager's list keeps at `+0x38` (a `bshkAutoWater`'s
is its cell's array, set by AE 32113 from AE 19736). Nothing clears that pointer.

### Probe and repro

A diagnostic build (not committed) detoured `ExtraWaterData`'s destructor (AE
12827), the array's buffer free (AE 75844) and the water update (AE 32089). It logged every free of an array a listed node
points at, and every walk that met such a node while it was active. It also slept 4 ms on the tail before the walk, to make a
race more likely; that turned out not to matter.

| Run | Mode, seed | Result | Arrays freed while a listed node pointed at them (active) | Walks over a freed array |
|---|---|---|---|---|
| `fc2-r1` | native Vulkan, 1 | **crashed**, same stack | (no exit report) | (no exit report) |
| `fc2-r3` | native Vulkan, 1 | passed | 20 (2) | 630 |
| `fc2-r4s3` | native Vulkan, 3 | **crashed**, same stack, 1 s after an active node's array was freed | - | 21 logged before the crash |
| `fc2-g1` | guest, 1 | passed | 8 (0) | 0 |
| `fc2-g3` | guest, 3 | passed | 20 (4) | 4 |
| `fc2-nb3` | native Vulkan, 3, 489's batch deferral off, walk at the join | passed | 58 (10) | 3,919 |

(`fc2-r2`, native Vulkan seed 2, passed and was deleted.) So 2 of 4 native flights of the probe build (the base's behaviour, with logging and the delay) crashed. Every free was on the
main thread, from TES's exterior buffer purge in Main::Update (+0xAB2: AE 13369, 13721, 20461, the cell's destructor 18877,
`ExtraDataList` 11587, `ExtraWaterData` 12305/12827), or the same purge from the IO job at the join. **No tail was outstanding
at any free.** A cell left the buffer and was destroyed while the phantom of a water reference in it was still in the world,
listed and active, and later walks read the freed array until the phantom left the world. This is an engine bug: guest has it
too, for a few frames. Native keeps the phantom in the world for up to seconds (the reference's 3D goes later), so far more walks
read freed memory, and one of them meets a reused allocation.

Ruled out: the tail race. The frees all happened with no tail outstanding, and the walk run on the main thread at the join
(`fc2-nb3`) still met freed arrays. 489's open batch is ruled out too (`fc2-nb3` has it off and still lingers).

### Fix

- `WaterCurrentsDelete` (`Simulation/LaneTail.cpp`): `ExtraWaterData`'s deleting destructor (vtable slot 0, through CommonLib's
  `VTABLE_ExtraWaterData`) clears every listed node (`BGSWaterCollisionManager`'s list head, SE 516218 / AE 402382, next at
  `+0x28`) whose `+0x38` is the array it frees. The walk (AE 32092) already skips a node without zones. Installed in every
  mode and runtime the lane supports (SE checked by the setter's bytes: the same `+0x38` and `+0x168`).
- `WaterCollisions`: in an async step the tail leaves the water update (SE 31305 / AE 32089) to the join. The join runs it on
  the main thread after the batch ends (`RunOwedWaterCollisions`), with the lane step's delta and frame globals. That makes
  the walk serial with every main-thread world change: adds and removes, the batch flush, Player3D, frees like this one. It
  covers all writers at once, so no per-caller rule is needed. It is also what makes the null in the guard safe without a
  lock.

Decisions taken without the user:

- Clear the pointer rather than keep the array alive or remove the phantom: the engine already treats a node without zones as
  "no currents", and the phantom's cell is gone.
- Lists 5-7 (actor AI on the tail) see the water state (submersion, the in-water flag) of the step before, at most one lane step
  old, the same lag as 489's adds.
- 489's batch deferral stays. With the walk at the join it no longer guards the walk, but it is proven and harmless. Removing it
  is a separate change.

### Evidence

The final build (no probe, no delay). The exit report's tail line counts `water collision updates put off`. Its own line,
`[Lane] water phantoms cleared of a freed current array`, prints in every mode. The runs before `fc2-v1c` were at 4K.

| Run | Mode, seed | Result | Cleared | Join wait / work | Fade track |
|---|---|---|---|---|---|
| `fc2-v1b` | native Vulkan, 1 | passed | 12 | 1.12 / 1.00 ms | 0 flicker |
| `fc2-v2b` | native Vulkan, 2 | passed | 9 | 0.69 / 0.68 ms | 0 flicker |
| `fc2-v3` | native Vulkan, 3 | passed | 27 | 1.22 / 1.18 ms | 6 fade jumps (the accepted listing lag) |
| `fc2-v1c` | native Vulkan, 1, 1080p | passed | 9 | 1.43 / 1.07 ms | 2 fade jumps |
| `fc2-d1` | native D3D12, 1 | passed | 13 | 1.22 / 0.81 ms | 4 fade jumps |
| `fc2-d3c` | native D3D12, 3 | passed | 30 | 1.09 / 0.97 ms | 0 flicker |
| `fc2-gv3c` | guest, 3, 1080p | passed | 1 | (no tail) | 1 fade jump, 1 object dropped (guest's listing noise: 2 drops on the same seed before the fix, `fc2-g3`) |

The join's work was about 1.0 ms a join before the change (the repro build's 1.000 ms on seed 2). Every cleared node would
otherwise have been walked over a freed array. Lab noise during validation: one device loss during a load (`fc2-v1`), two boot
hangs in the RTSS/OBS Vulkan layers under the DLSS-G probe (`fc2-d3`, `fc2-v2`; the director's base.toml change keeps those
layers out), one D3D12 process that vanished at load start with no fault recorded (`fc2-d3b`), and one guest crash 5 frames after world-ready in
the Sky update (`fc2-gv3b`: ImprovedCameraSE's SkyUpdate hook, SkySync, AE 26229/26236, `NiLookAtInterpolator` on a null
target; not water, seen once). All were rerun.

## Left

- One fixed-candidate flight (`flycrash-f1`, the dropped grid-shift build) hung: the main thread in `ProcessQueuedLevelChecks`
  (Main::Update +0x7BE, AE 41294) held the queued level checks lock (0x14319c2a8) and spun on the player's cell lock (AE 19032),
  while the background loader (`BackgroundProcessThread`, a `QueuedReference` Load3D) spun on that level checks lock (AE 41343).
  No CS frame on either thread, and the lane pass had joined its tail. Not seen again in later runs. **Next:** on a repeat, check
  whether the loader holds the player's cell lock in vanilla's Load3D path too (an engine lock order).
- Main-thread world changes beside the rest of Cell animations (not the water update, which now runs at the join) still take the
  world's write lock directly. No crash outside the water update has been seen.
- Native keeps a water reference's phantom in the world for up to seconds after its cell left the buffer (guest: a few frames),
  so its buoyancy and in-water state outlive the cell. Harmless now that the walk skips its zones. **Next:** find what holds
  the reference's 3D (a native-side reference on its nodes) if stale water effects show up.
- 489's entry batch deferral is redundant for the water update now. It could be removed after a flight check.
