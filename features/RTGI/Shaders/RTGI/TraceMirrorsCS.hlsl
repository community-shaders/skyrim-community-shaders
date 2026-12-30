#define BOTH_SCENES
#include "RTGI/MirrorRays.hlsli"
#include "RTGI/Shading.hlsli"

// First part of the rays of water and smooth surfaces. What a ray hits on screen has its light there, except for water, fire
// and other effects, which are traced. All other rays are traced against the dynamic BVH and listed for ShadeMirrorsCS
Texture2D<float> NearestDepth : register(t14);  // Made by MirrorDepthCS
RWStructuredBuffer<RTGI::MirrorRay> RaysRW : register(u0);
RWBuffer<uint> ArgumentsRW : register(u1);     // Dispatch arguments of ShadeMirrorsCS, and the number of rays in [3]
RWTexture2D<float4> SamplesRW : register(u2);  // One texel per block: linear light multiplied by its share, and SampleAlpha()

namespace RTGI
{
	static const float FARTHEST = 2e5;  // Units. Beyond all land

	struct ScreenRay
	{
		float3 from, way;  // Pixels and depth
		float wFrom, wTo;

		// Distance in units after a share of the way on screen
		float Range(float s)
		{
			return FARTHEST * s * wFrom / max((1.0 - s) * wTo + s * wFrom, 1e-6);
		}
	};

	// Follows a ray over the screen, through squares of pixels in which it stays in front of everything. Returns true if the
	// screen shows what it hits, or that it hits nothing. start is the distance up to which it hits nothing. Water does not
	// count as shown, as the colour is that of the ground below
	bool FollowOnScreen(float3 origin, float3 direction, out uint2 seen, out bool hits, out float start)
	{
		static const uint MOST_STEPS = 80;
		static const float NEAR = 16.0, THICKNESS = 4.0, THICKNESS_SHARE = 0.01;
		seen = 0;
		hits = false;
		start = 0.0;
		float4 a = mul(FrameBuffer::CameraViewProj, float4(origin, 1.0)), slope = mul(FrameBuffer::CameraViewProj, float4(direction, 0.0));
		// Rays towards the camera soon leave the screen
		if (a.w < NEAR || slope.w < 0.0)
			return false;
		float4 b = a + slope * FARTHEST;
		float3 from = a.xyz / a.w, to = b.xyz / b.w;
		ScreenRay ray;
		float2 size = float2(Dimensions);
		ray.from = float3((from.xy * float2(0.5, -0.5) + 0.5) * size, from.z);
		ray.way = float3((to.xy * float2(0.5, -0.5) + 0.5) * size, to.z) - ray.from;
		ray.wFrom = a.w;
		ray.wTo = b.w;
		float2 way = abs(ray.way.xy) < 1e-3 ? 1e-3 : ray.way.xy, ahead = way > 0.0 ? 1.0 : 0.0;
		float2 edges = (ahead * size - ray.from.xy) / way;
		float edge = min(edges.x, edges.y), last = min(edge, 1.0);
		float nudge = 0.01 / max(abs(way.x), abs(way.y));

		// The first pixel is the reflecting surface itself
		float s = 1.0 / max(abs(way.x), abs(way.y));
		uint level = 0;
		[loop] for (uint i = 0; i < MOST_STEPS && s < last; i++)
		{
			float2 place = ray.from.xy + way * s;
			float whole = float(1u << level);
			float2 cell = floor(place / whole), borders = ((cell + ahead) * whole - ray.from.xy) / way;
			float exit = min(min(borders.x, borders.y) + nudge, last);
			float nearest = NearestDepth.mips[level][uint2(cell)];
			if (ray.from.z + ray.way.z * exit < nearest) {
				s = max(exit, s + nudge);
				level = min(level + 1, MIRROR_DEPTH_MIPS - 1);
			} else if (level > 0)
				level--;
			else {
				// Meets the surface in this pixel, unless it is already well behind it
				float before = SharedData::GetScreenDepth(ray.from.z + ray.way.z * s), surface = SharedData::GetScreenDepth(nearest);
				start = max(ray.Range(s) - THICKNESS, 0.0);
				seen = uint2(cell);
				hits = before < surface + THICKNESS + THICKNESS_SHARE * surface;
				hits = hits && !IsWater(seen) && MeetsShownSide(seen, direction);
				return hits;
			}
		}
		start = ray.Range(min(s, last));
		return edge >= 1.0 && s >= last;
	}

