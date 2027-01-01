# The render thread

The game thread updates the world. The render thread draws it, at its own rate. This page says what passes between them, and how to hold engine objects.
The rules themselves are in [engine-rules.md](./engine-rules.md).

## One update, one render

Where the engine would draw (`Main::DrawFrame`), the game thread does this instead:

1. **Capture**: copy what drawing needs into a snapshot. Each feature's registered capture fills its own block.
2. **Game half**: do the frame's work that has to touch engine state. What it makes for the scene renderer is the **ticket**, which travels with the
   snapshot.
3. **Publish** both. The newest wins.

The render thread loops:

1. Wait until the GPU has finished an earlier frame.
2. **Adopt** the newest snapshot, and the newest settings and graphs.
3. Run each feature's `BeginRender`, then record and submit the frame.
4. Present, then run each feature's `Reset`. The next snapshot isn't adopted yet, so state for the next render belongs in `BeginRender`.

If no new snapshot has arrived, it draws the last one again (a **repeat**). If two have arrived, the older one is **skipped**, and its events are merged
into the newer one. So for every value you use, ask two questions: what happens when this render is a repeat, and what happens when a snapshot was
skipped? "A new game frame" means a new snapshot id.

## Who may touch what

| Thread          | Reads                                                              | Owns                                 |
| --------------- | ------------------------------------------------------------------ | ------------------------------------ |
| Game thread     | Engine memory in its hooks and captures, `Snapshot::Building()`    | Engine state, the snapshot it builds |
| Render thread   | `Snapshot::Current()`, the ticket, adopted settings                | Features' render state               |
| Simulation lane | Engine state, while it steps NPCs and physics at a rate of its own | The same, during its step            |
| Worker jobs     | The immutable input they were given                                | Their result, until it is published  |

- Nothing may depend on the simulation lane: the player can turn it off, and with fewer than 8 CPUs its
  steps run on the game's own pass.
- The game thread never reads render-side state. The render thread changes it at any time.
- Use the ticket that was adopted with the snapshot, never a newer one. Rows are numbered per ticket, and a wrong number reads past the buffer and loses
  the device.
- Don't change something in place that a published snapshot can reach. Make a new one.
- The game thread owns the window. Window calls from the render thread must be the asynchronous ones (`ShowWindowAsync`, `SWP_ASYNCWINDOWPOS`).

**The render thread doesn't draw every frame.** Menus that pause, loading screens and movies are drawn by the thread that runs them, while the render
thread is parked. To ask "do I render now?", use `FrameAnchors::IsRenderOwner()`, not a thread id.

## Motion between updates

The camera, the player and NPCs are updated at different rates. To keep motion smooth, a render draws each of them slightly late, blended between its
last two samples (`Snapshot::PresentationClock`). To show a value that the game steps at its own rate, use `Snapshot::Presented<T>`. Mouse and gamepad
look is never blended, because that would delay it.

## Holding engine objects

The engine can free an object as soon as the hook or capture that gave it to you returns. A raw pointer kept beyond that is good as a key only. A
reference keeps the object alive, but not what the object points to: its parent, material or skin can still be replaced and freed.

To keep an object:

- Store it in an `RE::NiPointer`, or in a snapshot block as a `Snapshot::EngineRef`.
- Let go of it through `Snapshot::Retire`, from any thread. It runs the last release on the game thread.
- Add a row to the table in `src/Snapshot/Holders.h`, and name the row at the member. The table finds what is still held after the world has gone.

```cpp
RE::NiPointer<RE::NiAVObject> held;  // holder: Feature.Thing
```

A row says how long its holds last. `World` is the usual choice: they end when a loading screen or the main menu opens, in the row's `end` function.
To test a new row, load a save and go to the main menu. The log should say `[HOLDERS] world <n> released`. A line with `held past world end` names a
row that kept something.

Two traps:

- **Don't wait until you are an object's last holder.** The engine's model database and some mods wait for the same thing, and then nobody lets go.
  Let go at an event, such as the object leaving the world.
- **Data made for one world can arrive after that world has ended.** Read `Holders::WorldStamp()` before you start to make it. Publish the result with
  that stamp, and only then ask `Holders::Current(stamp)`: if it is false, take the result back and let go of it. The row's `end` function takes what is
  posted too. A check before the publish is not enough, because the world can end between the two, and nobody would take the result.

### Forms

A `TESForm*` is not good for the whole session. The Creations menu, some saves and the console's `ForceReset` free every form and load new ones, with
no SKSE message. Keep the form's ID instead. Code that must keep pointers lets go in `Feature::FormsUnloading` and rebuilds in `FormsReloaded`. A
worker holds a `Util::FormReload::Reading` while it reads forms.

## The scene's records

The scene renderer never reads a scene object when it draws. Hooks on the engine's writers copy each change into CS's own records, and everything later
reads those. A missed write then shows an old value instead of crashing.

To add a value to the records:

1. Find the engine function that writes it. If [SceneWriterFramework](../../extern/SceneWriterFramework) has no hook for it, add one there and not in CS, so that
   other mods' writes are seen too.
2. In the handler, update the record after the engine's store and call `LoadedCapture::NoteWrite` for the object. Without that call, an object that is
   changed while it loads appears in its old state.
3. Handle a missing record. Play outdoors, in a town and in an interior with `CS_DCLF_MIRROR_STRICT=1`, which stops the game at one.
