#if defined(CS_ORG_BINDLESS) && !defined(DCLF_BINDLESS)
// The ORG builds of the engine's Utility draws, drawn by Drawcall Limit Fix's engine draw families:
// - the shadow masks (Features/DrawcallLimitFix/Features/ShadowMask): each shadow-casting light's pass over the screen quad into
//   kSHADOW_MASK, RENDER_SHADOWMASK* with RENDER_DEPTH;
// - the menu scenes' draws (Features/DrawcallLimitFix/Features/MenuViews, UTILITY_ORG_SCENE): the local map's base textures
//   (RENDER_BASE_TEXTURE) and fog of war (LOCALMAP_FOGOFWAR) into kLOCAL_MAP_SWAP, and a menu model's depth (RENDER_DEPTH) and its
//   menu lights' shadow maps (RENDER_SHADOWMAP*), skinned or not.
// A draw's engine constants, its textures' and samplers' heap indices and its geometry are one latch region. FrameBuffer and
// SharedData are the shared constants, written at the anchor's run right after the engine's batch, so they hold the camera the
// engine's draw would have read (the menu's in a menu scene, the local map's in the local map).
#	if defined(RENDER_DEPTH) && (defined(RENDER_SHADOWMASK) || defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB) || defined(RENDER_SHADOWMASKDPB))
#	elif defined(RENDER_BASE_TEXTURE) || defined(LOCALMAP_FOGOFWAR) || defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP) || defined(RENDER_SHADOWMAP_PB)
#		define UTILITY_ORG_SCENE
#		define ORG_LATCHED_BONES
#	else
#		error "Utility.hlsl's ORG build draws the shadow masks, the local map, depth and the shadow maps only"
#	endif
#	define UTILITY_ORG
#	define ORG_SHARED_CONSTANTS
#	include "Common/OrgResources.hlsli"

#	if defined(UTILITY_ORG_SCENE)
// A menu scene draw's latched values (UtilitySceneConstants in Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h): the
// rows of the engine's constant buffers as SetupTechnique, SetupMaterial and SetupGeometry wrote them. World is row_major in the
// D3D11 shader, so its rows are the registers. A skinned draw's palettes are the Bones latch (Common/Skinned.hlsli, OrgBoneRow).
struct UtilityOrgSceneDraw
{
	float4 VSTechnique[2];  // VS b0: HighDetailRange, ParabolaParam
	float4 VSMaterial[1];   // VS b1: TexcoordOffset
	float4 VSGeometry[8];   // VS b2: ShadowFadeParam, World (c1-c4), EyePos, WaterParams, TreeParams
	float4 PSMaterial[2];   // PS b1: RefractionPower, BaseColor
	float4 PSGeometry[4];   // PS b2: DebugColor, PropertyColor, AlphaTestRef, ShadowLightParam
	float AlphaTestRefRS;   // b11
	uint VertexStride;
	uint FirstIndex;
	uint Padding;
	uint4 Textures[2];  // t0-t7 heap indices
	uint4 Samplers[2];  // s0-s7 sampler heap indices
	uint2 VertexAddress;
	uint2 IndexAddress;
	uint2 VertexLayout;
	uint2 Padding2;
};

#		include "Common/OrgSceneDraw.hlsli"

#		define UTILITY_ORG_RESOURCES(X)                  			X(SHARED, ConstantBuffer, Shared, 0)          			X(LATCH, UtilityOrgSceneDraw, SceneDraw, 2) 			X(EXTERN_LATCH, OrgSceneBones, Bones, 9) X(EXTERN_LATCH, OrgSceneFrameRows, Frame, 12)
#	else
// A shadow mask draw's latched values (DrawConstants in Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h). The engine's
// rows as its constant buffers hold them: a matrix is its column registers (column_major packing), rebuilt below.
struct UtilityOrgShadowMaskDraw
{
	float4 PSTechnique[5];  // PS b0: VPOSOffset, ShadowSampleParam, EndSplitDistances, StartSplitDistances, FocusShadowFadeParam
	float4 PSGeometry[28];  // PS b2: DebugColor, PropertyColor, AlphaTestRef, ShadowLightParam, FocusShadowMapProj (c4-c15), ShadowMapProj (c16-)
	float AlphaTestRefRS;   // b11
	uint VertexStride;
	uint FirstIndex;
	uint Padding;
	uint4 Textures[2];  // t0-t7 heap indices
	uint4 Samplers[2];  // s0-s7 sampler heap indices
	uint2 VertexAddress;
	uint2 IndexAddress;
	uint2 VertexLayout;
	uint2 Padding2;
};

#		define UTILITY_ORG_RESOURCES(X)         			X(SHARED, ConstantBuffer, Shared, 0) 			X(LATCH, UtilityOrgShadowMaskDraw, ShadowMaskDraw, 2)
#	endif
ORG_PUSH_BLOCK(UTILITY_ORG_RESOURCES(ORG_HANDLE))
UTILITY_ORG_RESOURCES(ORG_RESOURCE)
#	if defined(UTILITY_ORG_SCENE)
#		include "Common/OrgSceneDrawBindings.hlsli"
#	endif
#endif

#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/LodLandscape.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/DCLFObjects.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Skinned.hlsli"
#if defined(RENDER_SHADOWMASK) || defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB) || defined(RENDER_SHADOWMASKDPB)
#	define RENDER_SHADOWMASK_ANY
#endif
// A pulled point light's view clips its hemisphere with a clip distance (DCLFShadowVertex), the plane the engine's stage discards at:
// the value is linear over a triangle either way. So its opaque casters need no pixel stage and keep early depth testing.
#if defined(DCLF_PULLED) && defined(RENDER_SHADOWMAP_PB)
#	define DCLF_PARABOLA_CLIP
#endif
// Drawcall Limit Fix's depth-only draws of a technique without an alpha test: the pixel stage is compiled empty (main, below), so
// the vertex stage passes it nothing either. Both stages are built from one technique (ShaderPrograms::FindShadow), so both see this.
#if defined(DCLF_BINDLESS) && (defined(RENDER_SHADOWMAP) || defined(RENDER_DEPTH)) && !defined(ALPHA_TEST) && !defined(ADDITIONAL_ALPHA_MASK) && \
	(!defined(RENDER_SHADOWMAP_PB) || defined(DCLF_PARABOLA_CLIP)) && !defined(RENDER_SHADOWMASK_ANY) && !defined(DEBUG_SHADOWSPLIT) && !defined(DEBUG_COLOR) && \
	!defined(DEPTH_WRITE_DECALS) && !defined(STENCIL_ABOVE_WATER) && !(defined(DCLF_PULLED) && defined(RENDER_NORMAL)) && !defined(INTERIOR_WINDOW_CASTER)
#	define DCLF_EMPTY_PIXEL
#endif
// A pulled shadow view's alpha test, the plain kind: the pixel stage only discards. So it takes its reference flat from the vertex stage,
// does not take the upscaler's mip bias, and exports nothing (the view has no colour target). Foliage overdraws these views many times, so each of these is many wave's memory waits.
#if defined(DCLF_PULLED) && defined(RENDER_SHADOWMAP) && defined(ALPHA_TEST) && !defined(ADDITIONAL_ALPHA_MASK) && !defined(GRAYSCALE_TO_ALPHA) && \
	!defined(GRAYSCALE_MASK) && !defined(OPAQUE_EFFECT) && !defined(RENDER_SHADOWMASK_ANY) && !defined(DEBUG_SHADOWSPLIT) && !defined(DEBUG_COLOR)
#	define DCLF_SHADOW_ALPHA
#endif
// Drawcall Limit Fix's refraction draw (DrawPipelines::RequestRefraction, kRefractionTechnique): the pulled RENDER_NORMAL build,
// whose stages below replace the shadow views' pulled ones. One pipeline draws every refraction object: the technique's other variants
// (VC, SKINNED, RENDER_NORMAL_FALLOFF, RENDER_NORMAL_CLAMP, model-space normals, two-sidedness) are each draw's, from its object record
// (LightingConstants.h, kRecordRefraction*), and its inputs come from its own rows (the material row's diffuse, the refraction normal
// map, and TexcoordOffset; the shading row's refraction power and held fade) and the frame's LodFadeFrame.
#if defined(DCLF_PULLED) && defined(RENDER_NORMAL)
#	define DCLF_REFRACTION
static const uint kDCLFRefractionFalloff = 1u << 3;
static const uint kDCLFRefractionClamp = 1u << 4;
static const uint kDCLFRefractionNoNormals = 1u << 5;
static const uint kDCLFRefractionVertexColors = 1u << 6;
static const uint kDCLFRefractionTwoSided = 1u << 7;
#endif
#if defined(PSHADER) && (defined(INTERIOR_WINDOW_PANE) || defined(INTERIOR_WINDOW_CASTER) || defined(RENDER_SHADOWMASK))
#	include "Common/WindowShadow.hlsli"
#endif

#if defined(VSHADER)
struct VS_INPUT
{
	float4 PositionMS: POSITION0;

#	if defined(TEXTURE)
	float2 TexCoord: TEXCOORD0;
#	endif

#	if defined(NORMALS)
	float4 Normal: NORMAL0;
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
	float4 PositionCS: SV_POSITION0;

#if !(defined(RENDER_DEPTH) && defined(RENDER_SHADOWMASK_ANY)) && SHADOWFILTER != 2
#	if (defined(ALPHA_TEST) && ((!defined(RENDER_DEPTH) && !defined(RENDER_SHADOWMAP)) || defined(RENDER_SHADOWMAP_PB))) || defined(RENDER_NORMAL) || defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	float4 TexCoord0: TEXCOORD0;
#	endif

#	if defined(RENDER_NORMAL)
	float4 Normal: TEXCOORD1;
#	endif

#	if defined(RENDER_SHADOWMAP_PB)
	float3 TexCoord1: TEXCOORD2;
#	elif defined(ALPHA_TEST) && (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP))
	float4 TexCoord1: TEXCOORD2;
#	elif defined(ADDITIONAL_ALPHA_MASK)
	float2 TexCoord1: TEXCOORD2;
#	endif

#	if defined(LOCALMAP_FOGOFWAR)
	float Alpha: TEXCOORD3;
#	endif

#	if defined(RENDER_SHADOWMASK_ANY)
	float4 PositionMS: TEXCOORD5;
#	endif

#	if defined(ALPHA_TEST) && defined(VC) && defined(RENDER_SHADOWMASK_ANY)
	float2 Alpha: TEXCOORD4;
#	elif (defined(ALPHA_TEST) && defined(VC) && !defined(TREE_ANIM)) || defined(RENDER_SHADOWMASK_ANY)
	float Alpha: TEXCOORD4;
#	endif

#	if defined(DEBUG_SHADOWSPLIT)
	float Depth: TEXCOORD2;
#	endif
#endif
#if defined(DCLF_PULLED)
	// The draw's diffuse descriptor and object word, for the pixel stage of a pulled draw (DCLF_PULLED, below).
	nointerpolation uint2 DCLFDraw: TEXCOORD7;
#	if defined(DCLF_SHADOW_ALPHA)
	nointerpolation float DCLFAlphaRef: TEXCOORD8;
#	endif
	// The view's depth clipping, as its viewport's depth range would have it (DCLFDepthRange, below), and a point light's hemisphere.
#	if defined(DCLF_PARABOLA_CLIP)
	float3 DCLFClip: SV_ClipDistance0;
#	else
	float2 DCLFClip: SV_ClipDistance0;
#	endif
#endif
#if defined(DCLF_REFRACTION)
	// The draw's diffuse's sampler, from its material row (DCLFMaterialSamplerIndex).
	nointerpolation uint DCLFRefractionSampler: TEXCOORD6;
#endif
#if defined(INTERIOR_WINDOW_PANE)
	float ClipDistance: SV_ClipDistance0;
#endif
// DCLF_PULLED holds TEXCOORD7 for DCLFDraw, so its window casters (a sun cascade's, while it has window entries) pass the clip depth on
// TEXCOORD9, and their view's caster entry map on TEXCOORD10: its heap index and its texels per pixel of the view (DCLFDepthRange.zw, below).
#if (defined(RENDER_SHADOWMAP) || defined(INTERIOR_WINDOW_CASTER)) && !defined(RENDER_SHADOWMAP_PB) && !defined(INTERIOR_WINDOW_PANE) && !defined(DCLF_PULLED)
	float2 CasterClipZW: TEXCOORD7;
#elif defined(INTERIOR_WINDOW_PANE)
	nointerpolation uint TransmitOnly: TEXCOORD7;
#elif defined(DCLF_PULLED) && defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
	float2 CasterClipZW: TEXCOORD9;
	nointerpolation uint2 DCLFWindowEntries: TEXCOORD10;
#endif
};

