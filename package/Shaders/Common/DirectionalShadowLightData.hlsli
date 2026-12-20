#ifndef __DIRECTIONAL_SHADOW_LIGHT_DATA_HLSLI__
#define __DIRECTIONAL_SHADOW_LIGHT_DATA_HLSLI__

// Populated once per frame by Deferred::CopyShadowLightData from BSShadowDirectionalLight (t98, or a pass's latch).
// Column-major float4x4 projections so HLSL `mul(proj, float4(pos, 1))` matches the
// XMMATRIX layout written by XMStoreFloat4x4 on the C++ side (Deferred::DirectionalShadowLightData).
struct DirectionalShadowLightData
{
	column_major float4x4 ShadowProj[2];
	column_major float4x4 InvShadowProj[2];
	float2 EndSplitDistances;
	float2 StartSplitDistances;
	// Third sun cascade, which reaches past the two cascades above; Interior Sun samples its window entries.
	float DistantEndSplit;
	uint3 _pad0;
	column_major float4x4 DistantShadowProj;
};

#endif  // __DIRECTIONAL_SHADOW_LIGHT_DATA_HLSLI__
