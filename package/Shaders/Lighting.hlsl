// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

#define LIGHTING
#define PHYSSKY_CACHED_DIRLIGHT_TR

#if defined(CS_ORG_BINDLESS)
#	include "SceneRenderer/LightingOrgBindings.hlsli"
#endif

#include "Common/ColorManagement.hlsli"
#include "Common/DCLFObjects.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/LodLandscape.hlsli"
#include "Common/Math.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"

// A DCLF pass carries the shadow bits the object can take (StaticShadowBits). BuildDrawsCS decides them per draw, as GetRenderPasses' light
// selection would this frame.
uint PixelDescriptor()
{
#if defined(DCLF_BINDLESS)
	uint descriptor = Permutation::PixelShaderDescriptor;
	if (DCLFSunMiss)
		descriptor &= ~Permutation::LightingFlags::ShadowDir;
	if (descriptor & Permutation::LightingFlags::ShadowDir)
		descriptor |= Permutation::LightingFlags::DefShadow;
	else if (DCLFLocalShadowMask == 0)
		descriptor &= ~Permutation::LightingFlags::DefShadow;
	return descriptor;
#else
	return Permutation::PixelShaderDescriptor;
#endif
}

#if defined(DCLF_BINDLESS)
// The draw's shadow lights (LightLimitFix.hlsli's ShadowBitMaskOf), which BuildDrawsCS selects by the bound alone. The engine gives them only
// to a pass that may have deferred shadows (AE 107784's flag, AE 106516). A pass without its static bits drops them here, or a blended
// object would take each light unshadowed.
uint DCLFShadowLightMask()
{
	return (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::DefShadow) ? DCLFLocalShadowMask : 0;
}
#	define DCLF_SHADOW_LIGHT_MASK DCLFShadowLightMask()
#endif

#include "Common/Random.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Skinned.hlsli"
#include "Common/Triplanar.hlsli"

#if defined(DCLF_PULLED_ROWS)
void DCLFPermutationStatics()
{
	Permutation::VertexShaderDescriptor = DCLFPermutationVertexDescriptor();
	Permutation::PixelShaderDescriptor = DCLFPermutationPixelDescriptor();
	Permutation::ExtraShaderDescriptor = DCLFRowUint(DCLFPipelineRowAddress, kDCLFPermutationBlock + 8);
	Permutation::ExtraFeatureDescriptor = DCLFRowUint(DCLFPipelineRowAddress, kDCLFPermutationBlock + 12);
}
#endif  // DCLF_PULLED_ROWS

#if defined(FACEGEN) || defined(FACEGEN_RGB_TINT)
#	define SKIN
#endif

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#if (defined(TREE_ANIM) || defined(LANDSCAPE)) && !defined(VC)
#	define VC
#endif  // TREE_ANIM || LANDSCAPE || !VC

#if defined(LODOBJECTS) || defined(LODOBJECTSHD) || defined(LODLANDNOISE) || defined(WORLD_MAP)
#	define LOD
#endif

// The terrain virtual texture bake blends the layers itself, so it never reads the virtual texture.
#if defined(EM_VT_BAKE)
#	undef EM_TERRAIN_VT
#endif
// ORG builds other than DCLF's bind no terrain virtual texture (t23, t27, t32, t33), so their land blends its layers directly.
#if defined(CS_ORG_BINDLESS)
#	undef EM_TERRAIN_VT
#endif
// Where LOD terrain draws its LOD textures, loaded land fades to them over the grid's outer ring. Only DCLF's rows hold the ring.
// The engine's technique 19 sets the define too, also for the menu build, which has no ring.
#undef LOD_LAND_BLEND
#if defined(LANDSCAPE) && defined(DCLF_BINDLESS) && !defined(EM_LOD_TERRAIN_LAYERS) && !defined(EM_VT_BAKE)
#	define LOD_LAND_BLEND
#endif

#if defined(VSHADER)
struct VS_INPUT
{
	float4 Position: POSITION0;
	float2 TexCoord0: TEXCOORD0;
#	if !defined(MODELSPACENORMALS)
	float4 Normal: NORMAL0;
	float4 Bitangent: BINORMAL0;
#	endif  // !MODELSPACENORMALS

#	if defined(VC)
	float4 Color: COLOR0;
#		if defined(LANDSCAPE)
	float4 LandBlendWeights1: TEXCOORD2;
	float4 LandBlendWeights2: TEXCOORD3;
#		endif  // LANDSCAPE
#	endif      // VC
#	if defined(SKINNED)
	float4 BoneWeights: BLENDWEIGHT0;
	float4 BoneIndices: BLENDINDICES0;
#	endif  // SKINNED
#	if defined(EYE)
	float EyeParameter: TEXCOORD2;
#	endif  // EYE
};
#endif

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
#if (defined(PROJECTED_UV) && !defined(SKINNED)) || defined(LANDSCAPE)
	float4
#else
	float2
#endif  // (defined (PROJECTED_UV) && !defined(SKINNED)) || defined(LANDSCAPE)
		TexCoord0: TEXCOORD0;

#if defined(WORLD_MAP)
	float3 InputPosition: TEXCOORD4;
#endif

#if defined(SKINNED) || !defined(MODELSPACENORMALS)
	float3 TBN0: TEXCOORD1;
	float3 TBN1: TEXCOORD2;
	float3 TBN2: TEXCOORD3;
#endif  // defined(SKINNED) || !defined(MODELSPACENORMALS)
#if defined(EYE)
	float3 EyeNormal: TEXCOORD6;
#elif defined(LANDSCAPE)
	float4 LandBlendWeights1: TEXCOORD6;
	float4 LandBlendWeights2: TEXCOORD7;
#elif defined(PROJECTED_UV) && !defined(SKINNED)
	float3 TexProj: TEXCOORD7;
#endif  // EYE

	float4 WorldPosition: POSITION1;
	float4 PreviousWorldPosition: POSITION2;
	float4 Color: COLOR0;
	float4 FogParam: COLOR1;

	float3 ModelPosition: TEXCOORD12;
#if defined(DCLF_PULLED)
	// By this the pixel stage reads the draw's sequence (DCLFDrawSequence). Its five words as attributes would cost the terrain shader a warp of
	// occupancy.
	nointerpolation uint DCLFDrawInstance: TEXCOORD15;
#	if defined(DCLF_DEPTH_TEX)
	nointerpolation uint2 DCLFDepthTex: TEXCOORD14;
#	endif
#endif
};

// DCLF's foliage visibility path: the Z-prepass's alpha-tested stages also write the pixel's ID (DCLF_FOLIAGE_ID), and compute stages run the
// vertex stage's code for a draw (DCLF_FOLIAGE_POSE) and the pixel stage's for the IDs' pixels (DCLF_FOLIAGE_LIGHT).
#if defined(DCLF_FOLIAGE_ID) || defined(DCLF_FOLIAGE)
#	include "SceneRenderer/FoliageVisibility.hlsli"
#	include "Common/LinearDispatch.hlsli"
#endif

#if defined(DCLF_DEPTH_ALPHA)
// For Z-prepass builds whose alpha is the diffuse texture's at the mesh's own coordinates: the stages carry only what the alpha test reads.
// The plugin defines it for both, as the vertex stage's own defines lack some techniques (ShaderPrograms::LightingDepthAlpha).
struct DCLF_DEPTH_ALPHA_VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float3 Surface: TEXCOORD0;  // the texture coordinates, and the vertex colour's alpha
	// The diffuse texture's heap index, its sampler's with the kDCLFDepth* bits, the object word, and the draw's instance.
	nointerpolation uint4 DCLFDraw: TEXCOORD1;
#	if defined(DCLF_FOLIAGE_ID)
	nointerpolation uint DCLFFoliageId: TEXCOORD2;  // FoliageIdWord, 0 for a draw without a number
#	endif
};
static const uint kDCLFDepthAlphaMask = 1u << 30;  // LightingFlags::AdditionalAlphaMask
static const uint kDCLFDepthIndexMask = kDCLFDepthAlphaMask - 1;
#endif

#ifdef VSHADER

#	if defined(LIGHTING_ORG)
static float4 HighDetailRange = LightingDraw.VSTechnique[0];
static float4 FogParam = LightingDraw.VSTechnique[1];
static float4 FogNearColor = LightingDraw.VSTechnique[2];
static float4 FogFarColor = LightingDraw.VSTechnique[3];
static float4 LeftEyeCenter = LightingDraw.VSMaterial[0];
static float4 RightEyeCenter = LightingDraw.VSMaterial[1];
static float4 TexcoordOffset = LightingDraw.VSMaterial[2];
static row_major float3x4 World = float3x4(LightingDraw.VSGeometry[0], LightingDraw.VSGeometry[1], LightingDraw.VSGeometry[2]);
static row_major float3x4 PreviousWorld = float3x4(LightingDraw.VSGeometry[3], LightingDraw.VSGeometry[4], LightingDraw.VSGeometry[5]);
static float4 LandBlendParams = LightingDraw.VSGeometry[7];
static float4 TreeParams = LightingDraw.VSGeometry[8];
static float2 WindTimers = LightingDraw.VSGeometry[9].xy;
static row_major float3x4 TextureProj = float3x4(LightingDraw.VSGeometry[10], LightingDraw.VSGeometry[11], LightingDraw.VSGeometry[12]);
static float IndexScale = LightingDraw.VSGeometry[13].x;
static row_major float3x3 ScreenProj = (float3x3)FrameBuffer::CameraView;
static row_major float4x4 ViewProj = FrameBuffer::CameraViewProj;
static float3 BonesPivot = FrameBuffer::CameraPosAdjust.xyz;
static float3 PreviousBonesPivot = FrameBuffer::CameraPreviousPosAdjust.xyz;
#	else
// The frame's values, the same for every draw.
cbuffer DCLFFrameFog : register(b13)
{
	float4 FogParam : packoffset(c0);
	float4 FogNearColor : packoffset(c1);
	float4 FogFarColor : packoffset(c2);
	// The extras' frame inputs (LightingConstants.h, ExtrasFrame): the land blend's position in xy and its switch in z, and the ProjectedUV projection's rows.
	float4 DCLFExtrasLandBlend : packoffset(c3);
	row_major float4x4 DCLFExtrasProjection : packoffset(c4);
	// LightingFrameVertex (LightingConstants.h).
	float4 HighDetailRange : packoffset(c8);  // loaded cells center in xy, absolute, size in zw
};

cbuffer PerMaterial : register(b1)
{
	float4 LeftEyeCenter : packoffset(c0);
	float4 RightEyeCenter : packoffset(c1);
};

#		if !defined(__spirv__)
// DXIL refuses two blocks at one register, and FrameBuffer's PerFrame is b12 too. DCLF's D3D12 builds read both as VS b12.
cbuffer VS_PerFrame : register(b12, space1)
#		else
cbuffer VS_PerFrame : register(b12)
#		endif
{
	row_major float3x3 ScreenProj : packoffset(c0);
	row_major float4x4 ViewProj : packoffset(c8);
	// posAdjust and its previous value: the skinning pivot, and the eye the absolute object records are made relative to.
	float3 BonesPivot : packoffset(c40);
	float3 PreviousBonesPivot : packoffset(c41);
};
#	endif  // LIGHTING_ORG

#	if defined(DCLF_BINDLESS)
// Per object: the landscape blend parameters (MTLand) and the ProjectedUV matrix come from the object's extras rows, completed from the
// frame's inputs as the engine's SetupGeometry makes them. An object without extras points at row 0, which nothing reads for it.
float4 DCLFLandBlendParamsOf(uint a_object)
{
	const float4 own = DCLFExtras[DCLFObjects[a_object].DCLFExtraOffset];
	return float4(own.xy, DCLFExtrasLandBlend.xy - float2(DCLFPlacements[a_object].World[0].w, DCLFPlacements[a_object].World[1].w));
}
/** 1 where the land has a LOD diffuse to fade to and the engine blends LOD land, else 0. */
float DCLFLandLodFadeOf(uint a_object)
{
	return DCLFExtras[DCLFObjects[a_object].DCLFExtraOffset].z * DCLFExtrasLandBlend.z;
}
float3x4 DCLFTextureProjOf(uint a_object)
{
	const uint extras = DCLFObjects[a_object].DCLFExtraOffset;
	// The static land-blend row's x (kTextureProj*): the shape's own rows (2), the projection alone (1), or World x the projection (0).
	const float mode = DCLFExtras[extras].x;
	if (mode == 2)
		return float3x4(DCLFExtras[extras + 1], DCLFExtras[extras + 2], DCLFExtras[extras + 3]);
	float4x4 product = DCLFExtrasProjection;
	if (mode == 0) {
		const float4 w0 = DCLFPlacements[a_object].World[0], w1 = DCLFPlacements[a_object].World[1], w2 = DCLFPlacements[a_object].World[2];
		const float4x4 world = float4x4(float4(w0.x, w1.x, w2.x, 0), float4(w0.y, w1.y, w2.y, 0), float4(w0.z, w1.z, w2.z, 0), float4(w0.w, w1.w, w2.w, 1));
		product = mul(world, DCLFExtrasProjection);
	}
	const float4x4 columns = transpose(product);
	return float3x4(columns[0], columns[1], columns[2]);
}
// `precise` keeps the depth and colour epochs and the native draws the same to the bit.
static precise float3x4 World;
static precise float3x4 PreviousWorld;
static float4 TreeParams;
static float2 WindTimers;
static float4 LandBlendParams;
static row_major float3x4 TextureProj;
// Called by each main once it knows its object. The placement holds both worlds absolute.
void DCLFVertexObjectStatics()
{
	const DCLFPlacement placement = DCLFPlacements[DCLFObjectIndex];
	World = float3x4(placement.World[0] - float4(0, 0, 0, BonesPivot.x), placement.World[1] - float4(0, 0, 0, BonesPivot.y),
		placement.World[2] - float4(0, 0, 0, BonesPivot.z));
	PreviousWorld = float3x4(placement.PreviousWorld[0] - float4(0, 0, 0, PreviousBonesPivot.x),
		placement.PreviousWorld[1] - float4(0, 0, 0, PreviousBonesPivot.y), placement.PreviousWorld[2] - float4(0, 0, 0, PreviousBonesPivot.z));
	TreeParams = DCLFTreeParamsOf(DCLFObjectIndex);
	WindTimers = DCLFWindTimersOf(DCLFObjectIndex);
	LandBlendParams = DCLFLandBlendParamsOf(DCLFObjectIndex);
	TextureProj = DCLFTextureProjOf(DCLFObjectIndex);
}
#	endif  // DCLF_BINDLESS

#	if defined(TREE_ANIM)
float2 GetTreeShiftVector(float4 position, float4 color)
{
	precise float4 tmp1 = (TreeParams.w * TreeParams.y).xxxx * WindTimers.xxyy;
	precise float4 tmp2 = float4(0.1, 0.25, 0.1, 0.25) * tmp1 + dot(position.xyz, 1.0.xxx).xxxx;
	precise float4 tmp3 = abs(-1.0.xxxx + 2.0.xxxx * frac(0.5.xxxx + tmp2.xyzw));
	precise float4 tmp4 = (tmp3 * tmp3) * (3.0.xxxx - 2.0.xxxx * tmp3);
	precise float2 shift = (tmp4.xz + 0.1.xx * tmp4.yw) * (TreeParams.z * color.w).xx;
	return shift;
}
#	endif  // TREE_ANIM

// DCLF's draws read the wind and the trees' bend data from the tree LOD wind buffer (Features/TreeWind/TreeLodWind.cpp).
#	if defined(TREE_WIND) && defined(VC) && !defined(TREE_ANIM) && !defined(LOD) && !defined(LODLANDSCAPE) && !defined(LANDSCAPE) && !defined(SKINNED) && !defined(EYE) && \
		!defined(LIGHTING_ORG)
#		define TREE_WIND_VS
// The frame's TreeWindCB in rows 0-4, latched by the depth commit, so the Z-prepass and the colour pass read the same wind. Then each object
// LOD tree shape's bend data.
StructuredBuffer<uint4> DCLFTreeLodWind : register(t99);
// Set before the wind is read.
static uint DCLFTreeLodStart;
static uint DCLFVertexIndex;
#		define TREE_WIND_BEND_ROW(a_row) DCLFTreeLodWind[DCLFTreeLodStart + (a_row)]
#		include "TreeWind/TreeWind.hlsli"
bool DCLFTreeLodWindOf(uint a_object)
{
	DCLFTreeLodStart = DCLFTreeLodWindStartOf(a_object);
	if (DCLFTreeLodStart == 0)
		return false;
	TreeWind::Wind = asfloat(DCLFTreeLodWind[0]);
	TreeWind::Params = asfloat(DCLFTreeLodWind[1]);
	TreeWind::Shape = asfloat(DCLFTreeLodWind[2]);
	TreeWind::Detail = asfloat(DCLFTreeLodWind[3]);
	TreeWind::Gusts = asfloat(DCLFTreeLodWind[4]);
	return TreeWind::IsEnabled();
}
#	endif

#	if defined(EXTENDED_MATERIALS) && defined(EM_TERRAIN_VT) && (defined(LODLANDSCAPE) || defined(LODLANDNOISE)) && !defined(WORLD_MAP)
#		define EM_LOD_TERRAIN_VS
#		include "ExtendedMaterials/ExtendedMaterialsLodTerrain.hlsli"
#	endif

VS_OUTPUT DCLFShade(VS_INPUT input)
{
	VS_OUTPUT vsout;

	precise float4 inputPosition = float4(input.Position.xyz, 1.0);

#	if defined(EM_LOD_TERRAIN_VS)
	{
		// LOD meshes carry simplified, rounded heights, so where they meet the loaded cells their edge steps away from
		// the loaded land's. A vertex near the camera takes its height from the LAND data (LodTerrainSnap), so a
		// boundary vertex on the 128-unit LAND grid lands on the loaded land's edge. The vanilla drop below still sinks
		// the vertices inside the loaded cells. Drawcall Limit Fix's depth prepass runs this too.
		// shortcut: between LOD edge vertices coarser than the grid the LOD edge stays a chord of the loaded land's;
		// add a skirt if those slivers show.
		// World is relative to the draw's eye. The world map's variant builds without this block, in the prepass too.
		const float4 snapEye = float4(BonesPivot.xyz, 1.0);
		precise float3 snapWorld = mul(World, inputPosition).xyz;
		inputPosition.z += LodTerrainSnap(snapWorld, snapEye) * rcp(World[2][2]);
	}
#	endif
#	if defined(LODLANDNOISE) || defined(LODLANDSCAPE)
#		if defined(WORLD_MAP) && defined(DCLF_BINDLESS)
	// The world map has no loaded land to make room for.
#		elif defined(DCLF_BINDLESS)
	// DCLF keeps HighDetailRange's centre absolute, so the Z-prepass and the colour pass lower the same vertices.
	inputPosition = LodLandscape::AdjustLodLandscapeVertexPositionMS(inputPosition, float4x4(World, float4(0, 0, 0, 1)), HighDetailRange - float4(BonesPivot.xy, 0, 0));
#		else
	inputPosition = LodLandscape::AdjustLodLandscapeVertexPositionMS(inputPosition, float4x4(World, float4(0, 0, 0, 1)), HighDetailRange);
#		endif
#	endif  // defined(LODLANDNOISE) || defined(LODLANDSCAPE)                                                                   \

	precise float4 previousInputPosition = inputPosition;

#	if defined(TREE_ANIM)
	precise float2 treeShiftVector = GetTreeShiftVector(input.Position, input.Color);
	float3 normal = -1.0.xxx + 2.0.xxx * input.Normal.xyz;

	inputPosition.xyz += normal.xyz * treeShiftVector.x;
	previousInputPosition.xyz += normal.xyz * treeShiftVector.y;
#	endif

#	if defined(TREE_WIND_VS)
	const uint vertexID = DCLFVertexIndex;
	if (DCLFTreeLodWindOf(DCLFObjectIndex)) {
		precise float nearScale = TreeWind::GetNearScale(World, input.Position.xyz);
		inputPosition.xy += TreeWind::GetOffset(input.Position.xyz, TreeWind::Wind.x, vertexID, nearScale);
		previousInputPosition.xy += TreeWind::GetOffset(input.Position.xyz, TreeWind::Wind.y, vertexID, nearScale);
	}
#	endif

#	if defined(SKINNED)
	precise int4 actualIndices = 765.01.xxxx * input.BoneIndices.xyzw;

#		if defined(DCLF_BINDLESS)
	float3x4 previousWorldMatrix =
		Skinned::GetBoneTransformMatrixBindless(DCLFObjects[DCLFObjectIndex].DCLFPreviousBoneOffset, DCLFObjects[DCLFObjectIndex].DCLFBoneRows, actualIndices, PreviousBonesPivot, input.BoneWeights);
#		else
	float3x4 previousWorldMatrix =
		Skinned::GetBoneTransformMatrix(PreviousBones, actualIndices, PreviousBonesPivot, input.BoneWeights);
#		endif
	precise float4 previousWorldPosition =
		float4(mul(previousInputPosition, transpose(previousWorldMatrix)), 1);

#		if defined(DCLF_BINDLESS)
	float3x4 worldMatrix = Skinned::GetBoneTransformMatrixBindless(DCLFObjects[DCLFObjectIndex].DCLFBoneOffset, DCLFObjects[DCLFObjectIndex].DCLFBoneRows, actualIndices, BonesPivot, input.BoneWeights);
#		else
	float3x4 worldMatrix = Skinned::GetBoneTransformMatrix(Bones, actualIndices, BonesPivot, input.BoneWeights);
#		endif
	precise float4 worldPosition = float4(mul(inputPosition, transpose(worldMatrix)), 1);

	// The colour pass tests EQUAL against the Z-prepass, maybe from another vertex module, so the clip position must be the same to the bit.
	precise float4 viewPos = mul(ViewProj, worldPosition);
#	else   // !SKINNED
	precise float4 previousWorldPosition = float4(mul(PreviousWorld, previousInputPosition), 1);
	precise float4 worldPosition = float4(mul(World, inputPosition), 1);
	precise float4x4 world4x4 = float4x4(World[0], World[1], World[2], float4(0, 0, 0, 1));
	precise float4x4 modelView = mul(ViewProj, world4x4);
	precise float4 viewPos = mul(modelView, inputPosition);
#	endif  // SKINNED

	vsout.Position = viewPos;
#	if defined(DCLF_BINDLESS)
	// On top of the pipeline's depth bias. The view has no translation, so this matrix entry is the projection's: about -near.
	vsout.Position = DCLFDecalNudged(vsout.Position, DCLFObjectIndex, abs(FrameBuffer::CameraViewProj[2][3]));
#	endif

#	if defined(LODLANDNOISE) || defined(LODLANDSCAPE)
	// Precise like viewPos: a fused multiply-add in only one of the modules would move the distant LOD land's depth by an ulp.
	precise float lodDepthOffset = min(1, 1e-4 * max(0, viewPos.z - 70000)) * 0.5;
	precise float lodDepth = viewPos.z + lodDepthOffset;
	vsout.Position.z = lodDepth;
#	endif

#	if !defined(LIGHTING_ORG)
	const float4 TexcoordOffset = DCLFMaterialFrame().TexcoordOffset;
#	endif
	// The Z-prepass's alpha test and the colour pass's must sample the same texels.
	precise float2 uv = input.TexCoord0.xy * TexcoordOffset.zw + TexcoordOffset.xy;
#	if defined(LANDSCAPE)
	vsout.TexCoord0.zw = (uv * 0.010416667.xx + LandBlendParams.xy) * float2(1, -1) + float2(0, 1);
#	elif defined(PROJECTED_UV) && !defined(SKINNED)
	vsout.TexCoord0.z = mul(TextureProj[0], inputPosition);
	vsout.TexCoord0.w = mul(TextureProj[1], inputPosition);
#	endif
	vsout.TexCoord0.xy = uv;

#	if defined(WORLD_MAP)
	// The overlay is anchored in the world, so the eye added here is the one worldPosition is relative to. The engine's
	// WorldMapOverlayParameters holds the last update's eye, which the drawn camera moves away from between two updates.
	vsout.InputPosition.xyz = BonesPivot + worldPosition.xyz;
#	endif

#	if defined(SKINNED)
#		if defined(DCLF_BINDLESS)
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrixBindless(DCLFObjects[DCLFObjectIndex].DCLFBoneOffset, DCLFObjects[DCLFObjectIndex].DCLFBoneRows, actualIndices, input.BoneWeights);
#		else
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrix(Bones, actualIndices, input.BoneWeights);
#		endif
#	endif

#	if !defined(MODELSPACENORMALS)
#		if defined(LANDSCAPE)
	// Land vertices store the tangent's x as (x + 1) / 2 (TESObjectLAND::CreateQuadGeometry).
	float tangentX = input.Position.w * 2 - 1;
#		else
	float tangentX = input.Position.w;
#		endif
	float3x3 tbn = float3x3(
		float3(tangentX, input.Normal.w * 2 - 1, input.Bitangent.w * 2 - 1),
		input.Bitangent.xyz * 2.0.xxx + -1.0.xxx,
		input.Normal.xyz * 2.0.xxx + -1.0.xxx);
	float3x3 tbnTr = transpose(tbn);

#		if defined(SKINNED)
	float3x3 worldTbnTr = transpose(mul(transpose(tbnTr), transpose(boneRSMatrix)));
	float3x3 worldTbnTrTr = transpose(worldTbnTr);
	worldTbnTrTr[0] = normalize(worldTbnTrTr[0]);
	worldTbnTrTr[1] = normalize(worldTbnTrTr[1]);
	worldTbnTrTr[2] = normalize(worldTbnTrTr[2]);
	worldTbnTr = transpose(worldTbnTrTr);
	vsout.TBN0.xyz = worldTbnTr[0];
	vsout.TBN1.xyz = worldTbnTr[1];
	vsout.TBN2.xyz = worldTbnTr[2];
#		else
	vsout.TBN0.xyz = mul(tbn, World[0].xyz);
	vsout.TBN1.xyz = mul(tbn, World[1].xyz);
	vsout.TBN2.xyz = mul(tbn, World[2].xyz);
	float3x3 tempTbnTr = transpose(float3x3(vsout.TBN0.xyz, vsout.TBN1.xyz, vsout.TBN2.xyz));
	tempTbnTr[0] = normalize(tempTbnTr[0]);
	tempTbnTr[1] = normalize(tempTbnTr[1]);
	tempTbnTr[2] = normalize(tempTbnTr[2]);
	tempTbnTr = transpose(tempTbnTr);
	vsout.TBN0.xyz = tempTbnTr[0];
	vsout.TBN1.xyz = tempTbnTr[1];
	vsout.TBN2.xyz = tempTbnTr[2];
#		endif
#	elif defined(SKINNED)
	float3x3 boneRSMatrixTr = transpose(boneRSMatrix);
	float3x3 worldTbnTr = transpose(float3x3(normalize(boneRSMatrixTr[0]),
		normalize(boneRSMatrixTr[1]), normalize(boneRSMatrixTr[2])));

	vsout.TBN0.xyz = worldTbnTr[0];
	vsout.TBN1.xyz = worldTbnTr[1];
	vsout.TBN2.xyz = worldTbnTr[2];
#	endif

#	if defined(LANDSCAPE)
	vsout.LandBlendWeights1 = input.LandBlendWeights1;
	// w: weight of the LOD blend ring, 1 where loaded land has fully faded to the LOD diffuse (LOD_LAND_BLEND).
	vsout.LandBlendWeights2 = float4(input.LandBlendWeights2.xyz, 0.0);
#		if defined(LOD_LAND_BLEND)
	const float2 gridOffset = LandBlendParams.zw - input.Position.xy;
	vsout.LandBlendWeights2.w = (1 - saturate(0.000375600968 * (9625.59961 - length(gridOffset)))) * DCLFLandLodFadeOf(DCLFObjectIndex);
#		endif
#	elif defined(PROJECTED_UV) && !defined(SKINNED)
	float3x3 texProjWorld3x3 = float3x3(World[0].xyz, World[1].xyz, World[2].xyz);
	vsout.TexProj = mul(texProjWorld3x3, TextureProj[2].xyz);
#	endif

#	if defined(EYE)
	precise float4 modelEyeCenter = float4(LeftEyeCenter.xyz + input.EyeParameter.xxx * (RightEyeCenter.xyz - LeftEyeCenter.xyz), 1);
	vsout.EyeNormal.xyz = normalize(worldPosition.xyz - mul(modelEyeCenter, transpose(worldMatrix)));
#	endif  // EYE

	vsout.WorldPosition = worldPosition;
	vsout.PreviousWorldPosition = previousWorldPosition;

#	if defined(VC)
	vsout.Color = input.Color;
#	else
	vsout.Color = 1.0.xxxx;
#	endif  // VC

	float fogColorParam = min(FogParam.w,
		exp2(FogParam.z * log2(saturate(length(viewPos.xyz) * FogParam.y - FogParam.x))));

	vsout.FogParam.xyz = lerp(ColorManagement::SRGBToWorking(FogNearColor.xyz), ColorManagement::SRGBToWorking(FogFarColor.xyz), fogColorParam);
	vsout.FogParam.w = fogColorParam;

	vsout.ModelPosition = input.Position.xyz;

	return vsout;
}

#	include "SceneRenderer/LightingVertexStages.hlsli"
#endif  // VSHADER

typedef VS_OUTPUT PS_INPUT;

#if defined(TERRAIN_BLENDING)
// Terrain Blending is loaded; objects only read its settings, so they keep this after the undef below.
#	define TERRAIN_BLENDING_OBJECTS
#endif
// With the terrain virtual texture objects fade into the ground themselves (EM_TERRAIN_VT_OBJECTS), and terrain draws opaque.
#if !defined(LANDSCAPE) || defined(EM_TERRAIN_VT)
#	undef TERRAIN_BLENDING
#endif

#if defined(DEFERRED)
struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;
	float4 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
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
	float4 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
};
#endif

#ifdef PSHADER

#	if defined(DCLF_FOLIAGE_LIGHT)
// A compute stage has no quads, so its main sets the pixel's screen derivatives.
static float2 FoliageUvDdx, FoliageUvDdy;
static float3 FoliagePositionDdx, FoliagePositionDdy;
#		define LIGHTING_UV_DDX(a_uv) FoliageUvDdx
#		define LIGHTING_UV_DDY(a_uv) FoliageUvDdy
#		define LIGHTING_POSITION_DDX(a_input) FoliagePositionDdx
#		define LIGHTING_POSITION_DDY(a_input) FoliagePositionDdy
#		define LIGHTING_SAMPLE(TEX, SAMP, UV) TEX.SampleGrad(SAMP, UV, FoliageUvDdx, FoliageUvDdy)
#		define LIGHTING_SAMPLE_BIAS(TEX, SAMP, UV, BIAS) TEX.SampleGrad(SAMP, UV, FoliageUvDdx* exp2(BIAS), FoliageUvDdy* exp2(BIAS))
// SAMP comes expanded, through MESH_TV_SAMPLE_BIAS.
#		define LIGHTING_SAMPLE_MIP(TEX, SAMP, UV) TEX.SampleGrad(DCLFBiased_##SAMP, UV, FoliageUvDdx* FoliageGradientScale(), FoliageUvDdy* FoliageGradientScale())
#		define LIGHTING_SAMPLE_SCREEN(TEX, SAMP, UV) TEX.SampleLevel(SAMP, UV, 0)
// The Z-prepass tested the pixel's alpha.
#		define LIGHTING_DISCARD
#		define CAUSTICS_POSITION_DDX (FoliagePositionDdx.xy * exp2(SharedData::MipBias))
#		define CAUSTICS_POSITION_DDY (FoliagePositionDdy.xy * exp2(SharedData::MipBias))
#	else
#		define LIGHTING_UV_DDX(a_uv) ddx(a_uv)
#		define LIGHTING_UV_DDY(a_uv) ddy(a_uv)
#		define LIGHTING_POSITION_DDX(a_input) ddx(a_input.WorldPosition.xyz)
#		define LIGHTING_POSITION_DDY(a_input) ddy(a_input.WorldPosition.xyz)
#		define LIGHTING_SAMPLE(TEX, SAMP, UV) TEX.Sample(SAMP, UV)
#		define LIGHTING_SAMPLE_BIAS(TEX, SAMP, UV, BIAS) TEX.SampleBias(SAMP, UV, BIAS)
#		define LIGHTING_SAMPLE_MIP(TEX, SAMP, UV) TEX.SampleBias(SAMP, UV, SharedData::MipBias)
#		define LIGHTING_SAMPLE_SCREEN(TEX, SAMP, UV) TEX.Sample(SAMP, UV)
#		define LIGHTING_DISCARD discard
#	endif

