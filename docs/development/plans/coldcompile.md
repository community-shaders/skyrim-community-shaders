# coldcompile: shader cache wipes after a settings change

Branch `fix/cold-compile-load-hold`, from org_integration a685a99eb.

## Scope

The task began as "a cold shader compile holds a load for minutes" (guestload's open item). The user changed the scope during
the round: a load that waits for the shader compile after a settings change is intended by the cache's design, so the compile
queue and the way DCLF's stages and CS's compile share workers stay as they are. The one change wanted: remove every place where
the menu or settings code wipes the full shader cache after a settings change, so that only the shaders a change affects
recompile. No queue change was kept.

## How the cache keys

- The disk store (ORG `ShaderStore`, `Data/ShaderCache/v3`) keys a variant on the source, every define (the permutation's, the
  feature defines and the user's Shader Defines) and the FXC flags (`FxcShaderStore.cpp`: `config.Add(flags)`), and keeps one
  artifact per preprocessed text. A request whose inputs are new but whose preprocessed text is already stored is "absorbed": no
  compile.
- The in-memory maps (`vertexShaders` / `pixelShaders` by type and descriptor, and `shaderMap` by `GetShaderString`) key on the
  descriptor and the permutation's defines only. They do not include the user's Shader Defines or the compile flags.

## Wipe sites

| Site | Trigger | What it clears | Verdict |
| --- | --- | --- | --- |
| `AdvancedSettingsRenderer.cpp`, Shader Defines input | editing the defines | `ShaderCache::Clear()`: memory only | kept: the memory maps do not key on these defines, so without it the old shaders stay bound and the change never applies. The disk store is not touched, so unaffected programs come back as store hits or absorbed. |
| `AdvancedSettingsRenderer.cpp`, Half Precision | the checkbox | `Clear()` | kept, same reason (a flag, not in the memory keys; in the store key). |
| `AdvancedSettingsRenderer.cpp`, Avoid Flow Control | the checkbox | `Clear()` | kept, same reason. |
| `LightLimitFix.cpp`, lights visualisation | the toggle | `Clear(Lighting)` | kept: already one shader type. Note: it calls `SetDefines("LLFDEBUG")` / `SetDefines("")`, which replaces the user's Shader Defines; not changed here. |
| `DynamicCubemaps.cpp`, `recompileFlag` | its settings | one source file's entries, else ImageSpace | kept: already narrow. |
| `PostProcessingMode.cpp`, pipeline selector | Vanilla / Post Processing / Effects 11 | nothing: it set `recachePending`, which only shows the banner "A full shader recache is pending and will run on the next game restart" | **removed**. The switch only flips `postProcessing.bypass` and Effects 11's use flag; no shader key changes and nothing recaches at restart, so the banner was false. |
| `SettingsTabRenderer.cpp` Clear Shader Cache, `UI.cpp` Full Recache (`DeleteDiskCache`), `DevBenchBridge.cpp` | explicit user or benchmark action | memory, or memory and disk | kept: not a settings change. |

No settings-change path deletes the disk store. The full disk wipe exists only behind the explicit Full Recache button and the
DevBench bridge.

## Evidence (C:/Modding/CS-AB/runs, stage `coldcompile-base`, worktree build at 44a343816)

A changed Shader Defines value is the same keying case as the in-game edit: every request has new inputs. Both runs used
`--set 'saved_settings.Advanced={"Shader Defines"="CS_COLD_SALT=<n>"}'` with `build.shader_cache = private` (new in cs-test:
starts from the shared cache, never kept).

| run | mode | store after the shader compile | load hold | shot |
| --- | --- | --- | --- | --- |
| 1203-121450 `cc-base-cold1` | guest | 7529 requests: 10 hits, 7340 absorbed, 179 compiled; 71 s, before the main menu | 1117 ms | `start` correct |
| 1203-121836 `cc-defines-nvk` | native Vulkan | 7531 requests: 10 hits, 7521 absorbed, 0 compiled; 10 s | 1063 ms | `start` correct |

So a define that changes no program's text recompiles nothing: the store recompiles only programs whose preprocessed text or flags
changed. The guest run's 179 compiles were variants the slot's store lacked (the native run, minutes later from the same shared
cache, compiled none). Both shots show the Honningbrew road scene drawn normally.

A per-run `CS_COLD_SALT` does not force a cold compile, because the store absorbs an unused define. A cold run still needs
`build.shader_cache = cold` or a define the shaders read.

## Changes

- `fix(menu)`: the post-processing pipeline selector no longer flags a full recache.
- `test(cs-test)`: `build.shader_cache = private`.

## Left

- The memory clear at the three Advanced settings re-resolves every shader through the store (preprocess and hash), which took
  10-70 s here, even when nothing compiles. Narrowing it needs the memory maps keyed on the global defines and flags; not done
  (outside the scope given).
- Light Limit Fix's visualisation toggle overwrites the user's Shader Defines.

## Proposed decision-log line

coldcompile (2026-12-03): no settings change wipes the shader store; the Advanced settings' memory clears stay (the memory maps do
not key on the user's defines or compile flags), the store recompiles only changed programs (new define: 7521 absorbed, 0
compiled), and the post-processing selector's false "full recache pending" flag is removed.
