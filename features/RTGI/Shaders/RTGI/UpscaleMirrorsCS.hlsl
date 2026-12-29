#include "RTGI/MirrorRays.hlsli"

// Fills in all pixels of water or smooth surfaces from the blocks that had a ray in this frame
Texture2D<float4> Samples : register(t14);
#if defined(WATER)
RWTexture2D<float4> ReflectedRW : register(u0);  // Linear light multiplied by its share, and 1 + that share. 0 without water
#else
RWTexture2D<float4> MainRW : register(u0);
#endif

namespace RTGI
{
	// Mean of the samples near a pixel. For water only those on the same plane count. On other surfaces, samples of a different
	// plane or normal hardly count, but are used where there are no better ones, such as on leaves. False without any sample
	bool Upscale(uint2 pixel, Mirror mirror, out float4 light)
	{
		static const int REACH = 1;
		static const float WIDTH = 1.5, TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01;  // Blocks, units, share of the distance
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

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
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
	ReflectedRW[pixel] = found ? float4(light.rgb, 1.0 + light.a) : 0.0;
#else
	[branch] if (reflects)
	{
		// DeferredCompositeCS has left out the share of the rays
		[branch] if (!RTGI::Upscale(pixel, mirror, light))
			light.rgb = RTGI::GatherReflection(mirror.position + FrameBuffer::CameraPosAdjust.xyz, mirror.normal, -normalize(mirror.position), mirror.roughness);
		float4 main = MainRW[pixel];
		float3 color = ColorManagement::SceneToLinear(PreExposure::Decode(main.rgb)) + RTGI::ReflectanceTexture[pixel] * mirror.share * light.rgb;
		MainRW[pixel] = float4(PreExposure::Encode(ColorManagement::LinearToScene(color)), main.a);
	}
#endif
}
