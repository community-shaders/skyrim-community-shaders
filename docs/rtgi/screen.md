# From probes to pixels

The probes give surfaces diffuse light and reflections. Each has a setting that turns it off:

| Setting       | Off                                                                                                                                                                                                                                                                                 |
| ------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Diffuse Light | The game's ambient light, ambient occlusion and directional light in interiors return. The probes still update for reflections                                                                                                                                                      |
| Reflections   | Water that the game draws with reflections uses its cube map under the open sky and the ambient light elsewhere, other water its fixed colour. The game's screen space reflections stay on the former. Shiny surfaces use the ambient light. The sharp maps of probes do not update |

With both off the scene is dropped and nothing is traced. Switching one back on then loads the scene again, which takes
a few seconds. Image based lighting gives way to the probes, so it returns with Diffuse Light off.

## Diffuse light

Gathering means reading eight probes for every pixel, which is too much. It runs in four passes:

1. `SelectBlocksCS` splits each block of 8x8 pixels into a near and a far layer and picks one pixel of each. It also marks
   and requests the probes these pixels need.
2. `GatherBlocksCS` gathers the light for the picked pixels, along the normal and three directions tilted from it by 60
   degrees. A sample stores the linear function of the direction that fits all four. Leaves also get light through their
   back, so there the four directions are those of a tetrahedron.
3. `UpscaleCS` blends the samples of the nearest four blocks for each pixel, weighted by plane distance and normal, and
   evaluates the result for the pixel's own normal. This keeps the detail of normal maps, which one value per block loses.
4. `GatherMissedCS` gathers directly for pixels that no sample fits, such as thin objects. It also marks and requests
   their probes, as the first pass may never pick such a pixel.

The function is fitted to the square root of the light, which varies less than the light itself. The four directions
share the probes and their weights, so they cost little more than one.

Indoors the result differs from gathering in every pixel by about 1 of 255 on average. Few pixels are left for the last
pass, so trying smaller blocks for them first would cost more than it saves.

### Weight of a probe

| Factor     | Purpose                                                                                 |
| ---------- | --------------------------------------------------------------------------------------- |
| Trilinear  | Continuous light between grid points                                                    |
| Facing     | Probes behind the surface count less                                                    |
| Visibility | Chebyshev's inequality with the stored distances keeps light from leaking through walls |
| Openness   | Probes that see back faces count less                                                   |

Reflections weigh the probes in the same way. The lookup position is offset along the normal and towards the camera, so
that a surface does not shadow itself. The normal is that of the normal map. The flat normal of the drawn triangle,
derived from the depth, gives the same or larger errors.

