# alias-fatal: "Binding replacement requires a structural alias edit"

Lead `alias-fatal`, branch `fix/alias-fatal` (org_integration 2e12bec4f), worktree `org-port-worktrees/alias-fatal`. ORG branch
`fix/alias-fatal` in `extern/OpenRenderGraph` (from 2ef63de). /O2 builds (`build/Opt`: the Dev-Fast preset with
`-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170 unless marked, RTX 5080.

## The fatal

SE 1.5.97, native-vulkan quick, 2026-11-29 (run `1129-203232-rw-b2-se-native-vulkan-quick-b2-se2`):

```
[ORG] fatal: the recording of the CS stage: deferred+water (slot 3): Binding replacement requires a structural alias edit:
resource 57 moved from pool 0xa7227de3eadded5f offset 2457600 size 8847360 to pool 0xa7227de3eadded5f offset 0 size 8847360
```

`GraphEditTransaction::ReplaceBinding` (ORG `PersistentGraph.cpp`) throws it when a non-structural edit changes a binding's alias
placement (heap, pool, offset, size or continuation). The binding edit came from the deferred+water graph's preparation
(`BindPersistentFrame`, backing poll): the resource's backing had changed, so the slot was bound again, as a plain binding edit.

## Cause

A transient that the graphs of two epochs use was placed by each graph's own alias plan, and the two plans put it at different
offsets. Each epoch's graph packs only its own uses, so it agrees with the other graph only while both have the same other
transients in that pool.

The sequence in the failing run (log lines in the run's `CommunityShaders.log`):

1. CS registers its declared transients (`SSS::DiffuseNoAlbedo` and others, `Frame/Declare.cpp`) in every stage's graph, so the
   deferred+water stage (epoch 13) and the water stage (epoch 14) hold the same resource objects.
2. Both graphs auto-alias them into planner pool 60767 (`0xa7227de3eadded5f`, render targets). With the frame alias arena each
   graph reserves its own range of the same arena block for its own frame position (13 at position 6, 14 at position 8), both at
   `[0, 11304960)`. Epoch 13 has two candidates there: one of 2,457,600 bytes at 0 and resource 57 (8,847,360 bytes) at 2,457,600.
   Epoch 14 had the same two, so it placed resource 57 at the same offset, and every re-placement of it by either graph left the
   other graph's binding at the same place (a new backing generation, the same alias admission: a compatible binding update).
3. At frame 655 the water stage's graph alone was rebuilt (a staged build, graph 7 -> 8; the deferred+water graph was not). Its new
   plan had only resource 57 in pool 60767 (`candidates=1 ... rematerialized=1`, `reserved ... at [0, 8847360)`), so it placed it
   at offset 0 and rematerialized it there.
4. The deferred+water graph's next preparation found the resource's backing changed and bound it again as a plain binding edit.
   Its executable had admitted offset 2,457,600, so `ReplaceBinding` refused offset 0: the fatal.

Nothing guarded this without a frame placement. `AliasPlacedByOtherEpoch` (a plan must not move a resource another epoch's graph
placed) is only consulted inside the frame placement step, which is off by default.

Why it is rare: the two graphs nearly always rebuild together (frame revisions stage every stage), and then their layouts agree.
The passing run beside it (`1129-203434-...-b2-se3`, 20:35:03) shows the same change of the water stage's candidates with the
deferred+water graph rebuilt in the same revision, both moving resource 57 to offset 0. The fatal needs one epoch rebuilt alone
while its candidates in the shared pool differ from the other epoch's. The older runs fit the same pattern: `1122-025203`
(vram-loads) has epoch 14 rematerializing both shared candidates at `[0, ...)` while epoch 13's range sits at 8,847,360, then the
deferred+water fatal; `1116-005315` (validation, no frame arena) has epoch 47 re-placing transients epoch 46 had just placed. One
older run (`1122-034203`, river) had frame placement on and is a different path (open items).

It is a real hazard, not a false alarm. Had the binding been taken, the deferred+water graph would have run resource 57 at offset 0,
over the bytes its plan gave its other transient (`[0, 2457600)`), which its executable never checked for overlaps or ordered.

## Fix (ORG `fix/alias-fatal`)

- **Multi-epoch transients get memory of their own while no frame placement plans them**
  (`PlanPersistentAliasPlacement`, `RenderGraphPersistentStructural.cpp`). A plan that finds a candidate last placed by another
  epoch's graph marks it (`NoteMultiEpochTransient`, kept per resource by weak pointer). With no frame placement, a marked
  candidate is not pooled (exclusion "used by several epochs' graphs (only a frame placement places it)") and takes the
  standalone path, which already takes a resource out of another graph's placement. Manual pools, shared (two-device) pools and
  frame placements are left as they were. The log names each one once: `Persistent alias plan: '<name>' is used by the graphs of
  epochs A and B; without a frame placement it gets memory of its own`.
- **A graph whose placed transient moved under it plans again** (`BindPersistentFrame`). Each placement record now keeps the
  resource (weak) and the backing generation the graph made. The preparation compares them; if another graph placed the resource
  again or gave it memory of its own, the graph runs the forced re-placement (a structural edit, the same path as
  `adoptedMoved`), so the new backing is bound where the executable re-validates it instead of as a plain binding change. Frozen
  graphs keep their bindings; with a structural build in flight the binding stays until that build installs (its plan binds the
  new backing). Log: `Persistent alias plan: epoch N plans again, since another graph moved '<name>', which it placed`.
- **The plan uses the generation too.** A pooled candidate whose place is unchanged but whose backing another graph replaced is
  placed again (it no longer skips it), the keep-backing path adopts a resource that moved away, and the standalone path no longer
  dematerializes a backing another graph made since (it binds it in the structural edit instead).
- **The fatal names its cause.** The backing poll catches the refusal and appends the epoch, the frame, the resource's name, what
  this graph placed (pool, offset, generation), the backing's current generation and the resource's last six placement events
  across all graphs (`AliasPlacementHistory`: placed, given back by a plan, taken out of another graph's placement, made
  standalone, given back at a graph's end, with epoch, frame, pool, offset and generation). Events are recorded only by plans and
  graph ends, so this costs nothing per frame. The per-preparation check walks the graph's few placement records.

### Should it be fatal?

It stays fatal. The refusal guards a real overlap the executable never checked; with the fix the path that produced it plans again
in a structural edit before the binding is replaced, so the refusal is left only for paths nobody expects (now with the
resource's history in the message). Turning the refusal itself into a rebuild would hide whatever moved the resource.

## Evidence

- **Reproduction (ORG test).** `PersistentVulkanHostTests several` (new): two epochs share one auto-aliased 1 MB transient; epoch 1
  also writes a scratch buffer of its own first, so its plan puts the shared transient at 1 MB while epoch 0's puts it at 0.
  Without the fix it fails at the second frame with the same refusal: `Binding replacement requires a structural alias edit:
  resource 2 moved from pool 0xfbbfce424fe0a3fb offset 0 size 1048576 to pool 0xfbbfce424fe0a3fb offset 1048576 size 1048576`.
  With the fix it passes 16 frames: first builds, a rebuild of each epoch alone, and async epochs, each epoch reading back what it
  wrote. The log shows the mark (`'test.several.shared' is used by the graphs of epochs 0 and 1`) and epoch 0's single re-plan.
- **The new message.** With the fix switched off by hand (a local build only), the refusal reads: `... (epoch 0, frame 2,
  'test.several.shared', which this graph placed at pool 0xfbbfce424fe0a3fb offset 0 with backing generation 1; its backing is now
  generation 3; its history: placed by epoch 0 at frame 0 (pool ... offset 0 size 1048576), generation 1; placed by epoch 1 at
  frame 0 (pool ... offset 1048576 size 1048576), generation 3)`. The frames are each graph's own counters.
- **In the game.** Every native and guest run now logs the two shared transients once, `ImageSpace::SSRMaskDownsampled`
  (2,457,600 bytes, the one ahead of resource 57) and `ImageSpace::SAOBlurTemp` (8,847,360 bytes, resource 57's size), both used
  by epochs 13 and 14, and epoch 13 plans again once at frame 5 after epoch 14 took them out of its placement. Nothing else
  re-plans. They now take about 10.8 MB of standalone memory instead of sharing the arena's bytes.
- **ORG's other host test modes** gave the same results with and without the fix (sync, revision, inline, arena, placement,
  leases, rebinding and contributor pass; async, reuse, segment, external, built, split and segment-external exit with an access
  violation and retired fails, all equally on the base: they are not run in CS's build and are left as found).

## Runs

AE 1.6.1170, /O2, stage `alias-fatal`, label `af1`, all passed:

| Config | Run | Notes |
|---|---|---|
| native-vulkan+quick | `1129-221657-alias-fatal-native-vulkan-quick-af1` | 2 shared transients marked, 1 re-plan, no refusal |
| guest+quick | `1129-221758-alias-fatal-guest-quick-af1` | the same |
| d3d11+quick | `1129-221841-alias-fatal-d3d11-quick-af1` | no graphs place anything |
| native-d3d12+quick | `1129-221928-alias-fatal-native-d3d12-quick-af1` | the same as native-vulkan |
| native-vulkan+upscalers | `1129-222022-alias-fatal-native-vulkan-upscalers-af1` | dlss, fsr, taa, xess; CPUs partly busy with another lead's build |
| native-vulkan+vram-loads | `1129-222143-alias-fatal-native-vulkan-vram-loads-af1` | the 1122 fatal's config |
| native-vulkan+river | `1129-222310-alias-fatal-native-vulkan-river-af1` | |
| native-validation | `1129-222447-alias-fatal-native-validation-af1` | the 1116 fatal's config |

(The first `af1` attempt, `1129-221405`, was not run: started from the worktree, which has no lab helper.)

CS's own sources are unchanged (only the ORG pin), and ORG is not compiled in unity batches, so the non-unity build is the base's.

## Open items

- SE 1.5.97 native-vulkan quick was not run; the path is the same code in AE and every AE native run exercises it.
- `1122-034203` (river) failed with frame placement on (`framePlacement=4`, epoch 14 placing from it with `rematerialized=0`), a
  different path. Frame placement is off by default; whoever turns it on again should run `several` with it on.
- The two transients now cost ~10.8 MB of their own. A frame placement (one plan over every epoch's uses) is the way to alias them
  again.
- Several ORG host test modes crash in this build configuration on the base as well (above).

## Proposed decision line (298 or next)

298. **alias-fatal: one backing for a transient several epochs use** ([alias-fatal.md](alias-fatal.md)). The rare native fatal
     "Binding replacement requires a structural alias edit" came from two stages' graphs (deferred+water and water) each placing
     the same declared transients (`ImageSpace::SSRMaskDownsampled`, `ImageSpace::SAOBlurTemp`) by their own plans: when one stage
     was rebuilt alone with different transients, its plan moved them under the other stage's executable. ORG now gives a
     transient that several epochs' graphs place memory of its own while no frame placement plans it (~10.8 MB), a graph whose
     placed transient moved under it plans again in a structural edit, and the refusal names the resource and its last
     placements. It stays fatal. ORG test `several` fails before and passes after; quick in four modes, upscalers, vram-loads,
     river and native-validation passed.
