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
