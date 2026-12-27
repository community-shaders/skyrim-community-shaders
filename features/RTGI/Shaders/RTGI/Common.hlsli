#ifndef __RTGI_COMMON_HLSLI__
#define __RTGI_COMMON_HLSLI__

#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"

// World space probes on two grids: a coarse one over the loaded cells and a fine one around the camera. Probes come
// from a fixed pool and are only assigned to grid points near the camera and to those that the screen or the rays need;
// ProbeTable maps grid points to probes. Each probe stores its last 256 rays. A new probe traces FIRST_RAYS at once, a
// regular update one slice of the rays. Distant and unseen probes update less often. Irradiance and distance texels
// keep a running weighted sum, so an update only subtracts the replaced rays and adds the new ones. Radiance texels are
// summed again from the few stored rays that reach them.
// Lengths are in game units, positions are absolute unless named otherwise, and radiance is linear.
namespace RTGI
{
	// Mirrors RTGI.h and RTGI.cpp
	static const uint POOL = 16384;                     // Probes
	static const uint POOL_ACROSS = 128;                // Tiles per atlas row
	static const int3 GRID_RING = int3(256, 256, 128);  // Table size in grid points, powers of two: the moving window wraps around in it
	static const uint GRID_PLACES = 256 * 256 * 128;    // The fine grid's table entries follow these
	static const int FINE_SIDE = 32;                    // Fine grid points per side, at half the spacing
	static const uint NO_PROBE = 0xFFFFFFFF;            // Out of bounds, so its state reads as 0: not traced
	static const uint RESTING_POINT = 0xFFFE;           // Stands for a point whose probe was inside geometry or in mid-air
	static const uint MAX_REQUESTS = 8192;              // Probe requests per frame, for the screen and for the rays each
	static const uint REQUESTS_START = 2;               // Behind the two counters
	static const uint FILTER_START = REQUESTS_START + 2 * MAX_REQUESTS;
	static const uint FILTER = 65536;  // Hash slots that filter repeated requests
	static const uint RAYS_PER_PROBE = 256;
	static const uint FIRST_RAYS = 64;                             // Traced by a new probe in its first frame. Its slices trace the rest
	static const uint SLICE_RAYS = 8;                              // Traced per update after that
	static const uint SLICE_STRIDE = RAYS_PER_PROBE / SLICE_RAYS;  // Slices per probe
	static const uint FIXED_RAY_STRIDE = 8;                        // Every eighth ray keeps its direction in all cycles
	static const uint FIXED_RAYS = RAYS_PER_PROBE / FIXED_RAY_STRIDE;
	static const uint ROTATIONS = 64;         // Cycles until the ray directions repeat
	static const uint IRRADIANCE_TEXELS = 6;  // Per side. Tiles add a border of one texel
	static const uint IRRADIANCE_TILE = 8;
	static const uint DISTANCE_TEXELS = 14;
	static const uint DISTANCE_TILE = 16;
	static const uint RADIANCE_TEXELS = 30;
	static const uint RADIANCE_TILE = RADIANCE_TEXELS + 2;
	static const float RADIANCE_SHARPNESS = 0.2551 * RADIANCE_TEXELS * RADIANCE_TEXELS;  // Cosine power of a texel's lobe, about as wide as the texel spacing
	static const uint BLOCK = 8;                                                         // Upscaling block side in pixels
	static const float IRRADIANCE_GAMMA = 5.0;                                           // Stored as E^(1/gamma), so that blending is perceptually even
	static const uint MAX_MOVES = 8;                                                     // Relocations before a probe stays where it is
	static const uint MAX_EVENTS = 2 * POOL;                                             // Probe events reported to the CPU per frame, at most two per probe
	static const uint EVENT_RETRACE = 1;                                                 // Trace all its rays again
	static const uint EVENT_INACTIVE = 2;
	static const uint EVENT_ACTIVE = 3;         // Also traces all its rays again
	static const uint PROBE_BACKFACES = 0x1FF;  // Rays that saw a back face
	static const uint PROBE_SHELTER_SHIFT = 9;  // Share of the rain that reaches the probe
	static const uint PROBE_SHELTER = 0x7F;     // Its largest value
	static const uint PROBE_TRACED = 0x10000;
	static const uint PROBE_INACTIVE = 0x20000;
	static const uint PROBE_FADE_SHIFT = 18;        // Fade-in progress of a new probe
	static const uint PROBE_FADE = 0xF;             // Its largest value
	static const uint PROBE_AGE_SHIFT = 22;         // Updates since its light last changed
	static const uint PROBE_LONGEST_AGE = 1023;     // Its largest value
	static const float MAX_RAY_DISTANCE = 60000.0;  // Fits a half float

#if defined(RTGI_FORWARD)
	// A structured buffer, as the game's shaders have no free constant buffer slot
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
		float AmbientShare;
		uint BouncedSun;   // Surfaces do not get the directional light, only the probes' rays do
		uint Diffuse;      // The probes' light takes the place of the game's ambient light
		uint Reflections;  // The probes give the reflections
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
#	define SurfaceAmbient Grids[0].AmbientShare
// Samples stay inside a tile's border, so the address mode does not matter
#	define LinearClampSampler LinearSampler
#else
	// Mirrors RTGI::Constants
	cbuffer RTGICB : register(b0)
	{
		float3 GridEye;  // Camera position
		float Spacing;   // Between probes
		int3 GridBase;   // Grid coordinate of the window's corner
		uint FadeStep;   // Fade-in progress per update
		int3 GridCounts;
		uint FullCount;   // Entries that trace FIRST_RAYS. They come first in the list
		uint SliceCount;  // Entries tracing one slice
		uint Frame;
		uint2 Dimensions;
		uint BlocksX;
		float Hysteresis;
		float NormalBias;
		float ViewBias;
		float3 RainSource;  // Direction towards the rain's origin
		float SkyScale;
		int3 FineBase;  // GridBase of the fine grid
		uint MultiBounce;
		uint DebugView;
		float SurfaceAmbient;  // Share of the game's ambient light that surfaces on screen get besides the probes' light
		float MinFrontfaceDistance;
		uint SunMode;          // Directional light that the game draws without shadows. 0: lights everything, 1: only ray hits, 2: only ray hits, with traced shadows
		float HitAmbient;      // Share of the game's ambient light that ray hits get
		float BounceExponent;  // Applied to the albedo of ray hits. Below 1, light bounces brighter
		uint GameLight;        // The probes do not light surfaces: they have the game's ambient and directional light
		float LongestHistory;  // Limit for ProbeHysteresis, in updates
	};

