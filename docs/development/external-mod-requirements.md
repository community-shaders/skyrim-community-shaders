# External mod requirements

Drawcall Limit Fix (DCLF) keeps a mirror of the scene objects it draws. Engine hooks and SceneWriterFramework (SWF) events keep
that mirror up to date. When a plugin writes straight into an engine object, no hook sees the write, and DCLF draws stale state
until something else recaptures the object.

DCLF works around the plugins it knows about. Each workaround costs something: a per-frame check, an extra copy, or a case it still
gets wrong. This page lists, per mod, what the mod would need to change so DCLF can draw it correctly without those workarounds. The
changes are small and do not affect the game without DCLF.

## Reporting writes through SWF

A plugin connects to SWF with `swf_loader.h` (`extern/SceneWriterFramework/include/swf/`). SWF is optional: when no provider is
loaded, `SWF_Connect` returns null and the plugin carries on as before.

```c
#include "swf/swf_loader.h"

static const SWF_Api* swf = SWF_Connect(2);  /* abiMinor 2 for Write; NotifyWritten needs 0 */

/* After a direct store, on the thread that made it: */
if (swf)
    swf->NotifyWritten(geometry, SWF_FIELD_SKIN);
```

A vertex or index buffer the plugin makes itself must be `D3D11_USAGE_DEFAULT` or `IMMUTABLE`, with no CPU access and only the
vertex or index bind flag, and be created with its data. CS copies the data when the buffer is created, so later changes to it are
seen only through `UpdateSubresource`.

**Report after the stores and before releasing what they replaced.** DCLF knows a mesh by its `TriShape`'s address. Once the old
TriShape is freed, a new shape can get the same address, and until the report arrives DCLF holds two objects under one mesh: one of
them is drawn with the other's.

There are two calls:

- `NotifyWritten(object, fields)` reports a store the plugin already made. `swf.h` lists which object each `SWF_FIELD_*` expects.
  DCLF also takes `SWF_FIELD_HIDDEN` on an `NiAVObject*` for a hidden bit the plugin stored itself, `SWF_FIELD_FADE` on a
  `BSFadeNode*` for its current fade, and `SWF_FIELD_CHILDREN` on an `NiNode*` whose child slots the plugin rewrote in place.
- `SWF_FIELD_MESH` on a geometry covers a shape's own mesh: its `rendererData` (a `BSGraphics::TriShape`), that TriShape's vertex
  and index buffers, its vertex description and its counts.
- `SWF_FIELD_SKIN` on a geometry covers everything its mesh is drawn from: the skin instance and partitions, the vertex and index
  buffers of its `BSGraphics::TriShape`s, and a `BSDynamicTriShape`'s `dynamicData`. Use it for skinned and dynamic shapes.
- DCLF draws a skin's partitions as one mesh. They must share one vertex buffer and each keep its CPU indices (`rawIndexData`), as the
  engine's loader leaves them; otherwise the shape is not drawn, and the log says why. Any number of partitions works, and up to 256
  bones. A new index list or vertex buffer needs a new `NiSkinPartition`: the mesh is kept as long as its partition set and vertex
  buffer stay the same.
- `Write(kind, object, value)` makes the store for the plugin and reports it (`SWF_WRITE_HIDDEN`, `SWF_WRITE_SHADER_PROPERTY`,
  `SWF_WRITE_ALPHA_PROPERTY`, `SWF_WRITE_ALPHA_FLAGS`). Prefer it where a `kind` exists. It reports nothing when the field
  already holds the value, so it cannot report a store made before it.

Writes to objects that are not attached to the world yet need no report: DCLF captures an object whole when it is attached.

## RaceMenu (skee64)

Based on the public skee64 source (`github.com/expired6978/SKSE64Plugins`, checked 2026-11-08):

- `master` (`skee64/`, last commit 2026-10-26): the classic SKSE64 build. The newest release on Nexus, 0.4.20.0 (2026-04-19, game
  1.6.1170 and GOG 1.6.1179), was built before the 2026-08 commit that adds body morph interface version 5. Its `BodyMorph`
  interface is version 4.
- `CommonLibSSE-NG` (last commit 2026-10-26): the source of the 0.5.0 betas the author posts on Patreon (b6 the newest seen), AE
  only.

Both branches apply body morphs the same way. skee64.dll exports only `SKSEPlugin_Load` and `SKSEPlugin_Version`. Its API is the
interface map it hands out at `InterfaceExchangeMessage`: `Override`, `Overlay`, `NiTransform`, `BodyMorph`, `ItemData`, `TintMask`,
`FaceMorph`, `ActorUpdateManager`, `Attachment`, `Command`, `FormTag`. Its only mod event is `NiOverride_Internal_EraseUID`.

### Body morphs

