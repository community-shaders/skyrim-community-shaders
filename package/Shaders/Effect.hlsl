// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

// Which build is which: docs/development/shader-rules.md, "Resources".

#if defined(CS_ORG_BINDLESS)
// DCLF's menu scenes family draws it for menu models and mist, and its sky family for the sky-object effects. One latch region holds a draw's
// engine constants, permutation block, heap indices and geometry. EFFECT_ORG_OBJECT_ROWS: a world membrane, which reads the object's own
// placement row and palettes, so both land on the same depth. EFFECT_ORG_HOLES: the holes a membrane's block-out texture cuts into its host.
#	define EFFECT_ORG
#	undef LIGHT_LIMIT_FIX
#	undef SKYLIGHTING
#	undef IBL
#	undef DYNAMIC_CUBEMAPS
#	undef CLOUD_SHADOWS
#	undef TERRAIN_SHADOWS
#	undef VOLUMETRIC_SHADOWS
#	undef SCREEN_SPACE_SHADOWS
#	undef EXP_HEIGHT_FOG
#	undef PHYSICAL_SKY
#	undef WETNESS_EFFECTS
#	undef CS_HAIR
#	undef CS_SKIN
#	define ORG_SHARED_CONSTANTS
#	define ORG_HEADER_RESOURCES
#	define ORG_LATCHED_BONES
#	define ORG_LATCHED_PERMUTATION EffectDraw
#	include "Common/OrgResources.hlsli"

// EffectSceneConstants in Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h.
struct EffectOrgDraw
{
	float4 VSTechnique[3];  // VS b0: FogParam, FogNearColor, FogFarColor
	float4 VSMaterial[3];   // VS b1: TexcoordOffset, SoftMateralVSParams, FalloffData
#	if defined(EFFECT_ORG_OBJECT_ROWS)
	// In place of VS b2's World and PreviousWorld (EffectObjectRows in MenuScenes.h).
	uint4 ObjectRows;      // the placements' and the palettes' heap indices, the object's slot, its palette's rows
	uint4 ObjectPalettes;  // this frame's palette's first row, the previous frame's, then the EFFECT_ORG_FOG bits
	float4 ObjectPad[4];
	float4 VSGeometry[9];  // VS b2 from c6: MatProj, EyePosition (c12, not read), PosAdjust, TexcoordOffsetMembrane
#		define EFFECT_ORG_VS_GEOMETRY(a_row) EffectDraw.VSGeometry[(a_row) - 6]
// Which fog this shader leaves out, because the pixel gets it elsewhere.
#		define EFFECT_ORG_FOG_NO_VANILLA 1  // Mirrors EffectObjectRows::Fog::kNoVanilla. ISSAOComposite's, while PostWaterComposite is off
#		define EFFECT_ORG_FOG_NO_MEDIUM 2   // Mirrors EffectObjectRows::Fog::kNoMedium. The view medium's, while PostWaterComposite is on
#	else
	float4 VSGeometry[15];  // VS b2: World, PreviousWorld, MatProj, EyePosition (c12), PosAdjust, TexcoordOffsetMembrane
#		define EFFECT_ORG_VS_GEOMETRY(a_row) EffectDraw.VSGeometry[a_row]
#	endif
	float4 PSTechnique[2];  // PS b0: CameraDataEffect, VPOSOffset and FilteringParam, not read
	float4 PSMaterial[3];   // PS b1: BaseColor, BaseColorScale, LightingInfluence
	float4 PSGeometry[12];  // PS b2
	uint4 Descriptors;      // vertex, pixel, extra and extra feature descriptors
	float EffectRadius;
	uint BaseTextureIsWorking;
	uint RenderToUI;
	float AlphaTestRefRS;  // b11
	uint VertexStride;
	uint FirstIndex;
	uint NullTexture;
	uint PositionsOffset;  // a dynamic shape's positions (float4 a vertex), from this draw's constants, modulo 2^32
	uint4 Textures[2];     // t0-t7 heap indices
	uint4 Samplers[2];     // s0-s7 sampler heap indices
	uint2 VertexAddress;
	uint2 IndexAddress;
	uint2 VertexLayout;
	uint2 Pad1;
};
// A TEXCOORD_INDEX draw's indexed texture coordinates (b11, 128 rows) follow its EffectOrgDraw (752 bytes), then the particle rows.
#	define EFFECT_ORG_INDEXED_TEXCOORDS 752
#	define EFFECT_ORG_PARTICLE_ROWS (EFFECT_ORG_INDEXED_TEXCOORDS + 128 * 16)

#	include "Common/OrgSceneDraw.hlsli"

#	define EFFECT_ORG_RESOURCES(X)                    \
		X(SHARED, ConstantBuffer, Shared, 0)           \
		X(LATCH, EffectOrgDraw, EffectDraw, 2)         \
		X(EXTERN_LATCH, OrgSceneBones, Bones, 9)       \
		X(EXTERN_LATCH, OrgSceneFrameRows, Frame, 12)  \
		X(UNREAD, Texture2D<float4>, DepthTexture, 17) \
		X(UNREAD_LATCH, DirectionalShadowLightData, DirectionalShadowLight, 98)
ORG_PUSH_BLOCK(EFFECT_ORG_RESOURCES(ORG_HANDLE))
EFFECT_ORG_RESOURCES(ORG_RESOURCE)

#	include "Common/OrgSceneDrawBindings.hlsli"

#	if defined(EFFECT_ORG_OBJECT_ROWS)
#		include "Common/DCLFPlacement.hlsli"
static StructuredBuffer<DCLFPlacement> DCLFPlacements = ResourceDescriptorHeap[EffectDraw.ObjectRows.x];
static StructuredBuffer<float4> DCLFPalettes = ResourceDescriptorHeap[EffectDraw.ObjectRows.y];
static const uint DCLFObjectIndex = EffectDraw.ObjectRows.z;
#		define SKINNED_OBJECT_PALETTES
#	endif

#	define DCLF_PULLED_VERTICES
#	include "Common/DCLFVertexPull.hlsli"
#	undef DCLF_PULLED_VERTICES
#endif

#include "Common/ColorManagement.hlsli"
#include "Common/DCLFObjects.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Skinned.hlsli"
#define EFFECT

#if defined(SOFT) && defined(NORMALS) && defined(TEXTURE) && defined(FALLOFF) && defined(VC) && \
	!defined(LIGHTING) && !defined(PARTICLES) && !defined(STRIP_PARTICLES) &&                   \
	!defined(BLOOD) && !defined(MEMBRANE) && !defined(ADDBLEND) && !defined(MULTBLEND) &&       \
	!defined(MULTBLEND_DECAL) && !defined(ALPHA_TEST) && !defined(DEFERRED) && !defined(SKINNED)
#	define IS_VOLUMETRIC_FOG
#endif

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#if defined(DCLF_PULLED)
void DCLFPerMaterialStatics();
void DCLFPerGeometryStatics();

// A plain draw has no push data. Set before anything reads the rows' blocks (PulledSource.cpp).
void DCLFDrawStatics(DeviceRef a_sequence)
{
	const uint4 rows = DCLFSequenceRows(a_sequence);
	DCLFObjectWord = DCLFSequenceObjectWord(a_sequence);
	DCLFPipelineRowAddress = rows.xy;
	DCLFMaterialRowAddress = rows.zw;
	DCLFPerMaterialStatics();
	DCLFPerGeometryStatics();
	Permutation::VertexShaderDescriptor = DCLFPermutationVertexDescriptor();
	Permutation::PixelShaderDescriptor = DCLFPermutationPixelDescriptor();
	Permutation::ExtraShaderDescriptor = DCLFRowUint(DCLFPipelineRowAddress, kDCLFPermutationBlock + 8);
	Permutation::ExtraFeatureDescriptor = DCLFRowUint(DCLFPipelineRowAddress, kDCLFPermutationBlock + 12);
}
#endif

#if defined(DCLF_BINDLESS) && (defined(PARTICLES) || defined(STRIP_PARTICLES))
// Particle quads and strip ribbons are pulled from the system's block of the frame's palettes (ParticleSnapshots.h) by the vertex's index
// in the renderer's quad index list.
#	define DCLF_PARTICLE_PULL
#endif

#if defined(VSHADER)
struct VS_INPUT
{
	float4 Position: POSITION0;
#	if defined(TEXCOORD)
#		if defined(STRIP_PARTICLES)
	float3
#		else
	float2
#		endif
		TexCoord0: TEXCOORD0;
#	endif
#	if defined(NORMALS) || defined(MOTIONVECTORS_NORMALS)
	float4 Normal: NORMAL0;
#	endif
#	if defined(BINORMAL_TANGENT)
	float4 Bitangent: BINORMAL0;
#	endif
#	if defined(VC)
	float4 Color: COLOR0;
#	endif
#	if defined(SKINNED)
	float4 BoneWeights: BLENDWEIGHT0;
	float4 BoneIndices: BLENDINDICES0;
#	endif
};
#endif

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float4 TexCoord0: TEXCOORD0;
	float4 WorldPosition: POSITION1;
#if defined(VC)
	float4 Color: COLOR0;
#endif
#if !defined(MOTIONVECTORS_NORMALS)
	float4 FogParam: COLOR1;
#endif
#if defined(MOTIONVECTORS_NORMALS) && defined(MEMBRANE) && !defined(SKINNED) && defined(NORMALS)
	float3 ScreenSpaceNormal: TEXCOORD1;
#elif (defined(MEMBRANE) && (defined(SKINNED) || defined(NORMALS))) || (defined(PROJECTED_UV) && defined(NORMALS))
	float3 TBN0: TEXCOORD1;
#endif
#if defined(MEMBRANE) && (defined(SKINNED) || defined(NORMALS))
	float FogAlpha: TEXCOORD5;
#endif
#if (defined(MEMBRANE) && defined(SKINNED) && !defined(NORMALS)) || (defined(PROJECTED_UV) && defined(NORMALS) && !defined(MEMBRANE))
	float3 TBN1: TEXCOORD2;
#endif
#if (defined(MEMBRANE) && defined(SKINNED) && !defined(NORMALS))
	float3 TBN2: TEXCOORD3;
#endif
#if defined(MEMBRANE)
	float4 ViewVector: TEXCOORD4;
#endif
#if defined(LIGHTING)
	float3 MSPosition: TEXCOORD6;
#endif
#if !(defined(MEMBRANE) && (defined(SKINNED) || defined(NORMALS)))
	float FogAlpha: TEXCOORD5;
