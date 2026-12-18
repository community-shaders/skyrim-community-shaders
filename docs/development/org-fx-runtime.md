# ORG FX runtime: ENB-style `.fx` presets without FX11

The `.fx` front end (parser, DXC rewrites, value store and lowering) is ORGModuleServices' FX compiler
(`extern/ORGModuleServices/include/ORGModuleServices/Fx/`, design in `extern/ORGModuleServices/docs/fx.md`). This document
covers what Community Shaders builds on it: loading presets in graph mode and running their passes (`ORGFxRuntime`).

Effects11 runs ENB-style `.fx` presets at the Tonemap position through FX11 (`D3DX11CreateEffectFromMemory`,
`src/Features/Effects11/Effects/Effect.cpp`). FX11 is a D3D11 library: it owns the shaders, constant buffers, state
objects and binds them with `ID3DX11EffectPass::Apply`. This document designs its replacement: an `.fx` front end that
CS owns, DXC compiles per pass, and ORG raster passes in the Tonemap anchor. FX11 stays as the default; `CS_ORG_FX=1`
selects the new runtime.

## 1. What Effects11 does on the D3D11 path

### 1.1 The effects and their order

`EffectManager::ExecuteEffects` (called from the Tonemap hook, `Effects11.cpp`) runs, all on the D3D11 immediate context:

| Step | Code                                                     | Input                                                                                   | Output                                                                 |
| ---- | -------------------------------------------------------- | --------------------------------------------------------------------------------------- | ---------------------------------------------------------------------- |
| 1    | `ApplyColorCorrection` (CS-owned CS)                     | `kMAIN` UAV                                                                             | `kMAIN` in place                                                       |
| 2    | `enbdepthoffield.fx`                                     | techniques `Aperture`, `ReadFocus`, `Focus` by name, then the selected chain on `kMAIN` | aperture/focus history pairs, then `kMAIN` (copy back)                 |
| 3    | `TextureManager::UpdateDownsampledTexture` (CS-owned PS) | `kMAIN`                                                                                 | 1024² mip chain (`TextureDownsampled`, blurry mip 2)                   |
| 4    | `enbbloom.fx`                                            | `TextureDownsampled`                                                                    | `TextureBloom` (1024², ping-pong with `TextureBloomTemp`)              |
| 5    | `enblens.fx`                                             | `TextureDownsampled`                                                                    | `TextureLens` (ping-pong with `TextureHDRTemp`)                        |
| 6    | `enbadaptation.fx`                                       | techniques `Downsample` (16², from the sun-masked blurry mip) and `Draw`                | `TextureAdaptation` / `TextureAdaptationSwap` (1x1 R32F, history pair) |
| 7    | `enbeffect.fx` (required)                                | `kMAIN` (HDR)                                                                           | `TextureSDRTemp` (R10G10B10A2, ping-pong with `TextureSDRTemp2`)       |
| 8    | `enbeffectpostpass.fx`                                   | `TextureSDRTemp`                                                                        | `TextureSDRTemp2`/scratch, copied back                                 |
| 9    | `CopyTexture`                                            | `TextureSDRTemp`                                                                        | the hook's output target                                               |

`enbeffectprepass.fx`, `enbunderwater.fx`, `enbsunsprite.fx` and `enbsmaa.fx` exist in presets but Effects11 does not run
them (`enbsmaa.fx` is only included by postpass). The volumetric/sun rays passes (W4) and the adaptation sun mask are
CS-owned shaders, not FX, and are not part of this runtime.

### 1.2 Loading (`Effect::LoadFXFile`)

1. `Util::ShaderPatches::Apply` (preset-specific text patches, `ShaderPatches.json`).
2. `ENBExtender::ConvertExtenderSyntax`: KiENBExtender defines, `#pragma exists(...)`, `#pragma uidefine(...)` (UI values
   that are preprocessor defines; changing one recompiles).
3. `D3DPreprocess` with `ENBExtender::PresetInclude` (includes resolved inside the preset folder, missing includes become
   empty), stringify macros expanded by hand (`D3DPreprocess` has no `#x`), `ParseSourceGroupScopes` (UI group order from
   the source text), `StripLineDirectives`.
4. `D3DCompile(..., "fx_5_0")` then `D3DX11CreateEffectFromMemory`. Two fallbacks re-try with inlined includes and with
   the raw source. Graph mode parses each of these texts instead (section 2).
