# cs-test

Runs Community Shaders game sessions, several at once, and reports a definite outcome for each. Each game runs in a lab slot:
a copy of the game built from the Mod Organizer 2 profile (see Lab).
The contract with the game is in `docs/development/testing.md`. To choose a tool for a problem, or to set cs-test up on another
machine, start with [docs/development/debugging.md](../../docs/development/debugging.md).

Paths below use `<root>` for the lab root (`CS_TEST_ROOT`: runs, stages, locks), `<lab>` for the slot folder (`CS_TEST_LAB`) and
`<MO2>` for the Mod Organizer 2 instance (`CS_TEST_MO2`). Their defaults are the lab machine's, in `cstest/paths.py`; machine
settings without an environment variable (slot count, `tracy_dir`) go in `<root>\lab\settings.json`.

Python 3.13, standard library only. The tests need pytest (`python -m pip install pytest`).

```
python tools/cs-test/cs_test.py <command> ...
```

## Commands

```
stage <worktree|aio folder> --name p35 [--preset Dev-Fast] [--base-aio DIR] [--pad N] [--pdb] [--wait S] [--no-address-audit]
run <config>[+<config>...] [--stage p35] [--set key=value]... [--label x] [--dry-run] [--wait S] [--slots N] [--hold-owner NAME] [--no-hold]
sweep <config> --base "features.*=false" --vary features.Skylighting,features.ScreenSpaceGI [--mode on-one|off-one] [run options]
rate <config> --condition "ORG_FRAME_PLACEMENT_PAD=64" [--control ""] [-n 10] [--first condition|control] [--outcome hang|fail|line:<regex>] [--stop-at-p P] [run options]
compare <run A> <run B> [--no-shots] [--no-memory]
ref accept <run> [--shot NAME]... | ref check <run|png> [--against <png|run|key>] | ref list
status
hold take --owner NAME --minutes N [--reason TEXT] [--pid PID] | hold release --owner NAME | hold status | hold wait [--owner NAME]
roster | roster set <name> active|finished ["<note>"]
restore [--journal-only]
schema [<CommunityShaders-Switches.json>] [--out FILE]
check-schema [<CommunityShaders-Switches.json>]
```

- **stage** mirrors a build into the MO2 mod `CS AB <name>` and deletes stale files. A run copies the stage into its slot; the
  stage's own lock keeps the two apart, so staging never waits for a game.
  - From a worktree: `build/<preset>/CommunityShaders.dll`, `.pdb` and `CommunityShadersCrashDump.exe` go to `SKSE/Plugins`, `build/<preset>/D3D12Agility` (the Agility SDK's `D3D12Core.dll`) to `SKSE/Plugins/CommunityShaders/D3D12`; `package/Shaders` and every `features/*/Shaders` go to `Shaders`.
  - The first stage of a name needs `--base-aio` (or `<root>\aio\<name>`) for the files a DLL build lacks.
  - From an AIO folder: the whole folder.
  - From a worktree it first runs the worktree's `tools/re/address_audit.py` against the instance's Address Library mod and
    refuses the stage on a miss (`--no-address-audit` skips it; docs/development/testing.md, "Address Library audit").
  - It writes `<root>\stages\<name>.json`: the git shas of CS, `extern/OpenRenderGraph` and `extern/BasicRHI`, and the DLL's sha256 and time.
- **run** resolves the config, prints its difference from `base`, and runs it. It prints one summary line and writes `result.json`.
  - `--dry-run` prints the resolved JSON and touches nothing.
  - The exit code is 0 only for `passed`.
- **sweep** runs the base, then one run per varied key: on (`on-one`) or off (`off-one`). It prints an outcome table.
- **rate** measures how often an outcome happens with a condition and without it. It makes `-n` runs per side, alternating
  condition and control so drift hits both alike.
  - `--condition` and `--control` are assignments, comma- or space-separated. An UPPER_CASE name is a switch: its typed key
    when it has one (`ORG_FRAME_PLACEMENT=0` becomes `org.frame_placement=false`), else `env.NAME`. Other keys are `--set` values.
    A piece without `=` continues the value before it, so `NAMES=LensFlare,Bloom` is one assignment.
  - `--outcome hang` (the default) counts `hang` and `device-lost` outcomes, a crash or failure whose reason or log names a lost
    device (`887A0006`, `DXGI_ERROR_DEVICE_HUNG`, `VK_ERROR_DEVICE_LOST`), and a run with a hang watchdog report
    (`CommunityShaders-Hang-*.txt`), also one that recovered and passed. `[HANG]` log lines are not counted: the watchdog
    logs one at startup. A hang run whose CPUs other processes saturated for `--busy-s` seconds or more (default 0.5,
    from result.json `cpu_load.saturated_s`) is busy: the D3D12 hang reproduces only on a quiet machine, so it is left out of
    both sides, shown separately, and its side runs again (at most `-n` extra runs). A negative `--busy-s` counts every run. `fail` counts every outcome but `passed`. `line:<regex>` counts runs whose
    `CommunityShaders.log` has a matching line.
  - Runs that say nothing about the build are void and left out: `never-launched`, `not-run`, `config-error`, `interrupted`,
    and `inconclusive` for `fail`. A `config-error`, `not-run` or `interrupted` run, or three void runs in a row, stops the rate.
  - After each run it prints the counts and Fisher's exact p (two-sided). At the end it prints the rates, p, and about how many
    runs per side would bring p under 0.01 if the rates held. `--stop-at-p` stops early, after two counted runs per side.
  - It writes `<root>\runs\rate-<label or time>.json`: each run's side, folder, outcome and score, and the totals.
  - `--dry-run` resolves both sides, prints how they differ and the planned runs, and launches nothing.
- **compare** shows two runs' outcomes, config differences, milestone times and error kinds. It diffs their common shots (`shotdiff.py`) and memory (`compare.py`, when both runs have `CS-AB-memory.csv`). Both also run alone: `python tools/cs-test/shotdiff.py a.png b.png [diff.png]`, `python tools/cs-test/compare.py <run>...`.
- **Memory.** `CS_AB_PROBE=1` (the `flight-mem*` configs) writes `CS-AB-memory.csv` beside the log: a row a second and one at
  each `mark` step, with local and non-local GPU use, the local budget, private bytes, working set and peak working set
  (MiB). Private bytes are the commit charge: they count driver regions that are not in RAM (the NVIDIA driver commits 3-4 GB
  of them in the graph modes), so read the working set beside them for RAM. `compare.py <run>...` prints
  each figure at each mark and the peaks; `vram-json` dumps carry the same process figures under `process`.
- **ref** keeps and checks reference shots (see Reference shots).
- **status** shows the lab's locks, the runs in its slots with their game PIDs and logs, and each stage's shader cache generation. It changes nothing.
- **hold** and **roster**: see Sharing the lab.
- **restore** puts back the CS mod the old MO2 harness left swapped in `modlist.txt` (its `state.json`). Lab runs change nothing outside the lab.
- **schema** copies the game's switch dump (by default the newest run folder's) to `switches.json`, the schema, and lists what changed. It refuses a dump made with DCLF off.
- **check-schema** compares `switches.json` with the game's switch dump. It changes nothing.

A run's name is `<config>` or `a+b`. A run folder is `<root>\runs\<MMdd-HHmmss>-<stage>-<config>[-<label>]`.

## Configs

Configs are `configs/*.toml`. A config may `extends = ["base", ...]`; each file is applied once, parents first, and later files win. `a+b` applies `a`, then `b`. Each `--set` is applied after the files, in order.

- Tables merge key by key. Lists and `steps` are replaced whole.
- `--set` values are TOML when they parse (`true`, `12`, `[...]`), else plain text: `--set game.save=MySave`, `--set 'steps=[{at="world-ready", frames=5, do="exit"}]'`.
- `<table>.*` (in `--set`, `--base` and `--vary`) matches only that table's sweep keys: the features.
- A key that is not in the schema, a wrong type, or an unknown `[env]` name is a config error before launch.
- `<root>` in a switch's value becomes the lab root at launch, so a config can name a folder there without a machine path.

The shipped configs:

