#ifndef __PBR_MATH_HLSL__
#define __PBR_MATH_HLSL__

#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"

namespace PBR
{
	namespace Constants
	{
		static const float MinRoughness = 0.04f;
		static const float MaxRoughness = 1.0f;
		static const float MinGlintDensity = 1.0f;
		static const float MaxGlintDensity = 40.0f;
		static const float MinGlintRoughness = 0.005f;
		static const float MaxGlintRoughness = 0.3f;
		static const float MinGlintDensityRandomization = 0.0f;
		static const float MaxGlintDensityRandomization = 5.0f;
	}

	namespace Flags
	{
		static const uint HasEmissive = (1 << 0);
		static const uint HasDisplacement = (1 << 1);
		static const uint HasFeatureTexture0 = (1 << 2);
		static const uint HasFeatureTexture1 = (1 << 3);
		static const uint Subsurface = (1 << 4);
		static const uint TwoLayer = (1 << 5);
		static const uint ColoredCoat = (1 << 6);
		static const uint InterlayerParallax = (1 << 7);
		static const uint CoatNormal = (1 << 8);
		static const uint Fuzz = (1 << 9);
		static const uint HairMarschner = (1 << 10);
		static const uint Glint = (1 << 11);
		static const uint ProjectedGlint = (1 << 12);
		static const uint Foliage = (1 << 13);
		static const uint ThinSurface = (1 << 14);
		static const uint HasFuzzRoughnessTexture = (1 << 15);
	}

	bool IsFoliageMaterial(uint flags)
	{
#if defined(LANDSCAPE) || defined(LODLANDSCAPE)
		return false;
#elif defined(TREE_ANIM)
		return (flags & (Flags::Foliage | Flags::Subsurface)) != 0;
#else
		return (flags & Flags::Foliage) != 0;
#endif
	}

	// Foliage is a thin surface with canopy-specific approximations on top.
	bool IsThinSurfaceMaterial(uint flags)
	{
#if defined(LANDSCAPE) || defined(LODLANDSCAPE)
		return false;
#else
		return IsFoliageMaterial(flags) || (flags & Flags::ThinSurface) != 0;
#endif
	}

	namespace TerrainFlags
	{
		static const uint LandTile0PBR = (1 << 0);
		static const uint LandTile1PBR = (1 << 1);
		static const uint LandTile2PBR = (1 << 2);
		static const uint LandTile3PBR = (1 << 3);
		static const uint LandTile4PBR = (1 << 4);
		static const uint LandTile5PBR = (1 << 5);
		static const uint LandTile0HasDisplacement = (1 << 6);
		static const uint LandTile1HasDisplacement = (1 << 7);
		static const uint LandTile2HasDisplacement = (1 << 8);
		static const uint LandTile3HasDisplacement = (1 << 9);
		static const uint LandTile4HasDisplacement = (1 << 10);
		static const uint LandTile5HasDisplacement = (1 << 11);
		static const uint LandTile0HasGlint = (1 << 12);
		static const uint LandTile1HasGlint = (1 << 13);
		static const uint LandTile2HasGlint = (1 << 14);
		static const uint LandTile3HasGlint = (1 << 15);
		static const uint LandTile4HasGlint = (1 << 16);
		static const uint LandTile5HasGlint = (1 << 17);
	}

	/// @brief Evaluate GGX microfacet specular BRDF (D * Vis * F)
	/// @param roughness Perceptual roughness [0,1]
	/// @param F0 Reflectance at normal incidence
	/// @param NdotL Dot product of normal and light direction
	/// @param NdotV Dot product of normal and view direction
	/// @param NdotH Dot product of normal and half vector
	/// @param VdotH Dot product of view and half vector
	/// @param F Output Fresnel reflectance at current angle
	/// @return Specular BRDF value (D * Vis * F)
	float3 SpecularMicrofacet(float roughness, float3 F0, float NdotL, float NdotV, float NdotH, float VdotH, out float3 F)
	{
		float D = BRDF::D_GGX(roughness, NdotH);
		float G = BRDF::Vis_SmithJointApprox(roughness, NdotV, NdotL);
		F = BRDF::F_Schlick(F0, VdotH);

		return D * G * F;
	}

