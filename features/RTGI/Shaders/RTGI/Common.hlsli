#ifndef __RTGI_COMMON_HLSLI__
#define __RTGI_COMMON_HLSLI__

#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"

// World space probes on nested grids around the camera, each with twice the spacing of the one before. The last one covers
// the loaded cells. Probes come from a fixed pool and are only assigned to grid points
// near the camera and to those that the screen needs; ProbeTable maps grid points to probes. Everything about them is
// decided on the GPU, in every frame: ReleaseProbesCS releases those that nothing needs anymore, MarkProbesCS and RequestNearCS
// request what is missing, PlaceProbesCS assigns them, and ScheduleProbesCS selects those to update. An update traces all rays of a probe
// and blends the result into its maps. New probes get their light in the frame in which they are placed, the others take turns, distant ones
// less often. Only where the pool has no probe left, FarField.hlsli stands in.
// Lengths are in game units, positions are absolute unless named otherwise, and radiance is linear.
namespace RTGI
{
	// Mirrors RTGI.h and RTGI.cpp
	static const uint POOL = 16384;       // Probes
	static const uint POOL_ACROSS = 128;  // Tiles per atlas row
	static const uint GRIDS = 4;
	static const int GRID_SIDE = 64;                  // Points of a grid per axis. A power of two, see TablePlace
	static const int3 NEAR_COUNTS = int3(16, 16, 8);  // Box around the camera in the finest grid that always has probes
	static const uint REQUESTED = 1;                  // Table entry of a point that waits for a probe. Larger ones are the probe index + TABLE_PROBES
	static const uint TABLE_PROBES = 2;
	static const uint MAX_REQUESTS = 8192;        // Probe requests per frame
	static const uint KEPT_FRAMES = 2;            // In which a probe stays after the screen has last used it
	static const uint RAYS_PER_PROBE = 256;       // In an update close to the camera. Their number falls with the distance, see WantedRays
	static const uint PLACING_RAYS = 32;          // The first of them carry no light. They decide where a probe is placed
	static const uint FEW_RAYS = 64;              // In an update of a distant probe, and in the first one of many new probes. See ScheduleProbesCS.hlsl
	static const float FEW_RAYS_BEYOND = 2800.0;  // Distance from the camera: 40 m
	static const uint RAY_GROUP = 64;             // Rays of a thread group
	static const uint MOST_GROUPS = 8192;         // Of them in a round. Mirrors RTGI::UpdateProbes
	static const uint IRRADIANCE_TEXELS = 6;      // Per side. Tiles add a border of one texel
	static const uint IRRADIANCE_TILE = 8;
	static const uint DISTANCE_TEXELS = 14;
	static const uint DISTANCE_TILE = 16;
	static const uint RADIANCE_TEXELS = 10;        // Without a border, as nothing filters it
	static const float RADIANCE_SHARPNESS = 0.35;  // Cosine power of a texel's lobe over the square of the texels per side. With narrower ones a light would count more or less by how near it is to a texel
	static const float IRRADIANCE_GAMMA = 5.0;     // Stored as (E / most)^(1 / gamma), so that blending is perceptually even
	static const float LEAF_OCCLUSION = 0.7;       // Share of the ambient occlusion on leaves. They are partly transparent, and their gaps are missing from the occluders
	static const float MOST_IRRADIANCE = 32.0;     // Largest value the 10 bit irradiance map can hold
	static const uint PROBE_BACKFACES = 0x3F;      // Share of the rays that saw a back face
	static const uint PROBE_SHELTER_SHIFT = 6;     // Share of the rain that reaches the probe
	static const uint PROBE_SHELTER = 0x7F;        // Its largest value
	static const uint PROBE_INSIDE = 0x2000;       // Inside geometry: more than a quarter of the rays that place it saw one
	static const uint PROBE_RELIT = 0x4000;        // All light has changed: the next update drops the stored light
	static const uint PROBE_GRID_SHIFT = 16;       // Grid that the probe belongs to
	static const uint PROBE_GRID = 0x3;
	static const uint PROBE_LISTED = 0x40000;    // Is updated in this round
	static const uint PROBE_GROUPS_SHIFT = 19;   // Groups of rays in the last update, less one
	static const uint PROBE_GROUPS = 0x3;
	static const uint PROBE_UPDATES_SHIFT = 21;  // Updates since the probe was placed or moved
	static const uint PROBE_UPDATES = 0x1F;      // Their largest value
	static const uint PROBE_MOVES_SHIFT = 26;    // Moves in a row
	static const uint PROBE_MOVES = 0xF;
	static const uint PROBE_TRACED = 0x40000000;           // Has light
	static const float MAX_RAY_DISTANCE = 60000.0;         // Stored for rays that hit nothing
	static const float RAY_LENGTH = 14000.0;               // Of probe rays and reflections: 200 m
	static const uint3 VOLUME_COUNTS = uint3(32, 20, 32);  // Cells of the light volume for effects and water: across, down and along the view
	static const float VOLUME_NEAR = 35.0;                 // Where its first slice begins: 0.5 m
	static const float VOLUME_FAR = 11200.0;               // Where its last slice ends: 160 m, inside the last grid

#if defined(RTGI_FORWARD)
	// A structured buffer, as the game's shaders have no free constant buffer slot
	struct ForwardGrid
	{
		float3 Center;
		float Step;
		int4 Bases[GRIDS];
		uint Ready;
		float NormalOffset;
		float ViewOffset;
		uint BouncedSun;       // Surfaces do not get the directional light, only the probes' rays do
		uint Diffuse;          // The probes' light takes the place of the game's ambient light
		uint Reflections;      // The probes and rays give the reflections
		float4 VolumeClip[3];  // Rows x, y and w of the camera matrix that the light volume was made with. Zero without a volume
	};
	StructuredBuffer<ForwardGrid> Grids : register(t59);
	Buffer<uint> ProbeTable : register(t32);

#	define GridEye Grids[0].Center
#	define Spacing Grids[0].Step
#	define GridBases Grids[0].Bases
#	define NormalBias Grids[0].NormalOffset
#	define ViewBias Grids[0].ViewOffset
// Samples stay inside a tile's border, so the address mode does not matter
#	define LinearClampSampler LinearSampler
#else
	// Mirrors RTGI::Constants
	cbuffer RTGICB : register(b0)
	{
		float3 GridEye;         // Camera position
		float Spacing;          // Between the probes of the finest grid
		int4 GridBases[GRIDS];  // Grid coordinates of the lowest corners
		float3 RainSource;      // Direction towards the rain's origin
		float UpdateBudget;     // Groups of rays in this frame. New probes are traced in any case and count towards it
		int3 NearCorner;        // Lowest point of the box around the camera that always has probes
		uint OldestCacheUse;    // Tiles of the radiance cache that no ray has hit since this frame are released
		uint Frame;
		uint Restart;  // 1: all probes start again, as the scene has changed. 2: all light has changed. 3: another round for those that are left
		uint2 Dimensions;
		uint Turn;         // Counts the rounds of updates. There is one per frame, and more when all probes start again
		float NormalBias;  // In the finest grid, like the next
		float ViewBias;
		float MinFrontfaceDistance;
		uint MultiBounce;
		uint DebugView;
		uint SunMode;            // Directional light that the game draws without shadows. 0: lights everything, 1: only ray hits, 2: only ray hits, with traced shadows
		float SkylightLeaking;   // Share of the ambient light that rays bring from hits far away
		float BounceExponent;    // Applied to the albedo of ray hits. Below 1, light bounces brighter
		uint GameLight;          // The probes do not light surfaces: they have the game's ambient and directional light
		float FrameTime;         // Seconds, limited after long frames
		uint OldestUseWhenFull;  // OldestCacheUse while hardly any tiles are left, and for full buckets
		uint CacheTime;          // Clock of the radiance cache, in steps of 1 / CACHE_CLOCK seconds
		uint SkyFace;            // First face of the sky that is prefiltered in this frame
		float EffectsWeight;     // Of the last frame's effects in reflections, from the game's settings
		uint Reflections;        // The settings. 1: on, 2: with characters and loose objects that are not on screen
		float3 SunLight;         // For ray hits. SharedData::DirLightColor, but without flashes of lightning
		float LightFade;         // How much faster than usual old light is forgotten, per second, as the time of day runs fast
	};

#	if defined(PROBE_TABLE)
	RWBuffer<uint> ProbeTable : register(PROBE_TABLE);
#	else
	Buffer<uint> ProbeTable : register(t30);  // Per grid point: 0 for no probe, or see above
#	endif
	StructuredBuffer<uint2> ProbeCell : register(t29);       // Per probe: its grid point, see PackCell
	StructuredBuffer<float3> RayDirections : register(t43);  // See RayDirection
	SamplerState LinearClampSampler : register(s0);
#endif

