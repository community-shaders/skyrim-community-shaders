#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/SharedData.hlsli"

#include "WaterEffects/ReflectedCaustics.hlsli"

Texture2D<unorm float3> NormalRoughnessTexture : register(t2);

#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t4);
#else
Texture2D<unorm float> DepthTexture : register(t4);
#endif

StructuredBuffer<uint> ShoreCausticQueue : register(t106);
StructuredBuffer<uint> ShoreCausticCount : register(t109);

RWTexture2D<float4> ShoreCausticsResultRW : register(u4);

// Must match kCausticsTraceGroups in WaterEffects.cpp.
static const uint SHORE_TRACE_GROUPS = 512u;

[numthreads(64, 1, 1)] void TraceMain(uint3 groupID : SV_GroupID, uint3 groupThreadID : SV_GroupThreadID) {
	const uint count = ShoreCausticCount[0];
	if (count == 0u)
		return;

	const uint perGroup = (count + SHORE_TRACE_GROUPS - 1u) / SHORE_TRACE_GROUPS;
	const uint begin = min(count, groupID.x * perGroup);
	const uint end = min(count, begin + perGroup);

	const uint2 dim = uint2(SharedData::BufferDim.xy);
	const uint tid = groupThreadID.x;

	for (uint idx = begin + tid; idx < end; idx += 64u) {
		const uint linearIndex = ShoreCausticQueue[idx];
		const uint2 pix = uint2(linearIndex % dim.x, linearIndex / dim.x);
		if (any(pix >= dim))
			continue;

		float2 uv = float2(pix + 0.5) * SharedData::BufferDim.zw;
		uv *= FrameBuffer::DynamicResolutionParams2.xy;

		const float3 normalGlossiness = NormalRoughnessTexture[pix];
		const float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);
		const float depth = DepthTexture[pix];

		float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
		positionWS = mul(FrameBuffer::CameraViewProjInverse, positionWS);
		positionWS.xyz = positionWS.xyz / positionWS.w;

		const float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0)).xyz);

		float3 result = 0.0.xxx;
		if (depth < 1.0 && !(normalWS.z > 0.35)) {
			if (!SharedData::InInterior)
				result += WaterEffects::ComputeCausticsAboveWaterTraced(positionWS.xyz, normalWS);
			result += WaterEffects::ComputePointLightCausticsTraced(positionWS.xyz, normalWS);
		}

		ShoreCausticsResultRW[pix] = float4(result, 0.0);
	}
}