5. Encrypted presets (`KIEFX` header, e.g. Silent Horizons) never reach CS as source: KiENBExtender's `ENBExt_Compile`
   returns an `fx_5_0` binary.

Steps 1-3 are text processing and `d3dcompiler`'s preprocessor; they need no D3D11 device, and graph mode runs them too.

### 1.3 Reflection (`Effect::ReflectCompiledEffect`)

FX11's reflection becomes the model (`EffectReflection::FromFx11`), which the steps below read on both paths.

- **Variables.** Globals with a `UIName` annotation become
  `Effect::UIVariable`s (`ENBExtender::CreateUIVariable`): `float`, `float2-4`, `int`, `bool`. Annotations read:
  `UIName`, `UIMin`, `UIMax`, `UIWidget` (`Spinner`, `Color`, `Dropdown`, `Quality`, `Vector`), `UIList`, `UIGroup`,
  `UIOrdering`, `UIReadOnly`, `UIHidden`, `UIVisible`, `UITopLevel`, `UniqueName`, `Separation`, `UIBinding*`,
  `UIIgnorePerfMode`, `UIWeatherString`, `UIWeatherOnlyString`. `string` globals are labels, separators and group scopes
  (`UIGroupBegin`, `UIGroupEnd`, `UISeparator`). FX11 reorders globals by type, so the source order is recovered from
  the text (`sourceOrderMap`).
- **Extern bindings.** Globals with `ExternBinding` (camera matrices as `float4` columns) are set per frame.
- **Textures.** Globals with `ResourceName` are loaded from the preset folder (DDS, else WIC without sRGB).
- **Techniques.** Every technique, grouped into chains by the ENB numbering rule (`Name`, `Name1`, `Name2`, ... follow
  the base when the base exists; a named `fxgroup` is one chain). Technique annotations: `UIName` (makes it a selectable
  preset technique), `UIDefault`, `RenderTarget`, `UIBinding<n>`/`UIInvBinding<n>` (a technique runs only while a bool
  variable is on/off).

### 1.4 Values and the menu

`Effect::Load` reads `<effect>.ini` (`[ENBEFFECT.FX]` style sections, key `Group.UIName` or `UniqueName`, vectors as
`X/Y/Z/W` keys unless a colour) and writes each value into the FX11 variable. `ExtendedEffect` blends weather files and
time-of-day variants every frame (`ApplyWeatherBlending`, `ApplyTimeOfDayInterpolation`), writing into the variables.
The editor (`Effects11Editor`, `ExtendedEffect::RenderMergedUI`) edits `uiVariables` and `UpdateUIVariables` pushes them.
Each writes through `UIVariable::value` (`EffectValue`), FX11's variable on this path.

Per frame `EffectManager::UpdateCommonVariablesForEffect` sets the ENB SDK globals by name: `Timer`, `Weather`,
`WeatherAndTime`, `TimeOfDay1/2`, `ENightDayFactor`, `EInteriorFactor`, `FieldOfView`, `tempF1-3`, `tempInfo1/2`,
`LightParameters`, `AdaptiveQuality`, `BloomSize`, and the textures `TextureDepth`, `TextureAperture` and every
`RenderTarget*`. Each effect adds its own (`Params01`, `ENBParams01`, `DofParameters`, `AdaptationParameters`,
`TextureBloom`, `TextureLens`, `TextureAdaptation`, `TextureOriginal`, `TextureCurrent`, `TexturePrevious`,
`TextureFocus`, `TextureDownsampled`). `RenderPasses` sets `ScreenSize` per technique from the output size.

### 1.5 Render targets and lifetime

`TextureManager` creates the shared textures lazily by name and keeps them for the session: screen-size temporaries
(`TextureHDRTemp(2)`, `TextureSDRTemp(2)`, `RenderTargetRGBA32/64/64F/R16F/R32F/RGB32F`), 1024² bloom textures,
square `RenderTarget1024` ... `RenderTarget16`, and the 1x1 adaptation pair. Effects own a few more (DoF aperture and
focus pairs, postpass scratch, adaptation 16² current). Ping-pong is done by swapping map entries
(`SwapTextures`) and by the frame parity (`GetTextureSwap`).

### 1.6 How passes chain (`ExecuteTechniqueSequence`)

