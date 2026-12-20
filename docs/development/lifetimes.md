# Object lifetimes: the holder table

Everything CS keeps alive past one function call, an engine reference, a GPU resource, a queue of either, is a
*holder*. Every holder is a row in one table, `Snapshot::Holders` (`src/Snapshot/Holders.h`), which says what its
holds are bound to, which thread owns it, how to count it and how its holds end. The table is what lets one set of
rules apply to every holder, and what the checks below read.

## What a hold is bound to

| Bound | Lives | Let go by |
|---|---|---|
| `Frame` | until a render frame's GPU work is done | the release lanes |
| `Load` | from a load's start to its settle | the row's end, at `End(Load)` |
| `World` | from the first world frame to the world's end | the row's end, at `End(World)` |
| `Record` | as long as the scene mirror records the object | the mirror's let-go of that record |
| `Process` | caches, pools, persistent targets | never ended, so the row states its limit |

The world ends when the main menu opens and at a game reset. A door, a `coc` or a fast travel is a load inside a
world. A save load from inside the world ends the world. In-game menus and the frozen world end nothing. The main
menu's own 3D, and whatever the engine keeps attached across a world's end (the worldspace's LOD), is `Record`
bound: its pins follow the engine's detach, not the world.

## Sides

A row's `side` is the thread its count (and end) runs on. Each side calls `Holders::Service(side)` at its safe
point, which answers census requests, runs the side's out-of-world drains, and looks at its watched rows.

| Side | Thread | Ends run | Counts run |
|---|---|---|---|
| `Game` | the game's main thread | in `End(World)`, from `FrameDriver::LeaveWorld` | at the engine lane's drain |
| `Render` | the render thread | `FrameDriver::EndFrame`, at the first frame that draws no world after the end | at the render lane's drain |
| `SceneLane` | the coordinator strand | at its first pass after the end (`End` wakes it) | at each pass; a request wakes it |
| `Any` | none | ends run on the Game side | from any thread: the count takes its own lock or reads atomics |

Ends run in the order of `Holders::EndOrder`; reading that enum gives the whole world-end sequence. Rows that one
end empties name the same function pointer, so it runs once. An end never waits: if a job still reads what the row
holds, the end queues the release behind that job, and the row keeps counting those items until they go.

## The rules

1. Every holder is a row. A stored `NiPointer` or `BSTSmartPointer` member or static ends its line with
   `// holder: <row name>`; `tools/check-holders.py` (pre-commit) fails on a new unannotated one.
2. A hold is let go only through a release lane. Engine references go through `SceneRenderer::EngineReleases`
   (`PushOwner`, `PushReferences`), from any thread: the last release of an engine object runs on the main thread.
3. A scope's end comes from `Holders` only. Ask `Holders::Open(Scope::World)`, `Left`, or compare a stamp
   (`WorldStamp()` / `Current(stamp)`). Keep no "world ended" flag of your own.
4. A `World` or `Load` row has an end. After the end, and whatever it queued, has run, the row counts zero.
5. A value handed between threads that belongs to a world carries the world stamp it was made in. The reader drops
   a value whose stamp is not current (`Fragment::stamp` on the scene post, `PublicationDeltas::stamp` on the
   publication log).
6. A queue its owner drains either wakes the owner on every push, or is drained in every game state. A drain that
   must run while no world is open registers with `Holders::AddOutOfWorldDrain(side, fn)`.
7. A `Process` row states its limit: `limit` in words, and `maxItems` when the limit is a count.
8. A holder never waits to be an object's last holder (a reference count of 1) before it lets go. Others wait for that
   too, and two such holders keep each other alive for good. Seen with the engine's model database, whose release
   queue frees a model only when its count is 1 (the check is AE 75775, run from AE 13261 under `Main::Update`'s
   housekeeping and `TES::PurgeBufferedCells`), with HDT-SMP, which drops a skeleton's physics when it holds the last
   reference, and with Landscape Seams Fix, which lets go of a land quad at a count of 1. Let go at an event instead:
   the scene tree lets go of an object when it leaves the world and keeps only its key and the owner it had.

## The release lanes

| Lane | What goes through it | Drained |
|---|---|---|
| Engine (`EngineReleases`, `Snapshot::Retire` engine lane) | engine references, and owners that hold them | main thread, once the GPU finished the frame they were pushed in |
| Frame (`Snapshot::Retire` frame lane) | a frame's holders: tickets, publications, fragments | main thread, before the engine lane |
| Render (`Snapshot::Retire` render lane) | render-side state | render thread, at its frame start |
| GPU, CS side (`RenderGraphRuntime` releases) | ORG resources CS frames named | render thread each frame |
| GPU, ORG side (`DeletionManager`, descriptor heap deferred releases) | anything ORG allocated | once every queue passed the batch's frontier |

## Adding a holder

1. Decide the bound. If the holds must not outlive the world, it is `World`; if they follow an engine object's
   record, `Record`; if nothing ends them, `Process`.
2. Register a row once, at start-up, beside the holder:

   ```cpp
   namespace H = ::Snapshot::Holders;
   [[maybe_unused]] const bool g_registered = H::Register({ .name = "Feature.Thing", .bound = H::Bound::World,
       .side = H::Side::Render, .count = [] { return H::Count{ .items = Get().things.size() }; },
       .holds = "a thing's engine reference", .end = &EndThings, .endSide = H::Side::Render,
       .order = H::EndOrder::Default });
   ```

   - `count` runs on `side` and must be cheap: a container's size, no walk of the engine.
   - A `World` or `Load` row names `end`, run on `endSide` in `order`. A row with no end is logged as an error at
     the scope's end.
   - A `Process` row names `limit` (and `maxItems` when it is a count). If the row's count legitimately differs
     between two equal rounds (an allocator's layout, a time window, what is loaded now), say why in `varies`.
   - A release queue whose oldest entry can be identified sets `watch = true` and reports the entry in
     `Count::oldest` (any unit: only "is it still the same entry" is read).
3. Annotate the member: `RE::NiPointer<RE::NiAVObject> held;  // holder: Feature.Thing`.
4. Engine references the row lets go of go to `EngineReleases`, not out of scope on the thread that happens to
   run the end.
5. Run `vram-menuhold` and `holders-stress`: a `World` row that does not reach zero fails both.

A submodule exposes statistics getters only; its rows are adapters in CS (`RenderGraph/RenderGraphRuntimeHolders.cpp`).

## The checks

These run in every build. Each line below fails every cs-test run (`ALWAYS_NO_LOG` in `tools/cs-test/cstest/runner.py`).

- **Settle check.** After `End(World)`, once all three sides ran their ends, the table is counted every 30
  main-thread ticks. When every `World` row reads zero: `[HOLDERS] world 7 released in 36 frames`. After 600 render
  frames, one error per row still holding: `[HOLDERS] held past world end: <row> ...`.
- **Record check.** At the same count, the scene lane compares the mirror's geometry records with the record pins
  (`Coordinator::recordPins`): `[HOLDERS] record mismatch: N pins without a record, M records without a pin`.
- **Stuck release.** A watched queue whose oldest entry stays the same for 600 render frames:
  `[HOLDERS] stuck release: <row> ...`.
- **Over limit.** A row past its `maxItems`: `[HOLDERS] over limit: <row> ...`.

`CS_HOLDERS_STRESS` delays the frame lanes' releases at a world's end, so the late orders are exercised
(`holders-stress`).

## The census

The cs-test step `do = "holders-json"` writes `CommunityShaders-Holders-<n>.json`: one object per row with its
name, bound, side, items, bytes, oldest, limit, maxItems, varies and holds, plus the scope epochs. Each side
counts its own rows at its safe point. `[expect.holders]` in a config reads the censuses
(`tools/cs-test/cstest/holders.py`): `world_zero`, `max_items` / `max_bytes` for rows a config allows to hold, `at`
for the census to read, and `steady`, which fails when a `Process` row without `varies` grew between the second
census and the last. `vram-menuhold`, `vram-menu-return` and `holders-stress` check `world_zero`; `vram-loop`,
`vram-cycle` and `resize-vram` check `steady`.

## Rows that are not bounded

- `Hooks.ShaderBytecode`: a copy of every engine shader's bytecode, keyed by the shader's address. Filled on the
  D3D11 path only.
- The draw pipeline families' replaced payloads (`DrawPipelines` `retired`): kept for the process because
  recordings bind pipelines by handle. They grow only when shaders are hot-reloaded.
