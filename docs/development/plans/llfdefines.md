# llfdefines: Light Limit Fix's visualisation keeps the user's Shader Defines

Lead llfdefines, 2026-12-03, branch `fix/llf-debug-defines` from org_integration 58b201979. Found by lead coldcompile
([coldcompile.md](coldcompile.md)).

## Cause

`LightLimitFix::DrawDebugSection` switched the lights visualisation by calling `State::SetDefines("LLFDEBUG")` and
`SetDefines("")`. `SetDefines` replaces the user's Shader Defines (Advanced settings), so switching the visualisation on and off
lost them: the setting's text field showed `LLFDEBUG` or nothing, a settings save wrote that, and every shader then compiled
without the user's defines. The switch also ran only while the menu drew LLF's Debug section, so a visualisation turned on by a
preset, loaded settings or a test step never got its define.

## Changes

- `State` keeps a second list, the feature defines, beside the user's parsed defines. `SetFeatureDefine(name, enabled)` adds or
  removes one name. `GetDefines()` (what every compile and the disk store keys read) returns the user's defines and then each
  feature define the user did not set. `GetDefinesString()` (the settings save and the text field) is still the user's text
  only. A change logs `Shader Defines compiled: <user>;<feature>` at info.
- `LightLimitFix::Reset()` (end of frame, after Present, the thread the menu ran on) makes `LLFDEBUG` follow
  `EnableLightsVisualisation` and keeps the narrow `Clear(Lighting)`. The Debug section only holds the checkbox now.
- `tools/cs-test/configs/llf-vis-defines.toml`: a user define in the saved settings, the visualisation on and off by setting
  steps, shots `off`, `vis`, `off-again`.

## Runs (C:/Modding/CS-AB/runs, stage `llfdefines`, `llf-vis-defines`)

| run | mode | log | `vis` shot |
| --- | --- | --- | --- |
| 1203-154530 `llfd-d3d11` | d3d11 | `CS_USER_DEFINE=1`, then `CS_USER_DEFINE=1;LLFDEBUG`, then `CS_USER_DEFINE=1` | visualisation drawn (grey scene, red light-limit spots, overlay banner); `off-again` normal |
| 1203-154654 `llfd-nvk` | native Vulkan | same three lines | normal colours: no visualisation |
| 1203-154839 `llfd-guest` | guest | same three lines | normal colours: no visualisation |

All three passed. The user's define stays first in every line, and the settings text is never written (`GetDefinesString` only
changes through `SetDefines`, which nothing but the settings load and the Advanced field call).

## Left

- In guest and native the visualisation does not show. DCLF's graph Lighting programs (`ShaderPrograms.cpp`,
  `EngineDrawProgram.cpp`) read `GetCompileDefines` when they are built, but `ShaderCache::Clear(Lighting)` does not rebuild
  them, so they keep the defines they were built with. This is older than this change: the old toggle used the same clear. The
  user's Shader Defines field has the same gap in those modes. **Next:** have a define change ask DCLF's program registry for a
  rebuild (async, switched in at a snapshot, as runtime graph rebuilds do), keyed on a defines revision from `State`.

## Decision line (proposed)

LLF's lights visualisation adds its LLFDEBUG define through `State::SetFeatureDefine` (feature defines merged after the user's in
`GetDefines`, never in the Shader Defines setting) from `LightLimitFix::Reset`, so the user's defines survive the toggle and the
define follows settings set by presets or tests.
