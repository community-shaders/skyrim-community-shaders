# Engine occlusion queries on the graph

In the graph modes CS draws the sun's occlusion query, the one that thins the glare: an ORG pass draws the sun, an ORG occlusion query
counts it, and the game side writes the sun's results from that count. The engine's query functions are not called. The engine's
other user, the decal occlusion test, does not run.

## The engine's queries (RE, AE 1.6.1170 and SE 1.5.97)

| What | SE ID / address | AE ID / address | Notes |
| --- | --- | --- | --- |
| Occlusion ring | 524740 / 0x143025f60 | 411344 / 0x143286800 | 64 `ID3D11Query*`, made by `Renderer::Init` |
| `AcquireOcclusionQuery` | 75565 / 0x140d70150 | 77366 / 0x140e4ae40 | returns `&ring[next]`, `next = (next + 1) & 0x3f`, counts users up |
| `ReleaseOcclusionQuery` | 75566 / 0x140d70180 | 77367 / 0x140e4ae70 | counts users down; the ring entry is not freed |
| `BeginQuery(renderer, entry)` | 75567 / 0x140d70190 | 77368 / 0x140e4ae80 | `context->Begin(*entry)` |
| `EndQuery(renderer, entry)` | 75568 / 0x140d701b0 | 77369 / 0x140e4aea0 | `context->End(*entry)` |
| `GetQueryData(renderer, entry, wait, flush)` | 75569 / 0x140d701d0 | 77370 / 0x140e4aec0 | reads 8 bytes, returns the low 32 bits. `wait` 0: 0xFFFFFFFF when not ready. `wait` 1: spins with `Sleep(0)` (and always flushes) |
| Sun's query draw `(accumulator, geometry, index, camera)` | 99958 / 0x1412ccad0 | 106604 / 0x1414b4c00 | below |
| `Sun::SubmitOcclusionQuery` | 25799 / 0x1403bbf20 | 26353 / 0x1404155e0 | calls the draw at +0xAD / +0xAF |
| `Sun::UpdateOcclusionQueries` | 99967 / 0x1412cd140 | 106605 / 0x1414b4dc0 | polls (`wait` 0, `flush` 1) the three queries |
| One query's poll | | 106614 / 0x1414b5290 | the same for one index; no direct callers |
| Decal occlusion test | 35563 / 0x1405b29f0 | 36562 / 0x1406458a0 | `BeginQuery`, `SubmitAccumulator(camera, accumulator, 0)` into depth 5 (kDECAL_OCCLUSION), `EndQuery` |
| Decal test's read | 29262 / 0x140450260 | 30117 / 0x1404ac6d0 | polls (`wait` 0, `flush` 0), then releases the entry |

The sun's draw (AE 106604): when the accumulator has no result pending (+0x64 clear) and the index is below 3 with its
pending flag (+0x84 + index * 0x18) clear, it takes the index's query (+0x70 + index * 0x18, acquired once and kept),
`BeginQuery`, `SetCameraData`, makes a BSSkyShader pass of the sun's geometry and draws it through `RenderPassImmediately`,
`EndQuery`, and sets the pending flag. `UpdateOcclusionQueries` then polls each pending query. For a count `n` it stores
`1 - min(n, 1500) * k` at +0x78, the count at +0x7C, and clears the pending flag. When all three answered it keeps the largest
value (1.0 when the smallest count is below 10) at +0x68 for the glare. A query that is not ready keeps its pending flag, and
the next submission waits for it.

The engine calls the sun's draw twice a frame: from `Main::RenderWorld` (index 1, after the world's accumulator, depth kMAIN)
and from AE 107129 (index 2, `_gUnkBSShaderAccumulator`, target kMAIN with the depth target that function set, the Z-prepass
copy). The census saw both: "into kMAIN with DS kMAIN and with kPOST_ZPREPASS_COPY". No caller uses the blocking form.

## How it works

**The slot** (`src/RenderGraph/Engine/Queries/OcclusionQueries.{h,cpp}`). The sun's query has a slot of CS's own (`kSunSlot`). The
render side opens a `Bracket` for it, tagged with the snapshot it draws for, commits its run's query to it and closes it. The game side
takes the answer once (`Take`), when that run's GPU work is done. Nothing waits: until then the slot is pending. Only the engine's
query index 1 (from `Main::RenderWorld`) is drawn.

