#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#include "Common/DCLFObjects.hlsli"
#include "Common/Game.hlsli"
#include "Common/NamespacedCBuffer.hlsli"
#include "Common/OrgResources.hlsli"
#include "LightLimitFix/Attenuation.hlsli"

namespace LightLimitFix
{

#include "LightLimitFix/Common.hlsli"

#if defined(CS_ORG_BINDLESS) && defined(ORG_HEADER_RESOURCES)
	// An ORG pass shader (ORG_HEADER_RESOURCES): the draw's room and eye are a latch region, an EXTERN_LATCH entry of the
	// shader's resource list (Common/OrgResources.hlsli), with the cbuffer's layout. The names below read it.
	struct StrictLightDataValues
	{
		uint pad0;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;
	};
	ORG_RESOURCE(LATCH, StrictLightDataValues, StrictLightData, 3)
	static const int RoomIndex = StrictLightData.RoomIndex;
	static const uint ShadowBitMask = StrictLightData.ShadowBitMask;
	static const uint FirstPerson = StrictLightData.FirstPerson;
	static const float4 WorldEyePosition = StrictLightData.WorldEyePosition;
	int RoomIndexOf() { return RoomIndex; }
	uint ShadowBitMaskOf() { return ShadowBitMask; }
#else
	cbuffer StrictLightData : register(b3)
	{
		uint NSCB(LightLimitFix, pad0);
		int NSCB(LightLimitFix, RoomIndex);
		uint NSCB(LightLimitFix, ShadowBitMask);
		uint NSCB(LightLimitFix, FirstPerson);
		float4 NSCB(LightLimitFix, WorldEyePosition);
	};
#	if defined(DCLF_BINDLESS)
	// Drawcall Limit Fix gives these two per object. Read them where used: a plain draw's object word (DCLF_PULLED) is loaded after
	// statics are initialised.
	int RoomIndexOf() { return DCLFObjects[DCLFObjectIndex].RoomIndex; }
	// The shadow lights are the draw's, selected by BuildDrawsCS this frame (the object word), not the record's; as the host shader
	// narrows them (Lighting.hlsl: none for a pass without DefShadow).
#		if defined(DCLF_SHADOW_LIGHT_MASK)
	uint ShadowBitMaskOf() { return DCLF_SHADOW_LIGHT_MASK; }
#		else
	uint ShadowBitMaskOf() { return DCLFLocalShadowMask; }
#		endif
#	else
	NSCB_ALIAS(LightLimitFix, int, RoomIndex)
	NSCB_ALIAS(LightLimitFix, uint, ShadowBitMask)
	int RoomIndexOf() { return RoomIndex; }
	uint ShadowBitMaskOf() { return ShadowBitMask; }
#	endif  // DCLF_BINDLESS
	NSCB_ALIAS(LightLimitFix, uint, FirstPerson)
	NSCB_ALIAS(LightLimitFix, float4, WorldEyePosition)
#endif      // CS_ORG_BINDLESS && ORG_HEADER_RESOURCES

	ORG_HEADER_SRV(StructuredBuffer<Light>, lights, 35)
	ORG_HEADER_SRV(StructuredBuffer<uint>, lightList, 36)       //MAX_CLUSTER_LIGHTS * 16^3
	ORG_HEADER_SRV(StructuredBuffer<LightGrid>, lightGrid, 37)  //16^3

	struct LocalShadowData
	{
		column_major float4x4 ShadowProj;
		float4 Params;   // x: 0 spot / 1 hemisphere / 2 omni, y: radius (<= 0 = no data), z: depth bias, w: fade-in
		float4 Params2;  // x: spot cone falloff exponent, y: skinned receiver offset toward the light
		float4 Origin;
	};

	static const uint LOCAL_SHADOW_TYPE_SPOT = 0;
	static const uint LOCAL_SHADOW_TYPE_HEMISPHERE = 1;
	static const uint LOCAL_SHADOW_TYPE_OMNI = 2;

	ORG_HEADER_SRV(StructuredBuffer<LocalShadowData>, LocalShadows, 102)
	ORG_HEADER_SRV(Texture2DArray<float>, LocalShadowMaps, 103)

