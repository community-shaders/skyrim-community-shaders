# Pass ordering

Work in progress. The render graph (OpenRenderGraph, ORG) runs passes in the order the host declares them. Many passes wait for the one before them, so the GPU
often has no work while a wait drains. This plan lets independent work run in those gaps. What stays true afterwards moves to
[render-graph-schedule.md](../render-graph-schedule.md), and this file goes.

Background: <https://ipotrick.github.io/site/blogs/practical-efficient-rendergraphs/> and
<https://microsoft.github.io/DirectX-Specs/d3d/D3D12EnhancedBarriers.html>.

## What was measured

On an RX 7800 XT, native Vulkan, 1080p. GPU time in ms, for a meadow and a river scene. The numbers come from probes, so they are upper bounds.

| Change | Gain |
| --- | --- |
| Narrower barriers, same order | about 0 |
| Fewer, longer queue submissions | 0.18 / 0.18 |
| No passes on the compute queue | 0.23 / 0.33 |
| Passes as early as their dependencies allow, barriers of independent passes together | 0.28 / 0.38 |
| All of these | 0.48 / 0.63 |

- The frame is one long chain of dependencies. A wait removed between two passes is made for the next pair anyway. Order has to change first.
- A queue submission costs about 22 us of GPU time. A command buffer boundary costs nothing.
- This driver runs real split barriers, but only when both halves are in one submission.

## Steps

Each step works alone.

1. **Group queue submissions.** The submission thread keeps tickets back while the GPU still has enough work queued, and submits them together. It never waits a
   fixed time and never holds a present.
2. **Use the compute queue only where it overlaps.** A pass goes to another queue only when unrelated work can run beside it before its result is needed.
3. **Shared constants get their own buffers per upload point.** Today each stage overwrites the same buffers before every step, so no pass can move across a step.
   One copy pass at the start of the stage writes all points.
4. **Read groups and wait groups.** A wait group is a run of passes in one batch with no dependency between them. Its barriers are recorded together, before its
   first pass. Reads of a texture in the same layout don't depend on each other. The authored order stays.
5. **Ordering constraints and an audit.** Some passes must keep their authored order for reasons the graph can't see. They say so. The audit shuffles
   independent passes by a seed, so a missing declaration shows up as a validation error or a different image.
6. **Re-ordering by level.** A pass's level is the longest chain of dependencies before it. Passes run by level, then by kind, then as authored. Order is decided
   before transient memory is placed, and a move that grows the memory too much is refused. Off until the audit is clean.
7. **Split barriers.** Decided after step 6 is measured.

## Rules

- No rule knows a pass by name or a host by name.
- The order depends on the compiled structure only, never on the frame, so recorded command lists stay valid.
- A pass skipped at run time keeps its place. Its barriers move to the next pass of its list that runs, which is still right inside a wait group.
- No new locks on the render or main thread.

## What keeps its authored order

These keep their order among themselves, and against what they name:

- passes with external waits or signals, submission or completion callbacks, batch isolation, or ownership of a resource shared with another API;
- presentation and swap chain uses;
- a pass that declares no write, since it must have an effect the graph can't see;
- a pass marked `KeepOrder()`: it reads a resource the graph doesn't know, or hands a CPU value to another pass while recording;
- explicit edges and group phases, which are dependencies already.

## Memory

An earlier pass makes its outputs live longer, so they share less memory. The compiler has to order first, then place transients, then keep that order.