Probes that have come into view have no light for a few frames, or longer if the pool is full. If they make up more than
three quarters of a cell, the light around the camera fills in for the rest, from the [far field](probes.md#far-field).
Else the others of the cell take over. Beyond the grids and in places without any probe of use it is the ambient light:
that of image based lighting if it is on and there is a sky, else the game's. The share of inactive probes goes to the
others of the cell, because a probe inside a wall says nothing about the light in the room.

## Reflections

No pixel traces a ray through the scene. A reflection comes from the first of these that knows it:

1. **The screen**, for water and for surfaces up to a roughness of 0.6. It has every detail, and it is the only one that
   shows characters and loose objects.
2. **The [sharp maps](probes.md#sharp-maps)** of the probes around the surface, where the screen does not show what is
   reflected.
3. **The [harmonics](probes.md#harmonics)** of the probes. They are blurred like a surface with a roughness of 0.35, or
   as the surface is if it is rougher. They give the reflections of all rougher surfaces, and stand in for missing sharp
   maps.

The first two are blurred over the screen by the roughness of the surface. Up to a roughness of 0.5 they give the whole
reflection, and at 0.6 none. In between both parts mix. The deferred composite adds the part of the harmonics, and
leaves the rest to the passes below. All parts are multiplied by the material's reflectance over the lobe (split sum
approximation).

The probes leave out the light of the sky and only know how much of it is visible. Its colour comes from a cube map,
whose mips are filtered for different roughnesses. One face is renewed per frame. This keeps the sky sharp and lets it
follow the weather within a few frames, while walls still block it. _Reflected Sky_ scales it, except on water.

### Reflections on screen

These passes run after the deferred composite for the surfaces in the G-buffer, and again for [water](#water), with
`WATER` defined and without the blur:

1. `SelectMirrorsCS` lists the tiles of 8x8 pixels with such surfaces, their areas of 4x4 pixels, and the pixels that
   send a ray. Without any, the passes below do nothing.
2. `MirrorDepthCS` stores the nearest depth of ever larger squares of pixels, up to 16x16.
3. `FollowMirrorsCS` follows the rays over the screen, and adds the light of the probes as far as that is not certain.
4. `BlurMirrorsCS` spreads the light over the part of the screen that the lobe covers, along the rows and then along the
   columns, and blends it with the last frames.
5. `UpscaleMirrorsCS` gives each pixel its light, with its own normal map, and adds it to the picture.

**One image of a mirror.** Rays in random directions within the lobe would need a denoiser. Here each ray is that of a
flat mirror without the normal map, so that all rays together show a clean image of the surroundings. The blur makes it
as rough as the material. This needs only one ray per area.

**Two layers.** An area can contain several surfaces, such as the leg of a table and the floor behind it. The two
nearest each have a ray in every frame. Further ones have none and take what the areas around them have: a ray that
jumps between several surfaces makes all of them flicker. The pixels of a surface take turns, those with a flat
surrounding first. Without temporal antialiasing it is always the same pixel.

### Following a ray

A ray starts 3 units above the surface. It passes through squares where it stays in front of everything in one step, so
48 steps are enough for most of the screen. In a pixel where it meets something, the colour on screen is its light,
after the fog on the way.

What the screen shows is not always what the ray would meet. Each doubt lowers the share of the screen smoothly, as the
light of the probes is never quite the same and a hard limit would be visible as an edge:

| Doubt                                                                 | The share falls                                         |
| --------------------------------------------------------------------- | ------------------------------------------------------- |
| The ray is well behind the surface that it meets                      | From half to three times a thickness of 4 units and 1 % |
| It meets the back of the surface, and the screen shows the other side | With the angle between them                             |
| It has passed behind something before                                 | To 37 % per 1.5 m since then                            |
| It is near the edge of the screen                                     | Over the last 30 % of half the screen                   |
| It has nearly used all its steps                                      | Over the last 30 % of them                              |
| It hardly leads away from the camera                                  | To 0 if it runs across the view                         |

A ray that passes behind something goes on, as what it meets further on is the best guess on screen.

The colour on screen lacks two things at that time, and both come from the last frame. Fire and other effects are in a
picture that the game keeps for its own reflections. It is moved with the camera and scaled by the game's
`fAlphaWeight`. The reflections of other smooth surfaces are in the history of the blur, so metal in a reflection shows
its own reflection, and two mirrors show each other. If that surface was not on screen, the harmonics stand in. Water is
not drawn yet, so smooth surfaces show the ground below it.

As far as the screen is not certain, the sharp maps give the light, with the sky where they see it. They are looked up
from the surface and in the direction of the mirror. Where a probe has no sharp map, its harmonics are used. The probes
do not know what stands close to the surface, so [ambient occlusion](#ambient-occlusion) dims their share. A ray that
leaves the scene on screen shows the sky, or indoors the ambient light.

The ray also stores the distance of what it has found, on screen or in the sharp maps. The blur needs it. Each of the
eight probes has its own estimate, and the result is their geometric mean. A probe that sees something before the
surface does not count. In a harmonic mean, a single wrong estimate close to 0 decided the result, and left a sharp
patch in a blurred reflection.

**Cost.** Following the rays over the screen, with the depth it needs, takes 0.05 ms on the polished floor and 0.12 ms
with every surface made of metal, of 0.43 and 0.88 ms for all these passes. For that, reflections meet the objects that
touch a surface, and show characters.

### Blur

The width of the lobe on screen follows from the roughness, the distance to what is reflected and the distance to the
camera, so a reflection is sharp where an object touches the floor. `BlurMirrorsCS` takes up to 12 areas to each side,
and leaves some out if the lobe is wider. A sample counts by how far the point that its ray has hit is from the middle
of the lobe, with the shape of a GGX lobe, which has long tails. Only areas on the same plane that face nearly the same
way count. Seen at an angle, the lobe is longer in the plane of the reflection. The blur always has a width of at least
0.9 areas, which hides their grid.

**History.** The result is blended with the last frames, of which 37 % remain after 0.8 s. The history is looked up
where the mirror image was, which moves differently from the surface that shows it, or else where the surface was. What
moves by itself, such as a character or the weapon in first person, takes its history along. The lookup uses a sharp
filter, as a moving camera would otherwise blur the history more in every frame.

A second, much shorter history of 0.1 s limits the first one, so that reflections follow real changes. The limit is as
wide as the light usually changes at that place, or the single rays would count as changes. A ray that hits something
small and very bright cannot raise the light of its area to more than four times in one frame. If the next rays see it
as well, the light rises within a few frames.

### Normal maps

The blurred image is that of a flat surface, with one value per area. The normal map turns the reflection of each pixel
elsewhere. `UpscaleMirrorsCS` blends the four areas around the pixel that are on its plane. If the normal map bends the
reflection, it then asks the sharp maps of the probes around the area for the light in two directions: where the pixel
reflects to, and where the flat surface would. If the first is darker, the image is multiplied by their ratio. If it is
brighter, the difference is added. The image so keeps what only the screen knows, and the bumps get the light from where
they point, even if that is behind the camera.

The maps are filtered for the roughness of the pixel here, with their mips, as no blur follows. The pixels of an area
share the weights of its probes.

The game squeezes the depth of the first person model, so its flat normal cannot be derived from it. The mean of the
normals around the pixel stands in.

Where the sharp maps are missing, the image is looked up at the place where a flat mirror shows what the pixel reflects.
A pixel without any area on its plane gets the light of the harmonics.

With _Physical Sky_ and without _View Atmosphere_, the haze between the camera and the surface does not dim what these
passes add.

### Water

The passes for water are the same up to `FollowMirrorsCS`, but there is no blur, as water is smooth. They run before the
game's own reflection pass, which its low preset turns off. RTGI turns the pass on while there is water that reflects.
The game's own reflections are skipped on all water that these passes cover. The rays start 0.5 units above the water,
one pixel of each area sends one, and all 16 take turns. What the screen shows below other water does not count.

Water has a deferred composite of its own. The game draws it after the opaque scene, into a picture without anything
else, which it then blends into the scene with the history of its water antialiasing. `Water.hlsl` leaves the reflection
out of that picture and writes three things to a second target instead: the normal of the waves, the share that the
reflection has in the finished colour, and how strongly the water material lets the waves turn it. The finished colour
is linear in the reflection through every step after it, from the refraction to the fog, so the share is the product of
these steps. In gamma space this is only close to true behind clouds and beyond the far plane. Just before the game
blends the picture into the scene, `UpscaleMirrorsCS` adds the reflection of all water at once: from the rays, or else
the harmonics, and the sky. Without temporal antialiasing the game draws water straight into the scene, and the same
pass runs after it. Other views, such as the game's cube map and menus, and water drawn as distant land keep their
reflection in `Water.hlsl`, which reads the harmonics.

The rays treat water as flat, as the waves are only known once the water is drawn. The composite therefore looks up the
ray that flat water would have in the place that the wave points at. It finds that place from the direction of the wave
and the length of the ray at the pixel. If that is past the edge of the water, waves move the reflection less. Water
without a ray nearby, such as narrow strips, uses the harmonics.

The rays and the probes tell how much of the sky is covered, and the light of what covers it. The rest is the game's
cube map, which has the sky and distant land. The composite samples it for each pixel, unfiltered and in the direction
that the wave's normal gives, so the sky stays sharp. The map has 256 pixels per side, as a hook limits it: the game
would draw a larger one, which only costs more.

Water can have any angle: streams follow stairs, and mods place tilted planes. `Water.hlsl` takes the normal of the
surface from its position on screen, and tilts the finished waves with it, so all wave textures and flow maps stay as
they are for level water. The water mask, which the game draws before its reflection pass, stores that normal next to
the mask. The rays and the game's reflection pass read it there. Without water in the loaded cells, none of these passes
run.

### Parallax

A reflected ray starts at the surface and not in the probe. Each of the eight probes follows its own distances to the
point that the ray hits, and gives the light in the direction of that point:

- The sharp maps store the distance per texel. The search takes three steps, each with the distance in the direction that
  the last one has found.
- The harmonics store the mean distance over the lobe. One step is enough, and the correction is as smooth as the light.

The probes do not agree on a common point. Where one sees the edge of a pillar and the next one the wall behind it, the
mean of their distances lies in empty space, and the picture would bend around the edge.

_Parallax for Probe Reflections_ in the debug section turns this off, for comparison. The probes are then read as if
everything were far away.

### Why no rays into the scene

Rays through the BVH, lit by the radiance cache, were built and measured in place of the sharp maps, with the same rays
over the screen, the same blur and the same optimisations. The four areas of a tile of 8x8 pixels shared one. All
reflections on surfaces with the upkeep of the maps, in ms per frame, measured as in [Cost](README.md#cost):

| View                                      | Sharp maps | Rays |
| ----------------------------------------- | ---------- | ---- |
| Dragonsreach, polished floor              | 0.47       | 0.57 |
| Dragonsreach, every surface made of metal | 0.91       | 1.01 |

The pass with the rays waits for its slowest one, so fewer rays help little: on the floor it takes 0.18 ms, and 0.21
with four times as many, one per area. Shorter rays, a limit on their steps, and no light for hits without a cell each
save at most 0.04 ms.

| Quality                            | Sharp maps                          | Rays                                                                         |
| ---------------------------------- | ----------------------------------- | ---------------------------------------------------------------------------- |
| Floor with a roughness of 0.1      | Soft, texels of about three degrees | Much sharper                                                                 |
| Floor with a roughness of 0.35     | The same                            | The same                                                                     |
| Bumps of normal maps               | Full relief                         | Almost none, as they point elsewhere. That would need the sharp maps as well |
| Flicker of the floor, 0.1 and 0.35 | 0.44, 0.25                          | 0.69, 0.24                                                                   |
| Flicker with everything metal      | 0.57                                | 0.59                                                                         |

The flicker is the mean standard deviation of a pixel in a still view, in levels of 255. The rays do without the 32 MB
of the maps. But most surfaces of the game have normal maps, and few are smoother than 0.3, so the relief counts more
than the sharpness.

## Ambient occlusion

CORTAO, the screen space ambient occlusion of the Carbon Engine, adds the occlusion below the probe spacing. Its radius
is limited to 35 units, about half a metre, because the probes already contain everything beyond that. A larger radius
would darken the ambient light twice, by 10 % on average.

It is computed from the depth prepass. The first person model is drawn later and therefore counts as unoccluded.

The composite multiplies the diffuse light by a visibility that rises with the albedo, because light also bounces
between the occluder and the surface. CORTAO also returns the bent normal, the mean unoccluded direction. For
reflections, it and the visibility describe a cone of open directions, and the share of the specular lobe inside that
cone darkens the light of the probes, from harmonics and sharp maps alike. What the rays over the screen find is not
darkened: they start at the surface and meet the occluders themselves.

`LightOcclusion.hlsli` darkens the sun and all local lights with it as well, whether or not they have a shadow map. From
the bent normal and the visibility it derives a horizon around the surface, which is higher on the side away from the
bent normal, and a light fades out below it. This costs no extra pass. It is only a rough guess of where the occluders
are: in a test scene with known shadows, the mean error was 8 to 9 %, against 7 to 8 % without any shadow. Grass and the
first person model are left out. Screen Space Shadows works as without RTGI, and both multiply.

CORTAO takes 8 samples per pixel. The spatial filter removes the noise that temporal anti-aliasing alone would leave.
The files in `CORTAO` are Carbon Engine's and must stay unchanged apart from include paths.

## Forward shaders

Water, grass, particles, effects and the lighting shader include `Forward.hlsli`. `LightsForward()` tells whether there
are probes for a draw. Menus, the map and the game's own reflection passes keep the ambient light.

Effects, particles and the scattering in water use the light on a surface that faces up. Effects overlap each other, so
eight probes for every pixel of every layer would add up. `GatherVolumeCS` therefore looks up the light once per frame
for 32x20x32 cells between the camera and 160 m, and `AmbientLightFromAbove()` takes it from there with one filtered
sample. The slices of this volume grow in proportion to the distance: they are 0.1 m deep near the camera and 2 m deep
at 10 m. Cells behind the farthest visible surface get the light in front of it, so that light from the other side of a
wall does not leak through the filtering. The volume does not request probes. Where there are none, as in mid-air far
from the camera, it holds the ambient light. Transparent surfaces have normals of their own and read the probes
directly, for reflections the harmonics.

Forward shaders also read the rain shelter: the share of the probe's rays towards the rain that reach the sky. Surfaces
below a roof stay dry.
