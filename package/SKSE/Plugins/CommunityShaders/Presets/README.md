# Unified Presets

Drop packs under this folder as `Presets/<PackId>/`.

Metadata (`<PackId>.json` or `preset.json`) is **optional**. A classic ENB folder dropped here works as-is.

## Supported layouts

### Classic ENB drop (no metadata)

Same shape as Nexus ENB presets (e.g. NAT.ENB):

```
Presets/NAT.ENB - .../
  enbseries.ini
  enbseries/enbeffect.fx
  enblocal.ini          (optional)
  ReadMe.txt            (optional, used as description)
  Data/                 (optional game assets)
  01_LOW .../           (optional quality variants)
```

### Nested Effects11 (with or without metadata)

```
Presets/MyPack/
  MyPack.json           (optional metadata)
  effects11/            (enbseries.ini + enbseries/)
  logo.png / cover.png / gallery/
```

### CS Presets pack

Scene Manager **Export preset** writes a pack in this layout; it can sit beside `effects11/` in the same pack:

```
Presets/MyPack/
  MyPack.json                        (metadata, merged on re-export)
  InteriorOnly/MyPack_<Feature>.json
  TimeOfDay/<Period>/MyPack_<Feature>.json
  Weather/<spid>/[<Period>/]MyPack_<Feature>.json
  Locations/<formKey>/[<Period>/]MyPack_<Feature>.json
  logo.png / cover.png / gallery/
```

Only the **active** pack's scene files load. Applying another pack swaps the Scene Manager layer to it; a pack without scene files clears it. Your own Scene Manager edits stay in `SceneSettings/SceneManager.json` and always apply on top.

Export writes `version` (`MAJOR.MINOR.PATCH`), `type` (`CS` or `E11`, the pipeline the preset targets) and the transition controls `periodTransitionHours`, `locationTransitionSeconds`, `weatherTransitionScale` and `transitionEase` into the metadata alongside the display fields below. Each applies while the pack is active, unless the user has set their own on the Scene Manager page. Choosing **E11 Preset** also saves the active Effects 11 layout into `effects11/` (`enbseries.ini` + `enbseries/`) and records `effects11.path` in the manifest.

### Baseline pack (feature defaults)

A `Baseline/` folder holds feature overwrites: the same setting trees a feature saves to `SettingsUser.json`, one file per feature, named `<FeatureShortName>.json` (or `<Anything>_<FeatureShortName>.json`). Use it to ship better defaults with a modpack, for example LOD Blending values that depend on the textures. It can sit beside `effects11/` and scene files in the same pack, or stand alone with `"type": "Baseline"`.

```
Presets/MyModpack/
  MyModpack.json                     (metadata, "type": "Baseline")
  Baseline/LODBlending.json          ({ "_metadata": { "description": "..." }, "<setting>": value, ... })
  logo.png / cover.png / gallery/
```

- Baseline sits **beneath** the Scene Manager and is independent of the active pack: applying a Baseline-only pack never replaces the active Effects 11 / CS pack, and several Baseline packs can be enabled at once (the one applied last wins conflicts).
- It is not limited by the Scene Manager black/whitelists. Any setting a feature saves to `SettingsUser.json` can be set. Only per-feature files are read, so Menu, Advanced (compiler threads, log level, ...) and other global keys cannot be shipped this way; files that name an unknown feature, an unknown setting key or a value of the wrong type are skipped and reported under Feature Issues.
- Enabled Baseline packs are remembered in the `Presets` section of `SettingsUser.json` and re-applied every launch, so the values win over saved settings until the user changes a setting themselves (their change is kept as a delta; a change back to the pack's own value is not, so removing the pack later takes that setting with it). **Remove Baseline** stops applying the pack right away: the settings it set fall back to the layers beneath, and the user's own changes stay.
- Per-file `_metadata` holds `version` and `description`; `"enabled": false` keeps the file from loading.
- Files left in `CommunityShaders/Overrides/` by older versions are no longer read; move them into a pack's `Baseline/` folder.
- Author one from **Export Overwrite** (feature header or Scene Manager): tick _Save as Baseline preset pack_ and the selected settings are written to `Presets/<Mod Name>/Baseline/<Feature>.json` with a starter manifest.

## Stacking scene packs

Packs with CS Presets, form edits or an Effects 11 payload stack: applying one adds it to the enabled scene packs (`enabledScenePackIds` in the `Presets` section of `SettingsUser.json`) instead of replacing the others, and the Scene Manager, weather and location overwrites, form edits and pack-relative file paths read from every enabled pack.

- Two packs conflict when they set the same scene setting, form record, transition control or `sceneControl` entry to different values, or when both ship an Effects 11 payload, target different pipelines (CS or Effects 11), or are both shipped default packs. Baseline values never cause a conflict; their usual last-applied-wins order applies. Applying a conflicting pack asks first, then disables the packs it conflicts with.
- One enabled pack is the **active** pack: it owns the post-processing pipeline, its `sceneControl` and its metadata, and it wins pack-relative file paths. A pack declared `"type": "Baseline"` without an Effects 11 payload is pipeline-neutral: its scene files stack under any pipeline, but it never becomes the active pack or switches the pipeline.
- **Disable Preset** turns off one pack; if it was the active pack, the next enabled pack that can own the pipeline takes over.

## Default packs

`Default Physical Sky` ships with Physical Sky and `Default Post Processing` with Post Processing. At startup, the first of these whose `requiredFeatures` are all installed is applied (made active, its Baseline enabled and its `disableAtBoot` saved) the first time it becomes available, unless another preset or an Effects 11 Legacy install (`enbseries.ini` plus an `enbseries` folder) is in use. A better default replaces a lesser one in use. Each pack is applied at most once, so turning it off sticks; the packs already seen are kept as `defaultPacksSeen` in the `Presets` section of `SettingsUser.json`.

## Discovery

Packs are found under both the Data (VFS) path and the Community Shaders mod's own folder, so packs from other MO2 mods and packs created mid-session both show up. Folders starting with `_` or `.` are ignored.

## Metadata (optional, Presets packs)

When present, `<PackId>.json` can set name, author, version, description, tags, artwork paths (`logo` / `cover` / `screenshots`, relative to the pack folder), and backend paths (`effects11.path`, `backends`). `type` (`CS`, `E11` or `Baseline`) sets which group the pack is listed under; without it the group is inferred from the payloads found. Applying always loads every payload present. Without metadata the UI uses the folder name, ReadMe text, and inferred E11/CS Presets content and artwork.

`sceneControl` (feature short name to `true`) hands features Effects 11 replaces back to Community Shaders. It is the pack's default: the user's own choice for the pack is kept in `SettingsUser.json`, and the manifest is never rewritten for it.
