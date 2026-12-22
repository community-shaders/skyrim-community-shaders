# The ray scene

The ray scene is a ray tracing acceleration structure of the world that DCLF draws: one bottom level structure per distinct
mesh and per deformed object (a skin, a face, a tree in the wind, LOD land), and one top level structure with an instance per object slot. Passes inside and outside DCLF can trace it (see Tracing it). It exists only on the native path, on devices with acceleration
structures and ray queries, and only when switched on (`CS_DCLF_RAY_SCENE`). It lives in
`src/Features/DrawcallLimitFix/Features/RayScene/`, with its shaders in the matching folder of the feature's shaders.

It reads no engine memory. Everything comes from the scene tables, the geometry pool and the frame values, so an object is in the ray
scene in exactly the state DCLF draws it in.

## What is in it

`RayEligibility.cpp` decides from the tables alone, and only takes meshes in the geometry pool. It says which kind of surface an object is
(`Surface`). Each kind has its own bits in the instance mask, so a ray says what it looks for:

| Kind | Mask | What it is |
| --- | --- | --- |
| solid | `0x01`, with holes `0x02` | what the opaque depth pass draws. `kRaySceneAll` is both, and the default. |
| effects | `0x04` | effects that are blended or alpha tested: glows, light beams, webs, mist |
| blended | `0x08` | Lighting surfaces that blend or refract: glass, ice, ghosts, hair |
| water | `0x10` | water planes, flat: the waves are only in its normals |
| shadow-only | `0x20` | what no camera draws: the player's body in first person, with its textures, and casters that are only in shadow maps, without any |
| first person | `0x40` | the arms and what they hold. They are placed for the first-person camera, whose field of view is another. |
| grass | `0x80` | only with `CS_DCLF_RAY_SCENE_GRASS`. See Grass below. |

A ray that names none of the later kinds finds exactly the solid ones. The agreement check fails when a default ray hits anything else.

A blended surface or an effect is hit wherever its opacity is above 1/255, or above its own alpha reference if it has one. The opacity is the texture's alpha times the
material's and, where the material uses it, the vertices'. To look through it, a consumer blends what `RayScene_SurfaceAt` gives and traces on from there.

**What is left out**, and what a consumer loses. The first rule that refuses an object names the reason, which `ray-scene-census` counts:

- **Decals.** They lie on another surface at the same depth, so a ray would hit one or the other by chance. A hit's colour therefore lacks what the raster lays over
  the surface: rugs, blood, roads, moss.
- **Particles.** Fire, smoke and falling snow are missing in reflections. A particle system is one object whose quads turn to the camera, and a busy place has up
  to about 300. Holding them would need quads turned towards the ray, made again every frame.
- **Blended parts of the first person**, such as spells in the hands, and shadow-only casters with holes.

**Switch nodes** need nothing of their own either. The CPU decides: a child under a switch node is a member of the scene only while every
switch above it selects it (`Coordinator::SwitchSelects`), so the child that is switched off has no slot.

**Fades.** The instance shader makes the depth pass's decision (`FadedOut` in `RayInstancesCS.hlsl`, `StampFrustum` in `BuildDrawsCS.hlsl`):

1. A fade root that was in view last frame has a verdict from `FadeStateCS`. The object is in the ray scene if the root is drawn.
   A root that came into view this frame has the verdict of its seed, as in the depth pass.
2. Out of view nothing steps a root, so its verdict says nothing. A root whose fade amount is 0 is hidden at any distance (object LOD that
   loaded cells cover, references that wait for their LOD to go). Otherwise the object is in the ray scene up to its own fade-out distance from the main camera.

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
compared with the material's threshold. A tree's vertex alpha is how far the wind moves it, so it is left out. A cutout whose texture is not loaded has an inactive instance and is counted as waiting.

**Trees and plants** sway. The deform pass moves their vertices as their vertex shader does, with this frame's wind (`TreeWind`). A rigid one has a structure of its own only
while the wind reaches it. Farther out the wind moves nothing, and its instance uses the mesh that all trees of the kind share.

**LOD land** is lowered around the loaded cells, so that it does not show through them. The deform pass does the same, and poses it again only when the loaded cells
change.

**Deformed objects** are these, and skins, and faces and other dynamic shapes whose positions DCLF uploads to its second vertex stream. Each has a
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

`RayBodies.cpp` keeps them, and `RayPoses.cpp` chooses which ones a run poses: those whose pose changed since the one their positions have. Every frame, before the other builds:

1. `ray-scene.deform` (`RayDeformCS.hlsl`) writes the object's positions into its range of the `RayScene::Deformed` pages. It uses the rows and the
   blend the vertex shaders use: this frame's palette, the bones taken around the drawing camera (bone weights don't always sum to one, so
   the origin of the blend counts), or the uploaded positions of a face. The positions are in the space of the object's placement, so the
   instance is like any other, and an old pose still goes where the object goes.
2. `ray-scene.refit` refits the structures in place, which are built for updates and never compacted. A refit keeps the tree of the
   pose it was built in, so each run also builds one of them anew, in turn, until none was refit since it was built.

**What counts as changed** comes from what writes a pose, so no pose is compared with another:

