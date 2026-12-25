// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

#define PHYSSKY_CACHED_DIRLIGHT_TR

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#define DEFERRED

#ifdef GRASS_LIGHTING
#	define GRASS
#endif  // GRASS_LIGHTING

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

// Native draws evaluate instance lighting per vertex.
#if defined(VSHADER) && !defined(RENDER_DEPTH)
#	define GRASS_INSTANCE_LIGHTING
#endif
#include "Common/GrassInstance.hlsli"

#if defined(VSHADER)
struct VS_INPUT
{
	float4 Position: POSITION0;
	float2 TexCoord: TEXCOORD0;
	float4 Normal: NORMAL0;
	float4 Color: COLOR0;
	float4 InstanceData1: TEXCOORD4;
	float4 InstanceData2: TEXCOORD5;
	float4 InstanceData3: TEXCOORD6;
	float4 InstanceData4: TEXCOORD7;
};
#endif

struct VS_OUTPUT
{
	float4 HPosition: SV_POSITION0;
	float2 TexCoord: TEXCOORD0;
#if defined(RENDER_DEPTH)
	float Fade: TEXCOORD2;
#	ifndef GRASS_OPTIMIZATIONS
	float2 Depth: TEXCOORD4;
#	endif
#else
	// Fade shares the otherwise unused color alpha component.
	float4 Color: COLOR0;
	float3 WorldPosition: POSITION1;
	float3 PreviousWorldPosition: POSITION2;
#	ifdef GRASS_LIGHTING
	float4 VertexNormal: POSITION4;
	// Unnormalized clump direction for rounded shading.
	float3 ClumpNormal: POSITION5;
#	else
	float DirLightAngle: TEXCOORD1;
#		ifndef GRASS_OPTIMIZATIONS
	// Use the engine's view transform when reconstructing geometric normals.
	float3 ViewSpacePosition: TEXCOORD3;
#		endif
#	endif
	float4 DirLightAndSkyVis: TEXCOORD5;
#	if defined(SKYLIGHTING)
	float4 SkylightingSH: TEXCOORD7;
#	endif
#endif
#ifdef GRASS_OPTIMIZATIONS
#	if defined(RENDER_DEPTH)
	nointerpolation float IsComplex: TEXCOORD8;
#	elif defined(TRUE_PBR)
	nointerpolation float2 GrassMeta: TEXCOORD8;
#	else
	// x = IsFar, y = LOD brightness, z = IsComplex.
	nointerpolation float3 GrassMeta: TEXCOORD8;
#	endif
#endif
};

cbuffer PerGeometry : register(b2)
{
	row_major float4x4 WorldViewProj : packoffset(c0);
	row_major float4x4 WorldView : packoffset(c4);
	row_major float4x4 World : packoffset(c8);
	row_major float4x4 PreviousWorld : packoffset(c12);
	float4 FogNearColor : packoffset(c16);
	float3 WindVector : packoffset(c17);
	float WindTimer : packoffset(c17.w);
	float3 DirLightDirection : packoffset(c18);
	float PreviousWindTimer : packoffset(c18.w);
	float3 DirLightColor : packoffset(c19);
	float AlphaParam1 : packoffset(c19.w);
	float3 AmbientColor : packoffset(c20);
	float AlphaParam2 : packoffset(c20.w);
	float3 ScaleMask : packoffset(c21);
	float ShadowClampValue : packoffset(c21.w);
}

#ifdef VSHADER

#	ifdef GRASS_COLLISION
#		define GRASS_COLLISION_REGULAR_GRASS
#		if defined(RENDER_DEPTH)
#			define GRASS_COLLISION_CURRENT_ONLY
#		endif
#		include "GrassCollision\\GrassCollision.hlsli"
#		if defined(RENDER_DEPTH)
#			undef GRASS_COLLISION_CURRENT_ONLY
#		endif
#		undef GRASS_COLLISION_REGULAR_GRASS
#	endif  // GRASS_COLLISION

#	if !defined(RENDER_DEPTH)
float GetLODBrightness(float tier)
{
	const float brightness = tier > 1.5 ? SharedData::grassLightingSettings.FarLODBrightness : SharedData::grassLightingSettings.MidLODBrightness;
	return lerp(1.0, brightness, saturate(tier));
}

float3 GetGrassSunColor()
{
#		if defined(GRASS_LIGHTING)
	float3 sunColor = SharedData::DirLightColor.xyz;
#		else
	float3 sunColor = DirLightColor;
#			if defined(ENABLE_LL)
	sunColor = SharedData::DirLightColor.xyz;
#			elif defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		sunColor = SharedData::DirLightColor.xyz;
#			endif
#		endif
	return Color::DirectionalLight(sunColor);
}

void ComputeGrassVSLighting(float3 eyeRel, float3 probeNormal, inout VS_OUTPUT vsout)
{
	vsout.DirLightAndSkyVis = float4(GetGrassSunColor() * GrassInstance::GetSunAttenuation(eyeRel, FrameBuffer::CameraPosAdjust.xyz, LinearSampler), 1.0);
#		if defined(SKYLIGHTING)
	float skylightingShadowVisibility;
	vsout.SkylightingSH = GrassInstance::SampleSkylighting(eyeRel, probeNormal, skylightingShadowVisibility);
	vsout.DirLightAndSkyVis.w = skylightingShadowVisibility;
#		endif
}
#	endif

#	ifdef GRASS_OPTIMIZATIONS
// Culling writes one GrassInstance record for each visible instance.
ByteAddressBuffer InstanceRecords : register(t2);
#		if !defined(RENDER_DEPTH) && defined(SKYLIGHTING)
ByteAddressBuffer InstanceLightingRecords : register(t6);
#		endif
#		if !defined(TRUE_PBR)
// Cached normal length from the texture's complex-grass test.
StructuredBuffer<float> GrassTextureNormalLength : register(t5);
#		endif

// Field offsets must match CullBucketCB.
cbuffer GrassBucket : register(b13)
{
	uint GrassBucketGroupCount : packoffset(c0.x);
	uint GrassOutputOffset : packoffset(c1.y);
	float3 GrassCanopyHeights : packoffset(c4);
	float GrassComplexThreshold : packoffset(c4.w);
	// Reciprocal sway cap height per LOD tier, or 0 for no cap.
	float3 GrassSwayRcpHeights : packoffset(c6);
	uint GrassOutputReversed : packoffset(c6.w);
};
#	endif

// The engine selects each instance's fade from cb8 using the index in cb7.
cbuffer cb7 : register(b7)
{
	float4 cb7[1];
}

cbuffer cb8 : register(b8)
{
	float4 cb8[240];
}

float3 CalculateWindDisplacement(VS_INPUT input, float windTimer)
{
	float windPower = WindVector.z * (GrassInstance::WindScalar(input.InstanceData1.xy, windTimer) *
										 (0.5 * (input.Color.w * input.Color.w)));

	return float3(WindVector.xy, 0) * windPower;
}

#	ifdef GRASS_LIGHTING
// The bounds fallback marks the canopy fully exposed.
float GetCanopyHeight(VS_INPUT input, float canopyHeight)
{
	return canopyHeight < 0.0 ? 1.0 : saturate(input.Position.z / max(canopyHeight, 1.0));
}

// A pivot below the root gives the clump a dome-shaped normal field.
float3 GetClumpNormal(VS_INPUT input, float canopyHeight)
{
	return input.Position.xyz + float3(0, 0, 0.5 * max(abs(canopyHeight), 1.0));
}

float4 GetMSPosition(VS_INPUT input, float3x3 world3x3)
#	else
float4 GetMSPosition(VS_INPUT input)
#	endif
{
	float3 inputPosition = input.Position.xyz * (input.InstanceData4.yyy * ScaleMask.xyz + float3(1, 1, 1));

#	ifdef GRASS_LIGHTING
	float3 transformedPosition = mul(world3x3, inputPosition);
	float4 msPosition;
	msPosition.xyz = input.InstanceData1.xyz + transformedPosition;
#	else
	float3 instancePosition;
	instancePosition.z = dot(
		float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w), inputPosition);
	instancePosition.x = dot(input.InstanceData2.xyz, inputPosition);
	instancePosition.y = dot(input.InstanceData3.xyz, inputPosition);

	float4 msPosition;
	msPosition.xyz = input.InstanceData1.xyz + instancePosition;
