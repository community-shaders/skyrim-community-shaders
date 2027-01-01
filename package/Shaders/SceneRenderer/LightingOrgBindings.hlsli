#ifndef SCENERENDERER_LIGHTINGORGBINDINGS_HLSLI
#define SCENERENDERER_LIGHTINGORGBINDINGS_HLSLI

// The ORG build of the engine's Lighting draws, for DCLF's menu scenes family (Features/DrawcallLimitFix/Features/MenuViews). A draw's
// engine constants, permutation block, textures', samplers' heap indices and geometry are one latch region; a skinned draw's palettes
// another (ORG_LATCHED_BONES). The features that need the world's frame are off.
// LIGHTING_ORG_LINEAR (the menu models) keeps Linear Lighting and the features that belong to a material; the latch holds what they read
// (LIGHTING_ORG_FEATURES). The local map's land goes without them: its target shows the output with no exposure or tonemapping after it.
#define LIGHTING_ORG
#if defined(LIGHTING_ORG_LINEAR) && !defined(LANDSCAPE)
#	define LIGHTING_ORG_FEATURES
#endif
#undef LIGHT_LIMIT_FIX
#undef SKYLIGHTING
#undef CLOUD_SHADOWS
#undef TERRAIN_SHADOWS
#undef VOLUMETRIC_SHADOWS
#undef SCREEN_SPACE_SHADOWS
#undef SCREEN_SPACE_GI
#undef WETNESS_EFFECTS
#undef WATER_EFFECTS
#undef WATER_BLENDING
#undef TERRAIN_BLENDING
#undef TERRAIN_VARIATION
#undef EXP_HEIGHT_FOG
#undef PHYSICAL_SKY
#undef SSS
#undef LLFDEBUG
#if !defined(LIGHTING_ORG_FEATURES)
#	undef IBL
#	undef DYNAMIC_CUBEMAPS
#	undef EXTENDED_MATERIALS
#	undef EXTENDED_TRANSLUCENCY
#	undef CS_SKIN
#	undef CS_SKIN_SHADING
#	undef CS_HAIR_SHADING
#	undef CS_HAIR
#	undef GLINT
#endif
#if !defined(LIGHTING_ORG_LINEAR)
#	undef ENABLE_LL
#endif
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#define ORG_LATCHED_BONES
#define ORG_LATCHED_PERMUTATION LightingDraw
#include "Common/OrgResources.hlsli"

// LightingSceneConstants (MenuScenes.h): the rows of the engine's constant buffers as SetupTechnique, SetupMaterial and SetupGeometry
// wrote them (row_major matrices: their rows are the registers).
struct LightingOrgDraw
{
	float4 VSTechnique[4];  // VS b0: HighDetailRange, FogParam, FogNearColor, FogFarColor
	float4 VSMaterial[3];   // VS b1: LeftEyeCenter, RightEyeCenter, TexcoordOffset
	float4 VSGeometry[15];  // VS b2: World, PreviousWorld, EyePosition, LandBlendParams, TreeParams, WindTimers, TextureProj, IndexScale, WorldMapOverlayParameters (not read)
	float4 PSTechnique[3];  // PS b0: FogColor, ColourOutputClamp, VPOSOffset
	float4 PSMaterial[18];  // PS b1
	float4 PSGeometry[30];  // PS b2
	uint4 Descriptors;      // CS's permutation block: vertex, pixel, extra and extra feature descriptors
	float EffectRadius;
	uint BaseTextureIsWorking;
	uint RenderToUI;
	float AlphaTestRefRS;  // b11
	uint VertexStride;
	uint FirstIndex;
	uint NullTexture;      // a null 2D view: what a register CS binds past t15 reads in this build
	uint PositionsOffset;  // a dynamic shape's positions (float4 a vertex), from this draw's constants, modulo 2^32
	uint4 Textures[4];     // t0-t15 heap indices
	uint4 Samplers[4];     // s0-s15 sampler heap indices
	uint2 VertexAddress;
	uint2 IndexAddress;
	uint2 VertexLayout;
	uint2 Padding2;
#if defined(LIGHTING_ORG_FEATURES)
	// LightingFeatureConstants (MenuScenes.h). A texture the draw lacks is a null view of its kind.
	float4 SkinPerGeometry;  // CS Skin's b7, from here to SkinProfile
	float4 SkinMaterialFlags;
	float4 SkinProfile[7];     // SharedData::SkinData
	float4 MaterialObject[3];  // True PBR's b8 (PBR_MATO)
	uint4 CubemapTextures;     // t30, t31, t78, t79
	uint4 SkinResources;       // t71, t74, t72 and the sampler s15
	uint4 MaterialTextures;    // t20, t73, t76, t77
#endif
};

#include "Common/OrgSceneDraw.hlsli"

#define LIGHTING_ORG_RESOURCES(X)                  \
	X(SHARED, ConstantBuffer, Shared, 0)           \
	X(LATCH, LightingOrgDraw, LightingDraw, 2)     \
	X(EXTERN_LATCH, OrgSceneBones, Bones, 9)       \
	X(EXTERN_LATCH, OrgSceneFrameRows, Frame, 12)  \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17) \
	X(UNREAD_LATCH, DirectionalShadowLightData, DirectionalShadowLight, 98)
ORG_PUSH_BLOCK(LIGHTING_ORG_RESOURCES(ORG_HANDLE))
LIGHTING_ORG_RESOURCES(ORG_RESOURCE)

#if defined(LIGHTING_ORG_FEATURES)
static uint OrgHandle_EnvReflectionsTexture = LightingDraw.CubemapTextures.x;
static uint OrgHandle_EnvTexture = LightingDraw.CubemapTextures.y;
static uint OrgHandle_StaticDiffuseIBLTexture = LightingDraw.CubemapTextures.z;
static uint OrgHandle_StaticSpecularIBLTexture = LightingDraw.CubemapTextures.w;
static uint OrgHandle_TexSkinDetailNormal = LightingDraw.SkinResources.z;
static uint OrgHandle_DetailSampler = LightingDraw.SkinResources.w;
static uint OrgHandle_Glint2023NoiseMap = LightingDraw.MaterialTextures.x;
static uint OrgHandle_TexTangentShift = LightingDraw.MaterialTextures.y;
static uint OrgHandle_EnvIBLTexture = LightingDraw.MaterialTextures.z;
static uint OrgHandle_SkyIBLTexture = LightingDraw.MaterialTextures.w;
#endif

#include "Common/OrgSceneDrawBindings.hlsli"

/** @brief The latched slot below t16 and of CS Skin's textures, else the null view: CS's registers, read only by the features this build turns off. */
uint LightingOrgTexture(uint a_register)
{
#if defined(LIGHTING_ORG_FEATURES)
	if (a_register == 71 || a_register == 74)
		return a_register == 71 ? LightingDraw.SkinResources.x : LightingDraw.SkinResources.y;
#endif
	return a_register < 16 ? LightingDraw.Textures[a_register >> 2][a_register & 3] : LightingDraw.NullTexture;
}

// Lighting.hlsl declares its textures and samplers with these.
#define LIGHTING_SRV(T, N, R) static T N = ResourceDescriptorHeap[LightingOrgTexture(R)];
#define LIGHTING_SAMPLER(T, N, R) static T N = SamplerDescriptorHeap[LightingDraw.Samplers[(R) >> 2][(R) & 3]];

#define DCLF_PULLED_VERTICES
#include "Common/DCLFVertexPull.hlsli"
#undef DCLF_PULLED_VERTICES

#endif