- **Bones and placement**: the rows that the frame's upload sends to the GPU (`DrawnChanges.h`). It sends rows by a journal of what every writer marked, so a row
  that is not in it is not another one on the GPU either.
- **Faces**: the generation of their rows in the second vertex stream.
- **Wind**: a count of the renders whose wind rows can differ (`TreeWind::Wind`). Past the wind's reach a tree is posed once more, at rest. A tree whose clock nothing
  advances, because its reference is no tree form, changes only with its distance in the band where the wind fades.
- **The eye**: bones are blended around it, and a vertex whose weights do not sum to one goes a little with it. Halves miss one by up to 0.0004. The deform pass measures how far
  each object's weights miss it, once (`PoseRun::weighings`), and the object is posed again when the eye's way times that is over a ten thousandth of its distance.
  Until the answer is back, it is posed whenever the eye moves. The same measurement finds trees with no vertex that takes any wind.
- **The object itself**: its mesh, partitions and vertex buffers, and the loaded cells for LOD land.

A pose is compared with the one the positions really have. An object that was late, or whose run was dropped or not recorded, stays due. A new structure or a new place for the positions has no pose yet.

**The choice is made after the commit.** The upload job computes the frame's rows after the commit, on a worker. So the commit lists the candidates, and the choice runs on the
upload job's thread once it knows the changes, or in the commit when it knows them already (`FrameValues::AfterValues`). The two passes are recorded when it is made, as the draws are that
wait for the same job's culls. Nothing waits for it on the render thread. Most often the job knows the changes before the commit asks, so the choice (about 0.1 ms in a crowded place) is made there. It cannot
go to a worker: the next upload writes over the changes it reads, and nothing would hold that upload back. When the upload fails, everything counts as changed.

A structure has one geometry per partition, for the partitions of every LOD level: which level the raster draws is decided on the GPU. When the set of
partitions changes, the object gets a new structure in the same frame. `RayScene::Parts` says where each partition's vertices, indices and positions are,
and `RayScene_FetchTriangle` reads it.

A structure must be whole before its first refit. So every run builds a new one again, and sends its address again, until the GPU finished a run that
did. A run that is dropped leaves nothing to clean up.

One run takes up to 4 million triangles, or `CS_DCLF_RAY_SCENE_POSED_TRIANGLES`: those without a structure first, then those that changed. When there are more, the ones that look largest and
waited longest go first. The rest keep their last pose, stay due and are counted as late.
Deformed objects have their own pages. A quarter of the budget is kept for them, and they get up to half where the other structures leave room. When their
pages are full, the farthest give way to nearer ones that wait. Only one that would take a quarter of the budget alone is left out.

**The pose is as fresh as the palette.** The engine animates the actors that DCLF's views see, so an actor that none of them sees can be in an old pose, in
the ray scene as in the frame values.

### Grass

`CS_DCLF_RAY_SCENE_GRASS=<radius>` puts the grass around the eye into the ray scene (`RayGrass.cpp`). It is off by default. Grass is not in the object slots: `ray-scene.grass` goes over
the instances of the grass draw family's tables on the GPU, after `ray-scene.instances`, and appends one instance per cluster within the radius. `CS_DCLF_RAY_SCENE_GRASS_MOST` (32,768) limits
them. When there are more, whole rings are left out, the farthest first, so the choice does not flicker.

There is one structure per grass mesh, a few hundred kilobytes in all. A cluster's instance names a `RaySceneObject` that its bucket shares, past the object slots, so
`RaySceneHit::Object` is no object slot there. Check the kind before looking one up.

Grass is approximate. It stands as planted: wind and Grass Collision are left out, and so is the thinning with distance. The full mesh is used at every distance.

### Tree LOD

The game's tree LOD is crossed planes that stand in for the trees of cells that are not loaded. A LOD generator can put those trees into the object LOD instead, and then there is
nothing here. `ray-scene.tree-lod` (`RayTreeLod.cpp`) works like the grass pass: a structure per mesh (`MeshSet`, which both use), and an instance for each tree the engine shows,
from the tables the tree LOD draws read. All of them are in the scene, at any distance.

The raster writes their depth like any cutout, so a default ray finds them, with `kRaySceneObjectTreeLod` in the object's flags. `RaySceneHit::Object` is a row that the trees
of a mesh share. They stand where the raster has them, but Tree Wind does not bend them. Their light is baked into the texture, and their normals say nothing about the tree.

### Instances and the top level structure

Every frame rewrites all instances from the same placements the depth pass draws with, relative to an anchor (the eye's 4096-unit
cell), and builds the top level structure from scratch. Instance `i` is object slot `i`, and has it as its instance ID. Rays must be given relative to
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
| `RayScene_Trace(scene, ray, flags, [mask,] spread, hit)` | the nearest hit, with the alpha test |
| `RayScene_Occluded(scene, ray, flags, [mask,] spread)` | whether anything is in the way, with the alpha test. It stops at the first hit. |
| `RayScene_TraceOpaque(scene, ray, flags, mask, hit)` | the nearest hit without texture lookups. The mask leaves cutouts out or takes them as solid. |
| `RayScene_SurfaceAt(scene, ray, hit, width)` | what was hit: its kind, flags, colour, opacity, normal, texture coordinates and material slot |
| `RayScene_Object`, `RayScene_FetchTriangle`, `RayScene_Interpolate` | the parts of that. A triangle is named by the hit's range and primitive. |

