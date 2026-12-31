#include "RTGI/ReflectionRays.hlsli"

// Lists the tiles of 8x8 pixels and the areas of 4x4 with a surface that rays reflect and the pixels in them that have a ray, and sets how
// many groups the passes for them need. A list of rays keeps all threads of FollowReflectionsCS busy
RWStructuredBuffer<uint> AreasRW : register(u0);
RWBuffer<uint> AreaArgumentsRW : register(u1);
#if !defined(WATER)
RWTexture2D<uint> ReflectionPixelsRW : register(u2);  // Per area and layer, see PackPick. 0 without a ray
#endif

static const uint NO_PIXEL = 0xFFFFFFFF;
static const uint AREAS = 4;  // Per tile

namespace RTGI
{
	void ListTile(uint2 tile)
	{
		uint place, before, length, stride;
		AreasRW.GetDimensions(length, stride);
		InterlockedAdd(AreaArgumentsRW[PER_TILE + 3], 1, place);
		AreasRW[TileList(length) + place] = tile.x | tile.y << 16;
		InterlockedMax(AreaArgumentsRW[PER_TILE], min(place + 1, TILE_GROUPS_X), before);
		InterlockedMax(AreaArgumentsRW[PER_TILE + 1], place / TILE_GROUPS_X + 1, before);
		InterlockedMax(AreaArgumentsRW[PER_SCREEN], AreaArgumentsRW[PER_SCREEN + 3], before);
	}

	// Makes room for some areas, and returns where it is
	uint ReserveAreas(uint count)
	{
		static const uint AREA_GROUP = 64;  // Threads
		uint place, before;
		InterlockedAdd(AreaArgumentsRW[PER_AREA + 3], count, place);
		InterlockedMax(AreaArgumentsRW[PER_AREA], (place + count - 1) / AREA_GROUP + 1, before);
		return place;
	}

	uint ReserveRays(uint count)
	{
		static const uint RAY_GROUP = 32;  // Threads
		uint place, before, length, stride;
		InterlockedAdd(AreaArgumentsRW[PER_RAY + 3], count, place);
		InterlockedMax(AreaArgumentsRW[PER_RAY], (place + count - 1) / RAY_GROUP + 1, before);
		AreasRW.GetDimensions(length, stride);
		return RayList(length) + place;
	}

	// The place of a pixel in the order of its area, in which those after each other are far apart
	uint TurnOf(uint2 pixel)
	{
		uint2 a = pixel >> 1 & 1, b = pixel & 1;
		return a.x | (a.x ^ a.y) << 1 | b.x << 2 | (b.x ^ b.y) << 3;
	}

	uint2 PixelOfTurn(uint turn)
	{
		uint2 x = uint2(turn, turn >> 2) & 1, y = x ^ (uint2(turn >> 1, turn >> 3) & 1);
		return uint2(x.x << 1 | x.y, y.x << 1 | y.y);
	}

	// The pixel of an area that has the ray in this frame, relative to it, or NO_PIXEL. Those of the surface, of which bits has the turns, follow
	// each other, a new one each frame: if few belong to it, waiting for the others would keep a ray at one place for long. Without temporal
	// antialiasing, and for water, it stays the same
	uint2 PickPixel(uint bits)
	{
		uint count = countbits(bits);
		uint2 pixel = NO_PIXEL;
		// Has to be a branch: ?: evaluates both sides, and a remainder of 0 makes the loop so long that the driver resets
		[branch] if (count)
		{
			uint skipped = TurnOfFrame(count);
			[loop] for (uint i = 0; i < skipped; i++)
				bits &= bits - 1;
			pixel = PixelOfTurn(firstbitlow(bits));
		}
		return pixel;
	}
}

#if defined(WATER)
groupshared uint GroupTurns[AREAS];  // The turns of the pixels with water, one bit each