#	endif
	msPosition.w = 1;

	return msPosition;
}

// Engine draws use the instance stream and PerGeometry transforms.
VS_OUTPUT VanillaVertex(VS_INPUT input)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;

#	ifdef GRASS_LIGHTING
	float3x3 world3x3 = float3x3(input.InstanceData2.xyz, input.InstanceData3.xyz, float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w));
	float4 msPosition = GetMSPosition(input, world3x3);
#	else
	float4 msPosition = GetMSPosition(input);
#	endif

#	if !defined(RENDER_DEPTH)
	float4 previousMsPosition = msPosition;
#	endif

#	ifdef GRASS_COLLISION
	float3 displacement, previousDisplacement;
#		ifdef GRASS_OPTIMIZATIONS
	GrassCollision::GetDisplacedPosition(input, mul(World, msPosition).xyz, mul(World, float4(input.InstanceData1.xyz, 1.0)).xyz, displacement, previousDisplacement);
#		else
	GrassCollision::GetDisplacedPosition(input, msPosition.xyz, displacement, previousDisplacement);
#		endif
	msPosition.xyz += displacement;
#	endif  // GRASS_COLLISION

	msPosition.xyz += CalculateWindDisplacement(input, WindTimer);

	float4 projSpacePosition = mul(WorldViewProj, msPosition);
	vsout.HPosition = projSpacePosition;
	vsout.TexCoord = input.TexCoord.xy;

#	ifdef GRASS_OPTIMIZATIONS
	// Grass Optimizations skips the engine's fade-buffer upload.
	float perInstanceFade = 1.0;
#	else
	float perInstanceFade = dot(cb8[(asuint(cb7[0].x) >> 2)].xyzw, Math::IdentityMatrix[(asint(cb7[0].x) & 3)].xyzw);
#	endif
	float distanceFade = 1 - saturate((length(projSpacePosition.xyz) - AlphaParam1) / AlphaParam2);

#	if defined(RENDER_DEPTH)
#		ifndef GRASS_OPTIMIZATIONS
	vsout.Depth = projSpacePosition.zw;
#		endif
	vsout.Fade = distanceFade * perInstanceFade;
#	else
	vsout.Color = float4(input.Color.xyz, distanceFade * perInstanceFade);
	vsout.WorldPosition = mul(World, msPosition).xyz;

#		ifdef GRASS_COLLISION
	previousMsPosition.xyz += previousDisplacement;
#		endif  // GRASS_COLLISION
	previousMsPosition.xyz += CalculateWindDisplacement(input, PreviousWindTimer);
	vsout.PreviousWorldPosition = mul(PreviousWorld, previousMsPosition).xyz;

#		ifdef GRASS_LIGHTING
	const float3 vsProbeNormal = normalize(mul(world3x3, input.Normal.xyz * 2.0 - 1.0));
	vsout.VertexNormal.xyz = mul(world3x3, input.Normal.xyz * 2.0 - 1.0);
	vsout.VertexNormal.w = GetCanopyHeight(input, Permutation::GrassCanopyHeight);
	vsout.ClumpNormal = mul(world3x3, GetClumpNormal(input, Permutation::GrassCanopyHeight));
#		else
	float3 instanceNormal = float3(input.InstanceData2.z, input.InstanceData3.zw);
	const float3 vsProbeNormal = normalize(instanceNormal);
	vsout.DirLightAngle = dot(DirLightDirection.xyz, instanceNormal);
#			ifndef GRASS_OPTIMIZATIONS
	vsout.ViewSpacePosition = mul(WorldView, msPosition).xyz;
#			endif
#		endif
	ComputeGrassVSLighting(vsout.WorldPosition, vsProbeNormal, vsout);
#	endif

#	ifdef GRASS_OPTIMIZATIONS
#		if defined(RENDER_DEPTH)
	// A negative value makes the pixel shader classify the texture.
	vsout.IsComplex = -1.0;
#		elif defined(TRUE_PBR)
	vsout.GrassMeta = float2(0.0, 1.0);
#		else
	vsout.GrassMeta = float3(0.0, 1.0, -1.0);
#		endif
#	endif
	return vsout;
}

#	ifdef GRASS_OPTIMIZATIONS
VS_OUTPUT main(VS_INPUT input, uint instanceID : SV_InstanceID)
{
	[branch] if (GrassBucketGroupCount == GrassInstance::VanillaDrawMarker) return VanillaVertex(input);

	VS_OUTPUT vsout = (VS_OUTPUT)0;

	const uint recordIndex = GrassOutputReversed ? GrassOutputOffset - instanceID : GrassOutputOffset + instanceID;
	const uint byteOffset = recordIndex * GrassInstance::RecordStride;
	const uint4 record0 = InstanceRecords.Load4(byteOffset);
	const uint4 record1 = InstanceRecords.Load4(byteOffset + 16);

	const float3 world = asfloat(record0.xyz);
	float fade, sizeVariance;
	uint flags;
	GrassInstance::UnpackMeta(record0.w, fade, flags, sizeVariance);
	const float4 rotation = GrassInstance::UnpackRotation(record1.xy);
	const float2 wind = GrassInstance::UnpackRecordHalf2(record1.z);
	const float3 inputPosition = input.Position.xyz * mad(sizeVariance, ScaleMask.xyz, 1.0);

#		if !defined(TRUE_PBR)
	const float normalLength = GrassTextureNormalLength[0];
	const float isComplex = normalLength > 0.0 ? (float)(abs(normalLength - 1.0) < GrassComplexThreshold) : -1.0;
#		endif
	vsout.TexCoord = input.TexCoord.xy;

	const float3 transformedPosition = GrassInstance::Rotate(rotation, inputPosition);
#		if defined(RENDER_DEPTH)
	vsout.IsComplex = isComplex;
#		endif

	const float3 eyeBase = world - FrameBuffer::CameraPosAdjust.xyz;
	float3 eyeRel = eyeBase + transformedPosition;

#		if !defined(RENDER_DEPTH)
	float3 previousEyeRel = world - FrameBuffer::CameraPreviousPosAdjust.xyz + transformedPosition;
#		endif

#		ifdef GRASS_COLLISION
	[branch] if (flags & GrassInstance::FlagCollision)
	{
		float3 displacement, previousDisplacement;
		GrassCollision::GetDisplacedPosition(input, eyeRel, eyeBase, displacement, previousDisplacement);
		eyeRel += displacement;
#			if !defined(RENDER_DEPTH)
		previousEyeRel += previousDisplacement;
#			endif
	}
#		endif

	// Capping sway by height keeps the base planted on meshes with vertex alpha near the ground.
	const uint lodTier = flags >> GrassInstance::FlagTierShift;
	const float swayRcpHeight = GrassSwayRcpHeights[lodTier];
	const float swayCap = swayRcpHeight > 0.0 ? saturate(input.Position.z * swayRcpHeight) : 1.0;
	const float vertexTerm = WindVector.z * (0.5 * min(input.Color.w * input.Color.w, swayCap));
	// The color pass tests for equal depth. An explicit mad rounds the same way in both passes.
	eyeRel.xy = mad(WindVector.xy, wind.x * vertexTerm, eyeRel.xy);
	vsout.HPosition = mul(FrameBuffer::CameraViewProj, float4(eyeRel, 1.0));

#		if defined(RENDER_DEPTH)
	vsout.Fade = fade;
#		else
	previousEyeRel += float3(WindVector.xy, 0) * (wind.y * vertexTerm);
	vsout.Color = float4(input.Color.xyz, fade);
#			ifndef GRASS_LIGHTING
	const float3 instanceNormal = GrassInstance::GetUpVector(rotation);
	vsout.DirLightAngle = dot(DirLightDirection.xyz, instanceNormal);
#			endif
	vsout.WorldPosition = eyeRel;
	vsout.PreviousWorldPosition = previousEyeRel;
	const float isFar = (flags & GrassInstance::FlagSimpleShading) ? 1.0 : 0.0;
	const float lodBrightness = GetLODBrightness((float)lodTier);
#			if defined(TRUE_PBR)
	vsout.GrassMeta = float2(isFar, lodBrightness);
#			else
	vsout.GrassMeta = float3(isFar, lodBrightness, isComplex);
#			endif
#			ifdef GRASS_LIGHTING
	vsout.VertexNormal.xyz = GrassInstance::Rotate(rotation, input.Normal.xyz * 2.0 - 1.0);
	const float canopyHeight = GrassCanopyHeights[lodTier];
	vsout.VertexNormal.w = GetCanopyHeight(input, canopyHeight);
	vsout.ClumpNormal = GrassInstance::Rotate(rotation, GetClumpNormal(input, canopyHeight));
#			endif
#			if defined(SKYLIGHTING)
	const uint2 packedSH = InstanceLightingRecords.Load2(recordIndex * GrassInstance::LightingStride);
#			else
	const uint2 packedSH = uint2(0, 0);
#			endif
	const GrassInstance::InstanceLighting instanceLighting = GrassInstance::UnpackLighting(uint3(record1.w, packedSH));
	vsout.DirLightAndSkyVis = float4(GetGrassSunColor() * instanceLighting.sunAttenuation, instanceLighting.skylightingShadowVisibility);
#			if defined(SKYLIGHTING)
	vsout.SkylightingSH = instanceLighting.skylightingSH;
#			endif
#		endif

	return vsout;
}
#	else  // GRASS_OPTIMIZATIONS

