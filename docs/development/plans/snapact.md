# snapact: the simulation publication's core and its actor family (phase 3, lead A)

Lead `snapact`, branch `fix/snap-actors` (org_integration a26dc3f5c), worktree `org-port-worktrees/snapact`. Spec:
[snapsim-design.md](snapsim-design.md) section 6, "Lead A: actors". Ids are Address Library ids, SE / AE.

## What was built

Everything is behind `CS_SIM_SNAPSHOT` (`cs.sim_snapshot`, default `off`: nothing hooked, every entry returns early) and
`CS_SIM_SNAPSHOT_FAMILIES` (`cs.sim_snapshot_families`, default all), registered in `SwitchRegistry.cpp` and `switches.json`.
`free` is fatal: it is not built (section 7 of the design, after leads B and C).

### The publication core: `src/Simulation/Publication.{h,cpp}`

- A `Step` holds one immutable table per family (`Step::Table<T>()`, `T::kFamily`), an `id` (lane steps sealed) and a `version`.
- A family registers `Hooks { take, beforeSeal, stats }`. `take(a_seal, step)` runs on the main thread and returns the family's
  table for the step, the previous pointer when nothing changed: at `Seal` (a_seal true) it merges the lane writers' records and
  the main thread's; at `Take` (a_seal false) only the main thread's. `beforeSeal` runs first at `Seal`, with the step's jobs done.
- `Seal()` runs in the lane's `SyncPoint` (the overlapped tail's join, or the frame-job wait of a lane pass; every update in
  lockstep). `Take()` runs in `Snapshot::Build` and is stored in `FrameSnapshot::sim`; `Newest()` for any thread.
- The `[SimPub]` line (every 10 s and at exit): steps sealed and the mean seal time, takes, steps made, and each family's counters.

**The interface for leads B and C** is the header comment of `Publication.h`: define a table type with `kFamily`, register
`Hooks` at install, publish into your own pending lists from the writers' threads, and read `snapshot.sim->Table<T>()`.
Records hold values and engine addresses only as keys. Lane writers must publish from the thread that wrote, after the write;
main-thread publishes are taken at the next `Take` (the actor family tells them apart with `FrameAnchors::IsMainThread`).

### The actor family (`Core/Gpu/WriterPublish.{h,cpp}`)

- **Publish points.** The per-actor world pass job's body (SE 40367 / AE 41381), detoured instead of the job (41446): the body
  also runs a ridden mount's pass (`FUN_140771520(handle, 1)` from the rider's body and from the player's 3D update), and skips a
  mount with a rider unless forced (`IsAMount` and `ExtraInteraction`, read as the body reads them). The player's 3D update (SE 39446
  / AE 40522) on its end: the main thread when decoupled, list 6 in lockstep. The sync point's republish (`beforeSeal`): actors whose
  3D root another caller updated (`NiAVObject::Update` on the root, SE 68900 / AE 70251, outside the two writers) and actors whose
  geometry FrameValues started drawing (`WriterPublish::Index`).
- **A record** (`ActorRecord`): for each geometry FrameValues draws under the actor (the move key index under the actor key), the
  placement row's transform half (world, previous world, bound: 112 bytes, as SampleRow writes them), the flags (billboard,
  moving, LOD previous), and the skin palette CS computes from the bone world transforms. Observe mode also keeps the bone world
  transforms. Records are immutable `shared_ptr`s; the table maps actor -> record and geometry -> actor, and the geometry map is
  copied only when an actor's geometry set changes. Geometries FrameValues stops drawing leave the map at the next take.
- **CS palettes.** `bone world * skinToBone`, summed in the order of the engine's `NiTransform` multiply (AE 0x1402ff370) and
  stored as `UpdateSkinInstance` (AE 0x140e4ff90) stores rows (rotation times scale, translation in w), compiled precise with
  contraction off. Ghidra: the engine's update computes `geometry world * rootParentToSkin * inverse(rootParent world)` first and
  never uses it; the palette is the bone product alone. The previous half is not published: the reader takes the block's last
  written current, as the engine's update copies current to previous once a frame counter (a new block takes current).
- **Readers (read mode).** FrameValues' sampling: an actor geometry's transform half, flags and palette come from the step's
  record; the row's other half (sun entry, fade node, forward sort; family C) and the hidden-root test stay live. A record the job
  has not seen makes its actor's movers due (the sealed step lands after the writers' move keys were drained).