| Config | What |
|---|---|
| `base` | what every run shares: autoload save (`game.autoload_mod`, turned off when `game.save` names a save; `game.autoload_save` pins it to CSLabCalm, outside Honningbrew Meadery with no fight; `make-calm-save` makes it from Save95's guard fight), god mode, Telemetry off, `DXVK_DEBUG=hang`, Nsight layer off, the live-image check, off (`expect.live_frames = 0`; its D3D11 fallback shots read black in guest) |
| `make-calm-save` | makes base's autoload save, CSLabCalm, from Save95: the Whiterun bounty paid, the guards' alarm stopped, the player put back at the pinned position, a save once nobody fights (`combat` logs who is in combat or hostile); copy CSLabCalm.ess and .skse from the slot's Saves into the instance's; `native-vulkan+make-calm-save` |
| `guest`, `native-vulkan`, `native-d3d12` | the three modes; guest and native run every port |
| `native-vulkan-lockstep`, `native-d3d12-lockstep` | native with "Multithreaded engine" off (`org.lockstep`): no render thread, input, update and render in order on the main thread; compose them like the modes, `native-vulkan-lockstep+quick` |
| `compat-foreigndepth` | a foreign full-screen draw on the side device that samples the engine's depth and main colour (`foreigndepth <updates>`, made through stubs outside CS so Tripwire routes it as another plugin's), a present shot of the overlay, and `foreigndepth check`, which fails the run when native made no engine texture mirror; compose it, `native-vulkan-lockstep+compat-foreigndepth` |
| `compat-foreignapi` | the D3D11 calls a plugin makes around its drawing, from outside CS and the game (`foreignapi`): GetDevice on every kind of object, the state getters, a full state save and restore, the multithread interface, and over 60 updates draws into its own textures shown and read back, and copies of engine textures; `foreignapi check` fails the run naming the calls; native modes only, `native-vulkan+compat-foreignapi`, `native-d3d12+compat-foreignapi` |
| `compat-overlaymods` | mods that draw simple things over the frame: Custom Markers (minimap, loot beams on steel swords placed in front of the player), Apocrypha Menu Framework (F1), SkyLine and Magelight UI (PageUp), with shots and presented shots; compose it, `native-vulkan+compat-overlaymods` |
| `compat-foreignscene` | a local map scene the game thread submits through the engine in each HUD display, as a minimap plugin does (`foreignscene <displays>`), while the render thread draws the world: CS's main pass points must run only on the thread that draws the world; compose it, `native-vulkan+compat-foreignscene`, `d3d11+compat-foreignscene` |
| `compat-localmap-plugin` | a minimap plugin that calls `LocalMapRenderer::Render` from the HUD's PreDisplay (`localmapplugin <maps>`), one map alone and then one in each display, and reads the map and the main depth back: fails when a map is missing or empty, or when the depth is not the scene's; the log has a map's cost on each thread; native modes only, `native-vulkan+compat-localmap-plugin` |
| `compat-presenthook`, `compat-presenthook-sleep`, `compat-presenthook-off` | the lab helper's hooks on the swap chain's Present (`presenthook set`, `sleep=<ms>`, `start`, `check`): once a game update on the main thread and one real present a render; with a hook that sleeps 40 ms, the same present rate as without; with `CS_NATIVE_PRESENT_HOOKS=0`, once a real present on the render thread. Native modes only, `native-vulkan+compat-presenthook`; the helper must be built |
| `d3d11` | plain D3D11 mode, the render graph off (`CS_ORG=0`); compose it, `d3d11+quick` |
| `quick` | god mode, AI and combat off (`tai`, `tcai`) and time held, a shot 6 s after world-ready (past the fade-in), then exit; compose it, `native-vulkan+quick`, `d3d11+quick` |
| `compat-render` | mod compatibility (rendering and HUD; `docs/development/mod-compatibility.md`): its mods on (`game.mods_on`), bandits placed, an iron sword swung, a bow drawn, aimed and shot (`attack` steps), a coc into Dragonsreach; compose it with a mode, `guest+compat-render`; `--set build.cs_off=true` for the load check without CS |
| `hdt-smp` | HDT-SMP on the player (hair, cloak, wig, a helmet over the hair) and on two NPCs; needs the `Compat - ` mods it names in `game.mods_on`. Compare its shots with `d3d11+hdt-smp` at the same update rate: HDT-SMP's wind lifts cloth further at 60 updates a second than at 100 |
| `mod-repro` | another plugin's behaviour in graph modes: one load, shots before and after two cocs (Whiterun, Riverwood, Whiterun), then exit; name the plugin's lab mod with `game.mods_on`, `native-vulkan+mod-repro --set 'game.mods_on=["Compat - Hitch Hunter"]'` (lab folders `Compat - Hitch Hunter`, `Compat - Bobbing Framework`, `Compat - CinematicDoF Standalone`) |
| `compat-actors` | mod compatibility (actors, animation, the scene graph): its mods on, the save's guard stopped, two swords (one a hand) sheathed and drawn with a dagger, shield and bow carried, a walk forward and back, bandits, faces (`face-npc`), swings, a fast travel to Riverwood, a coc into Dragonsreach, bursts through the draw, the walk, the fight and the interior face; compose it with a mode |
| `compat-inventory-reforged` | Inventory Reforged with SkyUI: the player's character under the inventory's movie and an item's model over it, so the menu's 3D scene is drawn twice in a frame; compose it with a mode |
| `compat-item-menus` | Inventory Reforged with SkyUI: the magic menu, the inventory and the magic menu again, each closed in turn; the mod leaves the menus' 3D scenes listed in the engine, and the render thread must take the frames over again (`expect.log`); compose it with a native mode |
| `ui-side-texture` | A GFx texture inited from another plugin's own D3D11 texture, as PNG icon injectors make inventory icons (`call scaleform.side-texture`): fails when the CS texture gets no view, and (`=check`) when a later write by the plugin doesn't reach it; compose it, `native-vulkan+ui-side-texture`, `native-d3d12+ui-side-texture` |
| `upscale-fsr` | FSR switched on at the start location and a shot taken; with `CS_NATIVE_D3D11=1` in the env it checks upscaling in System D3D11 (FidelityFX D3D11); compose it, `d3d11+upscale-fsr` |
| `compat-menus` | mod compatibility (menus, scripts, threading): its mods on, bandits fighting while the inventory, magic, map, journal and console menus open and close, a coc into Dragonsreach and the wait menu; compose it with a mode, and with the lane, publication and Havok split switches |
| `ragdoll-cost` | the Havok step's and the ragdoll loop's cost: the guard fight with twenty bandits placed, a mark (`fight`) ten seconds in, `killall` and a mark (`ragdoll`); the `[Physics]` and `[PhysicsCost]` segment tables time the step, its psi steps and the ragdoll loop; set `cs.havok_timing=true` or a Havok cost switch; timing run; compose it, `native-vulkan+ragdoll-cost` |
| `ragdolls` | Havok-heavy: the save's guard fight with AI and combat on for ten seconds, then `killall`, a shot 300 frames later; the engine job counts check every list; compose it, `d3d11+ragdolls`, `native-vulkan+ragdolls` |
| `ledger-selftest` | `quick`, with one of each GPU memory mistake made at start: the run fails if the GPU memory ledger misses a kind; lab builds only; compose it, `native-vulkan+ledger-selftest` |
| `ray-scene` | the ray scene on with its checks (`CS_DCLF_RAY_SCENE`, `CS_DCLF_RAY_SCENE_VERIFY`) and the GPU memory ledger at level 2: a small acceleration structure built and traced on the device (`VERIFY PASS smoke`), twice, and the census of the scene's triangles; compose it, `native-vulkan+ray-scene`, `native-d3d12+ray-scene` |
| `ray-scene-validation` | Vulkan's core validation or D3D12's debug layer, any error of which fails the run; compose it last, `native-vulkan+ray-scene+ray-scene-validation`, or with `ray-scene-off` for what the layers say without the ray scene |
| `ray-scene-smoke-flip` | `ray-scene` with the smoke check given a wrong scene, which it must report (`VERIFY FAIL smoke`) |
| `ray-scene-off` | `ray-scene`'s run with the ray scene off: any pass, resource or line of it fails the run |
| `ray-scene-unavailable` | the ray scene asked for where it can't run: one line says why, and nothing of it is made; compose it, `guest+ray-scene-unavailable` |
| `ray-scene-census` | the ray scene's census in the autoloaded save, Whiterun (outskirts and city), Riverwood and Dragonsreach: counts, triangles and the driver's size estimates |
| `ray-scene-whiterun`, `ray-scene-dragonsreach` | the ray scene's structures in Whiterun's city and in Dragonsreach: everything eligible is built and compacted, and a ray through every pixel agrees with the depth pass (`rayscene.verify=static`) |
| `ray-scene-drop`, `ray-scene-shift` | compose after one of those two: every seventh structure left out, or the instances misplaced, which the check must report (`VERIFY FAIL static`) |
| `ray-scene-movers` | shields dropped in front of the player in Whiterun: while they move, rays find them where the raster drew them (`rayscene.verify=movers`), three times |
| `ray-scene-late-movers` | compose after `ray-scene-movers`: the ray scene is a frame behind, which the check must report |
| `ray-scene-skins` | the guard fight: in 60 frames after each other, rays find actors in the pose the raster drew (`rayscene.verify=skins`), twice |
| `ray-scene-late-skins` | compose after `ray-scene-skins`: the poses are a frame behind, which the check must report |
| `ray-scene-poses`, `ray-scene-poses-flight` | which deformed objects the ray scene poses, on the GPU and for every one of them (`rayscene.verify=poses`): a fight, a hall, a forest, the same with the time held; a flight |
| `ray-scene-keep-poses`, `ray-scene-pose-all` | compose after `ray-scene-poses`: changed objects keep their pose, or all are posed in every run, which the check must report |
| `ray-scene-alpha` | cutouts (alpha-tested statics) close to the camera: rays go through their holes (`rayscene.verify=static`) |
| `ray-scene-skip-alpha` | compose after `ray-scene-alpha`: rays take cutouts as solid, which the check must report |
| `ray-scene-lod` | a flight over cells that load and unload: while the object LOD's ranges change, rays find what the raster drew (`rayscene.verify=walk`), ten times, then the settled scene is checked and counted |
| `ray-scene-keep-ranges` | compose after `ray-scene-lod`: the ray scene keeps the ranges a shape had first, which the check must report |
| `ray-scene-switch` | three plants harvested, each a switch to another child, checked before and after (`rayscene.verify=static`), and a view to the horizon |
| `ray-scene-fades` | Whiterun's city with short fade-out distances (`[prefs_ini.LOD]`): rays agree with the depth pass where half of the objects faded out |
| `ray-scene-skip-fades` | compose after `ray-scene-fades`: objects that faded out stay in the ray scene, which the check must report |
| `ray-scene-probe` | a consumer outside Drawcall Limit Fix traces the ray scene and must hit as often as the check did (`rayprobe.verify`) |
| `ray-scene-probe-anchor` | compose after `ray-scene-probe`: the consumer forgets the anchor, which its check must report |
| `ray-scene-trip` | the same check in Whiterun, Riverwood and Whiterun again |
| `ray-scene-budget` | a 16 MB budget in Whiterun, filled somewhere else first: meshes wait for room, and the near field still agrees (`rayscene.verify=budget`). |
| `ray-scene-menu` | `vram-menu-return` with the ray scene on: its holder rows must be zero at the main menu |
| `amd-igpu` | any run on the lab PC's AMD integrated GPU (`CS_TEST_ADAPTER`), at 1280x720 with time limits for a slow GPU; compose it last, `native-vulkan+ray-scene+amd-igpu` |
| `guest-quick`, `native-quick`, `native-d3d12-quick` || a mode with `quick`'s steps ||
| `agility-whiterun` | native D3D12's Agility SDK route: DLSS on, a coc into Whiterun, two shots; `native-d3d12+agility-whiterun --set env.CS_ORG_D3D12_SIMULATE=win10` makes the device with the shipped SDK as on Windows 10, `win10-old` checks the fallback to native Vulkan |
| `boot` | exits at pipelines-ready: shaders compiled, DCLF's startup pipelines built and saved (`--set build.shader_cache=cold` for a cold compile) |
| `gpuav`, `gpuav-start` | GPU-assisted validation in place of the layer's other checks, with device-generated commands and the precompile off; compose it last, `native-vulkan+reloc-sync+gpuav`. `gpuav-start` is 12000 frames at the start location, the repeat of the NVIDIA driver crash in `dclf-open-defects.md` |
| `tabout` | the tabbed-out window: `CS_TEST_UNFOCUSED=1` and `CS_UPSCALE_UNFOCUSED=0`, so the game sees another process in the foreground, with FSR (`saved_settings`), three shots over 20 s; compose it, `native-vulkan+tabout`, `guest+tabout`, `d3d11+tabout` |
| `deactivate` | the game deactivated for 8 s as a tab-out does to the engine (the `window inactive:<ms>` step: bAlwaysActive off, WM_ACTIVATE inactive, no active window), every present recorded, shots before and after; compose it, `native-vulkan+deactivate`, `guest+deactivate`, `d3d11+deactivate` |
| `pacing-limit` | SSE Display Tweaks' FramerateLimit at 100 (`data/dt-limit100`), CS uncapped, still and turning, with the stall probe, every present and the Reflex report; `CS_PACING_EXTERNAL_LIMIT=0` leaves the limit to Display Tweaks, `game.mods_off` with "SSE Display Tweaks" for bLockFramerate's; compose it, `native-vulkan+pacing-limit` |
| `underwater` | Riverwood's river under the dock, no-clip and first person, a shot at each of nine heights across the waterline (the underwater mask); compose it, `d3d11+underwater`, `native-vulkan+underwater` |
| `resize` | Exponential Height Fog turned on, its grid settings changed (`setting` steps) and upscale method switches: graph textures that take a new size mid-session; compose it, `native-vulkan+resize` |
| `placement-resize` | resize's grid steps and an FSR switch, each followed by a burst, for one-frame defects when graphs take a new ORG frame placement; compose it, `native-vulkan+placement-resize` |
| `lighting-ports` | the local lights' contact shadows on, off and on in the Bannered Mare, then projected snow near Winterhold: PBR material objects on meshes that are not PBR, and a placed glacier slab with multilayer parallax under its snow; compose it with a mode, `native-vulkan+lighting-ports` |
| `llf-local-shadows` | Light Limit Fix's local light shadows on (`saved_settings`) in Dragonsreach, then the cache's resolution, slot count and toggle changed mid-session, a shot after each. In graph modes the cache follows DCLF's shadow views, which the caster rotation orders; compose it, `guest+llf-local-shadows`, `native-vulkan+llf-local-shadows`, `d3d11+llf-local-shadows` |
| `llf-shadow-rotation` | Light Limit Fix's caster rotation with more shadow lights in view than four: Dragonsreach with nine shadow-casting fire lights placed at a light mod's braziers (`player.placeatme 77fce`), a turn across the hall in a DCLF capture (`portals/local-shadows.csv`, `portals/shadow-picks.csv`) and three shots; a light on screen 300 frames with no cached map logs `without a cached map`, which fails the run; compose it, `native-vulkan+llf-shadow-rotation`, `native-d3d12+llf-shadow-rotation`, `guest+llf-shadow-rotation`, `d3d11+llf-shadow-rotation` |
| `interior-sun-two-sided` | Interior Sun's Force Double-Sided Rendering on, off and on again in a sunlit Dragonsreach (data folder `isw-dragonsreach`, windows off), each with its shadow mask: off, the sun leaks through walls and roofs seen from behind; the two shots with it on must match. |
| `interior-sun-windows` | Interior Sun's sun through mapped windows (the setting is off by default): Dragonsreach at 13:00 in clear weather with a window rule for `wrwindows01.dds` (data folder `isw-dragonsreach`), shots of the hall and of the wall the sun reaches, with their shadow masks, and one outside; fails unless the window entry maps draw on at least 200 frames (`cs.interior-sun.window-entries`); compose it, `native-vulkan+interior-sun-windows`, `native-d3d12+interior-sun-windows`, `guest+interior-sun-windows`, `d3d11+interior-sun-windows` |
| `interior-sun-openings` | Interior Sun's opening detection (off by default) in Sky Haven Temple and Bleak Falls Barrow, off, on and with each detection option changed, then together with the mapped windows in Dragonsreach (data folder `isw-dragonsreach`), each with its shadow mask; fails unless openings were found (`cs.interior-sun.openings`) and the detection changes both rooms' shadows; compose it, `native-vulkan+interior-sun-openings` |
| `interior-sun-windows-cost` | What Interior Sun's mapped windows cost and whether they hold still: GPU timer window and telemetry at the wall the sun lights, a memory dump inside and one outdoors, then pans and a walk under FlickerScope; a timing run. Off: `--set 'saved_settings.Interior Sun={WindowShadows=false}'`, smaller cascades: `--set 'prefs_ini.Display={"iSize W"=1920,"iSize H"=1080,iShadowMapResolution=2048}'` |
| `llf-slots-live` | Light Limit Fix's local shadow slot count changed live in Dragonsreach (8, 32, then 4 and 24 two frames apart, then 16), a shot when each revision is adopted (`await = "adopted"`) and one later: a new slice count switches in with graphs built for it (ORG array-size versions); compose it, `native-vulkan+llf-slots-live`, `native-d3d12+llf-slots-live`, `guest+llf-slots-live` |
| `llf-local-shadows-fog` | Exponential Height Fog's volumetric fog with Light Limit Fix's local shadow cache in Dragonsreach, two shots; compose it, `guest+llf-local-shadows-fog`, `native-vulkan+llf-local-shadows-fog` |
| `llf-parity` | Light Limit Fix's graph culling compared with D3D11's every 300 frames (`[ORG] LLF parity` lines); guest only; compose it, `guest+upscalers+llf-parity` |
| `view-atmosphere` | Exponential Height Fog turned on, then Atmosphere and Fog's toggle and distant grid changed, then the fog off and on again: the atlas and the post-water composite follow frame revisions, a shot after each; compose it, `native-vulkan+view-atmosphere` |
| `shadows-blend` | Terrain Blending and Screen Space Shadows toggled, and the shadows' sample count changed, mid-session: clients, a program and a depth source that switch with frame revisions; compose it, `native-vulkan+shadows-blend` |
| `ssgi` | Screen Space GI toggled, its GI, specular, denoiser and blur options and its resolution mode changed, and a quality preset written (a `setting` step with an object), mid-session, from the standard preset in `saved_settings`; each shot `await = "adopted"`; `cs.ssgi` on the graph (`graph_frames`): textures, programs and a client that switch with frame revisions; compose it, `native-vulkan+ssgi` |
| `ssgi-size` | Screen Space GI at half, quarter, full and half resolution again in a still scene, a shot and two VRAM dumps per mode: its texture sizes per mode and an image to compare between builds; compose it, `native-vulkan+ssgi-size` |
| `ssgi-size-upscaled` | `ssgi-size` under DLSS quality 1 at half and quarter resolution, then a camera sweep with shots during and after it, for the history's reprojection; compose it, `native-vulkan+ssgi-size-upscaled` |
| `harness-selftest` | the harness's own features: `saved_settings`, `call org.rebuild`, a `setting` object, shots with `await = "adopted"`, `org:refresh` and `expect.graph_frames`; compose it, `native-vulkan+harness-selftest`, `d3d11+harness-selftest` |
| `tripwire-selftest` | the tripwire handles' self-test (`tests/Tripwire/TripwireSelfTest.cpp`, `CS_ORG_TRIPWIRE_SELFTEST=1`) at startup, then exit once the shaders are ready; the log has `[ORG] tripwire self-test: PASS` |

