# Writing render graph passes

All GPU work in Community Shaders is a pass on the render graph (OpenRenderGraph, ORG). To add a feature, copy
[the feature template](../new-feature-template/NewFeatureReadme.md) and use this page to change it. Read [engine-rules.md](./engine-rules.md) first.

- **The graph.** A pass declares what it reads and writes. From that the graph makes the order, the barriers and the waits between queues.
- **Anchors.** A frame is a fixed list of stages. Each stage is a list of steps, and each step is an anchor: a named point where features' passes run.
  The whole list is in `src/RenderGraph/Frame/RecipeTable.h`.
- **Clients.** A feature's group of passes is a client. It is declared once, at setup.
- **Kept recordings.** Commands are recorded once and submitted again every frame. A value read while recording is therefore frozen. What changes each
  frame goes through the pass's `prepare`.

## Writing a pass

Describe passes with the builder of `src/RenderGraph/AnchorPasses.h`, in the function you give to `Frame::DeclareClient`:

```cpp
using namespace RenderGraph::AnchorPasses;
const auto main = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN));

Builder builder(FrameAnchors::Anchor::PostComposite, "cs.new-feature");
builder.Add(Dispatch{ .name = "saturation",
	.program = program.Get(),
	.bindings = { Bind::Uav(main), Bind::Constants<SaturationConstants>() },
	.prepare = [](Run<SaturationConstants>& a_run) {
		a_run.Dispatch({ .Saturation = globals::features::newFeature.settings.Saturation.Adopted() }, Util::RenderDispatchCount());
	} });
a_client.active = [] { return globals::features::newFeature.settings.Enabled.Adopted(); };
builder.Finish(a_client);  // last
```

Besides `Dispatch` there are `Draw` (a fullscreen pixel shader), `Copy`, `Clear` and `Custom` (anything else). Their fields are explained in
`extern/ORGModuleServices/include/ORGModuleServices/Passes/PassList.h`.

- **`bindings`** has one entry for each entry of the shader's resource list, in the same order. The graph takes the barriers from it, so a wrong entry
  is a wrong picture.
- **`constantWords`** of the program is the size of that list: one word for each entry, but two for `LATCH` and three for `SHARED`.
- **The constants struct** lives in a small `.hlsli` that the shader and the C++ file both include. No field may cross a 16-byte row.
- **Several dispatches in one pass** (`.steps`) have no barrier between them. A dispatch that reads what another wrote is a pass of its own.
- **Setup failures end the game** with the port's name. Don't check for them, and don't write a fallback.

### Where it runs

1. Pick an anchor. `enum class Anchor` in `src/RenderGraph/FrameAnchors.h` says what each one sees.
2. Add the client's id to a step of that anchor in `RecipeTable.h`. Without it, the game stops at startup and names the client.

Passes that touch the same resource run in the order of the steps, then in the order you added them. Others may run in any order.

### Where each kind of change goes

| What changes                                                  | Where it goes                                               |
| ------------------------------------------------------------- | ----------------------------------------------------------- |
| A value, every frame                                          | The constants that `prepare` gives                          |
| Whether a pass has work (weather, location, combat)           | An `if` in `prepare`. Without a call, the pass does nothing |
| Whether the whole feature has work                            | The client's `active`                                       |
| A size that follows the resolution                            | A declared texture or buffer                                |
| Which shaders or passes there are, after a change in the menu | The client's key                                            |
| Something that must happen once, such as a reset              | `prepare`, while a `Frame::OneShot` is due                  |
| A lookup table made again when its settings change            | `prepare`, while a `Frame::KeyedBake` is due                |

A new key builds graphs again, and the old ones draw for some frames. So never put a value in a key that changes each frame or with the game's state.
If the log shows `built` again and again during play, a key is the usual cause.

### Rules for `prepare`

It runs on the render thread, every frame the client is active.

- It may read settings through `.Adopted()` (the value of the frame being drawn), snapshot blocks, and what the render side owns.
- It may not read engine memory, wait, or lock.
- It outlives the function that made it. Capture by value, or a pointer to something that lives as long as the client.
- The frame's work can still be dropped after it ran, for example when a load starts. A change that must not be lost with it, such as taking an upload
  off a list, goes in `a_run.AfterSubmit(fn)`. `OneShot` and `KeyedBake` do this for you.

## Game data for a pass

The game thread changes the sky, the player and the weather while your pass is prepared. So it copies what you need into a snapshot block once per
update, and `prepare` reads the block.

1. Add an id to `Snapshot::BlockId` (`src/Snapshot/FrameSnapshot.h`).
2. Declare the block, with plain values and no engine pointers:

    ```cpp
    struct Block
    {
    	static constexpr Snapshot::BlockId kId = Snapshot::BlockId::MyFeature;
    	float windSpeed = 0.0f;
    	bool operator==(const Block&) const = default;
    };
    ```

3. Capture it on the game thread. Register the capture in `PostPostLoad` with `Snapshot::RegisterCapture(&MyFeature::Capture)`:

    ```cpp
    void MyFeature::Capture(Snapshot::Builder& a_builder)
    {
    	Block block{};
    	if (const auto* sky = CS_ENGINE_READ(Sky, globals::game::sky))
    		block.windSpeed = sky->windSpeed;
    	a_builder.Set(std::move(block));
    }
    ```

4. Read it in `prepare` with `Snapshot::CurrentBlock<Block>()`. It is null before the first capture.

**A render can repeat a snapshot or skip one.** Counting renders as game time makes an effect run too fast or too slow. Use these:

| The value                               | Step it with                                              |
| --------------------------------------- | --------------------------------------------------------- |
| The world's state, such as wetness      | `Snapshot::GameStep()`                                    |
| Motion the player sees, such as clouds  | `Snapshot::PresentationClock::StepGameTime`               |
| Only visual, such as eye adaptation     | `Snapshot::VisualDelta()`                                 |
| Anything that depends on the camera     | `Snapshot::FrameCamera::View()`, the camera that is drawn |
| The "previous frame" of a history       | What the last render used. Keep it in the port            |
| A blend with the pass's own last result | `Frame::TemporalHistory` says when it is valid            |

## Resources

`Frame::DeclareTexture2D` and `Frame::DeclareBuffer` (`src/RenderGraph/Frame/Declare.h`) make resources that follow a size or a setting.
`RenderSized` and `DisplaySized` describe the common ones. Name them `"Feature::Name"`, bind them with `Bind::Srv(*texture)` or `Bind::Uav(*texture)`,
and choose the lifetime with care:

| `Lifetime`   | Use it when the contents are                                        |
| ------------ | ------------------------------------------------------------------- |
| `Transient`  | written in every frame before any read, and read only in that frame |
| `History`    | read in a later frame                                               |
| `Persistent` | written once, or when a setting changes                             |

- **Transients share memory.** Before the first write they hold another texture's pixels. Write every texel that is read later.
- **A history starts at zero**, except a depth or multisampled one, which its first writer must clear. To reset one, pass a flag that makes the shader ignore the old contents. Don't make a new texture.
- **Sizes.** Don't keep a texture's size in a pass. A resize replaces the texture, and the pass stays. Read the size each frame, with
  `Frame::Revision::Adopted().Extent(texture)`.
- **The engine's targets** come from `FrameAnchors::EngineTexture`. Import other D3D11 textures with `FrameAnchors::ImportTexture`, only in a client's
  key or make function.
- **Sharing with other features.** `PublishedResources::Publish(*texture)` at setup lets any pass read it. Publish it also when your feature is off. It
  can't be a transient. A reader that runs before the writer sees the last frame.
- **Written resources never move,** and they keep the whole memory block they are in. Make large, long-lived ones early and together.
- **Static geometry read in a shader** needs its view and its byte offset: a buffer doesn't start at byte 0 of the view, and a wrong offset returns
  another object's bytes without an error.
- **Off the render thread,** make resources through `RenderGraph::WithMemory`, so that a full card waits instead of ending the game.
- **Results for the CPU** come through `org::RunReadback`, some frames later. Never wait for them.

## Hidden dependencies

The graph only knows what you declare. Two passes that use one resource through a raw descriptor index, or that hand over a value while recording, have
no order between them. Declare the use. If you can't, call `KeepOrder()` on both. Never solve this with a barrier, a delay or a frame count.

Inside one pass you place your own barriers, for example `a_recording.UavBarrier()` between two dispatches. Leave each resource in its declared state.

After an SDK (Streamline, FSR, XeSS) records into your pass's command list, bind the graph's descriptor heaps again. `UpscalingPasses.cpp` shows it.

Never free driver memory on the render thread: on Windows that can wait for the GPU, while the GPU waits for the render thread. Hand the objects to
`RenderGraphRuntime::ReleaseAfterGpu`.

## When the builder is not enough

- **`Custom`** takes your own `declare`, `prepare` and `record`. `record` runs on a worker thread, so it may use only its arguments and captures that
  never change. Keep what it binds and the graph doesn't own alive with `a_recording.Retain(owner)`.
  `src/Features/CloudShadows/CloudShadowsPasses.cpp` has one.
- **A latch, a run gate and a `commit` of your own** suit a block of constants that many passes share. `src/Features/LightLimitFix/LightCulling.cpp` is an
  example. Write only to the current run, inside the commit. An inactive client's passes still run, so a pass without a gate does too.
- **A pass class** derives from `org::TypedRenderGraphPass`, whose header is the contract. Its `Revision` must name everything `Record` depends on
  beyond the bindings. If something is missing there, the old commands keep running.

## Drawing scene objects

To draw the world's objects from cameras of your own, register a **view set** with the scene renderer. You give it the objects (view bits such as
`kViewMain`), the cameras (_faces_) and a rule for the materials. It does the culling and the draws. The contract is
`src/SceneRenderer/Api/Views.h`, and the example to copy is the terrain bake in
`src/Features/DrawcallLimitFix/Integrations/ExtendedMaterials/ExtendedMaterialsIntegration.cpp`:

1. Register the set (`RegisterView`) and its work (`RegisterViewWork`): `Prepare` sets targets and pipelines, `Execute` gives the cameras and submits.
2. Add its epoch to `src/Features/DrawcallLimitFix/Schedule/Frame.cpp`. The epoch's pass list names each of the set's stages once, in the order of
   `Api::ViewStages`.

- **Leave `phase` at zero.** A set with a phase takes the objects away from the normal draws.
- **Objects are drawn in no order**, so a set can't show decals, blended objects or water.
- **Use a fixed number of faces** and set `drawn` on those in use. Each face costs culling for every object.
- **Nothing is drawn on frames that cull on the CPU**, which is the default in interiors. Your feature must cope with that.

## Check it

- `CS_ORG_NATIVE_VALIDATION=1` turns on the API's validation.
- `CS_ORG_SHUFFLE_PASSES=<seed>` shuffles the passes that nothing orders. If the picture changes, a declaration is missing. Try a few seeds.
- `CS_ORG_GRAPH_RESOURCES_FRAME=<n>` writes each stage's passes, barriers and waits at frame n to `graph-trace-<n>/` beside the log.

Development builds stop the game when a frame doesn't match its declarations. Builds for players log an error and leave the work out.
