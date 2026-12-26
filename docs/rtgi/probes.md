# Probes

## Placement

Grid points are candidates; probes are only created where they are needed.

| Grid   | Spacing | Extent                                                | Used by          |
| ------ | ------- | ----------------------------------------------------- | ---------------- |
| Coarse | 2 m     | The 5x5 loaded cells, 128 points in height            | Screen, ray hits |
| Fine   | 1 m     | 32 points per side around the camera, about 16 m away | Screen           |

A pool of 16384 probes serves both. `ProbeTable` maps grid points to probes. It wraps around, so a moving camera does not
move any data.

**Requests.** The screen and the rays of visible probes mark the probes they read and list the missing ones. The CPU
assigns probes to them, those of the screen first. If the pool is full, probes are taken from unused ones first, then from
those that only light visible ones, and last from those that recently left the screen. The last group is kept for up to
a minute, because the camera often turns back.

**Relocation.** A probe closer to a surface than the _Probe Surface Distance_ moves away from it, up to 45 % of the
spacing. A probe that sees back faces with more than a quarter of its fixed rays is inside geometry and moves out.

**Resting points.** If a probe remains inside geometry, or no surface lies within one cell, it is released and its grid
point is marked. Such points are tested again after 10 seconds. The interval doubles with every failed test, up to 160
seconds.

### Why this layout

- Nested grids around the camera change the spacing at visible borders, and lose probes whenever a grid moves.
- One 2 m grid is stable, but close to walls its nearest visible probe can be 2 m away. The fine grid lowers the mean
  error there from 20.6 % to 14.5 %. A 1 m grid everywhere costs much more and is no better outdoors.
- Probes that left the screen are kept because a half turn without them leaves the light 10 to 31 % off for seconds. With
  them the error is about 4 %, close to the noise.

## Contents

| Data       | Size per probe | Format         | Use                                                      |
| ---------- | -------------- | -------------- | -------------------------------------------------------- |
| Rays       | 256            | 4 half floats  | Radiance and distance of the last trace of each ray      |
| Irradiance | 6x6            | `R16G16B16A16` | Diffuse light                                            |
| Broad      | 6x6            | `R16G16B16A16` | Rough reflections: light without the sky, sky visibility |
| Distance   | 14x14          | `R16G16`       | Mean distance and its square, for visibility             |
| Radiance   | 30x30          | `R16G16B16A16` | Sharp reflections: light without the sky, sky visibility |
| State      | 32 bits        | `uint`         | Back faces, rain shelter, fade-in, age, flags            |

All maps are octahedral with a border of one texel.

## Updates

An update traces 8 of the 256 rays, one _slice_. Every texel keeps a running weighted sum over all 256 rays: the old rays
of the slice are subtracted and the new ones added. The result is the same as a full sum, at 1/32 of the cost.

32 rays never change their direction. Relocation and change detection compare them with their previous values, which would
not be possible with random directions. The other 224 rotate with every cycle, which averages out the gaps between them.
Probes in the same cycle share the rotation: neighbours then have similar errors, and rays traced together run in
parallel.

**Rate.** A nearby visible probe completes a cycle within the _Update Time_, but at most one slice per frame. Others are
slower:

| Probe                                  | Rate            |
| -------------------------------------- | --------------- |
| Beyond 16 m                            | 16 m / distance |
| Not visible, but lights visible probes | x 1/2           |
| Not visible                            | x 1/4           |
| Was visible before                     | x 1/16          |

The last rate is the lowest because the probes that light such a probe may already be gone. Updating it would replace good
light with worse.

**New probes** trace 64 rays at once and fade in over the next updates. Until then, the coarse grid or the ambient light
fills in. New probes share a budget of 100000 rays per frame. It is four times as high after a cell change or a jump of
the light, and while more than a quarter of all probes wait, as after a fast turn in the open.

**Blending.** The stored value moves towards the sum by _1 - Hysteresis_ per update. While the light is stable, the
history grows to up to 300 updates, which removes the remaining noise. When the fixed rays change by more than 40 %, the
probe traces everything again.

**Jumps.** Waiting, sleeping and forced weather change all light at once. All probes are then traced again in three
rounds, one for each further bounce.
