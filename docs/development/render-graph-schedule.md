# Render graph schedule

What the persistent render graph executes, explained: each executable (the whole frame, and each epoch's), its batches per queue,
the passes in each batch, each pass's resource accesses and the state changes (barriers) planned before it, and every cross-queue
wait with the scheduling edges that caused it. The data is ORG's `org::ScheduleTrace` (`extern/OpenRenderGraph/include/Render/
RenderGraph/ScheduleTrace.h`). How CS runs the graph is [render-graph.md](./render-graph.md).

The graph traces its schedule only while something asks for it (`RenderGraph::SetScheduleTraceEnabled`). Two things can ask: the
window and the DevBench tool. `src/RenderGraph/ScheduleWindow.cpp` keeps one flag for each and enables tracing while either is set.
The trace is made once per executable when the graph compiles it. While tracing is on, the first frame after a change may not have
a trace yet.

## How the order and the barriers are made

The order, the batches and the barriers depend on the compiled structure only, never on the frame, so recorded command lists stay
valid. No rule knows a pass or a host by name.

-   **Order.** Passes that conflict on a resource always keep their authored order. The others run as authored too, or level by
    level (`PassOrder`, described in ORG's `docs/persistent-epochs.md`): independent passes then wait together, once, and overlap
    on the GPU. CS orders them by level. `CS_ORG_LEVEL_ORDER=0` keeps the authored order, to compare the two.
-   **Read groups.** Reads of a texture in the same layout on one queue do not wait for each other. They share one barrier, which
    names every stage that reads. The same goes for reads of a buffer.
-   **Wait groups.** A wait group is a run of passes in one batch where no pass depends on another. All their barriers are recorded
    together before the first of them, so the GPU waits once. A pass that is skipped at run time gives its barriers to the next pass
    of its list that runs.
-   **No split barriers.** A split barrier lets other work run between its two halves, but here nearly every wait directly follows
    the pass it waits for, so there is nothing to put between them. Waiting for one pass of a group instead of all of it could
    gain a little. It would need events for each recorded list, and the host's estimate of each pass's time.
-   **Submissions.** A submission costs the GPU some time. While the GPU still has work queued, the submission thread keeps tickets
    back and submits them together (`SubmitHold` in ORG). It never waits for a fixed time, and never keeps back work that something
    waits for, such as a present. `CS_ORG_HOLD_SUBMITS=0` turns this off.
-   **Compute queue.** Passes that prefer it run on the graphics queue on AMD cards, where the waits between the queues cost more
    than the overlap gains. `CS_ORG_ASYNC_COMPUTE` sets it for any card.

### Passes that keep their order

A pass can do something its declarations do not show. These passes keep their authored order among themselves, per queue:

-   a pass with external waits;
-   a pass that uses the swap chain;
-   a pass that declares no write, since it must be there for something else;
-   a pass marked `KeepOrder()`. Use it when a pass hands a value to another pass while recording, signals something at submission, or
    uses a resource the graph does not know. Both passes have to be marked. Declare the use instead where you can.

### Finding a missing declaration

`CS_ORG_SHUFFLE_PASSES=<seed>` runs passes that nothing orders in a shuffled order. The same seed always gives the same order. If an
image changes, or synchronization validation reports a hazard, some pass uses something it does not declare. Try a few seeds, and
look at the passes that use the resource in the schedule window. The `undeclared access` warnings in `CommunityShaders.log` name raw
bindless indices that no pass declared.

A resource that no pass writes cannot be read too early, wherever the reader runs, so a read of it needs no declaration. The
warnings still name one such read: the interface movies' dynamic textures, which the engine writes between the graphs.

## The window

Open the Community Shaders menu, go to Drawcall Limit Fix, and click **Render graph schedule** next to **Reload shaders**. The
window is drawn with the menu. Closing it stops its tracing request.

-   **Executable**: the whole frame or one epoch, by label. **Copy as text** copies `ScheduleTraceToText` of the selected
    executable to the clipboard. **Copy all** copies it for every executable.
-   **Lanes**: one lane per queue slot, with the batches in batch order along x. Each batch is a box, and its passes are boxes
    inside it. Arrows go from a producer batch to the consumer batch that waits for it.
    -   Hover a pass to see its queue and preferred queue, its accesses (R/W and resource), and its state changes. Each state
        change shows access, layout and sync as hex before -> after, the subresource range, and the previous pass.
    -   Hover a wait's handle (the dot on the arrow) to see every cause: kind, from pass -> to pass, resource and hazard.
    -   Hover a batch to see its waits and its last-frame submission waits (incoming, uploads or frame values, with timeline and
        value), and whether it has external entry and exit barriers.
    -   Click any of these to pin it in the **Selection** tab.
-   **Resource filter**: highlights the passes that use a resource whose name contains the text (case does not matter). With
    "Filter the causes table" checked, the table lists only the causes on a matching resource.
-   **Waits and causes**: a table with one row for each cause of each wait. Click a row to select the consumer pass.

The UI is ORG's `org::debugui::ShowScheduleInspector` (`DebugUI/ScheduleInspector.h`). It needs only Dear ImGui and is built as
`OpenRenderGraph::ScheduleUI` (`OPENRENDERGRAPH_ENABLE_SCHEDULE_UI`). `cmake/RenderGraph.cmake` turns it on.

## The DevBench tool

The tool is `communityshaders.schedule`, with an `action` argument:

| action    | Result |
| --------- | ------ |
| `enable`  | Starts this tool's tracing request. Returns `{tracing}`. Wait a frame before you read. |
| `disable` | Ends this tool's request. Tracing continues while the window is open. |
| `json`    | Returns the snapshot as `ScheduleTraceToJson` writes it: `{executables, lastSubmission}`. |
| `text`    | Returns `{labels, text}`: `ScheduleTraceToText` of the executable named by `label` (for example `frame` or `epoch 3`). Without `label`, it returns every executable. |

`json` and `text` return an error while nothing has been traced: the tracing is off, the render graph is not running, or no
frame has been traced yet.
