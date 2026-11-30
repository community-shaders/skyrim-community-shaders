# rw-b3: writers publish (B3)

Lead `rw-b3`, branch `rw/b3` (org_integration dbcf32045, merged with 2e12bec4f before the final runs), worktree `org-port-worktrees/rw-b3`. /O2 builds (`build/Opt`: the
Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170 unless marked, RTX 5080. Spec:
[read-window-elimination.md](read-window-elimination.md) 3.3, B3. Follows [rw-stagea.md](rw-stagea.md) (decision 295) and
[rw-a5.md](rw-a5.md) (296). Ids are Address Library ids, SE / AE.

The goal of B3: at each engine writer's end, copy what CS draws into a CS-owned buffer, so the copy group only collects and CS
stops caring when the engine writes. This lead's slices: (1) observe mode beside today's reads, with mismatch counts per writer and
the unhooked writers named; (2) collect for the writers with no mismatch, each behind a per-writer switch; (3) the design, for B4.
Placement rows only: palettes, shading rows, lights and particles are still read in the copy group (section 6).

## 1. Design

`DCLF::WriterPublish` (`src/Features/DrawcallLimitFix/Core/Gpu/WriterPublish.{h,cpp}`).

- **Index.** FrameValues' kept movers already have move keys (the geometry, every reference on its chain, or every node above it
  when there is none; `KeysOf`). `KeyMover` and `UnkeyMover` now also add and remove the mover's target (geometry, listed root,
  layer flag) under each key in one shared index (a `shared_mutex`: the chain writes it inside the copy group, the writers read it
  outside). With publishing off both return at once.
- **Records.** One per geometry, in 64 sharded maps: the row as `SampleItem` makes it (world, previous world, bound, then sun entry,
  fade node, forward sort, and the layer row), the flags `SampleListed` reads beside it (moving, previous-is-current for LOD,
  billboard), a global sequence number and the writer; in observe mode also the skin's bone world transforms
  (`boneWorldTransforms`, what the engine's palette update reads). A record goes when its mover is unkeyed, before the mover lets its
  references go, so a writer never samples a released geometry.
- **Publish.** At a value writer's end, on its thread: the writer's key names the targets, each is sampled (the same `SampleRow`)
  and its record replaced.
- **Collect.** The sampling job takes a window at its start (`BeginSample`, after its plans): the records written since the last
  sampling job. In the items' loop a due mover whose record a collected writer wrote in that window takes the record's transform
  half and flags. The other half (sun entry, fade node, forward sort, the layer's fade node) is still read: fade, LOD and emittance
  writers own those fields and do not publish (section 2, "fade, LOD and effect writers"). A mover with no such record is read as before. Palettes are read
  as before.
- **Observe.** After the items' loop every due mover is read again and compared with its record (transform half, other half, bones).
  A mismatch is counted against the record's writer once per record and named (owner's base form, node; the bone for bones), and
  split by whether the record is in the collect window. Four of the 64 shards a job (every record every 16 jobs) are checked when
  their movers were not due: a mismatch there is a write no key named, which today's path misses too. Graph place (list 3) and graph
  animation first check their keys' records: a change there was written between two publishes.
- **The NPC census** (actor-update). `NiAVObject::Update` (SE 68900 / AE 70251) and the bodies of NiNode's and BSFadeNode's
  `UpdateDownwardPass` (slot 0x2C) and `UpdateSelectedDownwardPass` (0x2D) are detoured while actor-update is wanted. On an NPC's 3D
  root (`Get3D() == node`; every skeleton node names its actor in userData) they publish the actor's movers, count the caller by
  return address, its caller (observe mode, a stack walk), and whether the update's render-safe barrier has fired.

Switches: `CS_WRITER_COLLECT` (`cs.writer_collect`): a list of writers, `all`, or `none`; unset is off (decision 6). `CS_WRITER_OBSERVE=1` (`cs.writer_observe`), off by default. The counters log every 600 sampling
jobs and at the exit step (cumulative), as `[DCLF] writer publish:` lines with the top names per class.

### The writers: where each publishes, its thread and ids

| Writer | Publishes at | Thread, list | SE / AE | Key |
|---|---|---|---|---|
| actor-update | after an NPC 3D root's update pass: once an update per NPC, AE 37976 (`0x14069d360`, SE 36951) +0x66 from AE 37371 (`0x14066b840`) | job thread, Non render-safe AI (list 6, after stage 6) | hooks: NiNode / BSFadeNode vtable slots 0x2C / 0x2D and 68900 / 70251, no per-runtime offsets | the actor |
| graph-animation | after `FUN_1402f75a0`, a non-actor reference's animation | its caller (job threads) | 19726 / 20120 (SWF `SWF_MOVE_GRAPH_ANIMATION`) | the reference |
| reference-3d | after `TESObjectREFR::Update3DPosition` | its caller | 19115 / 19517 (SWF) | the reference |
| world-pass | after the cells' update passes: the Dynamic node pass (and each child's owner) and the animated references | job threads, Cell animations (list 4, after stage 5) | 18458 +0xF5 / 18889 +0xF5, 18463 +0x11F / 18894 +0x11A (SWF) | the node or reference |
| player-3d | after the player's third-person `NiAVObject::Update` | job thread, Non render-safe AI (list 6) | 39446 +0x94 / 40522 +0x94 (CS's call hook, both runtimes) | the player |
| havok-node | after a node's transform from its rigid body | job threads, Animated cell object update (list 6) | 76538 / 78382 (SWF) | the node and its owner |
| projectile | after `Projectile::Update3D` | main thread, Main::Update | 42946 / 44126 (SWF) | the projectile |

