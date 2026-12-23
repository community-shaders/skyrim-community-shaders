# Porting a feature from D3D11

For developers who have a working Community Shaders feature, written for D3D11, and want it to run on this fork's render engine. It says what
changes for your code, in what order to do the work, and which mistakes are easy to make. For a feature that doesn't exist yet, start from
[the feature template](../new-feature-template/NewFeatureReadme.md) instead.

Read [engine-rules.md](./engine-rules.md) first. It is one page, and this guide uses its terms. Two pages stay open while you work:
[org-passes.md](./org-passes.md) for passes and resources, and [shader-workflow.md](./shader-workflow.md#dual-target-shaders-d3d11-and-org) for shaders.

## What changes for your code

The default mode here is native Vulkan. There is no D3D11 device, the frame is drawn by a render graph (OpenRenderGraph, ORG), and a render
thread draws it while the game thread already runs the next update.

Your D3D11 code still compiles, and often still runs. `globals::d3d::device` and `context` are handles that answer many calls. That is
the first trap: **the context keeps your binds and drops your draws and dispatches.** Usually nothing crashes. Your effect is just missing.

| In your D3D11 feature | Here |
|---|---|
| `context->Dispatch`, `Draw` in `Prepass()` or a hook | A render graph pass, recorded once and replayed every frame |
| A constant buffer updated each frame | A latch, written by the client's `commit` |
| `if (enabled) Dispatch(...)` | A run gate, or the client's `active` |
| `new Texture2D(...)` in `SetupResources` | A graph texture, declared with its lifetime |
| Recreating textures after a resize | `Frame::DeclareTexture2D` with `RenderSized` or `DisplaySized` |
| Swapping two history textures | A `History` texture, and a copy pass when others read it by name |
| `CSSetShaderResources`, `register(t#)` | A resource list in the shader that compiles to registers or to heap handles |
| Binding a texture at `t##` for `Lighting.hlsl` | Publish the graph texture and register it with the scene renderer |
| A hook on `SetupGeometry` or `SetupMaterial` | The value travels with the object's record; the hook doesn't run for scene objects |
| Reading `RE::Sky`, the player or the calendar while drawing | A snapshot block, captured on the game thread |
| `Util::CompileShader` | The program service: `RenderGraph::Programs::Queue` |
| `Map` and wait for a GPU result | `org::RunReadback`, which arrives some frames later |
| A `std::mutex` or a thread of your own | One owner that publishes whole values; a lane on the shared executor |
| "Skip it if setup fails" | Setup failure is fatal in a graph mode. Switched off by the user is not a failure |

## Find out what kind of port you have

List every place where your feature touches the GPU, the game or a shared shader. Most features are a mix, and each part is ported on its own.

| Your feature | The port is | A port to copy |
|---|---|---|
| Runs compute or fullscreen passes | A port class with one client | `IBL/ORGIBL.cpp` (small), `SubsurfaceScattering/ORGSubsurfaceScattering.cpp` |
| Is a post-processing effect | A stage in Post Processing's chain | `PostProcessing/ORG/ORGVignette.cpp` |
| Keeps a history or reads results back | The same, with `History` resources | `PostProcessing/ORG/ORGHistogramAutoExposure.cpp` |
| Makes a texture that scene shaders read | The above, plus an integration for the scene renderer | `DrawcallLimitFix/Integrations/IBL/`, `.../TerrainShadows/` |
| Changes how an object or material shades | Shader edits, plus an integration that supplies the per-object value | `.../Integrations/ExtendedTranslucency/`, `.../LinearLighting/` |
| Changes the engine's rain, water, sky or particles | A change to the draw family that replaces those draws | `DrawcallLimitFix/Features/Precipitation/`, `Features/Water/`, `Features/Sky/` |
| Draws scene objects from its own camera | A view set | [view-sets.md](./view-sets.md) |
| Is CPU work with no drawing | Usually only the engine reads and writes | `AtmosphericOptics.cpp` |

Paths are under `src/Features/`. The scene renderer is Drawcall Limit Fix (DCLF). It draws the world itself, so in these modes the engine doesn't
draw the trees, walls and actors your hooks used to see.

Ask about each engine hook you install: **does the function I hook still run?** Native mode does not enter `Main::RenderWorld`,
`Main::RenderPlayerView` or `Main::RenderWaterEffects`. A hook on game logic still runs, on the game thread. A hook on engine rendering often doesn't.

## The order of work

### 1. See it work in D3D11

Before you change anything, run your feature in the `d3d11` mode, take pictures in the places where it matters, and keep them. The port removes your D3D11 code, so
you can't take them later from the same build. They are your reference. Every later question ("is it too
dark?") is answered by comparing with it, not from memory.

### 2. Make it cleanly off in the graph modes

Before you port anything, make the unported feature do nothing there: `RenderGraph::Engine::GraphMode()` skips its hooks, resources and shader
defines, its controls are greyed out with `Util::DisableGuard`, and a line of text says it isn't available in this rendering mode yet.

This gives you a build that works at every step, and lets you port part by part. Remove each guard as its part lands. Two things to watch:

- Keep loading the settings. A user's preset must survive while the feature is off.
- Turn off the shader define as well. A shared shader that still compiles your code will ask for resources nobody provides, and in a graph mode
  a shader that fails to compile stops the game.

### 3. Port the shaders

Replace the `register(...)` declarations with one resource list from `Common/OrgResources.hlsli`; the shader's body stays as it is. Then check it:

```bash
python tools/check-dual-target-shaders.py "features/My Feature/Shaders/MyFeature/MyCS.hlsl"
```

The check also builds the shader with FXC. That rule holds for every shader until the D3D11 mode is gone, and it is not a reason to keep D3D11 code in C++.

Points that come up in nearly every port:

- **The push block holds 32 words**, one per resource handle. Per-frame values don't belong in it: they go in a latch.
- **A latch struct has the same layout in C++ and HLSL**, with no gaps and no member across a 16-byte row. Put a `static_assert` on its size.
- **Headers bring resources with them.** Each one a header declares must be in your list, as `EXTERN` or `UNREAD`. What a header declares depends on
  which features are loaded, so check with the defines the program really gets.
- **Write every texel you declare as written.** Memory is shared between textures, so an unwritten texel shows another texture's contents.
  D3D11 left the old value there, and your shader may rely on that without anyone knowing.
- Read [shader-rules.md](./shader-rules.md) for the forms that some GPUs miscompile.

### 4. Write the port class

Put the GPU work in `src/Features/MyFeature/ORGMyFeature.cpp`, with settings and menu left in the feature. Copy the shape from the template.
For each dispatch or draw you had, decide:

1. **Where it runs.** `Prepass()` becomes the `Prepass` anchor, `EarlyPrepass()` becomes `EarlyPrepass`, and so on
   (`FrameAnchors::Anchor` lists them all). Add the client to that step in `src/RenderGraph/Frame/RecipeTable.h`.
2. **What it reads and writes.** Declare all of it. The graph then orders the passes and places the barriers.
3. **What each value depends on.** This decides where it goes:

| It changes | Put it in |
|---|---|
| Every frame | The latch |
| On or off, between runs or with the weather or the place | A run gate |
| With a setting that picks other shaders or passes | The client's key |
| With the resolution | A declared texture |
| Never | The recording: group counts, a mip index |

A per-frame value in the key rebuilds the graph every frame. Look for `built` in `CommunityShaders.log` if frame times jump.

### 5. Hand the feature over to the port

`SetupResources` now only sets up the port:

```cpp
void MyFeature::SetupResources()
{
	ORGMyFeature::Get().Setup();
}
```

`Prepass()` and the other callbacks still run in a graph mode, just before their anchor, on the thread that renders. Most ports don't need them: the
client's `commit` does the per-frame work. Remove a callback that has nothing left to do.

**Delete the D3D11 code.** Community Shaders is moving to ORG completely, so a port replaces the D3D11 path and doesn't sit beside it. This also holds for a feature that
still has a D3D11 version in upstream `dev`. In the same pull request, remove:

- the D3D11 textures, buffers, samplers, states and views;
- the `Dispatch` and `Draw` calls, and the binds around them;
- the `Util::CompileShader` calls, and the feature's entries in `.github/configs/runtime-shader-variants.json`;
- hooks that only served that path, and every `if (GraphMode())` whose other branch is now empty.

In the `d3d11` mode the feature then does nothing, which is intended. Keep the old code in your branch while you read from it, and delete it before you ask for a
review. Some older ports still have both paths. Copy their graph side only.

### 6. Move the engine reads

In `Prepass()` you may be reading the sky, the player, the weather or the time. The game thread is changing those while you read. Copy
them in a snapshot capture and read the block in `commit`. [org-passes.md](./org-passes.md#game-data-for-a-pass) has the four steps.

Then look at everything that moves with time. The render thread can draw one game update several times, or skip one:

| The value | Step it with |
|---|---|
| World state in the game's time (wetness, collision) | `Snapshot::GameStep()`, or `StepOnce` when the step may miss a frame |
| Visible motion in the game's time (wind, clouds) | `Snapshot::PresentationClock::StepGameTime` |
| Is only visual (lens adaptation, glare) | `Snapshot::VisualDelta()` |
| "Previous frame" for a history or motion vectors | What the last *render* used, kept by the port |
| Blends with its own last result | `Frame::TemporalHistory`: valid only without a gap, a cut, a teleport, a load or a changed size |
| Must restart after a teleport or a load | `Snapshot::HistoryBreak()` |
| Depends on the camera | `FrameCamera::View()`, the camera that is drawn, not one captured earlier |

Writing to the engine goes through `GameThread::Write`. This includes your menu code, because the menu runs on the render thread.

### 7. Reach the scene shaders

Skip this step if nothing in `Lighting.hlsl`, `Effect.hlsl`, `Water.hlsl`, `RunGrass.hlsl` or `Particle.hlsl` uses your feature.

**These shaders have several builds.** `Lighting.hlsl` is compiled for the scene renderer (`DCLF_BINDLESS`) and for models drawn in menus
(`CS_ORG_BINDLESS` without `DCLF_BINDLESS`), where the world's features are off. The engine's shaders also still have an FXC build for the D3D11 mode, which must
keep compiling. Check your code in each one. An edit to one of these files, or to a header
they share, recompiles every shader that includes it, which can take minutes. Collect such edits and test them together.

**A texture for every pixel** is a frame texture:

1. The port publishes it at setup under a fixed id (`PublishedResources::Publish`). It must be `History` or `Persistent`.
2. An integration in `src/Features/DrawcallLimitFix/Integrations/MyFeature/` calls `RegisterFrameTexture` with the register and that id, and joins
   `IntegrationList.cpp`.
3. The register goes in `Features/Manifest.cpp`, which fails the build when two features claim the same one.
4. The log line `frame texture <name> (t<n>) reads the graph resource` shows that it works.

**Settings and constants** in `FeatureData` reach every build without extra work.

**A value for each object or material** used to come from your `SetupGeometry` or `SetupMaterial` hook. Scene objects never pass through it. Find where the
value comes from, and use the matching registration in `src/SceneRenderer/Api/Feature.h`:

| The value comes from | Use |
|---|---|
| The material | `RegisterMaterialContributor` |
| The mesh's extra data | `DeclareGeometryExtra`, read in the join rules with `LightingJoinView::Extra` |
| A flag that picks a shader branch | `RegisterLightingKeyBits`; the key has few spare bits, so look at who holds them |
| Something that changes per object during play | `RegisterShadingField` |

Such a value must be known when the object joins the scene. If a hook sets it later, it has to be reported as a write
([engine-mirror.md](./engine-mirror.md#adding-a-value)), or the scene renderer keeps the old one.

### 8. Test it

[debugging.md](./debugging.md) sets up the test runner. Use a place that shows your feature, and run each mode once:

```bash
python tools/cs-test/cs_test.py run native-vulkan+quick --stage mine
```

1. **`native-vulkan+quick`.** Does it look like your D3D11 pictures?
2. **`guest+quick`.** Wrong here too: the port. Right here and wrong in native: threads, snapshots, or a hook that native doesn't run.
3. **`native-d3d12+quick`.** Wrong only here: a barrier, a descriptor or the shader's DXIL build.
4. **`native-vulkan+core-validation`**, and a run with `CS_ORG_SHUFFLE_PASSES=<seed>`. They find accesses you forgot to declare.
5. **The changes players make:** resolution, upscaler, each setting on and off during play, a cell change, a load, a menu that pauses.

Use a series of pictures, or FlickerScope, for anything that moves. A flicker often lasts one frame, and a single picture misses it.

## What goes wrong

Most of these come from ports that looked finished.

| What you see | Usual cause |
|---|---|
| Nothing is drawn, and there is no error | A D3D11 draw or dispatch is left, or a hook that native doesn't run did the work |
| It works in guest and is missing in native | The per-frame work sat in an engine render function. Find who calls your code in native |
| A lookup table or a first fill stays empty | It ran before its source was ready, or in a run that was never submitted. Open its gate while a `Frame::OneShot` is due |
| Wrong only when the frame rate is above the update rate | A repeated snapshot counted as a new frame, so a history advanced twice or a "current" test failed |
| The effect resets again and again during a weather change | The history restarts on every rebuild or parameter change. Restart it only on a real break |
| A hitch when the weather or the place changes | That state is in the client's key, so each change builds the graphs again. Keep only settings in the key. Open and shut gates for the rest, and give a texture its size only while it is needed |
| It trails the camera when you turn | It culls or projects with the captured camera and not the drawn one |
| A layer covers the whole screen | The graph texture took the scene's format, which has no alpha. Use the format your D3D11 texture had |
| Highlights clip in HDR | The same, with an 8-bit format |
| Random noise at the edges or in the first frame | Texels that were never written, or a transient read before its first write |
| Right in the world, wrong in the inventory or on the map | The menu build of the shader, or its per-draw bits, was not changed |
| Objects at the edge of a prepass flicker or vanish | The depth build and the colour build compute different positions. Change both |
| The game stops at startup and names your client | It isn't in the recipe table |
| The game stops and names `OrgHandle_...` | A header resource is missing from the shader's list |
| Neighbouring features break after you grew a shared struct | Others copy that struct whole into their own latches. Search for its name and its size |

## Port part of a feature

You don't have to port everything at once. A part that is missing must be *off*, never half working: no resource, no define, no hook, and a line in the menu. If
the scene renderer can only supply an approximation (a default value where the engine had one per object), say so in the menu and in a comment, and
give the shader a value that is correct on its own, not an empty one.

Upstream still changes the D3D11 versions of features that have a port here. In a merge, keep our removal of that code and make the same change in the port.
Where an older port still has its D3D11 code, the merge applies cleanly and nothing tells you that the port is behind. So after each
merge, look at the upstream changes to every feature with an `ORG*.cpp` file or an integration, and make the same change there. Look for moved
calls, new formats, new history rules, extra passes and grown structs, and not only for shader edits.

## Before you open a pull request

The checklists in [the feature template](../new-feature-template/NewFeatureReadme.md#before-you-open-a-pull-request) and
[org-passes.md](./org-passes.md#15-checklist-for-a-new-pass) apply. For a port, also:

- [ ] It matches the D3D11 pictures in `native-vulkan`, `native-d3d12` and `guest`, or you can explain each difference.
- [ ] Your D3D11 code is gone: no draw, dispatch, resource or fallback is left. The log has no `[ORG native]` line that names your code.
- [ ] Nothing on the render thread waits, takes a lock another thread holds for long, or reads engine memory.
- [ ] No picture changes when the frame rate is far above or far below the update rate.
- [ ] Settings and presets from the D3D11 version still load.
- [ ] Every "not available" guard, notice and string of a finished part is gone.
- [ ] The pull request says what isn't ported.
