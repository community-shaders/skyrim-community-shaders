// One sun ray pass's constants. Included by SunRaysPS.hlsl and Features/Effects11.h.
struct SunRaysData
{
	float2 LightUV;
	float BlurFactor;
	uint StepCount;
	float3 LightDirection;
	float LightBillboardTan;
	float3 RaysColor;
	float MaskBrightness;
	float MaskExponent;
	uint WeightedSteps;
	uint UseNoise;
	uint Pad;
};
