# Volumetric Fire packs

Volumetric Fire ships as a renderer only. What it draws comes from a **fire pack**: a folder of data installed like any
other mod, under `Data\Shaders\VolumetricFire\`. With no pack installed, the feature does nothing and costs nothing: it
scans no references, listens to no events and allocates no targets.

A pack can contain:

| File                                         | What it is                                                                      | Required                         |
| -------------------------------------------- | ------------------------------------------------------------------------------- | -------------------------------- |
| `<Kind>\<Kind>.json` (+ `frame_000.dds` ...) | a **fire kind**: a baked, looping 3D fire, or the translated kind               | at least one kind                |
| `FireMeshes.json`                            | the **mesh table**: where each fire mesh's volumes go and which fire draws them | no (unlisted fires are measured) |
| `Detection.ini`                              | which effect shapes count as flames                                             | no (built-in rules)              |

Several packs can be installed side by side, each in its own folder under `Packs\` with a priority (see
[Several packs](#several-packs)); small changes go in a drop-in file (`<Name>_VFIRE.ini` or `_VFIRE.json` in `Data\`), and
other SKSE plugins can send rows. Everything is merged once, when the game loads. `Detection.ini` stays a single file.

Check a pack before you publish it:

```
python tools/validate-volumetric-fire-pack.py "path\to\MyPack\Shaders\VolumetricFire"
```

Point it at `Data` (or a folder holding `Shaders\VolumetricFire` and drop-in files) to check every pack, the
drop-ins and the merge together. It reports every problem the game would log (and the game never crashes on them: a bad row, kind or key is logged once in
`CommunityShaders.log` with `[VolumetricFire]` and skipped, the rest of the pack still loads). A minimal working pack is in
[`example-pack/`](./example-pack/).

## How a fire is drawn

1. A reference's 3D loads. Its effect-shader shapes are checked against the detection rules; if it has flame cards it is
   a fire (actors, weapons and magic are never fires).
2. Its row is looked up in `FireMeshes.json` (see _Matching_). The row gives the volumes in the mesh's own space; the
   reference's transform (position, turn, scale) places them once. A fire with no row is measured from its flame cards (with a baked kind:
   when only the translated kind is installed, a fire with no row keeps its mesh flames).
3. Each frame the nearest fires within **Max Distance** (torches: **Torch Distance**) are drawn, up to **Max Fires**,
   **Max Volumes** and **Max Torches**. A drawn fire keeps its place until another is clearly nearer for a while, so
   nothing swaps while you stand or walk. Their flame cards are hidden while the volume draws; every other fire keeps its
   mesh flames.
4. A volume is ray-marched against the scene depth (half resolution by default) and blended into the HDR scene before
   post-processing.

## Fire kinds

A kind is a folder `Data\Shaders\VolumetricFire\<Kind>\` holding `<Kind>.json`. Kinds are read once at start, in folder
name order. A kind's frames are loaded on a worker thread the first time a fire of that kind is in range, and released
after 30 seconds (and at least 600 frames) with none in range (the debug section of the feature shows what is resident).

### Baked kind

A looping simulation: `frames` BC1 3D textures `frame_000.dds`, `frame_001.dds` ..., each with mips. Channels:
`r` = temperature (0..1 of the gradient), `g` = sqrt(flames / flamePeak), `b` = sqrt(smoke density / densityPeak). The
shader blends neighbouring frames, so a loop of 60-120 frames at 30 fps is smooth.

| Key                            | Default       | Meaning                                                                                                  |
| ------------------------------ | ------------- | -------------------------------------------------------------------------------------------------------- |
| `format`                       | 1             | **must be 2** (BC1 frames, blended); anything else is skipped with a warning                             |
| `frames`                       | -             | frame count (1..4096); `frame_000.dds` must exist                                                        |
| `fps`                          | 60            | playback rate (1..240)                                                                                   |
| `resolution`                   | [64,64,128]   | voxels x, y, z                                                                                           |
| `voxelCm`                      | 1             | the source voxel size in cm: the look's per-cm values are per source cm                                  |
| `sizeUnits`                    | [220,220,370] | the box at scale 1 (game units)                                                                          |
| `originUnits`                  | [0,0,0]       | the box's bottom-centre offset from the anchor at scale 1                                                |
| `flameBase`, `flameTop`        | 0, 0.45       | where the visible flames sit in the box (0..1 of its height): rows size this band                        |
| `flamePeak`, `densityPeak`     | 1             | the values the channels were normalised by                                                               |
| `small`                        | false         | a torch-sized kind: its own distance and budget, marched at Low                                          |
| `refFlameHeight`               | 33            | small kinds: the visible flame height at scale 1 (for measured torches)                                  |
| `line`                         | false         | a piece of a line of fire, tiled along long hearths                                                      |
| `refWidth`                     | 40            | line kinds: the flames' width at scale 1                                                                 |
| `refFlameRadius`, `anchorDrop` | 50, 0.8       | measured fires: the card bound radius that maps to scale 1, and how far below the cards the flames start |
| `plainLook`                    | false         | draw the kind with its own math only: no top fade, cool tint, hot core or card tint                      |
| `look`                         |               | the shading, below                                                                                       |

`look` (all optional, numbers; the defaults suit a campfire):

| Key                                                  | Default             | Meaning                                                                                                                             |
| ---------------------------------------------------- | ------------------- | ----------------------------------------------------------------------------------------------------------------------------------- |
| `Gradient`                                           | dark red -> orange  | up to 16 stops `[t, r, g, b]`, t 0..1 of temperature, colour in sRGB 0..255                                                         |
| `Emission`                                           | 1.5                 | the flames' light                                                                                                                   |
| `Intensity`                                          | 1.0                 | a further gain (times the user's **Intensity**)                                                                                     |
| `FlameGain`                                          | 1.1                 | scales the flame channel before shaping                                                                                             |
| `ShapePow`                                           | 2.2                 | emission = flames ^ ShapePow: higher = thinner, sharper tongues                                                                     |
| `RemapRamp`, `GradEnd`                               | 1, 1                | temperature ^ RemapRamp x GradEnd picks the gradient colour                                                                         |
| `SharpFlames`, `SharpTemp`, `SharpSmoke`, `SharpMip` | 2, 0, 1.5, 2        | detail sharpening against a coarser mip (SharpMip mips up, 0..8)                                                                    |
| `FlameAbsorb`                                        | 0                   | how much the flames hide what is behind them (times **Flame Opacity**)                                                              |
| `CoolAbsorb`, `CoolLo`, `CoolHi`                     | 0, 0.05, 0.35       | extra absorption in the cooler flame (temperature below CoolLo..CoolHi): dark tongues against a bright sky (times **Dark Shading**) |
| `SmokeAbsorb`, `SmokeAlbedo`, `SmokeAmbient`         | 0.35, 0.25, 0.3     | the smoke: density, how much light it scatters, its ambient light                                                                   |
| `SmokeClear`                                         | 2                   | thins the smoke where the flames are                                                                                                |
| `ScatterGain`, `ScatterColour`, `ScatterMip`         | 6, [1,0.42,0.12], 4 | the flames lighting the smoke: strength, colour (linear), blur mip (0..8)                                                           |
| `ShadowDensity`, `ShadowSteps`, `ShadowVox`          | 1, 3, 12            | the smoke's self-shadow: strength, taps (0..8), tap spacing in voxels                                                               |
| `Yellow`, `YellowLo`, `YellowHi`                     | 0.6, 0.2, 0.45      | lifts green toward yellow in the hot band YellowLo..YellowHi                                                                        |
| `CoreKnee`                                           | 3                   | soft compression of the brightest light                                                                                             |

`StepVox` and `MaxSteps` are set by the **Quality** setting and ignored in a pack.

More `look` keys (all optional; leaving one out leaves the kind exactly as baked, at no cost):

| Key                                 | Default                        | Meaning                                                                                                                                                                                                                          |
| ----------------------------------- | ------------------------------ | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `Highlight`                         | the user's **Highlight Limit** | this kind's highlight roll-off: the brightest channel is compressed softly toward it, and the more a pixel is compressed the more it is graded toward white (orange, yellow, then a little white; never a clip). 0 = no roll-off |
| `Softness`                          | 0                              | 0..1: thin edges and tips fade out softly (the sharpening eases off where the flame is thin, and the emission's shaping power eases toward 1 up the box) instead of ending as cut-out tongues                                    |
| `Colour`                            | `gradient`                     | colour by temperature: `gradient` (the `Gradient` ramp) or `blackbody` (Planck's hue at the voxel's temperature; the brightness stays the flames')                                                                               |
| `BlackbodyKelvin`                   | [800, 2400]                    | `blackbody`: the Kelvin at temperature 0 and 1 of the temperature channel                                                                                                                                                        |
| `GradientShare`                     | 0                              | `blackbody`: how much of the gradient's colour is kept (0..1)                                                                                                                                                                    |
| `Turbulence`                        | 0                              | tip motion: how far (in voxels, 0..16) animated noise displaces the flames; 0 = none                                                                                                                                             |
| `TurbulenceScale`                   | 8                              | the noise's cell size in voxels (larger = broader swirls)                                                                                                                                                                        |
| `TurbulenceSpeed`                   | 0.6                            | noise cells per second it rises (no velocity channel), or the flow's speed along the velocity                                                                                                                                    |
| `TurbulenceStart`, `TurbulenceFull` | 0.25, 0.7                      | the box heights (0..1) where it starts and where it is full: it acts on the tips, not the base                                                                                                                                   |
| `TurbulenceOctave`                  | false                          | a second, finer noise octave (about 1.6x the cost of the turbulence)                                                                                                                                                             |
| `FlowPeriod`                        | 1.5                            | seconds: with a velocity channel the detail is carried along the velocity in two phases half a period apart, crossfaded, so it flows with the fire and never stretches or jumps                                                  |
| `FuelGlow`                          | 0                              | unburnt fuel (the aux channel's alpha) glows where it is hot                                                                                                                                                                     |
| `ColourMix`                         | 1                              | how much a colour channel replaces the gradient colour                                                                                                                                                                           |

### Optional channels (EmberGen's other grids)

A baked kind can carry more than the three channels in `frame_###.dds`. Each is a 3D DDS per frame, the same count as the
frames, in the kind's folder; any format and resolution DirectXTex loads (BC1 / BC7 / RGBA8; a quarter of the main
resolution is plenty for velocity). Declare it in the kind's json; a declared channel with any of its files missing or not a 3D
texture is dropped whole with a warning, and the fire still draws from its frames.

