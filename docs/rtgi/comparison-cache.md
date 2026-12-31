# Comparison with the caches of Unreal Engine 5

Rays that hit a surface need its light. RTGI and Unreal Engine's Lumen keep that light in a cache, so that a ray does
not have to compute it. This document compares ours, described in [shading.md](shading.md#radiance-cache), with those of
Unreal. [comparison-lumen.md](comparison-lumen.md) compares the probes and everything else.

The Unreal columns describe the branch `ue5-main` at version 5.10 (19 December 2026), read from its source. RTGI
contains no code from it. Its names are easy to confuse:

- The **surface cache** is what Lumen uses by default. It holds the light of simplified pictures of every mesh, called
  cards.
- The **World Cache** is new, and the closest to ours: a hash table of places in the world. It is off by default at every
  quality level, and needs ray tracing hardware.
- The **world radiance cache** does not hold the light of surfaces. It is Lumen's name for its probes, which correspond to
  ours.

## Contents and size

| Aspect         | Surface cache                                 | World Cache                                    | RTGI                                                                                  | Reason for the difference                                                                                            |
| -------------- | --------------------------------------------- | ---------------------------------------------- | ------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------- |
| Holds          | Light and material of cards                   | Light that a place sends out                   | Light that arrives at a place, before its colour                                      | The colour of each hit stays sharp, as it is applied afterwards. The hits are matte, so all rays can share the light |
| Direct light   | Apart from bounced light                      | Together, or apart for hit lighting            | Apart from bounced light                                                              | Direct light can react faster and be sharper                                                                         |
| Place          | Texel of a card                               | Hash of cell, size and one of 6 directions     | Hash of tile, size, one of 6 directions, and short rays                               | Skyrim's meshes have no cards. Short rays have their own tiles, or light would pass thin walls                       |
| Size of a cell | By the resolution of the card                 | 2.5 to 5 % of the distance, at least 13 cm     | 2.5 to 5 % of the distance, at least 13 cm                                            | Same                                                                                                                 |
| Coarser cells  | None                                          | None                                           | The mean of a tile, for bounced light of cells with few samples                       | A new cell has one ray. The mean of its neighbours is steadier                                                       |
| Capacity       | 2048x2048 texels at Medium, 4096x4096 at Epic | About 1 million slots, light for half of them  | 262,144 slots for tiles of 2x2 cells, light for half of them, which are 524,288 cells | As many cells. Tiles keep neighbouring cells together, which the coarser level needs                                 |
| Memory         | About 70 MB at Medium, 270 MB at Epic         | About 26 MB, or 34 MB with bounced light apart | 16 MB                                                                                 | Fewer slots, and no separate sums for the mean                                                                       |

The sizes of the Unreal caches follow from the formats and lengths of their buffers.

## Updates

| Aspect            | Surface cache                                                  | World Cache                                                                | RTGI                                                                                                                            | Reason for the difference                                                                                                                               |
| ----------------- | -------------------------------------------------------------- | -------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Filled by         | Distance from the camera, whether visible or not               | Paths of three bounces from random pixels, about 32,000 per frame at 1080p | Hits of the probes' rays                                                                                                        | Only what probes see matters. As many paths would cost more than all other rays without ray tracing hardware                                            |
| Lit again         | 1/128 of it per frame at Medium, 1/32 at Epic for direct light | Every cell that a path hits, in every frame                                | A cell that a ray hits, at most every half second. In every [turn](probes.md#updates) of three frames until it has four samples | Limits the cost, whatever the frame rate is                                                                                                             |
| Lights            | The 4 strongest per tile at Medium, 8 at Epic                  | One, picked from up to 16, with one shadow ray                             | All. One of those with shadows is checked, in a shadow map or with a ray                                                        | The lights are cheap from a grid of lists, and adding all leaves only the shadows noisy                                                                 |
| Bounced light     | Separate probes on the cards, 9 rays each at Medium            | Read from the cache at the end of a path                                   | One ray, which reads the cache at its end                                                                                       | Same as in the World Cache                                                                                                                              |
| History           | None for direct light, 4 updates for bounced light             | Even mean over up to 16 frames                                             | 37 % is left after a quarter of a second for direct light, and after two seconds for bounced light                              | By time, so that it does not depend on the frame rate. Direct light is short, so that lamps and doors react. Its noise averages out over a probe's rays |
| First light       | Direct light complete, bounced light mixed with black          | One sample, or what the coarser cell at the place holds                    | One sample, or what the cell of the next larger or smaller size at the place holds                                              | Same idea. Ours also works when the camera moves away                                                                                                   |
| Same frame        | Yes, within the budget                                         | Yes                                                                        | In the frame after the rays, before the probes take the light                                                                   | Tracing, lighting and storing take a frame each. The probes still get the light of the very places that their rays have hit                             |
| Jump of all light | Is not cleared, bounced light catches up                       | Is cleared by camera cuts and changed settings                             | Is cleared                                                                                                                      | Waiting and sleeping change the time of day at once, and old light would stay visible                                                                   |

## Limits

| Aspect            | Surface cache                                  | World Cache                                       | RTGI                                                                                                                                                             | Reason for the difference                                                                                                                                                     |
| ----------------- | ---------------------------------------------- | ------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Not used anymore  | Kept for 256 frames, a coarse version for ever | Kept for 64 frames                                | Kept for seven to eight seconds                                                                                                                                  | Rays of a probe hit a cell again after a second or more. Longer, and light is there when the camera turns back                                                                |
| Full              | Lowers the resolution of cards                 | Does not store new places. Nothing is thrown out  | Does not store new places, but releases one tile of a full bucket that no ray has hit for one to two seconds                                                     | Same, but the table does not stay full of old places                                                                                                                          |
| Place not found   | Black, or the hit is lit                       | Black, or the hit is lit                          | Rays of probes: [leaked skylight](shading.md#leaked-skylight), without direct light. Rays for reflections: the hit is lit, and the probes give its bounced light | For probes only in full buckets, which are rare at this size. Lighting them would make every probe ray cost more. Reflections also show places that no ray of a probe has hit |
| Spread of lookups | Filtered                                       | Shifted at random by half a cell, for reflections | None for probes. Shifted at random by up to half a cell for reflections                                                                                          | Probes average many cells. Rays for reflections would show the edges of the cells                                                                                             |

## What Unreal does better

- **Light before anyone looks.** The surface cache lights what is close to the camera in all directions. Ours only knows
  places that rays of probes have hit. Probes always surround the camera, but only within 12 m to the sides. Beyond that, a
  turn meets new probes and new places at once.
- **More samples per place.** A cell of the World Cache averages up to 16 frames. Ours has 7 to 8 samples for bounced
  light and little more than one for direct light. Keeping direct light for two or four seconds and passing on 16 samples
  to new cells was tried. In Riverwood the light at rest was no steadier, and after a turn it was brighter than the settled
  light by 2 to 3 % instead of 0 to 2 %.

Unreal's developers also tried to fill the World Cache from hits of rays with one light and one ray per place, which is
close to our design, and went back to paths from pixels a few days later. Their notes name moving objects and noise as
problems of the first version. Here, the rays of the probes do not meet characters, and probes average the noise.

## Sources

- Unreal Engine `ue5-main`, commit `f7327bf1a015`: source of Lumen's World Cache, surface cache, radiosity and radiance
  cache, and `BaseScalability.ini`
