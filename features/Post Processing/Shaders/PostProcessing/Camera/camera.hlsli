// Camera::CameraCB, each field copied into a static of the same name. The push block holds the shared constants' handles, so this header
// comes before any header that declares them.
#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"
#include "PostProcessing/fullscreen.hlsli"

#define CAMERA_CB_FIELDS(M)     \
	M(float4, CameraScreen)     \
	M(float4, CameraLens)       \
	M(float4, CameraAberration) \
	M(float4, CameraSoftness)   \
	M(float4, CameraGrain)

#define CAMERA_RESOURCES(X)                    \
	X(SHARED, ConstantBuffer, Shared, 0)       \
	X(SRV, Texture2D<float4>, InputTexture, 0) \
	X(SAMPLER, SamplerState, ColorSampler, 0)
ORG_PUSH_BLOCK(CAMERA_RESOURCES(ORG_HANDLE) ORG_HANDLE(LATCH, CameraConstants, CameraFrame, 1))
CAMERA_RESOURCES(ORG_RESOURCE)

ORG_GLOBAL_LATCH_BEGIN(CameraConstants, CameraCB, 1)
CAMERA_CB_FIELDS(ORG_GLOBAL_MEMBER)
ORG_GLOBAL_LATCH_END(CameraConstants, CameraFrame, 1)
#define ORG_GLOBAL_LATCH CameraFrame
CAMERA_CB_FIELDS(ORG_GLOBAL_STATIC)
#undef ORG_GLOBAL_LATCH

float2 CameraAspectScale()
{
	return float2(CameraLens.y, 1.0);
}

float CameraNormalizedRadius(float2 uv)
{
	return length((uv - 0.5) * CameraAspectScale()) / CameraLens.z;
}
