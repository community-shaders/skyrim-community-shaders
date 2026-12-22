# Development Documentation

## Your first day

1. **Build.** The [README](../../README.md) lists what to install. Then run `./BuildDev.bat` once: it makes the DLL and the full mod folder. After
   that, `./BuildDevFast.bat` builds the DLL alone and is the fastest.
2. **Read [Engine rules](./engine-rules.md).** One page: the threads, what may wait, how data crosses threads, and which helper to use.
3. **Set up cs-test** ([Debugging](./debugging.md#set-up-cs-test-once)) and run `native-vulkan+quick`. It starts the game in a private copy, takes
   pictures and reports a result.
4. **Copy [the feature template](../new-feature-template/NewFeatureReadme.md)**, register it, and see it change the picture.
5. **Read [Writing ORG passes](./org-passes.md)** while you turn the template into your own feature.

## What to read for a task

| You want to | Read |
| --- | --- |
| Add a feature | [Feature template](../new-feature-template/NewFeatureReadme.md), then [Writing ORG passes](./org-passes.md) |
| Port a feature written for D3D11 | [Porting a feature](./porting-features.md) |
| Write or change a shader | [Shader rules](./shader-rules.md), [Shader workflow](./shader-workflow.md) |
| Draw scene objects from your own cameras | [View sets](./view-sets.md) |
| Use game data in a pass | [Writing ORG passes](./org-passes.md#game-data-for-a-pass), [Engine mirror rule](./engine-mirror.md) |
| Hold a pointer to an engine object | [Lifetimes](./lifetimes.md) |
| Change threading, snapshots or interpolation | [Native render thread](./render-thread.md) |
| Change the scene renderer | [DCLF architecture](./dclf-architecture.md), [DCLF layout](./dclf-layout.md) |
| Fix a flicker, crash or slow frame | [Debugging](./debugging.md), [Testing](./testing.md) |
| Support another mod | [Mod compatibility](./mod-compatibility.md), [Known mod issues](./known-mod-issues.md) |

## All pages

- **[Engine rules](./engine-rules.md)** - The rules every change to the renderer follows, the threads, and which helper to use
- **[Lifetimes](./lifetimes.md)** - Who may hold engine objects, and where they are released
- **[Known mod issues](./known-mod-issues.md)** - Defects that come from other mods
- **[VSCode Setup](./vscode-setup.md)** - IDE configuration, extensions, and auto-deploy
- **[Debugging](./debugging.md)** - Start here when something looks wrong, is slow or crashes: the workflow, which tool to use, and setting up automated game runs
- **[Shader Workflow](./shader-workflow.md)** - Fast shader iteration and deployment
- **[Writing ORG passes](./org-passes.md)** - How to write and schedule render-graph passes in CS: the pass contract, scheduling, recording ahead and on workers, resources, readback, synchronization rules, worked examples
- **[Porting a feature from D3D11](./porting-features.md)** - For a feature that works in D3D11: what changes, the order of work, reaching the scene shaders, and what usually goes wrong
- **[View sets](./view-sets.md)** - Drawing every scene object in a set of view bits from your own cameras: registering a set, its pipeline rule, targets, face culls and scheduling
- **[Ray scene](./ray-scene.md)** - The acceleration structure of the static world: what it holds, how it is built within a budget, and how it is checked
- **[Shader rules](./shader-rules.md)** - Correctness and performance rules for native-path shaders, per GPU generation: early exits, helper lanes, early depth, constants, descriptor indexing, unwritten reads, waves, precision
- **[Build speed](./build-speed.md)** - Why incremental builds are fast (unity batches, the render-graph PCH, narrow headers) and the rules that keep them fast
- **[Nsight Perf](./nsight-perf.md)** - GPU hardware counters per render pass, D3D11 and DXVK/Vulkan backends (Developer Tools, `NVPERF_SUPPORT`, `CS_NVPERF_*`)
- **[OpenRenderGraph in Community Shaders](./render-graph.md)** - The reference for how the graph runs: anchors, imports, publishing, native mode, switches
- **[Render graph schedule](./render-graph-schedule.md)** - The persistent schedule inspector window and the `communityshaders.schedule` DevBench tool: batches per queue, barriers, cross-queue waits and their causes
- **[DCLF architecture](./dclf-architecture.md)** - Drawcall Limit Fix's design: the frame by thread, the scene from engine events to GPU draws, ownership, shading, fades, object classes and views
- **[DCLF layout](./dclf-layout.md)** - DCLF's code layout: the folders, the extension points, the view and schedule contracts, and the rules `tools/dclf-layout-check.py` enforces
- **[Engine mirror rule](./engine-mirror.md)** - Engine memory is read only in its write hooks; downstream reads CS records. Where values come from, missing records and strict mode, the live-read census, adding a value, observe mode and the ratchet
- **[The diagnostic capture](./diagnostic-capture.md)** - What a player's capture zip holds, how to read it, what a crashed session leaves, and how a feature adds to it
- **[DCLF validation](./dclf-validation.md)** - DCLF's switches, parity checks, diagnostics and probes, how to validate a change, crash triage, and the bugs parity found
- **[DCLF open defects](./dclf-open-defects.md)** - Defects and failing parity checks under investigation, with their evidence
- **[Mod compatibility](./mod-compatibility.md)** - The mods checked, per group: install, load checks without CS, categories, and the `src/Compat` home
- **[External mod requirements](./external-mod-requirements.md)** - Per mod, what it would change for DCLF to draw it without workarounds (RaceMenu first)
- **[Engine D3D11 surface](./engine-d3d11-surface.md)** - Where the engine issues D3D11 (SE and AE addresses): draws, the state flush, constants, ImageSpace, Scaleform, Bink, threads, the swap chain
- **[ORG extension API notes](./org-extension-api-notes.md)** - What external mods will need from an ORG extension API, collected while porting
- **[CS plugins API needs](./cs-plugins-api.md)** - What a CS plugins API needs, built on ORG's contributor ABI and SWF: the consumers per mode, the capabilities, the constraints, the `src/Compat` workarounds it would remove, open questions
- **[Skyrim engine notes](./skyrim-engine-notes.md)** - What the decompiled game binary does, where features depend on it
- **[Engine ports](./engine/README.md)** - The engine subsystems the render graph took over (Scaleform, ImageSpace, menus, sky, water, Bink, loading screen, shadow mask, the guest context, buffers and textures): the RE behind each and how the code drives it
- **[Native render thread](./render-thread.md)** - Native mode's render thread: frame snapshots, the game and render halves, where each part lives, the rules that keep it correct, how to test it, and what is open
- **[Testing](./testing.md)** - How CS is tested: cs-test, the lab slots, configs and what a run checks
- **[DCLF hot reload](./dclf-hot-reload.md)** - How a shader edit reaches the render graph's live pipelines without a restart
- **[Portal query batches](./dclf-portal-query-batches.md)** - The portal programs DCLF culls with, and strict point-light gates
- **[Shader cache](./shader-cache.md)** - The V2 shader store
- **[Shader runtime A/B](./shader-runtime-ab.md)** - Comparing a refactored shader against the shipping one in a captured frame
- **[DXC game shaders](./dxc-game-shaders.md)** - Compiling the game shaders with DXC
- **[ORG FX runtime](./org-fx-runtime.md)** - ENB-style `.fx` presets without FX11
- **[Texture streaming](./texture-streaming.md)** - DCLF's texture streaming and its budget
- **[VRAM spill lab](./vram-spill-lab.md)** - What a resource in system memory costs, what the driver demotes first, and the tools
- **[Skyrim cell buffers](./skyrim-cell-buffer.md)** and **[texture bookkeeping](./skyrim-texture-bookkeeping.md)** - Engine RE for cell unloading and texture lifetimes

## Subsystems

- **[Scene Settings Framework](./scene-settings-framework.md)** - Interior/time-of-day/weather/location setting overrides, the generated catalog, and what the port left out

## Quick Links

### Common Tasks

- **Fast shader deployment:** `cmake --build build/ALL --target COPY_SHADERS`
- **Full build with deployment:** `.\BuildRelease.bat ALL-WITH-AUTO-DEPLOYMENT`
- **Validate shader permutations:** `hlslkit-compile` (see `.claude/CLAUDE.md` "Shader validation")
- **Create a worktree with submodules + local preset:** `pwsh ./tools/new-worktree.ps1 -Name my-branch`
- **Install optional git alias:** `pwsh ./tools/install-worktree-alias.ps1`

### Build Presets

- `ALL` - Standard build (no auto-deployment)
- `ALL-WITH-AUTO-DEPLOYMENT` - Build + deploy to game directory
- `Dev` - Optimized DLL + AIO folder (`BuildDev.bat`)
- `Dev-Fast` - Fastest iteration: /Od, DLL only (`BuildDevFast.bat`)

See `CMakePresets.json` for all available presets.

## Worktrees

Use `tools/new-worktree.ps1` when creating a new worktree for development. The script:

- Creates the worktree under a sibling `<repo>.worktrees/` directory by default
- Reuses an existing local branch or creates a new one from `HEAD`
- Runs `git submodule update --init --recursive` in the new worktree
- Copies `CMakeUserPresets.json` from the main checkout if it exists there
- Does not overwrite an existing `CMakeUserPresets.json` unless `-ForcePresetCopy` is passed

Examples:

- `pwsh ./tools/new-worktree.ps1 -Name reproj_fixes`
- `pwsh ./tools/new-worktree.ps1 -Name shader-debug -StartPoint dev`
- `pwsh ./tools/new-worktree.ps1 -Name clean-build -NoSubmodules`

If you want a Git-native command, install the optional repo-local alias:

- `pwsh ./tools/install-worktree-alias.ps1`
- Then use `git new-worktree reproj_fixes`

The alias is installed into local Git config by default, so it does not affect other users unless they opt in.

## Build Targets

| Target            | Builds DLL | Copies Shaders | Use Case               |
| ----------------- | ---------- | -------------- | ---------------------- |
| `COPY_SHADERS`    | ❌         | ✅             | Fast shader iteration  |
| `DEPLOY_ALL`      | ✅         | ✅             | Full deployment (auto) |
| `prepare_shaders` | ❌         | ✅ (AIO only)  | CI shader validation   |

With `AUTO_PLUGIN_DEPLOYMENT`, the plugin's own build copies its DLL and PDB to every deploy target, so building just
the `CommunityShaders` target deploys it too; `DEPLOY_ALL` adds the rest of the package. The deploy targets are taken
from `CommunityShadersOutputDir` when CMake configures and cached (`CS_DEPLOY_DIRS`), so a later reconfigure from a
shell without the variable keeps them.

## Contributing

When adding new features or documentation, please keep development docs organized under `docs/development/`.
