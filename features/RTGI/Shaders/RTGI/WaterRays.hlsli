#ifndef __RTGI_WATER_RAYS_HLSLI__
#define __RTGI_WATER_RAYS_HLSLI__

#include "RTGI/Screen.hlsli"

// Reflections in water. Water is a sharper mirror than the probes can show, so its pixels trace rays. They treat the water as
// flat, and Water.hlsl distorts the result with the waves. One pixel of every other block of 2x2 has a ray per frame.
// WaterDepthCS prepares the depth, TraceWaterCS follows the rays over the screen, ShadeWaterCS traces those that leave it or
// pass behind something, and UpscaleWaterCS fills in all pixels
namespace RTGI
{
	static const uint WATER_BLOCK = 2;
	static const uint WATER_DEPTH_MIPS = 5;        // Up to 16x16 pixels. Mirrors kWaterDepthMips
	static const float WATER_RAY_START = 0.5;      // Distance of the rays' origin from the water, in units
	static const float NO_WATER = -1.0;            // In the samples, whose alpha is else the share of light from what the ray hit
	static const float MAX_WATER_LIGHT = 60000.0;  // Keeps the light within half floats

	Texture2D<float4> WaterMask : register(t16);  // z > 0 for water, whose normal is in xy. SceneDepthTexture then contains its depth

	struct WaterRay
	{
		float3 dynamicPosition;  // Hit on a dynamic object
		uint pixel;
		uint normal;  // Octahedral, facing the ray's origin. NOTHING without a hit on a dynamic object
		uint albedo;  // Encoded like the samples' colours
		uint2 glow;   // Three half floats, then the room
		float start;  // The ray is known to hit nothing before
	};
	static const uint NOTHING = 0xFFFFFFFF;

	// The texel of an input that covers a pixel. The inputs may be smaller than the screen
	uint2 InputTexel(Texture2D<float4> input, uint2 pixel)
	{
		uint2 size;
		input.GetDimensions(size.x, size.y);
		return uint2((float2(pixel) + 0.5) * float2(size) * SharedData::BufferDim.zw);
	}

	bool IsWater(uint2 pixel)
	{
		return WaterMask[InputTexel(WaterMask, pixel)].z > 0.0;
	}

	// Blocks with a ray in this frame form a checkerboard. Without temporal antialiasing it stays the same
	bool HasRay(uint2 block)
	{
		return ((block.x + block.y + SharedData::FrameCount) & 1) == 0;
	}

	// The pixel of a block whose ray stands for it. All four take turns
	uint2 RayPixel(uint2 block)
	{
		return min(block * WATER_BLOCK + uint2(SharedData::FrameCount >> 1 & 1, SharedData::FrameCount >> 2 & 1), Dimensions - 1);
	}

	// Position relative to the camera and normal of the water at a pixel. False without water, and from below, where the normal
	// points down. That of vertical water may be stored slightly downward
	bool LoadWater(uint2 pixel, out float3 position, out float3 normal)
	{
		float3 water = WaterMask[InputTexel(WaterMask, pixel)].xyz;
		position = ScreenPosition(pixel, SceneDepthTexture[pixel]);
		normal = GBuffer::DecodeNormal(water.xy);
		return water.z > 0.0 && normal.z > -0.01;
	}

	// Ray of a pixel of water. origin is relative to the camera
	void WaterReflection(float3 position, float3 normal, out float3 origin, out float3 direction)
	{
		origin = position + normal * WATER_RAY_START;
		direction = reflect(normalize(position), normal);
	}
}

#endif  // __RTGI_WATER_RAYS_HLSLI__
