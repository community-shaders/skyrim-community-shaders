# rd: scene writers DCLF and SWF did not see, and the geometry left to the engine (phase 2, R-D)

Lead rd, 2026-12-01, branch `fix/rd-writers` from `org_integration` 63d7b46d7. Items from the engine RE survey's FOLLOWUPS.md
(L121, L144-148, L174, L208, L239, L244-250, L253), read against the binary (Ghidra, both runtimes) and against CS.

## Part 1: the writers

Each writer was checked in the binary and then against what DCLF already hooks or samples.

| Writer | What it stores | Before | Now |
|---|---|---|---|
| Papyrus `EnableImpl` (SE 56038 / AE 56492) | the 3D's LOD type (`+0x153`): a 9 left by a faded `Disable` is reset to the model's, inline, on the VM thread (G, both runtimes) | missed: SWF hooked `DisableImpl` (55) and the console `Enable` (56) only. The mirror kept type 9, so `FadeDistanceOf` used type 9's divisor | SWF 59 `SWF_HOOK_REFERENCE_ENABLE`; DCLF pushes the same fade-type update as for 55 |
| `NiVisController::Update` (SE 72326 / AE 73996) | `kHidden` | covered: its store is one of SWF's hidden-store sites (AE `0xdc5316`, SE `0xcf4d16`/`0xcf4d1f`), so DCLF gets `SWF_EVENT_HIDDEN`. The survey was wrong | nothing to do |
| `BSNiAlphaPropertyTestRefController::Update` (slot 0x27) | `NiAlphaProperty+0x32` | missed: DCLF treats an alpha property with controllers as event-driven (`kTraitAnimatedShading`, `Walk.cpp`), and no event came | SWF 61 (slot swap); DCLF pushes the threshold update, as for `ALPHAS_SET_THRESHOLD` |
| Transform controllers | local transforms | covered: a controller on a node's chain makes its leaves per-frame movers (`kTraitMoves`); `PrependController` (SWF 11) marks run-time additions | nothing to do |
| `BSEffectShaderProperty::SetMaterialAlpha` (slot 0x31, SE 100192 / AE 106898) | effect material `+0x54` | missed for decal fades and `BSShaderUtil::SetMaterialAlpha` subtree fades (the effect float controller's type 5 was covered by SWF 51) | SWF 62 (slot swap); `EffectWrites.cpp` notes the material and the property's shading when the alpha or material moved |
| Lighting float controller type 12 | Lighting material `+0x80` directly | covered: SWF 30's handler takes the destination path (`MaterialWrites.cpp`, table entry 0x20 dwords), notes the material, and `DrainMaterialCaptures` moves the record's `materialAlpha` | nothing to do |
| `NiAVObject::SetRefraction` (SE 99868 / AE 106513) | `kTempRefraction` through `SetFlags` (seen), then the power into material `+0x84` inline (not seen) | a power change with the flag already set had no event, so the shading row kept the old `RefractionPower` | SWF 60 (detour; it recurses, one call per geometry); DCLF notes the material and the shading when the power or material moved. Actor refraction itself is broken in graph modes, see below |
| Effect data store (SE 16981 / AE 17356), from the attach/detach walks (AE 17330/17331) | property `+0x68`, pass rebuild | not hooked; and not drawn: see the membrane below | SWF 63 `SWF_HOOK_EFFECT_DATA_SET` for the membrane port; no DCLF subscriber yet |
| `BSEffectShaderData` rewrite (AE 17332) | the shared effect data every update | no CS reader in the world | belongs to the membrane port |
| Light controllers, explosion light fade | `NiLight` colour, dimmer, fade | covered: LLF's `ProcessLight` reads colour and fade of every light each capture | nothing to do |

### The membrane is drawn by nobody in graph modes

`writers` shots (`player.pms d2057`, GhostFXShaderNew): d3d11 shows the blue membrane on the player; guest shows none. A member's
passes are all withheld (`PassCapture::WithholdMain`, "whatever its shader"), the membrane pass included, and in graph modes the
engine's lit draws are dropped anyway (`EngineLitDrawsVoid`). DCLF has no world membrane port. So every shader effect on a member
(enchantment glows on worn or held items, frost/fire/shock hit shaders, Detect Life, ghosts, ethereal) is missing in guest and
native today (`native-vulkan+writers` membrane shot: none either). This is part 2's largest visible item; see the plan below.

### Actor refraction (invisibility) is wrong in graph modes (found, not fixed)

`writers` sets the player's refraction (the `refraction` step, `Actor::SetRefraction` 0.3 then 0.8), waits 10 s, shoots, sets
it to 0 and shoots again:
- d3d11: the player turns into a refraction warp, then back to normal.
- guest: the player stays fully opaque (1201-062008-rd-guest-writers-rd5-guest-writers).
- native-vulkan: the armour and hair vanish, the body and head draw untextured pink; after refraction 0 it stays that way
  (1201-062008-rd-native-vulkan-writers-rd5-nvk-writers).
- The same native result with SWF 60's subscription removed (1201-062406-rd-b-native-vulkan-writers-rd7-nvk-norefrhook), so it
  is not caused by this branch. The flag change reaches DCLF (SetFlags, SWF 16, then `Reclassify` of the property's dependents);
  where the actor's records lose it (refraction classification of skinned actor parts, the skin/face materials' textures, the
  return to opaque) is not traced. Real invisibility (spells, potions, the Nightingale and vampire powers) goes through the same
  call. Proposed as a new open defect.

## Part 2: geometry left to the engine (plan)

### Census

`Ineligible::NotTriShape` is now split by geometry type in the coordinator's statistics line
(`not a tri-shape by type: T:N`, `dclf.stats = true`). In three vanilla scenes (`guest+quick`, `guest+forest-walk`,
`guest-interior` with Dragonsreach) the only NotTriShape geometries are three of type 4 (dynamic tri-shapes that are not faces);
no type 5, 6, 9, 11, 12 or 13 Lighting geometry was found. So 5/6 and 9-13 matter only with mods (meshes with per-shape LOD)
and for procedural lightning (spells, storm atronachs), which the census does not see as tracked geometry.

### Plan, by order

1. **World membrane pass (largest visible gap).** Reuse the menu path's membrane (`MenuScenesNative.cpp`: `MembranePassOf`,
   `ComputeMembrane`, `MembraneStateOf`): its descriptor, constants (PropertyColor, MembraneRimColor, MembraneVars,
   TexcoordOffsetMembrane, PosAdjust, AlphaTestRef) and states (the effect data's blend pair, depth test no write, depth bias mode
   10/11, write mode 11) are already worked out against the engine. For the world:
   - membership: SWF 63's subscriber marks the Lighting property's record (`effectData` present, not refraction) and re-queues its
     entry, as a property event;
   - data: the shared `BSEffectShaderData` (0x88 bytes) is rewritten in place every update on the main thread (AE 17332), so it is
     a frame variable: copy it per capture after the temp effects update (AE 41390), keyed by the data pointer;
   - draw: one Effect-pipeline draw per member geometry with effect data, after the opaque draws in the forward epoch, as the
     engine draws accumulator group +0x90 (FUN_1414b3d50) before the blended list; skinned draws use the record's palette.
   Check with `writers` (membrane shot) against d3d11 in guest and native-vulkan, and `menu-items` for the menu path.
