// The resource list builds for every backend (Common/OrgResources.hlsli). The pass's bindings in NewFeaturePasses.cpp have its order.
#include "Common/OrgResources.hlsli"
#include "NewFeature/SaturationConstants.hlsli"

#define NEW_FEATURE_RESOURCES(X)              \
	X(UAV, RWTexture2D<float4>, MainColor, 0) \
	X(CBUFFER, SaturationConstants, Constants, 0)
ORG_PUSH_BLOCK(NEW_FEATURE_RESOURCES(ORG_HANDLE))

#include "Common/Color.hlsli"

NEW_FEATURE_RESOURCES(ORG_RESOURCE)

// 8x8 groups, as Util::RenderDispatchCount counts them.
[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const float4 color = MainColor[dispatchID.xy];
	const float luminance = Color::RGBToLuminance(color.rgb);
	// The colour is HDR, so only its negative side is clamped.
	MainColor[dispatchID.xy] = float4(max(0.0, lerp(luminance.xxx, color.rgb, ORG_CB(Constants).Saturation)), color.a);
}
