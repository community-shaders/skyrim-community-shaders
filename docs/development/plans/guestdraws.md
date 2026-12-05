# Guest first-load dropped draws (lead guestdraws, 2026-12-05)

Base `435e39a07` (org_integration), branch `fix/guest-first-load-draws`, worktree wt-c, Opt build, stage `guestdraws` (shader
cache seeded by hand from `sweep2`'s). RX 6600, hang markers on, every run exclusive and in the background.

## The problem

Sweep 2 (`plans/sweep6600.md`) saw guest drop 751 engine draws in the first 600-frame window of the first world load, with 34
scene views falling through: `CommunityShaders.dll+0x3ad31f` on another thread (24, 282 draws), the engine's ID 107604+0x16c
on another thread (1) and on the main thread (9, 45 draws).

## What the callers are

- `CommunityShaders.dll+0x3ad31f` (sweep2's DLL, its PDB): `MenuViews::Scenes::SceneBatch<View::MenuColour>::thunk`
  (`MenuScenesCapture.cpp`), the guest capture of `UI3DSceneManager::Render`'s colour batch. On another thread it is the
  loading screen's 3D model, drawn by the loading screen's serving thread. ID 107604 is `BSShadowLight::RenderShadowmap`: on
  the serving thread the same model's shadow light (`View::MenuShadow`), on the main thread the world's sun cascades.
- The capture refused a draw whose texture was still streaming in ("a texture it samples could not be imported ... a
  streamed texture without its full window yet"). A refusal ends the latched part and hands the rest of the batch to the
  engine, and in a graph frame the guest context drops every engine draw. The first loading screen is where the model's
  textures are not streamed in yet, so whole batches went: 282 draws. Later loads find them resident, so nothing drops.
- The native menu scenes already leave such a draw out of that render (`kStreaming`, `MenuScenesNative.cpp`), as the engine
  draw families leave a batch for a later one.

## Fix

- `MenuScenesCapture.cpp`: a slot that fails with `Pending` or `StreamedWindow` returns `kStreaming`. `TakeDraw` then consumes
  the draw (pending state applied, nothing latched) and the batch stays latched; every other reason still refuses. The first
  left-out draw of each view is logged: `[DCLF] menu scenes: a <view> draw is left out while a texture streams in (...)`.
- `Flush.cpp` (diagnostics): the 600-frame `[ORG] engine draws` report adds `dropped by caller: N from <site> <- <3 callers>`
  per window, most first, only when something dropped. That gave the breakdown below from one run.

## Evidence

Config `first-load-draws` (new): autoloaded save from the main menu, shots one and ten seconds after world-ready, exit after
the first 600-frame window.

| Run | Loading-screen fall-throughs | Window drops | Left |
| --- | --- | --- | --- |
| `gd-guest1` | 0 (`CommunityShaders.dll+0x3af0cf` another thread: 323 calls, none dropped) | 181 | all world, below |
| `gd-stats` (`dclf.stats=true`) | 0 | 308 | all world |
| `gd-guest3` | 0 | 249 | all world |
| `gd-nvk-stats` (native Vulkan) | n/a | 0, 0 scene renders | unchanged; the model's streaming draw left out as before |

Each guest run logs the three "left out while a texture streams in" lines (menu-shadow, menu-depth, menu-colour) on the
serving thread and no `menu scenes: the engine draws` refusal. Shots `start` and `later` match between guest and native by eye
(scene state differs: the guard's pose).

## What is left (not this fix)

The remaining drops are the world's, all after the load hold settles, and the same in every run:

- 85-123 + 29-49 from `DrawDynamicTriShape` through AE 70776 / 71150 into the sun cascades (Utility `0xc004`, `0xc09e`), and
  about 40 from `DrawTriShape` in the main batches (Effect `SkinnedDecal`): the player's head parts. `admission latency, the
  slowest`: `untracked 'MaleHeadNord' under 00000014 'Prisoner', skinned; frames on: not pending`, 15 steps, together with the
  hair, mouth and eyes. A second `face tint` line (guest-only `FaceTintUpdate`) lands just before them. The hold exempts the
  player's parts (`PassCapture::WithholdMain`), so nothing waits for them.
- 25-68 from the particle draw (DrawData copy) in the grouped alphas: untracked `pFireballCore05`, `smoke08`.

Native leaves the same objects undrawn while they are untracked; it just has no engine path to count. This is the "Objects
still late after a load" class, now its own defects entry. Next step: why the player's regenerated head reaches DCLF's event
scene 15 steps late.

## Choices made while the user was away

- Leaving the streaming draw out (as native and the engine draw families do) rather than binding its resident mips: one policy
  for both modes.
- Scope stopped at the loading-screen cause; the player's admission latency is a DCLF scene-writer question, recorded above.
