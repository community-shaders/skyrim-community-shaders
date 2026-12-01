# membrane: world membranes and actor refraction in graph modes (phase 2, R-D2)

Lead membrane, 2026-12-01, branch `fix/membranes` from `org_integration` 4cd0dc6b6. Items from
[dclf-open-defects.md](../dclf-open-defects.md), "Graph-mode port gaps": world membranes drawn by nobody, and actor refraction.

Result in one line: the world's membrane passes are now computed and drawn by CS in both graph modes at the engine's place, but
the colour they put into kMAIN is far too dark to see, so the shots still do not match D3D11. Refraction is narrowed, not fixed.

## Part 1: world membranes

### What the engine does (checked in Ghidra, AE)

- A Lighting property with effect data (`+0x68`, a `ShaderReferenceEffect`'s shared `BSEffectShaderData`) adds a membrane pass
  (`MembranePassOf`, the menu path's).
- `Main::RenderWorld`'s pre-resolve (AE 106583, `0x1414b2d90`) draws the accumulator's membrane group (`FUN_1414b3d50`) right after
  the blended decals call (`+0x308`). That call is CS's `Main_RenderWorld_BlendedDecals` hook, where CS ends its deferred pass and
  runs the composite (`Deferred::WorldOpaqueEnd`). So membranes land in kMAIN after the deferred composite and before the water
  mask block.
- The membrane setup (AE `0x1414ebbe0`) writes the constants the menu port already computes: PropertyColor (fill times
  `baseFillScale`, or the raw fill and `MembraneVars.z` for a greyscale pass), `MembraneRimColor`, `MembraneVars.x` (edge
  exponent), `TexcoordOffsetMembrane`, `EyePosition`, `PosAdjust` (the fade node's bound bottom and height, the eye's z). Base
  texture t0 with address mode 3, palette t4 with address 0 and filter 1. `SetupTechnique` (AE `0x1414ea2c0`) writes the fog rows
  only when the scene graph has a fog property. All matched against `ComputeMembrane`.
- A `ShaderReferenceEffect`'s `lastRootNode` (`+0xF8`) is not the target: it is the effect's own particle shader geometry
  ("ParticleShader Geometry"). The target is the attach root (vfunc 0x3C).

DCLF's members never reach the engine's accumulator (PrimaryCull takes them out of the cull), and in graph modes the engine's draws
are dropped, so the engine's membrane group never holds them. A port had to compute the draws.

### What CS does now

`Features/MenuViews` (the menu scenes family) gained a world view, `View::WorldMembrane`, and `Native::RenderWorldMembranes`
(`MenuScenesNative.cpp`):

- **Where**: `Deferred::WorldOpaqueEnd`'s end, through `DrawcallLimitFix::DrawMembranes`, in both graph modes. Native's
  `RenderWorld` calls `WorldOpaqueEnd` at the same point as the engine's pre-resolve does.
- **Which geometry**: under the temp effects' lock, every `ShaderReferenceEffect` with effect data gives its attach root (the
  player's first-person root is left out: its view has its own camera). Each root is walked like the menu cull (hidden subtrees and
  bounds outside the frame camera's frustum left out, a switch node's active child) for geometry whose Lighting property makes a
  membrane pass.
- **What is drawn**: `AddMembrane`, the menu path's code (`ComputeMembrane`, `MembraneStateOf`, `AddEffect`), with world inputs:
  the eye and previous eye from the frame's per-frame block (`FrameCamera::Main`, the posAdjust the world draws use), the world scene
  node's fog, the frame's own b12 rows (jitter and previous camera included), `InWorld` kept in the permutation, `RenderToUI` 0,
  stencil off, and the world pass's viewport (native: `FrameViewport` with the shift window; guest: the shadow state's).
- **The client**: `cs.menu-scenes.world-membrane`, imports kMAIN, the motion vectors and both TAA mask targets with kMAIN's depth,
  and is a step of the deferred+water stage after the composite (`RecipeTable.h`). It lists no published inputs (the menu views'
  book pages are written by the UI stage, which the world recipe refuses as a read before its writer).
