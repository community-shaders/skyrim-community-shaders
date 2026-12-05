# ImageSpace restructure (lead imagespace, 2026-12-04)

Source: the cleanrg survey's ImageSpace batch (split the TU, one encoder per step variant and HDR key, one place for the
armed/capture fork, break up BuildChainSteps and BuildWorldSteps, comments without history). Base 3886975ec (decision 424 plus
cleanup3). A refactor: no behaviour, feature or performance change intended.

## What changed

ImageSpace.cpp included nine `.inl` files inside one anonymous namespace (about 11k lines), and each file saw everything included
before it. Now every part is a translation unit under `src/RenderGraph/Engine/ImageSpace/`, with a header for what other parts use
and its file-local code in anonymous namespaces:

| File | Holds |
|---|---|
| Core.h/.cpp | the covered effects (kEffects), names of engine targets, Spec and its latch layout, the step clients' state (IS), programs, passes, batches |
| NativeSteps.h/.cpp | rows from an engine param, sprites and shapes for native steps; the armed step's state |
| StepSource.h/.cpp | every native-or-captured decision (below) and ArmedStep |
| Draws.h/.cpp | effect scopes, the raised shape, TakeDraw/TakeDispatch, RenderOrNative/DispatchOrNative |
| Hooks.h/.cpp | the detours, Install, InstallSlotHooks, the foreign-hook check, RenderWorldImageSpace |
| StepKeys.h | WorldScope, StepKey and the variant encoders |
| Steps.h/.cpp | step groups (StepGroup, StepPart, StepTable, MakeStepSpec, StageStep, CheckStepState) |
| WorldSteps, ChainSteps, StartSteps, MenuSteps (.h/.cpp) | the four step groups |
| NativePost.h with NativePost, LensFlares, Screenshots, NativeWorld, NativeStart (.cpp) | the native families |
| ImageSpace.cpp | the public entry points |

The split was made by a script that moved bodies unchanged and generated the declarations, then fixed by hand where a file used
another's local name. Setup's slot effect hooks moved to Hooks.cpp (InstallSlotHooks).

One encoding: `StepKeys.h` `Variant::` has one encoder (and decoder) per kind of step: Parity, kRayMarchMask, SaoRawAo, SaoBlurH,
SaoComposite/kSaoCompositeCopy, InOut, Iblf, Inner, Luminance, BrightPass, Tonemap, Taa, kTonemapRouted/kTaaRouted, SaoCs,
Displacement, MenuParity. The builds, the hooks (TakeWorldStep, ChainKeyOf, TakeStartStep, TakeMenuStep, UiSceneKeyOf) and the
native steps (NativeWorld, NativePost) all use them. `HdrStepOf(place, effect, parity, level, levels)` is the one key of an HDR
effect step for the world chain and for a menu scene (the place carries the menu's source and final target); AddHdrSteps, both
HDR draw hooks and native HdrSteps call it, and MenuHdrKey (the remapping of world keys to menu keys) is gone. Native HdrSteps
passes its own "last level" to keep its chain groups as before.

One fork: StepSource answers where a step's constants (StepConstants, the old four branches of StageStep), targets (DrawTargets),
loaded textures (SlotSource, SpriteTexture), geometry (DrawGeometry), sprite constants (SpriteConstants), flow copy source
(FlowSource) and viewport rule (WholeOutput) come from, and whether engine state is bound (EngineStateBound). ArmedStep arms a
native step for a scope and on leaving clears armed, compute rows, full viewport, flow source and masks; the eight arm sites each
reset their own subset before. The face tint bake's masks moved from MenuSteps (bakedMasks) to the armed state (NativeSteps masks).

Named steps: BuildChainSteps is MakeChainTargets, ChainStepList (AddSaoCs, AddLensFlares, AddImageBasedFlares, AddComposites,
AddPreTonemapSlots, AddHdrCopy, AddHdr, AddTonemaps, AddTaa, AddScreenshot, AddPostTonemapSlots, AddUpsample, AddCapture) and
RegisterChainPart, whose three copy builders share ChainPartBuild::AddCopy. BuildWorldSteps is MakeWorldTargets, WorldStepList
(AddReflections, AddSao, AddSnow, AddComposite, AddWaterBlend) and RegisterWorldPart. Section bodies moved unchanged, in the same
order, so the step lists and entries are the same.

Comments: file comments at the top of each file without "Included by"; the lost namespace comments restored; the stale
ImageSpace.h overview and NativeStepNow comments rewritten; an orphaned doc block moved to DeclareChainSteps; three mis-indents.

Kept as is (user decision): a family another mod hooks stays on the engine path (CheckForeignHooks).

## Evidence

- Opt (unity) build and link; every ImageSpace .cpp compiled alone in build\NoUnity after each step.
- Merged org_integration (cleanup3: FrameCamera::WorldToScreen in LensFlares, CodeCheck's FollowJumps/InModule/OwnModule) before
  the split, so the split carries those changes.
- Game runs (user direction: one smoke run, no shot comparisons): native-vulkan+boot to warm the stage's shader cache, then
  native-vulkan+quick passed; the shot looks right (tonemap, bloom, TAA, HUD), no tap errors, and the builds' pass counts match a
  pre-refactor native-vulkan run (world 47 + 2, post chain 60 / 83 / 72, start 51, menus 41). Runs deleted; stage imagespace kept.

## Left

- More of the survey's batch 7 (KeepRenderTargets = KeepTargets, TintRows = NativeSteps::Rows, one hook table for Install and the
  foreign-hook check, engine globals through G()/WG(), the NativePost/NativeSteps renames) was not in this task.
- Core.cpp is still about 1.2k lines and NativePost.cpp about 1.8k; both have one job each now.