#endif
#if defined(MOTIONVECTORS_NORMALS)
#	if !defined(LIGHTING) && !(defined(MEMBRANE) && defined(SKINNED)) && !(defined(MEMBRANE) && !defined(SKINNED) && defined(NORMALS))
	float3 ScreenSpaceNormal: TEXCOORD7;
#	endif
	float4 PreviousWorldPosition: POSITION2;
#	if (defined(LIGHTING) || (defined(MEMBRANE) && defined(SKINNED))) && !(defined(MEMBRANE) && defined(NORMALS))
	float3 ScreenSpaceNormal: TEXCOORD7;
#	endif
#endif
#if defined(DCLF_PULLED)
	// The pixel stage reads its sequence by it.
	nointerpolation uint DCLFDrawInstance: TEXCOORD15;
#endif
};

#ifdef VSHADER
#	if defined(EFFECT_ORG)
static row_major float4x4 ScreenProj = FrameBuffer::CameraView;
static row_major float4x4 ViewProj = FrameBuffer::CameraViewProj;
static float3 BonesPivot = FrameBuffer::CameraPosAdjust.xyz;
static float3 PreviousBonesPivot = FrameBuffer::CameraPreviousPosAdjust.xyz;
static float4 FogParam = EffectDraw.VSTechnique[0];
static float4 FogNearColor = EffectDraw.VSTechnique[1];
static float4 FogFarColor = EffectDraw.VSTechnique[2];
static float4 TexcoordOffset = EffectDraw.VSMaterial[0];
static float4 SoftMateralVSParams = EffectDraw.VSMaterial[1];
static float4 FalloffData = EffectDraw.VSMaterial[2];
#		if !defined(EFFECT_ORG_OBJECT_ROWS)
static row_major float3x4 World = float3x4(EffectDraw.VSGeometry[0], EffectDraw.VSGeometry[1], EffectDraw.VSGeometry[2]);
static row_major float3x4 PreviousWorld = float3x4(EffectDraw.VSGeometry[3], EffectDraw.VSGeometry[4], EffectDraw.VSGeometry[5]);
static float4 EyePosition = EffectDraw.VSGeometry[12];
#		endif
static float4 MatProj[3] = { EFFECT_ORG_VS_GEOMETRY(6), EFFECT_ORG_VS_GEOMETRY(7), EFFECT_ORG_VS_GEOMETRY(8) };
static float4 PosAdjust = EFFECT_ORG_VS_GEOMETRY(13);
static float4 TexcoordOffsetMembrane = EFFECT_ORG_VS_GEOMETRY(14);
// b11. A static array indexed per vertex would live in scratch memory on AMD, so the latch is read directly.
float4 EffectIndexedTexCoord(uint a_index)
{
	return asfloat(OrgLatch_EffectDraw.Load4(OrgOffset_EffectDraw + EFFECT_ORG_INDEXED_TEXCOORDS + min(a_index, 127u) * 16));
}
#	else
#		if !defined(__spirv__)
// DXIL refuses two blocks at one register, and FrameBuffer's PerFrame is b12 too. DCLF's D3D12 builds read both as VS b12.
cbuffer VS_PerFrame : register(b12, space1)
#		else
cbuffer VS_PerFrame : register(b12)
#		endif
{
	row_major float4x4 ScreenProj : packoffset(c0);
	row_major float4x4 ViewProj : packoffset(c8);
	// The skinning pivot, and the eye that placement rows are made relative to.
	float3 BonesPivot : packoffset(c40);
	float3 PreviousBonesPivot : packoffset(c41);
};

// The effect's fog is the frame's (Lighting.hlsl, DCLFFrameFog).
cbuffer DCLFFrameFog : register(b13)
{
	float4 FogParam : packoffset(c0);
	float4 FogNearColor : packoffset(c1);
	float4 FogFarColor : packoffset(c2);
	// The ProjectedUV projection (row vectors) of Lighting.hlsl's DCLFTextureProjOf.
	row_major float4x4 DCLFExtrasProjection : packoffset(c4);
};

cbuffer PerMaterial : register(b1)
{
	float4 SoftMateralVSParams : packoffset(c1);
};

cbuffer PerGeometry : register(b2)
{
	float4 EyePosition : packoffset(c12);
	float4 PosAdjust : packoffset(c13);
	float4 TexcoordOffsetMembrane : packoffset(c14);
}

#		if !defined(DCLF_PARTICLE_PULL)
cbuffer IndexedTexcoordBuffer : register(b11)
{
	float4 IndexedTexCoord[128] : packoffset(c0);
}

float4 EffectIndexedTexCoord(uint a_index)
{
	return IndexedTexCoord[a_index];
}
#		endif  // !DCLF_PARTICLE_PULL
#	endif      // EFFECT_ORG

#	if defined(DCLF_BINDLESS) || defined(EFFECT_ORG_OBJECT_ROWS)
// Placement rows are absolute.
float3x4 DCLFEyeRelative(float3x4 a_world, float3 a_eye)
{
	return float3x4(a_world[0] - float4(0, 0, 0, a_eye.x), a_world[1] - float4(0, 0, 0, a_eye.y), a_world[2] - float4(0, 0, 0, a_eye.z));
}
float3x4 DCLFPlacementWorld(bool a_previous)
{
	const DCLFPlacement placement = DCLFPlacements[DCLFObjectIndex];
	return a_previous ? float3x4(placement.PreviousWorld[0], placement.PreviousWorld[1], placement.PreviousWorld[2]) :
	                    float3x4(placement.World[0], placement.World[1], placement.World[2]);
}
float3x4 DCLFEffectWorld(bool a_previous) { return DCLFEyeRelative(DCLFPlacementWorld(a_previous), a_previous ? PreviousBonesPivot : BonesPivot); }
#		if defined(DCLF_PULLED)
static precise float3x4 World;
static precise float3x4 PreviousWorld;
void DCLFVertexObjectStatics()
{
	World = DCLFEffectWorld(false);
	PreviousWorld = DCLFEffectWorld(true);
}
#		else
static precise float3x4 World = DCLFEffectWorld(false);
static precise float3x4 PreviousWorld = DCLFEffectWorld(true);
#		endif
#		if defined(EFFECT_ORG_OBJECT_ROWS)
// The eye in the object's model space.
static float4 EyePosition = float4(mul(-float3(World[0].w, World[1].w, World[2].w), (float3x3)World) / max(dot(World[0].xyz, World[0].xyz), 1e-12), 0);
#		endif
#	endif  // DCLF_BINDLESS || EFFECT_ORG_OBJECT_ROWS

#	if defined(PROJECTED_UV)
#		if defined(DCLF_BINDLESS)
// The engine reads these rows past the end of a plain shape's data. This uses a Lighting draw's projection instead: aligned to the world,
// one texture coordinate a unit, row 2 up.
float3 EffectProjectionRow(uint a_row)
{
	const float3 axis = float3(DCLFExtrasProjection[0][a_row], DCLFExtrasProjection[1][a_row], DCLFExtrasProjection[2][a_row]);
	return mul(axis, (float3x3)World);
}
#		else
float3 EffectProjectionRow(uint a_row) { return MatProj[a_row].xyz; }
#		endif
float GetProjectedU(float3 worldPosition, float4 texCoordOffset)
{
	float projUvTmp = min(abs(worldPosition.x), abs(worldPosition.y)) *
	                  (1 / max(abs(worldPosition.x), abs(worldPosition.y)));
	float projUvTmpSqr = projUvTmp * projUvTmp;
	float projUvTmp2 =
		projUvTmpSqr *
			(projUvTmpSqr *
					(projUvTmpSqr * (projUvTmpSqr * 0.0208350997 + -0.0851330012) + 0.180141002) +
				-0.330299497) +
		0.999866009;
	float projUvTmp5;
	if (abs(worldPosition.x) > abs(worldPosition.y)) {
		projUvTmp5 = projUvTmp * projUvTmp2 * -2 + Math::HALF_PI;
	} else {
		projUvTmp5 = 0;
	}
	float projUvTmp6 = projUvTmp * projUvTmp2 + projUvTmp5;
	float projUvTmp7;
	if (worldPosition.y < -worldPosition.y) {
		projUvTmp7 = -Math::PI;
	} else {
		projUvTmp7 = 0;
	}
	float projUvTmp4 = projUvTmp6 + projUvTmp7;
	float minCoord = min(worldPosition.x, worldPosition.y);
	float maxCoord = max(worldPosition.x, worldPosition.y);
	if (minCoord < -minCoord && maxCoord >= -maxCoord) {
		projUvTmp4 = -projUvTmp4;
	}
	return abs(0.318309158 * projUvTmp4) * texCoordOffset.w + texCoordOffset.y;
}

float GetProjectedV(float3 worldPosition)
{
	return (-PosAdjust.x + (PosAdjust.z + worldPosition.z)) / PosAdjust.y;
}
#	endif

#	if defined(PARTICLES) || defined(STRIP_PARTICLES)
#		if defined(EFFECT_ORG)
float4 ParticleRow(uint a_row) { return asfloat(OrgLatch_EffectDraw.Load4(OrgOffset_EffectDraw + EFFECT_ORG_PARTICLE_ROWS + a_row * 16)); }
#		else
float4 ParticleRow(uint a_row) { return DCLFPalettes[a_row]; }
#		endif

