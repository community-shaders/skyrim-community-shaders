# rw-b2: shrinking the joins (read window elimination, Stage B, B2)

Lead `rw-b2`, branch `rw/b2` (org_integration dbcf32045), worktree `org-port-worktrees/rw-b2`. /O2 builds (`build/Opt`: the
Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170 unless marked, RTX 5080. Spec:
[read-window-elimination.md](read-window-elimination.md) section 3.3, B2. B2's first item (stages 5-9 and the mask clear at the
copy group's end) was Stage A's A4 (decision 295). rw-b3 worked on B3 beside this lead; nothing here touches the copy group's
members or `Snapshot::CopyGroup`.

## Summary

- **CS's per-actor cost was one feature.** At /O2, nearly all of the capture's growth with actors (+1.3 of +1.3 ms from 0 to
  80 bandits) was Grass Collision walking every nearby actor's whole 3D for its collision bodies at every capture. The bodies are
  now kept per actor and checked each capture; the walk runs when the 3D changes and at most 16 captures apart. The block it
  produces was compared bit for bit with the old walk in 380,000 actor captures: no difference. The capture at 80 actors: 1.07 to
  0.49 ms (16 CPUs), 1.22 to 0.58 ms (4 CPUs).
- **The engine's animation rate reduction was already fed** (S6 pre-cull, S9 shadow stamps): at 80 actors 79-88 of 139 high actors
  animate at the hidden rate. An audit now counts them and those of them in the capture's view: 0.00-0.01 an update, one-update
  transitions only. One gap was CS's own: late look turns the drawn view after the capture, so the pre-cull now widens its frustum
  by the view's turn (three times the turn since the last capture plus half a degree, at most late look's guard). Reflections and
  first person draw no NPC (section 3).
- **The per-iteration split is in place** (render-effects 5.1): `SideEffects::EveryIteration` and `EveryCapture`. Sky::Update,
  the grass fades and the shared particles run once per main iteration on the main thread, right after the frame-job wait, where
  their jobs ended before (render-effects 5.4). It costs about 40-50 us of main-thread time an update (the main tick 50 to 90-100
  us).
- **Host threads at 4 CPUs: three instead of two.** In the crowd at 4 CPUs the lists' jobs waited for a host thread beside idle
  oneTBB workers in about 60% of samples; the third thread gave 5-14% more updates. At 6 CPUs it changed nothing, so it applies
  to 4 CPUs only. 16 CPUs already have the six the lists ask for.
- **Result** (back to back, final first): crowd at 80 actors 155 to 169 updates/s at 16 CPUs and 73 to 83 at 4 CPUs; at 40
  actors 189 to 212 and 91 to 101. The uncapped census moved within its run-to-run spread at 16 CPUs (319 / 297 / 367 against
  305 / 299 / 379) and gained a little at 4 (178 / 172 / 240 against 174 / 160 / 236). Stage A's proofs hold in every run.

## 1. What CS's capture and game half cost with many actors (item 3)

B1 (map-animation, /Od) put +2.0 ms of the 0 to 80 actor crowd on CS's capture and game half. Measured again at /O2 with a
no-admin stack sampler on the main thread (2 ms samples, 7 s from 3 s after the `n0` and `n80` marks of `crowd-anim`, base build,
run `b2-base-smp`; another lead's build kept the CPUs partly busy, so the shares count, not the absolute times):

| Inclusive, us per update | n0 | n80 | added |
|---|---|---|---|
| CS's DrawFrame thunk | 2,012 | 3,314 | +1,303 |
| the capture (`Snapshot::Build`) | 758 | 2,003 | +1,245 |
| ... `GrassCollision::Capture` | 107 | 1,401 | **+1,293** |
| ... of it `BSVisit::TraverseScenegraphCollision` | 94 | 1,335 | +1,241 |
| ... `Skin::Capture` | 452 | 341 | -110 |
| CS's game frame (`RenderThread::GameFrame`) | 920 | 1,053 | +133 |
| ... `CaptureShadingFields`, AdvancedSkin's materials, the interface record | | | +84, +81, +97 |
| `SideEffects::AfterCapture` (the pre-cull, the animated roots) | 254 | 212 | -42 |

So at /O2 nearly all of CS's slope was one feature. Grass Collision took the actors within 2,048 units of the camera, nearest
first, until 64 had colliders, and walked each one's whole 3D tree (skeleton, armour, weapons: a few hundred nodes, ~15 us an
actor) to find the 10-20 nodes with a rigid body, then took each body's centre and shape radius (RTTI casts and six shape
projections each). The game frame's slope is a few us per actor; B1's remainder was /Od.

