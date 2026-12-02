# snapobj: the simulation publication's object family (phase 3, lead B)

Leads `snapobj` (stopped by the PC reset at 12:48) and `snapobj2`, branch `fix/snap-objects` (org_integration dd5cf1db6), worktree
`org-port-worktrees/snapobj`. Spec: [snapsim-design.md](snapsim-design.md) sections 2.3 and 6, "Lead B". Model:
[snapact.md](snapact.md). Ids are Address Library ids, SE / AE.

## What was built

Everything is behind `CS_SIM_SNAPSHOT` and `CS_SIM_SNAPSHOT_FAMILIES` (family `objects`). With the switch off nothing below is
hooked and the readers read as before.

### Movers: object records (`Core/Gpu/WriterPublish.{h,cpp}`, namespace `Objects`)

A geometry FrameValues draws that no actor owns publishes its placement row's transform half (world, previous world, bound) and
flags on the writer's thread, after the write. The geometry is found through WriterPublish's move-key index (the keys FrameValues
marks movers due with).

| Source | Writer | Thread |
|---|---|---|
| graph-animation | `SWF_MOVE_GRAPH_ANIMATION` (SE 19726 / AE 20120) | Cell animations |
| world-pass | `SWF_MOVE_SELECTIVE_UPDATE`, reference key: the animated references pass (SE 18463 / AE 18894 +0x11A) | Cell animations |
| dynamic-pass | the same event, node key: the Dynamic node's pass (SE 18458 / AE 18889 +0xF5), published for each child | Cell animations |
| reference-3d | `Update3DPosition` (SE 19115 / AE 19517) | caller |
| projectile | `Projectile::Update3D` (SE 42946 / AE 44126) | main |
| havok-job | Animated cell object update (SE 38143 / AE 39100): at the job's end, every node Havok wrote during it and the reference above it | list 6 |
| havok-other | a Havok node write (`FUN_140ea55a0`) outside that job, at once | any |
| feature-move | DCLF features' move reports (`Extensions::PushReservedMove`: tree wind, particle systems' ordered nodes) | any |
| graph-place | `SWF_MOVE_ANIMATION_GRAPH_PLACE` (SE 36373 / AE 37364): it never named a drawn non-actor geometry | list 3 |

- The publish order is taken **before** the row is read, so a record read during another writer's write never comes out newest.
- Lane records enter the step at the seal; main-thread records (projectiles) at every take. Geometries FrameValues stops drawing
  leave at the next seal.
- **Read** (`FrameValues.cpp`): a listed non-actor geometry with a record takes its transform half and flags from the sealed step's
  record; the other half stays live (family C). A new table makes the movers of the records it changed due, as the actor family does.

### Material controllers: property records

The four material controllers' `Update` are detoured: `BSLightingShaderPropertyFloatController` (SE 101371 / AE 108364),
`...ColorController` (101405 / 108398), `BSEffectShaderPropertyFloatController` (101422 / 108415), `...ColorController`
(101439 / 108432). After each update the target property publishes its controlled shading inputs (`ControlledShading`,
`Core/Shading/LightingConstants.h`): the material (a key), the Lighting emissive multiplier and material alpha, or the effect
material's base alpha. A publish equal to the property's last is dropped (99.5% of the updates). The alpha-test controller
(101454 / 108448) targets an `NiAlphaProperty` and is only counted.

- **Read**: `SampleShadingRows` sets a `ControlledShadingScope` with the property's newest published inputs; `SampleShading` and the
  effect port's sampler take the multiplier and alpha from it while its material is the property's.
- **Properties are read latest-wins, not from the sealed step.** With the sealed step's record, first-person-switch failed twice in
  read (first-person hands bright for one frame at the load-in and at the view switch: `so3-rd`, `so3-rd2`); read without property
  records passed (`so3-rdx`), and latest-wins passed twice (`so3-rd3`). A property sealed one step behind the live structure mixed
  steps in one row. The step's property maps are still built (observe counts the lag against them); readers move to them once family
  C seals the structure with the step. `ParticleSnapshots` uses the same rule.
- **The emissive colour stays a live read.** Properties point at shared colours that other writers change: in first-person-switch
  1,832 effect-property reads differed from the record in colour only (the magic hands' emittance, re-pointed by `FUN_141480fc0` and
  written outside the controllers).

## Results

### Observe (native-vulkan, /O2, `CS_SIM_SNAPSHOT_FAMILIES=objects`)

Rows: a listed non-actor geometry compared with its newest record, by the record's source; mism.: transform or flags differ. All
runs passed.

