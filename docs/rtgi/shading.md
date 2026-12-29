# Shading of ray hits

The light that leaves a hit towards the probe is

> emission + albedo x (sun + point lights + bounced light)

The hits of probe rays take what is in the brackets from the [radiance cache](#radiance-cache). `DirectLight` in
`Shading.hlsli` computes the sun and the lamps for the cache, and `ShadeHit` does it for each hit of a reflection.

Only diffuse light is computed. A hit has no highlights and no reflections, except for the surface of water.

_Diffuse Colour Boost_, 1.5 by default, raises the albedo to the power of 1 / boost. Dark colours gain the most, and no
colour exceeds 1. It only applies to the hits of probe rays and of the cache's own rays, so surfaces on screen keep
their colour. The hits of [traced reflections](screen.md#traced-reflections) keep theirs too, and get the directional
light of surfaces on screen. Reflections from the probes are boosted.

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

Light Limit Fix leaves out shadow lights without a map, as they would shine through walls on screen. With its _Enable Local
Light Shadows_ only spot lights without a map are left out. A ray also serves the back of a light whose map covers one half.

Most interiors have a directional light that the game draws without shadows, so it lights every surface from one side, even
in closed rooms. _Directional Light: Interiors_ sets where it applies:

| Choice                     | Surfaces on screen | Probe ray hits     |
| -------------------------- | ------------------ | ------------------ |
| As in the Game             | Lit                | Lit, no shadow     |
| Only Bounced (default)     | Not lit            | Lit, no shadow     |
| Only Bounced, With Shadows | Not lit            | Lit, shadow by ray |

Interiors where the game does have shadows for the light, as with Interior Sun, are not affected. With _Diffuse Light_ off,
surfaces on screen always keep the game's directional and ambient light.

Terrain shadows, cloud shadows, height fog and the atmosphere also dim the sun, with the same functions as in the raster
shaders. Windows through which Interior Sun lets the sun in do not block shadow rays.

## Many lights

`LightGrid` divides the space around all lights into up to 32x32x16 cells and lists the lights that reach each one. A
place to light, which is a cell of the [radiance cache](#radiance-cache) or a hit in a reflection, only evaluates the
lights of its cell in this grid.

The game limits some lights to rooms. As on screen, these do not reach objects in other rooms, as far as those rooms have
such lights themselves. Every instance in the BVH therefore stores the room above it in the scene graph.

A hit adds the light of the sun and of all these lights. Of those that cast shadows it picks one, with a probability
equal to its share of their linear sum, and only looks up the shadow of that one: in a map where one covers the hit,
else with a ray. If it is blocked, the hit gets none of their light, only that of the lights without shadows. On average
this gives every light its own shadow, and a hit never needs more than one, no matter how many lights there are. The
noise averages out over the updates of a cache cell, the many cells that the rays of a probe hit, and the history of the
probe.

In interiors a ray also confirms the light of a map. The game's maps leave out walls that cast no shadow, and light through
them would spread in the next room. A shadow ray ignores the front of surfaces within 40 units of its light, as the light is
inside the mesh of its lamp. It does not ignore their backs, so a wall right behind a lamp still blocks its light.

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

**Release.** A tile that no ray has hit for seven to eight seconds is released. When less than a sixteenth of the pool
is left, one to two seconds are enough. If all slots of a bucket are in use, the one that has waited longest for a ray
is released too, unless rays have hit all of them within the last one to two seconds. Each frame searches an eighth of
the buckets. Hits that find no tile only get [leaked skylight](#leaked-skylight). Riverwood, the largest view measured,
uses about 52,000 tiles, and up to 83,000 after running and turning for 20 seconds.

**Moving.** When the camera moves, the cells of a place change their size. A new cell therefore starts with the light of
the cell that is one size larger or smaller at the same place, if there is one. That light may be old, so it counts as
two samples at most.

**Update.** Four passes run between the tracing of the probes' rays and the blending:

1. `TraceProbesCS` finds the cell of each hit. If the cell has fewer than four samples or its last update was at least
   half a second ago, it is listed once.
2. `LightCacheCS` lights the listed cells. It adds the sun and the lamps with one shadow, as described above, and sends
   one ray in a random direction for the bounced light.
3. `UpdateCacheCS` averages the bounced light for the coarser level.
4. `ResolveRaysCS` multiplies the light of the cell by the colour of each hit and adds it to the ray.

A settled cell is lit again when a ray hits it and its last update was at least half a second ago. This limits the cost
per cell and second, whatever the frame rate is and however many rays hit it. Cells that rays hit less often are lit
less often.

**Blending.** One update is noisy, as it follows one ray and looks up one shadow. The light of lamps and sun keeps 37 %
after a quarter of a second, bounced light 37 % after two seconds. For bounced light that is as steady as the mean of
about 7 rays. 16 are wanted, so a cell reads the coarser level that has them behind it, usually the next one. It is
therefore half as sharp as the light of lamps and sun.

**What differs from GI-1.** GI-1 lights each hit in every frame with one lamp and averages up to 16 of these samples. It
has a denoiser behind it, and hardware that traces rays. Here all lamps count, and a cell is lit at most every half
second once it has settled. GI-1 stores the light that a surface sends out, by the direction of the ray, for shiny
materials. The hits here are matte, so a cell stores the light that arrives, and all rays share it.
[comparison-cache.md](comparison-cache.md) compares the cache with those of Unreal Engine 5.

Light at hits is less sharp than on screen: the edge of a shadow in the cache is as wide as a cell. Probes average much
larger areas. Reflections compute the lamps for every hit, so their shadows stay sharp.

## Bounces

The ray that a cell sends out for its bounced light ends at another surface, whose light is in the cache too. That light
already contains earlier bounces, so every update carries the light one bounce further, without a fixed end. _Multiple
Bounces_ switches this off. The albedo is limited to 0.9 so that the sum converges. If the other cell has had no update
for more than a second, because only rays of other cells hit it and none of a probe does, the ray looks up the lamps
itself. If there is no cell at all, [leaked skylight](#leaked-skylight) stands in for its bounced light.

Compared with paths of five bounces, traced from every pixel without a cache, in linear light:

| View         | Light of the probes over that of the paths |
| ------------ | ------------------------------------------ |
| Jorrvaskr    | 99.1 %                                     |
| Dragonsreach | 101.4 %                                    |
| Inn          | 101.3 %                                    |
| Whiterun     | 98.6 %                                     |
| Riverwood    | 98.0 %                                     |

A hit in a [reflection](screen.md#traced-reflections) reads the probes around it. They follow the screen, so there may
be none. The cache then gives the bounced light, or the ambient light if no probe ray has been there either.

### Leaked skylight

The game lights every surface from all sides, no matter what surrounds it. RTGI leaves this ambient light out, except
where rays leave the loaded cells. Places without any light of their own would then be black. _Skylight Leaking_ adds a
share of it, 0.1 by default, to every ray of a probe, as if walls let some through. In interiors it is the ambient light
of the room, as there is no sky.

The idea and the formula are those of Lumen. The light is that of the ray's direction, multiplied by the share and by
the length of the ray over 10 m, at most 1. A probe near a wall therefore gets less from that side, which keeps corners
dark. The hit's own colour has no influence. It is part of what the rays of cells bring, so leaked light also bounces.

## Water

Water has the normal of the triangle that the ray passed through, on the side that faces up in the mesh's own space, and
only that side is hit. The albedo of a hit below water blends towards the water's colour with depth. With _Multiple
Bounces_ on, the surface of the water also reflects the probes' light, weighted by its Fresnel term.

## Fog

`Fogged` dims the light of a hit and adds the colour of the fog between the hit and the probe. It uses the formula and
the constants of the game's fog pass, with the length of the ray in place of the depth, so a surface looks the same to a
probe as to a camera in its place. Image Based Lighting's fog colour and Exponential Height Fog apply as they do on
screen. The volumetric fog of the latter only exists inside the view, so rays use its analytic part over their whole
length. Rays that reach the sky get no fog, as in the game.

Traced characters and loose objects in reflections get the fog between them and the reflecting surface in the same way.

Distant land comes from the game's cube map, which has no fog pass either. `Lighting.hlsl` and `DistantTree.hlsl` apply the
fog while they draw into it. `GameFog.hlsli` has the formula for shaders that do not get the game's fog constants. `State`
passes these to all shaders with the shared data.

## Colour spaces

The light in the probes is always linear. The irradiance map stores its fifth root, so that blending is perceptually even.
The two lighting modes differ in how lights are added:

- **Linear Lighting:** lights add up in linear space. Nothing needs converting.
- **Vanilla:** the game adds lights in gamma space (1.6) and shows the sum. A cell does the same and converts the sum to
  linear light, so that it is about as bright as the same surface on screen. The surface's own colour and glow come
  after that and are added as linear light. Two lights together then give more linear light than the sum of both alone.
  Lights that cast shadows divide this excess by their linear light. It is exact while all of them or none are blocked.
  If only some are, the others keep a part of it, which makes the hit too bright: by half where one of two equally
  strong lights is blocked, and by less the more they differ.

`ColorManagement::SceneToLinear` and `LinearToScene` convert between the two and do nothing with Linear Lighting. Code that
adds probe light to a colour of the game must use these, or `ColorManagement::SceneColor::ScaleAndAddLinear`.
