#ifndef GRASS_LIGHTING_HLSLI
#define GRASS_LIGHTING_HLSLI

#include "Common/PBRMath.hlsli"

namespace GrassLighting
{
	void GetSubsurfaceAlbedos(float3 albedo, float amount, float balance,
		out float3 reflectionAlbedo, out float3 frontTransmissionAlbedo, out float3 backTransmissionAlbedo)
	{
		float reflectionWeight;
		PBR::GetThinSurfaceSubsurfaceAlbedos(albedo, albedo, 1.0 - 0.5 * saturate(amount), balance,
			reflectionWeight, frontTransmissionAlbedo, backTransmissionAlbedo);
		reflectionAlbedo = albedo * reflectionWeight;
	}

	float3 GetLightSpecularInput(float3 L, float3 V, float3 N, float3 lightColor, float shininess, float2 disk = float2(0.0, 1.0))
	{
		float3 H = normalize(V + LightDisk::SpecularDirection(N, V, L, disk));
		// log2(0) times a zero shininess is NaN
		float HdotN = max(saturate(dot(H, N)), 1e-6);

		float lightColorMultiplier = exp2(shininess * log2(HdotN)) * LightDisk::PowerLobeNormalization(0.25 * shininess, disk);
		return lightColor * lightColorMultiplier.xxx;
	}

	float GetCanopyVisibility(float canopyHeight)
	{
		return 1.0 - SharedData::grassLightingSettings.CanopyOcclusion * (1.0 - saturate(canopyHeight));
	}

	// Bend within the normal's tangent plane to avoid hemisphere flips and cancellation.
	float3 GetClumpBlendedNormal(float3 bladeNormal, float3 clumpNormal)
	{
		float3 bend = clumpNormal - bladeNormal * dot(bladeNormal, clumpNormal);
		return normalize(bladeNormal + bend * saturate(SharedData::grassLightingSettings.ClumpShading));
	}

	// Clump occlusion must not depend on which side of a blade faces the light.
	float GetClumpLightVisibility(float3 clumpNormal, float3 L)
	{
		return lerp(1.0, saturate(dot(clumpNormal, L) * 0.5 + 0.5), SharedData::grassLightingSettings.ClumpShading);
	}

	float3 TransformNormal(float3 normal)
	{
		return normal * 2 + -1.0.xxx;
	}

	// http://www.thetenthplanet.de/archives/1180
	// dp1, dp2, duv1 and duv2 are the screen derivatives of the position and the UV: the edge vectors of the pixel triangle.
	float3x3 CalculateTBN(float3 N, float3 dp1, float3 dp2, float2 duv1, float2 duv2)
	{
		// solve the linear system
		float3 dp2perp = cross(dp2, N);
		float3 dp1perp = cross(N, dp1);
		float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
		float3 B = dp2perp * duv1.y + dp1perp * duv2.y;

		// construct a scale-invariant frame
		float maxLengthSq = max(dot(T, T), dot(B, B));
		float invmax = rsqrt(maxLengthSq == 0.0 ? 1.0 : maxLengthSq);
		return float3x3(T * invmax, B * invmax, N);
	}

	float3x3 CalculateTBN(float3 N, float3 p, float2 uv)
	{
		return CalculateTBN(N, ddx_coarse(p), ddy_coarse(p), ddx_coarse(uv), ddy_coarse(uv));
	}
}

#endif