#if defined(VSHADER) && (!defined(UTILITY_ORG) || defined(UTILITY_ORG_SCENE))
#	if defined(UTILITY_ORG_SCENE)
// The ORG build's constants, from the draw's latch (UtilityOrgSceneDraw).
static float4 HighDetailRange = SceneDraw.VSTechnique[0];
static float2 ParabolaParam = SceneDraw.VSTechnique[1].xy;
static float4 TexcoordOffset = SceneDraw.VSMaterial[0];
static float4 ShadowFadeParam = SceneDraw.VSGeometry[0];
static row_major float4x4 World = float4x4(SceneDraw.VSGeometry[1], SceneDraw.VSGeometry[2], SceneDraw.VSGeometry[3], SceneDraw.VSGeometry[4]);
static float4 EyePos = SceneDraw.VSGeometry[5];
static float4 WaterParams = SceneDraw.VSGeometry[6];
static float4 TreeParams = SceneDraw.VSGeometry[7];
#	else
cbuffer PerTechnique : register(b0)
{
	float4 HighDetailRange : packoffset(c0);  // loaded cells center in xy, size in zw
	float2 ParabolaParam : packoffset(c1);    // inverse radius in x, y is 1 for forward hemisphere or -1 for backward hemisphere
#	if defined(DCLF_BINDLESS)
	// Drawcall Limit Fix, per shadow view: the main camera's eye minus this view's, which turns the
	// records' eye-relative transforms into this camera's (engine notes: shadow maps).
	float4 DCLFEyeDelta : packoffset(c2);
#	endif
#	if defined(DCLF_PULLED)
	// The view's viewport depth range (min, max - min): the engine's, which changes from frame to frame for some views. The
	// pulled stage applies it, and the draw's viewport is [0, 1], so the view's recording does not change with it. z and w are the
	// caster entry map of a sun view (INTERIOR_WINDOW_CASTER).
	float4 DCLFDepthRange : packoffset(c3);
#	endif
};

#	if defined(DCLF_PULLED)
static float4 TexcoordOffset;  // the draw's material row's (DCLF_PULLED, below)
#	else
cbuffer PerMaterial : register(b1)
{
	float4 TexcoordOffset : packoffset(c0);
};
#	endif

cbuffer PerGeometry : register(b2)
{
	float4 ShadowFadeParam : packoffset(c0);
#	if !defined(DCLF_BINDLESS)
	row_major float4x4 World : packoffset(c1);
#	endif
	float4 EyePos : packoffset(c5);
	float4 WaterParams : packoffset(c6);
#	if !defined(DCLF_BINDLESS)
	float4 TreeParams : packoffset(c7);
#	endif
};
#	endif  // UTILITY_ORG_SCENE

#if defined(DCLF_PULLED)
// Set by main from the draw's object (DCLF_PULLED, below), as the DCLF_BINDLESS build's statics.
static precise row_major float4x4 World;
static float4 TreeParams;
// A shadow view's draw: whether it is skinned, which a SKINNED build decides per draw (CanonicalShadowTechnique compiles every
// shadow caster's with SKINNED, the draw's technique in its sequence: DCLFShadowVertex). True elsewhere: the build's define decides.
static bool DCLFDrawSkinned = true;
#elif defined(DCLF_BINDLESS)
// Drawcall Limit Fix draws the shadow views indirectly: every object of a view shares one pipeline and
// one PerGeometry block, so the values that differ between them come from the per-object record instead
// (Common/DCLFObjects.hlsli). World is absolute in the record and made relative here to the drawing
// view's own eye, the view's VS_PerFrame CameraPosAdjust - the engine's own Utility World is relative to
// whichever camera is drawing (engine notes: shadow maps).
static precise row_major float4x4 World = float4x4(
	DCLFPlacements[DCLFObjectIndex].World[0] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.x),
	DCLFPlacements[DCLFObjectIndex].World[1] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.y),
	DCLFPlacements[DCLFObjectIndex].World[2] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.z),
	float4(0, 0, 0, 1));
static float4 TreeParams = DCLFTreeParamsOf(DCLFObjectIndex);
#endif

float2 SmoothSaturate(float2 value)
{
	return value * value * (3 - 2 * value);
}

// Tree Wind binds its wind block and vertex data only for the engine's draws, so Drawcall Limit Fix's and ORG's draws build without it.
#	if defined(TREE_WIND) && defined(VC) && !defined(TREE_ANIM) && !defined(LOD_LANDSCAPE) && !defined(SKINNED) && !defined(DCLF_PULLED) && !defined(UTILITY_ORG_SCENE)
#		define TREE_WIND_VS
#		include "TreeWind/TreeWind.hlsli"
#	endif

// ORG and Drawcall Limit Fix builds bind no terrain virtual texture here. Drawcall Limit Fix's depth pass draws LOD land with
// Lighting.hlsl, and its shadow views keep the mesh's heights, as RENDER_SHADOWMAP does.
#	if defined(EM_TERRAIN_VT) && defined(LOD_LANDSCAPE) && !defined(RENDER_SHADOWMAP) && !defined(DCLF_BINDLESS) && !defined(CS_ORG_BINDLESS)
#		define EM_LOD_TERRAIN_VS
#		include "ExtendedMaterials/ExtendedMaterialsLodTerrain.hlsli"
#	endif

