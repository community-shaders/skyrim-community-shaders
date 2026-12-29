#include "Common/ColorManagement.hlsli"
#include "RTGI/Common.hlsli"
#include "RTGI/FarField.hlsli"

RWTexture2DArray<float4> FilteredSkyRW : register(u0);  // One mip

namespace RTGI
{
	TextureCube<float3> SkyTexture : register(t10);

	float3 SkyColor(float3 direction, float mip)
	{
		return max(0.0, ColorManagement::SceneToLinear(SkyTexture.SampleLevel(LinearClampSampler, direction, mip)));
	}

	// Prefilters the sky for a GGX lobe by importance sampling, with a mip per sample that matches its solid angle
	float3 SkyLobe(float3 direction, float a2)
	{
		static const uint SAMPLES = 32;
		float2 size;
		float mips;
		SkyTexture.GetDimensions(0, size.x, size.y, mips);
		float3 x, y;
		Basis(direction, x, y);
		float3 sum = 0.0;
		float weightSum = 0.0;
		[loop] for (uint i = 0; i < SAMPLES; i++)
		{
			float u = (float(i) + 0.5) / float(SAMPLES);
			float2 turn;
			sincos(Math::TAU * frac(float(i) * 0.61803399), turn.y, turn.x);
			float cosine2 = (1.0 - u) / (1.0 + (a2 - 1.0) * u);
			float cosine = sqrt(cosine2);
			float3 halfway = (x * turn.x + y * turn.y) * sqrt(saturate(1.0 - cosine2)) + direction * cosine;
			float3 light = 2.0 * cosine * halfway - direction;
			float weight = dot(direction, light);
			if (weight <= 0.0)
				continue;
			float d = cosine2 * (a2 - 1.0) + 1.0;
			float density = a2 / (Math::PI * d * d) * 0.25;
			float texels = 6.0 * size.x * size.x / (4.0 * Math::PI * float(SAMPLES) * density);
			sum += weight * SkyColor(light, clamp(0.5 * log2(max(texels, 1.0)) + 1.0, 0.0, mips - 1.0));
			weightSum += weight;
		}
		return sum / max(weightSum, 1e-6);
	}
}

// Mips are evenly spaced in roughness
[numthreads(8, 8, 1)] void main(uint3 texel : SV_DispatchThreadID) {
	texel.z += RTGI::SkyFace;
	float2 source, target;
	float mips, faces;
	RTGI::SkyTexture.GetDimensions(0, source.x, source.y, mips);
	FilteredSkyRW.GetDimensions(target.x, target.y, faces);
	if (any(float2(texel.xy) >= target))
		return;
	float3 direction = RTGI::CubeDirection(texel, target.x);
	float roughness = round(log2(source.x / target.x)) / RTGI::LAST_CUBE_MIP;
	float3 color;
	if (roughness == 0.0)
		color = RTGI::SkyColor(direction, 0.0);
	else
		color = RTGI::SkyLobe(direction, pow(roughness, 4.0));
	FilteredSkyRW[texel] = float4(color, RTGI::SkyScale);
}
