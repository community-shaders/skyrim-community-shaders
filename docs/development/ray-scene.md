# The ray scene

The ray scene is a ray tracing acceleration structure of the opaque world that DCLF draws: one bottom level structure per distinct
mesh and per deformed object (a skin or a face), and one top level structure with an instance per object slot. Passes inside and outside DCLF can trace it (see Tracing it). It exists only on the native path, on devices with acceleration
structures and ray queries, and only when switched on (`CS_DCLF_RAY_SCENE`). It lives in
`src/Features/DrawcallLimitFix/Features/RayScene/`, with its shaders in the matching folder of the feature's shaders.

It reads no engine memory. Everything comes from the scene tables, the geometry pool and the frame values, so an object is in the ray
scene in exactly the state DCLF draws it in.

## What is in it

`RayEligibility.cpp` decides from the tables alone. An object is held when the main view draws it as an opaque mesh: no
decals, blended surfaces or water, no particles, swaying trees or LOD land (their vertex shaders move the
vertices), and only meshes in the geometry pool. The first rule that refuses an
object names the reason, which `ray-scene-census` counts.

Water is left out for the same reason as blended surfaces: it shows what is behind it, and the depth pass does not draw it.

**Switch nodes** need nothing of their own either. The CPU decides: a child under a switch node is a member of the scene only while every
switch above it selects it (`Coordinator::SwitchSelects`), so the child that is switched off has no slot.

**Fades.** The instance shader makes the depth pass's decision (`FadedOut` in `RayInstancesCS.hlsl`, `StampFrustum` in `BuildDrawsCS.hlsl`):

1. A fade root that was in view last frame has a verdict from `FadeStateCS`. The object is in the ray scene if the root is drawn.
2. Out of view nothing steps a root, so its verdict says nothing. A root whose fade amount is 0 is hidden at any distance (object LOD that
   loaded cells cover). Otherwise the object is in the ray scene up to its own fade-out distance from the main camera.

An object that is partly faded is there whole, because a ray has no partial cover. DCLF gives such an object a blended pipeline while it
fades, so the registry tells it from a blended surface by a feature bit (`kFeatureFading`). The raster draws it after the opaque depth,
without writing depth, so the agreement check counts its pixels apart.

**Object LOD** shapes (every `BSSubIndexTriShape`, bit `kFeatureObjectLod`) draw the runs of their index list whose segments are shown.
Such a shape has one bottom level structure with one geometry per run. The key of a mesh includes its runs, so when a cell loads and a
segment goes, the object gets another mesh. See "When an object's ranges change". Trees among them sway a little in the raster and stand
still in the ray scene.

**Moving objects** need nothing of their own: the instances are written each frame from the placements the depth pass draws with, so a
door or a dropped shield is where the raster has it.

**Cutouts** (alpha-tested surfaces: plants, fences, banners) share their mesh's structure with solid objects. The instance says that a
hit on it is only a candidate, and has mask bit `0x02` where solid objects have `0x01`. The tracing shader looks up the alpha
(`Common/RayScene.hlsli`). It does the raster's test in a shorter form: the engine scales the alpha reference by the same material alpha
and fade that the pixel shader multiplies in, so both cancel and the texture's alpha, times the vertices' where the material uses it, is
compared with the material's threshold. Effects with an alpha test are left out, because their shader mixes the alpha from more than
the texture. A cutout whose texture is not loaded has an inactive instance and is counted as waiting.

**Deformed objects** are skins, and faces and other dynamic shapes whose positions DCLF uploads to its second vertex stream. Each has a
structure of its own. See Deformed objects below. The mesh's own vertices still give the texture coordinates, so skinned cutouts work like others.
A dynamic shape that DCLF does not upload is refused as `second vertex stream`.

The object LOD is most of the memory outdoors, because a LOD generator puts copies of whole trees into it, as cutouts with the technique
of the full mesh. `ray-scene-census` prints the shares of cutouts and of object LOD, and the checks print what the object LOD's structures take.

An object that is hidden, or whose cell is not shown, stays in the tables with a negative bound radius. Its instance is inactive.

## From tables to structures