#	if defined(DCLF_PULLED)
VS_OUTPUT DCLFShade(VS_INPUT input)
#	elif defined(UTILITY_ORG_SCENE)
VS_OUTPUT UtilityOrgSceneShade(VS_INPUT input)
#	elif defined(TREE_WIND_VS)
VS_OUTPUT main(VS_INPUT input, uint vertexID : SV_VertexID)
#	else
VS_OUTPUT main(VS_INPUT input)
#	endif
{
	VS_OUTPUT vsout;

#	if (defined(RENDER_DEPTH) && defined(RENDER_SHADOWMASK_ANY)) || SHADOWFILTER == 2
	vsout.PositionCS.xy = input.PositionMS.xy;
#		if defined(RENDER_SHADOWMASKDPB) || defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB)
	vsout.PositionCS.z = ShadowFadeParam.z;
#		else
	vsout.PositionCS.z = HighDetailRange.x;
#		endif
	vsout.PositionCS.w = 1;
#	elif defined(STENCIL_ABOVE_WATER)
	vsout.PositionCS.y = WaterParams.x * 2 + input.PositionMS.y;
	vsout.PositionCS.xzw = input.PositionMS.xzw;
#	else

	precise float4 positionMS = float4(input.PositionMS.xyz, 1.0);
	DXC_PRECISE float4 positionCS = float4(0, 0, 0, 0);

	float3 normalMS = float3(1, 1, 1);
#		if defined(NORMALS)
	normalMS = input.Normal.xyz * 2 - 1;
#		endif

#		if defined(VC) && defined(NORMALS) && defined(TREE_ANIM)
	float2 treeTmp1 = SmoothSaturate(abs(2 * frac(float2(0.1, 0.25) * (TreeParams.w * TreeParams.y * TreeParams.x) + dot(input.PositionMS.xyz, 1.0.xxx) + 0.5) - 1));
	float normalMult = (treeTmp1.x + 0.1 * treeTmp1.y) * (input.Color.w * TreeParams.z);
	positionMS.xyz += normalMS.xyz * normalMult;
#		endif

#		if defined(TREE_WIND_VS)
	// Same offset as Lighting.hlsl, so depth and shadow passes match the swaying trees
	if (TreeWind::IsEnabled()) {
		float nearScale = TreeWind::GetNearScale(float3x4(World[0], World[1], World[2]), input.PositionMS.xyz);
		positionMS.xy += TreeWind::GetOffset(input.PositionMS.xyz, TreeWind::Wind.x, vertexID, nearScale);
	}
#		endif

#		if defined(EM_LOD_TERRAIN_VS)
	// Mirrors Lighting.hlsl's LOD land snap, so the depth prepass matches the colour pass: a colour pass below the
	// prepass depth fails its depth test and leaves holes.
	positionMS.z += LodTerrainSnap(mul(World, positionMS).xyz, LodTerrainEye) * rcp(World[2][2]);
#		endif
#		if defined(LOD_LANDSCAPE)
	positionMS = LodLandscape::AdjustLodLandscapeVertexPositionMS(positionMS, World, HighDetailRange);
#		endif

#		if defined(SKINNED)
	precise float4 positionWS = 0;
	precise int4 boneIndices = 765.01.xxxx * input.BoneIndices.xyzw;
#			if defined(DCLF_PULLED)
	[branch] if (!DCLFDrawSkinned) {
		precise float4x4 modelViewProj = mul(FrameBuffer::CameraViewProj, World);
		positionCS = mul(modelViewProj, positionMS);
		positionWS = mul(World, positionMS);
	} else {
#			endif

#			if defined(DCLF_BINDLESS)
	// The rows are absolute: the pivot is this view's eye.
	float3x4 worldMatrix = Skinned::GetBoneTransformMatrixBindless(DCLFObjects[DCLFObjectIndex].DCLFBoneOffset, DCLFObjects[DCLFObjectIndex].DCLFBoneRows, boneIndices, FrameBuffer::CameraPosAdjust.xyz, input.BoneWeights);
#			else
	float3x4 worldMatrix = Skinned::GetBoneTransformMatrix(Bones, boneIndices, FrameBuffer::CameraPosAdjust.xyz, input.BoneWeights);
#			endif
	positionWS = float4(mul(positionMS, transpose(worldMatrix)), 1);

	positionCS = mul(FrameBuffer::CameraViewProj, positionWS);
#			if defined(DCLF_PULLED)
	}
#			endif
#		else
	precise float4x4 modelViewProj = mul(FrameBuffer::CameraViewProj, World);
	positionCS = mul(modelViewProj, positionMS);
#		endif

#		if defined(RENDER_SHADOWMAP) && !defined(RENDER_SHADOWMAP_PB) && (!defined(DCLF_PULLED) || defined(INTERIOR_WINDOW_CASTER))
	vsout.CasterClipZW = positionCS.zw;
#		endif
#		if defined(RENDER_SHADOWMAP) && defined(RENDER_SHADOWMAP_CLAMPED)
#			if defined(DCLF_BINDLESS) && defined(DCLF_PULLED)
	// The sun trace's shot set (SunWatch.cpp; DCLFEyeDelta.w set to 1, 2 or 3): a vertex above the near plane leaves five bits of its
	// object's slot in its depth in place of 0: bits 0-4, 5-9 or 10-14, in 32 steps of 7/256 across 1/32 of the depth range, offset by a
	// 32nd per mode. The mask's map thumbnails then show which object a flattened caster is.
	// At 4 (the map watch) one render names the caster: a flattened vertex takes its whole slot, below half of the depth range, and every
	// other depth moves to the upper half.
	if (DCLFEyeDelta.w > 3.5) {
		if (positionCS.z <= 0)
			positionCS.z = ((DCLFObjectIndex & 32767) + 0.5) / 65536.0 * positionCS.w;
		else
			positionCS.z = 0.5 * (positionCS.z + positionCS.w);
	} else if (DCLFEyeDelta.w > 0.5 && positionCS.z <= 0) {
		uint traceMode = uint(DCLFEyeDelta.w + 0.5);
		uint traceBits = (DCLFObjectIndex >> (5 * (traceMode - 1))) & 31;
		positionCS.z = ((traceMode - 1) + (traceBits * 7 + 4) / 256.0) / 32.0 * positionCS.w;
	}
#			endif
	positionCS.z = max(0, positionCS.z);
#		endif

#		if defined(LOD_LANDSCAPE)
	vsout.PositionCS = LodLandscape::AdjustLodLandscapeVertexPositionCS(positionCS);
#		elif defined(RENDER_SHADOWMAP_PB)
	float3 positionCSPerspective = positionCS.xyz / positionCS.w;
	float3 shadowDirection = normalize(normalize(positionCSPerspective) + float3(0, 0, ParabolaParam.y));
	vsout.PositionCS.xy = shadowDirection.xy / shadowDirection.z;
	vsout.PositionCS.z = ParabolaParam.x * length(positionCSPerspective);
	vsout.PositionCS.w = positionCS.w;
#		else
	vsout.PositionCS = positionCS;
#		endif

#		if defined(RENDER_NORMAL)
	float3 normalVS = float3(1, 1, 1);
#			if defined(SKINNED)
#				if defined(DCLF_BINDLESS)
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrixBindless(DCLFObjects[DCLFObjectIndex].DCLFBoneOffset, DCLFObjects[DCLFObjectIndex].DCLFBoneRows, boneIndices, input.BoneWeights);
#				else
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrix(Bones, boneIndices, input.BoneWeights);
#				endif
	normalMS = normalize(mul(normalMS, transpose(boneRSMatrix)));
	normalVS = mul(FrameBuffer::CameraView, float4(normalMS, 0)).xyz;
#			else
	normalVS = mul(mul(FrameBuffer::CameraView, World), float4(normalMS, 0)).xyz;
#			endif
#			if defined(RENDER_NORMAL_CLAMP)
	normalVS = max(min(normalVS, 0.1), -0.1);
#			endif
	vsout.Normal.xyz = normalVS;

#			if defined(VC)
	vsout.Normal.w = input.Color.w;
#			else
	vsout.Normal.w = 1;
#			endif

#		endif

#		if (defined(ALPHA_TEST) && ((!defined(RENDER_DEPTH) && !defined(RENDER_SHADOWMAP)) || defined(RENDER_SHADOWMAP_PB))) || defined(RENDER_NORMAL) || defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	float4 texCoord = float4(0, 0, 1, 1);
	texCoord.xy = input.TexCoord * TexcoordOffset.zw + TexcoordOffset.xy;

#			if defined(RENDER_NORMAL)
	texCoord.z = max(1, 0.0013333333 * positionCS.z + 0.8);

	float falloff = 1;
#				if defined(RENDER_NORMAL_FALLOFF)
#					if defined(SKINNED)
	falloff = dot(normalMS, normalize(EyePos.xyz - positionWS.xyz));
#					else
	falloff = dot(normalMS, normalize(EyePos.xyz - positionMS.xyz));
#					endif
#				endif
	texCoord.w = EyePos.w * falloff;
#			endif

	vsout.TexCoord0 = texCoord;
#		endif

#		if defined(RENDER_SHADOWMAP_PB)
	vsout.TexCoord1.x = ParabolaParam.x * length(positionCSPerspective);
	vsout.TexCoord1.y = positionCS.w;
	precise float parabolaParam = ParabolaParam.y * positionCS.z;
	vsout.TexCoord1.z = parabolaParam * 0.5 + 0.5;
#		elif defined(ALPHA_TEST) && (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP))
	float4 texCoord1 = float4(0, 0, 0, 0);
	texCoord1.xy = positionCS.zw;
	texCoord1.zw = input.TexCoord * TexcoordOffset.zw + TexcoordOffset.xy;

	vsout.TexCoord1 = texCoord1;
#		elif defined(ADDITIONAL_ALPHA_MASK)
	vsout.TexCoord1 = positionCS.zw;
#		elif defined(DEBUG_SHADOWSPLIT)
	vsout.Depth = positionCS.z;
#		endif

#		if defined(RENDER_SHADOWMASK_ANY)
	vsout.Alpha.x = 1 - pow(saturate(dot(positionCS.xyz, positionCS.xyz) / ShadowFadeParam.x), 8);

#			if defined(SKINNED)
	vsout.PositionMS.xyz = positionWS.xyz;
#			else
	vsout.PositionMS.xyz = positionMS.xyz;
#			endif
	vsout.PositionMS.w = positionCS.z;
#		endif

#		if (defined(ALPHA_TEST) && defined(VC)) || defined(LOCALMAP_FOGOFWAR)
#			if defined(RENDER_SHADOWMASK_ANY)
	vsout.Alpha.y = input.Color.w;
#			elif !defined(TREE_ANIM)
	vsout.Alpha.x = input.Color.w;
#			endif
#		endif

#	endif

#	if defined(OFFSET_DEPTH)
	vsout.PositionCS.z += 10.0;
#	endif

	return vsout;
}

#	if defined(DCLF_PULLED) && !defined(DCLF_REFRACTION)
// Drawcall Limit Fix's shadow views draw with plain indirect draws (ShadowViewPass): one per pipeline, which cannot bind a
// vertex buffer, or push data, per draw. So this stage reads its draw's sequence (BuildDrawsCS: DrawSequence, at
// DCLFSequencesAddress + its instance's stride), and through it the draw's object word, material row and geometry. The draw
// is indexed from the index pool (IndexPool), with no vertex offset, so the stage's vertex index is the geometry's own,
// and the stage loads the attributes at it, decoded as the engine's input layout for the pipeline's vertex layout has them
// (VertexInput.cpp, BuildVertexElements), with Common/DCLFObjects.hlsli's DCLFAttribute.

VS_OUTPUT DCLFShadowVertex(uint index, uint a_instance)
{
	const DeviceRef sequence = DCLFDrawSequence(a_instance);
	const uint4 rows = DCLFSequenceShadowRows(sequence);  // the draw's key slot's vertex layout, the material row's ref
	DCLFObjectWord = DCLFSequenceObjectWord(sequence);
	// The draw's own (BuildDrawsCS: a shadow view's slot layouts), so a bucket draws casters of every layout; the call's pushed one
	// for a slot the latch's table did not hold yet.
	DCLFDrawVertexLayout = any(rows.xy != 0) ? rows.xy : DCLFVertexLayout;
	// The draw's caster technique (bit 31: present; BuildDrawsCS's slot table), which decides what the canonical build's SKINNED and
	// VC take per draw; absent, the build's defines.
	const uint drawTechnique = DeviceLoad(uint, sequence);
	const bool known = (drawTechnique & 0x80000000u) != 0;
	DCLFDrawSkinned = !known || (drawTechnique & 0x4u) != 0;
	const uint4 vertexBuffer = DeviceLoad(uint4, DeviceRefAdd(sequence, 24));  // ref, size, stride
	const uint4 streamBuffer = DeviceLoad(uint4, DeviceRefAdd(sequence, 40));
	const DeviceRef materialRow = rows.zw;

	DCLFStream first, second;
	first.address = vertexBuffer.xy;
	first.stride = vertexBuffer.w;
	second.address = streamBuffer.xy;
	second.stride = streamBuffer.w;
	DCLFStreamsAt(index, first, second);

	VS_INPUT input;
#		if defined(STENCIL_ABOVE_WATER)
	input.PositionMS = asfloat(DeviceLoad(uint4, DCLFAttribute(0, first, second)));
#		else
	// Only xyz is read (DCLFShade makes w 1).
	input.PositionMS = float4(asfloat(DeviceLoad(uint3, DCLFAttribute(0, first, second))), 1);
#		endif
#		if defined(TEXTURE)
	input.TexCoord = DCLFHalf2(DeviceLoad(uint, DCLFAttribute(1, first, second)));
#		endif
#		if defined(NORMALS)
	input.Normal = DCLFUnorm4(DeviceLoad(uint, DCLFAttribute(3, first, second)));
	input.Bitangent = DCLFUnorm4(DeviceLoad(uint, DCLFAttribute(4, first, second)));
#		endif
#		if defined(VC)
	// A draw without vertex colours: alpha 1, which the alpha test's multiply leaves as it is.
	input.Color = float4(1, 1, 1, 1);
	[branch] if (!known || (drawTechnique & 0x1u) != 0)
		input.Color = DCLFUnorm4(DeviceLoad(uint, DCLFAttribute(5, first, second)));
#		endif
#		if defined(SKINNED)
	input.BoneWeights = 0;
	input.BoneIndices = 0;
	[branch] if (DCLFDrawSkinned) {
		const DeviceRef skinning = DCLFAttribute(6, first, second);
		const uint2 weights = DeviceLoad(uint2, skinning);
		input.BoneWeights = float4(DCLFHalf2(weights.x), DCLFHalf2(weights.y));
		input.BoneIndices = DCLFUnorm4(DeviceLoad(uint, DeviceRefAdd(skinning, 8)));
	}
#		endif

	// What the DCLF_BINDLESS build's statics hold, from this draw's object and material row.
	World = float4x4(
		DCLFPlacements[DCLFObjectIndex].World[0] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.x),
		DCLFPlacements[DCLFObjectIndex].World[1] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.y),
		DCLFPlacements[DCLFObjectIndex].World[2] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.z),
		float4(0, 0, 0, 1));
	TreeParams = DCLFTreeParamsOf(DCLFObjectIndex);
	TexcoordOffset = asfloat(DeviceLoad(uint4, materialRow));

	VS_OUTPUT vsout = DCLFShade(input);
	// The viewport's depth transform, here: z' = min * w + z * (max - min) under a [0, 1] viewport is the window depth the view's
	// own viewport gives (depth bias applies after it either way), and the clip distances keep its clipping, z in [0, w]
	// before the transform (the views' rasterizer states clip depth, never clamp it: DrawPipelines::ShadowRasterStateId).
	const float clipZ = vsout.PositionCS.z;