Graph place (36373 / 37364, list 3) publishes nothing: it writes graph state, not world transforms (decompiled AE 0x14066afa0).

## 2. Engine findings

**NPC world transforms are written in Non render-safe AI (list 6), not in Cell animations.** [V: census and Ghidra AE]

- Every observe run: about one root update per high-process NPC per update, through `NiNode::UpdateDownwardPass` called from AE
  37976 +0x66, whose caller is AE 37371 +0x17 (pose-watch: 100,216 of 100,716 root updates; 4 before the barrier, the rest after).
- AE 37976: unless loading (or `DAT_14319b7f4` is set) it only sets actor +0xE8 bit 0 and returns; else `UpdateDownwardPass(root,
  {clock, 0x2001})`. `Actor::UpdateAnimation`, in the animation job (list 3), calls it, so in a normal update it only sets the flag.
  AE 37371 runs it when the flag is set and clears it; its caller is AE 41381 (`FUN_140771520`, ProcessActorAnimSG), queued per high
  actor by Non render-safe AI (38133 / 39089). Other callers of 37976: `Actor::ClearDeathState`, `Actor::UpdateTrackingAfterAnimation`.
- So animation.md F6 is wrong for NPCs: the Cell animations' Dynamic node pass runs, but NPC roots are not what it updates. NPC bone
  worlds come from list 6, like the player's (40522). In native both run after the copy group, so the group reads the previous
  update's poses, as Stage A assumed.
- Rare other NPC root writers (`NiAVObject::Update` on the root): AE 24740 +0x5A3, 19742 +0x1D3, 37652 +0x49E, 24732 +0x152, 19535
  +0x34D, 36991 +0x25D (loads, equips, resurrections: tens a run). actor-update publishes after each.

**Graph animation writes world transforms.** Banners, mill fans, wisps and salmon change at `FUN_1402f75a0`; its publish matches the
copy group in every run. The Cell animations' animated-reference pass publishes them too, but they change again by the next graph
animation (world-pass's "between publishes" changes, 290,715 in pose-watch, all such objects).

**Havok's node write is not the last write.** `FUN_140ea55a0` writes the collision node's transform, but the geometry under it
(hanging lanterns and candles, clutter in motion) gets its world later, with no publish.

**Unhooked writers named by observe mode:**

| Writer | What it moves | Evidence |
|---|---|---|
| the propagation after Havok's node write | children of Havok-driven nodes: `CandleLanternWithCandle`, `MLOS_lantern_*`, clutter | havok-node transform mismatches, all in the window (40,348 in pose-watch) |
| teleport and cell attach placement | the player's and loaded objects' 3D after `coc` or a door (moved 36,000+ units) | player-3d and world-pass mismatches only in first-person-switch and stall-walk, tens to hundreds a run |
| a projectile's attach after it hits | arrows (`SteelArrowFlight`, `* Arrow`) | projectile and world-pass mismatches in ragdolls and stall-walk |
| fade, LOD and effect writers | the row's other half: `Flames02*`, `Glow02`, actors' heads and hair while fading | "other" mismatches; collect reads that half |
| none (static content due through other keys) | waterfalls, foam, salmon | "never published", expected |

CBPC and HDT-SMP were loaded in every run (logged at install). No NPC bone changed between its actor-update publish and the copy
group, and none between two updates' publishes (graph place's check, 0 changes in every run). The profile's NPCs are guards,
townspeople and placed bandits; a scene with SMP or CBPC-driven bodies is an open item.

