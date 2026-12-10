# rel-camfix: the Camera Latency Fix feature (early poll and late look)

Lead `rel-camfix`, round `rel`, branch `rel/camfix` (base `org_integration` c937176b2), stage `rel-camfix`. Decision 278. Optimized
build (`build/Opt`: the Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF`), RTX 5080, native Vulkan unless noted. Other leads built
during some runs (`cpu_load` saturated for parts of them).

## 1. What was built

A Beta core feature, "Camera Latency Fix" (`CameraLatencyFix`, `features/Camera Latency Fix/` with `CORE` and
`Shaders/Features/CameraLatencyFix.ini`, `Version = 0-2-0`, `Beta = True`). Beta core features are off by default, so users (and
tests: the `camfix` config) turn it on at boot. Settings (bound `CS::Setting`s, read with `.Adopted()` on both threads):
`EarlyPoll`, `LateLook`, `UnlockThirdPersonYaw`, `RawInput`. UI strings through `T(...)`; a Debug section
(`Util::DebugSection`) with the early poll's, the input thread's, the tap's and late look's counters, and whether third person's yaw
is unlocked.

| File | What |
|---|---|
| `src/Features/CameraLatencyFix.{h,cpp}` | the feature: settings, UI, Debug section, install (`PostPostLoad`; not in VR) |
| `src/Features/CameraLatencyFix/UpdateChain.{h,cpp}` | early poll (every mode); calls late look's `Apply` after it |
| `src/Features/CameraLatencyFix/InputTap.{h,cpp}` | the one reader of the mouse device (native) |
| `src/Features/CameraLatencyFix/LateLook.{h,cpp}` | CS's look application, the `LookCamera` snapshot block, the render-side correction (native) |

### 1.1 Early poll (every mode)

`PlayerCharacter::Update` (vfunc 0xAD) polls input at its start (`PollInputDevices`, SE 67315 / AE 68617, with the job's frame
delta SE 523661 / AE 410200) when the update runs the frame jobs (`UI::numPausesGame == 0` and not `Main::freezeTime`: the same
condition Main::Update starts them with; paused and frozen updates keep vanilla's inline poll). The "Poll controls" job (SE 35575 /
AE 36578 +0x23, a tail jump, bytes checked) skips its poll after an early one: one poll an update, one update sooner. SE checked
in Ghidra: the job body is identical (tail jump at +0x23), Main::Update gates StartFrameJobs and the inline poll the same way.
The `CS_LOOK_SAME_UPDATE` experiment is deleted (bits 0, 1 and 2, with `StallProbe::BeforeCapture`); the probe's look hops stay
(now with the player's and the camera's pitch).

### 1.2 Late look (native only)

- **Input tap.** `BSWin32MouseDevice::Poll`'s call of `BSDirectInputManager::GetDeviceState` (SE 67491 +0x5F, AE 68802 +0x74,
  bytes checked) goes to the tap. Every real read (the game's and the render side's) does the engine wrapper's Acquire, Poll,
  GetDeviceState under one mutex (a device call, not a frame wait) and adds to running totals; the game's read gets the counts
  since it last read, so it still sees each count once. The render side reads only while the game's own reads succeed (a window in
  the background reads nothing). Test counts and the gamepad's look are "virtual" counts, consumed at the poll that applies them.
- **CS applies look input.** Late look on, the early poll always runs, and `LateLook::Apply` follows it in `PlayerCharacter::Update`,
  before the player's update. It takes the tap's consumed counts since the last Apply and, while the camera follows look input,
  turns the camera's target (`PlayerCamera::cameraTarget`: the player, or the mount) itself: heading through `Actor::SetHeading`,
  pitch through `Actor::SetLooking` (SE 36602 / AE 37610, which clamps to the game's limits; a rider then takes the mount's pitch,
  as `PlayerCamera::ApplyPitchInput` does), or third person's free rotation (`freeRotation.x` and `.y`, `.y` held within 90 degrees
  of the target's pitch as `ThirdPersonState::HandleLookInput` holds it). Then it clears `PlayerControls::lookInputVec`, so the
  movement agent, the camera states and camera mods apply nothing more. While the camera does not follow look input (menus, the
  console or dialogue, camera states other than first person, third person and mount, kill moves, the animated camera, controls
  or looking disabled) Apply leaves the look vector to the game.
- **Gains.** Fixed, from the game's settings: yaw `fMouseHeadingSensitivity * fMouseHeadingXScale * pi` (the player's movement type
  turns at 180 degrees a second for a look vector of 1, and the agent integrates mouse x, scaled over the poll's delta, over the
  update); pitch `0.1 * fMouseHeadingSensitivity * fMouseHeadingYScale` scaled by world FOV / 80 below 80 degrees, signed by
  `bInvertYValues` (`ApplyPitchInput`'s gain); both times `fHorseHeadingMovementMult` when mounted. Free rotation uses the same gains
  (the game's own free rotation turns at 3 a second and scales pitch by the frame time).
- **Third person's yaw unlock.** With `UnlockThirdPersonYaw`, or always while `TrueDirectionalMovement.dll` is loaded, Apply keeps
  third person's `freeRotationEnabled` set, so yaw input turns the camera around the character and the heading is left to the game
  and its mods. TDM's own camera handling gets no look vector: CS replaces it.
- **Block.** `LookCamera` (BlockId `LookCamera`), captured in the game half: the lock and every reason found (setting off, not a
  world frame or paused, the menu and camera reasons above, or the update's Apply having left look input to the game), the counts
  Apply took through, the gains, CS's angles (the target's heading and pitch, free rotation added as `UpdateRotation` adds it), the
  snapshot camera's angles, third person's orbit pivot (`thirdPersonCameraObj`'s world position), and the game-driven turn: the
  change in CS's angles Apply did not make, which the presentation blend spreads.
- **Render side.** `FrameCamera` takes the render frame's main camera once a render frame (`TakeDrawn`): the snapshot's, turned
  by how far it stands from CS's angles (first person's camera follows the 3D root an update late, third person's chases the
  heading) plus the counts read since Apply (yaw about world up, elevation about the camera's right axis, held inside 90 degrees;
  third person orbits the pivot). The per-frame block keeps the snapshot's eye as `CameraPosAdjust` and carries an orbit's move as a
  view translation, so every camera-relative row stays right. Previous camera = last drawn, as before (rule 9), so motion vectors
  and TAA follow. `FrameCamera::View()` hands the turned view to render-side readers that cull or place by the camera: Sky,
  water's scene passes, Light Limit Fix's shadow light selection, volumetric lighting's volume, texture streaming, occlusion maps'
  height. Nothing on the game side reads it. `HistoryBreak` renders draw the snapshot camera.
- **First person.** First-person geometry drew with the main view's b12 (the first-person view had no frame constants of its own
  because it draws into the main depth). Late look then moved the arms with the world and snapped them back at each snapshot
  (measured in bursts: the axe shifted 15 px with the ground on repeats, back 17 px on the fresh snapshot). The view now owns its
  frame constants like the reflection faces (`OwnsFrameConstants` true for every view), so each face draws with its own camera
  block: the first-person camera the game half took. Bursts: the axe holds within the idle sway (0 to 4 px) while the ground turns.
- **Portals.** The portal walk runs at the drawn camera, so rooms at the edge of a turned view have programs. DCLF's main cull is
  render-side and follows the drawn camera.
- **Gamepad.** The right stick's processed look vector at each poll becomes the counts that would turn as far (x times the poll's
  delta over sensitivity and x scale), consumed at that poll. So the stick gains the engine's update of lag, at the update rate;
  no extrapolation between polls.
- Frame generation and Reflex: unchanged (markers keyed as before; generated frames take the drawn camera through `Post()`).

### 1.3 Test hooks

`look <x>[,<y>]` / `step:<x>[,<y>]` (y down, as the mouse) applies counts as LookHandler and PlayerControls would (sensitivity,
scales, the poll's delta, invert) and consumes them through the tap. The probe's renders carry `drawn_yaw`, `drawn_pitch`;
`stall-looks.csv` has `counts_y`; `stall.py` adds "look steps, drawn camera". Configs: `camfix` (the feature on, composable),
`camfix-turn` (steady turns with bursts mid-turn and at the stop in both povs, pitch steps).

## 2. Latency (latency-look, step's poll -> first Present that shows it, p50 ms; probe on)

| | off | early poll | early poll + late look (drawn camera) |
|---|---|---|---|
| cap 60 | 38.3 | 26.0 | **4.1** (1.5-7.9) |
| cap 30 | 67.9 | 45.2 | **9.2** (2.0-14.7) |

Measured with the earlier design (the game applied look input; late look predicted it from a latch and learned gains, with a
residual of 0.000 deg mean, 0.001 max). Test counts arrive at the poll, so a real mouse's counts read between polls show still
sooner. Not yet re-measured with CS applying look input.

## 3. Runs (stage rel-camfix, the worktree's cs_test.py: the main checkout's configs and switches.json lack the feature)

| Label | Config | Result |
|---|---|---|
| look60-on, diag1, diag2 | native-vulkan+latency-look+camfix, probe | passed; found the chase-lead double count (C-1), then residual 0 |
| turn30, fpdiag, turn30b | native-vulkan+camfix-turn+camfix+cap30 | passed; found the first-person arms on the main b12, fixed (turn30b) |
| fps | native-vulkan+first-person-switch (feature off, first-person frame constants) | passed (shots within tolerance of the references) |
| l60-off / -early / -both | native-vulkan+latency-look (+camfix), probe | passed; section 2 |
| l30-off / -early / -both | native-vulkan+latency-look+cap30 (+camfix), probe | passed; section 2 |
| s-nq, s-gq, s-dq | native-vulkan / guest / d3d11 +quick+camfix | passed |
| s-mvec, s-fps, s-cap30, s-cap240, s-cadence, s-menus | native-vulkan+ mvec-turn, first-person-switch, update-cap30, update-cap240, cadence-drop-cells, menu-scenes, +camfix | passed |
| s-d12 | native-d3d12-quick+camfix | passed |
| s-interior | native-interior+camfix (the portal guard band) | passed |
| s-turn60 | native-vulkan+camfix-turn+camfix | passed; residual 0.000 mean over 904 updates, pitch learned -0.00102 rad a count |

Bursts: arms locked to the screen while the world turns (turn30b: the axe moves 0-4 px, idle sway, while the ground moves 16 px
a render); no step back at fresh snapshots or at the stop (third-stop, first-stop spikes under 4). Not run: guest and d3d11 for
anything but quick (late look is native only; the early poll is the same code in every mode).

## 4. Decided by the agent, to confirm

- C-1. CS applies look input itself (the game's consumers get a cleared look vector) and the render side draws at CS's angles, so
  no latch, residual monitor, learned pitch or largest correction remains. Camera mods that reshape look input lose their effect
  while late look is on; that compatibility was given up on purpose.
- C-2. Third person always orbits the pivot (camera collision is not re-run): a turned view can swing into a wall until the next
  snapshot.
- C-3. The yaw gain assumes the player's movement type turns at 180 degrees a second for a look vector of 1 (measured), and the
  mount's look turns at the same rate times `fHorseHeadingMovementMult`; the game's own mount turn speed comes from the mount's
  movement type.
- C-4. First person's view owns frame constants (a DCLF change outside the feature). It also makes native draw first-person
  geometry with the first-person camera, as the engine does; the arms' screen position differs from the old native reference
  within the shot tolerance. Compare with d3d11 shots before accepting new references.
- C-5. The third-person yaw unlock without TDM leaves the character's turning to the game's free rotation (the character turns
  toward the camera as it moves).
- C-6. The mouse is read on the render thread under a mutex shared with the game's poll (microseconds); a 1 kHz input thread was
  not needed.
- C-7. Beta 0-2-0 (director's default): the feature is off until turned on at boot.

## 5. Open items

- Gamepad look between polls (extrapolation) is not done; the stick gains the latency but not render-rate smoothness.
- Sun cascades and caster selection are not widened by the guard band; watch shadow edges during fast turns.
- CS-owned look has not been run in game yet: first and third person, mounted, the yaw unlock with and without TDM, and the latency
  table of section 2.
- The `CameraLatency` namespace names the helpers (the feature struct owns the `CameraLatencyFix` name).