- **Observe mode.** The sampling job compares every listed geometry's live transform half and bone worlds with its newest record
  (sealed or not), and in `SamplePalette` the engine's palette halves with CS's. Counted per source (actor-job, player-3d,
  republish): transform, flags, bones, palette current, palette previous (continued block / new block); mismatches of actors
  waiting for a republish are counted apart; "newer than the sealed step" counts where read mode would draw an older step.

## Results

### Observe: actors (native-vulkan unless named; /O2)

| Config | actor-job rows / palettes checked | player-3d | republish | Mismatches (transform, flags, bones, palette current, previous) | Newest record not sealed yet |
|---|---|---|---|---|---|
| pose-watch | 629,699 / 508,547 | 0 / 0 (player still) | 36,491 / 32,775 | 0 | 0 |
| ragdolls | 303,038 / 245,045 | 39 / 34 | 28,570 / 25,021 | **1 bone and 1 palette**: Whiterun Guard `Bow_Ironmesh:0` bone 0 moved 0.055 after its actor job, once | 308 |
| first-person-switch (two runs) | 1,008,857 / 822,126; 1,082,275 / 884,289 | 100 / 90; 88,638 / 79,776 | 80,270 / 72,172 | 0 (112 player rows waited for a republish after the switch) | 702-1,472 |
| stall-walk | 620,983 / 522,826 | 76,034 / 68,436 | 2,585 / 1,917 | 0 (374 player and 38 republish rows waited for a republish after the teleports) | 2,008 |
| lane-combat | 864,750 / 697,478 | 82,960 / 78,173 | 2,177 / 1,714 | 0 | 2,757 |
| guest pose-watch | 965,157 / 777,805 | 57,795 / 52,015 | 553 / 415 | **1 transform**: a chicken, moved 0.000 (its bound) | 0 |

