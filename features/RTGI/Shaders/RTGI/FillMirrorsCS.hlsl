#include "RTGI/MirrorRays.hlsli"

// Completes the samples of the areas by what TraceMirrorsCS has found for their tile and those around it
Texture2D<float4> Traced : register(t11);      // Alpha is below 0 without a ray
Texture2D<uint> TracedPixels : register(t14);  // Which pixel of the tile the ray is from
Texture2D<uint2> Rest : register(t15);
RWTexture2D<float4> SamplesRW : register(u0);
#if defined(WATER)
RWTexture2D<float> RangesRW : register(u1);
#endif

namespace RTGI
{
	void FillMirror(uint2 pixel, uint layer)
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01, LEAST = 0.02;
		uint2 texel = SampleTexel(pixel, layer);
		Mirror mirror;
		// Water seen from below has no mirror. FollowMirrorsCS has not written its texel then
		if (!LoadMirror(pixel, mirror))
			return;
		float share = RestShare(Rest[texel]);
		if (share >= 1.0)
			return;
		float3 face = MirrorFace(pixel, mirror, MirrorNormal(pixel, layer, mirror));
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(mirror.position), weightSum = 0.0;
		float4 light = 0.0;
		int2 first = (int2(pixel) + MIRROR_TILE / 2) / MIRROR_TILE - 1, tiles = int2((Dimensions + MIRROR_TILE - 1) / MIRROR_TILE);
#if defined(WATER)
		static const uint LAYERS = 1;
		float hits = 0.0;  // Share of the rays that hit anything
#else
		static const uint LAYERS = MIRROR_LAYERS;
#endif
		[loop] for (uint i = 0; i < 4 * LAYERS; i++)
		{
			int2 tile = first + int2(i & 1, i >> 1 & 1);
			if (any(tile < 0) || any(tile >= tiles))
				continue;
			uint2 from = TracedTexel(tile, i >> 2);
			float4 found = Traced[from];
			if (found.a < 0.0)
				continue;
			uint inside = TracedPixels[from];
			uint2 at = tile * MIRROR_TILE + uint2(inside % MIRROR_TILE, inside / MIRROR_TILE);
			if (abs(dot(ScreenPosition(at, SceneDepthTexture[at]) - mirror.position, face)) > tolerance)
				continue;
			float2 near = max(1.0 - abs(float2(at) - float2(pixel)) / float(MIRROR_TILE), 0.0);
			float weight = near.x * near.y + LEAST;
			light += weight * found;
			weightSum += weight;
#if defined(WATER)
			hits += found.a < RAY_LENGTH ? weight : 0.0;
#endif
		}
		// The ray of the own tile is there, if from another surface
		float4 own = Traced[TracedTexel(pixel / MIRROR_TILE, layer)];
		light = weightSum > 0.0 ? light / max(weightSum, 1e-6) : own;
#if defined(WATER)
		// Alpha is the share of light, see SampleAlpha
		RangesRW[texel] = lerp(light.a, RangesRW[texel], share);
		light.a = weightSum > 0.0 ? hits / max(weightSum, 1e-6) : float(own.a < RAY_LENGTH);
#endif
		SamplesRW[texel] = lerp(light, SamplesRW[texel], share);
	}
}

[numthreads(32, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	uint2 pixel;
	uint layer;
	[branch] if (RTGI::ListedRay(index, pixel, layer))
		RTGI::FillMirror(pixel, layer);
}
