# Diagnostic capture: a frame capture in ORG, sections registered in CS

One capture should hold what is needed to diagnose a rendering problem: what the frame did, what each pass produced, and the game and
scene data it came from. Today that is one DCLF session that knows every subsystem. This plan splits it into three parts:

1.  **Frame capture (ORG and BasicRHI).** Passes, commands, resources and reduced contents of one frame, for any ORG host.
2.  **Capture session (CS).** A small core that owns the lifecycle and the zip. Subsystems and features register sections.
3.  **Reader (`tools/`).** Joins the two offline and traces a pixel or a resource back to where it went wrong.

Nothing the capture records now is lost. Section 6 says where each part goes.

The design comes from reading the code. Costs are not measured, and the steps say where they have to be.

## 1. Goals and limits

**Goals**

-   Follow a wrong pixel to its object, draw and pass, then to the pass or data source where the fault entered.
-   Show the frame **as the player had it**, including recordings made long before the capture.
-   Add a section without editing the capture core.
-   Cost close to nothing while no capture runs, in Release too.
-   Say in the manifest what was skipped, dropped or failed, and why.

**Not in scope**

-   Replaying a whole frame. RenderDoc and vendor tools do that.
-   Contents of acceleration structures and material textures. The capture keeps their identity, sizes and resident mips.
-   Frame capture under plain D3D11 or DXVK. The session and its existing sections keep working there until those modes are removed.

## 2. What exists

| Piece | What it gives | What it lacks |
|---|---|---|
| `Diagnostics/Capture/` | The session, window, manifest and zip | `Session` has fields per subsystem. Start, end, finish and cancel each name every section |
| ORG `ScheduleTrace` | Passes, accesses, state changes, waits and causes, as JSON | Backing handles, versions, placement |
| ORG `PassNotes`, BasicRHI `rhi::notes` | Commands of each pass while it is recorded | Vulkan only, one observer. No draws, pipelines, indirect buffers or barriers. Secondaries recorded on other threads are missed |
| `RenderGraph/PassSizes` | Keeps those notes for kept recordings, always on | Filed by pass name under a mutex, repeated commands removed: it cannot say which recording ran |
| `rhi::submittrace` | Submissions, lists, waits, signals, GPU times | Vulkan only. Its log grows behind a mutex, so it suits an armed capture, not an always-on one |
| `LatchBlock::VisitStableRuns` | The written bytes of per-run values | |
| `RenderGraph/ScreenTaps` | Pictures of textures at a pass | Adds graph passes, which can change aliasing and batching. DCLF's own graphs take none |
| `ReplayCapture` | Copies inside kept recordings, markers that say which ran, a descriptor walk | D3D12 and three DCLF passes only |
| `SceneRenderer/Observe/Hooks.h` | Lock-free observers, one flag test when idle | Nothing: keep it |

## 3. Frame capture

Passes are recorded once and submitted for many frames. On the captured frame most of them record nothing, and recording them again can
cure the fault, for example when a recording holds an old render size. So the capture has two stages, always in this order.

### Stage A: as played

Nothing is rebuilt or recorded again.

-   **Command log.** `rhi::notes` covers the commands listed below, on Vulkan and D3D12. `PassNotes` takes several observers, registered
    before the graphs run and read-only after. ORG keeps the finished log **on the recording it describes** (`OwnedRecordingList`, and the
    kept lists of late batches), so its lifetime is the recording's and no lock or name lookup is needed.
    -   Work: draw, indexed draw, dispatch, mesh dispatch, ray dispatch, clears, copies, acceleration structure builds.
    -   Indirect work: argument and count buffers with offsets, the maximum count, the signature.
    -   State: pipeline, layout, push constants, viewports, scissors, render targets, vertex and index buffers.
    -   Barriers, from ORG's own barrier recording and from passes.
    -   Secondaries: each has its own log with a serial. The parent notes the serial it executes.
    -   A log has a size limit. Past it, commands are counted by kind and the log is marked cut.
-   **When it is on.** Always for kept recordings, if the measured cost allows it (step 2). Recordings made for one run are logged only while
    a capture is armed.
-   **Submission log.** Every submission of the frame in order: epoch, run, copy, the serial of each recording, which passes were skipped,
    waits and signals. It covers graph tickets, entry barriers, uploads and `ExternalClient` work.
-   **Schedule.** `TraceSelectedSchedule` for each epoch that ran, with each resource's object id, version, backing, heap placement and alias pool.
-   **Values.** The written bytes of latch blocks, run gates and pushed descriptor indices, by run. They are read after the run's write window closes and
    before its region is reused.
-   **Descriptors.** Slot to resource, view and version, copied when the frame is captured, because slots are reused. BasicRHI answers for a
    slot on both backends. Vulkan keeps a shadow copy already but does not tell SRV from UAV. D3D12 keeps one only while its capture tables are on.
