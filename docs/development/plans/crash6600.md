# crash6600: GPU crashes on the RX 6600 (2026-12-05)

Lead `crash6600`, branch `fix/rx6600-crashes` in `org-port-worktrees/wt-a`, base org_integration 687520e28 (decision 437). The
item: crashes on the RX 6600 (driver 32.0.21045.16010) in native D3D12 and native Vulkan, starting from a crash the user tied to
the sun glare; then the D3D12 kept-list hang (decision 413, `d3d12hang.md`). Main added two reproducers from lead sweep6600 during
the round: a native D3D12 device removal after a window resize, and a guest device fault at the first world frame.

## The sun glare on Vulkan: not reproduced

| Run | Config | Result |
| --- | --- | --- |
| c66-vkglare2 | native-vulkan+sun-glare | passed; glare drawn, eave and first-person shots as expected |
| c66-vksweep1 | native-vulkan+crash6600-glare, 60 s camera sweep (Physical Sky off) | passed |
| c66-vksweep2 | the same with Physical Sky on | passed |
| c66-vkcl2 | native-vulkan+clouds-layers | passed |

RGD crash capture was armed around all of them and caught nothing. `crash6600-glare` (new) is the sun-glare scene held for
`sweep.ps1`'s camera sweep. As the user allowed, the work moved to D3D12.

## Native D3D12

- `native-d3d12+clouds-layers` with the default (kept lists off): c66-dxcl-off1 passed.
- The kept-list hang series (keeps on, `org.kept_list_check`, the submit log) was held by main so a TDR would not take the card
  from the other leads; none was run.
</content>
</invoke>

## Native D3D12 device removals at state changes (default build, kept lists off)

Main's reproducers from sweep6600: 0x887A0007 (DXGI_ERROR_DEVICE_RESET) after a window resize, after a coc with FSR-FG on, and after
Journal Menu=hide. Plain `native-d3d12+window-resize` reproduces it in every run here, about 70 frames after the resize (lost
129-174 frames after world-ready); `crash6600-resize` (new: FSR, XeSS and TAA rounds, each followed by a resize) at its first or
second resize.

What every removal has in common:

- It comes 0.1-0.7 s after a frame revision attaches many staged epoch graphs at once. The Journal case adopts no new versions,
  so new versions are not needed; staged builds attaching are.
- DRED reports no page fault and no breadcrumb node. The debug layer's text for the reason: a TDR on another device context, ours
  not executing. No System-log TDR event (4101); the first error is a call failing after the removal.
- The new D3D12 crash markers (below) showed no list of ours in flight at the removal (c66-dxrs-mk1). Either the hang is outside
  our lists, or the marker writes were lost in the reset; not settled.
- Device creation keeps working afterwards (unlike Vulkan TDRs).

Ruled out, each by an A/B on the RX 6600:

| Suspect | Run | Result |
| --- | --- | --- |
| VRAM pressure | c66-dxrsu-mem1 | DXGI local 4.3 of 7.4 GB, non-local 2.4 of 100 GB just before |
| Upscalers (FSR, XeSS) | c66-dxrs-taa1 | window-resize with TAA only still dies |
| Barrier sync scope | c66-dxrsu-fb1 | `BASICRHI_DX12_FULL_BARRIERS=1` still dies |
| The uploader's copy queue (RT zero-fills on SDMA) | c66x-dxrsu-gq1 | uploader on a graphics queue still dies |
| Premature frees through DeletionManager | c66x-dxrs-del1 | every retire held 2 s longer still dies |
| A new build sharing the old build's arena bytes (I2) | c66x-dxrs-lane1 | lane 0 (disjoint bytes) still dies |
| DCLF reading graph exports through D3D11-view imports | c66-dxrs-fix1 | reading null instead still dies |

The bisect (window-resize, `features.X=false`):

- Off and passing: 24 GPU features (c66-bis-a), then 12, 6, 3 (b, c, d), then Physical Sky alone (g), and the volumetric clouds
  alone (h, `crash6600-resize-noclouds`). SSGI or SSS alone off still die (e, f).