#		if defined(STRIP_PARTICLES)
// Five rows a strip point (ParticleSnapshots.h, kRowsPerStripPoint) and two quads a point: the first ribbon's, then the second's, with the
// diagonal of the engine's triangle strip. Quads left over are folded to a point.
VS_INPUT ParticleInput(uint a_block, uint a_vertex)
{
	VS_INPUT input = (VS_INPUT)0;
	const uint quad = a_vertex >> 2, corner = a_vertex & 3;
	const uint2 strip = asuint(ParticleRow(a_block + (quad >> 1) * 5 + 4).zw);  // its first point and their count
	const uint segments = max(strip.y, 1u) - 1u;
	const uint at = quad - strip.x * 2;
	[branch] if (at < segments * 2)
	{
		const uint ribbon = at >= segments ? 1 : 0;
		const uint side = corner < 2 ? 1 : 0;
		const uint row = a_block + (strip.x + at - ribbon * segments + (corner == 1 || corner == 2 ? 1 : 0)) * 5;
		input.Position = float4(ParticleRow(row + ribbon * 2 + side).xyz, 0);
#			if defined(TEXCOORD)
		input.TexCoord0 = float3(ParticleRow(row + 1).w, ParticleRow(row + 4)[side], 0);
#			endif
#			if defined(NORMALS) || defined(MOTIONVECTORS_NORMALS)
		const uint packedNormal = asuint(ParticleRow(row + 2 + ribbon).w);
		const float2 map = max(float2(int2(packedNormal << 16, packedNormal) >> 16) / 32767.0, -1.0);
		float3 normal = float3(map, 1.0 - abs(map.x) - abs(map.y));
		const float fold = saturate(-normal.z);
		normal.xy += float2(normal.x >= 0 ? -fold : fold, normal.y >= 0 ? -fold : fold);
		input.Normal = float4(normalize(normal) * 0.5 + 0.5, 0);
#			endif
#			if defined(VC)
		input.Color = DCLFUnorm4(asuint(ParticleRow(row).w));
#			endif
	}
	return input;
}
#		else
// A particle's five rows (ParticleSnapshots::Expand, back to front): four corners, then the subtexture rect. A corner is its position
// relative to the model bound's centre and its packed colour, red lowest (AE 77463).
VS_INPUT ParticleInput(uint a_block, uint a_vertex)
{
	VS_INPUT input = (VS_INPUT)0;
	const uint corner = a_vertex & 3, row = a_block + (a_vertex >> 2) * 5;
	const float4 vertex = ParticleRow(row + corner);
	input.Position = float4(vertex.xyz, 0);
#			if defined(TEXCOORD)
	const float4 rect = ParticleRow(row + 4);
	const float2 corners = float2(corner == 1 || corner == 2 ? 1.0 : 0.0, corner < 2 ? 1.0 : 0.0);
	input.TexCoord0 = float2(rect.y * corners.x + rect.x, rect.w * corners.y + rect.z);
#			endif
#			if defined(VC)
	input.Color = DCLFUnorm4(asuint(vertex.w));
#			endif
	return input;
}
#		endif
#	endif

// main pulls the vertex and shades it here.
VS_OUTPUT DCLFShade(VS_INPUT input)
{
	VS_OUTPUT vsout;
	precise float4 inputPosition = float4(input.Position.xyz, 1.0);

	precise row_major float4x4 world4x4 = float4x4(World[0], World[1], World[2], float4(0, 0, 0, 1));
	precise float3x3 world3x3 =
		transpose(float3x3(transpose(World)[0], transpose(World)[1], transpose(World)[2]));

#	if defined(SKY_OBJECT)
	float4x4 viewProj = float4x4(ViewProj[0], ViewProj[1], ViewProj[3], ViewProj[3]);
#	else
	row_major float4x4 viewProj = ViewProj;
#	endif

#	if defined(SKINNED)
	precise int4 actualIndices = 765.01.xxxx * input.BoneIndices.xyzw;
#		if defined(MOTIONVECTORS_NORMALS)
#			if defined(DCLF_BINDLESS)
	float3x4 previousBoneTransformMatrix =
		Skinned::GetBoneTransformMatrixBindless(DCLFObjects[DCLFObjectIndex].DCLFPreviousBoneOffset, DCLFObjects[DCLFObjectIndex].DCLFBoneRows, actualIndices, PreviousBonesPivot, input.BoneWeights);
#			elif defined(EFFECT_ORG_OBJECT_ROWS)
	float3x4 previousBoneTransformMatrix =
		Skinned::GetBoneTransformMatrixBindless(EffectDraw.ObjectPalettes.y, EffectDraw.ObjectRows.w, actualIndices, PreviousBonesPivot, input.BoneWeights);
#			else
	float3x4 previousBoneTransformMatrix =
		Skinned::GetBoneTransformMatrix(PreviousBones, actualIndices, PreviousBonesPivot, input.BoneWeights);
#			endif  // DCLF_BINDLESS
	precise float4 previousWorldPosition =
		float4(mul(inputPosition, transpose(previousBoneTransformMatrix)), 1);
#		endif
#		if defined(DCLF_BINDLESS)
	float3x4 boneTransformMatrix =
		Skinned::GetBoneTransformMatrixBindless(DCLFObjects[DCLFObjectIndex].DCLFBoneOffset, DCLFObjects[DCLFObjectIndex].DCLFBoneRows, actualIndices, BonesPivot, input.BoneWeights);
#		elif defined(EFFECT_ORG_OBJECT_ROWS)
	float3x4 boneTransformMatrix =
		Skinned::GetBoneTransformMatrixBindless(EffectDraw.ObjectPalettes.x, EffectDraw.ObjectRows.w, actualIndices, BonesPivot, input.BoneWeights);
#		else
	float3x4 boneTransformMatrix =
		Skinned::GetBoneTransformMatrix(Bones, actualIndices, BonesPivot, input.BoneWeights);
#		endif  // DCLF_BINDLESS
	precise float4 worldPosition = float4(mul(inputPosition, transpose(boneTransformMatrix)), 1);
	float4 viewPos = mul(viewProj, worldPosition);
#	else
	precise float4 worldPosition = float4(mul(World, inputPosition), 1);
	precise float4 previousWorldPosition = float4(mul(PreviousWorld, inputPosition), 1);
	precise row_major float4x4 modelView = mul(viewProj, world4x4);
	float4 viewPos = mul(modelView, inputPosition);
#	endif

	vsout.Position = viewPos;
#	if defined(EFFECT_ORG_OBJECT_ROWS)
	// A hidden object draws nothing.
	if (DCLFPlacements[DCLFObjectIndex].Bound.w < 0.0)
		vsout.Position = float4(2, 2, 2, 1);
#	endif
#	if defined(DCLF_BINDLESS)
	// The view has no translation, so this entry of the matrix is the projection's: about -near.
	vsout.Position = DCLFDecalNudged(vsout.Position, DCLFObjectIndex, abs(FrameBuffer::CameraViewProj[2][3]));
#	endif

#	if defined(SKINNED)
#		if defined(DCLF_BINDLESS)
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrixBindless(DCLFObjects[DCLFObjectIndex].DCLFBoneOffset, DCLFObjects[DCLFObjectIndex].DCLFBoneRows, actualIndices, input.BoneWeights);
#		elif defined(EFFECT_ORG_OBJECT_ROWS)
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrixBindless(EffectDraw.ObjectPalettes.x, EffectDraw.ObjectRows.w, actualIndices, input.BoneWeights);
#		else
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrix(Bones, actualIndices, input.BoneWeights);
#		endif  // DCLF_BINDLESS
	float3x3 boneRSMatrixTr = transpose(boneRSMatrix);
#	endif

#	if defined(NORMALS) || defined(MOTIONVECTORS_NORMALS)
	float3 normal = input.Normal.xyz * 2 - 1;

#		if defined(SKINNED)
	float3 worldNormal = normalize(mul(normal, boneRSMatrixTr));
#		else
	float3 worldNormal = normalize(mul(world3x3, normal));
#		endif
#	endif

#	if defined(VC)
	vsout.Color = input.Color;
#	endif

#	if !defined(MOTIONVECTORS_NORMALS)
	float fogColorParam = min(FogParam.w,
		exp2(FogParam.z * log2(saturate(length(viewPos.xyz) * FogParam.y - FogParam.x))));

	vsout.FogParam.xyz = lerp(ColorManagement::SRGBToWorking(FogNearColor.xyz), ColorManagement::SRGBToWorking(FogFarColor.xyz), fogColorParam);
	vsout.FogParam.w = fogColorParam;
#	endif

	float4 texCoord = float4(0, 0, 1, 0);

#	if !defined(EFFECT_ORG)
	const DCLFMaterialFrameRow materialFrame = DCLFMaterialFrame();
	const float4 TexcoordOffset = materialFrame.TexcoordOffset, FalloffData = materialFrame.Variables[0];
#	endif
#	if defined(MEMBRANE)
	float4 texCoordOffset = TexcoordOffsetMembrane;
#	else
	float4 texCoordOffset = TexcoordOffset;
#	endif

#	if defined(TEXCOORD_INDEX) && !defined(DCLF_PARTICLE_PULL)
#		if defined(NORMALS)
	uint index = input.TexCoord0.z;
#		else
	uint index = input.Position.w;
#		endif
#	endif

#	if defined(PROJECTED_UV)
#		if defined(NORMALS) && !defined(MEMBRANE)
	texCoord.x = dot(EffectProjectionRow(0), inputPosition.xyz);
#		else
	texCoord.x = GetProjectedU(worldPosition.xyz, texCoordOffset);
#		endif
#	else
#		if defined(TEXTURE)
	float u = input.TexCoord0.x;
#			if defined(TEXCOORD_INDEX) && !defined(DCLF_PARTICLE_PULL)
	const float4 indexedTexCoord = EffectIndexedTexCoord(index);
	u = indexedTexCoord.y * u + indexedTexCoord.x;
#			endif
	texCoord.x = u * texCoordOffset.z + texCoordOffset.x;
#		endif
#	endif
#	if defined(PROJECTED_UV)
#		if defined(NORMALS) && !defined(MEMBRANE)
	texCoord.y = dot(EffectProjectionRow(1), inputPosition.xyz);
#		else
	texCoord.y = GetProjectedV(worldPosition.xyz);
#		endif
#	else
#		if defined(TEXTURE)
	float v = input.TexCoord0.y;
#			if defined(TEXCOORD_INDEX) && !defined(DCLF_PARTICLE_PULL)
	const float4 indexedTexCoordV = EffectIndexedTexCoord(index);
	v = indexedTexCoordV.w * v + indexedTexCoordV.z;
#			endif
	texCoord.y = v * texCoordOffset.w + texCoordOffset.y;
#		endif
#	endif
#	if defined(PROJECTED_UV) && !defined(NORMALS)
	texCoord.w = input.TexCoord0.y;
#	elif defined(SOFT)
	texCoord.w = viewPos.w / SoftMateralVSParams.x;
#	elif defined(MEMBRANE) && (!defined(NORMALS) || defined(ALPHA_TEST))
	texCoord.w = input.TexCoord0.y;
#	endif
#	if defined(PROJECTED_UV) && !defined(NORMALS)
	texCoord.z = input.TexCoord0.x;
#	elif defined(FALLOFF)
	float3 inverseWorldDirection = normalize(-worldPosition.xyz);
	float WdotN = dot(worldNormal, inverseWorldDirection);
	float falloff = saturate((-FalloffData.x + abs(WdotN)) / (FalloffData.y - FalloffData.x));
	float falloffParam = (falloff * falloff) * (3 - falloff * 2);
	texCoord.z = lerp(FalloffData.z, FalloffData.w, falloffParam);
#	elif defined(MEMBRANE) && (!defined(NORMALS) || defined(ALPHA_TEST))
	texCoord.z = input.TexCoord0.x;
#	endif
	vsout.TexCoord0 = texCoord;

	float3 eyePosition = 0.0.xxx;
#	if defined(MEMBRANE) && defined(TEXTURE) && !defined(SKINNED)
	eyePosition = EyePosition.xyz;
#	endif

	float3 viewPosition = inputPosition.xyz;
#	if defined(SKINNED)
	viewPosition = worldPosition.xyz;
#	endif

#	if defined(MEMBRANE)
#		if defined(SKINNED)
#			if defined(NORMALS)
	vsout.TBN0.xyz = worldNormal;
#			else
	float3x3 tbnTr = float3x3(normalize(boneRSMatrixTr[0]), normalize(boneRSMatrixTr[1]),
		normalize(boneRSMatrixTr[2]));
#				if defined(MOTIONVECTORS_NORMALS)
	tbnTr[2] = worldNormal;
#				endif
	float3x3 tbn = transpose(tbnTr);
	vsout.TBN0.xyz = tbn[0];
	vsout.TBN1.xyz = tbn[1];
	vsout.TBN2.xyz = tbn[2];
#			endif
#		endif

	vsout.ViewVector.xyz = normalize(eyePosition - viewPosition);
	vsout.ViewVector.w = 1;
#	endif

#	if !defined(SKINNED) && defined(NORMALS) && !(defined(MOTIONVECTORS_NORMALS) && defined(MEMBRANE) && !defined(SKINNED) && defined(NORMALS))
#		if defined(MEMBRANE)
	vsout.TBN0.xyz = normal;
#		elif defined(PROJECTED_UV)
	vsout.TBN0.xyz = input.Normal.xyz;
#		endif
#	endif

#	if defined(MOTIONVECTORS_NORMALS) && !(defined(MEMBRANE) && defined(SKINNED) && defined(NORMALS))
#		if defined(SKINNED) && !defined(MEMBRANE)
	float3 screenSpaceNormal = normal;
#		elif defined(FALLOFF) || (defined(SKINNED) && defined(MEMBRANE))
	float3 screenSpaceNormal = worldNormal;
#		else
	float4x4 modelScreen = mul(ScreenProj, world4x4);
	float3 screenSpaceNormal = normalize(mul(modelScreen, float4(normal, 0))).xyz;
#		endif

	vsout.ScreenSpaceNormal = screenSpaceNormal;
#	endif

#	if defined(LIGHTING)
#		if defined(EFFECT_ORG_OBJECT_ROWS)
	// Lights are relative to the eye, as for a skinned draw.
	vsout.MSPosition = worldPosition.xyz;
#		else
	vsout.MSPosition = viewPosition;
#		endif
#	endif

	vsout.FogAlpha.x = FogNearColor.w;

#	if defined(PROJECTED_UV) && defined(NORMALS) && !defined(MEMBRANE)
	vsout.TBN1.xyz = EffectProjectionRow(2);
#	endif

	vsout.WorldPosition = worldPosition;
#	if defined(MOTIONVECTORS_NORMALS)
	vsout.PreviousWorldPosition = previousWorldPosition;
#	endif

	return vsout;
}

