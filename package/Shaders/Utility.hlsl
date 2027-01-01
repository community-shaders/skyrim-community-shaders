// The shadow masks (UTILITY_ORG), the menu scenes' draws (UTILITY_ORG_SCENE too: menu models, their shadow maps, the local map) and DCLF's
// pulled depth, shadow and refraction draws (DCLF_PULLED).
#if defined(CS_ORG_BINDLESS)
// The constants, heap indices and geometry of a draw of the shadow mask and menu scene families are one latch region. FrameBuffer and
// SharedData are written right after the engine's batch, so they hold the camera the engine's draw would have read.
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
// UtilitySceneConstants in Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h: the rows of the engine's constant buffers. World is
// row_major in the engine's shader, so its rows are the registers.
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

#		define UTILITY_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(LATCH, UtilityOrgSceneDraw, SceneDraw, 2) X(EXTERN_LATCH, OrgSceneBones, Bones, 9) X(EXTERN_LATCH, OrgSceneFrameRows, Frame, 12)
#	else
// DrawConstants in Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h. A matrix is its column registers. A constant buffer, not a
// latch: every pixel of a full-screen mask reads most of it, and loads from a raw buffer took as long as the mask itself.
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

#		define UTILITY_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(CBUFFER, UtilityOrgShadowMaskDraw, ShadowMaskDraw, 2)
#	endif
ORG_PUSH_BLOCK(UTILITY_ORG_RESOURCES(ORG_HANDLE))
UTILITY_ORG_RESOURCES(ORG_RESOURCE)
#	if defined(UTILITY_ORG_SCENE)
#		include "Common/OrgSceneDrawBindings.hlsli"
#	endif
#endif

#include "Common/Color.hlsli"
#include "Common/DCLFObjects.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/LodLandscape.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Skinned.hlsli"
#if defined(RENDER_SHADOWMASK) || defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB) || defined(RENDER_SHADOWMASKDPB)
#	define RENDER_SHADOWMASK_ANY
#endif
// A pulled point light's view clips its hemisphere with a clip distance, so its opaque casters need no pixel stage and keep early depth
// testing.
#if defined(DCLF_PULLED) && defined(RENDER_SHADOWMAP_PB)
#	define DCLF_PARABOLA_CLIP
#endif
// Depth-only draws without an alpha test: the pixel stage is compiled empty, and the vertex stage passes it nothing.
// Both stages are built from one technique, so they agree on this.
#if defined(DCLF_PULLED) && (defined(RENDER_SHADOWMAP) || defined(RENDER_DEPTH)) && !defined(ALPHA_TEST) && !defined(ADDITIONAL_ALPHA_MASK) && \
	!defined(RENDER_SHADOWMASK_ANY) && !defined(DEBUG_SHADOWSPLIT) && !defined(DEBUG_COLOR) && !defined(DEPTH_WRITE_DECALS) &&                 \
	!defined(STENCIL_ABOVE_WATER) && !defined(RENDER_NORMAL) && !defined(INTERIOR_WINDOW_CASTER)
#	define DCLF_EMPTY_PIXEL
#endif
// A pulled shadow view's plain alpha test. Foliage overdraws these views many times, so the pixel stage saves reads: it takes its reference
// flat from the vertex stage, has no mip bias and exports nothing.
#if defined(DCLF_PULLED) && defined(RENDER_SHADOWMAP) && defined(ALPHA_TEST) && !defined(ADDITIONAL_ALPHA_MASK) && !defined(GRAYSCALE_TO_ALPHA) && \
	!defined(GRAYSCALE_MASK) && !defined(OPAQUE_EFFECT) && !defined(RENDER_SHADOWMASK_ANY) && !defined(DEBUG_SHADOWSPLIT) && !defined(DEBUG_COLOR)
