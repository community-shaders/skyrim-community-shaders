# lockremove: the copy group's locks and the read windows removed (phase 3 item 3)

Lead `lockremove`, branch `refactor/remove-read-locks` (org_integration a6b99963d), worktree `org-port-worktrees/lockremove`. User
decision 2026-12-02: remove the copy group and read windows once `free` is validated (355-357); the CBPC/HDT-SMP windows stay (U1).
Removal order: [snapsim-design.md](snapsim-design.md) section 7; locks L1-L4: its section 0.

## 1. What `CS_SIM_SNAPSHOT` means now

| Value | Writers | Readers | Locks |
|---|---|---|---|
| unset or `free` (default) | publish | the publication | none but U1's plugin windows |
| `observe` (diagnostic) | publish | the engine, each read compared with the newest record | none but U1's: **the live reads race the lane's writers** (torn values, and a structure walk beside an edit; structure walks still go to the sync point) |
| `off`, `read`, anything else | | | fatal at the first read of the switch, naming the value |

`CS_SIM_SNAPSHOT_FAMILIES` is removed (`free` already needed all three; every family publishes whenever the publication runs).

**Not a mode: the lane-less fallback.** DCLF installs on SE 1.5.97, AE 1.6.1170 and AE 1.7.104; the lane only on the first two, and
not where another plugin patched Main::Update's call sites (`Lane::Install` bails). There no step is sealed, `GetMode()` is `Off`,
readers read the engine, and the copy group is the gate, as before: native's stages 5-9 at the group's end (L1), guest's stage 5 held
(L4), the update's end waits for the group (L3). No tail runs there, so there is no L2. It is logged once at install
(`[SimPub] the simulation lane is not installed ...` and `[Snapshot] copy group: gated ...`) and never taken where the lane installs.
VR does not install DCLF.

## 2. What was removed

| Lock | Before | Now |
|---|---|---|
| L1 stage hold | under `off`/`read`: stages 5-9 at the group's end | at the seal (the capture's end) always; at the group's end only in the fallback |
| L2 read windows | entry (CBPC), housekeeping (AE +0x7F6), temp effects (HDT-SMP), capture -> group end; `free` skipped the non-plugin ones at run time | the housekeeping and capture windows and `OpenReadWindow`/`CloseReadWindow` (with the copy group's close and `g_captureWindow`) are gone. `CaptureBegins` closes HDT-SMP's window. `OpenWindow` opens only the plugin sites, only while that plugin is loaded (`Plugins()`, was `Free()`) |
| L3 update-end join | waited under `off`/`read` | `JoinAtUpdateEnd` waits only in the fallback |
| L4 guest stage-5 hold | `SetJobTaskEvent` detoured in guest | detoured only in the fallback |
| `read` mode | records read, locks kept | gone; `free` is the only reading mode |

Code: `Simulation/Publication.{h,cpp}` (modes), `Simulation/Lane.{h,cpp}` (windows), `Snapshot/CopyGroup.{h,cpp}` (`Gated()`),
`Snapshot/Publication.cpp`, `Snapshot/SideEffects.h` (docs), `ScenePublish.cpp` (the kept set's live seed under `read` and the
families check), `FrameRequests.cpp`, `PrimaryCull.cpp` (docs), `Testing/SwitchRegistry.cpp`, `tools/cs-test/switches.json`; about 40
"read mode" comments now say `free`. No cs-test config set `cs.sim_snapshot` or the families switch.

**What stays, and why:**
- `WriterScope`, `OpenWindow`, `CloseWindow` and the gate word: U1's plugin windows use them. With neither plugin loaded no window
  opens; a writer span costs one uncontended atomic increment and decrement.
- The Havok split's holds: `Physics::PluginBegin/End`, the step proper's span (`StepProperBegins/Ends`, `g_cellScope`), the lease.
- The copy group itself: members still start at the render-safe barrier (lists 1-3 of a lane pass are done, so the remaining live reads
  below see fewer writers), the capture step, the sync point's structure jobs (`SubmitStructure`) and their fallback to members after
  100 ms without a sync point (loading screens, paused menus), `Touch` and the members' engine-read census.
- `ReleaseEngine`, `GuestStageEvent`, the update-end wait, `pendingStage5`, `FindStagesManager`: the lane-less fallback.
- The live sampling paths (`SampleRow` on live movers, the engine palette call): `observe` and the fallback read them.

## 3. Live reads left under `free` (unchanged)

- The category capture (`CaptureCategories`: signature, `GatherCategoryNodes`, `PushCategoryRoots`) and
  `Coordinator::FindCategoryNodeLive`, on the main thread at the frame start, beside the tail's structural edits (snapevent4 section 4).
- About 600 written items in lane-combat with no seeded record, read live (projectiles or dropped items whose listed root
  `ListedRootOf` misses; snapevent4), and ~30 movers' other halves in crowd-anim.
- Light Limit Fix's LOD dimmer, written each drawn frame (snapevent2).
- ShadowBuild's texcoord records older than 4 flips read live (snapobj3); the loading-screen model's samples (decision 147).

## 4. Measurements

Native Vulkan crowd-anim, /O2, one sample each, under the lab hold, `CS_TEST_BACKGROUND=1`. Before is stage `CS AB dir3` (a6b99963d,
`free` the default), after is stage `lockremove` (c4a73b703). Main passes a second from the `[Physics] segment ... fronts` lines (10 s each).

| Run | n0 | n40 | n80 | plugin windows (waited) | writer waits (ms) | update-end joins waited | others' CPUs |
|---|---|---|---|---|---|---|---|
| before `lr-ca2-dir3` | 648 | 493 | 457 | 26,622 (16,343) | 48,775 (13,247) | 0 | 3.7 |
| after `lr-ca2-lockremove` | 636 | 479 | 377 | 26,589 (16,586) | 50,252 (16,520) | 0 | 3.9 |
| after `lr-ca3-lockremove` (repeat, reversed order) | 630 | 521 | 485 | 26,608 (16,453) | 50,054 (14,168) | 0 | 3.6 |
| before `lr-ca3-dir3` | 671 | 580 | 500 | 26,269 (16,179) | 45,412 (10,145) | 0 | 2.3 |
| after, no plugin windows `lr-ca2-nowin` (`cs.sim_plugin_window=false`) | 694 | 541 | 476 | 0 (0) | 0 (0) | 0 | 3.7 |

The first pair's n80 (377 against 457) looked wrong, so the pair was run again in reverse order: 485 against 500. In that sample the
engine's own Havok step took 1.04 ms against 0.62 ms (`[Physics] segment 'n80'`), which nothing here touches. Under `free` the native
code path is the same before and after (the removed branches were not taken: `free` already skipped the non-plugin windows, released
at the seal and did not wait at the join), so the differences are run-to-run noise (6% between two runs of one build, snapevent3).
Two earlier samples (`lr-ca-dir3`, `lr-ca-lockremove`) ran beside other leads' builds (10 of 16 CPUs) and are not used.

Main-thread waits: update-end joins waited 0 in every run (as before under `free`); guest's stage 5 held 0; read windows are only the
plugins' (about 26.6k a run with CBPC and HDT-SMP, none without). Code: 25 source files, +195 / -255 lines (Simulation and Snapshot:
+135 / -187); the rest is comments ("read mode" -> `free`).

