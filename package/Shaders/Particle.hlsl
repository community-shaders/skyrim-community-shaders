// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

// The ORG build is the precipitation family's: the ENVCUBE techniques (rain, snow). Drawcall Limit Fix's builds (DCLF_BINDLESS,
// Features/ParticleShader) take the Particle techniques: a shader effect's particle shader geometry.
#if defined(CS_ORG_BINDLESS) && !defined(DCLF_BINDLESS)
#	define PARTICLE_ORG
#endif
#if defined(PARTICLE_ORG) && !defined(ENVCUBE)
#	error "the ORG build is only the ENVCUBE techniques (4, 5)"
#endif
#if defined(DCLF_BINDLESS) && defined(ENVCUBE)
#	error "Drawcall Limit Fix builds only the Particle techniques (0-3)"
#endif

#if defined(PARTICLE_ORG)
// The ORG build (Drawcall Limit Fix's precipitation family, Features/DrawcallLimitFix/Features/Precipitation): the ENVCUBE techniques
// (rain, snow) drawn by the graph in the engine's place.
// One push block serves both stages, laid out as Water.hlsl's (the same headers and the same latches): a draw's engine constants
// (VS PerTechnique and PerGeometry, PS PerGeometry), its descriptors, its textures' and samplers' heap indices and its geometry are
// one latch region; Light Limit Fix's strict lights (PS b3) and the directional shadow record (t98) follow it. The shared constants and
// the headers' other resources come from the heap through the push block.
#	define ORG_SHARED_CONSTANTS
#	define ORG_HEADER_RESOURCES
// The permutation block is the draw's (ParticleOrgPermutation), not a shared buffer.
#	define DCLF_PULLED_ROWS
#	define SKYLIGHTING_PROBE_REGISTER t50
#	include "Common/OrgResources.hlsli"
#	include "Common/PhysicalSkyOrgHandles.hlsli"

// A draw's latched values, as the engine's SetupTechnique and SetupGeometry wrote its constant buffers (c rows in the D3D11 shaders'
// layout). Matrices are rows: a latch is loaded with Load<T>, which does not keep row_major. 736 bytes.
// The vertex stage takes no shared view: DXC 1.9's SPIR-V for a stage that pulls its vertices (raw buffer loads) and reads one (a static
// ConstantBuffer) fails validation. What it needs of the shared constants belongs in this struct.
// Real Rain's part, 128 bytes: SharedData::realRainSettings' values the vertex stage reads under the same names, and what it derives from
// the frame's constants. Zero for snow.
struct ParticleOrgRain
{
	float4 TextureBounds;
	float4 DropVelocity;
	float4 GustPush;
	float4 CameraVelocity;
	float2 TextureRadiusScale;
	float2 ProjectionScale;  // CameraProj's x and y scale
	float2 RenderSize;       // the world's part of the screen targets, in pixels
	float FallPhase;
	float MotionStretch;
	float RainVisibility;
	float RainRate;
	float Storminess;
	uint Enable;
	uint CopyIndexCount;  // the volume's index count: the draw repeats it once per copy
	uint RaindropNormals;  // heap index
	float EyeHeight;       // the drawn camera's world height
	uint RainPadding;
};

struct ParticleOrgDraw
{
	float4 VSTechnique[1];  // VS b0: ScaleAdjust
	float4 VSGeometry[23];  // VS b2: WorldViewProj, WorldView, PrecipitationOcclusionWorldViewProj, fVars0-4, Color1-3, Velocity, Acceleration, Wind
	float4 PSGeometry[2];   // PS b2: ColorScale, TextureSize
	uint4 Descriptors;  // CS's permutation block: vertex, pixel, extra and extra feature descriptors
	float EffectRadius;
	uint VertexStride;
	uint FirstIndex;
	uint Padding0;
	uint4 Textures;  // t0-t3 heap indices
	uint4 Samplers;  // s0-s3 sampler heap indices
	uint2 VertexAddress;
	uint2 IndexAddress;
	uint2 VertexLayout;  // an ENVCUBE draw's VertexDesc
	uint2 Padding;
	PhysSkyOrgHandles PhysSky;  // Physical Sky's resources and samplers, the same for every draw of a run
	ParticleOrgRain Rain;
};

#	define PARTICLE_ORG_RESOURCES(X)                                                      \
		X(SHARED, ConstantBuffer, Shared, 0)                                                 \
		X(LATCH, ParticleOrgDraw, ParticleDraw, 2)                                           \
		X(EXTERN_LATCH, StrictLightDataValues, StrictLightData, 3)                           \
		X(EXTERN, Texture2D<float4>, DepthTexture, 17)                                       \
		X(EXTERN, Texture2D<float2>, SharedShadowMap, 18)                                    \
		X(EXTERN, Texture3D<float4>, ExponentialHeightFogIntegratedLightScattering, 19)      \
		X(EXTERN, Texture3D<float4>, ExponentialHeightFogIntegratedLightScatteringFar, 22)   \
		X(EXTERN, TextureCube<float>, CloudShadowsTexture, 25)                               \
		X(EXTERN, TextureCube<float>, CloudSelfShadowTexture, 26)                            \
		X(EXTERN, TextureCube<float3>, EnvReflectionsTexture, 30)                            \
		X(EXTERN, TextureCube<float3>, EnvTexture, 31)                                       \
		X(EXTERN, StructuredBuffer<Light>, lights, 35)                                       \
		X(EXTERN, StructuredBuffer<uint>, lightList, 36)                                     \
		X(EXTERN, StructuredBuffer<LightGrid>, lightGrid, 37)                                \
		X(EXTERN, Texture3D<sh2>, SkylightingProbeArray, 50)                                 \
		X(EXTERN, Texture2D<float2>, ShadowHeightTexture, 60)                                \
		X(EXTERN, Texture2D<float4>, TexPrecipOcclusion, 70)                                 \
		X(EXTERN, Texture2D<sh2>, EnvIBLTexture, 76)                                         \
		X(EXTERN, Texture2D<sh2>, SkyIBLTexture, 77)                                         \
		X(EXTERN_LATCH, DirectionalShadowLightData, DirectionalShadowLight, 98)              \
		X(EXTERN, StructuredBuffer<LocalShadowData>, LocalShadows, 102)                      \
		X(EXTERN, Texture2DArray<float>, LocalShadowMaps, 103)
ORG_PUSH_BLOCK(PARTICLE_ORG_RESOURCES(ORG_HANDLE))
PARTICLE_ORG_RESOURCES(ORG_RESOURCE)
// Physical Sky's header reads its resources through these.
PHYS_SKY_ORG_HANDLES(ParticleDraw.PhysSky)
#endif

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/SharedData.hlsli"
#if defined(DCLF_BINDLESS)
#	include "Common/DCLFObjects.hlsli"
#endif
#if defined(PHYSICAL_SKY) && defined(RAIN)
#	include "PhysicalSky/Lightning.hlsli"
#endif

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
#	if defined(PARTICLE_ORG) && defined(VSHADER)
#		define REAL_RAIN_SIZE_SETTINGS ParticleDraw.Rain
#	endif
#	include "RealRain/Raindrop.hlsli"

