#ifndef __RTGI_FINE_HLSLI__
#define __RTGI_FINE_HLSLI__

#include "RTGI/Harmonics.hlsli"

// Sharp maps of what probes see, for reflections that find nothing on screen. Each texel has the light of its own direction, without the
// lobe of a material, as BlurMirrorsCS spreads the reflections by their roughness. For what is read per pixel, their mips are filtered for
// larger roughness by FilterFineCS. The maps share a texture of a fixed size. Only probes that
// rays read have one. AssignFineCS hands them out and lists their updates, which are apart from the regular ones: their rays turn, as those of
// the regular ones always see the same places. Every cascade has its own part of the texture, and maps of half the size of the one before it.
// If one has too many probes for its part, its most distant ones get maps of half its size
namespace RTGI
{
	StructuredBuffer<uint4> ProbeHarmonics : register(t68);  // After the words of all probes, the state of the sharp map of each in x

	static const uint FINE_ACROSS = 28;  // Cells per row of the texture. Mirrors RTGI.h, like the next
	static const uint FINE_SIDE = 2048;
	static const uint FINE_CELLS = FINE_ACROSS * FINE_ACROSS;
	static const uint FINE_PARTS[GRIDS + 1] = { 0, 512, 672, FINE_CELLS };     // First cell of each cascade
	static const uint FINE_CELL = 72;                                          // Texels per side. Has room for one map, for four of half the size or for 16 of a quarter
	static const uint FINE_TEXELS = 64;                                        // Per side of the largest maps, without the border
	static const uint FINE_SMALLEST = 2;                                       // Times that a map can be halved
	static const float FINE_ROUGHNESS[FINE_SMALLEST + 1] = { 0.0, 0.3, 0.5 };  // That mips of each size are filtered for. The first of a halved map is sharper
	static const uint FINE_STATES = POOL * HARMONIC_WORDS;
	// The state: the slot + 1, how often the size is halved, and how many updates the map has had
	static const uint FINE_SLOT = 0x3FFF, FINE_LEVEL_SHIFT = 14, FINE_LEVEL = 0x3, FINE_COUNT_SHIFT = 16;
	static const uint FINE_TURNS = 64;  // Different directions of the rays. The count goes from here to twice that and back

	uint FineLevel(uint state)
	{
		return state >> FINE_LEVEL_SHIFT & FINE_LEVEL;
	}

	// First texel of a map with its border. A slot is a cell, or a part of it
	uint2 FineCorner(uint state, out uint texels)
	{
		uint slot = (state & FINE_SLOT) - 1, level = FineLevel(state), cell = slot >> 2 * level, row = (1u << level) - 1;
		texels = FINE_TEXELS >> level;
		return uint2(cell % FINE_ACROSS, cell / FINE_ACROSS) * FINE_CELL + uint2(slot & row, slot >> level & row) * (FINE_CELL >> level);
	}

	// Where a direction, encoded from 0 to 1, is in a mip of a map
	float2 FinePlace(uint2 corner, uint texels, uint mip, float2 encoded)
	{
		return (float2(corner >> mip) + 1.0 + encoded * float(texels >> mip)) / float(FINE_SIDE >> mip);
	}

#if !defined(RTGI_FORWARD)
	// The direction of a ray in the update of a sharp map with a number
	float3 FineDirection(uint ray, uint probe, uint number)
	{
		// Evenly spread rotations, as quaternions
		float3 u = frac((float((number + Hash(probe)) % FINE_TURNS) + 0.5) * float3(0.8191725, 0.6710436, 0.5497005));
		float2 s = sqrt(float2(1.0 - u.x, u.x)), a = Math::TAU * u.yz;
		float4 q = float4(s.x * sin(a.x), s.x * cos(a.x), s.y * sin(a.y), s.y * cos(a.y));
		float3 d = RayDirections[ray];
		return normalize(d + 2.0 * cross(q.xyz, cross(q.xyz, d) + q.w * d));
	}

	// Border texels copy an inner one, whose place without the border is inner
	float3 TexelDirection(uint2 local, uint texels, out uint2 inner)
	{
		inner = BorderSource(int2(local), int(texels)) - 1;
		return OctDecode((float2(inner) + 0.5) / float(texels) * 2.0 - 1.0);
	}