-   **Pipelines.** Label, stages, a hash per shader and fixed-function state, kept when a pipeline is made. The shader store's name joins the hash to
    `stages.csv`.
-   **Work outside the graph.** DCLF's direct sites, vendor SDKs and native-handle users report a named opaque event with the resources they touch,
    so a gap in the frame is visible.

### Stage B: contents

ORG records the selected epochs again with copies in them, runs them for one frame, then goes back to recordings without them.
`SetRecordingTimestamps` already switches recordings this way: a build input, built off the frame, attached when ready.

-   **Where.** In `RecordOwnedRecordingCommands`, between a pass's `Record` and its after-barriers. The resource is then in the pass's exit state,
    which the compiled structure holds (`memcheck::AnnotateBatch` reads it the same way). Transition, copy, transition back.
-   **Why not graph passes.** A declared read lengthens a transient's life and changes what shares its memory, which can hide the fault.
    A copy inside the list leaves the schedule and the placement alone.
-   **Which copy ran.** A kept recording repeats its copies each time it runs. Each published copy writes its own destination and a marker with
    its run. The reader of the results takes the armed run's and reads it only after that run is done on the GPU. Nothing waits: the
    capture polls each Present.
-   **Skipped passes** take no copy and are listed as skipped.

| Contents | Default |
|---|---|
| Each texture a pass writes | Reduced picture on a 480 x 270 grid, with minimum, maximum and NaN/Inf counts |
| Indirect arguments and counts | In full |
| GPU-written buffers | In full up to a size limit, else the first part and a hash |
| Named textures: the composite's inputs, depth, normals, motion vectors, the final image | In full, within the budget |
| Acceleration structures, material textures, geometry pools | Not taken. The mesh section reads the meshes it needs |

A reduced picture at 8 bytes a texel is about 1 MB. A full RGBA16F texture is about 29 MB at 1440p and 66 MB at 4K. So the plan of copies is
made before arming, from the schedule and a budget, and the manifest lists what did not fit.

**A against B.** The reader compares the two command logs, pass by pass. A pass whose commands differ, apart from values that change every
frame, had a stale recording. A fault that shows in the final image of A and not of B points the same way.

**Open questions for the prototype (step 3)**

-   Whether a dispatch for the reduced picture may sit between two pass bodies, or whether a pass relies on state left by the one before it.
    If it may not, copy to a scratch texture there and reduce at the end of the list.
-   Whether the build with copies keeps the same placement. If not, stage B has to record without a build.
-   Copy queues cannot dispatch, and barriers of skipped passes are folded into later ones. Both need their own case.

### API

In ORG, without CS types:

```cpp
namespace org::capture {
    struct Request {
        std::vector<uint32_t> epochs;          // empty: every epoch the frame runs
        bool contents = true;                  // stage B after stage A
        uint64_t deviceBytes = 0, hostBytes = 0;
        std::function<Policy(const WriteInfo&)> policy;  // reduced, full or none, for each write
    };
    // Host's thread. None of them waits.
    bool Begin(GraphHost&, Request, std::string& refused);
    State Poll(GraphHost&);
    std::shared_ptr<const FrameRecord> Take(GraphHost&);
    void Cancel(GraphHost&);
    // Any thread: writes the frame/ folder from the immutable record.
    void Write(const FrameRecord&, const std::filesystem::path&, WriteResult&);
}
```

If stage B's build fails, the capture drops it, keeps stage A and notes the error. The game goes on, as with `ScreenTaps::Drop` now.

## 4. Capture session

The core lives in `src/Diagnostics/Capture/`, outside DCLF. It includes no feature, no DCLF header and nothing of the game, so it can move to
ORGModuleServices if another host wants it. `tools/layer-rules.txt` gets a layer for it that every other layer may include.

It owns the phases, the order of sections, deadlines, size limits, the manifest, redaction, packaging, cancelling, and the shared keys.

```cpp
namespace Diagnostics::Capture {
    enum class Stage { AsPlayed, Contents, Window, Finish };

    struct Section {
        std::string_view name;              // folder or file, and the manifest's key
        Stage stage;
        Perturbs perturbs = Perturbs::No;   // changes the frame while it runs
        std::uint64_t maxBytes = 0;
        std::chrono::milliseconds deadline{ 3000 };
    };

    class Contributor {
    public:
        virtual ~Contributor() = default;
        virtual std::string Unavailable() const { return {}; }  // why it is skipped
        virtual void Begin(Context&) {}
        virtual bool Poll(Context&) { return true; }            // each Present, true once done
        virtual void End(Context&) {}
        virtual void Cancel() {}
        virtual void Write(Writer&) = 0;                        // worker
    };

    void Register(Section, std::unique_ptr<Contributor>);
}
```

**Rules**

