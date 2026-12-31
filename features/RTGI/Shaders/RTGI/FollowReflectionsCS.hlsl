#include "Common/MotionBlur.hlsli"
#include "RTGI/ReflectionRays.hlsli"
#include "RTGI/Shading.hlsli"

// Follows the reflections of water and smooth surfaces over the screen. What they meet there has its light on screen, with the
// effects of the last frame. As far as the screen does not show it, TraceReflectionsCS follows them into the scene
Texture2D<float> NearestDepth : register(t14);     // Made by ReflectionDepthCS
Texture2D<float4> EffectsTexture : register(t11);  // The last frame's effects alone, encoded like the scene
RWTexture2D<float4> SamplesRW : register(u0);      // One texel per ray, see SampleTexel(): linear light multiplied by its share, and SampleAlpha()
RWTexture2D<uint2> RestRW : register(u1);          // For the same texels, see PackRest
RWTexture2D<uint> TracedRW : register(u2);         // Per tile and layer, one bit for each area that the screen leaves something open for
RWStructuredBuffer<uint> TilesRW : register(u3);   // Those with any bit, see PackRay
RWBuffer<uint> ArgumentsRW : register(u4);         // Groups for TraceReflectionsCS, and in the last value the number of tiles
#if defined(WATER)
RWTexture2D<float> RangesRW : register(u5);  // Per ray the distance of what it hit, in units
#else
Texture2D<float4> LastBlurred : register(t38);  // Of the last frame, made by BlurReflectionsCS
Texture2D<float2> LastReach : register(t39);
RWTexture2D<uint> SmoothPixelsRW : register(u5);  // ReflectionPixels with smooth normals, for all passes after this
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

	// Follows a ray over the screen, through squares of pixels in which it stays in front of everything. Returns how surely the
	// screen shows what it hits, or that it hits nothing. start is the distance up to which it meets nothing on screen, and clear that up
	// to which nothing can be in its way: past that it may be behind something. Water does not count as shown, as the colour is that of
	// the ground below
	float FollowOnScreen(float3 origin, float3 direction, out uint2 seen, out bool hits, out float start, out float clear)
	{
		static const uint MOST_STEPS = 48;
		static const float NEAR = 16.0, THICKNESS = 4.0, THICKNESS_SHARE = 0.01;
		seen = 0;
		hits = false;
		start = clear = 0.0;
		float4 a = mul(FrameBuffer::CameraViewProj, float4(origin, 1.0)), slope = mul(FrameBuffer::CameraViewProj, float4(direction, 0.0));
		// Rays towards the camera soon leave the screen
		if (a.w < NEAR || slope.w <= 0.0)
			return 0.0;
		// All limits are soft, as nothing else gives the same light on their other side
		static const float TURNED = 0.2, GUESS = 105.0, LATE = 0.7;  // GUESS: units behind something, after which a hit is no longer likely
		static const float2 ALONG = float2(1.0, 4.0);                // Pixels
		float behind = -1.0;                                         // Where the ray has first passed behind something
		float sure = smoothstep(0.0, TURNED, slope.w);
		float4 b = a + slope * FARTHEST;
		float3 from = a.xyz / a.w, to = b.xyz / b.w;
		ScreenRay ray;
		float2 size = float2(Dimensions);
		ray.from = float3((from.xy * float2(0.5, -0.5) + 0.5) * size, from.z);
		ray.way = float3((to.xy * float2(0.5, -0.5) + 0.5) * size, to.z) - ray.from;
		// A ray along the view stays in the pixel it starts from. That is skipped below, so nothing tells whether the ray is behind it
		float pixels = length(ray.way.xy);
		sure *= smoothstep(ALONG.x, ALONG.y, pixels);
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
			float nearest;
			[branch] if (level > 0)
				nearest = NearestDepth.mips[level - 1][uint2(cell)];
			else nearest = SceneDepthTexture[uint2(cell)];
			if (ray.from.z + ray.way.z * exit < nearest) {
				s = max(exit, s + nudge);
				level = min(level + 1, REFLECTION_DEPTH_MIPS);
			} else if (level > 0)
				level--;
			else {
				// Meets the surface in this pixel, unless it is already well behind it
				float before = SharedData::GetScreenDepth(ray.from.z + ray.way.z * s), surface = SharedData::GetScreenDepth(nearest);
				float thickness = THICKNESS + THICKNESS_SHARE * surface;
				start = max(ray.Range(s) - THICKNESS, 0.0);
				seen = uint2(cell);
				float here = IsWater(seen) ? 0.0 : (1.0 - smoothstep(0.5 * thickness, 3.0 * thickness, before - surface)) * ShownSide(seen, direction);
				// Nothing else knows what is there, so what the ray meets further on is the best guess
				if (here <= 0.0) {
					if (behind < 0.0)
						behind = start;
					s = max(exit, s + nudge);
					continue;
				}
				hits = true;
				clear = start;
				if (behind >= 0.0) {
					here *= exp((behind - start) / GUESS);
					clear = behind;
				}
				return sure * here * ShareOnScreen(seen) * (1.0 - smoothstep(LATE, 1.0, float(i) / float(MOST_STEPS)));
			}
		}
		start = behind >= 0.0 ? behind : (pixels < ALONG.y ? 0.0 : ray.Range(min(s, last)));
		clear = start;
		if (behind >= 0.0)
			return 0.0;
		sure *= ShareOnScreen(uint2(clamp(ray.from.xy + way * last, 0.0, size - 1.0)));
		return edge >= 1.0 && s >= last ? sure : 0.0;
	}

