# Screen-sized textures in native mode

What the engine and Community Shaders keep at screen size, or at a fixed fraction of it, in native mode, why each kind is
kept, and where memory could still come from. Each candidate below needs its own investigation before it is changed: the
reason given is the one known now, not a proof that the texture can go.

The architectural side, why so much of this is kept whole for the session, is in
[dclf-architecture-defects.md](./dclf-architecture-defects.md#screen-sized-textures-outlive-their-use).

## How it was counted

RX 7800 XT, native Vulkan, 3440x1440, Whiterun, no upscaler, HDR off (HDR on adds its four textures, 100 MiB). Every graph and engine texture of screen size or a
fixed fraction of it, from the VRAM attribution (`end/vram.json` in a diagnostic capture). Sizes scale with the pixel count:
about 0.42 times these at 1920x1080 and 1.67 times at 3840x2160. The engine's TAA histories (`TAAHistory`, `TAAWaterHistory`)
and the compute SAO's (`SAOCSRawAO`), 237 MiB together, are left out: they are one texel until TAA, its water form or the compute
SAO runs (`HistoryDescLike`, `ChainSteps.cpp`).

| Kind | MiB | Textures |
| --- | ---: | ---: |
| Read in a later frame (history) | 634 | 28 |
| Already transient and aliased | 372 | 24 |
| Transient, but with memory of its own | 302 | 16 |
| Used within a frame, kept for the session | 296 | 16 |
| Called history, read only within the frame | 154 | 16 |
| Read outside the graph (swap chain, frame generation inputs, kMAIN) | 107 | 5 |
| Persistent by default, not looked at one by one | 92 | 18 |
| Used in several stages, transient | 26 | 2 |
| Unattributed (one image, 12 mips) | 28 | 1 |
| **All** | **2,010** | **126** |

Without what is already aliased, 1,638 MiB.

The table still counts 262 MiB that a default session does not hold, so the totals are that much too high:

| Textures | MiB | When they have memory |
| --- | ---: | --- |
| `PhysicalSky::LightningMask`, `LightningHistory`, `LightningChannels` | 81 | around strikes (below) |
| `SSGI::GiSpecular` and its partner | 81 | specular GI is on |
| `ImageSpace::SAO`, `SAORawAO0/1`, `SAOBlurTemp` | 81 | the vanilla SSAO is on (`ImageSpaceShape::sao`); the fog-only composite does not bind them. Once on, `SAOBlurTemp` (20) stays for the session |
| `kMAIN_ONLY_ALPHA` | 20 | never: nothing draws into it, and SSR reads black in its place |

`kIMAGESPACE_TEMP_COPY` (40), `kSCREENSHOT` (20) and `kSNOW_SPECALPHA` (10) have none either: no pass uses them
(`kUnbackedColours`, `EngineTargetSetInternal.h`).

## Memory on demand

`Frame/MemoryDemand.h` is for textures that a rare event needs. Their declarations are one texel until the user calls `Want`, and
the user holds its work until `Held`, when a revision with the full-size textures is adopted. They go again after three minutes
without use, or at a loading screen. The lightning uses it: a strike asks once its source is found in the clouds, and its masks
gather frames only from the adoption on. Clouds without a source for a strike cost nothing. Physical Sky's full-resolution cloud
targets use it too: Reset asks in every frame the clouds are wanted, in place of the D3D11 path's release after 600 idle frames,
and the clouds' client is registered only while they hold their memory.

## Render size under an upscaler

With FSR, DLSS or XeSS the world renders at `Vars::RenderSize()`, the display size divided by the quality's ratio (1.5, 1.7, 2
or 3; DLAA and TAA render at display size). `RenderSize`, `RenderScale` and `UpscaleMethod` are derived from `DisplaySize`
and `UpscalerOptions` in the revision that takes them, so a quality or display change rebuilds once and never per frame.

In native mode every screen target before the upscale is the render size, and the world addresses all of it
(`Vars::WorldAtRender`):

- The engine's world targets take their sizes from `EngineTargetShapes`, a row derived from the shapes the engine recorded
  (`EngineTargetRecordedShapes`), the display size and the upscaler (`Targets::WorldShapes`): `kMAIN`, main depth and their
  copies, the G-buffer, motion vectors, refraction normals, the shadow mask, the SAO and volumetric lighting families, the
  water and snow targets and the reflections. A target at the engine's own size for the display takes its size for the render
  size, so half, quarter and reflection targets keep their proportions; one CS or another plugin sized otherwise scales with the
  screen.
- The world's addressing ratios are 1 (`LegacyRenderScale::Addressing`): `DynamicResolutionParams` of 1, viewports from
  the target, and `SharedData::BufferDim` the render size until the frame reaches full resolution, where it becomes the
  display size.
