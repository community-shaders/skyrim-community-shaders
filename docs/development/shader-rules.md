# Shader rules

DXC builds every shader twice: to SPIR-V for Vulkan and to DXIL for D3D12. These are the
rules where correct-looking HLSL draws wrong, hangs the GPU or is very slow on some cards.
How to check a shader is in [shader-workflow.md](./shader-workflow.md), and how to write the pass around it in [org-passes.md](./org-passes.md).

## Resources

List a shader's resources once and expand the list twice. The shader gets heap handles in a push block, and both backends build from the
same lines:

```hlsl
#include "Common/OrgResources.hlsli"

#define DIFFUSE_IBL_RESOURCES(X)               \
	X(SRV, TextureCube<float4>, EnvTexture, 0) \
	X(UAV, RWTexture2D<sh2>, IBLTexture, 0)    \
	X(SAMPLER, SamplerState, LinearSampler, 0)
ORG_PUSH_BLOCK(DIFFUSE_IBL_RESOURCES(ORG_HANDLE))
DIFFUSE_IBL_RESOURCES(ORG_RESOURCE)
```

The C++ side pushes the handles in the same order. Every kind of entry, and how to use resources that shared headers declare, is explained at
the top of `extern/ORGModuleServices/shaders/OrgResources.hlsli`. Never write `[[vk::binding]]` or an `#ifdef` per backend: BasicRHI
rewrites the SPIR-V for the binding model that the card supports.

Where a constant goes depends on how often it changes:

- **`PUSH`**: small values that differ between the dispatches of one pass, such as a mip. Never a value that changes by frame, because recorded
  command lists are submitted again. The whole push block is at most 32 words.
- **`LATCH`**: values that change every frame. Its struct must have no gaps and no member across a 16-byte row.
- **`CBUFFER`**: settings and sizes, and also per-frame values that a loop or every sample reads. On NVIDIA a constant buffer is much cheaper
  to read than a latch. Read it as `ORG_CB(Name).field`. Don't copy the whole buffer to a variable: in DXIL, fields of the copy can be undefined.

A number that C++ and HLSL both write down gets the comment `// Mirrors kName` on the shader's line. `tools/check-shader-constants.py` then compares
the two. For a whole struct, use one field list for both (`package/Shaders/Common/ConstantFields.hlsli`).

`Water.hlsl`, `Effect.hlsl` and `Particle.hlsl` hold two builds. `CS_ORG_BINDLESS` marks a render graph program, with resources declared as
above. `DCLF_BINDLESS` marks the scene renderer's pipelines, which read each object's values from the scene's rows
(`src/SceneRenderer/Gpu/Pipelines/ShaderPrograms.cpp` sets that one and the other `DCLF_` defines).

## Early exits

**Never guard a `return`, `continue`, `break` or `discard` with an `||` of equality tests**, nor with the same thing written as an `&&` of inequality
tests. AMD's compiler for the RX 6000 series can take the equality as true past the guard, and replace the value with the constant. It looks like
bad data or a missing barrier.

```hlsl
if (program == kNoProgram || program >= count) return;  // wrong: below, program reads as kNoProgram

if (program >= count) return;                           // right: kNoProgram is 0xFFFFFFFF, so this covers it
if (min(a, b) == 0u) return;                            // right: for "either is zero"
const uint n = (a != 0u && b != 0u) ? count : 0u;       // right: no exit at all
```

`tools/shader-check` finds the form known to fail, but not every risky one. Rewrite any such guard you see.

## Store through a shared descriptor

In a pixel stage, write to memory only through a descriptor that is the same for every lane: `DeviceStoreUniform`, not `DeviceStore`
(`package/Shaders/Common/DeviceRef.hlsli`). With a per-lane descriptor, AMD's Vulkan driver for Vega and older cards makes a loop that may never
end, and the device is lost. `shader-check` reports these.

## Early depth

Put `[earlydepthstencil]` on a pixel stage that writes memory or reads the descriptor heap. Otherwise AMD's driver tests depth after
shading, and every hidden pixel is shaded. Two cases must not have it, because early tests write depth before the stage runs:

- the stage may `discard` and its pipeline writes depth or stencil;
- the stage writes `SV_Depth`.

