// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

// Permutation.hlsli's values are statics in a pulled draw. The pixel stage sets InReflection from the draw's view.
#if !defined(DCLF_PULLED_ROWS)
#	define DCLF_PULLED_ROWS
#endif
#include "Common/ColorManagement.hlsli"
#include "Common/DeviceRef.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

// DCLF's tree LOD (TreeLodTables.h): one instanced draw per pass, whose instances are the culled list's records. The push data holds the draw
// row's ref, and whether this is the Z-prepass's second phase, whose instances follow phase 1's in the list (TreeLodCullCS.hlsl).
cbuffer DCLFTreePush : register(b190)
{
	uint2 DCLFTreeDrawAddress : packoffset(c0.x);
	uint DCLFTreePhaseTwo : packoffset(c0.z);
	uint DCLFTreePushUnused0 : packoffset(c0.w);
	uint2 DCLFTreePushUnused1 : packoffset(c1.x);
};
DeviceRef DCLFTreeDraw() { return DCLFTreeDrawAddress; }
DeviceRef DCLFTreeDrawAt(uint a_offset) { return DeviceRefAdd(DCLFTreeDraw(), a_offset); }
DeviceRef DCLFTreeTable(uint a_offset) { return DeviceLoad(uint2, DCLFTreeDrawAt(a_offset), 8); }
static const uint kDCLFTreeInstances = 0;        // Mirrors offsetof(TreeInstances::DrawRow, instances)
static const uint kDCLFTreeShapes = 8;           // Mirrors offsetof(TreeInstances::DrawRow, shapes)
static const uint kDCLFTreeMeshes = 16;          // Mirrors offsetof(TreeInstances::DrawRow, meshes)
static const uint kDCLFTreeVisible = 24;         // Mirrors offsetof(TreeInstances::DrawRow, visible)
static const uint kDCLFTreeTexture = 32;         // Mirrors offsetof(TreeInstances::DrawRow, textureIndex)
static const uint kDCLFTreeSampler = 36;         // Mirrors offsetof(TreeInstances::DrawRow, samplerIndex)
static const uint kDCLFTreeAlphaRef = 40;        // Mirrors offsetof(TreeInstances::DrawRow, alphaRef)
static const uint kDCLFTreeWind = 64;            // Mirrors offsetof(TreeInstances::DrawRow, wind)
static const uint kDCLFTreeGroupInstances = 75;  // Mirrors TreeInstances::kMaxGroupInstances
// One draw holds every tree type, so a wave's lanes read different meshes' buffers, even with DEVICE_REF_ASSUME_UNIFORM.
ByteAddressBuffer DCLFTreeMeshBuffer(DeviceRef a_ref)
{
	return ResourceDescriptorHeap[NonUniformResourceIndex(a_ref.x)];
}
#define DCLFTreeMeshLoad(T, a_ref) DCLFTreeMeshBuffer(a_ref).Load<T>((a_ref).y)
static const uint kDCLFTreeHeaderBytes = 64;       // Mirrors sizeof(TreeInstances::VisibleHeader)
static const uint kDCLFTreePhaseOneInstances = 4;  // Mirrors offsetof(TreeInstances::VisibleHeader, phaseOne) + 4

#if defined(VSHADER)
struct VS_INPUT
{
	float3 Position: POSITION0;
	float2 TexCoord0: TEXCOORD0;
	float4 InstanceData1: TEXCOORD4;
	float4 InstanceData2: TEXCOORD5;
	float4 InstanceData3: TEXCOORD6;
	float4 InstanceData4: TEXCOORD7;
};
#endif

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float3 TexCoord: TEXCOORD0;

#if defined(RENDER_DEPTH)
	float4 Depth: TEXCOORD3;
#else
	float4 WorldPosition: POSITION1;
	float4 PreviousWorldPosition: POSITION2;
#endif  // RENDER_DEPTH
	float4 ViewPosition: POSITION3;
