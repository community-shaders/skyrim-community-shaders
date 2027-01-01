# Probes

The probes follow the published method for dynamic diffuse global illumination (DDGI). [comparison.md](comparison.md)
lists every aspect of it next to ours, with the reason for each difference.

Everything about the probes is decided on the GPU: which grid points have one, which are traced, and which are released.
The CPU only provides the constants of the frame.

## Placement

Probes lie on four nested grids around the camera. Each has 64x64x64 points, and each has twice the spacing of the one
before:

| Grid | Spacing | Reach from the camera |
| ---- | ------- | --------------------- |
| 0    | 1 m     | 30 m                  |
| 1    | 2 m     | 60 m                  |
| 2    | 4 m     | 120 m                 |
| 3    | 8 m     | 240 m                 |

The game loads 5x5 cells, which end 117 to 175 m from the camera, so the last grid covers all that can be traced.

Most grid points are in mid-air or below the ground, so probes come from a pool of 16384 and are only placed where they
are needed. `ProbeTable` maps grid points to probes. It wraps around, so a moving camera does not move any data.

**Change between grids.** A surface is lit by the finest grid that reaches it, with the eight probes of one cell. Over
the last cell before a grid ends, its light fades into that of the next one, so there a lookup reads sixteen probes.
Lumen picks one of the two at random instead, and later passes average the result over several frames. Nothing does so
here, and the random choice would flicker. The last grid fades out over four cells.

**Requests.** In every frame, `MarkProbesCS` goes through all pixels. Each marks the eight probes of its cell as used,
called _visible_ below, and requests the missing ones. In the last cell of a grid it does this for both grids, and it
also does it for the surface of water in front of the pixel. Most pixels of a block of 8x8 share their cell, which then
is only looked up once. A request changes the table entry of the point with an atomic operation, so only the first one
is listed. `PlaceProbesCS` assigns free probes to the listed points, and they are traced before the pixels read them. So
a surface has its own light in the first frame in which it is on screen. One frame takes at most 8192 requests, and the
rest are made again in the next one.

