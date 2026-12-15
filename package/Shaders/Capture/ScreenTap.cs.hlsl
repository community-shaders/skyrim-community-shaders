// The diagnostic capture's reduced picture of a screen texture: an even grid of its texels, as four half floats each.

#include "Common/OrgResources.hlsli"

#define SCREEN_TAP_RESOURCES(X)               \
	X(SRV, Texture2D<float4>, Source, 0)      \
	X(UAV, RWStructuredBuffer<uint>, Texels, 0) \
	X(PUSH, uint, FirstWord, 0)               \
	X(PUSH, uint, GridWidth, 0)               \
	X(PUSH, uint, GridHeight, 0)
ORG_PUSH_BLOCK(SCREEN_TAP_RESOURCES(ORG_HANDLE))
SCREEN_TAP_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID)
{
	if (id.x >= GridWidth || id.y >= GridHeight)
		return;
	uint2 size;
	Source.GetDimensions(size.x, size.y);
	// A point sample: an average would soften the hard edge the capture looks for.
	const uint2 texel = min(uint2((id + 0.5) * size / float2(GridWidth, GridHeight)), size - 1);
	const uint4 halves = f32tof16(Source.Load(int3(texel, 0)));
	const uint word = FirstWord + (id.y * GridWidth + id.x) * 2;
	Texels[word] = halves.x | halves.y << 16;
	Texels[word + 1] = halves.z | halves.w << 16;
}
