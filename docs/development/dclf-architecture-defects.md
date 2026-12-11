# Drawcall Limit Fix: architectural defects

This file lists design-level debts in Drawcall Limit Fix and the render thread split: mechanisms that work but exist only
because something underneath is not safe or not checked, and that should go once that is fixed. Each entry says what the
mechanism is, why it exists, what it costs, and what would remove it. Concrete bugs go in
[dclf-open-defects.md](./dclf-open-defects.md); how DCLF works is in [dclf-architecture.md](./dclf-architecture.md).

## Engine objects are let go on the main thread, through a budgeted retire queue

**What.** Anything the render side keeps that may hold an engine reference is let go through the snapshot retire queue
(`src/Snapshot/Retire.h`, `Retire.cpp`), never by the thread that finishes with it. Each entry waits for the GPU to finish the
render frame it names, then is released on a lane's drain:

-   The engine lane takes scene publications, writer holds, materials and single engine references
    (`DCLF::EngineReleases` in `Core/Engine/EngineReleases.h`, about 25 files push to it). The main thread drains it in an idle
    callback (`MainTick::AddIdle` in `Snapshot/Publication.cpp`) after the update's frame jobs are joined.
-   The frame lane takes each frame's holders: snapshots, DCLF's frame tickets and installed frames, a few an update. The main
    thread drains it right before the engine lane, without a budget, so the engine lane's backlog never holds a frame's state
    (publications, captures, staged rows) longer than its GPU work needs it (decision 517). An engine reference a snapshot lets
    go still goes through `ReleaseEngine`, so a node's children return to the engine lane.
-   The render lane takes CS objects and D3D11 handles, which are safe to release anywhere. The render side drains it at its
    frame start.

The engine lane's drain is held to a time budget, with rules to keep it from falling behind:

-   2 ms a game update (`kEngineBudgetUs`); a load screen's updates drain without a budget.
-   Each drain lets go of at least 1/64 of what waits (`kLeastShare`), and an entry done for 240 drains goes whatever the time
    (`kMostCarries`).
-   Single references and small owners share entries, 64 to one (`Retire::Gather`), because the drain costs time per entry.
-   The last reference to a node with children hands its children back to the lane (`ReleaseEngine`), so a detached cell's
    subtree is freed a level per drain rather than all at once (tens of ms).
-   A writer hold that is not the last reference is dropped at once by a raw interlocked decrement
    (`EngineReleases::Release`), to keep animated cell roots from flooding the lane.
-   `Snapshot::EngineRef` may only be made, copied and destroyed on the main thread; anywhere else is fatal.

**Why it exists.** Dropping the last reference to an engine object runs `DeleteThis` on the dropping thread. The engine's
destructors touch the scene graph, Havok, the renderer and the texture database without locks, so they must run on the main
thread with no engine job beside them (rule 14 in `Retire.cpp`). The budget exists because a flight releases tens of thousands
of objects a second, and freeing them unbudgeted stalls the main thread.

**What it costs.**

-   Everything in the engine lane is released in push order, so a backlog of cell objects holds back every frame ticket,
    snapshot and capture behind it. That was decision 496 (250,000 to 1,000,000 waiting entries, live tickets in the hundreds)
    and again the held-still rise after `flight-mem-quick` (10,000-19,000 entries, tickets held 10-20 s, private bytes
    climbing about 500 MB a second; `plans/graph-memory.md`), answered by a third lane (decision 517). Each fix so far adds
    rules or lanes to the same queue.
-   The drain only runs when the main tick gives idle time; a tick skips idle callbacks while the simulation lane's tail
    overlaps it (see "Game-thread posts run at about 10 Hz" in [dclf-open-defects.md](./dclf-open-defects.md)).
-   Memory follows the main thread's spare time rather than the GPU's progress, and each rule (budget, share, carries,
    gathering, subtree splitting, raw decrements) is tuning that has to stay right as the volume changes.

**What would remove it.** Making the release of what the render side holds worker-safe, so it can be let go where and when
the GPU is done with it:

-   The render side should not hold engine references at all where a key will do: name objects by a generation-checked handle
    from DCLF's own scene tables, and let only the game thread hold engine references, released on its own events (detach,
    unload).
-   Where a reference must be held (textures, geometry the GPU reads), hold the GPU resource rather than the engine object, or
    give those objects a release path that is safe on a worker (for example, the engine's own deferred deletion, if one can be
    found and proven, or a hook that queues `DeleteThis` to the main thread only for the types whose destructors need it).
-   Move CS-owned holders (tickets, snapshots, captures, palette runs, publications) entirely off the engine lane: once their
    engine references are keys, they can be freed on the render side when their frame's GPU work completes.

Then the engine and frame lanes, the budget and its rules can go, leaving the render lane. Start by listing which types actually reach
`ReleaseEngine` with a last reference, by volume (the stall probe already times them by type).

## Engine state the render half reads is called render-owned by type, not checked

The read detector exempts Renderer, GraphicsState, ShadowState, Shaders, the accumulator and bound state (`EngineReads.cpp`
`RenderOwned`) without checking that the game thread never writes them, and about 20 sites read
`globals::game::graphicsState`, `shadowState` or `renderer` without `CS_ENGINE_READ`, so the detector does not count them
(ChainSteps, MenuSteps, WorldSteps, Steps, NativePost, `Utils/D3D.cpp`, `Utils/WorldCamera.cpp`, `FaceTint.cpp`, the Scaleform
renderer). `FrameConstants.cpp`'s read of the projected-UV textures at the start of `BSGraphics::State` is the first to check.
**Next:** wrap the unwrapped reads, list the fields of these objects the game thread writes and move them to the snapshot, and
add a debug switch with hardware write watchpoints on chosen fields for the game thread.

## CellFreeDeferFix keeps its pending cells behind a mutex (minor)

`CellFreeDeferFix` (`src/EngineFixes/CellFreeDeferFix.cpp`, decision 537) keeps the blocks of purged cells that a loader
task may still read in a vector guarded by `g_pendingLock`. The purge runs on any thread (in lockstep, on the simulation
lane's workers), so every drop takes the lock to drain freeable entries and to add its own. The loader never takes it; it
shares only the atomic epoch slots, so the fix's correctness does not depend on the lock. It is uncontended in practice
(about 100 drops a run, at most 17 pending). **Next:** replace it with a lock-free list: drops push onto an atomic stack,
and the drain takes the whole stack with an exchange, frees what no running task's epoch covers and pushes the rest back.