	/// @brief Evaluate anisotropic GGX specular BRDF with OpenPBR roughness parameters
	/// @param roughness Perceptual roughness [0,1]
	/// @param anisotropy Tangent-axis stretch [0,1]
	/// @param F0 Reflectance at normal incidence
	/// @param N Surface normal
	/// @param T Unit tangent perpendicular to N
	/// @param V View direction
	/// @param L Light direction
	/// @param F Output Fresnel reflectance at current angle
	/// @param slopeVariance Isotropic variance added to both squared roughness axes
	/// @return Specular BRDF value (D * Vis * F)
	float3 SpecularMicrofacetAnisotropic(float roughness, float anisotropy, float3 F0, float3 N, float3 T, float3 V, float3 L, out float3 F, float slopeVariance = 0.0)
	{
		F = F0;
		float NdotL = dot(N, L);
		float NdotV = dot(N, V);
		float3 halfVector = V + L;
		float halfVectorLengthSquared = dot(halfVector, halfVector);
		// Reflection requires both directions above the surface and a defined half vector.
		if (NdotL <= 0.0 || NdotV <= 0.0 || halfVectorLengthSquared <= 1e-8)
			return 0.0;
		float3 H = halfVector * rsqrt(halfVectorLengthSquared);
		float NdotH = dot(N, H);
		if (NdotH <= 0.0)
			return 0.0;

		// Preserve average roughness while stretching the lobe.
		float alphaT = max(roughness * roughness * sqrt(2.0 / (1.0 + (1.0 - anisotropy) * (1.0 - anisotropy))), 1e-3);
		float alphaB = max((1.0 - anisotropy) * alphaT, 1e-3);
		// Filter after stretching so the narrow axis still covers the pixel footprint.
		alphaT = sqrt(alphaT * alphaT + slopeVariance);
		alphaB = sqrt(alphaB * alphaB + slopeVariance);
		float3 B = cross(N, T);
		NdotL = saturate(NdotL);
		NdotV = saturate(NdotV) + EPSILON_DOT_CLAMP;
		float D = BRDF::D_AnisoGGX(alphaT, alphaB, saturate(NdotH), dot(T, H), dot(B, H));
		float G = BRDF::Vis_SmithJointAniso(alphaT, alphaB, NdotL, NdotV, dot(T, L), dot(B, L), dot(T, V), dot(B, V));
		F = BRDF::F_Schlick(F0, saturate(dot(V, H)));

		return D * G * F;
	}

	/// @brief Directional albedo of a GGX specular lobe from the split-sum environment BRDF
	/// @param F0 Reflectance at normal incidence
	/// @param roughness Perceptual roughness [0,1]
	/// @param NdotV Dot product of normal and view direction
	/// @return Fraction of light the lobe reflects toward the viewer, used for OpenPBR albedo scaling of the layers below
	float3 SpecularDirectionalAlbedo(float3 F0, float roughness, float NdotV)
	{
		float2 specularBRDF = BRDF::EnvBRDF(roughness, NdotV);
		return F0 * specularBRDF.x + specularBRDF.y;
	}

	/// @brief Widen a microfacet lobe by adding slope variance
	/// @param roughness Perceptual roughness [0,1]
	/// @param slopeVariance Variance in units of perceptual roughness to the fourth power
	/// @return Perceptual roughness of the widened lobe
	float AddRoughnessVariance(float roughness, float slopeVariance)
	{
		float roughness2 = roughness * roughness;
		return sqrt(sqrt(min(roughness2 * roughness2 + slopeVariance, 1.0)));
	}

	/// @brief Calculate slope variance for geometric specular anti-aliasing (Tokuyoshi and Kaplanyan 2019)
	/// @param dNdx Screen-space x derivative of the specular normal
	/// @param dNdy Screen-space y derivative of the specular normal
	/// @param pixelVariance Variance of the pixel filter kernel
	/// @param maxVariance Upper bound on the added variance
	/// @return Slope variance to pass to AddRoughnessVariance
	float SpecularAntiAliasingVariance(float3 dNdx, float3 dNdy, float pixelVariance, float maxVariance)
	{
		return min(2.0 * pixelVariance * (dot(dNdx, dNdx) + dot(dNdy, dNdy)), maxVariance);
	}

