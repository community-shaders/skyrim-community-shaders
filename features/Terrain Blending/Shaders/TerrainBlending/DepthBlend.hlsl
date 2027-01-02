#include "Common/OrgResources.hlsli"

// Stores the nearer of the main and the terrain depth, and the main depth in the terrain mask (t55). The handles come in the push
// block (Common/OrgResources.hlsli).
#define DEPTH_BLEND_RESOURCES(X)                               \
	X(UAV, RWTexture2D<float>, BlendedDepthTexture, 0)         \
	X(UAV, RWTexture2D<unorm float>, BlendedDepthTexture16, 1) \
	X(UAV, RWTexture2D<float>, MaskTexture, 2)                 \
	X(SRV, Texture2D<unorm float>, MainDepthTexture, 0)        \
	X(SRV, Texture2D<unorm float>, TerrainDepthTexture, 1)
ORG_PUSH_BLOCK(DEPTH_BLEND_RESOURCES(ORG_HANDLE))
DEPTH_BLEND_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	// The pass dispatches the whole texture, rounded up to the group size: the threads past its edge do nothing.
	uint width, height;
	BlendedDepthTexture.GetDimensions(width, height);
	if (DTid.x >= width || DTid.y >= height)
		return;
	float mainDepth = MainDepthTexture[DTid.xy];
	float mixedDepth = min(mainDepth, TerrainDepthTexture[DTid.xy]);
	BlendedDepthTexture[DTid.xy] = mixedDepth;
	BlendedDepthTexture16[DTid.xy] = mixedDepth;
	MaskTexture[DTid.xy] = mainDepth;
}
