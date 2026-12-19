// The diagnostic capture's picture of a screen texture: an even grid of its texels over a region of it, as four half floats each.
// The whole texture gives a reduced picture; a region as small as the grid reads every texel there.

#include "Common/OrgResources.hlsli"

#define SCREEN_TAP_RESOURCES(X)               \
	X(SRV, Texture2D<float4>, Source, 0)      \
	X(UAV, RWStructuredBuffer<uint>, Texels, 0) \
	X(PUSH, uint, FirstWord, 0)               \
	X(PUSH, uint, GridWidth, 0)               \
	X(PUSH, uint, GridHeight, 0)              \
	X(PUSH, uint, RegionLeft, 0)              \
	X(PUSH, uint, RegionTop, 0)               \
	X(PUSH, uint, RegionWidth, 0)             \
	X(PUSH, uint, RegionHeight, 0)
ORG_PUSH_BLOCK(SCREEN_TAP_RESOURCES(ORG_HANDLE))
SCREEN_TAP_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID)
{
	if (id.x >= GridWidth || id.y >= GridHeight)
		return;
	uint2 size;
	Source.GetDimensions(size.x, size.y);
	// The region is a share of the texture (floats in the push words), so one region covers the same part of the screen in a
	// buffer of any fraction of its size.
	const float2 origin = float2(asfloat(RegionLeft), asfloat(RegionTop));
	const float2 extent = float2(asfloat(RegionWidth), asfloat(RegionHeight));
	const float2 uv = origin + (id + 0.5) / float2(GridWidth, GridHeight) * extent;
	// A point sample: an average would soften the hard edge the capture looks for.
	const uint2 texel = min(uint2(max(uv, 0.0) * size), size - 1);
	const uint4 halves = f32tof16(Source.Load(int3(texel, 0)));
	const uint word = FirstWord + (id.y * GridWidth + id.x) * 2;
	Texels[word] = halves.x | halves.y << 16;
	Texels[word + 1] = halves.z | halves.w << 16;
}
