# Mod compatibility

What other SKSE plugins can rely on when Community Shaders (CS) is installed, what no longer works, and how to adapt.

CS draws every frame itself, on Vulkan or D3D12, and usually on a thread of its own. The engine's D3D11 device, context and swap chain are only handles that CS
answers. The engine's functions that draw the world are never entered.

## Drawing with D3D11

Menus made with ImGui, crosshairs and other overlays work unchanged. CS sends a plugin's D3D11 calls to a second D3D11 device on the same GPU, and lays
the result over the finished frame (`src/EnginePorts/Tripwire/ForeignDraws.h`). So:

- **Only overlays show.** A copy, clear or update into an engine texture is dropped. An effect that writes into the scene needs a port to CS. Blends
  that add or multiply act on the overlay, not on the scene.
- **Reading the scene is late.** A plugin gets a copy of an engine texture, made at the next present. Copying and mapping at once gives a black picture.
  Map a few frames later, or with `D3D11_MAP_FLAG_DO_NOT_WAIT` until it succeeds.
- **To save the picture on the screen, hook `Main::DrawFrame`'s call of the screenshot function,** as Photo Mode does, and ask for a screenshot through
  `RE::MenuControls`. CS runs the hook once the picture is ready, a few updates later. In the hook, `kSCREENSHOT`, `kFRAMEBUFFER` and the back buffer
  can be copied and mapped at once. With HDR on, the picture is an SDR version. With the menus hidden, it has no interface or overlays.
- **Occlusion queries around draws that read an engine texture measure nothing,** because those draws run at the next present. Timestamps and pipeline
  statistics don't either. The log names the plugin.
- **`CreateDeferredContext` fails on D3D12.** On Vulkan, binding an engine object in such a context crashes.
- **Shaders can't use dynamic linkage.** `CreateClassLinkage` succeeds, since effect frameworks always call it, but `GetClassInstance` and
  `CreateClassInstance` return `E_NOTIMPL`.
- **Of several engine targets bound at once, only the first shows.** The others are bound as null.
- **Present hooks run once per game update, on the game thread,** not once per drawn frame. A frame counter there counts updates, and a limiter there
  slows the game, not the picture.

The log lists what a plugin asked for and did not get. `CS_FOREIGN_DRAWS=0` drops all these draws, to test whether one causes a problem.

## Hooks on the engine's renderer

- **A hook inside the world's rendering never runs,** and installs without an error: in `Main::RenderPlayerView`, `RenderDepth`, `RenderShadowMaps`,
  `RenderWorld` and what they call, on batches and passes, on the choice of shadow casters, or on a shader's `SetupGeometry`. CS finds such hooks and
  names the plugin in the log (`[Compat] ...`) and on the Drawcall Limit Fix page.
- **A hook on a call that `RenderPlayerView` makes still runs,** because CS runs that call's hooks itself.
  This may be on the render thread, where the scene must not be changed. The hooks of `RenderShadowMaps` run on the game thread.
- **A hook on the `OnVisible` of fade, leaf or tree nodes is skipped** for the nodes that DCLF draws, since DCLF steps their fades itself.
  `Main::IsRoomVisible` is answered from DCLF's own walk through the portals, so a hook on that walk is not reached either.
- **Replacing the pixel shader of an ImageSpace effect has no effect,** nor has a hook on `BSImagespaceShader::Render` once the world is drawn.
- **The game's brightness, saturation, contrast and tint only show as far as the player lets them** while CS's Post Processing is on. Color Grading's
  Cinematic Blend and Tint Blend set the share, and are 0 by default. This covers `ImageSpaceManager::overrideBaseData`, which Photo Mode's
  Filters tab writes.
- **`Inventory3DManager::Render` draws only inside a menu's `PostDisplay`.** Other scenes that a plugin submits are not drawn, except the local map, which
  appears in a later frame.

## ENB presets

Effects11 runs ENB-style presets from the source of their `.fx` files. Encrypted ones (files that start with `KIEFX`) don't work. They never give out
their source, only the effect compiled to D3D11 bytecode, and CS would have to translate that bytecode to SPIR-V, which it can't do. Use an unencrypted
version of the preset.

## Reporting writes through SWF

The scene renderer, Drawcall Limit Fix (DCLF), draws from its own copy of the scene. The engine's functions that change an object are hooked, so a change
made through them needs nothing: `SetMaterial`, `SetFlags`, attaching and detaching, `NiAVObject::Update`. **A value that a plugin stores straight into
an object in the world is not seen,** and the old value is drawn.

SceneWriterFramework (SWF) is how a plugin reports such a store. It is a header (`extern/SceneWriterFramework/include/swf/`, MIT), and optional: without a
provider, `SWF_Connect` returns null.

```c
#include "swf/swf_loader.h"

static const SWF_Api* swf = SWF_Connect(SWF_ABI_MINOR);  /* at kPostPostLoad or later */

if (swf)
    swf->Write(SWF_WRITE_HIDDEN, object, hidden ? 1 : 0);   /* makes the store and reports it */
else
    object->SetAppCulled(hidden);

if (swf)
    swf->NotifyWritten(geometry, SWF_FIELD_SKIN);           /* after a store of your own */
```

