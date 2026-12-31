# Probes

The probes follow the published method for dynamic diffuse global illumination (DDGI). [comparison.md](comparison.md)
lists every aspect of it next to ours, with the reason for each difference.

Everything about the probes is decided on the GPU: which grid points have one, which are traced, and which are released.
The CPU only provides the constants of the frame.

## Placement

Probes lie on three nested grids around the camera. Each has 64x64x64 points, and each has twice the spacing of the one
before:

| Grid | Spacing | Reach from the camera |
| ---- | ------- | --------------------- |
| 0    | 1.56 m  | 47 m                  |
| 1    | 3.13 m  | 94 m                  |
| 2    | 6.25 m  | 187 m                 |

These are the spacings of Lumen. It has a fourth grid, which would find nothing to light here: the game loads 5x5 cells,
which end 117 to 175 m from the camera.

Most grid points are in mid-air or below the ground, so probes come from a pool of 16384 and are only placed where they
are needed. `ProbeTable` maps grid points to probes. It wraps around, so a moving camera does not move any data.

**Change between grids.** A surface is lit by the finest grid that reaches it, with the eight probes of one cell. Over
the last cell before a grid ends, its light fades into that of the next one, so there a lookup reads sixteen probes.
Lumen picks one of the two at random instead, and later passes average the result over several frames. Nothing does so
here, and the random choice would flicker. The last grid fades out over four cells.

