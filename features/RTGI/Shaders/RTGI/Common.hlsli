#ifndef __RTGI_COMMON_HLSLI__
#define __RTGI_COMMON_HLSLI__

#include "Common/Math.hlsli"

// A grid of world space probes over the loaded cells. Only the points that something needs hold a probe, from a pool
// that a table leads to. Each probe keeps the results of its last 256 rays. A frame traces a list of probes under a ray budget: new probes all their rays, the others one slice
// of them, and running sums a texel change by the traced rays alone. Lengths are in game units, positions
// absolute unless a name says otherwise. Radiance is linear.
namespace RTGI
{
	static const uint POOL = 16384;                     // Probes
	static const uint POOL_ACROSS = 128;                // Of the pool in an atlas
	static const int3 GRID_RING = int3(256, 256, 128);  // Points the table holds, powers of two: the window is stored in a ring
	static const uint GRID_PLACES = 256 * 256 * 128;    // After them come those of the fine grid around the camera
	static const int FINE_SIDE = 32;                    // Its points a side, half as far apart, all in its window
	static const uint NO_PROBE = 0xFFFFFFFF;            // Reads of its state give 0: not traced
	static const uint RESTING_POINT = 0xFFFE;           // Of a point where a probe could not answer: in something solid, or far from every surface
	static const uint MAX_REQUESTS = 8192;              // Points a frame may ask for: as many for the screen as for the rays
	static const uint REQUESTS_START = 2;               // After the two counts
	static const uint FILTER_START = REQUESTS_START + 2 * MAX_REQUESTS;
	static const uint FILTER = 65536;  // Places that remember what was asked for this frame
	static const uint RAYS_PER_PROBE = 256;
	static const uint FIRST_RAYS = 64;       // What a new probe starts with, all in one frame. Its slices bring the others
	static const uint FIXED_RAY_STRIDE = 8;  // One ray in so many always looks the same way
	static const uint FIXED_RAYS = RAYS_PER_PROBE / FIXED_RAY_STRIDE;
	static const uint IRRADIANCE_TEXELS = 6;  // A probe's side, plus a texel of border all around
	static const uint IRRADIANCE_TILE = 8;
	static const uint DISTANCE_TEXELS = 14;
	static const uint DISTANCE_TILE = 16;
	static const uint RADIANCE_TEXELS = 30;
	static const uint RADIANCE_TILE = RADIANCE_TEXELS + 2;
	static const float RADIANCE_SHARPNESS = 0.2551 * RADIANCE_TEXELS * RADIANCE_TEXELS;  // Cosine power of what a texel takes in: as wide as the texels are apart
	static const uint BLOCK = 8;                                                         // Upscaling block side in pixels
	static const float IRRADIANCE_GAMMA = 5.0;                                           // Stored as E^(1/gamma): blended as the eye sees it
	static const uint MAX_MOVES = 8;                                                     // Relocations before a probe stays where it is
	static const uint MAX_EVENTS = 2 * POOL;                                             // Probe events reported to the CPU a frame: two a probe at most
	static const uint EVENT_RETRACE = 1;                                                 // Trace all its rays again
	static const uint EVENT_INACTIVE = 2;
	static const uint EVENT_ACTIVE = 3;         // And trace all its rays again
	static const uint PROBE_BACKFACES = 0x1FF;  // Rays that saw a back face
	static const uint PROBE_SHELTER_SHIFT = 9;  // How much of the rain reaches it
	static const uint PROBE_SHELTER = 0x7F;     // What those bits hold
	static const uint PROBE_TRACED = 0x10000;
	static const uint PROBE_INACTIVE = 0x20000;
	static const uint PROBE_FADE_SHIFT = 18;        // How far a new one has faded in
	static const uint PROBE_FADE = 0xF;             // What those bits hold
	static const uint PROBE_AGE_SHIFT = 22;         // Above it: updates since its light last changed
	static const uint PROBE_LONGEST_AGE = 1023;     // What those bits hold
	static const float MAX_RAY_DISTANCE = 60000.0;  // What a stored distance can hold

#if defined(RTGI_FORWARD)
	// The game's shaders have no constant buffer to spare
	struct ForwardGrid
	{
		float3 Center;
		float Step;
		int3 Base;
		uint Ready;
		int3 Counts;
		float NormalOffset;
		float ViewOffset;
		int3 NearBase;
		float LeastLight;
	};
	StructuredBuffer<ForwardGrid> Grids : register(t59);
	Buffer<uint> ProbeTable : register(t32);

#	define GridEye Grids[0].Center
#	define Spacing Grids[0].Step
#	define GridBase Grids[0].Base
#	define GridCounts Grids[0].Counts
#	define FineBase Grids[0].NearBase
#	define NormalBias Grids[0].NormalOffset
#	define ViewBias Grids[0].ViewOffset
#	define MinLight Grids[0].LeastLight
// Never past a tile's border, so how it addresses does not matter
#	define LinearClampSampler LinearSampler
#else
	cbuffer RTGICB : register(b0)
	{
		float3 GridEye;  // Where the world is seen from
		float Spacing;   // Between probes
		int3 GridBase;   // World probe coordinate of the window's corner
		uint FadeStep;   // How far a new probe fades in with each of its updates
		int3 GridCounts;
		uint FullCount;   // Entries that trace all their first rays, first in the list
		uint SliceCount;  // Entries tracing one slice
		uint SliceRays;
		uint SliceStride;  // Slices a probe
		uint Frame;
		uint2 Dimensions;
		uint BlocksX;
		float Hysteresis;
		float DistanceSharpness;
		float NormalBias;
		float ViewBias;
		float MinFrontfaceDistance;
		float BrightnessThreshold;
		float VariabilityThreshold;
		float VariabilityScale;
		float VariabilityRate;
		float3 RainSource;  // Towards where the rain comes from
		float SkyScale;
		int3 FineBase;  // As GridBase, for the fine grid
		uint MultiBounce;
		uint DebugView;
		float MinLight;  // What the screen shows at least, as a share of the light from beyond
		uint2 Pad;
	};

