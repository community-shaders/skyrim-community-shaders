# e11-sky-blue: the graph's Effects11 chain and kMAIN's precision

Lead e11blue, 2026-12-10, branch `fix/e11-sky-blue` from 4b3d377acf. Follows `e11-sky.md`, "Left": after decision 500 graph
modes' kMAIN sky was still about 0.9% brighter in red and green and 2.2% in blue than D3D11's, in native-vulkan, native-d3d12
and guest, and post-processing carried it into the final frame.

## Cause

The `@main` shot is kMAIN as the frame leaves it. Under Effects11 that is not the sky as drawn: FX11 (`ExecuteEffects`) copies
the tonemap's input into kMAIN, colour corrects it there in place, and its effects read kMAIN as TextureOriginal. kMAIN is
R11G11B10_FLOAT (logged: view format 26), so the copy and the correction's store each round to a 6-bit mantissa in red and
green and a 5-bit one in blue. The ORG chain (`ORGFxRuntime`) did the same work in its own `Original`, an R16G16B16A16 texture,
and copied the result into kMAIN once at the end. It kept the precision D3D11 loses, so its kMAIN and everything that reads
Original (bloom, lens, adaptation, enbeffect) came out brighter, more in blue, whose mantissa is one bit shorter. The gap tracks
a rounding step: it is a fixed fraction per channel, larger where the sky is brighter (toward the horizon), and zero where
both modes clip (the sun and moon discs, the "darker spot" of the difference image).

## How it was found

Decisions, in order (the user was away):

1. Per-feature bisect (`e11-sky-bisect`, kept in the session scratchpad, not committed): from `e11-sky`'s `away` view with the
   rays off, Physical Sky, its volumetric clouds, Atmosphere and Fog, Exponential Height Fog, Sky Sync and Effects11's
   procedural sun turned off one at a time. The gap stayed at +0.7 / +0.9 / +3.1 in every shot (runs `bs-d11`, `bs-nvk`). Physical
   Sky changes nothing here: the sky is the vanilla gradient graded by Effects11.
2. A log in `Effects11::OnSkyUpdateColors` (temporary): the grading factors (GradientIntensity 3.440, desaturation 0.206, the
   top/middle/horizon intensities and curves), the graded upper/lower/horizon colours and the engine's BlendColor globals are
   identical to five decimals in D3D11 and native-vulkan, and so is native's ticket copy (`SkyGlobals::Take`, VParams 0.8333).
3. The sky's dither zeroed in `Sky.hlsl` (temporary): gap unchanged.
4. The sky dome's pixel shader forced to a constant opaque colour (temporary): the gap stayed, with the same per-channel shape.
   So it comes after the sky draws, and `@main` turned out to be the colour-corrected kMAIN.
5. `Original` made R11G11B10 by hand (temporary): the gap went to within 0.2 in every shot. The committed change does this
   from kMAIN's format.

The per-layer kMAIN shots the defect entry asked for are not possible under Effects11: kMAIN holds the chain's result at the
frame's end, so the layer isolation was done with feature toggles and shader overrides instead.

## Change

`ORGFxRuntime`: Original takes kMAIN's view format (`MainFormat`, R16G16B16A16 when kMAIN is unknown), through a spec format of
UNKNOWN that `FormatOf` resolves. The input copy, the depth of field result's copy back into Original and the copy into kMAIN
follow it: a plain copy when the formats match, a draw otherwise, as FX11's `CopyToTarget` does. D3D11 is unchanged.

## Evidence

`e11-sky`, kMAIN sky mask (b > 1.3 r, b > 60, b > 1.1 g), `day-main` mean R / G / B:

| mode | before (e11sky's `v-*`) | after (`v-*`) |
| --- | --- | --- |
| d3d11 | 69.2 / 88.3 / 131.9 | 69.5 / 88.6 / 132.0 |
| native-vulkan | 69.6 / 89.0 / 135.0 | 69.0 / 88.1 / 131.7 |
| native-d3d12 | 69.6 / 88.9 / 134.8 | 68.9 / 88.0 / 131.6 |
| guest | 69.8 / 89.1 / 134.6 | 69.2 / 88.3 / 131.8 |

On the common mask against the same session's d3d11, the graph modes now differ by -0.4 to +0.1 per channel in `day-main`,
`away-main` and `norays-main` (before: +0.6 / +0.8 / +3.1 to +0.8 / +1.0 / +3.6). Final frame sky R/B against d3d11 (0.510 /
0.605 / 0.543 for `day` / `away` / `norays`): native-vulkan 0.509 / 0.605 / 0.543, native-d3d12 0.510 / 0.605 / 0.543, guest
0.515 / 0.605 / 0.542 (before, native-vulkan: 0.500 / 0.596 / 0.536). The logs carry no new error lines.

## Left

- Nothing of this defect. The `day` shots differ a little in framing between modes (geometry edges in the difference image),
  so compare sky regions, not whole frames.
- Effects11's HDR display path was not run. With HDR Display kMAIN may be R16G16B16A16, and Original follows it.

## Checks

- `native-vulkan+effects11` (`fx`): passed; the chain across bloom and adaptation toggles, a window resize, a shader cache clear
  and the rays, with Original in kMAIN's format.
- `native-vulkan+quick`: passed. `guest+quick` and `native-d3d12+quick` (twice) fail their reference shots (guest: 37 tiles,
  reference run 1130; d3d12: mean lightness 179-182 against 159). These runs are in Post Processing mode with no ENB files, so
  the FX chain never runs (`ChainInputsFor` finds no enbeffect.fx) and this change cannot reach them. A baseline d3d12 quick
  on the `precip` stage timed out at the loading screen, so it was not compared.

## Runs

`C:\Modding\CS-AB\runs`, stage `e11blue` (DLL sha256 d481c8587348): bisect `1210-180218-e11blue-native-vulkan-e11-sky-bisect-bs-nvk`,
`1210-180352-e11blue-d3d11-e11-sky-bisect-bs-d11`; verification `1210-182136-e11blue-native-vulkan-e11-sky-v-nvk`,
`1210-182136-e11blue-native-d3d12-e11-sky-v-nd12`, `1210-182239-e11blue-guest-e11-sky-v-guest`, `1210-182300-e11blue-d3d11-e11-sky-v-d11`;
checks `1210-182507-e11blue-native-vulkan-effects11-fx`, `1210-182420-e11blue-native-vulkan-quick-q`, `1210-182420-e11blue-guest-quick-q`,
`1210-182501-e11blue-native-d3d12-quick-q`, `1210-182609-e11blue-native-d3d12-quick-q2`. The diagnostic runs were deleted. The
temporary diagnostics (the grading and ticket logs, the R11G11B10 experiment) are in the
session scratchpad (`e11blue/diag.diff`), with the bisect config (`e11blue/e11-sky-bisect.toml`).
