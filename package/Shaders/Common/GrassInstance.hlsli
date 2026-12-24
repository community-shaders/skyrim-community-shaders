#ifndef __GRASS_INSTANCE_DEPENDENCY_HLSL__
#define __GRASS_INSTANCE_DEPENDENCY_HLSL__

#include "Common/Math.hlsli"

namespace GrassInstance
{
	static const uint Stride = 16;

	static const uint RecordStride = 32;
	static const uint LightingStride = 8;

	// Metadata packs 12-bit unorm fade, 4 bits of flags and the size variance as a half.
	static const uint RecordFadeMask = 0xFFFu;
	static const uint RecordFlagsShift = 12;
	static const uint RecordFlagsMask = 0xFu;

	// Flags select collision, simple shading and the LOD tier (0 = full, 1 = middle, 2 = far).
	static const uint FlagCollision = 1;
	static const uint FlagSimpleShading = 2;
	static const uint FlagTierShift = 2;

	// Each group contains up to 64 contiguous instances from one slice.
	struct CullGroup
	{
		float3 Origin;
		float FadeStart;
		uint SourceStart;
		uint Count;
	};

	// This group count selects the engine's instance stream.
	static const uint VanillaDrawMarker = 0xFFFFFFFF;

	uint PackMeta(float fade, uint flags, float sizeVariance)
	{
		return (uint)round(saturate(fade) * RecordFadeMask) | (flags << RecordFlagsShift) | (f32tof16(sizeVariance) << 16);
	}

	void UnpackMeta(uint meta, out float fade, out uint flags, out float sizeVariance)
	{
		fade = (float)(meta & RecordFadeMask) / RecordFadeMask;
		flags = (meta >> RecordFlagsShift) & RecordFlagsMask;
		sizeVariance = f16tof32(meta >> 16);
	}

	/** @brief Packs a rotation quaternion as four 16-bit snorm components. */
	uint2 PackRotation(float4 q)
	{
		const int4 bits = (int4)round(q * 32767.0);
		return uint2(bits.xz & 0xFFFF) | uint2(bits.yw << 16);
	}

	float4 UnpackRotation(uint2 packed)
	{
		return float4(asint(uint4(packed.x << 16, packed.x, packed.y << 16, packed.y)) >> 16) * (1.0 / 32767.0);
	}

	/** @brief Rotates a vector by a quaternion. Explicit mads round the same way in every pass. */
	float3 Rotate(float4 q, float3 v)
	{
		const float3 t = 2.0 * mad(q.yzx, v.zxy, -(q.zxy * v.yzx));
		return mad(q.w, t, v) + mad(q.yzx, t.zxy, -(q.zxy * t.yzx));
	}

	struct InstanceLighting
	{
		float3 sunAttenuation;
		float4 skylightingSH;
		float skylightingShadowVisibility;
	};

	// Unoccluded skylighting SH exceeds half precision.
	static const float RecordHalfLimit = 60000.0;

	uint PackRecordHalf2(float2 v)
	{
		const float2 clamped = clamp(v, -RecordHalfLimit, RecordHalfLimit);
		return f32tof16(clamped.x) | (f32tof16(clamped.y) << 16);
	}

	float2 UnpackRecordHalf2(uint packed)
	{
		return float2(f16tof32(packed & 0xFFFFu), f16tof32(packed >> 16));
	}

	/** @brief Packs square-root encoded sun attenuation and visibility as 8-bit unorm, and SH as halves. */
	uint3 PackLighting(InstanceLighting lighting)
	{
		const uint4 bytes = (uint4)round(saturate(float4(sqrt(saturate(lighting.sunAttenuation)), lighting.skylightingShadowVisibility)) * 255.0);
		return uint3(
			bytes.x | (bytes.y << 8) | (bytes.z << 16) | (bytes.w << 24),
			PackRecordHalf2(lighting.skylightingSH.xy),
			PackRecordHalf2(lighting.skylightingSH.zw));
	}

	InstanceLighting UnpackLighting(uint3 packed)
	{
		InstanceLighting lighting;
		const float4 bytes = float4(packed.x & 0xFFu, (packed.x >> 8) & 0xFFu, (packed.x >> 16) & 0xFFu, packed.x >> 24) / 255.0;
		lighting.sunAttenuation = bytes.xyz * bytes.xyz;
		lighting.skylightingShadowVisibility = bytes.w;
		lighting.skylightingSH = float4(UnpackRecordHalf2(packed.y), UnpackRecordHalf2(packed.z));

		return lighting;
	}

