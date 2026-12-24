# Writing and scheduling ORG passes

A tutorial for CS developers who know the D3D11-era code and are new to OpenRenderGraph (ORG). It covers how a pass is built,
where it runs in the frame, how it is recorded, and the rules that keep it correct. The code is the reference. Every name here is
in the headers it cites.

To add a feature, start from [the feature template](../new-feature-template/NewFeatureReadme.md), a small port that compiles. Most features
need only sections 1, 2, 5 and 7: `AnchorPasses` (section 4) writes the pass classes for you.

Related docs, for detail this one leaves out:

- [engine-rules.md](./engine-rules.md): the threads, the rules every change follows, and which helper to use.
- [render-graph.md](./render-graph.md): how CS runs the graph, the anchor table, imports, publishing, native mode and switches.
- [render-graph-schedule.md](./render-graph-schedule.md): how the graph orders passes and places barriers, and the schedule window.
- [dclf-layout.md](./dclf-layout.md) and [dclf-architecture.md](./dclf-architecture.md): DCLF's own schedule and scene renderer.
- [render-thread.md](./render-thread.md): the game and render threads in native mode, and the rules between them.
- [shader-workflow.md](./shader-workflow.md) ("Dual-target shaders") and [shader-rules.md](./shader-rules.md): writing the shaders.
- [view-sets.md](./view-sets.md): drawing scene objects for a set of view bits.
- [debugging.md](./debugging.md) and [testing.md](./testing.md): finding problems and running cs-test.

## 1. The mental model

**The graph.** A render graph is a list of passes. Each pass declares the resources it reads and writes, and how. The graph
compiles the list: it orders the passes, puts them in batches per queue, and places every barrier and cross-queue wait. A pass
records only its own work.

**Epochs and stages.** The frame is cut into epochs. Each epoch has its own graph and is submitted at one point in the engine's
frame. CS's epochs are its stages, listed in the recipe table (`src/RenderGraph/Frame/RecipeTable.h`). A stage is an ordered list
of steps. Each step is an engine hook, called an anchor (`FrameAnchors::Anchor`), and names the clients whose passes run there.
DCLF has its own epochs and schedule (`src/SceneRenderer/Api/Epochs.h`, `Api/Passes.h`); see dclf-layout.md, "The schedule".

**Clients.** A feature does not add passes to a graph directly. It registers a client (`FrameAnchors::ClientDesc`): an id, its
passes (each naming an anchor), the resources to register, and callbacks. The stage whose step names the client builds its passes
into its graph.

**Kept recordings.** A stage's command lists are recorded once and submitted again every frame, until something they depend on
changes. That something is a new frame revision: a setting, a frame variable such as the display size, a client's registration,
or a resource's new version. The revision's recordings are made off the render thread and switched in at a frame's start. So a
pass's recorded commands must not depend on per-frame values. Per-frame values reach the GPU through latches and run gates, which
the recording points at but does not contain (section 7).

**Who owns synchronization.** The graph does. Inside an epoch it places barriers from the declarations. Between epochs, every graph
admits against one resource sequencer, so a read in a later epoch waits for the write in an earlier one and finds the state it
left. Between queues it inserts the waits. A pass that declares everything it touches never needs a barrier to another pass.

**Threads.** Three kinds of code run on three kinds of thread:

| Code                                                       | Thread                                                | May read                                                      |
| ---------------------------------------------------------- | ----------------------------------------------------- | ------------------------------------------------------------- |
| Setup, `DeclareClient` key and make, the client's `commit` | the render owner (`FrameAnchors::IsRenderOwner`)      | CS state, the adopted revision (`Frame::Revision::Adopted()`) |
| A pass's `Declare`, `Update`, `Prepare`                    | the graph's preparation owner, at a build or revision | what the pass was made with                                   |
| A pass's `Record`                                          | the host's thread, or a late recording worker         | only its arguments and `a_recording.Run()`                    |

No code in a pass reads engine memory, D3D11 objects or game-thread state. Native mode adds the game and render split on top of
this; render-thread.md section 4 lists its rules.

## 2. The top-level rules

1. **The graph synchronizes passes.** Declare every access and let the graph place the barriers. Never write a barrier in frame
   code to order one pass against another. Tests may do so to provoke a hazard; frame code may not.
