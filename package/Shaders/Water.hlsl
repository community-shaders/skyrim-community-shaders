// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

// Which build is which: docs/development/shader-rules.md, "Resources".

#if defined(UNDERWATERMASK)

#	if defined(CS_ORG_BINDLESS)
// ISUnderwaterMask (EnginePorts/ImageSpace). The vertex stage pulls the engine's own geometry, and the pixel stage writes 1.
#		define ORG_SHARED_CONSTANTS
#		include "Common/DCLFVertexPull.hlsli"
#		include "Common/OrgEngineConstants.hlsli"
#		include "Common/OrgResources.hlsli"
#		define UNDERWATERMASK_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(UNDERWATERMASK_ORG_RESOURCES(ORG_HANDLE))
UNDERWATERMASK_ORG_RESOURCES(ORG_RESOURCE)
#	endif

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
};

#	ifdef VSHADER

// StageGeometry in EnginePorts/ImageSpace/StartSteps.cpp. Frame is the vertex buffer's view ref, FrameSize and Source the 16-bit index
// buffer's, Padding the vertex stride (low 16 bits) and the first index. The position is the first attribute.
VS_OUTPUT main(uint a_vertexID : SV_VertexID)
{
	const DeviceRef vertices = DeviceRef(PerGeometryAt.FrameSrv, PerGeometryAt.FrameOffset);
	const DeviceRef indices = DeviceRef(PerGeometryAt.FrameSize, PerGeometryAt.Source);
	const uint stride = PerGeometryAt.Padding & 0xFFFF;
	const uint index = DCLFPullIndex16(indices, (PerGeometryAt.Padding >> 16) + a_vertexID);
	const float4 position = asfloat(DeviceLoad(uint4, DeviceRefAdd(vertices, index * stride)));

	VS_OUTPUT vsout;

	float z = min(1, 1e-4 * max(0, position.z - 70000)) * 0.5 + position.z;
	vsout.Position = float4(position.xy, z, 1);

	return vsout;
}
#	endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#	ifdef PSHADER
PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	psout.Color = 1;

	return psout;
}
#	endif

#else

#	if defined(CS_ORG_BINDLESS) && defined(WATER_ORG_SCENE)
// The local map's water, with the water family's latch and its own push block. A top-down map has none of the world features' frame inputs,
// and Linear Lighting is off because no exposure or tonemapping follows.
#		undef LIGHT_LIMIT_FIX
#		undef SKYLIGHTING
#		undef IBL
#		undef DYNAMIC_CUBEMAPS
#		undef CLOUD_SHADOWS
#		undef TERRAIN_SHADOWS
#		undef VOLUMETRIC_SHADOWS
#		undef SCREEN_SPACE_SHADOWS
#		undef WETNESS_EFFECTS
#		undef WATER_EFFECTS
#		undef WATER_PARALLAX
#		undef EXP_HEIGHT_FOG
#		undef PHYSICAL_SKY
#		undef EXTENDED_HORIZON
#		undef ENABLE_LL
#	endif

#	if defined(CS_ORG_BINDLESS)
// DCLF's water family. One latch region holds a draw's engine constants, descriptors, heap indices and geometry. Strict lights (PS b3) and
// the directional shadow record (t98) follow it.
#		define ORG_SHARED_CONSTANTS
#		define ORG_HEADER_RESOURCES
#		define DCLF_PULLED_ROWS
#		define SKYLIGHTING_PROBE_REGISTER t50
#		define SKYLIGHTING_COVERAGE_REGISTER t51
#		include "Common/OrgResources.hlsli"
#		include "Common/PhysicalSkyOrgHandles.hlsli"

// Water::DrawConstants: the engine's constant buffers, in its packoffsets. Matrices are rows, because Load<T> does not keep row_major.
struct WaterOrgDraw
{
	float4 VSTechnique[1];  // VS b0: QPosAdjust
	float4 VSMaterial[6];   // VS b1: VSFogParam, VSFogNearColor, VSFogFarColor, NormalsScroll0, NormalsScroll1, NormalsScale
	float4 VSGeometry[14];  // VS b2: World, PreviousWorld, WorldViewProj (rows), ObjectUV (w 1 with Unified Water), CellTexCoordOffset
	float4 PSTechnique[5];  // PS b0
	float4 PSMaterial[14];  // PS b1
	float4 PSGeometry[22];  // PS b2: TextureProj (its columns), ReflectPlane, ProjData, LightPos[8], LightColor[8]
	uint4 Descriptors;      // vertex, pixel, extra and extra feature descriptors
	uint VertexStride;
	uint FirstIndex;
	uint2 VertexLayout;
	uint4 Textures[3];  // t0-t11 heap indices
	uint4 Samplers[3];  // s0-s11 sampler heap indices
	uint2 VertexAddress;
	uint2 IndexAddress;
	PhysSkyOrgHandles PhysSky;
};

#		if defined(WATER_ORG_SCENE)
#			include "Common/OrgSceneDraw.hlsli"
#			define WATER_ORG_RESOURCES(X)                     \
				X(SHARED, ConstantBuffer, Shared, 0)           \
				X(LATCH, WaterOrgDraw, WaterDraw, 2)           \
				X(EXTERN_LATCH, OrgSceneBones, Bones, 9)       \
				X(EXTERN_LATCH, OrgSceneFrameRows, Frame, 12)  \
				X(UNREAD, Texture2D<float4>, DepthTexture, 17) \
				X(UNREAD_LATCH, DirectionalShadowLightData, DirectionalShadowLight, 98)
#		else
#			define WATER_ORG_RESOURCES(X)                                                         \
				X(SHARED, ConstantBuffer, Shared, 0)                                               \
				X(LATCH, WaterOrgDraw, WaterDraw, 2)                                               \
				X(EXTERN_LATCH, StrictLightDataValues, StrictLightData, 3)                         \
				X(EXTERN, Texture2D<float4>, DepthTexture, 17)                                     \
				X(EXTERN, Texture2D<float2>, SharedShadowMap, 18)                                  \
				X(EXTERN, Texture3D<float4>, ExponentialHeightFogIntegratedLightScattering, 19)    \
				X(EXTERN, Texture3D<float4>, ExponentialHeightFogIntegratedLightScatteringFar, 22) \
				X(EXTERN, TextureCube<float>, CloudShadowsTexture, 25)                             \
				X(EXTERN, TextureCube<float>, CloudSelfShadowTexture, 26)                          \
				X(EXTERN, TextureCube<float3>, EnvReflectionsTexture, 30)                          \
				X(EXTERN, TextureCube<float3>, EnvTexture, 31)                                     \
				X(EXTERN, StructuredBuffer<Light>, lights, 35)                                     \
				X(EXTERN, StructuredBuffer<uint>, lightList, 36)                                   \
				X(EXTERN, StructuredBuffer<LightGrid>, lightGrid, 37)                              \
				X(EXTERN, Texture3D<sh2>, SkylightingProbeArray, 50)                               \
				X(EXTERN, Texture3D<uint>, SkylightingProbeCoverage, 51)                           \
				X(EXTERN, Texture2D<float>, SkylightingZenithDepth, 52)                            \
				X(EXTERN, Texture2D<float2>, ShadowHeightTexture, 60)                              \
				X(EXTERN, Texture2D<float4>, TexPrecipOcclusion, 70)                               \
				X(EXTERN, Texture2D<sh2>, EnvIBLTexture, 76)                                       \
				X(EXTERN, Texture2D<sh2>, SkyIBLTexture, 77)                                       \
				X(EXTERN_LATCH, DirectionalShadowLightData, DirectionalShadowLight, 98)            \
				X(EXTERN, StructuredBuffer<LocalShadowData>, LocalShadows, 102)                    \
				X(EXTERN, Texture2DArray<float>, LocalShadowMaps, 103)
#		endif
ORG_PUSH_BLOCK(WATER_ORG_RESOURCES(ORG_HANDLE))
WATER_ORG_RESOURCES(ORG_RESOURCE)
#		if defined(WATER_ORG_SCENE)
#			define ORG_SCENE_DRAW_NO_BONES
#			include "Common/OrgSceneDrawBindings.hlsli"
#		endif
PHYS_SKY_ORG_HANDLES(WaterDraw.PhysSky)
#	endif

#	include "Common/FrameBuffer.hlsli"
#	include "Common/MotionBlur.hlsli"
#	include "Common/Permutation.hlsli"
#	include "Common/Random.hlsli"
#	include "Common/Shading.hlsli"
#	include "Common/ColorManagement.hlsli"
#	include "Common/BRDF.hlsli"
#	include "Common/LightDisk.hlsli"
#	include "Common/Game.hlsli"

#	define WATER

#	if defined(SPECULAR) || defined(UNDERWATER)
// WADING is undefined in pixel builds (read from the descriptor): `defined(WADING)` there is always false.
#		define WADING_RT
#		if defined(PSHADER)
#			undef WADING
#		endif
#	endif

#	include "Common/SharedData.hlsli"
#	if defined(EXTENDED_HORIZON)
#		include "Common/ExtendedHorizon.hlsli"
#	endif

#	if defined(CS_ORG_BINDLESS)
void WaterOrgPermutation()
{
	Permutation::VertexShaderDescriptor = WaterDraw.Descriptors.x;
	Permutation::PixelShaderDescriptor = WaterDraw.Descriptors.y;
	Permutation::ExtraShaderDescriptor = WaterDraw.Descriptors.z;
	Permutation::ExtraFeatureDescriptor = WaterDraw.Descriptors.w;
}
#	else
// DCLF's water draws (Features/DrawcallLimitFix/Features/Water/Draw), the mask in deferred range 0 and the surface in range 1. The material's
// own values are in PerMaterial, and the frame's part of them (fog, water lighting, SSR) in the water frame row. ObjectUV and
// CellTexCoordOffset are computed here, as Port::EvaluateObject does. The camera comes from FrameBuffer.
// The constants below must match Features/Water/Scene/WaterScene.h and Features/Water/Draw/WaterDraw.h.
#		include "Common/DCLFObjects.hlsli"

// WaterScene::WaterObjectRow.
struct DCLFWaterObject
{
	float4 Plane;  // world space, normal and constant
	uint WaterFlags;
	uint3 Padding;
};

static const uint kDCLFWaterFrameRegister = 59;        // Mirrors WaterScene::kFrameRowRegister
static const uint kDCLFWaterObjectsRegister = 42;      // Mirrors kObjectRowsRegister
static const uint kDCLFWaterFrameRow = 0;              // Mirrors FrameRowEntry::Frame. x is the framebuffer range, y the reflection timer at the render's game time, z 1 in an interior, w 1 with Unified Water
static const uint kDCLFWaterFrameVposOffset = 1;       // Mirrors FrameRowEntry::VposOffset
static const uint kDCLFWaterFrameCameraData = 2;       // Mirrors FrameRowEntry::CameraData
static const uint kDCLFWaterFrameSunDir = 3;           // Mirrors FrameRowEntry::SunDir
static const uint kDCLFWaterFrameSunColor = 4;         // Mirrors FrameRowEntry::SunColor
static const uint kDCLFWaterFrameLighting = 5;         // Mirrors FrameRowEntry::Lighting
static const uint kDCLFWaterFrameFog = 6;              // Mirrors FrameRowEntry::Fog. FogParam.xy, power, clamp
static const uint kDCLFWaterFrameFogNearColor = 7;     // Mirrors FrameRowEntry::FogNearColor
static const uint kDCLFWaterFrameFogFarColor = 8;      // Mirrors FrameRowEntry::FogFarColor
static const uint kDCLFWaterFrameSsr = 9;              // Mirrors FrameRowEntry::Ssr
static const uint kDCLFWaterFrameFlow = 10;            // Mirrors FrameRowEntry::Flow. The flow map's width, height and offsets in cells
static const uint kDCLFWaterFlagVertexColors = 0x100;  // Mirrors Port::kWaterFlagVertexColors
static const uint kDCLFWaterFlagFlowmap = 0x8000;      // Mirrors Port::kWaterFlagFlowmap
// The material reads the global reflection cube, the frame's kREFLECTIONS at GlobalCubeMapTex.
static const uint kDCLFWaterFlagGlobalCube = 0x80000000;  // Mirrors WaterScene::kRowGlobalCube
static const uint kDCLFWaterDescriptorFlowmap = 1u << 9;  // Mirrors Flag::kFlowmap

uint DCLFWaterFrameIndex(uint a_register) { return DCLFFrameRecordWord(kDCLFRecordTextures + 4 * a_register); }

// The object record's word 4 is the water row (WaterScene::kWaterRecordWord) and word 5 its tag.
DCLFWaterObject DCLFWaterObjectOf(uint a_object)
{
	StructuredBuffer<DCLFWaterObject> objects = ResourceDescriptorHeap[DCLFWaterFrameIndex(kDCLFWaterObjectsRegister)];
	return objects[asuint(DCLFObjects[a_object].DCLFTreeParams.x)];
}

float4 DCLFWaterFrameRow(uint a_row)
{
	StructuredBuffer<float4> frame = ResourceDescriptorHeap[DCLFWaterFrameIndex(kDCLFWaterFrameRegister)];
	return frame[a_row];
}

// The placement's World relative to a_eye. The engine's PreviousWorld is this world against the previous eye, not the previous transform.
float4x4 DCLFWaterWorld(uint a_object, float3 a_eye)
{
	const DCLFPlacement placement = DCLFPlacements[a_object];
	return float4x4(placement.World[0] - float4(0, 0, 0, a_eye.x), placement.World[1] - float4(0, 0, 0, a_eye.y), placement.World[2] - float4(0, 0, 0, a_eye.z),
		float4(0, 0, 0, 1));
}

