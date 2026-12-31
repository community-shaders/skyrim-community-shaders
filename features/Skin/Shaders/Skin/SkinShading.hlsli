#ifndef __SKIN_SHADING_DEPENDENCY_HLSL__
#define __SKIN_SHADING_DEPENDENCY_HLSL__

#include "Common/BRDF.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/Shading.hlsli"

// Needs no Lighting.hlsl types, so any lighting pass can use it.
namespace Skin
{
	float3x3 SurfaceBasis(float3 position, float3 normal, float2 uv)
	{
		float3 dx = ddx(position), dy = ddy(position);
		float2 du = ddx(uv), dv = ddy(uv);
		float determinant = du.x * dv.y - du.y * dv.x;
		float signUV = determinant < 0 ? -1.0f : 1.0f;
		float3 tangent = (dx * dv.y - dy * du.y) * signUV;
		tangent -= normal * dot(normal, tangent);
		float3 fallbackAxis = abs(normal.z) < 0.999f ? float3(0, 0, 1) : float3(0, 1, 0);
		if (abs(determinant) < 1e-12f || dot(tangent, tangent) < 1e-12f)
			tangent = cross(fallbackAxis, normal);
		tangent = normalize(tangent);
		float3 bitangent = (dy * du.x - dx * dv.x) * signUV;
		float handedness = dot(cross(normal, tangent), bitangent) < 0 ? -1.0f : 1.0f;
		return float3x3(tangent, cross(normal, tangent) * handedness, normal);
	}

	struct Lobes
	{
		float Roughness;
		float RoughnessSecondary;
		float SecondarySpecIntensity;
		float3 F0;
		float3 SpecularEnergyCompensation;
		float FuzzWeight;
		float FuzzRoughness;
		float3 FuzzColor;
	};

	float AverageRoughness(Lobes lobes)
	{
		return lerp(lobes.Roughness, lobes.RoughnessSecondary, lobes.SecondarySpecIntensity);
	}

	float TextureRoughness(float roughness, float textureMultiplier, float glossiness)
	{
		return saturate(roughness - textureMultiplier * glossiness);
	}

	void AddEdgeRoughness(inout Lobes lobes, float NdotV, float strength)
	{
		const float extraRoughness = BRDF::F_Schlick(0.04f, NdotV).x * strength;
		lobes.Roughness = clamp(lobes.Roughness + extraRoughness, 0.02f, 1.0f);
		lobes.RoughnessSecondary = clamp(lobes.RoughnessSecondary + extraRoughness, 0.02f, 1.0f);
	}

	// Without a controls map the reflectance is constant.
	float3 SpecularF0(bool hasControls, float specular, float specularStrength, float reflectance)
	{
		return hasControls ? 0.08f * specular * specularStrength : reflectance;
	}

	// Approximate the mixed GGX lobe with the roughness used by its visibility term.
	float3 SpecularEnergyCompensation(Lobes lobes, float NdotV)
	{
		return BRDF::GGXEnergyCompensation(AverageRoughness(lobes), NdotV, lobes.F0);
	}

	// [Jorge Jimenez, Diego Gutierrez 2015, "Separable Subsurface Scattering"]
	// https://www.iryoku.com/separable-sss/
	float3 SSSSTransmittance(float translucency, float sssWidth, float NdotL, float d, float2 disk)
	{
		/**
		* Calculate the scale of the effect.
		*/
		float scale = 8.25 * (1.0 - translucency) / sssWidth;

		/**
		* First we shrink the position inwards the surface to avoid artifacts:
		* (Note that this can be done once for all the lights)
		*/
		// float4 shrinkedPos = float4(worldPosition - 0.005 * worldNormal, 1.0);

		/**
		* Now we calculate the thickness from the light point of view:
		*/
		// float4 shadowPosition = mul(shrinkedPos, lightViewProjection);
		// float d1 = SSSSSampleShadowmap(shadowPosition.xy / shadowPosition.w).r; // 'd1' has a range of 0..1
		// float d2 = shadowPosition.z; // 'd2' has a range of 0..'lightFarPlane'
		// d1 *= lightFarPlane; // So we scale 'd1' accordingly:
		// float d = scale * abs(d1 - d2);
		d = scale * abs(d);  // Use the passed 'd' value instead of calculating it here.

		/**
		* Armed with the thickness, we can now calculate the color by means of the
		* precalculated transmittance profile.
		* (It can be precomputed into a texture, for maximum performance):
		*/
		float dd = -d * d;
		float3 profile = float3(0.233, 0.455, 0.649) * exp(dd / 0.0064) +
		                 float3(0.1, 0.336, 0.344) * exp(dd / 0.0484) +
		                 float3(0.118, 0.198, 0.0) * exp(dd / 0.187) +
		                 float3(0.113, 0.007, 0.007) * exp(dd / 0.567) +
		                 float3(0.358, 0.004, 0.0) * exp(dd / 1.99) +
		                 float3(0.078, 0.0, 0.0) * exp(dd / 7.41);

		/**
		* Using the profile, we finally approximate the transmitted lighting from
		* the back of the object:
		*/
		return profile * LightDisk::WrappedCosine(-NdotL, 0.3, 1.0, disk);
	}