	bool GetClusterIndex(in float2 uv, in float z, inout uint clusterIndex)
	{
		const uint3 clusterSize = SharedData::lightLimitFixSettings.ClusterSize.xyz;

		if (!FrameBuffer::FrameParams.y)  // Fix first person lights
			uv = 0.5;

		z = max(z, SharedData::CameraData.y);

		uint clusterZ = log(z / SharedData::CameraData.y) * clusterSize.z / log(SharedData::CameraData.x / SharedData::CameraData.y);
		uint3 cluster = uint3(uint2(uv * clusterSize.xy), clusterZ);

		// Bounds validation to prevent out-of-range cluster indices
		if (any(cluster >= clusterSize))
			return false;

		clusterIndex = cluster.x + (clusterSize.x * cluster.y) + (clusterSize.x * clusterSize.y * cluster.z);
		return true;
	}

	static const uint ROOM_FLAG_COUNT = 128;  // Bits in Light::roomFlags

	bool IsLightIgnored(Light light)
	{
		if (light.lightFlags & LightLimitFix::LightFlags::Shadow) {
			return !(ShadowBitMaskOf() & (1 << light.shadowLightIndex));
		}

		// The unsigned compare also rejects -1, which means no room
		const int roomIndex = RoomIndexOf();
		if (!(light.lightFlags & LightFlags::PortalStrict) || (uint)roomIndex >= ROOM_FLAG_COUNT)
			return false;

		// Index the word directly: NVIDIA drivers miscompile an unrolled loop here in unoptimized shaders
		return !(light.roomFlags[(uint)roomIndex >> 5] & (1u << (roomIndex & 31)));
	}

	float2x2 GetShadowRotationMatrix(float noise)
	{
		float angle = noise * Math::TAU;
		float sinAngle, cosAngle;
		sincos(angle, sinAngle, cosAngle);
		return float2x2(cosAngle, sinAngle, -sinAngle, cosAngle);
	}

	/** @brief Bilinear PCF tap equivalent to SampleCmpLevelZero; the host shaders have no comparison sampler bound, so this uses Gather. */
	float SampleLocalShadowTap(Texture2DArray<float> shadowMaps, SamplerState samp, uint slice, float2 uv, float receiverDepth, float texel)
	{
		float2 texelPosition = uv / texel - 0.5;
		float2 weight = frac(texelPosition);
		float4 lit = float4(shadowMaps.GatherRed(samp, float3((floor(texelPosition) + 1.0) * texel, slice)) >= receiverDepth);
		return lerp(lerp(lit.w, lit.z, weight.x), lerp(lit.x, lit.y, weight.x), weight.y);
	}

	// A paraboloid half maps its hemisphere inside the unit disc of q = 2 * uv - 1 (per half when
	// omni stacks two halves vertically). Outside the disc the map holds no depth and reads as lit,
	// so PCF taps that fall past the rim are pulled back onto it.
	float2 ClampToParaboloidRim(float2 uv, bool omni, bool lowerHalf, float rimRadius)
	{
		float2 q = float2(2.0 * uv.x - 1.0, omni ? (lowerHalf ? 3.0 - 4.0 * uv.y : 4.0 * uv.y - 1.0) : 2.0 * uv.y - 1.0);
		float q2 = dot(q, q);
		float2 clamped = uv;
		[branch] if (q2 > rimRadius * rimRadius)
		{
			q *= rimRadius * rsqrt(q2);
			clamped = float2(q.x * 0.5 + 0.5, omni ? (lowerHalf ? 3.0 - q.y : q.y + 1.0) * 0.25 : q.y * 0.5 + 0.5);
		}
		return clamped;
	}