| Step | Thread | File |
| --- | --- | --- |
| Classify the changed slots, number the distinct meshes | the snapshot builder, at each main build | `RayRegistry.cpp` |
| Adopt the result with the object slots it belongs to | render | `RayStructures.cpp`, `InstallScene` |
| Choose this frame's builds and compactions | render, at the depth commit | `RayStructures.cpp`, `Commit` |
| Build, write the instances, build the top level | GPU, in the depth epoch, before the first draw | `RayPasses.cpp`, `RayInstancesCS.hlsl` |

The registry is a payload product (`Api/Payload.h`): an immutable `Scene` with a row per object slot (the mesh's index plus one,
the two-sided, cutout and fading bits, the material slot, the alpha threshold, the fade root and the fade-out distance), the list of distinct meshes, and where each mesh's vertices
and indices are. A mesh is known by the contents ids of its vertex and index ranges, so objects that
share a mesh share a structure, and the pool may move the ranges.

### A structure's life

`Pending` → `Building` → `Built` → `Compacting` → `Ready`.

- **Build.** A structure is built at its full size in the build page, a fixed buffer of a quarter of the budget (8 to 32 MB), and beside it
  in 64 MB pages for full-size structures, while the budget leaves as much room again for what they compact to. One commit takes up to
  512 meshes, 400,000 triangles and 32 MB of scratch memory, nearest first. The distances come from the frame values' placements,
  asked for whenever the scene changes while meshes wait. A place comes back only after two trips to the GPU (the size, then the
  compaction), so with the build page alone a slow frame rate would limit how many meshes are built a second.
- **Compaction.** The build reports its compacted size. Once that is back, a later commit copies the structure into the arena's 64 MB
  pages and frees its first place. The two kinds never share a page: the full-size pages empty and go, and leave no holes. Until then rays use the uncompacted one.
- **Eviction.** When the budget is full, a nearer mesh takes a farther one's place (see Budget). The farther one goes back to `Pending`.
- **Release.** A mesh that no object uses any more leaves the registry. Its structure is freed when the first run without it is
  done on the GPU.

The mesh's vertex and index ranges are held only until its build has run, so the pool can compact its pages later. A mesh that was
evicted gets them again from the tables, through the nearest object that uses it.

**An address exists only if its structure does.** The commands that build or compact a structure also write its address into
`RayScene::Addresses`, by mesh index. The instance shader goes slot → row → address, and a zero address makes the instance inactive.
So a run that is dropped before it executes leaves nothing behind: its meshes go back to the state they had.

**When an object's ranges change**, its new mesh has no structure yet. Until the commit that records the build, the object keeps its old mesh
as a stand-in, so its address is never 0 in between:

- The registry counts the stand-in as a user of the old mesh (`Registry::Replace`), until the new one is marked `available`. If the ranges
  change again before that, the oldest stand-in stays.
- The commit picks builds first and uploads the rows after. A mesh that replaces a stand-in is built before all others. If it finds no
  place in this commit, the uploaded row names the stand-in, and the mesh is the first of the next commit. Only when the budget is full does
  it go back among the others, by distance.
- Eviction never takes a stand-in.

The first indices of a mesh's ranges are in `RayScene::Ranges`, written by the pass that builds the structure. A mesh with a single range has
none there: its index reference starts at the range.

**Results prove themselves.** Every commit has a stamp. The instance shader writes it into `RayScene::Frame`, and the readback carries
it with the sizes. A batch counts only when its own stamp comes back. Nothing waits for it: up to eight batches are out at a time.

### Deformed objects

`RayBodies.cpp` keeps them. Every frame, before the other builds:

1. `ray-scene.deform` (`RayDeformCS.hlsl`) writes the object's positions into its range of the `RayScene::Deformed` pages. It uses the rows and the
   blend the vertex shaders use: this frame's palette, the bones taken around the drawing camera (bone weights don't always sum to one, so
   the origin of the blend counts), or the uploaded positions of a face. The positions are in the space of the object's placement, so the
   instance is like any other, and an old pose still goes where the object goes.
2. `ray-scene.refit` refits the structures in place, which are built for updates and never compacted. A refit keeps the tree of the
   pose it was built in, so each run also builds one of them anew, in turn.

A structure has one geometry per partition, for the partitions of every LOD level: which level the raster draws is decided on the GPU. When the set of
partitions changes, the object gets a new structure in the same frame. `RayScene::Parts` says where each partition's vertices, indices and positions are,
and `RayScene_FetchTriangle` reads it.

A structure must be whole before its first refit. So every run builds a new one again, and sends its address again, until the GPU finished a run that
did. A run that is dropped leaves nothing to clean up.

