#ifndef __HAIR_SHADING_DEPENDENCY_HLSL__
#define __HAIR_SHADING_DEPENDENCY_HLSL__

#include "Common/BRDF.hlsli"
#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"

// Needs no Lighting.hlsl types, so any lighting pass can use it.
namespace Hair
{
	// Roughness scale a mesh asks for in Specular Strength, like True PBR's roughness scale: 1.0 is the player's
	// roughness, 0.1 to 3. The shader gets the strength times the specular colour, which the mesh leaves white, and only
	// while the Specular flag is on. The game drops that flag past the specular fade distance, and the hair then has
	// the player's roughness.
	float GetMeshRoughnessScale(float3 specularColor, bool hasSpecular)
	{
		return hasSpecular ? clamp(max(specularColor.x, max(specularColor.y, specularColor.z)), 0.1, 3.0) : 1.0;
	}

	// Scales the roughness the player's Glossiness setting gives. Marschner keeps to its own 0.01 minimum.
	float ScaleGlossiness(float glossiness, float roughnessScale)
	{
		const float roughness = max(1.0 - saturate(glossiness * 0.01), 0.01);
		const float marschner = 100.0 * (1.0 - clamp(roughness * roughnessScale, 0.01, 1.0));
		const float kajiyaKay = glossiness / (roughnessScale * roughnessScale);
		return SharedData::hairSpecularSettings.HairMode == 1 ? marschner : kajiyaKay;
	}

	float3 ReorientTangent(float3 T, float3 N)
	{
		// Reorient tangent to be orthogonal to normal
		float3 T_reoriented = normalize(T - N * dot(T, N));
		return T_reoriented;
	}

	// [Kajiya et al. 1989, "Rendering fur with three dimensional textures."]
	// https://doi.org/10.1145/74334.74361
	float3 D_KajiyaKay(float3 T, float3 H, float n, float variance)
	{
		float TH = dot(T, H);
		float sinTH = saturate(1 - TH * TH);
		float dirAtten = saturate(TH + 1);
		float norm = (n + 2) / (2 * Math::PI);
		const float widthSquared = 1.0 + n * variance;
		return dirAtten * norm * rsqrt(widthSquared) * pow(sinTH, 0.5 * n / widthSquared);
	}

	float3 HairF0()
	{
		const float n = 1.55;
		const float F0 = pow((1 - n) / (1 + n), 2);
		return F0.xxx;
	}

	float3 ShiftTangent(float3 T, float3 N, float shift)
	{
		return normalize(T + N * shift);
	}

	float3 ShiftNormal(float3 T, float3 N, float shift)
	{
		float3 T_shifted = ShiftTangent(T, N, shift);
		float3 N_shifted = normalize(cross(T_shifted, cross(N, T_shifted)));
		return N_shifted;
	}

	float Hair_g(float B, float Theta)
	{
		return exp(-0.5 * Theta * Theta / (B * B)) / (sqrt(Math::TAU) * B);
	}

	// [Marschner et al. 2003, "Light reflection from human hair fibers."]
	// https://graphics.stanford.edu/papers/hair/hair-sg03final.pdf
	// N is the vector parallel to hair pointing toward root
	float3 D_Marschner(float3 L, float3 V, float3 N, float roughness, float3 baseColor, float area, float backlit, float2 disk = float2(0.0, 1.0))
	{
		const float NdotL = dot(N, L);
		const float NdotV = dot(N, V);
		const float VdotL = dot(V, L);

		float cosThetaL = sqrt(max(0, 1 - NdotL * NdotL));
		float cosThetaV = sqrt(max(0, 1 - NdotV * NdotV));
		float cosThetaD = sqrt((1 + cosThetaL * cosThetaV + NdotV * NdotL) / 2.0);

		const float3 Lp = L - NdotL * N;
		const float3 Vp = V - NdotV * N;
		const float cosPhi = dot(Lp, Vp) * rsqrt(dot(Lp, Lp) * dot(Vp, Vp) + EPSILON_DIVISION);
		const float cosHalfPhi = sqrt(saturate(0.5 + 0.5 * cosPhi));

		float n_prime = 1.19 / cosThetaD + 0.36 * cosThetaD;

		const float Shift = 0.0499f;
		const float Alpha[] = {
			-Shift * 2,
			Shift,
			Shift * 4
		};
		float3 B = area + roughness * float3(1.0, 0.5, 2.0);
		B = sqrt(B * B + LightDisk::CosineVariance(NdotL, disk));

		float hairIOR = 1.55;
		float3 F0 = HairF0();

		float3 Tp;
		float Mp, Np, Fp, a, h, f;
		float ThetaH = LightDisk::MeanCosine(NdotL, disk) + NdotV;

		float3 R, TT, TRT;

		// R
		Mp = Hair_g(B[0], ThetaH - Alpha[0]);
		Np = 0.25 * cosHalfPhi;
		Fp = BRDF::F_Schlick(F0, sqrt(saturate(0.5 + 0.5 * VdotL))).x;
		R = (Mp * Np) * (Fp * lerp(1, backlit, saturate(-VdotL)));

		// TT
		Mp = Hair_g(B[1], ThetaH - Alpha[1]);
		a = (1.55f / hairIOR) * rcp(n_prime);
		h = cosHalfPhi * (1 + a * (0.6 - 0.8 * cosPhi));
		f = BRDF::F_Schlick(F0, cosThetaD * sqrt(saturate(1 - h * h))).x;
		Fp = (1 - f) * (1 - f);
		Tp = pow(abs(baseColor), 0.5 * sqrt(1 - (h * a) * (h * a)) / cosThetaD);
		Np = exp(-3.65 * cosPhi - 3.98);
		TT = (Mp * Np) * (Fp * Tp) * backlit;

		// TRT
		Mp = Hair_g(B[2], ThetaH - Alpha[2]);
		f = BRDF::F_Schlick(F0, cosThetaD * 0.5f).x;
		Fp = (1 - f) * (1 - f) * f;
		Tp = pow(abs(baseColor), 0.8 / cosThetaD);
		Np = exp(17 * cosPhi - 16.78);
		TRT = (Mp * Np) * (Fp * Tp);

		return max(R + TT + TRT, 0);
	}

