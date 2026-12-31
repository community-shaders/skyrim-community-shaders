#if defined(DOWN)
#	include "Common/MotionBlur.hlsli"
#endif
#include "RTGI/ReflectionRays.hlsli"

// Spreads the mirror image of the rays, one per area of 4x4 pixels, by the roughness of the surface. Runs along the rows first.
// The run along the columns, with DOWN defined, then blends the result with that of the last frames. A ray counts by how far the
// point that it hit is from the middle of the lobe, so that the reflection is sharp where something touches the surface
Texture2D<float4> Samples : register(t14);     // Of the rays, or with DOWN of the first run
RWTexture2D<float4> BlurredRW : register(u0);  // One texel per area and layer, for the middle of the area: linear light, and the distance of what the rays hit
#if defined(DOWN)
Texture2D<float4> LastBlurred : register(t38);  // The same of the last frame
Texture2D<float2> LastReach : register(t39);
Texture2D<float4> LastTrend : register(t40);
Texture2D<float2> Motion : register(t41);    // Of the pixels since the last frame, in shares of the screen
RWTexture2D<float2> ReachRW : register(u1);  // Distance of the surface from the camera, and the luminance of this frame alone
RWTexture2D<float4> TrendRW : register(u2);  // A short history of the light, and how much it changes per frame: the mean square of its share
#endif

namespace RTGI
{
	static const float UNKNOWN = 0.05;   // Usual change of the light where no history tells it, see TrendRW
	static const float NARROWEST = 0.9;  // Areas. Hides their grid, and that every ray is somewhere else in its area in each frame

	float Square(float x)
	{
		return x * x;
	}

	struct Tap
	{
		float3 surface;  // Relative to the camera
		float3 hit;      // What its ray hit
		float2 place;    // Pixels
		float4 light;
	};

	// The sample of an area that lies nearest to the plane of a reflector, whose face is that of the geometry, and faces about the same way as
	// its normal. False if all belong to something else
	bool LoadTap(int2 area, float3 on, float3 face, float3 normal, float tolerance, out Tap tap)
	{
		static const float LEAST_ALIKE = 0.9;  // Cosine. The floor beside a wall reflects something else than the wall
		tap = (Tap)0;
		if (any(area < 0) || any(area >= int2((Dimensions + REFLECTION_AREA - 1) / REFLECTION_AREA)))
			return false;
		bool found = false;
		float3 about = normal;
		[loop] for (uint layer = 0; layer < REFLECTION_LAYERS; layer++)
		{
			uint2 pixel;
			float3 facing;
			[branch] if (!UnpackPick(ReflectionPixels[LayerTexel(area, layer)], area, pixel, facing) || dot(facing, normal) < LEAST_ALIKE) continue;
			float3 surface = ScreenPosition(pixel, SceneDepthTexture[pixel]);
			float4 light = Samples[LayerTexel(area, layer)];
			float away = abs(dot(surface - on, face));
			[branch] if (light.a >= 0.0 && away <= tolerance)
			{
				found = true;
				tolerance = away;
				tap.light = light;
				tap.place = float2(pixel) + 0.5;
				tap.surface = surface;
				about = facing;
			}
		}
#if defined(DOWN)
		// The first run has moved the light to the middle of the area
		float3 toward = AreaDirection(area);
		tap.place = AreaMiddle(area);
		tap.surface = toward * PlaneDistance(toward, on, face);
#endif
		// What touches the surface has a distance of 0, and no direction
		tap.hit = tap.surface + max(tap.light.a, REFLECTION_RAY_START) * reflect(normalize(tap.surface), about);
		return found;
	}

	// Standard deviation of the lobe on screen along this run's axis, in areas and for a roughness of 1. That of others is this times
	// the square of their roughness. What is reflected appears behind the surface, at the sum of both distances. Seen at an angle, a
	// lobe is longer in the plane of the reflection than across it
	float WidestSpread(float3 surface, float3 normal, float range)
	{
		static const float SLOPES_TO_ANGLE = 1.41421356;  // Slopes deviate by roughness^2 / sqrt(2) per axis, and a mirror turns twice as far
		float reach = length(surface), focal = 0.5 * float(Dimensions.y) * FrameBuffer::CameraProj[1][1];
		float along = SLOPES_TO_ANGLE * range / max(range + reach, 1e-3) * focal / float(REFLECTION_AREA);
		float across = along * saturate(-dot(normal, surface) / max(reach, 1e-3));
		float2 plane = mul((float3x3)FrameBuffer::CameraView, normal).xy;
#if defined(DOWN)
		float share = plane.y * plane.y / max(dot(plane, plane), 1e-6);
#else
		float share = plane.x * plane.x / max(dot(plane, plane), 1e-6);
#endif
		return sqrt(lerp(across * across, along * along, share));
	}

#if defined(DOWN)
	// Weights of a Catmull-Rom spline for the four samples around a place between the second and third. The history is read anew in
	// every frame, and while the camera moves, linear weights would blur it a little more each time
	float4 SharpSpline(float x)
	{
		float x2 = x * x, x3 = x2 * x;
		return 0.5 * float4(2.0 * x2 - x - x3, 2.0 - 5.0 * x2 + 3.0 * x3, x + 4.0 * x2 - 3.0 * x3, x3 - x2);
	}