	void TraceMirror(uint2 block)
	{
		static const uint SHADE_GROUP = 64;
		uint2 pixel = RayPixel(block);
		Mirror mirror;
		float3 origin, direction;
		if (IsCoarse(RoughnessAt(pixel)) && any(block != AreaBlock(pixel / MIRROR_AREA)))
			return;
		if (!LoadMirror(pixel, mirror))
			return;
		MirrorReflection(pixel, mirror, origin, direction);
		float3 eye = FrameBuffer::CameraPosAdjust.xyz;
		uint seed = Hash(pixel.x + pixel.y * Dimensions.x + Hash(SharedData::FrameCount));
		uint2 seen;
		bool hits;
		float start;
		bool shown = FollowOnScreen(origin, direction, seen, hits, start);
		Hit fire = (Hit)0;
		[branch] if (shown)
		{
			EmptyUntil = FAR;
			Trace(origin + eye, direction, hits ? start : RAY_LENGTH, false, seed, fire);
			EmptyUntil = 0.0;
			// The screen shows the ground below water that is not drawn yet
			shown = !UnderWater(fire);
		}
		[branch] if (shown)
		{
			float4 light;
			float3 effect = EffectLight(fire);
			if (hits)
				light = float4(Fogged(ScreenLight(seen) + effect, origin + eye, direction, start), 1.0);
			else
				light = BeyondMirror(mirror, direction) + float4(effect, 0.0);
			SamplesRW[block] = float4(LimitLight(light.rgb), SampleAlpha(light.a, hits ? start : RAY_LENGTH));
			return;
		}
		SamplesRW[block] = 0.0;

		MirrorRay found;
		found.dynamicPosition = 0.0;
		found.pixel = pixel.x | pixel.y << 16;
		found.normal = NOTHING;
		found.albedo = 0;
		found.glow = 0;
		found.start = start;
		uint nodes, stride;
		DynamicTopNodes.GetDimensions(nodes, stride);
		[branch] if (nodes > 0 && start < DYNAMIC_REACH)
		{
			Hit hit;
			Dynamic = CullBackFaces = true;
			if (Trace(origin + eye + direction * start, direction, DYNAMIC_REACH - start, false, seed, hit)) {
				float3 facing = HitNormal(hit);
				float3 color = Color::LambertAlbedo(HitColor(hit));
				uint3 glow = f32tof16(min(HitGlow(hit, color), MAX_MIRROR_LIGHT));
				found.dynamicPosition = origin + eye + direction * (start + hit.range);
				found.normal = PackDirection(hit.frontFace ? facing : -facing);
				found.albedo = PackColor(color);
				found.glow = uint2(glow.x | glow.y << 16, glow.z | RoomOf(hit.instance) << 16);
			}
		}
		uint place, before, capacity;
		RaysRW.GetDimensions(capacity, stride);
		InterlockedAdd(ArgumentsRW[3], 1, place);
		if (place >= capacity)
			return;
		InterlockedMax(ArgumentsRW[0], place / SHADE_GROUP + 1, before);
		RaysRW[place] = found;
	}
}

// Every other block of the listed areas
[numthreads(32, 1, 1)] void main(uint index : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	static const uint PER_ROW = RTGI::MIRROR_AREA / RTGI::MIRROR_BLOCK / 2, RAYS = RTGI::MIRROR_AREA / RTGI::MIRROR_BLOCK * PER_ROW;
	RTGI::GroupThread = thread;
	uint2 area;
	if (!RTGI::ListedArea(index / RAYS, area))
		return;
	uint2 at = uint2(index % PER_ROW, index % RAYS / PER_ROW);
	uint2 block = area * (RTGI::MIRROR_AREA / RTGI::MIRROR_BLOCK) + uint2(at.x * 2 + ((at.y + SharedData::FrameCount) & 1), at.y);
	if (all(block * RTGI::MIRROR_BLOCK < RTGI::Dimensions))
		RTGI::TraceMirror(block);
}
