# ORG FX runtime: ENB-style `.fx` presets without FX11

The `.fx` front end (parser, DXC rewrites, value store and lowering) is ORGModuleServices' FX compiler
(`extern/ORGModuleServices/include/ORGModuleServices/Fx/`, design in `extern/ORGModuleServices/docs/fx.md`). This document
covers what Community Shaders builds on it: loading presets in graph mode and running their passes (`ORGFxRuntime`).

Effects11 runs ENB-style `.fx` presets at the Tonemap position. On the plain D3D11 path it uses FX11
(`D3DX11CreateEffectFromMemory`, `src/Features/Effects11/Effects/Effect.cpp`), a D3D11 library that owns the shaders, constant
buffers and state objects and binds them with `ID3DX11EffectPass::Apply`. In the graph modes FX11 never compiles or draws an
effect: CS parses the `.fx` text itself, DXC compiles each pass, and the passes run as ORG raster passes at the Tonemap anchor.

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
them (`enbsmaa.fx` is only included by postpass). The volumetric and sun rays passes and the adaptation sun mask are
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

The corpus is the unencrypted presets checked so far: NAT (HexRim, 7 files), Rudy ENB for Obsidian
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

## 3. Execution on ORG (`src/Features/Effects11/ORG/ORGFxRuntime.{h,cpp}`)

The seams: `Hooks.cpp`'s tonemap thunk calls `ORGFxRuntime::Prepare(targets)` before `FrameAnchors::Run(Tonemap)`;
`Effects11::RenderTonemap` returns at once in graph mode; `EffectManager::Apply` calls `Invalidate()` before Effects11 reloads
its effects; `Effects11::PostPostLoad` reserves the Tonemap anchor. On the plain D3D11 path all four do nothing and FX11 draws.

- **FX11 never draws in graph mode.** `Prepare` notes the frame's targets and runs the chain the frame's schedule holds, when
  Effects11 owns the tonemap and a preset is loaded. A frame without a held chain (no plan before the first tonemap, the stage's
  schedule lags behind a revision, or the frame has no stage for it) draws the game's own tonemap, each reason logged once as
  `[ORG] Effects11 draws no chain this frame`. A tonemap after the frame's stage, such as a menu scene's, is not the world's and
  runs no chain.
- **Per effect, at load.** Lower the effect's model and text (`Effect::desc`, `preprocessedSource`); each constant buffer of the
  lowering must have its bytes in `Effect::values` (log: `[ORG] Effects11: <effect> parsed and lowered`). Samplers come from
  their state blocks (`SamplerDesc` as the `D3D11_SAMPLER_DESC` FX11 makes); bare `SamplerState`s take D3D11's default.
  `ResourceName` textures are Effects11's loaded files, imported with `FrameAnchors::ImportTexture`. Blend and rasterizer states
  become the pipeline's: a pass that sets none keeps the last one set, as FX11's Apply does, back to EffectManager's after CS's own
  draws; the blend factor is set on the list. Depth-stencil state does nothing (no depth view is bound). A pass whose sample mask
  lacks sample 0, or that sets hull or domain shaders, draws nothing on D3D11 and is left out; a compute shader on a pass is
  ignored. `cbuffer` variables are copied into their region.
- **Skipped files.** A `.fx` file the graph cannot run (encrypted, a parse or lowering error, a geometry shader or UAV, a pass
  DXC or the pipeline rejects) is skipped: the chain runs without it, or not at all without `enbeffect.fx`. A failure is part of
  the plan it happened in (`FxPlan::skipped`), and that plan is made without the file, so a build of an older preset says nothing
  about a reloaded one. The overlay's error card and the Effects11 editor's status list each skipped file and why
  (`ORGFxRuntime::GraphSkips`).
- **Programs.** Each pass is a `RasterProgram` from generated text (the same text for both stages, entries `OrgFxVS`/`OrgFxPS`,
  `-HV 2018`), keyed by technique, pass, target format and blend and raster state. The whole chain is one declared program: the
  programs lane plans it and builds every program the plan names before the revision that uses it starts, so the render thread
  never compiles, and a client is always assembled from the plan its programs were built for.
