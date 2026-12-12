# Pass ordering

Work in progress. Many passes wait for the one before them, so the GPU often has no work while a wait drains. This plan lets independent work run in those
gaps. What stays true afterwards moves to [render-graph-schedule.md](../render-graph-schedule.md), and this file goes.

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

## Step left

**Split barriers**, if they are worth it. The next section has the numbers. Everything else is in place and described in
[render-graph-schedule.md](../render-graph-schedule.md#how-the-order-and-the-barriers-are-made).

## Split barriers: what they could bring

A barrier makes everything after it wait for everything before it. A split barrier has two halves: the first names the producer, the second makes
the consumer wait. Only that producer is waited for, and work between the halves runs on.

The numbers below come from a model over one recorded frame in level order (212 passes, 8.6 ms of pass time, RX 7800 XT, native Vulkan). The model
gives each pass its measured time and lets passes overlap. No split barrier was run in a frame.

**Which waits remain.** The frame has 122 wait groups. The longest chains of the graphs hold 77 waits:

- 74 of them follow straight after the group their producer runs in. No unrelated pass fits between the two halves.
- 3 have other passes between producer and consumer. Together that is about 3 us of work.

So the usual use of a split barrier, filling the gap with other work, gains nothing here. The order by level has already put that work in the groups.

**What could gain.** A group's wait lasts until its slowest pass is done, also for a consumer that needs a faster one. With split barriers the consumer
of the faster pass could start then. On the longest chains the groups end 0.45 ms later than the producers the chain needs, at 12 waits of more than
5 us:

| Producer the chain waits for | Extra wait, us |
| --- | --- |
| `hzb` | 115 |
| `ssgi.prefilter-depths` | 79 |
| `volumetric-shadows.downsample-mip0` | 75 |
| `shared.upload.0` | 43 |
| `sao.cameraz` | 38 |
| `sao.minify2` | 29 |
| `shared.upload.1` | 19 |
| `tree-lod-cull-phase2` | 16 |
| the other four | 5 to 12 each |

**Bound.** A consumer that starts early shares the GPU with the slower passes, so not all of that is saved. With this in the model the frame goes from
8.66 to 8.36 ms: 0.30 ms. The model has no cost for caches or for the events themselves. Earlier bounds of this kind came true by about half, so
expect 0.1 to 0.15 ms.

**Cost.**

- An event's set, wait and reset cost about 2.1 us of GPU time, a barrier 1.4 to 1.8 us. Only the 12 waits above should be split, not all 122.
- The driver splits only when both halves are in one submission. Across submissions an event is slower than a barrier. The order by level has to keep
  the two passes in one batch, and a graph's submission must not end between them.
- Every recorded list needs events of its own for each frame in flight, and a rule for a skipped producer.
- The compiler needs an estimate of each pass's time to choose the waits. The order depends on the structure only, so the times would have to come from
  the host as fixed hints. A wrong hint costs a little time and breaks nothing.
- The numbers are for one AMD card and driver. Other drivers may treat a split barrier as a full one at the second half.

## Rules

- No rule knows a pass by name or a host by name.
- The order depends on the compiled structure only, never on the frame, so recorded command lists stay valid.
- A pass skipped at run time keeps its place. Its barriers move to the next pass of its list that runs, which is still right inside a wait group.
- No new locks on the render or main thread.
