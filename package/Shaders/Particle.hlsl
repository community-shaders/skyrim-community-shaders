// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

// Which build is which: docs/development/shader-rules.md, "Resources".

// The ORG build takes the ENVCUBE techniques (rain, snow), and DCLF's pulled one the techniques of shader particle geometry.
#if defined(CS_ORG_BINDLESS)
#	define PARTICLE_ORG
#endif
#if defined(PARTICLE_ORG) && !defined(ENVCUBE)
#	error "the ORG build is only the ENVCUBE techniques (4, 5)"
#endif
#if defined(DCLF_BINDLESS) && defined(ENVCUBE)
#	error "Drawcall Limit Fix builds only the Particle techniques (0-3)"
#endif

#if defined(PARTICLE_ORG)
// DCLF's precipitation family, laid out as Water.hlsl's.
#	define ORG_SHARED_CONSTANTS
#	define ORG_HEADER_RESOURCES
#	define DCLF_PULLED_ROWS
#	define SKYLIGHTING_PROBE_REGISTER t50
#	define SKYLIGHTING_COVERAGE_REGISTER t51
#	include "Common/OrgResources.hlsli"
#	include "Common/PhysicalSkyOrgHandles.hlsli"

// One draw is a whole rain or snow. Matrices are rows, because Load<T> does not keep row_major. 640 bytes.
// What the vertex stage needs of the shared constants belongs here: a stage that pulls its vertices and also reads a static ConstantBuffer
// fails validation in DXC 1.9's SPIR-V. ParticleOrgRain (128 bytes, zero for snow) is Real Rain's part of that.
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
	uint RaindropNormals;  // heap index
	float EyeHeight;       // the drawn camera's world height
	uint2 RainPadding;
};

static const uint kMaxLayers = 10;  // Mirrors kMaxLayers

struct ParticleOrgDraw
{
	// First, for ParticleLayerAt. A layer draws the volume again at an offset (xyz) with its share of the density (w).
	float4 Layers[kMaxLayers];
	float4 ViewProj[4];
	float4 Occlusion[4];
	float3 CameraOffset;  // the volume's centre from the eye
	float CubeSize;
	float3 Velocity;  // the rain's streak
	float Rotation;   // a snowflake's
	float2 ScaleAdjust;
	float2 InverseTargetSize;
	uint4 Descriptors;  // vertex, pixel, extra and extra feature descriptors
	uint VertexStride;
	uint FirstIndex;
	uint2 VertexLayout;  // an ENVCUBE draw's VertexDesc
	uint3 Textures;      // heap indices: source, occlusion map, underwater mask
	uint VolumeIndexCount;
	uint3 Samplers;     // sampler heap indices
	uint VolumeCopies;  // of the first layer: 1, and Real Rain's drop copies
	uint2 VertexAddress;
	uint2 IndexAddress;
	PhysSkyOrgHandles PhysSky;
	ParticleOrgRain Rain;
};

#	define PARTICLE_ORG_RESOURCES(X)                                                      \
		X(SHARED, ConstantBuffer, Shared, 0)                                               \
		X(LATCH, ParticleOrgDraw, ParticleDraw, 2)                                         \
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
ORG_PUSH_BLOCK(PARTICLE_ORG_RESOURCES(ORG_HANDLE))
PARTICLE_ORG_RESOURCES(ORG_RESOURCE)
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
#	include "Common/PhysicalSky/Lightning.hlsli"
#endif

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#if defined(VSHADER) && defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
#	define REAL_RAIN_SIZE_SETTINGS ParticleDraw.Rain
#	include "RealRain/NearDrop.hlsli"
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
static float4x4 WorldViewProj = float4x4(ParticleDraw.ViewProj[0], ParticleDraw.ViewProj[1], ParticleDraw.ViewProj[2], ParticleDraw.ViewProj[3]);
static float4x4 PrecipitationOcclusionWorldViewProj = float4x4(ParticleDraw.Occlusion[0], ParticleDraw.Occlusion[1], ParticleDraw.Occlusion[2], ParticleDraw.Occlusion[3]);

