
#include "Common/OrgResources.hlsli"
#include "Common/SharedData.hlsli"

#include "ScreenSpaceShadows/bend_sss_gpu.hlsli"

#include "ScreenSpaceShadows/RaymarchConstants.hlsli"

// Match bend_sss_gpu.hlsli's struct field types for assignment compatibility.
// TERRAIN_BLENDING ON  -> R32_FLOAT (no unorm). OFF -> R24_UNORM_X8_TYPELESS (unorm).
#if defined(TERRAIN_BLENDING)
#	define RAYMARCH_DEPTH_TEXTURE Texture2D<float>
#else
#	define RAYMARCH_DEPTH_TEXTURE Texture2D<unorm float>
#endif

// DepthTexture: the depth buffer (R32_FLOAT with Terrain Blending, else R24_UNORM_X8_TYPELESS). OutputTexture: front- and back-facing
// screen-space shadow visibility (R8G8_UNORM). PointBorderSampler: a point sampler, with Wrap Mode set to Clamp-To-Border-Color
// (D3D12_TEXTURE_ADDRESS_MODE_BORDER), and Border Color set to "FarDepthValue" (typically zero), or some other far-depth value out of
// DepthBounds. If you have issues where invalid shadows are appearing from off-screen, it is likely that this sampler is not correctly
// setup. PerFrame: the dispatch's values. The pass binds a view of the execution's latch region (ScreenSpaceShadowsPasses.cpp).
#define RAYMARCH_RESOURCES(X)                           \
	X(SRV, RAYMARCH_DEPTH_TEXTURE, DepthTexture, 0)     \
	X(UAV, RWTexture2D<unorm float2>, OutputTexture, 0) \
	X(SAMPLER, SamplerState, PointBorderSampler, 0)     \
	X(CBUFFER, RaymarchConstants, PerFrame, 1)
ORG_PUSH_BLOCK(RAYMARCH_RESOURCES(ORG_HANDLE))
RAYMARCH_RESOURCES(ORG_RESOURCE)

[numthreads(WAVE_SIZE, 1, 1)] void main(
	int3 groupID : SV_GroupID,
	int groupThreadID : SV_GroupThreadID) {
	DispatchParameters parameters;
	parameters.SetDefaults();

	parameters.LightCoordinate = ORG_CB(PerFrame).LightCoordinate;
	parameters.WaveOffset = ORG_CB(PerFrame).WaveOffset;
	parameters.FarDepthValue = 1;
	parameters.NearDepthValue = 0;
	parameters.InvDepthTextureSize = ORG_CB(PerFrame).InvDepthTextureSize;
	parameters.DepthTexture = DepthTexture;
	parameters.OutputTexture = OutputTexture;
	parameters.PointBorderSampler = PointBorderSampler;

	parameters.SurfaceThickness = ORG_CB(PerFrame).SurfaceThickness;
	parameters.BilinearThreshold = ORG_CB(PerFrame).BilinearThreshold;
	parameters.ShadowContrast = ORG_CB(PerFrame).ShadowContrast;

	parameters.DynamicRes = 1;

	parameters.UsePrecisionOffset = true;

	WriteScreenSpaceShadow(parameters, groupID, groupThreadID);
}
