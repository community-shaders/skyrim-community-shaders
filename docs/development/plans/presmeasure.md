# presmeasure: phase 0 of presentation interpolation (measurement)

Branch `perf/present-measure`, from org_integration 5e0e98461. Plan: `presentation-interpolation.md`, phase 0.

## What it measures

Every Present (stall probe on, `CS_STALL_PROBE=1`) now records what the render drew, so the next phases can show before and after:

| Column | Meaning | Written by |
|---|---|---|
| `values_seq` | DCLF's frame values upload job this render kicked (`FrameValues::Kick`). The report joins the watched rows by it. | `StallProbe::OnValuesKick` |
| `alpha_main` | The presentation clock's blend factor for the main-pass sources (player, mount, first-person, camera position) this render drew with, in [0, 1], 1 = the newest sample. Blank while nothing blends. | `StallProbe::OnPresentationAlpha(main, lane)`, render thread, once per render (phase 2 calls it) |
| `alpha_lane` | The same for the lane's sources (NPCs, physics). Blank while nothing blends. | same call |
| `cam_x`, `cam_y`, `cam_z` | The drawn camera eye: `FrameCamera::TakeDrawn`'s view after late look (and, from phase 2, after the position blend). | `StallProbe::OnDrawnCamera` |
| `player_x/y/z` | The player's drawn body: the mean bone translation of its largest skin's palette block (current half) in the palettes the render's upload sends (`FrameValues::RunUpload`, after `DrawStill`). Phase 3's blend step goes before this point, so it will show the blended value. | `MeasureDrawnBodies` |
| `npc_x/y/z` | The same for the watched NPC (`watch` test command). | same |

Blank cells mean no value: no blend yet, no watched row, or the upload job's ring entry was overwritten (kept for 131072 uploads).

How the rows are found without main-thread walks or render-thread engine reads:
- DCLF's sampling job (a copy group member, which may read the engine) already takes each actor geometry's values from its
  `ActorRecord` in free mode (the default). When the record's actor is the player (0x14) or the watched NPC and the geometry is skinned,
  the job names its palette block (`StallProbe::OnActorPalette`; the geometry with the most bones keeps the watch).
- The upload job averages the block's bone translations (each bone's three rows carry it in w) from its drawn palettes and posts them
  by its sequence (`StallProbe::OnDrawnRows`). It reads only CS's rows.
- Not the placement row: a skinned geometry's row does not follow its actor. The first version read it and got the player's row stuck
  at load-time places while walking, and the NPC's moving in rare jumps.
- The `watch <n>[,<speedmult>]` test command picks the n-th nearest living NPC once, on the main thread (as `face-npc` does), and can
  speed it up.

For phase 2 (presclock): call `StallProbe::OnPresentationAlpha(main, lane)` once per render on the thread that renders, before its
Present (for example where `FrameCamera::TakeDrawn` blends). Pass the alpha used, or 1 for a held sample. With one clock (lockstep or
lane off) pass the same value twice. The columns stay blank on renders that never call it.

## The test and the score

- `interp-walk` (new config): judder-walk's place and heading, the player running west on auto-move at the normal run speed for about
  15 s, with a melee bandit placed at the player and `watch 0` making it the watched NPC; AI and combat on, god mode. No shots, no
  loads: it exits at the route's end. judder-walk itself has no moving NPC (tai), so this is the watched-NPC and running-player
  variant in one. At speed 300 the bandit fell behind at once; at run speed it keeps up for about 17 s and then stops on the slope
  near 19860,-25470 (its block later goes to another skin), so the route ends at 18800,-25000. `smooth.py` splits a series at a step
  over 300 units for that reason.
- `smooth.py <run>...` scores the cam, player and npc series per Present interval (second difference `d2`, `uneven`, `still`, `jerk`)
  and player minus eye and NPC minus eye (`rel d2`, `saw`). `--json` writes the numbers for comparing runs. Docstring has the
  definitions. A source stepping at 1/N of the render rate reads `uneven` 2(N-1)/N and `still` (N-1)/N; even motion reads 0.
- `judder.py` and `shake.py` no longer look renders up by snapshot id: per-render series come from the Present's own columns.
  `stall.py` reads the new columns (blank as None).

## Baseline (before)

Native Vulkan, `interp-walk`, stage presmeasure (git 80a9badc1 + the route commit), CPUs partly busy with other leads' builds.

| Run | Rates | Presents/s | Snapshots/s | cam d2 / uneven / still | player d2 / uneven / still | npc d2 / uneven / still | player-cam d2 / saw | npc-cam d2 / saw |
|---|---|---|---|---|---|---|---|---|
| `1202-223707-...-base-default` | defaults (cap 60, lane 60, display cap) | 144 | 60 | 5.22 / 1.15 / 58.3% | 5.52 / 1.17 / 58.3% | 5.21 / 1.15 / 58.2% | 1.86 / 12.6 | 4.15 / 8.3 |
| `1202-223806-...-cap30-base-lane20` | cap 30, lane 20, uncapped | 150 | 30 | 11.86 / 1.67 / 80.0% | 7.47 / 1.67 / 79.9% | 8.14 / 1.84 / 86.8% | 11.19 / 70.7 | 12.56 / 57.7 |

Reading: `still` is the share of renders that repeat a position. It matches 1 - source rate / render rate: 58% at 60 of 144, 80% at
30 of 150 for camera and player, 87% at 20 of 150 for the NPC. After phase 2 cam and player should read near 0 uneven and still, and
player-cam d2 and saw should drop (the 70.7 saw at the faults' rates is the camera and body stepping out of phase). After phase 3 the
NPC too. The JSON for both is in the session scratchpad (`base-default.json`, `base-lane20.json`); rerun `smooth.py --json` on the
run folders to get them again.

Also checked: `judder.py`, `shake.py` and `stall.py` run on the new tables; `guest-quick` and `d3d11+quick` passed (stall probe off,
nothing changes there).

## Changes

- `src/StallProbe.{h,cpp}`: the columns, the watch, the drawn-row ring.
- `src/Snapshot/FrameCamera.cpp`: passes the drawn eye (one line, shared file).
- DCLF `Core/Gpu/FrameValues.cpp`: the slot note in the free actor path, the seq note in Kick, `MeasureDrawnRows` after `DrawStill`.
  All behind `StallProbe::On()`.
- `src/Testing/Commands.cpp`: `watch <n>[,<speedmult>]`.
- `tools/cs-test`: `smooth.py`, `configs/interp-walk.toml`, `judder.py`, `shake.py`, `stall.py`, README.

## Proposed decision-log line

Presentation measurement (phase 0): each Present records its drawn camera eye, the drawn translations of the player's and a watched
NPC's bodies (palette centroids from DCLF's upload, joined by its sequence) and two reserved alpha columns; `interp-walk` + `smooth.py` score even
displacement per Present and body minus eye; judder.py and shake.py key renders on Presents, not snapshot ids.