	float3 GetThinSurfaceNormal(float3 N, float3 V)
	{
		return dot(N, V) < 0.0f ? -N : N;
	}

	// Bent vertex normals do not identify the visible face. Derivatives require uniform control flow.
	float3 GetThinSurfaceFaceNormal(float3 worldPosition, float3 V, float3 fallbackNormal)
	{
		float3 faceNormal = cross(ddx(worldPosition), ddy(worldPosition));
		float lengthSq = dot(faceNormal, faceNormal);
		faceNormal = lengthSq > 1e-12f ? faceNormal * rsqrt(lengthSq) : fallbackNormal;
		return GetThinSurfaceNormal(faceNormal, V);
	}

	/// @brief Splits albedo into reflection and front- and back-face transmission.
	void GetThinSurfaceSubsurfaceAlbedos(float3 baseColor, float3 scatteringColor, float opacity, float balance,
		out float reflectionWeight, out float3 frontTransmissionAlbedo, out float3 backTransmissionAlbedo)
	{
		float reflectionShare = saturate(opacity);
		float backShare = (1.0f - reflectionShare) * saturate(balance);
		float frontShare = 1.0f - reflectionShare - backShare;

#if defined(TRUE_PBR)
		// Sum the two lit-face lobes in linear space before encoding.
		reflectionWeight = Color::LinearToPBRMaterial(reflectionShare).x;
		float3 litFaceAlbedo = Color::LinearToPBRMaterial(
			reflectionShare * Color::PBRMaterialToLinear(baseColor) +
			frontShare * Color::PBRMaterialToLinear(scatteringColor));
		float3 backWeight = Color::LinearToPBRMaterial(backShare);
#else
		reflectionWeight = reflectionShare;
		float3 litFaceAlbedo = reflectionShare * baseColor + frontShare * scatteringColor;
		float3 backWeight = backShare;
#endif
		frontTransmissionAlbedo = saturate(litFaceAlbedo - baseColor * reflectionWeight);
		backTransmissionAlbedo = saturate(scatteringColor * backWeight);
	}

	// Light crossing a sheet exits away from a face turned toward the light, whatever its bent normal says.
	float GetThinSurfaceBackTransmissionVisibility(float3 faceNormal, float3 L)
	{
		return 1.0f - saturate(4.0f * dot(faceNormal, L));
	}

	// The squared denominator preserves lobe energy as wrap broadens the terminator.
	float2 GetThinSurfaceDiffuseCosines(float NdotL, float wrap, float2 lightDisk)
	{
		float normalization = 1.0f / ((1.0f + wrap) * (1.0f + wrap));
		return float2(LightDisk::WrappedCosine(NdotL, wrap, normalization, lightDisk), LightDisk::WrappedCosine(-NdotL, wrap, normalization, lightDisk));
	}

	/** @brief Evaluates thin-surface diffuse lobes with separate reflection and transmission shadows. */
	void GetThinSurfaceDirectScattering(float3 reflectionAlbedo, float3 transmissionAlbedo, float3 irradiance,
		float NdotL, float wrap, float reflectionShadow, float transmissionShadow,
		out float3 reflection, out float3 transmission, float2 lightDisk = float2(0.0, 1.0))
	{
		float2 diffuseCosines = GetThinSurfaceDiffuseCosines(NdotL, wrap, lightDisk);
		reflection = reflectionAlbedo * diffuseCosines.x * irradiance * reflectionShadow;
		transmission = transmissionAlbedo * diffuseCosines.y * irradiance * transmissionShadow;
	}

	void GetThinSurfaceDirectScattering(float3 reflectionAlbedo, float3 frontTransmissionAlbedo, float3 transmissionAlbedo,
		float3 irradiance, float NdotL, float wrap, float reflectionShadow, float2 transmissionShadows,
		out float3 reflection, out float3 transmission, float2 lightDisk = float2(0.0, 1.0))
	{
		GetThinSurfaceDirectScattering(reflectionAlbedo, transmissionAlbedo, irradiance,
			NdotL, wrap, reflectionShadow, transmissionShadows.y, reflection, transmission, lightDisk);

		transmission += frontTransmissionAlbedo * LightDisk::DiffuseCosine(NdotL, lightDisk) * irradiance * transmissionShadows.x;
	}

