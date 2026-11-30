# vl-toggle: settings toggled mid-session never end the game (sync 18)

Lead vl-toggle, branch `fix/vl-toggle` on local `org_integration` f2b84aae3 (fog-vl and gi-va merged). Brief:
`sync18/BRIEF-ports.md`. Goal: in guest mode, turning `VolumetricLighting.ExteriorEnabled` on mid-session (off since load, the
default packs' setting) stopped the game with "a clear of depth10.0 ... no stage of the world recipe clears it"
(Skeleton.cpp:1430). Added by the director: Color Grading off then on mid-session was fatal too (pp-fx's open item).

## Commits

| Commit | Component | What |
| --- | --- | --- |
| `c486762d3` fix(dclf) | DCLF | `DrawcallLimitFix::DropArmedOcclusionClear`: after RenderMask into depth target 10, a depth clear still armed in the renderer state (no engine draw flushed it) is disarmed, or run on the lent view when the engine drew the map. `RenderPrecipitationMask` calls it on DCLF's variant. Graph mode only. |
| `77131cb68` fix(skylighting) | ORG ports | `RenderSkyOcclusionMap` disarms it before it restores the slot, so the clear never outlives Skylighting's lent view. |
| `e0a76199a` fix(post) | ORG ports | Color Grading's graph effect imports its curve ramp once and keeps it (and a reference to its D3D11 texture) for the session. |

## How the skeleton learns about engine targets and their clears

- At each frame start `ObserveTargets` reads the engine's depth and colour tables (`KnownTargets`: a fixed list of targets,
  every view slot) into one observed fact list per group (shadow, cube, frame). A change of the objects is an event on the
  group's variable. The next revision's clients key on it; `BuildOf` makes (or reuses) a build: one `ClearSpec` per clearable
  view, split into hosts (DCLF epochs or stage anchors) and UI places.
- A clear at a patched site (ApplyState, SetDirtyStates, ClearDepthStencil, ClearColor) or at the native context goes to
  `Take`, which looks the view up in the adopted build (`DrawFor`):
  - not in the build (a target the engine made after the adopted facts): the clear stays on D3D11 (logged once), or the
    native context records it. So a newly made target is already tolerated; it registers with the next revision.
  - in the build but another texture in the slot (remade): the clear lags one frame (logged once).
  - in the build and current: it runs at its host or stage place. A world-frame clear whose host has no stage place
    (`Host::Own`), or whose place is closed, is a tap error: fatal in development builds.

## What the VL toggle really hit

`depth10` is `kPRECIPITATION_OCCLUSION_MAP`, not the VL shadow map (index 3). The target was neither new nor remade. A
temporary stack log at the fatal (guest, run 045317) gave:
Renderer::ApplyState (AE 77247) <- AE 107235 <- VolumetricLighting::Render (AE 107023) <- ORG VL detour <- Main::RenderPlayerView+0x335.
It fires once per session, on the first VL render (the noise volume step, whose dispatch ORG withholds); later off/on toggles
pass (run 050600 with `org.mismatch_fatal=false`: one occurrence in three toggles).

Cause: Precipitation::RenderMask sets depth target 10 with a clear mode, and the engine runs that clear at its next state
flush, normally the mask's first draw. On the graph the map is DCLF's (Skylighting's sky map at the shadow-map point, the
precipitation mask), so there is no engine draw and the clear stays armed. Skylighting also lends its own view to slot 10 for
RenderMask and restores the real view afterwards, so the armed clear now names the precipitation map. Nothing flushes state
before the next depth target is set, except the first VL render's noise step. It flushes the stale clear onto the real
precipitation map, between the shadow maps and the depth pass, where the skeleton has no place for depth target 10.

## Decisions

1. The fatal stays. The skeleton already tolerates the newly made target case (no spec: stays on D3D11 / the native context
   records it) and the remade case (lags a frame). A clear of a known, current target at a point no stage expects is a real
   recipe error, and here it was one: a stale clear that would have wiped the precipitation map. So no skeleton change.
2. Fix at the source: disarm the stale clear right after RenderMask (graph mode only). When the engine drew the map (no DCLF),
   the clear runs on the lent view at once, as its first draw would have; otherwise it is dropped, since DCLF's variant or
   Skylighting (`TakeOcclusionCleared` / its D3D11 clear of the twin) clears the map. In every frame before this fix the
   armed clear was already overwritten unflushed (a flush would have been fatal), so normal frames do not change.
   The mode is set to `SRTM_NO_CLEAR`; the depth target index is left alone.
3. Color Grading: the same class (a resource made mid-frame, outside the adoption point). Turning the sub-feature off swaps in
   a fresh instance (`SyncPipelineResources` frees its textures); on again, `SetupResources` makes a new ramp and the effect
   re-imported it under the same id at the tonemap, which `RefusedOutsideAdoption` reports. The ramp is constant data, so the
   effect keeps the first ramp for the session instead of re-importing. ORGLUT's per-texture ids are the other pattern; keeping
   one ramp avoids a new slot per toggle.
4. Native modes need nothing: native makes no engine VL render or RenderMask call. VL off/on/off/on passed there.

## Runs

Stage `vl-toggle` (Opt, base AIO `CS AB nfg`, DXVK and Streamline DLLs copied, every `features/*/SKSE` folder copied in).
`CS_TEST_BACKGROUND=1`, run from the main checkout (a worktree has no lab helper). The toggle runs are `<mode>+quick` with
the pinned Honningbrew scene (fog-vl's) and, per key, on, off, on with a shot 100 frames after each (scratchpad
`vl-toggle/steps.py`, `toggles.sh`). The fix runs' DLL still had the temporary stack log, which only logs at that fatal.

| Run (C:\Modding\CS-AB\runs) | Build | Outcome | Notes |
| --- | --- | --- | --- |
| 045317 guest+quick vl-diag | base + stack log | fatal depth10 (as fog-vl) | the stack above |
| 050600 guest+quick vl-nofatal | same, fatal off | one tap error, in the first VL frame only | later toggles clean |
| 0517xx/0521xx tg1, all four modes | fix | VL, Color Grading, LLF local shadows, Terrain Shadows toggles: all passed (the run then stopped at a wrong-type fog step) | VL haze on/off matches d3d11 in guest; grading off then on matches base |
| 0523xx-0531xx tg2, all four modes (guest and native-d3d12 twice) | fix | passed | fog volumetrics, DoF, Dynamic Cubemaps SSR, Screen-Space Shadows, Upscaling quality, SSGI toggles |
| 0534xx-0536xx quick final, four modes | fix | passed in all four | guest's shot was motion-blurred (a hit as the shot was taken); a second guest run (final2) is clean and matches native, its harness check fails only on the stale reference's lightness |

Shots: graph modes show the known black far-field band (Physical Sky's clouds, psky18's fix not in this base); otherwise each
toggle's shot matches d3d11's.

Builds: Opt (unity) clean; `-DSC_UNITY_BUILD=OFF` (build/NoUnity) clean, no warnings.

## Open items

- With VL on from load (`saved_settings`), the run showed VL never ran: the packs' saved value seems to win, so the "first VL
  render in a loading frame" case was not exercised. The fix covers it (the armed clear is gone before any flush).
- DCLF's precipitation mask in its shadow epoch relies on something other than RenderMask's clear (the armed clear was never
  flushed before either). Not checked further.
- Water reflection engine targets are INI-driven and cannot be toggled live, so they were not tested.

## Proposed decision-log line

Sync 18 vl-toggle: the "depth10 clear with no world place" fatal on turning VL on was a stale clear, not a new target.
Precipitation::RenderMask arms a depth clear of slot 10 that only an engine draw flushes; with DCLF drawing the occlusion maps
it stayed armed (past Skylighting's lent view) until the first VL render's noise step flushed it onto the precipitation map.
DCLF now disarms it after RenderMask in graph mode. The skeleton keeps its fatal: new targets already stay on D3D11 until the
next revision registers them and remade ones lag a frame. Color Grading keeps its first curve ramp for the session, so turning
grading back on no longer re-imports outside the adoption point.
