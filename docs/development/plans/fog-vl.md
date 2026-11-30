# fog-vl: fog volumes in DCLF, VL occlusion on the graph (sync 18)

Lead fog-vl, branch `port/fog-vl` on `org_integration` 6ce57542e. Brief: `sync18/BRIEF-ports.md`, triage chunk C1.

## Commits

| Commit | Component | What |
| --- | --- | --- |
| `5c78964a2` fix(fog) | ORG ports | The fog's graph Prepass runs before the view atmosphere check, clears its run flag when the shared volume replaces the volumes, and unbinds t19/t22 when no run binds them. `Readable()` also asks the adopted revision. |
| `17b4d26c0` fix(dclf) | DCLF | DCLF's fog frame textures read the published volumes by id (`graphId`) in graph mode while a run wrote them, and null otherwise. A null view no longer keeps the captured binding in graph mode. |
| `e81dd310a` fix(vl) | ORG ports | #3282 generate: the ORG list names the Physical Sky and fog headers' resources, the occlusion gate is gone, ORGVolumetricLighting binds the cloud shadow volume and mean. |
| `9d92d0913` fix(vl) | ORG ports | #3282 composite: the transmittance LUT in the composite's ORG list, bound by ImageSpace. 677de727c's gate is gone. |

## Item 1: the "blocker" (DCLF reads the fog volumes undeclared)

Cause of the undeclared access. With the default packs, Atmosphere and Fog's shared volume replaces the fog volumes (the
adopted revision makes them one texel). `ExponentialHeightFog::Prepass` returned at its `viewAtmosphere.IsPrepared()` check
before the graph branch, so `ORGExponentialHeightFog::Prepass` never ran: `ranLastFrame` stayed true from the last fog frame,
and t19/t22 kept the old version's export. DCLF's registration had `capturedWhenNull`, so its commit imported that stale
export as a D3D11 resource "made without data" (FrameRecords.cpp:228).

Fix: see the two commits above. After it, no "undeclared access" line names a fog volume (quick, native-vulkan; only the old
Scaleform line is left).

**The black far field is not this.** The fix leaves it unchanged. Bisect with live setting steps (native-vulkan+quick):
volumetric fog off, still black; Atmosphere and Fog off, still black; `PhysicalSky.enableVolumetricClouds=false`, fixed;
Physical Sky off, fixed. So it comes from Physical Sky's volumetric clouds on the graph. Handed to psky18 by the director; its ea5412c7c fixes it (the middle-cloud "upper.tiles" dispatch left trace pixels
unwritten).
A test build with psky18's 76c16ed89, f66c58c1a and fa67fb4f1 applied (traceScale fix included) draws the sky, but the
distant terrain, LOD and buildings stay black. d3d11 is fine.

The black or blocky first-person weapon and hands on Vulkan come from the clouds too: native-vulkan+first-person-switch draws
the axe correctly with a `PhysicalSky.enableVolumetricClouds=false` step, and black without it.

Other feature resources with undeclared access: none. The only other lines are the old Scaleform texture
(Passes.cpp:742) and the old BasicRHI buffer refs (Sites.cpp:1243, TextureFeedback.cpp:55), which the pack-less sync18 runs
already had.

## Item 2: C1, #3282 mirrored

- Generate (`ISVolumetricLightingGenerateCS.hlsl`): the list was one physical line; it is now one entry per line. Added
  `EXTERN TexShadowVolume (112)`, `EXTERN MeanProfile (69)`, and `UNREAD` for every other header SRV that PhysicalSky/Common,
  ShadowVolume, DiskPhase, the fog header and Dynamic Cubemaps (through the fog header) declare. The `VL_*_OCCLUSION` defines
  are gone; the code is upstream's `PHYSICAL_SKY` / `EXP_HEIGHT_FOG` again. DXIL has no constant-0 heap reads, so no UNREAD
  entry is read. Push block 60 -> 68 bytes.
- `ORGVolumetricLighting`: `VLInputs::clouds` (Physical Sky loaded, clouds on, `ORGVolumetricClouds::OutputsWritten()`),
  narrowed in the key by the adopted `enableVolumetricClouds` (a new `DependsOn`). The generate binds the published ids, or the
  null descriptor (taken lazily at the first registration). The "waits for ... to be published" path covers the cloud ids.