	void GetThinSurfaceDirectScattering(float3 reflectionAlbedo, float3 frontTransmissionAlbedo, float3 backTransmissionAlbedo,
		float3 shineThroughAlbedo, float opacity, float3 irradiance, float NdotL, float wrap, float reflectionShadow, float2 transmissionShadows,
		out float3 reflection, out float3 transmission, float2 lightDisk = float2(0.0, 1.0))
	{
		float3 transmittance = 1.0f - saturate(opacity);
#if defined(TRUE_PBR)
		transmittance = Color::LinearToPBRMaterial(transmittance);
#endif

		// Share the wrapped shading response so flat sheet boundaries do not split the transmission lobe.
		float3 transmissionAlbedo = saturate(shineThroughAlbedo * transmittance + backTransmissionAlbedo);
		GetThinSurfaceDirectScattering(reflectionAlbedo, frontTransmissionAlbedo, transmissionAlbedo, irradiance,
			NdotL, wrap, reflectionShadow, transmissionShadows, reflection, transmission, lightDisk);
	}

	// Normal-variance filtering from Tokuyoshi and Kaplanyan (2019).
	float FilterFoliageRoughness(float roughness, float3 normalDx, float3 normalDy)
	{
		return AddRoughnessVariance(roughness, SpecularAntiAliasingVariance(normalDx, normalDy, 0.25f, 0.18f));
	}

	/// @brief Estimates linear sky visibility using the receiving leaf's opacity as a proxy for the canopy.
	float GetFoliageSkyVisibility(float visibility, float opacity)
	{
		return lerp(1.0f, saturate(visibility), saturate(opacity));
	}

	/// @brief Allows extra light through the canopy up to the probe sunlight visibility.
	float GetFoliageShadowVisibility(float shadow, float opacity, float leakCap)
	{
		float canopyTransmission = 1.0f - saturate(opacity);
		return min(lerp(canopyTransmission, 1.0f, saturate(shadow)), max(shadow, leakCap));
	}

	/// @brief Returns the additive back-face ambient after combining the two sides in linear space.
	float3 GetThinSurfaceBackAmbient(float3 frontAmbient, float3 backAmbient)
	{
		return max(0.0f, ColorManagement::LinearToScene(
							 ColorManagement::SceneToLinear(frontAmbient) + ColorManagement::SceneToLinear(backAmbient)) -
							 frontAmbient);
	}

	/**
	 * @brief Scales the occlusion baked into a vertex color by the Vertex AO Strength setting.
	 *
	 * The brightest channel is the authored occlusion and the color divided by it is the tint.
	 * Strength 0 keeps only the tint, strength 1 keeps the authored color. Pure black has no
	 * tint, so it reads as fully occluded white: black stays black at strength 1 and fades to
	 * white as the strength goes to 0, matching how every other color behaves as it nears black.
	 * @param vertexColor Linear vertex color.
	 * @param strength Vertex AO strength in [0, 1].
	 * @return Linear vertex color with its occlusion scaled by the strength.
	 */
	float3 ApplyVertexAOStrength(float3 vertexColor, float strength)
	{
		float vertexAO = max(max(vertexColor.r, vertexColor.g), vertexColor.b);
		float3 tint = vertexAO > 0.0f ? vertexColor / max(vertexAO, EPSILON_DIVISION) : 1.0f;
		return tint * lerp(1.0f, vertexAO, strength);
	}

	/// @brief Calculate coefficients of the OpenPBR fuzz albedo fit (Zeltner et al. 2022)
	/// @param roughness Fuzz roughness [0.01,1]
	/// @return Inverse Gaussian width, centre, amplitude and baseline, in that order
	/// @note Rational fits from the MaterialX reference implementation (mx_microfacet_sheen.glsl).
	float4 FuzzDirectionalAlbedoParameters(float roughness)
	{
		float s = roughness * (0.0206607 + 1.58491 * roughness) / (0.0379424 + roughness * (1.32227 + roughness));
		float m = roughness * (-0.193854 + roughness * (-1.14885 + roughness * (1.7932 - 0.95943 * roughness * roughness))) / (0.046391 + roughness);
		float o = roughness * (0.000654023 + (-0.0207818 + 0.119681 * roughness) * roughness) / (1.26264 + roughness * (-1.92021 + roughness));
		return float4(1.0 / s, m, 1.0 / (s * sqrt(Math::TAU)), o);
	}

