# grassfire: the tundra's orange grass draws with a flame-like texture (2026-12-03)

Lead notes for the dclf-open-defects.md entry "Tundra grass with a flame-like red and yellow texture". Branch
`fix/grass-flame-texture` from org_integration 4e9985bf6.

## Report

Lead skyflicker saw red and yellow, flame-like grass stalks in the bursts of `interp-sky`, in native, in every build it ran
(skyflicker.md, "Left"). Close to the camera, as at the start of that run, the stalks look like flames.

## Finding: not a defect

That is the grass's own diffuse texture: a tall red seed-head grass from the load order, with yellow speckles. D3D11 and guest
draw it the same way. All runs used stage `dir3` (org_integration 4e9985bf6) with no code change:

| run | what it shows |
|---|---|
| `1203-063025-dir3-d3d11-grass-fire-gf-d3d11` | the reference: the same red stalks with yellow speckles left of the tree |
| `1203-063053-dir3-native-vulkan-grass-fire-gf-nvk` | the same stalks and colours as D3D11 |
| `1203-063249-dir3-native-d3d12-grass-fire-gf-nd12` | the same as D3D11 |
| `1203-063628-dir3-guest-grass-fire-gf-guest` | the same as D3D11 |
| `1203-063155-dir3-d3d11-interp-sky-gf-d3d11` | interp-sky's close-up at burst frame 0: the "flame" stalks in D3D11 too |
| `1203-063155-dir3-guest-interp-sky-gf-guest` | the same stalks in guest |
| `1203-062653-dir3-native-vulkan-interp-sky-gf-nvk` | native, as skyflicker saw it |

The code path was checked before the runs. Native draws grass through DCLF's pulled path (RunGrass.hlsl `DCLF_PULLED`). Each
bucket's diffuse is its own `BSLightingShaderMaterialBase::diffuseTexture` view, resolved through `GpuTextures::ResolveBinding`
when the bucket binds (GrassTables.cpp `BindBucket`). Moved textures are rebound through `FollowRelocatedTextures`, and every
bucket is rebound when the binding generation changes. Because the pulled path undefines `GRASS_OPTIMIZATIONS`, the pixel stage
classifies complex (atlas) grass itself, with the same texel test as the D3D11 path. Nothing there points at another texture,
and the shots agree.

## Changes

- New config `grass-fire`: interp-sky's place, standing still, the camera pitched down onto the grass, one shot and a 4-frame
  burst. Use it to compare grass across the four modes.
- dclf-open-defects.md: the entry, under "Accepted differences" as "not a defect", so the stalks are not reported again.

## Proposed decision line

**grassfire: the tundra's flame-like grass is its real texture** ([grassfire.md](grassfire.md)). The red and yellow stalks in
interp-sky's native bursts look the same in D3D11, guest, native Vulkan and native D3D12 (`grass-fire`, stage dir3 at
4e9985bf6). No binding or texture slot defect, no change. `grass-fire` stays as the four-mode grass comparison.
