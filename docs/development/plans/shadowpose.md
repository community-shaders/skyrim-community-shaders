# shadowpose: the player's shadow in a bind pose (not reproduced)

Branch `fix/shadow-pose`, base `77ec79fb5` (decision 407).

## The report

"Periodically, the player's shadow loses its skinned pose, snapping to an axis-aligned default A-pose", in the cs-test
autoload save (the guard fight beside Honningbrew Meadery). The user plays native Vulkan with Improved Camera installed.
Which build they were on is not known: this session's shadowtrace stages (some before 407, some after) or the 12-03 Release
(`ed7fd6251`, before 407).

## What a rigid bind pose needs

A rigid, unrotated bind pose at the player's place is the body drawn without skinning: the vertices in model space, placed
by the object's placement row. Every shadow caster pipeline is built with SKINNED (`CanonicalShadowTechnique` adds it in
every caster mode: 0xD, 0xE and 0xF all carry `kRenderShadowmap` and none `kRenderDepth`), so in the graph modes a draw is
unskinned only when its key slot's technique, as the latch's slot table holds it, lacks bit 0x4 (`Utility.hlsl`,
`DCLFShadowVertex`: `DCLFDrawSkinned`). Wrong palettes do not give it. A zero block collapses the mesh to the world origin.
Another skin's block gives another pose. The presentation blend lerps between two real poses. Palettes cannot be the cause
anyway: main and shadow views read the same frame palettes, and the user saw the body drawn right.

## Can the pre-407 defect give it?

Not as a rigid pose. Before 407, a new key slot's table entry was never written. Its draws read technique 0, which counts as
"not known", so they were skinned with the bucket's pushed vertex layout. Skin weights and indices then decode from other
attributes' bytes: vertex colours as halves (NaN for white), positions as halves, or the next vertex's bytes. That gives
stretched or missing geometry, the "giant stretched head" of `shadowslots.md`. It does not give an unscaled bind pose,
because that needs every vertex weighted 1 on one bone with an identity rotation.

## What was checked

- **Idle in focus-shadow's pinned scene** (native Vulkan, Improved Camera off, AI off, about 2,400 frames in eight 300-frame
  bursts, the shadow in frame): no spike above 2.2, so nothing changed for a frame.
- **The guard fight** (`shadow-pose`, field of view 110 so the shadows stay in frame, Improved Camera on, eight bursts,
  2,400 frames captured): the kept frames around each burst's worst spikes show swings and motion blur. No bind-pose shadow
  was seen. Motion blur makes a one-frame pose change hard to judge by eye in that scene.
- **Per-slot audit, 18,000 frames of the fight** (native Vulkan, Improved Camera on): for every skinned caster input, its key
  slot's entry in the latched table (`ShadowFrame::slotLayouts`, as `UseSlotLayouts` writes it). 9.3 million inputs were
  checked. 0 had a technique without SKINNED, 0 had a slot past the table, 0 had a slot layout other than the geometry's, and
  0 had an input geometry other than the object's.
- **Focus views' members, 6,000 frames of the fight**: each focus view draws its target's members. The only focus-only
  (hidden) casters were one actor's four FaceGen head parts under a helmet, with all-zero palette blocks (shadowslots saw the
  same). Those collapse to the world origin, so nothing is visible. No body part was ever classified hidden.

So in the current build no CPU-visible state leads to an unskinned shadow draw. GPU-only divergence (for example the latch
region not holding what the CPU wrote) was not ruled out, but nothing points at it.

## Kept

- `CS_DCLF_SHADOW_SKIN_AUDIT` (`dclf.shadow_skin_audit`): `ShadowEpochs.cpp` `AuditSkinnedCasters` runs the per-slot audit
  every shadow epoch and logs `[DCLF] shadow skin audit` lines (one warning per bad input, the first 40, and totals every 600
  frames). Off, it costs one static check. It would have caught the 407 slab as "slot past the table".
- `shadow-pose` config (the fight, field of view 110, bursts).

## What is left

- The user's answers: the build, first or third person, standing or fighting, how often, focus or cascade shadow. A DCLF
  capture taken while it shows (its `shadows/` folder, `slots.txt` and `audit.txt`) would settle which object draws it and how.
- With a build after 407 and a repeat, run with `dclf.shadow_skin_audit=true` and look for audit warnings at that time.
- Lab traps: bursts write about 300 PNGs in 48 s while other builds saturate the CPUs, so the step after a burst needs a
  frame wait, not `wait_s = 4`. Configs passed as paths still resolve `extends` and switches from the main checkout, so a new
  switch cannot be set with `--set` or `[env]` until main's `switches.json` has it.