	// Distance along the view to the middle of a slice of the light volume. Slices grow in proportion to it
	float VolumeDepth(uint slice)
	{
		return VOLUME_NEAR * pow(VOLUME_FAR / VOLUME_NEAR, (float(slice) + 0.5) / float(VOLUME_COUNTS.z));
	}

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

	// The direction of a cube map's texel
	float3 CubeDirection(uint3 texel, float size)
	{
		float2 p = (float2(texel.xy) + 0.5) / size * 2.0 - 1.0;
		const float3 faces[6] = { float3(1.0, -p.y, -p.x), float3(-1.0, -p.y, p.x), float3(p.x, 1.0, p.y), float3(p.x, -1.0, -p.y), float3(p.x, -p.y, 1.0), float3(-p.x, -p.y, -1.0) };
		return normalize(faces[texel.z]);
	}

	// Whether the pixels before one continue its surface better than those after it, by the depths of two on each side
	bool ContinuesBefore(float beforeLast, float before, float depth, float after, float afterNext)
	{
		return abs(2.0 * before - beforeLast - depth) < abs(2.0 * after - afterNext - depth);
	}

	// Two unit vectors perpendicular to a direction and to each other
	void Basis(float3 direction, out float3 across, out float3 along)
	{
		across = normalize(cross(direction, abs(direction.z) < 0.9 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0)));
		along = cross(direction, across);
	}

	// Light in the encoding of the irradiance map
	float3 EncodeLight(float3 light)
	{
		return pow(saturate(light / MOST_IRRADIANCE), 1.0 / IRRADIANCE_GAMMA);
	}

	// With 10 bits per channel and at most MOST_IRRADIANCE
	uint PackRadiance(float3 radiance, float rounding = 0.5)
	{
		uint3 stored = uint3(min(EncodeLight(radiance) * 1023.0 + rounding, 1023.0));
		return stored.r | stored.g << 10 | stored.b << 20;
	}

	float3 UnpackRadiance(uint p)
	{
		float3 stored = float3(uint3(p, p >> 10, p >> 20) & 0x3FF) / 1023.0, square = stored * stored;
		return MOST_IRRADIANCE * square * square * stored;
	}

	// Radiance, the distance as a half float, and the plane that was hit. Distance 0 means not traced, below 0 a back face
	uint2 PackRay(float3 radiance, float range, float3 plane)
	{
		float distance = clamp(abs(range), 1e-3, MAX_RAY_DISTANCE);
		int2 facing = int2(round(OctEncode(plane) * 127.0));
		return uint2(PackRadiance(radiance), f32tof16(range < 0.0 ? -distance : distance) | (facing.x & 0xFF) << 16 | (facing.y & 0xFF) << 24);
	}

	float4 UnpackRay(uint2 p)
	{
		return float4(UnpackRadiance(p.x), f16tof32(p.y));
	}

	// Normal of the plane that a ray hit, on the side of the ray
	float3 UnpackPlane(uint2 p)
	{
		return OctDecode(float2(int2(p.y << 8, p.y) >> 24) / 127.0);
	}

	// Whether a stored distance is that of a ray that hit nothing
	bool Missed(float range)
	{
		return range >= 0.99 * MAX_RAY_DISTANCE;
	}

	float GridSpacing(uint grid)
	{
		return Spacing * float(1u << grid);
	}

	uint ProbeGrid(uint info)
	{
		return info >> PROBE_GRID_SHIFT & PROBE_GRID;
	}

	// Table index of a grid point. The grids wrap around in the table, so moving them moves no entries
	uint TablePlace(int3 coord, uint grid)
	{
		uint3 place = uint3(coord & (GRID_SIDE - 1));
		return place.x + GRID_SIDE * (place.y + GRID_SIDE * (place.z + GRID_SIDE * grid));
	}

	// The grid and its point of a table index
	int3 TableCoord(uint index, out uint grid)
	{
		static const uint SIDE = GRID_SIDE;
		grid = index / (SIDE * SIDE * SIDE);
		int3 place = int3(index % SIDE, index / SIDE % SIDE, index / (SIDE * SIDE) % SIDE), base = GridBases[grid].xyz;
		return base + ((place - base) & (GRID_SIDE - 1));
	}

	// The probe at a grid point. POOL or larger if there is none, for which its state reads as 0: not traced
	uint FindProbe(int3 coord, uint grid)
	{
		return ProbeTable[TablePlace(coord, grid)] - TABLE_PROBES;
	}

	// The cell of eight probes that lights a surface
	struct GridCell
	{
		uint grid;
		float spacing;
		float3 position;  // Of the lookup: away from the surface, which hides probes less that way
		int3 corner;      // Lowest grid point
		float3 alpha;     // Place of the lookup within the cell, from 0 to 1
		float share;      // Fades out towards the end of a grid
	};

	// Distance from the camera to a grid's end, in cells. It leaves room for the camera's cell and the lookup's offset
	static const float GRID_REACH = GRID_SIDE / 2 - 2;

	// The finest grid that reaches a surface, and how many cells are left to its end
	uint FinestGrid(float3 surface, out float left)
	{
		float3 away = abs(surface - GridEye);
		float most = max(away.x, max(away.y, away.z)) / Spacing;
		uint grid = uint(clamp(ceil(log2(most / GRID_REACH)), 0.0, float(GRIDS - 1)));
		left = GRID_REACH - most / float(1u << grid);
		return grid;
	}

	GridCell CellAround(float3 surface, float3 normal, float3 view, uint grid)
	{
		static const float WIDTH = 4.0;  // Cells that the last grid fades out over
		GridCell cell;
		cell.grid = grid;
		cell.spacing = GridSpacing(grid);
		cell.position = surface + (normal * NormalBias + view * ViewBias) * float(1u << grid);
		float3 place = cell.position / cell.spacing;
		int3 base = GridBases[grid].xyz;
		cell.corner = clamp(int3(floor(place)), base, base + GRID_SIDE - 2);
		cell.alpha = saturate(place - float3(cell.corner));
		float3 away = abs(surface - GridEye);
		cell.share = grid < GRIDS - 1 ? 1.0 : saturate((GRID_REACH - max(away.x, max(away.y, away.z)) / cell.spacing) / WIDTH);
		return cell;
	}

	// The grids to light a surface with. In the last cell before a grid ends it fades into the next one, so that the light does
	// not change in a step when the camera moves
	struct GridPair
	{
		uint first;
		uint count;   // 1 or 2
		float share;  // Of the second
	};

	GridPair FindGrids(float3 surface)
	{
		GridPair grids;
		float left;
		grids.first = FinestGrid(surface, left);
		grids.share = grids.first < GRIDS - 1 ? saturate(1.0 - left) : 0.0;
		grids.count = grids.share > 0.0 ? 2 : 1;
		return grids;
	}

	// The cell of one of them. Its share is what it contributes
	GridCell CellOf(GridPair grids, uint i, float3 surface, float3 normal, float3 view)
	{
		GridCell cell = CellAround(surface, normal, view, grids.first + i);
		cell.share *= i ? grids.share : 1.0 - grids.share;
		return cell;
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

	// The square root of the stored light. Probes are blended as square roots
	float3 IrradianceRoot(float3 stored)
	{
		return sqrt(MOST_IRRADIANCE) * pow(abs(stored), 0.5 * IRRADIANCE_GAMMA);
	}

	// The offset of a probe from its grid point, which is less than half the spacing, with 10 bits per axis. No offset is exact
	uint PackOffset(float3 offset, float spacing)
	{
		uint3 steps = uint3(clamp(offset / spacing, -0.5, 0.5) * 1022.0 + 511.5);
		return steps.x | steps.y << 10 | steps.z << 20;
	}

	float3 UnpackOffset(uint packed, float spacing)
	{
		return (float3(packed & 0x3FF, packed >> 10 & 0x3FF, packed >> 20) - 511.0) * (spacing / 1022.0);
	}

#if !defined(RTGI_FORWARD)
	static const uint CELL_HELD = 0x10000;  // Set in y while the probe is assigned

	uint2 PackCell(int3 coord)
	{
		return uint2(uint(coord.x) & 0xFFFF | uint(coord.y) << 16, uint(coord.z) & 0xFFFF | CELL_HELD);
	}

	int3 UnpackCell(uint2 cell)
	{
		return int3(cell.x << 16, cell.x, cell.y << 16) >> 16;
	}

	// Counters of a round. A buffer holds two sets, of this round and of the last. Mirrors RTGI::ReadStatistics
	static const uint COUNT_SEEN = 0;
	static const uint COUNT_PLACED = 1;  // New probes
	static const uint COUNT_DUE = 2;     // The next ones count groups of rays: of the other probes that want an update
	static const uint COUNT_NEW = 3;     // Of whole updates for all new probes
	static const uint COUNT_WHOLE = 4;   // Of those that are still within the budget
	static const uint COUNT_LISTED = 5;  // Of all updates
	static const uint COUNT_WAITS = 8;   // Of the next updates by their turn, see TurnClass in ScheduleProbesCS.hlsl
	static const uint WAIT_CLASSES = 56;

	uint Counter(uint kind, uint ago)
	{
		return ((Turn - ago) & 1) * (COUNT_WAITS + WAIT_CLASSES) + kind;
	}

	// An entry of the list of updates: the probe, the number of its groups of rays, and the first of them. The groups have a list too,
	// with the number of the group within the update instead
	static const uint LISTED_GROUPS_SHIFT = 14;

	uint ListProbe(uint probe, uint groups, uint group)
	{
		return probe | (groups - 1) << LISTED_GROUPS_SHIFT | group << 16;
	}

	uint ListedProbe(uint listed)
	{
		return listed & (POOL - 1);
	}

	uint ListedGroup(uint listed)
	{
		return listed >> 16;
	}

	uint RayCount(uint listed)
	{
		return ((listed >> LISTED_GROUPS_SHIFT & PROBE_GROUPS) + 1) * RAY_GROUP;
	}

	// The rays of a probe's update, by the place of its grid point. The further away a probe is, the fewer pixels it covers. Their number falls
	// by a group of rays at a time, along a line that reaches FEW_RAYS at FEW_RAYS_BEYOND
	uint WantedRays(float3 place)
	{
		static const float GROUPS = float(RAYS_PER_PROBE / RAY_GROUP), LEAST = float(FEW_RAYS / RAY_GROUP);
		return uint(clamp(ceil(GROUPS - (GROUPS - LEAST) * distance(place, GridEye) / FEW_RAYS_BEYOND), LEAST, GROUPS)) * RAY_GROUP;
	}

	// The rays that tell whether a probe is inside geometry and, unless it only has few, where it is placed. Few rays all do so, and also carry light
	uint PlacingRays(uint count)
	{
		return count == FEW_RAYS ? FEW_RAYS : PLACING_RAYS;
	}

	// The first ray that carries light
	uint FirstLight(uint count)
	{
		return count == FEW_RAYS ? 0 : PLACING_RAYS;
	}

	// Spherical Fibonacci points, the same in every update, so that little changes in a still scene. Neighbours have similar
	// errors. Each number of rays has a set of its own: first its PLACING_RAYS, then the others, both sorted into groups of similar directions
	float3 RayDirection(uint ray, uint count)
	{
		return RayDirections[count / RAY_GROUP * (count - RAY_GROUP) / 2 + ray];
	}

	// What a probe keeps of its last rays with light, for FilterRaysCS.hlsl: the radiance with 9 bits per channel, and the distance in cells in steps
	// of a third of its doubling. 0 for back faces
	static const uint KEPT_RAYS = RAYS_PER_PROBE - PLACING_RAYS;
	static const float KEPT_NEAREST = 0.5, KEPT_STEPS = 3.0;

	uint PackKeptRay(float3 radiance, float cells)
	{
		if (cells <= 0.0)
			return 0;
		uint3 stored = uint3(min(EncodeLight(radiance) * 511.0 + 0.5, 511.0));
		return stored.r | stored.g << 9 | stored.b << 18 | uint(clamp(log2(cells / KEPT_NEAREST) * KEPT_STEPS + 1.5, 1.0, 31.0)) << 27;
	}

	// The distance is 0 for back faces
	float4 UnpackKeptRay(uint p)
	{
		float3 stored = float3(uint3(p, p >> 9, p >> 18) & 0x1FF) / 511.0, square = stored * stored;
		uint steps = p >> 27;
		return float4(MOST_IRRADIANCE * square * square * stored, steps ? KEPT_NEAREST * exp2((float(steps) - 1.0) / KEPT_STEPS) : 0.0);
	}

	static const uint RAY_PARTS = 4;  // Each is spread over the whole sphere

	// The most that a probe keeps of its light in an update. The light counts as changed if all RAY_PARTS of the rays find it brighter, or
	// all darker, than it was. changed is the smallest of these differences, as a share of the light in the encoding of the irradiance map: 0.05
	// is a quarter of the light itself, and 0.15 a half
	float MostKept(float changed)
	{
		static const float KEPT = 0.75, UNCHANGED = 0.05, CHANGED = 0.15;
		return KEPT * (1.0 - smoothstep(UNCHANGED, CHANGED, changed));
	}

	// The share of its history that a probe keeps in an update. The first ones after a placement or a move are averaged
	float History(uint info, float most)
	{
		float updates = float(info >> PROBE_UPDATES_SHIFT & PROBE_UPDATES);
		return info & PROBE_RELIT ? 0.0 : min(most, updates / (updates + 1.0));
	}

	// The share of old light that is still right after some time, as the time of day changes the light everywhere
	float StillRight(float fade, float seconds)
	{
		return exp(-fade * seconds);
	}

	// Rounds up or down at random to the precision of a map, so that small steps are not lost on average
	float4 RandomRounding(uint2 texel)
	{
		uint random = Hash(texel.x + texel.y * 8192 + Hash(Frame));
		return float4(uint4(random, random >> 8, random >> 16, random >> 24) & 0xFF) / 256.0;
	}

	float3 StoreUnorm10(float3 value, uint2 texel)
	{
		return floor(saturate(value) * 1023.0 + RandomRounding(texel).rgb) / 1023.0;
	}

	float StoreUnorm8(float value, uint2 texel)
	{
		return floor(saturate(value) * 255.0 + RandomRounding(texel).r) / 255.0;
	}

	// For R11G11B10_FLOAT, which has 6, 6 and 5 bits of mantissa
	float3 StoreSmallFloat(float3 value, uint2 texel)
	{
		static const uint3 lost = (1u << uint3(17, 17, 18)) - 1;
		return value > 0.0 ? asfloat((asuint(value) + uint3(RandomRounding(texel).rgb * float3(lost))) & ~lost) : 0.0;
	}
#endif
}

#endif  // __RTGI_COMMON_HLSLI__