float4 DCLFWaterPosAdjust() { return float4(FrameBuffer::CameraPosAdjust.xyz, DCLFWaterFrameRow(kDCLFWaterFrameRow).x); }

/** As Port::EvaluateObject. The scale is the placement's world scale: Unified Water's tiles hang under a root without a scale of its own. */
void DCLFWaterObjectValues(uint a_object, uint a_descriptor, out float3 a_objectUV, out float4 a_cellTexCoordOffset)
{
	const float4 flow = DCLFWaterFrameRow(kDCLFWaterFrameFlow);
	const float2 size = max(flow.xy, 1.0);
	const DCLFPlacement placement = DCLFPlacements[a_object];
	const uint flags = DCLFWaterObjectOf(a_object).WaterFlags;
	a_objectUV = 0;
	if (flags & kDCLFWaterFlagFlowmap)
		a_objectUV = float3(size, flow.x != 0 ? length(float3(placement.World[0].x, placement.World[1].x, placement.World[2].x)) : 1.0);
	else if (flags & kDCLFWaterFlagVertexColors)
		a_objectUV.x = 1;
	a_cellTexCoordOffset = 0;
	if (a_descriptor & kDCLFWaterDescriptorFlowmap) {
		const float2 cell = floor(float2(placement.World[0].w, placement.World[1].w) / 4096.0);
		a_cellTexCoordOffset = float4(cell.x + flow.z, size.y - (cell.y + flow.w) - 1.0, cell.x, -cell.y);
	}
}

#		if defined(DCLF_PULLED)
// Interior is a frame value, not a pipeline's: the engine sets it for the surface technique alone.
void DCLFWaterPermutation()
{
	Permutation::VertexShaderDescriptor = DCLFPermutationVertexDescriptor();
	Permutation::PixelShaderDescriptor = DCLFPermutationPixelDescriptor();
#			if defined(SPECULAR)
	if (DCLFWaterFrameRow(kDCLFWaterFrameRow).z != 0)
		Permutation::PixelShaderDescriptor |= Permutation::WaterFlags::Interior;
#			endif
	Permutation::ExtraShaderDescriptor = DCLFRowUint(DCLFPipelineRowAddress, kDCLFPermutationBlock + 8);
	Permutation::ExtraFeatureDescriptor = DCLFRowUint(DCLFPipelineRowAddress, kDCLFPermutationBlock + 12);
}

void DCLFPerMaterialStatics();

DeviceRef DCLFWaterSequence(uint a_instance)
{
	const DeviceRef sequence = DCLFDrawSequence(a_instance);
	const uint4 rows = DCLFSequenceRows(sequence);
	DCLFObjectWord = DCLFSequenceObjectWord(sequence);
	DCLFPipelineRowAddress = rows.xy;
	DCLFMaterialRowAddress = rows.zw;
	DCLFPerMaterialStatics();
	DCLFWaterPermutation();
	return sequence;
}
#		endif
#	endif

// Whether Unified Water draws the distant water here: its tiles and the engine's meet at cell edges, so both must blend distance and fog alike.
// UNIFIED_WATER only means the feature is loaded. Vertex-coloured streams keep the engine's distance blending and per-vertex fog.
#	if defined(VC) || !defined(UNIFIED_WATER)
static const bool useUnifiedSurface = false;
#	elif defined(CS_ORG_BINDLESS)
static const bool useUnifiedSurface = WaterDraw.VSGeometry[12].w != 0;
#	else
#		define useUnifiedSurface (DCLFWaterFrameRow(kDCLFWaterFrameRow).w != 0)
#	endif

#	if defined(VSHADER)
struct VS_INPUT
{
#		if defined(SPECULAR) || defined(UNDERWATER) || defined(STENCIL) || defined(SIMPLE)
	float4 Position: POSITION0;
#			if defined(NORMAL_TEXCOORD)
	float2 TexCoord0: TEXCOORD0;
#			endif
#			if defined(VC)
	float4 Color: COLOR0;
#			endif
#		endif

#		if defined(LOD)
	float4 Position: POSITION0;
#			if defined(VC)
	float4 Color: COLOR0;
#			endif
#		endif
};
#	endif

struct VS_OUTPUT
{
#	if defined(SPECULAR) || defined(UNDERWATER)
	float4 HPosition: SV_POSITION0;
	float4 FogParam: COLOR0;
	float4 WPosition: TEXCOORD0;
	float4 TexCoord1: TEXCOORD1;
	float4 TexCoord2: TEXCOORD2;
#		if defined(WADING_RT) || defined(WADING) || (defined(FLOWMAP) && (defined(REFRACTIONS) || defined(BLEND_NORMALS))) || (defined(VERTEX_ALPHA_DEPTH) && defined(VC)) || ((defined(SPECULAR) && NUM_SPECULAR_LIGHTS == 0) && defined(FLOWMAP) /*!defined(NORMAL_TEXCOORD) && !defined(BLEND_NORMALS) && !defined(VC)*/)
	float4 TexCoord3: TEXCOORD3;
#		endif
#		if defined(FLOWMAP)
	nointerpolation float2 TexCoord4: TEXCOORD4;
#		endif
#		if NUM_SPECULAR_LIGHTS == 0
	float4 MPosition: TEXCOORD5;
#		endif
#	endif

#	if defined(SIMPLE)
	float4 HPosition: SV_POSITION0;
	float4 FogParam: COLOR0;
	float4 WPosition: TEXCOORD0;
	float4 TexCoord1: TEXCOORD1;
	float4 TexCoord2: TEXCOORD2;
	float4 MPosition: TEXCOORD5;
#	endif

#	if defined(LOD)
	float4 HPosition: SV_POSITION0;
	float4 FogParam: COLOR0;
	float4 WPosition: TEXCOORD0;
	float4 TexCoord1: TEXCOORD1;
#	endif

#	if defined(STENCIL)
	float4 HPosition: SV_POSITION0;
	float4 WorldPosition: POSITION1;
	float4 PreviousWorldPosition: POSITION2;
#	endif

	float4 NormalsScale: TEXCOORD8;
#	if defined(DCLF_PULLED)
	// The pixel stage reads its sequence by it.
	nointerpolation uint DCLFDrawInstance: TEXCOORD15;
#	endif
};

#	ifdef VSHADER

#		if !defined(WATER_ORG_SCENE)
// DCLF's mask writes the depth that the wading stamps, a second draw of the same tiles, are tested against. Both must place a vertex the same,
// to the bit: far from the origin the matrix product rounds by more than DCLFMaskDepthPush. So both take the product here, and it is precise.
// The engine's WorldViewProj uses the jittered view-projection while TAA jitters (SE 513713).
float4x4 WaterWorldViewProj(float4x4 a_world)
{
	precise float4x4 worldViewProj = mul(FrameBuffer::CameraViewProj, a_world);
	return worldViewProj;
}
#		endif

#		if defined(CS_ORG_BINDLESS)
static float4 QPosAdjust = WaterDraw.VSTechnique[0];
static float4 VSFogParam = WaterDraw.VSMaterial[0];
static float4 VSFogNearColor = WaterDraw.VSMaterial[1];
static float4 VSFogFarColor = WaterDraw.VSMaterial[2];
static float4 NormalsScroll0 = WaterDraw.VSMaterial[3];
static float4 NormalsScroll1 = WaterDraw.VSMaterial[4];
static float4 NormalsScale = WaterDraw.VSMaterial[5];
static float4x4 World = float4x4(WaterDraw.VSGeometry[0], WaterDraw.VSGeometry[1], WaterDraw.VSGeometry[2], WaterDraw.VSGeometry[3]);
static float4x4 PreviousWorld = float4x4(WaterDraw.VSGeometry[4], WaterDraw.VSGeometry[5], WaterDraw.VSGeometry[6], WaterDraw.VSGeometry[7]);
#			if defined(WATER_ORG_SCENE)
// A menu scene has its own camera, which is only in the latch.
static float4x4 WorldViewProj = float4x4(WaterDraw.VSGeometry[8], WaterDraw.VSGeometry[9], WaterDraw.VSGeometry[10], WaterDraw.VSGeometry[11]);
#			else
static float4x4 WorldViewProj = WaterWorldViewProj(World);
#			endif
static float3 ObjectUV = WaterDraw.VSGeometry[12].xyz;
static float4 CellTexCoordOffset = WaterDraw.VSGeometry[13];
#		else
// Must match WaterScenePort.cpp's kVSPlaces.
cbuffer PerMaterial : register(b1)
{
	float4 MaterialNormalsScale : packoffset(c0);
};

static float4 QPosAdjust;
static float4 VSFogParam;
static float4 VSFogNearColor;
static float4 VSFogFarColor;
static float4 NormalsScroll0;
static float4 NormalsScroll1;
static float4 NormalsScale;
static float4x4 World;
static float4x4 PreviousWorld;
static float4x4 WorldViewProj;
static float3 ObjectUV;
static float4 CellTexCoordOffset;

void DCLFWaterVertexStatics()
{
	QPosAdjust = DCLFWaterPosAdjust();
	const float4 fog = DCLFWaterFrameRow(kDCLFWaterFrameFog);
	VSFogParam = float4(fog.xy, 0, 0);
	VSFogNearColor = DCLFWaterFrameRow(kDCLFWaterFrameFogNearColor);
	VSFogFarColor = float4(DCLFWaterFrameRow(kDCLFWaterFrameFogFarColor).xyz, fog.w);
	const DCLFMaterialFrameRow materialFrame = DCLFMaterialFrame();
	NormalsScroll0 = materialFrame.Variables[0];
	NormalsScroll1 = materialFrame.Variables[1];
	NormalsScale = float4(MaterialNormalsScale.xyz, fog.z);
	World = DCLFWaterWorld(DCLFObjectIndex, FrameBuffer::CameraPosAdjust.xyz);
	PreviousWorld = DCLFWaterWorld(DCLFObjectIndex, FrameBuffer::CameraPreviousPosAdjust.xyz);
	WorldViewProj = WaterWorldViewProj(World);
	DCLFWaterObjectValues(DCLFObjectIndex, Permutation::VertexShaderDescriptor, ObjectUV, CellTexCoordOffset);
}
#		endif

#		if defined(EXTENDED_HORIZON) && defined(DCLF_BINDLESS)
/**
 * @brief The depth of Extended Horizon's skirt tiles, which DCLF draws in the other water's pipelines: 12 D24 steps and one slope's bias
 * behind coplanar water, and never past the folded depth. The skirt's tiles have a model radius of 1e9, which tells them apart.
 */
float4 DCLFSkirtDepth(float4 a_clip)
{
	if (DCLFWorldBoundRadius(DCLFObjectIndex) < 1.0e7)
		return a_clip;
	// Depth is affine over the screen for a plane: with a*x + b*y + c*z + d*w = 0 through the clip positions, its slope is -a / c and -b / c.
	const float4 origin = mul(WorldViewProj, float4(0, 0, 0, 1));
	const float4 alongX = mul(WorldViewProj, float4(1, 0, 0, 0));
	const float4 alongY = mul(WorldViewProj, float4(0, 1, 0, 0));
	const float a = determinant(float3x3(origin.yzw, alongX.yzw, alongY.yzw));
	const float b = -determinant(float3x3(origin.xzw, alongX.xzw, alongY.xzw));
	const float c = determinant(float3x3(origin.xyw, alongX.xyw, alongY.xyw));
	const float2 pixel = 2.0 / SharedData::BufferDim.xy;
	const float slope = c != 0 ? max(abs(a) * pixel.x, abs(b) * pixel.y) / abs(c) : 0;
	const float bias = 12.0 / 16777216.0 + min(slope, 1.0);
	a_clip.z = min(a_clip.z * ExtendedHorizon::FoldedDepth + a_clip.w * bias, a_clip.w * ExtendedHorizon::FoldedDepth);
	return a_clip;
}
#		endif

VS_OUTPUT WaterVertex(VS_INPUT input)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;

	vsout.NormalsScale = NormalsScale;

	float4 inputPosition = float4(input.Position.xyz, 1.0);
	float4 worldPos = mul(World, inputPosition);
	// Precise, as WaterWorldViewProj is: the mask and the wading stamps must get the same depth.
	precise float4 worldViewPos = mul(WorldViewProj, inputPosition);

	float heightMult = min((1.0 / 10000.0) * max(worldViewPos.z - 70000, 0), 1);
	precise float depth = heightMult * 0.5 + worldViewPos.z;

	vsout.HPosition.xy = worldViewPos.xy;
	vsout.HPosition.z = depth;
	vsout.HPosition.w = worldViewPos.w;

#		if defined(EXTENDED_HORIZON)
	if (ExtendedHorizon::Enabled())
		vsout.HPosition.z = min(vsout.HPosition.z, vsout.HPosition.w * ExtendedHorizon::FoldedDepth);
#			if defined(DCLF_BINDLESS)
	vsout.HPosition = DCLFSkirtDepth(vsout.HPosition);
#			endif
#		endif

#		if defined(STENCIL)
	vsout.WorldPosition = worldPos;
	vsout.PreviousWorldPosition = mul(PreviousWorld, inputPosition);
#		else

	float fogDistanceFactor = min(VSFogFarColor.w, pow(saturate(length(worldViewPos.xyz) * VSFogParam.y - VSFogParam.x), NormalsScale.w));
	vsout.FogParam.xyz = lerp(ColorManagement::SRGBToWorking(VSFogNearColor.xyz), ColorManagement::SRGBToWorking(VSFogFarColor.xyz), fogDistanceFactor);
	vsout.FogParam.w = fogDistanceFactor;

	vsout.WPosition.xyz = worldPos.xyz;
	vsout.WPosition.w = length(worldPos.xyz);