#	if !defined(PARTICLES) && !defined(STRIP_PARTICLES)
// The attributes read here must match the mask the pipelines check the layout against (ShaderPrograms.cpp, VertexAttributesOf).
VS_INPUT DCLFPulledInput(uint a_index, DCLFStream a_first, DCLFStream a_second)
{
	DCLFStreamsAt(a_index, a_first, a_second);
	VS_INPUT input;
	input.Position = DCLFPullPosition(a_first, a_second);
#		if defined(TEXCOORD)
	input.TexCoord0 = DCLFPullHalf2(1, a_first, a_second);
#		endif
#		if defined(NORMALS) || defined(MOTIONVECTORS_NORMALS)
	input.Normal = DCLFPullUnorm4(3, 0, a_first, a_second);
#		endif
#		if defined(BINORMAL_TANGENT)
	input.Bitangent = DCLFPullUnorm4(4, 0, a_first, a_second);
#		endif
#		if defined(VC)
	input.Color = DCLFPullUnorm4(5, 0, a_first, a_second);
#		endif
#		if defined(SKINNED)
	input.BoneWeights = DCLFPullHalf4(6, a_first, a_second);
	input.BoneIndices = DCLFPullUnorm4(6, 8, a_first, a_second);
#		endif
	return input;
}

#	endif

#	if defined(DCLF_PULLED)
VS_OUTPUT DCLFPulledVertex(uint index, uint a_instance)
{
	const DeviceRef sequence = DCLFDrawSequence(a_instance);
	DCLFDrawStatics(sequence);
	DCLFVertexObjectStatics();
#		if defined(DCLF_PARTICLE_PULL)
	VS_OUTPUT vsout = DCLFShade(ParticleInput(DCLFObjects[DCLFObjectIndex].DCLFBoneOffset, index));
#		else
	DCLFDrawVertexLayout = DCLFPipelineVertexLayout();
	const DCLFStream first = DCLFSequenceStream(sequence, 0), second = DCLFSequenceStream(sequence, 1);
	VS_OUTPUT vsout = DCLFShade(DCLFPulledInput(index, first, second));
#		endif
	vsout.DCLFDrawInstance = a_instance;
	return vsout;
}

// Keyed on a wave-uniform instance, so the lookups are the draw's, not each lane's.
VS_OUTPUT main(uint index : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT)
{
	DCLF_ADD_START_INSTANCE(a_instance);
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	DCLF_FOR_EACH_DRAW(a_instance, vsout = DCLFPulledVertex(index, drawInstance));
	return vsout;
}
#	elif defined(EFFECT_ORG)
VS_OUTPUT main(uint a_vertexID : SV_VertexID)
{
	DCLFDrawVertexLayout = EffectDraw.VertexLayout;
	const uint index = DCLFPullIndex16(EffectDraw.IndexAddress, EffectDraw.FirstIndex + a_vertexID);
#		if defined(PARTICLES) || defined(STRIP_PARTICLES)
	return DCLFShade(ParticleInput(0, index));
#		else
	DCLFStream first = { EffectDraw.VertexAddress, EffectDraw.VertexStride };
	// A dynamic shape's draw latches its positions. The vertex buffer stands for the second stream too, since the position is loaded whatever the
	// layout says (LightingVertexStages.hlsli).
	VS_INPUT input = DCLFPulledInput(index, first, first);
	[branch] if (((DCLFDrawVertexLayout.y >> 12) & 1u) == 0)
		input.Position = asfloat(OrgLatch_EffectDraw.Load4(OrgOffset_EffectDraw + EffectDraw.PositionsOffset + index * 16));
	return DCLFShade(input);
#		endif
}
#	else
VS_OUTPUT main(uint index : SV_VertexID)
{
#		if defined(DCLF_PARTICLE_PULL)
	return DCLFShade(ParticleInput(DCLFObjects[DCLFObjectIndex].DCLFBoneOffset, index));
#		else
	DCLFDrawVertexLayout = DCLFPushedVertexLayout();
	DCLFStream first, second;
	first.address = DCLFVertexBuffer.xy;
	first.stride = DCLFVertexStride;
	second.address = DCLFStreamBuffer.xy;
	second.stride = DCLFStreamStride;
	return DCLFShade(DCLFPulledInput(index, first, second));
#		endif
}
#	endif  // DCLF_PULLED
#endif

typedef VS_OUTPUT PS_INPUT;
#if defined(EFFECT_ORG)
// The register declarations below stay as they are, because Drawcall Limit Fix rewrites those lines for its own builds (PulledSource.cpp).
static SamplerState SampBaseSampler = SamplerDescriptorHeap[EffectDraw.Samplers[0].x];
static SamplerState SampNormalSampler = SamplerDescriptorHeap[EffectDraw.Samplers[0].y];
static SamplerState SampNoiseSampler = SamplerDescriptorHeap[EffectDraw.Samplers[0].z];
static SamplerState SampDepthSampler = SamplerDescriptorHeap[EffectDraw.Samplers[0].w];
static SamplerState SampGrayscaleSampler = SamplerDescriptorHeap[EffectDraw.Samplers[1].x];

static Texture2D<float4> TexBaseSampler = ResourceDescriptorHeap[EffectDraw.Textures[0].x];
static Texture2D<float4> TexNormalSampler = ResourceDescriptorHeap[EffectDraw.Textures[0].y];
static Texture2D<float4> TexNoiseSampler = ResourceDescriptorHeap[EffectDraw.Textures[0].z];
static Texture2D<float4> TexGrayscaleSampler = ResourceDescriptorHeap[EffectDraw.Textures[1].x];
#else
SamplerState SampBaseSampler : register(s0);
SamplerState SampNormalSampler : register(s1);
SamplerState SampNoiseSampler : register(s2);
SamplerState SampDepthSampler : register(s3);
SamplerState SampGrayscaleSampler : register(s4);

Texture2D<float4> TexBaseSampler : register(t0);
Texture2D<float4> TexNormalSampler : register(t1);
Texture2D<float4> TexNoiseSampler : register(t2);
Texture2D<float4> TexGrayscaleSampler : register(t4);
#endif

#if defined(DEFERRED)
struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;
#	if defined(MOTIONVECTORS_NORMALS)
	float4 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
#	elif defined(NORMALS)
	float4 NormalGlossiness: SV_Target2;
#	endif
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Reflectance: SV_Target5;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
};
#else
struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;
#	if defined(MOTIONVECTORS_NORMALS)
	float2 MotionVectors: SV_Target1;
	float4 ScreenSpaceNormals: SV_Target2;
#	else
	float4 Color2: SV_Target2;
#	endif
};
#endif

#ifdef PSHADER

#	if defined(DCLF_BINDLESS)
// SetupTechnique's CameraDataEffect is the frame's (EffectFrame.cpp, SampleEffectCamera): x far, y near, z far - near.
cbuffer DCLFFrameLighting : register(b13)
{
	uint4 DCLFViewBits : packoffset(c14);  // x: the view's bits; 0 for the main view
	float4 DCLFEffectCamera : packoffset(c17);
	// Blood's AlphaTestRef.yz: the weapon blood's two globals, AE 415167 and 415168.
	float4 DCLFEffectBlood : packoffset(c19);
};
static const float4 CameraDataEffect = DCLFEffectCamera;
// The depth copy (kPOST_ZPREPASS_COPY) as a frame texture, so a material row does not hold a render target.
Texture2D<float4> DCLFEffectSoftDepth : register(t118);
#	endif  // DCLF_BINDLESS

