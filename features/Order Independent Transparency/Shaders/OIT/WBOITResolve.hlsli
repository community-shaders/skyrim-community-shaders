#ifndef __WBOIT_RESOLVE__
#define __WBOIT_RESOLVE__

#define OIT_RESOLVE_FUNC WBOITResolve

Texture2D<float4> TexWBOITFrontAccumalation : register(t1);
Texture2D<float4> TexWBOITAccumalation : register(t2);
Texture2D<float4> TexWBOITRevealage : register(t3);

void WBOITResolve(uint2 pixelAddr, float waterDepth, out float4 ocolor, out float4 wcolor
#if OIT_WRITE_DEPTH
	, out float odepth
#endif
)
{
	float4 accumFront = TexWBOITFrontAccumalation[pixelAddr];
	float4 accumAll = TexWBOITAccumalation[pixelAddr];
	float4 revealageSample = TexWBOITRevealage[pixelAddr];
	float2 revealage = saturate(revealageSample.xy);

	float allAlpha = 1.0 - revealage.x;
	float frontAlpha = 1.0 - revealage.y;
	float3 allColor = accumAll.rgb / (0.000001 + accumAll.a);
	float3 frontColor = accumFront.rgb / (0.000001 + accumFront.a);

	wcolor = float4(allColor * allAlpha, revealage.x);
	ocolor = float4(frontColor * frontAlpha, revealage.y);

#if OIT_WRITE_DEPTH
	odepth = saturate(revealageSample.w);
#endif
}

#endif
