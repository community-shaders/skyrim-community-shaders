# Scene walks in the side effects: investigation (lead scenewalks)

Base c57bf9c4a (decision 425). Source: org-port-worktrees/_notes/survey-cleanrg.md batch 10 (10.1, 10.2, 10.3, 10.5).
User decision (2026-12-04): investigation only for the scene walks. CS must coexist with plugins that hook Main::Update and must
support AE 1.7.104, where the simulation lane (and its actor records) is absent, and native must not go fatal there. A first
implementation was reverted; its SWF part is kept as a patch outside git (`org-port-worktrees/_notes/swf-animated-ref-test.patch`).

## The walks

All three run only in native (`RenderGraph::Engine::Native::Requested()`); guest keeps the engine's writes.

### S7/S8: animated roots (`Snapshot/SideEffects.cpp`, `DecideAnimatedVisibility`, `WriteAnimatedVisibility`)

- Reads: `TES::ForEachCell` over the attached cells; each cell's animated reference handles (`LOADED_CELL_DATA +0x40`, count
  `+0x50`); each reference's 3D root; the root's live `worldBound`; `ListedVerdictOf` (DCLF's verdict map) and the fade plan.
- When and where: every capture, on the game (main) thread. The verdicts are written at the copy group's end (`AfterGroup`), where S8
  also steps the fades of the roots in view (`StepFade`).
- Size (Whiterun, actor-blood run 1203): about 1,120-1,140 roots an update, 785-830 with a DCLF verdict; of the other ~300, 24-45 in view.
- Who reads the result: only the engine's animated reference visibility test (AE 19384 / SE 18972, `FUN_1402cff60`), called by
  UpdateAnimationJob, `FUN_1402b52e0` and the per-ref pass `FUN_1402b41a0` (AE 18894) for each reference in that same array (actors and
  trees skipped by the first two). It reads kAccumulated and `currentFade`. The tree wind clock reads leaf nodes, not reference roots;
  the light receivers are not used in native.

### S6: actor pre-cull (`DecideActorPreCull`, `ActorSphere`)

- Reads: `ProcessLists::highActorHandles` (skipping form flag bit 21), each actor's 3D root and fade node; the sphere is the union of the
  geometry bounds in the actor's newest record (simulation publication), else the live root bound, else the actor's last sphere when
  the live radius is 0 (the lane rebuilding bounds). Also `currentFade`, the fade node flags and, for the hidden-rate audit, the
  process's skin property stamp.
- When and where: every capture, game thread. About 55 actors; in a 600-update window 50.6 spheres came from records, 4.4 live
  (first window after load), 0 held; the next window 56 from records.
- Writes: the fade node's kNotVisible/kPreprocessed and the actor's pre-cull bits (`Actor +0x274/+0x27C`).

### StealthLights NPC sum (`Snapshot/StealthLights.cpp`, `SkinGeometry`)

- Reads: `BSVisit::TraverseScenegraphGeometries` over the NPC's third-person 3D for the geometry whose shader property is the middle-high
  process's `lightingProperty`, then that geometry's live `worldBound` (which lights reach it).
- When and where: each `AIProcess::CalculateLightValue` NPC sum, on AI job threads (game logic). Tens of calls per 600 updates.
- Not a walk, left alone: the light membership (`BuildMembership`) reads the shadow scene node's lists and queues under the engine's
  lock and calls engine functions on live BSLights (luminance, the shadow light pick). The survey's "stats race" is already fixed:
  the counters are atomics.

## Event sources found

1. **SWF call hook on the animated reference test** (new; implemented, then reverted): `SWF_HOOK_ANIMATED_REF_TEST`, AE 19384 / SE 18972,
   `bool (NiAVObject* root)`, in the fade calls family (it runs the fade update itself for a root without kAccumulated), ABI minor 9.
   Its callers walk the animated reference array themselves on job threads every update, so a PRE subscriber gets the whole root set
   by event, with the root's bound read at the call. Six lines in SWF (swf.h, Calls.cpp, the AE and SE tables, abi_layout, CHANGELOG).
   It patches only the function's entry; DCLF's existing call-site thunk inside it (+0xE4, the fade update) is unaffected. Needs
   swf_table_check on 1.7.104 before it lands. **It does not depend on the lane.**
2. **Actor table records** (simulation publication, `DCLF::WriterPublish::ActorTable`): per drawn actor, published at the per-actor job's
   end, the player's 3D update, or a sync-point republish. Exists only when the lane is installed (free or observe).
3. **`ActorRecord::rootBound`** (proposed field): the third-person root's world bound, read by the record's writer right after the write.
   Replaces the geometry union, the live fallback and the held sphere with one value taken where it is consistent.
4. **`ActorGeometry::property`** (proposed field): each record geometry's shader property, as a key, so the NPC sum finds the skin
   geometry and its published bound without a traversal.
5. Already there, for the membership if it ever moves: ScenePublish's light table (`SceneTable::lights`, from SWF's light queue calls).

## Without the lane's publication

The animated roots (1) need nothing from the lane. Design: PRE handler pushes `{held root, bound}` into a lock-free queue; each capture
drains it into a set keyed by root (newest bound wins), prunes roots with no parent or held only by the set, tests the set's roots that
DCLF does not list, and writes at the group's end as today. Works the same with and without the lane.

