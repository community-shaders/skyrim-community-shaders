#define CACHE_BUFFER RWStructuredBuffer
#define CACHE_DIRECT u0
#define CACHE_INDIRECT u1
#define CACHE_STATE u2
#define CACHE_SLOTS_READ t38
#include "RTGI/RadianceCache.hlsli"
#include "RTGI/Shading.hlsli"

StructuredBuffer<RTGI::CacheUpdate> CacheUpdates : register(t11);
Buffer<uint> CacheArguments : register(t14);  // Number of updates in [3]

namespace RTGI
{
	// What a ray in a random direction finds at a surface. Directions are distributed by the cosine, so the mean of such samples
	// is the light in the unit of GatherIrradiance
	float3 TraceBounce(float3 position, float3 normal, uint seed)
	{
		float3 origin = position + normal * SURFACE_OFFSET, across, along;
		Basis(normal, across, along);
		float around = Math::TAU * HashFloat(seed + 1), square = HashFloat(seed + 2), sine, cosine;
		sincos(around, sine, cosine);
		float3 direction = normalize((across * cosine + along * sine) * sqrt(square) + normal * sqrt(1.0 - square));
		float3 light;
		Hit hit;
		if (!Trace(origin, direction, RAY_LENGTH, false, seed, hit)) {
			light = FarRadiance(direction) + EffectLight(hit) + LeakedLight(direction, RAY_LENGTH);
		} else if (IsInside(hit)) {
			light = UnknownLight(normal);  // The surface lies within another object
		} else {
			float3 facing = HitNormal(hit), albedo = HitAlbedo(hit, facing);
			uint room = RoomOf(hit.instance);
			LitHit lit = LightHit(hit, origin + direction * hit.range, hit.frontFace ? facing : -facing, albedo, HitGlow(hit, albedo), -direction, room, seed, false);
			// Only hits of the probes' rays keep cells up to date, so the lamps are looked up again if there was none for a while
			static const float STALE_SECONDS = 1.0;
			uint cell = FindCacheCell(lit.position, lit.normal, hit.range);
			float3 direct = 0.0, bounced = 0.0;
			bool known = false;
			if (cell != NO_CELL)
				known = ReadCell(cell, direct, bounced);
			if (!known)
				bounced = UnknownLight(lit.normal);
			[branch] if (!known || float(CellAge(CacheState[cell])) > STALE_SECONDS * CACHE_CLOCK)
				direct = DirectLight(lit.position, lit.normal, 1.0, 0.0, room, seed);
			direct = AddBouncedSun(direct, lit.normal);
			light = Fogged(lit.light + lit.reflected * (direct + bounced) + EffectLight(hit), origin, direction, hit.range) + LeakedLight(direction, hit.range);
		}
		return light;
	}

	// What the cache held for the place of a new cell while the camera was further away or closer, when cells there had another
	// size. Without it, places would start again from a single ray whenever the camera moves. It may be old, so it counts no more
	// than MOST_HELD samples, and the next updates follow soon, see FEW_SAMPLES in TraceProbesCS.hlsl
	void TakeOver(CacheUpdate update, float3 normal, inout float3 direct, inout float3 bounced, inout float before, inout float seconds)
	{
		static const float MOST_HELD = 2.0;
		float level = CellLevel(update.position);
		[loop] for (int i = 1; i >= -1; i -= 2)
		{
			uint cell = level + float(i) < 0.0 ? NO_CELL : FindCellOfLevel(update.position, normal, level + float(i), update.room >> (i > 0 ? 16 : 17) & 1);
			if (cell == NO_CELL)
				continue;
			float3 heldDirect, heldBounced;
			[branch] if (ReadCell(cell, heldDirect, heldBounced))
			{
				direct = heldDirect;
				bounced = heldBounced;
				before = min(float(CacheState[cell] & CACHE_COUNT) / COUNT_STEPS, MOST_HELD);
				seconds = 0.0;
				break;
			}
		}
	}

	// Renews the light of a cell. The longer ago its last update was, the less remains of what it held. Single updates are
	// noisy, as they follow one ray and look up the shadow of one lamp
	void LightCell(CacheUpdate update, uint seed)
	{
		static const float DIRECT_SECONDS = 0.25, BOUNCED_SECONDS = 2.0;  // After which 37 % remain
		uint cell = StoredCell(update.cell);
		if (cell == NO_CELL)
			return;
		uint place = cell / CACHE_TILE * CACHE_CELLS + cell % CACHE_TILE;
		float3 normal = UnpackDirection(update.normal);
		float before = float(CacheState[cell] & CACHE_COUNT) / COUNT_STEPS, seconds = float(update.room >> 18) / CACHE_CLOCK;
		float3 heldDirect = UnpackRadiance(CacheDirect[place]), heldBounced = UnpackRadiance(CacheIndirect[cell]);
		[branch] if (before == 0.0)
			TakeOver(update, normal, heldDirect, heldBounced, before, seconds);
		float2 added = max(1.0 - exp(-seconds / float2(DIRECT_SECONDS, BOUNCED_SECONDS)) * StillRight(LightFade, seconds), 1.0 / (before + 1.0));

		float3 direct = DirectLight(update.position, normal, 1.0, 0.0, update.room & 0xFFFF, seed);
		direct = lerp(heldDirect, direct, added.x);
		float3 bounced = 0.0;
		[branch] if (MultiBounce)
			bounced = lerp(heldBounced, clamp(TraceBounce(update.position, normal, seed), 0.0, MOST_IRRADIANCE), added.y);
		// As many equally weighted rays would be as steady as the mean
		float count = 1.0 / ((before > 0.0 ? pow(1.0 - added.y, 2.0) / before : 0.0) + added.y * added.y);
		// Random rounding, as small changes would be lost otherwise
		CacheDirect[place] = PackRadiance(direct, HashFloat(seed + 3));
		CacheIndirect[cell] = PackRadiance(bounced, HashFloat(seed + 4));
		CacheState[cell] = (CacheTime << 8) | uint(clamp(COUNT_STEPS * count, 1.0, float(CACHE_COUNT)));
	}
}

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	if (index < min(CacheArguments[3], RTGI::MOST_CACHE_UPDATES))
		RTGI::LightCell(CacheUpdates[index], RTGI::Hash(index + RTGI::Hash(RTGI::Frame ^ 0x2C1B3C6D)));
}
