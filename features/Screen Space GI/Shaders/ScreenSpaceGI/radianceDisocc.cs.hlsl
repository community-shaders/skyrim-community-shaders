#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#define RADIANCE_DISOCC_RESOURCES(X)                    \
	X(SHARED, ConstantBuffer, Shared, 0)                \
	X(EXTERN, SSGIConstants, SsgiConstants, 1)          \
	X(EXTERN, SamplerState, samplerPointClamp, 0)       \
	X(EXTERN, SamplerState, samplerLinearClamp, 1)      \
	X(SRV, Texture2D<half4>, srcDiffuse, 0)             \
	X(SRV, Texture2D<half>, srcCurrDepth, 1)            \
	X(SRV, Texture2D<half4>, srcCurrNormal, 2)          \
	X(SRV, Texture2D<half3>, srcPrevGeo, 3)             \
	X(SRV, Texture2D<float4>, srcMotionVec, 4)          \
	X(SRV, Texture2D<unorm float>, srcAccumFrames, 5)   \
	X(SRV, Texture2D<half>, srcPrevAo, 6)               \
	X(SRV, Texture2D<half4>, srcPrevIlY, 7)             \
	X(SRV, Texture2D<half2>, srcPrevIlCoCg, 8)          \
	X(SRV, Texture2D<half4>, srcPrevGISpecular, 9)      \
	X(SRV, Texture2D<float>, srcNDCDepth, 10)           \
	X(UAV, RWTexture2D<float3>, outRadianceDisocc, 0)   \
	X(UAV, RWTexture2D<unorm float>, outAccumFrames, 1) \
	X(UAV, RWTexture2D<float>, outRemappedAo, 2)        \
	X(UAV, RWTexture2D<float4>, outRemappedIlY, 3)      \
	X(UAV, RWTexture2D<float2>, outRemappedIlCoCg, 4)   \
	X(UAV, RWTexture2D<float4>, outRemappedPrevGISpecular, 5)
ORG_PUSH_BLOCK(RADIANCE_DISOCC_RESOURCES(ORG_HANDLE))

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "ScreenSpaceGI/common.hlsli"

RADIANCE_DISOCC_RESOURCES(ORG_RESOURCE)

#if defined(TEMPORAL_DENOISER) || defined(HALF_RATE)
#	define REPROJECTION
#endif

void readHistory(
	float curr_depth, float3 curr_pos, int2 pixCoord, float bilinear_weight,
	inout half prev_ao, inout half4 prev_y, inout half2 prev_co_cg, inout half3 prev_ambient, inout float accum_frames, inout half4 prev_gi_specular, inout float wsum)
{
	const float2 uv = (pixCoord + .5) * RCP_OUT_FRAME_DIM;
	const float2 screen_pos = uv;
	// The texel past the last written one holds no history of this frame size (OutFrameLastTexel).
	if (any(pixCoord < 0) || any(pixCoord > int2(OutFrameLastTexel())))
		return;

	const half3 prev_geo = srcPrevGeo[pixCoord];
	const float prev_depth = prev_geo.x;
	// const float3 prev_normal = GBuffer::DecodeNormal(prev_geo.yz);  // prev normal is already world

	// Early reject: skip bilinear taps on a different surface before the
	// expensive world-space reconstruction.  Use a wider threshold than the
	// world-space check to avoid rejecting valid taps displaced by parallax
	// (e.g. camera rotation).
	if (abs(curr_depth - prev_depth) > curr_depth * SsgiFrame.DepthDisocclusion * 3)
		return;

	float3 prev_pos = ScreenToViewPosition(screen_pos, prev_depth);
	prev_pos = ViewToWorldPosition(prev_pos, SsgiPrevInvViewMat()) + FrameBuffer::CameraPreviousPosAdjust.xyz;

	float3 delta_pos = curr_pos - prev_pos;
	// float normal_prod = dot(curr_normal, prev_normal);

	const float movement_thres = curr_depth * SsgiFrame.DepthDisocclusion;

	bool depth_pass = dot(delta_pos, delta_pos) < movement_thres * movement_thres;
	// bool normal_pass = normal_prod * normal_prod > NormalDisocclusion;
	if (depth_pass) {
#ifdef TEMPORAL_DENOISER
		prev_ao += srcPrevAo[pixCoord] * bilinear_weight;
		prev_y += srcPrevIlY[pixCoord] * bilinear_weight;
		prev_co_cg += srcPrevIlCoCg[pixCoord] * bilinear_weight;
		accum_frames += srcAccumFrames[pixCoord] * bilinear_weight;
#	ifdef GI_SPECULAR
		prev_gi_specular += srcPrevGISpecular[pixCoord] * bilinear_weight;
#	endif
#endif
		wsum += bilinear_weight;
	}
};

