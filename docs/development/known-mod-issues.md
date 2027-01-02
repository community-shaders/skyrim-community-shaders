# Known mod issues

What is known to look or act wrong with particular mods, and what each mod would have to change. [Mod compatibility](./mod-compatibility.md) has the
general rules and explains SceneWriterFramework (SWF), which most of these changes use.

Most entries come from reading the mod's source or DLL, in the version named, and the fix was not always tried. Keep the mod's own store for when
`SWF_Connect` returns null. Report on the thread that makes the store, and only for objects that are in the world.

**Hidden bits must be reported.** Several mods below hide and show objects with CommonLib's `SetAppCulled`, a plain store that no hook sees. The fix is the
same for all: `swf->Write(SWF_WRITE_HIDDEN, object, hidden ? 1 : 0)` in its place. CS also scans for such stores, but only as
[a safety net](./mod-compatibility.md#reporting-writes-through-swf): it finds them late and misses some. So each of these mods still needs the change, and
"Seen" below says what happens until the scan comes to the object.

## Mods with an open issue

### Leash Framework

- **Seen:** the rope can stay hidden or be drawn at an old place.
- **Why:** each frame, after the engine's update, it stores the world transforms of the rope's node and bones, clears the hidden bit with
  `SetAppCulled(false)`, and then calls only `UpdateWorldBound`. CS sees none of these.
- **Fix:** each frame, once the stores are done:

    ```c
    swf->Write(SWF_WRITE_HIDDEN, root, 0);           /* in place of SetAppCulled(false) */
    swf->NotifyWritten(root, SWF_FIELD_TRANSFORM);   /* for a rope on an actor: the parent of the rope's first bone */
    ```

### RaceMenu (skee64)

- **Seen:** a colour, glow or alpha that a slider or script changes alone stays as it was until the actor's 3D is made again. In a preset load the values
  show, because textures change with them.
- **Why:** `SetShaderProperty` (`ShaderUtilities.cpp`) stores the emissive colour and multiple, alpha, glossiness, specular strength and the lighting
  effects straight into the property or its material. Hair and skin tints are followed.
- **Fix:** `NotifyWritten(shaderProperty, SWF_FIELD_MATERIAL)` after the stores, once for each property.

Body and face morphs, overlays and mapped vertex buffers work. CS finds a morphed skin by watching `NiObject::CreateDeepCopy` (`SkinPartitionWatch.h`).
`NotifyWritten(geometry, SWF_FIELD_SKIN)` for each geometry on the skin, after `NIOVTaskUpdateSkinPartition::Run`, the face sculpt and
`OverlayInterface::RelinkOverlay` store theirs, would make that watch unnecessary.

### DCMF

From the source of 1.7.0.

- **Seen:** skin sets, material values, overlay alpha and order, and the actor fade keep an old state. Overlays stay shown or hidden after a change.
- **Why:** the appliers store into the actor's 3D directly. CS sees only the stores that follow an engine setter, such as those of `MapTint`.
- **Fix:**

| Where                                              | Change                                                                                                     |
| -------------------------------------------------- | ---------------------------------------------------------------------------------------------------------- |
| `Skin.cpp`, `Material.cpp`, and `Overlay.cpp` glow | `NotifyWritten(shaderProperty, SWF_FIELD_MATERIAL)` after the stores, in frames that changed something     |
| `Overlay.cpp`, `Write`                             | `shader->SetMaterialAlpha(alpha)` in place of storing `materialAlpha`. It is hooked and needs no report    |
| `Overlay.cpp`, hiding                              | `SWF_WRITE_HIDDEN`                                                                                         |
| `Overlay.cpp`, `Sort`                              | `NotifyWritten(parent, SWF_FIELD_CHILDREN)`, once for each parent                                          |
| `ActorProperty.cpp`, `SetFade`                     | `NotifyWritten(fadeNode, SWF_FIELD_FADE)`, in frames that changed the value                                |
| `BodyMorph.cpp`, `WriteRaw`                        | `NotifyWritten(geometry, SWF_FIELD_SKIN)` for each geometry on the skin, after either store of a partition |

### Simple Dual Sheath

From the source of 1.5.9.

- **Seen:** the left-hand weapon or its scabbard is missing after it is sheathed.
- **Why:** the weapon is attached while hidden, and a task shows it some updates later with a plain store (`SetVisible(true)` in
  `Controller::ProcessWeaponDrawnChange`). `GetScabbardNode_Hook` shows the left scabbard the same way.
- **Fix:** `SWF_WRITE_HIDDEN` in place of `SetVisible`, for showing and hiding.

See also [Mods that CS waits for](#mods-that-cs-waits-for).

### Immersive Equipment Displays

From the source of 1.7.4.

- **Seen:** a display hidden with its "Invisible" option stays on screen, and one shown again stays missing. Switching a display off works, since that detaches
  its model.
- **Why:** displays and skeleton nodes are hidden with plain stores (`ObjectEntryBase::State::SetVisible`, `INodeOverride::ApplyNodeVisibility`,
  `IObjectManager`'s `SetVisible` and `SetHidden`).
- **Fix:** `SWF_WRITE_HIDDEN` in all of those. After a node override stores a transform, `NotifyWritten(node, SWF_FIELD_TRANSFORM)`.

See also [Mods that CS waits for](#mods-that-cs-waits-for).

### Dynamic Helmet Hair

From the source of 1.3.8.

- **Seen:** hair shows through the helmet, or stays shown or hidden after a change.
- **Why:** the face morph puts the hair's positions back whenever the face moves. The mod pushes them in again from its hook on
  `BSFaceGenNiNode::OnVisible`, which never runs here, since CS does the culling. Its buffer swaps and hidden bits are plain stores.
- **Fix:**
    1. Push the positions after the morph. Hook the call of the per-head morph (SE 26418+0x13, AE 26999+0x13,
       `void(BSFaceGenNiNode*, std::uint8_t)`), and run `ReapplyIfOverwritten` after the original. This runs on a job thread and needs no report.
    2. After a first push or a restore outside the morph, and after swapping or restoring a buffer, `NotifyWritten(geometry, SWF_FIELD_SKIN)`.
    3. `SWF_WRITE_HIDDEN` for the hair and its parents.

### Debug Menu

From the source of 4.0.2.

- **Seen:** markers stay hidden after they are switched on, and stay on screen after they are switched off. The scan then changes them one after the other.
- **Why:** it shows and hides them with `SetAppCulled` and `CullNode`, which are plain stores.
- **Fix:**
    1. `SWF_WRITE_HIDDEN` in `Utils::CullNode`. Its last branch hides or shows a whole tree, so walk that with
       `BSVisit::TraverseScenegraphObjects` and write each object. Use the same function in `MarkerHandler::ShowSoundMarker`.
    2. `MarkerHandler::ShowLightMarker` changes the bulb's alpha property after attaching it. Do this before the attach, or call
       `NotifyWritten(shape, SWF_FIELD_PROPERTIES)` after it.

### Dynamic Candles NG

From the source of 1.1-Hotfix.

- **Seen:** a candle or lantern can be missing after it loads, with its flame floating alone. A flame or glow can stay after its candle goes out, or stay
  missing after it is lit. The wax of an unlit candle can keep glowing.
- **Why:** it hides a model while it loads and shows it once prepared (`QueueLoaded`, `ProcessLoaded`), with plain stores. It darkens the wax by storing
  `emissiveMult` and the emissive colour.
- **Fix:** `SWF_WRITE_HIDDEN` for every `SetAppCulled` on an object in the world. After the emissive stores (`Piece::Set`, `SceneManager.cpp`),
  `NotifyWritten(shape, SWF_FIELD_MATERIAL)`.

### Responsive Foliage

From the DLL of 2.1.

- **Seen:** plants don't bend.
- **Why:** each time a plant bends, the mod makes a new vertex buffer and stores it into the copy's `BSGraphics::TriShape`.
- **Fix:** `NotifyWritten(geometry, SWF_FIELD_MESH)` after the store, before releasing the old buffer.

### Smooth Terrain

From the source of 1.0.1.

- **Seen:** land near the player can keep the game's coarse mesh.
- **Why:** `TerrainSubdivision::setMesh` stores the new mesh into a quad that is already in the world. CS notices a swap when the mod releases the mesh it
  replaced (`MeshReleaseWatch.h`), and at a quad's first swap the mod keeps that one.
- **Fix:** `NotifyWritten(&shape, SWF_FIELD_MESH)` at the end of `setMesh`.

### XPMF (Extended Projected Materials Framework)

From the source of 1.0.0.

- **Seen:** projected snow and moss use the game's textures and tiling, not the profile's, so they can be darker or greyer than the snow around them.
- **Why:** it swaps the textures in around `BSLightingShader::SetupGeometry`, which never runs here. SWF can't carry this, because no engine object holds the
  textures.
- **Fix:** none in the mod yet. CS would need an interface for it.

Its mesh swaps work, because CS notices the release of the old mesh. `NotifyWritten(&shape, SWF_FIELD_MESH | SWF_FIELD_PROPERTIES)` before
`release(previous)` in `ProjectedVertexData::install` would report them exactly.

### CinematicDoF

- **Seen:** its depth of field doesn't show.
- **Why:** it copies its result into the engine's `kMAIN`, and [writes into engine textures are dropped](./mod-compatibility.md#drawing-with-d3d11).
- **Instead:** use the depth of field of CS's Post Processing.

### Improved Camera SE

- **Seen:** in first person, the head, hair, bow or quiver can show for one game update when the mod starts to hide them.
- **Why:** it hides them by scaling their nodes to 0.001 from its hook on `RenderShadowMaps`, and CS can have taken that update's poses before.
- **Fix:** none known.

### Magelight UI

- **Seen:** with 1.12.5 its pages stayed blank in earlier builds. Not tested again since.
- **Why:** it keeps its page frames on the thread of its first frame and skips those on any other. `Present` hooks now always run on the game thread, which
  should fix this.
- On D3D12 deferred contexts aren't available, so it records its pages inside its frame.

## Mods that CS waits for

NPCs are updated on worker threads that can run on after `Main::Update` returns. These mods write actors' bones and nodes on the main thread during that
time, so CS holds the NPC work off while they do (`src/Simulation/Lane/LaneWindows.cpp`). Nothing looks wrong, but the main thread can wait in large crowds.

| Mod                                              | Writes                                               | When                                                         |
| ------------------------------------------------ | ---------------------------------------------------- | ------------------------------------------------------------ |
| CBPC                                             | NPC physics bones                                    | At the start of `Main::Update`                               |
| HDT-SMP                                          | Physics bones of hair, cloth and bodies              | From `Main::Update`'s temporary effects to the scene capture |
| Immersive Equipment Displays, Simple Dual Sheath | Displays, weapons and scabbards on actors' skeletons | At the end of `Main::Update`, where they run their own tasks |

SWF reports say what changed, but don't order these writes, so they don't remove the wait.

## Mods that CS works around

These need nothing from the player or the author:

- **Precision** (2.0.6): CS keeps its updates apart from the physics step, and follows the colour and fade of its weapon trails
  (`src/Compat/Precision.h`).
- **Improved Camera SE's collision bumpers:** the mod tells a new character controller from the old one by its address, which a load can reuse. CS keeps the
  last few referenced (`src/Compat/ImprovedCamera.h`). Holding an `NiPointer<bhkCharacterController>` in the mod would do the same.
- **OBody:** its morphs go through RaceMenu, and CS finds them there.
- **Better Facial Animations** (7.0.1): CS copies a head after the whole morph job, so its lip movement is included.
