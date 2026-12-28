# From probes to pixels

The probes give surfaces diffuse light and reflections. Each has a setting that turns it off:

| Setting       | Off                                                                                                                                                                                                                                                                      |
| ------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| Diffuse Light | The game's ambient light, ambient occlusion and directional light in interiors return. The probes still update for reflections                                                                                                                                           |
| Reflections   | Water that the game draws with reflections uses its cube map under the open sky and the ambient light elsewhere, other water its fixed colour. The game's screen space reflections stay on the former. Shiny surfaces use the ambient light. No dynamic object is traced |

With both off the scene is dropped and nothing is traced. Switching one back on then loads the scene again, which takes a
few seconds. Image based lighting gives way to the probes, so it returns with Diffuse Light off.

## Diffuse light

Gathering means reading eight probes for every pixel, which is too much. It runs in four passes:

1. `SelectBlocksCS` splits each block of 8x8 pixels into a near and a far layer and picks one pixel of each. It also marks
   and requests the probes these pixels need.
2. `GatherBlocksCS` gathers the light for the picked pixels, along the normal and three directions tilted from it by 60
   degrees. A sample stores the linear function of the direction that fits all four. Leaves also get light through their
   back, so there the four directions are those of a tetrahedron.
3. `UpscaleCS` blends the samples of the nearest four blocks for each pixel, weighted by plane distance and normal, and
   evaluates the result for the pixel's own normal. This keeps the detail of normal maps, which one value per block loses.
4. `GatherMissedCS` gathers directly for pixels that no sample fits, such as thin objects. It also marks and requests their
   probes, as the first pass may never pick such a pixel.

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

Where a grid point has no probe yet, the ambient light fills in for its share: that of image based lighting if it is on
and there is a sky, else the game's. The share of inactive probes goes to the others of the cell, because a probe inside
a wall says nothing about the light in the room.

### Distance from the probe

The light of a probe is right for its own place. A surface can be more than a metre away from it, where a bright opening
nearby appears smaller or at another angle. Each texel of the irradiance map therefore has a second one that holds the
gradient: how the light changes with the position. It is summed from the same rays, with the distance and the normal of what
they hit, so it needs no further rays. A ray hit counts by its difference to the light of the sky, which it covers when it grows, or to the mean light
in closed places. The gather pass multiplies the light of each probe by the exponential of the gradient times the way to the
surface, limited to a factor of e. Ray hits read the probes without it, as its errors add light on average and would grow
with every bounce.

At the inside of the Whiterun gate, a dark door opposite a bright opening, this lowers the mean error of the light from about
20 to 5 of 255 levels compared with a ray traced reference. In the street behind it, the error falls from 18 to 16.

## Reflections

Reflections of scenery come from the probes and need no rays through the BVH. The radiance atlas stores the surroundings
of each probe filtered with three lobes, and the irradiance atlas with a cosine lobe. A surface blends the two that are
closest to its roughness. The composite multiplies the result by the material's reflectance over the lobe (split sum
approximation).

The narrowest lobe, with the blur between its texels, is as wide as that of a roughness of about 0.18. Smoother surfaces
therefore look as blurred as that. Against real rays over the material's lobe, the mean error of the square root of the light
is 13 to 17 % at a roughness of 0.1, and 7 to 13 % from 0.25 to 0.5.

The radiance atlas leaves out the light of the sky, and the reach atlas stores how much of the sky a probe sees. The colour
of the sky comes from a prefiltered cube map. This keeps it sharp and lets it follow the weather within a few frames, while
walls still block it. The irradiance atlas, used for the roughest surfaces, contains the game's ambient light instead and
follows with the delay of the probes. Rough reflections thereby match the diffuse light. The ambient light is often brighter
than the visible sky, about twice as bright in Riverwood at noon, so rough surfaces reflect more of it than smooth ones.

### Characters and loose objects in reflections