- **Refusals** are logged once per reason, not fatal: a membrane the port does not draw (a dynamic tri-shape: heads and hair, "not a
  BSTriShape"; a lit, projected or block-out membrane) is left out. A summary line every 300 frames with membranes counts found,
  drawn, left out and refused.

### Evidence

`membranes` config (new): the writers' pinned scene, then an enchanted sword (EnchSteelSwordFire03 `0004B453`) drawn, FireFXShader
(`0001B212`) and LifeDetected (`00000146`, Detect Life's shader) on the player.

- d3d11 (m5-d3d11): fire and a strong blue Detect Life membrane on the player.
- The draws happen: `world membranes: 300 frames with membranes: 3000 found, 2700 draws, 0 left out, 900 refused` (guest and native
  alike); the refused ones are the head and hair (dynamic tri-shapes).
- The draws land where the player is: with depth test off and no blending (m8) the player is covered by a dark red silhouette;
  with PropertyColor forced to 20 (m12) the player shows the fire texture in orange over the whole body.
- With the real constants nothing shows, in guest and native, with or without the depth test (m7, m9, m10, m13, m15, m17): the
  difference to the shot before the effect is noise (`fire 12.8/12.6/12.1`, `detect 13.5/13.2/12.6` mean per channel in the player's
  rectangle) against d3d11's `detect 25.5/28.9/52.8`.
- Ruled out by runs: depth bias (m9), the depth test itself (m10), fog (m13: the world fog is present, `invFrameBufferRange` 0.83),
  the effect data values (m11: fill alpha 0.12-0.78, rim, blend pair SrcAlpha/One as `MembraneStateOf` maps it), null palette, base
  or normal views (m14), the `InWorld` bit (m15), the greyscale path (m17, the same pass without the greyscale bits is invisible
  too), pre-exposure (m18: 0.46, Linear Lighting on, membrane multiplier 1), texture streaming (m20, `CS_DCLF_TEX_STREAM=0`). The constants match the engine's setup functions
  (above).

### Left

The colour each membrane pixel writes is far too small. The draws, their geometry, targets, viewport and constants are checked; the
shader inputs at the GPU are not. **Next**: one RenderDoc capture of a guest frame with Detect Life on (the `membranes-rdoc` config;
two tries did not save a capture before the game exited, `renderdoc.capture` took more than 40 s at that frame), then compare the
`WorldMembrane` draw's pixel shader inputs and output against a d3d11 capture of the engine's membrane draw. Suspects in order:
the EFFECT_ORG build's sampler or texture slots for the membrane textures as the world's draws bind them (the menu path's membranes
were only checked in the inventory), the Linear Lighting conversions the world's D3D11 shader applies that EFFECT_ORG does not.

Also left, independent of the colour:

- Heads and hair (BSDynamicTriShape, positions published by the Faces feature) get no membrane.
- Lit (`EF::Lighting`), projected-UV and block-out membranes are refused, as in the menu port.
- First person draws no membrane (an enchanted weapon in first person is the common case): the first-person colour epoch needs
  the same draws with its camera.
- The draws read the scene graph and `BSEffectShaderData` live at the render point. The render-thread split needs a per-capture copy
  of each live effect's data (0x88 bytes, main thread, after AE 41390) and the root list in the snapshot.

## Part 2: actor refraction

### Evidence

`refr-diag` and `refr-diag2` configs (pinned scene, refraction 0.8 / 0, `dclf:player-dump` before, on and off):

- The engine side is right. `NiAVObject::SetRefraction` (AE 106513) sets `kTempRefraction` and `kNonProjectiveShadows` on every
  Lighting property and stores the power; for a shared material (`+0x30` 0) it first calls `SetMaterial(property, material, true)`,
  which makes a unique copy (AE `0x1414f7790`: Create, CopyMembers, a unique id at `+0x30`). The dump shows exactly that: the helmet,
  cuirass, gauntlets, boots and the axe get new material pointers; the skin parts (`MaleUnderwearBodyArmor`, head, hands: facegen
  materials that were unique already) keep theirs. After refraction 0 every property's flags are back to their values before, the
  power is 0, and DCLF's set holds every part again (phases `13`, as before).
- What is drawn (native, r1/r2; guest the same from the "off" shot on): with refraction on, the armour parts are gone (the
  refraction warp, right) and the skin parts stay drawn as plain skin (wrong: the engine draws them as refraction too). With
  refraction off, and on and off again, the armour stays gone and the skin stays as it is. Nothing returns.
- The same with the CPU pipeline for every view (`dclf:pipeline=cpu`, r3), so it is not the GPU-driven lists.
- The actor census now includes the player (`SetParity.cpp`): with refraction on it tracks 12 of 25 shapes (20 before), the overlays
  and armour untracked; tracked again after off. Its per-shape fates read "unread" on these frames, so it does not say what the
  armour draws with.

So the parts whose materials SetRefraction replaced vanish for good, and the parts whose materials were already unique never take
the refraction class. Both point at DCLF's handling of the material swap and of the refraction class change for skinned actor
parts, after the flag events (SWF 16, 17, 60) arrive, not at the events.

### Left

**Next**: dump one armour part's DCLF state after "off" (its object slot's pipeline key, material slot key and the material record's
textures, the resident entry), against the same part before refraction; and the skin part's verdict while on (refraction rejected or
taken, `DeriveForward`). `dclf:player-dump` gives the engine side; the DCLF side needs a scene-lane dump by geometry.

