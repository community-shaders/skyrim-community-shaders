# Native modes bluer than D3D11 (native-tint)

Lead tint, 2026-12-10, base e153754121 (feat/render-camera), RX 6600, NAT 3.1.1C (`fx-natenb`) with Effects11.

## The report

Users see the native modes (and guest) as bluer than D3D11. Measured at Whiterun's outskirts, 13:00, SkyrimClear, timescale
0, with Effects11 and NAT 3.1.1C. These are the final frame's channel means R/G/B, with B/R:

| mode | final frame | B/R | kMAIN (scene before post) | B/R |
| --- | --- | --- | --- | --- |
| d3d11 | 146.1 / 133.3 / 102.3 | 0.700 | 105.3 / 95.5 / 69.1 | 0.656 |
| native-d3d12 | 143.3 / 135.2 / 111.4 | 0.778 | 103.7 / 98.4 / 76.6 | 0.739 |
| native-vulkan (t-series) | 146.7 / 136.7 / 113.1 | 0.771 | | ~0.72 |
| guest (g6) | 147.3 / 137.5 / 114.2 | 0.775 | | |

The gap is already in kMAIN, so it is in the scene's lighting, not in post. Without Effects11 (Post Processing or vanilla)
the modes agree (vanilla, t6: d3d11 B/R 0.757, native-vulkan 0.750); the tint needs Effects11.

## Cause

Effects11's `HasShaderDefine` (`EFFECTS11` on every shader type) follows `presetActive`, which was settled in
`Effects11::PostSetupResources`. DCLF's engine-draw families (sky, water, shadow mask, menu scenes, precipitation, blood
splatter) queue their manifest's programs in DCLF's `PostSetupResources` (`Family::RunSetups` -> `Prebuild`), which runs
first (DCLF comes before Effects11 in the feature list). Each program's defines are taken at queue time
(`EngineDrawPrograms::Impl::DefinesOf` -> `ShaderCache::GetCompileDefines`), and a program was never rebuilt. So every
family program was built without `EFFECTS11`, for the whole session. The CS shader cache's own shaders (D3D11, guest
D3D11 path) and DCLF's Lighting pipelines compile later and had it.

What that does to the frame: without `EFFECTS11`, `Sky.hlsl` skips Effects11's sky treatment (sky scale, its gradient and
scattering, the black-crush fix). The native reflection cube faces, which DCLF draws itself (`ReflectionFaces::DrawNative`),
came out brighter and much bluer than the engine's faces in D3D11. Effects11's image-based lighting projects its sky
irradiance (`DiffuseIBLCS`, from `kREFLECTIONS`) from those faces, and its ambient (DALCMode 3: vanilla DALC plus the
sky IBL) lights the whole scene. The result was +21% ambient, skewed blue. Guest showed the same through the same families.

The comment in `PostSetupResources` said "no shader has compiled against presetActive yet". That was false since the
families started prebuilding at setup.

A second path had the same flaw: a runtime Effects11 toggle (or any shader cache clear after a define change) reloads the
shader cache, but the family programs kept the defines they were built with.

## Fix

- `Effects11::SetupResources` settles `presetActive` (`SyncPresetActive(false)`) at its end. `PostSetupResources` is gone.
  Everything `SyncPresetActive` reads is ready there: the preset compiles in `EffectManager::Initialize`, and
  `PostProcessingMode` reads only load-time flags.