One run takes up to 4 million triangles: those without a structure first, then the nearest. The rest keep their last pose and are counted as late.
Deformed objects have their own pages. A quarter of the budget is kept for them, and they get up to half where the other structures leave room. When their
pages are full, the farthest give way to nearer ones that wait. Only one that would take a quarter of the budget alone is left out.

**The pose is as fresh as the palette.** The engine animates the actors that DCLF's views see, so an actor that none of them sees can be in an old pose, in
the ray scene as in the frame values.

### Instances and the top level structure

Every frame rewrites all instances from the same placements the depth pass draws with, relative to an anchor (the eye's 4096-unit
cell), and builds the top level structure from scratch. Instance `i` is object slot `i`. Rays must be given relative to
`FrameRow::anchor`.

The same dispatch writes `RayScene::Objects`: per object slot, all a hit needs (`ObjectRow`): where the triangles are, their layout, the
colour texture and sampler, the texture coordinates' offset and scale, and the alpha reference. It reads them from the material rows
the raster uses, after the frame's texture animations ran.

Rays judge front and back in the mesh's own space, the rasterizer on the screen, so an instance whose world matrix mirrors gets the
opposite winding flag. Two-sided objects switch culling off.

The rows, the instances, the top level structure's memory and its build's scratch memory are versioned buffers that grow with the
object slots, like the other scene buffers. The driver decides how large the last two are: 32 MB together on NVIDIA for 65,536 slots, over
100 MB in AMD's D3D12 driver.

### Budget

`CS_DCLF_RAY_SCENE_BUDGET_MB` (default 2048) covers the build page, the full-size pages and the arena. The default is more than any place tested
needs. When not every structure fits, the nearest meshes are held and the far field is missing.

Meshes don't arrive nearest first: a cell's meshes stream in over many frames, and on a slow machine the ones around the player can be the
last. The player also moves. So the order in which meshes wait is not enough, and what is held changes too (`MakeRoom` in
`RayStructures.cpp`):

- Built structures are compacted nearest first. One that has no room in the arena takes the room of compacted structures that are farther
  away. Those are freed when the first run without them is done on the GPU.
- Structures that find no room that way stay where they were built and are traced there, and no full-size page is added meanwhile. When the build page is full too, a waiting mesh
  replaces a farther one of them.
- The distances are measured again when the scene changes, and when the eye has moved 1024 units.

A structure is only ever replaced by a nearer one, so with the eye at rest this ends, and then nothing is built or freed any more.

### The end of a world

The world's holder rows (`DCLF.RayScene.*`) drop the whole world's structures and pages at once, through the graph's cleanup queue. The
next world starts no build until the old one is gone, because they share the build page. After a world's end the top level structure
still holds that world until the next depth commit, so a consumer must run only in frames whose depth commit had a scene.

## Tracing it

A pass outside DCLF needs three things. `src/Testing/RayProbe.cpp` with `package/Shaders/Testing/RayProbeCS.hlsl` is a small complete
example.

1. **At setup**, ask `DrawcallLimitFix::GetRayScene()`. When `available` is false there is no ray scene in this session: declare no client.
2. **In the client's `active` and `commit`**, ask again. Trace only when `built` is true: this frame's depth epoch built the ray scene. In
   other frames, such as in the main menu or after a world's end, the buffers still name what the last world had.
3. **In the pass**, bind the published resource `RaySceneAccess::kFrameId` (`Bind::Published`) as a read, on the graphics queue, and give its
   descriptor index to the shader. That read orders the pass after the build. The buffer holds the indices of the rest, so there is
   nothing else to declare, and no index to cache: they change when the scene grows.

Every anchor after the depth epoch can trace: the deferred passes, the forward passes and post-processing. The structures, the geometry
and the textures that a frame's ray scene names stay alive until that frame is done on the GPU, whatever epoch traces them.

In the shader (DXC only, `CS_ORG_BINDLESS`), `Common/RayScene.hlsli` has:

| Function | Use |
| --- | --- |
| `RayScene_Load(index)` | the frame's anchor and indices |
| `RayScene_ToAnchor(scene, world)` | a world position as rays need it |
| `RayScene_Trace(scene, ray, flags, spread, hit)` | the nearest hit, with the alpha test |
| `RayScene_Occluded(scene, ray, flags, spread)` | whether anything is in the way, with the alpha test. It stops at the first hit. |
| `RayScene_TraceOpaque(scene, ray, flags, mask, hit)` | the nearest hit without texture lookups. The mask leaves cutouts out or takes them as solid. |
| `RayScene_Object`, `RayScene_FetchTriangle`, `RayScene_Interpolate` | what was hit: positions, texture coordinates, material. A triangle is named by the hit's range and primitive. |

`spread` is the ray's width per unit of distance. The alpha test picks the mip whose texels are that wide at the hit. **A ray asks texture
streaming for nothing**: a surface that only rays see keeps the mips it has, and its cutout edges are as coarse as those.

## Checking it

With `CS_DCLF_RAY_SCENE_VERIFY`, `rayscene.verify=static:<percent>` waits until every structure is settled, then traces one ray through
every pixel of one frame's finished opaque depth and prints one `[RayScene] VERIFY PASS` or `VERIFY FAIL` line. The pixels are:

- **match**: the ray hit what the raster drew. The percentage is a share of the pixels that aren't sky.
- **bvhFront**: the ray hit something the raster doesn't have there. This is always a defect: a wrong transform, a stale instance, or an
  object that should have been left out. The limit is 200 pixels at 1080p. The first eight are logged with their object slot.
- **edge**: like bvhFront, but a neighbouring pixel has that surface, so the two only disagree about a silhouette.
- **alphaEdge**: the two disagree at a cutout, and its alpha within a texel or a mip of there is on both sides of the reference. At most 2% of
  the surface pixels may be like that.
- **fading**: the ray hit an object that is fading, in front of what the raster drew. The raster blends it in later, so its pixels say nothing.
- **rasterOnly**: the raster has something the ray scene leaves out, such as trees, terrain LOD and blended hair.
- **skinEdge**: the edge pixels whose ray hit a deformed object.

It also fails when any shown instance has no structure (`missing`), and when any structure is not built or not compacted.
`rayscene.verify=movers:<percent>` runs in the next frame, settled or not. It also needs moving objects in view, and 99.9% of the pixels where
a ray hits one, with nothing of the raster in front, must match.
`rayscene.verify=walk:<percent>` also runs in the next frame, and is for a camera that moves through changing object LOD. It needs object
LOD in view, shapes with several ranges, and ranges that changed since the world began, and it fails if a change left an object without any
structure. Its limit for `alphaEdge` is 4%, because at that distance a tree's needles are smaller than a pixel. The match share says little there
(terrain LOD and swaying trees are left out): what fails with stale ranges is `bvhFront`.
`rayscene.verify=skins:<percent>:<frames>` checks that many frames after each other, without a gap, and prints the worst: of the pixels where a ray hits a
deformed object, with nothing of the raster in front, the share must match. `fading` pixels don't count. It also fails when an object has an old pose or no structure. The share of
every frame is logged. A frame that never reached the GPU has no picture to compare; the log counts them, and more than one in ten fail the check.
`rayscene.verify=budget:<percent>` is for runs with a small budget: it expects structures to be left out and checks the match within
1024 units of the eye instead.

The match share depends on how much of the picture is trees and foliage, so a config's threshold belongs to its place and camera.

`rayprobe.verify` lets the probe trace one ray per 8x8 tile of a later stage's frame. It must hit as often as the last agreement check did
for the same tiles, within 2%.

| Config | What it checks | Compose this after it to see it fail |
| --- | --- | --- |
| `ray-scene-whiterun`, `ray-scene-dragonsreach` | a city, an interior | `ray-scene-drop`, `ray-scene-shift` |
| `ray-scene-alpha` | plants close to the camera | `ray-scene-skip-alpha` |
| `ray-scene-movers` | shields that fall and roll | `ray-scene-late-movers` |
| `ray-scene-skins` | a fight, 60 frames after each other | `ray-scene-late-skins` |
| `ray-scene-lod` | a flight over cells that load, so the object LOD's ranges change | `ray-scene-keep-ranges` |
| `ray-scene-switch` | plants before and after they are harvested | |
| `ray-scene-fades` | a city with short fade-out distances, where half of the objects are gone | `ray-scene-skip-fades` |
| `ray-scene-probe` | a consumer outside DCLF | `ray-scene-probe-anchor` |
| `ray-scene-trip`, `ray-scene-budget`, `ray-scene-menu` | changing worlds, a small budget, the menu | |