VS_OUTPUT main(VS_INPUT input)
{
	return VanillaVertex(input);
}

#	endif  // GRASS_OPTIMIZATIONS

#endif  // VSHADER

typedef VS_OUTPUT PS_INPUT;

#ifdef GRASS_LIGHTING
struct PS_OUTPUT
{
#	if defined(RENDER_DEPTH)
	float4 PS: SV_Target0;
#	else
	float4 Diffuse: SV_Target0;
	float2 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Reflectance: SV_Target5;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
#	endif  // RENDER_DEPTH
};
#else
struct PS_OUTPUT
{
#	if defined(RENDER_DEPTH)
	float4 PS: SV_Target0;
#	else
	float4 Diffuse: SV_Target0;
	float2 MotionVectors: SV_Target1;
	float4 Normal: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
#	endif
};
#endif

#ifdef PSHADER
SamplerState SampBaseSampler : register(s0);
SamplerState SampShadowMaskSampler : register(s1);
#	if defined(GRASS_LIGHTING) && defined(TRUE_PBR)
SamplerState SampNormalSampler : register(s2);
SamplerState SampRMAOSSampler : register(s3);
SamplerState SampSubsurfaceSampler : register(s4);
SamplerState SampFuzzSampler : register(s5);
SamplerState SampEmissiveSampler : register(s6);
#	endif

Texture2D<float4> TexBaseSampler : register(t0);
Texture2D<float4> TexShadowMaskSampler : register(t1);
#	if defined(GRASS_LIGHTING) && defined(TRUE_PBR)
Texture2D<float4> TexNormalSampler : register(t2);
Texture2D<float4> TexRMAOSSampler : register(t3);
// Texture-set slot 8 (featuresTexture0): sRGB subsurface color in RGB, linear opacity in alpha.
Texture2D<float4> TexSubsurfaceSampler : register(t4);
// Texture-set slot 7 (featuresTexture1): sRGB fuzz color in RGB, linear weight in alpha.
Texture2D<float4> TexFuzzSampler : register(t5);
// Texture-set slot 3: linear emissive color in RGB.
Texture2D<float4> TexEmissiveSampler : register(t6);
// Texture-set slot 4: linear displacement height in red.
Texture2D<float4> TexDisplacementSampler : register(t7);
#	endif

cbuffer PerFrame : register(b0)
{
	float4 cb0_1[2] : packoffset(c0);
	float4 VPOSOffset : packoffset(c2);
	float4 cb0_2[7] : packoffset(c3);
}

cbuffer AlphaTestRefCB : register(b11)
{
	float AlphaTestRefRS : packoffset(c0);
}

#	if !defined(RENDER_DEPTH)
bool IsFullShading(PS_INPUT input)
{
#		if defined(GRASS_SIMPLE_SHADING)
	return false;
#		elif defined(GRASS_OPTIMIZATIONS)
	return input.GrassMeta.x <= 0.5;
#		else
	return true;
#		endif
}
#	endif

#	if defined(SCREEN_SPACE_SHADOWS)
#		include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"
#	endif

#	if defined(LIGHT_LIMIT_FIX)
#		include "LightLimitFix/LightLimitFix.hlsli"
#	endif

#	define SampColorSampler SampBaseSampler

#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_SHADOW_VIS
#	endif

#	if defined(DYNAMIC_CUBEMAPS)
#		include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	endif

#	if defined(SKYLIGHTING)
#		include "Skylighting/Skylighting.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(WATER_EFFECTS)
#		include "WaterEffects/WaterCaustics.hlsli"
#	endif

#	define LinearSampler SampBaseSampler

#	if defined(LIGHT_LIMIT_FIX)
float GetGrassLocalShadow(LightLimitFix::Light light, float3 positionWS, float noise, bool fullShading)
{
	return LightLimitFix::GetLocalShadow(LightLimitFix::LocalShadowMaps, LinearSampler, LightLimitFix::LocalShadows[light.localShadowIndex], light.localShadowIndex,
		positionWS, FrameBuffer::CameraPosAdjust.xyz, float3(0.0, 0.0, 0.0), false, noise,
		SharedData::lightLimitFixSettings.LocalShadowTexelSize, fullShading ? SharedData::lightLimitFixSettings.LocalShadowSamples : 1, SharedData::lightLimitFixSettings.LocalShadowFilterRadius);
}
#	endif

#	ifdef GRASS_LIGHTING
#		if defined(TRUE_PBR)
cbuffer PerMaterial : register(b1)
{
	uint PBRFlags : packoffset(c0.x);
	float3 PBRParams1 : packoffset(c0.y);  // roughness scale, specular level, emissive scale
	float4 PBRParams2 : packoffset(c1);    // subsurface color, subsurface opacity
	float4 PBRParams3 : packoffset(c2);    // fuzz color, fuzz weight
	float4 PBRParams4 : packoffset(c3);    // subsurface balance, front/back specular weights, back roughness scale
	float4 PBRParams5 : packoffset(c4);    // fuzz roughness (negative uses base roughness), displacement scale
};

#		endif
#		include "Common/LightingEval.hlsli"
#		include "GrassLighting/GrassLighting.hlsli"

#		if defined(WETNESS_EFFECTS)
#			include "WetnessEffects/WetnessEffects.hlsli"

/** @brief Rain wetness override. Distant grass uses it to skip splashes. */
float GetGrassRainWetness(float3 vertexNormal)
{
#			if defined(GRASS_SIMPLE_SHADING)
	return max(0.0, SharedData::wetnessEffectsSettings.Wetness * saturate(max(SharedData::wetnessEffectsSettings.MinRainWetness, vertexNormal.z)) * SharedData::wetnessEffectsSettings.MaxRainWetness);
#			else
	return -1.0;
#			endif
}
#		endif

#		if defined(TRUE_PBR)
PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;
#			if defined(RENDER_DEPTH)
	float diffuseAlpha = input.Fade * TexBaseSampler.SampleBias(SampBaseSampler, input.TexCoord.xy, SharedData::MipBias).w;
#			elif defined(DO_ALPHA_TEST)
	// Match the depth pass's UVs and mip selection before applying parallax.
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, input.TexCoord.xy, SharedData::MipBias);
	float diffuseAlpha = input.Color.w * baseColor.w;
#			endif
#			if defined(RENDER_DEPTH) || defined(DO_ALPHA_TEST)
	if ((diffuseAlpha - AlphaTestRefRS) < 0)
		discard;
#			endif
#			if defined(RENDER_DEPTH)
#				ifdef GRASS_OPTIMIZATIONS
	psout.PS.xyz = input.HPosition.zzz;
#				else
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
#				endif
	psout.PS.w = diffuseAlpha;
	return psout;
#			else
	psout.MotionVectors = MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1));

	float3 viewDirection = -normalize(input.WorldPosition.xyz);
	float3 vertexNormal = normalize(input.VertexNormal.xyz);
	float3 clumpNormal = normalize(input.ClumpNormal);
	float3 faceNormal = PBR::GetThinSurfaceFaceNormal(input.WorldPosition.xyz, viewDirection, vertexNormal);
	const bool sphereNormal = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassSphereNormal) != 0;
	// Winding keeps sidedness constant across interpolated blade normals.
	if (!sphereNormal && !frontFace)
		vertexNormal = -vertexNormal;

	const bool pbrDetail = IsFullShading(input);
	float2 uv = input.TexCoord.xy;
	float3 normal = vertexNormal;
	float4 rawRMAOS = float4(1, 0, 1, 0);
