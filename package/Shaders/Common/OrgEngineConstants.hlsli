#ifndef __ORG_ENGINE_CONSTANTS_DEPENDENCY_HLSL__
#define __ORG_ENGINE_CONSTANTS_DEPENDENCY_HLSL__

// An engine constant buffer read on ORG: the bytes the engine wrote for one draw, in the per-frame ring of the engine-constants capture
// (src/EnginePorts/Constants). Their place changes every frame, so the pass's latch holds it: a LATCH entry of type OrgEngineConstantsAt.
//
// Read a row that a loop picks through a function of the index: an array indexed at run time goes to scratch memory for every pixel on AMD.
// ORG_ENGINE_ROWS16 is for an array whose indices are all constants.
//
// With ORG_SHARED_FRAMEBUFFER_AT defined as the latch's name before Common/FrameBuffer.hlsli is included, FrameBuffer is the PerFrame the
// draw had bound, not CS's shared snapshot.

#if defined(CS_ORG_BINDLESS)

/** The draw's PerGeometry (PS b2) and PerFrame (PS b12). Mirrors ConstantsAt in src/EnginePorts/ImageSpace/Core.h. */
struct OrgEngineConstantsAt
{
	uint Srv;
	uint Offset;
	uint FrameSrv;
	uint FrameOffset;
	uint Size;
	uint FrameSize;
	uint Source;  // the heap index of a texture the engine binds anew each time, or 0xFFFFFFFF
	uint Padding;
	// A render-size step's viewport in its render area: scale xy, then offset xy, as fractions (RenderGraph/FullscreenLatchViewportVS.hlsl).
	float4 Viewport;
	// The same bytes as constant buffer views, for the D3D12 build.
	uint RowsView;
	uint FrameView;
	// The frame's jitter in UV, 0 when it is not upscaled. A display-size step takes it off the UV it reads render-size textures at.
	float2 JitterUv;
};

/** The heap indices of t0 to t15, for textures the engine binds anew each time. An empty slot holds the null texture's. */
struct OrgEngineSourcesAt
{
	uint4 Index[4];
};

uint OrgEngineSource(OrgEngineSourcesAt a_at, uint a_slot)
{
	return a_at.Index[a_slot / 4][a_slot % 4];
}

// On NVIDIA D3D12 a full-screen pixel shader that loads the rows raw is up to a quarter slower than through a constant buffer view. Vulkan
// keeps the raw load: DXC's SPIR-V is invalid for some constant buffers a vertex stage reads from the heap.
#	if !defined(BASICRHI_SHADER_API_VULKAN)
#		define ORG_ENGINE_CONSTANT_VIEWS
struct OrgEngineRows
{
	float4 Row[256];
};
#	endif

/** 0 past the bound size, as in D3D11: the ring holds other draws' bytes there. */
float4 OrgEngineRow(OrgEngineConstantsAt a_at, uint a_row)
{
#	if defined(ORG_ENGINE_CONSTANT_VIEWS)
	ConstantBuffer<OrgEngineRows> rows = ResourceDescriptorHeap[a_at.RowsView];
	return a_row * 16 < a_at.Size ? rows.Row[a_row] : 0.0.xxxx;
#	else
	ByteAddressBuffer ring = ResourceDescriptorHeap[a_at.Srv];
	return a_row * 16 < a_at.Size ? asfloat(ring.Load4(a_at.Offset + a_row * 16)) : 0.0.xxxx;
#	endif
}

#	define ORG_ENGINE_ROWS16(AT, FIRST) { OrgEngineRow(AT, (FIRST) + 0), OrgEngineRow(AT, (FIRST) + 1), OrgEngineRow(AT, (FIRST) + 2), OrgEngineRow(AT, (FIRST) + 3), OrgEngineRow(AT, (FIRST) + 4), OrgEngineRow(AT, (FIRST) + 5), OrgEngineRow(AT, (FIRST) + 6), OrgEngineRow(AT, (FIRST) + 7), OrgEngineRow(AT, (FIRST) + 8), OrgEngineRow(AT, (FIRST) + 9), OrgEngineRow(AT, (FIRST) + 10), OrgEngineRow(AT, (FIRST) + 11), OrgEngineRow(AT, (FIRST) + 12), OrgEngineRow(AT, (FIRST) + 13), OrgEngineRow(AT, (FIRST) + 14), OrgEngineRow(AT, (FIRST) + 15) }

#endif

#endif  // __ORG_ENGINE_CONSTANTS_DEPENDENCY_HLSL__