#		if defined(DCLF_PARABOLA_CLIP)
	vsout.DCLFClip = float3(clipZ, vsout.PositionCS.w - clipZ, vsout.TexCoord1.z);
#		else
	vsout.DCLFClip = float2(clipZ, vsout.PositionCS.w - clipZ);
#		endif
	vsout.PositionCS.z = DCLFDepthRange.x * vsout.PositionCS.w + clipZ * DCLFDepthRange.y;
#		if defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
	// Interior Sun: the heap index of the view's own window entry map, or ~0 on a frame that drew none.
	vsout.DCLFWindowEntries = asuint(DCLFDepthRange.zw);
#		endif
	// The pixel stage's: the diffuse's descriptor (the shadow material row's, kShadowRowDiffuseOffset) and the object word; nothing for
	// an empty one (DCLF_EMPTY_PIXEL).
#		if defined(DCLF_EMPTY_PIXEL)
	vsout.DCLFDraw = uint2(0, 0);
#		else
	vsout.DCLFDraw = uint2(DeviceLoad(uint, DeviceRefAdd(materialRow, 16)), DCLFObjectWord);
#			if defined(DCLF_SHADOW_ALPHA)
	vsout.DCLFAlphaRef = DCLFObjects[DCLFObjectIndex].AlphaTestRef;
#			endif
#		endif
	return vsout;
}

// The draw's lookups (its sequence, rows, object, geometry) keyed on a wave-uniform instance: each pass of the loop takes the first
// active lane's draw and the lanes of that draw, so the loads are the draw's, not each lane's (one pass unless a wave mixes draws).
VS_OUTPUT main(uint index : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT)
{
	DCLF_ADD_START_INSTANCE(a_instance);
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	// At most a wave's lanes of passes: on the last, every lane still waiting takes its own draw, unkeyed, rather than loop until
	// the device is lost (a miscompiled exit). One call site: a second inlined copy of the stage makes the pass many times slower
	// on NVIDIA D3D12. The exit is one unsigned compare: an `||` of equalities around it miscompiles on AMD RDNA2 (AGENTS.md).
	[loop] for (uint pass = 0; pass < 64; ++pass) {
		const uint drawInstance = WaveReadLaneFirst(a_instance);
		[branch] if (min(drawInstance ^ a_instance, 63u - pass) == 0u) {
			const bool last = pass == 63u;
			vsout = DCLFShadowVertex(index, last ? a_instance : drawInstance);
			break;
		}
	}
	return vsout;
}
#	elif defined(DCLF_REFRACTION)
// DCLF's refraction draw (the forward site's refraction view): a plain indexed draw over the refraction range, each draw a pooled sequence its
// instance names (BuildDrawsCS: StoreShadowSequence's), whose rows are a main draw's: the pipeline row's vertex layout, the material
// row's TexcoordOffset (Lighting's PerMaterial c2, the same texCoordOffset and texCoordScale BSUtilityShader::SetupMaterial writes) and
// its diffuse (t0), which is the refraction normal map BSUtilityShader binds as TexNormalSampler for RENDER_NORMAL. The draw's push
// data names the frame's LodFadeFrame (DCLFMaterialRowsAddress) in place of the shadow views' material rows.
//
// The engine's stage (above), per draw: EyePos.w is the property's refraction LOD fade (+0x104, which GetRenderPasses writes from
// fRefractionLODFadeStart/End and the fade node's metric, and past whose end it registers nothing), here computed from the frame's
// camera as the Lighting draws compute their envmap fade (Lighting.hlsl, DCLFLodMetric); with RENDER_NORMAL_FALLOFF, EyePos.xyz is the
// camera in the geometry's model space (BSUtilityShader::SetupGeometry: its world transform inverted). RefractionPower, a pixel
// constant multiplying TexCoord0.w, is folded into TexCoord0.w here.
float DCLFRefractionFloat(DeviceRef a_frame, uint a_float) { return asfloat(DeviceLoad(uint, DeviceRefAdd(a_frame, 4u * a_float), 4)); }

VS_OUTPUT DCLFRefractionVertex(uint index, uint a_instance)
{
	const DeviceRef sequence = DCLFDrawSequence(a_instance);
	const uint4 rows = DCLFSequenceRows(sequence);  // the pipeline row's ref, the material row's
	DCLFObjectWord = DCLFSequenceObjectWord(sequence);
	DCLFPipelineRowAddress = rows.xy;
	DCLFMaterialRowAddress = rows.zw;
	DCLFDrawVertexLayout = DCLFPipelineVertexLayout();  // the draw's slot's (one pipeline draws every layout)
	const uint4 vertexBuffer = DeviceLoad(uint4, DeviceRefAdd(sequence, 24));  // ref, size, stride
	const uint4 streamBuffer = DeviceLoad(uint4, DeviceRefAdd(sequence, 40));
	DCLFStream first, second;
	first.address = vertexBuffer.xy;
	first.stride = vertexBuffer.w;
	second.address = streamBuffer.xy;
	second.stride = streamBuffer.w;
	DCLFStreamsAt(index, first, second);

	const uint object = DCLFObjectIndex;
	const uint flags = DCLFObjects[object].DCLFRecordFlags;
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	vsout.DCLFClip = float2(1, 1);

	// The refraction LOD fade (EyePos.w): FUN_14147c470 at the fade node's metric, while the node's LOD fades apply (LodFadeNodeOf);
	// else the property's, as it holds it (the shading row's MaterialData.x). Past the end the engine registers no pass: no draw.
	// LodFadeFrame (LightingDescriptors.h), in the frame constants: the push word is the layout's device address on Vulkan, and its
	// ref on D3D12, where no layout reads it.
#		if defined(__spirv__)
	const DeviceRef lodFrame = DCLFRefFromBacking(kDCLFBackingFrameConstants, DCLFMaterialRowsAddress);
#		else
	const DeviceRef lodFrame = DCLFMaterialRowsAddress;
#		endif
	const float4 fadeNode = DCLFPlacements[object].LodFadeNode;
	float fade = DCLFShading[object].MaterialData.x;
	const float3 eye = float3(DCLFRefractionFloat(lodFrame, 0), DCLFRefractionFloat(lodFrame, 1), DCLFRefractionFloat(lodFrame, 2));
	if (DCLFRefractionFloat(lodFrame, 28) != 0 && fadeNode.w >= 0.0 && fadeNode.w < 16.0) {
		const uint type = uint(fadeNode.w) & 0xFu;
		float metric = DCLFRefractionFloat(lodFrame, 10);  // the override
		if (DCLFRefractionFloat(lodFrame, 11) == 0) {
			const float divisor = DCLFRefractionFloat(lodFrame, 12 + type);
			const float scale = divisor > 0 ? DCLFRefractionFloat(lodFrame, 3) / divisor : DCLFRefractionFloat(lodFrame, 9);
			metric = length(fadeNode.xyz - eye) * scale * DCLFRefractionFloat(lodFrame, 8);
		}
		const float start = DCLFRefractionFloat(lodFrame, 29), end = DCLFRefractionFloat(lodFrame, 30);
		if (end < metric) {
			vsout.PositionCS = float4(0, 0, -1, 1);  // outside the clip volume: no draw, as the engine's no pass
			return vsout;
		}
		fade = metric <= start ? 1 : saturate((metric - end) / (start - end));
	}

	precise float4 positionMS = float4(asfloat(DeviceLoad(uint3, DCLFAttribute(0, first, second))), 1.0);
	const float2 texCoord = DCLFHalf2(DeviceLoad(uint, DCLFAttribute(1, first, second)));
	// Normals unless model-space normals (the technique's Normals | BinormalTangent), whose stage reads (1, 1, 1).
	float3 normalMS = float3(1, 1, 1);
	if ((flags & kDCLFRefractionNoNormals) == 0)
		normalMS = DCLFUnorm4(DeviceLoad(uint, DCLFAttribute(3, first, second))).xyz * 2 - 1;
	const float vertexAlpha = (flags & kDCLFRefractionVertexColors) != 0 ? DCLFUnorm4(DeviceLoad(uint, DCLFAttribute(5, first, second))).w : 1;

	World = float4x4(
		DCLFPlacements[object].World[0] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.x),
		DCLFPlacements[object].World[1] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.y),
		DCLFPlacements[object].World[2] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.z),
		float4(0, 0, 0, 1));
	// EyePos.xyz with RENDER_NORMAL_FALLOFF: the camera in model space (the world transform's inverse; NiTransform's scale is uniform).
	const float3x3 rotateScale = (float3x3)World;
	const float3 eyeRelative = eye - FrameBuffer::CameraPosAdjust.xyz - float3(World[0].w, World[1].w, World[2].w);
	const float3 eyeMS = mul(eyeRelative, rotateScale) / max(dot(rotateScale[0], rotateScale[0]), 1e-12);

	float4 positionCS;
	float3 normalVS;
	float falloff = 1;
	if (DCLFObjects[object].DCLFBoneRows != 0) {
		const DeviceRef skinning = DCLFAttribute(6, first, second);
		const uint2 weightWords = DeviceLoad(uint2, skinning);
		const float4 boneWeights = float4(DCLFHalf2(weightWords.x), DCLFHalf2(weightWords.y));
		precise int4 boneIndices = 765.01.xxxx * DCLFUnorm4(DeviceLoad(uint, DeviceRefAdd(skinning, 8)));
		const uint boneOffset = DCLFObjects[object].DCLFBoneOffset;
		// The rows are absolute: the pivot is the camera's posAdjust.
		float3x4 worldMatrix = Skinned::GetBoneTransformMatrixBindless(boneOffset, DCLFObjects[object].DCLFBoneRows, boneIndices, FrameBuffer::CameraPosAdjust.xyz, boneWeights);
		precise float4 positionWS = float4(mul(positionMS, transpose(worldMatrix)), 1);
		positionCS = mul(FrameBuffer::CameraViewProj, positionWS);
		const float3x3 boneRSMatrix = Skinned::GetBoneRSMatrixBindless(boneOffset, DCLFObjects[object].DCLFBoneRows, boneIndices, boneWeights);
		normalMS = normalize(mul(normalMS, transpose(boneRSMatrix)));
		normalVS = mul(FrameBuffer::CameraView, float4(normalMS, 0)).xyz;
		if ((flags & kDCLFRefractionFalloff) != 0)
			falloff = dot(normalMS, normalize(eyeMS - positionWS.xyz));
	} else {
		precise float4x4 modelViewProj = mul(FrameBuffer::CameraViewProj, World);
		positionCS = mul(modelViewProj, positionMS);
		normalVS = mul(mul(FrameBuffer::CameraView, World), float4(normalMS, 0)).xyz;
		if ((flags & kDCLFRefractionFalloff) != 0)
			falloff = dot(normalMS, normalize(eyeMS - positionMS.xyz));
	}
	if ((flags & kDCLFRefractionClamp) != 0)
		normalVS = max(min(normalVS, 0.1), -0.1);
	vsout.PositionCS = positionCS;
	vsout.Normal = float4(normalVS, vertexAlpha);
	const float4 texcoordOffset = DCLFRowFloat4(DCLFMaterialRowAddress, 32);  // Lighting's PerMaterial TexcoordOffset (c2)
	vsout.TexCoord0 = float4(texCoord * texcoordOffset.zw + texcoordOffset.xy, max(1, 0.0013333333 * positionCS.z + 0.8),
		fade * falloff * DCLFShading[object].MaterialData.w);
	// The pixel stage's: the diffuse's descriptor and sampler (the material row's t0, s0) and the object word.
	vsout.DCLFDraw = uint2(DCLFMaterialTextureIndex(0), DCLFObjectWord);
	vsout.DCLFRefractionSampler = DCLFMaterialSamplerIndex(0);
	return vsout;
}

