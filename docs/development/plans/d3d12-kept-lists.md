# d3d12-kept-lists: D3D12 keeps inline late lists as Vulkan does

Lead `d12kept`, 2026-12-10, branch `fix/d12-kept-resubmit` (feat/render-camera c224e11fe4), worktree
`org-port-worktrees/wt-b`, stage `d12kept`, ORG branch `fix/d12-kept-resubmit` (from 257ecf7). User decision: D3D12's kept
recordings work like Vulkan's. Every run here draws at 1080p on the RTX 5080.

## What diverged

One switch: `OwnedRecordingList::keepsList`, set false for a D3D12 queue in `RenderGraph::RecordPersistentSegment`
(decision 413). With it false, `PreparedRhiExecutionBatch` never keyed an inline late batch by its skip answers, so D3D12
recorded every inline batch at each submission. Nothing else in ORG, BasicRHI or CS branches on the backend for kept or
keyed recordings: kept whole recordings, cached ticket handoffs and the keyed resubmission path are shared. The pool's D3D12
shard rules (decision 514) follow from D3D12 allocators resetting only as a whole; they are not a divergence in behaviour.

## Change

- ORG `13dbace` `fix(execution): keep inline lists on D3D12 too`: `keepsList` is gone, with the temporary
  `CS_ORG_D3D12_KEEP_LISTS` and `CS_ORG_KEPT_LIST_DELAY_US` reads and the `keeps-off` zone reason. D3D12 now keys and
  resubmits inline replayable batches on stable runs exactly as Vulkan does.
- A list an inline batch keeps for its key is a `Kept` list (`CommandListLifetime`), in its own group per epoch
  (`RenderGraph::KeptListKind::InlineLists`, carried as `OwnedRecordingList::keptGroup`). A list recorded at each submission
  (not replayable, unstable run, an unkeyed pass runs) stays a `Frame` list. `RecordInline` sets the pair's lifetime and group
  before each `Begin`. Only D3D12 reads them (Vulkan shards take any list).
- CS `8f6af2ecd0` bumps the pin and drops `org.d3d12_keep_lists` and `org.kept_list_delay_us` from the switch registry and
  `switches.json`. `org.kept_list_check`, `org.list_lifetime` and the stall report's crash markers stay, so a hang would name
  the list and its label.

Why the lifetime: with keeps on and nothing else (`dk-a1`), a kept inline list sat in a frame shard for minutes, so the
shard never reset and every per-frame recording stacked on it stayed: 1,763 dead recordings in frame shards at held-15 and
non-local 2.78 GB, 0.85 GB worse than before. With the lists in their own kept shards, frame shards keep about 150 dead
recordings. Putting them in the epoch's kept-recordings group instead (`dk-c1`) gave the same memory and allocators, so
they keep their own group (they are re-recorded when a key changes, which then pins only inline shards).

## Memory, `flight-mem-quick` native D3D12, held-15

MiB. Before: base c224e11fe4 (`dk-before1`, `dk-before2`). After: the fix (`dk-b1`, `dk-b2`). Both carried an uncommitted
shard report at each mark (`_notes/d12kept/shard-diag-*.patch`), the source of the allocator and recording counts. Main
graphics pool; dead = recordings since a shard's reset whose list is no longer live.

| Build | Private | Working set | Non-local | Live allocators | Dead recordings (frame + kept) | Live lists |
|---|---|---|---|---|---|---|
| before | 13,017 / 12,847 | 8,215 / 8,276 | 1,923 / 1,945 | 302 / 299 | 667 / 722 | 1,255 / 1,256 |
| keeps on, lists in frame shards (`dk-a1`) | 13,877 | 9,094 | 2,779 | 398 | 1,901 | 1,462 |
| after | 12,670 / 12,603 | 7,906 / 8,009 | 1,848 / 1,865 | 374 / 398 | 426 / 404 | 1,445 / 1,484 |
| native Vulkan, after (`dk-b-vk`) | 13,452 | 8,868 | 849 | (one pool per shard, not counted) | | |

- Dead recordings fall by about 40% (frame shards 552-603 to 144-156; kept shards 115-119 to 260-270, the inline lists
  re-recorded on key changes). Non-local falls 75-100 MB, private 250-350 MB, working set 210-370 MB.
