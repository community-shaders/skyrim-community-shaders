// The sun's attenuation and the skylighting of each visible grass instance, taken at one point, so its pixels share them. It runs right before
// the resolve (RunGrass.hlsl), after the frame's probes and cloud shadows are made. The resolve itself lights an instance past kLitInstances.
#ifndef COMPUTESHADER
#	define COMPUTESHADER
#endif
#define PHYSSKY_CACHED_DIRLIGHT_TR
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"

// Must match GrassLightingConstants (Features/Grass/GrassTables.h). The shared handles are the frame record's views, as the resolve reads.
#define GRASS_LIGHTING_PUSH(X) X(SHARED, ConstantBuffer, Shared, 0)
cbuffer OrgBindings : register(b0)
{
	GRASS_LIGHTING_PUSH(ORG_HANDLE)
	uint2 RecordRef;  // the frame record (DCLFFrameRecord.hlsli)
	uint2 DrawRef;    // GrassInstances::DrawRow
	uint2 DrawsRef;   // GrassInstances::DrawsHeader
	uint LightIndex;  // RWByteAddressBuffer: the visible instances' slots, then their InstanceLight
	uint GrassLightingPadding;
}

#include "Common/DeviceRef.hlsli"
#include "DrawcallLimitFix/Features/Grass/GrassLayout.hlsli"

// The resolve's own, by its registers, from the frame record.
#define GRASS_FRAME_TEXTURE(N, R) static uint OrgHandle_##N = DeviceLoad(uint, DeviceRefAdd(RecordRef, 224 + 4 * R), 4);
GRASS_FRAME_TEXTURE(CloudShadowsTexture, 25)
GRASS_FRAME_TEXTURE(SkylightingProbeArray, 50)
GRASS_FRAME_TEXTURE(SkylightingProbeCoverage, 51)
GRASS_FRAME_TEXTURE(SkylightingZenithDepth, 52)
GRASS_FRAME_TEXTURE(ShadowVisibilityProbeArray, 53)
GRASS_FRAME_TEXTURE(TexDirLightTr, 54)
GRASS_FRAME_TEXTURE(ShadowHeightTexture, 60)
GRASS_FRAME_TEXTURE(MeanProfile, 69)
GRASS_FRAME_TEXTURE(TexShadowVolume, 112)
// Declared by the headers, never read here.
ORG_RESOURCE(UNREAD, Texture2D<float4>, DepthTexture, 17)
ORG_RESOURCE(UNREAD, Texture3D<float4>, ExponentialHeightFogIntegratedLightScattering, 19)
ORG_RESOURCE(UNREAD, Texture3D<float4>, ExponentialHeightFogIntegratedLightScatteringFar, 22)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexTrLut, 61)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexSvLut, 62)
ORG_RESOURCE(UNREAD, Texture3D<float4>, TexApLut, 63)
ORG_RESOURCE(UNREAD, Texture2D<unorm float>, TexApShadow, 64)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexSkyTail, 66)
ORG_RESOURCE(UNREAD, TextureCube<float4>, TexVolCubeDepth, 67)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexCloudDiffuseTransport, 70)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexDiskPhaseLut, 106)
ORG_RESOURCE(UNREAD, TextureCube<float4>, TexLightningReflection, 109)
ORG_RESOURCE(UNREAD, Texture2D<float>, TexVolTr, 110)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexVolLum, 111)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexLightningChannels, 113)
ORG_RESOURCE(UNREAD, TextureCube<float>, TexVolCubeTr, 114)
ORG_RESOURCE(UNREAD, TextureCube<float4>, TexVolCubeLum, 115)
ORG_RESOURCE(UNREAD, Texture3D<float4>, ViewAtmosphereLuminance, 125)
ORG_RESOURCE(UNREAD, Texture3D<float4>, ViewAtmosphereTransmittance, 126)
ORG_RESOURCE(UNREAD, StructuredBuffer<uint>, ViewAtmosphereData, 127)
ORG_RESOURCE(UNREAD_LATCH, DirectionalShadowLightData, DirectionalShadowLight, 98)