| Files            | Declared by                                | Channels                                                                                                              | Used for                                                                             |
| ---------------- | ------------------------------------------ | --------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------ |
| `aux_###.dds`    | `"aux": true`, `"velocityMax": <voxels/s>` | rgb = velocity x, y, z (0.5 = still, 0 / 1 = -/+ `velocityMax` voxels of the main volume per second), a = fuel (0..1) | the tip turbulence follows the fire's motion; `FuelGlow`                             |
| `colour_###.dds` | `"colour": true`                           | rgb = colour                                                                                                          | EmberGen's coloured smoke, or any RGB emission grid, over the gradient (`ColourMix`) |

What EmberGen's VDB export writes and where it goes:

| EmberGen grid                                         | Pack                 | Notes                                                                                                                      |
| ----------------------------------------------------- | -------------------- | -------------------------------------------------------------------------------------------------------------------------- |
| Density (smoke)                                       | `frame` b            | sqrt(density / densityPeak)                                                                                                |
| Flames                                                | `frame` g            | sqrt(flames / flamePeak); the flames' emission and shape                                                                   |
| Temperature                                           | `frame` r            | remapped 0..1 between the bake's low and high temperature; picks the gradient colour or the blackbody Kelvin               |
| Velocity                                              | `aux` rgb            | tick **Velocity** in the Export VDB node's channels (not on by default)                                                    |
| Fuel                                                  | `aux` a              | tick **Fuel**                                                                                                              |
| Coloured smoke (simulation mode)                      | `colour` rgb         | in that mode EmberGen writes red, green and blue in the Temperature, Fuel and Flames grids: bake those three into `colour` |
| Shading: gradients, colour ramps, blackbody, emission | the kind's `look`    | EmberGen keeps shading out of the VDB; copy its gradient stops into `Gradient`, or use `Colour: blackbody`                 |
| Volume Processing (sharpen, post modulation)          | baked into the grids | as EmberGen exported them                                                                                                  |

