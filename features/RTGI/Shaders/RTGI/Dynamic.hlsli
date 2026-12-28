#ifndef __RTGI_DYNAMIC_HLSLI__
#define __RTGI_DYNAMIC_HLSLI__

#include "Common/Random.hlsli"
#include "RTGI/Screen.hlsli"

// Characters and loose objects in reflections. The probes do not contain them, so each reflective pixel traces one ray
// against a BVH of only these objects. Hits are shaded like probe hits and replace the probes' light. Water has rays of its
// own, see WaterRays.hlsli
namespace RTGI
{
	static const float RAY_ALPHA = 0.04;      // Rays follow the lobe up to this roughness squared
	static const float PROBE_ALPHA = 0.1024;  // The rays' share reaches 0 here, and the probes give the whole reflection
	static const float MIRROR_ALPHA = 1e-4;   // Treated as a perfect mirror below this
	static const float MAX_LIGHT = 60000.0;   // Keeps the light within half floats

	// Distance of the rays' origin from the surface, in units. Objects are drawn in full detail but traced as simplified
	// meshes, which may lie this far outside
	static const float RAY_START = 3.0;

	Texture2D<float3> ReflectanceTexture : register(t16);

	struct DynamicHit
	{
		float3 position;
		uint pixel;
		uint normal;  // Octahedral, facing the ray's origin
		uint albedo;  // Encoded like the samples' colours
		uint2 glow;   // Three half floats, then the room
	};

	// Share of the reflection that the rays provide for a lobe of this width, and the width they use. The probes provide the
	// rest
	float RayShare(float alpha, out float spread)
	{
		spread = min(alpha, RAY_ALPHA);
		return saturate(1.0 - (alpha * alpha - spread * spread) / (PROBE_ALPHA * PROBE_ALPHA - spread * spread));
	}

	// Reflects about a normal sampled from the lobe. Uses Gaussian slopes, as GGX's long tail would only add noise. Without
	// temporal antialiasing the noise would stay, so the reflection is then a sharp one
	float3 PickReflection(uint2 pixel, float3 normal, float3 view, float spread)
	{
		float3 around = normal;
		if (spread > MIRROR_ALPHA && SharedData::FrameCount) {
			float2 seed = float2(Random::InterleavedGradientNoise(float2(pixel)), HashFloat(pixel.x + pixel.y * Dimensions.x));
			float2 random = Random::R2Sequence(SharedData::FrameCount % 64, seed);
			float slope = spread * sqrt(-log(1.0 - 0.98 * random.x)), sine, cosine;
			sincos(Math::TAU * random.y, sine, cosine);
			float3 across, along;
			Basis(normal, across, along);
			around = normalize(normal + slope * (cosine * across + sine * along));
		}
		return reflect(-view, around);
	}

	// Position relative to the camera, normal, lobe width and share of a reflective pixel. False if it needs no ray
	bool LoadReflector(uint2 pixel, out float3 relative, out float3 normal, out float spread, out float share)
	{
		float roughness = 1.0 - NormalRoughnessTexture[pixel].z;
		share = RayShare(roughness * roughness, spread);
		return LoadSurface(pixel, relative, normal) && share > 0.0 && any(ReflectanceTexture[pixel] > 0.0);
	}
}

#endif  // __RTGI_DYNAMIC_HLSLI__