If a cell has no probes yet, or the pool is empty, a pixel takes the light around the camera for the missing ones, as
far as the others hold less than a quarter of its weight. The rays of probes request none, as their hits take light from
the [radiance cache](shading.md#radiance-cache). Only water that they pass reflects the light of probes, of those that
exist.

**Near the camera.** The 16x16x8 points of the finest grid around the camera always have a probe, so that light is ready
when the camera turns. `RequestNearCS` requests them in every frame.

**Release.** A probe that no pixel has used for more than two frames is released, as in Lumen at Medium, and so is one
that its grid has left behind. A turn of the camera therefore does not fill the pool with the probes of all directions.
`ReleaseProbesCS` runs before the requests, so its probes are free in the same frame. The price is that leaves in the
wind constantly need other probes: in Riverwood, about 120 of 11,000 are new in every frame while the camera stands
still. They take more than half of the budget, so that the others are updated half as often as if probes stayed for 8
frames. The light on screen showed no difference between 2, 8 and 30 frames, neither at rest nor after the camera had
looked up or down.

**Relocation.** The first 32 rays of a probe (see [Updates](#updates)) decide where it belongs. There are three cases:

1. More than a quarter of them see back faces: the probe is inside geometry and moves out through the nearest one.
2. A surface is closer than the _Probe Surface Distance_: the probe moves straight away from it. It goes no further than
   the middle of the gap, and no further than half way to any surface that another ray finds beside the path, so it
   cannot pass a thin wall in a corner.
3. Otherwise it moves back towards its grid point as far as there is room.

No probe moves further than 45 % of the spacing, so it stays in its cell.

Only what is still decides about the place. These rays pass through banners, doors and everything else in the [moving
tree](scene.md). Otherwise a banner that swings beside a probe pushes it away and lets it return, and its light changes
every time. The other rays do meet what moves, except from inside: a probe that a door or a banner passes through keeps
the light it would have without it.

`SettleProbesCS` takes the first step for new probes before they gather any light. Its rays only reach two cells, as
nothing further away matters. If a probe were first lit at its grid point and then moved, the light of a wrong place,
such as below a floor, would be on screen until its next update. While the camera turns, these spots would be the
strongest flicker. Without this pass, the worst patches in Riverwood are off by 10.5 % at rest instead of 7.1 %. Up to
four steps, one after the other, took twice the time and gave the same picture. For all other probes `MoveProbesCS`
checks the place with every update of more than 64 rays. Beyond 40 m, where an update has 64, they keep the place that
`SettleProbesCS` has found. A probe that has moved is among the first to be traced again, without the history of its old
place. Between two surfaces a probe can move forever. After 15 moves in a row it therefore stays where it is. If that is
inside geometry, it still moves in its regular updates.

**Probes inside geometry** get no light. They keep their grid point, and only their first 32 rays are traced, to find a
way out, or all 64 beyond 40 m. Probes without a surface nearby get light like all others. DDGI turns them off, but then
a branch between two of them gets the light of whatever probe is left, and the edge of that cell shows on the tree as a
sharp line. In Riverwood turning them off saved nothing either, as the budget decides how many probes are updated.

## Contents

| Data                              | Per probe | Format                             | Total  | Use                                                                     |
| --------------------------------- | --------- | ---------------------------------- | ------ | ----------------------------------------------------------------------- |
| Irradiance                        | 6x6       | `R10G10B10A2`                      | 4 MB   | Diffuse light                                                           |
| Distance                          | 14x14     | `R16G16`                           | 16 MB  | Mean distance and mean squared distance, for visibility                 |
| Radiance, without the sky's light | 10x10     | `R11G11B10`                        | 6 MB   | Input of the harmonics                                                  |
| Visibility of the sky             | 10x10     | `R8`                               | 2 MB   | Likewise                                                                |
| [Harmonics](#harmonics)           | 272 bytes | Half floats                        | 4 MB   | Reflections of rough surfaces                                           |
| State                             | 28 bytes  | Buffers, see below                 | 0.4 MB | What the schedule and the lookups need to know                          |
| `KeptRays`                        | 224 rays  | `R9G9B9` light, 5 bits of distance | 14 MB  | Last rays of every probe, for the [filter between neighbours](#updates) |

The state is in buffers with one element per probe, as it is looked up by the number of the probe and never filtered.
There are several, because different passes write different parts:

| Buffer        | Bytes | Contents                                                                                                                                                                                                                                            |
| ------------- | ----- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `ProbeInfo`   | 4     | Packed: share of back faces, rain shelter, whether it is inside geometry, grid, updates since the placement or the last move, moves in a row, whether it has light, is updated in this frame, how many rays it had, or whether its light has jumped |
| `ProbeOffset` | 4     | Packed: offset from the grid point, 10 bits per axis                                                                                                                                                                                                |
| `ProbeCell`   | 8     | Packed: grid point, 16 bits per axis                                                                                                                                                                                                                |
| `ProbeUse`    | 4     | Frame in which the screen last used it                                                                                                                                                                                                              |
| `ProbeAge`    | 4     | Seconds since the last update                                                                                                                                                                                                                       |
| `FreeProbes`  | 4     | Number of a free probe                                                                                                                                                                                                                              |

Diffuse lookups only read the first two. `ProbeTable`, which finds the probe of a grid point, takes another 4 MB: 4
bytes for each point of the four grids.

All maps are octahedral. Those for diffuse light have a border of one texel, for the filtering of the lookup. The maps
of the radiance and the sky are only read texel by texel and need none. Irradiance is divided by 32 and stored as its
fifth root, so 10 bits are enough for caves and for sunlight. Light and reflections are rounded up or down at random, so
that small steps are not lost on average. The distances in the `R16G16` map have enough bits without it.

### Light for reflections

The rays of an update give two results. The diffuse light contains the _Diffuse Colour Boost_ and [leaked
skylight](shading.md#leaked-skylight). Reflections get the light that the surfaces would show on screen: without those
two, and mostly with the directional light of an interior only if surfaces on screen have it, see
[Shadows](shading.md#shadows). A reflection then matches what is beside it.

The light of the sky is left out as well, and only its visibility is stored. The colour of the sky comes from a filtered
cube map, which is sharper than any probe and follows the weather within a few frames, while walls still block it.

### Harmonics

A rough surface reflects a wide lobe of its surroundings. The light of that lobe is a smooth function of the direction
of the reflection _r_, the normal _n_ and the roughness, so a few coefficients are enough for it. They follow "Spherical
Harmonic Exponentials for Efficient Glossy Reflections" (Silvennoinen et al. 2025):

- The light is a product of two exponentials of spherical harmonics. The first has the direction _r_, the second the
  middle between _r_ and _n_, which describes how the lobe leans and stretches at flat angles.
- The first has the bands up to the fourth, the second those up to the second. They share the constant term, so there are
  33 coefficients per channel.
- One set covers all roughnesses. A band _l_ is multiplied by exp(-_l_(_l_ + 1) α / 2), the bands of a von Mises-Fisher
  distribution with a concentration of 1 / α. α is the square of the roughness.
- The coefficients are those that fit the logarithm of the light best, over α from 0.25 to 1. This is a roughness from
  0.5, below which rays take over.

`BlendRadianceCS` filters the rays into the map of 10x10 texels with a history. `FitRadianceCS` then computes the light
of 512 fixed lobes from that map, with α spread evenly, and solves for the coefficients. The CPU has prepared both steps
as matrices, so this is two multiplications per probe.

Two things differ from the paper. The lobes are the same for all probes and not drawn at random, which allows the
prepared matrices. And there is a fourth channel for the visibility of the sky, fitted in the same way.

The harmonics give all reflections above a roughness of 0.6, a share of those from 0.5 and all in distant water. The
[far field](#far-field) is rendered from them too.

## Updates

An update traces all rays of a probe and blends the result into its maps. Their number falls linearly with the distance
from the camera, in steps of 64, as that many are traced together: 256 up to 13 m, 192 up to 27 m, 128 up to 40 m, and
64 beyond. Lumen has 256 up to 40 m and 64 beyond. The line costs the worst patches in Dragonsreach at rest a little:
they are off by 10.7 % instead of 9.3 %. It pays off when the camera turns. More new probes get all their rays then, so
right after a turn in Riverwood the light is off by 2.0 % instead of 2.5 %, and in Whiterun the frame with the most new
probes traces a quarter fewer rays.

All steps of an update happen in the frame in which it starts:

| Step               | Passes                                                                                                     |
| ------------------ | ---------------------------------------------------------------------------------------------------------- |
| Finding the probes | `ReleaseProbesCS`, `MarkProbesCS`, `RequestNearCS`, `PlaceProbesCS`                                        |
| Tracing            | `PurgeCacheCS`, `ScheduleProbesCS`, `SettleProbesCS`, `TraceProbesCS`                                      |
| Lighting the hits  | `LightCacheCS`, `UpdateCacheCS`, `ResolveRaysCS`                                                           |
| Storing            | `BlendDistanceCS`, `FilterRaysCS`, `BlendIrradianceCS`, `BlendRadianceCS`, `FitRadianceCS`, `MoveProbesCS` |

Most of the time of these passes is the wait for the slowest ray or cell, however many there are: 25 and 200 updates per
frame differ by only 0.1 to 0.16 ms. Three times as many in every third frame would therefore be cheaper. But then new
probes would have no light in their first frame, or the time would change from frame to frame.

**Directions.** The rays have the same directions in every update, and always hit the same leaves. In a still scene an
update then finds what the one before has found, and the light does not change. Rays that turn in every update would
bring a lower error, but then the light changes slowly and shows as moving blotches when the camera stands still. A
cycle of four fixed sets has the same fault: the light flickers three times as much as with one.

Each number of rays has a set of directions of its own, spread evenly over the sphere.

The first 32 rays carry no light. They decide where the probe belongs, and whether it is inside geometry. In an update
with only 64 rays, all of them carry light and tell whether the probe is inside geometry, but do not move it:
`SettleProbesCS` has just placed it with the rays of a whole update, whose directions differ.

**Filter between neighbours.** The gaps between fixed rays never close. A small light that lies in one is missed by one
probe and counts too much for the next, so the floor below can show dark patches. `FilterRaysCS` therefore averages the
light of each ray with that of the same ray of the six probes around it, as Lumen does. A neighbour counts as far as

- its ray has hit what the probe would see in almost the same direction, falling to nothing at 0.2 radians. What it sees further away than the probe is taken as being as near.
- nothing is between the two rays, by the distances that both probes have stored, 1.25 cells ahead.
- its rays have the same directions, so it has as many. It is in the same grid, not inside geometry, and has not moved since.

`KeptRays` holds the light and the distance of the last rays of every probe for this, before the filter, so that nothing
spreads further than one cell. The harmonics for reflections are made from the unfiltered rays. Against a long average
over many directions, the diffuse light on screen is off by:

| Rays         | Dragonsreach, typical | Dragonsreach, worst patches | Riverwood, typical | Riverwood, worst patches |
| ------------ | --------------------- | --------------------------- | ------------------ | ------------------------ |
| Not filtered | 3.0 %                 | 11.2 %                      | 2.5 %              | 9.9 %                    |
| Filtered     | 2.1 %                 | 6.8 %                       | 1.8 %              | 6.8 %                    |

Without the filter, dark patches are visible on the floor of Dragonsreach.

**Order.** `ScheduleProbesCS` picks the probes of a frame in this order:

1. New probes, all of them in the frame in which they are placed. They count towards the budget. Those beyond it only get 64 rays, which give a first impression that the next update replaces.
2. Probes that have moved, that only had 64 rays so far where they should have more, or whose light has jumped.
3. The others, by how long they have waited. Probes on screen with fewer than four updates count as if they had waited for about four seconds, so that their light settles soon after they have come into view. The wait counts in full in the finest grid, half in the second, a third in the third and a quarter in the last. It counts a quarter for probes that no pixel uses and that are further from the camera than two cells of the finest grid, and a quarter for those inside geometry.

**Budget.** _Probe Updates per Frame_, 100 by default as in Lumen, is the number of updates with 256 rays that the
second and the third group may have together with the first. Those with fewer rays count for less in proportion. If
there are more new probes than that, the others wait. In Dragonsreach every visible probe is updated about twice per
second, in a wide view distant ones wait for several seconds.

The GPU cannot sort 16384 probes cheaply. The pass therefore counts them by their wait, in classes of an eighth of a
doubling, and the counts of one frame give the class from which on the probes of the next one are due. A random share of
that class fills the rest of the budget. When the camera turns, many probes suddenly count as seen. No more than the
budget is traced then, and the rest stays due.

**Blending.** An update keeps 75 % of the old light, like in Lumen. Otherwise the noise of a single update would be
visible as flicker.

If the light itself changes, this must not hold it back. For the irradiance, the rays of an update are split into four
parts that each cover the whole sphere. Only if all four find a texel darker, or all four brighter, has its light
changed. The part that differs least counts. The share that is kept shrinks from a change of about a quarter on and is
gone at a half. Stock DDGI has similar rules, but with fixed limits. At dusk all light is below them. There some probes
dropped their light and others kept it for ten seconds and more, and at dawn some stayed dark.

**Time of day.** The light of the sky falls to about a hundredth within an hour at dusk. With a high timescale that
takes a second or less. All stored light, that of the radiance cache too, is therefore forgotten faster the faster the
clock of the game runs: 20 times the hours that pass in a second are added to the rate at which it fades. At the game's
usual timescale of 20 this is a ninth per second. From a timescale of about 45 on the budget grows, and from 225 on
twice as many probes are updated.

The map for the harmonics also keeps 75 % per update, as only a few rays reach the narrow lobe of a texel. A texel
changes the less, the fewer rays of the update reached it. If the light itself changes, they must not wait that long.
The same four parts of the rays decide about that, with the same limits: the summed light of the rays of a part is
compared with that of the map in their directions. It is the sum of the light itself, not of a root of it. The map is
smoother than the rays, so sums of anything else differ in a still scene too, which made reflections outdoors unsteady.

The distances keep 80 % per update, because few rays reach each of their texels and geometry rarely changes.

A probe that was just placed, has moved, or is free of geometry again starts without a history: its next update replaces
the old values, which belong to another place or time. The three updates after that are averaged with equal weights. The
same applies to an update that drops the light after a jump of all light.

**Jumps.** Waiting, sleeping and forced weather change all light at once. All probes are then traced in the same frame,
in up to eight rounds of 8192 groups of 64 rays, and drop the stored light. The radiance cache starts empty. This one
frame takes about 6 ms in Dragonsreach and 14 ms in Riverwood. The same happens when the interior sun setting changes.
After a loading screen or a change of the worldspace, all probes and the cache are dropped at once. They start again
when the scene is complete, as earlier rays missed geometry. The map of the sky is renewed as a whole for 12 frames
then, as the game redraws its cube map over several. During a flash of lightning, ray hits and the sky keep the light
from before it. Cells that load while the player walks only reach the probes with their regular updates.

### Why whole updates

An update could also trace a few rays of every probe each frame and keep a running sum of them. A simulation of random
rooms with 256 rays per second and probe shows why it does not:

| Update                       | Mean error | Largest step of a texel |
| ---------------------------- | ---------- | ----------------------- |
| 8 rays, 32 times per second  | 3.8 %      | 8.0 %                   |
| The same with a long history | 2.2 %      | 0.8 %                   |
| 64 rays, 4 times per second  | 2.1 %      | 4.3 %                   |
| 256 rays, once per second    | 0.8 %      | 0.8 %                   |

256 rays spread evenly over the sphere miss less than the same number from many differently turned sets. Whole updates
also need no memory for sums.

## Far field

`FarFieldCS` renders the light of the probes around the camera, from their harmonics, into a cube map with 32x32 texels
per face and 6 mips. It stands in for probes without light yet, and gives raindrops, water in other views and materials
in menus and on the map what they reflect. _Image Based Lighting_ takes the light of the surroundings from it, and fog
gets it from there. It has no light of the sky, whose visibility is in its alpha. One face is renewed per frame, and all
of them after a jump.