	Buffer<uint> ProbeTable : register(t30);           // For each point of the ring its probe, counted from 1, or 0, or that it rests
	StructuredBuffer<uint> ProbeCell : register(t29);  // And for each probe its place in the ring
	SamplerState LinearClampSampler : register(s0);
#endif

	float2 OctEncode(float3 n)
	{
		n /= abs(n.x) + abs(n.y) + abs(n.z);
		return n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * (n.xy >= 0.0 ? 1.0 : -1.0);
	}

	float3 OctDecode(float2 e)
	{
		float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
		float t = saturate(-n.z);
		n.xy += n.xy >= 0.0 ? -t : t;
		return normalize(n);
	}

	uint PackDirection(float3 d)
	{
		uint2 q = uint2(saturate(OctEncode(d) * 0.5 + 0.5) * 65535.0 + 0.5);
		return q.x | (q.y << 16);
	}

	float3 UnpackDirection(uint p)
	{
		return OctDecode(float2(p & 0xFFFF, p >> 16) / 65535.0 * 2.0 - 1.0);
	}

	uint Hash(uint x)
	{
		x ^= x >> 16;
		x *= 0x7FEB352D;
		x ^= x >> 15;
		x *= 0x846CA68B;
		x ^= x >> 16;
		return x;
	}

	float HashFloat(uint x)
	{
		return float(Hash(x) >> 8) * (1.0 / 16777216.0);
	}

	// The rotation a cycle's rays share, as a unit quaternion. Probes of the same cycle look the same ways, so the
	// error of a finite set of rays varies smoothly between them
	float4 CycleRotation(uint cycle)
	{
		uint seed = Hash(cycle * 0x27D4EB2F + 1);
		float share = HashFloat(seed);
		float2 a, b;
		sincos(Math::TAU * HashFloat(seed ^ 0x9E3779B9), a.x, a.y);
		sincos(Math::TAU * HashFloat(seed ^ 0x85EBCA6B), b.x, b.y);
		return float4(a * sqrt(1.0 - share), b * sqrt(share));
	}

