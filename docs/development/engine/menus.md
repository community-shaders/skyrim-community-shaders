# The menu scenes

Reverse engineered with GhidraMCP on SE 1.5.97 and AE 1.6.1170. IDs are Address Library IDs. The code is
`src/Features/DrawcallLimitFix/Features/MenuViews/`.

In graph mode CS draws every menu scene itself (`MenuScenesNative.cpp`, `MenuScenesLocalMap.cpp`, `MenuScenesShadows.cpp`): it computes
each draw's constants and states from the scene graph, the menu's lights and its camera, and one client per batch draws them
(`MenuScenesDraws.cpp`). `UI3DSceneManager::Render` and `LocalMapRenderer::Render` are detoured and not entered. They are no DCLF views:
the loading-screen and main-menu model renders while DCLF's tables are frozen by a load, so a view would have no members there.

## RE

### Which engine renders are menu scenes

The callers of `Renderer::SubmitAccumulator` (SE 99789 `0x1412c15c0`, AE 106436 `0x1414a90f0`) are every scene render the engine
makes (R9). Checked again on SE: Precipitation::RenderMask, the decal occlusion pass (35563), `Main::RenderFirstPersonView` (twice),
`Main::RenderDepth`, `Main::RenderWorld`, `LocalMapRenderer::Render` (twice), `UI3DSceneManager::Render`, `BSCubeMapCamera::RenderFaces`,
`BSShadowLight::RenderShadowmap`. So the menu scenes are two functions, and nothing else:

| Scene | Renders through | Drawn by |
| --- | --- | --- |
| Inventory, barter, container, gift, magic, crafting item previews | `Inventory3DManager::Render` (SE 50882 `0x140887750`, AE 51755 `0x140927560`) -> `UI3DSceneManager::Render(mgr, this+0x34, NULL, 0)` | CS (`Scenes::Native`) |
| Journal book, book, stats constellations, lockpicking, main menu and loading-screen model | `JournalMenu`, `BookMenu`, `StatsMenu`, `LockpickingMenu`, `MistMenu` PostDisplay -> `UI3DSceneManager::Render` | CS (`Scenes::Native`) |
| Local map | `LocalMapRenderer::Render` (SE 16094 `0x1401f5b10`, AE 16335 `0x140242e00`), from `LocalMapMenu` | CS (`Scenes::Native`) |
| World map | `Main::Draw` with the map camera (no menu render path) | DCLF's main view (GeometryPort writes the WorldMap rows) |
| Race menu | `Main::Draw` with `RaceSexCamera` (a camera state, SE `0x1408af910`..; no menu render path) | DCLF's main view (the player as an actor) |

Renamed in Ghidra: `LocalMapRenderer__Render` (SE and AE), `MistMenu__PostDisplay`, `StatsMenu__PostDisplay`, `BookMenu__PostDisplay`,
`JournalMenu__PostDisplay`, `LockpickingMenu__PostDisplay`, `ImageSpaceFill__DrawToTarget` (SE `0x1412ee4a0`, below).

So the race menu and the world map need no view of their own: their geometry is the main view's.

### Does the world frame run under a menu

Main's frame (SE `0x1405b1020`) calls `MenuManager::sub` (SE `0x140ebe220`): true when an open menu has `kFreezeFrameBackground` (IMenu
flag 0x20). Then the world is not drawn: `FUN_1405b1650` renders it once (`Main::Draw` mode 0xE, while the player has 3D) and
`FUN_1412e2550` composites the frozen frame every frame after. Otherwise `Main::Draw` runs (`FUN_1405b1710`). `UI::Render`
(`UI__DrawInterface`, 79947) runs after either. **DCLF's frame starts in Main::Draw**, so under a freeze-frame menu DCLF has no frame
at all. Which menus freeze is not read here.

### Which scene is current, and when a scene draws unpaused