namespace Raindrop
{
	static const float MinimumRadiusPixels = 1.0;  // Smaller drops widen to this and fade by the area they gained
	// Share of the camera's velocity in the streaks, so running at the rain streaks it towards you. Below 1, because at
	// full share drops right in front of the camera smear into long bright streaks
	static const float CameraStreakShare = 0.33;

	/** @brief A drop's size and fall speed relative to the reference drop. */
	struct Variant
	{
		float radius;      ///< True radius in game units
		float speedScale;  ///< Fall speed relative to the reference drop, in steps of 1 / SpeedSteps
	};

	/** @brief Size and speed of the drop at seed (the position its four corners share), drawn by cross-section. */
	Variant GetVariant(float3 seed)
	{
		const float diameter = SampleVisibleDiameter(asuint(seed), MinimumDiameter, MaximumDiameter);
		Variant variant;
		variant.radius = 0.5e-3 * diameter / GAME_UNIT_TO_M;
		variant.speedScale = SpeedScale(diameter);
		return variant;
	}
}
#endif

#if defined(VSHADER)
struct VS_INPUT
{
	float4 Position: POSITION0;
#	if !defined(ENVCUBE)
	float4 Normal: NORMAL0;
#	endif
	float4 TexCoord0: TEXCOORD0;
#	if defined(ENVCUBE)
	float4
#	else
	int4
#	endif
		TexCoord1: TEXCOORD1;
#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
	uint InstanceID: SV_InstanceID;
#	endif
};
#endif

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float4 Color: COLOR0;
	float2 TexCoord0: TEXCOORD0;
#if defined(ENVCUBE)
	float4 PrecipitationOcclusionTexCoord: TEXCOORD1;
#endif
#if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
	float3 RaindropData: TEXCOORD2;  // xy: raindrop texture UV, z: coverage after widening and spreading over the streak
#endif
#if defined(DCLF_PULLED)
	nointerpolation uint DCLFDrawInstance: TEXCOORD15;
#endif
#if defined(DCLF_BINDLESS)
	nointerpolation float DCLFColorScale: TEXCOORD3;  // SetupGeometry's PS ColorScale, which only the vertex stage's block holds
#endif
};

#ifdef VSHADER
#	if defined(PARTICLE_ORG)
static float2 ScaleAdjust = ParticleDraw.VSTechnique[0].xy;
static float4x4 WorldViewProj = float4x4(ParticleDraw.VSGeometry[0], ParticleDraw.VSGeometry[1], ParticleDraw.VSGeometry[2], ParticleDraw.VSGeometry[3]);
static float4x4 WorldView = float4x4(ParticleDraw.VSGeometry[4], ParticleDraw.VSGeometry[5], ParticleDraw.VSGeometry[6], ParticleDraw.VSGeometry[7]);
static float4x4 PrecipitationOcclusionWorldViewProj =
	float4x4(ParticleDraw.VSGeometry[8], ParticleDraw.VSGeometry[9], ParticleDraw.VSGeometry[10], ParticleDraw.VSGeometry[11]);
// The rows after the three matrices.
#		define PARTICLE_ORG_ROW(N) ParticleDraw.VSGeometry[(N) + 12]
static float4 fVars0 = PARTICLE_ORG_ROW(0);
static float4 fVars1 = PARTICLE_ORG_ROW(1);
static float4 fVars2 = PARTICLE_ORG_ROW(2);
static float4 fVars3 = PARTICLE_ORG_ROW(3);
static float4 fVars4 = PARTICLE_ORG_ROW(4);
static float4 Color1 = PARTICLE_ORG_ROW(5);
static float4 Color2 = PARTICLE_ORG_ROW(6);
static float4 Color3 = PARTICLE_ORG_ROW(7);
static float4 Velocity = PARTICLE_ORG_ROW(8);
static float4 Acceleration = PARTICLE_ORG_ROW(9);
static float4 Wind = PARTICLE_ORG_ROW(10);
#	elif defined(DCLF_BINDLESS)
// Drawcall Limit Fix's draws (Features/ParticleShader). The geometry's palette block holds what SetupGeometry and SetupTechnique write
// (ParticleShaderRows.cpp): rows 0-10 fVars0-Wind, row 11 ScaleAdjust.xy, the pixel stage's ColorScale and the quad count (asuint w), then the quads' vertices.
// WorldViewProj is the frame's ViewProj times the placement's world made relative to the eye, as SetupGeometry builds it.
#		if defined(__hlsl_dx_compiler) && !defined(__spirv__)
// DXIL refuses two blocks at one register, and FrameBuffer's PerFrame is b12 too (Effect.hlsl's VS_PerFrame).
cbuffer VS_PerFrame : register(b12, space1)
#		else
cbuffer VS_PerFrame : register(b12)
#		endif
{
	row_major float4x4 ScreenProj : packoffset(c0);
	row_major float4x4 ViewProj : packoffset(c8);
	float3 BonesPivot : packoffset(c40);
	float3 PreviousBonesPivot : packoffset(c41);
};

static float2 ScaleAdjust;
static row_major float4x4 WorldViewProj;
static float4 fVars0;
static float4 fVars1;
static float4 fVars2;
static float4 fVars3;
static float4 fVars4;
static float4 Color1;
static float4 Color2;
static float4 Color3;
static float4 Velocity;
static float4 Acceleration;
static float4 Wind;
static uint ParticleBlock;  // the block's first row in DCLFPalettes
static uint ParticleQuads;  // the snapshot's quads: vertices past them degenerate

/** @brief The draw's constants from its object's block and placement. Called first by each main. */
void ParticleHeaderStatics()
{
	ParticleBlock = DCLFObjects[DCLFObjectIndex].DCLFBoneOffset;
	fVars0 = DCLFPalettes[ParticleBlock + 0];
	fVars1 = DCLFPalettes[ParticleBlock + 1];
	fVars2 = DCLFPalettes[ParticleBlock + 2];
	fVars3 = DCLFPalettes[ParticleBlock + 3];
	fVars4 = DCLFPalettes[ParticleBlock + 4];
	Color1 = DCLFPalettes[ParticleBlock + 5];
	Color2 = DCLFPalettes[ParticleBlock + 6];
	Color3 = DCLFPalettes[ParticleBlock + 7];
	Velocity = DCLFPalettes[ParticleBlock + 8];
	Acceleration = DCLFPalettes[ParticleBlock + 9];
	Wind = DCLFPalettes[ParticleBlock + 10];
	const float4 frame = DCLFPalettes[ParticleBlock + 11];
	ScaleAdjust = frame.xy;
	ParticleQuads = asuint(frame.w);
	const DCLFPlacement placement = DCLFPlacements[DCLFObjectIndex];
	const row_major float4x4 world = float4x4(placement.World[0] - float4(0, 0, 0, BonesPivot.x), placement.World[1] - float4(0, 0, 0, BonesPivot.y),
		placement.World[2] - float4(0, 0, 0, BonesPivot.z), float4(0, 0, 0, 1));
	WorldViewProj = mul(ViewProj, world);
}
#	else
cbuffer PerTechnique : register(b0)
{
	float2 ScaleAdjust : packoffset(c0);
};