- Feature targets sized by `Vars::WorldSize`: SSGI, Light Limit Fix's cluster grid, Screen-Space Shadows, Subsurface
  Scattering, Physical Sky's cloud and aerial-perspective targets, sun rays and Terrain Blending's depth targets.
- The upscaler writes the display pair, `Engine::DisplayColour` and `Engine::DisplayDepth` (`Targets::DisplayTwinOf`). They
  are display-sized and persist, and everything after the upscale reads and draws into them in place of `kMAIN` and main
  depth: the post chain, menu scenes, Scaleform's masks. In world frames the upscaler skips, a sampled copy and a depth-only
  pass fill them. With the render size equal to the display, the pair is copied from the world's targets.

Guest mode keeps the engine's targets display-sized, since DXVK owns their images: its world addresses their top-left part with
the upscaler's ratios, and `Vars::WorldSize` is the display size there. Guest and D3D11 express that part through the engine's
dynamic resolution ratios and lock, and `LegacyRenderScale` (`src/Features/Upscaling/LegacyRenderScale.h`) is the only code that
writes them or reads the frame's ratios. Native never writes them. The engine's automatic dynamic resolution is off in every mode
(`EngineFixes/AutoDynamicResolutionFix.h`): the render size is a fixed fraction of the display size.

Code that needs a size asks for it by name: `Util::RenderSize()` before the upscale, `Util::DisplaySize()` after it, and
`Util::RenderDispatchCount()` / `Util::DisplayDispatchCount()` for 8x8 compute groups over them.

Still display-sized:

- Froxel grids (Exponential Height Fog, View Atmosphere): their resolution is a quality setting, not a screen size.
- Everything after the upscale: the display pair, post-processing, local exposure, motion blur, HDR, Scaleform and the
  screenshot copy.

## Candidates

Largest first, sizes at 3440x1440. Scaleform's scratch is also among the transient textures.

### Transient textures with memory of their own (302 MiB)

The G-buffer's indirect targets (`kINDIRECT`, `kRAWINDIRECT` and their downscaled and previous forms), `kSHADOW_MASK`,
`kSNOW_SWAP`, the per-frame copies of `kMAIN` and `kREFRACTION_NORMALS`, `kPOST_ZPREPASS_COPY` and Scaleform's four scratch
textures. Each is written and read within one frame, but a graph aliases only its own transients, and these are shared by
several epochs or exported to D3D11. The D3D11 handles do not stop it: in native these are ORG images, and the handle follows a
move at the seal. ORG's frame placement (on by default, `ORG_FRAME_PLACEMENT=0` turns it off)
places them over the whole frame and aliases them. That saves about 60 MB at 1920x1080 and 205 MB at 3440x1440.

### SSGI's outputs below full resolution (108 MiB)

`SSGI::IlY`, `IlCoCg`, `GiSpecular` and `AO` are declared History, but below full resolution each frame writes and reads them
within the frame. `AO` is History so that a zero stand-in exists when SSGI is off. **To find out:** which reads happen in a
later frame at full resolution, and whether a transient per registration plus a separate stand-in serves the rest.

### Scaleform scratch (81 MiB)

Four screen-sized scratch textures kept across the UI runs of a frame, declared transient but with memory of their own.
**To find out:** how many a frame's menus actually use, and whether they can be made on first use and sized to the menu's
rectangle.

### Terrain Blending while off (51 MiB, and 20 MiB of mask)

`TerrainBlending::TerrainDepth`, `BlendedDepth`, `BlendedDepth16` and `Mask` are allocated with the feature off, read across
stages and exported to D3D11. `Mask` holds what depth already holds. **To find out:** the D3D11 readers' behaviour on a
one-texel texture, and whether `Mask` can be read from depth.

### Physical Sky's quarter-resolution traces (22 MiB)

`CloudTrace*`, `VoxelTrace*`, `LightningTrace`, `CloudStormMotion` and `CloudBoundary`, used within PreMain only. They are
History and exported only because `MakeTexture2D` makes every texture that way. **To find out:** whether any of them is read
after PreMain, by D3D11 among others.

### Not looked at yet

-   **Persistent by default (92 MiB):** 18 textures that were never given a lifetime. Each needs its readers listed.
-   **Used within a frame, kept for the session (296 MiB):** among them the volumetric lighting
    composite inputs, Screen-Space Shadows' texture and the screenshot's `CleanScene`. Physical Sky's `Vol*` textures are read
    by the next frame's reflections, so they are history in practice.
-   **`kMAIN_COPY` (20 MiB):** the world chain no longer writes it, but refraction and the menus route the scene through it
    outside the world chain.
-   **The unattributed image (28 MiB):** screen-sized, 12 mips, 4 bytes a pixel. Its owner is not named.