For each technique of the chain, skipping those whose `UIBinding` is off: `TextureColor` is bound to the chain input;
the output is the next ping-pong texture, unless the technique has a `RenderTarget` annotation, which sends it to that
named texture and leaves the chain where it was. Every pass of a technique draws a 4-vertex strip quad
(`POSITION` float3, `TEXCOORD0` float2) into the same target with the pass's shaders; no preset in the corpus sets a
blend, depth or rasterizer state, so the defaults (opaque, no depth, no cull) apply. The result is in one of the two
ping-pong textures and the caller swaps or copies.

### 1.7 The FX language the corpus uses

The corpus is every unencrypted preset on the development machines: NAT (HexRim, 7 files), Rudy ENB for Obsidian
Weathers (10 files plus `Modular Shaders/*.fxh` and `SMAA.h`), and Silent Horizons (encrypted, not parseable). Used:

- `technique11 Name <annotations> { pass p0 { SetVertexShader(CompileShader(vs_5_0, VS())); SetPixelShader(CompileShader(ps_5_0, PS(args))); } }`.
  The arguments bind to the entry's `uniform` parameters in order and are literals or global textures
  (`PS_Resize(TextureDownsampled, 1024.0, 512.0)`).
- `SamplerState Name { Filter = ...; AddressU = ...; AddressV = ...; };` blocks.
- `Texture2D` globals (no template argument), with `ResourceName` annotations for files.
- Numeric globals with annotations and brace initializers (`float x <string UIName="..."; float UIMin=0;> = {1.0};`),
  arrays (`float4 Params01[7]`), `string` globals for labels and groups.
