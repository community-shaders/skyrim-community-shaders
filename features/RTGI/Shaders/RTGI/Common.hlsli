#ifndef __RTGI_COMMON_HLSLI__
#define __RTGI_COMMON_HLSLI__

#include "Common/Math.hlsli"

// Camera centred cascades of world space probes. Each probe keeps the results of its last 256
// rays. A frame traces a list of probes under a ray budget: new probes all their rays, the others one slice
// of them, and running sums a texel change by the traced rays alone. Lengths are in game units, positions
// absolute unless a name says otherwise. Radiance is linear.
namespace RTGI
{
	static const uint MAX_CASCADES = 6;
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
	static const uint MAX_EVENTS = 2 * 6 * 16 * 16 * 8;                                  // Probe events reported to the CPU a frame: two a probe at most
	static const uint EVENT_RETRACE = 1;                                                 // Trace all its rays again
	static const uint EVENT_INACTIVE = 2;
	static const uint EVENT_ACTIVE = 3;         // And trace all its rays again
	static const uint PROBE_BACKFACES = 0x1FF;  // Rays that saw a back face
	static const uint PROBE_TRACED = 0x10000;
	static const uint PROBE_INACTIVE = 0x20000;
	static const uint PROBE_AGE_SHIFT = 18;         // Above it: updates since its light last changed
	static const uint PROBE_LONGEST_AGE = 16383;    // What those bits hold
	static const float MAX_RAY_DISTANCE = 60000.0;  // What a stored distance can hold

#if defined(RTGI_FORWARD)
	// The game's shaders have no constant buffer to spare
	struct ForwardGrid
	{
		float4 Origins[MAX_CASCADES];
		int4 Bases[MAX_CASCADES];
		int4 Counts;
		uint Cascades;
		float NormalOffset;
		float ViewOffset;
		uint Ready;
	};
	ORG_HEADER_SRV(StructuredBuffer<ForwardGrid>, Grids, 59)

#	define CascadeOrigin Grids[0].Origins
#	define CascadeBase Grids[0].Bases
#	define ProbeCounts Grids[0].Counts
#	define CascadeCount Grids[0].Cascades
#	define NormalBias Grids[0].NormalOffset
#	define ViewBias Grids[0].ViewOffset
// Never past a tile's border, so how it addresses does not matter
#	define LinearClampSampler LinearSampler
#else
	// RTGIFrame's, in RTGI/Resources.hlsli
#	define CascadeOrigin ORG_CB(ProbeFrame).CascadeOrigin
#	define CascadeBase ORG_CB(ProbeFrame).CascadeBase
	static int4 ProbeCounts = ORG_CB(ProbeFrame).ProbeCounts;
	static uint CascadeCount = ORG_CB(ProbeFrame).CascadeCount;
	static uint FullCount = ORG_CB(ProbeFrame).FullCount;
	static uint SliceCount = ORG_CB(ProbeFrame).SliceCount;
	static uint SliceRays = ORG_CB(ProbeFrame).SliceRays;
	static uint SliceStride = ORG_CB(ProbeFrame).SliceStride;
	static uint Frame = ORG_CB(ProbeFrame).Frame;
	static uint LightCount = ORG_CB(ProbeFrame).LightCount;
	static uint BlocksX = ORG_CB(ProbeFrame).BlocksX;
	static uint2 Dimensions = ORG_CB(ProbeFrame).Dimensions;
	static float Hysteresis = ORG_CB(ProbeFrame).Hysteresis;
	static float DistanceSharpness = ORG_CB(ProbeFrame).DistanceSharpness;
	static float NormalBias = ORG_CB(ProbeFrame).NormalBias;
	static float ViewBias = ORG_CB(ProbeFrame).ViewBias;
	static float MinFrontfaceDistance = ORG_CB(ProbeFrame).MinFrontfaceDistance;
	static float BrightnessThreshold = ORG_CB(ProbeFrame).BrightnessThreshold;
	static float VariabilityThreshold = ORG_CB(ProbeFrame).VariabilityThreshold;
	static float VariabilityScale = ORG_CB(ProbeFrame).VariabilityScale;
	static float VariabilityRate = ORG_CB(ProbeFrame).VariabilityRate;
	static float SkyScale = ORG_CB(ProbeFrame).SkyScale;
	static uint MultiBounce = ORG_CB(ProbeFrame).MultiBounce;
	static uint DebugView = ORG_CB(ProbeFrame).DebugView;
	static uint DebugCascade = ORG_CB(ProbeFrame).DebugCascade;

	ORG_HEADER_SAMPLER(SamplerState, LinearClampSampler, 0)
#endif

	float2 OctEncode(float3 n)
	{
		n /= abs(n.x) + abs(n.y) + abs(n.z);
		return n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * (step(0.0, n.xy) * 2.0 - 1.0);
	}

	float3 OctDecode(float2 e)
	{
		float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
		float t = saturate(-n.z);
		n.xy -= t * (step(0.0, n.xy) * 2.0 - 1.0);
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

	// A window's sides are powers of two
	int3 RingPlace(int3 coord)
	{
		return coord & (ProbeCounts.xyz - 1);
	}

	uint ProbeIndex(uint cascade, int3 storage)
	{
		return cascade * uint(ProbeCounts.w) + uint(storage.x + ProbeCounts.x * (storage.y + storage.z * ProbeCounts.y));
	}

	int3 ProbeStorage(uint probe, out uint cascade)
	{
		uint3 n = uint3(ProbeCounts.xyz);
		cascade = probe / uint(ProbeCounts.w);
		uint s = probe % uint(ProbeCounts.w);
		return int3(s % n.x, (s / n.x) % n.y, s / (n.x * n.y));
	}

	// The grid position held at a place: a cascade's window of probes is stored in a ring
	float3 ProbeGridPosition(uint probe, out float spacing)
	{
		uint cascade;
		int3 storage = ProbeStorage(probe, cascade);
		int3 base = CascadeBase[cascade].xyz;
		spacing = CascadeOrigin[cascade].w;
		return float3(base + RingPlace(storage - base)) * spacing;
	}

	uint2 ProbeTile(uint probe)
	{
		uint cascade;
		int3 s = ProbeStorage(probe, cascade);
		return uint2(s.x + s.y * ProbeCounts.x, s.z + cascade * ProbeCounts.z);
	}

	uint2 AtlasTiles()
	{
		return uint2(ProbeCounts.x * ProbeCounts.y, ProbeCounts.z * CascadeCount);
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
		bool2 outside = clamp(i, 0, last) != i;
		if (outside.x && outside.y)
			i = last - clamp(i, 0, last);
		else if (outside.y)
			i = int2(last - i.x, clamp(i.y, 0, last));
		else if (outside.x)
			i = int2(clamp(i.x, 0, last), last - i.y);
		return uint2(i + 1);
	}

#if !defined(RTGI_FORWARD)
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
		return select(value > 0.0, asfloat((asuint(value) + parts) & ~0x1FFFu), value);
	}
#endif
}

#endif  // __RTGI_COMMON_HLSLI__
