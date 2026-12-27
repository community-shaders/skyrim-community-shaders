# Probes

## Placement

Grid points are candidates; probes are only created where they are needed, and in a box around the camera.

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

**Near the camera.** The 16x16x8 coarse points around the camera always get probes, which are never released, so that
light is ready when the camera turns. If nothing uses them they update at x 1/4, also after they were visible.

**Relocation.** A probe closer to a surface than the _Probe Surface Distance_, or 30 % of the spacing if that is less, moves
straight away from the nearest one. It goes no further than the middle of the gap, and no further than half way to any
surface that another ray finds beside the path, so it cannot pass a thin wall in a corner. A probe that sees back faces
with more than a quarter of its fixed rays is inside geometry and moves out through the nearest one. No probe moves further
than 45 % of the spacing, so it stays in its cell.

**Resting points.** If a probe remains inside geometry, or no surface lies within one cell, it is released and its grid
point is marked. Such points are tested again after 10 seconds. The interval doubles with every failed test, up to 160
seconds.

### Why this layout

- Nested grids around the camera change the spacing at visible borders, and lose probes whenever a grid moves.
- One 2 m grid is stable, but too coarse for narrow dark places next to bright ones. The fine grid corrects them and
  brings smaller gains in most rooms, for 0.5 ms on the reference machine. A 1 m grid everywhere costs much more and is no
  better outdoors.
- Probes that left the screen are kept because a half turn without them leaves the light 10 to 31 % off for seconds. With
  them the error is about 4 %, close to the noise.

Mean difference between the gathered light and rays traced from each surface, out of 255:

| Place               | 2 m only | 2 m and 1 m |
| ------------------- | -------- | ----------- |
| Whiterun, gatehouse | 21.5     | 5.7         |
| Dragonsreach        | 6.9      | 6.3         |
| Riverwood Trader    | 6.5      | 5.3         |
| Bleak Falls Barrow  | 5.6      | 5.6         |
| Breezehome          | 4.3      | 3.6         |
| Embershard Mine     | 3.1      | 2.6         |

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

An update traces 8 of the 256 rays, one _slice_. The irradiance and distance maps keep a running weighted sum over all 256
rays per texel: the old rays of the slice are subtracted and the new ones added. The result is the same as a full sum, at
1/32 of the cost.

The radiance map has 25 times as many texels as the irradiance map, so its sums would take 168 MB. But its lobes are
narrow: at most 6 rays reach a texel. Probes in the same cycle share their ray directions, and the directions repeat after
64 cycles, so one table of 0.7 MB (`ListRaysCS.hlsl`) lists these rays for all probes. A slice changes about a fifth of
the texels, and those are summed again from the stored rays.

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
