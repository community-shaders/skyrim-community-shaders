# From probes to pixels

The probes give surfaces diffuse light and reflections. Each has a setting that turns it off:

| Setting       | Off                                                                                                                                                  |
| ------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------- |
| Diffuse Light | The game's ambient light, ambient occlusion and directional light in interiors return. The probes still update for reflections                       |
| Reflections   | Water uses the game's cube map under the open sky and the ambient light elsewhere. Shiny surfaces use the ambient light. No dynamic object is traced |

With both off the scene is dropped and nothing is traced. Switching one back on then loads the scene again, which takes a
few seconds. Image based lighting gives way to the probes, so it returns with Diffuse Light off.

## Diffuse light

Gathering means reading eight probes from up to two grids, which is too much for every pixel. It runs in four passes:

1. `SelectBlocksCS` splits each block of 8x8 pixels into a near and a far layer and picks one pixel of each. It also marks
   and requests the probes these pixels need.
2. `GatherBlocksCS` gathers the light for the picked pixels, along the normal and three directions tilted from it by 60
   degrees. A sample stores the linear function of the direction that fits all four.
3. `UpscaleCS` blends the samples of the nearest four blocks for each pixel, weighted by plane distance and normal, and
   evaluates the result for the pixel's own normal. This keeps the detail of normal maps, which one value per block loses.
4. `GatherMissedCS` gathers directly for pixels that no sample fits, such as thin objects. It also marks and requests
   their probes, as the first pass may never pick such a pixel.

The function is fitted to the square root of the light, which varies less than the light itself. The four directions share
the probes and their weights, so they cost little more than one.

Indoors the result differs from gathering in every pixel by about 1 of 255 on average, for half the time (0.8 instead of
1.7 ms on the reference machine). Trying smaller blocks for the pixels that no sample fits would cost more than it saves,
as gathering them directly takes only 0.03 to 0.1 ms.

### Weight of a probe

| Factor     | Purpose                                                                                 |
| ---------- | --------------------------------------------------------------------------------------- |
| Trilinear  | Continuous light between grid points                                                    |
| Facing     | Probes behind the surface count less                                                    |
| Visibility | Chebyshev's inequality with the stored distances keeps light from leaking through walls |
| Openness   | Probes that see back faces count less                                                   |
| Fade-in    | New probes do not pop in                                                                |

The lookup position is offset along the normal and towards the camera, so that a surface does not shadow itself. The normal
is that of the normal map. The flat normal of the drawn triangle, derived from the depth, gives the same or larger errors.

Where the fine grid has no light, the coarse one fills in, and then the game's ambient light. Resting points are the
exception: their share goes to the other probes of the cell, because a probe inside a wall says nothing about the light in
the room.

## Reflections

Reflections of scenery come from the probes and need no rays of their own. The radiance atlas stores the surroundings of
each probe filtered with a lobe about as wide as a texel, and the broad atlas with a cosine lobe. A surface blends between
them by its roughness.

The sky is stored separately. Probes only store how much of it they see, and its colour comes from a prefiltered cube map.
This keeps the sky sharp and lets it change immediately with the weather, while walls still block it.

### Characters and loose objects in reflections

Characters and loose objects are missing from the probes, so reflective pixels trace one ray against the
[dynamic BVH](scene.md#top-level-trees):

1. `TraceDynamicCS` picks a direction from the pixel's reflection lobe and lists the hits. Most rays end at once, as the
   tree holds little and no other geometry is traced.
2. `ShadeDynamicCS` runs only for the hits. It traces the way to the hit through the scene of the probes, and drops the hit if
   something is in front. Other hits are lit by the same code as those of probe rays, but like surfaces on screen: without the
   _Diffuse Colour Boost_, and with the directional and ambient light that surfaces on screen get.

A hit replaces the light of the probes. The rays' share falls with roughness and reaches 0 at a roughness of 0.32, where
a reflection is too blurred to recognise a shape. No denoiser is needed: lobes are sampled up to a roughness of 0.2, and
temporal anti-aliasing averages those. Without temporal anti-aliasing the ray follows the middle of the lobe, so rough
surfaces reflect dynamic objects too sharply but without noise. The reflection fades out from 85 % of the distance at which
objects leave the tree.

Rays start 3 units above a surface, as the simplified mesh of an object may lie that far outside the drawn one.
Lower objects, such as coins on a polished table, have no reflection. Water has no such mesh, so its rays start half a unit
above it. The rays pass through back faces, unless the game draws them.

Water is traced as a flat mirror when the game draws its reflections, and `Water.hlsl` distorts the result with the waves.
What is also visible on screen takes its light from there. Interiors without water skip this pass.

### Limits

There is no parallax correction. The stored distances are too coarse for it, and it causes seams where they jump.

## Ambient occlusion

CORTAO, the screen space ambient occlusion of the Carbon Engine, adds contact shadows below the probe spacing. Its
radius is limited to 35 units, about half a metre, because the probes already contain everything beyond that. A larger
radius would darken the ambient light twice, by 10 % on average.

Alpha tested surfaces are missing from the depth it is computed from, so pixels whose depth differs from it by more than
1 % count as unoccluded.

It also returns the bent normal, the mean unoccluded direction. `LightOcclusion.hlsli` derives a horizon from both and
softens direct lights with it, so that lights without a shadow map also get contact shadows.

The number of samples is 8, 12 or 16. The spatial filter is always on, as temporal anti-aliasing alone does not remove the
noise. The files in `CORTAO` are Carbon Engine's and must stay unchanged apart from include paths.

## Forward shaders

Water, grass, particles, effects and the lighting shader include `Forward.hlsli`. `LightsForward()` tells whether
there are probes for a draw. Menus, the map and the game's own reflection passes keep the ambient light.

Forward shaders also read the rain shelter: the share of the probe's rays towards the rain that reach the sky. Surfaces
below a roof stay dry.