- **Plan.** `Planner` gets an `FxShape` and nothing else: no feature, manager, setting or texture. Its `Build` replays `ExecuteEffects` in order and resolves FX11's ping-pong into fixed graph textures
  (`Effects11::<name>`): the tonemap's input (kMAIN, or another target with an upscaler on) copied into `Original`, a
  graph texture with a UAV, since engine targets may have none (a plain copy when the format and size match, as
  `CopyResource`, else CopyPS); colour correction of `Original` in place; `enbdepthoffield.fx` (Aperture, ReadFocus and
  Focus into kept 1x1/16x16 textures with history copies, then its chain into `HDRTemp`/`HDRTemp2`, copied back over
  `Original`; later effects read this frame's aperture as `TextureAperture`); then `Original` copied into kMAIN when kMAIN
  has an RTV (FX11 leaves its corrected image there), before the output copy; the downsample to 1024, 512 and 256 (three
  textures, since FX11 binds single mips only; each a bilinear half of the one before, which is the box filter GenerateMips
  gives); the bloom and lens chains (`Effect::ExecuteTechniqueSequence`'s rule, `RenderTarget` annotations to the
  `RenderTarget*` textures); adaptation (sun mask, `Downsample`, `Draw`, then a copy into `AdaptationHistory` for the next
  frame); enbeffect.fx into `SDRTemp`/`SDRTemp2` (or a plain copy of `Original` when no technique wrote the chain); postpass
  with `Scratch` as its temp; the dithered copy into the tonemap's output. Slots resolve, in order: a file, `TextureColor`
  (the chain input), `TextureDepth`, a `RenderTarget*` texture, the effect's named inputs (`TextureOriginal`, `TextureBloom`,
  `TextureLens`, `TextureAdaptation`, `TextureDownsampled`, `TextureCurrent`, `TexturePrevious`), else a 1x1 black texture
  (FX11's null view). A slot that names the pass's own target reads black, as D3D11 unbinds it.
- **Shape.** `Prepare` observes, each tonemap, the targets, the effects that run, and each one's selected chain with its
  `UIBinding` toggles as they stand after the settings, overlay and weather writes, so no writer has to announce a change. The
  shape (`FxShape`) is what of that the plan depends on. The images' textures and the display size are looked up when the client is
  assembled (`Impl::Assemble`), so a resize keeps the plan. A new plan and its textures' new versions switch in together. Value
  edits never plan again. The plan is one client, `cs.effects11`, declared on the display size and what is observed, with one pass per
  step made through `RenderGraph::AnchorPasses`: CS's own draws (the copies, the downsamples, the sun mask), the colour
  correction dispatch and the plain copies are its `Draw`, `Dispatch` and `Copy`. The .fx passes stay a pass of their own: they
  draw Effects11's six-vertex quad, and one texture may fill several slots (black for every unbound one), which must stay one
  declared use.
- **Values.** The commit runs `EffectManager::UpdateEffectValues` per effect (weather and time-of-day blending, the ENB SDK
  globals, extern bindings, the effect's own), all writing `Effect::values`, copies its constant buffers into the effect's
  image at the lowering's regions, and writes one latch region per pass with that pass's `ScreenSize`. Colour correction, the
  sun mask (`ENBAdaptation::SunMaskConstants`, a mask that changes nothing when the procedural sun is off) and the copies'
  dither are latch regions too. Values never go in the push block, so recordings stay reusable; the handles do. The commit
  runs the plan the frame's schedule holds, which may be older than the newest, with the values that plan was made for (held,
  so a reload does not free them). A reload after the plan runs the plan's last values until the new plan switches in.
- **Lifetimes.** Textures that FX11 reads across frames, or reads when their chain did not run (bloom, lens, HDRTemp, the
  `RenderTarget*` set, the adaptation pair), are kept; the SDR pair, Scratch, the downsamples and the sun mask are transient
  (aliased). Kept textures start at zero, as DXVK's D3D11 textures do: a plan adds a one-shot pass (`PassDesc::once`) that
  only clears each kept texture not cleared yet, through a render target, since they have no UAV.
- **Failure.** A file the graph cannot run is skipped (above). Any other plan, build or commit failure is fatal
  (`RenderGraph/Fatal.h`): the message names what failed.
- **Text.** `D3DPreprocess`'s blob ends with the string's NUL; `Effect` drops it before keeping the text, and the lexer skips
  a NUL as whitespace.

Not supported (the file is skipped, as above):

- Geometry shaders (BasicRHI has no geometry stage) and UAVs (ORG has no owned null UAV view to stand in for FX11's unbound
  one).
- Encrypted presets (section 2).
- A pass that reaches more than 28 textures and samplers.

There are no GPU timers or profiler zones per `.fx` pass.

### Testing

The cs-test configs `effects11` (the chain and the rays changed mid-session) and `effects11-programs` (the programs lane's
builds) cover the runtime; each names what it needs in its header. They need a preset whose `.fx` files the runtime can
parse, and "Post Processing Mode" set to "Effects11" in the saved settings for the run. Compare the shots of a graph mode
with the same config on `d3d11` (FX11). In the log look for `[ORG] Effects11: <effect> parsed and lowered`,
`[ORG] Effects11: FX chain built for the next revision`, and no skipped files or `[ORG] SPIR-V build` errors.

## 4. Out of scope

- Encrypted (`KIEFX`) presets: CS only sees the `fx_5_0` binary. They run on FX11 on the plain D3D11 path; the graph skips
  them.
- Geometry, hull, domain and compute shaders in `.fx`, stream output, UAVs, `shared` variables and effect pools, dynamic
  shader linkage (`interface`), MSAA textures. Parsed and reported; an effect using geometry shaders or UAVs is skipped. A
  compute shader on a pass is ignored and a pass with hull or domain shaders is left out, as their draws do on D3D11.
- DX9-style render states (`ZEnable`, `AlphaBlendEnable`) and `sampler_state` initializers: parsed and reported.
- The CS-owned Effects11 shaders (volumetric rays, sun rays, colour correction) are ordinary dual-target shaders with
  their own graph passes; this runtime only schedules colour correction and the sun mask in the same anchor.
- `enbeffectprepass.fx`, `enbunderwater.fx`, `enbsunsprite.fx`: Effects11 does not run them.

## 5. Risks

- **FXC-only HLSL.** DXC rejects some code FXC accepts (implicit conversions that become errors, `sampler2D`/`tex2D`,
  uninitialised `out`, literal-int overload ambiguity, `half`). `-HV 2018` covers part of it; a file DXC rejects is skipped
  with DXC's messages in the log.
- **Numerics.** DXC/SPIR-V and FXC/DXBC differ slightly; a screenshot comparison against FX11 is the acceptance test, not
  bit equality.
- **Stage linking.** Location assignment from semantics must match on both sides; a preset whose PS reads a semantic the
  VS does not write gets a zero-filled input on FX11 and must get the same here (the wrapper initialises it).
- **Defaults the evaluator cannot compute.** Rare (`= 1.0/2.2` is handled; function calls are not). Such variables
  report a diagnostic.
- **Compile time.** About 50-100 pass stages per preset. The shader store caches them; a first load compiles more than
  FX11's single `fx_5_0` compile.
- **Shape changes** when the user toggles bound techniques in the editor: one new plan per toggle.
- **Preset text patches** (`ShaderPatches.json`) are written against FXC; they apply unchanged because they patch text.

## 6. Extension API

An FX runtime is a likely piece of a plugin API: a plugin hands CS an `.fx` file (or text) plus the textures it binds by
name, and gets its techniques run as ORG passes at an anchor, with the UI variables exposed through CS's menu. The FX
compiler is a library in ORGModuleServices for that reason.
