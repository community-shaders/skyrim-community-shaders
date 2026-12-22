# Making a new feature

This folder is a small feature that works: it scales the saturation of the world with one compute pass on the render graph. Copy it, make sure
it runs, then change it into yours.

If you already have a feature that works in D3D11, read [porting-features.md](../development/porting-features.md) as well.

Read [engine-rules.md](../development/engine-rules.md) first. [org-passes.md](../development/org-passes.md) explains every graph type used here.

## What is in it

| File | What it does |
|---|---|
| `NewFeature.h`, `NewFeature.cpp` | Settings, menu, lifecycle. No GPU code |
| `NewFeature/ORGNewFeature.h`, `.cpp` | The port: program, latch, run gate and the client that puts the pass in the frame |
| `New Feature/Shaders/NewFeature/SaturationCS.hlsl` | The shader, written once for every backend |
| `New Feature/Shaders/Features/NewFeature.ini` | The version and release stage. The file name must be the feature's `GetShortName()` |

Don't create D3D11 resources, and don't add a D3D11 path. Native mode, the default, has no D3D11 device.

## 1. Copy and rename

- `NewFeature.h`, `NewFeature.cpp` and `NewFeature/` go to `src/Features/`.
- `New Feature/` goes to `features/`.
- Rename the files and folders, then replace these names in them:

| Template | Yours, for example | Used for |
|---|---|---|
| `NewFeature` | `FilmGrain` | Classes, shader folder, short name, `.ini` |
| `New Feature` | `Film Grain` | Display name, feature folder |
| `newFeature` | `filmGrain` | The instance in `globals::features` |
| `new_feature` | `film_grain` | Translation keys |
| `cs.new-feature` | `cs.film-grain` | Client, latch and gate ids |

## 2. Register it

1. `src/Globals.h`: `struct NewFeature;` with the other forward declarations, and `extern NewFeature newFeature;` in `globals::features`.
2. `src/Globals.cpp`: include the header, and add `NewFeature newFeature{};` in `globals::features`.
3. `src/Feature.cpp`: include the header, and add `&globals::features::newFeature` to the list in `GetFeatureList()`.
4. `src/RenderGraph/Frame/RecipeTable.h`: add `"cs.new-feature"` to the `clients` of the step it runs in. The template uses the `PostComposite` step.
   Without this the game stops at startup and names the client.

A step holds at most `kMaxNames` clients. The compiler reports it when a step is full; raise the constant then.

## 3. Build and run it

1. `./BuildDevFast.bat`
2. `python tools/check-dual-target-shaders.py "features/New Feature/Shaders/NewFeature/SaturationCS.hlsl"`
3. Stage the build and run it in native mode ([debugging.md](../development/debugging.md) has the one-time setup):

   ```bash
   python tools/cs-test/cs_test.py stage . --name mine
   python tools/cs-test/cs_test.py run native-vulkan+quick --stage mine
   ```

Set Saturation to 0 and the world turns grey. Now you have a working starting point.

## 4. Make it yours

| You want to | Do this |
|---|---|
| Run at another point of the frame | Pick another anchor (render-graph.md, "Frame anchors"). Change it in the `Builder` and in the recipe |
| Read depth, normals or albedo | `Bind::Srv(FrameAnchors::EngineTexture(...))`. `ORGSubsurfaceScattering.cpp` reads several |
| Keep a texture of your own | `Frame::DeclareTexture2D`, and register it in `registerResources` (org-passes.md, "Resources") |
| Use CS's camera and shared data | Add `Bind::Shared()` and set `sharedConstants`. `ORGIBL.cpp` does |
| Use game data (weather, player, time) | Capture it in a snapshot block (org-passes.md, "Game data for a pass"). Never read engine memory in `commit` |
| Pick shaders or passes by a setting | Put the setting in `DependsOn` and the client's key. Never put a per-frame value there |
| Turn passes on and off with the weather or the place | A run gate, not the key (org-passes.md, "Conditions") |
| Change a value every frame | Add it to the latch struct, in C++ and HLSL |
| Draw scene objects | A view set ([view-sets.md](../development/view-sets.md)) |
| Explain it in a bug report | Keep `DescribeState` up to date (below) |

### Its part of a diagnostic capture

A player's capture zip already has the settings, the log and every frame's passes. `DescribeState` adds what those can't show: the state on
the CPU that explains what the feature decided. Good entries are why it is off, the mode it chose and what it fell back from, whether its history
was reset, and the inputs of its constants. Leave out settings, textures and long lists.

`RegisterSnapshot` runs it at the start and the end of the capture's window, on the thread you name: `Thread::Render` for what the port and the
menu use, `Thread::Game` for engine data and what a game hook writes. It returns text. Don't keep an engine pointer in it, and don't wait.

## Rules the template already follows

- **Settings are `CS::Setting<T>` and bound in the constructor.** The commit reads them with `.Adopted()`, which is the drawn frame's value.
- **Settings are clamped when they load.** A broken settings file must not crash the game.
- **All text goes through `T(...)`.** Then run `python tools/extract-i18n.py --write` and `python tools/sort-i18n.py --write --prune-extra`.
- **A setup failure is fatal.** `BeginSetup`, `Queue`, `MakeLatch` and `RunGate::Create` stop the game with the port's name, so nothing checks them again.
- **Switched off costs nothing.** `active` returns false and the pass does no work.
- **New features start as `Alpha = True`, `Version = 0-1-0`.** The next stage is `Beta = True` with `0-2-0`. A change to the settings' structure needs a version bump.

## Before you open a pull request

- [ ] It builds, and the shader builds for every backend.
- [ ] It works in `native-vulkan` and `native-d3d12`.
- [ ] It works after a resolution or upscaler change, a loading screen and a cell change.
- [ ] Turning it off in the menu removes its effect. Settings save and load.
- [ ] A GPU-heavy feature can be switched off by the user.
- [ ] A diagnostic capture (Advanced, Debug) holds the feature's file, and it says why the feature is off when it is.
- [ ] The checks in engine-rules.md, "Before you hand over a change", show nothing new.