**Requests.** Pixels mark the probes they read, called _visible_ below, and request the missing ones. In the last cell
of a grid they do this for both grids. A request changes the table entry of the point with an atomic operation, so only
the first one is listed. `SelectBlocksCS` does this in every frame, also for the surface of water in front of a pixel.
`PlaceProbesCS` assigns free probes to the listed points at the start of the next [turn](#updates), which may be the
same frame, so a point has light two to four frames after its request. The few pixels that `GatherMissedCS` finds are
later in the frame and may wait for five. Until then, pixels take the light of the probes that their cell has, or that
around the camera if those hold less than a quarter of its weight. The rays of probes request none, as their hits take
light from the [radiance cache](shading.md#radiance-cache). Only water that they pass reflects the light of probes, of
those that exist.

**Near the camera.** The 16x16x8 points of the finest grid around the camera always have a probe, so that light is ready
when the camera turns.

**Release.** A probe that no pixel has used for one to two seconds is released. Lumen releases after a few frames. Here,
that would replace probes all the time while the camera stands still, because the pixel of a block that marks its probes
changes, and a thin object may not be picked for a while. Probes that a grid has left behind are released at once.

**Relocation.** The first 32 rays of a probe (see [Updates](#updates)) decide where it belongs. There are three cases:

1. More than a quarter of them see back faces: the probe is inside geometry and moves out through the nearest one.
2. A surface is closer than the _Probe Surface Distance_: the probe moves straight away from it. It goes no further than
   the middle of the gap, and no further than half way to any surface that another ray finds beside the path, so it
   cannot pass a thin wall in a corner.
3. Otherwise it moves back towards its grid point as far as there is room.

No probe moves further than 45 % of the spacing, so it stays in its cell.

`SettleProbesCS` does this for new probes in up to four steps, before they gather any light. Its rays only reach two
cells, as nothing further away matters. If a probe were first lit at its grid point and then moved, the light of a wrong
place, such as below a floor, would be on screen until its next update. While the camera turns, these spots would be the
strongest flicker. For all other probes `MoveProbesCS` checks the place with every update. A probe that has moved is
among the first to be traced again, without the history of its old place. Between two surfaces a probe can move forever.
After 15 moves in a row it therefore only moves in its regular updates, so that it does not take the turns of others.

**Inactive probes** are inside geometry, or have no surface within one cell. The surface of water counts, as clear water
reflects their light far above the ground. They keep their grid point, and only their first 32 rays count, so they wake
up by themselves when a surface comes near. Places without a sky keep the probes in mid-air active: they light tall
characters, smoke and effects there, which would otherwise get the game's ambient light.

## Contents

| Data                              | Per probe   | Format             | Total | Use                                                          |
| --------------------------------- | ----------- | ------------------ | ----- | ------------------------------------------------------------ |
| Irradiance                        | 6x6         | `R10G10B10A2`      | 4 MB  | Diffuse light                                                |
| Distance                          | 14x14       | `R16G16`           | 16 MB | Mean distance and mean squared distance, for visibility      |
| Radiance, without the sky's light | 10x10       | `R11G11B10`        | 9 MB  | Input of the harmonics, first content of sharp maps          |
| Reach                             | 10x10       | `R8G8`             | 5 MB  | Visibility of the sky and distance of what is seen, likewise |
| [Harmonics](#harmonics)           | 592 bytes   | Half floats        | 9 MB  | Reflections, blurred                                         |
| [Sharp maps](#sharp-maps)         | Up to 64x64 | As radiance, reach | 32 MB | Reflections of smooth surfaces and water                     |
| State                             | 48 bytes    | Buffers, see below | 1 MB  | What the schedule and the lookups need to know               |

The state is in buffers with one element per probe, as it is looked up by the number of the probe and never filtered.
There are several, because different passes write different parts:

| Buffer           | Bytes | Contents                                                                                                                                                                                  |
| ---------------- | ----- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `ProbeInfo`      | 4     | Packed: share of back faces, rain shelter, inactive, grid, updates since the placement or the last move, moves in a row, whether it has light, had only few rays, or its light has jumped |
| `ProbeOffset`    | 4     | Packed: offset from the grid point, 10 bits per axis                                                                                                                                      |
| `ProbeCell`      | 8     | Packed: grid point, 16 bits per axis                                                                                                                                                      |
| `ProbeUse`       | 4     | Frame in which the screen last used it                                                                                                                                                    |
| `ProbeAge`       | 4     | Seconds since the last update                                                                                                                                                             |
| `FreeProbes`     | 4     | Number of a free probe                                                                                                                                                                    |
| `FineUse`        | 4     | Frame in which a reflection last read it                                                                                                                                                  |
| `ProbeHarmonics` | 16    | After the harmonics of all probes. Packed: place and size of the sharp map, and its updates. The other 12 bytes are unused                                                                |

Diffuse lookups only read the first two.

All maps are octahedral with a border of one texel. Irradiance is divided by 32 and stored as its fifth root, so 10 bits
are enough for caves and for sunlight. Light and reflections are rounded up or down at random, so that small steps are
not lost on average. The distances in the `R16G16` map have enough bits without it.

### Light for reflections

The rays of an update give two results. The diffuse light contains the _Diffuse Colour Boost_ and [leaked
skylight](shading.md#leaked-skylight). Reflections get the light that the surfaces would show on screen: without those
two, and mostly with the directional light of an interior only if surfaces on screen have it, see
[Shadows](shading.md#shadows). A reflection then matches what is beside it.

The light of the sky is left out as well, and only its visibility is stored. The colour of the sky comes from a filtered
cube map, which is sharper than any probe and follows the weather within a few frames, while walls still block it.

### Harmonics

A rough surface reflects a wide lobe of its surroundings. The light of that lobe is a smooth function of the direction
of the reflection, the normal and the roughness, so a few coefficients are enough for it. Each probe has 57 for each of
the four channels, light and visibility of the sky, as in "Spherical Harmonic Exponentials for Efficient Glossy
Reflections" (Silvennoinen et al. 2025): six bands of spherical harmonics along the reflection, and two along the middle
between it and the normal, which describe how the lobe leans and stretches. The light is the exponential of their sum
less an offset. 57 more, without the exponential, hold the distance of what the lobe sees.

One set of coefficients covers all roughnesses. The bands fade with the roughness by polynomials that are fitted to GGX
lobes, instead of those of a Gaussian as in the paper.

`BlendRadianceCS` filters the rays into the map of 10x10 texels with a history. `FitRadianceCS` then computes the light
of 512 fixed lobes from that map, with roughnesses from 0.35 to 1, and solves for the coefficients that fit their
logarithms best. The CPU has prepared both steps as matrices, so this is two multiplications per probe. The fit is to
the logarithm of the light plus twice its mean. Without that offset a small bright light would spread over everything.

57 coefficients cannot show anything sharper than a roughness of about 0.35 to 0.4. Surfaces smoother than 0.35 look as
rough as that. 577 coefficients cost more than texels for a similar picture, so what is sharper has maps.

The harmonics give all reflections above a roughness of 0.6, a share of those from 0.5, all in other views and in
distant water, the small cube map for fog, and whatever has no sharp map.

### Sharp maps

`Fine.hlsli` has their layout. A sharp map stores the light of each direction as it is, without the lobe of a material.
[Reflections on screen](screen.md#reflections-on-screen) blur it by the roughness afterwards.

Few probes need one: only those that the reflections of water and surfaces up to a roughness of 0.6 read. All maps share
one texture with 2048x2048 texels, so their memory is fixed. The texture has 784 cells. Each has room for one map of
64x64 texels with its border, for four of 32x32 or for sixteen of 16x16:

| Grid | Cells | Map   | Maps at most |
| ---- | ----- | ----- | ------------ |
| 0    | 512   | 64x64 | 512          |
| 1    | 160   | 32x32 | 640          |
| 2    | 112   | 16x16 | 1792         |

**Who gets one.** A ray that reads a probe marks it. `AssignFineCS` gives a marked probe a free cell or part of one, by
trying 24 random places. If all are taken, the probe uses the harmonics and tries again in the next turn. The map stays
while the probe is read, and for one to two seconds after that. Beyond that it stays only while there is plenty of room,
as the camera may turn back.

**Too many.** If more probes of a grid want a map than about 85 % of its cells can hold, the most distant ones get maps
of half the size, at the end of the part of their grid. The limit moves by one of 32 classes of distance per turn, and
only if it has to, as a map that changes its size starts again. The coarsest grid has the smallest maps already.

**Mips.** The texture has three mips. The first is the map itself. `FilterFineCS` filters the second and third for a
roughness of 0.3 and 0.5 with a GGX lobe. They are for the detail of normal maps, which is read once per pixel and
cannot be blurred afterwards. Smaller maps are blurred by their texels already: those of 32x32 stand for a roughness of
0.3 and only have the mip for 0.5, and those of 16x16 have none.

## Updates

An update traces all 256 rays of a probe and blends the result into its maps.

**Turns.** The probes of an update take three frames, which together are a turn:

| Frame    | Passes                                                                                                                                                                 |
| -------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Tracing  | `PlaceProbesCS`, `ScheduleProbesCS`, `PurgeCacheCS`, `AssignFineCS`, `SettleProbesCS`, `TraceProbesCS`                                                                 |
| Lighting | The moving scenery is placed and posed, then `LightCacheCS`, `UpdateCacheCS`, `ResolveRaysCS`                                                                          |
| Storing  | `BlendIrradianceCS`, `BlendDistanceCS`, `BlendRadianceCS`, `FitRadianceCS`, `BlendFineCS`, `FilterFineCS`, `MoveProbesCS`, and one face of the [far field](#far-field) |

Most of the time of these passes is the wait for the slowest ray or cell, however many there are: 750, 3000 and 6000
updates per second differ by only about 0.1 ms per frame. So it is cheaper to do three times as much in every third
frame than a part in each. The rest of RTGI runs in every frame.

After a jump of all light, a change of the scene or a jump of the camera by more than two cells, what is on screen would
be wrong or missing. A single frame then does the work of a whole turn. After a jump of the camera two frames do: the
first releases the probes of the old place, and the second adds those of the new one.

The rays of a turn are stored until its end. There are at most 524288, in 12 MB.

**Directions.** The rays have the same directions in every update, and always hit the same leaves. In a still scene an
update then finds what the one before has found, and the light does not flicker. Neighbours share the directions, so
that they have similar errors. The price is that the gaps between the rays never close: a small light that lies in one
is missed.

The first 32 rays carry no light. They decide about relocation and activity. In an update with only 64 rays, all of them
do both jobs.

**Order.** `ScheduleProbesCS` picks the probes of a turn in an order that follows that of Lumen:

1. New probes, all in the turn in which they are placed. If there are many, each only gets 64 rays, and all others wait.
   These rays give a first impression, which the next update replaces. Many are more than 2.6 times the budget of the
   turn and more than 128, so 390 at 60 frames per second.
2. Probes that have moved, that only had 64 rays so far, or whose light has jumped.
3. The others, by how long they have waited. Probes on screen with fewer than four updates count as if they had waited
   for about four seconds, so that their light settles soon after they have come into view. The wait counts in full in
   the finest grid, half in the second and a third in the coarsest. It counts a quarter for probes that no pixel uses and
   that are further from the camera than two cells of the finest grid, and a quarter for inactive ones.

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
light with the result of a single update, and its noise would be visible as flicker. Two exceptions follow stock DDGI
and only apply to the irradiance. A texel that has become much darker drops its old value, without the limit, or light
would linger in a room whose lamp went out. One that has become much brighter follows at a quarter of the speed, as a
few rays that happen to hit a fire would make it flicker otherwise. This only slows probes that wait for less than 0.64
s, as the others keep 75 % in any case.

The map for the harmonics also keeps at least 75 % per update, as only a few rays reach the narrow lobe of a texel. A
texel changes the less, the fewer rays of the update reached it. If the light itself changes, they must not wait that
long. Each ray is therefore compared with the stored light in its direction. If the brightness of all rays together
differs, the 75 % shrink, and beyond a limit only the 97 % per 1/60 s apply. The square roots are compared, from 2 % to
8 %. With lower limits, still interiors are less steady.

After all light in Dragonsreach is halved, half of the change is visible in diffuse light after about 5 s and 90 % after
9 s. This includes the delay of the radiance cache, whose bounced light follows over some seconds.

The distances keep their values five times as long, and at least 80 % per update, because few rays reach each of their
texels and geometry rarely changes.

A probe that was just placed, has moved, or wakes up starts without a history: its next update replaces the old values,
which belong to another place or time. The three updates after that are averaged with equal weights. The same applies to
an update that drops the light after a jump of all light. New probes count in full at once, as they have light from
their first turn on. Until then the light around the camera, from the [far field](#far-field), stands in for them. It is
closer to their light than the game's ambient light, so that a quick turn of the camera shows no flash.

**Jumps.** Waiting, sleeping and forced weather change all light at once. All probes are then traced as soon as the
budget allows and drop the stored light, and the radiance cache starts empty. The same happens when the interior sun
setting changes. After a loading screen or a change of the worldspace, all probes and the cache are dropped at once.
They start again when the scene is complete, as earlier rays missed geometry. Cells that load while the player walks
only reach the probes with their regular updates.

### Updates of the sharp maps

A texel of a sharp map covers about three degrees, much less than the gaps between 256 rays. With fixed directions most
texels would never be hit. Each update therefore turns all rays by one of 64 rotations, spread evenly, and the map is
their mean. The rays are separate from those of the regular updates, for the same reason that those must not turn.

**Order.** The maps have a budget of their own, as large as that of the probes. All maps that were read within the last
8 frames share it evenly, up to 10 updates per second each, so that a few maps do not take all of it. A map with fewer
than 12 updates does not wait. While many probes are new, all maps wait.

**Blending.** A new map starts with the light of the 10x10 map, counted as three updates, and replaces the harmonics
over its first eight. Each texel is the mean of about its last 64 updates, weighted by how close to it their rays were.
If all rays of an update together differ from the map by more than 10 to 30 %, and by more than 4 to 8 standard
deviations, the light has changed. The history then counts as three updates again, and the next ones come as soon as for
a new map.

Most texels have no ray nearby in one update, and would keep the image of the old light until one comes. After a change
the old values are therefore first scaled by how much brighter or darker the rays around their direction have become. 16
directions, spread evenly, tell that apart, each with the rays in a wide lobe around it.

After the lamps in Dragonsreach are switched, its polished floor has made half of the change after about 1 s, and 70 to
80 % after 3 s, with the eye adaptation of the game. The rest is light that bounces more than once and comes with the
radiance cache.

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
per face and 6 mips. Fog and raindrops read it, and it stands in for probes without light yet. It has no light of the
sky, whose visibility is in its alpha. One face is renewed per turn, and all of them after a jump.
