#if !defined(SCREEN_ONLY)
#	define BOTH_SCENES
#endif
#include "Common/MotionBlur.hlsli"
#include "RTGI/MirrorRays.hlsli"
#include "RTGI/Shading.hlsli"

// First part of the rays of water and smooth surfaces. What a ray hits on screen has its light there, except for water, fire
// and other effects, which are traced. All other rays are traced against the dynamic BVH and listed for ShadeMirrorsCS. With
// SCREEN_ONLY nothing is traced: the probes give the light of those rays, and the effects are those of the last frame
Texture2D<float> NearestDepth : register(t14);  // Made by MirrorDepthCS
#if defined(SCREEN_ONLY)
Texture2D<float4> EffectsTexture : register(t11);  // The last frame's effects alone, encoded like the scene
#else
RWStructuredBuffer<RTGI::MirrorRay> RaysRW : register(u0);
RWBuffer<uint> ArgumentsRW : register(u1);  // Dispatch arguments of ShadeMirrorsCS, and the number of rays in [3]
#endif
RWTexture2D<float4> SamplesRW : register(u2);  // One texel per block: linear light multiplied by its share, and SampleAlpha()
#if defined(WATER)
RWTexture2D<float> RangesRW : register(u3);  // For the same texels the distance of what the ray hit, in units
#endif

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
#if defined(SCREEN_ONLY)
		float behind = -1.0;  // Where the ray has first passed behind something
#endif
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
#if defined(SCREEN_ONLY)
				// Nothing else knows what is there, so what the ray meets further on is the best guess
				if (!hits) {
					if (behind < 0.0)
						behind = start;
					s = max(exit, s + nudge);
					continue;
				}
#endif
				return hits;
			}
		}
		start = ray.Range(min(s, last));
#if defined(SCREEN_ONLY)
		if (behind >= 0.0) {
			start = behind;
			return false;
		}
#endif
		return edge >= 1.0 && s >= last;
	}

#if defined(SCREEN_ONLY)
	// Falls from 1 to 0 towards the edges of the screen, where the reflection turns into that of the probes
	float ShareOnScreen(uint2 pixel)
	{
		static const float FADE = 0.1;  // Of the screen
		float2 inside = 1.0 - abs((float2(pixel) + 0.5) / float2(Dimensions) * 2.0 - 1.0);
		return smoothstep(0.0, 1.0, saturate(min(inside.x, inside.y) / FADE));
	}

	// Colour that the effects of the last frame added at a pixel. Mirrors ISReflectionsRayTracing.hlsl
	float3 LastEffects(uint2 pixel)
	{
		float4 position = float4(ScreenPosition(pixel, SceneDepthTexture[pixel]), 1.0);
		float2 before = (float2(pixel) + 0.5) / float2(Dimensions) + MotionBlur::GetSSMotionVector(position, position);
		if (FrameBuffer::IsOutsideFrame(before))
			return 0.0;
		return EffectsWeight * PreExposure::History(EffectsTexture.SampleLevel(LinearClampSampler, FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(before), 0).rgb);
	}
#endif

	void StoreSample(uint2 block, float4 light, float range)
	{
		SamplesRW[block] = float4(LimitLight(light.rgb), SampleAlpha(light.a, range));
#if defined(WATER)
		RangesRW[block] = range;
#endif
	}

	void TraceMirror(uint2 pixel)
	{
		static const uint SHADE_GROUP = 64;
		uint2 block = pixel / MIRROR_BLOCK;
		Mirror mirror;
		float3 origin, direction;
		if (!LoadMirror(pixel, mirror))
			return;
		MirrorReflection(pixel, mirror, origin, direction);
		float3 eye = FrameBuffer::CameraPosAdjust.xyz;
		uint seed = Hash(pixel.x + pixel.y * Dimensions.x + Hash(SharedData::FrameCount));
		uint2 seen;
		bool hits;
		float start;
		bool shown = FollowOnScreen(origin, direction, seen, hits, start);
#if defined(SCREEN_ONLY)
		float4 light = 0.0;
		[branch] if (shown && hits)
			light = float4(Fogged(ScreenLight(seen, LastEffects(seen)), origin + eye, direction, start), 1.0);
		else if (shown)
			light = BeyondMirror(mirror, direction);
		float share = shown ? (hits ? ShareOnScreen(seen) : 1.0) : 0.0;
		[branch] if (share < 1.0)
			light = lerp(BeyondReach(mirror, direction, hits ? 0.0 : start), light, share);
		StoreSample(block, light, shown && !hits ? RAY_LENGTH : max(start, 1.0));
#else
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
			StoreSample(block, light, hits ? start : RAY_LENGTH);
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
#endif
	}
}

[numthreads(32, 1, 1)] void main(uint index : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	uint2 pixel;
	if (RTGI::ListedRay(index, pixel))
		RTGI::TraceMirror(pixel);
}
