#include "RTGI/MirrorRays.hlsli"

// Spreads the rays of rougher surfaces, one per area of 8x8 pixels, over the part of the screen that their lobe covers. Runs
// along the rows first, and with DOWN defined along the columns
Texture2D<float4> Samples : register(t14);     // Of the blocks, or with DOWN of the areas after the first run
RWTexture2D<float4> BlurredRW : register(u0);  // One texel per area: linear light, and the distance of what the ray hit

namespace RTGI
{
	bool LoadArea(int2 area, out uint2 pixel, out Mirror mirror, out float4 found)
	{
		uint2 block = AreaBlock(area);
		pixel = RayPixel(block);
#if defined(DOWN)
		found = Samples[area];
#else
		found = Samples[block];
#endif
		return LoadMirror(pixel, mirror) && IsCoarse(mirror.roughness) && found.a >= 0.0;
	}

	// Standard deviation of the lobe on screen along this run's axis, in areas. What is reflected appears behind the surface,
	// at the sum of both distances. Seen at an angle, a lobe is longer in the plane of the reflection than across it
	float Spread(Mirror mirror, float3 face, float range)
	{
		static const float SLOPES_TO_ANGLE = 1.41421356;  // Slopes deviate by roughness^2 / sqrt(2) per axis, and a mirror turns twice as far
		float reach = length(mirror.position), focal = 0.5 * float(Dimensions.y) * FrameBuffer::CameraProj[1][1];
		float along = SLOPES_TO_ANGLE * mirror.roughness * mirror.roughness * range / max(range + reach, 1e-3) * focal / float(MIRROR_AREA);
		float across = along * saturate(-dot(face, mirror.position) / max(reach, 1e-3));
		float2 plane = mul((float3x3)FrameBuffer::CameraView, face).xy;
#if defined(DOWN)
		float share = plane.y * plane.y / max(dot(plane, plane), 1e-6);
#else
		float share = plane.x * plane.x / max(dot(plane, plane), 1e-6);
#endif
		return sqrt(lerp(across * across, along * along, share));
	}

	float4 Blur(int2 area)
	{
		static const int EACH_SIDE = 6;  // Samples, at most
		static const float WIDEST = 12.0;
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01;
		static const float NARROWEST = 0.5;  // Hides the grid of the areas
#if defined(DOWN)
		static const int2 STEP = int2(0, 1);
#else
		static const int2 STEP = int2(1, 0);
#endif
		uint2 pixel;
		Mirror mirror;
		float4 center;
		if (!LoadArea(area, pixel, mirror, center))
			return float4(0.0, 0.0, 0.0, NO_MIRROR);
		float3 face = MirrorFace(pixel, mirror);
		float spread = clamp(Spread(mirror, face, center.a), NARROWEST, WIDEST), tolerance = TOLERANCE + TOLERANCE_SHARE * length(mirror.position), weightSum = 0.0;
		// Up to two deviations. A wide lobe skips areas, which the rows and columns around them make up for
		int stride = max(int(ceil(2.0 * spread / float(EACH_SIDE))), 1), reach = min(int(ceil(2.0 * spread / float(stride))), EACH_SIDE);
		int2 areas = int2((Dimensions + MIRROR_AREA - 1) / MIRROR_AREA);
		float4 sum = 0.0;
		[loop] for (int i = -reach; i <= reach; i++)
		{
			int2 at = area + i * stride * STEP;
			uint2 from;
			Mirror other;
			float4 found;
			if (any(at < 0) || any(at >= areas) || !LoadArea(at, from, other, found) || abs(dot(other.position - mirror.position, face)) > tolerance)
				continue;
			// From the middle of the area, wherever its ray is in this frame
			float away = dot(float2(from) + 0.5 - (float2(area) + 0.5) * float(MIRROR_AREA), float2(STEP)) / (spread * float(MIRROR_AREA));
			// Single bright rays would flicker, so they count less
			float weight = exp(-0.5 * away * away) / (1.0 + Color::RGBToLuminance(found.rgb));
			sum += weight * found;
			weightSum += weight;
		}
		return weightSum > 0.0 ? sum / weightSum : center;
	}
}

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	uint2 area;
	if (RTGI::ListedArea(index, area))
		BlurredRW[area] = RTGI::Blur(area);
}