`MorphFileCache::ApplyMorph` deep-copies the skin partition with `NiObject::CreateDeepCopy` and writes the morphed vertices into
the copy. `NIOVTaskUpdateSkinPartition::Run` (`BodyMorphInterface.cpp`) uploads them and stores the new partition straight into
`NiSkinInstance::skinPartition`, under the render manager's and the skin's locks. On the main thread this happens at once. From
any other thread (an armour attached off the main thread, a plugin's call from a worker) it happens in an SKSE task a frame or more
later: `ApplyMorphs` decides by thread, whatever `deferUpdate` says. No engine writer runs and skee sends no event, so nothing
tells another renderer the shape changed.

Interface version 5 declares `IBodyMorphInterface::AddMorphShapeCallback(MorphShapeCallback, order)`, on both branches. It does not
help today:

- `BodyMorphInterface::AddMorphShapeCallback` is an empty function, so no callback is ever registered, and the callbacks
  `ApplyMorph` would call never run.
- By its own comment it runs after the vertices are morphed on the CPU, but before they are copied to the other partitions,
  uploaded and stored. It is passed the old partition, possibly on a worker thread.
- Released 0.4.20.0 does not have it at all (version 4).

Face sculpting (`FaceMorphInterface.cpp`) replaces a head's partition the same way.

**Needed:**

1. After the new partition is stored, call `NotifyWritten(geometry, SWF_FIELD_SKIN)` for every geometry that uses the skin
   instance, including the overlays on it. Call it from the task, after the store, on the main thread, both for body morphs and for
   face sculpting. The task holds only the skin instance today, so `ApplyMorph` would pass the geometry along.

   Alternatively, a callback in skee's own interface would do, if it runs after the store: implement `AddMorphShapeCallback`, and
   add a second callback (or a version 6 interface) called from `NIOVTaskUpdateSkinPartition::Run` and the face sculpt task after
   `skinPartition` is stored. Pass the geometry, its skin instance and the new partition. DCLF would register for it at
   `InterfaceExchangeMessage`. The SWF report reaches every renderer at once, so it is the one DCLF prefers.
2. Give the new partition a vertex buffer DCLF can share with the game: `D3D11_USAGE_DEFAULT`, no CPU access, created with its
   data. Do not change its contents after the partition is stored; a later morph already makes a new partition. With
   `bBodyMorphRebind=1` (the default), skee creates `D3D11_USAGE_DYNAMIC` buffers with CPU write access instead. DCLF's renderer
   cannot import those.

**Workarounds this removes:**

- (1) removes the partition checks.
  - A detour on `NiObject::CreateDeepCopy` (`SkinPartitionWatch.cpp`) names each skin partition being copied. Until a capture
    records the copy or the copy is freed, DCLF names every item holding its source, moving or not, and the main thread compares
    each one's partition against the one DCLF planned (`SkinPartitionWatch::CheckHolders`). Without it, a morph showed only after
    a cell change or reload. It is a guess from the copy, not a report of the swap: a copy for any other reason makes a few
    needless checks.
- (2) removes the vertex copy in `SkinMesh::Capture` (`SkinMesh.cpp`). DCLF builds its own copy of each morphed partition set from the CPU-side
  vertices, which costs a second copy of the vertex data in video memory. It copies a partition that is a live deep copy or whose
  shape carries skee's `SHAPEDATA` marker; a mod that rewrites any other dynamic buffer in place is still drawn by the game.

### Overlay relinking

`OverlayInterface::RelinkOverlay` (`OverlayInterface.cpp`) stores a cloned skin instance into an overlay that is already attached.

**Needed:** after the store, call `NotifyWritten(overlay, SWF_FIELD_SKIN)`.

**Workaround this removes:** the same per-frame partition check, which also catches the relink.

### Override values (NiOverride)

`SetShaderProperty` (`ShaderUtilities.cpp`) stores override values straight into the property or its material:

- emissive colour and multiple;
- tint colour;
- alpha;
- glossiness and specular strength;
- the lighting effects;
- an effect shader's emissive values.

The engine runs no setter afterwards.

**Needed:** after storing a value, call `NotifyWritten(shaderProperty, SWF_FIELD_MATERIAL)`. One call per property is enough after
several values. The texture and texture-set overrides need nothing; they already go through engine calls that DCLF hooks.

**Workaround this removes, and the case still wrong without it:**

- DCLF picks up the values only when a texture change follows them, as it does in a preset load. A value changed on its own, such
  as a RaceMenu colour or alpha slider, stays at its last capture in DCLF until the actor's 3D is attached again.
- The material-capture alpha refresh (`DrainMaterialCaptures`) becomes a fallback rather than the only path. It stays for other
  writers.

### Overlay alpha flags

The overlay install writes `alphaFlags` and `alphaThreshold` before the overlay is attached, which needs nothing.

**Needed only if** a later version changes the flags on an attached overlay: use `Write(SWF_WRITE_ALPHA_FLAGS, alphaProperty,
flags)`.

### Overlay fade node (recommended)

An overlay's shader property keeps the fade node of the template it was copied from, which belongs to no ancestor of the overlay.
The pointer can outlive the node it names. DCLF does not hold it, and fades the overlay with the actor's own fade node.

**Recommended:** when attaching an overlay, set its property's fade node to the actor's fade node, as the engine does for the
actor's own shapes. This also makes the game's own renderer fade the overlay with the actor.

### Not RaceMenu's to change

- **Face overlays** (`Face [Ovl*]`) are copies of the head's `BSDynamicTriShape`. DCLF draws them, and takes their
  positions again in each frame in which the head's morph changed them.
- **Shown flags and armour.** Overlays share their base body's skin instance. DCLF now applies a skin's partition visibility to
  every shape on it, so armour over a painted body hides the paint too. This is DCLF's own fix, not a workaround.

### Summary

| Change in skee | Where | DCLF workaround it removes |
| --- | --- | --- |
| `NotifyWritten(geometry, SWF_FIELD_SKIN)` after the partition swap, for each sharer (body morphs and face sculpting) | `NIOVTaskUpdateSkinPartition::Run`, `FaceMorphInterface` | Per-frame partition check, `CreateDeepCopy` watch |
| DEFAULT, non-CPU vertex buffer for a new partition, left unchanged | `NIOVTaskUpdateSkinPartition::Run` (`bBodyMorphRebind`) | The vertex copy in `SkinMesh::Capture` |
| `NotifyWritten(overlay, SWF_FIELD_SKIN)` after relinking | `OverlayInterface::RelinkOverlay` | Per-frame partition check |
| `NotifyWritten(property, SWF_FIELD_MATERIAL)` after override values | `SetShaderProperty` | Stale values after a slider change |
| `Write(SWF_WRITE_ALPHA_FLAGS, ...)` for flags on attached overlays | none today | none (future-proofing) |
| Overlay property's fade node set to the actor's | overlay install | Unpinned stale fade node |

## OBody (OBody-NG)

Based on the public OBody-NG source (`github.com/Aietos/OBody-NG`).

OBody does not change geometry itself. It sets RaceMenu body morph values (`SetMorph`, `ClearBodyMorphKeys`) and calls
`IBodyMorphInterface::ApplyBodyMorphs` (`Body.cpp`, `OBody::ApplyMorphs`). RaceMenu then replaces the skin partitions as described
under [Body morphs](#body-morphs). OBody's refits and preset changes run in SKSE tasks on the main thread, so RaceMenu stores the new
partitions before `ApplyBodyMorphs` returns. Afterwards OBody sends the `Obody_ApplyMorph` mod event and its plugin API's actor change
events.

**Needed:** nothing beyond RaceMenu's change above. Once skee reports its swaps, every caller is covered, OBody included.

**Recommended until RaceMenu reports its swaps:** right after `ApplyBodyMorphs` returns on the main thread (`OBody::ApplyMorphs`,
before `NotifyMorphApplied`), call `NotifyWritten(geometry, SWF_FIELD_SKIN)` for every `BSGeometry` with a skin instance in the
actor's first- and third-person 3D. The swap has happened by then, so the report is exact. Off the main thread it would come too
early: there, queue it as an SKSE task after RaceMenu's.

**Workaround this removes:** for OBody's own morphs, the `CreateDeepCopy` watch's guess and its 5 s window.

**Not OBody's to change:** the morphs RaceMenu applies when armour is attached (its `AttachBipedObject` hook) and the ones other
plugins or Papyrus scripts ask for. Only RaceMenu sees all of them.

| Change in OBody | Where | DCLF workaround it removes |
| --- | --- | --- |
| `NotifyWritten(geometry, SWF_FIELD_SKIN)` for each skinned geometry of the actor after `ApplyBodyMorphs` | `OBody::ApplyMorphs` | `CreateDeepCopy` watch, for OBody's morphs |

## DCMF

Based on the public DCMF source (`github.com/DisizMod/DCMF`, 1.7.0).

DCMF writes into the actor's 3D straight from its appliers. Most of them run on the main thread, in its call at
Main::Update+0x748 (SE), which comes after the frame's draw call, so DCLF sees them at the next frame. The rest run in its
`BSFadeNode` and `BSFaceGenNiNode` `UpdateDownwardPass` hooks and its Present hook. These are the stores no engine writer makes:

- **Skin sets** (`apply/Skin.cpp`): texture pointers stored into the material's slots in `Wear`, `Reassert` (every frame), `Restore`
  and `Late`. For a tint map, `MapTint` and `UnmapTint` give the shape a new material through `SetMaterial` and `SetFlags`, and then
  store its subsurface, detail and tint maps.
- **Material values** (`apply/Material.cpp`): the property's emissive colour and multiple, and the material's specular, gloss, rim
  light and tint colour.
- **Overlays** (`apply/Overlay.cpp`): `materialAlpha` stored every frame in `Write`, the overlay hidden with `SetAppCulled` (a store
  into the flags), and the overlays reordered in their parent's child array in `Sort`, `parentIndex` included.
- **Alpha** (`apply/ActorProperty.cpp`): `BSFadeNode::currentFade` stored every frame in `SetFade`.
- **Body morphs** (`apply/BodyMorph.cpp`): the morphed vertices uploaded with `UpdateSubresource` into the vertex buffers of the
  shape's skin partition. With the SMP patch on, `WriteRaw` also stores its own copy of the partition into
  `NiSkinInstance::skinPartition`.

### What Community Shaders handles itself

- **A setter followed by stores.** After `SetMaterial`, `SetFlags` or one of a material's own rewrites on an attached shape, DCLF
  reads the material and the shader property again on the main thread before the next frame is drawn, and takes them again if they
  changed. The stores `MapTint` makes after its setters are seen, so a tint-mapped body is drawn with its tint map.
- **Body morphs.** Another plugin's `UpdateSubresource` into one of the engine's vertex buffers is applied, in every mode, from
  any thread. The one exception is guest mode for a buffer made before the render graph started, which takes only the main
  thread's writes; DCMF makes its writes there.

Everything else above is not seen until something else captures the shape again, such as its 3D being attached again: a skin set
worn or changed with no setter call, any material value, overlay alpha and visibility, the alpha fade, the overlay order and the
SMP partition swap. A material value or slot DCMF reasserts every frame stays at what DCLF last captured.

### Needed

Connect to SWF as under [Reporting writes through SWF](#reporting-writes-through-swf), then:

1. After storing texture slots or values into a material or its shader property, call
   `NotifyWritten(shaderProperty, SWF_FIELD_MATERIAL)` once for the property, on the thread that made the stores. This covers
   `Wear`, `Reassert` (only in a frame that changed a slot), `Restore`, `Late`, `MapTint`/`UnmapTint`, `Material.cpp`'s writes and
   the overlay's emissive and tint writes.
2. Set an overlay's alpha with `shader->SetMaterialAlpha(alpha)` (`BSLightingShaderProperty` vtable slot 0x31) instead of storing
   `materialAlpha`. The engine's setter is hooked, so no report is needed.
3. Hide and show an overlay with `Write(SWF_WRITE_HIDDEN, clone, hidden)` instead of `SetAppCulled`.
4. After `skin->skinPartition = ...` in `WriteRaw`, in both directions, call `NotifyWritten(geometry, SWF_FIELD_SKIN)` for every
   geometry that uses that skin instance, the overlays on it included.
5. After `SetFade`, call `NotifyWritten(fadeNode, SWF_FIELD_FADE)`. Only in a frame that changed the value.
6. After `Sort` moved children of a node, call `NotifyWritten(parent, SWF_FIELD_CHILDREN)` once per parent.

Writes to a shape that is not attached yet need no report, such as a new overlay's properties before `AttachChild`.

**Recommended:** give an overlay's shader property the actor's fade node when attaching it, as under
[Overlay fade node](#overlay-fade-node-recommended) for RaceMenu.

| Change in DCMF | Where | What it fixes in DCLF |
| --- | --- | --- |
| `NotifyWritten(property, SWF_FIELD_MATERIAL)` after slot or value stores | `Skin.cpp`, `Material.cpp`, `Overlay.cpp` | Skin sets, material channels and overlay colours stay at their last capture |
| `SetMaterialAlpha` instead of storing `materialAlpha` | `Overlay.cpp` `Write` | Overlays stay at alpha 0 and are not drawn |
| `Write(SWF_WRITE_HIDDEN, ...)` instead of `SetAppCulled` | `Overlay.cpp` | Overlays shown or hidden late |
| `NotifyWritten(geometry, SWF_FIELD_SKIN)` after the partition swap | `BodyMorph.cpp` `WriteRaw` | The SMP body's partition swap, seen only by DCLF's `CreateDeepCopy` watch |
| `NotifyWritten(fadeNode, SWF_FIELD_FADE)` after `SetFade` | `ActorProperty.cpp` | The alpha channel's fade |
| `NotifyWritten(parent, SWF_FIELD_CHILDREN)` after `Sort` | `Overlay.cpp` | Overlay order |

## Simple Dual Sheath

Based on the public source (`github.com/SlavicPotato/SimpleDualSheath`, 1.5.9).

When a dual-wielded actor sheathes or draws, `Controller::ProcessWeaponDrawnChange` moves the left-hand weapon between the
`SHIELD` node and its sheath node (`AttachToNode`) and then shows it with `SetVisible(true)`, a direct store to the hidden bit.
Its scabbard hook (`GetScabbardNode_Hook`) shows the left scabbard the same way. No engine store runs, so SWF sends no hidden
event and DCLF's mirror keeps the weapon hidden. In guest and native the left-hand sword is missing from its sheath.

**Needed:** show and hide through SWF: `swf->Write(SWF_WRITE_HIDDEN, node, 0)` in place of `SetVisible(true)` (and `1` for a
hide), on the thread that makes the store, with `SetVisible` kept as the fallback when `SWF_Connect` returns null.

**CS's workaround until then** (`src/Compat/SimpleDualSheath.cpp`): every child attached while hidden is compared with its live
bit at each idle main tick until it changes (or about 300 ticks pass), and one shown since is reported with
`NotifyWritten(node, SWF_FIELD_HIDDEN)`. The show can come several updates after the attach: the engine attaches the weapon
through the mod's hook, and the mod's task shows it later. `Write` is no use for a store already made: it fires nothing when
the object already holds the bit.

## Immersive Equipment Displays

Based on the public source (`github.com/SlavicPotato/ied-dev`, 1.7.4).

IED shows and hides its displays and skeleton nodes with direct stores (`ObjectEntryBase::State::SetVisible`,
`INodeOverride::ApplyNodeVisibility`, `IObjectManager`'s `SetVisible` and `SetHidden`), so these flips send no hidden event either.
A display hidden with its "Invisible" option stays on screen in native. Switching a display off takes its model out through the engine's detach, which DCLF follows. **Needed:** the same
`Write(SWF_WRITE_HIDDEN, ...)` as Simple Dual Sheath; `cs-test` config `compat-ied-toggle` shows both routes, and that a reported
store is drawn. Its node-override transforms are written from its worker threads inside its own main-thread task, after the
engine's actor update; reporting them with `NotifyWritten(node, SWF_FIELD_TRANSFORM)` would keep the simulation publication's
actor records exact.

## Dynamic Helmet Hair

Based on the public source (Nexus 201462, 1.3.8).

The mod keeps hair shown under an open helmet. It shows the hair the engine hid, swaps in vertex and index buffers of its own, and
pushes the hair inside the helmet's shell by writing `dynamicData`. All of these are direct stores.

The engine's face morph puts the positions back whenever the face moves. The mod pushes them again from its hook on
`BSFaceGenNiNode::OnVisible`, which the engine's scene cull calls. Native has no such cull pass, so that hook never runs, and the hair
is drawn unpushed, over the helmet.

**Needed:**

1. After swapping or restoring a buffer (`HairSolver.cpp`, the cover cull, SMP lock and static push), call
   `NotifyWritten(geometry, SWF_FIELD_SKIN)`.
2. Show and hide hair, and its parents, with `Write(SWF_WRITE_HIDDEN, object, hidden)` in place of `SetAppCulled`.
3. Push the positions again after the morph instead of in the cull. Hook the call of the per-head morph
   (SE 26418+0x13 / AE 26999+0x13, `void(BSFaceGenNiNode*, std::uint8_t)`; keep the target it held) and run
   `ReapplyIfOverwritten` after the original. It runs on a job thread, one head per job. DCLF copies the head once the whole job is
   done, so a push made there needs no report. Report the first push and the restore, made outside the morph, with
   `NotifyWritten(shape, SWF_FIELD_SKIN)`, from any thread.

**What Community Shaders handles itself:** hair the engine shows again when the helmet comes off is seen even if the mod had already
stored the bit (`HiddenStores.cpp`, `HairVisibility`).

The `cs-test` configs are `compat-helmet-hair`, `compat-helmet-hair-ks` (SMP hair) and `compat-face-push` (reported positions, no mod
needed).

## Better Facial Animations

Based on the public source (`github.com/cyberquach/better-facial-animations`, 7.0.1, which matches Nexus 193598's 7.0.1).

While a line plays, the mod holds back the game's own lip movement and adds its own to the head's `dynamicData`, through
`BSDynamicTriShape::UpdateDynamicData` (SE 69570 / AE 70954), in its hook on every call of the per-head morph (SE 26407 / AE 26988):
the morph job's (SE 26418+0x13 / AE 26999+0x13), and the one `Main::Update` makes for the player in the race menu. At `kDataLoaded`
it puts its hook back in front of any plugin that hooked the call since, so its write comes after theirs.

**Needed:** nothing for speech. DCLF copies the head after the whole morph job, whoever hooked the call in it.

**Recommended, for versions of Community Shaders that copy the head inside that call** (in guest and native their faces have no lip
movement with this mod): in `WriteFace`, after the last `UpdateDynamicData`, call `NotifyWritten(shape, SWF_FIELD_SKIN)` once, with
any one of the head's shapes. DCLF then copies the whole head again. One call for each shape works too, but copies the head each time.

The `cs-test` config is `compat-facial-animations`.

## Responsive Foliage

Based on the released DLL (Nexus 202918, 2.1); no source was found.

When an actor comes near, the mod attaches a copy of the plant's model. Each time the plant bends it makes a new vertex buffer and
stores it into the copy's `BSGraphics::TriShape`. No engine writer runs, so in guest and native the plant stands unbent.

**Needed:** after storing the buffer, and before releasing the old one, call `NotifyWritten(geometry, SWF_FIELD_MESH)` with the copy's `BSTriShape`, on the thread that
stored it. With that report, native draws the plant bent as D3D11 does (`cs-test` configs `compat-foliage` and
`compat-foliage-reported`).

## XPMF (Extended Projected Materials Framework)

Based on the public source (`github.com/hakasapl/XPMF`, commit c0e0651, 2026-12-13).

### Mesh swaps

XPMF gives shapes that take projected snow or moss a variant of their mesh, with other vertex colours and sometimes more triangles.
`ProjectedVertexData::install` stores the variant's `rendererData`, `vertexDesc` and counts in the shape and releases the previous
TriShape. A swap from the `Clone3D` hook comes before the object is attached and is captured with it. A swap from the cell pass
(`ProjectedGeometry::apply`) is made to a shape already in the world, and no engine writer runs. In guest and native:

- the shape keeps its old mesh, so the variant's colours, coverage and triangles are missing;
- a shape can be drawn with an unrelated object's mesh, when the released TriShape's address goes to a new shape.

`apply` also lowers the alpha threshold of an alpha-tested shape, first giving the shape an alpha property of its own
(`setAlphaThreshold`). Both are direct stores. Its shader flags go through `SetFlags`, which SWF already follows.

**Needed:** in `install`, for a shape in the world, after the counts are stored and before `release(previous)`:

```cpp
if (swf)
    swf->NotifyWritten(&shape, SWF_FIELD_MESH | SWF_FIELD_PROPERTIES);
```

`SWF_FIELD_PROPERTIES` covers the alpha property and its threshold, which `apply` stores before it calls `install`. `install`
returns early when the variant is already in place. When the threshold changed in that case, report `SWF_FIELD_PROPERTIES` alone.

### Projected textures and tiling per material

A profile can name its own projected diffuse, normal, noise and detail normal textures, and its own tiling.
`ProjectedTextures::SetupGeometryHook` swaps them into `BSGraphics::State` and into the engine's tiling settings for one
`BSLightingShader::SetupGeometry` call. Native has no such call per draw: it binds the engine's projected textures once for the
frame, so every projected surface gets the game's own textures and tiling. Projected snow is then darker or greyer than the
snow around it.

SWF cannot carry this. It reports changes to engine objects, and these textures are never stored in one.

**Needed later, nothing to do yet:** this will be part of the planned CS plugins API
([cs-plugins-api.md, "Projected material sets"](cs-plugins-api.md#14-projected-material-sets)). XPMF would register its texture sets
once and mark each shape with its set. Its `SetupGeometry` hook stays for D3D11 mode.

### Summary

| Change | Where in XPMF | Without it |
|---|---|---|
| `NotifyWritten(shape, SWF_FIELD_MESH \| SWF_FIELD_PROPERTIES)` before releasing the previous mesh | `ProjectedVertexData::install`, called from `ProjectedGeometry::apply` | Stale meshes, and objects drawn with another object's mesh |
| Later, with the CS plugins API: texture sets registered, shapes marked with their set | `ProjectedTextures`, `Clone3DHook`, `ProjectedLod` | Projected surfaces use the game's textures and tiling |

## Smooth Terrain

Based on the public source (`github.com/hakasapl/SmoothTerrain`, commit 15b10c8, 2026-12-17).

The mod replaces land quads with subdivided meshes near the player, and puts the game's mesh back farther away.
`TerrainSubdivision::setMesh` stores `rendererData`, the counts and the model bound into the quad's shape. `TerrainFalloff` calls it
for quads already in the world, from `applyBuiltMesh` and `revertEntry`. No engine writer runs, so in guest and native a quad keeps
the mesh it was attached with. The mod releases the replaced mesh later (`buryMesh`), and its address can then go to another shape.

**Needed:** at the end of `setMesh`, or right after each of the two calls and before `buryMesh`:

```cpp
if (swf)
    swf->NotifyWritten(&shape, SWF_FIELD_MESH);
```

The mod's buffers come from the engine's own creation functions, so they need no change.

## Dynamic Candles NG

Based on the released source (Nexus 197182, 1.1-Hotfix, 2026-11-06).

The mod lights, puts out and replaces candles and lanterns. It hides and shows objects with CommonLib's `SetAppCulled`, which stores
the hidden bit inline, so no engine writer runs. In guest and native:

- **A whole model can stay invisible.** `SceneManager::QueueLoaded` hides some models as they load, and `ProcessLoaded` shows them
  once they are prepared (`Reveal`). If DCLF captures the model while it is hidden, it never hears that the model is shown. Particle
  flames are drawn on their own path, so they can be left floating.
- A flame or glow can stay visible after its candle goes out, or stay hidden after it is lit.
- The wax of an unlit candle can keep glowing: the mod darkens it by storing `emissiveMult` and the colour behind `emissiveColor` in
  the shape's Lighting property.

**Needed:**

1. Replace every `object->SetAppCulled(hidden)` on an object in the world with `Write(SWF_WRITE_HIDDEN, object, hidden)`, and keep
   `SetAppCulled` for when SWF is not loaded. One helper for all of them is simplest: the calls are in `SceneManager.cpp`,
   `EmbeddedCandles.cpp`, `LightManager.cpp`, `AttachedLights.cpp`, `ReLightControl.cpp`, `FlameControl.cpp` and the `Lantern*.cpp`
   files. The hide and show of a loading model (`QueueLoaded`, `ProcessLoaded`, `EndSession`, `Restore`) matter most.
2. After the emissive stores (`EmbeddedCandles.cpp` `Piece::Set`, `SceneManager.cpp`), call
   `NotifyWritten(shape, SWF_FIELD_MATERIAL)`.

The split candle meshes need no report: they are complete before they are attached, and the attach (`SetAt`) and the update after it
are engine calls that SWF follows.

## IED and Simple Dual Sheath: the epilogue read window

Both mods share SlavicPotato's common code, and both jump from `Main::Update`'s epilogue (SE 35565 +0x759 / AE 36564 +0xC3C, an
8-byte branch over `lea r11, [rsp+...]`) into code that runs their queued main-thread work. That work
writes actor 3D directly:
- IED attaches and detaches display models on actor skeletons, moves and shows its nodes, and applies its node overrides;
- Simple Dual Sheath moves the left-hand weapon and scabbard between the `SHIELD` node and its sheath nodes, and shows them.

**Why it races.** With CS's simulation lane decoupled, the lane step's tail (lists 5 to 7) keeps running on worker threads after
`Main::Update` returns, beside the main passes that follow. The tail's NPC world pass reads and writes the same skeletons: their
local and world transforms, and their child lists. The epilogue comes after CS's capture and after the frame-job wait, so these
writes land beside the running tail. Nothing in the engine orders them.

**CS's workaround** (`src/Simulation/Lane/Lane.cpp`, `Tail::LastCall`, `Plugins()`; detection through `src/Compat`): while
`ImmersiveEquipmentDisplays.dll` or `SimpleDualSheath.dll` is loaded, a read window opens after `Main::Update`'s last call
(SE +0x754 / AE +0xC37). It closes when `Main::Update` returns. The tail's writers wait while it is open, and the window waits for
the writers already running. Without a tail, nothing opens. This costs main-thread waits at high NPC counts, on every update that
has a tail beside it, whether or not the mods have tasks queued.

**Needed** (any one removes the window):
- **Preferred: run the tasks from a callback CS runs.** The mod registers its task pool's drain with CS (an actor-writer phase,
  like the bone-writer phase in [cs-plugins-api.md](cs-plugins-api.md) capability 11). CS runs it at the lane's join or sync
  point, where no world pass runs. The mod keeps its own hook as the fallback when CS is not loaded. This needs an API CS does not
  export yet.
- **Or take a writer span around the drain.** CS would export a call that holds the tail's world pass off while the mod's tasks
  run (the window, scoped to the work instead of to every update). That also needs an export CS does not have yet, and it only
  costs a wait when tasks are queued.
- **And in both cases, report the writes through SWF.** Attaches and detaches already send SWF's structure events through the
  engine's attach paths. The direct stores do not: `Write(SWF_WRITE_HIDDEN, node, hidden)` in place of `SetVisible`
  (see the two sections above), and `NotifyWritten(node, SWF_FIELD_TRANSFORM)` after each transform store on an attached node.
  Report on the thread that makes the store. A task queued from a worker thread is still drained on the main thread, so the
  report comes from the main thread.

Reporting alone does not remove the window: SWF events tell DCLF and the publication what changed, but they do not order the
mods' stores against the engine's world pass.

## CBPC and HDT-SMP

Both write NPC physics bones (hair, cloth, breasts, capes) on the main thread: CBPC at `Main::Update`'s entry, HDT-SMP from the
temp effects call (AE `Main::Update` +0x8E6) until CS's capture. With CS's simulation lane decoupled, the engine's per-actor world
pass for the same skeletons can still run on worker threads beside these writes. CS reads the bones from its published records,
so the race is between the plugin and the engine, not CS.

**CS's workaround** (`src/Simulation/Lane/Lane.cpp`, `Free()`; detection through `src/Compat`): while `cbp.dll` or `hdtSMP64.dll` is
loaded, a narrow read window covers those two spots, so the tail's world-pass writers wait while the plugin writes
(always on while one is loaded). It costs waits on the main thread at high NPC counts.

**HDT-SMP's bones in the actor records** (`WriterPublish.cpp`, `Actors::PublishPhysicsActors`): HDT-SMP writes after the
actor's world pass has published its record, and reports nothing, so the record would hold the world pass's bones. While
`hdtSMP64.dll` is loaded, each actor publish notes whether any of the actor's drawn skins sits under HDT-SMP's marker (the
`HDT Skinned Mesh Physics Object` string data its armor, hair and cloth models carry, on the geometry or a node up to the actor's
root). At the capture, before HDT-SMP's read window closes (`Lane::SetBeforeCapture`), those actors publish again on the main
thread, so the capture's take holds HDT-SMP's bones. Other actors pay nothing. CBPC needs no such publish: it writes at
`Main::Update`'s entry, before the world pass. Not covered: skins HDT-SMP drives only through its default body config
(`defaultBBPs.xml`, matched by mesh name), which carry no marker. Reporting the driven roots with
`NotifyWritten(root, SWF_FIELD_TRANSFORM)` (below) would cover every case.

**Needed** (either removes the window):
- **Preferred: write the bones from a callback CS runs.** The plugin registers its bone update with CS (a bone-writer phase,
  [cs-plugins-api.md](cs-plugins-api.md) capability 11). CS runs it at the lane's join or sync point, where no world pass for
  the same actors runs, and nothing has to wait. Until that API exists, the plugin cannot do this alone.
- **Or report the writes and take the writer span.** Wrap the bone writes in a writer span CS exposes, so the tail's world pass
  and the plugin never overlap, and report each driven root with `NotifyWritten(root, SWF_FIELD_TRANSFORM)` so the publication's
  actor records see the new bones in the same step. This also needs an API CS does not export yet.

HDT-SMP also reads parents' world transforms on its own threads at its next `FrameEvent`. That read sees the engine's values
after the world pass, as today, and needs no change.

## Precision

Based on the public source (Precision 2.0.6). Precision runs beside the asynchronous
Havok step through CS's compat hooks (`src/Compat/Precision.{h,cpp}`), so it isn't one of `Compat::UncheckedHavokMods()`. If either
hooked call is not where 2.0.6 puts it, every lane step runs inside its pass while Precision is loaded.

**What CS does on its behalf:**
- **Its main update** (its call in Main::Update, SE 35565 +0x748 / AE 36564 +0xC26) runs its pending hits, adds and removes its
  attack bodies, and reads then clears the hits its contact listener queues during the step. CS holds the tail's step proper off
  while it runs, as for the player phase.
- **Its hit-job work** (its call in the Ragdoll post physics job, SE 38112 +0x104 / AE 39068 +0xFC) clones skeletons, adds and
  removes ragdolls (the player's too) and converts constraints. CS runs that call, with the game's hit jobs it wraps, at the join
  after the player's Ragdoll post physics.
- Its pre-step patch (SE 76018 +0x2A9 / AE 77851 +0x407) is inside the step's psi-step loop and needs nothing.

**What would let CS drop the hooks:** Havok access through declared safe points ([cs-plugins-api.md](cs-plugins-api.md)
capability 10): add bodies, ragdolls and listeners from a callback CS runs where no step is in flight, and hand hits from the
contact listener to the main update without a read-then-clear gap.

**Not exercised:** its `Collision_*` annotations, recoil animations and pitch modifier need Nemesis or Pandora output, which is
not installed. Its default weapon collisions (vanilla swing events) ran in lane-combat and compat-render.

## Improved Camera SE

Its collision bumpers widen the player's character controller shape once per controller, and tell a new controller from the old
one by its address alone (`BodyBumper::Update`). A load frees the controller and makes another, often at the same address, and then
the new one keeps the engine's narrow shape.

**Needed:** hold a reference to the controller it widened (`NiPointer<bhkCharacterController>`), or check that the controller's shape
is still the one it made.

**CS's workaround until then** (`src/Compat/ImprovedCamera.cpp`): the player's last four controllers stay referenced.

## CinematicDoF (CinematicDoFStandalone)

CinematicDoF runs its depth of field
in compute shaders on the D3D11 immediate context, then copies the result into the engine's `kMAIN` with
`CopySubresourceRegion`.

**What CS does:** under the render graph, other plugins' writes into engine or CS textures are dropped and logged once per call
site, in both native and guest: copies, updates, mip generation and clears. Their reads of those textures still work. Replayed as it is, the
copy would run at once on DXVK's immediate context, before the dispatches that fill its source (deferred to the present), so
an empty texture would land in `kMAIN` and the world would go black. With the write dropped, the world draws normally and CinematicDoF's
effect does not appear.

**Why CS does not replay the write:** writing into the engine's scene textures from outside the frame sidesteps the render graph's
ordering, and the effect overlaps CS's own post-processing (its DoF, and Effects11 if present), which would apply over or under
it unpredictably. CS's PostProcessing has a depth of field of its own.

**What would let it work:** run the effect as a CS post-processing step, or through a declared hook where the scene texture is
handed to the plugin in frame order ([cs-plugins-api.md](cs-plugins-api.md)), rather than writing into `kMAIN` directly.

## Magelight UI

Magelight ties its page frames to the thread of the first frame after the world is ready, and skips frames on any other thread.
In native mode that first frame runs inline on the main thread, and later frames (Renderer::End and the swap chain's Present) run on
the render thread, so its pages never update and no view is drawn ([mod-compatibility.md](mod-compatibility.md), compat2).

**Needed:** follow the thread that presents: when Present comes from a new thread, move the frame to it (its page thread already
owns Ultralight when `pageGpu` is `async`). Or run the frame from Present alone, without the End hook.

**CS's workaround until then:** none; its views are missing in native mode and drawn in guest mode.
