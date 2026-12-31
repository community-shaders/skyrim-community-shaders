// Air that no probe is near counts as below the open sky. The light around the camera would bring the roof above it
#define WITHOUT_FAR_FIELD
#include "RTGI/Reflections.hlsli"
#include "RTGI/Screen.hlsli"

RWTexture3D<float4> VolumeLightRW : register(u0);

static const uint COLUMNS = 2;  // Per group, which makes 64 threads
groupshared uint Farthest[COLUMNS];

// Gathers the light for effects, particles and water, which use the light on a surface that faces up. Effects overlap each
// other and would repeat the lookup of the probes for every layer. Alpha is the share of the sky that is visible, for fog. The
// cells of the volume follow the view, see VolumeDepth, and LightVolume.hlsli reads them
[numthreads(COLUMNS, 1, RTGI::VOLUME_COUNTS.z)] void main(uint3 cell : SV_DispatchThreadID, uint3 local : SV_GroupThreadID) {
	if (local.z == 0)
		Farthest[local.x] = 0;
	GroupMemoryBarrierWithGroupSync();

	// Depth of the farthest surface that the column shows, from one pixel per thread
	static const uint ACROSS = 8;
	float2 within = (float2(cell.z % ACROSS, cell.z / ACROSS) + 0.5) / float2(ACROSS, RTGI::VOLUME_COUNTS.z / ACROSS);
	uint2 pixel = uint2((float2(cell.xy) + within) / float2(RTGI::VOLUME_COUNTS.xy) * float2(RTGI::Dimensions));
	uint ignored;
	InterlockedMax(Farthest[local.x], asuint(SharedData::GetScreenDepth(RTGI::SceneDepthTexture[pixel])), ignored);
	GroupMemoryBarrierWithGroupSync();

	// Nothing visible lies behind that surface. The cells there only take part in the filtering, and get the light in front
	// of it, as light from behind a wall would leak through
	float depth = min(RTGI::VolumeDepth(cell.z), asfloat(Farthest[local.x]));
	float2 across = (float2(cell.xy) + 0.5) / float2(RTGI::VOLUME_COUNTS.xy);
	float4 along = mul(FrameBuffer::CameraViewProjInverse, float4(across.x * 2.0 - 1.0, 1.0 - across.y * 2.0, 0.5, 1.0));
	float3 position = along.xyz / along.w;
	position *= depth / mul(FrameBuffer::CameraViewProj, float4(position, 1.0)).w;

	const float3 up = float3(0.0, 0.0, 1.0), place = position + FrameBuffer::CameraPosAdjust.xyz, view = -normalize(position);
	float remaining, open = RTGI::ReflectGrid(place, up, view, up, 1.0, remaining).w;
	VolumeLightRW[cell] = float4(RTGI::GatherIrradiance(place, up, view, true), open + remaining);
}