A mask is any of `kRaySceneAll`, `kRaySceneEffects`, `kRaySceneBlended`, `kRaySceneWater`, `kRaySceneShadowOnly`, `kRaySceneFirstPerson` and `kRaySceneGrass`.

`RayScene_SurfaceAt` does not know everything:

- The normal is the vertices', or the triangle's where they have none. A skin has only the triangle's, because nothing keeps its turned normals. The normal map is named in
  `RaySceneObject` but not applied.
- The colour is the colour texture as stored. The other layers of a landscape, vertex colours, tints, and decals are not in it.
- An effect's shader changes the opacity further (falloff, soft edges, its palette), which only its material knows.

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
  the surface pixels may be like that, and 5% of those of trees on top.
- **fading**: the ray hit an object that is fading, in front of what the raster drew. The raster blends it in later, so its pixels say nothing.
- **rasterOnly**: the raster has something a default ray does not find, such as grass, the first person's arms and the core of blended hair.
- **skinEdge**: the edge pixels whose ray hit a deformed object.

It also fails when any shown instance has no structure (`missing`), and when any structure is not built or not compacted.
`rayscene.verify=movers:<percent>` runs in the next frame, settled or not. It also needs moving objects in view, and 99.9% of the pixels where
a ray hits one, with nothing of the raster in front, must match.
`rayscene.verify=walk:<percent>` also runs in the next frame, and is for a camera that moves through changing object LOD. It needs object
LOD in view, shapes with several ranges, and ranges that changed since the world began, and it fails if a change left an object without any
structure. Its limit for `alphaEdge` is 4%, because at that distance a tree's needles are smaller than a pixel. What fails with stale ranges is `bvhFront`.
`rayscene.verify=skins:<percent>:<frames>` checks that many frames after each other, without a gap, and prints the worst: of the pixels where a ray hits a
deformed object, with nothing of the raster in front, the share must match. `fading` pixels don't count. It also fails when an object has an old pose or no structure. The share of
every frame is logged. A frame that never reached the GPU has no picture to compare; the log counts them, and more than one in ten fail the check.
`rayscene.verify=sway:<percent>:<frames>` does the same for trees and plants. An old pose does not fail it, because more trees can change than a run takes: the share says
what that does. It is well under 100% in a forest, where most tree pixels are edges of leaves smaller than a pixel.
`rayscene.verify=poses:<percent>:<frames>` compares poses, not pictures. In every run the GPU makes the pose of every deformed object that had one, and compares it with the positions
the object has, before the run poses any. It fails when an object that is left alone is off by more than its distance allows ("a changed object was left out"), and when more than the percentage of the posed
triangles had their pose already ("still objects were posed"). The log has the worst object of every kind.
`rayscene.verify=land:<percent>` needs LOD land in at least 5% of the picture, and judges the share of its pixels that match.
`rayscene.verify=tree-lod:<percent>` needs tree LOD in at least 0.5% of the picture, and judges its pixels likewise. Its trees are a few pixels wide, so most of what does not match is an edge. Every check allows 10% of them in front of the raster, on their own count.
`rayscene.verify=<kind>:<percent>` with `blended`, `effects`, `water`, `shadow-only`, `first-person` or `grass` sends a second ray through every pixel that looks for that kind alone. The kind must cover
that share of the picture, and 99.9% of its hits must be where the object's placement puts the triangle that was hit. The opaque depth has the first person's arms, so 99% of
their hits must also be at that depth, from the first-person camera. Grass must be within 24 units of the depth in 65% of its pixels: the wind moves it in the raster.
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
| `ray-scene-trees` | a forest in the wind, 60 frames after each other, then LOD land from above | `ray-scene-other-wind`, `ray-scene-high-land` |
| `ray-scene-poses`, `ray-scene-poses-flight` | which deformed objects are posed: a fight, a hall, a forest, the same with the game's time held, and a flight | `ray-scene-keep-poses`, `ray-scene-pose-all` |
| `ray-scene-surfaces` | water, effects, blended surfaces, the first person's arms and hidden body | `ray-scene-solid-surfaces`, `ray-scene-shifted-surfaces` |
| `ray-scene-grass` | a meadow | `ray-scene-shifted` |
| `ray-scene-tree-lod` | the game's far trees, from above | `ray-scene-shifted` |
| `ray-scene-lod` | a flight over cells that load, so the object LOD's ranges change | `ray-scene-keep-ranges` |
| `ray-scene-switch` | plants before and after they are harvested | |
| `ray-scene-fades` | a city with short fade-out distances, where half of the objects are gone | `ray-scene-skip-fades` |
| `ray-scene-probe` | a consumer outside DCLF | `ray-scene-probe-anchor` |
| `ray-scene-trip`, `ray-scene-budget`, `ray-scene-menu` | changing worlds, a small budget, the menu | |
