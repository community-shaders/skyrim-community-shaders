# Shader Development Workflow

## Quick Reference

```bash
# Fast shader-only deployment (recommended for dev iteration)
cmake --build build/ALL --target COPY_SHADERS

# Full deployment (DLL + shaders)
cmake --build build/ALL --target DEPLOY_ALL

# Compile one render graph shader to SPIR-V and DXIL. Repeat -D for each define
python tools/validate-shaders.py package/Shaders/DeferredCompositeCS.hlsl -D INTERIOR

# Compile every listed variant of the shaders whose name matches
python tools/validate-shaders.py --from-source --filter DiffuseIBLCS

# Compile every shader that your changes reach, through includes too
python tools/validate_changed_shaders.py --base origin/dev -- python tools/validate-shaders.py --from-source

# Prove that a refactor changed no behavior
python tools/verify-shader-refactor.py package/Shaders/Foo.hlsl
```

The scripts need `dxc.exe`, which they find in an installed Vulkan SDK (`VULKAN_SDK` or `C:\VulkanSDK`). What to look out for in the HLSL itself is in
[shader-rules.md](./shader-rules.md).

## Validating

CI compiles every variant of every shader. The variants are listed in `.github/configs`, and its
[README](../../.github/configs/README.md) says when a new define needs an entry there.

`validate-shaders.py` also runs `shader-check`, which finds code that AMD's compilers get wrong, when it is built
(`tools/shader-check/CMakeLists.txt` has the commands). It says so when it is not.

A shader that fails to compile stops the game, with its name in the message. So check a shader with the defines its program really gets: its own,
plus those of every loaded feature (`State::GetCommonDefines`).

## Verifying refactors

`tools/verify-shader-refactor.py` compiles a shader from a base git ref and from the working tree, and compares the outputs. Each side uses its
own copy of the includes, so an edit to a shared header is compared correctly.

- **identical**: the refactor is a provable no-op.
- **DIFFERS**: it prints the lines of the disassembly that differ, to review a change that only moves instructions.

Exit codes: `0` all identical, `2` some differ, `1` compile error. The base is `merge-base(HEAD, origin/dev)`; pass `--base <ref>` for another. It
compares only the stage's define alone and with `HDR_OUTPUT`: pass `-p "DEFINE OTHER=2"` for each other variant that matters. The engine's own
shaders, such as Lighting, need `--hlsl-version 2018`.

## Deploying

- **`COPY_SHADERS`** copies only the changed shaders, in seconds.
- **`DEPLOY_ALL`** builds and deploys everything, in minutes.
- **`prepare_shaders`** only assembles the shaders in `build/ALL/aio`, for validation.

Building the plugin alone (`--target CommunityShaders`) also deploys the DLL and the changed shaders, so the two always match.

Deploying needs:

1. The `CommunityShadersOutputDir` environment variable, set to your Skyrim `Data` directory (or a mod's folder).
2. A preset with `AUTO_PLUGIN_DEPLOYMENT=ON`. Run `cmake --preset ALL-WITH-AUTO-DEPLOYMENT` once to create the build directory.

A running game can take the copied shaders without a restart
([how](./shader-rules.md#editing-shaders-in-a-running-game)). To deploy each time you save a shader in VSCode, see
[VSCode Setup](./vscode-setup.md).
