# From probes to pixels

## Diffuse light

Gathering means reading eight probes from up to two grids, which is too much for every pixel. It runs in four passes:

1. `SelectBlocksCS` splits each block of 8x8 pixels into a near and a far layer and picks one pixel of each. It also marks
   and requests the probes these pixels need.
2. `GatherBlocksCS` gathers the light for the picked pixels, along the normal and three directions tilted from it by 60
   degrees. A sample stores the linear function of the direction that fits all four.
3. `UpscaleCS` blends the samples of the nearest four blocks for each pixel, weighted by plane distance and normal, and
   evaluates the result for the pixel's own normal. This keeps the detail of normal maps, which one value per block loses.
4. `GatherMissedCS` gathers directly for pixels that no sample fits, such as thin objects.

The function is fitted to the square root of the light, which varies less than the light itself. The four directions share
the probes and their weights, so they cost little more than one.

### Weight of a probe

| Factor     | Purpose                                                                                 |
| ---------- | --------------------------------------------------------------------------------------- |
| Trilinear  | Continuous light between grid points                                                    |
| Facing     | Probes behind the surface count less                                                    |
| Visibility | Chebyshev's inequality with the stored distances keeps light from leaking through walls |
| Openness   | Probes that see back faces count less                                                   |
| Fade-in    | New probes do not pop in                                                                |

The lookup position is offset along the normal and towards the camera, so that a surface does not shadow itself.

Where the fine grid has no light, the coarse one fills in, and then the game's ambient light. Resting points are the
exception: their share goes to the other probes of the cell, because a probe inside a wall says nothing about the light in
the room.

### Minimum light

Two settings, for interiors and exteriors, raise the light to a share of the game's ambient light. They only affect what
is on screen. On ray hits, the added light would accumulate with every bounce. Both are 0 by default.

## Reflections

Reflections need no rays of their own. The radiance atlas stores the surroundings of each probe filtered with a lobe about
as wide as a texel, and the broad atlas with a cosine lobe. A surface blends between them by its roughness.

The sky is stored separately. Probes only store how much of it they see, and its colour comes from a prefiltered cube map.
This keeps the sky sharp and lets it change immediately with the weather, while walls still block it.

### Moving objects in reflections

Characters and moving objects are missing from the probes, so reflective pixels trace one ray against the
[BVH of dynamic objects](scene.md#dynamic-objects):

1. `TraceDynamicCS` picks a direction from the pixel's reflection lobe and lists the hits. Most rays end at once, as the
   tree holds little and no other geometry is traced.
2. `ShadeDynamicCS` runs only for the hits. It traces the way to the hit through the still scene, and drops the hit if
   something is in front. Other hits are lit like those of probe rays.

A hit replaces the light of the probes. The rays' share falls with roughness and reaches 0 at a roughness of 0.32, where
a reflection is too blurred to recognise a shape. No denoiser is needed: lobes are sampled up to a roughness of 0.2, and
temporal anti-aliasing averages those. Without temporal anti-aliasing the ray follows the middle of the lobe, so rough
surfaces reflect dynamic objects too sharply but without noise. The reflection fades out from 85 % of the distance at which
objects leave the tree.

Rays start 3 units above a surface, as the simplified mesh of a moving object may lie that far outside the drawn one.
Lower objects, such as coins on a polished table, have no reflection. Water has no such mesh, so its rays start half a unit
above it. The rays pass through back faces, unless the game draws them.

Water is traced as a flat mirror when the game draws its reflections, and `Water.hlsl` distorts the result with the waves.
What is also visible on screen takes its light from there.

### Limits

There is no parallax correction. The stored distances are too coarse for it, and it causes seams where they jump.

## Ambient occlusion

CORTAO adds contact shadows below the probe spacing. Its radius is limited to 35 units, about half a metre, because the
probes already contain everything beyond that. A larger radius would darken the ambient light twice, by 10 % on average.

It also returns the bent normal, the mean unoccluded direction. `LightOcclusion.hlsli` derives a horizon from both and
softens direct lights with it, so that lights without a shadow map also get contact shadows.

The number of samples is 8, 12 or 16. The spatial filter is always on, as temporal anti-aliasing alone does not remove the
noise. The files in `CORTAO` are Carbon Engine's and must stay unchanged apart from include paths.

## Forward shaders

Water, grass, particles, effects and the lighting shader include `Forward.hlsli`. `LightsForward()` tells whether the
probes light a draw. Menus, the map and the game's own reflection passes keep the ambient light.

Forward shaders also read the rain shelter: the share of the probe's rays towards the rain that reach the sky. Surfaces
below a roof stay dry.
