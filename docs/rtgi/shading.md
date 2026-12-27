# Shading of ray hits

`ShadeHit` in `Shading.hlsli` computes the light that leaves a hit towards the probe:

> emission + albedo x (sun + point lights + probe light + ambient light)

Only diffuse light is computed. A hit has no highlights and no reflections, except for the surface of water.

_Diffuse Colour Boost_ raises the albedo to the power of 1 / boost, 1.5 by default. Dark colours gain the most, and no
colour exceeds 1. The boost only applies to light on its way to a probe, so surfaces on screen and objects seen directly in
a mirror keep their colour.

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

Interiors where the game does have shadows for the light, as with Interior Sun, are not affected.

Terrain shadows, cloud shadows, height fog and the atmosphere also dim the sun, with the same functions as in the raster
shaders. Windows through which Interior Sun lets the sun in do not block shadow rays.

## Many lights

`LightGrid` divides the space around all lights into up to 32x32x16 cells and lists the lights that reach each one. A hit
only evaluates the lights of its cell.

Lights with a map are all added. Of the lights without one, a hit picks a single light with a probability proportional to
its unshadowed contribution, traces its shadow and divides by the probability. This is unbiased: only the shadow is
estimated, the contributions are exact. The noise averages out over the rays of a probe and its history. The 32 fixed rays
always pick the same light, because they detect changes by comparing equal rays. Their error stays, but they are only an
eighth of all rays.

Reservoirs that are reused between frames and probes (ReSTIR) would improve the choice of the light, but the choice is
already proportional to the exact contribution, and probes already average over time. A separate cache of hit lighting was
rejected for the same reason: the probes are that cache.

## Bounces

A hit reads the probes of the coarse grid like a pixel does. The probes contain the light of earlier frames, so every
update adds a bounce. The albedo is limited to 0.9 so that the sum converges. Where no probe has light, a hit uses the
ambient light without the environment term of image based lighting, which itself comes from the probes.

### The game's ambient light

The game lights every surface from all sides, no matter what surrounds it. Two settings, for interiors and exteriors, add
a share of 0 to 1 of this light. _Game's Ambient Light_ sets where:

| Choice                 | Surfaces on screen | Ray hits |
| ---------------------- | ------------------ | -------- |
| On All Surfaces        | Added              | Added    |
| Only Bounced (default) | Not added          | Added    |

With _Only Bounced_ it reaches the screen as light from the surrounding surfaces, so it has their colours and leaves
corners dark. The defaults are 1 for interiors and 0 for exteriors, where rays that reach the sky already bring it.

Hits on water are tinted by its colour with depth. The surface also reflects the probes' light with the Fresnel term of
water.

## Colour spaces

Probes always store linear light. The two lighting modes differ in how lights are added:

- **Linear Lighting:** lights add up in linear space. Nothing needs converting.
- **Vanilla:** the game adds lights in gamma space (1.6) and shows the sum. A hit does the same and converts the sum to
  linear light, so that it is as bright as the same surface on screen.

In gamma space, two lights together give more linear light than the sum of both alone. When neither the sun nor the picked
light is covered by a map, this excess is a third candidate besides the sun and the light. It needs both to be visible, so
it is the only case that can trace two shadow rays.

`ColorManagement::SceneToLinear` and `LinearToScene` convert between the two and do nothing with Linear Lighting. Code that
adds probe light to a colour of the game must use these, or `ColorManagement::SceneColor::ScaleAndAddLinear`.
