#ifndef __EXPONENTIAL_HEIGHT_FOG_VOLUMETRIC_CS_COMMON_HLSLI__
#define __EXPONENTIAL_HEIGHT_FOG_VOLUMETRIC_CS_COMMON_HLSLI__

// Included after the pass's resource list is declared: it reads VolumetricFog, the pass's LATCH entry
// (ExponentialHeightFog/VolumetricFogConstants.hlsli).
#include "Common/FrameBuffer.hlsli"
#include "ExponentialHeightFog/VolumetricFogConstants.hlsli"

#if defined(VOLUMETRIC_FOG_FAR_GRID)
// The far volume variant reads its own grid parameters from the same constant buffer.
#	define VOLUMETRIC_FOG_FLAGS VolumetricFog.FarGridSizeAndFlags.w
#	define VOLUMETRIC_FOG_GRID_SIZE VolumetricFog.FarGridSizeAndFlags.xyz
#	define VOLUMETRIC_FOG_INV_GRID_SIZE VolumetricFog.FarInvGridSizeAndNearFade.xyz
#	define VOLUMETRIC_FOG_NEAR_FADE_INV VolumetricFog.FarInvGridSizeAndNearFade.w
#	define EXP_HEIGHT_FOG_GRID_SIZE_Z VolumetricFog.FarGridSizeAndFlags.z
#	define EXP_HEIGHT_FOG_GRID_Z_PARAMS VolumetricFog.FarGridZParams.xyz
#	define VOLUMETRIC_FOG_HISTORY_WEIGHT VolumetricFog.HistoryParameters.z
#else
#	define VOLUMETRIC_FOG_FLAGS VolumetricFog.GridSizeAndFlags.w
#	define VOLUMETRIC_FOG_GRID_SIZE VolumetricFog.GridSizeAndFlags.xyz
#	define VOLUMETRIC_FOG_INV_GRID_SIZE VolumetricFog.InvGridSizeAndNearFade.xyz
#	define VOLUMETRIC_FOG_NEAR_FADE_INV VolumetricFog.InvGridSizeAndNearFade.w
#	define EXP_HEIGHT_FOG_GRID_SIZE_Z VolumetricFog.GridSizeAndFlags.z
#	define EXP_HEIGHT_FOG_GRID_Z_PARAMS VolumetricFog.GridZParams.xyz
#	define VOLUMETRIC_FOG_HISTORY_WEIGHT VolumetricFog.HistoryParameters.x
#endif

#define VolumetricFogGridSize VOLUMETRIC_FOG_GRID_SIZE
// More of ExponentialHeightFog::VolumetricFogInput's bits. VolumetricFogLighting.hlsli has the light inputs'.
#define VolumetricFogHasConservativeDepth ((VOLUMETRIC_FOG_FLAGS & 2u) != 0u)
#define VolumetricFogHasPrevConservativeDepth ((VOLUMETRIC_FOG_FLAGS & 16u) != 0u)
#define VolumetricFogInvGridSize VOLUMETRIC_FOG_INV_GRID_SIZE
#define VolumetricFogNearFadeInDistanceInv VOLUMETRIC_FOG_NEAR_FADE_INV
#define VolumetricFogHistoryWeight VOLUMETRIC_FOG_HISTORY_WEIGHT
#define VolumetricFogHistoryMissSampleCount max(1u, min(16u, (uint)(VolumetricFog.HistoryParameters.y + 0.5f)))
#define VolumetricFogSampleJitterMultiplier VolumetricFog.JitterParameters.x
#define VolumetricFogStateFrameIndexMod8 ((uint)(VolumetricFog.JitterParameters.y + 0.5f))
#include "ExponentialHeightFog/VolumetricFogCommon.hlsli"

namespace ExponentialHeightFog
{
	bool IsInsideVolumetricGrid(uint3 coord)
	{
		return all(coord < VolumetricFogGridSize);
	}

	float3 ComputeCellWorldPosition(uint3 coord, float3 cellOffset, out float viewDepth)
	{
		float2 volumeUV = (float2(coord.xy) + cellOffset.xy) * VolumetricFogInvGridSize.xy;

		viewDepth = ComputeVolumetricSliceDepth(max(float(coord.z) + cellOffset.z, 0.0f));

		float2 ndc = volumeUV * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
		float deviceZ = (SharedData::CameraData.x - SharedData::CameraData.w / viewDepth) / SharedData::CameraData.z;
		float4 worldPosition = mul(VolumetricFogClipToWorld, float4(ndc, deviceZ, 1.0f));
		return worldPosition.xyz / worldPosition.w;
	}
}

#endif