#				ifdef GRASS_OPTIMIZATIONS
	[branch] if (pbrDetail)
#				endif
	{
#				if defined(EXTENDED_MATERIALS) && !defined(GRASS_PBR_NO_DISPLACEMENT)
		[branch] if (SharedData::extendedMaterialSettings.EnableParallax && PBRParams5.y > 0.0 &&
					 (PBRFlags & PBR::Flags::HasDisplacement) != 0)
		{
			// Offset UVs in the model's plane and limit the shift at grazing angles.
			float3 viewDirTS = mul(GrassLighting::CalculateTBN(faceNormal, -input.WorldPosition.xyz, uv), viewDirection);
			float heightOffset = TexDisplacementSampler.SampleBias(SampNormalSampler, uv, SharedData::MipBias).r - 0.5;
			float2 parallaxUV = uv + viewDirTS.xy * (0.02 * PBRParams5.y * heightOffset / lerp(0.3, 1.0, saturate(viewDirTS.z)));

#					if defined(DO_ALPHA_TEST)
			// Keep the original shading UVs when the offset crosses the cutout.
			float4 parallaxColor = TexBaseSampler.SampleBias(SampBaseSampler, parallaxUV, SharedData::MipBias);
			bool insideCutout = input.Color.w * parallaxColor.w >= AlphaTestRefRS;

			parallaxUV = insideCutout ? parallaxUV : uv;
			baseColor.xyz = insideCutout ? parallaxColor.xyz : baseColor.xyz;
#					endif

			uv = parallaxUV;
		}
#				endif
		float4 normalSample = TexNormalSampler.SampleBias(SampNormalSampler, uv, SharedData::MipBias);
		float3x3 tbn = GrassLighting::CalculateTBN(vertexNormal, -input.WorldPosition.xyz, input.TexCoord.xy);
		normal = normalize(mul(GrassLighting::TransformNormal(Math::ReconstructTwoChannelNormal(normalSample.xyz)), tbn));

		rawRMAOS = TexRMAOSSampler.SampleBias(SampRMAOSSampler, uv, SharedData::MipBias) *
		           float4(PBRParams1.x, 1, 1, PBRParams1.y);
	}
#				ifndef DO_ALPHA_TEST
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, uv, SharedData::MipBias);
#				endif
	float3 linearBaseColor = Color::LambertAlbedo(ColorManagement::DiffuseToWorking(baseColor.xyz, true));

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	float grassBrightness = 1.0;
	if (SharedData::grassLightingSettings.OverrideComplexGrassSettings)
		grassBrightness *= SharedData::grassLightingSettings.BasicGrassBrightness;

#				ifdef GRASS_OPTIMIZATIONS
	grassBrightness *= input.GrassMeta.y;
#				endif
	linearBaseColor *= Color::PBRMaterialToLinear(grassBrightness.xxx);

	// Blend clump shading after constructing the normal-map basis.
	if (!sphereNormal) {
		normal = GrassLighting::GetClumpBlendedNormal(normal, clumpNormal);
	}

	MaterialProperties material = (MaterialProperties)0;
	material.ThinSurfaceSpecularWeight = saturate(frontFace ? PBRParams4.y : PBRParams4.z);
	material.Roughness = clamp(rawRMAOS.x * (frontFace ? 1.0f : PBRParams4.w), PBR::Constants::MinRoughness, PBR::Constants::MaxRoughness);
	material.Metallic = saturate(rawRMAOS.y);
	material.AO = rawRMAOS.z;

	float3 vertexColor = ColorManagement::PBRVertexColorToLinear(input.Color.xyz);
	float vertexAO = max(max(vertexColor.r, vertexColor.g), vertexColor.b);
	vertexColor = Color::LinearSRGBToWorking(vertexColor / max(vertexAO, EPSILON_DIVISION));

	material.BaseColor = Color::LinearToPBRMaterial(linearBaseColor * vertexColor);
	material.F0 = lerp(saturate(rawRMAOS.w), material.BaseColor, material.Metallic);
	material.BaseColor *= 1 - material.Metallic;
	material.Thickness = 1.0f;

	[branch] if ((PBRFlags & PBR::Flags::Subsurface) != 0)
	{
		material.SubsurfaceColor = PBRParams2.xyz;
		material.Thickness = PBRParams2.w;
		material.SubsurfaceBalance = PBRParams4.x;
		[branch] if (pbrDetail && (PBRFlags & PBR::Flags::HasFeatureTexture0) != 0)
		{
			float4 subsurface = TexSubsurfaceSampler.SampleBias(SampSubsurfaceSampler, uv, SharedData::MipBias);
			material.SubsurfaceColor *= Color::Albedo(Color::LinearSRGBToWorking(subsurface.xyz)) * grassBrightness;
			material.Thickness *= subsurface.w;
		}
		else
		{
			material.SubsurfaceColor *= material.BaseColor;
		}
	}

#				if !defined(GRASS_PBR_NO_FUZZ)
	const bool fuzzDetail = pbrDetail;
#				else
	const bool fuzzDetail = false;
#				endif
	[branch] if (fuzzDetail && (PBRFlags & PBR::Flags::Fuzz) != 0)
	{
		material.FuzzColor = Color::LinearSRGBToWorking(PBRParams3.xyz);
		material.FuzzWeight = PBRParams3.w;
		material.FuzzRoughness = PBRParams5.x;
		[branch] if ((PBRFlags & PBR::Flags::HasFeatureTexture1) != 0)
		{
			float4 fuzz = TexFuzzSampler.SampleBias(SampFuzzSampler, uv, SharedData::MipBias);
			material.FuzzColor *= Color::LinearSRGBToWorking(fuzz.xyz);
			material.FuzzWeight *= fuzz.w;
		}
	}

	const float grassNdotV = clamp(abs(dot(normal, viewDirection)), EPSILON_DOT_CLAMP, 1.0f);
	material.Fuzz = PBR::CreateFuzzLayer(material, grassNdotV, fuzzDetail);
	PBR::CacheFuzzLTC(material.Fuzz, normal, viewDirection, grassNdotV);

	float viewDepth = dot(FrameBuffer::CameraView[2], float4(input.WorldPosition.xyz, 1.0));
	float2 screenUV = input.HPosition.xy * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);
	float3 dirLightColor = input.DirLightAndSkyVis.xyz;

#				if defined(WATER_EFFECTS) || defined(WETNESS_EFFECTS)
	float4 waterData = SharedData::GetWaterData(input.WorldPosition.xyz);
#				endif

#				if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(waterData, input.WorldPosition.xyz, input.HPosition.xy);
#				endif

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));
	float dirDetailedShadow = SharedData::InInterior ? 1.0 : shadowColor.x;

	float dirSoftShadow = dirDetailedShadow;
	float skylightingShadowVisibility = input.DirLightAndSkyVis.w;
#				if defined(SKYLIGHTING)
	float skylightingFade = Skylighting::GetFadeOutFactor(input.WorldPosition.xyz);
	sh2 skylightingSH = input.SkylightingSH;
	if (!SharedData::InInterior)
		dirSoftShadow = min(skylightingShadowVisibility, dirDetailedShadow);
#				endif

#				if defined(WETNESS_EFFECTS)
	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, viewDepth);
	float waterHeight = waterData.w;
	float3 wetnessWorldPosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
#					if defined(SKYLIGHTING)
	float wetnessOcclusion = saturate(SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1)));
#					else
	float wetnessOcclusion = 1.0;
#					endif
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::GetSurfaceWetnessState(input.WorldPosition.xyz, wetnessWorldPosition, wetnessWorldPosition, normal, vertexNormal, waterHeight, wetnessOcclusion, nearFactor, GetGrassRainWetness(vertexNormal), 0.0, false, false);
	float wetnessPorosity = 1.0;
	WetnessEffects::ApplySurfaceWetnessAlbedo(material.BaseColor, wetnessState, wetnessPorosity);
#				endif

	PBR::ThinSurface grassSurface = PBR::CreateThinSurface(material, grassNdotV, pbrDetail);

	float3 wetnessDirectSpecularColor = 0;
	float dirFrontContactShadow = 1.0;