#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
// Set only by RealRain::DrawDropCopies; the engine's own draw reads 0
cbuffer RainCopy : register(b7)
{
	uint IsDropCopy;
};
#	endif

// Packed explicitly: Drawcall Limit Fix's pulled-source rewrite reads every line of these blocks, in any branch.
cbuffer PerGeometry : register(b2)
{
	row_major float4x4 WorldViewProj : packoffset(c0);
	row_major float4x4 WorldView : packoffset(c4);
#	if defined(ENVCUBE)
	row_major float4x4 PrecipitationOcclusionWorldViewProj : packoffset(c8);
	float4 fVars0 : packoffset(c12);
	float4 fVars1 : packoffset(c13);
	float4 fVars2 : packoffset(c14);
	float4 fVars3 : packoffset(c15);
	float4 fVars4 : packoffset(c16);
	float4 Color1 : packoffset(c17);
	float4 Color2 : packoffset(c18);
	float4 Color3 : packoffset(c19);
	float4 Velocity : packoffset(c20);
	float4 Acceleration : packoffset(c21);
	float4 Wind : packoffset(c22);
#	else
	float4 fVars0 : packoffset(c8);
	float4 fVars1 : packoffset(c9);
	float4 fVars2 : packoffset(c10);
	float4 fVars3 : packoffset(c11);
	float4 fVars4 : packoffset(c12);
	float4 Color1 : packoffset(c13);
	float4 Color2 : packoffset(c14);
	float4 Color3 : packoffset(c15);
	float4 Velocity : packoffset(c16);
	float4 Acceleration : packoffset(c17);
	float4 Wind : packoffset(c18);
#	endif
}
#	endif

#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
// The vertex stage's view of Real Rain's settings and the frame's constants, which the ORG build has in the draw's latch
#		if defined(PARTICLE_ORG)
#			define RAIN_SETTINGS ParticleDraw.Rain
static uint IsDropCopy = 0;
float2 RainProjectionScale() { return ParticleDraw.Rain.ProjectionScale; }
float2 RainRenderSize() { return ParticleDraw.Rain.RenderSize; }
float RainEyeHeight() { return ParticleDraw.Rain.EyeHeight; }
#		else
#			define RAIN_SETTINGS SharedData::realRainSettings
float2 RainProjectionScale() { return float2(FrameBuffer::CameraProj[0][0], FrameBuffer::CameraProj[1][1]); }
float2 RainRenderSize() { return SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy; }
float RainEyeHeight() { return FrameBuffer::CameraPosAdjust.z; }
#		endif
#	endif

float2x2 GetRotationMatrix(float angle)
{
	float sine, cosine;
	sincos(angle, sine, cosine);

	return float2x2(float2(cosine, -sine), float2(sine, cosine));
}