#	define DCLF_SHADOW_ALPHA
#endif
// DCLF's refraction draw. One pipeline draws every refraction object: the technique's other variants are each draw's, from its object record.
#if defined(DCLF_PULLED) && defined(RENDER_NORMAL)
#	define DCLF_REFRACTION
static const uint kDCLFRefractionFalloff = 1u << 3;       // Mirrors kRecordRefractionFalloff
static const uint kDCLFRefractionClamp = 1u << 4;         // Mirrors kRecordRefractionClamp
static const uint kDCLFRefractionNoNormals = 1u << 5;     // Mirrors kRecordRefractionNoNormals
static const uint kDCLFRefractionVertexColors = 1u << 6;  // Mirrors kRecordRefractionVertexColors
static const uint kDCLFRefractionTwoSided = 1u << 7;      // Mirrors kRecordRefractionTwoSided
#endif
#if defined(PSHADER) && (defined(INTERIOR_WINDOW_CASTER) || defined(RENDER_SHADOWMASK))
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
	// The draw's diffuse descriptor and object word, for the pixel stage.
	nointerpolation uint2 DCLFDraw: TEXCOORD7;
#	if defined(DCLF_SHADOW_ALPHA)
	nointerpolation float DCLFAlphaRef: TEXCOORD8;
#	endif
	// The view's depth clipping (DCLFDepthRange), and a point light's hemisphere.
#	if defined(DCLF_PARABOLA_CLIP)
	float3 DCLFClip: SV_ClipDistance0;
#	else
	float2 DCLFClip: SV_ClipDistance0;
#	endif
#endif
#if defined(DCLF_REFRACTION)
	nointerpolation uint DCLFRefractionSampler: TEXCOORD6;
#endif
// DCLFDraw takes TEXCOORD7 in a pulled build. DCLFWindowEntries is DCLFDepthRange.zw.
#if (defined(RENDER_SHADOWMAP) || defined(INTERIOR_WINDOW_CASTER)) && !defined(RENDER_SHADOWMAP_PB) && !defined(DCLF_PULLED)
	float2 CasterClipZW: TEXCOORD7;
#elif defined(DCLF_PULLED) && defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
	float2 CasterClipZW: TEXCOORD9;
	nointerpolation uint2 DCLFWindowEntries: TEXCOORD10;
#endif
};

#if defined(VSHADER) && (!defined(UTILITY_ORG) || defined(UTILITY_ORG_SCENE))
#	if defined(UTILITY_ORG_SCENE)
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
	// The view's viewport depth range (min, max - min), which changes from frame to frame for some views. The pulled stage applies it, so the
	// view's recording does not change with it. z and w are a sun view's caster entry map: its heap index and its texels per pixel.
	float4 DCLFDepthRange : packoffset(c3);
};

cbuffer PerGeometry : register(b2)
{
	float4 ShadowFadeParam : packoffset(c0);
	float4 EyePos : packoffset(c5);
	float4 WaterParams : packoffset(c6);
};

static float4 TexcoordOffset;
// Set by main. World is relative to the drawing view's own eye.
static precise row_major float4x4 World;
static float4 TreeParams;
// Every shadow caster is compiled with SKINNED (CanonicalShadowTechnique), and main sets whether its draw is.
static bool DCLFDrawSkinned = true;
#	endif  // UTILITY_ORG_SCENE

float2 SmoothSaturate(float2 value)
{
	return value * value * (3 - 2 * value);
}

// No terrain virtual texture here: DCLF's depth pass draws LOD land with Lighting.hlsl, and its shadow views keep the mesh's heights.

VS_OUTPUT DCLFShade(VS_INPUT input)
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
	precise float4 positionCS = float4(0, 0, 0, 0);

	float3 normalMS = float3(1, 1, 1);
#		if defined(NORMALS)
	normalMS = input.Normal.xyz * 2 - 1;
#		endif

#		if defined(VC) && defined(NORMALS) && defined(TREE_ANIM)
	float2 treeTmp1 = SmoothSaturate(abs(2 * frac(float2(0.1, 0.25) * (TreeParams.w * TreeParams.y * TreeParams.x) + dot(input.PositionMS.xyz, 1.0.xxx) + 0.5) - 1));
	float normalMult = (treeTmp1.x + 0.1 * treeTmp1.y) * (input.Color.w * TreeParams.z);
	positionMS.xyz += normalMS.xyz * normalMult;
#		endif

