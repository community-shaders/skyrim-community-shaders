# u2cull: the engine's world cull and FaceGen step beside the tail (U2)

Lead `u2cull`, branch `fix/u2-cull-facegen` (org_integration f38bb0ccf), worktree `org-port-worktrees/u2cull`. User decision
2026-12-02 on [snapsim-design.md](snapsim-design.md) U2: "Implement the planned approach." Rows M1 and M1b of section 1.1.
Ids are Address Library ids, SE / AE. Marks: **[V]** verified (Ghidra, code or a run), **[I]** inferred.

## 1. Where M1 and M1b sit under `free` today

`CS_SIM_SNAPSHOT=free` opens no read window except the physics plugins' (`Lane.cpp` `Free()`): CBPC's from Main::Update's entry to
the stage reset, HDT-SMP's from the temp effects call (AE +0x8E6) to the capture. The lab profile loads both. [V]

| Row | Code | Under `free` |
|---|---|---|
| M1 | Main::Update AE +0x951..+0x9BF (SE 35571 +0x6D..+0xDB) | inside HDT-SMP's window while HDT-SMP is loaded (tail writers wait); beside the tail otherwise |
| M1b | the housekeeping round robin, AE +0x7F6 (SE 35568 / AE 36567) | beside the tail: no window opens there under `free` |

## 2. M1: what the "world cull" is in native, and who reads it

In native the engine's culls (DrawFrame's scene lists, the accumulators) do not run (decisions 12, 13, 37). What is left in
Main::Update is the main camera's walk block [V, Ghidra AE and SE; the code is identical, the same offsets from the walk call]:

| Call | What it does | Reads lane-written state? |
|---|---|---|
| +0x951 setup (AE 13409, FUN_1401a4a00) | resets every occluder's per-frame state (`+0x40`), and for each room: `UpdateWorldBound` (vfunc 0x2F) and its occluders' reset | `UpdateWorldBound` writes the room's world bound, which the tail's upward passes also write |
| +0x960 AE 106380 | judges the graph's occlusion planes against the world camera (`+0x40` = 1/2) | no (static shapes, the camera) |
| +0x984, +0x9A2 `NiCullingProcess::SetFrustum` | list process 0's and the water process's camera and planes | no |
| +0x9BF the walk (AE 13408 / SE 13257, FUN_1401a43c0) | camera-relative planes (FUN_140e16f70, globals 0x1432846e0..), then the **portal walk** into list process 0's portal entry (visibility map, room accumulation list, camera room, graph binding); then per grid cell: each multibound node's `UpdateWorldBound` and its multibound result (FUN_1414a4dc0: shape `+0x10`, node `+0x134`), the land quadrants' multibound results, the **land fade ramp**, and the distant objects' cull (FUN_14050f2c0 / FUN_14050ecd0 on the worldspace's terrain manager) | the multibound nodes' `UpdateWorldBound` |

A multibound node's `UpdateWorldBound` (SE 74932 / AE 76692) takes the bound of its multibound shape when it has one, and every
node the walk refreshes has one, so the value written is the shape's constant: the race is a redundant write, not a stale read. [V]

### Consumers of the walk's products in native, and what covers each

| Product | Reader in native | Covered by |
|---|---|---|
| process 0's visibility map | `Main::IsRoomVisible`'s three callers (`FUN_1402b41a0`, `Actor::UpdateRefLight`, the detection gate AE 41381) | already answered from DCLF's `PortalViews` (`RoomVisibility.cpp`, S10) once DCLF is live [V] |
| | `DrawWorld_BuildSceneLists` | not called in native [V] |
| process 0's entry graph binding | the native local map (`MenuScenesLocalMap.cpp`, the graph's list) | now reads the scene node's graph (`ShadowSceneNode +0x228`), the graph the walk binds [V] |
| room accumulation list, camera room | the engine's shadow caster selection (FUN_140e14300) | native's casters are CS's (`NativeCasters`, `LightSelection` walks with `PortalViews::WalkLight`) [V] |
| the rooms' occluder states judged by the main camera | engine light room walks (`ShadowSceneNode::UpdateLight` -> `PlaceShadowLight`, from native's `ProcessQueuedLights` in the game half) | the states are still reset every update; a light walk judges a room occluder itself the first time it meets it (FUN_140e32920 judges state 0) [V]. The difference: a portal-strict shadow light no longer reuses the main camera's judgement of a room's occluders |
| DCLF's own walk | `PortalViews::Build` | never read the engine's walk: its own states, frusta and programs [V] |
| list process 0's frustum | `ProcessAllQueuedLights` (BSLight::CullAndFade), `AfterFullFrustum` | kept (and native's game half sets them again, `SetListProcessCameras`) |
| multibound results (shape `+0x10`) | the tree loop (AE 27094, S11) for trees DCLF does not stand in | kept, without the refresh |
| land fade, distant object cull, relative planes | the land shaders, terrain LOD, 106380's judgement next update | kept |
| room and multibound world bounds | the engine's own culls; native water's visibility test reads a multibound node's bound | the shape's constant, written at attach by the node's own update [V for multibound nodes, I for rooms] |

