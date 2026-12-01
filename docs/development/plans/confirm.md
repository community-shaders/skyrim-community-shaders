# confirm: built fixes confirmed in game, and DynDOLOD-style object LOD

Lead "confirm", phase 1 lead C of [continuation-2026-12-01.md](continuation-2026-12-01.md). Worktree
`org-port-worktrees/confirm`, branch `fix/confirm`, from `org_integration` `8b06770dc`. Runs are in `C:/Modding/CS-AB/runs`.

## Items and results

| Item (dclf-open-defects.md) | Result |
|---|---|
| Fade seeds (`kFadeSeedsRegister`): new objects opaque, then gone, then fading in | Confirmed: no opaque first frame in guest or native-vulkan walk bursts; burst scores match d3d11's |
| Stood-in animated roots that never fade froze | Confirmed: Riverwood's water wheel (`Lumbermill01WaterWheel01`, a stood-in root) turns in guest and native-vulkan as in d3d11 |
| DynDOLOD-style LOD shapes without the LOD flags drawn by nobody | Shown with Oculory's LOD, fixed (`b27b98c98`), checked in guest, native-vulkan and native-d3d12 |
| Stood-in BSTreeNode tree list (`CS_DCLF_TREE_LIST_ALL`) | Still blocked: the load order has no `BSTreeNode` trees; the switch stays off |

## The LOD for the lab: Oculory