#	if defined(EFFECT_ORG)
static float AlphaTestRefRS = EffectDraw.AlphaTestRefRS;
static float4 BaseColor = EffectDraw.PSMaterial[0];
static float4 BaseColorScale = EffectDraw.PSMaterial[1];
static float4 LightingInfluence = EffectDraw.PSMaterial[2];

static float4 PLightPositionX[1] = { EffectDraw.PSGeometry[0] };
static float4 PLightPositionY[1] = { EffectDraw.PSGeometry[1] };
static float4 PLightPositionZ[1] = { EffectDraw.PSGeometry[2] };
static float4 PLightingRadiusInverseSquared = EffectDraw.PSGeometry[3];
static float4 PLightColorR = EffectDraw.PSGeometry[4];
static float4 PLightColorG = EffectDraw.PSGeometry[5];
static float4 PLightColorB = EffectDraw.PSGeometry[6];
static float4 PropertyColor = EffectDraw.PSGeometry[8];
static float4 AlphaTestRef = EffectDraw.PSGeometry[9];
static float4 MembraneRimColor = EffectDraw.PSGeometry[10];
static float4 MembraneVars = EffectDraw.PSGeometry[11];
#	else
cbuffer PerMaterial : register(b1)
{
	float4 LightingInfluence : packoffset(c2);
};

cbuffer PerGeometry : register(b2)
{
	float4 PLightPositionX[1] : packoffset(c0);
	float4 PLightPositionY[1] : packoffset(c1);
	float4 PLightPositionZ[1] : packoffset(c2);
	float4 PLightingRadiusInverseSquared : packoffset(c3);
	float4 PLightColorR : packoffset(c4);
	float4 PLightColorG : packoffset(c5);
	float4 PLightColorB : packoffset(c6);
	float4 AlphaTestRef : packoffset(c9);
	float4 MembraneRimColor : packoffset(c10);
	float4 MembraneVars : packoffset(c11);
};

// The reference the discard compares with, 0 without an alpha test. As in DCLFPixelObjectRowOf, it is the threshold times the property's alpha
// (PropertyColor.w), which also scales the tested alpha, so a fading cut-out keeps its shape.
float DCLFEffectAlphaTestRef(float a_propertyAlpha)
{
	const DCLFObjectRecord record = DCLFObjects[DCLFObjectIndex];
#		if defined(BLOOD)
	// A blood record holds its threshold also without an alpha test, for its colour.
	if (record.DCLFRecordFlags & kDCLFRecordUntestedAlphaRef)
		return 0.0;
#		endif
	return floor(round(record.AlphaTestRef * 255.0) * a_propertyAlpha) / 255.0;
}

// PropertyColor is the property's emittance colour and the material's alpha times the object's fade.
#		if defined(DCLF_PULLED)
static float AlphaTestRefRS;
static float4 PropertyColor;
static bool DCLFSuppressExternalEmittance;
#		else
static const float4 PropertyColor = float4(DCLFShading[DCLFObjectIndex].EmitColor.xyz,
	DCLFShading[DCLFObjectIndex].MaterialData.z* DCLFAlphaFade(DCLFObjectIndex, (DCLFObjectWord & 0x40000000u) != 0));
static const float AlphaTestRefRS = DCLFEffectAlphaTestRef(PropertyColor.w);
static const bool DCLFSuppressExternalEmittance = (DCLFObjects[DCLFObjectIndex].DCLFRecordFlags & kDCLFRecordSuppressEmittance) != 0;
#		endif
#	endif  // EFFECT_ORG

#	if defined(LIGHT_LIMIT_FIX)
#		include "LightLimitFix/LightLimitFix.hlsli"
#	endif

#	if defined(LIGHTING) && !defined(LIGHT_LIMIT_FIX) && !defined(EFFECT_ORG)
#		define DCLF_POINT_LIGHTS
#		include "Common/DCLFPointLights.hlsli"
#	endif

#	define LinearSampler SampBaseSampler

#	if defined(SKYLIGHTING)
#		include "Common/Skylighting.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		define SampColorSampler SampBaseSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

#	if defined(PHYSICAL_SKY)
#		include "Common/PhysicalSky/Common.hlsli"
#	endif

#	if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#		include "Common/ViewMedium.hlsli"
#	endif

#	include "Common/ShadowSampling.hlsli"

/** @brief Share of an authored, unlit colour kept under the given light: all of it from unit luminance up, proportionally less below. */
float GetAuthoredColorScale(float3 light)
{
	return saturate(Color::RGBToLuminance(light));
}

#	if defined(LIGHTING)
float3 GetLightingColor(float3 msPosition, float3 worldPosition, float2 screenPosition, inout float shadowVariance)
{
	const float3 sceneAmbientColor = ShadowSampling::GetAmbientLighting(worldPosition);
#		if defined(DCLF_BINDLESS)
	bool suppressExternalEmittance = SharedData::InInterior && DCLFSuppressExternalEmittance;
#		else
	bool suppressExternalEmittance = SharedData::InInterior && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::SuppressExternalEmittance);
#		endif  // DCLF_BINDLESS

#		if defined(SKYLIGHTING)
	float skylightingDiffuse = 1.0;
	if (!SharedData::InInterior) {
		float3 positionMSSkylight = worldPosition;

		sh2 skylightingSH = Skylighting::SampleNoBias(positionMSSkylight);
		skylightingDiffuse = Skylighting::EvaluateDiffuse(skylightingSH, float3(0, 0, 1), Skylighting::GetFadeOutFactor(positionMSSkylight));
	}
#		endif

	// Scene lighting, not the engine's DLightColor, so features that change the sun or ambient (IBL, Physical Sky) reach effects
	float3 sceneLightingScale = suppressExternalEmittance ? 1.0 : Color::EffectLightingScale;
	// The weather's effect lighting is the most light an effect gets; its sunlight is meant for surfaces and blows effects out
	if (!SharedData::InInterior && !SharedData::SunlightOverridden)
		sceneLightingScale *= saturate(Color::DirectionalLight(DLightColor.xyz) / max(ShadowSampling::GetDirectionalLighting() + sceneAmbientColor, EPSILON_DIVISION));
	float3 dirColor = ShadowSampling::GetDirectionalLighting() * sceneLightingScale;
	float3 ambientColor = sceneAmbientColor * sceneLightingScale;

#		if defined(EFFECTS11)
	if (SharedData::enbSettings.Enable) {
		dirColor = ShadowSampling::GetDirectionalLighting();
		ambientColor = sceneAmbientColor;
		dirColor *= SharedData::enbSettings.ParticleLightingInfluence;
		ambientColor *= SharedData::enbSettings.ParticleAmbientInfluence;
	}
#		endif

	float3 viewDirection = normalize(worldPosition.xyz);

	float unusedSurfaceShadow;
	float dirShadow = 1.0;

#		if defined(EFFECT_ORG)
	// The engine lights a membrane by the sun unshadowed.
	const bool inWorld = false;
#		else
	const bool inWorld = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);
#		endif

	if (inWorld && ShadowSampling::HasDirectionalShadows())
		dirShadow = ShadowSampling::Get3DFilteredShadow(worldPosition.xyz, viewDirection, screenPosition, unusedSurfaceShadow);

	shadowVariance = 1.0 - sqrt(saturate(fwidth(dirShadow)));

	dirColor *= dirShadow;

#		if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		dirColor *= ExponentialHeightFog::GetSunlightFogAttenuation(worldPosition.xyz, SharedData::GetWorldEyePosition());
	}
#		endif

#		if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		dirColor *= PhysSky::SampleDirLightTr(SampDepthSampler);
		dirColor *= PhysSky::GetDirlightTransmittance(worldPosition + SharedData::GetWorldEyePosition(), SampDepthSampler, true);
	}
#		endif

#		if defined(SKYLIGHTING)
#			if defined(IBL)
	if (!SharedData::iblSettings.EnableIBL)
#			endif
	{
		ambientColor = ColorManagement::SceneColor::ScaleByLinear(ambientColor, skylightingDiffuse);
	}
#		endif

	float3 color = dirColor + ambientColor;

#		if defined(LIGHT_LIMIT_FIX)
	if (!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld))
#		endif
	{
#		if defined(DCLF_POINT_LIGHTS)
		// Every light that reaches the pixel, where the engine picks each pass's nearest four.
#			if defined(EFFECTS11)
		const float tableScale = SharedData::enbSettings.Enable ? SharedData::enbSettings.ParticlePointLightingInfluence : 1.0;
#			else
		const float tableScale = 1.0;
#			endif
		const float3 absolutePosition = worldPosition + FrameBuffer::CameraPosAdjust.xyz;
		const uint tableLights = min(DCLFPointLightCounts.x, kDCLFMaxPointLights);
		[loop] for (uint lightIndex = 0; lightIndex < tableLights; lightIndex++)
		{
			const DCLFPointLight light = DCLFPointLightTable[lightIndex];
			const float3 offset = light.PositionRadius.xyz - absolutePosition;
			float fade = 1.0 - saturate(dot(offset, offset) / max(light.PositionRadius.w * light.PositionRadius.w, 1e-6));
			[branch] if (fade > 0.0)
			{
#			if defined(ENABLE_LL)
				fade = pow(fade, TransferFunctions::GAME_GAMMA);
#			endif
				color += Color::PointLight(light.Color) * fade * Color::EffectLightingScale * tableScale;
			}
		}
#		else
		float4 lightDistanceSquared = (PLightPositionX[0] - msPosition.xxxx) * (PLightPositionX[0] - msPosition.xxxx) + (PLightPositionY[0] - msPosition.yyyy) * (PLightPositionY[0] - msPosition.yyyy) + (PLightPositionZ[0] - msPosition.zzzz) * (PLightPositionZ[0] - msPosition.zzzz);
		float4 lightFadeMul = 1.0.xxxx - saturate(PLightingRadiusInverseSquared * lightDistanceSquared);
#			if defined(ENABLE_LL)
		lightFadeMul = pow(lightFadeMul, TransferFunctions::GAME_GAMMA);
#			endif
#			if defined(EFFECTS11)
		float pointScale = SharedData::enbSettings.Enable ? SharedData::enbSettings.ParticlePointLightingInfluence : 1.0;
#			else
		float pointScale = 1.0;
#			endif
		float3 lightColor = float3(dot(PLightColorR, lightFadeMul), dot(PLightColorG, lightFadeMul), dot(PLightColorB, lightFadeMul));
		color += Color::PointLight(lightColor) * Color::EffectLightingScale * pointScale;
#		endif  // DCLF_POINT_LIGHTS
	}

	return color;
}
#	else
/** @brief Average sun shadow along the view ray through the particle, 1 outside the world or in interiors. */
float GetViewRayShadow(float3 worldPosition, float2 screenPosition, float depth)
{
	static const uint sampleCount = 8;
	static const float rcpSampleCount = 1.0 / float(sampleCount);

	float noise = Random::InterleavedGradientNoise(screenPosition, SharedData::FrameCount);

	// Enough for sky statics
	float maxDistance = max(0, SharedData::GetScreenDepth(depth));
	float viewRayLength = 2048.0;
	float3 viewDirection = normalize(worldPosition);
	float3 startPosition = worldPosition - viewDirection * viewRayLength;
	float3 endPosition = worldPosition + viewDirection * min(maxDistance, viewRayLength);

	float shadow = 1.0;

	const bool inWorld = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);

	if (inWorld && !SharedData::InInterior) {
		shadow = 0.0;
		for (uint i = 0; i < sampleCount; i++) {
			float t = (float(i) + noise) * rcpSampleCount;
			float3 samplePositionWS = lerp(startPosition, endPosition, t);
			float sampleShadow = ShadowSampling::GetWorldShadow(samplePositionWS, SharedData::GetWorldEyePosition());
#		if defined(PHYSICAL_SKY)
			if (SharedData::physSkyData.enabled)
				sampleShadow *= dot(PhysSky::GetDirlightTransmittance(samplePositionWS + SharedData::GetWorldEyePosition(), SampDepthSampler, true), 1.0f.xxx / 3.0f);
#		endif
			shadow += sampleShadow;
		}
		shadow *= rcpSampleCount;
	}

	return shadow;
}