- `DCLF::Family::RebuildAll` (`EngineDrawProgram.cpp`), called from `DrawcallLimitFix::ClearShaderCache` (every
  `ShaderCache::Clear`, after a reload's `activate`), marks every family stale. At its next `Get` or `Epoch` on the
  render thread, a stale family posts a rebuild of every key it has seen, with the defines as they are now. Each key keeps
  drawing with its previous program until its rebuild is done, as `RenderGraphRuntime::RequestShaderReload` does for
  pipelines. Its stage-precompile set is cleared too, so the engine's reload precompiles the new stages.
- `EngineDrawPrograms::Epoch`: the native passes that keep programs across frames (`SkyNative`, `WaterNative`,
  `ShadowMaskNative` `s_programs`) drop their cache when it changes. It changes when a rebuild replaces a program, and at
  every call while rebuilds are in flight, so no cache holds a program that is about to be replaced.

## Evidence

Runs in `C:\Modding\CS-AB\runs` (stage tint). `tint-sky` is `native-tint-toggle` without the toggle. The configs are `tools/cs-test/configs/native-tint.toml` (three scenes,
no Effects11), `native-tint-e11.toml` (the Effects11 stage bisect) and `native-tint-toggle.toml` (the verification).

Bisect, before the fix:

- t-series, g-series, x1, tf, f-series: the gap needs Effects11. It is not in the G-buffer (albedo and normals match), the
  shared or feature constant buffers, fog, DALC, presentation, HDR or ColorPow. It is not Skylighting, SSGI,
  ViewAtmosphere, exponential height fog, Physical Sky or SSR (each toggled).
- `s1` (`tint-sky-s1`, Skylighting off, a 3000-frame settle): d3d11 B/R 0.703, native-d3d12 0.778. kMAIN: 0.658 against
  0.727.
- `m1`/`m2` (`tint-sky`): before IBL, the forward DALC luma ratio native/d3d11 is 1.00. After IBL it is +21% (G median
  116 -> 139). The sky SH in native is brighter and bluer. Per-face means of the reflection cube in `c1`:
  - d3d11: +Z [0.59 0.78 1.29], +Y [0.94 1.02 1.18]
  - native: +Z [0.43 0.75 2.35], +Y [1.84 2.43 4.31]
- `r1` (`tint-refl`, the reflection INIs): the baseline repeats the gap (d3d11 B/R 0.70, native-d3d12 0.773). Turning the
  sky out of the faces (`bReflectSky=0`) is no test in native: its cube then stops updating (below).
- `k1`/`k2`/`k3` (`tint-cubeshot`, raw cube faces with a temporary capture): native's faces peak at ~36 against ~7 in
  d3d11 (a white horizon glow), and its sky is saturated blue. In k3, Sky.hlsl wrote a flag colour in reflection faces: d3d11's
  face sky had `EFFECTS11`, native's did not. The DCLF log shows "sky: 31 programs from the manifest queued" 13 ms before
  "Post Processing Mode: Effects11".
- `cp1` (guest, DCLF capture parity): main-pass constants match. The face DirLight/DALC mismatches it shows are below.

After the fix (`native-tint-toggle`):

| run | shot | final frame R/G/B | B/R | kMAIN R/G/B | B/R |
| --- | --- | --- | --- | --- | --- |
| v2-d3d11 | day | 146.3 / 133.3 / 102.3 | 0.700 | 105.8 / 95.6 / 69.4 | 0.656 |
| v2-d3d11 | on (after off -> on) | 147.2 / 133.8 / 102.3 | 0.695 | 106.4 / 95.9 / 69.2 | 0.651 |
| v1-nd12 (`tint-sky`) | day | 145.8 / 133.0 / 103.2 | 0.708 | 105.6 / 95.4 / 69.7 | 0.660 |
| v3-nd12 | day | 145.7 / 132.9 / 103.1 | 0.708 | 105.5 / 95.3 / 69.6 | 0.660 |
| v4-nvk (`tint-sky`) | day | 145.9 / 133.1 / 103.3 | 0.708 | 105.9 / 95.6 / 69.8 | 0.659 |
| v4-guest (`tint-sky`) | day | 146.3 / 133.6 / 104.0 | 0.711 | 106.2 / 96.1 / 70.3 | 0.662 |
| v3-nd12 | on (after off -> on) | 144.5 / 132.0 / 103.4 | 0.716 | 105.6 / 95.5 / 69.7 | 0.660 |
| v3-nd12 | off | 115.4 / 108.8 / 87.4 | 0.758 | | |
| v2-d3d11 | off | 114.2 / 107.6 / 86.3 | 0.756 | | |

v3's log shows the toggle's rebuilds ("sky: 31 programs rebuild ... with the current shader defines", shadow mask 17) at
both the off and the on. Native and guest kMAIN now match d3d11 to 0.006 B/R. D3D11 is unchanged by the boot reorder (0.700,
0.656 as before).

## What is left

- The final frame's sky region still differs a little: native B/R 0.723 against d3d11 0.765 (kMAIN's sky matches: 0.755
  against 0.749), so it is post-side (adaptation or bloom over the sky), and native's is now slightly less blue there.
- A family rebuild that fails to compile is fatal at the next revision start, as a new key's build already was. A user's
  broken shader edit followed by a shader reload therefore ends the session, where pipelines keep their previous build.
- Side defects found on the way, not the tint:
  - Native ignores the `bReflectLOD*` INI settings: DCLF draws LOD into the faces regardless.
  - With `bReflectSky=0`, native never updates the reflection cube. Native leaves those faces to the engine, which never
    renders them in native.
  - Capture parity (cp1) shows the faces' DirLight and DALC constants differing from the engine's. They did not move the
    tint, but they are a parity gap.
- Native Vulkan was unstable on this stage, apart from this fix: f3 never loaded, f4 and t0/t7 lost the device, and t4 hit
  the fatal "adopted snapshot 2781 has no routed frame payload".

## Decisions

- The boot order is fixed at Effects11, not by moving DCLF's family setup later. The families must join the setup's graph
  build (`RenderGraph::Engine::PostSetup`), and a define source should be settled before any feature's
  `PostSetupResources`. Effects11 is the only `HasShaderDefine` whose answer depends on runtime state.
- Rebuilds go through the shader cache clear (`DrawcallLimitFix::ClearShaderCache`), not through an Effects11-specific
  hook. A clear is CS's signal that defines or sources may have changed, and the user's shader-define edits and the
  developer reload take the same path. Each program draws its previous build until the new one is done, so a toggle
  neither blanks the sky nor waits.
- The cube-face capture used for k1-k3 was a diagnostic and is not kept.