- **The palettes are bit-equal.** CS's palette equals the engine's `UpdateSkinInstance` current half in every check, and its previous
  half (the block's last written current) equals the engine's previous in every check, continued block or new.
- **"Republish pending"** counts a mismatch of an actor whose root another writer updated and that the sync point republishes
  (teleports, the pov switch). They are the design's known first-update cases.
- **"Newest record not sealed yet"**: live reads beside the overlapped tail see some actors at the tail's step while the sealed step
  is the one before; read mode draws the sealed one (the pairing of design section 2.1).
- **Actor geometries without a record.** Two kinds, all read live in read mode: (1) a new actor's geometries in the jobs before its
  first publish at the sync point (FrameValues indexes a mover, the actor is marked and republished; at most one lane step);
  (2) **written items that are not kept movers and settle for a long time**: a guard's `Shield:0` and `Symbol` were listed in
  every job of first-person-switch (4,984 each) with no record, because only keyed movers are in the index a publish walks. Those
  stay live reads; covering them needs their items keyed under the actor (open item 2).
- Physics plugins: rw-b3 found CBPC and HDT-SMP loaded in this profile; these scenes have no NPC whose bones they drive, so U1
  is not exercised by these counts.

### Read: actors

`read` passed quick in native-vulkan, guest and native-d3d12 (shots match the references), pose-watch, first-person-switch,
ragdolls, lane-combat and stall-walk in native-vulkan, and lane-combat in guest. Shots looked at: quick (guest), ragdolls,
first-person-switch third-1. Pose-watch: the watched NPC's palette changed at 60 of 60 updates a second, as with `off`. Every
listed actor geometry with a record took its row from it, and every skinned one its palette (0 read live for a size change).

### Off, SE

- quick in d3d11, guest, native-vulkan and native-d3d12 with the switch off: passed against the references (`sa-off-*`).
- SE 1.5.97: native-vulkan quick off and read, guest quick read, d3d11 quick off passed (shot references off, as rel-sedclf):
  SE's body (40367) and player 3D update (39446) publish (2,507 actor-job and 109 player records in the read run).
- The changed `.cpp` files compile on their own: WriterPublish.cpp and FrameValues.cpp with their unity file's flags; the other
  changed files are already built outside unity files.

### Cost (section 5's table)

crowd-anim, native-vulkan unless named, /O2, `read` against `off` of the same build, back to back under one lab hold, quiet CPUs
(cs-test reported no other load), one sample each. Updates a second per segment (stall.py), with the update p50 in ms.

| Run kind | `off` n0 / n40 / n80 | `read` n0 / n40 / n80 | Other counters (off -> read) |
|---|---|---|---|
| 16 CPUs, decoupled, overlapped (build C: publish inside the writer span) | 552 / 417 / 399 (p50 1.4 / 2.1 / 2.3) | 539 / 412 / 362 (1.5 / 2.2 / 2.5) | tail 2.73 -> 3.33 ms a step; list-4 wait 1.85 -> 1.71 ms; copy group 609 -> 506 us; main-only pass CPU 1.35 -> 1.53 ms at n80; read windows 13,833 (0.154 ms) -> 16,477 (0.140 ms) |
| **16 CPUs, build D: publish after the writer span** | 542 / 400 / 350 (1.5 / 2.2 / 2.6) | 552 / 409 / 378 (1.5 / 2.2 / 2.4) | tail 2.78 -> 3.32 ms a step; list-4 wait 1.88 -> 1.67 ms; copy group 722 -> 606 us; main-only pass CPU 1.53 -> 1.47-1.53 ms; read windows 0.169 -> 0.134 ms each |
| 4 CPUs, build D | 288 / 163 / 126 (2.3 / 4.2 / 5.8) | 303 / 167 / 133 (2.2 / 4.0 / 5.2) | copy group 1,563 -> 1,326 us |
| 4 CPUs (`run.affinity=4`), decoupled, not overlapped | 268 / 147 / 127 (2.4 / 4.6 / 5.5) | 285 / 166 / 133 (2.3 / 3.9 / 5.1) | copy group 1,400 -> 1,299 us; update-end joins waited 291 -> 161 |
| 16 CPUs, lockstep | 252 / 177 / 152 (3.7 / 5.3 / 6.5) | 259 / 190 / 147 (3.6 / 4.9 / 6.7) | frame-job wait at n80 3.46 -> 3.59 ms; copy group 960 -> 845 us |
| guest, 16 CPUs | 142 / 139 / 139 | 141 / 139 / 135 | present-bound; copy group 2,183 -> 2,266 us |

Publish cost on the writers' threads: 5.5-7.2 us an actor-job record (about 9 drawn geometries and 92 bones each), 11-13 us a
player record on the main thread (each pass when decoupled), takes 2.1 us, seals 18-24 us.

Reading it:
- **Build D is the result: `read` is no slower than `off` in any run kind** (16 CPUs overlapped n80 +8%, 4 CPUs +6%, lockstep
  -3% with build C, guest -3% present-bound). The two `off` runs of the same configuration differ by up to 12% (399 and 350 at
  n80), so read against off is within the spread everywhere.
- **Overlapped, build C:** the publish lengthens the tail (+0.6 ms a step at 80 NPCs). With the read window kept (`read` keeps
  L1-L4), more main-only passes run beside an outstanding tail and wait at their windows, so the main thread's CPU per main-only
  pass grows (+0.18 ms) and n80 loses 9%. The copy group is shorter (palettes are no longer computed there). Build D moves the
  publish out of the writer's span, and the main thread's CPU per pass is back to `off`'s.
- **4 CPUs and lockstep** (the publish on the frame-job path, decision asked of main): 4 CPUs is not slower (n80 +5%, the group
  shorter, fewer update-end joins waited); lockstep is within 3% at n80 (frame-job wait +0.13 ms) and faster at n40. Per the
  director, I report and do not decide; my reading is that neither needs the old path kept.
- Build B (every take copied the whole actor map, and drained NPC move keys made movers due a second time) lost 15% at n80
  overlapped and 11% at 4 CPUs; build C fixed both.

## What is left (for main to split)

1. **The other actor readers** (scope item 7): Grass Collision's NPC bodies, Advanced Skin's wetness, DCLF's skin material slots
   and PoseBack still read live, once a lane step (`NpcGeneration`). Each needs its own record fields and an observe check:
   Grass Collision the bodies' centres of mass (the keyframed bodies the world pass drives, then the next step's Havok step moves;
   the body cache holds node references, so the walk moves to the publisher with a per-actor cache and the retire lane);
   wetness the stamina values, `IsDead`, `IsInWater` and the water height (written in list 2 and on the VM thread, not at the
   world pass); skin materials Skin's material resolve per geometry (render-side state today). PoseBack's front-owned bone list
   is U1's input. Estimate: one lead, about a day each for Grass Collision and wetness, more for skin materials.
2. **Written items that are not keyed movers** (shields and their symbols on guards in first-person-switch) are not in the
   records. Keying them under their actor when FrameValues lists them, or publishing an actor's whole drawn set, closes it.
3. **U1, the physics plugin window**: not built. It only matters in `free` (with the locks, the read window still keeps CBPC and
   HDT-SMP apart from the tail). It belongs with section 7's step 2, as a separate switch: open the window only around Main::Update's
   entry and AE +0x9DC while `cbp.dll` or `hdtSMP64.dll` is loaded.