## 3. Observe counts

Observe runs on the observe build (stage `rw-b3`, label `b3-ob6`), native-vulkan, all passed (census: the invariant's known I-1 / I-2
limits at 4 CPUs only). "Mismatch" is counted once per record; T transform half, B bones, O other half; "window": records written
since the last sampling job, what collect would take.

| Writer | pose-watch | ragdolls | first-person-switch | stall-walk | crowd-anim | census (4 CPUs, uncapped) |
|---|---|---|---|---|---|---|
| sampling jobs / due movers checked | 1,856 / 1.90M | 990 / 0.98M | 4,004 / 2.93M | 3,925 / 2.44M | 13,929 / 20.9M | 15,989 / 12.1M |
| actor-update: due matches; T / B / O | 635,758; 0 / 0 / 13 | 304,342; 0 / 0 / 78 | 981,600; 0 / 0 / 279 | 640,282; 0 / 0 / 741 | 11,333,096; 0 / 0 / 883 | 3,966,056; 0 / 0 / 475 |
| graph-animation | 1,128,437; 0 / 0 / 0 | 586,193; 0 / 0 / 0 | 1,744,052; 0 / 0 / 0 | 1,562,074; 0 / 0 / 90 | 8,602,243; 0 / 0 / 0 | 7,318,709; 0 / 0 / 91 |
| reference-3d | 0; 0 / 0 / 0 | 0; 0 / 0 / 0 | 12; 0 / 0 / 0 | 9; 0 / 0 / 5 | 0; 0 / 0 / 0 | 0; 0 / 0 / 0 |
| world-pass | 42; 0 / 0 / 0 | 26; 2 / 0 / 6 | 609; 159 / 97 / 214 | 1,361; 213 / 141 / 406 | 258; 0 / 0 / 0 | 221; 2 / 2 / 2 |
| player-3d | 36,414; 0 / 0 / 26 | 29,861; 0 / 0 / 84 | 78,914; 20 / 18 / 39 | 76,114; 60 / 54 / 65 | 277,894; 0 / 0 / 26 | 318,522; 0 / 0 / 78 |
| havok-node | 4,888; 40,348 / 0 / 60,246 | 2,844; 21,007 / 0 / 31,362 | 5,837; 48,222 / 0 / 71,761 | 11,081; 30,609 / 0 / 43,909 | 35,098; 166,748 / 0 / 458,816 | 64,180; 185,724 / 0 / 299,929 |
| projectile | none fired | 540; 5 / 0 / 15 | none | none | none | none |
| movers due, never published | 2,576 | 2,620 | 4,488 | 8,187 | 3,974 | 3,710 |
| not-due slice: records checked / transform mismatches | 11,748 / 0 | 6,086 / 0 | 70,243 / 0 | 19,393 / 0 | 89,832 / 0 | 65,776 / 0 |

Every transform and bone mismatch above is in the window (it would have been collected). Reference-3d's records are mostly
replaced by actor-update or graph-animation before the copy group, so it is rarely the newest. The not-due slice found no transform
written without a key in any run (its only mismatches are a few other-half changes).

## 4. What was switched, and why

**Switched: actor-update, graph-animation, reference-3d** (collect proven; behind `CS_WRITER_COLLECT`, off by default because of
its cost, section 5). Zero transform and bone mismatches in all six observe runs, in and out of the window. Proof with collect on (observe plus those three collected, stage `rw-b3`, label `b3-col1`, all passed):

