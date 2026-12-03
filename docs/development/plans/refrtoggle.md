# refrtoggle: the first refraction toggle drew skin opaque

Lead refrtoggle, 2026-12-03, branch `fix/refraction-first-toggle` from `org_integration` 30f9befd6. Item from
[dclf-open-defects.md](../dclf-open-defects.md), "Graph-mode port gaps": "A refraction toggle's first 'on' can draw skin opaque
and untextured for several seconds."

## Cause

The "pink, untextured" parts were the player's bare skin: the head under the helmet and the body and hands under the armour,
drawn with their ordinary opaque bindings. They were not a waiting or placeholder binding.

SetRefraction changes every part of the player at once. Each part rebinds to a refraction key, and a drawn part keeps its current
binding until its new one is ready (`MergeJoin`: `MainReadyWith`, then `StageBinding`). That holds per part, not per reference.
The armour's refraction keys came ready first, so the armour turned invisible while the skin parts, whose keys were still
building, kept drawing opaque. With the armour gone the bare skin showed. Once the skin keys built, the skin turned too.

Evidence (native Vulkan, a temporary variant of `CS_DCLF_COLD_REFRACTION_MS` that slept on the build workers, so the keys finished
at different times; not committed):
the facegen head key was admitted at 11:29:06.7, after shot `on2` at 11:29:05.1, and every other part's key before it. `on2`
shows the player invisible except an opaque bald head (`rt-nvk-cold3`). With all keys late by the same amount, no part turns
early and no skin shows (`rt-nvk-cold2`).

## Reproducing a cold key

A warm run does not show it: the pipeline manifest (`Data/ShaderCache/v3/dclf-pipelines-*.txt`, shared by the lab) lists every
refraction key a run has built, and the startup step builds them before play (`rt-nvk1`: no on-demand Lighting builds, `on1`
equals `on1late`).

New test switch `CS_DCLF_COLD_REFRACTION_MS=<ms>` (cs-test `dclf.cold_refraction_ms`): the startup step leaves refraction
Lighting keys for play (33 in this scene), and their builds start that long after play asks, on a thread of their own so the
build workers stay free. `--set dclf.cold_refraction_ms=8000` with `refraction-toggle` gives a cold first toggle every run.

## Fix

`Coordinator::RefractionGroupWaits` (`AccumulatePhase.cpp`): a rebinding part whose new or current pipeline is a refraction key
stays staged, even when its own binding is ready, while another staged part of the same reference (`Tracked::moveKey`) still
waits on its binding. The pipeline admission that readies the last part re-queues every staged part, so they all switch in the
same pass. A part held more than 600 scene frames (`StagedBinding::since`) switches alone, so a key that never builds cannot pin
its reference.

This follows the "last ready form" model: until every part can draw as refraction, the whole reference keeps drawing as it was.

## Evidence after the fix

| Run | Mode | Cold | on1 | on1late | on2 |
| --- | --- | --- | --- | --- | --- |
| rt-nvk-fix1 | native Vulkan | workers held (temporary variant) | opaque whole | opaque whole | opaque whole (head key still building), no skin alone |
| rt-nvk-fix2 | native Vulkan | 8000 ms | opaque whole | invisible | invisible |
| rt-guest-cold | guest | 8000 ms | opaque whole | opaque whole (shot 8.0 s after the toggle, at the delay) | invisible |
| rt-d12-cold | native D3D12 | 8000 ms | opaque whole | invisible | invisible |
| rt-nvk-warm, rt-guest-warm, rt-d12-warm | all three | warm | invisible | invisible | invisible |
| rt-d3d11b | D3D11 | | invisible | invisible | invisible |

off1 and off2 show the player whole in every run. Warm `on1` matches `on1late` and D3D11 in all graph modes. Before the fix,
`rt-nvk-cold` and `rt-nvk-cold3` showed the bald head alone in `on2`. All three graph modes take the same path, so the defect was
in all three.

`refraction-toggle` cannot run in D3D11 as it is: its `dclf:player-dump` steps fail without DCLF. `rt-d3d11b` used a copy of
the config without them (not committed).

## Left

- A cold first toggle still waits for its keys before the player turns invisible. That is several seconds when SPIR-V must be
  compiled. A refraction key's Lighting pipeline is never drawn (the refraction pass binds its own pipeline;
  `PipelineExpander.cpp` says the same), but `MainReadyWith` still waits for its set entry (`PipelineDrawableIn`). Not needing
  that build for refraction keys, or a cheap stand-in entry, would make the first toggle as fast as the refraction pipeline.
  Expected gain: no wait at all. It touches set indexing (classes, constants tables, z groups), so it is not done here.
- Precompiling refraction keys ahead: not done. The keys are recorded in the manifest once built, so only the first ever toggle
  per key set is cold. Predicting them means a refraction variant of every actor key (two per part in this scene: pass with and
  without `0x400000`), about doubling actor builds at startup.

## Decision line (proposed)

refrtoggle: the first refraction toggle's "pink skin" was the bare skin under armour that had already turned. A reference's
parts now switch to refraction together: ready parts stay staged while a sibling (same `moveKey`) waits, up to 600 frames.
Test switch `CS_DCLF_COLD_REFRACTION_MS` gives a cold toggle on a warm manifest.
