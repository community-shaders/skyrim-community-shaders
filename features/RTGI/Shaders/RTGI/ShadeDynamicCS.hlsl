#include "RTGI/Dynamic.hlsli"
#include "RTGI/Shading.hlsli"

// Shades the hits of TraceDynamicCS, except those hidden by the scene of the probes
StructuredBuffer<RTGI::DynamicHit> Hits : register(t11);
Buffer<uint> Arguments : register(t14);
RWTexture2D<float4> ReflectedRW : register(u0);  // Linear light multiplied by share, and share

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	if (index >= Arguments[3])
		return;
	RTGI::GroupThread = thread;
	RTGI::ShownDirectly = true;
	RTGI::DynamicHit found = Hits[index];
	uint2 pixel = uint2(found.pixel & 0xFFFF, found.pixel >> 16);
	float3 relative, normal;
	float spread, share;
	RTGI::LoadReflector(pixel, relative, normal, spread, share);
	float3 origin = relative + FrameBuffer::CameraPosAdjust.xyz + normal * RTGI::RAY_START, way = found.position - origin;
	float range = length(way);
	if (range < 1e-3)
		return;
	uint seed = RTGI::Hash(found.pixel + RTGI::Hash(SharedData::FrameCount));
	RTGI::Hit before;
	if (RTGI::Trace(origin, way / range, range, true, seed, before))
		return;
	float3 light = RTGI::ShadeHit(found.position, RTGI::UnpackDirection(found.normal), RTGI::UnpackColor(found.albedo), f16tof32(uint3(found.glow.x, found.glow.x >> 16, found.glow.y)), -way / range, found.glow.y >> 16, seed);
	light = RTGI::Fogged(light, origin, way / range, range);
	// Fades out towards the distance where objects leave the dynamic BVH
	share *= saturate((RTGI::DYNAMIC_REACH - distance(found.position, FrameBuffer::CameraPosAdjust.xyz)) / (0.15 * RTGI::DYNAMIC_REACH));
	ReflectedRW[pixel] = float4(min(light, RTGI::MAX_LIGHT), 1.0) * share;
}