#			if defined(LOD)
	float4 posAdjust =
		ObjectUV.x ? 0.0 : (QPosAdjust.xyxy + worldPos.xyxy) / NormalsScale.xxyy;

	vsout.TexCoord1.xyzw = NormalsScroll0 + posAdjust;
#			else
#				if !defined(SPECULAR) || (NUM_SPECULAR_LIGHTS == 0)
	vsout.MPosition.xyzw = inputPosition.xyzw;
#				endif

	float2 posAdjust = worldPos.xy + QPosAdjust.xy;

	float2 scrollAdjust1 = posAdjust / NormalsScale.xx;
	float2 scrollAdjust2 = posAdjust / NormalsScale.yy;
	float2 scrollAdjust3 = posAdjust / NormalsScale.zz;

#				if defined(NORMAL_TEXCOORD)
	float2 cellShift = float2(floor(ObjectUV.z * 0.5), floor((ObjectUV.z - 1.0) * 0.5));
	float2 scaledUV = input.TexCoord0.xy * ObjectUV.z - cellShift;
#				endif

#				if !(defined(FLOWMAP) && (defined(REFRACTIONS) || defined(BLEND_NORMALS) || defined(DEPTH) || NUM_SPECULAR_LIGHTS == 0))
#					if defined(NORMAL_TEXCOORD)
	float3 normalsScale = 0.001 * NormalsScale.xyz;
	if (ObjectUV.x) {
		scrollAdjust1 = input.TexCoord0.xy / normalsScale.xx;
		scrollAdjust2 = input.TexCoord0.xy / normalsScale.yy;
		scrollAdjust3 = input.TexCoord0.xy / normalsScale.zz;
	}
#					else
	if (ObjectUV.x) {
		scrollAdjust1 = 0.0;
		scrollAdjust2 = 0.0;
		scrollAdjust3 = 0.0;
	}
#					endif
#				endif

	vsout.TexCoord1 = 0.0;
	vsout.TexCoord2 = 0.0;
#				if defined(WADING_RT)
	vsout.TexCoord3 = 0.0;
#				endif
#				if defined(FLOWMAP)
#					if !(((defined(SPECULAR) || NUM_SPECULAR_LIGHTS == 0) || (defined(UNDERWATER) && defined(REFRACTIONS))) && !defined(NORMAL_TEXCOORD))
#						if defined(BLEND_NORMALS)
	vsout.TexCoord1.xy = NormalsScroll0.xy + scrollAdjust1;
	vsout.TexCoord1.zw = NormalsScroll0.zw + scrollAdjust2;
	vsout.TexCoord2.xy = NormalsScroll1.xy + scrollAdjust3;
#						else
	vsout.TexCoord1.xy = NormalsScroll0.xy + scrollAdjust1;
	vsout.TexCoord1.zw = 0.0;
	vsout.TexCoord2.xy = 0.0;
#						endif
#					endif
#					if !defined(NORMAL_TEXCOORD)
	vsout.TexCoord3 = 0.0;
#					elif defined(WADING)
	float2 wadingUV = (input.TexCoord0.xy - 0.5) * 0.5;
	vsout.TexCoord2.zw = (CellTexCoordOffset.xy + wadingUV) / ObjectUV.xy;
	vsout.TexCoord3.xy = CellTexCoordOffset.zw + wadingUV;
	vsout.TexCoord3.zw = input.TexCoord0.xy;
#					elif (defined(REFRACTIONS) || NUM_SPECULAR_LIGHTS == 0 || defined(BLEND_NORMALS))
	vsout.TexCoord2.zw = (CellTexCoordOffset.xy + scaledUV) / ObjectUV.xy;
	vsout.TexCoord3.xy = CellTexCoordOffset.zw + scaledUV;
	vsout.TexCoord3.zw = scaledUV;
#					endif
	vsout.TexCoord4 = ObjectUV.xy;
#				else
	vsout.TexCoord1.xy = NormalsScroll0.xy + scrollAdjust1;
	vsout.TexCoord1.zw = NormalsScroll0.zw + scrollAdjust2;
	vsout.TexCoord2.xy = NormalsScroll1.xy + scrollAdjust3;
	vsout.TexCoord2.z = worldViewPos.w;
	vsout.TexCoord2.w = 0;
#					if (defined(WADING) || (defined(VERTEX_ALPHA_DEPTH) && defined(VC)))
	vsout.TexCoord3 = 0.0;
#						if (defined(NORMAL_TEXCOORD) && ((!defined(BLEND_NORMALS) && !defined(VERTEX_ALPHA_DEPTH)) || defined(WADING)))
	vsout.TexCoord3.xy = input.TexCoord0;
#						endif
#						if defined(VERTEX_ALPHA_DEPTH) && defined(VC)
	vsout.TexCoord3.z = input.Color.w;
#						endif
#					endif
#				endif
#			endif
#		endif

	return vsout;
}

#		if defined(CS_ORG_BINDLESS)
#			define DCLF_PULLED_VERTICES
#		endif
#		include "Common/DCLFVertexPull.hlsli"

/** The attributes must match the mask the pipelines check the layout against (ShaderPrograms.cpp, VertexAttributesOf). */
VS_INPUT WaterPulledInput(uint a_index, DCLFStream a_first, DCLFStream a_second)
{
	DCLFStreamsAt(a_index, a_first, a_second);
	VS_INPUT input = (VS_INPUT)0;
	input.Position = DCLFPullPosition(a_first, a_second);
#		if (defined(SPECULAR) || defined(UNDERWATER) || defined(STENCIL) || defined(SIMPLE)) && defined(NORMAL_TEXCOORD)
	input.TexCoord0 = DCLFPullHalf2(1, a_first, a_second);
#		endif
#		if defined(VC)
	input.Color = DCLFPullUnorm4(5, 0, a_first, a_second);
#		endif
	return input;
}

#		if defined(CS_ORG_BINDLESS)
VS_OUTPUT main(uint a_vertexID : SV_VertexID)
{
	WaterOrgPermutation();
	DCLFDrawVertexLayout = WaterDraw.VertexLayout;
	const uint index = DCLFPullIndex16(WaterDraw.IndexAddress, WaterDraw.FirstIndex + a_vertexID);
	DCLFStream first = { WaterDraw.VertexAddress, WaterDraw.VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	return WaterVertex(WaterPulledInput(index, first, second));
}
#		elif defined(DCLF_PULLED)
VS_OUTPUT DCLFWaterPulledVertex(uint a_index, uint a_instance)
{
	const DeviceRef sequence = DCLFWaterSequence(a_instance);
	DCLFWaterVertexStatics();
	DCLFDrawVertexLayout = DCLFPipelineVertexLayout();
	const DCLFStream first = DCLFSequenceStream(sequence, 0), second = DCLFSequenceStream(sequence, 1);
	VS_OUTPUT vsout = WaterVertex(WaterPulledInput(a_index, first, second));
	vsout.DCLFDrawInstance = a_instance;
	return vsout;
}

// Keyed on a wave-uniform instance, so the lookups are the draw's, not each lane's.
VS_OUTPUT main(uint a_index : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT)
{
	DCLF_ADD_START_INSTANCE(a_instance);
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	DCLF_FOR_EACH_DRAW(a_instance, vsout = DCLFWaterPulledVertex(a_index, drawInstance));
	return vsout;
}
#		else
// Nothing draws this form, but a family program's stages are built in both.
VS_OUTPUT main(uint a_index : SV_VertexID)
{
	DCLFWaterVertexStatics();
	DCLFDrawVertexLayout = DCLFPushedVertexLayout();
	DCLFStream first, second;
	first.address = DCLFVertexBuffer.xy;
	first.stride = DCLFVertexStride;
	second.address = DCLFStreamBuffer.xy;
	second.stride = DCLFStreamStride;
	return WaterVertex(WaterPulledInput(a_index, first, second));
}
#		endif

#	endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
#	if defined(UNDERWATER) || defined(SIMPLE) || defined(LOD) || defined(SPECULAR)
	float4 Lighting: SV_Target0;
#	endif

#	if defined(STENCIL)
	float4 WaterMask: SV_Target0;
	float2 MotionVector: SV_Target1;
#		if defined(DCLF_BINDLESS)
	// The mask writes depth a little behind the water (DCLFMaskDepthPush). Conservative depth needs centroid positions in DXIL.
	float Depth: SV_Depth;
#		endif
#	endif
};

#	if defined(STENCIL) && defined(DCLF_BINDLESS)
// The SSR ray march reads the mask's depth as each water pixel's start. The mask and surface pipelines land one or two depth steps
// apart on the same water, so the mask goes about four D24 steps farther and the surface passes LESS_EQUAL. SSR's ray thickness is 1e-3.
static const float DCLFMaskDepthPush = 2.5e-7;
#	endif

#	ifdef PSHADER

#		if defined(CS_ORG_BINDLESS)
static SamplerState ReflectionSampler = SamplerDescriptorHeap[WaterDraw.Samplers[0].x];
static SamplerState RefractionSampler = SamplerDescriptorHeap[WaterDraw.Samplers[0].y];
static SamplerState DisplacementSampler = SamplerDescriptorHeap[WaterDraw.Samplers[0].z];
static SamplerState CubeMapSampler = SamplerDescriptorHeap[WaterDraw.Samplers[0].w];
static SamplerState Normals01Sampler = SamplerDescriptorHeap[WaterDraw.Samplers[1].x];
static SamplerState Normals02Sampler = SamplerDescriptorHeap[WaterDraw.Samplers[1].y];
static SamplerState Normals03Sampler = SamplerDescriptorHeap[WaterDraw.Samplers[1].z];
static SamplerState DepthSampler = SamplerDescriptorHeap[WaterDraw.Samplers[1].w];
static SamplerState FlowMapNormalsSampler = SamplerDescriptorHeap[WaterDraw.Samplers[2].y];
static SamplerState SSRReflectionSampler = SamplerDescriptorHeap[WaterDraw.Samplers[2].z];
static SamplerState RawSSRReflectionSampler = SamplerDescriptorHeap[WaterDraw.Samplers[2].w];
#			if defined(PHYSICAL_SKY)
static SamplerState ApSampler = SamplerDescriptorHeap[WaterDraw.PhysSky.Samplers.y];
#			endif

static Texture2D<float4> ReflectionTex = ResourceDescriptorHeap[WaterDraw.Textures[0].x];
static Texture2D<float4> RefractionTex = ResourceDescriptorHeap[WaterDraw.Textures[0].y];
static Texture2D<float4> DisplacementTex = ResourceDescriptorHeap[WaterDraw.Textures[0].z];
static TextureCube<float4> CubeMapTex = ResourceDescriptorHeap[WaterDraw.Textures[0].w];
static Texture2D<float4> Normals01Tex = ResourceDescriptorHeap[WaterDraw.Textures[1].x];
static Texture2D<float4> Normals02Tex = ResourceDescriptorHeap[WaterDraw.Textures[1].y];
static Texture2D<float4> Normals03Tex = ResourceDescriptorHeap[WaterDraw.Textures[1].z];
static Texture2D<float4> DepthTex = ResourceDescriptorHeap[WaterDraw.Textures[1].w];
static StructuredBuffer<uint> FlowMap = ResourceDescriptorHeap[WaterDraw.Textures[2].x];
static Texture2D<float4> FlowMapNormalsTex = ResourceDescriptorHeap[WaterDraw.Textures[2].y];
static Texture2D<float4> SSRReflectionTex = ResourceDescriptorHeap[WaterDraw.Textures[2].z];
static Texture2D<float4> RawSSRReflectionTex = ResourceDescriptorHeap[WaterDraw.Textures[2].w];

static float4 VPOSOffset = WaterDraw.PSTechnique[0];
static float4 PosAdjust = WaterDraw.PSTechnique[1];
static float4 CameraDataWater = WaterDraw.PSTechnique[2];
static float4 SunDir = WaterDraw.PSTechnique[3];
static float4 SunColor = WaterDraw.PSTechnique[4];

static float4 ShallowColor = WaterDraw.PSMaterial[0];
static float4 DeepColor = WaterDraw.PSMaterial[1];
static float4 ReflectionColor = WaterDraw.PSMaterial[2];
static float4 FresnelRI = WaterDraw.PSMaterial[3];
static float4 BlendRadius = WaterDraw.PSMaterial[4];
static float4 VarAmounts = WaterDraw.PSMaterial[5];
static float4 NormalsAmplitude = WaterDraw.PSMaterial[6];
static float4 WaterParams = WaterDraw.PSMaterial[7];
static float4 FogNearColor = WaterDraw.PSMaterial[8];
static float4 FogFarColor = WaterDraw.PSMaterial[9];
static float4 FogParam = WaterDraw.PSMaterial[10];
static float4 DepthControl = WaterDraw.PSMaterial[11];
static float4 SSRParams = WaterDraw.PSMaterial[12];
static float4 SSRParams2 = WaterDraw.PSMaterial[13];

static float4x4 TextureProj = transpose(float4x4(WaterDraw.PSGeometry[0], WaterDraw.PSGeometry[1], WaterDraw.PSGeometry[2], WaterDraw.PSGeometry[3]));
static float4 ReflectPlane[1] = { WaterDraw.PSGeometry[4] };
static float4 ProjData = WaterDraw.PSGeometry[5];
static float4 LightPos[8] = { WaterDraw.PSGeometry[6], WaterDraw.PSGeometry[7], WaterDraw.PSGeometry[8], WaterDraw.PSGeometry[9],
	WaterDraw.PSGeometry[10], WaterDraw.PSGeometry[11], WaterDraw.PSGeometry[12], WaterDraw.PSGeometry[13] };
