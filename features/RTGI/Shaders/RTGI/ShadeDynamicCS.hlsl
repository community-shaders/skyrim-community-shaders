#include "RTGI/Dynamic.hlsli"
#include "RTGI/Shading.hlsli"

// Shades the hits of TraceDynamicCS, except those hidden by the scene of the probes
StructuredBuffer<RTGI::DynamicHit> Hits : register(t11);
Buffer<uint> Arguments : register(t14);
RWTexture2D<float4> ReflectedRW : register(u0);  // Linear light multiplied by share, and share

#if defined(WATER)
Texture2D<float4> ColorTexture : register(t15);  // The scene without water

// Reads a position's light from the screen. False if it is not visible there
bool OnScreen(float3 position, out float3 light)
{
	static const float TOLERANCE = 4.0;  // Units, slightly more than the error of simplified meshes
	light = 0.0;
	float3 relative = position - FrameBuffer::CameraPosAdjust.xyz;
	float4 clip = mul(FrameBuffer::CameraViewProj, float4(relative, 1.0));
	if (clip.w <= 0.0 || any(abs(clip.xy) >= clip.w))
		return false;
	uint2 pixel = uint2((clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * float2(RTGI::Dimensions));
	if (distance(RTGI::ScreenPosition(pixel, RTGI::SceneDepthTexture[pixel]), relative) > TOLERANCE)
		return false;
	light = ColorManagement::SceneToLinear(PreExposure::Decode(ColorTexture[RTGI::InputTexel(ColorTexture, pixel)].rgb));
	return true;
}
#endif

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	if (index >= Arguments[3])
		return;
	RTGI::GroupThread = thread;
	RTGI::ShownDirectly = true;
	RTGI::DynamicHit found = Hits[index];
	uint2 pixel = uint2(found.pixel & 0xFFFF, found.pixel >> 16);
	float3 relative, normal;
	float spread, share;
	RTGI::LoadReflector(pixel, relative, normal, spread, share);
	float3 origin = relative + FrameBuffer::CameraPosAdjust.xyz + normal * RTGI::RAY_START, way = found.position - origin;
	float range = length(way);
	if (range < 1e-3)
		return;
	uint seed = RTGI::Hash(found.pixel + RTGI::Hash(SharedData::FrameCount));
	RTGI::Hit before;
	if (RTGI::Trace(origin, way / range, range, true, seed, before))
		return;
	float3 light;
#if defined(WATER)
	if (!OnScreen(found.position, light))
#endif
		light = RTGI::ShadeHit(found.position, RTGI::UnpackDirection(found.normal), RTGI::UnpackColor(found.albedo), f16tof32(uint3(found.glow.x, found.glow.x >> 16, found.glow.y)), -way / range, found.glow.y >> 16, seed);
	light = RTGI::Fogged(light, origin, way / range, range);
	// Fades out towards the distance where objects leave the dynamic BVH
	share *= saturate((RTGI::DYNAMIC_REACH - distance(found.position, FrameBuffer::CameraPosAdjust.xyz)) / (0.15 * RTGI::DYNAMIC_REACH));
	ReflectedRW[pixel] = float4(min(light, RTGI::MAX_LIGHT), 1.0) * share;
}
