# Shading of ray hits

`ShadeHit` in `Shading.hlsli` computes the light that leaves a hit towards the probe:

> emission + albedo x (sun + point lights + probe light + ambient light)

Only diffuse light is computed. A hit has no highlights and no reflections, except for the surface of water.

_Diffuse Colour Boost_, 1.5 by default, raises the albedo to the power of 1 / boost. Dark colours gain the most, and no
colour exceeds 1. It only applies to the hits of probe rays, so surfaces on screen keep their colour. [Characters and
loose objects in reflections](screen.md#characters-and-loose-objects-in-reflections) are lit by the same function, but
keep their colour too and get the directional and ambient light of surfaces on screen. Scenery in reflections comes from
the probes and is boosted.

## Shadows

At a hit, the sun and the lights that the game marks as shadow casters cast shadows. The shadows that Screen Space Shadows
gives other lights on screen are missing. Many shadow casters have no shadow map at the moment, as the game only draws a few.
A shadow ray costs as much as the ray itself, so the maps are used where they cover the hit. They already contain casters
outside the view.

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

`LightGrid` divides the space around all lights into up to 32x32x16 cells and lists the lights that reach each one. A hit
only evaluates the lights of its cell.

The game limits some lights to rooms. As on screen, these do not reach objects in other rooms, as far as those rooms have
such lights themselves. Every instance in the BVH therefore stores the room above it in the scene graph.

A hit adds the light of the sun and of all these lights. Of those that cast shadows it picks one, with a probability equal to
its share of their linear sum, and only looks up the shadow of that one: in a map where one covers the hit, else with a ray.
If it is blocked, the hit gets none of their light, only that of the lights without shadows. On average this gives every
light its own shadow, and a hit never needs more than one, no matter how many lights there are. The noise averages out over the
rays of a probe and its history.

In interiors a ray also confirms the light of a map. The game's maps leave out walls that cast no shadow, and light through
them would spread in the next room. A shadow ray ignores the front of surfaces within 40 units of its light, as the light is
inside the mesh of its lamp. It does not ignore their backs, so a wall right behind a lamp still blocks its light.

Reusing light samples between frames and probes (ReSTIR) would gain little: the choice is already proportional to the
unshadowed contribution, and probes already average over time. A separate cache for the light of hits is not needed, as
the probes are that cache.

## Bounces

A hit reads the probes like a pixel does, but without their [gradient](screen.md#distance-from-the-probe). The probes contain
the light of earlier frames, so every update adds a bounce, unless _Multiple Bounces_ is off. The albedo is limited to 0.9 so
that the sum converges. Where no probe has light, a hit uses the ambient light. If image based lighting makes its environment
term from the probes (_DALC Mode_ Luminance Ratio or Color Ratio), that term is left out, as the light would grow with every
bounce.

### The game's ambient light

The game lights every surface from all sides, no matter what surrounds it. Two settings, for interiors and exteriors, add
a share of 0 to 1 of this light. _Game's Ambient Light_ sets where:

| Choice                 | Surfaces on screen | Probe ray hits |
| ---------------------- | ------------------ | -------------- |
| On All Surfaces        | Added              | Added          |
| Only Bounced (default) | Not added          | Added          |

With _Only Bounced_ it reaches the screen as light from the surrounding surfaces, so it has their colours and leaves
corners dark. The defaults are 1 for interiors and 0 for exteriors, where rays that reach the sky already bring it.

Hits add it again at every bounce. In a closed room of one reflectance r, the sum would be r / (1 - r) times the ambient
light, which for bright walls is several times the game's. Hits therefore get it in full only until the probes' light is as
bright as the ambient light, and less above that, down to none where it is twice as bright. Rooms with a reflectance up to
0.5 are not affected. In brighter ones the sum becomes 2 r, so it still grows with the reflectance.

## Water

Water has the normal of the triangle that the ray passed through, on the side that faces up in the mesh's own space, and only
that side is hit. The albedo of a hit below water blends towards the water's colour with depth. With _Multiple Bounces_ on,
the surface of the water also reflects the probes' light, weighted by its Fresnel term.

## Fog

`Fogged` dims the light of a hit and adds the colour of the fog between the hit and the probe. It uses the formula and the
constants of the game's fog pass, with the length of the ray in place of the depth, so a surface looks the same to a probe as
to a camera in its place. Image Based Lighting's fog colour and Exponential Height Fog apply as they do on screen. The
volumetric fog of the latter only exists inside the view, so rays use its analytic part over their whole length. Rays that
reach the sky get no fog, as in the game.

Traced characters and loose objects in reflections get the fog between them and the reflecting surface in the same way.

Distant land comes from the game's cube map, which has no fog pass either. `Lighting.hlsl` and `DistantTree.hlsl` apply the
fog while they draw into it. `GameFog.hlsli` has the formula for shaders that do not get the game's fog constants. `State`
passes these to all shaders with the shared data.

## Colour spaces

The light in the probes is always linear. The irradiance map stores its fifth root, so that blending is perceptually even.
The two lighting modes differ in how lights are added:

- **Linear Lighting:** lights add up in linear space. Nothing needs converting.
- **Vanilla:** the game adds lights in gamma space (1.6) and shows the sum. A hit does the same and converts the sum to
  linear light, so that it is as bright as the same surface on screen. Two lights together then give more linear light
  than the sum of both alone. Lights that cast shadows divide this excess by their linear light. It is exact while all of
  them or none are blocked. If only some are, the others keep a part of it, which makes the hit too bright: by half where
  one of two equally strong lights is blocked, and by less the more they differ.

`ColorManagement::SceneToLinear` and `LinearToScene` convert between the two and do nothing with Linear Lighting. Code that
adds probe light to a colour of the game must use these, or `ColorManagement::SceneColor::ScaleAndAddLinear`.
