# Screen-sized textures in native mode

What the engine and Community Shaders keep at screen size, or at a fixed fraction of it, in native mode, why each kind is
kept, and where memory could still come from. Each candidate below needs its own investigation before it is changed: the
reason given is the one known now, not a proof that the texture can go.

The architectural side, why so much of this is kept whole for the session, is in
[dclf-architecture-defects.md](./dclf-architecture-defects.md#screen-sized-textures-outlive-their-use).

## How it was counted

RX 7800 XT, native Vulkan, 3440x1440, Whiterun, no upscaler, HDR off (HDR on adds its four textures, 100 MiB). Every graph and engine texture of screen size or a
fixed fraction of it, from the VRAM attribution (`end/vram.json` in a diagnostic capture). Sizes scale with the pixel count:
about 0.42 times these at 1920x1080 and 1.67 times at 3840x2160.

| Kind | MiB | Textures |
| --- | ---: | ---: |
| Read in a later frame (history) | 712 | 30 |
| Already transient and aliased | 372 | 24 |
| Transient, but with memory of its own | 302 | 16 |
| Used within a frame, kept for the session | 296 | 16 |
| Unused while a setting is off | 159 | 6 |
| Called history, read only within the frame | 154 | 16 |
| Read outside the graph (swap chain, frame generation inputs, kMAIN) | 107 | 5 |
| Persistent by default, not looked at one by one | 92 | 18 |
| Used in several stages, transient | 26 | 2 |
| Unattributed (one image, 12 mips) | 28 | 1 |
| **All** | **2,247** | **134** |

Without what is already aliased, 1,876 MiB.

## Candidates

Largest first, sizes at 3440x1440. Some overlap: Scaleform's scratch is among the transient textures, and SSGI's specular
among its outputs. Without frame placement the candidates come to about 470 MiB.

### Transient textures with memory of their own (302 MiB)

The G-buffer's indirect targets (`kINDIRECT`, `kRAWINDIRECT` and their downscaled and previous forms), `kSHADOW_MASK`,
`kSNOW_SWAP`, the per-frame copies of `kMAIN` and `kREFRACTION_NORMALS`, `kPOST_ZPREPASS_COPY` and Scaleform's four scratch
textures. Each is written and read within one frame, but a graph aliases only its own transients, and these are shared by
several epochs or exported to D3D11. ORG's frame placement (`ORG_FRAME_PLACEMENT=1`) places them over the whole frame and
would alias them; it is off because a placement change corrupts the image (dclf-open-defects.md). The peak of live
candidates is about 500 MiB, in the Deferred stage, so placement would save about 190-250 MiB.

**To find out:** whether placement made a frame-revision input, adopted whole at one Begin, removes the corruption, and what
a layout change then costs (a timeline wait per queue, or disjoint bytes for a few frames).

### SSGI's outputs below full resolution (108 MiB)

`SSGI::IlY`, `IlCoCg`, `GiSpecular` and `AO` are declared History, but below full resolution each frame writes and reads them
within the frame. `AO` is History so that a zero stand-in exists when SSGI is off. **To find out:** which reads happen in a
later frame at full resolution, and whether a transient per registration plus a separate stand-in serves the rest.

### Scaleform scratch (81 MiB)

Four screen-sized scratch textures kept across the UI runs of a frame, declared transient but with memory of their own.
**To find out:** how many a frame's menus actually use, and whether they can be made on first use and sized to the menu's
rectangle.

### Compute SAO histories (81 MiB)

`ImageSpace::SAOCSRawAO0` to `3`. Nothing reads the result of the compute form. **To find out:** when the compute form
runs at all, and whether gating the textures on its flag leaves a reader without input.

### Lightning (78 MiB)

`PhysicalSky::LightningHistory` and `LightningMask` (history) and `LightningChannels` (per frame) exist with no storm.
**To find out:** what decides that a storm is possible, and how many frames of history the first lightning needs.

### TAA water history (78 MiB)

`ImageSpace::TAAWaterHistory0` and `1`. Only TAA's water form reads them (`taa+0x38`, `bTAAWater`, console `ttaaw`).
**To find out:** a frame variable for the water form, and what the first frames after it turns on read (one texel, or a
reset).

### SSGI specular while specular is off (78 MiB)

Its specular output and history are written under `GI_SPECULAR` only, but always allocated. **To find out:** whether
anything samples them with specular off. The known change is two writes put under `#ifdef GI_SPECULAR`.

### Terrain Blending while off (51 MiB, and 20 MiB of mask)

`TerrainBlending::TerrainDepth`, `BlendedDepth`, `BlendedDepth16` and `Mask` are allocated with the feature off, read across
stages and exported to D3D11. `Mask` holds what depth already holds. **To find out:** the D3D11 readers' behaviour on a
one-texel texture, and whether `Mask` can be read from depth.

### Physical Sky's quarter-resolution traces (22 MiB)

`CloudTrace*`, `VoxelTrace*`, `LightningTrace`, `CloudStormMotion` and `CloudBoundary`, used within PreMain only. They are
History and exported only because `MakeTexture2D` makes every texture that way. **To find out:** whether any of them is read
after PreMain, by D3D11 among others.

### ImageSpace::SAO (20 MiB)

Kept for the fog-only composite, which ignores its value. **To find out:** whether it can be per frame, with a stand-in
for the fog-only form.

### Not looked at yet

-   **Persistent by default (92 MiB):** 18 textures that were never given a lifetime. Each needs its readers listed.
-   **Used within a frame, kept for the session (296 MiB):** among them `kIMAGESPACE_TEMP_COPY`, the volumetric lighting
    composite inputs, Screen-Space Shadows' texture and the screenshot's `CleanScene`. Physical Sky's `Vol*` textures are read
    by the next frame's reflections, so they are history in practice.
-   **`kMAIN_COPY` (20 MiB):** the world chain no longer writes it, but refraction and the menus route the scene through it
    outside the world chain.
-   **The unattributed image (28 MiB):** screen-sized, 12 mips, 4 bytes a pixel. Its owner is not named.