	float3 DualSpecularGGX(float AverageRoughness, float Lobe0Roughness, float Lobe1Roughness, float LobeMix, float3 SpecularColor, float NdotL, float NdotV, float NdotH, float VdotH, float2 disk, out float3 F)
	{
		const float lobe0 = BRDF::D_GGX(Lobe0Roughness, NdotH) * LightDisk::GGXNormalization(Lobe0Roughness, disk);
		const float lobe1 = BRDF::D_GGX(Lobe1Roughness, NdotH) * LightDisk::GGXNormalization(Lobe1Roughness, disk);
		float D = lerp(lobe0, lobe1, LobeMix);
		float G = BRDF::Vis_SmithJointApprox(AverageRoughness, NdotV, NdotL);
		F = BRDF::F_Schlick(SpecularColor, VdotH);

		return D * G * F;
	}

	float3 CharlieSpecular(float3 N, float3 V, float3 L, float NdotV, float roughness, float3 color)
	{
		const float3 H = normalize(V + L);
		const float NdotL = clamp(dot(N, L), 1e-5, 1.0);
		return BRDF::D_Charlie(roughness, saturate(dot(N, H))) * BRDF::Vis_Neubelt(NdotV, NdotL) *
		       BRDF::F_Schlick(color, saturate(dot(V, H))) * NdotL;
	}

	void DirectLight(Lobes lobes, float3 N, float3 V, float3 L, float3 halfVector, float3 lightColor, float2 disk, out float3 diffuse, out float3 specular)
	{
		const float3 specularLight = LightDisk::SpecularDirection(N, V, L, disk);
		const float3 H = disk.x > 0.0 ? normalize(V + specularLight) : halfVector;

		const float diffuseCosine = max(LightDisk::DiffuseCosine(dot(N, L), disk), 1e-5);
		const float NdotL = clamp(dot(N, specularLight), 1e-5, 1.0);
		float NdotV = saturate(abs(dot(N, V)) + EPSILON_DOT_CLAMP);
		float NdotH = saturate(dot(N, H));
		float VdotH = saturate(dot(V, H));

		float averageRoughness = AverageRoughness(lobes);

		diffuse = lightColor * diffuseCosine * BRDF::Diffuse_Burley(averageRoughness, NdotV, diffuseCosine, saturate(dot(V, halfVector)));
		float3 F;

		specular = DualSpecularGGX(averageRoughness, lobes.Roughness, lobes.RoughnessSecondary, lobes.SecondarySpecIntensity, lobes.F0, NdotL, NdotV, NdotH, VdotH, disk, F) * lightColor * NdotL;

		specular *= lobes.SpecularEnergyCompensation;
		diffuse *= 1 - F;

		if (lobes.FuzzWeight > 0.0) {
			float3 fuzzF = BRDF::F_Schlick(lobes.FuzzColor, saturate(dot(V, halfVector)));
			float3 fuzzSpecular = CharlieSpecular(N, V, L, NdotV, lobes.FuzzRoughness, lobes.FuzzColor);
			if (disk.x > 0.0) {
				float3 center, x, y;
				LightDisk::QuadratureAxes(L, disk, center, x, y);
				fuzzSpecular = 0.25 * (CharlieSpecular(N, V, center + x, NdotV, lobes.FuzzRoughness, lobes.FuzzColor) + CharlieSpecular(N, V, center - x, NdotV, lobes.FuzzRoughness, lobes.FuzzColor) +
										  CharlieSpecular(N, V, center + y, NdotV, lobes.FuzzRoughness, lobes.FuzzColor) + CharlieSpecular(N, V, center - y, NdotV, lobes.FuzzRoughness, lobes.FuzzColor));
			}
			fuzzSpecular *= lightColor;
			float2 fuzzSpecularBRDF = BRDF::EnvBRDFApproxLazarov(lobes.FuzzRoughness, NdotV);
			fuzzSpecular *= 1 + lobes.FuzzColor * (1 / (fuzzSpecularBRDF.x + fuzzSpecularBRDF.y) - 1);

			float3 retainedEnergy = 1.0f - saturate(fuzzF * lobes.FuzzWeight);
			diffuse *= retainedEnergy;
			specular *= retainedEnergy;
			specular += fuzzSpecular * lobes.FuzzWeight;
		}
	}

