# Probes

The probes follow the published method for dynamic diffuse global illumination (DDGI). [comparison.md](comparison.md) lists
every aspect of it next to ours, with the reason for each difference.

Everything about the probes is decided on the GPU: which grid points have one, which are traced, and which are released. The
CPU only provides the constants of the frame.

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
the first one is listed. `SelectBlocksCS` does this before the probes are traced, also for the surface of water in front
of a pixel. `PlaceProbesCS` then assigns free probes to the listed points, and they are traced in the same frame, see
[Updates](#updates). Only the pixels that `GatherMissedCS` finds later wait for the next frame. Until then they take the
light of the probes that their cell has, or ambient light if those hold less than a quarter of its weight. The rays of probes request none, as their hits take light from the [radiance
cache](shading.md#radiance-cache). Only water that they pass reflects the light of probes, of those that exist.

**Near the camera.** The 16x16x8 points of the finest grid around the camera always have a probe, so that light is ready
when the camera turns.

**Release.** A probe that no pixel has used for one to two seconds is released. Lumen releases after a few frames. With two,
about 275 probes per frame would be replaced in Riverwood while the camera stands still, because the pixel of a block
that marks its probes changes, and a thin object may not be picked for a while. Probes that a grid has left behind are
released at once.

**Relocation.** The 32 _fixed_ rays of a probe (see [Updates](#updates)) decide where it belongs. There are three cases:

1. More than a quarter of them see back faces: the probe is inside geometry and moves out through the nearest one.
2. A surface is closer than the _Probe Surface Distance_: the probe moves straight away from it. It goes no further than
   the middle of the gap, and no further than half way to any surface that another ray finds beside the path, so it
   cannot pass a thin wall in a corner.
3. Otherwise it moves back towards its grid point as far as there is room.

No probe moves further than 45 % of the spacing, so it stays in its cell.

`SettleProbesCS` does this for new probes in up to four steps, before they gather any light. Its rays only reach two
cells, as nothing further away matters. If a probe were first lit at its grid point and then moved, the light of a wrong
place, such as below a floor, would be on screen until its next update. While the camera turns, these spots would be the
strongest flicker. For all other probes `MoveProbesCS` checks the place with every update. A probe that has moved is among the first to
be traced again, without the history of its old place. Between two surfaces a probe can move forever. After 15 moves in
a row it therefore only moves in its regular updates, so that it does not take the turns of others.

**Inactive probes** are inside geometry, or have no surface within one cell. The surface of water counts, as clear water
reflects their light far above the ground. They keep their grid point and trace only their
fixed rays, so they wake up by themselves when a surface comes near. Places without a sky keep the probes in mid-air active:
they light tall characters, smoke and effects there, which would otherwise get the game's ambient light.

## Contents

| Data       | Size per probe    | Format             | Use                                                                  |
| ---------- | ----------------- | ------------------ | -------------------------------------------------------------------- |
| Irradiance | 6x6               | `R10G10B10A2`      | Diffuse light, and reflections of rough surfaces                     |
| Gradient   | 6x6               | `R10G10B10A2`      | How the diffuse light changes with the position                      |
| Distance   | 14x14             | `R16G16`           | Mean distance and mean squared distance, for visibility              |
| Radiance   | 30x30, 14x14, 6x6 | `R11G11B10`        | Reflections, without the sky's light                                 |
| Reach      | 30x30, 14x14, 6x6 | `R8G8`             | Visibility of the sky, and distance of what is seen, for reflections |
| State      | 28 bytes          | Buffers, see below | What the schedule and the lookups need to know about the probe       |

The state is in buffers with one element per probe, as it is looked up by the number of the probe and never filtered. There
are several, because different passes write different parts:

| Buffer        | Bytes | Contents                                                                                                                                                                                  |
| ------------- | ----- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `ProbeInfo`   | 4     | Packed: share of back faces, rain shelter, inactive, grid, updates since the placement or the last move, moves in a row, whether it has light, had only few rays, or its light has jumped |
| `ProbeOffset` | 4     | Packed: offset from the grid point, 10 bits per axis                                                                                                                                      |
| `ProbeCell`   | 8     | Packed: grid point, 16 bits per axis                                                                                                                                                      |
| `ProbeUse`    | 4     | Frame in which the screen last used it                                                                                                                                                    |
| `ProbeAge`    | 4     | Seconds since the last update                                                                                                                                                             |
| `FreeProbes`  | 4     | Number of a free probe                                                                                                                                                                    |

Pixels only read the first two.

All maps are octahedral with a border of one texel. Irradiance is divided by 32 and stored as its fifth root, so 10 bits are
enough for caves and for sunlight. Light, gradients and reflections are rounded up or down at random, so that small steps
are not lost on average. The distances have enough bits without it.

Radiance and reach have three levels, stored as mips, which are filtered by lobes with cosine powers of 918, 50 and 9. The
last two are about as wide as their texels. The first is half as wide, as it shows mirrors. The irradiance map, with a power
of 1, serves as the fourth. Surfaces blend the two levels closest to their roughness, see
[Reflections](screen.md#reflections).

Only the first level is filtered from the rays and has a history. Each texel of the others takes 16 samples of the level
before in the same pass. That level is filtered already, so few samples are enough, as in "Fast Filtering of Reflection
Probes" (Manson and Sloan 2016). Compared with the exact lobe of the material, in random surroundings:

| Error of the reflection at a roughness of | 0.35   | 0.45   | 0.6   |
| ----------------------------------------- | ------ | ------ | ----- |
| Only the first level and the irradiance   | 14.7 % | 13.9 % | 9.6 % |
| Levels halved without a lobe              | 8.6 %  | 7.5 %  | 6.1 % |
| 8 samples                                 | 7.1 %  | 5.4 %  | 5.3 % |
| **16 samples**                            | 6.3 %  | 4.6 %  | 4.7 % |
| Levels filtered exactly                   | 5.6 %  | 4.2 %  | 4.4 % |

## Updates

An update traces all 256 rays of a probe and blends the result into its maps. The rays of a frame only have to be stored
until its end.

The first 32 rays are fixed: they always have the same directions and carry no light. They decide about relocation and
activity, as a probe would not settle if the directions changed. For the same reason they always hit the same leaves.
In an update with only 64 rays, all of them are fixed and do both jobs. The other 224 are turned by a random rotation
that changes every frame, which averages out the gaps between them. The probes of a frame share it, so that neighbours
have similar errors.

**Order.** `ScheduleProbesCS` picks the probes of a frame in an order that follows that of Lumen:

1. New probes, all in the frame in which they are placed. If there are more than 128, each only gets 64 rays, and all
   others wait. These rays give a first impression, which the next update replaces.
2. Probes that have moved, that only had 64 rays so far, or whose light has jumped.
3. The others, by how long they have waited. Probes on screen with fewer than four updates count as if they had waited
   for about four seconds, so that their light settles soon after they have come into view. The wait counts in full in
   the finest grid, half in the second and a third in the coarsest. It counts a quarter for probes that no pixel uses,
   and a quarter for inactive ones.

**Budget.** _Probe Updates per Second_, 3000 by default, limits the second and the third group. The time that a frame
took decides how many of them it traces, so light changes at the same speed at any frame rate. New probes are always
traced. Their number is taken off the budget of the others, so while many appear, the third group waits. The second
keeps up to half of the budget, unless more than 128 are new. In a small scene probes are updated more often than once a
second, in a wide view distant ones wait for several seconds. While more probes wait in the second group than one frame
may trace, as after a jump of all light, the budget doubles.

The GPU cannot sort 16384 probes cheaply. The pass therefore counts them by their wait, in classes of an eighth of a
doubling, and the counts of one frame give the class from which on the probes of the next one are due. A random share of
that class fills the rest of the budget. When the camera turns, many probes suddenly count as seen. At most twice the
budget is traced then, and the rest stays due. A quick half turn in Riverwood costs 3 to 4 ms more per frame for about a
second, new probes included.

**Blending.** _Hysteresis_ is the share of the old value that is left after 1/60 s, 97 % by default, so the speed of
changes does not depend on the frame rate. An update keeps at least 75 %, like in Lumen. This limit applies to all
probes that wait for more than about 0.16 s. Without it, a probe that has waited for a second would replace most of its
light with the result of a single update, and its noise would be visible as flicker. Two exceptions follow stock DDGI
and only apply to the irradiance and its gradient. A texel that has become much darker drops its old value, without the
limit, or light would linger in a room whose lamp went out. One that has become much brighter
follows at a quarter of the speed, as a few rays that happen to hit a fire would make it flicker otherwise. This only slows
probes that wait for less than 0.64 s, as the others keep 75 % in any case.

**Reflections** keep at least 75 % per update, as only a few rays reach the narrow lobe of a texel. A texel also changes
the less, the fewer rays of the update reached it. If the light itself changes, they must not wait that long. Each ray
is therefore compared with the stored light in its direction. If the brightness of all rays together differs, the 75 %
shrink, and beyond a limit only the 97 % per 1/60 s apply. The square roots are compared, from
2 % to 8 %. With lower limits, still interiors are less steady. After all light in Dragonsreach is halved, half of the
change is visible in diffuse light after about 5 s and 90 % after 9 s. Reflections took 8 s and 17 s when they were last
measured, with other limits. Both start with the delay of the radiance cache, whose bounced light follows over some seconds. The last part of the change is smaller than
the limits, so there the 75 % slow reflections down again.

Without the limit the reflections of a still scene would change at every update. Measured with a limit of 80 % and with
every surface as a mirror, as the mean change between two pictures 1.8 s apart:

| Kept per update                  | Dragonsreach | Jorrvaskr |
| -------------------------------- | ------------ | --------- |
| Without a lower limit            | 2.2 %        | 1.9 %     |
| At least 80 % if nothing changes | 0.28 %       | 0.43 %    |

The distances keep their values five times as long, and at least 80 % per update, because few rays reach each of their
texels and geometry rarely changes.

A probe that was just placed, has moved, or wakes up starts without a history: its next update replaces the old values,
which belong to another place or time. The three updates after
that are averaged with equal weights. The same applies to an update that drops the light after a jump of all light.
New probes count in full at once, as they have light from their first frame on. If the pool is full, the ambient light
fills in for those that are missing.

**Jumps.** Waiting, sleeping and forced weather change all light at once. All probes are then traced as soon as the
budget allows and drop the stored light, and the radiance cache starts empty. The same happens when the interior sun
setting changes. After a loading screen or a change of the worldspace, all probes and the cache are dropped at once.
They start again when the scene is complete, as earlier rays missed geometry. Cells that load while the player walks
only reach the probes with their regular updates.

### Why whole updates

An update could also trace a few rays of every probe each frame and keep a running sum over the last 256. A simulation of
random rooms at the same number of rays, 256 per second and probe, shows why it does not:

| Update                       | Mean error | Largest step of a texel |
| ---------------------------- | ---------- | ----------------------- |
| 8 rays, 32 times per second  | 3.8 %      | 8.0 %                   |
| The same with a long history | 2.2 %      | 0.8 %                   |
| 64 rays, 4 times per second  | 2.1 %      | 4.3 %                   |
| 256 rays, once per second    | 0.8 %      | 0.8 %                   |

256 rays spread evenly over the sphere miss less than the same number from many differently turned sets. Whole updates also
need no memory for old rays and sums.
