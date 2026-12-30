#include "RTGI/MirrorRays.hlsli"

// Fills in all pixels of water or smooth surfaces from the blocks that had a ray in this frame
Texture2D<float4> Samples : register(t14);
#if defined(WATER)
RWTexture2D<float4> ReflectedRW : register(u0);  // Linear light multiplied by its share, and 1 + that share. 0 without water, -1 for water without rays
#else
Texture2D<float4> BlurredSamples : register(t11);  // Made by BlurMirrorsCS, one texel per area
RWTexture2D<float4> MainRW : register(u0);
#endif

namespace RTGI
{
#if !defined(WATER)
	// Mean of the blurred samples around a place on screen, in pixels. They stand for the middles of their areas. weightSum is
	// 0 without any that belongs to the plane of the mirror
	float3 SampleAreas(float2 at, Mirror mirror, float3 face, out float weightSum)
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01, LEAST = 1e-3;
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(mirror.position);
		float2 place = at / float(MIRROR_AREA) - 0.5, share = frac(place);
		int2 first = int2(floor(place)), last = int2((Dimensions + MIRROR_AREA - 1) / MIRROR_AREA) - 1;
		float3 light = 0.0;
		weightSum = 0.0;
		[unroll] for (uint i = 0; i < 4; i++)
		{
			int2 corner = int2(i & 1, i >> 1), area = clamp(first + corner, 0, last);
			float4 found = BlurredSamples[area];
			uint2 from = RayPixel(AreaBlock(area));
			if (found.a < 0.0 || abs(dot(ScreenPosition(from, SceneDepthTexture[from]) - mirror.position, face)) > tolerance)
				continue;
			float2 near = corner ? share : 1.0 - share;
			float weight = near.x * near.y + LEAST;
			light += weight * found.rgb;
			weightSum += weight;
		}
		return light / max(weightSum, LEAST);
	}

	// Light from the blurred samples, which show a flat mirror. The normal map turns the reflection of a pixel towards another
	// place, and that place is somewhere else in the image, or at its edge if it is off screen. False without any sample
	bool UpscaleAreas(uint2 pixel, Mirror mirror, out float3 light)
	{
		float2 middle = float2(pixel) + 0.5;
		float3 face = MirrorFace(pixel, mirror);
		float3 direction = LeaveFace(LobeDirection(mirror.normal, -normalize(mirror.position), mirror.roughness), face);
		float range = BlurredSamples[pixel / MIRROR_AREA].a, weightSum = 0.0;
		light = 0.0;
		[branch] if (range > 0.0)
		{
			// A mirror shows a place where it would be behind the surface
			float3 image = mirror.position + range * reflect(direction, face);
			float4 clip = mul(FrameBuffer::CameraViewProj, float4(image, 1.0));
			float2 at = (clip.xy / max(clip.w, 1e-3) * float2(0.5, -0.5) + 0.5) * float2(Dimensions);
			light = SampleAreas(clamp(at, 0.0, float2(Dimensions)), mirror, face, weightSum);
		}
		[branch] if (weightSum <= 0.0)
			light = SampleAreas(middle, mirror, face, weightSum);
		return weightSum > 0.0;
	}
#endif

	// Mean of the samples near a pixel. For water only those on the same plane count. On other surfaces, samples of a different
	// plane or normal hardly count, but are used where there are no better ones, such as on leaves. False without any sample
	bool Upscale(uint2 pixel, Mirror mirror, out float4 light)
	{
		static const int REACH = 1;
#if defined(WATER)
		static const float WIDTH = 1.0;  // Blocks. Between four rays
#else
		static const float WIDTH = 1.5;
#endif
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01;  // Units, share of the distance
		static const float LEAST = 1e-6, NORMAL_POWER = 64.0, UNLIKE = 1e-3;
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(mirror.position);
		int2 center = int2(pixel / MIRROR_BLOCK), blocks = int2((Dimensions + MIRROR_BLOCK - 1) / MIRROR_BLOCK);
		float weightSum = 0.0;
		light = 0.0;
		[loop] for (int y = -REACH; y <= REACH; y++)
			[loop] for (int x = -REACH; x <= REACH; x++)
		{
			int2 block = center + int2(x, y);
			if (any(block < 0) || any(block >= blocks) || !HasRay(block))
				continue;
			uint2 from = RayPixel(block);
			float2 away = max(1.0 - abs(float2(from) - float2(pixel)) / (WIDTH * float(MIRROR_BLOCK)), 0.0);
			float weight = away.x * away.y;
			float4 found = Samples[block];
			if (weight <= 0.0 || found.a < 0.0)
				continue;
#if defined(WATER)
			float3 position = ScreenPosition(from, SceneDepthTexture[from]);
			if (abs(dot(position - mirror.position, mirror.normal)) > tolerance)
				continue;
#else
			float3 position, normal;
			LoadSurface(from, position, normal);
			bool level = abs(dot(position - mirror.position, mirror.normal)) <= tolerance;
			weight *= max(level ? pow(saturate(dot(normal, mirror.normal)), NORMAL_POWER) : 0.0, UNLIKE);
#endif
			light += weight * found;
			weightSum += weight;
		}
		light /= max(weightSum, LEAST);
		return weightSum > LEAST;
	}
}

[numthreads(8, 8, 1)] void main(uint2 group : SV_GroupID, uint2 at : SV_GroupThreadID) {
	uint2 area;
	if (!RTGI::ListedArea(group.y * RTGI::AREA_GROUPS_X + group.x, area))
		return;
	uint2 pixel = area * RTGI::MIRROR_AREA + at;
	if (any(pixel >= RTGI::Dimensions))
		return;
	RTGI::Mirror mirror;
	bool reflects = RTGI::LoadMirror(pixel, mirror);
	float4 light = 0.0;
#if defined(WATER)
	// Narrow strips of water may have no ray nearby. Water.hlsl then uses the probes
	bool found = false;
	[branch] if (reflects)
		found = RTGI::Upscale(pixel, mirror, light);
	ReflectedRW[pixel] = found ? float4(light.rgb, 1.0 + light.a) : float4(0.0, 0.0, 0.0, reflects ? -1.0 : 0.0);
#else
	[branch] if (reflects)
	{
		// DeferredCompositeCS has left out the share of the rays
		bool found;
		[branch] if (RTGI::IsCoarse(mirror.roughness))
			found = RTGI::UpscaleAreas(pixel, mirror, light.rgb);
		else found = RTGI::Upscale(pixel, mirror, light);
		[branch] if (!found)
			light.rgb = RTGI::GatherReflection(mirror.position + FrameBuffer::CameraPosAdjust.xyz, mirror.normal, -normalize(mirror.position), mirror.roughness);
		float4 main = MainRW[pixel];
		float3 color = ColorManagement::SceneToLinear(PreExposure::Decode(main.rgb)) + RTGI::ReflectanceTexture[pixel] * mirror.share * light.rgb;
		MainRW[pixel] = float4(PreExposure::Encode(ColorManagement::LinearToScene(color)), main.a);
	}
#endif
}
