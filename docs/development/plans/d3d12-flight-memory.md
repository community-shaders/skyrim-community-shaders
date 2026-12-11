# d3d12-flight-memory: native D3D12 holds about 5 GB more than Vulkan after a flight

Lead `d12mem`, 2026-12-10, branch `fix/d3d12-flight-memory` (feat/render-camera 62f088d234), worktree
`org-port-worktrees/wt-b`, stage `d12mem`. Config `tools/cs-test/configs/flight-mem.toml` (the open item of decision 496 in
[flight-memory.md](flight-memory.md)). Every run here draws at 1080p.

## Measurements at 1080p

Private bytes and DXGI non-local usage (MiB) at the marks. "GPU shared" is the share of the run's 10 s samples
(`nvidia-smi`) in which another lab game was on the GPU.

| Mode | Run | fly-start | fly-1..fly-5 | fly-end | held-60 | non-local start, held-60 | GPU shared |
|---|---|---|---|---|---|---|---|
| native-d3d12 | `dm-d12` | 12,670 | 18,611-26,198 | 26,236 | 25,823 | 2,258, 5,960 | almost always |
| native-vulkan | `dm-vk` | 12,954 | 16,612-21,744 | 22,463 | 20,860 | 765, 834 | always |
| native-d3d12, probe build | `dm-d12p` | 12,573 | 19,632-24,527 | 24,569 | 25,512 | 2,257, 5,913 | about half |

The local budget stayed 15,209 MiB (the whole card) in every row, and local usage was 3.7-5.5 GB: nothing was under budget
pressure, shared GPU or not. D3D12 still grew non-local memory by 3.7 GB, the same as at 4K (`mf-d12f`), where other games
had cut the budget to 7.2 GB. So the non-local growth is not the driver evicting under pressure, and the 4K readings'
budget cuts were a coincidence of timing. The D3D12 excess over Vulkan at held-60 (about 5 GB) matches the non-local
difference (5.1 GB): on D3D12 that memory is charged to the process's private bytes.

## Attribution

BasicRHI's own D3D12 totals (its `live memory` log line every 300 presents) stay flat: system memory 0.77-0.85 GB, device-local
4-4.8 GB. ORG's VRAM attribution puts 5.4 of the 6.2 GB non-local under "not accounted by ORG". What grows with it is the
number of D3D12 command allocators ORG's `CommandListPool` makes (`ORG command allocators: N live D3D12 allocators`):

- `dm-d12`: 64 allocators at 17:01:17, 256 at 17:01:31 (fly-start), 512 at 17:01:56, 640 at 17:03:24. Non-local went
  0.83 GB, 2.26, 4.05, 5.86 GB at the same moments; each step of 64 allocators lands within seconds of a 0.4-0.7 GB step.
  About 7-9 MB per live allocator, through the whole flight.
- `dm-d12p` (marks): 207 allocators at fly-start, 522 at fly-1, 530-595 later, peak 625.

A diagnostic build (not committed; the patches are kept outside the repo) re-made memflight's AllocProbe and logged the pool's
shards. Its findings:

- Committed private memory the hooks never see (regions the kernel maps, as WDDM does for system-memory allocations) grows
  6.8 GB to 14.5 GB over the flight. User-mode command list memory in D3D12Core (`cl_reset` from
  `CommandListPool::ResetClaimed`) is another 0.5 GB.
- With D3D12's allocators the pool shares one allocator between up to 16 lists (`kRecordingsPerShard`), because an AMD
  driver removes the device near 2048 allocators. D3D12 resets a whole allocator only, so a shard resets only when every
  other list of it is idle; otherwise each new recording adds to the allocator's memory, up to 16 between resets. A reset
  keeps the allocator's memory for reuse; only destroying it frees it.
- Nearly every shard has a list that is not idle: "shards with a busy list" was the shard count minus one at every shard
  made (up to 658). The shards hold 1,500-2,400 live lists by their own counters, while the pool holds 300-1,000
  (available plus checked out). No list was an orphan, no list was returned empty or to another pool. So most lists the
  shards count are held outside the pool, and they keep their shards from ever resetting.