4. **The rare root writers** are republished at the next sync point, so a teleported or newly equipped NPC draws its old record
   for up to one lane step in read mode; observe names them as "republish pending".
5. The `Bow_Ironmesh` bone write after a ragdoll guard's actor job (once in ragdolls) and the chicken's bound (once in guest) are
   unexplained single cases.

## Decisions made here (to confirm)

- **The body, not the job.** Publishing at the body (SE 40367 / AE 41381) instead of the job (41446) covers ridden mounts and the
  player's mount, which the job alone misses (a mount with a rider is run by its rider's body, forced).
- **Previous palettes are the reader's.** The record holds the current palette only; the sampling job takes the block's last written
  current as previous, which is exactly what the engine's once-a-frame-counter copy keeps (0 previous mismatches). Publishing a
  previous half per record would differ from the engine between steps (the engine settles prev = current on the next sample).
- **Read mode's due rule.** An actor with a record is due when its sealed record changes; its writers' move keys are dropped (they
  name writes of a step not sealed yet).
- **The NPC publish runs after the writer's read-window span** (Lane::SetAfterWriter): it only reads what the job wrote, and the job
  list still waits for it. The cost: with CBPC or HDT-SMP on an NPC, the publish can run beside their main-thread writes at the
  window; that is U1's race, and observe counts it.
- **Observe compares with the newest record, not the sealed one**, so it proves the published content; the sealed lag is counted
  apart.
- `free` is fatal until section 7's removal exists.

## Runs

/O2 `build/Opt`, `CS_TEST_BACKGROUND=1`, stages `snapact` and `snapact-se` (SE lab), deleted at the end.

| Config | Build | Label | Result |
|---|---|---|---|
| native-vulkan quick, observe (warm-up) | A | `sa-warm` | passed; 0 mismatches |
| native-vulkan pose-watch, ragdolls, first-person-switch, observe | A | `sa-ob-*` | passed; table above (the player was republished every pass: fixed in B, its own root update no longer marks it) |
| native-vulkan stall-walk, lane-combat, observe; quick read in native-vulkan and guest | B (that fix) | `sa-ob2-*`, `sa-rd-*` | passed; 0 mismatches |
| native-vulkan pose-watch, first-person-switch, ragdolls, lane-combat, stall-walk read; native-d3d12 quick read; quick off in four modes; guest lane-combat read; guest pose-watch observe | B | `sa-rd-*`, `sa-off-*`, `sa-ob-guest-*` | passed; shots looked at |
| crowd-anim cost series | B | `sa-cost-*` | 16 and 4 CPUs, lockstep off: section "Cost" |
| first-person-switch observe | C (main map, key filter) | `sa-ob3-fps` | passed; 0 mismatches; the shield items found |
| crowd-anim cost series | C | `sa-cost2-*` | the first set ran beside other leads' builds (discarded); the rerun is the table |
| SE quick: native-vulkan read and off, guest read, d3d11 off | C | `sa-se-*` | passed |
| lane-combat, stall-walk observe; quick read | D (publish after the span) | `sa-ob4-*`, `sa-rd4-nvk` | passed; 0 mismatches |
| crowd-anim 16 and 4 CPUs | D | `sa-cost3-*` | the cost table (the first set beside other builds, discarded; rerun quiet) |

Crashes or hangs: none.

## Proposed decision-log line

(next). **snapact: the simulation publication's core and its actor family** ([snapact.md](snapact.md)). `Simulation::Publication`
seals a step of family tables at the lane's sync point and `Snapshot::Build` takes it into `FrameSnapshot::sim`; families register
a take hook (the interface for snap-objects and snap-scene is Publication.h's header). Actors publish at the per-actor world pass
body (SE 40367 / AE 41381, which also runs ridden mounts), the player at its 3D update, and actors other writers moved at the sync
point; a record holds each drawn geometry's transform half and the palette CS computes from the bone worlds, bit-equal to the
engine's UpdateSkinInstance. `CS_SIM_SNAPSHOT=observe` found 0 transform, bone and palette mismatches over pose-watch,
ragdolls, first-person-switch, stall-walk and lane-combat outside named first-update cases and two single writes; `read` draws
actors from the records with the shots unchanged in native-vulkan, guest, native-d3d12 and SE. Default stays `off`. The other actor
readers (Grass Collision, wetness, skin materials, PoseBack), keyed coverage of written items and U1's plugin window are left.