#		if defined(LOD_LANDSCAPE)
	positionMS = LodLandscape::AdjustLodLandscapeVertexPositionMS(positionMS, World, HighDetailRange);
#		endif

#		if defined(SKINNED)
	precise float4 positionWS = 0;
	precise int4 boneIndices = 765.01.xxxx * input.BoneIndices.xyzw;
#			if defined(DCLF_PULLED)
	[branch] if (!DCLFDrawSkinned)
	{
		precise float4x4 modelViewProj = mul(FrameBuffer::CameraViewProj, World);
		positionCS = mul(modelViewProj, positionMS);
		positionWS = mul(World, positionMS);
	}
	else
	{
#			endif

#			if defined(DCLF_PULLED)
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
#				if defined(DCLF_PULLED)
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
VS_OUTPUT DCLFShadowVertex(uint index, uint a_instance)
{
	const DeviceRef sequence = DCLFDrawSequence(a_instance);
	const uint4 rows = DCLFSequenceShadowRows(sequence);
	DCLFObjectWord = DCLFSequenceObjectWord(sequence);
	// The draw's own, or the call's pushed one while the latch's table does not hold its slot.
	DCLFDrawVertexLayout = any(rows.xy != 0) ? rows.xy : DCLFVertexLayout;
	// The draw's caster technique (bit 31: present) decides SKINNED and VC per draw. Without it, the build's defines do.
	const uint drawTechnique = DeviceLoad(uint, sequence);
	const bool known = (drawTechnique & 0x80000000u) != 0;
	DCLFDrawSkinned = !known || (drawTechnique & 0x4u) != 0;
	const DeviceRef materialRow = rows.zw;
	DCLFStream first = DCLFSequenceStream(sequence, 0), second = DCLFSequenceStream(sequence, 1);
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
	input.Color = float4(1, 1, 1, 1);
	[branch] if (!known || (drawTechnique & 0x1u) != 0)
		input.Color = DCLFUnorm4(DeviceLoad(uint, DCLFAttribute(5, first, second)));
#		endif
#		if defined(SKINNED)
	input.BoneWeights = 0;
	input.BoneIndices = 0;
	[branch] if (DCLFDrawSkinned)
	{
		const DeviceRef skinning = DCLFAttribute(6, first, second);
		const uint2 weights = DeviceLoad(uint2, skinning);
		input.BoneWeights = float4(DCLFHalf2(weights.x), DCLFHalf2(weights.y));
		input.BoneIndices = DCLFUnorm4(DeviceLoad(uint, DeviceRefAdd(skinning, 8)));
	}
#		endif

	World = float4x4(
		DCLFPlacements[DCLFObjectIndex].World[0] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.x),
		DCLFPlacements[DCLFObjectIndex].World[1] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.y),
		DCLFPlacements[DCLFObjectIndex].World[2] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.z),
		float4(0, 0, 0, 1));
	TreeParams = DCLFTreeParamsOf(DCLFObjectIndex);
	TexcoordOffset = asfloat(DeviceLoad(uint4, materialRow));

	VS_OUTPUT vsout = DCLFShade(input);
	// The view's own viewport depth range, under a [0, 1] viewport. The clip distances keep its clipping, z in [0, w] before the transform.
	// That relies on the views' rasterizer states clipping depth, never clamping it (DrawPipelines::ShadowRasterStateId).
	const float clipZ = vsout.PositionCS.z;
#		if defined(DCLF_PARABOLA_CLIP)
	vsout.DCLFClip = float3(clipZ, vsout.PositionCS.w - clipZ, vsout.TexCoord1.z);
#		else
	vsout.DCLFClip = float2(clipZ, vsout.PositionCS.w - clipZ);
#		endif
	vsout.PositionCS.z = DCLFDepthRange.x * vsout.PositionCS.w + clipZ * DCLFDepthRange.y;
#		if defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
	vsout.DCLFWindowEntries = asuint(DCLFDepthRange.zw);
#		endif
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