	Buffer<uint> ProbeTable : register(t30);           // Per grid point: probe index + 1, 0 for none, or RESTING_POINT + 1
	StructuredBuffer<uint> ProbeCell : register(t29);  // Per probe: its table index
	SamplerState LinearClampSampler : register(s0);
#endif

	// Whether rays that hit nothing see the sky
	bool HasSky()
	{
		return !(SharedData::InInterior || SharedData::HideSky);
	}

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

	// Random rotation (unit quaternion) of a cycle's rays, except the fixed ones. Probes in the same cycle share it, so
	// that the sampling error varies smoothly from probe to probe
	float4 CycleRotation(uint cycle)
	{
		uint seed = Hash(cycle % ROTATIONS * 0x27D4EB2F + 1);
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

	// Two sets of spherical Fibonacci points. The fixed rays never rotate: relocation and change detection need
	// comparable rays. The others rotate every cycle, which averages out what a single set misses
	float3 RayDirection(uint ray, float4 rotation)
	{
		static const float4 STILL = float4(0.3535534, 0.1913417, 0.4619398, 0.7905694);  // Unit quaternion
		bool stays = FixedRay(ray);
		uint index = stays ? ray / FIXED_RAY_STRIDE : ray - ray / FIXED_RAY_STRIDE - 1;
		uint count = stays ? FIXED_RAYS : RAYS_PER_PROBE - FIXED_RAYS;
		float4 q = stays ? STILL : rotation;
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

	// Two unit vectors perpendicular to a direction and to each other
	void Basis(float3 direction, out float3 across, out float3 along)
	{
		across = normalize(cross(direction, abs(direction.z) < 0.9 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0)));
		along = cross(direction, across);
	}

	// Four half floats. UnpackRay reverses it
	uint2 PackHalf(float4 v)
	{
		uint4 h = f32tof16(v);
		return h.xz | h.yw << 16;
	}

	// Radiance and distance as four half floats. Distance 0 means not traced, below 0 a back face
	uint2 PackRay(float3 radiance, float range)
	{
		radiance = min(radiance, 60000.0);
		float stored = clamp(abs(range), 1e-3, MAX_RAY_DISTANCE);
		return PackHalf(float4(radiance, range < 0.0 ? -stored : stored));
	}

	float4 UnpackRay(uint2 p)
	{
		return f16tof32(uint4(p.x & 0xFFFF, p.x >> 16, p.y & 0xFFFF, p.y >> 16));
	}

	// Whether a stored distance is that of a ray that hit nothing
	bool Missed(float range)
	{
		return range >= 0.99 * MAX_RAY_DISTANCE;
	}

	// Two grids: a coarse one over the loaded cells and a fine one around the camera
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

	// The probe at a grid point, or NO_PROBE or RESTING_POINT
	uint FindProbe(int3 coord, bool fine)
	{
		return ProbeTable[RingPlace(coord, fine)] - 1;
	}

	// The grid point of a table index
	int3 RingCoord(uint place)
	{
		bool fine = place >= GRID_PLACES;
		uint3 ring = uint3(GridRing(fine));
		uint index = fine ? place - GRID_PLACES : place;
		int3 stored = int3(index % ring.x, (index / ring.x) % ring.y, index / (ring.x * ring.y));
		return GridStart(fine) + ((stored - GridStart(fine)) & (int3(ring) - 1));
	}

	// The lowest corner of the cell around a position, and the position within the cell from 0 to 1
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

	// The inner texel that an octahedral border texel copies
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

	// Enumerates the border texels of a tile: index runs around it, tile - 1 texels per side
	uint2 BorderTexel(uint index, uint tile)
	{
		uint last = tile - 1, side = index / last, along = index % last;
		return side == 0 ? uint2(along, 0) : (side == 1 ? uint2(last, along) : (side == 2 ? uint2(last - along, last) : uint2(0, last - along)));
	}

	bool OnEdge(uint2 texel, uint texels)
	{
		return any(texel == 1) || any(texel == texels);
	}

	// Index below 4 * texels of an inner edge texel. The border only copies these
	uint EdgePlace(uint2 texel, uint texels)
	{
		uint2 i = texel - 1;
		if (texel.y == 1 || texel.y == texels)
			return i.x + (texel.y == 1 ? 0 : texels);
		return i.y + (texel.x == 1 ? 2 : 3) * texels;
	}

#if !defined(RTGI_FORWARD)
	// Spacing of the grid a probe belongs to
	float ProbeSpacing(uint probe)
	{
		return GridSpacing(ProbeCell[probe] >= GRID_PLACES);
	}

	// Trace list entry: x = probe index | slice << 24, y = the probe's cycle
	uint EntryRay(uint entry, uint slice, uint j)
	{
		return entry < FullCount ? j * (RAYS_PER_PROBE / FIRST_RAYS) : j * SLICE_STRIDE + slice;
	}

	uint EntryRayCount(uint entry)
	{
		return entry < FullCount ? FIRST_RAYS : SLICE_RAYS;
	}

	// The share of its history a probe keeps in an update. It grows while the light is stable, to average out the noise
	// of the individual ray sets
	float ProbeHysteresis(uint info)
	{
		float shortest = 1.0 / max(1.0 - Hysteresis, 1e-3);
		return 1.0 - 1.0 / min(shortest + float(info >> PROBE_AGE_SHIFT), max(LongestHistory, shortest));
	}

	// Appends an event for the CPU. The first element counts them
	void Report(RWStructuredBuffer<uint> events, uint probe, uint event)
	{
		uint slot;
		InterlockedAdd(events[0], 1, slot);
		if (slot < MAX_EVENTS)
			events[slot + 1] = probe | (event << 24);
	}

	// Rounds stochastically to half float precision. Stores truncate, and with a long history a step up is often smaller
	// than that error: without this, only the steps down would count and the light would slowly fade
	float4 StoreHalf(float4 value, uint2 texel, uint2 entry)
	{
		uint random = Hash(texel.x + texel.y * 8192 + Hash(entry.y * SLICE_STRIDE + (entry.x >> 24)));
		uint4 parts = uint4(random, random >> 8, random >> 16, random >> 19) & 0x1FFF;
		return value > 0.0 ? asfloat((asuint(value) + parts) & ~0x1FFFu) : value;
	}
#endif
}

#endif  // __RTGI_COMMON_HLSLI__