// Keyed on a wave-uniform instance, as the shadow views' main is.
VS_OUTPUT main(uint index : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT)
{
	DCLF_ADD_START_INSTANCE(a_instance);
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	// At most a wave's lanes of passes: on the last, every lane still waiting takes its own draw, unkeyed, rather than loop until
	// the device is lost (a miscompiled exit). One call site: a second inlined copy of the stage makes the pass many times slower
	// on NVIDIA D3D12. The exit is one unsigned compare: an `||` of equalities around it miscompiles on AMD RDNA2 (AGENTS.md).
	[loop] for (uint pass = 0; pass < 64; ++pass) {
		const uint drawInstance = WaveReadLaneFirst(a_instance);
		[branch] if (min(drawInstance ^ a_instance, 63u - pass) == 0u) {
			const bool last = pass == 63u;
			vsout = DCLFRefractionVertex(index, last ? a_instance : drawInstance);
			break;
		}
	}
	return vsout;
}
#	endif
#endif

#if defined(VSHADER) && defined(UTILITY_ORG_SCENE)
#	define DCLF_PULLED_VERTICES
#	include "Common/DCLFVertexPull.hlsli"

// The scene build's vertex stage: the draw's vertex pulled as the input assembler reads it (its 16-bit index, then its
// attributes as the engine's input layout for the draw's vertex layout decodes them), then the engine's stage (UtilityOrgSceneShade).
VS_OUTPUT main(uint a_vertexID: SV_VertexID)
{
	DCLFDrawVertexLayout = SceneDraw.VertexLayout;
	const uint indexNumber = SceneDraw.FirstIndex + a_vertexID;
	const uint indexWord = DeviceLoad(uint, DeviceRefAdd(SceneDraw.IndexAddress, (indexNumber * 2) & ~3u));
	const uint index = (indexNumber & 1) ? (indexWord >> 16) : (indexWord & 0xFFFF);
	DCLFStream first = { SceneDraw.VertexAddress, SceneDraw.VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	DCLFStreamsAt(index, first, second);
	VS_INPUT input;
	input.PositionMS = float4(DCLFPullPosition(first, second).xyz, 1);
#	if defined(TEXTURE)
	input.TexCoord = DCLFPullHalf2(1, first, second);
#	endif
#	if defined(NORMALS)
	input.Normal = DCLFPullUnorm4(3, 0, first, second);
	input.Bitangent = DCLFPullUnorm4(4, 0, first, second);
#	endif
#	if defined(VC)
	input.Color = DCLFPullUnorm4(5, 0, first, second);
#	endif
#	if defined(SKINNED)
	input.BoneWeights = DCLFPullHalf4(6, first, second);
	input.BoneIndices = DCLFPullUnorm4(6, 8, first, second);
#	endif
	return UtilityOrgSceneShade(input);
}
#elif defined(VSHADER) && defined(UTILITY_ORG)
#	define DCLF_PULLED_VERTICES
#	include "Common/DCLFVertexPull.hlsli"

// The ORG build's vertex stage: the engine's screen quad (ImageSpaceManager's, which every shadow mask pass draws), its vertex pulled as
// the input assembler reads it (its 16-bit index, then its position), placed as the D3D11 stage places it. The depth the D3D11 stage
// writes is not read: the pass has no depth target.
VS_OUTPUT main(uint a_vertexID: SV_VertexID)
{
	DCLFDrawVertexLayout = ShadowMaskDraw.VertexLayout;
	const uint indexNumber = ShadowMaskDraw.FirstIndex + a_vertexID;
	const uint indexWord = DeviceLoad(uint, DeviceRefAdd(ShadowMaskDraw.IndexAddress, (indexNumber * 2) & ~3u));
	const uint index = (indexNumber & 1) ? (indexWord >> 16) : (indexWord & 0xFFFF);
	DCLFStream first = { ShadowMaskDraw.VertexAddress, ShadowMaskDraw.VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	DCLFStreamsAt(index, first, second);
	VS_OUTPUT vsout;
	vsout.PositionCS = float4(DCLFPullPosition(first, second).xy, 0, 1);
	return vsout;
}
#endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#ifdef PSHADER

#	if defined(UTILITY_ORG_SCENE)
// The local map build's resources, from the draw's latch: the slots' heap indices and the engine's constant rows.
static SamplerState SampBaseSampler = SamplerDescriptorHeap[SceneDraw.Samplers[0].x];
static SamplerState SampNormalSampler = SamplerDescriptorHeap[SceneDraw.Samplers[0].y];
static SamplerState SampGrayscaleSampler = SamplerDescriptorHeap[SceneDraw.Samplers[1].w];

static Texture2D<float4> TexBaseSampler = ResourceDescriptorHeap[SceneDraw.Textures[0].x];
static Texture2D<float4> TexNormalSampler = ResourceDescriptorHeap[SceneDraw.Textures[0].y];
static Texture2D<float4> TexGrayscaleSampler = ResourceDescriptorHeap[SceneDraw.Textures[1].w];

static float RefractionPower = SceneDraw.PSMaterial[0].x;
static float4 BaseColor = SceneDraw.PSMaterial[1];

static float4 DebugColor = SceneDraw.PSGeometry[0];
static float4 PropertyColor = SceneDraw.PSGeometry[1];
static float4 AlphaTestRef = SceneDraw.PSGeometry[2];
static float4 ShadowLightParam = SceneDraw.PSGeometry[3];

static float AlphaTestRefRS = SceneDraw.AlphaTestRefRS;
#	elif defined(UTILITY_ORG)
// The ORG build's resources, from the draw's latch: the slots' heap indices and the engine's constant rows.
static SamplerState SampBaseSampler = SamplerDescriptorHeap[ShadowMaskDraw.Samplers[0].x];
static SamplerState SampDepthSampler = SamplerDescriptorHeap[ShadowMaskDraw.Samplers[0].z];
static SamplerState SampShadowMapSampler = SamplerDescriptorHeap[ShadowMaskDraw.Samplers[0].w];
static SamplerComparisonState SampShadowMapSamplerComp = SamplerDescriptorHeap[ShadowMaskDraw.Samplers[1].x];
static SamplerComparisonState SampFocusShadowMapSamplerComp = SamplerDescriptorHeap[ShadowMaskDraw.Samplers[1].z];

static Texture2D<float4> TexBaseSampler = ResourceDescriptorHeap[ShadowMaskDraw.Textures[0].x];
static Texture2D<float4> TexDepthUtilitySampler = ResourceDescriptorHeap[ShadowMaskDraw.Textures[0].z];
// The filter-0 path's plain view (t3) is the same shadow map as the comparison view (t4): read through t4's index. Latched from t3,
// the sun's masks read a null view (ShadowMask.h, SlotRead).
static Texture2DArray<float4> TexShadowMapSampler = ResourceDescriptorHeap[ShadowMaskDraw.Textures[1].x];
static Texture2DArray<float4> TexShadowMapSamplerComp = ResourceDescriptorHeap[ShadowMaskDraw.Textures[1].x];
static Texture2D<uint4> TexStencilSampler = ResourceDescriptorHeap[ShadowMaskDraw.Textures[1].y];
static Texture2DArray<float4> TexFocusShadowMapSamplerComp = ResourceDescriptorHeap[ShadowMaskDraw.Textures[1].z];

static float4 VPOSOffset = ShadowMaskDraw.PSTechnique[0];
static float4 ShadowSampleParam = ShadowMaskDraw.PSTechnique[1];
static float4 EndSplitDistances = ShadowMaskDraw.PSTechnique[2];
static float4 StartSplitDistances = ShadowMaskDraw.PSTechnique[3];
static float4 FocusShadowFadeParam = ShadowMaskDraw.PSTechnique[4];

static float4 DebugColor = ShadowMaskDraw.PSGeometry[0];
static float4 PropertyColor = ShadowMaskDraw.PSGeometry[1];
static float4 AlphaTestRef = ShadowMaskDraw.PSGeometry[2];
static float4 ShadowLightParam = ShadowMaskDraw.PSGeometry[3];

/** @brief A column_major float4x3 of the latched PerGeometry rows: its three column registers from a_row. */
float4x3 UtilityOrgMatrix4x3(uint a_row)
{
	return transpose(float3x4(ShadowMaskDraw.PSGeometry[a_row], ShadowMaskDraw.PSGeometry[a_row + 1], ShadowMaskDraw.PSGeometry[a_row + 2]));
}

/** @brief A column_major float4x4 of the latched PerGeometry rows: its four column registers from a_row. */
float4x4 UtilityOrgMatrix4x4(uint a_row)
{
	return transpose(float4x4(ShadowMaskDraw.PSGeometry[a_row], ShadowMaskDraw.PSGeometry[a_row + 1], ShadowMaskDraw.PSGeometry[a_row + 2],
		ShadowMaskDraw.PSGeometry[a_row + 3]));
}

static float4x3 FocusShadowMapProj[4] = { UtilityOrgMatrix4x3(4), UtilityOrgMatrix4x3(7), UtilityOrgMatrix4x3(10), UtilityOrgMatrix4x3(13) };
#		if defined(RENDER_SHADOWMASK)
static float4x3 ShadowMapProj[3] = { UtilityOrgMatrix4x3(16), UtilityOrgMatrix4x3(19), UtilityOrgMatrix4x3(22) };
#		else
static float4x4 ShadowMapProj[3] = { UtilityOrgMatrix4x4(16), UtilityOrgMatrix4x4(20), UtilityOrgMatrix4x4(24) };
#		endif

static float AlphaTestRefRS = ShadowMaskDraw.AlphaTestRefRS;
#	else
SamplerState SampBaseSampler : register(s0);
SamplerState SampNormalSampler : register(s1);
SamplerState SampDepthSampler : register(s2);
SamplerState SampShadowMapSampler : register(s3);
SamplerComparisonState SampShadowMapSamplerComp : register(s4);
SamplerState SampStencilSampler : register(s5);
SamplerComparisonState SampFocusShadowMapSamplerComp : register(s6);
SamplerState SampGrayscaleSampler : register(s7);

#	if defined(DCLF_PULLED)
// A pulled draw's diffuse, by the descriptor its vertex stage passes (DCLFDraw.x): the draw has no binding record of its own.
// A pixel wave can hold quads of several draws of one indirect call, so the index is not wave-uniform.
Texture2D<float4> DCLFDiffuse(uint a_index)
{
	return ResourceDescriptorHeap[NonUniformResourceIndex(a_index)];
}
#		define TexBaseSampler DCLFDiffuse(input.DCLFDraw.x)
#	else
Texture2D<float4> TexBaseSampler : register(t0);
#	endif
Texture2D<float4> TexNormalSampler : register(t1);
Texture2D<float4> TexDepthUtilitySampler : register(t2);
Texture2DArray<float4> TexShadowMapSampler : register(t3);
Texture2DArray<float4> TexShadowMapSamplerComp : register(t4);
Texture2D<uint4> TexStencilSampler : register(t5);
Texture2DArray<float4> TexFocusShadowMapSamplerComp : register(t6);
Texture2D<float4> TexGrayscaleSampler : register(t7);

cbuffer PerTechnique : register(b0)
{
	float4 VPOSOffset : packoffset(c0);
	float4 ShadowSampleParam : packoffset(c1);    // fPoissonRadiusScale / iShadowMapResolution in z and w
	float4 EndSplitDistances : packoffset(c2);    // cascade end distances int xyz, cascade count int z
	float4 StartSplitDistances : packoffset(c3);  // cascade start ditances int xyz, 4 int z
	float4 FocusShadowFadeParam : packoffset(c4);
}

cbuffer PerMaterial : register(b1)
{
	float RefractionPower : packoffset(c0);
	float4 BaseColor : packoffset(c1);
}

cbuffer PerGeometry : register(b2)
{
	float4 DebugColor : packoffset(c0);
	float4 PropertyColor : packoffset(c1);
	float4 AlphaTestRef : packoffset(c2);
	float4 ShadowLightParam : packoffset(c3);  // Falloff in x, ShadowDistance squared in z
	float4x3 FocusShadowMapProj[4] : packoffset(c4);
#	if defined(RENDER_SHADOWMASK)
	float4x3 ShadowMapProj[3] : packoffset(c16);  // 16, 19, 22
#	elif defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB) || defined(RENDER_SHADOWMASKDPB)
	float4x4 ShadowMapProj[3] : packoffset(c16);
#	endif
}

cbuffer AlphaTestRefCB : register(b11)
{
	float AlphaTestRefRS : packoffset(c0);
}
#	endif

#	if SHADOWFILTER == 8
static const uint ShadowPCFSampleCount = 16;
#	else
static const uint ShadowPCFSampleCount = 8;
#	endif

float2 GetShadowPCFOffset(uint index)
{
#	if SHADOWFILTER == 8
	return Random::PoissonSampleOffsets16[index];
#	else
	return Random::SpiralSampleOffsets8[index];
#	endif
}

#	if defined(DCLF_SHADOW_ALPHA)
static float DCLFShadowAlphaRef;  // set by main, from its input
#		define AlphaTestRefRS DCLFShadowAlphaRef
#	elif defined(DCLF_PULLED)
// One pipeline draws every threshold, so the reference is the object's own (its word set by main, below).
#		define AlphaTestRefRS (DCLFObjects[DCLFObjectIndex].AlphaTestRef)
#	elif defined(DCLF_BINDLESS)
// One pipeline draws every threshold, so the reference is the object's own.
static float DCLFAlphaTestRef = DCLFObjects[DCLFObjectIndex].AlphaTestRef;
#		define AlphaTestRefRS DCLFAlphaTestRef
#	endif

#	if defined(DCLF_BINDLESS) && defined(RENDER_DEPTH) && defined(ALPHA_TEST)
// The depth pass's own reference (PerGeometry AlphaTestRef.x), which DCLF's PerGeometry block does not hold: what
// BSUtilityShader::SetupGeometry writes for a Lighting property's alpha property, from the object's threshold (AlphaTestRefRS
// is threshold / 255): 0x3F7EFEFF while it blends, else threshold * (1 / 255) + 0x3B80802C, and 1 / 255 more for a threshold
// of 4. The shadow maps (RENDER_SHADOWMAP) do not test it.
float DCLFDepthAlphaTestRef()
{
	if (DCLFObjects[DCLFObjectIndex].DCLFRecordFlags & 2u)
		return asfloat(0x3F7EFEFFu);
	const uint threshold = (uint)round(AlphaTestRefRS * 255.0);
	precise float reference = (float)threshold * asfloat(0x3B808081u);
	reference += asfloat(0x3B80802Cu);
	if (threshold == 4u)
		reference += asfloat(0x3B808081u);
	return reference;
}
#		define DepthAlphaTestRef DCLFDepthAlphaTestRef()
#	else
#		define DepthAlphaTestRef AlphaTestRef.x
#	endif

float SampleShadowPCF(Texture2DArray<float4> tex, SamplerComparisonState samp, float2 baseUV, float layerIndex, float compareValue, float2x2 rotationMatrix, float radius)
{
	float visibility = 0.0;
	[unroll] for (uint i = 0; i < ShadowPCFSampleCount; i++)
	{
		float2 offset = mul(GetShadowPCFOffset(i), rotationMatrix) * radius;
		visibility += tex.SampleCmpLevelZero(samp, float3(baseUV + offset, layerIndex), compareValue).x;
	}
	return visibility / ShadowPCFSampleCount;
}

float SampleShadow3x3(Texture2DArray<float4> tex, SamplerComparisonState samp, float2 baseUV, float layerIndex, float compareValue, float2 texelSize)
{
	float visibility = 0.0;
	[unroll] for (int y = -1; y <= 1; y++)
	{
		[unroll] for (int x = -1; x <= 1; x++)
		{
			const float2 uv = baseUV + float2(x, y) * texelSize;
			visibility += tex.SampleCmpLevelZero(samp, float3(uv, layerIndex), compareValue).x;
		}
	}
	return visibility / 9.0;
}

float SampleDualParaboloidShadowPCF(Texture2DArray<float4> tex, SamplerComparisonState samp, float2 baseUV, float layerIndex, float compareValue, float2x2 rotationMatrix, float radius, bool lowerHalf)
{
	float visibility = 0.0;
	[unroll] for (uint i = 0; i < ShadowPCFSampleCount; i++)
	{
		float2 offset = mul(GetShadowPCFOffset(i), rotationMatrix) * radius;
		float2 uv = baseUV + offset;
		uv.y = lowerHalf ? max(uv.y, 0.5) : min(uv.y, 0.5);
		visibility += tex.SampleCmpLevelZero(samp, float3(uv, layerIndex), compareValue).x;
	}
	return visibility / ShadowPCFSampleCount;
}

// Drawcall Limit Fix's depth-only draws of a technique without an alpha test: the stage has no output and no effect, so it is
// compiled empty, so its pipeline tests depth before it shades and the empty stage is skipped (DrawPipelines::ShadowDiscards).
// (The engine's build writes a constant colour to no target.) A TEXTURE technique's test below cannot discard here: its alpha
// is 1 and the reference at most 1. Left in, it put every textured opaque caster on late depth testing.
#	if defined(DCLF_REFRACTION)
// DCLF's refraction draw: the engine's RENDER_NORMAL output (below), its variants the draw's (the vertex stage's notes). A one-sided
// object's back faces are discarded here, as the engine's rasterizer state culls them (the pipeline draws both: DrawPipelines.cpp,
// BuildRefraction).
PS_OUTPUT main(PS_INPUT input, bool a_frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout;
	DCLFObjectWord = input.DCLFDraw.y;
	const uint flags = DCLFObjects[DCLFObjectIndex].DCLFRecordFlags;
	if (!a_frontFace && (flags & kDCLFRefractionTwoSided) == 0)
		discard;
	Texture2D<float4> normalTexture = ResourceDescriptorHeap[NonUniformResourceIndex(input.DCLFDraw.x)];
	SamplerState normalSampler = SamplerDescriptorHeap[NonUniformResourceIndex(input.DCLFRefractionSampler)];
	float2 normal = 2 * (-0.5 + normalTexture.Sample(normalSampler, input.TexCoord0.xy).xy);
	if ((flags & kDCLFRefractionClamp) != 0)
		normal = clamp(normal, -0.1, 0.1);
	psout.Color.xy = ((normal * 0.9 + input.Normal.xy) / input.TexCoord0.z) * 0.5 + 0.5;
	psout.Color.z = input.Normal.w * input.TexCoord0.w;  // RefractionPower is in TexCoord0.w (the vertex stage's)
	psout.Color.w = 1;
	return psout;
}
#	elif defined(DCLF_EMPTY_PIXEL)
void main(PS_INPUT input)
{
}
#	else
#	if defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
void ClipWindowCaster(PS_INPUT input)
{
	// Clamping and raster bias flatten sunward meshes onto the cascade's near plane.
#		if defined(DCLF_PULLED)
	if (input.DCLFWindowEntries.x != 0xFFFFFFFFu) {
		Texture2D<float> casterEntries = ResourceDescriptorHeap[NonUniformResourceIndex(input.DCLFWindowEntries.x)];
		// The volumetric lighting's copy of a cascade is smaller than the cascade, whose entry map it reads.
		WindowShadow::ClipSunwardCaster(casterEntries, input.PositionCS.xy * asfloat(input.DCLFWindowEntries.y), input.CasterClipZW.x / input.CasterClipZW.y);
	}
#		else
	WindowShadow::ClipSunwardCaster(input.PositionCS.xy, input.CasterClipZW.x / input.CasterClipZW.y);
#		endif
}
#	endif

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;
#	if defined(DCLF_PULLED)
	DCLFObjectWord = input.DCLFDraw.y;  // what AlphaTestRefRS reads
#	endif
#	if defined(DCLF_SHADOW_ALPHA)
	DCLFShadowAlphaRef = input.DCLFAlphaRef;
#	endif
#	if defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
	ClipWindowCaster(input);
#	endif

#	if defined(ADDITIONAL_ALPHA_MASK)
	uint2 alphaMask = input.PositionCS.xy;
	alphaMask.x = ((alphaMask.x << 2) & 12);
	alphaMask.x = (alphaMask.y & 3) | (alphaMask.x & ~3);
	const float maskValues[16] = {
		0.003922,
		0.533333,
		0.133333,
		0.666667,
		0.800000,
		0.266667,
		0.933333,
		0.400000,
		0.200000,
		0.733333,
		0.066667,
		0.600000,
		0.996078,
		0.466667,
		0.866667,
		0.333333,
	};

	if (AlphaTestRef.w - maskValues[alphaMask.x] < 0) {
		discard;
	}
#	endif

	float2 baseTexCoord = 0;
#	if !(defined(RENDER_DEPTH) && defined(RENDER_SHADOWMASK_ANY)) && SHADOWFILTER != 2
#		if (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP)) && defined(ALPHA_TEST) && !defined(RENDER_SHADOWMAP_PB)
	baseTexCoord = input.TexCoord1.zw;
#		elif (defined(ALPHA_TEST) && ((!defined(RENDER_DEPTH) && !defined(RENDER_SHADOWMAP)) || defined(RENDER_SHADOWMAP_PB))) || defined(RENDER_NORMAL) || defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	baseTexCoord = input.TexCoord0.xy;
#		endif
#	endif
#	if defined(DCLF_SHADOW_ALPHA)
	float4 baseColor = TexBaseSampler.Sample(SampBaseSampler, baseTexCoord);
#	else
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, baseTexCoord, SharedData::MipBias);
#	endif

#	if defined(RENDER_SHADOWMAP_PB) && !defined(DCLF_PARABOLA_CLIP)
	if (input.TexCoord1.z < 0) {
		discard;
	}
#	endif

	float alpha = 1;
#	if defined(ALPHA_TEST) && !(defined(RENDER_SHADOWMASK_ANY) && defined(RENDER_DEPTH))
	alpha = baseColor.w;
#		if defined(DEPTH_WRITE_DECALS) && !defined(GRAYSCALE_MASK)
	alpha = saturate(1.05 * alpha);
#		endif
#		if defined(OPAQUE_EFFECT)
	alpha *= BaseColor.w * PropertyColor.w;
#		endif
#		if (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP) || ((defined(RENDER_NORMAL) || defined(RENDER_NORMAL_CLEAR)) && defined(DEBUG_COLOR))) && defined(VC) && !defined(TREE_ANIM) && !defined(LOD_OBJECT)
	alpha *= input.Alpha;
#		elif defined(RENDER_SHADOWMASK_ANY) && defined(VC)
	alpha *= input.Alpha.y;
#		endif
#		if defined(GRAYSCALE_TO_ALPHA)
	float grayScaleColor = TexGrayscaleSampler.SampleBias(SampGrayscaleSampler, float2(baseColor.w, alpha), SharedData::MipBias).w;
	if (grayScaleColor - AlphaTestRef.x < 0) {
		discard;
	}
#		endif
#		if defined(GRAYSCALE_MASK)
	if (baseColor.y - AlphaTestRef.x < 0) {
		discard;
	}
#		elif !defined(RENDER_SHADOWMAP)
	if (alpha - DepthAlphaTestRef < 0) {
		discard;
	}
#		endif
#	endif

#	if defined(RENDER_SHADOWMASK_ANY)
	float4 shadowColor = 1;

	uint stencilValue = 0;
	float shadowMapDepth = 0;
#		if defined(RENDER_DEPTH)
	float2 depthUv = input.PositionCS.xy * VPOSOffset.xy + VPOSOffset.zw;
	float depth = TexDepthUtilitySampler.Sample(SampDepthSampler, depthUv).x;

	shadowMapDepth = depth;

	// The stencil holds the focus target's index + 1 where a focus target's marks were drawn after the depth pass. An
	// X24_TYPELESS_G8_UINT view returns the stencil in green (D3D11, DXVK and D3D12 alike). The ORG build reads the main depth's
	// stencil plane view, which Vulkan returns in red.
#			if defined(FOCUS_SHADOW)
	uint3 stencilDimensions;
	TexStencilSampler.GetDimensions(0, stencilDimensions.x, stencilDimensions.y, stencilDimensions.z);
	uint4 stencilTexel = TexStencilSampler.Load(int3(stencilDimensions.xy * depthUv, 0));
#				if defined(UTILITY_ORG) && defined(__spirv__)
	stencilValue = stencilTexel.x;
#				else
	stencilValue = stencilTexel.y;
#				endif
	// Only the four focus slots index FocusShadowMapProj.
	stencilValue = stencilValue <= 4 ? stencilValue : 0;
#			endif
	depthUv = depthUv * FrameBuffer::DynamicResolutionParams2.xy;
	float4 positionCS = float4(2 * float2(depthUv.x, -depthUv.y + 1) - 1, depth, 1);
	float4 positionMS = mul(FrameBuffer::CameraViewProjInverse, positionCS);
	positionMS.xyz = positionMS.xyz / positionMS.w;

	float fadeFactor = 1 - pow(saturate(dot(positionMS.xyz, positionMS.xyz) / ShadowLightParam.z), 8);
#		else
	float4 positionMS = input.PositionMS.xyzw;

	shadowMapDepth = positionMS.w;

	float fadeFactor = input.Alpha.x;
#		endif

	float noise = Random::InterleavedGradientNoise(input.PositionCS.xy, SharedData::FrameCount);

	float2 rotation;
	sincos(Math::TAU * noise, rotation.y, rotation.x);
	float2x2 rotationMatrix = float2x2(rotation.x, rotation.y, -rotation.y, rotation.x);

#		if defined(RENDER_SHADOWMASK)
	if (SharedData::InInterior)
		shadowColor = float4(0, 0, 0, 0);

	if (EndSplitDistances.z >= shadowMapDepth) {
		float4x3 lightProjectionMatrix = ShadowMapProj[0];
		float shadowMapThreshold = AlphaTestRef.y;
		float cascadeIndex = 0;
		if (2.5 < EndSplitDistances.w && EndSplitDistances.y < shadowMapDepth) {
			lightProjectionMatrix = ShadowMapProj[2];
			shadowMapThreshold = AlphaTestRef.z;
			cascadeIndex = 2;
		} else if (EndSplitDistances.x < shadowMapDepth) {
			lightProjectionMatrix = ShadowMapProj[1];
			shadowMapThreshold = AlphaTestRef.z;
			cascadeIndex = 1;
		}

		float shadowVisibility = 0;

		float3 positionLS = mul(transpose(lightProjectionMatrix), float4(positionMS.xyz, 1)).xyz;
		float shadowMapCompareValue = positionLS.z - shadowMapThreshold;

#			if SHADOWFILTER == 0
		float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(positionLS.xy, cascadeIndex)).x;
		if (shadowMapValue >= shadowMapCompareValue) {
			shadowVisibility = 1;
		}
#			elif SHADOWFILTER == 1
		shadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(positionLS.xy, cascadeIndex), shadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
		shadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, positionLS.xy, cascadeIndex, shadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
		shadowVisibility = SampleShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, positionLS.xy, cascadeIndex, shadowMapCompareValue, rotationMatrix, ShadowSampleParam.z);