	float DiffuseAO(float3 baseColor, float ao)
	{
		return MultiBounceAO(baseColor, ao).y;
	}

	void IndirectLight(Lobes lobes, float3 baseColor, float ao, float NdotV, float horizon, out float3 diffuse, out float3 specular)
	{
		float averageRoughness = AverageRoughness(lobes);

		float2 specularBRDF = BRDF::EnvBRDF(averageRoughness, NdotV);

		specular = lobes.F0 * specularBRDF.x + specularBRDF.y;

		diffuse = baseColor * (1.0 - saturate(specular));
		specular *= 1 + lobes.F0 * (1 / (specularBRDF.x + specularBRDF.y) - 1);
		specular *= horizon;

		float3 specularAO = SpecularAOLagarde(NdotV, ao, averageRoughness);
		specularAO = MultiBounceAO(lobes.F0, specularAO.x).y;

		diffuse *= DiffuseAO(baseColor, ao);
		specular *= specularAO;
	}

	float FBM(float2 uv, float base_scale, int octaves, float lacunarity, float persistence, float z_offset_multiplier)
	{
		float total = 0.0;
		float frequency = base_scale;
		float amplitude = 1.0;
		float max_amplitude = 0.0;
		for (int i = 0; i < octaves; i++) {
			total += amplitude * (Random::perlinNoise(float3(uv * frequency, (float)i * z_offset_multiplier)) + 1.0) * 0.5;

			max_amplitude += amplitude;
			amplitude *= persistence;
			frequency *= lacunarity;
		}
		if (max_amplitude > 0.0) {
			return total / max_amplitude;
		}
		return 0.0;
	}

	float PerlinNoise(float2 uv, float scale, float lacunarity, float persistence, float strength)
	{
		if (strength <= 0.001f) {
			return 0.0f;
		}
		if (strength >= 0.999f) {
			return 1.0f;
		}
		int octaves = 5;
		float z_offset_multiplier = 7.375f;

		float noise_value = FBM(uv, scale, octaves, lacunarity, persistence, z_offset_multiplier);

		float dynamic_threshold = 1.0f - strength;

		float sweat_intensity = saturate((noise_value - dynamic_threshold) / strength);

		sweat_intensity = pow(sweat_intensity, 1.5f);

		if (strength > 0.8f) {
			sweat_intensity = sweat_intensity * saturate(0.99f - (strength - 0.8f) * 5.0f) + (strength - 0.8f) * 5.0f;
		}
		return pow(sweat_intensity, 0.1f);
	}

	// actorWetness: x sweat, y water, z actor height, w submerged height.
	float2 GetWetness(float4 actorWetness, float z, float3 modelNormal, bool sheltersUpward)
	{
		if (actorWetness.x == 0.f && actorWetness.y == 0.f)
			return 0.f;

		float waterWet = 0.0f;
		float waterLevel = actorWetness.z + actorWetness.w;

		waterWet = actorWetness.y * (1 - smoothstep(waterLevel - 2.5f, waterLevel + 2.5f, z));

		float sweatWet = actorWetness.x;
		if (sheltersUpward)
			sweatWet *= 1.0f - saturate(dot(modelNormal, float3(0, 0, 1)));
		return float2(sweatWet, waterWet);
	}
}

#endif  // __SKIN_SHADING_DEPENDENCY_HLSL__
