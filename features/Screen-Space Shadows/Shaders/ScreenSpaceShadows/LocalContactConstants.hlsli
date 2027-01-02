// Included by LocalContactCS.hlsl and Features/ScreenSpaceShadows.h.
struct LocalContactConstants
{
	float2 FullSize;    // The render size in pixels
	float2 OutputSize;  // Dispatched extent: half the render size
	float Strength;
	uint LightCount;
	uint2 Padding;
};

// The lights follow the constants.
struct ContactLight
{
	float3 Position;  // Camera-relative
	float InvRange;   // Shadows reach part of the light's radius
	float Intensity;
	float Strength;  // Fades out with distance when there are too many lights
	float Reach;     // Trace length in units
	float Padding;
};