#			endif

		if (SharedData::InInterior)
			shadowVisibility *= WindowShadow::Visibility(uint(cascadeIndex), positionLS);
		if (cascadeIndex < 1 && StartSplitDistances.y < shadowMapDepth) {
			float cascade1ShadowVisibility = 0;

			float3 cascade1PositionLS = mul(transpose(ShadowMapProj[1]), float4(positionMS.xyz, 1)).xyz;
			float cascade1ShadowMapCompareValue = cascade1PositionLS.z - AlphaTestRef.z;

#			if SHADOWFILTER == 0
			float cascade1ShadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(cascade1PositionLS.xy, 1)).x;
			if (cascade1ShadowMapValue >= cascade1ShadowMapCompareValue) {
				cascade1ShadowVisibility = 1;
			}
#			elif SHADOWFILTER == 1
			cascade1ShadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(cascade1PositionLS.xy, 1), cascade1ShadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
			cascade1ShadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, cascade1PositionLS.xy, 1, cascade1ShadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
			cascade1ShadowVisibility = SampleShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, cascade1PositionLS.xy, 1, cascade1ShadowMapCompareValue, rotationMatrix, ShadowSampleParam.z);
#			endif

			if (SharedData::InInterior)
				cascade1ShadowVisibility *= WindowShadow::Visibility(1, cascade1PositionLS);
			float cascade1BlendFactor = smoothstep(0, 1, (shadowMapDepth - StartSplitDistances.y) / (EndSplitDistances.x - StartSplitDistances.y));
			shadowVisibility = lerp(shadowVisibility, cascade1ShadowVisibility, cascade1BlendFactor);

			shadowMapThreshold = AlphaTestRef.z;
		}

		if (stencilValue != 0) {
			uint focusShadowIndex = stencilValue - 1;
			float3 focusShadowMapPosition = mul(transpose(FocusShadowMapProj[focusShadowIndex]), float4(positionMS.xyz, 1));
			float3 focusShadowMapUv = float3(focusShadowMapPosition.xy, StartSplitDistances.w + focusShadowIndex);
			float focusShadowMapCompareValue = focusShadowMapPosition.z - 3 * shadowMapThreshold;
#			if SHADOWFILTER == 4 || SHADOWFILTER == 8
			float focusShadowVisibility = SampleShadowPCF(TexFocusShadowMapSamplerComp, SampFocusShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, rotationMatrix, ShadowSampleParam.z);
#			elif SHADOWFILTER == 2
			float focusShadowVisibility = SampleShadow3x3(TexFocusShadowMapSamplerComp, SampFocusShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, ShadowSampleParam.zw);
#			else
			float focusShadowVisibility = TexFocusShadowMapSamplerComp.SampleCmpLevelZero(SampFocusShadowMapSamplerComp, focusShadowMapUv, focusShadowMapCompareValue).x;
#			endif
			float focusShadowFade = FocusShadowFadeParam[focusShadowIndex];
			shadowVisibility = min(shadowVisibility, lerp(1, focusShadowVisibility, focusShadowFade));
		}

		shadowColor.xyzw = lerp(1.0 * !SharedData::InInterior, shadowVisibility, fadeFactor);