	float SampleLocalShadowPCF(Texture2DArray<float> shadowMaps, SamplerState samp, uint slice, float2 uv, float receiverDepth, float noise, float2 clampMin, float2 clampMax, float texel, uint sampleCount, float radiusUV,
		bool paraboloid = false, bool omni = false, bool lowerHalf = false)
	{
		float shadow = 0.0;
		// One texel inside the rim; omni halves are half as tall, so a texel spans twice as much of q.y
		const float rimRadius = 1.0 - (omni ? 4.0 : 2.0) * texel;
		[branch] if (sampleCount <= 1)
		{
			float2 tapUV = paraboloid ? ClampToParaboloidRim(uv, omni, lowerHalf, rimRadius) : uv;
			shadow = SampleLocalShadowTap(shadowMaps, samp, slice, clamp(tapUV, clampMin, clampMax), receiverDepth, texel);
		}
		else
		{
			const float2x2 rotationMatrix = GetShadowRotationMatrix(noise);
			const uint stride = sampleCount >= 8 ? 1 : 2;
			float sum = 0.0;
			// Unrolled, so that each tap's offset is a constant. Indexing the table costs more than the longer code.
			[unroll] for (uint i = 0; i < 8; ++i)
			{
				[branch] if (stride == 2 && (i & 1) != 0) continue;
				float2 tapUV = uv + mul(Random::SpiralSampleOffset8(i), rotationMatrix) * radiusUV;
				if (paraboloid)
					tapUV = ClampToParaboloidRim(tapUV, omni, lowerHalf, rimRadius);
				sum += SampleLocalShadowTap(shadowMaps, samp, slice, clamp(tapUV, clampMin, clampMax), receiverDepth, texel);
			}
			shadow = sum * (stride == 1 ? 0.125 : 0.25);
		}
		return shadow;
	}

	// positionLS is the position through ShadowProj, which takes it relative to Origin. params and coneExponent are the data's Params and
	// Params2.x. Both kinds of map share one filter call, since the unrolled taps are most of the code.
	float SampleLocalShadow(Texture2DArray<float> shadowMaps, SamplerState samp, uint slice, float4 positionLS, float4 params, float coneExponent, float noise, float texel, uint sampleCount, float radiusUV, float backHalfShadow)
	{
		bool sampled = false;
		float unsampled = 1.0;
		float2 uv = 0.0;
		float receiverDepth = 0.0;
		float2 clampMin = texel;
		float2 clampMax = 1.0 - texel;
		bool paraboloid = false;
		bool omni = false;
		bool lowerHalf = false;
		float spotFalloff = 1.0;

		const uint shadowType = (uint)params.x;
		[branch] if (shadowType == LOCAL_SHADOW_TYPE_SPOT)
		{
			// The vanilla mask only draws the frustum volume: behind the light and outside the cone is dark.
			unsampled = 0.0;
			[branch] if (positionLS.w > 1e-4)
			{
				positionLS.xyz /= positionLS.w;
				[branch] if (all(abs(positionLS.xy) < 1.0) && positionLS.z >= 0.0)
				{
					sampled = true;
					uv = positionLS.xy * 0.5 + 0.5;
					receiverDepth = positionLS.z - params.z;
					spotFalloff = saturate(1.0 - pow(length(positionLS.xy), coneExponent));
				}
			}
		}
		else
		{
			const bool isOmni = shadowType == LOCAL_SHADOW_TYPE_OMNI;
			const bool isLowerHalf = positionLS.z < -1.0;
			[branch] if (isOmni || !isLowerHalf)
			{
				float3 lightDirection = normalize(normalize(positionLS.xyz) + float3(0.0, 0.0, isLowerHalf ? -1.0 : 1.0));
				// Must keep the sign: the lower paraboloid half has a negative axis term, and the
				// flip it produces is what maps that hemisphere. Clamping to a positive epsilon
				// collapses the whole lower half onto one edge texel. Matches vanilla Utility.hlsl.
				float axialTerm = lightDirection.z;
				axialTerm = abs(axialTerm) < 1e-4 ? (axialTerm < 0.0 ? -1e-4 : 1e-4) : axialTerm;
				uv = lightDirection.xy / axialTerm * 0.5 + 0.5;
				if (isOmni) {
					uv.y = isLowerHalf ? 1.0 - 0.5 * uv.y : 0.5 * uv.y;
					clampMin.y = isLowerHalf ? 0.5 + texel : texel;
					clampMax.y = isLowerHalf ? 1.0 - texel : 0.5 - texel;
				}
				sampled = true;
				paraboloid = true;
				omni = isOmni;
				lowerHalf = isLowerHalf;
				receiverDepth = saturate(length(positionLS.xyz) / params.y) - params.z;
			}
			else
			{
				unsampled = backHalfShadow;
			}
		}

		return sampled ? SampleLocalShadowPCF(shadowMaps, samp, slice, uv, receiverDepth, noise, clampMin, clampMax, texel, sampleCount, radiusUV, paraboloid, omni, lowerHalf) * spotFalloff :
		                 unsampled;
	}

