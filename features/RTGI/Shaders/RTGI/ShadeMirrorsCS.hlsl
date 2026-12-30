#define CACHE_SLOTS_READ t38
#define CACHE_DIRECT t39
#define CACHE_INDIRECT t40
#define CACHE_STATE t41
#include "RTGI/MirrorRays.hlsli"
#include "RTGI/RadianceCache.hlsli"
#include "RTGI/Shading.hlsli"

// Second part of the rays of water and smooth surfaces: traces what TraceMirrorsCS listed against the scene of the probes and
// lights what they hit
StructuredBuffer<RTGI::MirrorRay> MirrorRays : register(t11);
Buffer<uint> Arguments : register(t14);
RWTexture2D<float4> SamplesRW : register(u0);
#if defined(WATER)
RWTexture2D<float> RangesRW : register(u1);
#endif

namespace RTGI
{
	// Reads a position's light from the screen. False if it is not visible there
	bool OnScreen(float3 position, float3 direction, out float3 light)
	{
		static const float TOLERANCE = 4.0;  // Units, slightly more than the error of simplified meshes
		light = 0.0;
		float3 relative = position - FrameBuffer::CameraPosAdjust.xyz;
		float4 clip = mul(FrameBuffer::CameraViewProj, float4(relative, 1.0));
		if (clip.w <= 0.0 || any(abs(clip.xy) >= clip.w))
			return false;
		uint2 pixel = uint2((clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * float2(Dimensions));
		// At water the colour is that of the ground below
		if (IsWater(pixel) || distance(ScreenPosition(pixel, SceneDepthTexture[pixel]), relative) > TOLERANCE || !MeetsShownSide(pixel, direction))
			return false;
		light = ScreenLight(pixel);
		return true;
	}

	void ShadeMirror(MirrorRay ray)
	{
		uint2 pixel = uint2(ray.pixel & 0xFFFF, ray.pixel >> 16);
		Mirror mirror;
		float3 origin, direction;
		LoadMirror(pixel, mirror);
		MirrorReflection(pixel, mirror, origin, direction);
		origin += FrameBuffer::CameraPosAdjust.xyz;
		uint seed = Hash(ray.pixel + Hash(SharedData::FrameCount));
		bool dynamic = ray.normal != NOTHING;
		float range = dynamic ? distance(ray.dynamicPosition, origin) : RAY_LENGTH;
		float3 light = 0.0;
		Hit hit;
		ShownDirectly = true;
		EmptyUntil = ray.start;
		LitHit lit = (LitHit)0;
		bool still = Trace(origin, direction, range, false, seed, hit);
		EmptyUntil = 0.0;
		[branch] if (still)
		{
			range = hit.range;
			float3 place = origin + direction * range;
			// Water is not drawn yet, so the screen shows the dry ground below it
			bool shown = false;
			[branch] if (!UnderWater(hit))
				shown = OnScreen(place, direction, light);
			[branch] if (!shown)
			{
				float3 facing = HitNormal(hit), albedo = HitAlbedo(hit, facing);
				facing = hit.frontFace ? facing : -facing;
				lit = LightHit(hit, place, facing, albedo, HitGlow(hit, albedo), -direction, RoomOf(hit.instance), seed);
			}
		}
		else if (dynamic && !OnScreen(ray.dynamicPosition, direction, light))
			lit = ShadeHit(ray.dynamicPosition, UnpackDirection(ray.normal), UnpackColor(ray.albedo), f16tof32(uint3(ray.glow.x, ray.glow.x >> 16, ray.glow.y)), ray.glow.y >> 16, seed);
		// The screen's colour has no effects yet either
		light += lit.light + lit.reflected * AroundHit(lit, -direction, range) + EffectLight(hit);
		float4 result;
		if (still || dynamic)
			result = float4(Fogged(light, origin, direction, range), 1.0);
		else
			result = BeyondReach(mirror, direction, range) + float4(light, 0.0);
		SamplesRW[pixel / MIRROR_BLOCK] = float4(LimitLight(result.rgb), SampleAlpha(result.a, range));
#if defined(WATER)
		RangesRW[pixel / MIRROR_BLOCK] = range;
#endif
	}
}

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	uint capacity, stride;
	MirrorRays.GetDimensions(capacity, stride);
	if (index < min(Arguments[3], capacity))
		RTGI::ShadeMirror(MirrorRays[index]);
}
