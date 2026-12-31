#define GATHER_DIRECTIONS 2
#define PROBE_USE u1
#define PROBE_REQUESTS u2
#define PROBE_REQUEST_COUNT u3
#define PROBE_TABLE u4
#include "RTGI/Screen.hlsli"

StructuredBuffer<uint> MissedPixels : register(t0);
Buffer<uint> MissedArguments : register(t1);
RWTexture2D<float3> IrradianceRW : register(u0);

// Gathers at full resolution for the pixels UpscaleCS found no sample for. Also marks their probes: SelectBlocksCS never
// picks a pixel of some thin objects
[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	if (index >= MissedArguments[3])
		return;
	uint2 pixel = uint2(MissedPixels[index] & 0xFFFF, MissedPixels[index] >> 16);
	float3 position, normal;
	RTGI::LoadSurface(pixel, position, normal);
	float3 surface = position + FrameBuffer::CameraPosAdjust.xyz, view = -normalize(position);
	[loop] for (uint i = 0; i < RTGI::MARKS; i++)
		RTGI::MarkProbe(surface, normal, view, i);
	float3 open = normalize(RTGI::OpenNormal(pixel, position, normal));
	float3 sides[GATHER_DIRECTIONS] = { open, -open };
	RTGI::Gathered gathered = RTGI::GatherDirections(surface, normal, view, sides, true);
	IrradianceRW[pixel] = lerp(gathered.light[0], gathered.light[1], RTGI::LightFromBehind(pixel));
}