2. **Types 5 and 6** (`BSMeshLODTriShape`, `BSLODMultiIndexTriShape`), if the census shows them. The level is the fade node's
   `+0x152 & 0xF`, which FadeStateCS steps already; the three counts are at `+0x160`. A ranged geometry-type contribution
   (`Api::GeometryTypeContribution::ranges`) gives the range for the current level; the level's writer (SWF 3, `OnLodLevel`)
   already pushes `kFadeLevel`, so the ranges event follows it. A cross-fade draws two ranges (current, `0x80 + previous`). The
   skinned case reuses the skin LOD partition masks. Type 6 adds the alternate list for hint 12, as type 7's layer does.
3. **Types 9, 11, 12, 13, procedural lightning.** None was found in the census scenes; 12/13 are debug lines. `BSProceduralLightningController` (AE 76918) rewrites a
   `BSDynamicTriShape`'s CPU positions every update: a port needs the dynamic-shape upload path the faces use
   (`FacesFeature`), keyed by the controller's target, and a hook on the controller's Update (slot 0x27) as the write event.

## Changes

- SceneWriterFramework `rd/writers` (a114c15, ABI minor 6): hooks 59-63, tables for SE 1.5.97 and AE 1.6.1170 (1.7.104 reuses
  AE's ids), tests. `swf_table_check` verifies every family on SE 1.5.97, AE 1.6.1170 and AE 1.7.104; ctest 18/18.
- CS (`fix/rd-writers`): 02e9513d7 `SceneEvents.cpp` (Enable, test-ref controller, refraction) and `EffectWrites.cpp`
  (effect material alpha) with the SWF pin; 15cd6d521 the NotTriShape-by-type census and `dclf:script-fade`; 0d00fc2e2 the
  runner's `refraction` step; 9c974c891 and 5ab5d2d7f the cs-test configs `writers` and `script-fade`.
- Each changed .cpp compiles on its own with the build's flags (`SceneEvents`, `EffectWrites`, `Walk`, `SceneCoordinator`,
  `TestHarness`).
