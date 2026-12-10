# vram-budget-cells: VRAM Budget unloaded the cells a flight was about to enter

Lead `vrambudget`, 2026-12-10, branch `fix/vram-budget-cells` (feat/render-camera 5a477fe14e), worktree
`org-port-worktrees/wt-a`. Background: `plans/cellload-crash.md` (decision 501), engine details:
`docs/development/skyrim-cell-buffer.md`.

## What VRAM Budget does

`src/Features/VRAMBudget.cpp`. Four times a second on the main thread, after Main::Update's frame-job wait, it reads the
process's VRAM use and the driver's budget (`IDXGIAdapter3::QueryVideoMemoryInfo`, local segment; a texture streaming
budget above it counts as room). Over `ThresholdPercent` of the budget (80% by default), it asks for
`ceil(0.8 * excess / MiB a cell)` cells, at most 16, and unloads that many of the oldest buffered cells with IO paused
(`TES::RemoveExteriorFromBuffer` / `RemoveInteriorFromBuffer`), then runs `pcb`'s purge (`FreeAll`). It waits 0.5 s,
purges again, waits 0.5 s and measures the drop, which it uses to learn the MiB a cell frees (clamped 4 to 1024).
Inside, the order is: buffered exteriors, then the whole of `pcb` (the exterior grid stays attached in an interior), then
the distant land, then other interiors.

The use it measures is the whole process's: render targets, ORG's heaps, DXVK's slack, texture streaming and DLSS as
well as the cells' meshes and textures.

## Cause

Two faults, both seen in the before runs:

1. **It unloaded cells the grid was about to take.** The victim scan took every buffered exterior cell in state 4
   (loaded, detached) outside the grid, oldest slot first. On a flight those include the cells the exterior cell loader has
   just preloaded for the grid's next step, the column at the grid's leading edge (`+2,0` from the player's cell, 5-45
   degrees off the heading in the log): the grid recentres a moment after the player's position crosses into the next cell,
   so for that moment they are outside the grid. Unloaded there, they were loaded again by the grid itself on the main
   thread 0.4-0.9 s later (`TES::LoadGridCell`, land attach included), in frames of 100-160 ms.
2. **It never stopped when the unloads did not pay.** At 1080p a buffered cell frees 0-10 MiB; the excess was 140-500
   MiB of VRAM that is not the cells'. A step that freed nothing taught it a smaller MiB a cell (down to the 4 MiB clamp),
   so it asked for more cells per step (up to 16) and stepped again every 1.25 s (the release and settle waits), for the
   whole flight. The 4K flight in `plans/cellload-crash.md` (7834 -> 7659 MiB over 17 steps) is the same loop.

## Fix

- **Keep what the grid is about to need** (`VRAMBudget::GridNeeds`). Outside, the scan skips exterior cells within the
  grid's radius plus one ring of the player's cell (Chebyshev distance <= 3 for `uGridsToLoad` 5), the ring the loader
  preloads and the grid's next step, and the cells in the swath ahead along the player's heading: ahead of the player,
  at most 3 cells to its side, up to 3 cells plus 10 s of travel ahead. The heading is the player's horizontal velocity,
  smoothed over the ticks; a jump of over four cells (teleport, load) resets it. Inside, nothing changes.
- **Hold off when a step does not pay.** A step pays when it takes away at least a quarter of the excess it aimed at
  (use minus target). One that does not holds off the next step for 2 s, doubled by each further one up to 128 s. A step
  that pays, or use falling to the target (threshold minus 2%), clears the hold. This is a backoff, not a cap on unloads:
  when cells are what is using the VRAM, steps pay and it keeps stepping at its normal rate.
