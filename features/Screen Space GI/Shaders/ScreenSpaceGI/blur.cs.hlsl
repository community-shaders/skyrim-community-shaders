// FAST DENOISING WITH SELF-STABILIZING RECURRENT BLURS
// 	https://developer.download.nvidia.com/video/gputechconf/gtc/2020/presentations/s22699-fast-denoising-with-self-stabilizing-recurrent-blurs.pdf

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#define BLUR_RESOURCES(X)                               \
	X(SHARED, ConstantBuffer, Shared, 0)                \
	X(EXTERN_LATCH, SSGIConstants, SsgiFrame, 1)        \
	X(EXTERN, SamplerState, samplerPointClamp, 0)       \
	X(EXTERN, SamplerState, samplerLinearClamp, 1)      \
	X(SRV, Texture2D<half>, srcDepth, 0)                \
	X(SRV, Texture2D<half4>, srcNormalRoughness, 1)     \
	X(SRV, Texture2D<unorm float>, srcAccumFrames, 2)   \
	X(SRV, Texture2D<float4>, srcIlY, 3)                \
	X(SRV, Texture2D<float2>, srcIlCoCg, 4)             \
	X(UAV, RWTexture2D<unorm float>, outAccumFrames, 0) \
	X(UAV, RWTexture2D<float4>, outIlY, 1)              \
	X(UAV, RWTexture2D<float2>, outIlCoCg, 2)
ORG_PUSH_BLOCK(BLUR_RESOURCES(ORG_HANDLE))

#include "Common/FastMath.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "ScreenSpaceGI/common.hlsli"

BLUR_RESOURCES(ORG_RESOURCE)

// samples = 8, min distance = 0.5, average samples on radius = 2
static const float3 g_Poisson8[8] = {
	float3(-0.4706069, -0.4427112, +0.6461146),
	float3(-0.9057375, +0.3003471, +0.9542373),
	float3(-0.3487388, +0.4037880, +0.5335386),
	float3(+0.1023042, +0.6439373, +0.6520134),
	float3(+0.5699277, +0.3513750, +0.6695386),
	float3(+0.2939128, -0.1131226, +0.3149309),
	float3(+0.7836658, -0.4208784, +0.8895339),
	float3(+0.1564120, -0.8198990, +0.8346850)
};

float GaussianWeight(float r)
{
	return exp(-0.66 * r * r);
}

// http://marc-b-reynolds.github.io/quaternions/2016/07/06/Orthonormal.html
float3x3 getBasis(float3 N)
{
	const float sz = N.z >= 0.0 ? 1.0 : -1.0;
	float a = 1.0 / (sz + N.z);
	float ya = N.y * a;
	float b = N.x * ya;
	float c = N.x * sz;

	float3 T = float3(c * N.x * a - 1.0, sz * b, c);
	float3 B = float3(b, N.y * ya - sz, N.y);

	// Note: due to the quaternion formulation, the generated frame is rotated by 180 degrees,
	// s.t. if N = (0, 0, 1), then T = (-1, 0, 0) and B = (0, -1, 0).
	return float3x3(T, B, N);
}

// D - Dominant reflection direction
float2x3 getKernelBasis(float3 D, float3 N, float roughness = 1.0, float anisoFade = 1.0)
{
	float3x3 basis = getBasis(N);

	float3 T = basis[0];
	float3 B = basis[1];

	float NoD = dot(N, D);
	if (NoD < 0.999) {
		float3 R = reflect(-D, N);
		T = normalize(cross(N, R));
		B = cross(R, T);

		float skewFactor = lerp(0.5 + 0.5 * roughness, 1.0, NoD);
		skewFactor = lerp(skewFactor, 1.0, anisoFade);

		B /= skewFactor;
	}

	return float2x3(T, B);
}

// TODO: spinning blur
float2x2 getRotationMatrix(float noise)
{
	float2 sin_cos;
	sincos(noise * Math::PI * 2, sin_cos.y, sin_cos.x);
	return float2x2(sin_cos.x, sin_cos.y, -sin_cos.y, sin_cos.x);
}

