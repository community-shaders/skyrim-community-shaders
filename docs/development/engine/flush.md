# P5.13 The flush and the shader binds

The engine's state flush and its shader binds ([engine-d3d11-surface.md](../engine-d3d11-surface.md)). Code:
`src/RenderGraph/Engine/Flush/`. RE done in Ghidra on 2026-11-11, SE 1.5.97 and AE 1.6.1170; AE 1.7.104 is not checked.

## The four functions (RE)

The plan listed SE IDs only. The AE IDs were found from the call sites in `BSShader::BeginTechnique` (SE 101341, AE 108328) and
checked by decompiling both: each AE function is the same code as its SE twin.

| Function | SE | AE | CPU side | D3D11 side |
| --- | --- | --- | --- | --- |
| `BSGraphics::SetDirtyStates(bool isCompute)` | 75580 / 0x140d705b0 | 77386 / 0x140e4b5b0 | see below | see below |
| `Renderer::SetShader(Renderer*, VertexShader*)` | 75550 / 0x140d6f9b0 | 77351 / 0x140e4a6b0 | `RSS.flags \|= 0x400`, `RSS.currentVertexShader (+0x348) = vs` | `VSSetShader(vs->shader, 0, 0)`, a tail jump |
| `Renderer::SetPixelShader(Renderer*, PixelShader*)` | 75555 / 0x140d6fd60 | 77356 / 0x140e4aa60 | `RSS.currentPixelShader (+0x350) = ps` | `PSSetShader(ps ? ps->shader : null, 0, 0)`, a tail jump |
| `Renderer::DispatchCSShader(Renderer*, ComputeShader*, x, y, z)` | 75532 / 0x140d6ef90 | 77329 / 0x140e49cb0 | `SetDirtyStates(true)` | `CSSetShader(cs+0x60)`, `CSSetConstantBuffers(0, 1, &computeCB)` (SE 0x143027e80, AE 0x143288780), `Dispatch(x, y, z)`, a tail jump |

Callers (Ghidra cross references, both runtimes):

- `SetShader` and `SetPixelShader` have two code callers each: `BeginTechnique` (SE +0xC3/+0xD7 and a second `SetPixelShader`
  at SE +0xE2; AE +0xD5/+0xEB) and `BSMovie::DrawTiles` (SE 87907 +0xB7/+0xC7, AE 90279 +0xB6/+0xC6, the Bink tiles). CS
  already replaces the `BeginTechnique` calls with its own thunks (Hooks.cpp), which write the same shadow state and bind
  on DXVK's context; those thunks now bind through `Flush::BindVertexShader` / `BindPixelShader`. So the engine function
  is reached from Bink and from SE's second `BeginTechnique` site only. The tripwire's "shader binds (AE 90279)" lines are
  Bink's.
- `DispatchCSShader` has one code caller: `BSComputeShader::Dispatch` (SE 101641 +0x4C, AE 108723 +0x4C), plus a data
  reference. CS detours it twice already (CSShadersSupport in Hooks.cpp, ImageSpace's batch flush).
- R1's "FUN_1410a2370, a tiled texture/screenshot renderer" is `BSMovie::DrawTiles`.

**SetDirtyStates**, both runtimes the same code. What it writes besides D3D11:

| Step | CPU side | D3D11 side |
| --- | --- | --- |
| bit 0x1 | each pending target clear (`setRenderTargetMode[i] == 0`) is issued, then the mode is set to 4; the cube face's likewise (+0x6C); depth modes 0..2 and 6 clear `RendererData+0x22` (read-only depth); a depth clear sets the depth mode to 4 | `ClearRenderTargetView` / `ClearDepthStencilView` (kept: the skeleton's call sites take or forward them), `OMSetRenderTargets` |
| bits 0xC | | `OMSetDepthStencilState(table[depth*0x28 + stencil], ref)` |
| bits 0x1070 | with 0x40: the viewport's Min/MaxDepth reset from the saved pair (RSS +0x5C0/+0x5C4), `MaxDepth -= biasOffset[bias]`, bit 0x2 set | `RSSetState(table[...])` |
| bit 0x2 | | `RSSetViewports(1, &RSS.viewPort)` |
| bit 0x80 | | `OMSetBlendState(table[...], factor, 0xffffffff)` |
| bits 0x300 | | `Map(alphaTestCB, WRITE_DISCARD)`, one float, `Unmap` (kept: a buffer upload, which the constants capture records) |
| bit 0x400 (not with isCompute) | the input layout for `vs->vertexDesc & RSS.vertexDesc`: looked up in the cache, or made with `device->CreateInputLayout` and inserted | `IASetInputLayout` |
| bit 0x800 | | `IASetPrimitiveTopology` |
| last | the flag word set to 0 (or `flags & 0x400` with isCompute); the CS UAV, PS sampler, PS resource, CS sampler and CS resource modified words cleared bit by bit | `CSSetUnorderedAccessViews`, `PSSetSamplers`, `PSSetShaderResources`, `CSSetSamplers`, `CSSetShaderResources`, one slot per bit |

Every draw function (R1) latches `RSS.vertexDesc` and topology, calls `SetDirtyStates(false)`, then binds its index and vertex
buffers and draws with a plain `call` (checked in both runtimes, so the draw's return address is inside the draw function). AE
77275 is SE 75488 with its call to 75489 inlined, so AE has one more draw site.

## In graph mode

The engine's context handle keeps every bind and drops every draw and dispatch. The functions above still run: the shadow state, the
dirty bits and the deferred clears come out as the engine's code leaves them, and the skeleton's call sites take the clears
([skeleton.md](./skeleton.md)). CS draws each pass on the graph instead.

- **The census** (`Flush.cpp`) names each dropped engine draw once per caller chain. With `CS_ORG_ENGINE_DRAW_TAP=1`, and always for
  grass and tree LOD groups, it is an `EngineDraw` tap error. In development builds a game draw outside the engine's draw functions is
  a tap error; `CS_ORG_ENGINE_CENSUS_TAP=0` turns that off.
- **CS's custom shaders** bound in `BSShader::BeginTechnique` go through `Flush::BindVertexShader` / `BindPixelShader`: to the engine's
  context handle in graph mode, to the context in plain D3D11.
- **Readers of the D3D11 state.** CS code that wants what the engine bound reads the shadow state (`RSS.PSTexture[]` +0x140,
  `RSS.renderTargets[]` and the cube target with the renderer's view tables, `RSS.viewPort` +0x70), asks the engine's context
  (`Tripwire::EngineContext`), or reads a published graph resource, never DXVK's context. PS registers from t16 up hold CS's own binds
  (the frame's headers), made on DXVK's context, and can be read there (`Family::ResolveHeader`, DCLF's `BoundPixelBuffer`).

### DXVK's hazard rules

CS's own binds on DXVK's context follow D3D11's hazard rules (`d3d11_context.cpp`): a shader resource bind of a view whose resource is
bound as a render target, depth stencil or OM UAV binds null instead (`TestSrvHazards`), and a target bind unbinds every shader
resource of its resource (`ResolveOmSrvHazards`). The engine's target binds do not reach DXVK, so its targets are whatever a CS pass
left bound. A CS bind of a view of such a stale target is dropped, and a reader of DXVK's bindings reads null. Nothing is skipped and
nothing logs: a CS pass that leaves a target bound has to unbind it.
