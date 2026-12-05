# The player's head late after the first load (lead playerhead, 2026-12-05)

Base `b0cb53af4` (org_integration, decision 446), branch `fix/player-head-late`, worktree wt-c, Opt build, stage `playerhead`.
RX 6600, hang markers on, every run exclusive and in the background. Config `first-load-draws` with `dclf.stats=true`.

## The question

`plans/guestdraws.md` left this open: after the first world load the player's head parts (`MaleHeadNord`, hair, mouth, eyes)
stay "untracked, not pending" for about 15 steps after the hold settles, right after a second face tint, and guest drops
180-310 of their engine draws.

## What happens

Found with temporary logging (the patch is outside git; it logged the player's subtree edits with stacks, a per-pass watch
of the new head's geometries in the coordinator and in the installed claims, the claims each frame installed, and the
snapshot builder's waits).

1. **The head is made again.** About 20 game steps after the world's first frame, `Actor::DoReset3D` (AE 40255) runs
   `AIProcess::Update3DModel` (AE 39395). It detaches the player's `BSFaceGenNiNodeSkinned` and attaches a new one with new
   geometries. The call comes from Scaleform through SKSE's hooks (AE 104651 <- 104853 <- 104858 <- 104767 <- 53926, the
   UI's message pass in `Main::Update`), so it is a mod's Scaleform callback. The step count does not depend on the hold.
   When the hold lasts longer (cold pipeline caches), the reset falls inside it.
2. **The second face tint is the new head's.** `FaceGen::UpdatePending` runs for it in the same step. Native bakes it too
   (`face tint bake 2`). It is not guest-only and it is not the cause.
3. **DCLF takes the new head at once.** The attach is in the world and captured. In the same scene pass the five
   geometries are tracked with slots and are in the coordinator's claims (phases 0x13), which it publishes that pass.
4. **The frame adopts it late.** The render side installed claims committed at scene frame 20 at step 25, then frame 34 at
   step 41, a publication committed at 46 at step 53 (guest, `ph-diag6`; the head joined the claims at 21). Each publication waited for a snapshot whose revision's recordings
   were done: 60-250 ms of "lease behind" per snapshot in the first ~40 steps after the release, then 20-35 ms. The
   report for that window: 9 version sets in 32 sealed revisions, the colour, forward and water epochs recorded 16 times.
   The version sets come from what switches in after the release: Skylighting's probe volumes reset and prepare new
   versions, SSGI's targets, the Post Processing chain (built only once a tonemap is observed), the ImageSpace composites,
   and DCLF's buffers growing back (`Z-prepass buckets`, `water-rows`, `visibility-events`, `fade-events`). Each new
   frame-versions set makes every epoch record again on ORG's host thread before the builder can post.
5. **Meanwhile** the frames keep the older publication. It still holds the old head, which DCLF draws (the shots show no
   gap). In guest the engine registers the new head's passes, which no installed claim covers, so they go to the engine
   and the guest context drops them. Native draws nothing for them and counts nothing.

When the reset falls inside the hold (`ph-diag4`, a cold pipeline step kept the hold 66 s), nothing of the head drops
after it: the admission report has one object at 3 steps.

## Why there is no fix in this branch

- The scene side is not late. The event scene, the coordinator and the claims all have the new head in its attach step.
- A hold that waits for the player's 3D is the wrong design. The reset's timing belongs to the mod; any wait for it would be
  a tolerance window. Exempting the player's parts from the hold stays right.
- The lag is ORG's: after a release, several frame-versions sets arrive in a row and each forces all DCLF epochs to record
  again before a publication can be adopted. Any object that appears in that window (a reset, an equip, a spawned effect)
  waits the same 5-15 frames. In steady play the same path costs 1-3 frames (`commit to adoption p50 1, p95 3`).

The two causal fixes are design calls for the user:

- Let the features that switch in at the first shown frame (Skylighting's reset, the Post Processing chain's build,
  DCLF's buffer growth back from the load's shrink) switch in under the hold, so the release starts on stable versions.
- Make DCLF's recordings depend only on the versions each epoch reads, so an unrelated client's new version does not
  make every epoch record again.

## The particles

`pFireballCore05`, `smoke08`, `PCloud01`, `CandleFlame01` (no reference, effect shader) go to the engine 3-16 passes in the
10 s window, with no set or waiting phases. Not traced here. They fit the same class (new objects drawn by the engine
before a frame adopts them), but that is not shown.

## Lab notes

- A new stage's shader cache is copied from whichever stage a run put back last. Here that one lacked the guest device's
  pipeline binaries and had another source's SPIR-V, so the startup pipeline step built for 77 s and kept the hold (by
  design: loads wait on compiles). Two runs timed out under the hold before that was clear. Seed a new stage's whole
  `ShaderCaches\<stage>` from a stage built from the same sources, after its last run has put its copy back.
- Native's device has its own binaries file; the first native run here (`ph-nvk1`) was cold and timed out under the hold.

## Runs kept

- `ph-diag6` (guest): the claims-installed timeline above, the reset at step 21 after the hold settled at step 18.
- `ph-diag7` (guest): the snapshot builder's recording waits and the window's revision report.
- `ph-nvk1` (native Vulkan, cold pipelines): the reset at step 21 and bake 2 in native.

## Choices made while the user was away

- No behaviour change: the head's scene path is already immediate, and the remaining cause needs one of the two design calls
  above.
- The defects entry is renamed to the general class (new objects late after a release), with the head as its example.