	bool FixedRay(uint ray)
	{
		return ray % FIXED_RAY_STRIDE == 0;
	}

	// Two sets of spherical Fibonacci points: a few that never turn, by which a probe tells where it is and whether
	// its light changes, and the others, which look elsewhere every cycle so that what one set misses averages out
	float3 RayDirection(uint ray, float4 rotation)
	{
		static const float4 STILL = float4(0.3535534, 0.1913417, 0.4619398, 0.7905694);
		bool stays = FixedRay(ray);
		uint index = stays ? ray / FIXED_RAY_STRIDE : ray - ray / FIXED_RAY_STRIDE - 1;
		uint count = stays ? FIXED_RAYS : RAYS_PER_PROBE - FIXED_RAYS;
		float4 q = stays ? normalize(STILL) : rotation;
		float z = 1.0 - (2.0 * float(index) + 1.0) / float(count);
		float2 turn;
		sincos(Math::TAU * frac(float(index) * 0.61803399), turn.y, turn.x);
		float3 v = float3(turn * sqrt(saturate(1.0 - z * z)), z);
		float3 t = 2.0 * cross(q.xyz, v);
		return v + q.w * t + cross(q.xyz, t);
	}

	// The direction of a cube map's texel
	float3 CubeDirection(uint3 texel, float size)
	{
		float2 p = (float2(texel.xy) + 0.5) / size * 2.0 - 1.0;
		const float3 faces[6] = { float3(1.0, -p.y, -p.x), float3(-1.0, -p.y, p.x), float3(p.x, 1.0, p.y), float3(p.x, -1.0, -p.y), float3(p.x, -p.y, 1.0), float3(-p.x, -p.y, -1.0) };
		return normalize(faces[texel.z]);
	}

	// A ray's result in four half floats. Its distance is never 0 once traced, and below 0 at a back face
	uint2 PackRay(float3 radiance, float range)
	{
		radiance = min(radiance, 60000.0);
		float stored = clamp(abs(range), 1e-3, MAX_RAY_DISTANCE);
		uint4 h = f32tof16(float4(radiance, range < 0.0 ? -stored : stored));
		return uint2(h.x | (h.y << 16), h.z | (h.w << 16));
	}

	float4 UnpackRay(uint2 p)
	{
		return f16tof32(uint4(p.x & 0xFFFF, p.x >> 16, p.y & 0xFFFF, p.y >> 16));
	}

	// There are two grids: one over the whole place, and a fine one around the camera, for what it stands close to
	float GridSpacing(bool fine)
	{
		return fine ? 0.5 * Spacing : Spacing;
	}

	int3 GridStart(bool fine)
	{
		return fine ? FineBase : GridBase;
	}

	int3 GridSize(bool fine)
	{
		return fine ? FINE_SIDE.xxx : GridCounts;
	}

	int3 GridRing(bool fine)
	{
		return fine ? FINE_SIDE.xxx : GRID_RING;
	}

	uint RingPlace(int3 coord, bool fine)
	{
		int3 ring = GridRing(fine);
		uint3 place = uint3(coord & (ring - 1));
		return (fine ? GRID_PLACES : 0) + place.x + ring.x * (place.y + ring.y * place.z);
	}

	// The probe of a point in the window, or NO_PROBE or RESTING_POINT
	uint FindProbe(int3 coord, bool fine)
	{
		return ProbeTable[RingPlace(coord, fine)] - 1;
	}

	// The grid point of a place in the ring
	int3 RingCoord(uint place)
	{
		bool fine = place >= GRID_PLACES;
		uint3 ring = uint3(GridRing(fine));
		uint index = fine ? place - GRID_PLACES : place;
		int3 stored = int3(index % ring.x, (index / ring.x) % ring.y, index / (ring.x * ring.y));
		return GridStart(fine) + ((stored - GridStart(fine)) & (int3(ring) - 1));
	}