	/// @brief Evaluate fuzz albedo using precomputed fit coefficients
	/// @param NdotV Dot product of normal and view direction
	/// @param parameters Output of FuzzDirectionalAlbedoParameters
	/// @return Fraction of light reflected by the fuzz layer
	float FuzzDirectionalAlbedoWithParameters(float NdotV, float4 parameters)
	{
		float d = (NdotV - parameters.y) * parameters.x;
		return exp(-0.5 * d * d) * parameters.z + parameters.w;
	}

	/// @brief Directional albedo of the OpenPBR fuzz layer
	/// @param NdotV Dot product of normal and view direction
	/// @param roughness Fuzz roughness [0.01,1]
	/// @return Fraction of light the fuzz reflects. The layers below receive the rest.
	float FuzzDirectionalAlbedo(float NdotV, float roughness)
	{
		return FuzzDirectionalAlbedoWithParameters(NdotV, FuzzDirectionalAlbedoParameters(roughness));
	}

	/// @brief View-dependent basis and inverse LTC coefficients of the OpenPBR fuzz lobe
	struct FuzzLTC
	{
		float3 X;
		float3 Y;
		float3 N;
		float aInv;
		float bInv;
	};

	/// @brief OpenPBR fuzz layer resolved once per pixel and shared by every light
	struct FuzzLayer
	{
		float weight;
		float3 color;
		float roughness;
		float weightedAlbedo;      // weight * directional albedo
		float specularThroughput;  // Share of substrate specular left under the fuzz
		FuzzLTC ltc;               // Set only by CacheFuzzLTC, and only when weightedAlbedo > 0
	};

	/// @brief Cache the view-dependent basis and coefficients of the OpenPBR fuzz lobe.
	/// @param V View direction
	/// @param N Surface normal, facing the viewer
	/// @param NdotV Dot product of normal and view direction
	/// @param roughness Fuzz roughness [0.01,1]
	/// @return Basis and coefficients for FuzzLobe and FuzzLobeTransmitted
	/// @note Rational fits from the MaterialX reference implementation (mx_microfacet_sheen.glsl).
	FuzzLTC CreateFuzzLTC(float3 V, float3 N, float NdotV, float roughness)
	{
		FuzzLTC ltc;
		ltc.X = V - N * NdotV;
		float lengthSquared = dot(ltc.X, ltc.X);
		ltc.X = lengthSquared > 1e-8 ? ltc.X * rsqrt(lengthSquared) : normalize(abs(N.z) < 0.999 ? cross(float3(0, 0, 1), N) : float3(1, 0, 0));
		ltc.Y = cross(N, ltc.X);
		ltc.N = N;

		ltc.aInv = (2.58126 * NdotV + 0.813703 * roughness) * roughness / (1.0 + 0.310327 * NdotV * NdotV + 2.60994 * NdotV * roughness);
		ltc.bInv = sqrt(1.0 - NdotV) * (roughness - 1.0) * roughness * roughness * roughness /
		           (0.0000254053 + 1.71228 * NdotV - 1.71506 * NdotV * roughness + 1.34174 * roughness * roughness);
		return ltc;
	}

	/// @brief Evaluate the OpenPBR fuzz lobe (Zeltner et al. 2022 sheen) from a cached LTC
	/// @param L Light direction
	/// @param ltc Cached view-dependent fuzz parameters
	/// @return Normalized lobe value with the cosine included; scale by the layer's weighted albedo for the reflection
	float FuzzLobe(float3 L, FuzzLTC ltc)
	{
		float3 w = float3(dot(L, ltc.X), dot(L, ltc.Y), dot(L, ltc.N));
		float3 wo = float3(ltc.aInv * w.x + ltc.bInv * w.z, ltc.aInv * w.y, w.z);
		float scale = ltc.aInv / dot(wo, wo);
		return max(wo.z, 0.0) * Math::INV_PI * scale * scale;
	}