#	if defined(PARTICLE_ORG) || defined(DCLF_BINDLESS)
VS_OUTPUT ParticleVertex(VS_INPUT input)
#	else
VS_OUTPUT main(VS_INPUT input)
#	endif
{
	VS_OUTPUT vsout;

#	if defined(ENVCUBE)
#		if defined(RAIN)
	float2 positionOffset = input.TexCoord1.xy;
#		else
	float2x2 rotationMatrix = GetRotationMatrix(fVars0.w);
	float2 positionOffset = mul(rotationMatrix, input.TexCoord1.xy) * ScaleAdjust + mul(rotationMatrix, input.TexCoord1.zw);
#		endif

	float3 dropOffset = 0.0;
#		if defined(RAIN) && defined(REAL_RAIN)
	// Each copy of the rain volume adds drops the engine leaves out, shifted by a fixed random offset per instance
	if (RAIN_SETTINGS.Enable && IsDropCopy)
		dropOffset = ((Random::pcg3d(uint3(input.InstanceID + 1, 0x5241u, 0x494Eu)) >> 8) / 16777216.0) * fVars2.x;
	const Raindrop::Variant variant = Raindrop::GetVariant(input.Position.xyz + dropOffset);
	// Each drop falls at its own terminal velocity: replace the engine's vertical offset with this drop's share of the fall phase.
	// The volume is placed at the camera plus its forward offset (fVars1): both come off here, so a drop keeps its height in the
	// world as the camera rises, falls or tilts
	if (RAIN_SETTINGS.Enable) {
		dropOffset.z += variant.speedScale * RAIN_SETTINGS.FallPhase - RainEyeHeight() - fVars1.z - fVars0.z;
		// Wind drift beyond the engine's, plus gust push
		dropOffset.xy += RAIN_SETTINGS.GustPush.xy;
	}
#		endif
	float3 normalizedPosition = (fVars0.xyz + dropOffset + input.Position.xyz) / fVars2.xxx;
	bool plainWrap = false;
#		if defined(RAIN) && defined(REAL_RAIN)
	// Plain wrap: the fall phase runs negative, and the engine's mirrored wrap would put those drops under the ground
	plainWrap = RAIN_SETTINGS.Enable;
#		endif
	if (plainWrap)
		normalizedPosition = frac(normalizedPosition);
	else
		normalizedPosition = normalizedPosition >= -normalizedPosition ? frac(abs(normalizedPosition)) :
		                                                                 -frac(abs(normalizedPosition));

	float4 msPosition;
	msPosition.xyz = normalizedPosition * fVars2.xxx + (-(fVars2.x * 0.5).xxx + fVars1.xyz);
	msPosition.w = 1;

#		if defined(RAIN) && defined(REAL_RAIN)
	vsout.RaindropData.z = 1.0;
	if (RAIN_SETTINGS.Enable) {
		// Physically sized drop, centered on the vanilla streak and stretched along its motion
		float2 corner = sign(input.TexCoord1.xy);
		// Streak along the measured motion once it exists; the engine's Velocity is a fixed vector
		const float4 dropVelocity = RAIN_SETTINGS.DropVelocity;
		const float2 relativeDrift = dropVelocity.xy + RAIN_SETTINGS.GustPush.zw - Raindrop::CameraStreakShare * RAIN_SETTINGS.CameraVelocity.xy;
		const float3 velocity = float3(relativeDrift, dropVelocity.z * variant.speedScale);
		float3 motion = dropVelocity.w > 0.0 ? velocity * Raindrop::ShutterTime * RAIN_SETTINGS.MotionStretch :
		                                       Velocity.xyz * abs(input.TexCoord1.y) * RAIN_SETTINGS.MotionStretch;
		// The streak trails behind the drop
		float4 center = msPosition - float4(motion * 0.5, 0);
		float4 leading = mul(WorldViewProj, center + float4(motion * 0.5, 0));
		float4 trailing = mul(WorldViewProj, center - float4(motion * 0.5, 0));
		float4 dropPosition = lerp(trailing, leading, corner.y * 0.5 + 0.5);

		const float2 renderSize = RainRenderSize();
		const float2 projectionScale = abs(RainProjectionScale());
		const float dropRadius = variant.radius;
		float2 radiusClip = dropRadius * RAIN_SETTINGS.TextureRadiusScale * projectionScale;
		float2 radiusPixels = radiusClip * renderSize * 0.5 / max(abs(dropPosition.w), EPSILON_DIVISION);
		float rasterScale = max(1.0, Raindrop::MinimumRadiusPixels / max(min(radiusPixels.x, radiusPixels.y), EPSILON_DIVISION));
		float2 motionPixels = (leading.xy / max(abs(leading.w), EPSILON_DIVISION) - trailing.xy / max(abs(trailing.w), EPSILON_DIVISION)) * renderSize * 0.5;

		// The drop covers its own area once per exposure, spread over its streak at the width the eye resolves. Drawn at
		// least a pixel wide with that coverage, times Rain Visibility (1 is physical)
		float radius = sqrt(radiusPixels.x * radiusPixels.y);
		float eyeRadius = max(radius, 0.25 * Raindrop::EyeAcuity * projectionScale.y * renderSize.y);
		float motionLength = length(motionPixels);
		float eyeArea = Math::PI * eyeRadius * eyeRadius + 2.0 * eyeRadius * motionLength;
		vsout.RaindropData.z = saturate(RAIN_SETTINGS.RainVisibility * Math::PI * radius * radius / max(eyeArea, EPSILON_DIVISION));

		vsout.Position = dropPosition;
		vsout.Position.xy += corner * radiusClip * rasterScale;
	} else
#		endif
	{
		float4 viewPosition = mul(WorldViewProj, msPosition);
#		if defined(RAIN)
		float4 adjustedMsPosition = msPosition - float4(Velocity.xyz, 0);
		float positionBlendParam = 0.5 * (1 + input.TexCoord1.y);
		float4 adjustedViewPosition = mul(WorldViewProj, adjustedMsPosition);
		float4 finalViewPosition = lerp(adjustedViewPosition, viewPosition, positionBlendParam);
#		else
		float4 finalViewPosition = viewPosition;
#		endif
		vsout.Position.xy = positionOffset + finalViewPosition.xy;
		vsout.Position.zw = finalViewPosition.zw;
	}
	vsout.Color.xyz = 1.0.xxx;
	vsout.Color.w = fVars1.w;

	vsout.TexCoord0.xy = input.TexCoord0.xy;

	float4 precipitationOcclusionTexCoord = mul(PrecipitationOcclusionWorldViewProj, msPosition);
	precipitationOcclusionTexCoord.y = -precipitationOcclusionTexCoord.y;
	vsout.PrecipitationOcclusionTexCoord = precipitationOcclusionTexCoord;
#	else
	float tmp2 = input.Normal.w * input.Position.w;
	float tmp1 = tmp2 / fVars0.y;

	float uvScale1, uvScale2, tmp3, tmp4;
	if (tmp1 > fVars2.w) {
		uvScale1 = fVars2.y;
		uvScale2 = 0;
		tmp3 = fVars2.w;
		tmp4 = 1;
	} else if (tmp1 > fVars2.z) {
		uvScale1 = fVars2.x;
		uvScale2 = fVars2.y;
		tmp3 = fVars2.z;
		tmp4 = fVars2.w;
	} else {
		uvScale1 = 0;
		uvScale2 = fVars2.x;
		tmp3 = 0;
		tmp4 = fVars2.z;
	}
	float uvScaleParam = (tmp1 - tmp3) / (tmp4 - tmp3);
	float uvScale = lerp(uvScale1, uvScale2, uvScaleParam);

	vsout.TexCoord0.xy = fVars4.xy * input.TexCoord1.xy;

	float2 uv1 = (input.TexCoord1.zw * 2.0.xx - 1.0.xx) * uvScale;
	float uvAngle = input.TexCoord0.y * input.Position.w + input.TexCoord0.x;
	float2x2 rotationMatrix = GetRotationMatrix(uvAngle);
	float2 positionOffset = mul(rotationMatrix, uv1);

	float4 msPosition;
	msPosition.xyz = -fVars3.xyz +
	                 (((input.Normal.xyz * fVars0.www + Acceleration.xyz) * (tmp2 * tmp2)) * 0.5 +
						 (((fVars0.zzz * input.Normal.xyz) * input.TexCoord0.zzz +
							  (normalize(-Wind.xyz + input.Position.xyz) * Wind.www + Velocity.xyz)) *
								 tmp2 +
							 input.Position.xyz));
	msPosition.w = 1;

	float4 viewPosition = mul(WorldViewProj, msPosition);
	vsout.Position.xy = positionOffset * ScaleAdjust + viewPosition.xy;
	vsout.Position.zw = viewPosition.zw;

	float4 color1, color2;
	float colorTmp1, colorTmp2;
	if (tmp1 > fVars1.z) {
		color1 = Color3.xyzw;
		color2 = float4(Color3.xyz, 0);
		colorTmp1 = fVars1.z;
		colorTmp2 = 1;
	} else if (tmp1 > fVars1.y) {
		color1 = Color2.xyzw;
		color2 = Color3.xyzw;
		colorTmp1 = fVars1.y;
		colorTmp2 = fVars1.z;
	} else if (tmp1 > fVars1.x) {
		color1 = Color1.xyzw;
		color2 = Color2.xyzw;
		colorTmp1 = fVars1.x;
		colorTmp2 = fVars1.y;
	} else {
		color1 = float4(Color1.xyz, 0);
		color2 = Color1.xyzw;
		colorTmp1 = 0;
		colorTmp2 = fVars1.x;
	}
#		if !defined(GRAYSCALE_TO_COLOR)
	color1.rgb = ColorManagement::SRGBToWorking(color1.rgb);
	color2.rgb = ColorManagement::SRGBToWorking(color2.rgb);
#		endif
	float colorParam = (tmp1 - colorTmp1) / (colorTmp2 - colorTmp1);
	float4 color = lerp(color1, color2, colorParam);

	vsout.Color.w = fVars3.w * color.w;
	vsout.Color.xyz = color.xyz;
#	endif

#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
	// Corner offsets are +-particle size; their sign picks the corner of the drop's covered area in the raindrop texture, so one drop fills each particle
	vsout.RaindropData.xy = lerp(RAIN_SETTINGS.TextureBounds.xy, RAIN_SETTINGS.TextureBounds.zw, step(0, input.TexCoord1.xy));
#	endif

	return vsout;
}

#	if defined(PARTICLE_ORG)
#		define DCLF_PULLED_VERTICES
#		include "Common/DCLFVertexPull.hlsli"

