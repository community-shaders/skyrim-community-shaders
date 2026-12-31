#define FINE_MAPS
#define FINE_USE u0
#include "Common/MotionBlur.hlsli"
#include "RTGI/MirrorRays.hlsli"
#include "RTGI/Shading.hlsli"

// Follows the reflections of water and smooth surfaces over the screen. What they meet there has its light on screen, with the
// effects of the last frame. As far as the screen does not show it, the probes give the light, from their sharp maps
Texture2D<float> NearestDepth : register(t14);     // Made by MirrorDepthCS
Texture2D<float4> EffectsTexture : register(t11);  // The last frame's effects alone, encoded like the scene
RWTexture2D<float4> SamplesRW : register(u1);      // One texel per ray, see SampleTexel(): linear light multiplied by its share, and SampleAlpha()
#if defined(WATER)
RWTexture2D<float> RangesRW : register(u2);  // For the same texels the distance of what the ray hit, in units
#else
Texture2D<float4> LastBlurred : register(t38);  // Of the last frame, made by BlurMirrorsCS
Texture2D<float2> LastReach : register(t39);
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
	// screen shows what it hits, or that it hits nothing. start is the distance up to which it hits nothing. Water does not
	// count as shown, as the colour is that of the ground below
	float FollowOnScreen(float3 origin, float3 direction, out uint2 seen, out bool hits, out float start)
	{
		static const uint MOST_STEPS = 48;
		static const float NEAR = 16.0, THICKNESS = 4.0, THICKNESS_SHARE = 0.01;
		seen = 0;
		hits = false;
		start = 0.0;
		float4 a = mul(FrameBuffer::CameraViewProj, float4(origin, 1.0)), slope = mul(FrameBuffer::CameraViewProj, float4(direction, 0.0));
		// Rays towards the camera soon leave the screen
		if (a.w < NEAR || slope.w <= 0.0)
			return 0.0;
		// All limits are soft, as nothing else gives the same light on their other side
		static const float TURNED = 0.2, GUESS = 105.0, LATE = 0.7;  // GUESS: units behind something, after which a hit is no longer likely
		float behind = -1.0;                                         // Where the ray has first passed behind something
		float sure = smoothstep(0.0, TURNED, slope.w);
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
				if (behind >= 0.0)
					here *= exp((behind - start) / GUESS);
				return sure * here * ShareOnScreen(seen) * (1.0 - smoothstep(LATE, 1.0, float(i) / float(MOST_STEPS)));
			}
		}
		start = ray.Range(min(s, last));
		if (behind >= 0.0) {
			start = behind;
			return 0.0;
		}
		sure *= ShareOnScreen(uint2(clamp(ray.from.xy + way * last, 0.0, size - 1.0)));
		return edge >= 1.0 && s >= last ? sure : 0.0;
	}

#if !defined(WATER)
	// What a mirror reflected in the last frame, where before is its place on that frame. It is not on screen yet while its own rays are
	// followed. The probes stand in for it if it was not visible
	float3 LastReflection(Mirror mirror, float2 before)
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.03;
		float reach = length(mirror.position), tolerance = TOLERANCE + TOLERANCE_SHARE * reach;
		float4 found = NO_MIRROR;
		[loop] for (uint layer = 0; layer < MIRROR_LAYERS && !FrameBuffer::IsOutsideFrame(before); layer++)
		{
			uint2 from = LayerTexel(uint2(before * float2(Dimensions)) / MIRROR_AREA, layer);
			float4 last = LastBlurred[from];
			float away = abs(LastReach[from].x - reach);
			if (last.a >= 0.0 && away <= tolerance) {
				tolerance = away;
				found = last;
			}
		}
		[branch] if (found.a < 0.0)
			found.rgb = GatherReflection(mirror.position + FrameBuffer::CameraPosAdjust.xyz, mirror.normal, -normalize(mirror.position), mirror.roughness);
		return found.rgb;
	}
#endif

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
		float3 light = ColorManagement::SceneToLinear(PreExposure::Decode(ColorTexture[InputTexel(ColorTexture, pixel)].rgb + effects));
#if !defined(WATER)
		Mirror mirror;
		[branch] if (LoadMirror(pixel, mirror))
			light += ReflectanceTexture[pixel] * mirror.share * LastReflection(mirror, before);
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

	void FollowMirror(uint2 pixel, uint layer)
	{
		uint2 texel = SampleTexel(pixel, layer);
		Mirror mirror;
		float3 origin, direction;
		if (!LoadMirror(pixel, mirror))
			return;
		MirrorReflection(pixel, mirror, origin, direction);
		float3 eye = FrameBuffer::CameraPosAdjust.xyz;
		uint2 seen;
		bool hits;
		float start;
		float share = FollowOnScreen(origin, direction, seen, hits, start);
		float4 light = 0.0;
		[branch] if (share > 0.0 && hits)
			light = float4(Fogged(ScreenLight(seen), origin + eye, direction, start), 1.0);
		else if (share > 0.0)
			light = BeyondMirror(direction, 0.0);
		// The light of the probes is blurred already. It still has a distance, so that the blur softens its border
		static const float LEAST_RANGE = 350.0;
		float range = hits ? start : RAY_LENGTH;
		[branch] if (share < 1.0)
		{
			float4 around = BeyondReach(mirror, direction);
#if !defined(WATER)
			around.rgb *= OpenShare(pixel, mirror, normalize(direction - normalize(mirror.position)));
#endif
			light = lerp(around, light, share);
			float beyond = max(start, LEAST_RANGE);
			// The sharp maps know the distance
			if (FineRanged > 0.0)
				beyond = lerp(beyond, exp2(FineRange / FineRanged), min(FineRanged, 1.0));
			range = lerp(beyond, range, share);
		}
		StoreSample(texel, light, range);
	}
}

[numthreads(32, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	uint2 pixel;
	uint layer;
	if (RTGI::ListedRay(index, pixel, layer))
		RTGI::FollowMirror(pixel, layer);
}
