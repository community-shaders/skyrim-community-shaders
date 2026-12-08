# particles: actor effects' particle glow in graph modes, and the native effect capture (phase 2, R-D3)

**Replaced** by [particleshader.md](particleshader.md) (2026-12-08): the particle shader geometry is now a DCLF scene object drawn by
the forward epoch. The guest detour of `DrawParticleShaderTriShape`, `EffectParticles.cpp` and `TicketPart::EffectParticles`
described below were deleted, and the precipitation family draws only the rain and snow again. The engine facts below still hold.

Lead particles, 2026-12-01, branch `fix/effect-particles` from `org_integration` b97f9e915; continued by lead particles2 after the
12:48 PC reset (a hardware or power reset, not this code). Item from
[dclf-open-defects.md](../dclf-open-defects.md): "Actor shader effects lose their particle glow in graph modes". Follows
[membrane.md](membrane.md) round 2, which found that the glow is the effect's particle shader geometry.

## Cause

A `ShaderReferenceEffect`'s glow (Detect Life's blue particles, a fire hit's flames) is drawn by the `TESEffectShader`'s particle
shader geometry (`BSParticleShaderGeometry`, geometry type 11, `BSParticleShaderProperty`). The engine draws it through the grouped
alphas (AE 107673 `+0x1F3`, geometry dispatcher AE 107637 case 11) with `DrawParticleShaderTriShape` (SE 75490 / AE 77277), which copies
the geometry's CPU quads (48-byte vertices) into the dynamic ring and draws them with the renderer's quad index list. In graph modes
that draw went to the engine's context and was dropped. The precipitation family latched only `DrawTriShape` ENVCUBE draws.

Engine facts (Ghidra, AE, SE matched):
- Every effect geometry hangs under one node (AE 400800 / SE 514640), made by `TESEffectShader` (AE 17325) and updated by AE 17341
  (a job, AE 39097): it prunes empty geometries and calls `NiAVObject::Update`, whose `UpdateDownwardPass` (AE 107058) writes the
  quads under the geometry's lock.
- `BSParticleShaderProperty::GetRenderPasses` (AE 107044): technique = greyscale colour (`+0x89`) bit 0 | greyscale alpha (`+0x8A`)
  bit 1; no pass without vertices, or with an emitter (`+0x190`: precipitation).
- `BSParticleShader::SetupTechnique` (AE 108346): VS b0 ScaleAdjust = (1/s, (W/H)/s, 1, 1), W/H the render target manager's screen
  size (AE 411453/411454, SE 524972/524973), s a `BSShaderManager::State` float (AE 391777, SE 513786).
- `BSParticleShader::SetupGeometry` (AE 108347) for techniques 0-3: VS b2 WorldViewProj, fVars0-4, Color1-3, Velocity, Acceleration,
  Wind (in the geometry's space unless `+0x88` world space) from the property; PS b2 ColorScale = VParams (AE 390973) * `+0xF0`;
  depth mode test (`kZBufferTest`) and write (`kZBufferWrite`); t0 the texture (filter 2), t1 the palette (address 0, filter 1).
- `+0x174`/`+0x178` (texture counts) are read as integers, not floats as CommonLib names them.

## Changes

- **Guest** (`PrecipitationCapture.cpp`): a detour of `DrawParticleShaderTriShape` takes the Particle techniques' draws into kMAIN:
  it copies the quads into the dynamic ring (the engine's own map, the graph's ring needs no unmap), latches them with the quad index
  list and draws them with the precipitation client, as the ENVCUBE draws are. `Particle.hlsl`'s ORG build pulls the 48-byte layout
  for the Particle techniques and reads the vertex technique for the colour conversion (the program takes the pixel descriptor's
  defines). The client declares the ring read; a stage run holds 32 draws.
- **Native particles** (`EffectParticles.cpp`): a ticket part, `TicketPart::EffectParticles`, taken in the game half: each shown
  geometry under the particle root with its quads (copied under its lock), the property's bytes `+0x30..+0x190`, world transform,
  alpha property and texture views, plus ScaleAdjust and VParams. The render half computes the constants (`ComputeEffectParticleRows`),
  states and textures and draws through the same client right after native's blended draw (`RenderWorld.cpp`), where the engine's
  grouped alphas would draw them. Its viewport is the world pass's from CS's frame (`FrameViewport` with the post-resolve's shift
  window): native's RenderWorld writes no shadow state, and `LatchViewport` outside a `WorldPass::Scope` read the engine's stale
  full-size viewport, which drew the glow 1.5 times too large, down and to the right (q1/q2 against q3). A draw it cannot make is
  logged once per reason.
- **Native membranes** (`MenuScenesNative.cpp`): a ticket part, `TicketPart::WorldMembranes`. The game half walks every shader
  effect's attach root (shown geometry, switch nodes' active child) and copies each membrane geometry: the geometry held by an
  `NiPointer` (its renderer data and skin partition buffers), the effect data held (`BSTSmartPointer`, for its textures) with a byte
  copy of its values, the material's normal and diffuse textures held, world and previous world, bounds, the property flags, the
  alpha property's flags and threshold, the drawn partition mask, and a skinned shape's palettes (`BoneRows` after
  `SkinPalettes::Update`). The render half culls the copies by the frame camera and draws them through the menu path's
  `ComputeMembrane`, `MembraneStateOf` and `AddEffect`, which now read a `MembraneFacts` view: the geometry's values now (guest and
  the menus) or the copy's (native). Native's fog and technique rows come from `FrameGlobals` (the game half's). Captures are
  released on the game thread (a capture is kept until the render half lets it go), so a geometry's or texture's last reference never
  drops on the render thread.
- **`CS_DCLF_WORLD_MEMBRANES`** is on by default in both graph modes; `0` turns the world membranes off; `live` is gone. The
  `membranes` and `membranes-rdoc` configs no longer set it; `dclf-validation.md` and `switches.json` say so.
- **Check** (`CS_DCLF_EFFECT_PARTICLES_OBSERVE=1`, diagnostic): in guest, computes the native constants from the live geometry at each
  draw and compares them with the engine's bound constants; logs each distinct engine state once.

## Evidence

Shots of the `membranes` config (player rectangle means and by eye) against D3D11 (`mm2-d3d11-mem`):
- Guest (p1, q5-guest): the fire hit's flames and Detect Life's blue glow match D3D11's. The observe check gives a worst relative
  difference of 0 between the native constants and the engine's bound ones (p1).
- Native-vulkan, before the viewport fix (q1, q2): the glow drawn, but 1.5 times too large, down and to the right. Placement
  diagnostics gave identical world rows, eye and view-projection in guest and native, so the constants were right and the viewport
  was not. After it (q3, q4): flames and blue glow where D3D11 draws them.
- Native-d3d12 (q5-d3d12): the same.
- Native membranes from the copy (q4): 9 membrane draws a frame, as with `live` (q3) and in guest. The player rectangle means match
  q3 within the particles' frame-to-frame noise (third 95.8/85.2/71.6 against 96.1/85.5/71.8, weapon 93.4/82.9/69.9 against
  93.2/82.8/69.9). The membranes are faint by design (membrane.md, round 2), so the shots show mostly the particle glow.
