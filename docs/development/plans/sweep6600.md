# RX 6600 mode sweep (lead sweep6600, 2026-12-05)

Goal (user): check each graphics mode on the RX 6600 (driver 32.0.21045.16010, 8 GB, 1080p 60 Hz display, plus the Radeon
iGPU). Base 687520e28 (decision 437), Opt build, stage `sweep6600`, worktree wt-c. Hang markers on in every run
(`[dxvk] debug = "hang"`, DRED on D3D12). Every run was exclusive and in the background.

## What was run

- `tools/cs-test/configs/sweep6600.toml`: one run per mode. The pinned save scene (god mode, AI off, 13:00, clear weather).
  Then a timed window of 900 frames with TAA, uncapped (`game.uncapped`, a timing run). Then each upscale method in turn
  (DLSS, FSR, XeSS, TAA), a walk, the journal, the CS menu, a window resize to 1280x720 and back, Physical Sky's volumetric
  clouds in Whiterun looking up at the sun, Riverwood's river and Dragonsreach (the interior). There is a shot after each step.
- `sweep6600-noresize.toml`: the same run without the resize, for native D3D12 (main: skip the resize on D3D12).
- `fg` (FSR-FG: on, CS menu, pause menu, coc with FG on), composed with each mode: `native-fg`, `native-d3d12-fg`, `d3d11+fg`.
- `<mode>+boot` once per mode to warm the stage.
- System D3D11 (`Mode::Kind::SystemD3D11`, `CS_NATIVE_D3D11=1` through `--set env.CS_NATIVE_D3D11=1`, with `d3d11`): the
  sweep config. This hidden mode still exists in `RenderGraph/Mode.h`. It runs without DXVK, without the graph and without
  upscaling.

## Results

Frame times are the rendered rate in the TAA window: Opt build, one sample per mode, 1920x1080, hang markers on.

| Mode | Boot | Precompile (cold) | Save scene / walk / menus | Upscalers (DLSS, FSR, XeSS, TAA) | Resize | Sky + clouds | River | Interior | FSR-FG | Frame time |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| d3d11 (reference, DXVK, no graph) | pass | none | pass | pass; DLSS falls back to FSR | pass | pass | pass | pass | pass: 44 fps rendered, about 75 presents/s | 47 ms (21 fps) |
| native Vulkan | pass | 277 s, then 166 s after guest evicted its binaries | pass, matches d3d11 by eye | pass; DLSS falls back to FSR | pass | pass, matches d3d11 | pass | pass | pass: 39 fps rendered, 78 presents/s, CS menu, pause and coc all fine | 45-50 ms (20-22 fps) |
| native D3D12 | pass | 83 s (1156 keys) | pass | pass; DLSS falls back to FSR | **device lost** | not reached | not reached | not reached | FG on, CS menu and pause pass; **device lost** at the coc | 30 ms (32-34 fps) |
| native D3D12, no resize | - | warm | pass until Journal Menu=hide: **device lost** | pass | - | not reached | not reached | not reached | - | 29-31 ms |
| guest (DXVK + graph) | pass | **733 s**; two 600 s runs timed out in it | **device lost** at the first world load | not reached | not reached | not reached | not reached | not reached | not run (see defect 3) | - |
| system D3D11 | - | none | **hang** at the loading screen | - | - | - | - | - | - | - |

Kept for crash6600 (under `C:\Modding\CS-AB\runs`): `1205-023239-sweep6600-native-d3d12-sweep6600-sweep6600-native-d3d12`,
`1205-031852-sweep6600-native-d3d12-fg-sweep6600-d3d12-fg`, `1205-032424-sweep6600-native-d3d12-sweep6600-noresize-sweep6600-d3d12-nr`,
`1205-025123-sweep6600-guest-sweep6600-sweep6600-guest3`. The other runs (1205-013725 to 1205-032944: boots, nvk, d3d11,
guest, guest2, nvk-fg, d3d11-fg, sys11) were deleted after reading.

Shots. Native Vulkan and d3d11 match by eye in every step: the save scene, the upscalers, the journal, the CS menu, the resize,
the sky and clouds toward the sun (the same sun disc, cloud cover and lens ghosts), the river and Dragonsreach. In the sky
shot the camera hides the player's head in both modes; that is the camera at that pitch, not a defect. Native D3D12's shots
up to each device loss (save scene, upscalers, walk, journal, CS menu, FG) match too. DLSS shots are FSR in every mode.

AMD-specific paths:
- DLSS: Streamline says `sl.dlss not supported on current hardware`. The upscale request logs `kDLSS (now kFSR)`, and the
  shot is FSR's. It degrades cleanly in every mode.
- DLSS-G: not loaded (`no optical flow hardware on its adapter`), absent cleanly.
- Reflex: Streamline reports `Reflex=true` on the AMD native device and loads Reflex/PCL. `Reflex mode=off` is set, and the
  only trace is Streamline's warning `Low latency API for VK failed to initialize -1`. No effect seen; not chased.