// The inner layer moves to t7, so that t8 keeps the projected normal (Integrations/ExtendedMaterials/ProjectedMultilayer.cpp).
#	if defined(EXTENDED_MATERIALS) && defined(MULTI_LAYER_PARALLAX) && defined(PROJECTED_UV)
#		define PROJECTED_MLP
#	endif

#	if defined(TRUE_PBR) && !defined(LODLANDSCAPE) && !defined(LODLANDNOISE)
static const bool PBRTextures = true;
#	else
static const bool PBRTextures = false;
#	endif

#	if defined(LIGHTING_ORG)
static float4 FogColor = LightingDraw.PSTechnique[0];
static float4 ColourOutputClamp = LightingDraw.PSTechnique[1];
static float4 VPOSOffset = LightingDraw.PSTechnique[2];

static float4 LODTexParams = LightingDraw.PSMaterial[0];
#		if !(defined(LANDSCAPE) && defined(TRUE_PBR))
static float4 TintColor = LightingDraw.PSMaterial[1];
static float4 EnvmapData = LightingDraw.PSMaterial[2];
static float4 ParallaxOccData = LightingDraw.PSMaterial[3];
static float4 SpecularColor = LightingDraw.PSMaterial[4];
static float4 SparkleParams = LightingDraw.PSMaterial[5];
static float4 MultiLayerParallaxData = LightingDraw.PSMaterial[6];
#		else
static float4 LandscapeTexture1GlintParameters = LightingDraw.PSMaterial[1];
static float4 LandscapeTexture2GlintParameters = LightingDraw.PSMaterial[2];
static float4 LandscapeTexture3GlintParameters = LightingDraw.PSMaterial[3];
static float4 LandscapeTexture4GlintParameters = LightingDraw.PSMaterial[4];
static float4 LandscapeTexture5GlintParameters = LightingDraw.PSMaterial[5];
static float4 LandscapeTexture6GlintParameters = LightingDraw.PSMaterial[6];
#		endif
static float4 LightingEffectParams = LightingDraw.PSMaterial[7];
static float4 IBLParams = LightingDraw.PSMaterial[8];
#		if !defined(TRUE_PBR)
static float4 LandscapeTexture1to4IsSnow = LightingDraw.PSMaterial[9];
static float4 LandscapeTexture5to6IsSnow = LightingDraw.PSMaterial[10];
static float4 LandscapeTexture1to4IsSpecPower = LightingDraw.PSMaterial[11];
static float4 LandscapeTexture5to6IsSpecPower = LightingDraw.PSMaterial[12];
static float4 SnowRimLightParameters = LightingDraw.PSMaterial[13];
#		endif
#		if defined(TRUE_PBR) && defined(LANDSCAPE)
static float3 LandscapeTexture2PBRParams = LightingDraw.PSMaterial[9].xyz;
static float3 LandscapeTexture3PBRParams = LightingDraw.PSMaterial[10].xyz;
static float3 LandscapeTexture4PBRParams = LightingDraw.PSMaterial[11].xyz;
static float3 LandscapeTexture5PBRParams = LightingDraw.PSMaterial[12].xyz;
static float3 LandscapeTexture6PBRParams = LightingDraw.PSMaterial[13].xyz;
#		endif
static float4 CharacterLightParams = LightingDraw.PSMaterial[14];
static uint PBRFlags = asuint(LightingDraw.PSMaterial[15].x);
static float3 PBRParams1 = LightingDraw.PSMaterial[15].yzw;
static float4 PBRParams2 = LightingDraw.PSMaterial[16];
static float4 MaterialObjectRGBScale = LightingDraw.PSMaterial[17];

static float3 DirLightDirection = LightingDraw.PSGeometry[0].xyz;
static float3 DirLightColor = LightingDraw.PSGeometry[1].xyz;
static float4 ShadowLightMaskSelect = LightingDraw.PSGeometry[2];
static float4 MaterialData = LightingDraw.PSGeometry[3];
static float AlphaTestRef = LightingDraw.PSGeometry[4].x;
static float3 EmitColor = LightingDraw.PSGeometry[4].yzw;
static float4 ProjectedUVParams = LightingDraw.PSGeometry[6];
static float4 SSRParams = LightingDraw.PSGeometry[7];
static float4 WorldMapOverlayParametersPS = LightingDraw.PSGeometry[8];
static float4 ProjectedUVParams2 = LightingDraw.PSGeometry[9];
static float4 ProjectedUVParams3 = LightingDraw.PSGeometry[10];
static row_major float3x4 DirectionalAmbient = float3x4(LightingDraw.PSGeometry[11], LightingDraw.PSGeometry[12], LightingDraw.PSGeometry[13]);
static float4 AmbientSpecularTintAndFresnelPower = LightingDraw.PSGeometry[14];
static float4 PointLightPosition[7] = { LightingDraw.PSGeometry[15], LightingDraw.PSGeometry[16], LightingDraw.PSGeometry[17], LightingDraw.PSGeometry[18],
	LightingDraw.PSGeometry[19], LightingDraw.PSGeometry[20], LightingDraw.PSGeometry[21] };
static float4 PointLightColor[7] = { LightingDraw.PSGeometry[22], LightingDraw.PSGeometry[23], LightingDraw.PSGeometry[24], LightingDraw.PSGeometry[25],
	LightingDraw.PSGeometry[26], LightingDraw.PSGeometry[27], LightingDraw.PSGeometry[28] };
static float2 NumLightNumShadowLight = LightingDraw.PSGeometry[29].xy;
#		if defined(PBR_MATO) && defined(LIGHTING_ORG_FEATURES)
static float3 ProjectedColorScale = LightingDraw.MaterialObject[0].xyz;
static float ProjectedRoughness = LightingDraw.MaterialObject[0].w;
static float ProjectedSpecularLevel = LightingDraw.MaterialObject[1].x;
static uint ProjectedGlintEnabled = asuint(LightingDraw.MaterialObject[1].y);
static float4 ProjectedGlintParameters = LightingDraw.MaterialObject[2];
#		endif
#	endif  // LIGHTING_ORG
#endif      // PSHADER

#if defined(PSHADER)
// The menu build reads its draw's latch instead (LightingOrgBindings.hlsli).
#	if !defined(LIGHTING_ORG)
#		define LIGHTING_SRV(T, N, R) T N : register(t##R);
#		define LIGHTING_SAMPLER(T, N, R) T N : register(s##R);
#	endif
// These stay in this file, one to a line: Drawcall Limit Fix rewrites them for its pulled builds (PulledSource.cpp).
LIGHTING_SAMPLER(SamplerState, SampTerrainParallaxSampler, 1)
#	if defined(DCLF_BINDLESS)
LIGHTING_SAMPLER(SamplerState, SampTerrainVTSampler, 7)  // EvaluateTechnique's kTerrainVTSamplerSlot
#	endif

#	if defined(LANDSCAPE)

LIGHTING_SAMPLER(SamplerState, SampColorSampler, 0)

#		define SampLandColor2Sampler SampColorSampler
#		define SampLandColor3Sampler SampColorSampler
#		define SampLandColor4Sampler SampColorSampler
#		define SampLandColor5Sampler SampColorSampler
#		define SampLandColor6Sampler SampColorSampler
#		define SampNormalSampler SampColorSampler
#		define SampLandNormal2Sampler SampColorSampler
#		define SampLandNormal3Sampler SampColorSampler
#		define SampLandNormal4Sampler SampColorSampler
#		define SampLandNormal5Sampler SampColorSampler
#		define SampLandNormal6Sampler SampColorSampler
#		define SampRMAOSSampler SampColorSampler
#		define SampLandRMAOS2Sampler SampColorSampler
#		define SampLandRMAOS3Sampler SampColorSampler
#		define SampLandRMAOS4Sampler SampColorSampler
#		define SampLandRMAOS5Sampler SampColorSampler
#		define SampLandRMAOS6Sampler SampColorSampler

#	else

LIGHTING_SAMPLER(SamplerState, SampColorSampler, 0)

#		define SampNormalSampler SampColorSampler

#		if defined(MODELSPACENORMALS) && !defined(LODLANDNOISE)
LIGHTING_SAMPLER(SamplerState, SampSpecularSampler, 2)
#		endif
#		if defined(FACEGEN)
LIGHTING_SAMPLER(SamplerState, SampTintSampler, 3)
LIGHTING_SAMPLER(SamplerState, SampDetailSampler, 4)
#		elif defined(PARALLAX)
LIGHTING_SAMPLER(SamplerState, SampParallaxSampler, 3)
#		elif defined(PROJECTED_UV) && !defined(SPARKLE)
LIGHTING_SAMPLER(SamplerState, SampProjDiffuseSampler, 3)
#		endif

#		if (defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(SNOW_FLAG) || defined(EYE)) && !defined(FACEGEN)
LIGHTING_SAMPLER(SamplerState, SampEnvSampler, 4)
LIGHTING_SAMPLER(SamplerState, SampEnvMaskSampler, 5)
#		endif

#		if defined(TRUE_PBR) && !defined(FACEGEN)
LIGHTING_SAMPLER(SamplerState, SampParallaxSampler, 4)
#		endif
#		if defined(TRUE_PBR)
LIGHTING_SAMPLER(SamplerState, SampRMAOSSampler, 5)
#		endif

LIGHTING_SAMPLER(SamplerState, SampGlowSampler, 6)

#		if defined(PROJECTED_MLP)
// The inner layer shares the diffuse texture's material clamp and filtering.
#			define SampLayerSampler SampColorSampler
LIGHTING_SAMPLER(SamplerState, SampProjNormalSampler, 8)
#		elif defined(MULTI_LAYER_PARALLAX)
LIGHTING_SAMPLER(SamplerState, SampLayerSampler, 8)
#		elif defined(PROJECTED_UV) && !defined(SPARKLE)
LIGHTING_SAMPLER(SamplerState, SampProjNormalSampler, 8)
#		endif

LIGHTING_SAMPLER(SamplerState, SampBackLightSampler, 9)

#		if defined(PROJECTED_UV)
LIGHTING_SAMPLER(SamplerState, SampProjDetailSampler, 10)
#		endif

LIGHTING_SAMPLER(SamplerState, SampCharacterLightProjNoiseSampler, 11)
LIGHTING_SAMPLER(SamplerState, SampRimSoftLightWorldMapOverlaySampler, 12)

#		if defined(WORLD_MAP) && (defined(LODLANDSCAPE) || defined(LODLANDNOISE))
LIGHTING_SAMPLER(SamplerState, SampWorldMapOverlaySnowSampler, 13)
#		endif

#	endif

#	if defined(LOD_LAND_BLEND)
LIGHTING_SAMPLER(SamplerState, SampLandLodBlend1Sampler, 13)
LIGHTING_SAMPLER(SamplerState, SampLandLodBlend2Sampler, 15)
#	elif defined(LODLANDNOISE)
LIGHTING_SAMPLER(SamplerState, SampLandLodNoiseSampler, 15)
#	endif

LIGHTING_SAMPLER(SamplerState, SampShadowMaskSampler, 14)

#	if defined(LANDSCAPE)

LIGHTING_SRV(Texture2D<float4>, TexColorSampler, 0)
LIGHTING_SRV(Texture2D<float4>, TexLandColor2Sampler, 1)
LIGHTING_SRV(Texture2D<float4>, TexLandColor3Sampler, 2)
LIGHTING_SRV(Texture2D<float4>, TexLandColor4Sampler, 3)
LIGHTING_SRV(Texture2D<float4>, TexLandColor5Sampler, 4)
LIGHTING_SRV(Texture2D<float4>, TexLandColor6Sampler, 5)
LIGHTING_SRV(Texture2D<float4>, TexNormalSampler, 7)
LIGHTING_SRV(Texture2D<float4>, TexLandNormal2Sampler, 8)
LIGHTING_SRV(Texture2D<float4>, TexLandNormal3Sampler, 9)
LIGHTING_SRV(Texture2D<float4>, TexLandNormal4Sampler, 10)
LIGHTING_SRV(Texture2D<float4>, TexLandNormal5Sampler, 11)
LIGHTING_SRV(Texture2D<float4>, TexLandNormal6Sampler, 12)

LIGHTING_SRV(Texture2D<float4>, TexLandTHDisp0Sampler, 92)
LIGHTING_SRV(Texture2D<float4>, TexLandTHDisp1Sampler, 93)
LIGHTING_SRV(Texture2D<float4>, TexLandTHDisp2Sampler, 94)
LIGHTING_SRV(Texture2D<float4>, TexLandTHDisp3Sampler, 95)
LIGHTING_SRV(Texture2D<float4>, TexLandTHDisp4Sampler, 96)
LIGHTING_SRV(Texture2D<float4>, TexLandTHDisp5Sampler, 97)

#		if defined(TRUE_PBR)

LIGHTING_SRV(Texture2D<float4>, TexLandDisplacement0Sampler, 80)
LIGHTING_SRV(Texture2D<float4>, TexLandDisplacement1Sampler, 81)
LIGHTING_SRV(Texture2D<float4>, TexLandDisplacement2Sampler, 82)
LIGHTING_SRV(Texture2D<float4>, TexLandDisplacement3Sampler, 83)
LIGHTING_SRV(Texture2D<float4>, TexLandDisplacement4Sampler, 84)
LIGHTING_SRV(Texture2D<float4>, TexLandDisplacement5Sampler, 85)

LIGHTING_SRV(Texture2D<float4>, TexRMAOSSampler, 86)
LIGHTING_SRV(Texture2D<float4>, TexLandRMAOS2Sampler, 87)
LIGHTING_SRV(Texture2D<float4>, TexLandRMAOS3Sampler, 88)
LIGHTING_SRV(Texture2D<float4>, TexLandRMAOS4Sampler, 89)
LIGHTING_SRV(Texture2D<float4>, TexLandRMAOS5Sampler, 90)
LIGHTING_SRV(Texture2D<float4>, TexLandRMAOS6Sampler, 91)

#		endif

#	else

LIGHTING_SRV(Texture2D<float4>, TexColorSampler, 0)
LIGHTING_SRV(Texture2D<float4>, TexNormalSampler, 1)  // normal in xyz, glossiness in w if not modelspacenormal

#		if defined(MODELSPACENORMALS) && !defined(LODLANDNOISE)
LIGHTING_SRV(Texture2D<float4>, TexSpecularSampler, 2)
#		endif
#		if defined(FACEGEN)
LIGHTING_SRV(Texture2D<float4>, TexTintSampler, 3)
LIGHTING_SRV(Texture2D<float4>, TexDetailSampler, 4)
#		elif defined(PARALLAX)
LIGHTING_SRV(Texture2D<float4>, TexParallaxSampler, 3)
#		elif defined(PROJECTED_UV) && !defined(SPARKLE)
LIGHTING_SRV(Texture2D<float4>, TexProjDiffuseSampler, 3)
#		endif

#		if (defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(SNOW_FLAG) || defined(EYE)) && !defined(FACEGEN)
LIGHTING_SRV(TextureCube<float4>, TexEnvSampler, 4)
LIGHTING_SRV(Texture2D<float4>, TexEnvMaskSampler, 5)
#		endif

#		if defined(TRUE_PBR) && !defined(FACEGEN)
LIGHTING_SRV(Texture2D<float4>, TexParallaxSampler, 4)
#		endif
#		if defined(TRUE_PBR)
LIGHTING_SRV(Texture2D<float4>, TexRMAOSSampler, 5)
#		endif

LIGHTING_SRV(Texture2D<float4>, TexGlowSampler, 6)

#		if defined(PROJECTED_MLP)
LIGHTING_SRV(Texture2D<float4>, TexLayerSampler, 7)  // ExtendedMaterials::SetupMaterial, Integrations/ExtendedMaterials/ProjectedMultilayer.cpp
LIGHTING_SRV(Texture2D<float4>, TexProjNormalSampler, 8)
#		elif defined(MULTI_LAYER_PARALLAX)
LIGHTING_SRV(Texture2D<float4>, TexLayerSampler, 8)
#		elif defined(PROJECTED_UV) && !defined(SPARKLE)
LIGHTING_SRV(Texture2D<float4>, TexProjNormalSampler, 8)
#		endif

LIGHTING_SRV(Texture2D<float4>, TexBackLightSampler, 9)

#		if defined(PROJECTED_UV)
LIGHTING_SRV(Texture2D<float4>, TexProjDetail, 10)
#		endif

LIGHTING_SRV(Texture2D<float4>, TexCharacterLightProjNoiseSampler, 11)
#		if defined(DCLF_BINDLESS)
// The character light's noise under DCLF. The engine binds it at t11, but it is a render target that alternates every frame: the frame record
// gives it, not the material row.
LIGHTING_SRV(Texture2D<float4>, DCLFCharacterLightNoise, 125)
#		endif
LIGHTING_SRV(Texture2D<float4>, TexRimSoftLightWorldMapOverlaySampler, 12)

#		if defined(WORLD_MAP) && (defined(LODLANDSCAPE) || defined(LODLANDNOISE))
LIGHTING_SRV(Texture2D<float4>, TexWorldMapOverlaySnowSampler, 13)
#		endif

#	endif

#	if defined(LOD_LAND_BLEND)
LIGHTING_SRV(Texture2D<float4>, TexLandLodBlend1Sampler, 13)
LIGHTING_SRV(Texture2D<float4>, TexLandLodBlend2Sampler, 15)
#	elif defined(LODLANDNOISE)
LIGHTING_SRV(Texture2D<float4>, TexLandLodNoiseSampler, 15)
#	endif

LIGHTING_SRV(Texture2D<float4>, TexShadowMaskSampler, 14)

#	if defined(SKIN) && defined(CS_SKIN)
LIGHTING_SRV(Texture2D<float4>, TexSkinExtraSampler, 71)
LIGHTING_SRV(Texture2D<float4>, TexSkinWetnessSampler, 74)
#	endif
#endif

#if defined(PSHADER) && !defined(LIGHTING_ORG)
cbuffer PerMaterial : register(b1)
{
	float4 LODTexParams : packoffset(c0);  // TerrainTexOffset in xy, LodBlendingEnabled in z
#	if !(defined(LANDSCAPE) && defined(TRUE_PBR))
	float4 TintColor : packoffset(c1);
	float4 EnvmapData : packoffset(c2);  // fEnvmapScale in x, 1 or 0 in y depending of if has envmask
	float4 ParallaxOccData : packoffset(c3);
	float4 SpecularColor : packoffset(c4);  // Shininess in w, color in xyz
	float4 SparkleParams : packoffset(c5);
	float4 MultiLayerParallaxData : packoffset(c6);  // Layer thickness in x, refraction scale in y, uv scale in zw
#	else
	float4 LandscapeTexture1GlintParameters : packoffset(c1);
	float4 LandscapeTexture2GlintParameters : packoffset(c2);
	float4 LandscapeTexture3GlintParameters : packoffset(c3);
	float4 LandscapeTexture4GlintParameters : packoffset(c4);
	float4 LandscapeTexture5GlintParameters : packoffset(c5);
	float4 LandscapeTexture6GlintParameters : packoffset(c6);
#	endif
	float4 LightingEffectParams : packoffset(c7);  // PBR balance, front/back specular weights, back roughness scale. Otherwise rolloff in x, rim power in y.
	float4 IBLParams : packoffset(c8);

#	if !defined(TRUE_PBR)
	float4 LandscapeTexture1to4IsSnow : packoffset(c9);
	float4 LandscapeTexture5to6IsSnow : packoffset(c10);  // bEnableSnowMask in z, inverse iLandscapeMultiNormalTilingFactor in w
	float4 LandscapeTexture1to4IsSpecPower : packoffset(c11);
	float4 LandscapeTexture5to6IsSpecPower : packoffset(c12);
	float4 SnowRimLightParameters : packoffset(c13);  // fSnowRimLightIntensity in x, fSnowGeometrySpecPower in y, fSnowNormalSpecPower in z, bEnableSnowRimLighting in w
#	endif

#	if defined(TRUE_PBR) && defined(LANDSCAPE)
	float3 LandscapeTexture2PBRParams : packoffset(c9);
	float3 LandscapeTexture3PBRParams : packoffset(c10);
	float3 LandscapeTexture4PBRParams : packoffset(c11);
	float3 LandscapeTexture5PBRParams : packoffset(c12);
	float3 LandscapeTexture6PBRParams : packoffset(c13);
#	endif

	float4 CharacterLightParams : packoffset(c14);

	uint PBRFlags : packoffset(c15.x);
	float3 PBRParams1 : packoffset(c15.y);  // roughness scale, displacement scale, specular level
	float4 PBRParams2 : packoffset(c16);    // subsurface color, subsurface opacity

	float4 MaterialObjectRGBScale : packoffset(c17);  // projected material RGB scale, fuzz roughness (negative uses base roughness)
};

#	if defined(PBR_MATO)
// A row of DCLF's table (Integrations/TruePBR/MaterialObjects.cpp), named by the projected colour row's w.
struct DCLFMaterialObject
{
	float3 ColorScale;
	float Roughness;
	float SpecularLevel;
	uint GlintEnabled;
	uint2 Padding;
	float4 GlintParameters;
};
StructuredBuffer<DCLFMaterialObject> DCLFMaterialObjects : register(t28);
#		define DCLF_MATERIAL_OBJECT DCLFMaterialObjects[uint(ProjectedUVParams2.w)]
#		define ProjectedColorScale DCLF_MATERIAL_OBJECT.ColorScale
#		define ProjectedRoughness DCLF_MATERIAL_OBJECT.Roughness
#		define ProjectedSpecularLevel DCLF_MATERIAL_OBJECT.SpecularLevel
#		define ProjectedGlintEnabled DCLF_MATERIAL_OBJECT.GlintEnabled
#		define ProjectedGlintParameters DCLF_MATERIAL_OBJECT.GlintParameters
#	endif

#endif  // !LIGHTING_ORG

#ifdef PSHADER

#	if defined(DCLF_BINDLESS)
// The frame's lighting, in a block of its own so that no pipeline's block changes with the sun.
cbuffer DCLFFrameLighting : register(b13)
{
	float3 DirLightDirection : packoffset(c0);
	float3 DirLightColor : packoffset(c1);
	row_major float3x4 DirectionalAmbient : packoffset(c2);
	float4 AmbientSpecularTintAndFresnelPower : packoffset(c5);  // Fresnel power in z, color in xyz
	// c6 to c13 are PixelRowsCS's (DCLFLodFadeFrameData).
	uint4 DCLFViewBits : packoffset(c14);  // x: the view's bits (FrameSlots.h, kViewBitsPixelFrameOffset); 0 for the main view
	// ProjectedUVParams3 (LightingConstants.h, ExtrasFrame): the two tilings, 0, the projected-normals switch.
	float4 DCLFExtrasProjectedGlobals : packoffset(c16);
	// LightingFramePixel (LightingConstants.h).
	float4 SSRParams : packoffset(c22);   // the smoothstep's edges in xy
	float4 VPOSOffset : packoffset(c23);  // the shadow mask's inverse size in xy
	float4 WorldMapOverlayParametersPS : packoffset(c24);
	float4 FogColor : packoffset(c25);  // color in xyz, invFrameBufferRange in w
};

// The object's row, written once a frame (Features/Fades' PixelRowsCS). A LOD cross-fade's copy (bit 30) takes the row's copy alpha.
#		define DCLF_PS_CROSSFADE_COPY ((DCLFObjectWord & 0x40000000u) != 0)
#		define DCLF_PIXEL_ROW DCLFPixelObjects[DCLFObjectIndex]
float4 DCLFPixelMaterialData(DCLFPixelObjectRow a_row)
{
	return float4(a_row.MaterialData.xy, DCLF_PS_CROSSFADE_COPY ? a_row.CopyAlpha : a_row.MaterialData.z, a_row.MaterialData.w);
}
// DCLFPixelObjectStatics.
static float4 MaterialData;
static float3 EmitColor;
static float DCLFSSRSpecular;
static float4 ProjectedUVParams;
static float4 ProjectedUVParams2;
static float4 ProjectedUVParams3;
static float AlphaTestRefRS;
#		define DCLF_SSR_SPECULAR DCLFSSRSpecular
#	else
#		define DCLF_SSR_SPECULAR SSRParams.w
static float AlphaTestRefRS = LightingDraw.AlphaTestRefRS;
#	endif  // DCLF_BINDLESS

float GetSoftLightMultiplier(float angle)
{
	float softLightParam = saturate((LightingEffectParams.x + angle) / (1 + LightingEffectParams.x));
	float arg1 = (softLightParam * softLightParam) * (3 - 2 * softLightParam);
	float clampedAngle = saturate(angle);
	float arg2 = (clampedAngle * clampedAngle) * (3 - 2 * clampedAngle);
	float softLigtMul = saturate(arg1 - arg2);
	return softLigtMul;
}

float GetRimLightMultiplier(float3 V, float3 N, float backlight)
{
	float NdotV = saturate(dot(N, V));
	return exp2(LightingEffectParams.y * log2(1 - NdotV)) * backlight;
}

#	if !defined(TRUE_PBR)
float ProcessSparkleColor(float color)
{
	return SparkleParams.y > 0 ? exp2(SparkleParams.y * log2(min(1, abs(color)))) : 1.0;
}
#	endif

float3 TransformNormal(float3 normal)
{
	return normal * 2 + -1.0.xxx;
}

float GetLodLandBlendParameter(float3 color)
{
	float result = saturate(1.6666666 * (dot(color, 0.55.xxx) - 0.4));
	result = ((result * result) * (3 - result * 2));
#	if !defined(WORLD_MAP)
	result *= 0.8;
#	endif
	return result;
}

// Mean of the LOD land noise texture, which bright land fades toward.
#	define LOD_LAND_NOISE_MEAN 0.37

float GetLodLandBlendMultiplier(float parameter, float mask)
{
	return 0.8333333 * (parameter * (LOD_LAND_NOISE_MEAN - mask) + mask) + 0.37;
}

#	if defined(LODLANDNOISE)
/// Noise multiplier of LOD land, calibrated for the gamma-encoded LOD diffuse.
float GetLodLandNoiseMultiplier(float3 encodedColor, float2 uv)
{
	const float noise = TexLandLodNoiseSampler.Sample(SampLandLodNoiseSampler, uv * 3.0.xx).x;
	return GetLodLandBlendMultiplier(GetLodLandBlendParameter(encodedColor), noise);
}

// Distances from the camera, along the farther world axis, over which the noise fades in on terrain virtual texture
// pages. Loaded land has no noise and is square, reaching up to 3 cells along an axis at the default uGridsToLoad.
#		define LOD_LAND_PAGE_NOISE_START 12288.0
#		define LOD_LAND_PAGE_NOISE_END 20480.0

/// Noise multiplier of a terrain virtual texture page, for its display-encoded albedo: averages 1, so distant land
/// keeps the brightness of loaded land. `encodedColor`: the LOD diffuse, which sets the strength.
float GetLodLandPageNoiseMultiplier(float3 encodedColor, float2 uv, float2 cameraOffset)
{
	const float cameraDistance = max(abs(cameraOffset.x), abs(cameraOffset.y));
	const float noise = GetLodLandNoiseMultiplier(encodedColor, uv) / GetLodLandBlendMultiplier(0.0, LOD_LAND_NOISE_MEAN);
	return lerp(1.0, noise, smoothstep(LOD_LAND_PAGE_NOISE_START, LOD_LAND_PAGE_NOISE_END, cameraDistance));
}
#	endif

#	if defined(FACEGEN)
float3 GetFacegenBaseColor(float3 rawBaseColor, float2 uv)
{
	float3 detailColor = TexDetailSampler.Sample(SampDetailSampler, uv).xyz;
	detailColor = float3(3.984375, 3.984375, 3.984375) * (float3(0.00392156886, 0, 0.00392156886) + detailColor);
	float3 tintColor = TexTintSampler.Sample(SampTintSampler, uv).xyz;
	tintColor = tintColor * rawBaseColor * 2.0.xxx;
	tintColor = tintColor - tintColor * rawBaseColor;
	return (rawBaseColor * rawBaseColor + tintColor) * detailColor;
}
#	endif

#	if defined(FACEGEN_RGB_TINT)
float3 GetFacegenRGBTintBaseColor(float3 rawBaseColor, float2 uv)
{
	float3 tintColor = TintColor.xyz * rawBaseColor * 2.0.xxx;
	tintColor = tintColor - tintColor * rawBaseColor;
	return float3(1.01171875, 0.99609375, 1.01171875) * (rawBaseColor * rawBaseColor + tintColor);
}
#	endif

#	if defined(WORLD_MAP)
float3 GetWorldMapNormal(PS_INPUT input, float3 rawNormal, float3 baseColor)
{
	float3 normal = normalize(rawNormal);
#		if defined(MODELSPACENORMALS)
	float3 worldMapNormalSrc = normal.xyz;
#		else
	float3 worldMapNormalSrc = float3(input.TBN0.z, input.TBN1.z, input.TBN2.z);
#		endif
	float3 worldMapNormal = 7.0.xxx * (-0.2.xxx + abs(normalize(worldMapNormalSrc)));
	worldMapNormal = max(0.01.xxx, worldMapNormal * worldMapNormal * worldMapNormal);
	worldMapNormal /= dot(worldMapNormal, 1.0.xxx);
	float3 worldMapColor1 = TexRimSoftLightWorldMapOverlaySampler.Sample(SampRimSoftLightWorldMapOverlaySampler, WorldMapOverlayParametersPS.xx * input.InputPosition.yz).xyz;
	float3 worldMapColor2 = TexRimSoftLightWorldMapOverlaySampler.Sample(SampRimSoftLightWorldMapOverlaySampler, WorldMapOverlayParametersPS.xx * input.InputPosition.xz).xyz;
	float3 worldMapColor3 = TexRimSoftLightWorldMapOverlaySampler.Sample(SampRimSoftLightWorldMapOverlaySampler, WorldMapOverlayParametersPS.xx * input.InputPosition.xy).xyz;
#		if defined(LODLANDNOISE) || defined(LODLANDSCAPE)
	float3 worldMapSnowColor1 = TexWorldMapOverlaySnowSampler.Sample(SampWorldMapOverlaySnowSampler, WorldMapOverlayParametersPS.ww * input.InputPosition.yz).xyz;
	float3 worldMapSnowColor2 = TexWorldMapOverlaySnowSampler.Sample(SampWorldMapOverlaySnowSampler, WorldMapOverlayParametersPS.ww * input.InputPosition.xz).xyz;
	float3 worldMapSnowColor3 = TexWorldMapOverlaySnowSampler.Sample(SampWorldMapOverlaySnowSampler, WorldMapOverlayParametersPS.ww * input.InputPosition.xy).xyz;
#		endif
	float3 worldMapColor = worldMapNormal.xxx * worldMapColor1 + worldMapNormal.yyy * worldMapColor2 + worldMapNormal.zzz * worldMapColor3;
#		if defined(LODLANDNOISE) || defined(LODLANDSCAPE)
	float3 worldMapSnowColor = worldMapSnowColor1 * worldMapNormal.xxx + worldMapSnowColor2 * worldMapNormal.yyy + worldMapSnowColor3 * worldMapNormal.zzz;
	float snowMultiplier = GetLodLandBlendParameter(baseColor);
	worldMapColor = snowMultiplier * (worldMapSnowColor - worldMapColor) + worldMapColor;
#		endif
	worldMapColor = normalize(2.0.xxx * (-0.5.xxx + (worldMapColor)));
#		if defined(LODLANDNOISE) || defined(LODLANDSCAPE)
	float worldMapLandTmp = saturate(19.9999962 * (rawNormal.z - 0.95));
	worldMapLandTmp = saturate(-(worldMapLandTmp * worldMapLandTmp) * (worldMapLandTmp * -2 + 3) + 1.5);
	float3 worldMapLandTmp1 = normalize(normal.zxy * float3(1, 0, 0) - normal.yzx * float3(0, 0, 1));
	float3 worldMapLandTmp2 = normalize(worldMapLandTmp1.yzx * normal.zxy - worldMapLandTmp1.zxy * normal.yzx);
	float3 worldMapLandTmp3 = normalize(worldMapColor.xxx * worldMapLandTmp1 + worldMapColor.yyy * worldMapLandTmp2 + worldMapColor.zzz * normal.xyz);
	float worldMapLandTmp4 = dot(worldMapLandTmp3, worldMapLandTmp3);
	if (worldMapLandTmp4 > 0.999 && worldMapLandTmp4 < 1.001) {
		normal.xyz = worldMapLandTmp * (worldMapLandTmp3 - normal.xyz) + normal.xyz;
	}
#		else
	normal.xyz = normalize(
		WorldMapOverlayParametersPS.zzz * (rawNormal.xyz - worldMapColor.xyz) + worldMapColor.xyz);
#		endif
	return normal;
}

