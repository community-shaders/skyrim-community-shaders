# fp-arms: first-person arms in the wrong place in native

Lead `fparms`, 2026-12-10, branch `fix/fp-arms` from `feat/render-camera` e153754121. Stage `fparms` (base AIO `CS AB nfg-opt`,
with `CS AB panflick`'s DXVK and Streamline DLLs: nfg-opt's DXVK lacks `dxvkSetForeignObjectResolver`, so guest never loaded).
Improved Camera SE off in every run (`fp-arms.toml`'s `game.mods_off`).

## The report

With a weapon drawn in first person, the arms sometimes look wrong and sit in a different place than in plain D3D11.

## Cause

Native drew the first-person view from the world camera's eye, not the first-person eye.

- The engine draws first person from `DrawWorld +0x00` (`firstPersonNodePosition`, AE 415027), with the world camera's rotation
  (`FUN_1414cb020`; `skyrim-engine-notes.md`, "The first-person view"). That eye is the first-person node's position, not the world
  camera's: standing still they agree, but while the player runs the first-person eye is 14-18 units ahead of the world camera
  along the view (17.0-17.7 in the steady run).
- Native's `FirstPerson::CaptureCamera` took the eye (`CameraPosAdjust`) from the drawn main camera (`FrameCamera::View`, decision
  414's change to draw first person with the presentation blend and late look). The game half's taken eye (`firstPersonCamera.eye`)
  was dropped.
- So while running the arms and weapon were drawn about 17 units farther from the eye than the engine draws them: smaller, higher
  on screen, the sword upright with its hilt and the left hand in view, where D3D11 shows the running pose's large, tilted blade.
  Standing still and turning in place showed no difference (the offset is zero).
- Guest is right: it draws from the engine's own camera and DrawWorld's eye (the else branch of `CaptureCamera`).

### Ruled out

- The camera's rotation and frustum: the taken first-person camera's rotation equals the snapshot's main camera, and its frustum
  (l/r 0.8391, t/b 0.4720, near 5) equals the engine's first-person camera at `Main::RenderFirstPersonView` in d3d11 and guest.
- The pose: the first-person nodes (WEAPON, hands, forearm, Camera1st) in the main camera's space at the snapshot capture agree
  across d3d11, guest and native, still and running. The first-person shift moves them by the root's translation only, so the rows
  sampled at Kick are the ones the engine draws.
- FrameValues' first-person blend: the ticket's sample camera always equals the live world camera at Kick, and the placing camera
  is the blend of the two samples' cameras at the render's alpha.
- Single still shots do not compare: the idle sway moves the sword several units between shots of the same mode.

## Fix

`fix(native): first person draws from its own eye`

- `Native::Scene::TakeFirstPersonCamera` (game half, after the first-person shift) also takes the first-person eye's offset from the
  world camera, in the world camera's space (`FirstPersonCamera::eyeOffset`).
- `FirstPerson::CaptureCamera` (render half) puts the eye at the drawn camera's position plus that offset turned by the drawn
  rotation. The rotation stays the drawn camera's. FrameValues still places the members by the drawn main camera, so their world
  positions are unchanged and, from the new eye, they sit where the engine draws them.

The offset is the ticket's (the newest update's); the members blend between two samples. The offset changes by about a unit
between updates while running, so the mismatch on a blended render is under a unit.

## Evidence

Config `fp-arms` (new): the scene pinned as `first-person`, an iron sword drawn, a shot and a 30-frame burst still, turning (look 6),
and running west on the game's auto-move (`route` 4000 units, about 330 units a second). Bursts at 4K save every 3-10 updates, not
consecutive frames.

- `d3d11+fp-arms [fparms-diag6]` (reference): run shot and burst show the large tilted blade from the lower right, no hilt.
- `native-vulkan+fp-arms [fparms-fov60]` (before; a diagnostic build, the native draw unchanged): every run frame shows the
  upright sword, the hilt and the left hand. The log's first-person eye less the snapshot camera: (-17.4, 0.0, 0.0) world while
  running west, 0 standing.
- `native-vulkan+fp-arms [fparms-fix]`: the run frames match d3d11's (large tilted blade, no hilt, no hand). Still and turn shots as
  before.
- `guest+fp-arms [fparms-fix]` and `native-d3d12+fp-arms [fparms-fix]`: the run shots match d3d11's too. Guest was already right
  (it draws from DrawWorld's eye); its run burst shows no hilt or hand either.
- All four runs passed; their still and turn shots show no change from before.

## Decisions taken alone (the user was away)

- The fix keeps the drawn camera's rotation and only moves the eye; it does not move the first-person rows (they stay world
  positions placed by the drawn main camera), so the world pass and the arms agree on where the arms are.
- A different first-person FOV (`fov 80 60`, `fDefault1stPersonFOV` in Prefs) did not change the lab's frustums, so a first-person
  FOV unlike the world's is not tested. The code already takes the first-person camera's own frustum.

## Left

- Bursts at 4K are not consecutive frames; a one-frame defect while running would need a smaller window or the grid mode.