#if defined(TREE_WIND) && !defined(RENDER_DEPTH)
	// The billboard before sway: its facing and shadow, and so its lighting, stay put while the top bends
	float3 RestWorldPosition: POSITION4;
#endif
};

#ifdef VSHADER
#	if defined(TREE_WIND)
#		include "TreeWind/TreeWind.hlsli"
void DCLFTreeLoadWind()
{
	TreeWind::Wind = asfloat(DeviceLoad(uint4, DCLFTreeDrawAt(kDCLFTreeWind), 16));
	TreeWind::Params = asfloat(DeviceLoad(uint4, DCLFTreeDrawAt(kDCLFTreeWind + 16), 16));
	TreeWind::Shape = asfloat(DeviceLoad(uint4, DCLFTreeDrawAt(kDCLFTreeWind + 32), 16));
	TreeWind::Detail = asfloat(DeviceLoad(uint4, DCLFTreeDrawAt(kDCLFTreeWind + 48), 16));
	TreeWind::Gusts = asfloat(DeviceLoad(uint4, DCLFTreeDrawAt(kDCLFTreeWind + 64), 16));
}
#	endif
// Precise throughout, because the colour pass tests EQUAL against the Z-prepass's depth.
VS_OUTPUT main(uint a_vertex : SV_VertexID, uint a_instance : SV_InstanceID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	const DeviceRef visible = DCLFTreeTable(kDCLFTreeVisible);
	// The header is before the visible list: a negative offset, in the ref's 32-bit offset.
	const DeviceRef header = DeviceRefAdd(visible, 0u - kDCLFTreeHeaderBytes);
	const uint first = DCLFTreePhaseTwo != 0 ? DeviceLoad(uint, DeviceRefAdd(header, kDCLFTreePhaseOneInstances), 4) : 0;
	const uint index = DeviceLoad(uint, DeviceRefAdd(visible, 4 * (first + a_instance)), 4);
	const DeviceRef shape = DeviceRefAdd(DCLFTreeTable(kDCLFTreeShapes), 32 * (index / kDCLFTreeGroupInstances));
	const float3 translate = asfloat(DeviceLoad(uint3, shape, 4));
	const uint meshSlot = DeviceLoad(uint, DeviceRefAdd(shape, 12), 4);
	if (meshSlot == 0xFFFFFFFFu)
		return vsout;
	const DeviceRef mesh = DeviceRefAdd(DCLFTreeTable(kDCLFTreeMeshes), 32 * meshSlot);
	const uint4 meshWords = DeviceLoad(uint4, mesh, 8);                     // vertex ref, index ref
	const uint3 meshLayout = DeviceLoad(uint3, DeviceRefAdd(mesh, 16), 4);  // stride, index count, texcoord offset
	// The draw uses the largest mesh's count. Past this mesh's indices, a triangle is degenerate.
	if (a_vertex >= meshLayout.y)
		return vsout;
	const uint indexWord = DCLFTreeMeshLoad(uint, DeviceRefAdd(meshWords.zw, 4 * (a_vertex / 2)));
	const uint vertexIndex = (a_vertex & 1) ? (indexWord >> 16) : (indexWord & 0xFFFF);
	const DeviceRef vertex = DeviceRefAdd(meshWords.xy, vertexIndex * meshLayout.x);
	VS_INPUT input = (VS_INPUT)0;
	input.Position = asfloat(DCLFTreeMeshLoad(uint3, vertex));
	const uint texcoord = DCLFTreeMeshLoad(uint, DeviceRefAdd(vertex, meshLayout.z));
	input.TexCoord0 = float2(f16tof32(texcoord), f16tof32(texcoord >> 16));
	const uint4 record = DeviceLoad(uint4, DeviceRefAdd(DCLFTreeTable(kDCLFTreeInstances), 32 * index), 16);
	input.InstanceData1 = float4(f16tof32(record.x), f16tof32(record.x >> 16), f16tof32(record.y), f16tof32(record.y >> 16));
	input.InstanceData2 = float4(f16tof32(record.z), f16tof32(record.z >> 16), f16tof32(record.w), f16tof32(record.w >> 16));

	precise float3 scaledModelPosition = input.InstanceData1.www * input.Position.xyz;
	precise float3 adjustedModelPosition = 0.0.xxx;
	adjustedModelPosition.x = dot(float2(1, -1) * input.InstanceData2.xy, scaledModelPosition.xy);
	adjustedModelPosition.y = dot(input.InstanceData2.yx, scaledModelPosition.xy);
	adjustedModelPosition.z = scaledModelPosition.z;
	precise float3 modelPosition = input.InstanceData1.xyz + adjustedModelPosition.xyz;
	// Eye-relative first, so the sum never rounds at world magnitude.
	precise float4 relativePosition = float4((translate - FrameBuffer::CameraPosAdjust.xyz) + modelPosition, 1.0);
	precise float4 previousRelativePosition = float4((translate - FrameBuffer::CameraPreviousPosAdjust.xyz) + modelPosition, 1.0);
#	if defined(TREE_WIND)
#		if !defined(RENDER_DEPTH)
	vsout.RestWorldPosition = relativePosition.xyz;
#		endif
	DCLFTreeLoadWind();
	if (TreeWind::IsEnabled()) {
		precise float cameraDistance = length(relativePosition.xyz);
		relativePosition.xy += TreeWind::GetBillboardOffset(input.InstanceData1.xyz, input.Position.z, input.InstanceData1.w, cameraDistance, TreeWind::Wind.x);
		previousRelativePosition.xy += TreeWind::GetBillboardOffset(input.InstanceData1.xyz, input.Position.z, input.InstanceData1.w, cameraDistance, TreeWind::Wind.y);
	}
#	endif
	precise float4 viewPosition = mul(FrameBuffer::CameraViewProj, relativePosition);

#	ifdef RENDER_DEPTH
	vsout.Depth.xy = viewPosition.zw;
	vsout.Depth.zw = input.InstanceData2.zw;
#	else
	vsout.WorldPosition = relativePosition;
	vsout.PreviousWorldPosition = previousRelativePosition;
	vsout.ViewPosition = viewPosition;
#	endif  // RENDER_DEPTH

	vsout.Position = viewPosition;
	vsout.TexCoord = float3(input.TexCoord0.xy, 0.0);

	return vsout;
}
#endif  // VSHADER

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;