// Every area with any water has a ray in every frame, or the shore would flicker
[numthreads(RTGI::REFLECTION_TILE, RTGI::REFLECTION_TILE, 1)] void main(uint2 pixel : SV_DispatchThreadID, uint2 tile : SV_GroupID, uint thread : SV_GroupIndex) {
	[branch] if (thread < AREAS)
		GroupTurns[thread] = 0;
	GroupMemoryBarrierWithGroupSync();
	uint2 side = pixel / RTGI::REFLECTION_AREA % 2;
	if (all(pixel < RTGI::Dimensions) && RTGI::IsWater(pixel))
		InterlockedOr(GroupTurns[side.y * 2 + side.x], 1u << RTGI::TurnOf(pixel));
	GroupMemoryBarrierWithGroupSync();
	if (thread > 0)
		return;
	uint i, rays = 0;
	[unroll] for (i = 0; i < AREAS; i++)
		rays += GroupTurns[i] != 0;
	if (rays == 0)
		return;
	RTGI::ListTile(tile);
	uint place = RTGI::ReserveRays(rays);
	[unroll] for (i = 0; i < AREAS; i++)
	{
		[branch] if (GroupTurns[i] != 0)
			AreasRW[place++] = RTGI::PackRay((tile * 2 + uint2(i & 1, i >> 1)) * RTGI::REFLECTION_AREA + RTGI::PickPixel(GroupTurns[i]), 0);
	}
}
#else
static const uint LISTS = AREAS * RTGI::REFLECTION_LAYERS;  // Each layer of each area
groupshared uint GroupNearest[LISTS];                       // The distance, and in the low bits the index of the pixel in its area
groupshared float3 GroupPlane[LISTS];                       // Of the surface there: how much its depth changes per pixel, and the depth
groupshared uint GroupTurns[LISTS];                         // The turns of the pixels, one bit each: those that are flat, then those at edges
groupshared uint3 GroupPicks[LISTS];                        // The pixel with the ray, or NO_PIXEL in x, and what ReflectionPixelsRW gets in z
groupshared float3 GroupNormals[RTGI::REFLECTION_TILE * RTGI::REFLECTION_TILE];

namespace RTGI
{
	static const uint INDICES = REFLECTION_AREA * REFLECTION_AREA;

	// How a surface goes on around a pixel. The depth of a plane is linear on screen. On each axis the nearer neighbour is more
	// likely to belong to the same surface. flat: both do, so that FaceNormal() is right
	float3 PlaneOnScreen(uint2 pixel, float range, out bool flat)
	{
		static const float TOLERANCE = 1.0, TOLERANCE_SHARE = 0.002;  // Units, share of the distance
		float depth = SceneDepthTexture[pixel];
		float2 after = float2(SceneDepthTexture[pixel + uint2(1, 0)], SceneDepthTexture[pixel + uint2(0, 1)]) - depth;
		float2 before = depth - float2(SceneDepthTexture[pixel - uint2(1, 0)], SceneDepthTexture[pixel - uint2(0, 1)]);
		float2 bend = abs(after - before);
		flat = SharedData::GetScreenDepth(min(depth + max(bend.x, bend.y), 0.999999)) - range < TOLERANCE + TOLERANCE_SHARE * range;
		return float3(abs(after) < abs(before) ? after : before, depth);
	}

	bool OnPlane(uint list, uint2 pixel, float range)
	{
		static const float TOLERANCE = 0.1, TOLERANCE_SHARE = 0.001;
		float2 away = float2(pixel % REFLECTION_AREA) - float2(PixelOf(GroupNearest[list] % INDICES));
		return abs(SharedData::GetScreenDepth(clamp(GroupPlane[list].z + dot(GroupPlane[list].xy, away), 0.0, 0.999999)) - range) < TOLERANCE + TOLERANCE_SHARE * range;
	}

	// The mean normal of the surface of a list
	float3 MeanNormal(uint list)
	{
		uint2 corner = uint2(list / REFLECTION_LAYERS % 2, list / REFLECTION_LAYERS / 2) * REFLECTION_AREA;
		uint bits = GroupTurns[list] | GroupTurns[list] >> 16;
		float3 sum = 0.0;
		[loop] for (uint i = 0; i < INDICES; i++)
		{
			uint2 at = corner + PixelOf(i);
			sum += bits >> TurnOf(PixelOf(i)) & 1 ? GroupNormals[at.y * REFLECTION_TILE + at.x] : 0.0;
		}
		return sum / max(length(sum), 1e-6);
	}
}