static float4 LightColor[8] = { WaterDraw.PSGeometry[14], WaterDraw.PSGeometry[15], WaterDraw.PSGeometry[16], WaterDraw.PSGeometry[17],
	WaterDraw.PSGeometry[18], WaterDraw.PSGeometry[19], WaterDraw.PSGeometry[20], WaterDraw.PSGeometry[21] };
#		else
SamplerState ReflectionSampler : register(s0);
SamplerState RefractionSampler : register(s1);
SamplerState CubeMapSampler : register(s3);
SamplerState Normals01Sampler : register(s4);
SamplerState Normals02Sampler : register(s5);
SamplerState Normals03Sampler : register(s6);
SamplerState DepthSampler : register(s7);
SamplerState FlowMapNormalsSampler : register(s9);
SamplerState SSRReflectionSampler : register(s10);
SamplerState RawSSRReflectionSampler : register(s11);
#			if defined(PHYSICAL_SKY)
SamplerState ApSampler : register(s13);
#			endif

// The samplers and t0, t3-t6 and t9 are the material row's. The others are frame textures.
Texture2D<float4> ReflectionTex : register(t0);
Texture2D<float4> RefractionTex : register(t46);
TextureCube<float4> CubeMapTex : register(t3);
Texture2D<float4> Normals01Tex : register(t4);
Texture2D<float4> Normals02Tex : register(t5);
Texture2D<float4> Normals03Tex : register(t6);
Texture2D<float4> DepthTex : register(t48);
StructuredBuffer<uint> FlowMap : register(t49);
Texture2D<float4> FlowMapNormalsTex : register(t9);
Texture2D<float4> SSRReflectionTex : register(t56);
Texture2D<float4> RawSSRReflectionTex : register(t75);
// kREFLECTIONS (WaterDraw.h's kGlobalCubeRegister).
TextureCube<float4> GlobalCubeMapTex : register(t101);

// Must match WaterScenePort.cpp's kPSPlaces.
cbuffer PerMaterial : register(b1)
{
	float4 MaterialShallowColor : packoffset(c0);
	float4 MaterialDeepColor : packoffset(c1);
	float4 MaterialReflectionColor : packoffset(c2);
	float4 MaterialFresnelRI : packoffset(c3);
	float4 BlendRadius : packoffset(c4);
	float4 VarAmounts : packoffset(c5);
	float4 NormalsAmplitude : packoffset(c6);
	float3 WaterParams : packoffset(c7);
	float MaterialFogAmount : packoffset(c7.w);
	float2 MaterialFogDistances : packoffset(c8);
	float4 DepthControl : packoffset(c9);
};

static float4 VPOSOffset;
static float4 PosAdjust;
static float4 CameraDataWater;
static float4 SunDir;
static float4 SunColor;

static float4 ShallowColor;
static float4 DeepColor;
static float4 ReflectionColor;
static float4 FresnelRI;
static float4 FogNearColor;
static float4 FogFarColor;
static float4 FogParam;
static float4 SSRParams;
static float4 SSRParams2;

static float4x4 TextureProj;
static float4 ReflectPlane[1];
static float4 ProjData;
// Reads GlobalCubeMapTex rather than the material's own cube at t3.
static bool UsesGlobalCube;
// Never read: DCLF draws no light technique.
static float4 LightPos[8];
static float4 LightColor[8];

void DCLFWaterPixelStatics()
{
	const uint object = DCLFObjectIndex;
	VPOSOffset = DCLFWaterFrameRow(kDCLFWaterFrameVposOffset);
	PosAdjust = DCLFWaterPosAdjust();
	CameraDataWater = DCLFWaterFrameRow(kDCLFWaterFrameCameraData);
	SunDir = DCLFWaterFrameRow(kDCLFWaterFrameSunDir);
	SunColor = DCLFWaterFrameRow(kDCLFWaterFrameSunColor);

	const float4 lighting = DCLFWaterFrameRow(kDCLFWaterFrameLighting);
	const float4 fog = DCLFWaterFrameRow(kDCLFWaterFrameFog);
	const float4 ssr = DCLFWaterFrameRow(kDCLFWaterFrameSsr);
	ShallowColor = MaterialShallowColor * lighting;
	DeepColor = MaterialDeepColor * lighting;
	// w is the reflection timer.
	ReflectionColor = float4(MaterialReflectionColor.xyz * lighting.xyz, DCLFWaterFrameRow(kDCLFWaterFrameRow).y);
	FresnelRI = float4(MaterialFresnelRI.x, fog.z, MaterialFresnelRI.zw);
	FogNearColor = float4(DCLFWaterFrameRow(kDCLFWaterFrameFogNearColor).xyz, MaterialFogAmount);
	FogFarColor = float4(DCLFWaterFrameRow(kDCLFWaterFrameFogFarColor).xyz, fog.w);
	FogParam = float4(fog.xy, MaterialFogDistances);
	SSRParams = float4(ssr.xy, VPOSOffset.xy);
	SSRParams2 = float4(ssr.z, 0, 0, 0);

	// The engine's TextureProj is the transpose of texture space times world-view-projection, with the world relative to the eye.
	const float4x4 textureSpace = float4x4(0.5, 0, 0, 0.5, 0, 0.5, 0, 0.5, 0, 0, 0.5, 0.5, 0, 0, 0, 1);
	const float3 eye = FrameBuffer::CameraPosAdjust.xyz;
	TextureProj = transpose(mul(textureSpace, mul(FrameBuffer::CameraViewProj, DCLFWaterWorld(object, eye))));
	// w becomes the plane's distance to the eye.
	const float4 plane = DCLFWaterObjectOf(object).Plane;
	ReflectPlane[0] = float4(plane.xyz, dot(plane.xyz, eye) - plane.w);
	UsesGlobalCube = (DCLFWaterObjectOf(object).WaterFlags & kDCLFWaterFlagGlobalCube) != 0;
	ProjData = float4(FrameBuffer::CameraProj[0][0], FrameBuffer::CameraProj[1][1], 0, 0);
}
#		endif

#		define SampColorSampler Normals01Sampler
#		define LinearSampler Normals01Sampler

static const float WATER_F0 = 0.02f;
static const float WATER_SUN_ANGULAR_RADIUS = 0.00465f;

float GetWaterProjectedSolidAngle(float cosAngularRadius)
{
	return max(Math::PI * (1.0f - cosAngularRadius * cosAngularRadius), EPSILON_DIVISION);
}

float GetWaterLightDiskCos()
{
	float cosAngularRadius = cos(WATER_SUN_ANGULAR_RADIUS);
#		if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		cosAngularRadius = cos(SharedData::physSkyData.diskAngularRadius.w);
#		endif
	return cosAngularRadius;
}

/** @brief Physical Sky switches water to a fixed-F0 fresnel and a sun disk highlight; otherwise the water form's values apply. */
bool UsePhysicalWaterReflections()
{
#		if defined(PHYSICAL_SKY)
	return SharedData::physSkyData.enabled != 0;
#		else
	return false;
#		endif
}

float GetWaterFresnel(float cosTheta)
{
	return BRDF::F_Schlick(WATER_F0.xxx, saturate(cosTheta)).x;
}

float GetWaterDirectSpecularScale()
{
	return Color::PBRLightingCompensation * Color::PBRLightingScale;
}

float GetWaterDeltaLightDistributionFromCos(float3 normal, float3 viewDirection, float3 lightDirection, float cosAngularRadius)
{
	float3 V = -viewDirection;
	float3 R = reflect(viewDirection, normal);

	float NdotV = saturate(dot(normal, V));
	float lightMask = step(cosAngularRadius, dot(R, lightDirection));

	return lightMask * GetWaterFresnel(NdotV) / GetWaterProjectedSolidAngle(cosAngularRadius);
}

#		if defined(SKYLIGHTING)
#			include "Common/Skylighting.hlsli"
#		endif

#		if defined(EXP_HEIGHT_FOG)
#			include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		endif

#		if defined(PHYSICAL_SKY)
#			include "Common/PhysicalSky/Common.hlsli"
#		endif

#		if defined(EXTENDED_HORIZON) && (defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG))
#			include "Common/ViewMedium.hlsli"

/**
 * @brief Adds the view medium between where the scene depth puts this water and where it really is.
 *
 * The medium composite after water (ViewAtmosphere/Composite.cs.hlsl) fogs each pixel at the distance its
 * scene depth gives. With Extended Horizon that falls short of the water's true distance in two places: water past
 * the far plane is folded onto it (ExtendedHorizon::FoldedDepth), and on a triangle that crosses the far plane the
 * folded vertices also pull in the interpolated depth of the fragments in front of it. The skirt's tiles are
 * large, so that reaches well inside the far plane. This applies the medium from the stored point out to the
 * water itself; the composite's camera-to-stored part then completes it to the medium at the true distance:
 * (c * Tseg + Lseg) * Tnear + Lnear = c * Tfar + Lfar.
 *
 * @param color Water color before the medium, in scene space
 * @param worldPosition Camera-relative world position of the water
 * @param storedDepth The depth this fragment writes (SV_Position.z), which the composite reads back
 * @param screenUV Screen position of the pixel
 * @return Water color with the medium the stored depth misses applied
 */
float3 ApplyFarWaterMedium(float3 color, float3 worldPosition, float storedDepth, float2 screenUV)
{
	// Where the composite reconstructs this pixel from its stored depth
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(worldPosition, 1));
	float4 stored = mul(FrameBuffer::CameraViewProjInverse, float4(clip.xy / clip.w, storedDepth, 1));
	stored.xyz /= stored.w;

	// Only where the stored point falls measurably short of the water (about 0.2%); everywhere else the two
	// agree to depth rounding
	if (dot(stored.xyz, stored.xyz) * 1.004 >= dot(worldPosition, worldPosition))
		return color;

	const ViewAtmosphere::Medium nearMedium = ViewMedium::SampleHeightMedium(stored.xyz, screenUV, LinearSampler);
	const ViewAtmosphere::Medium farMedium = ViewMedium::SampleHeightMedium(worldPosition, screenUV, LinearSampler);

	// Where the near stretch is opaque the composite hides the water anyway, so skip the division
	const float3 seen = step(1e-4, nearMedium.transmittance);
	const float3 nearT = max(nearMedium.transmittance, 1e-4);
	const float3 segmentT = lerp(1.0, saturate(farMedium.transmittance / nearT), seen);
	const float3 segmentL = seen * max(farMedium.luminance - nearMedium.luminance, 0.0) / nearT;
	return ColorManagement::SceneColor::ScaleAndAddLinear(color, segmentT, segmentL);
}
#		endif

#		include "Common/ShadowSampling.hlsli"

#		if defined(SIMPLE) || defined(UNDERWATER) || defined(LOD) || defined(SPECULAR)
float GetWaterFogFade()
{
#			if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		return ExponentialHeightFog::GetVanillaFogFade(PosAdjust.w);
	}
#			endif
	return PosAdjust.w;
}

#			if defined(FLOWMAP)

/**
 * Structure containing complete flowmap information
 */
struct FlowmapData
{
	float4 color;       // Raw flowmap color (R=flow_x, G=flow_y, B=flow_strength, A=flow_mask)
	float2 flowVector;  // Flow vector (coordinate space depends on source function)
};

static const uint kFlowTileSize = 64;  // Mirrors WorldFlowMap.cpp's kTileSize

/**
 * The world flow map's texel at a_uv (WorldFlowMap.h has the layout). a_cells is the map's size in cells. The buffer is null where no water flows,
 * so that every cell reads as one without a tile.
 */
float4 FlowmapTexel(float2 a_uv, float2 a_cells)
{
	const uint2 cells = uint2(a_cells);
	const uint2 texel = min(uint2(frac(a_uv) * a_cells * kFlowTileSize), cells * kFlowTileSize - 1);
	const uint2 cell = texel / kFlowTileSize, inTile = texel % kFlowTileSize;
	const uint tile = FlowMap[cell.y * cells.x + cell.x];
	if (tile == 0)
		return 0;
	const uint bgra = FlowMap[tile + inTile.y * kFlowTileSize + inTile.x];
	return float4((bgra >> 16) & 0xFF, (bgra >> 8) & 0xFF, bgra & 0xFF, bgra >> 24) / 255.0;
}

/** @brief Scale the flowmap's blue channel applies to the flow UVs, and so to their texture footprint. */
float GetFlowStrength(float4 flowmapColor)
{
	return sqrt(1.01 - flowmapColor.z);
}

/**
 * Gets raw flowmap data before UV-space coordinate transformation
 *
 * @param input Pixel shader input containing texture coordinates
 * @param uvShift UV offset for sampling the flowmap texture
 * @return FlowmapData with raw components:
 *         - color: Raw flowmap texture sample (RG=rotation, B=strength, A=mask)
 *         - flowVector: Base flow vector before any coordinate transformation
 *                      Ready for direct application of rotation matrix for world positioning
 *
 * @details This function provides flowmap data in its original coordinate space, suitable
 *          for world-space positioning effects (like ripple movement). The flowVector has
 *          NOT been transformed for UV-space normal sampling - that transformation is only
 *          applied in GetFlowmapDataUV() which uses transpose for UV coordinate perturbation.
 *
 *          Use this function when you need to apply the rotation matrix directly for
 *          world-space effects without needing to reverse any existing transformations.
 *
 * @see GetFlowmapDataUV() for UV-space normal sampling (applies transpose transformation)
 */