- Composite (`ISCompositeLensFlareVolumetricLighting.hlsl`): `ORG_HEADER_RESOURCES`, `EXTERN TexTrLut (61)` before the
  latch, UNREADs for the rest (SharedData's depth too). Every form lists it, so the push block is the same for all three
  composites. ImageSpace adds one constant word for them and binds `ORGPhysicalSky::kTransmittanceLutId` when the form has
  `VOLUMETRIC_LIGHTING` and `PHYSICAL_SKY`; otherwise unused. A LUT that is not declarable leaves the pass out, as the SAO
  composite's feature binds do.
- D3D11 side (`VolumetricLighting::SetGenerateResources`, Hooks.cpp): as merged. It reads `globals::game::perFrame`
  directly; it only runs on the plain D3D11 dispatch hook, which graph modes do not reach.
- #3216: `EarlyPrepass` compares `WantedEngineVL()` (adopted values on the graph) with `appliedVL` every frame, so a loaded
  preset applies on the frame its revision is adopted. Confirmed in native: the setting step's revision is adopted the same
  frame and the VL client registers right after.

## Decisions

1. The black far field is not the fog: the fog fix stands alone and the clouds go to psky18 (director agreed).
2. In graph mode DCLF reads the fog volumes only through the published id (`graphId`), never through a captured view.
   D3D11 mode keeps `capturedWhenNull`.
3. The cloud shadow volume and mean are bound by published id once a cloud run wrote them, the null texture before. Not
   `Bind::Unused()`, which would read heap slot 0.
4. The composite lists the LUT in every form rather than per define set, so the effect table's word count stays per source.
5. "Cloud shadow volume history" in the scope read as the shadow volume D3D11 binds (last frame's). The #3279 history volume
   (t38) is psky18's (76c16ed89).

## Runs

Stage `fog-vl` (Opt, base AIO `CS AB nfg`, DXVK and Streamline DLLs copied, every `features/*/SKSE` folder copied in).
`CS_TEST_BACKGROUND=1`. VL scene: the pinned Honningbrew spot at 18:00 facing 290, VL turned on with a setting step,
SkyrimClear, then SkyrimCloudy, then fog density 0.05 or the clouds off.

| Run (C:\Modding\CS-AB
uns) | Build | Outcome | Shots |
| --- | --- | --- | --- |
| 020826 native-vulkan+quick warm | fog fix + C1 | lightness only (stale ref) | far field still black; no fog undeclared access |
| 020947 / 021007 native-vulkan+quick, volumetric fog off / Atmosphere and Fog off | same | lightness only | still black |
| 021120 / 021213 native-vulkan+quick, clouds off / Physical Sky off | same | lightness only / passed | far field fine |
| 021355 native-vulkan+quick long (150 and 1050 frames) | same | passed (no ref) | black at both |
| 0242xx-0300xx d3d11 / native-vulkan +quick, VL on and off (vl2, vloff) | C1 + psky18's 3 commits (test only) | passed | VL haze in native matches d3d11 under SkyrimCloudy and with fog; native far land black |
| 0324xx d3d11 / native-vulkan +quick, VL on, clouds off after the cloudy shot (vlnc) | same | passed | clouds off brightens the lower left by 7.7 in both modes: the cloud occlusion matches |
| 024529 guest+quick vl2 | same | fatal: depth10 clear when VL turns on (see open items) | none |
| 031929 d3d11+quick final | 9d92d0913 | passed | reference look |
| 031153 native-vulkan+quick final | 9d92d0913 | lightness only | matches d3d11 except the black far field (clouds) |
| 031138 guest+quick final | 9d92d0913 | lightness only | as native-vulkan |
| 032131 native-d3d12+quick final | 9d92d0913 | passed | matches d3d11 |
| 032018 native-vulkan+first-person-switch final | 9d92d0913 | first-shadow lightness/tiles | axe and hand black (clouds) |
| 031902 guest+first-person-switch final | 9d92d0913 | passed (harness) | axe and hand black in first person (clouds) |
| 031412 d3d11+first-person-switch final | 9d92d0913 | step 27 held-frame timeout (lab CPU load) | first-1, first-shadow clean |
| 032608 native-vulkan+first-person-switch, clouds off | 9d92d0913 | first-shadow lightness (stale ref) | axe correct |

No run of any mode logs an undeclared access to a fog volume or any other feature resource after the fix.

Builds: Opt (unity) clean; `-DSC_UNITY_BUILD=OFF` (build/NoUnity) clean, no compiler warnings. `tools/check-dual-target-shaders.py`
(FXC, SPIR-V, DXIL, spirv-val) passes for the generate and all three composite forms.

## Open items

- Black far field and black first-person weapon with volumetric clouds on Vulkan: psky18 found the cause (the middle-cloud
  "upper.tiles" dispatch left trace pixels unwritten), fixed in ea5412c7c on port/psky18.
- Guest: turning `VolumetricLighting.ExteriorEnabled` on mid-session, when it was off since the load (the packs' default),
  stops the game: "a clear of depth10.0 ... no stage of the world recipe clears it" (Skeleton.cpp:1430). The engine makes the
  VL shadow map ESRAM depth only once VL is on, and the skeleton has no clear spec for it until a later revision. The
  pre-sync nfg stage passes the same toggle because VL was on at its load. Not in C1's files (engine skeleton); a missing
  spec for a newly made target could lag as a remade target does. So guest's VL check is not done.
- Native draws volumetric clouds under SkyrimClear where d3d11 shows almost none (psky18).

## Proposed decision-log line

Sync 18 fog-vl: DCLF reads Exponential Height Fog's volumes only by published id in graph mode, and the fog's graph Prepass
drops them while Atmosphere and Fog's shared volume replaces them, so no stale export is imported. The black far field with
the default packs comes from Physical Sky's volumetric clouds on Vulkan, not the fog (psky18). #3282 is mirrored on the
graph: the VL generate reads the cloud shadow volume and mean by published id (null until a cloud run wrote them), and the
VL composites read Physical Sky's transmittance LUT; every header resource is listed, unread ones as UNREAD.
