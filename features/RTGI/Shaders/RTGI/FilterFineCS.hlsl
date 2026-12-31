#include "RTGI/Fine.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
Texture2D<float3> SharpRadiance : register(t18);  // The first mip alone, like the next
Texture2D<unorm float2> SharpReach : register(t22);
RWTexture2D<float3> RadianceRW[RTGI::FINE_SMALLEST] : register(u0);  // The other mips
RWTexture2D<unorm float2> ReachRW[RTGI::FINE_SMALLEST] : register(u2);

namespace RTGI
{
	static const uint THREADS = 256;

	// Light and reach of a map over a GGX lobe, by importance sampling. The places are the same in every update, so nothing flickers
	void Lobe(uint2 corner, uint texels, float3 direction, float a2, uint samples, out float3 radiance, out float2 reach)
	{
		float3 x, y;
		Basis(direction, x, y);
		radiance = 0.0;
		reach = 0.0;
		float weightSum = 0.0;
		[loop] for (uint i = 0; i < samples; i++)
		{
			float u = (float(i) + 0.5) / float(samples);
			float2 turn;
			sincos(Math::TAU * frac(float(i) * 0.61803399), turn.y, turn.x);
			float cosine2 = (1.0 - u) / (1.0 + (a2 - 1.0) * u), cosine = sqrt(cosine2);
			float3 halfway = (x * turn.x + y * turn.y) * sqrt(saturate(1.0 - cosine2)) + direction * cosine;
			float3 toward = 2.0 * cosine * halfway - direction;
			float weight = max(dot(direction, toward), 0.0);
			float2 place = FinePlace(corner, texels, 0, OctEncode(toward) * 0.5 + 0.5);
			radiance += weight * SharpRadiance.SampleLevel(LinearClampSampler, place, 0);
			reach += weight * SharpReach.SampleLevel(LinearClampSampler, place, 0);
			weightSum += weight;
		}
		radiance /= weightSum;
		reach /= weightSum;
	}
}

// Filters the maps that BlendFineCS has updated for larger roughness, one per mip
[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	uint listed = TraceList[groupID.x], state = RTGI::ProbeHarmonics[RTGI::FINE_STATES + RTGI::ListedProbe(listed)].x, whole;
	if (!(listed & RTGI::LISTED_FINE) || groupID.x >= RTGI::MOST_RAYS / RTGI::RAYS_PER_PROBE || !(state & RTGI::FINE_SLOT))
		return;
	uint2 corner = RTGI::FineCorner(state, whole);
	uint level = RTGI::FineLevel(state);
	[unroll] for (uint mip = 1; mip <= RTGI::FINE_SMALLEST; mip++)
	{
		[branch] if (level + mip <= RTGI::FINE_SMALLEST)
		{
			uint texels = whole >> mip, tile = texels + 2;
			float roughness = RTGI::FINE_ROUGHNESS[level + mip], a = roughness * roughness;
			[loop] for (uint place = thread; place < tile * tile; place += RTGI::THREADS)
			{
				uint2 local = uint2(place % tile, place / tile), inner;
				float3 direction = RTGI::TexelDirection(local, texels, inner), radiance;
				float2 reach;
				RTGI::Lobe(corner, whole, direction, a * a, 32 * mip, radiance, reach);
				RadianceRW[mip - 1][(corner >> mip) + local] = RTGI::NearestSmallFloat(radiance);
				ReachRW[mip - 1][(corner >> mip) + local] = reach;
			}
		}
	}
}