FlowmapData GetFlowmapDataTextureSpace(PS_INPUT input, float2 uvShift)
{
	FlowmapData data;
	data.color = FlowmapTexel(input.TexCoord2.zw + uvShift, input.TexCoord4.xy);
	data.flowVector = (64 * input.TexCoord3.xy) * GetFlowStrength(data.color);
	// NOTE: flowVector is NOT transformed yet - this is the raw vector before rotation matrix
	return data;
}
/**
 * Samples flowmap texture and calculates UV-space flow data for texture sampling
 *
 * @param input Pixel shader input containing texture coordinates and world position data
 * @param uvShift UV offset for sampling the flowmap texture (used for animation/variation)
 * @return FlowmapData Complete flowmap information with UV-space flow vector
 *
 * @details This function:
 *          - Samples the flowmap texture at the specified UV coordinates
 *          - Decodes flow direction from RG channels (remapped from [0,1] to [-1,1])
 *          - Calculates flow strength using the blue channel with sqrt falloff
 *          - Applies transpose rotation matrix to transform flow direction to UV space
 *          - Scales flow vector by world position and strength factors
 *
 * @note Flowmap format:
 *       - Red channel: Flow direction X component (0.5 = no flow, 0/1 = negative/positive flow)
 *       - Green channel: Flow direction Y component (0.5 = no flow, 0/1 = negative/positive flow)
 *       - Blue channel: Flow strength (0 = no flow, 1 = maximum flow)
 *       - Alpha channel: Flow mask/intensity multiplier
 */
FlowmapData GetFlowmapDataUV(PS_INPUT input, float2 uvShift)
{
	FlowmapData data = GetFlowmapDataTextureSpace(input, uvShift);
	float2 flowSinCos = data.color.xy * 2 - 1;
	float2x2 flowRotationMatrix = float2x2(flowSinCos.x, flowSinCos.y, -flowSinCos.y, flowSinCos.x);
	data.flowVector = mul(transpose(flowRotationMatrix), data.flowVector);
	return data;
}
// ----------------------------------------------------------------
// Flowmap Parallax Functions
// ----------------------------------------------------------------

/**
 * Samples height from flowmap texture using the same 4-sample blend as flowmap normals
 * This ensures height transitions match the normal transitions exactly
 *
 * @param input PS_INPUT for flowmap coordinate access
 * @param normalMul The blend weights from the flowmap system (same as used for normals)
 * @param uvShift The UV shift value (1 / (128 * flowmapDimensions))
 * @param mipLevel Mip level for texture sampling
 */
float GetFlowmapHeightBlended(PS_INPUT input, float2 normalMul, float2 uvShift, float mipLevel)
{
	// Sample height using the EXACT same UV computation as GetFlowmapNormal
	// This ensures the height blending matches the normal blending perfectly

	// Sample 0: uvShift, multiplier=9.92, offset=0
	FlowmapData flowData0 = GetFlowmapDataUV(input, uvShift);
	float2 uv0 = 0 + (flowData0.flowVector - float2(9.92 * ((0.001 * ReflectionColor.w) * flowData0.color.w), 0));
	float height0 = FlowMapNormalsTex.SampleLevel(FlowMapNormalsSampler, uv0, mipLevel).w;

	// Sample 1: float2(0, uvShift.y), multiplier=10.64, offset=0.27
	FlowmapData flowData1 = GetFlowmapDataUV(input, float2(0, uvShift.y));
	float2 uv1 = 0.27 + (flowData1.flowVector - float2(10.64 * ((0.001 * ReflectionColor.w) * flowData1.color.w), 0));
	float height1 = FlowMapNormalsTex.SampleLevel(FlowMapNormalsSampler, uv1, mipLevel).w;

	// Sample 2: 0.0.xx, multiplier=8, offset=0
	FlowmapData flowData2 = GetFlowmapDataUV(input, 0.0.xx);
	float2 uv2 = 0 + (flowData2.flowVector - float2(8 * ((0.001 * ReflectionColor.w) * flowData2.color.w), 0));
	float height2 = FlowMapNormalsTex.SampleLevel(FlowMapNormalsSampler, uv2, mipLevel).w;

	// Sample 3: float2(uvShift.x, 0), multiplier=8.48, offset=0.62
	FlowmapData flowData3 = GetFlowmapDataUV(input, float2(uvShift.x, 0));
	float2 uv3 = 0.62 + (flowData3.flowVector - float2(8.48 * ((0.001 * ReflectionColor.w) * flowData3.color.w), 0));
	float height3 = FlowMapNormalsTex.SampleLevel(FlowMapNormalsSampler, uv3, mipLevel).w;

	// Use the EXACT same blending formula as flowmap normals
	float blendedHeight =
		normalMul.y * (normalMul.x * height2 + (1 - normalMul.x) * height3) +
		(1 - normalMul.y) * (normalMul.x * height1 + (1 - normalMul.x) * height0);

	return blendedHeight;
}

// Keep this for compatibility - just forwards to the proper function
float GetFlowmapHeightBarycentric(PS_INPUT input, float2 flowmapDimensions, float2 baseUV, float mipLevel)
{
	// This is now unused - we use GetFlowmapHeightBlended directly
	return FlowMapNormalsTex.SampleLevel(FlowMapNormalsSampler, baseUV, mipLevel).w;
}

/**
 * Computes mip level from continuous (non-flowmapped) UVs.
 * Flow-rotated UVs have discontinuous ddx/ddy and must not be used for LOD.
 */
float GetFlowmapMipLevel(float2 baseUV)
{
	float2 textureDims;
	FlowMapNormalsTex.GetDimensions(textureDims.x, textureDims.y);

	float2 texCoordsPerSize = baseUV * textureDims;
	float2 dxSize = ddx(texCoordsPerSize);
	float2 dySize = ddy(texCoordsPerSize);
	float2 dTexCoords = dxSize * dxSize + dySize * dySize;
	float minTexCoordDelta = max(dTexCoords.x, dTexCoords.y);
	return max(0.5 * log2(minTexCoordDelta), 0);
}

/**
 * Samples height from flowmap texture (riverflow.dds alpha channel)
 * Uses the same UV calculation as GetFlowmapNormal for consistency
 */

/**
 * Generates flowmap-based normal (no parallax - flowmap normals are not parallax-shifted).
 * Mip LOD uses non-flowmapped TexCoord3 derivatives — flow-rotated UVs break hardware/manual
 * mip selection (stuck mip 0 shimmer, or excessive LOD + UV shrink that flattens normals).
 */
float3 GetFlowmapNormal(PS_INPUT input, float2 uvShift, float multiplier, float offset, float2 dx, float2 dy)
{
	FlowmapData flowData = GetFlowmapDataUV(input, uvShift);
	float2 uv = offset + (flowData.flowVector - float2(multiplier * ((0.001 * ReflectionColor.w) * flowData.color.w), 0));

	// Match UV footprint: flowVector scales by this (see GetFlowmapDataTextureSpace)
	float mipScale = exp2(SharedData::MipBias) * GetFlowStrength(flowData.color);

	return float3(FlowMapNormalsTex.SampleGrad(FlowMapNormalsSampler, uv, dx * mipScale, dy * mipScale).xy, flowData.color.z);
}

/**
 * Gets flowmap data with world-space flow vector for positioning effects
 *
 * @param input Pixel shader input containing texture coordinates
 * @param uvShift UV offset for flowmap sampling (used for animation phases)
 * @return FlowmapData Complete flowmap information with world-space flow vector
 *
 * @details This function:
 *          - Samples raw flowmap data (before UV-space transformations)
 *          - Decodes flow direction from flowmap RG channels
 *          - Applies component-wise directional transformation
 *          - Returns complete flowmap data with world-space flow vector
 *
 * @note Use this for effects that need to move with water current (ripples, debris, foam, etc.)
 *       For UV-space normal sampling, use GetFlowmapDataUV() instead
 */
FlowmapData GetFlowmapDataWorldSpace(PS_INPUT input, float2 uvShift)
{
	FlowmapData data = GetFlowmapDataTextureSpace(input, uvShift);
	float2 flowDirection = -(data.color.xy * 2 - 1);    // Decode direction with 180° correction
	data.flowVector = data.flowVector * flowDirection;  // Transform to world space
	return data;
}

/**
 * Converts existing texture-space flowmap data to world-space (avoids duplicate sampling)
 *
 * @param textureSpaceData FlowmapData from GetFlowmapDataTextureSpace()
 * @return FlowmapData Complete flowmap data with world-space flow vector
 *
 * @note Use this overload when you already have texture-space flowmap data to avoid duplicate texture sampling
 */
FlowmapData GetFlowmapDataWorldSpace(FlowmapData textureSpaceData)
{
	FlowmapData data = textureSpaceData;
	float2 flowDirection = -(data.color.xy * 2 - 1);    // Decode direction with 180° correction
	data.flowVector = data.flowVector * flowDirection;  // Transform to world space
	return data;
}
#			endif

#			if defined(LOD)
#				undef WATER_EFFECTS
#				undef WETNESS_EFFECTS
#			endif

#			if defined(WATER_EFFECTS) && !defined(VC)
#				define WATER_PARALLAX
#				include "WaterEffects/WaterParallax.hlsli"
#			endif

#			if defined(DYNAMIC_CUBEMAPS)
#				include "DynamicCubemaps/DynamicCubemaps.hlsli"
#			endif

#			if defined(WETNESS_EFFECTS)
#				include "WetnessEffects/WetnessEffects.hlsli"
#			endif

// Structure to return both normal and ripple/splash color information
struct WaterNormalData
{
	float3 normal;
	float4 rippleInfo;  // xyz = scaled ripple normal (normalized normal * intensity), w = splash effect intensity
};

