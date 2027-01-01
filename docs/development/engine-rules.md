# Engine rules

Read this before you write code that runs in a frame.

Community Shaders draws the game itself through [OpenRenderGraph](https://github.com/panthuncia/OpenRenderGraph) (ORG), on Vulkan or D3D12. The
game has no D3D11 device. The game thread updates the world and publishes an immutable **snapshot** of it, and a **render thread** draws the newest
snapshot at its own rate. [render-thread.md](./render-thread.md) explains the split.

## Waiting

1. **The render thread waits only for the GPU to finish a frame.** No lock that is held for long, no join, no future, no readback wait. Any other
   wait ties the frame rate to the game's. If a value isn't ready, draw with the last complete one. A lock is short enough
   only if every holder keeps it for a few instructions, and never waits, calls the driver or runs a callback under it.
2. **Cross-thread data in a frame is lock-free.** One thread owns each piece of mutable state and hands out immutable values, published whole.
   Don't clear and refill what another thread reads: a reader in the gap draws a frame without it. A mutex is fine where no frame waits for it,
   such as start-up and background caches.
3. **Asynchronous work decides when an object appears, never when a frame does.** A mesh, texture or pipeline that is still loading keeps its object
   out of the scene, or on its previous version.
4. **No frame counts or time windows as a fix.** "Wait three frames" hides an ordering fault. Find the hook, event or completion that says the thing
   happened.
5. **Wait only for an earlier stage, and never while holding something it needs.** The order is: engine jobs, snapshot, culling and recording,
   submission, GPU. A job that waits for the GPU can stop the game for good, because the GPU's queue may already be waiting for that job. Call
   `org::runtime::NoteLateWait` before a new wait of this kind. It stops development builds when the order is wrong.

## The game's memory

6. **Read engine memory only in the hook that sees it written, or in a snapshot capture on the game thread.** Anywhere else the engine may be changing
   or freeing it. Everything later reads the snapshot or CS's own records. Don't walk the scene each frame to look for changes. Mark the read with
   `CS_ENGINE_READ`.
7. **Write engine state only through `GameThread::Write` or `Queue`.** The menu runs on the render thread, so a settings callback can't write it
   directly.
8. **When CS replaces an engine function that writes to the scene, report the write to SceneWriterFramework** (`NotifyWritten`, `Write`). The renderer's
   records, and other mods, learn of changes only there.
9. **Release engine objects on the game thread.** The last release runs the engine's destructor. See
   [Holding engine objects](./render-thread.md#holding-engine-objects).
10. **Don't hook the engine's render functions.** Most of them never run now, and such a hook fails silently. Port the work to a pass instead.
    `tools/check-native-hooks.py` lists the hooks that do run.
11. **Check the bytes that an engine patch replaces.** A mismatch is fatal for a patch the renderer needs. An optional fix logs it and stays off.
12. **Leave acquiring and releasing DirectInput devices to the game's own poll.** Two threads doing it can hang the game when it regains focus.

## Frames and values

13. **A render may draw a snapshot again or skip one.** Step world state once per snapshot (`Snapshot::GameStep`, `StepOnce`). Step visible motion such
    as wind in every render (`PresentationClock::StepGameTime`). Take "previous frame" values from the last _render_, or TAA smears.
14. **Cull with the camera that is drawn**, `FrameCamera::View()`. Mouse look is applied late, on the render thread, so the game's camera is not that one.
    Don't widen a frustum to cover the difference.
15. **Read a `CS::Setting` with `.Adopted()` in frame code.** The plain value may already belong to the next frame. A setting that decides what gets
    built, such as a texture's size or a shader's defines, must be a `CS::Setting`.

## The render graph

[org-passes.md](./org-passes.md) shows how to write a pass.

16. **Declare every resource a pass uses.** The graph makes barriers and order from the declarations. Something undeclared works until the
    schedule changes. Don't add barriers of your own.
17. **A pass is recorded once and replayed.** Values that change per frame go through the pass's `prepare`. A value captured while recording stays as it
    was.
18. **Don't rebuild the graph for what changes in play.** A per-frame value in a client's key rebuilds it every frame. Turn passes on and off in
    `prepare`.
19. **Write GPU work for the graph only**: no new D3D11 resources, draws or fallback paths.
20. **Submit command lists only through BasicRHI.** [driver-traps.md](./driver-traps.md) has the calls that are legal and still lose the device. Read it
    before you change how lists, descriptors, images or memory are made or freed. Work may be submitted before the signal it waits for, so
    it may read only memory that was allocated before its submission.

## Failing

21. **A setup or shader failure is fatal**, with the port's name in the message. Nothing else would draw the work, so a fallback only hides it.
22. **Don't hide a fault.** No exception handler around a crash, no bounds check over a bad index, no switch back to an old path. Fix what produced the
    bad value.

## Which helper to use

Look here before you write a queue, a cache or a thread.

| You need to                              | Use                                                              |
| ---------------------------------------- | ---------------------------------------------------------------- |
| Give a feature graph work                | `Port<T>`, `Frame::DeclareClient`, `AnchorPasses::Builder`       |
| Copy game data for the render side       | `Snapshot::RegisterCapture`                                      |
| Hand over the newest value               | `org::async::LatestSlot`                                         |
| Hand over events that must all arrive    | `RenderGraph::Frame::EventQueue`                                 |
| Run work off the frame                   | `Frame::MakeLane`, `JobLane` or `Frame::Detach`. Start no thread |
| Read or write a file                     | `Util::FileLane`                                                 |
| Read a result back from the GPU          | `org::RunReadback`                                               |
| Know whether last frame's result is good | `Frame::TemporalHistory`                                         |
| Free an engine object                    | `Snapshot::Retire`                                               |
| Assert which thread owns some state      | `ThreadSide::ExpectRender`, `ExpectGame`                         |

Don't use `std::atomic<std::shared_ptr>` to hand something over every frame: MSVC's takes a lock.

## Before you hand over a change

| Check                                                            | Command                                   |
| ---------------------------------------------------------------- | ----------------------------------------- |
| Formatting, layers, hooks, engine reads and writes, translations | `pre-commit run --all-files`              |
| It compiles                                                      | `./BuildDevFast.bat`                      |
| Shaders build for both backends ([more](./shader-workflow.md))   | `python tools/validate-shaders.py <file>` |
| Constants that C++ and shaders share                             | `python tools/check-shader-constants.py`  |

Then play it on Vulkan, at a save near your change. These environment variables turn on a check for one kind of change:

- `CS_DCLF_MIRROR_STRICT=1`: engine reads and write hooks
- `CS_ORG_NATIVE_VALIDATION=1`: barriers and descriptors
- `CS_ORG_SHUFFLE_PASSES=<seed>`: undeclared resources

To test repeated and skipped snapshots, set the "Update Rate Cap" to 30, then to 240. The default is 60 updates a second, and 0
removes the cap.
