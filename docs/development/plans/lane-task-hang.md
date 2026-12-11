# lane-task-hang: the main thread's spin in an engine task wait under the grid update

Lead `lanehang`, 2026-12-11, branch `fix/lane-task-hang` (feat/render-camera 0b6cfaeba4), worktree `org-port-worktrees/wt-a`.
Ids are Address Library ids, AE 1.6.1170; addresses are AE image addresses. The stack text's Ghidra labels
(`TESForm::sub_140192370`, `BGSFootstep::ReadFromFileStream_1402C1580`, ...) are offset into the wrong functions; the names
below come from the unpacked executable's `.pdata`, Address Library, RTTI and the Ghidra project.

## The hang

Run `1211-115946-streamcompact-native-d3d12-sc-defrag-sc-off-d12` (native D3D12, `vram-defrag`'s flight at 9000 units a
second, 52 cells in 20 s, CPUs saturated by four games for 20 s). Minidump and stacks
`CommunityShaders-Kill-20261211-120648-24136.*` in the run.

### The main thread (tid 2276)

| Frame | Id | What |
|---|---|---|
| 0 | AE 75637 +0xC1 | IOManager's wait for a task (`FUN_140dfda30`): spins on the task's state word `[task+0xC]` |
| 1 | AE 13090 +0xB2 | ModelLoader (global AE 400332): take a reference's queued load out of its pending map and wait for it |
| 2 | AE 13059 +0x3E9 | ModelLoader: the detaching cell's queued references |
| 3 | AE 19130 +0xA9 | `TESObjectCELL::Detach` |
| 4-7 | AE 15955, 15942, 15941, 15954 | `GridCellArray::Detach`, `GridArray::Shift`, `GridArray::SetCenter`, `GridCellArray::SetCenter` |
| 8 | AE 13288 +0x816 | `TES::UpdateGridCells` |
| 9 | CS `LaneCall<8>` | the lane's thunk on Main::Update's grid update call (AE 36564 +0x825); it only calls through |
| 10 | AE 36564 +0x82A | Main::Update |