static float4 Layer;  // the vertex's, of ParticleOrgDraw::Layers
// By a vertex's own index, which would make the compiler load the whole array through ParticleDraw.
float4 ParticleLayerAt(uint a_layer) { return OrgLatch_ParticleDraw.Load<float4>(OrgOffset_ParticleDraw + a_layer * sizeof(float4)); }
#	else
// The geometry's palette block (ParticleShaderRows.cpp): rows 0-10 fVars0-Wind, row 11 ScaleAdjust.xy, the pixel stage's ColorScale and the
// quad count (asuint w), then the quads' vertices.
#		if !defined(__spirv__)
// DXIL refuses two blocks at one register, and FrameBuffer's PerFrame is b12 too.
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
#	endif

#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
// The vertex stage's view of Real Rain's settings and the frame's constants
#		define RAIN_SETTINGS ParticleDraw.Rain
static uint IsDropCopy = 0;
float2 RainProjectionScale() { return ParticleDraw.Rain.ProjectionScale; }
float2 RainRenderSize() { return ParticleDraw.Rain.RenderSize; }
float RainEyeHeight() { return ParticleDraw.Rain.EyeHeight; }
#	endif

float2x2 GetRotationMatrix(float angle)
{
	float sine, cosine;
	sincos(angle, sine, cosine);

	return float2x2(float2(cosine, -sine), float2(sine, cosine));
}