- Live allocators rise from about 300 to 374-398 (peak 399): the kept inline lists, 1-6 per batch (`kKeptLists`), need kept
  shards of their own. The AMD limit is near 2048 (decision 455).
- The submission thread no longer records the inline batches each frame: `[Pacing]` submit 2.2-2.9 ms a frame against
  2.3-4.5 ms before, on CPUs shared with other leads' builds.

What this shows about the D3D12 non-local excess: memgap read the 1.2 GB above Vulkan as dead recordings. It is not. Dead
recordings were about 700 of some 1,900 recordings in the pool, and removing about 280 of them freed under 100 MB of
non-local memory; adding 1,200 (`dk-a1`) cost 850 MB, about 0.7 MB a recording. Most of D3D12's non-local memory is the
live recordings themselves (about 1,450 live lists, kept recordings included), which D3D12 charges to the non-local segment
and the NVIDIA Vulkan driver does not. In RAM, D3D12 now sits below Vulkan: working set 7.9-8.0 GB against 8.9 GB, private
12.6-12.7 GB against 13.5 GB. So the remaining non-local difference is where command memory is counted, not memory D3D12
holds beyond Vulkan.

Decision 514's D3D12 shard rules are still needed: the Kept/Frame split is what keeps the kept inline lists from pinning
frame shards. Nothing there became unnecessary. Kept shards still hold about 4 lists each (1,391 live kept lists in 317
shards): kept groups split across shards, as listhold noted; not changed here.

## Stress round (the old hang)

Final build (no diagnostic), `org.kept_list_check=1` on every run, stage `d12kept`:

| Runs | Config | Result |
|---|---|---|
| `dks-1` | `quick` | passed |
| `dks-2..5`, `dkt-1..5` | `clouds-layers` (the config the hang reproduced in) | 9 passed |
| `dks-6`, `dkt-6` | keptlist's attach-loop (`_notes/keptlist/attach-loop.toml`: ten coc loads, a Volumetric Clouds toggle after each) | passed |
| `dks-7`, `dkt-7` | `switchin-stress` | passed |
| `dks-8`, `dkt-8` | `vram-loads` | passed |
| `dku-1..4` | `clouds-layers` with `org.list_lifetime=1` too | 4 passed |

No stall, no device loss, no kept-list check finding. Most runs shared the CPUs with other leads' builds (up to 13 of 16
CPUs). The kept-list check learned the recording threads in each run ("noting the lists recorded on thread N"); the
`dku` runs' lifetime counter confirms the inline lists were submitted again (65,536-131,072 resubmissions a run, every one checked, no lifetime event).

## Decisions taken without the user

- The workaround is removed without a found cause, by the user's decision: the hang was 1 in 48 runs on f60112fc8 and 0 in
  74+ since. The check and markers stay as the tripwire. If it hangs again, capture the stall report (the markers name the
  list and label, the check names what changed under it) before anything else.
- Kept inline lists get their own group per epoch rather than the epoch's kept-recordings group: the same memory and
  allocators measured, and a key change's dead recording then pins only inline shards.
- The shard report stays uncommitted (`_notes/d12kept/shard-diag-org.patch`, `shard-diag-cs.patch`).

## Memory readings report working set (task 2)

CS `312b29b40b` `feat(cs-test): report working set beside private`. `CS-AB-memory.csv` already had `workingSetMiB`; it gains
`peakWorkingSetMiB` as a last column (the kernel's peak, which catches a spike between two rows). `vram-json` dumps gain a
`process` object (private bytes, working set, peak working set). `compare.py` prints working set at each mark beside private
bytes and a peak working set column in its peaks, and reads older probe files without the new column ("-"). README
describes the memory output. `tests/test_compare.py` covers both file versions; the suite stays at 30 failures (now 173
passed).

## What is left

- D3D12's non-local figure stays about 1 GB above Vulkan's: live command memory, counted there on D3D12 only. Lowering it
  means fewer or smaller live recordings (kept recordings' batch count, kept groups split across shards), not dead ones.
- Kept shard packing (about 4 lists a shard) and idle allocator retirement, from decision 514's notes.
