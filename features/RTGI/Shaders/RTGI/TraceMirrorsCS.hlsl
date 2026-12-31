#define CACHE_SLOTS_READ t38
#define CACHE_DIRECT t39
#define CACHE_INDIRECT t40
#define CACHE_STATE t41
#include "RTGI/MirrorRays.hlsli"
#include "RTGI/RadianceCache.hlsli"
#include "RTGI/Shading.hlsli"

// Follows into the scene of the probes what the rays over the screen have not found there, one ray for the areas of a tile that need it. They
// take turns. Characters and loose objects are only in these rays. The light of what it hits is that of the radiance cache.
// FillMirrorsCS hands it to the areas
StructuredBuffer<uint> TracedTiles : register(t11);
Buffer<uint> Arguments : register(t14);
Texture2D<uint2> Rest : register(t15);
RWTexture2D<float4> TracedRW : register(u0);      // Linear light, and the distance of what the ray has hit, or RAY_LENGTH
RWTexture2D<uint> TracedPixelsRW : register(u1);  // Read: the areas that need the ray, one bit each. Written: which pixel of the tile it is from

namespace RTGI
{
	void TraceTile(uint2 tile, uint layer)
	{
		uint2 texel = TracedTexel(tile, layer);
		uint bits = TracedPixelsRW[texel], skipped = TurnOfFrame(countbits(bits));
		[loop] for (uint i = 0; i < skipped; i++)
			bits &= bits - 1;
		uint index = firstbitlow(bits);
		uint2 area = tile * 2 + uint2(index & 1, index >> 1), rest = Rest[SampleTexel(area * MIRROR_AREA, layer)];
		uint inside = rest.x & 0xFFFF;
		uint2 pixel = area * MIRROR_AREA + uint2(inside % MIRROR_AREA, inside / MIRROR_AREA), at = pixel % MIRROR_TILE;
		TracedPixelsRW[texel] = at.y * MIRROR_TILE + at.x;
		float start = asfloat(rest.y);
		Mirror mirror;
		float3 origin, direction;
		LoadMirror(pixel, mirror);
		MirrorReflection(pixel, mirror, MirrorNormal(pixel, layer, mirror), origin, direction);
		origin += FrameBuffer::CameraPosAdjust.xyz;
		uint seed = Hash(PackRay(pixel, layer) + Hash(TurnOfFrame(0xFFFFFFFF)));
		float range = RAY_LENGTH;
		float3 light;
		Hit hit = (Hit)0;
		bool met = false;
		[branch] if (start < RAY_LENGTH)
		{
			SceneRoot = WHOLE_ROOT;
			met = Trace(origin + direction * start, direction, RAY_LENGTH - start, false, 0, hit);
			SceneRoot = SCENE_ROOT;
		}
		[branch] if (met)
		{
			range = start + hit.range;
			float3 facing = HitNormal(hit), albedo = HitAlbedo(hit, facing);
			uint room = RoomOf(hit.instance);
			LitHit lit = LightHit(hit, origin + direction * range, hit.frontFace ? facing : -facing, albedo, HitGlow(hit, albedo), -direction, room, seed, false);
			// Another place in the cell's size for each ray, which hides its borders after the blur
			float3 across, along;
			Basis(lit.normal, across, along);
			float size = CellSize(CellLevel(lit.position));
			float3 place = lit.position + size * ((HashFloat(seed + 1) - 0.5) * across + (HashFloat(seed + 2) - 0.5) * along);
			float3 direct = 0.0, bounced = 0.0;
			bool known = false;
			// The cache has the light of the scenery behind a character
			[branch] if (!IsLoose(hit.instance))
			{
				uint cell = FindCacheCell(place, lit.normal, range);
				if (cell != NO_CELL)
					known = ReadCell(cell, direct, bounced);
			}
			[branch] if (!known)
			{
				direct = DirectLight(lit.position, lit.normal, 1.0, 0.0, room, seed);
				bounced = MultiBounce ? GatherIrradiance(lit.position, lit.normal, -direction, false) : 0.0;
			}
			// Like the reflections of the probes, these match what is on screen: see ResolveRaysCS.hlsl for the directional light that just
			// bounces, and TraceProbesCS.hlsl for the Diffuse Colour Boost
			[branch] if (GameLight)
				direct = AddBouncedSun(direct, lit.normal);
			light = Fogged(lit.light + lit.reflected * WithoutBoost(albedo) * (direct + bounced) + EffectLight(hit), origin, direction, range);
		}
		else light = BeyondMirror(direction).rgb + EffectLight(hit);
		TracedRW[texel] = float4(LimitLight(light), range);
	}
}

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	[branch] if (index < Arguments[3])
	{
		uint2 tile;
		uint layer;
		RTGI::UnpackRay(TracedTiles[index], tile, layer);
		RTGI::TraceTile(tile, layer);
	}
}