| Run | actor-update collected (stale transforms) | graph-animation collected | reference-3d collected | other |
|---|---|---|---|---|
| pose-watch | 633,601 (0) | 1,127,818 (0) | 0 | player palette sampled 1,818 of 1,819 updates, NPC 1,818; 1,800 groups, 0 engine reads outside a member; barriers 1,749 of 1,749; every round matched |
| ragdolls | 307,186 (0) | 586,193 (0) | 0 | shot passed |
| first-person-switch | 1,001,850 (0) | 1,768,320 (0) | 4 (0) | bursts load-in 1.15, pov-first 0.78, pov-third 0.58; shots passed |
| stall-walk | 720,451 (0) | 1,579,006 (0) | 6 (0) | 89,721 rounds and 31.1M jobs, every round matched; barriers 3,915 of 3,915 |
| crowd-anim | 6,490,826 (0) | 5,215,075 (0) | 0 | passed |

(The `b3-col1` build counted other-half mismatches as stale too: 13 to 1,156 for actor-update and up to 6 for graph-animation and
3 for reference-3d, all "O" mismatches with 0 transform mismatches; collect reads that half, so none drew a stale value. 8b12b04c2
counts transforms only.)

**Not switched:**

- **world-pass**: transform and bone mismatches after teleports and on stuck arrows (159 / 97 in first-person-switch, 213 / 141 in
  stall-walk), all in the window. Its NPC part is not needed (actor-update covers NPCs); its other movers are covered by graph
  animation or have the writers above.
- **player-3d**: 20-60 transform and bone mismatches a run with a teleport, in the window: the placement after `coc` moves the
  player's 3D without a publish. The player's rows are read live; a hook on the teleport placement (or skipping collect for one
  update after a load) would clear it.