-   Contributors register at install. The registry is read-only after that, as in `Observe/Hooks.h`.
-   `Begin`, `Poll`, `End` and `Cancel` run on the render thread and never wait. `Write` runs on the packaging worker and reads only what the contributor
    already took. It reads no engine memory.
-   Work for another thread goes through `Context::RunOn(Thread, ...)` (game thread, scene lane, streaming worker). The core counts the answers and
    notes the ones that miss the deadline.
-   A section that perturbs the frame runs alone, after stage A. The window starts when none is left.
-   A failing section is noted and the others go on.
-   `Cancel` leaves nothing armed. The core calls it for every section that began.

**Helpers**, so most sections are a function and a name:

| Helper | For | Used by |
|---|---|---|
| `RegisterSnapshot(name, thread, fn)` | A value or text at the window's start, end or both | Memory, settings, fades, audits |
| `RegisterRecorder<T>` | Rows recorded over the window | Motion, late look, water, portal history |
| `RegisterRing<T>` | An always-on ring, cut to the capture's range | Culling, geometry moves, size history |
| `RegisterFrameColumns` | Columns of `frames.csv` | DCLF, streaming, simulation lane |

**Features.** Their graph textures come with the frame capture under their graph names, and their settings with `settings.json`. A feature adds a
snapshot only for CPU state that explains its decisions: why it was off, the mode it chose, history resets, the inputs of its constants.

**Shared keys.** Every row or file names the render frame, snapshot id, epoch and run where it has them, and a QPC time. `Context` hands them out.

**The anchor frame.** Stage B's armed frame is the anchor. The screenshot, the object picture, the scene tables, the camera and the poses
are taken for it, so one pixel can be followed through all of them.

**Sections the renderer feeds directly.** `SceneRenderer/Gpu` calls `PoseCapture::Recording()` today. That becomes an event in `Observe/`, so the renderer
does not name the capture.

## 5. The zip and the reader

`frame/` is new:

| File | Contents |
|---|---|
| `frame.json` | Format version, backend, keys of both stages, budget, what was dropped |
| `submissions.jsonl` | The submission log, in order |
| `recordings.jsonl` | Each recording once: its passes and commands, when it was made and for which sizes |
| `schedule/<epoch>.json` | The schedule trace |
| `resources.jsonl` | Resources, versions, backings and placement |
| `descriptors.csv`, `pipelines.jsonl` | Slots, and pipelines with shader hashes |
| `values.bin`, `values.jsonl` | Latch bytes and their index |
| `contents/`, `contents.jsonl` | Pictures and buffers, with pass, resource, version, region and statistics |
| `b/` | Stage B's own submissions and recordings, for the comparison |

Files that scripts read keep their names and formats: `poses/poses.bin`, `mesh/`, `shadows/`, `pipelines.csv`, `stages.csv` and `logs/CommunityShaders.log`. The zip becomes
`CS-Capture-<time>.zip`. `collect.py`, `capturecutout.py` and `capturedrawn.py` learn the new name in the same change and keep accepting the old one.

`tools/capture/` holds the reader, in Python with no build step:

| Command | Answer |
|---|---|
| `summary <zip>` | Skipped sections, NaN/Inf writes, stale recordings, wrong-size passes, late or failed parts |
| `passes`, `pass <name>` | The frame in order; one pass with its commands, inputs, outputs, constants and pipeline |
| `resource <name>` | Every version: writer, readers, picture, statistics, what shared its memory |
| `trace <resource> <x> <y>` | The writers of that texel backwards, with its value at each, down to CPU data |
| `pixel <x> <y>` | Object, mesh, draw and material from the object picture, then `trace` |
| `diff <zip> <zip>` | Two captures, or stage A against B: passes, commands, constants, statistics |

`trace` follows declared accesses, so it gives candidates and not proof. It says when a value comes from a reduced picture, and it stops at opaque events.

## 6. Where the current parts go

| Now | Becomes |
|---|---|
| Session, packaging, log tee, redaction | The core |
| Environment, features, settings, load order, location, modules, logs, telemetry, memory, address space, VRAM, driver files, streaming, frame and pass timings, AMD panel, `ui/`, `late-look/`, `motion/` | General CS sections, logic unchanged |
| `mesh/`, `poses/`, `portals/`, `cull/`, `water/`, `shadows/`, fades, growth, `drawn-audit.txt`, pass statistics, `compat.txt` | DCLF sections, logic unchanged |
| `screen/` findings and edge search | A section over the frame record |
| `ScreenTaps`, `PassSizes` | Deleted once `screen/` reads the frame record |
| `ReplayCapture` | Deleted once stage B covers its passes on D3D12 and Vulkan |
| `WaitForGpu`, `ReadBuffer` of the mesh check, borrowed by water | One polled readback helper |
| `GpuFrameTimer`, D3D11 staging readbacks and queries | Not ported. They go with D3D11 |