`UI3DSceneManager` keeps a stack of light schemes. A menu with a scene makes its scheme current when it is made or shown (AE
`0x1409738f0`) and takes it back when it goes (AE `0x1409739a0`); 0 is none. `LoadingMenu::ProcessMessage(kShow)` pushes scheme 4 too
and never takes it back, so after any load scheme 4 stays current without a scene. The Mist Menu's singleton (AE 406370, set in its
constructor, cleared in its destructor) tells whether scheme 4 has one.

Most menus with a scene pause the game. The Mist Menu doesn't, and some load doors open it before the load (AE):

- A door the player walks into (`FUN_14027eef0`, the trigger of a door with the automatic flag, as at mines and caves) closes the
  menus, shows the Mist Menu (`0x14094e3a0`) and starts a fade. The load starts only when the fade ends (`AutoDoorFadeCallback`), so
  for about half a second the world updates unpaused with the Mist Menu drawing scheme 4.
- `TESObjectDOOR::Activate` (`0x14027da50`) does the same for a door without an open state. A door that animates, `coc`, `cow` and a
  save show the Mist Menu in `TES::SetLoadingScreen`, together with the pausing Loading Menu.

So in native mode the current scheme, not the pause, says whether a world update's displays can be recorded off the render owner
(`Scaleform::RecordsUiOnly`).

### UI3DSceneManager::Render (SE 51855 `0x1408d2390`, AE 52727 `0x140972590`)

`Render(mgr, scheme, camera, keepDepth)`. CommonLib's layout matches both runtimes: +0x08 culling process, +0x10 colour accumulator,
+0x18 depth accumulator, +0x20 camera, +0x30 the menu's `ShadowSceneNode`, +0x38 `menuObjects[8]` (a root per light scheme), +0x78 the
menu lights, +0x90 the current scheme. Schemes (`INTERFACE_LIGHT_SCHEME`): 0 journal, 1 inventory, 2 magic, 3 book, 4 loading, 5 unknown,
6 stats, 7 lockpicking.

In order:
1. Returns unless the scheme is current (or 0) and the UI is up. Takes mgr+0x28's lock.
2. The scheme's light (`menuLights[scheme]+0x28`) goes to the menu's shadow scene node (`FUN_1412babd0`); `NiAVObject::Update` on the root.
3. `SetCurrentDepthStencilTarget(kMAIN, CLEAR)`; `SetPerFrameBuffers` with the menu camera (param, else mgr+0x20, else the world camera);
   the eye into both accumulators (+0x16C); `CacheCameraData`, `UpdateAllPreviousFrameCameraData`, `SetCameraData`. Camera data is
   "TAA on" (`cVar18`) when ImageSpaceManager+0x1F0's +0x18 is set and the scheme is not 3 (book) or 6 (stats).
4. Scheme 4 with a loading model: `FUN_1408d2f80`. With keepDepth: a cull of the root into the depth accumulator (+0x18) and
   `StartAccumulating(cam, acc+0x18, flags | 0x20)` with depth mode 3.
5. A cull of the root into the colour accumulator (+0x10) (`BSCullingProcess::Process`): this is where the passes reach
   `BSBatchRenderer::RegisterPass`.
6. **Stencil mode 2, ref 0xFF** (write bit 0, ALWAYS REPLACE; RSS +0x90 / +0x94).
7. With TAA and scheme 1, 2 or 7: `RT1 = kMOTION_VECTOR` cleared to 0 (`ApplyState`).
8. Scheme 4: depth kMAIN (CLEAR, or RESTORE with keepDepth), `RT0 = kMAIN` cleared. Other schemes leave RT0 as `UI::Render` bound it.
9. **`SubmitAccumulator(cam, acc+0x10, flags | 0x200)`** (SE +0x658, AE +0x659): the model's draws.
10. `FUN_1412cca10(acc, 5)` (AE `0x1414b4ae0`), the accumulator's reset.
11. With TAA: `SetDirtyStates`, **stencil mode 28 (0x1C), ref 0xFF** (NOT_EQUAL on bit 0), then `ImageSpaceFill__DrawToTarget`
    (SE `0x1412ee4a0`, AE `0x1414d8190`; SE +0x710, AE +0x713) on ImageSpaceManager+0x1E0 with the fill (1, 0, 0, 1) into **render
    target 0x55, `kTEMPORAL_AA_MASK`**: a full-screen fill of the TAA mask everywhere the model did not draw. R2's table called 0x55
    an effect; it is a render target index. Then stencil mode 0.
