# waterrefl: water reflections in motion

User report (12-03): water reflections slide and snap back as the camera moves, mostly when pitching and from a distance, seen
at the river outside Whiterun. The user's session: native Vulkan, DLSS, no frame generation, about 97-119 fps against the 60 Hz
update rate, usually third person. Camera Latency Fix (late look) is a Beta feature, off by default.

## What reflects in the water

- The engine's reflection cube (two faces a frame, placed at the player's eye). It is sampled by direction, so pitch does not
  move it.
- Screen-space reflections (`ISReflectionsRayTracing`, kSSR). This is the only part that depends on pitch. At the Honningbrew
  river the dark band of the bank's reflection is SSR: with `DynamicCubemaps.EnabledSSR=0` it disappears.

## Cause found and fixed

The ray march works in view space. Depth and projection come from the frame block, which holds the drawn camera (the snapshot
camera placed by the presentation blend and turned by late look). The water's up direction in view space (the step's row 1,
`DefaultNormal`) came from the snapshot camera's view (`MainCamera().view` in `ReadReflections`). When late look turns the pitch,
the two differ, and each reflection ray tilts by twice the correction. `ReadReflections` now reads `Snapshot::FrameCamera::View()`
in native mode (commit 7794363cc). Guest reads the engine's camera data, so it is unchanged. Native D3D12 shares the native path.

Heading changes (the presentation blend's yaw, late look's yaw) leave the up vector alone, so only pitch was affected.

## Evidence

Burst PNGs were copied while each run went (the harness prunes all but a few). The measure: per frame, the vertical shift of a
land band and of the water band below it (kymographs and per-pair step differences, scratch tools).

- Late look, first person, cap 15, `mouse rate:0,300` (late look corrections mean 1.25-1.29 deg, max 2.3): at the river
  (wr-rb base, wr-rf fixed) and at Lake Ilinalta (wr-sb, wr-sf) the water band tracked the land within 1 px across repeats,
  before and after the fix. Step change at snapshot boundaries against repeats, water band: base 3.71/3.34, fixed 3.39/3.21.
- Third person, `look` pitch, Lake Ilinalta: native and d3d11 tracked the same (wr-t3n, wr-t3d), also at cap 30 uncapped
  (wr-t3c).
- Third person at the river with DLSS, uncapped (about 2.3 renders an update): interpolation on (wr-ion) and off (wr-ioff)
  show no water-only lag; water against land change ratio about 1.2 in both.
- native-d3d12 water-pitch with the fix: passed (wr-d12).

So the fixed mismatch is real but its effect was not visible in these scenes, and the user's slide was not reproduced.

## Left

- Third-person pitch is not blended across repeats. The presentation blend keeps the newest rotation and blends the boom offset
  in camera space, so pitch moves only on a snapshot's first render: at the river with no upscaler and interpolation on
  (wr-nn2), the land band changed 13.9 on fresh renders against 6.5 on repeats (6.5 is the noise floor: with interpolation off
  repeats read 4-6). At about 2x render rate this is a 60 Hz step of the whole view. With DLSS, water history that lags the step
  (no reactive mask is given for water; reflections move with a different parallax than the surface when the camera's orbit
  moves it up or down) could read as reflections sliding and settling. Not confirmed; blending pitch is a design question
  (decision log, the 12-02 call that kept rotation immediate).
- `RunLensFlares` places flares with the snapshot camera, not the drawn camera (same class as the SSR row; not checked).
- A short screen recording from the user would show which layer moves.

## Test

`tools/cs-test/configs/water-pitch.toml`: Lake Ilinalta, first person, `mouse rate` sweeps with bursts; compose
`native-vulkan+water-pitch+cap30+camfix`.
