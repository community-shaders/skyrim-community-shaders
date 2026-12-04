# ppdof: Post Processing DoF blurs everything; settings come back after reload

Lead notes, 2026-12-04. Branch `fix/pp-dof-settings`, base `77ec79fb5`.

## 1. DoF blurs the whole screen (graph modes)

**Cause.** `ORG/ORGDoF.cpp` made the DoF setup colour and near layer in the scene format (`kMAIN_COPY`, R11G11B10F). The
near layer keeps its coverage in alpha. That format has no alpha, so coverage read 1 everywhere, and `CS_Combiner`
(`lerp(color, near.rgb, near.a)`) swapped every pixel for the half-resolution blur. D3D11 has made both layers RGBA16F
since #3171 (Physical Lens). The graph port came before that change.

**Fix.** Both graph images are RGBA16F (`kLayerFormat`), as D3D11 has them.

**Evidence.** Config `pp-dof`: pinned scene outside Honningbrew. It takes a shot with DoF off, then with DoF on at its
defaults, then at f/1.4. The table gives Laplacian variance per region; a higher number is sharper.

| run | shot | wagon (focus) | player (near) | wall | far trees |
|---|---|---|---|---|---|
| before (`CS AB rel`, native Vulkan) | on | 58 | 34 | 75 | 15 |
| before | f/1.4 | 55 | 12 | 32 | 5 |
| fixed, native Vulkan | on | 2729 | 1755 | 1991 | 360 |
| fixed, native Vulkan | f/1.4 | 2354 | 280 | 135 | 5 |
| d3d11 (reference) | on | 2704 | 1868 | 1646 | 227 |
| d3d11 | f/1.4 | 2349 | 269 | 100 | 5 |
| guest | f/1.4 | 2196 | 243 | 118 | 4 |
| native D3D12 | f/1.4 | 2478 | 257 | 139 | 5 |

With DoF off every region measures about 1500-2900 in every mode. Run names: `1204-0212*-ppdof-*-pp-dof-ppdof-dof1` and
`*ppdof-before`. The focus readback, depth linearisation and parameters were fine.

## 2. A saved setting comes back after reload

**What the lab showed.** Save, Restore Saved Settings, a restart and a game load all kept the edits: Vignette off,
DoF F-number, and DoF on then off (configs `pp-settings`, `pp-settings-boot`). All the user's paths work while the
base stays the same.

**Cause.** `State::Save` wrote only what differed from the feature's base: code defaults with the enabled Baseline
packs on top. Both default packs set Depth of Field off. So turning DoF off and saving wrote nothing. Whenever the base
changes, the choice is lost. Stages and mods built from `CS AB nfg` ship no `Presets` folder, so their base has DoF on
(the code default). The user moves between builds with and without the packs. Run `ppdof-nobase` reproduces it: the
saved file plus no Baseline pack brings DoF back on. This holds for every feature and every setting a pack sets.

**Fix.** `State::FeatureEditsToSave`: a save keeps three things at their current values: what differs from the base,
what changed since the last save or load (including a change back to the base value), and the settings the user's file
already holds. Edits the user hands back to the layers are dropped at the next save (`releasedFeatureEdits`). These are
Restore Defaults (`RestoreFeatureLayers`) and clearing edits under a pack (`DropEditsUnder`). `ReapplySettingsLayers`
keeps the same edits on top when packs change.

**Evidence.** `ppdof-settings3` (native Vulkan) and `ppdof-settings4` (guest): DoF on, save, DoF off, save. The file now
holds `"Depth of Field": {"enabled": false, "settings": {"FNumber": 2.5}}, "Vignette": {"enabled": false}`, and the
other features' sections are unchanged. `ppdof-nobase2`: that file with no Baseline pack comes up with DoF off, also
after a game load. `ppdof-restore`: Restore Defaults then save drops the Post Processing section.

**Test tools.** The cs-test step `settings` takes `save`, `load`, `restore=<feature>` and `show=<feature>`. Each runs
inside the ImGui frame, as the menu's buttons do. Configs: `pp-dof`, `pp-settings`, `pp-settings-boot`,
`pp-settings-restore`.

## What is left

- A value the user keeps equal to the base still counts as an edit in the file. `HasUserEdits` and the "edited" badge
  look only at differences from the base, so the badge does not show it. Restore Defaults still clears it.
- The settings defect was never seen through the real menu widgets. The lab drives the same calls (`cs-ui setting`, Save,
  Restore). The base change explains the symptom; if the user still sees it with packs present, get the exact steps.
