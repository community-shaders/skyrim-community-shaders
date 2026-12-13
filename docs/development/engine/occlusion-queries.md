# Engine occlusion queries on the graph

In the graph modes, the render graph answers both users of the engine's occlusion queries: the sun's glare query and the decal
occlusion test. An ORG pass draws each draw, ORG occlusion queries count it, and the engine's `GetQueryData` answers from that
count. The whole query ring is the graph's. Neither the draws nor their `BeginQuery`, `EndQuery` and `GetData` reach D3D11.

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

**The query mirror** (`src/RenderGraph/Engine/Queries/OcclusionQueries.{h,cpp}`). Graph modes detour `BeginQuery`, `EndQuery`
and `GetQueryData`. A port opens an `OcclusionQueries::Bracket` (a render-thread scope) around the engine call that begins, draws
and ends a query. The first `BeginQuery` inside a bracket takes its ring slot for the graph: that call and its `EndQuery` go
nowhere. Each of these is an
error (`EngineWork`): a query begun outside any bracket, a second query in one bracket, and an `EndQuery` or `GetQueryData` on a
ring query that was never begun.

**The ORG queries.** A `QueryRing` holds `PerRun()` occlusion queries per frame slot and a readback buffer of their counts. The
client's pass resets its frame slot's range, counts each draw with one query, and resolves the range into the readback:

- `RasterProgram::DrawDesc::occlusionPool` / `occlusionIndex`: `Draw` begins the query after `BeginPass` and ends it before
  `EndPass`, so it counts that draw alone and stays inside one render pass (Vulkan requires a query begun in a render pass to
  end in it). `Draw` now returns whether it recorded the draw.
- `QueryRing::Resolve` begins and ends every query of the range no draw began, with nothing inside, so each query is available
  before `vkCmdCopyQueryPoolResults` with `WAIT_BIT` (a reset query that is never begun would hang the GPU there).
- BasicRHI (`org-port/p55-sun-query`, 1a587d8): on Vulkan an occlusion pool's `ResetQueries` is now `vkCmdResetQueryPool`, not
  a host reset. It runs again on every submission of a kept recording. The host reset ran once, at record time, so a replayed
  recording began queries that were never reset. Occlusion queries are begun with `VK_QUERY_CONTROL_PRECISE_BIT` when the device
  enabled `occlusionQueryPrecise` (DXVK enables it for D3D11). D3D12's `OCCLUSION` queries are exact already and need no reset.

**Answering the engine.** The client's commit names the ring slot its run counts (`QueryRing::Commit`), and its executed
callback marks the run submitted with the host's `SubmittedPoint` and `Seals` (`QueryRing::Executed`). `GetQueryData` on a graph
slot:

- answers the count once it is read,
- reads it when the run's GPU point is reached (polling with no wait),
- returns 0xFFFFFFFF (not ready) until then, as D3D11 does,
- in the blocking form, waits for the run's point, but only once the host sealed it (`Seals()` past the run's). Before that the
  work may still sit in DXVK's stream behind the current frame, and the wait would never end. That case answers not-ready and
  is logged once. No engine caller uses the blocking form.

A frame slot's counts are also read at that slot's next commit, since the host has waited for its last work then. A slot whose
draw the graph did not draw (skipped, below) answers its last count at once.

**The sun's draw** (`Features/DrawcallLimitFix/Features/Sky`). The sky family detours the sun's draw (SE 99958 / AE 106604)
in the graph modes. Inside the bracket the engine's code runs unchanged; its SunOcclude pass reaches the families'
DrawTriShape taker, and the sky's capture latches it as it latches a batch's draws (`TryLatchDraw`: the shadow state, the
engine constants, the geometry). The program is `Sky.hlsl` built for ORG with `SKY_ORG_FACES` (one target), keyed by kMAIN's
format and the depth target's. A third client, `cs.sky.sun` at the new `EngineQueries` anchor, has two passes:
`cs.sky.sun.occlusion` (depth kMAIN, the Z-prepass copy at t17) and `cs.sky.sun.occlusion-copy` (depth kPOST_ZPREPASS_COPY,
a null view at t17, as D3D11 unbinds a view of the bound depth target). The run's depth picks the pass that records. The
headers and Cloud Shadows are null views: SunOcclude samples none of them. The draw goes through the client's run gate.

**Skips.** Nothing of the sun's draw reaches D3D11. A draw the graph cannot take
is skipped and its query answers its last count, logged once per reason (`[DCLF] sky: a sun occlusion draw is skipped, its
query answers its last count: ...`). Reasons: a view other than kMAIN with kMAIN's depth or the Z-prepass copy, the graph not
able to draw now (not the render owner, the anchor not in the built graph or its ring full), a draw `TryLatchDraw` refuses
(its own reasons), a pass that draws through another function than DrawTriShape (that one still reaches D3D11, logged), more
or fewer than one draw between the query's begin and end, and a run that was not submitted. A sun query inside a sky batch's
capture (never seen) leaves the engine's call out entirely.

## The decal occlusion test

