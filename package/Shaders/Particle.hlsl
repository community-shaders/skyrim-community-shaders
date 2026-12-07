// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/SharedData.hlsli"
#if defined(PHYSICAL_SKY) && defined(RAIN)
#	include "PhysicalSky/Lightning.hlsli"
#endif

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#if defined(ENVCUBE) && defined(RAIN) && defined(RAIN_REFRACTION)
#	include "Common/Random.hlsli"

#	include "RainRefraction/Raindrop.hlsli"

namespace Raindrop
{
	static const float MinimumRadiusPixels = 1.0;  // Smaller drops widen to this and fade by the area they gained

	/** @brief A drop's size and fall speed relative to the reference drop. */
	struct Variant
	{
		float radius;      ///< True radius in game units
		float speedScale;  ///< A multiple of 1 / SpeedSteps, so its extra fall wraps with the fall phase
	};

	/** @brief Size and speed of the drop at seed, the position its four corners share: a drop one sees, drawn by cross-section. */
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
#	if defined(ENVCUBE) && defined(RAIN) && defined(RAIN_REFRACTION)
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
#if defined(ENVCUBE) && defined(RAIN) && defined(RAIN_REFRACTION)
	float3 RaindropData: TEXCOORD2;  // xy: raindrop texture UV, z: coverage left after widening to the minimum size and spreading over the streak
#endif
};

#ifdef VSHADER
cbuffer PerTechnique : register(b0)
{
	float2 ScaleAdjust : packoffset(c0);
};

#	if defined(ENVCUBE) && defined(RAIN) && defined(RAIN_REFRACTION)
// Bound by RainRefraction::DrawDropCopies only for its copies of the rain volume: the engine's own draw reads 0
cbuffer RainCopy : register(b7)
{
	uint IsDropCopy;
};
#	endif

cbuffer PerGeometry : register(b2)
{
	row_major float4x4 WorldViewProj;  // 0
	row_major float4x4 WorldView;      // 4
#	if defined(ENVCUBE)
	row_major float4x4 PrecipitationOcclusionWorldViewProj;  // 8, 16
#	endif
	float4 fVars0;        // 8, 16 ENVCUBE 12, 20
	float4 fVars1;        // 9, 17 ENVCUBE 13, 21
	float4 fVars2;        // 10, 18 ENVCUBE 14, 22
	float4 fVars3;        // 11, 19 ENVCUBE 15, 23
	float4 fVars4;        // 12, 20 ENVCUBE 16, 24
	float4 Color1;        // 13, 21 ENVCUBE 17, 25
	float4 Color2;        // 14, 22 ENVCUBE 18, 26
	float4 Color3;        // 15, 23 ENVCUBE 19, 27
	float4 Velocity;      // 16, 24 ENVCUBE 20, 28
	float4 Acceleration;  // 17, 25 ENVCUBE 21, 29
	float4 Wind;          // 18, 26 ENVCUBE 22, 30
}

float2x2 GetRotationMatrix(float angle)
{
	float sine, cosine;
	sincos(angle, sine, cosine);

	return float2x2(float2(cosine, -sine), float2(sine, cosine));
}

VS_OUTPUT main(VS_INPUT input)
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
#		if defined(RAIN) && defined(RAIN_REFRACTION)
	// Copies of the volume stand for the drops the engine leaves out: each is shifted by its own fixed offset, so its
	// drops fall elsewhere, with sizes of their own
	if (SharedData::rainRefractionSettings.Enable && IsDropCopy)
		dropOffset = ((Random::pcg3d(uint3(input.InstanceID + 1, 0x5241u, 0x494Eu)) >> 8) / 16777216.0) * fVars2.x;
	const Raindrop::Variant variant = Raindrop::GetVariant(input.Position.xyz + dropOffset);
	// Each drop falls at its own terminal velocity in place of the speed the weather moves its rain at: the engine's
	// vertical offset is swapped for the drop's share of the reference drop's fall
	if (SharedData::rainRefractionSettings.Enable) {
		dropOffset.z += variant.speedScale * SharedData::rainRefractionSettings.FallPhase - fVars0.z;
		// Gusts passing over the camera drive the drops sideways
		dropOffset.xy += SharedData::rainRefractionSettings.GustPush.xy;
	}
#		endif
	float3 normalizedPosition = (fVars0.xyz + dropOffset + input.Position.xyz) / fVars2.xxx;
#		if defined(RAIN) && defined(RAIN_REFRACTION)
	// The terminal fall runs negative, so positions wrap into the volume from either side: the engine's mirrored wrap
	// below would put every negative position in the volume under the camera, hidden below the ground
	if (SharedData::rainRefractionSettings.Enable)
		normalizedPosition = frac(normalizedPosition);
	else
#		endif
		normalizedPosition = normalizedPosition >= -normalizedPosition ? frac(abs(normalizedPosition)) :
		                                                                 -frac(abs(normalizedPosition));

	float4 msPosition;
	msPosition.xyz = normalizedPosition * fVars2.xxx + (-(fVars2.x * 0.5).xxx + fVars1.xyz);
	msPosition.w = 1;

