# Shader rules for the native path

Rules for writing HLSL that runs on Community Shaders' native path: DXC to SPIR-V for Vulkan and to DXIL for D3D12, bindless
resources, on every GPU generation CS supports. Each rule comes from a defect or a measured cost on real hardware. Each one says
what to do, why (the hardware or driver behaviour, and which GPUs), how to comply, and how to check.

This is the companion to [org-passes.md](./org-passes.md), which covers writing and scheduling ORG passes: the pass API, async
record, and synchronisation between passes. For building, deploying and verifying shaders, see
[shader-workflow.md](./shader-workflow.md). For finding a defect in a run, see [debugging.md](./debugging.md).

The short list:

1. Never guard an early exit with an `||` of equality tests. Write one unsigned compare or a select.
2. Take derivatives before you branch. Store from a pixel stage through a descriptor every lane shares.
3. Declare `[earlydepthstencil]` on a pixel stage that writes memory or reads the heap, unless it may drop fragments while the
   pipeline writes depth, or it writes `SV_Depth`.
4. Read constants through bound constant buffers where you can. Bindless constant reads cost registers on NVIDIA Pascal and
   Maxwell, and vector loads on AMD.
5. Mark a descriptor index `NonUniformResourceIndex` only when it can really differ across a wave. Keep every index inside the
   heap, even behind a branch.
6. Never read what no pass wrote: rows past a dispatch's edge, latch blocks, null descriptors, `groupshared`.
7. Never assume a wave size. Bound every loop over a wave's lanes.
8. Make a depth prepass and its colour pass compute position to the bit. Clamp floats before converting them to integers.
9. Do not index a `static` array with a value the compiler cannot fold. It goes to scratch memory on AMD.
10. Write bindings once, the D3D12 way. BasicRHI rewrites the SPIR-V for each Vulkan binding model; never place bindings by
    hand for one backend.

## Early exits: the AMD RDNA2 equality miscompile

**Rule.** Never write an early `return`, `continue`, `break` or `discard` guarded by an `||` of equality tests. The same goes for
the De Morgan form, an `&&` of inequality tests around an exit. The rule and its forbidden shapes are in
[AGENTS.md](../../AGENTS.md) ("Shader Rule: No Equality-`||` Guards").

**Why.** AMD's Windows shader compiler for RDNA2 (seen on the RX 6600) miscompiles this shape. Past the guard it takes the
equality as true and folds the value to the constant. A null-ref guard then makes every load read heap slot 0. A sentinel guard
makes every lane read the sentinel's address. It has broken DCLF's portal programs, its texture transforms twice and its fade
write-back. From outside it looks like bad data or a missing barrier, so it is easy to misdiagnose.

**How.**

```hlsl
// Forbidden: past the guard, `program` is read as kPortalNoProgram.
if (program == kPortalNoProgram || program >= count) return;

// One unsigned relational compare (kPortalNoProgram is 0xFFFFFFFF, so it is >= count too).
if (program >= count) return;

// Two refs: the minimum is 0 when either is.
if (min(a.x, b.x) == 0u) return;

// Or compute the work's size with a select and run no exit at all.
const uint n = (a != 0u && b != 0u) ? count : 0u;
for (uint i = 0; i < n; ++i) { ... }
```