Turbulence and simulation detail that EmberGen bakes (vorticity, its turbulence and noise nodes) are already in the grids;
the renderer's `Turbulence` adds motion at draw time on top, mostly at the tips. Its cost is a noise lookup and one more
volume sample per step in the tip band only (two lookups with a velocity channel); measure it with the feature's profiler
pass `VolumetricFire`.

The data pack's `tools/bake_volume.py` (frames), `tools/pack_dds.py` and `tools/bake_aux.py` (the aux channel; it can
also estimate a velocity from the flames when an export has no velocity grid) produce these files.

### Translated kind

A kind whose json has `"translated": true` has no frames. A fire whose row has a `look` (below) is drawn as **its own
flame card made volumetric**: the card's texture and palette, which the game already has loaded, are extruded toward the
camera inside a round, tapering envelope, so each fire keeps its own flame (vanilla, or any texture mod's).

```json
{
    "translated": true,
    "look": { "Emission": 2.2, "Absorb": 1.6, "CoolAbsorb": 2.0, "Taper": 0.65, "SecondLayer": 0.3 }
}
```

| Key           | Default | Meaning                                                                                 |
| ------------- | ------- | --------------------------------------------------------------------------------------- |
| `Emission`    | 2.2     | the light (times the user's **Intensity** / 0.19)                                       |
| `Absorb`      | 1.6     | how much the flame hides what is behind it (times **Flame Opacity**)                    |
| `CoolAbsorb`  | 2.0     | extra absorption where the palette is dark (times **Flame Opacity** x **Dark Shading**) |
| `Taper`       | 0.65    | how much narrower the envelope is at the top (0..0.9)                                   |
| `SecondLayer` | 0.3     | the weight of a row's second card (a haze or glow layer)                                |

The user's **Each Fire's Own Flame** setting turns the translated kind off; every fire then uses a baked kind (with no
baked kind installed, the fires keep their mesh flames).

## FireMeshes.json

```json
{
    "format": 1,
    "meshes": {
        "clutter\\woodfires\\campfire01burning.nif": [
            { "fire": "defaultfire", "volumes": [{ "offset": [0, 0, 8], "size": [60, 60, 70] }] }
        ]
    },
    "references": {
        "Skyrim.esm|0dcc1f": { "suppress": true }
    }
}
```

- `format`: the table format, 1. A newer number is read for the keys this build knows, with a warning.
- `meshes`: model path (as the base form names it, relative to `meshes\`, any case, `/` or `\`) -> a row or an array of
  rows (variants of the mesh, told apart by `signature`).
- `references`: `"Plugin.esp|formid"` -> one row for that reference only. The FormID is written without its load-order
  byte (`Skyrim.esm|0dcc1f`, `0x` allowed); for a light plugin (ESL or ESL-flagged) the last three digits
  (`MyMod.esp|801`). A key whose plugin is not loaded is logged once and unused.
- `bases`: `"Plugin.esp|formid"` of a base object (a static, light or activator) -> a row for every reference of it.
- `keywords`: a keyword's editor ID -> a row for every reference whose base object has that keyword.
- `editorids`: a base object's editor ID -> a row for every reference of it (needs the base's editor ID loaded, e.g.
  by powerofthree's Tweaks; otherwise use `bases`).
- `name`, `priority`, `patch`: only in drop-ins and plugin messages (below); a pack sets its priority in its manifest.
- Keys the reader does not know (`note`, `source`, `comment` ...) are ignored: use them for your own notes.

### Matching

For a reference, the most specific key that has a row wins, in this order:

1. its reference row (`references`);
2. its base object's row (`bases`);
3. its base object's editor ID (`editorids`);
4. a keyword on its base object (`keywords`);
5. its mesh path's row whose `signature` matches the loaded 3D's;
6. its mesh path's row with no `signature`;
7. for PGPatcher's copies (`_pgpatcher_dups\<n>\<path>`), the original path's rows (5, 6).

Within one key, the row with the highest priority wins (see [Several packs](#several-packs)). A row with `cells` only
counts in those cells or worldspaces; when it does not apply, the next row or key is tried. With no row at all, the fire
is measured from its flame cards (this needs a baked kind installed; with only a translated kind it keeps its mesh
flames) and logged once: `no FireMeshes.json row for '<path>' (signature xxxxxxxx)`, which is
the line to copy into the table.

The base object and model are read from the reference as the game has it **now**, when its 3D loads, not from the
plugin that placed it. So Base Object Swapper and SkyPatcher work: a swapped base or model gets its own row (by its base
key or its mesh path), and a reference whose base is swapped after it was first seen is classified again. Keyword
Item Distributor and Spell Perk Item Distributor do not apply: they distribute to items and actors, not to the
statics, lights and activators fires are made of. A plugin that adds a keyword to a fire's base object at load (any
record patcher) is seen by `keywords` rows.

`signature` is 8 hex digits: an FNV-1a hash of the sorted names of every geometry in the loaded 3D. A texture or mesh
replacer that renames or adds shapes gets a new signature, so a row can be written for it alone; the game log prints each
fire's signature.

### A row

| Key         | Default       | Meaning                                                                                                                                              |
| ----------- | ------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------- |
| `signature` | any           | the mesh variant (above)                                                                                                                             |
| `fire`      | `translated`  | `translated`: the mesh's own flame from `look` (when the translated kind is installed and the card is on the mesh); `defaultfire`: a baked kind      |
| `kind`      | first fitting | the baked kind by name (folder name): used for `defaultfire`, and when the translated look cannot draw                                               |
| `volumes`   | []            | the volumes, below                                                                                                                                   |
| `measure`   | false         | place the volume in game from the mesh's own flame card (torches: their card moves with the mesh variant); `kind` names the kind it is measured with |
| `suppress`  | false         | draw nothing and hide this fire's flames while fires are drawn: another reference on the same spot draws it                                          |
| `look`      | none          | the translated look, below                                                                                                                           |
| `gain`      | 1             | every volume's brightness x this (0..8)                                                                                                              |
| `cells`     | anywhere      | only in these cells or worldspaces (editor IDs, e.g. `["WhiterunDragonsreach", "Tamriel"]`)                                                          |
| `patch`     | false         | a patch row: changes only the keys it sets on the row that wins (drop-ins and plugin messages default to `true`)                                     |
| `anchor`    | `table`       | `table`: the volumes as written; `fuel`: placed on the logs found in the loaded 3D (see [Fuel anchor](#fuel-anchor))                                 |
| `fuelNames` | Detection.ini | the fuel shape names for `anchor: fuel` (lower-case substrings), instead of `[Detection] FuelNames`                                                  |
| `blend`     | 0.3           | `anchor: fuel`: the smooth union's width merging the copies into one fire (0..2; 0 = the densest copy)                                               |

Volume (in the mesh's own space, before the reference's scale; up to 12 per row: a long hearth is several copies):

| Key      | Default | Meaning                                                                                                                                                                             |
| -------- | ------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `offset` | [0,0,0] | the flames' bottom centre                                                                                                                                                           |
| `size`   | -       | `[w, d, h]` of the visible flames; `h` > 0 required. A baked kind keeps its own proportions (h sizes its flame band); the translated look is `h` tall and `max(h x aspect, w)` wide |
| `yaw`    | 0       | degrees about the mesh's z                                                                                                                                                          |
| `gain`   | 1       | this volume's brightness (0..8)                                                                                                                                                     |
| `phase`  | 0       | seconds into the loop: copies side by side should differ                                                                                                                            |

A volume larger than 2048 units or with no height is skipped with a warning.

### The translated look

`look` describes the mesh's main flame card, read offline from the NIF (the data pack's `tools/translate_look.py` does
it); `look.second` optionally describes a second card drawn into the same volume at `SecondLayer` weight.

| Key            | Meaning                                                                                                                                                                                                                                                               |
| -------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `tex`, `pal`   | the card's source texture and palette (greyscale-to-palette) texture paths, as the material names them; both required. The textures are found on the loaded mesh by these names; if the card is not there (another mod's mesh), the fire falls back to its baked kind |
| `u`, `v`       | `[from, to]`: the texture window one card shows                                                                                                                                                                                                                       |
| `period`       | seconds per loop of the V scroll (negative: the other way)                                                                                                                                                                                                            |
| `alpha`, `red` | vertex alpha and red at 0, 1/3, 2/3 and 1 of the card's height                                                                                                                                                                                                        |
| `aspect`       | the card's width over its height (0.2..3)                                                                                                                                                                                                                             |
| `mult`         | the material's emissive multiple                                                                                                                                                                                                                                      |
| `base`         | the material's base colour `[r, g, b, a]`: red picks the palette's colour row, alpha its alpha row                                                                                                                                                                    |
| `source`       | `particles`: a 4 x 2 particle atlas played tile by tile                                                                                                                                                                                                               |

The translated look suits fires drawn with **card** flames (a scrolling flame strip). Fires whose flames are **particle
emitters** (many vanilla campfires) have no single card to extrude: give them `"fire": "defaultfire"`.

## Several packs

Each pack is a folder under `Data\Shaders\VolumetricFire\Packs\` with a `manifest.json`, its kinds and its
`FireMeshes.json`:

```
Data\Shaders\VolumetricFire\Packs\EmbersCampfires\manifest.json
Data\Shaders\VolumetricFire\Packs\EmbersCampfires\FireMeshes.json
Data\Shaders\VolumetricFire\Packs\EmbersCampfires\Campfire\Campfire.json, frame_000.dds ...
```

```json
{ "name": "Embers Campfires", "version": "1.2.0", "format": 1, "priority": 20, "anchor": "table" }
```

| Key        | Default         | Meaning                                                                                          |
| ---------- | --------------- | ------------------------------------------------------------------------------------------------ |
| `name`     | the folder name | shown in the log                                                                                 |
| `version`  | ""              | shown in the log                                                                                 |
| `format`   | 1               | the table format; a newer number is read with a warning                                          |
| `priority` | 0               | higher wins                                                                                      |
| `anchor`   | `table`         | the default `anchor` for this pack's rows (`fuel`: [Fuel anchor](#fuel-anchor)); a row overrides |
| `blend`    | 0.3             | the default `blend` for this pack's fuel-anchored rows; a row overrides                          |

A pack with no manifest is named after its folder at priority 0. The files directly in `Data\Shaders\VolumetricFire\`
(the single-pack layout) are the pack `(default)` at priority 0.

**Rows.** Rows are merged by key (the same mesh path and signature, the same reference, base, keyword or editor ID).
For one key, the row with the highest priority wins whole; on equal priority, the pack whose name sorts last wins (so
the result never depends on the order the file system lists folders). Other keys are not affected: a pack that rows
only campfires leaves every other fire to the packs below it.

**Kinds.** Kinds are named by their folder. Two packs with a kind of the same name: the higher priority pack's kind is
used (same tie rule). A row names a kind by name, so a pack can use another pack's kind.

**The log.** Each pack is listed once at load (`pack 'Embers Campfires' 1.2.0 (folder EmbersCampfires): priority 20`),
and each fire once, with the pack whose row won and the rows it beat:
`fire 0001A2B3: row from pack 'Embers Campfires' (priority 20) over 'Vanilla Fires' (10); patched by ...`.

### Example: two packs over one campfire

[`example-multipack/`](./example-multipack/) is this example, laid out as `Data`: `Packs\WideCampfire` (priority 10)
rows `clutter\woodfires\campfire01burning.nif` with one volume 40 high; `Packs\TallCampfire` (priority 20) rows the
same mesh with one volume 120 high. Both draw the baked `Campfire` kind, which keeps its own proportions (`h` scales the
whole flame; `w` and `d` are not used), so every vanilla campfire is drawn three times larger, not narrower; the log says
`row from pack 'Tall Campfire' (priority 20) over 'Wide Campfire' (10), '(default)' (0)`. Swap the two priorities and
restart: the campfires are small again. Fires only one pack rows are drawn from it either way. Another shape, rather
than another size, needs a kind baked in that shape. The folder also holds
`Packs\FuelAnchor` (a fuel-anchored row for `campfire01landburning.nif`) and `ThroneBraziers_VFIRE.ini` (a drop-in that
suppresses `effects\fxfirewithembers01_lite.nif`). Its rows name the kind `Campfire`, which another pack installs:
validate it together with that pack (copy both into one `Data` folder) to see the merge report.

## Drop-in files

A drop-in is one file in `Data\` (beside the plugins) whose name ends in `_VFIRE.ini` or `_VFIRE.json`, read in name
order after the packs. It is a layer of changes with its own priority (default 1000, above any pack that does not set
more) and its rows are **patches** by default: they change only the keys they set on the row that wins. A drop-in can
suppress a fire, retune its brightness, switch it to another kind or limit a row to some cells, without copying a pack's
row.

`MyTweaks_VFIRE.ini`:

```ini
[General]
Name = My tweaks
Priority = 1000
; false: the rows are full rows that compete with the packs' rows by priority
Patch = true

[Rows]
; <key type>:<key> = fire:..., kind:..., gain:..., suppress, measure, cells:A;B
mesh:effects\fxfirewithembers01_lite.nif = suppress
base:Skyrim.esm|0dcc1f = gain:0.8
keyword:MyFireKeyword = fire:defaultfire, kind:Campfire
editorid:CampfireBurning01 = gain:1.2, cells:Tamriel
ref:MyMod.esp|801 = suppress
```

Key types: `mesh` (a model path, any case, `\` or `/`), `ref` and `base` (`Plugin.esp|formid` as in
`references`), `keyword` and `editorid`. Values are comma separated; `cells` are separated by `;`. A line the reader
cannot use is logged and skipped. Comments go on their own line.

`MyTweaks_VFIRE.json` is the same as a `FireMeshes.json` table (`meshes`, `references`, `bases`, `keywords`,
`editorids`) plus `name`, `priority` and `patch` at the top; it can hold everything a row can (volumes, look, anchor).

## Rows from other plugins

An SKSE plugin can send rows at run time: an SKSE message of type `'VFIR'` (`0x56464952`) whose data is a JSON table,
the same as a `_VFIRE.json` (with `name`, `priority`, `patch`; priority 1000 and patch `true` by default). Send it to
`CommunityShaders` (or to every listener) once the game data is loaded. The rows are kept, merged with the packs on the
next frame, and every fire is classified again once (never per frame). The log names the sending plugin.

```cpp
// in your plugin's SKSE message handler
if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
    static const std::string rows = R"({
        "name": "My Mod", "priority": 1500,
        "bases": { "MyMod.esp|801": { "fire": "defaultfire", "kind": "Campfire", "gain": 0.9 } }
    })";
    SKSE::GetMessagingInterface()->Dispatch(0x56464952, (void*)rows.data(), static_cast<std::uint32_t>(rows.size()), "CommunityShaders");
}
```

The data is copied when the message arrives; the plugin can free it afterwards.

## Fuel anchor

`"anchor": "fuel"` (on a row, or on a whole pack in its manifest) places the row's flames on the logs of the loaded mesh
instead of the row's offsets. It is meant for packs that cover many log fires (campfires, pits, Embers XD's variants)
whose logs differ: one row then fits every variant. It is off by default.

Once per model (and signature), when its first reference loads:

1. The **fuel shapes** are the geometries whose names contain one of `fuelNames` (the row's, else `[Detection]
FuelNames`, by default `coal, log, burningwood, woodfire, ash`). Their vertices are read once (the game's CPU copy
   where it keeps one, else one read-back of the vertex buffer) into the mesh's own space.
2. Each shape is split into **pieces** (connected triangles; several logs in one shape are separate pieces). Pieces
   that are not logs are dropped: effect cards, embers, coal, stones and ash by name or texture (unless the name says
   wood: `log`, `wood`, `bark`, `branch`), and by shape: fewer than 12 vertices, thinner than 1 unit, shorter than 3
   radii, flat, or not cylinder-like (the spread of the surface's distance to the axis over 0.35 of the radius).
3. Each log is fitted as a **cylinder**: its long axis, length, radius and fit error, and which end is raised.
4. The **core** is the middle of the points where two logs cross (closer than 1.5 x their radii added), at the highest
   crossing's height; with no crossing, the top of the logs above their middle.
5. **One fire:** a **body** volume centred on the core, rising from where the logs rest, sized to the pile: as wide as
   80 % of the logs' reach on both sides of the core (a baked kind keeps its proportions, so its height follows), at
   least the row's tallest volume and at most 1.6 x it (without volumes: from the pile alone). **Licks** go on the logs
   _inside_ the body, never at the log ends: on each log, the point furthest from the core whose lick still lies
   within the body, 0.47..0.7 of the body's height (taller on steeper logs); a lick the body already covers or next to
   another lick is left out. At most `MaxTiles` copies. The kind, look and softness are the row's.
6. **Burning together:** a fuel-anchored fire's copies are marched as one (one box, the body's), at one point of the
   loop, and merged by a **smooth union** of their flame and smoke density instead of taking the densest copy: where a
   lick meets the body the density rises smoothly by up to a quarter of `blend`, so there is no seam between them. Set
   the width with `"blend"` on the row or in the pack's manifest (flame density, 0..2, default 0.3; 0 = the densest
   copy only).

If no log fits, the row's own volumes are used. The log shows the result once per model
(`fuel fit '<model>|<signature>|...': 2 fuel shape(s), 9 piece(s), 7 log(s) [length 86, radius 8.0, tilt 34 deg ...];
core (...) where logs cross; not logs: ...`) and once per fire (`anchor fuel: 7 log(s) fitted, core at (...) where logs cross; one body 91 wide x 104 tall + 3 lick(s) inside it, merged (blend 0.30)`).
With `DebugBoxes = true`, each fitted log is drawn as a dotted line of small boxes along its axis with a larger box at
its raised end, and the core as the largest box, beside the flame boxes.

The data pack's `tools/fuel_fit.py` runs the same fit offline on a NIF and draws a picture of it (the mesh, the fitted
cylinders, raised ends, core, the body and licks, and the merged flame envelope from above and from the side), to check
a mesh before writing rows. With `--export-obj` it also writes the fitted logs (`<name>_logs.obj`) and the raw fuel
shapes (`<name>_fuel.obj`) in metres, Z up, around the mesh's own origin, with a json giving the scale (70 units per
metre) and the logs' bounds: import the logs into EmberGen as a mesh emitter to simulate one fire across the actual
logs, bake it as a kind, and write its row with `anchor: table` from the json.

## Detection.ini

All keys optional; lists are comma separated, matched as lower-case substrings. Comments go on their own line (`;` at
the start): text after a value is part of the value.

```ini
[Detection]
; a shape with one of these in its source or palette texture is a flame card
FlameTextures = fireatlas, gradflame
; model paths never treated as fires
Ignore = magic/, actors/, weapons/
; the scroller rule: shape / parent names
FlameNames = flame, fire
; shapes never flames
IgnoreNames = glow, coal, ember, smoke
; haze, smoke and glow cards left as they are
IgnoreTextures = vaportile, smoke, glow
; torch-sized fires (their own budget)
SmallFires = fireatlas06t, torch, candle, lantern, sconce
; a palette-mapped effect card with a float controller and a flame name is a flame
ScrollerRule = true
; smaller fires count as torches
MinFlameHeight = 40
; a footprint this many times longer than wide is cut into copies ...
TileRatio = 1.8
; ... at most this many (1..12)
MaxTiles = 6
; a copy this much inside another fire's kept copies is not drawn (stacked references)
CoverOverlap = 0.3
; outline every drawn volume (for writing rows), and a fuel anchor's fitted logs
DebugBoxes = false
; ms: a frame whose fire pass takes longer is logged with its three longest steps (which fire, kind and screen area)
; and the kinds loading then; 0 = off. GPU timestamps around every march, for finding a stutter; each step also
; shows the CPU's time over it (as long as the GPU's: the CPU stalled there). At most 200 lines a session, the last
; says so. The debug setting SpikeBisect (set live) narrows a translated fire's step: 1 = drawn without its card
; textures, 2 = not drawn
GpuSpikeLog = 0
; fuel shape names
 for "anchor": "fuel"
FuelNames = coal, log, burningwood, woodfire, ash

[Kinds]
; model paths drawn with a line kind
Hearth = fireplace, firepit, hearth
HearthRatio = 1.4
; a measured torch's flame height per card bound radius
SmallHeightPerRadius = 0.85

[Overrides]
; texture substring = gain, speed
fireatlas02 = 1.2, 0.8
```

## Writing rows

1. Install the pack, set `DebugBoxes = true`, and look at the fire in game: each drawn volume's box is outlined.
2. `CommunityShaders.log` lists each fire once: its model, signature, cards, bounds and the volumes drawn.
3. Write or adjust the row, restart the game (the data is read at start), compare.

To change another pack's fires, prefer a drop-in patch (one line) over copying its rows into your pack.

## Limits

- Fires on actors (carried torches, spells, enchantments) are not drawn: their 3D changes with every equip, and
  actors are left to their own effects.
- The renderer does not add or change lights: the game's own light references keep their flicker.
- Not in VR yet (the pass draws one view).
- Volumes are placed when a reference's 3D loads; a reference moved by script keeps its volume where it loaded until its
  3D reloads.
