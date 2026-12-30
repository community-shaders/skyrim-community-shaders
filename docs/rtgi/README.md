# RTGI design

RTGI replaces Skyrim's flat ambient light with light traced through the loaded world. It also provides reflections of
the loaded world. The sky in them, and what lies beyond the loaded cells, come from the game's reflection cube map. It
runs in compute shaders (`cs_5_0`) on the game's own D3D11 device and needs no ray tracing hardware.

| Document                                   | Contents                                                                                |
| ------------------------------------------ | --------------------------------------------------------------------------------------- |
| [scene.md](scene.md)                       | How the scene graph becomes a BVH, how moving objects are followed                      |
| [probes.md](probes.md)                     | Where probes are placed, what they store, when they update                              |
| [comparison.md](comparison.md)             | Every difference to stock DDGI, with its reason                                         |
| [comparison-lumen.md](comparison-lumen.md) | The same for Lumen at Medium, which also lights the scene with world probes             |
| [comparison-cache.md](comparison-cache.md) | How Unreal Engine 5 keeps the light of surfaces that rays hit, next to our cache        |
| [shading.md](shading.md)                   | How a ray hit is lit: shadow maps, light grid, light selection, radiance cache, bounces |
| [screen.md](screen.md)                     | How pixels read the probes: diffuse, reflections, occlusion, water                      |

## Goals

- Light that matches the visible geometry, including what is off screen.
- Playable on old hardware. The reference machine is a laptop with a Radeon Pro 5300M (4 GB) and an i7-9750H, rendering
  at 1280x720.