S6 and the NPC sum need per-actor values written on the engine's threads. Options when the lane is absent:
- **a. Records without the lane.** Let WriterPublish's actor family publish where the lane is not installed too: its writer hooks (the
  per-actor job body SE 40367 / AE 41381, the player's 3D update SE 39446 / AE 40522, NiAVObject::Update through SWF) are not lane hooks.
  Without the lane there is no sealed step; a "newest record per actor" map (`WriterPublish::NewestActorRecord` exists for observe) would
  serve both readers. Open: whether those detours install on 1.7.104 and beside plugins that patch Main::Update (the lane's failure case
  is Main::Update's sites, not these), and the cost of publishing records nobody else reads there.
- **b. A small CS actor-values map fed by SWF events.** SWF's actor calls (`SWF_HOOK_ACTOR_UPDATE_3D_POSITION`) plus `SWF_HOOK_OBJECT_UPDATE`
  on an actor's root could write `{rootBound, skin bound}` per actor on the writer's thread. Needs a hook that sees every NPC's per-update
  root write (the per-actor job body is DCLF's detour today, not SWF's; moving it into SWF would be a new SWF hook).
- **c. Keep the live reads only for the off-lane case.** Today's behaviour; the walk of highActorHandles stays there. Simplest, but
  keeps two paths.
- The actor set itself: iterating records (option a) or the SWF-fed map (b) replaces `highActorHandles`; the actor is looked up by form id
  on the game thread to write its bits, and the high-process and flag-21 filters stay. Actors with no record yet keep their bits until
  the first record (today: tested from the live bound).

## Open questions

1. Is a per-actor record path without the lane (a) acceptable, or should SWF own an actor-root writer hook (b)?
2. Off-lane, is option c (live reads kept only there) acceptable as an interim?
3. S7's root bound: read at the visibility test (the previous update's writers) versus at the capture (this update's). For roots that
   animate, the test-time bound lags one update. A comparison run was planned (old walk against the event set: membership, verdicts,
   bound deltas) but not run, by the decision above. Diagnostic code for it is in the reverted implementation.
4. Roots the event set would not cover: the walk also tests actor and tree roots in the array, which the test's callers skip. Nothing
   reads kAccumulated on those roots in native, but S8 steps their fades when DCLF does not list them; whether any such roots exist
   needs that comparison run (count by actor / tree / other).
5. `StepFade` (a CPU copy of the engine fade step) stays either way; dropping it needs DCLF to fade the roots it does not list.

## Camera helpers into FrameCamera (item 2, done; compile-checked)

- `FrameCamera::WorldToScreen` has a raw overload (worldToCam, port); DCLF SunCamera's copy of NiCamera::WorldPtToScreenPt3 is gone
  (same arithmetic order).
- `FrameCamera::StoreTransposed`: the one transposed matrix writer (FrameCamera's block, DCLF ShadowCameras' block, precipitation
  occlusion's projection).
- `FrameCamera::EyesOf`: a per-frame block's eye and previous eye (DCLF FrameSlots and SkyNative).
- `FrameCamera::kJumpDistance`: the 1024-unit jump (FrameCamera's blend limit, Snapshot::Publication's teleport). PresentationTrack keeps
  its own constant (interpolation logic is another lead's); detecting the jump once in FillCore is a behaviour change, not done.
- Left in ImageSpace (lead imagespace owns it): the eye selection in NativeWorld.inl and the raw NiCamera offsets in NativePost.inl and
  NativeWorld.inl.

## D3D12 handle types (item 3): plan only, too large

The native device emulates DXVK's interop: `NativeResource` keeps `DxvkOrgInteropImageInfo image` and a `VkBuffer`
(`NativeDevice.cpp:416-426`), and on D3D12 those fields carry the `ID3D12Resource` (`NativeImageOf`, the buffer fill at 1504-1522, the
image record at 1306-1318). The graph side takes the same struct for both backends: `DescribeResource` (4931), FrameAnchors
(`MakeBacking`, `ShareImage`, `SameShapeClass`, `DescribeSubresources`), GraphResources (`DescribeExportImage`, `MakeExportGraph`),
DxvkImageImport, and ImageRegistry keys: 24 sites use the struct. Plan:
1. Backend-neutral records in NativeDevice: `NativeImage { std::uint64_t handle; rhi format; resting state as rhi::ResourceState; shape }`
   and `NativeBuffer { std::uint64_t handle; offset; size; address; }`, filled from BasicRHI's native info on both backends.
2. Convert to `DxvkOrgInteropImageInfo` only at the DXVK boundary (guest's DescribeResource); give the graph importers a neutral
   description (they import through BasicRHI, which knows the backend).
3. ImageRegistry keyed by the neutral handle. Native D3D12 then never carries Vulkan layouts or formats.
Risk: every native resource path in both backends; needs native-vulkan and native-d3d12 runs of the resource-heavy configs.

## Decision (user, 2026-12-04)

Option a: the actor family publishes its records even when the simulation lane is absent (AE 1.7.104, or a plugin hooking
Main::Update), and S6 and the stealth NPC sum read them; S7 uses the SWF call hook on the animated-reference test (patch kept
outside git at `org-port-worktrees/_notes/swf-animated-ref-test.patch`). Deferred until after the next test release. Known
cost: the copy group's release (S7/S8, the main thread's bit, the counter, stages 5-9) measured 17-20 us an update in rw-a5;
S6 and the stealth sum are unmeasured. Measure all three in a crowded scene when the work resumes.