/** @brief The draw's vertex a_vertexID, pulled as the input assembler reads it: its 16-bit index, then its attributes. */
VS_INPUT ParticlePullVertex(uint a_vertexID)
{
	const uint indexNumber = ParticleDraw.FirstIndex + a_vertexID;
	const uint indexWord = DeviceLoad(uint, DeviceRefAdd(ParticleDraw.IndexAddress, (indexNumber * 2) & ~3u));
	const uint index = (indexNumber & 1) ? (indexWord >> 16) : (indexWord & 0xFFFF);

	VS_INPUT input = (VS_INPUT)0;
	DCLFDrawVertexLayout = ParticleDraw.VertexLayout;
	DCLFStream first = { ParticleDraw.VertexAddress, ParticleDraw.VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	DCLFStreamsAt(index, first, second);
	input.Position = DCLFPullPosition(first, second);
	// TEXCOORD0 is R16G16 (the input assembler gives z 0 and w 1), TEXCOORD1 R16G16B16A16 (VertexInput.cpp, BuildVertexElements).
	input.TexCoord0 = float4(DCLFPullHalf2(1, first, second), 0, 1);
	input.TexCoord1 = DCLFPullHalf4(2, first, second);
	return input;
}

VS_OUTPUT main(uint a_vertexID: SV_VertexID)
{
#		if defined(RAIN) && defined(REAL_RAIN)
	// The draw repeats the rain volume's indices once per copy; the first is the engine's own
	const uint volume = max(ParticleDraw.Rain.CopyIndexCount, 1u);
	const uint copy = a_vertexID / volume;
	VS_INPUT input = ParticlePullVertex(a_vertexID - copy * volume);
	IsDropCopy = copy;
	input.InstanceID = max(copy, 1u) - 1u;
	return ParticleVertex(input);
#		else
	return ParticleVertex(ParticlePullVertex(a_vertexID));
#		endif
}
#	elif defined(DCLF_BINDLESS)
/**
 * @brief The block's vertex a_vertex, as the engine's quad writer left it (three rows: POSITION, NORMAL, TEXCOORD0.xyz and TEXCOORD1
 * as R8G8B8A8_SINT in w), shaded by the engine's stage. The draw's indices are DCLF's quad pattern (ParticleShaderRows.cpp), so the
 * vertex is the index. A vertex past the snapshot's quads gives w = 0: its triangles are dropped.
 */
VS_OUTPUT DCLFParticleVertex(uint a_vertex)
{
	ParticleHeaderStatics();
	[branch] if ((a_vertex >> 2) >= ParticleQuads)
	{
		return (VS_OUTPUT)0;
	}
	const uint row = ParticleBlock + 12 + a_vertex * 3;
	VS_INPUT input;
	input.Position = DCLFPalettes[row];
	input.Normal = DCLFPalettes[row + 1];
	const float4 third = DCLFPalettes[row + 2];
	input.TexCoord0 = float4(third.xyz, 1);
	const int packed = asint(third.w);
	input.TexCoord1 = int4((packed << 24) >> 24, (packed << 16) >> 24, (packed << 8) >> 24, packed >> 24);
	VS_OUTPUT vsout = ParticleVertex(input);
	vsout.DCLFColorScale = DCLFPalettes[ParticleBlock + 11].z;
	return vsout;
}

#		if defined(DCLF_PULLED)
// Drawcall Limit Fix's plain draws (Effect.hlsl's pulled vertex): the draw's object word comes from its sequence.
VS_OUTPUT DCLFPulledVertex(uint a_vertex, uint a_instance)
{
	const DeviceRef sequence = DCLFDrawSequence(a_instance);
	const uint4 rows = DCLFSequenceRows(sequence);
	DCLFObjectWord = DCLFSequenceObjectWord(sequence);
	DCLFPipelineRowAddress = rows.xy;
	DCLFMaterialRowAddress = rows.zw;
	VS_OUTPUT vsout = DCLFParticleVertex(a_vertex);
	vsout.DCLFDrawInstance = a_instance;
	return vsout;
}

// Keyed on a wave-uniform instance (Effect.hlsl's pulled main): the draw's lookups are scalar.
VS_OUTPUT main(uint a_vertex : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT)
{
	DCLF_ADD_START_INSTANCE(a_instance);
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	// At most a wave's lanes of passes; the exit is one unsigned compare (AGENTS.md: an `||` of equalities miscompiles on AMD RDNA2).
	[loop] for (uint pass = 0; pass < 64; ++pass) {
		const uint drawInstance = WaveReadLaneFirst(a_instance);
		[branch] if (min(drawInstance ^ a_instance, 63u - pass) == 0u) {
			const bool last = pass == 63u;
			vsout = DCLFPulledVertex(a_vertex, last ? a_instance : drawInstance);
			break;
		}
	}
	return vsout;
}
#		else
VS_OUTPUT main(uint a_vertex : SV_VertexID)
{
	return DCLFParticleVertex(a_vertex);
}
#		endif
#	endif
#endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
	float4 Normal: SV_Target1;
};

#ifdef PSHADER

#	if defined(LIGHT_LIMIT_FIX)
#		include "LightLimitFix/LightLimitFix.hlsli"
#	endif

#	if defined(PARTICLE_ORG)
static SamplerState SampSourceTexture = SamplerDescriptorHeap[ParticleDraw.Samplers.x];
#		if defined(GRAYSCALE_TO_COLOR) || defined(GRAYSCALE_TO_ALPHA)
static SamplerState SampGrayscaleTexture = SamplerDescriptorHeap[ParticleDraw.Samplers.y];
#		endif
#		if defined(ENVCUBE)
static SamplerState SampPrecipitationOcclusionTexture = SamplerDescriptorHeap[ParticleDraw.Samplers.z];
static SamplerState SampUnderwaterMask = SamplerDescriptorHeap[ParticleDraw.Samplers.w];
#		endif

static Texture2D<float4> TexSourceTexture = ResourceDescriptorHeap[ParticleDraw.Textures.x];
#		if defined(GRAYSCALE_TO_COLOR) || defined(GRAYSCALE_TO_ALPHA)
static Texture2D<float4> TexGrayscaleTexture = ResourceDescriptorHeap[ParticleDraw.Textures.y];
#		endif
#		if defined(ENVCUBE)
static Texture2D<float4> TexPrecipitationOcclusionTexture = ResourceDescriptorHeap[ParticleDraw.Textures.z];
static Texture2D<float4> TexUnderwaterMask = ResourceDescriptorHeap[ParticleDraw.Textures.w];
#		endif
#		if defined(RAIN) && defined(REAL_RAIN)
static Texture2D<float4> TexRaindropNormals = ResourceDescriptorHeap[ParticleDraw.Rain.RaindropNormals];
#		endif

static float ColorScale = ParticleDraw.PSGeometry[0].x;
static float3 TextureSize = ParticleDraw.PSGeometry[1].xyz;
#	else
SamplerState SampSourceTexture : register(s0);
#	if defined(GRAYSCALE_TO_COLOR) || defined(GRAYSCALE_TO_ALPHA)
SamplerState SampGrayscaleTexture : register(s1);
#	endif
#	if defined(ENVCUBE)
SamplerState SampPrecipitationOcclusionTexture : register(s2);
SamplerState SampUnderwaterMask : register(s3);
#	endif

Texture2D<float4> TexSourceTexture : register(t0);
#	if defined(GRAYSCALE_TO_COLOR) || defined(GRAYSCALE_TO_ALPHA)
Texture2D<float4> TexGrayscaleTexture : register(t1);
#	endif
#	if defined(ENVCUBE)
Texture2D<float4> TexPrecipitationOcclusionTexture : register(t2);
Texture2D<float4> TexUnderwaterMask : register(t3);
#	endif
#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
Texture2D<float4> TexRaindropNormals : register(t80);
#	endif