#		if defined(RAIN) && defined(RAIN_REFRACTION)
	vsout.RaindropData.z = 1.0;
	if (SharedData::rainRefractionSettings.Enable) {
		// Physically sized drop, centered on the vanilla streak and stretched along its motion
		float2 corner = sign(input.TexCoord1.xy);
		// The engine's Velocity is a fixed streak vector; the measured motion replaces it once the feature has one
		const float4 dropVelocity = SharedData::rainRefractionSettings.DropVelocity;
		const float3 velocity = float3(dropVelocity.xy + SharedData::rainRefractionSettings.GustPush.zw, dropVelocity.z * variant.speedScale);
		float3 motion = dropVelocity.w > 0.0 ? velocity * Raindrop::ShutterTime * SharedData::rainRefractionSettings.MotionStretch :
		                                       Velocity.xyz * abs(input.TexCoord1.y) * SharedData::rainRefractionSettings.MotionStretch;
		// The streak trails the drop's current position
		float4 center = msPosition - float4(motion * 0.5, 0);
		float4 leading = mul(WorldViewProj, center + float4(motion * 0.5, 0));
		float4 trailing = mul(WorldViewProj, center - float4(motion * 0.5, 0));
		float4 dropPosition = lerp(trailing, leading, corner.y * 0.5 + 0.5);

		float2 renderSize = SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy;
		const float dropRadius = variant.radius;
		float2 radiusClip = dropRadius * SharedData::rainRefractionSettings.TextureRadiusScale * abs(float2(FrameBuffer::CameraProj[0][0], FrameBuffer::CameraProj[1][1]));
		float2 radiusPixels = radiusClip * renderSize * 0.5 / max(abs(dropPosition.w), EPSILON_DIVISION);
		float rasterScale = max(1.0, Raindrop::MinimumRadiusPixels / max(min(radiusPixels.x, radiusPixels.y), EPSILON_DIVISION));
		float2 motionPixels = (leading.xy / max(abs(leading.w), EPSILON_DIVISION) - trailing.xy / max(abs(trailing.w), EPSILON_DIVISION)) * renderSize * 0.5;

		// Over one exposure the drop always covers its own area, spread over the streak it sweeps at the width the eye
		// resolves; the streak is drawn at least a pixel wide with that coverage, scaled by Rain Visibility (1 = physical)
		float radius = sqrt(radiusPixels.x * radiusPixels.y);
		float eyeRadius = max(radius, 0.25 * Raindrop::EyeAcuity * abs(FrameBuffer::CameraProj[1][1]) * renderSize.y);
		float motionLength = length(motionPixels);
		float eyeArea = Math::PI * eyeRadius * eyeRadius + 2.0 * eyeRadius * motionLength;
		vsout.RaindropData.z = saturate(SharedData::rainRefractionSettings.RainVisibility * Math::PI * radius * radius / max(eyeArea, EPSILON_DIVISION));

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

#	if defined(ENVCUBE) && defined(RAIN) && defined(RAIN_REFRACTION)
	// Corner offsets are +-particle size; their sign picks the corner of the drop's covered area in the raindrop texture, so one drop fills each particle
	vsout.RaindropData.xy = lerp(SharedData::rainRefractionSettings.TextureBounds.xy, SharedData::rainRefractionSettings.TextureBounds.zw, step(0, input.TexCoord1.xy));
#	endif

	return vsout;
}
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
#	if defined(ENVCUBE) && defined(RAIN) && defined(RAIN_REFRACTION)
Texture2D<float4> TexRaindropNormals : register(t80);
#	endif

cbuffer PerGeometry : register(b2)
{
	float ColorScale : packoffset(c0);
	float3 TextureSize : packoffset(c1);
};

#	define LinearSampler SampSourceTexture
#	include "Common/Permutation.hlsli"
#	include "Common/ShadowSampling.hlsli"
#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(DYNAMIC_CUBEMAPS)
#		define SampColorSampler SampSourceTexture
#		include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	endif

#	if defined(ENVCUBE) && defined(RAIN) && defined(DYNAMIC_CUBEMAPS) && defined(RAIN_REFRACTION)
#		define REFRACTIVE_RAIN
#		include "Common/BRDF.hlsli"
#		include "Common/LightDisk.hlsli"
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#			if defined(EXP_HEIGHT_FOG)
#				include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#			endif
#			include "Common/ViewMedium.hlsli"
#		endif

namespace Raindrop
{
	static const float WaterF0 = 0.02;
	static const float Roughness = 0.3;              // Perceptual roughness of the drop's surface highlight
	static const float TransmissionExponent = 32.0;  // Tightness of the glow of a light seen through a drop
	static const float IOR = 1.333;