**The ORG queries.** A `QueryRing` holds `PerRun()` occlusion queries per run lease index and a readback buffer of their counts. The
client's pass resets its range, counts each draw with one query, and resolves the range into the readback:

- `RasterProgram::DrawDesc::occlusionPool` / `occlusionIndex`: `Draw` begins the query after `BeginPass` and ends it before
  `EndPass`, so it counts that draw alone and stays inside one render pass (Vulkan requires a query begun in a render pass to
  end in it). `Draw` returns whether it recorded the draw.
- `QueryRing::Resolve` begins and ends every query of the range no draw began, with nothing inside, so each query is available
  before `vkCmdCopyQueryPoolResults` with `WAIT_BIT` (a reset query that is never begun would hang the GPU there).
- On Vulkan an occlusion pool's `ResetQueries` is `vkCmdResetQueryPool`, not a host reset: it runs again on every submission of a kept
  recording, where a host reset at record time would leave a replayed recording's queries unreset. Occlusion queries are begun with
  `VK_QUERY_CONTROL_PRECISE_BIT` when the device enabled `occlusionQueryPrecise` (DXVK enables it for D3D11). D3D12's `OCCLUSION`
  queries are exact already and need no reset.

**The sun's draw** (`Features/DrawcallLimitFix/Features/Sky`). At the driver's point where the engine submits the query,
`SubmitSunQuery` computes the SunOcclude draw from the sun the game half took (`Native::BuildSun`, `TicketPart` sun). The program is
`Sky.hlsl` built for ORG with `SKY_ORG_FACES` (one target), keyed by kMAIN's format and the depth target's. The `cs.sky.sun` client at
the `EngineQueries` anchor draws it against kMAIN's depth, with the Z-prepass copy at t17. The headers and Cloud Shadows are null views:
SunOcclude samples none of them.

**The answer** (`SunQuery.cpp`). The game side writes what `Sun::UpdateOcclusionQueries` would: the visibility, the count and the
pending flags of the accumulator's query entries, from the slot's count. A count is read when the run's GPU point is reached, or at the
next commit of its lease index.

**Skips.** A draw that cannot be computed or run is skipped, and the slot keeps its last answer, logged once per reason
(`[DCLF] sky: a sun occlusion draw is skipped, its query answers its last count: ...`).

## Decals

The engine tests a decal's visibility with a query only with `bDecalOcclusionQuery:Decals` on, which is off by default. Neither graph mode
runs the test: the game thread accepts each decal that waits for one, as a visible answer would (`SideEffects.cpp`,
`AcceptQueuedDecals`).

**The engine's test** (SE 1.5.97 and AE 1.6.1170, the same layout on both). Main's frame (SE 35556, AE `0x140643c00`) runs, after
`Renderer::Begin` and before `Main::Draw`, the test (SE 35563 / AE 36562) for each decal of BGSDecalManager in state 3. It places the
camera it is given along the decal (an orthographic frustum the decal's size), sets no colour target and `kDECAL_OCCLUSION` as the depth
target (cleared when the decal's `+0x31` is set), acquires a ring entry into the decal's `+0x38`, `BeginQuery`, sets the decal
manager's accumulator to render mode 0x1B, culls the decal's target (`+0x178`) into it, `SubmitAccumulator(camera, accumulator, 0)`,
`EndQuery`. The decal goes to state 4. The read (SE 29262 / AE 30117, from the decal manager's update, AE `0x1401faca0`) polls the
query. Not ready (0xFFFFFFFF) keeps the decal in state 4. A count of 0 drops the decal (state 7), any other places it (state 5).

## Graph rebuilds

The sun's client registers once at CS's setup, with the sky's clients. Nothing in play registers or imports again.

## Log lines

`[ORG] occlusion queries: on`, `cs.sky.sun.queries: 1 queries a run`, `[DCLF] sky: the first cs.sky.sun run drawn by the graph`,
`[DCLF] sky: the first sun occlusion answer reached the game side: ...`, then how many snapshots late the answers are, every 1000.