| Config | graph-animation rows / mism. | world-pass rows / mism. (published later by graph animation) | havok-job rows / mism. | feature-move mism. | properties rows / mism. |
|---|---|---|---|---|---|
| native-river | 926,324 / 0 | 1,257 / 165 (169) | 12,821 / 0 | 4 | 17,000 / 0 |
| forest-walk | 1,933,348 / 0 | 2,116 / 253 (257) | 54,551 / 0 | 4 | 32,600 / 0 (102 material swapped) |
| pose-watch | 1,114,819 / 0 | 779 / 309 (317) | 64,463 / 0 | 8 | 5,500 / 0 |
| ragdolls | 585,574 / 0 | 781 / 326 (334) | 34,152 / 0 | 8 | 2,960 / 0 |
| first-person-switch | 1,736,413 / 0 | 1,268 / 170 (174) | 82,500 / 0 | 10 | 21,550 / 0 |
| stall-walk | 1,542,129 / 0 | 2,837 / 485 (489) | 54,019 / 0 | 4 | 26,600 / 0 (102 material swapped) |
| lane-combat | 1,164,958 / 0 | 782 / 325 (333) | 68,514 / 0 | 8 | 5,700 / 0 |
| crowd-anim | 2,601,657 / 0 | 2,613,429 / 734,551 (434,122) | 386,398 / 16 | 10,734 | 23,100 / 0 |

reference-3d, havok-other and dynamic-pass: 0 mismatches outside crowd-anim (reference-3d there: 2,622, all previous world).
Projectiles: ragdolls 2 of 504 rows (13 reattached arrows counted apart); lane-combat 43 of 744 (before reattached arrows were
counted apart).

**What the remaining mismatches are:**
1. **A write that graph animation publishes later.** Every world-pass mismatch was followed by a graph-animation publish of exactly
   the live values read ("different" 0 in every run), 5-20 ms later. Skinned salmon and banners (their bound), the windmill's wheel
   and the snow drifts (world). Something sets these values after the step's world pass, and the next graph animation republishes
   them unchanged. Read draws the step's world-pass record for them, consistent with the rest of the step (design 2.1's pairing). In
   crowd-anim every main-only pass (about 6 a lane step) reads the same state, hence the counts. The writer is not identified (left,
   item 1).
2. **Render-side values**: the previous world and the moving flag come from what the last render drew (`DrawnPreviousWorld`,
   native), not from an engine write (crowd-anim's reference-3d and havok-job previous-world mismatches; butterflies' flags).
3. **Detached and reattached 3D** (family C), counted apart: a cell's 3D that left the scene graph (402-689 a run), arrows attached
   to what they hit.
