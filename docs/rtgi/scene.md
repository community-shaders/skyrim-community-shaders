# Traced scene

`RTGIScene::SceneTracker` keeps a two level BVH of everything that is loaded: one BVH per unique mesh, and trees over the
placed instances. What an object is decides its tree:

| Tree    | Contents                                                     | Built                                      | Traced by                                         |
| ------- | ------------------------------------------------------------ | ------------------------------------------ | ------------------------------------------------- |
| Still   | Scenery that does not move                                   | On a worker thread, when something changes | Probes, and reflections for occlusion and shadows |
| Moving  | Scenery that moves: doors, mill wheels, banners              | Every frame                                | Probes, and reflections for occlusion and shadows |
| Dynamic | Characters with what they carry, and all that Havok can push | Every frame, within 3500 game units (50 m) | Reflections                                       |

The probes therefore see a mill wheel turn and a door open, but not the people in a room or the plates on a table. Only
the shadows of those reach the probes, through the [shadow maps](shading.md#shadows). Probes collect light over about a
second, and longer far away, so the light of moving scenery follows it with that delay.

## Following the scene graph

Three mechanisms keep the instances current:

1. **Hooks** on `NiNode`'s attach and detach functions report subtrees as they join or leave the world. They are read in the
   next frame.
2. **A walk** of the whole scene graph, spread over about 45 frames, finds what no hook reports, such as swapped materials.
3. **Transforms** of objects that moved within the last 240 frames are read every frame, all others every 8 frames. The same
   pass notices objects that the game hides or shows, and parts that a switch node has not chosen. They stay known, so they
   are back at once.

In interiors with room bounds, objects that span several rooms have no parent. The tracker reads them from the portal graph
of the cell in every frame.

When the whole scene is new, as after a loading screen, the walk gets a time budget of 2 ms per frame instead, until the
scene is complete but for at most 600 frames.

The tracker holds references to the objects it follows. They are released after present, because draws refer to objects
without holding a reference, and only on the thread that renders the world. When a loading screen opens, the tracker
gives up the whole scene, as the game presents loading screens from another thread while it loads the next cell.

## What is traced

| Object                          | Treatment                                                                                                                                                              |
| ------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Opaque lit meshes               | Traced                                                                                                                                                                 |
| Alpha tested meshes             | Traced. Triangles are hit with the probability of their baked coverage                                                                                                 |
| Landscape                       | Traced. Its mesh is built from the heights, normals, colours and texture weights that the game keeps per cell                                                          |
| Trees                           | Traced in their rest pose                                                                                                                                              |
| Water                           | Ends the ray where it is opaque or nothing lies below. Otherwise it tints the hit below with its colour, by the falloff of the game's water fog                        |
| Fire and other emissive effects | Do not end the ray. Normally the brightest in front of the hit adds its light. Effects that Light Limit Fix replaces with a light and those on characters are left out |
| Smoke, decals, glass            | Left out, as they emit nothing and each transparent layer costs                                                                                                        |
| Grass                           | Left out of both BVHs, as its many small triangles would cost more than they add                                                                                       |
| Characters and loose objects    | Only in reflections, see [Top level trees](#top-level-trees)                                                                                                           |

Billboards and particle systems face the camera and have no fixed shape. They are replaced by two or three crossed
planes that are brightest in the middle and dark at the corners. Their light is scaled so that the total over all
directions is the same. Overlapping layers count only up to a limit: one for alpha blended particles, which cover each
other, and four for billboards. Additive particles add up without a limit. The planes reach at most 40 units from their
middle, as those of a large fire would otherwise reach through the wall behind it.

Parts that the game or a mod hides through the opacity of the material are left out.

## Meshes

Meshes are decoded and built on two to four low priority threads and identified by a hash of their contents, so copies
share one BVH. Unused meshes stay loaded until their buffers need the space, and the longest unused go first.

**Simplification.** meshoptimizer reduces meshes of 32 triangles or more towards a quarter of their triangles. The
surface may move by 3 units or 3 % of the mesh size, whichever is smaller, and vertex colours by 1 %. Probes average
over areas much larger than that. The surface of skinned meshes may only move by a quarter of a unit, as characters are
visible in reflections and their clothes lie close to the body.

**Building.** TinyBVH builds a binary tree with spatial splits, which is collapsed into 8-wide nodes of 80 bytes. Child
bounds are quantized to 8 bits. Wide nodes need fewer steps and memory fetches than binary ones, which matters most on
GPUs without ray tracing hardware. Children are stored by octant, so a ray visits them roughly front to back without
sorting.

**Emission** changes with weather, time and animation. It is kept in a separate buffer that is updated every frame, so
changes need no rebuild.

## Materials

Hits do not sample textures, as D3D11 has no bindless resources. `BakeCS` samples them once per mesh and material, and
stores four samples per triangle: at its three corners and its centre. A hit blends the four, linearly within each of the
three parts between two corners and the centre. The samples of coverage and of effect light are means over the triangle
with the weights of this blend, so the blended values have the right mean. For colours and normals only the centre sample
is such a mean. Their corner samples average the texture around the vertex, over an area whose size only depends on the
mesh, so that neighbouring triangles agree there.

| Value           | Contents                                                                                                  |
| --------------- | --------------------------------------------------------------------------------------------------------- |
| Colour          | Diffuse texture with vertex colour, hair and skin tint, and the tint and detail textures of a face        |
| Normal          | Normal map and vertex normal, as the tilt relative to the triangle, so it follows the pose of a character |
| Coverage        | Share of the triangle that passes the alpha test, weighted towards the sample                             |
| Snow            | The vertex mask of projected snow                                                                         |
| Glow (optional) | Glow map                                                                                                  |

This takes 32 bytes per triangle, or 48 with a glow map. Specular properties are not baked, as hits only have diffuse
light.

An alpha tested triangle is hit with the probability of its coverage at that point. On average this lets through as
much light as the texture does. Rays that place a probe use one fixed threshold per triangle instead of a random
number, so that leaves are a fixed shape to them.

## Top level trees

**Still tree.** It has thousands of instances but only changes when something is loaded, removed, hidden or shown,
starts to move or comes to rest, or gets another material. A worker thread builds it with the surface area heuristic,
which takes a few milliseconds and no GPU time. The result is swapped in when it is finished.

**Moving tree.** An object joins it when its transform changes, and returns to the still tree after it has rested for
240 frames. It stays in the moving tree until the still tree that contains it has arrived, so it is never missing.
Skinned scenery is always in it, and keeps its last pose when it is far away. Objects with a radius below 32 units that
keep moving by themselves, such as butterflies and fish, go to the dynamic BVH instead. So do arrows and the lit meshes
of spells in flight. The particles and billboards of a spell are effects, which the probes trace.

Both trees are in one buffer under a common root, so the probes' rays traverse them as one BVH. Only the root and the
moving part are uploaded every frame.

**Dynamic BVH.** It is separate, and only [reflections](screen.md#traced-reflections) trace it.
The motion type of the rigid body decides whether Havok can push an object, so a mug on a table is loose even at rest, and
a wall with a collision shape is not. This also holds for skinned objects such as bows. The glow map of such an object is
visible in reflections but does not light its surroundings. Its flames are effects, which the probes trace like those of
scenery.

The moving tree and the dynamic BVH are built by sorting the instances along a Morton curve and grouping every eight
neighbours into a node. The CPU does this every frame, as the trees are small and it takes a fraction of the time of a
proper build.

## Posing

A skinned mesh is stored once in its rest pose. Every character or banner that uses it has its own copy of the triangles
and nodes, which two compute shaders fill each frame ([PoseCS.hlsl](../../features/RTGI/Shaders/RTGI/PoseCS.hlsl)):

1. Each triangle is skinned with the four bone weights per vertex that the game's vertex shaders use. The bone matrices
   are the game's own for this frame, so the pose is the one on the screen.
2. The nodes are refitted to the triangles, one tree level per dispatch from the deepest up. The shape of the tree stays
   that of the rest pose. Rays then visit a few more nodes than in a new tree, but no tree has to be built.

At most a million triangles are posed per frame, those of the nearest objects first. The bounds of a posed mesh are those
of its bones' rest boxes under the current pose, which always contain it.

Simplification keeps the vertices that do not clearly follow a single bone, as the rest pose does not show how those
places bend. Parts of the body that armour hides are left out. Heads keep the expression they had when they were loaded,
and projected snow is missing on characters and loose objects.
