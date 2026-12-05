# resizevram: video memory that each window resize left behind

Lead resizevram, branch `fix/resize-vram` from org_integration `3270c7b0d`, worktree `org-port-worktrees/wt-b`, build `build\Opt`
(/O2). ORG branch `fix/resize-vram` (commit `cee3ca5`, on the pinned `fedcd50`). RX 6600, native Vulkan. Stage `resizevram`.

The item (crash6600.md "Left"): BasicRHI's heaps grew 2049 -> 2369 MiB over the first resize round, then about 30 MiB a round, and
the process's video memory (OS counter) 4.5 -> 5.2 GB over a few rounds.

## Method

- New config `resize-vram`: seven rounds of 1920x1080 -> 1280x720 -> 1920x1080, 300 frames at each size, so the 300-present
  BasicRHI live memory reports and `BASICRHI_MEMORY_DUMP` files fall twice per round at the same phase. `resize-vram-upscalers`:
  six rounds of FSR, XeSS and TAA each followed by a resize (as crash6600-resize, twice as long).
- Dumps grouped by kind per dump (streamed textures, engine geometry, engine targets, DCLF, features, native textures) and diffed
  by name between dumps at the same phase.
- The OS counter (`\GPU Process Memory(pid_*)\Dedicated Usage`) sampled twice a second, and once the driver's own view
  (VK_EXT_memory_budget heap usage, through `CS_VK_DRIVER_TRACE`, which was installed for the native device in a diagnostic build).

## What grew

Baseline `rv-base1` (heaps in MiB at the large-size dumps): 2369, 2369, 2497, 2497, 2497, 2497, 2561 over seven rounds. By kind:

- Streamed textures 592 -> 820 MiB over the first 40 s: texture streaming filling in after the load, not the resize. The first
  round's "+500 MiB" was mostly this plus the old and new versions alive across the switch.
- Engine targets and features alternate with the size and do not grow.
- Unnamed native textures (`cs.native.texture.N`) +15.7 MiB every round, never freed: 5 -> 115 MiB. One 1920x1080 or 1280x720
  R32_FLOAT texture with 11 mips per resize.
- The rest is 64 MiB block rounding in the allocator (D3D12MA keeps one empty block per block vector).

## Cause

The native textures had no names because the native handles kept SetPrivateData names on the handle only. With names passed on
(below) the dump named them: `Engine::kSAO_CAMERAZ`, the engine's own mip-generating target, which
`Targets::Resize` makes again at each native resize.

Holder search (diagnostic builds, not committed):

- The D3D11 handle and the native record go one resize later (the replaced import keeps the old texture until its slot's next
  version), and the ORG PixelBuffer then has no references. So no D3D11 or graph holder.
- Kept late-batch lists (decision 438) were ruled out: with keeps forced off (`rv-nokeep`) all 14 old textures stayed.
- The backing's allocation lease: after the PixelBuffer went, exactly one lease holder stayed, for every old texture, for good.
- That holder is ORG's `ExternalClient` publication cache: up to 32 publications built from a submission's accesses, whose
  bindings (`CaptureSlotBinding` -> `PublicationBindingBundle`) hold the backings' allocations. The native texture's first
  layout write goes through the external client and adds an entry. Entries were evicted only when a newer one needed room, and
  native mode makes few external submissions once a scene settles, so every old kSAO_CAMERAZ stayed (up to 32 entries' worth).

## Fix

- ORG `cee3ca5` `fix(external): drop stale cached publications`: each entry keeps weak references to its resources and the
  backing key (RotationKeyOfResource) it was built from. Each Record drops entries whose resource expired; a miss also drops entries
  whose resource has another backing. Such an entry could never match again.
- CS `24a367133` `chore(native): native textures take debug names`: a native texture handle's first debug name goes to its ORG
  texture too ("<name> (cs.native.texture.N)"), through a new native service (`NativeServices::nameResource`). Only texture handles
  pass it on (views share the texture's owner). Memory dumps and captures now say what made a native texture.
- CS `75fdf4302`: the ORG pointer, and the config `resize-vram` (`resize-vram-upscalers` in the notes commit).

## Evidence

Runs in `C:\Modding\CS-AB\runs` (others deleted):

- Before, `1205-062310-...-rv-base1`: heaps 2369 -> 2561 MiB at the large dumps; kSAO_CAMERAZ copies 1 -> 14 (5 -> 115 MiB).
- After, `1205-072309-...-rv-fix1`: heaps 2394 (small) / 2433 (large) MiB from round 2 to round 7, flat; native textures 18.3 MiB
  in every dump (the current kSAO_CAMERAZ and the one the import keeps until the next version). A second run held 2394-2497
  (block jitter, not monotonic).
- After, with upscalers, `1205-073503-...-rv-ups1` (six rounds): device-local heaps 2345-2537 MiB, oscillating with no trend
  after round 3; between same-phase dumps only the streamed textures and the kSAO_CAMERAZ copy changed.
- Shots: start/end and crash6600-resize's small/large shots normal; all runs passed.

## Left

- **The OS counter still rises about 100-170 MB a round** (`rv-trace`: 4858 -> 5548 MB at the large phase over six rounds) while
  the app's allocations (BasicRHI reports) and the driver's own usage (VK_EXT_memory_budget, `rv-trace`: 4695 -> 4781 MB, flat
  within 90 MB) do not. So it is between the AMD user-mode driver and the kernel, not memory CS or ORG holds. Command memory is
  part of it: `BASICRHI_RELEASE_COMMAND_MEMORY=1` cut the rise to about 85 MB a round (`rv-relcmd`, deleted) but did not stop it.
  Command pools (12-13), command buffers (~2100) and pipelines (10260) stay constant. Next: a Radeon Memory Visualizer trace across
  a few resizes, to see which kernel allocations the driver keeps after it frees them (driver caches of freed heaps, deferred
  destruction). It may plateau; seven rounds did not show it.
- Seven replaced engine-target versions (kMAIN, kBOOK_TEXT_0-3, the two depths, 25.7 MB) are held one resize behind ("still held
  600 frames after an adoption", 1 reference). Constant, not growing.
- Native D3D12 was not run: it loses the device after resizes (crash6600), and a device loss can block launches for every lead
  until a reboot. The fix is in ORG's backend-neutral ExternalClient, so it applies to D3D12 too.

## Decisions (lead)

- Cleanup of stale entries rather than a time window: an entry whose resource is gone or re-backed can never match again.
- Kept `resize-vram` and `resize-vram-upscalers` as configs for later VRAM work.
