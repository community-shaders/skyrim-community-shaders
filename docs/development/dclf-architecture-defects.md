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
    (`SceneRenderer::EngineReleases` in `SceneRenderer/EngineAccess/EngineReleases.h`, about 25 files push to it). The main thread drains it in an idle
    callback (`MainTick::AddIdle` in `Snapshot/Publication.cpp`) after the update's frame jobs are joined.
-   The frame lane takes each frame's holders: snapshots, DCLF's frame tickets and installed frames, a few an update. The main
    thread drains it right before the engine lane, without a budget, so the engine lane's backlog never holds a frame's state
    (publications, captures, staged rows) longer than its GPU work needs it. An engine reference a snapshot lets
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
    snapshot and capture behind it. On long flights that was 250,000 to 1,000,000 waiting entries with live tickets in the
    hundreds,
    and again the held-still rise after `flight-mem-quick` (10,000-19,000 entries, tickets held 10-20 s, private bytes
    climbing about 500 MB a second), answered by a third lane. Each fix so far adds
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
(`tools/check-engine-reads.py --list` names them, and keeps new ones out;
ChainSteps, MenuSteps, WorldSteps, Steps, NativePost, `Utils/D3D.cpp`, `Utils/WorldCamera.cpp`, `FaceTint.cpp`, the Scaleform
renderer). `FrameConstants.cpp`'s read of the projected-UV textures at the start of `BSGraphics::State` is the first to check.
**Next:** wrap the unwrapped reads, list the fields of these objects the game thread writes and move them to the snapshot, and
add a debug switch with hardware write watchpoints on chosen fields for the game thread.

## Screen-sized textures outlive their use

**What.** Most screen-sized textures in native mode have memory for the whole session. Of 2,247 MiB counted at 3440x1440,
372 MiB are aliased transients and 712 MiB are history the next frame reads. Most of the rest, about 1,160 MiB, is kept
although each frame writes and reads it within the frame, or although nothing reads it while a setting is off. The list,
with each candidate's reason and what to find out, is [screen-textures.md](./screen-textures.md).

**Why it exists.** A graph aliases only its own transients. Engine targets and CS textures that several epochs share, or that
D3D11 reads through an export, have memory of their own until ORG's frame placement can place them over the whole frame,
and placement is off because a placement change corrupts the image ([dclf-open-defects.md](./dclf-open-defects.md)).
Features also declare textures History or Persistent by default (`MakeTexture2D`), and few say when a texture need not
exist.

**What it costs.** Video memory on every card, most felt on small ones: about 190-250 MiB that placement would alias, and
about 130 MiB that per-setting existence rules would still free, at 3440x1440 (0.42 times that at 1080p, 1.67 times at 4K).

**What would remove it.** Frame placement adopted whole at a frame revision, so shared transients alias safely; a lifetime
and an existence condition stated for every texture a feature declares, with transient the default; and each candidate in
screen-textures.md checked and changed on its own.

## A rebuilt graph places its transients in the first frame that uses it

**What.** A graph is built off the render thread and attached in well under a millisecond, but the build leaves one step out: where its
transient resources go in shared memory. The graph's first preparation does that (`RenderGraph::Impl::PlaceDeferredPersistentAliases`
in OpenRenderGraph). With async epochs it runs on the graph host's thread, in the frame that needs the epoch, so the render thread waits for it.

**Why it exists.** Placing gives transients new memory and binds their views again. Those resource objects are shared with the graph
the epoch still runs, and with other builds in flight, whose bindings would move under them. The layout of the whole frame's
transients and the pools they live in are shared too. `GraphHost::PlaceEpochGraphs` can place on the building thread, and refuses when
that would move something a running graph binds. But it does nothing while async epochs are on, and nothing calls it.

**What it costs.** One late frame at each rebuild that changes a graph with transients: a setting that adds or removes passes, a
resize, a world change. For the post and UI epoch, about 1000 passes, that is an estimated 6 to 8 ms: 3 to 5 for the plan and about 3 for the
rebuilt schedule. It grows with the graph. It also breaks the rule that frames never wait for asynchronous work
([engine-rules.md](./engine-rules.md)), and is a reason to avoid rebuilds in play that are otherwise fine.

The plan also holds the alias arena's lock while it allocates pools and gives resources their memory. The render thread takes the same
lock at each poll of the build manager (`StaleAliasPlacementEpochs`), so it can wait for a plan even in a frame that doesn't use the new graph.

**What would remove it.** Placing on the building thread with async epochs too, before the graph is staged. New memory is allocated
before any shared lock is taken, and a resource gets its place only while no other graph uses it. A plan that would move something in use
is refused before it changes anything, and the first preparation places as it does now. A staged graph that is dropped or superseded
gives its placements back in order with the host thread's other work. What has to be settled is who owns a transient's memory between the
build and the attach, and what a graph does that starts to use a resource while a build is switching its memory: the host thread
may not wait there for more than one resource's descriptor writes. On Vulkan, a render target or depth view makes a driver object
there, which is more than that. The arena's and the frame placement's locks must not be held over an allocation. Refusals look rare
for a settings switch (about 1 build in 18, estimated from logs) and more common while resizing (1 in 5 to 1 in 10).