4. **Particle ordered nodes** (feature-move, the cooking pots' steam): 4-10 rows a run, under 0.015 units.
5. Properties: 0 value mismatches. "Material swapped": the property got another material after its record, so readers ignore it.

### Read

`read` (`CS_SIM_SNAPSHOT_FAMILIES=objects`) passed: quick in native-vulkan, guest and native-d3d12 (shots against the references),
native-river (UV-scroll water and mill; shots looked at), forest-walk, ragdolls, lane-combat, stall-walk, pose-watch, and
first-person-switch twice after the latest-wins change. forest-walk's bursts (foliage) match the observe runs'. Rows from object
records: 70k (quick) to 2.0M (forest-walk) a run; property inputs: 347 (quick) to 18,600 (first-person-switch) slot samples.
ShadowBuild's UV-scroll index is not moved (left, item 2), so shadow UV scroll reads as before.

### Off

quick in d3d11, guest, native-vulkan and native-d3d12 with the switch off: passed against the references (`so3-off-*`).

### Cost (crowd-anim, native-vulkan, 16 CPUs, `read` against `off` of the same build)

Updates a second per segment (stall.py), update p50 in ms. No CPU saturation reported; one sample per version per pair.

| Pair | `off` n0 / n40 / n80 | `read` n0 / n40 / n80 | Other (off -> read) |
|---|---|---|---|
| 1 | 618 / 477 / 530 (1.3 / 1.8 / 1.9) | 621 / 497 / - (1.3 / 1.7) | read's n80 segment did not register; tail 2.49 -> 2.14 ms a step; copy group 528 -> 512 us |
| 2 | 618 / 464 / 436 (1.3 / 1.8 / 2.2) | 570 / 464 / 440 (1.4 / 1.8 / 2.0) | tail 2.45 -> 2.52 ms a step; list-4 wait 1.64 -> 1.71 ms; copy group 557 -> 464 us |

Read against off is within the run-to-run spread (off's own n80: 530 and 436). Publish cost on the writers' threads in crowd-anim:
graph animation 0.55, world pass 0.31, Havok job 0.32, feature move 0.66 us a publish; 0.4-0.9 us a changed property publish; seals
62-105 us.

The changed `.cpp` files compile on their own (WriterPublish, FrameValues, LightingConstants, EffectProperty, SceneEvents with their
unity unit's flags); XSEPlugin.cpp is built outside unity files.

## Answers to the open questions

1. **The Havok children's propagation runs inside Animated cell object update.** Publishing every node Havok wrote during the job,
   and its reference, at the job's end gave 0 mismatches over 12,821-386,398 rows a run (crowd-anim's 16 are render-side previous
   worlds). rw-b3's publish at the node write missed the children (40k-185k mismatches). Havok node writes outside the job
   (940-30,973 a run, most in lane-combat and stall-walk) name almost no drawn non-actor geometry (0-12 records a run).
2. **The controlled-property list is cheaper collected at the update.** A lane step has about 3,100 controller updates on 1,040
   distinct properties (max 1,433), of 2,409-2,810 controlled properties in a run, and 99.5% of updates leave the inputs unchanged. A
   list built at attach would sample every controlled property each step and has to follow attaches, detaches and runtime controller
   edits (`PrependController`, `RemoveController`). The detour reads and compares a few fields per update and publishes only changes.
3. **Writers no hook sees**: (a) the write ahead of graph animation (item 1 above); (b) external emittance colours (`FUN_141480fc0`
   and writes to shared colours); (c) plugin transform writes through SWF (`SWF_FIELD_TRANSFORM`) and `PrependController`'s node,
   which DCLF marks due but which publish nothing; (d) cell detach and projectile attach (family C). Due movers with no record:
   1,516-5,807 a run, mostly content sampled for the first time (waterfalls, foam, doors, fires) and new movers.

## What is left

1. The writer ahead of graph animation: find it (Ghidra, the non-actor animation path between one Cell animations and the next)
   and publish there, or accept the pairing as is.
2. ShadowBuild's UV-scroll index with the shadow materials' texcoords (rc.md), and TextureTransformsPool: not done. Plan: the
   Lighting float controller's texture-transform types (> 0x13) and the effect float controller publish both texcoord sides per
   material with the property record; the step carries `Lane::TextureStep`'s index; ShadowBuild and TextureTransformsPool read the
   record's side.
3. Material captures (`MaterialPort::PushCapture` from `MaterialWrites::NoteWritten`) still read the material live on the scene pass.
4. The emissive colours (external emittance) and temp effects (SE 40376 / AE 41390, main thread): not published.
5. Particles: scene particle data is already writer-published (`ParticleSnapshots`, a triple buffer per system written at the
   system's update), so the sampling reads no particle array; it takes the newest snapshot, not the sealed step's. Master particle
   systems (SE 18716 / AE 19206, 18717 / 19208) are not tied to the step.
6. Property records live until a cell clear: a freed property's record stays (keyed by address; the material check guards reuse).
7. WriterPublish's per-writer observe hooks (`CS_WRITER_OBSERVE`) are not collapsed into the publication; observe now covers the same
   writers for objects, with the late-publish and per-source diagnostics.

## Decisions made here (to confirm)

- **Properties publish at each controller's end, not at Cell animations' end**: the controller's thread right after its write is
  the writer's own point, needs no job-end callback, and observe saw no later writer (0 value mismatches).
- **Properties are read latest-wins** until family C seals the structure (evidence above).
- Animated cell object update is detoured directly, installed after the lane's detour so it runs outside the writer span:
  `Lane::SetAfterWriter` holds one callback, which the actor family uses.

## Runs

/O2 `build/Opt`, `CS_TEST_BACKGROUND=1`. Stages `snapobj` (until the roster marked the old lead finished) and `snapobj2`; SE
`snapobj2-se`. All deleted at the end.

| Config | Label | Result |
|---|---|---|
| native-river observe (diagnostic builds) | `so2-ob`..`so2-ob8` | passed; publish order, detached 3D, late-publish and per-source diagnostics, graph place |
| native-river, forest-walk, pose-watch, ragdolls, first-person-switch, lane-combat observe | `so2-ob9-*` | passed; table |
| first-person-switch, forest-walk, ragdolls, stall-walk, crowd-anim observe (colour out of the record, reattached arrows apart) | `so3-ob-*` | passed; table |
| quick (native-vulkan, guest, native-d3d12), native-river, forest-walk, ragdolls, lane-combat, stall-walk, pose-watch read | `so3-rd-*` | passed |
| first-person-switch read, sealed property records | `so3-rd`, `so3-rd2` | failed: first-person hands bright for a frame |
| first-person-switch read, no property records | `so3-rdx` | passed |
| first-person-switch x2, quick read, latest-wins properties | `so3-rd3-*` | passed |
| crowd-anim off / read | `so3-cost-*`, `so3-cost2-*` | passed; cost table |
| quick off, four modes | `so3-off-*` | passed against the references |
| SE quick: native-vulkan read and off, guest read, d3d11 off | `so-se-*` | passed (shot references off); SE 20120 and 39100 publish: 53,194 object rows and 235 property samples from records in the read run |

Crashes or hangs: none.

## Proposed decision-log line

(next). **snapobj: the simulation publication's object family** ([snapobj.md](snapobj.md)). Non-actor movers publish their rows'
transform half at graph animation, the cells' world passes, reference moves, projectiles, feature move reports and Animated cell
object update's end (the Havok children's propagation is inside that job: 0 mismatches); the four material controllers publish their
properties' emissive multiplier and alpha after each update (collected at the update; changes only). `observe` found 0 mismatches for
graph animation, Havok, reference moves and properties over eight configs; the world pass's remainder is a write graph animation
republishes a step later, and render-side previous worlds and detached and reattached 3D are named apart. `read` draws objects from
the sealed step and properties latest-wins (sealed properties beside the live structure flashed first-person hands) with shots
unchanged, no slower than `off` in crowd-anim. Default stays `off`. Left: the writer ahead of graph animation, ShadowBuild's
UV-scroll index with the texcoords, material captures, emissive colours, temp effects, master particles.