#			if defined(UTILITY_ORG)
		// The sun trace's shot set (SunWatch.cpp; DebugColor.x set to -1, which the engine's debug colours never are): the mask's other channels carry what the pixel read. Green: the map's
		// depth at the pixel's texel. Blue: the receiver's depth less the map's, 0.5 at equal and 1/40 of the depth range a side.
		// Alpha: the cascade (1/8 a step from 1/8), plus 0.5 where the receiver is past the map's far plane.
		if (DebugColor.x < -0.5) {
			uint3 mapSize;
			TexShadowMapSamplerComp.GetDimensions(mapSize.x, mapSize.y, mapSize.z);
			float mapDepth = TexShadowMapSamplerComp.Load(int4(clamp(positionLS.xy, 0, 0.99999) * mapSize.xy, cascadeIndex, 0)).x;
			shadowColor.y = mapDepth;
			shadowColor.z = saturate(0.5 + (positionLS.z - mapDepth) * 20);
			shadowColor.w = (cascadeIndex + 1) / 8 + (positionLS.z > 1 ? 0.5 : 0);
			// The map watch's bursts keep no alpha, and its maps' depths are codes: green takes the alpha's value.
			if (DebugColor.x < -1.5)
				shadowColor.y = shadowColor.w;
		}
#			endif
	}