2. **In-pass barriers are fine, narrowly.** A pass with several substeps (dispatch then dispatch, copy then draw) may put a barrier
   between them on a resource it declared. It must leave the resource in the state it declared on exit (section 10).
3. **A hidden dependency is declared, not timed.** A pass that hands a value to another while recording, or uses a resource
   through a raw descriptor, calls `KeepOrder()` on both passes, or better, declares the use. Never fix an ordering fault with a
   frame count, a delay or a "wait N frames" window: find the hook, event or declaration that is missing.
4. **Record reads only its arguments and its run.** No engine state, no globals, no settings, no `globals::state` in `Prepare` or
   `Record`. A value that changes per frame goes through a latch or a run gate.
5. **Name every resource.** Graph resources are `"Feature::Name"`, client ids `"cs.<feature>"`, passes `"cs.<feature>.<step>"`.
   ORG passes the names to the backend, so they show in RenderDoc, the schedule window and the logs.
6. **Setup failure is fatal in graph mode.** There is no D3D11 path to fall back to. `Port<T>::BeginSetup` and every setup factory
   end the game with the port's name. A feature that is off, or a client whose key says "no client", records nothing and costs
   nothing (section 5).
7. **Respect the threads.** Game logic stays on the game thread. The render side reads snapshots and its own state. Latches and
   gates have one writer: the thread holding the run's write window, normally inside the commit.
8. **Validate settings before they reach the graph.** A setting becomes part of a client's key or a program's defines. Clamp and
   check it when it is loaded: a malformed `.ini` must not crash, and a key must not change every frame.

## 3. Writing a pass

A pass derives from `org::TypedRenderGraphPass<Derived, FrameData, Bindings>`
(`extern/OpenRenderGraph/include/RenderPasses/Base/TypedRenderGraphPass.h`). Its header comment is the contract. In short:

```cpp
struct MyBindings { org::DeclaredViewToken input, output; };  // tokens, immutable until the next build
struct MyFrame { std::shared_ptr<const ComputeProgram> program; bool operator==(const MyFrame&) const = default; };

class MyPass final : public org::TypedRenderGraphPass<MyPass, MyFrame, MyBindings>
{
public:
	MyBindings Declare(org::PassBuilder& a_builder);                                  // what it reads and writes
	void Revision(std::vector<std::uint64_t>& a_out) const;                          // optional: opts into kept recordings
	MyFrame Prepare(const MyBindings&, const org::PassPrepareContext&) const;         // optional: values for this recording
	static void Record(const MyBindings&, const MyFrame&, org::PassRecordContext&);   // the commands
};
```

- **`Declare`** runs at each graph build. It declares each use and returns the tokens `Record` needs. It is the only place a pass
  says what it touches.
- **`Revision`** appends what `Record`'s output depends on beyond its bindings: usually the address of the program or spec the
  pass was made with (`FrameAnchors::RevisionOf`). While the words stay equal, the kept recording is reused. A pass without
  `Revision` is never part of a kept recording, so every pass in a stage should have one.
- **`Prepare`** returns the frame data `Record` gets. Give the frame data an `operator==`: ORG's revision audit
  (`GraphHost::SetKeptRecordingAudit`) prepares kept passes anyway and compares it.
- **`Record`** is static. It reads its bindings, its frame data and the run, and records commands. It may run on another thread,
  and it may be replayed.
- A pass without bindings writes `void Declare(PassBuilder&)` and `static void Record(const FrameData&, PassRecordContext&)`.

### Declaring access

`org::PassBuilder` (`extern/OpenRenderGraph/include/Render/PassBuilders.h`) has one method per access. Each returns a
`DeclaredResourceUse`; `.View()` gives the token for the shader's descriptor index.

