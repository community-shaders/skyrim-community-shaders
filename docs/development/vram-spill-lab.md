# VRAM under pressure: what a spill costs, and the priorities

What it costs when a resource ends up in system memory, what the driver demotes first, and the tools to measure both. Measured
2026-11-03 on an RTX 5080 at 3840x2160, Release profile, in the AE lab instance.

## Summary

-   **Frame generation's memory was the first thing lost.** DLSS, DLSS-G and FidelityFX allocate behind DXVK at the driver's default
    priority (0.5), below DXVK's protected pool and the graph (1.0).
-   **The fix raises them, not lowers us.** `VkDriverTrace` now sits on the driver's `vkAllocateMemory` and sets other clients' video
    memory to 1.0.
-   **Cost follows how much a resource is read and written each frame, not its size or usage flags.** 15 MiB of volumetric lighting
    history costs 190 ms. 4.9 GB of game textures costs 0 to 10 ms.
-   **No further priority bands are shipped.** With the fix, frame times stay flat at every pressure level tested, so there is nothing yet
    for more bands to improve. See [What this does not show](#what-this-does-not-show).

## Priorities under real pressure

The `pressure2` scenario in Whiterun, DLSS-G on, DCLF on. A 7,168 MiB ballast takes the process about 3.2 GB over budget (about 17.5 GB used
of 14.25 GB).

| Scheme | DXVK protected | ORG | FG and DLSS | Frame time p50 |
| --- | --- | --- | --- | --- |
| Before | 1.0 | 1.0 | 0.5 | 195 ms |
| Everything tied at default | 0.5 | 0.5 | 0.5 | 152 ms |
| Only ORG lowered (FG raised) | 1.0 | 0.5 | 1.0 | 37 ms |
| **Shipped** | 1.0 | 1.0 | 1.0 | **30 ms** |

With no ballast it is 14 ms, and 19 to 24 ms at 5,120 MiB. FSR-FG behaves the same: about 4 presents a second before (it did not finish its
window in 170 s), 32 ms with the fix. The fix is opt-in: `CS_VK_CLIENT_PRIORITY=1` turns it on. It hooks the driver's
`vkAllocateMemory` and walks the stack on every allocation to name its caller, so no build hooks it unless a switch asks.

Ties do not protect anything, because the driver does not know which memory is hot. Any scheme that leaves FG's memory level with the rest
still collapses.

### Why a hook

The clients get their Vulkan entry points themselves, so nothing above the driver sees these allocations. The hook resolves the caller's
module from the stack. It leaves `dxvk_*` and `CommunityShaders.dll` alone, since they set their own priorities, and leaves host-visible
memory alone. It installs only when the driver exposes `vkSetDeviceMemoryPriorityEXT`, so a driver without
`VK_EXT_pageable_device_local_memory` is not hooked unless tracing is on. Only NVIDIA was tested.

## What a spill costs

One group or resource at a time, moved to system memory while the game runs. Whiterun with DCLF off unless noted. "Group" rows use
200-frame windows; "single" rows use 60-frame windows, whose baseline drifts between about 13 and 19 ms, so treat single results under
about 5 ms as zero. Costs do not add up exactly: a group can cost more or less than its members.

| Class | Resource | MiB | Added frame time |
| --- | --- | --- | --- |
| Catastrophic | `kIMAGESPACE_VOLUMETRIC_LIGHTING` | 47 | +208 ms |
| | `kIMAGESPACE_VOLUMETRIC_LIGHTING_PREVIOUS` | 15 | +190 ms |
| | All game render targets (group) | 1,069 | +353 ms; +258 ms in Dragonsreach |
| | ScreenSpaceGI (group) | 520 | +105 ms; +110 ms in Dragonsreach |
| | DLSS (all of it, from creation) | 646 | about 7 presents/s |
| | FidelityFX (all of it, from creation) | 646 | about 8 presents/s |
| | DLSS-G (all of it, from creation) | 531 | about 14 presents/s |
| Severe | `kSHADOW_MASK` | 31 | +70 ms |
| | `SSGI::WorkingDepth` | 21 | +54 ms |
| | `kSSR` | 50 | +40 ms |
| | `SSS::ShadowTexture` | 15 | +26 ms |
| | `kSHADOWMAPS`, `kSHADOWMAPS_ESRAM` | 320, 64 | +23 ms each (+4 ms for all in Dragonsreach) |
| | `Deferred::Masks` | 47 | +22 ms |
| | Deferred (group) | 302 | +57 ms; +23 ms in Dragonsreach |
| | HDRDisplay (group) | 391 | +18 ms; +20 ms in Dragonsreach |
| Moderate | `SSGI::Radiance`, `kLDR_DOWNSAMPLE0`, `kMAIN`, `kMAIN_COPY`, `HDR::kLDR_DOWNSAMPLE0` | 4 to 135 | +10 to +19 ms |
| | `sl.common` (Streamline's clones, from creation) | 231 | +9 ms |
| | Every ORG buffer and DCLF table (from creation) | about 780 | +6 ms |
| Sampled | Game textures | 4,889 | +10.5 ms outdoors, +0.1 ms in Dragonsreach |
| Near zero | Vertex 126, index 25, constant 1, structured 36 (groups) | | +0.1 to +0.3 ms |
| | `kBOOK_TEXT*`, `kGETHIT_*`, `kMENUBG`, `kSCREENSHOT`, `kSNOW_SWAP`, `kLOCAL_MAP*`, `kIMAGESPACE_TEMP_COPY*`, `Skylighting::ProbeArray` | about 1 GB | no effect above the noise |

### The rules

1.  **Cost scales with bytes crossing PCIe per frame.** Size alone predicts nothing.
2.  **Worst: small targets sampled many times per pixel,** by ray marches, multi-tap filters and depth chains. They can cost several
    ms per MiB.
3.  **Then full-screen targets read or written several times a frame:** the G-buffer, the shadow mask, depth, and shadow maps when many casters render.
4.  **Sampled textures are cheap per MiB,** about 0.002 ms, and cost nothing if the view does not sample them. That justifies the spill pool.
5.  **Geometry and constants are close to free here,** unlike what the usage class would suggest. The scene is not geometry-heavy, so this may
    not hold for all scenes.
6.  **A target not used this frame costs nothing,** whatever its flags. About 1 GB of the protected pool is in this state outside its feature's
    moments (book open, hit effect, menu, screenshot).
7.  **Upscaler and FG memory behaves like the worst class:** it is read and written whole, several times, every frame.

### Going further

If a future scene does exhaust the spill pool, the data suggests this order for more bands, lowest priority first: sampled textures and idle
targets, then buffers, then history targets, then everything else, with upscaler and FG memory and the hot targets on top. DXVK demotes
whole blocks, so a band is a pool. `dclf:demote` and `dxvkSetResourcesSpillable` move a named image into the spill pool, for testing that.

Marking the near-zero targets for the spill pool today did not help: 36 ms against 29.5 ms at the pressure levels tried, because the pool
already held enough to demote and the marked targets include some that are used. It is not enabled.

## What this does not show

-   **Past the spill pool.** Frame time stayed flat from 3 to 8 GB over budget (29.5 ms with FG, 27.5 ms without). The ballast is never used by
    the GPU, so once demoting textures is not enough, the driver may be demoting the ballast itself. So this does not show what happens
    when real, used memory exceeds the budget by more than the spill pool. Testing that needs a ballast the GPU touches every frame.
-   **Other hardware.** One RTX 5080. AMD and Intel drivers may rank memory differently, and a system with slower PCIe will pay more per byte.
-   **Pinned resources with DCLF on.** Many images DCLF imports cannot move (3,034 of 3,220 MiB of textures stayed), so texture rows from DCLF-on runs do
    not count. Render target groups moved and agree with DCLF off: +275 ms and +113 ms for the game targets and ScreenSpaceGI.
-   **Individual ORG buffers.** Only ORG memory as a whole was placed in system memory.
-   **Demotion against placement.** Spilled rows place resources in system memory directly rather than wait for the driver. The texture row agrees with
    what real pressure showed (+6 to +10 ms at 5,120 MiB), but only that row was cross-checked.

## The tools

All of it is inert until asked for. The commands are cs-test steps (`spill`, `demote`, `frame-window`, `ballast`). The old cs-ab `spill-*` and `pressure*` scenarios, in git history, were worked examples.

| Command or switch | What it does |
| --- | --- |
| `dclf:spill=<filter>` | Moves the D3D11 resources a filter picks to system memory, and holds them there, within one run |
| `dclf:spill-clear`, `dclf:spill-check` | Brings them back; logs how many moved and how many stayed |
| `dclf:frame-window=<label>` | Logs p50, p95 and max frame times since the last window (`-` starts one that is not logged) |
| `dclf:ballast=<MiB>[:<priority>]` | Holds device memory, for real pressure. Needs the hook, and frees with 0 |
| `dclf:demote=<filter>` | Moves images to the spill pool: still video memory, demoted first |
| `CS_VK_SPILL=<module>,...` | A module's device memory in system memory from creation, for FidelityFX, DLSS and DLSS-G |
| `CS_VK_PRIORITY=<module>=<priority>,...` | A module's priority |
| `CS_VK_CLIENT_PRIORITY=<priority>` | Other clients' priority; unset or 0 leaves them alone (no hook) |
| `DXVK_MEMORY_PRIORITIES=<spill>,<protected>` | DXVK's two pools' priorities |
| `DXVK_DEVICE_MEMORY_REPORT=1` | Logs the driver's own memory by `VkObjectType` every 10 s |

A filter is alternatives separated by `|`, each made of terms separated by `&`. A term is text in `owner/name`, or `class:sampled`, `rt`, `ds`,
`storage`, `buffer`, `vb`, `ib`, `ubo`, `ssbo` or `indirect`. Resources that cannot relocate are reported as staying.

Note that DXVK is a separate meson build: `ninja -C extern/dxvk/build` in a Visual Studio x64 prompt. The CS targets only copy its DLLs.

## Texture streaming results

The lab runs behind texture-streaming.md's "What it costs" section.

**The numbers below are too low.** Until 2026-11-04 the hook read the header from the engine's stream, so every texture left to the engine
failed to load: uncompressed textures, small ones and the tree LOD atlas. That made terrain LOD black and removed tree LOD. These tables were
measured with that bug, so their savings and frame times need measuring again. `dclf:tex-stats` now reports these failures.

With the fix (Dev-Fast, AE 1.6.1170, a save overlooking distant land, one run each): 1,103 MiB of game textures, against 4,633 MiB with
streaming off. All 498 loads left to the engine succeeded, and terrain and tree LOD match streaming off by eye.

Dev-Fast, AE 1.6.1170, RTX 5080, 3840x2160, the AE lab instance, one run each unless noted.

| Game textures in the VRAM dump | Whiterun | Dragonsreach after it |
| --- | --- | --- |
| Streaming off | 3,269 MiB | 3,525 MiB |
| Full chain (`CS_DCLF_TEX_STREAM_FULL=1`) | 3,155 MiB | 3,423 MiB |
| Distance only | 820 MiB | 956 MiB |
| Distance and feedback | 843 MiB | 1,070 MiB |
| Base windows only (no upgrades) | 121 MiB | 123 MiB |

The Dragonsreach column carries textures from the Whiterun stop that had not yet reached their downgrade.

-   **Forced full, then released:** resident 2,925 to 826 MiB in under 60 s, and device heap use 7,638 to 5,530 MiB.
-   **A 4,500 MiB budget:** 212 MiB resident, upgrades held.
-   **Load cost:** 1,364 base windows read in 1,559 ms in all (about 1.1 ms each), and 76 ms to create them. The file cache was warm.
-   **Failures:** none read or created, none needing shell storage, in any run.

The census (Whiterun, DCLF on) found 1,711 file textures, all `DEFAULT` usage and SRV only, none mapped or copied. 3,262 MiB of streamable
textures had no native bind in the last 15 s and would need 38 MiB as base windows. Native binds came to about 20 MiB. After a load the native
figure is much higher for a while (432 MiB), because objects are the engine's until admitted, which is why native demand waits at all.

**Frame time (Release, Whiterun, settled, 3,000 frames, one sample each):**

| Run | Frame time | Game textures | Device heap |
| --- | --- | --- | --- |
| Streaming off | 9.27 ms | 3,246 MiB | 7,936 MiB |
| Distance and feedback | 9.26 ms | 813 MiB | 5,310 MiB |
| Distance only | 9.27 ms | 796 MiB | 5,367 MiB |

This is a standing test: it does not show the cost while loading or turning.

**SE 1.5.97 (Release, RTX 5080, 3840x2160, one run each).** A small load order, so its numbers are not comparable with the AE tables. The save opens the Survival Mode prompt, which pauses the world, so these runs show no motion.

| Run | Game textures, Whiterun | Game textures, Dragonsreach | Device heap, Dragonsreach |
| --- | --- | --- | --- |
| Streaming off | 1,437 MiB | 1,765 MiB | 6,576 MiB |
| Distance and feedback | 500 MiB | 576 MiB | 5,356 MiB |

-   **Screenshots against streaming off:** at most 0.03% of pixels differ by more than 16, and the largest patch checked is a moved object's edge.
-   **Forced full, then released:** resident 319 to 1,091 to 385 MiB, and 370 downgrades.
-   **Failures:** none read or created, none needing shell storage. 128 to 165 binds came before their base, in line with AE.
-   **`CS_DCLF=0`:** no shells, 1,452 textures left to the engine, 1,750 MiB of game textures.

**RX 6600 8 GB (Dev-Fast, AE 1.6.1170, 3840x2160, a save looking at paving, one run each).** About 4.8 GB is not windows, against a driver's budget of
about 5.7 GB. Before the controller, this was 258 MiB resident of 839 MiB wanted, with 7 upgrades in the whole run, because use never fell below 90% of the
budget. It looked muddy everywhere.

| Budget | Allowance | Wanted | Of it on screen | Pull-back, distance | Pull-back, on screen | Frame rate |
| --- | --- | --- | --- | --- | --- | --- |
| Driver's (5,717 MiB) | 466 MiB | 426 MiB | 368 MiB | 3.75 | 0 | 22.5 fps |
| 5,900 MiB | 548 MiB | 511 MiB | 328 MiB | 2.25 | 0 | 22.5 fps |
| 6,500 MiB | 1,100 MiB | 839 MiB | 312 MiB | 0 | 0 | 21.4 fps |
| 12,000 MiB, full chain forced | 5,930 MiB | 4,098 MiB | 2,273 MiB | 0 | 0 | 16.0 fps, 3,721 MiB in system memory |

**Overflow has a cost that depends on the scene.** On the paving above it was about 5%. At a rock wall filling the view after a walk, with the driver's
budget and about 300 MiB of windows in system memory, it was 14.8 fps against about 24 fps with every window at its base, the same spot and the same run. Which
of placement and sampling costs that was not separated: a run with the background programs closed, so that nothing overflows, would show it.

**The offset at one spot (RX 6600, Dev-Fast, a rock wall after a walk, driver's budget, one run, set live):**

| On-Screen Detail Offset | Windows | Frame rate |
| --- | --- | --- |
| 0 | 587 MiB | 17.6 fps |
| 1 (default) | 420 MiB | 20.7 fps |
| 2 | 299 MiB | 21.4 fps |
| 6 | 211 MiB | 24.4 fps |

A 7,400 MiB budget at the same spot let distance demand back in: 874 MiB of windows, 727 MiB in system memory and 13.7 fps. So on this desktop a higher budget
costs frame rate for detail mostly out of view.

**Device loss.** One run on the RX 6600 lost the device 14 s after arriving in Blackreach, standing still at 22 fps, with `VK_ERROR_DEVICE_LOST` from DXVK's
submission and no other sign before it. Four more trips with streaming on and two with it off did not, so this does not say whether streaming is involved. It came before the terrain seam fix (`LandscapeSeams.hlsli`), which removed the RX 6600's other device
loss. After that fix, three trips of about 65 s each, standing still, with streaming on and hang markers on, were clean. That is too few to say the two
were the same defect.

-   **Screenshots:** the paving and axe look sharp at every row by eye, with slightly finer axe detail from 6,500 MiB. The camera did not move far, and
    the axe's idle animation moves it between shots.
-   **Stability:** 5,900 MiB after 6,500 MiB settled on the same 2.25 mips.
-   **A budget enforced:** full chain forced at 7,400 MiB held to 2,019 MiB resident of 2,018 allowed. Forced windows still keep to the allowance; on-screen demand no longer does unless the offset is set.
-   **Failures:** none read or created, none failed in the engine, no device lost.