The task (`rbx` = `0x1C98FB8E200`) is a `QueuedCharacter` (vtable RTTI), the queued 3D load of a Character at
`0x1C91B15B700` (its model path `Actors\Canine\WolfProject.hkx` is in the task). Its owner (`rsi`) is the `IOManager`.
AE 75637's states, from its switch: 0 and 1 not started (the waiter claims it with 6 and runs it itself; for 1 it first takes
it out of the IOManager's queue, AE 75634), 5 run by the background thread (claims it with 6 and finishes it), 2-4 in
progress elsewhere (calls the IOManager's help at `+0x40`, pause, retry), 6 claimed. Slot `+0x18` of the task's vtable
(AE 75761) is the finish, called with the state it was claimed from. The task's word was
**3**: `BackgroundProcessThread::Func2` (AE 13049, the ModelLoader's background thread) sets 3 when it starts a task's `Run`
and 5 when it ends. So the task was running on that thread, not lost.

### The background loader thread (tid 29860) was not idle

The stack report read it as idle (`SleepEx`), but it is the thread running the task, inside the task:

| Frame | Id | What |
|---|---|---|
| 0-2 | | `SleepEx` |
| 3 | AE 13663 +0x8A | `BSSpinLock::Lock`, in its Sleep loop (the try counter is past 10000: `Sleep(1)` each try) |
| 4 | AE 19069 +0x52 | per cell: locks `cell+0x120` (`TESObjectCELL::spinLock`) and walks the cell's navmesh infos |
| 5 | AE 20554 +0x590 | walks the cells around a point: each from the worldspace's `cellMap` (`+0x58`), read without a lock |
| 6-11 | AE 28501, 28500, 29262, 29254, 39111, 39112 | the navmesh info search around the actor |
| 12-16 | AE 37986, 32894, 20103, 19727, 37177 | `TESObjectREFR::Load3D`, `Actor::Load3D` |
| 17-18 | AE 13019, 13108 | `QueuedReference::RunLoad3D`, the `QueuedCharacter`'s run |
| 19-20 | AE 13049, AE 70015 | `BackgroundProcessThread::Func2`, the thread entry |

The lock it waits on is `rdi` = `0x1C9A398C520`, so the cell is `0x1C9A398C400`. That memory is no longer a cell: its first
qword is `BSLightingShaderProperty`'s vtable, its refcount is 5, and the "lock" words are `0x3F333333 0x3F4CCCCD` (floats
0.7, 0.8). The count word never becomes 0, so the loader spins for ever, its task stays in state 3, and the main thread's wait
for that task never ends. Every other thread was idle: nothing else depended on them.

### What frees a cell under the loader

`TES::UpdateGridCells` (AE 13288) purges cells from the cell buffer through AE 13721 (cell unload: `TESObjectCELL::Detach`,
then the cell's data), which calls AE 20461: a cell whose last file is a master leaves the worldspace's `cellMap` (AE 20508,
under the map's global spin lock `0x143137840`) and is deleted (vtable slot 0). The loader's lookups of that map (AE 13641's
pattern inside AE 20554) take no lock, and the loader holds the cell pointer across `BSSpinLock::Lock`. The allocator (Engine Fixes'
tbbmalloc is loaded) gave the freed 0x148-byte block to a shader property, most likely the main thread's next allocation of
that size class for the cells it is attaching, which wrote over the lock.

The engine's own guard against the background thread is the IOManager's pause callbacks (`IOManager+0x118` / `+0x120`, set to
AE 13120 / 13121: wait for and hold the background thread's semaphore, which it holds across each task). AE 13288 calls them
(AE 75712 / 75713) only around its whole-grid reload, not around the incremental shift and buffer purge. So a vanilla
incremental grid update deletes cells beside the background loader's navmesh walk: the race is the engine's.

### The lane's part

None found. `LaneCall<8>` is the lane's thunk on the grid update call; on a lane pass it calls the engine's function in its
vanilla place (the tail was joined at the pass's start, so no tail job runs beside it), and on a main-only pass it skips it.
The lane does not park, gate or hold the background loader, the IOManager or the ModelLoader, and the loader's task was not
lost or reordered: it was running, stuck on freed memory. What raises the rate is the flight: at 9000 units a second the grid
shifts and purges cells about twice a second while actors near the trailing edge are still loading, and four games on 16 CPUs
stretch the loader's window between reading a cell pointer and locking it.

## Repro

A diagnostic probe (uncommitted: `org-port-worktrees/_notes/lanehang/cell-race-probe.patch`, config `cellrace150.toml`
beside it) widens the race and catches it without hanging. `CS_TEST_CELL_RACE=<ms>`, AE 1.6.1170 only:

- On the six per-cell calls in AE 20554 (+0xDA, +0x213, +0x340, +0x463, +0x590, +0x5ED), on the ModelLoader's background
  thread (thread id at `[[AE 400332]+0xB0]+0x40`): sleep `<ms>` between the `cellMap` read and the cell's lock, then check the
  cell's vtable. A cell that is no longer a cell is logged and skipped (the walk goes on, as for an empty cell).
- On UnloadCell's call of AE 20461 (AE 13721 +0x207): record each cell it deletes (its vtable is gone after the call).

`vram-defrag`'s flight (seed 1, 9000 units a second, 20 s, then exit), native D3D12:

| Window | Lane | Loader cell walks | Cells the grid deleted | Stale cells (of them deleted by the grid) |
|---|---|---|---|---|
| 3 ms | decoupled | 569 | 103 | 0 |
| 30 ms | decoupled | 408 | 103 | 1 (1): freed block, lock words 0 0 |
| 30 ms | lockstep | 363 | 103 | 0 |
| 150 ms | decoupled | 213 | 103 | 1 (1): freed block, lock words 0 0 |
| 150 ms | lockstep | 200 | 103 | 1 (1): **`BSLightingShaderProperty` (vtable `SkyrimSE+0x1AB5938`), lock words `3F333333 3F4CCCCD`** |

The lockstep catch is the hang's own signature, byte for byte: without the probe's skip, the loader would spin on those
words for ever. Every stale cell was one the grid's UnloadCell had just deleted. A freed block that is not yet reused has a
zero lock, so the loader would take the "lock" and walk a freed navmesh array instead (a crash or garbage, not a hang).
The rate is about one per flight at a 30-150 ms window and was 0 at 3 ms, so the unwidened race is rare, as seen (once). It
happens in lockstep, so the lane's split is not needed for it. Native Vulkan and guest were not run: nothing on the path
depends on the graph mode.

Runs kept: `1211-124251-lanehang-native-d3d12-cellrace150-lanehang-race150-decoupled`,
`1211-124359-lanehang-native-d3d12-cellrace150-lanehang-race150-lockstep`.

## Fix

None built. The race is between an engine thread (the ModelLoader's background loader) and engine code on the main thread
(the grid update's cell purge), with no CS or DCLF frame between them. The general fixes all add or move engine
synchronisation:

1. Pause the background loader around the purge (AE 75712 / 75713 around AE 13288's buffer purge, as the engine does around a
   whole-grid reload). Correct, but a new wait on the main thread for the loader's task in flight (a model load can take
   milliseconds), which the lab rules forbid.
2. Defer the cell's free: let AE 20461 unlink the cell and run its destructor, but keep its memory until the loader has
   finished the task in flight when the cell left the map (an epoch: the loader's task counter, polled without waiting at
   the next pass). No wait and no lock, but the destructor frees the cell's navmesh array, which the loader would then walk
   under a lock in dead memory; deferring the whole delete instead leaves a dead form in the form map that a later
   `LoadCell` of the same coordinates would collide with. Either needs a careful read of the cell destructor first.

Neither is a lane redesign; both are engine-lifetime patches that belong with Engine Fixes-style fixes, not the lane. Next
step if it recurs: option 2 with the destructor read.

The destructor read and the plan for option 2 are in [cell-free-defer.md](cell-free-defer.md). The per-cell walk iterates the
cell's references, not its navmeshes, and the destructor already releases them under the cell lock, so the plan runs the
destructor at once and defers only the free of the cell's block (and its exterior data). That leaves no dead form behind.