| Use                      | Method                                                       | Notes                                                |
| ------------------------ | ------------------------------------------------------------ | ---------------------------------------------------- |
| Shader read              | `ShaderResource(r, org::SrvView{...})`                       | a mip or slice through the view                      |
| Shader write             | `UnorderedAccess(r, org::UavView{...})`                      | also read-write                                      |
| Clear by UAV             | `UnorderedAccessClear(r)`                                    |                                                      |
| Colour target            | `RenderTarget(r, org::RtvView{...})`, `RenderTargetClear(r)` |                                                      |
| Depth                    | `DepthRead(r)`, `DepthReadWrite(r)`                          |                                                      |
| Constants                | `ConstantBuffer(r)`                                          | CS's shared constants use `SharedConstants::Declare` |
| Copies                   | `CopySource(r)`, `CopyDestination(r)`                        | return a `ResourceBindingToken`                      |
| Indirect arguments       | `IndirectArguments(r)`                                       |                                                      |
| Vertex and index buffers | `VertexBuffer(r)`, `IndexBuffer(r)`                          |                                                      |

`r` is a graph resource, a versioned slot (`org::ResourceResolverAndRange(*slot)`), a `FrameAnchors::Texture` or a registered
name. Ranges narrow a use to mips or slices (`org::Mip`, `org::Slice`, `FromMip`, `UpToSlice`). A declared use outside the
resource's mips or slices throws at the build.

Other builder calls:

- `PreferQueue(org::QueueKind::Graphics)` or `Compute`. CS passes usually stay on graphics. On AMD the compute queue maps to
  graphics anyway (`CS_ORG_ASYNC_COMPUTE`).
- `MayNotWrite()`: the pass skips its writes on some runs. Its first-written resources then stay out of shared alias memory.
- `RecordAtExecution()`: record the pass after the run's commit (section 6).
- `KeepOrder()`: the pass does something its declarations do not show. Both ends must call it.
- `InternalTransition(r, org::ResourceState{...})`: the pass moves `r` to another state itself and leaves it there. The exit state
  is what the next pass sees.

## 4. A worked fullscreen pass

`RenderGraph::AnchorPasses` (`src/RenderGraph/AnchorPasses.h`) makes the common passes from plain descriptions: `Draw` (a
fullscreen pixel stage), `Dispatch`, `Copy`, `Clear`. Its fullscreen pass is a complete example of the contract,
`FullscreenPass` in `src/RenderGraph/AnchorPasses.cpp`:

- `Declare` declares the target, one mip of it when asked, extra targets, depth, and the bindings' views.
- `Revision` is the address of its immutable spec, so the recording is kept for as long as the client's registration.
- `Prepare` computes the viewport from the size of the version this revision binds (`FrameAnchors::Texture::PreparedSize`),
  never from the live texture.
- `kRecordKeyedBySkip` and `kRecordOnWorker` allow late recording on a worker and reuse of the late list.
- `SkipsAtExecution` skips a gated draw whose gate the commit left closed.
- `Record` fills the push block, takes indirect counts from the run gate when gated, and calls `RasterProgram::Draw`.

Post Processing's chain builds its effects on the same helpers. Its vignette is the whole port in one function,
`src/Features/PostProcessing/ORG/ORGVignette.cpp`: create the output image, reserve a latch region for the constants, add
one draw that reads the chain's current image and writes the new one, and make it current. Its run's `Commit` writes
the frame's constants into the latch. Nothing in the recording changes per frame.

## 5. Scheduling a pass

### The setup

A feature's graph side is a port: a class deriving from `RenderGraph::Port<T>` (`src/RenderGraph/Port.h`). Its setup is always
the same shape:

```cpp
bool ORGFoo::Setup()
{
	if (!BeginSetup())      // null outside graph mode or once set up; fatal when the graph does not run
		return IsActive();
	auto state = std::make_unique<Impl>();
	// programs, resources, the client
	impl = std::move(state);
	return true;
}
```

`ORGLightCulling::Setup` (`src/Features/LightLimitFix/ORGLightCulling.cpp`) is a full one: it queues its programs, makes its run gate, latch and
buffers, declares its client, and publishes the buffers other epochs read.

### The client

Register a client with `RenderGraph::Frame::DeclareClient` (`src/RenderGraph/Frame/Declare.h`). It is the one way to register.
It takes the client id, its dependencies (`Frame::DependsOn(Frame::Vars::DisplaySize(), setting, ...)`), a key function and a make
function:

- The key is what the registration depends on: settings and frame variables. Return `std::nullopt` for no client (the feature is
  off). An equal key does nothing. A new key registers the client again at the next revision, and the revision waits for the
  stage builds that hold it. Never put a per-frame value in a key, nor weather, location or time of day ("Conditions" below).