/** @brief Scene light with the view-ray shadowed share of the directional light removed; unshadowed, it equals sceneLight. */
float3 GetShadowedSceneLight(float3 sceneLight, float3 worldPosition, float2 screenPosition, float depth, inout float shadowVariance)
{
	float shadow = GetViewRayShadow(worldPosition, screenPosition, depth);

	shadowVariance = 1.0 - sqrt(saturate(fwidth(shadow)));

#		if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		shadow *= ExponentialHeightFog::GetSunlightFogAttenuation(worldPosition.xyz, SharedData::GetWorldEyePosition());
	}
#		endif

	float3 sunlightTransmission = shadow;
#		if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		sunlightTransmission *= PhysSky::SampleDirLightTr(SampDepthSampler);
#		endif

	return max(sceneLight - ShadowSampling::GetDirectionalLighting() * (1.0 - sunlightTransmission), 0.0);
}
#	endif

#	if defined(DCLF_PULLED)
PS_OUTPUT DCLFShadePS(PS_INPUT input)
#	else
PS_OUTPUT main(PS_INPUT input)
#	endif
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

#	if defined(EFFECT_ORG_HOLES)
	// Utility.hlsl's GRAYSCALE_MASK test.
	if (TexBaseSampler.Sample(SampBaseSampler, input.TexCoord0.xy).y < AlphaTestRefRS)
		discard;
	return psout;
#	endif
#endif  // PSHADER

#if defined(PSHADER) && !defined(EFFECT_ORG_HOLES)
	float4 fogMul = 1;
#	if !defined(MULTBLEND)
	fogMul.xyz = input.FogAlpha;
#	endif

#	if defined(MEMBRANE)
#		if !defined(MOTIONVECTORS_NORMALS) && defined(ALPHA_TEST)
	float noiseAlpha = TexNoiseSampler.Sample(SampNoiseSampler, input.TexCoord0.zw).w;
#			if defined(VC)
	noiseAlpha *= input.Color.w;
#			endif
	if (noiseAlpha - AlphaTestRef.x < 0) {
		discard;
	}
#		endif

#		if defined(MOTIONVECTORS_NORMALS) && defined(MEMBRANE) && !defined(SKINNED) && defined(NORMALS)
	float3 normal = input.ScreenSpaceNormal;
#		elif defined(NORMALS)
	float3 normal = input.TBN0;
#		else
	float3 normal = TexNormalSampler.Sample(SampNormalSampler, input.TexCoord0.zw).xzy * 2 - 1;
#			if defined(SKINNED)
	normal = mul(normal, transpose(float3x3(input.TBN0, input.TBN1, input.TBN2)));
#			endif
#		endif
	float NdotV = dot(normal, input.ViewVector.xyz);
	float membraneColorMul = pow(saturate(1 - NdotV), MembraneVars.x);
	float4 membraneColor = ColorManagement::SRGBToWorking(MembraneRimColor) * membraneColorMul;
#	elif defined(PROJECTED_UV) && defined(NORMALS)
	float2 noiseTexCoord = 0.00333333341 * input.TexCoord0.xy;
	float noise = TexNoiseSampler.Sample(SampNoiseSampler, noiseTexCoord).x * 0.2 + 0.4;
	if (dot(input.TBN0, input.TBN1) - noise < 0) {
		discard;
	}
#	endif

	float softMul = 1;
	float depth = 1;
#	if defined(SOFT)
#		if defined(DCLF_BINDLESS)
	// The material row holds softFalloffDepth itself, where SetupMaterial writes near * far / it.
	depth = DCLFEffectSoftDepth.Load(int3(input.Position.xy, 0)).x;
	const float softInfluence = (DCLFEffectCamera.x * DCLFEffectCamera.y) / LightingInfluence.y;
	softMul = saturate(-input.TexCoord0.w + softInfluence / ((1 - depth) * CameraDataEffect.z + CameraDataEffect.y));
	// The first-person view has the front part of the depth range and its own near plane. A depth z of that part is range * (1 - near / w), so
	// the surface's distance is w * (range - z) / (range - depth). TexCoord0.w is w over the falloff depth.
	const float viewDepthRange = FrameBuffer::CameraPosAdjust.w;  // 0 outside first person
	if (depth < viewDepthRange)
		softMul = saturate(input.TexCoord0.w * (depth - input.Position.z) / (viewDepthRange - depth));
#		else
	// A menu scene's own depth is the draw's depth target, so nothing fades here.
	depth = 0;
#		endif  // DCLF_BINDLESS
#	endif

	float lightingInfluence = LightingInfluence.x;
	float3 propertyColor = PropertyColor.xyz;
	float unlitScale = 1.0;
	float shadowVariance = 1.0;

	bool isFire = false;
	bool isLightSprite = false;
#	if defined(ADDBLEND)
#		if defined(EFFECTS11)
	// ENB's classes: a palette-mapped additive effect (a spell bolt, a flame) is fire; a light sprite is a sky glow or a soft
	// plain-textured glow. Everything else, lit, membrane, blood and projected-UV effects included, keeps its own brightness.
#			if !defined(LIGHTING) && !defined(MEMBRANE) && !defined(BLOOD) && !defined(PROJECTED_UV)
	const bool grayscaleToColor = Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor;
	const bool grayscaleToAlpha = Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha;
	const bool skyObject = Permutation::VertexShaderDescriptor & Permutation::EffectFlags::SkyObject;
#				if defined(TEXTURE)
	const bool plainTexture = !grayscaleToColor && !grayscaleToAlpha && !(Permutation::PixelShaderDescriptor & Permutation::EffectFlags::IgnoreTexAlpha);
#				else
	const bool plainTexture = false;
#				endif
#				if defined(PARTICLES) && defined(TEXCOORD_INDEX) && defined(INDEXED_TEXTURE) && !defined(SOFT)
	isFire = true;
#				else
	isFire = grayscaleToColor && grayscaleToAlpha;
#					if defined(SOFT)
	isLightSprite = !isFire && (skyObject || plainTexture);
#					else
	isLightSprite = !isFire && skyObject;
#					endif
#				endif
#			endif
#		else
#			if defined(SOFT)
	if (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor && Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha)
		isFire = true;
#			elif defined(PARTICLES) && defined(TEXCOORD_INDEX) && defined(INDEXED_TEXTURE)
	isFire = true;
#			endif
	// Linear Lighting treats every non-fire additive effect as a light sprite
	isLightSprite = !isFire;
#		endif
#	endif

#	if defined(EFFECTS11) && defined(IS_VOLUMETRIC_FOG)
	const bool isEnbVolumetricFog = SharedData::enbSettings.Enable && !(Permutation::VertexShaderDescriptor & Permutation::EffectFlags::SkyObject) &&
	                                (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha) && !(Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor);
#	endif

	float4 baseTexColor = float4(1, 1, 1, 1);
	float4 baseColor = float4(1, 1, 1, 1);
#	if !defined(TEXTURE)
	[branch] if (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor || Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha)
#	endif
	{
		baseTexColor = TexBaseSampler.Sample(SampBaseSampler, input.TexCoord0.xy);
#	if !defined(BLOOD)
		if (!(Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor))
			baseTexColor.xyz = ColorManagement::TextureToWorking(baseTexColor.xyz);
#	endif
		baseColor *= baseTexColor;
		if (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::IgnoreTexAlpha || Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha) {
			baseColor.w = 1;
		}
	}

#	if !defined(EFFECT_ORG)
	const DCLFMaterialFrameRow materialFrame = DCLFMaterialFrame();
	const float4 BaseColor = materialFrame.Variables[1], BaseColorScale = materialFrame.Variables[2];
#	endif
#	if defined(MEMBRANE)
	float4 baseColorMul = float4(1, 1, 1, 1);
#	else
	float4 baseColorMul = BaseColor;
#		if defined(VC) && !defined(PROJECTED_UV)
#			if defined(BLOOD)
	baseColorMul *= input.Color;
#			else
	baseColorMul *= (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor) ? input.Color : ColorManagement::SRGBToWorking(input.Color);
#			endif
#		endif
#	endif

#	if defined(MEMBRANE)
	baseColor.w *= input.ViewVector.w;
#	else
	baseColor.w *= input.TexCoord0.z;
#	endif

	baseColor = baseColorMul * baseColor;
	baseColor.w *= softMul;

#	if defined(SOFT) && !(defined(FALLOFF) && defined(MULTBLEND))
	if (baseColor.w - 0.003 < 0) {
		discard;
	}
#	endif

	float alpha = baseColor.w;

#	if defined(BLOOD)
#		if defined(DCLF_BINDLESS)
	// The alpha property's threshold / 255 and the frame's two globals.
	const float4 bloodRef = float4(DCLFObjects[DCLFObjectIndex].AlphaTestRef, DCLFEffectBlood.yz, 0);
#		else
	const float4 bloodRef = AlphaTestRef;
#		endif
	alpha = baseColor.y;
	float deltaY = saturate(baseColor.y - bloodRef.x);
	float bloodMul = baseColor.z;