#				if defined(SCREEN_SPACE_SHADOWS)
	if (!SharedData::InInterior && pbrDetail)
		dirFrontContactShadow = ScreenSpaceShadows::GetThinSurfaceScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise,
			dot(faceNormal, SharedData::DirLightDirection.xyz));
#				endif  // SCREEN_SPACE_SHADOWS

	float canopyVisibility = GrassLighting::GetCanopyVisibility(input.VertexNormal.w);
	float dirClumpVisibility = canopyVisibility * (sphereNormal ? 1.0 : GrassLighting::GetClumpLightVisibility(clumpNormal, SharedData::DirLightDirection.xyz));
	dirDetailedShadow = ColorManagement::SceneColor::ScaleByLinear(dirDetailedShadow * dirFrontContactShadow, dirClumpVisibility);
	dirSoftShadow = ColorManagement::SceneColor::ScaleByLinear(dirSoftShadow, dirClumpVisibility);

	float wrap = saturate(SharedData::grassLightingSettings.PBRWrappedLightingAmount);
	DirectLightingOutput totalLighting = (DirectLightingOutput)0;
	DirectContext dirContext = CreateGrassDirectContext(normal, vertexNormal, viewDirection,
		SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow, dirSoftShadow);
	dirContext.frontTransmissionVisibility = dirFrontContactShadow;
	dirContext.lightDisk = pbrDetail ? LightDisk::DirectionalSource() : float2(0.0, 1.0);
	DirectLightingOutput dirOutput;
	PBR::GetDirectLightInputThinSurface(dirOutput, dirContext, material, grassSurface, pbrDetail, wrap);
#				if defined(WETNESS_EFFECTS)
	if (pbrDetail)
		dirOutput.transmission *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow, dirOutput.diffuse, dirOutput.specular, wetnessDirectSpecularColor, dirContext.lightDisk);
#				endif
	totalLighting.diffuse += dirOutput.diffuse;
	totalLighting.specular += dirOutput.specular;
	totalLighting.transmission += dirOutput.transmission;

#				if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;
	if (LightLimitFix::GetClusterIndex(screenUV, viewDepth, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
#					if defined(SCREEN_SPACE_SHADOWS)
			const float localContactVisibility = ScreenSpaceShadows::GetLocalContactShadow(input.HPosition.xy, viewDepth);
#					endif
			[loop] for (uint i = 0; i < lightCount; ++i)
			{
				LightLimitFix::Light light = LightLimitFix::lights[LightLimitFix::lightList[lightOffset + i]];
				float3 lightVector = light.positionWS.xyz - input.WorldPosition.xyz;
				float distSq = dot(lightVector, lightVector);
				if (!(light.lightFlags & LightLimitFix::LightFlags::Lightning) && distSq >= light.radius * light.radius)
					continue;
				float lightDist = sqrt(distSq);
				float attenuation = LightLimitFix::GetAttenuation(lightDist, light);
				if (attenuation < 1e-5)
					continue;

				float3 lightColor = Color::PointLight(light.color.xyz) * attenuation * light.fade;
				float lightShadow = 1.0;
				[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
					lightShadow = GetGrassLocalShadow(light, input.WorldPosition.xyz, screenNoise, pbrDetail);
				else if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
					lightShadow = shadowColor[light.shadowLightIndex];
#					if defined(SCREEN_SPACE_SHADOWS)
				if (light.lightFlags & LightLimitFix::LightFlags::ContactShadow)
					lightShadow *= localContactVisibility;
#					endif

				float3 lightDirection = lightVector / max(lightDist, EPSILON_DIVISION);
				lightShadow = ColorManagement::SceneColor::ScaleByLinear(lightShadow, canopyVisibility * (sphereNormal ? 1.0 : GrassLighting::GetClumpLightVisibility(clumpNormal, lightDirection)));

				DirectContext pointContext = CreateGrassDirectContext(normal, vertexNormal, viewDirection,
					lightDirection, lightColor, lightShadow, lightShadow);
				DirectLightingOutput pointOutput;
				PBR::GetDirectLightInputThinSurface(pointOutput, pointContext, material, grassSurface, pbrDetail, wrap);
#					if defined(WETNESS_EFFECTS)
				if (pbrDetail)
					pointOutput.transmission *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, lightDirection, lightColor, lightShadow, pointOutput.diffuse, pointOutput.specular, wetnessDirectSpecularColor);
#					endif

				totalLighting.diffuse += pointOutput.diffuse;
				totalLighting.specular += pointOutput.specular;
				totalLighting.transmission += pointOutput.transmission;
			}
		}
	}
#				endif

	IndirectLobeWeights indirectLobes;
	IndirectContext indirectContext = CreateIndirectLightingContext(normal, vertexNormal, viewDirection);
	PBR::GetIndirectLobeWeightsThinSurface(indirectLobes, indirectContext, material, grassSurface);
	indirectLobes.diffuse = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.diffuse, canopyVisibility);
	indirectLobes.specular = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.specular, canopyVisibility);
	indirectLobes.frontTransmission = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.frontTransmission, canopyVisibility);
	indirectLobes.backTransmission = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.backTransmission, canopyVisibility);

	float3 wetnessReflectance = 0;
#				if defined(WETNESS_EFFECTS)
	if (pbrDetail)
		wetnessReflectance = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(indirectLobes.diffuse, indirectLobes.specular, wetnessState, viewDirection);
	indirectLobes.frontTransmission *= 1.0 - wetnessReflectance;
	indirectLobes.backTransmission *= 1.0 - wetnessReflectance;
#				endif

	float3 directColor = totalLighting.diffuse + totalLighting.transmission;
	float3 frontAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));
#				if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		frontAmbientColor = ImageBasedLighting::GetDiffuseIBL(frontAmbientColor, -normal, input.WorldPosition.xyz);
#				endif
	directColor += indirectLobes.diffuse * frontAmbientColor;
	float3 outputAlbedo = indirectLobes.diffuse;
	float3 directionalAmbientColor = frontAmbientColor * outputAlbedo;
#				if defined(SKYLIGHTING)
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, input.WorldPosition.xyz, normal, vertexAO, skylightingFade);
	[branch] if ((PBRFlags & PBR::Flags::Subsurface) != 0)
		skylightingDiffuse = PBR::GetFoliageSkyVisibility(skylightingDiffuse, material.Thickness);
	Skylighting::ApplySkylighting(directColor, directionalAmbientColor, outputAlbedo, skylightingDiffuse);
#				endif

	[unroll] for (uint side = 0; side < 2; ++side)
	{
		float3 transmissionWeight = side == 0 ? indirectLobes.frontTransmission : indirectLobes.backTransmission;
		[branch] if (any(transmissionWeight > 0.0f))
		{
			float3 transmissionNormal = side == 0 ? normal : -normal;
			float3 ambientColor = frontAmbientColor;
			if (side == 1) {
				ambientColor = Color::Ambient(max(0, SharedData::GetAmbient(transmissionNormal)));
#				if defined(IBL)
				if (SharedData::iblSettings.EnableIBL)
					ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, -transmissionNormal, input.WorldPosition.xyz);
#				endif
			}
			float3 transmittedAmbientColor = GetThinSurfaceTransmissionLighting(ambientColor, transmissionWeight, transmissionNormal,
				input.WorldPosition.xyz, vertexAO, material.Thickness
#				if defined(SKYLIGHTING)
				,
				skylightingSH,
				skylightingFade
#				endif
			);
			if (side == 1)
				transmittedAmbientColor = PBR::GetThinSurfaceBackAmbient(directionalAmbientColor, transmittedAmbientColor);
			directColor += transmittedAmbientColor;
			directionalAmbientColor += transmittedAmbientColor;
		}
	}
	// Deferred diffuse and GI use reflection albedo without transmission.

	[branch] if ((PBRFlags & PBR::Flags::HasEmissive) != 0)
	{
		float3 glowColor = ColorManagement::TextureToWorking(TexEmissiveSampler.SampleBias(SampEmissiveSampler, uv, SharedData::MipBias).xyz, true) * SharedData::linearLightingSettings.glowmapMult;
		float3 emitVertexColor = PBR::ApplyVertexAOStrength(ColorManagement::PBRVertexColorToLinear(input.Color.xyz), SharedData::truePBRSettings.VertexAOStrength);
		emitVertexColor = Color::LinearSRGBToWorking(emitVertexColor);
		glowColor *= PBRParams1.z;
		directColor += Color::LinearToPBRMaterial(glowColor) * Color::LinearToPBRMaterial(emitVertexColor);
	}

	directColor *= Color::PBRLightingScale;
	directionalAmbientColor *= Color::PBRLightingScale;
	outputAlbedo *= Color::PBRLightingScale;
	totalLighting.specular *= Color::PBRLightingScale;

	float3 outputColor = FogNearColor.w * directColor;