- The make fills a `FrameAnchors::ClientDesc` (`src/RenderGraph/FrameAnchors.h`).

`ClientDesc`'s main fields:

| Field                | What it does                                                                                                  |
| -------------------- | ------------------------------------------------------------------------------------------------------------- |
| `id`                 | `"cs.<feature>"`. It must appear in a step of the recipe table, or registration is a recipe mismatch.         |
| `passes`             | `PassDesc`s: `name`, `anchor`, `order`, `kind` (`Compute`, `Copy`, `Render`), `queue`, `make`, `atExecution`. |
| `registerResources`  | registers the client's resources with the graph at each build.                                                |
| `commit`             | render owner, each run, before submission: writes the run's latches, opens gates.                             |
| `gates`              | the client's run gates, closed at each run before any commit.                                                 |
| `executed`           | after the stage with what this tap committed was submitted. The signal that work reached the GPU.             |
| `tapped`             | at the tap, right after the commit. Only tells a caller that its run reached the client.                      |
| `active`, `declared` | whether the client works this run, or this frame. Off: its passes record only barriers.                       |
| `sharedConstants`    | the stage copies CS's FrameBuffer, SharedData, FeatureData and Permutation into graph buffers.                |

### Where it runs and in what order

1. **The anchor.** `PassDesc::anchor` names the hook. render-graph.md, "Frame anchors", lists every anchor and its hook.
2. **The recipe.** Add the client id to that anchor's step in `RecipeTable.h`. For example, the pre-main stage's `Prepass` step
   holds `"cs.llf.light-culling"` beside the other Prepass clients. A step holds at most `kMaxNames` clients; raise the constant when
   one is full.
3. **The order.** Passes that touch the same resource keep their authored order, which is the anchor's steps in recipe order,
   then each step's passes by `order`. `order` only decides between passes with no resource dependency. Independent passes may
   run in any order, so never rely on `order` for correctness.
4. **Conditions.** Choose by what changes, and how often:

    | What changes | Where it goes |
    |---|---|
    | A value, every frame | The latch |
    | Whether a pass has work, with the run or with the game world (weather, location, combat) | A run gate. If memory matters, the texture also exists only while it is needed (`Frame::ExistsWhen`) |
    | Whether the whole client takes part in a frame | `declared` (read at frame start from settings and scene state) |
    | Which passes or shaders there are, when the user changes a setting | The client's key |

    - A gated dispatch or draw reads its group or vertex counts from the gate, so a closed gate does no work and the kept recording
      stays valid (`RenderGraph::RunGate`, `src/RenderGraph/RunGate.h`).
    - Work that must happen once (a reset, a first fill, a capture) is a gate entry the commit opens while a `Frame::OneShot`
      (`src/RenderGraph/Frame/OneShot.h`) is due. The request completes when the stage is submitted, so a dropped frame leaves it
      due, and it is due again when the texture it wrote is replaced. It is never a pass that leaves the graph.
    - A new key builds the graphs again off the render thread, often several of them, since they share memory for transients. The old
      graphs draw until the new ones are ready, so a client needs no transition code of its own, and its change shows a few frames
      late. When game state may do this is rule 18 in [engine-rules.md](./engine-rules.md).

DCLF's passes are `Api::PassDef`s scheduled by its own table (`Schedule/Frame.cpp`). The rules about declarations, recording and
threads are the same.

## 6. Recording: ahead, at execution, and on workers

A pass is recorded in one of two ways.

**Ahead (the default).** The stage's recording is made when its revision is prepared, off the render thread, and submitted again
every frame. `Record` runs once per revision, not per frame. It is recorded again when:

- the graph is built again (a client registered, a resource added or replaced, a shader reload);
- a new revision names a new version of a resource the pass declares;
- the pass's `Revision` words change.

**At execution** (`PassDesc::atExecution`, `PassBuilder::RecordAtExecution()`). The pass is recorded after the run's commit, at
each submission, with the frame data it was prepared with. Use it when the commands depend on the run beyond a latch: a draw
list whose length varies, an ImGui frame, a movie's tiles. `SkipsAtExecution` lets such a pass record nothing on a run that has
no work. `kRecordKeyedBySkip` and `RecordKeyAtExecution` let the graph keep the list while the answers stay the same.