cbuffer PerGeometry : register(b2)
{
	float ColorScale : packoffset(c0);
	float3 TextureSize : packoffset(c1);
};
#	endif

#	define LinearSampler SampSourceTexture
#	include "Common/Permutation.hlsli"
#	include "Common/ShadowSampling.hlsli"
#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(PARTICLE_ORG)
/** @brief The draw's permutation block (Permutation.hlsli, DCLF_PULLED_ROWS), set by main before anything reads it. */
void ParticleOrgPermutation()
{
	Permutation::VertexShaderDescriptor = ParticleDraw.Descriptors.x;
	Permutation::PixelShaderDescriptor = ParticleDraw.Descriptors.y;
	Permutation::ExtraShaderDescriptor = ParticleDraw.Descriptors.z;
	Permutation::ExtraFeatureDescriptor = ParticleDraw.Descriptors.w;
	Permutation::EffectRadius = ParticleDraw.EffectRadius;
}
#	endif

#	if defined(DYNAMIC_CUBEMAPS)
#		define SampColorSampler SampSourceTexture
#		include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	endif

#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
#		define REFRACTIVE_RAIN
#		include "Common/BRDF.hlsli"
#		include "Common/LightDisk.hlsli"
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#			if defined(EXP_HEIGHT_FOG)
#				if !defined(SampColorSampler)
#					define SampColorSampler SampSourceTexture
#				endif
#				include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#			endif
#			include "Common/ViewMedium.hlsli"
#		endif
#		include "RealRain/DropLight.hlsli"

namespace Raindrop
{
	static const float WaterF0 = 0.02;
	static const float Roughness = 0.3;              // Perceptual roughness of the drop's surface highlight
	static const float TransmissionExponent = 32.0;  // Tightness of the glow of a light seen through a drop
	static const float IOR = 1.333;

	/**
	 * @brief Direction a view ray leaves a water sphere after refracting in and out. A ray entering at impact parameter b
	 * (sine of the entry angle) turns 2 (thetaI - thetaT) towards the centre line, giving an inverted ~165 degree view:
	 * sky in the drop's lower half, ground in its upper half.
	 * @param V Direction to the camera.
	 * @param N Front surface normal.
	 * @param transmittance Share of the light the two interfaces let through.
	 */
	float3 BallLensDirection(float3 V, float3 N, out float transmittance)
	{
		const float3 lateral = N - dot(N, V) * V;  // From the centre line towards the entry point
		const float b = saturate(length(lateral));
		const float deviation = 2.0 * (asin(b) - asin(b / IOR));
		// Both interfaces have the same angles, so the Schlick loss applies twice
		const float fresnel = 0.02 + 0.98 * pow(1.0 - sqrt(1.0 - b * b), 5.0);
		transmittance = (1.0 - fresnel) * (1.0 - fresnel);
		const float3 axis = b > 1e-4 ? lateral / b : 0.0;
		return cos(deviation) * -V - sin(deviation) * axis;
	}
}
#	endif

/** @brief What a light shades: an unlit particle that takes light as-is, or a raindrop surface. */
struct ParticleSurface
{
	bool isRaindrop;
	float3 normal;
	float3 view;
	float3 refractDir;  ///< View ray continued through the drop
};

/** @brief Light a particle sends toward the viewer from lightColor arriving along L (toward the light). */
float3 ShadeLight(ParticleSurface surface, float3 lightColor, float3 L, float2 disk = float2(0.0, 1.0), float transmissionScale = 1.0)
{
#	if defined(REFRACTIVE_RAIN)
	if (surface.isRaindrop) {
		const float3 specularLight = LightDisk::SpecularDirection(surface.normal, surface.view, L, disk);
		float3 H = normalize(surface.view + specularLight);
		float NdotL = saturate(dot(surface.normal, specularLight));
		float NdotV = saturate(dot(surface.normal, surface.view));
		float NdotH = saturate(dot(surface.normal, H));
		float VdotH = saturate(dot(surface.view, H));
		float3 specular = BRDF::D_GGX(Raindrop::Roughness, NdotH) * BRDF::Vis_SmithJointApprox(Raindrop::Roughness, NdotV, NdotL) *
		                  BRDF::F_Schlick(Raindrop::WaterF0, VdotH) * NdotL * LightDisk::GGXNormalization(Raindrop::Roughness, disk);

		// A light behind the drop is seen through it along the refracted view ray; normalized Phong lobe
		float transmissionLobe = LightDisk::PhongCosine(surface.refractDir, L, Raindrop::TransmissionExponent, disk) * (Raindrop::TransmissionExponent + 2.0) / Math::TAU;
		float3 transmission = transmissionLobe * (1.0 - BRDF::F_Schlick(Raindrop::WaterF0, NdotV)) * transmissionScale;

		return ColorManagement::SceneToLinear(lightColor) * (specular + transmission);
	}
#	endif
	return lightColor;
}

/** @brief Sun color at positionWS after directional, world and cloud shadows. */
float3 GetDirLightColor(float3 positionWS)
{
	float unusedDetailedShadow;
	float3 dirLightColor = SharedData::DirLightColor.xyz * ShadowSampling::GetLightingShadow(positionWS, unusedDetailedShadow);
	// Menu and reflection passes don't match the world heightmap and cloud state
	if (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld)
		dirLightColor *= ShadowSampling::GetWorldShadow(positionWS, FrameBuffer::CameraPosAdjust.xyz);
#	if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld))
		dirLightColor *= PhysSky::GetDirlightTransmittance(positionWS + FrameBuffer::CameraPosAdjust.xyz, LinearSampler, true);
#	endif
	return dirLightColor;
}

/** @brief Adds the clustered point lights at positionWS, each shaded by ShadeLight, to lighting in light order. */
void AddPointLighting(float3 positionWS, ParticleSurface surface, inout float3 lighting)
{
#	if defined(LIGHT_LIMIT_FIX)
	float3 viewPosition = FrameBuffer::WorldToView(positionWS);
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);

	uint clusterIndex = 0;
	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		uint lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
		[loop] for (uint i = 0; i < lightCount; i++)
		{
			uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
			LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];
#		if defined(PHYSICAL_SKY) && defined(RAIN)
			// Rain uses the luminous cloud's finite solid angle below.
			if (light.lightFlags & LightLimitFix::LightFlags::Lightning)
				continue;
#		endif
			const bool localShadow = light.lightFlags & LightLimitFix::LightFlags::LocalShadow;
			if (LightLimitFix::IsLightIgnored(light) || ((light.lightFlags & LightLimitFix::LightFlags::ShadowCaster) && !localShadow)) {
				continue;
			}
			float3 lightDirection = light.positionWS.xyz - positionWS;
			float lightDist = length(lightDirection);
			lightDirection /= max(lightDist, 1e-5);

			float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light) * (SharedData::lightLimitFixSettings.EnableLocalShadows ? light.fade : 1.0);
			[branch] if (intensityMultiplier > 1e-5 && localShadow)
				intensityMultiplier *= LightLimitFix::GetLocalShadowWithLightFade(LinearSampler, light.localShadowIndex, positionWS, FrameBuffer::CameraPosAdjust.xyz, lightDirection, false, 0.0);

			lighting += ShadeLight(surface, light.color.xyz * intensityMultiplier, lightDirection);
		}
	}