// The bucket's own sampler, as in the resolve.
static uint GrassSamplerIndex = 0;
SamplerState GrassSampler()
{
	SamplerState s = SamplerDescriptorHeap[NonUniformResourceIndex(GrassSamplerIndex)];
	return s;
}
SamplerState GrassWrapSampler()
{
	SamplerState s = SamplerDescriptorHeap[DeviceLoad(DrawRow, DrawRef).wrapSampler];
	return s;
}
#define LinearSampler GrassSampler()
#define SampColorSampler GrassSampler()

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t50
#	define SKYLIGHTING_COVERAGE_REGISTER t51
#	define SKYLIGHTING_SHADOW_VIS
#	define SKYLIGHTING_LINEAR_WRAP_SAMPLER GrassWrapSampler()
#	include "Common/Skylighting.hlsli"
#endif
#if defined(EXP_HEIGHT_FOG)
#	include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#endif
#if defined(PHYSICAL_SKY)
#	include "Common/PhysicalSky/Common.hlsli"
#endif
#include "Common/ShadowSampling.hlsli"

#include "Common/GrassInstanceLighting.hlsli"

float2 Halfs(uint a_word) { return float2(f16tof32(a_word & 0xFFFFu), f16tof32(a_word >> 16)); }

[numthreads(64, 1, 1)] void main(uint3 a_thread : SV_DispatchThreadID) {
	const DrawsHeader draws = DeviceLoad(DrawsHeader, DrawsRef);
	if (a_thread.x >= min(draws.phaseOneInstances + draws.phaseTwoInstances, kLitInstances))
		return;
	RWByteAddressBuffer light = ResourceDescriptorHeap[LightIndex];
	const uint index = light.Load(a_thread.x * 4);

	const DrawRow draw = DeviceLoad(DrawRow, DrawRef);
	const ShapeRow shape = DeviceLoad(ShapeRow, DeviceRefAdd(draw.shapes, sizeof(ShapeRow) * DeviceLoad(uint, DeviceRefAdd(draw.owners, 4 * index))));
	const uint flags = DeviceLoad(InstanceFrame, DeviceRefAdd(draw.frame, sizeof(InstanceFrame) * index)).fadeFlags >> 16;
	const DeviceRef bucket = DeviceRefAdd(draw.buckets, sizeof(BucketEntry) * shape.bucket);
	const DeviceRef instance = DeviceRefAdd(draw.instances, kInstanceBytes * index);
	const uint4 low = DeviceLoad(uint4, instance, 16);
	const uint4 high = DeviceLoad(uint4, DeviceRefAdd(instance, 16), 16);
	GrassSamplerIndex = DeviceLoad(BucketRow, bucket).colourSampler;

	const float canopyHeight = asfloat(DeviceLoad(uint, DeviceRefAdd(bucket, kBucketCanopyHeight + 4 * (flags & kFrameTierMask)), 4));
	const float3 up = float3(Halfs(low.w).x, Halfs(high.y));
	const float3 base = (shape.origin - FrameBuffer::CameraPosAdjust.xyz) + float3(Halfs(low.x), Halfs(low.y).x);
	const float3 canopy = GrassInstance::GetCanopyMiddle(base, up, canopyHeight, Halfs(high.z).y);

	float shadowVisibility = 1.0;
	float4 skylighting = 0.0;
	const float3 sun = GrassInstance::GetSunAttenuation(canopy, FrameBuffer::CameraPosAdjust.xyz, LinearSampler);
#if defined(SKYLIGHTING)
	skylighting = GrassInstance::SampleSkylighting(canopy, normalize(up), shadowVisibility, (flags & kFrameSimpleShading) != 0);
#endif
	InstanceLight result;
	result.sunAttenuation = sun;
	result.sunVisibility = shadowVisibility;
	result.skylighting = skylighting;
	light.Store<InstanceLight>(kLitInstances * 4 + a_thread.x * sizeof(InstanceLight), result);
}