**On a late recording worker.** In native mode, late batches are recorded on worker threads. A pass opts in with
`static constexpr bool kRecordOnWorker = true;` (or `static bool RecordOnWorker()`). Its `Record` may then read only `Run()`,
its bindings and frame data, and state that stays unchanged until the next frame begins. A pass whose inputs a commit started
but may not have finished (culls on a pool) declares `WhenRecordable` and opens it when they are in. A late batch recorded
anywhere else stops the game unless `CS_ORG_LATE_RECORD_STRICT=0`, so every late pass must opt in.

What any `Record` must not do:

- read engine memory, D3D11 objects, settings, `globals::` or anything the render thread changes;
- wait for anything;
- allocate graph resources or build programs.

Something `Record` binds that the graph does not own (a staging buffer, a kept descriptor) stays alive through
`a_recording.Retain(owner)` until the recording's GPU work retires. A recording may also carry graph-wide values through
recording tags (`org::RenderGraph::SetRecordingTag`, `RecordingContext::Tag`, `extern/OpenRenderGraph/include/Render/RecordingTags.h`).

## 7. Per-frame values

A kept recording points at memory whose contents the commit writes each run:

- **Latches** (`org::LatchBlock`, made with `RenderGraph::MakeLatch`). A small host-visible region per run. The commit writes
  values with `latch->WriteValue(run, offset, value)` or `Write`. `Record` finds the region with `latch->At(a_recording.Run())`
  and passes its descriptor and offset to the shader. Matrices, counts and stamps go here. A large block that a hot shader reads many
  times binds the region's constant view instead (`Bind::Constants`, [shader-workflow.md](./shader-workflow.md#dual-target-shaders-d3d11-and-org)).
- **Run gates** (`RenderGraph::RunGate::Create(name, entries)`). Indirect dispatch or draw counts per entry. The commit opens
  entries with `OpenDispatch` or `OpenDraw`; a closed entry runs zero groups.
- **Run slots** (`org::RunSlots<T>`). An immutable CPU object per run: the commit calls `Store(run, value)`, and a pass recorded
  at execution calls `Take(a_recording.Run())`. For data too large or too irregular for a latch.
- **Staging** (`RenderGraph::AcquireStaging`, `src/RenderGraph/FrameStaging.h`). A chunk of the frame arena for per-run uploads.
- **Shared constants.** Set `ClientDesc::sharedConstants`, declare them with `SharedConstants::Declare` and push
  `SharedConstants::Index` (`src/RenderGraph/SharedConstants.h`).

One writer per run: the commit, on the render owner. Read a setting there with `.Adopted()`, the value of the frame being drawn. Take the run inside the commit (`RenderGraph::RunGate::Current()`), and
never keep it to write later. `ORG_LATCH_OWNER_CHECK` reports a write from the wrong thread.

### Game data for a pass

The render side never reads engine memory, so a pass that needs the weather, the player or the time gets it from the frame snapshot. The
game thread copies the values into a block once per update, and every render of that snapshot reads the same block.

1. Add an id to `Snapshot::BlockId` (`src/Snapshot/FrameSnapshot.h`).
2. Declare the block: plain values, no engine pointers.

   ```cpp
   struct Block
   {
   	static constexpr Snapshot::BlockId kId = Snapshot::BlockId::MyFeature;
   	float cloudiness = 0.0f;
   	bool operator==(const Block&) const = default;
   };
   ```

3. Register a capture in `PostPostLoad`, and read the engine in it through `CS_ENGINE_READ`. It runs on the game thread.

   ```cpp
   void MyFeature::PostPostLoad() { Snapshot::RegisterCapture(&MyFeature::Capture); }

   void MyFeature::Capture(Snapshot::Builder& a_builder)
   {
   	Block block{};
   	if (const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky))
   		block.cloudiness = GetCloudiness(*sky);
   	a_builder.Set(std::move(block));
   }
   ```

4. Read it in the client's `commit` and write it to the latch. It is null before the first capture.

   ```cpp
   const Block* block = Snapshot::CurrentBlock<Block>();
   latch->WriteValue(RenderGraph::RunGate::Current(), 0, Constants{ .cloudiness = block ? block->cloudiness : 0.0f });
   ```