- Inside the clouds (variant stage crash6600x, cloud pass groups left out by a file the variant read; never committed): the
  ambient transport alone still dies (cb7); without it every combination passed (cb3 histories, cb5 lightning+boundary, cb6
  bounds). Inside the transport: reset, boundary and density pass (cb8), adding the sweep passes (cb9), adding the projection and
  its source copies dies (cb10); the projection without its copies passes (cb11); ungated copies pass in that reduced set (cb12).
- But the full graph with ungated copies still dies (c66x-ug1, ug2, ug3). So the transport's projection and copies are a
  sufficient trigger in a reduced graph, not the cause: the defect needs some amount or shape of work after the switch-in that
  these passes supply. Where the GPU stops is still unknown.

## Diagnostics added (committed)

- BasicRHI Vulkan: crash marker names are kept per list slot since its reset, and the loss dump lists an in-flight list's markers
  around the one it began. guest3's in-flight list was a kept list whose names the 8192-entry global history had lost.
- BasicRHI D3D12: crash markers in hang mode (`DXVK_DEBUG=hang`): each list writes the marker the GPU began and the last it
  finished into its slot of a system-memory buffer with WriteBufferImmediate, at its begin, its end and every debug label; the
  removal report lists lists in flight with their markers. Unproven on a hang so far (see above).
- BasicRHI D3D12: `BasicRHI D3D12: live memory` every 300 presents (sites, kinds, DXGI local and non-local usage and budgets).

## Fix made (committed)

- The Vulkan pipeline binary file kept unused entries only under 256 MB. Guest mode's binaries are about 300 MB on the RX 6600 and
  native Vulkan's about 200 MB, so each mode switch pruned the other mode's entries and the next run rebuilt every DCLF pipeline
  (733 s in guest, 390 s native): why sweep6600's guest runs timed out. Now 1 GiB.

## Other findings, not fixed

- GPU-based validation: FSR3's accumulate pass writes `Upscaling::UpscaledTexture` as a UAV while it is in the COMMON layout (the
  evaluate pass hands Streamline its images in COMMON); a DCLF texture import read by a pixel shader in COPY_DEST (main menu).
- Debug layer: RT textures zeroed on the copy queue stay uninitialized (id 1422: a DISCARD barrier on a copy list does not
  initialize a render target); 'BasicRHI packed buffers' and 'CS described buffer' written on graphics and compute at once (1047).
- Resize VRAM growth (main's item 3, not started): native Vulkan's BasicRHI heaps grow 2049 -> 2369 MiB over the first resize
  round and about 30 MiB per round after (c66-vkrsu1); replaced versions themselves drain within 8 frames.
- The D3D12 kept-list hang series (keeps on) was held by main for the other leads' GPU runs and then superseded by the
  default-build removal; none was run. The guest sampler-heap fault went to lead guestfault.

## Next

1. Find where the GPU stops after a staged switch-in on D3D12/AMD: check the crash markers on a deliberate hang (a looping
   shader) to learn whether they survive a reset; if they do, the hang is outside our lists (DXGI, Streamline, driver) and a
   window-resize run with Streamline unloaded is the next A/B.
2. Bisect by epoch instead of by feature: the removal needs many epochs attaching together; attach staged builds one epoch per
   frame (a variant) to see which epoch's first frame kills it.

## Runs kept

`1205-*-crash6600-native-vulkan-crash6600-glare-c66-vksweep1` (Vulkan glare sweep, clean), `*-c66-dxrs-taa1` (TAA-only removal),
`*-c66-dxrsu-val1` (debug layer), `*-c66-dxrsu-gbv1` and `-gbv2` (GPU-based validation), `*-c66-dxrs-mk1` (crash markers),
`*-c66-bis-g` (Physical Sky off, passing), `*-c66x-cb10` and `-cb11` (projection with and without copies). Stage `crash6600`
(final build); stage `crash6600x` (variants) deleted.