float3 GetWorldMapBaseColor(float3 sampledBaseColor, float3 workingBaseColor, float texProjTmp)
{
#		if defined(LODOBJECTS) && !defined(PROJECTED_UV)
	return workingBaseColor;
#		endif
#		if defined(LODLANDSCAPE) || defined(LODOBJECTSHD) || defined(LODLANDNOISE)
	float lodMultiplier = GetLodLandBlendParameter(sampledBaseColor.xyz);
#		elif defined(LODOBJECTS) && defined(PROJECTED_UV)
	float lodMultiplier = saturate(10 * texProjTmp);
#		else
	float lodMultiplier = 1;
#		endif
#		if defined(LODOBJECTS)
	float4 lodColorMul = lodMultiplier.xxxx * float4(0.269999981, 0.281000018, 0.441000015, 0.441000015) + float4(0.0780000091, 0.09799999, -0.0349999964, 0.465000004);
	float4 lodColor = lodColorMul.xyzw * 2.0.xxxx;
#			if defined(TRUE_PBR)
	lodColor.xyz = Color::Albedo(Color::LinearSRGBToWorking(lodColor.xyz));
#			else
	lodColor.xyz = Color::Albedo(ColorManagement::SRGBToWorking(lodColor.xyz));
#			endif
	bool useLodColorZ = lodColorMul.w > 0.5;
	lodColor.xyz = max(lodColor.xyz, workingBaseColor.xyz);
	lodColor.w = useLodColorZ ? lodColor.z : min(lodColor.w, workingBaseColor.z);
	return (0.5 * lodMultiplier).xxx * (lodColor.xyw - workingBaseColor.xyz) + workingBaseColor;
#		else
	float4 lodColorMul = lodMultiplier.xxxx * float4(0.199999988, 0.441000015, 0.269999981, 0.281000018) + float4(0.300000012, 0.465000004, 0.0780000091, 0.09799999);
	float3 lodColor = lodColorMul.zwy * 2.0.xxx;
#			if defined(TRUE_PBR)
	lodColor.xyz = Color::Albedo(Color::LinearSRGBToWorking(lodColor.xyz));
#			else
	lodColor.xyz = Color::Albedo(ColorManagement::SRGBToWorking(lodColor.xyz));
#			endif
	lodColor.xy = max(lodColor.xy, workingBaseColor.xy);
	lodColor.z = lodColorMul.y > 0.5 ? max((lodMultiplier * 0.441 + -0.0349999964) * 2, workingBaseColor.z) : min(lodColor.z, workingBaseColor.z);
	return lodColorMul.xxx * (lodColor - workingBaseColor.xyz) + workingBaseColor;
#		endif
}
#	endif

// Decided before LOD drops EXTENDED_MATERIALS: LOD land keeps the Extended Materials terrain virtual texture.
#	if defined(EXTENDED_MATERIALS) && defined(EM_TERRAIN_VT) && (defined(LODLANDSCAPE) || defined(LODLANDNOISE)) && !defined(WORLD_MAP)
#		define EM_LOD_TERRAIN
#	endif

#	if defined(LOD)
#		undef EXTENDED_MATERIALS
#		undef WATER_BLENDING
#		undef LIGHT_LIMIT_FIX
#		undef WETNESS_EFFECTS
#		undef DYNAMIC_CUBEMAPS
#		undef WATER_EFFECTS
#	endif

#	if defined(WORLD_MAP)
#		undef CLOUD_SHADOWS
#		undef SKYLIGHTING
#	endif

#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_SHADOW_VIS
#	endif

#	include "Common/LightingCommon.hlsli"

#	if defined(WATER_EFFECTS)
#		include "WaterEffects/WaterCaustics.hlsli"
#	endif

#	if defined(EYE)
#		undef WETNESS_EFFECTS
#	endif

#	if defined(EXTENDED_MATERIALS) && !defined(LOD) && (defined(PARALLAX) || defined(LANDSCAPE) || defined(ENVMAP) || defined(TRUE_PBR))
#		define EMAT
#	endif

// Loaded terrain reads its colour, normal and material from the terrain virtual texture.
#	if defined(EMAT) && defined(LANDSCAPE) && defined(EM_TERRAIN_VT)
#		define EM_TERRAIN_VT_LAND
// Where no page is resident yet the pixel blends the layers itself. Only bindless builds take gradients inside a branch.
#		if defined(DCLF_BINDLESS)
#			define EM_TERRAIN_VT_DIRECT
#		endif
#	endif

// Terrain Blending through the terrain virtual texture: static objects fade into the ground material they stand on.
// Actors walk over the ground, so skinned meshes keep their own. Skinned tangent-space meshes reach the pixel shader
// without SKINNED; Drawcall Limit Fix flags those, decals and objects resting on the ground in their object records.
#	if defined(TERRAIN_BLENDING_OBJECTS) && defined(EM_TERRAIN_VT) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE) && !defined(LOD) && !defined(SKINNED)
#		define EM_TERRAIN_VT_OBJECTS
// World units above the ground over which an object fades into it.
#		define EM_TERRAIN_OBJECT_BLEND 12.0
#	endif

// Legacy shaders taking terrain pages match TruePBR land's lighting where the page was baked from it.
#	if (defined(EM_LOD_TERRAIN) || defined(EM_TERRAIN_VT_OBJECTS)) && !defined(TRUE_PBR)
#		define EM_PAGE_PBR
#	endif

#	if defined(EMAT) && (defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE))
#		define EMAT_ENVMAP
#	endif

#	if defined(DYNAMIC_CUBEMAPS)
#		include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	endif

#	if defined(TRUE_PBR) || defined(PBR_MATO)
#		include "Common/PBR.hlsli"
#	endif

#	if defined(LANDSCAPE)
#		include "Common/LandscapeSeams.hlsli"
#	endif

#	if defined(EMAT)
#		if defined(LANDSCAPE) && defined(DCLF_BINDLESS)
// Terrain Helper's height map flags, per material (DCLFPixelObjectStatics).
static uint DCLFTerrainHelperFlags;
static const uint kDCLFMaterialFeatureFlags = 984;  // Mirrors kMaterialRowHeader + offsetof(MaterialRowHeader, featureFlags)
#			define TERRAIN_HELPER_FLAGS DCLFTerrainHelperFlags
#		else
#			define TERRAIN_HELPER_FLAGS Permutation::ExtraFeatureDescriptor
#		endif
#		if !defined(LANDSCAPE) && defined(DCLF_BINDLESS)
// The pyramid of the material's one height texture, or null (ExtendedMaterialsHeightPyramid.hlsli): the parallax or True PBR displacement
// texture's red, or the environment mask's alpha.
static const uint kDCLFMaterialHeightBounds = 992;  // Mirrors kMaterialRowHeader + offsetof(MaterialRowHeader, heightBounds)
uint2 DCLFMeshHeightBounds()
{
#			if defined(DCLF_PULLED)
	return uint2(DCLFRowUint(DCLFMaterialRowAddress, kDCLFMaterialHeightBounds), DCLFRowUint(DCLFMaterialRowAddress, kDCLFMaterialHeightBounds + 4));
#			else
	return DeviceLoad(uint2, DeviceRefAdd(DCLFRefFromBacking(kDCLFBackingMaterialRows, DCLFMaterialRowAddress), kDCLFMaterialHeightBounds), 4);
#			endif
}
#			define EM_MESH_HEIGHT_BOUNDS DCLFMeshHeightBounds()
#		endif
#		include "ExtendedMaterials/ExtendedMaterials.hlsli"
// A True PBR material's bounds are its displacement texture's, so its environment mask has none.
#		if defined(TRUE_PBR)
#			define EM_MASK_HEIGHT_BOUNDS uint2(0, 0)
#		else
#			define EM_MASK_HEIGHT_BOUNDS EM_MESH_HEIGHT_BOUNDS
#		endif
#	endif

#	if defined(SCREEN_SPACE_SHADOWS)
#		include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"
#	endif

#	if defined(LIGHT_LIMIT_FIX)
#		include "LightLimitFix/LightLimitFix.hlsli"
#	endif

#	if defined(DCLF_BINDLESS) && !defined(LIGHT_LIMIT_FIX) && !defined(LOD) && !defined(DCLF_DEPTH_ONLY)
// The point lights come from the frame's table, not the pipeline's PerGeometry.
#		define DCLF_POINT_LIGHTS
#		include "Common/DCLFPointLights.hlsli"
#	endif

#	if defined(TREE_ANIM)
#		undef WETNESS_EFFECTS
#	endif

#	if defined(WETNESS_EFFECTS)
#		include "WetnessEffects/WetnessEffects.hlsli"
#	endif

#	if defined(TERRAIN_BLENDING)
#		include "TerrainBlending/TerrainBlending.hlsli"
#	endif

#	if defined(LODOBJECTS) || defined(LODOBJECTSHD) || defined(LODLANDSCAPE)
static const uint RuntimeLightingFlags = 0;
#	elif defined(LANDSCAPE)
static const uint RuntimeLightingFlags = Permutation::LightingFlags::Specular;
#	else
static const uint RuntimeLightingFlags = Permutation::LightingFlags::Specular | Permutation::LightingFlags::SoftLighting | Permutation::LightingFlags::RimLighting | Permutation::LightingFlags::BackLighting;
#	endif

bool HasLightingFlag(uint flag)
{
	uint flags = Permutation::PixelShaderDescriptor & RuntimeLightingFlags;
#	if defined(SPECULAR)
	flags |= Permutation::LightingFlags::Specular;
#	endif
#	if defined(SOFT_LIGHTING)
	flags |= Permutation::LightingFlags::SoftLighting;
#	endif
#	if defined(RIM_LIGHTING)
	flags |= Permutation::LightingFlags::RimLighting;
#	endif
#	if defined(BACK_LIGHTING)
	flags |= Permutation::LightingFlags::BackLighting;
#	endif
	return flags & flag;
}

bool HasSpecular()
{
#	if defined(EM_LOD_TERRAIN)
	// Terrain pages carry the land's gloss and specular power; elsewhere LOD land's glossiness is 0.
	return true;
#	endif
	return HasLightingFlag(Permutation::LightingFlags::Specular);
}

bool HasSoftLighting()
{
#	if defined(EYE) || (defined(SSS) && defined(SKIN) && defined(DEFERRED))
	return false;
#	else
	return HasLightingFlag(Permutation::LightingFlags::SoftLighting);
#	endif
}

bool HasRimLighting()
{
#	if defined(EYE)
	return false;
#	else
	return HasLightingFlag(Permutation::LightingFlags::RimLighting);
#	endif
}

#	if defined(WETNESS_EFFECTS)
// A program without parallax evaluates the wall rain first in main, because nothing else is held in registers then.
#		if !defined(MODELSPACENORMALS) && !(defined(EMAT) && (defined(PARALLAX) || defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE) || defined(TRUE_PBR) || defined(LANDSCAPE)))
#			define WALL_RAIN_FIRST
#		endif
#	endif

bool HasBackLighting()
{
#	if defined(EYE)
	return false;
#	else
	return HasLightingFlag(Permutation::LightingFlags::BackLighting);
#	endif
}

bool UseSkylightingShadowVisibility()
{
#	if defined(SKYLIGHTING_SHADOW_VIS)
#		if defined(TRUE_PBR)
	if (PBR::IsFoliageMaterial(PBRFlags) && (PBRFlags & PBR::Flags::Subsurface) != 0)
		return true;
#		endif
	return HasLightingFlag(Permutation::LightingFlags::SoftLighting | Permutation::LightingFlags::RimLighting | Permutation::LightingFlags::BackLighting);
#	else
	return false;
#	endif
}

#	if defined(SKYLIGHTING)
#		include "Common/Skylighting.hlsli"
#	endif

#	if defined(WETNESS_EFFECTS)
/** @brief Whether rain follows the model instead of the world, so it does not slide over animated meshes. */
bool IsWetnessAttachedToModel()
{
#		if defined(LANDSCAPE)
	return false;
#		else
	return (Permutation::VertexShaderDescriptor & Permutation::LightingFlags::Skinned) != 0 || ((Permutation::VertexShaderDescriptor >> 24) & 0x3F) == Permutation::LightingTechnique::TreeAnim;
#		endif
}

/** @brief Whether splashes likely cover the rain flow, from a cheaper occlusion estimate than the lighting uses. */
bool IsWallRainHidden(float3 worldPosition, float3 vertexNormal)
{
#		if defined(SKIN) || defined(HAIR)
	return false;
#		else
	bool hidden = WetnessEffects::GetSplashCoverage(vertexNormal, 1.0) >= 1.0;
#			if defined(SKYLIGHTING)
	const float occlusionMargin = 0.25;
	[branch] if (hidden)
	{
		float occlusion = SphericalHarmonics::Unproject(Skylighting::SampleNoBias(worldPosition), float3(0, 0, 1));
		hidden = occlusion >= WetnessEffects::SPLASH_OCCLUSION_CUTOFF + occlusionMargin;
	}
#			endif
	return hidden;
#		endif
}

/**
 * @brief Evaluates the surface rain flow, empty where it cannot show.
 *
 * Call it where few values are live: its registers add to the caller's for every pixel, raining or not.
 */
WetnessEffects::WallRainState EvaluateWallRain(PS_INPUT input, float3 vertexNormal, bool inWorld, float nearFactor, float2 parallaxOffset)
{
	WetnessEffects::WallRainState rainFlow = (WetnessEffects::WallRainState)0;
	const bool attachToModel = IsWetnessAttachedToModel();
	// Derivatives are undefined next to pixels that skip the branch below, so take them before it.
	// Differentiate before adding the camera offset to preserve nearby detail far from the origin.
	float3 positionDx = ddx(input.WorldPosition.xyz);
	float3 positionDy = ddy(input.WorldPosition.xyz);
	float3 rainPositionDx = attachToModel ? ddx(input.ModelPosition.xyz) : positionDx;
	float3 rainPositionDy = attachToModel ? ddy(input.ModelPosition.xyz) : positionDy;
	[branch] if (WetnessEffects::GetWallRainFlowBlend(input.WorldPosition.xyz, vertexNormal, inWorld, nearFactor) > 0.0)
	{
		float3 rainPosition = attachToModel ? input.ModelPosition.xyz : input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
		rainPosition += rainPositionDx * parallaxOffset.x + rainPositionDy * parallaxOffset.y;
		[branch] if (!IsWallRainHidden(input.WorldPosition.xyz, vertexNormal))
		{
			rainFlow = WetnessEffects::GetWallRainState(rainPosition, normalize(vertexNormal), positionDx, positionDy, rainPositionDx, rainPositionDy, attachToModel);
		}
	}
	return rainFlow;
}
#	endif

#	if defined(CS_HAIR_SHADING)
#		include "Hair/Hair.hlsli"
#	endif

#	if defined(LANDSCAPE)
#		include "Common/LightingLandscape.hlsli"
#	endif

#	if defined(TERRAIN_VARIATION) && !(defined(LOD) || defined(SKIN) || defined(HAIR) || defined(EYE) || defined(TREE_ANIM) || defined(LODOBJECTSHD) || defined(LODOBJECTS) || defined(DEPTH_WRITE_DECALS))
#		define TERRAIN_VARIATION_MESH
#	endif

#	if defined(TERRAIN_VARIATION) && (defined(LANDSCAPE) || (defined(LOD_BLENDING) && defined(LODLANDSCAPE)) || defined(TERRAIN_VARIATION_MESH))
#		include "TerrainVariation/TerrainVariation.hlsli"
#	endif

#	if defined(EM_TERRAIN_VT_LAND) || defined(EM_LOD_TERRAIN) || defined(EM_TERRAIN_VT_OBJECTS) || (defined(EM_VT_BAKE) && defined(LANDSCAPE))
#		include "ExtendedMaterials/ExtendedMaterialsTerrainVT.hlsli"
#	endif
#	if defined(EM_TERRAIN_VT_OBJECTS)
#		include "ExtendedMaterials/ExtendedMaterialsLodTerrain.hlsli"
#	endif

#	if defined(EXTENDED_TRANSLUCENCY) && !(defined(LOD) || defined(SKIN) || defined(HAIR) || defined(EYE) || defined(TREE_ANIM) || defined(LODOBJECTSHD) || defined(LODOBJECTS) || defined(DEPTH_WRITE_DECALS))
#		include "ExtendedTranslucency/ExtendedTranslucency.hlsli"
#		define ANISOTROPIC_ALPHA
#	endif

#	if defined(CS_SKIN)
#		include "Skin/Skin.hlsli"
#	endif

#	if defined(PHYSICAL_SKY)
#		include "Common/PhysicalSky/Common.hlsli"
#	endif

#	define LinearSampler SampColorSampler

#	include "Common/ShadowSampling.hlsli"
#	if defined(DCLF_BINDLESS) && defined(INTERIOR_SUN_WINDOWS)
#		define WINDOW_SHADOW_FRAME_TEXTURES
#	endif
#	include "Common/WindowShadow.hlsli"

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

#	if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#		include "Common/ViewMedium.hlsli"
#	endif

#	include "Common/LightingEval.hlsli"

// DCLF's colour builds test EQUAL against its Z-prepass and write no depth. Without the attribute a stage that may write memory (texture
// streaming's feedback) is tested after shading. A pipeline that writes depth and may drop fragments (DCLF_LATE_DEPTH) keeps the late test,
// or a dropped fragment would write depth.
#	if defined(DCLF_BINDLESS) && !defined(DCLF_DEPTH_ONLY) && !defined(DCLF_LATE_DEPTH)
#		define DCLF_EARLY_DEPTH 1
#	else
#		define DCLF_EARLY_DEPTH 0
#	endif

#	if defined(DCLF_TEX_FEEDBACK)
#		include "Common/DCLFTextureFeedback.hlsli"
// One value however many textures the material samples.
void DCLFTextureFeedback(float2 a_uv, uint2 a_pixel)
{
	const float2 dx = LIGHTING_UV_DDX(a_uv), dy = LIGHTING_UV_DDY(a_uv);
	if (!DCLFTextureFeedbackPixel(a_pixel))
		return;
	// MaterialRowHeader (DrawLayout.h): the slot's tenancy, the slot, then the buffer's ref.
#		if defined(DCLF_BOUND_ROWS)
	const uint4 feedback = DCLFMaterialRowWords[768 / 16];
#		else
#			if defined(DCLF_PULLED)
	const DeviceRef row = DCLFMaterialRowAddress;
#			else
	const DeviceRef row = DCLFRefFromBacking(kDCLFBackingMaterialRows, DCLFMaterialRowAddress);
#			endif
	const uint4 feedback = DeviceLoad(uint4, DeviceRefAdd(row, 768), 4);
#		endif
	DCLFReportTexture(feedback.zw, feedback.y, feedback.x, dx, dy);
}
#	endif

// Scaled by the material's and the vertex's alpha. AdditionalAlphaMask dithers the material's alpha over the screen instead.
float TestedAlpha(float alpha, float2 position, float vertexAlpha)
{
#	if defined(DO_ALPHA_TEST)
	[branch] if ((Permutation::PixelShaderDescriptor & Permutation::LightingFlags::AdditionalAlphaMask) != 0)
	{
		uint2 alphaMask = position;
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

		if (MaterialData.z - maskValues[alphaMask.x] < 0) {
			LIGHTING_DISCARD;
		}
	}
	else
#	endif  // DO_ALPHA_TEST
	{
		alpha *= MaterialData.z;
	}
#	if !(defined(TREE_ANIM) || defined(LODOBJECTSHD) || defined(LODOBJECTS))
	alpha *= vertexAlpha;
#	endif  // !(defined(TREE_ANIM) || defined(LODOBJECTSHD) || defined(LODOBJECTS))
#	if defined(DO_ALPHA_TEST)
#		if defined(DEPTH_WRITE_DECALS)
	if (alpha - 0.0156862754 < 0) {
		LIGHTING_DISCARD;
	}
	alpha = saturate(1.05 * alpha);
#		endif  // DEPTH_WRITE_DECALS
	if (alpha - AlphaTestRefRS < 0) {
		LIGHTING_DISCARD;
	}
#	endif  // DO_ALPHA_TEST
	return alpha;
}

#	if defined(TRUE_PBR) || defined(PBR_MATO)
float3 GetPBRVertexColor(float3 vertexColor)
{
	float3 linearColor = ColorManagement::PBRVertexColorToLinear(vertexColor);
	return Color::LinearSRGBToWorking(PBR::ApplyVertexAOStrength(linearColor, SharedData::truePBRSettings.VertexAOStrength));
}
#	endif

#	if defined(MULTI_LAYER_PARALLAX)
float3 BlendMultilayerParallax(float4 surface, float2 uv, float3 normalColor, float3 viewDirection, float3x3 tbn, float viewNormalAngle)
{
	static const float LayerThicknessToUV = 1.0 / 1024.0;

	float layerValue = MultiLayerParallaxData.x * TexLayerSampler.Sample(SampLayerSampler, uv).w;
	float3 tangentViewDirection = mul(viewDirection, tbn);
	float3 layerNormal = MultiLayerParallaxData.yyy * (normalColor.xyz * 2.0.xxx + float3(-1, -1, -2)) + float3(0, 0, 1);
	float layerViewAngle = dot(-tangentViewDirection.xyz, layerNormal.xyz) * 2;
	float3 layerViewProjection = -layerNormal.xyz * layerViewAngle.xxx - tangentViewDirection.xyz;
	float2 layerUv = uv * MultiLayerParallaxData.zw + (LayerThicknessToUV * (layerValue / abs(layerViewProjection.z))).xx * layerViewProjection.xy;
	float3 layerColor = ColorManagement::DiffuseToWorking(TexLayerSampler.Sample(SampLayerSampler, layerUv).xyz);
	return lerp(surface.rgb, layerColor, saturate(viewNormalAngle) * (1.0 - surface.a));
}
#	endif

#	if defined(LANDSCAPE) && defined(EMAT)
#		if defined(TRUE_PBR)
#			define LANDSCAPE_PARALLAX_ENABLED (SharedData::extendedMaterialSettings.EnableParallax)
#		else
#			define LANDSCAPE_PARALLAX_ENABLED                                 \
				(SharedData::extendedMaterialSettings.EnableTerrainParallax || \
					(SharedData::extendedMaterialSettings.EnableParallax && ((TERRAIN_HELPER_FLAGS & Permutation::ExtraFeatureFlags::THLandHasDisplacement) != 0)))
#		endif
#	endif

#	if defined(LANDSCAPE)
#		if defined(TERRAIN_VARIATION) || defined(EMAT)
#			define LANDSCAPE_OFFSET_PARAM , StochasticOffsets sharedOffset
#			define LANDSCAPE_OFFSET_ARG , sharedOffset
#		else
#			define LANDSCAPE_OFFSET_PARAM
#			define LANDSCAPE_OFFSET_ARG
#		endif

/// The landscape layer blend of one pixel, in the form the shading below consumes it.
struct LandscapeBlend
{
	float3 rgb;  // blended diffuse in working space, before Color::Albedo
	float alpha;
	float3 normalRGB;  // blended normal map sample (TruePBR layers reconstructed to three channels)
	float normalAlpha;
	float4 rmaos;  // TruePBR roughness, metallic, AO, specular level
	float4 glint;
};

#		if !defined(EM_TERRAIN_VT_LAND) || defined(EM_TERRAIN_VT_DIRECT)
/// Blends the six landscape layers (and the seams' borrowed ones) at `uv` with the weights in `input`.
LandscapeBlend BlendLandscapeLayers(PS_INPUT input, float2 uv, bool landscapeSeams LANDSCAPE_OFFSET_PARAM)
{
	float3 blendedRGB = 0;
	float blendedAlpha = 0;
	float3 blendedNormalRGB = 0;
	float blendedNormalAlpha = 0;
	float4 glintParameters = 0;
#			if defined(TRUE_PBR)
	float4 blendedRMAOS = 0;
#			endif

#			if defined(EM_VT_BAKE)
	const float mipBias = TerrainVT::BakeMipBias;
#			else
	const float mipBias = SharedData::MipBias;
#			endif
#			if defined(TERRAIN_VARIATION)
#				define SampleTerrain(TEX, SAMP, UV, OFFSET) StochasticEffectBias(TEX, SAMP, UV, OFFSET, mipBias)
#				define SampleTerrainColor(TEX, SAMP, UV, OFFSET, PBR) StochasticEffectBias(TEX, SAMP, UV, OFFSET, mipBias, true, PBR)
#			else
#				define SampleTerrain(TEX, SAMP, UV, OFFSET) TEX.SampleBias(SAMP, UV, mipBias)
#				define SampleTerrainColor(TEX, SAMP, UV, OFFSET, PBR) ColorManagement::DiffuseToWorking(TEX.SampleBias(SAMP, UV, mipBias), PBR)
#			endif
#			if defined(TRUE_PBR)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(0, TexColorSampler, SampColorSampler, TexNormalSampler, SampNormalSampler, TexRMAOSSampler, SampRMAOSSampler, PBRParams1, LandscapeTexture1GlintParameters, input.LandBlendWeights1.x)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(1, TexLandColor2Sampler, SampLandColor2Sampler, TexLandNormal2Sampler, SampLandNormal2Sampler, TexLandRMAOS2Sampler, SampLandRMAOS2Sampler, LandscapeTexture2PBRParams, LandscapeTexture2GlintParameters, input.LandBlendWeights1.y)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(2, TexLandColor3Sampler, SampLandColor3Sampler, TexLandNormal3Sampler, SampLandNormal3Sampler, TexLandRMAOS3Sampler, SampLandRMAOS3Sampler, LandscapeTexture3PBRParams, LandscapeTexture3GlintParameters, input.LandBlendWeights1.z)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(3, TexLandColor4Sampler, SampLandColor4Sampler, TexLandNormal4Sampler, SampLandNormal4Sampler, TexLandRMAOS4Sampler, SampLandRMAOS4Sampler, LandscapeTexture4PBRParams, LandscapeTexture4GlintParameters, input.LandBlendWeights1.w)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(4, TexLandColor5Sampler, SampLandColor5Sampler, TexLandNormal5Sampler, SampLandNormal5Sampler, TexLandRMAOS5Sampler, SampLandRMAOS5Sampler, LandscapeTexture5PBRParams, LandscapeTexture5GlintParameters, input.LandBlendWeights2.x)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(5, TexLandColor6Sampler, SampLandColor6Sampler, TexLandNormal6Sampler, SampLandNormal6Sampler, TexLandRMAOS6Sampler, SampLandRMAOS6Sampler, LandscapeTexture6PBRParams, LandscapeTexture6GlintParameters, input.LandBlendWeights2.y)
#			else
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(0, TexColorSampler, SampColorSampler, TexNormalSampler, SampNormalSampler, input.LandBlendWeights1.x)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(1, TexLandColor2Sampler, SampLandColor2Sampler, TexLandNormal2Sampler, SampLandNormal2Sampler, input.LandBlendWeights1.y)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(2, TexLandColor3Sampler, SampLandColor3Sampler, TexLandNormal3Sampler, SampLandNormal3Sampler, input.LandBlendWeights1.z)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(3, TexLandColor4Sampler, SampLandColor4Sampler, TexLandNormal4Sampler, SampLandNormal4Sampler, input.LandBlendWeights1.w)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(4, TexLandColor5Sampler, SampLandColor5Sampler, TexLandNormal5Sampler, SampLandNormal5Sampler, input.LandBlendWeights2.x)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(5, TexLandColor6Sampler, SampLandColor6Sampler, TexLandNormal6Sampler, SampLandNormal6Sampler, input.LandBlendWeights2.y)
#			endif
	// clang-format off
	[branch] if (landscapeSeams)
	{
		LANDSCAPE_SEAMS_BLEND_EXTRAS
	}
	// clang-format on
#			undef SampleTerrain
#			undef SampleTerrainColor

	LandscapeBlend result;
	result.rgb = blendedRGB;
	result.alpha = blendedAlpha;
	result.normalRGB = blendedNormalRGB;
	result.normalAlpha = blendedNormalAlpha;
#			if defined(TRUE_PBR)
	result.rmaos = blendedRMAOS;
#			else
	result.rmaos = 0;
#			endif
	result.glint = glintParameters;
	return result;
}
#		endif  // !EM_TERRAIN_VT_LAND || EM_TERRAIN_VT_DIRECT

#		if defined(EM_TERRAIN_VT_LAND) && defined(TRUE_PBR) && defined(GLINT)
/// Blends the layers' glint parameters, which terrain virtual texture pages do not hold, with the weights in `input`.
float4 BlendLandscapeGlint(PS_INPUT input, bool landscapeSeams)
{
	const float layerWeights[6] = { input.LandBlendWeights1.x, input.LandBlendWeights1.y, input.LandBlendWeights1.z, input.LandBlendWeights1.w, input.LandBlendWeights2.x, input.LandBlendWeights2.y };
	const float4 layerGlint[6] = { LandscapeTexture1GlintParameters, LandscapeTexture2GlintParameters, LandscapeTexture3GlintParameters, LandscapeTexture4GlintParameters, LandscapeTexture5GlintParameters, LandscapeTexture6GlintParameters };

	float4 glintParameters = 0;
	[unroll] for (uint layer = 0; layer < 6; layer++)
	{
		glintParameters += LandscapeLayers::PbrTileHasGlint(layer) ? layerWeights[layer] * layerGlint[layer] : 0.0;
	}
	[branch] if (landscapeSeams)
	{
		[unroll] for (uint extra = 0; extra < 2; extra++)
		{
			glintParameters += LandscapeSeams::HasFlag(LandscapeSeams::FlagGlint, extra) ? LandscapeSeams::ExtraWeights[extra] * LandscapeSeams::Data.GlintParams[extra] : 0.0;
		}
	}
	return glintParameters;
}
#		endif
#	endif  // LANDSCAPE

#	if defined(LANDSCAPE) && defined(EMAT)
/// Height-sharpened landscape layer weights at `coords` (sum 1), from the layers of `input`, and
/// the raw blended height there at HeightScale 1 (TruePBR layer scales kept) and full height blending:
/// what the terrain virtual texture's height layer stores and what GetParallaxCoords blends near the camera.
/// @param mipLevels Shared mip of the layers (ExtendedMaterials::InitializeTerrainMipLevels).
float LandscapeHeightWeights(PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], StochasticOffsets sharedOffset, out float weights[EM_TERRAIN_LAYERS])
{
	float4 w1 = input.LandBlendWeights1;
	EM_TERRAIN_WEIGHTS2 w2 = input.LandBlendWeights2.EM_TERRAIN_WEIGHTS2_SWIZZLE;
	const float totalWeight = dot(w1, 1.0) + dot(w2, 1.0);
	if (totalWeight > 0.0) {
		w1 /= totalWeight;
		w2 /= totalWeight;
	}

	DisplacementParams params[EM_TERRAIN_LAYERS];
	[unroll] for (uint i = 0; i < EM_TERRAIN_LAYERS; i++)
	{
		params[i].DisplacementScale = 1.0;
		params[i].DisplacementOffset = 0.0;
		params[i].HeightScale = 1.0;
		params[i].FlattenAmount = 0.0;
	}
#		if defined(TRUE_PBR)
	params[0].HeightScale = PBRParams1.y;
	params[1].HeightScale = LandscapeTexture2PBRParams.y;
	params[2].HeightScale = LandscapeTexture3PBRParams.y;
	params[3].HeightScale = LandscapeTexture4PBRParams.y;
	params[4].HeightScale = LandscapeTexture5PBRParams.y;
	params[5].HeightScale = LandscapeTexture6PBRParams.y;
#			if defined(EM_TERRAIN_BORROWED_LAYERS)
	if (LandscapeSeams::IsActive()) {
		params[6].HeightScale = LandscapeSeams::Data.PBRParams[0].y;
		params[7].HeightScale = LandscapeSeams::Data.PBRParams[1].y;
	}
#			endif
#		endif

	const float blendFactor = SharedData::extendedMaterialSettings.EnableHeightBlending ? 1.0 : 0.0;
	w1 = lerp(w1, smoothstep(0, 1, w1), blendFactor);
	w2 = lerp(w2, smoothstep(0, 1, w2), blendFactor);
	const ExtendedMaterials::TerrainHeightBlend blend = ExtendedMaterials::PrepareTerrainHeightBlend(blendFactor, w1, w2, params);
	return ExtendedMaterials::GetTerrainHeightPrepared(0.0, input, coords, mipLevels, params, blend, w1, w2, sharedOffset, weights);
}
#	endif

#	if defined(LANDSCAPE) && defined(EMAT) && (defined(EM_VT_BAKE) || defined(EM_TERRAIN_VT_DIRECT))
struct VTBakeOutput
{
	float4 Albedo: SV_Target0;
	float4 Normal: SV_Target1;
	float4 Rmaos: SV_Target2;
	float4 Height: SV_Target3;
};

