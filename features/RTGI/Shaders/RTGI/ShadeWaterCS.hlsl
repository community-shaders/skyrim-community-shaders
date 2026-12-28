#define PROBE_USE u1
#define PROBE_REQUESTS u2
#define PROBE_REQUEST_COUNT u3
#define PROBE_TABLE u4
#include "RTGI/Shading.hlsli"
#include "RTGI/WaterRays.hlsli"

// Second part of the rays of water: traces what TraceWaterCS listed against the scene of the probes and lights what they hit
Texture2D<float4> ColorTexture : register(t15);  // The scene without water
StructuredBuffer<RTGI::WaterRay> WaterRays : register(t11);
Buffer<uint> Arguments : register(t14);
RWTexture2D<float4> SamplesRW : register(u0);

namespace RTGI
{
	// Reads a position's light from the screen. False if it is not visible there
	bool OnScreen(float3 position, out float3 light)
	{
		static const float TOLERANCE = 4.0;  // Units, slightly more than the error of simplified meshes
		light = 0.0;
		float3 relative = position - FrameBuffer::CameraPosAdjust.xyz;
		float4 clip = mul(FrameBuffer::CameraViewProj, float4(relative, 1.0));
		if (clip.w <= 0.0 || any(abs(clip.xy) >= clip.w))
			return false;
		uint2 pixel = uint2((clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * float2(Dimensions));
		// At water the colour is that of the ground below
		if (IsWater(pixel) || distance(ScreenPosition(pixel, SceneDepthTexture[pixel]), relative) > TOLERANCE)
			return false;
		light = ColorManagement::SceneToLinear(PreExposure::Decode(ColorTexture[InputTexel(ColorTexture, pixel)].rgb));
		return true;
	}

	void ShadeWater(WaterRay ray)
	{
		uint2 pixel = uint2(ray.pixel & 0xFFFF, ray.pixel >> 16);
		float3 position, normal, origin, direction;
		LoadWater(pixel, position, normal);
		WaterReflection(position, normal, origin, direction);
		origin += FrameBuffer::CameraPosAdjust.xyz;
		uint seed = Hash(ray.pixel + Hash(SharedData::FrameCount));
		bool dynamic = ray.normal != NOTHING;
		float range = dynamic ? distance(ray.dynamicPosition, origin) : FAR;
		float3 light = 0.0;
		Hit hit;
		ShownDirectly = true;
		EmptyUntil = ray.start;
		bool still = Trace(origin, direction, range, false, seed, hit);
		EmptyUntil = 0.0;
		[branch] if (still)
		{
			range = hit.range;
			float3 place = origin + direction * range;
			[branch] if (!OnScreen(place, light))
			{
				float3 facing = HitNormal(hit), albedo = HitAlbedo(hit, facing);
				facing = hit.frontFace ? facing : -facing;
				if (MultiBounce)
					MarkProbes(place, facing, -direction, false);
				light = HitRadiance(hit, place, facing, albedo, HitGlow(hit, albedo), -direction, RoomOf(hit.instance), seed);
			}
		}
		else if (dynamic && !OnScreen(ray.dynamicPosition, light))
			light = ShadeHit(ray.dynamicPosition, UnpackDirection(ray.normal), UnpackColor(ray.albedo), f16tof32(uint3(ray.glow.x, ray.glow.x >> 16, ray.glow.y)), -direction, ray.glow.y >> 16, seed);
		// The screen's colour has no effects yet either
		light += EffectLight(hit);
		bool hits = still || dynamic;
		if (hits)
			light = Fogged(light, origin, direction, range);
		SamplesRW[pixel / WATER_BLOCK] = float4(min(light, MAX_WATER_LIGHT), hits ? 1.0 : 0.0);
	}
}

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	uint capacity, stride;
	WaterRays.GetDimensions(capacity, stride);
	if (index < min(Arguments[3], capacity))
		RTGI::ShadeWater(WaterRays[index]);
}
