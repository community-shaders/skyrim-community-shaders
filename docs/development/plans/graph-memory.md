# graph-memory: graph-mode excess and growth after a flight

Lead `memgap`, 2026-12-10, branch `fix/graph-memory` (base 2dfe755951), worktree `org-port-worktrees/wt-b`, stage
`memgap`. Config `tools/cs-test/configs/flight-mem-quick.toml` (commit `cb77ea4407`): two legs of cellfly seed 1 at
9000 units a second, 1500 above the ground (about 25 s of flight), marks at the start, 12 s in, the end and 15 s held
still (`held-15`). It keeps `flight-mem-short`'s signs: the held-still rise in both native modes and the D3D12
non-local excess.

## Before and after

Private bytes and working set (MiB), D3D11 as the baseline. Before: base build (`mg-q-*`); after: `7406738fe7`
(`mg-a-*`). Lab runs vary by a few hundred MiB between runs (compare the two D3D11 rows, which no change here touches).

| Mode | Build | fly-end private | held-15 private | held-15 working set | peak private | held-15 non-local |
|---|---|---|---|---|---|---|
| d3d11 | before | 12,045 | 11,316 | 5,480 | 13,010 | 306 |
| d3d11 | after | 12,569 | 11,815 | 5,821 | 13,947 | 314 |
| native-vulkan | before | 18,320 | 24,675 | 18,785 | 25,051 | 797 |
| native-vulkan | after | 14,196 | 13,808 | 8,690 | 14,230 | 788 |
| native-d3d12 | before | 16,649 | 24,416 | 18,679 | 24,852 | 1,942 |
| native-d3d12 | after | 14,119 | 13,986 | 9,185 | 14,334 | 2,040 |
| guest | before | 15,130 | 14,972 | 9,848 | 15,189 | 688 |
| guest | after | 15,046 | 14,684 | 9,295 | 15,062 | 813 |

The held-still rise (about 500 MB/s for 15 s after the flight in both native modes) is gone: held-15 now sits at or
below fly-end. Part of the private-bytes gap that remains is not RAM: memsurvey (decision 516,
`plans/memory-survey.md`) found the NVIDIA Vulkan driver commits 3.4-4.2 GB of write-combined, non-resident regions for
device-local memory, counted in private bytes but not in the working set.

## Cause 1: frame holders waited behind the engine lane

Attributed with a process-heap probe (`RtlAllocateHeap` call sites; the 19 MB heap segments are invisible to the
`NtAllocateVirtualMemory` hooks). The held-still growth was `ReplayMaterialRecords` (3.8 GB at held-15 on base), the
`SceneTables` columns (0.8 GB) and the water scene captures, all held by DCLF frame tickets: live tickets climbed to
535 after the flight, where a handful is in flight.

Frame tickets, installed frames and rendered snapshots retired through the snapshot retire queue's engine lane, in push
order, behind the scene objects a fast flight releases (thousands an update). The lane drains under its 2 ms budget, so
each ticket waited behind that backlog for seconds after its GPU work was done.

Fix, commit `03ee805d12` `fix(snapshot): let go of frame holders first`: a third retire lane, `Lane::Frame`
(`Snapshot/Retire.h`). Snapshots, DCLF's frame tickets (`FrameDriver.cpp`) and installed frames (`FrameView.cpp`) go
to it. The main thread drains it right before the engine lane at the same idle tick, with no budget: it holds a few
entries an update, each let go once its frame's GPU work is done, as before. No new tuning rule; the engine lane is
unchanged. After: live tickets 3-8, the frame lane's longest drain about 1.9 ms, and `ReplayMaterialRecords` 85 MB
and the `SceneTables` columns 15 MB at held-15, no longer growing.

The frame lane is part of the main-thread retire system tracked as design debt in `dclf-architecture-defects.md`.

## Cause 2: shader bytecode held twice

What remained at held-15 was static from fly-start: the CS process heap was 3.84 GB in native Vulkan against 0.97 GB in
D3D11. Two of its biggest sites were duplicates:

- DCLF stage binaries (2,620 stages, about 250 MB): DCLF's stage cache holds each artifact, and ORG's shader compiler
  kept another copy in its memory cache. Commit `2650bdf718`: DCLF's stage requests set `keepInMemory = false`, as the
  D3D11 shader store's do.
- Engine shader bytecode (1,587 shaders, about 220 MB): held by the recorded `ShaderDescription` and copied again into
  the Tripwire handle that wraps the shader. Commit `7406738fe7`: the handle shares the description's bytes and keeps
  it alive; shaders created through the handle device still copy.

## D3D12 non-local memory (not fixed)

Native D3D12 holds about 1.2 GB more non-local memory than native Vulkan at held-15 (2.0 GB against 0.8 GB), most of it
from fly-start on. A shard report (diagnostic build) showed the main pool's frame shards holding 550-880 dead recordings
at the end, pinned by the unkeyed inline late-batch lists of keepable runs (`PreparedRhiExecutionBatch::RecordInline`
re-records each submission, and on D3D12 every inline run is unkeyed), and kept shards about 125.

Tried and reverted (ORG):

- Inline lists as `Kept`, one new group per run: 649 allocators, non-local not meaningfully lower.
- One `KeptListKind::InlineLists` group per epoch: 833 allocators, non-local not meaningfully lower.

Separate inline shards trade a small non-local gain for 330-510 more allocators. The AMD driver removes the device near
2048 allocators (decision 455), and each allocator costs about 2 MB of video memory there, so neither was kept. A fix
needs a design choice: record inline batches once and key them, or reset their shards on another rule.

## What is left

- Graph modes still sit 2.0-2.9 GB above D3D11 in private bytes at held-15, and 2.9-3.5 GB in working set. The static
  CS heap is the biggest known part: `rhi::VulkanDescriptorHeap` (205 MB), DCLF programs that copy each stage's binary
  (`ShaderPrograms::FinishEntry`, about 230 MB across 501 programs; sharing them touches every pipeline builder),
  `SIE::ShaderCache::AddCompletedShader` (185 MB, in D3D11 too), and ORG's copy-queue and image-view tables.
- D3D12 non-local, above.
- Tracy's per-thread producers (0.6-0.9 GB, every mode): fixed by memsurvey, decision 516.

## Decisions taken without the user

- The frame lane drains without a budget: its entries are few and each frees a frame's state, and any budget would
  bring back the backlog it removes.
- Diagnostics (allocation, heap and shard probes) stay uncommitted.
- The D3D12 inline-shard experiments were reverted: the allocator cost on AMD outweighs their small non-local gain.
