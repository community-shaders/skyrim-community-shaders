#include "RTGI/Harmonics.hlsli"

// Fits the coefficients of Harmonics.hlsli to the map with the light of each updated probe: the light of a fixed set of lobes,
// then the solution of the least squares problem for its logarithm. The CPU has prepared both as matrices, see RTGI.cpp
StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<float4> LobeWeights : register(t1);  // Share of each texel in each lobe, four at a time
StructuredBuffer<uint> ProbeInfo : register(t2);
StructuredBuffer<float4> Solution : register(t3);  // Of each lobe in each coefficient, likewise
Texture2D<float3> RadianceAtlas : register(t18);
Texture2D<unorm float2> ReachAtlas : register(t22);
RWStructuredBuffer<uint4> HarmonicsRW : register(u0);

namespace RTGI
{
	static const uint LOBES = 512;  // Mirrors kLobes in RTGI.cpp
	static const uint TEXELS = RADIANCE_TEXELS * RADIANCE_TEXELS;
	static const float OFFSET = 2.0, LEAST_OFFSET = 1e-4;  // Of the mean light
}

groupshared float4 GroupTexels[RTGI::TEXELS];  // Radiance, and the visibility of the sky
groupshared float4 GroupLobes[RTGI::LOBES];
groupshared uint2 GroupPacked[RTGI::LIGHT_WORDS * 2];
groupshared float GroupDistances[RTGI::TEXELS];  // See EncodeReach
groupshared float GroupReach[RTGI::LOBES];
groupshared uint GroupPackedReach[RTGI::REACH_WORDS * 8];

[numthreads(RTGI::LOBES, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	uint entry = groupID.x, probe = RTGI::ListedProbe(TraceList[entry]), count = RTGI::RayCount(TraceList[0]), i;
	uint2 corner = RTGI::ProbeTile(probe) * RTGI::RADIANCE_TILE + 1;
	// Skipped entries cannot return before the last barrier, so their loops have no turns
	bool used = entry < RTGI::MOST_RAYS / count && !(ProbeInfo[probe] & RTGI::PROBE_INACTIVE) && !(TraceList[entry] & RTGI::LISTED_FINE);
	uint texels = used ? RTGI::TEXELS : 0, lobes = used ? RTGI::LOBES : 0;
	[loop] for (i = thread; i < texels; i += RTGI::LOBES)
	{
		uint2 texel = corner + uint2(i % RTGI::RADIANCE_TEXELS, i / RTGI::RADIANCE_TEXELS);
		float2 reach = ReachAtlas[texel];
		GroupTexels[i] = float4(RadianceAtlas[texel], reach.x);
		GroupDistances[i] = reach.y;
	}
	GroupMemoryBarrierWithGroupSync();
	float4 sum = 0.0;
	float range = 0.0;
	[loop] for (i = 0; i < texels; i += 4)
	{
		float4 weights = LobeWeights[(thread * RTGI::TEXELS + i) / 4];
		sum += mul(weights, float4x4(GroupTexels[i], GroupTexels[i + 1], GroupTexels[i + 2], GroupTexels[i + 3]));
		range += dot(weights, float4(GroupDistances[i], GroupDistances[i + 1], GroupDistances[i + 2], GroupDistances[i + 3]));
	}
	GroupLobes[thread] = sum;
	GroupReach[thread] = range;
	GroupMemoryBarrierWithGroupSync();
	if (thread <= RTGI::HARMONICS) {
		float4 mean = 0.0, fitted = 0.0;
		[loop] for (i = 0; i < lobes; i++)
			mean += GroupLobes[i] / float(RTGI::LOBES);
		float4 offset = RTGI::OFFSET * mean + RTGI::LEAST_OFFSET;
		if (thread < RTGI::HARMONICS)
			[loop] for (i = 0; i < lobes; i += 4)
				fitted += mul(Solution[(thread * RTGI::LOBES + i) / 4], log(float4x4(GroupLobes[i] + offset, GroupLobes[i + 1] + offset, GroupLobes[i + 2] + offset, GroupLobes[i + 3] + offset)));
		else
			fitted = offset;
		GroupPacked[thread] = RTGI::PackHarmonic(fitted);
	}
	if (thread < RTGI::REACH_WORDS * 8) {
		range = 0.0;
		if (thread < RTGI::HARMONICS)
			[loop] for (i = 0; i < lobes; i += 4)
				range += dot(Solution[(thread * RTGI::LOBES + i) / 4], float4(GroupReach[i], GroupReach[i + 1], GroupReach[i + 2], GroupReach[i + 3]));
		GroupPackedReach[thread] = f32tof16(range);
	}
	GroupMemoryBarrierWithGroupSync();
	if (thread >= RTGI::HARMONIC_WORDS || !used)
		return;
	uint4 word;
	if (thread < RTGI::LIGHT_WORDS)
		word = uint4(GroupPacked[2 * thread], GroupPacked[2 * thread + 1]);
	else {
		uint first = (thread - RTGI::LIGHT_WORDS) * 8;
		[unroll] for (i = 0; i < 4; i++)
			word[i] = GroupPackedReach[first + 2 * i] | GroupPackedReach[first + 2 * i + 1] << 16;
	}
	HarmonicsRW[probe * RTGI::HARMONIC_WORDS + thread] = word;
}