12. With ImageSpaceManager+0xB0 set: the HDR chain (`FUN_141298260`, `FUN_141298350`, `FUN_1412e76f0`,
    `RenderEndOfFrameEffects(1, 0, 0)`); else effect 0x22 (copy) of the chosen target to the framebuffer (per scheme: 0x29 or 1).
13. Depth kMAIN, `ApplyState`, the lock released.

`UI::Render` (SE 79947 `0x140ebf510`): RT0 stays what the frame left (set to kMAIN when none), RT1 = kMOTION_VECTOR, RT2 =
`TAAMASK_SSRMASK_SWAP` (none when RT0 is the framebuffer), depth kMAIN, `ApplyState`, Scaleform begin, each menu's PostDisplay (vfunc
0x30), Scaleform end, effect 0x22 to the framebuffer when RT0 is not it.

**What a menu model's view draws**: the root's geometry, BSLightingShader (and its effects: enchantment glow, BSEffectShader), skinned
or not, lit by the scheme's menu lights through the menu's own shadow scene node (not the world's: Light Limit Fix's clusters are the
main camera's), with the menu camera (perspective), into UI::Render's RT0 and kMOTION_VECTOR, testing and writing kMAIN's depth, and
writing stencil bit 0 for the TAA mask fill that follows.

### LocalMapRenderer::Render (SE 16094 `0x1401f5b10`, AE 16335 `0x140242e00`)

1. `BSShaderManager::State+0x219 = 1`: the local map mode. In it a Lighting property's `GetRenderPasses_LocalMap` (vfunc 0x2C, SE
   `0x1412c7cd0`) makes one BSUtilityShader pass with the Utility technique bits `| 0x2000000` (RENDER_BASE_TEXTURE), and the alpha
   test bit when the alpha property tests. Exceptions: a kLandscape property (flag bit 14) gets its plain `GetRenderPasses` (Lighting's
   land passes), and a skinned or multi-texture property (`flags & 0x8002`), an object under its fade, or one with a hidden alpha gets
   none. In render mode 0x13 the pass is BSUtilityShader's `| 0x10000000` (LOCALMAP_FOGOFWAR).
   Then the accumulator's shader state (+0x148), `BSTreeManager` LOD on (`FUN_1403de280`), clear colour 0.
2. Culls (`BSCullingProcess::Process` on +0x301F8) the cells' nodes, then the LOD roots (BSShaderManager::State+0x118's +0x48 and +0x40)
   with the local map camera (+0x302B8, orthographic).
3. Depth kMAIN CLEAR, `RT0 = kLOCAL_MAP_SWAP (0x11)` CLEAR, **`SubmitAccumulator(cam, acc (+0x302C8), 0)`** (SE +0x340, AE +0x342): the
   land and objects.
4. If `DAT_141db3ec8`: render mode 0x13, the **fog-of-war root** (+0x30358, not the water) culled, depth mode 8, `RT0 = 0x11` RESTORE,
   **`SubmitAccumulator` again** (SE +0x430, AE +0x433), then depth mode 3. This batch is the fog.
5. Unbinds depth, sets the fog-of-war parameters (+0x302D0, `FUN_1412d66f0`), **ImageSpace effect 0x62 (`BSImagespaceShaderLocalMap`)
   from 0x11 into kLOCAL_MAP (0x10)**, restores the state. ISLocalMap reads the colour's luminance and edges and the alpha's fog.

No stencil.

## How CS draws them