#if !defined(RENDER_DEPTH)
#	if defined(DEFERRED)
	float2 MotionVector: SV_Target1;
	float4 Normal: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
#	endif  // DEFERRED
#endif      // !RENDER_DEPTH
};

#ifdef PSHADER
SamplerState DCLFTreeSampler()
{
	SamplerState s = SamplerDescriptorHeap[DeviceLoad(uint, DCLFTreeDrawAt(kDCLFTreeSampler), 4)];
	return s;
}
Texture2D<float4> DCLFTreeTexture()
{
	Texture2D<float4> t = ResourceDescriptorHeap[DeviceLoad(uint, DCLFTreeDrawAt(kDCLFTreeTexture), 4)];
	return t;
}
#	define SampDiffuse DCLFTreeSampler()
// Physical Sky's sun transmittance reads the engine's s14.
#	define SampShadowMaskSampler DCLFTreeSampler()
#	define TexDiffuse DCLFTreeTexture()
#	define AlphaTestRefRS asfloat(DeviceLoad(uint, DCLFTreeDrawAt(kDCLFTreeAlphaRef), 4))

// Lighting.hlsl's DCLFFrameLighting. Bit 7 of c14.x is the reflection's (Features/Reflection/Reflection.h, kViewReflection).
cbuffer DCLFTreeFrameView : register(b13)
{
	uint4 DCLFTreeViewBits : packoffset(c14);
	float4 DCLFTreeSunAmbient : packoffset(c21);  // TreeLod.h, kSunAmbientFrameRow
}
#	define AmbientColor DCLFTreeSunAmbient

