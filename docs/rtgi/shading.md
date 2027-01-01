# Shading of ray hits

The light that leaves a hit towards the probe is

> emission + albedo x (sun + point lights + bounced light)

All rays of the probes take what is in the brackets from the [radiance cache](#radiance-cache), and `DirectLight` in
`Shading.hlsli` computes the sun and the lamps for it. Besides the cache, only these compute them: rays of reflections
that hit a character, a loose object or a place without a cell, and the debug views _Traced Scene: Lighting_, _Traced
Scene: With Characters_ and _Probes: Perfect Reflections_. With _Only Bounced_, each of these rays also adds the
directional light of an interior without shadows.

Only diffuse light is computed. A hit has no highlights and no reflections, except for the surface of water.

A probe stores the light of its rays twice: for diffuse light, and for [reflections](screen.md#reflections). The first
is made to light rooms well, by the two settings _Diffuse Colour Boost_ and [_Skylight Leaking_](#leaked-skylight). The
second is what the view would show at the hits, so that a reflection looks like the surface beside it. `ResolveRaysCS`
therefore adds up both.

_Diffuse Colour Boost_, 1 by default, raises the albedo to the power of 1 / boost. Dark colours gain the most, and no
colour exceeds 1. It applies to the diffuse light of the probes and to the rays of the cache. Surfaces on screen and in
reflections keep their colour.

## Shadows

At a hit, the sun and the lights that the game marks as shadow casters cast shadows. The shadows that Screen Space
Shadows gives other lights on screen are missing. Many shadow casters have no shadow map at the moment, as the game only
draws a few. A shadow ray costs as much as the ray itself, so the maps are used where they cover the hit. They already
contain casters outside the view.

| Light                                                              | Shadow                                      |
| ------------------------------------------------------------------ | ------------------------------------------- |
| Sun, inside one of the game's directional maps                     | Map                                         |
| Sun, elsewhere outdoors                                            | Ray                                         |
| Sun in interiors with sun shadows                                  | Ray, as the maps do not contain the windows |
| Lights with a map from Light Limit Fix or the game                 | Map, in interiors confirmed by a ray        |
| Shadow lights without a map, as far as they light the scene at all | Ray                                         |
| All other point lights                                             | None                                        |

Light Limit Fix leaves out shadow lights without a map, as they would shine through walls on screen. With its _Enable
Local Light Shadows_ only spot lights without a map are left out. A ray also serves the back of a light whose map covers
one half.

Most interiors have a directional light that the game draws without shadows, so it lights every surface from one side,
even in closed rooms. _Directional Light: Interiors_ sets where it applies:

| Choice                     | Surfaces on screen | Probe ray hits     |
| -------------------------- | ------------------ | ------------------ |
| As in the Game             | Lit                | Lit, no shadow     |
| Only Bounced (default)     | Not lit            | Lit, no shadow     |
| Only Bounced, With Shadows | Not lit            | Lit, shadow by ray |

Interiors where the game does have shadows for the light, as with Interior Sun, are not affected. With _Diffuse Light_
off, surfaces on screen always keep the game's directional and ambient light. With _Only Bounced_, what reflections show
is not lit by it either, unless _Diffuse Light_ is off. With _Only Bounced, With Shadows_, the light is part of the
cache, and reflections show it.

Terrain shadows, cloud shadows, height fog and the atmosphere also dim the sun, with the same functions as in the raster
shaders. Windows through which Interior Sun lets the sun in do not block shadow rays.

## Many lights

`LightGrid` divides the space around all lights into up to 32x32x16 cells and lists the lights that reach each one. A
cell of the [radiance cache](#radiance-cache) only evaluates the lights that are listed for its place.

The game limits some lights to rooms. As on screen, these do not reach objects in other rooms, as far as those rooms
have such lights themselves. Every instance in the BVH therefore stores the room above it in the scene graph.

An update of a cell adds the light of the sun and of all these lights. Of those that cast shadows it picks one, with a
probability equal to its share of their linear sum, and only looks up the shadow of that one: in a map where one covers
the place, else with a ray. If it is blocked, the update gets none of their light, only that of the lights without
shadows. On average this gives every light its own shadow, and an update never needs more than one, no matter how many
lights there are. The noise averages out over the updates of a cell, the many cells that the rays of a probe hit, and
the history of the probe.

In interiors a ray also confirms the light of a map. The game's maps leave out walls that cast no shadow, and light
through them would spread in the next room. A shadow ray ignores the front of surfaces within 40 units of its light, as
the light is inside the mesh of its lamp. It does not ignore their backs, so a wall right behind a lamp still blocks its
light.

Reusing light samples between frames and probes (ReSTIR) would gain little: the choice is already proportional to the
unshadowed contribution, and the cache and the probes already average over time.

## Radiance cache

Many rays hit the same surfaces: neighbouring probes see the same walls, and see them again in every update. The light
that arrives at these surfaces is therefore kept, and all rays read it. The cache is a port of the one in GI-1, from
AMD's Capsaicin, with its idea of a hash table instead of a grid: only places that rays hit take memory.

**Cells.** The hash of a position, a cell size and the side that the surface faces most, one of six, gives one of 16,384
buckets with 16 slots each. A slot stands for a tile of 2x2 cells. The table has to stay sparse, or its buckets fill up,
so it holds only 16 bytes per slot. The light itself is in a pool of 131,072 tiles, which are 524,288 cells. A slot
takes a tile from the pool when a ray first hits its place. Number and size of the cells are those of the World Cache in
Unreal Engine 5: 12.8 cm up to 5 m from the camera, and 2.5 to 5 % of the distance beyond, always doubling. A coarser
level holds the mean of the four cells of a tile. Rays that are shorter than a tile have tiles of their own, or light
from the other side of a thin wall would share the cell.

**Release.** A tile that no ray of a probe has hit for seven to eight seconds is released. When less than a sixteenth of
the pool is left, one to two seconds are enough. If all slots of a bucket are in use, the one that has waited longest
for a ray is released too, unless rays have hit all of them within the last one to two seconds. Each frame searches an
eighth of the buckets. Hits of probe rays that find no tile only get [leaked skylight](#leaked-skylight). Only the rays
of the probes take tiles, those of reflections and of the cache just read them. The largest still view measured used
about 42,000 tiles, and a camera that walked through Riverwood up to 113,000.

**Moving.** When the camera moves, the cells of a place change their size. A new cell therefore starts with the light of
the cell that is one size larger or smaller at the same place, if there is one. That light may be old, so it counts as
two samples at most.

**Update.** The cells are lit between the tracing of the probes' rays and the blending of their light, in the same
frame. A ray therefore brings light that its own hit has asked for. `PurgeCacheCS` releases tiles before the rays are
traced. Four passes then fill and read the cache:

1. `TraceProbesCS` finds the cell of each hit. If the cell has fewer than four samples or its last
   update was at least half a second ago, it is listed once.
2. `LightCacheCS` lights the listed cells. It adds the sun and the lamps with one shadow, as
   described above, and sends one ray in a random direction for the bounced light.
3. `UpdateCacheCS` averages the bounced light for the coarser level.
4. `ResolveRaysCS` multiplies the light of the cell by the colour of each hit and adds it to the ray.

A settled cell is lit again when a ray hits it and its last update was at least half a second ago. This limits the cost
per cell and second, whatever the frame rate is and however many rays hit it. Cells that rays hit less often are lit
less often.

**Blending.** One update is noisy, as it follows one ray and looks up one shadow. The light of lamps and sun keeps 37 %
after a quarter of a second, bounced light 37 % after two seconds. For bounced light that is as steady as the mean of 7
to 8 rays. 16 are wanted, so a cell reads the coarser level that has them behind it, usually the next one. It is
therefore half as sharp as the light of lamps and sun. Both fade faster while the time of day runs fast, see
[probes.md](probes.md#updates).

**What differs from GI-1.** GI-1 lights each hit in every frame with one lamp and averages up to 16 of these samples. It
has a denoiser behind it, and hardware that traces rays. Here all lamps count, and a cell is lit at most every half
second once it has settled. GI-1 stores the light that a surface sends out, by the direction of the ray, for shiny
materials. The hits here are matte, so a cell stores the light that arrives, and all rays share it.
[comparison-cache.md](comparison-cache.md) compares the cache with those of Unreal Engine 5.

**Sharpness.** The edge of a shadow in the cache is as wide as a cell, which is 1.4 to 2.9 degrees seen from a camera
more than 2.5 m away. The diffuse light of a probe averages much larger areas. Reflections that a ray finds would show
the cells, but each ray reads the cache at a random place within the size of a cell, and the blur smooths that. Where
the screen shows what is reflected, its light comes from there, with shadows as sharp as on screen.

## Bounces

The ray that a cell sends out for its bounced light ends at another surface, whose light is in the cache too. That light
already contains earlier bounces, so every update carries the light one bounce further, without a fixed end. _Multiple
Bounces_ switches this off. The albedo is limited to 0.9 so that the sum converges. If the other cell has had no update
for more than a second, because only rays of other cells hit it and none of a probe does, the ray looks up the lamps
itself. If there is no cell at all, [leaked skylight](#leaked-skylight) stands in for its bounced light.

The light in linear units, compared with paths of five bounces that use neither the cache nor the probes:

| View                                       | A probe over paths from the probe | Light on screen over paths from the surface | The same with ambient occlusion |
| ------------------------------------------ | --------------------------------- | ------------------------------------------- | ------------------------------- |
| Dragonsreach                               | 96 %                              | 104 %                                       | 97 %                            |
| The Bannered Mare                          | 97 %                              | 104 %                                       | 96 %                            |
| Jorrvaskr                                  | 102 %                             | 113 %                                       | 104 %                           |
| Whiterun, behind the gate                  | 96 %                              | 102 %                                       | 95 %                            |
| Riverwood                                  | 95 %                              | 104 %                                       | 97 %                            |
| Floor of a shop in Whiterun, from close up | 100 %                             | 94 %                                        | 94 %                            |

The first column tests the cache and what the probes store, the second also the interpolation between them. It is above
100 % where many small things are close to the surfaces. The probes do not show these but leave them to [ambient
occlusion](screen.md#ambient-occlusion). The paths from the surface also meet characters and loose objects, which the
probes do not see.

### Leaked skylight

The game lights every surface from all sides, no matter what surrounds it. RTGI leaves this ambient light out, except
where rays leave the loaded cells. Places without any light of their own are then black. _Skylight Leaking_, 0 by
default, adds a share of it to every ray of a probe, as if walls let some through. In interiors it is the ambient light
of the room, as there is no sky.

The idea and the formula are those of Lumen. The light is that of the ray's direction, multiplied by the share and by
the length of the ray over 10 m, at most 1. A probe near a wall therefore gets less from that side, which keeps corners
dark. The hit's own colour has no influence. It is part of what the rays of cells bring, so leaked light also bounces.
What a ray brings for reflections is without it, as the view would not show it either.

## Water

Water has the normal of the triangle that the ray passed through, on the side that faces up in the mesh's own space, and
only that side is hit. The albedo of a hit below water blends towards the water's colour with depth. With _Multiple
Bounces_ on, the surface of the water also reflects the probes' light, weighted by its Fresnel term.

## Fog

`Fogged` dims the light of a hit and adds the light of the air between the hit and the probe, so that a surface looks
the same to a ray as on screen. Where the air comes from depends on what the screen uses:

- **With Physical Sky**, the fog and the haze come from the small volume of _Atmosphere and Fog_ that is made for the
  game's cube map in every frame. It reaches in all directions, has the light of the sky, and clouds and terrain cast
  their shadows into it. Without these shadows, the fog of the rays would glow in the sun on a dull day. The volume
  starts at the camera, so a ray from elsewhere gets the air that the camera would see in its direction over the same
  distance. If it starts much higher or lower than the camera, its height fog is off.
- **Without it**, rays use the formulas and the constants of the game's fog pass and of Exponential Height Fog, with the
  length of the ray in place of the depth, and the colour of Image Based Lighting. The volumetric fog only exists inside
  the view, so rays use the analytic part over their whole length. The shadow of clouds and terrain in the middle of the
  ray dims the sunlight in it.

Roofs do not keep the light of the sky out of this air, unlike the fog on screen, see [Light in the
air](screen.md#light-in-the-air).

Rays that reach the sky get no fog, as in the game.

Reflections that find something on screen give it the fog between it and the reflecting surface in the same way.

Distant land comes from the game's cube map, which has no fog pass either. `Lighting.hlsl` and `DistantTree.hlsl` apply
the fog while they draw into it. `GameFog.hlsli` has the formula for shaders that do not get the game's fog constants.
`State` passes these to all shaders with the shared data.

## Colour spaces

The light in the probes is always linear. The irradiance map stores its fifth root, so that blending is perceptually
even. The two lighting modes differ in how lights are added:

- **Linear Lighting:** lights add up in linear space. Nothing needs converting.
- **Vanilla:** the game adds lights in gamma space (1.6) and shows the sum. A cell does the same and converts the sum to
  linear light, so that it is about as bright as the same surface on screen. The surface's own colour and glow come
  after that and are added as linear light. Two lights together then give more linear light than the sum of both alone.
  Lights that cast shadows divide this excess by their linear light. It is exact while all of them or none are blocked.
  If only some are, the others keep a part of it, which makes the hit too bright: by half where one of two equally
  strong lights is blocked, and by less the more they differ.

`ColorManagement::SceneToLinear` and `LinearToScene` convert between the two and do nothing with Linear Lighting. Code
that adds probe light to a colour of the game must use these, or `ColorManagement::SceneColor::ScaleAndAddLinear`.