[numthreads(8, 8, 1)] void main(const uint2 dtid : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside frame bounds
	if (any(dtid >= uint2(OUT_FRAME_DIM)))
		return;
	const float2 frameScale = SsgiFrame.FrameDim * SsgiFrame.RcpTexDim;

	float radius = SsgiFrame.BlurRadius;
#ifdef TEMPORAL_DENOISER
	float accumFrames = srcAccumFrames[dtid];
	radius = lerp(radius, 2, 1 / (1 + accumFrames * 255));
#endif
	const uint numSamples = 8;

	const float2 uv = (dtid + .5) * RCP_OUT_FRAME_DIM;
	const float2 screenPos = uv;

	float depth = READ_DEPTH(srcDepth, dtid);
	float3 pos = ScreenToViewPosition(screenPos, depth);
	float3 normal = GBuffer::DecodeNormal(FULLRES_LOAD(srcNormalRoughness, dtid, uv * frameScale, samplerLinearClamp).xy);

	const float2 pixelDirRBViewspaceSizeAtCenterZ = depth.xx * SsgiFrame.NDCToViewMul.xy * RCP_OUT_FRAME_DIM;
	const float worldRadius = radius * pixelDirRBViewspaceSizeAtCenterZ.x;
	float2x3 TvBv = getKernelBasis(normal, normal);  // D = N
	float halfAngle = Math::HALF_PI;

	TvBv[0] *= worldRadius;
	TvBv[1] *= worldRadius;
#ifdef TEMPORAL_DENOISER
	halfAngle *= 1 - lerp(0, 0.8, sqrt(saturate(accumFrames * 255 / (float)SsgiFrame.MaxAccumFrames)));
#endif

	const float4 ilY = srcIlY[dtid];
	const float2 ilCoCg = srcIlCoCg[dtid];

	float4 ySum = ilY;
	float2 coCgSum = ilCoCg;
#if defined(TEMPORAL_DENOISER)
	float fSum = accumFrames;
#endif
	float wSum = 1;
	for (uint i = 0; i < numSamples; i++) {
		float w = GaussianWeight(g_Poisson8[i].z);

		float2 poissonOffset = g_Poisson8[i].xy;

		float3 viewSamplePos = pos + TvBv[0] * poissonOffset.x + TvBv[1] * poissonOffset.y;
		float2 screenPosSample = FrameBuffer::ViewToUV(viewSamplePos);

		if (any(screenPosSample < 0) || any(screenPosSample > 1)) {
			continue;
		}

		float2 uvSample = screenPosSample;
		// Snap to the texel centre, inside the frame GI wrote.
		uvSample = (min(floor(uvSample * OUT_FRAME_DIM), OutFrameLastTexel()) + 0.5) * RCP_OUT_FRAME_DIM;

		float depthSample = srcDepth.SampleLevel(samplerPointClamp, uvSample * frameScale, RES_MIP);
		float3 posSample = ScreenToViewPosition(screenPosSample, depthSample);

		float4 normalRoughnessSample = srcNormalRoughness.SampleLevel(samplerPointClamp, uvSample * frameScale, 0);
		float3 normalSample = GBuffer::DecodeNormal(normalRoughnessSample.xy);

		// geometry weight
		w *= saturate(1 - abs(dot(normal, posSample - pos)) * SsgiFrame.DistanceNormalisation);
		// normal weight
		w *= 1 - saturate(FastMath::acosFast4(saturate(dot(normalSample, normal))) / halfAngle);

		w = max(w, 0.01);

		if (w > 1e-8) {
			ySum += srcIlY.SampleLevel(samplerPointClamp, uvSample * INTERNAL_FRAME_SCALE, 0) * w;
			coCgSum += srcIlCoCg.SampleLevel(samplerPointClamp, uvSample * INTERNAL_FRAME_SCALE, 0) * w;
#if defined(TEMPORAL_DENOISER)
			fSum += srcAccumFrames.SampleLevel(samplerPointClamp, uvSample * INTERNAL_FRAME_SCALE, 0) * w;
#endif
			wSum += w;
		}
	}

	outIlY[dtid] = ySum / wSum;
	outIlCoCg[dtid] = coCgSum / wSum;
#if defined(TEMPORAL_DENOISER)
	outAccumFrames[dtid] = fSum / wSum;
#endif
}