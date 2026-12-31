# Traced scene

`RTGIScene::SceneTracker` keeps a two level BVH of everything that is loaded: one BVH per unique mesh, and trees over
the placed instances. Whether an object moves decides its tree:

| Tree   | Contents                                                     | Built                                      | Seen by             |
| ------ | ------------------------------------------------------------ | ------------------------------------------ | ------------------- |
| Still  | Scenery that does not move                                   | On a worker thread, when something changes | All rays            |
| Moving | Scenery that moves: doors, mill wheels, banners              | Every third frame                          | All rays            |
| Loose  | Characters with what they carry, and all that Havok can push | Every frame, within 3500 units (50 m)      | Rays of reflections |

Three kinds of rays trace them: those of the probes, those of the [radiance cache](shading.md#radiance-cache) for
bounced light and shadows, and those of [reflections](screen.md#rays-into-the-scene).

The probes therefore see a mill wheel turn and a door open, but not the people in a room or the plates on a table.
Probes collect light over a few seconds, and longer far away. What moves faster than that would only leave a smear in
their light. The shadows of characters and loose objects still reach the probes, through the [shadow
maps](shading.md#shadows). A reflection is traced anew in every frame and shows them where they are.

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
| Characters and loose objects    | Only in reflections, see [Top level trees](#top-level-trees)                                                                                                                                                                  |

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
average over larger areas than that, and reflections trace one ray per 8x8 pixels. The surface of posed meshes may only
move by a quarter of a unit, as layers of clothing lie close together.

**Building.** TinyBVH builds a binary tree with spatial splits, which is collapsed into 8-wide nodes of 80 bytes. Child
bounds are quantized to 8 bits. Wide nodes need fewer steps and memory fetches than binary ones, which matters most on
GPUs without ray tracing hardware. Children are stored by octant, so a ray visits them roughly front to back without
sorting.

**Emission** changes with weather, time and animation. It is kept in a separate buffer that is brought up to date in
every frame, so changes need no rebuild.

## Materials

Hits do not sample textures, as D3D11 has no bindless resources. `BakeCS` samples them once per mesh and material, and
stores a value for each corner of a triangle. A hit blends the three linearly, like vertex colours.

- **Colours and normals** are averages of the texture in a square around the vertex, so that the triangles around it
  agree. A mesh has about two triangles per vertex, and the square is as large as two of its mean ones. So the squares
  of all vertices cover the texture once, and no part of it is missing from the light.
- **Coverage, glow and the light of effects** are averages over the triangle, with the weights of the blend. A blend of
  them has the right mean, so the triangle lets through or gives off the right amount of light.

| Value           | Contents                                                                                                                                 |
| --------------- | ---------------------------------------------------------------------------------------------------------------------------------------- |
| Colour          | Diffuse texture with vertex colour. For characters also the tint of hair, skin and face, and the base colour multiplier of Advanced Skin |
| Normal          | Normal map and vertex normal, as the tilt relative to the triangle, so it follows the pose of a character                                |
| Coverage        | Share of the triangle that passes the alpha test, weighted towards the corner                                                            |
| Cover           | The vertex mask of what the game projects from above: snow, moss, ash and dust                                                           |
| Glow (optional) | Glow map. Unless the material is True PBR, texels count by the colour of the surface there                                               |

This takes 24 bytes per triangle, or 36 with a glow map. Specular properties are not baked, as hits only have diffuse
light.

The scale and offset that a material gives its texture coordinates are part of the bake. If they are animated, the bake
ignores them. Controllers do not tell what they animate, so the bake only follows values that have stayed the same since
the last visit.

Snow, moss, ash and dust that the game projects onto objects from above are one texture with a tint per object. An
instance stores the tint, multiplied by the mean of the texture, and the angle up to which it covers a face, with the
mean of the noise that the shader adds.

Colours are averaged in linear light. The game's mips are averaged in sRGB, which darkens textures with strong
contrasts, so the bake reads finer mips and takes up to 256 samples of a texture on large triangles. The landscape does
without, as its layers have soft contrasts. A hit multiplies its glow by the mean colour of the surface. The weight in
the table makes that product right where only parts glow, like the panes of a window. Such parts can be small, so glow
maps get up to 1024 samples.

One frame bakes at most 96 meshes or 16384 triangles, of which those with a glow map count eightfold. While a place
loads, both limits are four times as high, as a mesh only has a rough colour until it is baked. A texture that is still
loading holds the bake of its mesh and the completion of the scene up for at most 10 seconds. The mesh is then baked
without it, unless it is landscape or has no texture for its colour, which keep the rough one. New meshes are uploaded
at about 6 MB per frame. The palettes of flames are animated all the time. The bake follows their mean and runs again
once it has moved by 5 %.

An alpha tested triangle is hit with the probability of its coverage at that point. On average this lets through as much
light as the texture does. That holds for the rays of the cache. The rays of probes and of reflections use one fixed
threshold per triangle instead of a random number, so that leaves are a fixed shape to them.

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

**Loose tree.** It is built in the same way, but in every frame, as the rays of reflections start in every frame. It
holds the nearest 1024 objects. The motion type of the rigid body decides whether Havok can push an object, so a mug on
a table is loose even at rest, and a wall with a collision shape is not. This also holds for skinned objects such as
bows. Arrows and the lit meshes of spells in flight count as loose. So do objects with a radius below 32 units that keep
moving by themselves, such as butterflies and fish, until they have rested for 240 frames. The glow map of a loose
object is visible in reflections, but does not light its surroundings. The flames, particles and billboards of a candle
or of a spell in flight are effects, which the probes trace like those of scenery.

Rays pass the back faces of loose objects that the game draws from one side only. Otherwise a ray that starts on armour
could meet the inside of the cloth beside it.

**One buffer.** All three trees are in one buffer. The first root joins the still and the moving tree. The probes start
there. A last root joins all three, and the rays of reflections start from that one. So each ray traverses one BVH. Only
the roots, the moving part and the loose part are uploaded again.

With _Characters and Loose Objects in Reflections_ off, the tracker does not follow them at all, which saves their
meshes and the work for posing them.

## Posing

Characters and skinned scenery such as banners follow their bones. Such a mesh is stored once in its rest pose. Every
object that uses it has its own copy of the triangles and nodes, which two compute shaders fill
([PoseCS.hlsl](../../features/RTGI/Shaders/RTGI/PoseCS.hlsl)):

1. Each triangle is skinned with the four bone weights per vertex that the game's vertex shaders use. The bone matrices
   are the game's own, so the pose is the one on the screen.
2. The nodes are refitted to the triangles, level by level from the deepest up. The shape of the tree stays
   that of the rest pose. Rays then visit a few more nodes than in a new tree, but no tree has to be built.

Rays start on the surface that the screen shows, and would hit an older pose of it. A character is therefore posed in
every frame within 350 units (5 m), and less often further away, in proportion to its distance, but at least in every
eighth frame. An old pose is then never more than a few pixels off. In between it moves and turns with its skeleton.
Banners and other skinned scenery are posed in every sixth frame at most, as the probes do not need every pose of them.
All meshes of a skeleton are posed together.

To spread the cost evenly, what is most overdue is first, and some are posed ahead of their time until a frame has as
many triangles as all frames have on average. At most 131,072 triangles are posed per frame. Beyond 3500 units (50 m)
scenery keeps its last pose, and characters are left out. The bounds of a posed mesh are those of its bones' rest boxes
under the current pose, which always contain it.

Simplification keeps the vertices that do not clearly follow a single bone, as the rest pose does not show how those
places bend. Parts of the body that armour hides are left out. Faces keep the expression they had when they were loaded.