- Structs, plain functions, `static const` tables, and HLSL classes with static member functions (NAT's `Texture2DAtlas`).
- Annotation values given by macros (`<string RenderTarget = SMAA_STRING(SMAA_EDGE_TEX);>`), after preprocessing.

Not used anywhere in the corpus: `fxgroup`, `BlendState`, `DepthStencilState`, `RasterizerState`, `SetBlendState` and
friends, geometry/hull/domain/compute shaders, UAVs, `cbuffer` blocks, DX9-style `sampler_state`/`compile` syntax. The
parser still recognises them, so a preset that uses them gets a clear message, not a silent miscompile.

## 2. Loading in graph mode

In graph mode FX11 never compiles an effect. `Effect::LoadFXFile` runs the same text steps (patches, extender syntax,
includes, stringify macros, `#line` stripping) and then, where the D3D11 path compiles with FXC, rewrites and parses the
text (`Effect::ParseForGraph`): the first variant that parses wins, as the first that compiles does on D3D11. The effect
keeps the rewritten text (`preprocessedSource`), the model (`desc`) and its values (`values`, an
`org::services::fx::Values`).

Everything Effects11 reads about an effect comes from the model on both paths (`Effects/EffectReflection.h`): the UI
variables, labels and group markers, extern bindings, techniques and their chains, the technique dropdown and
`ResourceName` files. On the D3D11 path `EffectReflection::FromFx11` makes the model from FX11's reflection, so that path
reads what it always did. Both iterate the globals and groups in FX11's order (`EffectReflection::Globals`, `Groups`):
the constant buffers' members first, then the objects; fxgroups in the order of their first technique, with the techniques
outside any forming one group at the first of them. A preset that mixes fxgroups with loose techniques may list its
technique dropdown in another order in graph mode than on D3D11, since FXC's own group order is not known for that case.

Values go through `EffectValue` (`Effects/EffectValue.h`): FX11's variable on the D3D11 path, a `ValueRef` into
`Effect::values` in graph mode. The UI, ini loads, settings patches, overlays, weather and time-of-day blending, the common
variables and each effect's own write through it. Textures bind only on the D3D11 path; in graph mode the runtime binds
them by name.

Encrypted presets cannot load in graph mode: only FX11 reads ENB Extender's compiled binary. The effect fails to load with
that reason, and the chain runs without it (without `enbeffect.fx`, the game's tonemap draws).

## 3. Execution on ORG

- **Anchor.** One client `cs.effects11` on `FrameAnchors::Anchor::Tonemap`; the D3D11 hook calls `FrameAnchors::Run` with
  the tonemap's input/output and skips `EffectManager::ExecuteEffects` when the ORG client ran.
- **Passes.** One graph raster pass per FX pass (`RasterProgram::Draw`, 6 vertices), plus the CS-owned colour correction
  (ComputeProgram), the 1024² downsample (RasterProgram over its existing PS), the adaptation sun mask, and the final copy.
  Pass order keys follow section 1.1.
- **Chain resources.** The ping-pong swaps become single-assignment graph textures: each chain step that writes the chain
  gets its own transient `Effects11::<effect>::Chain<i>` (aliasing on), sized and formatted like the texture it replaces.
  The graph orders them by reads and writes; no `SwapTextures`.
- **Named targets.** `RenderTarget*`, `TextureBloom`, `TextureLens` and friends are graph textures by the same names,
  transient (aliased) unless read the next frame.
- **History.** `TextureAdaptation`, DoF aperture and focus pairs are `GraphResources` History textures (this frame's write,
  last frame's read). The first frame clears the previous value, as `historyValid` does today.
- **Engine images.** `kMAIN` (`TextureOriginal`, chain input of `enbeffect.fx`) and the tonemap output through
  `FrameAnchors::EngineTarget`; `TextureDepth` through `EngineDepth`. Inputs of disabled effects (bloom off) bind a 1x1
  black texture: FX11 with a null SRV reads zero.
- **Files.** `ResourceName` textures are decoded on the CPU (DirectXTex, as today) and uploaded to persistent ORG textures
  once per load. As built, they are FX11's loaded textures, imported.
- **Values.** Each effect keeps a CPU `$Globals` image (the parser's layout). `UIVariable` writes, ini loads, weather and
  time-of-day blending, the ENB SDK globals and extern bindings write into it. The client's `commit` copies the image
  into a `LatchBlock` region per pass (that pass's `ScreenSize` patched in). Values never go in the push block, so
  recordings stay reusable; the handles do. As built, FX11's variables are still the image's source (below).
- **Shape changes.** The graph's shape is the set of passes that run: effect enable settings, the selected technique,
  `UIBinding` toggles, and loaded effects. A key of those is checked at the hook; a change registers the client again
  with the new passes (its pass list is fixed per registration). Value edits never rebuild.
- **Compilation.** After `Effect::Apply` (preset load, reload, `#pragma uidefine` change): parse and lower; as built, each
  pass compiles the first time a frame needs it, at the hook. Any failure falls the frame back to FX11 with the reason in
  the log.
- **Switch.** `CS_ORG_FX=1` enables the runtime; default 0 keeps FX11 unchanged. Encrypted presets always use FX11.

### What execution does today (`src/Features/Effects11/ORG/ORGFxRuntime.{h,cpp}`)

The seams: `Hooks.cpp`'s tonemap thunk calls `ORGFxRuntime::Prepare(input, output)` before `FrameAnchors::Run(Tonemap)`;
`Effects11::RenderTonemap` returns at once when `RanThisFrame()` (the chain ran in that epoch); `EffectManager::Apply`
calls `Invalidate()` before FX11 reloads; `Effects11::PostPostLoad` reserves the Tonemap anchor. With `CS_ORG_FX` unset
all four do nothing.

- **All or nothing per frame.** `Prepare` runs the frame on the graph only when FX11 would render it (Effects11 owns the
  tonemap, a preset is loaded) and every effect that runs this frame is ready on ORG. Otherwise FX11 runs the frame, and
  each new reason is logged once as `[ORG] Effects11 runs on FX11: <reason>`.
- **Build, per effect, on first need.** Lower the effect's model and text (`Effect::desc`, `preprocessedSource`); each
  constant buffer of the lowering must have its bytes in `Effect::values`. Samplers come from their state
  blocks (`SamplerDesc` as the `D3D11_SAMPLER_DESC` FX11 makes, through `ShaderBindings::SamplerFromD3D11`), bare `SamplerState`s take D3D11's default. `ResourceName` textures are
  FX11's loaded files, imported with `FrameAnchors::D3D11Texture`. Passes compile when a plan first needs them, keyed by
  technique, pass and target format: `RasterProgram` from generated text (the same text for both stages, entries
  `OrgFxVS`/`OrgFxPS`, `-HV 2018`). Blend and rasterizer states become the pipeline's: a pass that sets none keeps the last
  one set, as FX11's Apply does, back to EffectManager's after CS's own draws; the blend factor is set on the list. Depth-stencil
  state does nothing (no depth view is bound). A pass whose sample mask lacks sample 0, or that sets hull or domain shaders,
  draws nothing on D3D11 and is left out; a compute shader on a pass is ignored. `cbuffer` variables are copied into their
  region. A geometry shader, a UAV, a parse or lowering error, or a DXC failure fails its effect until the next reload.
- **Plan.** `Planner::Build` replays `ExecuteEffects` in order and resolves FX11's ping-pong into fixed graph textures
  (`Effects11::<name>`): the tonemap's input (kMAIN, or another target with an upscaler on) copied into `Original`, a
  graph texture with a UAV, since engine targets may have none (a plain copy when the format and size match, as
  `CopyResource`, else CopyPS); colour correction of `Original` in place; `enbdepthoffield.fx` (Aperture, ReadFocus and
  Focus into kept 1x1/16x16 textures with history copies, then its chain into `HDRTemp`/`HDRTemp2`, copied back over
  `Original`; later effects read this frame's aperture as `TextureAperture`); then `Original` copied into kMAIN when kMAIN
  has an RTV (FX11 leaves its corrected image there), before the output copy; the downsample to 1024, 512 and 256 (three textures, since
  FX11 binds single mips only; each a bilinear half of the one before, which is the box filter GenerateMips gave); the
  bloom and lens chains (`Effect::ExecuteTechniqueSequence`'s rule, `RenderTarget` annotations to the `RenderTarget*`
  textures); adaptation (sun mask, `Downsample`, `Draw`, then a copy into `AdaptationHistory` for the next frame);
  enbeffect.fx into `SDRTemp`/`SDRTemp2` (or a plain copy of `Original` when no technique wrote the chain); postpass with
  `Scratch` as its temp; the dithered copy into the tonemap's output. Slots resolve, in order: a file, `TextureColor`
  (the chain input), `TextureDepth`, a `RenderTarget*` texture, the effect's named inputs (`TextureOriginal`,
  `TextureBloom`, `TextureLens`, `TextureAdaptation`, `TextureDownsampled`, `TextureCurrent`, `TexturePrevious`), else
  a 1x1 black texture (FX11's null view). A slot that names the pass's own target reads black, as D3D11 unbinds it.
- **Shape.** The plan is one `FrameAnchors::Register` of client `cs.effects11`, one pass per step, made through
  `RenderGraph::AnchorPasses`: CS's own draws (the copies, the downsamples, the sun mask), the colour correction dispatch
  and the plain copies are its `Draw`, `Dispatch` and `Copy`. The .fx passes stay a pass of their own: they draw
  Effects11's six-vertex quad, and one texture may fill several slots (black for every unbound one), which must stay one
  declared use. A key of the screen size, the engine imports, the output's format and size, the effects that run, and each
  selected chain and its `UIBinding` toggles registers a new plan when it changes. Value edits never do.
- **Values.** The commit runs `EffectManager::UpdateEffectValues` per effect (weather and time-of-day blending, the ENB SDK
  globals, extern bindings, the effect's own), all writing `Effect::values`, copies its constant buffers into the effect's
  image at the lowering's regions, and writes one latch region per pass with that pass's `ScreenSize`. Colour
  correction, the sun mask (`ENBAdaptation::SunMaskConstants`, a mask that changes nothing when the procedural sun is off)
  and the copies' dither are latch regions too. Handles are in the push block (the FX compiler's lowering).
- **Lifetimes.** Textures that FX11 reads across frames, or reads when their chain did not run (bloom, lens, HDRTemp, the
  `RenderTarget*` set, the adaptation pair), are History; the SDR pair, Scratch, the downsamples and the sun mask are
  Transient (aliased). Kept textures start at zero, as DXVK's D3D11 textures: a plan adds a one-shot pass
  (`PassDesc::once`) that only clears each kept texture not cleared yet, through a render target, since they have no UAV.
  The shape's executed signal marks them cleared for later plans; the clears are not part of the key, so they cost no
  second registration.
- **Snapshots.** Each shape keeps what its commit reads: the effect's values (held, so a reload does not free them), the
  regions, the values size and the `ScreenSize` offset, and the input and output imports it was planned for. A new shape
  runs only from the next graph build, so a run may still hold the older one. The commit cannot tell which, so it writes
  both latches; the new shape's `executed` signal (`ClientDesc::executed`) then makes it the running one. A shape claims
  the frame only when its input and output are this frame's, and leaves the frame to FX11 when an effect was reloaded
  after the plan.
- **Failure.** A graph failure (`onFailed`), or an exception out of `Prepare` or the commit, returns Effects11 to FX11
  for the session: `[ORG] Effects11 returns to FX11 for the session: <what>`. After a failed commit the next `Prepare`
  unregisters the passes. Nothing is thrown into the engine's call.
- **Text.** `D3DPreprocess`'s blob ends with the string's NUL; `Effect` drops it before keeping the text, and the lexer
  skips a NUL as whitespace (it was Rudy's `enbbloom.fx` "unexpected character at global scope" on the last line).

Not supported yet (the frame stays on FX11, logged):

- Geometry shaders (BasicRHI has no geometry stage) and UAVs (ORG has no owned null UAV view to stand in for FX11's
  unbound one).
- Encrypted presets (section 2). A file the runtime cannot lower or build is skipped the same way: the chain runs without
  it, and the Effects11 editor's status lists the file and why (`ORGFxRuntime::GraphSkips`). A reload tries the files
  again.
- A pass that reaches more than 28 textures and samplers.
- GPU timers per pass, and `Effects11::<effect> Pass <n>` profiler zones.

### Testing

The game instance's preset (Picta Aurbis) ships no `.fx` files, so FX11 logs that `enbeffect.fx` is missing and Effects11
stays off. Rudy ENB for Obsidian Weathers lowers and compiles completely: install its
`D:\Modlists\NordicSouls\mods\Rudy ENB for Obsidian Weathers\Root\enbseries.ini` and `Root\enbseries\` (all
`.fx`, `.fxh`, `SMAA.h`, `Modular Shaders\`, LUT and SMAA textures) as an MO2 mod above Picta (files at the mod's
root, as Picta's are). Its `[EFFECT]` section runs bloom, adaptation (with the procedural sun mask), enbeffect and
postpass, with lens and depth of field off. Scenarios: `tools/cs-ab/scenarios/fx-org0.env` (FX11) and `fx-org1.env`
(ORG); compare their shots. In the `fx-org1` log look for `[ORG] Effects11: <effect> parsed and lowered`, `[ORG]
Effects11 runs on the render graph: N passes`, and no `[ORG] Effects11 runs on FX11` or `[ORG] SPIR-V build` errors.

## 4. Out of scope

- Encrypted (`KIEFX`) presets: CS only sees the `fx_5_0` binary. They run on FX11 with the graph off; the graph skips them.
- Geometry, hull, domain and compute shaders in `.fx`, stream output, UAVs, `shared` variables and effect pools, dynamic
  shader linkage (`interface`), MSAA textures. Parsed and reported; an effect using geometry shaders or UAVs stays on
  FX11. A compute shader on a pass is ignored and a pass with hull or domain shaders is left out, as their draws do on D3D11.
- DX9-style render states (`ZEnable`, `AlphaBlendEnable`) and `sampler_state` initializers: parsed and reported.
- The CS-owned Effects11 shaders (volumetric rays, sun rays, colour correction): W4 ports them as ordinary dual-target
  shaders; this runtime only schedules them in the same anchor.
- `enbeffectprepass.fx`, `enbunderwater.fx`, `enbsunsprite.fx`: Effects11 does not run them today.

## 5. Risks

- **FXC-only HLSL.** DXC rejects some code FXC accepts (implicit conversions that become errors, `sampler2D`/`tex2D`,
  uninitialised `out`, literal-int overload ambiguity, `half`). Mitigation: `-HV 2018`, a compile-error log per pass,
  fallback to FX11. Measure with the corpus once lowering exists.
- **Numerics.** DXC/SPIR-V and FXC/DXBC differ slightly; screenshot A/B (FX11 vs `CS_ORG_FX=1`) is the acceptance test,
  not bit equality.
- **Stage linking.** Location assignment from semantics must match on both sides; a preset whose PS reads a semantic the
  VS does not write gets a zero-filled input on FX11 and must get the same here (the wrapper initialises it).
- **Defaults the evaluator cannot compute.** Rare (`= 1.0/2.2` is handled; function calls are not). Such variables
  report a diagnostic; the runtime then compiles a one-off probe or falls back.
- **Compile time.** About 50-100 pass stages per preset. The shader store caches by source hash; first load is slower
  than FX11's single `fx_5_0` compile.
- **Shape rebuilds** when the user toggles bound techniques in the editor: one graph build per toggle.
- **Preset text patches** (`ShaderPatches.json`) were written against FXC; they apply unchanged because they patch text.

## 6. Next steps

- GPU timers per pass, and the rest of the "not supported yet" list (section 3).

## 7. Extension API

An FX runtime is a likely extension-API piece: a plugin hands CS an `.fx` file (or text) plus the textures it binds by
name, and gets its techniques run as ORG passes at an anchor, with the UI variables exposed through CS's menu. The FX
compiler is a library in ORGModuleServices for that reason. Entries are in
[org-extension-api-notes.md](./org-extension-api-notes.md).
