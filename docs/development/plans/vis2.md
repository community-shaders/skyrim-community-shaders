# vis2: native and guest against D3D11, second round

Lead vis2, branch `fix/vis2` from org_integration `f6c41f934`. Build: /O2 (`Dev-Fast` preset in `build\Opt`,
`-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), through `tools\lab-build.cmd` once it existed. One full
`-DSC_UNITY_BUILD=OFF` build (`build\NoUnity`, clean) before the rule change, then the changed files' objects alone. Stage `vis2`
(base AIO `CS AB nfg`, the DXVK and Streamline DLLs and every `features/*/SKSE` folder copied in). Submodules untouched. No strings
changed.

The items are vis-defects' open items ([vis-defects.md](vis-defects.md)), in the brief's order.

## Commits

| Commit | Component | What |
| --- | --- | --- |
| `d476c0468` | Effects11 | The sky colour grade reads the game update's snapshot on the game side (item 5) |
| `5f4d4ecd4` | cs-test | `place` logs the controller's shape, the proxy and every contact; `river-footing-frames` (item 1) |
| `78ca4fd03` | Unified Water | Its frame capture is registered, so the D3D11 water gets its flowmap rewrite (item 2) |
| `e13922088` | Scheduler (EngineJobs) | The job lists' host threads no longer depend on the install order (the loading-screen hang) |

## Items

### 1. Native player sinks through Riverwood's dock (cause found, noted)

The cause is not Havok and not the frame: it is Improved Camera SE's body bumper, which never reaches the player's character
controller in native.

`river-footing-frames` drops the player 3 units onto the dock and logs the footing on every frame. The proxy's position, the dock's
body (position, rotation, the 3D's transform), the contact's triangle (shape key 8000C) and the controller's radius, height and
collision bound are the same in D3D11 and native. What differs is the shape the proxy carries. The controller's list shape's first
child (a convex vertices shape) is, in Havok units:

| | D3D11, guest | native | D3D11 with Improved Camera off |
| --- | --- | --- | --- |
| child 0 box | x -0.471..0.471, y -0.471..0.900, z -0.914..0.914 | x, y -0.307..0.307, z -0.964..0.964 | as native |
| footing at p3 | z -153, supported, contact normal z 0.75 | sinks (z -159 .. -177), unsupported, normal z 0 | z -220 (the river bed), the same contact and normal as native |

The narrow shape is the engine's own (the collision bound, 21.5 x 67.5 game units). The wide one, 45 units forward and 15 back and to
the sides, is Improved Camera's "Collision Bumpers" (its profile's `fForwardBumperOffset` 45, `fBackBumperOffset` 15,
`fSideBumperOffset` 15): its `BODY::BodyBumper::Update` builds a modified convex shape (`CreateModifiedConvexShape`) for the player's
controller. The spot the river configs setpos to is at the dock's edge: the wide shape reaches over the top face and stands on it;
the engine's narrow shape touches only the edge's side and slides down it. So native behaves like the game without Improved Camera,
and so does every edge and thin ledge: this is not a fall-through of thin geometry in general.

What runs `BodyBumper::Update`: in the plugin (its PDB, `dumpbin /disasm`), `BODY::Manager::Update` from
`Manager::UpdateAnimation_ThirdPerson`, which is called from its `HUDMenu::PostDisplay` vtable hook, its `UpdateThirdPerson` hook
(the NiAVObject::Update call at AE 40522 +0x94) and camera state changes (free camera, tween menu, race menu). In native that never
widens the shape. Ruled out in D3D11 by putting each of Improved Camera's call hooks back to the engine's function before the save
loads (a temporary `vis2-unhook` command): RenderShadowMaps in Main::Draw (AE 36559 +0x2EC), Renderer::End +9, the player's 3D
update (40522 +0x94), TESCamera::Update from 40450 +0x69 and from PlayerCamera::Update +0x1A6, the first-person FOV call in 107123
+0x106, and the crosshair pick. Each alone left the wide shape, which fits two callers (PostDisplay and UpdateThirdPerson). Its other
hooks are function-entry detours (Sky::Update, PlayerCharacter::SwitchSkeleton, AE 53016), PollInputDevices and Renderer::Init +0x275.
Also ruled out: CBPC and HDT-SMP (off, the shape stays wide), the controller's construction (the engine's cinfo setup, AE 78253, and
its vertex shape maker, AE 80115, see the same inputs in both modes and never build either player shape).

Next: log the calls of the plugin's `BodyBumper::Update` (RVA 0x24C60) and `Manager::UpdateAnimation_ThirdPerson` (RVA 0x29830) and
its `HUDMenu::PostDisplay` hook (RVA 0xB2310) in native, to see which caller stops, and which of its early exits it takes. The
likely ones: native's DisplayMenus runs each menu's PostDisplay inside CS's record-only interface producer (so the hook runs), but
the hook's own checks read state the engine's render frame sets (the menu's flags, the UI's +0x160 count). The UpdateThirdPerson
caller (AE 40522) is the "Non render-safe AI" job, which runs in every mode, and its hook's branch needs first person. This is a
plugin-compatibility item rather than a Havok one.

### 2. Guest water without SSR or haze, and the ripple scale (fixed: the D3D11 reference was the wrong one)

The water's permutation is the same in D3D11 and guest (FLOWMAP and UNIFIED_WATER on). Riverwood's river is Unified Water flowmap
tiles (property flags 0xC0C4), not "no flowmap" as vis-defects read. A temporary Water.hlsl that wrote its inputs as colour showed the
flowmap size (TexCoord4.x) and the cell UVs (TexCoord3) differing. A temporary log in Unified Water's `BSWaterShader_SetupGeometry`
hook showed why: in D3D11 its exterior test (`FrameExteriorActive`) was false on every call, so it never rewrote the engine's flowmap
globals. The engine then drew the tiles with its 5-cell flowmap size and its displacement offset (ObjectUV.z = 1 - (-11.06) = 12
instead of the tile's scale 1). That is about 12 times the UV tiling: the "pattern very small, repeats rapidly" the user saw, and fine
noise in place of the flow normals. Guest and native take the rewrite from `GetFlowRewrite` on the game side, which was right.

Cause: `UnifiedWater::Capture` (added with the snapshot blocks, cca70d7dc) was never registered. Its block never existed, and
`FrameExteriorActive` read false wherever it reads the block (the engine's hook in D3D11, the render side in native). Fix
(`78ca4fd03`): `Snapshot::RegisterCapture(&UnifiedWater::Capture)` in PostPostLoad. That also brings back the capture's water-LOD cull.

Evidence (river-sunset, [fx1]): D3D11's water now has the same flow ripples as guest's. Before, D3D11 had a near mirror with fine
grain and a glow ([w1]). With matching normals, guest's SSR mirror and haze read as D3D11's do. The second suspect (the normals parity
read at two moments) was not needed.

### 3. Native water milky white at dusk (narrowed, noted)

With Improved Camera off in both modes (so both players stand in the river bed and the cameras match, [noic]), native's water is
milky white and D3D11's dark. So it does not come from the camera. Ruled out:

- The water pixel shader's own result: a temporary Water.hlsl wrote the depth terms (depth, distance factor, opacity), then the
  composite flag, the surface colour and the refraction colour. Native and guest gave the same values at the same points ([dbg7],
  [dbg8]).
- Atmosphere and Fog's post-water composite: native is as milky with View Atmosphere off ([nova]).

So the white is added after the water draw and outside View Atmosphere, in native only. Next suspect: native's water blend
(`ImageSpace::NativeWaterBlend`, the ISWaterBlend of kWATER_1's parity into kMAIN, run by `WaterBlendRuns` with the camera's
underwater state 1, the player wading), and the forward blended draw after it. A shot with the blend skipped settles it.

### 4. Storm tint (narrowed to Volumetric Lighting with Exponential Height Fog, noted)

storm-tamriel's supercell shot, mean RGB of the frame and of the top-left haze, one feature off at a time:

| | D3D11 frame | guest frame | D3D11 haze | guest haze |
| --- | --- | --- | --- | --- |
| all on | 123 120 111 | 123 119 105 | 184 183 181 | 181 179 173 |
| Exponential Height Fog off | 123 124 116 | 125 126 114 | 183 189 191 | 183 188 187 |
| View Atmosphere off | 123 120 111 | 122 118 105 | 184 183 181 | 181 179 173 |
| Volumetric Lighting off | 170-177 165-173 156-164 | 172-173 168-169 159-160 | 208-213 205-211 197-204 | 211 208 200 |

View Atmosphere changes nothing. With Volumetric Lighting off the two modes match within the run-to-run spread. With Exponential
Height Fog off the blue gap falls from 6 to 2 (haze 8 to 4). So the bluer distant haze in D3D11 is Volumetric Lighting's
in-scattering as Exponential Height Fog combines it: the graph modes' Volumetric Lighting gives the fog a warmer in-scatter. Not
fixed. Next: compare the VL in-scatter the fog samples in guest and D3D11 at the supercell.

### 5. Snapshot::Current() off the render thread from Effects11::GradeSkyColors (fixed)

`GradeSkyColors` runs in the sky's update (`OnSkyUpdateColors`) on the game thread. It read the sunlight scale through `FrameBlock`,
the adopted snapshot, which the native render thread owns. Fix (`d476c0468`): `Effects11::GameSideBlock` reads the game update's own
snapshot (`Snapshot::Building`) on the game side of a running split, else the adopted one, and the grade uses it.

### Also: the loading-screen hang of every feature-off run (fixed)

Every cs-test run with a `[features] X = false` hung on the loading screen: game updates 0/s, the loading screen presenting at
60 fps. The user asked for it to be found. A dump: the main thread waited in `EngineJobs::Wait` (JobList::Finish of
TES::CellAnimations from PlayerCharacter::MoveToCell, AE 13291 +0x205), with the TBB and host threads idle. The log said "0 host
threads for Skyrim's job lists" (6 in a normal run). `CS_DISABLE_FEATURES` makes `State::Load` turn on on-demand compiles, which
creates the shared scheduler during the feature loads, before `EngineJobs::Install`. `HostThreads` returned 0 before the install, so
every list dispatched no task. Fix (`e13922088`): `HostThreads` decides by the runtime (AE 1.6.1170, SE 1.5.97, not VR), and the
engine-state check at kDataLoaded fails if the scheduler has no host threads. Verified with storm-tamriel and Exponential Height Fog
off ([hostfix]).

## Runs

Stage `vis2`, `CS_TEST_BACKGROUND=1`, shared lab. Labels in brackets.

| Run | Result |
| --- | --- |
| river-footing-frames [ff1-ff8], d3d11 and native-vulkan (guest in ff7) | item 1's table |
| river-footing-rescale [rs1, cp1-cp4], d3d11 and native-vulkan (temporary cinfo and shape probes) | the controller's shape is not built differently |
| d3d11+river-footing-frames with mods off [noic, nocbp, nohdt]; with Improved Camera's hooks put back [u1-u3] | Improved Camera's bumper |
| river-sunset [w1], [dbg1-dbg6], [ws1-ws4] (temporary shader and hook logs), [fx1] after the fix | item 2 |
| river-sunset with Improved Camera off [noic, noic2, dbg7, dbg8], with View Atmosphere off [nova] | item 3 |
| storm-tamriel [st-base, st-ExponentialHeightFog, st-ViewAtmosphere, st-VolumetricLighting], guest and d3d11 | item 4's table |
| d3d11+storm-tamriel with Exponential Height Fog off [stuck1] (hang), [hostfix] (after the fix) | the loading-screen hang |
| quick [fin] in the four modes | all passed against their references |
| native-vulkan+effects11 [fin] | passed (9 shots); no off-render-thread snapshot read logged (item 5) |

cs-test's summary prints "fault 0x10A231" for runs whose log names "Default Physical Sky\Weather\0x10A231~Skyrim.esm": its fault scan
matches "fault" inside "Default". Harmless; `collect.scan_log` wants a word boundary.

## Decisions

1. Item 1 is a plugin-compatibility gap, not a physics defect: native gets the engine's own controller shape because Improved
   Camera's bumper never runs there. Noted with the callers to probe; CS does not work around it.
2. Item 2 is fixed on the D3D11 side. The D3D11 reference was the broken one (Unified Water's rewrite never applied), so the graph
   modes' water was right and D3D11's river reference shots change.
3. The job lists' host threads come from the runtime, not the install order. A scheduler without them is now a fatal error, not a
   silent hang.

## Open items

- Item 1: which Improved Camera caller stops in native (`BodyBumper::Update` probes).
- Item 3: native's milky water after the water draw; the native water blend next.
- Item 4: Volumetric Lighting's in-scatter in the graph modes, as Exponential Height Fog uses it.
- The river configs' setpos spot is at the dock's edge. While item 1 is open, run river comparisons with Improved Camera off in every
  mode, or native's camera sits lower.

## Proposed decision-log line

vis2: Unified Water's frame capture was never registered, so D3D11's water never got the flowmap rewrite (12x UV tiling); registering
it makes D3D11 match the graph modes' water. EngineJobs reserves the job lists' host threads by runtime, not install order, which fixes
every feature-off run's loading-screen hang. Native's dock sinking is Improved Camera's collision bumper not running in native (the
engine's own shape is used); native's dusk water haze and the storm haze (Volumetric Lighting with Exponential Height Fog) are narrowed
with evidence for later work.
