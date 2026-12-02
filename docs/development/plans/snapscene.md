# snapscene: the simulation publication's scene family (phase 3, lead C)

Lead `snapscene`, branch `fix/snap-scene` (org_integration a9dc20da2), worktree `org-port-worktrees/snapscene`. Spec:
[snapsim-design.md](snapsim-design.md) sections 2.4, 6 ("Lead C") and 7. Models: [snapact.md](snapact.md), [snapobj.md](snapobj.md).
Ids are Address Library ids, SE / AE.

**Scope landed this round:** the rows' other half (sun entry, fade node, forward sort) as the scene family, `observe` and `read`;
scene lights `observe` only. **Not started:** the structure delta (SceneCapture, FrameRequests, PrimaryCull, Classification,
LodSegments, LocalLightCull's filter), lights `read`, `free`, the removal (section 7). Main starts a follow-up lead for those.

## What was built

Everything is behind `CS_SIM_SNAPSHOT` with `scene` in `CS_SIM_SNAPSHOT_FAMILIES`. With the switch off nothing is registered and
the readers read as before. No new engine hook: the family only reads.

### The rows' other half (`Core/Gpu/ScenePublish.{h,cpp}`, `FrameValues.cpp`)

A placement row has two halves. Families A and B publish the transform half. The scene family publishes the other half: the sun
entry (the listed root's bound), the LOD fade node (centre, LOD type bits, hold) and the forward sort key (ordered or fading node
centre, leaf ordinal). Those come from roots' bounds, fade nodes and structure.

- **Kept set.** FrameValues' sampling job hands the scene family its kept geometries (movers, and roots' dependents with the root
  as listed root), keyed by (geometry, listed root), whenever a plan changes the set (`HandKeptSet`). The set holds engine
  references; they go to the retire lane's engine side when the last step holding the set lets go.