## Descriptor indices

- **Mark an index `NonUniformResourceIndex` when it can differ between lanes, and only then.** Without the mark, lanes read the wrong resource. With
  it, AMD's compiler makes a loop around every read, which is slow. One wave can hold pixels of several indirect draws, so a material's index
  is not uniform there.
- **Keep the index inside the heap, even behind a branch.** The compiler may load the descriptor before the branch, and an "empty" `0xFFFFFFFF`
  then loses the device on AMD. Store the index plus 1, with 0 for none, and read it as `max(stored, 1u) - 1u`.
- **Use a null view of the dimension the shader declares** (`GpuTextures::NullIndex`), and a null buffer for a buffer. A null device ref is
  never safe to load through: test it with `DeviceRefIsNull` first.

## Unwritten and out-of-range data

Nothing is zero by default. The render graph reuses memory, so a texel that no pass wrote holds another pass's data, and `groupshared` memory starts
undefined. Vulkan also doesn't promise D3D11's rule that a read outside a texture gives 0 and a store there is dropped.

- Write every texel a pass declares as written, or clear it first.
- A dispatch rounded up to its group size has lanes past the frame. Clamp their reads and drop their stores. Test with upscaling on, where
  the frame is smaller than the texture.
- Clamp a float before converting it to an integer: `uint(min(max(x, 0.0), limit))`. D3D11 saturated and turned NaN into 0; now a value
  out of range is undefined.

## Derivatives

Take `ddx` and `ddy`, and sample with an implicit mip level, before any branch that can differ within a 2x2 quad. Inside the branch, use `SampleGrad`
or `SampleLevel`. Derivatives scaled by `exp2(bias)` don't replace `SampleBias`: with anisotropic filtering AMD's result differs strongly.

## Waves

The wave size differs by card, API and pipeline, so never assume one. Give every loop over a wave's lanes a bound of 64 and a fallback in its last
pass (`package/Shaders/Effect.hlsl` has an example). If the loop counts or numbers lanes, keep every lane in it until the last is done:
NVIDIA's Vulkan driver loses lanes that leave at different times.

## Prepass and colour pass agree to the bit

A colour pass that tests `EQUAL` against a depth prepass must compute the same position to the last bit. Otherwise the background shows through
in stripes or patches.

- Compute the position in one shared function and mark the math `precise`, also inside that function: in SPIR-V a caller's
  `precise` doesn't reach into it. It has no effect on `lerp` there either, so write that out.
- Subtract the eye from the world translation before you add the model-space offset.
- Decode packed vertex data with the helpers in `package/Shaders/Common/DCLFVertexPull.hlsli`. A plain `/ 255` is slightly off for half the values.

## Slow on some cards

- **Don't index a `static` array with a run-time value.** On AMD it goes to scratch memory for every lane. Write a function that reads the row from
  its buffer instead (`package/Shaders/Common/OrgEngineConstants.hlsli`).
- **Load the vertex position without a condition.** Behind a branch or a select, AMD's driver stops culling triangles before rasterisation.

## DXC

- A cbuffer inside a namespace puts its members at global scope. Use the macros of `package/Shaders/Common/NamespacedCBuffer.hlsli`.
- A `bool` in a `ConstantBuffer<T>` gives invalid SPIR-V. Use a `uint`.
- A templated `Load<T>` of a `row_major` matrix comes out transposed in SPIR-V.
- In a ray query, load the acceleration structure straight from `ResourceDescriptorHeap[index]`. Kept in a struct or chosen by a `?:`, it can't be
  lowered for some Vulkan cards.
- GTX 900 and 10 cards have no native 16-bit types on Vulkan. `min16float` works everywhere.

## Editing shaders in a running game

An edited shader in `Data/Shaders` reaches the running game with **Enable File Watcher** in the Advanced settings, or with **Reload shaders**. The
game keeps the old shader until the new one is ready, and also when it doesn't compile: look for `shader reload` in the log. A pass that
binds through `ComputeProgram` or `RasterProgram` needs nothing more.

The cache in `Data/ShaderCacheORG` compares file contents, so an edit never needs it cleared. An edit to a widely shared header compiles for a long time.