#if !defined(WATER)
	// The normal of an area, blended with those of the areas around it that are nearly alike. The rays beside each other then turn smoothly, on
	// round things and where a normal map is coarse. What is finer, UpscaleReflectionsCS adds to each pixel
	float3 SmoothNormal(int2 area, uint layer)
	{
		static const float2 ALIKE = float2(0.8, 0.95);  // Cosines
		static const int STEP = 2;
		static const float FALLOFF = 0.5;
		int2 areas = int2((Dimensions + REFLECTION_AREA - 1) / REFLECTION_AREA);
		float3 own = PickNormal(ReflectionPixels[LayerTexel(area, layer)]), sum = own;
		[loop] for (uint i = 0; i < 9 * REFLECTION_LAYERS; i++)
		{
			int2 offset = int2(i % 3, i / 3 % 3) - 1, from = area + offset * STEP;
			[branch] if (any(offset != 0) && all(from >= 0) && all(from < areas))
			{
				uint packed = ReflectionPixels[LayerTexel(from, i / 9)];
				float3 other = PickNormal(packed);
				sum += packed != 0 ? exp(-FALLOFF * float(dot(offset, offset))) * smoothstep(ALIKE.x, ALIKE.y, dot(own, other)) * other : 0.0;
			}
		}
		return normalize(sum);
	}

	// What a reflector showed in the last frame, where before is its place on that frame. It is not on screen yet while its own rays are
	// followed. The probes stand in for it if it was not visible
	float3 LastReflection(Reflector reflector, float2 before)
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.03;
		float reach = length(reflector.position), tolerance = TOLERANCE + TOLERANCE_SHARE * reach;
		float4 found = NO_REFLECTION;
		[loop] for (uint layer = 0; layer < REFLECTION_LAYERS && !FrameBuffer::IsOutsideFrame(before); layer++)
		{
			uint2 from = LayerTexel(uint2(before * float2(Dimensions)) / REFLECTION_AREA, layer);
			float4 last = LastBlurred[from];
			float away = abs(LastReach[from].x - reach);
			if (last.a >= 0.0 && away <= tolerance) {
				tolerance = away;
				found = last;
			}
		}
		[branch] if (found.a < 0.0)
			found.rgb = GatherReflection(reflector.position + FrameBuffer::CameraPosAdjust.xyz, reflector.normal, -normalize(reflector.position), reflector.roughness);
		return found.rgb;
	}
