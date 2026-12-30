#include "RTGI/MirrorRays.hlsli"

// Lists the areas of 8x8 pixels with a surface that rays reflect and the pixels in them that have a ray, and sets how many
// groups the passes for them need. A list of rays keeps all threads of TraceMirrorsCS busy
RWStructuredBuffer<uint> AreasRW : register(u0);
RWBuffer<uint> AreaArgumentsRW : register(u1);

groupshared uint GroupReflects;
groupshared uint GroupRays[2];  // One bit per pixel
groupshared uint GroupPlace;    // Of the first ray in the list

namespace RTGI
{
	bool Reflects(uint2 pixel)
	{
#if defined(WATER)
		return IsWater(pixel);
#else
		return RayShare(RoughnessAt(pixel)) > 0.0 && any(ReflectanceTexture[pixel] > 0.0);
#endif
	}

	bool IsRay(uint2 pixel)
	{
		uint2 block = pixel / MIRROR_BLOCK;
		return HasRay(block) && all(pixel == RayPixel(block)) && (!IsCoarse(RoughnessAt(pixel)) || all(block == AreaBlock(pixel / MIRROR_AREA)));
	}

	void ListArea(uint2 area)
	{
		static const uint BLUR_GROUP = 64;  // Threads
		uint place, before;
		InterlockedAdd(AreaArgumentsRW[PER_AREA + 3], 1, place);
		AreasRW[place] = area.x | area.y << 16;
		InterlockedMax(AreaArgumentsRW[PER_AREA], min(place + 1, AREA_GROUPS_X), before);
		InterlockedMax(AreaArgumentsRW[PER_AREA + 1], place / AREA_GROUPS_X + 1, before);
		InterlockedMax(AreaArgumentsRW[PER_BLUR], place / BLUR_GROUP + 1, before);
		InterlockedMax(AreaArgumentsRW[PER_SCREEN], AreaArgumentsRW[PER_SCREEN + 3], before);
	}

	// Makes room for the rays of an area
	void ReserveRays(uint count)
	{
		static const uint RAY_GROUP = 32;  // Threads
		uint before;
		InterlockedAdd(AreaArgumentsRW[PER_RAY + 3], count, GroupPlace);
		InterlockedMax(AreaArgumentsRW[PER_RAY], (GroupPlace + count - 1) / RAY_GROUP + 1, before);
	}
}

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID, uint2 area : SV_GroupID, uint thread : SV_GroupIndex) {
	uint part = thread / 32, bit = 1u << (thread % 32);
	if (thread == 0)
		GroupReflects = GroupRays[0] = GroupRays[1] = 0;
	GroupMemoryBarrierWithGroupSync();
	bool ray = false;
	if (all(pixel < RTGI::Dimensions) && RTGI::Reflects(pixel)) {
		InterlockedOr(GroupReflects, 1);
		ray = RTGI::IsRay(pixel);
		if (ray)
			InterlockedOr(GroupRays[part], bit);
	}
	GroupMemoryBarrierWithGroupSync();
	if (thread == 0 && GroupReflects) {
		RTGI::ListArea(area);
		uint count = countbits(GroupRays[0]) + countbits(GroupRays[1]);
		if (count > 0)
			RTGI::ReserveRays(count);
	}
	GroupMemoryBarrierWithGroupSync();
	if (ray) {
		uint length, stride;
		AreasRW.GetDimensions(length, stride);
		uint before = countbits(GroupRays[part] & (bit - 1)) + (part ? countbits(GroupRays[0]) : 0);
		AreasRW[RTGI::RayList(length) + GroupPlace + before] = pixel.x | pixel.y << 16;
	}
}
