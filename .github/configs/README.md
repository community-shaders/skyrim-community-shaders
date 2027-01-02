# Shader Validation Variants

`tools/validate-shaders.py` compiles every shader with DXC, to SPIR-V and to DXIL. The files here say which variants. CI runs it on
each pull request that changes shaders (`.github/workflows/_shared-build.yaml`).

- `shader-validation.yaml`: the shaders the engine's draws use (Lighting, Effect, Water, ...). For each file and stage it lists the
  variants, named by the descriptor the engine draws with or by their defines, and each variant's defines.
- `shader-validation-terrain-vt.yaml`: the same for Lighting and Utility with `EM_TERRAIN_VT`, with every feature on that shares Lighting.
  Add an entry when a new technique uses the terrain virtual texture.
- `feature-shader-variants.json`: the features' shaders. The script finds most entry points by itself, from the file's name and its
  `[numthreads]` functions. An entry is only needed for a variant whose defines C++ makes, for a file whose name gives no stage, or
  for HLSL 2018 sources.

`shader-validation.yaml` can be filled from the game. Take a diagnostic capture (a `CS-Capture-*.zip` in the game's SKSE folder) after
drawing what you changed, then run:

```powershell
# The newest capture
cmake --build build/ALL --target generate_shader_configs

# Chosen captures, zipped or not, or their stages.csv
$env:STAGES_CSV = "C:\captures\a.zip;C:\captures\b.zip"
cmake --build build/ALL --target generate_shader_configs

# The same without CMake. --dry-run only prints what is missing
python tools/generate-shader-configs.py C:\captures\a.zip --dry-run
```

It adds the variants the config lacks. It also turns on, for every variant of a stage, the features that the capture had on, except for
Linear Lighting and the terrain virtual texture, which it leaves off. It removes nothing, because one session draws only some of the
variants: delete by hand what no longer exists.

The rest is edited by hand:

- **A new variant of `Sky.hlsl` or `BloodSplatter.hlsl`**: add its entry under the file's stage. They are render graph passes, which
  `stages.csv` does not list.
- **A new variant with the terrain virtual texture**: add it to `shader-validation-terrain-vt.yaml`.
- **A new define in a feature shader**: add a variant with it to `variants` in the JSON file.
- **A new define in every engine shader**: add it to the `common_defines` of the file's stage.

Check with `python tools/validate-shaders.py --from-source --filter MyShader`.

Most objects draw with a form of Lighting, Effect and Water whose source the game rewrites when it reads the file
(`src/SceneRenderer/Gpu/Pipelines/PulledSource.cpp`). The script compiles that form too when `tools/pulled-source` is built: its
`CMakeLists.txt` has the two commands. Without it, the script says that this form was not checked.
