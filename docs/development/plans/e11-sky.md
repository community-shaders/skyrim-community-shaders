# e11-sky: Effects11's volumetric rays and the native sky

Lead e11sky, 2026-12-10, branch `fix/e11-sky` from 3044672507. Follows `reflect-gaps.md`, item 4.

## Cause

With NAT 3.1.1C and Effects11, native's kMAIN sky was brighter and bluer than D3D11's (camera at the sky, 8-bit linear:
93.0 / 121.4 / 179.0 against 69.1 / 88.2 / 131.7). A bisect with cumulative Effects11 toggles (`e11-sky` view `away`, runs
`b2-d11`, `b2-nvk`) put the whole gap on the volumetric rays: with them off both modes sit at about 83 / 104 / 150, and the
rays add +10 / 11 / 10 in D3D11 but +37 / 49 / 63 in native. Their constants (sky colour 4.20 / 4.53 / 5.11, amount, intensity
0.02, density, samples, sun) logged identical in both modes.

The difference is `ENABLE_LL`. Linear Lighting drops it while an Effects11 preset is active
(`IsLinearLightingActive`), but `presetActive` settled in `Effects11::SetupResources`, after the render graph's engine setup and
most features had resolved their programs' common defines. The rays' graph programs (`ORGSunRays`) resolved theirs at setup
with LL still on, so `ApplyVolumetricRaysPS` ran `ColorManagement::SRGBToWorking` on the horizon colour (values 4-5) and lit the
rays far brighter and bluer. D3D11 compiles the rays lazily, after the preset settled, so it never saw `ENABLE_LL`. A
diagnostic in `WithCommonDefines` (`r2-nvk`) showed about 40 other ORG programs resolving `ENABLE_LL` the same way at setup (SSGI,
DCLF's portal atlas and layer gather, Dynamic Cubemaps, fake reflections, shadow downsample, blurs). `RefreshDefines` does not
cover this: it follows `State`'s defines revision, and a feature's common defines are not part of it.

## Changes

- `Effects11::SetupPreset` (new) discovers presets, applies the pack's preset, initialises the effect manager and settles
  `presetActive`. `State::Setup` calls it right after `RenderGraphRuntime::Initialize`, before the engine setup and every
  feature's `SetupResources`, so every program resolved at setup sees the settled defines. `SetupResources` now only sets up the
  rays.
- `ORGSunRays` keeps its resolved program descriptions in a mutex-guarded slot. `Effects11::ClearShaderCache` resolves them
  again (`ORGSunRays::ResolveDefines`) before it counts the clear, so a preset turned on or off at runtime rebuilds the rays
  with the new defines.
- `tools/cs-test/configs/e11-sky.toml`: reflect-post's scene with `@main` shots looking up (`day`), level (`away`) and with
  the volumetric rays off (`norays`).

## Evidence

kMAIN sky (`@main`, 8-bit linear, mask b > 1.3 r, b > 60, b > 1.1 g), mean R / G / B:

| shot | d3d11 | native-vulkan | native-d3d12 | guest |
| --- | --- | --- | --- | --- |
| `day-main` | 69.2 / 88.3 / 131.9 | 69.6 / 89.0 / 135.0 | 69.6 / 88.9 / 134.8 | 69.8 / 89.1 / 134.6 |
| `away-main` | 95.0 / 116.6 / 160.2 | 95.4 / 117.2 / 163.4 | 95.2 / 117.0 / 163.1 | 95.7 / 117.5 / 163.8 |
| `norays-main` | 84.8 / 105.5 / 149.8 | 84.9 / 105.8 / 152.4 | 85.0 / 105.9 / 152.4 | 85.2 / 106.1 / 152.7 |
| `day` final, R/B | 0.522 | 0.503 | 0.505 | 0.506 |

Runs `v-d11`, `v-nvk`, `v-nd12`, `v-guest` (stage `e11sky`, DLL sha256 5310a4e2d065).

Before the fix: `day-main` native-vulkan 93.0 / 121.4 / 179.0, `away-main` 120.5 / 153.2 / 214.5. The final frame's sky R/B
was 0.611 against 0.489 (`reflect-gaps.md`).

`r3-nvk` (with a `WithCommonDefines` diagnostic, since removed) logged no program resolving `ENABLE_LL`, and Effects11's
preset line before the first ORG program setup.

## Left

- Graph modes keep a residual of about +3 in B (about 2%, larger toward the horizon) in every shot, with the rays on or off,
  so it is not the rays. Its difference image is a near uniform bluish offset with a darker spot at the sun and moon and a
  brighter cloud wisp. Settling the preset early did not change it. Candidates: the sky or cloud draws' own constants under
  Effects11, or the moon and sun disc.
- In D3D11 turning `EnableSunRays` off lowered the sky by about 1.8 / 1.9 / 1.3; in native before the fix it changed nothing.
  Not rechecked after the fix.
- Other feature common defines that read runtime state can still freeze in programs resolved at setup; only `State`'s defines
  revision triggers a rebuild.

## Runs

In `C:\Modding\CS-AB\runs`, stage `e11sky`: `1210-151554-e11sky-d3d11-e11-sky-bisect-b2-d11`,
`1210-151818-e11sky-native-vulkan-e11-sky-bisect-b2-nvk` (bisect), `1210-153524-e11sky-native-vulkan-e11-sky-r2-nvk`,
`1210-153853-e11sky-native-vulkan-e11-sky-r3-nvk` (define diagnostic), `1210-154504-e11sky-d3d11-e11-sky-v-d11`,
`1210-154406-e11sky-native-vulkan-e11-sky-v-nvk`, `1210-154510-e11sky-native-d3d12-e11-sky-v-nd12`,
`1210-154604-e11sky-guest-e11-sky-v-guest` (verification).
