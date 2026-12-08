# particleshader: effect particles as DCLF scene objects in the forward epoch

Leads pshader, pshader2 and pshader3, 2026-12-08, branch `feat/particle-shader` from `org_integration` 913f0bb18e. It replaces
[particles.md](particles.md)'s two paths (guest's `DrawParticleShaderTriShape` detour and native's `TicketPart::EffectParticles`)
with one: a shader effect's particle shader geometry (`BSParticleShaderGeometry`, type 11, `BSParticleShaderProperty`) is a member
of DCLF's main scene, drawn by the forward epoch in every graph mode. How it works now is in
[dclf-architecture.md](../dclf-architecture.md), "Particle shader geometry".

## What was built

- **Core plumbing.** Any geometry type can size its own palette block (`GeometryTypeContribution::paletteUnits`). An object class
  `ParticleShader` with a category root. A port rule `propertySnapshot`: the property is the material, and its port snapshot is
  taken from it. A frame value item class for the rows.
- **The class** (`Features/ParticleShader`): the effect particle root (AE 400800, SE 514640) is the category root. The census
  logs the root, its children and each geometry's verdict under `CS_DCLF_STATS`.
- **Snapshots.** A thunk after `UpdateDownwardPass` (vtable slot 0x2C, AE 107058) copies each followed geometry's quads, property
  bytes and world into a triple-buffered record. The palette rows producer takes the newest snapshot that fits the block.
- **Port, program family and rows.** Material port kind 3 (technique bits, two textures, samplers as `SetupGeometry` sets them).
  `ProgramFamily::ParticleShader` builds Particle.hlsl's `DCLF_BINDLESS` build (techniques 0-3). The rows class writes a 12-row
  header (fVars0-4, Color1-3, Velocity, Acceleration, Wind, ScaleAdjust and the quad count), then the quads. ScaleAdjust and VParams
  are frame globals (`particle-shader`). One quad-pattern index buffer per capacity bucket.
- **Forward phase.** Particle shader lanes draw last in the forward epoch's order (`kLaneForwardLast`), as the engine draws them
  last among the grouped alphas.

## Defects found on the way

- `VertexAttributesOf` gave the Particle stages a POSITION stream, so every Particle pipeline failed its attribute check (b3172fd726).
  Family pipeline failures now have their own log budget (1beedf5563).
- Core captures the property at attach, before `TESEffectShader`'s first update sets its textures, technique and blend flags. The
  writer recaptures the property and the alpha the first time it sees them, and whenever they change (04c0853499).
- The effect's second geometry is attached before its shader property is set, with no event. The writer pushes a leaf update for a
  geometry no record follows yet (d6774b62a5), and a leaf update whose property differs from the cached verdict's reschedules it
  (d044be78c5). Before that it stayed `not-lighting-shader` and the engine drew it in guest.
- Not particle work, found here: c75f3aa4be put `DCLFTreeLodWind` at t99 in Lighting's pulled vertex stage, outside the vertex
  layout (t121-t127). Every such Lighting pipeline failed and about 12000 objects stayed withheld with nothing drawing them. The
  vertex range is now t99-t127 (347faf76f5).

## Deviations from the design

- Core's draws are 16-bit indexed, so one bucket's quad pattern names at most 16384 quads. Above that a geometry draws its first
  16384 and warns once. The engine's own quad list holds 0x800.
- Particle keys are two-sided: the quads face the camera and the engine's winding was not confirmed.
- A geometry's block holds at least one quad, so a geometry with no quads at attach is still followed.
- A renderer-only update (palette units growth) reclassifies the geometry (51f6fa7991).
- The first use of a depth-tested key waits about 0.85 s for its pipeline (built on demand). It is in the manifest after one run.

## Deletions (phase 7)

`EffectParticles.cpp`, the `DrawParticleShaderTriShape` detour and its observe mode (`CS_DCLF_EFFECT_PARTICLES_OBSERVE`),
`TicketPart::EffectParticles`, native's two calls in `RenderWorld.cpp`, the Particle half of the precipitation family (techniques,
slot reads, the ring read) and of Particle.hlsl's ORG build, and the switch `CS_DCLF_PARTICLE_SHADER`. The precipitation stage run
grows with no maximum (`kMaxRunDraws` is gone); `CS_DCLF_PRECIPITATION_DRAWS` sets where it starts.

## Open questions

- Q1: whether SWF's hooks cover every detach under the root. Pruned records and the census's detach counts suggest so.
- Q5: whether forward write mode 1's attachment masks match the engine's second target (the TAA mask).