/// The landscape material at `uv`, with the same layer blend, Terrain Variation, height blend and landscape seams as
/// shading without pages uses, stored as TerrainVT documents:
/// albedo (TerrainVT::EncodeAlbedo), tangent-space normal xy * 0.5 + 0.5 with specular power (TerrainVT::EncodeSpecPower) and gloss,
/// TruePBR RMAOS, and the raw blended height the parallax trace reads (TerrainVT::EncodeHeight).
/// Albedo carries the vertex tint (colour over its brightest channel), as the LOD background and the LOD
/// diffuse do; shading keeps only the vertex brightness where the page shows.
/// @param input Its layer weights normalized together with the seams'.
VTBakeOutput LandscapePageTexel(PS_INPUT input, float2 uv, bool landscapeSeams)
{
	float mipLevels[EM_TERRAIN_LAYERS];
	float maxTexDim;
	ExtendedMaterials::InitializeTerrainMipLevels(uv, mipLevels, maxTexDim);
#		if defined(TERRAIN_VARIATION)
	StochasticOffsets sharedOffset = ComputeStochasticOffsets(input.WorldPosition.xy + FrameBuffer::CameraPosAdjust.xy, input.Position.xy);
#		else
	StochasticOffsets sharedOffset = (StochasticOffsets)0;
#		endif

	float height = 0.0;
	[branch] if (LANDSCAPE_PARALLAX_ENABLED)
	{
		float weights[EM_TERRAIN_LAYERS];
		height = LandscapeHeightWeights(input, uv, mipLevels, sharedOffset, weights);
		if (SharedData::extendedMaterialSettings.EnableHeightBlending) {
			input.LandBlendWeights1 = float4(weights[0], weights[1], weights[2], weights[3]);
			input.LandBlendWeights2 = float4(weights[4], weights[5], weights[6], weights[7]);
		}
	}
	LandscapeSeams::ExtraWeights = input.LandBlendWeights2.zw;

	const LandscapeBlend blend = BlendLandscapeLayers(input, uv, landscapeSeams LANDSCAPE_OFFSET_ARG);

	float3 albedo = blend.rgb;
	if (!SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		albedo *= ColorManagement::SRGBToWorking(input.Color.rgb / max(max(max(input.Color.r, input.Color.g), input.Color.b), EPSILON_DIVISION));

	VTBakeOutput output;
	output.Albedo = float4(TerrainVT::EncodeAlbedo(albedo), 1.0);
	output.Height = TerrainVT::EncodeHeight(height);
	// Toksvig: the blended normal-map mip shortens with the normal spread a page texel averages, so coarse
	// (distant) pages widen their highlight by it instead of sparkling.
	const float normalLength = clamp(length(blend.normalRGB * 2.0 - 1.0), 0.05, 1.0);
#		if defined(TRUE_PBR)
	float4 rmaos = saturate(blend.rmaos);
	const float alpha = rmaos.x * rmaos.x;
	rmaos.x = sqrt(sqrt(alpha * alpha + rcp(normalLength) - 1.0));
	output.Normal = float4(blend.normalRGB.xy, 0.0, saturate(blend.normalAlpha));
	output.Rmaos = saturate(rmaos);
#		else
	float specPower = dot(input.LandBlendWeights1, LandscapeTexture1to4IsSpecPower) + dot(input.LandBlendWeights2.xy, LandscapeTexture5to6IsSpecPower.xy);
	if (landscapeSeams)
		specPower += dot(LandscapeSeams::ExtraWeights, LandscapeSeams::Data.SpecPower);
	const float toksvig = normalLength / lerp(specPower, 1.0, normalLength);
	const float gloss = saturate(blend.normalAlpha) * (1.0 + toksvig * specPower) / (1.0 + specPower);
	output.Normal = float4(blend.normalRGB.xy, TerrainVT::EncodeSpecPower(toksvig * specPower), gloss);
	output.Rmaos = float4(1.0, 0.0, 1.0, 0.04);
#		endif
	return output;
}

#		if defined(EM_VT_BAKE)
/// The terrain virtual texture's bake (ExtendedMaterials TerrainVT, entry point compiled with EM_VT_BAKE).
VTBakeOutput TerrainVTBakePS(PS_INPUT input)
{
	const bool landscapeSeams = LandscapeSeams::IsActive();
	[branch] if (landscapeSeams)
	{
		LandscapeSeams::Load(input.WorldPosition.xy + FrameBuffer::CameraPosAdjust.xy, input.LandBlendWeights1, input.LandBlendWeights2);
	}

	// The borrowed layers' weights ride in zw (EM_TERRAIN_LAYERS). Zero without seams.
	input.LandBlendWeights2.zw = LandscapeSeams::ExtraWeights;
	const float totalWeight = dot(input.LandBlendWeights1, 1.0) + dot(input.LandBlendWeights2, 1.0);
	if (totalWeight > 0.0) {
		input.LandBlendWeights1 /= totalWeight;
		input.LandBlendWeights2 /= totalWeight;
	}

	return LandscapePageTexel(input, input.TexCoord0.xy, landscapeSeams);
}
#		endif

#		if defined(DCLF_PULLED) && defined(EM_VT_BAKE)
uint DCLFPackUnorm(float4 value)
{
	const uint4 bytes = uint4(round(saturate(value) * 255.0));
	return bytes.x | (bytes.y << 8) | (bytes.z << 16) | (bytes.w << 24);
}

// DCLF's bake faces have one R32G32B32A32_UINT target: the four pool slices as RGBA8, a channel each. Albedo's alpha is 0 where the face was
// only cleared, which the encoder tests (TerrainVTCompress.cs.hlsl).
uint4 DCLFTerrainBakePS(PS_INPUT input)
{
	const VTBakeOutput bake = TerrainVTBakePS(input);
	return uint4(DCLFPackUnorm(bake.Albedo), DCLFPackUnorm(bake.Normal), DCLFPackUnorm(bake.Rmaos), DCLFPackUnorm(bake.Height));
}
#			define DCLF_TERRAIN_BAKE
#		endif
#	endif

#	if defined(DCLF_BINDLESS)
// The per-object values, and the per-material ones outside PerMaterial. Called by each main once it knows its object and rows.
void DCLFPixelObjectStatics()
{
	const DCLFPixelObjectRow row = DCLF_PIXEL_ROW;
	MaterialData = DCLFPixelMaterialData(row);
	EmitColor = row.EmitColorSSR.xyz;
	DCLFSSRSpecular = row.EmitColorSSR.w;
	ProjectedUVParams = DCLFExtras[DCLFObjects[DCLFObjectIndex].DCLFExtraOffset + 4];
	ProjectedUVParams2 = DCLFExtras[DCLFObjects[DCLFObjectIndex].DCLFExtraOffset + 5];
	ProjectedUVParams3 = DCLFExtrasProjectedGlobals;
	AlphaTestRefRS = row.AlphaTestRef;
#		if defined(EMAT) && defined(LANDSCAPE)
#			if defined(DCLF_PULLED)
	DCLFTerrainHelperFlags = DCLFRowUint(DCLFMaterialRowAddress, kDCLFMaterialFeatureFlags);
#			else
	DCLFTerrainHelperFlags = DeviceLoad(uint, DeviceRefAdd(DCLFRefFromBacking(kDCLFBackingMaterialRows, DCLFMaterialRowAddress), kDCLFMaterialFeatureFlags), 4);
#			endif
#		endif
}
#	endif

#	if defined(DCLF_PULLED)
PS_OUTPUT DCLFShadePS(PS_INPUT input, bool frontFace)
#	else
#		if DCLF_EARLY_DEPTH
[earlydepthstencil]
#		endif
	PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
#	endif
{
	PS_OUTPUT psout;

#	if defined(DCLF_BINDLESS) && !defined(DCLF_PULLED)
	DCLFPixelObjectStatics();
#	endif

#	if defined(DEFERRED)
	const bool inWorld = true;
#	else
	const bool inWorld = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);
#	endif

	// First, as the outputs need only this of the previous position.
	float2 screenMotionVector = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition);

#	if defined(WALL_RAIN_FIRST)
	float3 rainNormal = float3(input.TBN0.z, input.TBN1.z, input.TBN2.z);
	const float rainNearFactor = smoothstep(4096.0 * 2.5, 0.0, mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1)).z);
#		if !defined(TREE_ANIM) && !defined(LOD)
	// As the tangent frame's flips below
	if (!frontFace)
#			if defined(TRUE_PBR)
		rainNormal = PBR::IsThinSurfaceMaterial(PBRFlags) ? -rainNormal : lerp(rainNormal, -rainNormal, rainNearFactor);
#			else
		rainNormal = lerp(rainNormal, -rainNormal, rainNearFactor);
#			endif
#		endif
	WetnessEffects::WallRainState wetnessRainFlow = EvaluateWallRain(input, normalize(rainNormal), inWorld, rainNearFactor, 0.0);
#	endif

	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1)).xyz;
	float3 viewDirection = -normalize(input.WorldPosition.xyz);
#	if defined(TRUE_PBR)
	const bool isFoliage = PBR::IsFoliageMaterial(PBRFlags);
	const bool isThinSurface = PBR::IsThinSurfaceMaterial(PBRFlags);
#		if defined(TREE_ANIM)
	const bool foliageNormals = true;
#		else
	const bool foliageNormals = isFoliage;
#		endif
	const bool thinSurfaceNormals = foliageNormals || isThinSurface;
	float3 thinSurfaceFaceNormal = PBR::GetThinSurfaceFaceNormal(input.WorldPosition.xyz, viewDirection, float3(0, 0, 1));
#	endif

	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);
	float screenNoise = Random::InterleavedGradientNoise(input.Position.xy, SharedData::FrameCount);

	const bool inReflection = Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection;

	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, viewPosition.z);

#	if defined(SKINNED) || !defined(MODELSPACENORMALS)
	float3x3 tbn = float3x3(input.TBN0.xyz, input.TBN1.xyz, input.TBN2.xyz);

#		if !defined(TREE_ANIM) && !defined(LOD)
	// Fix incorrect vertex normals on double-sided meshes
#			if defined(TRUE_PBR)
	if (!frontFace && !isThinSurface)
#			else
	if (!frontFace)
#			endif
		tbn = lerp(tbn, -tbn, nearFactor);
#		endif

	float3x3 tbnTr = transpose(tbn);

	tbnTr[0] = normalize(tbnTr[0]);
	tbnTr[1] = normalize(tbnTr[1]);
	tbnTr[2] = normalize(tbnTr[2]);

#		if defined(TRUE_PBR)
	// Winding is constant per triangle, so this cannot split bent normals mid-surface like a per-pixel flip.
	if (thinSurfaceNormals && !frontFace)
		tbnTr = -tbnTr;
#		endif

	tbn = transpose(tbnTr);

#	endif  // defined (SKINNED) || !defined (MODELSPACENORMALS)

#	if defined(LANDSCAPE)
	const bool landscapeSeams = LandscapeSeams::IsActive();
	[branch] if (landscapeSeams)
	{
		LandscapeSeams::Load(input.WorldPosition.xy + FrameBuffer::CameraPosAdjust.xy, input.LandBlendWeights1, input.LandBlendWeights2);
	}
#	endif

#	if !defined(TRUE_PBR)
#		if defined(LANDSCAPE)
	float shininess = dot(input.LandBlendWeights1, LandscapeTexture1to4IsSpecPower) + input.LandBlendWeights2.x * LandscapeTexture5to6IsSpecPower.x + input.LandBlendWeights2.y * LandscapeTexture5to6IsSpecPower.y;
	if (landscapeSeams)
		shininess += dot(LandscapeSeams::ExtraWeights, LandscapeSeams::Data.SpecPower);
#		elif defined(EM_LOD_TERRAIN)
	// LOD land draws set no material constants (they hold the previous draw's); the page supplies the power.
	float shininess = 0.0;
#		else
	float shininess = HasSpecular() ? SpecularColor.w : 0.0;
#		endif  // defined (LANDSCAPE)
#	endif

#	if defined(TERRAIN_BLENDING)
	float blendFactorTerrain = 0.0;
	[flatten] if (SharedData::terrainBlendingSettings.Enabled)
	{
		float depthSampled = TerrainBlending::TerrainBlendingMaskTexture[input.Position.xy].x;

		float depthSampledLinear = SharedData::GetScreenDepth(depthSampled);
		float depthPixelLinear = SharedData::GetScreenDepth(input.Position.z);

		blendFactorTerrain = saturate((depthSampledLinear - depthPixelLinear) / 10.0);

		if (input.Position.z == depthSampled)
			blendFactorTerrain = 1;
	}
#	endif

	float2 uv = input.TexCoord0.xy;
	float2 uvOriginal = uv;
#	if defined(DCLF_TEX_FEEDBACK)
	DCLFTextureFeedback(uv, uint2(input.Position.xy));
#	endif
	float2 uvOriginal_ddx = LIGHTING_UV_DDX(uvOriginal);
	float2 uvOriginal_ddy = LIGHTING_UV_DDY(uvOriginal);

	// Lattice cell comes from the geometric UV, before the parallax block below rewrites uv.
#	if !defined(LANDSCAPE) && (defined(TERRAIN_VARIATION_MESH) || defined(EMAT))
	StochasticOffsets meshOffset = (StochasticOffsets)0;
#		if defined(TERRAIN_VARIATION_MESH)
	// Per mesh, from the object record, since the permutation is the pipeline's.
	const bool applyMeshTV = (DCLFObjects[DCLFObjectIndex].DCLFRecordFlags & kDCLFRecordMeshVariation) != 0 && SharedData::terrainVariationSettings.enableMeshSupport != 0;
	[branch] if (applyMeshTV)
	{
		meshOffset = ComputeStochasticOffsetsMesh(uvOriginal, input.Position.xy);
	}
#		else
	const bool applyMeshTV = false;
#		endif
#	endif

#	if defined(TERRAIN_VARIATION_MESH) && !defined(LANDSCAPE)
#		define MESH_TV_SAMPLE(DEST, TEX, SAMP, UV)                     \
			{                                                           \
				[branch] if (applyMeshTV)                               \
				{                                                       \
					DEST = StochasticEffect(TEX, SAMP, UV, meshOffset); \
				}                                                       \
				else                                                    \
				{                                                       \
					DEST = LIGHTING_SAMPLE(TEX, SAMP, UV);              \
				}                                                       \
			}
#		define MESH_TV_SAMPLE_BIAS(DEST, TEX, SAMP, UV)                                         \
			{                                                                                    \
				[branch] if (applyMeshTV)                                                        \
				{                                                                                \
					DEST = StochasticEffectBias(TEX, SAMP, UV, meshOffset, SharedData::MipBias); \
				}                                                                                \
				else                                                                             \
				{                                                                                \
					DEST = LIGHTING_SAMPLE_MIP(TEX, SAMP, UV);                                   \
				}                                                                                \
			}
#		define MESH_TV_HEIGHT(DEST, TEX, SAMP, UV, MIP, CHANNEL)                            \
			{                                                                                \
				[branch] if (applyMeshTV)                                                    \
				{                                                                            \
					DEST = StochasticHeightChannel(TEX, SAMP, UV, MIP, CHANNEL, meshOffset); \
				}                                                                            \
				else                                                                         \
				{                                                                            \
					DEST = TEX.SampleLevel(SAMP, UV, MIP)[CHANNEL];                          \
				}                                                                            \
			}
#	else
#		define MESH_TV_SAMPLE(DEST, TEX, SAMP, UV) DEST = LIGHTING_SAMPLE(TEX, SAMP, UV)
#		define MESH_TV_SAMPLE_BIAS(DEST, TEX, SAMP, UV) DEST = LIGHTING_SAMPLE_MIP(TEX, SAMP, UV)
#		define MESH_TV_HEIGHT(DEST, TEX, SAMP, UV, MIP, CHANNEL) DEST = TEX.SampleLevel(SAMP, UV, MIP)[CHANNEL]
#	endif

#	if defined(EMAT)
	// Over the last quarter of ParallaxCheapDistance the shadow trace steps down to far quality one iteration at a time,
	// and terrain point-light parallax shadows (hasTerrainParallaxShadow, cut at that distance) fade out.
	const float parallaxFarFade = smoothstep(0.75 * ExtendedMaterials::ParallaxCheapDistance, ExtendedMaterials::ParallaxCheapDistance, viewPosition.z);
	float parallaxShadowQuality = lerp(ExtendedMaterials::ParallaxNearShadowQuality, ExtendedMaterials::ParallaxFarShadowQuality, parallaxFarFade);
	float terrainDirectionalShadowQuality = parallaxShadowQuality;
#		define COMPUTE_TERRAIN_SHADOW_BASE(OUT_SH0) ExtendedMaterials::ComputeTerrainParallaxShadowBaseHeight(input, uv, mipLevels, terrainDirectionalShadowQuality, screenNoise, displacementParams, sharedOffset, OUT_SH0)
#		define EVAL_TERRAIN_DIR_SHADOW(BASE_SH0, DIR_TS) ExtendedMaterials::EvaluateTerrainDirectionalParallaxShadowMultiplier(input, uv, mipLevels, DIR_TS, terrainDirectionalShadowQuality, screenNoise, displacementParams, sharedOffset, BASE_SH0)
#	endif

#	if defined(LANDSCAPE)
#		if defined(TERRAIN_VARIATION) || defined(EMAT)
#			if defined(TERRAIN_VARIATION)
	StochasticOffsets sharedOffset = ComputeStochasticOffsets(input.WorldPosition.xy + FrameBuffer::CameraPosAdjust.xy, input.Position.xy);
#			else
	StochasticOffsets sharedOffset = (StochasticOffsets)0;
#			endif
#		endif
#		if defined(EMAT)
	float mipLevels[EM_TERRAIN_LAYERS];
	bool hasTerrainParallaxShadow = false;
#		endif
#	else
	float mipLevel = 0;
#	endif  // LANDSCAPE
	float sh0 = 0;
	float2 parallaxSurfaceHeight = float2(0.5, 0.0);

#	if defined(EMAT)
#		if defined(LANDSCAPE)
	DisplacementParams displacementParams[EM_TERRAIN_LAYERS];
	displacementParams[0].DisplacementScale = 1.f;
	displacementParams[0].DisplacementOffset = 0.f;
	displacementParams[0].HeightScale = 1;
	displacementParams[0].FlattenAmount = 0;
#		else
	DisplacementParams displacementParams;
	displacementParams.DisplacementScale = 1.f;
	displacementParams.DisplacementOffset = 0.f;
	displacementParams.HeightScale = 1;
	displacementParams.FlattenAmount = 0;
#		endif

#	endif

	float curvature = 0;
	float normalSmoothness = 0;

#	if !defined(MODELSPACENORMALS)
	float3 vertexNormal = tbnTr[2];
#		if defined(EMAT)

	if (SharedData::extendedMaterialSettings.EnableParallaxWarpingFix
#			if defined(LANDSCAPE)
	    && LANDSCAPE_PARALLAX_ENABLED
#			endif
	) {
		float3 ndx = ddx(vertexNormal);
		float3 ndy = ddy(vertexNormal);
		float3 fdx = ddx(input.WorldPosition.xyz);
		float3 fdy = ddy(input.WorldPosition.xyz);
		float fragSize = rcp(length(max(abs(fdx), abs(fdy))));
		float normalDelta = length(max(abs(ndx), abs(ndy))) * fragSize;
		float3 flatWorldNormal = normalize(-cross(fdx, fdy));
		normalSmoothness = saturate(1.0 - dot(vertexNormal, flatWorldNormal));
#			if defined(LANDSCAPE)
		curvature = sqrt(normalDelta);
		displacementParams[0].HeightScale = saturate(1.0 - curvature);
		displacementParams[0].FlattenAmount = (normalSmoothness + curvature);
#			else
		// Objects: do not crush HeightScale (that flattens convex faces you are looking at).
		// Only add FlattenAmount past the facing hemisphere (grazing > facing) and only if bent.
		// Flat walls stay at bend ≈ 0. Flatten tracks UV stretch (÷ facing).
		curvature = normalDelta;
		float facing = saturate(dot(vertexNormal, viewDirection));
		float grazing = 1.0 - facing;
		float bend = saturate(normalSmoothness + curvature);
		float silhouette = saturate(grazing - facing);
		// Cap FlattenAmount: ÷facing tracks UV stretch but can explode at grazing (~14× at the 0.0625 floor).
		displacementParams.FlattenAmount = saturate(silhouette * bend * rcp(max(facing, 0.0625)));
#			endif
	}
#		endif
#	endif

	float3 entryNormal = 0;
	float3 entryNormalTS = 0;
	float eta = 1;
	float3 refractedViewDirection = viewDirection;
	float4 sampledCoatColor = PBRParams2;
	float3 complexSpecular = 1.0;  // Declare complexSpecular at a higher scope so it's available throughout the shader (NEEDED FOR STOCH. FIX)

#	if defined(TRUE_PBR) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	[branch] if ((PBRFlags & PBR::Flags::TwoLayer) != 0 && (PBRFlags & PBR::Flags::HasFeatureTexture0) != 0)
	{
		float4 sampledCoatProperties;
		MESH_TV_SAMPLE_BIAS(sampledCoatProperties, TexRimSoftLightWorldMapOverlaySampler, SampRimSoftLightWorldMapOverlaySampler, uv);
		sampledCoatColor.rgb *= Color::Albedo(Color::LinearSRGBToWorking(sampledCoatProperties.rgb));
		sampledCoatColor.a *= sampledCoatProperties.a;
	}
#	endif

#	if defined(EMAT)
#		if defined(PARALLAX) && (defined(SKINNED) || !defined(MODELSPACENORMALS))
	if (SharedData::extendedMaterialSettings.EnableParallax) {
		mipLevel = ExtendedMaterials::GetMipLevel(uv, TexParallaxSampler);
		uv = ExtendedMaterials::GetParallaxCoords(viewPosition.z, uv, mipLevel, viewDirection, tbnTr, screenNoise, TexParallaxSampler, SampParallaxSampler, 0, EM_MESH_HEIGHT_BOUNDS, displacementParams, applyMeshTV, meshOffset, parallaxSurfaceHeight);
		if (SharedData::extendedMaterialSettings.EnableShadows && parallaxShadowQuality > 0.0) {
			MESH_TV_HEIGHT(sh0, TexParallaxSampler, SampParallaxSampler, uv, mipLevel, 0);
		}
	}
#		endif  // defined(PARALLAX) && (defined(SKINNED) || !defined(MODELSPACENORMALS))

	bool complexMaterial = false;
	bool complexMaterialParallax = false;
	float4 complexMaterialColor = 1.0;

#		if defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE)
	float4 envMaskSample;
	MESH_TV_SAMPLE(envMaskSample, TexEnvMaskSampler, SampEnvMaskSampler, uv);
	float envMaskBase = envMaskSample.x;
	if (SharedData::extendedMaterialSettings.EnableComplexMaterial) {
		const float kMaskEpsilon = (4.0 / 255.0);

		const float4 mipSample = TexEnvMaskSampler.SampleLevel(SampEnvMaskSampler, uv, 15);
		complexMaterial = mipSample.w < (1.0 - kMaskEpsilon);

		const bool grayscaleMask = (abs(mipSample.x - mipSample.y) < kMaskEpsilon) &&
		                           (abs(mipSample.x - mipSample.z) < kMaskEpsilon) &&
		                           (abs(mipSample.y - mipSample.z) < kMaskEpsilon);
		// Preserve height-only masks while rejecting grayscale environment masks
		const bool solidBlackHeightMask = all(mipSample.xyz < kMaskEpsilon) &&
		                                  mipSample.w > kMaskEpsilon &&
		                                  mipSample.w < (1.0 - kMaskEpsilon);
		if (grayscaleMask && !solidBlackHeightMask)
			complexMaterial = false;

		if (complexMaterial) {
			if (envMaskSample.w > kMaskEpsilon && envMaskSample.w < (1.0 - kMaskEpsilon)) {
				complexMaterialParallax = true;
				mipLevel = ExtendedMaterials::GetMipLevel(uv, TexEnvMaskSampler);
				uv = ExtendedMaterials::GetParallaxCoords(viewPosition.z, uv, mipLevel, viewDirection, tbnTr, screenNoise, TexEnvMaskSampler, SampTerrainParallaxSampler, 3, EM_MASK_HEIGHT_BOUNDS, displacementParams, applyMeshTV, meshOffset, parallaxSurfaceHeight);
				if (SharedData::extendedMaterialSettings.EnableShadows && parallaxShadowQuality > 0.0) {
					MESH_TV_HEIGHT(sh0, TexEnvMaskSampler, SampEnvMaskSampler, uv, mipLevel, 3);
				}
				MESH_TV_SAMPLE(complexMaterialColor, TexEnvMaskSampler, SampEnvMaskSampler, uv);
			} else {
				complexMaterialColor = envMaskSample;
			}
			envMaskBase = complexMaterialColor.x;
		}
	}
#		endif  // ENVMAP

#		if defined(TRUE_PBR) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	bool PBRParallax = false;
#			if !defined(FACEGEN) && (defined(SKINNED) || !defined(MODELSPACENORMALS))
	[branch] if (SharedData::extendedMaterialSettings.EnableParallax && (PBRFlags & PBR::Flags::HasDisplacement) != 0)
	{
		PBRParallax = true;
		[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
		{
			displacementParams.HeightScale *= PBRParams1.y;
			displacementParams.DisplacementScale = 0.5;
			displacementParams.DisplacementOffset = -0.25;

			eta = lerp(1.0, (1 - sqrt(MultiLayerParallaxData.y)) / (1 + sqrt(MultiLayerParallaxData.y)), sampledCoatColor.w);
			[branch] if ((PBRFlags & PBR::Flags::CoatNormal) != 0)
			{
				float4 entryCoatProperties;
				MESH_TV_SAMPLE_BIAS(entryCoatProperties, TexBackLightSampler, SampBackLightSampler, uvOriginal);
				entryNormalTS = normalize(TransformNormal(entryCoatProperties.xyz));
			}
			else
			{
				float4 entryNormalSample;
				MESH_TV_SAMPLE_BIAS(entryNormalSample, TexNormalSampler, SampNormalSampler, uvOriginal);
#				if defined(MODELSPACENORMALS)
				entryNormalSample.xyz = entryNormalSample.xzy;
#				else
				entryNormalSample.xyz = Math::ReconstructTwoChannelNormal(entryNormalSample.xyz);
#				endif
				entryNormalTS = normalize(TransformNormal(entryNormalSample.xyz));
			}
			entryNormal = normalize(mul(tbn, entryNormalTS));
			refractedViewDirection = -refract(-viewDirection, entryNormal, eta);
		}
		else
		{
			displacementParams.HeightScale *= PBRParams1.y;
		}
		mipLevel = ExtendedMaterials::GetMipLevel(uv, TexParallaxSampler);
		uv = ExtendedMaterials::GetParallaxCoords(viewPosition.z, uv, mipLevel, refractedViewDirection, tbnTr, screenNoise, TexParallaxSampler, SampParallaxSampler, 0, EM_MESH_HEIGHT_BOUNDS, displacementParams, applyMeshTV, meshOffset, parallaxSurfaceHeight);
		if (SharedData::extendedMaterialSettings.EnableShadows && parallaxShadowQuality > 0.0) {
			MESH_TV_HEIGHT(sh0, TexParallaxSampler, SampParallaxSampler, uv, mipLevel, 0);
		}
	}
#			endif  // !FACEGEN && (SKINNED || !MODELSPACENORMALS)
#		endif      // TRUE_PBR

#	elif defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE)
	float4 envMaskSample;
	MESH_TV_SAMPLE(envMaskSample, TexEnvMaskSampler, SampEnvMaskSampler, uv);
	float envMaskBase = envMaskSample.x;
#	endif  // EMAT

	float2 diffuseUv = uv;

#	if defined(SPARKLE)
	diffuseUv = ProjectedUVParams2.yy * input.TexCoord0.zw;
#	endif  // SPARKLE

#	if defined(LANDSCAPE)
	// Normalise blend weights
	float totalWeight = input.LandBlendWeights1.x + input.LandBlendWeights1.y + input.LandBlendWeights1.z +
	                    input.LandBlendWeights1.w + input.LandBlendWeights2.x + input.LandBlendWeights2.y;
	if (landscapeSeams) {
		totalWeight += dot(LandscapeSeams::ExtraWeights, 1.0);
		if (totalWeight > 0.0)
			LandscapeSeams::ExtraWeights /= totalWeight;
	}
	if (totalWeight > 0.0) {
		input.LandBlendWeights1 /= totalWeight;
		input.LandBlendWeights2.xy /= totalWeight;
	}
#		if defined(EM_TERRAIN_BORROWED_LAYERS)
	// The borrowed layers' weights ride in zw, as in the bakes.
	input.LandBlendWeights2.zw = LandscapeSeams::ExtraWeights;
#		endif
	float3 blendedRGB = 0;
	float blendedAlpha = 0;
	float3 blendedNormalRGB = 0;
	float blendedNormalAlpha = 0;

#		if defined(TRUE_PBR)
	float4 blendedRMAOS = 0;
#		endif

#		if defined(EMAT)
	if (LANDSCAPE_PARALLAX_ENABLED) {
		float terrainMaxTexDim = 0.0;
		ExtendedMaterials::InitializeTerrainMipLevels(uv, mipLevels, terrainMaxTexDim);
		ExtendedMaterials::InitTerrainParallax(input, uv, displacementParams[0].HeightScale);

		displacementParams[1] = displacementParams[0];
		displacementParams[2] = displacementParams[0];
		displacementParams[3] = displacementParams[0];
		displacementParams[4] = displacementParams[0];
		displacementParams[5] = displacementParams[0];
#			if defined(EM_TERRAIN_BORROWED_LAYERS)
		displacementParams[6] = displacementParams[0];
		displacementParams[7] = displacementParams[0];
#			endif
#			if defined(TRUE_PBR)
		displacementParams[0].HeightScale *= PBRParams1.y;
		displacementParams[1].HeightScale *= LandscapeTexture2PBRParams.y;
		displacementParams[2].HeightScale *= LandscapeTexture3PBRParams.y;
		displacementParams[3].HeightScale *= LandscapeTexture4PBRParams.y;
		displacementParams[4].HeightScale *= LandscapeTexture5PBRParams.y;
		displacementParams[5].HeightScale *= LandscapeTexture6PBRParams.y;
#				if defined(EM_TERRAIN_BORROWED_LAYERS)
		if (landscapeSeams) {
			displacementParams[6].HeightScale *= LandscapeSeams::Data.PBRParams[0].y;
			displacementParams[7].HeightScale *= LandscapeSeams::Data.PBRParams[1].y;
		}
#				endif
#			endif

		float weights[EM_TERRAIN_LAYERS];
		weights[0] = input.LandBlendWeights1.x;
		weights[1] = input.LandBlendWeights1.y;
		weights[2] = input.LandBlendWeights1.z;
		weights[3] = input.LandBlendWeights1.w;
		weights[4] = input.LandBlendWeights2.x;
		weights[5] = input.LandBlendWeights2.y;
#			if defined(EM_TERRAIN_BORROWED_LAYERS)
		weights[6] = input.LandBlendWeights2.z;
		weights[7] = input.LandBlendWeights2.w;
#			endif

		const bool doTerrainPom = ExtendedMaterials::TerrainHasAnyDisplacement() &&
		                          ExtendedMaterials::TerrainMaxWeightedHeightScale(input, displacementParams) > 0.01;
		[branch] if (doTerrainPom)
		{
			uv = ExtendedMaterials::GetParallaxCoords(input, viewPosition.z, uv, mipLevels, viewDirection, tbnTr, screenNoise, displacementParams, sharedOffset, parallaxSurfaceHeight, weights);
		}
#			if !defined(EM_TERRAIN_VT_LAND)  // the virtual texture bakes the height blend per page
		else if (SharedData::extendedMaterialSettings.EnableHeightBlending && viewPosition.z < 2048.0)
		{
			// Fades out over the same range as the parallax path's height blend (GetParallaxCoords).
			const float nearBlendToFar = smoothstep(1024.0 * 1024.0, 2048.0 * 2048.0, viewPosition.z * viewPosition.z);
			float unusedHeight;
			unusedHeight = ExtendedMaterials::GetTerrainHeight(screenNoise, input, uv, mipLevels, displacementParams, sqrt(saturate(1.0 - nearBlendToFar)), input.LandBlendWeights1, input.LandBlendWeights2.EM_TERRAIN_WEIGHTS2_SWIZZLE, sharedOffset, weights);
		}
#			endif

		if (SharedData::extendedMaterialSettings.EnableHeightBlending) {
			input.LandBlendWeights1.x = weights[0];
			input.LandBlendWeights1.y = weights[1];
			input.LandBlendWeights1.z = weights[2];
			input.LandBlendWeights1.w = weights[3];
			input.LandBlendWeights2.x = weights[4];
			input.LandBlendWeights2.y = weights[5];
			// Height blending covers only the engine layers; scale them back to their share beside the borrowed ones.
			const float engineWeight = dot(input.LandBlendWeights1, 1.0) + input.LandBlendWeights2.x + input.LandBlendWeights2.y;
			if (landscapeSeams && engineWeight > 0.0) {
				const float engineScale = saturate(1.0 - dot(LandscapeSeams::ExtraWeights, 1.0)) / engineWeight;
				input.LandBlendWeights1 *= engineScale;
				input.LandBlendWeights2.xy *= engineScale;
			}
		}
		hasTerrainParallaxShadow =
			viewPosition.z < ExtendedMaterials::ParallaxCheapDistance &&
			ExtendedMaterials::TerrainHasAnyDisplacement() &&
			ExtendedMaterials::TerrainMaxWeightedHeightScale(input, displacementParams) > 0.01;
	}
#		endif  // EMAT
#	endif      // LANDSCAPE

#	if defined(WETNESS_EFFECTS)
	float2 wetnessParallaxOffset = 0.0;
#		if defined(EMAT)
#			if defined(TRUE_PBR) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
		parallaxSurfaceHeight.y = 0.0;
#			endif
	wetnessParallaxOffset = WetnessEffects::GetParallaxSampleOffset(uv - uvOriginal, uvOriginal_ddx, uvOriginal_ddy, parallaxSurfaceHeight.y);
#		endif
	const bool wetnessSkinned = (Permutation::VertexShaderDescriptor & Permutation::LightingFlags::Skinned) != 0;
#		if !defined(MODELSPACENORMALS) && !defined(WALL_RAIN_FIRST)
	WetnessEffects::WallRainState wetnessRainFlow = EvaluateWallRain(input, vertexNormal, inWorld, nearFactor, wetnessParallaxOffset);
#		endif
#	endif

#	if defined(SPARKLE)
	diffuseUv = ProjectedUVParams2.yy * (input.TexCoord0.zw + (uv - uvOriginal));
#	else
	diffuseUv = uv;
#	endif  // SPARKLE

	float4 baseColor = 0;
	float4 normal = 0;
	float glossiness = 0;
#	if defined(CS_HAIR_SHADING)
	// A marked hair normal map (HairSpecular::NormalFlowMarker) holds the normal xy in RG and the flow xy in BA.
	const bool hairNormalFlow = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::HairNormalFlow) != 0;
	float2 packedHairFlow = 0;
