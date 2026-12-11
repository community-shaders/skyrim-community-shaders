# water-opacity: streamed cell water drawn nearly transparent

Lead `water`, 2026-12-10, branch `fix/water-opacity` from 2dfe755951. The user's newest save (Save105, shallow water over a
stony bed near cell 23,9) showed the water almost transparent in the graph modes. The user's correction mid-task: a straight
load of the save draws it fine. The water goes missing when the area is reached by streaming: under the flight-mem and cellfly
seed-1 route, or flying there by hand.

## Harness

`tools/cs-test/configs/water-save105.toml`:

- Loads Save105 with AI off, time held and the HUD off, and takes "load" 6 s in.
- Flies 14 cells east at 5000 u/s, 1500 over the ground, then back to the save's x,y. The water's cells unload and stream in
  again.
- Takes "over" from 1500 units up on arrival, then "return" from the load's spot and view.

The config has no reference shots. `ref check` passes the broken run's "return" against the fixed one: the tile check does not
see a missing water surface over a bed of the same lightness. Compare the shots by eye, or against d3d11's.

## Cause

DCLF draws water from the property record in its scene mirror (`WaterSceneRows.cpp`, `RowOf`): the plane (`projected`) and
the water flags (`feature`). The engine writes three groups of fields into a water shape's BSWaterShaderProperty inline:

- `TESWaterSystem::AddWater` (AE 32179 at 0x140523280, SE 31388) writes the plane at +0xA0..+0xAC and the reflection flags at
  +0x88 (0x4000, cubemap reflections). The material goes through SetMaterial, which was already hooked.
- `FUN_1405195d0` (AE 32031, SE 31231 at 0x1404bcc20) sets up the flowmap. `TESObjectCELL::BeginAttach` and
  `BGSAutoWater::GeneratePlaceableWaterForCell` call it. It writes the cell and flowmap offsets at +0x90..+0x9C, the flags
  0x8000 (flowmap) and 0x10000 (blend normals, per form), and +0xB8 = 1.

A cell that streams in is attached to the scene, and captured, before both writers run. Nothing told the mirror about the
writes, so the record kept a zero plane and flags 0xc4 for as long as the cell stayed loaded. On a straight load, the first
walk runs after both writers, so the records were right.

The evidence came from a temporary census dump (WATERDIAG, every 300 walks, the mirror against the live property; not
committed). In `diag2-vk`, the cell water `DefaultProceduralWater:0` at 96256,38912 after the flight showed:

- mirror: plane 0,0,0,0, flags 0xc4
- live: plane 0,0,1,-8725, flags 0xc0c4

At the load, the mirror matched the live values for every cell.

## Fix

- SceneWriterFramework 19ee38d `feat: hook the water setup writers` adds `SWF_HOOK_WATER_ADD` (79) and
  `SWF_HOOK_WATER_FLOWMAP` (80) to the property calls family, at ABI minor 12. Checks: ctest 18/18 (the interop test gives
  both hooks targets), and `swf_table_check` verifies all 19 families on SE 1.5.97 and AE 1.6.1170. No 1.7.104 Address
  Library bin was at hand; AE 1.7.104 inherits 1.6.1170's ids.
- CS 9f9ffb6c40 `fix(dclf): follow the water setup's inline writes`. The water port (`WaterScenePort.cpp`) subscribes to both
  hooks' POSTs. It pushes the shape's property (`PushProperty`) and an update with kFlags, kMaterialOther and kProjected.
  The SWF pin moves to 19ee38d.

No shader changed. d3d11 does not read the mirror, so it is unchanged.

The first build hooked AddWater alone (`fix-vk`). That fixed the plane, but the mirror still showed flags 0x40c4 against the
live 0xc0c4. A byte scan for `|= 0x8000` writes at +0x88 found the flowmap setup. The final build (`fix2-*`) shows the
mirror equal to the live values for all 7 cell waters near the player.

## Evidence (runs in `C:\Modding\CS-AB\runs`)

| Run | Build | Shots |
|---|---|---|
| `1210-204101-...-fly-native-vulkan` | before | "over": no water except a hot spring; "return": bare bed, no surface |
| `1210-211302-...-fix2-d11` | after | d3d11 reference: water in all three shots |
| `1210-205139-...-diag2-vk` | before + census | the mirror/live dump above |
| `1210-210025-...-fix-vk` | AddWater hook only | the plane is fixed, the flowmap flags still missing; the near "return" water is still thin |
| `1210-210801-...-fix2-vk` | final | surface in "over" and "return", as in "load" |
| `1210-211048-...-fix2-d12` | final | the same as `fix2-vk` |
| `1210-210942-...-fix2b-guest` | final | the same as `fix2-vk` |

Mean lightness of the shots (load, over, return): before (native Vulkan) 98.1 / 96.2 / 98.7. Final: native Vulkan
97.8 / 88.4 / 100.7, native D3D12 97.9 / 89.7 / 100.4, guest 97.4 / 88.2 / 99.0.

## Left open

- In d3d11, "return" is darker than "load" (67 against 98 mean lightness): the streamed water is more opaque, with dimmer
  reflections. The graph modes draw "return" like "load" (about 100). The likely source is the stencil/reflection type at
  property +0x8C: the live value is 8 at the load and 2 or 4 after streaming, and the mirror ignores it. It could also be
  d3d11's reflection render lagging the teleport. Not chased.
- The first guest run (`fix2-guest`, deleted) had a diagonal edge in "return", with the right half of the view showing the
  bare bed. A repeat run (`fix2b-guest`) was clean, so the glitch is intermittent, likely a frame where the shape was still
  half-attached.
- The two hooks chain with Unified Water's own AddWater detour in either order, since both use prologue detours.