**The cut** (`df424f64d`, `src/Features/GrassCollision.cpp`). A per-actor cache, keyed by the actor's handle: for each body the
node (held by a reference, so the pointers stay comparable), its collision object, its `bhkRigidBody` and the shape's radius, in
the walk's order.

- An actor is walked again when its 3D root changed, when any kept body fails its check, and at most 16 captures after its last
  walk (new actors are spread over the cycle by their handle).
- Each capture checks every kept body: the node's collision object and the object's body are the same pointers, and the node is
  still under the root (a parent walk). Then only the centre is read (`GetCenterOfMassWorld`), as `Util::GetShapeBound` did.
- So a body that leaves the actor is dropped at once; a body that arrives without changing the root, or a shape that changes on
  the same body, shows within 16 captures.
- Actors the capture did not use are let go; a load (the snapshot's load epoch) or the feature turned off clears the cache.
  Nodes let go go to the retire queue's engine lane (their last reference can run engine destructors).
- **Proof.** A temporary build ran the old walk beside the cache and compared the shapes bit for bit: 380,000 actor captures in
  `crowd-anim`, 0 different; `ragdolls` (a fight, `killall`, ragdolls) and `stall-walk` (cells loading) logged no difference.

What is left of the capture's slope at 80 actors: about 3.7 us an actor (0.20 to 0.49 ms, 16 CPUs). Not profiled further.

## 2. Per-iteration and per-capture side effects (item 2)

Groundwork for B5, which runs a main iteration without a simulation step. Behaviour-preserving now (commit `2de0241ad`).

- **The split** (`Snapshot/SideEffects.h`). `EveryIteration(Iteration{world, gameDelta})` takes no snapshot: the main thread's
  render-unsafe bit read for the group's end (S4), the decal tests (S17), the fade enable count (S5) and CS's own engine writes
  (LOD blend ring, sun mask bits, the character light, ApplyReflections and improved snow). `EveryCapture(snapshot)` holds what
  needs the capture's camera: the actor pre-cull (S6) and the animated roots' verdicts (S7, written at the group's end).
  `AfterCapture` runs both, so today every iteration captures. The one order change: CS's engine writes now run before the
  pre-cull instead of after it; they touch land geometry, LOD and shader settings, which the pre-cull and the animated roots'
  test do not read.
- **What stays per update in other places.** The frame counter (S2), stages 5-9 (S1) and the mask clear (S4) are the group's end
  (one per update). The water update's game half (S20) and the flow-map ring drain (S16) stay in `WaterEffects::Capture`: the
  same engine call records the render's reflection faces, so splitting it is B5's (its work queue already folds an unrendered
  update into the next). The world camera globals (S14) stay in the game frame, after the menus' PreDisplay, as the engine orders
  them.
- **The post-render jobs on the main thread.** Detours on the job thunks of Sky (SE 38131 / AE 39087), Shared particles (SE
  38140 / AE 39097) and Update grass (SE 38141 / AE 39098; each a 12-byte thunk that loads its singleton and jumps, checked in
  Ghidra on both runtimes) only count the call on the job thread. `SideEffects::AtFrameJobsJoined`, the first main-tick callback
  (`MainTick::AddFirst`, new), runs each counted call on the main thread. Native only.
- **Why this is behaviour-preserving.** The three jobs were in the last list, which the frame-job wait joins, and the wait's
  callbacks (the update's end, test steps) ran after them; now they run at the same join, before every other callback. Each job
  checks its own conditions (menu mode, `Main+0x16`, the sky, the grid cells' state) when it runs, and nothing between the list's
  end and the wait's return writes them. They ran beside Face morphing and Post reset in the same list, in no fixed order, so
  "after them" is one of the orders that happened before. Sky::Update already has nine main-thread callers. Checked: the side
  effects line counts 600 runs of each job per 600 updates, never more than one waiting at a wait, in every run; the reference
  shots of the quick runs match.
- **Cost.** The main tick went from about 50 to 90-100 us an update (sky ~35, grass and shared particles the rest), now on the
  main thread instead of a job thread. At 16 CPUs `WaitForFrameJobs` takes part of it back.

## 3. The engine's rate reduction (item 1)

**What exists.** The engine updates a high actor's behaviour graph every update only while it is "visible" (animation F4):
`ModifyAnimationUpdateData` reads the root's `kNotVisible`, or a skin stamp equal to this update's `gFrameCounter`. CS produces
both: the pre-cull (S6, `SideEffects::DecideActorPreCull`) marks roots outside the capture's main frustum `kNotVisible`, and
`ActorRate.cpp` (S9) stamps every actor inside the last scene frame's sun cascades or local shadow views at Main::Update's entry.
A hidden, unstamped actor gets the maximum interval (0.25 s) and interpolates between two stored poses.

**Measured** (`crowd-anim`, `dclf.stats`): at 80 bandits, 139 high actors, 45 in the main view, 65 stamped, and 79-88 at the
hidden rate. So the rate reduction already runs: at 16 CPUs `Actor animation` is about 4 us per added actor. Nothing more to feed:
every actor at the hidden rate is outside every CS view.

**The views that draw NPCs**, and why a hidden actor is not drawn:

- Main view: the pre-cull tests the fade root's world bound (which bounds its children) against the capture's main frustum. The
  drawn view is that camera, except for Camera Latency Fix's late look, which turns it after the capture. That was the gap: an
  actor just outside the captured frustum could be drawn by a turned view while hidden. Now the frustum widens (commit
  `82bd384a2`): first by the whole guard angle (10 degrees), which kept about 9 more of 80 actors at the full rate and cost 4-6% of
  the updates at 4 CPUs in the crowd (the hidden flag also gates Non render-safe AI's per-actor work: `nrs` 2.27 to 2.37-2.49 ms),
  then by three times the view's turn since the last capture plus half a degree, at most the guard (late look's turn is input
  after the capture; the snapshot's yaw is through the previous update's poll). The mean widening in the census is 0.65 degrees;
  a still view needs none.
- Shadows: `ActorRate` stamps actors in the same sun cascade and local shadow views DCLF draws (the last scene frame's boards).
- Reflections: the water cube's faces draw only LOD land, LOD objects, LOD trees and the sky (skyrim-engine-notes "Water
  reflections: the cube map"); no actor.
- First person: the player only, who is not in the high actor list the pre-cull walks.

**Nothing visible updates at the hidden rate.** The pre-cull's line now counts, per update, the actors whose animation in this
update ran at the hidden rate (the last capture's `kNotVisible` and an unstamped skin, read before the pre-cull writes) and those
of them inside this capture's view: 0.00-0.01 an update in every crowd and census run (an actor entering the view: the verdict
is one update behind, as the engine's own culler was in vanilla). The pose watch's nearest NPC (a Whiterun guard in view)
shows `not visible 0` and its pose changing every update in the census.

**Shots and pose-watch.** The quick runs' reference shots match in four modes; `pose-watch` passed with the player's and the NPC's
palettes sampled every update. A still shot cannot show an animation rate, so the audit counts above are the proof.

## 4. Host threads for crowds (item 4)

K was clamp(W / 2, 2, 6) (sched-p3b). At 16 CPUs K is 6, which is what the lists ask for, so a larger K cannot help there. At 4
CPUs (K = 2), the scheduler statistics in the crowd showed the host threads busy 1.6 of 2 cores, about one host job waiting on
average, and host jobs waiting beside an idle oneTBB worker in 60-63% of samples (workers may not run Skyrim jobs). An experiment
with K = 3 at 4 CPUs (`b2k-*`, full-guard build): crowd 79 against 68-70 updates/s at 80 actors (`Non render-safe AI` 2.37 to 1.75
ms, `Actor animation` 1.43 to 1.11 ms), census 179 / 175 / 243 against 159 / 156 / 226, the invariant's limits as before (I-1 over
4 CPUs in 73-88% of samples against 72-84%; I-2's submission-thread ready share 3.5-6.2% against 3.8-5.4%). At 6 CPUs K = 3
gave 224 / 209 / 307 against 230 / 197 / 297, inside the spread, so the rule is: K = 3 at two free CPUs (4 CPUs), else as before
(commits `7bee7e6ed`, `ea65259d5`).

## 5. Numbers: base against the final build

Back to back, final first (stage `rw-b2`, ea65259d5's behaviour at 4 and 16 CPUs; the last commit only changes 6 CPUs), then base
(stage `rw-b2-base`: 307fff302's /O2 build from the director's `CS AB dir` stage, binary-identical to dbcf32045, which only adds a
decision line). Medians over the drawn updates of each segment, us unless marked; `cpu_load` 0 s saturated in every run.
W3 is the routed updates' UI job wait (mean per update), W6 `WaitForFrameJobs`, "group" the copy group's barrier to its end.

**crowd-anim** (`--set cs.sched_stats=true --set dclf.stats=true`), n0 / n40 / n80:

| | 16 CPUs final (`b2g-c16`) | 16 CPUs base (`b2c-c16`) | 4 CPUs final (`b2g-c4`) | 4 CPUs base (`b2c-c4`) |
|---|---|---|---|---|
| updates/s | 288 / 212 / 169 | 284 / 189 / 155 | 155 / 101 / 83 | 149 / 91 / 73 |
| update | 3,178 / 4,357 / 5,819 | 3,137 / 4,973 / 6,442 | 5,796 / 9,276 / 11,986 | 5,897 / 10,276 / 13,432 |
| capture | 201 / 350 / 493 | 229 / 733 / 1,074 | 222 / 434 / 580 | 264 / 856 / 1,217 |
| game frame | 727 / 902 / 1,121 | 723 / 1,088 / 1,291 | 1,220 / 2,072 / 2,786 | 1,191 / 2,058 / 2,752 |
| Main::DrawFrame (CS's hook) | 1,031 / 1,362 / 1,765 | 1,051 / 1,961 / 2,532 | 1,590 / 2,675 / 3,518 | 1,576 / 3,108 / 4,206 |
| main tick | 89 / 99 / 114 | 53 / 60 / 65 | 95 / 114 / 127 | 48 / 61 / 64 |
| W6 | 1,608 / 2,244 / 3,189 | 1,537 / 2,204 / 2,957 | 3,582 / 5,582 / 7,220 | 3,678 / 6,092 / 7,948 |
| W3 (mean per update, run) | 3.8 | 2.5 | 693 | 658 |
| group | 537 / 702 / 916 | 527 / 1,002 / 1,196 | 1,150 / 1,795 / 2,272 | 1,112 / 1,858 / 2,354 |
| Actor animation / Non render-safe AI (n80) | 384 / 714 | 434 / 756 | 1,063 / 1,728 | 1,472 / 2,114 |

CS's own slope per added actor at 16 CPUs: the capture 10.6 to 3.7 us, CS's hook 18.5 to 9.2 us. W6 is now the long pole: the
engine's serial tail (Cell animations, Ragdoll post physics, Non render-safe AI) is what is left of the crowd's cost.

**Census** (`native-vulkan+sched-census+sched-invariant`, uncapped, pose watch and `dclf.stats`), still / turn / walk:

| | 16 CPUs final (`b2g-u16`) | 16 CPUs base (`b2c-u16`) | 4 CPUs final (`b2g-u4`) | 4 CPUs base (`b2c-u4`) |
|---|---|---|---|---|
| updates/s | 319 / 297 / 367 | 305 / 299 / 379 | 178 / 172 / 240 | 174 / 160 / 236 |
| capture | 238 / 232 / 180 | 277 / 253 / 184 | 283 / 278 / 197 | 321 / 327 / 216 |
| game frame | 717 / 700 / 552 | 786 / 709 / 556 | 939 / 919 / 685 | 936 / 953 / 676 |
| main tick | 91 / 90 / 81 | 54 / 52 / 43 | 101 / 100 / 94 | 48 / 51 / 49 |
| W6 | 1,442 / 1,444 / 1,175 | 1,452 / 1,377 / 1,094 | 3,448 / 3,350 / 2,207 | 3,506 / 3,589 / 2,210 |
| group | 589 / 597 / 478 | 680 / 621 / 477 | 1,220 / 1,225 / 824 | 1,228 / 1,269 / 820 |
| pose watch: player palette sampled | 26,897 of 26,898 | | 19,641 of 19,642 | |
| job counting / barriers | every round matched; 25,346 of 25,346 | every round matched | every round matched; 18,007 of 18,007 | every round matched |
| list 3 / pre-shadow list 4 job ends inside a group | 0 of 6,757 | 0 | 0 of 6,752 | 0 |
| engine reads outside a member | 0 | 0 | 0 | 0 |

The census's run-to-run spread is wide: two other base runs at 16 CPUs gave 273-331 / 245-299 / 340-379, and one other at 4 CPUs
161 / 157 / 228. Its scene has few actors, so the grass cut is worth 20-60 us there.

**Earlier pairs** (the full-guard build, before the turn-scaled widening and K): crowd 16 CPUs 181 against 161 at 80 actors; crowd
4 CPUs 70 and 68 against 75 and 72 (two pairs, both orders): the guard's cost, found with a no-guard build (73) and removed.

## Runs

/O2, `CS_TEST_BACKGROUND=1`, cs-test from the main checkout (the lab helper is built there). Stages `rw-b2` (each step's build),
`rw-b2-base` (the base), `rw-b2v` (grass verify), `rw-b2ng` (no guard), `rw-b2k` (K = 3), `rw-b2-se` (SE); all deleted at the end.
Census runs fail only on the invariant's known limits (I-1 at 4, 6 and 16 CPUs, I-2's submission thread at 4).

| Config | Build | Label | Result |
|---|---|---|---|
| crowd-anim, main thread sampled at n0 and n80 | base | `b2-base-smp` | section 1 (CPUs partly busy: shares only) |
| crowd-anim + dclf.stats | base | `b2-base-rate` | pre-cull and actor rate counts (section 3) |
| native-vulkan quick, crowd-anim | first build | `b2-q1`, `b2-crowd1` | passed; hidden rate audit, post-render job counts |
| crowd-anim, ragdolls, stall-walk | grass verify (temporary) | `b2-gverify*` | passed; cache and walk identical |
| crowd 16 / 4, census 16 / 4, back to back | base, full-guard build | `b2b-*`, `b2f-*`, `b2b2-*`, `b2f2-*` | the earlier pairs; `b2b-u16` had 2 s of saturated CPUs (rerun as `b2b2-u16`) |
| crowd 4, census 16 | no guard | `b2ng-c4`, `b2ng-u16` | attribution of the guard's cost |
| crowd 4, census 4 | K = 3 | `b2k-c4`, `b2k-u4` | section 4 |
| crowd 16 / 4, census 16 / 4 / 6, back to back | final, then base | `b2g-*`, `b2c-*` | section 5; 6 CPUs with K = 3 (section 4) |
| native-vulkan, guest, d3d11, native-d3d12 quick | final | `b2v-*` | passed; reference shots matched |
| native-vulkan+pose-watch | final | `b2v-native-vulkan-pose-watch` | passed; player and NPC palettes sampled 1,810 of 1,811 updates; 1,750 barriers of 1,750 rounds, every round matched, 0 list 3 or pre-shadow list 4 job ends inside 1,832 groups (CPUs saturated 30 s by the non-unity build: timing void, counts valid) |
| native-vulkan+first-person-switch | final | `b2v-*` | passed (load-in burst spike 1.28, no missing first-person frames) |
| native-vulkan+stall-walk | final | `b2v-*` | passed |
| native-vulkan+crowd-anim | final | `b2g-c16`, `b2g-c4` | passed (the timing pairs; 7bee7e6ed, the same behaviour as the final at 4 and 16 CPUs) |
| SE 1.5.97 d3d11, guest quick | final | `b2-se` | passed (`game.save=SETest`, TressFXSSE off, `expect.shot_refs=[]`, `*TerrainHelper.esp` added to the SE profile and removed after) |
| SE 1.5.97 native-vulkan quick | final | `b2-se`, `b2-se2`, `b2-se3` | first run never loaded the save (no world frame, its shot never saved), the second hit an ORG fatal in the deferred+water stage's recording ("Binding replacement requires a structural alias edit", nothing this branch touches), the third passed; the base build (`rw-b2-sebase`, `b2-se3`) passed once beside it |

Builds: `build/Opt` (unity) for every step; `-DSC_UNITY_BUILD=OFF` (Dev-Fast, `build/NoUnity`): built clean at ea65259d5 (beside the functional runs, which is why pose-watch saw saturated CPUs).

## Decisions made by the agent (to confirm)

1. **Grass Collision keeps actors' bodies across captures**, rewalking on a root change, a failed check, or every 16 captures. A
   new body on an unchanged root can show up to 16 updates late; a removed one never stays.
2. **The per-iteration split is an API, not a new call site.** `AfterCapture` still runs both halves at the capture; B5 calls
   `EveryIteration` alone. S16/S20 stay with the water update's capture (it records render work), S14 stays in the game frame.
3. **Sky, Shared particles and Update grass run on the main thread at the frame-job wait**, native only, at a cost of about
   40-50 us an update on the main thread. Their job thunks only count. No timing setting decides it: it is per main iteration.
4. **The pre-cull's frustum widens by the view's turn** (three times the turn since the last capture plus 0.5 degrees, at most
   late look's guard), not by the whole guard: the whole guard cost 4-6% at 4 CPUs in a crowd for actors no view showed. A flick
   that starts from a still view gets one update without widening, the same one-update lag the verdict always has.
5. **K = 3 at 4 CPUs only.** 6 CPUs stayed inside the spread; 16 CPUs already have the lists' six.
6. **Nothing further fed to the engine's rate reduction**: every hidden-rate actor is already outside every CS view. The audit
   counters stay in the side effects line (every 600 updates, always on; they cost one more SIMD cull).
7. **Not done:** a cheaper Skin capture or game frame (their slopes are a few us per actor), producer-side palettes (A5, see
   rw-a5.md), and any change to the engine's serial tail, which W6 now shows is the crowd's long pole.

## Open items and risks

- **The engine's serial tail is the crowd's limit now.** At 80 actors W6 is 3.2 ms at 16 CPUs (Cell animations, Ragdoll post
  physics, Non render-safe AI, about 7 us per actor each); CS's hook is 1.8 ms. That is B5's (the simulation lane) or O4's (split
  the Dynamic node's world pass per actor).
- **4 CPUs stay CPU-bound**: a shorter capture partly turns into a longer UI job wait (W3), and the extra host thread oversubscribes
  the CPUs further (I-1 over share 73-88%).
- **Grass Collision's cache holds bone nodes** of up to 64 actors between captures; they are let go through the retire queue when
  the actor leaves the candidates, its root changes, or a load starts.
- **The post-render jobs' detours** are on 12-byte thunks; another plugin that hooks the same thunks would be wrapped by them
  (it would then run on the main thread). Not seen.
- **The S14 and S16/S20 splits** are left for B5 (section 2).
- **SE native-vulkan quick** passed once in three runs: one run never loaded its save, one hit an ORG recording fatal
  ("Binding replacement requires a structural alias edit" in the deferred+water stage). Neither is in this branch's code; the
  ORG fatal is worth a look by whoever owns alias pools.
- Stage A's open items stand (rw-stagea.md, rw-a5.md).

## Proposed decision-log line

297 (or next). **rw-b2: CS's per-actor capture cost removed; per-iteration side effects; the hidden rate audited; a third host
     thread at 4 CPUs** ([rw-b2.md](rw-b2.md)). At /O2 the capture's growth with actors was Grass Collision walking every nearby
     actor's whole 3D each capture; it now keeps each actor's collision bodies, checks them each capture and walks again on a root
     change, a failed check or every 16 captures (bit-identical to the walk over 380k actor captures). `SideEffects` splits
     `EveryIteration` (S4's bit read, S17, S5, CS's engine writes) from `EveryCapture` (S6, S7); the post-render list's Sky,
     Shared particles and Update grass jobs run on the main thread at the frame-job wait (about 45 us an update). The engine's
     animation rate reduction was already fed by S6 and S9 (79-88 of 139 actors at the hidden rate with 80 bandits; 0.00-0.01 of
     them in view an update); the pre-cull's frustum now widens by the view's turn for late look (the whole guard cost 4-6% at 4
     CPUs). K is 3 at 4 CPUs (host jobs waited beside idle workers in ~60% of samples). Back to back (/O2): crowd at 80 actors
     155 to 169 updates/s at 16 CPUs and 73 to 83 at 4 (40 actors 189 to 212, 91 to 101), CS's hook 2.53 to 1.77 ms at 16 CPUs;
     uncapped census inside its spread at 16 CPUs, 174 / 160 / 236 to 178 / 172 / 240 at 4. Stage A's proofs hold. The crowd's
     long pole is now the engine's serial tail in `WaitForFrameJobs`.
