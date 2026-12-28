# Probes

The probes follow the published method for dynamic diffuse global illumination (DDGI). [comparison.md](comparison.md) lists
every aspect of it next to ours, with the reason for each difference.

Everything about the probes is decided on the GPU: which grid points have one, which are traced, and which are released. The
CPU only provides the constants of the frame.

## Placement

Probes lie on one grid with a spacing of 2 m. It covers the 5x5 loaded cells and 128 points in height, which are 2.9 million
points. Most of them are in mid-air or below the ground, so probes come from a pool of 16384 and are only placed where they
are needed. `ProbeTable` maps grid points to probes. It wraps around, so a moving camera does not move any data.

**Requests.** Pixels mark the probes they read, called _visible_ below, and request the missing ones. With _Multiple Bounces_
on, the rays of visible probes do the same where they hit. A request changes the table entry of the point with an atomic
operation, so only the first one is listed. A request of the screen may follow one of a ray and replaces it.
`PlaceProbesCS` assigns free probes to the listed points at the start of the next frame, and they are traced in that same
frame as far as the budget allows, see [Updates](#updates).

**Near the camera.** The 16x16x8 points around the camera always have a probe, so that light is ready when the camera turns.

**Release.** Up to 1024 probes are kept free. `ScheduleProbesCS` releases those that have not been used for the longest time.
The time counts in updates, because distant probes are read less often. Below 512 free probes it releases as many as are
missing, so that the screen always finds some. Above that it only releases 480 per second. Probes that the grid has left
behind are released at once.

Rays only get a probe while more than 768 are free. In wide views they reach several times more grid points than the pool has
probes. If each point got one, most would be replaced again before they have light, and tracing them would take more than
half of all rays. A chance decides which points get one, so those that rays hit most often are the first. At the others the
rays read the ambient light: that of image based lighting if it is on and there is a sky, else the game's.

**Relocation.** `MoveProbesCS` uses the 32 _fixed_ rays of a probe (see [Updates](#updates)). There are three cases:

1. More than a quarter of them see back faces: the probe is inside geometry and moves out through the nearest one.
2. A surface is closer than the _Probe Surface Distance_: the probe moves straight away from it. It goes no further than the
   middle of the gap, and no further than half way to any surface that another ray finds beside the path, so it cannot pass a
   thin wall in a corner.
3. Otherwise it moves back towards its grid point as far as there is room.

No probe moves further than 45 % of the spacing, so it stays in its cell. A probe that has moved is traced again in the next
frame, without the history of its old place. Between two surfaces a probe can move forever. After 15 moves in a row it
therefore only moves in its regular updates, so that it does not cost rays in every frame.

**Inactive probes** are inside geometry, or have no surface within one cell. They keep their grid point and trace only their
fixed rays, so they wake up by themselves when a surface comes near. Places without a sky keep the probes in mid-air active:
they light tall characters, smoke and effects there, which would otherwise get the game's ambient light.

## Contents

| Data       | Size per probe | Format        | Use                                                                    |
| ---------- | -------------- | ------------- | ---------------------------------------------------------------------- |
| Irradiance | 6x6            | `R10G10B10A2` | Diffuse light, and reflections of rough surfaces                       |
| Gradient   | 6x6            | `R10G10B10A2` | How the diffuse light changes with the position                        |
| Distance   | 14x14          | `R16G16`      | Mean distance and mean squared distance, for visibility                |
| Radiance   | 30x30, 14x14, 6x6 | `R11G11B10`   | Reflections, without the sky's light                                   |
| Reach      | 30x30, 14x14, 6x6 | `R8G8`        | Visibility of the sky, and distance of what is seen, for reflections   |
| State      | 48 bytes       | Buffers       | Grid point, offset from it, last use, time of the next update. Share of back faces, rain shelter, fade-in, updates since the placement or the last move, moves in a row |

All maps are octahedral with a border of one texel. Irradiance is divided by 32 and stored as its fifth root, so 10 bits are
enough for caves and for sunlight. Light, gradients and reflections are rounded up or down at random, so that small steps
are not lost on average. The distances have enough bits without it.

Radiance and reach have three levels, stored as mips. Each is filtered by a lobe about as wide as its texels: cosine powers
of 230, 50 and 9. The irradiance map, with a power of 1, serves as the fourth. Surfaces blend the two levels closest to
their roughness, see [Reflections](screen.md#reflections).

Only the first level is filtered from the rays and has a history. Each texel of the others takes 8 samples of the level
before in the same pass. That level is filtered already, so few samples are enough, as in "Fast Filtering of Reflection
Probes" (Manson and Sloan 2016). Compared with the exact lobe of the material, in random surroundings:

| Error of the reflection at a roughness of | 0.35  | 0.45   | 0.6   |
| ----------------------------------------- | ----- | ------ | ----- |
| Only the first level and the irradiance   | 9.4 % | 11.0 % | 8.5 % |
| Levels halved without a lobe              | 7.3 % | 6.2 %  | 5.9 % |
| **8 samples**                             | 5.4 % | 4.6 %  | 4.3 % |
| Levels filtered exactly                   | 5.1 % | 3.8 %  | 3.5 % |

## Updates

An update traces all 256 rays of a probe and blends the result into its maps. The rays of a frame only have to be stored until
its end.

The first 32 rays are fixed: they always have the same directions and carry no light. They decide about relocation and
activity, as a probe would not settle if the directions changed. The other 224 are turned by a random rotation that
changes every frame, which averages out the gaps between them. The probes of a frame share it, so that neighbours have
similar errors.

**Rate.** A nearby visible probe is updated once per _Update Time_, 1 second by default. Others are slower:

| Probe                                  | Rate            |
| -------------------------------------- | --------------- |
| Beyond the _Full Rate Distance_, 16 m  | 16 m / distance |
| Not visible, but lights visible probes | x 1/2           |
| Neither                                | x 1/4           |
| Inactive                               | x 1/4 on top    |

Probes within two cells of the camera always count as visible here, as arms and held items read them without marking them.

**Budget.** On average at most 2880 regular updates per second and 96 per frame. If all rates together ask for more, all are
lowered by the same factor. A slow frame or a large scene therefore makes updates rarer instead of frames dearer. Probes
that were just placed or moved, and all probes after a jump of the light, have a budget of their own: up to 5760 per second
and 192 per frame. 2000 new probes have light after about a third of a second.

**Blending.** All light follows changes in real time, so the speed depends neither on the frame rate nor on how often a
probe is updated. _Hysteresis_ is the share of the old value that is left after 1/60 s, 97 % by default. After a second that
is 16 %. Two exceptions follow stock DDGI and only apply to the irradiance and its gradient. A texel that has become much darker drops its old
value, or light would linger in a room whose lamp went out. One that has become much brighter follows at a quarter of the
speed, as a few rays that happen to hit a fire would make it flicker otherwise. The reflections have no such exceptions, but
their narrow lobes catch few rays, and a texel changes the less, the fewer rays of the update reached it. On average 28 %
are left after a second.

The distances keep their values five times as long, and at least 80 % per update, because few rays reach each of their texels
and geometry rarely changes. At the default _Update Time_ the limit decides.

A probe that was just placed, has moved, or wakes up starts without a history: its next update replaces the old values, which
belong to another place or time. When the following updates come quickly, they are averaged with equal weights.

**New probes** fade in within half a second. Until then the ambient light fills in for them.

**Jumps.** Waiting, sleeping and forced weather change all light at once. All probes are then traced as soon as possible and
drop the stored light. After a loading screen or a change of the worldspace they start again completely once the scene is
complete, as earlier rays missed geometry. Cells that load while the player walks only reach the probes with their regular
updates.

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
