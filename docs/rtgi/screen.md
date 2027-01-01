# From probes to pixels

The probes give surfaces diffuse light and reflections. Each has a setting that turns it off, and so has the occlusion:

| Setting           | Off                                                                                                                                                                                                                                         |
| ----------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Diffuse Light     | The game's ambient light, ambient occlusion and directional light in interiors return. The probes still update for reflections                                                                                                              |
| Ambient Occlusion | There is none, not even that of the game                                                                                                                                                                                                    |
| Reflections       | Water that the game draws with reflections uses its cube map under the open sky and the ambient light elsewhere, other water its fixed colour. The game's screen space reflections stay on the former. Shiny surfaces use the ambient light |

With _Diffuse Light_ and _Reflections_ off the scene is dropped and nothing is traced. Switching one back on then loads
the scene again, which takes a few seconds. Image based lighting gives way to the probes, so it returns with Diffuse
Light off.

## Diffuse light

`GatherPixelsCS` blends the eight probes around the surface for every pixel, towards the pixel's normal, turned by the
[ambient occlusion](#ambient-occlusion), and away from it. The square root of the light changes about linearly with the
direction, so these two also give the light of leaves, which comes through their back in part, and that for the longer
normal of the occlusion.

Two cheaper ways were tried. Both save about 0.04 ms at 1280x720 pixels, and both flicker on trees, where neighbouring
pixels show leaves of different depth and direction. The errors are those in Riverwood against the blend for every
pixel, which itself changes by 1.9 % from picture to picture:

| Method                                                                       | Mean error | Largest 1 % |
| ---------------------------------------------------------------------------- | ---------- | ----------- |
| One or two pixels per 8x8, the others filled in by their distance and normal | 5.2 %      | 48 %        |
| One of the eight probes per pixel, picked at random by its weight            | 4.6 %      | 44 %        |

### Weight of a probe

| Factor     | Purpose                                                                                 |
| ---------- | --------------------------------------------------------------------------------------- |
| Trilinear  | Continuous light between grid points                                                    |
| Facing     | Probes behind the surface count less                                                    |
| Visibility | Chebyshev's inequality with the stored distances keeps light from leaking through walls |
| Openness   | Probes that see back faces count less                                                   |

Reflections weigh the probes in the same way. The lookup position is offset along the normal and towards the camera, by
_Normal Bias_ and _View Bias_, so that a surface does not shadow itself. They double from grid to grid, like the
spacing. The normal is that of the normal map. The flat normal of the drawn triangle, derived from the depth, gives the
same or larger errors.

A probe is only missing if the pool is full, or if more than 8192 were requested in one frame. If such probes make up
more than three quarters of a cell, the light around the camera fills in for the rest, from the [far
field](probes.md#far-field). Else the others of the cell take over. Beyond the grids and in places without any probe of
use it is the ambient light: that of image based lighting if it is on and there is a sky, else the game's. The share of
probes inside geometry goes to the others of the cell, because a probe inside a wall says nothing about the light in the
room.

## Reflections

A reflection comes from one of these:

1. **The screen**, for water and for surfaces up to a roughness of 0.6. It has every detail.
2. **A ray into the scene of the probes**, for the same surfaces, where the screen does not show what is reflected. Only
   these rays also meet [characters and loose objects](scene.md#top-level-trees). The radiance cache gives the light of
   what it hits, except for those: they are lit directly and by the probes around them.
3. **The [harmonics](probes.md#harmonics)** of the probes, for all rougher surfaces.

The first two are blurred over the screen by the roughness of the surface. Up to a roughness of 0.5 they give the whole
reflection, and at 0.6 none. In between both parts mix. The deferred composite adds the part of the harmonics, and
leaves the rest to the passes below. All parts are multiplied by the material's reflectance over the lobe (split sum
approximation).

The harmonics are read in the direction of the reflection, as if everything were far away. Correcting that by the
distances that the probes store bent the picture around edges, as neighbouring probes disagree about them.

The probes leave out the light of the sky and only know how much of it is visible. Its colour comes from a cube map,
whose mips are filtered for different roughnesses. One face is renewed per frame. This keeps the sky sharp and lets it
follow the weather within a few frames, while walls still block it.

### Reflections on screen

These passes run after the deferred composite for the surfaces in the G-buffer, and again for [water](#water), with
`WATER` defined and without the blur:

1. `SelectReflectionsCS` lists the tiles of 8x8 pixels with such surfaces, their areas of 4x4 pixels, and the pixels that
   send a ray. Without any, the passes below do nothing.
2. `ReflectionDepthCS` stores the nearest depth of ever larger squares of pixels, up to 16x16.
3. `FollowReflectionsCS` follows the rays over the screen, one per area, and lists the tiles where that is not certain.
4. `TraceReflectionsCS` follows one ray per listed tile into the scene.
5. `FillReflectionsCS` gives its light to the areas, as far as the screen had none.
6. `BlurReflectionsCS` spreads the light over the part of the screen that the lobe covers, along the rows and then along the
   columns, and blends it with the last frames.
7. `UpscaleReflectionsCS` gives each pixel its light and adds it to the picture.

**One image of a mirror.** Rays in random directions within the lobe would need a denoiser. Here each ray is that of a
perfect mirror, so that all rays together show a clean image of the surroundings. The blur makes it as rough as the
material. This needs only one ray per area.

**Normal of the reflector.** It is the mean of the normals on screen over the pixels of the surface in the area, blended
with those of the areas around it that face nearly the same way. The rays then turn smoothly over round things and
coarse normal maps. The depth gives a flat normal for each triangle, which showed their borders in every reflection. At
edges it is wrong, as the pixel beside belongs to something else, and drew bright outlines of sky around objects. It
only tells on which side of the surface a ray starts, and at edges only if it agrees with the normals on screen.

**Two layers.** An area can contain several surfaces, such as the leg of a table and the floor behind it. The two
nearest each have a ray in every frame. Further ones have none and take what the areas around them have: a ray that
jumps between several surfaces makes all of them flicker. Most areas have one surface only, and the blur skips the layer
without a ray: the textures still hold what an earlier frame has left there. The pixels of a surface take turns, but
only those with a flat surrounding if it has any in the area. Without temporal antialiasing it is always the same pixel.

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
| It runs along the view and stays in the pixel that it starts from     | To 0 from 4 pixels to 1                                 |

A ray that passes behind something goes on, as what it meets further on is the best guess on screen.

The colour on screen lacks two things at that time, and both come from the last frame. Fire and other effects are in a
picture that the game keeps for its own reflections. It is moved with the camera and scaled by the game's
`fAlphaWeight`. The reflections of other smooth surfaces are in the history of the blur, so metal in a reflection shows
its own reflection, and two mirrors show each other. If that surface was not on screen, the harmonics stand in. Water is
not drawn yet, so smooth surfaces show the ground below it.

A ray that leaves the scene on screen shows the sky, or indoors the ambient light. The ray also stores the distance of
what it has found, which the blur needs.

### Rays into the scene

The four areas of a tile share one ray, for each of its two layers. Of the areas that need it, another one sends it in
every frame. It starts where the ray over the screen has last been certain, and meets the scene of the probes together
with characters and loose objects. Scenery is lit like the hits of the probes: the light comes from the cell of the
[radiance cache](shading.md#radiance-cache) there, at a random place within the size of the cell, which hides the
borders of the cells after the blur. Characters, loose objects and hits without a cell are lit directly, and the probes
give their bounced light. A ray that stays in its pixel on screen is not known to be free anywhere, so it starts at the
surface.

An area blends the rays of the four nearest tiles that hit from the same plane, by their distance. What the screen has
found counts by how certain it is, and the ray fills the rest.

The pass waits for its slowest ray, so fewer rays help little, and shorter ones, a limit on their steps, or no light for
hits without a cell each save at most 0.04 ms.

### Blur

The width of the lobe on screen follows from the roughness, the distance to what is reflected and the distance to the
camera, so a reflection is sharp where an object touches the floor. `BlurReflectionsCS` takes up to 12 areas to each
side. If the lobe is wider, it leaves some out, the more the further away, and others in each frame. Each sample then
counts for all areas that it stands for. The area itself is no exception, or horizontal and vertical lines would remain
that only one of the two runs has blurred. A sample also counts by how far the point that its ray has hit is from the
middle of the lobe, with the shape of a GGX lobe, which has long tails. Only areas on the same plane that face nearly
the same way count. Seen at an angle, the lobe is longer in the plane of the reflection. The blur always has a width of
at least 0.9 areas, which hides their grid.

**History.** The result is blended with the last frames, of which 37 % remain after 0.8 s. The history is looked up
where the mirror image was, which moves differently from the surface that shows it, or else where the surface was. What
moves by itself, such as a character or the weapon in first person, takes its history along. The lookup uses a sharp
filter, as a moving camera would otherwise blur the history more in every frame.

A second, much shorter history of 0.1 s limits the first one, so that reflections follow real changes. The limit is as
wide as the light usually changes at that place, or the single rays would count as changes. A ray that hits something
small and very bright cannot raise the light of its area to more than four times in one frame. If the next rays see it
as well, the light rises within a few frames.

### Normal maps

The blurred image has one value per area, without the detail of the normal map within it. `UpscaleReflectionsCS` blends
the four areas around the pixel that are on its plane, their light and the normals of their reflectors. If the pixel
faces elsewhere, it looks the image up at the place where that reflector shows what the pixel reflects. It reads nine
areas there and blends them smoothly, as linear weights of four would show their grid. If that is not on the same
surface, the bump shows the light of its own place. The same happens over the last 32 pixels past the edge of the
screen: what the edge shows would else be smeared over all bumps that look further out. A pixel without any area on its
plane gets the light of the harmonics.

Some normals point the reflection into the surface itself. That of a puddle does so on a wall, as wetness makes it point
up. There is no ray for that, and one along the wall finds the sky, which drew bright patches and bands on wet walls and
roofs. The deeper the reflection points into the surface, the more it shows the light of the surface itself.
`FollowReflectionsCS` decides this for the normal that sends the ray, from 0.1 to 0.3 as the sine of the angle, and
`UpscaleReflectionsCS` for the normal map of each pixel, from 0.3 to 1.

The game squeezes the depth of the first person model, so the depth does not tell its shape. The normals on screen stand
in for that everywhere.

With _Physical Sky_ and without _Atmosphere and Fog_, the deferred composite has already laid haze and clouds over the
picture. `UpscaleReflectionsCS` therefore dims what it adds by the same share.

### Water

The passes for water are the same up to `FillReflectionsCS`, but there is no blur, as water is smooth. They run before
the game's own reflection pass, which its low preset turns off. RTGI turns the pass on while there is water that
reflects. The game's own reflections are skipped on all water that these passes cover. The rays start 0.5 units above
the water, and one pixel of each area with water sends one. It is the same pixel in every frame, and rays into the scene
always come from the same area of a tile: water has neither the blur nor the history that average turns, so it would
flicker. What the screen shows below other water does not count.

Water has a deferred composite of its own, with and without RTGI. The game draws it after the opaque scene, into a
picture without anything else, which it then blends into the scene with the history of its water antialiasing.
`Water.hlsl` leaves the reflection out of that picture and writes three things to a second target instead: the direction
that the waves reflect, the share that the light from there has in the finished colour, and whether the water shows the
game's cube map. The finished colour is linear in the reflection through every step after it, from the refraction to the
fog, so the share is the product of these steps. In gamma space this is only close to true behind clouds and beyond the
far plane. Just before the game blends the picture into the scene, `WaterCompositeCS` adds the reflection of all water
at once: from the rays, or else the harmonics, and the sky. Without RTGI it only adds the game's cube map, and what the
game's own reflection pass has found on screen is already in the picture. Without temporal antialiasing the game draws
water straight into the scene, and the same pass runs after it. Water drawn as distant land keeps its reflection in
`Water.hlsl`, which reads the harmonics. So does water in other views, such as the game's cube map and the map, with the
[far field](probes.md#far-field) instead.

The rays treat water as flat, as the waves are only known once the water is drawn. The composite therefore looks up the
ray that flat water would have in the place that the wave points at. It finds that place from the direction of the wave
and the length of the rays around the pixel. As far as that is past the edge of the water or of the screen, the light at
the pixel itself stands in, without a visible step. Water without a ray nearby uses the harmonics.

The rays and the probes tell how much of the sky is covered, and the light of what covers it. The rest is the game's
cube map, which has the sky and distant land. The composite samples it for each pixel, unfiltered and in the direction
that the wave's normal gives, so the sky stays sharp. The map has 256 pixels per side, as a hook limits it: the game
would draw a larger one, which only costs more. Water that the game draws without its cube map gets the filtered map of
the sky instead, or the ambient light where there is no sky.

Water can have any angle: streams follow stairs, and mods place tilted planes. `Water.hlsl` takes the normal of the
surface from its position on screen, and tilts the finished waves with it, so all wave textures and flow maps stay as
they are for level water. The water mask, which the game draws before its reflection pass, stores that normal next to
the mask. The rays and the game's reflection pass read it there. Without water in the loaded cells, none of these passes
run.

## Ambient occlusion

CORTAO, the screen space ambient occlusion of the Carbon Engine, adds the occlusion below the probe spacing. It reaches
as far as the probes around the surface are apart: 1 m in the finest grid and twice as far in each of the next, with a
blend where two grids meet. Things smaller than that, such as a table, fall between the probes. Close to the camera, the
height of the screen limits the reach.

It is computed from the depth prepass, which already has the first person model. Leaves get 70 % of the occlusion: they
are partly transparent, and their gaps are missing from the occluders. The vertex colours of many meshes already contain
occlusion, so there only what the screen shows beyond that is added.

The composite multiplies the diffuse light by a visibility that rises with the albedo, because light also bounces
between the occluder and the surface. CORTAO also returns the bent normal, the mean unoccluded direction. The diffuse
light of the probes is read in that direction, as far as the surface is occluded. For reflections, it and the visibility
describe a cone of open directions, and the share of the specular lobe inside that cone darkens the light of the
harmonics. What rays find is not darkened: they start at the surface and meet the occluders themselves.

Most lamps have no shadow map, and neither has the sun in most interiors. `LightOcclusion.hlsli` darkens these lights
with it as well. From the bent normal and the visibility it derives a horizon around the surface, which is higher on the
side away from the bent normal, and a light fades out below it. This costs no extra pass. It is only a rough guess of
where the occluders are, and it also takes light where nothing blocks it, so lights with a shadow map are left alone.
Grass and hair are left out. Screen Space Shadows works as without RTGI, and both multiply.

The result is close to paths traced from the surface, see [Bounces](shading.md#bounces), but too dark in the deepest
corners. By the visibility that CORTAO finds, in five places indoors and outdoors:

| Visibility | Share of the picture | Light of the probes over paths | The same with the occlusion |
| ---------- | -------------------- | ------------------------------ | --------------------------- |
| Below 0.4  | 1 to 4 %             | 125 to 192 %                   | 26 to 55 %                  |
| 0.4 to 0.6 | 3 to 6 %             | 119 to 158 %                   | 61 to 90 %                  |
| 0.6 to 0.8 | 6 to 12 %            | 115 to 123 %                   | 81 to 91 %                  |
| Above 0.8  | 82 to 87 %           | 98 to 111 %                    | 97 to 108 %                 |

CORTAO takes 8 samples per pixel. The spatial filter removes the noise that temporal anti-aliasing alone would leave.
The files in `CORTAO` are Carbon Engine's and must stay unchanged apart from include paths.

## Forward shaders

Water, grass, particles, effects and the lighting shader include `Forward.hlsli`. The probes only light the world, and
only if the camera is within 8 m of the one that the grids follow, which those of menus may not be. `LightsForward()`
tells whether there are probes for a draw. Menus, the map and the game's own reflection passes keep the ambient light.

Effects, particles and the scattering in water use the light on a surface that faces up. Effects overlap each other, so
eight probes for every pixel of every layer would add up. `GatherVolumeCS` therefore looks up the light once per frame
for 32x20x32 cells between the camera and 160 m, and `AmbientLightFromAbove()` takes it from there with one filtered
sample. The slices of this volume grow in proportion to the distance: they are 0.1 m deep near the camera and 2 m deep
at 10 m. Cells behind the farthest visible surface get the light in front of it, so that light from the other side of a
wall does not leak through the filtering. The volume does not request probes. Where there are none, it holds the light
around the camera, and beyond the grids the ambient light. Transparent surfaces have normals of their own and read the
probes directly, for reflections the harmonics.

Forward shaders also read the rain shelter: the share of the probe's rays towards the rain that reach the sky. Surfaces
below a roof stay dry.

### Light in the air

The volume also holds the share of the sky that each cell sees, from the harmonics. The volumetric fog of _Atmosphere
and Fog_ and of _Exponential Height Fog_ multiplies the light of the sky and of lightning with it, so that the air in a
house or below a roof does not glow. The fog is calculated before the volume of the frame, so it reads that of the last
one. `LightVolume.hlsli` has the lookup for both. Air without probes around it, such as that over a valley, counts as
below the open sky.

The harmonics also tell how open the sky is around the direction of the sun. Leaves of True PBR let light through where
the shadow map has a shadow, as a canopy would, but not more than this share (`SkyAround` in `Forward.hlsli`). Otherwise
plants in the shade of a house or a mountain would glow.
