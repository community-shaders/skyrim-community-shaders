# failloud: fail loudly, bounded waits, one mode header

Lead failloud, 2026-12-04, base 1f073fc73 (decision 419), branch `chore/fail-loud`. Source: the cleanrg survey
(`_notes/survey-cleanrg.md`, not in git), its batch 4 (fail loud), batch 5 (timeouts and workarounds) and 6.1 (one mode
header). cleanup-rg's notes call these batches 5 and 6.

## Fail loudly (survey batch 4)

Graph mode now stops the game with a named `RenderGraph::Fatal` where it logged and went on:

- Guest device install (`GuestDevice.cpp`): no renderer after InitD3D, or RendererData's device/context not matching the
  globals (another mod replaced one), is fatal. The "already a handle" check is gone: the install runs once.
- GraphResources: one `Refuse` path for every texture, buffer and structured buffer refusal (bad description, export or
  wrap failure, refused view, an exception from ORG), and `GraphRuns` for a resource asked for while the graph does not
  run. Fatal in graph mode; with the graph off (CS_ORG=0) logged and empty as before. `RequireMade` is folded in. Uploads
  likewise. Slot joining no longer throws to choose "a new slot": `AdoptSlot(join)` makes a new slot or joins `join`, and a
  join of another slice count or shape class is fatal at once (it was fatal one step later, after a warning).
- ShaderBindings: no descriptor service, a backend refusal or an exception making a sampler or SRV is fatal. The unknown
  preset check is gone (an enum index).
- SharedConstants: `Ensure` is `Make`, fatal when the buffers cannot be made or the graph or FeatureData is not ready; the
  re-checks of `buffers` and of the upload point (a static_assert covers it) are gone.
- PublishedResources: use off the render owner in graph mode is fatal.
- Revision: a fragment's builds, a revision's reshapes, pins and staged builds without the host or build manager are fatal
  (`RequireHost`, `RequireBuilds`), not "ready"/"success". `PublishBuffer` without a slot is fatal like `PublishTexture`.
  The plain-D3D11 paths (no host there by design) keep their returns.
- RenderGraphRuntime's in-stream catch-and-log-once: an unadoptable DXVK command buffer, a segment out of order, a segment's
  exception, an epoch whose tickets failed, a signal off the host's timelines, an external epoch left open, EmitCommands
  with a foreign point, and EmitExternalCommands in native mode go through `FaultIsFatal`.
- D3D11 clamps: native's Tripwire refuses an engine depth-stencil, rasterizer or sampler description with a used enum that
  is not D3D11's (E_INVALIDARG, no object, logged once per cause), as D3D11 does; the normalizers only fill ignored fields.
  `CompareFromD3D11`, the stencil op, fill and cull conversions and ShaderBindings' address mode are fatal on such a value
  instead of clamping. Native wraps fail (and their caller goes fatal) when BasicRHI does not know the format.

Not done here (not in this task's list): FrameResources null skip (4.7), BoundaryCheck `catch (...)` (4.8), Recipe (4.10),
ContextUpdateSubresource drops and query emulation (4.13/4.14), SetId (4.15), noise volume size (4.16), Bink (4.17), the
release query fallback, `WrapRequestOf`'s `max(...,1)` on CS's own wrap descriptions (always at least 1 by construction).

## Bounded waits and workarounds (survey batch 5)

- Submit wait 10 s (5.1): what it guarded is a graphics-queue submission from a thread that does not own DXVK's stream,
  which would jump ahead of the stream. None appeared in 344 recent run logs. It is fatal now; the 10 s poll is gone.
  `WaitForStreamSubmissions` stays only at shutdown (5.15).
- Frame pace 250 ms (5.2): it waits for a timeline value whose signal the present flushed to the queue. The wait is
  unbounded; a failed wait (device loss) is fatal, and a GPU that never gets there stops the presents, which the hang
  watchdog reports.
- Physics 200 ms cut and 1-5 ms polls (5.9-5.11): every clear of a world-word bit already wakes the word, so the waits are
  INFINITE. The one timed rule, "idle 0.5 ms after a tick", waits exactly until that moment, not a poll. The cut guarded "a
  main thread that runs no player phase": loads, saves, pauses and moves are Lane special passes that join first, and a
  join wakes the step, so nothing reaches it (0 cuts in 386 logged segments). The plugin lease waits on the step thread
  word (`Physics::WaitStepEnd`, woken at the step's end) instead of a yield spin. The stats line drops "cut short".
- CopyGroup 100 ms fallback (5.12): structure jobs wait for the lane's sync point; the timer stood for "no step comes".
  Open now runs them as members exactly then: a frame outside an update (a loading screen's), a paused game, frozen time or
  a load (the same engine state as Lane's SpecialPass). The CopyGroup is due to be replaced by writer-published snapshots.
- Defrag Pin (5.5): kept. Defrag runs only with `org.defrag` (off by default, native). A defrag move records CopyDest in
  ORG's ledger for the new backing, while the native record's import (work outside the ledgers) assumes Common. The likely
  fix is in NativeDevice: after `FollowMovedImage`, bring the image back to Common through the external client before any
  outside-ledger use, or route that use through the ledger. It needs a D3D12 validation run with defrag on; not done.

## One mode header (6.1)

`RenderGraph/Mode.h`: `Kind {SystemD3D11, Dxvk, Guest, NativeVulkan, NativeD3D12}`, resolved once right after
`GraphicsAPI::ApplyAtBoot` (fatal if read earlier). `Native::Requested`, `Engine::GraphMode`, `Backend::Requested`,
`DxvkLoader::NativeModeRequested` and the runtime's CS_ORG checks read it; `GuestRequested`, `GuestMode`,
`Backend::RequestError` and the runtime's env helpers are gone. An invalid `CS_ORG_NATIVE_BACKEND`, d3d12 without native or
without a D3D12 build is fatal at boot (was: Vulkan with an error, or a disabled graph). VR runs as Dxvk (no graph).
`Native::Active()` (native's device exists) is a separate runtime question and stays. GraphicsAPI's own switch read is the
boot resolver that writes the switches, so it stays. The ~240 call sites keep their names.

## Evidence

Build clean (Opt, unity). Stage `failloud` (20b6044f2). All passed, no fatal, no refused engine state in any log; shots looked at:
guest+quick (1204-161423), native-vulkan+quick (161537), native-d3d12+quick (161756), each the fight scene as before;
native-interior (162025) and guest-interior (162238): coc into Dragonsreach and back, Volumetric Lighting's interior size
changed, loads and VL setting changes render normally; native-vulkan+pp-settings: menu settings save/restore, passed.
The Physics start gate opened by joins and the idle timer with waits of 0.2-0.6 ms mean, 2.8 ms max. Structure jobs ran as
members only around loads (8-64 per window, 0 in the world windows). The mode's boot log line is written before SKSE::Init
replaces the log, so it does not appear in CommunityShaders.log.

## Left

- Defrag Pin cause (above). Survey batch 4 items not in this task. 5.3 GuardStreamWaits, 5.4, 5.6-5.8, 5.13-5.15.