WaterNormalData GetWaterNormal(PS_INPUT input, float distanceFactor, float normalsDepthFactor, float3 viewDirection, float depth, float wetnessOcclusion)
{
	WaterNormalData result;
	result.rippleInfo = float4(0, 0, 0, 0);

	float3 normalScalesRcp = rcp(input.NormalsScale.xyz);

	float4 normalsAmplitude = NormalsAmplitude;
	if (SharedData::enbSettings.EnableWater) {
		normalsAmplitude *= SharedData::enbSettings.WaterWavesAmplitude;
	}

#			if defined(WATER_PARALLAX)
	float2 parallaxOffset = WaterEffects::GetParallaxOffset(input, normalsAmplitude.xyz, normalScalesRcp);
#			endif

#			if defined(FLOWMAP)
	float2 flowmapDimensions = input.TexCoord4.xy;
	float2 uvShift = 1 / (128 * flowmapDimensions);

	// Compute flowmap parallax and create parallaxed input for normal sampling
	PS_INPUT flowmapInput = input;
	float2 flowmapParallaxOffset = float2(0, 0);
#				if defined(WATER_PARALLAX) && !defined(LOD)
	float parallaxAmount = WaterEffects::GetFlowmapParallaxAmount(input, flowmapDimensions, viewDirection);
	float2 parallaxDir = viewDirection.xy / -viewDirection.z;
	parallaxDir.y = -parallaxDir.y;
	float viewDotUp = -viewDirection.z;
	parallaxDir *= 0.008 * saturate(viewDotUp * 2.0);
	flowmapInput.TexCoord3.xy = input.TexCoord3.xy + parallaxAmount * parallaxDir;
	flowmapParallaxOffset = WaterEffects::GetFlowmapParallaxOffset(input, flowmapDimensions, viewDirection, normalsAmplitude.x, normalScalesRcp);
#				endif

	// Calculate cell blend weights using parallaxed input
	float2 normalMul = 0.5 + -(-0.5 + abs(frac(flowmapInput.TexCoord2.zw * (64 * flowmapDimensions)) * 2 - 1));

	// Same UV scale as flowVector before rotation — shared so all 4 blend samples use matching LOD
	float2 baseUV = 64 * flowmapInput.TexCoord3.xy;
	float2 flowNormalDx = ddx(baseUV);
	float2 flowNormalDy = ddy(baseUV);

	// Sample flowmap normals with parallax applied
	float3 flowmapNormal0 = GetFlowmapNormal(flowmapInput, uvShift, 9.92, 0, flowNormalDx, flowNormalDy);
	float3 flowmapNormal1 = GetFlowmapNormal(flowmapInput, float2(0, uvShift.y), 10.64, 0.27, flowNormalDx, flowNormalDy);
	float3 flowmapNormal2 = GetFlowmapNormal(flowmapInput, 0.0.xx, 8, 0, flowNormalDx, flowNormalDy);
	float3 flowmapNormal3 = GetFlowmapNormal(flowmapInput, float2(uvShift.x, 0), 8.48, 0.62, flowNormalDx, flowNormalDy);

	float2 flowmapNormalWeighted =
		normalMul.y * (normalMul.x * flowmapNormal2.xy + (1 - normalMul.x) * flowmapNormal3.xy) +
		(1 - normalMul.y) *
			(normalMul.x * flowmapNormal1.xy + (1 - normalMul.x) * flowmapNormal0.xy);
	float2 flowmapDenominator = sqrt(normalMul * normalMul + (1 - normalMul) * (1 - normalMul));
	float3 flowmapNormal =
		float3(((-0.5 + flowmapNormalWeighted) / (flowmapDenominator.x * flowmapDenominator.y)) *
				   max(0.4, normalsDepthFactor),
			0);
	flowmapNormal.z =
		sqrt(1 - flowmapNormal.x * flowmapNormal.x - flowmapNormal.y * flowmapNormal.y);
	float2 baseNormalUv = input.TexCoord1.xy;
#				if defined(WATER_PARALLAX)
	// Use flowmap-derived parallax offset for base normals
	baseNormalUv += flowmapParallaxOffset.xy * normalScalesRcp.x;
#				endif
	float3 normals1 = Normals01Tex.SampleBias(Normals01Sampler, baseNormalUv, SharedData::MipBias).xyz * 2.0 + float3(-1, -1, -2);
#			endif  // End of FLOWMAP block

#			if !defined(FLOWMAP)
#				if defined(WATER_PARALLAX)
	float3 normals1 = Normals01Tex.SampleBias(Normals01Sampler, input.TexCoord1.xy + parallaxOffset.xy * normalScalesRcp.x, SharedData::MipBias).xyz * 2.0 + float3(-1, -1, -2);
#				else
	float3 normals1 = Normals01Tex.SampleBias(Normals01Sampler, input.TexCoord1.xy, SharedData::MipBias).xyz * 2.0 + float3(-1, -1, -2);
#				endif
#			endif  // End of !FLOWMAP block
#			if defined(FLOWMAP) && !defined(BLEND_NORMALS)
#				ifdef DISABLE_FLOWMAP_NORMALS
	// FLOWMAP NORMALS DISABLED: Using only base normals (flow system still active for ripples/splashes)
	float3 finalNormal = normalize(normals1 + float3(0, 0, 1));
#				else
	// FLOWMAP NORMALS ENABLED: Blending flow-based normals with base normals
	float3 finalNormal = normalize(lerp(normals1 + float3(0, 0, 1), flowmapNormal, distanceFactor));
#				endif
#			elif !defined(LOD)

#				if defined(WATER_PARALLAX)
	float3 normals2 = Normals02Tex.SampleBias(Normals02Sampler, input.TexCoord1.zw + parallaxOffset.xy * normalScalesRcp.y, SharedData::MipBias).xyz * 2.0 - 1.0;
	float3 normals3 = Normals03Tex.SampleBias(Normals03Sampler, input.TexCoord2.xy + parallaxOffset.xy * normalScalesRcp.z, SharedData::MipBias).xyz * 2.0 - 1.0;
#				else
	float3 normals2 = Normals02Tex.SampleBias(Normals02Sampler, input.TexCoord1.zw, SharedData::MipBias).xyz * 2.0 - 1.0;
	float3 normals3 = Normals03Tex.SampleBias(Normals03Sampler, input.TexCoord2.xy, SharedData::MipBias).xyz * 2.0 - 1.0;
#				endif

	float3 blendedNormal = normalize(float3(0, 0, 1) + normalsAmplitude.x * normals1 +
									 normalsAmplitude.y * normals2 + normalsAmplitude.z * normals3);
#				if defined(UNDERWATER)
	float3 finalNormal = blendedNormal;
#				else
	float3 finalNormal = normalize(lerp(float3(0, 0, 1), blendedNormal, normalsDepthFactor));
#				endif

#				if defined(FLOWMAP)
	float normalBlendFactor =
		normalMul.y * ((1 - normalMul.x) * flowmapNormal3.z + normalMul.x * flowmapNormal2.z) +
		(1 - normalMul.y) * (normalMul.x * flowmapNormal1.z + (1 - normalMul.x) * flowmapNormal0.z);
	finalNormal = normalize(lerp(normals1 + float3(0, 0, 1), normalize(lerp(finalNormal, flowmapNormal, normalBlendFactor)), distanceFactor));
#				endif
#			else
	float3 finalNormal =
		normalize(float3(0, 0, 1) + normalsAmplitude.xxx * normals1);
#			endif

#			if (defined(WADING_RT) || defined(WADING)) && !defined(DCLF_BINDLESS)
#				if defined(WADING_RT)
	const bool isWading = Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Wading;
#				else
	const bool isWading = true;
#				endif
	if (isWading) {
#				if defined(FLOWMAP)
		float2 displacementUv = input.TexCoord3.zw;
#				else
		float2 displacementUv = input.TexCoord3.xy;
#				endif
		float3 displacement = normalize(float3(normalsAmplitude.w * (-0.5 + DisplacementTex.Sample(DisplacementSampler, displacementUv).zw),
			0.04));
		finalNormal = lerp(displacement, finalNormal, displacement.z);
	}
#			endif

#			if defined(WETNESS_EFFECTS)
	// Wetness Effects Debug System:
	// DEBUG_WETNESS_EFFECTS Color Legend:
	// - BRIGHT MAGENTA: Ripples, BRIGHT GREEN: Splashes, CYAN: Both effects
	float4 raindropInfo = float4(0, 0, 1, 0);
	float maxRainDropDistance = SharedData::wetnessEffectsSettings.RaindropFxRange * SharedData::wetnessEffectsSettings.RaindropFxRange * 3;
	float rainDropDistance = dot(input.WPosition.xyz, input.WPosition.xyz);
	float distanceFadeout = saturate((1 - saturate(rainDropDistance / maxRainDropDistance)) * 3);
	if (finalNormal.z > 0 && SharedData::wetnessEffectsSettings.Raining > 0.0f && SharedData::wetnessEffectsSettings.EnableRaindropFx &&
		(rainDropDistance < maxRainDropDistance) && wetnessOcclusion > 0.05) {
		float rippleStrengthModifier = (wetnessOcclusion * wetnessOcclusion) * distanceFadeout;
		float3 rippleWPosition = input.WPosition.xyz + finalNormal * 16;
#				if defined(WATER_PARALLAX)
		rippleWPosition.xy += parallaxOffset;
#				endif
#				if defined(FLOWMAP)
		// Flow-following ripple enhancement: Makes raindrops follow water current
		FlowmapData worldFlowData = GetFlowmapDataWorldSpace(input, float2(0, 0));

		// Calculate flow-aware ripple offset using centralized timing logic
		// Parameters: avgFlowmapMultiplier=9.26 (average of GetWaterNormal flowmap normal multipliers: 9.92, 10.64, 8, 8.48)
		// uvToWorldScale=0.125 (1/8 - relates to 64× texture coordinate scaling factor)
		float2 flowOffset = WetnessEffects::GetFlowAwareRippleOffset(
			worldFlowData.flowVector,
			worldFlowData.color.w,      // Flow strength from flowmap alpha
			0.001 * ReflectionColor.w,  // Reflection timing scale (matches GetFlowmapNormal)
			9.26,                       // Average flowmap normal multiplier
			0.125                       // UV-to-world scale factor (1/8)
		);

		rippleWPosition.xy += flowOffset;
#				endif
		raindropInfo = WetnessEffects::GetRainDrops(rippleWPosition + FrameBuffer::CameraPosAdjust.xyz, SharedData::wetnessEffectsSettings.Time, finalNormal, rippleStrengthModifier);

		// Calculate ripple and splash color intensities
		float rippleIntensity = length(raindropInfo.xy) * rippleStrengthModifier;
		float splashIntensity = raindropInfo.w * distanceFadeout;

		// Store ripple and splash information for color effects
		result.rippleInfo.xyz = raindropInfo.xyz * rippleIntensity;
		result.rippleInfo.w = splashIntensity;
	}
	float3 rippleNormal = normalize(raindropInfo.xyz);
	finalNormal = ReorientNormal(rippleNormal, finalNormal);
#			endif

	result.normal = finalNormal;
	return result;
}

/** @brief The reflection cube: the material's at t3, or the global one. */
float3 SampleReflectionCube(float3 a_direction)
{
#			if defined(DCLF_BINDLESS)
	if (UsesGlobalCube)
		return GlobalCubeMapTex.SampleLevel(CubeMapSampler, a_direction, 0).xyz;
#			endif
	return CubeMapTex.SampleLevel(CubeMapSampler, a_direction, 0).xyz;
}

float3 GetWaterSpecularColor(PS_INPUT input, float3 normal, float3 viewDirection, float distanceFactor, float skylightingSpecular)
{
#			if !defined(DYNAMIC_CUBEMAPS)
	if (!(Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Reflections))
		return ReflectionColor.xyz * VarAmounts.y;
#			endif

	float3 R = reflect(viewDirection, WaterParams.y * normal + float3(0, 0, 1 - WaterParams.y));

#			if defined(DYNAMIC_CUBEMAPS)
	float3 reflectionColor;
	if (SharedData::InInterior) {
		reflectionColor = DynamicCubemaps::EnvTexture.SampleLevel(CubeMapSampler, R, 0).xyz;
	} else {
		float3 workingSpecularIrradiance = 0.0;
		if (skylightingSpecular < 1.0)
			workingSpecularIrradiance = DynamicCubemaps::EnvTexture.SampleLevel(CubeMapSampler, R, 0).xyz;

		float3 workingSpecularIrradianceReflections = 0.0;
		if (skylightingSpecular > 0.0) {
			workingSpecularIrradianceReflections = DynamicCubemaps::EnvReflectionsTexture.SampleLevel(CubeMapSampler, R, 0).xyz;
			if ((Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Reflections) && !SharedData::HideSky) {
				// Only the sky-visible lobe, without the specular floor, fades to the engine cube
				float minVisibility = SharedData::skylightingSettings.MinSpecularVisibility;
				float skyVisibility = minVisibility < 1.0 ? saturate((skylightingSpecular - minVisibility) / (1.0 - minVisibility)) : 1.0;
				float reflectionAmount = saturate(length(input.WPosition.xyz) / 1024.0) * skyVisibility;
				workingSpecularIrradianceReflections = lerp(workingSpecularIrradianceReflections, SampleReflectionCube(R), reflectionAmount);
			}
		}

		reflectionColor = ColorManagement::SceneColor::LerpInLinear(workingSpecularIrradiance, workingSpecularIrradianceReflections, skylightingSpecular);
	}
#			else
	float3 reflectionColor = SampleReflectionCube(R);
#			endif

#			if !defined(LOD) && NUM_SPECULAR_LIGHTS == 0
	float pointingDirection = dot(viewDirection, R) * 0.5 + 0.5;
	float pointingAlignment = dot(reflect(viewDirection, float3(0, 0, 1)), R) * 0.5 + 0.5;
	float ssrAmount = sqrt(min(pointingAlignment, pointingDirection));
	float2 ssrReflectionUv = (input.HPosition.xy * SSRParams.zw) + 0.05 * normal.xy;
	float2 ssrReflectionUvDR = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(ssrReflectionUv);
	float4 ssrReflectionColorBlurred = SSRReflectionTex.Sample(SSRReflectionSampler, ssrReflectionUvDR);
	float4 ssrReflectionColorRaw = RawSSRReflectionTex.Sample(RawSSRReflectionSampler, ssrReflectionUvDR);
	float4 ssrReflectionColor = lerp(ssrReflectionColorBlurred, ssrReflectionColorRaw, ssrAmount * 0.7);
	float3 finalSsrReflectionColor = max(0, PreExposure::Decode(ssrReflectionColor.xyz));
	float ssrFraction = saturate(ssrReflectionColor.w * distanceFactor * ssrAmount);
	reflectionColor = lerp(reflectionColor, finalSsrReflectionColor, ssrFraction);
#			endif

	return reflectionColor;
}

// Effects 11 water: depth over which the surface reaches full opacity at the shore
static const float ShoreFadeDepth = 12.0;

float GetScreenDepthWater(float2 screenPosition)
{
	float depth = DepthTex.Load(float3(screenPosition, 0)).x;
	return (CameraDataWater.w / (-depth * CameraDataWater.z + CameraDataWater.x));
}

float3 GetLdotN(float3 normal)
{
#			if defined(UNDERWATER)
	return 1;
#			else
	if (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior)
		return 1;
	return LightDisk::DiffuseCosine(dot(SunDir.xyz, normal), LightDisk::DirectionalSource());
#			endif
}

float GetFresnelValue(float3 normal, float3 viewDirection)
{
#			if defined(UNDERWATER)
	float3 actualNormal = -normal;
#			else
	float3 actualNormal = normal;
#			endif
	float viewAngle = 1 - saturate(dot(-viewDirection, actualNormal));

	if (SharedData::enbSettings.EnableWater) {
		float fresnelExponent = SharedData::enbSettings.WaterFresnelMultiplier;
		// pow(0, 0) is NaN on GPU
		float fresnelRI = fresnelExponent != 0.0 ? pow(abs(FresnelRI.x), fresnelExponent) : 1.0;
		float fresnel = (1 - fresnelRI) * pow(viewAngle, 5) + fresnelRI;
		fresnel = lerp(SharedData::enbSettings.WaterFresnelMin, SharedData::enbSettings.WaterFresnelMax, fresnel);
		return fresnel * SharedData::enbSettings.WaterReflectionAmount;
	}

	if (UsePhysicalWaterReflections())
		return GetWaterFresnel(dot(-viewDirection, actualNormal));

	return (1 - FresnelRI.x) * pow(viewAngle, 5) + FresnelRI.x;
}

struct DiffuseOutput
{
	float3 refractionColor;
	float3 refractionDiffuseColor;
	float depth;
	float refractionMul;
	float3 refractedViewDirection;
};

