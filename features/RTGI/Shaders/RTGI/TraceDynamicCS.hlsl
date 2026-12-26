#include "RTGI/Bvh.hlsli"
#include "RTGI/Dynamic.hlsli"

// Traces the reflective pixels against the dynamic BVH and lists the hits
RWStructuredBuffer<RTGI::DynamicHit> HitsRW : register(u0);
RWBuffer<uint> ArgumentsRW : register(u1);  // Dispatch arguments of ShadeDynamicCS, and the number of hits in [3]

namespace RTGI
{
	void TraceDynamic(uint2 pixel)
	{
		static const uint SHADE_GROUP = 64;
		float3 relative, normal;
		float spread, share;
		if (!LoadReflector(pixel, relative, normal, spread, share))
			return;
		float3 view = -normalize(relative), direction = PickReflection(pixel, normal, view, spread);
		if (dot(direction, normal) <= 0.0)
			return;
		float3 origin = relative + FrameBuffer::CameraPosAdjust.xyz + normal * RAY_START;
		Hit hit;
		CullBackFaces = true;
		if (!Trace(origin, direction, DYNAMIC_REACH, false, Hash(pixel.x + pixel.y * Dimensions.x + Hash(SharedData::FrameCount)), hit))
			return;
		float3 facing = HitNormal(hit);
		float3 color = HitColor(hit.instance, hit.primitive, hit.barycentrics);
		uint3 albedo = uint3(sqrt(saturate(color)) * 255.0 + 0.5), glow = f32tof16(min(HitGlow(hit, color), MAX_LIGHT));
		DynamicHit found;
		found.position = origin + direction * hit.range;
		found.pixel = pixel.x | pixel.y << 16;
		found.normal = PackDirection(dot(facing, direction) > 0.0 ? -facing : facing);
		found.albedo = albedo.x | albedo.y << 8 | albedo.z << 16;
		found.glow = uint2(glow.x | glow.y << 16, glow.z);
		uint place, before, capacity, stride;
		HitsRW.GetDimensions(capacity, stride);
		InterlockedAdd(ArgumentsRW[3], 1, place);
		if (place >= capacity)
			return;
		InterlockedMax(ArgumentsRW[0], place / SHADE_GROUP + 1, before);
		HitsRW[place] = found;
	}
}

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	if (all(pixel < RTGI::Dimensions))
		RTGI::TraceDynamic(pixel);
}