#				if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation) {
		if (SharedData::lightLimitFixSettings.LightsVisualisationMode < 2) {
			outputColor = Color::TurboColormap(0);
		} else {
			outputColor = Color::TurboColormap((float)lightCount / MAX_CLUSTER_LIGHTS);
		}
	}
#				endif

	float3 outputNormal = normal;
	float outputRoughness = material.Roughness;
#				if defined(WETNESS_EFFECTS)
	if (pbrDetail)
		WetnessEffects::ApplySurfaceWetnessOutput(wetnessState, outputNormal, outputRoughness);
#				endif
	float3 normalVS = normalize(FrameBuffer::WorldToView(outputNormal, false));
	psout.Diffuse = float4(outputColor, 1);
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(normalVS), 1 - outputRoughness, 1);
	psout.Albedo = float4(outputAlbedo, 1);
	psout.Specular = float4(totalLighting.specular + wetnessDirectSpecularColor * Color::PBRLightingScale, 1);
	psout.Reflectance = float4(indirectLobes.specular + wetnessReflectance, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(1.0 - vertexAO, 0, 0, 1);
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
	return psout;
#			endif
}
#		else
PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

#			if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#			endif

	// Exclude TruePBR textures from the atlas test to avoid false positives.
	const bool pbr = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassPBR) != 0;
#			ifdef GRASS_OPTIMIZATIONS
#				if defined(RENDER_DEPTH)
	const float isComplexMeta = input.IsComplex;
#				else
	const float isComplexMeta = input.GrassMeta.z;
#				endif
	bool complex = !pbr && isComplexMeta > 0.5;
	[branch] if (!pbr && isComplexMeta < 0.0)
#			else
	bool complex = false;
	[branch] if (!pbr)
#			endif
	{
		float x, y;
		TexBaseSampler.GetDimensions(x, y);
		const float3 complexTest = TexBaseSampler.Load(int3(0, (int)y - 1, 0)).xyz * 2.0 - 1.0;
		// Reject diffuse texels that resemble unit normals but point below the surface.
		complex = complexTest.z > 0.0 && abs(length(complexTest) - 1.0) < SharedData::grassLightingSettings.ComplexGrassThreshold;
	}

	const float2 diffuseUV = float2(input.TexCoord.x, input.TexCoord.y * (complex ? 0.5 : 1.0));
#			if defined(RENDER_DEPTH)
	const float baseAlpha = TexBaseSampler.SampleBias(SampBaseSampler, diffuseUV, SharedData::MipBias).w;
	const float diffuseAlpha = input.Fade * baseAlpha;
	if ((diffuseAlpha - AlphaTestRefRS) < 0)
		discard;

#				ifdef GRASS_OPTIMIZATIONS
	// SV_POSITION.z already contains rasterized depth.
	psout.PS.xyz = input.HPosition.zzz;
#				else
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
#				endif
	psout.PS.w = diffuseAlpha;
#			else
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, diffuseUV, SharedData::MipBias);
#				if defined(DO_ALPHA_TEST)
	float diffuseAlpha = input.Color.w * baseColor.w;
	if ((diffuseAlpha - AlphaTestRefRS) < 0) {
		discard;
	}
#				endif

	baseColor.xyz = Color::Albedo(ColorManagement::DiffuseToWorking(baseColor.xyz));

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	const bool fullShading = IsFullShading(input);
	// Distant shading still needs the atlas's diffuse half.
	const bool complexDetail = complex && fullShading;
	float4 specColor = complexDetail ? TexBaseSampler.SampleBias(SampBaseSampler, float2(input.TexCoord.x, 0.5 + input.TexCoord.y * 0.5), SharedData::MipBias) : 1;

	psout.MotionVectors = MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1));

	float3 viewDirection = -normalize(input.WorldPosition.xyz);
	float3 vertexNormal = normalize(input.VertexNormal.xyz);

	float viewDepth = dot(FrameBuffer::CameraView[2], float4(input.WorldPosition.xyz, 1.0));
	float2 screenUV = input.HPosition.xy * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);

	float3 clumpNormal = normalize(input.ClumpNormal);
#				if defined(SCREEN_SPACE_SHADOWS)
	float3 faceNormal = PBR::GetThinSurfaceFaceNormal(input.WorldPosition.xyz, viewDirection, vertexNormal);
#				endif
	const bool sphereNormal = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassSphereNormal) != 0;
	const bool useClumpOcclusion = !sphereNormal && !complex;
	// Winding keeps sidedness constant across interpolated blade normals.
	if (!sphereNormal && !frontFace)
		vertexNormal = -vertexNormal;

	float3 normal = vertexNormal;
	float3x3 tbn = 0;

	if (complexDetail) {
		float3 normalColor = GrassLighting::TransformNormal(specColor.xyz);
		// Reconstruct the tangent basis from derivatives because no tangents are supplied.
		tbn = GrassLighting::CalculateTBN(normal, -input.WorldPosition.xyz, input.TexCoord.xy);
		normal = normalize(mul(normalColor, tbn));
	}

	// Blend clump shading after constructing the normal-map basis.
	if (!sphereNormal) {
		normal = GrassLighting::GetClumpBlendedNormal(normal, clumpNormal);
	}
	float3 specularNormal = normal;
	if (!sphereNormal)
		specularNormal = PBR::GetThinSurfaceNormal(normal, viewDirection);

	if (!complex || SharedData::grassLightingSettings.OverrideComplexGrassSettings)
		baseColor.xyz *= SharedData::grassLightingSettings.BasicGrassBrightness;

#				ifdef GRASS_OPTIMIZATIONS
	baseColor.xyz *= input.GrassMeta.y;
#				endif

	float roughness = saturate(1.0 - specColor.w);

	const bool hasSubsurface = SharedData::grassLightingSettings.SubsurfaceScatteringAmount > 0.0;
	const float grassOpacity = 1.0 - 0.5 * saturate(SharedData::grassLightingSettings.SubsurfaceScatteringAmount);

	float3 vertexColor = ColorManagement::SRGBToWorking(input.Color.xyz);
	float vertexAO = ColorManagement::SRGBToWorking(max(max(input.Color.r, input.Color.g), input.Color.b));
	vertexColor /= max(vertexAO, EPSILON_DIVISION);

#				if defined(WATER_EFFECTS) || defined(WETNESS_EFFECTS)
	float4 waterData = SharedData::GetWaterData(input.WorldPosition.xyz);
#				endif

#				if defined(SKYLIGHTING)
	float3 positionMSSkylight = input.WorldPosition.xyz;
	float skylightingFade = Skylighting::GetFadeOutFactor(input.WorldPosition.xyz);
	sh2 skylightingSH = input.SkylightingSH;
#					if defined(SKYLIGHTING_SHADOW_VIS)
	skylightingShadowVisibility = input.DirLightAndSkyVis.w;
#					endif
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal, vertexAO, skylightingFade);
	if (complex && hasSubsurface)
		skylightingDiffuse = PBR::GetFoliageSkyVisibility(skylightingDiffuse, grassOpacity);
#				endif  // SKYLIGHTING

#				if defined(WETNESS_EFFECTS)
	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, viewDepth);
	float waterHeight = waterData.w;
	float3 wetnessWorldPosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
#					if defined(SKYLIGHTING)
	float wetnessOcclusion = saturate(SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1)));
#					else
	float wetnessOcclusion = 1.0;
#					endif
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::GetSurfaceWetnessState(input.WorldPosition.xyz, wetnessWorldPosition, wetnessWorldPosition, normal, vertexNormal, waterHeight, wetnessOcclusion, nearFactor, GetGrassRainWetness(vertexNormal), 0.0, false, false);
	float wetnessPorosity = 1.0;
	WetnessEffects::ApplySurfaceWetnessAlbedo(baseColor.xyz, wetnessState, wetnessPorosity);
#				endif

	float3 dirLightColor = input.DirLightAndSkyVis.xyz;

	float dirNdotL = dot(normal, SharedData::DirLightDirection.xyz);
	const float2 lightDisk = fullShading ? LightDisk::DirectionalSource() : float2(0.0, 1.0);

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));