DiffuseOutput GetWaterDiffuseColor(PS_INPUT input, float3 normal, float3 viewDirection, inout float4 distanceMul, float refractionsDepthFactor, float fresnel, float3 viewPosition, float depth)
{
#			if defined(REFRACTIONS)
	float4 refractionNormal = mul(transpose(TextureProj), float4((VarAmounts.w * refractionsDepthFactor * normal.xy) + input.MPosition.xy, input.MPosition.z, 1));

	float2 refractionUvRaw = float2(refractionNormal.x, refractionNormal.w - refractionNormal.y) / refractionNormal.ww;
	// Tested before the clamp below, which would turn a NaN coordinate into a bound and hide it.
	bool refractionUvFinite = all(isfinite(refractionUvRaw));
	// Reads past the rendered region would load unwritten texels, so stay half a texel inside it in both targets.
	uint2 refractionDimensions;
	RefractionTex.GetDimensions(refractionDimensions.x, refractionDimensions.y);
	float2 refractionRenderSize = float2(refractionDimensions);
	float2 depthRenderSize = 1.0 / VPOSOffset.xy;
	float2 refractionMinUV = max(0.5 / refractionRenderSize, 0.5 / depthRenderSize);
	float2 refractionMaxUV = min((floor(refractionRenderSize) - 0.5) / refractionRenderSize, (floor(depthRenderSize) - 0.5) / depthRenderSize);
	refractionUvRaw = clamp(refractionUvRaw, refractionMinUV, refractionMaxUV);
	float2 screenPosition = input.HPosition.xy;

	float2 refractionScreenPosition = refractionUvRaw / VPOSOffset.xy;
	float4 refractionWorldPosition = float4(input.WPosition.xyz * depth / viewPosition.z, 0);

#				if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
	float refractionRawDepth = DepthTex.Load(float3(refractionScreenPosition, 0)).x;
	float refractionDepth = GetScreenDepthWater(refractionScreenPosition);
	float refractionDepthMul = length(float3((((VPOSOffset.zw + refractionUvRaw) * 2 - 1)) * refractionDepth / ProjData.xy, refractionDepth));

	float3 refractionDepthAdjustedViewDirection = -viewDirection * refractionDepthMul;
	float refractionViewSurfaceAngle = dot(refractionDepthAdjustedViewDirection, ReflectPlane[0].xyz);

	float refractionPlaneMul = (1 - ReflectPlane[0].w / refractionViewSurfaceAngle);

	float muddiness = SharedData::enbSettings.EnableWater ? SharedData::enbSettings.WaterMuddiness : 1.0;
	float4 refractionDistanceMul = float4(1, muddiness, 1, 1) * refractionPlaneMul * float4(length(refractionDepthAdjustedViewDirection).xx, abs(refractionViewSurfaceAngle).xx) / FogParam.z;
	float4 refractionSamplePosition = mul(FrameBuffer::CameraViewProjInverse, float4((refractionUvRaw * 2 - 1) * float2(1, -1), refractionRawDepth, 1));
	float3 refractionSampleWorldPosition = refractionSamplePosition.xyz / refractionSamplePosition.w;

	// Coordinates, depth, distance and position are committed together from the distorted sample only when
	// it lies behind the water plane and its coordinates and every derived value are finite. Otherwise the
	// undistorted scene colour is used and the caller's depth, distance and position stay, so shading never
	// mixes two pixels' inputs.
	bool refractionSampleValid = refractionUvFinite && refractionPlaneMul >= 0.0 && isfinite(refractionDepth) && isfinite(refractionPlaneMul) &&
	                             all(isfinite(refractionDistanceMul)) && abs(refractionSamplePosition.w) > 1e-6 && all(isfinite(refractionSampleWorldPosition));
	[branch] if (refractionSampleValid)
	{
		depth = refractionDepth;
		distanceMul = saturate(refractionDistanceMul);
		refractionWorldPosition.xyz = refractionSampleWorldPosition;
#					if defined(EXTENDED_HORIZON)
		if (ExtendedHorizon::Enabled() && refractionRawDepth >= ExtendedHorizon::EmptyDepthThreshold)
			distanceMul = 1.0.xxxx;
#					endif
	}
	else
	{
		refractionUvRaw = input.HPosition.xy * VPOSOffset.xy + VPOSOffset.zw;
	}
#				endif

	// Clamped again: the in-front-of-water fallback above replaces refractionUvRaw
	float2 refractionUV = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(clamp(refractionUvRaw, refractionMinUV, refractionMaxUV));
	float3 refractionColor = PreExposure::Decode(RefractionTex.Sample(RefractionSampler, refractionUV).xyz);

#				if defined(UNDERWATER)
	float refractionMul = 0;
#				else
	float refractionMul = 1 - pow(saturate((-distanceMul.x * FogParam.z + FogParam.z) / FogParam.w), FogNearColor.w);
#				endif

	float3 refractionDiffuseColor;

	if (SharedData::enbSettings.EnableWater) {
		float3 shallowColor = ShallowColor.xyz;
		float maxValue = max(shallowColor.x, max(shallowColor.y, shallowColor.z));
		if (maxValue > 0.0)
			shallowColor /= maxValue;
		else
			shallowColor = 1.0;

		// Tinted refraction only reads near the surface; deeper water fades to the flat shallow color
		shallowColor = lerp(shallowColor.xyz * refractionColor, ShallowColor.xyz, lerp(SharedData::enbSettings.WaterMuddiness, 1.0, refractionMul));
		refractionDiffuseColor = lerp(shallowColor.xyz, DeepColor.xyz, distanceMul.y);
	} else {
		refractionDiffuseColor = lerp(ShallowColor.xyz, DeepColor.xyz, distanceMul.y);
	}

	DiffuseOutput output;
	output.refractionColor = refractionColor;
	output.refractionDiffuseColor = refractionDiffuseColor;
	output.depth = depth;
	output.refractionMul = refractionMul;
	// The refracted position can coincide with the surface (no valid sample, or a contact point); normalize would return NaN
	float3 refractedDelta = refractionWorldPosition.xyz - input.WPosition.xyz;
	output.refractedViewDirection = all(isfinite(refractedDelta)) && dot(refractedDelta, refractedDelta) > 1e-6 ? normalize(refractedDelta) : viewDirection;
	return output;
#			else
	DiffuseOutput output;
	output.refractionColor = lerp(ShallowColor.xyz, DeepColor.xyz, fresnel) * GetLdotN(normal);
	output.refractionDiffuseColor = output.refractionColor;
	output.depth = 1;
	output.refractionMul = 1;
	output.refractedViewDirection = viewDirection;
	return output;
#			endif
}

float3 GetSunColor(float3 normal, float3 viewDirection, float3 worldPosition)
{
#			if defined(UNDERWATER)
	return 0.0.xxx;
#			else
	if (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior)
		return 0.0.xxx;

	float lightDistribution;
	if (UsePhysicalWaterReflections()) {
		lightDistribution = GetWaterDeltaLightDistributionFromCos(normal, viewDirection, SunDir.xyz, GetWaterLightDiskCos()) * GetWaterDirectSpecularScale();
	} else {
		float3 reflectionDirection = reflect(viewDirection, normal);
		lightDistribution = VarAmounts.x > 0 ? exp2(VarAmounts.x * log2(saturate(dot(reflectionDirection, SunDir.xyz)))) : 1.0;
	}

	float3 sunColor = Color::DirectionalLight(ColorManagement::SRGBToWorking(SunColor.xyz)) * SunDir.w * (1.0 - exp(-DeepColor.w));
#				if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		sunColor *= PhysSky::SampleTr(normalize(reflect(viewDirection, normal)), DepthSampler);
		sunColor *= PhysSky::GetDirlightTransmittance(worldPosition + FrameBuffer::CameraPosAdjust.xyz, DepthSampler, true);
	}
#				endif

#				if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		sunColor *= ExponentialHeightFog::GetSunlightFogAttenuation(worldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
	}
#				endif
	return lightDistribution * sunColor;
#			endif
}
#		endif

#		if defined(LIGHT_LIMIT_FIX)
#			include "LightLimitFix/LightLimitFix.hlsli"
#		endif

#		if defined(IBL)
#			include "IBL/IBL.hlsli"
#		endif

PS_OUTPUT WaterPixel(PS_INPUT input)
{
	PS_OUTPUT psout;

	float2 screenPosition = input.HPosition.xy;

#		if defined(SIMPLE) || defined(UNDERWATER) || defined(LOD) || defined(SPECULAR)
	float3 viewDirection = normalize(input.WPosition.xyz);

	float distanceFactor = saturate(lerp(FrameBuffer::FrameParams.w, 1, (length(input.WPosition.xyz) - 8192) / (WaterParams.x - 8192)));
	float4 distanceMul = saturate(lerp(VarAmounts.z, 1, -(distanceFactor - 1))).xxxx;
	float distanceBlendFactor = useUnifiedSurface ? 1.0 : distanceFactor;

	bool isSpecular = false;

	float depth = 0;

#			if defined(DEPTH)
#				if defined(VERTEX_ALPHA_DEPTH)
#					if defined(VC)
	distanceMul = saturate(input.TexCoord3.z);
#					endif
#				else
	distanceMul = 0;

	depth = GetScreenDepthWater(screenPosition);
	float2 depthOffset =
		input.HPosition.xy * VPOSOffset.xy + VPOSOffset.zw;
	float depthMul = length(float3((depthOffset * 2 - 1) * depth / ProjData.xy, depth));
	float3 depthAdjustedViewDirection = -viewDirection * depthMul;
	float viewSurfaceAngle = dot(depthAdjustedViewDirection, ReflectPlane[0].xyz);

	float planeMul = (1 - ReflectPlane[0].w / viewSurfaceAngle);
	distanceMul = saturate(
		planeMul * float4(length(depthAdjustedViewDirection).xx, abs(viewSurfaceAngle).xx) /
		FogParam.z);

#					if defined(EXTENDED_HORIZON)
	if (ExtendedHorizon::Enabled() && DepthTex.Load(float3(screenPosition, 0)).x >= ExtendedHorizon::EmptyDepthThreshold)
		distanceMul = 1.0.xxxx;
#					endif
#				endif
#			endif

#			if defined(UNDERWATER)
	float4 depthControl = float4(0, 1, 1, 0);
#			elif defined(LOD)
	float4 depthControl = float4(1, 0, 0, 1);
#			elif defined(SPECULAR) && (NUM_SPECULAR_LIGHTS != 0)
	float4 depthControl = float4(0, 0, 1, 0);
#			else
	float4 depthControl = DepthControl * (distanceMul - 1) + 1;
#			endif
	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);
	const bool inWorld = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);

#			if defined(SKYLIGHTING)
	float wetnessOcclusion = 1.0;

	float3 positionMSSkylight = input.WPosition.xyz;

	sh2 skylightingSH = Skylighting::Sample(positionMSSkylight, float3(0, 0, 1));
	float skylighting = SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1));

	float skylightingDiffuse = Skylighting::EvaluateDiffuse(skylightingSH, float3(0, 0, 1), Skylighting::GetFadeOutFactor(input.WPosition.xyz));

	wetnessOcclusion = inWorld ? pow(saturate(skylighting), 2) : 0;
#			endif

#			if defined(SKYLIGHTING)
	WaterNormalData waterData = GetWaterNormal(input, distanceBlendFactor, depthControl.z, viewDirection, depth, wetnessOcclusion);
#			else
	WaterNormalData waterData = GetWaterNormal(input, distanceBlendFactor, depthControl.z, viewDirection, depth, inWorld);
#			endif

	float3 normal = waterData.normal;

#			if defined(SKYLIGHTING)
	sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(normal, -viewDirection, 0.0);
	float skylightingSpecular = Skylighting::EvaluateSpecular(skylightingSH, specularLobe, Skylighting::GetFadeOutFactor(input.WPosition.xyz));
#			endif

	float fresnel = GetFresnelValue(normal, viewDirection);

#			if defined(SPECULAR) && (NUM_SPECULAR_LIGHTS != 0)
	float3 finalColor = 0.0.xxx;

#				if !defined(LIGHT_LIMIT_FIX)
	[unroll] for (int lightIndex = 0; lightIndex < NUM_SPECULAR_LIGHTS; ++lightIndex)
	{
		float3 lightVector = LightPos[lightIndex].xyz - (PosAdjust.xyz + input.WPosition.xyz);
		float3 lightDirection = normalize(normalize(lightVector) - viewDirection);
		float lightFade = saturate(length(lightVector) / LightPos[lightIndex].w);
		float lightColorMul = (1 - lightFade * lightFade);
#					if defined(ENABLE_LL)
		lightColorMul = pow(lightColorMul, TransferFunctions::GAME_GAMMA);
#					endif
		float LdotN = saturate(dot(lightDirection, normal));
		float3 lightColor = (Color::PointLight(LightColor[lightIndex].xyz) * (FresnelRI.z > 0.0 ? pow(LdotN, FresnelRI.z) : 1.0)) * lightColorMul;
		finalColor += lightColor;
	}
#				endif

	finalColor *= fresnel;