A render can repeat a snapshot or skip one. An animation that follows game time uses `GameStep()`, not a count of renders
([render-thread.md](./render-thread.md), rules 7 to 9). `src/Features/AtmosphericOptics.cpp` is a complete example.

## 8. Resources

### Graph resources

`src/RenderGraph/GraphResources.h` has graph twins of `Buffer.h`'s wrappers: `Texture2D`, `Texture3D`, `StructuredBuffer` and
`Buffer`. Each owns an ORG resource named `"Feature::Name"`. The client registers it in `registerResources` (`twin.Register(graph)`)
and passes declare `twin.Graph()`. Every twin states its lifetime:

| `Lifetime`   | Contents                                                      | Aliased              |
| ------------ | ------------------------------------------------------------- | -------------------- |
| `Transient`  | written before any read, every frame; read only in that frame | yes, unless exported |
| `History`    | read in a later frame (ping-pong, accumulation)               | never                |
| `Persistent` | written once, or on a settings change                         | never                |

- A transient's first use in a frame must be a write. Reading it before writing reads another resource's memory.
- `Options::d3d11` exports D3D11 views for readers that are not ported. An exported resource is never aliased.
- A twin keeps its size for life. A resource whose size follows a variable is declared: `Frame::DeclareTexture2D` or
  `Frame::DeclareBuffer`. A new size is then a new version of the same slot, made off the render thread and adopted with its
  revision. Passes declare the slot (`Versioned()`, or `BufferVersions()` for a buffer), so a new version needs no build.
- A slot can have its next size before the pass's client is registered for it, so a draw takes its render area from the bound
  version: `AnchorPasses::Draw` without a viewport, or `FrameAnchors::Texture::PreparedSize` in `Prepare`. A render area past an
  attachment is clipped and logged by the Vulkan backend, which fails a cs-test run.
- `Options::birth` says what a new version holds before its first writer (`Frame::Birth::Zero()`). A history is born zeroed; use
  that instead of a clear pass.

### Imports

- Engine targets: `FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGET::kMAIN))`, or `Depth(...)`, `Cubemap(...)`.
- Any other D3D11 texture: `FrameAnchors::ImportTexture("cs.d3d11.<name>", { .texture, .srv, .uav, .rtv })`. Import inside a
  declared client's key or make, never mid-frame.
- A texture a D3D11 feature produces can be read untracked through `DCLF::GpuTextures::ResolveBinding(srv)`. Retain the binding in
  the recording. It returns a `Util::Resolved` (`src/Utils/Resolved.h`): take the binding with `Take` and look at the outcome. Leave the
  draw out while it `Waits`, and use `OrNull` where an empty slot or a texture that can never be read should read zero. Never keep a
  result (a bake, a cached copy) that was drawn while a texture was waited for.

### Across epochs

A client's resources are registered with its stage's graph only. To let a pass in another epoch read one, publish it at setup:
`PublishedResources::Publish(id, twin)` (`src/RenderGraph/PublishedResources.h`). Only a resource the graph never aliases can be
published. A reader in an epoch earlier in the frame than the writer reads the previous frame's contents. Publish
an id once, before the first graph is built: a new id later, or another resource under the same id, is fatal. When its size follows a
setting, publish a declared texture, whose new versions need no build. An id that is off is one texel, never gone.

## 9. Shaders and programs

- **Building.** Programs are built by the program service (`src/RenderGraph/ProgramService.h`), never on the render thread. A fixed
  program is queued at setup: `RenderGraph::Programs::Queue(owner, ComputeProgram::Desc{...})` returns a `Fixed<ComputeProgram>`;
  a pass reads it with `.Get()`. A program keyed on settings or frame variables is declared with `Frame::DeclareProgram` or
  `Frame::ProgramSet`, and its build gates the next revision. A failed build is fatal.
- **Kinds.** `ComputeProgram` and `RasterProgram` (OMS, `extern/ORGModuleServices/include/ORGModuleServices/Programs/`). A raster
  program is a fullscreen triangle by default; `RasterProgram::DrawDesc` sets targets, depth, viewport, scissor, constants and
  indirect counts.
