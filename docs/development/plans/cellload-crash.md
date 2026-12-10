# cellload-crash: the guest flight crash in the land blend pass

Lead `cellcrash`, 2026-12-10, branch `fix/cellload-crash` (feat/render-camera d5ee11ec4a plus the 1080p lab config),
worktree `org-port-worktrees/wt-a`. Ids are Address Library ids, SE / AE; addresses are AE 1.6.1170 image addresses.

## The crash

Run `1210-140308-guestmenu-guest-flight-mem-gm-fm3-aff2` (guest, flight-mem, `run.affinity=2`), 114 s after launch. Crash
Logger's names are wrong for most frames; read with the AE executable:

| Frame | Id | What |
|---|---|---|
| 0 | AE 18789 +0x162 | `TESObjectLAND::SetupDistantLandBlending`: `mov rax,[rcx]`, rcx = the quadrant node's first child, 0 because the node has no children (`freeIdx` at +0x122 is 0 and the code then calls through a null pointer) |
| 1 | swf `CallHook<29>` | SceneWriterFramework's `SWF_HOOK_LAND_BLEND_PARAMS` detour on AE 18789, passing through |
| 2 | AE 13414 +0x6A | `TES::InitDistantTextureBlending`: walks TES's grid of attached cells and calls 18789 for each land with loaded data |
| 3 | AE 31915 +0xEE | `BGSTerrainManager::ProcessQueuedSwaps`: after a LOD swap completes, calls 13414 |
| 4 | LodGates.cpp:985 | DCLF's `LodDrain` detour on 31915: `DrainHead()` (DCLF's gate bookkeeping), then the engine's drain |
| 5 | AE 31802 +0x39D | `BGSTerrainManager::Update`, under its recursive lock (AE 402330 / SE 516179, `0x14315b8c8`) |
| 6 | AE 39102 +0x62 | the engine's "Partial Terrain Manager Update" job, in list 1 ("Main update cells"), on a CS host thread |

RAX at the fault is the quadrant node (`BSMultiBoundNode`, already parented into the scene under ObjectLODRoot). R13 is the
land, `0000A07D`; cell `0000907D` sits on the stack. Tamriel's land ids run 0x1000 above their cells' (the repro below caught
land `0000A14B` of cell `0000914B`), so it is that land's cell. VRAM Budget had unloaded `0000907D` from the exterior
buffer 350 ms before, so the grid had to load it again on the main thread when the flight reached it.

DCLF hands the engine nothing here. `DrainHead` only releases DCLF's own gates; the drain, the blend pass and the job are the
engine's own, on the thread the engine gives them (list 1 runs on a job thread in vanilla too).

## Cause

`TESObjectLAND::AttachQuadMeshes` (SE 18334 / AE 18750) stores each quadrant node in the land's loaded data
(`loadedData->mesh[q]`) before it builds the quadrant's geometry (`CreateQuadGeometry`, four builds per quadrant without
the Land Quad Build Fix) and gives the node its child (`SetAt(0, geometry)`, vfunc 0x3C). Between the two, the node is
reachable and has no children.

`TES::LoadGridCell` (AE 13427, `0x1401a5790`) puts a cell into TES's grid (`GridCellArray` set and attach) and only
then loads its land: `LoadVertices(land, true, true)` -> `AttachQuadMeshes`. It runs on the main thread inside the TES grid
update (AE 13288, at Main::Update +0x825, and from Main::UpdatePlayer on a cell change).

Main::Update starts the frame jobs at +0x29F, so list 1, with the Partial Terrain Manager Update, runs beside everything the
main thread does until its wait at +0x8B3, the grid update included. When a swap completes, the job's
`InitDistantTextureBlending` walks the grid's lands. `SetupDistantLandBlending` skips a null quadrant node but reads a stored
node's first child without a check. So a grid land the main thread is attaching at that moment faults the job.

The race is the engine's, but vanilla rarely opens it: the cells a flight enters are normally preloaded by the exterior cell
loader (IO threads, outside the grid), so `LoadVertices` finds the quadrant nodes set and does not attach again. Two things
made it likely in this run:

- VRAM Budget was over its threshold for the whole flight (4K, 7.6 of 7.2 GB) and unloaded the oldest buffered exterior
  cells every 1.2 s, the same cells again and again. The crashing land's cell was among them 350 ms before, so the grid
  loaded it on the main thread, land attach included.
- Two CPUs. The job runs later and longer beside the grid update.

At the lab's normal flight speed (2500 units/s) the exterior cell loader keeps ahead even with VRAM Budget unloading: in a
whole seed-1 flight every one of about 1000 land attaches after the first load ran on the IO threads (preloads), none on
the main thread, and the race never opened. Flying at 8000 units/s outruns the preloads, and the grid then loads 10 to 60
cells on the main thread per flight.

