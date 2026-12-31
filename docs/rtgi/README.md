# RTGI design

RTGI replaces Skyrim's flat ambient light with light traced through the loaded world. It also provides reflections of
the loaded world. The sky in them, and what lies beyond the loaded cells, come from the game's reflection cube map. It
runs in compute shaders (`cs_5_0`) on the game's own D3D11 device and needs no ray tracing hardware.

| Document                                   | Contents                                                                                     |
| ------------------------------------------ | -------------------------------------------------------------------------------------------- |
| [scene.md](scene.md)                       | How the scene graph becomes a BVH, how moving objects are followed                           |
| [probes.md](probes.md)                     | Where probes are placed, what they store for diffuse light and reflections, when they update |
| [comparison.md](comparison.md)             | Every difference to stock DDGI, with its reason                                              |
| [comparison-lumen.md](comparison-lumen.md) | The same for Lumen at Medium, which also lights the scene with world probes                  |
| [comparison-cache.md](comparison-cache.md) | How Unreal Engine 5 keeps the light of surfaces that rays hit, next to our cache             |
| [shading.md](shading.md)                   | How a ray hit is lit: shadow maps, light grid, light selection, radiance cache, bounces      |
| [screen.md](screen.md)                     | How pixels get their light: diffuse, reflections on screen and from probes, occlusion, water |

## Goals

