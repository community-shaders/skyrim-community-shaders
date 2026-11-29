# rw-a5: a shorter copy group

Lead `rw-a5`, branch `rw/a5` (org_integration febf021cd), worktree `org-port-worktrees/rw-a5`. /O2 builds (`build/Opt`: the
Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170 unless marked, RTX 5080. Follows
[rw-stagea.md](rw-stagea.md) (decision 295) and the plan's A5 ([read-window-elimination.md](read-window-elimination.md) 2.3).

The goal: make the copy group's time from the render-safe barrier to its end short, because the engine's lists 4 (from Cell
animations) to 7 wait for the group's end, and Main::Update's frame-job wait waits for those lists. No race may come back.

## 1. Measuring the group

**The parts' recorder.** With the stall probe on, `StallProbe::OnGroupPart` records the group's parts to `stall-group.csv` (begin,
end, CPU time from `QueryThreadCycleTime`, thread, part, snapshot id, two values, a member's name): the group's open, the barrier,
its start, seal and end (the end's span is the release of the engine), each `Submit` member's job with its dispatch latency, the
frame values' kick and its steps (each registered pool's frame start by name), and the sampling job: its dispatch to its run, its
chain turn, its phases (sampled builds and `MarkDue`, listing, root views, the items' loop, the roots, marking, shading, the
registered pools) and the items' loop's summed chunk time and CPU, with the engine's palette update and the palette copy summed
apart. Off without the stall probe. The analysis scripts (`groupparts.py`, `proofs.py`, `overlap.py`) were run from the scratchpad;
they read `stall-group.csv` and `stall-updates.csv` per census segment.

**Base, 4 CPUs uncapped** (`a5-b0-u4`, `a5-k2-u4`, `a5-m-u4`; medians, still / walk):

| Part | still | walk |
|---|---|---|
| open to barrier | 0.71 ms | 0.27 |
| **barrier to group end** | **1.94** (p90 3.18) | **1.44** |
| the sampling's dispatch after the group's start | 0.32 (p90 0.77) | 0.39 |
| the kick on the main thread | 0.86 | 0.59 |
| ... of it texture transforms' frame start | 0.83 | 0.56 |
| dispatch to run (runner wake) | 0.02 (p90 0.56) | 0.02 |
| chain turn (the previous upload) | 0.00 (p90 0.34) | 0.00 (p90 0.16) |
| the job's run, wall / CPU | 1.41 / 1.27 | 0.87 / 0.77 |
| sampled builds and `MarkDue` | 0.17 | 0.09 |
| listing (1,273 items, 652 skins) | 0.08 | 0.03 |
| the items' loop, wall (76 chunks, 56 by the other worker) | 0.68 | 0.40 |
| ... its chunks' time / CPU | 1.01 / 0.96 | 0.57 / 0.54 |
| ... of it the engine's palette update / the palette copy (summed, 14,319 rows) | 0.17 / 0.07 | 0.06 / 0.02 |
| roots / registered pools / root views / marking / shading | 0.09 / 0.09 / 0.04 / 0.02 / 0.01 | |
| the job after its engine reads (marking the ticket sampled, staging) | about 0.2 | |
| group start to seal | 0.82 | 0.75 |
| the sampling ends the group / the seal / another member | 92% / 0% / 0% | 85% / 0.4% / 0.1% |

The other members are short (frame-start captures and cut plans a few us, the cull counters 0.5 ms but never last). The release
(S7/S8, the main thread's bit, the counter, stages 5-9) takes 17-20 us.

**Base, 16 CPUs** (`a5-fb-u16`): barrier to end 1.37 / 1.33 / 0.92 ms (still / turn / walk). The barrier fires before the kick, so
the sampling is dispatched 0.65 ms after the group's start; the job runs 0.66 ms (items' loop 0.17 ms on all workers).

**The long pole.** At both CPU counts the sampling job, started late by the main thread's kick. Inside the job the items' loop
is the biggest part, and the palettes are a quarter of it: the engine's palette update and the copy are 0.24 of the loop's 0.96 ms
of work at 4 CPUs still. The rest is the 1,273 items' placement rows and the class items. At 4 CPUs the job is CPU-bound (CPU 86-92%
of its wall time) and the other worker already runs three quarters of the chunks; the game's runnable threads exceed the 4 CPUs in
65-73% of the census's samples.

**Scaling with actors** (`crowd-anim`, `a5-m-c4` / `a5-m-c16`, n0 / n40 / n80 placed bandits, with the dispatch fix):

| | 4 CPUs | 16 CPUs |
|---|---|---|
| skins sampled | 685 / 1,220 / 1,758 | 718 / 1,243 / 1,773 |
| updates/s | 126 / 75 / 59 | 231 / 165 / 138 |
| barrier to end | 1.59 / 3.04 / 3.93 ms | 0.99 / 1.59 / 1.91 |
| the job's run | 1.41 / 2.69 / 3.58 | 0.72 / 1.15 / 1.59 |
| items' work (summed) | 1.03 / 1.87 / 2.69 | 1.02 / 1.65 / 2.24 |
| ... palette update + copy (summed) | 0.25 / 0.71 / 1.20 | 0.26 / 0.59 / 0.95 |
| sampled builds and `MarkDue` / listing | 0.16 / 0.27 / 0.34, 0.07 / 0.14 / 0.20 | 0.13 / 0.19 / 0.24, 0.05 / 0.09 / 0.12 |

The job grows about 2 us per skin at 4 CPUs and 0.8 us at 16. The palettes' share of the items' work grows to about 45% at 80
bandits. At 16 CPUs the loop is parallel (0.35 ms at n80) and the serial parts (`MarkDue`, listing, roots, marking) are most of it.

## 2. The fixes, cheapest first

1. **Dispatch the sampling before the render-side frame starts** (`ea9ca5e92`). `KickSample` ran every registered pool's frame start
   before it dispatched the sampling job. Texture transforms' frame start (the only perRender pool with one) reads all ~5,400 installed
   entries and fed only the renders' uploads, not the sampling job. The game-side pools' frame starts still run first (fade seeds'
   kick takes what its frame start read); the perRender ones run after the dispatch (a scope at the kick's end). The sampling now
   starts at the group's start: dispatch after start 1 us at 4 CPUs (was 0.32 ms), 2-20 us at 16 (was 0.65).
2. **End the sampling's group place after its engine reads** (`f7aa326fb`). `RunSample` releases the member right after `Sample`
   (whose last step is the registered game-side pools), before `MarkSampled`, `StageSampled` and the forced applies, which read only
   DCLF's rows. The member scope (the outside-member counter) ends at the same point. 0.15-0.25 ms off the group.
3. **A flat map for texture transforms' values** (`4a82fa885`). With fix 1 at 16 CPUs the seal became the group's last part in 89% of
   updates: the main thread's game half still ran the 0.66 ms frame start between the kick and the seal. The values went into a fresh
   `std::unordered_map` per ticket (5,400 node allocations); `ankerl::unordered_dense::map` with the same keys takes 0.23 ms at 16 CPUs
   and 0.31 at 4 (was 0.66 and 0.83). The render side's lookups are unchanged.

**Not done, and why:**

- **More parallel chunks or more frame-critical runner slots.** At 4 CPUs the job is CPU-bound, the second worker already takes
  most chunks, and the CPUs are oversubscribed; host threads are idle during the group, but there is no idle CPU for them. At 16
  CPUs the loop is already 0.17 ms. No gain to buy.
- **Starting members before the barrier.** No member other than the sampling is ever the long pole. The sampling's first engine
  reads (`MarkDue`'s move keys, which list 3's writers push, and the node walks behind them) need list 3 done, which is what the
  barrier means.
- **A5, producer-side palettes.** The palettes are 25% of the items' work normally (0.24 of 0.96 ms at 4 CPUs) and about 45% with 80
  bandits. The animation job writes bone locals only; NPC world bones are written later in Cell animations (after stage 5) and the
  player's in Non render-safe AI (list 6), so a palette computed at the animation job's end reads the same previous-update world pose
  the group reads now, earlier, and moves the CPU into list 3, which the barrier waits for on the same CPUs. It would also have to
  prove CBPC and HDT-SMP never write after it. The gain at normal actor counts is at most ~0.1 ms of wall time at 4 CPUs, so it was
  not built. With many animating NPCs it becomes worth measuring again (open items).
- **Raising the sampling threads' OS priority.** The job waits for a CPU 8-14% of its time at 4 CPUs, mostly behind the main, render
  and submission threads (priorities 13-14), which a worker at above normal would not pass. Not tried.

## 3. Numbers: base against the final build

Census `native-vulkan+sched-census+sched-invariant`, uncapped (`--set 'saved_settings.Advanced={"Update Rate Cap"=0}'`), pose
watch and `dclf.stats` on, /O2, back to back: base `rw-a5-base` (9dace3de3: febf021cd with the parts' recorder only), final `rw-a5`
(4a82fa885). Medians over the drawn updates of each segment.

| | 4 CPUs base (`a5-fb-u4`) | 4 CPUs final (`a5-ff-u4`) | 16 CPUs base (`a5-fb-u16`) | 16 CPUs final (`a5-ff-u16`) |
|---|---|---|---|---|
| updates/s still / turn / walk | 153 / 145 / 207 | 160 / 148 / 227 | 231 / 229 / 308 | 283 / 279 / 353 |
| **barrier to group end**, still / turn / walk | **1.70 / 1.81 / 1.26 ms** | **1.34 / 1.39 / 0.86** | **1.37 / 1.33 / 0.92** | **0.70 / 0.65 / 0.49** |
| sampling dispatched after the group's start (still) | 0.32 ms | 0.001 | 0.65 | 0.002 |
| Main::DrawFrame (CS's hook), still | 1.89 ms | 1.54 | 1.59 | 1.22 |
| WaitForFrameJobs, still | 3.73 ms | 3.83 | 1.86 | 1.52 |
| update, still | 6.39 ms | 6.19 | 4.10 | 3.38 |
| pose watch: player palette sampled | 17,625 of 17,626 | 18,388 of 18,389 | 22,800 of 22,801 | 24,980 of 24,981 |
| NPC palette sampled | 89.2% | 88.2% | 86.8% | 86.5% |
| job counting | every round matched | every round matched (16,840 checks) | every round matched | every round matched (23,425) |
| barriers / frame rounds | 16,155 / 16,155 | 16,779 / 16,779 | 21,361 / 21,361 | 23,382 / 23,382 |
| list 3 / pre-shadow list 4 job ends inside a group | | 0 of 6,760 | | 0 of 6,749 |
| engine reads outside a member | 0 | 0 | 0 | 0 |

One player update per run goes unsampled, as in Stage A's runs. Earlier pairs gave the same direction: at 4 CPUs
`a5-r-u4` (fixes 1-3) 164 / 156 / 222 against the morning's Stage A numbers (152 / 152 / 213), and fix 1 alone `a5-f1-u4` 156 /
123 / 211 against `a5-f1-u4` base 140 / 139 / 202 (that pair's turn segment ran with a heavy tail: its job's mean was 1.8 ms against
a 1.35 median).

A repeat 4-CPU pair in the other order (`a5-ff2-u4` then `a5-fb2-u4`): 163 / 154 / 229 against 154 / 145 / 195 updates/s, barrier
to end 1.27 / 1.29 / 0.82 against 1.69 / 1.76 / 1.34 ms.

**Reading.** At 16 CPUs the group is half as long and the update rate is up 15-22%. At 4 CPUs the group is 0.4-0.5 ms shorter
and the update rate gains 5-6% still, 2-6% turning and 10-17% walking over the two pairs: the 4 CPUs are oversubscribed (the census's I-1 over 4 CPUs in 65-73% of samples, other
processes up to 10 CPUs on the machine), so the engine's later lists take part of what the group gave back in CPU contention
(WaitForFrameJobs did not shrink; Main::DrawFrame and the update did). Decision 292's pre-race rates at 4 CPUs (190-206 /
179-183 / 224-231) are not reached: they came from lists 4-7 running beside the sampling (the race).

## Runs

/O2 (`build/Opt`), `CS_TEST_BACKGROUND=1`. Stages `rw-a5` (the step's build), `rw-a5-base` (9dace3de3) and `rw-a5-se` (SE), all
deleted after. Census runs are uncapped with the pose watch and `dclf.stats`; their only failures are the invariant's known limits
(I-1, I-2 at 4 CPUs, and I-1 at 16 with other processes running), as in Stage A.

| Config | Build | Label | Result |
|---|---|---|---|
| census 4 CPUs | base | `a5-b0-u4` | parts measured (section 1) |
| census 4 CPUs | base + kick steps | `a5-k-u4`, `a5-k2-u4` | the kick is texture transforms' frame start |
| census 4 CPUs, back to back | fix 1, then base | `a5-f1-u4` (both stages) | barrier to end 1.43 / 1.57 / 1.05 against 1.77 / 1.83 / 1.28 ms |
| census 4 / 16 CPUs, crowd-anim 4 / 16 CPUs | fix 1 + palette timing | `a5-m-u4`, `a5-m-u16`, `a5-m-c4`, `a5-m-c16` | section 1; at 16 CPUs the seal ends 89% of groups |
| census 16 / 4 CPUs | fixes 1-3 | `a5-r-u16`, `a5-r-u4` | 301 / 270 / 354 and 164 / 156 / 222 updates/s |
| census 4 / 16 CPUs, back to back | base, then final | `a5-fb-*`, `a5-ff-*` | section 3 |
| native-vulkan, guest, native-d3d12 quick | final | `a5-v` | passed |
| d3d11 quick | final | `a5-v`, `a5-v2` | first: crashed at boot (null read in the NVIDIA driver under DXVK's `DxvkImage::updateDebugName`, 11 s in, before any world frame); rerun passed |
| native-vulkan+stall-walk | final | `a5-v` | passed; 88,343 rounds, every round matched; 3,855 barriers of 3,856 frame rounds at the exit report (the last round was in flight on the main thread; a round without its barrier is fatal at its close) |
| native-vulkan+pose-watch | final | `a5-v` | passed; player and NPC palettes sampled 1,813 of 1,814 updates; 0 list 3 or pre-shadow list 4 job ends inside 1,822 groups; 1,748 barriers of 1,748 rounds |
| native-vulkan+first-person-switch, three times | final | `a5-v` | passed all three; every load-in burst's spike 1.08-1.14 (no missing first-person frames) |
| native-vulkan+crowd-anim | final | `a5-v` | passed |
| SE 1.5.97 d3d11, native-vulkan, guest quick | final | `a5-se` | passed (`game.save=SETest`, TressFXSSE off, ImprovedCameraSE off in native, shot references off, `*TerrainHelper.esp` added to the SE profile and removed after); barriers 98 / 103 / 102 of as many frame rounds |
| `-DSC_UNITY_BUILD=OFF` (Dev-Fast, `build/NoUnity`) | final | | built clean (beside the functional runs, which is why stall-walk and pose-watch saw saturated CPUs) |
| census 4 CPUs, back to back (repeat) | final, then base | `a5-ff2-u4`, `a5-fb2-u4` | 163 / 154 / 229 against 154 / 145 / 195 updates/s; barrier to end 1.27 / 1.29 / 0.82 against 1.69 / 1.76 / 1.34 ms; player palette sampled 18,530 of 18,531 |

## Decisions made by the agent (to confirm)

1. **Measure with a parts' recorder in the stall probe** (`stall-group.csv`), not with hops: the hop table fills after about 6,700
   updates of a census and records the player's positions with every hop.
2. **The perRender pools' frame starts run after the sampling's dispatch.** They feed only renders' uploads, which come after the
   ticket's game half in either order; the API comment says a perRender pool's frame start may run beside the ticket's sampling job.
3. **The sampling's group place ends after `Sample`**, before the job's bookkeeping, which reads no engine memory. The release at the
   job's end stays as the fallback (idempotent).
4. **A flat map for texture transforms' values**, same keys and lookups, rather than an index by list entry: the render's list differs
   from the game half's often (a new list every 2-3 frames), so the keyed lookup stays.
5. **A5 not built**: palettes are a quarter of the items' work at normal actor counts and the world bones the producer would read are
   the same previous-update pose; the measured gain does not pay for the physics-plugin proof it needs.
6. **No runner-slot or chunk changes**: at 4 CPUs there is no idle CPU to give them; at 16 the loop is already short.
7. **Base for the comparison is febf021cd plus the recorder** (9dace3de3), so both builds report the same parts; the recorder does
   nothing without the stall probe.

## Open items and risks

- **4 CPUs stay CPU-bound.** The group is shorter, but the update rate follows the total CPU at 4 CPUs. What is left on the group's
  path there is the sampling job's own work (1.3 ms CPU still), mostly the items' loop and the serial `MarkDue` and listing.
- **The seal at 16 CPUs** still ends about half of the groups (group start to seal 0.65 ms against the job's 0.60): after DCLF's game
  half, `Routed::GameFrame` runs the UI jobs' wait, the interface record and the scene graph upkeep before the seal. An earlier seal
  needs proof that nothing joins the group after DCLF's game half in the same update.
- **Many animating NPCs**: the job grows about 2 us per skin at 4 CPUs (3.6 ms at 80 bandits) and the palettes reach 45% of its items'
  work. A5 or a cheaper palette path is worth measuring there; the serial parts at 16 CPUs (`MarkDue`, listing) scale with actors too.
- **Texture transforms still read ~5,400 entries per ticket** on the main thread (0.23-0.31 ms). Reading only entries that animate
  would remove most of it.
- **The chain turn** (the sampling waits for the previous ticket's upload) is 0.2-0.3 ms at p90 at 4 CPUs.
- **The sampling's OS priority** (section 2) was not tried.
- The risks of Stage A's open items stand (the render thread's wait for its own ticket's upload, the first-person weapon after a load).

## Proposed decision-log line

296. **rw-a5: a shorter copy group** ([rw-a5.md](rw-a5.md)). The stall probe records the copy group's parts (`stall-group.csv`). The
     group's long pole was the frame values' sampling, dispatched late because texture transforms' frame start (a perRender pool,
     0.8 ms reading ~5,400 entries on the main thread) ran inside the kick first. Now the perRender pools' frame starts run after the
     dispatch, the sampling releases its group place as soon as its engine reads are done, and texture transforms' values use a flat
     map (a third of the time). Producer-side palettes (A5) were measured and not built: palettes are a quarter of the sampling's item
     work, the world bones they read are the previous update's in either place, and at 4 CPUs there is no idle CPU to move work to.
     Census back to back (/O2, uncapped): barrier to group end 1.70 / 1.81 / 1.26 to 1.34 / 1.39 / 0.86 ms at 4 CPUs and 1.37 / 1.33 /
     0.92 to 0.70 / 0.65 / 0.49 at 16; updates/s 153 / 145 / 207 to 160 / 148 / 227 at 4 CPUs (a repeat pair 154 / 145 / 195
     to 163 / 154 / 229; CPU-bound there) and 231 / 229 / 308 to 283 / 279 / 353 at 16. Stage A's proofs hold: a barrier in every
     round, job counts matched, no list 3 or pre-shadow list 4 job end inside a group, the player's palettes sampled in every update
     but one a run, no engine reads outside a member. Quick in four modes (d3d11 after one boot crash in the driver),
     stall-walk, pose-watch, first-person-switch three times, crowd-anim and SE quick passed; the non-unity build is clean.