- A bounded cost. A fixed number of probes is updated per second, whatever the frame rate is. New probes can exceed it, and it doubles
  while many probes wait after a jump of all light, see [Updates](probes.md#updates).
- Correct results with the game's gamma space lighting and with Linear Lighting.

## Overview

Light is stored in probes, points in the world that each trace 256 rays per update. Pixels never trace diffuse rays: they
interpolate the probes around them. This makes the cost of tracing independent of the resolution, and lets results
accumulate over time without reprojection, so nothing is lost when the camera turns.

```mermaid
flowchart LR
    A[Scene graph] -->|hooks, walk| B[BVH]
    P[Pick pixels on screen] -->|probes used and missing| G[GPU places and picks probes]
    G --> C[Trace probe rays]
    B --> C
    C -->|cells hit| H[Light the radiance cache]
    D[Shadow maps, light grid] --> H
    B --> H
    H -->|bounced light| H
    H --> E[Update atlases]
    E --> F[Gather on screen]
    P --> F
```

## Frame

| When                                     | Function              | Work                                                                                                                                                                                                                                                                                                          |
| ---------------------------------------- | --------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| After the depth prepass                  | `Prepass`             | Ambient occlusion from the prepass depth. Binds the last frame's probes for the G-buffer pass, where surfaces read how much of the rain reaches them, and the occlusion for the sun and local lights                                                                                                          |
| After the G-buffer, before the composite | `DrawIrradiance`      | Updates the BVH, schedules probes, traces, lights the radiance cache, updates the atlases, prefilters the sky, renders the probes' light around the camera into a small cube map for fog and raindrops, gathers irradiance for the screen, effects and water, binds the updated probes for the forward passes |
| Deferred composite                       | `DeferredCompositeCS` | Applies irradiance, occlusion and reflections                                                                                                                                                                                                                                                                 |
| After the composite                      | `ReflectOnSurfaces`   | Traces what smooth surfaces reflect, on screen first and then through the scene, and adds it to their colour                                                                                                                                                                                                  |
| Before the game's water reflection pass  | `ReflectInWater`      | Traces what water reflects in the same way                                                                                                                                                                                                                                                                    |
| Before the game blends water in          | `CompositeWater`      | Adds the reflections to the water that the game has drawn                                                                                                                                                                                                                                                     |
| Forward passes                           | `Forward.hlsli`       | Transparent surfaces read the probes directly, and so do reflections in water outside of the main view. Particles, effects and the scattering in water read a small volume that `DrawIrradiance` fills.                                                                                                       |
| After the world                          | `DrawDebugView`       | Optional debug views                                                                                                                                                                                                                                                                                          |

The CPU never waits for the GPU. Probes are managed on the GPU alone, and the statistics of the debug section are read
whenever they have arrived.

## Source

| Path                                               | Contents                                                      |
| -------------------------------------------------- | ------------------------------------------------------------- |
| `src/Features/RTGI.cpp`                            | Settings, movement of the grids, passes                       |
| `src/Features/RTGI/SceneTracker.cpp`               | Follows the scene graph, manages meshes, materials, top level |
| `src/Features/RTGI/SceneBvh.cpp`                   | Mesh decoding, simplification, BVH building                   |
| `features/RTGI/Shaders/RTGI/BakeCS.hlsl`           | Bakes materials to samples per triangle                       |
| `features/RTGI/Shaders/RTGI/PoseCS.hlsl`           | Poses characters and skinned scenery                          |
| `src/Features/RTGI/LightGrid.cpp`                  | Lists of the lights that reach each part of the world         |
| `features/RTGI/Shaders/RTGI/Common.hlsli`          | Grids, atlas layout, ray directions                           |
| `features/RTGI/Shaders/RTGI/PlaceProbesCS.hlsl`    | Gives requested grid points a probe                           |
| `features/RTGI/Shaders/RTGI/ScheduleProbesCS.hlsl` | Releases probes and picks those to update                     |
| `features/RTGI/Shaders/RTGI/SettleProbesCS.hlsl`   | Moves new probes out of geometry before their first light     |
| `features/RTGI/Shaders/RTGI/MoveProbesCS.hlsl`     | Moves probes out of geometry, switches off useless ones       |
| `features/RTGI/Shaders/RTGI/Bvh.hlsli`             | Traversal                                                     |
| `features/RTGI/Shaders/RTGI/Shading.hlsli`         | Lighting of ray hits                                          |
| `features/RTGI/Shaders/RTGI/RadianceCache.hlsli`   | Hash table with the light of surfaces that rays hit           |
| `features/RTGI/Shaders/RTGI/LightCacheCS.hlsl`     | Lights the cells of the cache                                 |
| `features/RTGI/Shaders/RTGI/Gather.hlsli`          | Interpolation of the probes                                   |
| `features/RTGI/Shaders/RTGI/Forward.hlsli`         | Entry points for the game's shaders                           |
| `features/RTGI/Shaders/RTGI/MirrorRays.hlsli`      | Shared code of the passes that trace reflections              |

## Cost

GPU time per frame on the reference machine, a laptop with a Radeon Pro 5300M (4 GB) that renders 1280x720 pixels, with
the game's Low preset, its screen space reflections switched on and Linear Lighting. The baseline is the `dev` branch
with Screen Space GI, Skylighting and Dynamic Cubemaps, which RTGI replaces. Its times are scaled to the GPU clock of
the runs with RTGI.

| Place        | RTGI    | `dev`   | Passes of RTGI |
| ------------ | ------- | ------- | -------------- |
| Riverwood    | 31.4 ms | 29.9 ms | 7.1 ms         |
| Whiterun     | 29.4 ms | 29.3 ms | 5.3 ms         |
| Dragonsreach | 22.5 ms | 20.5 ms | 4.6 ms         |
| Jorrvaskr    | 22.6 ms | 21.0 ms | 4.7 ms         |

RTGI is about as fast as `dev` in Whiterun and 1.5 to 2 ms slower in the other places. Its own passes take 1 to 2.5 ms
more than those they replace, while `Lighting.hlsl` is as fast or faster. The largest are the trace of the probes' rays,
the ambient occlusion, the lighting of the radiance cache and, in Riverwood, the reflections in the river. The timers of
single passes are accurate to about 0.05 ms, but whole frames differ by 1 ms or more between runs, as the GPU clock
varies by up to 30 %.

Timings only compare while everything fits into video memory. At higher presets of the game RTGI needs more than the 4
GB of the reference machine, and what spills into system memory costs several milliseconds. In the two interiors above
about 350 MB did so with RTGI and less than 150 MB with `dev`, so the difference there may be too large.

**Memory.** The probes take about 98 MB of video memory, the radiance cache 16 MB, and the textures and buffers that
depend on the resolution about 38 MB more at 1280x720. The BVH and the baked samples take about 120 MB from the start,
and more in places that fill their buffers. These buffers keep the size of the largest place visited until the game
exits. Meshes of earlier places stay in them until the space is needed, so a short trip does not build their BVHs again.
Their materials are baked again. The feature's debug section shows the total.

## Requirements

RTGI needs Light Limit Fix, which provides the lights, and does not load without it. It also needs a graphics card that can
read the texture formats of the probes in compute shaders. If the card cannot, a shader fails to compile or a buffer of the
scene cannot be created, RTGI switches itself off: the game's ambient light and ambient occlusion stay, and the feature's
settings name the reason. The same applies while the shaders compile, which the shader cache's threads do in the
background. Shaders that only serve one effect, such as traced reflections, switch off only that.

## Known limits

- Distant land and trees beyond the loaded cells are not traced. Rays that leave the loaded cells bring the game's
  ambient light of their direction, or that of image based lighting if that is on. Reflections show the game's
  reflection cube map there, with the sky and distant land.
- The scene holds 63488 still and 2048 moving instances. Further objects that start to move follow with a delay, and all
  others beyond the limits are missing.
- Detail below the probe spacing comes from ambient occlusion, which only sees what is on screen.
- Interiors can be much darker than in the game, whose ambient light ignores walls. _Skylight Leaking_ brings part of it
  back.
- The faces of characters keep one expression in reflections.
- With _Characters and Loose Objects in Reflections_ off, both are missing from reflections, as the probes never contain
  them. Traced reflections still show those that are on screen.
- Characters and loose objects do not block the probes' rays, but the game's shadow maps contain them. Where a hit takes
  its shadow from a map, their shadows darken the bounced light.
- Lightning lights surfaces directly but does not bounce. A probe would keep the flash for a second or longer.
- Wet ground keeps its dry colour in ray hits, and the coloured coat and the subsurface light of True PBR are missing.
- Rays see the game's fog and the analytic part of Exponential Height Fog, but no volumetric fog or lighting and not the
  haze of Physical Sky.

## Other features

The baked colours follow the settings that change them. `RTGI::WatchColors` compares the diffuse curve of Linear Lighting,
the vertex darkening of True PBR and the hair colour of Hair Specular every frame, and bakes the whole scene again after a
change, as soon as the last bake is complete. The skin colour of Advanced Skin and the terrain vertex colours of LOD
Blending are part of a material's key, so the walk of the scene finds the change and bakes only those meshes again.
Settings that change with the time of day or the weather, such as those of Effects 11 and Physical Sky, are applied where
a hit is lit.

## Debugging

The feature's debug section has views of the traced scene (meshes, colour, normals, lighting, ray cost), the probes
(light, state), the gathered light, and the colour and ambient occlusion of the screen. The views of the traced scene also
show characters and loose objects, which are in a separate BVH that the probes do not trace. _Traced Dynamic Objects_
shows only those. _Gathered Reflections_ draws every surface as a mirror. The views share one shader, which is compiled
when a view is first chosen.

_Match With Screen_ compares the first hit of a camera ray with the depth buffer, which finds missing or misplaced
objects. _Log Statistics_ writes object, mesh and probe counts to the log every 120 frames, and with this view also the
number of pixels that match or differ.
