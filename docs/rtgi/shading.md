# Shading of ray hits

`ShadeHit` in `Shading.hlsli` computes the light that leaves a hit towards the probe:

> emission + albedo x (sun + point lights + probe light + ambient light)

Only diffuse light is computed. A hit has no highlights and no reflections, except for the surface of water.

_Diffuse Colour Boost_, 1.5 by default, raises the albedo to the power of 1 / boost. Dark colours gain the most, and no
colour exceeds 1. It only applies to the hits of probe rays, so surfaces on screen keep their colour, and so do characters
and loose objects in reflections. Scenery in reflections comes from the probes and is boosted.

## Shadows

A shadow ray costs as much as the ray itself, so the game's shadow maps are used where they cover the hit. They already
contain casters outside the view.

| Light                                              | Shadow                                      |
| -------------------------------------------------- | ------------------------------------------- |
| Sun, inside one of the game's directional maps     | Map                                         |
| Sun, elsewhere outdoors                            | Ray                                         |
| Sun in interiors with sun shadows                  | Ray, as the maps do not contain the windows |
| Lights with a map from Light Limit Fix or the game | Map                                         |
| Other point lights                                 | Ray, for one light                          |

Most interiors have a directional light that the game draws without shadows, so it lights every surface from one side, even
in closed rooms. _Directional Light: Interiors_ sets where it applies:

| Choice                     | Surfaces on screen | Ray hits           |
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

Lights with a map are all added. Of the lights without one, a hit picks a single light with a probability proportional to
its unshadowed contribution. If the sun needs a shadow ray too, the hit then picks between the sun and this light in the
same way. Only the final pick gets a shadow ray, and its light is divided by its probability. This is unbiased: only the
shadow is estimated, the contributions are exact. The noise averages out over the rays of a probe and its history. The 32
fixed rays always pick the same light, because they detect changes by comparing equal rays. Their error stays, but they
are only an eighth of all rays.

Reusing light samples between frames and probes (ReSTIR) would gain little: the choice is already proportional to the
unshadowed contribution, and probes already average over time. A separate cache for the light of hits is not needed, as
the probes are that cache.

## Bounces

A hit reads the probes of the coarse grid like a pixel does. The probes contain the light of earlier frames, so every
update adds a bounce, unless _Multiple Bounces_ is off. The albedo is limited to 0.9 so that the sum converges. Where
no probe has light, a hit uses the ambient light without the environment term of image based lighting, which itself comes
from the probes.

### The game's ambient light

The game lights every surface from all sides, no matter what surrounds it. Two settings, for interiors and exteriors, add
a share of 0 to 1 of this light. _Game's Ambient Light_ sets where:

| Choice                 | Surfaces on screen | Ray hits |
| ---------------------- | ------------------ | -------- |
| On All Surfaces        | Added              | Added    |
| Only Bounced (default) | Not added          | Added    |

With _Only Bounced_ it reaches the screen as light from the surrounding surfaces, so it has their colours and leaves
corners dark. The defaults are 1 for interiors and 0 for exteriors, where rays that reach the sky already bring it.

Hits add it again at every bounce. In a closed room of one reflectance r, the sum would be r / (1 - r) times the ambient
light, which for bright walls is several times the game's. Hits therefore get it in full only until the probes' light is as
bright as the ambient light, and less above that, down to none where it is twice as bright. Rooms with a reflectance up to
0.5 are not affected. In brighter ones the sum becomes 2 r, so it still grows with the reflectance.

## Water

The albedo of a hit below water blends towards the water's colour with depth. The surface of the water also reflects the
probes' light, weighted by its Fresnel term.

## Colour spaces

The light in the probes is always linear. The irradiance map stores its fifth root, so that blending is perceptually even.
The two lighting modes differ in how lights are added:

- **Linear Lighting:** lights add up in linear space. Nothing needs converting.
- **Vanilla:** the game adds lights in gamma space (1.6) and shows the sum. A hit does the same and converts the sum to
  linear light, so that it is as bright as the same surface on screen.

In gamma space, two lights together give more linear light than the sum of both alone. When both the sun and the picked
light need a shadow ray, a hit picks one of three parts at random, in proportion to its light: the sun, the point light,
or this excess. The excess needs both to be visible, so it is the only part that can trace two shadow rays.

`ColorManagement::SceneToLinear` and `LinearToScene` convert between the two and do nothing with Linear Lighting. Code that
adds probe light to a colour of the game must use these, or `ColorManagement::SceneColor::ScaleAndAddLinear`.
