# flight-memory: graph-mode flights held 5-8 GB more than D3D11

Lead `memflight`, 2026-12-10, branch `fix/flight-memory` (feat/render-camera 7691967426), worktree
`org-port-worktrees/wt-b`, stage `flightmem`. Config `tools/cs-test/configs/flight-mem.toml`: cellfly seed 1's flight
(`fly 1:2500:1500:random:1:6`) with the kernel memory probe (`CS_AB_PROBE=1`, `CS-AB-memory.csv`) and ORG VRAM attribution
(`vram-json`) at each leg (`fly-1` to `fly-5`), the flight's end and 60 s held still.

## Measurements before

Private bytes (MiB) at the marks, base build. Other lab games shared the GPU, so the VRAM budget moved between runs.

| Mode | Run | fly-1..fly-5 | fly-end | held-60 | VRAM local |
|---|---|---|---|---|---|
| d3d11 | `mf-d11` | 13,621-15,497 | 15,012 | 14,593 | 6.9-7.6 GB |
| native-vulkan | `mf-vk0` | 19,407-20,786 | 22,883 | 24,725 | 7.7-8.1 GB |
| native-d3d12 | `mf-d12` | 23,241-24,257 | 27,019 | 29,429 | 8.8-9.1 GB, non-local 3.8 to 5.8 GB |
| guest | `mf-gs3` | 19,149-20,743 | 20,573 | 20,506 | 8.7-9.2 GB |

Every curve is flat over the flight's legs; it is a higher plateau, not growth with cells flown. The end-of-flight rise in the
native modes falls back in other runs (21.4 GB held-60 in `mf-vkp8`). ORG's own VRAM attribution is flat (DCLF 200-365 MB),
and BasicRHI's device-local total stays at 6.0-6.2 GB. The D3D12 non-local growth is the driver evicting under a budget other
games cut to about 7.2 GB.

## Attribution

A diagnostic build (not committed: `AllocProbe`, detours on `NtAllocateVirtualMemory`/`NtFreeVirtualMemory` keyed by a 7-frame
call site) split committed private memory by module. Held still, native Vulkan against D3D11:

| Module | d3d11 (`mf-d11p`) | native-vulkan (`mf-vkp8`) |
|---|---|---|
| CommunityShaders.dll | 0.9 GB | 5.1-5.2 GB |
| nvoglv64.dll (Vulkan driver) | 0.8-1.3 GB | 2.2 GB |
| EngineFixes.dll (game heap) | 1.7-2.0 GB | 1.9-2.3 GB |

The CS growth was objects that should have been gone: 377-424 live `FrameTicket`s and as many water scene captures, where a
handful is in flight. The biggest holders were FrameValues' staged palette runs (about 525 MB) and the water captures (about
760 MB), then ScenePublish `Seal`, WriterPublish and SceneSet's tables.

## Cause

Frame tickets, snapshots and captures retire through the snapshot retire queue's engine lane (`Snapshot/Retire.cpp`), in push
order. The lane drains at an idle main tick, which with the overlapped tail is about 9 a second, for 2 ms, plus at least 1/64 of
what waits. It took about 50,000 entries a second even with the camera still, and sat at 250,000 to 1,000,000 entries: every
ticket waited seconds behind them. The volume:

- `OnUpdateCellNode`'s POST (ScenePublish, WriterPublish) pushed each writer's hold on an animated cell root, one entry per
  reference: about 30,000 a second.
- `EngineReleases::Push` (FrameValues' released items and shading properties) and the materials' references: one entry each.
- `PushRetired` put each owner of a retired batch in its own slice, and an animated cell retires its events as owners every
  update: about 20,000 slices a second.

## Fix

Commit `427e1bdbbb` `fix(dclf): keep the engine lane from backing up`:

- `EngineReleases::Release` drops a writer's hold at once when another reference remains (a decrement that is not the last runs
  no destructor); only a last reference goes to the lane. Used by the two `OnUpdateCellNode` POSTs.
- `Snapshot::Retire::Gather` puts single references and small owners 64 to a lane entry, which waits for the newest frame any of
  them was pushed in. The drain pushes a partial entry first. Used by `EngineReleases::Push` and `GatherOwner` (materials).
- `PushRetired` slices owners 64 at a time, like references.

Nothing is dropped or capped: every object still goes through the lane, waits for its frame and is let go on the main thread.

## After

Lane input fell from 200,000-950,000 to 9,000-20,000 entries per 600 updates, and what a drain leaves from 75,000-600,000 to
500-11,000. Live tickets fell to 19-88 during the flight and 25 held still (224 once, at the flight's first loads; 286-424 before).

| Mode | Run | fly-1..fly-5 | fly-end | held-60 | CS.dll held-60 |
|---|---|---|---|---|---|
| native-vulkan, probe build | `mf-vkp8` (before) | 20,145-21,927 | 25,932 | 21,406 | 5,056 MB |
| native-vulkan, probe build | `mf-vkf2` (after) | 18,223-18,780 | 20,761 | 19,751 | 4,112 MB |

Without the probe, stage `flightmem`:

| Mode | Run | fly-1..fly-5 | fly-end | held-60 |
|---|---|---|---|---|
| native-d3d12 | `mf-d12` (before) | 23,241-24,257 | 27,019 | 29,429 |
| native-d3d12 | `mf-d12f` (after) | 21,263-22,705 | 28,406 | 26,086 |
| guest | `mf-gs3` (before) | 19,149-20,743 | 20,573 | 20,506 |
| guest | `mf-gsf` (after) | 18,380-18,716 | 19,978 | 19,634 |

Every run here was at 4K (before the lab moved to 1080p). The flight legs are flat in every mode, 1-3 GB lower than before.

## What is left

The plateau is flat; the gap to D3D11 that remains (about 4 GB on Vulkan) is held, not leaking:

- The Vulkan driver, about 1-1.4 GB over DXVK's: pipeline and descriptor memory for the native graphs.
- CS about 3 GB over D3D11: the graph modes' own state (DCLF scene tables and their publications, Tracy's queue at 660 MB in
  these Opt builds, the native graphs). Of what grows over the flight, FrameValues' staged palette runs (about 16 MB a live
  ticket) and the water captures (about 9 MB each) are the largest, held by the 20-25 tickets alive. Smaller tickets would be
  the next reduction.
- Native D3D12: the end of the flight (a long fast leg back to the start) rises by 5-6 GB and comes down only partly in 60 s
  (`mf-d12f` 28.4 then 26.1 GB), with non-local video memory growing 3.8-4.5 to 5.8-5.9 GB under a budget other lab games
  cut to 7.2 GB at times. Not attributed: the probe was not run on D3D12. Next: a probe run on D3D12 alone on the GPU.
- About 5 GB of 32 MB regions the probe never saw being committed, in D3D11 too (3.4 GB there): the game heap's arenas.

## Decisions taken without the user

- Writers' holds are dropped at once when not the last reference, rather than sent to the lane: a decrement that is not the last
  runs no destructor, and nothing reads the object through that hold after the writer's POST.
- Single references are gathered 64 to an entry, and wait for the newest frame of any of them (later than their own at most by
  one drain interval).
- The drain budget and its 1/64 floor are unchanged; with the volume cut the lane keeps up within the budget.
- FrameValues' `ReleaseLater` keeps the lane (gathered), not `Release`: its items may name objects the GPU frame still reads.