The parity checks and periodic reports are not captures. They stay as they are, and reach the zip through the log.

## 7. Problems a button misses

-   **One-frame faults.** Always-on rings of fixed size: submissions, graph builds and attaches, long frames, size and mode changes, skipped
    epochs. The submission ring keeps recording serials and no commands, and is not `submittrace`'s log. A capture then reaches back before the click.
-   **Crashes, hangs and lost devices.** At the next start the core looks for the last session's crash dump, hang report, device fault and
    ledger report. If there is one, the menu offers to package it with that session's logs as a capture. Nothing new runs inside a crash handler.

## 8. Steps

Each step lands by itself and leaves the capture working.

### Step 0: land the open work

The uncommitted `screen/surface` pictures touch the files step 1 moves. Commit them first.

### Step 1: the core and the registry

-   Build the core, move the general sections, then DCLF's. Make `PoseCapture` listen to an event.
-   Move the button to a general menu page. DCLF's page keeps a link. Translation keys follow.

**Done when:**

-   Captures before and after, in native Vulkan and with DCLF off, have the same files, manifest keys and column headers.
-   The core includes nothing of DCLF, and `Session` has no field for a subsystem.
-   Cancelling in every phase leaves nothing armed.
-   A test contributor that throws, one that never finishes and one over its size limit are each noted, and the zip is still written.

### Step 2: stage A and the reader

-   BasicRHI: the notes on both backends, slot and pipeline queries.
-   ORG: several observers, logs on recordings, the submission log, `org::capture` without contents.
-   CS: the `frame/` section, opaque events for direct sites and vendor SDKs, `tools/capture/` without `trace` and `pixel`.

**Measure:** recording time per pass, log memory after a tour of cells, and frame time, with the log on and off, on the same build and scene.

**Done when:**

-   Both backends give the same passes and the same work commands for the same scene, apart from known differences, which are listed.
-   Every submission of the frame is in the log or is an opaque event.
-   A pass made to keep an old size on purpose is found by `summary`.
-   The log's cost for kept recordings is within the noise of the frame-time runs. If it is not, reduce it to work commands, pipelines and sizes before
    considering a switch.

### Step 3: stage B prototype

One kept DCLF epoch and one CS stage with aliased transients, on Vulkan and D3D12. Answer the open questions of section 3.

**Done when:**

-   Copies of aliased transients match a RenderDoc capture of the same pass (on D3D12, or on Vulkan where RenderDoc allows the mode).
-   Validation is clean, and placement and batches are the same with and without copies.
-   Device memory and the length of the disturbance are measured on an 8 GB card.

If placement can't be kept, or validation can't be made clean, stop here and rethink. Steps 1 and 2 stand without it.

### Step 4: stage B, the anchor frame, and the deletions

-   All epochs, the copy policy and budget, late batches, compute and copy queues.
-   Screenshot, object picture, scene tables and poses on the anchor frame. The mesh check polls and no longer waits for the GPU.
-   The reader's `trace` and `pixel`.
-   `screen/` reads the frame record. Delete `ScreenTaps`, `PassSizes` and `ReplayCapture`.

**Done when:**

-   A fault put into one pass's output on purpose (a NaN, a wrong constant) is reached by `trace` from the final image.
-   `pixel` names the right object for a pixel of the screenshot.
-   The screen, mesh, water and surface capture configs of `tools/cs-test` still find what they found before.
-   An 8 GB card completes a capture within the budget, and the manifest lists what was dropped.

### Step 5: feature state, rings and recovery

-   Snapshots for SSGI, upscaling, frame generation, SkySync, terrain, post processing and the simulation lane.
-   The rings and the recovery of section 7.
-   The feature template shows how to register a snapshot.

**Done when:** a forced crash and a forced hang each give a package at the next start, and a capture taken after a forced graph rebuild shows it in the ring.

### Later, if it proves useful

Running one compute or fullscreen pass again offline, from a capture that has its inputs in full.

## 9. Risks

| Risk | Answer |
|---|---|
| The always-on log costs too much where DCLF records many draws on the CPU | Measured in step 2. The log has a size limit, and one-run recordings are left out |
| Stage B hides the fault | Stage A comes first and is never disturbed. The two are compared |
| Stage B leaves a resource in the wrong state | Validation runs on both backends in steps 3 and 4 |
| Out of video memory on small cards | Copies are planned against a budget before anything is allocated |
| Private data in the zip | Redaction stays in the core and covers every text file a section writes. Screenshots and load order are named in the button's tooltip, as now |
| Two systems for a long time | Step 4 deletes the old paths in the step that replaces them |

## 10. When it is done

Move the zip's description from `dclf-validation.md` to a reference page for the capture, with how to register a section and how to use the
reader. Update `debugging.md` and the player's guide, then delete this plan.
