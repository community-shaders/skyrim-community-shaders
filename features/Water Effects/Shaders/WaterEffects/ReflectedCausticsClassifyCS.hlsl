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

RWTexture2D<float4> ShoreCausticsResultRW : register(u4);
RWStructuredBuffer<uint> ShoreCausticQueueRW : register(u5);
RWStructuredBuffer<uint> ShoreCausticCountRW : register(u6);

groupshared uint gShoreItemCount;
groupshared uint gShoreItemBase;

[numthreads(8, 8, 1)] void ClassifyMain(uint3 dispatchID : SV_DispatchThreadID) {
	const uint2 dim = uint2(SharedData::BufferDim.xy);
	const bool inBounds = all(dispatchID.xy < dim);
	const uint2 pix = min(dispatchID.xy, dim - 1);

	float2 uv = float2(pix + 0.5) * SharedData::BufferDim.zw;
	uv *= FrameBuffer::DynamicResolutionParams2.xy;

	const float3 normalGlossiness = NormalRoughnessTexture[pix];
	const float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);
	const float depth = DepthTexture[pix];

	float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
	positionWS = mul(FrameBuffer::CameraViewProjInverse, positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;

	const float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0)).xyz);

	float3 dirColor = 0.0.xxx;
	float3 pointColor = 0.0.xxx;
	bool needsDir = false;
	bool needsPoint = false;

	if (inBounds && depth < 1.0 && !(normalWS.z > 0.35)) {
		if (!SharedData::InInterior) {
			bool needsBvh;
			float3 waterAbs;
			float3 receiverAbs;
			float3 sunColor, masserColor, secundaColor;
			const float3 shore = WaterEffects::ComputeCausticsAboveWater(
				positionWS.xyz, normalWS, needsBvh, waterAbs, receiverAbs, sunColor, masserColor, secundaColor);
			if (any(shore > 0.0)) {
				dirColor = shore;
				needsDir = needsBvh;
			}
		}

		bool needsBvh;
		float3 lightAbs;
		float3 waterAbs;
		float3 receiverAbs;
		const float3 pointValue = WaterEffects::ComputePointLightCaustics(
			positionWS.xyz, normalWS, needsBvh, lightAbs, waterAbs, receiverAbs);
		if (any(pointValue > 0.0)) {
			pointColor = pointValue;
			needsPoint = needsBvh;
		}
	}

	const bool hasItem = needsDir || needsPoint;
	if (inBounds && !hasItem)
		ShoreCausticsResultRW[pix] = float4(dirColor + pointColor, 0.0);

	const uint groupIndex = (dispatchID.y & 7u) * 8u + (dispatchID.x & 7u);
	if (groupIndex == 0u)
		gShoreItemCount = 0u;
	GroupMemoryBarrierWithGroupSync();

	uint slot = 0u;
	if (inBounds && hasItem)
		InterlockedAdd(gShoreItemCount, 1u, slot);
	GroupMemoryBarrierWithGroupSync();

	if (groupIndex == 0u) {
		const uint count = gShoreItemCount;
		uint base = 0u;
		if (count > 0u)
			InterlockedAdd(ShoreCausticCountRW[0], count, base);
		gShoreItemBase = base;
	}
	GroupMemoryBarrierWithGroupSync();

	if (inBounds && hasItem)
		ShoreCausticQueueRW[gShoreItemBase + slot] = pix.y * dim.x + pix.x;
}