- FSR-FG: works in native Vulkan, native D3D12 and DXVK (d3d11). The presenter swaps the swap chain in 70 ms (native
  Vulkan's first replacement took 722 ms).
- Native Vulkan picks the RX 6600, not the iGPU (`selected device 'AMD Radeon RX 6600'`).

Frame times. Native Vulkan and DXVK (d3d11) are level at about 47 ms at the save scene. Native D3D12 is about 30 ms. In both
Vulkan modes the GPU is the limit: swap chain Present takes 41-46 ms. The Vulkan modes run with `VK_AMD_buffer_marker` crash
markers (DXVK_DEBUG=hang), and D3D12 runs with DRED. Earlier notes say the markers cost GPU time on this card, so the
Vulkan-versus-D3D12 gap may be mostly markers. The brief keeps markers on, so I did not measure without them.

## Defects

1. **Native D3D12 loses the device on the RX 6600 at state changes** (to crash6600 through main). 0x887A0007
   (DEVICE_RESET). DRED shows no page fault and no breadcrumbs. The first logged error comes after the removal:
   `DX12 root CBV scratch map failed` or `create command allocator failed hr=0x887A0005`. It happened 3 times in 3 runs that
   reached a state change: 0.6 s after a window resize, at a coc with FSR-FG on, and 0.4 s after the journal closed. Before
   each loss the runs were stable for minutes (upscaler switches, the CS menu, FG on). This looks like the decision-413 hang
   family; crash6600 owns it.
2. **Guest loses the device at its first world load (VK_EXT_device_fault invalid read past the descriptor heaps).** One run.
   The read was at 0x10290e000. Sampler heap 1 spans 0x102900000-0x102909000, so the read is 0x5000 past its end, and resource
   heap 0 ends at 0x102884800. That points to a descriptor index past the heap. One ORG secondary list was in flight; its
   marker names had been overwritten. Just before it: `engine DrawIndexed in DrawTriShape ... fell through to the engine` and
   `the scene ... on another thread fell through to the engine: 3 of its draws were dropped`. Reported to main for crash6600.
   Run kept.
3. **Cold DCLF pipeline precompile on AMD takes minutes before the main menu, and guest and native evict each other's pipeline
   binaries** (main: a defect for the test build; measure, don't fix here).
   - Numbers (cold driver cache):
     - native Vulkan: 1687 keys in 277 s (2737 pipelines built into the binary store).
     - guest: the same 1687 keys in 733 s.
     - native D3D12: 1156 keys in 83 s. The ORG pipeline cache report: 1292 built, 271 ms of driver time each (slowest
       1.8 s), 351 s of driver time over 83 s of wall time.
     - Warm: 0.8 s.
   - What dominates: driver pipeline creation. Every run logged `0 shader stages compiled` (the stages were store hits). In
     guest's hang dump 7 of 8 build threads were inside amdvlk64's compiler, under `VkCreatePipelineThroughBinaryStore`.
   - Threads: the startup step uses full width (`SetBuildFullWidth`): `SharedWorkers()` = 8 on this 16-CPU machine. D3D12's
     driver time over wall time shows about 4.2 builds at once on average. Guest also runs DXVK's 3 compiler threads beside
     it, and builds through DXVK's device, which is slower.
   - Progress is lost when a run stops mid-precompile. `RenderGraph/PipelineCache.cpp` saves only after 5 s with no new
     pipeline (`kQuiet`). During the precompile a pipeline lands every 100-300 ms, so nothing is saved until the step ends.
     Two 600 s guest runs ended in the precompile and kept none of their work. A tester who quits during the first load
     starts over next time.
   - Guest and native thrash `pipelines-vulkan.bin.binaries`. AMD's binaries are large: about 200-290 MB for one mode's
     working set, against `VkBinaryStore::kMaxFileBytes` = 256 MB (BasicRHI `rhi_vulkan.h`). Each save keeps the used entries
     and drops the others past the cap. So guest dropped 4698 of native's entries, and native's next start rebuilt 5517 (166 s).
     Each switch between guest and native costs a cold precompile on AMD.
   - Proposed (not done): a separate binary file per device (guest and native), or a cap scaled to the vendor's binary size; a
     save cadence while pipelines keep arriving (for example every 30 s of unsaved builds); and maybe more build width in the
     startup step on AMD. Needs a design call: it touches BasicRHI's store and the cache rules.
4. **System D3D11 hangs at the first loading screen.** The hang watchdog fired after 15 s with the render thread inside
   AMD's D3D11 driver (`amdxx64`), under Present (`HDRDisplay` TimedPresent). It was probably the driver compiling shaders on
   first use with a cold driver cache. It is a hidden D3D11-only mode, so not chased (user ruling).
5. **Test harness note, not a game defect.** A warm `<mode>+boot` exits at shaders-ready, before the DCLF precompile, so it does
   not warm pipelines on AMD. The first full run per stage and mode pays the cold precompile. Stage warming on AMD needs a run
   that reaches the main menu.

No small fixes were made. Every defect found is either a device loss (crash6600's) or the precompile design, which main said
not to fix here.

## Left

- Guest's upscalers, sky, river, interior, resize and FG on the RX 6600 were not seen. Guest never reached a stable world: the
  cold precompile, then the device fault. Rerun after defect 2 (and with guest binaries kept, defect 3).
- Native D3D12's sky, river and interior were not reached because of defect 1.

## Sweep 2 (lead sweep2, 2026-12-05)

Base f7ed1574b (decision 444: per-device Vulkan pipeline files), branch `test/rx6600-sweep2`, worktree wt-c, Opt build, stage
`sweep2`. Hang markers on, every run exclusive and in the background. The stage's shader cache was seeded by hand from
guestfault's (same sources plus 444, both device files warm) instead of the newest stage cache (resizevram's, which predates
444 and has only the old shared files), so no run paid a cold precompile.

### Fix: delete the old shared pipeline files

After 444 the shared `pipelines-vulkan.bin`, `.bin.binaries` and `.bin.identifiers` stayed on disk unread (about 300 MB on
AMD). BasicRHI `e399572` (CS `7fee79a5f`): `d_openPipelineCache` deletes exactly those three names beside the per-device files
and logs each one (`removed the old shared file '...' (N bytes)`); a file another process holds open stays (warning) and the
next start tries again. Seen in `sw2-nvk`: it removed the 297 MB `.binaries` and the `.identifiers`; the next runs found
nothing to remove. The stage cache now holds only `pipelines-vulkan.dev194e143e173b3892.bin.binaries` (native, 172 MB) and
`pipelines-vulkan.devc4dd7aef91b5b914.bin.binaries` (guest, 297 MB).

### Runs

| Run | Result | Precompile | Frame rate in the TAA window |
| --- | --- | --- | --- |
| `native-vulkan+sweep6600` (`sw2-nvk`) | passed, all 13 shots | warm: 1687 keys in 1.1 s, 0 built from scratch | 42 fps (23.7 ms); other leads' builds saturated the CPUs for 88 s of it |
| `d3d11+sweep6600` (`sw2-d3d11`) | passed, all 13 shots | none; 258 s of D3D11 shader compiles (cold for this cache) | 45.5 fps (22.0 ms) |
| `guest+sweep6600` (`sw2-guest`) | passed, all 13 shots | warm: 1687 keys in 0.9 s | 42.3 fps (23.6 ms) |
| `guest+fg` (`sw2-guest-fg`) | passed, all 5 shots | warm | FSR-FG: 48 fps rendered, about 94 FSR-FG presents/s; CS menu, journal and the coc with FG on all fine |

Guest now completes the whole sweep on the RX 6600: the upscalers (DLSS falls back to FSR as in every mode, FSR, XeSS, TAA),
the walk, the journal, the CS menu, the resize to 1280x720 and back, Physical Sky's volumetric clouds toward the sun, the river
and Dragonsreach. No device loss and no fault in either guest run, so the sweep-1 guest fault (defect 2) is gone with 444.
Native Vulkan after decisions 438-444 shows no regression: same shots, no device loss, both device files stayed warm: each
mode loaded and saved only its own file (native 4835 entries, guest 6745, 0 left out), so neither evicts the other.

Shots, by eye against d3d11: native Vulkan and guest match in every step (lighting, sky and sun disc, cloud cover, lens
ghosts, water, interior). Differences are scene state only: NPC positions (a courtier in Dragonsreach), and the river shot's
camera distance on native (the bench enters the frame), not rendering.

Frame rates are about twice sweep 1's 20-22 fps for both Vulkan modes; sweep 1's samples came from runs with cold or evicted
pipeline binaries, so the two sets are not comparable. Native and guest are level with each other and about 7% behind d3d11
(native's sample was taken with the CPUs saturated by builds).

### Found

- Guest drops engine draws in the first seconds of the first world load (new entry in `dclf-open-defects.md`): 751 draws in
  the first 600 world frames, 34 scene views fell through (CommunityShaders.dll+0x3ad31f on another thread, and the engine's ID
  107604+0x16c), then none for the rest of the run. Same in `guest+fg`. Native drops none. No shot shows it. This is the
  sweep-1 log pattern that came just before the old fault; it is unrelated to the fault.
- Logs otherwise clean: native 3 errors (Grass Optimizations without ID3D11DeviceContext1, the ENB effect file, the terrain
  format it cannot wrap: all known), d3d11 1.

Kept runs: `1205-071243-sweep2-native-vulkan-sweep6600-sw2-nvk`, `1205-071623-sweep2-d3d11-sweep6600-sw2-d3d11`,
`1205-072450-sweep2-guest-sweep6600-sw2-guest`, `1205-072845-sweep2-guest-fg-sw2-guest-fg`. Native D3D12 was not run (lead
d3d12rm owns it).