- **Nothing in Oculory was changed.** Its built generator (`artifacts/lod/win-x64/oculory-lod.exe`, one commit behind
  `native/lod`'s head) and its benchmark program made the output.
- The app's request for the MO2 Default profile came from
  `tests/Oculory.Benchmarks/bin/Debug/net10.0/Oculory.Benchmarks.exe --lod --mo2 C:\Modding\MO2 --out D:\OculoryLab\req1 --request-only`
  (read-only on the instance).
- Changes to the request:
  - terrain LOD and undersides off;
  - incremental output off;
  - the output in `D:\OculoryLab\out1`.
- The run: `oculory-lod --request D:\OculoryLab\req-objects.json`, at below-normal priority, 13.3 s.
  - It wrote 687 object blocks for Tamriel, 154,344 references and 138,718 trees in object LOD (5.9 GB).
  - It wrote an empty `tamriel.lst`, which hides the game's tree LOD.
- Trees are object LOD in Oculory: the blocks carry `objTreepassthru` (crossed tree planes) and `objpassthru` shapes.
  - Their Lighting properties have neither `LOD_Objects` nor `HD_LOD_Objects` (`ObjectLod.cpp`, `TreeMeshes.cpp`).
  - This is the same case as DynDOLOD's 3D tree LOD and passthru shapes.
- **Installed** as the MO2 mod `C:\Modding\MO2\mods\Oculory LOD (CS lab)`.
  - It is not in the Default profile's mod list, and the profile is unchanged.
  - Runs turn it on with the new `game.mods_on` key: `--set 'game.mods_on=["Oculory LOD (CS lab)"]'`.
  - The lab mirrors it to `D:\CSLab\mods` (5.9 GB).
  - Delete both folders when no further LOD work needs them.

## Cause and fix: object LOD shapes without the LOD flags

**Cause.**
- `Eligibility::Static` takes a `BSSubIndexTriShape` only through Features/Lod's geometry type contribution, whose
  `propertyFlags` are `kLODObjects | kHDLODObjects`.
- Tree and passthru shapes in object LOD blocks lack those flags, so they were `NotTriShape`.
- DCLF owns the LOD root in guest and native (`LodRootsOwned`), so the engine does not draw them there either.

**Evidence** (`lod-view`: the player floats high over the Whiterun plain, a shot south, south-west and south from lower down):
- d3d11 (`1201-023940-confirm-d3d11-lod-view-lod-d3d11`) shows tree LOD over Riverwood's valley and the hills.
- Guest (`1201-023458-...-lod-guest-before`) and native-vulkan (`1201-023700-...-lod-native-before`) showed bare hills.
- Guest logged "drawn by nobody: 702,900 lit passes in 300 frames, at most 2343 a frame" in every window after the move.

**Fix** (`b27b98c98`, `fix(dclf): draw object LOD shapes without LOD flags`):
- `Api::GeometryTypeContribution::rootClass` (an `ObjectClass`, `0xFF` for none). A shape of the type whose category node is
  that class's category root is the contribution's without the property flags.
- `CategoryCapture::classRoots` records each class's category root.
- `Coordinator::RootAdmitted(tracked, type)` compares the entry's category node with that root.
  - Its result goes to `Eligibility::Static` (the walk, the accumulate phase's joins, `Coordinator::Classify`).
  - It goes to `EvaluateShadowInputs`: such a shape gets `ShadowReject::Lod` and no occlusion technique, as no shadow or
    occlusion cull reaches the LOD root.
  - It goes to the shadow-only test: such a shape is never a shadow-only caster.
- Features/Lod sets `rootClass = LodObjects`.
- Such shapes draw with the technique their property derives (default Lighting with vertex colours, two-sided, soft and rim
  lighting) over their visible segment ranges, as flagged object LOD does.
- They stay out of the water reflection. `SetParticipation` gives the LOD phases only to LOD techniques
  (`LodLightingTechnique`), which is what the engine's reflection draws (`LightingDescriptors.h`). Not checked in game.
- The scene report (`CS_DCLF_STATS`) adds "object LOD shapes without the LOD flags (...): N records written since the last report".

**After:**
- Guest (`1201-025038-confirm-guest-lod-view-lod-guest-after`), native-vulkan (`1201-025038-...-lod-native-after`) and
  native-d3d12 (`1201-031402-...-lod-d3d12-after`) match d3d11's shots.
- About 5,500 such records are written per report.
- Guest's "drawn by nobody" is left with two short windows (6,884 passes in 39 frames, 5,633 in 17) right after the
  teleport, then none.

## Confirmations

**Configs.**
- `forest-walk`:
  - a 60-frame burst at Riverwood's water wheel (facing north from the river, as `flicker-scenes`);
  - then judder-walk's route west through the pines south of Whiterun at speed 300;
  - three 120-frame bursts on the way.
- The first version walked south from Riverwood and stuck on rocks; the route now is judder-walk's.
- The walk still ends against a log before its last point (walk3 stands still). That is the route, not a defect.

**Fade seeds.**
- Walk bursts in motion score alike in the three modes:
  - walk1 and walk2 flickering tiles: d3d11 935/1288 (`1201-030107-...-forest2-d3d11`);
  - guest 777/1256 and 743/290 (`1201-030421-...-forest2-guest`, `1201-031153-...-forest3-guest`);
  - native 867/1134 and 636/294 (`1201-030138-...-forest2-native`, `1201-030933-...-forest3-native`).
- The worst spikes are branches passing the camera (guest walk2 f24-f27 checked by eye).
- No tree shows an opaque frame before its fade.
- The pairing counter that measured the defect (144 generations listed at 1, seeded at 0) is gone since the cleanup, so this
  confirmation is by bursts and eye, not by a count.

**Animated roots that never fade.**
- `cf017245b` and `b7588478d` add a clause to the accumulated writes line: "stood-in roots with controllers N set, M cleared
  (up to eight names)". The cleanup had removed the ANIM RATE observer.
- It names `Lumbermill01WaterWheel01` (Riverwood's wheel) as a stood-in root DCLF writes (native, forest3).
- It also names `FarmhouseWindMill`, `FarmhouseWindMillFan`, banners, doors and critters.
- Crops of the wheel burst's first, middle and last frames show it turning in d3d11, guest and native-vulkan
  (`scratchpad/wheel-*.png`, from the forest2 runs).

**Tree list.**
- The mods' loose meshes hold no `BSTreeNode` (searched `C:\Modding\MO2\mods`); the trees are Nature of the Wild Lands'.
- Oculory's output adds no full trees.
- The switch stays off.

## Runs

See the table above for run names. Stage `confirm` (worktree, Opt), deleted at the end. A first stage `confirm-base` from
`CS AB nfg` (a 2026-11-26 build) was dropped: it compiled shaders cold past every timeout and lacked the newer test steps.

**Quick passes** on the final build (`9223d716d`): guest-quick, native-quick and d3d11+quick pass.
- native-d3d12-quick fails only its stale lightness reference (159.9 against 124.2), the reference lead E regenerates.
- Its shot looks normal.
- `lod-view` passes in all four modes, with the LOD mod on.
- The changed `.cpp` files compile on their own (cl with the Opt flags, objects only).

## Left

- **Guest has "drawn by nobody" windows without any LOD mod, before and after this branch's fix.** In `forest-walk`:
  - about 37 lit passes a frame stand at Riverwood (11,000 a 300-frame window);
  - bursts of about 2,000 a frame for 15-55 frames come while cells load on the walk.
  - The pre-fix build shows the same windows (`1201-032506-confirm-guest-forest-walk-forest-guest-pre`) as the fixed one
    (`1201-031153-...-forest3-guest`), so they are older than this branch and not from it. Not chased: outside the items.
  - The two short windows right after `lod-view`'s teleport are likely the same thing.
- The water reflection without these shapes matches the engine by the technique rule's comment. No run looked at a lake
  reflecting distant tree LOD.
- Tree Wind on object-LOD trees (open defects) is no longer blocked by membership.

## Decisions

- Admission by the LOD root's category node, not by the shape's name (`treepassthru`) or by "any unskinned sub-index shape".
  The root is what makes it LOD, and it is what the 2026-11-18 decision named.
- The shapes keep the engine's previous-transform rule (`DrawnPreviousWorld`, flag-based), since the engine draws them with
  ordinary techniques.

Proposed decision-log line: "confirm (12-01): fade seeds and stood-in never-fading animated roots confirmed in game (forest-walk
bursts, Riverwood's wheel); object LOD shapes without the LOD flags (DynDOLOD/Oculory tree LOD) admitted under the LOD root as
non-casting LOD (`rootClass`), shown and checked with Oculory's Tamriel LOD (`game.mods_on`); BSTreeNode tree list still blocked."