#				if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(waterData, input.WorldPosition.xyz, input.HPosition.xy);
#				endif

	float dirShadow = SharedData::InInterior ? 1.0 : shadowColor.x;
	float dirFrontContactShadow = 1.0;
	float2 dirTransmissionShadow = dirShadow;

#				if defined(SCREEN_SPACE_SHADOWS)
	if (!SharedData::InInterior && fullShading)
		dirFrontContactShadow = ScreenSpaceShadows::GetThinSurfaceScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise,
			dot(faceNormal, SharedData::DirLightDirection.xyz));
#				endif  // SCREEN_SPACE_SHADOWS

	float3 diffuseColor = 0;
	float3 specularColor = 0;

	float3 lightsDiffuseColor = 0;
	float3 lightsSpecularColor = 0;
#				if defined(WETNESS_EFFECTS)
	float3 wetnessDirectSpecularColor = 0;
#				endif

#				if defined(SKYLIGHTING)
	dirTransmissionShadow = SharedData::InInterior ? 1.0 : skylightingShadowVisibility;
#				endif  // SKYLIGHTING

	// Receiver opacity cannot determine whether the object blocking sunlight transmits it.
	dirTransmissionShadow = min(dirTransmissionShadow, dirShadow);

	float canopyVisibility = GrassLighting::GetCanopyVisibility(input.VertexNormal.w);
	float dirClumpVisibility = canopyVisibility * (useClumpOcclusion ? GrassLighting::GetClumpLightVisibility(clumpNormal, SharedData::DirLightDirection.xyz) : 1.0);
	float dirDetailedShadow = ColorManagement::SceneColor::ScaleByLinear(dirShadow * dirFrontContactShadow, dirClumpVisibility);
	dirTransmissionShadow.x = ColorManagement::SceneColor::ScaleByLinear(dirTransmissionShadow.x * dirFrontContactShadow, dirClumpVisibility);
	dirTransmissionShadow.y = ColorManagement::SceneColor::ScaleByLinear(dirTransmissionShadow.y, dirClumpVisibility);

	float3 albedo = baseColor.xyz * vertexColor;
	float3 reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo;
	GrassLighting::GetSubsurfaceAlbedos(albedo, SharedData::grassLightingSettings.SubsurfaceScatteringAmount,
		SharedData::grassLightingSettings.SubsurfaceBalance, reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo);
	// Basic grass uses its split albedo as the full scattering budget.
	float3 shineThroughAlbedo = complex && hasSubsurface ? albedo : 0.0;
	float3 transmissionRadiance;
	PBR::GetThinSurfaceDirectScattering(reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo, shineThroughAlbedo, grassOpacity, dirLightColor * Color::BRDFScale,
		dirNdotL, 0.0, dirDetailedShadow, dirTransmissionShadow, lightsDiffuseColor, transmissionRadiance, lightDisk);

	float3 dirDiffuseColor = lightsDiffuseColor;
	float3 dirSpecularColor = 0;
	if (complexDetail)
		dirSpecularColor = dirDetailedShadow * GrassLighting::GetLightSpecularInput(SharedData::DirLightDirection.xyz, viewDirection, specularNormal, dirLightColor, SharedData::grassLightingSettings.Glossiness, lightDisk) * Color::BRDFScale;
#				if defined(WETNESS_EFFECTS)
	if (fullShading)
		transmissionRadiance *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow * Color::PBRLightingCompensation * Color::PBRLightingScale, dirDiffuseColor, dirSpecularColor, wetnessDirectSpecularColor, lightDisk);
#				endif
	lightsDiffuseColor = dirDiffuseColor;
	lightsSpecularColor += dirSpecularColor;

#				if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;

	if (LightLimitFix::GetClusterIndex(screenUV, viewDepth, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;

			[loop] for (uint i = 0; i < lightCount; i++)
			{
				uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
				LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];

				float3 lightDirection = light.positionWS.xyz - input.WorldPosition.xyz;
				float distSq = dot(lightDirection, lightDirection);
				if (!(light.lightFlags & LightLimitFix::LightFlags::Lightning) && distSq >= light.radius * light.radius)
					continue;
				float lightDist = sqrt(distSq);

				float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
				if (intensityMultiplier < 1e-5)
					continue;

				float3 lightColor = Color::PointLight(light.color.xyz) * intensityMultiplier * light.fade;
				float lightShadow = 1.0;

				float shadowComponent = 1.0;
				[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
				{
					shadowComponent = GetGrassLocalShadow(light, input.WorldPosition.xyz, screenNoise, fullShading);
					lightShadow *= shadowComponent;
				}
				else if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
				{
					shadowComponent = shadowColor[light.shadowLightIndex];
					lightShadow *= shadowComponent;
				}

				float3 normalizedLightDirection = lightDirection / max(lightDist, EPSILON_DIVISION);

				float3 pointLightColor = lightColor;
				lightShadow = ColorManagement::SceneColor::ScaleByLinear(lightShadow, canopyVisibility * (useClumpOcclusion ? GrassLighting::GetClumpLightVisibility(clumpNormal, normalizedLightDirection) : 1.0));
				lightColor *= lightShadow;

				float NdotL = dot(normal, normalizedLightDirection);
				float3 lightDiffuseColor, lightTransmissionColor;
				PBR::GetThinSurfaceDirectScattering(reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo, shineThroughAlbedo, grassOpacity, lightColor * Color::BRDFScale,
					NdotL, 0.0, 1.0, 1.0, lightDiffuseColor, lightTransmissionColor);
				float3 lightSpecularColor = 0;

				if (complexDetail)
					lightSpecularColor = GrassLighting::GetLightSpecularInput(normalizedLightDirection, viewDirection, specularNormal, lightColor, SharedData::grassLightingSettings.Glossiness) * Color::BRDFScale;
#					if defined(WETNESS_EFFECTS)
				if (fullShading)
					lightTransmissionColor *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, normalizedLightDirection, pointLightColor, lightShadow * Color::PBRLightingCompensation * Color::PBRLightingScale, lightDiffuseColor, lightSpecularColor, wetnessDirectSpecularColor);
#					endif
				transmissionRadiance += lightTransmissionColor;
				lightsDiffuseColor += lightDiffuseColor;
				lightsSpecularColor += lightSpecularColor;
			}
		}
	}
#				endif  // LIGHT_LIMIT_FIX

	diffuseColor += lightsDiffuseColor;

	float3 frontAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));
#				if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		frontAmbientColor = ImageBasedLighting::GetDiffuseIBL(frontAmbientColor, -normal, input.WorldPosition.xyz);
#				endif

	float3 reflectance = 0;
	float3 diffuseLobeWeight = reflectionAlbedo;
#				if defined(WETNESS_EFFECTS)
	float3 wetnessReflectance = 0;
	if (fullShading)
		wetnessReflectance = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(diffuseLobeWeight, reflectance, wetnessState, viewDirection);
	frontTransmissionAlbedo *= 1.0 - wetnessReflectance;
	backTransmissionAlbedo *= 1.0 - wetnessReflectance;
#				endif

	float3 directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(frontAmbientColor * diffuseLobeWeight, canopyVisibility);
	diffuseColor += directionalAmbientColor;

#				if defined(SKYLIGHTING)
	Skylighting::ApplySkylighting(diffuseColor, directionalAmbientColor, diffuseLobeWeight, skylightingDiffuse);
#				endif

	[unroll] for (uint side = 0; side < 2; ++side)
	{
		float3 transmissionAlbedo = ColorManagement::SceneColor::ScaleByLinear(side == 0 ? frontTransmissionAlbedo : backTransmissionAlbedo, canopyVisibility);
		[branch] if (any(transmissionAlbedo > 0.0))
		{
			float3 transmissionNormal = side == 0 ? normal : -normal;
			float3 ambientColor = frontAmbientColor;
			if (side == 1) {
				ambientColor = Color::Ambient(max(0, SharedData::GetAmbient(transmissionNormal)));
#				if defined(IBL)
				if (SharedData::iblSettings.EnableIBL)
					ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, -transmissionNormal, input.WorldPosition.xyz);
#				endif
			}
			float3 transmittedAmbientColor = GetThinSurfaceTransmissionLighting(ambientColor, transmissionAlbedo, transmissionNormal,
				input.WorldPosition.xyz, vertexAO, complex ? grassOpacity : 1.0
#				if defined(SKYLIGHTING)
				,
				skylightingSH,
				skylightingFade
#				endif
			);
			if (side == 1)
				transmittedAmbientColor = PBR::GetThinSurfaceBackAmbient(directionalAmbientColor, transmittedAmbientColor);
			diffuseColor += transmittedAmbientColor;
			directionalAmbientColor += transmittedAmbientColor;
		}
	}

	diffuseColor += transmissionRadiance;

	specularColor += lightsSpecularColor;
	specularColor *= specColor.w * SharedData::grassLightingSettings.SpecularStrength;
