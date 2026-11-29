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