## Fix

`LandAttachLockFix` (src/EngineFixes): a detour on `AttachQuadMeshes` that holds the terrain manager's recursive lock
around the attach when the land's cell is in TES's grid. The terrain update holds the same lock from before its swaps to
after the drain, so the blend pass and the attach exclude each other, and the engine's own lock is the one that guards
the terrain manager's work against the main thread's grid changes (DCLF's LOD gates already use it the same way). Lands
of cells outside the grid (the cell loader's preloads on IO threads) attach without the lock: the walk never sees them,
and an IO thread waiting on a lock the main thread holds could deadlock against main waiting for IO. The first 16 waits
are logged (`[Engine Fixes] Land Attach Lock: land ... waited ... ms for the terrain manager update`).

Decisions (user away):

- Lock, not a null check in the blend pass. A null check would skip the land's distant blend setup and leave the race.
- The lock is held only for grid lands. The window is the attach of a land the walk can reach; that is a grid land.
- VRAM Budget's thrash (unloading cells the flight re-enters) is a separate cost, not this crash's cause; noted below.

## Evidence

Probe builds (not committed) on stage `cellcrash-probe`, guest, `run.affinity=2`, 1080p, VRAM Budget at 50%:

- Probes v1 and v2 (no fault injection; flag a walk that overlaps a grid land attach, or an attach while another thread
  holds the terrain lock), seeds 1-4 at 2500 units/s: no overlap. Probe v2's seed 4 crashed elsewhere (the Garbage job,
  see the open-defects entry); not this defect.
- Probe v4: a 15 ms sleep in each land's first quadrant build (widening the window), and each walk first checks every grid
  land for a stored quadrant node without children (logs it and skips the walk). Seed 1 at 2500 units/s
  (`cc-probe4-g-s1`): 1000 land attaches, 25 on the main thread (all at the first load), 866 walks, 0 found. Seed 1 at
  8000 units/s (`1210-153331-cellcrash-probe-guest-cellfast-s1-cc-probe4-fast-s1`): 47 main-thread grid attaches, 146
  walks, and the crash's state caught once: "walk on thread 37068: grid land 0000A14B (cell 0000914B) quadrant 0 has no
  children; attaching now: [thread 6720 land 0000A14B grid at entry true]". Thread 6720 is the main thread; quadrant 0,
  as in the crash (R14 = 0).
- Probe v5: v4 plus this fix's lock. Seeds 1 and 2 at 8000 units/s (`cc-probe5-fast-s1`, `cc-probe5-fast-s2`): 35 and
  86 main-thread grid attaches, 282 and 268 walks, 0 found; in seed 2 three attaches waited 6.6-15.4 ms for the
  terrain update.

Final build, stage `cellcrash`, `run.affinity=2`, `configs/cellload.toml` (8000 units/s):

| Run | Result | Lock waits |
|---|---|---|
| `1210-154019-cellcrash-guest-cellload-cc-fix-g-s1` (seed 1) | passed | 1 (10.0 ms) |
| `1210-154701-cellcrash-guest-cellfast-s2-cc-fix-g-s2` (seed 2) | passed | 3 (0.4-8.9 ms) |
| `1210-154019-cellcrash-native-vulkan-cellload-cc-fix-nvk-s1` (seed 1) | passed | 1 (37.5 ms) |
| `1210-154853-cellcrash-native-vulkan-cellfast-s2-cc-fix-nvk-s2` (seed 2) | passed | 0 |

Each wait is a main-thread grid land attach that started while the terrain update held its lock: without the fix, the
update's walk could have reached that land mid-attach. The waits cost the main thread up to 37 ms once a flight, at a
synchronous grid load that already takes longer than that.

## Side check: native exit at a load start with two CPUs

Run `1210-140238-guestmenu-native-vulkan-quick-gm-nvk-quick-aff2` ended silently at a load start with RTSS's Vulkan layer
loaded. Three repeats with the current base.toml (RTSS's layer left out), `native-vulkan+quick --set run.affinity=2` on
stage `guestmenu` (the same CS code): `1210-143247-...-cc-nvkq-aff2-1`, `1210-143409-...-aff2-2`, `1210-143537-...-aff2-3`
all passed, loads included. Not reproduced: consistent with the overlay layer.

## What is left

- VRAM Budget at 4K in the lab unloads the cells the flight is about to enter, every 1.2 s, and the usage never drops
  (7834 -> 7659 MiB over 17 steps). Those cells then load synchronously on the main thread. Worth a look by whoever owns
  VRAM Budget: skip cells near the player's heading, or stop once steps stop paying.
- Other readers of the grid's lands on job threads were not audited.