// Finds the two nearest surfaces of each area and picks a pixel of each. The normal is the mean of all their pixels, as that of the triangle
// there would show the borders between triangles. So both have a ray in every frame, or edges would flicker. Further
// ones have none: a ray that jumps between several surfaces would make all of them flicker. They take what the areas around them have
[numthreads(RTGI::REFLECTION_TILE, RTGI::REFLECTION_TILE, 1)] void main(uint2 pixel : SV_DispatchThreadID, uint2 tile : SV_GroupID, uint thread : SV_GroupIndex) {
	static const uint AT_EDGE = 0x80000000;
	[branch] if (thread < LISTS)
	{
		GroupNearest[thread] = NO_PIXEL;
		GroupTurns[thread] = 0;
		GroupPicks[thread] = NO_PIXEL;
	}
	GroupMemoryBarrierWithGroupSync();
	RTGI::Reflector reflector;
	bool reflects = all(pixel < RTGI::Dimensions) && RTGI::LoadReflector(pixel, reflector), flat = false;
	float range = 0.0;
	if (reflects) {
		range = SharedData::GetScreenDepth(RTGI::SceneDepthTexture[pixel]);
		RTGI::PlaneOnScreen(pixel, range, flat);
		GroupNormals[thread] = reflector.normal;
	}
	uint2 at = pixel % RTGI::REFLECTION_AREA, side = pixel / RTGI::REFLECTION_AREA % 2;
	uint index = at.y * RTGI::REFLECTION_AREA + at.x, own = (side.y * 2 + side.x) * RTGI::REFLECTION_LAYERS;
	// Of the list with the number of this thread
	uint2 area = tile * 2 + uint2(thread / RTGI::REFLECTION_LAYERS % 2, thread / RTGI::REFLECTION_LAYERS / 2);
	[unroll] for (uint layer = 0; layer < RTGI::REFLECTION_LAYERS; layer++)
	{
		if (reflects)
			InterlockedMin(GroupNearest[own + layer], asuint(range) & ~(RTGI::INDICES - 1) | index | (flat ? 0 : AT_EDGE));
		GroupMemoryBarrierWithGroupSync();
		[branch] if (thread < LISTS && thread % RTGI::REFLECTION_LAYERS == layer && GroupNearest[thread] != NO_PIXEL)
		{
			bool ignored;
			GroupPlane[thread] = RTGI::PlaneOnScreen(area * RTGI::REFLECTION_AREA + RTGI::PixelOf(GroupNearest[thread] % RTGI::INDICES), 0.0, ignored);
		}
		GroupMemoryBarrierWithGroupSync();
		if (reflects && RTGI::OnPlane(own + layer, pixel, range)) {
			InterlockedOr(GroupTurns[own + layer], 1u << (RTGI::TurnOf(pixel) + (flat ? 0 : 16)));
			reflects = false;
		}
		GroupMemoryBarrierWithGroupSync();
	}
	[branch] if (thread < LISTS)
	{
		uint turns = GroupTurns[thread] & 0xFFFF;
		uint2 pick = RTGI::PickPixel(turns ? turns : GroupTurns[thread] >> 16);
		uint packed = 0;
		[branch] if (pick.x != NO_PIXEL)
		{
			uint2 from = area * RTGI::REFLECTION_AREA + pick;
			packed = RTGI::PackPick(pick.y * RTGI::REFLECTION_AREA + pick.x, RTGI::MeanNormal(thread));
			GroupPicks[thread] = uint3(from, packed);
		}
		// Past the edge of the screen, the texel would be one of the other layer
		if (all(area * RTGI::REFLECTION_AREA < RTGI::Dimensions))
			ReflectionPixelsRW[RTGI::LayerTexel(area, thread % RTGI::REFLECTION_LAYERS)] = packed;
	}
	GroupMemoryBarrierWithGroupSync();
	if (thread > 0)
		return;
	uint i, areas = 0, rays = 0;
	[unroll] for (i = 0; i < LISTS; i++)
	{
		bool picked = GroupPicks[i].x != NO_PIXEL;
		rays += picked;
		areas += i % RTGI::REFLECTION_LAYERS == 0 && picked;  // The first layer has the nearest surface, so there is none without it
	}
	if (rays == 0)
		return;
	RTGI::ListTile(tile);
	uint placeOfArea = RTGI::ReserveAreas(areas), placeOfRay = RTGI::ReserveRays(rays);
	[unroll] for (i = 0; i < LISTS; i++)
	{
		uint3 pick = GroupPicks[i];
		[branch] if (pick.x != NO_PIXEL)
		{
			uint2 place = pick.xy / RTGI::REFLECTION_AREA;
			if (i % RTGI::REFLECTION_LAYERS == 0)
				AreasRW[placeOfArea++] = place.x | place.y << 16;
			AreasRW[placeOfRay++] = RTGI::PackRay(pick.xy, i % RTGI::REFLECTION_LAYERS);
		}
	}
}
#endif