A loop that waits on a wave-level exit gets the same care: give it a bound, and make its exit one compare
(`package/Shaders/Effect.hlsl`, `DCLF_KEYED_DRAWS`' loop in `package/Shaders/Lighting.hlsl`).

Where the uniform form of an algorithm is safe and the short-circuit form is not, select it for AMD with `CS_GPU_AMD`. The render
graph's program service defines it for every ORG program on an AMD adapter (`src/RenderGraph/ProgramService.cpp`).
`features/Drawcall Limit Fix/Shaders/DrawcallLimitFix/PortalPrograms.hlsli` uses it to run the portal programs' uniform scan.

**What was measured.** On an RDNA2 GPU with driver 26.11.2, the failing form was narrower than the rule. A value is compared for
equality with a constant as the first test of an `||`, DXC emits that test directly as the branch, and the value is used again
past the exit. The exit is not needed: an `if`/`else` body and a `?:` failed too. An equality test after a relational one, a
comparison with a variable, `&&`, and a bitwise `|` of the tests came out right there. That is one driver version, so write shaders
by the rule, not by this list.

**Check.** `shader-check` (`tools/shader-check`) finds the measured form in SPIR-V, and stores through a non-uniform descriptor in
pixel stages (below). A finding means the code is risky for the driver's compiler. It does not prove a wrong result.

- Development builds check every SPIR-V module the render graph compiles or reads from the shader store: Dev-Fast, Debug, and the
  lab's optimized `build/Opt` (the CMake option `CS_SHADER_CHECK`). An error stops the game and names the shader, its entry point
  and the line. Other builds do not contain the check.
- `tools/check-dual-target-shaders.py` runs it when it is built, and says so when it is not.
- To allow a line, write the reason on it or on the line above: `// shader-check: allow equality-guard: <reason>`, or
  `// shader-check: allow nonuniform-store: <reason>`.
- It reads only SPIR-V. A run on D3D12 compiles DXIL and checks nothing, so check with a Vulkan run or the script. Whether AMD's
  D3D12 driver fails on the same form was not measured, so the rule holds there too. D3D11 (FXC) shaders are not checked either.

Rewrite any guard of the rule's shape you find when you edit a shader, also where the tool says nothing. To confirm a suspected case, run on the RX 6600 with
`BASICRHI_VK_DUMP_ISA=<folder>`. Each pipeline's ISA is written there, named after the pipeline. Look for a constant where a loaded
value should be, for example a descriptor load from heap offset `null` (slot 0).

## Helper lanes and derivatives

### Take derivatives before branching

**Rule.** Compute `ddx`/`ddy`, and any sample with an implicit level of detail, in uniform control flow, before a branch or a loop
whose condition can differ between the four lanes of a quad. Inside such a branch, sample with `SampleGrad` or `SampleLevel` from
derivatives taken outside it.

**Why.** Derivatives come from the quad's four lanes. In divergent control flow some of those lanes are not running, and the
result is undefined on every API and every vendor.

**How.**

```hlsl
const float2 dx = ddx(uv), dy = ddy(uv);
if (DCLFTextureFeedbackPixel(pixel))          // differs per pixel
	DCLFReportTexture(feedback, slot, dx, dy);  // uses the derivatives taken above
```

`package/Shaders/Common/DCLFTextureFeedback.hlsli` states this for its callers.

**Check.** DXC warns about some cases (gradient operations in varying flow control). Treat that warning as an error.

### Store through a shared descriptor: the GCN helper-lane loop

**Rule.** In a pixel stage, a store, atomic or other write through a buffer that every lane shares goes through a descriptor
indexed by a uniform value. With device refs, that is `DeviceStoreUniform` (`package/Shaders/Common/DeviceRef.hlsli`), not
`DeviceStore`. A write meant only for real pixels also tests `!IsHelperLane()`.

**Why.** A write through a descriptor whose index is non-uniform becomes a loop over the lanes' distinct descriptors. AMD's GCN
Vulkan driver (Vega and older) builds that loop so that it never ends when its first lane is a helper lane that its
`HelperInvocation` test misses. With early depth testing a quad member that failed the depth test still has raster coverage, so
this happens in practice. The GPU hangs and the device is lost.

**How.**

```hlsl
// The buffer is the frame's (TextureFeedback::Ref), so every lane's ref names it.
if ((held >> 16) != epoch || packed < held)
	DeviceStoreUniform(uint, word, packed);   // indexed by WaveReadLaneFirst, no loop
```

`DCLFTextureFeedbackPixel` also excludes helper lanes (`package/Shaders/Common/DCLFTextureFeedback.hlsli`). When each lane
really writes a different buffer, keep the write out of pixel stages, or make sure the stage has no early depth test.

**Check.** `shader-check` reports these stores ("Early exits" above): an error with early depth tests, a warning without. On a
GPU, the sign is a device loss on GCN shortly after a pixel stage gained a store or `[earlydepthstencil]`. The dumped ISA shows a
`readfirstlane` loop around the store.

## Early depth and stencil

**Rule.** Declare `[earlydepthstencil]` on a pixel stage that writes memory (UAV stores, atomics, device-ref stores) or reads the
bindless heap, whenever early tests give the same result as late ones. Do not declare it when:

- the stage may drop fragments (`discard`, `clip`, alpha to coverage) and the pipeline writes depth or stencil; or
- the stage writes `SV_Depth`, which the early test ignores.

Those stages keep the late test, and their pipelines should write as little depth as they can.

**Why.** A driver must test depth after a stage that may write memory, unless the stage asks for early tests, because a late
rejection must not undo the write. That stage then shades every occluded fragment. AMD's Vulkan driver goes further: it treats a
stage that only reads the bindless heap as one that writes memory, and tests it after shading too. Explicit
`[earlydepthstencil]` is the only way to keep early tests there, and the RX 7000 and 9000 series need it. Without it, DCLF's
colour passes, which test EQUAL against a Z-prepass, shaded all their overdraw.

Early tests write depth and stencil before the stage runs. A fragment the stage then discards keeps what they wrote, which is why
the two exceptions exist.

**How.** DCLF's colour builds test EQUAL against the prepass and write no depth, so early tests are always safe for them:

```hlsl
#if DCLF_EARLY_DEPTH
[earlydepthstencil]
#endif
PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
```

(`DCLF_EARLY_DEPTH` in `package/Shaders/Lighting.hlsl`; grass and water do the same.) A pipeline that writes depth and may discard gets a
`DCLF_LATE_DEPTH` build instead (`src/SceneRenderer/Gpu/Pipelines/ShaderPrograms.h`). Shadow pipelines whose fragment stage
discards or writes depth or memory are drawn in a class of their own, after the others
(`src/SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h`).

**Check.** The pipeline census checks every SPIR-V fragment stage against its pipeline's depth state
(`extern/ORGModuleServices/src/PipelineCensus.cpp`). A diagnostic capture writes `pipelines.csv`, `stages.csv` and the
findings. `late-depth` and `no-early-tests` mean a stage is missing the attribute. `early-depth-write` and `early-depth-export`
mean it has the attribute where it is unsafe. To see the cost, compare a pass's GPU time with the attribute on and off on an AMD
card.

## Constant data

### Prefer bound constant buffers

**Rule.** Read a pass's constants, and the shared blocks (FrameBuffer, SharedData, FeatureData, Permutation), through the
mechanisms that ORG can bind as real constant buffers: the `SHARED` entry and `ORG_SHARED_CONSTANTS`, and the push block's
constant buffer entries ([shader-workflow.md](./shader-workflow.md#dual-target-shaders-d3d11-and-org)). Keep the number of
constant buffers one stage reads small: well under 15.

**Why.**

- **NVIDIA Pascal and Maxwell (GTX 10 and 900 series).** A bound constant buffer's values are free operands. A value read
  through a heap-indexed constant buffer costs a register each (`package/Shaders/Common/NamespacedCBuffer.hlsli`). When a
  path lost its bound constant buffers, pixel cost about doubled.
- **Vulkan on those cards** has no mutable descriptors, so BasicRHI uses its descriptor-sets model. Heap CBVs become storage
  buffers there (`extern/BasicRHI/rhi_vulkan.cpp`). Push-block constant buffers are bound as real uniform buffers through
  push descriptors, up to the device's per-stage limit (`VkInitBoundUniforms` in `extern/BasicRHI/rhi_vulkan.cpp`). That limit is 15 on Pascal and
  Maxwell. ORG builds for such a device define `ORG_BOUND_PUSH_TABLES` (`src/RenderGraph/ProgramService.cpp`).
- **AMD.** Values load through the scalar unit only from push constants and from descriptors indexed by a uniform value. Loads
  through a buffer address are always vector loads. On D3D12, heap CBVs are read with vector loads too.

**How.** For data that cannot be a bound constant buffer, such as per-draw rows, a measurement on Pascal ranked the heap forms
`StructuredBuffer<float4>` first, then `ConstantBuffer<T>` from the heap, with `ByteAddressBuffer` well behind. Read a row once
into locals, not field by field at each use. A latched block that a hot loop reads goes through the latch's constant view
(`Bind::Constants`), not a raw load.

Keep push blocks small. BasicRHI pushes a prefix of the push data. The rest spills to a scratch page that shaders read from
memory (`VkFlushPendingPushData` in `extern/BasicRHI/rhi_vulkan.cpp`).

**Check.** On a Pascal or Maxwell card, the log says `bound uniform buffers on` (bound) or names heap storage buffers (not bound).
For cost, compare the pass on that card with the constants moved, in the same scene.

### Read indexed rows through a function, not a static array

**Rule.** Do not copy rows or matrices into a `static` array and then index it with a value the compiler cannot fold: a loop
counter it does not unroll, a per-thread cascade, a per-vertex index. Read the row from its buffer at the index instead.

**Why.** AMD's compiler keeps such an array in scratch memory, written and read per lane. In SSR's downsample this cost about
4 ms on a Radeon 780M iGPU (272 bytes of scratch per pixel). DXIL builds on AMD's D3D12 compiler showed the same for static
array copies.

**How.**

```hlsl
// Scratch on AMD when a loop picks the index:
//   static float4 OffsetsAndWeights[16] = ORG_ENGINE_ROWS16(...);
// A function that reads the row at the index:
float4 GetOffsetAndWeight(uint index) { return OrgEngineRow(PerGeometryAt, 1 + index); }
```

See `package/Shaders/Common/OrgEngineConstants.hlsli`, `package/Shaders/ISDownsample.hlsl`,
`package/Shaders/ISVolumetricLightingGenerateCS.hlsl` and `package/Shaders/Effect.hlsl`. An array whose indices are all
constants is fine.

**Check.** Offline: RGA on the dumped module for an RDNA target (`-c gfx1032`, `-c gfx1103`) reports scratch size. In game: the
pipeline's statistics in `BASICRHI_VK_DUMP_ISA` output.

## Descriptor indexing

### NonUniformResourceIndex only where it is needed

**Rule.** Mark a heap index `NonUniformResourceIndex` when lanes of one wave can carry different values. Leave it off, or read the
index through `WaveReadLaneFirst`, when the value is uniform: one draw's, one pass's, one dispatch's.

**Why.** Without the mark, a non-uniform index is undefined behaviour: on most hardware a wave reads every lane's resource
through the first lane's descriptor. With the mark, AMD's Vulkan and D3D12 compilers wrap the access in a loop over the wave's
distinct indices (`package/Shaders/Lighting.hlsl`, `package/Shaders/Common/DeviceRef.hlsli`). A terrain stage has
hundreds of such reads. Marks on reads that were in fact uniform made DCLF's colour pass nearly twice as slow on AMD's D3D12
driver. On NVIDIA the mark costs nothing measurable.

Waves can mix draws. DCLF's plain GPU-driven draws pack quads of several draws into one wave, so their material indices are
non-uniform. A quad's four lanes are always one primitive's, so derivatives still hold.

**How.**

```hlsl
// Per-lane (a wave may hold several draws):
Texture2D t = ResourceDescriptorHeap[NonUniformResourceIndex(index)];
// Uniform (pushed, or read from something every lane shares):
ByteAddressBuffer b = DeviceRefUniformBuffer(ref);
```

DCLF chooses per build: `DCLF_ROW_INDEX` (`package/Shaders/Common/DCLFObjects.hlsli`) and `DEVICE_REF_ASSUME_UNIFORM`
(`src/SceneRenderer/Gpu/Pipelines/ShaderPrograms.cpp`). `DCLF_KEYED_DRAWS` shades one draw of the wave at a time so that its
indices are uniform. AMD and Intel GPUs get it on Vulkan.

**Check.** The ISA shows a `readfirstlane` loop around each marked read. A pass far slower on AMD than on NVIDIA at the same
resolution is the usual sign.

### Keep every index inside the heap

**Rule.** Clamp a heap index into the heap even when a branch guards its use.

**Why.** The compiler may load the descriptor before the branch. An index of `0xFFFFFFFF` (a `+1` scheme's empty value, minus 1)
then reads past the heap. On AMD that is a page fault and a lost device, with normal frames right up to it.

**How.**

```hlsl
// 0 means "no texture"; the slot is the value minus 1.
uint HeapIndex(uint index) { return max(Descriptor(index), 1u) - 1u; }
```

(`package/Shaders/Common/LandscapeSeams.hlsli`.)

**Check.** `rx6600-sweep` moves the camera to provoke device losses on the RX 6600. A loss that stops when one draw family is
skipped points at that family's indices.

### Null descriptors

**Rule.** A buffer read that may have nothing to read takes a null buffer view, not a null texture view. Test a device ref with
`DeviceRefIsNull` before loading through it.

**Why.** A null texture descriptor read as a buffer does not return zero on every GPU. RDNA is one that does not
(`src/EnginePorts/Textures/GpuTextures.h`). Nothing makes a load through a null device ref safe
(`package/Shaders/Common/DeviceRef.hlsli`).

**Check.** `native-census` stops the game on raw bindless indices or buffer refs that no pass declared. Declare accesses as
[org-passes.md](./org-passes.md) describes.

### Heap size

D3D12 refuses a shader-visible heap of more than 1,000,000 descriptors (`src/RenderGraph/Native/D3D12Device.cpp`). BasicRHI's buffer view refs take slots from the same heap. Allocate views through
ORG and BasicRHI; never assume a fixed heap layout in a shader.

## Reads of unwritten data

**Rule.** A shader reads only texels and bytes that some pass wrote this frame, or that the resource promises.

- A dispatch rounded up to its group size has lanes past the frame. Clamp reads to the frame and drop stores outside it.
- A transcribed shader that relies on D3D's out-of-bounds rules uses `ORG_LOAD_OR_ZERO` and `ORG_STORE_INSIDE`
  (`package/Shaders/Common/OrgTexelBounds.hlsli`).
- A latch block names what a run reads where nothing was written: `Unwritten::Zero` (the default, cleared before each
  submission) or `Unwritten::Keep` (the last values written) (`extern/OpenRenderGraph/include/Render/LatchBlock.h`).
- `groupshared` memory starts undefined. Write it before a barrier and read it after.

**Why.** D3D11 reads 0 outside a texture and drops a store there; Vulkan promises neither. The render graph aliases transient
memory, so a texel no pass wrote holds another pass's data. The result changes with the memory layout: in one case SSGI's
prefilter read 8 rows past a half-resolution frame and showed Volumetric Lighting's data as green streaks
(`features/Screen Space GI/Shaders/ScreenSpaceGI/prefilterRadiance.cs.hlsl`). Layout-shifting bisects mislead, because each
layout puts different stale bytes there.

**How.**

```hlsl
// The dispatch is rounded up to 16 pixels; the radiance pass wrote only the frame.
const uint2 readCoord = min(pixCoord, max(uint2(OUT_FRAME_DIM), 2) - 2);
```

Do not ask the translator or the driver to zero `groupshared` for you. A driver that zero-fills it may do so from one lane per
wave. On AMD that made blurs several times slower on the translated path.

**Check.** Compare dispatch sizes and read footprints at the real internal resolution, with upscaling on (the `[Upscaling]`
internal resolution line). `ORG_RELOCATION_POISON=1` and `BASICRHI_VK_VIEW_REF_POISON=1` turn late reads of freed memory into
visible faults ([debugging.md](./debugging.md#crashes-hangs-and-lost-devices)).

## Waves

**Rule.** Never assume a wave size. Ask with `WaveGetLaneCount()` when it matters, and bound every loop over a wave's lanes by
the largest size, 64.

**Why.** The size differs by vendor, by API and by pipeline:

- NVIDIA runs waves of 32.
- AMD runs pixel stages in waves of 64 by default. DCLF asks for 32 for its large lighting stages, which branch a lot and run
  faster that way (`preferredWaveSize` in `src/SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h`). A driver may change the size when register use
  changes, and a stage that tips into waves of 64 can get much slower.
- Intel GPUs use other sizes again.

A loop that waits for every lane to take its turn ("waterfall") never ends if its exit is miscompiled or a lane never matches.

**How.** Bound the loop and give its last pass a fallback, as `package/Shaders/Effect.hlsl` does:

```hlsl
[loop] for (uint pass = 0; pass < 64; ++pass) {
	const uint first = WaveReadLaneFirst(value);
	[branch] if (min(first ^ value, 63u - pass) == 0u) {  // one compare: this lane's turn, or the last pass
		Work(pass == 63u ? value : first);
		break;
	}
}
```

Use `WaveReadLaneFirst` on a value you know is uniform, so the compiler can keep it in a scalar register. It does not make a value
uniform, and on AMD it did not help where the rest of the shader stayed per lane.

**Check.** Run on NVIDIA and on AMD. The executable statistics in `BASICRHI_VK_DUMP_ISA` output give each AMD pipeline's wave size
and register count.

## Vertex stages: keep the position load unconditional

**Rule.** Load the vertex position unconditionally. Do not select between loads, or guard the position's load, in the vertex
stage.

**Why.** AMD's driver culls back-facing, tiny and off-screen triangles before rasterisation (its primitive shader) only when the
position does not come from a conditional load. A guarded position load made every pulled stage send all its triangles to the
rasteriser (`package/Shaders/Common/DCLFVertexPull.hlsli`).

**Check.** Pipeline statistics: primitives in against primitives culled. AMD's GPU counters (`CS_GPA=1`) show it per pass.

## Precision

### Prepass and colour pass agree to the bit

**Rule.** A colour pass that tests EQUAL against a depth prepass computes position exactly as the prepass does: the same compiler,
the same source, `precise` on the position math, and exact decodes.

**Why.** EQUAL fails on a difference of one ulp. FXC's outputs happen to match. DXC's match only when the math is `precise`,
because the driver may contract each module differently (`package/Shaders/Common/LodLandscape.hlsli`). A failed EQUAL test
shows the background through the surface, often in stripes or patches that look like fog.

**How.**

- Mark position math `precise` (`DXC_PRECISE` in shared headers).
- Decode 8-bit UNORM attributes exactly as the input assembler does. A plain `/ 255` is a reciprocal and a multiply, and half the
  values come out an ulp off (`package/Shaders/Common/DCLFVertexPull.hlsli`).
- Make translations eye-relative before adding model-space offsets, so sums never round at world magnitude
  (`package/Shaders/DistantTree.hlsl`).

**Check.** Freeze animation and compare the pass against its reference side by side, not by one diff number.

### Float to integer conversion

**Rule.** Clamp a float, and handle NaN, before converting it to an integer.

**Why.** D3D11's bytecode defines out-of-range and NaN conversions: they saturate, and NaN gives 0. SPIR-V and DXIL leave them
undefined, and vendors return different values. A shader ported from D3D11 that relied on the defined result breaks on the native
path, sometimes on one vendor only.

**How.**

```hlsl
const uint value = min(uint(max(footprint + 32.0, 0.0) * 256.0), 0xFFFFu);  // max() also turns NaN into 0
```

(`package/Shaders/Common/DCLFTextureFeedback.hlsli`.)

### Half precision

Pascal and Maxwell have no `shaderFloat16` on Vulkan. Do not require native 16-bit types. `min16float` is safe: the driver may run
it at full precision.

## DXC, FXC and dual-target shaders

While a feature still has a D3D11 path, its shader builds with FXC for D3D11 and with DXC for the native path
([shader-workflow.md](./shader-workflow.md#dual-target-shaders-d3d11-and-org)). Every ORG build defines `CS_ORG_BINDLESS`. DXC and
FXC differ in ways that compile cleanly and run wrong:

- **Namespaced cbuffers.** FXC scopes a cbuffer's members to its namespace; DXC puts them at global scope. Declare members with
  `NSCB(ns, name)` and the aliases (`package/Shaders/Common/NamespacedCBuffer.hlsli`).
- **`bool` in a `ConstantBuffer<T>`.** DXC emits invalid SPIR-V for it. Use `ORG_SHARED_BOOL` (a `uint`)
  (`package/Shaders/Common/NamespacedCBuffer.hlsli`).
- **Matrices in raw loads.** DXIL keeps `row_major` in a templated raw load; DXC's SPIR-V ignores it. Transpose on SPIR-V
  (`package/Shaders/Common/NamespacedCBuffer.hlsli`).
- **Storage image formats.** ORG builds pass `-fspv-use-unknown-image-format`, so a storage image takes its view's format
  (`extern/ORGModuleServices/src/Programs/ProgramBuild.cpp`). Do not depend on DXC's default `Rgba32f` typing.
- **Out-of-bounds texel access**, covered above.
- **Floating-point contraction**, covered above.

**Ray queries are DXC only.** A shader that traces the ray scene (`RayQuery`, `RaytracingAccelerationStructure`) is a graph shader
for shader model 6.6 or later, with no FXC variant: keep it inside `#if defined(CS_ORG_BINDLESS)` when it shares a file with D3D11
code. Take the acceleration structure from `ResourceDescriptorHeap` by its index. BasicRHI's lowering turns that into the
structure's address on Vulkan devices whose heap can't hold acceleration structures, so the load must be a direct one: don't store
the object in a struct or pass it through a `select`.

**Check.** The validation commands in `.claude/CLAUDE.md` ("Shader validation"): `hlslkit-compile` for the hlslkit suite,
`tools/validate-runtime-shaders.py` for runtime-compiled shaders, and `tools/verify-shader-refactor.ps1` to prove a D3D11 refactor
changes no bytecode. CI runs the full suite with no warnings allowed.

## What BasicRHI already handles

### Bindings: write them once, BasicRHI lowers them per backend

Write bindings the D3D12 way: heap indices into `ResourceDescriptorHeap` and `SamplerDescriptorHeap`, and the constant buffers
and root constants the pass's bindings declare. Do not write per-backend binding code, `[[vk::binding]]` attributes or
`#ifdef`s for Vulkan. D3D12 runs the DXIL as compiled. For Vulkan, the shader compiler adds the arguments BasicRHI's SPIR-V ABI
needs (`extern/BasicRHI/rhi_shader_abi.h`, added by `extern/ORGModuleServices/src/ShaderCompiler.cpp`): D3D buffer
layout, `SV_Position.w` read as on D3D12, and the two heaps at fixed bindings.

At pipeline creation BasicRHI then fits each stage's SPIR-V to the binding model the device supports
(`extern/BasicRHI/rhi_vulkan.h`):

- **Descriptor heap** (`VK_EXT_descriptor_heap`): the shader keeps DXC's bindings; the driver maps them.
- **Descriptor buffer** (`VK_EXT_descriptor_buffer` with mutable descriptors): one universal pipeline layout, and the shader is
  rewritten to it.
- **Descriptor sets** (devices without mutable descriptors, such as NVIDIA Pascal and Maxwell): the same layout shape with one
  binding per descriptor kind, and the shader is rewritten per kind.

The rewrite is a SPIRV-Tools pass (`extern/BasicRHI/rhi_vulkan_spirv_lowering.cpp`, overview at the top of the file). For
each resource variable it does the per-backend work you would otherwise do by hand:

- heap indices that come from a root slot or a record become loads of that index, once per function;
- root constants become push constants; what does not fit the push range spills to scratch memory that the shader reads
  through a device address;
- constant buffers reached by address become pointer loads with the right alignment;
- heap constant buffers become read-only storage buffers on devices whose model has no uniform buffers, and push-block
  constant buffers become real bound uniform buffers where the device needs them (see "Prefer bound constant buffers");
- a `NonUniform` mark on an index carries over to the rewritten index. It is not added where you left it out
  ("NonUniformResourceIndex only where it is needed" still applies).

What this means for authors: declare resources through the pass's bindings and let the lowering place them; keep push blocks
small, since the spilled part costs a memory read; do not hand-place bindings to match one model, because the next device may
use another.

**Check.** `BASICRHI_VK_VALIDATE_LOWERING=1` runs the SPIR-V validator on every lowered module and logs failures.
`BASICRHI_VK_DUMP_LOWERED=<folder>` writes each module before and after lowering (`VkCreateBufferModelShaderModule` in `extern/BasicRHI/rhi_vulkan.cpp`).
`tools/aftermath-decode` reads a GPU crash dump against the lowered modules (`--lowered`). The lowering's unit tests are
`extern/BasicRHI/tests/SpirvLoweringTests.cpp`.

### Driver behaviour

Some driver behaviour is handled below the shader. Do not work around it again in HLSL, but know it exists when you read ISA or
chase a defect:

- **Read-only buffers on AMD.** DXC marks a read-only buffer by its members; AMD's driver looks only at the variable. BasicRHI
  marks the variable `NonWritable`, so a stage that only reads buffers is not taken for one that writes memory
  (`extern/BasicRHI/rhi_vulkan_spirv_lowering.cpp`). Older AMD drivers also get a dead storage-buffer read of the heap in
  fragment stages (`LoweringTarget::fragmentHeapStorageUse` in `extern/BasicRHI/rhi_vulkan.cpp`).
- **Stale reads after a barrier on NVIDIA.** A Vulkan buffer barrier to shader reads alone left heap reads returning data from
  before the barrier. BasicRHI adds memory reads to such barriers (`extern/BasicRHI/rhi_vulkan.cpp`). If a read is one frame
  old behind a correct-looking barrier, suspect this first, and use the render graph rather than a barrier of your own
  ([org-passes.md](./org-passes.md)).
- **Bound constant buffers and CBVs as storage buffers** on devices without mutable descriptors, described above.

## Testing on the lab GPUs

The lab machine's card changes between rounds; the run's log names the adapter. These cards have been used, with what each finds:

| GPU                      | Generation       | Finds                                                                                            |
| ------------------------ | ---------------- | ------------------------------------------------------------------------------------------------ |
| RTX 5080                 | NVIDIA Blackwell | The reference. Barrier and heap-read defects specific to NVIDIA.                                 |
| RX 6600                  | AMD RDNA2        | The equality miscompile, NonUniform loops, wave-size cliffs, heap page faults, early-depth loss. |
| Radeon iGPU (780M class) | AMD RDNA3        | Scratch spills and bandwidth costs, which a small GPU magnifies.                                 |
| GTX 1070 Ti              | NVIDIA Pascal    | Constant-buffer cost, the descriptor-sets model, 15 uniform buffers per stage, no fp16.          |
| GTX 980 Ti               | NVIDIA Maxwell   | The same caps as Pascal; slow cold pipeline builds.                                              |

Users have reported results from RX 7800 XT and RX 9070 XT cards. There is no GCN card in the lab, so test helper-lane rules by
reading the code against the rule above.

What to run ([testing.md](./testing.md), [tools/cs-test/README.md](../../tools/cs-test/README.md)):

- `native-quick`, `native-d3d12-quick` and `guest-quick` for a first check of each mode.
- `native-vulkan+core-validation` for the Vulkan validation layer, and `+gpuav` for GPU-assisted validation.
- `native-census` for undeclared bindless accesses.
- `rx6600-sweep` to provoke device losses, `rx6600-cullshots` and `rx6600-parity` for GPU culling against the CPU.
- `perf-taa` composed with a mode, `game.uncapped = true`, for frame times. Compare a pass's own GPU time, in the same scene, on
  the same card.

Run one game at a time on the RX 6600: two share its 8 GB and fail to load. Keep `dxvk.debug = "hang"` on in runs meant to catch a
lost device.

Tools for reading what the driver made of a shader:

- `BASICRHI_VK_DUMP_ISA=<folder>`: each Vulkan pipeline's ISA and statistics, where the driver gives them (AMD does).
- `BASICRHI_VK_DUMP_LOWERED=<folder>`: each shader module after BasicRHI's lowering. Offline tools must start from this, not
  from DXC's output: the lowering changes register use, and with it AMD's choice of wave size.
- RGA (Radeon GPU Analyzer), offline: scratch, registers and ISA for a chosen RDNA target, for SPIR-V and for DXIL
  (`-s dx12`).
- RGP (Radeon GPU Profiler): AMD timing per pass and per wave; read it with [tools/rgp](../../tools/rgp/README.md).
- [Nsight Perf](./nsight-perf.md) on NVIDIA from Turing on. Pascal and Maxwell have no range profiler; time those by removing a
  pass or feature live.
- RGD (Radeon GPU Detective) for AMD crashes: [debugging.md](./debugging.md#crashes-hangs-and-lost-devices) says to leave the
  menu's crash-dump mode off; it froze or crashed the game on an RX 7800 XT.