	float3 GetHairDiffuseAttenuationKajiyaKay(float3 N, float3 V, float3 L, float shadow, float3 baseColor, float2 disk = float2(0.0, 1.0))
	{
		float NdotL = dot(N, L);
		float NdotV = dot(N, V);
		float3 S = 0;

		float diffuseKajiya = 1.0 - LightDisk::MeanAbsCosine(NdotL, disk);

		float3 fakeN = normalize(V - N * NdotV);
		const float wrap = 1;
		float wrappedNdotL = LightDisk::WrappedCosine(dot(fakeN, L), wrap, 0.25, disk);
		float diffuseScatter = (1 / Math::PI) * lerp(wrappedNdotL, diffuseKajiya, 0.33);
		float luma = max(Color::RGBToLuminance(baseColor), 1e-4);
		float3 scatterTint = shadow < 1 ? pow(abs(baseColor / luma), 1 - shadow) : 1;
		S += sqrt(baseColor) * diffuseScatter * scatterTint;

		return max(S, 0);
	}

	float3 Saturation(float3 color, float saturation)
	{
		float luminance = Color::RGBToLuminance(color);
		return saturate(lerp(float3(luminance, luminance, luminance), color, saturation));
	}

	// Applies the color controls to the tinted hair base color.
	float3 GetHairBaseColor(float3 baseColor)
	{
		baseColor = Saturation(baseColor, SharedData::hairSpecularSettings.HairSaturation);
		baseColor *= SharedData::hairSpecularSettings.BaseColorMult;
		return SharedData::hairSpecularSettings.HairMode == 1 ? baseColor * baseColor : baseColor;  // To match color for Marschner
	}

	// Faces the viewer and lies perpendicular to the strand.
	float3 GetHairFacingNormal(float3 T, float3 V)
	{
		return normalize(V - T * dot(V, T));
	}

	// Marschner lobes and diffuse from one light; T runs along the strand.
	void GetHairMarschnerDirect(float3 T, float3 L, float3 V, float shininess, float3 baseColor, float3 lightColor, float shadow, float2 disk, float transmissionScale, out float3 specular, out float3 diffuse)
	{
		lightColor *= Color::PBRLightingCompensation;
		const float roughness = max(1 - saturate(shininess * 0.01), 0.01);

		specular = D_Marschner(L, V, T, roughness, baseColor, 0, SharedData::hairSpecularSettings.Transmission * transmissionScale, disk) * lightColor * shadow * SharedData::hairSpecularSettings.SpecularMult;
		diffuse = GetHairDiffuseAttenuationKajiyaKay(T, V, L, shadow, baseColor, disk) * lightColor * shadow * SharedData::hairSpecularSettings.DiffuseMult;
	}

	// Ambient weight of the Marschner model; it replaces the base color.
	float3 GetHairMarschnerIndirect(float3 T, float3 V, float shininess, float3 baseColor)
	{
		float3 L = GetHairFacingNormal(T, V);

		float3 weight = D_Marschner(L, V, T, 1 - saturate(shininess * 0.01), baseColor, 0.2, 0) * Math::PI * SharedData::hairSpecularSettings.SpecularIndirectMult;
		weight += GetHairDiffuseAttenuationKajiyaKay(T, V, L, 1, baseColor) * Math::PI * SharedData::hairSpecularSettings.DiffuseIndirectMult;
		return weight;
	}

	float HairSelfShadow(float3 positionWS, float3 lightDirWS, float noise)
	{
		if (!SharedData::hairSpecularSettings.EnableSelfShadow) {
			return 1.0;
		}

		// Simple raymarch
		const int stepCount = 4;

		float3 positionVS = FrameBuffer::WorldToView(positionWS);
		float3 lightDirVS = FrameBuffer::WorldToView(lightDirWS, false);
		lightDirVS *= max(SharedData::hairSpecularSettings.SelfShadowScale * GAME_UNIT_TO_CM, 0.05);
		float stepSize = 1.0 / stepCount;

		float3 ray = positionVS + lightDirVS * (noise - 0.5) * 2 * stepSize;
		float shadow = 1.0;
		int hitCount = 0;

		[unroll(stepCount)] for (int i = 0; i < stepCount; ++i)
		{
			ray += lightDirVS * stepSize;
			float2 rayUV = FrameBuffer::ViewToUV(ray);
			if (FrameBuffer::IsOutsideFrame(rayUV))
				continue;
			float rayDepth = ray.z;
			float sampleDepth = SharedData::GetScreenDepth(rayUV);
			if (sampleDepth < rayDepth) {
				hitCount++;
			}
		}

		if (hitCount > 0) {
			shadow -= pow(abs((float)hitCount / (float)stepCount), SharedData::hairSpecularSettings.SelfShadowExponent);
		}
		return lerp(1.0, shadow, SharedData::hairSpecularSettings.SelfShadowStrength);
	}
}
#endif  //__HAIR_SHADING_DEPENDENCY_HLSL__
