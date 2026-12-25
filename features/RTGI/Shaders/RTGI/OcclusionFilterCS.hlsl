#include "RTGI/Occlusion.hlsli"

#define CORTAO_FILTER_BENT_NORMAL 1
#define CORTAO_LARGE_FILTER 1
#define CORTAO_FILTER_SYMMETRY 1
#include "RTGI/CORTAO/CORTAOFilterPass.h"

Texture2D<float> PackedTexture : register(t0);
Texture2D<unorm float4> RawOcclusionTexture : register(t1);
RWTexture2D<unorm float4> OcclusionRW : register(u0);

namespace RTGI
{
	static const uint THREADS = 8;       // A side. A thread filters two by two pixels
	static const uint FILTER_REACH = 7;  // The farthest pixel the filter reads from one it filters, but for that one's own quad
	static const uint FILTER_SIDE = 2 * THREADS + 2 * FILTER_REACH - 2;
}

// Each pixel is read for all those around it: from here far faster than from the textures
groupshared uint GroupPacked[RTGI::FILTER_SIDE * RTGI::FILTER_SIDE];
groupshared uint GroupRaw[RTGI::FILTER_SIDE * RTGI::FILTER_SIDE];

static int2 FirstPixel;  // Of those the group holds

// The places of the four pixels around a corner, in the order textures gather them
uint4 GatherPlaces(float2 uv, int2 offset)
{
	uint2 last = uint2(int2(round(uv * float2(RTGI::Dimensions))) + offset - FirstPixel);
	uint place = last.y * RTGI::FILTER_SIDE + last.x;
	return uint4(place - 1, place, place - RTGI::FILTER_SIDE, place - RTGI::FILTER_SIDE - 1);
}

uint4 CortaoGatherPackedData(float2 uv, int2 offset)
{
	uint4 places = GatherPlaces(uv, offset);
	return uint4(GroupPacked[places.x], GroupPacked[places.y], GroupPacked[places.z], GroupPacked[places.w]);
}

float4 UnpackRaw(uint packed)
{
	return float4(packed >> uint4(0, 8, 16, 24) & 0xFF) / 255.0;
}

// A row for each of the four pixels
float4x4 CortaoGatherSSAO(float2 uv, int2 offset)
{
	uint4 places = GatherPlaces(uv, offset);
	return float4x4(UnpackRaw(GroupRaw[places.x]), UnpackRaw(GroupRaw[places.y]), UnpackRaw(GroupRaw[places.z]), UnpackRaw(GroupRaw[places.w]));
}

void CortaoWriteFilterOutput(int2 pixel, float4 occlusion)
{
	OcclusionRW[pixel] = occlusion;
}

[numthreads(RTGI::THREADS, RTGI::THREADS, 1)] void main(uint2 quad : SV_DispatchThreadID, uint2 group : SV_GroupID, uint thread : SV_GroupIndex) {
	FirstPixel = int2(group * 2 * RTGI::THREADS) - int(RTGI::FILTER_REACH - 1);
	[loop] for (uint i = thread; i < RTGI::FILTER_SIDE * RTGI::FILTER_SIDE; i += RTGI::THREADS * RTGI::THREADS)
	{
		int2 pixel = FirstPixel + int2(i % RTGI::FILTER_SIDE, i / RTGI::FILTER_SIDE);
		GroupPacked[i] = asuint(PackedTexture[pixel]);
		uint4 raw = uint4(RawOcclusionTexture[pixel] * 255.0 + 0.5);
		GroupRaw[i] = raw.x | raw.y << 8 | raw.z << 16 | raw.w << 24;
	}
	GroupMemoryBarrierWithGroupSync();

	CORTAOFilterPassParameters parameters;
	parameters.packedResolution = RTGI::OcclusionResolution();
	parameters.depthSensitivity = RTGI::OCCLUSION_DEPTH_SENSITIVITY;
	parameters.normalSensitivity = RTGI::OCCLUSION_NORMAL_SENSITIVITY;
	parameters._padding0 = 0;
	CortaoFilterPass(quad, parameters);
}