#				if defined(WETNESS_EFFECTS)
	specularColor += wetnessDirectSpecularColor;
#				endif

#				if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation) {
		if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 0) {
			diffuseColor.xyz = Color::TurboColormap(0);
		} else if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 1) {
			diffuseColor.xyz = Color::TurboColormap(0);
		} else {
			diffuseColor.xyz = Color::TurboColormap((float)lightCount / MAX_CLUSTER_LIGHTS);
		}
	} else {
		psout.Diffuse = float4(diffuseColor, 1);
	}
#				else
	psout.Diffuse.xyz = FogNearColor.w * diffuseColor;
#				endif

	float3 outputNormal = normal;
	float outputRoughness = roughness;
#				if defined(WETNESS_EFFECTS)
	if (fullShading)
		WetnessEffects::ApplySurfaceWetnessOutput(wetnessState, outputNormal, outputRoughness);
#				endif
	float3 normalVS = normalize(FrameBuffer::WorldToView(outputNormal, false));
#				if defined(WETNESS_EFFECTS)
	psout.Reflectance = float4(reflectance + wetnessReflectance, 1);
#				else
	psout.Reflectance = float4(reflectance, 1);
#				endif
	psout.Albedo = float4(diffuseLobeWeight, 1);
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(normalVS), 1.0 - outputRoughness, 1);

	psout.Specular = float4(specularColor, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(1.0 - vertexAO, 0, 0, 0);
#			endif
#			if !defined(RENDER_DEPTH)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#				if defined(GRASS_LIGHTING)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#				endif
#			endif
	return psout;
}
#		endif  // TRUE_PBR
#	else
PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

#		if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#		endif

#		if defined(RENDER_DEPTH)
	const float baseAlpha = TexBaseSampler.SampleBias(SampBaseSampler, input.TexCoord.xy, SharedData::MipBias).w;
	const float diffuseAlpha = input.Fade * baseAlpha;
	if ((diffuseAlpha - AlphaTestRefRS) < 0) {
		discard;
	}

#			ifdef GRASS_OPTIMIZATIONS
	psout.PS.xyz = input.HPosition.zzz;
#			else
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
#			endif
	psout.PS.w = diffuseAlpha;
#		else
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, input.TexCoord.xy, SharedData::MipBias);
#			if defined(DO_ALPHA_TEST)
	const float diffuseAlpha = input.Color.w * baseColor.w;
	if ((diffuseAlpha - AlphaTestRefRS) < 0)
		discard;
#			endif

	baseColor.xyz = Color::Albedo(ColorManagement::DiffuseToWorking(baseColor.xyz));

#			ifdef GRASS_OPTIMIZATIONS
	baseColor.xyz *= input.GrassMeta.y;
#			endif

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	float viewDepth = dot(FrameBuffer::CameraView[2], float4(input.WorldPosition.xyz, 1.0));
	float2 screenUV = input.HPosition.xy * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));

	float3 dirLightColor = input.DirLightAndSkyVis.xyz;
#			if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(SharedData::GetWaterData(input.WorldPosition.xyz), input.WorldPosition.xyz, input.HPosition.xy);
#			endif

	const bool fullShading = IsFullShading(input);
	float dirDetailedShadow = 1.0;

	if (!SharedData::InInterior)
		dirDetailedShadow = shadowColor.x;

#			if defined(SCREEN_SPACE_SHADOWS)
	if (!SharedData::InInterior && fullShading)
		dirDetailedShadow *= ScreenSpaceShadows::GetScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise);
#			endif  // SCREEN_SPACE_SHADOWS

	const float2 lightDisk = fullShading ? LightDisk::DirectionalSource() : float2(0.0, 1.0);
	float3 diffuseColor = dirLightColor * dirDetailedShadow * LightDisk::DiffuseCosine(input.DirLightAngle, lightDisk);

#			if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;

	if (LightLimitFix::GetClusterIndex(screenUV, viewDepth, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;

			[loop] for (uint i = 0; i < lightCount; i++)
			{
				uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
				LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];

				float3 lightDirection = light.positionWS.xyz - input.WorldPosition.xyz;
				float distSq = dot(lightDirection, lightDirection);
				if (!(light.lightFlags & LightLimitFix::LightFlags::Lightning) && distSq >= light.radius * light.radius)
					continue;
				float lightDist = sqrt(distSq);

				float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
				if (intensityMultiplier < 1e-5)
					continue;

				float3 lightColor = Color::PointLight(light.color.xyz) * intensityMultiplier * light.fade;

				float lightShadow = 1.0;

				float shadowComponent = 1.0;
				[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
				{
					shadowComponent = GetGrassLocalShadow(light, input.WorldPosition.xyz, screenNoise, fullShading);
					lightShadow *= shadowComponent;
				}
				else if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
				{
					shadowComponent = shadowColor[light.shadowLightIndex];
					lightShadow *= shadowComponent;
				}

				lightColor *= lightShadow;

				diffuseColor += lightColor;
			}
		}
	}
#			endif  // LIGHT_LIMIT_FIX

#			ifdef GRASS_OPTIMIZATIONS
	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1.0)).xyz;
	float3 ddx = ddx_coarse(viewPosition);
	float3 ddy = ddy_coarse(viewPosition);
#			else
	float3 ddx = ddx_coarse(input.ViewSpacePosition);
	float3 ddy = ddy_coarse(input.ViewSpacePosition);
#			endif
	float3 normalVS = -normalize(cross(ddx, ddy));
	float3 normal = normalize(FrameBuffer::ViewToWorld(normalVS, false));

	float3 vertexColor = ColorManagement::SRGBToWorking(input.Color.xyz);

#			if defined(SKYLIGHTING)
	float3 positionMSSkylight = input.WorldPosition.xyz;
	sh2 skylightingSH = input.SkylightingSH;
#				if defined(SKYLIGHTING_SHADOW_VIS)
	skylightingShadowVisibility = input.DirLightAndSkyVis.w;
#				endif
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal);
#			endif  // SKYLIGHTING

	float3 directionalAmbientColor = Color::Ambient(max(0, AmbientColor.xyz));

#			if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal, input.WorldPosition.xyz);
#			endif

	float3 albedo = baseColor.xyz * vertexColor;

	diffuseColor = diffuseColor * Color::BRDFScale + directionalAmbientColor;

	diffuseColor *= albedo;
	directionalAmbientColor *= albedo;

#			if defined(SKYLIGHTING)
	Skylighting::ApplySkylighting(diffuseColor, directionalAmbientColor, albedo, skylightingDiffuse);
#			endif

	psout.Diffuse.xyz = FogNearColor.w * diffuseColor;

	psout.Diffuse.w = 1;

#			if !defined(DEFERRED) && defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		const bool inReflection = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection) != 0;
		const float3 physSkyViewDir = normalize(input.WorldPosition.xyz);
		if (inReflection)
			psout.Diffuse.xyz = PhysSky::CompositeAerialPerspectiveReflection(psout.Diffuse.xyz, physSkyViewDir, length(input.WorldPosition.xyz), SampColorSampler);
		else
			psout.Diffuse.xyz = PhysSky::CompositeAerialPerspective(psout.Diffuse.xyz, physSkyViewDir, input.Position.xy, screenUV, length(input.WorldPosition.xyz), SampColorSampler);
	}
#			endif

	psout.MotionVectors = MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1));
	psout.Normal.xy = GBuffer::EncodeNormal(normalVS);
	psout.Normal.zw = 0;

	psout.Albedo = float4(albedo, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(0, 0, 0, 0);
#		endif

#		if !defined(RENDER_DEPTH)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#			if defined(GRASS_LIGHTING)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#			endif
#		endif
	return psout;
}
#	endif

#endif  // PSHADER