- **Bindings.** Shaders are bindless. A CS shader lists its resources with `Common/OrgResources.hlsli`, which compiles to registers
  under FXC and to push-block handles under DXC. On the C++ side a struct mirrors the push block
  (`ShaderBindings::Handle` per resource, then the constants), and `Record` fills each handle with `a_recording.Index(token)`.
  `ShaderBindings::Words<Block>()` checks the 32-word limit at compile time. Samplers come from `ShaderBindings::CreateSampler`
  at setup.
- **Hot reload.** Programs register with the pipeline registry, so a shader edit reaches live pipelines without a restart
  ([dclf-hot-reload.md](./dclf-hot-reload.md)). A pass's `Revision` holds its program's address, so a new program records again.

How to write the shaders themselves, and the rules per GPU generation, are in shader-workflow.md and shader-rules.md.

## 10. Barriers inside a pass

A pass that works in substeps may synchronize them itself, on resources it declared:

- `a_recording.UavBarrier()` between two dispatches that write and then read the same UAV. Dynamic Cubemaps does this between its
  mip dispatches (`src/Features/DynamicCubemaps/ORGDynamicCubemaps.cpp`).
- `a_recording.BufferBarriers({ tokens }, before, after)` for declared buffers.
- A raw `Commands().Barriers(...)` with `PassBuilder::InternalTransition` when the pass moves a resource between access kinds. The
  Bink pass copies each chunk of a movie into its atlas and then draws from it. It declares the atlas a shader resource, moves it
  to a copy destination and back between chunks, and declares the copy-destination exit state
  (`src/EnginePorts/Bink/BinkGraph.cpp`).

Keep these barriers inside the pass and leave every resource in its declared exit state. A barrier that orders this pass
against another pass is the graph's job.

## 11. Readback

`org::RunReadback` (`extern/OpenRenderGraph/include/Render/RunReadback.h`) copies small results to the host. Its copies belong to the
kept recording, and the CPU reads a region when the same slot runs again, some frames later. Nothing waits. Each result carries a
stamp naming the run that wrote it: compare it before trusting the value. Never add a map or a flush that waits for the GPU.
Histogram Auto Exposure is a complete example (below).

## 12. Drawing scene objects for a set of view bits

DCLF keeps one scene that every view draws from. Each object carries view bits (`kViewMain`, `kViewReflection`, ...). A pass that
wants "every object in these view bits, from these cameras" registers a view set instead of writing its own culling and draw loop.
[view-sets.md](./view-sets.md) is the reference; the contract is `src/SceneRenderer/Api/Views.h`.

- At install, `InstallContext::RegisterView(Api::ViewContribution)` returns the set's `Api::ViewSetId`. The contribution's
  `shape` gives the name, graph prefix, view bits and face count; `pipelines` is the rule that picks each slot's descriptors (or
  none); `targetImport` says where the faces draw (an imported colour target, the main depth, `Owned` colour and depth arrays Core makes, or an `OwnedDepth` depth-only array).
- A set with no `phase` only queries existing view bits. Only a set that takes work away from the engine takes a phase.
- Each frame the feature's view work fills one `Draws::ViewFace` per face: the camera, and a `cull` shape
  (`org::cpu::CullShape`, with planes, a sphere and a least projected size). It then submits the set's epoch.
- The shape's `pipeline` (`Api::ViewPipeline`) says how the faces cull (none, frustum, or two-pass against each face's depth
  pyramid, rebuilt each frame and retested) and draw (an own or main depth stage, and colour or none). Core derives the set's
  stages from it, and makes a two-pass set's pyramid in its pyramid store.
- The schedule names the set in an epoch row with `.viewSet`, usually hosted by an existing epoch, whose pass list names the
  stages' keys (`Api::ViewPipelineStages`), such as `"<epoch>/view.build-draws"` and `"<epoch>/view.faces"`. The install checks
  that each stage is named once and in order.
- A pass that adds its own clears or draws records a face's buckets with OMS's `org::services::RecordBuckets`.

A new view should query existing view bits rather than add one. GI probes, for example, would read `kViewMain | kViewReflection`
and pick their material through the pipeline rule.

## 13. Debugging

- **Validation.** `native-vulkan+core-validation` in cs-test runs Vulkan's core validation; `CS_ORG_NATIVE_VALIDATION` turns on
  BasicRHI's validation in a hand-run game.