	/**
	 * @brief Direction a view ray leaves a water sphere after refracting in and out.
	 * A ray entering at impact parameter b (the sine of its entry angle) is turned 2 (thetaI - thetaT) toward the drop's
	 * centre line, so a drop shows an inverted view about 165 degrees wide: sky in its lower half, ground in its upper half.
	 * @param V Direction to the camera.
	 * @param N Front surface normal.
	 * @param transmittance Share of the light the two interfaces let through.
	 */
	float3 BallLensDirection(float3 V, float3 N, out float transmittance)
	{
		const float3 lateral = N - dot(N, V) * V;  // From the drop's centre line toward the entry point
		const float b = saturate(length(lateral));
		const float deviation = 2.0 * (asin(b) - asin(b / IOR));
		// Both interfaces see the same pair of angles, so the Schlick loss applies twice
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

PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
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
	if (SharedData::rainRefractionSettings.Enable) {
		float4 raindropNormal = TexRaindropNormals.Sample(SampSourceTexture, input.RaindropData.xy);
		float alpha = saturate(raindropNormal.w * input.RaindropData.z * (1.0 - SharedData::rainRefractionSettings.MotionTransparency));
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
		float2 dropUV = (input.RaindropData.xy - SharedData::rainRefractionSettings.TextureBounds.xy) /
		                (SharedData::rainRefractionSettings.TextureBounds.zw - SharedData::rainRefractionSettings.TextureBounds.xy);
		float2 edgeCoverage = saturate(min(dropUV, 1.0 - dropUV) / max(fwidth(dropUV), EPSILON_DIVISION));
		alpha *= edgeCoverage.x * edgeCoverage.y;
		// The gust passing over the camera bursts the near rain heavier, and eases it between gusts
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

		float3 reflectColor = ColorManagement::SceneToLinear(DynamicCubemaps::EnvReflectionsTexture.SampleLevel(SampSourceTexture, reflectDir, 0).xyz);
		// The env cubemap's sky and ground do not follow the weather, so the view through the drop comes from the light
		// the weather gives the scene. The drop's flipped view holds the sky, kilometres off through the weather's haze,
		// and the ground, as far off as a ray from eye height takes to reach it: steep rays meet the ground a few metres
		// off with next to no haze between, the dark band that sets a drop apart from the sky behind it, while rays near
		// the horizon meet it far off and take the haze's light, which is brightest toward the sun.
		float3 refractColor = Raindrop::SkyLight(refractDir);
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		if (SharedData::PostWaterComposite && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
			!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
			const ViewAtmosphere::Medium backdrop = ViewMedium::SampleViewMedium(posWS.xyz, uv, SampSourceTexture, true);
			const float backdropDistance = ViewAtmosphere::Enabled() ? ViewAtmosphere::Data[0].grids[2].depth.y : length(posWS.xyz);
			const float skyShare = smoothstep(-Raindrop::HorizonBlend, Raindrop::HorizonBlend, refractDir.z);
			const float3 skyBehind = Raindrop::SkyLight(float3(0.0, 0.0, 1.0)) * backdrop.transmittance + backdrop.luminance;
			// The haze is taken as even along the backdrop ray, so the ground ray keeps the backdrop's transmittance
			// raised to its share of the backdrop's length and the matching share of its in-scattered light
			const float groundShare = saturate(Raindrop::GroundViewHeight / (max(-refractDir.z, 0.01) * max(backdropDistance, 1.0)));
			const float3 groundTransmittance = exp2(log2(max(backdrop.transmittance, 1e-4)) * groundShare);
			const float3 groundHaze = saturate((1.0 - groundTransmittance) / max(1.0 - backdrop.transmittance, 1e-4));
			const float3 groundBehind = Raindrop::SkyLight(float3(0.0, 0.0, -1.0)) * groundTransmittance + backdrop.luminance * groundHaze;
			refractColor = lerp(groundBehind, skyBehind, skyShare);
		}
#		endif

		// The env cubemap only carries faint bounce light, so lights are shaded on the drop directly
		ParticleSurface drop = { true, normalWS, V, refractDir };
		// The sun's glow through the drop needs the direct beam's transmittance through the clouds; the cloud shadow
		// volume is softened for shading surfaces and lets it through under overcast, so only its reflection is kept
		float3 directLighting = ShadeLight(drop, GetDirLightColor(posWS.xyz), SharedData::DirLightDirection.xyz, LightDisk::DirectionalSource(), 0.0);
#		if defined(PHYSICAL_SKY) && defined(RAIN)
		const float3 lightningPosition = posWS.xyz + FrameBuffer::CameraPosAdjust.xyz;
		[unroll] for (uint emitter = 0u; emitter < 2u; ++emitter)
		{
			const float3 lightningDirection = normalize(Lightning::Emitter(emitter).xyz - lightningPosition);
			directLighting += ShadeLight(drop, ColorManagement::LinearToScene(Lightning::IncidentFrom(emitter, lightningPosition)), lightningDirection);
		}
#		endif
		AddPointLighting(posWS.xyz, drop, directLighting);

		psout.Color.xyz = ColorManagement::LinearToScene(refractColor * ballTransmittance + reflectColor * fresnel + directLighting);
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		// Rain draws after the view medium is composited over the scene, so each drop takes its own share of the
		// fog and cloud medium in front of it, as Effect.hlsl does for alpha-blended effects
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
	float3 propertyColor = ColorScale;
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
#endif