- Light that matches the visible geometry, including what is off screen.
- Playable on old hardware. The target is a laptop with a Radeon Pro 5300M (4 GB) and an i7-9750H, rendering at 1280x720.
  The current design has not been measured on it, see [Cost](#cost).
- A bounded cost. A fixed number of probes is updated per second, whatever the frame rate is. New probes can exceed it,
  and it doubles while many probes wait after a jump of all light, see [Updates](probes.md#updates).
- Correct results with the game's gamma space lighting and with Linear Lighting.

## Overview

Light is stored in probes, points in the world that each trace 256 rays per update. Pixels never trace rays through the
scene: they interpolate the probes around them, and follow their reflections over the screen. This makes the cost of
tracing independent of the resolution, and lets the light accumulate in the world, so nothing is lost when the camera
turns.

What rays hit takes its light from the radiance cache, a hash table of the surfaces around the camera. A surface that
many rays hit is lit only once, and the cache also carries the light from bounce to bounce.

For reflections, probes store their surroundings in two more ways: as spherical harmonics, which show rough surfaces
what is around them, and as sharp maps, for the few probes that smooth surfaces and water read.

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
    H --> E[Update the maps of the probes]
    E -->|irradiance| F[Diffuse light on screen]
    P --> F
    E -->|harmonics, sharp maps| R[Reflections on screen]
    F --> R
    R -->|probes read| G
```

## Frame

| When                                     | Function              | Work                                                                                                                                                                                                                                                                                                                                                                       |
| ---------------------------------------- | --------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| After the depth prepass                  | `Prepass`             | Ambient occlusion from the prepass depth. Binds the last frame's probes for the G-buffer pass, where surfaces read how much of the rain reaches them, and the occlusion for the sun and local lights                                                                                                                                                                       |
| After the G-buffer, before the composite | `DrawIrradiance`      | Follows the scene graph and updates the BVH. Finds the probes that the screen needs. Does a third of the work for a set of probes, see below. Prefilters a face of the sky, renders the probes' light around the camera into a small cube map for fog and raindrops, gathers irradiance for the screen, effects and water, binds the updated probes for the forward passes |
| Deferred composite                       | `DeferredCompositeCS` | Applies irradiance, occlusion and the reflections of rough surfaces                                                                                                                                                                                                                                                                                                        |
| After the composite                      | `ReflectOnSurfaces`   | Finds what smooth surfaces reflect, on screen first and then in the sharp maps, blurs it and adds it to their colour                                                                                                                                                                                                                                                       |
| Before the game's water reflection pass  | `ReflectInWater`      | Finds what water reflects in the same way                                                                                                                                                                                                                                                                                                                                  |
| Before the game blends water in          | `CompositeWater`      | Adds the reflections to the water that the game has drawn                                                                                                                                                                                                                                                                                                                  |
| Forward passes                           | `Forward.hlsli`       | Transparent surfaces read the probes directly, and so do reflections in water outside of the main view. Particles, effects and the scattering in water read a small volume that `DrawIrradiance` fills                                                                                                                                                                     |
| After the world                          | `DrawDebugView`       | Optional debug views                                                                                                                                                                                                                                                                                                                                                       |

The probes of an update take three frames, a _turn_: one traces their rays, one lights what they have hit, and one
stores the result. Most of the time of these passes is the wait for the slowest ray, however many there are, so one
large set in three frames costs less than three small ones. [Updates](probes.md#updates) has the details.

The CPU never waits for the GPU. Probes are managed on the GPU alone, and the statistics of the debug section are read
whenever they have arrived.

## Source

| Path                                               | Contents                                                      |
| -------------------------------------------------- | ------------------------------------------------------------- |
| `src/Features/RTGI.cpp`                            | Settings, movement of the grids, turns, passes                |
| `src/Features/RTGI/SceneTracker.cpp`               | Follows the scene graph, manages meshes, materials, top level |
| `src/Features/RTGI/SceneBvh.cpp`                   | Mesh decoding, simplification, BVH building                   |
| `features/RTGI/Shaders/RTGI/BakeCS.hlsl`           | Bakes materials to samples per triangle                       |
| `features/RTGI/Shaders/RTGI/PoseCS.hlsl`           | Poses skinned scenery                                         |
| `src/Features/RTGI/LightGrid.cpp`                  | Lists of the lights that reach each part of the world         |
| `features/RTGI/Shaders/RTGI/Common.hlsli`          | Grids, layout of the maps, ray directions                     |
| `features/RTGI/Shaders/RTGI/PlaceProbesCS.hlsl`    | Gives requested grid points a probe                           |
| `features/RTGI/Shaders/RTGI/ScheduleProbesCS.hlsl` | Releases probes and picks those to update                     |
| `features/RTGI/Shaders/RTGI/SettleProbesCS.hlsl`   | Moves new probes out of geometry before their first light     |
| `features/RTGI/Shaders/RTGI/MoveProbesCS.hlsl`     | Moves probes out of geometry, switches off useless ones       |
| `features/RTGI/Shaders/RTGI/TraceProbesCS.hlsl`    | Traces the rays of the probes                                 |
| `features/RTGI/Shaders/RTGI/Bvh.hlsli`             | Traversal                                                     |
| `features/RTGI/Shaders/RTGI/Shading.hlsli`         | Lighting of ray hits                                          |
| `features/RTGI/Shaders/RTGI/RadianceCache.hlsli`   | Hash table with the light of surfaces that rays hit           |
| `features/RTGI/Shaders/RTGI/LightCacheCS.hlsl`     | Lights the cells of the cache                                 |
| `features/RTGI/Shaders/RTGI/Gather.hlsli`          | Interpolation of the probes, for diffuse light                |
| `features/RTGI/Shaders/RTGI/Reflections.hlsli`     | The same for reflections                                      |
| `features/RTGI/Shaders/RTGI/Harmonics.hlsli`       | Spherical harmonics with the blurred surroundings of a probe  |
| `features/RTGI/Shaders/RTGI/FitRadianceCS.hlsl`    | Computes them                                                 |
| `features/RTGI/Shaders/RTGI/Fine.hlsli`            | Sharp maps of the surroundings of a probe                     |
| `features/RTGI/Shaders/RTGI/AssignFineCS.hlsl`     | Hands out the sharp maps and picks those to update            |
| `features/RTGI/Shaders/RTGI/Forward.hlsli`         | Entry points for the game's shaders                           |
| `features/RTGI/Shaders/RTGI/MirrorRays.hlsli`      | Shared code of the passes for reflections on screen           |
| `features/RTGI/Shaders/RTGI/FollowMirrorsCS.hlsl`  | Follows reflections over the screen, then reads the probes    |
| `features/RTGI/Shaders/RTGI/BlurMirrorsCS.hlsl`    | Blurs them by the roughness and keeps their history           |
| `features/RTGI/Shaders/RTGI/UpscaleMirrorsCS.hlsl` | Gives each pixel its reflection, with its normal map or waves |

## Cost

GPU time of all passes of RTGI, in ms per frame, on an RTX 4080 that is locked at its reference clock of 1900 MHz. The
game renders 1280x720 pixels, upscaled to 1920x1080.

| Place                                                             | Time       |
| ----------------------------------------------------------------- | ---------- |
| Dragonsreach, floor polished to a roughness of 0.25               | 1.0        |
| Dragonsreach, every surface made of metal with a roughness of 0.3 | 1.6        |
| The Bannered Mare                                                 | 0.5        |
| Whiterun, outside of its walls                                    | 0.7        |
| Riverwood                                                         | 1.2        |
| Dawnstar                                                          | 1.1        |
| Markarth, with its streams                                        | 1.6        |
| Six dungeons                                                      | 0.5 to 0.8 |

Reflections on surfaces, with all their passes and the updates of the sharp maps, are 0.48 ms of this on the polished
floor and 0.94 ms with every surface made of metal. The largest passes on the polished floor:

| Pass              | Time | Work                                                      |
| ----------------- | ---- | --------------------------------------------------------- |
| `TraceProbes`     | 0.12 | Rays of the probes                                        |
| `SelectMirrors`   | 0.10 | Picks the pixels that send a reflected ray                |
| `BlurMirrorsDown` | 0.10 | Second half of the blur of reflections, and their history |
| `FollowMirrors`   | 0.08 | Follows reflections over the screen, reads the sharp maps |
| `LightCache`      | 0.07 | Lights what the rays of the probes have hit               |
| `UpscaleMirrors`  | 0.07 | Reflection of each pixel                                  |
| `Occlusion`       | 0.07 | Ambient occlusion                                         |
| `BlurMirrors`     | 0.06 | First half of the blur                                    |
| `Upscale`         | 0.05 | Diffuse light of each pixel                               |

The passes of the probes only run in one of three frames, and their time is spread over all. It hardly depends on _Probe
Updates per Second_: between 750 and 6000 it differs by about 0.1 ms. [Why no rays into the
scene](screen.md#why-no-rays-into-the-scene) compares the reflections with traced ones.

The laptop has not been measured with this design. There, timings only compare while everything fits into its 4 GB of
video memory. At higher presets of the game RTGI needs more, and what spills into system memory costs several
milliseconds.

**Memory.** The probes take about 90 MB of video memory. 32 MB of that are the sharp maps, and 12 MB the rays of a turn.
The radiance cache takes 16 MB, and the textures and buffers that depend on the resolution about 40 MB more at 1280x720.
The BVH and the baked samples take about 120 MB from the start, and more in places that fill their buffers. These
buffers keep the size of the largest place visited until the game exits. Meshes of earlier places stay in them until the
space is needed, so a short trip does not build their BVHs again. Their materials are baked again. The feature's debug
section shows the total.

## Requirements

RTGI needs Light Limit Fix, which provides the lights, and does not load without it. It also needs a graphics card that
can read the texture formats of the probes in compute shaders. If the card cannot, a shader fails to compile or a buffer
of the scene cannot be created, RTGI switches itself off: the game's ambient light and ambient occlusion stay, and the
feature's settings name the reason. The same applies while the shaders compile, which the shader cache's threads do in
the background. Shaders that only serve one effect switch off only that. Without those for the sharp maps or for
reflections on screen, the harmonics give what is missing.

## Known limits

- Distant land and trees beyond the loaded cells are not traced. Rays that leave the loaded cells bring the game's
  ambient light of their direction, or that of image based lighting if that is on. Reflections show the game's
  reflection cube map there, with the sky and distant land.
- The scene holds 63488 still and 2048 moving instances. Further objects that start to move follow with a delay, and all
  others beyond the limits are missing.
- Detail below the probe spacing comes from ambient occlusion, which only sees what is on screen.
- Interiors can be much darker than in the game, whose ambient light ignores walls. _Skylight Leaking_ brings part of it
  back.
- Characters and loose objects are in no probe. Reflections only show them where they are on screen: a mirror has no
  image of the player in first person, or of somebody behind the camera.
- Characters and loose objects do not block the probes' rays, but the game's shadow maps contain them. Where a hit takes
  its shadow from a map, their shadows darken the bounced light.
- What a reflection shows from off screen has the detail of a sharp map, whose texels are about three degrees wide near
  the camera and more further away. Polished surfaces look softer there.
- A small light can lie in a gap between the fixed rays of a probe and be missing from the diffuse light around it.
- Lightning lights surfaces directly but does not bounce. A probe would keep the flash for a second or longer.
- Wet ground keeps its dry colour in ray hits, and the coloured coat and the subsurface light of True PBR are missing.
- Rays see the game's fog and the analytic part of Exponential Height Fog, but no volumetric fog or lighting and not the
  haze of Physical Sky.

## Other features

The baked colours follow the settings that change them. `RTGI::WatchColors` compares the diffuse curve of Linear
Lighting and the vertex darkening of True PBR every frame, and bakes the whole scene again after a change, as soon as
the last bake is complete. The terrain vertex colours of LOD Blending are part of a material's key, so the walk of the
scene finds the change and bakes only those meshes again. Settings that change with the time of day or the weather, such
as those of Effects 11 and Physical Sky, are applied where a hit is lit.

## Debugging

The feature's debug section has views of the traced scene (meshes, colour, normals, lighting, ray cost), the probes
(light, state), the gathered light and reflections, and the colour and ambient occlusion of the screen. The views of the
traced scene have no characters or loose objects, as no ray meets them. _Gathered Reflections_ gives every surface the
reflection of the harmonics at their sharpest. The views share one shader, which is compiled when a view is first
chosen.

_Match With Screen_ compares the first hit of a camera ray with the depth buffer, which finds missing or misplaced
objects. _Parallax for Probe Reflections_ turns the [correction](screen.md#parallax) of reflections off. _Log
Statistics_ writes to the log every 120 frames: the counts of objects, meshes and probes, how many sharp maps are
wanted, read, updated and without room, and with _Match With Screen_ the number of pixels that match or differ.
