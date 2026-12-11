# vram-trim: empty allocator blocks, defragmentation, and the XeSS default

Lead `vramtrim`, 2026-12-10, branch `fix/vram-trim` (feat/render-camera 75ecaedf33), worktree `org-port-worktrees/wt-b`,
stage `vramtrim`. Submodule branches `feat/trim-empty-blocks` in BasicRHI and OpenRenderGraph. Background:
`plans/test4-issues.md` (lowfps_after_unfocused_for_a_while), `plans/failloud.md` (decision 422, the defrag Pin),
`plans/memory-survey.md` (516), `plans/vram-budget-cells.md` (509).

## What test4's "1.2 GB empty" was

Fragmentation, not empty blocks. The capture's `end/live-memory.csv` lists every BasicRHI `vkAllocateMemory`, and
`live-memory.csv.resources.csv` every resource with its memory and offset. Grouped by memory (the union of resource ranges,
so aliased frame-arena members count once):

| Segment | Blocks | MB in blocks | Used | Free | Empty blocks |
|---|---|---|---|---|---|
| device-local | 63 | 3,657 | 2,490 | 1,167 | 0 |
| system | 9 | 352 | 224 | 127 | 0 |
| ReBAR | 4 | 120 | 85 | 34 | 0 |

The 1,167 MB matches `vram.json`'s "Allocator slack" (1,165 MB). Every block holds something: 10 blocks are under 25% used,
25 under half. In the 10 sparsest blocks, 52 of their 58 used MB are the engine's own textures (`TEXTURES\...`,
`Engine::Texture`), the rest engine geometry and DCLF buffers. The dedicated allocations (1.47 GB of textures) are not blocks.
So releasing empty blocks frees nothing there; only moving allocations (defragmentation) could.

The lab shows how it arises (`vram-defrag` config: flight-mem-quick's flight, then `coc WhiterunDragonsreach`, then
Riverwood; block census at each step, defrag off):

| Run | after load | after flight | in Dragonsreach | back in Riverwood |
|---|---|---|---|---|
| native-vulkan (`vt-df-off-nvk`) | 35 blocks, 10% free | 44, 14% | 46 blocks, **1,110 MB free (43%)**, 0 empty | 44, 26%, 1 empty |
| native-d3d12 (`vt-df-off-d12`) | 29, 14% | 41, 16% | 42 blocks, **1,258 MB free (55%)**, 0 empty | 40, 36%, 0 empty |

Entering an interior frees the exterior's textures and geometry; the blocks stay, each pinned open by a few survivors.
That is test4's state (interior Dragonsreach after Whiterun) at 1080p on a 16 GB card.

## Empty-block trim (done)

`BlockVector::Free` keeps one empty block per pool and frees an emptied block only if the budget is exceeded at that
moment. Now:

- BasicRHI: `Allocator::GetBlockCensus` (blocks, used, empty, largest free range per segment group),
  `ReleaseEmptyBlocks(group)` (every empty block of the group's default and custom pools, the hysteresis block included,
  down to each pool's minimum), `RefreshBudget` (the allocator otherwise reuses its budget fetch until 30 allocator
  operations pass, so with no allocations it never sees a budget that fell).
- ORG: `org::memory::RefreshBudget`, `BlockCensus`, `ReleaseEmptyBlocks` (refuses while a defrag campaign holds the
  allocator's defragmentation context, whose passes keep block indices), `SetBudgetLimit` (tests).
- CS: `Vram::BlockTrim::AtFrameEnd` (render owner, after the seal and the defragmenter): once a second, and at once when the
  window regains focus (`WM_ACTIVATEAPP`/`WM_ACTIVATE`/`WM_SETFOCUS`), it refreshes the budget; at 90% of a group's budget or
  more it releases that group's empty blocks and logs what it freed and how long it took. All graph modes (guest's ORG
  allocator too). Test step `vram-budget-limit <MiB>`; `vram-json` also logs the census. Config `vram-trim`.

Vulkan and D3D12 share the allocator code (BlockVector over `VkDeviceMemory` or `ID3D12Heap`), so one path covers both.
DXVK (guest's D3D11 resources) has its own allocator, which already does both things: it frees empty chunks beyond one per
pool (none under its pressure flag, which VRAM Budget sets through `SetDxvkDefragPressure`), and defragments live chunks
continuously, harder over the pressure threshold.

Result (`vt-trim-nvk`, `vt-trim-d12`): at every census in every run, 0 empty blocks (one run showed 1 x 64 MB). With the
budget capped at 3000 MiB under a 4.6 GB use, the trim found nothing to free, so no hitch could come from it. It is cheap
and correct, but it is not what test4 needed.

## Defragmentation: why it was off, what changed, what it does

History: `CS_ORG_DEFRAG` (da137ff6a6, 2026-11-22) was off by default because it freed nothing in measurement
(org-placement-relocation-log entries 19 and 33-38, in git before 8fb9b1dc59). Entry 34 pinned native-owned engine textures
because a move left the new image in CopyDest while the native record's users take it as resting in Common (decision 422's
"Pin cause", left open).

Changes:

1. ORG `SubmitCopies`: a barrier-only submission after the copy takes every new backing to Common and records it. The cause
   of the Pin is gone; engine textures (`EngineTextures` -> `WrapGraphTexture`) are no longer pinned.
2. ORG: texture copies pass depth 0, so a 3D texture's every slice moves (the default depth 1 copied one slice).
3. BasicRHI D3D12: a whole-subresource `CopyTextureRegion` passes no box. The mip-sized box is not block-aligned for BC mips
   under 4x4; with engine textures movable, every relocation batch failed ("ExternalClient command list close failed",
   debug layer id 873).
4. CS: engine targets (`GraphResources` native-owned) are pinned again, now with the real reason: on native Vulkan a moved
   `Engine::kMOTION_VECTOR` was begun as a colour attachment in GENERAL by a kept recording that expected
   COLOR_ATTACHMENT_OPTIMAL (VUID 09592, gone once targets are pinned).
5. CS: `moveBuffers = false`. With buffers moving, native Vulkan stopped on an uncovered DCLF epoch ("addresses current
   false", `vt-df-on-nvk`): the scene set's address follow (entry 38, never exercised before) is broken.

With 1-5, validation is clean of new messages in both APIs (`vt-df3-on-nvkv`, `vt-df4-on-d12v`; the remaining Vulkan
VUID 09600 is on the pinned `Engine::Cubemap::kREFLECTIONS`, not a moved image). But the campaigns free no block:

| Run | Campaign at Dragonsreach | Blocks | Left in place |
|---|---|---|---|
| native-vulkan | 201 moves, 62 MB, 47 ms | 48 -> 48 | 2,238 pinned in pass 1 |
| native-d3d12 | 522 moves, 291 MB, 54 ms | 160 -> 160 | 2,371 pinned in pass 1 |

Census afterwards: 50 blocks 35% free (Vulkan), 46 blocks 38% free (D3D12), the same as off. **The switch stays off by
default.** It runs only at loading screens, where its 50-180 ms are hidden.

## Design pass: what defragmentation needs to pay (user decision)

The free space sits in blocks that each also hold something that cannot move. Pinned today: engine geometry (native
`WrapBuffer` hands the native buffer to a D3D11 handle, no follow path), DCLF's pinned and per-frame buffers, engine targets,
mapped memory. Options, smallest first:

1. **Separate pinned from movable memory** (an ORG memory group, as `MemoryGroup::PerFrame` does for DCLF's per-frame pools):
   engine geometry, engine targets and other pinned allocations get blocks of their own. Movable engine textures then share
   blocks only with movable allocations, and a compaction can empty blocks. Possibly enough on its own; needs a measurement of
   how the pinned blocks themselves fragment (geometry comes and goes with cells too).
2. **Follow paths for what is pinned now:** native buffer records that follow a move (as `FollowGraphTextures` does for
   textures), DCLF's scene set taking new addresses before its frames draw (the fatal above), kept graph recordings
   re-recorded or re-entered from the ledger when a target they name moved.
3. **Compaction outside loading screens:** test4's growth happened in play. Engine textures are read-only after their upload;
   sealed (`Relocation::Seal`, ReadOnly) they may move while the GPU runs, so the defragmenter would open passes in non-idle
   commits for ReadOnly allocations only, a few MB a frame, started by fragmentation (free in used blocks over a share) or by
   budget pressure (the trim's 90% rule). No idle wait, so no hitch.
4. **Campaign accounting:** old ranges stay retained until recordings drop them (62-192 per campaign), so a campaign judges
   "freed no block" before its source blocks can empty; the trim's later release would then pick those blocks up.

## Upscaler default (done)

`Upscaling::ApplyHardwareDefaults` chose XeSS whenever Streamline loaded it, which it does on any vendor. It now asks for
`IsXeSSHardwareAccelerated()` (XeSS and an Intel adapter; the vendor is read before the call in native and guest).

## Decisions taken without the user

- Trim threshold 90% of the allocator's budget, checked once a second. Below it the reserve block per pool stays (it saves a
  block allocation when use rises again).
- Engine targets stay pinned and buffers stay unmoved rather than fixing kept-recording re-entry and the DCLF address follow
  here: both are larger designs (above), and the defragmenter frees nothing yet anyway.
- The D3D12 copy fix and the 3D depth fix are kept: they are real bugs any relocation of those textures hits.

## Evidence

Runs (stage `vramtrim`, 1080p, `CS_TEST_BACKGROUND=1`): `vt-trim-nvk`, `vt-trim-d12` (trim and census, budget cap);
`vt-df-off-nvk`, `vt-df-off-d12` (fragmentation, defrag off); `vt-df-on-nvk` (buffers moving: DCLF fatal);
`vt-df3-on-nvkv`, `vt-df4-on-d12v` (defrag on, validation on, final code). `quick` passed in native-vulkan, native-d3d12 and
guest (`vt-quick-*`), the Whiterun scene as usual. Process memory: defrag changes nothing measurable (no block freed); the
trim freed nothing in these runs, so private bytes and working set are unchanged by this branch.

## What is left

- The defrag design above (user decision).
- An 8 GB run that refocuses after another process filled VRAM, as test4-issues.md asked; on this card the trim's census
  shows there would be nothing for it to free.