#	endif
#	if defined(CS_SKIN)
	SharedData::SkinData skinData = Skin::GetSkinData();
#		if defined(CS_SKIN_SHADING)
	const bool skinEnabled = skinData.skinParams.w > 0.0f;
#		else
	const bool skinEnabled = SharedData::skinData.skinParams.w > 0.0f;
#		endif
#		if defined(CS_SKIN_SHADING)
	float skinRoughness = 1;
	float skinSpecular = 1;
	float skinFuzzMask = 1;
	float skinWetMask = 1;
	float skinAO = 1;
#		endif
#	endif

	float4 rawRMAOS = 0;

	float4 glintParameters = 0;

#	if defined(LANDSCAPE)
#		if defined(EM_TERRAIN_VT_LAND)
	// The layers are blended once per page (TerrainVTBakePS) and sampled here at the displaced point. The
	// footprint is that of the undisplaced position, which shares the pixel's derivatives.
	const float2 vtDX = ddx(input.WorldPosition.xy);
	const float2 vtDY = ddy(input.WorldPosition.xy);
	float2 vtWorld = input.WorldPosition.xy + FrameBuffer::CameraPosAdjust.xy;
	[branch] if (LANDSCAPE_PARALLAX_ENABLED && ExtendedMaterials::terrainParallax.valid)
	{
		vtWorld = ExtendedMaterials::TerrainParallaxWorld(uv);
	}
	TerrainVT::Result vt = TerrainVT::Sample(vtWorld, vtDX, vtDY);
#			if defined(EM_TERRAIN_VT_DIRECT)
	// Nothing resident yet: the texel a page would hold here. The whole quad takes the branch, for the samples' gradients.
	[branch] if (Math::QuadAnyTrue(!vt.hit))
	{
		const VTBakeOutput direct = LandscapePageTexel(input, uv, landscapeSeams);
		if (!vt.hit) {
			vt.hit = true;
			vt.albedo = direct.Albedo;
			vt.normalGloss = direct.Normal;
			vt.rmaos = direct.Rmaos;
		}
	}
#			endif
	// Nothing resident without the direct blend: neutral grey with the vertex normal; vertex colour applies below as always.
	blendedRGB = TerrainVT::DecodeAlbedo(vt.hit ? vt.albedo.rgb + (1.0 - vt.albedo.a) * 0.5 : 0.5);
	// A baked texel already carries the vertex tint (TerrainVTBakePS): keep only its brightness, the vertex AO.
	if (vt.hit && vt.albedo.a > 0.5)
		input.Color.rgb = max(max(input.Color.r, input.Color.g), input.Color.b);
	blendedAlpha = 1.0;
	const float4 vtNormal = vt.hit ? vt.normalGloss : float4(0.5, 0.5, 0.5, 0.0);
	const float2 vtNormalXY = vtNormal.xy * 2.0 - 1.0;
	blendedNormalRGB = float3(vtNormal.xy, sqrt(saturate(1.0 - dot(vtNormalXY, vtNormalXY))) * 0.5 + 0.5);
	blendedNormalAlpha = vtNormal.w;
#			if defined(TRUE_PBR)
	blendedRMAOS = vt.hit ? vt.rmaos : float4(1.0, 0.0, 1.0, 0.04);
#				if defined(GLINT)
	glintParameters = BlendLandscapeGlint(input, landscapeSeams);
#				endif
#			endif
#		else
	{
		const LandscapeBlend landBlend = BlendLandscapeLayers(input, uv, landscapeSeams LANDSCAPE_OFFSET_ARG);
		blendedRGB = landBlend.rgb;
		blendedAlpha = landBlend.alpha;
		blendedNormalRGB = landBlend.normalRGB;
		blendedNormalAlpha = landBlend.normalAlpha;
#			if defined(TRUE_PBR)
		blendedRMAOS = landBlend.rmaos;
		glintParameters = landBlend.glint;
#			endif
	}
#		endif

	float4 sampledBaseColor = float4(blendedRGB, blendedAlpha);
	baseColor = float4(Color::Albedo(blendedRGB), blendedAlpha);
	normal = float4(blendedNormalRGB, blendedNormalAlpha);
#		if defined(TRUE_PBR)
	rawRMAOS = blendedRMAOS;
#		endif
#	else  // Non-landscape code
#		if defined(LODLANDSCAPE)
#			if defined(WORLD_MAP)
	const bool drawsLodTextures = false;
#			elif defined(EM_LOD_TERRAIN)
	const bool drawsLodTextures = !SharedData::extendedMaterialSettings.ExtendTerrainIntoLod;
#			else
	const bool drawsLodTextures = true;
#			endif
#		endif
	float4 sampledBaseColor;
	MESH_TV_SAMPLE_BIAS(sampledBaseColor, TexColorSampler, SampColorSampler, diffuseUv);
#		if defined(ENABLE_LL) && defined(FACEGEN)
	sampledBaseColor.rgb = GetFacegenBaseColor(sampledBaseColor.rgb, uv);
#		elif defined(ENABLE_LL) && defined(FACEGEN_RGB_TINT)
	sampledBaseColor.rgb = GetFacegenRGBTintBaseColor(sampledBaseColor.rgb, uv);
#		endif
#		if defined(LODLANDNOISE) && defined(ENABLE_LL)
	// Multiplied before the decode: on linear colour the same factor would darken far less. The LOD textures drawn
	// instead of extended terrain take it after the decode, as loaded land's fade to them does (LOD_LAND_BLEND).
	const float preDecodeNoise = drawsLodTextures ? 1.0 : GetLodLandNoiseMultiplier(sampledBaseColor.rgb, uv);
	baseColor = ColorManagement::DiffuseToWorking(float4(sampledBaseColor.rgb * preDecodeNoise, sampledBaseColor.a));
#		else
	baseColor = Permutation::BaseTextureIsWorking ? sampledBaseColor : ColorManagement::DiffuseToWorking(sampledBaseColor, PBRTextures);
#		endif
	baseColor.rgb = Color::Albedo(baseColor.rgb);
	float4 normalColor;
	MESH_TV_SAMPLE_BIAS(normalColor, TexNormalSampler, SampNormalSampler, uv);
#		if (defined(TRUE_PBR) || defined(CS_SKIN_SHADING)) && !defined(MODELSPACENORMALS)
	normalColor.xyz = Math::ReconstructTwoChannelNormal(normalColor.xyz);
#		endif
#		if defined(CS_HAIR_SHADING)
	if (hairNormalFlow) {
		packedHairFlow = normalColor.zw;
		normalColor.xyz = Math::ReconstructTwoChannelNormal(float3(normalColor.xy, 0.0f));
		normalColor.w = 0.0f;  // A holds flow y, not a specular or reflection mask
	}
#		endif
	normal = normalColor;
#		if defined(TRUE_PBR)
	MESH_TV_SAMPLE_BIAS(rawRMAOS, TexRMAOSSampler, SampRMAOSSampler, diffuseUv);
	rawRMAOS *= float4(PBRParams1.x, 1, 1, PBRParams1.z);
	if ((PBRFlags & PBR::Flags::Glint) != 0) {
		glintParameters = MultiLayerParallaxData;
	}
#		endif
#	endif

#	if defined(LOD_BLENDING)
#		if defined(LODOBJECTS) || defined(LODOBJECTSHD)
	baseColor.xyz = pow(abs(baseColor.xyz), SharedData::lodBlendingSettings.LODObjectGamma) * SharedData::lodBlendingSettings.LODObjectBrightness;
#		elif defined(LODLANDSCAPE)
#			if defined(TERRAIN_VARIATION) && !defined(WORLD_MAP)
	if (drawsLodTextures) {
		float4 sampledLodColor;
		const float4 lodStochasticColor = StochasticSampleLOD(screenNoise, TexColorSampler, SampColorSampler, uv, sampledLodColor);
		sampledBaseColor = sampledLodColor;
		baseColor.xyz = Color::Albedo(lodStochasticColor.rgb);
	}
#			endif
	baseColor.xyz = pow(abs(baseColor.xyz), SharedData::lodBlendingSettings.LODTerrainGamma) * SharedData::lodBlendingSettings.LODTerrainBrightness;
#		endif
#	endif  // LOD_BLENDING

#	if defined(CS_SKIN_SHADING)
	float4 skinsk = 0;
	float4 skinExtra = 1;
	float4 skinWetnessSample = 0;
	bool hasSkinExtra = Skin::skinMaterialFlags.x > 0.5f;
	bool hasSkinWetness = Skin::skinMaterialFlags.y > 0.5f;
	if (skinEnabled && Skin::skinMaterialFlags.w > 0.5f) {
		skinsk = TexRimSoftLightWorldMapOverlaySampler.Sample(SampRimSoftLightWorldMapOverlaySampler, uv);
	}
	float4 skinWetnessNormal = float4(0.5f, 0.5f, 1.f, 1.f);

	if (hasSkinExtra && skinEnabled) {
		skinExtra = TexSkinExtraSampler.Sample(SampColorSampler, uv);
		skinRoughness = skinExtra.x;
		skinFuzzMask = skinExtra.y;
		skinAO = skinExtra.z;
		skinSpecular = skinExtra.w;
	}
	if (hasSkinWetness && skinEnabled) {
		skinWetnessSample = TexSkinWetnessSampler.Sample(SampColorSampler, uv);
		skinWetnessNormal.xyz = skinWetnessSample.xyz;
		skinWetMask = saturate(skinWetnessSample.w);
	} else {
		skinWetMask = 1.0;
	}
#	endif

#	if defined(MODELSPACENORMALS)
#		if defined(LODLANDNOISE)
	normal.xyz = normal.xzy - 0.5.xxx;
#			if defined(ENABLE_LL)
	if (drawsLodTextures)
		baseColor.xyz *= GetLodLandNoiseMultiplier(sampledBaseColor.xyz, uv);
#			else
	baseColor.xyz *= GetLodLandNoiseMultiplier(baseColor.xyz, uv);
#			endif
	normal.xyz *= 2;
	normal.w = 1;
	glossiness = 0;
#		elif defined(LODLANDSCAPE)
	normal.xyz = 2.0.xxx * (-0.5.xxx + normal.xzy);
	normal.w = 1;
	glossiness = 0;
#		else
	normal.xyz = normal.xzy * 2.0.xxx + -1.0.xxx;
	normal.w = 1;
	glossiness = TexSpecularSampler.Sample(SampSpecularSampler, uv).x;
#		endif  // LODLANDNOISE
#	else
	normal.xyz = TransformNormal(normal.xyz);
	glossiness = normal.w;
#	endif  // MODELSPACENORMALS

#	if defined(EM_PAGE_PBR)
	// RMAOS of a page baked from TruePBR land, and its share of this pixel. LOD land also shades its specular as PBR from it.
	float4 pagePbrRmaos = 0;
	float pagePbrWeight = 0;
#	endif
#	if defined(EM_LOD_TERRAIN)
	[branch] if (SharedData::extendedMaterialSettings.ExtendTerrainIntoLod)
	{
		// Pages baked from the real landscape layers replace the LOD diffuse where resident.
		// The page albedo is premultiplied by its coverage, which is 0 where no layers were baked.
		const TerrainVT::Result lodTerrain = TerrainVT::Sample(input.WorldPosition.xy + FrameBuffer::CameraPosAdjust.xy, ddx(input.WorldPosition.xy), ddy(input.WorldPosition.xy));
		const float coverage = lodTerrain.hit ? lodTerrain.albedo.a : 0.0;
#		if defined(LODLANDNOISE)
		// Far away the layers' own detail averages out, so the noise stands in for it.
		const float pageNoise = SharedData::extendedMaterialSettings.EnableExtendedTerrainLodNoise ? GetLodLandPageNoiseMultiplier(sampledBaseColor.rgb, uv, input.WorldPosition.xy) : 1.0;
#		else
		const float pageNoise = 1.0;
#		endif
		if (coverage > 0.0) {
			baseColor.rgb = lerp(baseColor.rgb, Color::Albedo(TerrainVT::DecodeAlbedo(lodTerrain.albedo.rgb / coverage * pageNoise)), coverage);
			// The page albedo carries the land's vertex tint; the LOD mesh's own vertex colour would darken it twice.
			input.Color.rgb = lerp(input.Color.rgb, 1.0, coverage);
			// The page normal is tangent space on loaded land's basis (tangent +x, bitangent +y), here
			// rebuilt around the LOD land's model-space normal.
			const float3 lodNormal = normalize(normal.xyz);
			const float3 tangent = normalize(float3(1.0, 0.0, 0.0) - lodNormal * lodNormal.x);
			const float3 bitangent = cross(lodNormal, tangent);
			const float2 detailXY = lodTerrain.normalGloss.xy * 2.0 - 1.0;
			const float3 detail = tangent * detailXY.x + bitangent * detailXY.y + lodNormal * sqrt(saturate(1.0 - dot(detailXY, detailXY)));
			normal.xyz = lerp(normal.xyz, normalize(detail) * length(normal.xyz), coverage);
#		if !defined(TRUE_PBR)
			// Specular as loaded land.
			float pageShininess, pageGloss;
			TerrainVT::LegacySpecular(lodTerrain, pageShininess, pageGloss);
			shininess = lerp(shininess, pageShininess, coverage);
			glossiness = lerp(glossiness, pageGloss, coverage);
			// A legacy page stores its specular power in normalGloss.z; a TruePBR page leaves it 0 (TerrainVT::PbrShare).
			pagePbrRmaos = lodTerrain.rmaos;
			pagePbrWeight = TerrainVT::PbrShare(lodTerrain.normalGloss.z) * coverage;
#		endif
		}
	}
#	endif

#	if defined(WORLD_MAP)
	normal.xyz = GetWorldMapNormal(input, normal.xyz, sampledBaseColor.xyz);
#	endif  // WORLD_MAP

#	if defined(EMAT_ENVMAP)
	complexMaterial = complexMaterial && complexMaterialColor.y > (4.0 / 255.0);
	shininess = lerp(shininess, shininess * complexMaterialColor.y, complexMaterial);
	if (complexMaterial) {
		complexSpecular = lerp(1.0, baseColor.xyz, complexMaterialColor.z);
		baseColor.xyz = lerp(baseColor.xyz, 0.0, complexMaterialColor.z);
	}
#	endif  // defined (EMAT) && defined(ENVMAP)

#	if defined(FACEGEN) && !defined(ENABLE_LL)
	baseColor.xyz = GetFacegenBaseColor(baseColor.xyz, uv);
#	elif defined(FACEGEN_RGB_TINT) && !defined(ENABLE_LL)
	baseColor.xyz = GetFacegenRGBTintBaseColor(baseColor.xyz, uv);
#	endif  // FACEGEN

#	if defined(CS_SKIN_SHADING)
	if (skinEnabled) {
		baseColor.xyz = baseColor.xyz * skinData.skinParams2.w;
	}
#	endif  // CS_SKIN

#	if defined(CS_HAIR_SHADING)
	// Vertex RGB is an ordinary colour over the NPC hair colour; black marks an accessory that takes neither.
	const float hairTintWeight = Hair::GetTintWeight(input.Color.xyz);
	const float3 hairTint = ColorManagement::SRGBToWorking(lerp(1, TintColor.xyz, hairTintWeight));
	const float3 hairVertexColor = ColorManagement::SRGBToWorking(lerp(1, input.Color.xyz, hairTintWeight));

	if (SharedData::hairSpecularSettings.Enabled) {
		// Before the mode step, so the vertex colour gets the same Marschner compensation as the texture and tint.
		baseColor.xyz *= hairTint * hairVertexColor;
		baseColor.xyz = Hair::GetHairBaseColor(baseColor.xyz);
	}

	float3 sampledHairFlow = 0;
	bool useHairFlowMap = false;
	if (hairNormalFlow) {
		sampledHairFlow = float3(packedHairFlow * 2.0f - 1.0f, 0.0f);
		useHairFlowMap = true;
	} else if (HasBackLighting() && SharedData::hairSpecularSettings.Enabled) {
		// Without the marker, a back light texture larger than 32 px with nonzero RG is read as the flow map.
		uint2 hairFlowDimensions = uint2(0, 0);
		sampledHairFlow = float3(TexBackLightSampler.Sample(SampBackLightSampler, uv).xy, 0.5f);
		TexBackLightSampler.GetDimensions(hairFlowDimensions.x, hairFlowDimensions.y);
		useHairFlowMap = (sampledHairFlow.x > 0.0 || sampledHairFlow.y > 0.0) && hairFlowDimensions.x > 32 && hairFlowDimensions.y > 32;
		sampledHairFlow = useHairFlowMap ? sampledHairFlow * 2.0f - 1.0f : float3(0.5f, 0.5f, 0.5f);
	}
#	endif

#	if defined(LOD_LAND_BLEND)
	// Loaded land fades to the LOD diffuse over the outer ring, shaded as LOD terrain shades it.
	const float2 lodLandUV = input.TexCoord0.zw;
	float4 sampledLodLandColor;
#		if defined(TERRAIN_VARIATION)
	float3 lodLandColor = StochasticSampleLOD(screenNoise, TexLandLodBlend1Sampler, SampLandLodBlend1Sampler, lodLandUV, sampledLodLandColor).rgb;
#		else
	sampledLodLandColor = TexLandLodBlend1Sampler.Sample(SampLandLodBlend1Sampler, lodLandUV);
	float3 lodLandColor = ColorManagement::DiffuseToWorking(sampledLodLandColor).rgb;
#		endif
	lodLandColor = Color::LambertAlbedo(lodLandColor);
#		if defined(LOD_BLENDING)
	lodLandColor = pow(abs(lodLandColor), SharedData::lodBlendingSettings.LODTerrainGamma) * SharedData::lodBlendingSettings.LODTerrainBrightness;
#		endif
#		if defined(ENABLE_LL)
	const float lodLandParameter = GetLodLandBlendParameter(sampledLodLandColor.rgb);
#		else
	const float lodLandParameter = GetLodLandBlendParameter(lodLandColor);
#		endif
	lodLandColor *= GetLodLandBlendMultiplier(lodLandParameter, TexLandLodBlend2Sampler.Sample(SampLandLodBlend2Sampler, lodLandUV * 3.0).x);
	const float lodLandBlendFactor = input.LandBlendWeights2.w;
	normal.xyz = lerp(normal.xyz, float3(0, 0, 1), lodLandBlendFactor);
#		if !defined(TRUE_PBR)
	baseColor.xyz = lerp(baseColor.xyz, lodLandColor, lodLandBlendFactor);
	glossiness = lerp(glossiness, 0, lodLandBlendFactor);
#		endif
#	endif  // LOD_LAND_BLEND

#	if defined(DO_ALPHA_TEST) && !defined(SPARKLE) && !defined(LANDSCAPE)
	float alpha = baseColor.w;
#		if defined(EMAT) && !defined(LANDSCAPE)
#			if defined(PARALLAX)
	alpha = TexColorSampler.SampleBias(SampColorSampler, uvOriginal, SharedData::MipBias).w;
#			elif defined(TRUE_PBR)
	[branch] if (PBRParallax)
	{
		alpha = TexColorSampler.SampleBias(SampColorSampler, uvOriginal, SharedData::MipBias).w;
	}
#			endif
#		endif
	alpha = TestedAlpha(alpha, input.Position.xy, input.Color.w);
#	endif

	float4 backLightColor = 0.0;
	float4 rimSoftLightColor = 0.0;
#	if !defined(LANDSCAPE)
	[branch] if (HasBackLighting())
	{
		backLightColor = LIGHTING_SAMPLE(TexBackLightSampler, SampBackLightSampler, uv);
#		if defined(CS_HAIR_SHADING)
		// The back light texture was the flow map; a marked mesh takes flow from its normal map instead.
		if (useHairFlowMap && !hairNormalFlow) {
			backLightColor = 0.0f;
		}
#		endif
	}

	[branch] if (HasRimLighting() || HasSoftLighting())
	{
		rimSoftLightColor = LIGHTING_SAMPLE(TexRimSoftLightWorldMapOverlaySampler, SampRimSoftLightWorldMapOverlaySampler, uv);
	}
#	endif

#	if defined(DCLF_POINT_LIGHTS)
	// Picked from the frame's table by the draw's shadow mask and bound (Common/DCLFPointLights.hlsli).
	const DCLFPointLightSelection dclfPointLights = DCLFSelectPointLights(DCLFShadowLightMask(), DCLFPlacements[DCLFObjectIndex].Bound);
	uint numLights = dclfPointLights.Count;
	uint numShadowLights = dclfPointLights.ShadowCount;
#	elif defined(LIGHTING_ORG)
	uint numLights = min(7, uint(NumLightNumShadowLight.x));
	uint numShadowLights = min(4, uint(NumLightNumShadowLight.y));
#	else
	// Light Limit Fix's lists have them, and a LOD object has none.
	const uint numShadowLights = 0;
#	endif

#	if defined(MODELSPACENORMALS) && !defined(SKINNED)
	float3 worldNormal = normal.xyz;
	float3x3 tbnTr = ReconstructTBN(input.WorldPosition.xyz, worldNormal, screenUV);
#	else
	float3 worldNormal = normalize(mul(tbn, normal.xyz));
#		if defined(TREE_ANIM) && !defined(TRUE_PBR)
	float3 viewNormal = normalize(FrameBuffer::WorldToView(worldNormal, false));
	viewNormal = float3(viewNormal.xy, -abs(viewNormal.z));
	worldNormal = normalize(FrameBuffer::ViewToWorld(viewNormal, false));
#		endif

#		if defined(SPARKLE)
	float3 projectedNormal = normalize(mul(tbn, float3(ProjectedUVParams2.xx * normal.xy, normal.z)));
#		endif  // SPARKLE
#	endif      // defined (MODELSPACENORMALS) && !defined (SKINNED)

#	if defined(CS_SKIN_SHADING)
#		if defined(WETNESS_EFFECTS)
	float3 skinWetNormal = worldNormal.xyz;
	float skinWetness = 0.0f;
#		endif
	[branch] if (skinEnabled)
	{
#		if defined(WETNESS_EFFECTS)
#			if defined(FACEGEN)
		float2 wetUV = uv;
#			else
		float2 wetUV = uv * skinData.skinDetailParams.y;
#			endif
		float2 dynamicWet = Skin::GetWetness(input.WorldPosition.z + SharedData::GetWorldEyePosition().z, worldNormal.xyz);
		skinWetness = Skin::PerlinNoise(wetUV, skinData.wetParams.x, skinData.wetParams.y, skinData.wetParams.z, clamp(dynamicWet.x + dynamicWet.y + skinData.skinParams2.y, 0.f, 2.f)) * skinWetMask * skinData.physicalParams.w;
		float3 heightWetNormal = CalculateNormalFromHeight(skinWetness, skinData.wetParams.w * 0.0005, uv);
#		endif
		float2 detailUV = uv * skinData.skinDetailParams.x;
#		if defined(MODELSPACENORMALS)
		const float3x3 tbnTr = Skin::SurfaceBasis(input.WorldPosition.xyz, worldNormal, uv);
		const float3x3 tbn = transpose(tbnTr);
		const float3 tangentNormal = mul(tbnTr, worldNormal.xyz);
#		else
		const float3 tangentNormal = normal.xyz;
#		endif  // MODELSPACENORMALS
		float3 combinedTangentNormal = tangentNormal;
		if (skinData.skinDetailParams.w > 0.0f) {
			float3 detailNormal = Skin::TexSkinDetailNormal.SampleBias(Skin::DetailSampler, detailUV, SharedData::MipBias).rgb * 2.0f - 1.0f;
			bool normalOnly = Skin::skinMaterialFlags.z > 0.5f;
			if (normalOnly)
				detailNormal.z = sqrt(saturate(1.0f - dot(detailNormal.xy, detailNormal.xy)));
			float detailMask = normalOnly ? 1.0f : saturate(Skin::TexSkinDetailNormal.SampleBias(SampNormalSampler, uv, SharedData::MipBias).a);
			float detailWeight = skinData.skinDetailParams.z * detailMask;
			if (detailWeight != 0.0f) {
				detailNormal = normalize(float3(detailNormal.xy * detailWeight, max(detailNormal.z, 1e-4f)));
				combinedTangentNormal = normalize(ReorientNormal(tangentNormal, detailNormal));
				worldNormal.xyz = normalize(mul(tbn, combinedTangentNormal));
			}
		}
#		if defined(WETNESS_EFFECTS)
		if (skinWetness > 0.0f) {
			float3 wetNormal = heightWetNormal;
			if (hasSkinWetness) {
				float3 wetMaskNormal = (skinWetnessNormal.xyz * 2.0 - 1.0);
				wetNormal = ReorientNormal(wetMaskNormal, wetNormal);
			}
			if (skinData.skinParams2.y > 1.0f) {
				wetNormal = lerp(wetNormal, tangentNormal, saturate(skinData.skinParams2.y - 1.0f));
			}
			float3 combinedWetNormal = normalize(ReorientNormal(combinedTangentNormal, wetNormal));
			skinWetNormal = normalize(lerp(worldNormal.xyz, mul(tbn, combinedWetNormal), saturate(skinWetness)));
		}
#		endif
	}
#	endif  // CS_SKIN

	float2 baseShadowUV = 1.0.xx;
	float4 shadowColor = 1.0;
	if ((PixelDescriptor() & Permutation::LightingFlags::DefShadow) && ((PixelDescriptor() & Permutation::LightingFlags::ShadowDir) || inWorld) || numShadowLights > 0) {
		baseShadowUV = input.Position.xy;
		float2 adjustedShadowUV = baseShadowUV * VPOSOffset.xy + VPOSOffset.zw;
		float2 shadowUV = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(adjustedShadowUV);
		shadowColor = LIGHTING_SAMPLE_SCREEN(TexShadowMaskSampler, SampShadowMaskSampler, shadowUV);
	}

#	if !defined(DEFERRED) && defined(VOLUMETRIC_SHADOWS)
	// The shadow mask is made for the depth buffer's surface. A blended draw that takes it (Assume_Shadowmask, as hair has) may lie well in
	// front of that: there the shadow is looked up at the fragment itself.
	[branch] if (inWorld && !inReflection && ShadowSampling::HasDirectionalShadows() &&
				 (PixelDescriptor() & Permutation::LightingFlags::DefShadow) && (PixelDescriptor() & Permutation::LightingFlags::ShadowDir))
	{
		// Hair lies a few units off the scalp the mask was made for; a surface further behind is another object.
		static const float kMaskSurfaceTolerance = 16.0;
		if (SharedData::GetScreenDepth(screenUV) - viewPosition.z > kMaskSurfaceTolerance) {
			float fragmentShadow;
			ShadowSampling::GetLightingShadow(input.WorldPosition.xyz, fragmentShadow);
			shadowColor.x = fragmentShadow;
		}
	}
#	endif

	float projectedMaterialWeight = 0;

#	if defined(PBR_MATO)
	ProjectedLayer projection = (ProjectedLayer)0;
	projection.normal = worldNormal;
	float3 baseWorldNormal = worldNormal;

	// Terrain replaces part of the base layer; the projection keeps the mesh tint and vertex AO.
	const float3 projectedVertexColor = input.Color.rgb;
#	endif

	float projWeight = 0;

#	if defined(PROJECTED_UV)
#		if defined(PROJECTED_MLP)
	// Project onto the combined surface so the inner layer cannot show through full MATO coverage.
	baseColor.xyz = BlendMultilayerParallax(baseColor, uv, normalColor.xyz, viewDirection, tbn, dot(worldNormal, viewDirection));
#		endif
	float3 projWorldPos = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
	float3 triFaceNormal = normalize(-cross(ddx(input.WorldPosition.xyz), ddy(input.WorldPosition.xyz)));
	float3 triWeights = Triplanar::GetWeights(tbnTr[2], triFaceNormal);
#		if defined(DCLF_BINDLESS)
	float projNoise = (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::CharacterLight) ?
	                      Triplanar::Sample(DCLFCharacterLightNoise, SampCharacterLightProjNoiseSampler, projWorldPos, triWeights, ProjectedUVParams.z).x :
	                      Triplanar::Sample(TexCharacterLightProjNoiseSampler, SampCharacterLightProjNoiseSampler, projWorldPos, triWeights, ProjectedUVParams.z).x;
#		else
	float projNoise = Triplanar::Sample(TexCharacterLightProjNoiseSampler, SampCharacterLightProjNoiseSampler, projWorldPos, triWeights, ProjectedUVParams.z).x;
#		endif
	float3 texProj = normalize(input.TexProj);
#		if defined(TREE_ANIM) || defined(LODOBJECTSHD)
	float vertexAlpha = 1;
#		else
	float vertexAlpha = input.Color.w;
#		endif  // defined (TREE_ANIM) || defined (LODOBJECTSHD)
	projWeight = -ProjectedUVParams.x * projNoise + (dot(worldNormal.xyz, texProj) * vertexAlpha - ProjectedUVParams.w);
#		if defined(LODOBJECTSHD)
	projWeight += (-0.5 + input.Color.w) * 2.5;
#		endif  // LODOBJECTSHD
#		if defined(SPARKLE)
	if (projWeight < 0)
		discard;

	sampledBaseColor = Triplanar::SampleStochasticBias(TexColorSampler, SampColorSampler, projWorldPos, triWeights, ProjectedUVParams2.y, SharedData::MipBias, screenNoise);
	baseColor = Permutation::BaseTextureIsWorking ? sampledBaseColor : ColorManagement::DiffuseToWorking(sampledBaseColor, PBRTextures);
	baseColor.rgb = Color::Albedo(baseColor.rgb);
	worldNormal.xyz = projectedNormal;
#		elif !defined(FACEGEN) && !defined(PARALLAX) && (!defined(MULTI_LAYER_PARALLAX) || defined(PROJECTED_MLP))
	if (ProjectedUVParams3.w > 0.5) {
		float diffuseNormalScale = ProjectedUVParams3.x * ProjectedUVParams.z;
		float3 projBaseColor = Triplanar::SampleStochastic(TexProjDiffuseSampler, SampProjDiffuseSampler, projWorldPos, triWeights, diffuseNormalScale, screenNoise).xyz;
#			if defined(ENABLE_LL)
		bool projectedTextureIsSRGB = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::ProjectedTextureIsSRGB) != 0;
#				if defined(TRUE_PBR) || defined(PBR_MATO)
		projBaseColor = projectedTextureIsSRGB ? projBaseColor : TransferFunctions::SRGBToLinear(projBaseColor);
#				else
		projBaseColor = ColorManagement::DiffuseToWorking(projBaseColor, projectedTextureIsSRGB);
#				endif
#			endif
#			if defined(TRUE_PBR) || defined(PBR_MATO)
#				if defined(TRUE_PBR)
		float3 projectedScale = MaterialObjectRGBScale.xyz;
#				else
		float3 projectedScale = ProjectedColorScale;