| You stored                                                          | Report                                                  |
| ------------------------------------------------------------------- | ------------------------------------------------------- |
| The hidden bit (CommonLib's `SetAppCulled` is such a store)         | `SWF_WRITE_HIDDEN`, or `SWF_FIELD_HIDDEN` on the object |
| A material's values or textures, or a property's emissive values    | `SWF_FIELD_MATERIAL` on the shader property             |
| A shader or alpha property, or the alpha threshold                  | `SWF_FIELD_PROPERTIES` on each geometry that has it     |
| A skin instance or partition, or a `BSDynamicTriShape`'s positions  | `SWF_FIELD_SKIN` on each geometry that shares the skin  |
| A shape's `rendererData`, its buffers, vertex description or counts | `SWF_FIELD_MESH` on the geometry                        |
| A world transform, outside the engine's update; bones too           | `SWF_FIELD_TRANSFORM` on the object, or on a node above |
| `BSFadeNode::currentFade`                                           | `SWF_FIELD_FADE` on the fade node                       |
| A node's child slots, in place                                      | `SWF_FIELD_CHILDREN` on the parent                      |

- **Report after the stores, on the same thread, and before you release what they replaced.** DCLF knows a mesh by its address, and a new mesh can get
  a freed one's address.
- **An object that is not in the world yet needs no report.** Finish it, then attach it.
- **A mesh that reaches outside its old bound** needs a new `modelBound` and then `NiAVObject::Update`. Culling uses the `worldBound` which that makes.
- **New skin data needs a new `NiSkinPartition`.**
- **Lights need no report** for radius, fade and diffuse colour. Move a light with `NiAVObject::Update`.
- **Writes to actors' bones from the main thread can race the NPC work** that runs on after `Main::Update` returns, reported or not. CS makes that work
  wait for the plugins it knows (`src/Simulation/Lane/LaneWindows.cpp`).

### Mods that need to report

**Leash Framework.** Each frame, after the engine's update, it stores the world transforms of the rope's node and bones, clears the hidden bit with
`SetAppCulled(false)`, and then calls only `UpdateWorldBound`. CS sees none of these, so the rope can stay hidden or be drawn at an old place. This is
read from the mod's source. The mod needs to do this each frame, once its stores are done:

```c
swf->Write(SWF_WRITE_HIDDEN, root, 0);           /* in place of SetAppCulled(false) */
swf->NotifyWritten(root, SWF_FIELD_TRANSFORM);   /* for a rope on an actor: the parent of the rope's first bone */
```

## Running code once per simulation step

NPCs, physics and scripts can run at a rate of their own, beside the game's updates. A plugin that needs to run after each of their steps listens for the
SKSE message `kSimulationInterface` from `CommunityShaders`, which comes once the game's data is loaded. Its `addStepCallback` takes a function that CS
then calls on the main thread after every step. `src/Simulation/Step.h` has the message's number and structures.

## Buffers and textures

Buffers and textures that a plugin makes with the engine's device can be used in the scene: CS copies them and follows later writes. Buffers that the
GPU writes, and 3D and multisampled textures, are not copied. Fill a mesh's vertex or index buffer with `UpdateSubresource` or a map, or with
`CopyResource` or `CopySubresourceRegion` from a staging buffer, or from a dynamic vertex or index buffer, that the CPU filled. After a copy from any
other source, the mesh in the scene keeps its last contents. A game texture's pixels can't be read: with texture streaming on, the engine's texture has
no storage.

## Bone matrices

The engine does not draw the scene here, so it doesn't update a `NiSkinInstance` each frame. CS runs the engine's update once for each skin, when the renderer
first reads its bones, soon after the mesh has joined the world. After that:

- **`numMatrices` is right.** Before it, the count is 0 and the matrices are null, as they are in the unmodified game until a skin's first draw. To
  know the bone count at any time, use `skinData->GetBoneCount()`.
- **`boneMatrices` and `prevBoneMatrices` are valid memory but old.** They hold the pose of the last time the engine's
  update ran for the skin: that first read, or a later hit on its actor.
- **For current matrices, call the engine's update yourself**, on the main thread: `REL::RelocationID(75655, 77461)`, which takes the skin instance and
  the geometry's `world`. It does nothing when `frameID` is already the engine's current frame. Set `frameID` to -1 first if the bones have moved since.

## Working around a mod in CS

- `src/Compat/Compat.h` lists the mods CS knows, by DLL. Ask `Compat::IsLoaded`. Put a workaround in a file of its own in `src/Compat/`, or in the
  feature it belongs to.
- **A CS detour on a method of the D3D11 handles must name its caller.** CS tells a plugin's calls from the engine's by the return address, and a detour
  puts its own there:

    ```cpp
    const Tripwire::ForeignDraws::OuterCaller outer(_ReturnAddress());
    ```

- To find a write that nothing reports, turn on "Watch for changes other plugins make" on the Drawcall Limit Fix page.

## Known issues that come from other mods

These happen without CS too:

- Held weapons jump for one frame after a load: XPMSE's script `XPMSEWeaponStyleScaleEffect`.
- A crash in `TESObjectREFR::InitItemImpl` after "Yes" to a save's inactive content: one of its plugins lacks a master.
- Cloaks and hair blow further at a low update rate: HDT-SMP.
- A blue or grey sheet sweeps through a hall for some seconds: the fog of Helios' weathers.
