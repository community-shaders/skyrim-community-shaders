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
- A bounded cost. Every frame updates the same number of probes, and up to twice as many while the time of day runs fast. Only many new probes can exceed it, and a jump of all light, which updates all in one frame, see [Updates](probes.md#updates).
- Correct results with the game's gamma space lighting and with Linear Lighting.

## Overview

Light is stored in probes, points in the world that each trace up to 256 rays per update, the fewer the further away
they are. Pixels interpolate the probes around them. This makes the number of rays for diffuse light and rough
reflections independent of the resolution, and lets the light accumulate in the world for as long as a surface is in
view. Close to the camera it also stays when the camera turns. Only smooth surfaces and water trace rays of their own:
over the screen first, and where that fails one per 8x8 pixels through the scene.

What rays hit takes its light from the radiance cache, a hash table of the surfaces around the camera. A surface that
many rays hit is lit only once, and the cache also carries the light from bounce to bounce.

For the reflections of rough surfaces, probes also store their surroundings as spherical harmonics.

```mermaid
flowchart LR
    A[Scene graph] -->|hooks, walk| B[BVH]
    P[Go through all pixels] -->|probes used and missing| G[GPU places and picks probes]
    G --> C[Trace probe rays]
    B --> C
    C -->|cells hit| H[Light the radiance cache]
    D[Shadow maps, light grid] --> H
    B --> H
    H -->|bounced light| H
    H --> E[Update the maps of the probes]
    E -->|irradiance| F[Diffuse light on screen]
    E -->|harmonics| R[Reflections on screen]
    B -->|rays of smooth surfaces and water| R
    H --> R
    F --> R
```

## Frame

| When                                     | Function              | Work                                                                                                                                                                                                                                                                                                                                                                                   |
| ---------------------------------------- | --------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| After the depth prepass                  | `Prepass`             | Ambient occlusion from the prepass depth. Binds the last frame's probes for the G-buffer pass, where surfaces read how much of the rain reaches them, and the occlusion for lights without a shadow map                                                                                                                                                                                |
| After the G-buffer, before the composite | `DrawIrradiance`      | Follows the scene graph and updates the BVH. Finds the probes that the screen needs. Places, traces, lights and stores probes, see below. Prefilters a face of the sky, renders the probes' light around the camera into a small cube map, the [far field](probes.md#far-field), gathers irradiance for the screen, effects and water, binds the updated probes for the forward passes |
| Deferred composite                       | `DeferredCompositeCS` | Applies irradiance, occlusion and the reflections of rough surfaces                                                                                                                                                                                                                                                                                                                    |
| After the composite                      | `ReflectOnSurfaces`   | Finds what smooth surfaces reflect, on screen first and then in the scene, blurs it and adds it to their colour                                                                                                                                                                                                                                                                        |
| Before the game's water reflection pass  | `ReflectInWater`      | Finds what water reflects in the same way                                                                                                                                                                                                                                                                                                                                              |
| Before the game blends water in          | `CompositeWater`      | Adds the reflections to the water that the game has drawn                                                                                                                                                                                                                                                                                                                              |
| Forward passes                           | `Forward.hlsli`       | Transparent surfaces read the probes directly, and so do the reflections of distant water. Particles, effects, the scattering in water and volumetric fog read a small volume that `DrawIrradiance` fills                                                                                                                                                                              |
| After the world                          | `DrawDebugView`       | Optional debug views                                                                                                                                                                                                                                                                                                                                                                   |

A probe is placed, traced, lit and stored in one frame, so a surface has its own light in the first frame in which it is
on screen. Most of the time of these passes is the wait for the slowest ray, however many there are.
[Updates](probes.md#updates) has the details.

The CPU never waits for the GPU. Probes are managed on the GPU alone, and the statistics of the debug section are read
whenever they have arrived.

## Source

| Path                                                   | Contents                                                                |
| ------------------------------------------------------ | ----------------------------------------------------------------------- |
| `src/Features/RTGI.cpp`                                | Settings, movement of the grids, passes                                 |
| `src/Features/RTGI/SceneTracker.cpp`                   | Follows the scene graph, manages meshes, materials, top level           |
| `src/Features/RTGI/SceneBvh.cpp`                       | Mesh decoding, simplification, BVH building                             |
| `src/Features/RTGI/TriangleTreeAvx2.cpp`               | The same BVH building, for processors with AVX2                         |
| `features/RTGI/Shaders/RTGI/BakeCS.hlsl`               | Bakes materials to the corners of the triangles                         |
| `features/RTGI/Shaders/RTGI/PoseCS.hlsl`               | Poses characters and skinned scenery                                    |
| `src/Features/RTGI/LightGrid.cpp`                      | Lists of the lights that reach each part of the world                   |
| `src/Deferred.cpp`                                     | Runs the composite of all light, and that of water                      |
| `features/RTGI/Shaders/RTGI/Common.hlsli`              | Grids, layout of the maps, ray directions                               |
| `features/RTGI/Shaders/RTGI/MarkProbesCS.hlsl`         | Marks the probes that the screen needs, and requests missing ones       |
| `features/RTGI/Shaders/RTGI/RequestNearCS.hlsl`        | Requests the probes around the camera                                   |
| `features/RTGI/Shaders/RTGI/PlaceProbesCS.hlsl`        | Gives requested grid points a probe                                     |
| `features/RTGI/Shaders/RTGI/ResetProbesCS.hlsl`        | Releases all probes                                                     |
| `features/RTGI/Shaders/RTGI/ReleaseProbesCS.hlsl`      | Releases the probes that are no longer needed                           |
| `features/RTGI/Shaders/RTGI/ScheduleProbesCS.hlsl`     | Picks the probes to update                                              |
| `features/RTGI/Shaders/RTGI/SettleProbesCS.hlsl`       | Moves new probes out of geometry before their first light               |
| `features/RTGI/Shaders/RTGI/MoveProbesCS.hlsl`         | Moves probes out of geometry, or marks those that stay inside           |
| `features/RTGI/Shaders/RTGI/Placement.hlsli`           | The rays that decide about the place of a probe, for the two above      |
| `features/RTGI/Shaders/RTGI/TraceProbesCS.hlsl`        | Traces the rays of the probes                                           |
| `features/RTGI/Shaders/RTGI/BlendDistanceCS.hlsl`      | Stores the distances that the rays have found                           |
| `features/RTGI/Shaders/RTGI/FilterRaysCS.hlsl`         | Averages the light of rays with that of neighbouring probes             |
| `features/RTGI/Shaders/RTGI/BlendIrradianceCS.hlsl`    | Stores the diffuse light                                                |
| `features/RTGI/Shaders/RTGI/BlendRadianceCS.hlsl`      | Stores the surroundings that the harmonics are fitted to                |
| `features/RTGI/Shaders/RTGI/Bvh.hlsli`                 | Traversal                                                               |
| `features/RTGI/Shaders/RTGI/Shading.hlsli`             | Lighting of ray hits                                                    |
| `features/RTGI/Shaders/RTGI/RadianceCache.hlsli`       | Hash table with the light of surfaces that rays hit                     |
| `features/RTGI/Shaders/RTGI/LightCacheCS.hlsl`         | Lights the cells of the cache                                           |
| `features/RTGI/Shaders/RTGI/PurgeCacheCS.hlsl`         | Releases tiles that no ray has hit for long                             |
| `features/RTGI/Shaders/RTGI/UpdateCacheCS.hlsl`        | Averages bounced light for the coarser level                            |
| `features/RTGI/Shaders/RTGI/ResolveRaysCS.hlsl`        | Gives the rays the light of their cells                                 |
| `features/RTGI/Shaders/RTGI/Gather.hlsli`              | Interpolation of the probes, for diffuse light                          |
| `features/RTGI/Shaders/RTGI/GatherPixelsCS.hlsl`       | Diffuse light of each pixel                                             |
| `features/RTGI/Shaders/RTGI/Reflections.hlsli`         | The same for reflections                                                |
| `features/RTGI/Shaders/RTGI/Harmonics.hlsli`           | Spherical harmonics with the surroundings of a probe for rough surfaces |
| `features/RTGI/Shaders/RTGI/FitRadianceCS.hlsl`        | Computes them                                                           |
| `features/RTGI/Shaders/RTGI/FarFieldCS.hlsl`           | Renders the light of the probes around the camera into a small cube map |
| `features/RTGI/Shaders/RTGI/FarField.hlsli`            | Reads that cube map                                                     |
| `features/RTGI/Shaders/RTGI/FilterSkyCS.hlsl`          | Blurs the sky of the game's cube map for rough surfaces                 |
| `features/RTGI/Shaders/RTGI/Occlusion*CS.hlsl`         | Ambient occlusion: depth in coarser steps, CORTAO, spatial filter       |
| `features/RTGI/Shaders/RTGI/Occlusion.hlsli`           | Settings and helpers of the occlusion                                   |
| `features/RTGI/Shaders/RTGI/LightOcclusion.hlsli`      | Darkens lights without a shadow map by the occlusion                    |
| `features/RTGI/Shaders/RTGI/Forward.hlsli`             | Entry points for the game's shaders                                     |
| `features/RTGI/Shaders/RTGI/GatherVolumeCS.hlsl`       | Fills the volume of light for effects, particles, water and fog         |
| `features/RTGI/Shaders/RTGI/LightVolume.hlsli`         | Reads that volume                                                       |
| `features/RTGI/Shaders/RTGI/ReflectionRays.hlsli`      | Shared code of the passes for reflections on screen                     |
| `features/RTGI/Shaders/RTGI/SelectReflectionsCS.hlsl`  | Picks the areas of 4x4 pixels and the pixel of each that sends the ray  |
| `features/RTGI/Shaders/RTGI/ReflectionDepthCS.hlsl`    | Depth in coarser steps, for the rays over the screen                    |
| `features/RTGI/Shaders/RTGI/FollowReflectionsCS.hlsl`  | Follows reflections over the screen                                     |
| `features/RTGI/Shaders/RTGI/TraceReflectionsCS.hlsl`   | Follows into the scene those that the screen does not show              |
| `features/RTGI/Shaders/RTGI/FillReflectionsCS.hlsl`    | Gives what they have found to the areas of 4x4 pixels                   |
| `features/RTGI/Shaders/RTGI/BlurReflectionsCS.hlsl`    | Blurs them by the roughness and keeps their history                     |
| `features/RTGI/Shaders/RTGI/UpscaleReflectionsCS.hlsl` | Gives each pixel its reflection, with its normal map                    |
| `features/RTGI/Shaders/RTGI/WaterReflections.hlsli`    | What water reflects of its surroundings                                 |
| `features/RTGI/Shaders/RTGI/Screen.hlsli`              | Reads what is on screen                                                 |
| `features/RTGI/Shaders/RTGI/DebugCS.hlsl`              | Draws the debug views                                                   |
| `package/Shaders/WaterCompositeCS.hlsl`                | Adds the reflections to water, also without RTGI                        |

## Cost

GPU time of all passes of RTGI, in ms per frame, on an RTX 4080 that is locked at its reference clock of 1900 MHz. The
game renders 1280x720 pixels, upscaled to 1920x1080.

| Place                                                             | Time       |
| ----------------------------------------------------------------- | ---------- |
| Dragonsreach                                                      | 0.9 to 1.0 |
| Dragonsreach, floor polished to a roughness of 0.25               | 1.4        |
| Dragonsreach, every surface made of metal with a roughness of 0.3 | 1.7        |
| The Bannered Mare                                                 | 0.9 to 1.0 |
| Whiterun, behind the gate                                         | 1.1 to 1.4 |
| Riverwood                                                         | 1.4 to 1.9 |
| Dawnstar's harbour, half of the picture water                     | 2.2        |
| Markarth, with its streams                                        | 1.3 to 1.6 |

Reflections on surfaces, with all their passes, are 0.51 ms of this on the polished floor and 0.79 ms with every surface
made of metal, which is the worst case. In the harbour, they are 0.37 ms, and those of water another 0.37 ms. The
largest passes:

| Pass                  | Floor | Metal | Work                                                             |
| --------------------- | ----- | ----- | ---------------------------------------------------------------- |
| `LightCache`          | 0.17  | 0.17  | Lights what the rays of the probes have hit                      |
| `TraceProbes`         | 0.16  | 0.16  | Rays of the probes                                               |
| `TraceReflections`    | 0.16  | 0.20  | Reflected rays into the scene, for what the screen does not show |
| `GatherPixels`        | 0.11  | 0.13  | Diffuse light of each pixel                                      |
| `SelectReflections`   | 0.11  | 0.14  | Picks the pixels that send a reflected ray                       |
| `BlurReflectionsDown` | 0.09  | 0.13  | Second half of the blur of reflections, and their history        |
| `Occlusion`           | 0.07  | 0.07  | Ambient occlusion                                                |
| `RefitNodes`          | 0.06  | 0.07  | Fits the BVH of characters to their pose                         |
| `BlurReflections`     | 0.06  | 0.09  | First half of the blur                                           |
| `UpscaleReflections`  | 0.04  | 0.12  | Reflection of each pixel                                         |
| `FollowReflections`   | 0.04  | 0.09  | Follows reflections over the screen                              |

The time hardly depends on _Probe Updates per Frame_: between 25 and 200 it differs by 0.1 to 0.16 ms. It is even from
frame to frame: in Riverwood the middle frame takes 1.7 ms at rest, 1.4 ms while the camera turns once every three
seconds and 1.7 ms while it walks, and the longest of 300 frames takes 1.9 to 2.2 ms. Two things take longer, each for
one frame: a cut to another view needs all its probes at once, which takes about 5 ms in Riverwood, and a [jump of all
light](probes.md#updates) renews every probe.

The laptop has not been measured with this design. There, timings only compare while everything fits into its 4 GB of
video memory. At higher presets of the game RTGI needs more, and what spills into system memory costs several
milliseconds.

**Memory.** The feature's debug section shows the total. It splits as follows, in MB:

| Part                                                              | Output of 1280x720 | Output of 1920x1080 |
| ----------------------------------------------------------------- | ------------------ | ------------------- |
| Scene: triangles, BVH, vertices for the bake, baked colours, skin | 124                | 124                 |
| Probes: distances, irradiance, harmonics, last rays, table        | 50                 | 50                  |
| Radiance cache                                                    | 16                 | 16                  |
| Rays of a frame                                                   | 12                 | 12                  |
| Occlusion                                                         | 12                 | 26                  |
| Reflections                                                       | 10                 | 24                  |
| Diffuse light                                                     | 4                  | 8                   |
| All                                                               | 228                | 260                 |

The last three have the size of the output, also with an upscaler. The buffers of the scene grow by half when a place
does not fit, and keep that size until the game exits. The largest of the places measured filled four fifths of them.
Meshes of earlier places stay in them until the space is needed, so a short trip does not build their BVHs again. Their
materials are baked again.

## Requirements

RTGI needs Light Limit Fix, which provides the lights, and does not load without it. It also needs a graphics card that
can read the texture formats of the probes in compute shaders. If the card cannot, a shader fails to compile or a buffer
of the scene cannot be created, RTGI switches itself off: the game's ambient light and ambient occlusion stay, and the
feature's settings name the reason. The same applies while the shaders compile, which the shader cache's threads do in
the background.

## Known limits

- Distant land and trees beyond the loaded cells are not traced. Rays that leave the loaded cells bring the game's
  ambient light of their direction, or that of image based lighting if that is on. Reflections show the game's
  reflection cube map there, with the sky and distant land.
- The scene holds 62464 still, 2048 moving and 1024 loose instances. Further objects that start to move follow with a
  delay, and all others beyond the limits are missing.
- Detail below the probe spacing comes from ambient occlusion, which only sees what is on screen.
- Interiors can be much darker than in the game, whose ambient light ignores walls. _Skylight Leaking_, off by default,
  brings part of it back.
- Characters and loose objects are in no probe, so rough surfaces do not reflect them. In first person a mirror has no
  image of the player, whose body the game hides. In reflections of what is off screen, faces keep one expression.
- Characters and loose objects do not block the probes' rays, but the game's shadow maps contain them. Where a hit takes
  its shadow from a map, their shadows darken the bounced light.
- What a reflection shows from off screen comes from one ray per 8x8 pixels. Polished surfaces look softer there, and the
  relief of their normal maps is weaker than on screen.
- Off screen, a flame is reflected as an evenly bright shape. Only the average of its texture is known per triangle.
- Small bright lights spread too far over surfaces with a roughness from 0.5 to 0.7. The few coefficients cannot describe
  them more sharply.
- A small light can lie in a gap between the fixed rays of a probe and be missing from the diffuse light around it.
- Lightning lights surfaces directly but does not bounce, and reflections of what is off screen do not show it. During a
  flash, ray hits and the probes' sky keep the light from before it, as the probes would hold on to it for a second or
  longer. Water does show clouds that light up. _Sky Sync_ moves the game's lightning from the sun to the ambient light,
  so it casts no shadows but lights a surface only as far as that sees the sky. The lightning of _Physical Sky_ has no
  shadow map either: what keeps the rain from a surface keeps its light out too.
- Wet ground keeps its dry colour in ray hits. The coloured coat and the subsurface light of True PBR are missing there,
  and so are the soft, rim and back light of the game's materials and the caustics below water. Metals count as matte,
  with their own colour.
- Rays see fog and haze from the camera's place, see [Fog](shading.md#fog). They see no local volumetric light, such as
  that of lamps in fog.

## Other features

The baked colours follow the settings that change them. `RTGI::WatchColors` compares the diffuse curve of Linear
Lighting, the vertex darkening of True PBR and the hair colours of Hair Specular every frame, and bakes the whole scene
again after a change, as soon as the last bake is complete. The scale and offset of its texture coordinates and the
terrain vertex colours of LOD Blending are part of a material's key, so the walk of the scene finds the change and bakes
only those meshes again. Settings that change with the time of day or the weather, such as those of Effects 11 and
Physical Sky, are applied where a hit is lit. A recompile of the shaders bakes everything again and restarts the probes,
as the colour pipeline may have changed.

_Image Based Lighting_ takes the light of the surroundings from the [far field](probes.md#far-field), unless its mode
leaves that part out. The light of the sky is still its own.

## Debugging

The feature's debug section has views of the traced scene (meshes, colour, normals, lighting, ray cost), the probes
(light, state, reflections), the gathered light and reflections, and the colour and ambient occlusion of the screen. The
views of the traced scene show what the probes see, without characters and loose objects. _With Characters_ shows what
reflections see. _Gathered Reflections_ gives every surface the reflection of the harmonics at their sharpest, or the
ambient light that takes their place while _Reflections_ is off. _Probes: Reflections_ shows each probe as a ball that
reflects what the probe holds, and _Probes: Perfect Reflections_ as a mirror with a traced ray per pixel, for
comparison. On the first person model the views of gathered light and reflections are flat: the game draws it later, and
it reads the probes itself. The views share one shader, which is compiled when a view is first chosen.

_Match With Screen_ compares the first hit of a camera ray with the depth buffer, which finds missing or misplaced
objects.