// Keyed on a wave-uniform instance, so the loads are the draw's, not each lane's.
VS_OUTPUT main(uint index : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT)
{
	DCLF_ADD_START_INSTANCE(a_instance);
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	DCLF_FOR_EACH_DRAW(a_instance, vsout = DCLFShadowVertex(index, drawInstance));
	return vsout;
}
#	elif defined(DCLF_REFRACTION)
// The engine's stage (above) for one refraction draw. Its material row's diffuse is the refraction normal map, and the push data names the
// frame's LodFadeFrame in place of the shadow views' material rows. RefractionPower is folded into TexCoord0.w.
float DCLFRefractionFloat(DeviceRef a_frame, uint a_float) { return asfloat(DeviceLoad(uint, DeviceRefAdd(a_frame, 4u * a_float), 4)); }

VS_OUTPUT DCLFRefractionVertex(uint index, uint a_instance)
{
	const DeviceRef sequence = DCLFDrawSequence(a_instance);
	const uint4 rows = DCLFSequenceRows(sequence);
	DCLFObjectWord = DCLFSequenceObjectWord(sequence);
	DCLFPipelineRowAddress = rows.xy;
	DCLFMaterialRowAddress = rows.zw;
	DCLFDrawVertexLayout = DCLFPipelineVertexLayout();
	DCLFStream first = DCLFSequenceStream(sequence, 0), second = DCLFSequenceStream(sequence, 1);
	DCLFStreamsAt(index, first, second);

	const uint object = DCLFObjectIndex;
	const uint flags = DCLFObjects[object].DCLFRecordFlags;
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	vsout.DCLFClip = float2(1, 1);

	// EyePos.w: the refraction LOD fade at the fade node's metric, from LodFadeFrame (LightingDescriptors.h), or the property's own where the
	// node has none. The push word is LodFadeFrame's device address on Vulkan, and its ref on D3D12.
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
			vsout.PositionCS = float4(0, 0, -1, 1);  // past the fade's end: no draw
			return vsout;
		}
		fade = metric <= start ? 1 : saturate((metric - end) / (start - end));
	}

	precise float4 positionMS = float4(asfloat(DeviceLoad(uint3, DCLFAttribute(0, first, second))), 1.0);
	const float2 texCoord = DCLFHalf2(DeviceLoad(uint, DCLFAttribute(1, first, second)));
	// Model-space normals read (1, 1, 1).
	float3 normalMS = float3(1, 1, 1);
	if ((flags & kDCLFRefractionNoNormals) == 0)
		normalMS = DCLFUnorm4(DeviceLoad(uint, DCLFAttribute(3, first, second))).xyz * 2 - 1;
	const float vertexAlpha = (flags & kDCLFRefractionVertexColors) != 0 ? DCLFUnorm4(DeviceLoad(uint, DCLFAttribute(5, first, second))).w : 1;

	World = float4x4(
		DCLFPlacements[object].World[0] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.x),
		DCLFPlacements[object].World[1] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.y),
		DCLFPlacements[object].World[2] - float4(0, 0, 0, FrameBuffer::CameraPosAdjust.z),
		float4(0, 0, 0, 1));
	// EyePos.xyz: the camera in model space. The world's scale is uniform.
	const float3x3 rotateScale = (float3x3)World;
	const float3 eyeRelative = -float3(World[0].w, World[1].w, World[2].w);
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
		float3x4 worldMatrix = Skinned::GetBoneTransformMatrixBindless(boneOffset, DCLFObjects[object].DCLFBoneRows, boneIndices, FrameBuffer::CameraPosAdjust.xyz, boneWeights);
		precise float4 positionWS = float4(mul(positionMS, transpose(worldMatrix)), 1);
		positionCS = mul(FrameBuffer::CameraViewProj, positionWS);
		const float3x3 boneRSMatrix = Skinned::GetBoneRSMatrixBindless(boneOffset, DCLFObjects[object].DCLFBoneRows, boneIndices, boneWeights);
		normalMS = normalize(mul(normalMS, transpose(boneRSMatrix)));
		normalVS = mul(FrameBuffer::CameraView, float4(normalMS, 0)).xyz;
		// As the engine draws it: its skinned stage also takes the model-space eye, though the position and normal are in world space.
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
	const float4 texcoordOffset = DCLFMaterialFrame().TexcoordOffset;
	vsout.TexCoord0 = float4(texCoord * texcoordOffset.zw + texcoordOffset.xy, max(1, 0.0013333333 * positionCS.z + 0.8),
		fade * falloff * DCLFShading[object].MaterialData.w);
	vsout.DCLFDraw = uint2(DCLFMaterialTextureIndex(0), DCLFObjectWord);
	vsout.DCLFRefractionSampler = DCLFMaterialSamplerIndex(0);
	return vsout;
}

