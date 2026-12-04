# bfbplayer: the player missing at Bleak Falls Barrow's terrace (2026-12-03)

Lead bfbplayer, branch `fix/bfb-player-missing` from org_integration `165a5cf74`. Entry from lead pswx (`pswx.md`):
"Graph modes: the player is not drawn at Bleak Falls Barrow's terrace."

## Reproduction

New config `bfb-player`: clouds-water's moves without Physical Sky (`coc Riverwood`, then tcl and a setpos to 1875 -47096 8497,
looking west), one `terrace` shot. Guest drew no player (`bp-a`); D3D11 did (`bp-b`).

## Cause

Diagnostic runs (`bp-a` to `bp-h`, temporary logging, removed):

- `dclf:player-dump` at the terrace: every player geometry had phases 00 and was not pending. It was not in DCLF's set at all.
  Its bounds, hidden bits and the snapshot's `thirdPersonShown` were all right.
- Counting the player's registered passes: 2,700 a second went into the main renderers and none were withheld. Graph frames drop
  the engine's own draws ("scene views ... fell through to the engine: N of its draws were dropped"), so a geometry DCLF does not
  track is drawn by nobody, in every graph mode.
- In the coordinator: 25 player geometries were tracked in Riverwood, 0 at the terrace, and the mirror had the root.
- The move, step by step: the attach to the new cell's node found no category node (the cell's category nodes were not
  captured yet), and the detach then erased the geometries, as designed for a move into a category not yet known. When the new
  cell's category node appeared, `TrackAppearedCategories` walked its children and found the player's root unmirrored (the move
  had dropped its record). `MergeSubtree` pended it and asked for a mirror capture. But `RefreshBatchCategories` retried the
  pending list right after the walk, in the same batch, so the retry found the root still unmirrored and dropped it for good.
  The mirror had the root again a few batches later, but nothing walked it again.

Riverwood and Whiterun never show it because their setpos stays within loaded cells. Decisions 377 and 390 play no part (the
first is native's actor pre-cull, the second the occlusion map target; the player was not in the set to cull).

## Fix

`Coordinator::RefreshBatchCategories` (ApplyEvents.cpp):

- The pending list is taken before the category refresh, so a subtree pended by this batch's walk is retried from the next batch.
- A retry that is still unmirrored (`retriesUnmirrored`, filled by `MergeSubtree`) is pended again, holding its reference, for up
  to `kSubtreeRetryFrames` (60) scene frames from its first retry. Only then is it dropped (`subtreesDropped`). In `bp-i` the root
  was mirrored again 9 batches (35 ms) after the walk and its 25 geometries were tracked.

## Runs (after, stage `bfbplayer`, build `9be20245eed8`)

| Run | Result |
| --- | --- |
| `guest+bfb-player bp-fix` | passed, player drawn |
| `native-vulkan+bfb-player bp-fix` | passed, player drawn |
| `native-d3d12+bfb-player bp-fix` | passed, player drawn |
| `d3d11+bfb-player bp-fix` | passed, player drawn (as before) |
| `guest+clouds-water bp-fix` | passed, player drawn in `lake` |
| `guest-quick`, `native-quick`, `native-d3d12-quick` `bp-fix` | passed, same scene as before |

ApplyEvents.cpp and Classification.cpp compile alone with the build's flags.

## Left

- The lake's dark blotches in `clouds-water` are a separate entry (water reflection), not this one.
- Why the move drops the root's mirror record (rather than moving it) was not chased; the retry window covers it.

## Proposed decision-log line

bfbplayer (2026-12-03): the player vanished after a long teleport (coc Riverwood, setpos to Bleak Falls Barrow) in every graph
mode: the new cell's category walk found his root unmirrored, pended it, and the retry in the same batch dropped it, so DCLF
tracked none of his geometries and graph frames drop engine draws. Retries now start with the next batch and an unmirrored
retry waits up to 60 scene frames for its capture. New config bfb-player; player drawn in guest, native-vulkan, native-d3d12.
