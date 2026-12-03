# settle426: every load hold ended at its stall with 426 objects waiting on "pipeline"

Lead settle426, 2026-12-03, branch `fix/load-hold-settle` from org_integration 58b201979.

## Cause

The 426 objects were all water: `DefaultProceduralWater:0`, `Water`, `Water1024:0` and unnamed water shapes, with key raster
`0x40000` (the Water program family's key bit), three keys (VS/PS `1A`, `21A`, `61A`, layout `0001B00000650400`). A probe in the
publication logged, for every slot waiting on reason 0, why it waits: all 426 had their key requested (`requested true`), with
current lookups, and **not in the catalog**. That means the lane never registered the key, so it was neither built, pending nor
failed. A second probe in the pipeline lane showed why. `TryRequest` put each water key in `l.blocked` with "no family source":
the frame input's `familySource[Water]` was null.

`familySource[Water]` comes from `ShaderPrograms::FamilyShader(Water)` (the water feature's `programSource`). Only
`ShaderPrograms::Precompile` set it, and only Community Shaders' compile tasks (`ShaderCompilationTask::Perform`) call it, one per
Water variant they compile. A warm load that makes no Water compile task leaves it null for good. Blocked keys are retried only
when the frame input changes, and that input never changed. So the water shapes waited on "pipeline", a transient reason, for the
whole session. Every hold after them ended by its 5 s stall release (longer when other waits stacked up). After the release the
engine's batches at the EngineDraws anchor still drew the unclaimed water, so the shots were complete.

Whether a load hit it depended on timing. `quick` (the autoloaded save) and guest's `sun-glare` usually got a Water compile task
before or during the hold and settled. Native `sun-glare` (the coc to Honningbrew Meadery) never did: 930 water objects still
waited at the shots.

## Change

`fix(dclf): record family shaders at engine load` (4d2818499). The engine's shader load hook (`BSShader_LoadShaders`, which already
calls `DrawcallLimitFix::PrecompileFamilyStages` for every loaded vertex and pixel shader) now also calls the new
`ShaderPrograms::NoteFamilyShader`. That stores the shader as its program family's engine shader. `Precompile` uses the same
function. No queue order, priority or hold progress counting changed.

## Evidence

Hold endings (`C:/Modding/CS-AB/runs`), warm, default settings:

| config | before | after (`*-settle426a-*-final`) |
| --- | --- | --- |
| native-vulkan+sun-glare | released at stall 5.4-5.5 s (`1203-101119-dir3`, `1203-134149-dir3`, `1203-154624-...-probe3`, kept: its log has both probes), 7.1-9.6 s with other waits | settled 1.36 s (`1203-155538`) |
| native-d3d12+sun-glare | released at stall 5.4-5.5 s (`1203-120301-vksun`, `1203-132033-vksun`, `1203-132246-vksun`) | settled 2.92 s (`1203-155630`) |
| guest+sun-glare | settled 2.9-3.8 s (`1203-134241-dir3`, `1203-132702-vksun`) | settled 3.61 s (`1203-155720`) |
| native-vulkan+quick | settled 1.35 s (`1203-153703-dir3`) | settled 1.60 s (`1203-155814`) |
| native-d3d12+quick | settled 1.99 s (`1203-133326-vksun`) | settled 1.54 s (`1203-155851`) |
| guest+quick | settled 0.86-0.98 s | settled 1.24 s (`1203-155930`) |
| native-vulkan+river / native-d3d12+river | settled | settled 1.20 s / 2.31 s; both passed against their references |

The quick and guest times move within run-to-run noise (CPUs were saturated by other leads' builds during the after runs).
Native sun-glare shots went from "objects waiting: pipeline 930" to "objects waiting: none". All runs passed, all shots complete.
The river shots show the water drawn by the water family (passed against refs).

## What is left

Nothing for this entry. A missing family source still blocks a family's keys silently. If another family lacks its source one
day, the probe's question (requested, in the catalog, failed or pending) finds it again in one run.

## Proposed decision-log line

settle426: the 426 objects every native load hold waited on were water shapes whose Water family keys sat blocked on a null family
source, because only CS compile tasks recorded the family's engine shader and warm loads made none. The engine's shader load now
records it (4d2818499). Native sun-glare holds end settled (Vulkan 5.4 -> 1.4 s, D3D12 5.4 -> 2.9 s), no queue or hold-counting
change.