#endif

	float3 SceneLight(uint2 pixel, float3 effects)
	{
		return ColorManagement::SceneToLinear(PreExposure::Decode(ColorTexture[InputTexel(ColorTexture, pixel)].rgb + effects));
	}

	// Linear light that a pixel shows, with the colour that the effects of the last frame added there. Mirrors ISReflectionsRayTracing.hlsl
	float3 ScreenLight(uint2 pixel)
	{
		float4 position = float4(ScreenPosition(pixel, SceneDepthTexture[pixel]), 1.0);
		// Relative to the camera of that frame
		float4 last = position + float4(FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz, 0.0);
		float2 before = (float2(pixel) + 0.5) / float2(Dimensions) + MotionBlur::GetSSMotionVector(position, last);
		float3 effects = 0.0;
		if (!FrameBuffer::IsOutsideFrame(before))
			effects = EffectsWeight * PreExposure::History(EffectsTexture.SampleLevel(LinearClampSampler, FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(before), 0).rgb);
		float3 light = SceneLight(pixel, effects);
#if !defined(WATER)
		Reflector reflector;
		[branch] if (LoadReflector(pixel, reflector))
			light += ReflectanceTexture[pixel] * reflector.share * LastReflection(reflector, before);
#endif
		return light;
	}

	void StoreSample(uint2 texel, float4 light, float range)
	{
		SamplesRW[texel] = float4(LimitLight(light.rgb), SampleAlpha(light.a, range));
#if defined(WATER)
		RangesRW[texel] = range;
#endif
	}

	void FollowReflection(uint2 pixel, uint layer)
	{
		static const uint TRACE_GROUP = 64;  // Threads. Mirrors TraceReflectionsCS.hlsl
		uint2 texel = SampleTexel(pixel, layer);
		Reflector reflector;
		float3 origin, direction;
		if (!LoadReflector(pixel, reflector))
			return;
		float3 normal = reflector.normal;
#if !defined(WATER)
		uint2 inside = pixel % REFLECTION_AREA;
		normal = SmoothNormal(pixel / REFLECTION_AREA, layer);
		SmoothPixelsRW[texel] = PackPick(inside.y * REFLECTION_AREA + inside.x, normal);
#endif
		float3 face = ReflectorFace(pixel, reflector, normal);
		ReflectionRay(reflector, normal, face, origin, direction);
		uint2 seen;
		bool hits;
		float start, clear;
		float share = FollowOnScreen(origin, direction, seen, hits, start, clear);
		float4 light = 0.0;
		[branch] if (share > 0.0 && hits)
			light = float4(Fogged(ScreenLight(seen), origin + FrameBuffer::CameraPosAdjust.xyz, direction, start), 1.0);
		else if (share > 0.0)
			light = MissedReflection(direction);
		float range = hits ? start : RAY_LENGTH;
#if !defined(WATER)
		float itself = ShowsItself(reflector, normal, face, 0.1, 0.3), known = lerp(share, 1.0, itself);
		[branch] if (itself > 0.0)
		{
			light = float4(lerp(light.rgb, SceneLight(pixel, 0.0), itself / known), 1.0);
			range = lerp(range, 0.0, itself / known);
			share = known;
		}
#endif
		StoreSample(texel, light, range);
		RestRW[texel] = PackRest(pixel, share, clear);
		[branch] if (share < 1.0)
		{
			uint2 area = pixel / REFLECTION_AREA;
			uint before, place, ignored;
			InterlockedOr(TracedRW[TracedTexel(area / 2, layer)], 1u << ((area.y & 1) * 2 + (area.x & 1)), before);
			[branch] if (before == 0)
			{
				InterlockedAdd(ArgumentsRW[3], 1, place);
				InterlockedMax(ArgumentsRW[0], place / TRACE_GROUP + 1, ignored);
				TilesRW[place] = PackRay(area / 2, layer);
			}
		}
	}
}

[numthreads(32, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	uint2 pixel;
	uint layer;
	if (RTGI::ListedRay(index, pixel, layer))
		RTGI::FollowReflection(pixel, layer);
}
