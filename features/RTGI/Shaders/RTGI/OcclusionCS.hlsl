#include "RTGI/Occlusion.hlsli"

#ifndef CORTAO_SAMPLE_COUNT
#	define CORTAO_SAMPLE_COUNT 12
#endif
#define CORTAO_RAY_COUNT 16
#define CORTAO_OCCLUDER_LOOKUP_TABLE 1
#include "RTGI/CORTAO/CORTAOMainPass.h"

Texture2D<float> PackedTexture : register(t0);
Texture3D<unorm float> OccluderTexture : register(t1);
RWTexture2D<unorm float4> OcclusionRW : register(u0);

static const uint3 OCCLUDER_SIZE = uint3(24, 24, 16);

float3 CortaoLoadNormal(int2 pixel)
{
	return RTGI::OcclusionNormal(pixel);
}

uint CortaoSamplePackedData(float2 uv, float mip)
{
	// Outside the rendered area the texture holds older frames
	float data = PackedTexture.SampleLevel(RTGI::PointBorderSampler, RTGI::OcclusionUV(uv), mip);
	return all(uv == saturate(uv)) ? asuint(data) : 0;
}

uint CortaoSampleOccluderLookupTable(float3 uvw)
{
	uint3 texel = min(uint3(max(uvw, 0.0) * float3(OCCLUDER_SIZE)), OCCLUDER_SIZE - 1);
	return uint(OccluderTexture[texel] * 65535.0 + 0.5);
}

void CortaoWriteResult(int2 pixel, float occlusion, float3 bentNormal, float3x3 tangentSpace, uint rayBits)
{
	// Fully occluded: the bent normal is undefined, so use the surface normal
	float3 open = occlusion > 0.0 ? bentNormal : tangentSpace[2];
	open = mul((float3x3)FrameBuffer::CameraViewInverse, open * float3(1.0, 1.0, -1.0));
	OcclusionRW[pixel] = float4(open * 0.5 + 0.5, occlusion);
}

[numthreads(16, 16, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	float2 projection = float2(FrameBuffer::CameraProj[0][0], FrameBuffer::CameraProj[1][1]);
	float2 inverseProjection = 1.0 / projection;
	float radius = inverseProjection.y * RTGI::OCCLUSION_RADIUS * 2.0;

	CORTAOMainPassParameters parameters;
	parameters.packedResolution = RTGI::OcclusionResolution();
	parameters.randomSeed = RTGI::OcclusionSeed();
	parameters.normalBias = inverseProjection.x / float(RTGI::Dimensions.x) * sqrt(2.0);
	// Limits the radius to OCCLUSION_REACH in world units
	float distance = max(SharedData::GetScreenDepth(RTGI::SceneDepthTexture[pixel]), 1.0);
	parameters.maxApparentCircleRadiusCoefficient = min(radius / sqrt(radius * radius + 1.0), RTGI::OCCLUSION_REACH / distance);
	parameters.unprojectParams = float4(2.0, -2.0, -1.0, 1.0) * inverseProjection.xyxy;
	parameters.projectionParams = float4(0.5 * projection.x, -0.5 * projection.y, -0.5, -0.5);
	parameters.mipBias = log2(projection.y * float(RTGI::Dimensions.y) * 0.5) + RTGI::OCCLUSION_MIP_BIAS;
	parameters.inverseMaxSlopeCompensation = 1.0 / RTGI::OCCLUSION_MAX_SLOPE;
	parameters.backfaceThreshold = RTGI::OCCLUSION_BACKFACE_THRESHOLD;
	parameters.backfaceBoost = RTGI::OCCLUSION_BACKFACE_BOOST;
	CortaoMainPass(pixel, parameters);
}
