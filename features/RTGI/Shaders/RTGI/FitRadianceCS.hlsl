#include "RTGI/Harmonics.hlsli"

// Fits the coefficients of Harmonics.hlsli to the map with the light of each updated probe: the light of a fixed set of lobes, then
// the least squares solution for its logarithm. The CPU has prepared both as matrices, see RTGI.cpp
StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<float4> LobeWeights : register(t1);  // Share of each texel in each lobe, four at a time
StructuredBuffer<uint> ProbeInfo : register(t2);
StructuredBuffer<float4> Solution : register(t3);  // Of each lobe in each coefficient, likewise
Texture2D<float3> RadianceAtlas : register(t18);
Texture2D<unorm float> SkyAtlas : register(t22);
RWStructuredBuffer<uint4> HarmonicsRW : register(u0);

namespace RTGI
{
	static const uint LOBES = 512;  // Mirrors kLobes in RTGI.cpp
	static const uint TEXELS = RADIANCE_TEXELS * RADIANCE_TEXELS;
	static const float4 LEAST = float4(1e-4, 1e-4, 1e-4, 1e-3);  // Of the light, and of the sky. The logarithm needs some
}

groupshared float4 GroupTexels[RTGI::TEXELS];  // Radiance, and the visibility of the sky
groupshared float4 GroupLobes[RTGI::LOBES];    // Logarithms
groupshared uint4 GroupPacked[RTGI::HARMONICS];

[numthreads(RTGI::LOBES, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	uint entry = groupID.x, probe = RTGI::ListedProbe(TraceList[entry]), count = RTGI::RayCount(TraceList[0]), i;
	uint2 corner = RTGI::ProbeTile(probe) * RTGI::RADIANCE_TEXELS;
	// Skipped entries cannot return before the last barrier, so their loops have no turns
	bool used = entry < RTGI::MOST_RAYS / count && !(ProbeInfo[probe] & RTGI::PROBE_INACTIVE);
	uint texels = used ? RTGI::TEXELS : 0, lobes = used ? RTGI::LOBES : 0;
	[loop] for (i = thread; i < texels; i += RTGI::LOBES)
	{
		uint2 texel = corner + uint2(i % RTGI::RADIANCE_TEXELS, i / RTGI::RADIANCE_TEXELS);
		GroupTexels[i] = float4(RadianceAtlas[texel], SkyAtlas[texel]);
	}
	GroupMemoryBarrierWithGroupSync();
	float4 sum = 0.0;
	[loop] for (i = 0; i < texels; i += 4)
		sum += mul(LobeWeights[(thread * RTGI::TEXELS + i) / 4], float4x4(GroupTexels[i], GroupTexels[i + 1], GroupTexels[i + 2], GroupTexels[i + 3]));
	GroupLobes[thread] = log(max(sum, RTGI::LEAST));
	GroupMemoryBarrierWithGroupSync();
	if (thread < RTGI::HARMONICS) {
		float4 fitted = 0.0;
		[loop] for (i = 0; i < lobes; i += 4)
			fitted += mul(Solution[(thread * RTGI::LOBES + i) / 4], float4x4(GroupLobes[i], GroupLobes[i + 1], GroupLobes[i + 2], GroupLobes[i + 3]));
		GroupPacked[thread] = f32tof16(fitted);
	}
	GroupMemoryBarrierWithGroupSync();
	if (thread >= RTGI::HARMONIC_WORDS || !used)
		return;
	uint4 word;
	if (thread == RTGI::HARMONIC_WORDS - 1)
		word = GroupPacked[RTGI::HARMONICS - 1] | uint4(RTGI::HARMONICS_FITTED, 0, 0, 0);
	else {
		uint first = thread / 4 * 8, channel = thread % 4;
		[unroll] for (i = 0; i < 4; i++)
			word[i] = GroupPacked[first + 2 * i][channel] | GroupPacked[first + 2 * i + 1][channel] << 16;
	}
	HarmonicsRW[probe * RTGI::HARMONIC_WORDS + thread] = word;
}