#				endif
#				if defined(ENABLE_LL)
		projBaseColor *= ProjectedUVParams2.xyz * TransferFunctions::Gamma22ToLinear(max(0, projectedScale));
		projBaseColor = Color::LinearSRGBToWorking(max(0, projBaseColor));
#				else
		projBaseColor *= Color::LinearSRGBToWorking(ProjectedUVParams2.xyz);
		projBaseColor = max(0, projBaseColor.xyz * projectedScale);
#				endif
#			elif defined(ENABLE_LL)
		// Not decoded, as in the TRUE_PBR branch: vanilla's grey tint (about 0.45) taken as sRGB would leave the snow far too dark.
		projBaseColor *= Color::LinearSRGBToWorking(ProjectedUVParams2.xyz);
#			else
		projBaseColor *= ColorManagement::SRGBToWorking(ProjectedUVParams2.xyz);
#			endif

		projectedMaterialWeight = smoothstep(0, 1, 5 * (0.1 + projWeight));
#			if defined(TRUE_PBR)
		rawRMAOS.xyw = lerp(rawRMAOS.xyw, float3(ParallaxOccData.x, 0, ParallaxOccData.y), projectedMaterialWeight);
		float4 projectedGlintParameters = 0;
		if ((PBRFlags & PBR::Flags::ProjectedGlint) != 0) {
			projectedGlintParameters = SparkleParams;
		}
		glintParameters = lerp(glintParameters, projectedGlintParameters, projectedMaterialWeight);
#			endif  // TRUE_PBR
#			if defined(LOD_BLENDING) && (defined(LODOBJECTS) || defined(LODOBJECTSHD))
		projBaseColor.xyz = pow(abs(projBaseColor.xyz), SharedData::lodBlendingSettings.LODObjectSnowGamma) * SharedData::lodBlendingSettings.LODObjectSnowBrightness;
#			endif  // LOD_BLENDING

#			if defined(TRUE_PBR) || defined(PBR_MATO)
		// Vanilla materials are lit with the mesh normal, as in the original shader.
		float3 projNormal = TransformNormal(Triplanar::SampleStochastic(TexProjNormalSampler, SampProjNormalSampler, projWorldPos, triWeights, diffuseNormalScale, screenNoise).xyz);
		float detailNormalScale = ProjectedUVParams3.y * ProjectedUVParams.z;
		float3 projDetailNormal = Triplanar::SampleStochastic(TexProjDetail, SampProjDetailSampler, projWorldPos, triWeights, detailNormalScale, screenNoise).xyz;
		float3 finalProjNormal = normalize(TransformNormal(projDetailNormal) * float3(1, 1, projNormal.z) + float3(projNormal.xy, 0));
		float3 projectedWorldNormal = Triplanar::StochasticNormalToWorld(finalProjNormal, tbnTr[2], triWeights, screenNoise);
		worldNormal = normalize(lerp(worldNormal, projectedWorldNormal, projectedMaterialWeight));
#			endif

#			if defined(PBR_MATO)
		projection.normal = projectedWorldNormal;
		projection.material.BaseColor = projBaseColor;
#			else
		baseColor.xyz = lerp(baseColor.xyz, projBaseColor, projectedMaterialWeight);
#			endif
	} else {
		if (projWeight > 0) {
#			if defined(TRUE_PBR)
			baseColor.xyz = Color::Albedo(Color::LinearSRGBToWorking(ProjectedUVParams2.xyz));
#			elif defined(PBR_MATO)
			// The color-only projection uses a hard mask and the underlying normal.
			projectedMaterialWeight = 1;
			float3 tint = Color::LinearSRGBToWorking(ProjectedUVParams2.xyz * max(0, ProjectedColorScale));
			projection.material.BaseColor = Color::LinearToPBRMaterial(Color::LambertAlbedo(tint));
#			else
			baseColor.xyz = ColorManagement::SRGBToWorking(ProjectedUVParams2.xyz);
#			endif
		}
	}

#			if defined(PBR_MATO)
	projection.weight = projectedMaterialWeight;
#			endif
#		endif  // SPARKLE

#	endif  // PROJECTED_UV

#	if defined(WORLD_MAP)
	baseColor.xyz = GetWorldMapBaseColor(sampledBaseColor.xyz, baseColor.xyz, projWeight);
#	endif  // WORLD_MAP

#	if defined(DCLF_DEPTH_ONLY)
	// The Z-prepass keeps only the alpha test. The rest is left out here, not by the optimizer: DXC keeps the reads of the per-frame pixel
	// bindings alive in debug builds.
#		if defined(DO_ALPHA_TEST) && defined(SPARKLE)
	TestedAlpha(baseColor.w, input.Position.xy, input.Color.w);
#		endif
	return (PS_OUTPUT)0;
#	endif
#endif  // PSHADER

#if defined(PSHADER) && !defined(DCLF_DEPTH_ONLY)
	float3 localShadowPosition = input.WorldPosition.xyz;
#	if defined(EM_TERRAIN_VT_OBJECTS)
	// The last units above the ground (LAND heights) take the ground's material from the terrain virtual texture, so
	// the contact shows no seam; noise makes the edge wander rather than trace a contour line.
#		if defined(MODELSPACENORMALS)
	const float3 surfaceNormal = worldNormal;
#		else
	const float3 surfaceNormal = tbnTr[2];
#		endif
	// Steep faces sample the ground unfolded about the contact line: a point h above the ground reads the ground
	// h * tan(slope / 2) further in (h along the face from the contact), so the texture climbs the face unstretched.
	const float2 groundFold = -surfaceNormal.xy / (1.0 + saturate(surfaceNormal.z));
	const float3 positionDX = LIGHTING_POSITION_DDX(input), positionDY = LIGHTING_POSITION_DDY(input);
	const float2 groundDX = positionDX.xy + groundFold * positionDX.z;
	const float2 groundDY = positionDY.xy + groundFold * positionDY.z;
	// The first-person view's hands and weapon are held in front of the ground: CameraPosAdjust.w is its depth range, 0 in the other views.
	const bool keepsOutOfGround = ((DCLFObjects[DCLFObjectIndex].DCLFRecordFlags & kDCLFRecordNoGroundBlend) | (uint)(FrameBuffer::CameraPosAdjust.w > 0.0)) != 0;
	// Menu models are not placed in the world, so CameraPosAdjust gives them no absolute position to find the ground with.
	[branch] if ((inWorld || inReflection) && SharedData::terrainBlendingSettings.Enabled && !keepsOutOfGround)
	{
		const float3 absolutePosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
		float groundZ;
		float3 groundNormal;
		[branch] if (!LodTerrainHidden(absolutePosition.xy) && LodTerrainElevation(absolutePosition.xy, groundZ, groundNormal))
		{
			// A face parallel to the ground meets it along its edges, not across its area: measured by height, a full
			// band would cover a flat rock lying on the ground, so faces within ~8 degrees of the ground get a quarter of
			// it. Embedded rocks meet the ground on shallow faces (20-30 degrees), which keep the full band.
			const float band = EM_TERRAIN_OBJECT_BLEND * lerp(1.0, 0.25, smoothstep(0.95, 0.99, dot(surfaceNormal, groundNormal)));
			const float height = absolutePosition.z - groundZ;
			const float edgeNoise = Random::ValueNoise2D(absolutePosition.xy * (1.0 / 24.0)) * 0.67 + Random::ValueNoise2D(absolutePosition.xy * (1.0 / 6.0)) * 0.33;
			const float aboveGround = height - (edgeNoise - 0.5) * band;
			[branch] if (aboveGround < band)
			{
				const float2 groundPoint = absolutePosition.xy + groundFold * clamp(height, 0.0, band);
				const TerrainVT::Result ground = TerrainVT::Sample(groundPoint, groundDX, groundDY);
				// Height blend with the object's luminance against its local mean (a coarse mip) as height: bright relief
				// stands above the ground and dark crevices fill first, so high-contrast surfaces keep their shapes.
				const float localMean = Color::RGBToLuminance(LIGHTING_SAMPLE_BIAS(TexColorSampler, SampColorSampler, diffuseUv, 6.0).rgb);
				const float relief = clamp(Color::RGBToLuminance(sampledBaseColor.rgb) / max(localMean, 1e-3) - 1.0, -1.0, 1.0);
				const float blend = (1.0 - smoothstep(0.0, band, aboveGround + relief * band * 0.5)) * (ground.hit ? ground.albedo.a : 0.0);
				[branch] if (blend > 0.0)
				{
#		if defined(PBR_MATO)
					// Terrain covers both layers. Normalize its share of the base before the final projection blend.
					projection.weight *= 1.0 - blend;
					const float baseBlend = blend / max(blend, 1.0 - projection.weight);
#		else
					const float baseBlend = blend;
#		endif
					float3 groundAlbedo = Color::Albedo(TerrainVT::DecodeAlbedo(ground.albedo.rgb / ground.albedo.a));
					const float groundPbr = TerrainVT::PbrShare(ground.normalGloss.z);
					// TruePBR land is darkened by the brightness of its vertex colour (GetPBRVertexColor). Legacy land is not.
					[branch] if (groundPbr > 0.0 && !SharedData::lodBlendingSettings.DisableTerrainVertexColors)
					{
						const float3 vertexAO = ColorManagement::PBRVertexColorToLinear(LodTerrainVertexBrightness(groundPoint).xxx);
						groundAlbedo *= lerp(1.0, Color::LinearToPBRMaterial(lerp(1.0, vertexAO, SharedData::truePBRSettings.VertexAOStrength)), groundPbr);
					}
#		if defined(TRUE_PBR)
					// This shader scales all its light by PBRLightingScale, legacy land's does not.
					groundAlbedo /= lerp(Color::PBRLightingScale, 1.0, groundPbr);
#		endif
					baseColor.rgb = lerp(baseColor.rgb, groundAlbedo, baseBlend);
					// The page albedo carries the land's vertex tint in place of the object's.
					input.Color.rgb = lerp(input.Color.rgb, 1.0, baseBlend);
					// The page normal is tangent space on the land's basis (tangent +x, bitangent +y), rebuilt around the ground normal.
					const float3 groundTangent = normalize(float3(1.0, 0.0, 0.0) - groundNormal * groundNormal.x);
					const float2 detailXY = ground.normalGloss.xy * 2.0 - 1.0;
					const float3 detail = groundTangent * detailXY.x + cross(groundNormal, groundTangent) * detailXY.y + groundNormal * sqrt(saturate(1.0 - dot(detailXY, detailXY)));
					worldNormal = normalize(lerp(worldNormal, detail, blend));
#		if defined(PBR_MATO)
					baseWorldNormal = normalize(lerp(baseWorldNormal, detail, baseBlend));
#		endif
#		if defined(TRUE_PBR)
					rawRMAOS = lerp(rawRMAOS, TerrainVT::PbrRmaos(ground), blend);
#		else
					float groundShininess, groundGloss;
					TerrainVT::LegacySpecular(ground, groundShininess, groundGloss);
					shininess = lerp(shininess, groundShininess, baseBlend);
					glossiness = lerp(glossiness, groundGloss, baseBlend);
					pagePbrRmaos = ground.rmaos;
					pagePbrWeight = groundPbr * baseBlend;
#		endif
				}
			}
		}
	}
#	elif defined(DEFERRED) && !defined(LANDSCAPE) && defined(TERRAIN_BLENDING_OBJECTS)
	// Terrain Blending fades terrain over the part of an object below the terrain surface, where the scene
	// depth holds the terrain. Light that part like the terrain it fades into: bend its normal up, and take
	// local shadows at the visible surface, since terrain occludes the buried point in the shadow maps.
	[branch] if (SharedData::terrainBlendingSettings.Enabled)
	{
		const float visibleRawDepth = SharedData::DepthTexture.Load(int3(input.Position.xy, 0)).x;
		const float visibleDepth = SharedData::GetScreenDepth(visibleRawDepth);
		// Compare rasterized depths, not view z: some engine batches use a compressed viewport depth range to draw over coplanar geometry.
		const float pixelDepth = SharedData::GetScreenDepth(input.Position.z);
		// Objects read the 16-bit blended depth, so ignore differences within one of its steps.
		const float depthStep = SharedData::GetScreenDepth(visibleRawDepth + 1.0 / 65535.0) - visibleDepth;
		const float buriedDepth = max(pixelDepth - visibleDepth - depthStep, 0.0);
		[branch] if (buriedDepth > 0.0)
		{
			// A downward normal passes through zero halfway, so fall back to up there instead of normalizing it
			const float3 blendedNormal = lerp(worldNormal, float3(0, 0, 1), saturate(buriedDepth / 10.0));
			worldNormal = dot(blendedNormal, blendedNormal) > 1e-6 ? normalize(blendedNormal) : float3(0, 0, 1);
#		if defined(PBR_MATO)
			baseWorldNormal = projection.normal = worldNormal;
#		endif
			localShadowPosition *= 1.0 - buriedDepth / pixelDepth;
		}
	}
#	endif

#	if defined(MODELSPACENORMALS)
	float3 vertexNormal = worldNormal;
#		if defined(WETNESS_EFFECTS)
	WetnessEffects::WallRainState wetnessRainFlow = EvaluateWallRain(input, vertexNormal, inWorld, nearFactor, wetnessParallaxOffset);
#		endif
#	endif

#	if defined(CS_HAIR_SHADING) || defined(EYE)
	float3 screenSpaceNormal = normalize(FrameBuffer::WorldToView(worldNormal, false));
#		if defined(TRUE_PBR)
	// Lighting uses the face-oriented normal. Deferred reflections need it facing the camera.
	if (thinSurfaceNormals)
		screenSpaceNormal = normalize(FrameBuffer::WorldToView(PBR::GetThinSurfaceNormal(worldNormal, viewDirection), false));
#		endif
#	endif

#	if defined(CS_HAIR_SHADING)
	float3 Bitangent = normalize(float3(input.TBN0.y, input.TBN1.y, input.TBN2.y));
	float3 hairT = 0;
	const float3 flowDirection = mul(tbn, sampledHairFlow);
	hairT = useHairFlowMap && dot(flowDirection, flowDirection) > EPSILON_LENGTH_SQ ? normalize(flowDirection) : Bitangent;
	hairT = Hair::ReorientTangent(hairT, worldNormal);

	if (SharedData::hairSpecularSettings.Enabled) {
		if (SharedData::hairSpecularSettings.EnableTangentShift && SharedData::hairSpecularSettings.HairMode != 1) {
			float3 shiftedNormal = Hair::ShiftWorldNormal(hairT, worldNormal, 0, uv);
			screenSpaceNormal = normalize(FrameBuffer::WorldToView(shiftedNormal, false));
		}
	}
#	endif

	MaterialProperties material = (MaterialProperties)0;

	material.F0 = 0;
	material.Roughness = 1;
#	if !defined(TRUE_PBR)
	material.AO = 1;
#	endif

#	if defined(TRUE_PBR)
	material.Roughness = clamp(rawRMAOS.x, PBR::Constants::MinRoughness, PBR::Constants::MaxRoughness);
	material.ThinSurfaceSpecularWeight = 1.0f;
	if (isThinSurface) {
		material.ThinSurfaceSpecularWeight = saturate(frontFace ? LightingEffectParams.y : LightingEffectParams.z);
		material.Roughness = clamp(rawRMAOS.x * (frontFace ? 1.0f : LightingEffectParams.w), PBR::Constants::MinRoughness, PBR::Constants::MaxRoughness);
	}
	if (foliageNormals)
		material.Roughness = PBR::FilterFoliageRoughness(material.Roughness, ddx(worldNormal), ddy(worldNormal));
	material.Metallic = saturate(rawRMAOS.y);
	material.AO = rawRMAOS.z;

	// Apply vertex color to base color so PBR metals use it. On LANDSCAPE,
	// honor DisableTerrainVertexColors (as the non-PBR path does) by
	// neutralizing the source color so terrain vertex colors don't tint PBR;
	// a white source yields VertexAO == 1, i.e. no AO darkening either.
	float3 pbrVertexColorSrc = input.Color.xyz;
#		if defined(LANDSCAPE)
	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		pbrVertexColorSrc = 1;
#		endif
	float3 pbrVertexColor = GetPBRVertexColor(pbrVertexColorSrc);

	baseColor.xyz = Color::PBRMaterialToLinear(baseColor.xyz) * pbrVertexColor;
	material.F0 = lerp(rawRMAOS.w, baseColor.xyz, material.Metallic);
	baseColor.xyz = Color::LinearToPBRMaterial(baseColor.xyz);

#		if defined(GLINT)
	PBR::PrepareGlints(material, glintParameters, screenNoise, input.Position.xy, uvOriginal, uvOriginal_ddx, uvOriginal_ddy);
#		endif

	baseColor.xyz *= 1 - material.Metallic;

	material.BaseColor = baseColor.xyz;

#		if defined(MODELSPACENORMALS)
	// A filtered model space normal is not a unit vector.
	float3 coatWorldNormal = normalize(worldNormal);
#		else
	float3 coatWorldNormal = worldNormal;
#		endif

#		if !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	[branch] if ((PBRFlags & PBR::Flags::Subsurface) != 0)
	{
		material.SubsurfaceColor = PBRParams2.xyz;
		material.Thickness = PBRParams2.w;
		material.SubsurfaceBalance = LightingEffectParams.x;
		[branch] if ((PBRFlags & PBR::Flags::HasFeatureTexture0) != 0)
		{
			float4 sampledSubsurfaceProperties;
			MESH_TV_SAMPLE_BIAS(sampledSubsurfaceProperties, TexRimSoftLightWorldMapOverlaySampler, SampRimSoftLightWorldMapOverlaySampler, uv);

			material.SubsurfaceColor *= Color::Albedo(Color::LinearSRGBToWorking(sampledSubsurfaceProperties.xyz));
			material.SubsurfaceColor *= Color::LinearToPBRMaterial(pbrVertexColor);

			material.Thickness *= sampledSubsurfaceProperties.w;
		}
		else if (isThinSurface)
			material.SubsurfaceColor *= material.BaseColor;
		material.Thickness = lerp(material.Thickness, 1, projectedMaterialWeight);
	}
	else if ((PBRFlags & PBR::Flags::TwoLayer) != 0)
	{
		material.CoatColor = sampledCoatColor.xyz;
		material.CoatStrength = sampledCoatColor.w;
		material.CoatRoughness = MultiLayerParallaxData.x;
		material.CoatF0 = MultiLayerParallaxData.y;

		float2 coatUv = uv;
		[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
		{
			coatUv = uvOriginal;
		}
		[branch] if ((PBRFlags & PBR::Flags::HasFeatureTexture1) != 0)
		{
			float4 sampledCoatProperties;
			MESH_TV_SAMPLE_BIAS(sampledCoatProperties, TexBackLightSampler, SampBackLightSampler, coatUv);
			material.CoatRoughness *= sampledCoatProperties.w;
#			if defined(SKINNED) || !defined(MODELSPACENORMALS)
			[branch] if ((PBRFlags & PBR::Flags::CoatNormal) != 0)
			{
				coatWorldNormal = normalize(mul(tbn, TransformNormal(sampledCoatProperties.xyz)));
			}
#			endif
		}
		material.CoatStrength = lerp(material.CoatStrength, 0, projectedMaterialWeight);
	}

	[branch] if ((PBRFlags & PBR::Flags::Fuzz) != 0)
	{
		material.FuzzColor = Color::LinearSRGBToWorking(MultiLayerParallaxData.xyz);
		material.FuzzWeight = MultiLayerParallaxData.w;
		material.FuzzRoughness = MaterialObjectRGBScale.w;
		[branch] if ((PBRFlags & PBR::Flags::HasFeatureTexture1) != 0)
		{
			float4 sampledFuzzProperties;
			MESH_TV_SAMPLE_BIAS(sampledFuzzProperties, TexBackLightSampler, SampBackLightSampler, uv);
			material.FuzzColor *= Color::LinearSRGBToWorking(sampledFuzzProperties.xyz);
			material.FuzzWeight *= sampledFuzzProperties.w;
		}
		[branch] if ((PBRFlags & PBR::Flags::HasFuzzRoughnessTexture) != 0)
		{
			float4 sampledFuzzRoughness;
			MESH_TV_SAMPLE_BIAS(sampledFuzzRoughness, TexParallaxSampler, SampParallaxSampler, uv);
			material.FuzzRoughness = sampledFuzzRoughness.g;
		}
		material.FuzzWeight = lerp(material.FuzzWeight, 0, projectedMaterialWeight);
	}
#		endif
#	else
	material.BaseColor = baseColor.xyz;
	const bool hasSpecular = HasSpecular();
	material.Shininess = hasSpecular ? shininess : 0;
	material.Glossiness = hasSpecular ? glossiness : 0;
#		if defined(EM_LOD_TERRAIN)
	// shortcut: loaded land's specular colour is taken as white (the landscape material's); bake it if a land material differs.
	material.SpecularColor = 1.0;
	// PBR pages: GetIndirectLobeWeights runs EnvBRDF where F0 > 0, and the G-buffer gloss is 1 - roughness, so
	// image-based and deferred reflections follow the page like TruePBR land (min roughness: PBR::Constants).
	material.F0 = lerp(pagePbrRmaos.w, baseColor.xyz, pagePbrRmaos.y) * pagePbrWeight;
	material.Roughness = lerp(1.0, clamp(pagePbrRmaos.x, 0.04, 1.0), pagePbrWeight);
#		else
	material.SpecularColor = hasSpecular ? SpecularColor.xyz : 0;
#		endif
#		if defined(EM_PAGE_PBR)
	material.AO = lerp(1.0, pagePbrRmaos.z, pagePbrWeight);
#		endif
	material.rimSoftLightColor = ColorManagement::TextureToWorking(rimSoftLightColor.xyz);
	material.backLightColor = ColorManagement::TextureToWorking(backLightColor.xyz);
#	endif  // TRUE_PBR

#	if defined(CS_SKIN_SHADING)
	if (skinEnabled) {
		Skin::Lobes lobes = (Skin::Lobes)0;
		lobes.Roughness = Skin::TextureRoughness(skinData.skinParams.x, skinData.skinParams.z, material.Glossiness);
		lobes.RoughnessSecondary = skinData.skinParams.y;
		if (hasSkinExtra) {
			lobes.Roughness = skinRoughness * skinData.physicalParams.x;
			lobes.RoughnessSecondary = skinRoughness * skinData.physicalParams.y;
		}
		Skin::AddEdgeRoughness(lobes, saturate(dot(worldNormal.xyz, viewDirection)), skinData.fuzzParams.w);
		material.Roughness = lobes.Roughness;
		material.RoughnessSecondary = lobes.RoughnessSecondary;
		material.SecondarySpecIntensity = skinData.skinParams2.x;
		material.Thickness = 1.0f - saturate(skinsk.x);
		material.F0 = Skin::SpecularF0(hasSkinExtra, skinSpecular, skinData.physicalParams.z, skinData.skinParams2.z);
		material.AO = saturate(skinAO);
		material.Curvature = Skin::CalculateCurvature(worldNormal.xyz);
		material.FuzzWeight = skinData.fuzzParams.x * skinFuzzMask;
		material.FuzzRoughness = skinData.fuzzParams.y;
		material.FuzzColor = skinData.fuzzParams.zzz;
	}
#	endif  // CS_SKIN

#	if defined(SKIN)
	material.BaseColor = max(material.BaseColor, EPSILON_SKIN_ALBEDO);
#	endif

#	if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled) {
		material.Shininess = SharedData::hairSpecularSettings.HairGlossiness;
		material.F0 = Hair::HairF0();
		if (SharedData::hairSpecularSettings.HairMode == 1) {
			material.Roughness = 1;
		} else {
			material.Roughness = ShininessToRoughness(material.Shininess * 0.75);
		}
	}
#	endif

	bool dynamicCubemap = false;

#	if defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE)
	float envMask = EnvmapData.x * MaterialData.x;

#		if defined(PBR_MATO)
	float3 envNormal = baseWorldNormal;
#		else
	float3 envNormal = worldNormal;
#		endif
	float viewNormalAngle = dot(envNormal, viewDirection);
	float3 envSamplingPoint = (viewNormalAngle * 2) * envNormal - viewDirection;

	if (envMask > 0.0) {
		if (EnvmapData.y) {
			envMask *= envMaskBase;
		} else {
			envMask *= glossiness;
		}
	}

	float3 envColor = 0.0;

	if (envMask > 0.0) {
#		if defined(DYNAMIC_CUBEMAPS)
		uint2 envSize;
		TexEnvSampler.GetDimensions(envSize.x, envSize.y);

#			if defined(EMAT)
		if (envSize.x == 1 && envSize.y == 1 || complexMaterial) {
#			else
		if (envSize.x == 1 && envSize.y == 1) {
#			endif

			dynamicCubemap = true;

#			if defined(EMAT)
			if (!complexMaterial)
#			endif
			{
				// Dynamic Cubemap Creator sets this value to black, if it is anything but black it is wrong
				float3 envColorTest = TexEnvSampler.SampleLevel(SampEnvSampler, float3(0.0, 1.0, 0.0), 15).xyz;
				dynamicCubemap = all(envColorTest == 0.0);
			}

#			if defined(CREATOR)
			if (SharedData::cubemapCreatorSettings.Enabled) {
				dynamicCubemap = true;
			}
#			endif

			if (dynamicCubemap) {
				float4 envColorBase = TexEnvSampler.SampleLevel(SampEnvSampler, float3(1.0, 0.0, 0.0), 15);

				if (envColorBase.a < 1.0) {
					material.F0 = TransferFunctions::GameGammaToLinear(envColorBase.rgb);
					material.Roughness = envColorBase.a;
				} else {
					material.F0 = 1.0;
					material.Roughness = 1.0 / 8.0;
				}

#			if defined(CREATOR)
				if (SharedData::cubemapCreatorSettings.Enabled) {
					material.F0 = SharedData::cubemapCreatorSettings.CubemapColor.rgb;
					material.Roughness = SharedData::cubemapCreatorSettings.CubemapColor.a;
				}
#			endif

#			if defined(EMAT)
				float complexMaterialRoughness = 1.0 - complexMaterialColor.y;
				material.Roughness = lerp(material.Roughness, complexMaterialRoughness, complexMaterial);
				material.F0 = lerp(material.F0, complexSpecular, complexMaterial);
#			endif
			}
		}
#		endif

		if (!dynamicCubemap) {
			float3 envColorBase = TexEnvSampler.Sample(SampEnvSampler, envSamplingPoint).xyz;
#		if defined(ENABLE_LL)
			envColorBase = ColorManagement::TextureToWorking(envColorBase);
#		else
			envColorBase = TransferFunctions::GameGammaToLinear(envColorBase);
#		endif
			envColor = envColorBase.xyz * envMask;
		}
	}

#	endif  // defined (ENVMAP) || defined (MULTI_LAYER_PARALLAX) || defined(EYE)

	float porosity = 1.0;

#	if defined(SKYLIGHTING)
	float3 positionMSSkylight = input.WorldPosition.xyz;
#		if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#		endif
#		if defined(DEFERRED)
#			if defined(SKYLIGHTING_SHADOW_VIS)
	// One probe pass serves both lookups when the height clamp leaves the position unchanged.
	const bool skylightingWantsShadowVis = inWorld && UseSkylightingShadowVisibility();
	const float3 positionMSShadowVis = Skylighting::ClampToArrayHeight(positionMSSkylight);
	const bool skylightingShadowVisShared = skylightingWantsShadowVis && positionMSShadowVis.z == positionMSSkylight.z;
	sh2 skylightingSH = Skylighting::Sample(positionMSSkylight, worldNormal, skylightingShadowVisibility, skylightingShadowVisShared);
	[branch] if (skylightingWantsShadowVis && !skylightingShadowVisShared)
		Skylighting::Sample(positionMSShadowVis, worldNormal, skylightingShadowVisibility);
#			else
	sh2 skylightingSH = Skylighting::Sample(positionMSSkylight, worldNormal);
#			endif
#		else
	sh2 skylightingSH = inWorld ? Skylighting::Sample(positionMSSkylight, worldNormal
#			if defined(SKYLIGHTING_SHADOW_VIS)
									  ,
									  skylightingShadowVisibility,
									  false
#			endif
									  ) :
	                              Skylighting::UNIT_SH;
#		endif
#		if defined(SKYLIGHTING_SHADOW_VIS) && !defined(DEFERRED)
	// Height clamped so shadow visibility stays valid above the volume, unlike the diffuse SH fade
	[branch] if (inWorld && UseSkylightingShadowVisibility())
		Skylighting::Sample(Skylighting::ClampToArrayHeight(positionMSSkylight), worldNormal, skylightingShadowVisibility);
#		endif
	sh2 skylightingSpecularSH = inWorld ? Skylighting::SampleSpecular(skylightingSH, positionMSSkylight) : skylightingSH;
	float skylightingSpecularFadeOut = Skylighting::GetHorizontalFadeOutFactor(positionMSSkylight);
#	endif

	float4 waterData = SharedData::GetWaterData(input.WorldPosition.xyz);
	float waterHeight = waterData.w;

	float waterRoughnessSpecular = 1;

#	if defined(WETNESS_EFFECTS)
#		if defined(SKYLIGHTING)
	float wetnessOcclusion = inWorld ? saturate(SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1))) : 0.0;
#		else
	float wetnessOcclusion = inWorld;
#		endif
	float rainWetnessOverride = -1.0;
	float rainWetnessAdd = 0.0;

#		if defined(SKIN) || defined(HAIR)
	rainWetnessOverride = SharedData::wetnessEffectsSettings.SkinWetness * SharedData::wetnessEffectsSettings.Wetness;
#		endif

#		if defined(CS_SKIN) && !defined(SKIN)
	if (skinEnabled) {
		float2 dynamicWetness = Skin::GetWetness(input.WorldPosition.z + SharedData::GetWorldEyePosition().z, worldNormal.xyz);
#			if defined(TRUE_PBR)
		dynamicWetness.x = lerp(dynamicWetness.x, 0.0f, material.Metallic);
#			endif
		float dynamicWetnessValue = clamp(dynamicWetness.x + dynamicWetness.y, 0.f, 2.f);
#			if defined(HAIR)
		dynamicWetnessValue = min(skinData.skinParams2.y + dynamicWetnessValue, 2.0f);
#			endif
		rainWetnessAdd = min(dynamicWetnessValue, 1.f);
	}
#		endif

#		if defined(DEFERRED)
	float3 wetnessRipplePosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
#		else
	float3 wetnessRipplePosition = !FrameBuffer::FrameParams.y ? input.ModelPosition.xyz : input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
#		endif
	if (IsWetnessAttachedToModel())
		wetnessRipplePosition = input.ModelPosition.xyz;
#		if !(defined(SKIN) && defined(CS_SKIN))
	bool enableWetnessPuddleEffects = !wetnessSkinned;
#		else
	static const bool enableWetnessPuddleEffects = false;
#		endif
	static const bool enableWetnessRainFlowEffects = true;

	float3 wetnessPuddlePosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
	float3 wetnessBaseNormal = worldNormal.xyz;
#		if defined(CS_SKIN_SHADING)
	if (skinEnabled && skinWetness > 0.0f)
		wetnessBaseNormal = skinWetNormal;
#		endif
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::GetSurfaceWetnessState(input.WorldPosition.xyz, wetnessRipplePosition, wetnessPuddlePosition, wetnessBaseNormal, vertexNormal.xyz, waterHeight, wetnessOcclusion, nearFactor, rainWetnessOverride, rainWetnessAdd, enableWetnessPuddleEffects, enableWetnessRainFlowEffects, wetnessRainFlow, parallaxSurfaceHeight);

#		if defined(CS_SKIN_SHADING)
	if (skinEnabled) {
		float wetResponse = saturate(skinData.physicalParams.w * skinWetMask);
		wetnessState.glossinessAlbedo *= wetResponse;
		wetnessState.glossinessSpecular *= wetResponse;
		wetnessState.roughness = WetnessEffects::GetSurfaceWetnessRoughness(wetnessState.glossinessSpecular);
		wetnessState.normal = normalize(lerp(worldNormal.xyz, wetnessState.normal, wetResponse));
	}
	if (skinEnabled && (skinWetness > 0.0f)) {
		wetnessState.glossinessSpecular = saturate(max(wetnessState.glossinessSpecular, skinWetness));
		wetnessState.roughness = WetnessEffects::GetSurfaceWetnessRoughness(wetnessState.glossinessSpecular);
	}
#		endif

	float3 wetnessNormal = wetnessState.normal;
	waterRoughnessSpecular = wetnessState.roughness;
#	endif

	float3 dirLightColor = Color::DirectionalLight(DirLightColor.xyz);

#	if defined(WATER_EFFECTS)
	if (inWorld || inReflection)
		dirLightColor *= WaterEffects::ComputeCaustics(waterData, input.WorldPosition.xyz, input.Position.xy);
