# DCLF architecture

Drawcall Limit Fix (DCLF) is the scene renderer. It draws the game's world: statics, terrain, trees, grass, actors, effects, distant LOD and all
their shadows. The engine's own render of the world is never entered, so an object that DCLF leaves out is drawn by nobody. The log names it:
`[DCLF] <family>: '<name>' is not drawn: <reason>`.

The details are in the headers of the code named here. Paths are relative to `src/`.

## How it works

The game culls each object on the CPU and draws it with a draw call of its own. DCLF keeps one persistent list of all objects instead. Every view
(the camera, shadow maps, reflections, first person) is culled from that list, and the survivors are drawn with a few indirect draws.

1. **Hooks** on the engine's functions report each change of the scene as an event, on the thread that makes it. Most of them come from
   SceneWriterFramework (`extern/SceneWriterFramework`).
2. **The scene lane**, a background job, applies the events to a **mirror**: DCLF's own copy of what it needs to know of the scene. From the mirror it
   decides how each object is drawn, and gives it a slot with its geometry, material and pipeline.
3. It **publishes** the result as one immutable version of the scene.
4. **The snapshot builder**, also in the background, makes the GPU buffers for that version and records the command lists that draw it.
5. **The render thread** takes the newest version that is complete, writes the frame's values and submits. If none is new, it draws the one it has.

What objects exist and how they look goes through these five steps, and takes some frames. What changes all the time (transforms, bones, fades) skips them:
it is sampled in each game update and uploaded as frame values (`SceneRenderer/Gpu/FrameValues.h`). So a scene where things only move
publishes nothing.

Which thread may do what is in [render-thread.md](./render-thread.md).

## A frame on the GPU

The frame is a fixed sequence of render graph epochs. `Features/DrawcallLimitFix/Schedule/Frame.cpp` lists the passes of each, with the reasons for
their order. In short:

1. Upload the frame's values, then cull and draw the **shadow maps**.
2. Cull the list for the main view and draw its **depth**. This has two phases: objects are first tested against the last frame's depth, then the
   rejected ones against the new one.
3. In the same epoch, draw the reflection's faces and first person's depth.
4. Draw **colour** into the G-buffer, testing for equal depth.
5. After the lighting, draw what blends, sorted on the CPU: glass, effects, particles.

DCLF can also cull and record on the CPU (`SceneRenderer/Render/Direct/Direct.h`). By default interiors use this and exteriors the GPU. The
scene and its data are the same, but **a change to culling or draws has to work in both**. `CS_DCLF_PIPELINE=gpu` or `cpu` forces one.

## Where code goes

| Folder                                    | Holds                                                                                 |
| ----------------------------------------- | ------------------------------------------------------------------------------------- |
| `SceneRenderer/`                          | The core: what every kind of object and every view shares. It names none of them      |
| `SceneRenderer/Api/`                      | The contracts that the folders below register through                                 |
| `SceneRenderer/EngineAccess/`             | Hooks, captures, and everything that knows the engine's memory layout                 |
| `Features/DrawcallLimitFix/Features/`     | One folder per kind of object or view: grass, decals, shadows, water                  |
| `Features/DrawcallLimitFix/Integrations/` | One folder per Community Shaders feature that gives DCLF's draws a value or a texture |
| `Features/DrawcallLimitFix/Schedule/`     | The order of the passes                                                               |
| `package/Shaders/SceneRenderer/`          | The culling and draw shaders. `BuildDrawsCS.hlsl` culls for every feature in one walk |

To add a kind of object, a view or an integration, make a folder with an `Api::Feature` (`SceneRenderer/Api/Feature.h`) and list it in `FeatureList.cpp`
or `IntegrationList.cpp`, after those whose registrations it needs. Most Community Shaders features need none of this: see
[NewFeatureReadme.md](../new-feature-template/NewFeatureReadme.md).

Includes point one way: the core includes no feature, and features stay out of the core's implementation headers. `python tools/layer-check.py` checks it.

## Invariants

**The scene**

- **A missed change is a missing hook.** When an object is drawn as it was before a change, find the code that wrote it and report that write. Don't read the
  object again on a timer: the error would only be rarer.
- **The scene lane reads no engine memory.** The hook captures the value on the writer's thread. A new value in a record also needs a line in
  `Coordinator::FollowRecordChanges`, or nothing happens when it changes.
- **An object joins whole.** It enters all its views at once, when its geometry, textures and pipelines are ready. Until then it is missing, and the
  frame does not wait. An object that is being changed keeps its old state until the new one is ready.
- **Never key by an engine address without holding the object.** The engine reuses a freed address at once. But pin only objects that are in the world:
  one that is still being made can have a reference count of 0, and letting go of the pin would free it.