- **Batches** (`Scenes::View`): `local-map`, `local-map-fog`, `menu-depth`, `menu-colour`, `menu-shadow`, each a client of the
  `EngineDraws` anchor in the UI stage, made at setup. Opening a menu registers nothing and rebuilds no graph. A target made again
  after a resolution change leaves its batch undrawn until the next start.
- **What CS runs of the engine's render**: the update half (the scheme's lights into the menu's scene node, the root's update, the scene
  node's light update). The cull, the passes and their order, the constants, the states and the clears are CS's.
- **The local map is lit in the engine's own units** (`GeometryPort::Units::Engine`). `kLOCAL_MAP_SWAP` is 8-bit and ISLocalMap reads it
  as it is, with no exposure or tonemapping, so Sky Sync's physical sun would turn the land white. The sun is the light's colour before
  Sky Sync's override, the ambient the one before Linear Lighting's conversion, and the land's and water's programs go without Linear
  Lighting. The objects are unlit. Menu models have lights of their own, which nothing puts in physical units, and keep Linear Lighting.
- **The local map is drawn in two halves** (`MenuScenesLocalMapRender.cpp`). The first copies all the draws read of the scene into a
  request that nothing changes afterwards, the second makes the draws from it. The map menu runs both at once in the UI stage. A
  plugin that calls `LocalMapRenderer::Render` on the game thread, as a minimap does, gets the copy made there. The frame ticket takes
  it to the render thread (`TicketPart::LocalMap`), which draws each request once, before the interface. A request waits until the
  targets have memory, its shaders are compiled and its textures are loaded, and while the map menu is open. A newer one replaces it.
- **The local map has a depth target of its own** (`Engine::LocalMapDepth`). The engine uses the main depth, which plugins and frame
  generation read as the scene's.
- **A menu's 3D scene can be drawn more than once a frame** (`kMenuScenePlaces`). The game draws it once, but plugins draw it again,
  such as a character under the movie and the item over it. The UI stage alternates scenes and movies, and each render takes the next
  place in call order. A later render clears its own depth and draws into the interface's target only. Loading screens' scenes and the HDR
  effect have the first place alone. A render without a place is left out before any of its clears, and logged.
- **The interface's target follows HDR** (`Engine::UiTargets`). What the engine draws into `kFRAMEBUFFER` here (an item's or book's
  model, a loading screen's tonemap and copy) goes into HDR Display's UI texture while HDR is on. The HDR composite lays it over the
  scene by its alpha, so a blended draw adds its alpha, added or multiplied light leaves the alpha, and unblended draws and
  whole-screen images write 1.
- **A draw CS cannot compute is left out and logged once per reason**, since a plugin can put any of the world's objects in a menu. A
  slot that holds a graph target the batch does not declare reads the null texture. One whose program still builds or whose texture still
  streams in is left out of that render. The local map's draws read whatever window of a streamed texture is loaded, so streaming leaves
  none of them out; the menu models pin the full one.
- **After the colour batch**: the HDR effect for a scheme with an ImageSpace override (step 12), as an ImageSpace step.
- **Programs**, keyed by a descriptor whose defines serve both stages: Utility.hlsl's `UTILITY_ORG_SCENE`, Lighting.hlsl's `LIGHTING_ORG`
  and Effect.hlsl's `EFFECT_ORG`, Water.hlsl's for the local map. The world's CS features are off in them, since a menu scene has none
  of their frame inputs. A key is built at its first draw, then prebuilt from the manifest in the next session.

### World map and race menu (no view needed)

Both are DCLF's main view.

## The menu scene's shadow masks

`UI3DSceneManager::Render` draws the menu scene's shadow masks (SE 51856 at +0x466, AE 52728 at +0x461) before step 6's stencil: one
BSUtilityShader pass over the screen quad per menu light that casts shadows, into `kSHADOW_MASK` without depth. The shadow mask family
draws them (shadow-mask.md, its `menu` view).