#	endif

	float dirLightAngle = dot(worldNormal.xyz, DirLightDirection.xyz);

	float3 refractedDirLightDirection = DirLightDirection;
#	if defined(TRUE_PBR) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
	{
		if (dot(DirLightDirection, coatWorldNormal) > 0)
			refractedDirLightDirection = -refract(-DirLightDirection, coatWorldNormal, eta);
	}
#	endif

	// Interior Sun mapped windows: the sun reaches a receiver only through an open pane
	// rasterized into the window entry map of its cascade.
	float windowVisibility = 1.0;
	const bool hasWindowShadows = SharedData::InInterior && SharedData::HasDirectionalShadows && WindowShadow::AnyActive();
	// One field at a time: DXC's DXIL lowering crashes copying the whole record out of the latched array.
#	if defined(WINDOW_SHADOW_RECEIVERS)
	if (hasWindowShadows) {
#		define WINDOW_SUN DirectionalShadowLights[0]
#		define WINDOW_SUN_PROJ(cascade) (cascade == 0 ? WINDOW_SUN.ShadowProj[0] : WINDOW_SUN.ShadowProj[1])
		float depth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(input.WorldPosition.xyz));
		float4 positionAbsWS = float4(input.WorldPosition.xyz + SharedData::GetWorldEyePosition(), 1);
		windowVisibility = 0.0;
		[branch] if (depth < WINDOW_SUN.EndSplitDistances.y)
		{
			uint cascade = uint(depth >= WINDOW_SUN.EndSplitDistances.x);
			bool overlap = cascade == 0 && depth > WINDOW_SUN.StartSplitDistances.y;
			// In the overlap a cascade without window entries yields to the other one.
			if (overlap && !WindowShadow::Active(0))
				cascade = 1;
			windowVisibility = WindowShadow::ActiveVisibility(cascade, mul(WINDOW_SUN_PROJ(cascade), positionAbsWS).xyz);
			// Blend over the cascade overlap so the lattice does not jump as the camera moves.
			[branch] if (overlap && cascade == 0 && WindowShadow::Active(1))
			{
				float farVisibility = WindowShadow::Visibility(1, mul(WINDOW_SUN.ShadowProj[1], positionAbsWS).xyz);
				float blend = smoothstep(WINDOW_SUN.StartSplitDistances.y, WINDOW_SUN.EndSplitDistances.x, depth);
				windowVisibility = lerp(windowVisibility, farVisibility, blend);
			}
		}
		else if (depth <= WINDOW_SUN.DistantEndSplit)
			windowVisibility = WindowShadow::ActiveVisibility(2, mul(WINDOW_SUN.DistantShadowProj, positionAbsWS).xyz);
	}
#	endif  // WINDOW_SHADOW_RECEIVERS

	// The window weights track which shadow terms still lack windowVisibility: the
	// engine shadowmask already includes it, the VSM and probe terms do not.
	float detailedWindowWeight = windowVisibility;
	float softWindowWeight = windowVisibility;

	float dirSoftShadow = 1.0;
	float dirVSMDetailedShadow = 1.0;

#	if defined(VOLUMETRIC_SHADOWS)
	if (inWorld && !inReflection && ShadowSampling::HasDirectionalShadows() && windowVisibility > 0)
		dirSoftShadow = ShadowSampling::GetLightingShadow(input.WorldPosition.xyz, dirVSMDetailedShadow);
#	endif

	float dirDetailedShadow = 1.0;
	float dirTransmissionContactShadow = 1.0;
#	if defined(TRUE_PBR)
	float dirFrontContactShadow = 1.0;
#	endif

	if ((PixelDescriptor() & Permutation::LightingFlags::DefShadow) && (PixelDescriptor() & Permutation::LightingFlags::ShadowDir)) {
		dirDetailedShadow *= shadowColor.x;
		detailedWindowWeight = 1.0;

#	if !defined(VOLUMETRIC_SHADOWS)
		dirSoftShadow = dirDetailedShadow;
		softWindowWeight = detailedWindowWeight;
#	endif
	}
#	if !defined(DEFERRED)
	else {
		dirDetailedShadow = dirVSMDetailedShadow;
	}
#	endif

#	if defined(SCREEN_SPACE_SHADOWS) && defined(DEFERRED)
	if (!SharedData::InInterior) {
#		if defined(TRUE_PBR)
		if (thinSurfaceNormals) {
			float faceLightAngle = dot(thinSurfaceFaceNormal, DirLightDirection);
			float contactShadow = ScreenSpaceShadows::GetThinSurfaceScreenSpaceShadow(input.Position.xyz, screenUV, screenNoise, faceLightAngle);
			if (isFoliage) {
				// Keep the contact-shadow cap on transmitted sunlight through foliage.
				dirDetailedShadow *= contactShadow;
				float2 screenSpaceShadows = ScreenSpaceShadows::GetScreenSpaceShadows(input.Position.xyz, screenUV, screenNoise);
				dirTransmissionContactShadow = faceLightAngle >= 0.0 ? screenSpaceShadows.x : screenSpaceShadows.y;
			} else {
				dirFrontContactShadow = contactShadow;
			}
		} else
#		endif
		{
			float2 screenSpaceShadows = ScreenSpaceShadows::GetScreenSpaceShadows(input.Position.xyz, screenUV, screenNoise);
			if (dirLightAngle >= 0.0)
				dirDetailedShadow *= screenSpaceShadows.x;
			dirTransmissionContactShadow = dirLightAngle >= 0.0 ? screenSpaceShadows.x : screenSpaceShadows.y;
		}
	}
#	endif

	float shadowMapDetailedShadow = dirDetailedShadow;

#	if defined(EMAT) && defined(LANDSCAPE)
	// The terrain parallax shadow base height (sh0) is read only by the directional shadow below and by
	// point-light shadows (hasTerrainParallaxShadow), so it is sampled here, once the directional light's
	// visibility is known: back-facing, already shadowed and reflection pixels skip the directional march.
	bool hasTerrainShadowBase = false;
	// No distance fade: the height mip follows the pixel footprint, so distant shadows coarsen with the resolution.
	const bool needsTerrainDirectionalShadow = inWorld && LANDSCAPE_PARALLAX_ENABLED && dirLightAngle > 0.0 && dirDetailedShadow > 0.0;
	[branch] if (LANDSCAPE_PARALLAX_ENABLED && SharedData::extendedMaterialSettings.EnableShadows && terrainDirectionalShadowQuality > 0.0 && (needsTerrainDirectionalShadow || hasTerrainParallaxShadow))
	{
		hasTerrainShadowBase = COMPUTE_TERRAIN_SHADOW_BASE(sh0);
	}
#	endif

#	if defined(EMAT) && (defined(SKINNED) || !defined(MODELSPACENORMALS))
	[branch] if (inWorld && SharedData::extendedMaterialSettings.EnableShadows && windowVisibility > 0)
	{
		float3 dirLightDirectionTS = mul(refractedDirLightDirection, tbn).xyz;
#		if defined(LANDSCAPE)
		[branch] if (needsTerrainDirectionalShadow && hasTerrainShadowBase)
			dirDetailedShadow *= EVAL_TERRAIN_DIR_SHADOW(sh0, dirLightDirectionTS);
#		elif defined(PARALLAX)
		[branch] if (SharedData::extendedMaterialSettings.EnableParallax)
			dirDetailedShadow *= ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, dirLightDirectionTS, sh0, TexParallaxSampler, SampParallaxSampler, 0, EM_MESH_HEIGHT_BOUNDS, parallaxShadowQuality, screenNoise, displacementParams, applyMeshTV, meshOffset);
#		elif defined(EMAT_ENVMAP)
		[branch] if (complexMaterialParallax)
			dirDetailedShadow *= ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, dirLightDirectionTS, sh0, TexEnvMaskSampler, SampEnvMaskSampler, 3, EM_MASK_HEIGHT_BOUNDS, parallaxShadowQuality, screenNoise, displacementParams, applyMeshTV, meshOffset);
#		elif defined(TRUE_PBR) && !defined(LODLANDSCAPE) && !defined(FACEGEN)
		[branch] if (PBRParallax)
			dirDetailedShadow *= ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, dirLightDirectionTS, sh0, TexParallaxSampler, SampParallaxSampler, 0, EM_MESH_HEIGHT_BOUNDS, parallaxShadowQuality, screenNoise, displacementParams, applyMeshTV, meshOffset);
#		endif  // LANDSCAPE
	}
#	endif  // defined(EMAT) && (defined(SKINNED) || !defined(MODELSPACENORMALS))

#	if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled) {
		vertexNormal.xyz = worldNormal.xyz;
		worldNormal.xyz = hairT;
	}
#	endif

#	if defined(SKYLIGHTING_SHADOW_VIS)
	// Probes are coarse and lagged, so the soft shadow caps them to keep shaded foliage from reading as lit.
	// Volumetric Shadows gives a stable cap; the shadow mask, which flickers on soft-lit surfaces, is only the fallback.
	// Probes never see windows, so each side takes its window weight before the min.
	if (UseSkylightingShadowVisibility()) {
		dirSoftShadow = min(skylightingShadowVisibility * windowVisibility, dirSoftShadow * softWindowWeight);
		softWindowWeight = 1.0;
	}
#	endif

#	if defined(TRUE_PBR)
	[branch] if (isFoliage && (PBRFlags & PBR::Flags::Subsurface) != 0)
	{
		// Probe sunlight visibility caps canopy transmission.
		float foliageLeakCap = 1.0;
#		if defined(SKYLIGHTING_SHADOW_VIS)
		foliageLeakCap = skylightingShadowVisibility;
#		endif
		dirDetailedShadow = PBR::GetFoliageShadowVisibility(dirDetailedShadow, material.Thickness, foliageLeakCap);
		shadowMapDetailedShadow = PBR::GetFoliageShadowVisibility(shadowMapDetailedShadow, material.Thickness, foliageLeakCap);
		// Once the soft shadow carries the window weight, its leak cap must carry it too.
		float softLeakCap = softWindowWeight < 1.0 ? foliageLeakCap : foliageLeakCap * windowVisibility;
		dirSoftShadow = PBR::GetFoliageShadowVisibility(dirSoftShadow, material.Thickness, softLeakCap);
	}
	dirDetailedShadow *= dirFrontContactShadow;
#	endif

	dirDetailedShadow = min(dirDetailedShadow * detailedWindowWeight, windowVisibility);
	// Filtered moments mix window bars with deeper casters and can leak light through both.
	dirSoftShadow = min(dirSoftShadow * softWindowWeight, hasWindowShadows ? min(shadowMapDetailedShadow * detailedWindowWeight, windowVisibility) : windowVisibility);

	// The light loops need the most registers of the whole shader, and AMD GPUs run fewer waves at a time the more registers a shader needs.
	// What the loops do not use is therefore computed here: they then hold a few results instead of the many inputs.

	// sRGB by default, linear if LL on
	float3 emitColor = EmitColor;
#	if !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	bool hasEmissive = (0x3F & (Permutation::PixelShaderDescriptor >> 24)) == Permutation::LightingTechnique::Glowmap;
#		if defined(TRUE_PBR)
	hasEmissive = hasEmissive || ((PBRFlags & PBR::Flags::HasEmissive) != 0);
#		endif
	[branch] if (hasEmissive)
	{
		float3 glowColor = ColorManagement::TextureToWorking(LIGHTING_SAMPLE(TexGlowSampler, SampGlowSampler, uv).xyz, PBRTextures) * SharedData::linearLightingSettings.glowmapMult;

#		if defined(TRUE_PBR)
		float3 emitVertexColor = GetPBRVertexColor(input.Color.xyz);
		emitColor = emitColor * Color::LinearToPBRMaterial(glowColor) * Color::LinearToPBRMaterial(emitVertexColor);
#		else
		emitColor *= glowColor;
#		endif  // TRUE_PBR
	}
#	endif

#	if defined(LANDSCAPE)
	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;
	else
		input.Color.xyz /= max(max(max(input.Color.x, input.Color.y), input.Color.z), EPSILON_DIVISION);
#	endif

#	if !defined(HAIR)
	float encodedVertexAO = max(max(input.Color.r, input.Color.g), input.Color.b);
#	endif

#	if defined(LANDSCAPE)
	const float outputAlpha = 0;
#	else
	float outputAlpha;
	{
#		if !defined(DO_ALPHA_TEST) || defined(SPARKLE)
		float alpha = baseColor.w;
#			if defined(EMAT) && !defined(LANDSCAPE)
#				if defined(PARALLAX)
		alpha = TexColorSampler.SampleBias(SampColorSampler, uvOriginal, SharedData::MipBias).w;
#				elif defined(TRUE_PBR)
		[branch] if (PBRParallax)
		{
			alpha = TexColorSampler.SampleBias(SampColorSampler, uvOriginal, SharedData::MipBias).w;
		}
#				endif
#			endif
		alpha = TestedAlpha(alpha, input.Position.xy, input.Color.w);
#		endif

#		if defined(ANISOTROPIC_ALPHA)
		// Uniform alpha material settings
		uint AlphaMaterialModel = ExtendedTranslucency::GetMaterialModelFromDescriptor(Permutation::ExtraFeatureDescriptor);
		float AlphaMaterialReduction = 0.f;
		float AlphaMaterialSoftness = 0.f;
		float AlphaMaterialStrength = 0.f;
		[branch] if (AlphaMaterialModel == ExtendedTranslucency::MaterialModel::Default)
		{
			AlphaMaterialModel = SharedData::extendedTranslucencySettings.MaterialModel;
			AlphaMaterialReduction = SharedData::extendedTranslucencySettings.Reduction;
			AlphaMaterialSoftness = SharedData::extendedTranslucencySettings.Softness;
			AlphaMaterialStrength = SharedData::extendedTranslucencySettings.Strength;
		}

		[branch] if (ExtendedTranslucency::IsValidMaterial(AlphaMaterialModel))
		{
			if (alpha >= 0.0156862754 && alpha < 1.0) {
				float originalAlpha = alpha;
				alpha = alpha * (1.0 - AlphaMaterialReduction);
				[branch] if (AlphaMaterialModel == ExtendedTranslucency::MaterialModel::AnisotropicFabric)
				{
#			if defined(SKINNED) || !defined(MODELSPACENORMALS)
					alpha = ExtendedTranslucency::GetViewDependentAlphaFabric2D(alpha, viewDirection, tbnTr);
#			else
					alpha = ExtendedTranslucency::GetViewDependentAlphaFabric1D(alpha, viewDirection, worldNormal.xyz);
#			endif
				}
				else if (AlphaMaterialModel == ExtendedTranslucency::MaterialModel::IsotropicFabric)
				{
					alpha = ExtendedTranslucency::GetViewDependentAlphaFabric1D(alpha, viewDirection, worldNormal.xyz);
				}
				else
				{
					alpha = ExtendedTranslucency::GetViewDependentAlphaNaive(alpha, viewDirection, worldNormal.xyz);
				}
				alpha = saturate(ExtendedTranslucency::SoftClamp(alpha, 2.0f - AlphaMaterialSoftness));
				alpha = lerp(alpha, originalAlpha, AlphaMaterialStrength);
			}
		}
#		endif  // ANISOTROPIC_ALPHA

		outputAlpha = alpha;
	}
#	endif

	float3 diffuseColor = 0.0.xxx;
	float3 specularColor = 0.0.xxx;
	float3 transmissionColor = 0.0.xxx;

	float3 lightsDiffuseColor = 0.0.xxx;
	float3 coatLightsDiffuseColor = 0.0.xxx;
	float3 lightsSpecularColor = 0.0.xxx;

#	if defined(PBR_MATO)
	// Shadows, wetness and the G-buffer share the coverage normal. Each BRDF uses its own normal.
	float3 coverageNormal = worldNormal;
	worldNormal = baseWorldNormal;
#	endif

	// The lights take unit vectors (CreateDirectLightingContext). Model space normals and hair tangents may not be.
#	if defined(MODELSPACENORMALS) || defined(CS_HAIR_SHADING)
	const float3 lightingNormal = normalize(worldNormal.xyz);
	const float3 lightingVertexNormal = normalize(vertexNormal.xyz);
#	else
	const float3 lightingNormal = worldNormal.xyz;
	const float3 lightingVertexNormal = vertexNormal.xyz;
#	endif

	// Directional Lighting
	DirectContext dirLightContext;
	DirectLightingOutput dirLightOutput;
	// Any other material leaves the soft shadow out of the test, which lets the compiler drop its lookups.
#	if defined(TRUE_PBR) || defined(PBR_MATO) || defined(CS_HAIR_SHADING) || defined(CS_SKIN_SHADING)
	const bool readsSoftShadow = true;
#	else
	const bool readsSoftShadow = HasSoftLighting() || HasRimLighting() || HasBackLighting();
#	endif
	const bool dirLightVisible = dirDetailedShadow != 0 || (readsSoftShadow && dirSoftShadow != 0);

	// Every other use of the light's colour is multiplied by dirDetailedShadow, so shadowed pixels skip what dims it on the way.
	[branch] if (dirLightVisible)
	{
#	if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled) {
			dirLightColor *= ExponentialHeightFog::GetSunlightFogAttenuation(input.WorldPosition.xyz, SharedData::GetWorldEyePosition());
		}
#	endif

#	if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled) {
			dirLightColor *= PhysSky::SampleDirLightTr(SampShadowMaskSampler);
			dirLightColor *= PhysSky::GetDirlightTransmittance(input.WorldPosition.xyz + SharedData::GetWorldEyePosition(), SampColorSampler, true);
		}
#	endif

		// Apply world shadow (terrain shadows, cloud shadows) directly to light color
		if (inWorld || inReflection)
			dirLightColor *= ShadowSampling::GetWorldShadow(input.WorldPosition.xyz, SharedData::GetWorldEyePosition());
	}
#	if defined(TRUE_PBR)
	dirLightContext = CreateDirectLightingContext(lightingNormal, coatWorldNormal, lightingVertexNormal, refractedViewDirection, viewDirection, refractedDirLightDirection, DirLightDirection, dirLightColor, dirDetailedShadow, dirSoftShadow);
	dirLightContext.frontTransmissionVisibility = dirFrontContactShadow;
	float directNdotV = dot(dirLightContext.worldNormal, dirLightContext.viewDir);
	if (!isThinSurface)
		material.DirectSpecularEnergyCompensation = BRDF::GGXEnergyCompensation(material.Roughness, PBR::GetDirectSpecularNdotV(directNdotV), material.F0);
	float directFuzzNdotV = clamp(abs(directNdotV), isThinSurface ? 0.0f : EPSILON_DOT_CLAMP, 1.0f);
	material.Fuzz = PBR::CreateFuzzLayer(material, directFuzzNdotV);
	PBR::CacheFuzzLTC(material.Fuzz, dirLightContext.worldNormal, dirLightContext.viewDir, directFuzzNdotV);
	if (thinSurfaceNormals)
		dirLightContext.backTransmissionVisibility = PBR::GetThinSurfaceBackTransmissionVisibility(thinSurfaceFaceNormal, DirLightDirection);
#	else
	dirLightContext = CreateDirectLightingContext(lightingNormal, lightingVertexNormal, viewDirection, DirLightDirection, dirLightColor, dirDetailedShadow, dirSoftShadow);
#		if defined(CS_SKIN_SHADING)
	if (skinEnabled) {
		float NdotV = saturate(abs(dot(dirLightContext.worldNormal, dirLightContext.viewDir)) + EPSILON_DOT_CLAMP);
		material.DirectSpecularEnergyCompensation = Skin::SpecularEnergyCompensation(Skin::GetLobes(material), NdotV);
	}
#		endif
#		if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled && dirLightVisible) {
		float hairShadow = Hair::HairSelfShadow(input.WorldPosition.xyz, DirLightDirection, screenNoise);
		dirLightContext.hairShadow = hairShadow;
	}
#		endif
#	endif
	dirLightContext.lightDisk = LightDisk::DirectionalSource();
	dirLightOutput = (DirectLightingOutput)0;

#	if defined(PBR_MATO)
	[branch] if (projection.weight > 0)
	{
		float3 projectedAlbedo = Color::PBRMaterialToLinear(projection.material.BaseColor) * GetPBRVertexColor(projectedVertexColor);
		projection.material.BaseColor = Color::LinearToPBRMaterial(projectedAlbedo);
		projection.material.Roughness = clamp(ProjectedRoughness, PBR::Constants::MinRoughness, PBR::Constants::MaxRoughness);
		projection.material.F0 = ProjectedSpecularLevel.xxx;
		projection.material.AO = 1;

		float ndotv = PBR::GetDirectSpecularNdotV(dot(projection.normal, viewDirection));
		projection.material.DirectSpecularEnergyCompensation = BRDF::GGXEnergyCompensation(projection.material.Roughness, ndotv, projection.material.F0);

#		if defined(GLINT)
		[branch] if (ProjectedGlintEnabled)
			PBR::PrepareGlints(projection.material, ProjectedGlintParameters, screenNoise, input.Position.xy, uvOriginal, uvOriginal_ddx, uvOriginal_ddy);
#		endif

#		if defined(WETNESS_EFFECTS)
		projection.wetNormal = wetnessNormal;
		projection.wetRoughness = waterRoughnessSpecular;
		WetnessEffects::ApplySurfaceWetnessAlbedo(projection.material.BaseColor, wetnessState, 1.0);
#		endif
	}

	if (dirLightVisible)
		AccumulateProjectedLight(projection, dirLightContext, tbnTr, uvOriginal);

	[branch] if (dirLightVisible && projection.weight < 1)
#	else
	[branch] if (dirLightVisible)
#	endif
	{
		EvaluateLighting(dirLightContext, material,
			tbnTr, uvOriginal, uvOriginal_ddx, uvOriginal_ddy, dirLightOutput);
#	if defined(EM_LOD_TERRAIN) && !defined(TRUE_PBR)
		const float3 N = dirLightContext.worldNormal;
		const float3 V = dirLightContext.viewDir;
		// Vanilla Blinn-Phong has no N.L: on LOD land's broad normals a low sun lights wide areas of half-vector-aligned
		// texels it barely reaches, a fresnel-like glare that grows as the view steepens toward the sun.
		dirLightOutput.specular *= saturate(dot(N, dirLightContext.lightDir));
		[branch] if (pagePbrWeight > 0.0)
		{
			// TruePBR land's sun lighting (PBR::GetDirectLightInput without glints, fuzz or thin surfaces).
			const float roughness = material.Roughness;
			const float3 L = LightDisk::SpecularDirection(N, V, dirLightContext.lightDir, dirLightContext.lightDisk);
			const float3 H = normalize(V + L);
			const float NdotL = saturate(dot(N, L));
			const float NdotV = clamp(dot(N, V), EPSILON_DOT_CLAMP, 1.0);
			const float D = BRDF::D_GGX(roughness, saturate(dot(N, H))) * LightDisk::GGXNormalization(roughness, dirLightContext.lightDisk);
			const float visibility = BRDF::Vis_SmithJoint(roughness, NdotV, max(NdotL, EPSILON_DOT_CLAMP));
			const float3 F = BRDF::F_Schlick(material.F0 / pagePbrWeight, saturate(dot(V, H)));
			// Legacy light units, scaled as EvaluateWetnessLighting scales its PBR lobe in legacy shaders.
			const float3 pbrSpecular = D * visibility * F * dirLightContext.lightColor * dirLightContext.detailedShadow * NdotL * Color::PBRLightingCompensation * Color::PBRLightingScale;
			const float microShadow = SharedData::truePBRSettings.EnableMicroShadows != 0 ? lerp(1.0, ApproximateDirectOcculusion(material.AO, dot(N, dirLightContext.lightDir)), SharedData::truePBRSettings.MicroShadowStrength) : 1.0;
			dirLightOutput.specular = lerp(dirLightOutput.specular, pbrSpecular * microShadow, pagePbrWeight);
			dirLightOutput.diffuse *= lerp(1.0, (1.0 - F) * microShadow, pagePbrWeight);
		}
#	endif
		dirLightOutput.transmission *= dirTransmissionContactShadow;
#	if defined(WETNESS_EFFECTS)
		if (waterRoughnessSpecular < 1)
			EvaluateWetnessLighting(wetnessNormal, dirLightContext, waterRoughnessSpecular, dirLightOutput);
#	endif
	}

	lightsDiffuseColor += dirLightOutput.diffuse;
	lightsSpecularColor += dirLightOutput.specular;
#	if defined(TRUE_PBR)
	coatLightsDiffuseColor += dirLightOutput.coatDiffuse;
#	endif
	transmissionColor += dirLightOutput.transmission;

#	if !defined(LOD)
#		if !defined(LIGHT_LIMIT_FIX)
	[loop] for (uint lightIndex = 0; lightIndex < numLights; lightIndex++)
	{
#			if defined(DCLF_POINT_LIGHTS)
		// The table's positions are absolute, as the object rows.
		const DCLFPointLight dclfPointLight = DCLFPointLightTable[DCLFPointLightIndex(dclfPointLights, lightIndex)];
		const float4 lightPositionRadius = float4(dclfPointLight.PositionRadius.xyz - FrameBuffer::CameraPosAdjust.xyz, dclfPointLight.PositionRadius.w);
		const float3 lightSourceColor = dclfPointLight.Color;
		const uint lightMaskSelect = (dclfPointLight.Flags & kDCLFPointLightShadowChannel) - 1;
#			else
		const float4 lightPositionRadius = PointLightPosition[lightIndex];
		const float3 lightSourceColor = PointLightColor[lightIndex].xyz;
		const uint lightMaskSelect = ShadowLightMaskSelect[lightIndex];
#			endif

		float3 lightDirection = lightPositionRadius.xyz - input.WorldPosition.xyz;
		float lightDist = length(lightDirection);
		float intensityFactor = saturate(lightDist / lightPositionRadius.w);
		if (intensityFactor == 1)
			continue;

		float intensityMultiplier = 1 - intensityFactor * intensityFactor;
#			if defined(ENABLE_LL)
		intensityMultiplier = pow(intensityMultiplier, TransferFunctions::GAME_GAMMA);
#			endif
		float3 lightColor = Color::PointLight(lightSourceColor) * intensityMultiplier;
		float lightShadow = 1.f;
		if (PixelDescriptor() & Permutation::LightingFlags::DefShadow) {
			if (lightIndex < numShadowLights) {
				lightShadow *= shadowColor[lightMaskSelect];
			}
		}
		if (lightShadow == 0) {
			continue;
		}

		float3 normalizedLightDirection = normalize(lightDirection);

		DirectContext pointLightContext;
		DirectLightingOutput pointLightOutput;
#			if defined(TRUE_PBR)
		{
			float3 refractedLightDirection = normalizedLightDirection;
#				if !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
			[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
			{
				if (dot(normalizedLightDirection, coatWorldNormal) > 0)
					refractedLightDirection = -refract(-normalizedLightDirection, coatWorldNormal, eta);
			}
#				endif
			pointLightContext = CreateDirectLightingContext(lightingNormal, coatWorldNormal, lightingVertexNormal, refractedViewDirection, viewDirection, refractedLightDirection, normalizedLightDirection, lightColor, lightShadow, lightShadow);
			if (thinSurfaceNormals)
				pointLightContext.backTransmissionVisibility = PBR::GetThinSurfaceBackTransmissionVisibility(thinSurfaceFaceNormal, normalizedLightDirection);
		}
#			else
		pointLightContext = CreateDirectLightingContext(lightingNormal, lightingVertexNormal, viewDirection, normalizedLightDirection, lightColor, lightShadow, lightShadow);
#				if defined(CS_HAIR_SHADING)
		if (SharedData::hairSpecularSettings.Enabled) {
			float hairShadow = Hair::HairSelfShadow(input.WorldPosition.xyz, normalizedLightDirection, screenNoise);
			pointLightContext.hairShadow = hairShadow;
		}
#				endif
#			endif

#			if defined(PBR_MATO)
		pointLightOutput = (DirectLightingOutput)0;
		AccumulateProjectedLight(projection, pointLightContext, tbnTr, uvOriginal);

		[branch] if (projection.weight < 1)
#			endif
		{
			EvaluateLighting(pointLightContext, material,
				tbnTr, uvOriginal, uvOriginal_ddx, uvOriginal_ddy, pointLightOutput);
#			if defined(WETNESS_EFFECTS)
			if (waterRoughnessSpecular < 1)
				EvaluateWetnessLighting(wetnessNormal, pointLightContext, waterRoughnessSpecular, pointLightOutput);
#			endif
		}
		lightsDiffuseColor += pointLightOutput.diffuse;
		lightsSpecularColor += pointLightOutput.specular;
#			if defined(TRUE_PBR)
		coatLightsDiffuseColor += pointLightOutput.coatDiffuse;
#			endif
		transmissionColor += pointLightOutput.transmission;
	}

#		else

	uint numClusteredLights = 0;
	uint clusterIndex = 0;
	uint lightOffset = 0;
	if (inWorld && LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		numClusteredLights = LightLimitFix::lightGrid[clusterIndex].lightCount;
		lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
	}

#			if defined(SKINNED)
	const bool localShadowSkinned = true;
#			else
	const bool localShadowSkinned = false;
#			endif

#			if defined(SCREEN_SPACE_SHADOWS) && defined(DEFERRED)
	// Leaves and hair shade themselves in slivers thinner than the trace can resolve, which shimmers.
#				if !defined(DO_ALPHA_TEST)
	const bool receivesLocalContact = true;
#				elif defined(HAIR)
	const bool receivesLocalContact = false;
#				elif defined(TRUE_PBR)
	const bool receivesLocalContact = !isFoliage && !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::LeafCards);
#				else
	const bool receivesLocalContact = !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::LeafCards);
#				endif
	float localContactVisibility = 1.0;
	[branch] if (receivesLocalContact && numClusteredLights > 0)
		localContactVisibility = ScreenSpaceShadows::GetLocalContactShadow(input.Position.xy, viewPosition.z);
	const float3 contactFaceNormal = normalize(-cross(LIGHTING_POSITION_DDX(input), LIGHTING_POSITION_DDY(input)));
#			endif

	[loop] for (uint lightIndex = 0; lightIndex < numClusteredLights; lightIndex++)
	{
		LightLimitFix::Light light;
		float localContactShadow = 1.0;
		uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + lightIndex];
		light = LightLimitFix::lights[clusteredLightIndex];

		if (LightLimitFix::IsLightIgnored(light))
			continue;
#			if defined(SCREEN_SPACE_SHADOWS) && defined(DEFERRED)
		if (light.lightFlags & LightLimitFix::LightFlags::ContactShadow)
			localContactShadow = localContactVisibility;
#			endif

		float3 lightDirection = light.positionWS.xyz - input.WorldPosition.xyz;
		float lightDist = length(lightDirection);

		float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
		if (intensityMultiplier < 1e-5)
			continue;

		float3 lightColor = Color::PointLight(light.color.xyz) * intensityMultiplier * light.fade;
		float lightShadow = localContactShadow;
		float3 normalizedLightDirection = normalize(lightDirection);

#			if defined(SKIPS_LIGHTS_BEHIND)
		[branch] if (IsBehindSurface(material, lightingNormal, viewDirection, normalizedLightDirection, lightColor)
#				if defined(WETNESS_EFFECTS)
					 // A wet surface reflects with a normal of its own.
		             && waterRoughnessSpecular >= 1
#				endif
			) continue;
#			endif

#			if defined(SKYLIGHTING)
		if (light.lightFlags & LightLimitFix::LightFlags::Lightning)
			lightColor *= Skylighting::EvaluateDiffuse(skylightingSH, normalizedLightDirection, Skylighting::GetFadeOutFactor(positionMSSkylight));