/** @brief Scene radiance with sky pixels excluded, so the physical sky sun disc cannot leak into GI through mip filtering. */
half3 LoadSurfaceRadiance(uint2 pixCoord, float2 texCoord)
{
#if defined(HALF_RES) || defined(QUARTER_RES)
	// texCoord sits on a full-res texel corner, so the gather footprint matches the bilinear one.
	const float4 surfaceMask = srcNDCDepth.GatherRed(samplerPointClamp, texCoord) < 1.0;
	const float surfaceCount = dot(surfaceMask, 1.0.xxxx);
	half3 radiance;
	[branch] if (surfaceCount == 4)
	{
		radiance = srcDiffuse.SampleLevel(samplerLinearClamp, texCoord, 0).rgb;
	}
	else
	{
		const float4 weights = surfaceMask / max(surfaceCount, 1);
		radiance = half3(
			dot(srcDiffuse.GatherRed(samplerPointClamp, texCoord), weights),
			dot(srcDiffuse.GatherGreen(samplerPointClamp, texCoord), weights),
			dot(srcDiffuse.GatherBlue(samplerPointClamp, texCoord), weights));
	}
	return radiance;
#else
	return srcNDCDepth[pixCoord] < 1.0 ? srcDiffuse[pixCoord].rgb : 0;
#endif
}

[numthreads(8, 8, 1)] void main(const uint2 pixCoord : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside frame bounds
	if (any(pixCoord >= uint2(OUT_FRAME_DIM)))
		return;
	const float2 frameScale = SsgiFrame.FrameDim * SsgiFrame.RcpTexDim;

	const float2 uv = (pixCoord + .5) * RCP_OUT_FRAME_DIM;
	const float2 screen_pos = uv;

	float2 prev_screen_pos = screen_pos;
#ifdef REPROJECTION
	prev_screen_pos += FULLRES_LOAD(srcMotionVec, pixCoord, uv * frameScale, samplerLinearClamp).xy;
#endif
	float2 prev_uv = prev_screen_pos;
	// Where a stationary point at this pixel was last frame: only camera motion moves it there.
	float2 staticPrevScreenPos = screen_pos;

	half3 prev_ambient = 0;
	half prev_ao = 0;
	half4 prev_y = 0;
	half2 prev_co_cg = 0;
	half4 prev_gi_specular = 0;
	float accum_frames = 0;
	float wsum = 0;

	const float curr_depth = READ_DEPTH(srcCurrDepth, pixCoord);

	if (curr_depth < FP_Z) {
		outRadianceDisocc[pixCoord] = half3(0, 0, 0);
		outAccumFrames[pixCoord] = 1.0 / 255.0;
		outRemappedIlY[pixCoord] = half4(0, 0, 0, 0);
		outRemappedIlCoCg[pixCoord] = half2(0, 0);
#ifdef TEMPORAL_DENOISER
		// GI's history clamp reads these as neighbours. On the graph path they can be aliased memory, so write them too.
		outRemappedAo[pixCoord] = 0;
#	ifdef GI_SPECULAR
		outRemappedPrevGISpecular[pixCoord] = half4(0, 0, 0, 0);
#	endif
#endif
		return;
	}

#ifdef REPROJECTION
	// Without a valid history nothing accumulates, and GI takes this frame alone.
	if (SsgiFrame.HistoryValid > 0 && (curr_depth <= SsgiFrame.DepthFadeRange.y) && !(any(prev_screen_pos < 0) || any(prev_screen_pos > 1))) {
		// float3 curr_normal = GBuffer::DecodeNormal(srcCurrNormal[pixCoord]);
		// curr_normal = ViewToWorldVector(curr_normal, FrameBuffer::CameraViewInverse);
		float3 curr_pos = ScreenToViewPosition(screen_pos, curr_depth);
		curr_pos = ViewToWorldPosition(curr_pos, FrameBuffer::CameraViewInverse);
#	ifdef TEMPORAL_DENOISER
		// Camera turns move stationary surfaces on screen without invalidating their reprojected lighting.
		float4 staticPrevClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered,
			float4(curr_pos + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz, 1.0));
		float2 staticPrevUV = staticPrevClip.xy / staticPrevClip.w * float2(0.5, -0.5) + 0.5;
		if (staticPrevClip.w > 0.0 && all(staticPrevUV >= 0.0) && all(staticPrevUV < 1.0))
			staticPrevScreenPos = staticPrevUV;
#	endif
		curr_pos += FrameBuffer::CameraPosAdjust.xyz;

		float2 prev_px_coord = prev_uv * OUT_FRAME_DIM;
		int2 prev_px_lu = floor(prev_px_coord - 0.5);
		float2 bilinear_weights = prev_px_coord - 0.5 - prev_px_lu;

		readHistory(curr_depth, curr_pos,
			prev_px_lu, (1 - bilinear_weights.x) * (1 - bilinear_weights.y),
			prev_ao, prev_y, prev_co_cg, prev_ambient, accum_frames, prev_gi_specular, wsum);
		readHistory(curr_depth, curr_pos,
			prev_px_lu + int2(1, 0), bilinear_weights.x * (1 - bilinear_weights.y),
			prev_ao, prev_y, prev_co_cg, prev_ambient, accum_frames, prev_gi_specular, wsum);
		readHistory(curr_depth, curr_pos,
			prev_px_lu + int2(0, 1), (1 - bilinear_weights.x) * bilinear_weights.y,
			prev_ao, prev_y, prev_co_cg, prev_ambient, accum_frames, prev_gi_specular, wsum);
		readHistory(curr_depth, curr_pos,
			prev_px_lu + int2(1, 1), bilinear_weights.x * bilinear_weights.y,
			prev_ao, prev_y, prev_co_cg, prev_ambient, accum_frames, prev_gi_specular, wsum);

		if (wsum > 1e-2) {
			float rcpWsum = rcp(wsum + EPSILON_WEIGHT_SUM);
#	ifdef TEMPORAL_DENOISER
			prev_ao *= rcpWsum;
			prev_y *= rcpWsum;
			prev_co_cg *= rcpWsum;
			accum_frames *= rcpWsum;
#		ifdef GI_SPECULAR
			prev_gi_specular *= rcpWsum;
#		endif
#	endif
		}
	}
