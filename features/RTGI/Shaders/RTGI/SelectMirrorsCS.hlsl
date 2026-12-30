#include "RTGI/MirrorRays.hlsli"

// Lists the areas of 8x8 pixels with a surface that rays reflect, and sets how many groups the passes for them need
RWStructuredBuffer<uint> AreasRW : register(u0);
RWBuffer<uint> AreaArgumentsRW : register(u1);

groupshared uint GroupReflects;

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

	void List(uint2 area)
	{
		static const uint RAYS = MIRROR_AREA * MIRROR_AREA / (MIRROR_BLOCK * MIRROR_BLOCK) / 2;  // At most, per area
		static const uint RAY_GROUP = 32, BLUR_GROUP = 64;                                       // Threads
		uint place, before;
		InterlockedAdd(AreaArgumentsRW[PER_AREA + 3], 1, place);
		AreasRW[place] = area.x | area.y << 16;
		InterlockedMax(AreaArgumentsRW[PER_AREA], min(place + 1, AREA_GROUPS_X), before);
		InterlockedMax(AreaArgumentsRW[PER_AREA + 1], place / AREA_GROUPS_X + 1, before);
		InterlockedMax(AreaArgumentsRW[PER_RAY], place * RAYS / RAY_GROUP + 1, before);
		InterlockedMax(AreaArgumentsRW[PER_BLUR], place / BLUR_GROUP + 1, before);
		InterlockedMax(AreaArgumentsRW[PER_SCREEN], AreaArgumentsRW[PER_SCREEN + 3], before);
	}
}

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID, uint2 area : SV_GroupID, uint thread : SV_GroupIndex) {
	if (thread == 0)
		GroupReflects = 0;
	GroupMemoryBarrierWithGroupSync();
	if (all(pixel < RTGI::Dimensions) && RTGI::Reflects(pixel))
		InterlockedOr(GroupReflects, 1);
	GroupMemoryBarrierWithGroupSync();
	if (thread == 0 && GroupReflects)
		RTGI::List(area);
}