## Changes

- `Features/MenuViews`: `View::WorldMembrane`, its client and recipe step, `RenderWorldMembranes`, the world inputs, viewport, frame
  rows and permutation for that view (`MenuScenes.h`, `MenuScenesCapture.cpp`, `MenuScenesDraws.cpp`, `MenuScenesNative.cpp`,
  `MenuViews.h`, `MenuViewsFeature.cpp`); `DrawcallLimitFix::DrawMembranes` and its call in `Deferred::WorldOpaqueEnd`;
  `RecipeTable.h`.
- Diagnostics: `dclf:player-dump=<label>` (`TestHarness.cpp`); the player in the actor census (`SetParity.cpp`).
- cs-test configs: `membranes` (the item's shots), `refraction-toggle` (refraction on, off, on, off with dumps; the runs used its drafts), `membranes-rdoc` (Detect Life, then a RenderDoc capture).
- Each changed .cpp compiles on its own with the build's flags (8 files).
- RE survey: `D:\Dev\engine-re` branch `re/membrane` (worktree `D:\Dev\engine-re-membrane`): effects-controllers (the membrane group's
  place, the attach root, the port's state), actor-appearance (SetRefraction's material copy, its condition and that it stays).

## Runs

Stage `membrane` (Opt, this branch), `CS_TEST_BACKGROUND=1`, displays allowed to sleep. m-runs are `membranes`, r-runs refraction.

| Run | Result |
|---|---|
| m5-d3d11 | reference: fire, Detect Life blue |
| m2-m7 native, m9/m11-m18 guest | passed; draws counted, nothing visible (DIAG builds varied one input each, see Evidence) |
| m8 native (depth off, no blend) | dark red silhouette over the player |
| m12 guest (PropertyColor 20) | orange fire texture over the player |
| m16, m19 guest + RenderDoc | capture triggered, no file before exit |
| r1 native refr-diag | dumps above; armour gone, skin drawn |
| r2 native, r3 native CPU pipeline | on/off/on/off: no change after the first "on" |
| r4/r5 native with parity | census lines; parity fails on the sun cascades' known GPU/CPU difference |
| m20 guest, `CS_DCLF_TEX_STREAM=0` | membranes still invisible |
| fin: d3d11+quick, guest-quick, native-quick, native-d3d12-quick | all passed (native-d3d12-quick against its reference; the others have none, shots looked at) |
| fin: guest, native-vulkan, native-d3d12 +membranes | passed, no fatal; 9 membrane draws a frame in each, nothing visible |

## Decisions

- The world's membranes go through the menu scenes family (its ORG Effect program, latch and client), not through DCLF's records:
  the menu port already computes every membrane constant, and a record-based port needs new rows and an Effect.hlsl bindless
  membrane path. A later port into the forward epoch can reuse `ComputeMembrane`.
- Refusals are logged, not fatal: the world has membranes the port cannot draw yet, and the engine would draw nothing for them
  either.
- The port stays on: its draws are cheap (about 9 a frame with an effect on the player) and draw nothing wrong.

Proposed decision-log line: membrane (R-D2): CS draws the world's membrane group in both graph modes through the menu scenes
family (`cs.menu-scenes.world-membrane`, deferred+water stage after the composite); the draws land but their colour is far too dark
(cause open, RenderDoc next); actor refraction narrowed to DCLF's handling of SetRefraction's material copies and of skinned parts'
refraction class, the engine side and the events are right.
