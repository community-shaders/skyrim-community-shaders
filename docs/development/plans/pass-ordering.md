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

## Steps left

1. **Re-ordering by level.** A pass's level is the longest chain of dependencies before it. Passes run by level, then by kind, then as authored. Order is decided
   before transient memory is placed, and a move that grows the memory too much is refused. Off until the shuffle check is clean.
2. **Split barriers.** Decided after step 1 is measured.

Grouped submissions, read and wait groups, the passes that keep their order and the shuffle check are in place. They are described in
[render-graph-schedule.md](../render-graph-schedule.md#how-the-order-and-the-barriers-are-made).

## Rules

- No rule knows a pass by name or a host by name.
- The order depends on the compiled structure only, never on the frame, so recorded command lists stay valid.
- A pass skipped at run time keeps its place. Its barriers move to the next pass of its list that runs, which is still right inside a wait group.
- No new locks on the render or main thread.

## Memory

An earlier pass makes its outputs live longer, so they share less memory. The compiler has to order first, then place transients, then keep that order.