- **havok-node**: tens of thousands of transform mismatches in every run (the children's propagation after the node write).
- **projectile**: 5 transform mismatches in ragdolls (arrows after they hit).

## 5. Cost

Census `native-vulkan+sched-census+sched-invariant`, uncapped (`--set 'saved_settings.Advanced={"Update Rate Cap"=0}'`), pose watch
and `dclf.stats` on, /O2; crowd-anim at 16 CPUs. Medians over each segment's drawn updates; "group" is barrier to group end
(`stall-group.csv`, `groupparts.py`). No build ran in these runs (`cpu_load`: no tools, other processes at most 3.6-8.1 CPUs).

**On the merged base, back to back** (base `rw-b3-base` = org_integration 2e12bec4f with decision 297; branch = d2a20ecc9, rw/b3
merged, collect off as shipped; then the same build with actor-update, graph-animation and reference-3d collected; labels `m2-*`,
no build running, other processes at most 3.4-5.0 CPUs):

| | base 2e12bec4f | branch (collect off) | branch, collect on |
|---|---|---|---|
| census 16 CPUs: updates/s still / turn / walk | 305 / 291 / 372 | 288 / 272 / 359 | 298 / 270 / 362 |
| ... group (barrier to end), still / turn / walk | 0.66 / 0.64 / 0.48 ms | 0.68 / 0.69 / 0.48 | 0.58 / 0.65 / 0.45 |
| ... WaitForFrameJobs, still | 1.49 ms | 1.57 | 1.66 |
| census 4 CPUs: updates/s | 174 / 169 / 236 | 174 / 166 / 244 | 158 / 152 / 211 |
| ... group | 1.26 / 1.23 / 0.84 ms | 1.26 / 1.27 / 0.81 | 1.27 / 1.27 / 0.88 |
| ... WaitForFrameJobs, still | 3.48 ms | 3.49 | 4.00 |
| crowd-anim n0 / n40 / n80: updates/s | 268 / 204 / 160 | 261 / 189 / 155 | 231 / 175 / 142 |
| ... group | 0.54 / 0.70 / 0.94 ms | 0.56 / 0.78 / 0.97 | 0.62 / 0.81 / 1.07 |
| ... WaitForFrameJobs n80 | 3.38 ms | 3.54 | 4.12 |

As shipped (collect off) the branch matches the base within run noise (16 CPUs 2-6% lower in one pair, 4 CPUs equal, crowd 2-7%
lower; the first dbcf32045 pairs below varied as much between two base runs). With collect on: 4 CPUs 9-11% fewer updates,
crowd-anim 11-14%, WaitForFrameJobs 0.5-0.7 ms longer, the group no shorter (16 CPUs 0.03-0.08 ms shorter).

**Earlier, on dbcf32045, back to back** (base `rw-b3-base` = dbcf32045, branch 8b12b04c2 with actor-update, graph-animation and reference-3d
collected):

| | base | collect on |
|---|---|---|
| census 4 CPUs: updates/s still / turn / walk (`b3t-u4`) | 172 / 168 / 241 | 154 / 148 / 215 |
| ... WaitForFrameJobs, still | 3.60 ms | 4.02 |
| ... group, still / turn / walk | 1.21 / 1.21 / 0.79 ms | 1.16 / 1.17 / 0.81 |
| census 16 CPUs: updates/s (`b3t2-u16` base, run after; `b3t-u16` branch) | 297 / 272 / 357 | 311 / 286 / 361 |
| ... group | 0.65 / 0.69 / 0.50 ms | 0.57 / 0.60 / 0.45 |
| crowd-anim n0 / n40 / n80, updates/s (`b3t-c`; base repeated as `b3t2-c`) | 282 / 204 / 174 (repeat 269 / 183 / 161) | 235 / 157 / 135 |
| ... group n80 | 0.98 ms (repeat 1.20) | 1.28 |
| ... WaitForFrameJobs n80 | 2.68 ms (repeat 2.81) | 3.63 |

**Which writer costs** (1d9424aa4, crowd-anim, run one after another): collect none 268 / 187 / 152 (equal to the base repeat:
publishing off costs nothing), graph-animation only 261 / 178 / 149, actor-update only 238 / 164 / 131 (WaitForFrameJobs n80 3.69
ms). Census 4 CPUs with collect none: 173 / 158 / 227, equal to the base.

**Reading.** The publishes cost more on the engine's job threads than they take off the copy group. actor-update adds one
`SampleRow` per NPC mover to Non render-safe AI (list 6, which Main::Update's frame-job wait joins) and a check to every node
update pass; the group still runs the row's other half (`StoreForwardSort` walks the ancestors there too) and every palette, so it is
no shorter (at 16 CPUs 0.05-0.08 ms shorter; at 4 CPUs and in crowds not). With 80 animating NPCs the update rate fell 15-20% on
dbcf32045 (11-14% on the merged base), at 4 CPUs about 10%. graph-animation is near free. Hence collect is off by default (decision 6): it pays only once the palettes, the
group's largest part, are collected too, and the publish is cut to the transform half.


## 6. Not done in this lead

- **Palettes.** Collecting them needs the palette made from the published bone worlds. Running the engine's palette update at the
  publish would change today's path too: the update is idempotent per frame counter, so a second change of the bones in the same
  counter period (a teleport, or a writer after the publish) would be skipped by both. The palette has to be CS's own computation
  (bone world times the skin data's skin-to-bone, as `kUpdateSkinInstance`, AE 0x140e4ff90, does) from the actor-update record's
  bones, with CS's own previous palette. The bone data is already published and proven in observe mode (0 bone mismatches for
  actor-update in every run).
- **Roots** (`SampleRoots`: dependents' sun entries and fade nodes) and the row's other half: their writers (fade, LOD, emittance)
  do not publish.
- **Shading rows, controller outputs, actor-attached lights, master particle removal**: not started. The lights move with the actor's
  subtree, so actor-update's publish point (list 6) is where an actor's light world would be published.
- **The first-person rows** (`TakeRootViews`, main thread at the game half) are unchanged.

## 7. B4 handoff: the choke points

- **NPC poses have one writer per update: AE 37371 -> 37976 in Non render-safe AI.** B4's back buffer for NPC locals and worlds can
  redirect that pass (or copy after it, which is what actor-update does) rather than the Cell animations pass the plan named. The
  generate's local writes (`FUN_140bc2fe0`, list 3) are unchanged.
- SE: the same writer is SE 36951 +0x66 (measured in the SE native-vulkan quick run's census: 2,323 of 2,525 NPC root updates).
- The player's are 40522 +0x94 (third person) and the first-person update after stage 7 in the same function.
- Non-actor animated references: graph animation (19726 / 20120), then the animated-reference pass (18894 +0x11A), which may move
  them again.
- What else writes poses between two updates, measured: nothing for NPC bones (graph place's check: 0 changes in every run); the
  player and loaded objects at teleports; Havok-driven children; stuck projectiles.
- The publish cost per NPC is one `SampleRow` per mover (no bones outside observe mode), on the list 6 job threads.
- The records' sequence numbers are the tag. B5 replaces "since the last sampling job" with "since the last lane step".

## Runs

/O2 (`build/Opt`), `CS_TEST_BACKGROUND=1`. Stages `rw-b3` (the branch), `rw-b3-base` (dbcf32045, then 2e12bec4f after the merge) and
`rw-b3-se` (SE), all deleted after. Observe runs set `cs.writer_observe=true`; census runs are uncapped with the pose watch and
`dclf.stats`; their only failures are the invariant's known I-1 / I-2 limits.

| Config | Build | Label | Result |
|---|---|---|---|
| native-vulkan quick, pose-watch | first observe builds | `b3-obs1` to `b3-obs4` | found that NPCs had no publish (the Dynamic node pass does not update them), then the NPC census (section 2) |
| pose-watch, ragdolls, first-person-switch, stall-walk | observe build, actor-update on node passes | `b3-ob5` | passed; superseded by `b3-ob6` (no exit totals yet) |
| pose-watch, ragdolls, first-person-switch, stall-walk, crowd-anim, census 4 CPUs | observe build (577793a99's code) | `b3-ob6` | all passed (census: invariant limits); section 3 |
| the same five but census, observe and the proven writers collected | 577793a99 | `b3-col1` | all passed; section 4 |
| native-vulkan, guest, d3d11, native-d3d12 quick; native-vulkan+pose-watch | 8b12b04c2 (collect on by default then) | `b3-v1` | passed; player and NPC palettes sampled 1,819 of 1,820 updates, 0 engine reads outside a member, every round matched, barriers 1,751 of 1,752 at exit (the last round in flight) |
| SE 1.5.97 d3d11, native-vulkan, guest quick | 8b12b04c2 | `b3-se` | passed (`game.save=SETest`, TressFXSSE off, shot references off; `*TerrainHelper.esp` was already in the SE profile and left as found); SE's NPC writer SE 36951 +0x66, barriers 101 of 101 |
| census 16 / 4 CPUs, crowd-anim, back to back | base dbcf32045, then 8b12b04c2 (collect on) | `b3t-*` | section 5; base u16 ended with no fault record mid-run, rerun `b3t2-u16` |
| census 4 CPUs, crowd-anim | 1d9424aa4 with collect none / actor-update / graph-animation; base again | `b3n-*`, `b3a-c`, `b3g-c`, `b3t2-c` | section 5 |
| native-vulkan quick | 1d9424aa4 (collect off) | `b3-v2` | passed |
| merge | org_integration 2e12bec4f into rw/b3 | d2a20ecc9 | clean, no conflicts |
| census 16 / 4 CPUs, crowd-anim, back to back | base 2e12bec4f, branch d2a20ecc9 (collect off), branch with collect on | `m-*` | void from the branch's first run: another agent's build saturated the CPUs (82 s at 4 CPUs); rerun as `m2-*` |
| the same | the same | `m2-*` | section 5 |
| `-DSC_UNITY_BUILD=OFF` (Dev-Fast, `build/NoUnity`) | d2a20ecc9 | | built clean (no run going) |
| native-vulkan, guest, d3d11, native-d3d12 quick; native-vulkan stall-walk, pose-watch, first-person-switch, crowd-anim | d2a20ecc9 (collect off) | `m-v` | all passed (d3d11 and native-d3d12 have no shot reference at this base, so their shots are unchecked). pose-watch: player and NPC palettes sampled 1,817 of 1,818 updates, 1,800 groups, 0 engine reads outside a member, barriers 1,749 of 1,749, every round matched. stall-walk: 89,974 rounds, 31.2M jobs, every round matched, barriers 3,926 of 3,926 |
| native-vulkan+pose-watch, observe plus the three collected | d2a20ecc9 | `m-obs` | passed; actor-update 638,043 collected, graph-animation 1,129,675, 0 transform or bone mismatches, 0 stale |
| SE 1.5.97 d3d11, native-vulkan, guest quick | d2a20ecc9 | `m-se` | passed (as `b3-se`) |

## Decisions made by the agent (to confirm)

1. **Records keyed by FrameValues' move keys**, through an index the chain keeps beside its own: a writer's key names exactly the
   movers the copy group would sample for it, and no new walk of the scene graph is needed at the writers.
2. **Collect takes only the transform half of a row.** The other half (sun entry, fade node, forward sort, layer fade node) is owned
   by fade, LOD and emittance writers that do not publish; observe mode shows it changing after every value writer.
3. **actor-update replaces the plan's Cell animations choke point for NPCs**: the measured NPC writer is AE 37371 -> 37976 in Non
   render-safe AI (section 2). It is hooked through the node pass bodies (vtable slots, both runtimes) and `NiAVObject::Update`, and
   only an NPC's 3D root counts (every skeleton node names its actor).
4. **Graph animation is a value writer**, not only a key: the objects it animates change at it and match the copy group after it.
5. **A writer is switched only with zero transform and bone mismatches in the collect window in every observe run**: actor-update,
   graph-animation and reference-3d. world-pass, player-3d, havok-node and projectile stay on the old path.
6. **Collect is off by default** (`CS_WRITER_COLLECT` unset): the proven writers cost more on the engine's job threads than they take
   off the copy group (section 5). The switch stays per writer for B4 and for collected palettes, which would take the larger part
   of the group's work.
7. **Palettes are not collected** (section 6): running the engine's palette update at the publish would change today's path too.
8. **Observe mode is a diagnostic switch** (`CS_WRITER_OBSERVE=1`), with its totals at the exit step.

## Open items and risks

- **Collected palettes**: CS's own palette from actor-update's published bones (section 6). Without it collect cannot pay for
  itself.
- **The publish's cost**: a full `SampleRow` per mover (the forward sort walks the ancestors) on list 6's job threads, and the
  collect path still reads the other half. A cheaper publish (world, previous world and bound only) would halve it.
- **player-3d** after teleports, **havok-node** children, **projectile** attaches: each needs a hook at the real last writer
  (the teleport placement, the propagation after `FUN_140ea55a0`, the stuck projectile's attach).
- **Physics plugins**: CBPC and HDT-SMP were loaded but the test NPCs (guards, townspeople, bandits) show no bone change after their
  list 6 update. A scene with SMP hair or CBPC bodies must be observed before palettes are collected.
- **The node pass detours** run on every `UpdateDownwardPass` and `UpdateSelectedDownwardPass` of the engine while actor-update is
  wanted (a userData load and a type check per call; a `Get3D` on actor nodes). They are installed only with observe or collect on.
- **The index and records** grow with the kept movers (one record per published geometry) and are dropped with them; `Clear` runs
  with the chain's.
- A base census run (`b3t-u16`) ended with no fault record mid-run (dbcf32045, no writer publish code); its rerun passed. Not seen
  with the branch.

## Proposed decision-log line

298 (or next). **rw-b3: writers publish, observed; collect built and left off** ([rw-b3.md](rw-b3.md)). `DCLF::WriterPublish` keeps a
record per moved geometry, written at each value writer's end through FrameValues' move keys; observe mode (`CS_WRITER_OBSERVE=1`)
compares every due mover's live row and bone worlds with its newest record and names every mismatch, and collect
(`CS_WRITER_COLLECT`) lets the sampling job take a due mover's transform from a collected writer's record of this update. The NPC
census found that NPC world transforms are written in Non render-safe AI (list 6: AE 37371 -> 37976 / SE 36951), not in the Cell
animations pass the plan named; that point is B4's NPC choke point. Over pose-watch, ragdolls, first-person-switch, stall-walk,
crowd-anim and the 4-CPU census, actor-update, graph-animation and reference-3d had 0 transform and 0 bone mismatches (11.3M
actor-update checks in crowd-anim) and collect with them drew no stale transform; world-pass and player-3d mismatch after teleports,
havok-node on every Havok-driven child, projectile on stuck arrows, so they stay on the old path. Collect stays off by default: the
publishes cost more on list 6 than they take off the copy group (on the merged base, back to back: crowd-anim 11-14% fewer
updates, the 4-CPU census 9-11%, WaitForFrameJobs 0.5-0.7 ms longer, the group no shorter; actor-update is the cost); as shipped
the branch matches the base, and it pays only once palettes are CS's own computation from the published bones. Stage A's proofs
hold; quick in four modes, the functional suite and SE quick passed; the non-unity build is clean.