	float WindScalar(float2 localXY, float timer)
	{
		const float phase = 0.4 * ((localXY.x + localXY.y) * -0.0078125 + timer);
		float sine, cosine;
		sincos(phase, sine, cosine);

		const float cosineTerm = 0.2 * cos(Math::PI * cosine);
		const float sineTerm = sin(Math::PI * sine);
		const float harmonicTerm = sin(Math::TAU * sine);

		return (sineTerm + harmonicTerm) * 0.3 + cosineTerm;
	}

	float DecodeQuaternionComponent(uint bits)
	{
		return ((float)(bits & 0x7FFF) - 16384.0) * (0.70710678 / 16383.0);
	}

	void DecodePosScale(uint4 packed, out float3 localPos, out float sizeVariance)
	{
		localPos = float3(f16tof32(packed.x), f16tof32(packed.x >> 16), f16tof32(packed.y));
		sizeVariance = f16tof32(packed.w >> 16);
	}

	float4 DecodeQuaternion(uint packedZ, uint packedW)
	{
		const float a = DecodeQuaternionComponent(packedZ);
		const float b = DecodeQuaternionComponent(packedZ >> 15);
		const float c = DecodeQuaternionComponent(packedW);

		// The omitted quaternion component is the largest and nonnegative.
		const float big = sqrt(saturate(1.0 - a * a - b * b - c * c));
		const uint omitted = packedZ >> 30;
		return omitted == 0 ? float4(big, a, b, c) : omitted == 1 ? float4(a, big, b, c) :
		                                         omitted == 2     ? float4(a, b, big, c) :
		                                                            float4(a, b, c, big);
	}

	float3 GetUpVector(float4 q)
	{
		return float3(2.0 * (q.x * q.z + q.y * q.w), 2.0 * (q.y * q.z - q.x * q.w), 1.0 - 2.0 * (q.x * q.x + q.y * q.y));
	}
}

#if defined(GRASS_INSTANCE_LIGHTING)
// Registers match VanillaBinding::BindGrassLighting.
SamplerState LinearSampler : register(s0);
#	define SampColorSampler LinearSampler
#	define PS_LINEAR_SHADOW_SAMPLER
#	if defined(SKYLIGHTING)
SamplerState SampSkylightingWrap : register(s1);
#		define SKYLIGHTING_PROBE_REGISTER t50
#		define SKYLIGHTING_COVERAGE_REGISTER t51
#		define SKYLIGHTING_ZENITH_REGISTER t52
#		define SKYLIGHTING_SHADOW_VIS
#		define SKYLIGHTING_LINEAR_WRAP_SAMPLER SampSkylightingWrap
#	endif

#	include "Common/FrameBuffer.hlsli"
#	include "Common/SharedData.hlsli"
#	if defined(SKYLIGHTING)
#		include "Skylighting/Skylighting.hlsli"
#	endif
#	if defined(EXP_HEIGHT_FOG)
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif
#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif
#	include "Common/ShadowSampling.hlsli"

namespace GrassInstance
{
	/** @brief Height fog, atmosphere, cloud and world shadow attenuation. @param cameraPos Origin of eyeRel, which PerFrame may not match during culling. */
	float3 GetSunAttenuation(float3 eyeRel, float3 cameraPos, SamplerState linearClamp)
	{
		float3 attenuation = 1.0;
#	if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled)
			attenuation *= ExponentialHeightFog::GetSunlightFogAttenuation(eyeRel, cameraPos);
#	endif
#	if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			attenuation *= PhysSky::SampleDirLightTr(linearClamp) * PhysSky::GetDirlightTransmittance(eyeRel + cameraPos, linearClamp, true);
#	endif
		if (!SharedData::InInterior)
			attenuation *= ShadowSampling::GetWorldShadow(eyeRel, cameraPos);

		return attenuation;
	}

#	if defined(SKYLIGHTING)
	/** @brief Skylighting SH and sun visibility. Vanilla grass biases upward and ignores the visibility. */
	sh2 SampleSkylighting(float3 eyeRel, float3 probeNormal, out float shadowVisibility, bool simpleShading = false)
	{
		shadowVisibility = 1.0;
#		if defined(GRASS_LIGHTING)
		const bool sampleShadow = true;
#		else
		const bool sampleShadow = false;
		probeNormal.z = abs(probeNormal.z);
#		endif

		sh2 result;
		[branch] if (simpleShading)
			result = Skylighting::SampleFast(eyeRel, shadowVisibility, sampleShadow);
		else result = Skylighting::Sample(eyeRel, probeNormal, shadowVisibility, sampleShadow);

		return result;
	}
#	endif
}
#endif  // GRASS_INSTANCE_LIGHTING

#endif  // __GRASS_INSTANCE_DEPENDENCY_HLSL__