	struct Held
	{
		float4 light, trend;
		float luminance;
		float share;  // Of the place that was on the same plane
	};

	// What the last frame shows of a point behind the surface. at is its place on that frame, surface the distance of the point of the
	// plane that showed it, from the camera of that frame. slope: how much the distance changes per area
	Held LoadLast(float2 at, float surface, float slope)
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.03;
		static const uint NO_TEXEL = 0xFFFFFFFF;
		float2 place = PlaceInAreas(at * float2(Dimensions)), f = frac(place);
		int2 first = int2(floor(place)) - 1, areas = int2((Dimensions + REFLECTION_AREA - 1) / REFLECTION_AREA);
		float4 across = SharpSpline(f.x), down = SharpSpline(f.y), sharp = 0.0;
		uint known = 0;
		float4 around = 0.0;
		float aroundShare = 0.0;
		Held held = (Held)0;
		[loop] for (uint i = 0; i < 16; i++)
		{
			int2 corner = int2(i & 3, i >> 2), area = first + corner;
			if (any(area < 0) || any(area >= areas))
				continue;
			// The linear weights of the inner four, for where some of the others show something else. Where even these do, as on a surface
			// narrower than an area, all others count
			float2 away = float2(corner) - 1.0 - f, near = saturate(1.0 - abs(away));
			float weight = near.x * near.y, wide = exp(-dot(away, away));
			// The layer that is nearest to this distance
			float tolerance = TOLERANCE + TOLERANCE_SHARE * surface + (2.0 + float(any(near == 0.0))) * slope;
			uint2 texel = NO_TEXEL;
			[loop] for (uint layer = 0; layer < REFLECTION_LAYERS; layer++)
			{
				uint2 from = LayerTexel(area, layer);
				float off = abs(LastReach[from].x - surface);
				[branch] if (off <= tolerance && LastBlurred[from].a >= 0.0)
				{
					tolerance = off;
					texel = from;
				}
			}
			[branch] if (texel.x != NO_TEXEL)
			{
				float4 last = LastBlurred[texel];
				sharp += across[corner.x] * down[corner.y] * last;
				around += wide * last;
				aroundShare += wide;
				known++;
				[branch] if (weight > 0.0)
				{
					held.light += weight * last;
					held.trend += weight * LastTrend[texel];
					held.luminance += weight * LastReach[texel].y;
					held.share += weight;
				}
			}
		}
		// A lost history would show single rays, which flash
		static const float LEAST_SHARE = 0.25;
		if (held.share <= LEAST_SHARE && aroundShare > 0.0) {
			held.light = around;
			held.trend = float4(around.rgb, aroundShare * UNKNOWN);
			held.luminance = Color::RGBToLuminance(around.rgb);
			held.share = aroundShare;
		}
		float whole = max(held.share, 1e-4);
		held.light = known == 16 ? max(sharp, 0.0) : held.light / whole;
		held.trend /= whole;
		held.luminance /= whole;
		return held;
	}

	// Blends an area with its history. The rays turn from frame to frame only within their area, so this mostly removes the flicker of small
	// lights and of edges between the rays. A much shorter history limits it, so that it follows real changes. The limit is as wide as the
	// light usually changes from one frame to the next, or single rays would count as such. steady: the luminance without what only a single
	// row of rays has seen
	float4 Accumulate(int2 area, uint layer, uint2 pixel, float4 light, float steady, float3 toward, float reach, float3 on, float3 face)
	{
		static const float SECONDS = 0.8, SHORT = 0.1, SPREAD = 0.3;  // After which 37 % remain
		static const float WIDTH = 0.8, LEAST = 0.05;
		static const float MOST_RISE = 4.0, DARKEST = 5e-5;
		static const float MOVES = 0.5;  // Pixels
		float now = Color::RGBToLuminance(light.rgb);
		float3 moved = FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
		float slope = max(abs(PlaneDistance(AreaDirection(area + int2(0, 1)), on, face) - reach), abs(PlaneDistance(AreaDirection(area + int2(1, 0)), on, face) - reach));
		// What moves by itself, such as a character or the weapon in first person, takes its history along
		float3 there = ScreenPosition(pixel, SceneDepthTexture[pixel]);
		float2 motion = Motion[pixel];
		bool moves = any(abs(motion - MotionBlur::GetSSMotionVector(float4(there, 1.0), float4(there + moved, 1.0))) * float2(Dimensions) > MOVES);
		// First as the mirror image moves, and if that was not visible, or not on this plane, as the surface does
		[loop] for (uint i = moves ? 1 : 0; i < 2; i++)
		{
			float3 image = toward * (i ? reach : reach + light.a), before = image + moved;
			float2 at = AreaMiddle(area) / float2(Dimensions) + (moves ? motion : MotionBlur::GetSSMotionVector(float4(image, 1.0), float4(before, 1.0)));
			if (FrameBuffer::IsOutsideFrame(at))
				continue;
			float surface = moves ? reach : PlaneDistance(normalize(before), on + moved, face);
			Held held = LoadLast(at, surface, slope);
			[branch] if (held.share > 0.0)
			{
				// A single ray that hits something very bright counts little. If the next ones see it too, the limit rises to it within a few frames
				float most = MOST_RISE * max(max(Color::RGBToLuminance(held.trend.rgb), held.luminance), DARKEST);
				light.rgb *= min(1.0, most / max(now, 1e-6));
				now = min(now, most);
				ReachRW[LayerTexel(area, layer)] = float2(reach, now);
				float change = (now - held.luminance) / max(now + held.luminance, 1e-6);
				float4 trend = float4(lerp(light.rgb, held.trend.rgb, exp(-FrameTime / SHORT)), lerp(change * change, held.trend.a, exp(-FrameTime / SPREAD)));
				TrendRW[LayerTexel(area, layer)] = trend;
				float3 width = (WIDTH * sqrt(2.0 * trend.a) + LEAST) * trend.rgb;
				held.light.rgb = clamp(held.light.rgb, trend.rgb - width, trend.rgb + width);
				// The distance follows soon, as it decides where the normal map finds its light. Near things count more
				float range = 1.0 / lerp(1.0 / max(light.a, 1.0), 1.0 / max(held.light.a, 1.0), exp(-FrameTime / SHORT));
				return float4(lerp(light.rgb, held.light.rgb, exp(-FrameTime / SECONDS)), range);
			}
		}
		// Without a history nothing tells whether others have seen the light of a single ray, except for the rays beside it
		light.rgb *= min(1.0, max(steady, DARKEST) / max(now, 1e-6));
		ReachRW[LayerTexel(area, layer)] = float2(reach, min(now, max(steady, DARKEST)));
		TrendRW[LayerTexel(area, layer)] = float4(light.rgb, UNKNOWN);
		return light;
	}
