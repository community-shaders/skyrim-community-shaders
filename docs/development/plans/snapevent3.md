# snapevent3: `free` with the plugin windows, the written items, the read cost, SE (phase 3)

Lead `snapevent3`, branch `fix/snap-free` (org_integration 367c7409d), worktree `org-port-worktrees/snapevent3`. Continues
[snapevent2.md](snapevent2.md). Everything is behind `CS_SIM_SNAPSHOT`, off by default. No SceneWriterFramework change.

## 1. `free` with the CBPC / HDT-SMP windows hung crowd-anim

**Cause: a lost wakeup, not a leaked count.** The update's copy group completes on whichever worker releases it last, and
`Complete` called `Lane::CloseReadWindow`, which closed *any* open window. Under `free` the only windows are the physics plugins'
(CBPC's from Main::Update's entry to the stage reset, HDT-SMP's from the temp effects call to the capture). A group ending late
cleared the open bit of the next pass's entry window while the main thread waited in `OpenWindow` for the writers in flight. The
last writer then saw no open window, so it did not notify (`~WriterScope` notifies only when the bit is set), and the main thread
slept in `WaitOnAddress` with the count already at 0. That matches both dumps: no thread in a writer span, and the 200 ms
warning never printed, because it ran only after a wake. `read` and `off` rarely hit it: their capture window was usually still
open when the next entry came, so the entry did not open one.

**Fix (`Lane.cpp`).** The gate word holds the open bit, a 15-bit window number and the writer count (16 bits). `OpenWindow`
returns the id of the window open on return. `CloseWindow(id)` closes only that window, in one compare-exchange, so an open and a
close on two threads cannot leave the bit set with no owner. The copy group's end closes only the window the capture opened
(`g_captureWindow`; none under `free`, where the capture closes HDT-SMP's). A waiting open ends if its window is closed under it.

Runs (native-vulkan, `free`, CBPC and HDT-SMP on): crowd-anim `ca-free`, `ca-free3`, `ca-free-w`, `t-free`, `t-freeasync`
passed (5 of 6); `ca-free2` lost the device at the first world frame, before any lane step: a different defect, filed in
dclf-open-defects.md (Open crashes). lane-combat `lc-free` and quick `q-free` passed.

## 2. The structure delta

### What still reads live under `free` (crowd-anim, before this round)

| Reader | Live under `free` | Evidence |
|---|---|---|
| Rows' other half with no scene record | 149,728 of 51.1M (0.29%): written or settling items 146,402, movers 2,755, roots' dependents 571 | `[SimPub]` split added this round (`ca-free`) |
| Lights with no record | 490 (lights added after the seal) | `[SimPub]` |
| Copy group members reading structure | the frame-start job about 60-100 per 1.4 s window, cut plans about 3 | member census, sites added this round |
| SceneCapture's seven Touch sites, LodSegments, Classification, light cull filter | 0 in members | member census |
| In-world attaches and detaches while a group ran | 912 on the main thread, 2,575 on others | `[SimPub]` |

### Done: written items are kept

Written and settling items that are not movers were never in the scene family's kept set, so they were read live at every
sample. FrameValues' `writtenItems` (kept for 120 jobs, already indexed for the actor family) now joins the kept set: a new one
marks the set changed, so it is seeded like a mover (in the sampling job under `read`, at the seal under `free`) and read from
records after its first samples.

| crowd-anim, `free` | before (`ca-free`) | after (`ca-free-w`) |
|---|---|---|
| other halves live | 149,728 (written 146,402) | 3,944 (movers 3,346, written 598, dependents 0) |
| kept sets handed over | 30 | 54 (289 us mean to make and seed) |
| rates n0/n40/n80 | 471/350/294 (CPUs busy) and 687/523/476 (`ca-free3`) | 661/531/465 |

quick `read` (`q-read-w`): 621 live of 330k, 14 kept sets.

### Left: the full structure delta (design-sized)

The remaining live reads are each object's **first** sample, and the structure walks:

1. **First samples.** A geometry new to a kept set has no record until a seed reads the engine, and under `free` the only safe
   seed point is the seal. The records have to be made where the geometry appears, on the editing thread right after the edit:
   `NoteStructure` (attach, after) seeds the attached subtree's geometry, property, alpha and node records, keyed by geometry, and
   the composer composes a kept entry from records alone. A row sampled before its entry's first table then takes it from the
   composer's newest values (or waits a job) instead of the engine. Cost: a subtree walk per in-world attach on the attaching
   thread (24.6k child edits in crowd-anim; cell loads attach thousands of geometries on the IO and main threads). Expected
   result: 0 live other halves, and the seal's seeding (27 a run, 283 us) goes away.
2. **The frame-start job and cut plans** walk subtrees in copy group members, which under `free` no longer hold the engine's
   writers. Both post their results through channels, so under `free` they can run at the sync point (as the seal's seeding does)
   instead of as members. A paused game takes no lane steps, so they need a fallback to members when no seal comes.
3. **The main thread's game half** (category capture, mirror requests, `FindCategoryNodeLive`) reads structure on the main
   thread beside the tail. Structural edits on tail threads (2,575 in crowd-anim, equipment attaches from Actor anim and IO
   attaches) race it under `free`. The same races exist under `off` for the members (the counter counts them there too), so this
   is not new with `free`; the fix is reading DCLF's mirror once its pump lags no edit, or SceneTracker's event records.

## 3. Read was slower than off in crowd-anim

Back to back, quiet (no `cpu_load` saturation), one sample each, native-vulkan, 16 CPUs. `free` here keeps the plugin windows.

| Run | n0 | n40 | n80 | read windows (waited) | writer waits (s) | tail after release |
|---|---|---|---|---|---|---|
| off (`t-off`) | 690 | 559 | 466 | 13,492 (12,063) | 24.5 | 2.38 ms |
| read (`t-read`) | 653 | 500 | 455 | 17,119 (16,129) | 35.1 | 3.33 ms |
| free, plugin windows (`t-free`) | 655 | 514 | 466 | 8,734 (8,387) | 7.6 | |
| free + `cs.havok_split=async` (`t-freeasync`) | 699 | 567 | 506 | 25,860 (15,785) | 9.4 | |
| read, actors only (`t-read-a`) | 679 | 550 | 459 | 16,789 (15,063) | 36.0 | 3.09 ms |
| read, actors + objects (`t-read-ao`) | 688 | 507 | 481 | 16,955 (15,160) | 33.6 | 3.10 ms |
| off again (`t-off2`) | 682 | 533 | 493 | 13,258 (11,868) | 24.9 | 2.30 ms |

**Read is about 3-8% slower, and the cost is the actor family's publish in the tail.** Main-only and lane passes cost the same
CPU in both modes (1.42 vs 1.43 ms, lane pass CPU 1.16 vs 1.21 ms). What differs is the tail: each actor job publishes its record
on its job thread (about 94 records a step at 12.8 us), which lengthens the tail by 0.8-1.0 ms a step. More main passes then run
beside it, so 3,500 more read windows open, and writer waits grow from 24.5 to 35 s. The actor family alone reproduces it
(`t-read-a`); objects and the scene family add nothing measurable. The pair-to-pair noise (the two `off` runs differ by up to 6%
at n80) is as large as the rate gap, so the tail and the window counts are the evidence.

**Not changed.** Moving the actor publishes to the sync point (in parallel on CS workers) would shorten the tail but put about
0.15-0.3 ms on the main thread at every lane pass in every mode, `free` included, where the tail costs nothing (no windows). `read`
is a transitional mode; `free` removes the cost.

## 4. SE 1.5.97

Stage `snapevent3-se`, save `SETest`, `*TerrainHelper.esp` added to the SE profile for the runs and restored after. native-vulkan
`read` and `free`, guest `read` and d3d11 `off` all reached the world and drew the scene. The three graph-mode runs were marked
"failed" only because cs-test compared them with the AE quick references (fixed on org_integration afcca6368: SE references
are now keyed apart from AE's). Their images match snapevent's passing SE shots. SE guest needs the current DXVK DLLs from
`CS AB nfg`. The `p3-se` base's DLLs lack `dxvkLockQueueSubmissions`, so guest is fatal at plugin load with them (`guest-rd`).

## Checks

All passed (native-vulkan unless named): observe and read quick in native-vulkan, guest and native-d3d12; read lane-combat,
lane-tour2 and stall-walk; free quick in guest, native-d3d12 and d3d11 (`q-free` above for native-vulkan); free lane-combat and
crowd-anim with the plugin windows (above) and without them (`CS_SIM_PLUGIN_WINDOW=0`: `lc-fr-np`, `ca-fr-np`). The changed
`.cpp` files compile in the unity build (`build\Opt`). They were not compiled alone.

## Commits

17563057b `fix(lane)`: the window fix. 309a25094 `fix(dclf)`: written items kept; the live-read split; member census sites.
67ace4cb0 `docs`: the device loss. This note.

## Runs

Stages `snapevent3` and `snapevent3-se`, both deleted at the end. `ca-free*`, `lc-free`, `q-free`: item 1. `ca-free-w`,
`q-read-w`: item 2. `t-*`: item 3, under the lab hold. `nvk-*`, `guest-rd*`, `d3d11-off`: SE. `q-obs-*`, `q-rd-*`, `q-fr-*`,
`lc-rd`, `lt2-rd`, `sw-rd`, `*-np`: checks. The only crash outside the items is `ca-free2` (filed).

## Decisions (to confirm)

- **A read window is closed by id.** The copy group's end closes only the capture's window, never a later one.
- **Written items join the scene family's kept set** (more kept set rebuilds: 30 to 54 in crowd-anim, 289 us each on a worker).
- **Read's cost is left as it is**: it is the actor publish in the tail, which `free` makes free.

## Proposed decision-log line

(next). **snapevent3: `free` with the physics plugins' windows, written items from records** ([snapevent3.md](plans/snapevent3.md)).
crowd-anim's `free` hang with CBPC and HDT-SMP was a lost wakeup: the copy group's end, on a worker, closed the main thread's next
read window while it waited for writers, so the last writer did not notify. Windows now carry a number and a close names its
window. Written and settling items join the scene family's kept set: crowd-anim `free` reads 3.9k other halves live instead of
150k. Read's 3-8% gap against off is the actor publish lengthening the tail by about 0.9 ms (more read windows); `free` has no
windows, so it is left. The full structure delta (first samples seeded at the edit, frame-start captures and cut plans at the sync
point, the game half's walks) is designed, not built. Default stays `off`.
