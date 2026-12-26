# Traced scene

`RTGIScene::SceneTracker` keeps a two level BVH of everything that is loaded: one BVH per unique mesh, and a top level
over the placed instances.

## Following the scene graph

Three mechanisms keep the instances current:

1. **Hooks** on `NiNode`'s attach and detach functions report subtrees as they join or leave the world. They are read in
   the next frame.
2. **A walk** of the whole scene graph, spread over about 45 frames, finds what no hook reports: visibility flags, swapped
   materials, and objects in the portal graph of interiors, which have no parent.
3. **Transforms** of objects that moved within the last 240 frames are read every frame, all others every 8 frames.

After a cell change the walk gets a time budget of 2 ms per frame instead, until the scene is complete.

The tracker holds references to the objects it follows. They are released after present, because draws refer to objects
without holding a reference.

## What is traced

| Object                          | Treatment                                                                            |
| ------------------------------- | ------------------------------------------------------------------------------------ |
| Opaque lit meshes               | Traced                                                                               |
| Alpha tested meshes             | Traced. Triangles are hit with the probability of their baked coverage               |
| Landscape                       | Traced. Vertices are read back from the GPU, as there is no CPU copy                 |
| Trees                           | Traced in their rest pose                                                            |
| Water                           | Recorded but does not end the ray. The hit below is tinted by the game's fog falloff |
| Fire and other emissive effects | Do not end the ray. The brightest one along the ray adds its light                   |
| Smoke, decals, glass            | Left out, as they emit nothing and each transparent layer costs                      |
| Grass                           | Left out of both BVHs, as its many small triangles would cost more than they add     |
| Characters and moving objects   | Only in reflections, see [Dynamic objects](#dynamic-objects)                         |

Billboards and particle systems face the camera and have no fixed shape. They are replaced by two or three crossed planes
whose light is scaled so that the total over all directions is the same.

## Meshes

Meshes are decoded and built on two to four low priority threads and identified by a hash of their contents, so copies
share one BVH. A mesh stays loaded for 1800 frames after its last use.

**Simplification.** meshoptimizer reduces meshes above 32 triangles towards a quarter of their triangles. The surface may
move by 3 units or 3 % of the mesh size, whichever is smaller, and vertex colours by 1 %. Probes average over areas much
larger than that. Characters are visible in reflections, so their surface may only move by 1 unit.

**Building.** TinyBVH builds a binary tree with spatial splits, which is collapsed into 8-wide nodes of 80 bytes. Child
bounds are quantized to 8 bits. Wide nodes need fewer steps and memory fetches than binary ones, which matters most on
GPUs without ray tracing hardware. Children are stored by octant, so a ray visits them roughly front to back without
sorting.

**Colours.** Hits do not sample textures, as D3D11 has no bindless resources. A compute shader averages the textures
around each vertex once and stores a colour per vertex. Coverage of alpha tested triangles is baked for four parts of each
triangle.

**Emission** changes with weather, time and animation. It is kept in a separate buffer that is updated every frame, so
changes need no rebuild.

## Dynamic objects

Probes collect light over about a second, so an object that moves would leave its light and shadow behind. Such objects
are kept out of the scene the probes trace and have a BVH of their own, which only
[reflections](screen.md#moving-objects-in-reflections) use:

| Object                                          | Dynamic                                             |
| ----------------------------------------------- | --------------------------------------------------- |
| Characters with what they carry, and banners    | Always                                              |
| Anything Havok can push: clutter, dropped items | Always, also at rest                                |
| Animated objects, such as doors and mill wheels | While they move, and until they rest for 240 frames |
| Animated objects that glow, effects and water   | Never. Their light matters more than a delay        |

Havok decides by the motion type of the rigid body, so a mug on a table is dynamic and a wall with a collision shape is
not. The glow of a dynamic object is visible in reflections but does not light its surroundings through the probes.

**Posing.** A posed mesh is stored once in its rest pose. Every nearby character that uses it has its own copy of the
triangles and nodes, which two compute shaders fill each frame ([PoseCS.hlsl](../../features/RTGI/Shaders/RTGI/PoseCS.hlsl)):

1. Each triangle is skinned with the four bone weights per vertex that the game's vertex shaders use. The bone matrices
   are the game's own for this frame, so the pose is the one on the screen.
2. The nodes are refitted to the triangles, one tree level per dispatch from the deepest up. The shape of the tree stays
   that of the rest pose. Rays then visit a few more nodes than in a new tree, but no tree has to be built.

Simplification keeps every vertex that several bones share, as the rest pose does not show how those places bend. Parts of
the body that armour hides are left out. Heads keep the expression they had when they were loaded, and projected snow is
missing on dynamic objects. At most a million triangles are posed per frame, those of the nearest characters first.

**Top level.** The instances within 3500 units of the camera are sorted along a Morton curve, and each eight neighbours
form a node. The CPU does this every frame, as it takes a fraction of the time of a proper build and the tree is small.
The bounds of a character are those of its bones' rest boxes under the current pose, which always contain the posed mesh.

## Top level

Still and moving instances have separate trees that are joined under a new root. Only the tree of the moving instances is
rebuilt when something moves. The build runs on a worker thread, and the result is swapped in when it is finished.