So native skips the portal walk and the two world bound refreshes, and keeps the rest. Guest and d3d11 keep the engine's walk.

## 3. Changes

- **`PortalsFeature.cpp`.** At the walk's first call in native, with DCLF's walk and room visibility installed, two byte patches in
  the walk's function, verified first: the portal graph test's `jz` at +0x84 becomes a `jmp` to the same target (the engine's own
  "no graph" path), and the multibound refresh `call [rax+0x178]` at +0x4A8 becomes a 6-byte nop. The setup call (0x6E before the
  walk on every runtime) gets a thunk: skipped, it calls the setup without its rooms (graph occluders only) and resets the rooms'
  occluders itself. Both calls are timed; the exit report prints `[DCLF] portals: engine walk skipped|kept: setup .. us, walk .. us`.
  `CS_DCLF_ENGINE_WALK=1` keeps the engine's walk (parity).
- **`MenuScenesLocalMap.cpp`.** The local map takes the portal graph from the scene node.
- **`Lane.cpp` (M1b).** Main::UpdateHousekeeping's case counter is read from its switch (`mov eax,[rip+d]; cmp eax,6`; AE
  0x143187558, SE 0x142f26f58). Case 2 is the FaceGen step: `BSFaceGenManager` (AE 0x14042b420), the FaceGen DB's release queue,
  the background manager and the model DB's two buckets [V]. When a tail is outstanding and the counter is 2, the update marks it
  owed, advances the counter and runs no case. The join runs it after face morphing, with the counter set to 2 and put back. The
  lane report counts both.

## 4. Measurements

The walk block's main-thread time, timed around the setup and walk calls (exit report), `/O2`, native-vulkan:

| Run | Walk skipped | Walk kept (`CS_DCLF_ENGINE_WALK=1`) |
|---|---|---|
| quick (exterior, ~200 updates with the load) | setup 3.5 us, walk 200.5 us | setup 3.3 us, walk 188.0 us |
| native-interior (Dragonsreach, rooms and portals) | setup 1.8 us, walk 86.9 us | setup 1.8 us, walk 76.2 us |
| crowd-anim | setup 1.0 us, walk 83.0 us | setup 0.6 us, walk 69.2 us |