const static float DepthOffsets[16] = {
	0.003921568,
	0.533333361,
	0.133333340,
	0.666666687,
	0.800000000,
	0.266666681,
	0.933333337,
	0.400000000,
	0.200000000,
	0.733333349,
	0.066666670,
	0.600000000,
	0.996078432,
	0.466666669,
	0.866666675,
	0.333333343
};

#	if defined(SCREEN_SPACE_SHADOWS)
#		include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		define SampColorSampler SampDiffuse
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

#	if defined(PHYSICAL_SKY)
#		include "Common/PhysicalSky/Common.hlsli"
#	endif

#	define LinearSampler SampDiffuse

#	include "Common/ShadowSampling.hlsli"

#	if defined(EXP_HEIGHT_FOG)
void ApplyReflectionExponentialHeightFog(inout float3 color, float3 positionWS, float4 screenPosition)
{
	float3 fogColor = ColorManagement::SRGBToWorking(AmbientColor.xyz);
	float4 exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFogNoVolumetric(positionWS, FrameBuffer::CameraPosAdjust.xyz, fogColor, float4(screenPosition.xy, screenPosition.z, 1));
	color = lerp(color, exponentialHeightFog.xyz, exponentialHeightFog.w);
}
#	endif

#	if defined(RENDER_DEPTH)
void main(PS_INPUT input)
{
	uint2 temp = uint2(input.Position.xy);
	uint index = ((temp.x << 2) & 12) | (temp.y & 3);

	float depthOffset = 0.5 - DepthOffsets[index];
	float depthModifier = (input.Depth.w * depthOffset) + input.Depth.z - 0.5;

	if (depthModifier < 0) {
		discard;
	}

	float alpha = TexDiffuse.SampleBias(SampDiffuse, input.TexCoord.xy, SharedData::MipBias).w;

	if ((alpha - AlphaTestRefRS) < 0) {
		discard;
	}
}
#	else
// The deferred pass writes no depth: early depth changes nothing drawn.
#		if defined(DEFERRED)
#			define EARLY_DEPTH [earlydepthstencil]
#		else
#			define EARLY_DEPTH
#		endif
EARLY_DEPTH PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;
	if (DCLFTreeViewBits.x & (1u << 7))
		Permutation::ExtraShaderDescriptor |= Permutation::ExtraFlags::InReflection;

#		if defined(EXP_HEIGHT_FOG)
	const bool inReflection = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection) != 0;
#		endif

	float4 baseColor = TexDiffuse.SampleBias(SampDiffuse, input.TexCoord.xy, SharedData::MipBias);
	baseColor.xyz = Color::Albedo(ColorManagement::DiffuseToWorking(baseColor.xyz));

	if ((baseColor.w - AlphaTestRefRS) < 0) {
		discard;
	}

#		if defined(TREE_WIND)
	float3 ddx = ddx_coarse(input.RestWorldPosition);
	float3 ddy = ddy_coarse(input.RestWorldPosition);
#		else
	float3 ddx = ddx_coarse(input.WorldPosition.xyz);
	float3 ddy = ddy_coarse(input.WorldPosition.xyz);
#		endif
	float3 normal = -normalize(cross(ddx, ddy));

	float3 directionalAmbientColor = max(0, Color::Ambient(SharedData::GetAmbient(normal)));
#		if defined(IBL)
	if (SharedData::iblSettings.EnableIBL) {
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal, input.WorldPosition.xyz);
	}
#		endif

#		if defined(DEFERRED)
	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);
	float screenNoise = Random::InterleavedGradientNoise(input.Position.xy, SharedData::FrameCount);

	float dirShadow = 1;

#			if defined(SCREEN_SPACE_SHADOWS)
	dirShadow = lerp(1.0, ScreenSpaceShadows::GetScreenSpaceShadow(input.Position.xyz, screenUV, screenNoise), 0.8);