	// The corner of the cell around a place, and where in it that lies
	int3 GridCorner(float3 position, bool fine, out float3 alpha)
	{
		float3 grid = position / GridSpacing(fine);
		int3 corner = clamp(int3(floor(grid)), GridStart(fine), GridStart(fine) + GridSize(fine) - 2);
		alpha = saturate(grid - float3(corner));
		return corner;
	}

	int3 CellCorner(uint i)
	{
		return int3(i & 1, (i >> 1) & 1, i >> 2);
	}

	uint2 ProbeTile(uint probe)
	{
		return uint2(probe % POOL_ACROSS, probe / POOL_ACROSS);
	}

	uint2 AtlasTiles()
	{
		return uint2(POOL_ACROSS, POOL / POOL_ACROSS);
	}

	float2 AtlasUV(uint2 tile, uint tileSize, uint texels, float3 direction)
	{
		float2 texel = float2(tile * tileSize) + 1.0 + (OctEncode(direction) * 0.5 + 0.5) * float(texels);
		return texel / float2(AtlasTiles() * tileSize);
	}

	// The octahedral border: a border texel repeats the inner texel across the edge it lies on
	uint2 BorderSource(int2 texel, int texels)
	{
		int2 i = texel - 1;
		int last = texels - 1;
		bool2 outside = i < 0 || i > last;
		if (outside.x && outside.y)
			i = i < 0 ? last : 0;
		else if (outside.y)
			i = int2(last - i.x, clamp(i.y, 0, last));
		else if (outside.x)
			i = int2(clamp(i.x, 0, last), last - i.y);
		return uint2(i + 1);
	}

	// Counts the border texels of a tile, around it a side less its last texel at a time
	uint2 BorderTexel(uint index, uint tile)
	{
		uint last = tile - 1, side = index / last, along = index % last;
		return side == 0 ? uint2(along, 0) : (side == 1 ? uint2(last, along) : (side == 2 ? uint2(last - along, last) : uint2(0, last - along)));
	}

	bool OnEdge(uint2 texel, uint texels)
	{
		return any(texel == 1) || any(texel == texels);
	}

	// The place of a texel on the inner edge, of which there are fewer than four times texels: the border repeats no others
	uint EdgePlace(uint2 texel, uint texels)
	{
		uint2 i = texel - 1;
		if (texel.y == 1 || texel.y == texels)
			return i.x + (texel.y == 1 ? 0 : texels);
		return i.y + (texel.x == 1 ? 2 : 3) * texels;
	}

#if !defined(RTGI_FORWARD)
	// How far apart the points of a probe's own grid are
	float ProbeSpacing(uint probe)
	{
		return GridSpacing(ProbeCell[probe] >= GRID_PLACES);
	}

	// Trace list entry: x probe index | slice << 24, y the probe's cycle
	uint EntryRay(uint entry, uint slice, uint j)
	{
		return entry < FullCount ? j * (RAYS_PER_PROBE / FIRST_RAYS) : j * SliceStride + slice;
	}

	uint EntryRayCount(uint entry)
	{
		return entry < FullCount ? FIRST_RAYS : SliceRays;
	}

	// The share of the past a probe keeps. It grows for as long as the light stays the same, to average out what
	// each new set of rays brings
	float ProbeHysteresis(uint info)
	{
		static const float LONGEST_HISTORY = 300.0;
		return 1.0 - 1.0 / min(1.0 / max(1.0 - Hysteresis, 1e-3) + float(info >> PROBE_AGE_SHIFT), LONGEST_HISTORY);
	}

	// Rounds up or down at random to what a half float holds. Storing one cuts off the rest, and with a long history
	// a step is often smaller than what is cut: only the steps down would count, and the light would slowly fade
	float4 StoreHalf(float4 value, uint2 texel, uint2 entry)
	{
		uint random = Hash(texel.x + texel.y * 8192 + Hash(entry.y * SliceStride + (entry.x >> 24)));
		uint4 parts = uint4(random, random >> 8, random >> 16, random >> 19) & 0x1FFF;
		return value > 0.0 ? asfloat((asuint(value) + parts) & ~0x1FFFu) : value;
	}
#endif
}

#endif  // __RTGI_COMMON_HLSLI__
