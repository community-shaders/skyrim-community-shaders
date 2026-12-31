#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

#if !defined(GAME_AMBIENT)
TextureCube<float4> EnvTexture : register(t0);
#endif
RWTexture2D<sh2> IBLTexture : register(u0);

SamplerState LinearSampler : register(s0);

float3 SampleRadiance(float3 direction)
{
#if defined(GAME_AMBIENT)
	// Without RTGI nothing knows the surroundings, and the game's ambient light stands in for theirs. Light from all
	// around a surface that adds up to what it receives varies more with direction, by three halves
	const float3 facing = Color::Ambient(max(0.0, SharedData::GetAmbient(direction)));
	const float3 mean = 0.5 * (facing + Color::Ambient(max(0.0, SharedData::GetAmbient(-direction))));
	return max(0.0, lerp(mean, facing, 1.5));
#else
	return EnvTexture.SampleLevel(LinearSampler, direction, 0).xyz;
#endif
}

// 16x16 threads, each integrating a 4x4 patch: single point samples alias small bright
// features (sunlit cloud edges) into a biased, flickering SH.
#define AXIS_SAMPLE_COUNT 16
#define TOTAL_SAMPLES (AXIS_SAMPLE_COUNT * AXIS_SAMPLE_COUNT)
#define AXIS_SUBSAMPLE_COUNT 4

// Shared memory for parallel reduction - each thread gets its own slot
groupshared sh2 sharedR[TOTAL_SAMPLES];
groupshared sh2 sharedG[TOTAL_SAMPLES];
groupshared sh2 sharedB[TOTAL_SAMPLES];

// Parallelize computation: 16x16 = 256 threads, one patch each
[numthreads(AXIS_SAMPLE_COUNT, AXIS_SAMPLE_COUNT, 1)] void main(uint3 dispatchID : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	// Note: No bounds check needed since we dispatch exactly AXIS_SAMPLE_COUNT x AXIS_SAMPLE_COUNT threads
	uint az = dispatchID.x;
	uint ze = dispatchID.y;

	const float rcpAxisSampleCount = rcp((float)AXIS_SAMPLE_COUNT);
	const float rcpAxisSubsampleCount = rcp((float)AXIS_SUBSAMPLE_COUNT);
	const float shFactor = 4.0 * Math::PI * rcpAxisSampleCount * rcpAxisSampleCount * rcpAxisSubsampleCount * rcpAxisSubsampleCount;

	sh2 contributionR = SphericalHarmonics::Zero();
	sh2 contributionG = SphericalHarmonics::Zero();
	sh2 contributionB = SphericalHarmonics::Zero();
	[unroll] for (uint sy = 0; sy < AXIS_SUBSAMPLE_COUNT; ++sy)
	{
		[unroll] for (uint sx = 0; sx < AXIS_SUBSAMPLE_COUNT; ++sx)
		{
			float3 rayDir = SphericalHarmonics::GetUniformSphereCellSample(uint2(az, ze), uint2(sx, sy), AXIS_SAMPLE_COUNT, AXIS_SUBSAMPLE_COUNT);
			float3 color = SampleRadiance(-rayDir);
			sh2 sh = SphericalHarmonics::Evaluate(rayDir);
			contributionR = SphericalHarmonics::Add(contributionR, SphericalHarmonics::Scale(sh, color.r * shFactor));
			contributionG = SphericalHarmonics::Add(contributionG, SphericalHarmonics::Scale(sh, color.g * shFactor));
			contributionB = SphericalHarmonics::Add(contributionB, SphericalHarmonics::Scale(sh, color.b * shFactor));
		}
	}

	// Store each thread's contribution in shared memory
	sharedR[groupIndex] = contributionR;
	sharedG[groupIndex] = contributionG;
	sharedB[groupIndex] = contributionB;

	GroupMemoryBarrierWithGroupSync();

	// Parallel reduction using tree-based approach (compatible with DirectX 11)
	// Reduce 256 values down to 1 using logarithmic steps
	[unroll] for (uint stride = TOTAL_SAMPLES / 2; stride > 0; stride >>= 1)
	{
		if (groupIndex < stride) {
			sharedR[groupIndex] = SphericalHarmonics::Add(sharedR[groupIndex], sharedR[groupIndex + stride]);
			sharedG[groupIndex] = SphericalHarmonics::Add(sharedG[groupIndex], sharedG[groupIndex + stride]);
			sharedB[groupIndex] = SphericalHarmonics::Add(sharedB[groupIndex], sharedB[groupIndex + stride]);
		}
		GroupMemoryBarrierWithGroupSync();
	}

	// Only first thread writes the final accumulated result
	if (groupIndex == 0) {
		IBLTexture[int2(0, 0)] = sharedR[0];
		IBLTexture[int2(1, 0)] = sharedG[0];
		IBLTexture[int2(2, 0)] = sharedB[0];

		// Texel 3 caches the DALC-to-IBL ratio for later lighting passes.
		// RTGI adds lightning to what its probes light, see FlashReaching
		float3 dalcReference = Color::Ambient(max(0.0f, SharedData::GetAmbient(0.0f) - (SharedData::iblSettings.ProbesLight ? SharedData::GetFlash(0.0f) : 0.0f)));
		float3 iblReference = float3(
								  SphericalHarmonics::SHHallucinateZH3Irradiance(sharedR[0], 0.0f),
								  SphericalHarmonics::SHHallucinateZH3Irradiance(sharedG[0], 0.0f),
								  SphericalHarmonics::SHHallucinateZH3Irradiance(sharedB[0], 0.0f)) /
		                      Math::PI;

		float3 iblRatio;
		if (SharedData::iblSettings.DALCMode == 1) {
			iblRatio = dalcReference / max(iblReference, 0.001f);
		} else {
			float dalcLuminance = Color::RGBToLuminance(dalcReference);
			float iblLuminance = Color::RGBToLuminance(iblReference);
			iblRatio = (iblLuminance > 0.001f) ? dalcLuminance / iblLuminance : 1.0f;
		}
		IBLTexture[int2(3, 0)] = float4(lerp(1.0f, iblRatio, SharedData::iblSettings.DALCAmount), 1.0f);
	}
}
