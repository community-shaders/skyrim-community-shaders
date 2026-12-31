# Traced scene

`RTGIScene::SceneTracker` keeps a two level BVH of everything that is loaded: one BVH per unique mesh, and trees over
the placed instances. Whether an object moves decides its tree:

| Tree   | Contents                                        | Built                                      |
| ------ | ----------------------------------------------- | ------------------------------------------ |
| Still  | Scenery that does not move                      | On a worker thread, when something changes |
| Moving | Scenery that moves: doors, mill wheels, banners | Every third frame                          |

Two kinds of rays trace them: those of the probes, and those of the [radiance cache](shading.md#radiance-cache) for
bounced light and shadows.

Characters, what they carry, and everything that Havok can push are in neither tree. The probes therefore see a mill
wheel turn and a door open, but not the people in a room or the plates on a table. Probes collect light over a few
seconds, and longer far away. What moves faster than that would only leave a smear in their light. The shadows of
characters and loose objects still reach the probes, through the [shadow maps](shading.md#shadows), and reflections show
them wherever the screen does.

## Following the scene graph

Three mechanisms keep the instances current:

1. **Hooks** on `NiNode`'s attach and detach functions report subtrees as they join or leave the world. They are read in the
   next frame.
2. **A walk** of the whole scene graph, spread over about 45 frames, finds what no hook reports, such as swapped materials.
3. **Transforms** of objects that moved within the last 240 frames are read every frame, all others every 8 frames. The same
   pass notices objects that the game hides or shows, and parts that a switch node has not chosen. They stay known, so they
   are back at once.

In interiors with room bounds, objects that span several rooms have no parent. The tracker reads them from the portal
graph of the cell in every frame.

When the whole scene is new, as after a loading screen, the walk gets a time budget of 2 ms per frame instead, until the
scene is complete but for at most 600 frames.

The tracker holds references to the objects it follows. They are released after present, because draws refer to objects
without holding a reference, and only on the thread that renders the world. When a loading screen opens, the tracker
gives up the whole scene, as the game presents loading screens from another thread while it loads the next cell.

## What is traced

| Object                          | Treatment                                                                                                                                                                                                                     |
| ------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Opaque lit meshes               | Traced                                                                                                                                                                                                                        |
| Alpha tested meshes             | Traced. Triangles are hit with the probability of their baked coverage                                                                                                                                                        |
| Landscape                       | Traced. Its mesh is built from the heights, normals, colours and texture weights that the game keeps per cell                                                                                                                 |
| Trees                           | Traced in their rest pose                                                                                                                                                                                                     |
| Water                           | Ends the ray where it is opaque or nothing lies below. Otherwise it tints the hit below with its colour, by the falloff of the game's water fog. The plane with ripples that the game moves along with the player is left out |
| Fire and other emissive effects | Do not end the ray. Normally the brightest in front of the hit adds its light. Effects that Light Limit Fix replaces with a light and those on characters are left out                                                        |
| Smoke, decals, glass            | Left out, as they emit nothing and each transparent layer costs                                                                                                                                                               |
| Grass                           | Left out, as its many small triangles would cost more than they add                                                                                                                                                           |
| Characters and loose objects    | Left out, see [Top level trees](#top-level-trees)                                                                                                                                                                             |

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
surface may move by 3 units (4 cm) or 3 % of the mesh size, whichever is smaller, and vertex colours by 1 %. Probes
average over larger areas than that: even a texel of their sharpest maps for reflections is about 9 cm wide at the
distance of the next probe. The surface of posed meshes may only move by a quarter of a unit, as layers of cloth can lie
close together.

**Building.** TinyBVH builds a binary tree with spatial splits, which is collapsed into 8-wide nodes of 80 bytes. Child
bounds are quantized to 8 bits. Wide nodes need fewer steps and memory fetches than binary ones, which matters most on
GPUs without ray tracing hardware. Children are stored by octant, so a ray visits them roughly front to back without
sorting.

**Emission** changes with weather, time and animation. It is kept in a separate buffer that is brought up to date in
every frame, so changes need no rebuild.

## Materials

Hits do not sample textures, as D3D11 has no bindless resources. `BakeCS` samples them once per mesh and material, and
stores four samples per triangle: at its three corners and its centre. A hit blends the four, linearly within each of
the three parts between two corners and the centre. The samples of coverage and of effect light are means over the
triangle with the weights of this blend, so the blended values have the right mean. For colours and normals only the
centre sample is such a mean. Their corner samples average the texture around the vertex, over an area whose size only
depends on the mesh, so that neighbouring triangles agree there.

| Value           | Contents                                                                                               |
| --------------- | ------------------------------------------------------------------------------------------------------ |
| Colour          | Diffuse texture with vertex colour                                                                     |
| Normal          | Normal map and vertex normal, as the tilt relative to the triangle, so it follows the pose of a banner |
| Coverage        | Share of the triangle that passes the alpha test, weighted towards the sample                          |
| Snow            | The vertex mask of projected snow                                                                      |
| Glow (optional) | Glow map. Unless the material is True PBR, texels count by the colour of the surface there             |

This takes 32 bytes per triangle, or 48 with a glow map. Specular properties are not baked, as hits only have diffuse
light.

Colours are averaged in linear light. The game's mips are averaged in sRGB, which darkens textures with strong
contrasts, so the bake reads finer mips and takes up to 256 samples of a texture on large triangles. The landscape does
without, as its layers have soft contrasts. A hit multiplies its glow by the mean colour of the surface. The weight in
the table makes that product right where only parts glow, like the panes of a window. Such parts can be small, so glow
maps get up to 1024 samples.

One frame bakes at most 96 meshes or 16384 triangles, of which those with a glow map count eightfold. While a place
loads, both limits are four times as high, as a mesh only has a rough colour until it is baked. The palettes of flames
are animated all the time. The bake follows their mean and runs again once it has moved by 5 %.

An alpha tested triangle is hit with the probability of its coverage at that point. On average this lets through as much
light as the texture does. That holds for the rays of the cache. The rays of probes use one fixed threshold per triangle
instead of a random number, so that leaves are a fixed shape to them.

## Top level trees

**Still tree.** It has thousands of instances but only changes when something is loaded, removed, hidden or shown,
starts to move or comes to rest, or gets another material. A worker thread builds it with the surface area heuristic,
which takes a few milliseconds and no GPU time. The result is swapped in when it is finished.

**Moving tree.** An object joins it when its transform changes, and returns to the still tree after it has rested for
240 frames. It stays in the moving tree until the still tree that contains it has arrived, so it is never missing.
Skinned scenery is always in it. The tree holds up to 2048 objects. Any more stay in the still tree, which follows them
with a delay.

The CPU builds it by sorting the instances along a Morton curve and grouping every eight neighbours into a node. This
takes a fraction of the time of a proper build. It happens once per [turn](probes.md#updates) of the probes, just before
the cache is lit, and whenever a new still tree arrives.

Both trees are in one buffer under a common root, so rays traverse them as one BVH. Only the root and the moving part
are uploaded with each build.

**What is in no tree.** The motion type of the rigid body decides whether Havok can push an object, so a mug on a table
is loose even at rest, and a wall with a collision shape is not. This also holds for skinned objects such as bows.
Arrows and the lit meshes of spells in flight count as loose. Objects with a radius below 32 units that keep moving by
themselves, such as butterflies and fish, are left out as well. The glow map of a loose object therefore does not light
its surroundings. The flames, particles and billboards of a candle or of a spell in flight are effects, which the probes
trace like those of scenery.

## Posing

Banners and other skinned scenery follow their bones. Such a mesh is stored once in its rest pose. Every object that
uses it has its own copy of the triangles and nodes, which two compute shaders fill
([PoseCS.hlsl](../../features/RTGI/Shaders/RTGI/PoseCS.hlsl)):

1. Each triangle is skinned with the four bone weights per vertex that the game's vertex shaders use. The bone matrices
   are the game's own, so the pose is the one on the screen.
2. The nodes are refitted to the triangles, one tree level per dispatch from the deepest up. The shape of the tree stays
   that of the rest pose. Rays then visit a few more nodes than in a new tree, but no tree has to be built.

This happens with every second build of the moving tree, as the probes do not need every pose of a banner. One that is
new is posed at once. At most a million triangles are posed at once, those of the nearest objects first. Beyond 3500
units (50 m) an object keeps its last pose. The bounds of a posed mesh are those of its bones' rest boxes under the
current pose, which always contain it.

Simplification keeps the vertices that do not clearly follow a single bone, as the rest pose does not show how those
places bend.