VS_OUTPUT main(uint index : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT)
{
	DCLF_ADD_START_INSTANCE(a_instance);
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	DCLF_FOR_EACH_DRAW(a_instance, vsout = DCLFRefractionVertex(index, drawInstance));
	return vsout;
}
#	endif
#endif

#if defined(VSHADER) && defined(UTILITY_ORG)
#	define DCLF_PULLED_VERTICES
#	include "Common/DCLFVertexPull.hlsli"

#	if defined(UTILITY_ORG_SCENE)
VS_OUTPUT main(uint a_vertexID : SV_VertexID)
{
	DCLFDrawVertexLayout = SceneDraw.VertexLayout;
	const uint index = DCLFPullIndex16(SceneDraw.IndexAddress, SceneDraw.FirstIndex + a_vertexID);
	DCLFStream first = { SceneDraw.VertexAddress, SceneDraw.VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	DCLFStreamsAt(index, first, second);
	VS_INPUT input;
	input.PositionMS = float4(DCLFPullPosition(first, second).xyz, 1);
#		if defined(TEXTURE)
	input.TexCoord = DCLFPullHalf2(1, first, second);
#		endif
#		if defined(NORMALS)
	input.Normal = DCLFPullUnorm4(3, 0, first, second);
	input.Bitangent = DCLFPullUnorm4(4, 0, first, second);
#		endif
#		if defined(VC)
	input.Color = DCLFPullUnorm4(5, 0, first, second);
#		endif
#		if defined(SKINNED)
	input.BoneWeights = DCLFPullHalf4(6, first, second);
	input.BoneIndices = DCLFPullUnorm4(6, 8, first, second);
#		endif
	return DCLFShade(input);
}
#	else
// The engine's screen quad, which every shadow mask pass draws.
VS_OUTPUT main(uint a_vertexID : SV_VertexID)
{
	DCLFDrawVertexLayout = ORG_CB(ShadowMaskDraw).VertexLayout;
	const uint index = DCLFPullIndex16(ORG_CB(ShadowMaskDraw).IndexAddress, ORG_CB(ShadowMaskDraw).FirstIndex + a_vertexID);
	DCLFStream first = { ORG_CB(ShadowMaskDraw).VertexAddress, ORG_CB(ShadowMaskDraw).VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	DCLFStreamsAt(index, first, second);
	VS_OUTPUT vsout;
	vsout.PositionCS = float4(DCLFPullPosition(first, second).xy, 0, 1);
	return vsout;
}
#	endif
#endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#ifdef PSHADER

#	if defined(UTILITY_ORG_SCENE)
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
static SamplerState SampBaseSampler = SamplerDescriptorHeap[ORG_CB(ShadowMaskDraw).Samplers[0].x];
static SamplerState SampDepthSampler = SamplerDescriptorHeap[ORG_CB(ShadowMaskDraw).Samplers[0].z];
static SamplerState SampShadowMapSampler = SamplerDescriptorHeap[ORG_CB(ShadowMaskDraw).Samplers[0].w];
static SamplerComparisonState SampShadowMapSamplerComp = SamplerDescriptorHeap[ORG_CB(ShadowMaskDraw).Samplers[1].x];
static SamplerComparisonState SampFocusShadowMapSamplerComp = SamplerDescriptorHeap[ORG_CB(ShadowMaskDraw).Samplers[1].z];

static Texture2D<float4> TexBaseSampler = ResourceDescriptorHeap[ORG_CB(ShadowMaskDraw).Textures[0].x];
static Texture2D<float4> TexDepthUtilitySampler = ResourceDescriptorHeap[ORG_CB(ShadowMaskDraw).Textures[0].z];
// The plain view reads the comparison view's index (t4): latched from t3, the sun's masks read a null view (ShadowMask.h, SlotRead).
static Texture2DArray<float4> TexShadowMapSampler = ResourceDescriptorHeap[ORG_CB(ShadowMaskDraw).Textures[1].x];
static Texture2DArray<float4> TexShadowMapSamplerComp = ResourceDescriptorHeap[ORG_CB(ShadowMaskDraw).Textures[1].x];
static Texture2D<uint4> TexStencilSampler = ResourceDescriptorHeap[ORG_CB(ShadowMaskDraw).Textures[1].y];
static Texture2DArray<float4> TexFocusShadowMapSamplerComp = ResourceDescriptorHeap[ORG_CB(ShadowMaskDraw).Textures[1].z];

static float4 VPOSOffset = ORG_CB(ShadowMaskDraw).PSTechnique[0];
static float4 ShadowSampleParam = ORG_CB(ShadowMaskDraw).PSTechnique[1];
static float4 EndSplitDistances = ORG_CB(ShadowMaskDraw).PSTechnique[2];
static float4 StartSplitDistances = ORG_CB(ShadowMaskDraw).PSTechnique[3];
static float4 FocusShadowFadeParam = ORG_CB(ShadowMaskDraw).PSTechnique[4];

static float4 DebugColor = ORG_CB(ShadowMaskDraw).PSGeometry[0];
static float4 PropertyColor = ORG_CB(ShadowMaskDraw).PSGeometry[1];
static float4 AlphaTestRef = ORG_CB(ShadowMaskDraw).PSGeometry[2];
static float4 ShadowLightParam = ORG_CB(ShadowMaskDraw).PSGeometry[3];

/** Column registers from a_row, as the engine packs a column_major matrix. */
float4x3 UtilityOrgMatrix4x3(uint a_row)
{
	return transpose(float3x4(ORG_CB(ShadowMaskDraw).PSGeometry[a_row], ORG_CB(ShadowMaskDraw).PSGeometry[a_row + 1], ORG_CB(ShadowMaskDraw).PSGeometry[a_row + 2]));
}

float4x4 UtilityOrgMatrix4x4(uint a_row)
{
	return transpose(float4x4(ORG_CB(ShadowMaskDraw).PSGeometry[a_row], ORG_CB(ShadowMaskDraw).PSGeometry[a_row + 1], ORG_CB(ShadowMaskDraw).PSGeometry[a_row + 2],
		ORG_CB(ShadowMaskDraw).PSGeometry[a_row + 3]));
}

// Built where it is used: AMD keeps a static array that a pixel indexes in scratch memory.
float4x3 FocusShadowMapProjOf(uint a_index) { return UtilityOrgMatrix4x3(4 + 3 * a_index); }
#		if defined(RENDER_SHADOWMASK)
static float4x3 ShadowMapProj[3] = { UtilityOrgMatrix4x3(16), UtilityOrgMatrix4x3(19), UtilityOrgMatrix4x3(22) };
#		else
static float4x4 ShadowMapProj[3] = { UtilityOrgMatrix4x4(16), UtilityOrgMatrix4x4(20), UtilityOrgMatrix4x4(24) };
#		endif

static float AlphaTestRefRS = ORG_CB(ShadowMaskDraw).AlphaTestRefRS;
#	endif
#endif

#if defined(PSHADER) && !defined(UTILITY_ORG)
SamplerState SampBaseSampler : register(s0);
SamplerState SampNormalSampler : register(s1);
SamplerState SampDepthSampler : register(s2);
SamplerState SampShadowMapSampler : register(s3);
SamplerComparisonState SampShadowMapSamplerComp : register(s4);
SamplerState SampStencilSampler : register(s5);
SamplerComparisonState SampFocusShadowMapSamplerComp : register(s6);
SamplerState SampGrayscaleSampler : register(s7);

// A pixel wave can hold quads of several draws of one indirect call, so the index is not wave-uniform.
Texture2D<float4> DCLFDiffuse(uint a_index)
{
	return ResourceDescriptorHeap[NonUniformResourceIndex(a_index)];
}
#	define TexBaseSampler DCLFDiffuse(input.DCLFDraw.x)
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

float4x3 FocusShadowMapProjOf(uint a_index) { return FocusShadowMapProj[a_index]; }

cbuffer AlphaTestRefCB : register(b11)
{
	float AlphaTestRefRS : packoffset(c0);
}
#endif

#ifdef PSHADER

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
static float DCLFShadowAlphaRef;
#		define AlphaTestRefRS DCLFShadowAlphaRef
#	elif defined(DCLF_PULLED)
#		define AlphaTestRefRS (DCLFObjects[DCLFObjectIndex].AlphaTestRef)
#	endif

#	if defined(DCLF_PULLED) && defined(RENDER_DEPTH) && defined(ALPHA_TEST)
// The depth pass's AlphaTestRef.x, as BSUtilityShader::SetupGeometry writes it for a Lighting property from the object's threshold (which is
// AlphaTestRefRS * 255). The shadow maps do not test it.
float DCLFDepthAlphaTestRef()
{
	if (DCLFObjects[DCLFObjectIndex].DCLFRecordFlags & kDCLFRecordAlphaBlended)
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

#	if defined(DCLF_REFRACTION)
// The engine's RENDER_NORMAL output (below). The pipeline draws both sides, so a one-sided object's back faces are discarded here.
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
	psout.Color.z = input.Normal.w * input.TexCoord0.w;
	psout.Color.w = 1;
	return psout;
}
#	elif defined(DCLF_EMPTY_PIXEL)
// Empty, so the pipeline tests depth before it shades. A TEXTURE technique's test below cannot discard here: its alpha is 1 and the
// reference at most 1.
void main(PS_INPUT input)
{
}
#	endif
#endif  // PSHADER

#if defined(PSHADER) && !defined(DCLF_REFRACTION) && !defined(DCLF_EMPTY_PIXEL)
#	if defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
void ClipWindowCaster(PS_INPUT input)
{
	// Clamping and raster bias flatten sunward meshes onto the cascade's near plane.
	if (input.DCLFWindowEntries.x != 0xFFFFFFFFu) {
		Texture2D<float> casterEntries = ResourceDescriptorHeap[NonUniformResourceIndex(input.DCLFWindowEntries.x)];
		// The volumetric lighting's copy of a cascade is smaller than the cascade, whose entry map it reads.
		WindowShadow::ClipSunwardCaster(casterEntries, input.PositionCS.xy * asfloat(input.DCLFWindowEntries.y), input.CasterClipZW.x / input.CasterClipZW.y);
	}
}
#	endif

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;
#	if defined(DCLF_PULLED)
	DCLFObjectWord = input.DCLFDraw.y;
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

	// The stencil holds a focus target's index + 1. D3D12's stencil view returns it in green, Vulkan's stencil plane view in red.
#			if defined(FOCUS_SHADOW)
	uint3 stencilDimensions;
	TexStencilSampler.GetDimensions(0, stencilDimensions.x, stencilDimensions.y, stencilDimensions.z);
	uint4 stencilTexel = TexStencilSampler.Load(int3(stencilDimensions.xy * depthUv, 0));
#				if defined(UTILITY_ORG) && defined(__spirv__)
	stencilValue = stencilTexel.x;
#				else
	stencilValue = stencilTexel.y;
#				endif
	// There are four focus slots.
	stencilValue = stencilValue <= 4 ? stencilValue : 0;
#			endif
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
			float3 focusShadowMapPosition = mul(transpose(FocusShadowMapProjOf(focusShadowIndex)), float4(positionMS.xyz, 1));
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
	}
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
		float3 focusShadowMapPosition = mul(transpose(FocusShadowMapProjOf(focusShadowIndex)), float4(positionMS.xyz, 1));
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
	if (-AlphaTestRefRS + testAlpha < 0) {
		discard;
	}
#	endif

#	if defined(DCLF_SHADOW_ALPHA)
	psout.Color = 0;
	return psout;
#	endif

#	if defined(RENDER_SHADOWMASK_ANY)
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

#endif