#			if defined(UTILITY_ORG)
	// The sun trace's map thumbnails, over the mask's top left corner: cascade 0's whole map in 360 pixels square, then cascade 1's
	// beside it. Green: the texel's depth. Blue: the depth times 32, wrapped, so a depth of exactly 0 tells from a small one.
	if (DebugColor.x < -0.5 && input.PositionCS.y < 360 && input.PositionCS.x < 720) {
		uint3 thumbSize;
		TexShadowMapSamplerComp.GetDimensions(thumbSize.x, thumbSize.y, thumbSize.z);
		uint thumbSlice = input.PositionCS.x >= 360 ? 1 : 0;
		float2 thumbUv = float2(input.PositionCS.x - 360 * thumbSlice, input.PositionCS.y) / 360;
		float thumbDepth = TexShadowMapSamplerComp.Load(int4(thumbUv * thumbSize.xy, thumbSlice, 0)).x;
		if (DebugColor.x < -1.5) {
			// The map watch: a flattened caster's slot, five bits a channel, low bits in red. Any other texel has red and blue full and
			// its depth in green.
			uint thumbSlot = uint(thumbDepth * 65536.0);
			shadowColor.xyz = thumbDepth < 0.5 ? (float3(thumbSlot & 31, (thumbSlot >> 5) & 31, thumbSlot >> 10) * 8 + 4) / 255.0 : float3(1, thumbDepth * 2 - 1, 1);
		} else {
			shadowColor.y = thumbDepth;
			shadowColor.z = frac(thumbDepth * 32);
		}
	}
#			endif
#		elif defined(RENDER_SHADOWMASKSPOT)
	float4 positionLS = mul(transpose(ShadowMapProj[0]), float4(positionMS.xyz, 1));
	positionLS.xyz /= positionLS.w;
	float2 shadowMapUv = positionLS.xy * 0.5 + 0.5;
	float shadowBaseVisibility = 0;
#			if SHADOWFILTER == 0
	float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(shadowMapUv, EndSplitDistances.x)).x;
	if (shadowMapValue >= positionLS.z - AlphaTestRef.y) {
		shadowBaseVisibility = 1;
	}
#			elif SHADOWFILTER == 1
	shadowBaseVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(shadowMapUv, EndSplitDistances.x), positionLS.z - AlphaTestRef.y).x;
#			elif SHADOWFILTER == 2
	shadowBaseVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, positionLS.z - AlphaTestRef.y, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
	shadowBaseVisibility = SampleShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, positionLS.z - AlphaTestRef.y, rotationMatrix, ShadowSampleParam.z);
#			endif
	float shadowVisibilityFactor = pow(2 * length(0.5 * positionLS.xy), ShadowLightParam.x);
	float shadowVisibility = shadowBaseVisibility - shadowVisibilityFactor * shadowBaseVisibility;

	if (stencilValue != 0) {
		uint focusShadowIndex = stencilValue - 1;
		float3 focusShadowMapPosition = mul(transpose(FocusShadowMapProj[focusShadowIndex]), float4(positionMS.xyz, 1));
		float3 focusShadowMapUv = float3(focusShadowMapPosition.xy, StartSplitDistances.w + focusShadowIndex);
		float focusShadowMapCompareValue = focusShadowMapPosition.z - 3 * AlphaTestRef.y;
		float focusShadowVisibility = 0;
#			if SHADOWFILTER == 0
		float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, focusShadowMapUv).x;
		if (shadowMapValue >= focusShadowMapCompareValue) {
			focusShadowVisibility = 1;
		}
#			elif SHADOWFILTER == 1
		focusShadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, focusShadowMapUv, focusShadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
		focusShadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
		focusShadowVisibility = SampleShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, rotationMatrix, ShadowSampleParam.z);
#			endif
		shadowVisibility = min(shadowVisibility, lerp(1, focusShadowVisibility, FocusShadowFadeParam[focusShadowIndex]));
	}

	shadowColor.xyzw = fadeFactor * shadowVisibility;
#		elif defined(RENDER_SHADOWMASKPB)
	float4 unadjustedPositionLS = mul(transpose(ShadowMapProj[0]), float4(positionMS.xyz, 1));

	float shadowVisibility = 0;

	if (unadjustedPositionLS.z * 0.5 + 0.5 >= 0) {
		float3 positionLS = unadjustedPositionLS.xyz / unadjustedPositionLS.w;
		float3 lightDirection = normalize(normalize(positionLS) + float3(0, 0, 1));
		float2 shadowMapUv = lightDirection.xy / lightDirection.z * 0.5 + 0.5;
		float shadowMapCompareValue = saturate(length(positionLS) / ShadowLightParam.x) - AlphaTestRef.y;
#			if SHADOWFILTER == 0
		float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(shadowMapUv, EndSplitDistances.x)).x;
		if (shadowMapValue >= shadowMapCompareValue) {
			shadowVisibility = 1;
		}
#			elif SHADOWFILTER == 1
		shadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(shadowMapUv, EndSplitDistances.x), shadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
		shadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
		shadowVisibility = SampleDualParaboloidShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, rotationMatrix, ShadowSampleParam.z, false);
#			endif
	} else {
		shadowVisibility = 1;
	}

	shadowColor.xyzw = fadeFactor * shadowVisibility;
#		elif defined(RENDER_SHADOWMASKDPB)
	float3 positionLS = mul(transpose(ShadowMapProj[0]), float4(positionMS.xyz, 1)).xyz;

	bool lowerHalf = positionLS.z * 0.5 + 0.5 < 0;
	float3 normalizedPositionLS = normalize(positionLS);

	float shadowMapCompareValue = saturate(length(positionLS) / ShadowLightParam.x) - AlphaTestRef.y;

	float3 positionOffset = lowerHalf ? float3(0, 0, -1) : float3(0, 0, 1);
	float3 lightDirection = normalize(normalizedPositionLS + positionOffset);
	float2 shadowMapUv = lightDirection.xy / lightDirection.z * 0.5 + 0.5;
	shadowMapUv.y = lowerHalf ? 1.0 - 0.5 * shadowMapUv.y : 0.5 * shadowMapUv.y;

	float shadowVisibility = 0;
#			if SHADOWFILTER == 0
	float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(shadowMapUv, EndSplitDistances.x)).x;
	if (shadowMapValue >= shadowMapCompareValue) {
		shadowVisibility = 1;
	}
#			elif SHADOWFILTER == 1
	shadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(shadowMapUv, EndSplitDistances.x), shadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
	shadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
	shadowVisibility = SampleDualParaboloidShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, rotationMatrix, ShadowSampleParam.z, lowerHalf);
#			endif

	shadowColor.xyzw = fadeFactor * shadowVisibility;
#		endif
#	endif

#	if defined(TEXTURE)
	float testAlpha = 1;
#		if defined(RENDER_SHADOWMASK_ANY)
	testAlpha = shadowColor.w;
#		elif defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	testAlpha = baseColor.w;
#		elif defined(LOCALMAP_FOGOFWAR)
	testAlpha = input.Alpha;
#		elif (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP)) && defined(ALPHA_TEST)
	testAlpha = alpha;
#		elif defined(STENCIL_ABOVE_WATER)
	testAlpha = 0.5;
#		elif defined(RENDER_NORMAL_CLEAR) && !defined(DEBUG_COLOR)
	testAlpha = 0;
#		endif
#		if !defined(INTERIOR_WINDOW_PANE)
	if (-AlphaTestRefRS + testAlpha < 0) {
		discard;
	}
#		endif
#	endif

#	if defined(DCLF_SHADOW_ALPHA)
	psout.Color = 0;
	return psout;
#	endif

#	if defined(INTERIOR_WINDOW_PANE)
	psout.Color = WindowShadow::EncodePane(input.TexCoord1.x / input.TexCoord1.y, testAlpha, AlphaTestRefRS, input.TransmitOnly != 0).xxxx;
#	elif defined(RENDER_SHADOWMASK_ANY)
	psout.Color.xyzw = shadowColor;
#	elif defined(DEBUG_SHADOWSPLIT)

	float3 splitFactor = 0;

	if (input.Depth < EndSplitDistances.x) {
		splitFactor.y += 1;
	}
	if (input.Depth < EndSplitDistances.w && input.Depth > EndSplitDistances.z) {
		splitFactor.y += 1;
		splitFactor.z += 1;
	}
	if (input.Depth < EndSplitDistances.y && input.Depth > EndSplitDistances.x) {
		splitFactor.z += 1;
	}
	if (input.Depth < EndSplitDistances.z && input.Depth > EndSplitDistances.y) {
		splitFactor.x += 1;
		splitFactor.y += 1;
	}

#		if defined(DEBUG_COLOR)
	psout.Color.xyz = (-splitFactor.xyz + DebugColor.xyz) * 0.9 + splitFactor.xyz;
#		else
	psout.Color.xyz = (-splitFactor.xyz + baseColor.xyz) * 0.9 + splitFactor.xyz;
#		endif

	psout.Color.w = baseColor.w;
#	elif defined(DEBUG_COLOR)
	psout.Color = float4(DebugColor.xyz, 1);
#	elif defined(RENDER_BASE_TEXTURE)
	psout.Color.xyzw = baseColor;
#		if defined(TRUE_PBR)
	psout.Color.xyz = TransferFunctions::LinearToGamma22(baseColor.xyz);
#		endif
#	elif defined(LOCALMAP_FOGOFWAR)
	psout.Color = float4(0, 0, 0, input.Alpha);
#	elif defined(GRAYSCALE_MASK)
	psout.Color = float4(input.TexCoord1.x / input.TexCoord1.y, baseColor.yz, alpha);
#	elif (defined(RENDER_SHADOWMAP) && defined(ALPHA_TEST)) || defined(RENDER_SHADOWMAP_PB)
	psout.Color = float4(input.TexCoord1.xxx / input.TexCoord1.yyy, alpha);
#	elif defined(RENDER_DEPTH) && (defined(ALPHA_TEST) || defined(ADDITIONAL_ALPHA_MASK))
	psout.Color = float4(input.TexCoord1.x / input.TexCoord1.y, 1, 1, alpha);
#	elif defined(STENCIL_ABOVE_WATER)
	psout.Color = float4(1, 0, 0, 0.5);
#	elif defined(RENDER_NORMAL_CLEAR)
	psout.Color = float4(0.5, 0.5, 0, 0);
#	elif defined(RENDER_NORMAL)
	float2 normal = 2 * (-0.5 + TexNormalSampler.Sample(SampNormalSampler, input.TexCoord0.xy).xy);
#		if defined(RENDER_NORMAL_CLAMP)
	normal = clamp(normal, -0.1, 0.1);
#		endif
	psout.Color.xy = ((normal * 0.9 + input.Normal.xy) / input.TexCoord0.z) * 0.5 + 0.5;
	psout.Color.z = input.Normal.w * (RefractionPower * input.TexCoord0.w);
	psout.Color.w = 1;
#	else
	psout.Color = float4(1, 1, 1, 1);
#	endif

	return psout;
}
#	endif

#endif
