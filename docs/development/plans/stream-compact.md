# Stream compact: freeing the texture pool's sparse blocks in play

Stage `streamcompact`. Replaced (decision 539): the streamer's rebuild compaction, its `compact` upload flag and the
`CS_ORG_TEXTURE_COMPACT` switch are gone. The relocation mover compacts the pool instead, by moving windows
([window-relocation.md](window-relocation.md)); it keeps BasicRHI's `PlanSpillDrain` and placement rule from here. The rest
of this page records the rebuild design and its numbers.

## The pool

Streamed texture windows (`src/TextureStreaming/ORGWindows.cpp`) are `org::memory::CreateAllocatedResource` allocations with
`AllocationFlagSpillable`, so they land in the allocator's spill pool (census vector 4, 64 MB blocks, low residency priority).
Each is wrapped for D3D11, imported as an `ExternalTextureResource` and registered in `ImageRegistry`. The streamer replaces a
texture's window on every top change; DCLF re-imports through `GpuTextures::NoteViewChanged` and caches the window's raw
bindless index, holding the old window until its entry goes. Native and guest share this path, so the guest pool is ORG's too.

The pool goes sparse at a cell change: the windows that survive, or that were placed during the load, sit scattered over
blocks filled for the previous place. The allocator already places into the fullest block first and keeps one spare block.

## Choice: placement plus owner rebuild, not relocation

- (a) Relocation through the mover: windows are imports with no relocation record, and DCLF caches their raw indices
  (finding 6), so a move would rotate the slot under DCLF. It would need windows turned into graph-owned buffers first, and
  every batch would add relocation pickup on the render thread.
- (b) Chosen. BasicRHI marks the spill pool's sparsest blocks as draining (`Allocator::PlanSpillDrain`): blocks at most half
  full, emptiest first, while the rest of the pool can take their contents with 25% to spare, keeping at least one block.
  Ordinary allocations try non-draining blocks first and fall back to draining ones before making a block, so draining costs
  no memory. A draining block is freed as soon as it is empty. The streamer (`Compact` in `Streamer.cpp`) rebuilds each
  shown window that sits in a draining block at its resident top, with `AllocationFlagCompaction` (never a new block, never
  system memory; a refusal is counted and the old window stays), through the ordinary build and install path, 16 MB and 32
  builds in flight at a time. No GPU copy, no relocation submission, no new locks.

## Measurements (1080p)

Census figures are the spill pool (vector 4): blocks, block MB, used MB.

| Run | Point | Off | On |
| --- | --- | --- | --- |
| Vulkan vram-defrag | Dragonsreach door load | 11 blk 624 / 149 MB | 12 blk 688 / 175 MB; 10 s later 6 blk 336 / 218 MB |
| Vulkan vram-defrag | Riverwood | 10 blk 560 / 334 MB | 7 blk 400 / 343 MB |
| D3D12 sc-defrag | Dragonsreach door load | 14 blk 760 / 192 MB; 20 s later 14 blk 760 / 179 MB | 14 blk 760 / 685 MB at the load; 25 s later 8 blk 456 / 190 MB |
| D3D12 sc-defrag | Riverwood | 13 blk 696 / 445 MB | 9 blk 520 / 472 MB |

- Vulkan Dragonsreach: 9 blocks (544 MB) freed in about 10 s; 899 windows (48 MB) rebuilt, 17 refused.
- D3D12 Dragonsreach: 9 blocks (496 MB) freed in about 15 s; 1054 windows (45 MB) rebuilt; 11 blocks (624 MB) by Riverwood.
- Guest vram-defrag: 5 blocks freed at Dragonsreach, 17 blocks (1008 MB) by Riverwood; 1351 windows (173 MB) rebuilt.
- Cellfly segment 1 (60 s from 60 s of flight), on and off run side by side so both share the same contention:
  - Vulkan: 7 blocks (400 MB) freed; flight p99 mean 23.5 ms on, 23.6 ms off (58 fps both).
  - D3D12: 8 blocks (480 MB) freed; flight p99 mean 23.5 ms on, 24.2 ms off (67 and 66 fps).
  - The absolute p99 is high because two games share the machine; the comparison is the pair.
- Render-thread cost: compaction makes no relocation commits, so the relocation pickup is unchanged. It adds window
  installs, whose longest frame was 156-481 us at the door loads and 924-1219 us in the flights. The off runs don't log
  that figure, so the share compaction adds to it is not measured; the paired p99 shows no difference.
- Zero overlap misses, poison hits, validation errors, sync hazards or device losses in every on run. `reloc-sync` with
  compaction on: 50 moves, 0 overlap misses, 0 unfilled poison; its VUIDs match the base run's plus
  `vkUpdateIndirectExecutionSetPipelineEXT-initialPipeline-11147`, which other leads' runs without this change also log.

## Limits

- A draining block can stay holding live windows that no texture shows (the log's "shown and movable 0"): D3D12, 5 windows
  (7 MB) over 4 blocks for about 20 s; guest, 84 windows (27 MB) over 12 blocks until the next load; Vulkan flight, 1 window
  (1 MB) for the rest of the run. The streamer cannot rebuild them: the
  likeliest holders are DCLF import entries of windows the streamer already replaced, which live until the materials that
  name them re-resolve. The block costs nothing while it waits (allocations fall back into it) and is freed when they go.
- The census and flight numbers are from single runs; the pool's shape depends on load order.
