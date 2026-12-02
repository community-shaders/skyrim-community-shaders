# Known mod issues

Mods that behave differently because of CS's engine changes (native mode, the simulation lane, the job scheduler and the
like). Each entry says which modes are affected, what the player sees, the cause as far as it is known, and how to work
around it in tests.

## Improved Camera SE: collision bumpers missing in native

- **Modes:** native Vulkan and native D3D12. D3D11 and guest are fine.
- **What the player sees:** at some ledges, such as the edge of Riverwood's dock, the player slides off and sinks where
  D3D11 and guest stand on top. In native the third-person camera also sits lower.
- **Cause:**
  - Improved Camera's "Collision Bumpers" widen the player's character-controller shape. With the default profile offsets
    (45 forward, 15 back and to the sides), the shape becomes x ±0.471 and y -0.471 to 0.900 Havok units.
  - In native that widening never happens, and the player keeps the engine's narrow ±0.307 shape. The wide shape reaches
    over a ledge's top face and stands on it. The narrow one only touches the edge's side and slides down.
  - The plugin builds the shape in `BodyBumper::Update` (RVA 0x24C60 in its PDB). That is reached from its
    `HUDMenu::PostDisplay` hook and its `UpdateThirdPerson` hook. One of those callers does not run in native; which one
    is not yet known.
- **Evidence:**
  - D3D11 with Improved Camera off sinks exactly like native (same contact triangle, normal and final height).
  - Every other input is identical across the modes: the controller's radius, height and bound, the proxy position, and
    the dock body and its transform.
  - Ruled out: CBPC, HDT-SMP, the engine's controller construction, and seven of Improved Camera's other call hooks.
- **Next step:** log the two callers of `BodyBumper::Update` in native to find the one that stops.
- **Workaround for tests:** turn Improved Camera off in every mode when comparing player height or footing across modes.

Found by lead vis2 on 2026-11-30 (notes: [plans/vis2.md](plans/vis2.md)).

## Simple Dual Sheath: sheathed left-hand weapon missing in guest and native

- **Modes:** guest and native Vulkan (native D3D12 not checked; it shares the DCLF path). D3D11 is fine.
- **What the player sees:** dual-wielding two swords, the left-hand sword is missing from its sheath on the right hip once
  sheathed. Drawn, both swords show.
- **Cause:** the mod shows the moved weapon with a direct store to its hidden bit, which SceneWriterFramework does not see
  (external-mod-requirements.md, Simple Dual Sheath). The DCLF mirror parity run names the node: `'Weapon (00012EB7)': hidden`,
  six misses. `src/Compat/SimpleDualSheath.cpp` now reports the show (the misses go to 0), but the sword is still not drawn: the
  geometry attached under a hidden node and shown by a plugin `Write` is not taken into DCLF's drawn set. Forcing every actor
  hidden verdict to be retaken each walk did not draw it either.
- **Next step:** follow the weapon's geometry through DCLF's attach walk (`TrackSource::AttachEvent`) and the hidden drain
  (`DrainHiddenEvents`, `hiddenDependents`) after the `SWF_EVENT_SCENE_WRITE` hidden update.
- **Evidence:** runs `1202-062425-*-ca-sds` (d3d11, guest), `1202-062055-*-ca-par-sds` (native, parity),
  `*-ca-sds-fix5` (native, parity with the workaround); the walk shots.

Found by lead compat-actors on 2026-12-02.

## Improved Camera SE: first-person body parts flicker in native

- **Modes:** native Vulkan and native D3D12. D3D11 and guest are fine.
- **What the player sees:** in first person, looking down at the body, the parts Improved Camera hides (the head and hair,
  the bow and quiver) show for one game update now and then.
- **Cause:**
  - Improved Camera hides those parts by setting their local scale to 0.001 from its hook on the call of `RenderShadowMaps`
    in `Main::Draw` (AE 36559 +0x2EC).
  - Native's render half calls that point, so the plugin's detour and its shrink run on the native render thread.
  - DCLF checks for the shrink (its late poses) on the game thread at the end of the game half. When the check misses the
    shrink, that update's ticket has no late-pose plan and its renders draw the parts at full size.
  - The plugin also writes the player's node scales from the render thread while the game thread animates them.
- **Evidence:** cs-test config `fp-body-ic`. Native's bursts show the parts popping in (251 flickering tiles in one run);
  guest's show none.
- **Possible fixes, if it is taken up:** run the plugin's +0x2EC detour on the game side in native; have the late poses read
  the plugin's intent rather than the live scale; or the view-mask API that `Api/LatePoses.h` stands in for.
- **Status:** not to be fixed for now (user, 2026-12-01).

Found by lead fp-race on 2026-11-30 (notes: [plans/fp-race.md](plans/fp-race.md)).
