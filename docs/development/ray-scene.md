# The ray scene

The ray scene is a ray tracing acceleration structure of the static world that DCLF draws: one bottom level structure per distinct
mesh, and one top level structure with an instance per object slot. It exists only on the native path, on devices with acceleration
structures and ray queries, and only when switched on (`CS_DCLF_RAY_SCENE`). It lives in
`src/Features/DrawcallLimitFix/Features/RayScene/`, with its shaders in the matching folder of the feature's shaders.

It reads no engine memory. Everything comes from the scene tables, the geometry pool and the frame values, so an object is in the ray
scene in exactly the state DCLF draws it in.

## What is in it

`RayEligibility.cpp` decides from the tables alone. An object is held when the main view draws it as an opaque mesh whose vertices are
its own: no decals, blended surfaces or water, no skins, particles, swaying trees or LOD land (their vertex shaders move the
vertices), no alpha testing, no mesh with several index ranges, and only meshes in the geometry pool. The first rule that refuses an
object names the reason, which `ray-scene-census` counts.

Water is left out for the same reason as blended surfaces: it shows what is behind it, and the depth pass does not draw it.

An object that is hidden, or whose cell is not shown, stays in the tables with a negative bound radius. Its instance is inactive.

## From tables to structures

| Step | Thread | File |
| --- | --- | --- |
| Classify the changed slots, number the distinct meshes | the snapshot builder, at each main build | `RayRegistry.cpp` |
| Adopt the result with the object slots it belongs to | render | `RayStructures.cpp`, `InstallScene` |
| Choose this frame's builds and compactions | render, at the depth commit | `RayStructures.cpp`, `Commit` |
| Build, write the instances, build the top level | GPU, in the depth epoch, before the first draw | `RayPasses.cpp`, `RayInstancesCS.hlsl` |

The registry is a payload product (`Api/Payload.h`): an immutable `Scene` with a row per object slot (the mesh's index plus one, and the
two-sided bit) and the list of distinct meshes. A mesh is known by the contents ids of its vertex and index ranges, so objects that
share a mesh share a structure, and the pool may move the ranges.

### A structure's life

`Pending` → `Building` → `Built` → `Compacting` → `Ready`.

- **Build.** A structure is built in the build page, a fixed buffer of a quarter of the budget (8 to 32 MB). One commit takes up to
  512 meshes, 400,000 triangles and 32 MB of scratch memory, nearest first. The distances come from the frame values' placements,
  asked for whenever meshes arrive.
- **Compaction.** The build reports its compacted size. Once that is back, a later commit copies the structure into the arena's 64 MB
  pages and frees its place in the build page. Until then rays use the uncompacted one.
- **Release.** A mesh that no object uses any more leaves the registry. Its structure is freed when the first run without it is
  done on the GPU.

The mesh's vertex and index ranges are held only until its build has run, so the pool can compact its pages later.

**An address exists only if its structure does.** The commands that build or compact a structure also write its address into
`RayScene::Addresses`, by mesh index. The instance shader goes slot → row → address, and a zero address makes the instance inactive.
So a run that is dropped before it executes leaves nothing behind: its meshes go back to the state they had.

**Results prove themselves.** Every commit has a stamp. The instance shader writes it into `RayScene::Frame`, and the readback carries
it with the sizes. A batch counts only when its own stamp comes back. Nothing waits for it: up to eight batches are out at a time.

### Instances and the top level structure

Every frame rewrites all instances from the same placements the depth pass draws with, relative to an anchor (the eye's 4096-unit
cell), and builds the top level structure from scratch. Instance `i` is object slot `i`. Rays must be given relative to
`FrameRow::anchor`.

Rays judge front and back in the mesh's own space, the rasterizer on the screen, so an instance whose world matrix mirrors gets the
opposite winding flag. Two-sided objects switch culling off.

The rows, the instances, the top level structure's memory and its build's scratch memory are versioned buffers that grow with the
object slots, like the other scene buffers. The driver decides how large the last two are: 16 MB together on NVIDIA for 65,536 slots, over
100 MB in AMD's D3D12 driver.

### Budget

`CS_DCLF_RAY_SCENE_BUDGET_MB` (default 512) covers the build page and the arena. When a compacted structure does not fit, new builds
stop as the build page fills up. What is missing is then the far field. Nothing is evicted: room comes back when meshes leave the
scene.

### The end of a world

The world's holder rows (`DCLF.RayScene.*`) drop the whole world's structures and pages at once, through the graph's cleanup queue. The
next world starts no build until the old one is gone, because they share the build page. After a world's end the top level structure
still holds that world until the next depth commit, so a consumer must run only in frames whose depth commit had a scene.

## Checking it

With `CS_DCLF_RAY_SCENE_VERIFY`, `rayscene.verify=static:<percent>` waits until every structure is settled, then traces one ray through
every pixel of one frame's finished opaque depth and prints one `[RayScene] VERIFY PASS` or `VERIFY FAIL` line. The pixels are:

- **match**: the ray hit what the raster drew. The percentage is a share of the pixels that aren't sky.
- **bvhFront**: the ray hit something the raster doesn't have there. This is always a defect: a wrong transform, a stale instance, or an
  object that should have been left out. The limit is 200 pixels at 1080p. The first eight are logged with their object slot.
- **edge**: like bvhFront, but a neighbouring pixel has that surface, so the two only disagree about a silhouette.
- **rasterOnly**: the raster has something the ray scene leaves out, such as actors, foliage and terrain LOD.

It also fails when any shown instance has no structure (`missing`), and when any structure is not built or not compacted.
`rayscene.verify=budget:<percent>` is for runs with a small budget: it expects structures to be left out and checks the match within
1024 units of the eye instead.

The match share depends on how much of the picture is actors and foliage, so a config's threshold belongs to its place and camera.

The configs are `ray-scene-whiterun`, `ray-scene-dragonsreach`, `ray-scene-trip`, `ray-scene-budget` and `ray-scene-menu`. Compose
`ray-scene-drop` or `ray-scene-shift` after the first two to see the check fail: they leave out structures and misplace the instances.
