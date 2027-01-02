// depth-aware upsampling: https://gist.github.com/pixelmager/a4364ea18305ed5ca707d89ddc5f8743

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#define UPSAMPLE_RESOURCES(X)                      \
	X(SHARED, ConstantBuffer, Shared, 0)           \
	X(EXTERN, SSGIConstants, SsgiConstants, 1)     \
	X(EXTERN, SamplerState, samplerPointClamp, 0)  \
	X(EXTERN, SamplerState, samplerLinearClamp, 1) \
	X(SRV, Texture2D<half>, srcDepth, 0)           \
	X(SRV, Texture2D<half>, srcAo, 1)              \
	X(SRV, Texture2D<half4>, srcIlY, 2)            \
	X(SRV, Texture2D<half2>, srcIlCoCg, 3)         \
	X(SRV, Texture2D<half4>, srcGiSpecular, 4)     \
	X(UAV, RWTexture2D<half>, outAo, 0)            \
	X(UAV, RWTexture2D<half4>, outIlY, 1)          \
	X(UAV, RWTexture2D<half2>, outIlCoCg, 2)       \
	X(UAV, RWTexture2D<half4>, outGiSpecular, 3)
ORG_PUSH_BLOCK(UPSAMPLE_RESOURCES(ORG_HANDLE))

#include "Common/FastMath.hlsli"
#include "ScreenSpaceGI/common.hlsli"

UPSAMPLE_RESOURCES(ORG_RESOURCE)

#define min4(v) min(min(v.x, v.y), min(v.z, v.w))
#define max4(v) max(max(v.x, v.y), max(v.z, v.w))

#define BLEND_WEIGHT(a, b, c, d, w, sumw) ((a * w.x + b * w.y + c * w.z + d * w.w) / max(sumw, 1e-5))

[numthreads(8, 8, 1)] void main(const uint2 dtid : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside frame bounds
	if (any(dtid >= uint2(SsgiFrame.FrameDim)))
		return;
#ifdef HALF_RES
	const int2 pxBase = (dtid >> 1) + (dtid & 1) - 1;
#else  // QUARTER_RES
	const int2 pxBase = (dtid >> 2) + (dtid & 2) / 2 - 1;
#endif
	// The footprint stays inside the frame the chain wrote: at the left and top edges it starts at -1, a load past the
	// texture that Vulkan leaves undefined, and at the right and bottom edges it ends past the last written texel.
	const int2 last = int2(OutFrameLastTexel());
	int2 px00 = clamp(pxBase, 0, last);
	int2 px10 = clamp(pxBase + int2(1, 0), 0, last);
	int2 px01 = clamp(pxBase + int2(0, 1), 0, last);
	int2 px11 = clamp(pxBase + int2(1, 1), 0, last);

	float4 d = float4(
		srcDepth.Load(int3(px00, RES_MIP)),
		srcDepth.Load(int3(px01, RES_MIP)),
		srcDepth.Load(int3(px10, RES_MIP)),
		srcDepth.Load(int3(px11, RES_MIP)));

	// note: edge-detection
	float mind = min4(d);
	float maxd = max4(d);
	float diffd = maxd - mind;
	float avg = dot(d, 0.25.xxxx);
	bool d_edge = (diffd / avg) >= 0.1;

	float ao;
	float4 y;
	float2 coCg;
#ifdef GI_SPECULAR
	float4 giSpecular;
#endif

	[branch] if (d_edge)
	{
		float bgdepth = srcDepth[dtid];

		//note: depth weighing from https://www.ppsloan.org/publications/ProxyPG.pdf#page=5
		float4 dd = abs(d - bgdepth);
		float4 w = 1.0 / (dd + 0.00001);
		float sumw = w.x + w.y + w.z + w.w;

		ao = BLEND_WEIGHT(srcAo[px00], srcAo[px01], srcAo[px10], srcAo[px11], w, sumw);
		y = BLEND_WEIGHT(srcIlY[px00], srcIlY[px01], srcIlY[px10], srcIlY[px11], w, sumw);
		coCg = BLEND_WEIGHT(srcIlCoCg[px00], srcIlCoCg[px01], srcIlCoCg[px10], srcIlCoCg[px11], w, sumw);
#ifdef GI_SPECULAR
		giSpecular = BLEND_WEIGHT(srcGiSpecular[px00], srcGiSpecular[px01], srcGiSpecular[px10], srcGiSpecular[px11], w, sumw);
#endif
	}
	else
	{
		// The bilinear footprint stops at the last written texel's centre.
		float2 uv = min((dtid + .5) * SsgiFrame.RcpFrameDim * OUT_FRAME_DIM, OutFrameLastTexel() + 0.5) * RCP_INTERNAL_TEX_DIM;
		ao = srcAo.SampleLevel(samplerLinearClamp, uv, 0);
		y = srcIlY.SampleLevel(samplerLinearClamp, uv, 0);
		coCg = srcIlCoCg.SampleLevel(samplerLinearClamp, uv, 0);
#ifdef GI_SPECULAR
		giSpecular = srcGiSpecular.SampleLevel(samplerLinearClamp, uv, 0);
#endif
	}

	outAo[dtid] = ResolveAO(ao);
	outIlY[dtid] = y;
	outIlCoCg[dtid] = coCg;
#ifdef GI_SPECULAR
	outGiSpecular[dtid] = giSpecular;
#endif
}