- RE survey corrections: `D:\Dev\engine-re` branch `re/rd` (6ee7bd5; worktree `D:\Dev\engine-re-rd`): effects-controllers,
  script-console-writers, actor-appearance.

## Runs

All on stage `rd` (Opt, this branch), `CS_TEST_BACKGROUND=1`, displays allowed to sleep.

| Run | Result |
|---|---|
| `d3d11+writers` 1201-061834-...-rd4-d3d11-writers | passed; membrane and refraction shown (the reference) |
| `guest+writers` 1201-062008-...-rd5-guest-writers | passed; no membrane, refraction not drawn; effect alpha and refraction hooks log their first write |
| `native-vulkan+writers` 1201-062008-...-rd5-nvk-writers | passed; no membrane; refraction defect above |
| `native-vulkan+writers` on `rd-b` (no SWF 60 subscriber) 1201-062406 | same refraction defect: pre-existing |
| `native-vulkan+script-fade` 1201-061433-...-rd4-nvk-fade-noparity | passed; four references: LOD type 9 after the faded Disable, 1 after Enable |
| `guest+script-fade`, `native-vulkan+script-fade` with `dclf.parity` | failed on the parity probe's tracked-set check (a face overlay before world-ready, a marker); `native-vulkan+dclf-parity` without the command fails the same way (an arrow, rd4-nvk-parity-base), so the probe is broken on the base, and script-fade no longer turns it on |
| census: `guest+quick`, `guest+forest-walk`, `guest-interior` with `dclf.stats` | NotTriShape: type 4 only (3) |
| quick: `d3d11+quick`, `guest-quick`, `native-quick`, `native-d3d12-quick` (rd6-*) | all passed against their references |

The mirror parity probe's tracked-set failure (missed detach of an arrow, a face overlay, an editor marker) is not in
dclf-open-defects.md; it repeats on the base, so it is worth an entry.

## Decisions

- The effect data store is hooked in SWF now but has no DCLF subscriber: without a membrane port there is nothing correct to do
  with it (excluding the actor would make the engine draw it, and graph modes drop the engine's lit draws).

- The `refraction` step lives in the test runner, not in DCLF's commands, so d3d11 runs (no DCLF) take it too.

Proposed decision-log line: rd (R-D part 1): SWF ABI minor 6 hooks Papyrus Enable, SetRefraction, the alpha test-ref controller,
the effect SetMaterialAlpha and the effect data store; NiVisController, transform/light controllers and Lighting alpha type 12
were already covered; world membranes are drawn by nobody in graph modes and actor refraction is wrong there (pre-existing);
the membrane port is the next R-D item, types 5/6/9-13 wait for a mod scene that has them.