#endif

	float4 Blur(int2 area, uint layer)
	{
		static const int EACH_SIDE = 12;  // Samples, at most
		// How far the samples reach, and the power of their weights, for the grid's own width and for that of the lobe. A GGX lobe in
		// slopes is 1 / (1 + slope^2)^2, and its integral over one of the two axes has the power 1.5
		static const float2 DEVIATIONS = float2(3.0, 6.0), POWERS = float2(2.0, 1.5);
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01;
#if defined(DOWN)
		static const int2 STEP = int2(0, 1);
		ReachRW[LayerTexel(area, layer)] = 0.0;
#else
		static const int2 STEP = int2(1, 0);
#endif
		uint2 pixel;
		Reflector reflector;
		float3 normal;
		// Without a sample there was no ray in this frame, and ReflectionPixels still has that of an earlier one
		[branch] if (Samples[LayerTexel(area, layer)].a < 0.0 || !UnpackPick(ReflectionPixels[LayerTexel(area, layer)], area, pixel, normal) || !LoadReflector(pixel, reflector)) return float4(0.0, 0.0, 0.0, NO_REFLECTION);
		float3 face = ReflectorFace(pixel, reflector, normal), toward = AreaDirection(area), on = reflector.position;
		float reach = PlaneDistance(toward, on, face), tolerance = TOLERANCE + TOLERANCE_SHARE * reach;
		float3 surface = toward * reach;

		// The rays around it tell how far away the reflected things are. Near ones count more, as their edges would else be blurred too much
		float near = 0.0, sum = 0.0;
		Tap tap;
		[loop] for (int j = 0; j < 9; j++)
		{
			int2 offset = int2(j % 3, j / 3) - 1;
			[branch] if (LoadTap(area + offset, on, face, normal, tolerance, tap))
			{
				float weight = all(offset == 0) ? 4.0 : 1.0;
				near += weight / max(tap.light.a, 1.0);
				sum += weight;
			}
		}
		if (sum <= 0.0)
			return float4(0.0, 0.0, 0.0, NO_REFLECTION);
		// A lobe narrower than the grid of the areas is widened to it
		float widest = max(WidestSpread(surface, normal, sum / near), 1e-3), raw = reflector.roughness * reflector.roughness * widest;
		float spread = sqrt(raw * raw + NARROWEST * NARROWEST), slopes = max(Square(spread / widest), 1e-8), rough = Square(raw / spread);
		float power = lerp(POWERS.x, POWERS.y, rough), wide = lerp(DEVIATIONS.x, DEVIATIONS.y, rough) * spread;

		// A wide blur leaves areas out, the more the further away, and others in each frame of temporal anti-aliasing. Every sample counts for the areas that it stands
		// for. If that of the area itself counted for more, an image that is only blurred along one axis would remain, which shows as lines.
		// It is always there, as on something narrow all others can belong to other surfaces
		int most = min(int(ceil(wide)), EACH_SIDE);
		// The two runs turn differently, or diagonal lines would remain. Shares of 2^32: the golden ratio, and the inverse of the plastic ratio
#if defined(DOWN)
		static const uint TURN = 3242174889u;
#else
		static const uint TURN = 2654435769u;
#endif
		// 0 without temporal anti-aliasing, whose FrameCount is 0
		float widen = max(wide / float(EACH_SIDE) - 1.0, 0.0), shift = float(SharedData::FrameCount * TURN + 0x80000000u) / 4294967296.0 - 0.5;
		float4 light = 0.0;
		float weightSum = 0.0;
		float2 brightest = 0.0;  // Luminance with its weight, and the weight
		[loop] for (int i = -most; i <= most; i++)
		{
			float turn = float(i) + shift, outward = Square(turn / float(EACH_SIDE));
			int offset = i ? int(round(turn * (1.0 + widen * outward))) : 0;
			[branch] if (LoadTap(area + offset * STEP, on, face, normal, tolerance, tap))
			{
				// The slope that the surface would need to reflect that point to the camera
				float3 middle = normalize(normalize(tap.hit - surface) - toward);
				float cosine = saturate(dot(middle, normal)), tangent = (1.0 - cosine * cosine) / max(cosine * cosine, 1e-4);
				float lobe = pow(1.0 + tangent / slopes, -power);
				float away = dot(tap.place - AreaMiddle(area), float2(STEP)) / (wide * float(REFLECTION_AREA));
				float window = Square(saturate(1.0 - away * away));
				float weight = window * lobe * (1.0 + 3.0 * widen * outward);
				light += weight * tap.light;
				weightSum += weight;
				float bright = weight * Color::RGBToLuminance(tap.light.rgb);
				brightest = bright > brightest.x ? float2(bright, weight) : brightest;
			}
		}
		if (weightSum <= 0.0)
			return float4(0.0, 0.0, 0.0, NO_REFLECTION);
#if defined(DOWN)
		float others = weightSum - brightest.y, steady = others > 1e-3 * weightSum ? 1.5 * max(Color::RGBToLuminance(light.rgb) - brightest.x, 0.0) / others : 1e9;
		light /= weightSum;
		light = Accumulate(area, layer, pixel, light, steady, toward, reach, on, face);
#else
		light /= weightSum;
#endif
		return float4(LimitLight(light.rgb), light.a);
	}
}

// A thread per layer, as few areas have a second one, which the others in its group would else wait for
[numthreads(64, RTGI::REFLECTION_LAYERS, 1)] void main(uint2 index : SV_DispatchThreadID) {
	uint2 area;
	if (RTGI::ListedArea(index.x, area))
		BlurredRW[RTGI::LayerTexel(area, index.y)] = RTGI::Blur(area, index.y);
}
