#if !defined(OIT_WRITE_DEPTH)
#define OIT_WRITE_DEPTH 0
#endif

#include "Upscaling/UpscaleVS.hlsl"
#include "OIT/OITCommon.hlsli"
#include "Common/SharedData.hlsli"

#if defined(OIT_BLENDED)
#include "OIT/WBOITResolve.hlsli"
#elif defined(OIT_ROV)
#include "OIT/AOITResolve.hlsli"
#else
#include "OIT/DXAOITResolve.hlsli"
#endif

#define PS_INPUT VS_OUTPUT

Texture2D<unorm float> TexWaterDepth : register(t0);

struct PS_OUT
{
	float4 Color : SV_Target0;
	float4 Alpha : SV_Target1;
#if OIT_WRITE_DEPTH
	float AlphaDepth : SV_Target2;
	float Depth : SV_Depth;
#endif
};

PS_OUT main(PS_INPUT input)
{
	PS_OUT psout;
	uint2 address = uint2(input.Position.xy);
	float4 color;
	float4 wcolor;
	float waterDepth = TexWaterDepth[address];
	waterDepth = waterDepth > 0.0 ? waterDepth : 1.0;
#if OIT_WRITE_DEPTH
	float odepth;
	OIT_RESOLVE_FUNC(address, waterDepth, color, wcolor, odepth);
#else
	OIT_RESOLVE_FUNC(address, waterDepth, color, wcolor);
#endif

	const bool underwater = SharedData::orderIndependentTransparencySettings.Flags & OIT_SETTINGS_FLAG_UNDERWATER;
	if (underwater)
	color = wcolor;
	color.w = 1.0 - color.w;
	wcolor.w = 1.0 - wcolor.w;
	if (wcolor.w > 0.f)
		wcolor.xyz /= wcolor.w;
	psout.Color = color;
	psout.Alpha = wcolor;
#if OIT_WRITE_DEPTH
	psout.AlphaDepth = !underwater && wcolor.w > 0.0 && odepth > waterDepth && odepth < 1.0 ? 1.0 - odepth : 0.0;
	psout.Depth = underwater ? waterDepth : min(odepth, waterDepth);
#endif
	return psout;
}
