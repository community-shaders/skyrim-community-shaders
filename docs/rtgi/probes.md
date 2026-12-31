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

**Requests.** Pixels mark the probes they read, called _visible_ below, and request the missing ones. In the last cell
of a grid they do this for both grids. A request changes the table entry of the point with an atomic operation, so only
the first one is listed. `MarkProbesCS` does this in every frame for one or two pixels of each block of 8x8, the nearer
and the farther ones, and for the surface of water in front of them. A turn takes at most 8192 requests, and the rest
are made again. `PlaceProbesCS` assigns free probes to the listed points at the start of the next [turn](#updates),
which may be the same frame, so a point has light two to four frames after its request. Thin objects may never be
picked, so `GatherPixelsCS` also marks one probe per pixel, another in each frame. Those requests are later in the frame
and may wait for five. Until then, pixels take the light of the probes that their cell has, or that around the camera if
those hold less than a quarter of its weight. The rays of probes request none, as their hits take light from the
[radiance cache](shading.md#radiance-cache). Only water that they pass reflects the light of probes, of those that
exist.

**Near the camera.** The 16x16x8 points of the finest grid around the camera always have a probe, so that light is ready
when the camera turns. `RequestNearCS` requests them in every frame.

**Release.** A probe that no pixel has used for 8 frames is released, as in Lumen. A turn of the camera therefore does
not fill the pool with the probes of all directions. Those that a grid has left behind are released at once.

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

`SettleProbesCS` does this for new probes in up to four steps, before they gather any light. Its rays only reach two
cells, as nothing further away matters. If a probe were first lit at its grid point and then moved, the light of a wrong
place, such as below a floor, would be on screen until its next update. While the camera turns, these spots would be the
strongest flicker. For all other probes `MoveProbesCS` checks the place with every update. A probe that has moved is
among the first to be traced again, without the history of its old place. Between two surfaces a probe can move forever.
After 15 moves in a row it therefore stays where it is. If that is inside geometry, it still moves in its regular
updates.

**Probes inside geometry** get no light. They keep their grid point, and only their first 32 rays are traced, to find a
way out. Probes without a surface nearby get light like all others. DDGI turns them off, but then a branch between two
of them gets the light of whatever probe is left, and the edge of that cell shows on the tree as a sharp line. In
Riverwood turning them off saved nothing either, as the budget decides how many probes are updated.

## Contents

| Data                              | Per probe | Format             | Total  | Use                                                     |
| --------------------------------- | --------- | ------------------ | ------ | ------------------------------------------------------- |
| Irradiance                        | 6x6       | `R10G10B10A2`      | 4 MB   | Diffuse light                                           |
| Distance                          | 14x14     | `R16G16`           | 16 MB  | Mean distance and mean squared distance, for visibility |
| Radiance, without the sky's light | 10x10     | `R11G11B10`        | 6 MB   | Input of the harmonics                                  |
| Visibility of the sky             | 10x10     | `R8`               | 2 MB   | Likewise                                                |
| [Harmonics](#harmonics)           | 272 bytes | Half floats        | 4 MB   | Reflections of rough surfaces                           |
| State                             | 28 bytes  | Buffers, see below | 0.4 MB | What the schedule and the lookups need to know          |

The state is in buffers with one element per probe, as it is looked up by the number of the probe and never filtered.
There are several, because different passes write different parts:

| Buffer        | Bytes | Contents                                                                                                                                                                                                       |
| ------------- | ----- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `ProbeInfo`   | 4     | Packed: share of back faces, rain shelter, whether it is inside geometry, grid, updates since the placement or the last move, moves in a row, whether it has light, had only few rays, or its light has jumped |
| `ProbeOffset` | 4     | Packed: offset from the grid point, 10 bits per axis                                                                                                                                                           |
| `ProbeCell`   | 8     | Packed: grid point, 16 bits per axis                                                                                                                                                                           |
| `ProbeUse`    | 4     | Frame in which the screen last used it                                                                                                                                                                         |
| `ProbeAge`    | 4     | Seconds since the last update                                                                                                                                                                                  |
| `FreeProbes`  | 4     | Number of a free probe                                                                                                                                                                                         |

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

An update traces all 256 rays of a probe and blends the result into its maps.

**Turns.** The probes of an update take three frames, which together are a turn:

| Frame    | Passes                                                                                        |
| -------- | --------------------------------------------------------------------------------------------- |
| Tracing  | `PlaceProbesCS`, `ScheduleProbesCS`, `PurgeCacheCS`, `SettleProbesCS`, `TraceProbesCS`        |
| Lighting | The moving scenery is placed and posed, then `LightCacheCS`, `UpdateCacheCS`, `ResolveRaysCS` |
| Storing  | `BlendIrradianceCS`, `BlendDistanceCS`, `BlendRadianceCS`, `FitRadianceCS`, `MoveProbesCS`    |

Most of the time of these passes is the wait for the slowest ray or cell, however many there are: 750, 3000 and 6000
updates per second differ by only about 0.1 ms per frame. So it is cheaper to do three times as much in every third
frame than a part in each. The rest of RTGI runs in every frame.

After a jump of all light, a change of the scene or a jump of the camera by more than two cells, what is on screen would
be wrong or missing. A single frame then does the work of a whole turn. After a jump of the camera two frames do: the
first releases the probes of the old place, and the second adds those of the new one.

The rays of a turn are stored until its end. There are at most 524288, in 12 MB.

**Directions.** The rays have the same directions in every update, and always hit the same leaves. In a still scene an
update then finds what the one before has found, and the light does not change. Neighbours share the directions, so that
they have similar errors. The price is that the gaps between the rays never close: a small light that lies in one is
missed, and the floor below can show dark patches. Against a long average over many directions, the light on screen is
typically off by 3.1 % in Dragonsreach and 3.8 % in the Bannered Mare. Rays that turn in every update bring this down to
1.1 % and 0.9 %, but then the light changes slowly and shows as moving blotches when the camera stands still.

The first 32 rays carry no light. They decide about relocation and activity. In an update with only 64 rays, all of them
carry light and tell whether the probe is active, but do not move it: `SettleProbesCS` has just placed it with the rays
of a whole update, whose directions differ.

**Order.** `ScheduleProbesCS` picks the probes of a turn in an order that follows that of Lumen:

1. New probes, all in the turn in which they are placed. If there are many, each only gets 64 rays, and all others wait.
   These rays give a first impression, which the next update replaces. Many are more than 2.6 times the budget of the
   turn and more than 128, so 390 at 60 frames per second.
2. Probes that have moved, that only had 64 rays so far, or whose light has jumped.
3. The others, by how long they have waited. Probes on screen with fewer than four updates count as if they had waited
   for about four seconds, so that their light settles soon after they have come into view. The wait counts in full in
   the finest grid, half in the second, a third in the third and a quarter in the last. It counts a quarter for probes that no pixel uses and
   that are further from the camera than two cells of the finest grid, and a quarter for those inside geometry.

**Budget.** _Probe Updates per Second_, 3000 by default, limits the second and the third group. The time since the last
turn decides how many of them are traced, so light changes at the same speed at any frame rate. New probes are always
traced. Their number is taken off the budget of the others, so while many appear, the third group waits. The second
keeps up to half of the budget, unless many are new. In a small scene probes are updated more often than once a second,
in a wide view distant ones wait for several seconds. While more probes wait in the second group than one turn may
trace, as after a jump of all light, the budget doubles.

The GPU cannot sort 16384 probes cheaply. The pass therefore counts them by their wait, in classes of an eighth of a
doubling, and the counts of one turn give the class from which on the probes of the next one are due. A random share of
that class fills the rest of the budget. When the camera turns, many probes suddenly count as seen. At most twice the
budget is traced then, and the rest stays due.

**Blending.** _Hysteresis_ is the share of the old value that is left after 1/60 s, 97 % by default, so the speed of
changes does not depend on the frame rate. An update keeps at least 75 %, like in Lumen. This limit applies to all
probes that wait for more than about 0.16 s. Without it, a probe that has waited for a second would replace most of its
light with the result of a single update, and its noise would be visible as flicker.

If the light itself changes, the limit must not hold it back. For the irradiance, the rays of an update are split into
four parts that each cover the whole sphere. Only if all four find a texel darker, or all four brighter, has its light
changed. The part that differs least counts. The limit shrinks from a change of about a quarter on and is gone at a
half. A texel that has lost three quarters of its light drops the old value almost at once, or light would linger in a
room whose lamp went out. If only some parts find it brighter, a few rays may have hit a fire, and it follows at a
quarter of the speed. Stock DDGI has similar rules, but with fixed limits. At dusk all light is below them. There some
probes dropped their light and others kept it for ten seconds and more, and at dawn some stayed dark.

**Time of day.** The light of the sky falls to about a hundredth within an hour at dusk. With a high timescale that
takes a second or less. All stored light, that of the radiance cache too, is therefore forgotten faster the faster the
clock of the game runs: 20 times the hours that pass in a second are added to the rate at which it fades. At the game's
usual timescale of 20 this is a ninth per second. From a timescale of about 45 on the budget grows, and from 225 on
twice as many probes are updated.

The map for the harmonics also keeps at least 75 % per update, as only a few rays reach the narrow lobe of a texel. A
texel changes the less, the fewer rays of the update reached it. If the light itself changes, they must not wait that
long. The same four parts of the rays decide about that, with the same limits: the summed light of the rays of a part is
compared with that of the map in their directions. It is the sum of the light itself, not of a root of it. The map is
smoother than the rays, so sums of anything else differ in a still scene too, which made reflections outdoors unsteady.

After all light in Dragonsreach is halved, half of the change is visible in diffuse light after about 5 s and 90 % after
9 s. This includes the delay of the radiance cache, whose bounced light follows over some seconds.

The distances keep their values five times as long, and at least 80 % per update, because few rays reach each of their
texels and geometry rarely changes.

A probe that was just placed, has moved, or is free of geometry again starts without a history: its next update replaces
the old values, which belong to another place or time. The three updates after that are averaged with equal weights. The
same applies to an update that drops the light after a jump of all light. New probes count in full at once, as they have
light from their first turn on. Until then the light around the camera, from the [far field](#far-field), stands in for
them. It is closer to their light than the game's ambient light, so that a quick turn of the camera shows no flash. As
far as it sees the sky, it needs the prefiltered map of the sky as well.

**Jumps.** Waiting, sleeping and forced weather change all light at once. All probes are then traced as soon as the
budget allows and drop the stored light, and the radiance cache starts empty. The same happens when the interior sun
setting changes. After a loading screen or a change of the worldspace, all probes and the cache are dropped at once.
They start again when the scene is complete, as earlier rays missed geometry. The map of the sky is renewed as a whole
for 12 frames then, as the game redraws its cube map over several. What starts over during a flash of lightning does so
once more after it, as it would keep the light of the flash. Cells that load while the player walks only reach the
probes with their regular updates.

### Why whole updates

An update could also trace a few rays of every probe each frame and keep a running sum over the last 256. A simulation
of random rooms at the same number of rays, 256 per second and probe, shows why it does not:

| Update                       | Mean error | Largest step of a texel |
| ---------------------------- | ---------- | ----------------------- |
| 8 rays, 32 times per second  | 3.8 %      | 8.0 %                   |
| The same with a long history | 2.2 %      | 0.8 %                   |
| 64 rays, 4 times per second  | 2.1 %      | 4.3 %                   |
| 256 rays, once per second    | 0.8 %      | 0.8 %                   |

256 rays spread evenly over the sphere miss less than the same number from many differently turned sets. Whole updates
also need no memory for old rays and sums.

## Far field

`FarFieldCS` renders the light of the probes around the camera, from their harmonics, into a cube map with 32x32 texels
per face and 6 mips. It stands in for probes without light yet, and gives raindrops, water in other views and materials
in menus and on the map what they reflect. _Image Based Lighting_ takes the light of the surroundings from it, and fog
gets it from there. It has no light of the sky, whose visibility is in its alpha. One face is renewed per frame, and all
of them after a jump.
