# Making a new feature

This folder is a small feature that works: it changes the saturation of the world with one compute pass. Copy it, see it run, then turn it into yours.
CI compiles it, so it matches today's code. To port a feature from D3D11, start the same way and read [Porting from D3D11](#porting-from-d3d11) too.

Read [engine-rules.md](../development/engine-rules.md) first, and keep [org-passes.md](../development/org-passes.md) open while you work.

## 1. Copy and rename

- `NewFeature.h`, `NewFeature.cpp` (settings and menu) and `NewFeature/` (the GPU work) go to `src/Features/`.
- `New Feature/` (shaders and the `.ini`) goes to `features/`.

Rename the files and folders, then replace these names in them:

| Template         | For example     | Used for                                                                      |
| ---------------- | --------------- | ----------------------------------------------------------------------------- |
| `NewFeature`     | `FilmGrain`     | Classes, the shader folder, `GetShortName()` and the `.ini`, which must match |
| `New Feature`    | `Film Grain`    | Display name and feature folder                                               |
| `newFeature`     | `filmGrain`     | The instance in `globals::features`                                           |
| `new_feature`    | `film_grain`    | Translation keys                                                              |
| `cs.new-feature` | `cs.film-grain` | The id of its passes in the frame                                             |

## 2. Register it

1. `src/Globals.h`: add `struct NewFeature;`, and `extern NewFeature newFeature;` in `globals::features`.
2. `src/Globals.cpp`: include the header, and add `NewFeature newFeature{};`.
3. `src/Feature.cpp`: include the header, and add `&globals::features::newFeature` to the list in `GetFeatureList()`.
4. `src/RenderGraph/Frame/RecipeTable.h`: add `"cs.new-feature"` to the `clients` of the `PostComposite` step. Without it, the game stops at startup
   and names the id.

## 3. Build and run it

```bash
./BuildDevFast.bat
python tools/validate-shaders.py "features/New Feature/Shaders/NewFeature/SaturationCS.hlsl"
```

Install the build, start the game and set Saturation to 0. The world turns grey.

## 4. Make it yours

[org-passes.md](../development/org-passes.md) shows how to add passes, textures and game data, and where each kind of change goes. Keep what the template
does:

- **Settings** are `CS::Setting<T>`, bound in the constructor and clamped when they load. A broken settings file must not crash the game.
- **Text** goes through `T(...)`. Afterwards run `python tools/extract-i18n.py --write` and `python tools/sort-i18n.py --write --prune-extra`.
- **Switched off, it costs nothing**: `active` returns false.
- **`DescribeState`** goes into a player's diagnostic capture. Write what explains the feature's decisions, such as why it is off. Don't keep an engine
  pointer in it, and don't wait.

New features start as `Alpha = True` with `Version = 0-1-0`.

## Porting from D3D11

There is no D3D11 device. Your old code still compiles, because `globals::d3d::context` is a stand-in. **It keeps your binds and drops your draws and
dispatches.** Nothing crashes, and the effect is just missing. So remove the D3D11 draws, resources and states as you go.

| In your D3D11 feature                                 | Here                                            |
| ----------------------------------------------------- | ----------------------------------------------- |
| A dispatch or draw in `Prepass()` or a hook           | A pass at an anchor, such as `Prepass`          |
| A constant buffer updated each frame                  | The constants that `prepare` gives              |
| `register(t#)`, `register(u#)`                        | One resource list (`Common/OrgResources.hlsli`) |
| A texture made again after a resize                   | `Frame::DeclareTexture2D`                       |
| Two history textures that swap                        | One `History` texture                           |
| Reading the sky, the player or the time while drawing | A snapshot block                                |
| Writing to the engine, also from the menu             | `GameThread::Write`                             |
| `Map` and wait for a result                           | `org::RunReadback`                              |
| A hook on `SetupGeometry` or `SetupMaterial`          | An integration with the scene renderer (below)  |

**Hooks.** The scene renderer (Drawcall Limit Fix) draws the world itself, so hooks on the engine's drawing don't run for world objects. Hooks on game
logic still do, on the game thread.

**Scene shaders.** If `Lighting.hlsl` or another shader of the engine's objects uses your feature:

- A texture for all objects is published by your port, then registered with `RegisterFrameTexture` in an integration. Copy
  `src/Features/DrawcallLimitFix/Integrations/IBL/`, and add yours to `IntegrationList.h` and `.cpp`.
- A value for each material comes from `RegisterMaterialContributor`. Call `NoteMaterialWritten` when it changes later, or the old value stays.
- These shaders are also built for models in menus, without `DCLF_BINDLESS`. Check your feature in the inventory too.

**Common mistakes**

| What you see                                  | Usual cause                                                                   |
| --------------------------------------------- | ----------------------------------------------------------------------------- |
| Nothing is drawn, and there is no error       | A D3D11 draw is left, or its hook no longer runs. The log names dropped draws |
| The effect is too fast at high frame rates    | It counts renders as game time                                                |
| A hitch when the weather or the place changes | That state is in the client's key                                             |
| The effect trails the camera                  | It uses the captured camera, not the drawn one                                |
| Noise at the edges or in the first frame      | Texels that no pass wrote                                                     |
| Objects flicker or vanish at their edges      | The depth shader and the colour shader compute different positions            |

A port can land in parts. A part that is missing must be fully off, and the menu must say so.

## Before you open a pull request

- [ ] It works on Vulkan and on D3D12 (the menu's Graphics API setting).
- [ ] It works after a change of resolution or upscaler, a loading screen and a cell change.
- [ ] Turning it off removes its effect. Settings save and load, also those from an older version.
- [ ] A GPU-heavy feature can be switched off by the user.
- [ ] `CS_ORG_NATIVE_VALIDATION=1` and `CS_ORG_SHUFFLE_PASSES=1` show nothing new.
- [ ] For a port: it looks like the D3D11 version, or you can explain each difference.
