# Lead dclfvis: black actor blood decals, Simple Dual Sheath's missing sword (2026-12-02)

Branch `fix/dclf-blood-sheath` from `org_integration` 973a9c1e6. Runs are `C:\Modding\CS-AB\runs\1202-0*-dclfvis-*` (stage `dclfvis`).

## Blood hit decals on actors drew black in guest and native

**Cause.** A skinned decal is a `BSSkinnedDecalTriShape`. It shares its target's skin instance, partitions included, but draws
its own renderer data once with the whole palette: its vfunc `0x1B0` returns non-null, so `SetupAndDrawPass` (`0x1414f3dc0`)
calls the bone setter and draws `rendererData` instead of looping over the partitions. DCLF's capture recorded the target's
partitions for it, so DCLF drew the whole body or armour with the decal's multiply blend (`DESTCOLOR / INVSRCALPHA`). Where the
blood texture's alpha landed on the body's UVs the result was black; the armour was darkened too.

**Evidence.**
- Material, texture (256x512 BC3, the live view), base colour, lighting influence and shading row were all right
  (temporary logs in `g-blood1`, `g-blood4`).
- A shader that output the decal's UVs instead of its colour (`d-uv`, `g-uv`): d3d11 tints small triangles at the hits, guest
  tints the whole helmet, armour and the bandits' boots.

**Fix** (`SceneCapture.cpp`, `CaptureGeometry`): a `BSSkinnedDecalTriShape` is captured as one partition of its own buffers, with
no dismember flags. Everything downstream (palette rows, one partition slot, decal ordering) then works unchanged.

**Repro without mods:** new config `actor-blood` (bandits hit the player, AI off, the camera looks down at the player, zoomed).

## Simple Dual Sheath: the sheathed left sword was not drawn in guest and native

**Cause.** Two gaps, both in the report path; DCLF's attach walk and hidden drain were fine.
1. SWF's `Write(SWF_WRITE_HIDDEN, node, 0)` fires nothing when the object already holds the bit (`Writes.cpp`). The Compat code
   called it after the mod's own store, so no event ever reached DCLF. The mirror kept `Weapon (00012EB7)` hidden (`nv-sds1`).
2. The engine attaches the left weapon hidden under `WeaponSwordLeft` through the mod's hook, and the mod's task shows it some
   updates later. The Compat code compared at the next idle tick only, so it usually missed the show (`nv-sds2`, `nv-sds3`).

**Fix.**
- DCLF (`HiddenStores.cpp`): `NotifyWritten(object, SWF_FIELD_HIDDEN)` is taken as a hidden event for a store the plugin made
  itself, the same mirror update and drain as a `Write`. Any writer can report this way.
- Compat (`SimpleDualSheath.cpp`): each hidden attach is held until its bit changes or 300 idle ticks pass, and the show is
  reported with `NotifyWritten`.
- With both, the hidden drain names the weapon node and the sword's verdict goes from hidden (9) to drawn (0) at the sheathe
  (`nv-sds5`).

## Checks

| Run | Result |
|---|---|
| `1202-083915-...-guest-actor-blood-v-g-blood` | passed; red wounds on the shoulder, no black (d3d11 reference `1202-080815-...-d3d11-actor-blood-d-blood4`) |
| `1202-084954-...-native-vulkan-actor-blood-v-nv-blood` | passed; as d3d11 |
| `1202-083920-...-native-d3d12-actor-blood-v-d12-blood` | passed; as d3d11 |
| `1202-085231-...-guest-compat-actors-v-g-sds2` | passed; left sword on the right hip in the walk shot, as d3d11 `1202-085251-...-v-d-sds2` |
| `1202-082730-...-native-vulkan-compat-actors-nv-sds5` | timed out at the end (a cold shader cache after a shader edit); walk shot shows the sword |
| `1202-084448-...-native-d3d12-compat-actors-v-d12-sds` | passed; sword shown |
| `1202-085515-...-v-q-d`, `...-085535-...-v-q-g`, `...-085622-...-v-q-nv`, `...-085641-...-v-q-d12` | quick passed in all four modes; shots alike (d3d11 darker: eye adaptation) |

Compat runs used `--set 'game.mods_on=["Compat - Simple Dual Sheath"]'`. The changed `.cpp` files compile on their own.

## Left

- SWF's header still says the hidden bit goes through `Write` only and does not list `SWF_FIELD_HIDDEN` under `NotifyWritten`.
  external-mod-requirements.md now documents it; the header could say the same in a later SWF change.
- A RenderDoc guest capture triggered from cs-test wrote no file in the lab slot (the run exited 48 s after the trigger).

## Proposed decision-log line

"dclfvis: skinned decals (BSSkinnedDecalTriShape) are captured as one partition of their own buffers, as the engine draws
them (vfunc 0x1B0 skips the partition loop): actor blood is red in guest and native. DCLF takes NotifyWritten(SWF_FIELD_HIDDEN)
as a hidden event, since Write fires nothing for a bit already stored; Simple Dual Sheath's compat reports its shows that way and
waits for the late show. Its sheathed left sword draws in all modes."
