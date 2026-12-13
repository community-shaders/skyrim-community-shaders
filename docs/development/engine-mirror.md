# The engine mirror rule

DCLF reads engine memory only inside the engine's write hooks, on the writer's thread. Everything downstream (the frame
values' sampling job, WriterPublish's indexing, the coordinator's plans) reads records CS owns. When the engine frees an
object, the worst a reader can then see is a missing or old record, which is counted, never a crash.

The rule exists because guards cannot make a read of an unowned pointer safe. A held geometry's parent, fade node, property,
material or skin can be freed by the engine at any time outside its own writers. The crash that started this work followed a
kept scabbard's parent chain to a freed fade node.

## Where values come from

- **Write hooks.** SceneWriterFramework (SWF, `extern/SceneWriterFramework`) hook families call CS on the writer's thread
  before and after each engine write: attaches and detaches, moves, fades, switch indices, property and material writes,
  controllers, render passes. Handlers live in `Core/Engine/Capture/SceneEvents.cpp`, `Core/Gpu/WriterPublish.cpp`,
  `Core/Shading/MaterialWrites.cpp` and in features (`Features/Effects/EffectWrites.cpp`, `Features/Water/Scene/`).
  A handler runs under `Engine::LiveReads::HookScope`, so its reads are not counted.
- **Records.** `ScenePublish` keeps records by address: nodes (transform, bound, fade), properties (flags, fade node, shading
  inputs), alphas, geometries, placements (with skin palettes), and each geometry's structure (its parent chain keys, ordered
  node, fade nodes, owner). `WriterPublish` keeps the actor and object families, sealed per lane step; an object record that
  repeats the one before it isn't sent (`Core/Gpu/ObjectRecords.h` says when that is safe). The coordinator's
  `SceneMirror` holds the scene's node, geometry and property records, built from the same events.
- **Write points on the main thread.** State the engine writes only on the main thread can be read on the main thread at the
  frame's start or at the frame values' input point (`FrameDriver::BuildFrame`), where none of its writers runs. Those reads
  also run under `HookScope`. Today: fade and tree seeds, first-person root views, the shading derives' fade-node copies, the
  water materials' kick, and RaceMenu's skin partition stores (`SkinPartitionWatch::CheckHolders`: skee stores partitions only on
  the main thread, with no engine writer to hook, so the sampling job names the items holding a watched copy's source and the
  main thread reads their skins).

## When a record is missing

The reader asks `ScenePublish` (`PlacementOf`, `ShadingOf`, `BoundOf`, `PaletteOf`, ...). The answer is `Known`, `OutOfWorld`
(the object left the world: its row keeps its values and draws nothing) or `Unknown`. On `Unknown` the row keeps its last
value, or a new row is not drawn until its record arrives, and the reader calls `Engine::LiveReads::NoteMiss` with its
`Miss` kind. The run's exit line reports `mirror misses` by kind with examples.

`--set dclf.mirror_strict=true` (`CS_DCLF_MIRROR_STRICT=1`) makes a miss fatal. Use it on every cs-test run of a change to
the scene path: a miss is a write hook coverage gap.

## Adding a value

1. Find the engine's writer. If SWF has no hook for it, add one to SWF as a hook family (`include/swf/swf.h`, the family plan
   in `src/families/Calls.cpp`, `tests/abi_layout.cpp`, the CHANGELOG, an `SWF_ABI_MINOR` bump), not a CS-local detour.
2. Subscribe to it, compare the value before and after, and on a change write the record and name the rows that read it.
3. Read the record downstream. Handle `OutOfWorld`, and count `Unknown` with a `Miss` kind.
4. Run `native-vulkan+guestfault-cocs` and `native-vulkan+quick` with `dclf.mirror_strict=true`.

## Writes between a load and its attach

A loader thread finishes a reference's 3D some time before the main thread attaches it. DCLF captures the subtree there, on SWF's 3D
loaded event, and the attach uses that capture (`Core/Engine/Capture/LoadedCapture.h`). `dclf.loaded_capture=false`
(`CS_DCLF_LOADED_CAPTURE=0`), or `dclf:loaded-capture=0` while the game runs, makes every attach capture its subtree itself.

- **Every write hook marks the object it names** (`LoadedCapture::NoteWrite`) after the engine's store and before it takes its sequence
  number. A mark adds one to a counter chosen by the address. Objects can share a counter, which only refuses a good capture.
- The loader copies the counters of every object, then reads. The attach takes its number, then compares the counters. So a write is in the
  capture, or it is seen as a mark, or it has a later number and the mirror replays it.
- A marked node, geometry or skin refuses the capture, and the attach captures as it would without one. Marked properties, alphas and
  materials are only read again: copies of one model share them, and another copy's load writes them.
- The attach always reads the root again. A write to a root needs no mark.
- **A new hook, or a new record that a capture fills, needs a mark too.** Without one an attach can draw from the state at the load.
  Another plugin that writes below the root in its own object-loaded handler has the same effect, unless it calls a hooked function.
- What isn't attached within 30 seconds is let go on the engine lane. So is everything when a save is loaded.

`--set dclf.loaded_check=1` (`CS_DCLF_LOADED_CHECK`) checks that each write has a hook: it captures the subtree at
the load, compares that with the attach's capture and with what the scene index reads beside it, and names the hook behind every
difference (`Core/Engine/Capture/LoadedCheck.h`).

- The exit report's `[DCLF] loaded check:` lines count each field by hook, below the root and at the root, and end in `<- OK` or
  `<- DIFFERS`. Differences of the root are only counted, since an attach reads its root again.
- A difference below the root with no hook is logged as `<- UNNAMED`, and is fatal with `dclf.mirror_strict=true`.
- It also compares each early capture that an attach used with the attach's own. An old value in it ends in `<- STALE`, and is fatal too.
- `dclf.loaded_check=2` also edits one field of each kind with no hook told, checks that each edit is found, and puts the value back.

`--set dclf.attach_times=true` writes what attaches cost: `attach-times.csv` (a row per attach in the world), `hook-times.csv`
(every SWF handler), `hook-steps.csv` (the main thread's by scene step) and `loaded-captures.csv` (what waits for an attach, each
second) in the run folder. An attach's row has the hook's time, the parts of it in the capture and in the scene index, and the
handlers up to the end of the world update that follows. The exit report's `[DCLF] loaded capture:` lines have the loaders' time and the totals.
Don't combine it with the check, whose own work is in those times.

`--set dclf.publish_times=true` writes what publishing costs: `publish-times.csv` in the run folder has a row a step, with each write hook's
time over all threads (the scene lane's reads, the writer's own reads and the rest), the parts of the seal, and the waits for the
writers' locks. Their percentiles are in the log's `[SimPub] publish times:` line.

## Comparing with the engine

`--set cs.mirror_observe_live=true` (`CS_MIRROR_OBSERVE_LIVE=1`) runs the shot audits (`AuditFrameRows`, `AuditFramePalettes`), which
compare every drawn row and palette with the engine on the render thread. Those reads are exactly what this rule forbids: they
race the writers and can crash on a freed object. Use it only to find writers that have no hook.

## The ratchet

`python tools/check-engine-lifetimes.py` (CI) counts, per file, raw reads of unowned engine pointers: fade nodes, user data,
skin bones, emissive colours, key casts and parent chain walks. A count may not grow past
`tools/engine-lifetimes-baseline.json`. A safe line ends with `// lifetime-ok: <why the object is alive>`, for example a read
inside the hook that passed the object. Lower the baseline with `--update` when a count drops.
