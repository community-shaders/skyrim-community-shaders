# Comparison with stock DDGI

The probes follow dynamic diffuse global illumination (DDGI). This document compares them with NVIDIA's own
implementation, the RTXGI DDGI SDK 1.3 with its test application, called _stock_ below. Sizes and distances that the SDK
leaves open are those of the application's Sponza scene. Where the SDK leaves a method to the application, the papers behind
it are named:

- Majercik et al., _Dynamic Diffuse Global Illumination with Ray-Traced Irradiance Fields_, JCGT 2019
- Majercik et al., _Scaling Probe-Based Real-Time Dynamic Global Illumination for Production_, JCGT 2021

The rule is to do what stock does. Every difference needs a reason, given in the last column. _Same_ means that the method and
the numbers are the same. This implementation is independent: no code was taken from the SDK.

Two facts about this renderer explain many of the differences:

- **Direct3D 11 without ray tracing hardware.** A ray costs many times more than with the hardware that the SDK requires, so
  there are far fewer per frame. Stock traces every active probe in every frame.
- **An open world.** The grid covers 300 x 300 x 256 m, which are 2.9 million grid points.

## Volume

| Aspect | Stock | RTGI | Reason for the difference |
| --- | --- | --- | --- |
| Spacing | 2 to 3 m recommended | 2 m | Same |
| Number of volumes | One or more, chosen by the application. The 2021 paper nests volumes of growing spacing around the camera | One | The grid covers everything that is loaded at 2 m, so coarser volumes would add nothing. A finer one would hide errors instead of removing them |
| Storage | Every grid point has a probe | A pool of 16384 probes, placed where they are needed. In wide views it is full, and rays read the ambient light where a probe is missing | Stock's two maps would take 3.7 GB for all grid points, most of which are in mid-air or below the ground |
| Following a camera | Optional. The volume scrolls by whole planes, which are cleared | Horizontally the grid moves by whole cells of the game. Vertically it is centred on the camera again once that is more than 16 points off. Probes that leave it return to the pool | The game loads and unloads whole cells, and nothing is traced beyond them. Vertically the grid reaches 128 m up and down, so moving it in steps changes nothing near the camera, and no probes at its edge come and go on a slope |
| Edge | Full weight inside, falls to 0 within one spacing outside | Falls to 0 over the last four grid cells inside | Outdoors nothing is loaded beyond the sides, so probes there see too little. At the other edges it only hides the change to the ambient light |
| Outside, no probe | Black, or an ambient light of the application | The game's ambient light, or that of image based lighting | Same, with an ambient light |
| Work of the CPU | Constants of the frame. Reads back the optional variability | Constants of the frame. Reads back statistics if they are shown or logged | Same |

## Rays

| Aspect | Stock | RTGI | Reason for the difference |
| --- | --- | --- | --- |
| Rays per probe and update | 256 by default | 256 | Same |
| Fixed rays | 32, without light, only for relocation and classification | 32 | Same |
| Directions | Spherical Fibonacci points, turned by a random rotation per update | The same, sorted so that rays traced together are close | Only the order. Similar rays visit the same nodes, which matters without ray tracing hardware |
| Probes updated | All active ones in every frame | On average up to 2880 per second and 96 per frame, nearby and visible ones most often. New and moved probes have twice that on top | Hundreds of times fewer rays are affordable with a full pool. Probes that nobody sees can wait |
| Stored light of a ray | 10 bits per colour channel. A channel brighter than 1 is stored as 1 | 10 bits per colour channel, as fifth root. The brightest value is 32 | Same size. Sunlit ground and fires are brighter than 1 in this game, and cutting them off would lose bounced light and change its colour |
| Misses | One constant sky colour | The game's ambient light of the direction, or that of image based lighting | The sky differs by direction, weather and time |
| Back faces | Left out of the light, distance shortened to 20 % | The same | Same |
| Two-sided and leafy meshes | Not distinguished, so their backs count as the inside of a wall | Their back faces are lit like front faces | They have no inside. Probes next to tents and trees would switch off, and those behind a wall would take over |
| Alpha test | Texture sample at the hit, at a coarse mip level | Hit with the probability of the coverage baked per triangle | Direct3D 11 shaders cannot pick any texture of the scene at a hit |
| Material at a hit | Colour and normal map, at half of their mip levels | Four baked samples per triangle | As above. Both are blurred on purpose, as a probe averages many hits |
| Reflectance at a hit | That of the material | Raised by _Diffuse Colour Boost_, 1.5 by default | A setting for the look. The game's rooms are lit for an ambient light that ignores walls, so few lamps stand in them. 1 turns it off |
| Lights at a hit | All, with one shadow ray each. The sample scenes have at most one light of each kind | All but lightning. The sun and the game's shadow lights cast shadows, and one of them per hit is checked, picked by its share | The other lights cast none in the game either. On screen, Screen Space Shadows shadows the two strongest of them per pixel, which needs the depth buffer. A shadow ray costs as much as the ray itself, and averaged over the rays of a probe one is enough |
| Reach of a light | Its radius | Its radius, and the rooms that the game limits it to | As on screen. Such a light would otherwise shine through the walls of its room, as it often casts no shadow |
| Source of shadows | Rays | The game's shadow maps, else a ray | A lookup costs a fraction of a ray. In interiors a ray confirms the light of a map, as the maps miss some walls |
| Directional light of interiors | Traced like the sun | No shadow by default, a setting adds one. Traced where Interior Sun gives it shadows | The game draws it without shadows, as a second ambient light |
| Ambient light at hits | None | The game's, in interiors. Settings change its share | Interiors are lit for it and would be far darker than intended |
| Light of earlier bounces | Read from the probes of the last update, reflectance limited to 0.9 | The same | Same |
| Emissive surfaces | Do not light the probes | Added as light, multiplied by the surface colour except for True PBR | As the game draws it. Fires and windows must light a room without a lamp near them |
| Moving geometry | Whatever is in the acceleration structure | Moving scenery yes, characters and loose objects no | They cover few rays and change every frame, which would make probes flicker. Reflections trace them |