#	endif
}

#	if defined(PARTICLE_ORG) || defined(DCLF_PULLED)
PS_OUTPUT ParticlePixel(PS_INPUT input, bool frontFace)
#	else
PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
#	endif
{
	PS_OUTPUT psout;

#	if defined(ENVCUBE)
	float2 precipitationOcclusionUV = (input.PrecipitationOcclusionTexCoord.xy * 0.5 + 0.5) * TextureSize.x;
	float precipitationOcclusion = -input.PrecipitationOcclusionTexCoord.z + TexPrecipitationOcclusionTexture.Load(float3(precipitationOcclusionUV, 0)).x;
	float2 underwaterMaskUv = TextureSize.yz * input.Position.xy;
	float underwaterMask = TexUnderwaterMask.Sample(SampUnderwaterMask, underwaterMaskUv).x;
	if (precipitationOcclusion - underwaterMask < 0) {
		discard;
	}
#	endif

#	if defined(REFRACTIVE_RAIN)
	if (SharedData::realRainSettings.Enable) {
		float4 raindropNormal = TexRaindropNormals.Sample(SampSourceTexture, input.RaindropData.xy);
		float alpha = saturate(raindropNormal.w * input.RaindropData.z * (1.0 - SharedData::realRainSettings.MotionTransparency));
		raindropNormal.y = 1.0 - raindropNormal.y;

		// Reconstruct camera-relative worldspace position (camera at origin).
		float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(input.Position.xy * SharedData::BufferDim.zw);
		float4 posCS = float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, input.Position.z, 1.0);
		float4 posWS = mul(FrameBuffer::CameraViewProjInverse, posCS);
		posWS.xyz /= posWS.w;

		// Build worldspace TBN from screen-space derivatives. The billboard is camera-aligned,
		// so dPdx/dPdy lie in the billboard plane along screen X/Y.
		float3 T = normalize(ddx(posWS.xyz));
		float3 N = normalize(cross(T, -ddy(posWS.xyz)));
		float3 B = cross(N, T);
		float3x3 TBN = float3x3(T, B, N);

		float3 normalTS = normalize(raindropNormal.xyz * 2.0 - 1.0);
		float3 normalWS = normalize(mul(normalTS, TBN));

		// Antialias the edges of the drop's covered area, which the billboard now ends at
		float2 dropUV = (input.RaindropData.xy - SharedData::realRainSettings.TextureBounds.xy) /
		                (SharedData::realRainSettings.TextureBounds.zw - SharedData::realRainSettings.TextureBounds.xy);
		float2 edgeCoverage = saturate(min(dropUV, 1.0 - dropUV) / max(fwidth(dropUV), EPSILON_DIVISION));
		alpha *= edgeCoverage.x * edgeCoverage.y;
		// Near rain thickens in a gust and thins between them
		alpha = saturate(alpha * clamp(Raindrop::Gust(posWS.xyz), 0.0, Raindrop::DropBurst));
		if (alpha <= 0.0)
			discard;

		if (frontFace)
			normalWS = -normalWS;

		float3 V = normalize(-posWS.xyz);
		float NdotV = saturate(dot(normalWS, V));
		float fresnel = 0.02 + 0.98 * pow(1.0 - NdotV, 5.0);

		float3 reflectDir = reflect(-V, normalWS);
		float ballTransmittance;
		float3 refractDir = Raindrop::BallLensDirection(V, normalWS, ballTransmittance);

		// Without Dynamic Cubemaps the drops reflect the weather's sky and ground, as they refract it below
#		if defined(DYNAMIC_CUBEMAPS)
		float3 reflectColor = ColorManagement::SceneToLinear(DynamicCubemaps::EnvReflectionsTexture.SampleLevel(SampSourceTexture, reflectDir, 0).xyz);
#		else
		float3 reflectColor = Raindrop::BackgroundLight(reflectDir, SampSourceTexture, SharedData::realRainSettings.RainContrast);
#		endif
		// The env cubemap doesn't follow the weather, so the view through the drop is built from the weather's light: sky
		// through the haze, and ground at the distance a ray from eye height reaches it. Steep rays hit ground a few metres
		// away with almost no haze, which gives drops their dark band; shallow rays hit it far off and take the haze's light.
		const float contrast = SharedData::realRainSettings.RainContrast;
		float3 refractColor = Raindrop::BackgroundLight(refractDir, SampSourceTexture, contrast);
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		if (SharedData::PostWaterComposite && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
			!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
			const ViewAtmosphere::Medium backdrop = ViewMedium::SampleViewMedium(posWS.xyz, uv, SampSourceTexture, true);
			const float backdropDistance = ViewAtmosphere::Enabled() ? ViewAtmosphere::Data[0].grids[2].depth.y : length(posWS.xyz);
			const float skyShare = smoothstep(-Raindrop::HorizonBlend, Raindrop::HorizonBlend, refractDir.z);
			const float3 skyBehind = Raindrop::BackgroundLight(float3(0.0, 0.0, 1.0), SampSourceTexture) * backdrop.transmittance + backdrop.luminance;
			// Haze taken as uniform along the backdrop ray: the ground ray gets its length's share of the transmittance and in-scatter
			const float groundShare = saturate(Raindrop::GroundViewHeight / (max(-refractDir.z, 0.01) * max(backdropDistance, 1.0)));
			const float3 groundTransmittance = exp2(log2(max(backdrop.transmittance, 1e-4)) * groundShare);
			const float3 groundHaze = saturate((1.0 - groundTransmittance) / max(1.0 - backdrop.transmittance, 1e-4));
			const float3 groundBehind = Raindrop::BackgroundLight(float3(0.0, 0.0, -1.0), SampSourceTexture) * groundTransmittance + backdrop.luminance * groundHaze;
			refractColor = max(lerp(groundBehind, skyBehind, Raindrop::ContrastShare(skyShare, contrast)), 0.0);
		}
#		endif

		// The env cubemap only carries faint bounce light, so lights are shaded on the drop directly
		ParticleSurface drop = { true, normalWS, V, refractDir };
		// Sun reflection only, no transmission: the cloud shadow volume is too soft to block the sun's glow through drops under overcast
		float3 directLighting = ShadeLight(drop, GetDirLightColor(posWS.xyz), SharedData::DirLightDirection.xyz, LightDisk::DirectionalSource(), 0.0);
#		if defined(PHYSICAL_SKY) && defined(RAIN)
		const float3 lightningPosition = posWS.xyz + FrameBuffer::CameraPosAdjust.xyz;
		[unroll] for (uint emitter = 0u; emitter < 2u; ++emitter)
		{
			const float3 lightningDirection = normalize(Lightning::Emitter(emitter).xyz - lightningPosition);
			directLighting += ShadeLight(drop, ColorManagement::LinearToScene(Lightning::IncidentFrom(emitter, lightningPosition)), lightningDirection);
		}
#		endif
		// Lamps and fires from the rain's own light list, as the shells take them, so drops are lit without Light Limit Fix
		const uint lightCount = min(SharedData::realRainSettings.LightCount, Raindrop::MaxLights);
		[loop] for (uint lightIndex = 0; lightIndex < lightCount; ++lightIndex)
		{
			const Raindrop::DropLightSource light = Raindrop::GetLight(lightIndex);
			const float3 toLight = light.position - posWS.xyz;
			const float distanceSq = dot(toLight, toLight);
			const float3 lightColor = ColorManagement::LinearToScene(light.color * Raindrop::DropAttenuation(light, distanceSq));
			directLighting += ShadeLight(drop, lightColor, toLight * rsqrt(max(distanceSq, 1e-6)));
		}

		psout.Color.xyz = ColorManagement::LinearToScene(refractColor * ballTransmittance + reflectColor * fresnel + directLighting);
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		// Rain draws after the view medium composite, so apply the fog and cloud in front of each drop, as Effect.hlsl does
		if (SharedData::PostWaterComposite && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
			!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
			const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(posWS.xyz, uv, SampSourceTexture);
			psout.Color.xyz = ColorManagement::SceneColor::ScaleAndAddLinear(psout.Color.xyz, medium.transmittance, medium.luminance);
		}
#		endif
		psout.Color.w = alpha;
		psout.Normal = float4(0, 1, 0, alpha);
		psout.Color.rgb = PreExposure::EncodeScene(psout.Color.rgb);
		return psout;
	}