- **Materials are released through the engine's material manager** (`Coordinator::MaterialReference`). A plain smart pointer would leave a dead entry in
  the manager, and a later load crashes.

**The draws**

- **Everything recorded comes from one published version.** New vertices with old indices are a device fault.
- **Nothing that changes per frame is recorded** or put into a pass's shape or a material record. It would record or publish again in every frame.
- **A descriptor index in GPU memory is owned by the bytes that hold it.** Use `OwnedRow` (`SceneRenderer/Gpu/OwnedRows.h`). A freed index is reused at
  once, which shows as one frame with another texture on an object.
- **The depth and colour passes compute bit-identical positions,** since colour tests for equal depth ([shader-rules.md](./shader-rules.md)). What a vertex shader
  reads must be the same in both.
- **Loops over every object don't call features.** They read what the features registered as data.
- **No fixed capacities and no fallbacks.** Buffers grow. A registration that is invalid stops the game with a message.
- **Water is shaded in two places:** for the scene's water in `Water.hlsl`, and in `Features/DrawcallLimitFix/Features/Water/Port` for the rest. A change to
  one goes into the other.

## What DCLF writes back to the engine

Game code still reads some results of the engine's renderer. DCLF computes them and writes them at the entry of `Main::Update`, where no animation job
runs beside it:

- **`kAccumulated`** (bit 26 of a node's flags): whether the object was in the main camera's view, also when something hides it. Animation, trees and dynamic lights read it. It is some frames
  old, and after a load or teleport everything counts as seen until the first result arrives.
- **Fades.** DCLF is the only writer of `currentFade` for the objects it draws.
- **Visible rooms, tree culling results, and the stamp that keeps visible actors animated** at the full rate.

## Loads and late poses

- **A load ends when its objects are drawn.** `SceneRenderer/Render/LoadHold.h` keeps the loading screen up until two settled frames in a row, so nothing
  pops in. With an empty shader cache that can take minutes. Opening the map holds the last picture in the same way. New code that leaves out a draw whose
  pipeline or texture isn't ready calls `LoadHold::NoteLag`, or the hold ends too early.
- **Objects that replace their LOD don't fade in**, unlike in the game without CS. The LOD of a cell stays until all of the cell's objects that have LOD can be
  drawn, and both change in one update. A fade would show an object and its LOD at once, or leave a hole. In the cell where the player is, objects don't wait for the
  others: each fades in over the LOD until all are there. Objects without LOD fade in as in the game (`Features/Lod/LodCovers.h`).
- **A plugin can hide parts of the first-person body after the shadow maps.** Improved Camera does, by shrinking nodes. `SceneRenderer/Api/LatePoses.h` says how the
  passes from the depth on draw such a node shrunk while the shadows keep it.

## Textures

The game's textures are the largest part of its video memory, so DCLF streams them: each has only the mips that its surfaces need now
(`TextureStreaming/Streamer.h`). Code that handles game textures must know:

- **The engine's texture object is a shell without storage.** The pixels are in a window that changes its size. Get it through
  `GpuTextures`: `ResolveBinding` pins the texture at full size, and holders that follow `RelocatedViews` leave it streamed.
- **Shaders can't rely on a texture's finest mip, or on its size.**
- **All users of video memory fit themselves to one target** (`Vram/Target.h`). New code that can give memory back reads that target.

## The ray scene

With `CS_DCLF_RAY_SCENE=1`, DCLF also keeps a ray tracing acceleration structure of the world, which any pass after the depth epoch can trace. Start with
`DrawcallLimitFix::GetRayScene()` and `package/Shaders/Common/RayScene.hlsli`. It has no decals and no particles. An object that is partly faded is in it
whole, and an actor that no view sees can have an old pose.

## Checking a change

1. Run with `CS_DCLF_PARITY=1` and `CS_DCLF_STATS=1`. The first compares DCLF's copies with the engine's live objects, and what was drawn with what should
   have been.
2. Walk and turn for about a minute, so that cells load and LOD changes. A still camera hides most culling faults. Cover a town, an interior with
   rooms, a save and a load.
3. Read the log. Each check ends with `<- OK`, or with a name in capitals that marks a fault; search `src` for it. `<- NOTHING JUDGED` is no pass.
   Compare with a run of the unchanged build.
4. Check that `persistent draws` shows thousands of sequences. With nothing drawn, all checks agree.

Players can turn on "Watch for changes other plugins make" in the menu. It lists the objects that another mod changed without DCLF seeing it
([mod-compatibility.md](./mod-compatibility.md)).