VS_OUTPUT ParticleVertex(VS_INPUT input)
{
	VS_OUTPUT vsout;

#	if defined(ENVCUBE)
#		if defined(RAIN)
	float2 positionOffset = input.TexCoord1.xy;
#		else
	float2x2 rotationMatrix = GetRotationMatrix(ParticleDraw.Rotation);
	float2 positionOffset = mul(rotationMatrix, input.TexCoord1.xy) * ParticleDraw.ScaleAdjust + mul(rotationMatrix, input.TexCoord1.zw);
#		endif

	const float cubeSize = ParticleDraw.CubeSize;
	const float3 cameraOffset = ParticleDraw.CameraOffset;
	float3 volumeOffset = Layer.xyz;
#		if defined(RAIN) && defined(REAL_RAIN)
	// Each copy of the rain volume adds drops the engine leaves out, shifted by a fixed random offset per instance
	float3 copyOffset = 0.0;
	if (RAIN_SETTINGS.Enable && IsDropCopy)
		copyOffset = ((Random::pcg3d(uint3(input.InstanceID + 1, 0x5241u, 0x494Eu)) >> 8) / 16777216.0) * cubeSize;
	const Raindrop::Variant variant = Raindrop::GetVariant(input.Position.xyz + copyOffset);
	if (RAIN_SETTINGS.Enable)
		volumeOffset = Raindrop::GetVolumeOffset(variant, Layer.xyz, cameraOffset, RainEyeHeight()) + copyOffset;
#		endif
	float3 normalizedPosition = (volumeOffset + input.Position.xyz) / cubeSize.xxx;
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
	msPosition.xyz = normalizedPosition * cubeSize.xxx + (-(cubeSize * 0.5).xxx + cameraOffset);
	msPosition.w = 1;

#		if defined(RAIN) && defined(REAL_RAIN)
	vsout.RaindropData.z = 1.0;
	if (RAIN_SETTINGS.Enable) {
		vsout.Position = Raindrop::PlaceDrop(variant, msPosition, sign(input.TexCoord1.xy), WorldViewProj, ParticleDraw.Velocity * abs(input.TexCoord1.y),
			RainRenderSize(), RainProjectionScale(), vsout.RaindropData.z);
	} else
#		endif
	{
		float4 viewPosition = mul(WorldViewProj, msPosition);
#		if defined(RAIN)
		float4 adjustedMsPosition = msPosition - float4(ParticleDraw.Velocity, 0);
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
	vsout.Color.w = Layer.w;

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

VS_INPUT ParticlePullVertex(uint a_vertexID)
{
	const uint index = DCLFPullIndex16(ParticleDraw.IndexAddress, ParticleDraw.FirstIndex + a_vertexID);

	VS_INPUT input = (VS_INPUT)0;
	DCLFDrawVertexLayout = ParticleDraw.VertexLayout;
	DCLFStream first = { ParticleDraw.VertexAddress, ParticleDraw.VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	DCLFStreamsAt(index, first, second);
	input.Position = DCLFPullPosition(first, second);
	// R16G16, for which the input assembler gives z 0 and w 1, and R16G16B16A16.
	input.TexCoord0 = float4(DCLFPullHalf2(1, first, second), 0, 1);
	input.TexCoord1 = DCLFPullHalf4(2, first, second);
	return input;
}

VS_OUTPUT main(uint a_vertexID : SV_VertexID)
{
	// The draw repeats the volume: the first layer's copies, then one volume per further layer.
	const uint volume = a_vertexID / ParticleDraw.VolumeIndexCount;
	const bool firstLayer = volume < ParticleDraw.VolumeCopies;
	Layer = ParticleLayerAt(firstLayer ? 0 : volume - ParticleDraw.VolumeCopies + 1);
	VS_INPUT input = ParticlePullVertex(a_vertexID - volume * ParticleDraw.VolumeIndexCount);
#		if defined(RAIN) && defined(REAL_RAIN)
	IsDropCopy = firstLayer ? volume : 0;
	input.InstanceID = max(IsDropCopy, 1u) - 1u;
#		endif
	return ParticleVertex(input);
}
#	else
/** Three rows a vertex: POSITION, NORMAL, TEXCOORD0.xyz with TEXCOORD1 as R8G8B8A8_SINT in w. Past the snapshot's quads w is 0: no triangle. */
VS_OUTPUT DCLFParticleVertex(uint a_vertex)
{
	ParticleHeaderStatics();
	[branch] if ((a_vertex >> 2) >= ParticleQuads) return (VS_OUTPUT)0;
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

// Keyed on a wave-uniform instance, so the draw's lookups are scalar.
VS_OUTPUT main(uint a_vertex : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT)
{
	DCLF_ADD_START_INSTANCE(a_instance);
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	DCLF_FOR_EACH_DRAW(a_instance, vsout = DCLFPulledVertex(a_vertex, drawInstance));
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
static SamplerState SampUnderwaterMask = SamplerDescriptorHeap[ParticleDraw.Samplers.z];

static Texture2D<float4> TexSourceTexture = ResourceDescriptorHeap[ParticleDraw.Textures.x];
static Texture2D<float4> TexPrecipitationOcclusionTexture = ResourceDescriptorHeap[ParticleDraw.Textures.y];
static Texture2D<float4> TexUnderwaterMask = ResourceDescriptorHeap[ParticleDraw.Textures.z];
#		if defined(RAIN) && defined(REAL_RAIN)
static Texture2D<float4> TexRaindropNormals = ResourceDescriptorHeap[ParticleDraw.Rain.RaindropNormals];
#		endif

static const float kOcclusionMapSize = 512.0;  // Mirrors kOcclusionMapSize
#	else
SamplerState SampSourceTexture : register(s0);
#		if defined(GRAYSCALE_TO_COLOR) || defined(GRAYSCALE_TO_ALPHA)
SamplerState SampGrayscaleTexture : register(s1);
#		endif

Texture2D<float4> TexSourceTexture : register(t0);
#		if defined(GRAYSCALE_TO_COLOR) || defined(GRAYSCALE_TO_ALPHA)
Texture2D<float4> TexGrayscaleTexture : register(t1);
#		endif
#	endif

#	define LinearSampler SampSourceTexture
#	include "Common/Permutation.hlsli"
#	include "Common/ShadowSampling.hlsli"
#	if defined(PHYSICAL_SKY)
#		include "Common/PhysicalSky/Common.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(DYNAMIC_CUBEMAPS)
#		define SampColorSampler SampSourceTexture
#		include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	endif

#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
#		define REFRACTIVE_RAIN
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#			if defined(EXP_HEIGHT_FOG)
#				if !defined(SampColorSampler)
#					define SampColorSampler SampSourceTexture
#				endif
#				include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#			endif
#			include "Common/ViewMedium.hlsli"
#		endif
#		include "RealRain/NearDrop.hlsli"

#	endif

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

/** @brief Adds the clustered point lights at positionWS to lighting in light order. */
void AddPointLighting(float3 positionWS, inout float3 lighting)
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

			lighting += light.color.xyz * intensityMultiplier;
		}
	}
#	endif
}

#	if defined(PARTICLE_ORG) || defined(DCLF_PULLED)
PS_OUTPUT ParticlePixel(PS_INPUT input)
#	else
PS_OUTPUT main(PS_INPUT input)
#	endif
{
	PS_OUTPUT psout;

#	if defined(ENVCUBE)
	float2 precipitationOcclusionUV = (input.PrecipitationOcclusionTexCoord.xy * 0.5 + 0.5) * kOcclusionMapSize;
	float precipitationOcclusion = -input.PrecipitationOcclusionTexCoord.z + TexPrecipitationOcclusionTexture.Load(float3(precipitationOcclusionUV, 0)).x;
	float2 underwaterMaskUv = ParticleDraw.InverseTargetSize * input.Position.xy;
	float underwaterMask = TexUnderwaterMask.Sample(SampUnderwaterMask, underwaterMaskUv).x;
	if (precipitationOcclusion - underwaterMask < 0) {
		discard;
	}
#	endif

#	if defined(REFRACTIVE_RAIN)
	if (SharedData::realRainSettings.Enable) {
		float4 raindropNormal = TexRaindropNormals.Sample(SampSourceTexture, input.RaindropData.xy);
		// Reconstruct camera-relative worldspace position (camera at origin).
		float2 uv = input.Position.xy * SharedData::BufferDim.zw;
		float4 posCS = float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, input.Position.z, 1.0);
		float4 posWS = mul(FrameBuffer::CameraViewProjInverse, posCS);
		posWS.xyz /= posWS.w;

		const Raindrop::NearDrop drop = Raindrop::GetNearDrop(raindropNormal, input.RaindropData, posWS.xyz);

		// Without Dynamic Cubemaps the drops reflect the weather's sky and ground, as they refract it below
#		if defined(DYNAMIC_CUBEMAPS)
		float3 reflectColor = ColorManagement::SceneToLinear(DynamicCubemaps::EnvReflectionsTexture.SampleLevel(SampSourceTexture, drop.reflectDir, 0).xyz);
#		else
		float3 reflectColor = Raindrop::BackgroundLight(drop.reflectDir, SampSourceTexture, SharedData::realRainSettings.RainContrast);
#		endif
		// The env cubemap doesn't follow the weather, so the view through the drop is built from the weather's light: sky
		// through the haze, and ground at the distance a ray from eye height reaches it. Steep rays hit ground a few metres
		// away with almost no haze, which gives drops their dark band; shallow rays hit it far off and take the haze's light.
		const float contrast = SharedData::realRainSettings.RainContrast;
		float3 refractColor = Raindrop::BackgroundLight(drop.refractDir, SampSourceTexture, contrast);
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		if (SharedData::PostWaterComposite && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
			!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
			const ViewAtmosphere::Medium backdrop = ViewMedium::SampleViewMedium(posWS.xyz, uv, SampSourceTexture, true);
			const float backdropDistance = ViewAtmosphere::Enabled() ? ViewAtmosphere::Data[0].grids[2].depth.y : length(posWS.xyz);
			const float skyShare = smoothstep(-Raindrop::HorizonBlend, Raindrop::HorizonBlend, drop.refractDir.z);
			const float3 skyBehind = Raindrop::BackgroundLight(float3(0.0, 0.0, 1.0), SampSourceTexture) * backdrop.transmittance + backdrop.luminance;
			// Haze taken as uniform along the backdrop ray: the ground ray gets its length's share of the transmittance and in-scatter
			const float groundShare = saturate(Raindrop::GroundViewHeight / (max(-drop.refractDir.z, 0.01) * max(backdropDistance, 1.0)));
			const float3 groundTransmittance = exp2(log2(max(backdrop.transmittance, 1e-4)) * groundShare);
			const float3 groundHaze = saturate((1.0 - groundTransmittance) / max(1.0 - backdrop.transmittance, 1e-4));
			const float3 groundBehind = Raindrop::BackgroundLight(float3(0.0, 0.0, -1.0), SampSourceTexture) * groundTransmittance + backdrop.luminance * groundHaze;
			refractColor = max(lerp(groundBehind, skyBehind, Raindrop::ContrastShare(skyShare, contrast)), 0.0);
		}
#		endif

		// The env cubemap only carries faint bounce light, so lights are shaded on the drop directly
		// Sun reflection only, no transmission: the cloud shadow volume is too soft to block the sun's glow through drops under overcast
		float3 directLighting = Raindrop::ShadeDrop(drop, ColorManagement::SceneToLinear(GetDirLightColor(posWS.xyz)), SharedData::DirLightDirection.xyz, LightDisk::DirectionalSource(), 0.0);
#		if defined(PHYSICAL_SKY) && defined(RAIN)
		const float3 lightningPosition = posWS.xyz + FrameBuffer::CameraPosAdjust.xyz;
		[unroll] for (uint emitter = 0u; emitter < 2u; ++emitter)
		{
			const float3 lightningDirection = normalize(Lightning::Emitter(emitter).xyz - lightningPosition);
			directLighting += Raindrop::ShadeDrop(drop, Lightning::IncidentFrom(emitter, lightningPosition), lightningDirection);
		}
#		endif
		directLighting += Raindrop::ListedLighting(drop, posWS.xyz);

		psout.Color.xyz = ColorManagement::LinearToScene(refractColor * drop.transmittance + reflectColor * drop.fresnel + directLighting);
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		// Rain draws after the view medium composite, so apply the fog and cloud in front of each drop, as Effect.hlsl does
		if (SharedData::PostWaterComposite && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
			!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
			const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(posWS.xyz, uv, SampSourceTexture);
			psout.Color.xyz = ColorManagement::SceneColor::ScaleAndAddLinear(psout.Color.xyz, medium.transmittance, medium.luminance);
		}
#		endif
		psout.Color.w = drop.alpha;
		psout.Normal = float4(0, 1, 0, drop.alpha);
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

	float2 uv = input.Position.xy * SharedData::BufferDim.zw;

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

	propertyColor += dirLightColor;
	propertyColor += ambientColor;
	AddPointLighting(positionWS.xyz, propertyColor);
#	else
	float3 propertyColor = input.DCLFColorScale;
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
PS_OUTPUT main(PS_INPUT input)
{
	Permutation::VertexShaderDescriptor = ParticleDraw.Descriptors.x;
	Permutation::PixelShaderDescriptor = ParticleDraw.Descriptors.y;
	Permutation::ExtraShaderDescriptor = ParticleDraw.Descriptors.z;
	Permutation::ExtraFeatureDescriptor = ParticleDraw.Descriptors.w;
	return ParticlePixel(input);
}
#	elif defined(DCLF_PULLED)
// x holds kDCLFViewReflection on a reflection face.
cbuffer DCLFFrameLighting : register(b13)
{
	uint4 DCLFViewBits : packoffset(c14);
};

PS_OUTPUT DCLFPulledPixel(PS_INPUT input, uint a_instance)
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
	if (DCLFViewBits.x & kDCLFViewReflection)
		Permutation::ExtraShaderDescriptor |= Permutation::ExtraFlags::InReflection;
	return ParticlePixel(input);
}

// Keyed on a wave-uniform instance, or unkeyed (Effect.hlsl's pulled pixel main).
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
#	endif
#endif