#	endif

	float4 sourceColor = TexSourceTexture.Sample(SampSourceTexture, input.TexCoord0);
	float4 baseColor;
#	if defined(GRAYSCALE_TO_COLOR)
	baseColor = input.Color * sourceColor;
#	else
	baseColor.xyz = input.Color.xyz * Color::Albedo(ColorManagement::TextureToWorking(sourceColor.xyz));
	baseColor.w = input.Color.w * sourceColor.w;
#	endif
#	if defined(GRAYSCALE_TO_COLOR)
	float3 grayScaleColor =
		TexGrayscaleTexture.Sample(SampGrayscaleTexture, float2(sourceColor.y, input.Color.x)).xyz;
	baseColor.xyz = ColorManagement::TextureToWorking(grayScaleColor);
#	endif
#	if defined(GRAYSCALE_TO_ALPHA)
	float grayScaleAlpha =
		TexGrayscaleTexture.Sample(SampGrayscaleTexture, float2(sourceColor.w, input.Color.w)).w;
	baseColor.w = grayScaleAlpha;
#	endif

#	if defined(ENVCUBE)
	float3 propertyColor = 0.0;

	float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(input.Position.xy * SharedData::BufferDim.zw);

	float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, input.Position.z, 1);
	positionWS = mul(FrameBuffer::CameraViewProjInverse, positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;

	float3 dirLightColor = GetDirLightColor(positionWS.xyz);
#		if defined(PHYSICAL_SKY) && defined(RAIN)
	dirLightColor = ColorManagement::SceneColor::ScaleAndAddLinear(dirLightColor, 1.0, Lightning::Incident(positionWS.xyz + FrameBuffer::CameraPosAdjust.xyz) * (1.0 / 3.14159265));
#		endif
	float3 ambientColor = max(0, SharedData::GetAmbient(float3(0, 0, 1)));
#		if defined(IBL)
	if (SharedData::iblSettings.EnableIBL) {
		ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, float3(0, 0, -1), positionWS.xyz);
	}
#		endif

	const ParticleSurface unlit = (ParticleSurface)0;
	propertyColor += dirLightColor;
	propertyColor += ambientColor;
	AddPointLighting(positionWS.xyz, unlit, propertyColor);
#	else
#		if defined(DCLF_BINDLESS)
	float3 propertyColor = input.DCLFColorScale;
#		else
	float3 propertyColor = ColorScale;
#		endif
#	endif

	psout.Color.xyz = propertyColor * baseColor.xyz;
	psout.Color.w = baseColor.w;
	psout.Normal.w = baseColor.w;
	psout.Normal.xyz = float3(0, 1, 0);

#	if defined(ENABLE_LL)
	if (!Permutation::RenderToUI || (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
#		if !defined(ENVCUBE)
		if (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::SourceAlphaBlend)
#		endif
			psout.Color.w = pow(saturate(psout.Color.w), TransferFunctions::GAME_GAMMA);
	}
	if (Permutation::RenderToUI && !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection))
		psout.Color.rgb = ColorManagement::WorkingToUI(psout.Color.rgb);
#	endif
	psout.Color.rgb = PreExposure::EncodeScene(psout.Color.rgb);
	return psout;
}
#	if defined(PARTICLE_ORG)
PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	ParticleOrgPermutation();
	return ParticlePixel(input, frontFace);
}
#	elif defined(DCLF_PULLED)
// The view's bits (Effect.hlsl's DCLFFrameLighting): x holds kDCLFViewReflection on a reflection face.
cbuffer DCLFFrameLighting : register(b13)
{
	uint4 DCLFViewBits : packoffset(c14);
};

// The draw's rows and permutation block, as its vertex stage's (Effect.hlsl's DCLFPulledPixel). The textures come from its material row.
PS_OUTPUT DCLFPulledPixel(PS_INPUT input, bool frontFace, uint a_instance)
{
	const DeviceRef sequence = DCLFDrawSequence(a_instance);
	const uint4 rows = DCLFSequenceRows(sequence);
	DCLFObjectWord = DCLFSequenceObjectWord(sequence);
	DCLFPipelineRowAddress = rows.xy;
	DCLFMaterialRowAddress = rows.zw;
	Permutation::VertexShaderDescriptor = DCLFPermutationVertexDescriptor();
	Permutation::PixelShaderDescriptor = DCLFPermutationPixelDescriptor();
	Permutation::ExtraShaderDescriptor = DCLFRowUint(DCLFPipelineRowAddress, kDCLFPermutationBlock + 8);
	Permutation::ExtraFeatureDescriptor = DCLFRowUint(DCLFPipelineRowAddress, kDCLFPermutationBlock + 12);
	Permutation::EffectRadius = DCLFRowFloat(DCLFPipelineRowAddress, kDCLFPermutationBlock + 16);
	if (DCLFViewBits.x & kDCLFViewReflection)
		Permutation::ExtraShaderDescriptor |= Permutation::ExtraFlags::InReflection;
	return ParticlePixel(input, frontFace);
}

// Keyed on a wave-uniform instance (Effect.hlsl's pulled pixel main).
PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;
	[loop] for (uint pass = 0; pass < 64; ++pass) {
		const uint drawInstance = WaveReadLaneFirst(input.DCLFDrawInstance);
		[branch] if (min(drawInstance ^ input.DCLFDrawInstance, 63u - pass) == 0u) {
			const bool last = pass == 63u;
			psout = DCLFPulledPixel(input, frontFace, last ? input.DCLFDrawInstance : drawInstance);
			break;
		}
	}
	return psout;
}
#	endif
#endif