#			endif

		float shadowComponent = 1.0;
		[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
		{
			const float3 localShadowEye = LightLimitFix::FirstPerson ? LightLimitFix::WorldEyePosition.xyz : FrameBuffer::CameraPosAdjust.xyz;
			shadowComponent = LightLimitFix::GetLocalShadow(LinearSampler, light.localShadowIndex, localShadowPosition, localShadowEye, normalizedLightDirection, localShadowSkinned, screenNoise);
			lightShadow *= shadowComponent;
		}
		else if (PixelDescriptor() & Permutation::LightingFlags::DefShadow)
		{
			if (light.lightFlags & LightLimitFix::LightFlags::Shadow) {
				shadowComponent = shadowColor[light.shadowLightIndex];
				lightShadow *= shadowComponent;
			}
		}
		if (lightShadow == 0) {
			continue;
		}

		float lightAngle = dot(worldNormal.xyz, normalizedLightDirection.xyz);

		float3 refractedLightDirection = normalizedLightDirection;
#			if defined(TRUE_PBR) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
		[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
		{
			if (dot(normalizedLightDirection, coatWorldNormal) > 0)
				refractedLightDirection = -refract(-normalizedLightDirection, coatWorldNormal, eta);
		}
#			endif

		float parallaxShadow = 1;

#			if defined(EMAT) && (defined(SKINNED) || !defined(MODELSPACENORMALS))
		[branch] if (
			SharedData::extendedMaterialSettings.EnableShadows &&
			!(light.lightFlags & LightLimitFix::LightFlags::Simple) &&
			lightAngle > 0.0 &&
			shadowComponent != 0.0)
		{
			float3 lightDirectionTS = normalize(mul(refractedLightDirection, tbn).xyz);
#				if defined(PARALLAX)
			[branch] if (SharedData::extendedMaterialSettings.EnableParallax)
				parallaxShadow = ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, lightDirectionTS, sh0, TexParallaxSampler, SampParallaxSampler, 0, EM_MESH_HEIGHT_BOUNDS, parallaxShadowQuality * ExtendedMaterials::ParallaxPointShadowQualityScale, screenNoise, displacementParams, applyMeshTV, meshOffset);
#				elif defined(LANDSCAPE)
			[branch] if (hasTerrainParallaxShadow)
				parallaxShadow = lerp(ExtendedMaterials::GetParallaxSoftShadowMultiplierTerrain(input, uv, mipLevels, lightDirectionTS, sh0, terrainDirectionalShadowQuality, screenNoise, displacementParams, sharedOffset), 1.0, parallaxFarFade);
#				elif defined(EMAT_ENVMAP)
			[branch] if (complexMaterialParallax)
				parallaxShadow = ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, lightDirectionTS, sh0, TexEnvMaskSampler, SampEnvMaskSampler, 3, EM_MASK_HEIGHT_BOUNDS, parallaxShadowQuality * ExtendedMaterials::ParallaxPointShadowQualityScale, screenNoise, displacementParams, applyMeshTV, meshOffset);
#				elif defined(TRUE_PBR) && !defined(LODLANDSCAPE) && !defined(FACEGEN)
			[branch] if (PBRParallax)
				parallaxShadow = ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, lightDirectionTS, sh0, TexParallaxSampler, SampParallaxSampler, 0, EM_MESH_HEIGHT_BOUNDS, parallaxShadowQuality * ExtendedMaterials::ParallaxPointShadowQualityScale, screenNoise, displacementParams, applyMeshTV, meshOffset);
#				endif
		}
#			endif  // defined(EMAT) && (defined(SKINNED) || !defined(MODELSPACENORMALS))

		DirectContext pointLightContext;
		DirectLightingOutput pointLightOutput;
		float pointLightShadow = lightShadow * parallaxShadow;
		// Transmission and other soft light keep pointLightShadow: they are lit from behind.
		float pointLightDetailedShadow = pointLightShadow;
#			if defined(SCREEN_SPACE_SHADOWS) && defined(DEFERRED)
		if (light.lightFlags & LightLimitFix::LightFlags::ContactShadow)
			pointLightDetailedShadow *= ScreenSpaceShadows::GetLocalContactFaceShadow(contactFaceNormal, normalizedLightDirection);
#			endif
#			if defined(TRUE_PBR)
		pointLightContext = CreateDirectLightingContext(lightingNormal, coatWorldNormal, lightingVertexNormal, refractedViewDirection, viewDirection, refractedLightDirection, normalizedLightDirection, lightColor, pointLightDetailedShadow, pointLightShadow);
		if (thinSurfaceNormals)
			pointLightContext.backTransmissionVisibility = PBR::GetThinSurfaceBackTransmissionVisibility(thinSurfaceFaceNormal, normalizedLightDirection);
#			else
		pointLightContext = CreateDirectLightingContext(lightingNormal, lightingVertexNormal, viewDirection, normalizedLightDirection, lightColor, pointLightDetailedShadow, pointLightShadow);
#				if defined(CS_HAIR_SHADING)
		if (SharedData::hairSpecularSettings.Enabled) {
			float hairShadow = Hair::HairSelfShadow(input.WorldPosition.xyz, normalizedLightDirection, screenNoise);
			pointLightContext.hairShadow = hairShadow;
		}
#				endif
#			endif

#			if defined(PBR_MATO)
		pointLightOutput = (DirectLightingOutput)0;
		AccumulateProjectedLight(projection, pointLightContext, tbnTr, uvOriginal);

		[branch] if (projection.weight < 1)
#			endif
		{
			EvaluateLighting(pointLightContext, material,
				tbnTr, uvOriginal, uvOriginal_ddx, uvOriginal_ddy, pointLightOutput);
#			if defined(WETNESS_EFFECTS)
			if (waterRoughnessSpecular < 1)
				EvaluateWetnessLighting(wetnessNormal, pointLightContext, waterRoughnessSpecular, pointLightOutput);
#			endif
		}

		lightsDiffuseColor += pointLightOutput.diffuse;
		lightsSpecularColor += pointLightOutput.specular;
#			if defined(TRUE_PBR)
		coatLightsDiffuseColor += pointLightOutput.coatDiffuse;
#			endif
		transmissionColor += pointLightOutput.transmission;
	}
#		endif
#	endif

	diffuseColor += lightsDiffuseColor;
	specularColor += lightsSpecularColor;

#	if !defined(LANDSCAPE)
	if (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::CharacterLight) {
		float charLightMul = saturate(dot(viewDirection, worldNormal.xyz)) * CharacterLightParams.x + CharacterLightParams.y * saturate(dot(float2(0.164398998, -0.986393988), worldNormal.yz));
		float charLightColor = min(CharacterLightParams.w, max(0, CharacterLightParams.z));
		diffuseColor += (charLightMul * charLightColor).xxx;
	}
#	endif

#	if defined(EYE) && defined(VANILLA_EYE_NORMAL)
	worldNormal.xyz = input.EyeNormal;
#	endif  // EYE

#	if !defined(TRUE_PBR)
	diffuseColor += emitColor.xyz;
#	endif

	IndirectContext indirectContext = (IndirectContext)0;
	IndirectLobeWeights indirectLobeWeights;

#	if defined(MULTI_LAYER_PARALLAX) && !defined(PROJECTED_MLP)
	material.BaseColor = BlendMultilayerParallax(float4(material.BaseColor, baseColor.w), uv, normalColor.xyz, viewDirection, tbn, viewNormalAngle);
#	endif

#	if !defined(CS_HAIR_SHADING) && !defined(EYE)
	// Made after the lights, so that their loop does not hold it. Hair and eyes change the normal on the way and make it before.
#		if defined(PBR_MATO)
	float3 screenSpaceNormal = normalize(FrameBuffer::WorldToView(coverageNormal, false));
#		else
	float3 screenSpaceNormal = normalize(FrameBuffer::WorldToView(worldNormal, false));
#		endif
#		if defined(TRUE_PBR)
	// Lighting uses the face-oriented normal. Deferred reflections need it facing the camera.
	if (thinSurfaceNormals)
		screenSpaceNormal = normalize(FrameBuffer::WorldToView(PBR::GetThinSurfaceNormal(worldNormal, viewDirection), false));
#		endif
#	endif

	float3 ambientNormal = worldNormal.xyz;
#	if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled) {
		if (SharedData::hairSpecularSettings.HairMode == 1)
			ambientNormal = Hair::GetHairFacingNormal(hairT, viewDirection);
		else
			ambientNormal = vertexNormal.xyz;
		screenSpaceNormal = normalize(FrameBuffer::WorldToView(ambientNormal, false));
	}
#	endif

	float3 directionalAmbientColor = 0;
#	if defined(PBR_MATO)
	[branch] if (projection.weight < 1)
#	endif
		directionalAmbientColor = GetAmbientLighting(ambientNormal, input.WorldPosition.xyz, inWorld, inReflection);

#	if defined(HAIR)
#		if defined(CS_HAIR_SHADING)
	float3 vertexColor = SharedData::hairSpecularSettings.Enabled ? 1 : hairTint * hairVertexColor;
#		else
	float3 vertexColor = ColorManagement::SRGBToWorking(lerp(1, TintColor.xyz, input.Color.y));
#		endif
	float vertexAO = 1;
#		if defined(SKYLIGHTING)
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, input.WorldPosition.xyz, ambientNormal);
#		endif
#	else
#		if defined(TRUE_PBR)
	float3 vertexColor = 1;
#		else
	float3 vertexColor = ColorManagement::SRGBToWorking(input.Color.xyz);
#		endif
#		if defined(FACEGEN) || defined(FACEGEN_RGB_TINT) || defined(EYE)
	float vertexAO = 1;
#		else
	float vertexAO = ColorManagement::SRGBToWorking(encodedVertexAO);
#		endif
#		if defined(TRUE_PBR)
	vertexAO = lerp(1, vertexAO, SharedData::truePBRSettings.VertexAOStrength);
#		endif
#		if defined(SKYLIGHTING)
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, input.WorldPosition.xyz, ambientNormal, vertexAO);
#			if defined(TRUE_PBR)
	[branch] if (isFoliage && (PBRFlags & PBR::Flags::Subsurface) != 0)
		skylightingDiffuse = PBR::GetFoliageSkyVisibility(skylightingDiffuse, material.Thickness);
#			endif
#		endif
#	endif  // defined (HAIR)

	float3 reflectionDiffuseColor = diffuseColor + directionalAmbientColor;

#	if defined(WETNESS_EFFECTS)
#		if !(defined(FACEGEN) || defined(FACEGEN_RGB_TINT) || defined(EYE)) || defined(TREE_ANIM)
#			if defined(TRUE_PBR)
#				if !defined(LANDSCAPE)
	[branch] if ((PBRFlags & PBR::Flags::TwoLayer) != 0)
	{
		porosity = 0;
	}
	else
#				endif
	{
		porosity = lerp(porosity, 0.0, saturate(sqrt(material.Metallic)));
	}
#			elif defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX)
	porosity = lerp(porosity, 0.0, saturate(sqrt(envMask)));
#			endif
	WetnessEffects::ApplySurfaceWetnessAlbedo(material.BaseColor, wetnessState, porosity);
#		endif
#	endif

	float4 color = 0;

	indirectContext = CreateIndirectLightingContext(ambientNormal, vertexNormal.xyz, viewDirection);

#	if defined(TRUE_PBR)
	float indirectFuzzNdotV = clamp(abs(dot(indirectContext.worldNormal, indirectContext.viewDir)), isThinSurface ? 0.0f : EPSILON_DOT_CLAMP, 1.0f);
	// Ambient uses its own normal and the unrefracted view, so rebuild the layer only if that changes NdotV.
	[branch] if (indirectFuzzNdotV != directFuzzNdotV)
		material.Fuzz = PBR::CreateFuzzLayer(material, indirectFuzzNdotV);
#	endif

#	if defined(PBR_MATO)
	indirectLobeWeights = (IndirectLobeWeights)0;
	[branch] if (projection.weight < 1)
#	endif
		GetIndirectLobeWeights(indirectLobeWeights, indirectContext, material,
			uvOriginal);

#	if defined(EM_PAGE_PBR)
	// The page's ambient occlusion as PBR::GetIndirectLobeWeights applies it. Skin's material.AO is applied elsewhere.
	[branch] if (pagePbrWeight > 0.0)
	{
		indirectLobeWeights.diffuse *= MultiBounceAO(material.BaseColor, material.AO);
		indirectLobeWeights.specular *= SpecularOcclusion(saturate(dot(indirectContext.worldNormal, indirectContext.viewDir)), material.Roughness * material.Roughness, material.AO);
	}
#	endif

#	if defined(CS_SKIN_SHADING) && defined(SSS) && defined(DEFERRED)
	const float skinDiffuseAO = skinEnabled ? saturate(Skin::DiffuseAO(material.BaseColor, material.AO)) : 1.0f;
#	endif

#	if defined(WETNESS_EFFECTS)
#		if defined(DYNAMIC_CUBEMAPS)
	float3 wetnessReflectance = GetWetnessIndirectLobeWeights(indirectLobeWeights, wetnessNormal, waterRoughnessSpecular, indirectContext);
#		else
	float3 wetnessReflectance = 0.0;
#		endif
#	endif
#	if defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE)
	indirectLobeWeights.specular *= envMask;
#	endif

#	if !defined(TRUE_PBR) && !defined(EM_LOD_TERRAIN)  // LOD land leaves MaterialData at the previous draw's
	if (HasSpecular()) {
		indirectLobeWeights.specular *= MaterialData.yyy;
		specularColor *= MaterialData.yyy;
	}
#	endif

#	if defined(TRUE_PBR)
	{
		float3 directLightsDiffuseInput = diffuseColor * material.BaseColor;
		[branch] if ((PBRFlags & PBR::Flags::ColoredCoat) != 0)
		{
			directLightsDiffuseInput = lerp(directLightsDiffuseInput, material.CoatColor * coatLightsDiffuseColor, material.CoatStrength);
		}

		color.xyz += directLightsDiffuseInput;
	}

	[branch] if ((PBRFlags & PBR::Flags::HasEmissive) != 0)
	{
		color.xyz += emitColor.xyz;
	}
#	else
	color.xyz += diffuseColor * material.BaseColor;
#	endif

	color.xyz += indirectLobeWeights.diffuse * directionalAmbientColor;
	color.xyz += transmissionColor;

#	if defined(TRUE_PBR)
	float3 transmittedAmbientColor = 0.0f;
	float3 backAmbientColor = 0.0f;
	[unroll] for (uint side = 0; side < 2; ++side)
	{
		float3 transmissionWeight = side == 0 ? indirectLobeWeights.frontTransmission : indirectLobeWeights.backTransmission;
		[branch] if (any(transmissionWeight > 0.0f))
		{
			float3 transmissionNormal = side == 0 ? ambientNormal : -ambientNormal;
			float3 ambientColor = GetAmbientLighting(transmissionNormal, input.WorldPosition.xyz, inWorld, inReflection);
			float3 transmittedAmbient = GetThinSurfaceTransmissionLighting(ambientColor, transmissionWeight, transmissionNormal,
				input.WorldPosition.xyz, vertexAO, isFoliage ? material.Thickness : 1.0f
#		if defined(SKYLIGHTING)
				,
				skylightingSH
#		endif
			);
			if (side == 0) {
				color.xyz += transmittedAmbient;
				transmittedAmbientColor = transmittedAmbient;
			} else {
				backAmbientColor = transmittedAmbient;
			}
		}
	}
#	endif

	color.xyz *= vertexColor;

	diffuseColor = reflectionDiffuseColor;

#	if (defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE))
#		if defined(DYNAMIC_CUBEMAPS)
	if (!dynamicCubemap)
#		endif
		specularColor += envColor * ColorManagement::SceneToLinear(diffuseColor);
	indirectLobeWeights.diffuse += envColor;
#	endif

#	if defined(EMAT_ENVMAP)
	specularColor *= complexSpecular;
#	endif  // defined (EMAT) && defined(ENVMAP)

#	if defined(TRUE_PBR)
	{
		color.xyz *= Color::PBRLightingScale;
		specularColor *= Color::PBRLightingScale;
		indirectLobeWeights.diffuse *= Color::PBRLightingScale;
	}
#		if defined(LOD_LAND_BLEND)
	{
		// LOD terrain is not PBR: fade to its diffuse-only sun and ambient lighting.
		const float3 lodLandLight = dirLightColor / Math::PI * LightDisk::DiffuseCosine(dirLightAngle, dirLightContext.lightDisk) * dirDetailedShadow + directionalAmbientColor;
		color.xyz = lerp(color.xyz, vertexColor * lodLandColor * lodLandLight, lodLandBlendFactor);
		specularColor = lerp(specularColor, 0, lodLandBlendFactor);
		indirectLobeWeights.diffuse = lerp(indirectLobeWeights.diffuse, lodLandColor, lodLandBlendFactor);
		indirectLobeWeights.specular = lerp(indirectLobeWeights.specular, 0, lodLandBlendFactor);
		material.Roughness = lerp(material.Roughness, 1, lodLandBlendFactor);
	}
#		endif
#	elif defined(EM_PAGE_PBR)
	// LOD land's PBR sun specular already carries the scale.
	const float pagePbrScale = lerp(1.0, Color::PBRLightingScale, pagePbrWeight);
	color.xyz *= pagePbrScale;
	indirectLobeWeights.diffuse *= pagePbrScale;
#	endif

	float3 outputAlbedo = indirectLobeWeights.diffuse * vertexColor.xyz;

	directionalAmbientColor *= outputAlbedo;

#	if defined(SKYLIGHTING)
	float3 skylightingAlbedo = outputAlbedo;
#		if defined(TRUE_PBR)
	skylightingAlbedo /= Color::PBRLightingScale;
#		elif defined(EM_PAGE_PBR)
	skylightingAlbedo /= pagePbrScale;
#		endif
	Skylighting::ApplySkylighting(color.xyz, directionalAmbientColor, skylightingAlbedo, skylightingDiffuse);
#	endif

#	if defined(TRUE_PBR)
	// Add back-face transmission after Skylighting has occluded the reflected ambient.
	transmittedAmbientColor *= Color::PBRLightingScale * vertexColor;
	[branch] if (any(backAmbientColor > 0.0f))
	{
		backAmbientColor = PBR::GetThinSurfaceBackAmbient(directionalAmbientColor + transmittedAmbientColor, backAmbientColor * Color::PBRLightingScale * vertexColor);
		color.xyz += backAmbientColor;
		transmittedAmbientColor += backAmbientColor;
	}
#	endif

#	if !defined(DEFERRED)
	color.xyz = ColorManagement::SceneToLinear(color.xyz);
	color.xyz += specularColor;
	float3 specularNormal = worldNormal;
#		if defined(TRUE_PBR)
	if (thinSurfaceNormals)
		specularNormal = PBR::GetThinSurfaceNormal(specularNormal, viewDirection);
#		endif

	if (any(indirectLobeWeights.specular > 0)
#		if defined(WETNESS_EFFECTS) && !defined(PBR_MATO)
	    || any(wetnessReflectance > 0)
#		endif
	)
#		if defined(DYNAMIC_CUBEMAPS)
#			if defined(SKYLIGHTING)
		color.xyz += indirectLobeWeights.specular * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(specularNormal, viewDirection, material.Roughness, input.WorldPosition.xyz, skylightingSpecularSH, skylightingSpecularFadeOut);
#			else
		color.xyz += indirectLobeWeights.specular * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(specularNormal, viewDirection, material.Roughness, input.WorldPosition.xyz);
#			endif
#		else
		color.xyz += indirectLobeWeights.specular * directionalAmbientColor;
#		endif
#	endif

#	if defined(PBR_MATO)
	worldNormal = coverageNormal;
	[branch] if (projection.weight > 0)
	{
		IndirectContext projectedContext = CreateIndirectLightingContext(projection.normal, vertexNormal.xyz, viewDirection);
		IndirectLobeWeights projectedLobes;
		PBR::GetIndirectLobeWeights(projectedLobes, projectedContext, projection.material);

#		if defined(WETNESS_EFFECTS) && defined(DYNAMIC_CUBEMAPS)
		// Both layers share one water film, including its reflection lobe.
		GetWetnessIndirectLobeWeights(projectedLobes, wetnessNormal, waterRoughnessSpecular, projectedContext);
#		endif

		float3 projectedAmbient = GetAmbientLighting(projection.normal, input.WorldPosition.xyz, inWorld, inReflection) * projectedLobes.diffuse;
		float3 projectedColor = (projection.diffuse * projection.material.BaseColor + projectedAmbient) * Color::PBRLightingScale;
		projectedAmbient *= Color::PBRLightingScale;

#		if defined(DEFERRED) || defined(SKYLIGHTING)
#			if defined(EM_TERRAIN_VT_OBJECTS)
		float projectedVertexAO = ColorManagement::SRGBToWorking(max3(projectedVertexColor));
#			else
		float projectedVertexAO = vertexAO;
#			endif
		// Deferred SSGI also compensates for the AO baked into the projected albedo via Masks2.x.
		projectedVertexAO = lerp(1, projectedVertexAO, SharedData::truePBRSettings.VertexAOStrength);

#			if defined(SKYLIGHTING)
		float projectedVisibility = Skylighting::GetSkylightingDiffuse(skylightingSH, input.WorldPosition.xyz, projection.normal, projectedVertexAO);
		Skylighting::ApplySkylighting(projectedColor, projectedAmbient, projectedLobes.diffuse, projectedVisibility);
#			endif
		vertexAO = lerp(vertexAO, projectedVertexAO, projection.weight);
#		endif

#		if defined(DEFERRED)
		// The G-buffer has one reflection lobe. Store its coverage-weighted parameters.
		specularColor = lerp(specularColor, projection.specular, projection.weight);
		directionalAmbientColor = lerp(directionalAmbientColor, projectedAmbient, projection.weight);
		outputAlbedo = lerp(outputAlbedo, projectedLobes.diffuse * Color::PBRLightingScale, projection.weight);
		indirectLobeWeights.specular = lerp(indirectLobeWeights.specular, projectedLobes.specular, projection.weight);
		material.Roughness = lerp(material.Roughness, projection.material.Roughness, projection.weight);
#		else
		// Forward can resolve each reflection with its own normal and roughness before mixing radiance.
		projectedColor = ColorManagement::SceneToLinear(projectedColor) + projection.specular;

#			if defined(DYNAMIC_CUBEMAPS)
#				if defined(SKYLIGHTING)
		projectedColor += projectedLobes.specular * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(projection.normal, viewDirection, projection.material.Roughness, input.WorldPosition.xyz, skylightingSpecularSH, skylightingSpecularFadeOut);
#				else
		projectedColor += projectedLobes.specular * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(projection.normal, viewDirection, projection.material.Roughness, input.WorldPosition.xyz);
#				endif
#			else
		projectedColor += projectedLobes.specular * projectedAmbient;
#			endif
#		endif

		color.xyz = lerp(color.xyz, projectedColor, projection.weight);
	}
#	endif

#	if !defined(DEFERRED)
#		if defined(DYNAMIC_CUBEMAPS) && defined(WETNESS_EFFECTS)
	if (waterRoughnessSpecular < 1)
#			if defined(SKYLIGHTING)
		color.xyz += wetnessReflectance * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(wetnessNormal, viewDirection, waterRoughnessSpecular, input.WorldPosition.xyz, skylightingSpecularSH, skylightingSpecularFadeOut);
#			else
		color.xyz += wetnessReflectance * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(wetnessNormal, viewDirection, waterRoughnessSpecular, input.WorldPosition.xyz);
#			endif
#		endif

	color.xyz = ColorManagement::LinearToScene(color.xyz);
#		if defined(PHYSICAL_SKY)
	// CompositeAerialPerspective is a no-op in world while the view atmosphere composites; skip before paying for the shared sky coordinate.
	if (SharedData::physSkyData.enabled && (inReflection || (inWorld && !ViewAtmosphere::Enabled()))) {
		const float3 physSkyViewDir = normalize(input.WorldPosition.xyz);
		const float2 physSkyCoord = PhysSky::SkyViewCoord(physSkyViewDir);
		if (inReflection && ViewAtmosphere::ReflectionEnabled() && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::AdditiveLighting)) {
			const ViewAtmosphere::Medium medium = PhysSky::SampleReflectionMedium(physSkyViewDir, physSkyCoord, length(input.WorldPosition.xyz), SampColorSampler, false);
			color.xyz = ColorManagement::SceneColor::ScaleByLinear(color.xyz, medium.transmittance);
		} else if (inReflection)
			color.xyz = PhysSky::CompositeAerialPerspectiveReflection(color.xyz, physSkyViewDir, physSkyCoord, length(input.WorldPosition.xyz), SampColorSampler);
		else
			color.xyz = PhysSky::CompositeAerialPerspective(color.xyz, physSkyCoord, input.Position.xy, screenUV, length(input.WorldPosition.xyz), SampColorSampler);
	}
#		endif

#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
	if (SharedData::PostWaterComposite && inWorld && !inReflection) {
		const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(input.WorldPosition.xyz, screenUV, SampColorSampler);
		const bool additive = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::AdditiveLighting) != 0;
		color.xyz = ColorManagement::SceneColor::ScaleAndAddLinear(color.xyz, medium.transmittance, additive ? 0.0.xxx : medium.luminance);
	} else
#		endif
	{
		float3 fogColor = input.FogParam.xyz;
		float fogFactor = input.FogParam.w;
#		if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, input.WorldPosition.xyz);
		}
#		endif
#		if defined(EXP_HEIGHT_FOG)
		float3 vanillaFogColor = fogColor;
		float vanillaFogFactor = fogFactor;
		if (SharedData::exponentialHeightFogSettings.enabled) {
			float4 exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFogInternal(input.WorldPosition.xyz, SharedData::GetWorldEyePosition(), fogColor, true, float4(input.Position.xy, input.Position.z, 1), !inReflection);
			fogColor = exponentialHeightFog.xyz;
			fogFactor = exponentialHeightFog.w;
		}
#		endif
		if ((Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::AdditiveLighting) != 0) {
#		if defined(EXP_HEIGHT_FOG)
			vanillaFogColor = 0.0;
#		endif
			fogColor = 0.0;
		}
		if ((FrameBuffer::FrameParams.y && FrameBuffer::FrameParams.z) || inReflection) {
			// ISSAOComposite's fade (FogColor.w = 1 / frame buffer range); reflections skip the composite.
			float fogFade = inReflection ? 1.0 : FogColor.w;
#		if defined(EXP_HEIGHT_FOG)
			if (SharedData::exponentialHeightFogSettings.enabled) {
				fogFade = ExponentialHeightFog::GetVanillaFogFade(fogFade);
				if (!ExponentialHeightFog::ShouldDisableVanillaFog()) {
					color.xyz = lerp(color.xyz, vanillaFogColor, vanillaFogFactor);
				}
				color.xyz = lerp(color.xyz, fogColor, fogFactor);
			} else {
				color.xyz = lerp(color.xyz, fogColor, fogFactor);
			}
#		else
			color.xyz = lerp(color.xyz, fogColor, fogFactor);
#		endif
			color.xyz *= fogFade;
		}
	}
#	endif

#	if defined(TESTCUBEMAP) && defined(ENVMAP) && defined(DYNAMIC_CUBEMAPS)
	baseColor.xyz = 0.0;
	specularColor = 0.0;
	diffuseColor = 0.0;
	dynamicCubemap = true;
	envColor = 1.0;
	material.Roughness = 0.0;
	color.xyz = 0;
#	endif

	psout.Diffuse.w = outputAlpha;

#	if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation) {
		if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 0) {
			psout.Diffuse.xyz = Color::TurboColormap((float)numClusteredLights / MAX_CLUSTER_LIGHTS);
		} else {
			psout.Diffuse.xyz = shadowColor.xyz;
		}
		baseColor.xyz = 0.0;
	} else {
		psout.Diffuse.xyz = color.xyz;
	}
#	else
	psout.Diffuse.xyz = color.xyz;
#	endif  // defined(LIGHT_LIMIT_FIX)

#	if defined(DEFERRED)
	psout.MotionVectors.xy = screenMotionVector.xy;
	psout.MotionVectors.zw = float2(0, psout.Diffuse.w);

#		if defined(TERRAIN_BLENDING)
	[flatten] if (SharedData::terrainBlendingSettings.Enabled)
	{
		psout.Diffuse.w = blendFactorTerrain;
	}
#		endif

	psout.MotionVectors.zw = float2(0.0, psout.Diffuse.w);
	psout.Specular = float4(specularColor, psout.Diffuse.w);
	psout.Albedo = float4(outputAlbedo, psout.Diffuse.w);

#		if defined(WETNESS_EFFECTS)
	indirectLobeWeights.specular += wetnessReflectance;
	// The G-buffer holds one reflection lobe, so only let the water film take over when it is the smoother surface.
	if (waterRoughnessSpecular < material.Roughness) {
		screenSpaceNormal = normalize(FrameBuffer::WorldToView(wetnessNormal, false));
		material.Roughness = waterRoughnessSpecular;
	}
#		endif

	psout.Reflectance = float4(indirectLobeWeights.specular, psout.Diffuse.w);
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(screenSpaceNormal), saturate(1.0 - material.Roughness), psout.Diffuse.w);

#		if defined(TRUE_PBR)
	float masksZ = Color::RGBToYCoCg(directionalAmbientColor + transmittedAmbientColor).x;
#		else
	float masksZ = Color::RGBToYCoCg(directionalAmbientColor).x;
#		endif

	float masks2AO = vertexAO;
#		if defined(SSS) && defined(SKIN)
	float skinSSSAmount = baseColor.a;
#			if defined(CS_SKIN_SHADING)
	if (skinEnabled)
		skinSSSAmount *= skinData.sssParams.z;
#			endif
	// Smallest normal R11G11B10_FLOAT value.
	skinSSSAmount = skinSSSAmount < 6.103515625e-5 ? 0.0 : saturate(skinSSSAmount);
	if (skinSSSAmount > 0.0) {
		masks2AO = 1.0;
#			if defined(CS_SKIN_SHADING)
		masks2AO = saturate(max(skinDiffuseAO, max3(psout.Albedo.xyz)));
		psout.Albedo.xyz /= max(masks2AO, EPSILON_DIVISION);
#			endif
	}
#			if defined(DCLF_BINDLESS)
	// Per actor, from the object record, since the permutation is the pipeline's.
	const bool beastRace = (DCLFObjects[DCLFObjectIndex].DCLFRecordFlags & kDCLFRecordBeastRace) != 0;
#			else
	const bool beastRace = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsBeastRace) != 0;
#			endif
	psout.Masks = float4(skinSSSAmount, !beastRace, masksZ, psout.Diffuse.w);
#		else
	psout.Masks = float4(0, 0, masksZ, psout.Diffuse.w);
#		endif

	// Stored as 1 - AO so the cleared default (0) means no occlusion
	// for pixels nothing writes (sky, water).
#		if defined(LANDSCAPE) || defined(LODLANDSCAPE) || defined(LODLANDNOISE)
	psout.Masks2 = float4(1.0 - vertexAO, GBuffer::LandscapeMask, 0, psout.Diffuse.w);
#		else
	psout.Masks2 = float4(1.0 - masks2AO, 0, 0, psout.Diffuse.w);
#		endif

	// Additive layers (e.g. weapon blood sheen) only add light, so keep the normals and glossiness beneath them
	const bool additiveLighting = Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::AdditiveLighting;
	float stochasticBlend = !additiveLighting && (screenNoise * screenNoise) < psout.Diffuse.w ? 1.0 : 0.0;
	psout.NormalGlossiness.w = stochasticBlend;
#	endif

#	if defined(ENABLE_LL)
	if (Permutation::RenderToUI && !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
		// Menu art can raise additive alpha above 1 to brighten dim lighting. Blending would apply that gain to gamma values.
		if (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::AdditiveLighting) {
			psout.Diffuse.xyz *= max(psout.Diffuse.w, 1.0);
			psout.Diffuse.w = min(psout.Diffuse.w, 1.0);
		}
		psout.Diffuse.xyz = ColorManagement::WorkingToUI(psout.Diffuse.xyz);
	}
#	endif

#	if !defined(DEFERRED)
	float3 ssrNormal = screenSpaceNormal;
	ssrNormal.z = max(0.001, sqrt(8.0 - 8.0 * ssrNormal.z));
	ssrNormal.xy /= ssrNormal.zz;

	float4 normalAndSSR;
	normalAndSSR.xy = ssrNormal.xy + 0.5.xx;
	normalAndSSR.z = 0.0;
	normalAndSSR.w = DCLF_SSR_SPECULAR * smoothstep(SSRParams.x - 1e-5, SSRParams.y, normal.w);

#		if defined(DCLF_BINDLESS)
	const bool outputColorToAuxiliaryTarget = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::Forward) != 0;
#		else
	const bool outputColorToAuxiliaryTarget = SSRParams.z > 1e-5;
#		endif
	psout.NormalGlossiness = outputColorToAuxiliaryTarget ? psout.Diffuse : normalAndSSR;
	psout.MotionVectors = outputColorToAuxiliaryTarget ? float4(1, 0, 0, 1) : float4(screenMotionVector, 0, 1);
#	endif

#	if defined(EMAT)
#		undef COMPUTE_TERRAIN_SHADOW_BASE
#		undef EVAL_TERRAIN_DIR_SHADOW
#		undef LANDSCAPE_PARALLAX_ENABLED
#	endif

	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#	if defined(DEFERRED)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#	else
	if (outputColorToAuxiliaryTarget)
		psout.NormalGlossiness.rgb = PreExposure::EncodeScene(psout.NormalGlossiness.rgb);
#	endif
#	if defined(LIGHTING_ORG_OPAQUE)
	// The HDR composite reads the alpha as how much of the scene the interface hides, and an unblended model hides all of it.
	psout.Diffuse.w = 1.0;
#	endif
	return psout;
#endif

#ifdef PSHADER
}
#	if defined(DCLF_PULLED)
#		include "SceneRenderer/LightingPixelStages.hlsli"
#	endif  // DCLF_PULLED
#endif      // PSHADER