## 5. Checks

All passed, stage `lockremove` (AE 1.6.1170) unless named; shots against references where the config has them.

| Check | Runs |
|---|---|
| quick, four modes | `lr-warm` (native-vulkan, warm-up), `lr-q-guest`, `lr-q-d3d12`, `lr-q-d3d11` |
| observe quick | `lr-q-obs`: mismatch counts reported (rows 36,391 checked, 0 transform, flags or bone mismatches) |
| lane-combat | `lr-lc-nvk`, `lr-lc-guest` (fight shot looked at) |
| crowd-anim with and without the plugin windows | `lr-ca2-*`, `lr-ca3-*`, `lr-ca2-nowin` |
| lane-tour2, stall-walk, lod-view | `lr-lt2` (fast travel inside), `lr-sw`, `lr-lod` |
| menu-scenes (paused menus) | `lr-ms-nvk`, `lr-ms-guest`: 0 structure jobs fell back; bursts within the config's limits |
| loading screens | `lr-load` (menu-loading: 23 structure jobs ran as members after 100 ms without a sync point, loading-model shot looked at), `lr-int` (native-interior: coc in and out) |
| SE 1.5.97 quick, four modes | `lr-se-native-vulkan`, `lr-se-guest`, `lr-se-native-d3d12`, `lr-se-d3d11` (stage `lockremove-se`, save SETest, TressFX off, `*TerrainHelper.esp` added and the profile's plugins.txt restored after) |
| the changed .cpp files alone | Simulation/Publication, Simulation/Lane, Snapshot/CopyGroup, Snapshot/Publication, ScenePublish, SwitchRegistry: `cl` with the build's flags, objects only |

Every run logs `[SimPub] simulation snapshot: free` (or observe) and `[Snapshot] copy group: its members read the simulation publication`.
The lane-less fallback cannot be run here (no AE 1.7.104 install). No crash or hang.

## Risks

- `observe` now runs with no lock: its live reads (members included) race the lane's writers. It is a diagnostic; a crash in it is not
  a product defect, but read its mismatch counts with that in mind.
- The lane-less fallback (AE 1.7.104) is the old code path and cannot be run here; nothing in it changed except that it is chosen by
  the publication's availability instead of the switch.
- A config or user ini that still sets `CS_SIM_SNAPSHOT=off` or `read` now stops the game at load with a fatal naming the value.

## Proposed decision-log line

(next). **lockremove: the copy group's locks and the read windows removed** ([lockremove.md](lockremove.md)). `CS_SIM_SNAPSHOT`
is `free` (default) or `observe` (its live compares now race the lane's writers); `off` and `read` are fatal, and
`CS_SIM_SNAPSHOT_FAMILIES` is gone. The read windows are only the CBPC/HDT-SMP ones (U1); the housekeeping and capture windows and
the copy group's close are gone. The seal releases the engine, nothing waits for the group, guest holds no stage. The copy group's
gate (stages 5-9 at its end, guest's stage-5 hold, the update-end wait) stays only for runtimes without the lane (AE 1.7.104, or
Main::Update's sites patched), where no step is sealed: not a mode, logged at install. Live reads left: the category capture and
`FindCategoryNodeLive`, ~600 written items in lane-combat, LLF's LOD dimmer. crowd-anim within noise of before (630-636/479-521/377-485
against 648-671/493-580/457-500), 0 join waits; without the plugin windows 694/541/476 with 0 windows and 0 writer waits.