	// What a ray adds to the maps for reflections: neither back faces nor the sky, whose light is not part of them
	float3 StoredLight(float4 light)
	{
		return light.w > 0.0 && !(HasSky() && Missed(light.w)) ? light.rgb : 0.0;
	}
#endif

#if defined(FINE_MAPS)
	Texture2D<float3> FineRadiance : register(t110);
	Texture2D<unorm float2> FineReach : register(t111);
#	if defined(FINE_USE)
	RWStructuredBuffer<uint> FineUseRW : register(FINE_USE);  // Frame in which a ray last read a probe
#	endif

	static bool ReadsFine = false;  // Whether the light is for a ray without a lobe
	// Share of the light that is from sharp maps, the part of it with a distance, and the sum of its shares times the logarithm of that
	static float FineKnown = 0.0, FineRanged = 0.0, FineRange = 0.0;

	void MarkFine(uint probe)
	{
#	if defined(FINE_USE)
		if (FineUseRW[probe] != Frame)
			FineUseRW[probe] = Frame;
#	endif
	}

	float2 FinePlace(uint2 corner, uint texels, float3 direction)
	{
		return FinePlace(corner, texels, 0, OctEncode(direction) * 0.5 + 0.5);
	}

	// A map that new updates may still change much fades in
	float FineShare(uint state)
	{
		static const float FEW = 8.0;  // Mirrors FIRST in AssignFineCS.hlsl
		return FineBudget > 0.0 && (state & FINE_SLOT) ? saturate(float(state >> FINE_COUNT_SHIFT) / FEW) : 0.0;
	}

	// Light of a map in a direction from its probe, and in w the share of the sky, filtered for a roughness as far as it has mips
	float4 FineLobe(uint state, float3 toward, float roughness)
	{
		static const float MIDDLE = FINE_ROUGHNESS[1] * FINE_ROUGHNESS[1], LAST = FINE_ROUGHNESS[2] * FINE_ROUGHNESS[2];
		uint texels, level = FineLevel(state);
		uint2 corner = FineCorner(state, texels);
		float square = roughness * roughness, size = square < MIDDLE ? square / MIDDLE : 1.0 + (square - MIDDLE) / (LAST - MIDDLE);
		float mip = clamp(size - float(level), 0.0, float(FINE_SMALLEST - level));
		float2 encoded = OctEncode(toward) * 0.5 + 0.5;
		float4 light = 0.0;
		[unroll] for (uint i = 0; i < 2; i++)
		{
			uint from = uint(mip) + i;
			float weight = i ? frac(mip) : 1.0 - frac(mip);
			[branch] if (weight > 0.0)
			{
				float2 place = FinePlace(corner, texels, from, encoded);
				light.rgb += weight * FineRadiance.SampleLevel(LinearClampSampler, place, from);
				[branch] if (HasSky())
					light.w += weight * FineReach.SampleLevel(LinearClampSampler, place, from).x;
			}
		}
		return light;
	}

	// Light in the direction of a ray from a point, which is away from the probe. Returns its share: a new map fades in. range is 0 if the probe
	// sees something before the point there, and not what the ray meets
	float FineLight(uint probe, float3 away, float3 direction, out float4 light, out float range)
	{
		static const float LEAST = 1.0;
		light = 0.0;
		range = 0.0;
		uint state = ProbeHarmonics[FINE_STATES + probe].x;
		float share = FineShare(state);
		if (share <= 0.0)
			return 0.0;
		uint texels;
		uint2 corner = FineCorner(state, texels);
		float3 toward = direction;
		// Finds the point that the ray meets, from the distances in the map
		static const uint STEPS = 3;
		[loop] for (uint i = 0; i < STEPS; i++)
		{
			float seen = DecodeReach(FineReach.SampleLevel(LinearClampSampler, FinePlace(corner, texels, toward), 0).y), along = dot(away, direction);
			range = max(sqrt(max(along * along - dot(away, away) + seen * seen, 0.0)) - along, LEAST);
			if (ReflectionParallax)
				toward = normalize(away + range * direction);
		}
		float2 place = FinePlace(corner, texels, toward);
		light = float4(FineRadiance.SampleLevel(LinearClampSampler, place, 0), FineReach.SampleLevel(LinearClampSampler, place, 0).x);
		range = range > LEAST ? range : 0.0;
		return share;
	}
#endif
}

#endif  // __RTGI_FINE_HLSLI__
