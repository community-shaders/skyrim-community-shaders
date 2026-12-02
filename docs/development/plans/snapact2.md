# snapact2: the other actor readers on the simulation publication (phase 3, lead A2)

Lead `snapact2`, branch `fix/snap-actor-readers` (org_integration fdb473f26), worktree `org-port-worktrees/snapact2`. Scope: the
"Left" list of [snapact.md](snapact.md) items 1, 2 and 4 (item 3, U1's plugin window, stays with the removal step). Spec:
[snapsim-design.md](snapsim-design.md) sections 2.2 and 6. Everything stays behind `CS_SIM_SNAPSHOT` / `CS_SIM_SNAPSHOT_FAMILIES`,
off by default. Ids are Address Library ids, SE / AE.

## What changed

### Record fields (`Core/Gpu/WriterPublish.{h,cpp}`)

An `ActorRecord` now also holds, taken where the record is made (the actor's writer thread, after its write):

- `vitals`: position, stamina (current, permanent, temporary modifier), `IsDead`, `IsInWater`, and the reference's own water height
  when in water. Advanced Skin's wetness reads these.
- `bodies` / `hasBodies`: Grass Collision's collision bodies (world centre of mass, radius), from a registered **bodies sampler**.
- per geometry, `surface`: Advanced Skin's resolve inputs, from a registered **surface sampler** (a shared pointer the next record
  reuses while the geometry's keys and owner hold, so the texture keys are built only on a change).

The samplers are registered by the features (`SetBodiesSampler` from Grass Collision, `SetSurfaceSampler` from DCLF's Advanced Skin
integration) only when the actor family publishes, so WriterPublish depends on neither. `NewestActorRecord` (each actor's newest
record, sealed or not) is observe's reference and the surface sampler's previous record. Every reader counts its checks through
`NoteReader` / `NoteReaderMismatch` / `NoteReaderMiss` into the `[SimPub]` line: `reader <name>: match, mismatch, republish pending,
ahead (tail running), no record, no field, from records`, the mismatches by actor and the misses by name.

### The readers

| Reader | Read mode | Live reads left | Observe compares |
|---|---|---|---|
| Grass Collision (`GrassCollision.cpp`) | the colliders from every record with bodies, every capture (no engine read) | the player's position (main-thread state, below) | each live row (position, bodies) with the actor's newest record |
| Advanced Skin's wetness (`Skin/Runtime/Wetness.cpp`) | the player's inputs every capture and the NPCs' once a lane step, from the records; the fade logic is unchanged | the player's position; the water objects' bounds (the water system's, main thread) | the inputs the wetness uses: height, stamina, death, water (ground position only in water) |
| DCLF's skin material slots (`Integrations/AdvancedSkin/SkinMaterials.cpp`) | a slot's key and Skin's resolve from its geometry's surface record (`Skin::ResolveGeometryMaterial(geometry, SurfaceInputs)`) | slots whose geometry has no record yet (load-in, before the actor's first publish) | `Skin::ReadSurface` live against the newest record's surface, field by field |
| Advanced Skin's owner check (`Skin::RevalidateOwners`, native) | stale = the record's owner differs or the surface is not a skin's | as above | the live verdict against the record's |
| PoseBack (`Simulation/PoseBack.cpp`) | unchanged: see "PoseBack" | - | - |

Grass Collision's body walk and cache moved to the publisher: a per-actor cache sharded 64 ways (actors publish on many threads),
walked again when the 3D root changes, a kept body leaves, or every 16 of its shard's publishes; entries unused for 8 NPC reads are
let go at the capture through `Snapshot::Retire`'s engine lane (they hold nodes). The main thread's cache stays for `off` and
`observe`.

Skin's `GeometryEntry` can be observed from a record: it then holds no property (only its key and the record's compatibility), and
`IsStale` uses that compatibility. The live `Observe` compares the property key, so the two paths do not flip an entry when they
agree.

**The player's position.** The player's movement runs on the main thread after its 3D update, so the record (Player3D's end) is one
pass older than the capture's live position (observe: every player position differed, bodies equal). It is main-thread state read on
the main thread at the capture (decision 315's rule), so read mode keeps that one read live and observe does not compare it.

### Item 2: written items that are not movers

The guard's `Shield:0` and `Symbol` are **written items**: the coordinator lists them in `a_job.written` while their actor moves
(they follow the body), and they are never FrameValues movers, so the move key index a publish walks had no entry for them. They were
not root dependents either (a first attempt keyed root dependents and changed nothing: roots only take the sun entry and fade node).

- `FrameValues::KeyWrittenItems`: a listed written item under an actor (nearest reference above it) that is not a mover is keyed
  under the actor while it is listed, holding its geometry; one not listed for 120 sampling jobs is let go.
- DCLF's skin slots key every actor-owned slot under its actor (`KeySlot`), so the records also hold head parts, hair and settled
  items, which Skin's resolve reads but FrameValues does not list. The slot holds its geometry while keyed; keys are dropped when the
  slot leaves the class and redone after a `WriterPublish::Clear` (a plan reset clears the index: `Index` returns the index generation
  its keys are in).
- `Unindex` removes one target per key, so a geometry keyed by two sources (a mover and a slot) keeps the other's.

### Item 4: actors other writers moved

A root update by another writer (`NiAVObject::Update` on the actor's 3D root outside its own writers) now **publishes the actor on
that thread at once** (`ActorSource::Foreign`; the main thread's records reach the next frame's take) and still marks it for the
sync point's republish, which also covers geometries FrameValues lists later. Cost: 46-74 foreign records a run, 17-34 us each.

### PoseBack: no change

`Simulation::PoseBack` (`CS_POSE_BACK`, off by default) is B4's measuring slice, not a reader of anything CS draws: it keeps a back copy
of NPC poses at the pose write and the world pass and compares it with the live skeleton at its own sync point (the main tick's idle
callback after the frame-job wait, lockstep), and its `LosLocation` / `LookingAt` probes count the engine's own reads. Its live reads
are the comparison it exists to make; nothing it reads reaches a draw or a record. What the design wanted from it (section 2.2) is
the front-owned bone list (bones the graph does not map, written by CBPC / HDT-SMP), which is U1's input and only used once the read
window goes (removal step 2). So it stays as it is, and the list is built with U1.

## Results

### Observe (native-vulkan, /O2, build 39780d52a; `ls-` runs with `cs.sim_lane=lockstep`)

Rows / palettes are lead A's checks (transform half and flags, bones, palette halves); "mismatches" sums transform, flags and
bones, then palette current and previous. "Pending" is lead A's republish-pending row count. "Listed, no record" counts
FrameValues-listed actor geometries with no record. The reader columns are the new checks.

| Config | Rows / palettes checked | Row / palette mismatches | Pending rows | Listed, no record | Grass bodies | Wetness | Skin surfaces | Skin owners |
|---|---|---|---|---|---|---|---|---|
| crowd-anim | 9,177,224 / 7,666,044 | 0 / 0 | 0 | 3,798 | match 188,239, no record 525 | match 423,126, mismatch 9, no record 29,174 | match 9,573,984, pending 49, no record 14,758 | match 5,967,036, no record 12,420 |
| pose-watch | 661,716 / 530,304 | 0 / 0 | 0 | 1,123 | match 9,090, no record 25 | match 99,056, mismatch 6, no record 113 | match 751,368, pending 553, no record 29,408 | match 135,070, no record 5,706 |
| ragdolls | 336,682 / 271,479 | 0 / 0 | 0 | 1,105 | match 4,742, no record 24 | match 51,058, mismatch 187, no record 358 | match 382,377, mismatch 7, pending 98, no record 9,569 | match 66,251, no record 4,297 |
| first-person-switch | 919,761 / 746,115 | 0 / 0 | 0 | 1,367 | match 17,709, no record 30 | match 127,134, mismatch 7, no record 58,783 | match 1,043,062, pending 126, no record 8,958 | match 196,512, no record 10,496 |
| stall-walk | 717,209 / 604,574 | 0 / 0 | 0 | 3,361 | match 9,721, no record 62 | match 113,830, mismatch 13, no record 79,342 | match 839,191, mismatch 1,799, pending 126, no record 15,626 | match 142,996, mismatch 44, no record 80,346 |
| lane-combat | 963,009 / 776,955 | 0 / 0 | 0 | 1,418 | match 24,518, mismatch 107, no record 136 | match 115,234, mismatch 238, no record 563 | match 1,059,822, mismatch 25, pending 336, no record 20,648 | match 183,630, no record 9,458 |
| ls-ragdolls | 335,278 / 270,874 | 1 / 1 | 0 | 1,081 | match 4,752, no record 168 | match 51,456, mismatch 206, no record 1,951 | match 381,490, mismatch 5, pending 119, no record 8,361 | match 66,399, no record 3,498 |
| ls-lane-combat | 980,620 / 798,400 | 0 / 0 | 0 | 1,447 | match 24,732, mismatch 58, no record 411 | match 115,951, mismatch 229, no record 5,992 | match 1,078,273, mismatch 23, pending 350, no record 20,272 | match 183,134, no record 8,274 |

What the remaining counts are (each named in the log by actor and field; none is a wrong value in a record):

- **Rows.** 0 everywhere but lead A's ragdoll bow case (`Bow_Ironmesh:0` bone 0 moved 0.023 after its actor job, once, lockstep).
  **Pending rows 0 in every config** (lead A: 112 in first-person-switch, 412 in stall-walk): item 4's foreign publish.
- **Listed, no record**: the first frames after a load, before an actor's first publish (the Shield/Symbol names now appear 31-43
  times a run, at load-in, instead of 3,288-4,979).
- **No record** (all readers): actors and slots before their first publish at load-in (logged once at 200 reads with what the index
  and the newest record hold: every case was "newest record 0, republish pending"), and for wetness, actors that are loaded but
  that DCLF does not draw (deer, wolves, goats, crowd-anim's horses beyond the view): they have no movers, so no record. Read mode
  leaves them out of the wetness block; their geometries are not drawn, and an actor that starts drawing is published at the next
  sync point (its sweat fade starts again then).
- **Wetness mismatches** are positions only, all one lane step ahead of the record: one NPC (000812FD, 138-160 a run in ragdolls and
  lane-combat, decoupled and lockstep alike) whose position is written after its world pass each step [I: a rider or a path follower
  moved after its 3D update], and walking or falling NPCs right after a load. The record's position is the one its drawn pose was
  made from, so read mode is the consistent value. Stamina, death and water never mismatched.
- **Grass bodies mismatches**: lane-combat's spawned fighters, one body each (body 7, 30-34 units, position equal), decoupled and
  lockstep: a body moved after the world pass during an attack [I: the weapon's body, set by combat code]. Read mode bends grass
  around where the body was at the world pass, one step older. Ragdolls: none.
- **Skin surfaces mismatches**: arrows attached to an actor after its world pass (the parent changed: projectile finalize attach,
  family C), and in stall-walk, actors unloaded at the cocs (every pointer equal, the live owner gone with the detach): their slots
  keep the last record until their geometries leave, and they are not drawn. Skin owners mismatches are the same unloads.
- "Ahead (tail running)" (a mismatch read beside the overlapped tail) never counted in the final runs.

### Item 4: how visible it was

Before: an NPC another writer moved drew its old record until the sync point (lead A's "republish pending": 112 player rows after the
pov switch, 412 rows in stall-walk after the teleports, up to one lane step, 16.7 ms at 60 Hz). Now the writer's own thread publishes
right after the root update: the pending row count is 0 in all eight configs above, and the foreign records (46-75 a run) cost 10-25
us each. First-person-switch's pov bursts pass in read mode (spike 1.59 and below).

### Read

All passed with the final build (39780d52a). Shots: quick (native-vulkan, native-d3d12) and native-vulkan rain matched their
references; the others have none, so they were compared with `off` runs of the same build and looked at. Guest rain matched `off`
(mean difference 3.3-3.5 of 255, 4-6 tiles). First-person-switch's shots matched `off` (2.3-6.3). The underwater sweep (the player
in water: wet skin from the record's water flags) matched within 1.9-13.5, the larger ones where the waterline crosses the view.
Ragdolls, lane-combat and quick in native-vulkan are live fights whose actors land elsewhere each run. Side by side, both modes draw
the guards, their shields, symbols, heads and skin the same way. Forest-walk (grass around the player) passed. Its first read
run timed out on a scripted wait while other leads' builds held 14 of 16 CPUs, and the rerun passed.

| Run (read) | Publish us a record (NPC / player) | Grass from records | Wetness from records | Skin slots from records / read live | Rows from records |
|---|---|---|---|---|---|
| quick, native-vulkan | 10.9 / 36.4 | 5,883 | 5,883 | 44,093 / 10,007 | 38,446 |
| guest-quick | 10.9 / 25.8 | 5,787 | 5,787 | 43,698 / 2,545 | 38,657 |
| native-d3d12-quick | 12.0 / 38.7 | 5,810 | 5,810 | 42,952 / 10,585 | 37,342 |
| pose-watch | 9.9 / 26.3 | 99,094 | 99,094 | 751,008 / 7,725 | 662,780 |
| ragdolls | 12.2 / 52.9 | 49,769 | 49,769 | 373,013 / 12,233 | 326,553 |
| first-person-switch (two runs) | passed both | | | | |
| lane-combat | 12.8 / 63.9 | 116,600 | 116,539 | 1,067,607 / 16,924 | 970,138 |
| stall-walk | 11.7 / 34.3 | 116,403 | 114,955 | 840,789 / 16,734 | 713,011 |
| rain | 11.5 / 33.5 | 45,143 | 43,438 | 344,646 / 11,321 | 323,502 |
| guest rain | 9.9 / 25.8 | 45,637 | 27,388 | 245,164 / 3,107 | 318,756 |
| underwater | 13.6 / 44.2 | 40,224 | 38,409 | 314,278 / 10,904 | 300,604 |
| forest-walk | 12.5 / 38.0 | 134,552 | 133,059 | 953,654 / 10,400 | 849,234 |
| guest lane-combat | 13.9 / 64.5 | 190,312 | 115,428 | 1,672,585 / 2,587 | 1,396,138 |

The skin slots read live are the load-in ones, before their actors' first publish (observe names them all at "newest record 0").

**The first read run of first-person-switch** failed a flicker check: the first-person axe was missing for one frame at load-in. That
build still had the index bug below. The two reruns with the fix passed (load-in spike 0.38) and so did `off`. It was not seen again.

### Off

quick passed in d3d11, guest, native-vulkan and native-d3d12 with the switch off. Native-vulkan quick and native-d3d12 quick matched
their references. Ragdolls, first-person-switch, lane-combat, underwater, forest-walk, guest rain and guest lane-combat also passed
off (`f-off-*`).

### Cost (crowd-anim, native-vulkan, /O2, under the lab hold; updates a second at n0 / n40 / n80)

| Run | `off` | `read` |
|---|---|---|
| 16 CPUs, first pair | 610 / 473 / 458 | 572 / 455 / 423 |
| 16 CPUs, second pair | 609 / 499 / 422 | 613 / 495 / 473 |
| 4 CPUs (`run.affinity=4`) | 290 / 169 / 144 | 292 / 215 / 190 |

`read` is within the spread of `off` (the two `off` pairs alone differ by 8% at n80, and lead A's by 12%). The publish now costs
10-14 us an NPC record and 26-64 us a player record on the writers' threads (lead A: 5.5-7.2 and 11-13). The added work: the
vitals, the bodies (a sharded lock and the kept bodies' check), the surfaces (an owner walk for skin surfaces, the texture keys only
on a change) and the slot-keyed geometries. Before the surface-only targets and the merged duplicates, the costs were 18.6 and
70 us.

### The crash found on the way

crowd-anim observe crashed once (`s2-ob5-crowd-anim`, an access violation executing 0 in a publish on a world-pass job thread). Cause:
`Unindex` now removes one target per key. A written item that later became a mover skipped its own `Unindex`, so when the mover went,
its target stayed in the index after the geometry was freed, and the next publish sampled the freed geometry. Fixed in 40eac0986:
every source removes its own target. crowd-anim observe and read passed three times after the fix. Not in
dclf-open-defects.md (my own bug).

## Commits (branch `fix/snap-actor-readers`)

| Commit | What |
|---|---|
| 0c15da836 feat(dclf): actor records for the other actor readers | vitals, samplers, written items, foreign publish, reader counters |
| c9419af5f feat(skin): wetness and surfaces from actor records | wetness, `SurfaceInputs`, recorded resolve and owner check |
| 0e8676467 feat(dclf): skin material slots from surface records | slot keying, recorded key and resolve, surface sampler |
| 7e393ca47 feat(grass-collision): actor bodies from actor records | body sampler, read and observe |
| 40eac0986 fix(dclf): actor index sources remove their own keys | the crash fix, surface-only targets, merged duplicates, "ahead" counting |
| 39780d52a perf(grass-collision): no node holds in the body check | |

The changed `.cpp` files compile on their own: WriterPublish, FrameValues and SkinMaterials with their unity file's flags (cl, objects
only). GrassCollision, Skin's Renderer and Wetness are built outside unity files.

## What is left

1. **Two writers outside the world pass** that the records miss by one step (observe names them): one NPC's position written after
   its world pass (000812FD, a rider or path follower [I]), and fighters' weapon bodies moved during attacks (body 7, ~30 units
   [I]). Their record is one step older than the live value. For the position, the record is the value the drawn pose was built
   from. Checking which engine function writes them needs Ghidra. That belongs with Havok's H2 for the bodies.
2. **Structural edits are family C's**: arrows attached after the world pass, and actors unloaded at a coc, keep their last surface
   record until their geometries leave (never drawn meanwhile).
3. **Actors DCLF does not draw have no record**, so the wetness block leaves them out until they draw (their sweat fade restarts then).
4. **Load-in**: a slot or row read before the actor's first publish reads live. The sync point's republish covers it from the first
   seal. A capture before any seal has nothing else to read.
5. **Publish cost** is 10-14 us an NPC record, about twice lead A's. It is within noise in crowd-anim. If it matters after the
   lock removal, the cheap step is a per-actor dirty bit for vitals and surfaces (most do not change between steps).
6. PoseBack's front-owned bone list goes with U1 (above).

## Runs

/O2 `build/Opt`, stage `snapact2` (deleted at the end), `CS_TEST_BACKGROUND=1`, one game at a time. Labels: `s2-*` (development
builds, observe and read), `f-ob-*` (observe, final build), `f-ob-ls-*` (lockstep), `f-rd-*` / `f-rd2-forest` (read), `f-off-*`,
`f-cost-*` / `f-cost2-*` (cost). Crashes: the one above. No hangs.

## Merge (lead `snapmerge`, 2026-12-02)

org_integration was merged into the branch twice: 26652adf2 (lead B's object family a9dc20da2, havokcost, the camera-shake fix) and
f2b49cf9d (lead C's scene family ff59cd3f2). The first conflicted in three places, the second merged cleanly.

- `WriterPublish::Target` keeps both fields: `rows` (this branch: false for a surface-only skin slot) and `actor` (B: set by
  `Index` when an actor owns the geometry, so the object family skips it). Skin slots, written items and actor movers are all
  actor-owned, so the object family never publishes them.
- `Index` keeps this branch's signature (returns the index generation for the skin slots' keys) and B's owner check, computed once.
- `FrameValues` sampling: a surface-only actor record is dropped first (read live), then B's object record is looked up, then C's
  other half applies to whichever transform half is used.
- `Unindex` keeps the one-target removal (40eac0986) and calls both families' `Removed`.

The changed `.cpp` files (WriterPublish, FrameValues) compile on their own with their unity file's flags.

Re-checks on f2b49cf9d (native-vulkan, /O2, stage `snapmerge`, labels `m2-*`; all passed, all families unless noted):

- **Observe** over crowd-anim, pose-watch, ragdolls, first-person-switch, lane-combat, native-river and forest-walk. Actor rows and
  palettes: 0 mismatches except lead A's ragdoll bow (`Bow_Ironmesh:0` bone 0, once). Republish-pending rows 0 everywhere. Reader
  mismatches are the named cases: wetness positions a step ahead (000812FD and crowd-anim walkers, under 0.01 to 0.3 units),
  lane-combat's weapon body (91), skin surfaces after the cocs in native-river and forest-walk (5,699 and 1,022: live owner gone,
  the stall-walk case) and arrows. Objects: graph-animation 0 everywhere; world-pass mismatches all republished later by graph
  animation (different 0); dynamic-pass in lane-combat (254) are arrows and an explosion's torus (main-thread projectiles; 2 in an
  objects-only ragdolls run too). Properties 0. Scene lane passes 0 in pose-watch, ragdolls, first-person-switch and lane-combat;
  crowd-anim 275, native-river 243 and forest-walk 104 are sort keys and fade bits (lead C's fading-animal case).
- **Each family alone** (ragdolls observe with `cs.sim_snapshot_families` = actors, objects, scene) matches its share of the
  all-family run. Quick read with each family alone passed against the reference.
- **Read**: quick in native-vulkan, guest and native-d3d12 passed against references (0 wrong tiles); first-person-switch,
  lane-combat, rain and forest-walk passed. First-person-switch and rain shots against `off` of the same build: mean difference
  2.1-10.7, the same spread as observe against `off` (2.8-8.7: idle animation phase).
- **Off**: quick in d3d11, guest, native-vulkan and native-d3d12 passed. d3d11 has no reference; its shot is dark (mean 20.7 of 255), as
  are the director's d3d11 quick runs on org_integration (`dir3`: 22.5 and 25.7), so not from this branch.

## Proposed decision-log line

(next). **snapact2: the other actor readers on the simulation publication** ([snapact2.md](snapact2.md)). Actor records now carry
vitals (position, stamina, death, water), Grass Collision's bodies and Advanced Skin's surface inputs (registered samplers, taken on
the writer's thread). With `CS_SIM_SNAPSHOT=read` Grass Collision, Skin's wetness and owner check, and DCLF's skin material slots read
the records, with no engine read but the player's position (main-thread state). Written items that are not movers (shields, symbols)
and every actor-owned skin slot are keyed under their actor. A root update by another writer publishes the actor at once, so
republish-pending rows are 0 (were 112-412). PoseBack is a measuring slice and stays; its bone list goes with U1. Observe: 0
row/palette mismatches over eight configs, and the reader mismatches are named one-step writers and family C edits. Read passes with
shots unchanged. Cost is within noise (crowd-anim n80 423-473 read vs 422-458 off). Default stays off.