#				if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override specular color with debug visualization
	float3 debugColor = WetnessEffects::GetDebugWetnessColorSpecular(waterData.rippleInfo, 2.5, 4.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#				endif

	isSpecular = true;
#			else

#				if defined(SKYLIGHTING)
	float3 specularColor = GetWaterSpecularColor(input, normal, viewDirection, distanceBlendFactor, skylightingSpecular);
#				else
	float3 specularColor = GetWaterSpecularColor(input, normal, viewDirection, distanceBlendFactor, 1.0);
#				endif

	DiffuseOutput diffuseOutput = GetWaterDiffuseColor(input, normal, viewDirection, distanceMul, depthControl.y, fresnel, viewPosition, depth);

	float surfaceShadow;
	float dirShadow = ShadowSampling::Get3DFilteredShadow(input.WPosition.xyz, diffuseOutput.refractedViewDirection, input.HPosition.xy, surfaceShadow);

	float3 dirColor;
	float3 ambientColor;
	ShadowSampling::ExtractLighting(diffuseOutput.refractionDiffuseColor, input.WPosition.xyz, dirColor, ambientColor);

	dirColor *= dirShadow;

#				if defined(SKYLIGHTING)
	ambientColor = ColorManagement::SceneColor::ScaleByLinear(ambientColor, skylightingDiffuse);
#				endif

	diffuseOutput.refractionDiffuseColor = dirColor + ambientColor;

#				if !defined(UNDERWATER)
	if (SharedData::enbSettings.EnableWater) {
		const float2 lightDisk = LightDisk::DirectionalSource();
		const float normalScatter = LightDisk::WrappedCosine(dot(normal.xyz, SharedData::DirLightDirection.xyz), 1.0, 0.5, lightDisk);
		const float viewScatter = LightDisk::WrappedCosine(dot(viewDirection.xyz, SharedData::DirLightDirection.xyz), 1.0, 0.5, lightDisk);
		float3 dirScatter = normalScatter * viewScatter * ShadowSampling::GetDirectionalLighting();
		diffuseOutput.refractionDiffuseColor += DeepColor.xyz * dirScatter * surfaceShadow * SharedData::enbSettings.WaterSunLightingMultiplier;
	}
#				endif

	float3 diffuseColor = lerp(diffuseOutput.refractionColor, diffuseOutput.refractionDiffuseColor, diffuseOutput.refractionMul);

	depthControl = DepthControl * (distanceMul - 1) + 1;

	float3 specularLighting = 0;

#				if defined(LIGHT_LIMIT_FIX)
	uint lightCount = 0;

	uint clusterIndex = 0;
	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
		[loop] for (uint i = 0; i < lightCount; i++)
		{
			uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
			LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];
			// Water has no engine shadow mask, so only shadow casters with a cached local shadow can light it.
			const bool localShadow = light.lightFlags & LightLimitFix::LightFlags::LocalShadow;
			if (LightLimitFix::IsLightIgnored(light) || (light.lightFlags & LightLimitFix::LightFlags::NoWater) || ((light.lightFlags & LightLimitFix::LightFlags::ShadowCaster) && !localShadow)) {
				continue;
			}

			float3 lightDirection = light.positionWS.xyz - input.WPosition.xyz;
			float lightDist = length(lightDirection);

			float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);

			float3 normalizedLightDirection = normalize(lightDirection);

			float3 H = normalize(normalizedLightDirection - viewDirection);
			float HdotN = saturate(dot(H, normal));

			float3 lightColor = Color::PointLight(light.color.xyz) * (FresnelRI.z > 0.0 ? pow(HdotN, FresnelRI.z) : 1.0) * light.fade * intensityMultiplier;

			// Water lights only with its narrow specular lobe, which a lamp's reflection fills on a few pixels: the local
			// shadow (a filtered cube map lookup) is only read where the lobe adds something.
			[branch] if (localShadow && max(lightColor.x, max(lightColor.y, lightColor.z)) > 1e-4)
				lightColor *= LightLimitFix::GetLocalShadowWithLightFade(DepthSampler, light.localShadowIndex, input.WPosition.xyz, FrameBuffer::CameraPosAdjust.xyz, normalizedLightDirection, false, Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount));

			specularLighting += lightColor;
		}
	}
	specularColor += specularLighting * 3;
#				endif

#				if defined(UNDERWATER)
	float3 finalSpecularColor = lerp(ShallowColor.xyz, specularColor, 0.5);
	float3 finalColor = saturate(1 - length(input.WPosition.xyz) * 0.002) * ((1 - fresnel) * (diffuseColor - finalSpecularColor)) + finalSpecularColor;
	// Add ripple and splash color effects for underwater
#					if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override water color with debug visualization (darker for underwater)
	float3 debugColor = WetnessEffects::GetDebugWetnessColorUnderwater(waterData.rippleInfo, 1.5, 2.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#					endif
#				else

	float3 sunColor = GetSunColor(normal, viewDirection, input.WPosition.xyz) * surfaceShadow;

	// Reflection and sun weights. On refracting water vanilla fades both with refractionMul, which only
	// reaches 1 once the water is deep enough to fog, so shallow water lost its reflections.
	float surfaceMul = diffuseOutput.refractionMul;
	float sunMul = depthControl.w;
	bool shoreFadedSurface = false;

	if (SharedData::enbSettings.EnableWater) {
		sunColor *= SharedData::enbSettings.WaterSunSpecularMultiplier;
#					if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH) && defined(REFRACTIONS)
		// distanceMul.w is the water depth below the surface over FogParam.z, saturated
		surfaceMul = saturate(distanceMul.w * FogParam.z / max(min(ShoreFadeDepth, FogParam.z), 1e-4));
		sunMul = max(sunMul, surfaceMul);
		shoreFadedSurface = true;
#					endif
	}

#					if defined(VC)
	float specularFraction = lerp(1, fresnel * surfaceMul, distanceBlendFactor);
	float3 finalColorPreFog = lerp(diffuseColor, specularColor, specularFraction) + sunColor * sunMul;

#						if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		const float3 waterViewDir = normalize(input.WPosition.xyz);
		const float waterDist = length(input.WPosition.xyz);
		const float4 apSample = PhysSky::SampleAp(waterViewDir, input.HPosition.xy, waterDist, ApSampler);
		finalColorPreFog = finalColorPreFog * apSample.w + apSample.xyz;
		if (!SharedData::PostWaterComposite)
			finalColorPreFog = PhysSky::CompositeVolumetricClouds(finalColorPreFog, input.HPosition.xy);
	}
#						endif

	if (!SharedData::PostWaterComposite) {
		float fogDistanceFactor = input.FogParam.w;
		float3 fogColor = input.FogParam.xyz;
		if (useUnifiedSurface) {
			fogDistanceFactor = min(FogFarColor.w, pow(saturate(length(input.WPosition.xyz) * FogParam.y - FogParam.x), FresnelRI.y));
			fogColor = lerp(ColorManagement::SRGBToWorking(FogNearColor.xyz), ColorManagement::SRGBToWorking(FogFarColor.xyz), fogDistanceFactor);
		}

#						if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, input.WPosition.xyz);
		}
#						endif
#						if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled) {
			float4 exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFog(input.WPosition.xyz, FrameBuffer::CameraPosAdjust.xyz, fogColor, float4(input.HPosition.xy, input.HPosition.z, 1));
			if (ExponentialHeightFog::ShouldDisableVanillaFog()) {
				fogColor = exponentialHeightFog.xyz;
				fogColor *= GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, fogColor, exponentialHeightFog.w);
			} else {
				fogColor *= GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, fogColor, fogDistanceFactor);
				float3 expFogColor = exponentialHeightFog.xyz * GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, expFogColor, exponentialHeightFog.w);
			}
		} else {
			fogColor *= GetWaterFogFade();
			finalColorPreFog = lerp(finalColorPreFog, fogColor, fogDistanceFactor);
		}
#						else
		fogColor *= GetWaterFogFade();
		finalColorPreFog = lerp(finalColorPreFog, fogColor, fogDistanceFactor);
#						endif
	}

	float3 finalColor = finalColorPreFog;

#						if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override water color with debug visualization
	float3 debugColor = WetnessEffects::GetDebugWetnessColorStandard(waterData.rippleInfo, 2.0, 3.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#						endif

#					else
	float specularFraction = lerp(1, fresnel, distanceBlendFactor);
	float waterOpacity = diffuseOutput.refractionMul;
	float3 finalColorPreFog;
	if (shoreFadedSurface) {
		// Reflection takes its share first; the rest splits between the water color and the see-through refraction.
		// The sun is a reflection too, so it fades in with the surface instead of rimming see-through water.
		// Divided by the opacity because the composite below lerps from the refraction by it; the floor keeps that
		// continuous and moves at most 0.1% of the weight off the refraction.
		float reflectionWeight = specularFraction * surfaceMul;
		waterOpacity = max(lerp(diffuseOutput.refractionMul, 1.0, reflectionWeight), 1e-3);
		finalColorPreFog = (diffuseOutput.refractionDiffuseColor * (diffuseOutput.refractionMul * (1.0 - reflectionWeight)) + specularColor * reflectionWeight + sunColor * (sunMul * surfaceMul)) / waterOpacity;
	} else {
		finalColorPreFog = lerp(diffuseOutput.refractionDiffuseColor, specularColor, specularFraction) + sunColor * depthControl.w;
	}

#						if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		const float3 waterViewDir = normalize(input.WPosition.xyz);
		const float waterDist = length(input.WPosition.xyz);
		const float4 apSample = PhysSky::SampleAp(waterViewDir, input.HPosition.xy, waterDist, ApSampler);
		finalColorPreFog = finalColorPreFog * apSample.w + apSample.xyz;
		if (!SharedData::PostWaterComposite)
			finalColorPreFog = PhysSky::CompositeVolumetricClouds(finalColorPreFog, input.HPosition.xy);
	}
#						endif

	if (!SharedData::PostWaterComposite) {
		float fogDistanceFactor = input.FogParam.w;
		float3 preFogColor = input.FogParam.xyz;
		if (useUnifiedSurface) {
			fogDistanceFactor = min(FogFarColor.w, pow(saturate(length(input.WPosition.xyz) * FogParam.y - FogParam.x), FresnelRI.y));
			preFogColor = lerp(ColorManagement::SRGBToWorking(FogNearColor.xyz), ColorManagement::SRGBToWorking(FogFarColor.xyz), fogDistanceFactor);
		}

#						if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			preFogColor = ImageBasedLighting::GetFogIBLColor(preFogColor, input.WPosition.xyz);
		}
#						endif
#						if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled) {
			float4 exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFog(input.WPosition.xyz, FrameBuffer::CameraPosAdjust.xyz, preFogColor, float4(input.HPosition.xy, input.HPosition.z, 1));
			if (ExponentialHeightFog::ShouldDisableVanillaFog()) {
				preFogColor = exponentialHeightFog.xyz;
				preFogColor *= GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, preFogColor, exponentialHeightFog.w);
			} else {
				preFogColor *= GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, preFogColor, fogDistanceFactor);
				float3 expFogColor = exponentialHeightFog.xyz * GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, expFogColor, exponentialHeightFog.w);
			}
		} else {
			preFogColor *= GetWaterFogFade();
			finalColorPreFog = lerp(finalColorPreFog, preFogColor, fogDistanceFactor);
		}
#						else
		preFogColor *= GetWaterFogFade();

		finalColorPreFog = lerp(finalColorPreFog, preFogColor, fogDistanceFactor);
#						endif
	}

	float3 refractionColor = diffuseOutput.refractionColor;

	if (!SharedData::PostWaterComposite) {
		float fogFactor = min(FogParam.w, pow(saturate(-diffuseOutput.depth * FogParam.y - FogParam.x), FogParam.z));
		float3 fogColor = lerp(ColorManagement::SRGBToWorking(FogNearColor.xyz), ColorManagement::SRGBToWorking(FogFarColor.xyz), fogFactor);
#						if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled && ExponentialHeightFog::ShouldDisableVanillaFog()) {
			fogFactor = 0;
		}
#						endif
#						if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, input.WPosition.xyz);
		}
#						endif
		refractionColor = lerp(refractionColor, fogColor, fogFactor);
	}

	float3 finalColor = lerp(refractionColor, finalColorPreFog, waterOpacity);
#						if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override water color with debug visualization
	float3 debugColor = WetnessEffects::GetDebugWetnessColorStandard(waterData.rippleInfo, 2.0, 3.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#						endif
#					endif

#					if defined(EXTENDED_HORIZON) && (defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG))
	if (ExtendedHorizon::Enabled() && SharedData::PostWaterComposite && inWorld && !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection))
		finalColor = ApplyFarWaterMedium(finalColor, input.WPosition.xyz, input.HPosition.z, screenUV);
#					endif

#				endif
#			endif
	psout.Lighting = float4(PreExposure::EncodeScene(finalColor), isSpecular);
#		endif

#		if defined(STENCIL)
	float3 viewDirection = normalize(input.WorldPosition.xyz);
	float3 normal =
		normalize(cross(ddx_coarse(input.WorldPosition.xyz), ddy_coarse(input.WorldPosition.xyz)));
	float VdotN = dot(viewDirection, normal);
	psout.WaterMask = float4(0, 0, VdotN, 0);

	psout.MotionVector = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition);
#			if defined(DCLF_BINDLESS)
	psout.Depth = min(input.HPosition.z + DCLFMaskDepthPush, 1.0);
#				if defined(EXTENDED_HORIZON)
	// Folded far water must not read as open sky to the passes between the mask and the surface.
	if (ExtendedHorizon::Enabled())
		psout.Depth = min(psout.Depth, ExtendedHorizon::SkyDepthThreshold - 1.0 / 16777216.0);
#				endif
#			endif
#		endif

	return psout;
}

#		if defined(CS_ORG_BINDLESS)
PS_OUTPUT main(PS_INPUT input)
{
	WaterOrgPermutation();
	return WaterPixel(input);
}
#		else
// The surface drops no fragment and exports no depth. Without the attribute, AMD's driver takes the bindless stage for one that writes
// memory, tests it late and shades every hidden water pixel. The mask keeps the late test.
PS_OUTPUT DCLFWaterPixel(PS_INPUT input, uint a_instance)
{
#			if defined(DCLF_PULLED)
	DCLFWaterSequence(a_instance);
#			endif
#			if !defined(STENCIL)
	DCLFWaterPixelStatics();
#			endif
	return WaterPixel(input);
}

#			if !defined(STENCIL)
[earlydepthstencil]
#			endif
	PS_OUTPUT main(PS_INPUT input) {
#			if !defined(DCLF_PULLED)
		return DCLFWaterPixel(input, 0);
#			elif defined(DCLF_UNKEYED_DRAWS)
	return DCLFWaterPixel(input, input.DCLFDrawInstance);
#			else
	PS_OUTPUT psout = (PS_OUTPUT)0;
	DCLF_FOR_EACH_DRAW(input.DCLFDrawInstance, psout = DCLFWaterPixel(input, drawInstance));
	return psout;
#			endif
	}
#		endif

#	endif

#endif