Characters and loose objects are missing from the probes, so reflective pixels trace one ray against the
[dynamic BVH](scene.md#top-level-trees):

1. `TraceDynamicCS` picks a direction from the pixel's reflection lobe and lists the hits. Most rays end at once, as the tree
   holds little and no other geometry is traced.
2. `ShadeDynamicCS` runs only for the hits. It traces the way to the hit through the scene of the probes, and drops the hit
   if something is in front. Other hits are lit by the same code as those of probe rays, but like surfaces on screen: without
   the _Diffuse Colour Boost_, and with the directional and ambient light that surfaces on screen get.

A hit replaces the light of the probes. The rays' share falls with roughness and reaches 0 at a roughness of 0.32, where
a reflection is too blurred to recognise a shape. No denoiser is needed: lobes are sampled up to a roughness of 0.2, and
temporal anti-aliasing averages those. Without temporal anti-aliasing the ray follows the middle of the lobe, so rough
surfaces reflect dynamic objects too sharply but without noise. The reflection fades out from 85 % of the distance at which
objects leave the tree.

Rays start 3 units above a surface, as the simplified mesh of an object may lie that far outside the drawn one.
Lower objects, such as coins on a polished table, have no reflection. The rays pass through back faces, unless the game draws
them.

### Water

Water needs a sharper image than the probes hold: its waves only turn the reflection by a few degrees, and a texel of the
radiance atlas covers six. It therefore traces rays, in four passes before the game's own reflection pass:

1. `WaterDepthCS` stores the nearest depth of ever larger squares of pixels, up to 16x16.
2. `TraceWaterCS` sends one ray for every other block of 2x2 pixels, in a checkerboard that swaps each frame. A ray first
   follows the screen, in large steps through squares where it stays in front of everything. What it meets there gives the
   light. Fire and other effects are not drawn yet at that time, so the ray also traces them, and only them, up to that
   point. A ray that leaves the screen, passes behind something or meets other water is traced against the dynamic BVH and
   listed for the next pass.
3. `ShadeWaterCS` traces the listed rays against the scene of the probes, without surfaces in the part that the screen has
   shown to be empty. A hit that is visible on screen takes its light from there. Others are lit by the same code as the hits
   of probe rays.
4. `UpscaleWaterCS` fills in all pixels from the rays around them on the same plane of water.

The rays treat water as flat, and `Water.hlsl` distorts the result with the waves. Rays that hit nothing show the game's cube
map, which has the sky and distant land. `Water.hlsl` samples it itself, at full size and in the direction that the wave's
normal gives. The game's own screen space reflections are skipped, as the first pass already contains them.

Without _Traced Water Reflections_, and for distant water, the probes tell how much of the cube map is covered and the light of
what covers it. The game's screen space reflections then lie over this light.

Water can have any angle: streams follow stairs, and mods place tilted planes. `Water.hlsl` takes the normal of the surface
from its position on screen, and tilts the finished waves with it, so all wave textures and flow maps stay as they are for
level water. The water mask, which the game draws before its reflection pass, stores that normal next to the mask. The
rays and the game's reflection pass read it there. Without water in the loaded cells, none of these passes run.

### Parallax

A reflected ray starts at the surface and not in the probe. The reach atlas holds how far away the surroundings of a probe
are, at the resolution of the reflections and with the same three widths of the lobe. Each of the eight probes follows its own
distances to the point that the ray hits, one step per width from the widest to the narrowest, and gives the light of that
point. A probe whose last step still moved the point far counts less.

The probes do not agree on a common point. Where one sees the edge of a pillar and the next one the wall behind it, the mean
of their distances lies in empty space, and the picture bends around the edge. Against real rays with the lobe of the maps, the
mean error of the square root of the light is 12 to 18 % with separate searches and 15 to 21 % with a common point.

## Ambient occlusion

CORTAO, the screen space ambient occlusion of the Carbon Engine, adds the occlusion below the probe spacing. Its
radius is limited to 35 units, about half a metre, because the probes already contain everything beyond that. A larger
radius would darken the ambient light twice, by 10 % on average.

It is computed from the depth prepass. The first person model is drawn later and therefore counts as unoccluded.

The composite multiplies the diffuse light by a visibility that rises with the albedo, because light also bounces between
the occluder and the surface. CORTAO also returns the bent normal, the mean unoccluded direction. For reflections, it and
the visibility describe a cone of open directions, and the share of the specular lobe inside that cone darkens the light
of the probes. Traced dynamic objects are not darkened, as their rays start at the surface.

Direct lights do not use it. In a test scene with known shadows, a bent normal gave larger errors than no shadow at all.
Screen Space Shadows instead shadows the two lights without a shadow map that add most to a pixel, by tracing the depth
buffer towards them. The setting _Distance_, 1 m by default, limits how far, and what is in the farther half of it counts
less. The shadows fade out between 44 and 59 m from the camera. Particle lights and those the player carries have none.

CORTAO takes 8 samples per pixel. The spatial filter removes the noise that temporal anti-aliasing alone would leave. The
files in `CORTAO` are Carbon Engine's and must stay unchanged apart from include paths.

## Forward shaders

Water, grass, particles, effects and the lighting shader include `Forward.hlsli`. `LightsForward()` tells whether
there are probes for a draw. Menus, the map and the game's own reflection passes keep the ambient light.

Effects, particles and the scattering in water use the light on a surface that faces up. Effects overlap each other, so eight
probes for every pixel of every layer would add up. `GatherVolumeCS` therefore looks up the light once per frame for 32x20x32
cells between the camera and 160 m, and `AmbientLightFromAbove()` takes it from there with one filtered sample. The slices of
this volume grow in proportion to the distance: they are 0.1 m deep near the camera and 2 m deep at 10 m. Cells behind the
farthest visible surface get the light in front of it, so that light from the other side of a wall does not leak through the
filtering. The volume does not request probes. Where there are none, as in mid-air far from the camera, it holds the ambient
light. Transparent surfaces have normals of their own and read the probes directly.

Forward shaders also read the rain shelter: the share of the probe's rays towards the rain that reach the sky. Surfaces
below a roof stay dry.