- **Missing declarations.** `CS_ORG_SHUFFLE_PASSES=<seed>` runs unordered passes in a shuffled order. A picture that changes with
  the seed means some pass uses something it does not declare. The `undeclared access` warnings in `CommunityShaders.log` name
  raw descriptor indices no pass declared.
- **The schedule.** The schedule window and the `graph-trace` step show each epoch's passes, barriers and waits
  ([render-graph-schedule.md](./render-graph-schedule.md)).
- **Intermediate targets.** A cs-test `shot` with `@<target>` captures a target mid-frame. A diagnostic
  capture has pictures of what every pass of one frame wrote, transients too (`tools/capture/capture.py contents <zip> <pass> --pictures <dir>`).
- **RenderDoc.** A `call` step with `arg = "renderdoc.capture"`. Resource and pass names come from rule 5.
- **Timing.** `CS_GPU_TIMERS=graph` times every pass from the graph's own queries. Tracy zones (`ZoneScopedN("CS.<area>.<step>")`)
  mark CPU work on the render thread; the stage code uses them.
- **Latches.** `ORG_LATCH_OWNER_CHECK=1` or higher reports latch writes from the wrong thread.

debugging.md picks the tool for each symptom.

## 14. Worked examples

### A compute pass with UAVs: Light Limit Fix's culling

`src/Features/LightLimitFix/ORGLightCulling.cpp`

- **Resources.** The lights buffer is a persistent twin of fixed size. The cluster buffers are declared on the render size
  (`DeclareClusterBuffer`), so a new resolution or upscaler quality is a new version. Passes declare their slots (`SlotOf`).
- **Passes.** `BuildClustersPass` declares two UAVs and records one gated dispatch. `CullLightsPass` reads the
  clusters and lights as shader resources and writes three UAVs. The graph places the UAV-to-SRV barrier on the clusters between
  them. Neither pass has a barrier of its own. Their `Revision` is the program's address: grid sizes and matrices are in the latch,
  and group counts are in the gate.
- **Record** fills the push block with `a_recording.Index(token)` per view and dispatches through the gate.
- **The client** (`MakeCullingClient`). Three passes at `Prepass` with rising order keys. `registerResources` registers every buffer. The
  `commit` writes the run's latch and opens both gate entries with this run's group counts.
- **Setup.** `DeclareClient` with an empty key, since the culling always runs. The buffers other epochs read are
  published by id.

### A pass that reads a previous frame's result: Histogram Auto Exposure

`src/Features/PostProcessing/ORG/ORGHistogramAutoExposure.cpp`

- **History buffers.** The histogram and the adaptation value are declared with `Lifetime::History`: each frame's
  adaptation reads the value the last frame left, so the graph never aliases them.
- **Passes.** Three dispatches: a gated reset, the histogram (reads the scene, writes the histogram) and the average
  (moves the adaptation on from the histogram and the value the last frame left). A readback copy of the histogram sits before
  the average, which clears it, and one of the adaptation after it.
- **First frame.** The buffers' first fill is a `Frame::OneShot`: the commit opens the reset gate and takes the request, which
  completes once a run with the reset was submitted. A shader reload restarts the adaptation through a second one. No frame
  counting.
- **Readback.** Results arrive some frames later and are taken without waiting.
- **Publishing.** The adaptation and the constants are published for later passes in the chain.

### A fullscreen post pass: Vignette

Section 4 above: `src/Features/PostProcessing/ORG/ORGVignette.cpp` on top of `FullscreenPass` in `src/RenderGraph/AnchorPasses.cpp`.

## 15. Checklist for a new pass

- [ ] Every resource the pass touches is declared with the right access, and named `"Feature::Name"`.
- [ ] `Revision` covers everything `Record` depends on beyond its bindings and run.
- [ ] `Record` reads only its arguments and `Run()`. A late pass sets `kRecordOnWorker`.
- [ ] Per-frame values are in a latch, a gate or a run slot, written by the commit.
- [ ] The client id is in the recipe table's step for its anchor.
- [ ] Settings reach the pass through the client's key or a declared program, validated when loaded.
- [ ] Transient resources are written before they are read each frame; anything read next frame is `History`.
- [ ] No barrier orders this pass against another. Any in-pass barrier leaves the declared exit state.
- [ ] A shuffled run (`CS_ORG_SHUFFLE_PASSES`) and a validation run (`core-validation`) are clean.
