#include "RTGI/MirrorRays.hlsli"

// Adds the reflections to all pixels of water or smooth surfaces, from the blocks that had a ray in this frame. For water this
// is the last part of a deferred composite: Water.hlsl has drawn it without its reflection, into MainRW
Texture2D<float4> Samples : register(t14);
#if defined(WATER)
Texture2D<float4> WaveTexture : register(t11);   // The second output of Water.hlsl. z is 0 without water
Texture2D<float> Ranges : register(t38);         // Per block, the distance of what its ray hit
TextureCube<float4> CubeMapTex : register(t13);  // The game's sky and distant land
#else
Texture2D<float4> BlurredSamples : register(t11);  // Made by BlurMirrorsCS, one texel per area
#endif
RWTexture2D<float4> MainRW : register(u0);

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
#if defined(WATER)
		// All rays have the same place in their block, so a pixel is between four of them
		static const int BEFORE = 0;
		static const float WIDTH = 1.0;  // Blocks
		int2 center = int2((pixel + MIRROR_BLOCK - RayPixel(0)) / MIRROR_BLOCK) - 1;
#else
		static const int BEFORE = 1;
		static const float WIDTH = 1.5;
		int2 center = int2(pixel / MIRROR_BLOCK);
#endif
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01;  // Units, share of the distance
		static const float LEAST = 1e-6, NORMAL_POWER = 64.0, UNLIKE = 1e-3;
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(mirror.position);
		int2 blocks = int2((Dimensions + MIRROR_BLOCK - 1) / MIRROR_BLOCK);
		float weightSum = 0.0;
		light = 0.0;
		[loop] for (int y = -BEFORE; y <= 1; y++)
			[loop] for (int x = -BEFORE; x <= 1; x++)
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

#if defined(WATER)
	// What the rays show for a pixel of water. They treat it as flat, so this looks where flat water would show the place that
	// the wave reflects. Close to the shore that can be past the water, then waves move it less. False if no ray is near
	bool RayReflection(uint2 pixel, float3 position, float3 up, float3 direction, out float4 light)
	{
		// A mirror shows a place where it would be behind the surface
		float3 image = position + Ranges[pixel / MIRROR_BLOCK] * reflect(LeaveFace(direction, up), up);
		float4 clip = mul(FrameBuffer::CameraViewProj, float4(image, 1.0));
		float2 at = (clip.xy / max(clip.w, 1e-3) * float2(0.5, -0.5) + 0.5) * float2(Dimensions);
		float2 offset = clamp(at, 0.0, float2(Dimensions) - 1.0) - (float2(pixel) + 0.5);
		bool found = false;
		light = 0.0;
		[loop] for (uint i = 0; i < 3 && !found; i++)
		{
			uint2 from = uint2(max(float2(pixel) + 0.5 + offset * (1.0 - 0.5 * i), 0.0));
			Mirror mirror;
			[branch] if (all(from < Dimensions) && LoadMirror(from, mirror))
				found = Upscale(from, mirror, light);
		}
		return found;
	}

	void CompositeWater(uint2 pixel)
	{
		float4 waves = WaveTexture[pixel];
		if (waves.z <= 0.0)
			return;
		Mirror mirror;
		LoadMirror(pixel, mirror);
		float3 up = mirror.normal, view = normalize(mirror.position);
		mirror.normal = -GBuffer::DecodeNormal(waves.xy);
		up *= dot(up, mirror.normal) < 0.0 ? -1.0 : 1.0;
		float3 direction = reflect(view, lerp(up, mirror.normal, abs(waves.w) - 1.0));

		// The cube map is read for each pixel, unfiltered, so that the sky stays sharp. What is near covers it: as the rays show
		// it, or else as the probes do
		float3 farLight;
		[branch] if (waves.w > 0.0)
			farLight = ColorManagement::SceneToLinear(CubeMapTex.SampleLevel(LinearClampSampler, direction, 0.0).rgb);
		else farLight = HasSky() ? FilteredSky.SampleLevel(LinearClampSampler, direction, 0.0).rgb : FarAmbient(direction, true);
		float4 light;
		[branch] if (!RayReflection(pixel, mirror.position, up, direction, light))
			light = BeyondReach(mirror, direction, 0.0);
		float3 reflected = ColorManagement::LinearToScene(light.rgb + (1.0 - light.a) * farLight);
		float4 water = MainRW[pixel];
		MainRW[pixel] = float4(water.rgb + PreExposure::Encode(reflected) * waves.z, water.a);
	}
#endif
}

#if defined(WATER)
[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	if (all(pixel < RTGI::Dimensions))
		RTGI::CompositeWater(pixel);
}
#else
[numthreads(8, 8, 1)] void main(uint2 group : SV_GroupID, uint2 at : SV_GroupThreadID) {
	uint2 area;
	if (!RTGI::ListedArea(group.y * RTGI::AREA_GROUPS_X + group.x, area))
		return;
	uint2 pixel = area * RTGI::MIRROR_AREA + at;
	RTGI::Mirror mirror;
	if (any(pixel >= RTGI::Dimensions) || !RTGI::LoadMirror(pixel, mirror))
		return;
	// DeferredCompositeCS has left out the share of the rays
	float4 light = 0.0;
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