| `physical-sky` | Physical Sky turned off and on, its volumetric clouds on, off and on, then the sky off and on with the clouds on (`setting` steps): its clients, the clouds' screen targets and Atmosphere and Fog's composite switch with frame revisions, a shot after each; compose it, `native-vulkan+physical-sky`, `d3d11+physical-sky` |
| `vl-weathers`, `vl-dusk` | Volumetric Lighting's composite colour, with VL forced on outdoors under DLSS: in SkyrimClear, SkyrimCloudy_A, SkyrimOvercastRain and SkyrimFog (`vl-weathers`), and through an evening's sunset, sun to moon swap and night at timescale 400 (`vl-dusk`). `CS_VL_COLOUR_LIMIT` logs the colour and an error past 5, which fails the run: a sun-blended colour that takes Physical Sky's working-space sun (near 100) as it is; compose them, `native-vulkan+vl-weathers`, `native-d3d12+vl-weathers`, `guest+vl-weathers`, `native-vulkan+vl-dusk` |
| `fsr-one-queue` | FSR upscaling on a driver with one graphics queue, as Intel's (`org.vk_queues`): FSR frame generation is left out alone, FSR and XeSS stay; compose it, `native-vulkan+fsr-one-queue` |
| `vl-quality-change` | FSR from quality to native in play with Volumetric Lighting on: a capture must find no pass that uses the earlier render size (the VL composite draws a small copy of the rays in the top left if it does); compose it, `native-vulkan+vl-quality-change`, `native-d3d12+vl-quality-change` |
| `first-reflection-in-play` | the session's first water reflection face in play, with no load to hold it back: a cold start into an interior that draws none, then the sky's outdoor mode (`sky-mode`), which draws CS's outdoor faces; fatal if the reflection view is not ready before its first face; compose it, `native-vulkan+first-reflection-in-play`, `native-d3d12+first-reflection-in-play` |
| `clouds`, `clouds-long`, `clouds-off-long` | Physical Sky's volumetric clouds turned on after world-ready, shots 240 frames later and 900 (`clouds-long`: 6000, as plain D3D11 compiles the cloud programs with FXC first); `clouds-off-long` keeps them off, the baseline at the same frames; compose them, `guest+clouds` |
| `clouds-sky`, `clouds-sky-cloudy` | the volumetric clouds looked at: Whiterun at 13:00 with time stopped, combat and AI off, the camera pitched up, a shot toward the sun and one away from it, in SkyrimClear or SkyrimCloudy_A; cloud region means compare between modes; compose them, `d3d11+clouds-sky-cloudy`, `guest+clouds-sky-cloudy`, `native-d3d12+clouds-sky-cloudy`; Linear Lighting runs only in Post Processing mode: `--set features.PostProcessing=true --set 'saved_settings.General={"Post Processing Mode"="PostProcessing"}'` |
| `clouds-lightning`, `clouds-layers`, `clouds-assets`, `clouds-water` | Physical Sky's other cloud paths, set up as `clouds-sky` (weather before coc, time stopped, AI off): a seeded lightning discharge (`call physicalsky.lightning=<seed>`) in a stormy weather; the middle and cirrus layers switched off in turn; a voxel cloud, voxel noise and a local cloud map from synthetic assets (`game.data_files` ps-assets); the clouds reflected in Riverwood's river. Grid region means compare between modes; compose them, `d3d11+clouds-lightning`, `guest+clouds-layers`, `native-vulkan+clouds-assets`, `native-d3d12+clouds-water` |
| `weather-fade` | The game's own clouds during a weather change (Physical Sky off): SkyrimClear over Whiterun, then `weather blend:SkyrimCloudy_A`, with shots early, midway and late in the change. The sky must not darken early, and the new clouds must show before the change ends; compose it, `native-vulkan+quick+weather-fade` |
| `quality-burst` | XeSS, then FSR, with the quality mode changed many times a few frames apart (new SDK contexts while frames are in flight); compose it, `native-d3d12+quality-burst` |
| `upscale-quality` | DLSS, FSR and XeSS in turn, each with the quality mode changed through the `setting` step (some on consecutive frames) and shots at qualities 1, 4, 0 and 1 again, time stopped: a ratio change is constants and latched viewports, adopted with no build and no new version; compose it, `native-vulkan+upscale-quality`, `native-d3d12+upscale-quality`, `guest+upscale-quality` |
| `upscale-quality-vram` | FSR at quality 4, then at 0, two VRAM dumps each (`vram-json`, ORG's allocator as the source): the VRAM cost of display-size render textures; run at a 3840x2160 display, compose it, `native-vulkan+upscale-quality-vram` |
| `vram-floor` | the video memory a scene needs, by owner: Whiterun, Riverwood and Dragonsreach, a dump at each once use has settled; `python vramfloor.py <run>` prints the table; compose it, `native-vulkan+vram-floor` |
| `vram-rest` | Whiterun, then Dragonsreach at once and 2400 frames later, dumps and the holder census: what an interior still holds of the land outside; compose it, `native-vulkan+vram-rest` |
| `vram-stream-budget` | texture streaming on a 6 GB card's budget that falls to 4608 MiB and comes back (`expect.streaming`); compose it, `native-vulkan+vram-stream-budget`, `native-d3d12+vram-stream-budget` |
| `vram-stream-trips` | texture streaming on a 6 GB card's budget over a flight, five loads and a trip to the main menu (`expect.streaming`); an 8 GB card with `--set org.local_budget_mib=7168 --set cs.vram_budget_mib=7168`; compose it, `native-vulkan+vram-stream-trips`, `native-d3d12+vram-stream-trips` |
| `vram-stream-shared` | two minutes in Whiterun with a sample every ten seconds, for another program to take video memory by hand after the mark `hold-now`; compose it, `native-vulkan+vram-stream-shared` |
| `hdr` | HDR Display turned on mid-session (the `hdr` step), shots in HDR with and without the CS menu, then off again; compose it, `native-d3d12+hdr`, `d3d11+hdr` |
| `fg` | FSR frame generation switched on (the `fg` step), then the CS menu, the pause menu and a coc with it on, driver presents logged; compose it, `guest+fg`, `d3d11+fg` |
| `native-fg` | `fg` on native Vulkan (`native-vulkan` + `fg`); with HDR, `native-fg+hdr` |
| `fginn`, `fginn-dlss` | frame generation (FSR-FG, DLSS-G) at the Sleeping Giant Inn in the evening with DLSS upscaling: a steady turn with two bursts, a pitch step and a turn back, about 40 s with it on; the bursts see rendered frames only, so grab the window with `wingrab.py` for the generated ones; compose it, `guest+fginn`, `native-vulkan+fginn-dlss` |
| `fgboot` | FSR-FG saved on from the start, the window focused as it appears, a shot and exit: the FSR-FG startup hang (`dclf-open-defects.md`); run it in the foreground, with `focusflip.py` beside it for a focus change at the recreate; compose it, `guest+fgboot`, `native-vulkan+fgboot` |
| `post-effects` | the post chain's effects toggled and changed (`setting` steps: COD Bloom's blend factors, DoF's gather, Physical Glare's and Lens Flare's FFT, the effect list), a shot after each. Needs the profile's Post Processing mode switched from Vanilla to Post Processing for the run; compose it, `native-vulkan+post-effects` |
| `pp-fusion` | Post Processing's fused Composite draws in Dragonsreach held still: a shot with Color Grading on, with Skip LUT, and off; compare them with d3d11's with `shotdiff.py` |
| `feature-toggles`, `feature-toggles-post` | every feature's (Post Processing effect's) on/off setting turned on, off and on again in one session with the CS menu open, then a shot; compose them, `native-vulkan+feature-toggles`, `native-d3d12+feature-toggles` |
| `features-none` | every feature off at boot except Drawcall Limit Fix and the tools: the world must still be lit by the engine's own terms. Compose it after a scenario with a shot and compare with the same scenario in `d3d11`, `native-vulkan+quick+features-none` |
| `quit-cycles` | five times in one session: Whiterun, a VRAM dump, Quit to Main Menu from the running world, the save loaded again; compose it, `native-vulkan+quit-cycles` |
| `post-lens` | Physical Lens's parts (ImageEffects, Diffraction, ghosts through Intensity) toggled, its lens model changed and Camera FX on and off (`setting` steps), a shot after each. Needs the profile's Post Processing mode switched to Post Processing for the run; compose it, `native-vulkan+post-lens` |
| `post-programs` | DoF's gather ring count changed and back: the chain's new permutation is built on the programs lane before its revision starts, never on the render thread. Needs the profile's Post Processing mode switched to Post Processing; compose it, `native-vulkan+post-programs` |
| `terrain-shadows` | coc between worldspaces (the save's, Raven Rock, Riverwood), a shot in each: Terrain Shadows' heightmap and shadow height map switch with a frame revision; compose it, `native-vulkan+terrain-shadows` |
| `ibl` | Image Based Lighting on, static IBL off, a DALC mode that reads the environment SH and back, then IBL off (`setting` steps): IBL's client and the fog's IBL inputs switch with frame revisions; compose it, `native-vulkan+ibl` |
| `skylighting-reset` | coc into Dragonsreach and back out to Whiterun: each loading screen resets Skylighting's probe volumes as new versions in a frame revision; compose it, `native-vulkan+skylighting-reset` |
| `dclf-family` | Riverwood in cloudy weather with a melee bandit: screen blood in first person, blood decals in third, then HDR on and off with shots of the blood and the sky: the DCLF family clients (sky, blood, shadow mask) declared on frame variables; compose it, `native-vulkan+dclf-family` |
| `screen-blood` | the autoloaded save in first person, health raised, a melee bandit placed at the player, the splatters made to last, then two shots looking down: the screen blood (native draws it from game data); compose it, `native-vulkan+screen-blood` |
| `window-resize-stress` | six window resizes in one run with a shot after each (Light Limit Fix on, whose grid follows the size); compose it, `native-vulkan+window-resize-stress` |
| `window-resize-stress-taa` | `window-resize-stress` with TAA (render size equal to display size), with reference shots for native, guest and d3d11: draws at the old size, DCLF bindings that keep old targets, the HUD layout and the river after a resize; compose it, `native-vulkan+window-resize-stress-taa`, `guest+window-resize-stress-taa` |
| `window-minimize` | the window minimized for 2 s and restored by the game (`window minimize:<ms>`), twice, shots before and after: native presents wait while the window is iconic; compose it, `native-vulkan+window-minimize`, `guest+window-minimize` |
| `window-tiny` | the client resized to 1280x2, 2x720 and back, a shot after each: one-row targets and the ImageSpace shape; compose it, `native-vulkan+window-tiny`, `guest+window-tiny`, `native-d3d12+window-tiny` |
| `dragonsreach-portals` | `coc WhiterunDragonsreach` straight after the load, one shot toward the throne, exit after a portal dump: walls under portal shared nodes and in the always-render list; repeat in native (load order varies), add `--set env.CS_DCLF_PORTAL_DUMP=2` for every root's room; `guest+dragonsreach-portals`, `native-vulkan+dragonsreach-portals` |
| `capture-cancel` | the diagnostic capture cancelled in every phase (armed, priming, recording, finishing, packaging): nothing may stay armed, right after the cancel and once the capture's folder is gone, and a whole capture must still come out after them. With `--set 'env.CS_TEST_CAPTURE_SECTIONS="leak"'` it must fail; compose it, `native-vulkan+capture-cancel`, `d3d11+capture-cancel` |
| `capture-cancel-contents` | the same while each section that changes the frame is at work (`screen/`, `mesh/`, `pass-stats.csv`, `gpu timing`); graph modes only, `native-vulkan+capture-cancel-contents` |
| `capture-page` | the menu on its Diagnostic Capture section, before a capture and with its result; compose it, `native-vulkan+capture-page` |
| `capture-engine` | a diagnostic capture in Whiterun with a 25 ms wait made on the main thread: its `engine/` files exist, each update's parts add up to its interval, and the wait is found with its stack (`expect.capture_engine`); compose it, `native-vulkan+capture-engine`, `native-d3d12+capture-engine` |
| `capture-faults` | a diagnostic capture with sections that throw, never finish or pass their size limit: each is noted in the manifest and the zip is written with the others (`expect.capture_sections`); compose it, `native-vulkan+capture-faults`, `d3d11+capture-faults` |
| `capture-history` | a graph rebuild and an upscaler change that were over before a capture's window: the zip's `history/` has both, and the features' snapshots say what the frame ran (`expect.capture_files`); `native-vulkan+capture-history`, `native-d3d12+capture-history` |
| `last-session-crash`, `last-session-hang` | a first game that crashes, or whose render thread stops and is then killed (`[first]`): the next start packages its dump or report and its logs; compose them, `native-vulkan+last-session-crash` |
| `last-session-cut-write`, `last-session-cut-zip` | a first game that ends while its capture's files are written, or while they are zipped: the next start packages the folder |
| `last-session-clean` | a first game closed with `qqq`: the next start has nothing to offer |
| `frame-capture` | one second of a diagnostic capture of a standing character in Whiterun with FSR: the zip's `frame/` for `tools/capture/capture.py`, whose `diff` compares the backends; `native-vulkan+frame-capture`, `native-d3d12+frame-capture` |
| `frame-capture-old-size` | the same with the deferred composite keeping the size of an earlier upscaling quality: `capture.py summary` must name it; `native-vulkan+frame-capture-old-size` |
| `frame-capture-tour` | five cells, then a diagnostic capture: `frame/frame.json`'s `logs` and the `[ORG native] recording logs` lines say how much memory the logs of kept recordings take |
| `dragonsreach-capture` | `dragonsreach-portals`' coc and shot, then a 5 s diagnostic capture: the zip (`CS-Capture-*.zip` in the log folder) holds `portals.txt` with one portal dump, every root's line and the cell's room placements; `guest+dragonsreach-capture`, `native-vulkan+dragonsreach-capture` |
| `dragonsreach-capture-pan` | coc into Dragonsreach, first person, then an 8 s diagnostic capture with slow and fast pans and a flick in its window: the zip's `portals/` folder has a row per frame (walks, drawn views, roots culled in the drawn view, shadow light candidates and their rooms); `native-vulkan+dragonsreach-capture-pan`, `native-d3d12+dragonsreach-capture-pan` |
| `bink` | BGS_Logo.bik played through the `bink` step in SDR, then again with HDR on: Bink's client declared on its targets' variables; compose it, `native-vulkan+bink` |

| `imagespace-transitions` | Whiterun, Dragonsreach and Whiterun again by coc, each with a loading screen, a shot after each settles: ImageSpace's step groups must lag across the shape changes, never raise a tap error; compose it, `guest+imagespace-transitions`, `native-vulkan+imagespace-transitions` |
| `pascal-grass` | about eight million grass instances at 1280x720, three trips to Dragonsreach and back, so the grass tables shrink and grow while the frame placement changes: no device loss on a small card; the stage needs dense copies of the grass mods' INIs (see the config); compose it, `native-vulkan+pascal-grass` |
| `placement-hold` | the start location with AI and time held, a shot every 60 frames, then one fog grid change: a picture that stays wrong for seconds after a frame placement change shows apart from one wrong frame; compare `native-vulkan+placement-hold` with and without `--set org.frame_placement=false` |
| `placement-compact` | a held scene at 1280x720 for long enough that the frame placement closes the gaps the smaller size leaves (`adopted to close gaps`), then 1920x1080 again, with shots throughout; compose it, `native-vulkan+placement-compact` |
| `ssr-divider4` | Riverwood's river with `iReflectionResolutionDivider:Display` set to 4 (`setini`), two shots: the SSR mask's compute downsample (ISDownsampleIgnoreBrightestCS) is a world scope step, no `frame tap error`; compose it, `guest+ssr-divider4`, `native-vulkan+ssr-divider4` |
| `taa-water` | TAA's water form (Riverwood's river with `ttaaw`, the console's water-blending toggle): their CS steps, and `CheckStepState`'s once-a-session comparison with the engine's state; compose it, `guest+taa-water`, `native-vulkan+taa-water` |
| `river-sgtm` | Riverwood's river with the global time multiplier at 4, then 1: the water client's heightmap bound changes with a frame revision; compose it, `native-vulkan+river-sgtm` |
| `river-wade-drop` | The player wading in Riverwood's river while the render half runs for one update in three (`snapshot.cadence`): every ripple and heightmap step must be drawn once, in order; compose it, `native-vulkan+river-wade-drop` |
| `water-save105` | Save105's shallow water: a shot at the load, a flight 14 cells east and back, shots on arrival and from the load's view: water in cells that stream in is drawn as at the load (no reference shots: the tile check misses a missing surface); compose it, `native-vulkan+water-save105`, `d3d11+water-save105` |

| `sss` | Subsurface Scattering's mode switched (Burley, separable, back) and character lighting toggled in Dragonsreach (`setting` steps): the mode's programs and client switch with frame revisions; compose it, `native-vulkan+sss` |
| `dynamic-cubemaps` | Dynamic Cubemaps with water SSR toggled (`setting` steps), then a coc into Dragonsreach and back: the client follows the reflection cubemap and registers again only for the first colour source; compose it, `native-vulkan+dynamic-cubemaps` |
| `gpu-block` | Exponential Height Fog's toggles, View Atmosphere's grid, Terrain Blending's Enabled and Screen Space Shadows' Enable changed mid-session (`setting` steps), a shot on the adopting frame (`await = "adopted"`) and one on the next: the GPU settings blocks read the adopted values, so constants and the frame's shape switch together and each pair of shots agrees; compose it, `native-vulkan+gpu-block` |
| `volumetric-shadows` | coc into Dragonsreach and back out to Whiterun: Volumetric Shadows' client, registered once by a frame revision, stays as it is across the interior's shut gate; compose it, `native-vulkan+volumetric-shadows` |
| `emat-terrain-vt` | Extended Materials' terrain virtual texture (its setting `EnableTerrainVT`, off by default): from above, four headings and the ground at the player's feet, each requesting new pages; the port's health line every 600 frames with land logs an error when no feedback came back, no page baked, none baked with loaded land or no draw sampled the texture, which fails the run; compose it, `native-vulkan+emat-terrain-vt`, `native-d3d12+emat-terrain-vt`, `guest+emat-terrain-vt`, `d3d11+emat-terrain-vt` for the reference shots |
| `terrain-vt-compare` | The same land drawn through the terrain virtual texture's pages and blended directly, near, flat, from above, after a load of other cells and in Whiterun's own worldspace: each pair must match (`expect.shot_pairs`); compose it, `native-vulkan+terrain-vt-compare` |
| `terrain-vt-compare-broken` | The same with the wrong ground in every fourth page: it must fail |
| `terrain-vt-cost` | What the terrain virtual texture costs: GPU timer windows and render-thread zones standing, from above and in a short flight; a timing run. Off: `--set 'saved_settings.Extended Materials={EnableTerrainVT = 0, EnableTerrain = 1}'` |
| `cloud-shadows` | Cloud Shadows under a forced storm, its opacity changed and back, then a coc into Dragonsreach and back: the occlusion copy's client, registered once by a frame revision, stays as it is; compose it, `native-vulkan+cloud-shadows` |
| `sky-cold-programs` | the save outside Whiterun with `CS_DCLF_PROGRAM_MANIFEST=0`, so the sky's programs build at their first draws in the load's first world frames; the load hold waits for them, and there is no `frame tap error`; compose it, `native-vulkan+sky-cold-programs` |

| `effects11` | Effects11's rays on, bloom and adaptation off and on, a window resize, a shader cache clear and the rays off (`e11` steps: `<CATEGORY>.<Key>=<value>` or `clear-shader-cache`): the ORG FX chain's plan, its textures and the rays' textures, programs and client switch with frame revisions; needs an Effects11 preset with "Post Processing Mode": "Effects11"; compose it, `native-vulkan+effects11` |
| `effects11-programs` | Bloom off and on and a shader cache clear: the FX chain's programs are built on the programs lane before their revision starts, never on the render thread; needs an Effects11 preset with "Post Processing Mode": "Effects11"; compose it, `native-vulkan+effects11-programs` |

| `shader-reload` | a forced reload of every live pipeline (`org:reload-shaders=all`), then an unchanged one-file reload, a shot before and after each (`wait = "reload"`): the new versions are a `ShaderGeneration` event; every graph is built again off the render thread, and the revision that carries it adopts them with DCLF's scene recorded on them; compose it, `native-vulkan+shader-reload` |
| `shader-reload-resize` | a forced reload of every live pipeline with a fog grid resize every 15 frames while it compiles and its graphs are built again, so the reload's revision and resize revisions with DCLF epochs follow each other, each adopted whole; compose it, `native-vulkan+shader-reload-resize` |
| `dclf-toggles` | DCLF's cull mode (frustum, off, occlusion) and then its pipeline (CPU, GPU) changed during play, a shot after each (`wait = "settled"`): each change rebuilds DCLF's epochs, staged and attached with the snapshot recorded on them at a Begin, with no frame-start wait; compose it, `native-vulkan+dclf-toggles` |
| `sao-cs`, `sao-cs-downscaled` | the engine's compute SAO (`bSAO_CS_Enable`, then also `bSAO_CS_Downscaled`, set through `[prefs_ini]`), a shot in third and first person: its four dispatches are post chain steps; compose it, `guest+sao-cs`, `native-vulkan+sao-cs` |
| `rain` | Riverwood's river in a forced rain storm (`fw`), two shots while it falls; compose it, `native-vulkan+rain`, `guest+rain` |
| `real-rain` | Real Rain's refractive drops over another config's rain; `native-vulkan+rain+real-rain` |
| `real-rain-storm` | a thunderstorm seen from above the roofs at Honningbrew Meadery with every part of Real Rain on, then one part fewer per shot, then the volumetric clouds; bursts of the whole storm and of the drops alone, to judge the motion by (lightning flashes in them); compose it, `native-vulkan+real-rain-storm`, `d3d11+real-rain-storm` |
| `real-rain-switch` | Real Rain while things change: rain that starts in play, its parts switched, a smaller window and back, a menu that pauses the game, an interior, a load into rain and the rain's end, with VRAM dumps and the stall probe (`tools/cs-test/stall.py`); compose it, `native-vulkan+real-rain-switch` |
| `real-rain-height` | Real Rain's drops while the camera tilts with time all but stopped: each drop stays in front of the same leaf; compose it, `native-vulkan+real-rain-height` |
| `particle-camera`, `particle-camera-d3d11` | particle quads faced by the drawn camera: Dragonsreach's fire pit in third person with a lit torch, shots and bursts unpinned, pinned (`campin`) with the game camera turned about 90 degrees, and turned back, then a late look sweep; a flame faced by the game camera turns edge-on while pinned; compose it, `native-vulkan+particle-camera+camfix`, and `d3d11+particle-camera-d3d11` for the reference |
| `camera-brightness`, `camera-brightness-sun` | the frame's brightness with the drawn camera pinned (`campin`) while the game camera turns: Dragonsreach's hall in third person without and then with a lit torch (whose light turns with the player), and the autoloaded save at 13:00 in clear weather turned through four headings; each hold waits for exposure to settle, with a shot and grid bursts of the frame and of the main target before tonemapping; `camera_brightness.py <run>` prints each burst against its pinned one; native only, `native-vulkan+camera-brightness+camfix` |
| `particle-load` | particle expansion cost: particle-camera's view with 300 heavy fires and 100 smoke volumes placed at the player and a 20 s look turn, a timing run; read the frame values' report (`--set dclf.stats=true`); compose it, `native-vulkan+particle-load` |
| `cadence-repeat`, `cadence-drop` | the snapshot cadence test mode (`snapshot.cadence`, native only): each game update is rendered at least three times (`repeat:3`; the render thread keeps a routed snapshot until it rendered it three times), or one update in three is published (`drop:3`; the others' events merge into the next); a shot after settling, after a turn and once settled again; compose them, `native-vulkan+cadence-repeat` |
| `cadence-drop-cells` | `drop:3` through three cocs into new cells (Whiterun, Dragonsreach, Riverwood), a shot and a burst after each load, pinned scene and references: the game-side side effects under skipped snapshots; compose it, `native-vulkan+cadence-drop-cells` |
| `bh-river` | Riverwood's river with DLSS and no depth of field: its reflections at native size and at Quality, an autosave and a quicksave that must get their screenshots, the surface seen from below |
| `bh-window` | a 1280x720 first window grown to 1920x1080, Terrain Blending switched while objects fade and hide, a resize behind the open inventory, and a face tint with a mask that is not loaded yet (made twice; the two must match) |
| `bh-hdr-menus` | HDR on with an item's model, a book and a loading screen's model, beside the item in SDR |
| `bh-fades` | `drop:3` after a load from inside the game: script fades and a flight in bursts (all PNGs kept), a point of view change, objects hidden and shown, cells three away and back |
| `update-cap30`, `update-cap240` | the update-rate cap ("Update Rate Cap", Advanced) at 30 or 240: the game runs slower or faster than the render thread; a shot once settled, one three updates after a turn and one once settled, a burst; pinned scene and references; compose them, `native-vulkan+update-cap30` |
| `mvec-turn` | the player turning at cap 30, shots mid-turn with TAA then DLSS: a repeated render must draw nothing moving (no smear); compare `native-vulkan+mvec-turn` with `guest+mvec-turn` and `d3d11+mvec-turn` |
| `poses-sprint` | a 10 s diagnostic capture in Whiterun while the player sprints and turns, for the capture's `poses/` folder (`tools/dclf-capture-poses.py`). `--set env.CS_CAPTURE_POSE_FAULT=bone` or `=palette` injects a fault the reader must find; `--set env.CS_CAPTURE_BONE_WATCH=1` logs the bone's writers; compose it, `native-vulkan+poses-sprint` |
| `fingers-sprint`, `fingers-sprint-smp` | the player's bare hands while sprinting: items removed, a narrow field of view pitched down at the hands, a straight burst and a turning burst, all PNGs kept; `-smp` makes the player female with KS Hairdos SMP's physics hair. With `--set env.CS_STALL_PROBE=1 --set env.CS_POSE_WATCH=1` the log's `[PoseWatch]` lines count skins drawn from two poses (record lag, mixed records, skin seams). Overlays: `fingers-user` (60 updates, a third of the display's frame rate, DLSS) and `fingers-mods` (the lab's movement, animation and physics plugins); compose it, `native-vulkan+fingers-sprint+fingers-user+camfix` |
| `judder-walk` | backward steps while walking: `stall-walk`'s route with the stall probe on and three bursts; `judder.py <run>` prints, per walking update, which update's location the body holds at the capture, DCLF's sampling job and the engine's draw, backward steps of the location, root, root bone, character controller and camera, the camera's one-update jumps towards the body with the third-person camera's collision snaps, and the drawn snapshot per Present; compose it, `native-vulkan+judder-walk`, `guest+judder-walk`, `d3d11+judder-walk`, add `cap30` |
| `interp-walk` | the presentation measurement: judder-walk's run at speed 300 with a melee bandit chasing at the same speed (AI and combat on, god mode), watched (`watch <n>[,<speedmult>]`: the n-th nearest NPC's drawn row goes to stall-renders.csv's `npc_*`), exit at the route's end; `smooth.py <run>` scores how evenly the drawn camera eye, the player's row and the bandit's row move across Presents, and body minus eye; compose it, `native-vulkan+interp-walk`, with repeats and skips `native-vulkan+interp-walk+cap30 --set game.uncapped=true --set cs.sim_lane_rate=20` |
| `interp-sky` | sky flicker while running: a run across the open tundra with the camera pitched up and a 120-frame burst; `skystep.py <run>` prints the top of the frame's luma change by render index within a snapshot, where a dip on each first render (negative i0) is the sky following a snapshot value while the camera blends; compose it, `native-vulkan+interp-sky+cap30 --set game.uncapped=true --set cs.sim_lane_rate=20`, with `--set cs.motion_interp=false` for the reference |
| `stall-run` | stall-walk's route at speedmult 700 (a cell in about two seconds), so the player outruns the cell preloader, with the stall probe on; compose it, `native-vulkan+stall-run`, `guest+stall-run`, `d3d11+stall-run`; read it with `stall.py <run>` |
| `sched-census` | the CPU scheduling census: standing still (from 20 s after the scene is set, past the driver's compile burst), a steady look turn and the stall-walk route, uncapped frame rate, with `run.census` and the stall probe on (see Census); compose it, `native-vulkan+sched-census`, `guest+sched-census`, `d3d11+sched-census`; uncapped updates with `--set 'saved_settings.Advanced={"Update Rate Cap"=0}'`, fewer CPUs with `--set run.affinity=4` |
| `sched-invariant` | the invariant's limits for the census (`expect.sched`: I-1 and I-2); compose it after `sched-census` |
| `tree-pan` | Nature of the Wild Lands' animated trees from the hills south of Riverwood, with `fTreesMidLODSwitchDist` at 8300 so far trees take their LOD child, while the first-person camera sweeps left and right; a recording flicker watch, then a capture whose trees in view must each have a depth draw (`expect.capture_drawn`); compose it, `native-vulkan+tree-pan`, `native-d3d12+tree-pan`, `guest+tree-pan` |
| `nwl-leaves` | Nature of the Wild Lands' base trees (BSLeafAnimNode roots, Tree_Anim leaves, alpha test only) at a user report's spot in Tamriel: the save's main-menu boxes answered, two shots and a capture whose leaves must be cut out in the depth pass (`expect.capture_cutout`); turn the Animations addon off, `guest+nwl-leaves --set 'game.mods_off=["Skyrim Engine Telemetry","Nature of the Wild Lands - Animations MESHES","Nature of the Wild Lands - Animations Addon"]'` |
| `nwl-leaves-noteleport` | `nwl-leaves` without the `cow`: the player moves from the save to the trees, so their cells attach in play and no teleport sets the engine's fade switches, as when a player loads and walks; same mods_off and checks |
| `latency-look` | look latency: the `look` command (mouse counts added at the input poll, background-safe) steps and turns in third and first person, pinned scene; with `--set env.CS_STALL_PROBE=1`, `stall.py` prints the chain from the input poll to the Present and each step to its first turned Present; compose it, `native-vulkan+latency-look`, add `cap30` |
| `camfix` | Camera Latency Fix on (a Beta core feature, off by default) with early poll and late look; compose it after a scenario, `native-vulkan+latency-look+camfix`; `--set 'saved_settings.Camera Latency Fix.LateLook=false'` leaves the early poll alone. The `look` command's counts (`<x>[,<y>]`, `step:<x>[,<y>]`) go through its input tap, so late look sees them as the game does, and `stall.py` also times each step to the first Present whose drawn camera turned |
| `camfix-turn` | late look while turning: a steady `look` turn with bursts mid-turn and at the stop, third then first person, then pitch steps; look at the bursts (arms locked to the screen, no jitter or snap-back at the stop); compose it, `native-vulkan+camfix-turn+camfix+cap30` |
| `camfix-stick` | late look with a gamepad and no mouse input: the `stick` command (right stick, native modes only) turns the camera, is held under the journal, then turns it again; `python tools/cs-test/menulook.py <run>` prints the drawn yaw of each phase, and the log's late look line must show corrected renders; compose with `camfix` |
| `pan-orbit` | third-person pans at three rates both ways, with the weapon sheathed (the camera orbits a character that keeps its facing) and then drawn, under the stall probe; `boom.py <run>` prints the eye's offset from the orbit's pivot, which a horizontal pan should not change; compose it, `native-vulkan+pan-orbit+camfix` |
| `water-pitch` | water reflections while pitching: Lake Ilinalta from Bleak Falls Barrow, first person, `mouse rate` sweeps down and up through the lake (late look sees them) with a burst in each; look for reflections that slide on repeats and snap back on fresh renders; compose it, `native-vulkan+water-pitch+cap30+camfix` |
| `compat-helmet-hair`, `compat-helmet-hair-ks` | Dynamic Helmet Hair: a helmet on and off, the mod's writes logged and then reported through SceneWriterFramework; `-ks` with SMP hair |
| `compat-foliage`, `compat-foliage-reported` | Responsive Foliage: a shrub placed at the player, its buffer swaps logged, or reported too |
| `compat-ied-toggle` | Immersive Equipment Displays: a display switched off and made invisible, the stores logged and then reported |
| `compat-face-push` | the player's hair raised by rewriting its positions in place, unreported and then reported; needs no mod |
| `compat-facial-animations` | a merchant's face close up while it speaks, for Better Facial Animations or another plugin that moves faces; name the mod's folder (a full path works) with `game.mods_on`, and compare the burst's mouths with a run without it and with `d3d11` |
| `water-lod-uwoff` | Unified Water off (vanilla LOD and cell water): above the Guardian Stones, a shot west over the river and Lake Ilinalta and one south, and a DCLF capture of the west view (`water/shapes.txt`); the main-menu boxes of a save with inactive plugins are answered No, then Yes; LOD water that is a BSSubIndexTriShape is drawn over its enabled segments; compose it, `d3d11+water-lod-uwoff` (the reference), `native-vulkan+water-lod-uwoff`, `guest+water-lod-uwoff` |
| `vale-ice` | the user's Save116 in the Forgotten Vale (Icy Mesh Remaster in the profile): the frozen lake, whose ice sheet is a full-precision static mesh, a shot six seconds after world-ready and a DCLF capture; the ice must cover the water as in D3D11; compose it, `d3d11+vale-ice` (the reference), `native-vulkan+vale-ice`, `native-d3d12+vale-ice`, `guest+vale-ice` |
| `water-tilt` | water while tilting with snapshots skipped: the riverside save (Save110), third person, the frame rate limited to a quarter of the display's against 60 updates a second, a burst tilting down and up; look for water that smears on two-snapshot steps and sharpens on one-snapshot steps; compose it, `native-vulkan+water-tilt` |
| `native-interior` | Dragonsreach: two shots, then Volumetric Lighting's size changes and a coc back out, a shot after each, bursts after the loads; native Vulkan, pinned scene and references |
| `interior-rain` | the CS weather lock's storm outside, in Dragonsreach (a sky-showing interior, where the cell's own weather must stand: no rain) and outside again; 40-frame bursts kept whole, judged by frame-to-frame change; compose it with a mode |
| `first-person-switch` | pov switches back and forth, then first person in an interior, with sun and interior shadow shots; Improved Camera off in every mode; compose it, `guest+first-person-switch`, `native-vulkan+first-person-switch` |
| `harvest` | three plants harvested near the save (`activate`), a shot before and a few after each: a lavender, whose threshold hides the flower, and two mushroom stumps, whose switch selects another child; compose it, `native-vulkan+harvest` |
| `focus-shadow` | Volumetric Shadows' Focus Shadows switched off and on again live, the player in third person in sunlight, a shot each time: off, the actors' shadows come from the sun's cascades only; compose it, `d3d11+focus-shadow`, `guest+focus-shadow`, `native-vulkan+focus-shadow`, `native-d3d12+focus-shadow` |
| `crowd-focus` | crowd-anim's 80 melee bandits around the player in sunlight (no frame limit, no update cap), bursts with Focus Shadows on, off and on again while they animate, then with animation stopped: an NPC whose focus shadow drops out for a frame flickers on its body; compose it, `native-vulkan+crowd-focus`, `guest+crowd-focus` |
| `actor-refs` | whether anything keeps references to actors (`CS_REF_WATCH`): Riverwood, Whiterun with a group of new NPCs for 30 s, a conversation in Dragonsreach, no update cap. No save, so it runs on SE too. Read the `[RefWatch]` lines: `climbing` names a reference whose count only rises, and the stacks say who takes it. Add the plugin under test with `--set 'game.mods_on=[...]'` |
| `shadow-pose` | the autoloaded save's guard fight at 13:00, third person, field of view 110 so the shadows stay in frame, eight 300-frame bursts: a body shadow that loses its skinned pose for a frame spikes in the kept frames; `--set dclf.shadow_skin_audit=true` audits each skinned caster's key slot; compose it, `native-vulkan+shadow-pose`, `guest+shadow-pose` |
| `bfb-player` | the player after `coc Riverwood` and a setpos to Bleak Falls Barrow's terrace (tcl, time stopped, AI off): the move reaches a cell whose category node appears after it, so DCLF must retry the player's subtree until the mirror has it again; the `terrace` shot shows the player in front of the camera; compose it, `guest+bfb-player`, `native-vulkan+bfb-player` |
| `writers` | scene writers DCLF follows through SWF: a shader effect on the player (membrane) and invisibility (refraction) in third person, then removed; compose it, `d3d11+writers`, `guest+writers`, `native-vulkan+writers` |
| `lifetime-churn` | Bandits' 3D rebuilt again and again (`dclf:reset3d`) while they fight, weapon swaps, a killall, and a coc out and back, with `CS_DCLF_LIFETIME_CHECK`; fails when the `[DCLF] engine lifetimes` line reports a refused pointer that named a freed object; compose it, `guest+lifetime-churn`, `native-vulkan+lifetime-churn` |
| `script-fade` | Papyrus Disable with a fade, then Enable before the fade ends (`dclf:script-fade`), logging each root's LOD type; compose it, `guest+script-fade`, `native-vulkan+script-fade` |
| `fade-alpha` | two bandits faded out by `Actor::SetAlpha` (`dclf:actor-alpha`), a capture, then faded back in; the capture's `end/fades.json` has their nodes' `currentFade` and `amountFade` both 0; compose it, `native-vulkan+fade-alpha` |
| `snow-objects` | snow on rocks on the Winterhold coast, clear noon, two shots; compare `d3d11+snow-objects` with `native-vulkan+snow-objects` |
| `shadow-seam` | a forest road near Meeko's Shack, the sun behind the player, a shot, then a low sun with a shot and a capture (the shadow mask at the first cascade's end); compare `d3d11+shadow-seam` with `native-vulkan+shadow-seam` |
| `cascade-seam` | the user's Save118 on a road, the camera as saved: a shot six seconds after world-ready and a DCLF capture; the ground at the first cascade's blend band into the second must stay shadowed as in D3D11; compose it, `d3d11+cascade-seam` (the reference), `native-vulkan+cascade-seam`, `native-d3d12+cascade-seam`, `guest+cascade-seam` |
| `fp-body-ic` | Improved Camera on, first person, the camera pitched down at its body, held still and then turning, with three bursts: the first-person subtree is synced on the game thread only (`no_log` on the off-thread line); its bursts show the plugin's hidden head and back weapons popping in for an update in native, a known defect; compose it, `native-vulkan+fp-body-ic`, `guest+fp-body-ic` |
| `fp-pitch-ic` | Improved Camera on, first person, a pitch sweep between about 14 and 50 degrees down (`mouse sweep-pitch:`) with a 240-frame burst, then a DCLF capture: Improved Camera's near plane follows the pitch there, so the main depth range moves every frame, and the Z-prepass and colour epochs must still rasterise alike (`no_log` on the EQUAL-test warning); compose it, `native-vulkan+fp-pitch-ic`, `guest+fp-pitch-ic` |
| `fp-arms` | an iron sword drawn in first person, held still, turning and running west on the game's auto-move, a shot and a burst in each; while running, the first-person eye trails the world camera by about one update's step, so compare the run shot's sword with d3d11's; Improved Camera off in every mode; compose it, `d3d11+fp-arms`, `native-vulkan+fp-arms`, `guest+fp-arms`, `native-d3d12+fp-arms` |
| `fp-stutter` | `fp-arms`' sword drawn in first person, then a run there and back on the game's auto-move with a 6 s diagnostic capture; the zip's `motion/firstperson.csv` holds each update's first-person eye (from the world camera), each member sample (from its anchor) and each render's placed members (from the drawn first-person eye) and view eye (from the drawn camera); a member's forward column moving from render to render is the weapon sliding on screen. Uneven updates like a busy CPU's: `--set 'saved_settings.Advanced={"Update Rate Cap"=38}' --set 'cs.test_update_jitter="0,8,3,80"'`; compose it, `native-vulkan+fp-stutter` |
| `land-cocs` | five rounds of Dragonsreach and a coc back out, then frustum and occlusion culling: wrong placement rows after cocs (the frame audit names them); native Vulkan |
| `graph-switches` | twelve cocs between Dragonsreach (DCLF's CPU pipeline) and Whiterun (GPU-driven), each attaching staged DCLF graphs at a load hold's release; no shots; `native-vulkan+graph-switches` |
| `menu-scenes`, `menu-scenes-features-off` | the menu scenes in a load and in the world (loading model, inventory item, journal, stats), a shot in each; `-features-off` turns Terrain Blending and Dynamic Cubemaps off at boot, so menu draws must wait for shaders compiled on demand; compose them with `native-vulkan` or `guest` |
| `menu-console-journal` | the console opened and closed, then the journal; the exit bursts fail when the world after a menu is not its settled self (`max_unsettled`), such as objects left pale grey; compose it with `native-vulkan` or `native-d3d12` |
| `menu-door` | a load door the player walks into, which opens the Mist Menu in unpaused world updates before its load starts; a burst through the door, then a shot inside |
| `lod-sway` | Tree Wind on DynDOLOD's object LOD trees: a burst each with the sway on, switched off and switched on again |
| `menu-main`, `menu-main-load`, `menu-loading`, `menu-loadscreens`, `menu-items`, `menu-lockpick`, `menu-book`, `menu-ui`, `map`, `map-local`, `facegen` | the other menus and frame kinds: the main menu, its load, every load screen model, inventory items, lockpicking, a book, the CS menu (`cs-ui-expect`), the world and local maps, RaceMenu's face |
| `loadscreen-woodelf` | the Wood Elf archer loading model forced for every load, shots through the first load and a second one: its face paint, brows and hairline (blended decals) over the face; compose it, `native-vulkan+loadscreen-woodelf`, `guest+loadscreen-woodelf`, `d3d11+loadscreen-woodelf` |
| `missing-plugin` | a save loaded with Quick Start's plugin off, so the game asks whether to load it anyway: shots of the main menu while that message box shows, then exit; compose it, `native-vulkan+missing-plugin`, `guest+missing-plugin`, `d3d11+missing-plugin` |
| `content-quick` | quick for a save whose plugins the profile no longer has whole: the `msgbox` step presses Yes (button 0) on each message box the load opens (activate inactive plugins, then load without missing ones), since keys do not reach them in a lab run; compose it, `native-vulkan+content-quick`, `d3d11+content-quick` |
| `refmap-cells`, `refmap-cow`, `refmap-cow-newgame` | References Map Lock Fix: exterior cells loaded while others unload, the log's `References Map Lock` lines count the lock's lookups and changes. `refmap-cells` flies one leg from the main lab's save (answering its main-menu boxes); `refmap-cow` jumps between Whiterun cells with cow for the 1.7.104 lab (the fly step does not move the player there); `refmap-cow-newgame` starts a new game with coc for a lab without a save (SE). Compose them with a mode; `CS_REFERENCES_MAP_LOCK=0` turns the fix off |
| `lod-handover` | cellfly's flight with a record of what covers each cell (`CS_LOD_COVERAGE`): `lodcoverage.py <run>` counts the cells that LOD and the full objects both draw, the ones neither draws, and squares of ground with no terrain block, with `--worst N` for the places; `--set fly.from_s=60 --set fly.for_s=30` flies a part; compose it, `native-vulkan+lod-handover`, `d3d11+lod-handover` |
| `lod-sprite` | lanterns with a glow sprite and the LOD flag (`data/lod-sprite`) near Whiterun: the player moves away and back, and no loaded cell may keep its LOD (`lodcoverage.py`); compose it, `native-vulkan+lod-sprite` |
| `lod-pines` | 30 s of cellfly's flight from `fly.from_s` (160 s by default: the snowy pines south of Whiterun; 245 s crosses Whiterun) with a shot every 2.5 s and `lod-handover`'s coverage record: LOD and full trees drawn together, in pictures and in `lodcoverage.py`; compose it, `native-vulkan+lod-pines` |
| `tfc-far` | the free camera flown about 115,000 units from the player and held there: the `[Lane] window` lines' passes/s must stay at the near value, or something is updated for the player's place and the camera's in turn |
| `snow-rock` | quick on the user's Save115 (snow near a rock with projected snow, the player under a spider's attack, so god mode and AI off as quick does): its message boxes answered (No to activating plugins with missing masters, then Yes), one shot; the rock's projected snow beside snow-covered land; compose it, `native-vulkan+snow-rock`, `d3d11+snow-rock` |
| `map-local-interior` | the local map in Dragonsreach, opened twice with a shot each time; with local map mods on through `game.mods_on` it checks their reported crashes; compose it, `native-vulkan+map-local-interior`, `guest+map-local-interior`, `d3d11+map-local-interior` |
| `perf-taa`, `perf-dragonsreach` | frame-rate samples between `mark` steps (`start`, `end`); set `game.uncapped = true` for timing; read the `[Perf]` lines and the render thread's stats line; compose them with a mode |
| `gpu-compare` | GPU time per pass and the plain frame time (`[GpuEvents] frame time of window`) in four held scenes: the autoloaded save's meadow, Riverwood's river, Whiterun and Dragonsreach; `CS_GPU_LOAD` makes the GPU the limit in every mode; set `CS_GPU_EVENT_TIMERS=0` for plain frames, or `CS_ORG_RECORDING_TIMESTAMPS=1` for a native mode's passes (it waits between passes, so their sum is above the plain frame); compose it, `native-vulkan+gpu-compare`, `guest+gpu-compare`, or `d3d11+gpu-compare --set env.CS_NATIVE_D3D11=1` for the system's D3D11 |
| `profile-tracy`, `profile-uprof` | CPU profiles of 8 s of `profile-scene` (the autoloaded save outside Whiterun, time stopped, uncapped), reduced to the render thread (see Profiling); compose them with a mode, `native-vulkan+profile-tracy` |
| `flicker-scenes` | a 60-frame burst (see Bursts and flicker) in each pinned still scene: the autoloaded save (grass, trees, shadows), the sky above it, Riverwood's river down and along it (water), Whiterun (shadows) and Dragonsreach (an interior), with `expect.flicker` limits; compose it, `d3d11+flicker-scenes` (the reference), `guest+flicker-scenes`, `native-vulkan+flicker-scenes`, `native-vulkan+flicker-scenes+cap30`, and with `--set game.uncapped=true` |
| `flicker`, `flicker-taa`, `flicker-dlss`, `flicker-none` | a 120-frame burst at the pinned save scene, with that upscale method; `native-flicker*` and `native-d3d12-flicker*` compose them with a mode |
| `texpop` | the ground after a load: a burst from world-ready and three more while texture windows upgrade, `dclf:tex-stats` before and after a settled shot (feedback reports, upgrades); compose it, `guest+texpop`, `native-vulkan+texpop`, `native-d3d12+texpop` (d3d11 has no DCLF) |
| `loadframes` | one-frame defects after a load: two 150-frame bursts from world-ready, AI and combat off; the player's sheathed sword and arm draw another pose for one frame near snapshot 235-250 when two games load at once (start two runs together); compose it, `native-vulkan+loadframes`, `guest+loadframes` |
| `loadflicker` | held weapons drawn wrong for one frame a couple of seconds after a load (the player's, guards', spawned bandits'): one 300-frame burst from 100 frames after world-ready (the first few seconds) on the autoloaded save with AI on, every PNG kept, then exit; compose it, `native-vulkan+loadflicker` |
| `flicker-watch` | an interactive flicker hunt (see Flicker watch): god mode at the autoloaded save, then a person plays while every frame is scored, until they close the game (`run.interactive`); compose it, `guest+flicker-watch --set dclf.parity=true` |
| `river-flicker` | 120-frame bursts down at Riverwood's river and along it |
| `river-match` | `river`'s two shots with the player held on the dock at z -153 by `tcl`: native sinks through the dock (vis-defects item 4), so plain `river` shots put native's camera 67 units lower and do not compare between modes; compose it, `d3d11+river-match`, `guest+river-match`, `native-vulkan+river-match` |
| `dragonsreach-bursts` | Dragonsreach and eight 300-frame bursts, scored for one-frame breaks (broken repeat renders); compose it, `native-vulkan+dragonsreach-bursts`, and with `--set dclf.cull=frustum` it breaks more often |
| `skin-partitions` | skins with 12 and 25 partitions, LOD bytes and 100 bones against the armour they were cut from, body parts under boots and gauntlets, membranes on them and on a RaceMenu-morphed body, the inventory, a decapitated bandit, and trees with a partition per LOD level; run `data/make_skin_meshes.py` first; compose it, `native-vulkan+skin-partitions` |
| `membranes-run` | a spell effect's glow on a moving body: a burning effect on the player while it runs in third person, with two bursts; look for glow that leaves the body or has holes; compose it with `cap30`, where most renders blend two poses, `native-vulkan+membranes-run+cap30` |
| `membranes-fp` | membranes in first person: Ebonyflesh's shell on bare arms, in third person, back in first person and off, then Detect Life's shader, an enchanted weapon, and Flames and a bound battleaxe (blended) over the shell; the shell must lie on the arms as in `d3d11+membranes-fp`; compose it, `d3d11+membranes-fp`, `native-vulkan+membranes-fp`, with `--set 'env.CS_DCLF_PIPELINE="cpu"'` for the CPU pipeline |
| `membranes-fp-swing` | Ebonyflesh's shell on the first-person arms while the player turns, punches and swings a sword, six bursts, all PNGs kept; look for a shell that leaves the arms, has holes or misses a frame; compose it with `cap30`, where most renders blend two poses, `native-vulkan+membranes-fp-swing+cap30` |
| `forward-overlap` | blended objects that overlap: the glass of the alchemy lab in Arcadia's Cauldron, two shots and a burst; compare the shots with another build's; compose it, `native-vulkan+forward-overlap` |
| `cap30` | the update-rate cap at 30, no steps: compose it after a scenario, `native-vulkan+flicker-scenes+cap30` |
| `cadence-still` | the cadence shot comparison's steps: god mode, AI off, time stopped, a shot in Dragonsreach and one in Whiterun once each settled; `cadence.py` (below) runs it with the cadence off and on |
| `core-validation` | Vulkan's core validation over the start location, the menus, the upscalers, a resize, cell loads and a short flight; any validation error fails the run (dclf-validation.md, "The Vulkan validation layer"); compose it, `native-vulkan+core-validation` |
| `latch-census-short`, `vram-all`, `native-tour`, `native-d3d12-tour`, `native-validation` | ORG tours |
| `rx6600-*`, `sky-river-org1` | the perf and sky scenarios |

**God mode.** `game.god_mode` (on in `base.toml`) puts a console `tgm` at world-ready, frame 0, before a config's first
world-ready step, so no run's player is hurt. A config that sends `tgm` itself keeps its own, since a second one turns god
mode off. A config with steps but none at world-ready gets none: a step waiting for a milestone that never comes would fail
the run.

**Pinned scenes.** The autoloaded save (CSLabCalm) has no fight, but its guards and animals still move and its clock and weather
run, so unpinned shots depend on timing. The suite configs pin the scene before their shots (`update-cap30.toml` and `first-person-switch.toml` show the steps): god mode (`tgm`), AI and combat off (`tai`,
`tcai`), the player back at the save's position and heading, health restored and the Health Low tutorial closed, 13:00 with
timescale 0, and the weather locked (rain, cloud-shadows, sky-native and screen-blood keep their own weather, hours or fight). Two
native runs then agree closely enough for reference shots. A new config with shots should pin its scene the same way.

**Test-only files.** `game.data_files = ["<name>", ...]` copies each `tools/cs-test/data/<name>` folder into the slot's Data for
the run (the next slot build deletes them): `fx-adapt` is a plain Effects11 preset with an adaptation (loose `enbseries.ini` and
`enbseries/`, which Effects11's legacy preset reads from Data), `storm-tamriel` puts Physical Sky storm instances in Tamriel
(`storm-tamriel.toml`), `ps-assets` holds a synthetic voxel cloud and local cloud map (`clouds-assets.toml`; written by
`data/make_ps_assets.py`), `skin-meshes` the game's iron cuirass with its skin cut up in ways no game mesh is
(`skin-partitions.toml`; copies of game meshes, so the folder is not in the repository: `data/make_skin_meshes.py` makes it). A plugin at such a folder's root is enabled for the run, as a `mods_on` mod's is:
`isw-dragonsreach` gives Dragonsreach the cell flags Interior Sun needs, which no cell of the lab's plugins has, and a window rule
(`interior-sun-windows.toml`, `interior-sun-openings.toml`; the plugin is written by `data/make_isw_plugin.py`, the rule's lattice mask by `data/make_isw_mask.py`).

**Timing runs.** `game.uncapped = true` turns SSE Display Tweaks' frame limit off for the run (a slot-only override) and makes the
run exclusive. Dev-Fast builds are /Od: say so when quoting their frame rates.

A step after a coc or a `load` is anchored at that load's `world-ready` instead (see Steps).

### Steps

- `at` is a milestone or `previous`. A milestone anchors the step at its first occurrence at or after the previous step ran.
  Every load records `load-start` and `world-ready` again: every load calls ServingThread::SetLoadingScreenActive, which
  the runner counts (a coc nearby calls only its false half and shows no loading menu, so `loading-screen` is recorded only
  when the menu shows). A `player.setpos` is not a load. So a step after a coc or `load` uses `at = "world-ready"` with
  `frames` to settle: 400 for a shot (120 still fell inside the fade-in at full frame rate), more where the scene needs it. Counting frames from the coc with `previous` lands on the loading
  screen or the fade-in when the load is slow.
- A step waiting for its milestone while the world is ready and no load is under way fails after `wait_s` (else
  `timeouts.step_wait`): `step N: waited 60 s for world-ready after the previous step, and no load started` (a coc to where
  the player already stands moves nothing, so it is not seen as a load). Through boot, compiling, a load or a menu the phase
  timeouts time the wait.
- `wait = "defines"` holds until a Shader Defines change's pipeline rebuild finished and a frame revision adopted it (graph
  modes; passes at once in d3d11).
- `wait = "elapsed"` is a pause: the step holds until `wait_s` seconds (required) have passed since it began waiting, for a
  mark a fixed time after a milestone rather than a number of updates (sched-census's `still`).
- A step after a `shot` holds until the shot is saved (timeout as for `await`). A run's first shot waits several frames for
  the revision that switches its copy in, so a coc right after it would otherwise capture the loading screen.
- `await = "adopted"` holds a step until the frame revision that holds the previous step's writes is adopted. Two frames after
  the previous step ran, the game reads the newest variable serial and holds until the adopted revision carries it. `frames`
  still counts first. A timeout uses `wait_s` (else `timeouts.step_wait`) and fails the run. In plain D3D11 mode it holds at once.
  It is the only value; anything else is a config error.
- `do = "call"` runs a feature's registered test command (`Testing::RegisterFeatureCommand` in the game). Its `arg` is
  `<owner>.<name>` or `<owner>.<name>=<arg>`; owner and name are letters, digits, `_` and `-`. The render graph's commands
  have owner `org`: `call org.rebuild`, `call org.reload-shaders=all`. They are also steps of their own, `do = "org:rebuild"`.

### Flight segments

`do = "fly"` carries the player along a path (`<signal>:<speed>:<height>:x,y;...` or `...:random:<seed>:<legs>`) and gives
`<signal>` at its end. Its flight time is the distance along the planned path over the speed. Trailing options replay part of it:
`:from=<s>` warps to the path's point at that flight time, holds there until the cell is attached with land and `settle=<s>`
seconds more (default 10), then flies on; `:for=<s>` ends the flight (and gives the signal) after that much flight time;
`:start=<signal>` is given when the player starts moving, so a step can wait for it (`wait = "signal:2"`, with `wait_s` long
enough for the warp); `:marks=<signal>@<s>,<signal>@<s>` gives each signal once the player has flown that many seconds of the
segment, so steps can depend on the place and not on the machine's pace. A random path comes from the player's position when the step runs, so a segment follows the full flight.

From the command line, the `[fly]` table adds the options to the config's fly step: `--set fly.segment=N` flies seconds
`N * segment_s` to `(N + 1) * segment_s` (`fly.segment_s`, default 20); `fly.from_s` and `fly.for_s` give them directly;
`fly.settle_s` sets the settle. `python -m cstest.flightpath <run> [--events]` maps a run's FlickerScope events to flight time
and segment (by each frame's eye in `fingerprint.bin`, walking forward along the path from the log's `fly:` line) and prints the
`--set` that replays each segment. `flickerscope-cellfly` and `flickerscope-cellfly-inject` start their scope with the flight
(signal 2).

### Census

`run.census = true` records the CPU scheduling census beside the run (`threads.py record --pid`, from the watch's first sight
of the game until it exits; about half a CPU) into `census.jsonl` in the run folder. A census run is exclusive. After the run,
`threads.py report` splits it at the test marks (the stall probe's `stall-updates.csv`, so turn on `cs.stall_probe`) and
`result.json`'s `sched` has, per segment:

- `i1`: the game's runnable threads at its class's normal priority or above against the CPUs it may use (`cpus`): mean,
  95th percentile, the worst second's 95th percentile, and the share of samples above the CPUs;
- `i2`: the ready share (runnable, waiting for a CPU) of each frame-critical role, and of Skyrim's serving thread;
- `top`: the busiest threads.

Over the whole run, `i3` lists the CS, ORG and OMS threads with 0.01 cores or more that match no row of
`data/thread-roles.json` (the inventory's roles: by name, by the creating frames the identification pass found, or by
Skyrim's thread procedure), and the busy threads nothing identified. `i4` is `cpu_load`: quiet when no second was
saturated by other processes. The summary line gets a clause with the worst over-subscription, the worst frame-critical
thread and the unknown threads. The report as text is `census-report.txt`.

`[expect.sched]` fails a passed run that breaks a limit: `over_share` (I-1's share of samples above the CPUs),
`p95_over_cpus` (how far the worst second's 95th percentile may be above them), `ready` (I-2, per frame-critical thread),
`unknown_threads = true` (I-3), `min_segment_s` (shorter segments are reported, not checked; default 5). When only I-1 or I-2
limits broke and other processes saturated the CPUs, the outcome is `inconclusive`, not `failed`.

`run.affinity = N` limits the game to its first N logical CPUs from its start (a low-core simulation): the loader starts
suspended, limited and then resumed, and the game inherits the limit, so CS's scheduler, which sizes itself at Main's init,
sees N CPUs. Every passed run also checks the CPU count in the log's `[Scheduler] oneTBB: N CPUs` line against the affinity
(or the machine's CPUs): a scheduler sized for other CPUs fails the run. Other pools that read the machine's CPU count
(`hardware_concurrency`) still see every CPU. It works without the census too.

A new CS, ORG or OMS thread needs a name (`SetThreadDescription`, or `org::NameCurrentThread`) and a row in
`data/thread-roles.json`.

### Log lines

`expect.no_log` lists substrings that fail the run if they are in Community Shaders' log or DXVK's; `expect.log` lists substrings
that fail a passed run if neither those logs nor a mod's own log (`skse/` in the run) has them. Name a check's success line in `log`: a check that never ran logs no
failure. A layer's list replaces the one of the config it extends. The lines in `ALWAYS_NO_LOG` (`cstest/runner.py`) fail every
run, such as a render area larger than its attachments.

### Hooks native does not reach

In a native run the game checks at exit that every hook declared as reached (`src/Utils/NativeHooks.h`) ran while the world was drawn.
`status.json`'s `report.native_hooks` lists the `missed` ones, also logged as `[Native hooks] ... never ran while the world was drawn`, and in
`not_seen` those that need something the run did not have, with what it is. It does not fail the run.

### Graph frames

`[expect.graph_frames]` checks, after a passed run, which clients ran on the render graph:

```toml
[expect.graph_frames]
min = { "cs.ssgi" = 300 }   # at least this many frames on the graph
```

- The game writes `report.graph_frames` into its status file at exit: frames since start, and per client its graph frames
  and first graph frame. A client that never ran is absent (0 frames). A ported client that reaches its D3D11 path in a graph
  mode raises a tap error (`D3D11 path in a graph mode`) at the site instead.
- A run without the report fails (a Release build or an older build). A run with `CS_ORG=0` (plain D3D11) skips the check.
- Each failure is one clause: `cs.ssgi ran on the graph in 12 frames, at least 300 expected`.
- `result.json`'s `graph_frames` has the expectation, the report, the failures and why it was skipped.

### Reference shots

`expect.shot_refs` names shots that must look like a kept reference. A run whose shots are grossly wrong fails, even
when the game said "passed" (a world drawn in one corner of the screen breaks
nothing the game itself checks).

```toml
[expect]
shot_refs = ["start"]   # about 30 configs set it (grep shot_refs configs/); menu-main has none (random mist)
```

- The reference is per run name and shot: `native-vulkan+quick/start` and `guest+quick/start` are separate. `refs.json`
  (in the repo) maps each key to a PNG's sha256 and the run it came from. The PNGs are in `<root>\refs`,
  named by their sha256. `CS_TEST_REFS` moves the manifest.
- `ref accept <run>` makes a passed run's shots the references: the config's `shot_refs` (else every shot), or `--shot`.
  Nothing accepts a reference by itself. Look at the shots first, and commit `refs.json`.
- `ref check <run>` compares a run's shots with their references, as the run's own check does. `ref check <png> --against <x>`
  compares one PNG with another PNG, a run's shot of the same name, or a manifest key. The exit code is 0 when it passed.
- A shot without a reference is logged with the `ref accept` line to run, and does not fail the run. A reference missing
  from the store, or an unreadable shot, fails it. `--set expect.shot_refs=[]` turns the check off for one run.
- `result.json`'s `shot_refs` has, per shot, the measures, the tile map and the failures.

The check is coarse on purpose (`cstest/shotref.py`). Two runs of one build differ a lot in these scenes: the fight's
camera angle, NPCs, Health Low popups, motion blur, eye adaptation. Each shot becomes a 96x54 grid of cell lightness
(the square root of the mean luma, so dark scenes keep their detail), grouped in 16x9 tiles. A tile is wrong when its mean
moved by more than 56 (dark, bright), or its detail (the spread of its cells) collapsed (flat) or appeared (busy). A shot
fails when more than 23% of its tiles are wrong, or its mean lightness moved by more than 20, or it is black or white.
The failure says how many tiles of which kind and where, for example
`shot start: 89 of 144 tiles wrong: 49 dark by 86 (x 0-1320, y 0-720), 39 flat (detail 1.3, reference 20.4; x 0-1920, y 0-1080)`.
The thresholds come from 741 good pairs and 525 quarter-frame pairs.

### Objects in a capture

`expect.capture_drawn` fails a passed run whose newest capture shows objects in view that the GPU-driven depth pass never
drew (`cstest/capturedrawn.py`). The run needs a `capture` step.

```toml
[expect.capture_drawn]
under = "SkinnedTree"   # the slots with a node of this name in their parent chain
max_missing = 5         # the most in view with no depth draw
min_open = 50           # the fewest in view, so a camera looking elsewhere fails
```

- A slot is in view when its bound centre projects into the capture's depth picture with nothing nearer at that pixel but
  its own node's leaves. It is missing when the depth pass has no draw for it (`mesh/draws.csv`).
- Guest captures have no slot table (`shadows/slots.txt`), so the check is skipped there and the summary says so.
- The summary adds `capture: <missing> of <in view> in view undrawn`, and `result.json`'s `capture_drawn` has the counts and
  up to five missing slots.

### Shots that must match

`expect.shot_pairs` fails a passed run when two of its shots that must show the same picture do not: one view drawn two ways,
switched with a test command in between. The region is cut into 24-pixel cells, and the pair fails when more than `max_off`
of them (default 0.02) moved by more than `cell_off` (default 12, of 255) in a channel's mean, or when the region's mean moved by
more than `max_mean` (default 4). `min_off` turns it around, for a pair that must differ.
`exposure = true` first scales each channel of the second shot to the first one's mean in the region, for a pair whose surroundings
change the eye adaptation:

```toml
[expect.shot_pairs.near]
a = "near-pages"
b = "near-direct"
region = [0.0, 0.5, 1.0, 1.0]  # left, top, right, bottom as shares of the picture
```

### Cut-out objects in a capture

`expect.capture_cutout` fails a passed run whose newest capture shows alpha-tested objects drawn as solid cards in the
GPU-driven depth pass (`cstest/capturecutout.py`). The run needs a `capture` step.

```toml
[expect.capture_cutout]
name = "leaves"      # the alpha-tested objects whose own node has this name
max_interior = 0.75  # the largest share of an object's pixels with the same draw on all four sides
min_pixels = 2000    # the fewest pixels an object must cover to be judged
min_objects = 3      # the fewest objects judged, so a camera looking elsewhere fails
```

- Cut-out leaves leave holes and ragged edges, so their interior share stays low (0.1 to 0.5 at nwl-leaves' spot); a card
  whose alpha test was lost covers whole triangles and measures over 0.9.
- The summary adds `cut-out: <solid> of <judged> solid, worst interior <share>`.

`expect.streaming` checks the run's `dclf:tex-stats` samples, numbered from 1, and its `dclf:tex-dump=<name>` files (`cstest/streaming.py`):

```toml
[expect.streaming]
settled = [1, 2, 5, 6]   # at most max_over MiB over the target and max_spilled MiB in system memory
tight = [3, 4]           # the target is out of reach: within the budget itself
max_over = 64
max_spilled = 32
still = [[1, 2]]         # at rest between the two: at most still_windows go up and as many down
still_windows = 16
returns = [[2, 6]]       # the later sample is as sharp as the first
max_behind = 2           # textures on screen coarser than asked for, in every dump
```

`expect.capture_sections` fails a passed run whose newest capture's `manifest.json` says something else of a section
(`cstest/capturesections.py`). Each value is the text the section's state starts with. An empty one means the section must not be there.

```toml
[expect.capture_sections]
"frames.csv" = "ok"
"test never" = "timed out"
```

`expect.capture_files` fails it when a file of that capture does not hold what it should. Each value is a list of regular expressions, `^` and `$`
match at the file's lines, and one that starts with `!` must not be found.

```toml
[expect.capture_files]
"history/events.tsv" = ['^-[\d.]+\t\d+\tbuild\tattached\t', "!refused"]
```

`expect.capture_engine` checks its `engine/` folder (`cstest/captureengine.py`): every file is there and each update's parts add up to its interval.
`updates` is the least number of updates. `wait_ms`, `wait_call` and `wait_owner` describe the wait a `main-wait` step made.

```toml
[expect.capture_engine]
updates = 60
wait_ms = 25
wait_call = "WaitForMultipleObjects"
wait_owner = "CommunityShaders.dll"
```

### A session before the run's own

`[first]` plays another game before the run's, in the same slot and with the same files, for what a game finds of the one before it. It is the
same game with `first.env` on top and `first.steps` for its steps. It may end in any way: by itself, or killed once its log holds
`first.kill_at_log`. After `first.timeout_s` (180) without an end the run is `not-run`. Everything the run checks is the second game's; the first
one's log is kept as `first-CommunityShaders.log`.

```toml
[first]
kill_at_log = "[HANG] wrote"

[first.env]
CS_TEST_HANG = "5"
```

### Bursts and flicker

A `burst` step captures consecutive rendered frames on the render side, for flicker that lasts one frame (screen captures are too
slow for that, and shots are about a dozen frames apart because each waits for its readback).

```toml
[[steps]]
at = "previous"
frames = 300
do = "burst"
arg = "river:60"        # <name>:<count>[:grid][@<target>], a count of 3-600; grid: no PNGs

[expect.flicker]
max_spike = 20          # the worst tile spike, 8-bit luma
max_tiles = 8           # tiles with two or more flicker events
min_frames = 50         # optional: frames with a grid

[expect.flicker.bursts.river]
max_spike = 35          # optional: one burst's own limits, over the shared ones (real motion, documented in the config)
```

- `@<target>` (bursts and `shot` steps) captures an engine render target as the frame left it instead of the frame: an index into
  `RE::RENDER_TARGETS`, or framebuffer, main, normal, motion, shadowmask, sao, indirect, vl or ssr. In the deferred path the
  G-buffer is indirect (68, albedo), 69 (specular), 70 (reflectance), 71 (normal and roughness), 72 and 73 (masks), drawn at the
  render resolution in the target's top left. A target with no memory in the graph modes (`EngineTargetSet`'s unbacked set: sao
  in native, whose image-space port draws into its own textures) fails the step with the reason, since capturing it would be fatal.
  A target with no texture that frame (vl in native) is not captured: the frame is, and `burst.json`'s `source` says so.

- `max_unsettled` (a share, 0-1, usually per burst): from frame 1 on, the share of 40x40-pixel tiles whose mean luma is more than
  20 off the burst's last frame may not pass it. For bursts of a still scene taken as a menu closes: a wrong state that holds
  for many frames does not come back at once, so the flicker spike misses it. The result's `unsettled`
  names the worst frame and how many frames had more than 5% of the tiles off.

- The game (`src/Features/Screenshot/Burst.*`, `ScreenshotFeature::StepBurst`) takes the next Presents from the first that renders the
  step's snapshot or newer, one capture a Present. Graph modes (guest and native) copy each frame into a ring of twelve readback
  buffers on the render graph; plain D3D11 uses staging copies. Nothing waits for the GPU. A frame that cannot be taken (the ring
  full) is skipped and listed, never copied with D3D11 in a graph mode.
- Each frame is labelled with its Present, render frame, snapshot and whether it repeats the previous frame's snapshot, so repeats and
  fresh renders are told apart. The screenshot worker reduces it to a 240x135 grid of cell lumas (8x8 pixels at 1080p) and saves a
  PNG unless the arg ends in `grid`.
- `<run>/bursts/<name>/` holds `burst.json` (frames, skipped frames, the median frame time before the burst), `grid.bin` and the PNGs.
  The harness keeps the first frame's PNG and those around the three worst tiles' spikes, and deletes the rest. `keep_pngs = true`
  in `[expect.flicker]` (or one burst's table) keeps them all, for looking through frames by eye.
- The step after a burst waits until its files are written (as after a shot).

`cstest/flicker.py` scores each burst in 40x40 pixel tiles (48x27 at 1080p), in 8-bit luma:

- **change**: a tile's mean absolute change from one frame to the next. Motion, noise and flicker all raise it.
- **spike**: a jump that comes back. For each cell and each frame, the value held for one or two frames against the frames before
  and after: when it is above both or below both, the smaller of the two jumps, less what did not come back. Camera motion and eye
  adaptation move one way and score nothing. A tile's spike is its cells' mean.
- A tile has an **event** at each one-frame spike over 6, and at each two-frame hold over 6 that is not made of one-frame spikes. It
  **flickers** with two or more events; a single broken frame has events but flickers nowhere, so `max_spike` catches it. The burst reports the worst spike with its tile and frame, the
  flickering tiles, the noise floor (median spike), the frame-mean spike (the whole frame pumping), a tile map (`#` flickering, `+`
  one event, `o` over 3) and the frame time before and during the burst (`slowdown`).

`result.json`'s `flicker` has every burst's measures and the failures; the summary line gets one clause per burst, for example
`burst river: spike 53.84 at 1400,560 f49, 68 flickering tiles, change 0.6, x1.07 frame time`. Score a run again with
`python tools/cs-test/cstest/flicker.py <run folder or burst folder>`.

Calibration: d3d11 and guest at the `flicker-scenes` scenes have a noise floor
of 0.01 and a worst spike of 14.8, Riverwood's turning water wheel at 25 frames a second, with 3 tiles flickering; every other scene
stays under 4.6. A flickering river reaches 54 with 68-138 tiles. The configs use `max_spike = 20`, `max_tiles = 8`.
Capturing costs native and d3d11 1-16% of the frame time (Dev-Fast) and guest up to 60%: compare `pre_frame_ms` and
`burst_frame_ms` before reading a pacing-sensitive result.

Bursts after loads: cadence-drop-cells, native-interior, land-cocs, native-tour and
first-person-switch burst from `held-frame` (or `load-start` after a nearby coc, whose Presents are held) through world-ready; the
save's load is burst after the pinned steps stop the guard fight, which flickers in every mode. Frames whose present a load hold
keeps back are never on screen and are not taken. Plain D3D11 has no `held-frame`.

### Flicker watch

A `flicker-watch` step (`arg = "<name>[:<threshold>][:record]"`, threshold 1-255, default 20) is a burst with no end, for interactive runs.
From the next Present on it reads back every rendered frame until the game exits and scores each one on the screenshot worker as it
arrives, against the frames just before it. A cell spikes when it was steady, moves away for one or two frames and comes back: the
burst spike above, less the largest of how much the cell moved across the hold and in the frame before and after it, so continuous
motion (foliage in the wind, a turning camera) scores nothing. A tile's spike is the larger of its cells' mean and the same spike of the
tile's mean luma: under motion every cell changes each frame and its own spike is subtracted away, while a region that darkens as a
whole still moves the tile's mean. A frame whose worst tile spikes over the threshold is an **event**:

- a `[TEST] flicker watch <name>: event N: spike S held H frames at x .. y .., T tiles over ..` line in the log;
- a line in `<run>/bursts/<name>/events.jsonl` (the spike, hold, worst tile, tiles over the threshold and over half of it, and the
  frames' Presents, render frames, snapshots and repeats);
- for the first 300 events at least 30 frames apart, PNGs of the frames involved in `e<number>/` (`before2-p<present>.png`,
  `before-…`, `held-…`, `held2-…`, `after-…`, `after2-…`).

Each capture records the drawn camera (eye and view rows). A spike over frames where the camera itself moved away and came back (a
camera shake, a look back and forth), or moved more than 2 game units or about 20 pixels of turn in a frame, is no event: luma alone
cannot tell it from flicker, so it is only counted. Stand still or move slowly where the flicker shows. Every 600 frames
the log gets a running count, with those camera spikes. Without `record`, nothing else is kept, so a watch runs for as long as the game does. A change of capture
source (the HUD, a menu's frame) starts the window again instead of scoring. The watch takes the Presents for good: a later shot (a
`shot` step, the sun trace's mask shots) takes its Present from it, which the watch skips and lists, and a later `burst` step is a
config error (the game drops one asked for anyway, with an error). The run's summary lists each watch's worst events (`flicker.watch_lines`), `result.json` has them under
`flicker_watch`, and `python tools/cs-test/cstest/flicker.py <run>` prints them again.

**Flicker under a moving camera.** The watch's spike needs a steady view: in third person the eye orbits the player and moves
every frame, a flicker can hold three Presents (a snapshot, its repeat and the next), and a turn of a degree or more a frame makes
every textured tile spike. For a defect seen while turning, script a camera path that comes back to the same views, a
`do = "mouse"` step with `arg = "sweep:<counts>:<frames>:<passes>"`: from the current heading it turns half a pass
one way, then `<passes>` passes of `<frames>` game frames back and forth, then half a pass back to where it began, `<counts>` mouse
counts each frame (35 is about 1.6 degrees at the default sensitivity); `sweep-pitch:` is the same up and down, positive counts down.
It runs on the game frames by itself, so a step that waits
(a burst writing its files) never stretches it; `mouse rate:` does not stop until a later step stops it. Native modes send the counts
through the input thread, as a mouse would; guest and D3D11 add them to `look`'s one-poll step, and turn about as far. Add `:record`
to the watch: every scored frame's grid goes to `<run>/bursts/<name>/record/grid.bin` and its labels and drawn camera to
`record/frames.jsonl` (about 64 KB a frame), both flushed every frame, since the game exits without closing them.
`python tools/cs-test/cstest/revisit.py <run>` then compares each frame with the other frames drawn from the same camera (eye and
view rows within 0.003) and lists the frames where 40 or more tiles are more than 10 off their view's median, with the region, its
luma ratio and the Presents. It exits 1 when it finds any.

`run.interactive = true` is for runs a person plays: once the world is ready, `run.timeout_s` and `run.stall_s` no longer end the run,
and the game closing ends it as passed.

### FlickerScope

A `flicker-scope` step (`src/FlickerScope/`) finds one-frame flicker under a moving camera. It keeps the last frames on the GPU, aligns
them to one view with the motion vectors, and reports the places that change and come back within a few frames. Only the flagged
8x8 cells are read back, so it can run through a whole flight. Graph modes only, and not in Release builds.

```toml
[[steps]]
at = "previous"
frames = 60
do = "flicker-scope"
arg = "fly"             # <name>[:<option>]...

[[steps]]
at = "previous"
frames = 600
do = "flicker-scope-stop"
arg = "fly"             # writes summary.json; the exit step stops every instance too

[expect.flicker_scope]
max_events = 0          # optional limits: also kinds, instance, min_recall, max_false_per_min, deterministic_vs
```

| Option | Meaning |
|---|---|
| `source=<target>` | What to watch: `clean` (the frame before the UI, the default), `main`, `normal`, `motion`, `shadowmask`, `sao`, `indirect`, `vl`, `ssr`, or an index into `RE::RENDER_TARGETS` |
| `motion=mv`, `camera` or `none` | How frames are aligned: motion vectors (the default), depth and camera (exact for what doesn't move), or not at all (a still view, shadow maps) |
| `hold=<1-8>` | The longest change that still counts as flicker, in frames (default 3) |
| `floor=<f>`, `ratio=<f>` | The smallest change that counts (default 0.05) and how far over the place's usual noise it must be (default 4) |
| `area`, `strong`, `minratio`, `blink`, `isolation`, `warm`, `scale`, `depth` | The finer gates; `Desc` in `FlickerScope.h` explains each |
| `inject[=<seed>]`, `period=<frames>`, `kinds=<bits>` | Draws known artifacts into the instance's own copy, to measure how many it finds. The shown frame stays clean |
| `record` | Keeps every readback in `features.bin`, for the replay in ORGModuleServices' `tests/FlickerScope` |

Each instance writes `<run>/flickerscope/<name>/`: `events.jsonl` (kind, how many frames it held, strength, rectangle, the frames'
presents and snapshots, the camera), `crops/` (a strip of the frames around an event), `summary.json` and `fingerprint.bin`. The kinds
are `local`, `widespread`, `flash` (the whole frame's brightness) and `blank`. An event with `near_hold` is probably something passing
close to the eye.

From `tools/cs-test`:

```
python -m cstest.flickerscope <run>... [--watch <name>]    # events, strongest first; --watch compares with a flicker watch
python -m cstest.flickerdiff <run A> <run B>               # which events come back in a second run
python -m cstest.flightpath <run> [--events]               # which flight segment they are in
```

Configs: `flickerscope-scenes` (still places), `flickerscope-cellfly` (a flight, with a watch beside it), `flickerscope-static` and
`flickerscope-cellfly-inject` (recall with injected artifacts).

### Snapshot detectors

The game writes two more reports at exit: `report.engine_reads` (live engine reads per world frame, by category and feature;
`src/Snapshot/EngineReads.h`) and `report.engine_render` (engine render calls per frame by kind and call site, once the call
sites are installed with `env.CS_SNAPSHOT_DETECT=1`; `src/EngineZones.h`). `result.json`'s `detectors` summarises both and the
summary line ends with them, for example `(live engine reads 2100/world frame; engine render calls 85/world frame)`. With
`CS_SNAPSHOT_DETECT=1` the log has the full tables (`[Snapshot]` and `[EngineZones]` lines) at each load and at exit; the
`snapshot:detect` step logs them on demand.

### Prefs INI

`[prefs_ini]` sets values in the slot's `SkyrimPrefs.ini` for one run. Its tables are the file's sections.
Use it for a pref the engine reads only at boot, such as `bSAO_CS_Enable:Display`.

```toml
[prefs_ini.Display]
bSAO_CS_Enable = true
```

- The slot's INIs are copies of the game's (the profile's own with LocalSettings=true, else Documents). Names match without case;
  a missing key or section is added.
- Bools are written as 1 and 0, other values as they are.
- `[game_ini]` does the same for `Skyrim.ini`, for settings that are not prefs (`bEnablePlatform:Bethesda.net`).

### Saved settings

`[saved_settings]` is merged into the slot's saved settings (`SettingsUser.json`) for one run. Its tables are the
file's own sections: a feature's display name (`"Screen Space GI"`, `"Light Limit Fix"`) or `"Disable at Boot"`. Each must be a table.

```toml
[saved_settings."Screen Space GI"]
Enabled = true
```

- The start is the copy MO2 would serve: overwrite's, else the staged mod's, else nothing. A file that does not parse stops the run.
- MO2's files are never written. The next run's slot build puts the slot's copy back.
- Tables merge key by key, at any depth; other values are replaced. `--set 'saved_settings.Screen Space GI={Enabled=true}'` sets a whole section.

## Cadence shot comparison

`python tools/cs-test/cadence.py --stage <stage> [--mode native-vulkan] [--config cadence-still] [--cadence repeat:3 --cadence drop:3] [--label <prefix>]`
runs the config twice with the cadence off (the noise floor between two normal runs), then once per cadence, one run after the
other, and compares the shots. `--runs <normal A> <normal B> <cadence run>...` compares runs that already ran. Steps count game
frames (snapshots), so every run takes its shots at the same game time. Per shot it prints the mean channel difference and the
share of pixels over 8 against both normal runs, and the snapshot each shot rendered. A cadence shot passes when its difference
from the nearer normal run is at most twice the floor, or the floor plus 1.5. The exit code is 0 when every run passed and every
cadence shot is within the noise.

## PresentMon

`--set fg.presentmon=true` samples the game's presents per second from the PresentMon service (Intel PresentMon's SDK; the console
PresentMon needs elevation). Each second goes to `presentmon.jsonl` in the run folder. `result.json`'s `presents` has the medians,
and over the `[FGTEST]` seconds in which FSR-FG presented, PresentMon's presents per second and their ratio to the rendered rate
(`fg_multiplier_median`).

## Profiling

`[profile]` runs CPU profilers over a window that starts when the step after `mark <profile.mark>` begins (default `start`) and
lasts `profile.seconds` (default 8). A profiling run is exclusive and a timing run. Everything goes into `<run>\profile\`, and
`result.json`'s `profile` has the numbers.

- `profile.tracy = true`: a Tracy capture (`tracy-capture`, Tracy 0.15's tools from `CS_TEST_TRACY_DIR` or the usual folders).
  `tracy-render.txt` ranks the render thread's zones by self and inclusive time a frame; `tracy-tree.txt` is its call tree.
- `profile.uprof = "<config>"`: an AMD uProf collection of the game (`AMDuProfCLI collect --config <config> --pid`: `tbp` for
  timer samples, `ibs` for instruction-based sampling, which needs the hypervisor off). Call stacks are collected through
  frame-pointer-omitted code unless `profile.call_graph = false`. The session is translated to DuckDB databases and read by
  `cstest/uprofdb.py` (`pip install duckdb`) into `uprof-render.txt`: the render thread's self and inclusive time a frame, an owner
  rollup, its call tree, and for `ibs` each function's cycles an op, branch mispredicts and L1 data misses.
- `profile.window = "<zone>[,<zone>...]"`: uProf samples only while one of these zones is open (`CS_UPROF_WINDOW`,
  `src/Utils/UProfWindow.h`): the collection starts paused and CS resumes it through uProf's profile controller. The zones are
  BasicTelemetry scopes (the render graph's `BT_ZONE_SCOPE`s) and `UProfWindow::Scope`s; `CS.Native.RenderHalf` is the native
  render thread's frame. Resume and pause land a little late, so name zones that span a frame region. Needs a non-Release build
  made where uProf is installed.
- `profile.focus = ["<name>", ...]`: function name substrings; the report merges every call path through each into one subtree.
- `profile.functions`: rows in the uProf tables (default 60).

`python -m cstest.profile <run folder> [focus ...]` reduces a run's kept capture and session again, with other focuses;
`python -m cstest.uprofdb <session folder> <thread id> [focus ...]` reads any uProf session.

## Schema

`switches.json` is the schema: a copy of the game's switch dump. The game writes the dump from its one switch table,
`kSwitches` in `src/Testing/SwitchRegistry.cpp`, and DCLF's features' registered switches. cs-test reads only the copy,
so it works without the game.

- A row with a `key` is a typed config key (`[org] native = true`), with its type, default and choices.
- Every other row can be set by name in `[env]`. Names in the dump's `prefixes` families are known too.
- `features.<ShortName>` comes from the dump's feature list.

After a change to the switch table, or to a feature's `RegisterSwitch`, regenerate it from a build:

```
python tools/cs-test/cs_test.py run list-switches --stage p35
python tools/cs-test/cs_test.py schema
```

Do not edit `switches.json` by hand. A new typed key is a `.key` on the table's row.

## Lab

Each game runs from a lab slot, so several run at once (the idea comes from Oculory's Save Lab). The lab folder is
`<lab>` (`CS_TEST_LAB`), on the game's volume so the game's files hard-link:

- `mods\<mod>\`: copies of the profile's enabled mods (and `_overwrite\`, MO2's overwrite folder, without its shader cache and
  RenderDoc captures), because the mods are on C: and a hard link cannot cross volumes. Each run brings them up to date; with
  nothing changed that takes about a second. The first build copied 13 GB in about 4 minutes.
- `slots\<n>\game\`: the slot's game folder. The game folder's own files are copied (captures, dumps, logs and screenshots left
  out), with `steam_appid.txt`. `Data` is MO2's view of the game: the game's own Data, then each enabled mod by priority, then
  the staged build, then overwrite. Every CS mod in the mod list is left out but the staged one, and the run's `mods_off` are
  left out too. The run's `game.mods_on` (MO2 mods the profile leaves disabled, such as a LOD output or the `Compat - ` mods) go
  on top of the enabled mods for that run only, in the order given. `build.cs_off = true` leaves the staged build out (below).
- What a game or plugin may write is copied: configs anywhere (`.ini`, `.json`, `.toml`, `.yaml`, `.txt`, ...), every SKSE file but
  code, overwrite's files but its grass cache, and the staged build. Everything else is a hard link. A file is deleted before it is
  replaced, so nothing is ever written through a link into the installed game or a mod copy.
- `slots\<n>\home\`: the slot's Documents and local AppData. Each run writes the INIs (with `bAlwaysActive=1`), the one save it
  loads (for `autoload` the pinned `game.autoload_save`, else the lab character's newest), the profile's `plugins.txt` without the plugins of its `mods_off`,
  and the test file. The SKSE folder starts empty, so the logs in it are the run's own.
- **Plugins of `mods_on`.** A `mods_on` mod's plugins (`.esp`, `.esm`, `.esl` at its root) are enabled in the slot's
  `plugins.txt` after the profile's own, for that run only; the profile's files are never changed. They are ordered from their
  TES4 headers: master-flagged ones (ESM or light flag, or an `.esm`/`.esl` file) first, each after its masters, otherwise in
  `mods_on` order. A master that neither the profile's enabled plugins, the game's own Data nor another `mods_on` plugin loads
  fails the run before it starts (a master in a `mods_off` mod counts as missing). The log says `Plugins on for this run: ...`.
- **Mod logs.** A run with `mods_on` or `build.cs_off` copies every other `.log` in the slot's SKSE folder (subfolders too) into
  `<run>\skse\`, the new logs in the slot's `Data\SKSE\Plugins` (some plugins log beside their DLL) into `<run>\skse\Data\`,
  and SKSE's own `skse64.log` from the user's Documents. The helper loads after SKSE opens that file, so two runs that start
  together share it: run load checks one at a time.
- **`build.cs_off = true`**: the load check for other mods without Community Shaders. The slot gets only the staged build's plugins (TerrainHelper.esp, which the profile enables and the saves need), no CS and no
  DXVK (the game's own D3D11), so there is no status file and no steps or shots. The run passes once the game has run
  `build.cs_off_s` seconds (default 60) after the lab helper's data-loaded (Start On Save loads the save meanwhile), then the
  harness stops it. It ends `crashed` when the game exits first and `never-loaded` without data-loaded. `--stage` still names a
  stage (for the run's name and lock); its files are not used: `run compat-menus --stage nfg --set build.cs_off=true`.
- `ShaderCaches\<stage>\`: each stage's shared shader cache (`<stage>.json` beside it holds its generation). Stages built from
  different sources compile different shaders, so they don't share one. Every slot has its own copy in `Data\ShaderCacheORG`
  (`Data\ShaderCache` for builds without the render graph, such as upstream's, and for ours from before that folder),
  because the shader store allows one writer per folder and each game rewrites its pipeline cache whole. A run starts from its
  stage's shared cache, and a run puts its copy back however it ended (also one the harness stopped mid-compile, so the next run picks up from there), unless another run on the same stage did so after it
  started (the log says "not kept"). It is put back only once the game process is gone (signaled, not just reporting an exit
  code). When cs-test itself was killed, or the game would not go, the slot's next run puts that cache back first, by the same
  rule. The store survives a game stopped at any moment: it drops a torn last record, and one of its two indexes is always
  whole. A put-back that is stopped halfway leaves a readable cache too. Copies compare each file's own size and time, not the folder listing's, which Windows leaves stale while a game
  still holds the file. A new stage's cache starts as a copy of the stage cache a run put back last (stages are mostly built from the newest sources), else `ShaderCache\` (the first shared cache), else MO2's `overwrite\ShaderCache`.
  A build without the render graph is told by the `pack` lists its package lacks. Its cache is only seeded from another such stage's, or starts empty, and never seeds one of ours. Lab slots set the shader store's limit to 16 GB (`LAB_SHADER_STORE_MB`), because one cache holds
  every graph mode's shaders; a config's `[saved_settings]` can set its own. `build.shader_cache = cold` empties the slot's
  copy and keeps nothing.
  Every run folder has a `cache.json` (also `shader_cache` in `result.json`) with these decisions. `start`: the stage, the
  generation and the run that put it there, whether the slot copied it or already held it and why, files copied and deleted, a new
  stage's `seed` (which cache and why that one), and `recovered`, a killed run's cache that was put back first. `end`: kept or
  not and why, the generation before and after, files copied and deleted.
  `build.shader_cache = private` starts from the shared one and keeps nothing, so a run can make its shaders cold without
  touching the shared cache: with `--set 'saved_settings.Advanced={"Shader Defines"="CS_COLD_SALT=<n>"}'` (a new `<n>` each run),
  every engine shader and DCLF stage misses the store, but the ORG setup and graph programs stay warm.

The helper plugin `lab\plugin` (`!CSTestLab.dll`, built with `lab\plugin\build.cmd`; plain Win32 and Detours, no CommonLib)
goes into every slot's `SKSE\Plugins`. It loads first, since SKSE loads plugins in directory order and `!` sorts first:

- The game exits at start-up if a window of its class exists: `FindWindowA` and `FindWindowW` answer "none" for it.
- `SHGetFolderPathA/W`, `SHGetKnownFolderPath` and `SHGetSpecialFolderPathA/W` answer Documents and local AppData with the slot's
  home (`CS_TEST_LAB_HOME`), for every module and thread. So the game, SKSE's co-saves, Community Shaders' log, status and test
  files, and the other plugins' logs stay in the slot. SKSE's own `skse64.log` and `skse64_loader.log` are opened before any plugin
  loads, so they still go to the user's Documents.
- Without `CS_TEST_LAB_HOME` it stops the game and writes `CSTestLab-error.txt` beside itself; the run's reason quotes it.
- It records what the game does to the cursor and the focus (see "The cursor and the focus").
- It has a plugin's hooks on the swap chain's Present, which only the `presenthook` command turns on (`PresentHook.h`).
- It writes `home\cs-test-lab.json` when it loads, at kPostLoad and at kDataLoaded.

It is not part of Community Shaders: a run may stage another branch or an old revision, and those would lack it.

**Slots.** `--slots N` (else `CS_TEST_SLOTS`, else `<root>\lab\settings.json`'s `"slots"`, else 3) is how many runs
go at once. A run takes the first free slot (`lab\slot-<n>.lock`); `--wait S` waits for one. An exclusive run takes every slot,
so no other game runs beside it: `run.exclusive = true` (the perf and VRAM configs, `fg-dlss`), and every run with `game.uncapped` or
`fg.presentmon`. A run that turns frame generation on (an `fg` step or the saved setting, such as `core-validation`) also takes
`lab\frame-gen.lock`, so only one goes at a time: two games that present generated frames at once hang each other in AMD's driver. A guest run takes
`lab\guest.lock` in the same way, as two guest games side by side can hang the GPU too; a guest run beside a native or D3D11 one is fine.
Only an exclusive run focuses its game, and not with `CS_TEST_BACKGROUND=1`.

**The cursor and the focus.** The machine's user keeps both while a background run plays. The game itself sees to it
(`src/Input/CursorGate.h`, in normal play too): it acts on the cursor and reads the keyboard and mouse only while its window has the focus. Steps that inject input work all the same. The lab helper records each
kind of call that confines, moves, hides or captures the cursor, or changes the focus, with the module and offset that made it, in the
run folder's `CSTestLab-cursor.jsonl`. It sees what gets through to Windows, not what the game held back (the log's `[Cursor]` lines).
A background run fails when its window became the foreground window without the user's click or key, or when it touched the cursor
or acquired the keyboard or mouse while unfocused (it would act on what the user types elsewhere); the reason names the caller. `result.json`'s `cursor` has the counts. Runs with CS off, with
`CS_WINDOW_BACKGROUND=0` or with a `window foreground` step are recorded but not failed. `expect.focus_windows` names the classes of
windows a mod in the run opens itself (SkyLine's splash), which may take the focus; the game's own window still fails the run. A stage built without the gate fails.

**Power.** A run keeps the system awake but lets the displays sleep: perf-taa runs at the same frame rate with the monitors
off. Community Shaders asks for the display while its window has focus; the lab helper drops that request.
`CS_TEST_KEEP_DISPLAY_ON=1` also keeps the displays on, and lets the game's request through.

**Starting.** One game starts at a time (`lab\launch.lock`), until its helper reports kPostLoad (every plugin's `SKSEPlugin_Load` has
returned) or it ends. CommonLib keeps
the Address Library table in shared memory that the first game fills, and a second game that opens it while it is being filled
reads it empty. Every plugin has its own CommonLib build, so the gate is what makes starting safe.

`lab\active\<run id>.json` names a running run's slot, home, log and status file (perf-tools' `trun.sh` reads it).

**SE 1.5.97.** The same tool runs the SE instance with its own lab and documents, sharing the locks:
`CS_TEST_MO2="<SE MO2 instance>" CS_TEST_LAB=<SE lab> CS_TEST_DOCUMENTS=<SE lab>\documents`. Stage and run
as usual. The SE profile has no Start On Save, so name a save in the private documents (`--set game.save=SETest`), or coc from the
main menu in the steps. The SE game folder ships its own `d3dcompiler_47.dll`, so its first run compiles every shader again. Turn
off TressFXSSE there (`game.mods_off`): it crashed the game at start-up. Add `*TerrainHelper.esp` to the SE profile's
`plugins.txt` for the run, and take it out after. SE's reference shots are kept apart from AE's: with `CS_TEST_MO2` naming another instance,
refs.json keys start with its folder name (`MO2 1.5.97 Dev:native-vulkan+quick/start`); accept them with `ref accept` under
the same variables. SE guest needs the current DXVK DLLs (copy them from the `CS AB nfg` stage's `bin`).

## Sharing the lab: holds instead of messages

Several leads share one machine. Timing runs need quiet CPUs, and builds are what make them noisy. Leads never message each
other about CPU use: the hold below does it. The director keeps the roster.

**Shader caches.** Leads never cold-compile the shader set. Either reuse a stage whose shared cache is warm (one a run put
back recently, from sources close to the lead's), or start a new stage name: its cache is seeded from the stage cache a run put
back last (`status` shows each stage's generation; `<lab>\ShaderCaches\<stage>.json`'s time says when). Don't reuse an old
stage name whose cache predates the current sources by days: pick a new name instead. Keep `build.shader_cache` at its default
(`warm`); `cold` is only for runs that test compiling itself, and `private` for runs that must not change the shared cache.
After a run that ran out of time while compiling, run again on the same stage: what it compiled is in the stage's cache already.
Don't copy another stage's cache over it by hand: that throws those shaders away, and the next run compiles them again. A cache
put there by hand shows in the next run's `cache.json` as one that names no run.
A first run on a new stage should log "shader cache from stage ...'s shared one", not a long compile.

**Builds.** Always build through `tools\lab-build.cmd`, run from the main checkout for any worktree:

```
cmd //c "<checkout>\tools\lab-build.cmd <worktree>"                               # build\Opt, 4 jobs
cmd //c "<checkout>\tools\lab-build.cmd --configure <worktree> build\Opt -j 4"     # first time without a seed: configure too
```

It sets up the Visual Studio tools, waits while a timing hold is up (`hold wait`, in the queue under the worktree's name), then
runs `cmake --build <dir> -j N -- -k 0` at below-normal priority and exits with cmake's code. `--configure` keeps what the folder
has built, unless it was made at another path or with another compiler; `--fresh` always starts from nothing. It first runs
`cmake --preset=Dev-Fast -B <dir> -DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`. A build that is already going
when a hold is taken keeps going, at below-normal priority.

One build runs in a build folder at a time. A second `lab-build` in the folder waits and says who it waits for. Two ninjas in one
folder damage its dependency log (`.ninja_deps`), and every later build then compiles hundreds of files again. The lock is
`<dir>.lock` beside the folder, held by Windows: it is free as soon as the last process of the build has ended, and the file
that stays behind means nothing. Don't delete it to get past a waiting build. Killing the shell or `lab-build.cmd` does not stop
the build; it goes on, and the next `lab-build` waits for it. To stop a build, stop its `python ...\lab-build.py` process: the
rest ends with it. Don't run ninja or `cmake --build` in the folder by hand.

Before it builds, `lab-build` checks the dependency log. It repairs a damaged one and prints `lab-build: repaired ...`, or deletes
one it can't repair, and then that build compiles everything once. `seed-build.py` does the same to its copy, and it refuses to
copy from or to a folder that a build is using, or to a worktree whose submodules are not fully checked out.

**Timing runs.** A config with `run.timing = true` (perf, pacing, crowd-anim, judder-walk, cadence, stall and census configs;
`run.census` and `run.presents` imply it) takes the hold for its own length under its stage name (`--hold-owner NAME` or
`CS_TEST_HOLD_OWNER` names another owner) and releases it when its game ends. It records its PID, so a killed run's hold ends
with it. When another owner holds the lab it waits up to `--wait S`, else it is `not-run`. When the owner already holds the
lab, the run uses that hold and leaves it. `--no-hold` skips the hold. Other runs ignore holds.

**A block of timing runs.** Take the hold yourself for the whole block, then run with `--hold-owner` set to the same name:

```
python tools/cs-test/cs_test.py hold take --owner fog-vl --minutes 40 --reason "perf-taa A/B x4"
python tools/cs-test/cs_test.py run perf-taa --stage fog-vl --hold-owner fog-vl
python tools/cs-test/cs_test.py hold release --owner fog-vl
```

A hold lasts at most 60 minutes; take it again to renew it. It counts as released when it expires, or when the process its
`--pid` names has ended. Another owner's `hold take` is refused and says who holds the lab and until when.

**Status.** `hold status` prints the hold and who waits for it; `hold wait` blocks until no other owner holds the lab, saying
who does once a minute. `roster` prints the leads; the director sets them with `roster set <name> active|finished "<note>"`.
A lead listed as finished cannot take a hold.

**Files.** Both live beside the slot locks, in `<root>\lab`, so every worktree sees
the same ones: `hold.json` (the hold and the queue, written with a temporary file and a rename under `hold.lock`) and
`active-leads.txt` (one lead per line: name, state, note).

## What a run does

1. Takes a lab slot (or, exclusive, every slot). A lock whose PID is gone is taken over. With none free it refuses, or waits with `--wait`.
2. Puts itself in a job object that kills its children when it ends, so however cs-test ends, its game ends too. Stops a game a
   killed run left running in the slot, but only a lab run's: the slot's `slot.json` names the cs-test that launched its game
   (`owner`), and the game is stopped only when that cs-test is gone and the record or the lab helper's marker names it. A slot
   whose game has a live owner is skipped; a game no lab run started is left alone and the run does not start.
3. Builds the slot: brings the lab's mod copies up to date, then the slot's game folder and Data to this run's mods and staged
   build (under the stage's lock). Writes the run-only files into the slot: `game.uncapped`'s SSE Display Tweaks override and
   `[saved_settings]`. Copies the stage's shared shader cache into the slot when it changed. Writes the home.
4. Waits for the launch lock, then starts `skse64_loader.exe` in the slot with `CS_TEST_LAB_HOME` and `SteamAppId`. Steam must be
   running. It keeps the system awake (see Power). It sets `CS_UPSCALE_UNFOCUSED=1` unless the config sets it, except for a focused exclusive
   run: frame generation and HDR's composite stop while another process has the foreground. `tabout` sets it to 0 to test the
   unfocused window. On the same runs it sets `CS_WINDOW_BACKGROUND=1`: the game's window opens behind the others without taking
   the focus, until you click it or choose it in the task bar. See "The cursor and the focus".
5. Watches the slot's `CommunityShaders-Test.status.json` and the slot's game, found by its image path, until an outcome: the
   game's own, or `never-launched`, `crashed`, `never-loaded`, `hang` (a stalled status file) or `timeout`. The launch lock goes
   at the helper's kPostLoad. The game reports `no-progress` for a native run with a `mark` step whose render thread never ran
   from world-ready to the exit (the world stayed on Main::DrawFrame, for example under a menu that stayed open): its marked
   window's numbers are not valid.
   The game runs in the above-normal priority class. Other processes that keep every CPU busy (a parallel build, another game
   compiling shaders) starve its updates to 2-4 a second in every mode, d3d11 and guest included; above normal, it keeps its rate
   beside them, as a foreground game does on a player's PC. The watch also counts the seconds in the world when other processes
   saturated the CPUs (`result.json` `cpu_load`); five or more add a clause to the summary line naming the build tools running.
6. Kills its game by PID, never by name. A game still running is dumped first: `CommunityShadersCrashDump.exe --pid` from the
   slot writes every thread's stack and a minidump into the run folder (`CommunityShaders-Kill-*.txt`, `.dmp`). A run whose game
   was stopped puts its shader cache back too, once the game is gone (see Lab).
7. Collects this run's files from the slot's SKSE folder and game folder (logs by time, first and last 64 MB at most), checks the
   expectations, and writes `result.json` (its `lab` has the slot, the game's PIDs and the helper's report).
   - The live-image check (`expect.live_frames`, off unless a config sets it): in a run that expects `world-ready`, the game's two shots `_live-a` and `_live-b`,
     taken that many frames apart at the exit, must differ in their pixels. Two identical ones mean a frozen final target and fail
     the run. They are not listed among the run's shots; `result.json`'s `live_image` has the comparison.
   - The graph-frames check (`expect.graph_frames`), read from the final status (`status.json` in the run folder).

Nothing outside the lab changes: not MO2, not the installed game, not the user's INIs or saves.

## Tests

```
python -m pytest tools/cs-test/tests -p no:anyio
```

They use temp folders only: never MO2, the game or the lab. The `CS_TEST_ROOT`, `CS_TEST_MO2`, `CS_TEST_PROFILE`, `CS_TEST_GAME`,
`CS_TEST_DOCUMENTS`, `CS_TEST_LAB`, `CS_TEST_LAB_HELPER` and `CS_TEST_REFS` variables move every path.