- **Seal.** At `Publication::Seal` (main thread, the step's writers done) every kept geometry's other half is read in parallel
  into the step's table, with FrameValues' own row helpers (`SampleSceneRecord`). The main-thread entries (the player's and
  projectiles') and a fade-node index are made once per kept set.
- **Take.** Between seals the take reads again (into an overlay, by entry): the player's and projectiles' geometries (the main
  thread writes them when decoupled), and the geometries under a fade node whose current fade, door state, LOD level or LOD type
  changed since the seal. DCLF's fade events (`SceneEvents.cpp`: OnVisible/fade update, LOD level, LOD type, fade reset) and S8's
  tree LOD fix-up (`SideEffects.cpp`) call `ScenePublish::NoteFade`.
- **Read.** `SampleListed` and `SampleRoots` take the other half (and the layer's fade node) from the job's step. A geometry with no
  record reads live and is counted. A new table marks the keys whose record changed due (`MarkDue`), as A and B do.
- **Observe.** The same sites compare the live other half with the job's step, by field (sun entry, fade centre, fade bits, sort
  centre, sort key, layer fade) and by pass kind (lane pass, main-only pass), and name the first 40.

### Lights (observe only)

At the seal the shadow scene node's active and shadow lights are recorded (NiLight world translation, radius, fade, diffuse; BSLight
lodDimmer; hidden). Light Limit Fix's native capture (`ReadLights` from `CaptureLights`) compares each light it takes with the newest
step's record, by owner (player, actor, other reference, none).

## Results

### Observe (native-vulkan, /O2, `CS_SIM_SNAPSHOT=observe`, families `scene`)

Items are SampleListed rows, roots SampleRoots' dependents. "Differ" = a live read differed from the job's step.

| Config | items lane: checked / no record / differ | items main-only: checked / differ | roots lane: checked / differ | lights checked / no record / differ |
|---|---|---|---|---|
| quick | 159,000 / 22,418 / 0 | 1,200 / 410 | 216,593 / 0 | 1,540 / 440 / 0 |
| lane-combat | 2,775,150 / 38,422 / 0 | 0 / 0 | 3,220,709 / 0 | 20,588 / 364 / 4 |
| pose-watch | 2,324,791 / 36,814 / 0 | 1,267 / 500 | 3,064,143 / 0 | 18,420 / 380 / 0 |
| ragdolls (two runs) | 1,225,764 / 37,242 / 0 | 2,449 / 942 | 1,639,145 / 0 | 10,270 / 820 / 0 |
| first-person-switch | 3,371,978 / 45,639 / 0 | 0 / 0 | 5,336,458 / 0 | 27,552 / 374 / 0 |
| stall-walk (fade notes on) | 3,179,155 / 108,329 / 229 | 1,776 / 100 | 4,932,760 / 3 | 23,994 / 878 / 0 |
| cadence-drop-cells | 4,887,367 / 66,101 / 492 | 2,271 / 0 | 7,187,204 / 1 | 44,153 / 769 / 10 |
| lod-view | 3,160,697 / 57,483 / 4 | 0 / 0 | 5,586,818 / 3 | 14,462 / 341 / 0 |
| lane-tour2 | 2,816,202 / 42,145 / 218 | 10,863,498 / 856,261 | 3,971,884 / 0 | 486,888 / 559 / 16,239 |
| menu-scenes | 2,676,672 / 48,143 / 0 | 1,340 / 0 | 3,682,062 / 0 | 24,400 / 370 / 0 |

What the differences are:
1. **Lane passes: 0 in six configs.** The rest (4-492 a run) are fading animals and critters at the edge of view: wolves and deer
   whose forward sort key switches when their fade-in starts, butterflies' LOD type bits. Their fade writer is not one of the fade
   events above (likely Actor::SetAlpha, SE 37777 / AE 38722, on the VM thread, or a fade start outside the hooked functions).
   Read mode draws that sort key or LOD type at most one lane step late. Not chased (item 4 below).
2. **Main-only passes: the step's lag.** Every named case is a lane-written object read beside an outstanding tail or after the
   next lane pass's list 4: NPCs and animals (world pass), banners and the windmill (graph animation), fires and snow drifts
   (Particles' bounds). Read mode draws the sealed step, the same pairing as A's and B's transform halves (design 2.1).
   lane-tour2 has ten main-only passes per lane step in its dialogue and menu segments, hence its counts.
3. **No record (1-3%)**: the plan's written items (sampled once when a structure walk lists them) and settling items, which are
   not in the kept set, and geometries that joined after the seal. They read live in read mode. They belong to the structure delta.
4. **Lights**: 0 differences outside lane-tour2 and a handful (radius and lodDimmer, flicker in list 4 after the seal; the
   player's torch lodDimmer). No record = lights the queued-light step adds at the capture, after the seal. lane-tour2's 16,239
   are the same step lag in its main-only passes.
5. Duplicates: about 978 geometries are kept both as a mover and as a root's dependent, under the same listed root (one record).

### Read (`CS_SIM_SNAPSHOT=read`, families `actors,objects,scene`)

quick in native-vulkan, guest and native-d3d12 passed against the references; lane-combat, stall-walk, lod-view, pose-watch and
first-person-switch (rerun) passed; shots looked at (third-1, lod-view south). Rows took their other half from records 99%+
of the time (first-person-switch 9.90M from records, 34k live). Two configs failed on burst checks that also fail with the switch
off: first-person-switch's load-in flicker (`off1`, spike 43) and menu-scenes' exit-journal flicker (`off2`, spike 93; read passed
once of three, observe failed once). Neither is this change.

### Off and SE

- SE 1.5.97 quick: native-vulkan read and off, guest read, d3d11 off passed (shot references off). SE native-vulkan read took
  191,614 other halves from records, 1,128 live.
- The changed `.cpp` files compile on their own: ScenePublish, FrameValues and SceneEvents with their unity unit's flags; the
  others (SideEffects, LightLimitFix, XSEPlugin) are built outside unity files.

### Cost (crowd-anim, native-vulkan, 16 CPUs, overlapped; one sample each)

**Not clean timing:** another session's compiles used up to 11.5 of 16 CPUs in every run, under my hold. Updates a second
(n0 / n40 / n80), from stall.py.

| Run | off | read actors,objects | read all three | Join work (main thread, per join) |
|---|---|---|---|---|
| first series (seal 605 us) | 358 / 247 / 211 | 354 / 226 / 182 | 330 / 218 / 184 | 0.38 / 0.48 / 1.07 ms |
| second series (seal 235 us) | 398 / 274 / 223 | 374 / 259 / 238 | 367 / 260 / 209 | 0.38 / 0.46 / 0.70 ms |

The seal reads about 3,500 kept geometries in crowd-anim: 235 us a seal on the main thread (162 us reading, the rest comparing),
after the second build stopped re-walking ownership and the fade index every seal. That is the family's cost: +0.25 ms of the
join's main-thread work per lane step. Takes cost 6-10 us. Read against read-without-scene is within the spread here; a quiet
pair is still owed.

## What is left (for the follow-up lead)

1. **Cheaper seal.** Read only roots whose inputs changed: the step's A/B publishes (keys) plus fade notes, and full reads on a
   new kept set. Or cache each entry's ancestors (ordered node, fade node on chain) per kept set; the parent walk with an RTTI test
   per level is most of the 162 us. Needed before `free`, where the seal is the only place these reads run.
2. **The structure delta** (design 2.4, M3/M4h/M4i/M4l): written items (no record today), SceneCapture's scene-lane captures,
   frame-start captures, cut plans, coordinator walks, LOD segments, LocalLightCull's filter. DCLF's SceneEvents already pushes
   every structural and property edit from the writer's thread; the delta would capture the edited roots at the join and at those
   events instead of walking live in members.
3. **Lights read**: Light Limit Fix's capture taking position, radius, fade and colour from the seal's record for lights the lane
   writes (NPC-attached, Havok lanterns), live for main-thread ones (player, projectiles, queued adds); NativeCasters' set after
   the engine's caster calculation (engine code reading light worlds: a U2 case).
4. **The fade-in writer** of item 1 above; `NoteFade` from it would make lane passes 0.
5. **Fade events off the main thread**: 18-60% of `NoteFade` calls come from other threads (the culls' OnVisible on job threads);
   in `free` the take re-reads those entries on the main thread while such a writer may run. Today it is harmless (locks kept).
6. `free` and section 7's removal, with U1's plugin window (snapact item 3).

## Decisions made here (to confirm)

- **The other half is the scene family's**, published at the seal, not at A's and B's writers: the writers do not own the
  roots' bounds, fade nodes and structure, and the seal is the one point where all of the step's writers are done.
- **Main-thread entries and fade changes are re-read at the take**, so the player, projectiles and fades are not a lane step late.
- **Records are keyed by (geometry, listed root)**: a geometry can be listed twice.
- **The exit-journal and load-in flickers are pre-existing** (fail with the switch off).

## Runs

/O2 `build/Opt`, stage `snapscene` (`snapscene-se` on SE), `CS_TEST_BACKGROUND=1`. Both stages deleted at the end.

| Config | Build | Label | Result |
|---|---|---|---|
| native-vulkan quick, observe (warm-up) | 634a1ca85 | `sc-warm` | passed; first counts (projectiles lagged: then re-read at takes) |
| quick, lane-combat, pose-watch, ragdolls, first-person-switch, stall-walk observe | (geometry, root) keys | `ob1-*` | passed; table |
| stall-walk, cadence-drop-cells, lod-view, lane-tour2, menu-scenes, ragdolls observe | 9dcf6ed70 | `ob2-*` | passed except menu-scenes (exit-journal flicker, pre-existing) |
| quick x3 modes, first-person-switch, lane-combat, stall-walk, lod-view, menu-scenes, pose-watch read | 9dcf6ed70 | `rd1-*` | passed except first-person-switch and menu-scenes (burst flickers) |
| first-person-switch read x2, off; menu-scenes read x2, off x2 | 9dcf6ed70 | `rd2*`, `rd3*`, `off1-*`, `off2-*` | read fps passed; off fps failed load-in; menu-scenes failed 1 of 2 read and 1 of 2 off |
| SE quick: native-vulkan read and off, guest read, d3d11 off | 9dcf6ed70 | `se-*` | passed |
| crowd-anim off / read A+B / read all | 9dcf6ed70, then the seal fix | `cost-*`, `cost2-*` | passed; CPUs saturated by another session's compiles |

Crashes or hangs: none.

## Proposed decision-log line

(next). **snapscene: the scene family publishes the rows' other half** ([snapscene.md](snapscene.md)). FrameValues hands its kept
geometries to the scene family, which reads their sun entry, fade node and forward sort at the lane's seal, and re-reads the
player's, projectiles' and fade-changed geometries at each take (DCLF's fade events). `observe` over 11 configs: 0 lane-pass
differences in six, the rest fading animals' sort keys (4-492 a run, a fade writer not hooked); main-only differences are the
sealed step's lag, as for A and B. `read` (all three families) passes quick in three modes and SE, with shots unchanged; the
seal costs 235 us of main thread a lane step at crowd-anim. Lights are observed only. Left for a follow-up lead: a cheaper seal,
the structure delta, lights read, `free` and the removal. Default stays `off`.