#			endif

#			if defined(TREE_WIND)
	if (dirShadow != 0.0)
		dirShadow *= ShadowSampling::GetWorldShadow(input.RestWorldPosition, FrameBuffer::CameraPosAdjust.xyz);
#			else
	if (dirShadow != 0.0)
		dirShadow *= ShadowSampling::GetWorldShadow(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
#			endif

	float3 diffuseColor = Color::DirectionalLight(SharedData::DirLightColor.xyz) * dirShadow * 0.5 * Color::BRDFScale;

#			if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		diffuseColor *= ExponentialHeightFog::GetSunlightFogAttenuation(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
	}
#			endif

#			if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		diffuseColor *= PhysSky::SampleDirLightTr(SampShadowMaskSampler);
		diffuseColor *= PhysSky::GetDirlightTransmittance(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz, SampShadowMaskSampler, true);
	}
#			endif

	diffuseColor += directionalAmbientColor;

	psout.Diffuse.xyz = diffuseColor * baseColor.xyz;
	psout.Diffuse.w = 1;

#			if !defined(DEFERRED) && defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		float3 physSkyViewPosition = mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1)).xyz;
		float2 physSkyScreenUV = FrameBuffer::ViewToUV(physSkyViewPosition, true);
		const float3 physSkyViewDir = normalize(input.WorldPosition.xyz);
		if (inReflection)
			psout.Diffuse.xyz = PhysSky::CompositeAerialPerspectiveReflection(psout.Diffuse.xyz, physSkyViewDir, length(input.WorldPosition.xyz), SampColorSampler);
		else
			psout.Diffuse.xyz = PhysSky::CompositeAerialPerspective(psout.Diffuse.xyz, physSkyViewDir, input.Position.xy, physSkyScreenUV, length(input.WorldPosition.xyz), SampColorSampler);
	}
#			endif

#			if defined(EXP_HEIGHT_FOG)
	if (inReflection && SharedData::exponentialHeightFogSettings.enabled) {
		ApplyReflectionExponentialHeightFog(psout.Diffuse.xyz, input.WorldPosition.xyz, input.Position);
	}
#			endif

	psout.MotionVector = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition);

	psout.Normal.xy = GBuffer::EncodeNormal(FrameBuffer::WorldToView(normal, false));
	psout.Normal.zw = 0;

	psout.Albedo = float4(baseColor.xyz, 1);
	psout.Masks = float4(0, 0, 1, 0);
	psout.Masks2 = float4(0, 0, 0, 1);
#		else
#			if defined(TREE_WIND)
	float dirShadow = ShadowSampling::GetWorldShadow(input.RestWorldPosition, FrameBuffer::CameraPosAdjust.xyz);
#			else
	float dirShadow = ShadowSampling::GetWorldShadow(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
#			endif

	float3 diffuseColor = Color::DirectionalLight(SharedData::DirLightColor.xyz) * dirShadow * 0.5 * Color::BRDFScale;

#			if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		diffuseColor *= ExponentialHeightFog::GetSunlightFogAttenuation(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
	}
#			endif

#			if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		diffuseColor *= PhysSky::SampleDirLightTr(SampShadowMaskSampler);
		diffuseColor *= PhysSky::GetDirlightTransmittance(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz, SampShadowMaskSampler, true);
	}
#			endif

	diffuseColor += directionalAmbientColor;

	float3 color = diffuseColor * baseColor.xyz;
#			if defined(EXP_HEIGHT_FOG)
	if (inReflection && SharedData::exponentialHeightFogSettings.enabled) {
		ApplyReflectionExponentialHeightFog(color, input.WorldPosition.xyz, input.Position);
	}
#			endif
	psout.Diffuse = float4(color, 1.0);
#		endif  // DEFERRED

	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
	return psout;
}
#	endif      // RENDER_DEPTH
#endif          // PSHADER