- Diagnostics kept in the feature: each unloaded cell is logged with its offset and angle from the player's heading,
  and each exterior cell it unloaded is watched for a minute; one loaded again is logged and counted (menu: "Unloaded cells
  loaded again within a minute: N (M by the grid)"). It is "by the grid" when first seen already in the grid, which this
  check (every frame, after the grid update) sees only for a cell the grid loaded on the main thread that frame.
- Test switch `CS_VRAM_BUDGET_MIB` (`cs.vram_budget_mib`, kind test): replaces the driver's budget, so a 1080p run
  reaches the threshold (1080p uses ~5 GB of the RTX 5080's 15.2 GB budget, under even the 50% minimum threshold).
  Config `tools/cs-test/configs/vram-budget-flight.toml`: cellfly's seed-1 path, 3 legs at 2500 units/s, budget 6000 MiB
  (threshold 4800 MiB, which the flight's 4.8-5.2 GB exceeds by 100-400 MiB, as at 4K), memory probe on.
- `VRAMBudget.ini` 0-3-0 -> 0-3-1 (behaviour fix; settings unchanged).

## Decisions (user away)

- Keep a ring all round, not only ahead: the before log shows the loader's preloads of the ring at `+-3` being taken and
  preloaded again after a turn. The 36-slot exterior buffer holds the 25 grid cells plus 11; what is left to unload while
  moving is the cells behind, four or more cells away, which is what "oldest" was meant to mean.
- Backoff on the measured response, not on the reload count. The reload watch is the symptom, the drop is what the
  feature exists for; a step that frees little is wasted whether or not its cells come back.
- A quarter of the aimed excess as "paid": a step that removes less leaves the feature over the threshold for several
  more steps anyway, at a reload cost each time.
- Runs were made from the worktree's `tools/cs-test` (with `CS_TEST_LAB_HELPER` pointing at the main checkout's helper),
  because the main checkout's `switches.json` does not have the new switch until this merges. The cs-test code is the
  same commit as the main checkout's; the run root and shader store are the same.

## Evidence

Stage `vrambudget-before` (a20f5cda96: diagnostics only) against stage `vrambudget` (991469cf96: the fix), same config,
same seed, 1080p, `CS_TEST_BACKGROUND=1`. "Reloaded" is an unloaded cell loaded again within 60 s; "grid loads" are the
ones the grid loaded on the main thread, and "stall frames" the frames they fell in.

| Run | Steps | Cells unloaded | Reloaded (by grid / preloaded) | Stall frames (median, max) | Holds | VRAM MiB (mean of last 2/3, end) |
|---|---|---|---|---|---|---|
| `1210-173450-...-vb-before-nvk` | 62 | 441 | 174 (161 / 13) | 34 (114, 159 ms) | - | 4894, 5016 |
| `1210-175204-...-vb-after-nvk` | 6 | 19 | 3 (0 / 3) | 0 | 6 | 5012, 5210 |
| `1210-173842-...-vb-before-guest` | 55 | 321 | 109 (104 / 5) | 25 (56, 68 ms) | - | 4851, 4946 |
| `1210-175331-...-vb-after-guest` | 5 | 17 | 4 (0 / 4) | 0 | 5 | 4732, 4768 |

VRAM use is the same within noise before and after: the 441 unloads never brought it under the threshold (the before
runs ended "over the threshold with no cached cells left to unload"). After the fix the steps take only cells four or
more cells behind; the holds run 2, 4, 8, 16, 32, 64 s.

VRAM held by something other than cells: `1210-175837-...-vb-press-nvk` (after only, `--set cs.vram_budget_mib=4500`,
threshold 3600 MiB, use 4.9 GB, over by 0.5-1.4 GB the whole flight): 7 steps, 32 cells, 0 reloaded, holds of 2 to 128 s,
each step freeing between -160 and +31 MiB. The before build would step every 1.25 s here, as in the 6000 MiB runs.

Quick checks on stage `vrambudget`: `guest+quick` (`vb-quick-guest`) passed. `native-vulkan+quick` (`vb-quick-nvk2`) passed. A first try of each
(`vb-quick-nvk`, and a second `vb-quick-guest`) failed the reference on brightness (19-20 tiles bright by about 73, 9
dark, the same tiles in both modes) with the scene complete by eye; VRAM Budget takes no step in those runs (use ~3 GB of
15.2 GB), so it is not this change. Those two runs are deleted. No NoUnity check (director: skipped this round); the
changed files are outside the unity batches, so the Opt build compiles them alone.

## What is left

- Not measured at 4K: the lab draws at 1080p, and the test budget stands in for the 4K excess.
- Interiors: unchanged logic (the hold now also applies after a `pcb` or distant-land step, which pays at once when
  the exterior grid is what holds the VRAM). No interior run was made.
- The feature still cannot tell what share of the use is cells; when it is not, it now costs one small step per hold.