	float FuzzLobe(float3 L, FuzzLTC ltc, float2 disk)
	{
		if (disk.x <= 0.0)
			return FuzzLobe(L, ltc);
		float3 center, x, y;
		LightDisk::QuadratureAxes(L, disk, center, x, y);
		return 0.25 * (FuzzLobe(center + x, ltc) + FuzzLobe(center - x, ltc) +
						  FuzzLobe(center + y, ltc) + FuzzLobe(center - y, ltc));
	}

	/// @brief Evaluate the fuzz lobe on the viewer-side face of a thin-walled surface lit from behind
	/// @param L Light direction, behind the surface
	/// @param ltc Cached view-dependent fuzz parameters
	/// @return Lobe value as FuzzLobe, zero for light in front; scale by the transmitted share of the light
	/// @note OpenPBR thin-walled surfaces carry fuzz on both faces. Light transmitted through the surface reaches the
	///       viewer-side fuzz continuing from the light, so that face sees it from the light's mirror image.
	float FuzzLobeTransmitted(float3 L, FuzzLTC ltc, float2 disk)
	{
		return FuzzLobe(reflect(L, ltc.N), ltc, disk);
	}

	/// @brief Calculate index of refraction for hair using Marschner model
	/// @return Effective IOR for hair (approximately 1.55)
	float HairIOR()
	{
		const float n = 1.55;
		const float a = 1;

		float ior1 = 2 * (n - 1) * (a * a) - n + 2;
		float ior2 = 2 * (n - 1) / (a * a) - n + 2;
		return 0.5f * ((ior1 + ior2) + 0.5f * (ior1 - ior2));  //assume cos2PhiH = 0.5f
	}

	/// @brief Convert index of refraction to F0 (reflectance at normal incidence)
	/// @param IOR Index of refraction
	/// @return F0 reflectance value
	float IORToF0(float IOR)
	{
		return pow((1 - IOR) / (1 + IOR), 2);
	}

	/// @brief Gaussian distribution for hair scattering
	/// @param B Standard deviation (roughness parameter)
	/// @param Theta Angle offset from peak
	/// @return Gaussian weight
	inline float HairGaussian(float B, float Theta)
	{
		// Guard against division by zero: clamp B to a minimum value
		float B_safe = max(B, EPSILON_DIVISION);
		return exp(-0.5 * Theta * Theta / (B_safe * B_safe)) / (sqrt(Math::TAU) * B_safe);
	}

	/// @brief Calculate wetness specular contribution for direct lighting
	/// @param N Surface normal
	/// @param V View direction
	/// @param L Light direction
	/// @param lightColor Light color/intensity
	/// @param roughness Surface roughness
	/// @return Wetness specular color contribution
	float3 GetWetnessDirectLightSpecularInput(float3 N, float3 V, float3 L, float3 lightColor, float roughness)
	{
		const float wetnessF0 = 0.02;

		float3 H = normalize(V + L);
		float NdotL = clamp(dot(N, L), EPSILON_DOT_CLAMP, 1);
		float NdotV = saturate(abs(dot(N, V)) + EPSILON_DOT_CLAMP);
		float NdotH = saturate(dot(N, H));
		float VdotH = saturate(dot(V, H));

		float3 F;
		float3 Fr = SpecularMicrofacet(roughness, wetnessF0, NdotL, NdotV, NdotH, VdotH, F);

		return Fr * lightColor * NdotL;
	}

	/// @brief Calculate wetness specular lobe weight for indirect lighting
	/// @param N Surface normal
	/// @param V View direction
	/// @param roughness Surface roughness
	/// @return Wetness specular lobe weight
	float3 GetWetnessIndirectSpecularLobeWeight(float3 N, float3 V, float roughness)
	{
		const float wetnessF0 = 0.02;

		float NdotV = saturate(abs(dot(N, V)) + EPSILON_DOT_CLAMP);
		return SpecularDirectionalAlbedo(wetnessF0, roughness, NdotV);
	}
}

#endif  // __PBR_MATH_HLSL__