	// position is relative to eyePosition; each cached projection is relative to its own Origin.
	// Shadow behind a hemisphere light; Skyrim's vanilla mask leaves it lit.
	float GetLocalShadow(Texture2DArray<float> shadowMaps, SamplerState samp, LocalShadowData data, uint slice, float3 position, float3 eyePosition, float3 towardLight, bool skinnedReceiver, float noise, float texel, uint sampleCount, float radiusUV, float backHalfShadow = 1.0)
	{
		float rawShadow = 1.0;
		float fade = 0.0;

		[branch] if (data.Params.y > 0.0)
		{
			fade = data.Params.w;
			const float3 shadowPosition = position + (eyePosition - data.Origin.xyz) + towardLight * (skinnedReceiver ? data.Params2.y : 0.0);
			rawShadow = SampleLocalShadow(shadowMaps, samp, slice, mul(data.ShadowProj, float4(shadowPosition, 1.0)), data.Params, data.Params2.x, noise, texel, sampleCount, radiusUV, backHalfShadow);
		}

		return lerp(1.0, rawShadow, fade);
	}

	// The cached shadow of a slot. A light loop has little room in registers, so this reads the record piece by piece instead of
	// holding its 28 values at once.
	float GetLocalShadow(SamplerState samp, uint slice, float3 position, float3 eyePosition, float3 towardLight, bool skinnedReceiver, float noise, float backHalfShadow = 1.0)
	{
		float rawShadow = 1.0;
		float fade = 0.0;
		const float4 params = LocalShadows[slice].Params;

		[branch] if (params.y > 0.0)
		{
			fade = params.w;
			const float2 params2 = LocalShadows[slice].Params2.xy;
			const float3 shadowPosition = position + (eyePosition - LocalShadows[slice].Origin.xyz) + towardLight * (skinnedReceiver ? params2.y : 0.0);
			float4 positionLS = LocalShadows[slice].ShadowProj._m00_m10_m20_m30 * shadowPosition.x;
			positionLS = LocalShadows[slice].ShadowProj._m01_m11_m21_m31 * shadowPosition.y + positionLS;
			positionLS = LocalShadows[slice].ShadowProj._m02_m12_m22_m32 * shadowPosition.z + positionLS;
			positionLS += LocalShadows[slice].ShadowProj._m03_m13_m23_m33;
			rawShadow = SampleLocalShadow(LocalShadowMaps, samp, slice, positionLS, params, params2.x, noise,
				SharedData::lightLimitFixSettings.LocalShadowTexelSize, SharedData::lightLimitFixSettings.LocalShadowSamples, SharedData::lightLimitFixSettings.LocalShadowFilterRadius, backHalfShadow);
		}

		return lerp(1.0, rawShadow, fade);
	}

	// For receivers that skip a caster until it is cached: fades in the whole light, not just its shadow.
	float GetLocalShadowWithLightFade(SamplerState samp, uint slice, float3 position, float3 eyePosition, float3 towardLight, bool skinnedReceiver, float noise, float backHalfShadow = 1.0)
	{
		LocalShadowData data = LocalShadows[slice];
		const float fadeIn = data.Params.w;
		data.Params.w = 1.0;
		return fadeIn * GetLocalShadow(LocalShadowMaps, samp, data, slice, position, eyePosition, towardLight, skinnedReceiver, noise,
							SharedData::lightLimitFixSettings.LocalShadowTexelSize, SharedData::lightLimitFixSettings.LocalShadowSamples, SharedData::lightLimitFixSettings.LocalShadowFilterRadius, backHalfShadow);
	}
}
