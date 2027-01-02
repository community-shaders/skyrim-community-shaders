#include "Common/OrgResources.hlsli"

// The masks that tell an SDK upscaler which pixels its history does not fit. Both are written over the whole render size.

// Must match EvaluateConstants (Upscaling/UpscalingPasses.cpp).
struct EvaluateConstants
{
	uint normalsSwap;
	float sharpness;
	float2 pad0;
};

// The frame draws its normals into one of two targets in turn. normalsSwap is 1 when it is the second.
#define ENCODE_TEXTURES_RESOURCES(X)                           \
	X(SRV, Texture2D<float4>, TAAMask, 0)                      \
	X(SRV, Texture2D<float4>, NormalsWaterMask, 1)             \
	X(SRV, Texture2D<float4>, NormalsWaterMaskSwap, 2)         \
	X(UAV, RWTexture2D<float>, ReactiveMask, 0)                \
	X(UAV, RWTexture2D<float>, TransparencyCompositionMask, 1) \
	X(LATCH, EvaluateConstants, Evaluate, 0)
ORG_PUSH_BLOCK(ENCODE_TEXTURES_RESOURCES(ORG_HANDLE))
ENCODE_TEXTURES_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	uint width, height;
	ReactiveMask.GetDimensions(width, height);
	if (dispatchID.x >= width || dispatchID.y >= height)
		return;

	const int3 pixel = int3(dispatchID.xy, 0);
	// x: surfaces blended over the scene, y: rain and snow.
	const float2 taaMask = TAAMask.Load(pixel).xy;
	// z: how much the water faces the camera, zero elsewhere.
	const float water = Evaluate.normalsSwap > 0 ? NormalsWaterMaskSwap.Load(pixel).z : NormalsWaterMask.Load(pixel).z;

	ReactiveMask[dispatchID.xy] = saturate(taaMask.x * 0.1 + taaMask.y);
	TransparencyCompositionMask[dispatchID.xy] = saturate(water);
}
