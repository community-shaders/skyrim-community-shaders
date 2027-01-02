# Development Documentation

New here? Install what the [README](../../README.md) lists, run `./BuildDev.bat` once, and read [Engine rules](./engine-rules.md). Then copy
[the feature template](../new-feature-template/NewFeatureReadme.md) and see it change the picture.

| You want to                                                      | Read                                                                                                    |
| ---------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------- |
| Change any code that runs in a frame                             | [Engine rules](./engine-rules.md)                                                                       |
| Add a feature, or port one from D3D11                            | [Feature template](../new-feature-template/NewFeatureReadme.md), then [Writing passes](./org-passes.md) |
| Write or change a shader                                         | [Shader rules](./shader-rules.md), [Shader workflow](./shader-workflow.md)                              |
| Change threading, snapshots or how engine objects are held       | [The render thread](./render-thread.md)                                                                 |
| Change the scene renderer (DCLF)                                 | [DCLF architecture](./dclf-architecture.md)                                                             |
| Change how command lists, descriptors, images or memory are made | [Driver traps](./driver-traps.md)                                                                       |
| Fix a flicker, crash or slow frame, or read a user's capture     | [Debugging](./debugging.md), [Nsight Perf](./nsight-perf.md) for GPU counters                           |
| Work with another mod                                            | [Mod compatibility](./mod-compatibility.md), [Known mod issues](./known-mod-issues.md)                  |
| Set up the IDE                                                   | [VSCode setup](./vscode-setup.md)                                                                       |

Everything else is explained in the code, in the header of the part you work on.

## Subsystems

- **[Scene Settings Framework](./scene-settings-framework.md)** - Interior/time-of-day/weather/location setting overrides, the generated catalog, and what the port left out

## Quick Links

### Common Tasks

- **Fast shader deployment:** `cmake --build build/ALL --target COPY_SHADERS`
- **Full build with deployment:** `.\BuildRelease.bat ALL-WITH-AUTO-DEPLOYMENT`
- **Validate shader permutations:** `tools/validate-shaders.py` (see [the validation configs](../../.github/configs/README.md) and [Shader Workflow](./shader-workflow.md))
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

## Contributing

When adding new features or documentation, please keep development docs organized under `docs/development/`.