**RE** (Ghidra 2026-11-12, SE 1.5.97 and AE 1.6.1170; the same layout on both). Main's frame (SE 35556, AE `0x140643c00`) runs,
after `Renderer::Begin` and before `Main::Draw`, the test (SE 35563 / AE 36562) for each decal of BGSDecalManager in state 3. The
test places the camera it is given along the decal (an orthographic frustum the decal's size), sets no colour target and
`kDECAL_OCCLUSION` as the depth target (cleared when the decal's `+0x31` is set), acquires a ring entry into the decal's `+0x38`,
`BeginQuery`, sets the decal manager's accumulator to render mode 0x1B, culls the decal's target (`+0x178`) into it,
`SubmitAccumulator(camera, accumulator, 0)`, `EndQuery`. The decal goes to state 4. Mode 0x1B registers through the main modes'
registration (the per-mode table at AE `0x14332b020`, entry 0x1B is `0x1414b2330`); `BSLightingShaderProperty::GetRenderPasses`
answers mode 0x1B with one BSUtilityShader pass (AE `0x14147bdc0`: the property's Utility flags with bit 19, `DEBUG_COLOR`: a
silhouette).

The read (SE 29262 / AE 30117, from the decal manager's update, AE `0x1401faca0`) polls (`wait` 0, `flush` 0) the decal's query.
Not ready (0xFFFFFFFF) keeps the decal in state 4. A count is stored at `+0x40` and the entry released: a count of 0 drops the decal
(state 7), any other count places it (state 5). Only zero against non-zero matters.

**How it works** (`Features/DrawcallLimitFix/Features/DecalOcclusion`). The family detours the test. Inside a
query bracket (`Bracket(1)`: a skipped test answers 1) the engine's test runs unchanged. Its passes' `SetupGeometry` (a second
BSUtilityShader watcher: `Family::WatchSetupGeometry` now takes up to four per shader type) keeps the pass, and each draw reaches
the family's DrawTriShape taker, which latches the geometry (leased) and the decal camera's view-projection
(`ShadowCameras::CameraMatrices`, SetCameraData's port) times the shape's world, both relative to the camera. The viewport is the
whole target: the shadow state's is still the last target's when the first shape is latched. The test's run goes to the `DecalQueries` anchor, where the `cs.decals.occlusion` pass draws each shape's positions
into `kDECAL_OCCLUSION` (imported) with `RenderGraph/DecalOcclusion.hlsl` (depth test LessEqual and write, both faces, no pixel stage
work), clearing it first when the decal asks. Each draw is counted by its own query (up to 8 a test), and the ring slot
answers their sum (`QueryRing::Commit` with the slot named once per draw; `Harvest` sums a slot's queries). A test whose cull drew
nothing answers 0 at once (`Bracket::Answer`), as D3D11 would.

The engine tests every waiting decal in one frame, and its ring has 64 queries to give. Each test taps the anchor, the tap adds it
to the frame's tests, and one pass draws them all in order (up to 256 draws a frame).

The engine renders the target through the functions it renders the frame with, so the post-resolve's water blend and its kMAIN copy
run in a test too. `DecalOcclusion::InTest` tells them apart from the frame's, and they do nothing there.

**A test inside a test.** The engine calls the test once per decal and never inside another. A plugin's hook could. The inner test
has its own draws, its own bracket and its own count. Both draw into the same depth target, so the outer test's draws so far run
first. On D3D11 the outer query would also count the inner test's samples. Here it counts its own draws only, so an outer test that
draws nothing of its own answers 0 where D3D11 would answer the inner test's count.

**When tests run.** The engine makes `kDECAL_OCCLUSION` and tests decals only with `bDecalOcclusionQuery:Decals` on. It is off by
default. Without the target there is no client, and a test is an error that names the setting.

**Its parts.** The target's format and size come from the engine target set. A part that cannot be made (the hooks, the program, the
depth target, the query ring, the client) stops the game and names it.

**Native mode** runs no test. The game thread accepts each decal that waits for one, as a visible answer would
(`SideEffects.cpp`, `AcceptQueuedDecals`).

**Why its own anchor.** At a shared anchor an inactive client's passes still run in another client's runs. Their recorded query
reset and resolve replay there and write zeros over the counts the inactive client's last run at that lease index left unread. So
the decal tests are not at `EngineQueries`.

**Skips** (logged once each, `[DCLF] decal occlusion: a decal test is skipped, its query answers visible`): the graph not able to
draw now, the anchor not able to run, more than 8 draws, more than 256 in the frame's tests, a shader other than BSUtilityShader, a skinned target (the bones are not
latched), a draw that is not its pass's shape, the geometry refused (`Family::LatchGeometry`), and a run not
submitted. A skipped test answers 1, so the engine places the decal as a visible one. Every DrawTriShape of a test is taken, latched
or dropped, so none reaches D3D11. The one exception: a pass the dispatcher draws through another function than DrawTriShape still
reaches D3D11 (logged once, `that draw reaches D3D11`), and the test is skipped.

**Approximations.** Alpha-tested targets count as solid (no pixel stage), and back faces are drawn, so the counts are not
D3D11's. The engine's read only asks whether there are any.

## Graph rebuilds

The sun's client registers once at CS's setup, with the sky's clients, and joins at the setup's build. The decal client does the
same at its family's setup. Nothing in play registers or imports again. The sun run's depth choice and a decal run's draw count
and clear change the recording (its revision), not the graph.

## Switches and log lines

- The decal family logs `[DCLF] decal occlusion: on`, `the cs.decals.occlusion client is made` and `the first cs.decals.occlusion run
  drawn by the graph`. Its status line counts tests, runs drawn and draws. The sun logs `[ORG] occlusion queries: on`, `cs.sky.sun.queries:
  1 queries a run` and `[DCLF] sky: the first cs.sky.sun run drawn by the graph`.
- `CS_ORG_OCCLUSION_QUERY_LOG=1` in plain D3D11 mode: only the `GetQueryData` detour, which forwards to D3D11 and logs its answers. It
  is the reference for a comparison.
- Both modes log the first 12 answers (`[ORG] occlusion queries: ring slot N read M samples (the graph's count)` or `(D3D11's
  count)`), then a summary per ring slot every 100 answers (`... N reads, samples last, min, max, mean; K not-ready polls`).
- The sky's status line ends with the mirror's counters: answers from the graph, not-ready polls, skips, waits.