#		if defined(VC)
	bloodMul *= input.Color.w;
#		endif
	if (deltaY < bloodRef.y) {
		bloodMul *= (deltaY / bloodRef.y);
	}
	baseColor.xyz = saturate(float3(2, 1, 1) - bloodMul.xxx) * (-bloodMul * bloodRef.z + 1);
	baseColor.xyz = ColorManagement::TextureToWorking(baseColor.xyz);
#	endif

	alpha *= PropertyColor.w;

	float baseColorScale = BaseColorScale.x;

#	if defined(MEMBRANE)
	baseColor.xyz = (PropertyColor.xyz + baseColor.xyz) * alpha + membraneColor.xyz * membraneColor.w;
	alpha += membraneColor.w;
	baseColorScale = MembraneVars.z;
#	endif

	if (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha)
		alpha = TexGrayscaleSampler.Sample(SampGrayscaleSampler, float2(baseTexColor.w, alpha)).w;

	[branch] if (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor)
	{
		float2 grayscaleToColorUv = float2(baseTexColor.y, baseColorMul.x);
#	if defined(MEMBRANE)
		grayscaleToColorUv.y = PropertyColor.x;
#	endif
		baseColor.xyz = baseColorScale * ColorManagement::TextureToWorking(TexGrayscaleSampler.Sample(SampGrayscaleSampler, grayscaleToColorUv).xyz);
	}

#	if defined(EFFECTS11) && defined(IS_VOLUMETRIC_FOG)
	[branch] if (isEnbVolumetricFog)
	{
		alpha = saturate(alpha * SharedData::enbSettings.VolumetricFogOpacity);
		float volumetricFogShadow = 1.0;
		[branch] if (SharedData::enbSettings.VolumetricFogEnableShadows)
			volumetricFogShadow = GetViewRayShadow(input.WorldPosition.xyz, input.Position.xy, depth);
		float3 volumetricFogScale = SharedData::enbSettings.VolumetricFogIntensity * SharedData::enbSettings.VolumetricFogColorFilter;
		[branch] if (SharedData::enbSettings.VolumetricFogEnableLighting)
		{
			// The vertex tint only colours the fog here; brightness comes from the scene lighting
			float3 volumetricFogTint = BaseColor.xyz;
			volumetricFogTint /= max(max(max(volumetricFogTint.x, volumetricFogTint.y), volumetricFogTint.z), 1.0);
			float3 volumetricFogLight = ShadowSampling::GetDirectionalLighting() * volumetricFogShadow + ShadowSampling::GetAmbientLighting(input.WorldPosition.xyz);
			baseColor.xyz = pow(max(volumetricFogTint * baseTexColor.xyz, 0.0), SharedData::enbSettings.VolumetricFogCurve) * volumetricFogLight * volumetricFogScale * 0.5;
			lightingInfluence = 0.0;
		}
		else
		{
			float volumetricFogShade = lerp(1.0 - SharedData::enbSettings.VolumetricFogShadowAmount, 1.0, volumetricFogShadow);
			baseColor.xyz = pow(max(baseColor.xyz, 0.0), SharedData::enbSettings.VolumetricFogCurve) * volumetricFogShade * volumetricFogScale;
		}
	}
#	endif

#	if !defined(MOTIONVECTORS_NORMALS)
	if (alpha * fogMul.w - AlphaTestRefRS < 0) {
		discard;
	}

#		if !defined(DEFERRED)
	// Blends to nothing, so skip the lighting. Returning instead of discarding keeps any depth write.
	[branch] if (alpha == 0.0 && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::SourceAlphaBlend))
	{
		return psout;
	}
#		endif
#	elif defined(DCLF_BINDLESS)
	// This draw's depth pass runs this same shader, so the alpha test is here. The reference is 0 without one.
	if (alpha - AlphaTestRefRS < 0) {
		discard;
	}
#	endif

	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);

	// Light only pixels that survive the alpha test.
#	if defined(LIGHTING)
	propertyColor = GetLightingColor(input.MSPosition.xyz, input.WorldPosition.xyz, input.Position.xy, shadowVariance);

#		if defined(LIGHT_LIMIT_FIX)
	uint lightCount = 0;

	bool inWorld = Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld;

#			if defined(EFFECTS11)
	float clusteredPointScale = SharedData::enbSettings.Enable ? SharedData::enbSettings.ParticlePointLightingInfluence : 1.0;
#			else
	float clusteredPointScale = 1.0;
#			endif

	uint clusterIndex = 0;
	if (inWorld && LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
		[loop] for (uint i = 0; i < lightCount; i++)
		{
			uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
			LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];
			const bool localShadow = light.lightFlags & LightLimitFix::LightFlags::LocalShadow;
			if (LightLimitFix::IsLightIgnored(light) || ((light.lightFlags & LightLimitFix::LightFlags::ShadowCaster) && !localShadow)) {
				continue;
			}
			float3 lightDirection = light.positionWS.xyz - input.WorldPosition.xyz;
			float lightDist = length(lightDirection);

			float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
			[branch] if (intensityMultiplier > 1e-5 && localShadow)
				intensityMultiplier *= LightLimitFix::GetLocalShadowWithLightFade(LinearSampler, light.localShadowIndex, input.WorldPosition.xyz, LightLimitFix::FirstPerson ? LightLimitFix::WorldEyePosition.xyz : FrameBuffer::CameraPosAdjust.xyz, lightDirection / max(lightDist, 1e-5), false, Random::InterleavedGradientNoise(input.Position.xy, SharedData::FrameCount));

			float3 lightColor = Color::PointLight(light.color.xyz) * intensityMultiplier * 0.5 * light.fade * Color::EffectLightingScale;
			propertyColor += lightColor * clusteredPointScale;
		}
	}

#		endif
	unlitScale = GetAuthoredColorScale(propertyColor);
#	elif defined(MEMBRANE)
	propertyColor *= 0;
	lightingInfluence = 0;
#	endif

	// Effects 11 PARTICLE Intensity never reached lit particles, keep that behavior.
#	if !defined(IS_VOLUMETRIC_FOG) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL) && !(defined(EFFECTS11) && defined(LIGHTING))
	if (!(Permutation::VertexShaderDescriptor & Permutation::EffectFlags::SkyObject) && !isFire)
		propertyColor *= Color::ParticleEffectMult();
#	endif

	float3 lightColor = lerp(baseColor.xyz * unlitScale, propertyColor * baseColor.xyz, lightingInfluence);

#	if defined(ENABLE_LL) && !defined(DEFERRED) && !defined(MEMBRANE) && !defined(BLOOD) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
	if ((Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::SourceAlphaBlend) &&
		(!Permutation::RenderToUI || (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection))) {
		// Preserve legacy fades without remapping linear medium transmittance.
		alpha = pow(saturate(alpha), TransferFunctions::GAME_GAMMA);
	}
#	endif

#	if !defined(LIGHTING) && defined(VC) && defined(TEXCOORD) && defined(NORMALS) && defined(TEXTURE) && defined(FALLOFF) && defined(SOFT)
	bool applyViewRayShadow = Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha && lightingInfluence == 1.0;
#		if defined(EFFECTS11) && defined(IS_VOLUMETRIC_FOG)
	// The fog block above already shadowed it
	applyViewRayShadow = applyViewRayShadow && !isEnbVolumetricFog;
#		endif
	if (applyViewRayShadow) {
		// One call site: each GetShadowedSceneLight inlines the whole view-ray shadow loop.
		const float3 sceneLight = ShadowSampling::GetSceneLightingColor(input.WorldPosition.xyz);
		const float3 shadowedLight = GetShadowedSceneLight(sceneLight, input.WorldPosition.xyz, input.Position.xy, depth, shadowVariance);
#		if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled && SharedData::physSkyData.lightSkyStatics)
			lightColor = baseColor.xyz * shadowedLight * SharedData::physSkyData.skyStaticsBrightness / Math::PI;
		else
#		endif
			// Authored colours keep their hue: a per-channel ratio would tint them opposite a coloured light
			lightColor *= Color::RGBToLuminance(shadowedLight) / max(Color::RGBToLuminance(sceneLight), EPSILON_DIVISION) * GetAuthoredColorScale(sceneLight);
	}
#	endif

	lightColor = Color::EffectMult(lightColor);

#	if !defined(DEFERRED) && defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && (Permutation::ExtraShaderDescriptor & (Permutation::ExtraFlags::InWorld | Permutation::ExtraFlags::InReflection))) {
		const float3 physSkyViewDir = normalize(input.WorldPosition.xyz);
		const float physSkyDist = length(input.WorldPosition.xyz);
		if (ViewAtmosphere::ReflectionEnabled()) {
			const ViewAtmosphere::Medium medium = PhysSky::SampleReflectionMedium(physSkyViewDir, physSkyDist, SampBaseSampler, false);
#		if defined(ADDBLEND)
			lightColor = ColorManagement::SceneColor::ScaleByLinear(lightColor, medium.transmittance);
#		elif defined(MULTBLEND) || defined(MULTBLEND_DECAL)
			lightColor = lerp(1.0.xxx, lightColor, medium.transmittance);
#		else
			lightColor = ColorManagement::SceneColor::ScaleAndAddLinear(lightColor, medium.transmittance, medium.luminance);
#		endif
		} else {
#		if defined(ADDBLEND)
			lightColor *= PhysSky::SampleAp(physSkyViewDir, input.Position.xy, physSkyDist, SampBaseSampler).w;
#		elif !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
			if ((Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection) != 0)
				lightColor = PhysSky::CompositeAerialPerspectiveReflection(lightColor, physSkyViewDir, physSkyDist, SampBaseSampler);
			else
				lightColor = PhysSky::CompositeAerialPerspective(lightColor, physSkyViewDir, input.Position.xy, screenUV, physSkyDist, SampBaseSampler);
#		endif
		}
	}
#	endif

	float3 blendedColor = lightColor;
	bool composeMedium = false;
#	if !defined(DEFERRED) && (defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG))
	composeMedium = SharedData::PostWaterComposite &&
	                (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) != 0 &&
	                (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection) == 0;
	if (composeMedium) {
		const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(input.WorldPosition.xyz, screenUV, SampBaseSampler);
#		if defined(ADDBLEND)
		blendedColor = Color::AdditiveEffect(blendedColor, isFire, isLightSprite);
		blendedColor = ColorManagement::SceneColor::ScaleByLinear(blendedColor, medium.transmittance);
#		elif defined(MULTBLEND) || defined(MULTBLEND_DECAL)
		blendedColor = lerp(1.0.xxx, lightColor, medium.transmittance);
#		else
		blendedColor = ColorManagement::SceneColor::ScaleAndAddLinear(lightColor, medium.transmittance, medium.luminance);
#		endif
	} else