- Without the stacking (`CanRecord` refusing a shard that cannot reset; run `dm-d12ns`) non-local ends at 2.87 GB instead of
  5.9 GB, but the pool needs 1,400-1,770 allocators: close to the AMD limit the sharing exists for. Memory follows the
  recordings stacked on allocators that cannot reset, not the allocator count.

So the D3D12 excess is ours: ORG's D3D12 command allocators, stacked with recordings because lists held outside the pool
pin their shards, and kept at their high-water mark. Native Vulkan resets each command buffer alone, so it has none of it.

## The end-of-flight rise

The last leg's rise is in both modes and is not D3D12's: fly-4 to fly-end added 2.9 GB in `dm-vk` (1.6 GB of it back at
held-60) and 2.9 GB in `dm-d12` (0.4 GB back). In `dm-d12p`, fly-4 to fly-5 added CommunityShaders.dll 0.5 GB (water
captures and FrameValues' palette runs lead, as in memflight's notes), the game heap 0.2 GB and 1.2 GB of regions the hooks
do not see (a group of 15 MB regions, 140 to 168 of them), while non-local stayed flat.

## Decisions taken without the user

- No code change this round. The two levers the probe gives trade memory for allocator count against the AMD limit
  (`dm-d12ns`), and the cause behind them, lists held outside the pool, needs its holders found first. A fix that destroys
  idle allocators or caps stacking by count would treat the symptom.
- Nothing on our side responds to the DXGI budget for this: the growth is the same with the budget at the whole card.
  `VRAMBudget` keeps reacting to device-local pressure only.
- A failed load (`never-loaded`) and a 15.8 s present hang, in two runs with a diagnostic that counted orphans as idle,
  were taken as lab noise: the change was inert (no orphans were ever seen), and the hang came with every CPU taken by
  another lead's build. Both runs were deleted.

## The list holders (lead `listhold`)

Lead `listhold`, 2026-12-10, branch `fix/d3d12-list-holders` (feat/render-camera efed0c7117), worktree
`org-port-worktrees/wt-b`, stage `listhold`, ORG branch `fix/d3d12-list-holders`. A diagnostic build (not committed:
`ListDiag`) kept a registry of every list outside a pool's idle set, tagged with the call site that acquired it, and
reported each pool's shards and holders at each test mark.

Holders in the main graphics pool at held-60 (`lh-d12-diag2`, before the fix), 1,225 lists out of 1,911, none unexplained:

| Holder | Lists | Held | Begun |
|---|---|---|---|
| Kept recordings (`RecordPersistentSegment`'s acquisition for a keepable run) | 660 | 372 of them 60 s or more | once |
| Cached ticket handoffs (`SubmitPersistentTicket`'s `HandoffCache`) | 248 | 60 s or more | once |
| Inline late batches (`RecordInline`) | 317 | 60 s or more | again at every submission |

The compute pool held 80 more (64 kept recordings, 16 handoffs). No retire lane, capture, async queue or orphan held any.
The pool's own count missed most of them: a list `Begin` gave to an empty pair (inline batches, upload lists) was never
counted as checked out, and its return decremented a count clamped at zero.

Two things kept nearly every shard from resetting. The reset rule counted any list outside the idle set as busy, so the
lists one acquisition took from a shard blocked the first `Begin`'s reset, though none had a recording yet. And kept lists,
alive for minutes, sat in the shards that per-frame lists share: every busy shard's oldest holder was a handoff (231), a
kept recording (150) or an inline batch (70).

### Fix (ORG `f58b971`, `257ecf7`)

- A list is live from its `Begin` until it is idle again or freed. `Begin` resets the allocator when no other list of the
  shard is live.
- Pairs carry a lifetime (`CommandListLifetime`): keepable recordings and cached handoffs are `Kept`, and D3D12 records each
  lifetime in its own shards.
- A shard takes a new list only while every recording since its reset is live; a live list begun again moves to another
  shard. So a dead recording is never stacked under a list that stays.
- Kept lists carry a group, keyed on the epoch (one for its kept recordings, one for its cached handoffs); a kept shard
  records one group between resets. An epoch's old revision drains from its shards while the new one records into fresh
  ones.
- A list `Begin` gives to an empty pair counts as checked out until it comes back.

Vulkan resets lists one by one and takes none of the D3D12 rules; only the checked-out count changes there.

### Measurements at 1080p

`flight-mem`, native D3D12, before (`lh-d12-diag2`) and after (`lh-d12-final`), both with the diagnostic. MiB, and live
D3D12 command allocators:

| Mark | Non-local before | after | Private before | after | Allocators before | after |
|---|---|---|---|---|---|---|
| fly-start | 2,267 | 1,536 | 12,979 | 11,694 | 205 | 264 |
| fly-1 | 4,393 | 2,318 | 18,153 | 16,960 | 498 | 391 |
| fly-2 | 4,475 | 2,312 | 17,516 | 16,345 | 469 | 293 |
| fly-3 | 4,693 | 2,351 | 18,002 | 17,922 | 478 | 310 |
| fly-4 | 5,959 | 3,210 | 20,861 | 20,016 | 601 | 382 |
| fly-5 | 5,838 | 3,294 | 25,695 | 23,078 | 454 | 372 |
| fly-end | 5,861 | 3,327 | 25,678 | 23,081 | 451 | 372 |
| held-60 | 5,933 | 3,345 | 20,291 | 23,455 | 496 | 374 |
| session peak | | | | | 640 | 419 |

Non-local memory falls by 2.1-2.7 GB at every mark of the flight. Private bytes fall with it until fly-end. The held-60
private reading is the shared end-of-flight rise (above): the before run gave back 5.4 GB in its last minute, d12mem's
`dm-d12` 0.4 GB (25,823 MiB at held-60). The allocator peak is 419, against 640 before and the AMD limit near 2048.

Steps on `flight-mem-short` (below), end of flight / held-20: shards per lifetime and the live rule, plus refusing
stacks on dead recordings (`lh-s-v2`): non-local 4,126 / 4,136, peak 411. One group per acquisition (`lh-s-v3`): 2,235 /
2,244, but a peak of 1,240, because groups of one or two lists split across shards. One group per epoch (`lh-s-v4`, the
fix): 2,209 / 2,253, peak 348.

Native Vulkan `flight-mem`, before (`lh-vk-before`) and after (`lh-vk-fix`, the first commit; the second changes only the
D3D12 rules): non-local 762-940 vs 808-872 MiB; private at fly-1..fly-end 18,830 / 19,450 / 19,323 / 20,300 / 22,720 /
22,740 vs 17,455 / 19,014 / 19,271 / 19,805 / 22,550 / 22,555, held-60 21,669 vs 22,954 (the end-of-flight rise). No
regression. `quick` passes in native D3D12 and native Vulkan (`lh-q-d12`, `lh-q-vk`), the shots unchanged.

`flight-mem-short` (user request through the director: shorter runs): `flight-mem`'s seed-1 route cut to its first 3 legs
at twice the speed, marks at the start, 30 s in, the end and after 20 s still; about 2 minutes in the world. The allocator
growth shows in its first 30 s, as in `flight-mem`.

### Decisions taken without the user (listhold)

- Diagnostics stay uncommitted (patches kept outside the repo, as d12mem's). The diagnostic build served as the before
  and the long after run, so both carry the same bookkeeping.
- Inline late batches stay `Frame`: they are begun again every submission, so the move-on-begin rule keeps their shards
  draining.
- No allocator retirement after a spike: after the fix the allocator count follows the live groups (374 at held-60 against
  a peak of 419), so a spike's high-water does not stay.
- ORG has no `.clang-format` (the superproject's would restyle it): the changed lines follow the files' style by hand.

## What is left

- D3D12 still ends `flight-mem` about 2.5 GB of non-local memory above Vulkan (3.3 GB against 0.8 GB). At held-60 the main
  pool holds 1,985 recordings, 770 of them dead: frame shards where inline batches stack their own re-recordings, and kept
  groups split across shards when claims contend, so a group's survivors pin its dead recordings. Retiring idle
  allocators after a spike is not done either: an idle shard keeps its memory. The remainder of the start-of-run difference (1.5 GB against 0.8 GB
  at fly-start) has not been attributed.
- The shared end-of-flight rise: the 15 MB region group the hooks do not see, and the CS tickets memflight left open.