#endif

	half3 radiance = 0;
#ifdef GI
	// Keep GI radiance and temporal history independent of scene pre-exposure.
	radiance = ColorManagement::SceneToLinear(PreExposure::Decode(LoadSurfaceRadiance(pixCoord, uv * frameScale)) * SsgiFrame.GIStrength);
	radiance = filterNaN(radiance);
	radiance = filterInf(radiance);
	outRadianceDisocc[pixCoord] = radiance;
#endif

#ifdef TEMPORAL_DENOISER
	// On disocclusion (wsum near zero), halve the accumulation instead of
	// resetting to 1.  This softens the flash from a sudden 100% new-frame
	// blend while still adapting quickly to disoccluded regions.
	float prevAccum = accum_frames * 255;
	if (wsum < 1e-2)
		prevAccum = prevAccum * 0.5;

	// Lag ~ speed x history: cap it at ~16 px of motion at 2160 lines. Only the motion the camera
	// does not explain counts, so turning the camera keeps the history of stationary surfaces.
	float2 motionVec = (prev_screen_pos - staticPrevScreenPos) * float2(SsgiFrame.FrameDim.x * SsgiFrame.RcpFrameDim.y, 1);
	float motionMaxAccum = min(max((16.0 / 2160.0) / max(length(motionVec), 1e-6), 2.0), SsgiFrame.MaxAccumFrames);

	accum_frames = max(1, min(prevAccum + 1, motionMaxAccum));
	outAccumFrames[pixCoord] = accum_frames / 255.0;
	outRemappedAo[pixCoord] = prev_ao;
	outRemappedIlY[pixCoord] = prev_y;
	outRemappedIlCoCg[pixCoord] = prev_co_cg;
#	ifdef GI_SPECULAR
	outRemappedPrevGISpecular[pixCoord] = prev_gi_specular;
#	endif
#endif
}