- Read detector (q4, `CS_SNAPSHOT_DETECT=1`): render-half reads of game-mutated objects record-time 0.00, other 0.00. With `live`
  (q3) the membranes gave 1.00 Data, 1.00 Player and 0.66 Scene reads a frame, plus 0.66 ShaderManagerState (`SampleTechniqueInputs`
  on the render thread); all gone.
- quick in the four modes passed (native-d3d12-quick against its reference: correlation 0.973, 0 wrong tiles; the others have no
  reference and look as the director's runs do, d3d11's start shot dark as in dir3's). refraction-toggle passed in guest and
  native-vulkan: on1late and on2 invisible, off1 and off2 whole.
- The changed .cpp files compile on their own with the unity objects' flags (7 files).

## Left

- The first draw of a new effect particles technique goes to the engine, and graph modes drop it, while its ORG program builds
  ("its ORG program cannot be built", once per technique, one frame).
- Membranes still left out, as before: heads and hair (`BSDynamicTriShape`), lit, projected-UV and block-out membranes, and first
  person (membrane.md, "Left").
- A copied membrane keeps its geometry, effect data and material textures alive until the render half lets the capture go; the
  material itself is read through the held geometry, so a material swapped in that window is read as the new one.

## Decisions

- The effect particles go through the precipitation family (its client, program and latch): the Particle techniques are
  `BSParticleShader`'s, Particle.hlsl already has the ORG build, and the grouped alphas draw them where the rain draws.
- Native's membranes reuse the menu path's code through a facts view instead of a second port: one set of constants for the
  menus, guest and native.
- Guest keeps the live walk for membranes: its render point is on the game thread.
- `CS_DCLF_WORLD_MEMBRANES` default on, `live` dropped: native reads no live state now, so there is no racy mode to keep.

Proposed decision-log line: particles (R-D3): actor effects' particle glow drawn in graph modes (guest: DrawParticleShaderTriShape
latched by the precipitation family; native: TicketPart::EffectParticles drawn after the blended draw); world membranes drawn in
native from TicketPart::WorldMembranes, the game half's copy; CS_DCLF_WORLD_MEMBRANES on by default, `live` dropped; render-half
game-mutated reads stay 0.

## Runs

Lead particles (stage `particles`): p1-guest (guest+membranes, observe), p2-nvk (native-vulkan+membranes; no glow: built before
the native draw ran).

Lead particles2 (stage `particles2`, Opt, `CS_TEST_BACKGROUND=1`, displays allowed to sleep):

| Run | Result |
|---|---|
| 1201-184047 q1-nvk | passed; native glow drawn, misplaced (viewport) |
| 1201-184921 q2-nvk, 1201-185024 q2-guest | passed; placement diagnostics equal in both modes |
| 1201-190241 q3-nvk (detect) | passed; glow placed right; `live` membranes' game-mutated reads |
| 1201-191539 q4-nvk (detect) | passed; membranes from the copy, game-mutated reads 0 |
| 1201-191704 q5-guest, 1201-191846 q5-d3d12 (membranes) | passed; glow and membranes match D3D11 |
| q5: d3d11+quick, guest-quick, native-quick, native-d3d12-quick | passed |
| q5: refraction-toggle native-vulkan, guest | passed |