#	endif
	{
#	if defined(DEFERRED) && defined(MEMBRANE) && !defined(ADDBLEND)
		// ISSAOComposite fogs deferred output only while PostWaterComposite is off. With it on, Lighting
		// applies the view medium itself and nothing fogs Effect output, so the membrane keeps its own fog.
		// With it off, fogging each overlapping membrane on top of the composite compounds the fog into
		// bright streaks.
		const bool applyFog = SharedData::PostWaterComposite != 0;
		if (!applyFog)
			fogMul.xyz = 1.0;
#	else
		const bool applyFog = true;
#	endif
#	if !defined(MOTIONVECTORS_NORMALS)
		if (applyFog) {
			float fogFactor = input.FogParam.w;
#		if defined(EFFECT_ORG_OBJECT_ROWS)
			// Membranes draw into kMAIN before the pass that fogs it by depth. While that is ISSAOComposite, an additive membrane still dims its
			// own light by the fog, as the engine's does.
			const uint fogBits = EffectDraw.ObjectPalettes.z;
#			if defined(ADDBLEND)
			const bool foggedElsewhere = SharedData::PostWaterComposite && (fogBits & EFFECT_ORG_FOG_NO_MEDIUM);
#			else
			const bool foggedElsewhere = (fogBits & (SharedData::PostWaterComposite ? EFFECT_ORG_FOG_NO_MEDIUM : EFFECT_ORG_FOG_NO_VANILLA)) != 0;
#			endif
			if (foggedElsewhere) {
				fogFactor = 0.0;
				fogMul.xyz = 1.0;
			}
#		elif defined(EFFECT_ORG)
			// The view medium's composite comes later and covers the main view's sky too.
			if (SharedData::PostWaterComposite && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
				!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection))
				fogFactor = 0.0;
#		endif
			float3 fogColor = input.FogParam.xyz;
#		if defined(IBL)
			if (SharedData::iblSettings.EnableIBL) {
				fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, input.WorldPosition.xyz);
			}
#		endif
#		if defined(EXP_HEIGHT_FOG)
			float vanillaFogFactor = fogFactor;
			float3 vanillaFogColor = fogColor;
			float expFogFactor = 0;
			if (SharedData::exponentialHeightFogSettings.enabled) {
				float4 exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFog(input.WorldPosition.xyz, SharedData::GetWorldEyePosition(), fogColor, float4(input.Position.xy, input.Position.z, 1));
				expFogFactor = exponentialHeightFog.w;
#			if defined(ADDBLEND) || defined(MULTBLEND) || defined(MULTBLEND_DECAL)
				fogColor = exponentialHeightFog.xyz;
				fogFactor = exponentialHeightFog.w;
#			else
				fogColor = exponentialHeightFog.xyz;
				fogFactor = exponentialHeightFog.w;
				alpha *= 1 - exponentialHeightFog.w;
#			endif
				if (ExponentialHeightFog::ShouldDisableVanillaFog()) {
					vanillaFogColor = lightColor;
					vanillaFogFactor = 0;
				}
			}
#		endif
#		if defined(ADDBLEND)
#			if defined(EXP_HEIGHT_FOG)
			blendedColor = lightColor * (1 - vanillaFogFactor) * (1 - expFogFactor);
#			else
			blendedColor = lightColor * (1 - fogFactor);
#			endif
			blendedColor = Color::AdditiveEffect(blendedColor, isFire, isLightSprite);
#		elif defined(MULTBLEND) || defined(MULTBLEND_DECAL)
#			if defined(EXP_HEIGHT_FOG)
			blendedColor = lerp(lightColor, 1.0.xxx, saturate(1.5 * vanillaFogFactor).xxx);
			blendedColor = lerp(blendedColor, 1.0.xxx, saturate(1.5 * expFogFactor).xxx);
#			else
			blendedColor = lerp(lightColor, 1.0.xxx, saturate(1.5 * fogFactor).xxx);
#			endif
#		else
#			if defined(EXP_HEIGHT_FOG)
			blendedColor = lerp(lightColor, vanillaFogColor, vanillaFogFactor.xxx);
			blendedColor = lerp(blendedColor, fogColor, expFogFactor.xxx);
#			else
			blendedColor = lerp(lightColor, fogColor, fogFactor.xxx);
#			endif
#		endif
		}
#	else
		blendedColor = lightColor.xyz;
#	endif
	}

	// Hide vanilla aurora ribbons while the procedural aurora is on, even ones reloaded mid-frame
	[branch] if (SharedData::proceduralAuroraSettings.Enabled && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsAurora))
		discard;

	float4 finalColor = float4(blendedColor, alpha);
#	if defined(MULTBLEND_DECAL)
	finalColor.xyz *= alpha;
#	else
	finalColor *= composeMedium ? 1.0 : fogMul;
#	endif
#	if defined(EFFECTS11)
	[branch] if (SharedData::enbSettings.Enable && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsAurora))
		finalColor.xyz = pow(max(finalColor.xyz, 0.0), SharedData::enbSettings.AuroraCurve) * SharedData::enbSettings.AuroraIntensity;
#	endif
	psout.Diffuse = finalColor;

#	if defined(LIGHTING) && defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation)
		psout.Diffuse.xyz = Color::TurboColormap((float)lightCount / MAX_CLUSTER_LIGHTS);
#	endif

#	if defined(DEFERRED)

#		if defined(MOTIONVECTORS_NORMALS)
#			if (defined(MEMBRANE) && defined(SKINNED) && defined(NORMALS))
	float3 screenSpaceNormal = normalize(input.TBN0);
#			else
	float3 screenSpaceNormal = normalize(input.ScreenSpaceNormal);
#			endif
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(screenSpaceNormal), 0.0, psout.Diffuse.w);
	float2 screenMotionVector = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition);
	psout.MotionVectors = float4(screenMotionVector, 0.0, psout.Diffuse.w);
#		endif

#		if defined(MULTBLEND) || defined(MULTBLEND_DECAL)
	psout.Specular = float4(psout.Diffuse.xyz, finalColor.w);
	psout.Albedo = float4(psout.Diffuse.xyz, finalColor.w);
	psout.Reflectance = float4(psout.Diffuse.xyz, finalColor.w);
	psout.Masks = float4(Color::RGBToLuminance(psout.Diffuse.xyz).xxx, finalColor.w);
	// Masks2.x holds 1 - AO and gets the multiplicative blend too: write the value that leaves it unchanged, as the
	// color is for an untinted decal (1 under src * dst, alpha under the decal's src * dst + dst * (1 - alpha)).
#			if defined(MULTBLEND_DECAL)
	psout.Masks2 = float4(finalColor.w, 0, 0, finalColor.w);
#			else
	psout.Masks2 = float4(1, 0, 0, finalColor.w);
#			endif
#		else
	psout.Albedo = float4(psout.Diffuse.xyz * !(Permutation::VertexShaderDescriptor & Permutation::EffectFlags::SkyObject), finalColor.w);
	psout.Specular = float4(0, 0, 0, finalColor.w);
	psout.Reflectance = float4(0, 0, 0, finalColor.w);
	psout.Masks = float4(0, 0, 0, finalColor.w);
	psout.Masks2 = float4(0, 0, 0, finalColor.w);
#		endif

#	elif defined(MOTIONVECTORS_NORMALS)
	float2 screenMotionVector = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition);
	psout.MotionVectors = screenMotionVector;

#		if (defined(MEMBRANE) && defined(SKINNED) && defined(NORMALS))
	float3 screenSpaceNormal = normalize(input.TBN0);
#		else
	float3 screenSpaceNormal = normalize(input.ScreenSpaceNormal);
#		endif

	screenSpaceNormal.z = max(0.001, sqrt(8 + -8 * screenSpaceNormal.z));
	screenSpaceNormal.xy /= screenSpaceNormal.zz;
	psout.ScreenSpaceNormals.xy = screenSpaceNormal.xy + 0.5.xx;
	psout.ScreenSpaceNormals.zw = 0.0.xx;
#	else
	psout.Color2 = finalColor;
#	endif

#	if defined(ENABLE_LL)
	if (Permutation::RenderToUI && !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection))
		psout.Diffuse.xyz = ColorManagement::WorkingToUI(psout.Diffuse.xyz);
#	endif
#	if !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#		if defined(DEFERRED)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#		elif !defined(MOTIONVECTORS_NORMALS)
	psout.Color2.rgb = PreExposure::EncodeScene(psout.Color2.rgb);
#		endif
#	endif
#	if defined(EFFECT_ORG_OPAQUE)
	// The HDR composite reads alpha as how much of the scene the interface hides.
	psout.Diffuse.w = 1.0;
#	endif
	return psout;
#endif

#ifdef PSHADER
}
#	if defined(DCLF_PULLED)
PS_OUTPUT DCLFPulledPixel(PS_INPUT input, uint a_instance)
{
	DCLFDrawStatics(DCLFDrawSequence(a_instance));
	if (DCLFViewBits.x & kDCLFViewReflection)
		Permutation::ExtraShaderDescriptor |= Permutation::ExtraFlags::InReflection;
	PropertyColor = float4(DCLFShading[DCLFObjectIndex].EmitColor.xyz,
		DCLFShading[DCLFObjectIndex].MaterialData.z * DCLFAlphaFade(DCLFObjectIndex, (DCLFObjectWord & 0x40000000u) != 0));
	AlphaTestRefRS = DCLFEffectAlphaTestRef(PropertyColor.w);
	DCLFSuppressExternalEmittance = (DCLFObjects[DCLFObjectIndex].DCLFRecordFlags & kDCLFRecordSuppressEmittance) != 0;
	return DCLFShadePS(input);
}

// Keyed on a wave-uniform instance, so a quad's lanes take one pass together. With DCLF_UNKEYED_DRAWS each lane shades its own draw, and every
// ref, texture and sampler index is non-uniform (ShaderPrograms.cpp).
PS_OUTPUT main(PS_INPUT input)
{
#		if !defined(DCLF_UNKEYED_DRAWS)
	PS_OUTPUT psout = (PS_OUTPUT)0;
	DCLF_FOR_EACH_DRAW(input.DCLFDrawInstance, psout = DCLFPulledPixel(input, drawInstance));
	return psout;
#		else
	return DCLFPulledPixel(input, input.DCLFDrawInstance);
#		endif
}
#	endif  // DCLF_PULLED
#endif