## Updates

Stock blends in every frame, so its numbers hold for one frame. Here a probe is updated once per second at most, see
[Updates](probes.md#updates), and a new one more often. For the light the numbers are the same, but count per 1/60 s of the
time that has passed since the last update: light follows a change as fast as with stock at 60 frames per second, at any
frame rate and any time between updates.

| Aspect | Stock | RTGI | Reason for the difference |
| --- | --- | --- | --- |
| Irradiance map | 6x6 texels with a border of one, octahedral. 8x8 in the 2021 paper | 6x6 texels with a border of one | Same as the sample scene |
| Distance map | 14x14 texels with a border of one, mean and mean square, two half floats. 16x16 in the 2021 paper | 14x14 texels with a border of one, two half floats | Same as the sample scene |
| Weight of a ray | Cosine, for distances to the power of 50 | The same | Same |
| Largest distance | 1.5 times the diagonal of a cell | The same | Same |
| Irradiance format | 10 bits per channel, fifth root. Floats are offered for light above 1 | 10 bits per channel, fifth root, divided by 32 first | Holds light above 1 at half the size of half floats, see _Stored light of a ray_ |
| History kept | 97 % per update | 97 % per 1/60 s, so 16 % after a second | Same speed |
| Speed of reflections | No reflections in the SDK | Like the light, but a texel changes the less, the fewer rays reached it. On average 28 % are left after a second | A lobe catches half a ray per update on average. Replacing a texel with that would be noise |
| First updates | The first one replaces an empty texel | The same. If updates follow each other quickly, the next ones are averaged with equal weights | The first one alone is noisy and would stay visible |
| History of the distances | Same as the light | Five times as long, and at least 80 % per update | Few rays reach a texel of this map. Keeping 16 % of it per update would leave noise in the visibility |
| Large darkening | 75 points less history if a channel falls by more than 0.25 | The same, per 1/60 s | Same speed. After a second no history is left |
| Sudden brightening | A quarter of the change if the luminance rises by more than 0.10 | The same, per 1/60 s | Same speed |
| Loss of light in 10 bits | Light is multiplied by 1.0989 when it is read. A step towards darkness is at least 1/1024 | Values are rounded up or down at random | Correct on average, so nothing needs to be made up for. Also works for the reflection maps |
| Probe that sees back faces | The irradiance is not written if more than 10 % of the rays hit one. The distances are | Written as long as the probe is active. Its weight falls with their share, to almost 0 at 25 %. Above that it is inactive | Pool slots are reused, so an unwritten map would show another place. The falling weight has no visible edge |
| Converged volumes | Can be paused by the application, off by default | Not offered | Same as the default. Time of day and weather change the light all the time |
| Sudden change of all light | Left to the application. The 2021 paper halves the history for 10 frames after a large change, and lowers it by 15 % for 4 frames after a small one | All probes drop their light and are traced as soon as possible | Waiting and sleeping skip hours, so nothing of the old light is right. With updates a second apart, a lower history for some frames would reach few probes |

## Placement

| Aspect | Stock | RTGI | Reason for the difference |
| --- | --- | --- | --- |
| Inside geometry | More than 25 % of the fixed rays see back faces | The same | Same |
| Way out of geometry | Through the nearest back face and half the surface distance further | The same | Same |
| Too close to a surface | Up to one unit towards the farthest surface, if that is on the other side | Straight away from the nearest, to the middle of the gap at most | Every step costs a whole update of 256 rays, so one step should be enough. The way to the farthest surface may cross a wall that no ray has hit |
| Enough room | Back towards the grid point | The same | Same |
| Surface distance | 1 unit by default, 0.3 m in Sponza | 0.3 m | Same as the sample scene |
| Largest move | 45 % of the spacing. Longer moves are rejected | 45 %. Moves away from a surface are shortened to it | A shorter move is better than none |
| Light of a moved probe | Kept, and replaced at the normal speed | Dropped. The probe is traced again in the next frame | The old light belongs to another place, and at one update per second it would show for longer |
| Endless moves | Not prevented. In the 2021 paper a probe only moves when it is placed, in five rounds | Not prevented, but after 15 moves in a row a probe only moves in its regular updates | A moved probe is traced again in the next frame, so endless moves would cost rays in every frame |
| Inactive probes | Inside geometry, or no surface within one cell | The same, but active in mid-air in places without a sky | Characters, smoke and effects between floor and ceiling need light. Outdoors the ambient light is right for them |
| Waking up | Inactive probes keep tracing their fixed rays. When they wake up, the light from before is still there | The same rays, but the old light is dropped, and the probe fades in like a new one | The light may be minutes old |
| Frequency | Off by default. The sample scenes move and switch probes with every update | With every update | Same as the sample scenes |

## Reading the probes

| Aspect | Stock | RTGI | Reason for the difference |
| --- | --- | --- | --- |
| Offset of the lookup | 0.1 along the normal, 0.1 towards the camera. 0.1 and 0.3 m in Sponza | 0.1 and 0.3 m | Same as the sample scene |
| Trilinear weights | From the offset position, at least 0.001 per axis | The same | Same |
| Visibility | Chebyshev's inequality, cubed, at least 0.05 | The same | Same |
| Small weights | Below 0.2: cubed and divided by 0.04 | The same | Same |
| Probes behind the surface | ((cosine + 1) / 2) squared + 0.2 | The same | Same |
| Normal | Geometric normal | Normal of the normal map | The G-buffer has no other. A normal from the depth gave the same or larger errors |
| Mixing | As square roots | The same | Same |
| New probes | Read at once. Until their first update they are black, but count little, as their distances are 0. Then they count in full | Count once they have light, and fade in within half a second. The ambient light fills in | They appear while the camera moves and would pop, or darken places without other probes |
| Parallax | None | Each texel of the irradiance map also has a gradient, see [Distance from the probe](screen.md#distance-from-the-probe). Reflections find the point that the ray hits from the stored distances | Between a dark wall and a bright opening, such as at the Whiterun gate, a grid of 2 m alone has a mean error of about 20 of 255 levels. A finer grid would cost more probes. Reflections would show their surroundings displaced |
| Resolution | Every pixel | Up to two pixels per 8x8 block, then upscaled. Pixels that no sample fits and forward surfaces gather directly. Effects, particles and water read a volume of 32x20x32 cells | Half the time, with a difference of about 1 of 255 levels indoors. Layers of smoke would repeat the lookup |
| Reflections | None in the SDK. The 2021 paper traces the first bounce and uses the irradiance for later ones | A radiance map per probe with three widths of the lobe, and the irradiance for the roughest surfaces | They replace the game's cube maps. Rays per pixel would cost more than the whole budget |
| Ambient occlusion | Ray traced, applied to all light | In screen space, applied to indirect light | Rays per pixel are too expensive. In a test, shadowing direct lights with the bent normal gave larger errors than no shadow |

## Memory

| Data | Stock, per probe | RTGI, per probe | Total for 16384 probes |
| --- | --- | --- | --- |
| Rays | 2 KB | none | 0.6 MB for one frame |
| Irradiance | 256 B | 256 B | 4 MB |
| Gradient of the light, for the parallax | none | 256 B | 4 MB |
| Distance | 1 KB | 1 KB | 16 MB |
| Reflections | none | 8 KB | 126 MB |
| Offset, state, schedule | 8 or 16 B | 48 B | 0.8 MB |
| Table of grid points | none | none | 11 MB |
