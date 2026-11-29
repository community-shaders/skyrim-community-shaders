# rw-stagea: the read window elimination, Stage A (A2-A4)

Lead `rw-stagea`, branch `rw/stagea` (org_integration f4771deca), worktree `org-port-worktrees/rw-stagea`. /O2 builds (`build/Opt`:
the Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170 unless marked, RTX 5080.
Spec: [read-window-elimination.md](read-window-elimination.md) section 2.3 (A1 was done by rel-windowlease, decision 294).

## A2: the render-safe barrier

`Scheduling::EngineJobs` resolves the serving thread's seven lists at kDataLoaded (the `BSTArray<JobList*>` at AE 0x1431771b8 /
SE 0x142f26648, fatal unless it holds seven) and finds list 4's "Wait For Shadow Culling" entry by its bytes (`mov edx,5; lea
ecx,[rdx-4]; jmp WaitForJobTask`, the jump checked against SE 68167 / AE 69516; a stall-probe thunk is mapped back to the job it
times). Fatal unless it occurs exactly once. In the runtime list it is entry 9: the static table's eight rows before it plus a
marker the list builder adds.

- **Frame rounds** count list 1 ("Main update cells") Begins. Main::Update waits for list 1's end (job event 1) before Main::DrawFrame,
  so on the main thread at the game half the count is the update's round.
- **The barrier** fires once per list 4 round, on the host thread whose `OnEntry` (after the entry ran) counts the last of the
  entries before the wait. List 4 begins only after list 3's jobs are done (the serving thread waits for each list before the next
  Begin), so the barrier means "list 3 done and list 4's pre-shadow entries done".
- A list 4 round that closes without its barrier is fatal (the round check), and so is a frame-job update whose list 1 round had no
  barrier by the frame-job wait (`CheckBarriers`, a MainTick callback).
- The stall probe logs a `barrier` hop (and, for A3/A4, `group_in` and `group_out`).

Runs (`native-vulkan+sched-census+sched-invariant`, uncapped, pose watch and `dclf.stats`; stage `rw-stagea`, A2 build, which
changes no behaviour):

| | 4 CPUs (`rwa-a2-u4`, 7,365 updates with hops) | 16 CPUs (`rwa-a2-u16`, 7,368) |
|---|---|---|
| list 3 or pre-shadow list 4 job ends after the barrier | 0 | 0 |
| ... after today's sampling start | 1,180 (16.0%) | 3 (0.04%) |
| capture to barrier, p50 / p90 / p99 | 1.08 / 2.05 / 3.83 ms | 0.58 / 0.74 / 1.04 ms |
| capture to sampling start | 1.49 / 2.12 / 3.33 ms | 1.25 / 1.64 / 2.17 ms |
| barrier to sampling start | 0.33 / 0.79 / 1.42 ms | 0.66 / 0.99 / 1.44 ms |
| barriers / frame rounds | 16,884 / 16,884 | 21,044 / 21,044 |
| job counting (phase 3) | every round matched, 16,939 frame-job checks | every round matched, 21,104 |
| updates/s still / turn / walk | 170 / 122 / 221 (other processes up to 10.9 CPUs) | 253 / 236 / 310 |

So at 4 CPUs today's sampling starts beside the engine's list 3 or 4 writers in 16% of updates (more than the 2-14% the RE lead
measured per job), and the barrier would rarely hold it back: it fires a median 0.33 ms before the sampling would start.

## A3: the copy group

`Snapshot::CopyGroup` (`src/Snapshot/CopyGroup.{h,cpp}`) replaces `DCLF::EngineReadWindow`. It lives in Snapshot because its end
runs the render half's side effects (A4); DCLF's members use it.

- **A group per update.** DCLF's game half opens it (`FrameDriver::GameFrameStart`, where `Open` was); the update's game-side end
  seals it (`MainUpdate_DrawFrame`, where `Close` was). It starts at the update's render-safe barrier: at its open the group reads
  `FrameRounds()` (list 1 has begun: Main::Update waited for its end) and `RenderSafeRounds()`; if the barrier has not fired the
  group waits for that round, else (or in an update without frame jobs) it starts at once. The barrier callback starts the waiting
  group on the host thread that fired it; the waiting group is held apart from the update's group pointer, because the update's
  end may take that first (the hang of the first A3 build).
- **Members.** `Join(onStart)` gives a member's place (a reference the group's completion waits for); `onStart` runs at the group's
  start and only dispatches. `Submit(name, job)` runs a Preparation job from the start. A member asked for while no group collects
  (the render side after a seal) joins the next group. Nothing is refused and nothing is owed.
- **Groups outside an update** (a loading screen's frames, a cell change's frame on the main thread) start at once, release nothing
  and are sealed by the next update's open, as the old window stayed open until the next close.

The lease takers, now members:

| Old lease user | Now |
|---|---|
| Frame values sampling (items, roots, keys, shading; fade bounds and seeds in its pools) | `Join` at `KickSample`. The job takes its chain place when it is dispatched (`ChainPumpLocked`), not at its kick: a sampling job whose group has not started holds back the sampling jobs behind it and any upload of its ticket or a newer one, but an upload of an older ticket (a repeat) passes it. Dispatching it at the gate in kick order would have let uploads queued behind it take both frame-critical runner slots in `WaitTurn` (a deadlock); waiting in the job for the gate would hold a slot. `RunSampleIfUnstarted` and the claim are gone. |
| Frame-start captures | `Submit`; the job runs every item (no resume in the next window) |
| Primary cull's cut plans | `Submit`; a plan is skipped only when its publication is gone, as before |
| Local light cull filter | `Submit`; a build is never dropped |
| Cull counters (diagnostic) | `Submit` from the render thread: the collecting group or the next one |
| Classification's live sun and light entries | deleted: unreachable (`AddGeometry` is only called with `a_live = false`) and the scene lane reads no engine memory; the mirror's answer always |

Deleted with the leases: the lease API and its per-user counters, refused shading items (`PushRefusedShading`), owed fade seeds,
unkeyed movers and roots, refused root rows, the refused-chunk paths in the fade root bounds, `FrameValues::NoteRefused`,
`WaitSampled`, `RunSampleIfUnstarted`, the `RenderSideJob` and `WindowJob` scopes, the pose watch's "refused" item steps, and the
`[DCLF] engine-read window:` line. `Touch` stays: scene work that reads engine memory outside a member is counted (the copy
group line). `SceneTracker`'s in-world edit counts and the scene pump's render-toggle deferral use `CopyGroup::Active()` (open
or running).

A3 alone kept decision 292's main-thread wait (the seal joined the group) and `WindowWriters` (waiting for the group, without
`Suspend`). Runs: native-vulkan and guest quick passed (`rwa-a3-nv3`, `rwa-a3-guest3`).

Not moved into the group: the game half's own main-thread reads (`TakeRootViews`, capture-point reads). The plan lists them as
part of A3, but they are not lease takers: they run on the main thread at the game half, and in guest `TakeRootViews` must stay
before Main::Draw's first-person shift, which runs on the main thread right after the game half and before any barrier.

## A4: the group's end releases the engine

- **Native** (`SideEffects::AfterGroup`, on the thread that ends the group, in today's order): S7 and S8
  (`WriteAnimatedVisibility`: the verdicts the capture decided, after the group's fade seeds read the fade nodes), S4 (the main
  thread's render-unsafe bit cleared by value with the engine helper's atomic and-not; the bit is read at each capture from the main
  thread's TLS +0x688, with the TLS index from the game's PE TLS directory, and checked: the stage set at TLS +0x880 must be 1 and the
  bit a single bit, else fatal), S2 (the frame counter), then S1: stages 5-9 set on the main thread's set directly
  (`CopyGroup::SignalMainStage`: `BSThreadStagesManager` +8, set 1; the manager's global is read from WaitForJobTask's first
  instruction, its bytes checked, fatal on a mismatch). The current camera write stays on the main thread (`SideEffects::AtSeal`).
- **The main thread** no longer waits at the seal: it publishes and paces. Main::Update's frame-job wait joins the group
  (`UpdateEndAtTick`, the first MainTick callback): in a frame-job update the group is done by then (lists 4-7 wait for its stage
  events); in an update without frame jobs (main menu, paused menus) it is where the main thread waits.
- **Moved after the frame-job wait:** the update's game-side end (`RegisterUpdateEnd`: DCLF's `UpdateEnd`,
  `LatePoses::CheckAtPresent`) in both paths, and a routed update's test steps (`Testing::OnGamePresent`, inside the update's
  scope as before). Unrouted updates keep their steps at Present.
- **An update without a game half** (DCLF made no ticket: the main menu, loading) gets an empty group at its seal, which starts at
  the barrier (or at once) and so still releases the engine. An update that seals twice, or a game half that opens a group after
  its update's seal, is fatal; so is an update that ends with its group unsealed.
- **The cadence's unrendered update** runs its game halves (`RegisterUnrenderedUpdate`) before the seal, in the update's group (they
  ran after the old close, and the next close waited for their sampling).
- **Guest:** `CopyGroup::Install` detours SetJobTaskEvent (its first bytes checked; native's detour is SideEffects'). Stage 5 raised
  on the main thread inside an update is held while the update's group has not ended (or before the update's group is made: the group
  takes the hold), and the group's end raises it on the main thread's set. Lists 4 (from Cell animations) to 7 wait behind it, which
  is what `WindowWriters` did for Cell animations and Animated cell object update. `WindowWriters` is deleted.

## Numbers: base against A4

Census `native-vulkan+sched-census+sched-invariant`, updates uncapped, pose watch and `dclf.stats` on, /O2. Base is the A2
build (stage `rw-stagea-base`, 171634d4b: decision 292's wait, leases), A4 the final build (stage `rw-stagea`, d6e6bccc5). The pairs
`rwa-b2-*` and `rwa-a4r-*` ran back to back. Medians over the timed updates; "release" is when lists 4 (from Cell animations) to 7
may start: base's close (after the sampling's end), A4's group end.

| | 4 CPUs base (`rwa-b2-u4`) | 4 CPUs A4 (`rwa-a4r-u4`) | 16 CPUs base (`rwa-b2-u16`) | 16 CPUs A4 (`rwa-a4r-u16`) |
|---|---|---|---|---|
| updates/s still / turn / walk | 152 / 150 / 213 | 152 / 152 / 213 | 256 / 237 / 317 | 400 (an anomalous fast segment: every part, capture included, ran ~40% faster) / 227 / 298 |
| Main::DrawFrame (CS's hook) a still update | 3.02 ms | 1.95 ms | 1.72 ms | (turn) 1.64 ms against 1.78 |
| WaitForFrameJobs a still update | 2.75 ms | 3.85 ms | 1.55 ms | (turn) 1.96 ms against 1.61 |
| capture to sampling start / end | 1.58 / 3.07 ms | 1.56 / 2.93 ms | 1.17 / 1.83 ms | 1.22 / 1.89 ms |
| capture to release | about 3.1 ms | 2.98 ms (group end) | about 1.9 ms | 1.91 ms |
| main thread waits for the copy | the close, every update | never (update-end joins 0 waited) | the close | never |
| list 3 / pre-shadow list 4 job ends after the copy starts | 1,180 of 7,365 in A2's run | 0 of 6,700 | 3 of 7,368 | 0 of 6,683 |
| pose watch, player palette sampled | 17,693 of 17,694 | 17,967 of 17,968 | 23,792 of 23,793 | 21,851 of 21,852 |
| NPC palettes sampled | 88.4% | 88.8% | 87.4% | 86.6% |
| job counting | every round matched | every round matched (16,531 frame-job checks) | every round matched | every round matched (20,954) |

An earlier A4 pair (`rwa-a4-u4`, `rwa-a4-u16`: 139 / 132 / 191 and 218 / 209 / 271) ran with every engine job 10-20% slower,
lists 1-3 included (which nothing in A4 touches), against A2's runs an hour before; the back-to-back pair above does not show it, so
it is counted as machine noise.

**Reading.** The main thread no longer waits for the copy (CS's hook returns about 1 ms earlier at 4 CPUs), but the update rate does
not change: the engine's later lists start at the copy's end in both builds, and Main::Update's frame-job wait waits for those lists.
The plan expected the dir-p6m rates back (4 CPUs about 190-206 / 179-183 / 224-231). Those rates came from the race decision 292
removed: lists 4-7 started while the sampling job was still running, and its late chunks were refused (stale poses). The copy
group keeps the copy ahead of the engine's writers by design, so the update rate follows the copy's length: about 1.4 ms of sampling
at 4 CPUs (0.7 at 16), starting 0.4-0.7 ms after the barrier because the game half kicks it then. Getting the rate back needs a
shorter copy (the plan's A5, producer-side palettes) or an earlier kick, not a different wait.

## Runs

/O2 (`build/Opt`), `CS_TEST_BACKGROUND=1`, stages `rw-stagea` (the step's build), `rw-stagea-base` (A2) and `rw-stagea-se` (SE), all
deleted after. Census runs are uncapped, exclusive, with the pose watch and `dclf.stats`.

| Config | Build | Label | Result |
|---|---|---|---|
| census 4 / 16 CPUs | A2 | `rwa-a2-u4`, `rwa-a2-u16` | barrier numbers above; the invariant's known limits only (I-1, I-2 at 4 CPUs) |
| native-vulkan, guest quick | A3 (first) | `rwa-a3-nv`, `rwa-a3-nv2` | native: hang at held-frame: a group sealed before its barrier never started (fixed in 9c1422504); guest passed |
| native-vulkan, guest quick | A3 | `rwa-a3-nv3`, `rwa-a3-guest3` | passed |
| native-vulkan, guest quick | A4 | `rwa-a4-*`, `rwa-a4b-*` | guest passed; native once `never-loaded` (Start On Save never started the save's load from the main menu: no load began, SKSE never opened the save folder), then passed (`rwa-a4b`) and in every native run after |
| census 4 / 16 CPUs | A4 | `rwa-a4-u4`, `rwa-a4-u16` | invariant limits only; every engine job slower (noise, see the numbers) |
| census 16 / 4 CPUs, back to back | base, then A4 | `rwa-b2-u16`, `rwa-b2-u4`, `rwa-a4r-u16`, `rwa-a4r-u4` | the table above |
| native-vulkan+pose-watch | A4 | `rwa-v-native-vulkan+pose-watch` | passed; player palette sampled 1,816 of 1,817 updates, NPC 99.9%; 0 list 3 or pre-shadow list 4 job ends after the group's start (CPUs saturated 31 s by the non-unity build: timing void, counts valid) |
| d3d11, native-d3d12, guest, native-vulkan quick | A4 | `rwa-v-*` | passed |
| native-vulkan+stall-walk | A4 | `rwa-v-native-vulkan+stall-walk` | passed; 87,811 rounds and 30.5M jobs, every round matched; 3,832 barriers of 3,832 frame rounds |
| native-vulkan+cadence-drop-cells, native-vulkan+menu-scenes, guest+first-person-switch | A4 | `rwa-v-*` | passed |
| native-vulkan+first-person-switch | A4 | `rwa-v-...`, `rwa-a4-fps2` to `fps4` | 3 of 4 passed; one failed its `load-in` burst (spike 52.7 at the bottom right): that burst began inside the loading screen, and the first two world frames after it have no first-person weapon, the third has it. The other runs' bursts began after the load. A base run (`rwa-b-fps`) passed, its burst also after the load |
| SE 1.5.97 d3d11, native-vulkan, guest quick | A4 | `rwa-se-d3d11`, `rwa-se-nvk`, `rwa-se-guest` | passed (`game.save=SETest`, TressFXSSE off, ImprovedCameraSE off in native, AE shot references off, `*TerrainHelper.esp` added to the SE profile and removed after). SE's barrier: list 4 after 9 entries, 97 of 97 frame rounds in d3d11 |

Builds: `build/Opt` (unity) for every step; `-DSC_UNITY_BUILD=OFF` (Dev-Fast, `build/NoUnity`) built clean at the end.

## Decisions made by the agent (to confirm)

1. **The copy group lives in `Snapshot`**, not DCLF: its end runs the render half's side effects; DCLF only provides members.
2. **The sampling job takes its chain place at dispatch**, and an upload of an older ticket passes a sampling job whose group has not
   started. Kick-order chain places with a gated dispatch can deadlock the two frame-critical slots (uploads waiting in `WaitTurn`
   behind a sampling job that is not queued yet); gating inside the job would hold a slot. An upload of the sampling's own ticket (or
   a newer one) still waits for it, as before.
3. **Frame-critical sizing**: only the sampling job uses the frame-critical class; the other members are Preparation jobs from the
   group's start. The two runner slots are unchanged: the group ends a median 20 us after the sampling ends, so the sampling job is
   the long pole and the other members do not delay it.
4. **Classification's live walks are deleted** rather than made members: unreachable (`a_live` is always false), and the scene lane
   reads no engine memory.
5. **`TakeRootViews` and the capture-point reads stay at the game half** (not lease takers; guest needs them before Main::Draw's
   first-person shift).
6. **A member asked for while no group collects joins the next group** (the render side's cull counters, a light filter build after a
   seal): one update or the next, never refused.
7. **Groups outside Main::Update** (loading screen frames, a cell change's frame) start at once and release nothing, as the old window
   stayed open there until the next close.
8. **An update without a game half gets an empty group at its seal**, so stage events 5-9 are still set after the barrier.
9. **The main thread's bit is cleared by value**, read with the PE TLS directory's index (checked by the stage set being 1), and the
   stage manager comes from WaitForJobTask's bytes; both are fatal on a mismatch. Native's SetJobTaskEvent detour stays SideEffects';
   guest gets its own (bytes checked).
10. **Unrouted updates keep their test steps at Present**; only a routed update's steps move to the frame-job wait (the plan names the
    routed call). Both paths' `RegisterUpdateEnd` callbacks run there.
11. **The update rate result is reported as is**: no further change to chase decision 292's loss; it needs A5 or an earlier kick.
12. **Diagnostics kept**: the copy group line (every 600 updates, always on), the 5 s stall line, the barrier counts in `[EngineJobs]`,
    the `barrier`, `group_in` and `group_out` stall-probe hops. The `[DCLF] engine-read window:` line and the pose watch's refused
    steps are gone with the leases.
13. **The non-unity build ran beside functional (not timing) runs**: it links its own PDB in `build/NoUnity`, not the staged DLL's.

## Open items and risks

- **The update rate** is unchanged against decision 292's base; the plan's expectation (dir-p6m rates) does not hold. A5
  (producer-side palettes) or kicking the sampling earlier in the game half would shorten the engine's wait.
- **The render thread still waits on the copy for its own ticket**: a render of ticket N waits at Present for its upload, which waits
  for sampling N, which now starts no earlier than the barrier (it waited for sampling N before too). Repeats do not wait: their
  uploads pass.
- **First person after a load**: in one run the first two world frames after the loading screen drew no first-person weapon. The
  frame-start captures and the other members now start at the barrier, later in the update than the old game half, so the scene pass
  may take a new capture one update later. Not seen in three other A4 runs (their bursts began after the load), and no base burst
  caught the transition.
- **One `never-loaded` native run** (Start On Save did not start the load from the main menu); not reproduced in about 15 native runs
  after it.
- **MainTick order**: the copy group's join is the first MainTick callback Snapshot adds, but callbacks added before Snapshot installs
  run before it; in an update without frame jobs they run while the group may still read.
- Third-party plugins that write the scene graph from their own threads, and loader threads, are outside Stage A (plan 2.4).

## Proposed decision-log line

295. **Stage A of the read window elimination: a render-safe barrier, one copy group per update, and the group's end releases the
     engine** ([rw-stagea.md](rw-stagea.md)). `Scheduling::EngineJobs` fires a barrier when list 4's entries before Wait For Shadow
     Culling have run (list 3 is done by then); every list 4 round and every frame-job update must have one (fatal otherwise). The
     engine-read window, its leases, refusals, owed items, `WindowWriters` and `Suspend` are replaced by `Snapshot::CopyGroup`: DCLF's
     game half opens it, its members (the frame values' sampling, frame-start captures, cut plans, the light filter, the cull counters)
     run whole from the barrier, and its end runs S7/S8, the main thread's render-unsafe bit, the frame counter and stages 5-9 on the
     main thread's set; guest holds the engine's stage 5 until the group ends. The main thread no longer waits for the copy; the
     update's game-side end and routed test steps run after the frame-job wait. Census (/O2, uncapped): no list 3 or pre-shadow list
     4 job ends after the group starts (A2's base: 16% of updates at 4 CPUs), the player's palettes sampled every update, CS's hook
     about 1 ms shorter at 4 CPUs, update rates unchanged against the base run back to back (4 CPUs 152 / 152 / 213 against
     152 / 150 / 213; 16 CPUs 227 / 298 against 237 / 317 turn / walk): the engine's later lists still wait for the copy, so decision
     292's loss needs a shorter copy (A5), not another wait. Quick in four modes, stall-walk, cadence-drop-cells, menu-scenes,
     first-person-switch (3 of 4; one load-in burst without the first-person weapon for two frames) and SE quick passed; the
     non-unity build is clean.