**The saving is below the noise.** The portal walk and the bound refreshes cost a few microseconds; the function's time is the parts
that stay (the multibound results over the grid, the land fade ramp and the distant objects' cull). The change removes the race,
not time.

crowd-anim, native-vulkan, one sample each, back to back under the lab hold, quiet (no `cpu_load` saturation); main passes a second:

| Run | n0 | n40 | n80 | read windows (waited) | writer waits |
|---|---|---|---|---|---|
| before (`ca-base2`, stage of org_integration 80685d174) | 679 | 531 | 449 | 26,392 (16,530) | 10.8 s |
| after (`ca-u2b`) | 647 | 518 | 464 | 26,075 (16,055) | 11.0 s |
| after, walk kept (`ca-u2walk`) | 676 | 542 | 427 | 26,099 (16,131) | 12.1 s |

Within the 6% pair-to-pair noise of snapevent3. The windows here are the physics plugins' (CBPC, HDT-SMP), which the change does not
touch. FaceGen case put off and run at the join: 1,706 of 1,706 (crowd-anim), 1,066 of 1,066 (lane-tour2); 0 in quick (no
main-only pass beside a tail with the counter at 2). Two earlier samples (`ca-base`, `ca-u2`) ran with other leads' builds
saturating 10 of 16 CPUs and are not used.

## 5. Visible checks

All native runs logged `native skips the engine's main camera walk`; guest and d3d11 keep it.

| Config | Result |
|---|---|
| quick: native-vulkan, guest, native-d3d12, d3d11 | passed (references) |
| lane-tour2: native-vulkan, native-d3d12 | passed; dialogue faces looked at: normal, no stale or stretched face |
| native-interior (Dragonsreach): native-vulkan skipped and kept, native-d3d12 | passed; skipped vs kept differ only where run to run noise does (the player's idle, the banners' cloth, the sun shafts): 46% of pixels over 1 against 46% between two older runs of the config; no room or object missing |
| lod-view native-vulkan | passed; LOD looked at |
| map-local native-vulkan (the local map now takes the graph from the scene node) | passed; local map drawn |
| menu-scenes native-vulkan | passed |
| menu-scenes native-d3d12 | 3 of 5 passed (and 1 of 1 with the walk kept). One failure was exit-journal's stillness check while a hostile guard moved the camera (frames fine); one was a load that stayed on the loading screen 120 s with frames advancing, the rare stuck load of decision 344 |
| stall-walk native-vulkan | passed |
| crowd-anim native-vulkan | passed (section 4) |

The changed `.cpp` files compile on their own (`cl` with the build's flags, objects only).

## 6. Risks

- A portal-strict shadow light's engine room walk judges a room's occluders by itself (section 2). Native's own shadow and light
  selection does not read the engine's light room lists [I: nothing found reading them in native].
- Rooms' world bounds: taken from their multibound shape like other multibound nodes [I, not decompiled for `BSMultiBoundRoom`].
- The byte patches are checked against the engine's bytes; another plugin patching inside the walk's function keeps the engine walk.

## Runs

Stages `u2cull` (this branch) and `u2base` (a copy of `CS AB dir3`, org_integration 80685d174), deleted at the end. Labels:
`q-*`, `lt2-*`, `int-*`, `lod-nvk`, `map-nvk`, `ms-*`, `sw-nvk`, `ca-*`.

## Proposed decision-log line

(next). **u2cull: native skips the engine's main camera walk; the housekeeping FaceGen case runs at the join (U2)**
([u2cull.md](u2cull.md)). In native the "world cull" left in Main::Update is the portal walk block; its map is answered by DCLF
(`IsRoomVisible`), its graph binding is read from the scene node (local map), and native builds no scene lists, so native jumps
past the walk and NOPs the rooms' and multibound nodes' world bound refreshes (redundant writes of the shapes' constant bounds
beside the tail's upward passes). Occluder resets, plane judgement, frustums, multibound results (tree loop), land fade and the
distant objects' cull still run. `CS_DCLF_ENGINE_WALK=1` keeps the engine walk; guest and d3d11 keep it. Main::UpdateHousekeeping's
case 2 (FaceGen manager, FaceGen and model DB queues) is owed beside a tail and run at the join after face morphing. Main-thread
saving below noise (the walk is a few us); crowd-anim 647/518/464 vs 679/531/449 before, within noise. Faces, LOD, Dragonsreach
and the local map unchanged.
